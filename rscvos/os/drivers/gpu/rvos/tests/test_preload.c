#include <rvos/os.h>
#include <rvos/gpgpu.h>
#include <rvos/weights.h>

extern const u8 _binary_memcpy_dev_bin_start[];
extern const u8 _binary_memcpy_dev_bin_end[];

typedef struct {
    u32 source;
    u32 destination;
    u32 words;
} MemcpyDevArgs;

static u32 copy_sample(u32 device, u32 source)
{
    const u64 kernel_offset = 0x18000;
    const u64 args_offset = 0x19000;
    const u64 destination = 0x1a000;
    const u32 grid[3] = { 1, 1, 1 };
    const u32 block[3] = { 32, 1, 1 };
    MemcpyDevArgs args = { source, destination, 1 };
    u32 result = 0;

    gpu_upload(gpu_device_get(device), args_offset, &args, sizeof(args));
    if (gpu_launch(gpu_device_get(device), kernel_offset, args_offset, grid, block, 0) != 0 ||
        gpu_wait_done(gpu_device_get(device), GPU_TIMEOUT_SPINS) != 0) {
        panic("preload sample copy failed");
    }
    gpu_download(gpu_device_get(device), &result, destination, sizeof(result));
    return result;
}

void test_preloaded_resources(void)
{
    const u64 kernel_offset = 0x18000;
    size_t kernel_size = (size_t)_binary_memcpy_dev_bin_end
                       - (size_t)_binary_memcpy_dev_bin_start;
    const u32 weight_offsets[4] = {
        0, 544538624, 1976127488, 1976131072
    };
    const u32 weight_expected[4] = {
        0xbca70000, 0x3dbc0000, 0x40f20000, 0xbca70000
    };
    const u32 sincos_offsets[4] = { 0, 4, 256, 260 };
    const u32 sincos_expected[4] = {
        0x3f800000, 0x00000000, 0x3f0a5140, 0x3f576aa4
    };

    gpu_upload(gpu_device_get(0), kernel_offset, _binary_memcpy_dev_bin_start, kernel_size);
    if (gpu_device_count() == 6) {
        gpu_upload(gpu_device_get(5), kernel_offset,
                   _binary_memcpy_dev_bin_start, kernel_size);
    }

    for (int index = 0; index < 4; index++) {
        u32 device = gpu_device_count() == 6 && index >= 2 ? 5 : 0;
        u32 offset = weight_offsets[index];
        if (device == 5) {
            offset -= 1737529344U;
        }
        u32 value = copy_sample(device,
            (u32)(weights_base(gpu_device_get(device)) + offset));
        if (value != weight_expected[index]) {
            printk("WEIGHT sample=%d want=%x got=%x\n",
                   index, weight_expected[index], value);
            panic("preloaded weight mismatch");
        }
    }

    for (int index = 0; index < 4; index++) {
        u32 value = copy_sample(0,
            (u32)(sincos_base(gpu_device_get(0)) + sincos_offsets[index]));
        if (value != sincos_expected[index]) {
            printk("SINCOS sample=%d want=%x got=%x\n",
                   index, sincos_expected[index], value);
            panic("preloaded sincos mismatch");
        }
    }

    printk("PRELOAD SAMPLES PASS weights=4 sincos=4\n");
}
