// SPDX-License-Identifier: BSD-2-Clause
// Copyright (c) 2026 Greg Williamson

#include "precomp.h"
#include "trace.h"
#include "bnxt_adapter.h"
#include "hwrm.h"

#define MBIT_PER_SEC 1000000ULL

static UINT64
BnxtDecodeLinkSpeedBps(_In_ UINT16 rawSpeed)
{
    switch (rawSpeed) {
    case HWRM_PORT_PHY_QCFG_OUTPUT_LINK_SPEED_100MB: return 100ULL    * MBIT_PER_SEC;
    case HWRM_PORT_PHY_QCFG_OUTPUT_LINK_SPEED_1GB:   return 1000ULL   * MBIT_PER_SEC;
    case HWRM_PORT_PHY_QCFG_OUTPUT_LINK_SPEED_2GB:   return 2000ULL   * MBIT_PER_SEC;
    case HWRM_PORT_PHY_QCFG_OUTPUT_LINK_SPEED_2_5GB: return 2500ULL   * MBIT_PER_SEC;
    case HWRM_PORT_PHY_QCFG_OUTPUT_LINK_SPEED_10GB:  return 10000ULL  * MBIT_PER_SEC;
    case HWRM_PORT_PHY_QCFG_OUTPUT_LINK_SPEED_20GB:  return 20000ULL  * MBIT_PER_SEC;
    case HWRM_PORT_PHY_QCFG_OUTPUT_LINK_SPEED_25GB:  return 25000ULL  * MBIT_PER_SEC;
    case HWRM_PORT_PHY_QCFG_OUTPUT_LINK_SPEED_40GB:  return 40000ULL  * MBIT_PER_SEC;
    case HWRM_PORT_PHY_QCFG_OUTPUT_LINK_SPEED_50GB:  return 50000ULL  * MBIT_PER_SEC;
    case HWRM_PORT_PHY_QCFG_OUTPUT_LINK_SPEED_100GB: return 100000ULL * MBIT_PER_SEC;
    case HWRM_PORT_PHY_QCFG_OUTPUT_LINK_SPEED_10MB:  return 10ULL     * MBIT_PER_SEC;
    default:
        /* Raw speed is in 100 Mbps units for standard values */
        if (rawSpeed > 0 && rawSpeed < 10000)
            return (UINT64)rawSpeed * 100ULL * MBIT_PER_SEC;
        return 1000ULL * MBIT_PER_SEC;
    }
}

VOID
BnxtDrainDefCpRing(_In_ BNXT_ADAPTER* adapter)
{
    if (!adapter->DefCpAllocated || adapter->DefCpRing.Ring.Dma.VirtAddr == nullptr)
        return;

    BNXT_CP_RING* cpr = &adapter->DefCpRing;
    struct cmpl_base* cmps = static_cast<struct cmpl_base*>(cpr->Ring.Dma.VirtAddr);

    for (UINT32 budget = 0; budget < 64; budget++) {
        UINT32 nextCons = cpr->Cons;
        BOOLEAN nextV = cpr->ValidBit;
        BnxtNextCpCons(cpr->Ring.RingSize, &nextCons, &nextV);

        if (!BnxtCmplValid(&cmps[nextCons], nextV))
            break;

        KeMemoryBarrier();
        UINT16 type = cmps[nextCons].type & CMPL_BASE_TYPE_MASK;
        cpr->Cons = nextCons;
        cpr->ValidBit = nextV;

        if (type == CMPL_BASE_TYPE_HWRM_ASYNC_EVENT) {
            InterlockedIncrement(&adapter->AsyncEvents);
        } else if ((type & 1) != 0) {
            /* Odd completion types occupy 2 entries */
            BnxtNextCpCons(cpr->Ring.RingSize, &cpr->Cons, &cpr->ValidBit);
        }
    }
}

VOID
BnxtCheckLinkStatus(_In_ BNXT_ADAPTER* adapter)
{
    if (adapter->AdapterStopping || !adapter->InD0 || !adapter->HwrmReady)
        return;

    BOOLEAN linkUp = FALSE;
    UINT16 rawSpeed = 0;
    UINT8 rawLink = 0;

    NTSTATUS status = BnxtHwrmPortPhyQcfg(adapter, &linkUp, &rawSpeed, &rawLink);
    if (!NT_SUCCESS(status))
        return;

    adapter->RawLinkStatus = rawLink;
    adapter->RawLinkSpeed = rawSpeed;
    UINT64 speedBps = linkUp ? BnxtDecodeLinkSpeedBps(rawSpeed) : 0;

    if (linkUp != adapter->LinkUp || speedBps != adapter->LinkSpeedBps) {
        if (adapter->AdapterStopping || !adapter->InD0)
            return;

        adapter->LinkUp = linkUp;
        adapter->LinkSpeedBps = speedBps;

        if (linkUp) {
            BNXT_LOG("LINK UP: %llu Mbps (raw_speed=0x%04X, link=0x%02X)",
                speedBps / MBIT_PER_SEC, rawSpeed, rawLink);
            NET_ADAPTER_LINK_STATE ls;
            NET_ADAPTER_LINK_STATE_INIT(
                &ls,
                speedBps,
                MediaConnectStateConnected,
                MediaDuplexStateFull,
                NetAdapterPauseFunctionTypeUnsupported,
                NetAdapterAutoNegotiationFlagXmitLinkSpeedAutoNegotiated |
                NetAdapterAutoNegotiationFlagRcvLinkSpeedautoNegotiated |
                NetAdapterAutoNegotiationFlagDuplexAutoNegotiated);
            NetAdapterSetLinkState(adapter->NetAdapter, &ls);
        } else {
            BNXT_LOG("LINK DOWN (link=0x%02X)", rawLink);
            NET_ADAPTER_LINK_STATE ls;
            NET_ADAPTER_LINK_STATE_INIT_DISCONNECTED(&ls);
            NetAdapterSetLinkState(adapter->NetAdapter, &ls);
        }
    }

    /* Publish live diagnostics to registry while in D0 */
    if (!adapter->AdapterStopping && adapter->InD0 &&
        adapter->NetConfiguration != WDF_NO_HANDLE &&
        KeGetCurrentIrql() == PASSIVE_LEVEL) {

        UINT64 rxHwPkts = 0, txHwPkts = 0, rxHwDrop = 0;
        ULONG activeRxQ = 0, activeTxQ = 0;

        for (ULONG q = 0; q < BNXT_MAX_RX_QUEUES; q++) {
            BNXT_RXQUEUE* rxq = adapter->RxQueues[q];
            if (rxq != nullptr && rxq->HwStarted) {
                activeRxQ++;
                if (rxq->CpRing.StatBuf.VirtAddr != nullptr) {
                    const struct ctx_hw_stats* st =
                        static_cast<const struct ctx_hw_stats*>(rxq->CpRing.StatBuf.VirtAddr);
                    rxHwPkts += st->rx_ucast_pkts + st->rx_mcast_pkts + st->rx_bcast_pkts;
                    rxHwDrop += st->rx_discard_pkts;
                }
            }
        }
        for (ULONG t = 0; t < BNXT_MAX_TX_QUEUES; t++) {
            BNXT_TXQUEUE* txq = adapter->TxQueues[t];
            if (txq != nullptr && txq->HwStarted) {
                activeTxQ++;
                if (txq->CpRing.StatBuf.VirtAddr != nullptr) {
                    const struct ctx_hw_stats* st =
                        static_cast<const struct ctx_hw_stats*>(txq->CpRing.StatBuf.VirtAddr);
                    txHwPkts += st->tx_ucast_pkts + st->tx_mcast_pkts + st->tx_bcast_pkts;
                }
            }
        }

        WCHAR diagBuf[512];
        if (NT_SUCCESS(RtlStringCbPrintfW(
                diagBuf, sizeof(diagBuf),
                L"v4.1 fn=%u link=%u(%lluM) q=%lu/%lu(msi=%lu) rss=%u tpa=%u rsc=%ld/%ld tDbg=f%X/l%u/a%u/al%u/e%u/sl%u/ip%u/s%u lso=%ld rcs=%ld rh=%ld osH=%ld pEmp=%ld mis=%ld tx=%ld/%ld rx=%ld/%ld err=%ld/%ld hw=%llu/%llu(d=%llu) rq=%ld,%ld,%ld,%ld,%ld,%ld,%ld,%ld hErr=%d",
                adapter->PciFunction,
                adapter->LinkUp ? 1U : 0U, adapter->LinkSpeedBps / MBIT_PER_SEC,
                activeRxQ, activeTxQ, adapter->MsiInterruptCount,
                adapter->RssEnabled ? 1U : 0U,
                adapter->TpaHwEnabled ? 1U : 0U,
                adapter->RxRscPkts, adapter->RxRscSegs,
                adapter->DbgTpaFlags, adapter->DbgTpaLen,
                adapter->DbgTpaAggBufs, adapter->DbgTpaAbuf0Len,
                adapter->DbgTpaEndLen, adapter->DbgTpaSegLen,
                adapter->DbgTpaIpTot, adapter->DbgTpaSegs,
                adapter->TxLsoPkts,
                adapter->RxCsumOk, adapter->RxRssHits,
                adapter->RxOsHeld, adapter->RxPoolEmpty,
                adapter->RxOpaqueMismatch,
                adapter->TxSubmitted, adapter->TxCompleted,
                adapter->RxPosted, adapter->RxIndicated,
                adapter->TxErrors, adapter->RxErrors,
                rxHwPkts, txHwPkts, rxHwDrop,
                adapter->RxQIndicated[0], adapter->RxQIndicated[1],
                adapter->RxQIndicated[2], adapter->RxQIndicated[3],
                adapter->RxQIndicated[4], adapter->RxQIndicated[5],
                adapter->RxQIndicated[6], adapter->RxQIndicated[7],
                adapter->LastHwrmErr))) {
            UNICODE_STRING valName, valStr;
            RtlInitUnicodeString(&valName, L"BnxtDiag");
            RtlInitUnicodeString(&valStr, diagBuf);
            (void)NetConfigurationAssignUnicodeString(adapter->NetConfiguration, &valName, &valStr);
        }
    }
}

static EVT_WDF_WORKITEM EvtLinkWorkItem;
static EVT_WDF_TIMER    EvtLinkTimer;

_Use_decl_annotations_
static VOID
EvtLinkWorkItem(_In_ WDFWORKITEM workItem)
{
    WDFDEVICE dev = (WDFDEVICE)WdfWorkItemGetParentObject(workItem);
    BNXT_ADAPTER* adapter = BnxtGetDeviceContext(dev)->Adapter;
    if (adapter != nullptr && !adapter->AdapterStopping && adapter->InD0)
        BnxtCheckLinkStatus(adapter);
}

_Use_decl_annotations_
static VOID
EvtLinkTimer(_In_ WDFTIMER timer)
{
    WDFDEVICE dev = (WDFDEVICE)WdfTimerGetParentObject(timer);
    BNXT_ADAPTER* adapter = BnxtGetDeviceContext(dev)->Adapter;
    if (adapter != nullptr && !adapter->AdapterStopping && adapter->InD0)
        BnxtLinkScheduleCheck(adapter);
}

NTSTATUS
BnxtLinkInitialize(_In_ BNXT_ADAPTER* adapter)
{
    NTSTATUS status = STATUS_SUCCESS;

    WDF_OBJECT_ATTRIBUTES attrs;
    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.ParentObject = adapter->WdfDevice;

    WDF_WORKITEM_CONFIG wiCfg;
    WDF_WORKITEM_CONFIG_INIT(&wiCfg, EvtLinkWorkItem);
    GOTO_IF_NOT_NT_SUCCESS(Exit, status, WdfWorkItemCreate(&wiCfg, &attrs, &adapter->LinkWorkItem));

    WDF_TIMER_CONFIG tCfg;
    WDF_TIMER_CONFIG_INIT_PERIODIC(&tCfg, EvtLinkTimer, 2000);
    GOTO_IF_NOT_NT_SUCCESS(Exit, status, WdfTimerCreate(&tCfg, &attrs, &adapter->LinkTimer));

Exit:
    return status;
}

VOID
BnxtLinkScheduleCheck(_In_ BNXT_ADAPTER* adapter)
{
    if (adapter->LinkWorkItem != WDF_NO_HANDLE && !adapter->AdapterStopping && adapter->InD0)
        WdfWorkItemEnqueue(adapter->LinkWorkItem);
}

VOID
BnxtLinkStart(_In_ BNXT_ADAPTER* adapter)
{
    BnxtCheckLinkStatus(adapter);
    if (adapter->LinkTimer != WDF_NO_HANDLE)
        WdfTimerStart(adapter->LinkTimer, WDF_REL_TIMEOUT_IN_MS(2000));
}

VOID
BnxtLinkStop(_In_ BNXT_ADAPTER* adapter, _In_ BOOLEAN flushWorkItem)
{
    if (adapter->LinkTimer != WDF_NO_HANDLE)
        WdfTimerStop(adapter->LinkTimer, flushWorkItem);
    if (flushWorkItem && adapter->LinkWorkItem != WDF_NO_HANDLE)
        WdfWorkItemFlush(adapter->LinkWorkItem);
}
