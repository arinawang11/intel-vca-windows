/*
 * vcawf device and file contexts.
 * License: GPL-2.0-only
 */
#pragma once

#include <ntddk.h>
#include <wdf.h>
#include "Public.h"
#include "VcaHw.h"

#define VCAWF_POOL_TAG  'fcaw'

/*
 * Upper bound on BAR mappings per handle.  Each MAP_BAR on the aperture pins
 * 1 GiB of user PTEs; without a cap a single process could exhaust the system
 * PTE pool by opening the device in a loop.
 */
#define VCAWF_MAX_BAR_MAPPINGS 8u

typedef struct _VCAWF_DEVICE_CONTEXT VCAWF_DEVICE_CONTEXT, *PVCAWF_DEVICE_CONTEXT;
typedef struct _VCAWF_FILE_CONTEXT VCAWF_FILE_CONTEXT, *PVCAWF_FILE_CONTEXT;

typedef struct _VCAWF_BAR_MAPPING {
    LIST_ENTRY List;
    PMDL Mdl;
    PVOID UserVa;
    ULONG Length;
    ULONG BarIndex;
} VCAWF_BAR_MAPPING, *PVCAWF_BAR_MAPPING;

/*
 * The device page belongs to the device context: it must outlive every file
 * object because the node keeps reading it.  A DP_MAP therefore does not own
 * the page, it only holds a reference to it.
 *
 * Getting that ownership wrong is what produced the 0x13A.  The page used to
 * be deleted in ReleaseHardware while user handles could still hold a mapping
 * built over it, so every later write landed in freed non-paged pool.  The
 * heap only noticed during LFH background compaction, which is why those
 * bugchecks showed a maintenance thread and no driver frame.
 */
typedef struct _VCAWF_DP_MAPPING {
    LIST_ENTRY List;
    PVCAWF_FILE_CONTEXT Owner;
    PMDL Mdl;
    PVOID UserVa;
    ULONG Length;
} VCAWF_DP_MAPPING, *PVCAWF_DP_MAPPING;

typedef struct _VCAWF_DMA_ENTRY {
    LIST_ENTRY List;
    ULONG Id;
    WDFCOMMONBUFFER CommonBuffer;
    PVOID KernelVa;
    PHYSICAL_ADDRESS LogicalAddress;
    ULONG Length;
    PMDL UserMdl;
    PVOID UserVa;
    PVCAWF_FILE_CONTEXT Owner;
} VCAWF_DMA_ENTRY, *PVCAWF_DMA_ENTRY;

struct _VCAWF_FILE_CONTEXT {
    /*
     * Set once when the file object is created and never cleared: the device
     * outlives every handle by construction (WDF parents a file object to its
     * device), so a plain copy is enough and avoids a lookup per IOCTL.
     */
    PVCAWF_DEVICE_CONTEXT Device;
    LIST_ENTRY BarMappings;
    WDFWAITLOCK Lock;
};

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(VCAWF_FILE_CONTEXT, VcawfGetFileContext)

struct _VCAWF_DEVICE_CONTEXT {
    WDFDEVICE Device;
    WDFINTERRUPT Interrupt;         /* NULL when the function has none */
    WDFDMAENABLER DmaEnabler;       /* NULL when not supported */

    BUS_INTERFACE_STANDARD BusInterface;
    BOOLEAN BusInterfaceValid;

    ULONG VendorId;
    ULONG DeviceId;
    ULONG SubsystemId;
    ULONG LinkSide;
    ULONG PortId;
    ULONG RegBase;
    ULONG IntrRegBase;          /* 0x10 on the link side, 0 on the host side */
    ULONG PeerIntrRegBase;      /* the other window, used to send doorbells */
    BOOLEAN PortWindowValid;    /* RegBase window fits inside BAR0 */
    ULONG NodeIndex;
    ULONG CardType;             /* VCA_CARD_VV / MV / UNKNOWN, from subsystem ID */
    VCA_DEVICE_ROLE Role;

    /*
     * StateLock guards the BAR pointers and lengths together with Removing.
     * ReleaseHardware sets Removing under this lock before it unmaps anything,
     * so no register path can dereference a VA that was just unmapped.
     */
    WDFWAITLOCK StateLock;
    BOOLEAN Removing;

    PVOID Bar0;
    ULONG Bar0Length;
    PHYSICAL_ADDRESS Bar0Physical;

    PVOID Bar2;
    ULONG Bar2Length;
    PHYSICAL_ADDRESS Bar2Physical;

    KEVENT IrqEvent;
    LONG IrqCount;

    /*
     * Device page handed to the node at boot (plx_main.c:114-154).  The buffer
     * is reference counted: the device holds one reference for the published
     * page, and every DP_MAP holds another for as long as a caller can touch
     * the mapping.  It is deleted when the last reference goes, never earlier.
     */
    WDFWAITLOCK DpLock;
    LIST_ENTRY DpMappings;
    LONG DpRefCount;
    BOOLEAN DpGone;             /* ReleaseHardware ran; stop publishing */

    WDFCOMMONBUFFER DpBuffer;
    PVOID DpKernelVa;
    PHYSICAL_ADDRESS DpLogicalAddress;
    ULONG DpLength;
    ULONG DpNodeId;
    /*
     * Why the device page is missing, when it is.  WDF swallowed the failing
     * NTSTATUS otherwise, and "DP not published" on its own cannot tell a
     * missing bus-master bit from an exhausted common-buffer pool.
     */
    NTSTATUS DpStatus;
    ULONG DpStage;
    ULONG CommandRegister;      /* config 0x04 as read at PrepareHardware */

    WDFWAITLOCK DmaLock;
    LIST_ENTRY DmaList;
    ULONG NextDmaId;

    WDFWAITLOCK GpioLock;           /* serialises pulses on the shared GPIO reg */
    LONGLONG LastResetTick[3];      /* KeQueryInterruptTime, 100ns units */
    BOOLEAN GpioInitialised;        /* CARD_RESET was high after the last init */
};

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(VCAWF_DEVICE_CONTEXT, VcawfGetDeviceContext)

/* Driver.c */
DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD VcawfEvtDeviceAdd;
EVT_WDF_DEVICE_FILE_CREATE VcawfEvtFileCreate;
EVT_WDF_FILE_CLEANUP VcawfEvtFileCleanup;

/* Device.c */
EVT_WDF_DEVICE_PREPARE_HARDWARE VcawfEvtDevicePrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE VcawfEvtDeviceReleaseHardware;
EVT_WDF_OBJECT_CONTEXT_CLEANUP VcawfEvtDeviceContextCleanup;
NTSTATUS VcawfProgramRidLut(_In_ PVCAWF_DEVICE_CONTEXT Ctx);

/* DP reference counting (Device.c) */
VOID VcawfDpAcquire(_Inout_ PVCAWF_DEVICE_CONTEXT Ctx);
VOID VcawfDpRelease(_Inout_ PVCAWF_DEVICE_CONTEXT Ctx);

/* Interrupt.c */
EVT_WDF_INTERRUPT_ISR VcawfEvtInterruptIsr;
EVT_WDF_INTERRUPT_DPC VcawfEvtInterruptDpc;

/* Ioctl.c */
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL VcawfEvtIoDeviceControl;

/* Alut.c */
NTSTATUS VcawfAlutProgram(_In_ PVCAWF_DEVICE_CONTEXT Ctx, _In_ BOOLEAN Peer,
                          _In_ ULONG SegmentIndex, _In_ ULONGLONG TargetAddress);
NTSTATUS VcawfAlutRetire(_In_ PVCAWF_DEVICE_CONTEXT Ctx, _In_ BOOLEAN Peer,
                         _In_ ULONG SegmentIndex);
NTSTATUS VcawfAlutEnable(_In_ PVCAWF_DEVICE_CONTEXT Ctx, _In_ BOOLEAN Peer,
                         _In_ BOOLEAN Enable);
NTSTATUS VcawfAlutRead(_In_ PVCAWF_DEVICE_CONTEXT Ctx, _In_ BOOLEAN Peer,
                       _In_ ULONG SegmentIndex, _Out_ PVCA_ALUT_OUT Out);

/* Reset.c */
NTSTATUS VcawfPulseGpio(_In_ PVCAWF_DEVICE_CONTEXT Ctx, _In_ ULONG Bit, _In_ ULONG Milliseconds);
NTSTATUS VcawfResetNode(_In_ PVCAWF_DEVICE_CONTEXT Ctx, _In_ ULONG NodeIndex, _In_ ULONG CardType);
NTSTATUS VcawfPressPowerButton(_In_ PVCAWF_DEVICE_CONTEXT Ctx, _In_ ULONG NodeIndex,
                               _In_ ULONG HoldMilliseconds);
NTSTATUS VcawfInitMvGpios(_In_ PVCAWF_DEVICE_CONTEXT Ctx, _Out_ PVCA_INIT_GPIO_OUT Out);
NTSTATUS VcawfSetGpioLine(_In_ PVCAWF_DEVICE_CONTEXT Ctx, _In_ ULONG Line,
                          _In_ ULONG NodeIndex, _In_ BOOLEAN Assert,
                          _Out_ PVCA_GPIO_LINE_OUT Out);

/* Helpers shared between modules. */
static __inline PVOID
VcawfBar0Reg(_In_ PVCAWF_DEVICE_CONTEXT Ctx, _In_ ULONG Offset)
{
    return (PVOID)((PUCHAR)Ctx->Bar0 + Offset);
}

static __inline PVOID
VcawfPortReg(_In_ PVCAWF_DEVICE_CONTEXT Ctx, _In_ ULONG Offset)
{
    return (PVOID)((PUCHAR)Ctx->Bar0 + Ctx->RegBase + Offset);
}

/*
 * A register offset must fit inside the mapping before it is dereferenced.
 * The GPIO block, the A-LUT arrays and the SPAD window all live in BAR0; a
 * function with a short BAR0 must be refused rather than faulted.
 */
static __inline BOOLEAN
VcawfBar0Fits(_In_ PVCAWF_DEVICE_CONTEXT Ctx, _In_ ULONG Offset, _In_ ULONG Width)
{
    return (Ctx->Bar0 != NULL) &&
           (Offset <= Ctx->Bar0Length) &&
           (Width <= Ctx->Bar0Length - Offset);
}

/*
 * Port registers live at RegBase.  A function whose BAR0 is shorter than
 * that window holds a different register file there (or nothing at all), and
 * dereferencing VcawfPortReg on it accesses an unmapped system PTE: that is
 * exactly the PAGE_FAULT_IN_NONPAGED_AREA seen when vcawf_probe read SPADs
 * from the 8086:2952 DMA function.  Every PortReg user must ask this first.
 */
static __inline NTSTATUS
VcawfPortWindowStatus(_In_ PVCAWF_DEVICE_CONTEXT Ctx)
{
    if (Ctx->Removing || Ctx->Bar0 == NULL) {
        return STATUS_DEVICE_NOT_READY;
    }
    return Ctx->PortWindowValid ? STATUS_SUCCESS : STATUS_INVALID_DEVICE_REQUEST;
}

/*
 * Interrupt registers live at reg_base + IntrRegBase.  Linux sets that base
 * to 0x10 only for link_side devices (plx_hw.c:426-430); host-side functions
 * use offset 0.  Using the peer's base reads the wrong window.
 */
static __inline PVOID
VcawfIntrReg(_In_ PVCAWF_DEVICE_CONTEXT Ctx, _In_ ULONG Offset)
{
    return (PVOID)((PUCHAR)Ctx->Bar0 + Ctx->RegBase + Ctx->IntrRegBase + Offset);
}

static __inline PVOID
VcawfPeerIntrReg(_In_ PVCAWF_DEVICE_CONTEXT Ctx, _In_ ULONG Offset)
{
    return (PVOID)((PUCHAR)Ctx->Bar0 + Ctx->RegBase + Ctx->PeerIntrRegBase + Offset);
}

static __inline VOID
VcawfDelayMs(_In_ ULONG Milliseconds)
{
    LARGE_INTEGER interval;
    interval.QuadPart = -((LONGLONG)Milliseconds * 10000LL);
    KeDelayExecutionThread(KernelMode, FALSE, &interval);
}
