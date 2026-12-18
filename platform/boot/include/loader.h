/* SPDX-License-Identifier: GPL-2.0 */
#ifndef TGPU_LOADER_H
#define TGPU_LOADER_H
#define S2_ADDR 0x88800000UL
#define KERNEL_ADDR 0x80400000UL
#define DT_ADDR 0x88000000UL
#define RD_ADDR 0x89000000UL
struct payload {
    char magic[8];
    unsigned version, slot;
    unsigned char cert[48], avb_key[520];
    unsigned char code[];
};
struct verified_image {
    const unsigned char *data;
    unsigned long size;
};
/* One call, no retained pointers. Storage and libavb stay in U-Boot. */
struct loader {
    const struct payload *image;
    unsigned floor, lifecycle;
    int (*verify)(struct loader *, const char *const *);
    int (*format)(char *, unsigned long, const char *, ...);
    void (*log)(const char *);
    struct verified_image parts[4];
    unsigned char digest[32];
    unsigned rd_size;
    char args[512];
};
#endif
