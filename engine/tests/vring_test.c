/*
 * vring_test - local split ring behaviour.
 */
#include <malloc.h>
#include <stdio.h>
#include <string.h>

#include "vca_vring.h"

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

static void
test_basic(void)
{
    char *mem = (char *)_aligned_malloc(VCA_RING_MEM_SIZE, 4096);
    vca_ring r;
    vca_kvec iov[VCA_RING_MAX_DESC];
    uint16_t head = 0;
    uint32_t count = 0;

    printf("[init / add / pop]\n");
    if (mem == NULL) {
        printf("  FAIL  allocation\n");
        Failures++;
        return;
    }

    check("init", (unsigned long long)vca_ring_init(&r, mem, VCA_RING_MEM_SIZE,
                                                    1024), 0);
    check("vring size fits", vca_vring_size(1024, 4096) <= VCA_RING_MEM_SIZE, 1);

    check("add entry 0", vca_ring_add(&r, 0x1000, 10, 0x2000, 1774), 0);
    check("add entry 1", vca_ring_add(&r, 0x3000, 10, 0x4000, 1774), 2);
    check("add entry 2", vca_ring_add(&r, 0x5000, 10, 0x6000, 1774), 4);
    check("avail idx", r.vr.avail->idx, 3);
    check("pending", vca_ring_avail_pending(&r), 3);
    check("desc 0 next flag", r.vr.desc[0].flags, VCA_VRING_DESC_F_NEXT);
    check("desc 0 next", r.vr.desc[0].next, 1);
    check("desc 1 addr", r.vr.desc[1].addr, 0x2000);
    check("avail ring[0]", r.vr.avail->ring[0], 0);
    check("avail ring[1]", r.vr.avail->ring[1], 2);
    check("avail ring[2]", r.vr.avail->ring[2], 4);

    check("peek", vca_ring_peek(&r, &head, iov, &count), 1);
    check("peek head", head, 0);
    check("peek count", count, 2);
    check("peek iov0 addr", (unsigned long long)iov[0].iov_base, 0x1000);
    check("peek iov0 len", iov[0].iov_len, 10);
    check("peek iov1 addr", (unsigned long long)iov[1].iov_base, 0x2000);
    check("peek iov1 len", iov[1].iov_len, 1774);
    check("peek does not consume", vca_ring_avail_pending(&r), 3);

    check("pop", vca_ring_pop(&r, &head, iov, &count), 1);
    check("pop head", head, 0);
    check("pending after pop", vca_ring_avail_pending(&r), 2);
    check("pop again", vca_ring_pop(&r, &head, iov, &count), 1);
    check("pop head 1", head, 2);
    check("pop last", vca_ring_pop(&r, &head, iov, &count), 1);
    check("pop head 2", head, 4);
    check("pop empty", vca_ring_pop(&r, &head, iov, &count), 0);

    vca_ring_complete(&r, 0, 1784);
    vca_ring_complete(&r, 2, 1784);
    check("used idx", r.vr.used->idx, 2);
    check("used[0].id", r.vr.used->ring[0].id, 0);
    check("used[0].len", r.vr.used->ring[0].len, 1784);
    check("used[1].id", r.vr.used->ring[1].id, 2);

    _aligned_free(mem);
}

static void
test_single_desc(void)
{
    char *mem = (char *)_aligned_malloc(VCA_RING_MEM_SIZE, 4096);
    vca_ring r;
    vca_kvec iov[VCA_RING_MAX_DESC];
    uint16_t head = 0;
    uint32_t count = 0;

    printf("[single descriptor]\n");
    if (mem == NULL) {
        printf("  FAIL  allocation\n");
        Failures++;
        return;
    }

    vca_ring_init(&r, mem, VCA_RING_MEM_SIZE, 1024);
    check("add one desc", vca_ring_add(&r, 0x7000, 1774, 0, 0), 0);
    check("peek", vca_ring_peek(&r, &head, iov, &count), 1);
    check("count", count, 1);
    check("len", iov[0].iov_len, 1774);
    check("desc has no next", r.vr.desc[0].flags, 0);

    _aligned_free(mem);
}

static void
test_wrap(void)
{
    char *mem = (char *)_aligned_malloc(VCA_RING_MEM_SIZE, 4096);
    vca_ring r;
    vca_kvec iov[VCA_RING_MAX_DESC];
    uint16_t head = 0;
    uint32_t count = 0;
    uint32_t i;

    printf("[wrap]\n");
    if (mem == NULL) {
        printf("  FAIL  allocation\n");
        Failures++;
        return;
    }

    vca_ring_init(&r, mem, VCA_RING_MEM_SIZE, 1024);

    for (i = 0; i < 1024; i++) {
        uint16_t added = vca_ring_add(&r, 0x1000u + i, 10,
                                      0x2000u + i, 1774);
        if (added != (uint16_t)((2 * i) % 1024)) {
            printf("  FAIL  add %u returned head %u\n", i, added);
            Failures++;
            break;
        }
        if (vca_ring_pop(&r, &head, iov, &count) != 1 ||
            head != added || count != 2 ||
            (unsigned long long)iov[1].iov_base != 0x2000u + i) {
            printf("  FAIL  pop %u (head %u count %u)\n", i, head, count);
            Failures++;
            break;
        }
        vca_ring_complete(&r, head, 1774);
    }

    /* idx is free running; only the slot index wraps. */
    check("avail idx after 1024", r.vr.avail->idx, 1024);
    check("used idx after 1024", r.vr.used->idx, 1024);
    check("no pending avail", vca_ring_avail_pending(&r), 0);
    check("next head", r.desc_cursor, 0);

    /* The ring must still accept entries after the wrap. */
    check("add after wrap", vca_ring_add(&r, 0x9000, 10, 0xA000, 1774), 0);
    check("pop after wrap", vca_ring_pop(&r, &head, iov, &count), 1);
    check("head after wrap", head, 0);

    _aligned_free(mem);
}

static void
test_exhaustion(void)
{
    char *mem = (char *)_aligned_malloc(VCA_RING_MEM_SIZE, 4096);
    vca_ring r;
    vca_kvec iov[VCA_RING_MAX_DESC];
    uint16_t head = 0;
    uint32_t count = 0;
    uint32_t i;

    printf("[descriptor exhaustion]\n");
    if (mem == NULL) {
        printf("  FAIL  allocation\n");
        Failures++;
        return;
    }

    vca_ring_init(&r, mem, VCA_RING_MEM_SIZE, 1024);

    for (i = 0; i < 512; i++) {
        if (vca_ring_add(&r, 0x1000, 10, 0x2000, 1774) == 0xFFFF) {
            printf("  FAIL  add %u rejected early\n", i);
            Failures++;
            break;
        }
    }
    check("all descriptors in flight", r.desc_inflight, 1024);
    check("add when full", vca_ring_add(&r, 0x1000, 10, 0x2000, 1774), 0xFFFF);
    check("cursor unchanged", r.desc_cursor, 0);

    check("pop head", vca_ring_pop(&r, &head, iov, &count), 1);
    check("complete frees 2", (vca_ring_complete(&r, head, 1774), r.desc_inflight),
          1022);
    check("add after completion", vca_ring_add(&r, 0x1000, 10, 0x2000, 1774), 0);
    check("inflight again", r.desc_inflight, 1024);

    /*
     * The RX ring never calls vca_ring_complete(): its used ring has no reader,
     * the node reads the kvec used ring instead.  vca_ring_release() is what
     * replenishes desc_inflight there, and this is the regression that matters
     * - without it the counter only grew, and the link wedged after exactly
     * num/2 posts because each one takes two descriptors.
     */
    check("release frees 2", (vca_ring_release(&r, head), r.desc_inflight),
          1022);
    check("release leaves used idx alone", r.vr.used->idx, 1);

    /* Reuse the whole ring repeatedly: a leak shows up as a refusal here. */
    for (i = 0; i < 2000; i++) {
        uint16_t h2 = vca_ring_add(&r, 0x1000, 10, 0x2000, 1774);

        if (h2 == 0xFFFF) {
            printf("  FAIL  post %u refused after recycling\n", i);
            Failures++;
            break;
        }
        vca_ring_release(&r, h2);
    }
    /* Each add takes 2 and each release gives back 2, so the count is stable. */
    check("recycled 2000 posts", r.desc_inflight, 1022);

    _aligned_free(mem);
}

static void
test_rejects(void)
{
    char *mem = (char *)_aligned_malloc(VCA_RING_MEM_SIZE + 4096, 4096);
    vca_ring r;

    printf("[rejects]\n");
    if (mem == NULL) {
        printf("  FAIL  allocation\n");
        Failures++;
        return;
    }

    check("unaligned", (unsigned long long)vca_ring_init(&r, mem + 1,
                                                         VCA_RING_MEM_SIZE, 1024),
          0xFFFFFFFFFFFFFFFFull);
    check("too small", (unsigned long long)vca_ring_init(&r, mem, 4096, 1024),
          0xFFFFFFFFFFFFFFFFull);
    check("not power of two", (unsigned long long)vca_ring_init(&r, mem,
                                                               VCA_RING_MEM_SIZE,
                                                               1000),
          0xFFFFFFFFFFFFFFFFull);

    _aligned_free(mem);
}

int
main(void)
{
    test_basic();
    test_single_desc();
    test_wrap();
    test_exhaustion();
    test_rejects();

    printf("\n%s (%d failures)\n", Failures ? "FAILED" : "PASSED", Failures);
    return Failures ? 1 : 0;
}
