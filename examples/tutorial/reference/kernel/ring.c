#include "tu_contract.h"
#if TU_UNIT >= 17
#include "tu_uapi.h"
#endif
#include <rvos/os.h>
#include <rvos/mmio.h>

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
#if TU_UNIT >= 27
    if (previous == ~0U)
        return -1; /* A wrapped generation could alias a retired ticket. */
#endif
    *tu_reg(ring, GPGPU_REG_GLOBAL_CTRL) = GPGPU_CTRL_RESET;
    mmio_mb();
    ring->generation = *tu_reg(ring, GPGPU_REG_RESET_GENERATION);
    if (ring->generation != previous + 1U)
        return -1;
    mmio_acquire(); /* Reset acknowledgment precedes reuse/free of DMA pages. */
    ring->tail = 0;
    ring->next_seq = ((u64)ring->generation << 32) | 1U;
#if TU_UNIT >= 27
    ring->published_engine[TU_ENGINE_COPY] = 0;
    ring->published_engine[TU_ENGINE_COMPUTE] = 0;
    ring->retired_engine[TU_ENGINE_COPY] = 0;
    ring->retired_engine[TU_ENGINE_COMPUTE] = 0;
#endif
#if TU_UNIT >= 26
    ring->active_d2d_seq = 0;
    ring->active_d2d_generation = 0;
    ring->sticky_d2d_fault = false;
#endif
    return 0;
}

#if TU_UNIT >= 26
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
#if TU_UNIT >= 27
    if (*tu_reg(ring, TU_REG_ENGINE_WINDOW_USED))
        return -1; /* A quiet fault still owns accepted engine records. */
#endif
    return tu_ring_init(ring, ring->card, TU_RING_OFFSET, TU_RING_ENTRIES);
}
#if TU_UNIT >= 51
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

#if TU_UNIT >= 27
static int tu_ring_submit_common(TuRing *ring, const GPGPUCommand *request,
                                  u64 *seqno, TuEngineTicket *ticket,
                                  bool ordered)
#else
int tu_ring_submit(TuRing *ring, const GPGPUCommand *request, u64 *seqno)
#endif
{
    GPGPUCommand command;
    u32 head;
#if TU_UNIT >= 27
    u32 head_again, used, used_again;
    u64 completed;
    u32 engine;
#endif

    if (!ring || !ring->card || !request || !seqno ||
        request->version != GPGPU_CMD_VERSION)
        return -1;
    if (request->opcode == GPGPU_CMD_DMA) {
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
#if TU_UNIT >= 27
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
#if TU_UNIT >= 27
        (u32)ring->next_seq == ~0U ||
#endif
        ring->next_seq == ~(u64)0)
#if TU_UNIT >= 27
        return TU_UAPI_BUSY;
#else
        return -1;
#endif
#if TU_UNIT >= 26
    if (request->opcode == GPGPU_CMD_D2D && ring->active_d2d_seq)
        return -1;
#endif
#if TU_UNIT >= 27
    engine = request->opcode == GPGPU_CMD_DISPATCH ?
             TU_ENGINE_COMPUTE : TU_ENGINE_COPY;
    if (ring->published_engine[engine] == ~(u64)0)
        return TU_UAPI_BUSY; /* Never recycle an engine ticket ordinal. */
#endif
    command = *request;
    command.seqno = ring->next_seq++;
#if TU_UNIT >= 27
    if (ordered)
        command.flags |= TU_CMD_FLAG_ORDERED;
    if (ticket)
        *ticket = (TuEngineTicket){.reset_generation = ring->generation,
                                   .engine = engine,
                                   .engine_seq =
                                       ring->published_engine[engine] + 1U,
                                   .global_seq = command.seqno};
    ++ring->published_engine[engine];
#endif
#if TU_UNIT >= 26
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

#if TU_UNIT >= 27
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

#if TU_UNIT >= 39
int tu_ring_submit_graph_batch(TuRing *ring,
                                const GPGPUCommand *requests, u32 count,
                                u64 *last_seq)
{
    u32 head, used, head_again, used_again;
    u64 completed;
    u64 engine_count[2] = {0, 0};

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
        ((u32)ring->next_seq - 1U) - (u32)completed >=
            TU_ENGINE_WINDOW_CAPACITY)
        return TU_UAPI_BUSY;
    for (u32 i = 0; i < count; ++i) {
        GPGPUCommand command = requests[i];
        u32 engine = command.flags & TU_CMD_FLAG_GRAPH_COPY ?
                     TU_ENGINE_COPY : TU_ENGINE_COMPUTE;

        command.seqno = ring->next_seq++;
        command.flags |= TU_CMD_FLAG_ORDERED;
        ++ring->published_engine[engine];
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
        if (status & GPGPU_STATUS_BUSY)
            return TU_UAPI_NOT_READY;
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

        if (generation != ring->generation || error || fault)
            return -1;
        if (completed >= seqno) {
            mmio_acquire();
            return 0;
        }
    }
    return -1;
}

#if TU_UNIT >= 17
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
        return TU_UAPI_STALE;
    }
#if TU_UNIT >= 26
    if (ring->active_d2d_seq == seqno &&
        ring->active_d2d_generation == generation) {
        if (error || fault)
            ring->sticky_d2d_fault = true;
        if (!(status & GPGPU_STATUS_BUSY) &&
            (error || fault || completed >= seqno))
            ring->active_d2d_seq = 0;
    }
#endif
    if (ring->generation != generation || error || fault) {
        if (status & GPGPU_STATUS_BUSY)
            return TU_UAPI_NOT_READY;
        mmio_acquire(); /* A sticky fault is terminal only after worker quiet. */
        return TU_UAPI_EXECUTION;
    }
    if (completed < seqno)
        return TU_UAPI_NOT_READY;
    mmio_acquire();
    return TU_UAPI_OK;
}
#endif
