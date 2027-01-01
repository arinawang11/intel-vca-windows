/*
 * vca_vring.c - local split ring.  See vca_vring.h.
 */
#include <string.h>

#ifdef _MSC_VER
#include <intrin.h>
#define VCA_FENCE() _mm_mfence()
#else
#define VCA_FENCE() __sync_synchronize()
#endif

#include "vca_vring.h"

int
vca_ring_init(vca_ring *r, void *mem, uint32_t len, uint32_t num)
{
    uint32_t need;

    if (r == NULL || mem == NULL || num == 0) {
        return -1;
    }
    if ((num & (num - 1)) != 0) {
        return -1;
    }
    if (((uintptr_t)mem & (VCA_VIRTIO_RING_ALIGN - 1)) != 0) {
        return -1;
    }

    need = vca_vring_size(num, VCA_VIRTIO_RING_ALIGN);
    if (len < need) {
        return -1;
    }

    memset(r, 0, sizeof(*r));
    memset(mem, 0, len);
    r->mem = mem;
    r->len = len;
    vca_vring_init(&r->vr, num, mem, VCA_VIRTIO_RING_ALIGN);
    r->desc_cursor = 0;
    r->last_avail = 0;
    r->last_used = 0;
    r->desc_inflight = 0;
    return 0;
}

uint16_t
vca_ring_add(vca_ring *r, uint64_t addr0, uint32_t len0,
             uint64_t addr1, uint32_t len1)
{
    uint32_t num = r->vr.num;
    uint16_t head = r->desc_cursor;
    uint16_t desc = head;
    uint16_t avail_slot;
    vca_vring_desc *d;

    if (len0 == 0) {
        return 0xFFFF;
    }
    if (r->desc_inflight + (len1 != 0 ? 2u : 1u) > num) {
        return 0xFFFF;
    }

    d = &r->vr.desc[desc % num];
    d->addr = addr0;
    d->len = len0;
    d->next = 0;

    if (len1 != 0) {
        uint16_t next = (uint16_t)((desc + 1) % num);

        d->flags = VCA_VRING_DESC_F_NEXT;
        d->next = next;
        r->vr.desc[next].addr = addr1;
        r->vr.desc[next].len = len1;
        r->vr.desc[next].flags = 0;
        r->vr.desc[next].next = 0;
        r->desc_cursor = (uint16_t)((next + 1) % num);
    } else {
        d->flags = 0;
        r->desc_cursor = (uint16_t)((desc + 1) % num);
    }
    r->desc_inflight += (len1 != 0 ? 2u : 1u);

    avail_slot = (uint16_t)(r->vr.avail->idx % num);
    r->vr.avail->ring[avail_slot] = head;
    VCA_FENCE();
    r->vr.avail->idx = (uint16_t)(r->vr.avail->idx + 1);
    return head;
}

static int
ring_read_entry(vca_ring *r, uint16_t head, vca_kvec iov[VCA_RING_MAX_DESC],
                uint32_t *count)
{
    uint32_t num = r->vr.num;
    uint16_t desc = head % num;
    uint32_t n = 0;

    for (;;) {
        vca_vring_desc *d = &r->vr.desc[desc];

        iov[n].iov_base = (void *)(uintptr_t)d->addr;
        iov[n].iov_len = d->len;
        n++;
        if ((d->flags & VCA_VRING_DESC_F_NEXT) == 0 || n == VCA_RING_MAX_DESC) {
            break;
        }
        desc = d->next % num;
    }

    *count = n;
    return 0;
}

int
vca_ring_peek(vca_ring *r, uint16_t *head, vca_kvec iov[VCA_RING_MAX_DESC],
              uint32_t *count)
{
    uint32_t num;

    if (r == NULL || head == NULL || iov == NULL || count == NULL) {
        return -1;
    }
    num = r->vr.num;
    VCA_FENCE();
    if (r->last_avail == r->vr.avail->idx) {
        return 0;
    }
    *head = r->vr.avail->ring[r->last_avail % num];
    return ring_read_entry(r, *head, iov, count) == 0 ? 1 : -1;
}

int
vca_ring_pop(vca_ring *r, uint16_t *head, vca_kvec iov[VCA_RING_MAX_DESC],
             uint32_t *count)
{
    int rc = vca_ring_peek(r, head, iov, count);

    if (rc == 1) {
        r->last_avail = (uint16_t)(r->last_avail + 1);
    }
    return rc;
}

/*
 * Release the descriptors an entry owns without reporting a completion.
 *
 * RX rings need this: dev->rx is only a local record of which buffer each head
 * refers to (vca_net_dev.c:422-427), and the completion the node actually reads
 * travels on the kvec used ring, not on this one.  Writing dev->rx's used ring
 * here would be wrong twice over - nobody reads it, and it is a different
 * mechanism.  But the descriptor accounting still has to be released, or
 * desc_inflight grows until vca_ring_add() refuses every post for good.
 */
void
vca_ring_release(vca_ring *r, uint16_t head)
{
    uint32_t num;
    uint32_t released;

    if (r == NULL) {
        return;
    }
    num = r->vr.num;

    released = (r->vr.desc[head % num].flags & VCA_VRING_DESC_F_NEXT) ? 2u : 1u;
    if (released > r->desc_inflight) {
        released = r->desc_inflight;
    }
    r->desc_inflight -= released;
}

void
vca_ring_complete(vca_ring *r, uint16_t head, uint32_t len)
{
    uint32_t num;
    uint16_t slot;

    if (r == NULL) {
        return;
    }
    num = r->vr.num;

    vca_ring_release(r, head);

    slot = (uint16_t)(r->last_used % num);
    r->vr.used->ring[slot].id = head;
    r->vr.used->ring[slot].len = len;
    VCA_FENCE();
    r->last_used = (uint16_t)(r->last_used + 1);
    r->vr.used->idx = r->last_used;
}
