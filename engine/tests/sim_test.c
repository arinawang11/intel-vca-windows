/*
 * sim_test - host engine <-> card simulator, device page handshake.
 *
 * Timeline mirrored from spec/03-virtio-vop.md §6.1 T9-T13 and the Linux
 * sources quoted in vca_sim.h.  One process plays both sides; every "PA" is
 * just the address of a buffer the test owns.
 */
#include <malloc.h>
#include <stdio.h>
#include <string.h>

#include "vca_net.h"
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

static const uint32_t g_send_max[VCA_KVEC_NUM_RINGS] = {
    VCA_NET_MAX_NORMAL, VCA_NET_MAX_JUMBO, VCA_NET_MAX_BIG
};

static void
test_offer_rejects(void)
{
    char *dp = (char *)_aligned_malloc(VCA_DP_SIZE, 4096);
    vca_engine e;
    vca_offer offer;

    printf("[offer rejects]\n");
    if (dp == NULL) {
        printf("  FAIL  allocation\n");
        Failures++;
        return;
    }

    memset(&offer, 0, sizeof(offer));
    offer.type = VCA_VIRTIO_ID_NET;
    offer.num_vq = 2;
    offer.feature_len = 16;
    offer.config_len = 6;

    memset(dp, 0, VCA_DP_SIZE);
    check("no magic", (unsigned long long)vca_engine_offer(&e, dp, VCA_DP_SIZE,
                                                           &offer, NULL),
          0xFFFFFFFFFFFFFFFEull);

    vca_boot_init(vca_dp_boot(dp), VCA_PROTOCOL_VERSION);
    offer.num_vq = 0;
    check("zero queues",
          (unsigned long long)vca_engine_offer(&e, dp, VCA_DP_SIZE, &offer,
                                               NULL),
          0xFFFFFFFFFFFFFFFFull);
    offer.num_vq = VCA_MAX_VRINGS + 1;
    check("too many queues",
          (unsigned long long)vca_engine_offer(&e, dp, VCA_DP_SIZE, &offer,
                                               NULL),
          0xFFFFFFFFFFFFFFFFull);
    offer.num_vq = 2;
    offer.feature_len = VCA_MAX_FEATURE_LEN + 1;
    check("feature_len too big",
          (unsigned long long)vca_engine_offer(&e, dp, VCA_DP_SIZE, &offer,
                                               NULL),
          0xFFFFFFFFFFFFFFFFull);
    offer.feature_len = 16;
    check("dp too small",
          (unsigned long long)vca_engine_offer(&e, dp, VCA_DP_SIZE - 1, &offer,
                                               NULL),
          0xFFFFFFFFFFFFFFFEull);

    _aligned_free(dp);
}

static void
test_handshake(void)
{
    char *dp = (char *)_aligned_malloc(VCA_DP_SIZE, 4096);
    char *host_ring_mem[2];
    char *card_ring_mem[2];
    char *host_kvec_mem;
    char *card_kvec_mem;
    uint8_t mac[6] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 };
    uint64_t offered = (1ull << VCA_VIRTIO_NET_F_MAC) |
                       (1ull << VCA_VIRTIO_NET_F_OFFSET_RXBUF) |
                       (1ull << VCA_VIRTIO_RING_F_DMA_MAP);
    uint64_t card_accepted = (1ull << VCA_VIRTIO_NET_F_MAC) |
                             (1ull << VCA_VIRTIO_NET_F_OFFSET_RXBUF);
    uint64_t host_accepted = offered;
    uint64_t host_kvec_pa;
    uint32_t host_kvec_elems = 0;
    vca_engine e;
    vca_sim sim;
    vca_sim_io io;
    vca_offer offer;
    vca_kvec_buf host_own;
    vca_kvec_buf card_peer;
    vca_kvec host_iov[2];
    vca_kvec card_iov[2];
    vca_kvec got[2];
    uint8_t host_rx_hdr[sizeof(vca_virtio_net_hdr)];
    uint8_t host_rx_payload[VCA_NET_MAX_NORMAL];
    uint8_t card_rx_hdr[sizeof(vca_virtio_net_hdr)];
    uint8_t card_rx_payload[VCA_NET_MAX_NORMAL];
    uint8_t host_hdr[sizeof(vca_virtio_net_hdr)];
    uint8_t host_buf[VCA_NET_MAX_NORMAL];
    uint8_t card_hdr[sizeof(vca_virtio_net_hdr)];
    uint8_t card_buf[VCA_NET_MAX_NORMAL];
    uint8_t *card_frame = NULL;
    uint8_t *host_frame = NULL;
    vca_net_tx txp;
    uint32_t rx_off = 0;
    uint32_t rx_len = 0;
    uint16_t head = 0;
    uint32_t count = 0;
    uint32_t off = 0;
    int i;

    printf("[device offer]\n");
    host_ring_mem[0] = (char *)_aligned_malloc(VCA_RING_MEM_SIZE, 4096);
    host_ring_mem[1] = (char *)_aligned_malloc(VCA_RING_MEM_SIZE, 4096);
    card_ring_mem[0] = (char *)_aligned_malloc(VCA_RING_MEM_SIZE, 4096);
    card_ring_mem[1] = (char *)_aligned_malloc(VCA_RING_MEM_SIZE, 4096);
    host_kvec_mem = (char *)_aligned_malloc(vca_kvec_buf_size(1024), 4096);
    card_kvec_mem = (char *)_aligned_malloc(vca_kvec_buf_size(1024), 4096);
    card_frame = (uint8_t *)_aligned_malloc(1024, 64);
    host_frame = (uint8_t *)_aligned_malloc(1024, 64);
    if (dp == NULL || host_ring_mem[0] == NULL || host_ring_mem[1] == NULL ||
        card_ring_mem[0] == NULL || card_ring_mem[1] == NULL ||
        host_kvec_mem == NULL || card_kvec_mem == NULL ||
        card_frame == NULL || host_frame == NULL) {
        printf("  FAIL  allocation\n");
        Failures++;
        goto out;
    }

    memset(dp, 0, VCA_DP_SIZE);
    vca_boot_init(vca_dp_boot(dp), VCA_PROTOCOL_VERSION);
    check("boot magic", vca_dp_boot(dp)->magic, VCA_MAGIC);
    check("boot version", vca_dp_boot(dp)->version_host, VCA_PROTOCOL_VERSION);
    check("boot h2c db init", (unsigned long long)(unsigned char)
          vca_dp_boot(dp)->h2c_config_db, 0xff);

    memset(&offer, 0, sizeof(offer));
    offer.type = VCA_VIRTIO_ID_NET;
    offer.num_vq = 2;
    offer.feature_len = 16;
    offer.config_len = 6;
    offer.vring_num[VCA_VRING_INDEX_RECV] = 1024;
    offer.vring_num[VCA_VRING_INDEX_SEND] = 1024;
    offer.offered = offered;
    memcpy(offer.mac, mac, sizeof(mac));

    check("offer", vca_engine_offer(&e, dp, VCA_DP_SIZE, &offer, &off), 0);
    check("slot offset", off, VCA_DP_SLOT0_OFFSET);

    printf("[host publishes the slot]\n");
    check("card type", e.slot.card->type, VCA_VIRTIO_ID_NET);
    check("card num_vq", e.slot.card->num_vq, 2);
    check("card feature_len", e.slot.card->feature_len, 16);
    check("card config_len", e.slot.card->config_len, 6);
    check("card status", e.slot.card->status, 0);
    check("card features", vca_slot_card_features(&e.slot), offered);
    check("card accepted empty", vca_slot_card_accepted(&e.slot), 0);
    check("card recv num", vca_slot_card_vring_num(&e.slot, 0), 1024);
    check("card send num", vca_slot_card_vring_num(&e.slot, 1), 1024);
    check("card recv pa unpublished", vca_slot_card_vring_pa(&e.slot, 0), 0);
    check("card config mac", memcmp(vca_vq_configspace(e.slot.card), mac, 6), 0);
    check("card conf db init", (unsigned long long)(unsigned char)
          vca_slot_card_h2c_db(&e.slot, 0), 0xff);
    check("card avail db init", (unsigned long long)(unsigned char)
          vca_slot_card_h2c_db(&e.slot, 1), 0xff);
    check("card used db init", (unsigned long long)(unsigned char)
          vca_slot_card_h2c_db(&e.slot, 2), 0xff);
    check("card c2h db init", (unsigned long long)(unsigned char)
          vca_slot_card_c2h_db(&e.slot, 0), 0xff);

    check("host mirror type", e.slot.host->type, VCA_VIRTIO_ID_NET);
    check("host mirror mac feature",
          vca_feature_test(vca_vq_features(e.slot.host), VCA_VIRTIO_NET_F_MAC),
          1);
    check("host mirror mac", memcmp(vca_vq_configspace(e.slot.host), mac, 6), 0);
    check("host mirror accepted empty",
          vca_feature_test(vca_vq_features(e.slot.host) + e.slot.host->feature_len,
                           VCA_VIRTIO_NET_F_MAC), 0);
    check("host status", e.slot.host->status, 0);

    /*
     * Host ADD_DEVICE publishes everything before it stores dd->type:
     * vop_copy_dp_entry(), vop_allocate_host_vrings(), vop_common_dev_init()
     * and vop_setup_irqs() all run first (vop_vringh.c:952-1026).  The card
     * then caches the c2h doorbells while scanning.
     */
    printf("[host publishes its resources]\n");
    vca_slot_host_set_features(&e.slot, offered, host_accepted);
    vca_slot_host_set_mac(&e.slot, mac);
    vca_slot_host_set_vring(&e.slot, 0,
                            (uint64_t)(uintptr_t)host_ring_mem[0], 1024);
    vca_slot_host_set_vring(&e.slot, 1,
                            (uint64_t)(uintptr_t)host_ring_mem[1], 1024);
    vca_slot_host_set_kvec(&e.slot, (uint64_t)(uintptr_t)host_kvec_mem, 1024);
    vca_slot_host_set_doorbells(&e.slot, 0x31, 0x32, 0x33);

    check("host offers mac", vca_feature_test(vca_vq_features(e.slot.host),
                                              VCA_VIRTIO_NET_F_MAC), 1);
    check("host accepts dma", vca_feature_test(
          vca_vq_features(e.slot.host) + e.slot.host->feature_len,
          VCA_VIRTIO_RING_F_DMA_MAP), 1);
    check("host recv pa", vca_vq_config(e.slot.host)[0].address,
          (uint64_t)(uintptr_t)host_ring_mem[0]);
    check("host send pa", vca_vq_config(e.slot.host)[1].address,
          (uint64_t)(uintptr_t)host_ring_mem[1]);
    check("card ctrl host kvec", e.slot.card_ctrl->kvec_buf_address,
          (uint64_t)(uintptr_t)host_kvec_mem);
    check("card ctrl c2h conf", (unsigned long long)(unsigned char)
          vca_slot_card_c2h_db(&e.slot, 0), 0x31);

    printf("[card vop probe and hotplug scan]\n");
    vca_sim_boot(&sim, dp, VCA_DP_SIZE, 0x21);
    check("sim boot h2c db", (unsigned long long)(unsigned char)
          vca_boot_h2c_config_db(vca_dp_boot(dp)), 0x21);

    memset(&io, 0, sizeof(io));
    io.h2c_config_db = 0x21;
    io.h2c_db[0] = 0x11;
    io.h2c_db[1] = 0x12;
    io.h2c_db[2] = 0x13;
    io.accepted = card_accepted;
    io.status = VCA_STATUS_ACKNOWLEDGE | VCA_STATUS_DRIVER |
                VCA_STATUS_FEATURES_OK;
    io.kvec_mem = card_kvec_mem;
    io.kvec_num = 1024;
    io.kvec_pa = (uint64_t)(uintptr_t)card_kvec_mem;
    io.send_max = g_send_max;
    for (i = 0; i < 2; i++) {
        io.ring_mem[i] = card_ring_mem[i];
        io.ring_len[i] = VCA_RING_MEM_SIZE;
        io.ring_pa[i] = (uint64_t)(uintptr_t)card_ring_mem[i];
    }
    io.ring_num = 1024;

    check("scan", (unsigned long long)vca_sim_scan(&sim, &io), 0);
    check("scan again is a no-op", (unsigned long long)vca_sim_scan(&sim, &io),
          0);

    check("card status after probe", vca_slot_card_status(&e.slot), 0x0b);
    check("card accepted", vca_slot_card_accepted(&e.slot), card_accepted);
    check("card recv pa", vca_slot_card_vring_pa(&e.slot, 0), io.ring_pa[0]);
    check("card send pa", vca_slot_card_vring_pa(&e.slot, 1), io.ring_pa[1]);
    check("card recv num", vca_slot_card_vring_num(&e.slot, 0), 1024);
    check("h2c conf db", (unsigned long long)(unsigned char)
          vca_slot_card_h2c_db(&e.slot, 0), 0x11);
    check("h2c avail db", (unsigned long long)(unsigned char)
          vca_slot_card_h2c_db(&e.slot, 1), 0x12);
    check("h2c used db", (unsigned long long)(unsigned char)
          vca_slot_card_h2c_db(&e.slot, 2), 0x13);
    check("card kvec pa", vca_slot_card_kvec_pa(&e.slot, &host_kvec_elems),
          io.kvec_pa);
    check("card kvec elems", host_kvec_elems, 1024);
    check("used_address_updated", e.slot.card_ctrl->used_address_updated, 1);
    check("vdev cookie", e.slot.card_ctrl->vdev,
          0x5A5A000000000000ull | off);

    check("card accepted untouched", vca_slot_card_accepted(&e.slot),
          card_accepted);

    /*
     * The host bh (vop_virtio_init_post) runs after the card sets
     * used_address_updated: it resets the vrings, clears the flag and the
     * host core records its final status.
     */
    printf("[host acks the card's vring addresses]\n");
    vca_slot_host_set_status(&e.slot, VCA_STATUS_ACKNOWLEDGE |
                             VCA_STATUS_DRIVER | VCA_STATUS_FEATURES_OK |
                             VCA_STATUS_DRIVER_OK);
    vca_slot_host_ack_used_address(&e.slot);

    check("host status", e.slot.host->status, 0x0f);
    check("used_address acked", e.slot.card_ctrl->used_address_updated, 0);

    printf("[card view of the host]\n");
    check("sim peer accepted", vca_sim_peer_accepted(&sim), host_accepted);
    check("sim peer status", vca_sim_peer_status(&sim), 0x0f);
    check("sim c2h conf", (unsigned long long)(unsigned char)
          vca_sim_c2h_db(&sim, 0), 0x31);
    check("sim c2h avail", (unsigned long long)(unsigned char)
          vca_sim_c2h_db(&sim, 1), 0x32);
    check("sim c2h used", (unsigned long long)(unsigned char)
          vca_sim_c2h_db(&sim, 2), 0x33);
    host_kvec_pa = vca_sim_peer_kvec_pa(&sim, &host_kvec_elems);
    check("sim peer kvec pa", host_kvec_pa,
          (uint64_t)(uintptr_t)host_kvec_mem);
    check("sim peer kvec elems", host_kvec_elems, 1024);
    check("used address ack seen", vca_sim_used_address_pending(&sim), 0);

    printf("[card vring state]\n");
    check("card recv ring num", sim.ring[0].vr.num, 1024);
    check("card send ring num", sim.ring[1].vr.num, 1024);
    check("card recv avail empty", sim.ring[0].vr.avail->idx, 0);
    check("card kvec indexed", sim.kvec.num, 1024);
    check("card kvec send_max[2]", sim.kvec.hdr->send_max_size[2],
          VCA_NET_MAX_BIG);

    /*
     * Stage B: both sides run their RX ring through the peer's kvec buffer.
     * The host posts its receive buffers into the card's buffer and rings
     * h2c_vdev_avail_db; the card fills them and completes into the host's
     * used ring, which the host reaps.  The card->host direction is the
     * mirror image.
     */
    printf("[kvec exchange: host -> card]\n");
    vca_kvec_format(&host_own, host_kvec_mem, 1024, g_send_max);
    check("map host kvec",
          (unsigned long long)vca_sim_map_host_kvec(&sim, host_kvec_mem, 1024),
          0);
    vca_kvec_attach(&card_peer, card_kvec_mem, 1024);

    host_iov[0].iov_base = host_rx_hdr;
    host_iov[0].iov_len = sizeof(host_rx_hdr);
    host_iov[1].iov_base = host_rx_payload;
    host_iov[1].iov_len = sizeof(host_rx_payload);

    check("host posts two kvecs",
          (unsigned long long)vca_kvec_put(&card_peer, 0x100, host_iov, 2,
                                           VCA_NET_MAX_NORMAL), 0);
    check("card avail doorbell", (unsigned long long)(unsigned char)
          vca_slot_card_h2c_db(&e.slot, 1), 0x12);
    check("card buffer idx", sim.kvec.hdr->idx[0], 2);

    check("card gets", vca_kvec_get(&sim.kvec, 0, &head, got, &count), 1);
    check("card get head", head, 0x100);
    check("card get count", count, 2);
    check("card get iov0 len", got[0].iov_len, sizeof(host_rx_hdr));
    check("card get iov1 len", got[1].iov_len, VCA_NET_MAX_NORMAL);
    check("card get iov1 base", (unsigned long long)got[1].iov_base,
          (unsigned long long)host_rx_payload);

    vca_kvec_put_used(&sim.host_kvec, head,
                      (uint32_t)sizeof(host_rx_hdr) + VCA_NET_MAX_NORMAL);
    check("host used_idx", host_own.hdr->used_idx, 1);
    check("host reaps", vca_kvec_get_used(&host_own, &head, &count), 1);
    check("host reap head", head, 0x100);
    check("host reap len", count,
          (uint32_t)sizeof(host_rx_hdr) + VCA_NET_MAX_NORMAL);
    check("host reap empty", vca_kvec_get_used(&host_own, &head, &count), 0);

    /*
     * Every entry is header + payload.  A short chain is refused so the
     * consumer's read cursor stays in step with the two reserved slots.
     */
    printf("[kvec exchange: short chain rejected]\n");
    check("host posts one kvec",
          (unsigned long long)vca_kvec_put(&card_peer, 0x101, host_iov, 1,
                                           VCA_NET_MAX_NORMAL),
          0xFFFFFFFFFFFFFFFFull);

    printf("[kvec exchange: card -> host]\n");
    card_iov[0].iov_base = card_rx_hdr;
    card_iov[0].iov_len = sizeof(card_rx_hdr);
    card_iov[1].iov_base = card_rx_payload;
    card_iov[1].iov_len = sizeof(card_rx_payload);

    check("card posts two kvecs",
          (unsigned long long)vca_kvec_put(&sim.host_kvec, 0x200, card_iov, 2,
                                           VCA_NET_MAX_NORMAL), 0);
    check("card used doorbell", (unsigned long long)(unsigned char)
          vca_sim_c2h_db(&sim, 2), 0x33);
    check("host buffer idx", host_own.hdr->idx[0], 2);

    check("host gets", vca_kvec_get(&host_own, 0, &head, got, &count), 1);
    check("host get head", head, 0x200);
    check("host get count", count, 2);
    check("host get iov1 base", (unsigned long long)got[1].iov_base,
          (unsigned long long)card_rx_payload);

    vca_kvec_put_used(&card_peer, head,
                      (uint32_t)sizeof(card_rx_hdr) + VCA_NET_MAX_NORMAL);
    check("card used_idx", sim.kvec.hdr->used_idx, 1);
    check("card reaps", vca_kvec_get_used(&sim.kvec, &head, &count), 1);
    check("card reap head", head, 0x200);
    check("card reap len", count,
          (uint32_t)sizeof(card_rx_hdr) + VCA_NET_MAX_NORMAL);

    /*
     * Stage D: a whole frame, using the real offset/alignment rule.  The
     * sender plans the transfer into the receiver's payload iov, writes the
     * offset byte at its first byte, moves the aligned block, and completes
     * with used_len = 10 + frame_len.  The receiver parses byte 0.
     */
    printf("[frame path: card -> host]\n");
    memset(host_hdr, 0xAA, sizeof(host_hdr));
    memset(host_buf, 0, sizeof(host_buf));
    host_iov[0].iov_base = host_hdr;
    host_iov[0].iov_len = sizeof(host_hdr);
    host_iov[1].iov_base = host_buf;
    host_iov[1].iov_len = sizeof(host_buf);

    check("host posts rx buffer",
          (unsigned long long)vca_kvec_put(&card_peer, 0x300, host_iov, 2,
                                           VCA_NET_MAX_NORMAL), 0);
    check("card fetches rx desc", vca_kvec_get(&sim.kvec, 0, &head, got,
                                               &count), 1);
    check("card rx desc count", count, 2);

    for (i = 0; i < 400; i++) {
        card_frame[i] = (uint8_t)(i * 3 + 1);
    }
    check("card tx plan",
          (unsigned long long)vca_net_tx_plan((uint64_t)(uintptr_t)got[1].iov_base,
                                              (uint32_t)got[1].iov_len,
                                              (uint64_t)(uintptr_t)card_frame,
                                              400, 1, &txp), 0);
    check("card tx offset nonzero", txp.offset != 0, 1);
    *(uint8_t *)got[1].iov_base = txp.offset;
    memcpy((uint8_t *)(uintptr_t)txp.dma_dst,
           (const uint8_t *)(uintptr_t)txp.dma_src, txp.dma_len);
    vca_kvec_put_used(&sim.host_kvec, head, txp.used_len);

    check("host reaps frame", vca_kvec_get_used(&host_own, &head, &count), 1);
    check("host reap head", head, 0x300);
    check("host parse",
          (unsigned long long)vca_net_rx_parse(host_buf, count, &rx_off,
                                               &rx_len), 0);
    check("host frame offset", rx_off, txp.offset);
    check("host frame len", rx_len, 400);
    check("host frame bytes", memcmp(host_buf + rx_off, card_frame, 400), 0);
    check("host header untouched",
          host_hdr[0] == 0xAA && host_hdr[9] == 0xAA, 1);

    printf("[frame path: host -> card]\n");
    memset(card_hdr, 0xAA, sizeof(card_hdr));
    memset(card_buf, 0, sizeof(card_buf));
    card_iov[0].iov_base = card_hdr;
    card_iov[0].iov_len = sizeof(card_hdr);
    card_iov[1].iov_base = card_buf;
    card_iov[1].iov_len = sizeof(card_buf);

    check("card posts rx buffer",
          (unsigned long long)vca_kvec_put(&sim.host_kvec, 0x400, card_iov, 2,
                                           VCA_NET_MAX_NORMAL), 0);
    check("host fetches rx desc", vca_kvec_get(&host_own, 0, &head, got,
                                               &count), 1);
    check("host rx desc count", count, 2);

    for (i = 0; i < 400; i++) {
        host_frame[i] = (uint8_t)(i * 5 + 2);
    }
    check("host tx plan",
          (unsigned long long)vca_net_tx_plan((uint64_t)(uintptr_t)got[1].iov_base,
                                              (uint32_t)got[1].iov_len,
                                              (uint64_t)(uintptr_t)host_frame,
                                              400, 1, &txp), 0);
    check("host tx offset nonzero", txp.offset != 0, 1);
    *(uint8_t *)got[1].iov_base = txp.offset;
    memcpy((uint8_t *)(uintptr_t)txp.dma_dst,
           (const uint8_t *)(uintptr_t)txp.dma_src, txp.dma_len);
    vca_kvec_put_used(&card_peer, head, txp.used_len);

    check("card reaps frame", vca_kvec_get_used(&sim.kvec, &head, &count), 1);
    check("card reap head", head, 0x400);
    check("card parse",
          (unsigned long long)vca_net_rx_parse(card_buf, count, &rx_off,
                                               &rx_len), 0);
    check("card frame offset", rx_off, txp.offset);
    check("card frame len", rx_len, 400);
    check("card frame bytes", memcmp(card_buf + rx_off, host_frame, 400), 0);
    check("card header untouched",
          card_hdr[0] == 0xAA && card_hdr[9] == 0xAA, 1);

out:
    _aligned_free(dp);
    _aligned_free(host_ring_mem[0]);
    _aligned_free(host_ring_mem[1]);
    _aligned_free(card_ring_mem[0]);
    _aligned_free(card_ring_mem[1]);
    _aligned_free(host_kvec_mem);
    _aligned_free(card_kvec_mem);
    _aligned_free(card_frame);
    _aligned_free(host_frame);
}

int
main(void)
{
    test_offer_rejects();
    test_handshake();

    printf("\n%s (%d failures)\n", Failures ? "FAILED" : "PASSED", Failures);
    return Failures ? 1 : 0;
}
