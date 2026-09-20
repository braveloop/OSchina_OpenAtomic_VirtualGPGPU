#include <rvos/os.h>
#include <rvos/gpgpu.h>
#include <rvos/gpu_kernels.h>

typedef struct {
    u32 a;
    u32 b;
    u32 c;
    u32 rows;
    u32 inner;
    u32 columns;
} GemmArgs;

void test_gemm(void)
{
    const u64 kernel_offset = 0x10000;
    const u64 args_offset = 0x11000;
    const u64 a_offset = 0x12000;
    const u64 b_offset = 0x13000;
    const u64 c_offset = 0x14000;
    const u32 grid[3] = { 1, 1, 1 };
    const u32 block[3] = { 32, 1, 1 };
    const u32 a[4] = {
        0x3f800000, 0x40000000,
        0x40400000, 0x40800000
    };
    const u32 b[4] = {
        0x40a00000, 0x40c00000,
        0x40e00000, 0x41000000
    };
    const u32 expected[4] = {
        0x41980000, 0x41b00000,
        0x422c0000, 0x42480000
    };
    u32 c[4] = { 0, 0, 0, 0 };
    GemmArgs args = {
        a_offset, b_offset, c_offset, 2, 2, 2
    };
    const GpuKernelBlob *kernel = gpu_kernel_blob(GPU_KERNEL_GEMM);
    size_t kernel_size = (size_t)kernel->end - (size_t)kernel->start;

    gpu_upload(gpu_device_get(0), kernel_offset, kernel->start, kernel_size);
    gpu_upload(gpu_device_get(0), a_offset, a, sizeof(a));
    gpu_upload(gpu_device_get(0), b_offset, b, sizeof(b));
    gpu_upload(gpu_device_get(0), c_offset, c, sizeof(c));
    gpu_upload(gpu_device_get(0), args_offset, &args, sizeof(args));

    if (gpu_launch(gpu_device_get(0), kernel_offset, args_offset, grid, block, 0) != 0 ||
        gpu_wait_done(gpu_device_get(0), GPU_TIMEOUT_SPINS) != 0) {
        panic("gemm launch failed");
    }

    gpu_download(gpu_device_get(0), c, c_offset, sizeof(c));
    for (int index = 0; index < 4; index++) {
        if (c[index] != expected[index]) {
            printk("GEMM fail index=%d want=%x got=%x\n",
                   index, expected[index], c[index]);
            panic("gemm result mismatch");
        }
    }
    printk("GEMM PASS shape=2x2x2 bits=%x,%x,%x,%x\n",
           c[0], c[1], c[2], c[3]);
}
