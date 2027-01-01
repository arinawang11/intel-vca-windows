/*
 * dp_test - engine DP layer against a simulated card-published device page.
 *
 * The page is built exactly the way vop_copy_dp_entry()/vop_init_device_ctrl()
 * leave it when the card announces a virtio-net device in slot 0: bootparam at
 * offset 0, descriptor at sizeof(vca_bootparam), ctrl blocks at the aligned
 * boundaries.
 */
#include <stdio.h>
#include <string.h>

#include "vca_engine.h"

static int Failures;

static void
check(const char *what, unsigned long long got, unsigned long long want)
{
    if (got == want) {
        printf("  ok    %-44s 0x%llx\n", what, got);
    } else {
        printf("  FAIL  %-44s got 0x%llx, want 0x%llx\n", what, got, want);
        Failures++;
    }
}

static void
check_bytes(const char *what, const void *got, const void *want, size_t len)
{
    if (memcmp(got, want, len) == 0) {
        printf("  ok    %-44s %zu bytes\n", what, len);
    } else {
        printf("  FAIL  %-44s byte mismatch\n", what);
        Failures++;
    }
}

/* Build a card-announced virtio-net slot. */
static void
build_card_page(uint8_t *dp, uint32_t dp_len)
{
    vca_bootparam *boot;
    vca_device_desc *card;
    vca_device_ctrl *card_ctrl;
    vca_device_ctrl *host_ctrl;
    vca_vqconfig *vq;
    uint8_t *features;
    uint8_t *accepted;
    static const uint8_t boot_mac[6] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 };

    memset(dp, 0, dp_len);

    boot = vca_dp_boot(dp);
    boot->magic = VCA_MAGIC;
    boot->version_host = VCA_PROTOCOL_VERSION;
    boot->version_card = VCA_PROTOCOL_VERSION;
    boot->h2c_config_db = 0x2A;
    boot->node_id = 1;
    memcpy(boot->mac_addr, boot_mac, sizeof(boot_mac));

    card = (vca_device_desc *)(dp + VCA_DP_SLOT0_OFFSET);
    card->type = VCA_VIRTIO_ID_NET;
    card->num_vq = 2;
    card->feature_len = 16;
    card->config_len = 6;
    card->status = VCA_STATUS_ACKNOWLEDGE | VCA_STATUS_DRIVER |
                   VCA_STATUS_FEATURES_OK | VCA_STATUS_DRIVER_OK;

    vq = vca_vq_config(card);
    vq[VCA_VRING_INDEX_RECV].address = 0x10000000;
    vq[VCA_VRING_INDEX_RECV].num = VCA_VRING_ENTRIES;
    vq[VCA_VRING_INDEX_SEND].address = 0x10008000;
    vq[VCA_VRING_INDEX_SEND].num = VCA_VRING_ENTRIES;

    features = vca_vq_features(card);
    accepted = features + card->feature_len;
    vca_feature_set(features, VCA_VIRTIO_NET_F_MAC);
    vca_feature_set(features, VCA_VIRTIO_NET_F_OFFSET_RXBUF);
    vca_feature_set(features, VCA_VIRTIO_RING_F_DMA_MAP);
    vca_feature_set(accepted, VCA_VIRTIO_NET_F_MAC);
    vca_feature_set(accepted, VCA_VIRTIO_NET_F_OFFSET_RXBUF);

    /*
     * The card mirrors the descriptor into the host half, exactly like
     * vop_copy_dp_entry() + vca_host_device_desc().  The host rewrites its
     * feature bitmap and status later.
     */
    {
        vca_device_desc *host = vca_peer_desc(card);

        memcpy(host, card, vca_desc_size(card));
        host->status = 0;
        memset(vca_vq_features(host), 0, (size_t)host->feature_len * 2u);
    }

    card_ctrl = vca_own_ctrl(card);
    card_ctrl->h2c_vdev_conf_db = 7;
    card_ctrl->h2c_vdev_avail_db = 8;
    card_ctrl->h2c_vdev_used_db = 9;
    card_ctrl->c2h_vdev_conf_db = -1;
    card_ctrl->c2h_vdev_avail_db = -1;
    card_ctrl->c2h_vdev_used_db = -1;

    host_ctrl = vca_own_ctrl(vca_peer_desc(card));
    host_ctrl->kvec_buf_address = 0x30000000;
    host_ctrl->kvec_buf_elems = 256;
}

static void
test_attach(void)
{
    static uint8_t dp[VCA_DP_SIZE];
    vca_engine eng;
    vca_slot *s = &eng.slot;

    printf("[attach]\n");
    build_card_page(dp, sizeof(dp));
    check("attach", (unsigned long long)vca_engine_attach(&eng, dp, sizeof(dp)), 0);
    check("slot offset", s->offset, VCA_DP_SLOT0_OFFSET);
    check("card ctrl offset", (uint8_t *)s->card_ctrl - dp, 184 + 80);
    check("host desc offset", (uint8_t *)s->host - dp, 184 + 80 + 40);
    check("host ctrl offset", (uint8_t *)s->host_ctrl - dp, 184 + 2 * 80 + 40);
    check("boot h2c_config_db", (unsigned long long)vca_boot_h2c_config_db(eng.boot), 0x2A);

    printf("[card view]\n");
    check("type", s->card->type, VCA_VIRTIO_ID_NET);
    check("status", vca_slot_card_status(s),
          VCA_STATUS_ACKNOWLEDGE | VCA_STATUS_DRIVER |
          VCA_STATUS_FEATURES_OK | VCA_STATUS_DRIVER_OK);
    check("features", vca_slot_card_features(s),
          (1ull << VCA_VIRTIO_NET_F_MAC) |
          (1ull << VCA_VIRTIO_NET_F_OFFSET_RXBUF) |
          (1ull << VCA_VIRTIO_RING_F_DMA_MAP));
    check("accepted", vca_slot_card_accepted(s),
          (1ull << VCA_VIRTIO_NET_F_MAC) |
          (1ull << VCA_VIRTIO_NET_F_OFFSET_RXBUF));
    check("recv vring pa", vca_slot_card_vring_pa(s, VCA_VRING_INDEX_RECV), 0x10000000);
    check("send vring pa", vca_slot_card_vring_pa(s, VCA_VRING_INDEX_SEND), 0x10008000);
    check("recv entries", vca_slot_card_vring_num(s, VCA_VRING_INDEX_RECV), 1024);
    check("h2c conf db", (unsigned long long)vca_slot_card_h2c_db(s, 0), 7);
    check("h2c avail db", (unsigned long long)vca_slot_card_h2c_db(s, 1), 8);
    check("h2c used db", (unsigned long long)vca_slot_card_h2c_db(s, 2), 9);
    check("c2h dB before publish", (unsigned long long)vca_slot_card_c2h_db(s, 0),
          0xFFFFFFFFFFFFFFFFull);

    {
        uint32_t elems = 0;
        check("card kvec pa", vca_slot_card_kvec_pa(s, &elems), 0x30000000);
        check("card kvec elems", elems, 256);
    }
}

static void
test_publish(void)
{
    static uint8_t dp[VCA_DP_SIZE];
    static const uint8_t host_mac[6] = { 0x02, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE };
    vca_engine eng;
    vca_slot *s = &eng.slot;
    vca_device_desc *host;

    printf("[host publish]\n");
    build_card_page(dp, sizeof(dp));
    vca_engine_attach(&eng, dp, sizeof(dp));
    host = s->host;

    check("host mirror type", host->type, VCA_VIRTIO_ID_NET);
    check("host mirror feature_len", host->feature_len, 16);
    check("host mirror status", host->status, 0);

    vca_slot_host_set_features(s,
        (1ull << VCA_VIRTIO_NET_F_MAC) |
        (1ull << VCA_VIRTIO_NET_F_OFFSET_RXBUF) |
        (1ull << VCA_VIRTIO_RING_F_DMA_MAP),
        (1ull << VCA_VIRTIO_NET_F_MAC) |
        (1ull << VCA_VIRTIO_NET_F_OFFSET_RXBUF));

    check("host offers MAC",
          vca_feature_test(vca_vq_features(host), VCA_VIRTIO_NET_F_MAC), 1);
    check("host offers OFFSET_RXBUF",
          vca_feature_test(vca_vq_features(host),
                           VCA_VIRTIO_NET_F_OFFSET_RXBUF), 1);
    check("host offers DMA_MAP",
          vca_feature_test(vca_vq_features(host),
                           VCA_VIRTIO_RING_F_DMA_MAP), 1);
    check("host accepts MAC",
          vca_feature_test(vca_vq_features(host) + host->feature_len,
                           VCA_VIRTIO_NET_F_MAC), 1);
    check("host rejects DMA_MAP",
          vca_feature_test(vca_vq_features(host) + host->feature_len,
                           VCA_VIRTIO_RING_F_DMA_MAP), 0);

    vca_slot_host_set_mac(s, host_mac);
    check_bytes("config space mac", vca_vq_configspace(host), host_mac, 6);

    vca_slot_host_set_vring(s, VCA_VRING_INDEX_RECV, 0xABC000, 1024);
    vca_slot_host_set_vring(s, VCA_VRING_INDEX_SEND, 0xABE000, 1024);
    check("host recv vring pa", vca_vq_config(host)[VCA_VRING_INDEX_RECV].address,
          0xABC000);
    check("host send vring pa", vca_vq_config(host)[VCA_VRING_INDEX_SEND].address,
          0xABE000);
    check("host send entries", vca_vq_config(host)[VCA_VRING_INDEX_SEND].num, 1024);

    vca_slot_host_set_kvec(s, 0x40000000, 1024);
    check("host kvec pa in card ctrl", s->card_ctrl->kvec_buf_address, 0x40000000);
    check("host kvec elems in card ctrl", s->card_ctrl->kvec_buf_elems, 1024);

    vca_slot_host_set_doorbells(s, 11, 12, 13);
    check("c2h conf db", (unsigned long long)vca_slot_card_c2h_db(s, 0), 11);
    check("c2h avail db", (unsigned long long)vca_slot_card_c2h_db(s, 1), 12);
    check("c2h used db", (unsigned long long)vca_slot_card_c2h_db(s, 2), 13);

    vca_slot_host_set_status(s, VCA_STATUS_ACKNOWLEDGE | VCA_STATUS_DRIVER);
    check("host status", host->status,
          VCA_STATUS_ACKNOWLEDGE | VCA_STATUS_DRIVER);
    check("card status untouched", vca_slot_card_status(s),
          VCA_STATUS_ACKNOWLEDGE | VCA_STATUS_DRIVER |
          VCA_STATUS_FEATURES_OK | VCA_STATUS_DRIVER_OK);

    /*
     * Both handshakes the card initiates: it sets the request in its own ctrl
     * block and the host has to write the acknowledgement.  The requests are
     * never cleared from here -- the card clears them itself as part of the
     * same handler (vop_virtio_init_post / vop_virtio_peer_device_reset), so
     * writing them would race the card's teardown.
     */
    s->card_ctrl->used_address_updated = 1;
    s->card_ctrl->vdev_reset = 1;
    vca_slot_host_ack_used_address(s);
    vca_slot_host_ack_reset(s);
    check("used_address_updated acked", s->card_ctrl->used_address_updated, 0);
    check("host_ack written", s->card_ctrl->host_ack, 1);
    check("vdev_reset left to the card", s->card_ctrl->vdev_reset, 1);
}

static void
test_errors(void)
{
    static uint8_t dp[VCA_DP_SIZE];
    vca_engine eng;
    uint32_t offset = 0;
    vca_device_desc *card;
    int rc;

    printf("[errors]\n");

    memset(dp, 0, sizeof(dp));
    rc = vca_engine_attach(&eng, dp, sizeof(dp));
    check("no magic", (unsigned long long)rc, (unsigned long long)-2);

    build_card_page(dp, sizeof(dp));
    vca_dp_boot(dp)->magic = 0xDEADBEEF;
    rc = vca_engine_attach(&eng, dp, sizeof(dp));
    check("bad magic rejected", (unsigned long long)rc, (unsigned long long)-2);

    build_card_page(dp, sizeof(dp));
    vca_dp_boot(dp)->magic = VCA_MAGIC;
    rc = vca_dp_find_slot(dp, sizeof(dp), &offset);
    check("find slot", (unsigned long long)rc, 0);
    check("find slot offset", offset, 184);

    card = (vca_device_desc *)(dp + 184);
    card->num_vq = VCA_MAX_VRINGS + 1;
    rc = vca_dp_find_slot(dp, sizeof(dp), &offset);
    check("num_vq rejected", (unsigned long long)rc, (unsigned long long)-2);

    card->num_vq = 2;
    card->feature_len = 200;
    rc = vca_dp_find_slot(dp, sizeof(dp), &offset);
    check("feature_len rejected", (unsigned long long)rc, (unsigned long long)-2);

    /* An all-zero page has no device: every slot header reads type 0 and
     * steps a fixed 2*(8+40) = 96 bytes. */
    memset(dp, 0, sizeof(dp));
    rc = vca_dp_find_slot(dp, sizeof(dp), &offset);
    check("empty page", (unsigned long long)rc, (unsigned long long)-1);
}

int
main(void)
{
    test_attach();
    test_publish();
    test_errors();

    printf("\n%s (%d failures)\n", Failures ? "FAILED" : "PASSED", Failures);
    return Failures ? 1 : 0;
}
