/*
 * net_test - virtio-net payload placement (offset / 64-byte alignment).
 *
 * Expected values are recomputed from vop_common.c transfer_dma_send():
 *   off_dst = ALIGN(dst,64) - dst;  off_src = src & 63
 *   off     = off_dst + off_src, +64 when off_dst == 0
 *   dma_dst = ALIGN(dst,64) (+64 when off_dst == 0); dma_src = ALIGN_DOWN(src,64)
 *   dma_len = ALIGN(size + off_src, 64)
 */
#include <malloc.h>
#include <stdio.h>
#include <string.h>

#include "vca_net.h"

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
plan_case(const char *name, uint64_t dst, uint64_t src, uint32_t size,
          unsigned offset, uint64_t dma_dst, uint64_t dma_src,
          uint32_t dma_len, uint32_t used_len)
{
    vca_net_tx p;
    int rc = vca_net_tx_plan(dst, 2048, src, size, 1, &p);

    printf("  [%s]\n", name);
    check("plan", (unsigned long long)rc, 0);
    check("offset", p.offset, offset);
    check("dma_dst", p.dma_dst, dma_dst);
    check("dma_src", p.dma_src, dma_src);
    check("dma_len", p.dma_len, dma_len);
    check("used_len", p.used_len, used_len);
    /* The frame must land where the receiver reserves to. */
    check("frame placement",
          (unsigned long long)(p.dma_dst + (src - p.dma_src)),
          (unsigned long long)(dst + p.offset));
    /* The transfer must fit the protocol's 191-byte headroom. */
    check("fits headroom",
          (p.dma_dst + p.dma_len <= dst + size + VCA_SEND_ALIGN_OVERHEAD), 1);
}

static void
test_tx_plan(void)
{
    printf("[tx plan, offset features]\n");
    plan_case("both aligned", 0x2000, 0x4000, 1500,
              64, 0x2040, 0x4000, 1536, 1510);
    plan_case("dst +1", 0x2001, 0x4000, 1500,
              63, 0x2040, 0x4000, 1536, 1510);
    plan_case("src +5", 0x2000, 0x4005, 1500,
              69, 0x2040, 0x4000, 1536, 1510);
    plan_case("both +", 0x2001, 0x4005, 1500,
              68, 0x2040, 0x4000, 1536, 1510);
    plan_case("max offset 127", 0x2000, 0x403F, 1500,
              127, 0x2040, 0x4000, 1600, 1510);
    plan_case("dst +63 src +63", 0x203F, 0x403F, 1500,
              64, 0x2040, 0x4000, 1600, 1510);
}

static void
test_tx_memcpy(void)
{
    vca_net_tx p;

    printf("[tx plan, bounce buffer]\n");
    check("plan", (unsigned long long)vca_net_tx_plan(0x2003, 512, 0x4007,
                                                      100, 0, &p), 0);
    check("offset", p.offset, 0);
    check("dma_dst", p.dma_dst, 0x2003);
    check("dma_src", p.dma_src, 0x4007);
    check("dma_len", p.dma_len, 128);
    check("used_len", p.used_len, 110);
}

static void
test_tx_rejects(void)
{
    vca_net_tx p;

    printf("[tx plan rejects]\n");
    check("destination too small",
          (unsigned long long)vca_net_tx_plan(0x2000, 1500 + 190, 0x4000,
                                              1500, 1, &p), 0xFFFFFFFFFFFFFFFFull);
    check("destination exact",
          (unsigned long long)vca_net_tx_plan(0x2000, 1500 + 191, 0x4000,
                                              1500, 1, &p), 0);
    check("empty frame",
          (unsigned long long)vca_net_tx_plan(0x2000, 2048, 0x4000,
                                              0, 1, &p), 0xFFFFFFFFFFFFFFFFull);
    check("null plan",
          (unsigned long long)vca_net_tx_plan(0x2000, 2048, 0x4000,
                                              1500, 1, NULL), 0xFFFFFFFFFFFFFFFFull);
}

static void
test_rx_parse(void)
{
    uint8_t buf[2048];
    uint32_t off = 0;
    uint32_t len = 0;

    printf("[rx parse]\n");
    memset(buf, 0, sizeof(buf));

    buf[0] = 64;
    check("parse", (unsigned long long)vca_net_rx_parse(buf, 10 + 1500,
                                                        &off, &len), 0);
    check("offset", off, 64);
    check("frame len", len, 1500);

    /*
     * The completion counts whichever header slot we posted, so the split has
     * to come from that slot: with a 64-byte slot the same 1564-byte
     * completion carries a 1500-byte frame, not 1554.
     */
    check("parse with a 64-byte slot",
          (unsigned long long)vca_net_rx_parse_hdr(buf, 64 + 1500, 64, &off,
                                                   &len), 0);
    check("slot length excluded", len, 1500);
    check("short for a 64-byte slot",
          (unsigned long long)vca_net_rx_parse_hdr(buf, 64 + 13, 64, &off,
                                                   &len), 0xFFFFFFFFFFFFFFFFull);

    buf[0] = 0;
    check("offset 0 accepted",
          (unsigned long long)vca_net_rx_parse(buf, 10 + 1500, &off, &len), 0);
    check("offset 0 value", off, 0);

    buf[0] = 127;
    check("offset 127 accepted",
          (unsigned long long)vca_net_rx_parse(buf, 10 + 1500, &off, &len), 0);

    buf[0] = 128;
    check("offset 128 rejected",
          (unsigned long long)vca_net_rx_parse(buf, 10 + 1500, &off, &len), 0xFFFFFFFFFFFFFFFEull);

    buf[0] = 0;
    check("short packet",
          (unsigned long long)vca_net_rx_parse(buf, 10 + 13, &off, &len), 0xFFFFFFFFFFFFFFFFull);
    check("minimum frame",
          (unsigned long long)vca_net_rx_parse(buf, 10 + 14, &off, &len), 0);
    check("minimum frame len", len, 14);
}

static void
test_round_trip(void)
{
    uint8_t *rx = (uint8_t *)_aligned_malloc(4096, 64);
    uint8_t *tx = (uint8_t *)_aligned_malloc(4096, 64);
    const uint32_t size = 1500;
    vca_net_tx p;
    uint64_t dst;
    uint64_t src;
    uint32_t off = 0;
    uint32_t len = 0;
    uint32_t i;

    printf("[round trip through a fake DMA]\n");
    if (rx == NULL || tx == NULL) {
        printf("  FAIL  allocation\n");
        Failures++;
        _aligned_free(rx);
        _aligned_free(tx);
        return;
    }
    for (i = 0; i < size; i++) {
        tx[i] = (uint8_t)(i * 7);
    }

    /* Deliberately unaligned on both ends. */
    dst = (uint64_t)(uintptr_t)rx + 3;
    src = (uint64_t)(uintptr_t)tx + 7;
    check("plan", (unsigned long long)vca_net_tx_plan(dst, 2048, src, size,
                                                       1, &p), 0);
    check("offset not zero", p.offset != 0, 1);

    /*
     * Emulate transfer_dma_send(): the offset byte is written separately,
     * then the aligned source block is copied to the aligned destination.
     */
    *(uint8_t *)dst = p.offset;
    memcpy((uint8_t *)(uintptr_t)p.dma_dst,
           (const uint8_t *)(uintptr_t)p.dma_src, p.dma_len);

    check("parse", (unsigned long long)vca_net_rx_parse((uint8_t *)(uintptr_t)dst,
                                                        p.used_len, &off, &len), 0);
    check("offset recovered", off, p.offset);
    check("length recovered", len, size);
    check("frame recovered",
          memcmp((uint8_t *)(uintptr_t)dst + off, tx + 7, size), 0);

    _aligned_free(rx);
    _aligned_free(tx);
}

int
main(void)
{
    test_tx_plan();
    test_tx_memcpy();
    test_tx_rejects();
    test_rx_parse();
    test_round_trip();

    printf("\n%s (%d failures)\n", Failures ? "FAILED" : "PASSED", Failures);
    return Failures ? 1 : 0;
}
