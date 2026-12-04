#ifndef RVOS_WEIGHTS_H
#define RVOS_WEIGHTS_H

#include <rvos/types.h>
#include <rvos/pci.h>
typedef struct GpuDevice GpuDevice;

#define WEIGHTS_EXPECTED_BASE 0x10000000ULL
#define WEIGHTS_EXPECTED_SIZE 2520669696ULL
#define SINCOS_EXPECTED_BASE  0x0f000000ULL
#define SINCOS_EXPECTED_SIZE  524288ULL
#define WEIGHTS_EMBEDDING_SIZE 544538624ULL
#define WEIGHTS_LAYER_SIZE 59649536ULL
#define WEIGHTS_FINAL_NORM_OFFSET 1976127488ULL
#define WEIGHTS_LM_HEAD_OFFSET 1976131072ULL

int weights_init(GpuDevice *device, const struct PciDevice *pci,
                 u32 total_gpu_devices);
u64 weights_base(GpuDevice *device);
u64 weights_size(GpuDevice *device);
u64 sincos_base(GpuDevice *device);
u64 weights_reserved_end(GpuDevice *device);
void test_preloaded_resources(void);

#endif
