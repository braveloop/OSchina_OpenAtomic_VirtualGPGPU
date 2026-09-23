#include "gpgpu_kernels.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *const kernel_names[] = {
    "argmax", "broadcast_add", "divergence", "embedding_lookup", "fmadd",
    "gemm", "pv", "pv_decode", "qkt_decode", "qkt_scale", "rmsnorm",
    "rope", "shuffle", "silu", "softmax", "softmax16", "softmax_decode",
    "vec_add", "vexp", "vmul",
};

static int compare_image(const char *name)
{
    char path[256];
    const GpgpuKernelImage *image = gpgpuKernelFind(name);
    const size_t image_size = gpgpuKernelSize(image);
    if (!image || !image->data || image_size == 0) {
        fprintf(stderr, "registry lookup failed: %s\n", name);
        return -1;
    }
    snprintf(path, sizeof(path), "../../kernels/%s.bin", name);
    FILE *file = fopen(path, "rb");
    if (!file) {
        perror(path);
        return -1;
    }
    if (fseek(file, 0, SEEK_END) != 0) {
        fclose(file);
        return -1;
    }
    long length = ftell(file);
    if (length <= 0 || (size_t)length != image_size) {
        fprintf(stderr, "registry size mismatch: %s registry=%zu file=%ld\n",
                name, image_size, length);
        fclose(file);
        return -1;
    }
    rewind(file);
    uint8_t *bytes = malloc(image_size);
    if (!bytes || fread(bytes, 1, image_size, file) != image_size) {
        free(bytes);
        fclose(file);
        return -1;
    }
    fclose(file);
    int result = memcmp(bytes, image->data, image_size);
    free(bytes);
    if (result != 0) {
        fprintf(stderr, "registry bytes differ: %s\n", name);
        return -1;
    }
    printf("GPGPU_KERNEL_REGISTRY_PASS name=%s bytes=%zu\n", name,
           image_size);
    return 0;
}

int main(void)
{
    const size_t expected = sizeof(kernel_names) / sizeof(kernel_names[0]);
    if (gpgpuKernelCount() != expected || gpgpuKernelFind(NULL) != NULL ||
        gpgpuKernelFind("not-a-kernel") != NULL) {
        fprintf(stderr, "registry count/miss contract failed: got=%zu want=%zu\n",
                gpgpuKernelCount(), expected);
        return 1;
    }
    for (size_t index = 0; index < expected; ++index) {
        if (compare_image(kernel_names[index]) != 0) {
            return 1;
        }
    }
    printf("GPGPU_KERNEL_REGISTRY_ALL_PASS count=%zu\n", expected);
    return 0;
}
