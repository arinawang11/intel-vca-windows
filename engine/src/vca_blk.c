/*
 * vca_blk.c - vcablk host side.  See vca_blk.h.
 */
#include <stdio.h>
#include <string.h>

#include "vca_blk.h"

int
vca_blk_page_validate(const void *page, uint32_t mapped_len,
                      vca_blk_page_info *info)
{
    const vcablk_dev_page *pg = (const vcablk_dev_page *)page;
    uint32_t num;
    uint32_t max_devs;

    if (pg == NULL || info == NULL) {
        return -1;
    }
    if (mapped_len < VCABLK_PAGE_HDR_SIZE) {
        return -3;
    }
    if (pg->version_frontend != VCABLK_VERSION_FRONTEND) {
        return -2;
    }
    if (pg->dev_page_size < VCABLK_PAGE_HDR_SIZE ||
        mapped_len < pg->dev_page_size) {
        return -3;
    }
    if (pg->reinit_dev_page == 0) {
        return -4;
    }
    if (pg->destroy_devpage != 0) {
        return -5;
    }

    max_devs = (pg->dev_page_size - VCABLK_PAGE_HDR_SIZE) /
               (uint32_t)sizeof(vcablk_device_ctrl);
    if (pg->num_devices > max_devs) {
        return -6;
    }

    num = pg->num_devices;
    if (num > VCABLK_MAX_DEVICES) {
        num = VCABLK_MAX_DEVICES;
    }

    info->dev_page_size = pg->dev_page_size;
    info->num_devices = num;
    memcpy(info->name, pg->name, VCABLK_FRONTEND_NAME_SIZE);
    info->name[VCABLK_FRONTEND_NAME_SIZE - 1] = '\0';
    return 0;
}

int32_t
vca_blk_page_attach(vcablk_dev_page *pg, int32_t notify_backend_db,
                    char name[VCABLK_FRONTEND_NAME_SIZE])
{
    if (pg == NULL) {
        return -1;
    }

    if (name != NULL) {
        memcpy(name, pg->name, VCABLK_FRONTEND_NAME_SIZE);
        name[VCABLK_FRONTEND_NAME_SIZE - 1] = '\0';
    }

    if (pg->num_devices > VCABLK_MAX_DEVICES) {
        pg->num_devices = VCABLK_MAX_DEVICES;
    }
    pg->notify_backend_db = notify_backend_db;
    pg->reinit_dev_page = 0;
    vca_blk_wmb();
    pg->valid_magic_bcknd = VCABLK_MAGIC_BCKND;
    vca_blk_wmb();
    return pg->notify_frontend_db;
}

int
vca_blk_disk_open(vca_blk_disk *disk, vcablk_dev_page *page, uint32_t dev_id,
                  void *req_mem, uint32_t req_len,
                  void *done_mem, uint32_t done_len)
{
    vcablk_device_ctrl *dev;
    int rc;

    if (disk == NULL || page == NULL || req_mem == NULL || done_mem == NULL ||
        dev_id >= page->num_devices) {
        return -1;
    }

    dev = vca_blk_device(page, dev_id);
    if (dev->response.request_ring == 0 ||
        dev->response.completion_ring == 0) {
        return -2;
    }
    if (dev->response.done_db < 0) {
        return -3;
    }

    rc = vca_blk_req_ring_open(&disk->req, req_mem, req_len);
    if (rc != 0) {
        return -4;
    }
    rc = vca_blk_done_ring_open(&disk->done, done_mem, done_len);
    if (rc != 0) {
        return -5;
    }

    disk->id = dev_id;
    disk->done_db = dev->response.done_db;
    disk->size_bytes = dev->size_bytes;
    disk->read_only = dev->read_only;
    /*
     * trace is optional and every caller installs it *after* open, so it has
     * to start out NULL.  Leaving it untouched kept whatever was on the
     * caller's stack: vca_blkboot declares `vca_blk_disk disk;` uninitialized
     * and only assigns trace when --verbose is given, so the service loop
     * called a garbage pointer on the first request and the process died with
     * 0xc0000005 (module "unknown", BEX64) before a single sector moved.
     */
    disk->trace = NULL;
    disk->trace_ctx = NULL;
    return 0;
}

int32_t
vca_blk_cmd_issue(vcablk_dev_page *page, uint32_t dev_id, uint8_t cmd)
{
    vcablk_device_ctrl *dev;

    if (page == NULL || cmd == 0 || dev_id >= page->num_devices) {
        return -1;
    }
    dev = vca_blk_device(page, dev_id);
    if (dev->command != 0) {
        return -1;
    }

    /* The ack and status fields belong to the previous command. */
    dev->response.status = 0;
    dev->response.command_ack = 0;
    vca_blk_wmb();
    dev->command = cmd;
    vca_blk_wmb();
    return page->notify_frontend_db;
}

int
vca_blk_cmd_take_ack(vcablk_dev_page *page, uint32_t dev_id,
                     uint8_t *cmd, int32_t *status)
{
    vcablk_device_ctrl *dev;

    if (page == NULL || cmd == NULL || status == NULL ||
        dev_id >= page->num_devices) {
        return -1;
    }

    dev = vca_blk_device(page, dev_id);
    if (dev->response.command_ack == 0) {
        return 0;
    }

    *cmd = dev->response.command_ack;
    *status = (int32_t)dev->response.status;
    dev->response.command_ack = 0;
    vca_blk_wmb();
    return 1;
}

static int
ring_open(vca_blk_ring *ring, void *mem, uint32_t mapped_len,
          uint32_t elem_size, uint32_t max_num)
{
    vcablk_ring *hdr = (vcablk_ring *)mem;
    uint64_t need;

    if (ring == NULL || mem == NULL || mapped_len < VCABLK_RING_HDR_SIZE) {
        return -1;
    }
    if (hdr->elem_size != elem_size) {
        return -2;
    }
    /*
     * num_elems may be 1: the node BIOS frontend allocates its rings through
     * vcablk_init_ring(), which only insists on a power of two
     * (vcablk.c:98-101), and a BIOS build that issues one request at a time
     * asks for exactly that.  Ring arithmetic still works - the counter wraps
     * at 2*1 - the throughput is just serialised, which is fine for a boot.
     */
    if (hdr->num_elems < 1 || hdr->num_elems > max_num ||
        (hdr->num_elems & (hdr->num_elems - 1)) != 0) {
        return -3;
    }

    need = VCABLK_RING_HDR_SIZE + (uint64_t)hdr->num_elems * elem_size;
    if (hdr->size_alloc < need || mapped_len < need) {
        return -4;
    }
    if (hdr->dma_addr == 0) {
        return -5;
    }

    ring->hdr = hdr;
    ring->num = hdr->num_elems;
    ring->last = 0;
    return 0;
}

int
vca_blk_req_ring_open(vca_blk_ring *ring, void *mem, uint32_t mapped_len)
{
    int rc = ring_open(ring, mem, mapped_len, (uint32_t)sizeof(vcablk_request),
                       VCABLK_REQ_RING_DEPTH);

    if (rc == 0) {
        /* Consumer position; the card is the only writer of last_add. */
        ring->last = ring->hdr->last_used;
    }
    return rc;
}

int
vca_blk_done_ring_open(vca_blk_ring *ring, void *mem, uint32_t mapped_len)
{
    return ring_open(ring, mem, mapped_len,
                     (uint32_t)sizeof(vcablk_completion),
                     VCABLK_DONE_RING_DEPTH);
}

uint32_t
vca_blk_req_fetch(vca_blk_ring *ring,
                  vcablk_request seg[VCABLK_MAX_PARTS_PER_REQUEST])
{
    uint16_t last_add;
    uint16_t used;
    uint16_t cookie = 0;
    uint32_t n = 0;

    if (ring == NULL || seg == NULL) {
        return 0;
    }

    last_add = ring->hdr->last_add;
    used = ring->last;

    /*
     * Counters live in [0, 2*num): vca_blk_counter_add() masks with
     * (num << 1) - 1, so a value outside that window can never be reached by
     * walking the ring.  A destroyed device page reads back as 0xFF fill, so
     * its last_add becomes 0xFFFF and used would step past it forever - the
     * producer loop would then spin at 100% CPU and never look at the new
     * page again.  Treat such a header as "no work".
     */
    if ((uint32_t)last_add >= ring->num * 2u) {
        return 0;
    }

    while (used != last_add && n < VCABLK_MAX_PARTS_PER_REQUEST) {
        const vcablk_request *src =
            &((const vcablk_request *)vca_blk_ring_elems(ring->hdr))[
                vca_blk_counter_index(used, ring->num)];

        if (cookie == 0) {
            /*
             * Cookie 0 marks an unused slot.  The reference consumes it and
             * waits for the next valid cookie (vcablk_bcknd_disk.c:755-763).
             */
            if (src->cookie == 0) {
                used = vca_blk_counter_add(used, ring->num);
                continue;
            }
            cookie = src->cookie;
        } else if (src->cookie != cookie) {
            /* Leave this entry for the next fetch. */
            break;
        }

        seg[n++] = *src;
        used = vca_blk_counter_add(used, ring->num);
    }

    /*
     * The ring is cleared before the request runs, so a slow media backend
     * never blocks the card's producer.
     */
    ring->last = used;
    ring->hdr->last_used = used;
    vca_blk_wmb();
    return n;
}

int
vca_blk_req_parse(const vcablk_request seg[VCABLK_MAX_PARTS_PER_REQUEST],
                  uint32_t count, vca_blk_req_info *info)
{
    uint16_t cookie;
    uint64_t check_sector;
    uint32_t first = 0;
    uint32_t i;

    if (seg == NULL || info == NULL || count == 0 ||
        count > VCABLK_MAX_PARTS_PER_REQUEST) {
        return -1;
    }

    cookie = seg[0].cookie;
    info->cookie = cookie;
    info->sectors_num = 0;
    info->sync_before = 0;
    info->sync_after = (seg[count - 1].request_type == VCABLK_CMD_SYNC);

    if (seg[0].request_type == VCABLK_CMD_SYNC) {
        if (count == 1) {
            info->sector = 0;
            info->type = VCABLK_CMD_SYNC;
            info->phys_buff = seg[0].phys_buff;
            info->num_segs = count;
            return 0;
        }
        info->sync_before = 1;
        first = 1;
    }

    info->type = seg[first].request_type;
    info->sector = seg[first].sector;
    check_sector = info->sector;

    if (info->type != VCABLK_CMD_READ &&
        info->type != VCABLK_CMD_WRITE &&
        info->type != VCABLK_CMD_SYNC) {
        return -1;
    }

    for (i = 0; i < count; i++) {
        if (seg[i].cookie != cookie) {
            return -1;
        }

        /*
         * Only the first and last segment may be SYNC; they carry no sector
         * information and do not take part in the continuity check.
         */
        if (seg[i].request_type == VCABLK_CMD_SYNC &&
            (i == 0 || i + 1 == count)) {
            continue;
        }

        if (seg[i].request_type != info->type) {
            return -1;
        }
        if (seg[i].sector != check_sector) {
            return -1;
        }
        check_sector += seg[i].sectors_num;
        info->sectors_num += seg[i].sectors_num;
    }

    /* Diagnostics only: where the card wants this request's bytes. */
    info->phys_buff = seg[first].phys_buff;
    info->num_segs = count;

    return 0;
}

int
vca_blk_exec(const vca_blk_req_info *info,
             const vcablk_request *seg, uint32_t count,
             vca_blk_media *media,
             vca_blk_copy_fn copy, void *copy_ctx, int *result)
{
    uint8_t bounce[VCABLK_XFER_CHUNK];
    uint32_t i;
    int err = 0;

    if (info == NULL || seg == NULL || media == NULL || media->ops == NULL ||
        media->ops->read == NULL || media->ops->write == NULL ||
        copy == NULL || result == NULL ||
        count == 0 || count > VCABLK_MAX_PARTS_PER_REQUEST) {
        return -1;
    }

    *result = 0;

    if (info->type == VCABLK_CMD_SYNC) {
        if (media->ops->sync != NULL && media->ops->sync(media->ctx) != 0) {
            *result = VCABLK_EIO;
        }
        return 0;
    }
    if (info->type != VCABLK_CMD_READ && info->type != VCABLK_CMD_WRITE) {
        *result = VCABLK_EIO;
        return 0;
    }
    if (info->type == VCABLK_CMD_WRITE && media->read_only) {
        *result = VCABLK_EIO;
        return 0;
    }

    /* The leading SYNC, when present, must complete before any data moves. */
    if (info->sync_before && media->ops->sync != NULL &&
        media->ops->sync(media->ctx) != 0) {
        *result = VCABLK_EIO;
        return 0;
    }

    for (i = 0; i < count && err == 0; i++) {
        const vcablk_request *r = &seg[i];
        uint64_t off;
        uint64_t len;
        uint32_t done = 0;

        /* Boundary SYNC segments carry no data. */
        if (r->request_type == VCABLK_CMD_SYNC &&
            (i == 0 || i + 1 == count)) {
            continue;
        }

        if (r->sector > UINT64_MAX / VCABLK_SECTOR_SIZE) {
            err = 1;
            break;
        }
        off = r->sector * (uint64_t)VCABLK_SECTOR_SIZE;
        len = r->sectors_num * (uint64_t)VCABLK_SECTOR_SIZE;
        if (len > 0xFFFFFFFFull || off > media->size_bytes ||
            len > media->size_bytes - off) {
            err = 1;
            break;
        }

        while (done < len) {
            uint32_t chunk = (uint32_t)((len - done) > VCABLK_XFER_CHUNK
                                        ? VCABLK_XFER_CHUNK : (len - done));

            if (info->type == VCABLK_CMD_READ) {
                if (media->ops->read(media->ctx, off + done, bounce,
                                     chunk) != 0 ||
                    copy(copy_ctx, r->phys_buff + done, chunk, bounce,
                         1) != 0) {
                    err = 1;
                    break;
                }
            } else {
                if (copy(copy_ctx, r->phys_buff + done, chunk, bounce,
                         0) != 0 ||
                    media->ops->write(media->ctx, off + done, bounce,
                                      chunk) != 0) {
                    err = 1;
                    break;
                }
            }
            done += chunk;
        }
    }

    if (err == 0 && info->sync_after && media->ops->sync != NULL &&
        media->ops->sync(media->ctx) != 0) {
        err = 1;
    }

    *result = err ? VCABLK_EIO : 0;
    return 0;
}

int
vca_blk_disk_service(vca_blk_disk *disk, vca_blk_media *media,
                     vca_blk_copy_fn copy, void *copy_ctx)
{
    int posted = 0;

    if (disk == NULL || disk->req.hdr == NULL || disk->done.hdr == NULL ||
        media == NULL || media->ops == NULL || copy == NULL) {
        return -1;
    }

    for (;;) {
        vcablk_request seg[VCABLK_MAX_PARTS_PER_REQUEST];
        vca_blk_req_info info;
        uint32_t n;
        int result;

        /* Never consume a request we cannot acknowledge. */
        if (vca_blk_ring_full(disk->done.hdr->last_add,
                              disk->done.hdr->last_used, disk->done.num)) {
            break;
        }

        n = vca_blk_req_fetch(&disk->req, seg);
        if (n == 0) {
            break;
        }

        if (vca_blk_req_parse(seg, n, &info) != 0) {
            /*
             * The node never gets an explanation for an EIO, so leave one
             * here: a rejected request is the difference between "the image
             * is corrupt" and "we misread the ring".
             */
            fprintf(stderr,
                    "vca_blk: rejected request: segs %u cookie %u type %u "
                    "sector %llu sectors %u phys 0x%llx\n",
                    (unsigned)n, (unsigned)seg[0].cookie,
                    (unsigned)seg[0].request_type,
                    (unsigned long long)seg[0].sector,
                    (unsigned)seg[0].sectors_num,
                    (unsigned long long)seg[0].phys_buff);
            vca_blk_done_put(&disk->done, seg[0].cookie, VCABLK_EIO);
            posted++;
            continue;
        }

        if (vca_blk_exec(&info, seg, n, media, copy, copy_ctx, &result) != 0) {
            result = VCABLK_EIO;
        }
        if (disk->trace != NULL) {
            disk->trace(disk->trace_ctx, &info, result);
        }
        vca_blk_done_put(&disk->done, info.cookie, result);
        posted++;
    }

    return posted;
}

int
vca_blk_done_put(vca_blk_ring *ring, uint16_t cookie, int ret)
{
    uint16_t last_add;
    uint16_t last_used;
    vcablk_completion *ack;

    if (ring == NULL) {
        return -1;
    }

    last_add = ring->hdr->last_add;
    last_used = ring->hdr->last_used;
    if (vca_blk_ring_full(last_add, last_used, ring->num)) {
        return -2;
    }

    ack = &((vcablk_completion *)vca_blk_ring_elems(ring->hdr))[
        vca_blk_counter_index(last_add, ring->num)];
    ack->cookie = cookie;
    ack->ret = (int8_t)ret;
    vca_blk_wmb();

    ring->hdr->last_add = vca_blk_counter_add(last_add, ring->num);
    vca_blk_wmb();
    return 0;
}
