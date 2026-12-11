// SPDX-License-Identifier: BSD-2-Clause
// Copyright (c) 2026 Greg Williamson

#include "precomp.h"
#include "trace.h"
#include "bnxt_adapter.h"
#include "hwrm.h"

static EVT_PACKET_QUEUE_START                    EvtRxQueueStart;
static EVT_PACKET_QUEUE_STOP                     EvtRxQueueStop;
static EVT_PACKET_QUEUE_ADVANCE                  EvtRxQueueAdvance;
static EVT_PACKET_QUEUE_CANCEL                   EvtRxQueueCancel;
static EVT_PACKET_QUEUE_SET_NOTIFICATION_ENABLED EvtRxQueueSetNotificationEnabled;
static EVT_WDF_OBJECT_CONTEXT_DESTROY            EvtRxQueueDestroy;

static __forceinline VOID
BnxtRxReturnBufToPool(_In_ BNXT_ADAPTER* adapter, _In_opt_ BNXT_RX_BUF* buf)
{
    if (buf != nullptr) {
        buf->State = BnxtRxBufFree;
        buf->OwnerQueue = 0xFF;
        InterlockedPushEntrySList(&adapter->RxFreeList, &buf->ListEntry);
    }
}

static __forceinline BNXT_RX_BUF*
BnxtRxLookupBuf(_In_ BNXT_ADAPTER* adapter, _In_ UINT32 opaque)
{
    if (adapter->RxBufs == nullptr || opaque >= adapter->RxBufCount)
        return nullptr;
    return &adapter->RxBufs[opaque];
}

static __forceinline VOID
BnxtRxFillHash(
    _In_ const BNXT_RXQUEUE* rxq,
    _In_ UINT32 pktIdx,
    _In_ UINT16 flagsType,
    _In_ UINT32 rssHash,
    _In_ UINT8 rssHashType,
    _Inout_ UINT32* rssHits)
{
    if (!rxq->HashExtension.Enabled)
        return;

    NET_PACKET_HASH* h = NetExtensionGetPacketHash(&rxq->HashExtension, pktIdx);
    *h = {};
    if ((flagsType & RX_PKT_CMPL_FLAGS_RSS_VALID) != 0) {
        h->HashValue = rssHash;
        UINT8 prof = (rssHashType >> 1) & 0x1F;
        switch (prof) {
        case 0: h->ProtocolType = NetPacketHashProtocolTypeIPv4 | NetPacketHashProtocolTypeTcp; break;
        case 1: h->ProtocolType = NetPacketHashProtocolTypeIPv4 | NetPacketHashProtocolTypeUdp; break;
        case 2: h->ProtocolType = NetPacketHashProtocolTypeIPv4; break;
        case 3: h->ProtocolType = NetPacketHashProtocolTypeIPv6 | NetPacketHashProtocolTypeTcp; break;
        case 4: h->ProtocolType = NetPacketHashProtocolTypeIPv6 | NetPacketHashProtocolTypeUdp; break;
        case 5: h->ProtocolType = NetPacketHashProtocolTypeIPv6; break;
        default: h->ProtocolType = NetPacketHashProtocolTypeNone; break;
        }
        (*rssHits)++;
    }
}

static __forceinline VOID
BnxtRxAttachFrag(
    _In_ BNXT_RXQUEUE* rxq,
    _In_ NET_RING* fr,
    _In_ UINT32 fragIdx,
    _In_ BNXT_RX_BUF* buf,
    _In_ UINT16 len)
{
    NET_FRAGMENT* frag = NetRingGetFragmentAtIndex(fr, fragIdx);
    NET_FRAGMENT_VIRTUAL_ADDRESS* va = NetExtensionGetFragmentVirtualAddress(&rxq->VirtualAddressExtension, fragIdx);
    NET_FRAGMENT_RETURN_CONTEXT* rc = NetExtensionGetFragmentReturnContext(&rxq->ReturnContextExtension, fragIdx);

    va->VirtualAddress = buf->VirtAddr;
    rc->Handle = reinterpret_cast<NET_FRAGMENT_RETURN_CONTEXT_HANDLE>(buf);
    frag->Capacity = len;
    frag->ValidLength = len;
    frag->Offset = 0;

    buf->State = BnxtRxBufInOs;
    InterlockedIncrement(&rxq->Adapter->RxOsHeld);
}

static VOID
BnxtRxReclaimQueueBuffers(_In_ BNXT_RXQUEUE* rxq)
{
    BNXT_ADAPTER* adapter = rxq->Adapter;
    if (adapter->RxBufs == nullptr)
        return;

    UINT8 qid = (UINT8)rxq->QueueId;
    for (UINT32 i = 0; i < adapter->RxBufCount; i++) {
        BNXT_RX_BUF* b = &adapter->RxBufs[i];
        if (b->OwnerQueue == qid &&
            (b->State == BnxtRxBufRxRing || b->State == BnxtRxBufAgRing || b->State == BnxtRxBufTpaHeld)) {
            BnxtRxReturnBufToPool(adapter, b);
        }
    }
    rxq->InFlight = 0;
    rxq->AgInFlight = 0;
}

static VOID
BnxtRxTeardownHw(_In_ BNXT_RXQUEUE* rxq)
{
    BNXT_ADAPTER* adapter = rxq->Adapter;

    InterlockedExchange(&rxq->NotifyEnabled, 0);
    if (rxq->QueueId < BNXT_MAX_RX_QUEUES) {
        InterlockedExchangePointer((PVOID*)&adapter->RxQueues[rxq->QueueId], nullptr);
    }

    if (rxq->HwStarted) {
        rxq->HwStarted = FALSE;
        BnxtDbMaskCpNoIdx(adapter, rxq->CpRing.Ring.DoorbellOff);
        if (adapter->HwrmReady && adapter->InD0) {
            if (rxq->QueueId == 0) {
                if (adapter->TpaHwEnabled) {
                    (void)BnxtHwrmVnicTpaCfg(adapter, FALSE);
                }
                adapter->VnicConfigured = FALSE;
                BnxtHwrmL2FilterFree(adapter, &adapter->L2FilterId);
            } else {
                (void)BnxtHwrmApplyRss(adapter);
            }
            BnxtHwrmRingGrpFree(adapter, &rxq->RingGrpId);
            BnxtHwrmRingFree(adapter, HWRM_RING_FREE_INPUT_RING_TYPE_RX, &rxq->AgRing);
            BnxtHwrmRingFree(adapter, HWRM_RING_FREE_INPUT_RING_TYPE_RX, &rxq->RxRing);
            BnxtHwrmRingFree(adapter, HWRM_RING_FREE_INPUT_RING_TYPE_L2_CMPL, &rxq->CpRing.Ring);
            BnxtHwrmStatCtxFree(adapter, &rxq->CpRing);
        }
        /* Hardware rings are stopped; safely return all hardware-owned buffers for this queue */
        BnxtRxReclaimQueueBuffers(rxq);
    }

    if (rxq->TpaInfo != nullptr) {
        ExFreePoolWithTag(rxq->TpaInfo, BNXT_POOL_TAG);
        rxq->TpaInfo = nullptr;
    }

    BnxtFreeDmaBuf(&rxq->AgRing.Dma);
    BnxtFreeDmaBuf(&rxq->RxRing.Dma);
    BnxtFreeDmaBuf(&rxq->CpRing.Ring.Dma);
    BnxtFreeDmaBuf(&rxq->CpRing.StatBuf);
}

static BOOLEAN
BnxtRxHasPendingCmpl(_In_ const BNXT_RXQUEUE* rxq)
{
    if (!rxq->HwStarted || rxq->CpRing.Ring.Dma.VirtAddr == nullptr)
        return FALSE;

    const struct cmpl_base* cmps = static_cast<const struct cmpl_base*>(rxq->CpRing.Ring.Dma.VirtAddr);
    UINT32 nextCons = rxq->CpRing.Cons;
    BOOLEAN nextV = rxq->CpRing.ValidBit;
    BnxtNextCpCons(rxq->CpRing.Ring.RingSize, &nextCons, &nextV);
    return BnxtCmplValid(&cmps[nextCons], nextV);
}

static VOID
BnxtRxPostBuffers(_In_ BNXT_RXQUEUE* rxq)
{
    BNXT_ADAPTER* adapter = rxq->Adapter;
    struct rx_prod_pkt_bd* rxBds = static_cast<struct rx_prod_pkt_bd*>(rxq->RxRing.Dma.VirtAddr);
    struct rx_prod_pkt_bd* agBds = static_cast<struct rx_prod_pkt_bd*>(rxq->AgRing.Dma.VirtAddr);

    UINT32 rxPosted = 0;
    UINT32 agPosted = 0;
    UINT32 maxRx = rxq->RxRing.RingSize - 1;
    UINT32 maxAg = rxq->AgRing.RingSize - 1;

    while (rxq->InFlight < maxRx) {
        PSLIST_ENTRY e = InterlockedPopEntrySList(&adapter->RxFreeList);
        if (e == nullptr) {
            InterlockedIncrement(&adapter->RxPoolEmpty);
            break;
        }
        BNXT_RX_BUF* buf = CONTAINING_RECORD(e, BNXT_RX_BUF, ListEntry);
        buf->OwnerQueue = (UINT8)rxq->QueueId;
        buf->State = BnxtRxBufRxRing;

        struct rx_prod_pkt_bd* bd = &rxBds[rxq->Prod];
        bd->len = BNXT_RX_BUF_SIZE;
        bd->opaque = buf->Index;
        bd->addr = buf->PhysAddr;
        KeMemoryBarrier();
        bd->flags_type = RX_PROD_PKT_BD_TYPE_RX_PROD_PKT;

        rxq->Prod = (rxq->Prod + 1) & rxq->RxRing.RingMask;
        rxq->InFlight++;
        rxPosted++;
    }

    while (rxq->AgInFlight < maxAg) {
        PSLIST_ENTRY e = InterlockedPopEntrySList(&adapter->RxFreeList);
        if (e == nullptr) {
            InterlockedIncrement(&adapter->RxPoolEmpty);
            break;
        }
        BNXT_RX_BUF* buf = CONTAINING_RECORD(e, BNXT_RX_BUF, ListEntry);
        buf->OwnerQueue = (UINT8)rxq->QueueId;
        buf->State = BnxtRxBufAgRing;

        struct rx_prod_pkt_bd* bd = &agBds[rxq->AgProd];
        bd->len = BNXT_RX_BUF_SIZE;
        bd->opaque = buf->Index;
        bd->addr = buf->PhysAddr;
        KeMemoryBarrier();
        bd->flags_type = RX_PROD_AGG_BD_TYPE_RX_PROD_AGG;

        rxq->AgProd = (rxq->AgProd + 1) & rxq->AgRing.RingMask;
        rxq->AgInFlight++;
        agPosted++;
    }

    if (rxPosted > 0 || agPosted > 0) {
        if (rxPosted > 0)
            InterlockedAdd(&adapter->RxPosted, (LONG)rxPosted);
        /* BCM57414 rule: update CP doorbell BEFORE RX/AGG prod doorbells to prevent CP ring overrun */
        BOOLEAN irqEn = (InterlockedCompareExchange(&rxq->NotifyEnabled, 0, 0) != 0);
        BnxtDbWriteCp(adapter, &rxq->CpRing, irqEn);
        if (rxPosted > 0)
            BnxtDbWriteRx(adapter, &rxq->RxRing, rxq->Prod);
        if (agPosted > 0)
            BnxtDbWriteRx(adapter, &rxq->AgRing, rxq->AgProd);
    }
}

static VOID
BnxtRxIndicatePackets(_In_ BNXT_RXQUEUE* rxq)
{
    BNXT_ADAPTER* adapter = rxq->Adapter;
    NET_RING* pr = NetRingCollectionGetPacketRing(rxq->Rings);
    NET_RING* fr = NetRingCollectionGetFragmentRing(rxq->Rings);
    struct cmpl_base* cmps = static_cast<struct cmpl_base*>(rxq->CpRing.Ring.Dma.VirtAddr);

    UINT32 indicated = 0;
    UINT32 csumOk = 0;
    UINT32 rssHits = 0;
    UINT32 rscPkts = 0;
    UINT32 rscSegs = 0;
    BOOLEAN cpAdvanced = FALSE;

    while (pr->BeginIndex != pr->EndIndex) {
        UINT32 c1 = rxq->CpRing.Cons;
        BOOLEAN v1 = rxq->CpRing.ValidBit;
        BnxtNextCpCons(rxq->CpRing.Ring.RingSize, &c1, &v1);

        if (!BnxtCmplValid(&cmps[c1], v1))
            break;

        KeMemoryBarrier();
        UINT16 flagsType = ReadUShortNoFence(reinterpret_cast<const volatile USHORT*>(&cmps[c1].type));
        UINT16 type = flagsType & CMPL_BASE_TYPE_MASK;

        if (type == CMPL_BASE_TYPE_RX_L2 || type == CMPL_BASE_TYPE_RX_L2_V3) {
            UINT32 c2 = c1;
            BOOLEAN v2 = v1;
            BnxtNextCpCons(rxq->CpRing.Ring.RingSize, &c2, &v2);
            if (!BnxtCmplValid(&cmps[c2], v2))
                break;

            KeMemoryBarrier();
            const struct rx_pkt_cmpl* rcp = reinterpret_cast<const struct rx_pkt_cmpl*>(&cmps[c1]);
            const struct rx_pkt_cmpl_hi* rcph = reinterpret_cast<const struct rx_pkt_cmpl_hi*>(&cmps[c2]);

            UINT8 aggBufs = (rcp->agg_bufs_v1 & RX_PKT_CMPL_AGG_BUFS_MASK) >> RX_PKT_CMPL_AGG_BUFS_SFT;
            UINT32 freeFrags = (fr->EndIndex - fr->BeginIndex) & fr->ElementIndexMask;
            if (freeFrags < (UINT32)(1U + aggBufs))
                break;

            UINT32 cEnd = c2;
            BOOLEAN vEnd = v2;
            BOOLEAN allValid = TRUE;
            UINT32 abufIdx[64];
            for (UINT8 a = 0; a < aggBufs; a++) {
                BnxtNextCpCons(rxq->CpRing.Ring.RingSize, &cEnd, &vEnd);
                if (!BnxtCmplValid(&cmps[cEnd], vEnd)) {
                    allValid = FALSE;
                    break;
                }
                if (a < 64) abufIdx[a] = cEnd;
            }
            if (!allValid)
                break;

            KeMemoryBarrier();
            rxq->CpRing.Cons = cEnd;
            rxq->CpRing.ValidBit = vEnd;
            cpAdvanced = TRUE;
            if (rxq->InFlight > 0) rxq->InFlight--;
            if (rxq->AgInFlight >= aggBufs) rxq->AgInFlight -= aggBufs;
            else rxq->AgInFlight = 0;

            BNXT_RX_BUF* startBuf = BnxtRxLookupBuf(adapter, rcp->opaque);
            UINT16 pktLen = rcp->len;
            UINT16 errs = rcph->errors_v2;
            UINT32 flags2 = rcph->flags2;

            BOOLEAN hasErr = ((errs & (RX_PKT_CMPL_ERRORS_BUFFER_ERROR_MASK |
                                       RX_PKT_CMPL_ERRORS_CRC_ERROR)) != 0);

            if (startBuf == nullptr || hasErr || pktLen < 14 || pktLen > BNXT_RX_BUF_SIZE || aggBufs > 64) {
                if (hasErr) InterlockedIncrement(&adapter->RxErrors);
                else if (startBuf == nullptr) InterlockedIncrement(&adapter->RxOpaqueMismatch);
                else InterlockedIncrement(&adapter->RxBadLen);

                BnxtRxReturnBufToPool(adapter, startBuf);
                for (UINT8 a = 0; a < aggBufs && a < 64; a++) {
                    const struct rx_abuf_cmpl* acp = reinterpret_cast<const struct rx_abuf_cmpl*>(&cmps[abufIdx[a]]);
                    BnxtRxReturnBufToPool(adapter, BnxtRxLookupBuf(adapter, acp->opaque));
                }
                continue;
            }

            UINT32 pktIdx = pr->BeginIndex;
            UINT32 firstFragIdx = fr->BeginIndex;
            UINT32 fragCount = 0;

            BnxtRxAttachFrag(rxq, fr, fr->BeginIndex, startBuf, pktLen);
            fr->BeginIndex = NetRingIncrementIndex(fr, fr->BeginIndex);
            fragCount++;

            for (UINT8 a = 0; a < aggBufs; a++) {
                const struct rx_abuf_cmpl* acp = reinterpret_cast<const struct rx_abuf_cmpl*>(&cmps[abufIdx[a]]);
                BNXT_RX_BUF* ab = BnxtRxLookupBuf(adapter, acp->opaque);
                if (ab != nullptr && acp->len > 0 && acp->len <= BNXT_RX_BUF_SIZE) {
                    BnxtRxAttachFrag(rxq, fr, fr->BeginIndex, ab, acp->len);
                    fr->BeginIndex = NetRingIncrementIndex(fr, fr->BeginIndex);
                    fragCount++;
                } else {
                    BnxtRxReturnBufToPool(adapter, ab);
                }
            }

            NET_PACKET* pkt = NetRingGetPacketAtIndex(pr, pktIdx);
            pkt->FragmentIndex = firstFragIdx;
            pkt->FragmentCount = (UINT16)fragCount;
            pkt->Ignore = 0;
            pkt->Layout = {};

            UINT16 itype = flagsType & RX_PKT_CMPL_FLAGS_ITYPE_MASK;
            BOOLEAN isIpv6 = (flags2 & RX_PKT_CMPL_FLAGS2_IP_TYPE) != 0;

            pkt->Layout.Layer2Type = NetPacketLayer2TypeEthernet;
            if (itype == RX_PKT_CMPL_FLAGS_ITYPE_IP ||
                itype == RX_PKT_CMPL_FLAGS_ITYPE_TCP ||
                itype == RX_PKT_CMPL_FLAGS_ITYPE_UDP ||
                itype == RX_PKT_CMPL_FLAGS_ITYPE_ICMP) {
                pkt->Layout.Layer3Type = isIpv6
                    ? NetPacketLayer3TypeIPv6UnspecifiedExtensions
                    : NetPacketLayer3TypeIPv4UnspecifiedOptions;
                if (itype == RX_PKT_CMPL_FLAGS_ITYPE_TCP)
                    pkt->Layout.Layer4Type = NetPacketLayer4TypeTcp;
                else if (itype == RX_PKT_CMPL_FLAGS_ITYPE_UDP)
                    pkt->Layout.Layer4Type = NetPacketLayer4TypeUdp;
            }

            if (rxq->ChecksumExtension.Enabled) {
                NET_PACKET_CHECKSUM* csum = NetExtensionGetPacketChecksum(&rxq->ChecksumExtension, pktIdx);
                *csum = {};
                if (adapter->RxIpCsum && !isIpv6 && (flags2 & RX_PKT_CMPL_FLAGS2_IP_CS_CALC) != 0) {
                    csum->Layer3 = (errs & RX_PKT_CMPL_ERRORS_IP_CS_ERROR)
                        ? NetPacketRxChecksumEvaluationInvalid
                        : NetPacketRxChecksumEvaluationValid;
                    if (csum->Layer3 == NetPacketRxChecksumEvaluationValid) csumOk++;
                }
                if ((flags2 & RX_PKT_CMPL_FLAGS2_L4_CS_CALC) != 0 &&
                    ((itype == RX_PKT_CMPL_FLAGS_ITYPE_TCP && adapter->RxTcpCsum) ||
                     (itype == RX_PKT_CMPL_FLAGS_ITYPE_UDP && adapter->RxUdpCsum))) {
                    csum->Layer4 = (errs & RX_PKT_CMPL_ERRORS_L4_CS_ERROR)
                        ? NetPacketRxChecksumEvaluationInvalid
                        : NetPacketRxChecksumEvaluationValid;
                    if (csum->Layer4 == NetPacketRxChecksumEvaluationValid) csumOk++;
                }
            }

            BnxtRxFillHash(rxq, pktIdx, flagsType, rcp->rss_hash, rcp->rss_hash_type, &rssHits);

            if (rxq->RscExtension.Enabled) {
                NET_PACKET_RSC* rsc = NetExtensionGetPacketRsc(&rxq->RscExtension, pktIdx);
                *rsc = {};
            }

            pr->BeginIndex = NetRingIncrementIndex(pr, pktIdx);
            indicated++;
        } else if (type == CMPL_BASE_TYPE_RX_TPA_START || type == CMPL_BASE_TYPE_RX_TPA_START_V3) {
            UINT32 c2 = c1;
            BOOLEAN v2 = v1;
            BnxtNextCpCons(rxq->CpRing.Ring.RingSize, &c2, &v2);
            if (!BnxtCmplValid(&cmps[c2], v2))
                break;

            KeMemoryBarrier();
            const struct rx_tpa_start_cmpl* rtpa = reinterpret_cast<const struct rx_tpa_start_cmpl*>(&cmps[c1]);
            const struct rx_tpa_start_cmpl_hi* rtpah = reinterpret_cast<const struct rx_tpa_start_cmpl_hi*>(&cmps[c2]);

            rxq->CpRing.Cons = c2;
            rxq->CpRing.ValidBit = v2;
            cpAdvanced = TRUE;
            if (rxq->InFlight > 0) rxq->InFlight--;

            UINT8 aggId = (UINT8)((rtpa->agg_id & RX_TPA_START_CMPL_AGG_ID_MASK) >> RX_TPA_START_CMPL_AGG_ID_SFT);
            BNXT_RX_BUF* buf = BnxtRxLookupBuf(adapter, rtpa->opaque);
            if (rxq->TpaInfo != nullptr && aggId < BNXT_MAX_TPA && buf != nullptr) {
                BNXT_TPA_INFO* tpa = &rxq->TpaInfo[aggId];
                if (tpa->Active) {
                    BnxtRxReturnBufToPool(adapter, BnxtRxLookupBuf(adapter, tpa->BufIndex));
                }
                tpa->Active = TRUE;
                tpa->FlagsType = rtpa->flags_type;
                tpa->Len = rtpa->len;
                tpa->RssHashType = rtpa->rss_hash_type;
                tpa->RssHash = rtpa->rss_hash;
                tpa->Flags2 = rtpah->flags2;
                tpa->BufIndex = rtpa->opaque;
                buf->State = BnxtRxBufTpaHeld;
            } else {
                BnxtRxReturnBufToPool(adapter, buf);
            }
        } else if (type == CMPL_BASE_TYPE_RX_TPA_END) {
            UINT32 c2 = c1;
            BOOLEAN v2 = v1;
            BnxtNextCpCons(rxq->CpRing.Ring.RingSize, &c2, &v2);
            if (!BnxtCmplValid(&cmps[c2], v2))
                break;

            KeMemoryBarrier();
            const struct rx_tpa_end_cmpl* agend = reinterpret_cast<const struct rx_tpa_end_cmpl*>(&cmps[c1]);
            const struct rx_tpa_end_cmpl_hi* agendHi = reinterpret_cast<const struct rx_tpa_end_cmpl_hi*>(&cmps[c2]);

            UINT8 aggBufs = (agend->agg_bufs_v1 & RX_TPA_END_CMPL_AGG_BUFS_MASK) >> RX_TPA_END_CMPL_AGG_BUFS_SFT;
            UINT32 needFrags = 1U + (UINT32)aggBufs + ((agend->len > 0) ? 1U : 0U);
            UINT32 freeFrags = (fr->EndIndex - fr->BeginIndex) & fr->ElementIndexMask;
            if (freeFrags < needFrags)
                break;

            UINT32 cEnd = c2;
            BOOLEAN vEnd = v2;
            BOOLEAN allValid = TRUE;
            UINT32 abufIdx[64];
            for (UINT8 a = 0; a < aggBufs; a++) {
                BnxtNextCpCons(rxq->CpRing.Ring.RingSize, &cEnd, &vEnd);
                if (!BnxtCmplValid(&cmps[cEnd], vEnd)) {
                    allValid = FALSE;
                    break;
                }
                if (a < 64) abufIdx[a] = cEnd;
            }
            if (!allValid)
                break;

            KeMemoryBarrier();
            rxq->CpRing.Cons = cEnd;
            rxq->CpRing.ValidBit = vEnd;
            cpAdvanced = TRUE;
            if (rxq->InFlight > 0) rxq->InFlight--;
            if (rxq->AgInFlight >= aggBufs) rxq->AgInFlight -= aggBufs;
            else rxq->AgInFlight = 0;

            UINT8 aggId = (UINT8)((agend->agg_id & RX_TPA_END_CMPL_AGG_ID_MASK) >> RX_TPA_END_CMPL_AGG_ID_SFT);
            BNXT_TPA_INFO* tpa = (rxq->TpaInfo != nullptr && aggId < BNXT_MAX_TPA) ? &rxq->TpaInfo[aggId] : nullptr;
            BNXT_RX_BUF* startBuf = (tpa != nullptr && tpa->Active) ? BnxtRxLookupBuf(adapter, tpa->BufIndex) : nullptr;
            BNXT_RX_BUF* endBuf = BnxtRxLookupBuf(adapter, agend->opaque);

            BOOLEAN hasErr = ((agend->flags_type & RX_TPA_END_CMPL_FLAGS_ERROR) != 0) ||
                             ((agendHi->errors_v2 & RX_TPA_END_CMPL_ERRORS_BUFFER_ERROR_MASK) != 0);

            if (tpa == nullptr || !tpa->Active || startBuf == nullptr || hasErr ||
                tpa->Len < 14 || tpa->Len > BNXT_RX_BUF_SIZE || aggBufs > 64) {
                if (hasErr) InterlockedIncrement(&adapter->RxErrors);
                else InterlockedIncrement(&adapter->RxOpaqueMismatch);

                if (tpa != nullptr) tpa->Active = FALSE;
                BnxtRxReturnBufToPool(adapter, startBuf);
                BnxtRxReturnBufToPool(adapter, endBuf);
                for (UINT8 a = 0; a < aggBufs && a < 64; a++) {
                    const struct rx_abuf_cmpl* acp = reinterpret_cast<const struct rx_abuf_cmpl*>(&cmps[abufIdx[a]]);
                    BnxtRxReturnBufToPool(adapter, BnxtRxLookupBuf(adapter, acp->opaque));
                }
                continue;
            }

            UINT32 pktIdx = pr->BeginIndex;
            UINT32 firstFragIdx = fr->BeginIndex;
            UINT32 fragCount = 0;

            /* Capture first multi-segment TPA completion metadata for diagnostics */
            if (agend->tpa_segs > 1 && adapter->DbgTpaLen == 0) {
                adapter->DbgTpaFlags = tpa->FlagsType;
                adapter->DbgTpaLen = tpa->Len;
                adapter->DbgTpaEndLen = agend->len;
                adapter->DbgTpaSegLen = agendHi->tpa_seg_len;
                adapter->DbgTpaSegs = agend->tpa_segs;
                adapter->DbgTpaAggBufs = aggBufs;
                if (aggBufs > 0) {
                    const struct rx_abuf_cmpl* a0 = reinterpret_cast<const struct rx_abuf_cmpl*>(&cmps[abufIdx[0]]);
                    adapter->DbgTpaAbuf0Len = a0->len;
                }
                const UINT8* pktBytes = static_cast<const UINT8*>(startBuf->VirtAddr);
                if (tpa->Len >= 34 && pktBytes[12] == 0x08 && pktBytes[13] == 0x00) {
                    adapter->DbgTpaIpTot = (UINT16)(((UINT16)pktBytes[16] << 8) | pktBytes[17]);
                }
            }

            /* First fragment: coalesced headers + initial payload from RX ring */
            BnxtRxAttachFrag(rxq, fr, fr->BeginIndex, startBuf, tpa->Len);
            fr->BeginIndex = NetRingIncrementIndex(fr, fr->BeginIndex);
            fragCount++;

            /* Middle fragments: coalesced payload pages from RX AGG ring */
            for (UINT8 a = 0; a < aggBufs; a++) {
                const struct rx_abuf_cmpl* acp = reinterpret_cast<const struct rx_abuf_cmpl*>(&cmps[abufIdx[a]]);
                BNXT_RX_BUF* ab = BnxtRxLookupBuf(adapter, acp->opaque);
                if (ab != nullptr && acp->len > 0 && acp->len <= BNXT_RX_BUF_SIZE) {
                    BnxtRxAttachFrag(rxq, fr, fr->BeginIndex, ab, acp->len);
                    fr->BeginIndex = NetRingIncrementIndex(fr, fr->BeginIndex);
                    fragCount++;
                } else {
                    BnxtRxReturnBufToPool(adapter, ab);
                }
            }

            /* Trailing BD from TPA_END: usually len == 0 (return immediately to pool) */
            if (endBuf != nullptr && agend->len > 0 && agend->len <= BNXT_RX_BUF_SIZE) {
                BnxtRxAttachFrag(rxq, fr, fr->BeginIndex, endBuf, agend->len);
                fr->BeginIndex = NetRingIncrementIndex(fr, fr->BeginIndex);
                fragCount++;
            } else {
                BnxtRxReturnBufToPool(adapter, endBuf);
            }

            NET_PACKET* pkt = NetRingGetPacketAtIndex(pr, pktIdx);
            pkt->FragmentIndex = firstFragIdx;
            pkt->FragmentCount = (UINT16)fragCount;
            pkt->Ignore = 0;
            pkt->Layout = {};

            BOOLEAN isIpv6 = (tpa->Flags2 & RX_TPA_START_CMPL_FLAGS2_IP_TYPE) != 0;
            pkt->Layout.Layer2Type = NetPacketLayer2TypeEthernet;
            pkt->Layout.Layer2HeaderLength = 14;
            if (isIpv6) {
                pkt->Layout.Layer3Type = NetPacketLayer3TypeIPv6NoExtensions;
                pkt->Layout.Layer3HeaderLength = 40;
            } else {
                pkt->Layout.Layer3Type = NetPacketLayer3TypeIPv4NoOptions;
                pkt->Layout.Layer3HeaderLength = 20;
            }
            pkt->Layout.Layer4Type = NetPacketLayer4TypeTcp;
            {
                const UINT8* pb = static_cast<const UINT8*>(startBuf->VirtAddr);
                UINT32 tcpOff = isIpv6 ? 54U : 34U;
                if (tpa->Len >= tcpOff + 20U) {
                    UINT8 dataOff = (pb[tcpOff + 12] >> 4) * 4U;
                    if (dataOff >= 20U && dataOff <= 60U)
                        pkt->Layout.Layer4HeaderLength = dataOff;
                    else
                        pkt->Layout.Layer4HeaderLength = 20;
                } else {
                    pkt->Layout.Layer4HeaderLength = 20;
                }
            }

            if (rxq->ChecksumExtension.Enabled) {
                NET_PACKET_CHECKSUM* csum = NetExtensionGetPacketChecksum(&rxq->ChecksumExtension, pktIdx);
                *csum = {};
                if (adapter->RxIpCsum && !isIpv6 && (tpa->Flags2 & RX_TPA_START_CMPL_FLAGS2_IP_CS_CALC) != 0) {
                    csum->Layer3 = NetPacketRxChecksumEvaluationValid;
                    csumOk++;
                }
                if (adapter->RxTcpCsum && (tpa->Flags2 & RX_TPA_START_CMPL_FLAGS2_L4_CS_CALC) != 0) {
                    csum->Layer4 = NetPacketRxChecksumEvaluationValid;
                    csumOk++;
                }
            }

            BnxtRxFillHash(rxq, pktIdx, tpa->FlagsType, tpa->RssHash, tpa->RssHashType, &rssHits);

            if (rxq->RscExtension.Enabled) {
                NET_PACKET_RSC* rsc = NetExtensionGetPacketRsc(&rxq->RscExtension, pktIdx);
                *rsc = {};
                if (agend->tpa_segs > 1) {
                    rsc->TCP.CoalescedSegmentCount = agend->tpa_segs;
                    rsc->TCP.DuplicateAckCount = (UINT16)(agendHi->tpa_dup_acks & RX_TPA_END_CMPL_TPA_DUP_ACKS_MASK);
                    rscPkts++;
                    rscSegs += agend->tpa_segs;
                }
            }

            tpa->Active = FALSE;
            pr->BeginIndex = NetRingIncrementIndex(pr, pktIdx);
            indicated++;
        } else {
            UINT32 cEnd = c1;
            BOOLEAN vEnd = v1;
            if ((type & 1) != 0) {
                BnxtNextCpCons(rxq->CpRing.Ring.RingSize, &cEnd, &vEnd);
                if (!BnxtCmplValid(&cmps[cEnd], vEnd))
                    break;
            }
            rxq->CpRing.Cons = cEnd;
            rxq->CpRing.ValidBit = vEnd;
            cpAdvanced = TRUE;
        }
    }

    if (indicated > 0) {
        InterlockedAdd(&adapter->RxIndicated, (LONG)indicated);
        if (rxq->QueueId < BNXT_MAX_RX_QUEUES)
            InterlockedAdd(&adapter->RxQIndicated[rxq->QueueId], (LONG)indicated);
        if (csumOk > 0)  InterlockedAdd(&adapter->RxCsumOk, (LONG)csumOk);
        if (rssHits > 0) InterlockedAdd(&adapter->RxRssHits, (LONG)rssHits);
        if (rscPkts > 0) {
            InterlockedAdd(&adapter->RxRscPkts, (LONG)rscPkts);
            InterlockedAdd(&adapter->RxRscSegs, (LONG)rscSegs);
        }
    }
    if (cpAdvanced) {
        BOOLEAN irqEn = (InterlockedCompareExchange(&rxq->NotifyEnabled, 0, 0) != 0);
        BnxtDbWriteCp(adapter, &rxq->CpRing, irqEn);
    }
}

_Use_decl_annotations_
static VOID
EvtRxQueueStart(_In_ NETPACKETQUEUE queue)
{
    BNXT_RXQUEUE* rxq = BnxtGetRxQueueContext(queue);
    BNXT_ADAPTER* adapter = rxq->Adapter;
    NTSTATUS status = STATUS_SUCCESS;
    UINT16 logicalId = 0;
    UINT16 agLogicalId = 0;

    BNXT_LOG("EvtRxQueueStart q=%lu", rxq->QueueId);

    if (adapter->MsiInterruptCount >= 1 + adapter->NumRxQueues) {
        logicalId = (UINT16)(1 + rxq->QueueId);
    } else if (adapter->MsiInterruptCount >= 2) {
        logicalId = 1;
    } else {
        logicalId = 0;
    }
    agLogicalId = (UINT16)(1 + adapter->NumRxQueues + adapter->NumTxQueues + rxq->QueueId);

    rxq->Prod = 0;
    rxq->InFlight = 0;
    rxq->AgProd = 0;
    rxq->AgInFlight = 0;
    rxq->FragRingSize = NetRingCollectionGetFragmentRing(rxq->Rings)->NumberOfElements;
    rxq->RingGrpId = BNXT_NA_U16;
    InterlockedExchange(&rxq->NotifyEnabled, 0);

    rxq->TpaInfo = static_cast<BNXT_TPA_INFO*>(ExAllocatePool2(
        POOL_FLAG_NON_PAGED, BNXT_MAX_TPA * sizeof(BNXT_TPA_INFO), BNXT_POOL_TAG));
    if (rxq->TpaInfo == nullptr) {
        status = STATUS_INSUFFICIENT_RESOURCES;
        goto Fail;
    }

    rxq->CpRing.StatCtxId = BNXT_NA_U32;
    rxq->CpRing.Cons = BNXT_NA_U32;
    rxq->CpRing.ValidBit = TRUE;
    rxq->CpRing.Ring.RingSize = BNXT_RX_CP_RING_SIZE;
    rxq->CpRing.Ring.RingMask = BNXT_RX_CP_RING_SIZE - 1;
    rxq->CpRing.Ring.LogicalId = logicalId;
    rxq->CpRing.Ring.DoorbellOff = logicalId * 0x80;
    rxq->CpRing.Ring.PhysId = BNXT_NA_U16;

    rxq->RxRing.RingSize = BNXT_RX_RING_SIZE;
    rxq->RxRing.RingMask = BNXT_RX_RING_SIZE - 1;
    rxq->RxRing.LogicalId = logicalId;
    rxq->RxRing.DoorbellOff = logicalId * 0x80;
    rxq->RxRing.PhysId = BNXT_NA_U16;

    rxq->AgRing.RingSize = BNXT_RX_AGG_RING_SIZE;
    rxq->AgRing.RingMask = BNXT_RX_AGG_RING_SIZE - 1;
    rxq->AgRing.LogicalId = agLogicalId;
    rxq->AgRing.DoorbellOff = agLogicalId * 0x80;
    rxq->AgRing.PhysId = BNXT_NA_U16;

    GOTO_IF_NOT_NT_SUCCESS(Fail, status, BnxtAllocDmaBuf(adapter, 4096, &rxq->CpRing.StatBuf));
    GOTO_IF_NOT_NT_SUCCESS(Fail, status,
        BnxtAllocDmaBuf(adapter, BNXT_RX_CP_RING_SIZE * sizeof(struct cmpl_base), &rxq->CpRing.Ring.Dma));
    GOTO_IF_NOT_NT_SUCCESS(Fail, status,
        BnxtAllocDmaBuf(adapter, BNXT_RX_RING_SIZE * sizeof(struct rx_prod_pkt_bd), &rxq->RxRing.Dma));
    GOTO_IF_NOT_NT_SUCCESS(Fail, status,
        BnxtAllocDmaBuf(adapter, BNXT_RX_AGG_RING_SIZE * sizeof(struct rx_prod_pkt_bd), &rxq->AgRing.Dma));

    BnxtMarkCpInvalid(&rxq->CpRing);

    GOTO_IF_NOT_NT_SUCCESS(Fail, status, BnxtHwrmStatCtxAlloc(adapter, &rxq->CpRing));
    GOTO_IF_NOT_NT_SUCCESS(Fail, status,
        BnxtHwrmRingAlloc(adapter, HWRM_RING_ALLOC_INPUT_RING_TYPE_L2_CMPL,
            &rxq->CpRing.Ring, BNXT_NA_U16, BNXT_NA_U32, 0));
    (void)BnxtHwrmRingCoalCfg(adapter, rxq->CpRing.Ring.PhysId, TRUE);
    GOTO_IF_NOT_NT_SUCCESS(Fail, status,
        BnxtHwrmRingAlloc(adapter, HWRM_RING_ALLOC_INPUT_RING_TYPE_RX,
            &rxq->RxRing, BNXT_NA_U16, BNXT_NA_U32, 0));
    BnxtDbWriteRx(adapter, &rxq->RxRing, 0);

    /* P4 (BCM57414) allocates AGG ring using RING_TYPE_RX and links via RING_GRP_ALLOC.ar */
    GOTO_IF_NOT_NT_SUCCESS(Fail, status,
        BnxtHwrmRingAlloc(adapter, HWRM_RING_ALLOC_INPUT_RING_TYPE_RX,
            &rxq->AgRing, BNXT_NA_U16, BNXT_NA_U32, 0));
    BnxtDbWriteRx(adapter, &rxq->AgRing, 0);

    GOTO_IF_NOT_NT_SUCCESS(Fail, status,
        BnxtHwrmRingGrpAlloc(adapter, rxq->CpRing.Ring.PhysId, rxq->RxRing.PhysId,
            rxq->AgRing.PhysId, rxq->CpRing.StatCtxId, &rxq->RingGrpId));

    rxq->HwStarted = TRUE;
    if (rxq->QueueId < BNXT_MAX_RX_QUEUES) {
        InterlockedExchangePointer((PVOID*)&adapter->RxQueues[rxq->QueueId], rxq);
    }

    /* Configure adapter-wide VNIC, RSS indirection table, and TPA/RSC */
    GOTO_IF_NOT_NT_SUCCESS(Fail, status, BnxtHwrmApplyRss(adapter));

    if (rxq->QueueId == 0) {
        if (adapter->L2FilterId == BNXT_NA_U64) {
            GOTO_IF_NOT_NT_SUCCESS(Fail, status,
                BnxtHwrmL2FilterAlloc(adapter, adapter->VnicId,
                    adapter->CurrentAddress.Address, &adapter->L2FilterId));
        }
        GOTO_IF_NOT_NT_SUCCESS(Fail, status,
            BnxtHwrmSetRxMask(adapter, adapter->VnicId, adapter->DesiredRxMask));
    }

    BnxtDbWriteCp(adapter, &rxq->CpRing, FALSE);
    BnxtRxPostBuffers(rxq);

    BNXT_LOG("EvtRxQueueStart q=%lu OK: vec=%u cp=%u rx=%u ag=%u(id=%u) grp=%u vnic=%u tpa=%u",
        rxq->QueueId, logicalId, rxq->CpRing.Ring.PhysId, rxq->RxRing.PhysId,
        rxq->AgRing.PhysId, agLogicalId, rxq->RingGrpId, adapter->VnicId, adapter->TpaHwEnabled ? 1U : 0U);
    return;

Fail:
    BNXT_ERR("EvtRxQueueStart q=%lu failed: 0x%08X", rxq->QueueId, status);
    BnxtRxTeardownHw(rxq);
}

_Use_decl_annotations_
static VOID
EvtRxQueueStop(_In_ NETPACKETQUEUE queue)
{
    BNXT_RXQUEUE* rxq = BnxtGetRxQueueContext(queue);
    BNXT_LOG("EvtRxQueueStop q=%lu", rxq->QueueId);
    BnxtRxTeardownHw(rxq);
}

_Use_decl_annotations_
static VOID
EvtRxQueueAdvance(_In_ NETPACKETQUEUE queue)
{
    BNXT_RXQUEUE* rxq = BnxtGetRxQueueContext(queue);
    if (!rxq->HwStarted || rxq->Adapter->AdapterStopping)
        return;

    BnxtRxIndicatePackets(rxq);
    BnxtRxPostBuffers(rxq);
}

_Use_decl_annotations_
static VOID
EvtRxQueueCancel(_In_ NETPACKETQUEUE queue)
{
    BNXT_RXQUEUE* rxq = BnxtGetRxQueueContext(queue);
    NET_RING* pr = NetRingCollectionGetPacketRing(rxq->Rings);
    NET_RING* fr = NetRingCollectionGetFragmentRing(rxq->Rings);

    while (pr->BeginIndex != pr->EndIndex) {
        NET_PACKET* pkt = NetRingGetPacketAtIndex(pr, pr->BeginIndex);
        pkt->Ignore = 1;
        pkt->FragmentCount = 0;
        pr->BeginIndex = NetRingIncrementIndex(pr, pr->BeginIndex);
    }
    fr->BeginIndex = fr->EndIndex;
}

_Use_decl_annotations_
static VOID
EvtRxQueueSetNotificationEnabled(_In_ NETPACKETQUEUE queue, _In_ BOOLEAN notificationEnabled)
{
    BNXT_RXQUEUE* rxq = BnxtGetRxQueueContext(queue);
    BNXT_ADAPTER* adapter = rxq->Adapter;

    if (!rxq->HwStarted)
        return;

    if (notificationEnabled) {
        if (adapter->AdapterStopping || !adapter->InD0)
            return;
        InterlockedExchange(&rxq->NotifyEnabled, 1);
        BnxtDbWriteCp(adapter, &rxq->CpRing, TRUE);
        if (BnxtRxHasPendingCmpl(rxq)) {
            if (InterlockedExchange(&rxq->NotifyEnabled, 0) != 0) {
                BnxtDbWriteCp(adapter, &rxq->CpRing, FALSE);
                NetRxQueueNotifyMoreReceivedPacketsAvailable(queue);
            }
        }
    } else {
        InterlockedExchange(&rxq->NotifyEnabled, 0);
        if (adapter->InD0)
            BnxtDbWriteCp(adapter, &rxq->CpRing, FALSE);
    }
}

_Use_decl_annotations_
static VOID
EvtRxQueueDestroy(_In_ WDFOBJECT object)
{
    BNXT_RXQUEUE* rxq = BnxtGetRxQueueContext(object);
    BnxtRxTeardownHw(rxq);
}

_Use_decl_annotations_
NTSTATUS
EvtAdapterCreateRxQueue(
    _In_ NETADAPTER netAdapter,
    _Inout_ NETRXQUEUE_INIT* rxQueueInit)
{
    BNXT_ADAPTER* adapter = BnxtGetAdapterContext(netAdapter);
    NTSTATUS status = STATUS_SUCCESS;

    const ULONG queueId = NetRxQueueInitGetQueueId(rxQueueInit);
    if (queueId >= BNXT_MAX_RX_QUEUES)
        return STATUS_INVALID_PARAMETER;

    NET_PACKET_QUEUE_CONFIG cfg;
    NET_PACKET_QUEUE_CONFIG_INIT(&cfg, EvtRxQueueAdvance, EvtRxQueueSetNotificationEnabled, EvtRxQueueCancel);
    cfg.EvtStart = EvtRxQueueStart;
    cfg.EvtStop = EvtRxQueueStop;

    WDF_OBJECT_ATTRIBUTES attrs;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, BNXT_RXQUEUE);
    attrs.EvtDestroyCallback = EvtRxQueueDestroy;

    NETPACKETQUEUE queue = WDF_NO_HANDLE;
    BNXT_RXQUEUE* rxq = nullptr;
    GOTO_IF_NOT_NT_SUCCESS(Exit, status, NetRxQueueCreate(rxQueueInit, &attrs, &cfg, &queue));

    rxq = BnxtGetRxQueueContext(queue);
    RtlZeroMemory(rxq, sizeof(*rxq));
    rxq->Adapter = adapter;
    rxq->Queue = queue;
    rxq->QueueId = queueId;
    rxq->Rings = NetRxQueueGetRingCollection(queue);
    rxq->RingGrpId = BNXT_NA_U16;

    NET_EXTENSION_QUERY vq;
    NET_EXTENSION_QUERY_INIT(&vq, NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_NAME,
        NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_VERSION_1, NetExtensionTypeFragment);
    NetRxQueueGetExtension(queue, &vq, &rxq->VirtualAddressExtension);

    NET_EXTENSION_QUERY rcq;
    NET_EXTENSION_QUERY_INIT(&rcq, NET_FRAGMENT_EXTENSION_RETURN_CONTEXT_NAME,
        NET_FRAGMENT_EXTENSION_RETURN_CONTEXT_VERSION_1, NetExtensionTypeFragment);
    NetRxQueueGetExtension(queue, &rcq, &rxq->ReturnContextExtension);

    NET_EXTENSION_QUERY cq;
    NET_EXTENSION_QUERY_INIT(&cq, NET_PACKET_EXTENSION_CHECKSUM_NAME,
        NET_PACKET_EXTENSION_CHECKSUM_VERSION_1, NetExtensionTypePacket);
    NetRxQueueGetExtension(queue, &cq, &rxq->ChecksumExtension);

    NET_EXTENSION_QUERY hq;
    NET_EXTENSION_QUERY_INIT(&hq, NET_PACKET_EXTENSION_HASH_NAME,
        NET_PACKET_EXTENSION_HASH_VERSION_1, NetExtensionTypePacket);
    NetRxQueueGetExtension(queue, &hq, &rxq->HashExtension);

    NET_EXTENSION_QUERY rscq;
    NET_EXTENSION_QUERY_INIT(&rscq, NET_PACKET_EXTENSION_RSC_NAME,
        NET_PACKET_EXTENSION_RSC_VERSION_1, NetExtensionTypePacket);
    NetRxQueueGetExtension(queue, &rscq, &rxq->RscExtension);

Exit:
    return status;
}
