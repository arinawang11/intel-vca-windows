/*
 * Doorbell interrupt forwarding.
 *
 * The PLX switch raises one shared INTx per port; source explicitly bypasses
 * MSI (plx_intr.c:498-502), so the ISR must behave correctly when the line
 * is shared: read DBIC, and return FALSE when it holds none of our bits.
 *
 * DBIC lives at reg_base + IntrRegBase + 0xC50 (plx_hw.c:743-751), where
 * IntrRegBase is 0x10 only on the link side.  The ISR does nothing except
 * acknowledge, bump a counter and wake a DPC; the user-mode engine owns the
 * actual protocol.
 *
 * No lock is taken here: StateLock is a wait lock and cannot be acquired at
 * DIRQL.  What makes that safe is ordering instead - ReleaseHardware deletes
 * the interrupt object *before* it unmaps BAR0 or BAR2, and WdfObjectDelete
 * on an interrupt object does not return until any in-flight ISR and DPC
 * have completed.  Every path that clears Bar0 therefore runs with no ISR
 * left to observe it, and the Removing check below is a second line of
 * defence rather than the primary guard.
 *
 * License: GPL-2.0-only
 */
#include "Device.h"

BOOLEAN
VcawfEvtInterruptIsr(
    _In_ WDFINTERRUPT Interrupt,
    _In_ ULONG        MessageID
    )
{
    WDFDEVICE device = WdfInterruptGetDevice(Interrupt);
    PVCAWF_DEVICE_CONTEXT ctx = VcawfGetDeviceContext(device);
    ULONG dbicOffset;
    ULONG status;

    UNREFERENCED_PARAMETER(MessageID);

    /*
     * A function whose BAR0 does not reach this offset decodes no doorbell
     * register there; reading it would walk off the mapping (0x50 path).
     */
    dbicOffset = ctx->RegBase + ctx->IntrRegBase + VCA_PLX_DBIC;
    if (ctx->Removing ||
        !VcawfBar0Fits(ctx, dbicOffset, sizeof(ULONG))) {
        return FALSE;
    }

    status = READ_REGISTER_ULONG((PULONG)VcawfIntrReg(ctx, VCA_PLX_DBIC));
    if (status == 0) {
        return FALSE;
    }

    /* Write back the pending bits to acknowledge them. */
    WRITE_REGISTER_ULONG((PULONG)VcawfIntrReg(ctx, VCA_PLX_DBIC), status);

    InterlockedIncrement(&ctx->IrqCount);
    WdfInterruptQueueDpcForIsr(Interrupt);
    return TRUE;
}

VOID
VcawfEvtInterruptDpc(
    _In_ WDFINTERRUPT Interrupt,
    _In_ WDFOBJECT    AssociatedObject
    )
{
    WDFDEVICE device = WdfInterruptGetDevice(Interrupt);
    PVCAWF_DEVICE_CONTEXT ctx = VcawfGetDeviceContext(device);

    UNREFERENCED_PARAMETER(AssociatedObject);

    KeSetEvent(&ctx->IrqEvent, IO_NO_INCREMENT, FALSE);
}
