#include "gpgpu_kernels.h"

#include <stdint.h>
#define GPGPU_KERNEL_LIST(X) \
    X(argmax) X(broadcast_add) X(divergence) X(embedding_lookup) X(fmadd) \
    X(gemm) X(pv) X(pv_decode) X(qkt_decode) X(qkt_scale) X(rmsnorm) \
    X(rope) X(shuffle) X(silu) X(softmax) X(softmax16) X(softmax_decode) \
    X(vec_add) X(vexp) X(vmul)

#define DECLARE(name) \
    extern const unsigned char _binary_##name##_bin_start[]; \
    extern const unsigned char _binary_##name##_bin_end[];
GPGPU_KERNEL_LIST(DECLARE)
#undef DECLARE

#define IMAGE(name) \
    { #name, _binary_##name##_bin_start, _binary_##name##_bin_end },
static const GpgpuKernelImage kernels[] = {
    GPGPU_KERNEL_LIST(IMAGE)
};
#undef IMAGE

size_t gpgpuKernelCount(void)
{
    return sizeof(kernels) / sizeof(kernels[0]);
}

size_t gpgpuKernelSize(const GpgpuKernelImage *image)
{
    if (!image || !image->data || !image->data_end ||
        (uintptr_t)image->data_end <= (uintptr_t)image->data) {
        return 0;
    }
    return (size_t)((uintptr_t)image->data_end - (uintptr_t)image->data);
}

const GpgpuKernelImage *gpgpuKernelFind(const char *name)
{
    if (!name) {
        return NULL;
    }
    for (size_t index = 0; index < gpgpuKernelCount(); ++index) {
        const char *left = kernels[index].name;
        const char *right = name;
        while (*left && *left == *right) {
            ++left;
            ++right;
        }
        if (*left == *right) {
            return &kernels[index];
        }
    }
    return NULL;
}
