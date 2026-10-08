#include "qemu/osdep.h"

#include "tu_vm.h"

/* This module is intentionally incomplete in the development profile.
 * VM commands cannot report success until the translation and permission
 * checks are supplied by the corresponding chapter. */
bool tu_vm_capture(const TuVmConfig configs[TU_VM_MAX_CONTEXTS],
                   uint32_t flags, uint64_t vram_size,
                   TuVmSnapshot *out_snapshot, TuVmFault *fault)
{
    (void)configs;
    (void)flags;
    (void)vram_size;
    (void)out_snapshot;
    (void)fault;
    return false;
}

bool tu_vm_translate(const TuVmRun *run, uint64_t va, uint32_t bytes,
                     uint32_t access, bool observe, uint64_t *out_physical)
{
    (void)run;
    (void)va;
    (void)bytes;
    (void)access;
    (void)observe;
    (void)out_physical;
    return false;
}

void tu_vm_tlb_clear(TuVmTlb *tlb)
{
    if (tlb)
        memset(tlb, 0, sizeof(*tlb));
}

void tu_vm_tlb_invalidate(TuVmTlb *tlb, uint32_t context,
                          uint32_t first_vpn, uint32_t pages, bool all)
{
    (void)context;
    (void)first_vpn;
    (void)pages;
    (void)all;
    tu_vm_tlb_clear(tlb); /* TODO: preserve unrelated entries. */
}
