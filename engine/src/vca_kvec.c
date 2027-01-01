/*
 * vca_kvec.c - kvec ring implementation.  See vca_kvec.h and
 * vop_kvec_buff.c (Intel VCA Linux driver) for the reference behaviour.
 */
#include <string.h>

#ifdef _MSC_VER
#include <intrin.h>
#define VCA_FENCE() _mm_mfence()
#else
#define VCA_FENCE() __sync_synchronize()
#endif

#include "vca_kvec.h"

/* Counters are kept modulo 2*num so that "empty" and "full" differ. */
static uint16_t
kv_add(uint16_t cnt, uint32_t value, uint32_t num)
{
    return (uint16_t)((cnt + value) % (2u * num));
}

static uint32_t
kv_idx(uint16_t cnt, uint32_t num)
{
    return (uint32_t)cnt % num;
}

static int
kv_eq(uint16_t a, uint16_t b, uint32_t num)
{
    return (a % (2u * num)) == (b % (2u * num));
}

void
vca_kvec_format(vca_kvec_buf *k, void *mem, uint32_t num,
                const uint32_t send_max[VCA_KVEC_NUM_RINGS])
{
    uint32_t i;

    memset(k, 0, sizeof(*k));
    memset(mem, 0, vca_kvec_raw_size(num));
    k->hdr = (vca_peer_kvec_buf_header *)mem;
    k->num = num;

    for (i = 0; i < VCA_KVEC_NUM_RINGS; i++) {
        k->send_max[i] = send_max[i];
        k->hdr->send_max_size[i] = send_max[i];
    }
}

void
vca_kvec_attach(vca_kvec_buf *k, void *mem, uint32_t num)
{
    uint32_t i;

    memset(k, 0, sizeof(*k));
    k->hdr = (vca_peer_kvec_buf_header *)mem;
    k->num = num;
    for (i = 0; i < VCA_KVEC_NUM_RINGS; i++) {
        k->send_max[i] = k->hdr->send_max_size[i];
    }
}

int
vca_kvec_ring_for_size(uint32_t payload_len)
{
    if (payload_len < VCA_MTU_DEFAULT) {
        return -1;
    }
    if (payload_len < VCA_MTU_JUMBO) {
        return 0;
    }
    if (payload_len < VCA_MTU_MAX) {
        return 1;
    }
    return 2;
}

int
vca_kvec_ring_for_capacity(const uint32_t send_max[VCA_KVEC_NUM_RINGS],
                           uint32_t payload_len)
{
    uint32_t i;

    for (i = 0; i < VCA_KVEC_NUM_RINGS; i++) {
        if (payload_len <= send_max[i]) {
            return (int)i;
        }
    }
    return (int)VCA_KVEC_NUM_RINGS - 1;
}

int
vca_kvec_put(vca_kvec_buf *peer, uint16_t head, const vca_kvec iov[2],
             uint32_t count, uint32_t payload_len)
{
    vca_peer_kvec *slot;
    uint32_t ring_id;
    uint32_t idx;
    uint32_t i;

    if (peer == NULL || peer->hdr == NULL || iov == NULL) {
        return -1;
    }
    /*
     * Every entry is header + payload.  The consumer advances by the number
     * of merged slots, so a short entry would desynchronise the ring; the
     * reference data path rejects wiov->used != 2 for the same reason.
     */
    if (count != 2) {
        return -1;
    }
    ring_id = (uint32_t)vca_kvec_ring_for_size(payload_len);
    if ((int)ring_id < 0) {
        return -1;
    }

    idx = kv_idx(peer->write_cnt[ring_id], peer->num);
    slot = vca_kvec_slot(peer->hdr, ring_id, peer->num, idx);

    for (i = 0; i < 2; i++) {
        slot[i].iov.iov_base = iov[i].iov_base;
        slot[i].iov.iov_len = iov[i].iov_len;
        slot[i].head = head;
        slot[i].flags = 0;
    }

    /*
     * Advertise the ring's capacity in the peer's header, as vop_kvec_put()
     * does (vop_kvec_buff.c:464-475).  The peer picks the ring it fetches a
     * destination from with vop_kvec_size_to_ring_id(), which reads these
     * fields and falls back to the BIG ring when they are all zero:
     *
     *     for (ring_id = 0; ring_id < KVEC_BUF_NUM; ++ring_id)
     *         if (size <= *rings[ring_id].send_max_size)
     *             return ring_id;
     *     return KVEC_BUF_NUM - 1;
     *
     * Left at zero, every buffer we post into ring 0 is looked for in ring 2
     * and never found: the peer's transfer_wait() spins in
     * vop_wait_for_avail_desc() forever, so nothing is ever written back and
     * the node->host direction stays silent.  Publish the running minimum the
     * reference publishes -- it records the smallest buffer ever placed on
     * the ring, not the last one.
     */
    if (peer->hdr->send_max_size[ring_id] == 0 ||
        peer->hdr->send_max_size[ring_id] > payload_len) {
        peer->hdr->send_max_size[ring_id] = payload_len;
        VCA_FENCE();
    }

    /* Each posted buffer occupies two adjacent slots (vop_kvec_put). */
    peer->write_cnt[ring_id] = kv_add(peer->write_cnt[ring_id], 2, peer->num);
    VCA_FENCE();
    peer->hdr->idx[ring_id] = peer->write_cnt[ring_id];
    return (int)ring_id;
}

int
vca_kvec_get(vca_kvec_buf *own, uint32_t ring_id, uint16_t *head,
             vca_kvec iov[2], uint32_t *count)
{
    vca_peer_kvec *ring;
    uint16_t avail;
    uint16_t cur;
    uint16_t head_value;
    uint32_t idx;
    uint32_t n = 1;
    uint32_t i;

    if (own == NULL || own->hdr == NULL || ring_id >= VCA_KVEC_NUM_RINGS ||
        head == NULL || iov == NULL || count == NULL) {
        return -1;
    }

    VCA_FENCE();
    avail = own->hdr->idx[ring_id];
    ring = vca_kvec_slot(own->hdr, ring_id, own->num, 0);

    /* Skip entries the poster flagged as cancelled. */
    while (!kv_eq(own->read_cnt[ring_id], avail, own->num) &&
           (ring[kv_idx(own->read_cnt[ring_id], own->num)].flags &
            VCA_KVEC_FLAG_CANCELLED)) {
        idx = kv_idx(own->read_cnt[ring_id], own->num);
        ring[idx].flags = 0;
        ring[idx].head = 0;
        own->read_cnt[ring_id] = kv_add(own->read_cnt[ring_id], 1, own->num);
    }

    if (kv_eq(own->read_cnt[ring_id], avail, own->num)) {
        return 0;
    }

    cur = own->read_cnt[ring_id];
    idx = kv_idx(cur, own->num);
    head_value = ring[idx].head;

    /* Merge following slots with the same head (the second kvec). */
    while (n < 2 &&
           !kv_eq(kv_add(own->read_cnt[ring_id], n, own->num), avail, own->num)) {
        uint32_t next = kv_idx(kv_add(own->read_cnt[ring_id], n, own->num),
                               own->num);
        if (ring[next].head != head_value) {
            break;
        }
        n++;
    }

    for (i = 0; i < n; i++) {
        uint32_t slot = kv_idx(kv_add(cur, i, own->num), own->num);
        iov[i].iov_base = ring[slot].iov.iov_base;
        iov[i].iov_len = ring[slot].iov.iov_len;
    }

    ring[idx].flags = VCA_KVEC_FLAG_IN_USE;
    own->read_cnt[ring_id] = kv_add(own->read_cnt[ring_id], n, own->num);

    *head = head_value;
    *count = n;
    return 1;
}

void
vca_kvec_put_used(vca_kvec_buf *poster, uint16_t head, uint32_t len)
{
    vca_peer_used_kiov *used;
    uint16_t idx;

    if (poster == NULL || poster->hdr == NULL) {
        return;
    }
    used = vca_kvec_used_ring(poster->hdr, poster->num);
    idx = (uint16_t)kv_idx(poster->used_write_cnt, poster->num);
    used[idx].len = len;
    used[idx].head = head;
    poster->used_write_cnt = kv_add(poster->used_write_cnt, 1, poster->num);
    VCA_FENCE();
    poster->hdr->used_idx = poster->used_write_cnt;
}

int
vca_kvec_get_used(vca_kvec_buf *own, uint16_t *head, uint32_t *len)
{
    vca_peer_used_kiov *used;
    uint16_t idx;

    if (own == NULL || own->hdr == NULL || head == NULL || len == NULL) {
        return -1;
    }
    VCA_FENCE();
    if (kv_eq(own->used_read_cnt, own->hdr->used_idx, own->num)) {
        return 0;
    }

    used = vca_kvec_used_ring(own->hdr, own->num);
    idx = (uint16_t)kv_idx(own->used_read_cnt, own->num);
    *head = used[idx].head;
    *len = used[idx].len;
    own->used_read_cnt = kv_add(own->used_read_cnt, 1, own->num);
    return 1;
}
