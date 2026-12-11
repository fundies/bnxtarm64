// SPDX-License-Identifier: BSD-2-Clause
// Copyright (c) 2026 Greg Williamson

#include "precomp.h"
#include "trace.h"
#include "bnxt_adapter.h"
#include "hwrm.h"

static EVT_PACKET_QUEUE_START                    EvtTxQueueStart;
static EVT_PACKET_QUEUE_STOP                     EvtTxQueueStop;
static EVT_PACKET_QUEUE_ADVANCE                  EvtTxQueueAdvance;
static EVT_PACKET_QUEUE_CANCEL                   EvtTxQueueCancel;
static EVT_PACKET_QUEUE_SET_NOTIFICATION_ENABLED EvtTxQueueSetNotificationEnabled;
static EVT_WDF_OBJECT_CONTEXT_DESTROY            EvtTxQueueDestroy;

static UINT16
BnxtTxLengthHint(_In_ UINT32 totalLen)
{
    if (totalLen < 512)  return TX_BD_SHORT_FLAGS_LHINT_LT512;
    if (totalLen < 1024) return TX_BD_SHORT_FLAGS_LHINT_LT1K;
    if (totalLen < 2048) return TX_BD_SHORT_FLAGS_LHINT_LT2K;
    return TX_BD_SHORT_FLAGS_LHINT_GTE2K;
}

static VOID
BnxtTxTeardownHw(_In_ BNXT_TXQUEUE* txq)
{
    BNXT_ADAPTER* adapter = txq->Adapter;

    InterlockedExchange(&txq->NotifyEnabled, 0);
    if (txq->QueueId < BNXT_MAX_TX_QUEUES) {
        InterlockedExchangePointer((PVOID*)&adapter->TxQueues[txq->QueueId], nullptr);
    }

    if (txq->HwStarted) {
        txq->HwStarted = FALSE;
        BnxtDbMaskCpNoIdx(adapter, txq->CpRing.Ring.DoorbellOff);
        if (adapter->HwrmReady && adapter->InD0) {
            BnxtHwrmRingFree(adapter, HWRM_RING_FREE_INPUT_RING_TYPE_TX, &txq->TxRing);
            BnxtHwrmRingFree(adapter, HWRM_RING_FREE_INPUT_RING_TYPE_L2_CMPL, &txq->CpRing.Ring);
            BnxtHwrmStatCtxFree(adapter, &txq->CpRing);
        }
    }

    if (txq->PktBdCounts != nullptr) {
        ExFreePoolWithTag(txq->PktBdCounts, BNXT_POOL_TAG);
        txq->PktBdCounts = nullptr;
    }
    BnxtFreeDmaBuf(&txq->PadBuf);
    BnxtFreeDmaBuf(&txq->TxRing.Dma);
    BnxtFreeDmaBuf(&txq->CpRing.Ring.Dma);
    BnxtFreeDmaBuf(&txq->CpRing.StatBuf);
}

static BOOLEAN
BnxtTxHasPendingCmpl(_In_ const BNXT_TXQUEUE* txq)
{
    if (!txq->HwStarted || txq->CpRing.Ring.Dma.VirtAddr == nullptr)
        return FALSE;

    const struct cmpl_base* cmps = static_cast<const struct cmpl_base*>(txq->CpRing.Ring.Dma.VirtAddr);
    UINT32 nextCons = txq->CpRing.Cons;
    BOOLEAN nextV = txq->CpRing.ValidBit;
    BnxtNextCpCons(txq->CpRing.Ring.RingSize, &nextCons, &nextV);
    return BnxtCmplValid(&cmps[nextCons], nextV);
}

static VOID
BnxtTxCompletePackets(_In_ BNXT_TXQUEUE* txq)
{
    BNXT_ADAPTER* adapter = txq->Adapter;
    NET_RING* pr = NetRingCollectionGetPacketRing(txq->Rings);
    NET_RING* fr = NetRingCollectionGetFragmentRing(txq->Rings);
    struct cmpl_base* cmps = static_cast<struct cmpl_base*>(txq->CpRing.Ring.Dma.VirtAddr);

    UINT32 completed = 0;
    BOOLEAN cpAdvanced = FALSE;

    while (pr->BeginIndex != pr->NextIndex) {
        UINT32 c1 = txq->CpRing.Cons;
        BOOLEAN v1 = txq->CpRing.ValidBit;
        BnxtNextCpCons(txq->CpRing.Ring.RingSize, &c1, &v1);

        if (!BnxtCmplValid(&cmps[c1], v1))
            break;

        KeMemoryBarrier();
        const struct tx_cmpl* tc = reinterpret_cast<const struct tx_cmpl*>(&cmps[c1]);
        UINT16 type = ReadUShortNoFence(reinterpret_cast<const volatile USHORT*>(&tc->flags_type)) & TX_CMPL_TYPE_MASK;

        txq->CpRing.Cons = c1;
        txq->CpRing.ValidBit = v1;
        cpAdvanced = TRUE;

        if (type == TX_CMPL_TYPE_TX_L2) {
            UINT16 errV = tc->errors_v;
            if ((errV & TX_CMPL_ERRORS_BUFFER_ERROR_MASK) != 0)
                InterlockedIncrement(&adapter->TxErrors);

            NET_PACKET* pkt = NetRingGetPacketAtIndex(pr, pr->BeginIndex);
            UINT16 bdsUsed = txq->PktBdCounts[pr->BeginIndex];
            txq->PktBdCounts[pr->BeginIndex] = 0;
            txq->FreeBds += bdsUsed;

            fr->BeginIndex = NetRingAdvanceIndex(fr, pkt->FragmentIndex, pkt->FragmentCount);
            pr->BeginIndex = NetRingIncrementIndex(pr, pr->BeginIndex);
            completed++;
        } else if ((type & 1) != 0) {
            BnxtNextCpCons(txq->CpRing.Ring.RingSize, &txq->CpRing.Cons, &txq->CpRing.ValidBit);
        }
    }

    while (pr->BeginIndex != pr->NextIndex) {
        NET_PACKET* pkt = NetRingGetPacketAtIndex(pr, pr->BeginIndex);
        if (!pkt->Ignore)
            break;
        fr->BeginIndex = NetRingAdvanceIndex(fr, pkt->FragmentIndex, pkt->FragmentCount);
        pr->BeginIndex = NetRingIncrementIndex(pr, pr->BeginIndex);
    }

    if (completed > 0) {
        txq->CompletedPkts += completed;
        InterlockedAdd(&adapter->TxCompleted, (LONG)completed);
    }
    if (cpAdvanced) {
        BOOLEAN irqEn = (InterlockedCompareExchange(&txq->NotifyEnabled, 0, 0) != 0);
        BnxtDbWriteCp(adapter, &txq->CpRing, irqEn);
    }
}

static VOID
BnxtTxSubmitPackets(_In_ BNXT_TXQUEUE* txq)
{
    BNXT_ADAPTER* adapter = txq->Adapter;
    NET_RING* pr = NetRingCollectionGetPacketRing(txq->Rings);
    NET_RING* fr = NetRingCollectionGetFragmentRing(txq->Rings);
    struct tx_bd_long* bds = static_cast<struct tx_bd_long*>(txq->TxRing.Dma.VirtAddr);

    UINT32 submitted = 0;
    UINT32 lsoCount = 0;
    UINT32 csumCount = 0;

    while (pr->NextIndex != pr->EndIndex) {
        UINT32 pktIdx = pr->NextIndex;
        NET_PACKET* pkt = NetRingGetPacketAtIndex(pr, pktIdx);
        if (pkt->Ignore || pkt->FragmentCount == 0) {
            txq->PktBdCounts[pktIdx] = 0;
            pr->NextIndex = NetRingIncrementIndex(pr, pktIdx);
            continue;
        }

        UINT32 totalLen = 0;
        UINT32 nonZeroFrags = 0;
        UINT32 fragIdx = pkt->FragmentIndex;
        for (UINT32 i = 0; i < pkt->FragmentCount; i++) {
            NET_FRAGMENT* f = NetRingGetFragmentAtIndex(fr, fragIdx);
            if (f->ValidLength > 0) {
                totalLen += (UINT32)f->ValidLength;
                nonZeroFrags++;
            }
            fragIdx = NetRingIncrementIndex(fr, fragIdx);
        }

        if (nonZeroFrags == 0 || totalLen == 0) {
            pkt->Ignore = 1;
            txq->PktBdCounts[pktIdx] = 0;
            pr->NextIndex = NetRingIncrementIndex(pr, pktIdx);
            continue;
        }

        /* Determine LSOv2 / checksum offloads for this packet */
        UINT16 lflags = 0;
        UINT16 hdrWords = 0;
        UINT32 lsoMss = 0;
        BOOLEAN isLso = FALSE;

        if (txq->GsoExtension.Enabled && pkt->Layout.Layer4Type == NetPacketLayer4TypeTcp) {
            NET_PACKET_GSO* gso = NetExtensionGetPacketGso(&txq->GsoExtension, pktIdx);
            UINT32 mss = gso->TCP.Mss;
            if (mss > 0 && ((NetPacketIsIpv4(pkt) && adapter->LsoV4) ||
                            (NetPacketIsIpv6(pkt) && adapter->LsoV6))) {
                UINT32 hdrBytes = pkt->Layout.Layer2HeaderLength +
                                  pkt->Layout.Layer3HeaderLength +
                                  pkt->Layout.Layer4HeaderLength;
                if (hdrBytes >= 54 && (hdrBytes >> 1) <= TX_BD_LONG_HDR_SIZE_MASK) {
                    hdrWords = (UINT16)((hdrBytes >> 1) & TX_BD_LONG_HDR_SIZE_MASK);
                    lsoMss = (UINT32)(mss & TX_BD_LONG_MSS_MASK);
                    lflags = TX_BD_LONG_LFLAGS_LSO | TX_BD_LONG_LFLAGS_T_IPID;
                    isLso = TRUE;
                }
            }
        }
        if (!isLso && txq->ChecksumExtension.Enabled) {
            NET_PACKET_CHECKSUM* csum = NetExtensionGetPacketChecksum(&txq->ChecksumExtension, pktIdx);
            if (csum->Layer3 == NetPacketTxChecksumActionRequired &&
                NetPacketIsIpv4(pkt) && adapter->TxIpCsum) {
                lflags |= TX_BD_LONG_LFLAGS_IP_CHKSUM;
            }
            if (csum->Layer4 == NetPacketTxChecksumActionRequired &&
                ((pkt->Layout.Layer4Type == NetPacketLayer4TypeTcp && adapter->TxTcpCsum) ||
                 (pkt->Layout.Layer4Type == NetPacketLayer4TypeUdp && adapter->TxUdpCsum))) {
                lflags |= TX_BD_LONG_LFLAGS_TCP_UDP_CHKSUM;
            }
        }

        /* BCM57414 pads frames >= 17B automatically; bounce only tiny (<17B) non-LSO frames */
        BOOLEAN useBounce = (!isLso && totalLen < 17 && txq->PadBuf.VirtAddr != nullptr &&
                             txq->VirtualAddressExtension.Enabled);
        UINT32 segCount = useBounce ? 1U : nonZeroFrags;
        UINT32 bdCount = segCount + 1U; /* tx_bd_long + tx_bd_long_hi + (segCount-1) tx_bd_short */

        if (bdCount > txq->FreeBds || bdCount > 31)
            break;

        UINT32 bd0Idx = txq->Prod;
        UINT32 bdHiIdx = (bd0Idx + 1) & txq->TxRing.RingMask;
        UINT32 curIdx = bdHiIdx;

        struct tx_bd_long* bd0 = &bds[bd0Idx];
        struct tx_bd_long_hi* bdHi = reinterpret_cast<struct tx_bd_long_hi*>(&bds[bdHiIdx]);

        UINT16 lhint = isLso ? TX_BD_LONG_FLAGS_LHINT_GTE2K : BnxtTxLengthHint(totalLen);
        UINT16 flagsType = (UINT16)(((bdCount << TX_BD_LONG_FLAGS_BD_CNT_SFT) & TX_BD_LONG_FLAGS_BD_CNT_MASK) |
                                    lhint |
                                    TX_BD_LONG_TYPE_TX_BD_LONG);

        RtlZeroMemory(bdHi, sizeof(*bdHi));
        bdHi->lflags = lflags;
        if (isLso) {
            bdHi->kid_or_ts_low_hdr_size = hdrWords;
            bdHi->kid_or_ts_high_mss = lsoMss;
            lsoCount++;
        } else if (lflags != 0) {
            csumCount++;
        }

        if (useBounce) {
            UINT32 slot = txq->PadCursor++ % BNXT_TX_PAD_SLOTS;
            UINT8* dst = static_cast<UINT8*>(txq->PadBuf.VirtAddr) + (slot * BNXT_TX_PAD_STRIDE);
            RtlZeroMemory(dst, 60);
            UINT32 copied = 0;
            fragIdx = pkt->FragmentIndex;
            for (UINT32 i = 0; i < pkt->FragmentCount; i++) {
                NET_FRAGMENT* f = NetRingGetFragmentAtIndex(fr, fragIdx);
                if (f->ValidLength > 0) {
                    NET_FRAGMENT_VIRTUAL_ADDRESS* va =
                        NetExtensionGetFragmentVirtualAddress(&txq->VirtualAddressExtension, fragIdx);
                    UINT32 copyLen = (UINT32)f->ValidLength;
                    if (copied + copyLen <= BNXT_TX_PAD_STRIDE) {
                        RtlCopyMemory(dst + copied, static_cast<UINT8*>(va->VirtualAddress) + f->Offset, copyLen);
                        copied += copyLen;
                    }
                }
                fragIdx = NetRingIncrementIndex(fr, fragIdx);
            }
            KeMemoryBarrier();

            bd0->len = 60;
            bd0->opaque = pktIdx;
            bd0->addr = txq->PadBuf.PhysAddr + (slot * BNXT_TX_PAD_STRIDE);
            flagsType |= TX_BD_LONG_FLAGS_PACKET_END;
            KeMemoryBarrier();
            bd0->flags_type = flagsType;

            txq->Prod = (bdHiIdx + 1) & txq->TxRing.RingMask;
        } else {
            UINT32 writtenSegs = 0;
            struct tx_bd_long* lastBd = bd0;
            UINT16 lastFlags = flagsType;

            fragIdx = pkt->FragmentIndex;
            for (UINT32 i = 0; i < pkt->FragmentCount; i++) {
                NET_FRAGMENT* f = NetRingGetFragmentAtIndex(fr, fragIdx);
                if (f->ValidLength > 0) {
                    NET_FRAGMENT_LOGICAL_ADDRESS* la =
                        NetExtensionGetFragmentLogicalAddress(&txq->LogicalAddressExtension, fragIdx);
                    UINT64 phys = (UINT64)la->LogicalAddress + f->Offset;
                    if (writtenSegs == 0) {
                        bd0->len = (UINT16)f->ValidLength;
                        bd0->opaque = pktIdx;
                        bd0->addr = phys;
                        lastBd = bd0;
                        lastFlags = flagsType;
                    } else {
                        lastBd->flags_type = lastFlags;
                        curIdx = (curIdx + 1) & txq->TxRing.RingMask;
                        struct tx_bd_long* extBd = &bds[curIdx];
                        extBd->len = (UINT16)f->ValidLength;
                        extBd->opaque = 0;
                        extBd->addr = phys;
                        lastBd = extBd;
                        lastFlags = TX_BD_SHORT_TYPE_TX_BD_SHORT;
                    }
                    writtenSegs++;
                }
                fragIdx = NetRingIncrementIndex(fr, fragIdx);
            }

            lastFlags |= TX_BD_SHORT_FLAGS_PACKET_END;
            KeMemoryBarrier();
            lastBd->flags_type = lastFlags;

            txq->Prod = (curIdx + 1) & txq->TxRing.RingMask;
        }

        txq->FreeBds -= bdCount;
        txq->PktBdCounts[pktIdx] = (UINT16)bdCount;
        fr->NextIndex = NetRingAdvanceIndex(fr, pkt->FragmentIndex, pkt->FragmentCount);
        pr->NextIndex = NetRingIncrementIndex(pr, pktIdx);
        submitted++;
    }

    if (submitted > 0) {
        txq->SubmittedPkts += submitted;
        InterlockedAdd(&adapter->TxSubmitted, (LONG)submitted);
        if (lsoCount > 0)  InterlockedAdd(&adapter->TxLsoPkts, (LONG)lsoCount);
        if (csumCount > 0) InterlockedAdd(&adapter->TxCsumPkts, (LONG)csumCount);
        BnxtDbWriteTx(adapter, &txq->TxRing, txq->Prod);
    }
}

_Use_decl_annotations_
static VOID
EvtTxQueueStart(_In_ NETPACKETQUEUE queue)
{
    BNXT_TXQUEUE* txq = BnxtGetTxQueueContext(queue);
    BNXT_ADAPTER* adapter = txq->Adapter;
    NTSTATUS status = STATUS_SUCCESS;
    UINT16 logicalId = 0;

    BNXT_LOG("EvtTxQueueStart q=%lu", txq->QueueId);

    NET_RING* pr = NetRingCollectionGetPacketRing(txq->Rings);
    txq->PktRingSize = pr->NumberOfElements;
    txq->PktBdCounts = static_cast<UINT16*>(ExAllocatePool2(
        POOL_FLAG_NON_PAGED, txq->PktRingSize * sizeof(UINT16), BNXT_POOL_TAG));
    if (txq->PktBdCounts == nullptr) {
        status = STATUS_INSUFFICIENT_RESOURCES;
        goto Fail;
    }

    if (adapter->MsiInterruptCount >= 1 + adapter->NumRxQueues + adapter->NumTxQueues) {
        logicalId = (UINT16)(1 + adapter->NumRxQueues + txq->QueueId);
    } else if (adapter->MsiInterruptCount >= 2) {
        logicalId = 1;
    } else {
        logicalId = 0;
    }

    txq->Prod = 0;
    txq->FreeBds = BNXT_TX_RING_SIZE - 1;
    txq->PadCursor = 0;
    InterlockedExchange(&txq->NotifyEnabled, 0);

    txq->CpRing.StatCtxId = BNXT_NA_U32;
    txq->CpRing.Cons = BNXT_NA_U32;
    txq->CpRing.ValidBit = TRUE;
    txq->CpRing.Ring.RingSize = BNXT_TX_CP_RING_SIZE;
    txq->CpRing.Ring.RingMask = BNXT_TX_CP_RING_SIZE - 1;
    txq->CpRing.Ring.LogicalId = logicalId;
    txq->CpRing.Ring.DoorbellOff = logicalId * 0x80;
    txq->CpRing.Ring.PhysId = BNXT_NA_U16;

    txq->TxRing.RingSize = BNXT_TX_RING_SIZE;
    txq->TxRing.RingMask = BNXT_TX_RING_SIZE - 1;
    txq->TxRing.LogicalId = logicalId;
    txq->TxRing.DoorbellOff = logicalId * 0x80;
    txq->TxRing.PhysId = BNXT_NA_U16;

    GOTO_IF_NOT_NT_SUCCESS(Fail, status, BnxtAllocDmaBuf(adapter, 4096, &txq->CpRing.StatBuf));
    GOTO_IF_NOT_NT_SUCCESS(Fail, status,
        BnxtAllocDmaBuf(adapter, BNXT_TX_CP_RING_SIZE * sizeof(struct cmpl_base), &txq->CpRing.Ring.Dma));
    GOTO_IF_NOT_NT_SUCCESS(Fail, status,
        BnxtAllocDmaBuf(adapter, BNXT_TX_RING_SIZE * sizeof(struct tx_bd_long), &txq->TxRing.Dma));
    GOTO_IF_NOT_NT_SUCCESS(Fail, status,
        BnxtAllocDmaBuf(adapter, BNXT_TX_PAD_SLOTS * BNXT_TX_PAD_STRIDE, &txq->PadBuf));

    BnxtMarkCpInvalid(&txq->CpRing);

    GOTO_IF_NOT_NT_SUCCESS(Fail, status, BnxtHwrmStatCtxAlloc(adapter, &txq->CpRing));
    GOTO_IF_NOT_NT_SUCCESS(Fail, status,
        BnxtHwrmRingAlloc(adapter, HWRM_RING_ALLOC_INPUT_RING_TYPE_L2_CMPL,
            &txq->CpRing.Ring, BNXT_NA_U16, BNXT_NA_U32, 0));
    (void)BnxtHwrmRingCoalCfg(adapter, txq->CpRing.Ring.PhysId, FALSE);
    GOTO_IF_NOT_NT_SUCCESS(Fail, status,
        BnxtHwrmRingAlloc(adapter, HWRM_RING_ALLOC_INPUT_RING_TYPE_TX,
            &txq->TxRing, txq->CpRing.Ring.PhysId, txq->CpRing.StatCtxId, adapter->TxQueueId));

    txq->HwStarted = TRUE;
    if (txq->QueueId < BNXT_MAX_TX_QUEUES) {
        InterlockedExchangePointer((PVOID*)&adapter->TxQueues[txq->QueueId], txq);
    }

    BnxtDbWriteCp(adapter, &txq->CpRing, FALSE);
    BNXT_LOG("EvtTxQueueStart q=%lu OK: vec=%u cp=%u tx=%u qid=%u",
        txq->QueueId, logicalId, txq->CpRing.Ring.PhysId, txq->TxRing.PhysId, adapter->TxQueueId);
    return;

Fail:
    BNXT_ERR("EvtTxQueueStart q=%lu failed: 0x%08X", txq->QueueId, status);
    BnxtTxTeardownHw(txq);
}

_Use_decl_annotations_
static VOID
EvtTxQueueStop(_In_ NETPACKETQUEUE queue)
{
    BNXT_TXQUEUE* txq = BnxtGetTxQueueContext(queue);
    BNXT_LOG("EvtTxQueueStop q=%lu", txq->QueueId);
    BnxtTxTeardownHw(txq);
}

_Use_decl_annotations_
static VOID
EvtTxQueueAdvance(_In_ NETPACKETQUEUE queue)
{
    BNXT_TXQUEUE* txq = BnxtGetTxQueueContext(queue);
    if (!txq->HwStarted || txq->Adapter->AdapterStopping)
        return;

    BnxtTxCompletePackets(txq);
    BnxtTxSubmitPackets(txq);
}

_Use_decl_annotations_
static VOID
EvtTxQueueCancel(_In_ NETPACKETQUEUE queue)
{
    BNXT_TXQUEUE* txq = BnxtGetTxQueueContext(queue);
    NET_RING* pr = NetRingCollectionGetPacketRing(txq->Rings);
    NET_RING* fr = NetRingCollectionGetFragmentRing(txq->Rings);

    pr->BeginIndex = pr->EndIndex;
    pr->NextIndex = pr->EndIndex;
    fr->BeginIndex = fr->EndIndex;
    fr->NextIndex = fr->EndIndex;
}

_Use_decl_annotations_
static VOID
EvtTxQueueSetNotificationEnabled(_In_ NETPACKETQUEUE queue, _In_ BOOLEAN notificationEnabled)
{
    BNXT_TXQUEUE* txq = BnxtGetTxQueueContext(queue);
    BNXT_ADAPTER* adapter = txq->Adapter;

    if (!txq->HwStarted)
        return;

    if (notificationEnabled) {
        if (adapter->AdapterStopping || !adapter->InD0)
            return;
        InterlockedExchange(&txq->NotifyEnabled, 1);
        BnxtDbWriteCp(adapter, &txq->CpRing, TRUE);
        if (BnxtTxHasPendingCmpl(txq)) {
            if (InterlockedExchange(&txq->NotifyEnabled, 0) != 0) {
                BnxtDbWriteCp(adapter, &txq->CpRing, FALSE);
                NetTxQueueNotifyMoreCompletedPacketsAvailable(queue);
            }
        }
    } else {
        InterlockedExchange(&txq->NotifyEnabled, 0);
        if (adapter->InD0)
            BnxtDbWriteCp(adapter, &txq->CpRing, FALSE);
    }
}

_Use_decl_annotations_
static VOID
EvtTxQueueDestroy(_In_ WDFOBJECT object)
{
    BNXT_TXQUEUE* txq = BnxtGetTxQueueContext(object);
    BnxtTxTeardownHw(txq);
}

_Use_decl_annotations_
NTSTATUS
EvtAdapterCreateTxQueue(
    _In_ NETADAPTER netAdapter,
    _Inout_ NETTXQUEUE_INIT* txQueueInit)
{
    BNXT_ADAPTER* adapter = BnxtGetAdapterContext(netAdapter);
    NTSTATUS status = STATUS_SUCCESS;

    const ULONG queueId = NetTxQueueInitGetQueueId(txQueueInit);
    if (queueId >= BNXT_MAX_TX_QUEUES)
        return STATUS_INVALID_PARAMETER;

    NET_PACKET_QUEUE_CONFIG cfg;
    NET_PACKET_QUEUE_CONFIG_INIT(&cfg, EvtTxQueueAdvance, EvtTxQueueSetNotificationEnabled, EvtTxQueueCancel);
    cfg.EvtStart = EvtTxQueueStart;
    cfg.EvtStop = EvtTxQueueStop;

    WDF_OBJECT_ATTRIBUTES attrs;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, BNXT_TXQUEUE);
    attrs.EvtDestroyCallback = EvtTxQueueDestroy;

    NETPACKETQUEUE queue = WDF_NO_HANDLE;
    BNXT_TXQUEUE* txq = nullptr;
    GOTO_IF_NOT_NT_SUCCESS(Exit, status, NetTxQueueCreate(txQueueInit, &attrs, &cfg, &queue));

    txq = BnxtGetTxQueueContext(queue);
    RtlZeroMemory(txq, sizeof(*txq));
    txq->Adapter = adapter;
    txq->Queue = queue;
    txq->QueueId = queueId;
    txq->Rings = NetTxQueueGetRingCollection(queue);

    NET_EXTENSION_QUERY q;
    NET_EXTENSION_QUERY_INIT(&q, NET_FRAGMENT_EXTENSION_LOGICAL_ADDRESS_NAME,
        NET_FRAGMENT_EXTENSION_LOGICAL_ADDRESS_VERSION_1, NetExtensionTypeFragment);
    NetTxQueueGetExtension(queue, &q, &txq->LogicalAddressExtension);

    NET_EXTENSION_QUERY vq;
    NET_EXTENSION_QUERY_INIT(&vq, NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_NAME,
        NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_VERSION_1, NetExtensionTypeFragment);
    NetTxQueueGetExtension(queue, &vq, &txq->VirtualAddressExtension);

    NET_EXTENSION_QUERY cq;
    NET_EXTENSION_QUERY_INIT(&cq, NET_PACKET_EXTENSION_CHECKSUM_NAME,
        NET_PACKET_EXTENSION_CHECKSUM_VERSION_1, NetExtensionTypePacket);
    NetTxQueueGetExtension(queue, &cq, &txq->ChecksumExtension);

    NET_EXTENSION_QUERY gq;
    NET_EXTENSION_QUERY_INIT(&gq, NET_PACKET_EXTENSION_GSO_NAME,
        NET_PACKET_EXTENSION_GSO_VERSION_1, NetExtensionTypePacket);
    NetTxQueueGetExtension(queue, &gq, &txq->GsoExtension);

Exit:
    return status;
}
