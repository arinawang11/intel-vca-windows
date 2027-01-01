/*
 * vca_proto.h - wire-level definitions shared by the host engine and the
 * VOP simulator.
 *
 * Every structure below is a byte-for-byte copy of the Linux VCA driver
 * definitions, so a buffer produced by the simulator can be fed to the
 * real card and vice versa.
 *
 * Provenance:
 *   M = <repo>\src\modsrc\vca\
 *     common/vca_dev_common.h
 *     vca_virtio/uapi/vca_virtio_ring.h
 *     vop/vop_kvec_buff.h
 *     vca_virtio/uapi/vca_virtio_ids.h
 *
 * License: GPL-2.0-only
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* --------------------------------------------------------------------- */
/* Constants                                                              */
/* --------------------------------------------------------------------- */

#define VCA_DP_SIZE                 4096u
#define VCA_MAGIC                   0xC0011DEAu
#define VCA_PROTOCOL_VERSION        0x6u

#define VCA_VIRTIO_RING_ALIGN       4096u
#define VCA_VRING_ENTRIES           1024u
#define VCA_MAX_VRINGS              4u
#define VCA_MAX_FEATURE_LEN         16u
#define VCA_MAX_CONFIG_LEN          16u
#define VCA_MAX_DESC_BLK_SIZE       256u

#define VCA_VRING_INDEX_RECV        0u
#define VCA_VRING_INDEX_SEND        1u

/* Device types (M/vca_virtio/uapi/vca_virtio_ids.h:49-50). */
#define VCA_VIRTIO_ID_NET           1u
#define VCA_VIRTIO_ID_BLOCK         2u

/* Feature bits. */
#define VCA_VIRTIO_NET_F_MAC        5u
#define VCA_VIRTIO_NET_F_OFFSET_RXBUF 24u
#define VCA_VIRTIO_RING_F_INDIRECT_DESC 28u
#define VCA_VIRTIO_RING_F_EVENT_IDX 29u
#define VCA_VIRTIO_RING_F_DMA_MAP   30u

/* vcablk (not virtio-blk) constants. */
#define VCABLK_SECTOR_SIZE          512u
#define VCABLK_DP_SIZE              8192u
#define VCABLK_REQ_RING_DEPTH       1024u
#define VCABLK_DONE_RING_DEPTH      32u
#define VCABLK_VERSION_FRONTEND     0x04u
#define VCABLK_MAGIC_BCKND          0xB10CBACEu

#define VCABLK_CMD_READ             1u
#define VCABLK_CMD_WRITE            2u
#define VCABLK_CMD_SYNC             3u

/* virtio-net buffer sizing (M/vca_virtio/vca_virtio_net.c:50-52). */
#define VCA_NET_HDR_LEN             10u
#define VCA_NET_MAX_NORMAL          1774u   /* 1514 + 256 */
#define VCA_NET_MAX_JUMBO           9274u   /* 9018 + 256 */
#define VCA_NET_MAX_BIG             65810u  /* 65536 + 256 + 18 */

/* Transfer alignment (M/vop/vop_common.c:56-62). */
#define VCA_DMA_ALIGN               64u
#define VCA_OFFSET_MAX              127u
#define VCA_SEND_ALIGN_OVERHEAD     (VCA_OFFSET_MAX + VCA_DMA_ALIGN) /* 191 */

/* --------------------------------------------------------------------- */
/* virtio legacy ring                                                     */
/* --------------------------------------------------------------------- */

#define VCA_VRING_DESC_F_NEXT       1u
#define VCA_VRING_DESC_F_WRITE      2u

typedef struct vca_vring_desc {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
} vca_vring_desc;

typedef struct vca_vring_avail {
    uint16_t flags;
    uint16_t idx;
    uint16_t ring[1];           /* num entries, followed by used_event */
} vca_vring_avail;

typedef struct vca_vring_used_elem {
    uint32_t id;
    uint32_t len;
} vca_vring_used_elem;

typedef struct vca_vring_used {
    uint16_t flags;
    uint16_t idx;
    vca_vring_used_elem ring[1]; /* num entries, followed by avail_event */
} vca_vring_used;

typedef struct vca_vring {
    uint32_t num;
    vca_vring_desc *desc;
    vca_vring_avail *avail;
    vca_vring_used *used;
} vca_vring;

static inline void
vca_vring_init(vca_vring *vr, uint32_t num, void *p, size_t align)
{
    uint8_t *base = (uint8_t *)p;
    uintptr_t used_addr;

    vr->num = num;
    vr->desc = (vca_vring_desc *)base;
    vr->avail = (vca_vring_avail *)(base + num * sizeof(vca_vring_desc));
    used_addr = (uintptr_t)&vr->avail->ring[num] + sizeof(uint16_t);
    used_addr = (used_addr + align - 1) & ~(uintptr_t)(align - 1);
    vr->used = (vca_vring_used *)used_addr;
}

static inline uint32_t
vca_vring_size(uint32_t num, size_t align)
{
    return (uint32_t)(((sizeof(vca_vring_desc) * num +
                        sizeof(uint16_t) * (3 + num) + align - 1)
                       & ~(align - 1)) +
                      sizeof(uint16_t) * 3 +
                      sizeof(vca_vring_used_elem) * num);
}

/* --------------------------------------------------------------------- */
/* Device page                                                            */
/* --------------------------------------------------------------------- */

typedef struct vca_device_desc {
    int8_t type;
    uint8_t num_vq;
    uint8_t feature_len;
    uint8_t config_len;
    uint8_t status;
    uint8_t _pad[3];            /* kernel: __le64 config[0] forces size 8 */
} vca_device_desc;

typedef struct vca_vqconfig {
    uint64_t address;
    uint16_t num;
    uint8_t _pad[6];            /* size 16, aligned(8) */
} vca_vqconfig;

typedef struct vca_device_ctrl {
    uint64_t vdev;
    uint8_t config_change;
    uint8_t vdev_reset;
    uint8_t guest_ack;
    uint8_t host_ack;
    uint8_t used_address_updated;
    int8_t c2h_vdev_conf_db;
    int8_t c2h_vdev_avail_db;
    int8_t c2h_vdev_used_db;
    int8_t h2c_vdev_conf_db;
    int8_t h2c_vdev_avail_db;
    int8_t h2c_vdev_used_db;
    uint8_t _pad[5];
    uint64_t kvec_buf_address;
    uint32_t kvec_buf_elems;
    uint32_t _pad2;
} vca_device_ctrl;

typedef struct vca_bootparam {
    uint32_t magic;
    uint32_t version_host;
    uint32_t version_card;
    uint32_t _pad0;
    uint64_t test_flags_events;
    uint64_t reserved[3];
    int8_t h2c_config_db;
    uint8_t node_id;
    uint8_t h2c_scif_db;
    uint8_t c2h_scif_db;
    uint32_t _pad1;
    uint64_t scif_host_dma_addr;
    uint64_t scif_card_dma_addr;
    uint64_t net_config_dma_addr;
    uint32_t net_config_size;
    uint32_t _pad2;
    uint64_t sys_config_dma_addr;
    uint32_t sys_config_size;
    uint32_t _pad3;
    uint64_t card_csa_mem_dma_addr;
    uint32_t card_csa_mem_size;
    int8_t h2c_csa_mem_db;
    uint8_t csa_command;
    uint8_t csa_finished;
    uint8_t _pad4;
    uint64_t test_host_dma_addr;
    uint64_t test_card_dma_addr;
    uint8_t os_type;
    uint8_t _pad5[7];
    uint64_t blockio_dp;
    uint32_t blockio_ftb_db;
    uint8_t mac_addr[6];
    uint16_t _pad6;
    uint64_t net_config_windows_dma_addr;
    uint32_t net_config_windows_size;
    uint32_t _pad7;
} vca_bootparam;

typedef struct vca_vring_info {
    uint16_t avail_idx;
    uint32_t magic;
} vca_vring_info;              /* 8 bytes: 2 + pad + 4 */

/* --------------------------------------------------------------------- */
/* Device page accessors (M/common/vca_dev_common.h:229-264)              */
/* --------------------------------------------------------------------- */

static inline uint32_t
vca_desc_size(const vca_device_desc *desc)
{
    return (uint32_t)(sizeof(*desc) +
                      desc->num_vq * sizeof(vca_vqconfig) +
                      desc->feature_len * 2u +
                      desc->config_len);
}

static inline uint32_t
vca_aligned_desc_size(const vca_device_desc *desc)
{
    return (vca_desc_size(desc) + 7u) & ~7u;
}

static inline vca_vqconfig *
vca_vq_config(const vca_device_desc *desc)
{
    return (vca_vqconfig *)((uint8_t *)(desc + 1));
}

static inline uint8_t *
vca_vq_features(const vca_device_desc *desc)
{
    return (uint8_t *)(vca_vq_config(desc) + desc->num_vq);
}

static inline uint8_t *
vca_vq_configspace(const vca_device_desc *desc)
{
    return vca_vq_features(desc) + desc->feature_len * 2u;
}

static inline vca_device_ctrl *
vca_own_ctrl(const vca_device_desc *desc)
{
    return (vca_device_ctrl *)((uint8_t *)desc + vca_aligned_desc_size(desc));
}

static inline vca_device_desc *
vca_peer_desc(const vca_device_desc *desc)
{
    return (vca_device_desc *)((uint8_t *)vca_own_ctrl(desc) +
                               sizeof(vca_device_ctrl));
}

static inline uint32_t
vca_total_desc_size(const vca_device_desc *desc)
{
    return 2u * (vca_aligned_desc_size(desc) + sizeof(vca_device_ctrl));
}

/* Feature bitmap helpers: feature_len bytes, peer copy second. */
static inline int
vca_feature_test(const uint8_t *bits, uint32_t bit)
{
    return (bits[bit / 8u] >> (bit % 8u)) & 1u;
}

static inline void
vca_feature_set(uint8_t *bits, uint32_t bit)
{
    bits[bit / 8u] |= (uint8_t)(1u << (bit % 8u));
}

static inline void
vca_feature_clear(uint8_t *bits, uint32_t bit)
{
    bits[bit / 8u] &= (uint8_t)~(1u << (bit % 8u));
}

/* --------------------------------------------------------------------- */
/* kvec ring: the only cross-side data channel                            */
/* --------------------------------------------------------------------- */

#define VCA_KVEC_NUM_RINGS          3u
#define VCA_KVEC_ELEM_ALIGN         8u

typedef struct vca_kvec {
    void *iov_base;
    size_t iov_len;
} vca_kvec;

typedef struct vca_peer_kvec {
    vca_kvec iov;
    uint16_t head;
    uint8_t flags;
    uint8_t _pad[5];            /* size 24, aligned(8) */
} vca_peer_kvec;

typedef struct vca_peer_used_kiov {
    uint32_t len;
    uint16_t head;
    uint16_t _pad;              /* size 8, aligned(8) */
} vca_peer_used_kiov;

/* Exactly 32 bytes in the kernel layout; buff[] follows at offset 32. */
typedef struct vca_peer_kvec_buf_header {
    uint16_t idx[VCA_KVEC_NUM_RINGS];
    uint16_t used_idx;
    uint32_t send_max_size[VCA_KVEC_NUM_RINGS];
    uint32_t cancelled_request_idx;
    uint16_t cancelled_request_ring_id;
    uint8_t request_cancellation;
    uint8_t cancellation_status;
    uint8_t _pad[4];
} vca_peer_kvec_buf_header;

#define VCA_KVEC_HEADER_SIZE        32u

static inline vca_peer_kvec *
vca_kvec_slot(vca_peer_kvec_buf_header *hdr, uint32_t ring_id, uint32_t num,
              uint32_t index)
{
    uint8_t *base = (uint8_t *)hdr + VCA_KVEC_HEADER_SIZE;
    return (vca_peer_kvec *)(base +
        ((size_t)ring_id * num + index) * sizeof(vca_peer_kvec));
}

static inline vca_peer_used_kiov *
vca_kvec_used_ring(vca_peer_kvec_buf_header *hdr, uint32_t num)
{
    uint8_t *base = (uint8_t *)hdr + VCA_KVEC_HEADER_SIZE +
                    (size_t)VCA_KVEC_NUM_RINGS * num * sizeof(vca_peer_kvec);
    return (vca_peer_used_kiov *)base;
}

static inline size_t
vca_kvec_raw_size(uint32_t num)
{
    return VCA_KVEC_HEADER_SIZE +
           (size_t)VCA_KVEC_NUM_RINGS * num * sizeof(vca_peer_kvec) +
           (size_t)num * sizeof(vca_peer_used_kiov);
}

static inline size_t
vca_kvec_buf_size(uint32_t num)
{
    size_t raw = vca_kvec_raw_size(num);
    return (raw + VCA_VIRTIO_RING_ALIGN - 1) & ~(size_t)(VCA_VIRTIO_RING_ALIGN - 1);
}

/* --------------------------------------------------------------------- */
/* vcablk (M/blockio/vcablk_common/vcablk_common.h:40-144)                */
/* --------------------------------------------------------------------- */

#define VCABLK_MAX_DEVICES          8u
#define VCABLK_MAX_PARTS            258u    /* 256 transfers + 2 syncs */
#define VCABLK_PAGE_HDR_SIZE        304u    /* sizeof(vcablk_dev_page) */
#define VCABLK_RING_HDR_SIZE        24u     /* sizeof(vcablk_ring) */
#define VCABLK_FRONTEND_NAME_SIZE   256u

#define VCABLK_CMD_CREATE           1u
#define VCABLK_CMD_RUN              2u
#define VCABLK_CMD_STOP_NORMAL      3u
#define VCABLK_CMD_STOP_FORCE       4u
#define VCABLK_CMD_DESTROY          5u

/* One contiguous DMA segment of a block request; a request is split into
 * several of these, all sharing the same cookie.  Size 32, aligned(8). */
typedef struct vcablk_request {
    uint64_t phys_buff;
    uint64_t sector;
    uint64_t sectors_num;
    uint16_t cookie;
    uint8_t request_type;       /* VCABLK_CMD_READ / WRITE / SYNC */
    uint8_t _pad[5];
} vcablk_request;

/* Size 8, aligned(8). */
typedef struct vcablk_completion {
    uint16_t cookie;
    int8_t ret;
    uint8_t _pad[5];
} vcablk_completion;

/* The elements follow the 24-byte header; vca_blk_ring_elems() locates them.
 * Counters are free-running within [0, 2*num_elems): VCA_RB_COUNTER_ADD
 * masks with (num_elems << 1) - 1. */
typedef struct vcablk_ring {
    uint16_t num_elems;         /* power of two */
    uint16_t _pad0;
    uint32_t elem_size;
    uint16_t last_add;
    uint16_t last_used;
    uint32_t size_alloc;
    uint64_t dma_addr;
} vcablk_ring;

static inline uint8_t *
vca_blk_ring_elems(vcablk_ring *ring)
{
    return (uint8_t *)ring + VCABLK_RING_HDR_SIZE;
}

/* Size 48, aligned(8).  Filled by the card (frontend) in response to a
 * command; read by the host. */
typedef struct vcablk_device_response {
    uint8_t command_ack;
    uint8_t _pad0[3];
    uint32_t status;
    int32_t done_db;            /* card doorbell for completions */
    uint32_t _pad1;
    uint64_t request_ring;
    uint64_t request_ring_size;
    uint64_t completion_ring;
    uint64_t completion_ring_size;
} vcablk_device_response;

/* Size 72, aligned(8). */
typedef struct vcablk_device_ctrl {
    uint8_t command;            /* host -> card, VCABLK_CMD_* */
    uint8_t _pad0[7];
    uint64_t size_bytes;
    uint8_t read_only;
    uint8_t _pad1[3];
    int32_t request_db;         /* card doorbell for requests */
    vcablk_device_response response;
} vcablk_device_ctrl;

/* Shared 8 KiB device page; the vcablk_device_ctrl array follows the
 * 304-byte header. */
typedef struct vcablk_dev_page {
    uint32_t version_frontend;
    uint32_t dev_page_size;
    uint32_t reinit_dev_page;
    char name[VCABLK_FRONTEND_NAME_SIZE];
    uint32_t valid_magic_bcknd;
    uint32_t flags_events;
    uint32_t reserved[2];
    uint32_t num_devices;
    int32_t destroy_devpage;
    int32_t notify_backend_db;
    int32_t notify_frontend_db;
    uint8_t _pad0[4];
} vcablk_dev_page;

static inline vcablk_device_ctrl *
vca_blk_device(vcablk_dev_page *page, uint32_t index)
{
    return (vcablk_device_ctrl *)((uint8_t *)page + VCABLK_PAGE_HDR_SIZE) +
           index;
}

/* --------------------------------------------------------------------- */
/* virtio-net                                                             */
/* --------------------------------------------------------------------- */

typedef struct vca_virtio_net_hdr {
    uint8_t flags;
    uint8_t gso_type;
    uint16_t hdr_len;
    uint16_t gso_size;
    uint16_t csum_start;
    uint16_t csum_offset;
} vca_virtio_net_hdr;          /* 10 bytes, legacy, no num_buffers */

/* --------------------------------------------------------------------- */
/* Compile-time layout checks                                             */
/* --------------------------------------------------------------------- */

_Static_assert(sizeof(vca_vring_desc) == 16, "vring_desc must be 16 bytes");
_Static_assert(sizeof(vca_device_desc) == 8, "vca_device_desc must be 8 bytes");
_Static_assert(sizeof(vca_vqconfig) == 16, "vca_vqconfig must be 16 bytes");
_Static_assert(sizeof(vca_device_ctrl) == 40, "vca_device_ctrl must be 40 bytes");
_Static_assert(sizeof(vca_bootparam) == 184, "vca_bootparam must be 184 bytes");
_Static_assert(sizeof(vca_peer_kvec) == 24, "vop_peer_kvec must be 24 bytes");
_Static_assert(sizeof(vca_peer_used_kiov) == 8, "used_kiov must be 8 bytes");
_Static_assert(sizeof(vca_peer_kvec_buf_header) == 32, "kvec header must be 32 bytes");
_Static_assert(sizeof(vca_virtio_net_hdr) == 10, "virtio_net_hdr must be 10 bytes");
_Static_assert(sizeof(vca_vring_info) == 8, "vring_info must be 8 bytes");
_Static_assert(sizeof(vcablk_request) == 32, "vcablk_request must be 32 bytes");
_Static_assert(sizeof(vcablk_completion) == 8, "vcablk_completion must be 8 bytes");
_Static_assert(sizeof(vcablk_ring) == 24, "vcablk_ring header must be 24 bytes");
_Static_assert(sizeof(vcablk_device_response) == 48, "device_response must be 48 bytes");
_Static_assert(sizeof(vcablk_device_ctrl) == 72, "device_ctrl must be 72 bytes");
_Static_assert(offsetof(vcablk_device_ctrl, size_bytes) == 8, "ctrl size_bytes");
_Static_assert(offsetof(vcablk_device_ctrl, request_db) == 20, "ctrl request_db");
_Static_assert(offsetof(vcablk_device_ctrl, response) == 24, "ctrl response");
_Static_assert(sizeof(vcablk_dev_page) == 304, "dev_page header must be 304 bytes");

_Static_assert(offsetof(vca_bootparam, h2c_config_db) == 48, "bootparam h2c_config_db");
_Static_assert(offsetof(vca_bootparam, blockio_dp) == 144, "bootparam blockio_dp");
_Static_assert(offsetof(vca_bootparam, blockio_ftb_db) == 152, "bootparam blockio_ftb_db");
_Static_assert(offsetof(vca_bootparam, mac_addr) == 156, "bootparam mac_addr");

#ifdef __cplusplus
}
#endif
