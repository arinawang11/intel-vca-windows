/*
 * vca_net_io_real.h - vca_net_io backed by the real card, not by memcpy.
 *
 * vca_net_dev takes its transport through vca_net_io: a single `move`
 * primitive plus a doorbell.  The simulator fills that with memcpy; this
 * fills it with the BAR2 aperture, so the same protocol code that passes
 * netdev_test drives the node for real.
 *
 * Two things have to be true before `move` can work:
 *
 *   - BAR2 must be mapped into this process (IOCTL_VCA_MAP_BAR).  The window
 *     is the aperture the node's A-LUT translates, not node memory itself.
 *   - The 8 MiB segment that covers the target node address must be mapped by
 *     an A-LUT entry, and the window offset must be computed from the segment
 *     that entry was programmed into - not from the address.  Programming the
 *     entry is what vca_io_map_segment does; vca_io_move picks it up on demand.
 *
 * License: GPL-2.0-only
 */
#pragma once

#include <windows.h>

#include "vca_net_dev.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Slots this transport may claim.  Entry 0 carries the node device page and
 * vca_blkboot keeps its scratch pool in the last eight entries of the table;
 * because the table is 128 entries on a 2-NTB part and 256 on a 1-NTB one,
 * "the last eight" is a different index range on node2.  Starting at 16 and
 * stopping at 119 stays clear of the 2-NTB scratch pool, and on node2 it is
 * simply an earlier slice of a longer table, so one constant serves both.
 */
#define VCA_IO_ALUT_FIRST       16
#define VCA_IO_ALUT_LAST        119
#define VCA_IO_ALUT_SLOTS       (VCA_IO_ALUT_LAST - VCA_IO_ALUT_FIRST + 1)

typedef struct vca_io_seg {
    ULONG    Entry;             /* A-LUT entry, 0 = slot unused */
    uint64_t Base;              /* node physical address, segment aligned */
    ULONG    Stamp;             /* for round-robin eviction */
} vca_io_seg;

typedef struct vca_io_real {
    HANDLE   Device;
    ULONG    RegBase;
    ULONG    PortId;
    ULONG    IntrRegBase;
    ULONG    PeerIntrRegBase;   /* doorbells go here, not to IntrRegBase */
    ULONG    SegmentSize;
    volatile unsigned char *Bar2;
    ULONG    Bar2Len;

    /* The device page, mapped for this process by IOCTL_VCA_DP_MAP. */
    void    *Dp;
    ULONG    DpLen;
    uint64_t DpLogical;

    vca_io_seg Seg[VCA_IO_ALUT_SLOTS];
    ULONG    NextSlot;
    ULONG    Stamp;

    unsigned long long Moves;   /* instrumentation for the bring-up log */
    unsigned long long Bytes;
} vca_io_real;

/*
 * Open the driver, map BAR2 and read the geometry `move` needs.
 * Returns 0, or a Win32 error code.
 */
ULONG vca_io_open(vca_io_real *io, const wchar_t *device_filter);

/*
 * Map the device page into this process.  Returns 0, or a Win32 error code
 * (STATUS_DEVICE_NOT_READY surfaces as ERROR_* when the driver has not
 * published a DP because the node has not reached the LBP state machine).
 */
ULONG vca_io_map_dp(vca_io_real *io);

void vca_io_close(vca_io_real *io);

/*
 * Allocate node-visible memory (a driver common buffer).  The host ring and
 * kvec buffers must live in memory the node can address, so malloc will not
 * do: the node dereferences LogicalAddress, and only a common buffer has a
 * physical address that survives the aperture.
 *
 * Returns 0, or a Win32 error code.  Free with vca_io_free_dma.
 */
ULONG vca_io_alloc_dma(vca_io_real *io, ULONG size, void **user_va,
                       uint64_t *logical, ULONG *handle);

void vca_io_free_dma(vca_io_real *io, ULONG handle);

/*
 * Translate a node physical address into a host pointer inside the mapped
 * BAR2 aperture, programming an A-LUT entry for the covering segment if
 * needed.  Returns NULL when the address cannot be reached.
 *
 * This is the only way to touch memory the card owns.  The peer's kvec ring
 * is published as a node address in host_ctrl->kvec_buf_address, and the
 * host has to read the slot headers and write its receive kvecs into it, so
 * vca_net_dev needs a real pointer rather than the one-way `move` primitive.
 */
void *vca_io_node_ptr(vca_io_real *io, uint64_t node_addr, uint32_t len);

/*
 * The vca_net_io view of an open vca_io_real.  `out` and `io` must both stay
 * alive for as long as the device uses it.
 */
const vca_net_io *vca_io_as_net_io(vca_io_real *io, vca_net_io *out);

#ifdef __cplusplus
}
#endif
