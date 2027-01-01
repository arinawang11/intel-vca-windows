/*
 * Node reset and power button, via the PLX GPIO block.
 *
 * The card is reset by pulling an active-low GPIO line for 24 ms, then
 * releasing it.  This is not an FLR: the line lives in the switch, not in
 * the node's PCIe function, which is why Windows cannot do it generically.
 *
 *   plx_hw.c:967-997   signal_bit(): clear, sleep, set
 *   plx_hw.c:1062-1119 plx_card_reset(): 2000 ms debounce + 100 ms settle
 *
 * Lock order is StateLock -> GpioLock everywhere in this file, matching
 * Ioctl.c and Device.c.  StateLock keeps ReleaseHardware from unmapping BAR0
 * in the middle of a register sequence; GpioLock keeps the two nodes' shared
 * read-modify-write sequences from interleaving.  Holding StateLock across a
 * pulse is intentional: the mapping must stay valid for the whole pulse.
 *
 * License: GPL-2.0-only
 */
#include "Device.h"

static BOOLEAN
VcawfResetDebounced(
    _In_ PVCAWF_DEVICE_CONTEXT Ctx,
    _In_ ULONG NodeIndex,
    _In_ LONGLONG Now
    )
{
    LONGLONG last = Ctx->LastResetTick[NodeIndex];

    if (last == 0) {
        return FALSE;
    }

    /* KeQueryInterruptTime counts 100 ns units. */
    return (Now - last) < ((LONGLONG)VCA_RESET_GRACE_MS * 10000LL);
}

NTSTATUS
VcawfPulseGpio(
    _In_ PVCAWF_DEVICE_CONTEXT Ctx,
    _In_ ULONG Bit,
    _In_ ULONG Milliseconds
    )
{
    ULONG data;
    BOOLEAN released_early;

    /*
     * Resolve the window before touching anything: on a function whose BAR0
     * does not decode 0x624 this offset is not the GPIO block at all.
     */
    if (Bit == 0) {
        return STATUS_INVALID_PARAMETER;
    }

    WdfWaitLockAcquire(Ctx->StateLock, NULL);

    if (Ctx->Removing ||
        !VcawfBar0Fits(Ctx, VCA_PLX_GPIO_REG, sizeof(ULONG))) {
        WdfWaitLockRelease(Ctx->StateLock);
        return STATUS_DEVICE_NOT_READY;
    }

    /*
     * The GPIO block is one register shared by every node of the card, so
     * two interleaved read-modify-write sequences would drop one node's
     * request.  Linux protects the two RMWs with mmio_lock (plx_hw.c:974,
     * 996); holding ours across the wait as well keeps the release check
     * meaningful when two callers target different bits.
     */
    WdfWaitLockAcquire(Ctx->GpioLock, NULL);

    /* Active low: drive the line, wait, release it. */
    data = READ_REGISTER_ULONG((PULONG)VcawfBar0Reg(Ctx, VCA_PLX_GPIO_REG));
    WRITE_REGISTER_ULONG((PULONG)VcawfBar0Reg(Ctx, VCA_PLX_GPIO_REG), data & ~Bit);

    VcawfDelayMs(Milliseconds);

    data = READ_REGISTER_ULONG((PULONG)VcawfBar0Reg(Ctx, VCA_PLX_GPIO_REG));
    released_early = (data & Bit) != 0;    /* the line should still read low */
    WRITE_REGISTER_ULONG((PULONG)VcawfBar0Reg(Ctx, VCA_PLX_GPIO_REG), data | Bit);

    WdfWaitLockRelease(Ctx->GpioLock);
    WdfWaitLockRelease(Ctx->StateLock);

    if (released_early) {
        DbgPrint("vcawf: GPIO bit 0x%x did not stay low for %u ms\n",
                 Bit, Milliseconds);
    }

    return STATUS_SUCCESS;
}

NTSTATUS
VcawfInitMvGpios(
    _In_ PVCAWF_DEVICE_CONTEXT Ctx,
    _Out_ PVCA_INIT_GPIO_OUT Out
    )
{
    ULONG before;
    ULONG after;

    if (Out == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    RtlZeroMemory(Out, sizeof(*Out));

    WdfWaitLockAcquire(Ctx->StateLock, NULL);

    if (Ctx->Removing ||
        !VcawfBar0Fits(Ctx, VCA_PLX_GPIO_REG, sizeof(ULONG))) {
        WdfWaitLockRelease(Ctx->StateLock);
        return STATUS_DEVICE_NOT_READY;
    }

    WdfWaitLockAcquire(Ctx->GpioLock, NULL);

    before = READ_REGISTER_ULONG((PULONG)VcawfBar0Reg(Ctx, VCA_PLX_GPIO_REG));
    Out->Before = before;

    /*
     * plx_hw.c:1042-1050: one shot for all three nodes.  CARD_RESET is
     * active low, so a high bit means somebody already programmed the
     * block - either this driver earlier or the path manager firmware.
     */
    if ((before & VCA_PLX_CARD_RESET_BIT) == 0) {
        WRITE_REGISTER_ULONG((PULONG)VcawfBar0Reg(Ctx, VCA_PLX_GPIO_REG),
                             VCA_PLX_MV_DEF_GPIO_VAL);
        Out->Written = 1;

        WdfWaitLockRelease(Ctx->GpioLock);
        VcawfDelayMs(VCA_GPIO_DEF_WAIT_MS);
        WdfWaitLockAcquire(Ctx->GpioLock, NULL);
        Out->Waited = 1;
    }

    after = READ_REGISTER_ULONG((PULONG)VcawfBar0Reg(Ctx, VCA_PLX_GPIO_REG));
    Out->After = after;

    Ctx->GpioInitialised = ((after & VCA_PLX_CARD_RESET_BIT) != 0);

    WdfWaitLockRelease(Ctx->GpioLock);
    WdfWaitLockRelease(Ctx->StateLock);

    DbgPrint("vcawf: GPIO init before 0x%08x after 0x%08x (written %u)\n",
             before, after, Out->Written);
    return STATUS_SUCCESS;
}

NTSTATUS
VcawfResetNode(
    _In_ PVCAWF_DEVICE_CONTEXT Ctx,
    _In_ ULONG NodeIndex,
    _In_ ULONG CardType
    )
{
    NTSTATUS status;
    ULONG bit;
    LONGLONG now;

    if (NodeIndex > 2) {
        return STATUS_INVALID_PARAMETER;
    }

    bit = VcaResetBitFromNode(NodeIndex, CardType);
    if (bit == 0) {
        return STATUS_INVALID_PARAMETER;
    }

    /* The switch needs breathing room between reset pulses. */
    WdfWaitLockAcquire(Ctx->GpioLock, NULL);
    now = (LONGLONG)KeQueryInterruptTime();
    if (VcawfResetDebounced(Ctx, NodeIndex, now)) {
        WdfWaitLockRelease(Ctx->GpioLock);
        return STATUS_DEVICE_BUSY;
    }
    Ctx->LastResetTick[NodeIndex] = now;
    WdfWaitLockRelease(Ctx->GpioLock);

    status = VcawfPulseGpio(Ctx, bit, VCA_RESET_PULSE_MS);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    /* Let the node's firmware start before the next register access. */
    VcawfDelayMs(VCA_RESET_SETTLE_MS);

    Ctx->LastResetTick[NodeIndex] = (LONGLONG)KeQueryInterruptTime();
    return STATUS_SUCCESS;
}

NTSTATUS
VcawfPressPowerButton(
    _In_ PVCAWF_DEVICE_CONTEXT Ctx,
    _In_ ULONG NodeIndex,
    _In_ ULONG HoldMilliseconds
    )
{
    ULONG bit;
    ULONG hold;

    if (NodeIndex > 2) {
        return STATUS_INVALID_PARAMETER;
    }

    bit = VcaPowerButtonBitFromNode(NodeIndex);

    /*
     * 208 ms is a short press; 5208 ms is a forced power-off (plx_hw.c:37-38).
     * Those are the only two behaviours the hardware distinguishes, so any
     * other duration is rejected rather than silently rounded.
     */
    if (HoldMilliseconds == 0) {
        hold = VCA_POWER_OFF_PULSE_MS;
    } else if (HoldMilliseconds >= 5000) {
        hold = VCA_POWER_OFF_HOLD_MS;
    } else {
        return STATUS_INVALID_PARAMETER;
    }

    return VcawfPulseGpio(Ctx, bit, hold);
}

NTSTATUS
VcawfSetGpioLine(
    _In_ PVCAWF_DEVICE_CONTEXT Ctx,
    _In_ ULONG Line,
    _In_ ULONG NodeIndex,
    _In_ BOOLEAN Assert,
    _Out_ PVCA_GPIO_LINE_OUT Out
    )
{
    ULONG bit;
    ULONG data;

    if (Out == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    RtlZeroMemory(Out, sizeof(*Out));

    switch (Line) {
    case VCA_GPIO_BIOS_RCV_MODE:
        if (NodeIndex > 2) {
            return STATUS_INVALID_PARAMETER;
        }
        /*
         * plx_hw.c:61-65: the recovery selectors are not in node order.
         * CPU1 owns bit 6 and CPU2 owns bit 5, so an indexed shift here
         * would silently clear the wrong node's line.
         */
        bit = (NodeIndex == 0) ? VCA_PLX_BIOS_RCV_MODE_CPU0_BIT :
              (NodeIndex == 1) ? VCA_PLX_BIOS_RCV_MODE_CPU1_BIT :
                                 VCA_PLX_BIOS_RCV_MODE_CPU2_BIT;
        break;
    case VCA_GPIO_CARD_RESET:
        bit = VCA_PLX_CARD_RESET_BIT;
        break;
    default:
        return STATUS_INVALID_PARAMETER;
    }

    WdfWaitLockAcquire(Ctx->StateLock, NULL);

    if (Ctx->Removing ||
        !VcawfBar0Fits(Ctx, VCA_PLX_GPIO_REG, sizeof(ULONG))) {
        WdfWaitLockRelease(Ctx->StateLock);
        return STATUS_DEVICE_NOT_READY;
    }

    /*
     * Assert means "set the bit" for both lines.  The recovery selectors
     * are active high, so Assert = user image and !Assert = recovery
     * (plx_hw.c:1215-1223); CARD_RESET is active low, so Assert = hold the
     * whole card in reset and !Assert = release it.
     */
    WdfWaitLockAcquire(Ctx->GpioLock, NULL);

    data = READ_REGISTER_ULONG((PULONG)VcawfBar0Reg(Ctx, VCA_PLX_GPIO_REG));
    Out->Before = data;

    data = Assert ? (data | bit) : (data & ~bit);

    WRITE_REGISTER_ULONG((PULONG)VcawfBar0Reg(Ctx, VCA_PLX_GPIO_REG), data);

    Out->After = READ_REGISTER_ULONG((PULONG)VcawfBar0Reg(Ctx,
                                                          VCA_PLX_GPIO_REG));

    WdfWaitLockRelease(Ctx->GpioLock);
    WdfWaitLockRelease(Ctx->StateLock);

    return STATUS_SUCCESS;
}
