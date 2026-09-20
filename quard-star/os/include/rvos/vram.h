#ifndef RVOS_VRAM_H
#define RVOS_VRAM_H

#include <rvos/types.h>

typedef struct GpuDevice GpuDevice;

#define VRAM_CTRL_SIZE (16ULL * 1024 * 1024)
#define VRAM_DEV_ALIGN (64ULL * 1024)
#define VRAM_ALLOC_FAIL ((u64)-1)

int vram_init(GpuDevice *device, u64 vram_size, u64 zone_b_start);
u64 vram_alloc_ctrl(GpuDevice *device, size_t size);
u64 vram_alloc_ctrl_aligned(GpuDevice *device, size_t size, u64 alignment);
int vram_free_ctrl(GpuDevice *device, u64 offset, size_t size);
u64 vram_alloc(GpuDevice *device, size_t size);
int vram_free(GpuDevice *device, u64 offset, size_t size);
u64 vram_device_live_bytes(GpuDevice *device);
u64 vram_control_live_bytes(GpuDevice *device);
void vram_selftest(GpuDevice *device);

#endif
