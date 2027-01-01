/*
 * vca_vring.h - one local split ring (legacy virtio layout, 1024 entries).
 *
 * Each side owns two rings and never touches the peer's.  Buffers are added
 * locally, their addresses are forwarded to the peer through the kvec ring,
 * and completions are written back by the local kvec-used handler.
 *
 * An entry is a chain of up to two descriptors: for virtio-net the first
 * covers the 10-byte virtio header area and the second the frame payload.
 */
#pragma once

#include "vca_kvec.h"

#ifdef __cplusplus
extern "C" {
#endif

#define VCA_RING_MAX_DESC           2u
/* PAGE_ALIGN(vring_size(1024,4096) + 8) = 32768. */
#define VCA_RING_MEM_SIZE           32768u

typedef struct vca_ring {
    void *mem;
    uint32_t len;
    vca_vring vr;
    uint16_t desc_cursor;       /* next free descriptor index */
    uint16_t last_avail;        /* avail slot we will consume next */
    uint16_t last_used;         /* used slot we will fill next */
    uint32_t desc_inflight;     /* descriptors currently owned by the ring */
} vca_ring;

/* mem must be at least vca_vring_size(num, 4096) bytes and 4 KiB aligned. */
int vca_ring_init(vca_ring *r, void *mem, uint32_t len, uint32_t num);

/*
 * Add a buffer to the avail ring.  Descriptors with len 0 are skipped.
 * Returns the head index, or 0xFFFF when the ring is out of descriptors.
 * A descriptor becomes free again only when its entry is completed.
 */
uint16_t vca_ring_add(vca_ring *r, uint64_t addr0, uint32_t len0,
                      uint64_t addr1, uint32_t len1);

/* Look at (peek) or consume (pop) the next avail entry. */
int vca_ring_peek(vca_ring *r, uint16_t *head,
                  vca_kvec iov[VCA_RING_MAX_DESC], uint32_t *count);
int vca_ring_pop(vca_ring *r, uint16_t *head,
                 vca_kvec iov[VCA_RING_MAX_DESC], uint32_t *count);

/*
 * Give the descriptors an entry owns back to the ring without reporting a
 * completion.  For RX rings, whose used ring has no reader: the peer reads the
 * kvec used ring instead, but desc_inflight still has to be replenished or
 * vca_ring_add() eventually refuses every post.
 */
void vca_ring_release(vca_ring *r, uint16_t head);

/* Report a finished buffer; len is the number of bytes transferred. */
void vca_ring_complete(vca_ring *r, uint16_t head, uint32_t len);

static inline uint16_t
vca_ring_avail_pending(const vca_ring *r)
{
    return (uint16_t)(r->vr.avail->idx - r->last_avail);
}

#ifdef __cplusplus
}
#endif
