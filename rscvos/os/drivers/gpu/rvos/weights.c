#include <rvos/os.h>
#include <rvos/pci.h>
#include <rvos/mmio.h>
#include <rvos/gpgpu_abi.h>
#include <rvos/weights.h>
#include <rvos/gpgpu.h>

typedef struct {
    u64 weight_offset;
    u64 weight_size;
    u64 sincos_offset;
    u64 sincos_size;
} WeightState;

static WeightState states[GPU_MAX_DEVICES];
static const u64 shard_sizes[6] = {
    783136768ULL, 238598144ULL, 238598144ULL,
    238598144ULL, 238598144ULL, 783140352ULL,
};

int weights_init(GpuDevice *device, const PciDevice *pci,
                 u32 total_gpu_devices)
{
    WeightState *state = &states[gpu_device_ordinal(device)];
    u64 control = pci->bar[0].addr;
    state->weight_offset =
        (u64)mmio_read32(control + GPGPU_REG_PRELOAD_BASE_LO) |
        (u64)mmio_read32(control + GPGPU_REG_PRELOAD_BASE_HI) << 32;
    state->weight_size =
        (u64)mmio_read32(control + GPGPU_REG_PRELOAD_SIZE_LO) |
        (u64)mmio_read32(control + GPGPU_REG_PRELOAD_SIZE_HI) << 32;
    state->sincos_offset = mmio_read32(control + GPGPU_REG_SINCOS_BASE_LO);
    state->sincos_size = mmio_read32(control + GPGPU_REG_SINCOS_SIZE_LO);

    if (!state->weight_size && !state->sincos_size) {
        printk("WEIGHTS NOT PRELOADED\n");
        return 1;
    }

    u64 expected_size = total_gpu_devices == 6
                      ? shard_sizes[gpu_device_ordinal(device)]
                      : WEIGHTS_EXPECTED_SIZE;
    if (state->weight_size != expected_size)
        printk("WEIGHTS SIZE mismatch ordinal=%d devices=%d expected=%lx actual=%lx\n",
               gpu_device_ordinal(device), total_gpu_devices,
               expected_size, state->weight_size);
    if (state->weight_offset != WEIGHTS_EXPECTED_BASE ||
        state->weight_size != expected_size ||
        state->sincos_offset != SINCOS_EXPECTED_BASE ||
        state->sincos_size != SINCOS_EXPECTED_SIZE ||
        state->weight_offset > pci->bar[2].size ||
        state->weight_size > pci->bar[2].size - state->weight_offset ||
        state->sincos_offset > pci->bar[2].size ||
        state->sincos_size > pci->bar[2].size - state->sincos_offset) {
        return -1;
    }

    printk("WEIGHTS READY base=%lx size=%lx sincos=%lx/%lx\n",
           state->weight_offset, state->weight_size,
           state->sincos_offset, state->sincos_size);
    return 0;
}

u64 weights_base(GpuDevice *device)
{
    return states[gpu_device_ordinal(device)].weight_offset;
}

u64 weights_size(GpuDevice *device)
{
    return states[gpu_device_ordinal(device)].weight_size;
}

u64 sincos_base(GpuDevice *device)
{
    return states[gpu_device_ordinal(device)].sincos_offset;
}

u64 weights_reserved_end(GpuDevice *device)
{
    WeightState *state = &states[gpu_device_ordinal(device)];
    u64 weight_end = state->weight_offset + state->weight_size;
    u64 sincos_end = state->sincos_offset + state->sincos_size;
    return weight_end > sincos_end ? weight_end : sincos_end;
}
