// SPDX-License-Identifier: BSD-2-Clause
// Copyright (c) 2026 Greg Williamson

#include "precomp.h"
#include <initguid.h>
#include <wdmguid.h>
#include "trace.h"
#include "bnxt_adapter.h"
#include "hwrm.h"

static EVT_WDF_WORKITEM EvtRssWorkItem;

_Use_decl_annotations_
static VOID
EvtRssWorkItem(_In_ WDFWORKITEM workItem)
{
    WDFDEVICE dev = (WDFDEVICE)WdfWorkItemGetParentObject(workItem);
    BNXT_ADAPTER* adapter = BnxtGetDeviceContext(dev)->Adapter;
    if (adapter != nullptr && !adapter->AdapterStopping && adapter->InD0) {
        (void)BnxtHwrmApplyRss(adapter);
    }
}

NTSTATUS
BnxtAllocDmaBuf(
    _In_ BNXT_ADAPTER* adapter,
    _In_ SIZE_T size,
    _Out_ BNXT_DMA_BUF* buf)
{
    RtlZeroMemory(buf, sizeof(*buf));
    WDFCOMMONBUFFER cb = WDF_NO_HANDLE;
    NTSTATUS status = WdfCommonBufferCreate(
        adapter->DmaEnabler, size, WDF_NO_OBJECT_ATTRIBUTES, &cb);
    if (!NT_SUCCESS(status)) {
        BNXT_ERR("WdfCommonBufferCreate(%Iu) failed: 0x%08X", size, status);
        return status;
    }

    buf->Handle = cb;
    buf->VirtAddr = WdfCommonBufferGetAlignedVirtualAddress(cb);
    buf->PhysAddr = (UINT64)WdfCommonBufferGetAlignedLogicalAddress(cb).QuadPart;
    buf->Size = size;
    RtlZeroMemory(buf->VirtAddr, size);
    return STATUS_SUCCESS;
}

VOID
BnxtFreeDmaBuf(_Inout_ BNXT_DMA_BUF* buf)
{
    if (buf->Handle != WDF_NO_HANDLE) {
        WdfObjectDelete(buf->Handle);
        buf->Handle = WDF_NO_HANDLE;
    }
    buf->VirtAddr = nullptr;
    buf->PhysAddr = 0;
    buf->Size = 0;
}

NTSTATUS
BnxtAllocRxPool(_In_ BNXT_ADAPTER* adapter)
{
    InitializeSListHead(&adapter->RxFreeList);
    adapter->RxSlabCount = 0;
    adapter->RxBufCount = 0;
    adapter->RxBufs = nullptr;
    InterlockedExchange(&adapter->RxOsHeld, 0);

    UINT32 numSlabs = (UINT32)(adapter->NumRxQueues * BNXT_RX_SLABS_PER_QUEUE);
    if (numSlabs == 0) numSlabs = BNXT_RX_SLABS_PER_QUEUE;
    if (numSlabs > BNXT_MAX_RX_SLABS) numSlabs = BNXT_MAX_RX_SLABS;

    UINT32 totalBufs = numSlabs * BNXT_RX_BUFS_PER_SLAB;
    adapter->RxBufs = static_cast<BNXT_RX_BUF*>(ExAllocatePool2(
        POOL_FLAG_NON_PAGED, totalBufs * sizeof(BNXT_RX_BUF), BNXT_POOL_TAG));
    if (adapter->RxBufs == nullptr) {
        BNXT_ERR("Failed to allocate RxBufs metadata (%u entries)", totalBufs);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    UINT32 idx = 0;
    for (UINT32 s = 0; s < numSlabs; s++) {
        NTSTATUS st = BnxtAllocDmaBuf(adapter, BNXT_RX_SLAB_SIZE, &adapter->RxSlabs[s]);
        if (!NT_SUCCESS(st)) {
            if (s == 0) {
                BnxtFreeRxPool(adapter);
                return st;
            }
            /* Graceful partial pool if host RAM is tight */
            BNXT_LOG("RxPool stopped at %u/%u slabs due to memory limit", s, numSlabs);
            break;
        }
        adapter->RxSlabCount++;
        UINT8* baseVa = static_cast<UINT8*>(adapter->RxSlabs[s].VirtAddr);
        UINT64 basePa = adapter->RxSlabs[s].PhysAddr;
        for (UINT32 i = 0; i < BNXT_RX_BUFS_PER_SLAB; i++) {
            BNXT_RX_BUF* b = &adapter->RxBufs[idx];
            b->VirtAddr = baseVa + ((SIZE_T)i * BNXT_RX_BUF_SIZE);
            b->PhysAddr = basePa + ((UINT64)i * BNXT_RX_BUF_SIZE);
            b->Index = idx;
            b->OwnerQueue = 0xFF;
            b->State = BnxtRxBufFree;
            InterlockedPushEntrySList(&adapter->RxFreeList, &b->ListEntry);
            idx++;
        }
    }

    adapter->RxBufCount = idx;
    BNXT_LOG("RxPool allocated: %u slabs (%u MB), %u x %uB zero-copy DMA buffers",
        adapter->RxSlabCount, adapter->RxSlabCount, adapter->RxBufCount, BNXT_RX_BUF_SIZE);
    return STATUS_SUCCESS;
}

VOID
BnxtFreeRxPool(_In_ BNXT_ADAPTER* adapter)
{
    /* Wait briefly for any in-flight OS RX buffers to return via EvtAdapterReturnRxBuffer */
    for (UINT32 wait = 0; wait < 100 && InterlockedCompareExchange(&adapter->RxOsHeld, 0, 0) > 0; wait++) {
        LARGE_INTEGER delay;
        delay.QuadPart = -50000LL; /* 5 ms */
        KeDelayExecutionThread(KernelMode, FALSE, &delay);
    }

    if (InterlockedCompareExchange(&adapter->RxOsHeld, 0, 0) > 0) {
        BNXT_ERR("BnxtFreeRxPool: %ld buffers still held by OS at ReleaseHardware!", adapter->RxOsHeld);
    }

    InitializeSListHead(&adapter->RxFreeList);

    for (UINT32 s = 0; s < adapter->RxSlabCount; s++) {
        BnxtFreeDmaBuf(&adapter->RxSlabs[s]);
    }
    adapter->RxSlabCount = 0;
    adapter->RxBufCount = 0;

    if (adapter->RxBufs != nullptr) {
        ExFreePoolWithTag(adapter->RxBufs, BNXT_POOL_TAG);
        adapter->RxBufs = nullptr;
    }
}

static NTSTATUS
BnxtGetResources(
    _In_ BNXT_ADAPTER* adapter,
    _In_ WDFCMRESLIST resourcesRaw,
    _In_ WDFCMRESLIST resourcesTranslated)
{
    NTSTATUS status = STATUS_SUCCESS;
    ULONG memCount = 0;
    ULONG intCount = 0;
    ULONG rawCount = WdfCmResourceListGetCount(resourcesRaw);

    for (ULONG i = 0; i < rawCount; i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR raw = WdfCmResourceListGetDescriptor(resourcesRaw, i);
        PCM_PARTIAL_RESOURCE_DESCRIPTOR trans = WdfCmResourceListGetDescriptor(resourcesTranslated, i);

        if (raw->Type == CmResourceTypeMemory) {
            BNXT_LOG("BAR mem#%lu: phys=0x%llX len=0x%lX", memCount,
                (unsigned long long)trans->u.Memory.Start.QuadPart, trans->u.Memory.Length);
            if (memCount == 0) {
                /* BAR0: HWRM/GRC register window (64 KB) */
                adapter->HwrmBase = MmMapIoSpaceEx(
                    trans->u.Memory.Start, trans->u.Memory.Length, PAGE_READWRITE | PAGE_NOCACHE);
                adapter->HwrmSize = trans->u.Memory.Length;
            } else if (memCount == 1) {
                /* BAR2: Doorbell window (1 MB) */
                adapter->DbBase = MmMapIoSpaceEx(
                    trans->u.Memory.Start, trans->u.Memory.Length, PAGE_READWRITE | PAGE_NOCACHE);
                adapter->DbSize = trans->u.Memory.Length;
            }
            memCount++;
        } else if (raw->Type == CmResourceTypeInterrupt) {
            if (intCount < BNXT_MAX_INTERRUPTS) {
                GOTO_IF_NOT_NT_SUCCESS(Exit, status,
                    BnxtInterruptCreate(adapter->WdfDevice, adapter, intCount, raw, trans,
                        &adapter->Interrupts[intCount]));
                if (trans->Flags & CM_RESOURCE_INTERRUPT_MESSAGE)
                    adapter->MsiInterruptCount++;
                intCount++;
            }
        }
    }

    adapter->InterruptCount = intCount;

    /* Choose largest power-of-2 symmetric RX/TX queue count fitting 1 + N + N <= MsiInterruptCount */
    if (adapter->MsiInterruptCount >= 17) {
        adapter->NumRxQueues = 8;
        adapter->NumTxQueues = 8;
    } else if (adapter->MsiInterruptCount >= 9) {
        adapter->NumRxQueues = 4;
        adapter->NumTxQueues = 4;
    } else if (adapter->MsiInterruptCount >= 5) {
        adapter->NumRxQueues = 2;
        adapter->NumTxQueues = 2;
    } else {
        adapter->NumRxQueues = 1;
        adapter->NumTxQueues = 1;
    }

    BNXT_LOG("Mapped BAR0=%p(0x%IX) BAR2=%p(0x%IX) irqs=%lu(msi=%lu) queues=%luR/%luT",
        adapter->HwrmBase, adapter->HwrmSize, adapter->DbBase, adapter->DbSize,
        adapter->InterruptCount, adapter->MsiInterruptCount,
        adapter->NumRxQueues, adapter->NumTxQueues);

    if (adapter->HwrmBase == nullptr || adapter->DbBase == nullptr || adapter->InterruptCount == 0) {
        status = STATUS_RESOURCE_TYPE_NOT_FOUND;
        goto Exit;
    }

    GOTO_IF_NOT_NT_SUCCESS(Exit, status,
        WdfFdoQueryForInterface(
            adapter->WdfDevice, &GUID_BUS_INTERFACE_STANDARD,
            (PINTERFACE)&adapter->PciConfig, sizeof(BUS_INTERFACE_STANDARD), 1, nullptr));

Exit:
    return status;
}

VOID
BnxtShutdownHwInD0(_In_ BNXT_ADAPTER* adapter)
{
    if (adapter->HwrmReady) {
        adapter->VnicConfigured = FALSE;
        if (adapter->TpaHwEnabled) {
            (void)BnxtHwrmVnicTpaCfg(adapter, FALSE);
        }
        BnxtHwrmL2FilterFree(adapter, &adapter->L2FilterId);
        BnxtHwrmVnicFree(adapter, &adapter->VnicId);
        BnxtHwrmVnicRssCosLbCtxFree(adapter, &adapter->RssCtxId);

        if (adapter->DefCpAllocated) {
            BnxtDbMaskCpNoIdx(adapter, adapter->DefCpRing.Ring.DoorbellOff);
            BnxtHwrmRingFree(adapter, HWRM_RING_FREE_INPUT_RING_TYPE_L2_CMPL, &adapter->DefCpRing.Ring);
            BnxtFreeDmaBuf(&adapter->DefCpRing.Ring.Dma);
            adapter->DefCpAllocated = FALSE;
        }
        (void)BnxtHwrmFuncDrvUnrgtr(adapter);
        (void)BnxtHwrmFuncReset(adapter);
        BnxtHwrmCleanup(adapter);
    }
}

static VOID
BnxtReleaseHardware(_In_ BNXT_ADAPTER* adapter)
{
    adapter->AdapterStopping = TRUE;
    adapter->InD0 = FALSE;
    KeFlushQueuedDpcs();
    BnxtLinkStop(adapter, TRUE);
    if (adapter->RssWorkItem != WDF_NO_HANDLE) {
        WdfWorkItemFlush(adapter->RssWorkItem);
    }

    BnxtShutdownHwInD0(adapter);

    BnxtFreeRxPool(adapter);
    BnxtFreeDmaBuf(&adapter->RssGrpTblBuf);
    BnxtFreeDmaBuf(&adapter->RssKeyBuf);

    if (adapter->NetConfiguration != WDF_NO_HANDLE) {
        NetConfigurationClose(adapter->NetConfiguration);
        adapter->NetConfiguration = WDF_NO_HANDLE;
    }

    if (adapter->DbBase != nullptr) {
        MmUnmapIoSpace(adapter->DbBase, adapter->DbSize);
        adapter->DbBase = nullptr;
        adapter->DbSize = 0;
    }
    if (adapter->HwrmBase != nullptr) {
        MmUnmapIoSpace(adapter->HwrmBase, adapter->HwrmSize);
        adapter->HwrmBase = nullptr;
        adapter->HwrmSize = 0;
    }
}

_Use_decl_annotations_
NTSTATUS
EvtDevicePrepareHardware(
    _In_ WDFDEVICE device,
    _In_ WDFCMRESLIST resourcesRaw,
    _In_ WDFCMRESLIST resourcesTranslated)
{
    BNXT_ADAPTER* adapter = BnxtGetDeviceContext(device)->Adapter;
    NTSTATUS status = STATUS_SUCCESS;
    NTSTATUS addrSt = STATUS_UNSUCCESSFUL;
    ULONG addrProp = 0;
    ULONG retLen = 0;

    BNXT_LOG("EvtDevicePrepareHardware");

    GOTO_IF_NOT_NT_SUCCESS(Exit, status,
        NetAdapterOpenConfiguration(adapter->NetAdapter, WDF_NO_OBJECT_ATTRIBUTES, &adapter->NetConfiguration));

    GOTO_IF_NOT_NT_SUCCESS(Exit, status,
        BnxtGetResources(adapter, resourcesRaw, resourcesTranslated));

    /* Create 64-bit Scatter/Gather DMA enabler sized for 64KB LSOv2 before HWRM common buffer allocations */
    WDF_DMA_ENABLER_CONFIG dmaCfg;
    WDF_DMA_ENABLER_CONFIG_INIT(&dmaCfg, WdfDmaProfileScatterGather64, BNXT_DMA_MAX_LENGTH);
    dmaCfg.Flags |= WDF_DMA_ENABLER_CONFIG_REQUIRE_SINGLE_TRANSFER;
    dmaCfg.WdmDmaVersionOverride = 3;
    GOTO_IF_NOT_NT_SUCCESS(Exit, status,
        WdfDmaEnablerCreate(device, &dmaCfg, WDF_NO_OBJECT_ATTRIBUTES, &adapter->DmaEnabler));

    /* Work item for PASSIVE_LEVEL RSS indirection updates triggered from DISPATCH_LEVEL */
    {
        WDF_OBJECT_ATTRIBUTES wiAttrs;
        WDF_OBJECT_ATTRIBUTES_INIT(&wiAttrs);
        wiAttrs.ParentObject = device;
        WDF_WORKITEM_CONFIG wiCfg;
        WDF_WORKITEM_CONFIG_INIT(&wiCfg, EvtRssWorkItem);
        GOTO_IF_NOT_NT_SUCCESS(Exit, status,
            WdfWorkItemCreate(&wiCfg, &wiAttrs, &adapter->RssWorkItem));
    }

    /* Read PCI config IDs */
    DECLSPEC_ALIGN(MEMORY_ALLOCATION_ALIGNMENT) PCI_COMMON_CONFIG pciCfg;
    RtlZeroMemory(&pciCfg, sizeof(pciCfg));
    adapter->PciConfig.GetBusData(
        adapter->PciConfig.Context, PCI_WHICHSPACE_CONFIG, &pciCfg,
        FIELD_OFFSET(PCI_COMMON_CONFIG, VendorID), sizeof(PCI_COMMON_CONFIG));
    adapter->VendorId = pciCfg.VendorID;
    adapter->DeviceId = pciCfg.DeviceID;
    adapter->RevisionId = pciCfg.RevisionID;
    adapter->SubVendorId = pciCfg.u.type0.SubVendorID;
    adapter->SubDeviceId = pciCfg.u.type0.SubSystemID;

    if (NT_SUCCESS(WdfDeviceQueryProperty(device, DevicePropertyAddress, sizeof(addrProp), &addrProp, &retLen))) {
        adapter->PciDevice = (UINT16)((addrProp >> 16) & 0xFFFF);
        adapter->PciFunction = (UINT16)(addrProp & 0xFFFF);
    }

    /* HWRM initialization */
    GOTO_IF_NOT_NT_SUCCESS(Exit, status, BnxtHwrmInit(adapter));
    GOTO_IF_NOT_NT_SUCCESS(Exit, status, BnxtHwrmVerGet(adapter));
    GOTO_IF_NOT_NT_SUCCESS(Exit, status, BnxtHwrmFuncReset(adapter));
    GOTO_IF_NOT_NT_SUCCESS(Exit, status, BnxtHwrmFuncQcaps(adapter));
    GOTO_IF_NOT_NT_SUCCESS(Exit, status, BnxtHwrmFuncDrvRgtr(adapter));
    GOTO_IF_NOT_NT_SUCCESS(Exit, status, BnxtHwrmQueueQportcfg(adapter));
    BnxtHwrmCoalQcaps(adapter);

    /* Resolve CurrentAddress (honoring optional NetworkAddress override) */
    addrSt = NetConfigurationQueryLinkLayerAddress(adapter->NetConfiguration, &adapter->CurrentAddress);
    if (!NT_SUCCESS(addrSt) || adapter->CurrentAddress.Length != ETH_ALEN ||
        (adapter->CurrentAddress.Address[0] & 0x01) != 0) {
        RtlCopyMemory(&adapter->CurrentAddress, &adapter->PermanentAddress, sizeof(adapter->PermanentAddress));
    }

    /* Allocate Default / Async Completion Ring (LogicalId 0, BAR2 0x000, MSI-X vector 0) */
    adapter->DefCpRing.Ring.RingSize = BNXT_DEF_CP_RING_SIZE;
    adapter->DefCpRing.Ring.RingMask = BNXT_DEF_CP_RING_SIZE - 1;
    adapter->DefCpRing.Ring.LogicalId = BNXT_DEF_CP_LOGICAL_ID;
    adapter->DefCpRing.Ring.DoorbellOff = BNXT_DEF_CP_LOGICAL_ID * 0x80;
    adapter->DefCpRing.Ring.PhysId = BNXT_NA_U16;
    adapter->DefCpRing.Cons = BNXT_NA_U32;
    adapter->DefCpRing.ValidBit = TRUE;

    GOTO_IF_NOT_NT_SUCCESS(Exit, status,
        BnxtAllocDmaBuf(adapter, BNXT_DEF_CP_RING_SIZE * sizeof(struct cmpl_base), &adapter->DefCpRing.Ring.Dma));
    BnxtMarkCpInvalid(&adapter->DefCpRing);

    GOTO_IF_NOT_NT_SUCCESS(Exit, status,
        BnxtHwrmRingAlloc(adapter, HWRM_RING_ALLOC_INPUT_RING_TYPE_L2_CMPL,
            &adapter->DefCpRing.Ring, BNXT_NA_U16, BNXT_NA_U32, 0));
    adapter->DefCpAllocated = TRUE;

    /* Bind async firmware events to DefCpRing */
    (void)BnxtHwrmFuncCfgAsyncCr(adapter, adapter->DefCpRing.Ring.PhysId);

    /* Allocate adapter-wide zero-copy RX DMA buffer pool + RSS DMA tables + RSS context + VNIC */
    GOTO_IF_NOT_NT_SUCCESS(Exit, status, BnxtAllocRxPool(adapter));
    GOTO_IF_NOT_NT_SUCCESS(Exit, status, BnxtAllocDmaBuf(adapter, 256, &adapter->RssKeyBuf));
    GOTO_IF_NOT_NT_SUCCESS(Exit, status,
        BnxtAllocDmaBuf(adapter, HW_HASH_INDEX_SIZE * sizeof(UINT16), &adapter->RssGrpTblBuf));
    GOTO_IF_NOT_NT_SUCCESS(Exit, status, BnxtHwrmVnicRssCosLbCtxAlloc(adapter, &adapter->RssCtxId));
    GOTO_IF_NOT_NT_SUCCESS(Exit, status, BnxtHwrmVnicAlloc(adapter, &adapter->VnicId));

    GOTO_IF_NOT_NT_SUCCESS(Exit, status, BnxtLinkInitialize(adapter));

    NET_ADAPTER_LINK_STATE initLink;
    NET_ADAPTER_LINK_STATE_INIT_DISCONNECTED(&initLink);
    NetAdapterSetLinkState(adapter->NetAdapter, &initLink);

    GOTO_IF_NOT_NT_SUCCESS(Exit, status, BnxtAdapterStart(adapter));

Exit:
    if (!NT_SUCCESS(status)) {
        BNXT_ERR("EvtDevicePrepareHardware failed: 0x%08X", status);
        BnxtReleaseHardware(adapter);
    }
    return status;
}

_Use_decl_annotations_
NTSTATUS
EvtDeviceReleaseHardware(
    _In_ WDFDEVICE device,
    _In_ WDFCMRESLIST resourcesTranslated)
{
    UNREFERENCED_PARAMETER(resourcesTranslated);
    BNXT_ADAPTER* adapter = BnxtGetDeviceContext(device)->Adapter;
    BNXT_LOG("EvtDeviceReleaseHardware");
    BnxtReleaseHardware(adapter);
    return STATUS_SUCCESS;
}
