/*
 * blk_test - vcablk host side: device page, request ring, completion ring.
 *
 * The card frontend is emulated by filling the shared structures by hand,
 * exactly as vcablk.c / vcablk_disk.c would before ringing a doorbell.
 */
#include <stdio.h>
#include <string.h>

#include "vca_blk.h"

#define REQ_RING_MEM   (VCABLK_RING_HDR_SIZE + VCABLK_REQ_RING_DEPTH * 32u)
#define DONE_RING_MEM  (VCABLK_RING_HDR_SIZE + VCABLK_DONE_RING_DEPTH * 8u)
#define PAGE_MEM       VCABLK_DP_SIZE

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
init_req_ring(void *mem, uint16_t num, uint64_t dma_addr)
{
    vcablk_ring *r = (vcablk_ring *)mem;

    memset(mem, 0, REQ_RING_MEM);
    r->num_elems = num;
    r->elem_size = (uint32_t)sizeof(vcablk_request);
    r->size_alloc = (uint32_t)(VCABLK_RING_HDR_SIZE +
                               (uint64_t)num * sizeof(vcablk_request));
    r->dma_addr = dma_addr;
}

static void
init_done_ring(void *mem, uint16_t num, uint64_t dma_addr)
{
    vcablk_ring *r = (vcablk_ring *)mem;

    memset(mem, 0, DONE_RING_MEM);
    r->num_elems = num;
    r->elem_size = (uint32_t)sizeof(vcablk_completion);
    r->size_alloc = (uint32_t)(VCABLK_RING_HDR_SIZE +
                               (uint64_t)num * sizeof(vcablk_completion));
    r->dma_addr = dma_addr;
}

static void
card_put_request(void *mem, uint32_t num, uint16_t pos, uint16_t cookie,
                 uint8_t type, uint64_t sector, uint64_t nsec, uint64_t phys)
{
    vcablk_ring *r = (vcablk_ring *)mem;
    vcablk_request *elem = (vcablk_request *)vca_blk_ring_elems(r);
    vcablk_request *req = &elem[pos & (num - 1)];

    req->cookie = cookie;
    req->request_type = type;
    req->sector = sector;
    req->sectors_num = nsec;
    req->phys_buff = phys;
}

static void
test_layout(void)
{
    printf("[layout]\n");
    check("dev_page header", sizeof(vcablk_dev_page), 304);
    check("ring header", sizeof(vcablk_ring), 24);
    check("request", sizeof(vcablk_request), 32);
    check("completion", sizeof(vcablk_completion), 8);
    check("device ctrl", sizeof(vcablk_device_ctrl), 72);
    check("device response", sizeof(vcablk_device_response), 48);
}

static void
test_page(void)
{
    static uint8_t buf[PAGE_MEM];
    vcablk_dev_page *pg = (vcablk_dev_page *)buf;
    vca_blk_page_info info;
    char name[VCABLK_FRONTEND_NAME_SIZE];
    int rc;

    printf("[device page]\n");

    memset(buf, 0, sizeof(buf));
    pg->version_frontend = VCABLK_VERSION_FRONTEND;
    pg->dev_page_size = PAGE_MEM;
    pg->reinit_dev_page = 1;
    pg->num_devices = 12;
    memcpy(pg->name, "OS Linux, Kernel 4.14.0",
           sizeof("OS Linux, Kernel 4.14.0"));

    rc = vca_blk_page_validate(buf, sizeof(buf), &info);
    check("validate good page", (unsigned long long)(long long)rc, 0);
    check("clamped devices", info.num_devices, VCABLK_MAX_DEVICES);
    check("name copied", (unsigned long long)strcmp(info.name,
          "OS Linux, Kernel 4.14.0"), 0);

    pg->version_frontend = 3;
    check("bad version", (unsigned long long)(long long)vca_blk_page_validate(
          buf, sizeof(buf), &info), 0xFFFFFFFFFFFFFFFEull);
    pg->version_frontend = VCABLK_VERSION_FRONTEND;

    pg->reinit_dev_page = 0;
    check("reinit not set", (unsigned long long)(long long)vca_blk_page_validate(
          buf, sizeof(buf), &info), 0xFFFFFFFFFFFFFFFCull);
    pg->reinit_dev_page = 1;

    pg->destroy_devpage = 1;
    check("destroy set", (unsigned long long)(long long)vca_blk_page_validate(
          buf, sizeof(buf), &info), 0xFFFFFFFFFFFFFFFBull);
    pg->destroy_devpage = 0;

    pg->dev_page_size = 100;
    check("page too small", (unsigned long long)(long long)vca_blk_page_validate(
          buf, sizeof(buf), &info), 0xFFFFFFFFFFFFFFFDull);
    pg->dev_page_size = PAGE_MEM;

    check("mapped too small", (unsigned long long)(long long)vca_blk_page_validate(
          buf, 256, &info), 0xFFFFFFFFFFFFFFFDull);

    pg->num_devices = 1000;
    check("devices overflow page", (unsigned long long)(long long)
          vca_blk_page_validate(buf, sizeof(buf), &info),
          0xFFFFFFFFFFFFFFFAull);
    pg->num_devices = 12;

    rc = vca_blk_page_validate(buf, sizeof(buf), &info);
    check("validate before attach", (unsigned long long)(long long)rc, 0);

    vca_blk_page_attach(pg, 0x17, name);
    check("attach magic", pg->valid_magic_bcknd, VCABLK_MAGIC_BCKND);
    check("attach reinit cleared", pg->reinit_dev_page, 0);
    check("attach backend db", (unsigned long long)(long long)
          pg->notify_backend_db, 0x17);
    check("attach devices clamped", pg->num_devices, VCABLK_MAX_DEVICES);
    check("attach name out", (unsigned long long)strcmp(name,
          "OS Linux, Kernel 4.14.0"), 0);
}

static void
test_ring_open(void)
{
    static uint8_t req[REQ_RING_MEM];
    static uint8_t done[DONE_RING_MEM];
    vca_blk_ring rr;
    vca_blk_ring dr;

    printf("[ring open]\n");

    init_req_ring(req, VCABLK_REQ_RING_DEPTH, 0x100000);
    check("request ring", (unsigned long long)(long long)
          vca_blk_req_ring_open(&rr, req, sizeof(req)), 0);
    check("request ring num", rr.num, VCABLK_REQ_RING_DEPTH);

    init_done_ring(done, VCABLK_DONE_RING_DEPTH, 0x200000);
    check("completion ring", (unsigned long long)(long long)
          vca_blk_done_ring_open(&dr, done, sizeof(done)), 0);
    check("completion ring num", dr.num, VCABLK_DONE_RING_DEPTH);

    ((vcablk_ring *)req)->elem_size = 8;
    check("request elem size", (unsigned long long)(long long)
          vca_blk_req_ring_open(&rr, req, sizeof(req)),
          0xFFFFFFFFFFFFFFFEull);
    init_req_ring(req, VCABLK_REQ_RING_DEPTH, 0x100000);

    ((vcablk_ring *)req)->num_elems = 1000;
    check("not a power of two", (unsigned long long)(long long)
          vca_blk_req_ring_open(&rr, req, sizeof(req)),
          0xFFFFFFFFFFFFFFFDull);

    init_req_ring(req, 2048, 0x100000);
    check("deeper than protocol", (unsigned long long)(long long)
          vca_blk_req_ring_open(&rr, req, sizeof(req)),
          0xFFFFFFFFFFFFFFFDull);

    init_req_ring(req, VCABLK_REQ_RING_DEPTH, 0x100000);
    ((vcablk_ring *)req)->size_alloc = 100;
    check("size_alloc too small", (unsigned long long)(long long)
          vca_blk_req_ring_open(&rr, req, sizeof(req)),
          0xFFFFFFFFFFFFFFFCull);

    init_req_ring(req, VCABLK_REQ_RING_DEPTH, 0x100000);
    check("mapped too small", (unsigned long long)(long long)
          vca_blk_req_ring_open(&rr, req, 30000),
          0xFFFFFFFFFFFFFFFCull);

    init_req_ring(req, VCABLK_REQ_RING_DEPTH, 0);
    check("no ring dma address", (unsigned long long)(long long)
          vca_blk_req_ring_open(&rr, req, sizeof(req)),
          0xFFFFFFFFFFFFFFFBull);

    init_done_ring(done, 8, 0x200000);
    ((vcablk_ring *)done)->num_elems = 64;
    check("completion ring too deep", (unsigned long long)(long long)
          vca_blk_done_ring_open(&dr, done, sizeof(done)),
          0xFFFFFFFFFFFFFFFDull);
}

static void
test_fetch(void)
{
    static uint8_t req[REQ_RING_MEM];
    static vcablk_request seg[VCABLK_MAX_PARTS_PER_REQUEST];
    vca_blk_ring rr;
    vcablk_ring *hdr = (vcablk_ring *)req;
    vca_blk_req_info info;
    uint32_t n;

    printf("[request fetch]\n");

    init_req_ring(req, VCABLK_REQ_RING_DEPTH, 0x100000);
    card_put_request(req, VCABLK_REQ_RING_DEPTH, 0, 1, VCABLK_CMD_READ,
                     100, 8, 0xAA000);
    hdr->last_add = 1;
    vca_blk_req_ring_open(&rr, req, sizeof(req));

    n = vca_blk_req_fetch(&rr, seg);
    check("single read count", n, 1);
    check("single read cookie", seg[0].cookie, 1);
    check("single read type", seg[0].request_type, VCABLK_CMD_READ);
    check("single read sector", seg[0].sector, 100);
    check("single read sectors", seg[0].sectors_num, 8);
    check("single read buffer", seg[0].phys_buff, 0xAA000);
    check("last_used advanced", hdr->last_used, 1);
    check("empty after fetch", vca_blk_req_fetch(&rr, seg), 0);

    /* A write split into three segments, all with cookie 2. */
    card_put_request(req, VCABLK_REQ_RING_DEPTH, 1, 2, VCABLK_CMD_WRITE,
                     200, 4, 0xBB000);
    card_put_request(req, VCABLK_REQ_RING_DEPTH, 2, 2, VCABLK_CMD_WRITE,
                     204, 4, 0xBB100);
    card_put_request(req, VCABLK_REQ_RING_DEPTH, 3, 2, VCABLK_CMD_WRITE,
                     208, 4, 0xBB200);
    hdr->last_add = 4;

    n = vca_blk_req_fetch(&rr, seg);
    check("split write count", n, 3);
    check("split write parse", (unsigned long long)(long long)
          vca_blk_req_parse(seg, n, &info), 0);
    check("split write type", info.type, VCABLK_CMD_WRITE);
    check("split write cookie", info.cookie, 2);
    check("split write sector", info.sector, 200);
    check("split write sectors", info.sectors_num, 12);
    check("split write sync flags",
          (unsigned long long)(info.sync_before + 2 * info.sync_after), 0);
    check("split write last_used", hdr->last_used, 4);

    /* SYNC before and after a two-segment read, cookie 3. */
    card_put_request(req, VCABLK_REQ_RING_DEPTH, 4, 3, VCABLK_CMD_SYNC,
                     0, 0, 0);
    card_put_request(req, VCABLK_REQ_RING_DEPTH, 5, 3, VCABLK_CMD_READ,
                     300, 4, 0xCC000);
    card_put_request(req, VCABLK_REQ_RING_DEPTH, 6, 3, VCABLK_CMD_READ,
                     304, 4, 0xCC100);
    card_put_request(req, VCABLK_REQ_RING_DEPTH, 7, 3, VCABLK_CMD_SYNC,
                     0, 0, 0);
    hdr->last_add = 8;

    n = vca_blk_req_fetch(&rr, seg);
    check("sync framed count", n, 4);
    check("sync framed parse", (unsigned long long)(long long)
          vca_blk_req_parse(seg, n, &info), 0);
    check("sync framed type", info.type, VCABLK_CMD_READ);
    check("sync framed sector", info.sector, 300);
    check("sync framed sectors", info.sectors_num, 8);
    check("sync framed sync_before", info.sync_before, 1);
    check("sync framed sync_after", info.sync_after, 1);

    /* A standalone SYNC carries no sector information. */
    card_put_request(req, VCABLK_REQ_RING_DEPTH, 8, 4, VCABLK_CMD_SYNC,
                     0, 0, 0);
    hdr->last_add = 9;
    n = vca_blk_req_fetch(&rr, seg);
    check("standalone sync count", n, 1);
    check("standalone sync parse", (unsigned long long)(long long)
          vca_blk_req_parse(seg, n, &info), 0);
    check("standalone sync type", info.type, VCABLK_CMD_SYNC);
    check("standalone sync sector", info.sector, 0);

    /*
     * Two cookies back to back: fetch must stop at the boundary and leave the
     * second cookie for the next call.
     */
    card_put_request(req, VCABLK_REQ_RING_DEPTH, 9, 5, VCABLK_CMD_READ,
                     400, 1, 0xDD000);
    card_put_request(req, VCABLK_REQ_RING_DEPTH, 10, 6, VCABLK_CMD_READ,
                     500, 1, 0xDD100);
    card_put_request(req, VCABLK_REQ_RING_DEPTH, 11, 6, VCABLK_CMD_READ,
                     501, 1, 0xDD200);
    hdr->last_add = 12;

    n = vca_blk_req_fetch(&rr, seg);
    check("cookie 5 count", n, 1);
    check("cookie 5 value", seg[0].cookie, 5);
    n = vca_blk_req_fetch(&rr, seg);
    check("cookie 6 count", n, 2);
    check("cookie 6 value", seg[0].cookie, 6);

    /* A zero-cookie slot is skipped, not returned. */
    card_put_request(req, VCABLK_REQ_RING_DEPTH, 12, 0, 0, 0, 0, 0);
    card_put_request(req, VCABLK_REQ_RING_DEPTH, 13, 7, VCABLK_CMD_READ,
                     600, 1, 0xEE000);
    hdr->last_add = 14;
    n = vca_blk_req_fetch(&rr, seg);
    check("zero slot skipped", n, 1);
    check("zero slot cookie", seg[0].cookie, 7);
    check("zero slot consumed", hdr->last_used, 14);

    /* Sector discontinuity inside one cookie is rejected. */
    card_put_request(req, VCABLK_REQ_RING_DEPTH, 14, 8, VCABLK_CMD_WRITE,
                     700, 1, 0xF0000);
    card_put_request(req, VCABLK_REQ_RING_DEPTH, 15, 8, VCABLK_CMD_WRITE,
                     702, 1, 0xF1000);
    hdr->last_add = 16;
    n = vca_blk_req_fetch(&rr, seg);
    check("discontinuous count", n, 2);
    check("discontinuous rejected", (unsigned long long)(long long)
          vca_blk_req_parse(seg, n, &info), 0xFFFFFFFFFFFFFFFFull);

    /* Mixed types inside one cookie are rejected. */
    card_put_request(req, VCABLK_REQ_RING_DEPTH, 16, 9, VCABLK_CMD_READ,
                     800, 1, 0xF2000);
    card_put_request(req, VCABLK_REQ_RING_DEPTH, 17, 9, VCABLK_CMD_WRITE,
                     801, 1, 0xF3000);
    hdr->last_add = 18;
    n = vca_blk_req_fetch(&rr, seg);
    check("mixed count", n, 2);
    check("mixed types rejected", (unsigned long long)(long long)
          vca_blk_req_parse(seg, n, &info), 0xFFFFFFFFFFFFFFFFull);

    /* More than 258 parts: the fetch truncates at the protocol limit. */
    {
        uint32_t i;
        for (i = 0; i < 300; i++) {
            card_put_request(req, VCABLK_REQ_RING_DEPTH, (uint16_t)(18 + i),
                             10, VCABLK_CMD_READ, 1000 + i, 1, 0x1000000);
        }
        hdr->last_add = (uint16_t)(18 + 300);
        n = vca_blk_req_fetch(&rr, seg);
        check("truncated count", n, VCABLK_MAX_PARTS_PER_REQUEST);
        n = vca_blk_req_fetch(&rr, seg);
        check("remainder count", n, 300 - VCABLK_MAX_PARTS_PER_REQUEST);
    }
}

static void
test_completion(void)
{
    static uint8_t done[DONE_RING_MEM];
    vca_blk_ring dr;
    vcablk_ring *hdr = (vcablk_ring *)done;
    vcablk_completion *elem = (vcablk_completion *)vca_blk_ring_elems(hdr);
    uint32_t i;

    printf("[completion ring]\n");

    init_done_ring(done, VCABLK_DONE_RING_DEPTH, 0x200000);
    vca_blk_done_ring_open(&dr, done, sizeof(done));

    check("put one", (unsigned long long)(long long)
          vca_blk_done_put(&dr, 0x1234, 0), 0);
    check("last_add", hdr->last_add, 1);
    check("cookie written", elem[0].cookie, 0x1234);
    check("ret written", (unsigned long long)(long long)elem[0].ret, 0);

    check("put error", (unsigned long long)(long long)
          vca_blk_done_put(&dr, 0x1235, -5), 0);
    check("error ret", (unsigned long long)(long long)(int8_t)elem[1].ret,
          0xFFFFFFFFFFFFFFFBull);

    /* Fill the ring: 32 entries, then the 33rd must fail. */
    for (i = 2; i < VCABLK_DONE_RING_DEPTH; i++) {
        if (vca_blk_done_put(&dr, (uint16_t)i, 0) != 0) {
            printf("  FAIL  fill at %u\n", i);
            Failures++;
            break;
        }
    }
    check("ring full", hdr->last_add, VCABLK_DONE_RING_DEPTH);
    check("beyond full", (unsigned long long)(long long)
          vca_blk_done_put(&dr, 0x9999, 0), 0xFFFFFFFFFFFFFFFEull);

    /* The card consumes one entry; the slot becomes usable again. */
    hdr->last_used = 1;
    check("after consume", (unsigned long long)(long long)
          vca_blk_done_put(&dr, 0x9999, 0), 0);
    check("last_add after consume", hdr->last_add, 33);

    /* Counter wrap at 2*num: 63 -> 0, index 31 is reused. */
    hdr->last_add = 63;
    hdr->last_used = 32;
    check("wrap put", (unsigned long long)(long long)
          vca_blk_done_put(&dr, 0xABCD, 0), 0);
    check("wrap last_add", hdr->last_add, 0);
    check("wrap slot index", elem[31].cookie, 0xABCD);
    check("wrap then full", (unsigned long long)(long long)
          vca_blk_done_put(&dr, 0xABCE, 0), 0xFFFFFFFFFFFFFFFEull);
}

typedef struct mem_media {
    uint8_t data[65536];
    uint64_t size;
    int reads;
    int writes;
    int syncs;
} mem_media;

static int
mem_read(void *ctx, uint64_t off, void *buf, uint32_t len)
{
    mem_media *m = (mem_media *)ctx;

    if (off > m->size || len > m->size - off) {
        return -1;
    }
    memcpy(buf, m->data + off, len);
    m->reads++;
    return 0;
}

static int
mem_write(void *ctx, uint64_t off, const void *buf, uint32_t len)
{
    mem_media *m = (mem_media *)ctx;

    if (off > m->size || len > m->size - off) {
        return -1;
    }
    memcpy(m->data + off, buf, len);
    m->writes++;
    return 0;
}

static int
mem_sync(void *ctx)
{
    ((mem_media *)ctx)->syncs++;
    return 0;
}

static const vca_blk_media_ops mem_ops = { mem_read, mem_write, mem_sync };

/* Models the card-side page buffers: phys_buff is an offset into `card`. */
static int
card_copy(void *ctx, uint64_t phys, uint32_t len, void *buf, int to_card)
{
    uint8_t *card = (uint8_t *)ctx;

    if (phys > 65536 || len > 65536 - phys) {
        return -1;
    }
    if (to_card) {
        memcpy(card + phys, buf, len);
    } else {
        memcpy(buf, card + phys, len);
    }
    return 0;
}

static void
test_exec(void)
{
    static mem_media m;
    static uint8_t card[65536];
    vca_blk_media media;
    vcablk_request seg[4];
    vca_blk_req_info info;
    int result;
    uint32_t i;

    printf("[request execution]\n");

    m.size = sizeof(m.data);
    for (i = 0; i < sizeof(m.data); i++) {
        m.data[i] = (uint8_t)(i * 7u + 1u);
    }
    memset(card, 0, sizeof(card));
    media.ops = &mem_ops;
    media.ctx = &m;
    media.size_bytes = m.size;
    media.read_only = 0;

    /* READ: 8 sectors from sector 2 into the page buffer at 0x100. */
    memset(seg, 0, sizeof(seg));
    seg[0].cookie = 1;
    seg[0].request_type = VCABLK_CMD_READ;
    seg[0].sector = 2;
    seg[0].sectors_num = 8;
    seg[0].phys_buff = 0x100;
    check("read parse", (unsigned long long)(long long)
          vca_blk_req_parse(seg, 1, &info), 0);
    check("read exec", (unsigned long long)(long long)
          vca_blk_exec(&info, seg, 1, &media, card_copy, card, &result), 0);
    check("read result", result, 0);
    check("read data", (unsigned long long)memcmp(card + 0x100,
          m.data + 2 * 512, 4096), 0);
    check("read media calls", m.reads, 1);
    check("read no sync", m.syncs, 0);

    /* WRITE framed by SYNC before and after, split into two segments. */
    seg[0].cookie = 2;
    seg[0].request_type = VCABLK_CMD_SYNC;
    seg[0].sector = 0;
    seg[0].sectors_num = 0;
    seg[0].phys_buff = 0;
    seg[1].cookie = 2;
    seg[1].request_type = VCABLK_CMD_WRITE;
    seg[1].sector = 10;
    seg[1].sectors_num = 4;
    seg[1].phys_buff = 0x1000;
    seg[2].cookie = 2;
    seg[2].request_type = VCABLK_CMD_WRITE;
    seg[2].sector = 14;
    seg[2].sectors_num = 4;
    seg[2].phys_buff = 0x1800;
    seg[3] = seg[0];
    memset(card + 0x1000, 0x5A, 2048);
    memset(card + 0x1800, 0xA5, 2048);

    check("write parse", (unsigned long long)(long long)
          vca_blk_req_parse(seg, 4, &info), 0);
    check("write parse sync flags",
          (unsigned long long)(info.sync_before + 2 * info.sync_after), 3);
    check("write exec", (unsigned long long)(long long)
          vca_blk_exec(&info, seg, 4, &media, card_copy, card, &result), 0);
    check("write result", result, 0);
    check("write data first", (unsigned long long)memcmp(m.data + 10 * 512,
          card + 0x1000, 2048), 0);
    check("write data second", (unsigned long long)memcmp(m.data + 14 * 512,
          card + 0x1800, 2048), 0);
    check("write media calls", m.writes, 2);
    check("write sync calls", m.syncs, 2);

    /* Read-only media rejects writes without touching the backend. */
    media.read_only = 1;
    check("write to read-only", (unsigned long long)(long long)
          vca_blk_exec(&info, seg, 4, &media, card_copy, card, &result), 0);
    check("read-only result", (unsigned long long)(long long)result,
          0xFFFFFFFFFFFFFFFBull);
    check("read-only untouched", m.writes, 2);
    media.read_only = 0;

    /* A request past the end of the image fails with EIO. */
    memset(seg, 0, sizeof(seg));
    seg[0].cookie = 3;
    seg[0].request_type = VCABLK_CMD_READ;
    seg[0].sector = 120;
    seg[0].sectors_num = 16;
    seg[0].phys_buff = 0;
    vca_blk_req_parse(seg, 1, &info);
    check("beyond media", (unsigned long long)(long long)
          vca_blk_exec(&info, seg, 1, &media, card_copy, card, &result), 0);
    check("beyond media result", (unsigned long long)(long long)result,
          0xFFFFFFFFFFFFFFFBull);

    /* 8192 bytes move in two page-sized chunks. */
    seg[0].sector = 0;
    seg[0].sectors_num = 16;
    vca_blk_req_parse(seg, 1, &info);
    m.reads = 0;
    check("chunked read", (unsigned long long)(long long)
          vca_blk_exec(&info, seg, 1, &media, card_copy, card, &result), 0);
    check("chunked read result", result, 0);
    check("chunked read calls", m.reads, 2);
    check("chunked read data", (unsigned long long)memcmp(card,
          m.data, 8192), 0);

    /* A failing copy surfaces as EIO, not as a crash or a silent success. */
    seg[0].phys_buff = 0xFFF0;
    check("copy failure", (unsigned long long)(long long)
          vca_blk_exec(&info, seg, 1, &media, card_copy, card, &result), 0);
    check("copy failure result", (unsigned long long)(long long)result,
          0xFFFFFFFFFFFFFFFBull);

    check("exec bad args", (unsigned long long)(long long)
          vca_blk_exec(&info, seg, 1, &media, card_copy, card, NULL),
          0xFFFFFFFFFFFFFFFFull);
}

static void
test_service(void)
{
    static uint8_t page[PAGE_MEM];
    static uint8_t req[REQ_RING_MEM];
    static uint8_t done[DONE_RING_MEM];
    static mem_media m;
    static uint8_t card[65536];
    vcablk_dev_page *pg = (vcablk_dev_page *)page;
    vcablk_device_ctrl *dev = vca_blk_device(pg, 0);
    vcablk_ring *req_hdr = (vcablk_ring *)req;
    vcablk_ring *done_hdr = (vcablk_ring *)done;
    vcablk_completion *comp = (vcablk_completion *)vca_blk_ring_elems(done_hdr);
    vca_blk_disk disk;
    vca_blk_media media;
    uint32_t i;

    printf("[disk service]\n");

    m.size = sizeof(m.data);
    for (i = 0; i < sizeof(m.data); i++) {
        m.data[i] = (uint8_t)(i * 3u + 5u);
    }
    memset(card, 0, sizeof(card));
    media.ops = &mem_ops;
    media.ctx = &m;
    media.size_bytes = m.size;
    media.read_only = 0;

    memset(page, 0, sizeof(page));
    pg->version_frontend = VCABLK_VERSION_FRONTEND;
    pg->dev_page_size = PAGE_MEM;
    pg->reinit_dev_page = 1;
    pg->num_devices = 1;
    dev->response.request_ring = 0x100000;
    dev->response.completion_ring = 0x200000;
    dev->response.done_db = 0x55;
    dev->size_bytes = m.size;

    init_req_ring(req, 8, 0x100000);
    init_done_ring(done, 4, 0x200000);
    check("service disk open", (unsigned long long)(long long)
          vca_blk_disk_open(&disk, pg, 0, req, sizeof(req), done,
                            sizeof(done)), 0);
    check("service doorbell", (unsigned long long)(long long)disk.done_db,
          0x55);

    /* One READ, delivered straight into the card page buffer. */
    card_put_request(req, 8, 0, 0x11, VCABLK_CMD_READ, 4, 8, 0x200);
    req_hdr->last_add = 1;
    check("service read posted", (unsigned long long)(long long)
          vca_blk_disk_service(&disk, &media, card_copy, card), 1);
    check("service read cookie", comp[0].cookie, 0x11);
    check("service read ret", (unsigned long long)(long long)comp[0].ret, 0);
    check("service read data", (unsigned long long)memcmp(card + 0x200,
          m.data + 4 * 512, 4096), 0);
    check("service read consumed", req_hdr->last_used, 1);
    check("service read done head", done_hdr->last_add, 1);

    /* One WRITE framed by SYNC on both ends. */
    card_put_request(req, 8, 1, 0x22, VCABLK_CMD_SYNC, 0, 0, 0);
    card_put_request(req, 8, 2, 0x22, VCABLK_CMD_WRITE, 10, 4, 0x1000);
    card_put_request(req, 8, 3, 0x22, VCABLK_CMD_WRITE, 14, 4, 0x1800);
    card_put_request(req, 8, 4, 0x22, VCABLK_CMD_SYNC, 0, 0, 0);
    memset(card + 0x1000, 0x5A, 2048);
    memset(card + 0x1800, 0xA5, 2048);
    req_hdr->last_add = 5;
    check("service write posted", (unsigned long long)(long long)
          vca_blk_disk_service(&disk, &media, card_copy, card), 1);
    check("service write ret", (unsigned long long)(long long)comp[1].ret, 0);
    check("service write data", (unsigned long long)memcmp(m.data + 10 * 512,
          card + 0x1000, 2048), 0);
    check("service write syncs", m.syncs, 2);
    check("service write done head", done_hdr->last_add, 2);

    /* An inconsistent batch is still consumed and completed with EIO. */
    card_put_request(req, 8, 5, 0x33, VCABLK_CMD_READ, 0, 1, 0);
    card_put_request(req, 8, 6, 0x33, VCABLK_CMD_WRITE, 1, 1, 0);
    req_hdr->last_add = 7;
    m.reads = 0;
    m.writes = 0;
    check("service bad batch posted", (unsigned long long)(long long)
          vca_blk_disk_service(&disk, &media, card_copy, card), 1);
    check("service bad batch cookie", comp[2].cookie, 0x33);
    check("service bad batch ret", (unsigned long long)(long long)comp[2].ret,
          0xFFFFFFFFFFFFFFFBull);
    check("service bad batch no io",
          (unsigned long long)(m.reads + m.writes), 0);

    /* The 4-deep completion ring fills: the next request stays queued. */
    card_put_request(req, 8, 7, 0x44, VCABLK_CMD_READ, 0, 8, 0);
    req_hdr->last_add = 8;
    check("service fills done ring", (unsigned long long)(long long)
          vca_blk_disk_service(&disk, &media, card_copy, card), 1);
    check("service done ring full", done_hdr->last_add, 4);

    /* The card's next counter is 8, which wraps to slot 0. */
    card_put_request(req, 8, 8, 0x55, VCABLK_CMD_READ, 0, 8, 0);
    req_hdr->last_add = 9;
    check("service blocked while full", (unsigned long long)(long long)
          vca_blk_disk_service(&disk, &media, card_copy, card), 0);
    check("service blocked consumed nothing", req_hdr->last_used, 8);

    /* The card consumes its completions; service resumes. */
    done_hdr->last_used = 4;
    check("service resumes", (unsigned long long)(long long)
          vca_blk_disk_service(&disk, &media, card_copy, card), 1);
    check("service resumed cookie", comp[0].cookie, 0x55);
    check("service resumed consumed", req_hdr->last_used, 9);

    check("service empty", (unsigned long long)(long long)
          vca_blk_disk_service(&disk, &media, card_copy, card), 0);
    check("service bad args", (unsigned long long)(long long)
          vca_blk_disk_service(NULL, &media, card_copy, card),
          0xFFFFFFFFFFFFFFFFull);
}

static void
test_commands(void)
{
    static uint8_t buf[PAGE_MEM];
    static uint8_t req[REQ_RING_MEM];
    static uint8_t done[DONE_RING_MEM];
    vcablk_dev_page *pg = (vcablk_dev_page *)buf;
    vcablk_device_ctrl *dev;
    vca_blk_page_info info;
    vca_blk_disk disk;
    char name[VCABLK_FRONTEND_NAME_SIZE];
    uint8_t ack = 0;
    int32_t status = 0;

    printf("[commands]\n");

    memset(buf, 0, sizeof(buf));
    pg->version_frontend = VCABLK_VERSION_FRONTEND;
    pg->dev_page_size = PAGE_MEM;
    pg->reinit_dev_page = 1;
    pg->num_devices = 8;
    pg->notify_frontend_db = 0x21;
    vca_blk_page_validate(buf, sizeof(buf), &info);

    check("attach returns probe db", (unsigned long long)(long long)
          vca_blk_page_attach(pg, 0x17, name), 0x21);

    dev = vca_blk_device(pg, 0);
    dev->size_bytes = 64ull * 1024 * 1024;
    dev->read_only = 0;

    check("issue create", (unsigned long long)(long long)
          vca_blk_cmd_issue(pg, 0, VCABLK_CMD_CREATE), 0x21);
    check("command visible", dev->command, VCABLK_CMD_CREATE);
    check("issue while busy", (unsigned long long)(long long)
          vca_blk_cmd_issue(pg, 0, VCABLK_CMD_RUN), 0xFFFFFFFFFFFFFFFFull);
    check("issue bad id", (unsigned long long)(long long)
          vca_blk_cmd_issue(pg, VCABLK_MAX_DEVICES, VCABLK_CMD_RUN),
          0xFFFFFFFFFFFFFFFFull);
    check("issue zero command", (unsigned long long)(long long)
          vca_blk_cmd_issue(pg, 0, 0), 0xFFFFFFFFFFFFFFFFull);
    check("no ack yet", (unsigned long long)(long long)
          vca_blk_cmd_take_ack(pg, 0, &ack, &status), 0);

    /* The card answers CREATE with its rings and completion doorbell. */
    init_req_ring(req, VCABLK_REQ_RING_DEPTH, 0x100000);
    init_done_ring(done, VCABLK_DONE_RING_DEPTH, 0x200000);
    dev->response.request_ring = 0x100000;
    dev->response.request_ring_size = ((vcablk_ring *)req)->size_alloc;
    dev->response.completion_ring = 0x200000;
    dev->response.completion_ring_size = ((vcablk_ring *)done)->size_alloc;
    dev->response.done_db = 0x31;
    dev->response.status = 0;
    dev->response.command_ack = VCABLK_CMD_CREATE;
    dev->command = 0;

    check("take create ack", (unsigned long long)(long long)
          vca_blk_cmd_take_ack(pg, 0, &ack, &status), 1);
    check("create ack command", ack, VCABLK_CMD_CREATE);
    check("create ack status", (unsigned long long)(long long)status, 0);
    check("ack cleared", dev->response.command_ack, 0);
    check("ack one-shot", (unsigned long long)(long long)
          vca_blk_cmd_take_ack(pg, 0, &ack, &status), 0);

    check("disk open", (unsigned long long)(long long)
          vca_blk_disk_open(&disk, pg, 0, req, sizeof(req),
                            done, sizeof(done)), 0);
    check("disk id", disk.id, 0);
    check("disk done db", (unsigned long long)(long long)disk.done_db, 0x31);
    check("disk size", disk.size_bytes, 64ull * 1024 * 1024);
    check("disk read only", disk.read_only, 0);
    check("disk request ring", disk.req.num, VCABLK_REQ_RING_DEPTH);
    check("disk completion ring", disk.done.num, VCABLK_DONE_RING_DEPTH);

    /* CREATE is always followed by RUN. */
    check("issue run", (unsigned long long)(long long)
          vca_blk_cmd_issue(pg, 0, VCABLK_CMD_RUN), 0x21);
    dev->response.status = 0;
    dev->response.command_ack = VCABLK_CMD_RUN;
    dev->command = 0;
    check("take run ack", (unsigned long long)(long long)
          vca_blk_cmd_take_ack(pg, 0, &ack, &status), 1);
    check("run ack command", ack, VCABLK_CMD_RUN);

    /* Errors the card can report, and the rings it can omit. */
    dev->response.command_ack = VCABLK_CMD_STOP_FORCE;
    dev->response.status = 0xFFFFFFFB;          /* -EIO */
    check("take error ack", (unsigned long long)(long long)
          vca_blk_cmd_take_ack(pg, 0, &ack, &status), 1);
    check("error ack status", (unsigned long long)(long long)status,
          0xFFFFFFFFFFFFFFFBull);

    dev->response.request_ring = 0;
    check("disk without rings", (unsigned long long)(long long)
          vca_blk_disk_open(&disk, pg, 0, req, sizeof(req),
                            done, sizeof(done)), 0xFFFFFFFFFFFFFFFEull);

    dev->response.request_ring = 0x100000;
    dev->response.done_db = -1;
    check("disk without done db", (unsigned long long)(long long)
          vca_blk_disk_open(&disk, pg, 0, req, sizeof(req),
                            done, sizeof(done)), 0xFFFFFFFFFFFFFFFDull);

    dev->response.done_db = 0x31;
    init_done_ring(done, 64, 0x200000);         /* deeper than protocol */
    check("disk with bad completion ring", (unsigned long long)(long long)
          vca_blk_disk_open(&disk, pg, 0, req, sizeof(req),
                            done, sizeof(done)), 0xFFFFFFFFFFFFFFFBull);
}

int
main(void)
{
    test_layout();
    test_page();
    test_ring_open();
    test_fetch();
    test_completion();
    test_exec();
    test_service();
    test_commands();

    printf("\n%s (%d failures)\n", Failures ? "FAILED" : "PASSED", Failures);
    return Failures ? 1 : 0;
}
