#ifndef TU_VM_H
#define TU_VM_H

#include <stdbool.h>
#include <stdint.h>

#include "tu_device_abi.h"
#include "tu_memory.h"

/* A dispatch retains this configuration instead of rereading live MMIO. */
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

/* observe=false is a speculative access: no first fault or counters. */
typedef struct TuVmRun {
    const uint8_t *vram;
    uint64_t vram_size;
    TuMemory *memory;
    const TuVmSnapshot *snapshot;
    TuVmTlb *tlb;
    TuVmFault *fault;
    TuVmCounts *counts;
    void *wait_opaque;
    bool (*wait_fault)(void *opaque, const TuVmFault *fault);
} TuVmRun;

bool tu_vm_capture(const TuVmConfig configs[TU_VM_MAX_CONTEXTS],
                   uint32_t flags, uint64_t vram_size,
                   TuVmSnapshot *out_snapshot, TuVmFault *fault);
bool tu_vm_translate(const TuVmRun *run, uint64_t va, uint32_t bytes,
                     uint32_t access, bool observe, uint64_t *out_physical);
void tu_vm_tlb_clear(TuVmTlb *tlb);
void tu_vm_tlb_invalidate(TuVmTlb *tlb, uint32_t context,
                          uint32_t first_vpn, uint32_t pages, bool all);

#endif
