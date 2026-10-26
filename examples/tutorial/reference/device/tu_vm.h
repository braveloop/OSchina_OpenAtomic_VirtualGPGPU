#ifndef TU_VM_H
#define TU_VM_H

#include <stdbool.h>
#include <stdint.h>

#include "tu_device_abi.h"
#if TU_STAGE >= 26
#include "qemu/thread.h"
#endif
#if TU_HAS_LOCKED_VRAM
#include "tu_memory.h"
#endif

/* The card owns configurations under the BQL.  A dispatch copies one
 * snapshot before workers start; workers never read live MMIO registers. */
typedef struct TuVmConfig {
    uint64_t root;
    uint32_t generation;
    bool enabled;
} TuVmConfig;

typedef struct TuVmSnapshot {
    uint64_t root;
    uint32_t context;
    uint32_t generation;
    bool translated;
} TuVmSnapshot;

typedef struct TuVmFault {
    uint32_t va;
    uint32_t context;
    uint32_t access;
    uint32_t reason;
    bool valid;
} TuVmFault;

typedef struct TuVmCounts {
    /* Only successful, observed translated accesses count.  Raw accesses,
     * speculative decode, and faults leave both counters unchanged. */
    uint32_t hits;
    uint32_t misses;
} TuVmCounts;

#define TU_VM_TLB_ENTRIES 16U

typedef struct TuVmTlbEntry {
    uint32_t context;
    uint32_t generation;
    uint32_t vpn;
    uint32_t permissions;
    uint64_t physical_page;
    bool valid;
} TuVmTlbEntry;

typedef struct TuVmTlb {
    TuVmTlbEntry entries[TU_VM_TLB_ENTRIES];
} TuVmTlb;

#if TU_STAGE >= 26
#define TU_FAST_CACHE_ENTRIES 16U
typedef struct TuFastCacheEntry {
    uint64_t root, physical;
    uint32_t context, vm_generation, reset_generation;
    uint32_t va, bytes, access;
    bool valid;
} TuFastCacheEntry;

typedef struct TuFastCacheCounters {
    uint32_t hits, misses, invalidations, entries;
} TuFastCacheCounters;

typedef struct TuFastCache {
    QemuMutex lock;
    TuFastCacheEntry entries[TU_FAST_CACHE_ENTRIES];
    TuFastCacheCounters counters;
    uint32_t victim;
} TuFastCache;
#endif

/* Fault and count pointers may be null for a speculative candidate fetch.
 * observe=false must not change either counters or the worker's TLB. */
typedef struct TuVmRun {
    const uint8_t *vram;
    uint64_t vram_size;
#if TU_HAS_LOCKED_VRAM
    TuMemory *memory;
#endif
    const TuVmSnapshot *snapshot;
    TuVmTlb *tlb;
    TuVmFault *fault;
    TuVmCounts *counts;
#if TU_STAGE >= 26
    TuFastCache *fast_cache;
    uint32_t reset_generation;
#endif
#if TU_HAS_UNIT_22
    void *wait_opaque;
    bool (*wait_fault)(void *opaque, const TuVmFault *fault);
#endif
} TuVmRun;

bool tu_vm_capture(const TuVmConfig configs[TU_VM_MAX_CONTEXTS],
                   uint32_t flags, uint64_t vram_size,
                   TuVmSnapshot *out_snapshot, TuVmFault *fault);
bool tu_vm_translate(const TuVmRun *run, uint64_t va, uint32_t bytes,
                     uint32_t access, bool observe, uint64_t *out_physical);
void tu_vm_tlb_clear(TuVmTlb *tlb);
void tu_vm_tlb_invalidate(TuVmTlb *tlb, uint32_t context,
                          uint32_t first_vpn, uint32_t pages, bool all);
#if TU_STAGE >= 26
void tu_fast_cache_init(TuFastCache *cache);
void tu_fast_cache_destroy(TuFastCache *cache);
void tu_fast_cache_clear(TuFastCache *cache);
void tu_fast_cache_invalidate(TuFastCache *cache, uint32_t context,
                              uint32_t first_vpn, uint32_t pages, bool all);
void tu_fast_cache_read(TuFastCache *cache, TuFastCacheCounters *out);
bool tu_vm_fast_translate(TuVmRun *run, uint32_t va, uint32_t bytes,
                          uint32_t access, uint64_t *physical);
uint32_t tu_fast_cache_selftest(void);
#endif

#endif
