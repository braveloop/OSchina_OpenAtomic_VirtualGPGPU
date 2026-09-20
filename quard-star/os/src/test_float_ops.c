#include <rvos/os.h>
#include <rvos/gpgpu.h>
#include <rvos/gpu_kernels.h>

#define FLOAT_COUNT 32

typedef struct {
    u32 a;
    u32 b;
    u32 c;
} FmaddArgs;

typedef struct {
    u32 a;
    u32 b;
    u32 c;
    u32 count;
} VmulArgs;

static void upload_kernel(GpuKernelId id, u64 offset)
{
    const GpuKernelBlob *blob = gpu_kernel_blob(id);
    gpu_upload(gpu_device_get(0), offset, blob->start,
               (size_t)blob->end - (size_t)blob->start);
}

void test_float_ops(void)
{
    const u32 grid[3] = { 1, 1, 1 };
    const u32 block[3] = { FLOAT_COUNT, 1, 1 };
    u32 a[FLOAT_COUNT];
    u32 b[FLOAT_COUNT];
    u32 c[FLOAT_COUNT];

    for (int index = 0; index < FLOAT_COUNT; index++) {
        a[index] = 0x3fc00000;
        b[index] = 0x40000000;
        c[index] = 0x3f000000;
    }

    upload_kernel(GPU_KERNEL_FMADD, 0x6000);
    gpu_upload(gpu_device_get(0), 0x8000, a, sizeof(a));
    gpu_upload(gpu_device_get(0), 0x9000, b, sizeof(b));
    gpu_upload(gpu_device_get(0), 0xa000, c, sizeof(c));
    FmaddArgs fmadd_args = { 0x8000, 0x9000, 0xa000 };
    gpu_upload(gpu_device_get(0), 0x7000, &fmadd_args, sizeof(fmadd_args));
    if (gpu_launch(gpu_device_get(0), 0x6000, 0x7000, grid, block, 0) != 0 ||
        gpu_wait_done(gpu_device_get(0), GPU_TIMEOUT_SPINS) != 0) {
        panic("fmadd launch failed");
    }
    gpu_download(gpu_device_get(0), c, 0xa000, sizeof(c));
    for (int index = 0; index < FLOAT_COUNT; index++) {
        if (c[index] != 0x40600000) {
            panic("fmadd result mismatch");
        }
    }
    printk("FMADD PASS elements=%d bits=%x\n",
           FLOAT_COUNT, 0x40600000);

    for (int index = 0; index < FLOAT_COUNT; index++) {
        a[index] = 0x40000000;
        b[index] = 0x40400000;
        c[index] = 0;
    }

    upload_kernel(GPU_KERNEL_VMUL, 0xb000);
    gpu_upload(gpu_device_get(0), 0xd000, a, sizeof(a));
    gpu_upload(gpu_device_get(0), 0xe000, b, sizeof(b));
    gpu_upload(gpu_device_get(0), 0xf000, c, sizeof(c));
    VmulArgs vmul_args = { 0xd000, 0xe000, 0xf000, FLOAT_COUNT };
    gpu_upload(gpu_device_get(0), 0xc000, &vmul_args, sizeof(vmul_args));
    if (gpu_launch(gpu_device_get(0), 0xb000, 0xc000, grid, block, 0) != 0 ||
        gpu_wait_done(gpu_device_get(0), GPU_TIMEOUT_SPINS) != 0) {
        panic("vmul launch failed");
    }
    gpu_download(gpu_device_get(0), c, 0xf000, sizeof(c));
    for (int index = 0; index < FLOAT_COUNT; index++) {
        if (c[index] != 0x40c00000) {
            panic("vmul result mismatch");
        }
    }
    printk("VMUL PASS elements=%d bits=%x\n",
           FLOAT_COUNT, 0x40c00000);
}
