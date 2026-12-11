// SPDX-License-Identifier: BSD-2-Clause
// Copyright (c) 2026 Greg Williamson

#pragma once

#include "precomp.h"

#define BNXT_MAX_RX_QUEUES      8
#define BNXT_MAX_TX_QUEUES      8
#define BNXT_MAX_INTERRUPTS     20
#define BNXT_HWRM_MAX_REQ_LEN   128
#define BNXT_HWRM_RESP_SIZE     4096
#define BNXT_HWRM_SHORT_REQ_LEN 16

/* Ring sizes (all powers of 2; RX CP >= 4 * RX so TPA_START + TPA_END + ABUF bursts never overrun) */
#define BNXT_DEF_CP_RING_SIZE   256
#define BNXT_RX_RING_SIZE       512
#define BNXT_RX_AGG_RING_SIZE   1024
#define BNXT_RX_CP_RING_SIZE    4096
#define BNXT_TX_RING_SIZE       1024
#define BNXT_TX_CP_RING_SIZE    1024
#define BNXT_RX_BUF_SIZE        2048
#define BNXT_RX_MAX_FRAME_SIZE  65536
#define BNXT_RX_SLAB_SIZE       (1024U * 1024U)
#define BNXT_RX_BUFS_PER_SLAB   (BNXT_RX_SLAB_SIZE / BNXT_RX_BUF_SIZE)
#define BNXT_RX_SLABS_PER_QUEUE 4       /* 4 MB = 2048 x 2KB buffers per RX queue (512 RX + 1024 AGG + 512 OS spare) */
#define BNXT_MAX_RX_SLABS       (BNXT_MAX_RX_QUEUES * BNXT_RX_SLABS_PER_QUEUE)
#define BNXT_MAX_TPA            128
#define BNXT_MRU_SIZE           1522
#define BNXT_MAX_TX_FRAGS       30
#define BNXT_MAX_LSO_SIZE       64000
#define BNXT_DMA_MAX_LENGTH     66560   /* 64KB LSO + headers */
#define BNXT_TX_PAD_SLOTS       16
#define BNXT_TX_PAD_STRIDE      64

#define BNXT_NA_U16             ((UINT16)0xFFFFU)
#define BNXT_NA_U32             ((UINT32)0xFFFFFFFFU)
#define BNXT_NA_U64             ((UINT64)0xFFFFFFFFFFFFFFFFULL)

/* Logical ring IDs on BCM57414 P4:
 *   0                                       : Default async CP ring (MSI-X 0, BAR2 0x000)
 *   1 .. NumRxQueues                        : RX queue q (RX + RX CP, MSI-X 1+q)
 *   1+NumRx .. NumRx+NumTx                  : TX queue t (TX + TX CP, MSI-X 1+NumRx+t)
 *   1+NumRx+NumTx .. 2*NumRx+NumTx          : RX AGG queue q (no MSI-X, BAR2 doorbell only)
 */
#define BNXT_DEF_CP_LOGICAL_ID  0

enum BNXT_RX_BUF_STATE : UINT8 {
    BnxtRxBufFree = 0,
    BnxtRxBufRxRing = 1,
    BnxtRxBufAgRing = 2,
    BnxtRxBufTpaHeld = 3,
    BnxtRxBufInOs = 4,
};

struct DECLSPEC_ALIGN(MEMORY_ALLOCATION_ALIGNMENT) BNXT_RX_BUF {
    SLIST_ENTRY     ListEntry;      /* Must be first and 16B-aligned on ARM64 */
    PVOID           VirtAddr;
    UINT64          PhysAddr;
    UINT32          Index;
    UINT8           OwnerQueue;
    volatile UINT8  State;
    UINT16          Reserved;
    UINT64          Pad;            /* Keep sizeof == 48 (multiple of 16) */
};
C_ASSERT((sizeof(BNXT_RX_BUF) % MEMORY_ALLOCATION_ALIGNMENT) == 0);

struct BNXT_TPA_INFO {
    BOOLEAN         Active;
    UINT16          FlagsType;
    UINT16          Len;
    UINT8           RssHashType;
    UINT32          RssHash;
    UINT32          Flags2;
    UINT32          BufIndex;
};

struct BNXT_ADAPTER;

struct BNXT_DMA_BUF {
    WDFCOMMONBUFFER Handle;
    PVOID           VirtAddr;
    UINT64          PhysAddr;
    SIZE_T          Size;
};

struct BNXT_RING {
    BNXT_DMA_BUF    Dma;
    UINT32          RingSize;
    UINT32          RingMask;
    UINT16          LogicalId;   /* P4 doorbell index & MSI-X vector */
    UINT16          PhysId;      /* Returned by HWRM_RING_ALLOC */
    UINT32          DoorbellOff; /* BAR2 byte offset = LogicalId * 0x80 */
};

struct BNXT_CP_RING {
    BNXT_RING       Ring;
    UINT32          Cons;        /* Last consumed index (starts at UINT32_MAX) */
    BOOLEAN         ValidBit;    /* Expected phase bit (starts at TRUE = 1) */
    UINT32          StatCtxId;
    BNXT_DMA_BUF    StatBuf;
};

#define BNXT_INTR_EVENT_DEF     0x01
#define BNXT_INTR_EVENT_RX      0x02
#define BNXT_INTR_EVENT_TX      0x04

struct BNXT_INTERRUPT {
    BNXT_ADAPTER*   Adapter;
    WDFINTERRUPT    Handle;
    ULONG           VectorIndex;
    volatile LONG   PendingEvents;
};
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(BNXT_INTERRUPT, BnxtGetInterruptContext);

struct BNXT_TXQUEUE {
    BNXT_ADAPTER*           Adapter;
    NETPACKETQUEUE          Queue;
    ULONG                   QueueId;
    NET_RING_COLLECTION const* Rings;
    NET_EXTENSION           LogicalAddressExtension;
    NET_EXTENSION           VirtualAddressExtension;
    NET_EXTENSION           ChecksumExtension;
    NET_EXTENSION           GsoExtension;

    BNXT_CP_RING            CpRing;
    BNXT_RING               TxRing;
    UINT32                  Prod;        /* Next TX BD producer index */
    UINT32                  FreeBds;     /* Available TX BDs */
    UINT32                  CompletedPkts;
    UINT32                  SubmittedPkts;
    volatile LONG           NotifyEnabled;

    /* Bounce buffer for tiny (<17B) packets */
    BNXT_DMA_BUF            PadBuf;
    UINT32                  PadCursor;

    /* Track BDs per in-flight NetAdapterCx packet slot (indexed by packet ring index) */
    UINT16*                 PktBdCounts;
    UINT32                  PktRingSize;
    volatile BOOLEAN        HwStarted;
};
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(BNXT_TXQUEUE, BnxtGetTxQueueContext);

struct BNXT_RXQUEUE {
    BNXT_ADAPTER*           Adapter;
    NETPACKETQUEUE          Queue;
    ULONG                   QueueId;
    NET_RING_COLLECTION const* Rings;
    NET_EXTENSION           VirtualAddressExtension;
    NET_EXTENSION           ReturnContextExtension;
    NET_EXTENSION           ChecksumExtension;
    NET_EXTENSION           HashExtension;
    NET_EXTENSION           RscExtension;

    BNXT_CP_RING            CpRing;
    BNXT_RING               RxRing;
    BNXT_RING               AgRing;
    UINT32                  Prod;        /* Next RX BD producer index */
    UINT32                  InFlight;    /* Number of RX BDs currently owned by hardware */
    UINT32                  AgProd;      /* Next RX AGG BD producer index */
    UINT32                  AgInFlight;  /* Number of RX AGG BDs currently owned by hardware */
    UINT32                  FragRingSize;
    UINT16                  RingGrpId;
    BNXT_TPA_INFO*          TpaInfo;     /* BNXT_MAX_TPA entries */
    volatile LONG           NotifyEnabled;
    volatile BOOLEAN        HwStarted;
};
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(BNXT_RXQUEUE, BnxtGetRxQueueContext);

struct BNXT_ADAPTER {
    WDFDEVICE               WdfDevice;
    NETADAPTER              NetAdapter;
    NETCONFIGURATION        NetConfiguration;
    WDFDMAENABLER           DmaEnabler;
    BUS_INTERFACE_STANDARD  PciConfig;

    /* PCI BAR0 (HWRM/GRC, 64KB) and BAR2 (Doorbells, 1MB) */
    PVOID                   HwrmBase;
    SIZE_T                  HwrmSize;
    PVOID                   DbBase;
    SIZE_T                  DbSize;

    /* PCI IDs */
    UINT16                  VendorId;
    UINT16                  DeviceId;
    UINT16                  SubVendorId;
    UINT16                  SubDeviceId;
    UINT8                   RevisionId;
    UINT16                  PciDevice;
    UINT16                  PciFunction;

    /* HWRM state */
    WDFWAITLOCK             HwrmLock;
    BNXT_DMA_BUF            HwrmRespBuf;
    BNXT_DMA_BUF            HwrmShortReqBuf;
    UINT16                  HwrmSeqId;
    UINT16                  HwrmMaxReqLen;
    UINT16                  HwrmMaxExtReqLen;
    UINT32                  HwrmTimeoutMs;
    BOOLEAN                 ShortCmdRequired;
    BOOLEAN                 HwrmReady;
    UINT8                   FwMaj, FwMin, FwBld, FwRsv;
    UINT16                  Fid;
    UINT8                   TxQueueId;
    UINT16                  CoalTimerUnits;
    UINT16                  CoalMaxBufs;
    UINT16                  CoalMaxDmaBufs;
    UINT16                  CoalMaxTmr;

    /* Default async completion ring (Vector 0) */
    BNXT_CP_RING            DefCpRing;
    BOOLEAN                 DefCpAllocated;

    /* Adapter-wide VNIC & RSS hardware state (shared across all RX queues) */
    UINT16                  VnicId;
    UINT16                  RssCtxId;
    UINT64                  L2FilterId;
    BOOLEAN                 VnicConfigured;
    UINT32                  DesiredRxMask;
    BNXT_DMA_BUF            RssKeyBuf;      /* 40B Toeplitz key (allocated 256B) */
    BNXT_DMA_BUF            RssGrpTblBuf;   /* 128 x UINT16 RingGrpId (256B) */
    UINT32                  RssIndirQueueIds[HW_HASH_INDEX_SIZE];
    UINT32                  RssHashType;
    volatile BOOLEAN        RssEnabled;
    volatile BOOLEAN        RssKeyValid;
    volatile BOOLEAN        RssIndirValid;
    WDFWORKITEM             RssWorkItem;

    /* Adapter-wide zero-copy Driver-Managed RX DMA buffer pool (lifetime: PrepareHardware..ReleaseHardware) */
    BNXT_DMA_BUF            RxSlabs[BNXT_MAX_RX_SLABS];
    UINT32                  RxSlabCount;
    BNXT_RX_BUF*            RxBufs;
    UINT32                  RxBufCount;
    SLIST_HEADER            RxFreeList;
    volatile LONG           RxOsHeld;

    /* Offload enable state (set by NetAdapterCx callbacks) */
    volatile BOOLEAN        TxIpCsum;
    volatile BOOLEAN        TxTcpCsum;
    volatile BOOLEAN        TxUdpCsum;
    volatile BOOLEAN        RxIpCsum;
    volatile BOOLEAN        RxTcpCsum;
    volatile BOOLEAN        RxUdpCsum;
    volatile BOOLEAN        LsoV4;
    volatile BOOLEAN        LsoV6;
    volatile BOOLEAN        RscV4;
    volatile BOOLEAN        RscV6;
    volatile BOOLEAN        TpaHwEnabled;

    /* Interrupts & queue counts */
    BNXT_INTERRUPT*         Interrupts[BNXT_MAX_INTERRUPTS];
    ULONG                   InterruptCount;
    ULONG                   MsiInterruptCount;
    ULONG                   NumRxQueues;
    ULONG                   NumTxQueues;

    /* Active queues indexed by QueueId */
    BNXT_RXQUEUE* volatile  RxQueues[BNXT_MAX_RX_QUEUES];
    BNXT_TXQUEUE* volatile  TxQueues[BNXT_MAX_TX_QUEUES];

    /* MAC & link */
    NET_ADAPTER_LINK_LAYER_ADDRESS PermanentAddress;
    NET_ADAPTER_LINK_LAYER_ADDRESS CurrentAddress;
    WDFWORKITEM             LinkWorkItem;
    WDFTIMER                LinkTimer;
    BOOLEAN                 LinkUp;
    UINT64                  LinkSpeedBps;
    UINT16                  RawLinkSpeed;
    UINT8                   RawLinkStatus;
    volatile BOOLEAN        AdapterStopping;
    volatile BOOLEAN        InD0;

    /* Live diagnostics */
    volatile LONG           IrqDefCount;
    volatile LONG           IrqRxCount;
    volatile LONG           IrqTxCount;
    volatile LONG           TxSubmitted;
    volatile LONG           TxCompleted;
    volatile LONG           TxErrors;
    volatile LONG           TxLsoPkts;
    volatile LONG           TxCsumPkts;
    volatile LONG           RxPosted;
    volatile LONG           RxIndicated;
    volatile LONG           RxErrors;
    volatile LONG           RxBadLen;
    volatile LONG           RxOpaqueMismatch;
    volatile LONG           RxCsumOk;
    volatile LONG           RxRssHits;
    volatile LONG           RxRscPkts;
    volatile LONG           RxRscSegs;
    volatile LONG           RxPoolEmpty;
    UINT16                  DbgTpaFlags;
    UINT16                  DbgTpaLen;
    UINT16                  DbgTpaAbuf0Len;
    UINT16                  DbgTpaEndLen;
    UINT16                  DbgTpaSegLen;
    UINT16                  DbgTpaIpTot;
    UINT8                   DbgTpaSegs;
    UINT8                   DbgTpaAggBufs;
    volatile LONG           RxQIndicated[BNXT_MAX_RX_QUEUES];
    volatile LONG           AsyncEvents;
    INT32                   LastHwrmErr;
    UINT16                  LastHwrmReq;
    UINT32                  LastRxFilterMask;
};

struct BNXT_DEVICE_CONTEXT {
    BNXT_ADAPTER* Adapter;
};
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(BNXT_DEVICE_CONTEXT, BnxtGetDeviceContext);
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(BNXT_ADAPTER, BnxtGetAdapterContext);

/* BAR0 HWRM MMIO helpers */
static __forceinline VOID
BnxtHwrmWrite32(_In_ BNXT_ADAPTER* adapter, _In_ ULONG offset, _In_ UINT32 val)
{
    WRITE_REGISTER_ULONG(reinterpret_cast<volatile ULONG*>(static_cast<UINT8*>(adapter->HwrmBase) + offset), val);
}

static __forceinline UINT32
BnxtHwrmRead32(_In_ BNXT_ADAPTER* adapter, _In_ ULONG offset)
{
    return READ_REGISTER_ULONG(reinterpret_cast<volatile ULONG*>(static_cast<UINT8*>(adapter->HwrmBase) + offset));
}

/* BAR2 P4 (BCM57414) Doorbell helpers */
static __forceinline VOID
BnxtDbWriteTx(_In_ BNXT_ADAPTER* adapter, _In_ const BNXT_RING* ring, _In_ UINT32 prodIdx)
{
    if (adapter->DbBase == nullptr) return;
    KeMemoryBarrier();
    UINT32 val = TX_DOORBELL_KEY_TX | (prodIdx & TX_DOORBELL_IDX_MASK);
    WRITE_REGISTER_ULONG(reinterpret_cast<volatile ULONG*>(static_cast<UINT8*>(adapter->DbBase) + ring->DoorbellOff), val);
}

static __forceinline VOID
BnxtDbWriteRx(_In_ BNXT_ADAPTER* adapter, _In_ const BNXT_RING* ring, _In_ UINT32 prodIdx)
{
    if (adapter->DbBase == nullptr) return;
    KeMemoryBarrier();
    UINT32 val = RX_DOORBELL_KEY_RX | (prodIdx & RX_DOORBELL_IDX_MASK);
    WRITE_REGISTER_ULONG(reinterpret_cast<volatile ULONG*>(static_cast<UINT8*>(adapter->DbBase) + ring->DoorbellOff), val);
}

static __forceinline VOID
BnxtDbWriteCp(_In_ BNXT_ADAPTER* adapter, _In_ const BNXT_CP_RING* cpr, _In_ BOOLEAN enableIrq)
{
    if (adapter->DbBase == nullptr) return;
    KeMemoryBarrier();
    UINT32 val = CMPL_DOORBELL_KEY_CMPL;
    if (cpr->Cons != BNXT_NA_U32) {
        val |= (cpr->Cons & CMPL_DOORBELL_IDX_MASK) | CMPL_DOORBELL_IDX_VALID;
    }
    if (!enableIrq) {
        val |= CMPL_DOORBELL_MASK;
    }
    WRITE_REGISTER_ULONG(reinterpret_cast<volatile ULONG*>(static_cast<UINT8*>(adapter->DbBase) + cpr->Ring.DoorbellOff), val);
    KeMemoryBarrier();
}

static __forceinline VOID
BnxtDbMaskCpNoIdx(_In_ BNXT_ADAPTER* adapter, _In_ ULONG doorbellOff)
{
    if (adapter->DbBase == nullptr) return;
    UINT32 val = CMPL_DOORBELL_KEY_CMPL | CMPL_DOORBELL_MASK;
    WRITE_REGISTER_ULONG(reinterpret_cast<volatile ULONG*>(static_cast<UINT8*>(adapter->DbBase) + doorbellOff), val);
}

/* Completion ring phase/index helpers */
static __forceinline BOOLEAN
BnxtCmplValid(_In_ const struct cmpl_base* cmp, _In_ BOOLEAN vBit)
{
    UINT32 info3 = ReadULongNoFence(reinterpret_cast<const volatile ULONG*>(&cmp->info3_v));
    BOOLEAN hwV = (info3 & CMPL_BASE_V) != 0;
    return hwV == vBit;
}

static __forceinline VOID
BnxtNextCpCons(_In_ UINT32 ringSize, _Inout_ UINT32* cons, _Inout_ BOOLEAN* vBit)
{
    UINT32 next = *cons + 1;
    if (next >= ringSize) {
        next = 0;
        *vBit = !(*vBit);
    }
    *cons = next;
}

static __forceinline VOID
BnxtMarkCpInvalid(_In_ BNXT_CP_RING* cpr)
{
    struct cmpl_base* cmps = static_cast<struct cmpl_base*>(cpr->Ring.Dma.VirtAddr);
    UINT32 invalidVal = cpr->ValidBit ? 0U : CMPL_BASE_V;
    RtlZeroMemory(cmps, cpr->Ring.Dma.Size);
    for (UINT32 i = 0; i < cpr->Ring.RingSize; i++) {
        cmps[i].info3_v = invalidVal;
    }
    KeMemoryBarrier();
}

/* DMA & RX pool helper declarations (device.cpp) */
NTSTATUS BnxtAllocDmaBuf(_In_ BNXT_ADAPTER* adapter, _In_ SIZE_T size, _Out_ BNXT_DMA_BUF* buf);
VOID BnxtFreeDmaBuf(_Inout_ BNXT_DMA_BUF* buf);
NTSTATUS BnxtAllocRxPool(_In_ BNXT_ADAPTER* adapter);
VOID BnxtFreeRxPool(_In_ BNXT_ADAPTER* adapter);

/* Driver/Device/Power/Adapter/Interrupt/Link/Queue entrypoints */
EVT_WDF_DRIVER_DEVICE_ADD               EvtDriverDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE         EvtDevicePrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE         EvtDeviceReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY                 EvtDeviceD0Entry;
EVT_WDF_DEVICE_D0_EXIT_PRE_INTERRUPTS_DISABLED EvtDeviceD0ExitPreInterruptsDisabled;
EVT_WDF_DEVICE_D0_EXIT                  EvtDeviceD0Exit;
VOID BnxtShutdownHwInD0(_In_ BNXT_ADAPTER* adapter);
EVT_NET_ADAPTER_CREATE_TXQUEUE          EvtAdapterCreateTxQueue;
EVT_NET_ADAPTER_CREATE_RXQUEUE          EvtAdapterCreateRxQueue;
EVT_NET_ADAPTER_SET_RECEIVE_FILTER      EvtAdapterSetReceiveFilter;

NTSTATUS BnxtAdapterStart(_In_ BNXT_ADAPTER* adapter);
NTSTATUS BnxtInterruptCreate(_In_ WDFDEVICE wdfDevice, _In_ BNXT_ADAPTER* adapter, _In_ ULONG vectorIndex,
    _In_ PCM_PARTIAL_RESOURCE_DESCRIPTOR rawDesc, _In_ PCM_PARTIAL_RESOURCE_DESCRIPTOR transDesc,
    _Out_ BNXT_INTERRUPT** outIntr);
NTSTATUS BnxtLinkInitialize(_In_ BNXT_ADAPTER* adapter);
VOID BnxtLinkStart(_In_ BNXT_ADAPTER* adapter);
VOID BnxtLinkStop(_In_ BNXT_ADAPTER* adapter, _In_ BOOLEAN flushWorkItem);
VOID BnxtLinkScheduleCheck(_In_ BNXT_ADAPTER* adapter);
VOID BnxtCheckLinkStatus(_In_ BNXT_ADAPTER* adapter);
VOID BnxtDrainDefCpRing(_In_ BNXT_ADAPTER* adapter);
