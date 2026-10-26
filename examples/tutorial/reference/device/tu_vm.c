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
#if TU_HAS_LOCKED_VRAM
    if (!tu_memory_load64(run->memory, l1_at, &l1)) {
        *reason = TU_VM_REASON_BAD_PTE;
        return false;
    }
#else
    l1 = ldq_le_p(run->vram + l1_at);
#endif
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
#if TU_HAS_LOCKED_VRAM
    if (!tu_memory_load64(run->memory, l2_at, &l2)) {
        *reason = TU_VM_REASON_BAD_PTE;
        return false;
    }
#else
    l2 = ldq_le_p(run->vram + l2_at);
#endif
    if (!(l2 & TU_VM_PTE_VALID)) {
#if TU_HAS_UNIT_19
        *reason = (l2 & TU_VM_PTE_MANAGED) ? TU_VM_REASON_MANAGED :
                                                  TU_VM_REASON_MISSING;
#else
        *reason = TU_VM_REASON_MISSING;
#endif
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

    if (!run || !run->snapshot || !run->vram || !out_physical)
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
        if (!tu_vm_region(va, bytes, run->vram_size)) {
            return false;
        }
        *out_physical = va;
        return true;
    }
    if (va < TU_VM_PAGE_SIZE || va > UINT32_MAX ||
        bytes > TU_VM_PAGE_SIZE -
                                (va & (TU_VM_PAGE_SIZE - 1U))) {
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

#if TU_STAGE >= 26
static void tu_fast_count(uint32_t *value)
{
    if (*value != UINT32_MAX)
        ++*value;
}

void tu_fast_cache_init(TuFastCache *cache)
{
    memset(cache, 0, sizeof(*cache));
    qemu_mutex_init(&cache->lock);
}

void tu_fast_cache_destroy(TuFastCache *cache)
{
    tu_fast_cache_clear(cache);
    qemu_mutex_destroy(&cache->lock);
}

void tu_fast_cache_clear(TuFastCache *cache)
{
    qemu_mutex_lock(&cache->lock);
    memset(cache->entries, 0, sizeof(cache->entries));
    memset(&cache->counters, 0, sizeof(cache->counters));
    cache->victim = 0;
    qemu_mutex_unlock(&cache->lock);
}

void tu_fast_cache_invalidate(TuFastCache *cache, uint32_t context,
                              uint32_t first_vpn, uint32_t pages, bool all)
{
    qemu_mutex_lock(&cache->lock);
    for (uint32_t i = 0; i < TU_FAST_CACHE_ENTRIES; ++i) {
        TuFastCacheEntry *entry = &cache->entries[i];
        uint32_t vpn = entry->va >> TU_VM_PAGE_SHIFT;

        if (entry->valid && entry->context == context &&
            (all || (vpn >= first_vpn && (uint64_t)vpn - first_vpn < pages))) {
            entry->valid = false;
            --cache->counters.entries;
            tu_fast_count(&cache->counters.invalidations);
        }
    }
    qemu_mutex_unlock(&cache->lock);
}

void tu_fast_cache_read(TuFastCache *cache, TuFastCacheCounters *out)
{
    qemu_mutex_lock(&cache->lock);
    *out = cache->counters;
    qemu_mutex_unlock(&cache->lock);
}

bool tu_vm_fast_translate(TuVmRun *run, uint32_t va, uint32_t bytes,
                          uint32_t access, uint64_t *physical)
{
    TuFastCache *cache = run->fast_cache;
    const TuVmSnapshot *snapshot = run->snapshot;
    uint64_t translated;

    if (!cache || !snapshot || !snapshot->translated || !bytes || !access ||
        (access & ~(TU_VM_ACCESS_R | TU_VM_ACCESS_W | TU_VM_ACCESS_X)))
        return tu_vm_translate(run, va, bytes, access, true, physical);
    qemu_mutex_lock(&cache->lock);
    for (uint32_t i = 0; i < TU_FAST_CACHE_ENTRIES; ++i) {
        const TuFastCacheEntry *entry = &cache->entries[i];

        if (entry->valid && entry->context == snapshot->context &&
            entry->root == snapshot->root &&
            entry->vm_generation == snapshot->generation &&
            entry->reset_generation == run->reset_generation &&
            va >= entry->va && bytes <= entry->bytes &&
            (uint64_t)va - entry->va <= entry->bytes - bytes &&
            (access & entry->access) == access) {
            *physical = entry->physical + (va - entry->va);
            tu_fast_count(&cache->counters.hits);
            qemu_mutex_unlock(&cache->lock);
            return true;
        }
    }
    tu_fast_count(&cache->counters.misses);
    qemu_mutex_unlock(&cache->lock);

    if (!tu_vm_translate(run, va, bytes, access, true, &translated))
        return false;
    qemu_mutex_lock(&cache->lock);
    TuFastCacheEntry *entry = &cache->entries[cache->victim];
    if (!entry->valid)
        ++cache->counters.entries;
    *entry = (TuFastCacheEntry){.root = snapshot->root,
                                .physical = translated,
                                .context = snapshot->context,
                                .vm_generation = snapshot->generation,
                                .reset_generation = run->reset_generation,
                                .va = va, .bytes = bytes, .access = access,
                                .valid = true};
    cache->victim = (cache->victim + 1U) % TU_FAST_CACHE_ENTRIES;
    qemu_mutex_unlock(&cache->lock);
    *physical = translated;
    return true;
}

/* A deterministic device-side contract probe uses the same locked memory and
 * translation functions as workers, with private synthetic page tables. */
uint32_t tu_fast_cache_selftest(void)
{
    const uint64_t size = 3U * 1024U * 1024U;
    uint8_t *vram = g_malloc0(size);
    TuMemory memory;
    TuFastCache cache;
    TuVmSnapshot snapshot = {.root = 0x1000U, .context = 0U,
                              .generation = 7U, .translated = true};
    TuVmFault fault = {0};
    TuVmCounts tlb_counts = {0};
    TuVmRun run = {.vram = vram, .vram_size = size, .memory = &memory,
                   .snapshot = &snapshot, .fault = &fault,
                   .counts = &tlb_counts, .fast_cache = &cache,
                   .reset_generation = 7U};
    TuFastCacheCounters before, after;
    uint64_t physical = 0;
    uint32_t passed = 0;

    tu_memory_init(&memory, vram, size);
    tu_fast_cache_init(&cache);
    stq_le_p(vram + 0x1000U, 0x2000U | TU_VM_PTE_VALID);
    stq_le_p(vram + 0x3000U, 0x4000U | TU_VM_PTE_VALID);
    for (uint32_t vpn = 1U; vpn <= 17U; ++vpn)
        stq_le_p(vram + 0x2000U + vpn * 8U,
                 ((uint64_t)(vpn + 1U) << 16) |
                 TU_VM_PTE_VALID | TU_VM_PTE_LEAF | TU_VM_PTE_R);
    stq_le_p(vram + 0x4000U + 8U,
             0x230000U | TU_VM_PTE_VALID | TU_VM_PTE_LEAF | TU_VM_PTE_R);

    if (tu_vm_fast_translate(&run, 0x10000U, 16U, TU_VM_ACCESS_R,
                             &physical) && physical == 0x20000U &&
        tu_vm_fast_translate(&run, 0x10004U, 4U, TU_VM_ACCESS_R,
                             &physical) && physical == 0x20004U) {
        tu_fast_cache_read(&cache, &after);
        if (after.misses == 1U && after.hits == 1U && after.entries == 1U)
            passed |= 1U;
    }
    tu_fast_cache_read(&cache, &before);
    if (tu_vm_fast_translate(&run, 0x1000cU, 4U, TU_VM_ACCESS_R,
                             &physical) && physical == 0x2000cU &&
        tu_vm_fast_translate(&run, 0x1000dU, 4U, TU_VM_ACCESS_R,
                             &physical) && physical == 0x2000dU) {
        tu_fast_cache_read(&cache, &after);
        if (after.hits == before.hits + 1U &&
            after.misses == before.misses + 1U)
            passed |= 4U;
    }
    tu_fast_cache_read(&cache, &before);
    if (!tu_vm_fast_translate(&run, 0x10000U, 4U, TU_VM_ACCESS_W,
                              &physical) && fault.valid &&
        fault.reason == TU_VM_REASON_PERMISSION) {
        tu_fast_cache_read(&cache, &after);
        if (after.hits == before.hits && after.entries == before.entries)
            passed |= 8U;
    }
    fault = (TuVmFault){0};
    snapshot.context = 1U;
    tu_fast_cache_read(&cache, &before);
    if (tu_vm_fast_translate(&run, 0x10000U, 4U, TU_VM_ACCESS_R,
                             &physical) && physical == 0x20000U) {
        snapshot.root = 0x3000U;
        if (tu_vm_fast_translate(&run, 0x10000U, 4U, TU_VM_ACCESS_R,
                                 &physical) && physical == 0x230000U) {
            tu_fast_cache_read(&cache, &after);
            if (after.misses == before.misses + 2U)
                passed |= 2U;
        }
    }
    snapshot.root = 0x1000U;
    snapshot.context = 0U;
    if (tu_vm_fast_translate(&run, 0x20000U, 4U, TU_VM_ACCESS_R,
                             &physical) && physical == 0x30000U) {
        tu_fast_cache_read(&cache, &before);
        tu_fast_cache_invalidate(&cache, 0U, 1U, 1U, false);
        tu_fast_cache_read(&cache, &after);
        snapshot.context = 1U;
        if (after.invalidations > before.invalidations &&
            tu_vm_fast_translate(&run, 0x10000U, 4U, TU_VM_ACCESS_R,
                                 &physical) && physical == 0x20000U) {
            snapshot.context = 0U;
            tu_fast_cache_read(&cache, &before);
            if (tu_vm_fast_translate(&run, 0x20000U, 4U,
                                     TU_VM_ACCESS_R, &physical)) {
                tu_fast_cache_read(&cache, &after);
                if (after.hits == before.hits + 1U)
                    passed |= 16U;
            }
        }
    }
    snapshot.context = 1U;
    tu_fast_cache_invalidate(&cache, 1U, 1U, 1U, false);
    stq_le_p(vram + 0x2000U + 8U,
             0x220000U | TU_VM_PTE_VALID | TU_VM_PTE_LEAF | TU_VM_PTE_R);
    if (tu_vm_fast_translate(&run, 0x10000U, 4U, TU_VM_ACCESS_R,
                             &physical) && physical == 0x220000U)
        passed |= 32U;
    tu_fast_cache_read(&cache, &before);
    run.reset_generation = 8U;
    if (tu_vm_fast_translate(&run, 0x10000U, 4U, TU_VM_ACCESS_R,
                             &physical) && physical == 0x220000U) {
        tu_fast_cache_read(&cache, &after);
        if (after.misses == before.misses + 1U)
            passed |= 64U;
    }
    tu_fast_cache_clear(&cache);
    snapshot.context = 0U;
    for (uint32_t vpn = 1U; vpn <= 17U; ++vpn)
        if (!tu_vm_fast_translate(&run, vpn << 16, 4U,
                                  TU_VM_ACCESS_R, &physical))
            break;
    tu_fast_cache_read(&cache, &before);
    if (before.entries == TU_FAST_CACHE_ENTRIES &&
        before.misses == 17U &&
        tu_vm_fast_translate(&run, 0x10000U, 4U,
                             TU_VM_ACCESS_R, &physical)) {
        tu_fast_cache_read(&cache, &after);
        if (after.misses == 18U && after.hits == 0U)
            passed |= 128U;
    }
    tu_fast_cache_destroy(&cache);
    tu_memory_destroy(&memory);
    g_free(vram);
    return passed;
}
#endif
