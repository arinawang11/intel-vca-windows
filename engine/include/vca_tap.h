/*
 * vca_tap.h - put the VOP link on the Windows network stack.
 *
 * The link carries Ethernet frames (virtio-net), but Wintun is a layer 3 TUN
 * driver: it exchanges bare IPv4/IPv6 packets and has no notion of a MAC
 * address.  So this module is a translator, not a bridge:
 *
 *   node -> host   strip the 14-byte Ethernet header, hand the IP packet to
 *                  Wintun, which injects it into the Windows stack
 *   host -> node   prepend an Ethernet header built from the addresses the
 *                  node's own traffic taught us, and transmit it over VOP
 *
 * That leaves ARP as the one thing Wintun cannot do for us: with a TUN there
 * is no address resolution on the Windows side, and the node still resolves
 * 10.0.2.2 before it will emit a single IPv4 packet.  ServeFrame() keeps
 * answering those requests; the MAC it publishes is the one this module
 * uses when it builds headers for the reverse direction.
 *
 * Why not TAP: it would preserve the frames verbatim, but it is a third-party
 * signed driver that is not present on this host.  Wintun is already installed
 * (wintun.sys 0.14) and needs only its user-mode DLL.
 *
 * License: GPL-2.0-only
 */
#pragma once

/*
 * Deliberately free of <windows.h>: wintun.h pulls in <winsock2.h>, and any
 * translation unit that reached <windows.h> first has already loaded the
 * legacy <winsock.h>, after which the two disagree about the linkage of every
 * socket entry point.  Keeping the include order inside vca_tap.c is what
 * avoids that; callers only need the opaque handle and the value types below.
 */
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct vca_tap vca_tap;

/*
 * Addresses of the two ends.  `host_ip` is what Windows assigns to the Wintun
 * adapter, `node_ip` what the node has configured; `node_mac` is the node's
 * own MAC, learned from its traffic, and becomes the destination of every
 * frame this module sends back.
 *
 * `host_ip` must differ from `node_ip` and both must sit in the same subnet,
 * because the node treats its peer as on-link: it ARPs for the host address
 * and sends everything addressed to it straight onto the link.
 */
typedef struct vca_tap_config {
    uint8_t host_ip[4];
    uint8_t node_ip[4];
    uint8_t node_mac[6];
    uint8_t host_mac[6];
    const wchar_t *adapter_name;
    /* IPv4 prefix length Windows should assign to the adapter. */
    int prefix_len;
} vca_tap_config;

/*
 * Create (or reopen) the Wintun adapter described by `cfg` and start a
 * session on it.  The adapter is left in place on close so its IP
 * configuration survives; WintunDeleteAdapter removes it.
 *
 * `wintun_dll` is the path of wintun.dll; NULL looks it up beside the
 * executable and on PATH.  Returns NULL on failure and leaves a message in
 * `err` when one is supplied.
 */
vca_tap *vca_tap_open(const vca_tap_config *cfg, const wchar_t *wintun_dll,
                      char *err, size_t err_len);

void vca_tap_close(vca_tap *tap);

/*
 * node -> Windows.  `frame` is the Ethernet frame as it arrived from the
 * node; `frame_len` its length.  Non-IPv4/IPv6 frames (ARP, and anything the
 * node's stack emits before it has a neighbour entry) are dropped here --
 * ServeFrame() is what answers them.
 *
 * Returns 1 when a packet was injected, 0 when the frame was not IP or the
 * ring was full, -1 on error.
 */
int vca_tap_inject(vca_tap *tap, const uint8_t *frame, uint32_t frame_len);

/*
 * Windows -> node.  Reaps every IPv4/IPv6 packet the stack queued, wraps it
 * in an Ethernet header addressed to the node and calls `send`.  `send`
 * returns 1 when it transmitted, 0 when no buffer was available, -1 on
 * failure; a 0 is reported back to the caller so it can retry later.
 *
 * Returns the number of packets handed to `send`, or -1 on error.
 */
typedef int (*vca_tap_send_fn)(void *ctx, const uint8_t *frame,
                               uint32_t frame_len);
int vca_tap_drain(vca_tap *tap, vca_tap_send_fn send, void *ctx);

/* True once a session is live and packets can flow. */
int vca_tap_ready(const vca_tap *tap);

/*
 * Assign cfg->host_ip/prefix_len to the adapter.
 *
 * Creating a Wintun adapter gives Windows an interface with no address at
 * all: it will not route anything to 10.0.2.15, and no packet this process
 * injects is ever consumed by the stack.  The address has to be applied
 * after the interface exists, which is why it is a separate step rather than
 * part of vca_tap_open().
 *
 * Returns 1 when the address is present, 0 when it could not be applied and
 * -1 on a programming error.  `err` receives the reason.
 */
int vca_tap_configure(vca_tap *tap, char *err, size_t err_len);

/*
 * Leave the adapter (and its address) in place when the session ends.
 * Default is to remove it: WintunCloseAdapter() deletes an adapter created
 * by WintunCreateAdapter(), which would also discard the address it was
 * given.  The resident service keeps it so a restart reuses the same
 * interface instead of accumulating one per run.
 */
void vca_tap_set_keep(vca_tap *tap, int keep);

#ifdef __cplusplus
}
#endif
