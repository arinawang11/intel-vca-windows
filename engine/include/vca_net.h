/*
 * vca_net.h - virtio-net payload placement on the VCA data path.
 *
 * The 10-byte virtio_net_hdr is never transmitted: the sender skips kvec[0]
 * and only moves the frame, which sits in kvec[1].  Instead of a header the
 * sender writes the frame at an offset inside the receiver's payload buffer
 * and stores that offset in byte 0 (VOP feature OFFSET_RXBUF).  The receiver
 * reads byte 0 and reserves that many bytes before the frame.
 *
 * The offset also lets the PLX DMA engine work from and to 64-byte aligned
 * addresses: the sender rounds both ends down/up and folds the difference
 * into the offset, which the protocol caps at 127.  Consequently the
 * receiver's payload buffer must be at least frame_len + 191 bytes.
 *
 * Source: vop_common.c transfer_dma_send() (787-830), transfer_write()
 * (866-940), vca_virtio_net.c receive_processed()/receive_small() (425-337).
 */
#pragma once

#include "vca_proto.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct vca_net_tx {
    uint8_t offset;         /* byte 0 of the receiver's payload buffer */
    uint64_t dst_head;      /* payload buffer start: where offset is written */
    uint64_t dma_src;       /* 64 B aligned source address */
    uint64_t dma_dst;       /* 64 B aligned destination address */
    uint32_t dma_len;       /* bytes to transfer, including alignment slack */
    uint32_t used_len;      /* header + frame, the value for the used ring */
} vca_net_tx;

/*
 * Plan one frame transfer into a peer receive buffer.
 *
 * dst/dst_len describe the peer's payload kvec (kvec[1]); src is our frame
 * address and size its length.  aligned selects the OFFSET_RXBUF path; when
 * it is 0 the caller uses its bounce buffer and no offset is written.
 * Returns 0, -1 on bad arguments or a too-small destination, and -2 when
 * the alignment would exceed the protocol's 127-byte offset limit.
 */
int vca_net_tx_plan(uint64_t dst, uint32_t dst_len, uint64_t src,
                    uint32_t size, int aligned, vca_net_tx *plan);

/*
 * Parse a completed receive entry.  payload points at byte 0 of the posted
 * buffer (where the sender stored the offset).  used_len is the completion
 * length, which still counts the header slot.  Returns 0 on success,
 * -1 for a short packet, -2 for an offset beyond the protocol limit.
 * offset may legitimately be 0 (the Linux receiver logs it and continues).
 *
 * This form assumes the reference's 10-byte virtio_net_hdr slot.  The peer
 * adds the length of the slot *we* posted to the completion, so a host that
 * posts a longer header slot must call the _hdr() form with that length or
 * frame_len comes out too large by the difference.
 */
int vca_net_rx_parse(const uint8_t *payload, uint32_t used_len,
                     uint32_t *offset, uint32_t *frame_len);

int vca_net_rx_parse_hdr(const uint8_t *payload, uint32_t used_len,
                         uint32_t hdr_len, uint32_t *offset,
                         uint32_t *frame_len);

#ifdef __cplusplus
}
#endif
