#include "qemu/osdep.h"
#include "qemu/bswap.h"

#include "../../../shared/gpgpu_abi.h"
#include "tu_vm.h"

#define TU_VM_PAGE_SIZE (1ULL << TU_VM_PAGE_SHIFT)
#define TU_VM_PTE_PERMISSIONS (TU_VM_PTE_R | TU_VM_PTE_W | TU_VM_PTE_X)

static uint32_t tu_vm_required_pte(uint32_t access)
{
    uint32_t required = 0;

    if (access & TU_VM_ACCESS_R)
        required |= TU_VM_PTE_R;
    if (access & TU_VM_ACCESS_W)
        required |= TU_VM_PTE_W;
    if (access & TU_VM_ACCESS_X)
        required |= TU_VM_PTE_X;
    return required;
}

static void tu_vm_record_fault(TuVmFault *fault, uint32_t context,
                               uint64_t va, uint32_t access,
                               uint32_t reason, bool observe)
{
    if (observe && fault && !fault->valid) {
        fault->valid = true;
        fault->va = (uint32_t)va;
        fault->context = context;
        fault->access = access;
        fault->reason = reason;
    }
}

static bool tu_vm_region(uint64_t offset, uint64_t bytes, uint64_t size)
{
    return offset <= size && bytes <= size - offset;
}

bool tu_vm_capture(const TuVmConfig configs[TU_VM_MAX_CONTEXTS],
                   uint32_t flags, uint64_t vram_size,
                   TuVmSnapshot *out_snapshot, TuVmFault *fault)
{
    TuVmSnapshot candidate = { 0 };
    uint32_t context;
    const TuVmConfig *config;

    if (!out_snapshot)
        return false;
    if (flags == 0) {
        *out_snapshot = candidate;
        return true;
    }
    context = flags & 0xffU;
    if (!(flags & GPGPU_CMD_FLAG_VM) ||
        (flags & ~(GPGPU_CMD_FLAG_VM | 0xffU)) ||
        context >= TU_VM_MAX_CONTEXTS) {
        tu_vm_record_fault(fault, context, 0, 0, TU_VM_REASON_RANGE, true);
        return false;
    }
    config = &configs[context];
    if (!config->enabled || !config->generation ||
        (config->root & (TU_VM_TABLE_ALIGN - 1U)) ||
        !tu_vm_region(config->root, TU_VM_TABLE_ALIGN, vram_size)) {
        tu_vm_record_fault(fault, context, 0, 0, TU_VM_REASON_BAD_PTE, true);
        return false;
    }
    candidate.root = config->root;
    candidate.context = context;
    candidate.generation = config->generation;
    candidate.translated = true;
    *out_snapshot = candidate;
    return true;
}

static bool tu_vm_walk(const TuVmRun *run, uint32_t va,
                       uint64_t *physical_page, uint32_t *permissions,
                       uint32_t *reason)
{
    const uint64_t l1_at = run->snapshot->root +
                           ((uint64_t)(va >> 24) * sizeof(uint64_t));
    uint64_t l1, l2_base, l2_at, l2, page;

    if (!tu_vm_region(run->snapshot->root, TU_VM_TABLE_ALIGN,
                      run->vram_size) ||
        !tu_vm_region(l1_at, sizeof(uint64_t), run->vram_size)) {
        *reason = TU_VM_REASON_BAD_PTE;
        return false;
    }
    if (!tu_memory_load64(run->memory, l1_at, &l1)) {
        *reason = TU_VM_REASON_BAD_PTE;
        return false;
    }
    if (!(l1 & TU_VM_PTE_VALID)) {
        *reason = TU_VM_REASON_MISSING;
        return false;
    }
    if ((l1 & ~(TU_VM_L1_OFFSET_MASK | TU_VM_PTE_VALID)) ||
        (l1 & TU_VM_PTE_LEAF)) {
        *reason = TU_VM_REASON_BAD_PTE;
        return false;
    }
    l2_base = l1 & TU_VM_L1_OFFSET_MASK;
    l2_at = l2_base + (((uint64_t)va >> TU_VM_PAGE_SHIFT) &
                        (TU_VM_TABLE_ENTRIES - 1U)) * sizeof(uint64_t);
    if ((l2_base & (TU_VM_TABLE_ALIGN - 1U)) ||
        !tu_vm_region(l2_base, TU_VM_TABLE_ALIGN, run->vram_size) ||
        !tu_vm_region(l2_at, sizeof(uint64_t), run->vram_size)) {
        *reason = TU_VM_REASON_BAD_PTE;
        return false;
    }
    if (!tu_memory_load64(run->memory, l2_at, &l2)) {
        *reason = TU_VM_REASON_BAD_PTE;
        return false;
    }
    if (!(l2 & TU_VM_PTE_VALID)) {
        *reason = (l2 & TU_VM_PTE_MANAGED) ? TU_VM_REASON_MANAGED :
                                              TU_VM_REASON_MISSING;
        return false;
    }
    if (!(l2 & TU_VM_PTE_LEAF) ||
        (l2 & ~(TU_VM_L2_OFFSET_MASK | TU_VM_PTE_VALID |
                TU_VM_PTE_PERMISSIONS | TU_VM_PTE_LEAF))) {
        *reason = TU_VM_REASON_BAD_PTE;
        return false;
    }
    page = l2 & TU_VM_L2_OFFSET_MASK;
    if (!tu_vm_region(page, TU_VM_PAGE_SIZE, run->vram_size)) {
        *reason = TU_VM_REASON_RANGE;
        return false;
    }
    *physical_page = page;
    *permissions = l2 & TU_VM_PTE_PERMISSIONS;
    return true;
}

bool tu_vm_translate(const TuVmRun *run, uint64_t va, uint32_t bytes,
                     uint32_t access, bool observe, uint64_t *out_physical)
{
    const TuVmSnapshot *snapshot;
    uint32_t vpn, permissions, required, reason = TU_VM_REASON_RANGE;
    uint64_t page, physical;
    TuVmTlbEntry *entry = NULL;
    bool hit = false;

    if (!run || !run->snapshot || !run->vram || !run->memory ||
        !out_physical)
        return false;
    snapshot = run->snapshot;
    if (!bytes || !access ||
        (access & ~(TU_VM_ACCESS_R | TU_VM_ACCESS_W | TU_VM_ACCESS_X))) {
        tu_vm_record_fault(run->fault, snapshot->context, va, access,
                           TU_VM_REASON_RANGE,
                           observe && snapshot->translated);
        return false;
    }
    if (!snapshot->translated) {
        if (!tu_vm_region(va, bytes, run->vram_size))
            return false;
        *out_physical = va;
        return true;
    }
    if (va < TU_VM_PAGE_SIZE || va > UINT32_MAX ||
        bytes > TU_VM_PAGE_SIZE - (va & (TU_VM_PAGE_SIZE - 1U))) {
        tu_vm_record_fault(run->fault, snapshot->context, va, access,
                           TU_VM_REASON_RANGE, observe);
        return false;
    }
    vpn = va >> TU_VM_PAGE_SHIFT;
    if (run->tlb) {
        entry = &run->tlb->entries[vpn & (TU_VM_TLB_ENTRIES - 1U)];
        hit = entry->valid && entry->context == snapshot->context &&
              entry->generation == snapshot->generation &&
              entry->vpn == vpn;
    }
    if (hit) {
        page = entry->physical_page;
        permissions = entry->permissions;
    } else if (!tu_vm_walk(run, (uint32_t)va, &page, &permissions,
                           &reason)) {
        tu_vm_record_fault(run->fault, snapshot->context, va, access,
                           reason, observe);
        return false;
    }
    required = tu_vm_required_pte(access);
    if ((permissions & required) != required) {
        tu_vm_record_fault(run->fault, snapshot->context, va, access,
                           TU_VM_REASON_PERMISSION, observe);
        return false;
    }
    physical = page + (va & (TU_VM_PAGE_SIZE - 1U));
    if (!tu_vm_region(physical, bytes, run->vram_size)) {
        tu_vm_record_fault(run->fault, snapshot->context, va, access,
                           TU_VM_REASON_RANGE, observe);
        return false;
    }
    if (observe) {
        if (run->counts) {
            uint32_t *counter = hit ? &run->counts->hits :
                                      &run->counts->misses;

            if (*counter != UINT32_MAX)
                ++*counter;
        }
        if (!hit && entry) {
            *entry = (TuVmTlbEntry) {
                .context = snapshot->context,
                .generation = snapshot->generation,
                .vpn = vpn,
                .permissions = permissions,
                .physical_page = page,
                .valid = true,
            };
        }
    }
    *out_physical = physical;
    return true;
}

void tu_vm_tlb_clear(TuVmTlb *tlb)
{
    if (tlb)
        memset(tlb, 0, sizeof(*tlb));
}

void tu_vm_tlb_invalidate(TuVmTlb *tlb, uint32_t context,
                          uint32_t first_vpn, uint32_t pages, bool all)
{
    if (!tlb)
        return;
    for (uint32_t i = 0; i < TU_VM_TLB_ENTRIES; ++i) {
        TuVmTlbEntry *entry = &tlb->entries[i];

        if (entry->valid && entry->context == context &&
            (all || (entry->vpn >= first_vpn &&
                     (uint64_t)entry->vpn - first_vpn < pages)))
            entry->valid = false;
    }
}
