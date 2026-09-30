#include "qemu/osdep.h"
#include "qemu/atomic.h"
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

/* Set only while a persistent Warp worker is interpreting RV32 code. */
static GPrivate current_worker = G_PRIVATE_INIT(NULL);

/* RV32 instruction fetches and scalar loads/stores are overwhelmingly aligned
 * 1/2/4-byte accesses.  Using relaxed atomics for those sizes makes concurrent
 * host access well-defined without paying a GRWLock round trip per active
 * lane.  Odd alignments fall back to byte atomics; RV32 data races remain
 * unordered, but never become C-language data races in the device model. */
static void worker_atomic_read(void *destination, const void *source,
                               size_t size)
{
    uintptr_t address = (uintptr_t)source;

    if (size == 4 && !(address & 3)) {
        uint32_t value = qatomic_read((const uint32_t *)source);
        memcpy(destination, &value, sizeof(value));
        return;
    }
    if (size == 2 && !(address & 1)) {
        uint16_t value = qatomic_read((const uint16_t *)source);
        memcpy(destination, &value, sizeof(value));
        return;
    }
    for (size_t i = 0; i < size; i++) {
        ((uint8_t *)destination)[i] =
            qatomic_read((const uint8_t *)source + i);
    }
}

static void worker_atomic_write(void *destination, const void *source,
                                size_t size)
{
    uintptr_t address = (uintptr_t)destination;

    if (size == 4 && !(address & 3)) {
        uint32_t value;

        memcpy(&value, source, sizeof(value));
        qatomic_set((uint32_t *)destination, value);
        return;
    }
    if (size == 2 && !(address & 1)) {
        uint16_t value;

        memcpy(&value, source, sizeof(value));
        qatomic_set((uint16_t *)destination, value);
        return;
    }
    for (size_t i = 0; i < size; i++) {
        qatomic_set((uint8_t *)destination + i,
                    ((const uint8_t *)source)[i]);
    }
}

void gpgpu_vm_worker_enter(GPGPUWarpWorker *worker)
{
    g_private_set(&current_worker, worker);
}

void gpgpu_vm_worker_leave(void)
{
    g_private_set(&current_worker, NULL);
}

GPGPUWarpWorker *gpgpu_vm_current_worker(GPGPUState *s)
{
    GPGPUWarpWorker *worker = g_private_get(&current_worker);

    return worker && worker->device == s ? worker : NULL;
}

/* Page-table publication, TLB invalidation, and VRAM migration take these
 * locks in fixed worker-id order.  No caller may hold scheduler->lock or carry
 * them across pci_dma_*: worker issue never nests the metadata lock either. */
void gpgpu_vm_access_lock_all(GPGPUState *s)
{
    GPGPUWarpScheduler *scheduler = &s->warp_scheduler;

    if (!scheduler->initialized) {
        return;
    }
    for (unsigned i = 0; i < GPGPU_WARP_POOL_SIZE; i++) {
        g_mutex_lock(&scheduler->workers[i].vm_access_lock);
    }
}

void gpgpu_vm_access_unlock_all(GPGPUState *s)
{
    GPGPUWarpScheduler *scheduler = &s->warp_scheduler;

    if (!scheduler->initialized) {
        return;
    }
    for (unsigned i = GPGPU_WARP_POOL_SIZE; i-- > 0;) {
        g_mutex_unlock(&scheduler->workers[i].vm_access_lock);
    }
}

static void vm_fault(GPGPUState *s, uint32_t context_id,
                     uint32_t address, uint32_t access)
{
    GPGPUWarpWorker *worker = gpgpu_vm_current_worker(s);

    if (worker) {
        GPGPUWorkerVMState *vm = &worker->vm;

        vm->vm_faults++;
        if (!vm->fault_valid) {
            vm->fault_valid = true;
            vm->fault_addr = address;
            vm->fault_context = worker->device->warp_scheduler.dispatch.context_id;
            vm->fault_access = access;
            vm->error_bits |= GPGPU_ERR_PAGE_FAULT | GPGPU_ERR_VRAM_FAULT;
        }
        return;
    }
    s->vm_fault_addr = address;
    s->vm_fault_context = context_id;
    s->vm_fault_access = access;
    s->perf.vm_faults++;
    s->error_status |= GPGPU_ERR_PAGE_FAULT | GPGPU_ERR_VRAM_FAULT;
    s->global_status |= GPGPU_STATUS_ERROR;
    s->irq_status |= GPGPU_IRQ_ERROR;
}

static void vm_tlb_invalidate(GPGPUTLBEntry *tlb, uint32_t context_id,
                              uint32_t first_vpn, uint32_t page_count)
{
    uint32_t last_vpn = first_vpn + page_count;

    for (unsigned i = 0; i < GPGPU_TLB_ENTRIES; i++) {
        GPGPUTLBEntry *entry = &tlb[i];

        if (entry->valid && entry->context_id == context_id &&
            (!page_count ||
             (entry->vpn >= first_vpn && entry->vpn < last_vpn))) {
            entry->valid = false;
        }
    }
}

void gpgpu_vm_invalidate(GPGPUState *s, uint32_t context_id)
{
    GPGPUWarpScheduler *scheduler = &s->warp_scheduler;

    gpgpu_vm_access_lock_all(s);
    vm_tlb_invalidate(s->tlb, context_id, 0, 0);
    if (scheduler->initialized) {
        for (unsigned worker = 0; worker < GPGPU_WARP_POOL_SIZE; worker++) {
            vm_tlb_invalidate(scheduler->workers[worker].vm.tlb,
                              context_id, 0, 0);
        }
    }
    gpgpu_vm_access_unlock_all(s);
    gpgpu_fast_mapping_invalidate_context(s, context_id);
    s->perf.tlb_context_invalidates++;
}

void gpgpu_vm_invalidate_range(GPGPUState *s, uint32_t context_id,
                               uint32_t va_start, uint32_t page_count)
{
    uint32_t first_vpn = va_start >> GPGPU_VM_PAGE_SHIFT;
    GPGPUWarpScheduler *scheduler = &s->warp_scheduler;

    gpgpu_vm_access_lock_all(s);

    vm_tlb_invalidate(s->tlb, context_id, first_vpn, page_count);
    if (scheduler->initialized) {
        for (unsigned worker = 0; worker < GPGPU_WARP_POOL_SIZE; worker++) {
            vm_tlb_invalidate(scheduler->workers[worker].vm.tlb,
                              context_id, first_vpn, page_count);
        }
    }
    gpgpu_vm_access_unlock_all(s);
    gpgpu_fast_mapping_invalidate_range(s, context_id, va_start,
                                        page_count);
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

static bool vm_translate_page(GPGPUState *s, uint32_t context_id,
                              uint32_t address,
                              uint32_t access, uint64_t *physical_page)
{
    GPGPUWarpWorker *worker = gpgpu_vm_current_worker(s);
    GPGPUTLBEntry *tlb = worker ? worker->vm.tlb : s->tlb;
    uint64_t *tlb_clock = worker ? &worker->vm.tlb_clock : &s->tlb_clock;
    GPGPUVMContext *context;
    uint32_t vpn = address >> GPGPU_VM_PAGE_SHIFT;
    uint64_t l1e, l2e, l2_base;
    unsigned victim = 0;

    if (!access || (access & ~GPGPU_VM_ACCESS_MASK) ||
        context_id >= GPGPU_VM_MAX_CONTEXTS) {
        vm_fault(s, context_id, address, access);
        return false;
    }
    context = &s->vm_contexts[context_id];
    if (!(context->control & GPGPU_VM_CONTROL_ENABLE) ||
        !context->generation || (context->root & (GPGPU_VM_TABLE_ALIGN - 1))) {
        vm_fault(s, context_id, address, access);
        return false;
    }
    for (unsigned i = 0; i < GPGPU_TLB_ENTRIES; i++) {
        GPGPUTLBEntry *entry = &tlb[i];

        if (entry->valid && entry->context_id == context_id &&
            entry->generation == context->generation && entry->vpn == vpn) {
            if ((entry->permissions & access) != access) {
                vm_fault(s, context_id, address, access);
                return false;
            }
            entry->age = ++*tlb_clock;
            if (worker) {
                worker->vm.tlb_hits++;
            } else {
                s->perf.tlb_hits++;
            }
            *physical_page = entry->physical_page;
            return true;
        }
        if (!tlb[i].valid || tlb[i].age < tlb[victim].age) {
            victim = i;
        }
    }

    if (worker) {
        worker->vm.tlb_misses++;
        worker->vm.page_walks++;
    } else {
        s->perf.tlb_misses++;
        s->perf.page_walks++;
    }
    if (!read_pte(s, context->root +
                     ((uint64_t)((address >> 24) & 0xff) * 8), &l1e) ||
        !(l1e & GPGPU_VM_PTE_VALID) ||
        (l1e & ~GPGPU_VM_PDE_ALLOWED)) {
        vm_fault(s, context_id, address, access);
        return false;
    }
    l2_base = l1e & GPGPU_VM_PTE_ADDR_MASK;
    if (!read_pte(s, l2_base +
                     ((uint64_t)((address >> 16) & 0xff) * 8), &l2e)) {
        vm_fault(s, context_id, address, access);
        return false;
    }
    if ((l2e & GPGPU_VM_PTE_MANAGED) &&
        !(l2e & GPGPU_VM_PTE_VALID)) {
        if (worker) {
            worker->vm.fault_replayable = true;
        }
        vm_fault(s, context_id, address, access);
        return false;
    }
    if (!(l2e & GPGPU_VM_PTE_VALID) || !(l2e & GPGPU_VM_PTE_LEAF) ||
        (l2e & ~GPGPU_VM_PTE_ALLOWED) ||
        ((l2e & (GPGPU_VM_PTE_READ | GPGPU_VM_PTE_WRITE |
                 GPGPU_VM_PTE_EXEC)) & access) != access) {
        vm_fault(s, context_id, address, access);
        return false;
    }
    *physical_page = l2e & GPGPU_VM_PTE_ADDR_MASK;
    if ((*physical_page & GPGPU_VM_PAGE_MASK) ||
        *physical_page > s->vram_size ||
        GPGPU_VM_PAGE_SIZE > s->vram_size - *physical_page) {
        vm_fault(s, context_id, address, access);
        return false;
    }
    tlb[victim] = (GPGPUTLBEntry) {
        .valid = true,
        .context_id = context_id,
        .generation = context->generation,
        .vpn = vpn,
        .physical_page = *physical_page,
        .permissions = l2e & (GPGPU_VM_PTE_READ | GPGPU_VM_PTE_WRITE |
                             GPGPU_VM_PTE_EXEC),
        .age = ++*tlb_clock,
    };
    return true;
}

static bool vm_access_chunk(GPGPUState *s, uint32_t context_id,
                            uint32_t address, size_t size,
                            uint32_t access, uint8_t **host,
                            size_t *chunk)
{
    uint64_t page;

    *chunk = MIN(size, (size_t)(GPGPU_VM_PAGE_SIZE -
                                (address & GPGPU_VM_PAGE_MASK)));
    if (!vm_translate_page(s, context_id, address, access, &page)) {
        return false;
    }
    if (host) {
        *host = s->vram_ptr + page + (address & GPGPU_VM_PAGE_MASK);
    }
    return true;
}

bool gpgpu_vm_read(GPGPUState *s, uint32_t address, void *destination,
                   size_t size, uint32_t access)
{
    uint8_t *out = destination;
    GPGPUWarpWorker *worker = gpgpu_vm_current_worker(s);
    uint32_t context_id = worker ? s->warp_scheduler.dispatch.context_id
                                 : s->kernel.context_id;

    if ((uint64_t)address + size > (1ULL << 32)) {
        vm_fault(s, context_id, address, access);
        return false;
    }

    while (size) {
        uint8_t *host;
        size_t chunk;

        if (!vm_access_chunk(s, context_id, address, size, access,
                             &host, &chunk)) {
            return false;
        }
        if (gpgpu_vm_current_worker(s)) {
            worker_atomic_read(out, host, chunk);
        } else {
            memcpy(out, host, chunk);
        }
        address += chunk;
        out += chunk;
        size -= chunk;
    }
    return true;
}

bool gpgpu_vm_probe(GPGPUState *s, uint32_t address, size_t size,
                    uint32_t access)
{
    GPGPUWarpWorker *worker = gpgpu_vm_current_worker(s);
    uint32_t context_id = worker ? s->warp_scheduler.dispatch.context_id
                                 : s->kernel.context_id;
    if ((uint64_t)address + size > (1ULL << 32)) {
        vm_fault(s, context_id, address, access);
        return false;
    }
    while (size) {
        size_t chunk;

        if (!vm_access_chunk(s, context_id, address, size, access,
                             NULL, &chunk)) {
            return false;
        }
        address += chunk;
        size -= chunk;
    }
    return true;
}

/* Copy-engine transfers use the descriptor context, never the most recent
 * compute dispatch context.  Probe both sides before writing so an invalid
 * target cannot leave a partially copied chunk. */
bool gpgpu_vm_copy_chunk(GPGPUState *s, uint32_t context_id,
                         uint32_t source, uint32_t target, size_t size)
{
    uint32_t address;
    size_t remaining;
    size_t offset;

    if (!size || size > GPGPU_VM_PAGE_SIZE ||
        (uint64_t)source + size > (1ULL << 32) ||
        (uint64_t)target + size > (1ULL << 32)) {
        return false;
    }
    gpgpu_vm_access_lock_all(s);
    for (unsigned side = 0; side < 2; side++) {
        address = side ? target : source;
        remaining = size;
        while (remaining) {
            size_t chunk;

            if (!vm_access_chunk(s, context_id, address, remaining,
                                 side ? GPGPU_VM_ACCESS_WRITE :
                                        GPGPU_VM_ACCESS_READ,
                                 NULL, &chunk)) {
                gpgpu_vm_access_unlock_all(s);
                return false;
            }
            address += chunk;
            remaining -= chunk;
        }
    }
    for (unsigned side = 0; side < 2; side++) {
        address = side ? target : source;
        remaining = size;
        offset = 0;
        while (remaining) {
            uint8_t *host = NULL;
            size_t chunk;

            if (!vm_access_chunk(s, context_id, address, remaining,
                                 side ? GPGPU_VM_ACCESS_WRITE :
                                        GPGPU_VM_ACCESS_READ,
                                 &host, &chunk)) {
                gpgpu_vm_access_unlock_all(s);
                return false;
            }
            if (side) {
                memcpy(host, s->copy_buffer + offset, chunk);
            } else {
                memcpy(s->copy_buffer + offset, host, chunk);
            }
            address += chunk;
            offset += chunk;
            remaining -= chunk;
        }
    }
    gpgpu_vm_access_unlock_all(s);
    return true;
}

bool gpgpu_vm_write(GPGPUState *s, uint32_t address, const void *source,
                    size_t size)
{
    const uint8_t *in = source;
    GPGPUWarpWorker *worker = gpgpu_vm_current_worker(s);
    uint32_t context_id = worker ? s->warp_scheduler.dispatch.context_id
                                 : s->kernel.context_id;

    if ((uint64_t)address + size > (1ULL << 32)) {
        vm_fault(s, context_id, address, GPGPU_VM_ACCESS_WRITE);
        return false;
    }

    while (size) {
        uint8_t *host;
        size_t chunk;

        if (!vm_access_chunk(s, context_id, address, size,
                             GPGPU_VM_ACCESS_WRITE,
                             &host, &chunk)) {
            return false;
        }
        if (gpgpu_vm_current_worker(s)) {
            worker_atomic_write(host, in, chunk);
        } else {
            memcpy(host, in, chunk);
        }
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
    uint64_t checked;
    GPGPUWarpWorker *worker = gpgpu_vm_current_worker(s);
    uint32_t context_id = worker ? s->warp_scheduler.dispatch.context_id
                                 : s->kernel.context_id;

    if (!size || size > UINT32_MAX || address + size > (1ULL << 32) ||
        !vm_translate_page(s, context_id, address, access, &first)) {
        return NULL;
    }
    checked = MIN(size, GPGPU_VM_PAGE_SIZE - offset);
    while (checked < size) {
        uint32_t va = address + checked;
        if (!vm_translate_page(s, context_id, va, access, &current) ||
            current != first + ((offset + checked) & ~GPGPU_VM_PAGE_MASK)) {
            return NULL;
        }
        checked += MIN(size - checked,
                       GPGPU_VM_PAGE_SIZE - (va & GPGPU_VM_PAGE_MASK));
    }
    return s->vram_ptr + first + offset;
}
