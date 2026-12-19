// SPDX-License-Identifier: GPL-2.0
/* S-mode board command for the authenticated NVMe boot path. */
#include <asm/io.h>
#include <blk.h>
#include <command.h>
#include <env.h>
#include <hang.h>
#include <image.h>
#include <init.h>
#include <part.h>
#include <linux/libfdt.h>
#include <../lib/libavb/libavb.h>
#include <stdio.h>
#include <tgpu_bootlog.h>
#include <time.h>
#include "slot.h"
#include "loader.h"
#include "tgpu_storage.h"

#define OTP        ((void *)0x10101000UL)
#define FIT_ADDR   0x90000000UL
#define FIT_LIMIT  (4UL << 20)

static struct tgpu_meta sectors[2] __aligned(64);

static struct blk_desc *disk;
static struct disk_partition gpt[15];
static const struct {
    const char *name;
    unsigned size;
} layout[] = {
    {"s2", 4}, {"boot", 64}, {"init_boot", 16}, {"vendor_boot", 16},
    {"dtbo", 2}, {"vbmeta", 1}, {"super", 8192}, {"userdata", 7968}, {"misc", 16}
};

static int check_disk(void)
{
    unsigned start = 2048, n = 0;
    for (unsigned i = 0; i < ARRAY_SIZE(layout); i++) {
        for (unsigned j = 0; j < (i < 6 ? 2 : 1); j++) {
            char name[32];
            struct disk_partition *p = &gpt[n++];
            snprintf(name, sizeof(name), "%s%s", layout[i].name,
                     i >= 6 ? "" : j ? "_b" : "_a");
            if (part_get_info(disk, n, p) || p->start != start ||
                p->size != layout[i].size * 2048 || strcmp((char *)p->name, name))
                return -EINVAL;
            tgpu_dbg("GPT", "p%u %s start=%u sectors=%llu", n, name, start, (u64)p->size);
            start += p->size;
        }
    }
    return 0;
}

static void __noreturn storage_halt(const char *reason)
{
    printf("TGPU S1: %s\n", reason);
    tgpu_storage_stop();
    hang();
}

static void persist(int *last, struct tgpu_meta *m)
{
    int next = 1 - *last;
    struct tgpu_meta check __aligned(64);
    m->sequence++;
    m->checksum = tgpu_checksum(m);
    sectors[next] = *m;
    if (blk_dwrite(disk, gpt[14].start + next, 1, &sectors[next]) != 1 ||
        blk_dread(disk, gpt[14].start + next, 1, &check) != 1 ||
        memcmp(&check, m, sizeof(check)))
        storage_halt("misc write or readback failed");
    *last = next;
    tgpu_trace("S1", "misc copy=%d seq=%u write/readback matched", next, m->sequence);
}

/* Only the selected suffix is visible to AVB. */
static struct disk_partition *resolve(AvbOps *ops, const char *name)
{
    const struct loader *l = ops->user_data;
    for (int i = 2 + l->image->slot; i < 12; i += 2)
        if (!strcmp(name, (char *)gpt[i].name))
            return &gpt[i];
    return NULL;
}

static AvbIOResult read_part(AvbOps *ops, const char *name, int64_t off,
                             size_t bytes, void *dst, size_t *done)
{
    struct disk_partition *p = resolve(ops, name);
    unsigned char sector[512] __aligned(64);
    int64_t size;
    *done = 0;
    if (!p)
        return AVB_IO_RESULT_ERROR_NO_SUCH_PARTITION;
    size = p->size * 512;
    if (off < 0)
        off += size;
    if (off < 0 || off > size || bytes > size - off)
        return AVB_IO_RESULT_ERROR_RANGE_OUTSIDE_PARTITION;
    tgpu_trace("AVB", "read %s offset=%lld bytes=%lu", name, (long long)off, (ulong)bytes);
    while (bytes) {
        size_t skip = off % 512;
        size_t n = min(bytes, 512UL - skip);
        lbaint_t at = p->start + off / 512;
        if (skip || bytes < 512) {
            if (blk_dread(disk, at, 1, sector) != 1)
                return AVB_IO_RESULT_ERROR_IO;
            memcpy(dst, sector + skip, n);
        } else {
            size_t count = min(bytes / 512, 2048UL);
            if (blk_dread(disk, at, count, dst) != count)
                return AVB_IO_RESULT_ERROR_IO;
            n = count * 512;
        }
        *done += n;
        dst += n;
        off += n;
        bytes -= n;
    }
    return AVB_IO_RESULT_OK;
}

static AvbIOResult part_size(AvbOps *ops, const char *name, uint64_t *size)
{
    struct disk_partition *p = resolve(ops, name);
    if (!p)
        return AVB_IO_RESULT_ERROR_NO_SUCH_PARTITION;
    *size = p->size * 512;
    return AVB_IO_RESULT_OK;
}

static AvbIOResult guid(AvbOps *ops, const char *name, char *buf, size_t len)
{
    struct disk_partition *p = resolve(ops, name);
    if (!p || strlen(p->uuid) >= len)
        return AVB_IO_RESULT_ERROR_NO_SUCH_PARTITION;
    strcpy(buf, p->uuid);
    return AVB_IO_RESULT_OK;
}

static AvbIOResult trust(AvbOps *ops, const uint8_t *key, size_t len,
                         const uint8_t *meta, size_t size, bool *ok)
{
    const struct loader *l = ops->user_data;
    *ok = len == sizeof(l->image->avb_key) && !memcmp(key, l->image->avb_key, len);
    return AVB_IO_RESULT_OK;
}

static AvbIOResult rollback(AvbOps *ops, size_t loc, uint64_t *floor)
{
    const struct loader *l = ops->user_data;
    if (loc > 1)
        return AVB_IO_RESULT_ERROR_IO;
    *floor = l->floor;
    return AVB_IO_RESULT_OK;
}

static AvbIOResult unlocked(AvbOps *ops, bool *value)
{
    *value = false;
    return AVB_IO_RESULT_OK;
}

static AvbSlotVerifyData *verified;

static int verify_avb(struct loader *l, const char *const *requested)
{
    AvbOps ops = {
        .user_data = l,
        .read_from_partition = read_part,
        .validate_vbmeta_public_key = trust,
        .read_rollback_index = rollback,
        .read_is_device_unlocked = unlocked,
        .get_unique_guid_for_partition = guid,
        .get_size_of_partition = part_size,
    };
    ulong start = get_timer(0);
    int rc = avb_slot_verify(&ops, requested, l->image->slot ? "_b" : "_a",
                             AVB_SLOT_VERIFY_FLAGS_NONE, AVB_HASHTREE_ERROR_MODE_EIO,
                             &verified);
    tgpu_dbg("AVB", "avb_slot_verify slot=%c rc=%d elapsed_ms=%lu",
             'a' + l->image->slot, rc, get_timer(start));
    if (rc) {
        printf("TGPU: AVB verification failed (%d)\n", rc);
        return -EACCES;
    }
    if (verified->num_vbmeta_images != 2 || verified->num_loaded_partitions != 4)
        return -EINVAL;
    for (int i = 0; i < 2; i++) {
        AvbVBMetaData *v = &verified->vbmeta_images[i];
        AvbVBMetaImageHeader h;
        avb_vbmeta_image_header_to_host_byte_order((void *)v->vbmeta_data, &h);
        if (h.flags || h.rollback_index != l->image->version ||
            strcmp(v->partition_name, i ? "boot" : "vbmeta"))
            return -EACCES;
        tgpu_dbg("AVB", "%s rollback_index=%llu accepted",
                 v->partition_name, (u64)h.rollback_index);
    }
    for (int i = 0; i < 4; i++) {
        for (int j = 0; j < 4; j++) {
            AvbPartitionData *p = &verified->loaded_partitions[j];
            if (!strcmp(p->partition_name, requested[i])) {
                l->parts[i].size = p->data_size;
                l->parts[i].data = p->data;
            }
        }
        if (!l->parts[i].data)
            return -EINVAL;
        tgpu_dbg("AVB", "verified %s bytes=%lu", requested[i], l->parts[i].size);
    }
    avb_slot_verify_data_calculate_vbmeta_digest(verified, AVB_DIGEST_TYPE_SHA256, l->digest);
    return 0;
}

static int load_s2(unsigned slot, struct loader *l)
{
    void *fit = (void *)FIT_ADDR;
    const struct payload *s;
    const void *data;
    size_t bytes, size;
    int node, conf;
    lbaint_t start = gpt[slot].start;

    tgpu_dbg("S1", "reading s2_%c LBA=%llu FIT=%#lx", 'a' + slot, (u64)start, FIT_ADDR);
    if (blk_dread(disk, start, 1, fit) != 1 || fdt_magic(fit) != FDT_MAGIC)
        return -EINVAL;
    bytes = fdt_totalsize(fit);
    if (bytes < sizeof(struct fdt_header) || bytes > FIT_LIMIT ||
        blk_dread(disk, start, DIV_ROUND_UP(bytes, 512), fit) != DIV_ROUND_UP(bytes, 512) ||
        bytes != fdt_totalsize(fit) || fit_check_format(fit, bytes))
        return -EINVAL;
    conf = fit_conf_get_node(fit, "boot");
    if (conf < 0 || fit_config_verify(fit, conf))
        return -EACCES;
    node = fit_conf_get_prop_node(fit, conf, "firmware", IH_PHASE_NONE);
    if (node < 0 || fit_image_get_data(fit, node, &data, &size) ||
        size <= sizeof(*s) || size > FIT_LIMIT || !fit_image_verify(fit, node))
        return -EACCES;
    s = data;
    if (memcmp(s->magic, "TGPUS202", 8) || s->slot != slot || s->version < l->floor ||
        (l->lifecycle && memcmp(s->cert, OTP + 64, 48)))
        return -EACCES;
    l->image = s;
    memcpy((void *)S2_ADDR, s->code, size - sizeof(*s));
    puts("\n"); /* fit_image_verify() leaves its hash list on an open line. */
    tgpu_dbg("S1", "S2 verified version=%u floor=%u dst=%#lx bytes=%lu",
             s->version, l->floor, S2_ADDR, (ulong)(size - sizeof(*s)));
    asm volatile("fence.i" ::: "memory");
    return 0;
}

static void init_loader(struct loader *l)
{
    memset(l, 0, sizeof(*l));
    l->verify = verify_avb;
    l->format = snprintf;
    l->log = puts;
    l->lifecycle = readl(OTP + 4);
    for (u32 mask = readl(OTP + 56); mask; mask >>= 1)
        l->floor++;
    if (!l->floor)
        l->floor = 1;
}

static int execute_s2(struct loader *l)
{
    int (*entry)(struct loader *) = (void *)S2_ADDR;
    int rc = entry(l);
    if (verified) {
        avb_slot_verify_data_free(verified);
        verified = NULL;
    }
    return rc;
}

/* Minimal serial transport for development boards. No boot, shell, arbitrary
 * address writes, or changes to the trust root. Both slots must be exhausted. */
static int recover(int last)
{
    char cmd[64];
    u8 *download = (void *)0x94000000UL;
    unsigned long bytes = 0;
    puts("TGPU: OS Authentication Fail\n");
    if (readl(OTP + 4) != 1)
        storage_halt("recovery disabled by lifecycle");
    puts("TGPU: minifastboot\n");
    for (;;) {
        unsigned n = 0;
        int c;
        while ((c = getchar()) != '\n') {
            if (n < sizeof(cmd) - 1 && c != '\r')
                cmd[n++] = c;
        }
        cmd[n] = 0;
        if (!strcmp(cmd, "getvar:slot-count")) {
            puts("OKAY2\n");
            continue;
        }
        if (n == 17 && !strncmp(cmd, "download:", 9)) {
            char *end;
            bytes = simple_strtoul(cmd + 9, &end, 16);
            if (*end || !bytes || bytes > (64UL << 20)) {
                bytes = 0;
                puts("FAILsize\n");
                continue;
            }
            printf("DATA%08lx\n", bytes);
            for (unsigned long i = 0; i < bytes; ++i)
                download[i] = getchar();
            memset(download + bytes, 0, ALIGN(bytes, 512) - bytes);
            puts("OKAY\n");
            continue;
        }
        if (bytes && !strncmp(cmd, "flash:", 6)) {
            size_t blocks = DIV_ROUND_UP(bytes, 512);
            int ok = 0;
            for (int i = 0; i < 12; i++) {
                if (!strcmp((char *)gpt[i].name, cmd + 6) && blocks <= gpt[i].size)
                    ok = blk_dwrite(disk, gpt[i].start, blocks, download) == blocks;
            }
            bytes = 0;
            puts(ok ? "OKAY\n" : "FAILpartition\n");
            continue;
        }
        if (!strcmp(cmd, "set_active:a") || !strcmp(cmd, "set_active:b")) {
            unsigned slot = cmd[11] - 'a';
            struct loader l;
            struct tgpu_meta m = { .magic = TGPU_META_MAGIC };
            init_loader(&l);
            if (load_s2(slot, &l) || execute_s2(&l)) {
                puts("FAILverification\n");
                continue;
            }
            if (last >= 0)
                m = sectors[last];
            else
                last = 1;
            m.slot[slot] = (struct slot_info){15, 1, 0, TGPU_MAX_TRIES};
            m.active = slot;
            m.pending[slot] = 0;
            persist(&last, &m);
            puts("OKAY\n");
            return last;
        }
        puts("FAILunsupported\n");
    }
}

static int do_tgpu_boot(struct cmd_tbl *cmd, int flag, int argc, char *const argv[])
{
    int last;
    disk = tgpu_storage_start();
    if (check_disk() ||
        blk_dread(disk, gpt[14].start, 2, sectors) != 2)
        storage_halt("invalid NVMe layout");
    last = tgpu_latest(sectors);
    for (;;) {
        struct tgpu_meta m;
        struct slot_info *s;
        struct loader l;
        char boot[96], args[sizeof(l.args) + 32];
        int rc, slot = last < 0 ? -1 : tgpu_select(&sectors[last]);

        if (slot < 0) {
            last = recover(last);
            continue;
        }
        init_loader(&l);
        m = sectors[last];
        tgpu_dbg("S1", "misc copy=%d seq=%u active=%c selected=%c",
                 last, m.sequence, 'a' + m.active, 'a' + slot);
        for (int i = 0; i < 2; i++) {
            const struct slot_info *info = &m.slot[i];
            tgpu_dbg("S1", "slot=%c priority=%u bootable=%u confirmed=%u tries=%u pending=%u",
                     'a' + i, info->priority, info->bootable, info->successful_boot,
                     info->tries_remaining, m.pending[i]);
        }
        s = &m.slot[slot];
        m.active = slot;
        if (s->successful_boot) {
            if (m.pending[slot] >= TGPU_CONFIRMED_LIMIT) {
                printf("TGPU: OS slot %c disabled after %u unacknowledged handoffs\n",
                       'A' + slot, m.pending[slot]);
                s->bootable = s->successful_boot = 0;
                persist(&last, &m);
                continue;
            }
            printf("TGPU: NVMe boot_%c previously confirmed\n", 'a' + slot);
        } else {
            printf("TGPU: NVMe boot_%c attempt %u\n", 'a' + slot,
                   TGPU_MAX_TRIES + 1 - s->tries_remaining);
            if (!--s->tries_remaining)
                s->bootable = 0; /* This attempt still owns its last try. */
        }
        persist(&last, &m);
        printf("TGPU: S1 misc committed slot=%c remaining=%u success=%u\n",
               'a' + slot, s->tries_remaining, s->successful_boot);
        rc = load_s2(slot, &l);
        if (!rc)
            rc = execute_s2(&l);
        if (rc) {
            printf("\nTGPU: OS slot %c rejected (%d)\n", 'A' + slot, rc);
            s->bootable = s->successful_boot = 0;
            persist(&last, &m);
            continue;
        }
        m.version = l.image->version;
        /* Count only authenticated handoffs. Keep the seven-attempt
         * budget for a newly installed slot separate from this counter. */
        if (s->successful_boot)
            ++m.pending[slot];
        persist(&last, &m);
        snprintf(args, sizeof(args), "%s tgpu.seq=%u", l.args, m.sequence);
        if (env_set("bootargs", args))
            storage_halt("cannot publish boot arguments");
        printf("TGPU: handoff slot=%c seq=%u pending=%u\n",
               'a' + slot, m.sequence, m.pending[slot]);
        printf("TGPU: OS slot %c verified, version %u\n", 'A' + slot, m.version);
        tgpu_storage_stop();
        snprintf(boot, sizeof(boot), "booti %lx %lx:%x %lx", KERNEL_ADDR,
                 RD_ADDR, l.rd_size, DT_ADDR);
        tgpu_dbg("S1", "launch %s", boot);
        run_command(boot, 0);
        hang();
    }
}
U_BOOT_CMD(tgpu_boot, 1, 0, do_tgpu_boot, "boot a verified NVMe slot", "");
