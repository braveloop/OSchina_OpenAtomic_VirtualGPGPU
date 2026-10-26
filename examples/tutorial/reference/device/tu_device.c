/* Cumulative endpoint: only the stage-selected subset is implemented. */
#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qemu/log.h"
#include "qemu/main-loop.h"
#if TU_STAGE >= 17
#include "qemu/timer.h"
#endif
#include "qapi/error.h"
#include "hw/pci/pci_device.h"
#include "hw/pci/pci_ids.h"
#include "qom/object.h"
#include "../../../shared/gpgpu_abi.h"
#include "../../../shared/riscv_iommu_abi.h"
#if TU_STAGE >= 4
#include "tu_simt.h"
#endif
#if TU_STAGE >= 9
#include "tu_worker.h"
#endif
#if TU_STAGE >= 14
#include "tu_vm.h"
#endif
#if TU_STAGE >= 5
#include "tu_device_abi.h"
#endif
#if TU_STAGE >= 17
#include "tu_engine_abi.h"
#endif

#ifndef TU_STAGE
#error "TU_STAGE is required for the development device"
#endif
#if TU_STAGE < 1 || TU_STAGE > 26
#error "Only device levels 1 through 26 are implemented"
#endif

#define TYPE_TU_DEVICE "tu-device"
#define TU_BAR0_SIZE (1U << 20)
#define TU_BAR2_SIZE (4ULL << 30)
#define TU_BAR4_SIZE (1U << 16)
#define TU_STAGE_VERSION (0x54550000U | TU_STAGE)
#define TU_GUEST_RAM_BASE 0x80200000ULL
#define TU_GUEST_RAM_END (TU_GUEST_RAM_BASE + 128ULL * 1024 * 1024)
#define TU_DMA_PAGE 4096U

OBJECT_DECLARE_SIMPLE_TYPE(TuDeviceState, TU_DEVICE)

#if TU_STAGE >= 17
typedef struct TuAcceptedCommand {
    GPGPUCommand command;
    TuVmSnapshot vm_snapshot;
    uint64_t engine_seq;
    uint32_t engine;
    bool started;
    bool done;
    bool ordered;
#if TU_STAGE >= 20
    GPGPUCommand ib[GPGPU_IB_MAX_COMMANDS];
    uint32_t ib_count;
    uint32_t ib_cursor;
    bool indirect;
#endif
} TuAcceptedCommand;
#endif

struct TuDeviceState {
    PCIDevice parent_obj;
    MemoryRegion control;
    MemoryRegion vram;
#if TU_HAS_LOCKED_VRAM
    MemoryRegion vram_backing;
#endif
    MemoryRegion doorbell;
    uint32_t unsupported_writes;
#if TU_STAGE >= 3
    QEMUBH *ring_bh;
    uint8_t *vram_ptr;
    uint64_t ring_base;
    uint64_t completed_seq;
    uint64_t fault_seq;
    uint64_t last_seq;
    uint32_t ring_size;
    uint32_t ring_head;
    uint32_t ring_tail;
    uint32_t ring_ctrl;
    uint32_t irq_enable;
    uint32_t irq_status;
    uint32_t error_status;
    uint32_t reset_generation;
    bool ring_faulted;
    uint8_t dma_page[TU_DMA_PAGE];
#if TU_HAS_LOCKED_VRAM
    TuMemory memory;
#endif
#if TU_STAGE >= 17
    TuAcceptedCommand window[TU_ENGINE_WINDOW_CAPACITY];
    TuEngineTrace copy_trace;
    uint64_t engine_accepted[2];
    uint64_t engine_done[2];
    uint32_t window_first;
    uint32_t window_used;
    uint32_t window_high_water;
    uint32_t overlap_count;
    int32_t active_index[2];
    bool copy_inflight;
    bool accepting;
#endif
#if TU_HAS_UNIT_22
    uint64_t wait_dma_guest;
    uint64_t wait_dma_offset;
    uint32_t wait_dma_bytes;
    uint32_t wait_dma_status;
#endif
#if TU_STAGE >= 4
    TuSimtStats simt_stats;
#endif
#if TU_STAGE >= 9
    QEMUBH *complete_bh;
    TuWorkerPool workers;
#if TU_STAGE >= 22
    TuCycleCapture *cycle;
#endif
    uint64_t inflight_seq;
    bool dispatch_inflight;
#endif
#if TU_STAGE >= 14
    TuVmConfig vm_config[TU_VM_MAX_CONTEXTS];
    uint32_t vm_selected;
    uint32_t vm_range_start;
    uint32_t vm_range_pages;
    uint32_t vm_invalidate_serial;
    TuVmFault vm_fault;
    TuVmCounts vm_counts;
#endif
#endif
};

#if TU_STAGE >= 3
static void tu_update_intx(TuDeviceState *card)
{
    if (card->irq_status & card->irq_enable) {
        pci_irq_assert(PCI_DEVICE(card));
    } else {
        pci_irq_deassert(PCI_DEVICE(card));
    }
}

#if TU_STAGE >= 17
static void tu_copy_trace_publish(TuDeviceState *card,
                                  const TuEngineTrace *next)
{
    uint64_t stamp = card->copy_trace.stamp;

    card->copy_trace.stamp = stamp + 1U;
    card->copy_trace.reset_generation = next->reset_generation;
    card->copy_trace.engine = TU_ENGINE_COPY;
    card->copy_trace.engine_seq = next->engine_seq;
    card->copy_trace.global_seq = next->global_seq;
    card->copy_trace.begin_ns = next->begin_ns;
    card->copy_trace.end_ns = next->end_ns;
    card->copy_trace.status = next->status;
    memset(card->copy_trace.reserved, 0,
           sizeof(card->copy_trace.reserved));
    card->copy_trace.stamp = stamp + 2U;
}

static void tu_copy_trace_begin_payload(TuDeviceState *card)
{
    TuEngineTrace next = card->copy_trace;

    next.begin_ns = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    next.status = TU_ENGINE_TRACE_RUNNING;
    tu_copy_trace_publish(card, &next);
}
#endif

static void tu_fault(TuDeviceState *card, uint32_t error, uint64_t seqno)
{
#if TU_STAGE >= 14
    /* A later invalid MMIO write or peer CTA fault cannot replace the first
     * failure's status, sequence, or IRQ provenance. */
    if (card->ring_faulted)
        return;
#endif
    card->error_status |= error;
    card->fault_seq = seqno;
    card->ring_faulted = true;
#if TU_STAGE >= 17
    card->accepting = false;
    if (card->dispatch_inflight)
        tu_worker_fault_stop(&card->workers);
#endif
    card->irq_status |= GPGPU_IRQ_ERROR;
    tu_update_intx(card);
}

#if TU_STAGE >= 14
static bool tu_vm_card_quiet(TuDeviceState *card)
{
    return !card->ring_faulted && !card->dispatch_inflight &&
           card->ring_head == card->ring_tail &&
#if TU_STAGE >= 17
           !card->window_used && !card->copy_inflight &&
#endif
           tu_worker_quiet(&card->workers);
}

static void tu_vm_reject_config(TuDeviceState *card)
{
    /* The faulted ring cannot later publish a worker success fence. */
    tu_fault(card, GPGPU_ERR_INVALID_CMD, 0);
}

static bool tu_vm_config_write(TuDeviceState *card, hwaddr address,
                               uint32_t word)
{
    TuVmConfig *config = &card->vm_config[card->vm_selected];
    uint64_t root;

    if (!tu_vm_card_quiet(card)) {
        tu_vm_reject_config(card);
        return false;
    }
    switch (address) {
    case TU_REG_VM_SELECT:
        if (word >= TU_VM_MAX_CONTEXTS)
            break;
        card->vm_selected = word;
        return true;
    case TU_REG_VM_ROOT_LO:
    case TU_REG_VM_ROOT_HI:
    case TU_REG_VM_GENERATION:
        if (config->enabled)
            break;
        if (address == TU_REG_VM_ROOT_LO)
            config->root = (config->root & 0xffffffff00000000ULL) | word;
        else if (address == TU_REG_VM_ROOT_HI)
            config->root = (config->root & 0xffffffffULL) |
                           ((uint64_t)word << 32);
        else
            config->generation = word;
        tu_worker_tlb_invalidate(&card->workers, card->vm_selected,
                                  0, 0, true);
        return true;
    case TU_REG_VM_CONTROL:
        if (word & ~TU_VM_CONTROL_ENABLE)
            break;
        if (!word) {
            /* Disable blocks new VM dispatches but retains unrelated TLB
             * entries, allowing the next range invalidation to be tested. */
            config->enabled = false;
            return true;
        }
        root = config->root;
        if (!config->generation ||
            (root & (TU_VM_TABLE_ALIGN - 1U)) ||
            root > TU_BAR2_SIZE ||
            TU_VM_TABLE_ALIGN > TU_BAR2_SIZE - root)
            break;
        config->enabled = true;
        return true;
    case TU_REG_VM_RANGE_START_VA:
        card->vm_range_start = word;
        return true;
    case TU_REG_VM_RANGE_PAGES:
        card->vm_range_pages = word;
        return true;
    case TU_REG_VM_INVALIDATE:
        if (card->vm_invalidate_serial == UINT32_MAX)
            break;
        if (word == TU_VM_INVALIDATE_CONTEXT) {
            tu_worker_tlb_invalidate(&card->workers, card->vm_selected,
                                      0, 0, true);
        } else if (word == TU_VM_INVALIDATE_RANGE) {
            uint32_t first;

            if ((card->vm_range_start & ((1U << TU_VM_PAGE_SHIFT) - 1U)) ||
                card->vm_range_start < (1U << TU_VM_PAGE_SHIFT) ||
                !card->vm_range_pages)
                break;
            first = card->vm_range_start >> TU_VM_PAGE_SHIFT;
            if (card->vm_range_pages > (1U << (32U - TU_VM_PAGE_SHIFT)) -
                                       first)
                break;
            tu_worker_tlb_invalidate(&card->workers, card->vm_selected,
                                      first, card->vm_range_pages, false);
        } else {
            break;
        }
        ++card->vm_invalidate_serial;
        return true;
    default:
        break;
    }
    tu_vm_reject_config(card);
    return false;
}
#endif

static bool tu_ring_configured(const TuDeviceState *card)
{
    uint64_t bytes = (uint64_t)card->ring_size * GPGPU_CMD_SIZE;

    return (card->ring_ctrl & GPGPU_RING_ENABLE) &&
           card->ring_size >= GPGPU_RING_MIN_ENTRIES &&
           card->ring_size <= GPGPU_RING_MAX_ENTRIES &&
           !(card->ring_size & (card->ring_size - 1U)) &&
           !(card->ring_base & (GPGPU_CMD_SIZE - 1U)) &&
           card->ring_base <= TU_BAR2_SIZE &&
           bytes <= TU_BAR2_SIZE - card->ring_base;
}

static bool tu_dma_shape_valid(TuDeviceState *card,
                               const GPGPUCommand *command,
                               bool ring_sequence)
{
    uint64_t guest = command->kernel_addr;
    uint64_t offset = command->kernel_args;
    uint32_t bytes = command->grid_dim[0];
    uint32_t flags = command->flags;
#if TU_STAGE >= 17
    (void)ring_sequence;
#endif

    return !(command->version != GPGPU_CMD_VERSION ||
        command->opcode != GPGPU_CMD_DMA ||
#if TU_STAGE < 17
        (ring_sequence && command->seqno <= card->last_seq) ||
#endif
        (flags & ~GPGPU_CMD_FLAG_DMA_FROM_VRAM) ||
        command->grid_dim[1] || command->grid_dim[2] ||
        command->block_dim[0] || command->block_dim[1] ||
        command->block_dim[2] || command->shared_mem_size ||
        !bytes || bytes > TU_DMA_PAGE ||
#if TU_IOMMU
        guest < RV_IOMMU_IOVA_BASE ||
        guest >= RV_IOMMU_IOVA_BASE + RV_IOMMU_IOVA_SIZE ||
        bytes > RV_IOMMU_IOVA_BASE + RV_IOMMU_IOVA_SIZE - guest ||
#else
        guest < TU_GUEST_RAM_BASE || guest >= TU_GUEST_RAM_END ||
        bytes > TU_GUEST_RAM_END - guest ||
#endif
        bytes > TU_DMA_PAGE - (guest & (TU_DMA_PAGE - 1U)) ||
        offset > TU_BAR2_SIZE || bytes > TU_BAR2_SIZE - offset ||
        (offset < card->ring_base +
                  (uint64_t)card->ring_size * GPGPU_CMD_SIZE &&
         offset + bytes > card->ring_base) ||
        !(pci_get_word(PCI_DEVICE(card)->config + PCI_COMMAND) &
          PCI_COMMAND_MASTER));
}

static bool tu_dma_payload(TuDeviceState *card, uint64_t guest,
                           uint64_t offset, uint32_t bytes,
                           bool from_vram, bool trace)
{
    MemTxResult result;

    if (from_vram) {
#if TU_STAGE >= 17
        if (trace)
            tu_copy_trace_begin_payload(card);
#endif
#if TU_HAS_LOCKED_VRAM
        if (!tu_memory_read(&card->memory, offset, card->dma_page, bytes))
            return false;
#else
        memcpy(card->dma_page, card->vram_ptr + offset, bytes);
#endif
        result = pci_dma_write(PCI_DEVICE(card), guest, card->dma_page, bytes);
    } else {
#if TU_STAGE >= 17
        if (trace)
            tu_copy_trace_begin_payload(card);
#endif
        result = pci_dma_read(PCI_DEVICE(card), guest, card->dma_page, bytes);
        if (result == MEMTX_OK) {
#if TU_HAS_LOCKED_VRAM
            if (!tu_memory_write(&card->memory, offset, card->dma_page,
                                 bytes))
                return false;
#else
            memcpy(card->vram_ptr + offset, card->dma_page, bytes);
#endif
        }
    }
    return result == MEMTX_OK;
}

static bool tu_dma_command(TuDeviceState *card, const GPGPUCommand *command)
{
    if (!tu_dma_shape_valid(card, command, true))
        return false;
    return tu_dma_payload(card, command->kernel_addr, command->kernel_args,
                          command->grid_dim[0],
                          !!(command->flags & GPGPU_CMD_FLAG_DMA_FROM_VRAM),
                          true);
}

#if TU_HAS_UNIT_22
static bool tu_wait_dma(TuDeviceState *card, uint32_t token)
{
    TuWorkerWaitFault wait;
    TuVmConfig *config;
    GPGPUCommand shape = {.version = GPGPU_CMD_VERSION,
                          .opcode = GPGPU_CMD_DMA};
    uint64_t l1_at, l1, l2_at, l2, backing;

    tu_worker_wait_read(&card->workers, &wait);
    if (!wait.valid || wait.token != token ||
        wait.reset_generation != card->reset_generation ||
        wait.fault.context >= TU_VM_MAX_CONTEXTS ||
        wait.fault.reason != TU_VM_REASON_MANAGED ||
        (wait.fault.access != TU_VM_ACCESS_R &&
         wait.fault.access != TU_VM_ACCESS_W))
        return false;
    config = &card->vm_config[wait.fault.context];
    if (!config->enabled || !config->generation ||
        config->root > TU_BAR2_SIZE - TU_VM_TABLE_ALIGN)
        return false;
    l1_at = config->root + ((uint64_t)(wait.fault.va >> 24) * 8U);
    if (!tu_memory_load64(&card->memory, l1_at, &l1) ||
        !(l1 & TU_VM_PTE_VALID) || (l1 & TU_VM_PTE_LEAF))
        return false;
    l2_at = (l1 & TU_VM_L1_OFFSET_MASK) +
            (((wait.fault.va >> TU_VM_PAGE_SHIFT) & 0xffU) * 8U);
    if (!tu_memory_load64(&card->memory, l2_at, &l2) ||
        (l2 & (TU_VM_PTE_VALID | TU_VM_PTE_R | TU_VM_PTE_W |
               TU_VM_PTE_X)) ||
        (l2 & (TU_VM_PTE_MANAGED | TU_VM_PTE_LEAF)) !=
            (TU_VM_PTE_MANAGED | TU_VM_PTE_LEAF) ||
        (l2 & ~(TU_VM_L2_OFFSET_MASK | TU_VM_PTE_MANAGED |
                TU_VM_PTE_LEAF)))
        return false;
    backing = l2 & TU_VM_L2_OFFSET_MASK;
    if (backing > TU_BAR2_SIZE - (1U << TU_VM_PAGE_SHIFT) ||
        card->wait_dma_offset < backing ||
        card->wait_dma_offset - backing >= (1U << TU_VM_PAGE_SHIFT) ||
        card->wait_dma_bytes > (1U << TU_VM_PAGE_SHIFT) -
                               (card->wait_dma_offset - backing))
        return false;
    shape.kernel_addr = card->wait_dma_guest;
    shape.kernel_args = card->wait_dma_offset;
    shape.grid_dim[0] = card->wait_dma_bytes;
    if (!tu_dma_shape_valid(card, &shape, false))
        return false;
    return tu_dma_payload(card, shape.kernel_addr, shape.kernel_args,
                          shape.grid_dim[0], false, false);
}
#endif

#if TU_STAGE >= 16
static bool tu_d2d_shape_valid(const TuDeviceState *card,
                               const GPGPUCommand *command)
{
    uint32_t bytes = command->grid_dim[0];
    uint64_t source = command->kernel_addr;
    uint64_t destination = command->kernel_args;

    return command->version == GPGPU_CMD_VERSION &&
           command->opcode == GPGPU_CMD_D2D &&
           (uint32_t)(command->seqno >> 32) ==
               card->reset_generation &&
           (command->flags & GPGPU_CMD_FLAG_VM) &&
           !(command->flags & ~(GPGPU_CMD_FLAG_VM | 0xffU)) &&
           (command->flags & 0xffU) < TU_VM_MAX_CONTEXTS &&
           bytes && bytes <= TU_DMA_PAGE &&
           source >= GPGPU_VM_PAGE_SIZE &&
           destination >= GPGPU_VM_PAGE_SIZE &&
           source < 0x100000000ULL && destination < 0x100000000ULL &&
           bytes <= 0x100000000ULL - source &&
           bytes <= 0x100000000ULL - destination &&
           bytes <= GPGPU_VM_PAGE_SIZE -
                    (source & (GPGPU_VM_PAGE_SIZE - 1U)) &&
           bytes <= GPGPU_VM_PAGE_SIZE -
                    (destination & (GPGPU_VM_PAGE_SIZE - 1U)) &&
           !command->grid_dim[1] && !command->grid_dim[2] &&
           !command->block_dim[0] && !command->block_dim[1] &&
           !command->block_dim[2] && !command->shared_mem_size;
}

static bool tu_d2d_command(TuDeviceState *card, const GPGPUCommand *command
#if TU_STAGE >= 17
                            , const TuVmSnapshot *admitted_snapshot
#endif
                            )
{
    TuVmSnapshot snapshot;
    TuVmFault fault = {0};
    uint64_t source, destination;
    const uint32_t bytes = command->grid_dim[0];
    TuVmRun vm;

#if TU_STAGE >= 17
    snapshot = *admitted_snapshot;
#else
    memset(&card->vm_fault, 0, sizeof(card->vm_fault));
    if (!tu_vm_capture(card->vm_config, command->flags,
                       TU_BAR2_SIZE, &snapshot, &fault)) {
        card->vm_fault = fault;
        return false;
    }
#endif
    vm = (TuVmRun){.vram = card->vram_ptr,
                    .vram_size = TU_BAR2_SIZE,
#if TU_HAS_LOCKED_VRAM
                    .memory = &card->memory,
#endif
                    .snapshot = &snapshot,
                    .tlb = NULL,
                    .fault = &fault,
                    .counts = NULL};
    if (!tu_vm_translate(&vm, command->kernel_addr, bytes,
                         TU_VM_ACCESS_R, true, &source) ||
        !tu_vm_translate(&vm, command->kernel_args, bytes,
                         TU_VM_ACCESS_W, true, &destination)) {
        card->vm_fault = fault;
        return false;
    }
    /* A malformed private descriptor must never alias its destination. */
    if (source < destination + bytes && destination < source + bytes) {
        card->vm_fault = (TuVmFault){.va = (uint32_t)command->kernel_args,
                                    .context = snapshot.context,
                                    .access = TU_VM_ACCESS_W,
                                    .reason = TU_VM_REASON_RANGE,
                                    .valid = true};
        return false;
    }
#if TU_STAGE >= 17
    tu_copy_trace_begin_payload(card);
#endif
#if TU_HAS_LOCKED_VRAM
    if (!tu_memory_copy(&card->memory, source, destination, bytes))
        return false;
#else
    memcpy(card->vram_ptr + destination, card->vram_ptr + source, bytes);
#endif
    return true;
}
#endif

#if TU_STAGE >= 17
static TuAcceptedCommand *tu_window_at(TuDeviceState *card, uint32_t at)
{
    return &card->window[at % TU_ENGINE_WINDOW_CAPACITY];
}

static void tu_window_retire_prefix(TuDeviceState *card)
{
    while (card->window_used &&
           tu_window_at(card, card->window_first)->done &&
           !card->ring_faulted) {
        TuAcceptedCommand *first = tu_window_at(card, card->window_first);

        card->completed_seq = first->command.seqno;
        *first = (TuAcceptedCommand){0};
        ++card->window_first;
        --card->window_used;
    }
    tu_update_intx(card);
}

#if TU_STAGE >= 20
static bool tu_indirect_load(TuDeviceState *card,
                              const GPGPUCommand *outer, bool copy,
                              TuAcceptedCommand *entry)
{
    uint32_t context = outer->flags & 0xffU;
    uint64_t bytes = (uint64_t)outer->grid_dim[0] * GPGPU_CMD_SIZE;

    if (outer->opcode != GPGPU_CMD_INDIRECT ||
        !(outer->flags & GPGPU_CMD_FLAG_VM) ||
        (outer->flags & ~(GPGPU_CMD_FLAG_VM | 0xffU)) ||
        context >= TU_VM_MAX_CONTEXTS || !outer->kernel_addr ||
        (outer->kernel_addr & (GPGPU_CMD_SIZE - 1U)) ||
#if TU_IOMMU
        outer->kernel_addr < RV_IOMMU_IOVA_BASE ||
        outer->kernel_addr >= RV_IOMMU_IOVA_BASE + RV_IOMMU_IOVA_SIZE ||
        bytes > RV_IOMMU_IOVA_BASE + RV_IOMMU_IOVA_SIZE -
                outer->kernel_addr ||
#else
        outer->kernel_addr < TU_GUEST_RAM_BASE ||
        outer->kernel_addr >= TU_GUEST_RAM_END ||
        bytes > TU_GUEST_RAM_END - outer->kernel_addr ||
#endif
        !outer->grid_dim[0] ||
        outer->grid_dim[0] > GPGPU_IB_MAX_COMMANDS ||
        bytes > TU_DMA_PAGE -
                (outer->kernel_addr & (TU_DMA_PAGE - 1U)) ||
        outer->kernel_args || outer->grid_dim[1] || outer->grid_dim[2] ||
        outer->block_dim[0] || outer->block_dim[1] ||
        outer->block_dim[2] || outer->shared_mem_size ||
        !(pci_get_word(PCI_DEVICE(card)->config + PCI_COMMAND) &
          PCI_COMMAND_MASTER))
        return false;
    if (pci_dma_read(PCI_DEVICE(card), outer->kernel_addr,
                     entry->ib, bytes) != MEMTX_OK)
        return false;
    for (uint32_t i = 0; i < outer->grid_dim[0]; ++i) {
        const GPGPUCommand *inner = &entry->ib[i];

        if (inner->version != GPGPU_CMD_VERSION || inner->seqno)
            return false;
        if (copy) {
            if (inner->opcode != GPGPU_CMD_DMA ||
                !tu_dma_shape_valid(card, inner, true))
                return false;
        } else if (inner->opcode != GPGPU_CMD_DISPATCH ||
                   inner->flags != (GPGPU_CMD_FLAG_VM | context) ||
                   !inner->grid_dim[0] || inner->grid_dim[0] > 16U ||
                   inner->grid_dim[1] != 1U ||
                   inner->grid_dim[2] != 1U ||
                   inner->block_dim[0] < 32U ||
                   inner->block_dim[0] > 128U ||
                   (inner->block_dim[0] & 31U) ||
                   inner->block_dim[1] != 1U ||
                   inner->block_dim[2] != 1U ||
                   inner->shared_mem_size > 4096U ||
                   (inner->kernel_addr & 3U) ||
                   (inner->kernel_args & 3U)) {
            return false;
        }
    }
    entry->ib_count = outer->grid_dim[0];
    entry->ib_cursor = 0;
    entry->indirect = true;
    return true;
}
#endif

static bool tu_window_admit_one(TuDeviceState *card)
{
    GPGPUCommand command;
    TuVmSnapshot snapshot = {0};
    TuVmFault fault = {0};
    TuAcceptedCommand *entry;
    uint32_t engine;
    uint64_t at;
    bool ordered;
#if TU_STAGE >= 20
    bool graph_copy;
#endif

    if (card->window_used == TU_ENGINE_WINDOW_CAPACITY ||
        card->ring_head == card->ring_tail || !card->accepting)
        return false;
    if (card->window_used &&
        tu_window_at(card, card->window_first + card->window_used - 1U)
            ->ordered)
        return false;
    at = card->ring_base +
         (card->ring_head & (card->ring_size - 1U)) * GPGPU_CMD_SIZE;
    if (!tu_memory_read(&card->memory, at, &command, sizeof(command))) {
        tu_fault(card, GPGPU_ERR_RING_FAULT, 0);
        return false;
    }
    ordered = !!(command.flags & TU_CMD_FLAG_ORDERED);
#if TU_STAGE >= 20
    graph_copy = !!(command.flags & TU_CMD_FLAG_GRAPH_COPY);
    command.flags &= ~(TU_CMD_FLAG_ORDERED | TU_CMD_FLAG_GRAPH_COPY);
    if (graph_copy && command.opcode != GPGPU_CMD_INDIRECT) {
        tu_fault(card, GPGPU_ERR_INVALID_CMD, command.seqno);
        return false;
    }
#else
    command.flags &= ~TU_CMD_FLAG_ORDERED;
#endif
    if (ordered && card->window_used)
        return false;
    if (command.version != GPGPU_CMD_VERSION ||
        (uint32_t)(command.seqno >> 32) != card->reset_generation ||
        command.seqno <= card->last_seq) {
        tu_fault(card, GPGPU_ERR_INVALID_CMD, command.seqno);
        return false;
    }
#if TU_STAGE >= 20
    entry = tu_window_at(card, card->window_first + card->window_used);
    *entry = (TuAcceptedCommand){0};
    if (command.opcode == GPGPU_CMD_INDIRECT) {
        if (!ordered || !tu_indirect_load(card, &command,
                                          graph_copy, entry)) {
            tu_fault(card, GPGPU_ERR_INVALID_CMD, command.seqno);
            return false;
        }
        engine = graph_copy ? TU_ENGINE_COPY : TU_ENGINE_COMPUTE;
        if (!graph_copy &&
            !tu_vm_capture(card->vm_config, command.flags,
                           TU_BAR2_SIZE, &snapshot, &fault)) {
            card->vm_fault = fault;
            tu_fault(card, GPGPU_ERR_KERNEL_FAULT | GPGPU_ERR_PAGE_FAULT,
                     command.seqno);
            return false;
        }
    } else
#endif
    if (command.opcode == GPGPU_CMD_DISPATCH) {
        if (command.flags &&
            (!(command.flags & GPGPU_CMD_FLAG_VM) ||
             (command.flags & ~(GPGPU_CMD_FLAG_VM | 0xffU)) ||
             (command.flags & 0xffU) >= TU_VM_MAX_CONTEXTS)) {
            tu_fault(card, GPGPU_ERR_INVALID_CMD, command.seqno);
            return false;
        }
        engine = TU_ENGINE_COMPUTE;
        if (!tu_vm_capture(card->vm_config, command.flags, TU_BAR2_SIZE,
                           &snapshot, &fault)) {
            card->vm_fault = fault;
            tu_fault(card, GPGPU_ERR_KERNEL_FAULT | GPGPU_ERR_PAGE_FAULT,
                     command.seqno);
            return false;
        }
    } else if (command.opcode == GPGPU_CMD_DMA ||
               command.opcode == GPGPU_CMD_D2D) {
        engine = TU_ENGINE_COPY;
        if (command.opcode == GPGPU_CMD_DMA) {
            if (!tu_dma_shape_valid(card, &command, true)) {
                tu_fault(card, GPGPU_ERR_DMA_FAULT, command.seqno);
                return false;
            }
        } else {
            if (!tu_d2d_shape_valid(card, &command)) {
                tu_fault(card, GPGPU_ERR_INVALID_CMD, command.seqno);
                return false;
            }
            if (!tu_vm_capture(card->vm_config, command.flags, TU_BAR2_SIZE,
                               &snapshot, &fault)) {
                card->vm_fault = fault;
                tu_fault(card, GPGPU_ERR_DMA_FAULT | GPGPU_ERR_PAGE_FAULT,
                         command.seqno);
                return false;
            }
        }
    } else {
        tu_fault(card, GPGPU_ERR_INVALID_CMD, command.seqno);
        return false;
    }
    if (card->engine_accepted[engine] == UINT64_MAX) {
        tu_fault(card, GPGPU_ERR_INVALID_CMD, command.seqno);
        return false; /* An ordinal wrap must not alias an old trace. */
    }
#if TU_STAGE < 20
    entry = tu_window_at(card, card->window_first + card->window_used);
    *entry = (TuAcceptedCommand){0};
#endif
    entry->command = command;
    entry->vm_snapshot = snapshot;
    entry->engine = engine;
    entry->engine_seq = card->engine_accepted[engine] + 1U;
    entry->ordered = ordered;
    ++card->engine_accepted[engine];
    ++card->window_used;
    if (card->window_used > card->window_high_water)
        card->window_high_water = card->window_used;
    ++card->ring_head;
    card->last_seq = command.seqno;
    return true;
}

static int32_t tu_window_next_engine(TuDeviceState *card, uint32_t engine)
{
    for (uint32_t i = 0; i < card->window_used; ++i) {
        uint32_t index = (card->window_first + i) %
                         TU_ENGINE_WINDOW_CAPACITY;
        TuAcceptedCommand *entry = &card->window[index];

        if (entry->engine == engine && !entry->started)
            return index;
    }
    return -1;
}

static void tu_window_start_compute(TuDeviceState *card)
{
    int32_t index = tu_window_next_engine(card, TU_ENGINE_COMPUTE);
    TuAcceptedCommand *entry;

    if (card->dispatch_inflight || index < 0 || card->ring_faulted)
        return;
    entry = &card->window[index];
#if TU_STAGE >= 20
    GPGPUCommand current = entry->indirect ?
                           entry->ib[entry->ib_cursor] : entry->command;

    if (entry->indirect)
        current.seqno = entry->command.seqno;
#endif
    memset(&card->simt_stats, 0, sizeof(card->simt_stats));
    memset(&card->vm_counts, 0, sizeof(card->vm_counts));
    if (!tu_worker_submit(&card->workers,
#if TU_STAGE >= 20
                          &current,
#else
                          &entry->command,
#endif
                          &entry->vm_snapshot, card->reset_generation,
                          entry->engine_seq)) {
        tu_fault(card, GPGPU_ERR_KERNEL_FAULT, entry->command.seqno);
        return;
    }
    entry->started = true;
    card->active_index[TU_ENGINE_COMPUTE] = index;
    card->dispatch_inflight = true;
    card->inflight_seq = entry->command.seqno;
}

static void tu_window_run_copy(TuDeviceState *card)
{
    int32_t index = tu_window_next_engine(card, TU_ENGINE_COPY);
    TuAcceptedCommand *entry;
    TuEngineTrace trace;
    bool passed;

    if (card->copy_inflight || index < 0 || card->ring_faulted)
        return;
    entry = &card->window[index];
    entry->started = true;
    card->active_index[TU_ENGINE_COPY] = index;
    card->copy_inflight = true;
    trace = (TuEngineTrace){.reset_generation = card->reset_generation,
                            .engine = TU_ENGINE_COPY,
                            .engine_seq = entry->engine_seq,
                            .global_seq = entry->command.seqno,
                            .status = TU_ENGINE_TRACE_INVALID};
    tu_copy_trace_publish(card, &trace);
#if TU_STAGE >= 20
    if (entry->indirect) {
        passed = true;
        while (entry->ib_cursor < entry->ib_count) {
            GPGPUCommand current = entry->ib[entry->ib_cursor];

            current.seqno = entry->command.seqno;
            if (!tu_dma_command(card, &current)) {
                passed = false;
                break;
            }
            ++entry->ib_cursor;
        }
    } else
#endif
    passed = entry->command.opcode == GPGPU_CMD_DMA ?
             tu_dma_command(card, &entry->command) :
             tu_d2d_command(card, &entry->command, &entry->vm_snapshot);
    trace = card->copy_trace;
    if (trace.begin_ns)
        trace.end_ns = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    trace.status = passed ? TU_ENGINE_TRACE_DONE :
                            TU_ENGINE_TRACE_FAILED;
    tu_copy_trace_publish(card, &trace);
    card->copy_inflight = false;
    card->active_index[TU_ENGINE_COPY] = -1;
    entry->done = true;
    if (!passed) {
        tu_fault(card, entry->command.opcode == GPGPU_CMD_D2D ?
                 GPGPU_ERR_DMA_FAULT | GPGPU_ERR_PAGE_FAULT :
                 GPGPU_ERR_DMA_FAULT, entry->command.seqno);
        return;
    }
    card->engine_done[TU_ENGINE_COPY] = entry->engine_seq;
    card->irq_status |= GPGPU_IRQ_DMA_DONE;
    tu_window_retire_prefix(card);
}

static void tu_ring_tick_dual(void *opaque)
{
    TuDeviceState *card = opaque;
    uint32_t previous_head = card->ring_head;
    uint64_t previous_copy_done = card->engine_done[TU_ENGINE_COPY];

    if (card->ring_faulted || !tu_ring_configured(card) ||
        (uint32_t)(card->ring_tail - card->ring_head) > card->ring_size) {
        if (!card->ring_faulted)
            tu_fault(card, GPGPU_ERR_RING_FAULT, 0);
        return;
    }
    while (tu_window_admit_one(card))
        ;
    tu_window_start_compute(card);
    tu_window_run_copy(card);
    if (!card->ring_faulted &&
        (tu_window_next_engine(card, TU_ENGINE_COPY) >= 0 ||
         (card->ring_head != card->ring_tail &&
          (card->ring_head != previous_head ||
           card->engine_done[TU_ENGINE_COPY] != previous_copy_done))))
        qemu_bh_schedule(card->ring_bh);
}
#endif

#if TU_STAGE >= 9
static void tu_dispatch_complete(void *opaque)
{
    TuDeviceState *card = opaque;
    TuSimtStats stats;
    bool faulted;
#if TU_STAGE >= 14
    TuVmFault vm_fault;
    TuVmCounts vm_counts;
#endif

    if (!card->dispatch_inflight ||
        !tu_worker_take_result(&card->workers, &faulted, &stats
#if TU_STAGE >= 14
                               , &vm_fault, &vm_counts
#endif
                               ))
        return;
#if TU_STAGE >= 22
    if (card->cycle && card->cycle->closed &&
        !tu_cycle_flush(card->cycle))
        error_report("U47 Cycle capture publication failed for device %u",
                     card->cycle->device_id);
#endif
    card->dispatch_inflight = false;
#if TU_STAGE >= 17
    if (card->active_index[TU_ENGINE_COMPUTE] >= 0) {
        TuAcceptedCommand *entry =
            &card->window[card->active_index[TU_ENGINE_COMPUTE]];

        entry->done = true;
        card->active_index[TU_ENGINE_COMPUTE] = -1;
        if (!card->ring_faulted && !faulted) {
            TuEngineTrace compute_trace;

            tu_worker_trace_read(&card->workers, &compute_trace);
            if (card->copy_trace.reset_generation ==
                    card->reset_generation &&
                card->copy_trace.status == TU_ENGINE_TRACE_DONE &&
                compute_trace.status == TU_ENGINE_TRACE_DONE &&
                card->copy_trace.global_seq > 0 &&
                card->copy_trace.global_seq >
                    compute_trace.global_seq &&
                compute_trace.begin_ns < card->copy_trace.end_ns &&
                card->copy_trace.begin_ns < compute_trace.end_ns &&
                card->copy_trace.end_ns < compute_trace.end_ns &&
                card->overlap_count != UINT32_MAX)
                ++card->overlap_count;
#if TU_STAGE >= 20
            if (entry->indirect &&
                entry->ib_cursor + 1U < entry->ib_count) {
                ++entry->ib_cursor;
                entry->started = false;
                entry->done = false;
                qemu_bh_schedule(card->ring_bh);
                return; /* Outer seq remains pending across inner kernels. */
            }
            if (entry->indirect)
                ++entry->ib_cursor;
#endif
            card->engine_done[TU_ENGINE_COMPUTE] = entry->engine_seq;
            card->simt_stats = stats;
            card->vm_counts = vm_counts;
            if (vm_fault.valid)
                card->vm_fault = vm_fault;
            card->irq_status |= GPGPU_IRQ_KERNEL_DONE;
            tu_window_retire_prefix(card);
        } else if (!card->ring_faulted) {
            if (vm_fault.valid)
                card->vm_fault = vm_fault;
            tu_fault(card, GPGPU_ERR_KERNEL_FAULT |
                           (vm_fault.valid ? GPGPU_ERR_PAGE_FAULT : 0),
                     entry->command.seqno);
        }
    }
    if (!card->ring_faulted)
        qemu_bh_schedule(card->ring_bh);
    return;
#endif
    /* Another asynchronous MMIO error may have faulted the ring while the
     * workers ran. Its first fault remains authoritative; no late success. */
    if (card->ring_faulted)
        return;
    card->simt_stats = stats;
#if TU_STAGE >= 14
    card->vm_counts = vm_counts;
    if (vm_fault.valid)
        card->vm_fault = vm_fault;
#endif
    if (faulted) {
        tu_fault(card, GPGPU_ERR_KERNEL_FAULT
#if TU_STAGE >= 14
                  | (vm_fault.valid ? GPGPU_ERR_PAGE_FAULT : 0)
#endif
                  , card->inflight_seq);
        return;
    }
    card->irq_status |= GPGPU_IRQ_KERNEL_DONE;
    card->last_seq = card->inflight_seq;
    card->completed_seq = card->inflight_seq;
    tu_update_intx(card);
    if (card->ring_head != card->ring_tail)
        qemu_bh_schedule(card->ring_bh);
}
#endif

static void tu_ring_tick(void *opaque)
{
#if TU_STAGE < 17
    TuDeviceState *card = opaque;
#endif

#if TU_STAGE >= 17
    tu_ring_tick_dual(opaque);
#else
#if TU_STAGE >= 9
    if (card->dispatch_inflight)
        return;
#endif
    if (card->ring_faulted || !tu_ring_configured(card) ||
        (uint32_t)(card->ring_tail - card->ring_head) >
            card->ring_size) {
        if (!card->ring_faulted) {
            tu_fault(card, GPGPU_ERR_RING_FAULT, 0);
        }
        return;
    }
    while (card->ring_head != card->ring_tail) {
        GPGPUCommand command;
        uint64_t at = card->ring_base +
                      (card->ring_head & (card->ring_size - 1U)) *
                      GPGPU_CMD_SIZE;

#if TU_HAS_LOCKED_VRAM
        if (!tu_memory_read(&card->memory, at, &command,
                            sizeof(command))) {
            tu_fault(card, GPGPU_ERR_RING_FAULT, 0);
            return;
        }
#else
        memcpy(&command, card->vram_ptr + at, sizeof(command));
#endif
        card->ring_head++;
#if TU_STAGE >= 4
        if (command.version != GPGPU_CMD_VERSION ||
            command.seqno <= card->last_seq) {
            tu_fault(card, GPGPU_ERR_INVALID_CMD, command.seqno);
            return;
        }
        if (command.opcode == GPGPU_CMD_DISPATCH) {
            memset(&card->simt_stats, 0, sizeof(card->simt_stats));
#if TU_STAGE >= 14
            TuVmSnapshot snapshot;
            TuVmFault capture_fault = {0};

            memset(&card->vm_fault, 0, sizeof(card->vm_fault));
            memset(&card->vm_counts, 0, sizeof(card->vm_counts));
            if (command.flags &&
                (!(command.flags & GPGPU_CMD_FLAG_VM) ||
                 (command.flags & ~(GPGPU_CMD_FLAG_VM | 0xffU)) ||
                 (command.flags & 0xffU) >= TU_VM_MAX_CONTEXTS)) {
                tu_fault(card, GPGPU_ERR_INVALID_CMD, command.seqno);
                return;
            }
            if (!tu_vm_capture(card->vm_config, command.flags,
                               TU_BAR2_SIZE, &snapshot, &capture_fault)) {
                card->vm_fault = capture_fault;
                tu_fault(card, GPGPU_ERR_KERNEL_FAULT |
                               GPGPU_ERR_PAGE_FAULT, command.seqno);
                return;
            }
#endif
#if TU_STAGE >= 9
            if (!tu_worker_submit(&card->workers, &command
#if TU_STAGE >= 14
                                  , &snapshot
#endif
#if TU_HAS_UNIT_22
                                  , card->reset_generation
#endif
                                  )) {
                tu_fault(card, GPGPU_ERR_KERNEL_FAULT, command.seqno);
                return;
            }
            card->dispatch_inflight = true;
            card->inflight_seq = command.seqno;
            return; /* Worker completion BH owns the fence and IRQ. */
#else
            if (!tu_simt_execute(card->vram_ptr, TU_BAR2_SIZE, &command,
                                 &card->simt_stats)) {
                tu_fault(card, GPGPU_ERR_KERNEL_FAULT, command.seqno);
                return;
            }
            card->irq_status |= GPGPU_IRQ_KERNEL_DONE;
#endif
        } else
#endif
        if (command.opcode == GPGPU_CMD_DMA) {
            if (!tu_dma_command(card, &command)) {
                tu_fault(card, GPGPU_ERR_DMA_FAULT, command.seqno);
                return;
            }
            card->irq_status |= GPGPU_IRQ_DMA_DONE;
#if TU_STAGE >= 16
        } else if (command.opcode == GPGPU_CMD_D2D) {
            if (!tu_d2d_shape_valid(card, &command)) {
                tu_fault(card, GPGPU_ERR_INVALID_CMD, command.seqno);
                return;
            }
            if (!tu_d2d_command(card, &command)) {
                tu_fault(card, GPGPU_ERR_DMA_FAULT |
                               GPGPU_ERR_PAGE_FAULT, command.seqno);
                return;
            }
            card->irq_status |= GPGPU_IRQ_DMA_DONE;
#endif
        } else {
            tu_fault(card, GPGPU_ERR_INVALID_CMD, command.seqno);
            return;
        }
        card->last_seq = command.seqno;
        card->completed_seq = command.seqno;
        tu_update_intx(card);
    }
#endif
}

static void tu_reset(TuDeviceState *card)
{
#if TU_STAGE >= 17
    if (card->reset_generation == UINT32_MAX) {
        tu_fault(card, GPGPU_ERR_INVALID_CMD, 0);
        return; /* No public ACK can recycle a generation's tickets. */
    }
    card->accepting = false;
#endif
    qemu_bh_cancel(card->ring_bh);
#if TU_STAGE >= 9
    qemu_bh_cancel(card->complete_bh);
    tu_worker_reset(&card->workers); /* Wait without worker reliance on BQL. */
    qemu_bh_cancel(card->complete_bh);
    card->dispatch_inflight = false;
    card->inflight_seq = 0;
#endif
    card->ring_base = 0;
    card->ring_size = 0;
    card->ring_head = 0;
    card->ring_tail = 0;
    card->ring_ctrl = 0;
    card->completed_seq = 0;
    card->fault_seq = 0;
    card->last_seq = 0;
    card->irq_status = 0;
    card->irq_enable = 0;
    card->error_status = 0;
    card->ring_faulted = false;
#if TU_HAS_UNIT_22
    card->wait_dma_guest = 0;
    card->wait_dma_offset = 0;
    card->wait_dma_bytes = 0;
    card->wait_dma_status = 0;
#endif
#if TU_STAGE >= 17
    memset(card->window, 0, sizeof(card->window));
    card->window_first = 0;
    card->window_used = 0;
    card->window_high_water = 0;
    card->overlap_count = 0;
    card->engine_accepted[TU_ENGINE_COPY] = 0;
    card->engine_accepted[TU_ENGINE_COMPUTE] = 0;
    card->engine_done[TU_ENGINE_COPY] = 0;
    card->engine_done[TU_ENGINE_COMPUTE] = 0;
    card->active_index[TU_ENGINE_COPY] = -1;
    card->active_index[TU_ENGINE_COMPUTE] = -1;
    card->copy_inflight = false;
    TuEngineTrace invalid = {.reset_generation =
                                 card->reset_generation + 1U,
                             .engine = TU_ENGINE_COPY,
                             .status = TU_ENGINE_TRACE_INVALID};

    tu_copy_trace_publish(card, &invalid);
    tu_worker_trace_invalidate(&card->workers,
                               card->reset_generation + 1U);
#endif
#if TU_STAGE >= 14
    memset(card->vm_config, 0, sizeof(card->vm_config));
    card->vm_selected = 0;
    card->vm_range_start = 0;
    card->vm_range_pages = 0;
    card->vm_invalidate_serial = 0;
    memset(&card->vm_fault, 0, sizeof(card->vm_fault));
    memset(&card->vm_counts, 0, sizeof(card->vm_counts));
#endif
#if TU_STAGE >= 4
    memset(&card->simt_stats, 0, sizeof(card->simt_stats));
#endif
    card->reset_generation++;
#if TU_STAGE >= 17
    card->accepting = true;
#endif
    tu_update_intx(card);
}
#endif

static uint64_t tu_control_read(void *opaque, hwaddr address, unsigned size)
{
    TuDeviceState *card = opaque;

    (void)size;
#if TU_STAGE >= 17
    if ((address >= TU_REG_COPY_TRACE &&
         address < TU_REG_COPY_TRACE + TU_ENGINE_TRACE_BYTES) ||
        (address >= TU_REG_COMPUTE_TRACE &&
         address < TU_REG_COMPUTE_TRACE + TU_ENGINE_TRACE_BYTES)) {
        TuEngineTrace snapshot;
        uint32_t word;
        uint32_t base = address >= TU_REG_COMPUTE_TRACE ?
                        TU_REG_COMPUTE_TRACE : TU_REG_COPY_TRACE;

        if (base == TU_REG_COMPUTE_TRACE)
            tu_worker_trace_read(&card->workers, &snapshot);
        else
            snapshot = card->copy_trace;
        memcpy(&word, (const uint8_t *)&snapshot + address - base,
               sizeof(word));
        return word;
    }
#endif
    switch (address) {
    case GPGPU_REG_DEV_ID:
        return GPGPU_DEV_ID_VALUE;
    case GPGPU_REG_DEV_VERSION:
        return TU_STAGE_VERSION;
    case GPGPU_REG_DEV_CAPS:
        return 0; /* No extension capability bits are defined for these stages. */
    case GPGPU_REG_VRAM_SIZE_LO:
        return (uint32_t)TU_BAR2_SIZE;
    case GPGPU_REG_VRAM_SIZE_HI:
        return (uint32_t)(TU_BAR2_SIZE >> 32);
    case GPGPU_REG_ERROR_STATUS:
#if TU_STAGE >= 3
        return card->error_status;
    case GPGPU_REG_GLOBAL_STATUS:
#if TU_STAGE >= 17
        if (card->ring_faulted)
            return GPGPU_STATUS_ERROR |
                   ((card->dispatch_inflight || card->copy_inflight) ?
                    GPGPU_STATUS_BUSY : 0);
        return (card->dispatch_inflight || card->copy_inflight) ?
               GPGPU_STATUS_BUSY : GPGPU_STATUS_READY;
#else
        if (card->ring_faulted)
            return GPGPU_STATUS_ERROR
#if TU_STAGE >= 14
                   | (card->dispatch_inflight ? GPGPU_STATUS_BUSY : 0)
#endif
                   ;
#if TU_STAGE >= 9
        if (card->dispatch_inflight)
            return GPGPU_STATUS_BUSY;
#endif
        return GPGPU_STATUS_READY;
#endif
    case GPGPU_REG_IRQ_ENABLE:
        return card->irq_enable;
    case GPGPU_REG_IRQ_STATUS:
        return card->irq_status;
    case GPGPU_REG_RING_BASE_LO:
        return (uint32_t)card->ring_base;
    case GPGPU_REG_RING_BASE_HI:
        return (uint32_t)(card->ring_base >> 32);
    case GPGPU_REG_RING_SIZE:
        return card->ring_size;
    case GPGPU_REG_RING_HEAD:
        return card->ring_head;
    case GPGPU_REG_RING_TAIL:
        return card->ring_tail;
    case GPGPU_REG_RING_CTRL:
        return card->ring_ctrl;
    case GPGPU_REG_COMPLETED_SEQ_LO:
        return (uint32_t)card->completed_seq;
    case GPGPU_REG_COMPLETED_SEQ_HI:
        return (uint32_t)(card->completed_seq >> 32);
    case GPGPU_REG_FAULT_SEQ_LO:
        return (uint32_t)card->fault_seq;
    case GPGPU_REG_FAULT_SEQ_HI:
        return (uint32_t)(card->fault_seq >> 32);
    case GPGPU_REG_RESET_GENERATION:
        return card->reset_generation;
#if TU_STAGE >= 17
    case TU_REG_ENGINE_BUSY:
        return (card->copy_inflight ? 1U : 0U) |
               (card->dispatch_inflight ? 2U : 0U);
    case TU_REG_ENGINE_WINDOW_USED:
        return card->window_used;
    case TU_REG_ENGINE_WINDOW_HIGH_WATER:
        return card->window_high_water;
    case TU_REG_ENGINE_OVERLAP_COUNT:
        return card->overlap_count;
    case TU_REG_COPY_ACCEPTED_LO:
        return (uint32_t)card->engine_accepted[TU_ENGINE_COPY];
    case TU_REG_COPY_ACCEPTED_HI:
        return card->engine_accepted[TU_ENGINE_COPY] >> 32;
    case TU_REG_COPY_DONE_LO:
        return (uint32_t)card->engine_done[TU_ENGINE_COPY];
    case TU_REG_COPY_DONE_HI:
        return card->engine_done[TU_ENGINE_COPY] >> 32;
    case TU_REG_COMPUTE_ACCEPTED_LO:
        return (uint32_t)card->engine_accepted[TU_ENGINE_COMPUTE];
    case TU_REG_COMPUTE_ACCEPTED_HI:
        return card->engine_accepted[TU_ENGINE_COMPUTE] >> 32;
    case TU_REG_COMPUTE_DONE_LO:
        return (uint32_t)card->engine_done[TU_ENGINE_COMPUTE];
    case TU_REG_COMPUTE_DONE_HI:
        return card->engine_done[TU_ENGINE_COMPUTE] >> 32;
#endif
#if TU_STAGE >= 5
    case TU_REG_SIMT_SPLITS:
        return card->simt_stats.splits;
    case TU_REG_SIMT_FULL_MASK_AFTER_SPLIT:
        return card->simt_stats.full_mask_after_split;
    case TU_REG_SIMT_ISSUES:
        return card->simt_stats.issues;
#if TU_STAGE >= 7
    case TU_REG_LOAD_COMPLETIONS:
        return card->simt_stats.load_completions;
    case TU_REG_SCOREBOARD_WAITS:
        return card->simt_stats.scoreboard_waits;
    case TU_REG_OTHER_WARP_PROGRESS:
        return card->simt_stats.other_warp_progress;
    case TU_REG_MODEL_CYCLES:
        return card->simt_stats.model_cycles;
#if TU_STAGE >= 8
    case TU_REG_FP_FLAGS:
        return card->simt_stats.fp_flags;
#endif
#if TU_STAGE >= 9
    case TU_REG_WORKER0_JOBS:
        return tu_worker_jobs(&card->workers, 0);
    case TU_REG_WORKER1_JOBS:
        return tu_worker_jobs(&card->workers, 1);
    case TU_REG_CTA_COMPLETIONS:
        return tu_worker_completions(&card->workers);
    case TU_REG_RESET_ABORTED_DISPATCHES:
        return tu_worker_reset_aborted(&card->workers);
#if TU_STAGE >= 14
    case TU_REG_VM_SELECT:
        return card->vm_selected;
    case TU_REG_VM_ROOT_LO:
        return (uint32_t)card->vm_config[card->vm_selected].root;
    case TU_REG_VM_ROOT_HI:
        return (uint32_t)(card->vm_config[card->vm_selected].root >> 32);
    case TU_REG_VM_GENERATION:
        return card->vm_config[card->vm_selected].generation;
    case TU_REG_VM_CONTROL:
        return card->vm_config[card->vm_selected].enabled ?
               TU_VM_CONTROL_ENABLE : 0;
    case TU_REG_VM_INVALIDATE:
        return card->vm_invalidate_serial;
    case TU_REG_VM_RANGE_START_VA:
        return card->vm_range_start;
    case TU_REG_VM_RANGE_PAGES:
        return card->vm_range_pages;
    case TU_REG_VM_FAULT_VA:
        return card->vm_fault.valid ? card->vm_fault.va : 0;
    case TU_REG_VM_FAULT_CONTEXT:
        return card->vm_fault.valid ? card->vm_fault.context : 0;
    case TU_REG_VM_FAULT_ACCESS:
        return card->vm_fault.valid ? card->vm_fault.access : 0;
    case TU_REG_VM_FAULT_REASON:
        return card->vm_fault.valid ? card->vm_fault.reason : 0;
#if TU_STAGE >= 15
    case TU_REG_VM_TLB_HITS:
        return card->vm_counts.hits;
    case TU_REG_VM_TLB_MISSES:
        return card->vm_counts.misses;
#endif
#if TU_STAGE >= 26
    case TU_REG_FAST_CACHE_SELFTEST:
        return tu_fast_cache_selftest();
    case TU_REG_FAST_CACHE_HITS:
    case TU_REG_FAST_CACHE_MISSES:
    case TU_REG_FAST_CACHE_INVALIDATIONS:
    case TU_REG_FAST_CACHE_ENTRIES: {
        TuFastCacheCounters counts;
        tu_worker_fast_counters(&card->workers, &counts);
        switch (address) {
        case TU_REG_FAST_CACHE_HITS: return counts.hits;
        case TU_REG_FAST_CACHE_MISSES: return counts.misses;
        case TU_REG_FAST_CACHE_INVALIDATIONS: return counts.invalidations;
        default: return counts.entries;
        }
    }
#endif
#if TU_HAS_UNIT_22
    case TU_REG_VM_WAIT_STATE:
    case TU_REG_VM_WAIT_TOKEN:
    case TU_REG_VM_WAIT_SEQ_LO:
    case TU_REG_VM_WAIT_SEQ_HI:
    case TU_REG_VM_WAIT_GENERATION:
    case TU_REG_VM_WAIT_CONTEXT:
    case TU_REG_VM_WAIT_VA:
    case TU_REG_VM_WAIT_PAGE:
    case TU_REG_VM_WAIT_ACCESS: {
        TuWorkerWaitFault wait;

        tu_worker_wait_read(&card->workers, &wait);
        if (!wait.valid)
            return 0;
        switch (address) {
        case TU_REG_VM_WAIT_STATE: return TU_VM_WAITING;
        case TU_REG_VM_WAIT_TOKEN: return wait.token;
        case TU_REG_VM_WAIT_SEQ_LO: return (uint32_t)wait.seqno;
        case TU_REG_VM_WAIT_SEQ_HI: return wait.seqno >> 32;
        case TU_REG_VM_WAIT_GENERATION: return wait.reset_generation;
        case TU_REG_VM_WAIT_CONTEXT: return wait.fault.context;
        case TU_REG_VM_WAIT_VA: return wait.fault.va;
        case TU_REG_VM_WAIT_PAGE:
            return wait.fault.va & ~((1U << TU_VM_PAGE_SHIFT) - 1U);
        case TU_REG_VM_WAIT_ACCESS: return wait.fault.access;
        }
        return 0;
    }
    case TU_REG_VM_WAIT_DMA_GUEST_LO:
        return (uint32_t)card->wait_dma_guest;
    case TU_REG_VM_WAIT_DMA_GUEST_HI:
        return card->wait_dma_guest >> 32;
    case TU_REG_VM_WAIT_DMA_OFFSET_LO:
        return (uint32_t)card->wait_dma_offset;
    case TU_REG_VM_WAIT_DMA_OFFSET_HI:
        return card->wait_dma_offset >> 32;
    case TU_REG_VM_WAIT_DMA_BYTES:
        return card->wait_dma_bytes;
    case TU_REG_VM_WAIT_DMA_STATUS:
        return card->wait_dma_status;
#endif
#endif
#endif
#endif
#endif
#else
        return card->unsupported_writes ? GPGPU_ERR_INVALID_CMD : 0;
#endif
    default:
        return 0;
    }
}

#if TU_STAGE >= 3
static void tu_control_write(void *opaque, hwaddr address,
                             uint64_t value, unsigned size)
{
    TuDeviceState *card = opaque;
    uint32_t word = value;

    (void)size;
    switch (address) {
    case GPGPU_REG_GLOBAL_CTRL:
        if (word & GPGPU_CTRL_RESET) {
            tu_reset(card);
        }
        break;
#if TU_HAS_UNIT_22
    case TU_REG_VM_WAIT_INVALIDATE:
        (void)tu_worker_wait_invalidate(&card->workers, word);
        break;
    case TU_REG_VM_WAIT_RESUME:
        (void)tu_worker_wait_resume(&card->workers, word, false);
        break;
    case TU_REG_VM_WAIT_ABORT:
        (void)tu_worker_wait_resume(&card->workers, word, true);
        break;
    case TU_REG_VM_WAIT_DMA_GUEST_LO:
        card->wait_dma_guest = (card->wait_dma_guest & ~0xffffffffULL) | word;
        break;
    case TU_REG_VM_WAIT_DMA_GUEST_HI:
        card->wait_dma_guest = (card->wait_dma_guest & 0xffffffffULL) |
                               ((uint64_t)word << 32);
        break;
    case TU_REG_VM_WAIT_DMA_OFFSET_LO:
        card->wait_dma_offset = (card->wait_dma_offset & ~0xffffffffULL) | word;
        break;
    case TU_REG_VM_WAIT_DMA_OFFSET_HI:
        card->wait_dma_offset = (card->wait_dma_offset & 0xffffffffULL) |
                                ((uint64_t)word << 32);
        break;
    case TU_REG_VM_WAIT_DMA_BYTES:
        card->wait_dma_bytes = word;
        break;
    case TU_REG_VM_WAIT_DMA_EXEC:
        card->wait_dma_status = tu_wait_dma(card, word) ?
                                TU_VM_WAIT_DMA_OK : TU_VM_WAIT_DMA_FAILED;
        break;
#endif
    case GPGPU_REG_IRQ_ENABLE:
        card->irq_enable = word & (GPGPU_IRQ_DMA_DONE | GPGPU_IRQ_ERROR
#if TU_STAGE >= 4
                                   | GPGPU_IRQ_KERNEL_DONE
#endif
                                   );
        tu_update_intx(card);
        break;
    case GPGPU_REG_IRQ_ACK:
        card->irq_status &= ~word;
        tu_update_intx(card);
        break;
    case GPGPU_REG_RING_BASE_LO:
        if ((card->ring_ctrl & GPGPU_RING_ENABLE) &&
            (uint32_t)card->ring_base != word) {
            tu_fault(card, GPGPU_ERR_RING_FAULT, 0);
            break;
        }
        card->ring_base = (card->ring_base & 0xffffffff00000000ULL) | word;
        break;
    case GPGPU_REG_RING_BASE_HI:
        if ((card->ring_ctrl & GPGPU_RING_ENABLE) &&
            (uint32_t)(card->ring_base >> 32) != word) {
            tu_fault(card, GPGPU_ERR_RING_FAULT, 0);
            break;
        }
        card->ring_base = (card->ring_base & 0xffffffffULL) |
                          ((uint64_t)word << 32);
        break;
    case GPGPU_REG_RING_SIZE:
        if ((card->ring_ctrl & GPGPU_RING_ENABLE) &&
            card->ring_size != word) {
            tu_fault(card, GPGPU_ERR_RING_FAULT, 0);
            break;
        }
        card->ring_size = word;
        break;
    case GPGPU_REG_RING_TAIL:
        if (!tu_ring_configured(card) ||
            (uint32_t)(card->ring_tail - card->ring_head) >
                card->ring_size ||
            (uint32_t)(word - card->ring_tail) > 0x7fffffffU ||
            (uint32_t)(word - card->ring_tail) >
                card->ring_size -
                (uint32_t)(card->ring_tail - card->ring_head)) {
            tu_fault(card, GPGPU_ERR_RING_FAULT, 0);
            break;
        }
        card->ring_tail = word;
        break;
    case GPGPU_REG_RING_CTRL:
        if ((card->ring_ctrl & GPGPU_RING_ENABLE) &&
            word != card->ring_ctrl) {
            tu_fault(card, GPGPU_ERR_RING_FAULT, 0);
            break;
        }
        card->ring_ctrl = word & GPGPU_RING_ENABLE;
        break;
#if TU_STAGE >= 14
    case TU_REG_VM_SELECT:
    case TU_REG_VM_ROOT_LO:
    case TU_REG_VM_ROOT_HI:
    case TU_REG_VM_GENERATION:
    case TU_REG_VM_CONTROL:
    case TU_REG_VM_INVALIDATE:
    case TU_REG_VM_RANGE_START_VA:
    case TU_REG_VM_RANGE_PAGES:
        tu_vm_config_write(card, address, word);
        break;
#endif
    default:
        tu_fault(card, GPGPU_ERR_INVALID_CMD, 0);
        break;
    }
}

static void tu_doorbell_write(void *opaque, hwaddr address,
                              uint64_t value, unsigned size)
{
    TuDeviceState *card = opaque;

    if (address || size != 4 || value != 1 ||
        !tu_ring_configured(card) || card->ring_faulted ||
        (uint32_t)(card->ring_tail - card->ring_head) > card->ring_size) {
        tu_fault(card, GPGPU_ERR_RING_FAULT | GPGPU_ERR_INVALID_CMD, 0);
        return;
    }
    qemu_bh_schedule(card->ring_bh);
}
#endif

#if TU_STAGE < 3
static void tu_unsupported_write(void *opaque, hwaddr address,
                                 uint64_t value, unsigned size)
{
    TuDeviceState *card = opaque;

    card->unsupported_writes++;
    qemu_log_mask(LOG_GUEST_ERROR,
                  "tu-device S%02d: unsupported MMIO write offset=0x%llx "
                  "value=0x%llx size=%u\n", TU_STAGE,
                  (unsigned long long)address, (unsigned long long)value,
                  size);
}
#endif

static const MemoryRegionOps tu_control_ops = {
    .read = tu_control_read,
#if TU_STAGE >= 3
    .write = tu_control_write,
#else
    .write = tu_unsupported_write,
#endif
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static uint64_t tu_unbacked_read(void *opaque, hwaddr address, unsigned size)
{
    (void)opaque;
    (void)address;
    (void)size;
    return 0;
}

#if TU_HAS_LOCKED_VRAM
/* BAR2 remains byte-for-byte VRAM, but CPU PTE publication must share the
 * exact stripe lock used by worker walks and DMA.  No lock spans PCI DMA. */
static uint64_t tu_vram_read(void *opaque, hwaddr address, unsigned size)
{
    TuDeviceState *card = opaque;
    uint8_t bytes[8] = {0};
    uint64_t value = 0;

    if ((size != 1U && size != 2U && size != 4U && size != 8U) ||
        address > TU_BAR2_SIZE || size > TU_BAR2_SIZE - address ||
        !tu_memory_read(&card->memory, address, bytes, size)) {
        qemu_log_mask(LOG_GUEST_ERROR, "tu-device: invalid BAR2 read\n");
        return 0;
    }
    for (unsigned i = 0; i < size; ++i)
        value |= (uint64_t)bytes[i] << (8U * i);
    return value;
}

static void tu_vram_write(void *opaque, hwaddr address,
                          uint64_t value, unsigned size)
{
    TuDeviceState *card = opaque;
    uint8_t bytes[8];

    if ((size != 1U && size != 2U && size != 4U && size != 8U) ||
        address > TU_BAR2_SIZE || size > TU_BAR2_SIZE - address) {
        qemu_log_mask(LOG_GUEST_ERROR, "tu-device: invalid BAR2 write\n");
        return;
    }
    for (unsigned i = 0; i < size; ++i)
        bytes[i] = (uint8_t)(value >> (8U * i));
    if (!tu_memory_write(&card->memory, address, bytes, size))
        qemu_log_mask(LOG_GUEST_ERROR, "tu-device: rejected BAR2 write\n");
}

static const MemoryRegionOps tu_vram_ops = {
    .read = tu_vram_read,
    .write = tu_vram_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 8 },
};
#endif

#if TU_STAGE >= 3
static const MemoryRegionOps tu_doorbell_ops = {
    .read = tu_unbacked_read,
    .write = tu_doorbell_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};
#else
static const MemoryRegionOps tu_unbacked_ops = {
    .read = tu_unbacked_read,
    .write = tu_unsupported_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
};
#endif

static void tu_device_realize(PCIDevice *pdev, Error **errp)
{
    TuDeviceState *card = TU_DEVICE(pdev);

    memory_region_init_io(&card->control, OBJECT(card), &tu_control_ops,
                          card, "tu-control", TU_BAR0_SIZE);
    pci_register_bar(pdev, 0, PCI_BASE_ADDRESS_SPACE_MEMORY |
                     PCI_BASE_ADDRESS_MEM_TYPE_64, &card->control);

#if TU_STAGE >= 2
    /* QEMU allocates sparse/lazy RAM; do not memset the 4 GiB BAR. */
#if TU_HAS_LOCKED_VRAM
    if (!memory_region_init_ram(&card->vram_backing, OBJECT(card),
                                "tu-vram-backing", TU_BAR2_SIZE, errp)) {
        return;
    }
    memory_region_init_io(&card->vram, OBJECT(card), &tu_vram_ops,
                          card, "tu-vram", TU_BAR2_SIZE);
#else
    if (!memory_region_init_ram(&card->vram, OBJECT(card), "tu-vram",
                                TU_BAR2_SIZE, errp)) {
        return;
    }
#endif
#if TU_STAGE >= 3
#if TU_HAS_LOCKED_VRAM
    card->vram_ptr = memory_region_get_ram_ptr(&card->vram_backing);
    tu_memory_init(&card->memory, card->vram_ptr, TU_BAR2_SIZE);
#else
    card->vram_ptr = memory_region_get_ram_ptr(&card->vram);
#endif
    card->ring_bh = qemu_bh_new(tu_ring_tick, card);
#if TU_STAGE >= 9
    card->complete_bh = qemu_bh_new(tu_dispatch_complete, card);
#if TU_STAGE >= 22
#if TU_TRACE
    card->cycle = tu_cycle_create(PCI_SLOT(pdev->devfn) - 1U);
#endif
#endif
    tu_worker_init(&card->workers, card->vram_ptr, TU_BAR2_SIZE,
                   card->complete_bh
#if TU_HAS_LOCKED_VRAM
                   , &card->memory
#endif
#if TU_STAGE >= 22
                   , card->cycle
#endif
                   );
#endif
#endif
#else
    memory_region_init_io(&card->vram, OBJECT(card), &tu_unbacked_ops,
                          card, "tu-vram-unimplemented", TU_BAR2_SIZE);
#endif
    pci_register_bar(pdev, 2, PCI_BASE_ADDRESS_SPACE_MEMORY |
                     PCI_BASE_ADDRESS_MEM_TYPE_64 |
                     PCI_BASE_ADDRESS_MEM_PREFETCH, &card->vram);

#if TU_STAGE >= 3
    memory_region_init_io(&card->doorbell, OBJECT(card), &tu_doorbell_ops,
                          card, "tu-doorbell", TU_BAR4_SIZE);
#else
    memory_region_init_io(&card->doorbell, OBJECT(card), &tu_unbacked_ops,
                          card, "tu-doorbell-unimplemented", TU_BAR4_SIZE);
#endif
    pci_register_bar(pdev, 4, PCI_BASE_ADDRESS_SPACE_MEMORY,
                     &card->doorbell);
    pdev->config[PCI_INTERRUPT_PIN] = 1;
}

#if TU_STAGE >= 3
static void tu_device_exit(PCIDevice *pdev)
{
    TuDeviceState *card = TU_DEVICE(pdev);

#if TU_STAGE >= 9
    qemu_bh_cancel(card->complete_bh);
    tu_worker_shutdown(&card->workers);
#if TU_STAGE >= 22
    if (card->cycle && card->cycle->closed &&
        !tu_cycle_flush(card->cycle))
        error_report("U47 Cycle capture exit publication failed for device %u",
                     card->cycle->device_id);
    tu_cycle_destroy(card->cycle);
#endif
#if TU_HAS_LOCKED_VRAM
    tu_memory_destroy(&card->memory);
#endif
    qemu_bh_cancel(card->complete_bh);
    qemu_bh_delete(card->complete_bh);
    card->complete_bh = NULL;
#endif
    qemu_bh_cancel(card->ring_bh);
    qemu_bh_delete(card->ring_bh);
    card->ring_bh = NULL;
    pci_irq_deassert(pdev);
}
#endif

static void tu_device_class_init(ObjectClass *klass, const void *data)
{
    PCIDeviceClass *pci = PCI_DEVICE_CLASS(klass);
    DeviceClass *device = DEVICE_CLASS(klass);

    (void)data;
    pci->realize = tu_device_realize;
#if TU_STAGE >= 3
    pci->exit = tu_device_exit;
#endif
    pci->vendor_id = GPGPU_VENDOR_ID;
    pci->device_id = GPGPU_DEVICE_ID;
    pci->revision = 1;
    pci->class_id = PCI_CLASS_DISPLAY_3D;
    device->desc = "RVOS staged development GPGPU endpoint";
}

static const TypeInfo tu_device_type = {
    .name = TYPE_TU_DEVICE,
    .parent = TYPE_PCI_DEVICE,
    .instance_size = sizeof(TuDeviceState),
    .class_init = tu_device_class_init,
    .interfaces = (InterfaceInfo[]) {
        { INTERFACE_PCIE_DEVICE },
        { }
    },
};

static void tu_device_register(void)
{
    type_register_static(&tu_device_type);
}

type_init(tu_device_register)
