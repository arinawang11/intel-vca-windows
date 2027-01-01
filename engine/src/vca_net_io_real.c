/*
 * vca_net_io_real.c - vca_net_io over the BAR2 aperture.
 *
 * The whole point of this file is that vca_net_dev does not change.  Its data
 * path asks for one thing: move `len` bytes between a host buffer and a node
 * physical address.  The simulator answers with memcpy; here the node address
 * has to be routed through an A-LUT entry first, because BAR2 is the aperture
 * the node sees through its translation table, not a window onto node RAM.
 *
 * Give a node address X, the byte at X is at
 *
 *     Bar2[ entry_of(X) * segment_size + (X & (segment_size - 1)) ]
 *
 * where entry_of(X) is the A-LUT entry programmed to X's segment base.  Both
 * halves matter: the offset is derived from the entry, so reusing an entry
 * for a different base silently redirects the pointer.  That mistake is
 * exactly what left node1 stuck at ext4 mount before (vca_blkboot kept a
 * cached pointer into an entry that had since been reprogrammed), so the
 * Mapping table below is keyed on the base and every move re-derives the
 * window rather than trusting a saved pointer.
 *
 * License: GPL-2.0-only
 */
#include <windows.h>
#include <setupapi.h>
#include <stdio.h>
#include <string.h>

#include "Public.h"
#include "vca_net_io_real.h"

/* Ask the driver for one A-LUT entry pointing at a node segment. */
static BOOL
program_entry(vca_io_real *io, ULONG entry, uint64_t base)
{
    VCA_ALUT_IN in;
    VCA_ALUT_OUT out;
    DWORD returned = 0;

    ZeroMemory(&in, sizeof(in));
    in.Op = VCA_ALUT_OP_PROGRAM;
    in.SegmentIndex = entry;
    in.Address = base;

    if (!DeviceIoControl(io->Device, IOCTL_VCA_ALUT, &in, sizeof(in),
                         &out, sizeof(out), &returned, NULL)) {
        return FALSE;
    }

    /*
     * Do not read success out of this response.  VcawfHandleAlut zeroes the
     * output buffer for every op other than OP_READ, so Permission here is
     * always 0 - checking it made this function return FALSE on every call
     * while the entry had in fact been programmed, which read as "BAR2 is
     * unusable" rather than "the verification is wrong".  Read the entry
     * back through OP_READ, the one op that fills the response.
     */
    ZeroMemory(&in, sizeof(in));
    in.Op = VCA_ALUT_OP_READ;
    in.SegmentIndex = entry;
    ZeroMemory(&out, sizeof(out));
    if (!DeviceIoControl(io->Device, IOCTL_VCA_ALUT, &in, sizeof(in),
                         &out, sizeof(out), &returned, NULL)) {
        return FALSE;
    }
    /* rw = read|write is what VcawfAlutProgram latches the entry with. */
    return out.Permission == 3u &&
           (((uint64_t)out.Upper << 32) | out.Lower) == base;
}

/* Find the segment slot already covering `base`, or claim one. */
static ULONG
map_base(vca_io_real *io, uint64_t base)
{
    int i;
    int free_slot = -1;
    int lru = 0;

    for (i = 0; i < VCA_IO_ALUT_SLOTS; i++) {
        if (io->Seg[i].Entry != 0 && io->Seg[i].Base == base) {
            io->Seg[i].Stamp = ++io->Stamp;
            return io->Seg[i].Entry;
        }
    }

    for (i = 0; i < VCA_IO_ALUT_SLOTS; i++) {
        if (io->Seg[i].Entry == 0) {
            free_slot = i;
            break;
        }
        if (io->Seg[i].Stamp < io->Seg[lru].Stamp) {
            lru = i;
        }
    }
    if (free_slot < 0) {
        free_slot = lru;
    }

    if (!program_entry(io, VCA_IO_ALUT_FIRST + (ULONG)free_slot, base)) {
        return 0;
    }
    io->Seg[free_slot].Entry = VCA_IO_ALUT_FIRST + (ULONG)free_slot;
    io->Seg[free_slot].Base = base;
    io->Seg[free_slot].Stamp = ++io->Stamp;
    return io->Seg[free_slot].Entry;
}

/* Translate a node address into a BAR2 pointer, or NULL. */
static volatile unsigned char *
window(vca_io_real *io, uint64_t addr)
{
    uint64_t mask = (uint64_t)io->SegmentSize - 1;
    uint64_t base = addr & ~mask;
    ULONG entry = map_base(io, base);
    uint64_t off;

    if (entry == 0) {
        return NULL;
    }
    off = (uint64_t)entry * io->SegmentSize + (addr & mask);
    if (off + 1 > io->Bar2Len) {
        return NULL;
    }
    return io->Bar2 + off;
}

/*
 * A chunk that straddles a segment boundary has to be split: the two halves
 * live in different A-LUT entries, and no single window spans both.
 */
static int
move_bytes(vca_io_real *io, uint64_t dst, uint64_t src, uint32_t len,
           int to_card)
{
    uint32_t done = 0;
    uint64_t mask = (uint64_t)io->SegmentSize - 1;

    while (done < len) {
        /*
         * The address that selects the A-LUT window is always the node side
         * of the move: dst when we are writing into node memory, src when we
         * are reading out of it.  Taking src in both cases sent every
         * host-to-node frame into node memory at the host buffer's address
         * instead of the buffer the node posted -- the move "succeeded", the
         * completion was reported, and the node's stack received nothing.
         */
        uint64_t addr = to_card ? (dst + done) : (src + done);
        uint64_t room = io->SegmentSize - (addr & mask);
        uint32_t chunk = (uint32_t)((len - done) < room ? (len - done) : room);
        volatile unsigned char *w = window(io, addr);

        if (w == NULL) {
            return -1;
        }
        if (to_card) {
            memcpy((void *)w, (const unsigned char *)(uintptr_t)src + done,
                   chunk);
        } else {
            memcpy((unsigned char *)(uintptr_t)dst + done, (const void *)w,
                   chunk);
        }
        done += chunk;
    }

    io->Moves++;
    io->Bytes += len;
    return 0;
}

/*
 * vca_net_dev only ever calls move() in one direction: `src` is a host
 * buffer it owns and `dst` is a node address reached through the aperture.
 * Both call sites confirm it - the frame copy (plan->dma_src is the host
 * frame, plan->dma_dst the node payload) and the offset byte store (a host
 * byte into plan->dst_head).  Received frames are read from the host common
 * buffer directly, using the pointer recorded at post time, so there is no
 * host-ward move to serve here: a posted buffer is host memory, and the
 * aperture does not reach it.
 */
static int
dispatch_move(void *ctx, uint64_t dst, uint64_t src, uint32_t len)
{
    return move_bytes((vca_io_real *)ctx, dst, src, len, 1);
}

static int
real_bell(void *ctx, int8_t db_id)
{
    vca_io_real *io = (vca_io_real *)ctx;
    VCA_WRITE_REG_IN in;

    if (db_id < 0) {
        return 0;
    }
    /*
     * Doorbells must land in the PEER's interrupt window.  On the host side
     * IntrRegBase is 0 and PeerIntrRegBase is 0x10 (Device.c:200-201), so
     * writing reg_base + 0xC4C would knock on our own door and the node
     * would never wake.  That distinction is invisible during the BIOS
     * phase, which polls instead, and fatal once the OS runs.
     */
    ZeroMemory(&in, sizeof(in));
    in.Offset = io->RegBase + io->PeerIntrRegBase + 0xC4C;
    in.Value = 1u << db_id;
    if (!DeviceIoControl(io->Device, IOCTL_VCA_WRITE_REG, &in, sizeof(in),
                         NULL, 0, NULL, NULL)) {
        return -1;
    }
    return 0;
}

void *
vca_io_node_ptr(vca_io_real *io, uint64_t node_addr, uint32_t len)
{
    uint64_t mask;
    uint64_t base;
    uint64_t off;
    ULONG entry;
    uint64_t window_off;

    if (io == NULL || io->Bar2 == NULL) {
        return NULL;
    }
    if (node_addr == 0 || len == 0) {
        return NULL;
    }

    mask = (uint64_t)io->SegmentSize - 1;
    base = node_addr & ~mask;

    /* A request that straddles a segment boundary cannot be served by one
     * window: the two halves would map through different A-LUT entries. */
    if (len > io->SegmentSize ||
        (node_addr & mask) + (uint64_t)len > io->SegmentSize) {
        return NULL;
    }

    entry = map_base(io, base);
    if (entry == 0) {
        return NULL;
    }
    off = (uint64_t)entry * io->SegmentSize + (node_addr & mask);
    window_off = off + (uint64_t)len;
    if (window_off > (uint64_t)io->Bar2Len) {
        return NULL;
    }
    return (void *)(io->Bar2 + off);
}

/*
 * Open the endpoint whose instance id contains `device_filter`, e.g.
 * L"DEV_2955&SUBSYS_1004".  With three nodes behind one driver, "open the
 * first interface" is not a meaningful default: it silently drives whichever
 * node enumerates first, and every AA- test then measures the wrong card.
 */
ULONG
vca_io_open(vca_io_real *io, const wchar_t *device_filter)
{
    VCA_DEV_INFO info;
    VCA_MAP_BAR_IN min;
    VCA_MAP_BAR_OUT mout;
    HDEVINFO set;
    DWORD index;
    DWORD returned = 0;

    ZeroMemory(io, sizeof(*io));
    io->Device = INVALID_HANDLE_VALUE;
    io->NextSlot = 0;

    set = SetupDiGetClassDevsW(&GUID_DEVINTERFACE_VCAWF, NULL, NULL,
                               DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (set == INVALID_HANDLE_VALUE) {
        return GetLastError();
    }

    for (index = 0; ; index++) {
        SP_DEVICE_INTERFACE_DATA ifc;
        SP_DEVICE_INTERFACE_DETAIL_DATA_W *detail;
        SP_DEVINFO_DATA dev;
        DWORD need = 0;
        wchar_t instance[512];

        ZeroMemory(&ifc, sizeof(ifc));
        ifc.cbSize = sizeof(ifc);
        if (!SetupDiEnumDeviceInterfaces(set, NULL, &GUID_DEVINTERFACE_VCAWF,
                                         index, &ifc)) {
            break;
        }
        SetupDiGetDeviceInterfaceDetailW(set, &ifc, NULL, 0, &need, NULL);
        if (need == 0) {
            continue;
        }
        detail = (SP_DEVICE_INTERFACE_DETAIL_DATA_W *)malloc(need);
        if (detail == NULL) {
            break;
        }
        detail->cbSize = sizeof(*detail);
        ZeroMemory(&dev, sizeof(dev));
        dev.cbSize = sizeof(dev);
        if (!SetupDiGetDeviceInterfaceDetailW(set, &ifc, detail, need, NULL,
                                              &dev)) {
            free(detail);
            continue;
        }
        instance[0] = L'\0';
        SetupDiGetDeviceInstanceIdW(set, &dev, instance,
                                    (DWORD)ARRAYSIZE(instance), NULL);
        if (device_filter != NULL &&
            wcsstr(instance, device_filter) == NULL) {
            free(detail);
            continue;
        }
        io->Device = CreateFileW(detail->DevicePath,
                                 GENERIC_READ | GENERIC_WRITE,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                                 OPEN_EXISTING, 0, NULL);
        free(detail);
        break;
    }
    SetupDiDestroyDeviceInfoList(set);

    if (io->Device == INVALID_HANDLE_VALUE) {
        return ERROR_NOT_FOUND;
    }

    ZeroMemory(&info, sizeof(info));
    info.AbiVersion = VCAWF_ABI_VERSION;
    info.Size = sizeof(info);
    if (!DeviceIoControl(io->Device, IOCTL_VCA_GET_INFO, &info, sizeof(info),
                         &info, sizeof(info), &returned, NULL)) {
        ULONG err = GetLastError();
        CloseHandle(io->Device);
        io->Device = INVALID_HANDLE_VALUE;
        return err;
    }
    io->RegBase = info.RegBase;
    io->PortId = info.PortId;
    io->IntrRegBase = info.IntrRegBase;
    io->PeerIntrRegBase = info.PeerIntrRegBase;

    ZeroMemory(&min, sizeof(min));
    min.BarIndex = 2;
    if (!DeviceIoControl(io->Device, IOCTL_VCA_MAP_BAR, &min, sizeof(min),
                         &mout, sizeof(mout), &returned, NULL)) {
        ULONG err = GetLastError();
        CloseHandle(io->Device);
        io->Device = INVALID_HANDLE_VALUE;
        return err;
    }
    io->Bar2 = (volatile unsigned char *)(uintptr_t)mout.UserVa;
    io->Bar2Len = mout.Length;

    /*
     * Segment size follows plx_alm_init() (plx_alm.c:153-154):
     *   segments_num = 256 / num_ntbs
     *   segment_size = aper_len / segments_num
     * The node2 / CPU2 upstream parts use a single NTB, so their table has
     * 256 entries of 4 MiB; node0 and node1 use two NTBs and 128 entries of
     * 8 MiB.  Deriving this from DeviceId is not optional: the offset of an
     * A-LUT window is entry * segment_size, so a hardcoded 128 on node2
     * addresses twice too far into the aperture and every read comes back
     * all-FF (Unsupported Request).
     */
    {
        ULONG numNtbs = (info.DeviceId == 0x2956 ||
                         info.DeviceId == 0x295A) ? 1u : 2u;
        ULONG segments = 256u / numNtbs;

        io->SegmentSize = mout.Length / segments;
    }
    if (io->SegmentSize == 0) {
        CloseHandle(io->Device);
        io->Device = INVALID_HANDLE_VALUE;
        return ERROR_INVALID_PARAMETER;
    }

    /* The A-LUT only translates when its control register says so. */
    {
        VCA_ALUT_IN ain;
        VCA_ALUT_OUT aout;

        ZeroMemory(&ain, sizeof(ain));
        ain.Op = VCA_ALUT_OP_ENABLE;
        ain.Enable = 1;
        DeviceIoControl(io->Device, IOCTL_VCA_ALUT, &ain, sizeof(ain),
                        &aout, sizeof(aout), &returned, NULL);
    }
    return 0;
}

/*
 * Map the device page.  Kept out of vca_io_open so a caller that only wants
 * the aperture (blockio, memory probes) does not fail when no node has
 * published a DP yet.
 */
ULONG
vca_io_map_dp(vca_io_real *io)
{
    VCA_DP_MAP_OUT mout;

    ZeroMemory(&mout, sizeof(mout));
    if (!DeviceIoControl(io->Device, IOCTL_VCA_DP_MAP, NULL, 0, &mout,
                         sizeof(mout), NULL, NULL)) {
        return GetLastError();
    }
    io->Dp = (void *)(uintptr_t)mout.UserVa;
    io->DpLen = mout.Length;
    io->DpLogical = mout.LogicalAddress;
    return 0;
}

ULONG
vca_io_alloc_dma(vca_io_real *io, ULONG size, void **user_va,
                 uint64_t *logical, ULONG *handle)
{
    VCA_ALLOC_DMA_IN in;
    VCA_ALLOC_DMA_OUT out;
    DWORD returned = 0;

    ZeroMemory(&in, sizeof(in));
    ZeroMemory(&out, sizeof(out));
    in.Size = size;

    if (!DeviceIoControl(io->Device, IOCTL_VCA_ALLOC_DMA, &in, sizeof(in),
                         &out, sizeof(out), &returned, NULL)) {
        return GetLastError();
    }
    *user_va = (void *)(uintptr_t)out.UserVa;
    *logical = out.LogicalAddress;
    *handle = out.Handle;
    return 0;
}

void
vca_io_free_dma(vca_io_real *io, ULONG handle)
{
    VCA_FREE_DMA_IN in;

    ZeroMemory(&in, sizeof(in));
    in.Handle = handle;
    DeviceIoControl(io->Device, IOCTL_VCA_FREE_DMA, &in, sizeof(in),
                    NULL, 0, NULL, NULL);
}

void
vca_io_close(vca_io_real *io)
{
    if (io->Device != NULL && io->Device != INVALID_HANDLE_VALUE) {
        CloseHandle(io->Device);
    }
    io->Device = INVALID_HANDLE_VALUE;
    io->Bar2 = NULL;
    io->Dp = NULL;
    io->DpLen = 0;
}

const vca_net_io *
vca_io_as_net_io(vca_io_real *io, vca_net_io *out)
{
    out->move = dispatch_move;
    out->bell = real_bell;
    out->ctx = io;
    return out;
}
