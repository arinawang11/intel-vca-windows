/*
 * vca_net_dev.h - host side of one virtio-net device over VOP.
 *
 * This is the piece that was missing between the DP layer (vca_engine.h) and
 * the payload placement rules (vca_net.h): the bring-up sequence that the
 * Linux host performs in vcassd + vop_vringh, and the per-frame transfer that
 * vop_common.c performs once both sides are DRIVER_OK.
 *
 * Bring-up, spec/03-virtio-vop.md §6.1 T9-T13 and vop_vringh.c:
 *
 *   T9   offer the device into the DP, publish host vring PAs, kvec PA and
 *        the three h2c doorbells, then ring the global config doorbell
 *        (_vop_add_device, vop_vringh.c:1198-1245, 952-1026)
 *   T11  the card runs find_vqs and sets used_address_updated
 *   T12  host acknowledges it within 10 s (vop_main.c:522-535); missing that
 *        window leaves the card waiting forever
 *   T13  both sides DRIVER_OK, data path live
 *
 * Frame transfer, vop_common.c:
 *   - transmit: plan the placement into the peer's payload iov
 *     (VCA_OFFSET_RXBUF), write the offset byte, move `dma_len` bytes from
 *     dma_src to dma_dst, then report used_len into the poster's used ring
 *   - receive: reap our own used ring, parse byte 0 of the payload
 *
 * The device owns no memory: buffers, physical addresses and doorbells all
 * come from the caller through vca_net_io, because the real transport is a
 * KMDF common buffer plus an MMIO window, and the simulator is plain memory.
 *
 * License: GPL-2.0-only
 */
#pragma once

#include "vca_engine.h"
#include "vca_kvec.h"
#include "vca_net.h"
#include "vca_vring.h"

#ifdef __cplusplus
extern "C" {
#endif

/* virtio-net queue order in this transport: RX first, TX second. */
#define VCA_NET_VQ_RX               0u
#define VCA_NET_VQ_TX               1u
#define VCA_NET_NUM_VQ              2u

/* Feature bits this host may offer.  vca_virtio_net advertises nothing else:
 * no MRG_RXBUF, no GSO/checksum offload, no CTRL_VQ, no VERSION_1. */
#define VCA_NET_F_MAC               (1ull << 5)
#define VCA_NET_F_OFFSET_RXBUF      (1ull << 24)
#define VCA_NET_F_DMA_MAP           (1ull << 30)

/* Buffer classes come from vca_proto.h: VCA_NET_MAX_NORMAL/JUMBO/BIG. */

/*
 * Transport supplied by the caller.  `move` is the only primitive the data
 * path needs: it shifts bytes between a host address (our own ring buffers)
 * and a node physical address (the card's posted iov), or between two node
 * addresses.  The MMIO backend implements it with memcpy_toio/fromio; the
 * simulator with memcpy.
 */
typedef struct vca_net_io {
    int (*move)(void *ctx, uint64_t dst, uint64_t src, uint32_t len);
    /* Ring one doorbell; id is the value read from the DP control block. */
    int (*bell)(void *ctx, int8_t db_id);
    void *ctx;
} vca_net_io;

/* Everything the card publishes that the host must keep a handle on. */
typedef struct vca_net_dev {
    vca_engine *eng;
    const vca_net_io *io;

    int8_t h2c_db[3];           /* conf, avail, used -- we ring these */
    int8_t c2h_db[3];           /* the card rings these at us */

    vca_ring rx;                /* our RX ring: card produces, we consume */
    vca_ring tx;                /* our TX ring: we produce, card consumes */

    vca_kvec_buf own_kvec;      /* our buffer; the card posts receive buffers */
    vca_kvec_buf peer_kvec;     /* the card's buffer; we post receive buffers */

    /*
     * Host pointers for the buffers handed to vca_net_rx_post(), indexed by
     * descriptor head.  The ring carries the address the *node* uses, which is
     * a DMA address: for a common buffer that is host memory, and it is not
     * reachable through the aperture (BAR2 maps node memory), so it cannot be
     * turned back into a pointer after the fact.  The poster knows both, so
     * the host half is recorded here and the frame is read from it.
     */
    uint8_t *posted_va[VCA_VRING_ENTRIES][VCA_RING_MAX_DESC];

    int peer_kvec_ready;
    int started;

    /*
     * Whether the node accepted VIRTIO_NET_F_OFFSET_RXBUF.  The transport only
     * enters "feature alignment" mode when the peer's accepted bitmap carries
     * the bit (vop_common.c:1267-1271); without it the sender copies the frame
     * to the start of the peer buffer and writes no offset byte.  The two
     * modes are not interchangeable: a frame placed at payload+offset reaches
     * a receiver that expects it at payload+0 as garbage and is dropped, which
     * looks exactly like "the node consumed the completion but nothing
     * arrived".  Set in vca_net_poll_ready() from the card's accepted bits.
     */
    int offset_rxbuf;
} vca_net_dev;

/*
 * Step T9.  Offer a virtio-net device into the DP using `offer`, then publish
 * the host-owned fields.  rx_pa/tx_pa are the node physical addresses of two
 * VCA_RING_MEM_SIZE buffers; kvec_pa is our kvec ring.  `own_kvec_mem` is
 * those same bytes as a host pointer, needed to format the ring header.
 *
 * The caller rings the global config doorbell afterwards; it is not rung here
 * so the caller can publish every slot before announcing any of them.
 *
 * Returns 0, -1 bad arguments, -2 from the offer, -3 when the offered slot
 * does not describe exactly VCA_NET_NUM_VQ queues.
 */
int vca_net_offer(vca_net_dev *dev, vca_engine *eng, void *dp, uint32_t dp_len,
                  const vca_offer *offer, const vca_net_io *io,
                  uint64_t rx_pa, uint64_t tx_pa, void *own_kvec_mem,
                  uint64_t kvec_pa, uint32_t kvec_elems,
                  const int8_t h2c_db[3]);

/*
 * Step T12.  Call whenever the card may have run find_vqs.  Acks
 * used_address_updated and, once the card has published its kvec ring and
 * both vring addresses, binds the TX ring and marks the device started.
 *
 * Returns 1 when the device just became ready, 0 while still waiting, -1 on
 * bad arguments.  Keep calling this for up to the 10 s window the card allows
 * (vop_main.c:522-535).
 */
int vca_net_poll_ready(vca_net_dev *dev);

/*
 * Data path, host -> card.  This is the shape of vop_common.c's transfer():
 * the frame is not described by a vring, it is written into a receive buffer
 * the *node* posted.  Those buffers arrive in our own kvec ring, because on
 * the node `vop_notify_peer()` (the RECV queue kick, which virtnet_probe()
 * performs via try_fill_recv()) turns into `vop_kvec_buf_update()` and copies
 * the node's receive kvecs into the buffer we advertised as
 * `local_write_kvecs` -- i.e. dev->own_kvec.  So:
 *
 *   1. vca_kvec_get(&dev->own_kvec, ...)          pick a posted buffer
 *   2. vca_net_tx_plan()                          place the frame in it
 *   3. move(dma_dst, dma_src, dma_len)            the payload
 *   4. move(dst_head, &offset, 1)                 offset byte, last
 *   5. vca_kvec_put_used(&dev->peer_kvec, ...)    report into the node's
 *                                                 used ring, then ring the
 *                                                 h2c used doorbell
 *
 * vca_net_tx_send() does all five and returns 1 when a frame went out.
 *
 * vca_net_tx_begin()/vca_net_tx_commit() below serve the simulator, where the
 * peer's buffer is published through a local vring instead.  They cannot be
 * used for this path: tx_begin returns a head from dev->tx, while the node
 * expects back the head it put into its own kvec slots.
 */
#define VCA_NET_NO_ENTRY            0xFFFFu

int vca_net_tx_send(vca_net_dev *dev, uint64_t frame_pa, uint32_t frame_len,
                    uint16_t *head, int *ring_id);

uint16_t vca_net_tx_begin(vca_net_dev *dev, uint64_t frame_pa,
                          uint32_t frame_len, vca_net_tx *plan);

/*
 * Perform the planned transfer and report it into the card's used ring.  The
 * caller must have rung the avail doorbell once vca_net_tx_begin returned a
 * head, before or after this call; the card only reads the ring.
 * Returns 0, or -1 when the move failed.
 */
int vca_net_tx_commit(vca_net_dev *dev, const vca_net_tx *plan, uint16_t head);

/*
 * Data path, card -> host.  Reaps one completion from our own kvec used ring,
 * finds the buffer that completion refers to among the entries posted through
 * vca_net_rx_post(), and parses byte 0 of its payload.
 *
 * Returns 1 when a completion was reaped (offset/frame_len filled), 0 when
 * none is pending, -1 on bad arguments.  The caller hands the frame to the
 * network stack and calls vca_net_rx_post() again to hand the buffer back.
 */
int vca_net_rx_begin(vca_net_dev *dev, uint16_t *head, uint32_t *offset,
                     uint32_t *frame_len);

/*
 * The payload buffer a completed `head` refers to, or NULL when the head was
 * not posted through vca_net_rx_post().  The completion carries only the head,
 * so this is how the caller gets at the bytes: the frame starts at
 * payload[offset] and is frame_len bytes long, both as reported by
 * vca_net_rx_begin().  `len` receives the buffer's capacity.
 */
uint8_t *vca_net_rx_payload(vca_net_dev *dev, uint16_t head, uint32_t *len);

/*
 * Post one receive buffer to the card: exactly two kvecs, header then
 * payload, as vop_common.c's data path requires.
 *
 * `*_pa` are the addresses the node will use (DMA addresses, put into the
 * descriptor); `*_va` are the same buffers as host pointers, which is what the
 * host needs to read the frame back out later.  The simulator passes the same
 * value for both.
 *
 * The entry is also recorded in our own RX ring, which is what lets
 * vca_net_rx_begin() find the payload buffer again when the completion comes
 * back carrying only a head index.  Returns the ring index, or -1.
 */
int vca_net_rx_post(vca_net_dev *dev, uint64_t hdr_pa, void *hdr_va,
                    uint32_t hdr_len, uint64_t payload_pa, void *payload_va,
                    uint32_t payload_len);

#ifdef __cplusplus
}
#endif
