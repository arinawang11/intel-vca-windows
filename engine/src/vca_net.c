/*
 * vca_net.c - virtio-net payload placement.  See vca_net.h.
 */
#include "vca_net.h"

#define VCA_ETH_HLEN 14u
#define VCA_ALIGN_UP(x, a) (((x) + ((a) - 1)) & ~((uint64_t)(a) - 1))

int
vca_net_tx_plan(uint64_t dst, uint32_t dst_len, uint64_t src, uint32_t size,
                int aligned, vca_net_tx *plan)
{
    const uint64_t align = VCA_DMA_ALIGN;
    uint64_t off_src;
    uint64_t off_dst;
    uint64_t off;

    if (plan == NULL || size == 0 ||
        dst_len < (uint64_t)size + VCA_SEND_ALIGN_OVERHEAD) {
        return -1;
    }

    plan->used_len = (uint32_t)sizeof(vca_virtio_net_hdr) + size;

    if (!aligned) {
        /* Bounce buffer path: no offset, DMA length padded to 64 bytes. */
        plan->offset = 0;
        plan->dst_head = dst;
        plan->dma_src = src;
        plan->dma_dst = dst;
        plan->dma_len = (uint32_t)VCA_ALIGN_UP(size, align);
        return 0;
    }

    off_dst = (align - (dst & (align - 1))) & (align - 1);
    off_src = src & (align - 1);
    off = off_dst + off_src;
    plan->dst_head = dst;
    plan->dma_dst = dst + off_dst;
    plan->dma_src = src - off_src;

    /*
     * Offset 0 tells the receiver there is nothing to reserve, so an aligned
     * destination is moved one block ahead.
     */
    if (off_dst == 0) {
        off += align;
        plan->dma_dst += align;
    }
    if (off > VCA_OFFSET_MAX) {
        return -2;
    }

    plan->offset = (uint8_t)off;
    plan->dma_len = (uint32_t)VCA_ALIGN_UP(size + off_src, align);
    return 0;
}

int
vca_net_rx_parse_hdr(const uint8_t *payload, uint32_t used_len,
                     uint32_t hdr_len, uint32_t *offset, uint32_t *frame_len)
{
    uint32_t off;

    if (payload == NULL || offset == NULL || frame_len == NULL) {
        return -1;
    }
    if (used_len < hdr_len + VCA_ETH_HLEN) {
        return -1;
    }

    off = payload[0];
    if (off > VCA_OFFSET_MAX) {
        return -2;
    }

    *offset = off;
    *frame_len = used_len - hdr_len;
    return 0;
}

int
vca_net_rx_parse(const uint8_t *payload, uint32_t used_len,
                 uint32_t *offset, uint32_t *frame_len)
{
    return vca_net_rx_parse_hdr(payload, used_len,
                                (uint32_t)sizeof(vca_virtio_net_hdr),
                                offset, frame_len);
}
