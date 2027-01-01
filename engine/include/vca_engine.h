/*
 * vca_engine.h - host-side VCA engine, DP layer.
 *
 * This is the part of the host driver that does not touch the PLX registers:
 * it interprets the 4 KiB device page that the card publishes and maintains
 * the host half of each device slot.  The transport (BAR accesses, doorbell
 * writes, INTx) is supplied by the caller through plain pointers and PAs.
 *
 * Slot layout, from vca_dev_common.h and vop_copy_dp_entry():
 *
 *   slot + 0                       card vca_device_desc (+ vq config, features,
 *                                  config space)
 *   slot + aligned_desc(card)      card vca_device_ctrl
 *   slot + aligned_desc(card) + 40 host vca_device_desc
 *   slot + 2*aligned_desc(card)+40 host vca_device_ctrl
 *
 * Both halves are laid out from the *card* descriptor's fields, which is what
 * vca_host_device_desc()/vca_total_desc_size() do in the Linux driver.
 */
#pragma once

#include "vca_proto.h"

#ifdef __cplusplus
extern "C" {
#endif

/* virtio status bits (legacy). */
#define VCA_STATUS_ACKNOWLEDGE      0x01u
#define VCA_STATUS_DRIVER           0x02u
#define VCA_STATUS_DRIVER_OK        0x04u
#define VCA_STATUS_FEATURES_OK      0x08u
#define VCA_STATUS_NEEDS_RESET      0x40u
#define VCA_STATUS_FAILED           0x80u

/* First device slot starts right after the bootparam. */
#define VCA_DP_SLOT0_OFFSET         ((uint32_t)sizeof(vca_bootparam))

typedef struct vca_slot {
    uint32_t offset;            /* byte offset of the slot within the DP */
    vca_device_desc *card;      /* card-published view */
    vca_device_ctrl *card_ctrl; /* shared mailbox: doorbells, host kvec */
    vca_device_desc *host;      /* host-published view */
    vca_device_ctrl *host_ctrl; /* card publishes its kvec here */
} vca_slot;

typedef struct vca_engine {
    uint8_t *dp;
    uint32_t dp_len;
    vca_bootparam *boot;
    vca_slot slot;
} vca_engine;

/* What the host needs to describe when offering a device (vop_copy_dp_entry). */
typedef struct vca_offer {
    uint8_t type;                            /* VCA_VIRTIO_ID_NET, ... */
    uint32_t num_vq;                         /* <= VCA_MAX_VRINGS */
    uint8_t feature_len;                     /* <= VCA_MAX_FEATURE_LEN */
    uint8_t config_len;                      /* <= VCA_MAX_CONFIG_LEN */
    uint32_t vring_num[VCA_MAX_VRINGS];      /* entries requested per queue */
    uint64_t offered;                        /* feature bits offered to card */
    uint8_t mac[6];                          /* first config-space bytes */
} vca_offer;

/* --- device page ------------------------------------------------------- */

static inline vca_bootparam *
vca_dp_boot(void *dp)
{
    return (vca_bootparam *)dp;
}

static inline int
vca_dp_boot_valid(const vca_bootparam *boot)
{
    return boot->magic == VCA_MAGIC;
}

/*
 * Decode one slot.  Only the card descriptor's header is trusted; every
 * derived offset is bounds-checked against dp_len.
 */
int vca_slot_decode(vca_slot *slot, uint8_t *dp, uint32_t dp_len,
                    uint32_t offset);

/*
 * Scan for the first populated slot (type != 0), starting at the bootparam
 * boundary and stepping by the size of each slot header, exactly like
 * _vop_scan_devices().  Returns 0 and *slot_off on success, -1 if no slot
 * fits, -2 on a malformed slot.
 */
int vca_dp_find_slot(const uint8_t *dp, uint32_t dp_len, uint32_t *slot_off);

/*
 * Find the first slot that can hold a descriptor of the given total size
 * (vca_total_desc_size of the new header), exactly like the slot search in
 * vop_copy_dp_entry(): type 0 marks the unallocated tail, type -1 a freed slot.
 */
int vca_dp_find_free_slot(const uint8_t *dp, uint32_t dp_len, uint32_t total,
                          uint32_t *slot_off);

/* Initialise the host-owned bootparam fields (magic and protocol version). */
void vca_boot_init(vca_bootparam *boot, uint32_t version_host);

int vca_engine_attach(vca_engine *e, void *dp, uint32_t dp_len);

/*
 * Publish a device into a free slot and attach the engine to it.  This is the
 * host half of vop_copy_dp_entry(): descriptor metadata, offered features and
 * config space are written into both desc halves, control blocks are reset to
 * their init values, and the type byte is stored last so the card's scan sees
 * a complete slot.
 */
int vca_engine_offer(vca_engine *e, void *dp, uint32_t dp_len,
                     const vca_offer *offer, uint32_t *slot_off);

/* --- card-published fields --------------------------------------------- */

uint8_t vca_slot_card_status(const vca_slot *s);
uint64_t vca_slot_card_features(const vca_slot *s);   /* first half */
uint64_t vca_slot_card_accepted(const vca_slot *s);   /* second half */
uint64_t vca_slot_card_vring_pa(const vca_slot *s, uint32_t index);
uint32_t vca_slot_card_vring_num(const vca_slot *s, uint32_t index);
uint64_t vca_slot_card_kvec_pa(const vca_slot *s, uint32_t *elems);

/* Card control block, both directions. */
int8_t vca_slot_card_h2c_db(const vca_slot *s, uint32_t which); /* 0 conf, 1 avail, 2 used */
int8_t vca_slot_card_c2h_db(const vca_slot *s, uint32_t which);

/* --- host-published fields --------------------------------------------- */

void vca_slot_host_set_features(vca_slot *s, uint64_t offered, uint64_t accepted);
/* Rewrite only the host descriptor's accepted half; leaves the card's offered
 * half (what vop_get_features reads) untouched. */
void vca_slot_host_set_accepted(vca_slot *s, uint64_t accepted);
void vca_slot_host_set_status(vca_slot *s, uint8_t status);
void vca_slot_host_set_mac(vca_slot *s, const uint8_t mac[6]);
void vca_slot_host_set_vring(vca_slot *s, uint32_t index, uint64_t pa,
                             uint32_t num);
void vca_slot_host_set_kvec(vca_slot *s, uint64_t pa, uint32_t elems);
void vca_slot_host_set_doorbells(vca_slot *s, int8_t conf, int8_t avail,
                                 int8_t used);

/* Host ack of the card's used-address update (vop_virtio_init_post). */
void vca_slot_host_ack_used_address(vca_slot *s);

/*
 * Host ack of a card-side virtio reset (vop_main.c:198-222).  Every probe --
 * including the one for a freshly offered device -- opens with
 * vca_register_virtio_device() calling dev->config->reset(), which sets
 * vdev_reset and then spins for up to 10 s waiting for host_ack.  Without the
 * ack the node drops back to status 0 and re-acknowledges the device, leaving
 * find_vqs unreached and used_address_updated permanently zero.
 *
 * vop_virtio_peer_device_reset() on the card first tears the vrings down and
 * only then writes host_ack, so the ack must be written after vdev_reset has
 * been observed -- never pre-cleared.
 */
void vca_slot_host_ack_reset(vca_slot *s);

/* --- bootparam --------------------------------------------------------- */

int8_t vca_boot_h2c_config_db(const vca_bootparam *boot);
void vca_boot_get_mac(const vca_bootparam *boot, uint8_t mac[6]);

#ifdef __cplusplus
}
#endif
