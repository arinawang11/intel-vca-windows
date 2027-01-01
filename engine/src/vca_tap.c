/*
 * vca_tap.c - Wintun-backed layer 3 end of the VOP link.
 * See vca_tap.h for why this is a translator and not a bridge.
 *
 * License: GPL-2.0-only
 */
/*
 * wintun.h includes <winsock2.h>, so it has to come before <windows.h> --
 * otherwise <windows.h> drags in the legacy <winsock.h> first and the two
 * headers redeclare every socket entry point with a different linkage.
 */
#include "wintun.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <netioapi.h>
/* SetIpNetEntry and MIB_IPNETROW: netioapi.h only declares the *2 family. */
#include <iphlpapi.h>

#include "vca_tap.h"

/* Ethernet header length on the VOP link; virtio-net carries no VLAN tag. */
#define ETH_HDR_LEN 14u
#define ETH_TYPE_IPV4 0x0800u
#define ETH_TYPE_IPV6 0x86DDu

/* Ring capacity: 1 MiB is well above what a 1 Gbit link holds in flight. */
#define RING_CAPACITY 0x100000

struct vca_tap {
    HMODULE dll;
    WINTUN_ADAPTER_HANDLE adapter;
    WINTUN_SESSION_HANDLE session;
    HANDLE read_event;

    WINTUN_CLOSE_ADAPTER_FUNC *CloseAdapter;
    WINTUN_START_SESSION_FUNC *StartSession;
    WINTUN_END_SESSION_FUNC *EndSession;
    WINTUN_GET_READ_WAIT_EVENT_FUNC *GetReadWaitEvent;
    WINTUN_RECEIVE_PACKET_FUNC *ReceivePacket;
    WINTUN_RELEASE_RECEIVE_PACKET_FUNC *ReleaseReceivePacket;
    WINTUN_ALLOCATE_SEND_PACKET_FUNC *AllocateSendPacket;
    WINTUN_SEND_PACKET_FUNC *SendPacket;

    vca_tap_config cfg;
    /*
     * WintunCloseAdapter() deletes an adapter that WintunCreateAdapter()
     * made, which also discards its IP configuration.  Keeping it alive is
     * what lets the address survive a restart of this process.
     */
    int keep_adapter;
};

void
vca_tap_set_keep(vca_tap *tap, int keep)
{
    if (tap != NULL) {
        tap->keep_adapter = keep;
    }
}

static void *
tap_sym(HMODULE dll, const char *name)
{
    void *p = (void *)GetProcAddress(dll, name);

    if (p == NULL) {
        printf("wintun: missing export %s\n", name);
    }
    return p;
}

static HMODULE
tap_load_dll(const wchar_t *path)
{
    HMODULE dll;
    wchar_t beside[MAX_PATH];
    DWORD n;

    if (path != NULL) {
        dll = LoadLibraryExW(path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (dll != NULL) {
            return dll;
        }
        printf("wintun: cannot load %ls (error %lu)\n", path, GetLastError());
    }

    /*
     * NoDefaultCurrentDirectoryInExePath is set on this host, so a bare name
     * does not search the working directory.  Look beside the executable
     * first, which is where the build copies wintun.dll.
     */
    n = GetModuleFileNameW(NULL, beside, (DWORD)(sizeof(beside) / sizeof(beside[0])));
    if (n > 0 && n < sizeof(beside) / sizeof(beside[0])) {
        wchar_t *slash = wcsrchr(beside, L'\\');

        if (slash != NULL) {
            wcscpy_s(slash + 1, (sizeof(beside) / sizeof(beside[0])) -
                                    (size_t)(slash + 1 - beside),
                     L"wintun.dll");
            dll = LoadLibraryExW(beside, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
            if (dll != NULL) {
                return dll;
            }
        }
    }
    return LoadLibraryExW(L"wintun.dll", NULL, 0);
}

vca_tap *
vca_tap_open(const vca_tap_config *cfg, const wchar_t *wintun_dll,
             char *err, size_t err_len)
{
    vca_tap *tap;
    WINTUN_ADAPTER_HANDLE (*CreateAdapter)(LPCWSTR, LPCWSTR,
                                           const GUID *) = NULL;

    if (err != NULL && err_len > 0) {
        err[0] = '\0';
    }
    if (cfg == NULL) {
        return NULL;
    }

    tap = (vca_tap *)calloc(1, sizeof(*tap));
    if (tap == NULL) {
        return NULL;
    }
    tap->cfg = *cfg;

    tap->dll = tap_load_dll(wintun_dll);
    if (tap->dll == NULL) {
        if (err) {
            _snprintf_s(err, err_len, _TRUNCATE,
                        "cannot load wintun.dll (error %lu)", GetLastError());
        }
        free(tap);
        return NULL;
    }

    CreateAdapter = (WINTUN_ADAPTER_HANDLE (*)(LPCWSTR, LPCWSTR, const GUID *))
        tap_sym(tap->dll, "WintunCreateAdapter");
    tap->CloseAdapter = (WINTUN_CLOSE_ADAPTER_FUNC *)
        tap_sym(tap->dll, "WintunCloseAdapter");
    tap->StartSession = (WINTUN_START_SESSION_FUNC *)
        tap_sym(tap->dll, "WintunStartSession");
    tap->EndSession = (WINTUN_END_SESSION_FUNC *)
        tap_sym(tap->dll, "WintunEndSession");
    tap->GetReadWaitEvent = (WINTUN_GET_READ_WAIT_EVENT_FUNC *)
        tap_sym(tap->dll, "WintunGetReadWaitEvent");
    tap->ReceivePacket = (WINTUN_RECEIVE_PACKET_FUNC *)
        tap_sym(tap->dll, "WintunReceivePacket");
    tap->ReleaseReceivePacket = (WINTUN_RELEASE_RECEIVE_PACKET_FUNC *)
        tap_sym(tap->dll, "WintunReleaseReceivePacket");
    tap->AllocateSendPacket = (WINTUN_ALLOCATE_SEND_PACKET_FUNC *)
        tap_sym(tap->dll, "WintunAllocateSendPacket");
    tap->SendPacket = (WINTUN_SEND_PACKET_FUNC *)
        tap_sym(tap->dll, "WintunSendPacket");

    if (CreateAdapter == NULL || tap->CloseAdapter == NULL ||
        tap->StartSession == NULL || tap->EndSession == NULL ||
        tap->GetReadWaitEvent == NULL || tap->ReceivePacket == NULL ||
        tap->ReleaseReceivePacket == NULL || tap->AllocateSendPacket == NULL ||
        tap->SendPacket == NULL) {
        if (err) {
            _snprintf_s(err, err_len, _TRUNCATE,
                        "wintun.dll exports are incomplete");
        }
        FreeLibrary(tap->dll);
        free(tap);
        return NULL;
    }

    {
        /*
         * A stable GUID keeps the adapter identity (and therefore its IP
         * configuration) across restarts; a random one would leave a new
         * adapter behind on every run.  It must also be a pure function of
         * the adapter name: one host runs several nodes, so a single fixed
         * GUID makes WintunCreateAdapter() return the *first* adapter
         * whatever name is asked for, and every node ends up sharing one
         * interface.
         *
         * "VCA Node" keeps its historical fixed GUID on purpose.  That
         * adapter already exists on hosts where this code has run, and a
         * derived value would make the next start create a second adapter
         * beside it instead of reusing the one carrying the IP configuration.
         */
        static const GUID legacy = {
            0x9d3e5f21, 0x6b47, 0x4c8e,
            { 0xa1, 0x52, 0x37, 0x0c, 0x9e, 0x64, 0xb8, 0x15 }
        };
        static const GUID vca_ns = {
            0x9d3e5f21, 0x6b47, 0x4c8e,
            { 0xa1, 0x52, 0x37, 0x0c, 0x9e, 0x64, 0xb8, 0x16 }
        };
        const wchar_t *name = cfg->adapter_name != NULL ? cfg->adapter_name
                                                       : L"VCA Node";
        GUID vca_guid;

        if (wcscmp(name, L"VCA Node") == 0) {
            vca_guid = legacy;
        } else {
            /* FNV-1a over the name, folded into the fixed namespace GUID. */
            uint32_t h = 2166136261u;
            const wchar_t *n = name;
            int i;

            while (*n != L'\0') {
                h = (h ^ (uint32_t)(*n & 0xFF)) * 16777619u;
                h = (h ^ (uint32_t)((*n >> 8) & 0xFF)) * 16777619u;
                n++;
            }
            vca_guid = vca_ns;
            vca_guid.Data1 ^= h;
            vca_guid.Data2 ^= (uint16_t)(h >> 16);
            vca_guid.Data3 ^= (uint16_t)h;
            for (i = 0; i < 8; i++) {
                vca_guid.Data4[i] ^= (unsigned char)(h >> (i * 4));
            }
            /* RFC 4122 variant and version bits. */
            vca_guid.Data3 = (uint16_t)((vca_guid.Data3 & 0x0FFF) | 0x4000);
            vca_guid.Data4[0] = (unsigned char)((vca_guid.Data4[0] & 0x3F) | 0x80);
        }

        tap->adapter = CreateAdapter(name, L"Wintun", &vca_guid);
    }
    if (tap->adapter == NULL) {
        if (err) {
            _snprintf_s(err, err_len, _TRUNCATE,
                        "WintunCreateAdapter failed (error %lu)",
                        GetLastError());
        }
        FreeLibrary(tap->dll);
        free(tap);
        return NULL;
    }

    tap->session = tap->StartSession(tap->adapter, RING_CAPACITY);
    if (tap->session == NULL) {
        if (err) {
            _snprintf_s(err, err_len, _TRUNCATE,
                        "WintunStartSession failed (error %lu)",
                        GetLastError());
        }
        tap->CloseAdapter(tap->adapter);
        FreeLibrary(tap->dll);
        free(tap);
        return NULL;
    }
    tap->read_event = tap->GetReadWaitEvent(tap->session);
    return tap;
}

void
vca_tap_close(vca_tap *tap)
{
    if (tap == NULL) {
        return;
    }
    if (tap->session != NULL) {
        tap->EndSession(tap->session);
    }
    if (tap->adapter != NULL && !tap->keep_adapter) {
        tap->CloseAdapter(tap->adapter);
    }
    if (tap->dll != NULL) {
        FreeLibrary(tap->dll);
    }
    free(tap);
}

int
vca_tap_ready(const vca_tap *tap)
{
    return tap != NULL && tap->session != NULL;
}

/*
 * Turn the adapter's LUID into the interface index the IP helper API uses.
 * Wintun identifies an adapter by LUID; nothing else in the system does.
 */
static DWORD
tap_ifindex(WINTUN_GET_ADAPTER_LUID_FUNC *get_luid,
            WINTUN_ADAPTER_HANDLE adapter)
{
    NET_LUID luid;
    NET_IFINDEX idx = 0;

    if (get_luid == NULL || adapter == NULL) {
        return 0;
    }
    get_luid(adapter, &luid);
    if (ConvertInterfaceLuidToIndex(&luid, &idx) != NO_ERROR) {
        return 0;
    }
    return (DWORD)idx;
}

int
vca_tap_configure(vca_tap *tap, char *err, size_t err_len)
{
    WINTUN_GET_ADAPTER_LUID_FUNC *get_luid;
    DWORD idx;
    DWORD err_code;

    if (err != NULL && err_len > 0) {
        err[0] = '\0';
    }
    if (tap == NULL || tap->adapter == NULL) {
        return -1;
    }

    get_luid = (WINTUN_GET_ADAPTER_LUID_FUNC *)
        GetProcAddress(tap->dll, "WintunGetAdapterLUID");
    idx = tap_ifindex(get_luid, tap->adapter);
    if (idx == 0) {
        if (err) {
            _snprintf_s(err, err_len, _TRUNCATE,
                        "cannot resolve the adapter interface index (error %lu)",
                        GetLastError());
        }
        return 0;
    }

    /*
     * CreateUnicastIpAddressEntry refuses a duplicate, which is what a second
     * run would present; that is success, not failure.
     */
    {
        MIB_UNICASTIPADDRESS_ROW row;

        InitializeUnicastIpAddressEntry(&row);
        row.InterfaceIndex = idx;
        row.Address.si_family = AF_INET;
        row.Address.Ipv4.sin_family = AF_INET;
        memcpy(&row.Address.Ipv4.sin_addr, tap->cfg.host_ip, 4);
        row.OnLinkPrefixLength = (UINT8)(tap->cfg.prefix_len > 0
                                             ? tap->cfg.prefix_len
                                             : 24);
        row.DadState = IpDadStatePreferred;

        err_code = CreateUnicastIpAddressEntry(&row);
        if (err_code != NO_ERROR && err_code != ERROR_OBJECT_ALREADY_EXISTS) {
            if (err) {
                _snprintf_s(err, err_len, _TRUNCATE,
                            "CreateUnicastIpAddressEntry failed (error %lu)",
                            err_code);
            }
            return 0;
        }
    }

    /*
     * Wintun is a layer 3 tunnel: it carries IP packets with no Ethernet
     * header, so it cannot carry ARP.  Windows still resolves a peer on the
     * same subnet before sending to it, and with no way to answer that
     * resolution the node's address stays Unreachable forever -- ping, TCP and
     * therefore SSH all fail with the link otherwise working.
     *
     * A static neighbour entry is what makes the address usable: it tells the
     * stack "this peer is already resolved" and gives it the node MAC that
     * vca_tap_drain() stamps on outgoing frames.  ERROR_OBJECT_ALREADY_EXISTS
     * is a second run over a live adapter and counts as success, the same way
     * the address above does.
     */
    {
        MIB_IPNETROW nrow;

        /*
         * The legacy table API on purpose: the *2 variants are behind a
         * _WIN32_WINNT gate this build does not define, and everything needed
         * here (interface index, IPv4 address, a six-byte MAC) fits the old
         * row exactly.
         *
         * Create, not Set: SetIpNetEntry only rewrites a row that already
         * exists and answers ERROR_NOT_FOUND (1168) when it does not, which
         * is exactly the state a fresh adapter is in -- no neighbour has ever
         * been learned for a peer that cannot answer ARP.
         */
        memset(&nrow, 0, sizeof(nrow));
        nrow.dwIndex = idx;
        nrow.dwAddr = *(const DWORD *)(const void *)tap->cfg.node_ip;
        nrow.dwPhysAddrLen = 6;
        memcpy(nrow.bPhysAddr, tap->cfg.node_mac, 6);
        nrow.dwType = MIB_IPNET_TYPE_STATIC;

        err_code = CreateIpNetEntry(&nrow);
        if (err_code != NO_ERROR && err_code != ERROR_OBJECT_ALREADY_EXISTS) {
            if (err) {
                _snprintf_s(err, err_len, _TRUNCATE,
                            "CreateIpNetEntry failed (error %lu)", err_code);
            }
            return 0;
        }
    }
    return 1;
}

int
vca_tap_inject(vca_tap *tap, const uint8_t *frame, uint32_t frame_len)
{
    const uint8_t *ip;
    uint32_t ip_len;
    uint16_t type;
    BYTE *out;

    if (tap == NULL || tap->session == NULL || frame == NULL) {
        return -1;
    }
    if (frame_len <= ETH_HDR_LEN) {
        return 0;
    }
    type = (uint16_t)((frame[12] << 8) | frame[13]);
    if (type != ETH_TYPE_IPV4 && type != ETH_TYPE_IPV6) {
        /* ARP and everything else stays with ServeFrame(). */
        return 0;
    }
    ip = frame + ETH_HDR_LEN;
    ip_len = frame_len - ETH_HDR_LEN;

    out = tap->AllocateSendPacket(tap->session, ip_len);
    if (out == NULL) {
        DWORD e = GetLastError();

        /* A full ring is backpressure, not an error. */
        return (e == ERROR_BUFFER_OVERFLOW || e == ERROR_NO_MORE_ITEMS) ? 0 : -1;
    }
    memcpy(out, ip, ip_len);
    tap->SendPacket(tap->session, out);
    return 1;
}

int
vca_tap_drain(vca_tap *tap, vca_tap_send_fn send, void *ctx)
{
    int sent = 0;
    /*
     * One 64 KiB scratch frame, allocated once: WINTUN_MAX_IP_PACKET_SIZE is
     * 0xFFFF and the Ethernet header adds 14 bytes on top.  Putting it in
     * the loop body would put that on the stack per packet and, at this size,
     * risk it.
     */
    static uint8_t frame[ETH_HDR_LEN + 0x10000];

    if (tap == NULL || tap->session == NULL || send == NULL) {
        return -1;
    }

    for (;;) {
        DWORD pkt_len = 0;
        BYTE *pkt = tap->ReceivePacket(tap->session, &pkt_len);

        if (pkt == NULL) {
            DWORD e = GetLastError();

            if (e == ERROR_NO_MORE_ITEMS) {
                break;
            }
            if (e == ERROR_HANDLE_EOF) {
                return -1;
            }
            /* ERROR_INVALID_DATA: the ring was corrupt, keep going. */
            break;
        }

        /*
         * Wrap the IP packet in the header the node expects.  The node has
         * one MAC and one address, so the destination is constant and the
         * source is the address ServeArp published for 10.0.2.2.
         */
        if (pkt_len > 0 && pkt_len <= 0xFFFFu) {
            memcpy(frame, tap->cfg.node_mac, 6);
            memcpy(frame + 6, tap->cfg.host_mac, 6);
            if ((pkt[0] >> 4) == 4) {
                frame[12] = 0x08;
                frame[13] = 0x00;
            } else if ((pkt[0] >> 4) == 6) {
                frame[12] = 0x86;
                frame[13] = 0xDD;
            } else {
                tap->ReleaseReceivePacket(tap->session, pkt);
                continue;
            }
            memcpy(frame + ETH_HDR_LEN, pkt, pkt_len);
            if (send(ctx, frame, ETH_HDR_LEN + pkt_len) == 1) {
                sent++;
            }
        }
        tap->ReleaseReceivePacket(tap->session, pkt);
    }
    return sent;
}
