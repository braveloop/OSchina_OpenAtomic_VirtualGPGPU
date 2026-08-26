#ifndef TOS_GPUVA_H
#define TOS_GPUVA_H

#include <timeros/gpgpu_uapi.h>

#define TGPU_MAX_VMAS 256U

typedef struct TgpuVma {
    bool active;
    int left;
    int right;
    u32 priority;
    u32 reservation;
    u32 memory;
    u32 permissions;
    u64 start;
    u64 end;
    u64 max_end;
    u64 physical;
} TgpuVma;

typedef struct TgpuVaSpace {
    int root;
    u32 node_count;
    u32 priority_seed;
    u64 split_count;
    u64 merge_count;
    TgpuVma nodes[TGPU_MAX_VMAS];
} TgpuVaSpace;

void gpuva_init(TgpuVaSpace *space);
int gpuva_reserve(TgpuVaSpace *space, u64 *address, u64 size,
                  u64 alignment, u32 reservation, bool fixed);
int gpuva_release(TgpuVaSpace *space, u32 reservation);
int gpuva_map(TgpuVaSpace *space, u64 address, u64 size, u32 memory,
              u64 physical, u32 permissions);
int gpuva_unmap(TgpuVaSpace *space, u64 address, u64 size);
int gpuva_protect(TgpuVaSpace *space, u64 address, u64 size,
                  u32 permissions);
const TgpuVma *gpuva_lookup(const TgpuVaSpace *space, u64 address);
bool gpuva_validate(const TgpuVaSpace *space);
u32 gpuva_memory_refs(const TgpuVaSpace *space, u32 memory);
void gpuva_selftest(void);

#endif
