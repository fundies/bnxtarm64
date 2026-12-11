// SPDX-License-Identifier: BSD-2-Clause
// Copyright (c) 2026 Greg Williamson

#include "precomp.h"
#include "trace.h"
#include "hwrm.h"

static VOID
BnxtSleepMs(_In_ ULONG ms)
{
    if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
        LARGE_INTEGER interval;
        interval.QuadPart = -((LONGLONG)ms * 10000LL);
        KeDelayExecutionThread(KernelMode, FALSE, &interval);
    } else {
        for (ULONG i = 0; i < ms; i++) {
            KeStallExecutionProcessor(1000);
        }
    }
}

static VOID
BnxtHwrmInitHdr(
    _In_ BNXT_ADAPTER* adapter,
    _Inout_ void* reqBuf,
    _In_ UINT16 reqType)
{
    struct input* hdr = static_cast<struct input*>(reqBuf);
    hdr->req_type = reqType;
    hdr->cmpl_ring = BNXT_NA_U16;
    hdr->target_id = BNXT_NA_U16;
    hdr->resp_addr = adapter->HwrmRespBuf.PhysAddr;
}

static NTSTATUS
BnxtHwrmSendLocked(
    _In_ BNXT_ADAPTER* adapter,
    _Inout_ void* msg,
    _In_ UINT32 msgLen)
{
    if (adapter->HwrmBase == nullptr || adapter->HwrmRespBuf.VirtAddr == nullptr)
        return STATUS_DEVICE_NOT_READY;

    struct input* req = static_cast<struct input*>(msg);
    volatile struct hwrm_err_output* resp =
        static_cast<volatile struct hwrm_err_output*>(adapter->HwrmRespBuf.VirtAddr);

    UINT16 seqId = adapter->HwrmSeqId++;
    req->seq_id = seqId;
    adapter->LastHwrmReq = req->req_type;

    RtlZeroMemory(adapter->HwrmRespBuf.VirtAddr, BNXT_HWRM_RESP_SIZE);
    KeMemoryBarrier();

    struct hwrm_short_input shortInput;
    const UINT32* data = static_cast<const UINT32*>(msg);
    UINT32 writeLen = msgLen;
    UINT32 padLen = adapter->HwrmMaxReqLen ? adapter->HwrmMaxReqLen : BNXT_HWRM_MAX_REQ_LEN;

    if (adapter->ShortCmdRequired || msgLen > BNXT_HWRM_MAX_REQ_LEN) {
        if (adapter->HwrmShortReqBuf.VirtAddr == nullptr)
            return STATUS_INSUFFICIENT_RESOURCES;

        UINT32 extLen = adapter->HwrmMaxExtReqLen ? adapter->HwrmMaxExtReqLen : 512;
        if (msgLen > adapter->HwrmShortReqBuf.Size)
            return STATUS_INVALID_BUFFER_SIZE;

        RtlCopyMemory(adapter->HwrmShortReqBuf.VirtAddr, msg, msgLen);
        if (msgLen < extLen && extLen <= adapter->HwrmShortReqBuf.Size) {
            RtlZeroMemory(static_cast<UINT8*>(adapter->HwrmShortReqBuf.VirtAddr) + msgLen,
                          extLen - msgLen);
        }
        KeMemoryBarrier();

        RtlZeroMemory(&shortInput, sizeof(shortInput));
        shortInput.req_type = req->req_type;
        shortInput.signature = HWRM_SHORT_INPUT_SIGNATURE_SHORT_CMD;
        shortInput.size = (UINT16)msgLen;
        shortInput.req_addr = adapter->HwrmShortReqBuf.PhysAddr;

        data = reinterpret_cast<const UINT32*>(&shortInput);
        writeLen = sizeof(shortInput);
        padLen = BNXT_HWRM_SHORT_REQ_LEN;
    }

    for (UINT32 off = 0; off < writeLen; off += 4) {
        BnxtHwrmWrite32(adapter, off, *data++);
    }
    for (UINT32 off = writeLen; off < padLen; off += 4) {
        BnxtHwrmWrite32(adapter, off, 0);
    }

    /* Trigger HWRM command doorbell in BAR0 at 0x100 */
    KeMemoryBarrier();
    BnxtHwrmWrite32(adapter, 0x100, 1);

    UINT32 timeoutMs = adapter->HwrmTimeoutMs ? adapter->HwrmTimeoutMs : 2000;
    UINT16 respLen = 0;
    UINT32 elapsed = 0;
    for (elapsed = 0; elapsed < timeoutMs; elapsed++) {
        respLen = ReadUShortNoFence(reinterpret_cast<const volatile USHORT*>(&resp->resp_len));
        if (respLen >= 16 && respLen <= BNXT_HWRM_RESP_SIZE)
            break;
        BnxtSleepMs(1);
    }
    if (elapsed >= timeoutMs || respLen < 16 || respLen > BNXT_HWRM_RESP_SIZE) {
        adapter->LastHwrmErr = -110; /* ETIMEDOUT */
        BNXT_ERR("HWRM 0x%04X timed out waiting for resp_len (seq=%u)", req->req_type, seqId);
        return STATUS_IO_TIMEOUT;
    }

    volatile UINT8* validPtr = static_cast<volatile UINT8*>(adapter->HwrmRespBuf.VirtAddr) + (respLen - 1);
    for (elapsed = 0; elapsed < timeoutMs; elapsed++) {
        if (ReadUCharNoFence(validPtr) == HWRM_RESP_VALID_KEY)
            break;
        BnxtSleepMs(1);
    }
    if (elapsed >= timeoutMs) {
        adapter->LastHwrmErr = -111;
        BNXT_ERR("HWRM 0x%04X timed out waiting for valid bit (seq=%u)", req->req_type, seqId);
        return STATUS_IO_TIMEOUT;
    }

    KeMemoryBarrier();
    UINT16 errCode = ReadUShortNoFence(reinterpret_cast<const volatile USHORT*>(&resp->error_code));
    if (errCode != 0) {
        adapter->LastHwrmErr = (INT32)errCode;
        BNXT_ERR("HWRM 0x%04X failed: err=%u (seq=%u)", req->req_type, errCode, seqId);
        return STATUS_ADAPTER_HARDWARE_ERROR;
    }

    adapter->LastHwrmErr = 0;
    return STATUS_SUCCESS;
}

NTSTATUS
BnxtHwrmInit(_In_ BNXT_ADAPTER* adapter)
{
    NTSTATUS status = STATUS_SUCCESS;

    WDF_OBJECT_ATTRIBUTES attrs;
    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.ParentObject = adapter->WdfDevice;
    GOTO_IF_NOT_NT_SUCCESS(Exit, status, WdfWaitLockCreate(&attrs, &adapter->HwrmLock));

    GOTO_IF_NOT_NT_SUCCESS(Exit, status, BnxtAllocDmaBuf(adapter, BNXT_HWRM_RESP_SIZE, &adapter->HwrmRespBuf));
    GOTO_IF_NOT_NT_SUCCESS(Exit, status, BnxtAllocDmaBuf(adapter, 4096, &adapter->HwrmShortReqBuf));

    adapter->HwrmSeqId = 0;
    adapter->HwrmMaxReqLen = BNXT_HWRM_MAX_REQ_LEN;
    adapter->HwrmMaxExtReqLen = 512;
    adapter->HwrmTimeoutMs = 2000;
    adapter->ShortCmdRequired = FALSE;
    adapter->HwrmReady = TRUE;

Exit:
    return status;
}

VOID
BnxtHwrmCleanup(_In_ BNXT_ADAPTER* adapter)
{
    adapter->HwrmReady = FALSE;
    BnxtFreeDmaBuf(&adapter->HwrmShortReqBuf);
    BnxtFreeDmaBuf(&adapter->HwrmRespBuf);
}

NTSTATUS
BnxtHwrmVerGet(_In_ BNXT_ADAPTER* adapter)
{
    struct hwrm_ver_get_input req;
    RtlZeroMemory(&req, sizeof(req));
    BnxtHwrmInitHdr(adapter, &req, HWRM_VER_GET);
    req.hwrm_intf_maj = HWRM_VERSION_MAJOR;
    req.hwrm_intf_min = HWRM_VERSION_MINOR;
    req.hwrm_intf_upd = HWRM_VERSION_UPDATE;

    WdfWaitLockAcquire(adapter->HwrmLock, nullptr);
    NTSTATUS status = BnxtHwrmSendLocked(adapter, &req, sizeof(req));
    if (NT_SUCCESS(status)) {
        const struct hwrm_ver_get_output* resp =
            static_cast<const struct hwrm_ver_get_output*>(adapter->HwrmRespBuf.VirtAddr);
        adapter->FwMaj = resp->hwrm_fw_maj_8b;
        adapter->FwMin = resp->hwrm_fw_min_8b;
        adapter->FwBld = resp->hwrm_fw_bld_8b;
        adapter->FwRsv = resp->hwrm_fw_rsvd_8b;

        if (resp->max_req_win_len >= 16 && resp->max_req_win_len <= BNXT_HWRM_MAX_REQ_LEN)
            adapter->HwrmMaxReqLen = resp->max_req_win_len;
        if (resp->max_ext_req_len >= 128 && resp->max_ext_req_len <= 4096)
            adapter->HwrmMaxExtReqLen = resp->max_ext_req_len;
        if (resp->def_req_timeout >= 500 && resp->def_req_timeout <= 20000)
            adapter->HwrmTimeoutMs = resp->def_req_timeout;

        UINT32 caps = resp->dev_caps_cfg;
        if ((caps & HWRM_VER_GET_OUTPUT_DEV_CAPS_CFG_SHORT_CMD_REQUIRED) != 0)
            adapter->ShortCmdRequired = TRUE;

        BNXT_LOG("HWRM VER_GET OK: fw=%u.%u.%u.%u intf=%u.%u.%u short=%u maxReq=%u timeout=%u",
            adapter->FwMaj, adapter->FwMin, adapter->FwBld, adapter->FwRsv,
            resp->hwrm_intf_maj_8b, resp->hwrm_intf_min_8b, resp->hwrm_intf_upd_8b,
            adapter->ShortCmdRequired ? 1U : 0U, adapter->HwrmMaxReqLen, adapter->HwrmTimeoutMs);
    }
    WdfWaitLockRelease(adapter->HwrmLock);
    return status;
}

NTSTATUS
BnxtHwrmFuncReset(_In_ BNXT_ADAPTER* adapter)
{
    struct hwrm_func_reset_input req;
    RtlZeroMemory(&req, sizeof(req));
    BnxtHwrmInitHdr(adapter, &req, HWRM_FUNC_RESET);
    req.enables = 0;

    WdfWaitLockAcquire(adapter->HwrmLock, nullptr);
    NTSTATUS status = BnxtHwrmSendLocked(adapter, &req, sizeof(req));
    WdfWaitLockRelease(adapter->HwrmLock);
    return status;
}

NTSTATUS
BnxtHwrmFuncQcaps(_In_ BNXT_ADAPTER* adapter)
{
    struct hwrm_func_qcaps_input req;
    RtlZeroMemory(&req, sizeof(req));
    BnxtHwrmInitHdr(adapter, &req, HWRM_FUNC_QCAPS);
    req.fid = BNXT_NA_U16;

    WdfWaitLockAcquire(adapter->HwrmLock, nullptr);
    NTSTATUS status = BnxtHwrmSendLocked(adapter, &req, sizeof(req));
    if (NT_SUCCESS(status)) {
        const struct hwrm_func_qcaps_output* resp =
            static_cast<const struct hwrm_func_qcaps_output*>(adapter->HwrmRespBuf.VirtAddr);
        adapter->Fid = resp->fid;
        adapter->PermanentAddress.Length = ETH_ALEN;
        RtlCopyMemory(adapter->PermanentAddress.Address, resp->mac_address, ETH_ALEN);
        BNXT_LOG("FUNC_QCAPS OK: fid=%u mac=%02X:%02X:%02X:%02X:%02X:%02X",
            adapter->Fid,
            resp->mac_address[0], resp->mac_address[1], resp->mac_address[2],
            resp->mac_address[3], resp->mac_address[4], resp->mac_address[5]);
    }
    WdfWaitLockRelease(adapter->HwrmLock);
    return status;
}

NTSTATUS
BnxtHwrmFuncDrvRgtr(_In_ BNXT_ADAPTER* adapter)
{
    struct hwrm_func_drv_rgtr_input req;
    RtlZeroMemory(&req, sizeof(req));
    BnxtHwrmInitHdr(adapter, &req, HWRM_FUNC_DRV_RGTR);

    req.enables = HWRM_FUNC_DRV_RGTR_INPUT_ENABLES_OS_TYPE |
                  HWRM_FUNC_DRV_RGTR_INPUT_ENABLES_VER |
                  HWRM_FUNC_DRV_RGTR_INPUT_ENABLES_ASYNC_EVENT_FWD;
    req.os_type = HWRM_FUNC_DRV_RGTR_INPUT_OS_TYPE_WINDOWS;
    req.ver_maj = 0;
    req.ver_min = 4;
    req.ver_upd = 0;

    /* Forward link status & link speed async events */
    req.async_event_fwd[0] = (1U << HWRM_ASYNC_EVENT_CMPL_EVENT_ID_LINK_STATUS_CHANGE) |
                             (1U << HWRM_ASYNC_EVENT_CMPL_EVENT_ID_LINK_SPEED_CHANGE) |
                             (1U << HWRM_ASYNC_EVENT_CMPL_EVENT_ID_LINK_SPEED_CFG_CHANGE);

    WdfWaitLockAcquire(adapter->HwrmLock, nullptr);
    NTSTATUS status = BnxtHwrmSendLocked(adapter, &req, sizeof(req));
    WdfWaitLockRelease(adapter->HwrmLock);
    return status;
}

NTSTATUS
BnxtHwrmFuncDrvUnrgtr(_In_ BNXT_ADAPTER* adapter)
{
    struct hwrm_func_drv_unrgtr_input req;
    RtlZeroMemory(&req, sizeof(req));
    BnxtHwrmInitHdr(adapter, &req, HWRM_FUNC_DRV_UNRGTR);
    req.flags = HWRM_FUNC_DRV_UNRGTR_INPUT_FLAGS_PREPARE_FOR_SHUTDOWN;

    WdfWaitLockAcquire(adapter->HwrmLock, nullptr);
    NTSTATUS status = BnxtHwrmSendLocked(adapter, &req, sizeof(req));
    WdfWaitLockRelease(adapter->HwrmLock);
    return status;
}

NTSTATUS
BnxtHwrmQueueQportcfg(_In_ BNXT_ADAPTER* adapter)
{
    struct hwrm_queue_qportcfg_input req;
    RtlZeroMemory(&req, sizeof(req));
    BnxtHwrmInitHdr(adapter, &req, HWRM_QUEUE_QPORTCFG);
    req.flags = HWRM_QUEUE_QPORTCFG_INPUT_FLAGS_PATH_TX;

    WdfWaitLockAcquire(adapter->HwrmLock, nullptr);
    NTSTATUS status = BnxtHwrmSendLocked(adapter, &req, sizeof(req));
    if (NT_SUCCESS(status)) {
        const struct hwrm_queue_qportcfg_output* resp =
            static_cast<const struct hwrm_queue_qportcfg_output*>(adapter->HwrmRespBuf.VirtAddr);
        adapter->TxQueueId = resp->queue_id0;
        BNXT_LOG("QUEUE_QPORTCFG OK: max_q=%u tx_queue_id0=%u",
            resp->max_configurable_queues, adapter->TxQueueId);
    }
    WdfWaitLockRelease(adapter->HwrmLock);
    return status;
}

NTSTATUS
BnxtHwrmFuncCfgAsyncCr(_In_ BNXT_ADAPTER* adapter, _In_ UINT16 asyncCrId)
{
    struct hwrm_func_cfg_input req;
    RtlZeroMemory(&req, sizeof(req));
    BnxtHwrmInitHdr(adapter, &req, HWRM_FUNC_CFG);
    req.fid = BNXT_NA_U16;
    req.enables = HWRM_FUNC_CFG_INPUT_ENABLES_ASYNC_EVENT_CR;
    req.async_event_cr = asyncCrId;

    WdfWaitLockAcquire(adapter->HwrmLock, nullptr);
    NTSTATUS status = BnxtHwrmSendLocked(adapter, &req, sizeof(req));
    WdfWaitLockRelease(adapter->HwrmLock);
    return status;
}

NTSTATUS
BnxtHwrmStatCtxAlloc(_In_ BNXT_ADAPTER* adapter, _Inout_ BNXT_CP_RING* cpr)
{
    struct hwrm_stat_ctx_alloc_input req;
    RtlZeroMemory(&req, sizeof(req));
    BnxtHwrmInitHdr(adapter, &req, HWRM_STAT_CTX_ALLOC);
    req.update_period_ms = 1000;
    req.stats_dma_addr = cpr->StatBuf.PhysAddr;
    req.stats_dma_length = (UINT16)sizeof(struct ctx_hw_stats);

    WdfWaitLockAcquire(adapter->HwrmLock, nullptr);
    NTSTATUS status = BnxtHwrmSendLocked(adapter, &req, sizeof(req));
    if (NT_SUCCESS(status)) {
        const struct hwrm_stat_ctx_alloc_output* resp =
            static_cast<const struct hwrm_stat_ctx_alloc_output*>(adapter->HwrmRespBuf.VirtAddr);
        cpr->StatCtxId = resp->stat_ctx_id;
    }
    WdfWaitLockRelease(adapter->HwrmLock);
    return status;
}

VOID
BnxtHwrmStatCtxFree(_In_ BNXT_ADAPTER* adapter, _Inout_ BNXT_CP_RING* cpr)
{
    if (cpr->StatCtxId == BNXT_NA_U32)
        return;

    struct hwrm_stat_ctx_free_input req;
    RtlZeroMemory(&req, sizeof(req));
    BnxtHwrmInitHdr(adapter, &req, HWRM_STAT_CTX_FREE);
    req.stat_ctx_id = cpr->StatCtxId;

    WdfWaitLockAcquire(adapter->HwrmLock, nullptr);
    (void)BnxtHwrmSendLocked(adapter, &req, sizeof(req));
    WdfWaitLockRelease(adapter->HwrmLock);
    cpr->StatCtxId = BNXT_NA_U32;
}

NTSTATUS
BnxtHwrmRingAlloc(
    _In_ BNXT_ADAPTER* adapter,
    _In_ UINT8 ringType,
    _Inout_ BNXT_RING* ring,
    _In_ UINT16 cmplRingId,
    _In_ UINT32 statCtxId,
    _In_ UINT16 txQueueId)
{
    struct hwrm_ring_alloc_input req;
    RtlZeroMemory(&req, sizeof(req));
    BnxtHwrmInitHdr(adapter, &req, HWRM_RING_ALLOC);

    req.ring_type = ringType;
    req.page_tbl_addr = ring->Dma.PhysAddr;
    req.fbo = 0;
    req.page_tbl_depth = 0;
    req.logical_id = ring->LogicalId;
    req.length = ring->RingSize;

    if (ringType == HWRM_RING_ALLOC_INPUT_RING_TYPE_L2_CMPL) {
        req.int_mode = HWRM_RING_ALLOC_INPUT_INT_MODE_MSIX;
    } else if (ringType == HWRM_RING_ALLOC_INPUT_RING_TYPE_TX) {
        req.queue_id = txQueueId;
        req.cmpl_ring_id = cmplRingId;
        if (statCtxId != BNXT_NA_U32) {
            req.stat_ctx_id = statCtxId;
            req.enables |= HWRM_RING_ALLOC_INPUT_ENABLES_STAT_CTX_ID_VALID;
        }
    }

    WdfWaitLockAcquire(adapter->HwrmLock, nullptr);
    NTSTATUS status = BnxtHwrmSendLocked(adapter, &req, sizeof(req));
    if (NT_SUCCESS(status)) {
        const struct hwrm_ring_alloc_output* resp =
            static_cast<const struct hwrm_ring_alloc_output*>(adapter->HwrmRespBuf.VirtAddr);
        ring->PhysId = resp->ring_id;
    }
    WdfWaitLockRelease(adapter->HwrmLock);
    return status;
}

VOID
BnxtHwrmRingFree(_In_ BNXT_ADAPTER* adapter, _In_ UINT8 ringType, _Inout_ BNXT_RING* ring)
{
    if (ring->PhysId == BNXT_NA_U16)
        return;

    struct hwrm_ring_free_input req;
    RtlZeroMemory(&req, sizeof(req));
    BnxtHwrmInitHdr(adapter, &req, HWRM_RING_FREE);
    req.ring_type = ringType;
    req.ring_id = ring->PhysId;

    WdfWaitLockAcquire(adapter->HwrmLock, nullptr);
    (void)BnxtHwrmSendLocked(adapter, &req, sizeof(req));
    WdfWaitLockRelease(adapter->HwrmLock);
    ring->PhysId = BNXT_NA_U16;
}

VOID
BnxtHwrmCoalQcaps(_In_ BNXT_ADAPTER* adapter)
{
    adapter->CoalTimerUnits = 80; /* BCM57414 default: 80 ns/tick */
    adapter->CoalMaxBufs = 64;
    adapter->CoalMaxDmaBufs = 64;
    adapter->CoalMaxTmr = 2000;

    struct hwrm_ring_aggint_qcaps_input req;
    RtlZeroMemory(&req, sizeof(req));
    BnxtHwrmInitHdr(adapter, &req, HWRM_RING_AGGINT_QCAPS);

    WdfWaitLockAcquire(adapter->HwrmLock, nullptr);
    NTSTATUS status = BnxtHwrmSendLocked(adapter, &req, sizeof(req));
    if (NT_SUCCESS(status)) {
        const struct hwrm_ring_aggint_qcaps_output* resp =
            static_cast<const struct hwrm_ring_aggint_qcaps_output*>(adapter->HwrmRespBuf.VirtAddr);
        if (resp->timer_units >= 10 && resp->timer_units <= 10000)
            adapter->CoalTimerUnits = resp->timer_units;
        if (resp->num_cmpl_aggr_int_max >= 1)
            adapter->CoalMaxBufs = resp->num_cmpl_aggr_int_max;
        if (resp->num_cmpl_dma_aggr_max >= 1)
            adapter->CoalMaxDmaBufs = resp->num_cmpl_dma_aggr_max;
        if (resp->int_lat_tmr_max_max >= 1)
            adapter->CoalMaxTmr = resp->int_lat_tmr_max_max;
        BNXT_LOG("COAL_QCAPS: units=%uns maxBufs=%u maxDma=%u maxTmr=%u",
            adapter->CoalTimerUnits, adapter->CoalMaxBufs, adapter->CoalMaxDmaBufs, adapter->CoalMaxTmr);
    }
    WdfWaitLockRelease(adapter->HwrmLock);
}

NTSTATUS
BnxtHwrmRingCoalCfg(_In_ BNXT_ADAPTER* adapter, _In_ UINT16 cpRingId, _In_ BOOLEAN isRx)
{
    if (!adapter->HwrmReady || cpRingId == BNXT_NA_U16)
        return STATUS_SUCCESS;

    UINT16 units = adapter->CoalTimerUnits ? adapter->CoalTimerUnits : 80;
    UINT16 usec = isRx ? 25 : 40;
    UINT32 tmr32 = ((UINT32)usec * 1000U) / units;
    if (tmr32 < 1) tmr32 = 1;
    if (tmr32 > adapter->CoalMaxTmr) tmr32 = adapter->CoalMaxTmr;
    UINT16 tmrMax = (UINT16)tmr32;
    UINT16 tmrMin = (tmrMax > 2) ? (tmrMax / 2) : 1;
    UINT16 tmrDma = (tmrMax > 4) ? (tmrMax / 4) : 1;

    UINT16 bufs = isRx ? 64 : 32; /* 64 CP entries = 32 RX packets (2 CP entries/pkt) */
    if (bufs > adapter->CoalMaxBufs) bufs = adapter->CoalMaxBufs;
    UINT16 dmaBufs = (bufs <= adapter->CoalMaxDmaBufs) ? bufs : adapter->CoalMaxDmaBufs;

    struct hwrm_ring_cmpl_ring_cfg_aggint_params_input req;
    RtlZeroMemory(&req, sizeof(req));
    BnxtHwrmInitHdr(adapter, &req, HWRM_RING_CMPL_RING_CFG_AGGINT_PARAMS);
    req.ring_id = cpRingId;
    req.flags = HWRM_RING_CMPL_RING_CFG_AGGINT_PARAMS_INPUT_FLAGS_TIMER_RESET |
                HWRM_RING_CMPL_RING_CFG_AGGINT_PARAMS_INPUT_FLAGS_RING_IDLE;
    req.enables = HWRM_RING_CMPL_RING_CFG_AGGINT_PARAMS_INPUT_ENABLES_NUM_CMPL_DMA_AGGR |
                  HWRM_RING_CMPL_RING_CFG_AGGINT_PARAMS_INPUT_ENABLES_CMPL_AGGR_DMA_TMR |
                  HWRM_RING_CMPL_RING_CFG_AGGINT_PARAMS_INPUT_ENABLES_INT_LAT_TMR_MAX |
                  HWRM_RING_CMPL_RING_CFG_AGGINT_PARAMS_INPUT_ENABLES_INT_LAT_TMR_MIN |
                  HWRM_RING_CMPL_RING_CFG_AGGINT_PARAMS_INPUT_ENABLES_NUM_CMPL_AGGR_INT;
    req.num_cmpl_dma_aggr = dmaBufs;
    req.num_cmpl_aggr_int = bufs;
    req.int_lat_tmr_max = tmrMax;
    req.int_lat_tmr_min = tmrMin;
    req.cmpl_aggr_dma_tmr = tmrDma;

    WdfWaitLockAcquire(adapter->HwrmLock, nullptr);
    NTSTATUS status = BnxtHwrmSendLocked(adapter, &req, sizeof(req));
    WdfWaitLockRelease(adapter->HwrmLock);
    return status;
}

NTSTATUS
BnxtHwrmRingGrpAlloc(
    _In_ BNXT_ADAPTER* adapter,
    _In_ UINT16 cpRingId,
    _In_ UINT16 rxRingId,
    _In_ UINT16 agRingId,
    _In_ UINT32 statCtxId,
    _Out_ UINT16* grpIdOut)
{
    *grpIdOut = BNXT_NA_U16;

    struct hwrm_ring_grp_alloc_input req;
    RtlZeroMemory(&req, sizeof(req));
    BnxtHwrmInitHdr(adapter, &req, HWRM_RING_GRP_ALLOC);
    req.cr = cpRingId;
    req.rr = rxRingId;
    req.ar = agRingId;
    req.sc = (UINT16)statCtxId;

    WdfWaitLockAcquire(adapter->HwrmLock, nullptr);
    NTSTATUS status = BnxtHwrmSendLocked(adapter, &req, sizeof(req));
    if (NT_SUCCESS(status)) {
        const struct hwrm_ring_grp_alloc_output* resp =
            static_cast<const struct hwrm_ring_grp_alloc_output*>(adapter->HwrmRespBuf.VirtAddr);
        *grpIdOut = (UINT16)resp->ring_group_id;
    }
    WdfWaitLockRelease(adapter->HwrmLock);
    return status;
}

VOID
BnxtHwrmRingGrpFree(_In_ BNXT_ADAPTER* adapter, _Inout_ UINT16* grpId)
{
    if (*grpId == BNXT_NA_U16)
        return;

    struct hwrm_ring_grp_free_input req;
    RtlZeroMemory(&req, sizeof(req));
    BnxtHwrmInitHdr(adapter, &req, HWRM_RING_GRP_FREE);
    req.ring_group_id = *grpId;

    WdfWaitLockAcquire(adapter->HwrmLock, nullptr);
    (void)BnxtHwrmSendLocked(adapter, &req, sizeof(req));
    WdfWaitLockRelease(adapter->HwrmLock);
    *grpId = BNXT_NA_U16;
}

NTSTATUS
BnxtHwrmVnicRssCosLbCtxAlloc(_In_ BNXT_ADAPTER* adapter, _Out_ UINT16* ctxIdOut)
{
    *ctxIdOut = BNXT_NA_U16;

    struct hwrm_vnic_rss_cos_lb_ctx_alloc_input req;
    RtlZeroMemory(&req, sizeof(req));
    BnxtHwrmInitHdr(adapter, &req, HWRM_VNIC_RSS_COS_LB_CTX_ALLOC);

    WdfWaitLockAcquire(adapter->HwrmLock, nullptr);
    NTSTATUS status = BnxtHwrmSendLocked(adapter, &req, sizeof(req));
    if (NT_SUCCESS(status)) {
        const struct hwrm_vnic_rss_cos_lb_ctx_alloc_output* resp =
            static_cast<const struct hwrm_vnic_rss_cos_lb_ctx_alloc_output*>(adapter->HwrmRespBuf.VirtAddr);
        *ctxIdOut = resp->rss_cos_lb_ctx_id;
    }
    WdfWaitLockRelease(adapter->HwrmLock);
    return status;
}

VOID
BnxtHwrmVnicRssCosLbCtxFree(_In_ BNXT_ADAPTER* adapter, _Inout_ UINT16* ctxId)
{
    if (*ctxId == BNXT_NA_U16)
        return;

    struct hwrm_vnic_rss_cos_lb_ctx_free_input req;
    RtlZeroMemory(&req, sizeof(req));
    BnxtHwrmInitHdr(adapter, &req, HWRM_VNIC_RSS_COS_LB_CTX_FREE);
    req.rss_cos_lb_ctx_id = *ctxId;

    WdfWaitLockAcquire(adapter->HwrmLock, nullptr);
    (void)BnxtHwrmSendLocked(adapter, &req, sizeof(req));
    WdfWaitLockRelease(adapter->HwrmLock);
    *ctxId = BNXT_NA_U16;
}

NTSTATUS
BnxtHwrmVnicAlloc(_In_ BNXT_ADAPTER* adapter, _Out_ UINT16* vnicIdOut)
{
    *vnicIdOut = BNXT_NA_U16;

    struct hwrm_vnic_alloc_input req;
    RtlZeroMemory(&req, sizeof(req));
    BnxtHwrmInitHdr(adapter, &req, HWRM_VNIC_ALLOC);
    req.flags = HWRM_VNIC_ALLOC_INPUT_FLAGS_DEFAULT;

    WdfWaitLockAcquire(adapter->HwrmLock, nullptr);
    NTSTATUS status = BnxtHwrmSendLocked(adapter, &req, sizeof(req));
    if (NT_SUCCESS(status)) {
        const struct hwrm_vnic_alloc_output* resp =
            static_cast<const struct hwrm_vnic_alloc_output*>(adapter->HwrmRespBuf.VirtAddr);
        *vnicIdOut = (UINT16)resp->vnic_id;
    }
    WdfWaitLockRelease(adapter->HwrmLock);
    return status;
}

NTSTATUS
BnxtHwrmVnicCfg(
    _In_ BNXT_ADAPTER* adapter,
    _In_ UINT16 vnicId,
    _In_ UINT16 ringGrpId,
    _In_ UINT16 rssRule,
    _In_ UINT16 mru)
{
    struct hwrm_vnic_cfg_input req;
    RtlZeroMemory(&req, sizeof(req));
    BnxtHwrmInitHdr(adapter, &req, HWRM_VNIC_CFG);
    req.flags = HWRM_VNIC_CFG_INPUT_FLAGS_DEFAULT;
    req.enables = HWRM_VNIC_CFG_INPUT_ENABLES_DFLT_RING_GRP |
                  HWRM_VNIC_CFG_INPUT_ENABLES_RSS_RULE |
                  HWRM_VNIC_CFG_INPUT_ENABLES_MRU;
    req.vnic_id = vnicId;
    req.dflt_ring_grp = ringGrpId;
    req.rss_rule = rssRule;
    req.cos_rule = BNXT_NA_U16;
    req.lb_rule = BNXT_NA_U16;
    req.mru = mru;

    WdfWaitLockAcquire(adapter->HwrmLock, nullptr);
    NTSTATUS status = BnxtHwrmSendLocked(adapter, &req, sizeof(req));
    WdfWaitLockRelease(adapter->HwrmLock);
    return status;
}

NTSTATUS
BnxtHwrmVnicRssCfg(_In_ BNXT_ADAPTER* adapter, _In_ UINT32 hashType)
{
    if (adapter->RssCtxId == BNXT_NA_U16 ||
        adapter->RssGrpTblBuf.VirtAddr == nullptr ||
        adapter->RssKeyBuf.VirtAddr == nullptr) {
        return STATUS_DEVICE_NOT_READY;
    }

    KeMemoryBarrier();

    struct hwrm_vnic_rss_cfg_input req;
    RtlZeroMemory(&req, sizeof(req));
    BnxtHwrmInitHdr(adapter, &req, HWRM_VNIC_RSS_CFG);
    req.hash_type = hashType;
    req.vnic_id = 0; /* P4 uses rss_ctx_idx */
    req.ring_table_pair_index = 0;
    req.hash_mode_flags = HWRM_VNIC_RSS_CFG_INPUT_HASH_MODE_FLAGS_DEFAULT;
    req.ring_grp_tbl_addr = adapter->RssGrpTblBuf.PhysAddr;
    req.hash_key_tbl_addr = adapter->RssKeyBuf.PhysAddr;
    req.rss_ctx_idx = adapter->RssCtxId;
    req.flags = 0;
    req.ring_select_mode = HWRM_VNIC_RSS_CFG_INPUT_RING_SELECT_MODE_TOEPLITZ;

    WdfWaitLockAcquire(adapter->HwrmLock, nullptr);
    NTSTATUS status = BnxtHwrmSendLocked(adapter, &req, sizeof(req));
    WdfWaitLockRelease(adapter->HwrmLock);
    return status;
}

NTSTATUS
BnxtHwrmVnicTpaCfg(_In_ BNXT_ADAPTER* adapter, _In_ BOOLEAN enable)
{
    if (!adapter->HwrmReady || !adapter->InD0 || adapter->VnicId == BNXT_NA_U16)
        return STATUS_SUCCESS;

    struct hwrm_vnic_tpa_cfg_input req;
    RtlZeroMemory(&req, sizeof(req));
    BnxtHwrmInitHdr(adapter, &req, HWRM_VNIC_TPA_CFG);
    req.vnic_id = adapter->VnicId;

    if (enable) {
        req.flags = HWRM_VNIC_TPA_CFG_INPUT_FLAGS_TPA |
                    HWRM_VNIC_TPA_CFG_INPUT_FLAGS_RSC_WND_UPDATE;
        req.enables = HWRM_VNIC_TPA_CFG_INPUT_ENABLES_MAX_AGG_SEGS |
                      HWRM_VNIC_TPA_CFG_INPUT_ENABLES_MAX_AGGS;
        req.max_agg_segs = 5;   /* log2(32) = 32 TCP segments (~46 KB max < 64 KB IPv4 limit) */
        req.max_aggs = 6;       /* log2(64) = 64 concurrent TPA aggregations */
    }

    WdfWaitLockAcquire(adapter->HwrmLock, nullptr);
    NTSTATUS status = BnxtHwrmSendLocked(adapter, &req, sizeof(req));
    WdfWaitLockRelease(adapter->HwrmLock);
    if (NT_SUCCESS(status)) {
        adapter->TpaHwEnabled = enable;
        BNXT_LOG("VNIC_TPA_CFG OK: vnic=%u enable=%u", adapter->VnicId, enable ? 1U : 0U);
    } else {
        BNXT_ERR("VNIC_TPA_CFG failed: vnic=%u enable=%u st=0x%08X", adapter->VnicId, enable ? 1U : 0U, status);
    }
    return status;
}

NTSTATUS
BnxtHwrmApplyRss(_In_ BNXT_ADAPTER* adapter)
{
    if (!adapter->HwrmReady || !adapter->InD0 || adapter->AdapterStopping)
        return STATUS_SUCCESS;
    if (adapter->VnicId == BNXT_NA_U16 || adapter->RssCtxId == BNXT_NA_U16)
        return STATUS_SUCCESS;

    BNXT_RXQUEUE* rxq0 = adapter->RxQueues[0];
    if (rxq0 == nullptr || !rxq0->HwStarted || rxq0->RingGrpId == BNXT_NA_U16)
        return STATUS_SUCCESS;

    UINT16 dfltGrp = rxq0->RingGrpId;
    UINT16* rgt = static_cast<UINT16*>(adapter->RssGrpTblBuf.VirtAddr);
    if (rgt != nullptr) {
        for (UINT32 i = 0; i < HW_HASH_INDEX_SIZE; i++) {
            UINT32 qid = adapter->RssIndirValid ? adapter->RssIndirQueueIds[i] : 0;
            UINT16 grp = dfltGrp;
            if (qid < BNXT_MAX_RX_QUEUES) {
                BNXT_RXQUEUE* q = adapter->RxQueues[qid];
                if (q != nullptr && q->HwStarted && q->RingGrpId != BNXT_NA_U16)
                    grp = q->RingGrpId;
            }
            rgt[i] = grp;
        }
        KeMemoryBarrier();
    }

    BOOLEAN enableHwRss = (adapter->RssEnabled && adapter->RssKeyValid && adapter->RssHashType != 0);
    NTSTATUS status = STATUS_SUCCESS;
    if (enableHwRss) {
        status = BnxtHwrmVnicRssCfg(adapter, adapter->RssHashType);
        if (!NT_SUCCESS(status)) {
            BNXT_ERR("BnxtHwrmVnicRssCfg failed: 0x%08X", status);
            return status;
        }
    }

    status = BnxtHwrmVnicCfg(adapter, adapter->VnicId, dfltGrp,
        enableHwRss ? adapter->RssCtxId : BNXT_NA_U16, BNXT_MRU_SIZE);
    if (NT_SUCCESS(status)) {
        adapter->VnicConfigured = TRUE;
        BOOLEAN wantTpa = (adapter->RscV4 || adapter->RscV6);
        if (wantTpa != adapter->TpaHwEnabled) {
            (void)BnxtHwrmVnicTpaCfg(adapter, wantTpa);
        }
    }
    return status;
}

NTSTATUS
BnxtHwrmDisableRss(_In_ BNXT_ADAPTER* adapter)
{
    if (!adapter->HwrmReady || !adapter->InD0 || adapter->VnicId == BNXT_NA_U16)
        return STATUS_SUCCESS;

    BNXT_RXQUEUE* rxq0 = adapter->RxQueues[0];
    if (rxq0 == nullptr || !rxq0->HwStarted || rxq0->RingGrpId == BNXT_NA_U16)
        return STATUS_SUCCESS;

    return BnxtHwrmVnicCfg(adapter, adapter->VnicId, rxq0->RingGrpId, BNXT_NA_U16, BNXT_MRU_SIZE);
}

VOID
BnxtHwrmVnicFree(_In_ BNXT_ADAPTER* adapter, _Inout_ UINT16* vnicId)
{
    if (*vnicId == BNXT_NA_U16)
        return;

    struct hwrm_vnic_free_input req;
    RtlZeroMemory(&req, sizeof(req));
    BnxtHwrmInitHdr(adapter, &req, HWRM_VNIC_FREE);
    req.vnic_id = *vnicId;

    WdfWaitLockAcquire(adapter->HwrmLock, nullptr);
    (void)BnxtHwrmSendLocked(adapter, &req, sizeof(req));
    WdfWaitLockRelease(adapter->HwrmLock);
    *vnicId = BNXT_NA_U16;
}

NTSTATUS
BnxtHwrmL2FilterAlloc(
    _In_ BNXT_ADAPTER* adapter,
    _In_ UINT16 vnicId,
    _In_reads_bytes_(6) const UINT8* mac,
    _Out_ UINT64* filterIdOut)
{
    *filterIdOut = BNXT_NA_U64;

    struct hwrm_cfa_l2_filter_alloc_input req;
    RtlZeroMemory(&req, sizeof(req));
    BnxtHwrmInitHdr(adapter, &req, HWRM_CFA_L2_FILTER_ALLOC);
    req.flags = HWRM_CFA_L2_FILTER_ALLOC_INPUT_FLAGS_PATH_RX;
    req.enables = HWRM_CFA_L2_FILTER_ALLOC_INPUT_ENABLES_L2_ADDR |
                  HWRM_CFA_L2_FILTER_ALLOC_INPUT_ENABLES_L2_ADDR_MASK |
                  HWRM_CFA_L2_FILTER_ALLOC_INPUT_ENABLES_DST_ID;
    req.dst_id = vnicId;
    RtlCopyMemory(req.l2_addr, mac, ETH_ALEN);
    RtlFillMemory(req.l2_addr_mask, ETH_ALEN, 0xFF);

    WdfWaitLockAcquire(adapter->HwrmLock, nullptr);
    NTSTATUS status = BnxtHwrmSendLocked(adapter, &req, sizeof(req));
    if (NT_SUCCESS(status)) {
        const struct hwrm_cfa_l2_filter_alloc_output* resp =
            static_cast<const struct hwrm_cfa_l2_filter_alloc_output*>(adapter->HwrmRespBuf.VirtAddr);
        *filterIdOut = resp->l2_filter_id;
    }
    WdfWaitLockRelease(adapter->HwrmLock);
    return status;
}

VOID
BnxtHwrmL2FilterFree(_In_ BNXT_ADAPTER* adapter, _Inout_ UINT64* filterId)
{
    if (*filterId == BNXT_NA_U64)
        return;

    struct hwrm_cfa_l2_filter_free_input req;
    RtlZeroMemory(&req, sizeof(req));
    BnxtHwrmInitHdr(adapter, &req, HWRM_CFA_L2_FILTER_FREE);
    req.l2_filter_id = *filterId;

    WdfWaitLockAcquire(adapter->HwrmLock, nullptr);
    (void)BnxtHwrmSendLocked(adapter, &req, sizeof(req));
    WdfWaitLockRelease(adapter->HwrmLock);
    *filterId = BNXT_NA_U64;
}

NTSTATUS
BnxtHwrmSetRxMask(_In_ BNXT_ADAPTER* adapter, _In_ UINT16 vnicId, _In_ UINT32 rxMask)
{
    struct hwrm_cfa_l2_set_rx_mask_input req;
    RtlZeroMemory(&req, sizeof(req));
    BnxtHwrmInitHdr(adapter, &req, HWRM_CFA_L2_SET_RX_MASK);
    req.vnic_id = vnicId;
    req.mask = rxMask;
    adapter->LastRxFilterMask = rxMask;

    WdfWaitLockAcquire(adapter->HwrmLock, nullptr);
    NTSTATUS status = BnxtHwrmSendLocked(adapter, &req, sizeof(req));
    WdfWaitLockRelease(adapter->HwrmLock);
    return status;
}

NTSTATUS
BnxtHwrmPortPhyQcfg(
    _In_ BNXT_ADAPTER* adapter,
    _Out_ BOOLEAN* linkUp,
    _Out_ UINT16* rawSpeed,
    _Out_ UINT8* rawLink)
{
    *linkUp = FALSE;
    *rawSpeed = 0;
    *rawLink = 0;

    struct hwrm_port_phy_qcfg_input req;
    RtlZeroMemory(&req, sizeof(req));
    BnxtHwrmInitHdr(adapter, &req, HWRM_PORT_PHY_QCFG);

    WdfWaitLockAcquire(adapter->HwrmLock, nullptr);
    NTSTATUS status = BnxtHwrmSendLocked(adapter, &req, sizeof(req));
    if (NT_SUCCESS(status)) {
        const struct hwrm_port_phy_qcfg_output* resp =
            static_cast<const struct hwrm_port_phy_qcfg_output*>(adapter->HwrmRespBuf.VirtAddr);
        *rawLink = resp->link;
        *rawSpeed = resp->link_speed;
        *linkUp = (resp->link == HWRM_PORT_PHY_QCFG_OUTPUT_LINK_LINK) ? TRUE : FALSE;
    }
    WdfWaitLockRelease(adapter->HwrmLock);
    return status;
}
