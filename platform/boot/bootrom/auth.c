// SPDX-License-Identifier: GPL-2.0
/* Freestanding M-mode verifier. Only the host-selected OTP and this ELF
 * are trusted. No image controls the destination or the number of entries. */
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <mbedtls/memory_buffer_alloc.h>
#include <mbedtls/ecdsa.h>
#include <mbedtls/sha512.h>

struct otp {
    uint32_t magic, lifecycle;
    uint8_t root[48];
    uint32_t floor_mask, debug_disable;
    uint8_t fw_hash[48];
};
struct image {
    uint32_t offset, size;
    uint8_t hash[48];
};
struct header {
    uint8_t magic[8];
    uint32_t format, version, count, total;
    uint8_t public_key[97], pad[7];
    struct image image[6];
    uint8_t firmware_key[48];
    uint8_t r[48], s[48], issuer[97], cert_r[48], cert_s[48];
};
_Static_assert(offsetof(struct header, r) == 512, "GBI v2");
#include "policy.h"
static const struct otp *otp = (void *)0x10101000UL;
static unsigned char scratch[512 * 1024] __attribute__((aligned(16)));

void *memset(void *ptr, int byte, size_t n)
{
    unsigned char *p = ptr;
    while (n--) *p++ = byte;
    return ptr;
}
void *memcpy(void *dst, const void *src, size_t n)
{
    unsigned char *p = dst;
    const unsigned char *q = src;
    while (n--) *p++ = *q++;
    return dst;
}
int memcmp(const void *a, const void *b, size_t n)
{
    const unsigned char *p = a, *q = b;
    while (n--) {
        if (*p != *q) return *p - *q;
        p++; q++;
    }
    return 0;
}
static void uart(const char *s)
{
    volatile uint8_t *port = (void *)0x10000000UL;
    while (*s) {
        while (!(port[5] & 32)) {}
        *port = *s++;
    }
}

static int hash_ok(const void *p, size_t n, const uint8_t expected[48])
{
    uint8_t digest[64];
    return !mbedtls_sha512(p, n, digest, 1) && !memcmp(digest, expected, 48);
}

static int verify(const void *payload, size_t size, const uint8_t *pk_bytes,
                  const uint8_t *r_bytes, const uint8_t *s_bytes)
{
    uint8_t digest[64];
    mbedtls_ecp_group group;
    mbedtls_ecp_point pk;
    mbedtls_mpi r, s;

    mbedtls_memory_buffer_alloc_init(scratch, sizeof(scratch));
    mbedtls_ecp_group_init(&group);
    mbedtls_ecp_point_init(&pk);
    mbedtls_mpi_init(&r);
    mbedtls_mpi_init(&s);
    int rc = mbedtls_sha512(payload, size, digest, 1) ||
        mbedtls_ecp_group_load(&group, MBEDTLS_ECP_DP_SECP384R1) ||
        mbedtls_ecp_point_read_binary(&group, &pk, pk_bytes, 97) ||
        mbedtls_ecp_check_pubkey(&group, &pk) ||
        mbedtls_mpi_read_binary(&r, r_bytes, 48) ||
        mbedtls_mpi_read_binary(&s, s_bytes, 48) ||
        mbedtls_ecdsa_verify(&group, digest, 48, &pk, &r, &s);
    mbedtls_ecp_group_free(&group);
    mbedtls_ecp_point_free(&pk);
    mbedtls_mpi_free(&r);
    mbedtls_mpi_free(&s);
    return !rc;
}

static int load_verified(uintptr_t base, unsigned int index)
{
    const struct header *h = (const void *)base;
    const uintptr_t addr[] = {0x86200000, 0x86300000, 0x80000000, 0x86000000,
                              0x80200000, 0x80200000 + h->image[4].size};
    if (index >= 6)
        return 0;
    const struct image *im = h->image + index;
    void *dst = (void *)addr[index];
    memcpy(dst, (const void *)(base + im->offset), im->size);
    if (!hash_ok(dst, im->size, im->hash)) {
        static const char *const failed[] = {
            "SE", "PM", "SPL", "SPL DT", "FIT head", "FIT tail"
        };
        uart("TGPU BROM: bad payload digest, ");
        uart(failed[index]);
        uart("\r\n");
        return 0;
    }
    return 1;
}

static int boot_slot(uintptr_t base, volatile unsigned *ready)
{
    static const uint32_t offsets[] = {
        0x1000, 0x11000, 0x21000, 0x80000, 0x100000, 0x200000, 0x400000
    };
    const struct header *h = (void *)base;
    unsigned int floor = 0;

    for (uint32_t mask = otp->floor_mask; mask; mask >>= 1)
        floor++;
    if (memcmp(h->magic, "TGPUGBI2", 8) || h->format != 2 || h->count != 6 ||
        h->total != 0x400000) {
        uart("TGPU BROM: invalid GBI header\r\n");
        return 0;
    }
    if (h->version < floor) {
        uart("TGPU BROM: firmware below rollback floor\r\n");
        return 0;
    }
    if (!hash_ok(h->issuer, 97, otp->root) ||
        memcmp(h->firmware_key, otp->fw_hash, 48) ||
        !verify(h->public_key, 97, h->issuer, h->cert_r, h->cert_s) ||
        !verify(h, 512, h->public_key, h->r, h->s)) {
        uart("TGPU BROM: GBI trust check failed\r\n");
        return 0;
    }
    for (int i = 0; i < 6; i++) {
        const struct image *im = h->image + i;
        if (im->offset != offsets[i] || !im->size ||
            im->size > offsets[i + 1] - offsets[i]) {
            uart("TGPU BROM: invalid payload bounds\r\n");
            return 0;
        }
    }
    if (!load_verified(base, 0))
        return 0;
    uart("TGPU BROM: SE verified\r\n");
    int (*se)(uintptr_t, volatile unsigned *, int (*)(uintptr_t, unsigned),
              void (*)(const char *)) = (void *)0x86200000UL;
    __asm__ volatile("fence.i" ::: "memory");
    return se(base, ready, load_verified, uart);
}

void authenticate(volatile unsigned *ready)
{
    if (!otp->magic && boot_policy[4] == 1) {
        const uint8_t *raw = (const void *)otp;
        int blank = 1;
        for (unsigned int i = 0; i < 4096; i++)
            if (raw[i]) blank = 0;
        if (blank) {
            uart("TGPU BROM: WARNING blank OTP, development trust only\r\n");
            otp = (const struct otp *)boot_policy;
        }
    }
    if (otp->magic == 0x31504754 && otp->lifecycle == boot_policy[4] &&
        (otp->lifecycle == 1 || (otp->lifecycle == 2 && otp->debug_disable == 1)) &&
        otp->floor_mask && !(otp->floor_mask & (otp->floor_mask + 1))) {
        uart("TGPU BROM: checking GBI A\r\n");
        if (boot_slot(0x20040000, ready)) {
            uart("TGPU BROM: GBI A verified (P-384/SHA-384)\r\n");
            return;
        }
        uart("TGPU BROM: GBI A rejected, trying B\r\n");
        if (boot_slot(0x20440000, ready)) {
            uart("TGPU BROM: GBI B verified (P-384/SHA-384)\r\n");
            return;
        }
        uart("TGPU BROM: GBI B rejected\r\n");
    }
    uart("TGPU BROM: Authentication Fail\r\n");
    for (;;) __asm__ volatile("wfi");
}

void rom_exit(int code)
{
    uart("TGPU BROM: allocator failure\r\n");
    for (;;) __asm__ volatile("wfi");
}

void mbedtls_platform_zeroize(void *p, size_t n)
{
    volatile uint8_t *v = p;
    while (n--) *v++ = 0;
}
