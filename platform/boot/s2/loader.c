// SPDX-License-Identifier: GPL-2.0
/* Signed S2, linked independently of U-Boot. Only consume the buffers libavb
 * authenticated. Never re-read a partition to obtain the code to execute. */
#include "loader.h"

typedef unsigned char byte;
typedef unsigned long size;

static void copy(void *dest, const void *src, size count)
{
    byte *d = dest;
    const byte *s = src;
    while (count--)
        *d++ = *s++;
}

static unsigned le32(const byte *p)
{
    return p[0] | p[1] << 8 | p[2] << 16 | (unsigned)p[3] << 24;
}

static int magic(const byte *p, const char *str)
{
    while (*str)
        if (*p++ != *str++)
            return 0;
    return 1;
}

static int boot_v4(struct verified_image im, int generic)
{
    const byte *p = im.data;
    return im.size >= 4096 && magic(p, "ANDROID!") && le32(p + 20) == 1584 &&
           le32(p + 40) == 4 && !p[44 + 1535] && !le32(p + (generic ? 8 : 12)) &&
           le32(p + (generic ? 12 : 8)) && le32(p + (generic ? 12 : 8)) <= im.size - 4096;
}

static size pages(size n)
{
    return (n + 4095) & ~4095UL;
}

static int assemble(struct loader *l)
{
    const byte *boot = l->parts[0].data, *generic = l->parts[1].data;
    const byte *vendor = l->parts[2].data, *dt = l->parts[3].data;
    byte *rd = (void *)RD_ADDR;
    char digest[65];
    size kernel, first, second, cfg, len, used;
    unsigned sum = 0;
    int n;

    if (!boot_v4(l->parts[0], 0) || !boot_v4(l->parts[1], 1) ||
        l->parts[2].size < 4096 || !magic(vendor, "VNDRBOOT") ||
        le32(vendor + 8) != 4 || le32(vendor + 12) != 4096 ||
        le32(vendor + 2096) != 2128 || le32(vendor + 2100) ||
        le32(vendor + 2112) != 108 || le32(vendor + 2116) != 1 ||
        le32(vendor + 2120) != 108 || vendor[28 + 2047] ||
        l->parts[3].size < 40 || l->parts[3].size > (2UL << 20) ||
        le32(dt) != 0xedfe0dd0U)
        return -2;
    kernel = le32(boot + 8);
    first = le32(generic + 12);
    second = le32(vendor + 24);
    cfg = 4096 + pages(second) + 4096;
    len = le32(vendor + 2124);
    if (!second || kernel > (64UL << 20) || first + second > (32UL << 20) ||
        len > 3072 || cfg + len > l->parts[2].size ||
        le32(vendor + cfg - 4096) != second || le32(vendor + cfg - 4092))
        return -3;

    copy((void *)KERNEL_ADDR, boot + 4096, kernel);
    copy((void *)DT_ADDR, dt, l->parts[3].size);
    copy(rd, generic + 4096, first);
    copy(rd + first, vendor + 4096, second);
    used = first + second;
    copy(rd + used, vendor + cfg, len);
    for (int i = 0; i < 32; i++)
        l->format(digest + i * 2, 3, "%02x", l->digest[i]);
    n = l->format((char *)rd + used + len, 512,
                  "androidboot.vbmeta.digest = \"%s\"\n"
                  "androidboot.verifiedbootstate = \"green\"\n"
                  "androidboot.slot_suffix = \"_%c\"\n", digest, 'a' + l->image->slot);
    if (n < 0 || n >= 512)
        return -4;
    len += n;
    while ((used + len) % 4)
        rd[used + len++] = '\n';
    for (size i = 0; i < len; i++)
        sum += rd[used + i];
    unsigned trailer[2] = {len, sum};
    copy(rd + used + len, trailer, 8);
    copy(rd + used + len + 8, "#BOOTCONFIG\n", 12);
    l->rd_size = used + len + 20;
    if (l->lifecycle == 1) {
        char msg[160];
        l->format(msg, sizeof(msg),
                  "[DEBUG] [S2] kernel=%#lx bytes=%lu dtb=%#lx bytes=%lu\n",
                  KERNEL_ADDR, kernel, DT_ADDR, l->parts[3].size);
        l->log(msg);
        l->format(msg, sizeof(msg),
                  "[DEBUG] [S2] ramdisk=%#lx generic=%lu vendor=%lu bootconfig=%lu total=%u\n",
                  RD_ADDR, first, second, len, l->rd_size);
        l->log(msg);
    }
    n = l->format(l->args, sizeof(l->args),
                  "%s %s%s bootconfig tgpu.slot=%u tgpu.version=%u tgpu.life=%u",
                  boot + 44, vendor + 28,
                  l->lifecycle == 1 ? " console_msg_format=syslog loglevel=8 initcall_debug" : "",
                  l->image->slot, l->image->version, l->lifecycle);
    return n > 0 && n < sizeof(l->args) ? 0 : -5;
}

__attribute__((section(".entry")))
int s2_main(struct loader *l)
{
    static const char *const requested[] = {"boot", "init_boot", "vendor_boot", "dtbo", 0};
    l->log("TGPU: S2 verifying vbmeta and chained boot\n");
    if (l->verify(l, requested))
        return -1;
    l->log("TGPU: S2 AVB verified, assembling boot v4 + bootconfig\n");
    return assemble(l);
}
