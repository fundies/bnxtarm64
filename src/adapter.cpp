// SPDX-License-Identifier: BSD-2-Clause
// Copyright (c) 2026 Greg Williamson

#include "precomp.h"
#include "trace.h"
#include "bnxt_adapter.h"
#include "hwrm.h"

static EVT_NET_ADAPTER_OFFLOAD_SET_TX_CHECKSUM EvtAdapterOffloadSetTxChecksum;
static EVT_NET_ADAPTER_OFFLOAD_SET_RX_CHECKSUM EvtAdapterOffloadSetRxChecksum;
static EVT_NET_ADAPTER_OFFLOAD_SET_GSO         EvtAdapterOffloadSetGso;
static EVT_NET_ADAPTER_OFFLOAD_SET_RSC         EvtAdapterOffloadSetRsc;
static EVT_NET_ADAPTER_RETURN_RX_BUFFER        EvtAdapterReturnRxBuffer;

static EVT_NET_ADAPTER_RECEIVE_SCALING_ENABLE                  EvtAdapterReceiveScalingEnable;
static EVT_NET_ADAPTER_RECEIVE_SCALING_DISABLE                 EvtAdapterReceiveScalingDisable;
static EVT_NET_ADAPTER_RECEIVE_SCALING_SET_HASH_SECRET_KEY     EvtAdapterReceiveScalingSetHashSecretKey;
static EVT_NET_ADAPTER_RECEIVE_SCALING_SET_INDIRECTION_ENTRIES EvtAdapterReceiveScalingSetIndirectionEntries;

_Use_decl_annotations_
static VOID
EvtAdapterOffloadSetTxChecksum(
    _In_ NETADAPTER netAdapter,
    _In_ NETOFFLOAD offload)
{
    BNXT_ADAPTER* adapter = BnxtGetAdapterContext(netAdapter);
    adapter->TxIpCsum  = NetOffloadIsTxChecksumIPv4Enabled(offload);
    adapter->TxTcpCsum = NetOffloadIsTxChecksumTcpEnabled(offload);
    adapter->TxUdpCsum = NetOffloadIsTxChecksumUdpEnabled(offload);
    BNXT_LOG("TX Checksum offload: IPv4=%u TCP=%u UDP=%u",
        adapter->TxIpCsum, adapter->TxTcpCsum, adapter->TxUdpCsum);
}

_Use_decl_annotations_
static VOID
EvtAdapterOffloadSetRxChecksum(
    _In_ NETADAPTER netAdapter,
    _In_ NETOFFLOAD offload)
{
    BNXT_ADAPTER* adapter = BnxtGetAdapterContext(netAdapter);
    adapter->RxIpCsum  = NetOffloadIsRxChecksumIPv4Enabled(offload);
    adapter->RxTcpCsum = NetOffloadIsRxChecksumTcpEnabled(offload);
    adapter->RxUdpCsum = NetOffloadIsRxChecksumUdpEnabled(offload);
    BNXT_LOG("RX Checksum offload: IPv4=%u TCP=%u UDP=%u",
        adapter->RxIpCsum, adapter->RxTcpCsum, adapter->RxUdpCsum);
}

_Use_decl_annotations_
static VOID
EvtAdapterOffloadSetGso(
    _In_ NETADAPTER netAdapter,
    _In_ NETOFFLOAD offload)
{
    BNXT_ADAPTER* adapter = BnxtGetAdapterContext(netAdapter);
    adapter->LsoV4 = NetOffloadIsLsoIPv4Enabled(offload);
    adapter->LsoV6 = NetOffloadIsLsoIPv6Enabled(offload);
    BNXT_LOG("GSO/LSOv2 offload: IPv4=%u IPv6=%u", adapter->LsoV4, adapter->LsoV6);
}

_Use_decl_annotations_
static VOID
EvtAdapterOffloadSetRsc(
    _In_ NETADAPTER netAdapter,
    _In_ NETOFFLOAD offload)
{
    BNXT_ADAPTER* adapter = BnxtGetAdapterContext(netAdapter);
    adapter->RscV4 = NetOffloadIsTcpRscIPv4Enabled(offload);
    adapter->RscV6 = NetOffloadIsTcpRscIPv6Enabled(offload);
    BOOLEAN wantTpa = (adapter->RscV4 || adapter->RscV6);
    BNXT_LOG("Hardware RSC/TPA offload: IPv4=%u IPv6=%u", adapter->RscV4, adapter->RscV6);
    if (adapter->VnicConfigured && adapter->HwrmReady && adapter->InD0 && !adapter->AdapterStopping) {
        (void)BnxtHwrmVnicTpaCfg(adapter, wantTpa);
    }
}

_Use_decl_annotations_
static VOID
EvtAdapterReturnRxBuffer(
    _In_ NETADAPTER netAdapter,
    _In_ NET_FRAGMENT_RETURN_CONTEXT_HANDLE rxReturnContext)
{
    BNXT_ADAPTER* adapter = BnxtGetAdapterContext(netAdapter);
    BNXT_RX_BUF* buf = reinterpret_cast<BNXT_RX_BUF*>(rxReturnContext);
    if (buf != nullptr) {
        buf->State = BnxtRxBufFree;
        buf->OwnerQueue = 0xFF;
        InterlockedDecrement(&adapter->RxOsHeld);
        InterlockedPushEntrySList(&adapter->RxFreeList, &buf->ListEntry);
    }
}

_Use_decl_annotations_
static NTSTATUS
EvtAdapterReceiveScalingEnable(
    _In_ NETADAPTER netAdapter,
    _In_ NET_ADAPTER_RECEIVE_SCALING_HASH_TYPE hashType,
    _In_ NET_ADAPTER_RECEIVE_SCALING_PROTOCOL_TYPE protocolType)
{
    BNXT_ADAPTER* adapter = BnxtGetAdapterContext(netAdapter);
    if ((hashType & NetAdapterReceiveScalingHashTypeToeplitz) == 0)
        return STATUS_NOT_SUPPORTED;

    UINT32 hwHash = 0;
    if ((protocolType & NetAdapterReceiveScalingProtocolTypeIPv4) != 0) {
        hwHash |= HWRM_VNIC_RSS_CFG_INPUT_HASH_TYPE_IPV4;
        if ((protocolType & NetAdapterReceiveScalingProtocolTypeTcp) != 0)
            hwHash |= HWRM_VNIC_RSS_CFG_INPUT_HASH_TYPE_TCP_IPV4;
        if ((protocolType & NetAdapterReceiveScalingProtocolTypeUdp) != 0)
            hwHash |= HWRM_VNIC_RSS_CFG_INPUT_HASH_TYPE_UDP_IPV4;
    }
    if ((protocolType & NetAdapterReceiveScalingProtocolTypeIPv6) != 0) {
        hwHash |= HWRM_VNIC_RSS_CFG_INPUT_HASH_TYPE_IPV6;
        if ((protocolType & NetAdapterReceiveScalingProtocolTypeTcp) != 0)
            hwHash |= HWRM_VNIC_RSS_CFG_INPUT_HASH_TYPE_TCP_IPV6;
        if ((protocolType & NetAdapterReceiveScalingProtocolTypeUdp) != 0)
            hwHash |= HWRM_VNIC_RSS_CFG_INPUT_HASH_TYPE_UDP_IPV6;
    }

    adapter->RssHashType = hwHash;
    adapter->RssEnabled = TRUE;
    BNXT_LOG("RSS Enable: proto=0x%X hwHash=0x%X", (UINT32)protocolType, hwHash);
    return BnxtHwrmApplyRss(adapter);
}

_Use_decl_annotations_
static VOID
EvtAdapterReceiveScalingDisable(_In_ NETADAPTER netAdapter)
{
    BNXT_ADAPTER* adapter = BnxtGetAdapterContext(netAdapter);
    adapter->RssEnabled = FALSE;
    BNXT_LOG("RSS Disable");
    (void)BnxtHwrmDisableRss(adapter);
}

_Use_decl_annotations_
static NTSTATUS
EvtAdapterReceiveScalingSetHashSecretKey(
    _In_ NETADAPTER netAdapter,
    _In_ const NET_ADAPTER_RECEIVE_SCALING_HASH_SECRET_KEY* hashSecretKey)
{
    BNXT_ADAPTER* adapter = BnxtGetAdapterContext(netAdapter);
    if (hashSecretKey->Length > HW_HASH_KEY_SIZE || adapter->RssKeyBuf.VirtAddr == nullptr)
        return STATUS_INVALID_PARAMETER;

    RtlZeroMemory(adapter->RssKeyBuf.VirtAddr, HW_HASH_KEY_SIZE);
    RtlCopyMemory(adapter->RssKeyBuf.VirtAddr, hashSecretKey->Key, hashSecretKey->Length);
    KeMemoryBarrier();
    adapter->RssKeyValid = TRUE;

    return adapter->RssEnabled ? BnxtHwrmApplyRss(adapter) : STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS
EvtAdapterReceiveScalingSetIndirectionEntries(
    _In_ NETADAPTER netAdapter,
    _Inout_ NET_ADAPTER_RECEIVE_SCALING_INDIRECTION_ENTRIES* indirectionEntries)
{
    BNXT_ADAPTER* adapter = BnxtGetAdapterContext(netAdapter);

    for (SIZE_T i = 0; i < indirectionEntries->Length; i++) {
        auto& e = indirectionEntries->Entries[i];
        BNXT_RXQUEUE* rxq = (e.PacketQueue != WDF_NO_HANDLE) ? BnxtGetRxQueueContext(e.PacketQueue) : nullptr;
        if (e.Index >= HW_HASH_INDEX_SIZE || rxq == nullptr || rxq->QueueId >= BNXT_MAX_RX_QUEUES) {
            e.Status = STATUS_INVALID_PARAMETER;
            continue;
        }
        adapter->RssIndirQueueIds[e.Index] = rxq->QueueId;
        e.Status = STATUS_SUCCESS;
    }

    KeMemoryBarrier();
    adapter->RssIndirValid = TRUE;

    if (!adapter->RssEnabled || adapter->AdapterStopping || !adapter->InD0)
        return STATUS_SUCCESS;

    /* SetIndirectionEntries may run at DISPATCH_LEVEL: defer HWRM WaitLock to RssWorkItem when IRQL > PASSIVE */
    if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
        return BnxtHwrmApplyRss(adapter);
    } else if (adapter->RssWorkItem != WDF_NO_HANDLE) {
        WdfWorkItemEnqueue(adapter->RssWorkItem);
    }
    return STATUS_SUCCESS;
}

NTSTATUS
BnxtAdapterStart(_In_ BNXT_ADAPTER* adapter)
{
    NTSTATUS status = STATUS_SUCCESS;

    NET_ADAPTER_LINK_LAYER_CAPABILITIES linkLayerCaps;
    NET_ADAPTER_LINK_LAYER_CAPABILITIES_INIT(
        &linkLayerCaps,
        25000000000ULL,
        25000000000ULL);
    NetAdapterSetLinkLayerCapabilities(adapter->NetAdapter, &linkLayerCaps);
    NetAdapterSetLinkLayerMtuSize(adapter->NetAdapter, 1500);
    NetAdapterSetPermanentLinkLayerAddress(adapter->NetAdapter, &adapter->PermanentAddress);
    NetAdapterSetCurrentLinkLayerAddress(adapter->NetAdapter, &adapter->CurrentAddress);

    NET_ADAPTER_DMA_CAPABILITIES txDmaCaps;
    NET_ADAPTER_DMA_CAPABILITIES_INIT(&txDmaCaps, adapter->DmaEnabler);

    NET_ADAPTER_TX_CAPABILITIES txCaps;
    NET_ADAPTER_TX_CAPABILITIES_INIT_FOR_DMA(&txCaps, &txDmaCaps, adapter->NumTxQueues);
    txCaps.FragmentRingNumberOfElementsHint = BNXT_TX_RING_SIZE;
    txCaps.MaximumNumberOfFragments = BNXT_MAX_TX_FRAGS;

    NET_ADAPTER_RX_CAPABILITIES rxCaps;
    NET_ADAPTER_RX_CAPABILITIES_INIT_DRIVER_MANAGED(
        &rxCaps,
        EvtAdapterReturnRxBuffer,
        BNXT_RX_MAX_FRAME_SIZE,
        adapter->NumRxQueues);
    rxCaps.FragmentRingNumberOfElementsHint = 4096;
    rxCaps.FragmentBufferAlignment = 128; /* Power-of-two byte count, NOT FILE_128_BYTE_ALIGNMENT! */

    NetAdapterSetDataPathCapabilities(adapter->NetAdapter, &txCaps, &rxCaps);

    NET_ADAPTER_RECEIVE_FILTER_CAPABILITIES filterCaps;
    NET_ADAPTER_RECEIVE_FILTER_CAPABILITIES_INIT(&filterCaps, EvtAdapterSetReceiveFilter);
    filterCaps.SupportedPacketFilters =
        NetPacketFilterFlagDirected |
        NetPacketFilterFlagBroadcast |
        NetPacketFilterFlagMulticast |
        NetPacketFilterFlagAllMulticast |
        NetPacketFilterFlagPromiscuous;
    filterCaps.MaximumMulticastAddresses = 32;
    NetAdapterSetReceiveFilterCapabilities(adapter->NetAdapter, &filterCaps);

    /* Hardware TX/RX Checksum Offloads */
    NET_ADAPTER_OFFLOAD_TX_CHECKSUM_CAPABILITIES txCsumCaps;
    NET_ADAPTER_OFFLOAD_TX_CHECKSUM_CAPABILITIES_INIT(
        &txCsumCaps,
        NetAdapterOffloadLayer3FlagIPv4NoOptions |
        NetAdapterOffloadLayer3FlagIPv4WithOptions |
        NetAdapterOffloadLayer3FlagIPv6NoExtensions |
        NetAdapterOffloadLayer3FlagIPv6WithExtensions,
        EvtAdapterOffloadSetTxChecksum);
    txCsumCaps.Layer4Flags =
        NetAdapterOffloadLayer4FlagTcpNoOptions |
        NetAdapterOffloadLayer4FlagTcpWithOptions |
        NetAdapterOffloadLayer4FlagUdp;
    txCsumCaps.Layer4HeaderOffsetLimit = 511;
    NetAdapterOffloadSetTxChecksumCapabilities(adapter->NetAdapter, &txCsumCaps);

    NET_ADAPTER_OFFLOAD_RX_CHECKSUM_CAPABILITIES rxCsumCaps;
    NET_ADAPTER_OFFLOAD_RX_CHECKSUM_CAPABILITIES_INIT(
        &rxCsumCaps,
        EvtAdapterOffloadSetRxChecksum);
    NetAdapterOffloadSetRxChecksumCapabilities(adapter->NetAdapter, &rxCsumCaps);

    /* Hardware TCP LSOv2 (GSO) Offload (TCP only; BCM57414 does not support USO) */
    NET_ADAPTER_OFFLOAD_GSO_CAPABILITIES gsoCaps;
    NET_ADAPTER_OFFLOAD_GSO_CAPABILITIES_INIT(
        &gsoCaps,
        NetAdapterOffloadLayer3FlagIPv4NoOptions |
        NetAdapterOffloadLayer3FlagIPv4WithOptions |
        NetAdapterOffloadLayer3FlagIPv6NoExtensions |
        NetAdapterOffloadLayer3FlagIPv6WithExtensions,
        NetAdapterOffloadLayer4FlagTcpNoOptions |
        NetAdapterOffloadLayer4FlagTcpWithOptions,
        BNXT_MAX_LSO_SIZE,
        2,
        EvtAdapterOffloadSetGso);
    gsoCaps.Layer4HeaderOffsetLimit = 240;
    NetAdapterOffloadSetGsoCapabilities(adapter->NetAdapter, &gsoCaps);

    /* Hardware Receive Segment Coalescing (RSC / BCM57414 TPA) */
    NET_ADAPTER_OFFLOAD_RSC_CAPABILITIES rscCaps;
    NET_ADAPTER_OFFLOAD_RSC_CAPABILITIES_INIT(
        &rscCaps,
        NetAdapterOffloadLayer3FlagIPv4NoOptions |
        NetAdapterOffloadLayer3FlagIPv6NoExtensions,
        NetAdapterOffloadLayer4FlagTcpNoOptions,
        EvtAdapterOffloadSetRsc);
    rscCaps.TcpTimestampOption = FALSE;
    NetAdapterOffloadSetRscCapabilities(adapter->NetAdapter, &rscCaps);

    /* Hardware Receive Side Scaling (RSS) when >= 2 RX queues available */
    if (adapter->NumRxQueues >= 2) {
        NET_ADAPTER_RECEIVE_SCALING_CAPABILITIES rssCaps;
        NET_ADAPTER_RECEIVE_SCALING_CAPABILITIES_INIT(
            &rssCaps,
            adapter->NumRxQueues,
            NetAdapterReceiveScalingUnhashedTargetTypeHashIndex,
            NetAdapterReceiveScalingHashTypeToeplitz,
            NetAdapterReceiveScalingProtocolTypeIPv4 |
            NetAdapterReceiveScalingProtocolTypeIPv6 |
            NetAdapterReceiveScalingProtocolTypeTcp |
            NetAdapterReceiveScalingProtocolTypeUdp,
            EvtAdapterReceiveScalingEnable,
            EvtAdapterReceiveScalingDisable,
            EvtAdapterReceiveScalingSetHashSecretKey,
            EvtAdapterReceiveScalingSetIndirectionEntries);
        rssCaps.IndirectionTableSize = HW_HASH_INDEX_SIZE;
        rssCaps.UnhashedTargetIndex = 0;
        rssCaps.SynchronizeSetIndirectionEntries = TRUE;
        NetAdapterSetReceiveScalingCapabilities(adapter->NetAdapter, &rssCaps);
    }

    GOTO_IF_NOT_NT_SUCCESS(Exit, status, NetAdapterStart(adapter->NetAdapter));
    BNXT_LOG("NetAdapterStart OK (queues=%luR/%luT)", adapter->NumRxQueues, adapter->NumTxQueues);

Exit:
    return status;
}

_Use_decl_annotations_
VOID
EvtAdapterSetReceiveFilter(
    _In_ NETADAPTER netAdapter,
    _In_ NETRECEIVEFILTER receiveFilter)
{
    BNXT_ADAPTER* adapter = BnxtGetAdapterContext(netAdapter);
    NET_PACKET_FILTER_FLAGS flags = NetReceiveFilterGetPacketFilter(receiveFilter);
    UINT32 mask = HWRM_CFA_L2_SET_RX_MASK_INPUT_MASK_BCAST |
                  HWRM_CFA_L2_SET_RX_MASK_INPUT_MASK_ANYVLAN_NONVLAN;
    if ((flags & (NetPacketFilterFlagMulticast | NetPacketFilterFlagAllMulticast)) != 0)
        mask |= HWRM_CFA_L2_SET_RX_MASK_INPUT_MASK_ALL_MCAST;
    if ((flags & NetPacketFilterFlagPromiscuous) != 0)
        mask |= HWRM_CFA_L2_SET_RX_MASK_INPUT_MASK_PROMISCUOUS;

    adapter->DesiredRxMask = mask;
    if (adapter->AdapterStopping || !adapter->HwrmReady || !adapter->VnicConfigured || adapter->VnicId == BNXT_NA_U16)
        return;

    (void)BnxtHwrmSetRxMask(adapter, adapter->VnicId, mask);
}
