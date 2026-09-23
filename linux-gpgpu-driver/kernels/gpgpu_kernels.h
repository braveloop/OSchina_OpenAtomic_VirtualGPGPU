#ifndef GPGPU_KERNELS_H
#define GPGPU_KERNELS_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const char *name;
    const unsigned char *data;
    const unsigned char *data_end;
} GpgpuKernelImage;

size_t gpgpuKernelCount(void);
size_t gpgpuKernelSize(const GpgpuKernelImage *image);
const GpgpuKernelImage *gpgpuKernelFind(const char *name);

#ifdef __cplusplus
}
#endif

#endif
