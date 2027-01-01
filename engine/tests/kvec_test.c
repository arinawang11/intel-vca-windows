/*
 * kvec_test - one process plays both sides over the same kvec buffer.
 *
 * Allocates the buffer the way the host engine will (86,016 B, page aligned),
 * then exercises post/get/completion and the counter wraparound.
 */
#include <malloc.h>
#include <stdio.h>
#include <string.h>

#include "vca_kvec.h"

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
test_layout(void)
{
    char *mem = (char *)_aligned_malloc(vca_kvec_buf_size(1024), 4096);
    vca_kvec_buf k;
    vca_peer_used_kiov *used;

    printf("[layout]\n");
    if (mem == NULL) {
        printf("  FAIL  allocation\n");
        Failures++;
        return;
    }

    vca_kvec_format(&k, mem, 1024, g_send_max);
    check("raw size", vca_kvec_raw_size(1024), 81952);
    check("page-aligned size", vca_kvec_buf_size(1024), 86016);
    check("hdr idx[0]", k.hdr->idx[0], 0);
    check("hdr used_idx", k.hdr->used_idx, 0);
    check("hdr send_max[0]", k.hdr->send_max_size[0], VCA_NET_MAX_NORMAL);
    check("hdr send_max[2]", k.hdr->send_max_size[2], VCA_NET_MAX_BIG);

    used = vca_kvec_used_ring(k.hdr, 1024);
    check("used ring offset", (unsigned long long)((char *)used - mem),
          32 + 3 * 1024 * 24);
    check("slot(2, 5) offset",
          (unsigned long long)((char *)vca_kvec_slot(k.hdr, 2, 1024, 5) - mem),
          32 + (2 * 1024 + 5) * 24);

    _aligned_free(mem);
}

static void
test_ring_choice(void)
{
    printf("[ring choice]\n");
    check("1708 too small", (unsigned long long)vca_kvec_ring_for_size(1708),
          0xFFFFFFFFFFFFFFFFull);
    check("1709 small", (unsigned long long)vca_kvec_ring_for_size(1709), 0);
    check("1774 small", (unsigned long long)vca_kvec_ring_for_size(1774), 0);
    check("9208 small", (unsigned long long)vca_kvec_ring_for_size(9208), 0);
    check("9209 jumbo", (unsigned long long)vca_kvec_ring_for_size(9209), 1);
    check("65730 jumbo", (unsigned long long)vca_kvec_ring_for_size(65730), 1);
    check("65731 big", (unsigned long long)vca_kvec_ring_for_size(65731), 2);
    check("65810 big", (unsigned long long)vca_kvec_ring_for_size(65810), 2);

    check("capacity 1774", vca_kvec_ring_for_capacity(g_send_max, 1774), 0);
    check("capacity 1775", vca_kvec_ring_for_capacity(g_send_max, 1775), 1);
    check("capacity 9274", vca_kvec_ring_for_capacity(g_send_max, 9274), 1);
    check("capacity 9275", vca_kvec_ring_for_capacity(g_send_max, 9275), 2);
}

static void
test_post_get(void)
{
    char *mem = (char *)_aligned_malloc(vca_kvec_buf_size(1024), 4096);
    vca_kvec_buf own;
    vca_kvec_buf peer;
    uint8_t hdr[10];
    uint8_t payload[1774];
    vca_kvec out[2];
    vca_kvec in[2];
    uint16_t head = 0;
    uint32_t count = 0;

    printf("[post / get]\n");
    if (mem == NULL) {
        printf("  FAIL  allocation\n");
        Failures++;
        return;
    }
    memset(hdr, 0xAA, sizeof(hdr));
    memset(payload, 0x55, sizeof(payload));

    vca_kvec_format(&own, mem, 1024, g_send_max);
    vca_kvec_attach(&peer, mem, 1024);

    in[0].iov_base = hdr;
    in[0].iov_len = sizeof(hdr);
    in[1].iov_base = payload;
    in[1].iov_len = sizeof(payload);

    check("post normal", (unsigned long long)vca_kvec_put(&peer, 7, in, 2,
                                                          1774), 0);
    check("idx after post", own.hdr->idx[0], 2);
    check("first head in memory",
          vca_kvec_slot(own.hdr, 0, 1024, 0)[0].head, 7);
    check("second head in memory",
          vca_kvec_slot(own.hdr, 0, 1024, 1)[0].head, 7);
    check("payload len in memory",
          vca_kvec_slot(own.hdr, 0, 1024, 1)[0].iov.iov_len, 1774);

    check("get hit", vca_kvec_get(&own, 0, &head, out, &count), 1);
    check("get head", head, 7);
    check("get count", count, 2);
    check("get iov0 base", (unsigned long long)out[0].iov_base,
          (unsigned long long)hdr);
    check("get iov0 len", out[0].iov_len, 10);
    check("get iov1 base", (unsigned long long)out[1].iov_base,
          (unsigned long long)payload);
    check("get iov1 len", out[1].iov_len, 1774);
    check("get empty", vca_kvec_get(&own, 0, &head, out, &count), 0);

    /* The consumer completes into the poster's used ring. */
    vca_kvec_put_used(&peer, 7, 1784);
    check("used_idx", own.hdr->used_idx, 1);
    check("reap used", vca_kvec_get_used(&own, &head, &count), 1);
    check("used head", head, 7);
    check("used len", count, 1784);
    check("used empty", vca_kvec_get_used(&own, &head, &count), 0);

    check("post too small",
          (unsigned long long)vca_kvec_put(&peer, 1, in, 2, 1708),
          0xFFFFFFFFFFFFFFFFull);
    check("post one kvec rejected",
          (unsigned long long)vca_kvec_put(&peer, 1, in, 1, 1774),
          0xFFFFFFFFFFFFFFFFull);
    check("post three kvecs rejected",
          (unsigned long long)vca_kvec_put(&peer, 1, in, 3, 1774),
          0xFFFFFFFFFFFFFFFFull);

    _aligned_free(mem);
}

static void
test_wrap(void)
{
    char *mem = (char *)_aligned_malloc(vca_kvec_buf_size(1024), 4096);
    vca_kvec_buf own;
    vca_kvec_buf peer;
    uint8_t payload[1774];
    vca_kvec in[2];
    vca_kvec out[2];
    uint16_t head = 0;
    uint32_t count = 0;
    uint32_t i;

    printf("[wrap]\n");
    if (mem == NULL) {
        printf("  FAIL  allocation\n");
        Failures++;
        return;
    }
    memset(payload, 0, sizeof(payload));

    vca_kvec_format(&own, mem, 1024, g_send_max);
    vca_kvec_attach(&peer, mem, 1024);

    in[0].iov_base = NULL;
    in[0].iov_len = 0;
    in[1].iov_base = payload;
    in[1].iov_len = sizeof(payload);

    /* Fill the ring completely: 512 entries x 2 slots. */
    for (i = 0; i < 512; i++) {
        if (vca_kvec_put(&peer, (uint16_t)(100 + i), in, 2, 1774) != 0) {
            printf("  FAIL  post %u\n", i);
            Failures++;
            break;
        }
    }
    check("idx after 512 posts", own.hdr->idx[0], 1024);

    for (i = 0; i < 512; i++) {
        if (vca_kvec_get(&own, 0, &head, out, &count) != 1 ||
            head != (uint16_t)(100 + i) || count != 2) {
            printf("  FAIL  get %u (head %u count %u)\n", i, head, count);
            Failures++;
            break;
        }
    }
    check("read counter returns to idx", own.read_cnt[0], 1024);
    check("ring empty", vca_kvec_get(&own, 0, &head, out, &count), 0);

    /* One more lap: the pair starts at slot 0 again. */
    check("post after wrap",
          (unsigned long long)vca_kvec_put(&peer, 999, in, 2, 1774), 0);
    check("idx after wrap post", own.hdr->idx[0], 1026);
    check("get after wrap", vca_kvec_get(&own, 0, &head, out, &count), 1);
    check("head after wrap", head, 999);

    _aligned_free(mem);
}

/*
 * A peer buffer arrives with send_max_size[] at zero: only the allocator side
 * ever formats a header, and the rings we post into are the *peer's*.  The
 * peer reads those fields to choose which ring it fetches a destination from
 * (vop_kvec_size_to_ring_id), falling back to the BIG ring when they are all
 * zero -- so the first controller posted at normal MTU has to publish its
 * capacity or the peer looks in the wrong ring forever.
 */
static void
test_capacity_publish(void)
{
    char *mem = (char *)_aligned_malloc(vca_kvec_buf_size(64), 4096);
    vca_kvec_buf peer;
    uint8_t payload[2048];
    vca_kvec in[2];

    printf("[capacity publish]\n");
    if (mem == NULL) {
        printf("  FAIL  allocation\n");
        Failures++;
        return;
    }
    memset(mem, 0, vca_kvec_buf_size(64));
    vca_kvec_attach(&peer, mem, 64);

    in[0].iov_base = payload;
    in[0].iov_len = 10;
    in[1].iov_base = payload;
    in[1].iov_len = sizeof(payload);

    check("unformatted peer header starts at zero", peer.hdr->send_max_size[0],
          0);
    check("post", (unsigned long long)vca_kvec_put(&peer, 1, in, 2,
                                                   sizeof(payload)),
          0);
    check("capacity published", peer.hdr->send_max_size[0], sizeof(payload));

    /* The reference publishes the running minimum, never the latest size. */
    in[1].iov_len = 1774;
    check("post smaller", (unsigned long long)vca_kvec_put(&peer, 2, in, 2,
                                                           1774),
          0);
    check("capacity lowered", peer.hdr->send_max_size[0], 1774);
    check("capacity not raised", peer.hdr->send_max_size[1], 0);

    _aligned_free(mem);
}

int
main(void)
{
    test_layout();
    test_ring_choice();
    test_post_get();
    test_wrap();
    test_capacity_publish();

    printf("\n%s (%d failures)\n", Failures ? "FAILED" : "PASSED", Failures);
    return Failures ? 1 : 0;
}
