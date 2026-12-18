// SPDX-License-Identifier: GPL-2.0
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "tgpu.h"

#define TRY(call) do { int status = (call); if (status) { \
    fprintf(stderr, "%s: %s\n", #call, strerror(-status)); goto out; } } while (0)

int main(int argc, char **argv)
{
    TgpuContext c = NULL;
    TgpuStream upload, compute;
    TgpuEvent ready;
    TgpuMemory buffers[4];
    uint64_t va[4];
    uint32_t a[32], b[32], sum[32] = {0}, args[3];
    const uint32_t grid[] = {1, 1, 1}, block[] = {32, 1, 1};
    int card = argc > 1 ? atoi(argv[1]) : 0;
    int managed = argc > 2 && !strcmp(argv[2], "managed");
    int result = 1;

    TRY(tgpuContextCreateOnDevice(&c, card));
    TRY(tgpuStreamCreate(c, &upload));
    TRY(tgpuStreamCreate(c, &compute));
    TRY(tgpuEventCreate(c, &ready));
    for (int i = 0; i < 4; i++) {
        if (managed && i < 3)
            TRY(tgpuManagedAlloc(c, &buffers[i], &va[i], sizeof(a)));
        else
            TRY(tgpuMalloc(c, &buffers[i], &va[i], sizeof(a)));
        if (i < 3)
            args[i] = va[i];
    }
    for (unsigned i = 0; i < 32; i++) {
        a[i] = i + card;
        b[i] = 2 * i + 1;
    }
    TRY(tgpuMemcpyAsync(c, buffers[0], 0, a, sizeof(a), TGPU_MEMCPY_HOST_TO_DEVICE, upload));
    TRY(tgpuMemcpyAsync(c, buffers[1], 0, b, sizeof(b), TGPU_MEMCPY_HOST_TO_DEVICE, upload));
    TRY(tgpuMemcpyAsync(c, buffers[3], 0, args, sizeof(args), TGPU_MEMCPY_HOST_TO_DEVICE, upload));
    TRY(tgpuEventRecord(c, ready, upload));
    TRY(tgpuStreamWaitEvent(c, compute, ready, 0));
    TRY(tgpuLaunchKernel(c, compute, GPU_KERNEL_VEC_ADD, buffers[3], 0, grid, block, 0));
    TRY(tgpuMemcpyAsync(c, buffers[2], 0, sum, sizeof(sum), TGPU_MEMCPY_DEVICE_TO_HOST, compute));
    TRY(tgpuDeviceSynchronize());
    for (unsigned i = 0; i < 32; i++) {
        if (sum[i] != a[i] + b[i]) {
            fprintf(stderr, "lane %u: %u != %u\n", i, sum[i], a[i] + b[i]);
            goto out;
        }
    }
    printf("accel%d %s RV32 vec_add: 32/32 lanes, C[0]=%u C[31]=%u\n",
           card, managed ? "managed" : "dma", sum[0], sum[31]);
    result = 0;
out:
    if (c)
        tgpuContextDestroy(c);
    return result;
}
