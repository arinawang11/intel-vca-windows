/*
 * VCA 2 hardware constants.
 *
 * Every value here is copied from the GPL-2.0 Linux driver shipped with
 * VCA Software 2.3.26.  Line references point at the original file so the
 * port can be audited against its source.
 *
 *   plx_hw.h   : <repo>\src\modsrc\vca\plx87xx\plx_hw.h
 *   plx_hw.c   : <repo>\src\modsrc\vca\plx87xx\plx_hw.c
 *   plx_main.c : <repo>\src\modsrc\vca\plx87xx\plx_main.c
 */
#pragma once

#include "Public.h"

/* --- PCI IDs (plx_hw.h:25-39) ------------------------------------------- */
#define VCA_PCI_VENDOR_INTEL            0x8086
#define VCA_PCI_VENDOR_PLX              0x10B5

#define VCA_PCI_BRIDGE_ID               0x2950
#define VCA_PCI_DMA_ID                  0x2952   /* separate PCI function, BAR0 8K */
#define VCA_PCI_CARD_UPSTREAM_ID        0x2953
#define VCA_PCI_NODE0_ID                0x2954
#define VCA_PCI_NODE1_ID                0x2955
#define VCA_PCI_NODE2_ID                0x2956
#define VCA_PCI_NODE3_ID                0x2957   /* not populated on VCA2 */
#define VCA_PCI_CPU0_UPSTREAM_ID        0x2958
#define VCA_PCI_CPU1_UPSTREAM_ID        0x2959
#define VCA_PCI_CPU2_UPSTREAM_ID        0x295A

#define VCA_PCI_PLX_87A0                0x87A0
#define VCA_PCI_PLX_87A1                0x87A1
#define VCA_PCI_PLX_87B0                0x87B0
#define VCA_PCI_PLX_87B1                0x87B1
#define VCA_PCI_PLX_8749                0x8749   /* host-side switch upstream */
#define VCA_PCI_PLX_8717                0x8717   /* second-level switch */
#define VCA_PCI_PLX_87D0                0x87D0   /* DMA function, PLX-branded */
#define VCA_PCI_PLX_87E0                0x87E0

/* --- Config space (plx_hw.h:61) ---------------------------------------- */
/* DWORD at 0xC8C: bit31 = link_side, bit0 = port_id (plx_hw.c:393-400). */
#define VCA_PLX_PORT_ID_REG             0xC8C

/* --- MMIO registers, absolute inside BAR0 (plx_hw.h:60-71) ------------- */
#define VCA_PLX_SPAD0                   0xC6C
/* LBP scratchpad register count: indices 0..7 (plx_lbp_ifc.h:26-34). */
#define VCA_PLX_SPAD_COUNT              8
#define VCA_PLX_DBIS                    0xC4C
#define VCA_PLX_DBIC                    0xC50
#define VCA_PLX_DBIMS                   0xC54
#define VCA_PLX_DBIMC                   0xC58
#define VCA_PLX_A_LUT_CONTROL           0xC94

/* --- A-LUT (plx_hw.h:146-160, plx_hw.c:244-330, 537-600) ---------------
 * Translates an address the far side supplies into an aperture offset.  The
 * host side needs it on every mapping: plx_hw.h:54-55 defines BOTH
 * VCA_ALUT_CARD_SIDE and VCA_ALUT_HOST_SIDE, so link_side 0 also gets
 * a_lut = true (plx_hw.c:403-418) and plx_ioremap() programs an entry before
 * touching the aperture (plx_hw.c:856-877).  Without it BAR2 resolves
 * nothing and node DRAM is unreachable.
 *
 * Enabling the tables without programming them is worse than leaving them
 * off, so the two are always written together.
 */
#define VCA_PLX_A_LUT_ENABLE            (0x1u << 28 | 0x1u << 31)
/*
 * Entries 0..127 live at the array base; entry 128 starts a second array
 * one page higher (PLX_A_LUT_ARRAY_OFFSET).  Do not confuse this with the
 * 0x400/0x800 below: those separate the three subarrays *within* an entry.
 */
#define VCA_PLX_A_LUT_SECOND_ARRAY      0x1000
/* Each entry is three dwords in three parallel subarrays. */
#define VCA_PLX_A_LUT_LOWER_OFF         0x0
#define VCA_PLX_A_LUT_UPPER_OFF         0x400
#define VCA_PLX_A_LUT_PERM_OFF          0x800
#define VCA_PLX_A_LUT_PERM_RW           0x3u    /* read enable | write enable */
/* Entries per subarray; index >= this lands in the second subarray. */
#define VCA_PLX_A_LUT_MAX_ARRAY         128
/* Total entry slots -- 256, split over the two subarrays by offset. */
#define VCA_PLX_A_LUT_MAX_ENTRY         256

/* Per-port register window starts here (plx_hw.c:330-333). */
#define VCA_PLX_REG_BASE(link_side, port_id) \
    (0x3E000u - ((port_id) * 0x2000u) + ((link_side) * 0x1000u))

/*
 * Size of one port register window.  Every register this driver touches
 * relative to reg_base (SPAD 0xC6C .. RID LUT 0xDB8) lies inside it.
 * Functions whose BAR0 is shorter than reg_base + this window decode no port
 * registers at all - the 8086:2952 DMA function has an 8 KB BAR0 - so a
 * read through them would walk off the end of the mapping and bugcheck.
 */
#define VCA_PLX_PORT_WIN_LEN            0x1000u

/*
 * A-LUT array base per port (plx_hw.c:458-469): two NTBs split the host
 * aperture into port 0 and port 1, so each port owns its own array.
 */
#define VCA_PLX_A_LUT_ARRAY_BASE(link_side, port_id) \
    ((link_side) ? (((port_id) == 0) ? 0x39000u : 0x3B000u) \
                 : (((port_id) == 0) ? 0x38000u : 0x3A000u))

/*
 * Doorbell registers exist in two windows.  Linux gives the +0x10 offset to
 * intr_reg_base only when link_side is set (plx_hw.c:426-430); the host-side
 * function reads DBIC at reg_base + 0, while writes aimed at the node go to
 * reg_base + 0x10 (plx_hw.c:729-751).
 */
#define VCA_PLX_INTR_REG_BASE           0x10

/* --- RID LUT (plx_hw.h:73-82, plx_hw.c:126-133, 207-242) ---------------
 * Translates the Requester ID of NTB traffic into one the host accepts.
 * Without it the switch drops every outbound BAR2 request and the aperture
 * reads back as all-ones (PCIe Unsupported Request), so node DRAM is
 * unreachable no matter what the A-LUT holds.  Linux programs this in
 * plx_hw_init(); nothing else re-establishes it, so it must run at every
 * PrepareHardware.
 *
 * Layout: reg_base + 0xDB4 for the NT entry, +0xDB8 for the DMA function.
 */
#define VCA_PLX_RID_LUT_NT              0xDB4
#define VCA_PLX_RID_LUT_DMA             0xDB8

/*
 * rid = (root_port_bus << 24) | ((root_port_dev & 0xF) << 19)
 *     | (root_complex_bus << 8) | ((root_complex_dev & 0xF) << 3) | ENABLE
 * ENABLE is bit16 | bit0 (PLX_RID_LUT_ENABLE); the DMA table uses bit0 only.
 */
#define VCA_PLX_RID_LUT_ENABLE          0x00010001u
#define VCA_PLX_RID_LUT_ENABLE_DMA      0x00000001u

/* --- Device page (plx_main.c:114-154, vca_dev_common.h:119-149) --------
 * The host allocates one page, fills in the bootparam and publishes the
 * address through SPAD[0]/SPAD[1]; the node firmware reads it from there.
 * If the address is left at zero the node has nowhere to report to, so the
 * LBP handshake never starts.
 */
#define VCA_DP_SIZE                     4096
#define VCA_DP_MAGIC                    0xC0011DEA
#define VCA_DP_PROTOCOL_VERSION         0x6

typedef struct _VCA_BOOTPARAM {
    ULONG       Magic;                  /* +0   __le32, VCA_DP_MAGIC */
    ULONG       VersionHost;            /* +4 */
    ULONG       VersionCard;            /* +8   written by the node */
    ULONGLONG   TestFlagsEvents;        /* +16 */
    ULONGLONG   Reserved[3];            /* +24 */
    CHAR        H2cConfigDb;            /* +48  -1 until a vop is added */
    UCHAR       NodeId;                 /* +49 */
    UCHAR       H2cScifDb;              /* +50 */
    UCHAR       C2hScifDb;              /* +51 */
    ULONGLONG   ScifHostDmaAddr;        /* +56 */
    ULONGLONG   ScifCardDmaAddr;        /* +64 */
    ULONGLONG   NetConfigDmaAddr;       /* +72 */
    ULONG       NetConfigSize;          /* +80 */
    ULONGLONG   SysConfigDmaAddr;       /* +88 */
    ULONG       SysConfigSize;          /* +96 */
    ULONGLONG   CardCsaMemDmaAddr;      /* +104 */
    ULONG       CardCsaMemSize;         /* +112 */
    CHAR        H2cCsaMemDb;            /* +116 -1 */
    UCHAR       CsaCommand;             /* +117 */
    UCHAR       CsaFinished;            /* +118 */
    ULONGLONG   TestHostDmaAddr;        /* +120 */
    ULONGLONG   TestCardDmaAddr;        /* +128 */
    UCHAR       OsType;                 /* +136 */
    ULONGLONG   BlockioDp;              /* +144 */
    ULONG       BlockioFtbDb;           /* +152 */
    UCHAR       MacAddr[6];             /* +156 */
    ULONGLONG   NetConfigWindowsDmaAddr;/* +168 */
    ULONG       NetConfigWindowsSize;   /* +176 */
} VCA_BOOTPARAM, *PVCA_BOOTPARAM;

/*
 * The node reads this structure straight out of DMA memory, so a single
 * misplaced field silently corrupts the boot instead of failing visibly.
 * Pin the layout the C compiler produced against the offsets computed from
 * struct vca_bootparam (vca_dev_common.h:119-149).
 */
typedef char VcawfBootparamSizeCheck[
    (sizeof(VCA_BOOTPARAM) == 184) ? 1 : -1];
typedef char VcawfBootparamMagicCheck[
    (FIELD_OFFSET(VCA_BOOTPARAM, Magic) == 0) ? 1 : -1];
typedef char VcawfBootparamNodeIdCheck[
    (FIELD_OFFSET(VCA_BOOTPARAM, NodeId) == 49) ? 1 : -1];
typedef char VcawfBootparamH2cCsaDbCheck[
    (FIELD_OFFSET(VCA_BOOTPARAM, H2cCsaMemDb) == 116) ? 1 : -1];
typedef char VcawfBootparamTestHostCheck[
    (FIELD_OFFSET(VCA_BOOTPARAM, TestHostDmaAddr) == 120) ? 1 : -1];
typedef char VcawfBootparamOsTypeCheck[
    (FIELD_OFFSET(VCA_BOOTPARAM, OsType) == 136) ? 1 : -1];
typedef char VcawfBootparamBlockioFtbDbCheck[
    (FIELD_OFFSET(VCA_BOOTPARAM, BlockioFtbDb) == 152) ? 1 : -1];
typedef char VcawfBootparamMacAddrCheck[
    (FIELD_OFFSET(VCA_BOOTPARAM, MacAddr) == 156) ? 1 : -1];

/* --- GPIO block (plx_hw.c:34, plx_hw.h:93-116) -------------------------
 * Absolute offset in BAR0 of the card upstream function.  All bits are
 * active low: the driver clears the bit, waits, then sets it again.
 */
#define VCA_PLX_GPIO_REG                0x624

#define VCA_PLX_VV_CPU0_RESET_BIT       (1u << 1)
#define VCA_PLX_VV_CPU1_RESET_BIT       (1u << 2)
#define VCA_PLX_VV_CPU2_RESET_BIT       (1u << 3)
#define VCA_PLX_MV_CPU0_RESET_BIT       (1u << 2)
#define VCA_PLX_MV_CPU1_RESET_BIT       (1u << 1)
#define VCA_PLX_MV_CPU2_RESET_BIT       (1u << 3)

#define VCA_PLX_CPU0_POWER_BIT          (1u << 9)
#define VCA_PLX_CPU1_POWER_BIT          (1u << 10)
#define VCA_PLX_CPU2_POWER_BIT          (1u << 8)

#define VCA_PLX_CARD_RESET_BIT          (1u << 7)
#define VCA_PLX_M2_RESET_BIT            (1u << 0)

#define VCA_PLX_GOLD_BIOS_UPDATE_BIT    (1u << 2)
#define VCA_PLX_BIOS_RCV_MODE_CPU0_BIT  (1u << 4)
#define VCA_PLX_BIOS_RCV_MODE_CPU2_BIT  (1u << 5)   /* not a typo: CPU2 is bit 5 */
#define VCA_PLX_BIOS_RCV_MODE_CPU1_BIT  (1u << 6)   /* nor here: CPU1 is bit 6 */

/*
 * VCA Gen2 does not have GPIO defaults programmed in the card EEPROM, so the
 * driver has to install them at start-up or the nodes stay in reset
 * (plx_hw.h:110-117, plx_hw.c:1035-1054).
 */
#define VCA_PLX_MV_DEF_GPIO_VAL (VCA_PLX_MV_CPU0_RESET_BIT |   \
                                 VCA_PLX_MV_CPU1_RESET_BIT |   \
                                 VCA_PLX_MV_CPU2_RESET_BIT |   \
                                 VCA_PLX_CPU0_POWER_BIT |      \
                                 VCA_PLX_CPU1_POWER_BIT |      \
                                 VCA_PLX_CPU2_POWER_BIT |      \
                                 VCA_PLX_BIOS_RCV_MODE_CPU0_BIT | \
                                 VCA_PLX_BIOS_RCV_MODE_CPU1_BIT | \
                                 VCA_PLX_BIOS_RCV_MODE_CPU2_BIT | \
                                 VCA_PLX_M2_RESET_BIT |        \
                                 VCA_PLX_CARD_RESET_BIT)

/* --- Timing, in milliseconds (plx_hw.c:36-40, plx_device.h:226) -------- */
#define VCA_RESET_PULSE_MS              24      /* 16 + MARGIN_TIME */
#define VCA_POWER_OFF_HOLD_MS           5208    /* 5200 + MARGIN_TIME */
#define VCA_POWER_OFF_PULSE_MS          208     /* 200 + MARGIN_TIME */
#define VCA_GPIO_DEF_WAIT_MS            508     /* 500 + MARGIN_TIME */
#define VCA_RESET_GRACE_MS              2000
#define VCA_RESET_SETTLE_MS             100     /* plx_hw.c:1115 */

/* --- Card generation (plx_main.c:73-76, 509-520) -----------------------
 * VCA_CARD_VV / VCA_CARD_MV live in Public.h because user mode needs them
 * for VCA_NODE_OP_IN.CardType.
 */
#define VCA_SUBSYS_VV_POC               0x1000
#define VCA_SUBSYS_VV_FAB1              0x1001
#define VCA_SUBSYS_VV_FAB2              0x1002
#define VCA_SUBSYS_MV_FAB1              0x1004

static __inline ULONG
VcaCardTypeFromSubsystemId(_In_ ULONG SubsystemId)
{
    switch (SubsystemId) {
    case VCA_SUBSYS_VV_POC:
    case VCA_SUBSYS_VV_FAB1:
    case VCA_SUBSYS_VV_FAB2:
        return VCA_CARD_VV;
    case VCA_SUBSYS_MV_FAB1:
        return VCA_CARD_MV;
    default:
        return VCA_CARD_UNKNOWN;
    }
}

/* --- Device roles, derived from the PCI device ID ----------------------- */
static __inline VCA_DEVICE_ROLE
VcaRoleFromDeviceId(_In_ ULONG DeviceId, _Out_ PULONG NodeIndex)
{
    *NodeIndex = 0xFFFFFFFFu;

    switch (DeviceId) {
    case VCA_PCI_CARD_UPSTREAM_ID:
        return VcaRoleCardUpstream;
    /*
     * The PLX switch ports (0x8749 / 0x8717 / 0x87A0..0x87B1) are
     * PCI-to-PCI bridges and are deliberately absent from the INF: binding
     * a function driver to a bridge stops its downstream enumeration.  If
     * one ever does reach this driver, report it as a switch so the IOCTL
     * gate rejects it instead of treating it as a node.
     */
    case VCA_PCI_PLX_8749:
    case VCA_PCI_PLX_8717:
    case VCA_PCI_PLX_87A0:
    case VCA_PCI_PLX_87A1:
    case VCA_PCI_PLX_87B0:
    case VCA_PCI_PLX_87B1:
        return VcaRoleSwitchUpstream;
    case VCA_PCI_DMA_ID:
    case VCA_PCI_PLX_87D0:
    case VCA_PCI_PLX_87E0:
        return VcaRoleDma;
    case VCA_PCI_NODE0_ID: *NodeIndex = 0; return VcaRoleNodeEndpoint;
    case VCA_PCI_NODE1_ID: *NodeIndex = 1; return VcaRoleNodeEndpoint;
    case VCA_PCI_NODE2_ID: *NodeIndex = 2; return VcaRoleNodeEndpoint;
    case VCA_PCI_NODE3_ID: *NodeIndex = 3; return VcaRoleNodeEndpoint;
    case VCA_PCI_CPU0_UPSTREAM_ID: *NodeIndex = 0; return VcaRoleNodeUpstream;
    case VCA_PCI_CPU1_UPSTREAM_ID: *NodeIndex = 1; return VcaRoleNodeUpstream;
    case VCA_PCI_CPU2_UPSTREAM_ID: *NodeIndex = 2; return VcaRoleNodeUpstream;
    case VCA_PCI_BRIDGE_ID:
        return VcaRoleBridge;
    default:
        return VcaRoleUnknown;
    }
}

static __inline ULONG
VcaResetBitFromNode(_In_ ULONG NodeIndex, _In_ ULONG CardType)
{
    static const ULONG vv[3] = {
        VCA_PLX_VV_CPU0_RESET_BIT,
        VCA_PLX_VV_CPU1_RESET_BIT,
        VCA_PLX_VV_CPU2_RESET_BIT
    };
    static const ULONG mv[3] = {
        VCA_PLX_MV_CPU0_RESET_BIT,
        VCA_PLX_MV_CPU1_RESET_BIT,
        VCA_PLX_MV_CPU2_RESET_BIT
    };

    if (NodeIndex > 2) {
        return 0;
    }
    return (CardType == VCA_CARD_MV) ? mv[NodeIndex] : vv[NodeIndex];
}

static __inline ULONG
VcaPowerButtonBitFromNode(_In_ ULONG NodeIndex)
{
    static const ULONG bits[3] = {
        VCA_PLX_CPU0_POWER_BIT,
        VCA_PLX_CPU1_POWER_BIT,
        VCA_PLX_CPU2_POWER_BIT
    };

    return (NodeIndex > 2) ? 0 : bits[NodeIndex];
}
