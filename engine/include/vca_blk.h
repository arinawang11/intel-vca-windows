/*
 * vca_blk.h - host side of vcablk: device page handshake, request ring and
 * completion ring.
 *
 * vcablk is Intel's own block protocol, not virtio-blk.  The card allocates an
 * 8 KiB coherent page, publishes it through bootparam->blockio_dp and rings
 * blockio_ftb_db; the host maps the page, validates it, writes back a magic
 * and its own doorbell, and then services the per-disk rings the card
 * publishes in devs[i].response.
 *
 *   vcablk_bcknd.c:644-732     vcablk_bcknd_open_dev_page()
 *   vcablk_bcknd.c:282-343     ftb_work() page handshake
 *   vcablk_bcknd_disk.c:735-778 get_next_request()
 *   vcablk_bcknd_disk.c:554-647 request_get_info()
 *   vcablk_bcknd_disk.c:222-266 send_response()
 *
 * License: GPL-2.0-only
 */
#pragma once

#include "vca_proto.h"

#if defined(_MSC_VER)
#include <intrin.h>             /* _ReadWriteBarrier */
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define VCABLK_MAX_PARTS_PER_REQUEST  VCABLK_MAX_PARTS

/* Error the card understands in a completion's int8_t ret (Linux -EIO). */
#define VCABLK_EIO                    (-5)

/* Data is moved page by page, like the reference backend (4 KiB ioremap). */
#define VCABLK_XFER_CHUNK             4096u

typedef struct vca_blk_page_info {
    uint32_t dev_page_size;
    uint32_t num_devices;       /* clamped to VCABLK_MAX_DEVICES */
    char name[VCABLK_FRONTEND_NAME_SIZE];
} vca_blk_page_info;

typedef struct vca_blk_req_info {
    uint16_t cookie;
    uint8_t type;               /* VCABLK_CMD_READ / WRITE / SYNC */
    uint64_t sector;            /* first sector of the whole request */
    uint64_t sectors_num;       /* total, all segments summed */
    uint64_t phys_buff;         /* first segment's device-side DMA target */
    uint32_t num_segs;          /* segments in this request */
    int sync_before;
    int sync_after;
} vca_blk_req_info;

/*
 * Our view of one shared ring.  `last` is the counter of our own side:
 * last_used for the request ring (we consume), unused for the completion
 * ring (we always re-read last_add, since we are its only writer).
 */
typedef struct vca_blk_ring {
    vcablk_ring *hdr;
    uint32_t num;
    uint16_t last;
} vca_blk_ring;

/* Called once per request after it has been parsed and executed.  Optional;
 * diagnostics only, so it must not change behaviour. */
typedef void (*vca_blk_trace_fn)(void *ctx, const struct vca_blk_req_info *info,
                                 int result);

/* One disk the card frontend created, ready to serve requests. */
typedef struct vca_blk_disk {
    uint32_t id;
    int32_t done_db;            /* card doorbell for completions */
    uint64_t size_bytes;
    int read_only;
    vca_blk_ring req;           /* card produces, we consume */
    vca_blk_ring done;          /* we produce, card consumes */
    vca_blk_trace_fn trace;     /* optional, NULL when unused */
    void *trace_ctx;
} vca_blk_disk;

/*
 * Storage behind a disk.  The reference backend opens an image file
 * (vcablk_bcknd_media.c); the ops layer lets a test use memory and leaves
 * room for the RAM disk.
 */
typedef struct vca_blk_media_ops {
    int (*read)(void *ctx, uint64_t offset, void *buf, uint32_t len);
    int (*write)(void *ctx, uint64_t offset, const void *buf, uint32_t len);
    int (*sync)(void *ctx);
} vca_blk_media_ops;

typedef struct vca_blk_media {
    const vca_blk_media_ops *ops;
    void *ctx;
    uint64_t size_bytes;
    int read_only;
} vca_blk_media;

/*
 * Copy between the host buffer and one card-side page buffer.  phys is the
 * segment's phys_buff plus the offset inside it; to_card is 1 when the data
 * must be written to the card (READ request) and 0 when it is read back
 * (WRITE request).  Returns 0 on success.
 */
typedef int (*vca_blk_copy_fn)(void *ctx, uint64_t phys, uint32_t len,
                               void *buf, int to_card);

/*
 * Ring counters wrap at 2*num, not at 2^16: VCA_RB_COUNTER_ADD() masks with
 * (num << 1) - 1, so a 1024-entry ring uses 11-bit counters.  Index inside
 * the ring uses the low log2(num) bits.
 */
static inline uint16_t
vca_blk_counter_add(uint16_t cnt, uint32_t num)
{
    return (uint16_t)((cnt + 1u) & (uint16_t)((num << 1) - 1u));
}

static inline uint32_t
vca_blk_counter_index(uint16_t cnt, uint32_t num)
{
    return (uint32_t)(cnt & (uint16_t)(num - 1u));
}

/* Full when both sides advance one whole lap without meeting. */
static inline int
vca_blk_ring_full(uint16_t head, uint16_t tail, uint32_t num)
{
    return head != tail &&
           vca_blk_counter_index(head, num) == vca_blk_counter_index(tail, num);
}

/*
 * Order element writes before the ring counter that publishes them.  x86
 * keeps store-store order; this only stops the compiler from moving them.
 */
static inline void
vca_blk_wmb(void)
{
#if defined(_MSC_VER)
    _ReadWriteBarrier();
#else
    __atomic_thread_fence(__ATOMIC_RELEASE);
#endif
}

/*
 * Validate the device page the card published.  mapped_len is how much of
 * the page the host can actually read.  Returns 0, or:
 *   -1 bad arguments        -2 frontend version mismatch
 *   -3 dev_page_size unusable for mapped_len
 *   -4 reinit_dev_page not set   -5 destroy_devpage set
 *   -6 num_devices does not fit dev_page_size
 */
int vca_blk_page_validate(const void *page, uint32_t mapped_len,
                          vca_blk_page_info *info);

/*
 * Claim the page after validation: clamp num_devices, publish our doorbell,
 * clear reinit_dev_page, stamp valid_magic_bcknd, and return the frontend
 * name.  Order mirrors vcablk_bcknd_open_dev_page(), which writes the magic
 * last so a stale page is never accepted.
 *
 * Returns the card's probe doorbell (notify_frontend_db): ring it once after
 * attach so the card picks up the CMD_CREATE the host writes next.  -1 if
 * page is NULL.
 */
int32_t vca_blk_page_attach(vcablk_dev_page *page, int32_t notify_backend_db,
                            char name[VCABLK_FRONTEND_NAME_SIZE]);

/*
 * Bind to a ring published by the card.  Both check num_elems (power of two,
 * within the protocol depth), elem_size, size_alloc and dma_addr.  Returns 0,
 * or -1 bad arguments, -2 elem_size, -3 num_elems, -4 size_alloc/mapped_len,
 * -5 dma_addr.
 */
int vca_blk_req_ring_open(vca_blk_ring *ring, void *mem, uint32_t mapped_len);
int vca_blk_done_ring_open(vca_blk_ring *ring, void *mem, uint32_t mapped_len);

/*
 * Bind a disk after the card acked CMD_CREATE: open both rings the card
 * published in devs[id].response and remember its completion doorbell.
 * Returns 0, -1 bad arguments, -2 rings not published yet, -3 bad done_db,
 * -4 the request ring failed to open, -5 the completion ring failed.
 */
int vca_blk_disk_open(vca_blk_disk *disk, vcablk_dev_page *page, uint32_t dev_id,
                      void *req_mem, uint32_t req_len,
                      void *done_mem, uint32_t done_len);

/*
 * Queue one command.  Only one may be in flight per disk.  Returns the card
 * doorbell to ring (>= 0) or -1 (bad arguments, or a command is already
 * pending).  The caller rings the doorbell and later polls
 * vca_blk_cmd_take_ack().
 */
int32_t vca_blk_cmd_issue(vcablk_dev_page *page, uint32_t dev_id, uint8_t cmd);

/*
 * Reap the card's answer, if any: 1 with cmd/status filled and the ack
 * cleared, 0 if the card has not answered yet, -1 bad arguments.
 */
int vca_blk_cmd_take_ack(vcablk_dev_page *page, uint32_t dev_id,
                         uint8_t *cmd, int32_t *status);

/*
 * Pull the next request: consecutive entries with the same cookie, up to
 * VCABLK_MAX_PARTS_PER_REQUEST.  Entries with cookie 0 are dropped, as are
 * everything between them and the next valid cookie.  Advances last_used.
 * Returns the segment count (0 when the ring is empty).
 */
uint32_t vca_blk_req_fetch(vca_blk_ring *ring,
                           vcablk_request seg[VCABLK_MAX_PARTS_PER_REQUEST]);

/*
 * Collapse the segments into one logical request and validate them: same
 * cookie, same type, contiguous sectors.  A leading and/or trailing SYNC is
 * allowed and reported separately.  Returns 0 or -1 (any inconsistency).
 */
int vca_blk_req_parse(const vcablk_request seg[VCABLK_MAX_PARTS_PER_REQUEST],
                      uint32_t count, vca_blk_req_info *info);

/*
 * Post one completion.  Returns 0, -1 bad arguments, -2 when the completion
 * ring is full (the caller should wait for the card and retry; the reference
 * backend waits up to 2 s, vcablk_bcknd_disk.c:229).
 */
int vca_blk_done_put(vca_blk_ring *ring, uint16_t cookie, int ret);

/*
 * Execute one parsed request against the media: SYNC, then every data
 * segment in VCABLK_XFER_CHUNK pieces through copy(), then a final SYNC when
 * the request asked for one.  Media errors are reported through *result as
 * VCABLK_EIO, which the caller posts as the completion's ret; only bad
 * arguments return -1.  Returns 0 whenever *result was filled.
 */
int vca_blk_exec(const vca_blk_req_info *info,
                 const vcablk_request *seg, uint32_t count,
                 vca_blk_media *media,
                 vca_blk_copy_fn copy, void *copy_ctx, int *result);

/*
 * Serve one disk: drain the request ring through parse/exec and post one
 * completion per request.  Stops when the request ring is empty or the
 * completion ring is full; the space check happens before a fetch, so a
 * request is never consumed without its completion.  A batch that fails to
 * parse is completed with the error cookie and VCABLK_EIO, like
 * vcablk_bcknd_disk_request().
 *
 * Not reentrant: one thread per disk.  Returns the number of completions
 * posted; the caller rings disk->done_db once when it is greater than 0, or
 * -1 on bad arguments.
 */
int vca_blk_disk_service(vca_blk_disk *disk, vca_blk_media *media,
                         vca_blk_copy_fn copy, void *copy_ctx);

/*
 * Image file backend.  Returns 0, -1 when the file cannot be opened or
 * measured (a read-only open fails if the file is missing).
 */
int vca_blk_media_file_open(vca_blk_media *media, const char *path,
                            int read_only);
void vca_blk_media_file_close(vca_blk_media *media);

#ifdef __cplusplus
}
#endif
