/*
 * vca_sim.c - card-side VOP device page model.  See vca_sim.h.
 */
#include <string.h>

#include "vca_sim.h"

/* Only the low 8 bytes of the feature bitmap are modelled, as in the engine. */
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

void
vca_sim_boot(vca_sim *s, void *dp, uint32_t dp_len, int8_t h2c_config_db)
{
    memset(s, 0, sizeof(*s));
    s->dp = (uint8_t *)dp;
    s->dp_len = dp_len;
    s->boot = vca_dp_boot(dp);
    s->boot->h2c_config_db = h2c_config_db;
}

int
vca_sim_scan(vca_sim *s, const vca_sim_io *io)
{
    vca_slot *slot;
    vca_vqconfig *card_vq;
    const vca_vqconfig *req_vq;
    uint32_t off;
    uint32_t num_rcv;
    uint32_t i;
    int rc;

    if (s == NULL || io == NULL) {
        return -3;
    }
    if (s->attached) {
        return 0;
    }

    rc = vca_dp_find_slot(s->dp, s->dp_len, &off);
    if (rc != 0) {
        return rc;
    }
    if (vca_slot_decode(&s->slot, s->dp, s->dp_len, off) != 0) {
        return -2;
    }

    slot = &s->slot;
    card_vq = vca_vq_config(slot->card);
    req_vq = card_vq;

    /* _vop_add_device() rejects anything but a two-queue device. */
    if (slot->card->num_vq != 2 || slot->host->num_vq != 2) {
        return -3;
    }
    num_rcv = req_vq[VCA_VRING_INDEX_RECV].num;
    if (num_rcv == 0 || num_rcv > VCA_VRING_ENTRIES ||
        num_rcv != io->kvec_num) {
        return -3;
    }
    if (io->kvec_mem == NULL || io->send_max == NULL ||
        io->ring_mem[0] == NULL || io->ring_mem[1] == NULL ||
        (io->ring_num != 0 && io->ring_num != num_rcv)) {
        return -3;
    }

    /* _vop_add_device(): doorbells are written by the card, then read back
     * from the same control block where the host publishes c2h numbers. */
    slot->card_ctrl->h2c_vdev_conf_db = io->h2c_db[0];
    slot->card_ctrl->h2c_vdev_avail_db = io->h2c_db[1];
    slot->card_ctrl->h2c_vdev_used_db = io->h2c_db[2];
    for (i = 0; i < 3; i++) {
        s->h2c_db[i] = io->h2c_db[i];
    }
    s->c2h_db[0] = slot->card_ctrl->c2h_vdev_conf_db;
    s->c2h_db[1] = slot->card_ctrl->c2h_vdev_avail_db;
    s->c2h_db[2] = slot->card_ctrl->c2h_vdev_used_db;

    /* The card's kvec buffer is published into the host control block. */
    vca_kvec_format(&s->kvec, io->kvec_mem, io->kvec_num, io->send_max);
    slot->host_ctrl->kvec_buf_address = io->kvec_pa;
    slot->host_ctrl->kvec_buf_elems = io->kvec_num;

    /* find_vqs(): allocate the card vrings and publish their addresses. */
    for (i = 0; i < slot->card->num_vq; i++) {
        if (vca_ring_init(&s->ring[i], io->ring_mem[i], io->ring_len[i],
                          req_vq[i].num) != 0) {
            return -3;
        }
        card_vq[i].address = io->ring_pa[i];
        card_vq[i].num = (uint16_t)req_vq[i].num;
    }

    write_features(vca_vq_features(slot->card) + slot->card->feature_len,
                   slot->card->feature_len, io->accepted);

    slot->card->status = io->status;
    slot->card_ctrl->used_address_updated = 1;

    /* _vop_add_device() stores its vdev cookie in the card control block. */
    slot->card_ctrl->vdev = 0x5A5A000000000000ull | slot->offset;

    s->num_vq = slot->card->num_vq;
    s->attached = 1;
    return 0;
}

uint64_t
vca_sim_peer_accepted(const vca_sim *s)
{
    const uint8_t *bits;
    uint32_t len;
    uint64_t value = 0;
    uint32_t i;

    if (!s->attached) {
        return 0;
    }
    len = s->slot.host->feature_len;
    bits = vca_vq_features(s->slot.host) + len;
    for (i = 0; i < len && i < sizeof(value); i++) {
        value |= (uint64_t)bits[i] << (8u * i);
    }
    return value;
}

uint8_t
vca_sim_peer_status(const vca_sim *s)
{
    return s->attached ? s->slot.host->status : 0;
}

int8_t
vca_sim_c2h_db(const vca_sim *s, uint32_t which)
{
    if (!s->attached || which > 2) {
        return -1;
    }
    return s->c2h_db[which];
}

uint64_t
vca_sim_peer_kvec_pa(const vca_sim *s, uint32_t *elems)
{
    if (!s->attached) {
        return 0;
    }
    if (elems != NULL) {
        *elems = s->slot.card_ctrl->kvec_buf_elems;
    }
    return s->slot.card_ctrl->kvec_buf_address;
}

int
vca_sim_used_address_pending(const vca_sim *s)
{
    return s->attached && s->slot.card_ctrl->used_address_updated != 0;
}

int
vca_sim_map_host_kvec(vca_sim *s, void *mem, uint32_t num)
{
    uint32_t elems;

    if (s == NULL || mem == NULL || num == 0 || !s->attached) {
        return -1;
    }
    elems = s->slot.card_ctrl->kvec_buf_elems;
    if (s->slot.card_ctrl->kvec_buf_address == 0 || num != elems) {
        return -2;
    }
    vca_kvec_attach(&s->host_kvec, mem, num);
    s->host_kvec_ready = 1;
    return 0;
}
