#ifndef TOS_VRAM_H
#define TOS_VRAM_H

#include <timeros/types.h>

#define VRAM_CTRL_SIZE (16ULL * 1024 * 1024)
#define VRAM_DEV_ALIGN (64ULL * 1024)
#define VRAM_ALLOC_FAIL ((u64)-1)

int vram_init(u64 vram_size, u64 zone_b_start);
u64 vram_alloc_ctrl(size_t size);
u64 vram_alloc_ctrl_aligned(size_t size, u64 alignment);
u64 vram_alloc(size_t size);
int vram_free(u64 offset, size_t size);
void vram_selftest(void);

#endif
