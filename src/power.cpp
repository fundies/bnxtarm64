// SPDX-License-Identifier: BSD-2-Clause
// Copyright (c) 2026 Greg Williamson

#include "precomp.h"
#include "trace.h"
#include "bnxt_adapter.h"

_Use_decl_annotations_
NTSTATUS
EvtDeviceD0Entry(
    _In_ WDFDEVICE device,
    _In_ WDF_POWER_DEVICE_STATE previousState)
{
    UNREFERENCED_PARAMETER(previousState);
    BNXT_ADAPTER* adapter = BnxtGetDeviceContext(device)->Adapter;

    BNXT_LOG("EvtDeviceD0Entry (prev=%d)", previousState);
    adapter->AdapterStopping = FALSE;
    adapter->InD0 = TRUE;

    if (adapter->DefCpAllocated) {
        BnxtDbWriteCp(adapter, &adapter->DefCpRing, TRUE);
    }

    BnxtLinkStart(adapter);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS
EvtDeviceD0ExitPreInterruptsDisabled(
    _In_ WDFDEVICE device,
    _In_ WDF_POWER_DEVICE_STATE targetState)
{
    UNREFERENCED_PARAMETER(targetState);
    BNXT_ADAPTER* adapter = BnxtGetDeviceContext(device)->Adapter;

    BNXT_LOG("EvtDeviceD0ExitPreInterruptsDisabled (target=%d)", targetState);
    adapter->AdapterStopping = TRUE;
    adapter->InD0 = FALSE;

    /* Mask all BAR2 completion doorbells (DefCP + all RX/TX vectors) BEFORE WDF disconnects interrupts */
    ULONG totalVecs = 1 + adapter->NumRxQueues + adapter->NumTxQueues;
    if (totalVecs > BNXT_MAX_INTERRUPTS)
        totalVecs = BNXT_MAX_INTERRUPTS;
    for (ULONG v = 0; v < totalVecs; v++) {
        BnxtDbMaskCpNoIdx(adapter, v * 0x80);
    }
    KeMemoryBarrier();

    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS
EvtDeviceD0Exit(
    _In_ WDFDEVICE device,
    _In_ WDF_POWER_DEVICE_STATE targetState)
{
    BNXT_ADAPTER* adapter = BnxtGetDeviceContext(device)->Adapter;

    BNXT_LOG("EvtDeviceD0Exit (target=%d)", targetState);
    adapter->AdapterStopping = TRUE;
    adapter->InD0 = FALSE;

    /* Flush queued DPCs and synchronous Link/RSS work items before D3 transition */
    KeFlushQueuedDpcs();
    BnxtLinkStop(adapter, TRUE);
    if (adapter->RssWorkItem != WDF_NO_HANDLE) {
        WdfWorkItemFlush(adapter->RssWorkItem);
    }

    /* On S5 shutdown or final PnP stop (D3Final), shut down HWRM & rings WHILE still in D0 */
    if (targetState == WdfPowerDeviceD3Final) {
        BnxtShutdownHwInD0(adapter);
    }

    return STATUS_SUCCESS;
}
