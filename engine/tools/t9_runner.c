/*
 * t9_runner - drive VCA_VIRTIO_ADD_DEVICE against a live node, steps T9-T13.
 *
 * This is the piece that was missing between the engine library (which has
 * implemented T9..T13 against the simulator for a while) and the real card.
 * Everything the library needs from a transport comes from vca_io_real: the
 * DP is a live common buffer mapped through IOCTL_VCA_DP_MAP, the host rings
 * and the kvec ring are ALLOC_DMA common buffers, frame moves go through the
 * BAR2 aperture with the target segment programmed into an A-LUT entry, and
 * the doorbell is one MMIO write into the PEER's interrupt window.
 *
 * Sequence, spec/03-virtio-vop.md section 6.1:
 *
 *   T9   offer the device into the DP, publish host vrings + kvec PA + the
 *        three h2c doorbells, then ring the global config doorbell
 *   T11  the card runs find_vqs and sets used_address_updated
 *   T12  we ack that within 10 s (vop_main.c:522-535); missing the window
 *        leaves the card waiting forever
 *   T13  both sides DRIVER_OK, data path live
 *
 * The card side is not ours: vop.ko and vca_virtio_net.ko keep running on
 * the node exactly as shipped.
 *
 * Usage:
 *   t9_runner <DEV> <SUBSYS> [--watch <sec>] [--send] [--serve [<sec>]]
 *
 * --send additionally posts receive buffers and transmits one crafted frame,
 * which is the only way to prove the aperture path works rather than just
 * that the offer was accepted.
 *
 * --serve turns this tool into the resident network backend: after T13 it
 * posts the receive stock and keeps reaping frames, answering DHCP and ARP
 * for as long as it runs (or for <sec> seconds).  Without it, exiting leaves
 * the node's virtio-net at DRIVER_OK on rings nobody services, and the
 * node's eth0 goes dead -- which is why the data path has to outlive the
 * probe.
 *
 * License: GPL-2.0-only
 */
#include <windows.h>
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "Public.h"
#include "vca_net_io_real.h"
#include "vca_tap.h"

/* Bootparam offsets we poll; see vca_proto.h vca_bootparam. */
#define BP_MAGIC            0
#define BP_VERSION_CARD     8
#define BP_H2C_CONFIG_DB    48
#define BP_MAC_ADDR         156

/*
 * The address this side answers ARP for, which ServeFrame and the bridge in
 * main() both have to agree on.  Set from --host-ip before serving starts;
 * the default reproduces the original single-node setup.
 */
static uint8_t ArpHostIp[4] = {10, 0, 2, 2};
/* The node's own address, probed when the link goes quiet. */
static uint8_t ArpNodeIp[4] = {10, 0, 2, 15};

static uint32_t
Rd32(const volatile unsigned char *p)
{
    return *(const volatile uint32_t *)p;
}

/* One received frame, if any, printed as hex.  Kept small on purpose: this
 * is a bring-up tool, not a packet capture. */
static void
DumpFrame(const char *tag, const uint8_t *p, uint32_t len)
{
    uint32_t i;

    printf("%s len %u:", tag, len);
    for (i = 0; i < len && i < 32; i++) {
        printf(" %02x", p[i]);
    }
    printf("%s\n", len > 32 ? " ..." : "");
}

/*
 * Extract the IPv6 source of an Ethernet frame when it is a link-local
 * address.  The node's sender leaves frames at byte 0 of the payload buffer
 * in this build (byte 0 is then the destination MAC's first byte, not an
 * offset), so the caller tries both p and p+offset and keeps whichever one
 * looks like a frame.  Returns 1 when out was filled.
 */
static int
FrameLinkLocalSrc(const uint8_t *p, uint32_t len, uint8_t out[16])
{
    int i;

    if (len < 14 + 40 || p[12] != 0x86 || p[13] != 0xdd) {
        return 0;
    }
    memcpy(out, p + 22, 16);
    if (out[0] != 0xfe || out[1] != 0x80) {
        return 0;
    }
    for (i = 2; i < 16; i++) {
        if (out[i] != 0) {
            return 1;
        }
    }
    return 0;
}

/* One's-complement sum of a byte range, folded to 16 bits. */
static uint32_t
sum16(const uint8_t *p, size_t len)
{
    uint32_t sum = 0;
    size_t i;

    for (i = 0; i + 1 < len; i += 2) {
        sum += ((uint32_t)p[i] << 8) | p[i + 1];
    }
    if (i < len) {
        sum += (uint32_t)p[i] << 8;
    }
    while (sum >> 16) {
        sum = (sum & 0xffffu) + (sum >> 16);
    }
    return sum;
}

/*
 * Build an ICMPv6 neighbour solicitation for `target`, asking whoever owns it
 * to identify itself.  Unlike an ARP request this needs no knowledge of the
 * node's IPv4 configuration: every IPv6-capable interface forms a link-local
 * address from its own MAC, and one that is up answers for it.
 *
 * Layout: Ethernet 14 + IPv6 40 + ICMPv6 NS 24 + source link-layer option 8.
 */
static size_t
build_neigh_solicit(uint8_t *f, const uint8_t src_mac[6],
                    const uint8_t target[16])
{
    static const uint8_t src_ip[16] = {
        0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1
    };
    uint8_t *icmp = f + 14 + 40;
    uint32_t sum;

    /* Solicited-node multicast of the target: 33:33:ff:xx:xx:xx. */
    f[0] = 0x33; f[1] = 0x33; f[2] = 0xff;
    f[3] = target[13]; f[4] = target[14]; f[5] = target[15];
    memcpy(f + 6, src_mac, 6);
    f[12] = 0x86; f[13] = 0xdd;

    memset(f + 14, 0, 40);
    f[14] = 0x60;                       /* version 6 */
    f[18] = 0x00; f[19] = 32;           /* payload length: NS + option */
    f[20] = 58;                         /* next header: ICMPv6 */
    f[21] = 255;                        /* hop limit */
    memcpy(f + 22, src_ip, 16);
    memcpy(f + 38, target, 16);

    memset(icmp, 0, 32);
    icmp[0] = 135;                      /* neighbour solicitation */
    icmp[4] = 0;                        /* reserved */
    memcpy(icmp + 8, target, 16);
    icmp[24] = 1;                       /* source link-layer address */
    icmp[25] = 1;                       /* in units of 8 bytes */
    memcpy(icmp + 26, src_mac, 6);

    /* Checksum covers the IPv6 pseudo-header plus the ICMPv6 message. */
    sum = sum16(f + 22, 32) + sum16(icmp, 32) + 32 + 58;
    while (sum >> 16) {
        sum = (sum & 0xffffu) + (sum >> 16);
    }
    sum = ~sum & 0xffffu;
    icmp[2] = (uint8_t)(sum >> 8);
    icmp[3] = (uint8_t)sum;

    return 14 + 40 + 32;
}

/*
 * Build an ARP request: who has `target_ip`?  Sent after the DHCP ACK, it
 * asks the node whether it actually applied the lease -- an address that is
 * configured answers, an ignored ACK leaves the question unanswered.
 *
 * Layout: Ethernet 14 + ARP 28.
 */
static size_t
build_arp_request(uint8_t *f, const uint8_t src_mac[6], const uint8_t src_ip[4],
                  const uint8_t target_ip[4])
{
    memset(f, 0, 42);
    memset(f, 0xff, 6);
    memcpy(f + 6, src_mac, 6);
    f[12] = 0x08;
    f[13] = 0x06;
    f[14] = 0x00; f[15] = 0x01;         /* Ethernet */
    f[16] = 0x08; f[17] = 0x00;         /* IPv4 */
    f[18] = 0x06; f[19] = 0x04;         /* 6-byte MAC, 4-byte IP */
    f[20] = 0x00; f[21] = 0x01;         /* op: request */
    memcpy(f + 22, src_mac, 6);
    memcpy(f + 28, src_ip, 4);
    memset(f + 32, 0, 6);               /* target MAC unknown */
    memcpy(f + 38, target_ip, 4);
    return 42;
}

/*
 * The other half of the exchange: "10.0.2.2 is at `our_mac`", addressed to the
 * requester.  Settling a neighbour entry is the only way the node will hand a
 * frame to this link instead of dropping it, and there is no ARP proxy in the
 * path that would otherwise answer for the gateway.
 */
static size_t
build_arp_reply(uint8_t *f, const uint8_t our_mac[6], const uint8_t our_ip[4],
                const uint8_t peer_mac[6], const uint8_t peer_ip[4])
{
    memset(f, 0, 42);
    memcpy(f, peer_mac, 6);
    memcpy(f + 6, our_mac, 6);
    f[12] = 0x08;
    f[13] = 0x06;
    f[14] = 0x00; f[15] = 0x01;         /* Ethernet */
    f[16] = 0x08; f[17] = 0x00;         /* IPv4 */
    f[18] = 0x06; f[19] = 0x04;         /* 6-byte MAC, 4-byte IP */
    f[20] = 0x00; f[21] = 0x02;         /* op: reply */
    memcpy(f + 22, our_mac, 6);
    memcpy(f + 28, our_ip, 4);
    memcpy(f + 32, peer_mac, 6);
    memcpy(f + 38, peer_ip, 4);
    return 42;
}

/*
 * Answer an ARP request for the gateway address.
 *
 * The node resolves 10.0.2.2 before it will send one IPv4 packet off-link.
 * Without this reply its neighbour entry stays incomplete and IPv4 is dead
 * even though the DHCP lease was applied -- which is exactly the state the
 * first successful DHCP exchange left the link in.
 *
 * Returns 1 when a reply was sent, 0 when the frame was not an ARP request
 * for us, -1 when it was and could not be transmitted.
 */
static int
ServeArp(vca_net_dev *dev, uint8_t *frame_buf, const uint8_t *f, uint32_t len,
         const uint8_t host_mac[6])
{
    const uint8_t *srv_ip = ArpHostIp;
    uint16_t head = 0;
    int ring = -1;
    uint32_t rlen;

    if (f == NULL || len < 42) {
        return 0;
    }
    if (f[12] != 0x08 || f[13] != 0x06 ||
        f[14] != 0x00 || f[15] != 0x01 ||         /* Ethernet */
        f[16] != 0x08 || f[17] != 0x00 ||         /* IPv4 */
        f[18] != 0x06 || f[19] != 0x04 ||
        f[20] != 0x00 || f[21] != 0x01) {         /* request */
        return 0;
    }
    /* Only the gateway is ours; the node's own address belongs to it. */
    if (memcmp(f + 38, srv_ip, 4) != 0) {
        return 0;
    }

    rlen = (uint32_t)build_arp_reply(frame_buf, host_mac, srv_ip, f + 22,
                                     f + 28);
    if (vca_net_tx_send(dev, (uint64_t)(uintptr_t)frame_buf, rlen, &head,
                        &ring) <= 0) {
        return -1;
    }
    printf("  -> ARP reply %u.%u.%u.%u is %02x:%02x:%02x:%02x:%02x:%02x "
           "(head %u)\n", srv_ip[0], srv_ip[1], srv_ip[2], srv_ip[3],
           host_mac[0], host_mac[1], host_mac[2], host_mac[3], host_mac[4],
           host_mac[5], head);
    return 1;
}

/*
 * Minimal DHCP server half: answer a client DISCOVER with an OFFER and the
 * client's REQUEST with an ACK.
 *
 * The node broadcasts DISCOVERs from 0.0.0.0:68 as soon as its eth0 is up.
 * Answering one is the only probe available that the node is *guaranteed* to
 * act on -- it replies with a REQUEST whether or not it has an IPv6 address,
 * whether or not DAD has finished -- and it is the first step of giving the
 * node a usable network, which is why this link exists at all.
 *
 * Only the fields a client needs are filled in; replies are broadcast because
 * the client's socket, still unbound, has no ARP entry yet.
 */
typedef struct vca_dhcp_msg {
    int have;
    uint8_t type;                   /* option 53: 1 DISCOVER, 3 REQUEST */
    uint32_t xid;
    uint16_t flags;
    uint8_t chaddr[6];
    uint8_t req_ip[4];              /* option 50, REQUEST only */
    int have_req_ip;
    uint8_t server_id[4];           /* option 54, REQUEST only */
    int have_server_id;
} vca_dhcp_msg;

/* Parse a DHCP client message of type `want_type` (1 DISCOVER, 3 REQUEST). */
static int
ParseDhcp(const uint8_t *f, uint32_t len, uint8_t want_type, vca_dhcp_msg *d)
{
    const uint8_t *ip, *udp, *bootp;
    uint32_t ihl, udplen, rem, i;

    if (len < 14u + 20u + 8u + 240u || f[12] != 0x08 || f[13] != 0x00) {
        return 0;
    }
    ip = f + 14;
    if ((ip[0] >> 4) != 4 || ip[9] != 17) {
        return 0;
    }
    ihl = (uint32_t)(ip[0] & 0x0f) * 4u;
    if (ihl < 20u || len < 14u + ihl + 8u + 240u) {
        return 0;
    }
    udp = ip + ihl;
    /* Client messages: source port 68, destination port 67. */
    if (udp[0] != 0 || udp[1] != 68 || udp[2] != 0 || udp[3] != 67) {
        return 0;
    }
    bootp = udp + 8;
    if (bootp[0] != 1 || bootp[236] != 0x63 || bootp[237] != 0x82 ||
        bootp[238] != 0x53 || bootp[239] != 0x63) {
        return 0;
    }

    udplen = ((uint32_t)udp[4] << 8) | udp[5];
    rem = len - (uint32_t)(bootp - f);
    if (udplen < 240u || udplen > rem) {
        udplen = rem;
    }

    /*
     * Scan all options: the message type comes first in practice, but the
     * requested address (50) and server id (54) a REQUEST carries follow it,
     * and both are needed to answer correctly.
     */
    i = 240;
    while (i + 2u <= udplen) {
        uint8_t opt = bootp[i];
        uint8_t olen;

        if (opt == 255) {
            break;
        }
        if (opt == 0) {
            i++;
            continue;
        }
        olen = bootp[i + 1];
        if (i + 2u + olen > udplen) {
            break;
        }
        if (opt == 53 && olen == 1) {
            d->type = bootp[i + 2];
        } else if (opt == 50 && olen == 4) {
            memcpy(d->req_ip, bootp + i + 2, 4);
            d->have_req_ip = 1;
        } else if (opt == 54 && olen == 4) {
            memcpy(d->server_id, bootp + i + 2, 4);
            d->have_server_id = 1;
        }
        i += 2u + olen;
    }

    if (d->type != want_type) {
        return 0;
    }
    d->xid = ((uint32_t)bootp[4] << 24) | ((uint32_t)bootp[5] << 16) |
             ((uint32_t)bootp[6] << 8) | bootp[7];
    d->flags = (uint16_t)(((uint16_t)bootp[10] << 8) | bootp[11]);
    memcpy(d->chaddr, bootp + 28, 6);
    d->have = 1;
    return 1;
}

/*
 * BOOTREPLY carrying `msg_type` (2 OFFER, 5 ACK) for the address `yiaddr`.
 * Both replies have the same shape; only the type field and the address
 * differ, so one builder serves both.
 */
static size_t
BuildDhcpReply(uint8_t *f, const vca_dhcp_msg *d, const uint8_t host_mac[6],
               const uint8_t server_ip[4], const uint8_t yiaddr[4],
               uint8_t msg_type)
{
    uint8_t *ip = f + 14;
    uint8_t *udp = ip + 20;
    uint8_t *bootp = udp + 8;
    uint8_t *opt;
    uint32_t iplen = 20u + 8u + 240u + 34u;
    uint32_t udplen = 8u + 240u + 34u;
    uint32_t sum;
    static const uint8_t bc[4] = {255, 255, 255, 255};
    static const uint8_t mask[4] = {255, 255, 255, 0};
    static const uint8_t dns[4] = {10, 0, 2, 3};

    memset(f, 0, 14u + iplen);
    memset(f, 0xff, 6);                 /* broadcast: client has no ARP yet */
    memcpy(f + 6, host_mac, 6);
    f[12] = 0x08;
    f[13] = 0x00;

    ip[0] = 0x45;
    ip[2] = (uint8_t)(iplen >> 8);
    ip[3] = (uint8_t)iplen;
    ip[8] = 64;
    ip[9] = 17;
    memcpy(ip + 12, server_ip, 4);
    memcpy(ip + 16, bc, 4);
    sum = sum16(ip, 20);
    while (sum >> 16) {
        sum = (sum & 0xffffu) + (sum >> 16);
    }
    sum = ~sum & 0xffffu;
    ip[10] = (uint8_t)(sum >> 8);
    ip[11] = (uint8_t)sum;

    udp[0] = 0; udp[1] = 67;
    udp[2] = 0; udp[3] = 68;
    udp[4] = (uint8_t)(udplen >> 8);
    udp[5] = (uint8_t)udplen;

    bootp[0] = 2;                       /* BOOTREPLY */
    bootp[1] = 1;                       /* Ethernet */
    bootp[2] = 6;                       /* hardware address length */
    bootp[4] = (uint8_t)(d->xid >> 24);
    bootp[5] = (uint8_t)(d->xid >> 16);
    bootp[6] = (uint8_t)(d->xid >> 8);
    bootp[7] = (uint8_t)d->xid;
    bootp[10] = (uint8_t)(d->flags >> 8);
    bootp[11] = (uint8_t)d->flags;
    memcpy(bootp + 16, yiaddr, 4);
    memcpy(bootp + 20, server_ip, 4);
    memcpy(bootp + 28, d->chaddr, 6);
    bootp[236] = 0x63; bootp[237] = 0x82;
    bootp[238] = 0x53; bootp[239] = 0x63;

    opt = bootp + 240;
    *opt++ = 53; *opt++ = 1; *opt++ = msg_type;
    *opt++ = 54; *opt++ = 4; memcpy(opt, server_ip, 4); opt += 4;
    *opt++ = 51; *opt++ = 4; opt[0] = 0; opt[1] = 0; opt[2] = 0x0e; opt[3] = 0x10;
    opt += 4;                                        /* 3600 s */
    *opt++ = 1; *opt++ = 4; memcpy(opt, mask, 4); opt += 4;
    *opt++ = 3; *opt++ = 4; memcpy(opt, server_ip, 4); opt += 4;
    *opt++ = 6; *opt++ = 4; memcpy(opt, dns, 4); opt += 4;
    *opt++ = 255;

    return 14u + iplen;
}

/* fe80::/64 address from an Ethernet address, EUI-64 (RFC 4291 appendix A). */
static void
link_local_from_mac(uint8_t out[16], const uint8_t mac[6])
{
    memset(out, 0, 16);
    out[0] = 0xfe;
    out[1] = 0x80;
    out[8] = (uint8_t)(mac[0] ^ 0x02);
    out[9] = mac[1];
    out[10] = mac[2];
    out[11] = 0xff;
    out[12] = 0xfe;
    out[13] = mac[3];
    out[14] = mac[4];
    out[15] = mac[5];
}

/*
 * Answer one client message if it is one this link serves.
 *
 * A DISCOVER gets an OFFER of 10.0.2.15, a REQUEST that names our server id
 * gets the ACK for the address it asked for.  Returns 1 when an OFFER was
 * sent, 2 when an ACK was sent, 0 when the frame was not for us, -1 when the
 * frame was ours but could not be transmitted.
 *
 * Callers pass the frame both at its offset and at buffer byte 0, because the
 * node's placement hint and the frame start coincide only in offset mode.
 */
static int
ServeDhcp(vca_net_dev *dev, uint8_t *frame_buf, const uint8_t *f,
          uint32_t len, const uint8_t host_mac[6])
{
    static const uint8_t srv_ip[4] = {10, 0, 2, 2};
    static const uint8_t off_ip[4] = {10, 0, 2, 15};
    vca_dhcp_msg m;
    uint16_t head = 0;
    int ring = -1;
    uint32_t olen;

    memset(&m, 0, sizeof(m));
    if (ParseDhcp(f, len, 1, &m)) {
        olen = (uint32_t)BuildDhcpReply(frame_buf, &m, host_mac, srv_ip,
                                        off_ip, 2);
        if (vca_net_tx_send(dev, (uint64_t)(uintptr_t)frame_buf, olen,
                            &head, &ring) <= 0) {
            return -1;
        }
        printf("  -> DHCP OFFER 10.0.2.15 for xid 0x%08x (head %u)\n", m.xid,
               head);
        return 1;
    }

    memset(&m, 0, sizeof(m));
    if (ParseDhcp(f, len, 3, &m)) {
        if (m.have_server_id && memcmp(m.server_id, srv_ip, 4) != 0) {
            /* The client picked another server's offer; not ours to answer. */
            return 0;
        }
        printf("  *** DHCP REQUEST received (xid 0x%08x): the OFFER reached "
               "the node's stack ***\n", m.xid);
        olen = (uint32_t)BuildDhcpReply(frame_buf, &m, host_mac, srv_ip,
                                        m.have_req_ip ? m.req_ip : off_ip, 5);
        if (vca_net_tx_send(dev, (uint64_t)(uintptr_t)frame_buf, olen,
                            &head, &ring) <= 0) {
            return -1;
        }
        printf("  -> DHCP ACK %u.%u.%u.%u for xid 0x%08x (head %u)\n",
               m.have_req_ip ? m.req_ip[0] : off_ip[0],
               m.have_req_ip ? m.req_ip[1] : off_ip[1],
               m.have_req_ip ? m.req_ip[2] : off_ip[2],
               m.have_req_ip ? m.req_ip[3] : off_ip[3], m.xid, head);
        return 2;
    }
    return 0;
}

/*
 * Serve one received frame: DHCP first, then ARP.
 *
 * The frame is offered at the placement offset and at buffer byte 0 because
 * the offset and offset-free modes disagree about where it starts.  A frame
 * that is not ours in the first view may still be ours in the second, so both
 * are tried -- but only the second when the first one names no handler.
 */
static void
ServeFrame(vca_net_dev *dev, uint8_t *frame_buf, const uint8_t *p,
           uint32_t plen, uint32_t off, uint32_t flen,
           const uint8_t host_mac[6], int *offers, int *acks)
{
    const uint8_t *f = p;
    uint32_t flen_v = plen;
    int r;

    if (p == NULL || plen == 0) {
        return;
    }
    if (off < plen) {
        f = p + off;
        flen_v = flen;
    }

    if (flen_v >= 42 && f[12] == 0x08 && f[13] == 0x06 &&
        f[20] == 0x00 && f[21] == 0x01) {
        printf("  node ARP: who has %u.%u.%u.%u tell %u.%u.%u.%u\n",
               f[38], f[39], f[40], f[41], f[28], f[29], f[30], f[31]);
    }
    /*
     * An ARP reply from the node for the leased address is the proof that the
     * address is configured, not merely that the ACK was received: the stack
     * answers only for an address it owns.
     */
    if (flen_v >= 42 && f[12] == 0x08 && f[13] == 0x06 &&
        f[20] == 0x00 && f[21] == 0x02) {
        printf("  *** ARP reply: %u.%u.%u.%u is "
               "%02x:%02x:%02x:%02x:%02x:%02x ***\n",
               f[28], f[29], f[30], f[31], f[22], f[23], f[24], f[25], f[26],
               f[27]);
    }

    r = ServeDhcp(dev, frame_buf, f, flen_v, host_mac);
    if (r == 0) {
        r = ServeDhcp(dev, frame_buf, p, plen, host_mac);
    }
    if (r == 1) {
        (*offers)++;
    } else if (r == 2) {
        (*acks)++;
    } else if (r < 0) {
        printf("  DHCP reply could not be transmitted\n");
    }

    r = ServeArp(dev, frame_buf, f, flen_v, host_mac);
    if (r == 0) {
        r = ServeArp(dev, frame_buf, p, plen, host_mac);
    }
    if (r < 0) {
        printf("  ARP reply could not be transmitted\n");
    }
}

/* One host receive buffer as it was posted to the node. */
typedef struct rx_buf {
    void *va;
    uint64_t pa;
    ULONG handle;
    uint32_t len;
} rx_buf;

/*
 * Hand a completed buffer back to the node.
 *
 * The stock posted at startup is consumed by the first that many frames the
 * node sends.  After that the node's receive kvec ring is empty and everything
 * it still wants to transmit -- the gratuitous ARP a freshly leased address
 * triggers, neighbour solicitations, a renewal -- is dropped for want of a
 * buffer, which reads as "the node ignored us" when in fact it had nowhere to
 * write.  Re-posting on every reap is what keeps the link alive past the first
 * burst, and it is what the API expects the caller to do.
 */
static void
RepostRx(vca_net_dev *dev, uint16_t head, rx_buf *stock, int count,
         void *hdr_va, uint64_t hdr_pa)
{
    uint8_t *payload = dev->posted_va[head][1];
    int k;

    /*
     * The buffer this head referred to is identified by the pointer recorded
     * when it was posted.  Both ways that lookup can fail used to return
     * silently, which reads as "nothing to do" while the descriptor it
     * described is already released and never handed back -- the ring then
     * drains to nothing and the link stops receiving with no diagnostic
     * anywhere.  A card-initiated reset is the common trigger: it clears the
     * posted records, leaving every later reap unmatched.  Say so instead, and
     * fall back to a fixed slot so the ring keeps turning.
     */
    if (payload == NULL) {
        printf("  WARN head %u has no posted buffer; reusing slot 0\n", head);
        payload = stock[0].va;
    }
    for (k = 0; k < count; k++) {
        if (stock[k].va == payload) {
            /* Restore the signature so the next frame's write is visible. */
            memset(stock[k].va, 0xCC, stock[k].len);
            if (vca_net_rx_post(dev, hdr_pa, hdr_va, 64, stock[k].pa,
                                stock[k].va, stock[k].len) < 0) {
                printf("  WARN re-post of head %u refused\n", head);
            }
            return;
        }
    }
    printf("  WARN head %u payload %p is not in the stock (%d buffers); "
           "reusing slot 0\n", head, (void *)payload, count);
    memset(stock[0].va, 0xCC, stock[0].len);
    if (vca_net_rx_post(dev, hdr_pa, hdr_va, 64, stock[0].pa,
                        stock[0].va, stock[0].len) < 0) {
        printf("  WARN re-post of head %u refused\n", head);
    }
}

/*
 * Answer card-side virtio resets.
 *
 * Both directions of the lifecycle open with a reset the *card* initiates and
 * the *host* has to acknowledge:
 *
 *   probe   vca_register_virtio_device() -> dev->config->reset()
 *   remove  virtnet_remove() -> remove_vq_common() -> dev->config->reset()
 *
 * vop_reset() sets card_ctrl->vdev_reset, rings the conf doorbell and then
 * spins for up to 10 s on host_ack (vop_main.c:198-222).  Nothing on this side
 * used to write it, so every node-side reset burned its full timeout before
 * the status word was cleared -- which is why an offered device sat at status
 * 0x01 with used_address_updated still zero, and why removing ten leftover
 * slots took 100 s and never converged.
 *
 * No doorbell is needed in return: the card rings us and polls the ack.
 */
static int
ServiceResets(vca_io_real *io, int *noted)
{
    uint8_t *dp = (uint8_t *)io->Dp;
    uint32_t len = io->DpLen;
    uint32_t off;
    int acked = 0;

    for (off = VCA_DP_SLOT0_OFFSET; off + sizeof(vca_device_desc) <= len;) {
        const vca_device_desc *card = (const vca_device_desc *)(dp + off);
        vca_slot s;
        uint32_t total;

        if (card->type == 0 && card->num_vq == 0 && card->feature_len == 0 &&
            card->config_len == 0 && card->status == 0) {
            break;
        }
        if (vca_slot_decode(&s, dp, len, off) == 0 &&
            s.card_ctrl->vdev_reset != 0) {
            if (noted != NULL && !*noted) {
                printf("card asked for a reset on the slot at offset %u; "
                       "acknowledging\n", off);
                *noted = 1;
            }
            vca_slot_host_ack_reset(&s);
            acked++;
        }
        total = vca_total_desc_size(card);
        if (total == 0) {
            break;
        }
        off += total;
    }
    return acked;
}

/*
 * Host-side teardown.  Every run that offered a device left a descriptor in the
 * page, and a leftover live slot at offset 184 is a device the node keeps
 * driving against rings that died with the previous process.  The documented
 * removal handshake is the only way to get rid of it:
 *
 *   host: config_change = 1, ring the config doorbell
 *   node: GUEST_ACK_RECEIVED, unregister, GUEST_ACK_DONE, then type = -1
 *
 * During that unregister the node performs a reset that needs a host_ack, so
 * the wait loop below has to keep servicing resets -- otherwise the node blocks
 * for 10 s per slot and the handshake never completes.
 *
 * Slots whose ctrl->vdev is zero never got a device registered (the probe was
 * abandoned when the previous run exited), so they need no handshake.
 *
 * After the page is collapsed the node's scan breaks immediately, and the offer
 * that follows lands at VCA_DP_SLOT0_OFFSET.
 */
static int ServicedResets;
static int ResetNoteShown;

static int
ResetDevicePage(vca_io_real *io, const vca_net_io *nio, int timeout_ms)
{
    uint8_t *dp = (uint8_t *)io->Dp;
    uint32_t len = io->DpLen;
    uint32_t off;
    int live = 0;
    int asked = 0;

    for (off = VCA_DP_SLOT0_OFFSET; off + sizeof(vca_device_desc) <= len;) {
        const vca_device_desc *card = (const vca_device_desc *)(dp + off);
        vca_slot s;
        uint32_t total;

        if (card->type == 0 && card->num_vq == 0 && card->feature_len == 0 &&
            card->config_len == 0 && card->status == 0) {
            break;
        }
        if (vca_slot_decode(&s, dp, len, off) != 0) {
            break;
        }
        if (card->type != 0 && card->type != -1) {
            live++;
            if (s.card_ctrl->vdev != 0) {
                s.card_ctrl->config_change = 1;   /* DEV_REMOVE */
                asked++;
            }
        }
        total = vca_total_desc_size(card);
        if (total == 0) {
            break;
        }
        off += total;
    }

    if (live == 0 && asked == 0) {
        /*
         * Nothing is registered, but the page may still hold freed (-1) slots
         * ahead of offset 184's successor.  Those are reusable in place, and
         * find_free_slot would happily put the new device there -- which is
         * exactly the shadowing we are here to prevent.  Collapse anyway.
         */
        memset(dp + VCA_DP_SLOT0_OFFSET, 0, len - VCA_DP_SLOT0_OFFSET);
        printf("device page was already empty; cleared %u trailing byte(s)\n",
               (unsigned)(len - VCA_DP_SLOT0_OFFSET));
        return 0;
    }
    printf("device page holds %d live slot(s), %d with a registered device\n",
           live, asked);

    if (asked > 0) {
        ULONGLONG deadline = GetTickCount64() + (ULONGLONG)timeout_ms;

        /* config_change must be on the wire before the doorbell is rung. */
        MemoryBarrier();
        nio->bell(nio->ctx, (int8_t)dp[BP_H2C_CONFIG_DB]);
        for (;;) {
            int pending = 0;

            ServicedResets += ServiceResets(io, &ResetNoteShown);
            for (off = VCA_DP_SLOT0_OFFSET;
                 off + sizeof(vca_device_desc) <= len;) {
                const vca_device_desc *card =
                    (const vca_device_desc *)(dp + off);
                vca_slot s;
                uint32_t total;

                if (card->type == 0) {
                    break;
                }
                if (vca_slot_decode(&s, dp, len, off) == 0 &&
                    card->type != -1 && s.card_ctrl->vdev != 0) {
                    pending++;
                }
                total = vca_total_desc_size(card);
                if (total == 0) {
                    break;
                }
                off += total;
            }
            if (pending == 0) {
                printf("all %d slot(s) acknowledged removal\n", live);
                break;
            }
            if (GetTickCount64() >= deadline) {
                printf("WARN %d device(s) never acknowledged removal; the "
                       "page is being collapsed anyway\n", pending);
                break;
            }
            Sleep(20);
        }
    }

    memset(dp + VCA_DP_SLOT0_OFFSET, 0, len - VCA_DP_SLOT0_OFFSET);
    printf("device page collapsed to %u byte(s) of bootparam\n",
           (unsigned)VCA_DP_SLOT0_OFFSET);
    return 0;
}

/*
 * One broadcast ARP probe: "who has 10.0.2.15 tell 10.0.2.2".  It is the
 * cheapest frame that makes the node's receive path run, and a node that
 * applied the lease has to answer it.
 *
 * The resident service sends it when the link has been silent, because a
 * guest that starts transmitting before our receive stock is posted loses
 * those first frames -- its DHCP DISCOVER among them -- and a broadcast
 * walk-through of the path is what gets the next attempt delivered.
 */
static void
SendArpProbe(vca_net_dev *dev, uint8_t *frame_buf, const uint8_t host_mac[6])
{
    const uint8_t *srv_ip = ArpHostIp;
    const uint8_t *off_ip = ArpNodeIp;
    uint16_t head = 0;
    int ring = -1;
    uint32_t len = (uint32_t)build_arp_request(frame_buf, host_mac, srv_ip,
                                               off_ip);
    int r = vca_net_tx_send(dev, (uint64_t)(uintptr_t)frame_buf, len, &head,
                            &ring);

    if (r <= 0) {
        printf("  probe: tx_send refused (%d)\n", r);
    }
}

/*
 * Resident link service: reap every frame the node posts, answer what this
 * side owns (DHCP, gateway ARP), hand the buffer back, repeat.
 *
 * `seconds` 0 means forever.  A frame costs one transfer plus one used-ring
 * read; an idle pass costs one used-index read back through the aperture, so
 * 5 ms idle pacing keeps the process tiny while still answering a DHCP
 * DISCOVER inside its retry window.
 */
static void
ServeLink(vca_io_real *io, vca_net_dev *dev, uint8_t *frame_buf,
          rx_buf *stock, int stock_n, void *hdr_va, uint64_t hdr_pa,
          const uint8_t host_mac[6], int seconds)
{
    ULONGLONG start = GetTickCount64();
    ULONGLONG until = seconds > 0 ? start + (ULONGLONG)seconds * 1000 : 0;
    ULONGLONG next_stat = start + 10000;
    ULONGLONG last_rx = start - 30000;   /* first idle pass probes at once */
    int offers = 0;
    int acks = 0;
    int probes = 0;
    int got = 0;
    uint32_t last_status = 0xffffffffu;

    printf("serving the link %s; buffers posted: %d\n",
           until ? "(until the requested deadline)" : "until stopped", stock_n);

    for (;;) {
        uint16_t rh;
        uint32_t off, flen;
        ULONGLONG now;
        int progress = 0;

        /*
         * A probe or removal resets the device and blocks on our ack for up
         * to 10 s; missing that window is what leaves a slot the node never
         * registers.  Service resets first, every pass.
         */
        ServiceResets(io, &ResetNoteShown);

        while (vca_net_rx_begin(dev, &rh, &off, &flen) == 1) {
            uint32_t plen = 0;
            uint8_t *p = vca_net_rx_payload(dev, rh, &plen);

            ServeFrame(dev, frame_buf, p, plen, off, flen, host_mac, &offers,
                       &acks);
            /* Recycle last: the re-post clears the buffer. */
            RepostRx(dev, rh, stock, stock_n, hdr_va, hdr_pa);
            got++;
            progress = 1;
        }

        now = GetTickCount64();
        if (progress) {
            last_rx = now;
        }

        /*
         * Silent link: walk the host->node path once.  A guest that brought
         * eth0 up in the millisecond between T13 and our first posted buffer
         * has its DHCP DISCOVER dropped, and nothing on the node side retries
         * our receive stock.  The probe is broadcast, so it reaches the node's
         * stack whether or not it holds the leased address.
         */
        if (now - last_rx >= 30000) {
            SendArpProbe(dev, frame_buf, host_mac);
            probes++;
            last_rx = now;
        }

        /* Report status transitions only: one line per event, not per pass. */
        {
            uint32_t st = (uint32_t)vca_slot_card_status(&dev->eng->slot);

            if (st != last_status) {
                if (last_status == 0xffffffffu) {
                    printf("node status 0x%02x\n", st);
                } else {
                    printf("node status 0x%02x -> 0x%02x\n", last_status, st);
                }
                last_status = st;
            }
        }

        if (now >= next_stat) {
            printf("%llu s: rx %d  DHCP OFFER %d ACK %d  probes %d  "
                   "own idx %u/%u/%u  peer used_idx %u  status 0x%02x\n",
                   (unsigned long long)((now - start) / 1000), got, offers,
                   acks, probes, dev->own_kvec.hdr->idx[0],
                   dev->own_kvec.hdr->idx[1], dev->own_kvec.hdr->idx[2],
                   dev->peer_kvec.hdr->used_idx,
                   (unsigned)vca_slot_card_status(&dev->eng->slot));
            next_stat = now + 10000;
        }

        if (until != 0 && now >= until) {
            break;
        }
        if (!progress) {
            Sleep(5);
        }
    }

    printf("link service stopped: rx %d frames, DHCP OFFER %d ACK %d\n", got,
           offers, acks);
}

/*
 * Parse "a.b.c.d" into four bytes.  Returns 1 on success; on failure `out` is
 * left untouched, so a typo cannot silently reconfigure the bridge to 0.0.0.0.
 */
static int
ParseIpv4(const char *s, uint8_t out[4])
{
    uint8_t v[4];
    int part = 0;
    int acc = -1;

    if (s == NULL) {
        return 0;
    }
    for (; *s != '\0'; s++) {
        if (*s >= '0' && *s <= '9') {
            if (acc < 0) {
                acc = 0;
            }
            acc = acc * 10 + (*s - '0');
            if (acc > 255) {
                return 0;
            }
        } else if (*s == '.') {
            if (acc < 0 || part >= 3) {
                return 0;
            }
            v[part++] = (uint8_t)acc;
            acc = -1;
        } else {
            return 0;
        }
    }
    if (acc < 0 || part != 3) {
        return 0;
    }
    v[3] = (uint8_t)acc;
    memcpy(out, v, 4);
    return 1;
}

/* vca_tap_drain() callback: put one Windows-originated frame on the link. */
static int
TapSend(void *ctx, const uint8_t *frame, uint32_t frame_len)
{
    vca_net_dev *dev = (vca_net_dev *)ctx;

    return vca_net_tx_send(dev, (uint64_t)(uintptr_t)frame, frame_len, NULL,
                           NULL);
}

/*
 * Resident loop with the link attached to the Windows network stack.
 *
 * ServeLink() only answers DHCP and ARP: the node gets an address and can
 * resolve the gateway, but no IPv4 or IPv6 packet ever reaches Windows, so
 * there is nothing to ping and nothing to connect to.  This loop does the
 * same servicing *and* carries the IP payloads both ways through Wintun,
 * which is what makes the node an ordinary address on this host.
 *
 * ARP still has to be answered here, by hand.  A TUN has no address of its
 * own on the wire: Windows never emits an ARP request for 10.0.2.2, and the
 * node will not send a single IPv4 packet until that neighbour entry is
 * resolved.  So dev->cfg.host_mac is the identity this process publishes in
 * those replies, and vca_tap_drain() stamps the same MAC on every frame it
 * builds for the reverse direction.
 */
static void
ServeBridged(vca_io_real *io, vca_net_dev *dev, uint8_t *frame_buf,
             rx_buf *stock, int stock_n, void *hdr_va, uint64_t hdr_pa,
             const uint8_t host_mac[6], vca_tap *tap, int seconds)
{
    ULONGLONG start = GetTickCount64();
    ULONGLONG until = seconds > 0 ? start + (ULONGLONG)seconds * 1000 : 0;
    ULONGLONG next_stat = start + 10000;
    ULONGLONG last_rx = start;
    int offers = 0;
    int acks = 0;
    int probes = 0;
    int got = 0;
    int to_win = 0;
    int from_win = 0;
    uint32_t last_status = 0xffffffffu;

    printf("bridged to the Windows stack via Wintun; buffers posted: %d\n",
           stock_n);
    fflush(stdout);

    for (;;) {
        uint16_t rh;
        uint32_t off, flen;
        ULONGLONG now;
        int progress = 0;
        int n;

        ServiceResets(io, &ResetNoteShown);

        while (vca_net_rx_begin(dev, &rh, &off, &flen) == 1) {
            uint32_t plen = 0;
            uint8_t *p = vca_net_rx_payload(dev, rh, &plen);
            const uint8_t *f = p;
            uint32_t flen_v = plen;

            if (p != NULL && off < plen) {
                f = p + off;
                flen_v = flen;
            }
            /* ARP/DHCP stay with ServeFrame; IP goes to Windows. */
            ServeFrame(dev, frame_buf, p, plen, off, flen, host_mac, &offers,
                       &acks);
            if (f != NULL && vca_tap_inject(tap, f, flen_v) == 1) {
                to_win++;
            }
            RepostRx(dev, rh, stock, stock_n, hdr_va, hdr_pa);
            got++;
            progress = 1;
        }

        n = vca_tap_drain(tap, TapSend, dev);
        if (n > 0) {
            from_win += n;
            progress = 1;
        }

        now = GetTickCount64();
        if (progress) {
            last_rx = now;
        }
        if (now - last_rx >= 30000) {
            SendArpProbe(dev, frame_buf, host_mac);
            probes++;
            last_rx = now;
        }

        {
            uint32_t st = (uint32_t)vca_slot_card_status(&dev->eng->slot);

            if (st != last_status) {
                if (last_status == 0xffffffffu) {
                    printf("node status 0x%02x\n", st);
                } else {
                    printf("node status 0x%02x -> 0x%02x\n", last_status, st);
                }
                last_status = st;
            }
        }

        if (now >= next_stat) {
            printf("%llu s: rx %d  to-win %d  from-win %d  DHCP %d/%d  "
                   "probes %d  peer used_idx %u  status 0x%02x\n",
                   (unsigned long long)((now - start) / 1000), got, to_win,
                   from_win, offers, acks, probes,
                   dev->peer_kvec.hdr->used_idx,
                   (unsigned)vca_slot_card_status(&dev->eng->slot));
            fflush(stdout);
            next_stat = now + 10000;
        }

        if (until != 0 && now >= until) {
            break;
        }
        if (!progress) {
            Sleep(5);
        }
    }

    printf("bridge stopped: rx %d frames, to-win %d, from-win %d\n", got,
           to_win, from_win);
}

int
main(int argc, char **argv)
{
    wchar_t filter[256];
    char narrow[512];
    vca_io_real io;
    const vca_net_io *nio;
    vca_net_io nio_store;
    vca_engine eng;
    vca_net_dev dev;
    vca_offer offer;
    /*
     * The slot the node is actually driving.  Its scan starts at slot 0 of
     * the page and stops at the first live descriptor, so a page left over
     * from a previous run makes the node pick that entry rather than the one
     * we just offered.  Set once below and reused by the data path.
     */
    vca_slot used_slot;
    void *rx_va = NULL, *tx_va = NULL, *kvec_va = NULL;
    void *hdr_va = NULL, *pay_va = NULL;
    uint64_t rx_pa = 0, tx_pa = 0, kvec_pa = 0, hdr_pa = 0, pay_pa = 0;
    ULONG rx_h = 0, tx_h = 0, kvec_h = 0, hdr_h = 0, pay_h = 0;
    int watch = 20;
    int listen_sec = 5;
    int do_send = 0;
    int serve_sec = -1;      /* -1 off, 0 forever, > 0 seconds */
    /*
     * --clear resets whatever slot the page still holds and stops there.  It
     * exists because the page survives a node reboot: after a service is
     * killed, the guest boots with a stale virtio-net whose rings died with
     * that process, probes it, and never gets a working eth0 back.  Clear the
     * page before booting the node, then offer once the guest is up.
     */
    int clear_only = 0;
    /*
     * --tap attaches the link to the Windows stack through Wintun.  It
     * implies --serve: a bridge that exits leaves the node's virtio-net at
     * DRIVER_OK on rings nobody services, and its eth0 dies with it.
     */
    int use_tap = 0;
    /*
     * Addresses of the two ends of the bridged link.  The defaults reproduce
     * the single-node setup; a host running several nodes has to give each
     * its own subnet, because the two ends are what Windows routes between.
     */
    uint8_t host_ip[4] = {10, 0, 2, 2};
    uint8_t node_ip[4] = {10, 0, 2, 15};
    /* Name of the Wintun adapter; also selects its GUID (vca_tap.c). */
    wchar_t tap_name[64] = L"VCA Node";
    int ready = 0;
    int i;
    ULONG err;

    if (argc < 3) {
        printf("usage: t9_runner <DEV> <SUBSYS> [--watch <sec>] "
               "[--listen <sec>] [--send] [--serve [<sec>]] [--tap] "
               "[--host-ip A.B.C.D] [--node-ip A.B.C.D] [--tap-name NAME] "
               "[--clear]\n");
        return 1;
    }
    for (i = 3; i < argc; i++) {
        if (strcmp(argv[i], "--watch") == 0 && i + 1 < argc) {
            watch = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--listen") == 0 && i + 1 < argc) {
            listen_sec = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--send") == 0) {
            do_send = 1;
        } else if (strcmp(argv[i], "--clear") == 0) {
            clear_only = 1;
        } else if (strcmp(argv[i], "--tap") == 0) {
            use_tap = 1;
            serve_sec = 0;
            do_send = 1;
        } else if (strcmp(argv[i], "--host-ip") == 0 && i + 1 < argc) {
            if (!ParseIpv4(argv[++i], host_ip)) {
                printf("FAIL --host-ip wants a dotted IPv4 address\n");
                return 1;
            }
        } else if (strcmp(argv[i], "--node-ip") == 0 && i + 1 < argc) {
            if (!ParseIpv4(argv[++i], node_ip)) {
                printf("FAIL --node-ip wants a dotted IPv4 address\n");
                return 1;
            }
        } else if (strcmp(argv[i], "--tap-name") == 0 && i + 1 < argc) {
            if (MultiByteToWideChar(CP_ACP, 0, argv[++i], -1, tap_name,
                                    (int)ARRAYSIZE(tap_name)) == 0) {
                printf("FAIL --tap-name too long\n");
                return 1;
            }
        } else if (strcmp(argv[i], "--serve") == 0) {
            /*
             * Optional duration: "--serve 60" runs for a minute, a bare
             * "--serve" runs until killed.  Serving implies the data path,
             * which is the whole point of the mode.
             */
            serve_sec = 0;
            if (i + 1 < argc && argv[i + 1][0] != '-') {
                serve_sec = atoi(argv[++i]);
                if (serve_sec <= 0) {
                    serve_sec = 0;
                }
            }
            do_send = 1;
        }
    }

    setvbuf(stdout, NULL, _IONBF, 0);
    memset(&used_slot, 0, sizeof(used_slot));

    /* ServeArp/SendArpProbe read these, so they have to follow the flags. */
    memcpy(ArpHostIp, host_ip, 4);
    memcpy(ArpNodeIp, node_ip, 4);

    _snprintf_s(narrow, sizeof(narrow), _TRUNCATE, "%s&%s", argv[1], argv[2]);
    MultiByteToWideChar(CP_ACP, 0, narrow, -1, filter,
                        (int)ARRAYSIZE(filter));

    /* --- open the endpoint and the aperture ---------------------------- */
    err = vca_io_open(&io, filter);
    if (err != 0) {
        printf("FAIL vca_io_open %lu (no endpoint matching %s)\n", err, narrow);
        return 2;
    }
    printf("port %lu  reg_base 0x%lx  intr_base 0x%lx  peer_intr 0x%lx\n",
           io.PortId, io.RegBase, io.IntrRegBase, io.PeerIntrRegBase);
    printf("BAR2 0x%lx bytes, A-LUT segment 0x%lx\n", io.Bar2Len,
           io.SegmentSize);

    err = vca_io_map_dp(&io);
    if (err != 0) {
        printf("FAIL vca_io_map_dp %lu: the driver has not published a device "
               "page, so the node is not in the LBP state machine\n", err);
        vca_io_close(&io);
        return 3;
    }
    printf("DP mapped at %p  len %lu  logical 0x%llx\n", io.Dp, io.DpLen,
           (unsigned long long)io.DpLogical);

    {
        const uint8_t *dp = (const uint8_t *)io.Dp;
        uint32_t magic = Rd32(dp);
        uint8_t verCard = dp[BP_VERSION_CARD];
        int8_t h2cCfg = (int8_t)dp[BP_H2C_CONFIG_DB];

        printf("bootparam magic 0x%08x (want 0x%08x)  ver_card %u  "
               "h2c_config_db %d\n", magic, VCA_MAGIC, verCard, h2cCfg);
        /*
         * Every run leaves a slot behind, and the node's scan walks them in
         * order.  A stale slot is not inert: it makes the node probe a second
         * virtio-net against vring and kvec addresses that no longer exist.
         * Show the whole page so a stale entry is obvious.
         */
        {
            uint32_t off = VCA_DP_SLOT0_OFFSET;
            int n = 0;

            while (off + sizeof(vca_device_desc) <= io.DpLen && n < 12) {
                const vca_device_desc *c =
                    (const vca_device_desc *)((const uint8_t *)io.Dp + off);
                uint32_t total;

                if (c->type == 0 && c->num_vq == 0 && c->feature_len == 0 &&
                    c->config_len == 0) {
                    break;
                }
                total = vca_total_desc_size(c);
                printf("  slot %d off %u: type %d num_vq %u status 0x%02x "
                       "size %u\n", n, off, c->type, c->num_vq, c->status,
                       total);
                if (total == 0) {
                    break;
                }
                off += total;
                n++;
            }
        }
        if (magic != VCA_MAGIC) {
            printf("FAIL bootparam not initialised by the driver\n");
            vca_io_close(&io);
            return 4;
        }
        if (h2cCfg < 0) {
            printf("FAIL the node has not published h2c_config_db, so vop.ko "
                   "is not up on the card; nothing to ring\n");
            vca_io_close(&io);
            return 5;
        }
    }

    /*
     * Free the page before offering anything: a leftover slot at offset 184
     * shadows every slot behind it for the node's scan, and the node then
     * drives a device whose rings died with the previous process.  See
     * ResetDevicePage() for why zeroing the page alone is not enough.
     */
    nio = vca_io_as_net_io(&io, &nio_store);
    ResetDevicePage(&io, nio, 3000);

    if (clear_only) {
        printf("device page cleared; not offering\n");
        vca_io_close(&io);
        return 0;
    }

    /* --- allocate the host buffers ------------------------------------- */
    err = vca_io_alloc_dma(&io, VCA_RING_MEM_SIZE, &rx_va, &rx_pa, &rx_h);
    if (err == 0) {
        err = vca_io_alloc_dma(&io, VCA_RING_MEM_SIZE, &tx_va, &tx_pa,
                               &tx_h);
    }
    if (err == 0) {
        err = vca_io_alloc_dma(&io, (ULONG)vca_kvec_buf_size(VCA_VRING_ENTRIES),
                               &kvec_va, &kvec_pa, &kvec_h);
    }
    if (err == 0 && do_send) {
        err = vca_io_alloc_dma(&io, 1024, &hdr_va, &hdr_pa, &hdr_h);
        if (err == 0) {
            err = vca_io_alloc_dma(&io, 2048, &pay_va, &pay_pa, &pay_h);
        }
    }
    if (err != 0) {
        printf("FAIL ALLOC_DMA %lu\n", err);
        vca_io_close(&io);
        return 6;
    }
    printf("host rings: rx 0x%llx  tx 0x%llx  kvec 0x%llx\n",
           (unsigned long long)rx_pa, (unsigned long long)tx_pa,
           (unsigned long long)kvec_pa);

    /* --- T9: offer ------------------------------------------------------ */
    ZeroMemory(&offer, sizeof(offer));
    offer.type = VCA_VIRTIO_ID_NET;
    offer.num_vq = VCA_NET_NUM_VQ;
    offer.feature_len = 16;
    offer.config_len = 6;
    offer.offered = VCA_NET_F_MAC | VCA_NET_F_OFFSET_RXBUF | VCA_NET_F_DMA_MAP;
    offer.vring_num[VCA_NET_VQ_RX] = VCA_VRING_ENTRIES;
    offer.vring_num[VCA_NET_VQ_TX] = VCA_VRING_ENTRIES;
    memcpy(offer.mac, (const uint8_t *)io.Dp + BP_MAC_ADDR, 6);
    /*
     * The bootparam MAC is all zero on this bench: the firmware never fills
     * it in, and an all-zero address is not a valid unicast Ethernet address.
     * A guest that adopts it keeps a netdev nobody can send from or to (its
     * ARP source address is unusable), which is one more way for the
     * node->host direction to stay silent for reasons that have nothing to do
     * with the data path.  Derive a locally administered address per port
     * instead: 02:56:43:41:00:<1+port> ("VCA" in the middle bytes).
     */
    if (offer.mac[0] == 0 && offer.mac[1] == 0 && offer.mac[2] == 0 &&
        offer.mac[3] == 0 && offer.mac[4] == 0 && offer.mac[5] == 0) {
        offer.mac[0] = 0x02;
        offer.mac[1] = 0x56;
        offer.mac[2] = 0x43;
        offer.mac[3] = 0x41;
        offer.mac[4] = 0x00;
        offer.mac[5] = (uint8_t)(0x01 + io.PortId);
        printf("bootparam MAC is all zero; deriving 02:56:43:41:00:%02x\n",
               offer.mac[5]);
    }
    printf("offering virtio-net: 2 vq x %u entries, features 0x%llx, "
           "MAC %02x:%02x:%02x:%02x:%02x:%02x\n", VCA_VRING_ENTRIES,
           (unsigned long long)offer.offered, offer.mac[0], offer.mac[1],
           offer.mac[2], offer.mac[3], offer.mac[4], offer.mac[5]);

    /*
     * The three doorbells we ring: config (published by the card), avail and
     * used (ours).  PLX gives 16 lines per port, so the two we allocate sit
     * immediately after whatever the card already took.
     */
    {
        static int8_t h2c[3];
        int8_t cardCfg = (int8_t)((const uint8_t *)io.Dp)[BP_H2C_CONFIG_DB];
        int rc;

        h2c[0] = cardCfg;
        h2c[1] = (int8_t)(cardCfg + 1);
        h2c[2] = (int8_t)(cardCfg + 2);

        nio = vca_io_as_net_io(&io, &nio_store);
        rc = vca_net_offer(&dev, &eng, io.Dp, io.DpLen, &offer, nio, rx_pa,
                           tx_pa, kvec_va, kvec_pa, VCA_VRING_ENTRIES, h2c);
        printf("vca_net_offer -> %d\n", rc);
        if (rc != 0) {
            vca_io_close(&io);
            return 7;
        }

        /*
         * vca_net_offer only publishes the addresses into the DP; it does not
         * own the two ring headers, because the simulator formats them
         * separately (netdev_test does the same two calls).  Without this the
         * rx ring has desc_cursor 0 and num 0, so the very first rx_post is
         * rejected with VCA_NET_NO_ENTRY and no frame can be posted.
         */
        rc = vca_ring_init(&dev.rx, rx_va, VCA_RING_MEM_SIZE,
                           VCA_VRING_ENTRIES);
        if (rc == 0) {
            rc = vca_ring_init(&dev.tx, tx_va, VCA_RING_MEM_SIZE,
                               VCA_VRING_ENTRIES);
        }
        if (rc != 0) {
            printf("FAIL vca_ring_init %d\n", rc);
            vca_io_close(&io);
            return 10;
        }
        printf("host rings formatted: rx %u tx %u entries\n",
               dev.rx.vr.num, dev.tx.vr.num);
    }

    printf("slot at offset %u  card type %d num_vq %u status 0x%02x\n",
           eng.slot.offset, eng.slot.card->type, eng.slot.card->num_vq,
           eng.slot.host->status);

    /* --- announce: ring the config doorbell in the PEER's window -------- */
    {
        int8_t cfg = (int8_t)((const uint8_t *)io.Dp)[BP_H2C_CONFIG_DB];

        printf("ringing config doorbell %d (offset 0x%lx)\n", cfg,
               (unsigned long)(io.RegBase + io.PeerIntrRegBase + 0xC4C));
        if (nio->bell(nio->ctx, cfg) != 0) {
            printf("FAIL doorbell write\n");
        }
    }

    /* --- T11/T12: wait for used_address_updated, ack within 10 s -------- */
    {
        ULONGLONG deadline = GetTickCount64() + (ULONGLONG)watch * 1000;
        int bound = 0;

        while (GetTickCount64() < deadline) {
            /*
             * The node opens every probe with a config->reset() that blocks on
             * our host_ack for up to 10 s, so this loop has to keep answering
             * them or used_address_updated never appears at all.
             */
            ServicedResets += ServiceResets(&io, &ResetNoteShown);

            if (vca_net_poll_ready(&dev) == 1) {
                ready = 1;
                break;
            }

            /*
             * poll_ready refuses to finish until peer_kvec.hdr points at the
             * card's kvec ring: the transmit path posts receive kvecs into
             * that ring, so it has to be addressable first.  The card
             * publishes the ring as a *node* address in our control block
             * (host_ctrl->kvec_buf_address, vop_main.c:733-734), which only
             * becomes a host pointer once an A-LUT entry covers its segment.
             * Bind it here, on the first poll after the card publishes it.
             */
            if (!bound) {
                uint32_t elems = 0;
                uint64_t kpa = vca_slot_card_kvec_pa(&eng.slot, &elems);

                if (kpa != 0 && elems != 0) {
                    uint32_t bytes = (uint32_t)vca_kvec_buf_size(
                        elems < VCA_VRING_ENTRIES ? elems : VCA_VRING_ENTRIES);
                    void *node_mem = vca_io_node_ptr(&io, kpa, bytes);

                    if (node_mem == NULL) {
                        printf("FAIL cannot map the card's kvec ring: node "
                               "0x%llx, %u bytes crosses a segment boundary "
                               "or lies outside BAR2\n",
                               (unsigned long long)kpa, bytes);
                        vca_io_close(&io);
                        return 9;
                    }
                    vca_kvec_attach(&dev.peer_kvec, node_mem, elems);
                    bound = 1;
                    printf("card kvec at node 0x%llx, %u elems -> host %p\n",
                           (unsigned long long)kpa, elems, node_mem);
                }
            }
            Sleep(20);
        }
    }
    if (!ready) {
        printf("FAIL device did not start within %d s\n", watch);
        printf("  card status 0x%02x  used_address_updated %u\n",
               vca_slot_card_status(&eng.slot),
               eng.slot.card_ctrl->used_address_updated);
        /*
         * vdev is written by _vop_add_device() (vop_main.c:751) only after the
         * node registered a virtio device, so it is the single field that
         * separates "the node never looked at this slot" from "it looked, took
         * it, and stopped inside find_vqs".  guest_ack/config_change show the
         * removal handshake if one is in flight.
         */
        printf("  card ctrl vdev 0x%llx config_change %u guest_ack %u "
               "host_ack %u vdev_reset %u\n",
               (unsigned long long)eng.slot.card_ctrl->vdev,
               eng.slot.card_ctrl->config_change,
               eng.slot.card_ctrl->guest_ack,
               eng.slot.card_ctrl->host_ack,
               eng.slot.card_ctrl->vdev_reset);
        printf("  card vring rx 0x%llx tx 0x%llx\n",
               (unsigned long long)vca_slot_card_vring_pa(&eng.slot, 0),
               (unsigned long long)vca_slot_card_vring_pa(&eng.slot, 1));
        {
            uint32_t ke = 0;
            printf("  card kvec 0x%llx elems %u  peer_kvec %s\n",
                   (unsigned long long)vca_slot_card_kvec_pa(&eng.slot, &ke),
                   ke, dev.peer_kvec.hdr != NULL ? "bound" : "NOT bound");
        }
        vca_io_close(&io);
        return 8;
    }
    printf("T13 reached: device started, card kvec 0x%llx\n",
           (unsigned long long)vca_slot_card_kvec_pa(&eng.slot, NULL));

    /*
     * How far did virtnet_probe() actually get?  The card descriptor's status
     * word is written by the node through vop_set_status(); virtio_device_ready()
     * is the last call before try_fill_recv(), so DRIVER_OK (0x04) here means
     * the node reached the point where it should start posting receive
     * buffers, and its absence means it stopped before that.
     */
    printf("features: offered 0x%llx  card-published 0x%llx  "
           "node accepted 0x%llx\n",
           (unsigned long long)offer.offered,
           (unsigned long long)vca_slot_card_features(&eng.slot),
           (unsigned long long)vca_slot_card_accepted(&eng.slot));
    printf("node status 0x%02x (0x07 = ACKNOWLEDGE|DRIVER|DRIVER_OK)  "
           "used_address_updated %u  host status 0x%02x\n",
           vca_slot_card_status(&eng.slot),
           eng.slot.card_ctrl->used_address_updated,
           eng.slot.host->status);
    printf("card ctrl: kvec 0x%llx/%u  c2h db %d/%d/%d  "
           "own kvec send_max %u/%u/%u\n",
           (unsigned long long)eng.slot.card_ctrl->kvec_buf_address,
           eng.slot.card_ctrl->kvec_buf_elems,
           (int)eng.slot.card_ctrl->c2h_vdev_conf_db,
           (int)eng.slot.card_ctrl->c2h_vdev_avail_db,
           (int)eng.slot.card_ctrl->c2h_vdev_used_db,
           dev.own_kvec.hdr->send_max_size[0],
           dev.own_kvec.hdr->send_max_size[1],
           dev.own_kvec.hdr->send_max_size[2]);
    /*
     * The doorbells *we* ring.  h2c_vdev_used_db is the one the node waits on
     * for completions; if this id is wrong the frame lands in its buffer and
     * nothing ever wakes the consumer.
     */
    printf("our doorbells: conf %d  avail %d  used %d (card published %d/%d/%d)\n",
           (int)dev.h2c_db[0], (int)dev.h2c_db[1], (int)dev.h2c_db[2],
           (int)vca_slot_card_h2c_db(&eng.slot, 0),
           (int)vca_slot_card_h2c_db(&eng.slot, 1),
           (int)vca_slot_card_h2c_db(&eng.slot, 2));

    /*
     * Did the node actually fill its RECV queue?  virtnet_probe() calls
     * virtio_device_ready() and then try_fill_recv(), which adds buffers to
     * the RECV virtqueue; the avail index of the card's own vring is the only
     * place that shows up as a number we can read from here.  SPAD[2]=0x400
     * does NOT prove it: set_net_dev_state() runs from vop_find_vqs(), i.e.
     * before virtnet_probe reaches try_fill_recv.
     *
     * T13 only means the card published its vrings; the node still has
     * common_dev_start(), set_net_dev_state(), virtio_device_ready() and
     * try_fill_recv() to run, and how long that takes is not ours to predict.
     * Poll here instead of sampling once: an avail idx of 0 right after T13 is
     * normal, an avail idx of 0 after a few seconds is the real failure.
     */
    {
        /*
         * Read the vring of the slot the *node* is driving, which is the
         * first one in the page, not the one we just offered.  The node's
         * scan walks the page from slot 0 and stops at the first live
         * descriptor, so anything we append later is invisible to it.
         */
        vca_slot first;
        uint32_t off = 0;
        ULONGLONG post = GetTickCount64();
        uint32_t avail_now = 0;

        used_slot = eng.slot;
        if (vca_dp_find_slot((const uint8_t *)io.Dp, io.DpLen, &off) == 0 &&
            vca_slot_decode(&first, (uint8_t *)io.Dp, io.DpLen, off) == 0) {
            used_slot = first;
        }
        if (used_slot.offset != eng.slot.offset) {
            printf("NOTE the node is driving slot at offset %u, not our %u\n",
                   used_slot.offset, eng.slot.offset);
        }

        uint64_t rx_vring = vca_slot_card_vring_pa(&used_slot, VCA_NET_VQ_RX);
        uint32_t bytes = vca_vring_size(VCA_VRING_ENTRIES,
                                        VCA_VIRTIO_RING_ALIGN);
        uint8_t *v = rx_vring
                         ? (uint8_t *)vca_io_node_ptr(&io, rx_vring, bytes)
                         : NULL;

        printf("\ncard RECV vring 0x%llx (%u bytes)\n",
               (unsigned long long)rx_vring, bytes);
        if (v == NULL) {
            printf("  cannot map it through the aperture\n");
        } else {
            vca_vring vr;
            uint16_t k;

            vca_vring_init(&vr, VCA_VRING_ENTRIES, v, VCA_VIRTIO_RING_ALIGN);

            /*
             * Wait for the node to finish probing.  "own kvec idx" is the
             * other half of the same event: vop_kvec_buf_update() runs on the
             * RECV kick that try_fill_recv() issues, so both numbers move
             * together and either one is enough to stop waiting.
             */
            while (vr.avail->idx == 0 && dev.own_kvec.hdr->idx[0] == 0 &&
                   dev.own_kvec.hdr->idx[1] == 0 &&
                   dev.own_kvec.hdr->idx[2] == 0 &&
                   GetTickCount64() - post < 15000) {
                ServicedResets += ServiceResets(&io, &ResetNoteShown);
                Sleep(20);
            }
            avail_now = vr.avail->idx;

            printf("  avail idx %u  used idx %u  (after %llu ms)\n",
                   avail_now, vr.used->idx,
                   (unsigned long long)(GetTickCount64() - post));
            for (k = 0; k < 4u && k < avail_now; k++) {
                uint16_t h = vr.avail->ring[k];
                printf("  avail[%u] head %u  desc addr 0x%llx len %u "
                       "flags 0x%x next %u\n", k, h,
                       (unsigned long long)vr.desc[h].addr, vr.desc[h].len,
                       vr.desc[h].flags, vr.desc[h].next);
            }
            if (avail_now == 0) {
                printf("  the node never posted a receive buffer; check that "
                       "virtnet_probe() reached try_fill_recv()\n");
            }
        }
    }

    /*
     * --- optional data path --------------------------------------------
     * This is what separates "the offer was accepted" from "the aperture
     * works".  Nothing about the bring-up above exercises vca_io_real's
     * move(): T9..T13 only put addresses into a page the card reads with its
     * own DMA.  A frame has to go through the A-LUT window to prove it.
     */
    if (do_send && ready) {
        /*
         * Receive buffers have to be posted in numbers before anything is
         * sent.  The node's DHCP client (if any) broadcasts on its own as soon
         * as eth0 is up, and a single posted buffer is either consumed by that
         * or left pointing at a head we already reported.  This is the opening
         * stock, not a cap: every reused buffer is handed back through
         * RepostRx(), which is what keeps the link from going dry mid-exchange.
         */
        enum { RX_POSTS = 16, RX_LEN = 2048 };
        rx_buf rx[RX_POSTS];
        int posted = 0;
        uint16_t head = 0;
        int ring = -1;
        int sent;
        int got = 0;
        int offers_sent = 0;
        int acks_sent = 0;
        uint8_t *frame_buf;
        int k;
        /* Learned from the node's own traffic: the address to solicit. */
        uint8_t node_ll[16];
        int have_ll = 0;
        uint8_t host_mac[6];
        /*
         * The MAC in the config space is the *node's* (its virtio-net adopts
         * it, as every node frame's source address shows).  The host side of
         * this link needs its own address: a frame whose source MAC equals
         * the receiver's own is dropped by the IPv6 stack and never reaches
         * neighbour discovery.  Same OUI, different last two bytes.
         */
        host_mac[0] = 0x02;
        host_mac[1] = 0x56;
        host_mac[2] = 0x43;
        host_mac[3] = 0x41;
        host_mac[4] = 0x01;
        host_mac[5] = (uint8_t)(0x01 + io.PortId);
        memset(node_ll, 0, sizeof(node_ll));

        printf("\n--- data path ---\n");

        ZeroMemory(rx, sizeof(rx));
        for (k = 0; k < RX_POSTS; k++) {
            rx[k].len = RX_LEN;
            if (vca_io_alloc_dma(&io, rx[k].len, &rx[k].va, &rx[k].pa,
                                 &rx[k].handle) != 0) {
                printf("  WARN alloc_dma[%d] failed, posting %d buffer(s)\n",
                       k, k);
                memset(&rx[k], 0, sizeof(rx[k]));
                break;
            }
            /*
             * Fill with a signature rather than zeros: the node's transfer
             * leaves everything outside the frame untouched, so the pattern
             * shows exactly where it wrote -- and, in particular, whether the
             * offset byte at [0] belongs to this buffer at all.
             */
            memset(rx[k].va, 0xCC, rx[k].len);
            if (vca_net_rx_post(&dev, hdr_pa, hdr_va, 64, rx[k].pa,
                                rx[k].va, rx[k].len) < 0) {
                printf("  WARN rx_post[%d] refused\n", k);
                vca_io_free_dma(&io, rx[k].handle);
                memset(&rx[k], 0, sizeof(rx[k]));
                break;
            }
            posted++;
        }
        printf("posted %d receive buffer(s), %u bytes each\n", posted,
               posted ? RX_LEN : 0u);
        if (posted == 0) {
            printf("FAIL no receive buffer could be posted\n");
            vca_io_close(&io);
            return 12;
        }

        /*
         * Every probe below transmits from this buffer: the neighbour
         * solicitations and the DHCP OFFER.  It is allocated before listening
         * because an OFFER has to go out the moment a DISCOVER is seen -- a
         * DHCP client re-issues DISCOVERs with a fresh xid and ignores an
         * answer to one it has already abandoned.  512 bytes also covers the
         * 316-byte OFFER; the no-offset path rounds the DMA length up to 64.
         */
        frame_buf = (uint8_t *)_aligned_malloc(512, 64);
        if (frame_buf == NULL) {
            printf("FAIL cannot allocate the frame buffer\n");
            vca_io_close(&io);
            return 11;
        }

        /*
         * Resident mode: the bring-up above only proved the link can carry a
         * frame.  Staying here is what keeps the node's eth0 usable -- once
         * this process exits, the rings it published are nobody's to serve.
         */
        if (serve_sec >= 0) {
            if (use_tap) {
                vca_tap_config cfg;
                vca_tap *tap;
                char tap_err[256];

                memset(&cfg, 0, sizeof(cfg));
                /*
                 * The host half is the address ServeArp answers for as the
                 * gateway, and the node half is the address its own config
                 * gives eth0; Windows and the node have to agree on both.
                 *
                 * They come from the command line because one host runs
                 * several nodes: two nodes on the same subnet would both use
                 * the same gateway address, and Windows cannot own one
                 * address on two adapters, so the second node would silently
                 * route through the first one's tunnel.
                 */
                memcpy(cfg.host_ip, host_ip, 4);
                memcpy(cfg.node_ip, node_ip, 4);
                memcpy(cfg.host_mac, host_mac, 6);
                /*
                 * The node's MAC is what its own frames carry, and the ARP
                 * replies we send name it as the peer.  It comes from the
                 * bootparam config space when the node published one; the
                 * fallback matches the OUI the observed traffic uses.
                 */
                cfg.node_mac[0] = 0x02;
                cfg.node_mac[1] = 0x56;
                cfg.node_mac[2] = 0x43;
                cfg.node_mac[3] = 0x41;
                cfg.node_mac[4] = 0x00;
                cfg.node_mac[5] = (uint8_t)(0x01 + io.PortId);
                cfg.adapter_name = tap_name;
                cfg.prefix_len = 24;

                tap = vca_tap_open(&cfg, NULL, tap_err, sizeof(tap_err));
                if (tap == NULL) {
                    printf("FAIL wintun: %s\n", tap_err);
                    _aligned_free(frame_buf);
                    vca_io_close(&io);
                    return 13;
                }
                /*
                 * Creating the adapter is not enough: it comes up with no
                 * address, so Windows neither routes to 10.0.2.15 nor
                 * consumes anything injected into it.  This has to happen
                 * after the interface exists, which is why it is a separate
                 * call.
                 */
                if (vca_tap_configure(tap, tap_err, sizeof(tap_err)) != 1) {
                    printf("WARN wintun address not applied: %s\n", tap_err);
                } else {
                    printf("wintun adapter up: host %u.%u.%u.%u/24 <-> node "
                           "%u.%u.%u.%u\n", host_ip[0], host_ip[1], host_ip[2],
                           host_ip[3], node_ip[0], node_ip[1], node_ip[2],
                           node_ip[3]);
                }
                ServeBridged(&io, &dev, frame_buf, rx, posted, hdr_va, hdr_pa,
                             host_mac, tap, serve_sec);
                vca_tap_close(tap);
            } else {
                ServeLink(&io, &dev, frame_buf, rx, posted, hdr_va, hdr_pa,
                          host_mac, serve_sec);
            }
            _aligned_free(frame_buf);
            for (k = 0; k < RX_POSTS; k++) {
                if (rx[k].va != NULL) {
                    vca_io_free_dma(&io, rx[k].handle);
                }
            }
            printf("\nmoves %llu, bytes %llu\n", io.Moves, io.Bytes);
            vca_io_close(&io);
            return 0;
        }

        /*
         * Listen first.  A node that brought eth0 up on its own is the only
         * source of traffic in this setup, and its frames arrive without any
         * prompt from us; waiting for them is the real test of the
         * node-to-host direction.  A DHCP client's DISCOVER or an IPv6
         * duplicate-address check is the most likely first frame, and both
         * repeat, so a long window is worth having.
         *
         * `idx` is the node's re-post counter: try_fill_recv() hands us a
         * fresh receive buffer every time the node's stack takes one out of
         * its queue.  Movement here means the node's virtio-net is alive and
         * processing, even before any frame of ours reaches it.
         */
        {
            ULONGLONG until = GetTickCount64() + (ULONGLONG)listen_sec * 1000;
            uint16_t last_idx = dev.own_kvec.hdr->idx[0];

            printf("listening %d s (node rx re-post counter starts at %u)\n",
                   listen_sec, last_idx);
            while (GetTickCount64() < until) {
                uint16_t rh;
                uint32_t off, flen;

                if (vca_net_rx_begin(&dev, &rh, &off, &flen) == 1) {
                    uint32_t plen = 0;
                    uint8_t *p = vca_net_rx_payload(&dev, rh, &plen);

                    printf("rx (unsolicited) head %u offset %u frame_len %u, "
                           "buffer[0] = 0x%02x\n", rh, off, flen,
                           p != NULL ? p[0] : 0);
                    if (p != NULL && off + 32 < plen && got < 3) {
                        DumpFrame("  buffer+0  ", p, 32);
                        DumpFrame("  buffer+off", p + off, 32);
                    }
                    /*
                     * Learn the node's link-local address from the traffic it
                     * generates.  Ubuntu forms link-local addresses with
                     * stable-privacy IIDs, so the EUI-64 address derived from
                     * the MAC we published does not exist on the node; a
                     * solicitation for it can never be answered.
                     */
                    if (p != NULL && !have_ll) {
                        if (off < plen &&
                            FrameLinkLocalSrc(p + off, plen - off, node_ll)) {
                            have_ll = 1;
                        } else if (FrameLinkLocalSrc(p, plen, node_ll)) {
                            have_ll = 1;
                        }
                    }
                    /*
                     * Answer the DHCP exchange as it happens.  The node's
                     * DISCOVER is the one probe whose answer it is guaranteed
                     * to act on: the REQUEST comes back on its own, with no
                     * dependence on IPv6 DAD having finished or on an address
                     * we would otherwise have to guess.  Answering inline
                     * matters -- the client re-issues DISCOVERs with a fresh
                     * xid and ignores replies to an abandoned one.
                     */
                    ServeFrame(&dev, frame_buf, p, plen, off, flen, host_mac,
                               &offers_sent, &acks_sent);
                    RepostRx(&dev, rh, rx, RX_POSTS, hdr_va, hdr_pa);
                    got++;
                    continue;
                }
                if (dev.own_kvec.hdr->idx[0] != last_idx) {
                    last_idx = dev.own_kvec.hdr->idx[0];
                    printf("  node re-posted, own idx now %u\n", last_idx);
                }
                Sleep(20);
            }
            if (got == 0) {
                printf("no unsolicited frame in %d s (the node's stack is not "
                       "transmitting on its own)\n", listen_sec);
            }
        }

        /*
         * Provoke a reply.  This tool used to send a gratuitous ARP request
         * (sender IP == target IP), which no stack answers, so "nothing came
         * back" proved nothing about the node->host direction.  A neighbour
         * solicitation is answered by whoever owns the address, and every
         * IPv6-capable interface owns the link-local address derived from its
         * own MAC -- no knowledge of the node's IPv4 configuration needed.
         *
         * Two solicitations: one for the address implied by the MAC we just
         * published, one for the address implied by the all-zero MAC a guest
         * may have registered before this tool started deriving one.
         */
        {
            uint8_t tgt[16];
            uint8_t zero_mac[6];
            uint8_t nsz[62];
            uint32_t len;

            /* frame_buf was allocated before the listen loop; tx_va holds the
             * published TX vring, so the frame cannot be written there. */
            printf("own kvec: idx %u/%u/%u used %u  read %u/%u/%u\n",
                   dev.own_kvec.hdr->idx[0], dev.own_kvec.hdr->idx[1],
                   dev.own_kvec.hdr->idx[2], dev.own_kvec.hdr->used_idx,
                   dev.own_kvec.read_cnt[0], dev.own_kvec.read_cnt[1],
                   dev.own_kvec.read_cnt[2]);

            memset(zero_mac, 0, sizeof(zero_mac));
            for (i = 0; i < 2; i++) {
                const uint8_t *mac = (i == 0) ? offer.mac : zero_mac;

                link_local_from_mac(tgt, mac);
                len = (uint32_t)build_neigh_solicit(nsz, host_mac, tgt);
                memcpy(frame_buf, nsz, len);

                printf("sending NS for fe80::%02x%02x:%02x%02x:%02x%02x:%02x%02x"
                       " (from MAC %02x:%02x:%02x:%02x:%02x:%02x)\n",
                       tgt[8], tgt[9], tgt[10], tgt[11], tgt[12], tgt[13],
                       tgt[14], tgt[15],
                       host_mac[0], host_mac[1], host_mac[2], host_mac[3],
                       host_mac[4], host_mac[5]);

                sent = vca_net_tx_send(&dev, (uint64_t)(uintptr_t)frame_buf,
                                       len, &head, &ring);
                if (sent == 0) {
                    printf("tx_send: the node has posted no receive buffer "
                           "(own kvec idx all zero means vop_kvec_buf_update() "
                           "never ran on the node)\n");
                    break;
                } else if (sent < 0) {
                    printf("FAIL tx_send: the move through the aperture "
                           "failed\n");
                    break;
                }
                printf("tx_send ok - head %u ring %d\n", head, ring);
            }

            /*
             * The two candidates above are derived from MACs.  A node that
             * forms link-local addresses with a stable-privacy IID owns
             * neither, so solicit the address it actually uses.
             */
            if (have_ll) {
                unsigned int n;

                printf("sending NS for the node's own link-local "
                       "fe80::%02x%02x:%02x%02x:%02x%02x:%02x%02x\n",
                       node_ll[8], node_ll[9], node_ll[10], node_ll[11],
                       node_ll[12], node_ll[13], node_ll[14], node_ll[15]);
                for (n = 0; n < 2; n++) {
                    len = (uint32_t)build_neigh_solicit(nsz, host_mac,
                                                        node_ll);
                    memcpy(frame_buf, nsz, len);
                    sent = vca_net_tx_send(&dev,
                                           (uint64_t)(uintptr_t)frame_buf,
                                           len, &head, &ring);
                    if (sent <= 0) {
                        break;
                    }
                    printf("tx_send(ns to node) ok - head %u ring %d\n",
                           head, ring);
                    Sleep(200);
                }
            } else {
                printf("no link-local address seen in the node's frames; only "
                       "the MAC-derived candidates were solicited\n");
            }

            /*
             * The IPv4 counterpart of the solicitation above, and the only
             * probe that directly tests the DHCP lease: if the node applied
             * the ACK it owns 10.0.2.15 and has to answer this.
             */
            if (acks_sent > 0) {
                static const uint8_t srv_ip[4] = {10, 0, 2, 2};
                static const uint8_t off_ip[4] = {10, 0, 2, 15};
                unsigned int n;

                len = (uint32_t)build_arp_request(frame_buf, host_mac,
                                                  srv_ip, off_ip);
                printf("sending ARP who-has 10.0.2.15 tell 10.0.2.2\n");
                for (n = 0; n < 2; n++) {
                    sent = vca_net_tx_send(&dev,
                                           (uint64_t)(uintptr_t)frame_buf,
                                           len, &head, &ring);
                    if (sent <= 0) {
                        break;
                    }
                    Sleep(200);
                }
            }
        }

        /* Whatever the node sends back after our frame lands in a posted
         * buffer, so keep reaping for a while rather than sampling once. */
        if (sent > 0 || offers_sent > 0) {
            ULONGLONG until = GetTickCount64() + 3000;
            ULONGLONG next_stat = 0;
            int consumed = 0;
            int replies = 0;
            /*
             * The receive-side evidence is the card's RECV vring used->idx:
             * the node's vsd thread consumes our used entry and completes the
             * descriptor (vop_kvec_buf_consume -> vca_vringh_complete_kern),
             * which is the only writer of that index.  our own kvec idx is
             * *not* evidence -- try_fill_recv() only posts replacement
             * buffers once the node's queue drops below 75% full
             * (virtnet_poll(), vca_virtio_net.c:735-779), so a probe's worth
             * of frames is consumed without moving it at all.
             */
            uint64_t rxv_pa = vca_slot_card_vring_pa(&used_slot, VCA_NET_VQ_RX);
            vca_vring rxv;
            int have_rxv = 0;

            uint16_t rxv_idx0;

            memset(&rxv, 0, sizeof(rxv));
            if (rxv_pa != 0) {
                uint32_t bytes = vca_vring_size(VCA_VRING_ENTRIES,
                                                VCA_VIRTIO_RING_ALIGN);
                uint8_t *m = (uint8_t *)vca_io_node_ptr(&io, rxv_pa, bytes);

                if (m != NULL) {
                    vca_vring_init(&rxv, VCA_VRING_ENTRIES, m,
                                   VCA_VIRTIO_RING_ALIGN);
                    have_rxv = 1;
                }
            }
            rxv_idx0 = have_rxv ? rxv.used->idx : 0;

            while (GetTickCount64() < until) {
                uint16_t rh;
                uint32_t off, flen;

                if (vca_net_rx_begin(&dev, &rh, &off, &flen) == 1) {
                    uint32_t plen = 0;
                    uint8_t *p = vca_net_rx_payload(&dev, rh, &plen);

                    printf("rx (after send) head %u offset %u frame_len %u\n",
                           rh, off, flen);
                    if (p != NULL && off < plen) {
                        DumpFrame("  frame", p + off, flen);
                    }
                    /*
                     * A frame addressed to the MAC we published is the proof
                     * that host-to-node delivery worked: the node only knows
                     * that address from the config space we offered.
                     */
                    if (p != NULL) {
                        if (off + 6 <= plen &&
                            memcmp(p + off, host_mac, 6) == 0) {
                            replies++;
                            printf("  reply addressed to the host MAC\n");
                        } else if (plen >= 6 &&
                                   memcmp(p, host_mac, 6) == 0) {
                            replies++;
                            printf("  reply addressed to the host MAC\n");
                        }
                        /*
                         * Keep serving the exchange here too: a REQUEST the
                         * client sends after the listen window still has to
                         * be acknowledged, and the REQUEST itself is the
                         * deterministic delivery proof.
                         */
                        ServeFrame(&dev, frame_buf, p, plen, off, flen,
                                   host_mac, &offers_sent, &acks_sent);
                        /* Recycle last: RepostRx() overwrites the buffer. */
                        RepostRx(&dev, rh, rx, RX_POSTS, hdr_va, hdr_pa);
                    }
                    got++;
                    continue;
                }
                /*
                 * The node's vsd thread advancing the guest RECV vring's
                 * used->idx is what proves it took our completion; the
                 * node's own re-post counter may legitimately stay put.
                 */
                if (have_rxv && rxv.used->idx != rxv_idx0) {
                    consumed = 1;
                }
                if (GetTickCount64() >= next_stat) {
                    printf("  %llu ms: own idx %u/%u/%u  peer used_idx %u"
                           "  card rx used %u  node status 0x%02x\n",
                           (unsigned long long)(GetTickCount64() -
                                                (until - 3000)),
                           dev.own_kvec.hdr->idx[0], dev.own_kvec.hdr->idx[1],
                           dev.own_kvec.hdr->idx[2],
                           dev.peer_kvec.hdr->used_idx,
                           have_rxv ? rxv.used->idx : 0u,
                           vca_slot_card_status(&eng.slot));
                    next_stat = GetTickCount64() + 700;
                }
                Sleep(20);
            }
            if (have_rxv) {
                unsigned int u;

                /* The last completions the node's guest rx vq recorded: id is
                 * the descriptor head our kvec entry carried, len the transfer
                 * length we reported.  Both must match what tx_send printed. */
                for (u = 0; u < 4u && u < rxv.used->idx; u++) {
                    uint16_t at = (uint16_t)((rxv.used->idx - 1u - u) %
                                             VCA_VRING_ENTRIES);

                    printf("  used[-%u] id %u len %u\n", u,
                           rxv.used->ring[at].id, rxv.used->ring[at].len);
                }
                /*
                 * The sampling window opens after the sends, so rxv_idx0 may
                 * already include them.  The definitive comparison is against
                 * the used index we wrote into the node's own kvec ring: when
                 * both agree and are non-zero, the card's vsd thread consumed
                 * every completion we published.
                 */
                int all = rxv.used->idx != 0 &&
                          rxv.used->idx == dev.peer_kvec.hdr->used_idx;

                printf("  card RECV used idx %u -> %u, peer used_idx %u (%s)\n",
                       rxv_idx0, rxv.used->idx,
                       dev.peer_kvec.hdr->used_idx,
                       (consumed || all) ? "completions consumed"
                                         : "nothing consumed");
            } else {
                printf("  could not map the card RECV vring; receive-side "
                       "consumption not observable\n");
            }
            /*
             * Read the last buffer back through the same A-LUT the transfer
             * used.  desc[head] is the 10-byte header slot the node posted,
             * desc[head+1] the payload; if the frame really landed there,
             * byte 0 is the offset the receiver is told to reserve and the
             * frame sits at payload+offset.  This separates "the completion
             * reached the node's stack" from "the bytes arrived where the
             * node looks for them".
             */
            if (have_rxv && head < VCA_VRING_ENTRIES) {
                uint64_t ppa = rxv.desc[head + 1u].addr;
                uint32_t plen = rxv.desc[head + 1u].len;
                uint8_t *pm = (uint8_t *)vca_io_node_ptr(&io, ppa, 256);

                printf("  node payload head %u: pa 0x%llx len %u -> %s\n",
                       head, (unsigned long long)ppa, plen,
                       pm != NULL ? "mapped" : "NOT mapped");
                if (pm != NULL) {
                    uint32_t off2 = pm[0];

                    printf("  readback [0] = %u (offset byte)\n", off2);
                    if (off2 < 128u) {
                        DumpFrame("  readback frame", pm + off2, 48);
                    } else {
                        DumpFrame("  readback raw  ", pm, 48);
                    }
                }
            }
            printf("frames addressed to our MAC after the solicitation: %d\n",
                   replies);
        }

        /*
         * Did the node actually take the frame?  Receiving a buffer makes
         * virtnet's RX path hand it to the stack and then call try_fill_recv()
         * again, which posts a replacement through vop_kvec_buf_update() and
         * bumps our own kvec idx.  A frame that was only copied into a buffer
         * leaves that index untouched; a frame the node consumed moves it.
         */
        printf("own kvec after: idx %u/%u/%u used %u  read %u/%u/%u\n",
               dev.own_kvec.hdr->idx[0], dev.own_kvec.hdr->idx[1],
               dev.own_kvec.hdr->idx[2], dev.own_kvec.hdr->used_idx,
               dev.own_kvec.read_cnt[0], dev.own_kvec.read_cnt[1],
               dev.own_kvec.read_cnt[2]);
        printf("received %d frame(s); DHCP exchanges: %d OFFER(s), %d ACK(s)\n",
               got, offers_sent, acks_sent);
        _aligned_free(frame_buf);
        for (k = 0; k < RX_POSTS; k++) {
            if (rx[k].va != NULL) {
                vca_io_free_dma(&io, rx[k].handle);
            }
        }
    }

    printf("\nmoves %llu, bytes %llu\n", io.Moves, io.Bytes);
    printf("done\n");
    vca_io_close(&io);
    return 0;
}
