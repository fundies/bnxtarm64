// SPDX-License-Identifier: BSD-2-Clause
// Copyright (c) 2026 Greg Williamson

#include "precomp.h"
#include "trace.h"
#include "bnxt_adapter.h"

EXTERN_C DRIVER_INITIALIZE DriverEntry;
static EVT_WDF_OBJECT_CONTEXT_CLEANUP EvtDriverUnloadCleanup;

_Use_decl_annotations_
EXTERN_C NTSTATUS
DriverEntry(
    _In_ PDRIVER_OBJECT driverObject,
    _In_ PUNICODE_STRING registryPath)
{
    NTSTATUS status = STATUS_SUCCESS;

    BNXT_LOG("bnxtarm64 v0.4 DriverEntry (Broadcom BCM57414 NetAdapterCx 2.2 ARM64 - RSS/CSUM/LSO/RSC)");

    WDF_DRIVER_CONFIG config;
    WDF_DRIVER_CONFIG_INIT(&config, EvtDriverDeviceAdd);
    config.DriverPoolTag = BNXT_POOL_TAG;

    WDF_OBJECT_ATTRIBUTES attrs;
    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.EvtCleanupCallback = EvtDriverUnloadCleanup;

    GOTO_IF_NOT_NT_SUCCESS(Exit, status,
        WdfDriverCreate(driverObject, registryPath, &attrs, &config, WDF_NO_HANDLE));

Exit:
    return status;
}

_Use_decl_annotations_
static VOID
EvtDriverUnloadCleanup(_In_ WDFOBJECT driverObject)
{
    UNREFERENCED_PARAMETER(driverObject);
    BNXT_LOG("bnxtarm64 unloading");
}

_Use_decl_annotations_
NTSTATUS
EvtDriverDeviceAdd(
    _In_ WDFDRIVER driver,
    _Inout_ PWDFDEVICE_INIT deviceInit)
{
    UNREFERENCED_PARAMETER(driver);
    NTSTATUS status = STATUS_SUCCESS;

    WDFDEVICE wdfDevice = WDF_NO_HANDLE;
    NETADAPTER_INIT* adapterInit = nullptr;
    NETADAPTER netAdapter = WDF_NO_HANDLE;
    BNXT_ADAPTER* adapter = nullptr;

    GOTO_IF_NOT_NT_SUCCESS(Exit, status, NetDeviceInitConfig(deviceInit));

    WDF_PNPPOWER_EVENT_CALLBACKS pnpCallbacks;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnpCallbacks);
    pnpCallbacks.EvtDevicePrepareHardware = EvtDevicePrepareHardware;
    pnpCallbacks.EvtDeviceReleaseHardware = EvtDeviceReleaseHardware;
    pnpCallbacks.EvtDeviceD0Entry = EvtDeviceD0Entry;
    pnpCallbacks.EvtDeviceD0ExitPreInterruptsDisabled = EvtDeviceD0ExitPreInterruptsDisabled;
    pnpCallbacks.EvtDeviceD0Exit = EvtDeviceD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(deviceInit, &pnpCallbacks);

    WDF_OBJECT_ATTRIBUTES devAttrs;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&devAttrs, BNXT_DEVICE_CONTEXT);

    GOTO_IF_NOT_NT_SUCCESS(Exit, status, WdfDeviceCreate(&deviceInit, &devAttrs, &wdfDevice));

    adapterInit = NetAdapterInitAllocate(wdfDevice);
    if (adapterInit == nullptr) {
        status = STATUS_INSUFFICIENT_RESOURCES;
        goto Exit;
    }

    NET_ADAPTER_DATAPATH_CALLBACKS dpCallbacks;
    NET_ADAPTER_DATAPATH_CALLBACKS_INIT(&dpCallbacks, EvtAdapterCreateTxQueue, EvtAdapterCreateRxQueue);
    NetAdapterInitSetDatapathCallbacks(adapterInit, &dpCallbacks);

    WDF_OBJECT_ATTRIBUTES adapterAttrs;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&adapterAttrs, BNXT_ADAPTER);

    status = NetAdapterCreate(adapterInit, &adapterAttrs, &netAdapter);
    NetAdapterInitFree(adapterInit);
    if (!NT_SUCCESS(status)) {
        BNXT_ERR("NetAdapterCreate failed: 0x%08X", status);
        goto Exit;
    }

    adapter = BnxtGetAdapterContext(netAdapter);
    RtlZeroMemory(adapter, sizeof(*adapter));
    adapter->WdfDevice = wdfDevice;
    adapter->NetAdapter = netAdapter;
    adapter->DefCpRing.Ring.PhysId = BNXT_NA_U16;
    adapter->DefCpRing.StatCtxId = BNXT_NA_U32;
    adapter->DefCpRing.Cons = BNXT_NA_U32;
    adapter->DefCpRing.ValidBit = TRUE;
    adapter->VnicId = BNXT_NA_U16;
    adapter->RssCtxId = BNXT_NA_U16;
    adapter->L2FilterId = BNXT_NA_U64;
    adapter->DesiredRxMask = HWRM_CFA_L2_SET_RX_MASK_INPUT_MASK_BCAST |
                             HWRM_CFA_L2_SET_RX_MASK_INPUT_MASK_ALL_MCAST |
                             HWRM_CFA_L2_SET_RX_MASK_INPUT_MASK_ANYVLAN_NONVLAN;

    BnxtGetDeviceContext(wdfDevice)->Adapter = adapter;

Exit:
    return status;
}
