/*
 * A-LUT programming: the window that lets one side of the card reach the
 * other side's DRAM.
 *
 * The ports matter.  plx_hw.c:403-418 makes both ALUT side macros apply, so
 * every function owns a table (a_lut) and can enable its peer's (a_lut_peer).
 * plx_lbp_boot_blkdisk() is the reason the peer half exists: before it hands
 * BOOT_BLOCK_IO to the node BIOS it calls plx_a_lut_peer_enable(), which
 * writes PLX_A_LUT_ENABLE into reg_base_peer + PLX_A_LUT_CONTROL
 * (plx_lbp.c:700-702, plx_hw.c:322-326).  Without that write the node cannot
 * translate the host device page address it was given in SPAD[0..1] and the
 * BIOS aborts with PLX_LBP_i7_ERROR_BOOT_BLOCK_IO.
 *
 * Entry layout (plx_hw.c:244-250, 537-600):
 *
 *   segments_num = 256 / num_ntbs        (2 NTBs -> 128)
 *   segment_size = aperture_len / segments_num
 *   entry i lives at array_base + (i / 128) * 0x1000 + (i % 128) * 4, in
 *   three parallel subarrays separated by 0x400:
 *       +0x000  lower 32 bits of the translated address
 *       +0x400  upper 32 bits
 *       +0x800  permission (read | write = 0x3)
 *
 * Array base per port (plx_hw.c:458-469): own table 0x38000/0x3A000,
 * far side 0x39000/0x3B000.
 *
 * License: GPL-2.0-only
 */
#include "Device.h"

/*
 * Segments per table, following plx_alm_init() (plx_alm.c:153-154):
 *
 *     segments_num = 256 / num_ntbs
 *     segment_size = aperture_len / segments_num
 *
 * So a 2-NTB part (node 0 and node 1, 0x2954/0x2955) has 128 segments of
 * 8 MiB, and a 1-NTB part (node 2, 0x2956, and the upstream 0x295A) has 256
 * segments of 4 MiB.
 *
 * This used to be the constant 128 for every part.  On node 2 the driver then
 * aligned the target to 8 MiB - turning 0x36400000 into 0x36000000 - and
 * wrote the overflow half of the address into entry 128, which lives in the
 * second array block.  Reads still worked by accident (the segment was
 * mapped to a coarser base) but every host pointer computed from the entry
 * landed in the wrong place, and a 84 KiB kvec ring near the end of a real
 * 4 MiB segment was rejected as "crosses a segment boundary".
 */
static ULONG
VcawfAlutSegments(
    _In_ PVCAWF_DEVICE_CONTEXT Ctx
    )
{
    ULONG numNtbs = (Ctx->DeviceId == 0x2956 || Ctx->DeviceId == 0x295A)
                        ? 1u : 2u;
    return 256u / numNtbs;
}

/*
 * The aperture is the same physical BAR on both sides of the card, so the
 * local BAR2 length is the right segment-size basis for either table.
 */
static ULONG
VcawfAlutSegmentSize(
    _In_ PVCAWF_DEVICE_CONTEXT Ctx
    )
{
    ULONG segments = VcawfAlutSegments(Ctx);

    return (Ctx->Bar2Length == 0 || segments == 0)
               ? 0 : Ctx->Bar2Length / segments;
}

static ULONG
VcawfAlutArrayBase(
    _In_ PVCAWF_DEVICE_CONTEXT Ctx,
    _In_ BOOLEAN Peer
    )
{
    ULONG linkSide = Peer ? !Ctx->LinkSide : Ctx->LinkSide;
    return VCA_PLX_A_LUT_ARRAY_BASE(linkSide, Ctx->PortId);
}

static ULONG
VcawfAlutControlOffset(
    _In_ PVCAWF_DEVICE_CONTEXT Ctx,
    _In_ BOOLEAN Peer
    )
{
    /*
     * Control sits in the port window, not the array block: reg_base +
     * 0xC94, where reg_base flips link_side for the peer (plx_hw.c:396-397,
     * 322-326).
     */
    ULONG linkSide = Peer ? !Ctx->LinkSide : Ctx->LinkSide;
    return VCA_PLX_REG_BASE(linkSide, Ctx->PortId) + VCA_PLX_A_LUT_CONTROL;
}

static ULONG
VcawfAlutEntryOffset(
    _In_ PVCAWF_DEVICE_CONTEXT Ctx,
    _In_ BOOLEAN Peer,
    _In_ ULONG Index
    )
{
    /* plx_get_a_lut_entry_offset() (plx_hw.c:253-258). */
    ULONG arrayOffset = (Index >= VCA_PLX_A_LUT_MAX_ARRAY)
                            ? VCA_PLX_A_LUT_SECOND_ARRAY : 0;
    return VcawfAlutArrayBase(Ctx, Peer) + arrayOffset +
           (Index % VCA_PLX_A_LUT_MAX_ARRAY) * sizeof(ULONG);
}

/*
 * Serialise against ReleaseHardware and check that every register this call
 * is about to touch lies inside BAR0.
 *
 * The A-LUT arrays sit at 0x38000..0x3BFFF (+0x1000 second array, +0x800
 * permission subarray, +0x1FC index), which only fits in a 256 KB BAR0.  The
 * old length checks were per-call and inconsistent: Program and Retire did
 * not check the array window at all, and Read only guarded the control
 * register.  Compute the last byte the operation touches and compare once.
 *
 * Callers hold StateLock on entry and must release it on every exit path.
 */
static NTSTATUS
VcawfAlutBegin(
    _In_ PVCAWF_DEVICE_CONTEXT Ctx,
    _In_ ULONG Offset,
    _In_ ULONG Width
    )
{
    WdfWaitLockAcquire(Ctx->StateLock, NULL);

    if (Ctx->Removing) {
        WdfWaitLockRelease(Ctx->StateLock);
        return STATUS_DEVICE_NOT_READY;
    }
    if (!VcawfBar0Fits(Ctx, Offset, Width)) {
        WdfWaitLockRelease(Ctx->StateLock);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    return STATUS_SUCCESS;
}

NTSTATUS
VcawfAlutProgram(
    _In_ PVCAWF_DEVICE_CONTEXT Ctx,
    _In_ BOOLEAN Peer,
    _In_ ULONG SegmentIndex,
    _In_ ULONGLONG TargetAddress
    )
{
    NTSTATUS status;
    ULONG entry;
    ULONG segmentSize;
    ULONGLONG aligned;

    if (Ctx->Bar2Length == 0) {
        return STATUS_DEVICE_NOT_READY;
    }
    if (SegmentIndex >= VcawfAlutSegments(Ctx)) {
        return STATUS_INVALID_PARAMETER;
    }

    segmentSize = VcawfAlutSegmentSize(Ctx);
    if (segmentSize == 0) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    /* plx_alm_add_entry(): an entry holds a segment-aligned address. */
    aligned = TargetAddress & ~((ULONGLONG)segmentSize - 1);
    entry = VcawfAlutEntryOffset(Ctx, Peer, SegmentIndex);

    status = VcawfAlutBegin(Ctx, entry + VCA_PLX_A_LUT_UPPER_OFF,
                            sizeof(ULONG));
    if (!NT_SUCCESS(status)) {
        return status;
    }

    /*
     * GpioLock is the card-wide MMIO serialiser; an A-LUT entry has to be
     * written without a reset pulse landing in the middle of it.
     */
    WdfWaitLockAcquire(Ctx->GpioLock, NULL);

    /*
     * Order matters and matches plx_add_a_lut_entry(): withdraw permission,
     * write the two address dwords, barrier, then grant permission.  The
     * switch latches on the permission write, so granting it first would
     * publish a half-written entry.
     */
    WRITE_REGISTER_ULONG((PULONG)VcawfBar0Reg(Ctx,
                            entry + VCA_PLX_A_LUT_PERM_OFF), 0);
    WRITE_REGISTER_ULONG((PULONG)VcawfBar0Reg(Ctx,
                            entry + VCA_PLX_A_LUT_LOWER_OFF),
                         (ULONG)(aligned & 0xFFFFFFFFULL));
    WRITE_REGISTER_ULONG((PULONG)VcawfBar0Reg(Ctx,
                            entry + VCA_PLX_A_LUT_UPPER_OFF),
                         (ULONG)(aligned >> 32));
    KeMemoryBarrier();
    WRITE_REGISTER_ULONG((PULONG)VcawfBar0Reg(Ctx,
                            entry + VCA_PLX_A_LUT_PERM_OFF),
                         VCA_PLX_A_LUT_PERM_RW);

    /* Read back the permission so the last write has reached the switch. */
    (VOID)READ_REGISTER_ULONG((PULONG)VcawfBar0Reg(Ctx,
                              entry + VCA_PLX_A_LUT_PERM_OFF));

    WdfWaitLockRelease(Ctx->GpioLock);
    WdfWaitLockRelease(Ctx->StateLock);
    return STATUS_SUCCESS;
}

NTSTATUS
VcawfAlutRetire(
    _In_ PVCAWF_DEVICE_CONTEXT Ctx,
    _In_ BOOLEAN Peer,
    _In_ ULONG SegmentIndex
    )
{
    NTSTATUS status;
    ULONG entry;

    if (SegmentIndex >= VcawfAlutSegments(Ctx)) {
        return STATUS_INVALID_PARAMETER;
    }

    entry = VcawfAlutEntryOffset(Ctx, Peer, SegmentIndex);

    status = VcawfAlutBegin(Ctx, entry + VCA_PLX_A_LUT_UPPER_OFF,
                            sizeof(ULONG));
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WdfWaitLockAcquire(Ctx->GpioLock, NULL);
    /* plx_a_lut_clear(): permission first, then the address dwords. */
    WRITE_REGISTER_ULONG((PULONG)VcawfBar0Reg(Ctx,
                            entry + VCA_PLX_A_LUT_PERM_OFF), 0);
    (VOID)READ_REGISTER_ULONG((PULONG)VcawfBar0Reg(Ctx,
                              entry + VCA_PLX_A_LUT_PERM_OFF));
    WRITE_REGISTER_ULONG((PULONG)VcawfBar0Reg(Ctx,
                            entry + VCA_PLX_A_LUT_UPPER_OFF), 0);
    WRITE_REGISTER_ULONG((PULONG)VcawfBar0Reg(Ctx,
                            entry + VCA_PLX_A_LUT_LOWER_OFF), 0);
    WdfWaitLockRelease(Ctx->GpioLock);
    WdfWaitLockRelease(Ctx->StateLock);

    return STATUS_SUCCESS;
}

NTSTATUS
VcawfAlutEnable(
    _In_ PVCAWF_DEVICE_CONTEXT Ctx,
    _In_ BOOLEAN Peer,
    _In_ BOOLEAN Enable
    )
{
    NTSTATUS status;
    ULONG offset;

    offset = VcawfAlutControlOffset(Ctx, Peer);

    status = VcawfAlutBegin(Ctx, offset, sizeof(ULONG));
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WdfWaitLockAcquire(Ctx->GpioLock, NULL);
    /*
     * Writing 0 disables translation without disturbing the entries, which
     * is what plx_a_lut_disable() relies on (plx_hw.c:75-78).
     */
    WRITE_REGISTER_ULONG((PULONG)VcawfBar0Reg(Ctx, offset),
                         Enable ? VCA_PLX_A_LUT_ENABLE : 0);
    (VOID)READ_REGISTER_ULONG((PULONG)VcawfBar0Reg(Ctx, offset));
    WdfWaitLockRelease(Ctx->GpioLock);
    WdfWaitLockRelease(Ctx->StateLock);

    return STATUS_SUCCESS;
}

NTSTATUS
VcawfAlutRead(
    _In_ PVCAWF_DEVICE_CONTEXT Ctx,
    _In_ BOOLEAN Peer,
    _In_ ULONG SegmentIndex,
    _Out_ PVCA_ALUT_OUT Out
    )
{
    NTSTATUS status;
    ULONG entry;
    ULONG control;
    BOOLEAN controlFits;

    if (Out == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (SegmentIndex >= VcawfAlutSegments(Ctx)) {
        return STATUS_INVALID_PARAMETER;
    }

    entry = VcawfAlutEntryOffset(Ctx, Peer, SegmentIndex);
    control = VcawfAlutControlOffset(Ctx, Peer);

    /* The control register is optional here; the entry reads are not. */
    controlFits = ((control + sizeof(ULONG)) <= Ctx->Bar0Length);

    status = VcawfAlutBegin(Ctx, entry + VCA_PLX_A_LUT_UPPER_OFF,
                            sizeof(ULONG));
    if (!NT_SUCCESS(status)) {
        return status;
    }

    Out->Lower = READ_REGISTER_ULONG((PULONG)VcawfBar0Reg(Ctx,
                               entry + VCA_PLX_A_LUT_LOWER_OFF));
    Out->Upper = READ_REGISTER_ULONG((PULONG)VcawfBar0Reg(Ctx,
                               entry + VCA_PLX_A_LUT_UPPER_OFF));
    Out->Permission = READ_REGISTER_ULONG((PULONG)VcawfBar0Reg(Ctx,
                                    entry + VCA_PLX_A_LUT_PERM_OFF));
    Out->Control = controlFits
                       ? READ_REGISTER_ULONG((PULONG)VcawfBar0Reg(Ctx, control))
                       : 0;
    Out->SegmentSize = VcawfAlutSegmentSize(Ctx);
    Out->Reserved = 0;

    WdfWaitLockRelease(Ctx->StateLock);
    return STATUS_SUCCESS;
}
