/*
 * netdev_test - bring-up (T9-T13) and the frame path through vca_net_dev.
 *
 * Same shape as sim_test: one process plays both sides, every "PA" is the
 * address of a buffer the test owns, and the transport's move() is memcpy.
 */
#include <malloc.h>
#include <stdio.h>
#include <string.h>

#include "vca_net_dev.h"
#include "vca_sim.h"

static int Failures;

static void
check(const char *what, unsigned long long got, unsigned long long want)
{
    if (got == want) {
        printf("  ok    %-46s 0x%llx\n", what, got);
    } else {
        printf("  FAIL  %-46s got 0x%llx, want 0x%llx\n", what, got, want);
        Failures++;
    }
}

static int
test_move(void *ctx, uint64_t dst, uint64_t src, uint32_t len)
{
    (void)ctx;
    memcpy((void *)(uintptr_t)dst, (const void *)(uintptr_t)src, len);
    return 0;
}

static int Bells;

static int
test_bell(void *ctx, int8_t db_id)
{
    (void)ctx;
    if (db_id < 0) {
        return 0;
    }
    Bells++;
    return 0;
}

static const vca_net_io g_io = { test_move, test_bell, NULL };

static const uint32_t g_send_max[VCA_KVEC_NUM_RINGS] = {
    VCA_NET_MAX_NORMAL, VCA_NET_MAX_JUMBO, VCA_NET_MAX_BIG
};

int
main(void)
{
    char *dp = (char *)_aligned_malloc(VCA_DP_SIZE, 4096);
    char *host_rx_mem = (char *)_aligned_malloc(VCA_RING_MEM_SIZE, 4096);
    char *host_tx_mem = (char *)_aligned_malloc(VCA_RING_MEM_SIZE, 4096);
    char *host_kvec_mem = (char *)_aligned_malloc(vca_kvec_buf_size(1024), 4096);
    char *card_kvec_mem = (char *)_aligned_malloc(vca_kvec_buf_size(1024), 4096);
    char *card_rx_mem = (char *)_aligned_malloc(VCA_RING_MEM_SIZE, 4096);
    char *card_tx_mem = (char *)_aligned_malloc(VCA_RING_MEM_SIZE, 4096);
    char *card_hdr = (char *)_aligned_malloc(64, 64);
    char *card_pay = (char *)_aligned_malloc(VCA_NET_MAX_NORMAL, 64);
    char *frame = (char *)_aligned_malloc(VCA_NET_MAX_NORMAL, 64);
    char *host_pay = (char *)_aligned_malloc(VCA_NET_MAX_NORMAL, 64);
    static const int8_t h2c[3] = { 0x11, 0x12, 0x13 };
    vca_engine eng;
    vca_net_dev dev;
    vca_sim sim;
    vca_sim_io sio;
    vca_offer offer;
    vca_kvec_buf scratch;
    vca_kvec iov[2];
    vca_net_tx plan;
    uint16_t head = 0;
    uint32_t off = 0;
    uint32_t flen = 0;
    int ring;
    int i;

    /*
     * Unbuffered: when this test dies in the middle, a buffered stdout loses
     * every line written so far and the crash looks like "no output at all".
     */
    setvbuf(stdout, NULL, _IONBF, 0);

    if (dp == NULL || host_rx_mem == NULL || host_tx_mem == NULL ||
        host_kvec_mem == NULL || card_kvec_mem == NULL || card_rx_mem == NULL ||
        card_tx_mem == NULL || card_hdr == NULL || card_pay == NULL ||
        frame == NULL || host_pay == NULL) {
        printf("allocation failed\n");
        return 1;
    }

    printf("[args]\n");
    memset(&dev, 0, sizeof(dev));
    memset(&offer, 0, sizeof(offer));
    check("null dev",
          (unsigned long long)vca_net_offer(NULL, &eng, dp, VCA_DP_SIZE,
                                            &offer, &g_io, 0, 0, NULL, 0, 0,
                                            h2c),
          0xFFFFFFFFFFFFFFFFull);

    printf("[T9: offer]\n");
    memset(dp, 0, VCA_DP_SIZE);
    vca_boot_init(vca_dp_boot(dp), VCA_PROTOCOL_VERSION);

    offer.type = VCA_VIRTIO_ID_NET;
    offer.num_vq = 1;                       /* the card demands exactly 2 */
    offer.feature_len = 16;
    offer.config_len = 6;
    offer.offered = VCA_NET_F_MAC | VCA_NET_F_OFFSET_RXBUF | VCA_NET_F_DMA_MAP;
    offer.mac[0] = 0xFE; offer.mac[1] = 0x00; offer.mac[2] = 0x00;
    offer.mac[3] = 0x00; offer.mac[4] = 0x02; offer.mac[5] = 0x02;
    check("one queue rejected",
          (unsigned long long)vca_net_offer(&dev, &eng, dp, VCA_DP_SIZE,
                                            &offer, &g_io, 0, 0,
                                            host_kvec_mem, 0, 1024, h2c),
          0xFFFFFFFFFFFFFFFFull);

    offer.num_vq = VCA_NET_NUM_VQ;
    offer.vring_num[VCA_NET_VQ_RX] = VCA_VRING_ENTRIES;
    offer.vring_num[VCA_NET_VQ_TX] = VCA_VRING_ENTRIES;
    check("offer two queues",
          (unsigned long long)vca_net_offer(
              &dev, &eng, dp, VCA_DP_SIZE, &offer, &g_io,
              (uint64_t)(uintptr_t)host_rx_mem,
              (uint64_t)(uintptr_t)host_tx_mem,
              host_kvec_mem, (uint64_t)(uintptr_t)host_kvec_mem, 1024, h2c),
          0);
    check("host status", eng.slot.host->status, 0x03);
    check("host rx vring pa", vca_vq_config(eng.slot.host)[VCA_NET_VQ_RX].address,
          (uint64_t)(uintptr_t)host_rx_mem);
    /* Our kvec PA goes into the *card's* control block: that is the buffer
     * the card posts receive descriptors into (vop_vringh.c:887). */
    check("host kvec pa", eng.slot.card_ctrl->kvec_buf_address,
          (uint64_t)(uintptr_t)host_kvec_mem);
    check("host kvec elems", eng.slot.card_ctrl->kvec_buf_elems, 1024);
    check("own kvec ring indexed", dev.own_kvec.num, 1024);
    check("own kvec send_max[2]", dev.own_kvec.hdr->send_max_size[2],
          VCA_NET_MAX_BIG);

    printf("[T11: card publishes its half]\n");
    vca_kvec_format(&scratch, card_kvec_mem, 1024, g_send_max);
    memset(&sio, 0, sizeof(sio));
    sio.h2c_config_db = 0x21;
    sio.h2c_db[0] = 0x31; sio.h2c_db[1] = 0x32; sio.h2c_db[2] = 0x33;
    sio.accepted = VCA_NET_F_MAC | VCA_NET_F_OFFSET_RXBUF;
    sio.status = 0x0f;
    sio.kvec_mem = card_kvec_mem;
    sio.kvec_num = 1024;
    sio.kvec_pa = (uint64_t)(uintptr_t)card_kvec_mem;
    sio.send_max = g_send_max;
    sio.ring_mem[0] = card_rx_mem; sio.ring_len[0] = VCA_RING_MEM_SIZE;
    sio.ring_pa[0] = (uint64_t)(uintptr_t)card_rx_mem;
    sio.ring_mem[1] = card_tx_mem; sio.ring_len[1] = VCA_RING_MEM_SIZE;
    sio.ring_pa[1] = (uint64_t)(uintptr_t)card_tx_mem;
    sio.ring_num = VCA_VRING_ENTRIES;

    vca_sim_boot(&sim, dp, VCA_DP_SIZE, sio.h2c_config_db);
    check("card scan", (unsigned long long)vca_sim_scan(&sim, &sio), 0);
    check("card set used_address_updated",
          vca_sim_used_address_pending(&sim), 1);

    printf("[T12: acknowledge, still waiting for our own buffers]\n");
    /*
     * peer_kvec is not bound yet, so the device must stay unstarted even
     * though the card is ready.  That refusal is what keeps a transmit from
     * writing into an unmapped address.
     */
    check("poll stops short", vca_net_poll_ready(&dev), 0);
    check("used_address_updated cleared",
          vca_sim_used_address_pending(&sim), 0);
    /* The card publishes the doorbells the host rings into h2c_*. */
    check("h2c conf db",
          (unsigned long long)(unsigned char)dev.h2c_db[0], 0x31);
    check("h2c avail db",
          (unsigned long long)(unsigned char)dev.h2c_db[1], 0x32);

    printf("[T13: bind the card's kvec ring, become ready]\n");
    check("map card kvec",
          (unsigned long long)vca_sim_map_host_kvec(&sim, host_kvec_mem, 1024),
          0);
    vca_kvec_attach(&dev.peer_kvec, card_kvec_mem, 1024);
    check("poll becomes ready", vca_net_poll_ready(&dev), 1);
    check("started", dev.started, 1);
    check("peer kvec ready", dev.peer_kvec_ready, 1);

    /*
     * TX: the card has posted a receive buffer, we move one frame into it.
     * The host TX ring entry is (header, frame); only the frame crosses.
     */
    printf("[frame: host -> card]\n");
    memset(card_pay, 0, VCA_NET_MAX_NORMAL);
    check("init host tx ring",
          (unsigned long long)vca_ring_init(&dev.tx, host_tx_mem,
                                            VCA_RING_MEM_SIZE,
                                            VCA_VRING_ENTRIES), 0);
    check("init host rx ring",
          (unsigned long long)vca_ring_init(&dev.rx, host_rx_mem,
                                            VCA_RING_MEM_SIZE,
                                            VCA_VRING_ENTRIES), 0);

    for (i = 0; i < 400; i++) {
        frame[i] = (char)(i * 7 + 3);
    }

    /* The card posts (header, payload); we read it out of its buffer. */
    iov[0].iov_base = card_hdr;
    iov[0].iov_len = sizeof(vca_virtio_net_hdr);
    iov[1].iov_base = card_pay;
    iov[1].iov_len = VCA_NET_MAX_NORMAL;
    ring = vca_kvec_put(&dev.peer_kvec, 0x500, iov, 2, VCA_NET_MAX_NORMAL);
    check("card posted rx buffer", (unsigned long long)ring, 0);
    {
        uint32_t count = 0;
        check("card fetches it", vca_kvec_get(&sim.kvec, 0, &head, iov, &count),
              1);
    }

    /*
     * Post the same buffer back through our peek path: the TX ring entry is
     * ours, so fill it with the card's payload address via the kvec ring the
     * card published to us.
     */
    /*
     * The descriptor carries the buffer's *capacity*, not the frame size: a
     * 400-byte frame needs a destination of at least 400 + 191, so the
     * advertised length is the whole payload buffer.
     */
    check("host tx add",
          (unsigned long long)vca_ring_add(&dev.tx,
              (uint64_t)(uintptr_t)card_hdr,
              (uint32_t)sizeof(vca_virtio_net_hdr),
              (uint64_t)(uintptr_t)card_pay, VCA_NET_MAX_NORMAL) >= 0, 1);

    memset(&plan, 0, sizeof(plan));
    head = vca_net_tx_begin(&dev, (uint64_t)(uintptr_t)frame, 400, &plan);
    check("tx begin ok", head != VCA_NET_NO_ENTRY, 1);
    if (head == VCA_NET_NO_ENTRY) {
        printf("\n%s (%d failure(s))\n", "FAILED", ++Failures);
        return 1;
    }
    check("tx offset nonzero", plan.offset != 0, 1);
    check("tx commit",
          (unsigned long long)vca_net_tx_commit(&dev, &plan, head), 0);
    check("offset byte written", (unsigned char)card_pay[0], plan.offset);
    check("frame landed",
          memcmp(card_pay + plan.offset, frame, 400), 0);
    check("used_len", plan.used_len,
          (uint64_t)sizeof(vca_virtio_net_hdr) + 400);

    /*
     * The real path: the node posts its receive buffers into *our* kvec ring
     * (vop_kvec_buf_update on the RECV queue kick), so a transmit pulls one
     * out of dev.own_kvec rather than out of dev.tx.
     */
    printf("[frame: host -> card through our own kvec]\n");
    memset(card_pay, 0, VCA_NET_MAX_NORMAL);
    iov[0].iov_base = card_hdr;
    iov[0].iov_len = sizeof(vca_virtio_net_hdr);
    iov[1].iov_base = card_pay;
    iov[1].iov_len = VCA_NET_MAX_NORMAL;
    {
        vca_kvec_buf pub;

        /*
         * Same layout as on the wire: the node formats *our* buffer through
         * remote_write_kvecs, i.e. writes into dev.own_kvec's memory.  Do it
         * through a scratch view so own_kvec's own cursors stay untouched.
         */
        vca_kvec_attach(&pub, host_kvec_mem, 1024);
        ring = vca_kvec_put(&pub, 0x600, iov, 2, VCA_NET_MAX_NORMAL);
    }
    check("node posted rx buffer", ring >= 0, 1);
    {
        uint16_t h2 = 0;
        int r2 = -1;
        int bells = Bells;

        Bells = 0;
        check("tx_send through own kvec",
              vca_net_tx_send(&dev, (uint64_t)(uintptr_t)frame, 400, &h2, &r2),
              1);
        check("tx_send head", h2, 0x600);
        check("tx_send ring", r2, 0);
        check("tx_send consumed the entry",
              dev.own_kvec.read_cnt[0], 2);
        check("tx_send offset byte", (unsigned char)card_pay[0] != 0, 1);
        check("tx_send used ring", dev.peer_kvec.hdr->used_idx != 0, 1);
        /* The simulated tx_commit above already consumed slot 0. */
        check("tx_send used head",
              (unsigned long long)vca_kvec_used_ring(
                  dev.peer_kvec.hdr, dev.peer_kvec.num)[
                  dev.peer_kvec.used_write_cnt - 1].head,
              0x600);
        check("tx_send rang the used doorbell", Bells, 1);
        Bells = bells;
    }
    /* Nothing left to send: the ring is drained, so the call must not move. */
    check("tx_send with empty ring",
          vca_net_tx_send(&dev, (uint64_t)(uintptr_t)frame, 400, NULL, NULL),
          0);

    printf("[frame: too small a destination]\n");
    /*
     * A peer buffer that cannot absorb frame + 191 bytes must be refused
     * rather than truncated (vop_common.c:892-906 returns -ENOSPC).
     */
    dev.started = 1;
    iov[1].iov_base = card_pay;
    iov[1].iov_len = 64;                /* far smaller than 400 + 191 */
    ring = vca_kvec_put(&dev.peer_kvec, 0x501, iov, 2, VCA_NET_MAX_NORMAL);
    check("small buffer posted", ring >= 0, 1);
    check("host tx add small",
          (unsigned long long)vca_ring_add(&dev.tx,
              (uint64_t)(uintptr_t)card_hdr,
              (uint32_t)sizeof(vca_virtio_net_hdr),
              (uint64_t)(uintptr_t)card_pay, 64) >= 0, 1);
    head = vca_net_tx_begin(&dev, (uint64_t)(uintptr_t)frame, 400, &plan);
    check("small destination refused", head, VCA_NET_NO_ENTRY);

    printf("[rx post]\n");
    memset(host_pay, 0, VCA_NET_MAX_NORMAL);
    check("post two kvecs",
          (unsigned long long)vca_net_rx_post(
              &dev, (uint64_t)(uintptr_t)card_hdr, card_hdr,
              (uint32_t)sizeof(vca_virtio_net_hdr),
              (uint64_t)(uintptr_t)host_pay, host_pay,
              VCA_NET_MAX_NORMAL) >= 0, 1);
    /*
     * Receive buffers go into the *card's* kvec ring (dev->peer_kvec, the
     * same bytes sim.kvec sees), not into ours: that is the buffer the card
     * reads descriptors from.  Each posted buffer takes two slots, and two
     * earlier posts already went in -- "card posted rx buffer" and the
     * too-small one -- so this third one lands at 6.
     */
    check("card sees idx", dev.peer_kvec.hdr->idx[0], 6);
    /*
     * The card answers "which ring do I take a destination from" with
     * vop_kvec_size_to_ring_id(), which reads this field.  Zero means "no
     * ring known yet", and its fallback is the BIG ring -- so a normal-MTU
     * buffer posted here would never be found.
     */
    check("card sees ring 0 capacity", dev.peer_kvec.hdr->send_max_size[0],
          VCA_NET_MAX_NORMAL);
    check("post with no payload", (unsigned long long)vca_net_rx_post(
              &dev, 0, NULL, 0, 0, NULL, 0),
          0xFFFFFFFFFFFFFFFFull);

    printf("[rx reap]\n");
    /* Nothing has completed yet: the used ring is still empty. */
    check("empty used ring", vca_net_rx_begin(&dev, &head, &off, &flen), 0);

    /*
     * Complete the posted buffer the way the card would: write the sender's
     * offset byte into our payload, then push the head into our used ring.
     */
    {
        uint16_t posted = dev.rx.vr.avail->ring[0];
        uint8_t fake_off = 64;

        memcpy(host_pay, &fake_off, 1);
        vca_kvec_put_used(&dev.own_kvec, posted,
                          (uint32_t)sizeof(vca_virtio_net_hdr) + 400);
    }
    check("reap one", vca_net_rx_begin(&dev, &head, &off, &flen), 1);
    /*
     * The frame comes back through the pointer recorded at post time, not
     * through a translation of the descriptor's DMA address: the buffer is
     * host memory and the aperture only reaches node memory.
     */
    {
        uint32_t plen = 0;
        uint8_t *pay = vca_net_rx_payload(&dev, head, &plen);

        check("reap finds the posted payload", pay == (uint8_t *)host_pay, 1);
        check("reap payload capacity", plen, VCA_NET_MAX_NORMAL);
    }
    check("reap offset", off, 64);
    check("reap frame len", flen,
          (unsigned long long)sizeof(vca_virtio_net_hdr) + 400 -
              sizeof(vca_virtio_net_hdr));
    check("used ring drained", vca_net_rx_begin(&dev, &head, &off, &flen), 0);

    printf("\n%s (%d failure(s))\n", Failures ? "FAILED" : "passed", Failures);
    return Failures ? 1 : 0;
}
