// SPDX-License-Identifier: BSD-2-Clause
// Copyright (c) 2026 Greg Williamson

#include "precomp.h"
#include "trace.h"
#include "bnxt_adapter.h"

static EVT_WDF_INTERRUPT_ISR EvtInterruptIsr;
static EVT_WDF_INTERRUPT_DPC EvtInterruptDpc;

NTSTATUS
BnxtInterruptCreate(
    _In_ WDFDEVICE wdfDevice,
    _In_ BNXT_ADAPTER* adapter,
    _In_ ULONG vectorIndex,
    _In_ PCM_PARTIAL_RESOURCE_DESCRIPTOR rawDesc,
    _In_ PCM_PARTIAL_RESOURCE_DESCRIPTOR transDesc,
    _Out_ BNXT_INTERRUPT** outIntr)
{
    NTSTATUS status = STATUS_SUCCESS;
    *outIntr = nullptr;

    WDF_OBJECT_ATTRIBUTES attrs;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, BNXT_INTERRUPT);

    WDF_INTERRUPT_CONFIG cfg;
    WDF_INTERRUPT_CONFIG_INIT(&cfg, EvtInterruptIsr, EvtInterruptDpc);
    cfg.InterruptRaw = rawDesc;
    cfg.InterruptTranslated = transDesc;

    WDFINTERRUPT wdfIntr = WDF_NO_HANDLE;
    BNXT_INTERRUPT* ctx = nullptr;
    GOTO_IF_NOT_NT_SUCCESS(Exit, status, WdfInterruptCreate(wdfDevice, &cfg, &attrs, &wdfIntr));

    ctx = BnxtGetInterruptContext(wdfIntr);
    ctx->Adapter = adapter;
    ctx->Handle = wdfIntr;
    ctx->VectorIndex = vectorIndex;
    ctx->PendingEvents = 0;
    *outIntr = ctx;

Exit:
    return status;
}

_Use_decl_annotations_
static BOOLEAN
EvtInterruptIsr(
    _In_ WDFINTERRUPT wdfInterrupt,
    _In_ ULONG messageId)
{
    UNREFERENCED_PARAMETER(messageId);
    BNXT_INTERRUPT* intr = BnxtGetInterruptContext(wdfInterrupt);
    BNXT_ADAPTER* adapter = intr->Adapter;

    if (adapter->DbBase == nullptr || adapter->AdapterStopping || !adapter->InD0)
        return FALSE;

    ULONG vec = intr->VectorIndex;
    LONG events = 0;

    if (vec == 0) {
        BnxtDbMaskCpNoIdx(adapter, 0);
        InterlockedIncrement(&adapter->IrqDefCount);
        events |= BNXT_INTR_EVENT_DEF;
        /* Fallback when < 2 MSI-X vectors: RX0 & TX0 share vector 0 */
        if (adapter->MsiInterruptCount < 2) {
            BNXT_RXQUEUE* rxq = adapter->RxQueues[0];
            if (rxq != nullptr && InterlockedCompareExchange(&rxq->NotifyEnabled, 0, 0) != 0)
                events |= BNXT_INTR_EVENT_RX;
            BNXT_TXQUEUE* txq = adapter->TxQueues[0];
            if (txq != nullptr && InterlockedCompareExchange(&txq->NotifyEnabled, 0, 0) != 0)
                events |= BNXT_INTR_EVENT_TX;
        }
    } else if (vec <= adapter->NumRxQueues) {
        BnxtDbMaskCpNoIdx(adapter, vec * 0x80);
        InterlockedIncrement(&adapter->IrqRxCount);
        ULONG q = vec - 1;
        BNXT_RXQUEUE* rxq = adapter->RxQueues[q];
        if (rxq != nullptr && InterlockedCompareExchange(&rxq->NotifyEnabled, 0, 0) != 0)
            events |= BNXT_INTR_EVENT_RX;
        /* Fallback when exactly 2 MSI-X vectors: TX0 shares vector 1 with RX0 */
        if (adapter->MsiInterruptCount == 2 && vec == 1) {
            BNXT_TXQUEUE* txq = adapter->TxQueues[0];
            if (txq != nullptr && InterlockedCompareExchange(&txq->NotifyEnabled, 0, 0) != 0)
                events |= BNXT_INTR_EVENT_TX;
        }
    } else if (vec <= adapter->NumRxQueues + adapter->NumTxQueues) {
        BnxtDbMaskCpNoIdx(adapter, vec * 0x80);
        InterlockedIncrement(&adapter->IrqTxCount);
        ULONG t = vec - 1 - adapter->NumRxQueues;
        BNXT_TXQUEUE* txq = adapter->TxQueues[t];
        if (txq != nullptr && InterlockedCompareExchange(&txq->NotifyEnabled, 0, 0) != 0)
            events |= BNXT_INTR_EVENT_TX;
    }

    if (events != 0) {
        InterlockedOr(&intr->PendingEvents, events);
        WdfInterruptQueueDpcForIsr(wdfInterrupt);
        return TRUE;
    }

    return (adapter->MsiInterruptCount > 0) ? TRUE : FALSE;
}

_Use_decl_annotations_
static VOID
EvtInterruptDpc(
    _In_ WDFINTERRUPT wdfInterrupt,
    _In_ WDFOBJECT associatedObject)
{
    UNREFERENCED_PARAMETER(associatedObject);
    BNXT_INTERRUPT* intr = BnxtGetInterruptContext(wdfInterrupt);
    BNXT_ADAPTER* adapter = intr->Adapter;

    LONG events = InterlockedExchange(&intr->PendingEvents, 0);
    if (adapter->AdapterStopping || !adapter->InD0)
        return;

    ULONG vec = intr->VectorIndex;

    if ((events & BNXT_INTR_EVENT_RX) != 0) {
        ULONG q = (vec >= 1 && vec <= adapter->NumRxQueues) ? (vec - 1) : 0;
        BNXT_RXQUEUE* rxq = adapter->RxQueues[q];
        if (rxq != nullptr && rxq->HwStarted &&
            InterlockedExchange(&rxq->NotifyEnabled, 0) != 0) {
            NetRxQueueNotifyMoreReceivedPacketsAvailable(rxq->Queue);
        }
    }

    if ((events & BNXT_INTR_EVENT_TX) != 0) {
        ULONG t = (vec > adapter->NumRxQueues && vec <= adapter->NumRxQueues + adapter->NumTxQueues)
            ? (vec - 1 - adapter->NumRxQueues) : 0;
        BNXT_TXQUEUE* txq = adapter->TxQueues[t];
        if (txq != nullptr && txq->HwStarted &&
            InterlockedExchange(&txq->NotifyEnabled, 0) != 0) {
            NetTxQueueNotifyMoreCompletedPacketsAvailable(txq->Queue);
        }
    }

    if ((events & BNXT_INTR_EVENT_DEF) != 0) {
        BnxtDrainDefCpRing(adapter);
        BnxtLinkScheduleCheck(adapter);
        if (!adapter->AdapterStopping && adapter->InD0 && adapter->DefCpAllocated) {
            BnxtDbWriteCp(adapter, &adapter->DefCpRing, TRUE);
        }
    }
}
