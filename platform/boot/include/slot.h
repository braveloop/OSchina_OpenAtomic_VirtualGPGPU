/* SPDX-License-Identifier: GPL-2.0 */
/* Little-endian RV64. Slot state controls availability only, never trust. */
#ifndef TGPU_SLOT_H
#define TGPU_SLOT_H
#define TGPU_META_MAGIC 0x32425454U
#define TGPU_MAX_TRIES 7
#define TGPU_CONFIRMED_LIMIT 3
struct slot_info {
    unsigned char priority, bootable, successful_boot, tries_remaining;
};
struct tgpu_meta {
    unsigned int magic, sequence, active, version;
    struct slot_info slot[2];
    /* Outstanding handoffs since the last Linux acknowledgement, per
     * confirmed slot. Older sectors already have zero here. */
    unsigned char pending[2];
    unsigned char reserved[482];
    unsigned int checksum;
};
_Static_assert(sizeof(struct tgpu_meta) == 512, "one metadata sector");
static inline unsigned int tgpu_checksum(const struct tgpu_meta *m)
{
    const unsigned char *s = (const void *)m;
    unsigned int crc = ~0U;
    for (unsigned int i = 0; i < sizeof(*m) - 4; ++i) {
        crc ^= s[i];
        for (int b = 0; b < 8; b++)
            crc = (crc >> 1) ^ (0xedb88320U & -(crc & 1));
    }
    return ~crc;
}

static inline int tgpu_latest(const struct tgpu_meta pair[2])
{
    int newest = -1;
    for (int i = 0; i < 2; i++) {
        const struct tgpu_meta *m = pair + i;
        if (m->magic != TGPU_META_MAGIC || m->active > 1 ||
            m->checksum != tgpu_checksum(m))
            continue;
        if (newest < 0 || (int)(m->sequence - pair[newest].sequence) > 0)
            newest = i;
    }
    return newest;
}
static inline int tgpu_select(const struct tgpu_meta *m)
{
    int best = -1;
    for (int i = 0; i < 2; i++) {
        const struct slot_info *s = &m->slot[i];
        if (s->bootable != 1 || s->successful_boot > 1 || !s->priority ||
            s->priority > 15 || s->tries_remaining > TGPU_MAX_TRIES ||
            (!s->successful_boot && !s->tries_remaining))
            continue;
        if (best < 0 || s->priority > m->slot[best].priority ||
            (s->priority == m->slot[best].priority && m->active == i))
            best = i;
    }
    return best;
}
#endif
