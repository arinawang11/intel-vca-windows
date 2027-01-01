/*
 * vcawf public ABI - shared by the kernel driver and user-mode engine.
 *
 * License: GPL-2.0-only (this file is derived from the Intel VCA software
 * stack, which is GPL-2.0).
 */
#pragma once

#ifdef _KERNEL_MODE
#include <wdm.h>
#else
#include <windows.h>
#include <winioctl.h>
#endif

#define VCAWF_ABI_VERSION           9
#define VCAWF_DEVICE_TYPE           0x8A31

/*
 * Card generation.  VCA1 = ValleyVista (VV), VCA2 = MonteVista (MV).
 * The two use different GPIO bit orders for node reset (plx_hw.c:44-52),
 * so the caller must not guess.  The driver derives this from the PCI
 * subsystem ID (plx_main.c:509-520, 73-76) and reports it in VCA_DEV_INFO.
 */
#define VCA_CARD_VV                 0
#define VCA_CARD_MV                 1
#define VCA_CARD_UNKNOWN            0xFFFFFFFFu
#define VCA_CARD_AUTO               0xFFFFFFFFu

/* Role of one PCI function, reported by IOCTL_VCA_GET_INFO. */
typedef enum _VCA_DEVICE_ROLE {
    VcaRoleUnknown = 0,
    VcaRoleCardUpstream,    /* 0x2953 - Intel-branded card upstream */
    VcaRoleSwitchUpstream,  /* 10B5:8749 / 8717 - PLX-branded switch port */
    VcaRoleNodeEndpoint,    /* 0x2954..0x2956 - Xeon E3 node function */
    VcaRoleNodeUpstream,    /* 0x2958..0x295A - switch port facing a node */
    VcaRoleDma,             /* 0x2952 / 10B5:87D0 / 87E0 - BAR0 only 8K */
    VcaRoleBridge           /* 0x2950 */
} VCA_DEVICE_ROLE;

/*
 * The GPIO block at BAR0+0x624 is global to the card.  Every node endpoint
 * decodes the same 8K window (all four report BAR0 len 0x2000 on the bench
 * card), which is why Linux drives it through plx_contexts[card][0] - the
 * CPU0 endpoint - and not through the upstream port (plx_main.c:1016-1024,
 * plx_hw.c:1035-1054).  A DMA function must never be used: its BAR0 is a
 * different 8K register file and 0x624 means something else there.
 */
static __inline BOOLEAN
VcaRoleCanDriveGpio(_In_ VCA_DEVICE_ROLE Role)
{
    return (Role == VcaRoleCardUpstream ||
            Role == VcaRoleSwitchUpstream ||
            Role == VcaRoleNodeUpstream ||
            Role == VcaRoleNodeEndpoint);
}

/*
 * Device interface class published by the driver.
 * {7c4f2b18-6a3e-4d7f-9b52-1e8c0d5a4f21}
 *
 * The kernel side takes an extern reference; Driver.c holds the one
 * definition.  User-mode callers get a private copy so they do not need
 * initguid.h or a separate .c file.
 */
#ifdef _KERNEL_MODE
extern const GUID GUID_DEVINTERFACE_VCAWF;
#else
static const GUID GUID_DEVINTERFACE_VCAWF = {
    0x7c4f2b18, 0x6a3e, 0x4d7f,
    { 0x9b, 0x52, 0x1e, 0x8c, 0x0d, 0x5a, 0x4f, 0x21 }
};
#endif

/* CTL_CODE arithmetics are int-typed; cast so /W4 C4245 stays quiet. */
#ifdef _KERNEL_MODE
#define VCAWF_CTL_TYPE ULONG
#else
#define VCAWF_CTL_TYPE DWORD
#endif
#define VCAWF_CTL_BASE(cmd) \
    ((VCAWF_CTL_TYPE)CTL_CODE(VCAWF_DEVICE_TYPE, (cmd), METHOD_BUFFERED, FILE_ANY_ACCESS))

#define IOCTL_VCA_GET_INFO          VCAWF_CTL_BASE(0x800)
#define IOCTL_VCA_MAP_BAR           VCAWF_CTL_BASE(0x801)
#define IOCTL_VCA_ALLOC_DMA         VCAWF_CTL_BASE(0x802)
#define IOCTL_VCA_FREE_DMA          VCAWF_CTL_BASE(0x803)
#define IOCTL_VCA_WAIT_IRQ          VCAWF_CTL_BASE(0x804)
#define IOCTL_VCA_RESET_NODE        VCAWF_CTL_BASE(0x805)
#define IOCTL_VCA_POWER_BUTTON      VCAWF_CTL_BASE(0x806)
#define IOCTL_VCA_READ_SPAD         VCAWF_CTL_BASE(0x807)
#define IOCTL_VCA_WRITE_REG         VCAWF_CTL_BASE(0x808)
#define IOCTL_VCA_INIT_GPIO         VCAWF_CTL_BASE(0x809)
#define IOCTL_VCA_WRITE_SPAD        VCAWF_CTL_BASE(0x80A)
#define IOCTL_VCA_GPIO_LINE         VCAWF_CTL_BASE(0x80B)
#define IOCTL_VCA_ALUT              VCAWF_CTL_BASE(0x80C)
#define IOCTL_VCA_RID_LUT           VCAWF_CTL_BASE(0x80D)
#define IOCTL_VCA_DP_READ           VCAWF_CTL_BASE(0x80E)
#define IOCTL_VCA_DP_WRITE          VCAWF_CTL_BASE(0x80F)
#define IOCTL_VCA_DP_MAP            VCAWF_CTL_BASE(0x810)

/* GET_INFO -------------------------------------------------------------- */

typedef struct _VCA_DEV_INFO {
    ULONG AbiVersion;       /* in: VCAWF_ABI_VERSION, out: driver version */
    ULONG Size;             /* in: sizeof(VCA_DEV_INFO) */
    ULONG VendorId;
    ULONG DeviceId;
    ULONG SubsystemId;
    ULONG LinkSide;         /* config 0xC8C bit31 */
    ULONG PortId;           /* config 0xC8C bit0 */
    ULONG RegBase;          /* derived per-port register base */
    ULONG IntrRegBase;      /* 0x10 on link side, 0 on host side */
    ULONG PeerIntrRegBase;  /* window used when sending doorbells to the peer */
    ULONG NodeIndex;        /* 0..2, or 0xFFFFFFFF */
    ULONG CardType;         /* VCA_CARD_VV / VCA_CARD_MV / VCA_CARD_UNKNOWN */
    ULONG Role;             /* VCA_DEVICE_ROLE */
    ULONG Bar0Length;       /* BAR0: PLX MMIO, registers */
    ULONG Bar2Length;       /* BAR2: aperture used by the A-LUT window */
    ULONGLONG Bar0Physical;
    ULONGLONG Bar2Physical;
    ULONG GpioValue;        /* live BAR0+0x624 read; 0 when not reachable */
    ULONG DpLength;         /* device page size, 0 when not published */
    ULONGLONG DpLogicalAddress; /* what SPAD[0]/[1] carry */
    ULONG DpNodeId;         /* value placed in bootparam.node_id */
    ULONG DpStage;          /* 0 ok, 1 common-buffer, 2 enabler missing */
    LONG  DpStatus;         /* failing NTSTATUS when DpLength == 0 */
    ULONG CommandRegister;  /* config 0x04; bit 2 = bus master */
} VCA_DEV_INFO, *PVCA_DEV_INFO;

/* MAP_BAR --------------------------------------------------------------- */

typedef struct _VCA_MAP_BAR_IN {
    ULONG BarIndex;         /* 0 or 2 */
    ULONG Reserved;
} VCA_MAP_BAR_IN, *PVCA_MAP_BAR_IN;

typedef struct _VCA_MAP_BAR_OUT {
    ULONGLONG UserVa;
    ULONG Length;
    ULONG Reserved;
} VCA_MAP_BAR_OUT, *PVCA_MAP_BAR_OUT;

/* ALLOC_DMA ------------------------------------------------------------- */

/* The allocation is physically contiguous and shared with the caller.
 * LogicalAddress is what the PLX DMA engine must be programmed with.
 */
typedef struct _VCA_ALLOC_DMA_IN {
    ULONG Size;
    ULONG Reserved;
} VCA_ALLOC_DMA_IN, *PVCA_ALLOC_DMA_IN;

typedef struct _VCA_ALLOC_DMA_OUT {
    ULONG Handle;
    ULONG Length;
    ULONGLONG UserVa;
    ULONGLONG LogicalAddress;
} VCA_ALLOC_DMA_OUT, *PVCA_ALLOC_DMA_OUT;

typedef struct _VCA_FREE_DMA_IN {
    ULONG Handle;
    ULONG Reserved;
} VCA_FREE_DMA_IN, *PVCA_FREE_DMA_IN;

/* WAIT_IRQ -------------------------------------------------------------- */

typedef struct _VCA_WAIT_IRQ_IN {
    ULONG TimeoutMs;
    ULONG Reserved;
} VCA_WAIT_IRQ_IN, *PVCA_WAIT_IRQ_IN;

typedef struct _VCA_WAIT_IRQ_OUT {
    ULONG InterruptCount;   /* cumulative since driver load */
    ULONG Waited;           /* 1 = an interrupt was observed */
} VCA_WAIT_IRQ_OUT, *PVCA_WAIT_IRQ_OUT;

/* RESET_NODE / POWER_BUTTON --------------------------------------------- */

typedef struct _VCA_NODE_OP_IN {
    ULONG NodeIndex;        /* 0..2 */
    ULONG CardType;         /* RESET_NODE: VCA_CARD_AUTO = use detected type */
    ULONG HoldMs;           /* POWER_BUTTON: 0 = short press, >=5000 = forced off */
    ULONG Reserved;
} VCA_NODE_OP_IN, *PVCA_NODE_OP_IN;

/* READ_SPAD ------------------------------------------------------------- */

typedef struct _VCA_READ_SPAD_IN {
    ULONG Index;            /* SPAD index, PLX_SPAD0 + Index*4 */
    ULONG Reserved;
} VCA_READ_SPAD_IN, *PVCA_READ_SPAD_IN;

typedef struct _VCA_READ_SPAD_OUT {
    ULONG Value;
    ULONG Reserved;
} VCA_READ_SPAD_OUT, *PVCA_READ_SPAD_OUT;

/*
 * WRITE_SPAD is the mirror of READ_SPAD and the counterpart of Linux
 * plx_write_spad() (plx_hw.c:713).  LBP is host-driven: the node BIOS parks
 * at i7_DOWN until the host publishes E5_READY, so without this call a node
 * can never leave POST (plx_lbp.c:334-341).
 */
typedef struct _VCA_WRITE_SPAD_IN {
    ULONG Index;            /* 0..VCA_PLX_SPAD_COUNT-1 */
    ULONG Value;
} VCA_WRITE_SPAD_IN, *PVCA_WRITE_SPAD_IN;

/* INIT_GPIO ------------------------------------------------------------- */

/*
 * VCA Gen2 has no GPIO defaults in its EEPROM, so until the driver installs
 * them the nodes sit in reset and never enumerate.  Calling this more than
 * once is harmless: the block is only written when CARD_RESET reads back low
 * (plx_hw.c:1044-1049), exactly as Linux does.
 */
typedef struct _VCA_INIT_GPIO_OUT {
    ULONG Before;           /* GPIO value read on entry */
    ULONG After;            /* GPIO value read after the write settled */
    ULONG Written;          /* 1 = the defaults were installed this call */
    ULONG Waited;           /* 1 = the 508 ms settle delay was taken */
} VCA_INIT_GPIO_OUT, *PVCA_INIT_GPIO_OUT;

/* GPIO_LINE ------------------------------------------------------------- */

/*
 * Set or clear one named GPIO line.  This is the counterpart of Linux's
 * plx_turn_rcv_mode() (plx_hw.c:1211-1226), which is what "golden BIOS"
 * mode is built from: clearing a node's BIOS_RCV_MODE bit makes the node
 * boot the recovery image on its next power-on, setting it selects the
 * user image.  Vendor users select this through `vcactl golden-BIOS
 * on/off` (vcactrl.cpp:2592-2621).
 *
 * Only the lines this driver already owns are accepted; the switch GPIO
 * block holds many unrelated bits and an unchecked index would let user
 * mode rewire the card.
 */
#define VCA_GPIO_BIOS_RCV_MODE      0x1u    /* per-node recovery selector */
#define VCA_GPIO_CARD_RESET         0x2u    /* card-wide reset release   */

typedef struct _VCA_GPIO_LINE_IN {
    ULONG Line;             /* VCA_GPIO_* */
    ULONG NodeIndex;        /* 0..2, for VCA_GPIO_BIOS_RCV_MODE */
    ULONG Assert;           /* 1 = set the bit, 0 = clear it */
    ULONG Reserved;
} VCA_GPIO_LINE_IN, *PVCA_GPIO_LINE_IN;

typedef struct _VCA_GPIO_LINE_OUT {
    ULONG Before;
    ULONG After;
} VCA_GPIO_LINE_OUT, *PVCA_GPIO_LINE_OUT;

/* ALUT ------------------------------------------------------------------ */

/*
 * A-LUT is what makes cross-side DRAM reachable, and the block-io boot path
 * cannot work without it: plx_lbp_boot_blkdisk() enables the *peer* table
 * before it hands BOOT_BLOCK_IO to the node (plx_lbp.c:700-702).  The
 * addresses a caller passes here are the far side's own physical addresses,
 * exactly what plx_ioremap() takes.
 *
 * Op values map onto the four entry points in Alut.c; Peer selects the far
 * side's table (the block-io case) instead of this function's own.
 */
#define VCA_ALUT_OP_ENABLE          0u  /* enable/disable translation       */
#define VCA_ALUT_OP_PROGRAM         1u  /* write one entry                  */
#define VCA_ALUT_OP_RETIRE          2u  /* clear one entry                  */
#define VCA_ALUT_OP_READ            3u  /* read back one entry + control    */

#define VCA_ALUT_FLAG_PEER          0x1u

typedef struct _VCA_ALUT_IN {
    ULONG Op;               /* VCA_ALUT_OP_* */
    ULONG Flags;            /* VCA_ALUT_FLAG_PEER */
    ULONG SegmentIndex;     /* 0..127 */
    ULONG Enable;           /* OP_ENABLE: 0 or 1 */
    ULONGLONG Address;      /* OP_PROGRAM: far-side physical address */
} VCA_ALUT_IN, *PVCA_ALUT_IN;

typedef struct _VCA_ALUT_OUT {
    ULONG Lower;            /* entry +0x000 */
    ULONG Upper;            /* entry +0x400 */
    ULONG Permission;       /* entry +0x800 */
    ULONG Control;          /* PLX_A_LUT_CONTROL of the selected table */
    ULONG SegmentSize;      /* aperture_len / 128 */
    ULONG Reserved;
} VCA_ALUT_OUT, *PVCA_ALUT_OUT;

/* RID_LUT --------------------------------------------------------------- */

/*
 * The RID LUT gatekeeps NTB traffic by Requester ID.  Until it is programmed
 * the switch drops every outbound BAR2 request, so the aperture reads back as
 * all-ones and no node DRAM is reachable - the A-LUT entries are irrelevant
 * while that is true.  Linux does this in plx_hw_init()
 * (plx_hw.c:207-242, 472-476); this IOCTL is the equivalent entry point.
 *
 * Value layout, confirmed by probing a live card:
 *   bit[31:24] root port bus number   (mandatory, exact match)
 *   bit[19:16] root port device number
 *   bit[15:8]  root complex bus number (0 on most x86 hosts)
 *   bit[3:0]   root complex device number
 *   bit[16]    enable for the NT table
 *   bit[0]     enable
 * A bus value of 0 in bit[31:24] does not decode at all, so the caller must
 * supply the real root port bus.
 */
typedef struct _VCA_RID_LUT_IN {
    ULONG Op;               /* VCA_RID_LUT_OP_* */
    ULONG Value;            /* OP_WRITE: the encoded dword */
} VCA_RID_LUT_IN, *PVCA_RID_LUT_IN;

typedef struct _VCA_RID_LUT_OUT {
    ULONG Nt;               /* reg_base + 0xDB4 */
    ULONG Dma;              /* reg_base + 0xDB8 */
} VCA_RID_LUT_OUT, *PVCA_RID_LUT_OUT;

#define VCA_RID_LUT_OP_READ     0u
#define VCA_RID_LUT_OP_WRITE    1u

/* WRITE_REG (debug build only) ------------------------------------------ */

typedef struct _VCA_WRITE_REG_IN {
    ULONG Offset;           /* relative to BAR0 */
    ULONG Value;
} VCA_WRITE_REG_IN, *PVCA_WRITE_REG_IN;

/* DP_READ --------------------------------------------------------------- */

/*
 * Read the bootparam our own device page carries.  The node's blockio
 * frontend publishes the address of ITS device page here
 * (bootparam->blockio_dp, vca_dev_common.h:142) and rings BlockioFtbDb when
 * the page changes hands - at boot the BIOS frontend owns it, and when the
 * Linux vcablkfe driver loads it allocates a fresh page and republishes.
 * A backend that only watched the SPADs would miss the handoff.
 */
typedef struct _VCA_DP_READ_OUT {
    ULONGLONG BlockioDp;    /* bootparam->blockio_dp, 0 until published */
    ULONG BlockioFtbDb;     /* doorbell the frontend rings on changes */
    ULONG Magic;            /* bootparam magic, sanity check */
    ULONGLONG DpLogical;    /* our own DP physical address */
    ULONG DpLength;         /* size of the device page, as allocated */
    ULONG VersionCard;      /* written by the NODE once it maps this page */
} VCA_DP_READ_OUT, *PVCA_DP_READ_OUT;

/*
 * Write one field of the bootparam: Offset is relative to the DP start and
 * Size may be 1, 2, 4 or 8.  Lets user mode fill fields the real stack
 * writes from kernel space (net/sys config addresses, os_type, ...).
 */
typedef struct _VCA_DP_WRITE_IN {
    ULONG Offset;           /* byte offset into the bootparam */
    ULONG Size;             /* 1, 2, 4 or 8 */
    ULONGLONG Value;
} VCA_DP_WRITE_IN, *PVCA_DP_WRITE_IN;

/*
 * Map the whole device page into the caller's address space.
 *
 * DP_READ/DP_WRITE only reach the bootparam one field at a time, which is
 * enough to watch a node boot but not enough to drive VOP: offering a
 * virtio device means writing a complete VCA_DP_SLOT0_OFFSET-byte slot
 * (vqconfig entries, feature bitmaps, config space) and *reading back* what
 * the card published into the control block.  Doing that 4 bytes at a time
 * would be both slow and impossible to order correctly.
 *
 * The page is a WDF common buffer backed by real RAM, so it maps like
 * ALLOC_DMA does (MmCached, IsMmio FALSE).  It is cache-coherent with the
 * device: the node reads it through the PLX aperture, not through the CPU.
 * The mapping lives until the file object is closed.
 */
typedef struct _VCA_DP_MAP_OUT {
    ULONGLONG UserVa;
    ULONG Length;
    ULONGLONG LogicalAddress;   /* what SPAD[0]/[1] carry */
} VCA_DP_MAP_OUT, *PVCA_DP_MAP_OUT;
