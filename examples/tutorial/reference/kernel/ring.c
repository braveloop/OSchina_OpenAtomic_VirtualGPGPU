#include "tu_contract.h"
#if TU_HAS_UNIT_22 || TU_IOMMU
#include "tu_uapi.h"
#endif
#include <rvos/os.h>
#include <rvos/mmio.h>
#if TU_IOMMU
#include "iommu.h"
#include "tu_engine_abi.h"
#endif

static u64 tu_read64(const TuRing *ring, u32 low, u32 high);
static volatile u32 *tu_reg(const TuRing *ring, u32 offset);

#if TU_IOMMU
#if TU_HAS_UNIT_36
#define TU_IOMMU_OP_CAPACITY (TU_RING_ENTRIES + TU_ENGINE_WINDOW_CAPACITY)
#else
#define TU_IOMMU_OP_CAPACITY TU_RING_ENTRIES
#endif
#define TU_IOMMU_OP_MAPS (GPGPU_IB_MAX_COMMANDS + 1U)

typedef struct {
    TuIommuMap *maps[TU_IOMMU_OP_MAPS];
    DmaBuffer clone;
    u64 seqno;
#if TU_HAS_UNIT_36
    u64 engine_seq;
    u32 engine;
#endif
    u32 count;
    u32 generation;
    bool active;
} TuIommuOp;

/* Card-owned: a temporary TuRing handle must not own accepted DMA pages. */
static TuIommuOp tu_iommu_ops[TU_CARD_COUNT][TU_IOMMU_OP_CAPACITY];
#if TU_HAS_UNIT_41
typedef struct {
    GPGPUCommand commands[8];
    TuIommuOp *ops[8];
} TuIommuBatch;
static TuIommuBatch tu_iommu_batch[TU_CARD_COUNT];
#endif

static u32 tu_card_index(const TuRing *ring)
{
    return (u32)(ring->card - tu_devices);
}

static void tu_iommu_op_drop(TuIommuOp *op)
{
    for (u32 i = op->count; i; i--)
        if (tu_iommu_unmap(op->maps[i - 1U]))
            tu_iommu_failstop("operation unmap");
    if (op->clone.cpu_addr)
        dma_free_pages(&op->clone);
    memset(op, 0, sizeof(*op));
}

static TuIommuOp *tu_iommu_op_reserve(u32 card)
{
    for (u32 i = 0; i < TU_IOMMU_OP_CAPACITY; i++) {
        TuIommuOp *op = &tu_iommu_ops[card][i];
        if (!op->active) {
            memset(op, 0, sizeof(*op));
            op->active = true;
            return op;
        }
    }
    return NULL;
}

/* A Copy engine may retire behind an unfinished Compute global prefix. */
static void tu_ring_reap_iommu(TuRing *ring, bool after_reset)
{
    u32 card = tu_card_index(ring);
    u32 current_generation =
        *tu_reg(ring, GPGPU_REG_RESET_GENERATION);
    u64 completed = 0;
#if TU_HAS_UNIT_36
    u64 done[2] = {0, 0};
#endif

    if (!after_reset) {
        completed = tu_read64(ring, GPGPU_REG_COMPLETED_SEQ_LO,
                              GPGPU_REG_COMPLETED_SEQ_HI);
#if TU_HAS_UNIT_36
        done[TU_ENGINE_COPY] = tu_read64(ring, TU_REG_COPY_DONE_LO,
                                         TU_REG_COPY_DONE_HI);
        done[TU_ENGINE_COMPUTE] = tu_read64(ring, TU_REG_COMPUTE_DONE_LO,
                                            TU_REG_COMPUTE_DONE_HI);
#endif
    }
    for (u32 i = 0; i < TU_IOMMU_OP_CAPACITY; i++) {
        TuIommuOp *op = &tu_iommu_ops[card][i];
        if (!op->active || !op->seqno)
            continue;
        if ((after_reset && op->generation != current_generation) ||
            (!after_reset && op->generation == current_generation &&
            (completed >= op->seqno
#if TU_HAS_UNIT_36
             || (op->engine_seq && done[op->engine] >= op->engine_seq)
#endif
            ))) {
            mmio_acquire();
            tu_iommu_op_drop(op);
        }
    }
}

static bool tu_iommu_op_pending(const TuRing *ring)
{
    u32 card = tu_card_index(ring);
    for (u32 i = 0; i < TU_IOMMU_OP_CAPACITY; i++)
        if (tu_iommu_ops[card][i].active &&
            tu_iommu_ops[card][i].seqno)
            return true;
    return false;
}

/* A failed command is terminal for DMA ownership only after every engine
 * has stopped. Preserve the device fault/window state until explicit Reset. */
static bool tu_ring_fault_quiet_iommu(TuRing *ring, u32 generation)
{
    u32 status;

    if (ring->generation != generation ||
        *tu_reg(ring, GPGPU_REG_RESET_GENERATION) != generation)
        return false;
    status = *tu_reg(ring, GPGPU_REG_GLOBAL_STATUS);
    if ((status & (GPGPU_STATUS_ERROR | GPGPU_STATUS_BUSY)) !=
        GPGPU_STATUS_ERROR ||
        !*tu_reg(ring, GPGPU_REG_ERROR_STATUS)
#if TU_HAS_UNIT_36
        || *tu_reg(ring, TU_REG_ENGINE_BUSY)
#endif
        )
        return false;
    mmio_acquire();
    if (ring->generation !=
            *tu_reg(ring, GPGPU_REG_RESET_GENERATION) ||
        (*tu_reg(ring, GPGPU_REG_GLOBAL_STATUS) &
         (GPGPU_STATUS_ERROR | GPGPU_STATUS_BUSY)) !=
            GPGPU_STATUS_ERROR ||
        !*tu_reg(ring, GPGPU_REG_ERROR_STATUS)
#if TU_HAS_UNIT_36
        || *tu_reg(ring, TU_REG_ENGINE_BUSY)
#endif
        )
        return false;
    u32 card = tu_card_index(ring);
    for (u32 i = 0; i < TU_IOMMU_OP_CAPACITY; i++) {
        TuIommuOp *op = &tu_iommu_ops[card][i];
        if (op->active && op->seqno && op->generation == generation)
            tu_iommu_op_drop(op);
    }
    return true;
}

static bool tu_dma_request_valid(const TuRing *ring,
                                  const GPGPUCommand *command)
{
    u64 physical = command->kernel_addr;
    u32 bytes = command->grid_dim[0];
    u64 vram = command->kernel_args;

    return command->version == GPGPU_CMD_VERSION &&
           command->opcode == GPGPU_CMD_DMA && !command->seqno &&
           !(command->flags & ~GPGPU_CMD_FLAG_DMA_FROM_VRAM) &&
           !command->grid_dim[1] && !command->grid_dim[2] &&
           !command->block_dim[0] && !command->block_dim[1] &&
           !command->block_dim[2] && !command->shared_mem_size &&
           bytes && bytes <= TU_DMA_PAGE_BYTES &&
           physical >= KERNBASE && physical < PHYSTOP &&
           bytes <= PHYSTOP - physical &&
           bytes <= TU_DMA_PAGE_BYTES -
                    (physical & (TU_DMA_PAGE_BYTES - 1U)) &&
           vram <= TU_VRAM_SIZE && bytes <= TU_VRAM_SIZE - vram &&
           !(vram < ring->offset +
                    (u64)ring->entries * GPGPU_CMD_SIZE &&
             vram + bytes > ring->offset);
}

static int tu_iommu_prepare(TuRing *ring, GPGPUCommand *command,
                            TuIommuOp **prepared)
{
    TuIommuOp *op = tu_iommu_op_reserve(tu_card_index(ring));
    u64 iova;

    if (!op)
        return TU_UAPI_BUSY;
    if (command->opcode == GPGPU_CMD_DMA) {
        if (tu_iommu_map(tu_card_index(ring), command->kernel_addr,
                         command->grid_dim[0],
                         !!(command->flags & GPGPU_CMD_FLAG_DMA_FROM_VRAM),
                         &op->maps[op->count], &iova))
            goto busy;
        op->count++;
        command->kernel_addr = iova;
    } else if (command->opcode == GPGPU_CMD_INDIRECT) {
        GPGPUCommand *inner;
        u32 count = command->grid_dim[0];
        u32 context = command->flags & 0xffU;
        bool copy = !!(command->flags & TU_CMD_FLAG_GRAPH_COPY);

        if (dma_alloc_pages(0, &op->clone))
            goto busy;
        inner = (GPGPUCommand *)op->clone.cpu_addr;
        memcpy(inner, (const void *)command->kernel_addr,
               count * GPGPU_CMD_SIZE);
        for (u32 i = 0; i < count; i++) {
            if (copy) {
                if (!tu_dma_request_valid(ring, &inner[i]))
                    goto invalid;
                if (tu_iommu_map(tu_card_index(ring),
                                 inner[i].kernel_addr, inner[i].grid_dim[0],
                                 !!(inner[i].flags &
                                    GPGPU_CMD_FLAG_DMA_FROM_VRAM),
                                 &op->maps[op->count], &iova))
                    goto busy;
                op->count++;
                inner[i].kernel_addr = iova;
            } else if (inner[i].version != GPGPU_CMD_VERSION ||
                       inner[i].opcode != GPGPU_CMD_DISPATCH ||
                       inner[i].seqno ||
                       inner[i].flags != (GPGPU_CMD_FLAG_VM | context) ||
                       !inner[i].grid_dim[0] ||
                       inner[i].grid_dim[0] > 16U ||
                       inner[i].grid_dim[1] != 1U ||
                       inner[i].grid_dim[2] != 1U ||
                       inner[i].block_dim[0] < 32U ||
                       inner[i].block_dim[0] > 128U ||
                       (inner[i].block_dim[0] & 31U) ||
                       inner[i].block_dim[1] != 1U ||
                       inner[i].block_dim[2] != 1U ||
                       inner[i].shared_mem_size > 4096U ||
                       (inner[i].kernel_addr & 3U) ||
                       (inner[i].kernel_args & 3U)) {
                goto invalid; /* Nested and unsupported wire opcodes. */
            }
        }
        if (tu_iommu_map(tu_card_index(ring), op->clone.phys_addr,
                         count * GPGPU_CMD_SIZE, false,
                         &op->maps[op->count], &iova))
            goto busy;
        op->count++;
        command->kernel_addr = iova;
    } else {
        goto invalid;
    }
    *prepared = op;
    return TU_UAPI_OK;
invalid:
    tu_iommu_op_drop(op);
    return TU_UAPI_INVALID;
busy:
    tu_iommu_op_drop(op);
    return TU_UAPI_BUSY;
}
#endif

static volatile u32 *tu_reg(const TuRing *ring, u32 offset)
{
    return (volatile u32 *)(ring->card->bar[0].addr + offset);
}

static u64 tu_read64(const TuRing *ring, u32 low, u32 high)
{
    u32 first, last, lo;

    do {
        first = *tu_reg(ring, high);
        lo = *tu_reg(ring, low);
        last = *tu_reg(ring, high);
    } while (first != last);
    return ((u64)last << 32) | lo;
}

static u16 tu_config_command(const TuPciDevice *card)
{
    u64 address = PCIE_ECAM_BASE + ((u64)card->bus << 20) +
                  ((u64)card->dev << 15) + ((u64)card->func << 12) +
                  PCI_CFG_COMMAND;
    return *(volatile u16 *)address;
}

static void tu_set_config_command(const TuPciDevice *card, u16 value)
{
    u64 address = PCIE_ECAM_BASE + ((u64)card->bus << 20) +
                  ((u64)card->dev << 15) + ((u64)card->func << 12) +
                  PCI_CFG_COMMAND;
    *(volatile u16 *)address = value;
}

int tu_ring_reset(TuRing *ring)
{
    u32 previous;

    if (!ring || !ring->card)
        return -1;
    previous = *tu_reg(ring, GPGPU_REG_RESET_GENERATION);
#if TU_HAS_UNIT_36
    if (previous == ~0U) {
#if TU_IOMMU
        if (tu_iommu_op_pending(ring))
            tu_iommu_failstop("reset generation wrap");
#endif
        return -1; /* A wrapped generation could alias a retired ticket. */
    }
#endif
    *tu_reg(ring, GPGPU_REG_GLOBAL_CTRL) = GPGPU_CTRL_RESET;
    mmio_mb();
    ring->generation = *tu_reg(ring, GPGPU_REG_RESET_GENERATION);
    if (ring->generation != previous + 1U) {
#if TU_IOMMU
        if (tu_iommu_op_pending(ring))
            tu_iommu_failstop("reset acknowledgment");
#endif
        return -1;
    }
    mmio_acquire(); /* Reset acknowledgment precedes reuse/free of DMA pages. */
#if TU_IOMMU
    tu_ring_reap_iommu(ring, true);
#endif
    ring->tail = 0;
    ring->next_seq = ((u64)ring->generation << 32) | 1U;
#if TU_HAS_UNIT_36
    ring->published_engine[TU_ENGINE_COPY] = 0;
    ring->published_engine[TU_ENGINE_COMPUTE] = 0;
    ring->retired_engine[TU_ENGINE_COPY] = 0;
    ring->retired_engine[TU_ENGINE_COMPUTE] = 0;
#endif
#if TU_HAS_UNIT_35
    ring->active_d2d_seq = 0;
    ring->active_d2d_generation = 0;
    ring->sticky_d2d_fault = false;
#endif
    return 0;
}

#if TU_HAS_UNIT_35
/* A peer's old recovery path cannot erase a live or faulted D2D command. */
int tu_ring_recover(TuRing *ring)
{
    u32 generation, status, error;
    u64 fault;

    if (!ring || !ring->card)
        return -1;
    generation = *tu_reg(ring, GPGPU_REG_RESET_GENERATION);
    status = *tu_reg(ring, GPGPU_REG_GLOBAL_STATUS);
    error = *tu_reg(ring, GPGPU_REG_ERROR_STATUS);
    fault = tu_read64(ring, GPGPU_REG_FAULT_SEQ_LO,
                      GPGPU_REG_FAULT_SEQ_HI);
    if (ring->active_d2d_seq &&
        ring->active_d2d_generation == generation) {
        if (error || fault)
            ring->sticky_d2d_fault = true;
        return -1; /* Only the owning poll retires this accepted command. */
    }
    if (ring->sticky_d2d_fault || (status & GPGPU_STATUS_BUSY))
        return -1;
#if TU_HAS_UNIT_36
    if (*tu_reg(ring, TU_REG_ENGINE_WINDOW_USED))
        return -1; /* A quiet fault still owns accepted engine records. */
#endif
    return tu_ring_init(ring, ring->card, TU_RING_OFFSET, TU_RING_ENTRIES);
}
#if TU_HAS_UNIT_53
/* Fixed direct probes may Reset this card after the KMD BO ring last ran.
 * Rebase only a quiet, stale generation; retain the normal fault checks. */
int tu_ring_rebase_if_idle(TuRing *ring)
{
    if (!ring || !ring->card)
        return -1;
    if (*tu_reg(ring, GPGPU_REG_RESET_GENERATION) == ring->generation)
        return 0;
    return tu_ring_recover(ring);
}
#endif
#endif

int tu_ring_init(TuRing *ring, const TuPciDevice *card, u64 offset,
                 u32 entries)
{
    u16 command;

    if (!ring || !card || entries < GPGPU_RING_MIN_ENTRIES ||
        entries > GPGPU_RING_MAX_ENTRIES || (entries & (entries - 1U)) ||
        (offset & (GPGPU_CMD_SIZE - 1U)) ||
        offset > card->bar[2].size ||
        (u64)entries * GPGPU_CMD_SIZE > card->bar[2].size - offset ||
        offset + (u64)entries * GPGPU_CMD_SIZE > TU_MAPPED_VRAM_SIZE)
        return -1;
    ring->card = card;
    ring->offset = offset;
    ring->entries = entries;
    if (tu_ring_reset(ring) != 0)
        return -1;
    command = tu_config_command(card);
    tu_set_config_command(card, command | PCI_CMD_MEM_SPACE |
                                 PCI_CMD_BUS_MASTER);
    if (!(tu_config_command(card) & PCI_CMD_BUS_MASTER))
        return -1;
    *tu_reg(ring, GPGPU_REG_RING_BASE_LO) = (u32)offset;
    *tu_reg(ring, GPGPU_REG_RING_BASE_HI) = (u32)(offset >> 32);
    *tu_reg(ring, GPGPU_REG_RING_SIZE) = entries;
    *tu_reg(ring, GPGPU_REG_RING_CTRL) = GPGPU_RING_ENABLE;
    *tu_reg(ring, GPGPU_REG_IRQ_ENABLE) = GPGPU_IRQ_DMA_DONE |
                                          GPGPU_IRQ_ERROR
#if TU_STAGE >= 4
                                          | GPGPU_IRQ_KERNEL_DONE
#endif
                                          ;
    mmio_mb();
    return *tu_reg(ring, GPGPU_REG_RING_SIZE) == entries ? 0 : -1;
}

#if TU_HAS_UNIT_36
static int tu_ring_submit_common(TuRing *ring, const GPGPUCommand *request,
                                  u64 *seqno, TuEngineTicket *ticket,
                                  bool ordered)
#else
int tu_ring_submit(TuRing *ring, const GPGPUCommand *request, u64 *seqno)
#endif
{
    GPGPUCommand command;
    u32 head;
#if TU_IOMMU
    TuIommuOp *prepared = NULL;
#endif
#if TU_HAS_UNIT_36
    u32 head_again, used, used_again;
    u64 completed;
    u32 engine;
#endif

    if (!ring || !ring->card || !request || !seqno ||
        request->version != GPGPU_CMD_VERSION)
        return -1;
    if (request->opcode == GPGPU_CMD_DMA) {
#if TU_IOMMU
        if (!tu_dma_request_valid(ring, request))
            return -1;
#else
        if ((request->flags & ~GPGPU_CMD_FLAG_DMA_FROM_VRAM) ||
            !request->grid_dim[0] ||
            request->grid_dim[0] > TU_DMA_PAGE_BYTES ||
            request->kernel_addr < KERNBASE ||
            request->kernel_addr >= PHYSTOP ||
            request->grid_dim[0] > PHYSTOP - request->kernel_addr ||
            request->grid_dim[0] > TU_DMA_PAGE_BYTES -
                (request->kernel_addr & (TU_DMA_PAGE_BYTES - 1U)) ||
            request->kernel_args > TU_VRAM_SIZE ||
            request->grid_dim[0] > TU_VRAM_SIZE - request->kernel_args ||
            (request->kernel_args < ring->offset +
                (u64)ring->entries * GPGPU_CMD_SIZE &&
             request->kernel_args + request->grid_dim[0] > ring->offset))
            return -1;
#endif
#if TU_STAGE >= 4
    } else if (request->opcode == GPGPU_CMD_DISPATCH) {
#if TU_STAGE >= 14
        bool translated = request->flags != 0;

        if ((translated &&
             (!(request->flags & GPGPU_CMD_FLAG_VM) ||
              (request->flags & ~(GPGPU_CMD_FLAG_VM | 0xffU)) ||
              (request->flags & 0xffU) >= TU_VM_MAX_CONTEXTS ||
              request->kernel_addr < (1ULL << TU_VM_PAGE_SHIFT) ||
              request->kernel_args < (1ULL << TU_VM_PAGE_SHIFT) ||
              request->kernel_addr >= 0x100000000ULL ||
              request->kernel_args >= 0x100000000ULL)) ||
            (!translated &&
             (request->kernel_addr >= TU_MAPPED_VRAM_SIZE ||
              request->kernel_args >= TU_MAPPED_VRAM_SIZE)) ||
#else
        if (request->flags ||
            request->kernel_addr >= TU_MAPPED_VRAM_SIZE ||
            request->kernel_args >= TU_MAPPED_VRAM_SIZE ||
#endif
            (request->kernel_addr & 3U) ||
            (request->kernel_args & 3U) ||
#if TU_STAGE >= 6
            !request->grid_dim[0] ||
            request->grid_dim[0] > (TU_STAGE >= 9 ? 16U : 1U) ||
            request->block_dim[0] < 32U ||
            request->block_dim[0] > 128U ||
            (request->block_dim[0] & 31U) ||
            request->shared_mem_size > 4096U ||
#else
            request->shared_mem_size ||
            request->grid_dim[0] != 1U ||
            request->block_dim[0] != 32U ||
#endif
            request->grid_dim[1] != 1U ||
            request->grid_dim[2] != 1U ||
            request->block_dim[1] != 1U ||
            request->block_dim[2] != 1U)
            return -1;
#endif
#if TU_STAGE >= 16
    } else if (request->opcode == GPGPU_CMD_D2D) {
        u32 flags = request->flags;

        if (!(flags & GPGPU_CMD_FLAG_VM) ||
            (flags & ~(GPGPU_CMD_FLAG_VM | 0xffU)) ||
            (flags & 0xffU) >= TU_VM_MAX_CONTEXTS ||
            !request->grid_dim[0] ||
            request->grid_dim[0] > TU_DMA_PAGE_BYTES ||
            request->kernel_addr < (1ULL << TU_VM_PAGE_SHIFT) ||
            request->kernel_args < (1ULL << TU_VM_PAGE_SHIFT) ||
            request->kernel_addr >= 0x100000000ULL ||
            request->kernel_args >= 0x100000000ULL ||
            request->grid_dim[0] > 0x100000000ULL - request->kernel_addr ||
            request->grid_dim[0] > 0x100000000ULL - request->kernel_args ||
            request->grid_dim[0] > (1ULL << TU_VM_PAGE_SHIFT) -
                                    (request->kernel_addr &
                                     ((1ULL << TU_VM_PAGE_SHIFT) - 1U)) ||
            request->grid_dim[0] > (1ULL << TU_VM_PAGE_SHIFT) -
                                    (request->kernel_args &
                                     ((1ULL << TU_VM_PAGE_SHIFT) - 1U)) ||
            request->grid_dim[1] || request->grid_dim[2] ||
            request->block_dim[0] || request->block_dim[1] ||
            request->block_dim[2] || request->shared_mem_size)
            return -1;
#endif
    } else {
        return -1;
    }
    if (*tu_reg(ring, GPGPU_REG_RESET_GENERATION) != ring->generation ||
        *tu_reg(ring, GPGPU_REG_ERROR_STATUS))
        return -1;
    head = *tu_reg(ring, GPGPU_REG_RING_HEAD);
#if TU_HAS_UNIT_36
    used = *tu_reg(ring, TU_REG_ENGINE_WINDOW_USED);
    head_again = *tu_reg(ring, GPGPU_REG_RING_HEAD);
    used_again = *tu_reg(ring, TU_REG_ENGINE_WINDOW_USED);
    completed = tu_read64(ring, GPGPU_REG_COMPLETED_SEQ_LO,
                          GPGPU_REG_COMPLETED_SEQ_HI);
    if (head != head_again || used != used_again ||
        used > TU_ENGINE_WINDOW_CAPACITY ||
        (completed && (u32)(completed >> 32) != ring->generation) ||
        (completed && (u32)completed >= (u32)ring->next_seq) ||
        ((u32)ring->next_seq - 1U) - (u32)completed >=
            TU_ENGINE_WINDOW_CAPACITY)
        return TU_UAPI_BUSY;
#endif
    if ((u32)(ring->tail - head) >= ring->entries ||
#if TU_HAS_UNIT_36
        (u32)ring->next_seq == ~0U ||
#endif
        ring->next_seq == ~(u64)0)
#if TU_HAS_UNIT_36
        return TU_UAPI_BUSY;
#else
        return -1;
#endif
#if TU_HAS_UNIT_35
    if (request->opcode == GPGPU_CMD_D2D && ring->active_d2d_seq)
        return -1;
#endif
#if TU_HAS_UNIT_36
    engine = request->opcode == GPGPU_CMD_DISPATCH ?
             TU_ENGINE_COMPUTE : TU_ENGINE_COPY;
    if (ring->published_engine[engine] == ~(u64)0)
        return TU_UAPI_BUSY; /* Never recycle an engine ticket ordinal. */
#endif
    command = *request;
#if TU_IOMMU
    tu_ring_reap_iommu(ring, false);
    if (command.opcode == GPGPU_CMD_DMA) {
        int status = tu_iommu_prepare(ring, &command, &prepared);
        if (status != TU_UAPI_OK)
            return status;
    }
#endif
    command.seqno = ring->next_seq++;
#if TU_IOMMU
    if (prepared) {
        prepared->seqno = command.seqno;
        prepared->generation = ring->generation;
    }
#endif
#if TU_HAS_UNIT_36
    if (ordered)
        command.flags |= TU_CMD_FLAG_ORDERED;
    if (ticket)
        *ticket = (TuEngineTicket){.reset_generation = ring->generation,
                                   .engine = engine,
                                   .engine_seq =
                                       ring->published_engine[engine] + 1U,
                                   .global_seq = command.seqno};
    ++ring->published_engine[engine];
#if TU_IOMMU
    if (prepared) {
        prepared->engine = engine;
        prepared->engine_seq = ring->published_engine[engine];
    }
#endif
#endif
#if TU_HAS_UNIT_35
    if (command.opcode == GPGPU_CMD_D2D) {
        ring->active_d2d_seq = command.seqno;
        ring->active_d2d_generation = ring->generation;
    }
#endif
    *((volatile GPGPUCommand *)(ring->card->bar[2].addr + ring->offset +
        (ring->tail & (ring->entries - 1U)) * GPGPU_CMD_SIZE)) = command;
    mmio_release();
    *tu_reg(ring, GPGPU_REG_RING_TAIL) = ++ring->tail;
    *tu_reg(ring, GPGPU_REG_RING_CTRL) = GPGPU_RING_ENABLE;
    mmio_mb();
    *(volatile u32 *)ring->card->bar[4].addr = 1U;
    *seqno = command.seqno;
    return 0;
}

#if TU_HAS_UNIT_36
int tu_ring_submit(TuRing *ring, const GPGPUCommand *request, u64 *seqno)
{
    return tu_ring_submit_common(ring, request, seqno, NULL, true) == 0 ?
           0 : -1;
}

int tu_ring_submit_engine(TuRing *ring, const GPGPUCommand *request,
                          TuEngineTicket *ticket)
{
    u64 seqno;

    if (!ticket)
        return TU_UAPI_INVALID;
    return tu_ring_submit_common(ring, request, &seqno, ticket, false);
}

#if TU_HAS_UNIT_41
int tu_ring_submit_graph_batch(TuRing *ring,
                                const GPGPUCommand *requests, u32 count,
                                u64 *last_seq)
{
    u32 head, used, head_again, used_again;
    u64 completed;
    u64 engine_count[2] = {0, 0};
#if TU_IOMMU
    TuIommuBatch *batch;
#endif

    if (!ring || !ring->card || !requests || !last_seq || !count ||
        count > 8U || count >= ring->entries ||
        (u32)ring->next_seq > ~0U - count)
        return TU_UAPI_INVALID;
    for (u32 i = 0; i < count; ++i) {
        const GPGPUCommand *command = &requests[i];
        u32 engine = command->flags & TU_CMD_FLAG_GRAPH_COPY ?
                     TU_ENGINE_COPY : TU_ENGINE_COMPUTE;

        if (command->version != GPGPU_CMD_VERSION ||
            command->opcode != GPGPU_CMD_INDIRECT || command->seqno ||
            command->kernel_addr < KERNBASE ||
            command->kernel_addr >= PHYSTOP ||
            (command->kernel_addr & (GPGPU_CMD_SIZE - 1U)) ||
            command->kernel_args || !command->grid_dim[0] ||
            command->grid_dim[0] > GPGPU_IB_MAX_COMMANDS ||
            (u64)command->grid_dim[0] * GPGPU_CMD_SIZE >
                PHYSTOP - command->kernel_addr ||
            (u64)command->grid_dim[0] * GPGPU_CMD_SIZE >
                TU_DMA_PAGE_BYTES -
                (command->kernel_addr & (TU_DMA_PAGE_BYTES - 1U)) ||
            command->grid_dim[1] || command->grid_dim[2] ||
            command->block_dim[0] || command->block_dim[1] ||
            command->block_dim[2] || command->shared_mem_size ||
            !(command->flags & GPGPU_CMD_FLAG_VM) ||
            (command->flags & ~(GPGPU_CMD_FLAG_VM |
                                TU_CMD_FLAG_GRAPH_COPY | 0xffU)) ||
            (command->flags & 0xffU) >= TU_VM_MAX_CONTEXTS)
            return TU_UAPI_INVALID;
        ++engine_count[engine];
    }
    if (ring->published_engine[TU_ENGINE_COPY] >
            ~(u64)0 - engine_count[TU_ENGINE_COPY] ||
        ring->published_engine[TU_ENGINE_COMPUTE] >
            ~(u64)0 - engine_count[TU_ENGINE_COMPUTE])
        return TU_UAPI_BUSY;
    if (*tu_reg(ring, GPGPU_REG_RESET_GENERATION) != ring->generation ||
        *tu_reg(ring, GPGPU_REG_ERROR_STATUS))
        return TU_UAPI_EXECUTION;
    head = *tu_reg(ring, GPGPU_REG_RING_HEAD);
    used = *tu_reg(ring, TU_REG_ENGINE_WINDOW_USED);
    head_again = *tu_reg(ring, GPGPU_REG_RING_HEAD);
    used_again = *tu_reg(ring, TU_REG_ENGINE_WINDOW_USED);
    completed = tu_read64(ring, GPGPU_REG_COMPLETED_SEQ_LO,
                          GPGPU_REG_COMPLETED_SEQ_HI);
    if (head != head_again || used != used_again ||
        used > TU_ENGINE_WINDOW_CAPACITY ||
        (u32)(ring->tail - head) + count > ring->entries ||
        (completed && (u32)(completed >> 32) != ring->generation) ||
        (completed && (u32)completed >= (u32)ring->next_seq) ||
        ((u32)ring->next_seq - 1U) - (u32)completed + count >
            TU_ENGINE_WINDOW_CAPACITY)
        return TU_UAPI_BUSY;
#if TU_IOMMU
    tu_ring_reap_iommu(ring, false);
    batch = &tu_iommu_batch[tu_card_index(ring)];
    for (u32 i = 0; i < count; i++) {
        int status;

        batch->commands[i] = requests[i];
        batch->ops[i] = NULL;
        status = tu_iommu_prepare(ring, &batch->commands[i],
                                  &batch->ops[i]);
        if (status != TU_UAPI_OK) {
            for (u32 j = 0; j < i; j++) {
                tu_iommu_op_drop(batch->ops[j]);
                batch->ops[j] = NULL;
            }
            return status;
        }
    }
#endif
    for (u32 i = 0; i < count; ++i) {
#if TU_IOMMU
        GPGPUCommand command = batch->commands[i];
#else
        GPGPUCommand command = requests[i];
#endif
        u32 engine = command.flags & TU_CMD_FLAG_GRAPH_COPY ?
                     TU_ENGINE_COPY : TU_ENGINE_COMPUTE;

        command.seqno = ring->next_seq++;
        command.flags |= TU_CMD_FLAG_ORDERED;
        ++ring->published_engine[engine];
#if TU_IOMMU
        batch->ops[i]->seqno = command.seqno;
        batch->ops[i]->generation = ring->generation;
        batch->ops[i]->engine = engine;
        batch->ops[i]->engine_seq = ring->published_engine[engine];
        batch->ops[i] = NULL;
#endif
        *((volatile GPGPUCommand *)(ring->card->bar[2].addr +
            ring->offset +
            ((ring->tail + i) & (ring->entries - 1U)) *
            GPGPU_CMD_SIZE)) = command;
        *last_seq = command.seqno;
    }
    mmio_release();
    ring->tail += count;
    *tu_reg(ring, GPGPU_REG_RING_TAIL) = ring->tail;
    *tu_reg(ring, GPGPU_REG_RING_CTRL) = GPGPU_RING_ENABLE;
    mmio_mb();
    *(volatile u32 *)ring->card->bar[4].addr = 1U;
    return TU_UAPI_OK;
}
#endif

int tu_ring_poll_engine(TuRing *ring, const TuEngineTicket *ticket)
{
    u32 generation, status, error;
    u64 done, fault;

    if (!ring || !ring->card || !ticket ||
        ticket->engine > TU_ENGINE_COMPUTE || !ticket->engine_seq)
        return TU_UAPI_INVALID;
    generation = *tu_reg(ring, GPGPU_REG_RESET_GENERATION);
    if (generation != ticket->reset_generation ||
        ring->generation != generation) {
        mmio_acquire();
#if TU_IOMMU
        if (ring->generation != generation)
            tu_ring_reap_iommu(ring, true);
#endif
        return TU_UAPI_STALE;
    }
    done = ticket->engine == TU_ENGINE_COPY ?
           tu_read64(ring, TU_REG_COPY_DONE_LO, TU_REG_COPY_DONE_HI) :
           tu_read64(ring, TU_REG_COMPUTE_DONE_LO,
                     TU_REG_COMPUTE_DONE_HI);
    if (done > ring->retired_engine[ticket->engine])
        ring->retired_engine[ticket->engine] = done;
    if (done >= ticket->engine_seq) {
        if (ring->active_d2d_seq == ticket->global_seq &&
            ring->active_d2d_generation == generation)
            ring->active_d2d_seq = 0;
        mmio_acquire();
#if TU_IOMMU
        tu_ring_reap_iommu(ring, false);
#endif
        return TU_UAPI_OK;
    }
    status = *tu_reg(ring, GPGPU_REG_GLOBAL_STATUS);
    error = *tu_reg(ring, GPGPU_REG_ERROR_STATUS);
    fault = tu_read64(ring, GPGPU_REG_FAULT_SEQ_LO,
                      GPGPU_REG_FAULT_SEQ_HI);
    if (error || fault || (status & GPGPU_STATUS_ERROR)) {
        if (ring->active_d2d_seq == ticket->global_seq &&
            ring->active_d2d_generation == generation)
            ring->sticky_d2d_fault = true;
#if TU_IOMMU
        if (!tu_ring_fault_quiet_iommu(ring, generation))
            return TU_UAPI_NOT_READY;
#else
        if (status & GPGPU_STATUS_BUSY)
            return TU_UAPI_NOT_READY;
#endif
        if (ring->active_d2d_seq == ticket->global_seq)
            ring->active_d2d_seq = 0;
        mmio_acquire();
        return TU_UAPI_EXECUTION;
    }
    return TU_UAPI_NOT_READY;
}
#endif

int tu_ring_wait(TuRing *ring, u64 seqno)
{
    if (!ring || !ring->card || (u32)(seqno >> 32) != ring->generation)
        return -1;
    for (u32 spins = 0; spins < 20000000U; ++spins) {
        u32 generation = *tu_reg(ring, GPGPU_REG_RESET_GENERATION);
        u32 error = *tu_reg(ring, GPGPU_REG_ERROR_STATUS);
        u64 fault = tu_read64(ring, GPGPU_REG_FAULT_SEQ_LO,
                             GPGPU_REG_FAULT_SEQ_HI);
        u64 completed = tu_read64(ring, GPGPU_REG_COMPLETED_SEQ_LO,
                                 GPGPU_REG_COMPLETED_SEQ_HI);

        if (generation != ring->generation) {
#if TU_IOMMU
            mmio_acquire();
            tu_ring_reap_iommu(ring, true);
#endif
            return -1;
        }
        if (error || fault) {
#if TU_IOMMU
            if (!tu_ring_fault_quiet_iommu(ring, generation))
                continue;
#endif
            return -1;
        }
        if (completed >= seqno) {
            mmio_acquire();
#if TU_IOMMU
            tu_ring_reap_iommu(ring, false);
#endif
            return 0;
        }
    }
#if TU_IOMMU
    if (tu_iommu_op_pending(ring))
        tu_iommu_failstop("wait timeout owns DMA");
#endif
    return -1;
}

#if TU_HAS_UNIT_22
int tu_ring_poll(TuRing *ring, u64 seqno)
{
    u32 generation;
    u32 status;
    u32 error;
    u64 fault;
    u64 completed;

    if (!ring || !ring->card)
        return TU_UAPI_INVALID;
    generation = *tu_reg(ring, GPGPU_REG_RESET_GENERATION);
    status = *tu_reg(ring, GPGPU_REG_GLOBAL_STATUS);
    error = *tu_reg(ring, GPGPU_REG_ERROR_STATUS);
    fault = tu_read64(ring, GPGPU_REG_FAULT_SEQ_LO,
                      GPGPU_REG_FAULT_SEQ_HI);
    completed = tu_read64(ring, GPGPU_REG_COMPLETED_SEQ_LO,
                          GPGPU_REG_COMPLETED_SEQ_HI);
    if (generation != (u32)(seqno >> 32)) {
        mmio_acquire(); /* Reset ACK follows worker join and BH cancellation. */
#if TU_IOMMU
        if (ring->generation != generation)
            tu_ring_reap_iommu(ring, true);
#endif
        return TU_UAPI_STALE;
    }
#if TU_HAS_UNIT_35
    if (ring->active_d2d_seq == seqno &&
        ring->active_d2d_generation == generation) {
        if (error || fault)
            ring->sticky_d2d_fault = true;
        if (!(status & GPGPU_STATUS_BUSY) &&
            (completed >= seqno
#if !TU_IOMMU
             || error || fault
#endif
            ))
            ring->active_d2d_seq = 0;
    }
#endif
    if (ring->generation != generation) {
        if (status & GPGPU_STATUS_BUSY)
            return TU_UAPI_NOT_READY;
        mmio_acquire(); /* A sticky fault is terminal only after worker quiet. */
#if TU_IOMMU
        tu_ring_reap_iommu(ring, true);
#endif
        return TU_UAPI_EXECUTION;
    }
    if (error || fault) {
#if TU_IOMMU
        if (!tu_ring_fault_quiet_iommu(ring, generation))
            return TU_UAPI_NOT_READY;
#else
        if (status & GPGPU_STATUS_BUSY)
            return TU_UAPI_NOT_READY;
        mmio_acquire();
#endif
#if TU_HAS_UNIT_35
        if (ring->active_d2d_seq == seqno &&
            ring->active_d2d_generation == generation)
            ring->active_d2d_seq = 0;
#endif
        return TU_UAPI_EXECUTION;
    }
    if (completed < seqno)
        return TU_UAPI_NOT_READY;
    mmio_acquire();
#if TU_IOMMU
    tu_ring_reap_iommu(ring, false);
#endif
    return TU_UAPI_OK;
}
#endif
