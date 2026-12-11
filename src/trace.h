// SPDX-License-Identifier: BSD-2-Clause
// Copyright (c) 2026 Greg Williamson

#pragma once

#define BNXT_LOG(fmt, ...) \
    KdPrintEx((DPFLTR_IHVNETWORK_ID, DPFLTR_INFO_LEVEL, "bnxtarm64: " fmt "\n", ##__VA_ARGS__))

#define BNXT_ERR(fmt, ...) \
    KdPrintEx((DPFLTR_IHVNETWORK_ID, DPFLTR_ERROR_LEVEL, "bnxtarm64: ERR: " fmt "\n", ##__VA_ARGS__))

#define GOTO_IF_NOT_NT_SUCCESS(label, statusVar, expr) \
    do {                                               \
        (statusVar) = (expr);                          \
        if (!NT_SUCCESS(statusVar)) {                  \
            BNXT_ERR(#expr " failed: 0x%08X", (statusVar)); \
            goto label;                                \
        }                                              \
    } while (0)
