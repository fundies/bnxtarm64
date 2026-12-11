// SPDX-License-Identifier: BSD-2-Clause
// Copyright (c) 2026 Greg Williamson

#pragma once

#include <ntddk.h>
#include <wdf.h>
#include <netadaptercx.h>
#include <net/packet.h>
#include <net/fragment.h>
#include <net/logicaladdress.h>
#include <net/virtualaddress.h>
#include <net/returncontext.h>
#include <net/checksum.h>
#include <net/gso.h>
#include <net/packethash.h>
#include <net/rsc.h>
#include <ntstrsafe.h>
#include <ntintsafe.h>

typedef UINT8   uint8_t;
typedef UINT16  uint16_t;
typedef UINT32  uint32_t;
typedef UINT64  uint64_t;
typedef INT8    int8_t;
typedef INT16   int16_t;
typedef INT32   int32_t;
typedef INT64   int64_t;

#ifndef UINT8_C
#define UINT8_C(x)  ((UINT8)(x))
#endif
#ifndef UINT16_C
#define UINT16_C(x) ((UINT16)(x))
#endif
#ifndef UINT32_C
#define UINT32_C(x) ((UINT32)(x##U))
#endif
#ifndef UINT64_C
#define UINT64_C(x) ((UINT64)(x##ULL))
#endif

#pragma warning(push)
#pragma warning(disable: 4200 4201 4214)
#include "shared/hsi_struct_def.h"
#pragma warning(pop)

#define BNXT_POOL_TAG 'txnb'
#define ETH_ALEN 6
