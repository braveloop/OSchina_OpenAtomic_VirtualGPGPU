// SPDX-License-Identifier: GPL-2.0
/* First-stage init. Read the same pair of vbmeta blobs measured by S2.
 * Accept only this board's LP 10.0 (single linear extent) and verity v1. */
#include <endian.h>
#include <fcntl.h>
#include <linux/dm-ioctl.h>
#include <linux/if_alg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/sysmacros.h>
#include <unistd.h>

typedef unsigned char byte;
#define REQUIRE(cond) do { if (!(cond)) { \
    fprintf(stderr, "early mount refused at %d: %s\n", __LINE__, #cond); exit(1); \
} } while (0)
#define SUPER "/dev/nvme0n1p13"
static byte meta[2 * 65536], lp[4096];
static size_t main_size;
static int ctl;

static uint32_t be32(const byte *p)
{
    uint32_t u;
    memcpy(&u, p, sizeof(u));
    return be32toh(u);
}

static uint64_t be64(const byte *p)
{
    return ((uint64_t)be32(p) << 32) | be32(p + 4);
}

static uint32_t le32(const byte *p)
{
    uint32_t u;
    memcpy(&u, p, sizeof(u));
    return le32toh(u);
}

static uint64_t le64(const byte *p)
{
    return ((uint64_t)le32(p + 4) << 32) | le32(p);
}

static void fetch(const char *path, void *dest, size_t n, off_t off)
{
    int fd = open(path, O_RDONLY);
    REQUIRE(fd >= 0 && pread(fd, dest, n, off) == (ssize_t)n);
    close(fd);
}

static void sha256(const byte *data, size_t len, byte out[32])
{
    struct sockaddr_alg addr = {
        .salg_family = AF_ALG, .salg_type = "hash", .salg_name = "sha256"
    };
    int fd = socket(AF_ALG, SOCK_SEQPACKET, 0);
    REQUIRE(fd >= 0 && !bind(fd, (void *)&addr, sizeof(addr)));
    int op = accept(fd, NULL, 0);
    REQUIRE(op >= 0 && write(op, data, len) == (ssize_t)len && read(op, out, 32) == 32);
    close(op);
    close(fd);
}

static void hex(const byte *p, char out[65])
{
    for (int i = 0; i < 32; ++i)
        sprintf(out + 2 * i, "%02x", p[i]);
}

static size_t vbmeta(const char *path, size_t off, byte *dst)
{
    fetch(path, dst, 256, off);
    REQUIRE(!memcmp(dst, "AVB0", 4));
    uint64_t auth = be64(dst + 12), aux = be64(dst + 20);
    REQUIRE(auth <= 65536 - 256 && aux <= 65536 - 256 - auth);
    fetch(path, dst + 256, auth + aux, off + 256);
    return 256 + auth + aux;
}

static void measure(int slot)
{
    byte footer[64], digest[32], expected[32];
    char hex_digest[65], line[512];
    const char *boot = slot ? "/dev/nvme0n1p4" : "/dev/nvme0n1p3";
    main_size = vbmeta(slot ? "/dev/nvme0n1p12" : "/dev/nvme0n1p11", 0, meta);
    fetch(boot, footer, 64, (64 << 20) - 64);
    uint64_t off = be64(footer + 20);
    REQUIRE(!memcmp(footer, "AVBf", 4) && off <= (64 << 20) - 65536);
    size_t child = vbmeta(boot, off, meta + main_size);
    REQUIRE(child == be64(footer + 28));
    sha256(meta, main_size + child, digest);
    hex(digest, hex_digest);
    FILE *cfg = fopen("/proc/bootconfig", "r");
    int matches = 0;
    REQUIRE(cfg);
    while (fgets(line, sizeof(line), cfg)) {
        char found[66];
        if (sscanf(line, "androidboot.vbmeta.digest = \"%65[0-9a-f]", found) == 1) {
            REQUIRE(!strcmp(found, hex_digest));
            matches++;
        }
    }
    fclose(cfg);
    REQUIRE(matches == 1);
    printf("TGPU: init verified vbmeta digest %s\n", hex_digest);

    /* The authenticated vendor ramdisk pins this LP table. The copy used
     * for parsing is the one hashed here, never a fresh disk read. */
    fetch("/lp.sha256", expected, sizeof(expected), 0);
    for (int copy = 0; copy < 2; copy++) {
        fetch(SUPER, lp, sizeof(lp), (3 + slot + copy * 2) * 4096);
        sha256(lp, sizeof(lp), digest);
        if (!memcmp(digest, expected, 32))
            break;
        REQUIRE(!copy);
        puts("TGPU: primary LP rejected, trying backup");
    }
    REQUIRE(le32(lp) == 0x414c5030 && le32(lp+4) == 10 && le32(lp+8) == 128 &&
            le32(lp+80) == 0 && le32(lp+84) == 6 && le32(lp+88) == 52 &&
            le32(lp+92) == 6 * 52 && le32(lp+96) == 6 && le32(lp+100) == 24);
}

static const byte *hashtree(const char *name)
{
    size_t base = 256 + be64(meta + 12);
    uint64_t offset = be64(meta + 96), length = be64(meta + 104);
    REQUIRE(offset <= main_size - base && length <= main_size - base - offset);
    const byte *d = meta + base + offset, *found = NULL;
    while (length) {
        REQUIRE(length >= 16);
        uint64_t n = be64(d + 8);
        REQUIRE(n <= length - 16);
        if (be64(d) == 1 && n >= 164 + strlen(name) + 32 &&
            be32(d+104) == strlen(name) && !memcmp(d+180, name, strlen(name))) {
            REQUIRE(!found && be32(d+16) == 1 && be32(d+44) == 4096 &&
                    be32(d+48) == 4096 && !be32(d+52) && !memcmp(d+72, "sha256", 7) &&
                    !be32(d+108) && be32(d+112) == 32 && !be32(d+116));
            found = d;
        }
        d += n + 16;
        length -= n + 16;
    }
    REQUIRE(found);
    return found;
}

static union {
    struct dm_ioctl io;
    byte buf[4096];
} req;

static void prepare(const char *name)
{
    memset(&req, 0, sizeof(req));
    req.io.version[0] = DM_VERSION_MAJOR;
    req.io.data_size = sizeof(req);
    req.io.data_start = sizeof(req.io);
    req.io.flags = DM_READONLY_FLAG;
    REQUIRE(strlen(name) < sizeof(req.io.name));
    strcpy(req.io.name, name);
}

static void mapper(const char *name, const char *type, uint64_t sectors, const char *args)
{
    prepare(name);
    REQUIRE(!ioctl(ctl, DM_DEV_CREATE, &req));
    prepare(name);
    req.io.target_count = 1;
    struct dm_target_spec *t = (void *)(req.buf + req.io.data_start);
    t->length = sectors;
    strcpy(t->target_type, type);
    REQUIRE(strlen(args) < 512);
    strcpy((char *)(t + 1), args);
    t->next = (sizeof(*t) + strlen(args) + 8) & ~7U;
    REQUIRE(!ioctl(ctl, DM_TABLE_LOAD, &req));
    prepare(name);
    REQUIRE(!ioctl(ctl, DM_DEV_SUSPEND, &req));
    char path[96], dev[64];
    snprintf(path, sizeof(path), "/dev/mapper/%s", name);
    snprintf(dev, sizeof(dev), "/dev/dm-%u", minor(req.io.dev));
    REQUIRE(!symlink(dev, path));
}

static void map_partition(const char *name, int slot)
{
    char full[36], linear[48], args[512], root[65];
    snprintf(full, sizeof(full), "%s_%c", name, 'a' + slot);
    snprintf(linear, sizeof(linear), "%s-linear", full);
    const byte *e = NULL, *d = hashtree(name);
    for (int i = 0; i < 6; ++i) {
        const byte *p = lp + 128 + i * 52;
        if (!strncmp((const char *)p, full, 36)) {
            REQUIRE(!e && le32(p+36) == 1 && le32(p+40) < 6 && le32(p+44) == 1);
            e = lp + 128 + 6*52 + le32(p+40) * 24;
        }
    }
    REQUIRE(e && !le32(e+8) && !le32(e+20));
    uint64_t start = le64(e+12), count = le64(e), bytes = be64(d+20);
    REQUIRE(start >= 2048 && start < (1UL<<24) && count <= (1UL<<24)-start &&
            bytes && !(bytes % 4096) && bytes < count*512 && be64(d+28) == bytes &&
            be64(d+36) <= count*512 - bytes);
    snprintf(args, sizeof(args), SUPER " %lu", (unsigned long)start);
    mapper(linear, "linear", count, args);
    hex(d + 180 + strlen(name), root);
    snprintf(args, sizeof(args), "1 /dev/mapper/%s /dev/mapper/%s 4096 4096 %lu %lu sha256 %s -",
             linear, linear, (unsigned long)(bytes/4096), (unsigned long)(bytes/4096), root);
    mapper(full, "verity", bytes/512, args);
    printf("TGPU: %s -> verity -> linear -> super @%lu\n", full, (unsigned long)start);
}

int main(int argc, char **argv)
{
    REQUIRE(argc == 2 && (!strcmp(argv[1], "0") || !strcmp(argv[1], "1")));
    int slot = argv[1][0] - '0';
    measure(slot);
    ctl = open("/dev/mapper/control", O_RDWR);
    REQUIRE(ctl >= 0);
    map_partition("system", slot);
    map_partition("vendor", slot);
    map_partition("product", slot);
    return 0;
}
