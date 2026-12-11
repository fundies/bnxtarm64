// SPDX-License-Identifier: BSD-2-Clause
// Copyright (c) 2026 Greg Williamson

#pragma once

#include "bnxt_adapter.h"

NTSTATUS BnxtHwrmInit(_In_ BNXT_ADAPTER* adapter);
VOID BnxtHwrmCleanup(_In_ BNXT_ADAPTER* adapter);

NTSTATUS BnxtHwrmVerGet(_In_ BNXT_ADAPTER* adapter);
NTSTATUS BnxtHwrmFuncReset(_In_ BNXT_ADAPTER* adapter);
NTSTATUS BnxtHwrmFuncQcaps(_In_ BNXT_ADAPTER* adapter);
NTSTATUS BnxtHwrmFuncDrvRgtr(_In_ BNXT_ADAPTER* adapter);
NTSTATUS BnxtHwrmFuncDrvUnrgtr(_In_ BNXT_ADAPTER* adapter);
NTSTATUS BnxtHwrmQueueQportcfg(_In_ BNXT_ADAPTER* adapter);
NTSTATUS BnxtHwrmFuncCfgAsyncCr(_In_ BNXT_ADAPTER* adapter, _In_ UINT16 asyncCrId);

NTSTATUS BnxtHwrmStatCtxAlloc(_In_ BNXT_ADAPTER* adapter, _Inout_ BNXT_CP_RING* cpr);
VOID BnxtHwrmStatCtxFree(_In_ BNXT_ADAPTER* adapter, _Inout_ BNXT_CP_RING* cpr);

NTSTATUS BnxtHwrmRingAlloc(_In_ BNXT_ADAPTER* adapter, _In_ UINT8 ringType, _Inout_ BNXT_RING* ring,
    _In_ UINT16 cmplRingId, _In_ UINT32 statCtxId, _In_ UINT16 txQueueId);
VOID BnxtHwrmRingFree(_In_ BNXT_ADAPTER* adapter, _In_ UINT8 ringType, _Inout_ BNXT_RING* ring);
VOID BnxtHwrmCoalQcaps(_In_ BNXT_ADAPTER* adapter);
NTSTATUS BnxtHwrmRingCoalCfg(_In_ BNXT_ADAPTER* adapter, _In_ UINT16 cpRingId, _In_ BOOLEAN isRx);

NTSTATUS BnxtHwrmRingGrpAlloc(_In_ BNXT_ADAPTER* adapter, _In_ UINT16 cpRingId, _In_ UINT16 rxRingId,
    _In_ UINT16 agRingId, _In_ UINT32 statCtxId, _Out_ UINT16* grpIdOut);
VOID BnxtHwrmRingGrpFree(_In_ BNXT_ADAPTER* adapter, _Inout_ UINT16* grpId);

NTSTATUS BnxtHwrmVnicRssCosLbCtxAlloc(_In_ BNXT_ADAPTER* adapter, _Out_ UINT16* ctxIdOut);
VOID BnxtHwrmVnicRssCosLbCtxFree(_In_ BNXT_ADAPTER* adapter, _Inout_ UINT16* ctxId);

NTSTATUS BnxtHwrmVnicAlloc(_In_ BNXT_ADAPTER* adapter, _Out_ UINT16* vnicIdOut);
NTSTATUS BnxtHwrmVnicCfg(_In_ BNXT_ADAPTER* adapter, _In_ UINT16 vnicId, _In_ UINT16 ringGrpId,
    _In_ UINT16 rssRule, _In_ UINT16 mru);
VOID BnxtHwrmVnicFree(_In_ BNXT_ADAPTER* adapter, _Inout_ UINT16* vnicId);

NTSTATUS BnxtHwrmVnicRssCfg(_In_ BNXT_ADAPTER* adapter, _In_ UINT32 hashType);
NTSTATUS BnxtHwrmVnicTpaCfg(_In_ BNXT_ADAPTER* adapter, _In_ BOOLEAN enable);
NTSTATUS BnxtHwrmApplyRss(_In_ BNXT_ADAPTER* adapter);
NTSTATUS BnxtHwrmDisableRss(_In_ BNXT_ADAPTER* adapter);

NTSTATUS BnxtHwrmL2FilterAlloc(_In_ BNXT_ADAPTER* adapter, _In_ UINT16 vnicId, _In_reads_bytes_(6) const UINT8* mac,
    _Out_ UINT64* filterIdOut);
VOID BnxtHwrmL2FilterFree(_In_ BNXT_ADAPTER* adapter, _Inout_ UINT64* filterId);
NTSTATUS BnxtHwrmSetRxMask(_In_ BNXT_ADAPTER* adapter, _In_ UINT16 vnicId, _In_ UINT32 rxMask);

NTSTATUS BnxtHwrmPortPhyQcfg(_In_ BNXT_ADAPTER* adapter, _Out_ BOOLEAN* linkUp, _Out_ UINT16* rawSpeed,
    _Out_ UINT8* rawLink);
