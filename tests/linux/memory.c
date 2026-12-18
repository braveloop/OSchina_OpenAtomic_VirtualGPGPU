// SPDX-License-Identifier: GPL-2.0
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include "tgpu.h"

#define CHECK(x) do { int rc = (x); if (rc) { \
    fprintf(stderr, "line %d: %s returned %d\n", __LINE__, #x, rc); \
    goto out; } } while (0)

int main(void)
{
    TgpuContext a = NULL, b = NULL;
    TgpuMemory src, dst, other;
    TgpuStream copy;
    TgpuEvent ready;
    uint64_t va, vb, unused;
    static unsigned char data[131081], result[sizeof(data)];
    size_t count = sizeof(data) - 1;
    int failed = 1;

    CHECK(tgpuContextCreate(&a));
    CHECK(tgpuContextCreate(&b));
    CHECK(tgpuMalloc(a, &src, &va, count));
    CHECK(tgpuMalloc(b, &other, &vb, count));
    CHECK(va != vb);
    CHECK(tgpuMalloc(a, &dst, &unused, count));
    for (size_t i = 1; i <= count; i++)
        data[i] = (i * 17) ^ (i >> 8);
    struct tgpu_binding ops[] = {{src, TGPU_READ}, {0xffffffffU, 0}};
    CHECK(tgpuVmBind(a, ops, 2) != -EINVAL);
    /* A failed second entry must not have made src read-only. */
    CHECK(tgpuMemcpy(a, src, 0, data + 1, count, TGPU_MEMCPY_HOST_TO_DEVICE));
    CHECK(tgpuMemcpy(b, other, 0, result, count, TGPU_MEMCPY_DEVICE_TO_HOST));
    for (size_t i = 0; i < count; i++)
        CHECK(result[i]);
    CHECK(tgpuVmBind(a, ops, 1));
    CHECK(tgpuStreamCreate(a, &copy));
    CHECK(tgpuEventCreate(a, &ready));
    CHECK(tgpuCopyDeviceAsync(a, dst, 0, src, 0, count, copy));
    CHECK(tgpuEventRecord(a, ready, copy));
    CHECK(tgpuStreamWaitEvent(a, NULL, ready, 0));
    CHECK(tgpuEventDestroy(a, ready));
    CHECK(tgpuStreamDestroy(a, copy));
    CHECK(tgpuMemcpy(a, dst, 0, result + 1, count, TGPU_MEMCPY_DEVICE_TO_HOST));
    CHECK(memcmp(data + 1, result + 1, count));
    ops[0].permissions = 0;
    CHECK(tgpuVmBind(a, ops, 1));
    CHECK(tgpuMemcpy(a, src, 0, result, 4, TGPU_MEMCPY_DEVICE_TO_HOST) != -EACCES);
    CHECK(tgpuMemcpy(b, other, 0, result, 4, TGPU_MEMCPY_DEVICE_TO_HOST));
    puts("TGPU memory PASS");
    failed = 0;
out:
    if (a) tgpuContextDestroy(a);
    if (b) tgpuContextDestroy(b);
    return failed;
}
