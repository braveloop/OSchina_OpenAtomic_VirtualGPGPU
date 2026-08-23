#include <timeros/os.h>
#include <timeros/gpu_kernels.h>

#define GPU_KERNEL_LIST(KERNEL) \
    KERNEL(argmax) \
    KERNEL(broadcast_add) \
    KERNEL(divergence) \
    KERNEL(embedding_lookup) \
    KERNEL(fmadd) \
    KERNEL(gemm) \
    KERNEL(pv) \
    KERNEL(pv_decode) \
    KERNEL(qkt_decode) \
    KERNEL(qkt_scale) \
    KERNEL(rmsnorm) \
    KERNEL(rope) \
    KERNEL(shuffle) \
    KERNEL(silu) \
    KERNEL(softmax) \
    KERNEL(softmax16) \
    KERNEL(softmax_decode) \
    KERNEL(vec_add) \
    KERNEL(vexp) \
    KERNEL(vmul) \
    KERNEL(memcpy_dev)

#define DECLARE_KERNEL(name) \
    extern const u8 _binary_##name##_bin_start[]; \
    extern const u8 _binary_##name##_bin_end[];
GPU_KERNEL_LIST(DECLARE_KERNEL)
#undef DECLARE_KERNEL

#define KERNEL_ENTRY(name) { \
    #name, _binary_##name##_bin_start, _binary_##name##_bin_end \
},
static const GpuKernelBlob kernels[] = {
    GPU_KERNEL_LIST(KERNEL_ENTRY)
};
#undef KERNEL_ENTRY

const GpuKernelBlob *gpu_kernel_blob(GpuKernelId id)
{
    if (id < 0 || id >= GPU_KERNEL_COUNT) {
        return NULL;
    }
    return &kernels[id];
}

void gpu_kernel_table_selftest(void)
{
    if (sizeof(kernels) / sizeof(kernels[0]) != GPU_KERNEL_COUNT) {
        panic("GPU kernel table count mismatch");
    }

    const GpuKernelBlob *vec_add = gpu_kernel_blob(GPU_KERNEL_VEC_ADD);
    size_t vec_add_size = (size_t)vec_add->end - (size_t)vec_add->start;
    if (vec_add_size != 56) {
        panic("GPU vec_add blob size mismatch");
    }

    printk("GPU KERNEL TABLE PASS count=%d vec_add=%d\n",
           GPU_KERNEL_COUNT, (int)vec_add_size);
}
