#include "gpgpu_kernels.h"

static const char *const kernel_names[] = {
    "argmax", "broadcast_add", "divergence", "embedding_lookup", "fmadd",
    "gemm", "pv", "pv_decode", "qkt_decode", "qkt_scale", "rmsnorm",
    "rope", "shuffle", "silu", "softmax", "softmax16", "softmax_decode",
    "vec_add", "vexp", "vmul",
};

static void linux_exit(long status)
{
    register long a0 __asm__("a0") = status;
    register long a7 __asm__("a7") = 93;
    __asm__ volatile("ecall" : : "r"(a0), "r"(a7) : "memory");
    __builtin_unreachable();
}

void _start(void)
{
    const size_t expected = sizeof(kernel_names) / sizeof(kernel_names[0]);
    if (gpgpuKernelCount() != expected || gpgpuKernelFind(0) != 0 ||
        gpgpuKernelFind("not-a-kernel") != 0) {
        linux_exit(1);
    }
    for (size_t index = 0; index < expected; ++index) {
        const GpgpuKernelImage *image = gpgpuKernelFind(kernel_names[index]);
        if (!image || gpgpuKernelSize(image) == 0) {
            linux_exit(2);
        }
    }
    linux_exit(0);
}
