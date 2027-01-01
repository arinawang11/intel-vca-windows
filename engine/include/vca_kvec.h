/*
 * vca_kvec.h - kvec ring, the only cross-side data channel.
 *
 * One vca_kvec_buf describes a vop_peer_kvec_buf_header region (32 B header +
 * 3 rings of `num` peer_kvec slots + a used ring of `num` entries).  The
 * same type is used for our own buffer (consumer view) and for the peer's
 * buffer (producer view); the two counter arrays are disjoint in practice.
 *
 * Ownership rules, from vop_kvec_buff.c:
 *   - the owner formats the header and advertises send_max_size[3];
 *   - the poster copies its receive kvecs into the *peer's* rings and bumps
 *     the peer's idx[ring];
 *   - the peer fetches them from its own buffer, transfers the data, and
 *     writes a used entry into the *poster's* used ring.
 */
#pragma once

#include "vca_proto.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Ring thresholds used by get_ring_id_write(), vop_kvec_buff.c:46-48. */
#define VCA_MTU_DEFAULT             (1518u + VCA_SEND_ALIGN_OVERHEAD)
#define VCA_MTU_JUMBO               (9018u + VCA_SEND_ALIGN_OVERHEAD)
#define VCA_MTU_MAX                 (65540u + VCA_SEND_ALIGN_OVERHEAD)

#define VCA_KVEC_FLAG_IN_USE        0x01u
#define VCA_KVEC_FLAG_CANCELLED     0x02u

typedef struct vca_kvec_buf {
    vca_peer_kvec_buf_header *hdr;
    uint32_t num;

    /* producer side: positions written into this buffer by us */
    uint16_t write_cnt[VCA_KVEC_NUM_RINGS];
    uint16_t used_write_cnt;

    /* consumer side: positions read from this buffer by us */
    uint16_t read_cnt[VCA_KVEC_NUM_RINGS];
    uint16_t used_read_cnt;

    /* capacities this side advertises for its own rings */
    uint32_t send_max[VCA_KVEC_NUM_RINGS];
} vca_kvec_buf;

/* Owner-side setup: clears the header and used ring, advertises capacities. */
void vca_kvec_format(vca_kvec_buf *k, void *mem, uint32_t num,
                     const uint32_t send_max[VCA_KVEC_NUM_RINGS]);

/* Peer-side bind: same layout, no writes to the buffer. */
void vca_kvec_attach(vca_kvec_buf *k, void *mem, uint32_t num);

/* Size -> ring choice, exact copy of get_ring_id_write(); -1 if too small. */
int vca_kvec_ring_for_size(uint32_t payload_len);

/* Peer advertises capacities; pick the first ring that can hold size. */
int vca_kvec_ring_for_capacity(const uint32_t send_max[VCA_KVEC_NUM_RINGS],
                               uint32_t payload_len);

/*
 * Post one receive buffer: exactly two kvecs (header + payload), matching
 * the reference data path, which rejects chains with any other count.  head
 * identifies the entry to complete later.  payload_len is the second iov
 * length, which selects the ring (get_ring_id_write).  Returns the ring id,
 * or -1.
 */
int vca_kvec_put(vca_kvec_buf *peer, uint16_t head, const vca_kvec iov[2],
                 uint32_t count, uint32_t payload_len);

/*
 * Fetch the next posted entry from our own buffer.  Adjacent slots sharing
 * the same head are merged.  Returns 0 if empty, 1 if an entry was returned,
 * -1 on bad arguments.
 */
int vca_kvec_get(vca_kvec_buf *own, uint32_t ring_id, uint16_t *head,
                 vca_kvec iov[2], uint32_t *count);

/* Post a completion into the poster's used ring. */
void vca_kvec_put_used(vca_kvec_buf *poster, uint16_t head, uint32_t len);

/* Reap one completion from our own used ring.  0 if empty, 1 on success. */
int vca_kvec_get_used(vca_kvec_buf *own, uint16_t *head, uint32_t *len);

#ifdef __cplusplus
}
#endif
