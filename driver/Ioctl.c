/*
 * IOCTL surface.  The kernel driver is a resource broker; everything that
 * understands VCA protocol runs in user mode.
 * License: GPL-2.0-only
 */
#include "Device.h"

#define VCA_DMA_MAX_SIZE (64u * 1024u * 1024u)

/*
 * Map a non-paged range into the calling process and hand back both the
 * user address and the MDL that keeps it alive.  The caller owns the MDL
 * and must eventually call MmUnmapLockedPages + IoFreeMdl.
 *
 * Two very different kinds of memory arrive here and they need different
 * MDL construction:
 *
 *   DMA (WdfCommonBufferCreate) - real non-paged pool, backed by RAM.
 *     MmBuildMdlForNonPagedPool() reads the correct PFNs from the address's
 *     own page frame database entry.
 *
 *   MMIO (MmMapIoSpaceEx) - NOT non-paged pool.  It is a mapping of device
 *     physical memory and has no PFN database entry describing its backing
 *     RAM, because there is none.  MmBuildMdlForNonPagedPool() therefore
 *     fills the MDL with garbage PFNs, and every page but the one that
 *     happens to alias real memory reads as zero (or faults).  That is why
 *     this driver's BAR reads used to work at offset 0 -- the vendor/device
 *     ID, which lands in the first page and does resolve -- and returned 0
 *     for anything deeper, such as the SPADs at +0xC6C.
 *
 *     For MMIO the PFNs have to be filled in explicitly from the physical
 *     address, which is what the MmMapIoSpaceEx caller already knows.
 */
static NTSTATUS
VcawfMapPages(
    _In_ PVOID Base,
    _In_ ULONG Length,
    _In_ MEMORY_CACHING_TYPE CacheType,
    _In_ BOOLEAN IsMmio,
    _In_ PHYSICAL_ADDRESS PhysBase,
    _Out_ PVOID *UserVa,
    _Out_ PMDL *UserMdl
    )
{
    PMDL mdl;
    PVOID userVa;

    *UserVa = NULL;
    *UserMdl = NULL;

    if (Base == NULL || Length == 0) {
        return STATUS_INVALID_PARAMETER;
    }

    mdl = IoAllocateMdl(Base, Length, FALSE, FALSE, NULL);
    if (mdl == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    if (IsMmio) {
        /*
         * IoAllocateMdl with SecondaryBuffer=FALSE sets MdlFlags to
         * MDL_PAGES_LOCKED without touching the PFN array.  Fill it from
         * the physical address the BAR was mapped from.  The mapping is
         * page-aligned by the HAL, so a single physical base is enough to
         * derive every page in the range.
         *
         * The MDL was sized from Base/Length, so the PFN array holds exactly
         * ADDRESS_AND_SIZE_TO_SPAN_PAGES(Base, Length) entries and a matching
         * loop cannot overflow it.  What can still go wrong is the arithmetic
         * that produces those PFNs: a base that is not page aligned shifts
         * every PFN by up to a page, and a Length that wraps 4 GiB makes the
         * span computation disagree with the allocation.  Reject both.
         */
        ULONG pages;
        ULONG i;
        PPFN_NUMBER pfn;

        if (((ULONG_PTR)Base & (PAGE_SIZE - 1)) != 0 ||
            (PhysBase.QuadPart & (PAGE_SIZE - 1)) != 0 ||
            Length > 0xFFFFFFFFu - PAGE_SIZE) {
            IoFreeMdl(mdl);
            return STATUS_INVALID_PARAMETER;
        }

        pages = (ULONG)ADDRESS_AND_SIZE_TO_SPAN_PAGES(Base, Length);
        pfn = MmGetMdlPfnArray(mdl);

        for (i = 0; i < pages; i++) {
            pfn[i] = (PFN_NUMBER)(PhysBase.QuadPart >> PAGE_SHIFT) + i;
        }
    } else {
        MmBuildMdlForNonPagedPool(mdl);
    }

    userVa = MmMapLockedPagesSpecifyCache(mdl, UserMode, CacheType, NULL, FALSE,
                                          NormalPagePriority | MdlMappingNoExecute);
    if (userVa == NULL) {
        IoFreeMdl(mdl);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    *UserVa = userVa;
    *UserMdl = mdl;
    return STATUS_SUCCESS;
}

static NTSTATUS
VcawfHandleMapBar(
    _In_ PVCAWF_DEVICE_CONTEXT Ctx,
    _In_ PVCAWF_FILE_CONTEXT FileCtx,
    _In_ WDFREQUEST Request
    )
{
    NTSTATUS status;
    PVCA_MAP_BAR_IN in;
    PVCA_MAP_BAR_OUT out;
    PVOID base;
    ULONG length;
    MEMORY_CACHING_TYPE cacheType;
    PHYSICAL_ADDRESS physBase;
    PVOID userVa;
    PMDL userMdl;
    PVCAWF_BAR_MAPPING mapping;
    ULONG existing = 0;

    status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in), (PVOID *)&in, NULL);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out), (PVOID *)&out, NULL);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    /*
     * Both BAR windows are captured under StateLock: ReleaseHardware unmaps
     * them and clears the pointers under the same lock, so a mapping either
     * sees a live window or gets STATUS_DEVICE_NOT_READY.  Building an MDL
     * over an already unmapped VA is exactly how the 0x50 path faulted.
     */
    WdfWaitLockAcquire(Ctx->StateLock, NULL);
    if (Ctx->Removing) {
        WdfWaitLockRelease(Ctx->StateLock);
        return STATUS_DEVICE_NOT_READY;
    }

    switch (in->BarIndex) {
    case 0:
        base = Ctx->Bar0;
        length = Ctx->Bar0Length;
        physBase = Ctx->Bar0Physical;
        cacheType = MmNonCached;
        break;
    case 2:
        base = Ctx->Bar2;
        length = Ctx->Bar2Length;
        physBase = Ctx->Bar2Physical;
        /*
         * Uncached, not write-combined.  BAR2 is not a framebuffer: it is
         * the aperture onto node DRAM, and the card writes the device page
         * and the blockio rings in it while the host polls them.  A WC
         * mapping lets the caller read a stale snapshot of an address it
         * already touched -- the page version never matching, the ring
         * head never moving -- while a fresh process reading once sees the
         * truth.  That asymmetry cost a lot of debugging time.
         */
        cacheType = MmNonCached;
        break;
    default:
        WdfWaitLockRelease(Ctx->StateLock);
        return STATUS_INVALID_PARAMETER;
    }
    WdfWaitLockRelease(Ctx->StateLock);

    status = VcawfMapPages(base, length, cacheType, TRUE, physBase,
                           &userVa, &userMdl);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    mapping = ExAllocatePool2(POOL_FLAG_NON_PAGED,
                              sizeof(VCAWF_BAR_MAPPING), VCAWF_POOL_TAG);
    if (mapping == NULL) {
        MmUnmapLockedPages(userVa, userMdl);
        IoFreeMdl(userMdl);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    mapping->Mdl = userMdl;
    mapping->UserVa = userVa;
    mapping->Length = length;
    mapping->BarIndex = in->BarIndex;

    /*
     * Cap the number of live mappings per handle, counted and inserted under
     * one lock acquisition.  The queue dispatches in parallel, so counting
     * before the map call and inserting afterwards would let two concurrent
     * MAP_BARs both pass the check.  Each MAP_BAR on the aperture pins 1 GiB
     * of the caller's PTEs, so the cap has to be exact: an unbounded loop
     * over CreateFile+MAP_BAR exhausts the system PTE pool from user mode.
     */
    WdfWaitLockAcquire(FileCtx->Lock, NULL);
    {
        PLIST_ENTRY e;

        for (e = FileCtx->BarMappings.Flink; e != &FileCtx->BarMappings;
             e = e->Flink) {
            existing++;
        }

        if (existing < VCAWF_MAX_BAR_MAPPINGS) {
            InsertTailList(&FileCtx->BarMappings, &mapping->List);
        }
    }
    WdfWaitLockRelease(FileCtx->Lock);

    if (existing >= VCAWF_MAX_BAR_MAPPINGS) {
        MmUnmapLockedPages(userVa, userMdl);
        IoFreeMdl(userMdl);
        ExFreePoolWithTag(mapping, VCAWF_POOL_TAG);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    out->UserVa = (ULONGLONG)(ULONG_PTR)userVa;
    out->Length = length;
    out->Reserved = 0;

    WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(*out));
    return STATUS_SUCCESS;
}

static NTSTATUS
VcawfHandleAllocDma(
    _In_ PVCAWF_DEVICE_CONTEXT Ctx,
    _In_ PVCAWF_FILE_CONTEXT FileCtx,
    _In_ WDFREQUEST Request
    )
{
    NTSTATUS status;
    PVCA_ALLOC_DMA_IN in;
    PVCA_ALLOC_DMA_OUT out;
    PVCAWF_DMA_ENTRY dma;
    WDF_OBJECT_ATTRIBUTES attributes;

    status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in), (PVOID *)&in, NULL);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out), (PVOID *)&out, NULL);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    if (Ctx->DmaEnabler == NULL) {
        return STATUS_NOT_SUPPORTED;
    }

    if (in->Size == 0 || in->Size > VCA_DMA_MAX_SIZE) {
        return STATUS_INVALID_PARAMETER;
    }

    dma = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*dma), VCAWF_POOL_TAG);
    if (dma == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(dma, sizeof(*dma));

    /*
     * WDF parents a common buffer to its enabler automatically and rejects
     * an explicit ParentObject (STATUS_WDF_PARENT_ASSIGNMENT_NOT_ALLOWED).
     */
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    status = WdfCommonBufferCreate(Ctx->DmaEnabler, in->Size, &attributes,
                                   &dma->CommonBuffer);
    if (!NT_SUCCESS(status)) {
        ExFreePoolWithTag(dma, VCAWF_POOL_TAG);
        return status;
    }

    dma->KernelVa = WdfCommonBufferGetAlignedVirtualAddress(dma->CommonBuffer);
    dma->LogicalAddress = WdfCommonBufferGetAlignedLogicalAddress(dma->CommonBuffer);
    dma->Length = (ULONG)WdfCommonBufferGetLength(dma->CommonBuffer);
    dma->Owner = FileCtx;

    status = VcawfMapPages(dma->KernelVa, dma->Length, MmCached, FALSE,
                           dma->LogicalAddress, &dma->UserVa, &dma->UserMdl);
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(dma->CommonBuffer);
        ExFreePoolWithTag(dma, VCAWF_POOL_TAG);
        return status;
    }

    WdfWaitLockAcquire(Ctx->DmaLock, NULL);
    dma->Id = Ctx->NextDmaId++;
    InsertTailList(&Ctx->DmaList, &dma->List);
    WdfWaitLockRelease(Ctx->DmaLock);

    out->Handle = dma->Id;
    out->Length = dma->Length;
    out->UserVa = (ULONGLONG)(ULONG_PTR)dma->UserVa;
    out->LogicalAddress = (ULONGLONG)dma->LogicalAddress.QuadPart;

    WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(*out));
    return STATUS_SUCCESS;
}

static NTSTATUS
VcawfHandleFreeDma(
    _In_ PVCAWF_DEVICE_CONTEXT Ctx,
    _In_ PVCAWF_FILE_CONTEXT FileCtx,
    _In_ WDFREQUEST Request
    )
{
    NTSTATUS status;
    PVCA_FREE_DMA_IN in;
    PVCAWF_DMA_ENTRY found = NULL;
    PLIST_ENTRY entry;

    status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in), (PVOID *)&in, NULL);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WdfWaitLockAcquire(Ctx->DmaLock, NULL);
    for (entry = Ctx->DmaList.Flink; entry != &Ctx->DmaList; entry = entry->Flink) {
        PVCAWF_DMA_ENTRY dma = CONTAINING_RECORD(entry, VCAWF_DMA_ENTRY, List);
        if (dma->Id == in->Handle && dma->Owner == FileCtx) {
            found = dma;
            RemoveEntryList(entry);
            break;
        }
    }
    WdfWaitLockRelease(Ctx->DmaLock);

    if (found == NULL) {
        return STATUS_NOT_FOUND;
    }

    if (found->UserVa != NULL && found->UserMdl != NULL) {
        MmUnmapLockedPages(found->UserVa, found->UserMdl);
    }
    if (found->UserMdl != NULL) {
        IoFreeMdl(found->UserMdl);
    }
    WdfObjectDelete(found->CommonBuffer);
    ExFreePoolWithTag(found, VCAWF_POOL_TAG);

    WdfRequestComplete(Request, STATUS_SUCCESS);
    return STATUS_SUCCESS;
}

static NTSTATUS
VcawfHandleWaitIrq(
    _In_ PVCAWF_DEVICE_CONTEXT Ctx,
    _In_ WDFREQUEST Request
    )
{
    NTSTATUS status;
    PVCA_WAIT_IRQ_IN in;
    PVCA_WAIT_IRQ_OUT out;
    LARGE_INTEGER timeout;

    status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in), (PVOID *)&in, NULL);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out), (PVOID *)&out, NULL);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    if (Ctx->Interrupt == NULL) {
        return STATUS_NOT_SUPPORTED;
    }

    if (in->TimeoutMs == 0 || in->TimeoutMs > 60000) {
        return STATUS_INVALID_PARAMETER;
    }

    timeout.QuadPart = -((LONGLONG)in->TimeoutMs * 10000LL);
    status = KeWaitForSingleObject(&Ctx->IrqEvent, Executive, KernelMode,
                                   FALSE, &timeout);

    out->InterruptCount = (ULONG)InterlockedCompareExchange(&Ctx->IrqCount, 0, 0);
    out->Waited = (status == STATUS_SUCCESS);

    /* A timeout is a normal result, not a failure. */
    WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(*out));
    return STATUS_SUCCESS;
}

static NTSTATUS
VcawfHandleNodeOp(
    _In_ PVCAWF_DEVICE_CONTEXT Ctx,
    _In_ WDFREQUEST Request,
    _In_ ULONG IoControlCode
    )
{
    NTSTATUS status;
    PVCA_NODE_OP_IN in;
    ULONG cardType;

    status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in), (PVOID *)&in, NULL);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    /*
     * GPIO register windows are not equivalent: only the CPU0 node endpoint
     * decodes BAR0+0x624 with the card's real line states (on the bench card
     * node0/node1 read 0xFFF, node2 reads 0x0).  Linux therefore performs
     * every reset and power action through plx_contexts[card][0], the CPU0
     * context, and passes the target cpu_id separately (plx_main.c:850-855,
     * plx_hw.c:1072-1079).  Allowing any other port would let a pulse go to
     * a window that does not decode the block at all.
     */
    if (Ctx->Role != VcaRoleNodeEndpoint || Ctx->NodeIndex != 0) {
        return STATUS_INVALID_DEVICE_REQUEST;
    }

    if (IoControlCode == IOCTL_VCA_RESET_NODE) {
        /*
         * VV and MV wire the reset bits differently.  Trust the subsystem
         * ID unless the caller explicitly overrides it.
         */
        cardType = (in->CardType == VCA_CARD_AUTO) ? Ctx->CardType : in->CardType;
        if (cardType != VCA_CARD_VV && cardType != VCA_CARD_MV) {
            return STATUS_INVALID_PARAMETER;
        }
        status = VcawfResetNode(Ctx, in->NodeIndex, cardType);
    } else {
        /*
         * CardType is not an input for POWER_BUTTON, so use the detected
         * type.  VV does not wire the button; Linux ignores it there too.
         */
        if (Ctx->CardType != VCA_CARD_MV) {
            return STATUS_NOT_SUPPORTED;
        }
        status = VcawfPressPowerButton(Ctx, in->NodeIndex, in->HoldMs);
    }

    if (!NT_SUCCESS(status)) {
        return status;
    }

    WdfRequestComplete(Request, STATUS_SUCCESS);
    return STATUS_SUCCESS;
}

static NTSTATUS
VcawfHandleInitGpio(
    _In_ PVCAWF_DEVICE_CONTEXT Ctx,
    _In_ WDFREQUEST Request
    )
{
    NTSTATUS status;
    PVCA_INIT_GPIO_OUT out;

    status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out),
                                            (PVOID *)&out, NULL);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    /* Same single-source rule as RESET_NODE: only the CPU0 endpoint. */
    if (Ctx->Role != VcaRoleNodeEndpoint || Ctx->NodeIndex != 0) {
        return STATUS_INVALID_DEVICE_REQUEST;
    }

    /*
     * Only the card's own switch, seen through a node endpoint, owns the
     * GPIO block that holds the nodes in reset.  The host-side upstream
     * switch (10B5:8749) has its own GPIO instance with entirely different
     * meaning: writing 0x7FF there plants power and reset bits on a switch
     * nobody asked about.  Linux only ever calls plx_init_vca_g2_gpios() on
     * plx_contexts[card][0], i.e. the CPU0 node endpoint (plx_main.c:1016
     * checks !link_side; plx_identify_cpu_id() maps 0x2954 to 0).
     */
    if (Ctx->Role != VcaRoleNodeEndpoint || Ctx->NodeIndex != 0) {
        return STATUS_INVALID_DEVICE_REQUEST;
    }

    /*
     * A Gen1 card reports VV through the node endpoint's subsystem ID; its
     * switch EEPROM already programmed the GPIOs and Linux never rewrites
     * them (plx_main.c:1020-1024 only calls the Gen2 path for VCA_MV).
     */
    if (Ctx->CardType == VCA_CARD_VV) {
        return STATUS_NOT_SUPPORTED;
    }

    status = VcawfInitMvGpios(Ctx, out);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(*out));
    return STATUS_SUCCESS;
}

static NTSTATUS
VcawfHandleGpioLine(
    _In_ PVCAWF_DEVICE_CONTEXT Ctx,
    _In_ WDFREQUEST Request
    )
{
    NTSTATUS status;
    PVCA_GPIO_LINE_IN in;
    PVCA_GPIO_LINE_OUT out;

    status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in), (PVOID *)&in,
                                           NULL);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out),
                                            (PVOID *)&out, NULL);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    /*
     * Same single-source rule as RESET_NODE and INIT_GPIO: only the CPU0
     * endpoint decodes the GPIO block with the card's real line states
     * (Ioctl.c:307-318).  Driving it from another function would write a
     * different switch's register file.
     */
    if (Ctx->Role != VcaRoleNodeEndpoint || Ctx->NodeIndex != 0) {
        return STATUS_INVALID_DEVICE_REQUEST;
    }

    /*
     * Recovery-select lines describe how a node boots, which only exists on
     * the Gen2 card; Linux refuses the whole path for Gen1 (plx_hw.c:1216,
     * 1234).
     */
    if (Ctx->CardType != VCA_CARD_MV) {
        return STATUS_NOT_SUPPORTED;
    }

    status = VcawfSetGpioLine(Ctx, in->Line, in->NodeIndex,
                              (in->Assert != 0), out);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(*out));
    return STATUS_SUCCESS;
}

static NTSTATUS
VcawfHandleReadSpad(
    _In_ PVCAWF_DEVICE_CONTEXT Ctx,
    _In_ WDFREQUEST Request
    )
{
    NTSTATUS status;
    PVCA_READ_SPAD_IN in;
    PVCA_READ_SPAD_OUT out;
    ULONG offset;

    status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in), (PVOID *)&in, NULL);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out), (PVOID *)&out, NULL);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    /*
     * The port window, not BAR0, is the bound that matters: on a function
     * whose BAR0 is shorter than reg_base (the 8 KB DMA function) an
     * offset+4 <= Bar0Length test passes while the access still lands
     * outside the mapping.  VcawfPortWindowStatus() answers that once, and
     * StateLock keeps the window mapped across the read.
     */
    WdfWaitLockAcquire(Ctx->StateLock, NULL);

    status = VcawfPortWindowStatus(Ctx);
    if (!NT_SUCCESS(status)) {
        WdfWaitLockRelease(Ctx->StateLock);
        return status;
    }
    if (in->Index >= VCA_PLX_SPAD_COUNT) {
        WdfWaitLockRelease(Ctx->StateLock);
        return STATUS_INVALID_PARAMETER;
    }

    offset = VCA_PLX_SPAD0 + (in->Index * sizeof(ULONG));

    out->Value = READ_REGISTER_ULONG((PULONG)VcawfPortReg(Ctx, offset));
    out->Reserved = 0;

    WdfWaitLockRelease(Ctx->StateLock);

    WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(*out));
    return STATUS_SUCCESS;
}

static NTSTATUS
VcawfHandleWriteSpad(
    _In_ PVCAWF_DEVICE_CONTEXT Ctx,
    _In_ WDFREQUEST Request
    )
{
    NTSTATUS status;
    PVCA_WRITE_SPAD_IN in;
    ULONG offset;

    status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in), (PVOID *)&in, NULL);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    /*
     * Index is bounded like READ_SPAD, but only the eight registers the LBP
     * protocol defines are writable.  Beyond 0xC8C sits unrelated switch
     * state (port ID, interrupt ack), so an unchecked index would let user
     * mode corrupt the switch rather than a scratchpad.
     */
    if (in->Index >= VCA_PLX_SPAD_COUNT) {
        return STATUS_INVALID_PARAMETER;
    }

    WdfWaitLockAcquire(Ctx->StateLock, NULL);

    status = VcawfPortWindowStatus(Ctx);
    if (!NT_SUCCESS(status)) {
        WdfWaitLockRelease(Ctx->StateLock);
        return status;
    }

    offset = VCA_PLX_SPAD0 + (in->Index * sizeof(ULONG));

    /*
     * Same window rule as READ_SPAD: the port register file follows the
     * endpoint's own link side, so writing through any other function would
     * address the peer's scratchpad.  No role gate - every node endpoint
     * decodes the block, and LBP is per-node.
     */
    WRITE_REGISTER_ULONG((PULONG)VcawfPortReg(Ctx, offset), in->Value);

    WdfWaitLockRelease(Ctx->StateLock);

    WdfRequestComplete(Request, STATUS_SUCCESS);
    return STATUS_SUCCESS;
}

static NTSTATUS
VcawfHandleAlut(
    _In_ PVCAWF_DEVICE_CONTEXT Ctx,
    _In_ WDFREQUEST Request
    )
{
    NTSTATUS status;
    VCA_ALUT_IN inCopy;
    PVCA_ALUT_IN in;
    PVCA_ALUT_OUT out;
    BOOLEAN peer;

    status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in),
                                           (PVOID *)&in, NULL);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out),
                                            (PVOID *)&out, NULL);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    /*
     * METHOD_BUFFERED makes the input and output buffers the SAME system
     * buffer, so zeroing the output below would erase the request fields
     * this handler reads afterwards.  That is not hypothetical: it made
     * every op degrade to "disable" (Op and Enable both read back 0), and
     * OP_READ never ran, so the tool reported zeroed entries and a zero
     * segment size no matter what the hardware held.  Copy the request out
     * of the shared buffer first.
     */
    inCopy = *in;
    in = &inCopy;

    peer = (in->Flags & VCA_ALUT_FLAG_PEER) != 0;

    /*
     * The tables hang off the switch's register window, which every node
     * endpoint and node upstream port decodes.  A DMA function's BAR0 is a
     * different register file where these offsets mean something else, so
     * refuse it rather than corrupt it.
     */
    if (!VcaRoleCanDriveGpio(Ctx->Role)) {
        return STATUS_INVALID_DEVICE_REQUEST;
    }

    /*
     * The output buffer carries the entry readback for OP_READ and is unused
     * for the other ops; zero it so a caller never sees stale pool bytes.
     */
    RtlZeroMemory(out, sizeof(*out));

    switch (in->Op) {
    case VCA_ALUT_OP_ENABLE:
        status = VcawfAlutEnable(Ctx, peer, in->Enable != 0);
        break;
    case VCA_ALUT_OP_PROGRAM:
        status = VcawfAlutProgram(Ctx, peer, in->SegmentIndex, in->Address);
        break;
    case VCA_ALUT_OP_RETIRE:
        status = VcawfAlutRetire(Ctx, peer, in->SegmentIndex);
        break;
    case VCA_ALUT_OP_READ:
        status = VcawfAlutRead(Ctx, peer, in->SegmentIndex, out);
        break;
    default:
        return STATUS_INVALID_PARAMETER;
    }

    if (!NT_SUCCESS(status)) {
        return status;
    }

    WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(*out));
    return STATUS_SUCCESS;
}

/*
 * RID LUT access.  This is the gate NTB traffic passes through, and until it
 * is programmed every outbound BAR2 request is dropped (see the note on
 * VCA_RID_LUT_IN).  Linux programs it from the driver; here the topology is
 * discovered in user mode and written back through this handler.
 */
/*
 * Publish the bootparam fields user mode cannot reach: the blockio frontend
 * (first the BIOS, later the Linux vcablkfe driver) writes the address of
 * its device page into bootparam->blockio_dp and rings BlockioFtbDb.  The
 * page the SPADs name belongs to whoever published it there - the SPADs do
 * not change on a frontend handoff, so a backend that misses this leaks the
 * boot right after the kernel loads its drivers.
 */
static NTSTATUS
VcawfHandleDpRead(
    _In_ PVCAWF_DEVICE_CONTEXT Ctx,
    _In_ WDFREQUEST Request
    )
{
    NTSTATUS status;
    PVCA_DP_READ_OUT out;
    PVOID dp;
    ULONG dpLength;

    status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out),
                                            (PVOID *)&out, NULL);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    RtlZeroMemory(out, sizeof(*out));

    /*
     * Snapshot both fields under DpLock.  Reading DpKernelVa without the lock
     * used to race ReleaseHardware: it could tear between the pointer check
     * and the dereference, and copy a bootparam out of a freed buffer.
     */
    WdfWaitLockAcquire(Ctx->DpLock, NULL);
    dp = Ctx->DpKernelVa;
    dpLength = Ctx->DpLength;
    out->DpLogical = Ctx->DpLogicalAddress.QuadPart;
    out->DpLength = dpLength;

    if (dp != NULL && dpLength != 0) {
        PVCA_BOOTPARAM bootparam = (PVCA_BOOTPARAM)dp;

        out->BlockioDp = bootparam->BlockioDp;
        out->BlockioFtbDb = bootparam->BlockioFtbDb;
        out->Magic = bootparam->Magic;
        /* VersionCard is written by the NODE's driver once it is up and has
         * mapped this DP through the NTB - a live node kernel flips it from
         * 0 to 6, which makes this field the cheapest "is the node OS
         * running" probe there is. */
        out->VersionCard = bootparam->VersionCard;
    }
    WdfWaitLockRelease(Ctx->DpLock);

    if (dp == NULL || dpLength == 0) {
        /* still report the DP coordinates so the caller can tell
         * "handler reached, no DP" from "IOCTL not implemented" */
        out->BlockioFtbDb = 0xFFFFFFFFu;
    }

    WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(*out));
    return STATUS_SUCCESS;
}

static NTSTATUS
VcawfHandleDpMap(
    _In_ PVCAWF_DEVICE_CONTEXT Ctx,
    _In_ PVCAWF_FILE_CONTEXT FileCtx,
    _In_ WDFREQUEST Request
    )
{
    NTSTATUS status;
    PVCA_DP_MAP_OUT out;
    PVOID userVa;
    PMDL userMdl;
    PVCAWF_DP_MAPPING mapping;

    status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out),
                                            (PVOID *)&out, NULL);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    /*
     * Take the device page reference under DpLock and build the MDL while
     * still holding it.  The reference guarantees the buffer cannot be freed
     * between the check and the map; the mapping itself then owns that
     * reference until the handle is cleaned up, which is what makes the
     * user-mode pointer valid for as long as the caller can touch it.
     */
    WdfWaitLockAcquire(Ctx->DpLock, NULL);

    if (Ctx->DpKernelVa == NULL || Ctx->DpLength == 0 || Ctx->DpGone) {
        WdfWaitLockRelease(Ctx->DpLock);
        return STATUS_DEVICE_NOT_READY;
    }

    VcawfDpAcquire(Ctx);

    /*
     * MmCached and IsMmio FALSE: this is a common buffer, i.e. ordinary
     * non-paged RAM that the device also sees.  Mapping it non-cached would
     * only cost speed; the coherence the protocol needs is between host CPU
     * and the card, and the card reaches the page through the PLX aperture
     * rather than through this CPU mapping.
     */
    status = VcawfMapPages(Ctx->DpKernelVa, Ctx->DpLength, MmCached, FALSE,
                           Ctx->DpLogicalAddress, &userVa, &userMdl);
    if (!NT_SUCCESS(status)) {
        WdfWaitLockRelease(Ctx->DpLock);
        VcawfDpRelease(Ctx);
        return status;
    }

    mapping = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*mapping),
                              VCAWF_POOL_TAG);
    if (mapping == NULL) {
        WdfWaitLockRelease(Ctx->DpLock);
        MmUnmapLockedPages(userVa, userMdl);
        IoFreeMdl(userMdl);
        VcawfDpRelease(Ctx);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    mapping->Mdl = userMdl;
    mapping->UserVa = userVa;
    mapping->Length = Ctx->DpLength;
    mapping->Owner = FileCtx;

    /*
     * The list lives on the device, not the handle: the device page outlives
     * handles, and VcawfEvtFileCleanup walks it by Owner.  Appending here is
     * atomic with respect to that walk because both take DpLock.
     */
    InsertTailList(&Ctx->DpMappings, &mapping->List);

    out->UserVa = (ULONGLONG)(ULONG_PTR)userVa;
    out->Length = Ctx->DpLength;
    out->LogicalAddress = (ULONGLONG)Ctx->DpLogicalAddress.QuadPart;

    WdfWaitLockRelease(Ctx->DpLock);

    WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(*out));
    return STATUS_SUCCESS;
}

static NTSTATUS
VcawfHandleDpWrite(
    _In_ PVCAWF_DEVICE_CONTEXT Ctx,
    _In_ WDFREQUEST Request
    )
{
    NTSTATUS status;
    PVCA_DP_WRITE_IN in;
    PVOID dp;
    ULONG dpLength;

    status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in),
                                           (PVOID *)&in, NULL);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    if (in->Size != 1 && in->Size != 2 && in->Size != 4 && in->Size != 8) {
        return STATUS_INVALID_PARAMETER;
    }

    /*
     * Validate and write under one DpLock hold.  The offset check used to be
     * a separate step from the write with no lock at all, so a concurrent
     * ReleaseHardware could free the buffer in between and turn this into a
     * non-paged-pool write of caller-controlled bytes - the exact shape of
     * the 0x13A corruption.
     */
    WdfWaitLockAcquire(Ctx->DpLock, NULL);

    dp = Ctx->DpKernelVa;
    dpLength = Ctx->DpLength;

    if (dp == NULL || dpLength == 0 || Ctx->DpGone) {
        WdfWaitLockRelease(Ctx->DpLock);
        return STATUS_DEVICE_NOT_READY;
    }

    if ((ULONGLONG)in->Offset + in->Size > dpLength) {
        WdfWaitLockRelease(Ctx->DpLock);
        return STATUS_INVALID_PARAMETER;
    }

    switch (in->Size) {
    case 1:
        *(PUCHAR)((PUCHAR)dp + in->Offset) = (UCHAR)in->Value;
        break;
    case 2:
        *(PUSHORT)((PUCHAR)dp + in->Offset) = (USHORT)in->Value;
        break;
    case 4:
        *(PULONG)((PUCHAR)dp + in->Offset) = (ULONG)in->Value;
        break;
    case 8:
        *(PULONGLONG)((PUCHAR)dp + in->Offset) = in->Value;
        break;
    }

    WdfWaitLockRelease(Ctx->DpLock);

    WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(*in));
    return STATUS_SUCCESS;
}

static NTSTATUS
VcawfHandleRidLut(
    _In_ PVCAWF_DEVICE_CONTEXT Ctx,
    _In_ WDFREQUEST Request
    )
{
    NTSTATUS status;
    PVCA_RID_LUT_IN in;
    PVCA_RID_LUT_OUT out;

    status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in),
                                           (PVOID *)&in, NULL);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out),
                                            (PVOID *)&out, NULL);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    if (!VcaRoleCanDriveGpio(Ctx->Role)) {
        return STATUS_INVALID_DEVICE_REQUEST;
    }

    /*
     * Hold StateLock across the whole sequence, not just the check: the port
     * window must stay mapped from the write through the readback, otherwise
     * ReleaseHardware can unmap it in between and the readback faults on a
     * stale VA.
     */
    WdfWaitLockAcquire(Ctx->StateLock, NULL);

    status = VcawfPortWindowStatus(Ctx);
    if (!NT_SUCCESS(status)) {
        WdfWaitLockRelease(Ctx->StateLock);
        return status;
    }

    switch (in->Op) {
    case VCA_RID_LUT_OP_WRITE:
        WRITE_REGISTER_ULONG((PULONG)VcawfPortReg(Ctx, VCA_PLX_RID_LUT_NT),
                             in->Value);
        break;
    case VCA_RID_LUT_OP_READ:
        break;
    default:
        WdfWaitLockRelease(Ctx->StateLock);
        return STATUS_INVALID_PARAMETER;
    }

    /* Report both tables so a caller can confirm the write took effect. */

    out->Nt = READ_REGISTER_ULONG((PULONG)VcawfPortReg(Ctx,
                                                       VCA_PLX_RID_LUT_NT));
    out->Dma = READ_REGISTER_ULONG((PULONG)VcawfPortReg(Ctx,
                                                        VCA_PLX_RID_LUT_DMA));

    WdfWaitLockRelease(Ctx->StateLock);

    WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(*out));
    return STATUS_SUCCESS;
}

VOID
VcawfEvtIoDeviceControl(
    _In_ WDFQUEUE   Queue,
    _In_ WDFREQUEST Request,
    _In_ size_t     OutputBufferLength,
    _In_ size_t     InputBufferLength,
    _In_ ULONG      IoControlCode
    )
{
    NTSTATUS status;
    WDFDEVICE device = WdfIoQueueGetDevice(Queue);
    PVCAWF_DEVICE_CONTEXT ctx = VcawfGetDeviceContext(device);
    WDFFILEOBJECT fileObject = WdfRequestGetFileObject(Request);
    PVCAWF_FILE_CONTEXT fileCtx = VcawfGetFileContext(fileObject);
    PVCA_DEV_INFO info;

    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(InputBufferLength);

    switch (IoControlCode) {
    case IOCTL_VCA_GET_INFO:
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*info),
                                                (PVOID *)&info, NULL);
        if (!NT_SUCCESS(status)) {
            break;
        }
        RtlZeroMemory(info, sizeof(*info));
        info->AbiVersion = VCAWF_ABI_VERSION;
        info->Size = sizeof(*info);
        info->VendorId = ctx->VendorId;
        info->DeviceId = ctx->DeviceId;
        info->SubsystemId = ctx->SubsystemId;
        info->LinkSide = ctx->LinkSide;
        info->PortId = ctx->PortId;
        info->RegBase = ctx->RegBase;
        info->IntrRegBase = ctx->IntrRegBase;
        info->PeerIntrRegBase = ctx->PeerIntrRegBase;
        info->NodeIndex = ctx->NodeIndex;
        info->CardType = ctx->CardType;
        info->Role = (ULONG)ctx->Role;
        info->Bar0Length = ctx->Bar0Length;
        info->Bar2Length = ctx->Bar2Length;
        info->Bar0Physical = (ULONGLONG)ctx->Bar0Physical.QuadPart;
        info->Bar2Physical = (ULONGLONG)ctx->Bar2Physical.QuadPart;
        info->DpLength = ctx->DpLength;
        info->DpLogicalAddress = (ULONGLONG)ctx->DpLogicalAddress.QuadPart;
        info->DpNodeId = ctx->DpNodeId;
        info->DpStage = ctx->DpStage;
        info->DpStatus = (LONG)ctx->DpStatus;
        info->CommandRegister = ctx->CommandRegister;

        /*
         * Report the GPIO block so user mode can tell "nodes are in reset"
         * from "the driver never programmed the GPIOs".  Only functions
         * whose BAR0 actually decodes 0x624 are allowed to read it, and the
         * read happens under StateLock so it cannot land on a BAR0 that
         * ReleaseHardware is unmapping.
         */
        WdfWaitLockAcquire(ctx->StateLock, NULL);
        if (!ctx->Removing &&
            VcaRoleCanDriveGpio(ctx->Role) &&
            VcawfBar0Fits(ctx, VCA_PLX_GPIO_REG, sizeof(ULONG))) {
            info->GpioValue = READ_REGISTER_ULONG((PULONG)VcawfBar0Reg(ctx,
                                                         VCA_PLX_GPIO_REG));
        }
        WdfWaitLockRelease(ctx->StateLock);

        WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(*info));
        return;

    case IOCTL_VCA_MAP_BAR:
        status = VcawfHandleMapBar(ctx, fileCtx, Request);
        break;

    case IOCTL_VCA_ALLOC_DMA:
        status = VcawfHandleAllocDma(ctx, fileCtx, Request);
        break;

    case IOCTL_VCA_FREE_DMA:
        status = VcawfHandleFreeDma(ctx, fileCtx, Request);
        break;

    case IOCTL_VCA_WAIT_IRQ:
        status = VcawfHandleWaitIrq(ctx, Request);
        break;

    case IOCTL_VCA_RESET_NODE:
    case IOCTL_VCA_POWER_BUTTON:
        status = VcawfHandleNodeOp(ctx, Request, IoControlCode);
        break;

    case IOCTL_VCA_READ_SPAD:
        status = VcawfHandleReadSpad(ctx, Request);
        break;

    case IOCTL_VCA_WRITE_SPAD:
        status = VcawfHandleWriteSpad(ctx, Request);
        break;

    case IOCTL_VCA_INIT_GPIO:
        status = VcawfHandleInitGpio(ctx, Request);
        break;

    case IOCTL_VCA_GPIO_LINE:
        status = VcawfHandleGpioLine(ctx, Request);
        break;

    case IOCTL_VCA_ALUT:
        status = VcawfHandleAlut(ctx, Request);
        break;

    case IOCTL_VCA_RID_LUT:
        status = VcawfHandleRidLut(ctx, Request);
        break;

    case IOCTL_VCA_DP_READ:
        status = VcawfHandleDpRead(ctx, Request);
        break;

    case IOCTL_VCA_DP_WRITE:
        status = VcawfHandleDpWrite(ctx, Request);
        break;

    case IOCTL_VCA_DP_MAP:
        status = VcawfHandleDpMap(ctx, fileCtx, Request);
        break;

#if DBG
    case IOCTL_VCA_WRITE_REG: {
        PVCA_WRITE_REG_IN in;

        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in),
                                               (PVOID *)&in, NULL);
        if (!NT_SUCCESS(status)) {
            break;
        }
        /*
         * Alignment first, then VcawfBar0Fits().  The old form tested
         * (in->Offset + 4) > Bar0Length, which a caller defeats with
         * Offset = 0xFFFFFFFC: the sum wraps to 0 and passes.  The guard also
         * has to run under StateLock so the write cannot land on a BAR0 that
         * ReleaseHardware is unmapping; this is a debug-only escape hatch and
         * was the one register path left without it.
         */
        if ((in->Offset % sizeof(ULONG)) != 0) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }

        WdfWaitLockAcquire(ctx->StateLock, NULL);
        if (ctx->Removing ||
            !VcawfBar0Fits(ctx, in->Offset, sizeof(ULONG))) {
            WdfWaitLockRelease(ctx->StateLock);
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        WRITE_REGISTER_ULONG((PULONG)VcawfBar0Reg(ctx, in->Offset), in->Value);
        WdfWaitLockRelease(ctx->StateLock);

        WdfRequestComplete(Request, STATUS_SUCCESS);
        return;
    }
#endif

    default:
        status = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }

    /* Handlers that completed the request themselves returned success. */
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
    }
}
