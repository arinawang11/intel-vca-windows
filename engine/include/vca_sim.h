/*
 * vca_sim.h - card-side model of the VOP device page protocol.
 *
 * The simulator stands in for the Linux vop.ko hotplug path while the real
 * card is unavailable.  It writes exactly the fields the card writes:
 *
 *   bootparam->h2c_config_db      vop probe, vop_main.c:959-969
 *   card_ctrl->h2c_vdev_*_db      _vop_add_device, vop_main.c:701-726
 *   card_ctrl->vdev               _vop_add_device, vop_main.c:751
 *   host_ctrl->kvec_buf_*         _vop_add_device, vop_main.c:733-734
 *   card desc vqconfig address    virtnet_probe/find_vqs, vop_main.c:409-493
 *   card desc accepted features   vop_finalize_features, vop_main.c:114-148
 *   card desc status              vop_set_status, vop_main.c:183-196
 *   card_ctrl->used_address_updated   find_vqs, vop_main.c:522-535
 *
 * Buffers and physical addresses are supplied by the caller, exactly like the
 * kernel allocates them on the card; the simulator never allocates.
 */
#pragma once

#include "vca_engine.h"
#include "vca_kvec.h"
#include "vca_vring.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Card-owned resources, filled by the test or the future card model. */
typedef struct vca_sim_io {
    int8_t h2c_config_db;                       /* global config doorbell */
    int8_t h2c_db[3];                           /* conf, avail, used */
    uint64_t accepted;                          /* card accepted features */
    uint8_t status;                             /* status after probe */

    void *kvec_mem;                             /* card kvec ring buffer */
    uint32_t kvec_num;                          /* == RECV vqconfig depth */
    uint64_t kvec_pa;
    const uint32_t *send_max;                   /* 3 ring sizes */

    void *ring_mem[VCA_MAX_VRINGS];
    uint32_t ring_len[VCA_MAX_VRINGS];
    uint64_t ring_pa[VCA_MAX_VRINGS];
    uint32_t ring_num;                          /* entries per queue */
} vca_sim_io;

typedef struct vca_sim {
    uint8_t *dp;
    uint32_t dp_len;
    vca_bootparam *boot;
    vca_slot slot;
    int attached;

    uint32_t num_vq;
    int8_t h2c_db[3];
    int8_t c2h_db[3];
    vca_kvec_buf kvec;                          /* card's own kvec buffer */
    vca_kvec_buf host_kvec;                     /* card's view of the host's */
    int host_kvec_ready;
    vca_ring ring[VCA_MAX_VRINGS];
} vca_sim;

/* Card vop probe: publish the global config doorbell. */
void vca_sim_boot(vca_sim *s, void *dp, uint32_t dp_len, int8_t h2c_config_db);

/*
 * Hotplug scan (_vop_scan_devices + _vop_add_device + find_vqs).
 * Returns 0 when a device was attached, -1 when the page has no device,
 * -2 on a malformed slot, -3 when the slot cannot be served.
 */
int vca_sim_scan(vca_sim *s, const vca_sim_io *io);

/* Host state observed by the card. */
uint64_t vca_sim_peer_accepted(const vca_sim *s);   /* host desc second half */
uint8_t vca_sim_peer_status(const vca_sim *s);      /* host desc status */
int8_t vca_sim_c2h_db(const vca_sim *s, uint32_t which);
uint64_t vca_sim_peer_kvec_pa(const vca_sim *s, uint32_t *elems);

/*
 * Map the host kvec buffer the host published in its control block.  The
 * real card maps the PA with ioremap(); the simulator is handed the memory
 * directly, which lets one process play both sides.  mem must already be
 * formatted by the host (send_max_size is read from the header).
 */
int vca_sim_map_host_kvec(vca_sim *s, void *mem, uint32_t num);

/* True until the host acknowledges the card's vring addresses. */
int vca_sim_used_address_pending(const vca_sim *s);

#ifdef __cplusplus
}
#endif
