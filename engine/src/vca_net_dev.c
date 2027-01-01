/*
 * vca_net_dev.c - host side of one virtio-net device over VOP.
 * See vca_net_dev.h and spec/03-virtio-vop.md §6.1.
 */
#include <string.h>

#ifdef _MSC_VER
#include <intrin.h>
#define VCA_FENCE() _mm_mfence()
#else
#define VCA_FENCE() __sync_synchronize()
#endif

#include "vca_net_dev.h"

/* Ring threshold the caller uses when formatting its own kvec buffer. */
static const uint32_t net_send_max[VCA_KVEC_NUM_RINGS] = {
    VCA_NET_MAX_NORMAL, VCA_NET_MAX_JUMBO, VCA_NET_MAX_BIG
};

int
vca_net_offer(vca_net_dev *dev, vca_engine *eng, void *dp, uint32_t dp_len,
              const vca_offer *offer, const vca_net_io *io,
              uint64_t rx_pa, uint64_t tx_pa, void *own_kvec_mem,
              uint64_t kvec_pa, uint32_t kvec_elems,
              const int8_t h2c_db[3])
{
    uint32_t slot_off = 0;
    int rc;

    if (dev == NULL || eng == NULL || dp == NULL || offer == NULL ||
        io == NULL || io->move == NULL || h2c_db == NULL ||
        own_kvec_mem == NULL) {
        return -1;
    }

    memset(dev, 0, sizeof(*dev));
    dev->eng = eng;
    dev->io = io;
    memcpy(dev->h2c_db, h2c_db, sizeof(dev->h2c_db));

    /*
     * num_vq must be exactly 2: the card rejects anything else outright
     * (vop_main.c:663-666), and virtio-net has no control queue here.
     */
    if (offer->num_vq != VCA_NET_NUM_VQ) {
        return -1;
    }

    rc = vca_engine_offer(eng, dp, dp_len, offer, &slot_off);
    if (rc != 0) {
        return -2;
    }
    if (eng->slot.card->num_vq != VCA_NET_NUM_VQ) {
        return -3;
    }

    vca_kvec_format(&dev->own_kvec, own_kvec_mem, kvec_elems, net_send_max);

    /*
     * Publish the host half.  The card reads vring addresses and the kvec PA
     * only after used_address_updated is set, so ordering inside this block
     * does not matter, but the fences in the accessors do.
     */
    /*
     * Publish the accepted half of the feature bitmap before the card starts
     * probing.  vop_common.c:1264-1268 reads *this* half (desc_peer is the
     * host descriptor) to pick the transfer mode: with bit 24 clear the card's
     * vsd thread stays in the bounce-buffer path and never writes the offset
     * byte, regardless of what its virtio core accepted.  Leaving the half
     * zero is what made the node transmit unaligned frames while the host
     * expected aligned ones.  The final value is rewritten in poll_ready()
     * once the node's accepted bitmap is visible.
     */
    vca_slot_host_set_features(&eng->slot, offer->offered, offer->offered);

    vca_slot_host_set_mac(&eng->slot, offer->mac);
    vca_slot_host_set_vring(&eng->slot, VCA_NET_VQ_RX, rx_pa,
                            offer->vring_num[VCA_NET_VQ_RX]);
    vca_slot_host_set_vring(&eng->slot, VCA_NET_VQ_TX, tx_pa,
                            offer->vring_num[VCA_NET_VQ_TX]);
    vca_slot_host_set_kvec(&eng->slot, kvec_pa, kvec_elems);
    vca_slot_host_set_doorbells(&eng->slot, h2c_db[0], h2c_db[1], h2c_db[2]);
    vca_slot_host_set_status(&eng->slot,
                             VCA_STATUS_ACKNOWLEDGE | VCA_STATUS_DRIVER);
    return 0;
}

int
vca_net_poll_ready(vca_net_dev *dev)
{
    vca_slot *s;
    uint64_t kvec_pa;
    uint32_t kvec_elems = 0;

    if (dev == NULL || dev->eng == NULL) {
        return -1;
    }
    if (dev->started) {
        return 0;
    }
    s = &dev->eng->slot;

    /*
     * Match the placement mode the node actually negotiated.  Sampling it
     * here (and not once at offer time) matters: the accepted bitmap is only
     * published by the node's virtio core during find_vqs.
     *
     * The host descriptor's accepted half has to carry the same bit: the
     * node's vsd thread reads it in common_dev_init_mode() to choose between
     * aligned and bounce-buffer transfers.  offer() wrote a provisional copy;
     * this is the negotiated one, and it also covers a node that accepted a
     * different set than it advertised.
     */
    {
        uint64_t accepted = vca_slot_card_accepted(s);

        dev->offset_rxbuf = (accepted & VCA_NET_F_OFFSET_RXBUF) != 0;
        vca_slot_host_set_accepted(s, accepted);
    }

    /*
     * The card writes the kvec PA into *our* control block (host_ctrl), not
     * the card one, because it is describing its own buffer in the slot half
     * the host reads.  vop_main.c:733-734 does exactly that.
     */
    kvec_pa = vca_slot_card_kvec_pa(s, &kvec_elems);
    if (kvec_pa == 0 || kvec_elems == 0) {
        return 0;
    }

    /*
     * The card allocates the doorbells the host must ring and publishes them
     * in its own control block's h2c_* fields (vop_main.c:701-727); the host
     * reads them from there (vop_vringh.c:87 rings via h2c_vdev_used_db).
     * c2h_vdev_* is the opposite direction -- the ids *we* write for the card
     * to ring us -- so reading it back would only echo our own numbers.
     */
    dev->h2c_db[0] = vca_slot_card_h2c_db(s, 0);
    dev->h2c_db[1] = vca_slot_card_h2c_db(s, 1);
    dev->h2c_db[2] = vca_slot_card_h2c_db(s, 2);

    /*
     * Acknowledge the address update unconditionally: the card spins on this
     * for 10 s and then fails the probe, so it must clear even when nothing
     * else here can proceed yet.
     */
    vca_slot_host_ack_used_address(s);

    if (vca_slot_card_vring_pa(s, VCA_NET_VQ_RX) == 0 ||
        vca_slot_card_vring_pa(s, VCA_NET_VQ_TX) == 0) {
        return 0;
    }

    /*
     * The peer buffer is only addressable once the caller has mapped it; the
     * simulator hands us the memory, the real backend ioremaps the PA.  Until
     * then peer_kvec.hdr stays NULL and transmit is refused.
     */
    if (dev->peer_kvec.hdr == NULL) {
        return 0;
    }

    /*
     * The node side gates its whole data path on *our* status word:
     * vop_notify_peer() (card side) checks `card_card_device_ready()`, which
     * reads vdev->desc->status -- the card descriptor the host publishes --
     * and vop_vringh's `host_device_ready()` reads host.dd->status, our
     * mirrored descriptor.  Both must carry DRIVER_OK or
     * vop_kvec_buf_update() never runs and no receive kvec ever reaches us.
     *
     * On the Linux host this happens in virtio_device_ready(), right after
     * find_vqs and before try_fill_recv(); here it belongs at the same point
     * in the sequence: after the card has published its vrings and the kvec
     * ring, and before we wait for posted receive buffers.
     */
    vca_slot_host_set_status(s, VCA_STATUS_ACKNOWLEDGE | VCA_STATUS_DRIVER |
                                VCA_STATUS_DRIVER_OK);
    VCA_FENCE();

    dev->peer_kvec_ready = 1;
    dev->started = 1;
    return 1;
}

/*
 * Host -> node, the way vop_common.c does it.
 *
 * The node's receive buffers do not sit in a vring we can read: virtnet_probe()
 * ends with try_fill_recv(), whose kick calls vop_notify_peer(), which runs
 * vop_kvec_buf_update() and copies the node's receive kvecs into the buffer we
 * advertised in vca_net_offer() -- dev->own_kvec.  So transmit starts by
 * pulling one of those buffers out of our own kvec ring, not out of dev->tx.
 *
 * After the transfer the completion goes into the *node's* used ring (the same
 * buffer we post receive buffers into, dev->peer_kvec), because that is where
 * vop_kvec_buf_consume() on the node looks, and then the h2c used doorbell
 * wakes the node's vsd thread.
 *
 * Returns 1 when a frame was sent, 0 when no receive buffer is available yet
 * or the node's buffer is too small, -1 when a move failed.
 */
int
vca_net_tx_send(vca_net_dev *dev, uint64_t frame_pa, uint32_t frame_len,
                uint16_t *head_out, int *ring_out)
{
    vca_kvec iov[VCA_RING_MAX_DESC];
    vca_net_tx plan;
    uint32_t count = 0;
    uint16_t head = 0;
    uint8_t byte;
    uint32_t ring;

    if (dev == NULL || !dev->started || frame_len == 0 ||
        dev->peer_kvec.hdr == NULL) {
        return 0;
    }

    /*
     * The node sizes each posted buffer by class, and the poster picks the
     * ring from that size (get_ring_id_write): 1774 -> ring 0, 9274 -> ring 1,
     * 65810 -> ring 2.  A freshly probed node fills all three, so try them in
     * order rather than assuming the normal-MTU one.
     */
    for (ring = 0; ring < VCA_KVEC_NUM_RINGS; ring++) {
        if (vca_kvec_get(&dev->own_kvec, ring, &head, iov, &count) == 1) {
            break;
        }
    }
    if (ring == VCA_KVEC_NUM_RINGS) {
        return 0;
    }
    /* Two slots per entry (header, payload); a merged single slot is unusable. */
    if (count < 2 || iov[1].iov_base == NULL || iov[1].iov_len == 0) {
        return 0;
    }

    if (vca_net_tx_plan((uint64_t)(uintptr_t)iov[1].iov_base,
                        (uint32_t)iov[1].iov_len, frame_pa, frame_len,
                        dev->offset_rxbuf, &plan) != 0) {
        return 0;
    }

    if (dev->io == NULL || dev->io->move == NULL) {
        return -1;
    }
    if (dev->io->move(dev->io->ctx, plan.dma_dst, plan.dma_src,
                      plan.dma_len) != 0) {
        return -1;
    }

    /*
     * Offset last, so the node never reads a half-written frame.  The
     * no-offset mode leaves the frame start alone: its byte 0 is the
     * destination MAC, not a placement hint.
     */
    if (plan.offset != 0) {
        byte = plan.offset;
        if (dev->io->move(dev->io->ctx, plan.dst_head,
                          (uint64_t)(uintptr_t)&byte, 1) != 0) {
            return -1;
        }
    }

    vca_kvec_put_used(&dev->peer_kvec, head, plan.used_len);
    /* Flush the posted write to the node's used_idx before ringing for it. */
    {
        volatile uint16_t *used_idx = &dev->peer_kvec.hdr->used_idx;
        (void)*used_idx;
    }
    if (dev->io->bell != NULL) {
        (void)dev->io->bell(dev->io->ctx, dev->h2c_db[2]);
    }

    if (head_out != NULL) {
        *head_out = head;
    }
    if (ring_out != NULL) {
        *ring_out = (int)ring;
    }
    return 1;
}

uint16_t
vca_net_tx_begin(vca_net_dev *dev, uint64_t frame_pa, uint32_t frame_len,
                 vca_net_tx *plan)
{
    vca_kvec iov[VCA_RING_MAX_DESC];
    uint32_t count = 0;
    uint16_t head;

    if (dev == NULL || plan == NULL || !dev->started ||
        !dev->peer_kvec_ready || frame_len == 0) {
        return VCA_NET_NO_ENTRY;
    }
    /* vca_ring_peek returns 1 when it produced an entry, 0 when empty. */
    if (vca_ring_peek(&dev->tx, &head, iov, &count) != 1 || count < 2) {
        return VCA_NET_NO_ENTRY;
    }

    /*
     * iov[1] is the frame buffer the peer published through the kvec ring;
     * on real hardware iov_base is a node physical address, not a pointer.
     * iov[0] is the 10-byte virtio header, which never crosses the link
     * (vop_common.c:875-885 skips it) -- the frame itself is what moves.
     */
    if (vca_net_tx_plan((uint64_t)(uintptr_t)iov[1].iov_base,
                        (uint32_t)iov[1].iov_len, frame_pa, frame_len,
                        dev->offset_rxbuf, plan) != 0) {
        /* Too small a peer buffer, or the offset would exceed 127. */
        return VCA_NET_NO_ENTRY;
    }
    return head;
}

int
vca_net_tx_commit(vca_net_dev *dev, const vca_net_tx *plan, uint16_t head)
{
    vca_kvec consumed[VCA_RING_MAX_DESC];
    uint32_t count = 0;
    uint16_t popped = 0;
    uint8_t byte;

    if (dev == NULL || plan == NULL || dev->io == NULL ||
        dev->io->move == NULL) {
        return -1;
    }

    if (dev->io->move(dev->io->ctx, plan->dma_dst, plan->dma_src,
                      plan->dma_len) != 0) {
        return -1;
    }

    /*
     * Offset goes in last, at the very first byte of the receiver's payload
     * buffer, so a receiver that polls it never reads a frame that is only
     * half there (vop_common.c:810-819).  It is a single byte, not part of
     * the moved block: dma_dst is 64-byte aligned and starts after it.
     */
    if (plan->offset != 0) {
        byte = plan->offset;
        if (dev->io->move(dev->io->ctx, plan->dst_head,
                          (uint64_t)(uintptr_t)&byte, 1) != 0) {
            return -1;
        }
    }

    vca_kvec_put_used(&dev->peer_kvec, head, plan->used_len);
    if (dev->io->bell != NULL) {
        (void)dev->io->bell(dev->io->ctx, dev->h2c_db[2]);
    }

    /*
     * Consume the entry we planned against.  tx_begin() only peeked, so
     * last_avail still points at it; without this pop the same avail entry
     * would be re-planned forever and the ring would never drain.
     */
    if (vca_ring_pop(&dev->tx, &popped, consumed, &count) == 1) {
        vca_ring_complete(&dev->tx, popped, plan->used_len);
    } else {
        vca_ring_complete(&dev->tx, head, plan->used_len);
    }
    return 0;
}

/*
 * Find the posted entry a completion refers to.  The completion carries only
 * the head index; the payload address has to come from the descriptor chain
 * we recorded when the buffer was posted.  The entry is located by scanning
 * the ring's descriptor array directly, because the populate cursor and the
 * completion cursor move independently and the head index alone may already
 * have been recycled.
 */
static int
find_posted(vca_net_dev *dev, uint16_t head, vca_kvec out[VCA_RING_MAX_DESC])
{
    uint32_t num = dev->rx.vr.num;
    uint32_t i;

    for (i = 0; i < num; i++) {
        const vca_vring_desc *d = &dev->rx.vr.desc[i];
        const vca_vring_desc *p;

        if ((d->flags & VCA_VRING_DESC_F_NEXT) == 0) {
            continue;
        }
        if ((uint16_t)i != head) {
            continue;
        }
        p = &dev->rx.vr.desc[d->next % num];
        /*
         * desc[].addr is the address we handed the node, which is a DMA
         * address, not a pointer: the buffer is a host common buffer, and
         * BAR2 is an aperture onto *node* memory, so translating this address
         * would read whatever node segment happens to sit there.  The host
         * pointer the poster gave us is the only correct way back.
         */
        out[0].iov_base = dev->posted_va[i][0];
        out[1].iov_base = dev->posted_va[i][1];
        out[0].iov_len = d->len;
        out[1].iov_len = p->len;
        return (out[0].iov_base != NULL && out[1].iov_base != NULL) ? 1 : 0;
    }
    return 0;
}

int
vca_net_rx_begin(vca_net_dev *dev, uint16_t *head, uint32_t *offset,
                 uint32_t *frame_len)
{
    vca_kvec iov[VCA_RING_MAX_DESC];
    uint16_t h = 0;
    uint32_t len = 0;

    if (dev == NULL || head == NULL || offset == NULL || frame_len == NULL) {
        return -1;
    }
    if (!dev->started) {
        return 0;
    }

    /*
     * Completions arrive on our own kvec used ring, not on dev->rx: that ring
     * is the one we *fill* when posting buffers, so its avail index never
     * moves for received data.  dev->rx serves only as the record of which
     * buffer each head refers to.
     */
    if (vca_kvec_get_used(&dev->own_kvec, &h, &len) != 1) {
        return 0;
    }
    *head = h;

    /*
     * The node has finished with this head, so the descriptors it owned go
     * back to dev->rx now.  Without this the accounting only ever grows and
     * vca_ring_add() refuses every later post once it reaches num - which is
     * what wedged the link after exactly num/2 frames, since each post takes
     * two descriptors.
     *
     * Releasing here rather than in RepostRx() also covers the caller that
     * does not re-post: the descriptor belongs to the completed transfer, not
     * to whatever buffer the caller chooses to hand back next.
     */
    vca_ring_release(&dev->rx, h);

    if (!find_posted(dev, h, iov) || iov[1].iov_base == NULL) {
        *offset = 0;
        *frame_len = (len > sizeof(vca_virtio_net_hdr))
                         ? len - (uint32_t)sizeof(vca_virtio_net_hdr)
                         : 0;
        return 1;
    }

    /*
     * Without the offset feature there is no placement hint: the sender put
     * the frame at the start of the payload buffer.  Reading byte 0 as an
     * offset would turn the destination MAC into a bogus reservation and
     * hand the caller a frame that starts mid-header.
     */
    if (!dev->offset_rxbuf) {
        *offset = 0;
        *frame_len = (len > (uint32_t)iov[0].iov_len)
                         ? len - (uint32_t)iov[0].iov_len
                         : 0;
        return 1;
    }

    /*
     * The sender wrote the offset byte into our payload buffer, so byte 0 of
     * iov[1] is the only place it exists; the header slot iov[0] is local
     * scratch.  vca_net_rx_parse logs a zero offset but keeps going, and so
     * do we: a malformed offset is not a reason to drop the completion.
     *
     * The split between header and frame comes from the descriptor we posted:
     * the peer adds that slot's length to the completion, whatever we made it
     * (t9_runner uses 64 bytes, the reference 10), so assuming the canonical
     * 10 reports every frame too long by the difference.
     */
    if (vca_net_rx_parse_hdr((const uint8_t *)iov[1].iov_base, len,
                             (uint32_t)iov[0].iov_len, offset,
                             frame_len) != 0) {
        *offset = 0;
        *frame_len = (len > (uint32_t)iov[0].iov_len)
                         ? len - (uint32_t)iov[0].iov_len
                         : 0;
    }
    return 1;
}

uint8_t *
vca_net_rx_payload(vca_net_dev *dev, uint16_t head, uint32_t *len)
{
    vca_kvec iov[VCA_RING_MAX_DESC];

    if (dev == NULL || len == NULL) {
        return NULL;
    }
    if (!find_posted(dev, head, iov) || iov[1].iov_base == NULL) {
        return NULL;
    }
    *len = (uint32_t)iov[1].iov_len;
    return iov[1].iov_base;
}

int
vca_net_rx_post(vca_net_dev *dev, uint64_t hdr_pa, void *hdr_va,
                uint32_t hdr_len, uint64_t payload_pa, void *payload_va,
                uint32_t payload_len)
{
    vca_kvec iov[2];
    uint16_t head;

    if (dev == NULL || !dev->peer_kvec_ready || payload_len == 0) {
        return -1;
    }
    iov[0].iov_base = (void *)(uintptr_t)hdr_pa;
    iov[0].iov_len = hdr_len;
    iov[1].iov_base = (void *)(uintptr_t)payload_pa;
    iov[1].iov_len = payload_len;

    /*
     * Record the buffer locally first: the completion that comes back names
     * only this head, so without the record there is no way to find the
     * payload again and parse the offset byte.
     */
    head = vca_ring_add(&dev->rx, hdr_pa, hdr_len, payload_pa, payload_len);
    if (head == 0xFFFFu) {
        return -1;
    }
    if (head < VCA_VRING_ENTRIES) {
        dev->posted_va[head][0] = (uint8_t *)hdr_va;
        dev->posted_va[head][1] = (uint8_t *)payload_va;
    }
    return vca_kvec_put(&dev->peer_kvec, head, iov, 2, payload_len);
}
