#include <timeros/os.h>
#include <timeros/pci.h>
#include <timeros/mmio.h>
#include <timeros/gpgpu_abi.h>
#include <timeros/weights.h>

static u64 weight_offset;
static u64 weight_size;
static u64 sincos_offset;
static u64 sincos_size;

int weights_init(void)
{
    u64 control = g_gpu.bar[0].addr;
    weight_offset =
        (u64)mmio_read32(control + GPGPU_REG_PRELOAD_BASE_LO) |
        (u64)mmio_read32(control + GPGPU_REG_PRELOAD_BASE_HI) << 32;
    weight_size =
        (u64)mmio_read32(control + GPGPU_REG_PRELOAD_SIZE_LO) |
        (u64)mmio_read32(control + GPGPU_REG_PRELOAD_SIZE_HI) << 32;
    sincos_offset = mmio_read32(control + GPGPU_REG_SINCOS_BASE_LO);
    sincos_size = mmio_read32(control + GPGPU_REG_SINCOS_SIZE_LO);

    if (!weight_size && !sincos_size) {
        printk("WEIGHTS NOT PRELOADED\n");
        return 1;
    }

    if (weight_offset != WEIGHTS_EXPECTED_BASE ||
        weight_size != WEIGHTS_EXPECTED_SIZE ||
        sincos_offset != SINCOS_EXPECTED_BASE ||
        sincos_size != SINCOS_EXPECTED_SIZE ||
        weight_offset > g_gpu.bar[2].size ||
        weight_size > g_gpu.bar[2].size - weight_offset ||
        sincos_offset > g_gpu.bar[2].size ||
        sincos_size > g_gpu.bar[2].size - sincos_offset) {
        return -1;
    }

    printk("WEIGHTS READY base=%lx size=%lx sincos=%lx/%lx\n",
           weight_offset, weight_size, sincos_offset, sincos_size);
    return 0;
}

u64 weights_base(void)
{
    return weight_offset;
}

u64 sincos_base(void)
{
    return sincos_offset;
}

u64 weights_reserved_end(void)
{
    u64 weight_end = weight_offset + weight_size;
    u64 sincos_end = sincos_offset + sincos_size;
    return weight_end > sincos_end ? weight_end : sincos_end;
}
