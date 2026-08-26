#include "qemu/osdep.h"
#include "qemu/bswap.h"

#include "gpgpu.h"

G_STATIC_ASSERT(GPGPU_VM_ACCESS_READ == GPGPU_VM_PTE_READ);
G_STATIC_ASSERT(GPGPU_VM_ACCESS_WRITE == GPGPU_VM_PTE_WRITE);
G_STATIC_ASSERT(GPGPU_VM_ACCESS_EXEC == GPGPU_VM_PTE_EXEC);
G_STATIC_ASSERT(GPGPU_VM_PAGE_SIZE == 65536);

#define GPGPU_VM_ACCESS_MASK (GPGPU_VM_ACCESS_READ | \
                              GPGPU_VM_ACCESS_WRITE | \
                              GPGPU_VM_ACCESS_EXEC)
#define GPGPU_VM_PDE_ALLOWED (GPGPU_VM_PTE_ADDR_MASK | \
                              GPGPU_VM_PTE_VALID)
#define GPGPU_VM_PTE_ALLOWED (GPGPU_VM_PTE_ADDR_MASK | \
                              GPGPU_VM_PTE_VALID | \
                              GPGPU_VM_PTE_READ | \
                              GPGPU_VM_PTE_WRITE | \
                              GPGPU_VM_PTE_EXEC | \
                              GPGPU_VM_PTE_LEAF)

static void vm_fault(GPGPUState *s, uint32_t address, uint32_t access)
{
    s->vm_fault_addr = address;
    s->vm_fault_context = s->kernel.context_id;
    s->vm_fault_access = access;
    s->perf.vm_faults++;
    s->error_status |= GPGPU_ERR_PAGE_FAULT | GPGPU_ERR_VRAM_FAULT;
    s->global_status |= GPGPU_STATUS_ERROR;
    s->irq_status |= GPGPU_IRQ_ERROR;
}

void gpgpu_vm_invalidate(GPGPUState *s, uint32_t context_id)
{
    for (unsigned i = 0; i < GPGPU_TLB_ENTRIES; i++) {
        if (s->tlb[i].valid && s->tlb[i].context_id == context_id) {
            s->tlb[i].valid = false;
        }
    }
    s->perf.tlb_context_invalidates++;
}

void gpgpu_vm_invalidate_range(GPGPUState *s, uint32_t context_id,
                               uint32_t va_start, uint32_t page_count)
{
    uint32_t first_vpn = va_start >> GPGPU_VM_PAGE_SHIFT;
    uint32_t last_vpn = first_vpn + page_count;

    for (unsigned i = 0; i < GPGPU_TLB_ENTRIES; i++) {
        GPGPUTLBEntry *entry = &s->tlb[i];

        if (entry->valid && entry->context_id == context_id &&
            entry->vpn >= first_vpn && entry->vpn < last_vpn) {
            entry->valid = false;
        }
    }
    s->perf.tlb_range_invalidates++;
}

static bool read_pte(GPGPUState *s, uint64_t address, uint64_t *pte)
{
    if ((address & 7) || address > s->vram_size ||
        sizeof(*pte) > s->vram_size - address) {
        return false;
    }
    memcpy(pte, s->vram_ptr + address, sizeof(*pte));
    *pte = le64_to_cpu(*pte);
    return true;
}

static bool vm_translate_page(GPGPUState *s, uint32_t address,
                              uint32_t access, uint64_t *physical_page)
{
    uint32_t context_id = s->kernel.context_id;
    GPGPUVMContext *context;
    uint32_t vpn = address >> GPGPU_VM_PAGE_SHIFT;
    uint64_t l1e, l2e, l2_base;
    unsigned victim = 0;

    if (!access || (access & ~GPGPU_VM_ACCESS_MASK) ||
        context_id >= GPGPU_VM_MAX_CONTEXTS) {
        vm_fault(s, address, access);
        return false;
    }
    context = &s->vm_contexts[context_id];
    if (!(context->control & GPGPU_VM_CONTROL_ENABLE) ||
        !context->generation || (context->root & (GPGPU_VM_TABLE_ALIGN - 1))) {
        vm_fault(s, address, access);
        return false;
    }
    for (unsigned i = 0; i < GPGPU_TLB_ENTRIES; i++) {
        GPGPUTLBEntry *entry = &s->tlb[i];

        if (entry->valid && entry->context_id == context_id &&
            entry->generation == context->generation && entry->vpn == vpn) {
            if ((entry->permissions & access) != access) {
                vm_fault(s, address, access);
                return false;
            }
            entry->age = ++s->tlb_clock;
            s->perf.tlb_hits++;
            *physical_page = entry->physical_page;
            return true;
        }
        if (!s->tlb[i].valid || s->tlb[i].age < s->tlb[victim].age) {
            victim = i;
        }
    }

    s->perf.tlb_misses++;
    s->perf.page_walks++;
    if (!read_pte(s, context->root +
                     ((uint64_t)((address >> 24) & 0xff) * 8), &l1e) ||
        !(l1e & GPGPU_VM_PTE_VALID) ||
        (l1e & ~GPGPU_VM_PDE_ALLOWED)) {
        vm_fault(s, address, access);
        return false;
    }
    l2_base = l1e & GPGPU_VM_PTE_ADDR_MASK;
    if (!read_pte(s, l2_base +
                     ((uint64_t)((address >> 16) & 0xff) * 8), &l2e) ||
        !(l2e & GPGPU_VM_PTE_VALID) || !(l2e & GPGPU_VM_PTE_LEAF) ||
        (l2e & ~GPGPU_VM_PTE_ALLOWED) ||
        ((l2e & (GPGPU_VM_PTE_READ | GPGPU_VM_PTE_WRITE |
                 GPGPU_VM_PTE_EXEC)) & access) != access) {
        vm_fault(s, address, access);
        return false;
    }
    *physical_page = l2e & GPGPU_VM_PTE_ADDR_MASK;
    if ((*physical_page & GPGPU_VM_PAGE_MASK) ||
        *physical_page > s->vram_size ||
        GPGPU_VM_PAGE_SIZE > s->vram_size - *physical_page) {
        vm_fault(s, address, access);
        return false;
    }
    s->tlb[victim] = (GPGPUTLBEntry) {
        .valid = true,
        .context_id = context_id,
        .generation = context->generation,
        .vpn = vpn,
        .physical_page = *physical_page,
        .permissions = l2e & (GPGPU_VM_PTE_READ | GPGPU_VM_PTE_WRITE |
                             GPGPU_VM_PTE_EXEC),
        .age = ++s->tlb_clock,
    };
    return true;
}

bool gpgpu_vm_read(GPGPUState *s, uint32_t address, void *destination,
                   size_t size, uint32_t access)
{
    uint8_t *out = destination;

    if ((uint64_t)address + size > (1ULL << 32)) {
        vm_fault(s, address, access);
        return false;
    }

    while (size) {
        uint64_t page;
        size_t chunk = MIN(size, (size_t)(GPGPU_VM_PAGE_SIZE -
                                         (address & GPGPU_VM_PAGE_MASK)));
        if (!vm_translate_page(s, address, access, &page)) {
            return false;
        }
        memcpy(out, s->vram_ptr + page + (address & GPGPU_VM_PAGE_MASK),
               chunk);
        address += chunk;
        out += chunk;
        size -= chunk;
    }
    return true;
}

bool gpgpu_vm_write(GPGPUState *s, uint32_t address, const void *source,
                    size_t size)
{
    const uint8_t *in = source;

    if ((uint64_t)address + size > (1ULL << 32)) {
        vm_fault(s, address, GPGPU_VM_ACCESS_WRITE);
        return false;
    }

    while (size) {
        uint64_t page;
        size_t chunk = MIN(size, (size_t)(GPGPU_VM_PAGE_SIZE -
                                         (address & GPGPU_VM_PAGE_MASK)));
        if (!vm_translate_page(s, address, GPGPU_VM_ACCESS_WRITE, &page)) {
            return false;
        }
        memcpy(s->vram_ptr + page + (address & GPGPU_VM_PAGE_MASK), in,
               chunk);
        address += chunk;
        in += chunk;
        size -= chunk;
    }
    return true;
}

void *gpgpu_vm_span(GPGPUState *s, uint32_t address, uint64_t size,
                    uint32_t access)
{
    uint64_t first, current;
    uint64_t offset = address & GPGPU_VM_PAGE_MASK;
    uint64_t checked = 0;

    if (!size || size > UINT32_MAX || address + size > (1ULL << 32) ||
        !vm_translate_page(s, address, access, &first)) {
        return NULL;
    }
    while (checked < size) {
        uint32_t va = address + checked;
        if (!vm_translate_page(s, va, access, &current) ||
            current != first + ((offset + checked) & ~GPGPU_VM_PAGE_MASK)) {
            return NULL;
        }
        checked += MIN(size - checked,
                       GPGPU_VM_PAGE_SIZE - (va & GPGPU_VM_PAGE_MASK));
    }
    return s->vram_ptr + first + offset;
}
