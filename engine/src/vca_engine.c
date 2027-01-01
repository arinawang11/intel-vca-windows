/*
 * vca_engine.c - host-side VCA engine, DP layer.  See vca_engine.h.
 */
#include <string.h>

#ifdef _MSC_VER
#include <intrin.h>
#define VCA_FENCE() _mm_mfence()
#else
#define VCA_FENCE() __sync_synchronize()
#endif

#include "vca_engine.h"

/* Field set that vop_init_device_ctrl() leaves in a fresh control block. */
static void
init_ctrl(vca_device_ctrl *dc)
{
    memset(dc, 0, sizeof(*dc));
    dc->c2h_vdev_conf_db = -1;
    dc->c2h_vdev_avail_db = -1;
    dc->c2h_vdev_used_db = -1;
    dc->h2c_vdev_conf_db = -1;
    dc->h2c_vdev_avail_db = -1;
    dc->h2c_vdev_used_db = -1;
}

/* Copy up to 8 bytes of a feature bitmap into a u64. */
static uint64_t
read_features(const uint8_t *bits, uint8_t len)
{
    uint64_t value = 0;
    uint32_t limit = (len > sizeof(value)) ? (uint32_t)sizeof(value) : len;
    uint32_t i;

    for (i = 0; i < limit; i++) {
        value |= (uint64_t)bits[i] << (8u * i);
    }
    return value;
}

static void
write_features(uint8_t *bits, uint8_t len, uint64_t value)
{
    uint32_t limit = (len > sizeof(value)) ? (uint32_t)sizeof(value) : len;
    uint32_t i;

    memset(bits, 0, len);
    for (i = 0; i < limit; i++) {
        bits[i] = (uint8_t)(value >> (8u * i));
    }
}

int
vca_slot_decode(vca_slot *slot, uint8_t *dp, uint32_t dp_len, uint32_t offset)
{
    vca_device_desc *card;
    uint32_t aligned;
    uint32_t total;

    if (slot == NULL || dp == NULL) {
        return -1;
    }
    if (offset < VCA_DP_SLOT0_OFFSET || offset + sizeof(vca_device_desc) > dp_len) {
        return -1;
    }

    card = (vca_device_desc *)(dp + offset);
    if (card->num_vq > VCA_MAX_VRINGS ||
        card->feature_len > VCA_MAX_FEATURE_LEN ||
        card->config_len > VCA_MAX_CONFIG_LEN) {
        return -2;
    }

    aligned = vca_aligned_desc_size(card);
    total = vca_total_desc_size(card);
    if (offset + total > dp_len) {
        return -2;
    }

    slot->offset = offset;
    slot->card = card;
    slot->card_ctrl = (vca_device_ctrl *)(dp + offset + aligned);
    slot->host = (vca_device_desc *)(dp + offset + aligned +
                                     sizeof(vca_device_ctrl));
    slot->host_ctrl = (vca_device_ctrl *)(dp + offset + aligned +
                                          sizeof(vca_device_ctrl) + aligned);
    return 0;
}

int
vca_dp_find_slot(const uint8_t *dp, uint32_t dp_len, uint32_t *slot_off)
{
    uint32_t offset = VCA_DP_SLOT0_OFFSET;

    while (offset + sizeof(vca_device_desc) <= dp_len) {
        const vca_device_desc *card = (const vca_device_desc *)(dp + offset);
        uint32_t total;

        /* A fully zeroed header is the unallocated tail of the page. */
        if (card->type == 0 && card->num_vq == 0 && card->feature_len == 0 &&
            card->config_len == 0 && card->status == 0) {
            return -1;
        }
        if (card->num_vq > VCA_MAX_VRINGS ||
            card->feature_len > VCA_MAX_FEATURE_LEN ||
            card->config_len > VCA_MAX_CONFIG_LEN) {
            return -2;
        }
        total = vca_total_desc_size(card);
        if (total == 0 || offset + total > dp_len) {
            return -2;
        }
        if (card->type != 0) {
            *slot_off = offset;
            return 0;
        }
        offset += total;
    }
    return -1;
}

int
vca_dp_find_free_slot(const uint8_t *dp, uint32_t dp_len, uint32_t total,
                      uint32_t *slot_off)
{
    uint32_t offset = VCA_DP_SLOT0_OFFSET;

    if (dp == NULL || slot_off == NULL || total == 0) {
        return -1;
    }

    while (offset + total <= dp_len) {
        const vca_device_desc *card = (const vca_device_desc *)(dp + offset);
        uint32_t step;

        if (card->type == 0 || card->type == -1) {
            if (card->type == -1) {
                /* A freed slot keeps its geometry; the new device must fit. */
                if (card->num_vq > VCA_MAX_VRINGS ||
                    card->feature_len > VCA_MAX_FEATURE_LEN ||
                    card->config_len > VCA_MAX_CONFIG_LEN ||
                    total > vca_total_desc_size(card)) {
                    return -2;
                }
            }
            *slot_off = offset;
            return 0;
        }

        if (card->num_vq > VCA_MAX_VRINGS ||
            card->feature_len > VCA_MAX_FEATURE_LEN ||
            card->config_len > VCA_MAX_CONFIG_LEN) {
            return -2;
        }
        step = vca_total_desc_size(card);
        if (step == 0 || offset + step > dp_len) {
            return -1;
        }
        offset += step;
    }
    return -1;
}

void
vca_boot_init(vca_bootparam *boot, uint32_t version_host)
{
    memset(boot, 0, sizeof(*boot));
    boot->magic = VCA_MAGIC;
    boot->version_host = version_host;
    boot->h2c_config_db = -1;
}

int
vca_engine_attach(vca_engine *e, void *dp, uint32_t dp_len)
{
    uint32_t offset;
    int rc;

    if (e == NULL || dp == NULL || dp_len < VCA_DP_SIZE) {
        return -1;
    }

    memset(e, 0, sizeof(*e));
    e->dp = (uint8_t *)dp;
    e->dp_len = dp_len;
    e->boot = vca_dp_boot(dp);
    if (!vca_dp_boot_valid(e->boot)) {
        return -2;
    }

    rc = vca_dp_find_slot(e->dp, e->dp_len, &offset);
    if (rc != 0) {
        return rc;
    }
    return vca_slot_decode(&e->slot, e->dp, e->dp_len, offset);
}

int
vca_engine_offer(vca_engine *e, void *dp, uint32_t dp_len,
                 const vca_offer *offer, uint32_t *slot_off)
{
    vca_device_desc hdr;
    vca_device_desc *card;
    vca_slot s;
    uint32_t total;
    uint32_t offset;
    uint32_t mac_len;
    uint32_t i;

    if (e == NULL || dp == NULL || offer == NULL) {
        return -1;
    }
    if (offer->type == 0 || offer->num_vq == 0 ||
        offer->num_vq > VCA_MAX_VRINGS ||
        offer->feature_len > VCA_MAX_FEATURE_LEN ||
        offer->config_len > VCA_MAX_CONFIG_LEN) {
        return -1;
    }
    if (dp_len < VCA_DP_SIZE || !vca_dp_boot_valid(vca_dp_boot(dp))) {
        return -2;
    }

    memset(&hdr, 0, sizeof(hdr));
    hdr.type = (int8_t)offer->type;
    hdr.num_vq = (uint8_t)offer->num_vq;
    hdr.feature_len = offer->feature_len;
    hdr.config_len = offer->config_len;
    total = vca_total_desc_size(&hdr);

    if (vca_dp_find_free_slot(dp, dp_len, total, &offset) != 0) {
        return -3;
    }
    memset((uint8_t *)dp + offset, 0, total);

    /* Fill the geometry before decoding: the slot layout follows it. */
    card = (vca_device_desc *)((uint8_t *)dp + offset);
    card->type = 0;             /* published last */
    card->num_vq = hdr.num_vq;
    card->feature_len = hdr.feature_len;
    card->config_len = hdr.config_len;
    card->status = 0;
    if (vca_slot_decode(&s, (uint8_t *)dp, dp_len, offset) != 0) {
        return -2;
    }

    for (i = 0; i < offer->num_vq; i++) {
        vca_vq_config(s.card)[i].num = (uint16_t)offer->vring_num[i];
        vca_vq_config(s.host)[i].num = (uint16_t)offer->vring_num[i];
    }

    write_features(vca_vq_features(s.card), offer->feature_len, offer->offered);
    mac_len = (offer->config_len < 6) ? offer->config_len : 6;
    memcpy(vca_vq_configspace(s.card), offer->mac, mac_len);

    /*
     * vop_copy_dp_entry() copies the whole descriptor into the host half
     * before allocating the host vrings, so the mirrored header must carry
     * the same geometry.  The host's accepted-feature half is still zero.
     */
    memcpy(s.host, s.card, vca_desc_size(s.card));
    s.host->status = 0;

    init_ctrl(s.card_ctrl);
    init_ctrl(s.host_ctrl);

    /* The card's scan pairs the type store with a read barrier. */
    VCA_FENCE();
    s.host->type = (int8_t)offer->type;
    VCA_FENCE();
    s.card->type = (int8_t)offer->type;
    VCA_FENCE();

    memset(e, 0, sizeof(*e));
    e->dp = (uint8_t *)dp;
    e->dp_len = dp_len;
    e->boot = vca_dp_boot(dp);
    e->slot = s;

    if (slot_off != NULL) {
        *slot_off = offset;
    }
    return 0;
}

/* --- card-published ---------------------------------------------------- */

uint8_t
vca_slot_card_status(const vca_slot *s)
{
    return s->card->status;
}

uint64_t
vca_slot_card_features(const vca_slot *s)
{
    return read_features(vca_vq_features(s->card), s->card->feature_len);
}

uint64_t
vca_slot_card_accepted(const vca_slot *s)
{
    return read_features(vca_vq_features(s->card) + s->card->feature_len,
                         s->card->feature_len);
}

uint64_t
vca_slot_card_vring_pa(const vca_slot *s, uint32_t index)
{
    if (index >= s->card->num_vq) {
        return 0;
    }
    return vca_vq_config(s->card)[index].address;
}

uint32_t
vca_slot_card_vring_num(const vca_slot *s, uint32_t index)
{
    if (index >= s->card->num_vq) {
        return 0;
    }
    return vca_vq_config(s->card)[index].num;
}

uint64_t
vca_slot_card_kvec_pa(const vca_slot *s, uint32_t *elems)
{
    if (elems != NULL) {
        *elems = s->host_ctrl->kvec_buf_elems;
    }
    return s->host_ctrl->kvec_buf_address;
}

int8_t
vca_slot_card_h2c_db(const vca_slot *s, uint32_t which)
{
    switch (which) {
    case 0: return s->card_ctrl->h2c_vdev_conf_db;
    case 1: return s->card_ctrl->h2c_vdev_avail_db;
    case 2: return s->card_ctrl->h2c_vdev_used_db;
    default: return -1;
    }
}

int8_t
vca_slot_card_c2h_db(const vca_slot *s, uint32_t which)
{
    switch (which) {
    case 0: return s->card_ctrl->c2h_vdev_conf_db;
    case 1: return s->card_ctrl->c2h_vdev_avail_db;
    case 2: return s->card_ctrl->c2h_vdev_used_db;
    default: return -1;
    }
}

/* --- host-published ---------------------------------------------------- */

void
vca_slot_host_set_features(vca_slot *s, uint64_t offered, uint64_t accepted)
{
    uint8_t len = s->card->feature_len;

    /*
     * The card's virtio core reads the offered bits from its own descriptor;
     * the host's core reads the mirrored copy.  Only the host descriptor's
     * second half is ours: the card writes its accepted bits in its half.
     */
    write_features(vca_vq_features(s->card), len, offered);
    write_features(vca_vq_features(s->host), len, offered);
    write_features(vca_vq_features(s->host) + len, len, accepted);
}

void
vca_slot_host_set_accepted(vca_slot *s, uint64_t accepted)
{
    uint8_t len = s->card->feature_len;

    /*
     * Only the host descriptor's second half.  vca_slot_host_set_features()
     * also rewrites the *card* descriptor's first half, which is the offered
     * bitmap the node reads in vop_get_features() -- doing that while the
     * node is still probing erases what it was offered.
     */
    write_features(vca_vq_features(s->host) + len, len, accepted);
}

void
vca_slot_host_set_status(vca_slot *s, uint8_t status)
{
    s->host->status = status;
}

void
vca_slot_host_set_mac(vca_slot *s, const uint8_t mac[6])
{
    uint32_t len = s->card->config_len;

    if (len > 6) {
        len = 6;
    }
    memcpy(vca_vq_configspace(s->card), mac, len);
    memcpy(vca_vq_configspace(s->host), mac, len);
}

void
vca_slot_host_set_vring(vca_slot *s, uint32_t index, uint64_t pa, uint32_t num)
{
    if (index >= s->host->num_vq || index >= s->card->num_vq) {
        return;
    }
    vca_vq_config(s->host)[index].address = pa;
    vca_vq_config(s->host)[index].num = (uint16_t)num;
    /* The card sizes its kvec from its own vqconfig before it publishes
     * the card vring address. */
    vca_vq_config(s->card)[index].num = (uint16_t)num;
}

void
vca_slot_host_set_kvec(vca_slot *s, uint64_t pa, uint32_t elems)
{
    s->card_ctrl->kvec_buf_address = pa;
    s->card_ctrl->kvec_buf_elems = elems;
}

void
vca_slot_host_set_doorbells(vca_slot *s, int8_t conf, int8_t avail, int8_t used)
{
    s->card_ctrl->c2h_vdev_conf_db = conf;
    s->card_ctrl->c2h_vdev_avail_db = avail;
    s->card_ctrl->c2h_vdev_used_db = used;
}

void
vca_slot_host_ack_used_address(vca_slot *s)
{
    VCA_FENCE();
    s->card_ctrl->used_address_updated = 0;
    VCA_FENCE();
}

void
vca_slot_host_ack_reset(vca_slot *s)
{
    /*
     * vop_virtio_peer_device_reset() (vop_vringh.c:131-136) clears vdev_reset
     * itself and sets host_ack last; the node's vop_reset_inform_host() only
     * waits on host_ack.  Writing vdev_reset from here as well would race the
     * card's own teardown, so touching host_ack is the whole job.
     */
    VCA_FENCE();
    s->card_ctrl->host_ack = 1;
    VCA_FENCE();
}

/* --- bootparam --------------------------------------------------------- */

int8_t
vca_boot_h2c_config_db(const vca_bootparam *boot)
{
    return boot->h2c_config_db;
}

void
vca_boot_get_mac(const vca_bootparam *boot, uint8_t mac[6])
{
    memcpy(mac, boot->mac_addr, 6);
}
