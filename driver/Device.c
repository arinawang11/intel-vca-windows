/*
 * Hardware bring-up: resource parsing, BAR mapping, config-space identity.
 * License: GPL-2.0-only
 */
#include "Device.h"
#include <wdmguid.h>

#ifndef PCI_WHICHSPACE_CONFIG
#define PCI_WHICHSPACE_CONFIG 0x00000000
#endif

#define VCA_DMA_MAX_TRANSFER 0x100000

/*
 * Device page reference counting.
 *
 * The device holds one reference for the published page; every DP_MAP adds
 * one.  The page is deleted when the last reference goes.  This is the whole
 * fix for the 0x13A class of bugcheck: before it, ReleaseHardware deleted the
 * buffer no matter who still had a mapping over it, and the next user-mode
 * write went into freed non-paged pool.  LFH only noticed later, on its own
 * maintenance thread, which is why the crash dumps showed no driver frame.
 */
VOID
VcawfDpAcquire(
    _Inout_ PVCAWF_DEVICE_CONTEXT Ctx
    )
{
    InterlockedIncrement(&Ctx->DpRefCount);
}

VOID
VcawfDpRelease(
    _Inout_ PVCAWF_DEVICE_CONTEXT Ctx
    )
{
    LONG remaining;
    WDFCOMMONBUFFER doomed = NULL;

    remaining = InterlockedDecrement(&Ctx->DpRefCount);
    if (remaining > 0) {
        return;
    }

    /*
     * Last reference.  Take DpLock so a mapping being installed right now
     * cannot race the delete; after this point a DP_MAP fails with
     * STATUS_DEVICE_NOT_READY because DpBuffer is NULL.
     */
    WdfWaitLockAcquire(Ctx->DpLock, NULL);
    if (Ctx->DpRefCount == 0 && Ctx->DpBuffer != NULL) {
        doomed = Ctx->DpBuffer;
        Ctx->DpBuffer = NULL;
        Ctx->DpKernelVa = NULL;
        Ctx->DpLength = 0;
        Ctx->DpLogicalAddress.QuadPart = 0;
    }
    WdfWaitLockRelease(Ctx->DpLock);

    if (doomed != NULL) {
        WdfObjectDelete(doomed);
    }
}

/*
 * Device page bootstrap (plx_main.c:114-154, plx_boot.c:70-86,
 * plx_hw.c:1807-1812).  Split out of VcawfEvtDevicePrepareHardware so the
 * failure path can be read on its own; it is not fatal, because a node that
 * never boots is still diagnosable through the register IOCTLs.
 */
static VOID
VcawfDpInit(
    _In_ PVCAWF_DEVICE_CONTEXT Ctx
    )
{
    WDF_OBJECT_ATTRIBUTES attributes;
    PVCA_BOOTPARAM bootparam;
    NTSTATUS status;
    ULONG lo;
    ULONG hi;

    Ctx->DpStatus = STATUS_SUCCESS;
    Ctx->DpStage = 0;

    /* The published address goes through SPADs, so the window must exist. */
    if (!Ctx->PortWindowValid) {
        Ctx->DpStatus = STATUS_DEVICE_FEATURE_NOT_SUPPORTED;
        Ctx->DpStage = 3;               /* no port register window */
        return;
    }

    /*
     * A common buffer is automatically a child of its DMA enabler, so WDF
     * rejects any explicit ParentObject - including the enabler itself -
     * with STATUS_WDF_PARENT_ASSIGNMENT_NOT_ALLOWED (0xC020020F).
     * Leave the attribute NULL and let the framework own it.
     */
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    status = WdfCommonBufferCreate(Ctx->DmaEnabler, VCA_DP_SIZE, &attributes,
                                   &Ctx->DpBuffer);
    if (!NT_SUCCESS(status)) {
        Ctx->DpBuffer = NULL;
        Ctx->DpStatus = status;
        Ctx->DpStage = 1;               /* common buffer allocation */
        return;
    }

    Ctx->DpKernelVa = WdfCommonBufferGetAlignedVirtualAddress(Ctx->DpBuffer);
    Ctx->DpLogicalAddress = WdfCommonBufferGetAlignedLogicalAddress(Ctx->DpBuffer);
    Ctx->DpLength = (ULONG)WdfCommonBufferGetLength(Ctx->DpBuffer);

    /* plx_bootparam_init (plx_boot.c:70-86). */
    bootparam = (PVCA_BOOTPARAM)Ctx->DpKernelVa;
    RtlZeroMemory(bootparam, Ctx->DpLength);
    bootparam->Magic = VCA_DP_MAGIC;
    bootparam->VersionHost = VCA_DP_PROTOCOL_VERSION;
    bootparam->TestFlagsEvents = 0;
    bootparam->H2cConfigDb = (CHAR)-1;
    bootparam->H2cCsaMemDb = (CHAR)-1;
    bootparam->BlockioFtbDb = 0;
    bootparam->C2hScifDb = (UCHAR)-1;
    bootparam->H2cScifDb = (UCHAR)-1;
    /*
     * Linux uses the driver's global ida index here, not the node number
     * (plx_main.c:597, plx_boot.c:81).  The node only needs the value to be
     * stable and non-zero, so the node index plus one matches that.
     */
    Ctx->DpNodeId = (Ctx->NodeIndex == 0xFFFFFFFFu) ? 1 : Ctx->NodeIndex + 1;
    bootparam->NodeId = (UCHAR)Ctx->DpNodeId;

    /* plx_dp_notify -> plx_set_dp_addr (plx_hw.c:1807-1812). */
    lo = (ULONG)(Ctx->DpLogicalAddress.QuadPart & 0xFFFFFFFFULL);
    hi = (ULONG)(Ctx->DpLogicalAddress.QuadPart >> 32);

    WRITE_REGISTER_ULONG((PULONG)VcawfPortReg(Ctx, VCA_PLX_SPAD0), lo);
    WRITE_REGISTER_ULONG((PULONG)VcawfPortReg(Ctx, VCA_PLX_SPAD0 + sizeof(ULONG)),
                         hi);

    VcawfDpAcquire(Ctx);    /* the device's own reference */
}

/*
 * wdmguid.h only declares this GUID (DEFINE_GUID without INITGUID), and the
 * kernel libs do not export it.  Instantiate it here; value copied from
 * wdmguid.h:91.
 */
const GUID GUID_BUS_INTERFACE_STANDARD = {
    0x496B8280L, 0x6F25, 0x11D0,
    { 0xBE, 0xAF, 0x08, 0x00, 0x2B, 0xE2, 0x09, 0x2F }
};

static ULONG
VcawfReadConfigDword(
    _In_ PVCAWF_DEVICE_CONTEXT Ctx,
    _In_ ULONG Offset
    )
{
    ULONG value = 0;

    if (!Ctx->BusInterfaceValid) {
        return 0;
    }

    Ctx->BusInterface.GetBusData(Ctx->BusInterface.Context,
                                 PCI_WHICHSPACE_CONFIG,
                                 &value, Offset, sizeof(value));
    return value;
}

NTSTATUS
VcawfEvtDevicePrepareHardware(
    _In_ WDFDEVICE     Device,
    _In_ WDFCMRESLIST  ResourcesRaw,
    _In_ WDFCMRESLIST  ResourcesTranslated
    )
{
    NTSTATUS status;
    PVCAWF_DEVICE_CONTEXT ctx = VcawfGetDeviceContext(Device);
    ULONG count = WdfCmResourceListGetCount(ResourcesTranslated);
    ULONG i;
    BOOLEAN haveBar0 = FALSE;
    BOOLEAN haveInterrupt = FALSE;
    ULONG cfg0;
    ULONG cfg2c;
    ULONG portIdReg;
    ULONG cfg04;

    UNREFERENCED_PARAMETER(ResourcesRaw);

    status = WdfFdoQueryForInterface(Device,
                                     &GUID_BUS_INTERFACE_STANDARD,
                                     (PINTERFACE)&ctx->BusInterface,
                                     sizeof(BUS_INTERFACE_STANDARD),
                                     1,
                                     NULL);
    ctx->BusInterfaceValid = NT_SUCCESS(status);

    /*
     * Translated resources arrive in BAR order.  BAR0 is the PLX register
     * block; the next memory BAR (BAR2 on this card) is the aperture.  BAR1
     * is I/O space and therefore shows up as CmResourceTypePort, not memory.
     */
    for (i = 0; i < count; i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR desc =
            WdfCmResourceListGetDescriptor(ResourcesTranslated, i);

        if (desc == NULL) {
            break;
        }

        if (desc->Type == CmResourceTypeMemory) {
            if (!haveBar0) {
                ctx->Bar0Physical = desc->u.Memory.Start;
                ctx->Bar0Length = desc->u.Memory.Length;
                haveBar0 = TRUE;
            } else if (ctx->Bar2 == NULL && ctx->Bar2Length == 0) {
                ctx->Bar2Physical = desc->u.Memory.Start;
                ctx->Bar2Length = desc->u.Memory.Length;
            }
        } else if (desc->Type == CmResourceTypeInterrupt) {
            haveInterrupt = TRUE;
        }
    }

    if (ctx->Bar0Length == 0) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    WdfWaitLockAcquire(ctx->StateLock, NULL);
    ctx->Removing = FALSE;
    ctx->Bar0 = MmMapIoSpaceEx(ctx->Bar0Physical, ctx->Bar0Length,
                               PAGE_READWRITE | PAGE_NOCACHE);
    WdfWaitLockRelease(ctx->StateLock);

    if (ctx->Bar0 == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    if (ctx->Bar2Length != 0) {
        ctx->Bar2 = MmMapIoSpaceEx(ctx->Bar2Physical, ctx->Bar2Length,
                                   PAGE_READWRITE | PAGE_NOCACHE);
        /* The aperture is optional for P1/P2; keep going without it. */
        if (ctx->Bar2 == NULL) {
            ctx->Bar2Length = 0;
        }
    }

    /*
     * Identity: vendor/device from config 0x00.  The card generation lives
     * in the subsystem *device* ID, which is the high half of the dword at
     * 0x2C (0x2C = subsystem vendor, 0x2E = subsystem device).  Reading 0x2C
     * and keeping the low half yields the vendor (8086/10B5) on every
     * function, so the card type would never be recognised.
     */
    cfg0 = VcawfReadConfigDword(ctx, 0x00);
    cfg2c = VcawfReadConfigDword(ctx, 0x2C);
    ctx->VendorId = cfg0 & 0xFFFF;
    ctx->DeviceId = (cfg0 >> 16) & 0xFFFF;
    ctx->SubsystemId = (cfg2c >> 16) & 0xFFFF;

    portIdReg = VcawfReadConfigDword(ctx, VCA_PLX_PORT_ID_REG);
    ctx->LinkSide = (portIdReg >> 31) & 0x1;
    ctx->PortId = portIdReg & 0x1;
    ctx->RegBase = VCA_PLX_REG_BASE(ctx->LinkSide, ctx->PortId);
    /*
     * Only functions whose BAR0 decodes the port window have these
     * registers.  The 8086:2952 DMA function reports a zero port-id dword
     * and maps an 8 KB BAR0, so reg_base (0x3E000) lies far outside it;
     * reading there faults on an unmapped system PTE.  Decide once here
     * rather than trusting every call path to bounds-check the sum.
     */
    ctx->PortWindowValid =
        (ctx->RegBase + VCA_PLX_PORT_WIN_LEN) <= ctx->Bar0Length;

    /* plx_hw.c:426-430: only the link side uses the +0x10 interrupt window. */
    ctx->IntrRegBase = (ctx->LinkSide != 0) ? VCA_PLX_INTR_REG_BASE : 0;
    ctx->PeerIntrRegBase = (ctx->LinkSide != 0) ? 0 : VCA_PLX_INTR_REG_BASE;

    /* plx_main.c:509-520: subsystem ID is the only reliable generation tag. */
    ctx->CardType = VcaCardTypeFromSubsystemId(ctx->SubsystemId);

    ctx->Role = VcaRoleFromDeviceId(ctx->DeviceId, &ctx->NodeIndex);

    /*
     * Linux calls pci_set_master() for every function it probes
     * (plx_main.c:636) before touching DMA.  WDF normally enables bus
     * mastering through the DMA enabler, but that happens after this point
     * and does nothing when the enabler cannot be created, so record the
     * command register's bus-master bit to tell the two cases apart.
     * Bit 2 of config 0x04 is PCI_COMMAND_MASTER.
     */
    cfg04 = VcawfReadConfigDword(ctx, 0x04);
    ctx->CommandRegister = cfg04;

    /* Interrupts are optional: P1/P2 work without them. */
    if (haveInterrupt) {
        WDF_INTERRUPT_CONFIG interruptConfig;

        WDF_INTERRUPT_CONFIG_INIT(&interruptConfig,
                                  VcawfEvtInterruptIsr,
                                  VcawfEvtInterruptDpc);
        /* The PLX raises one shared INTx per port (plx_intr.c:498-502). */
        interruptConfig.ShareVector = TRUE;

        status = WdfInterruptCreate(Device, &interruptConfig,
                                    WDF_NO_OBJECT_ATTRIBUTES, &ctx->Interrupt);
        if (!NT_SUCCESS(status)) {
            ctx->Interrupt = NULL;
        }
    }

    /*
     * DMA is a separate PCI function (8086:2952 / 10B5:87D0/87E0) with its
     * own 8K BAR0 and its own interrupt.  The enabler must live on that
     * function, because that is the bus master the PLX engine uses.
     * A failure here is not fatal for register-only bring-up.
     *
     * Node endpoints need an enabler too: the device page is allocated
     * against their pdev in Linux (plx_main.c:116), so the buffer handed to
     * the node is only addressable if this function can be a bus master.
     */
    if (ctx->Role == VcaRoleDma || ctx->Role == VcaRoleNodeEndpoint) {
        WDF_DMA_ENABLER_CONFIG dmaConfig;

        WDF_DMA_ENABLER_CONFIG_INIT(&dmaConfig,
                                    WdfDmaProfileScatterGather64,
                                    VCA_DMA_MAX_TRANSFER);
        status = WdfDmaEnablerCreate(Device, &dmaConfig,
                                     WDF_NO_OBJECT_ATTRIBUTES, &ctx->DmaEnabler);
        if (!NT_SUCCESS(status)) {
            ctx->DmaEnabler = NULL;
            ctx->DpStatus = status;
            ctx->DpStage = 2;           /* enabler creation */
        }
    }

    /*
     * Host side publishes the device page (plx_main.c:969-976).  This has to
     * happen here rather than in an IOCTL: the buffer must survive every
     * user-mode handle, because the node keeps reading it long after the
     * tool that started the boot has exited.
     */
    if (ctx->Role == VcaRoleNodeEndpoint && ctx->LinkSide == 0 &&
        ctx->DmaEnabler != NULL) {
        VcawfDpInit(ctx);
    }

    return STATUS_SUCCESS;
}

NTSTATUS
VcawfEvtDeviceReleaseHardware(
    _In_ WDFDEVICE    Device,
    _In_ WDFCMRESLIST ResourcesTranslated
    )
{
    PVCAWF_DEVICE_CONTEXT ctx = VcawfGetDeviceContext(Device);
    PLIST_ENTRY entry;
    PVOID bar0;
    ULONG bar0Length;
    PVOID bar2;
    ULONG bar2Length;
    BOOLEAN publishCleared;
    BOOLEAN holdsDpReference;

    UNREFERENCED_PARAMETER(ResourcesTranslated);

    if (ctx->Interrupt != NULL) {
        WdfObjectDelete(ctx->Interrupt);
        ctx->Interrupt = NULL;
    }

    /*
     * Everything below happens under StateLock: the SPAD clear must run while
     * the port window is still mapped and no handler can slip in between, and
     * the pointer capture must not race a concurrent register read.  MMIO
     * writes are legal at PASSIVE_LEVEL, so holding a wait lock is fine.
     */
    WdfWaitLockAcquire(ctx->StateLock, NULL);

    /*
     * Withdraw the published device page before the buffer can go away: the
     * node reads SPAD[0]/[1] long after this driver asked to stop.  Clearing
     * them while the port window is still mapped is the only chance to do it.
     */
    publishCleared = !ctx->Removing && ctx->PortWindowValid &&
                    ctx->Bar0 != NULL;
    if (publishCleared) {
        WRITE_REGISTER_ULONG((PULONG)VcawfPortReg(ctx, VCA_PLX_SPAD0), 0);
        WRITE_REGISTER_ULONG((PULONG)VcawfPortReg(ctx,
                                VCA_PLX_SPAD0 + sizeof(ULONG)), 0);
    }

    /*
     * Flip Removing before dropping the pointers: from here on every register
     * path returns STATUS_DEVICE_NOT_READY instead of touching a BAR that is
     * about to be unmapped.
     */
    ctx->Removing = TRUE;
    ctx->PortWindowValid = FALSE;
    bar0 = ctx->Bar0;
    bar0Length = ctx->Bar0Length;
    bar2 = ctx->Bar2;
    bar2Length = ctx->Bar2Length;
    ctx->Bar0 = NULL;
    ctx->Bar0Length = 0;
    ctx->Bar2 = NULL;
    ctx->Bar2Length = 0;
    WdfWaitLockRelease(ctx->StateLock);

    if (bar2 != NULL) {
        MmUnmapIoSpace(bar2, bar2Length);
    }
    if (bar0 != NULL) {
        MmUnmapIoSpace(bar0, bar0Length);
    }

    /*
     * Drop the device's reference on the page.  If a handle still has a
     * mapping, its reference keeps the buffer alive and the UNIX semantics
     * the user mode engine depends on (node keeps reading) are preserved.
     *
     * VcawfDpInit is the only place that takes this reference, and it only
     * gets that far when the buffer exists - so a NULL buffer means no
     * reference was ever taken and releasing would underflow the count.
     */
    WdfWaitLockAcquire(ctx->DpLock, NULL);
    ctx->DpGone = TRUE;
    holdsDpReference = (ctx->DpBuffer != NULL);
    WdfWaitLockRelease(ctx->DpLock);

    if (holdsDpReference) {
        VcawfDpRelease(ctx);
    }

    /* Any DMA buffer that outlived its handle is released here. */
    WdfWaitLockAcquire(ctx->DmaLock, NULL);
    while ((entry = RemoveHeadList(&ctx->DmaList)) != &ctx->DmaList) {
        PVCAWF_DMA_ENTRY dma = CONTAINING_RECORD(entry, VCAWF_DMA_ENTRY, List);

        if (dma->UserVa != NULL && dma->UserMdl != NULL) {
            MmUnmapLockedPages(dma->UserVa, dma->UserMdl);
        }
        if (dma->UserMdl != NULL) {
            IoFreeMdl(dma->UserMdl);
        }
        if (dma->CommonBuffer != NULL) {
            WdfObjectDelete(dma->CommonBuffer);
        }
        ExFreePoolWithTag(dma, VCAWF_POOL_TAG);
    }
    WdfWaitLockRelease(ctx->DmaLock);

    if (ctx->DmaEnabler != NULL) {
        WdfObjectDelete(ctx->DmaEnabler);
        ctx->DmaEnabler = NULL;
    }

    if (ctx->BusInterfaceValid) {
        ctx->BusInterface.InterfaceDereference(ctx->BusInterface.Context);
        ctx->BusInterfaceValid = FALSE;
    }

    return STATUS_SUCCESS;
}

VOID
VcawfEvtDeviceContextCleanup(
    _In_ WDFOBJECT DeviceObject
    )
{
    PVCAWF_DEVICE_CONTEXT ctx = VcawfGetDeviceContext((WDFDEVICE)DeviceObject);

    /*
     * ReleaseHardware already released everything; a non-empty list here
     * means a handle leaked a mapping, and the framework is about to free the
     * context out from under it.  ASSERT compiles out of a free build, which
     * is exactly when this matters: it shipped with three silent asserts, so
     * the leak went unreported in the only build anybody ran.  Leave a trace
     * that survives, and do not pretend to fix anything here - the context is
     * about to disappear, so freeing a mapping now would only turn a leak into
     * a use-after-free.
     */
    if (!IsListEmpty(&ctx->DmaList)) {
        DbgPrint("vcawf: device cleanup with %s DMA list at %p\n",
                 "non-empty", ctx->DmaList.Flink);
    }
    if (!IsListEmpty(&ctx->DpMappings)) {
        DbgPrint("vcawf: device cleanup with %s DP mapping list at %p\n",
                 "non-empty", ctx->DpMappings.Flink);
    }
    if (ctx->Bar0 != NULL) {
        DbgPrint("vcawf: device cleanup with BAR0 still mapped at %p\n",
                 ctx->Bar0);
    }
}
