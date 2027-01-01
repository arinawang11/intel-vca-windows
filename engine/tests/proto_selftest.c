/*
 * proto_selftest - runtime verification of the VCA wire layout.
 *
 * The compile-time _Static_asserts in vca_proto.h already pin down the
 * structure sizes.  This program additionally checks the derived numbers
 * the engine will rely on (ring sizes, device page offsets for a concrete
 * virtio-net descriptor, kvec slot addressing) and prints them, so a diff
 * against the Linux driver's own values is easy.
 *
 * Build: build.cmd  (or see engine\build.cmd)
 */
#include <malloc.h>
#include <stdio.h>

#include "vca_proto.h"

static int Failures;

static void
check(const char *what, unsigned long long got, unsigned long long want)
{
    if (got == want) {
        printf("  ok    %-46s %llu\n", what, got);
    } else {
        printf("  FAIL  %-46s got %llu, want %llu\n", what, got, want);
        Failures++;
    }
}

static void
check_layout(void)
{
    printf("[struct layout]\n");
    check("sizeof(vca_device_desc)", sizeof(vca_device_desc), 8);
    check("sizeof(vca_vqconfig)", sizeof(vca_vqconfig), 16);
    check("sizeof(vca_device_ctrl)", sizeof(vca_device_ctrl), 40);
    check("sizeof(vca_bootparam)", sizeof(vca_bootparam), 184);
    check("sizeof(vca_peer_kvec)", sizeof(vca_peer_kvec), 24);
    check("sizeof(vca_peer_used_kiov)", sizeof(vca_peer_used_kiov), 8);
    check("offsetof(bootparam, h2c_config_db)",
          offsetof(vca_bootparam, h2c_config_db), 48);
    check("offsetof(bootparam, blockio_dp)",
          offsetof(vca_bootparam, blockio_dp), 144);
    check("offsetof(bootparam, blockio_ftb_db)",
          offsetof(vca_bootparam, blockio_ftb_db), 152);
    check("offsetof(bootparam, mac_addr)",
          offsetof(vca_bootparam, mac_addr), 156);
    check("offsetof(bootparam, net_config_windows_dma_addr)",
          offsetof(vca_bootparam, net_config_windows_dma_addr), 168);
}

static void
check_vring(void)
{
    vca_vring vr;
    char *buf = (char *)_aligned_malloc(32768, 4096);

    if (buf == NULL) {
        printf("  FAIL  _aligned_malloc\n");
        Failures++;
        return;
    }

    printf("[vring @ 1024 entries, 4 KiB align]\n");
    check("vca_vring_size(1024, 4096)", vca_vring_size(1024, 4096), 28678);

    vca_vring_init(&vr, 1024, buf, 4096);
    check("desc offset", (unsigned long long)((char *)vr.desc - buf), 0);
    check("avail offset", (unsigned long long)((char *)vr.avail - buf), 16384);
    check("used offset", (unsigned long long)((char *)vr.used - buf),
          20480);   /* avail ends at 18438, rounded up to 4 KiB */
    check("used addr % 4096", (unsigned long long)(uintptr_t)vr.used % 4096, 0);

    printf("[vring small rings]\n");
    /* 2 entries: (32 + 10) -> 4096, then 6 + 16. */
    check("vca_vring_size(2, 4096)", vca_vring_size(2, 4096), 4118);
    /* 256 entries: 4096 desc + 518 avail -> 8192, then 6 + 2048. */
    check("vca_vring_size(256, 4096)", vca_vring_size(256, 4096), 10246);

    _aligned_free(buf);
}

static void
check_device_page(void)
{
    static char page[VCA_DP_SIZE];
    vca_device_desc *desc = (vca_device_desc *)page;
    vca_device_ctrl *own;
    vca_device_desc *peer;
    vca_device_ctrl *peerCtrl;
    vca_vqconfig *vq;
    uint8_t *features;
    uint8_t *configspace;

    printf("[virtio-net device page]\n");

    desc->type = VCA_VIRTIO_ID_NET;
    desc->num_vq = 2;
    desc->feature_len = 16;
    desc->config_len = 6;
    desc->status = 0;

    /* The card publishes the same header in the peer half; the host copy is
     * laid out from those fields, exactly like vca_host_device_desc(). */
    peer = vca_peer_desc(desc);
    peer->type = desc->type;
    peer->num_vq = desc->num_vq;
    peer->feature_len = desc->feature_len;
    peer->config_len = desc->config_len;

    check("desc_size", vca_desc_size(desc), 8 + 2 * 16 + 32 + 6);
    check("aligned_desc_size", vca_aligned_desc_size(desc), 80);
    check("total_desc_size", vca_total_desc_size(desc), 2 * (80 + 40));

    vq = vca_vq_config(desc);
    features = vca_vq_features(desc);
    configspace = vca_vq_configspace(desc);
    own = vca_own_ctrl(desc);
    peerCtrl = vca_own_ctrl(peer);

    check("vqconfig offset", (unsigned long long)((char *)vq - page), 8);
    check("features offset", (unsigned long long)((char *)features - page),
          8 + 32);
    check("configspace offset", (unsigned long long)((char *)configspace - page),
          8 + 32 + 32);
    check("own ctrl offset", (unsigned long long)((char *)own - page), 80);
    check("peer desc offset", (unsigned long long)((char *)peer - page), 120);
    check("peer ctrl offset", (unsigned long long)((char *)peerCtrl - page), 200);

    vca_feature_set(features, VCA_VIRTIO_RING_F_DMA_MAP);
    check("feature_test(DMA_MAP)", vca_feature_test(features,
                                                    VCA_VIRTIO_RING_F_DMA_MAP),
          1);
    check("features[3] byte", features[3], 1u << 6);   /* bit 30 */
}

static void
check_kvec(void)
{
    static char kbuf[86016];
    vca_peer_kvec_buf_header *hdr = (vca_peer_kvec_buf_header *)kbuf;
    vca_peer_kvec *slot;
    vca_peer_used_kiov *used;

    printf("[kvec ring, 256 elements]\n");
    check("vca_kvec_buf_size(256)", vca_kvec_buf_size(256),
          (32u + 3u * 256u * 24u + 256u * 8u + 4095u) / 4096u * 4096u);
    check("kvec buf size (page aligned)", vca_kvec_buf_size(256), 24576);
    check("kvec ring fits 86 KiB",
          86016ull >= 32ull + 3ull * 256ull * 24ull + 256ull * 8ull, 1);

    slot = vca_kvec_slot(hdr, 1, 256, 3);
    check("slot(ring 1, idx 3) offset",
          (unsigned long long)((char *)slot - kbuf), 32 + (256 + 3) * 24);

    used = vca_kvec_used_ring(hdr, 256);
    check("used ring offset",
          (unsigned long long)((char *)used - kbuf), 32 + 3 * 256 * 24);
    check("used ring offset % 8",
          (unsigned long long)((char *)used - kbuf) % 8, 0);
}

int
main(void)
{
    check_layout();
    check_vring();
    check_device_page();
    check_kvec();

    printf("\n%s (%d failures)\n", Failures ? "FAILED" : "PASSED", Failures);
    return Failures ? 1 : 0;
}
