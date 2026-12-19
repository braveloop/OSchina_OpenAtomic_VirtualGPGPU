/*
 * QEMU Educational GPGPU Device
 *
 * Copyright (c) 2024-2025
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "hw/pci/pci.h"
#include "hw/pci/msi.h"
#include "hw/pci/msix.h"
#include "hw/pci/pcie.h"
#include "hw/pci/pcie_aer.h"
#include "hw/core/qdev-properties.h"
#include "migration/vmstate.h"
#include "hw/core/boards.h"

#include "gpgpu.h"
#include "gpgpu_core.h"
#include <stdint.h>

static void gpgpu_kernel_complete(void *opaque);
static void gpgpu_ring_async_tick(void *opaque);
static void gpgpu_copy_ring_tick(void *opaque);
static bool gpgpu_dma_transfer(GPGPUState *s, uint64_t guest_addr,
                               uint64_t vram_offset, uint32_t size,
                               bool from_vram);
static bool gpgpu_dma_transfer_2d(GPGPUState *s, uint64_t guest_addr,
                                  uint64_t vram_offset, uint32_t width,
                                  uint32_t height, uint32_t guest_pitch,
                                  uint32_t vram_pitch, bool from_vram);
static bool gpgpu_event_record_timestamp(GPGPUState *s,
                                         uint64_t guest_addr);
static void gpgpu_raise_error(GPGPUState *s, uint32_t bits);
static void gpgpu_command_from_le(GPGPUCommand *command);
static bool gpgpu_command_valid(const GPGPUCommand *command, bool embedded);
static int gpgpu_execute_command(GPGPUState *s,
                                 const GPGPUCommand *command,
                                 bool *used_dma, bool started);

/* Normal batches use the smallest deferred virtual-timer boundary.  The
 * scheduler selftest programs GPGPU_REG_ASYNC_DELAY_ONCE for one batch when
 * it specifically needs a visible submit -> Blocked -> IRQ-wake interval. */


static void gpgpu_update_irq(GPGPUState *s)
{
    PCIDevice *dev = PCI_DEVICE(s);
    uint32_t pending = s->irq_status & s->irq_enable;
    uint32_t fresh = pending & ~s->irq_notified;

    if (!msix_enabled(dev) && !msi_enabled(dev)) {
        s->irq_notified = 0;
        pci_set_irq(dev, pending != 0);
        return;
    }
    pci_irq_deassert(dev);
    s->irq_notified = pending;
    if (msix_enabled(dev)) {
        /* Vector order follows the IRQ_STATUS bit positions. */
        for (unsigned i = 0; i < GPGPU_MSIX_VECTORS; i++) {
            if (fresh & (1U << i)) {
                msix_notify(dev, i);
            }
        }
    } else if (fresh) {
        msi_notify(dev, 0);
    }
}

static void gpgpu_write_config(PCIDevice *dev, uint32_t addr,
                               uint32_t value, int len)
{
    bool old_msix = msix_enabled(dev);
    bool old_msi = msi_enabled(dev);

    pci_default_write_config(dev, addr, value, len);
    pcie_aer_write_config(dev, addr, value, len);
    pcie_cap_flr_write_config(dev, addr, value, len);
    if (old_msix != msix_enabled(dev) || old_msi != msi_enabled(dev)) {
        GPGPU(dev)->irq_notified = 0;
        gpgpu_update_irq(GPGPU(dev));
    }
}

static bool gpgpu_copy_ring_valid(GPGPUState *s)
{
    GPGPURingState *ring = &s->copy_ring;
    uint64_t bytes = (uint64_t)ring->size * GPGPU_CMD_SIZE;

    return (ring->ctrl & GPGPU_RING_ENABLE) &&
           ring->size >= GPGPU_RING_MIN_ENTRIES &&
           ring->size <= GPGPU_RING_MAX_ENTRIES &&
           !(ring->size & (ring->size - 1)) &&
           !(ring->base & (GPGPU_CMD_SIZE - 1)) &&
           ring->base <= s->vram_size &&
           bytes <= s->vram_size - ring->base;
}

static int gpgpu_copy_step(GPGPUState *s, GPGPUCopyContinuation *copy)
{
    const uint32_t chunk_size = 64 * KiB;
    const GPGPUCommand *command = &copy->command;
    bool from_vram = command->flags & GPGPU_CMD_FLAG_DMA_FROM_VRAM;
    uint32_t width = command->grid_dim[0];
    uint32_t height = command->opcode == GPGPU_CMD_DMA_2D
                    ? command->grid_dim[1] : 1;
    uint32_t guest_pitch = command->opcode == GPGPU_CMD_DMA_2D
                         ? command->grid_dim[2] : width;
    uint32_t vram_pitch = command->opcode == GPGPU_CMD_DMA_2D
                        ? command->block_dim[0] : width;
    uint32_t bytes = MIN(width - copy->row_offset, chunk_size);
    uint64_t guest = command->kernel_addr +
        (uint64_t)copy->row * guest_pitch + copy->row_offset;
    uint64_t vram = command->kernel_args +
        (uint64_t)copy->row * vram_pitch + copy->row_offset;
    MemTxResult tx_result;

    if (command->opcode == GPGPU_CMD_D2D) {
        uint64_t source = command->kernel_addr + copy->row_offset;
        uint64_t target = command->kernel_args + copy->row_offset;

        if (copy->reset_generation != s->reset_generation || !bytes ||
            !gpgpu_vm_copy_chunk(s, command->flags & GPGPU_CMD_CONTEXT_MASK,
                                 source, target, bytes)) {
            return -1;
        }
        copy->row_offset += bytes;
        return copy->row_offset == width ? 1 : 0;
    }

    if (copy->reset_generation != s->reset_generation || !bytes ||
        copy->row >= height || guest + bytes < guest ||
        vram > s->vram_size || bytes > s->vram_size - vram) {
        return -1;
    }
    if (gpgpu_fast_copy_conflict(s, vram, bytes)) {
        return 2;
    }
    if (from_vram) {
        gpgpu_vm_access_lock_all(s);
        memcpy(s->copy_buffer, s->vram_ptr + vram, bytes);
        gpgpu_vm_access_unlock_all(s);
        tx_result = pci_dma_write(PCI_DEVICE(s), guest,
                                  s->copy_buffer, bytes);
    } else {
        tx_result = pci_dma_read(PCI_DEVICE(s), guest,
                                 s->copy_buffer, bytes);
        if (tx_result == MEMTX_OK) {
            gpgpu_vm_access_lock_all(s);
            memcpy(s->vram_ptr + vram, s->copy_buffer, bytes);
            gpgpu_vm_access_unlock_all(s);
        }
    }
    if (tx_result != MEMTX_OK) {
        return -1;
    }
    if (from_vram) {
        s->perf.dma_from_vram_bytes += bytes;
    } else {
        s->perf.dma_to_vram_bytes += bytes;
    }
    copy->row_offset += bytes;
    if (copy->row_offset == width) {
        copy->row_offset = 0;
        copy->row++;
    }
    return copy->row == height ? 1 : 0;
}

static void gpgpu_copy_ring_tick(void *opaque)
{
    GPGPUState *s = opaque;
    GPGPURingState *ring = &s->copy_ring;
    GPGPUCopyContinuation *copy = &s->copy_continuation;
    int result;

    if (!gpgpu_copy_ring_valid(s) ||
        !(s->global_ctrl & GPGPU_CTRL_ENABLE) ||
        (uint32_t)(ring->tail - ring->head) > ring->size) {
        gpgpu_raise_error(s, GPGPU_ERR_RING_FAULT);
        return;
    }
    if (!copy->active && ring->head != ring->tail) {
        uint64_t offset = ring->base +
            ((ring->head & (ring->size - 1)) * GPGPU_CMD_SIZE);
        GPGPUCommand command = { 0 };

        memcpy(&command, s->vram_ptr + offset, sizeof(command));
        gpgpu_command_from_le(&command);
        if (!gpgpu_command_valid(&command, false) ||
            (command.opcode != GPGPU_CMD_DMA &&
             command.opcode != GPGPU_CMD_DMA_2D &&
             command.opcode != GPGPU_CMD_D2D) ||
            command.seqno <= ring->last_seq) {
            ring->fault_seq = command.seqno;
            ring->head++;
            gpgpu_raise_error(s, GPGPU_ERR_BAD_ABI |
                                GPGPU_ERR_RING_FAULT);
            return;
        }
        ring->last_seq = command.seqno;
        *copy = (GPGPUCopyContinuation) {
            .active = true,
            .reset_generation = s->reset_generation,
            .command = command,
        };
        gpgpu_trace_emit_command(s, GPGPU_TRACE_ENGINE_BEGIN,
                                 &command, 0, 0);
    }
    if (!copy->active) {
        return;
    }
    result = gpgpu_copy_step(s, copy);
    if (result == 2) {
        return;
    }
    if (result < 0) {
        GPGPUCommand command = copy->command;

        memset(copy, 0, sizeof(*copy));
        ring->head++;
        ring->fault_seq = command.seqno;
        gpgpu_trace_emit_command(s, GPGPU_TRACE_ENGINE_END,
                                 &command, result, 0);
        gpgpu_raise_error(s, GPGPU_ERR_DMA_FAULT);
        return;
    }
    if (result > 0) {
        GPGPUCommand command = copy->command;

        memset(copy, 0, sizeof(*copy));
        ring->head++;
        s->perf.commands++;
        ring->completed_seq = command.seqno;
        gpgpu_trace_emit_command(s, GPGPU_TRACE_ENGINE_END,
                                 &command, 0, 0);
        gpgpu_trace_emit_command(s, GPGPU_TRACE_FENCE_PUBLISH,
                                 &command, 0, 0);
        if (!(command.flags & GPGPU_CMD_FLAG_NO_IRQ)) {
            s->irq_status |= GPGPU_IRQ_DMA_DONE;
        }
    }
    gpgpu_update_irq(s);
    if (copy->active || ring->head != ring->tail) {
        qemu_bh_schedule(s->copy_ring_bh);
    }
}

static void gpgpu_raise_error(GPGPUState *s, uint32_t bits)
{
    s->perf.errors++;
    s->error_status |= bits;
    s->global_status |= GPGPU_STATUS_ERROR;
    s->irq_status |= GPGPU_IRQ_ERROR;
    gpgpu_update_irq(s);
}

static int gpgpu_execute_current(GPGPUState *s, bool started)
{
    bool is_fast = (s->kernel.shared_mem_size & GPGPU_FAST_KERNEL_MASK) ==
                   GPGPU_FAST_KERNEL_MAGIC;
    int result;

    if (is_fast) {
        if (!started) {
            s->fast_async.started_ns =
                qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
            result = gpgpu_fast_start_kernel(s);
        } else {
            result = gpgpu_fast_poll_kernel(s);
        }
        if (result == GPGPU_EXEC_DONE || result == GPGPU_EXEC_FAILED) {
            s->perf.commands++;
            s->perf.fast_commands++;
            s->perf.exec_ns += qemu_clock_get_ns(QEMU_CLOCK_REALTIME) -
                               s->fast_async.started_ns;
            s->fast_async.started_ns = 0;
        }
        return result;
    }
    result = started ? gpgpu_core_poll_kernel(s)
                     : gpgpu_core_start_kernel(s);
    if (result == GPGPU_EXEC_DONE || result == GPGPU_EXEC_FAILED) {
        s->perf.commands++;
        s->perf.rv32_commands++;
        s->perf.exec_ns += qemu_clock_get_ns(QEMU_CLOCK_REALTIME) -
                           s->warp_scheduler.dispatch_started_ns;
        s->warp_scheduler.dispatch_started_ns = 0;
    }
    return result;
}

static bool gpgpu_ring_config_valid(GPGPUState *s)
{
    uint64_t bytes = (uint64_t)s->ring.size * GPGPU_CMD_SIZE;

    return (s->ring.ctrl & GPGPU_RING_ENABLE) &&
           s->ring.size >= GPGPU_RING_MIN_ENTRIES &&
           s->ring.size <= GPGPU_RING_MAX_ENTRIES &&
           !(s->ring.size & (s->ring.size - 1)) &&
           !(s->ring.base & (GPGPU_CMD_SIZE - 1)) &&
           s->ring.base <= s->vram_size && bytes <= s->vram_size - s->ring.base;
}

static bool gpgpu_ring_preflight(GPGPUState *s)
{
    if (!gpgpu_ring_config_valid(s)) {
        gpgpu_raise_error(s, GPGPU_ERR_RING_FAULT);
        return false;
    }
    if (!(s->global_ctrl & GPGPU_CTRL_ENABLE)) {
        gpgpu_raise_error(s, GPGPU_ERR_DISABLED);
        return false;
    }
    if ((uint32_t)(s->ring.tail - s->ring.head) > s->ring.size) {
        gpgpu_raise_error(s, GPGPU_ERR_RING_FAULT);
        return false;
    }
    return true;
}

static void gpgpu_command_from_le(GPGPUCommand *command)
{
    command->version = le32_to_cpu(command->version);
    command->opcode = le32_to_cpu(command->opcode);
    command->seqno = le64_to_cpu(command->seqno);
    command->kernel_addr = le64_to_cpu(command->kernel_addr);
    command->kernel_args = le64_to_cpu(command->kernel_args);
    for (unsigned i = 0; i < 3; i++) {
        command->grid_dim[i] = le32_to_cpu(command->grid_dim[i]);
        command->block_dim[i] = le32_to_cpu(command->block_dim[i]);
    }
    command->shared_mem_size = le32_to_cpu(command->shared_mem_size);
    command->flags = le32_to_cpu(command->flags);
}

static bool gpgpu_command_valid(const GPGPUCommand *command, bool embedded)
{
    bool is_dma;
    bool is_event;

    is_dma = command->opcode == GPGPU_CMD_DMA ||
             command->opcode == GPGPU_CMD_DMA_2D ||
             command->opcode == GPGPU_CMD_D2D;
    is_event = command->opcode == GPGPU_CMD_EVENT_RECORD;
    if (command->version != GPGPU_CMD_VERSION ||
        (command->opcode != GPGPU_CMD_DISPATCH && !is_dma && !is_event) ||
        (command->flags & ~GPGPU_CMD_FLAG_VALID_MASK) ||
        !(command->flags & GPGPU_CMD_FLAG_VM) ||
        (command->flags & GPGPU_CMD_CONTEXT_MASK) >= GPGPU_VM_MAX_CONTEXTS ||
        (embedded ? command->seqno != 0 : command->seqno == 0) ||
        (!is_dma && (command->flags & GPGPU_CMD_FLAG_DMA_FROM_VRAM)) ||
        (command->opcode == GPGPU_CMD_DMA &&
         (!command->grid_dim[0] ||
          command->grid_dim[0] > GPGPU_DMA_MAX_BYTES)) ||
        (command->opcode == GPGPU_CMD_DMA_2D &&
         (!command->grid_dim[0] || !command->grid_dim[1] ||
          command->grid_dim[0] > command->grid_dim[2] ||
          command->grid_dim[0] > command->block_dim[0] ||
          (uint64_t)command->grid_dim[0] * command->grid_dim[1] >
              GPGPU_DMA_MAX_BYTES)) ||
        (command->opcode == GPGPU_CMD_D2D &&
         (!command->grid_dim[0] ||
          command->grid_dim[0] > GPGPU_DMA_MAX_BYTES ||
          command->kernel_addr > UINT32_MAX ||
          command->kernel_args > UINT32_MAX ||
          command->grid_dim[1] || command->grid_dim[2] ||
          command->block_dim[0] || command->block_dim[1] ||
          command->block_dim[2] || command->shared_mem_size ||
          (command->flags & GPGPU_CMD_FLAG_DMA_FROM_VRAM) ||
          command->kernel_addr + command->grid_dim[0] > (1ULL << 32) ||
          command->kernel_args + command->grid_dim[0] > (1ULL << 32) ||
          (command->kernel_addr <
               command->kernel_args + command->grid_dim[0] &&
           command->kernel_args <
               command->kernel_addr + command->grid_dim[0]))) ||
        (is_event &&
         (!command->kernel_addr || (command->kernel_addr & 7) ||
          command->kernel_args || command->grid_dim[0] ||
          command->grid_dim[1] || command->grid_dim[2] ||
          command->block_dim[0] || command->block_dim[1] ||
          command->block_dim[2] || command->shared_mem_size))) {
        return false;
    }
    return true;
}

static bool gpgpu_indirect_valid(const GPGPUCommand *command)
{
    return command->version == GPGPU_CMD_VERSION &&
           command->opcode == GPGPU_CMD_INDIRECT &&
           !(command->flags & ~GPGPU_CMD_FLAG_VALID_MASK) &&
           (command->flags & GPGPU_CMD_FLAG_VM) &&
           !(command->flags & GPGPU_CMD_FLAG_DMA_FROM_VRAM) &&
           (command->flags & GPGPU_CMD_CONTEXT_MASK) <
               GPGPU_VM_MAX_CONTEXTS &&
           command->seqno && command->kernel_addr &&
           !(command->kernel_addr & (GPGPU_CMD_SIZE - 1)) &&
           !command->kernel_args && command->grid_dim[0] &&
           command->grid_dim[0] <= GPGPU_IB_MAX_COMMANDS &&
           !command->grid_dim[1] && !command->grid_dim[2] &&
           !command->block_dim[0] && !command->block_dim[1] &&
           !command->block_dim[2] && !command->shared_mem_size;
}

static int gpgpu_execute_command(GPGPUState *s,
                                 const GPGPUCommand *command,
                                 bool *used_dma, bool started)
{
    bool is_dma = command->opcode == GPGPU_CMD_DMA ||
                  command->opcode == GPGPU_CMD_DMA_2D ||
                  command->opcode == GPGPU_CMD_D2D;
    bool is_event = command->opcode == GPGPU_CMD_EVENT_RECORD;

    if (used_dma && is_dma) {
        *used_dma = true;
    }
    if (!is_dma && !is_event) {
        s->kernel.kernel_addr = command->kernel_addr;
        s->kernel.kernel_args = command->kernel_args;
        memcpy(s->kernel.grid_dim, command->grid_dim,
               sizeof(s->kernel.grid_dim));
        memcpy(s->kernel.block_dim, command->block_dim,
               sizeof(s->kernel.block_dim));
        s->kernel.shared_mem_size = command->shared_mem_size;
        s->kernel.context_id = command->flags & GPGPU_CMD_CONTEXT_MASK;
        if (!gpgpu_dispatch_validate(s)) {
            return -2;
        }
        return gpgpu_execute_current(s, started);
    }
    if (command->opcode == GPGPU_CMD_DMA) {
        int result = gpgpu_dma_transfer(
            s, command->kernel_addr, command->kernel_args,
            command->grid_dim[0],
            command->flags & GPGPU_CMD_FLAG_DMA_FROM_VRAM) ? 0 : -1;
        s->perf.commands++;
        return result;
    }
    if (command->opcode == GPGPU_CMD_DMA_2D) {
        int result = gpgpu_dma_transfer_2d(
            s, command->kernel_addr, command->kernel_args,
            command->grid_dim[0], command->grid_dim[1],
            command->grid_dim[2], command->block_dim[0],
            command->flags & GPGPU_CMD_FLAG_DMA_FROM_VRAM) ? 0 : -1;
        s->perf.commands++;
        return result;
    }
    if (command->opcode == GPGPU_CMD_D2D) {
        GPGPUCopyContinuation copy = {
            .active = true,
            .reset_generation = s->reset_generation,
            .command = *command,
        };
        int result;

        do {
            result = gpgpu_copy_step(s, &copy);
        } while (result == 0);
        s->perf.commands++;
        return result > 0 ? 0 : -1;
    }
    s->perf.commands++;
    return gpgpu_event_record_timestamp(s, command->kernel_addr) ? 0 : -1;
}

static uint32_t gpgpu_command_fault_bits(const GPGPUCommand *command,
                                         bool used_dma, int result)
{
    if (result == -2) {
        return GPGPU_ERR_INVALID_CMD;
    }
    return used_dma || command->opcode == GPGPU_CMD_DMA ||
           command->opcode == GPGPU_CMD_DMA_2D ||
           command->opcode == GPGPU_CMD_D2D ||
           command->opcode == GPGPU_CMD_EVENT_RECORD
         ? GPGPU_ERR_DMA_FAULT : GPGPU_ERR_KERNEL_FAULT;
}

static bool gpgpu_publish_managed_fault(GPGPUState *s)
{
    GPGPUManagedFault *fault = &s->managed_fault;
    uint16_t group;
    uint32_t context;
    uint32_t va;
    uint32_t access;

    if (fault->valid ||
        !gpgpu_core_next_fault(s, &group, &context, &va, &access)) {
        return false;
    }

    fault->valid = true;
    fault->token = ++s->next_fault_token;
    if (!fault->token) {
        fault->token = ++s->next_fault_token;
    }
    fault->context_id = context;
    fault->va = va;
    fault->access = access;
    fault->reset_generation = s->reset_generation;
    fault->dispatch_id = s->continuation.trace_outer_valid
                       ? s->continuation.trace_outer.dispatch_id : 0;
    fault->group = group;
    gpgpu_trace_emit_command(s, GPGPU_TRACE_GPUVA_FAULT,
                             &s->continuation.outer, 0,
                             s->continuation.ib_cursor);
    s->irq_status |= GPGPU_IRQ_MANAGED_FAULT;
    gpgpu_update_irq(s);
    return true;
}

static bool gpgpu_ring_process_one(GPGPUState *s)
{
    uint64_t offset;
    GPGPUCommand command = { 0 };
    GPGPURingContinuation *continuation = &s->continuation;
    uint32_t fault_bits = GPGPU_ERR_INVALID_CMD;
    bool used_dma;
    bool indirect;
    int result = 0;

    if (!continuation->active && s->ring.head == s->ring.tail) {
        return false;
    }
    if (continuation->active) {
        command = continuation->outer;
    } else {
        offset = s->ring.base +
            ((s->ring.head & (s->ring.size - 1)) * GPGPU_CMD_SIZE);
        memcpy(&command, s->vram_ptr + offset, sizeof(command));
        gpgpu_command_from_le(&command);
        indirect = command.opcode == GPGPU_CMD_INDIRECT;
        if ((!indirect && !gpgpu_command_valid(&command, false)) ||
            (indirect && !gpgpu_indirect_valid(&command)) ||
            command.seqno <= s->ring.last_seq) {
            s->ring.fault_seq = command.seqno;
            s->ring.head++;
            s->global_status &= ~GPGPU_STATUS_BUSY;
            s->global_status |= GPGPU_STATUS_READY;
            gpgpu_raise_error(s, GPGPU_ERR_BAD_ABI | GPGPU_ERR_RING_FAULT);
            return false;
        }
        s->ring.last_seq = command.seqno;
        *continuation = (GPGPURingContinuation) {
            .active = true,
            .indirect = indirect,
            .outer = command,
        };
        continuation->trace_outer_valid = gpgpu_trace_snapshot_outer(
            s, command.seqno, &continuation->trace_outer);
        if (s->fault_inject & GPGPU_FAULT_HANG_NEXT) {
            s->fault_inject &= ~GPGPU_FAULT_HANG_NEXT;
            s->global_status &= ~GPGPU_STATUS_READY;
            s->global_status |= GPGPU_STATUS_BUSY;
            s->ring.fault_seq = command.seqno;
            return false;
        }
        if (!indirect) {
            gpgpu_trace_emit_command(s, GPGPU_TRACE_ENGINE_BEGIN,
                                     &command, 0, 0);
        }
        if (indirect) {
            uint32_t context_id = command.flags & GPGPU_CMD_CONTEXT_MASK;
            MemTxResult tx_result = pci_dma_read(
                PCI_DEVICE(s), command.kernel_addr, s->ib_commands,
                command.grid_dim[0] * sizeof(s->ib_commands[0]));

            if (tx_result != MEMTX_OK) {
                result = GPGPU_EXEC_FAILED;
                fault_bits = GPGPU_ERR_DMA_FAULT;
            }
            continuation->ib_count = command.grid_dim[0];
            for (uint32_t index = 0; result == 0 &&
                 index < continuation->ib_count; index++) {
                GPGPUCommand *embedded = &s->ib_commands[index];

                gpgpu_command_from_le(embedded);
                if (!gpgpu_command_valid(embedded, true) ||
                    (embedded->flags & GPGPU_CMD_CONTEXT_MASK) != context_id) {
                    result = GPGPU_EXEC_FAILED;
                    fault_bits = GPGPU_ERR_BAD_ABI | GPGPU_ERR_RING_FAULT;
                }
            }
        }
        s->global_status &= ~GPGPU_STATUS_READY;
        s->global_status |= GPGPU_STATUS_BUSY;
        s->irq_status &= ~GPGPU_IRQ_KERNEL_DONE;
    }

    indirect = continuation->indirect;
    used_dma = continuation->used_dma;
    if (continuation->abort) {
        result = gpgpu_execute_current(s, continuation->rv32_started);
        if (result == GPGPU_EXEC_RUNNING || result == GPGPU_EXEC_WAITING) {
            return false;
        }
        fault_bits = GPGPU_ERR_PAGE_FAULT | GPGPU_ERR_KERNEL_FAULT;
    } else if (result == 0 && indirect) {
        while (continuation->ib_cursor < continuation->ib_count) {
            GPGPUCommand *embedded =
                &s->ib_commands[continuation->ib_cursor];
            GPGPUCommand traced = *embedded;

            traced.seqno = continuation->outer.seqno;
            if (!continuation->rv32_started) {
                gpgpu_trace_emit_command(s, GPGPU_TRACE_ENGINE_BEGIN,
                                         &traced, 0,
                                         continuation->ib_cursor);
            }

            result = gpgpu_execute_command(s, embedded, &used_dma,
                                           continuation->rv32_started);
            if (result == GPGPU_EXEC_DONE) {
                gpgpu_trace_emit_command(s, GPGPU_TRACE_ENGINE_END,
                                         &traced, 0,
                                         continuation->ib_cursor);
                continuation->rv32_started = false;
                continuation->ib_cursor++;
                continue;
            }
            if (result == GPGPU_EXEC_RUNNING ||
                result == GPGPU_EXEC_WAITING) {
                continuation->rv32_started = true;
            }
            fault_bits = gpgpu_command_fault_bits(embedded, used_dma, result);
            break;
        }
    } else {
        result = gpgpu_execute_command(s, &command, &used_dma,
                                       continuation->rv32_started);
        if (result == GPGPU_EXEC_RUNNING || result == GPGPU_EXEC_WAITING) {
            continuation->rv32_started = true;
        }
        fault_bits = gpgpu_command_fault_bits(&command, used_dma, result);
    }
    continuation->used_dma = used_dma;
    if (result == GPGPU_EXEC_WAITING) {
        gpgpu_publish_managed_fault(s);
        return false;
    }
    if (result == GPGPU_EXEC_RUNNING) {
        return false;
    }
    s->ring.head++;
    if (result < 0) {
        gpgpu_trace_emit_command(s, GPGPU_TRACE_ENGINE_END,
                                 &continuation->outer, result,
                                 continuation->ib_cursor);
        s->ring.fault_seq = command.seqno;
        s->managed_fault.valid = false;
        s->managed_fault.action_token = 0;
        s->irq_status &= ~GPGPU_IRQ_MANAGED_FAULT;
        memset(continuation, 0, sizeof(*continuation));
        s->global_status &= ~GPGPU_STATUS_BUSY;
        s->global_status |= GPGPU_STATUS_READY;
        gpgpu_raise_error(s, fault_bits);
        return false;
    }

    s->ring.completed_seq = command.seqno;
    if (!indirect) {
        gpgpu_trace_emit_command(s, GPGPU_TRACE_ENGINE_END,
                                 &command, 0, 0);
    }
    gpgpu_trace_emit_command(s, GPGPU_TRACE_FENCE_PUBLISH,
                             &command, 0, continuation->ib_cursor);
    if (!(command.flags & GPGPU_CMD_FLAG_NO_IRQ)) {
        s->irq_status |= GPGPU_IRQ_KERNEL_DONE;
        if (used_dma) {
            s->irq_status |= GPGPU_IRQ_DMA_DONE;
        }
    }
    memset(continuation, 0, sizeof(*continuation));
    if (s->ring.head == s->ring.tail) {
        s->global_status &= ~GPGPU_STATUS_BUSY;
        s->global_status |= GPGPU_STATUS_READY;
    }
    gpgpu_update_irq(s);
    return true;
}

static void gpgpu_ring_process(GPGPUState *s)
{
    if (!gpgpu_ring_preflight(s)) {
        return;
    }

    while (s->ring.head != s->ring.tail) {
        if (!gpgpu_ring_process_one(s)) {
            break;
        }
    }
}

static void gpgpu_ring_async_schedule(GPGPUState *s)
{
    if (s->async_delay_once_ns) {
        uint32_t delay_ns = s->async_delay_once_ns;

        s->async_delay_once_ns = 0;
        timer_mod_ns(s->ring_timer,
                     qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + delay_ns);
        return;
    }
    /* A normal doorbell schedules command-processor work immediately after
     * the MMIO callback returns.  A virtual-clock +1ns timer can stall while
     * all guest vCPUs are in WFI, even though host Fast workers are ready. */
    qemu_bh_schedule(s->ring_bh);
}

static void gpgpu_ring_async_tick(void *opaque)
{
    GPGPUState *s = opaque;

    if (s->direct_dispatch_active) {
        int result = gpgpu_execute_current(s, true);

        if (result == GPGPU_EXEC_RUNNING || result == GPGPU_EXEC_WAITING) {
            return;
        }
        s->direct_dispatch_active = false;
        s->kernel_failed = result < 0;
        if (result < 0) {
            gpgpu_raise_error(s, GPGPU_ERR_KERNEL_FAULT);
        }
        gpgpu_kernel_complete(s);
        return;
    }

    /* A resumed/aborted managed continuation is always deferred out of the
     * mailbox MMIO callback, including when its original ring was synchronous.
     * Only fetching a new item through this path requires ASYNC mode. */
    if ((!(s->ring.ctrl & GPGPU_RING_ASYNC) && !s->continuation.active) ||
        !gpgpu_ring_preflight(s) || s->ring.head == s->ring.tail) {
        s->global_status &= ~GPGPU_STATUS_BUSY;
        s->global_status |= GPGPU_STATUS_READY;
        return;
    }
    /* The doorbell-to-fetch boundary is asynchronous.  Once awake, a real
     * command processor keeps fetching the already-published ring until it
     * reaches tail; it does not pay a fresh host timer latency per packet.
     * Draining here is also what makes one captured graph a true batch while
     * preserving FIFO, final-fence and fault-at-first-bad-node semantics. */
    gpgpu_ring_process(s);
}

static bool gpgpu_dma_transfer(GPGPUState *s, uint64_t guest_addr,
                               uint64_t vram_offset, uint32_t size,
                               bool from_vram)
{
    const uint32_t chunk_size = 64 * KiB;
    uint8_t *buffer;
    uint32_t done = 0;
    MemTxResult tx_result = MEMTX_OK;

    if (vram_offset > s->vram_size ||
        size > s->vram_size - vram_offset) {
        return false;
    }

    buffer = g_malloc(MIN(size, chunk_size));
    while (done < size) {
        uint32_t bytes = MIN(size - done, chunk_size);

        if (from_vram) {
            gpgpu_vm_access_lock_all(s);
            memcpy(buffer, s->vram_ptr + vram_offset + done, bytes);
            gpgpu_vm_access_unlock_all(s);
            tx_result = pci_dma_write(PCI_DEVICE(s), guest_addr + done,
                                      buffer, bytes);
        } else {
            tx_result = pci_dma_read(PCI_DEVICE(s), guest_addr + done,
                                     buffer, bytes);
            if (tx_result == MEMTX_OK) {
                gpgpu_vm_access_lock_all(s);
                memcpy(s->vram_ptr + vram_offset + done, buffer, bytes);
                gpgpu_vm_access_unlock_all(s);
            }
        }
        if (tx_result != MEMTX_OK) {
            break;
        }
        done += bytes;
    }
    g_free(buffer);

    if (tx_result != MEMTX_OK) {
        return false;
    }
    if (from_vram) {
        s->perf.dma_from_vram_bytes += size;
    } else {
        s->perf.dma_to_vram_bytes += size;
    }
    return true;
}

static bool gpgpu_dma_transfer_2d(GPGPUState *s, uint64_t guest_addr,
                                  uint64_t vram_offset, uint32_t width,
                                  uint32_t height, uint32_t guest_pitch,
                                  uint32_t vram_pitch, bool from_vram)
{
    if (!width || !height || width > guest_pitch || width > vram_pitch ||
        (uint64_t)width * height > GPGPU_DMA_MAX_BYTES ||
        (uint64_t)(height - 1) * guest_pitch > UINT64_MAX - guest_addr ||
        (uint64_t)(height - 1) * vram_pitch > UINT64_MAX - vram_offset) {
        return false;
    }
    for (uint32_t row = 0; row < height; row++) {
        if (!gpgpu_dma_transfer(s,
                guest_addr + (uint64_t)row * guest_pitch,
                vram_offset + (uint64_t)row * vram_pitch,
                width, from_vram)) {
            return false;
        }
    }
    return true;
}

/* The marker timestamp is sampled by the modeled device only after the
 * descriptor reaches the physical ring head.  QEMU virtual time gives one
 * monotonic device clock shared by all streams while excluding host pauses. */
static bool gpgpu_event_record_timestamp(GPGPUState *s,
                                         uint64_t guest_addr)
{
    uint64_t timestamp = cpu_to_le64(
        qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));

    return pci_dma_write(PCI_DEVICE(s), guest_addr, &timestamp,
                         sizeof(timestamp)) == MEMTX_OK;
}

static void gpgpu_dma_start(GPGPUState *s, uint32_t ctrl)
{
    uint64_t guest_addr;
    uint64_t vram_offset;
    bool from_vram = ctrl & GPGPU_DMA_DIR_FROM_VRAM;

    if (!(s->global_ctrl & GPGPU_CTRL_ENABLE)) {
        gpgpu_raise_error(s, GPGPU_ERR_DISABLED | GPGPU_ERR_DMA_FAULT);
        return;
    }
    if ((s->dma.status & GPGPU_DMA_BUSY) || !s->dma.size ||
        s->dma.size > GPGPU_DMA_MAX_BYTES) {
        s->dma.status = GPGPU_DMA_ERROR;
        gpgpu_raise_error(s, GPGPU_ERR_DMA_FAULT);
        return;
    }

    guest_addr = from_vram ? s->dma.dst_addr : s->dma.src_addr;
    vram_offset = from_vram ? s->dma.src_addr : s->dma.dst_addr;
    s->dma.ctrl = ctrl;
    s->dma.status = GPGPU_DMA_BUSY;
    s->irq_status &= ~GPGPU_IRQ_DMA_DONE;
    if (!gpgpu_dma_transfer(s, guest_addr, vram_offset, s->dma.size,
                            from_vram)) {
        s->dma.status = GPGPU_DMA_ERROR;
        gpgpu_raise_error(s, GPGPU_ERR_DMA_FAULT);
        return;
    }
    s->dma.status = GPGPU_DMA_COMPLETE;
    if (ctrl & GPGPU_DMA_IRQ_ENABLE) {
        s->irq_status |= GPGPU_IRQ_DMA_DONE;
        gpgpu_update_irq(s);
    }
}



static uint64_t gpgpu_ctrl_read(void *opaque, hwaddr addr, unsigned size)
{
    GPGPUState *s = opaque;
    GPGPUFastOpPerf *fast_perf = &s->perf.fast_ops[s->fast_perf_select];

    (void)size;
#define READ64(lo, hi, value) \
    case lo: return (uint32_t)(value); \
    case hi: return (uint32_t)((value) >> 32)
    switch (addr) 
    {
        case GPGPU_REG_DEV_ID:
            return GPGPU_DEV_ID_VALUE;
        case GPGPU_REG_DEV_VERSION:
            return  GPGPU_DEV_VERSION_VALUE;
        case GPGPU_REG_DEV_CAPS:
            return GPGPU_ABI_VERSION;
        READ64(GPGPU_REG_VRAM_SIZE_LO, GPGPU_REG_VRAM_SIZE_HI,
               s->vram_size);
        READ64(GPGPU_REG_PRELOAD_BASE_LO, GPGPU_REG_PRELOAD_BASE_HI,
               s->preload_offset);
        READ64(GPGPU_REG_PRELOAD_SIZE_LO, GPGPU_REG_PRELOAD_SIZE_HI,
               s->preload_size);
        case GPGPU_REG_SINCOS_BASE_LO:
            return s->sincos_offset & 0xffffffff;
        case GPGPU_REG_SINCOS_SIZE_LO:
            return s->sincos_size & 0xffffffff;
        case GPGPU_REG_GLOBAL_STATUS:
            return s->global_status;
        case GPGPU_REG_GLOBAL_CTRL:
            return s->global_ctrl;
        case GPGPU_REG_GRID_DIM_X:
            return s->kernel.grid_dim[0];
        case GPGPU_REG_GRID_DIM_Y:
            return s->kernel.grid_dim[1];
        case GPGPU_REG_GRID_DIM_Z:
            return s->kernel.grid_dim[2];
        case GPGPU_REG_BLOCK_DIM_X:
            return s->kernel.block_dim[0];
        case GPGPU_REG_BLOCK_DIM_Y:
            return s->kernel.block_dim[1];
        case GPGPU_REG_BLOCK_DIM_Z:
            return s->kernel.block_dim[2];
        case GPGPU_REG_DMA_SRC_LO:
            return s->dma.src_addr&0xffffffff;
        case GPGPU_REG_DMA_SRC_HI:
            return (s->dma.src_addr>>32)&0xffffffff;
        case GPGPU_REG_DMA_DST_LO:
            return s->dma.dst_addr&0xffffffff;
        case GPGPU_REG_DMA_DST_HI:
            return (s->dma.dst_addr>>32)&0xffffffff;
        case GPGPU_REG_DMA_SIZE:
            return s->dma.size;
        case GPGPU_REG_DMA_CTRL:
            return s->dma.ctrl;
        case GPGPU_REG_DMA_STATUS:
            return s->dma.status;
        READ64(GPGPU_REG_KERNEL_ADDR_LO, GPGPU_REG_KERNEL_ADDR_HI,
               s->kernel.kernel_addr);
        READ64(GPGPU_REG_KERNEL_ARGS_LO, GPGPU_REG_KERNEL_ARGS_HI,
               s->kernel.kernel_args);
        case GPGPU_REG_SHARED_MEM_SIZE:
            return s->kernel.shared_mem_size;
        case GPGPU_REG_WARP_WORKERS:
            return s->warp_workers;
        READ64(GPGPU_REG_RING_BASE_LO, GPGPU_REG_RING_BASE_HI,
               s->ring.base);
        case GPGPU_REG_RING_SIZE:
            return s->ring.size;
        case GPGPU_REG_RING_HEAD:
            return s->ring.head;
        case GPGPU_REG_RING_TAIL:
            return s->ring.tail;
        READ64(GPGPU_REG_COMPLETED_SEQ_LO, GPGPU_REG_COMPLETED_SEQ_HI,
               s->ring.completed_seq);
        READ64(GPGPU_REG_FAULT_SEQ_LO, GPGPU_REG_FAULT_SEQ_HI,
               s->ring.fault_seq);
        case GPGPU_REG_RING_CTRL:
            return s->ring.ctrl;
        case GPGPU_REG_RESET_GENERATION:
            return s->reset_generation;
        case GPGPU_REG_FAULT_INJECT:
            return s->fault_inject;
        case GPGPU_REG_ASYNC_DELAY_ONCE:
            return s->async_delay_once_ns;
        READ64(GPGPU_REG_COPY_RING_BASE_LO,
               GPGPU_REG_COPY_RING_BASE_HI, s->copy_ring.base);
        case GPGPU_REG_COPY_RING_SIZE:
            return s->copy_ring.size;
        case GPGPU_REG_COPY_RING_HEAD:
            return s->copy_ring.head;
        case GPGPU_REG_COPY_RING_TAIL:
            return s->copy_ring.tail;
        READ64(GPGPU_REG_COPY_COMPLETED_SEQ_LO,
               GPGPU_REG_COPY_COMPLETED_SEQ_HI,
               s->copy_ring.completed_seq);
        READ64(GPGPU_REG_COPY_FAULT_SEQ_LO,
               GPGPU_REG_COPY_FAULT_SEQ_HI, s->copy_ring.fault_seq);
        case GPGPU_REG_COPY_RING_CTRL:
            return s->copy_ring.ctrl;
        case GPGPU_REG_TRACE_GPA_LO:
            return (uint32_t)s->trace.mailbox_gpa;
        case GPGPU_REG_TRACE_GPA_HI:
            return (uint32_t)(s->trace.mailbox_gpa >> 32);
        case GPGPU_REG_TRACE_STATUS:
            return (s->trace.enabled ? GPGPU_TRACE_STATUS_ENABLED : 0) |
                   (s->trace.error ? GPGPU_TRACE_STATUS_ERROR : 0);
        READ64(GPGPU_REG_TRACE_DROPPED_LO, GPGPU_REG_TRACE_DROPPED_HI,
               s->trace.dropped);
        READ64(GPGPU_REG_TRACE_ERRORS_LO, GPGPU_REG_TRACE_ERRORS_HI,
               s->trace.errors);
        case GPGPU_REG_PERF_CTRL:
            return 0;
        READ64(GPGPU_REG_PERF_COMMANDS_LO, GPGPU_REG_PERF_COMMANDS_HI,
               s->perf.commands);
        READ64(GPGPU_REG_PERF_FAST_LO, GPGPU_REG_PERF_FAST_HI,
               s->perf.fast_commands);
        READ64(GPGPU_REG_PERF_RV32_LO, GPGPU_REG_PERF_RV32_HI,
               s->perf.rv32_commands);
        READ64(GPGPU_REG_PERF_DMA_TO_VRAM_LO,
               GPGPU_REG_PERF_DMA_TO_VRAM_HI,
               s->perf.dma_to_vram_bytes);
        READ64(GPGPU_REG_PERF_DMA_FROM_VRAM_LO,
               GPGPU_REG_PERF_DMA_FROM_VRAM_HI,
               s->perf.dma_from_vram_bytes);
        READ64(GPGPU_REG_PERF_DOORBELLS_LO, GPGPU_REG_PERF_DOORBELLS_HI,
               s->perf.doorbells);
        READ64(GPGPU_REG_PERF_ERRORS_LO, GPGPU_REG_PERF_ERRORS_HI,
               s->perf.errors);
        READ64(GPGPU_REG_PERF_EXEC_NS_LO, GPGPU_REG_PERF_EXEC_NS_HI,
               s->perf.exec_ns);
        READ64(GPGPU_REG_PERF_MLP_FUSED_LO, GPGPU_REG_PERF_MLP_FUSED_HI,
               s->perf.mlp_fused);
        READ64(GPGPU_REG_PERF_VRAM_SAVED_LO, GPGPU_REG_PERF_VRAM_SAVED_HI,
               s->perf.vram_bytes_saved);
        READ64(GPGPU_REG_PERF_TLB_HIT_LO, GPGPU_REG_PERF_TLB_HIT_HI,
               s->perf.tlb_hits);
        READ64(GPGPU_REG_PERF_TLB_MISS_LO, GPGPU_REG_PERF_TLB_MISS_HI,
               s->perf.tlb_misses);
        READ64(GPGPU_REG_PERF_PAGE_WALK_LO, GPGPU_REG_PERF_PAGE_WALK_HI,
               s->perf.page_walks);
        READ64(GPGPU_REG_PERF_VM_FAULT_LO, GPGPU_REG_PERF_VM_FAULT_HI,
               s->perf.vm_faults);
        READ64(GPGPU_REG_PERF_TLB_CTX_INV_LO,
               GPGPU_REG_PERF_TLB_CTX_INV_HI,
               s->perf.tlb_context_invalidates);
        READ64(GPGPU_REG_PERF_TLB_RANGE_INV_LO,
               GPGPU_REG_PERF_TLB_RANGE_INV_HI,
               s->perf.tlb_range_invalidates);
        READ64(GPGPU_REG_PERF_WARP_BATCHES_LO,
               GPGPU_REG_PERF_WARP_BATCHES_HI, s->perf.warp_batches);
        READ64(GPGPU_REG_PERF_WARP_JOBS_LO, GPGPU_REG_PERF_WARP_JOBS_HI,
               s->perf.warp_jobs);
        READ64(GPGPU_REG_PERF_SIMT_INSNS_LO,
               GPGPU_REG_PERF_SIMT_INSNS_HI, s->perf.simt_instructions);
        READ64(GPGPU_REG_PERF_LANE_INSNS_LO,
               GPGPU_REG_PERF_LANE_INSNS_HI, s->perf.lane_instructions);
        READ64(GPGPU_REG_PERF_WORKER_BUSY_NS_LO,
               GPGPU_REG_PERF_WORKER_BUSY_NS_HI,
               s->perf.warp_worker_busy_ns);
        case GPGPU_REG_PERF_MAX_PARALLEL:
            return s->perf.max_parallel_workers;
        case GPGPU_REG_FAST_PERF_SELECT:
            return s->fast_perf_select;
        READ64(GPGPU_REG_FAST_PERF_CALLS_LO,
               GPGPU_REG_FAST_PERF_CALLS_HI, fast_perf->calls);
        READ64(GPGPU_REG_FAST_PERF_EXEC_NS_LO,
               GPGPU_REG_FAST_PERF_EXEC_NS_HI, fast_perf->exec_ns);
        READ64(GPGPU_REG_FAST_PERF_VM_CHECK_NS_LO,
               GPGPU_REG_FAST_PERF_VM_CHECK_NS_HI, fast_perf->vm_check_ns);
        READ64(GPGPU_REG_FAST_PERF_POOL_WAIT_NS_LO,
               GPGPU_REG_FAST_PERF_POOL_WAIT_NS_HI, fast_perf->pool_wait_ns);
        READ64(GPGPU_REG_FAST_PERF_WEIGHT_BYTES_LO,
               GPGPU_REG_FAST_PERF_WEIGHT_BYTES_HI,
               fast_perf->weight_read_bytes);
        READ64(GPGPU_REG_FAST_PERF_WRITE_BYTES_LO,
               GPGPU_REG_FAST_PERF_WRITE_BYTES_HI,
               fast_perf->intermediate_write_bytes);
        READ64(GPGPU_REG_FAST_MAP_HIT_LO, GPGPU_REG_FAST_MAP_HIT_HI,
               s->perf.fast_mapping_hits);
        READ64(GPGPU_REG_FAST_MAP_MISS_LO, GPGPU_REG_FAST_MAP_MISS_HI,
               s->perf.fast_mapping_misses);
        READ64(GPGPU_REG_FAST_MAP_INVALIDATE_LO,
               GPGPU_REG_FAST_MAP_INVALIDATE_HI,
               s->perf.fast_mapping_invalidates);
        case GPGPU_REG_FAST_MAP_ENTRIES:
            return s->fast_mapping_entries;
        case GPGPU_REG_SIMT_MODEL_VERSION:
            return GPGPU_SIMT_MODEL_VERSION;
        case GPGPU_REG_RESIDENT_WARPS_PER_SM:
            return s->resident_warps_per_sm;
        case GPGPU_REG_GLOBAL_MEM_LATENCY_CYCLES:
            return s->global_mem_latency_cycles;
        case GPGPU_REG_MODEL_CLOCK_HZ:
            return s->model_clock_hz;
        READ64(GPGPU_REG_DISPATCH_SIM_CYCLES_LO,
               GPGPU_REG_DISPATCH_SIM_CYCLES_HI,
               s->perf.dispatch_sim_cycles);
        READ64(GPGPU_REG_SM_CYCLES_SUM_LO, GPGPU_REG_SM_CYCLES_SUM_HI,
               s->perf.sm_cycles_sum);
        READ64(GPGPU_REG_IDLE_CYCLES_SUM_LO, GPGPU_REG_IDLE_CYCLES_SUM_HI,
               s->perf.idle_cycles_sum);
        READ64(GPGPU_REG_SCOREBOARD_STALL_WARP_CYCLES_LO,
               GPGPU_REG_SCOREBOARD_STALL_WARP_CYCLES_HI,
               s->perf.scoreboard_stall_warp_cycles);
        READ64(GPGPU_REG_LOAD_ISSUES_LO, GPGPU_REG_LOAD_ISSUES_HI,
               s->perf.load_issues);
        READ64(GPGPU_REG_LOAD_COMPLETIONS_LO,
               GPGPU_REG_LOAD_COMPLETIONS_HI, s->perf.load_completions);
        READ64(GPGPU_REG_WARP_SWITCHES_LO, GPGPU_REG_WARP_SWITCHES_HI,
               s->perf.warp_switches);
        READ64(GPGPU_REG_RESIDENT_WARPS_PEAK_LO,
               GPGPU_REG_RESIDENT_WARPS_PEAK_HI,
               s->perf.resident_warps_peak);
        READ64(GPGPU_REG_PENDING_LOADS_PEAK_LO,
               GPGPU_REG_PENDING_LOADS_PEAK_HI,
               s->perf.pending_loads_peak);
        case GPGPU_REG_WAITING_WARPS:
            return gpgpu_core_waiting_warps(s);
        case GPGPU_REG_PENDING_FAULT_GROUPS:
            return gpgpu_core_pending_fault_groups(s);
        READ64(GPGPU_REG_FAULT_WAIT_WARP_CYCLES_LO,
               GPGPU_REG_FAULT_WAIT_WARP_CYCLES_HI,
               s->perf.fault_wait_warp_cycles);
        case GPGPU_REG_MANAGED_FAULT_STATUS:
            return s->managed_fault.valid
                 ? GPGPU_MANAGED_FAULT_VALID | GPGPU_MANAGED_FAULT_WAITING : 0;
        READ64(GPGPU_REG_MANAGED_FAULT_TOKEN_LO,
               GPGPU_REG_MANAGED_FAULT_TOKEN_HI, s->managed_fault.token);
        case GPGPU_REG_MANAGED_FAULT_RECORD_SELECT:
            return 0;
        case GPGPU_REG_MANAGED_FAULT_RECORD_COUNT:
            return s->managed_fault.valid ? 1 : 0;
        case GPGPU_REG_MANAGED_FAULT_CONTEXT:
            return s->managed_fault.context_id;
        case GPGPU_REG_MANAGED_FAULT_VA:
            return s->managed_fault.va;
        case GPGPU_REG_MANAGED_FAULT_ACCESS:
            return s->managed_fault.access;
        case GPGPU_REG_MANAGED_FAULT_RESET_GENERATION:
            return s->managed_fault.reset_generation;
        READ64(GPGPU_REG_MANAGED_FAULT_DISPATCH_LO,
               GPGPU_REG_MANAGED_FAULT_DISPATCH_HI,
               s->managed_fault.dispatch_id);
        case GPGPU_REG_VM_CONTEXT_SELECT:
            return s->vm_context_select;
        READ64(GPGPU_REG_VM_ROOT_LO, GPGPU_REG_VM_ROOT_HI,
               s->vm_contexts[s->vm_context_select].root);
        case GPGPU_REG_VM_GENERATION:
            return s->vm_contexts[s->vm_context_select].generation;
        case GPGPU_REG_VM_CONTROL:
            return s->vm_contexts[s->vm_context_select].control;
        READ64(GPGPU_REG_VM_FAULT_ADDR_LO, GPGPU_REG_VM_FAULT_ADDR_HI,
               s->vm_fault_addr);
        case GPGPU_REG_VM_FAULT_CONTEXT:
            return s->vm_fault_context;
        case GPGPU_REG_VM_FAULT_ACCESS:
            return s->vm_fault_access;
        case GPGPU_REG_VM_INVALIDATE_START:
            return s->vm_invalidate_start;
        case GPGPU_REG_VM_INVALIDATE_PAGES:
            return s->vm_invalidate_pages;
        case GPGPU_REG_IRQ_ENABLE:
            return s->irq_enable;
        case GPGPU_REG_IRQ_STATUS:
            return s->irq_status;
        case GPGPU_REG_THREAD_ID_X:
            return s->simt.thread_id[0];
        case GPGPU_REG_THREAD_ID_Y:
            return s->simt.thread_id[1];
        case GPGPU_REG_THREAD_ID_Z:
            return s->simt.thread_id[2];
        case GPGPU_REG_BLOCK_ID_X:
            return s->simt.block_id[0];
        case GPGPU_REG_BLOCK_ID_Y:
            return s->simt.block_id[1];
        case GPGPU_REG_BLOCK_ID_Z:
            return s->simt.block_id[2];
        case GPGPU_REG_WARP_ID:
            return s->simt.warp_id;

        case GPGPU_REG_LANE_ID:
            return s->simt.lane_id;
        case GPGPU_REG_THREAD_MASK:
            return s->simt.thread_mask;
        
        case GPGPU_REG_ERROR_STATUS:
            return s->error_status;
        
        default:
            return 0;
    }
#undef READ64
    return 0;
}

static void gpgpu_reg64_write_lo(uint64_t *target, uint64_t value)
{
    *target = (*target & 0xffffffff00000000ULL) | (value & 0xffffffff);
}

static void gpgpu_reg64_write_hi(uint64_t *target, uint64_t value)
{
    *target = (*target & 0xffffffffULL) | ((value & 0xffffffff) << 32);
}

/* Both engines use the same layout. An idle enabled ring still owns its
 * backing. Drain before disabling, or use a reset to cancel outstanding work.
 */
static void gpgpu_ring_write(GPGPUState *s, hwaddr reg, uint32_t val)
{
    bool copy = reg >= GPGPU_REG_COPY_RING_BASE_LO;
    GPGPURingState *ring = copy ? &s->copy_ring : &s->ring;
    bool running = copy ? s->copy_continuation.active : s->continuation.active;
    bool enabled = ring->ctrl & GPGPU_RING_ENABLE;
    uint32_t pending = ring->tail - ring->head;

    if (copy) {
        reg -= GPGPU_REG_COPY_RING_BASE_LO - GPGPU_REG_RING_BASE_LO;
    }
    switch (reg) {
    case GPGPU_REG_RING_CTRL:
        val &= GPGPU_RING_ENABLE | GPGPU_RING_ASYNC;
        if (val != ring->ctrl && (running || pending)) {
            goto fault;
        }
        ring->ctrl = val;
        if ((val & GPGPU_RING_ENABLE) &&
            !(copy ? gpgpu_copy_ring_valid(s) : gpgpu_ring_config_valid(s))) {
            ring->ctrl = 0;
            goto fault;
        }
        return;
    case GPGPU_REG_RING_TAIL:
        /* Only forward progress within the free slots, including u32 wrap. */
        if (!enabled || pending > ring->size ||
            val - ring->tail > ring->size - pending) {
            goto fault;
        }
        ring->tail = val;
        return;
    default:
        if (enabled || running || pending) {
            goto fault;
        }
        if (reg == GPGPU_REG_RING_BASE_LO) {
            gpgpu_reg64_write_lo(&ring->base, val);
        } else if (reg == GPGPU_REG_RING_BASE_HI) {
            gpgpu_reg64_write_hi(&ring->base, val);
        } else {
            assert(reg == GPGPU_REG_RING_SIZE);
            ring->size = val;
        }
        return;
    }

fault:
    gpgpu_raise_error(s, GPGPU_ERR_RING_FAULT);
}

static void gpgpu_ctrl_write(void *opaque, hwaddr addr, uint64_t val,
                             unsigned size)
{
    GPGPUState *s = opaque;
    switch (addr) {
        case GPGPU_REG_GLOBAL_CTRL:
            if (val & GPGPU_CTRL_RESET) {
                device_cold_reset(DEVICE(s));
            } else {
                s->global_ctrl = val & GPGPU_CTRL_ENABLE;
            }
            break;
        case GPGPU_REG_GRID_DIM_X:
            s->kernel.grid_dim[0] = val;
            break;
        case GPGPU_REG_GRID_DIM_Y:
            s->kernel.grid_dim[1] = val;
            break;
        case GPGPU_REG_GRID_DIM_Z:
            s->kernel.grid_dim[2] = val;
            break;
        case GPGPU_REG_BLOCK_DIM_X:
            s->kernel.block_dim[0] = val;
            break;
        case GPGPU_REG_BLOCK_DIM_Y:
            s->kernel.block_dim[1] = val;
            break;
        case GPGPU_REG_BLOCK_DIM_Z:
            s->kernel.block_dim[2] = val;
            break;
        case GPGPU_REG_SHARED_MEM_SIZE:
            s->kernel.shared_mem_size = val;
            break;
        case GPGPU_REG_WARP_WORKERS:
            if ((s->global_status & GPGPU_STATUS_BUSY) ||
                !GPGPU_WARP_WORKERS_VALID(val)) {
                gpgpu_raise_error(s, GPGPU_ERR_BAD_ABI);
            } else {
                s->warp_workers = val;
            }
            break;
        case GPGPU_REG_DMA_SRC_LO:
            gpgpu_reg64_write_lo(&s->dma.src_addr, val);
            break;
        case GPGPU_REG_DMA_SRC_HI:
            gpgpu_reg64_write_hi(&s->dma.src_addr, val);
            break;
        case GPGPU_REG_DMA_DST_LO:
            gpgpu_reg64_write_lo(&s->dma.dst_addr, val);
            break;
        case GPGPU_REG_DMA_DST_HI:
            gpgpu_reg64_write_hi(&s->dma.dst_addr, val);
            break;
        case GPGPU_REG_DMA_SIZE:
            s->dma.size = val&0xffffffff;
            break;
        case GPGPU_REG_DMA_CTRL:
            s->dma.ctrl = val & (GPGPU_DMA_DIR_FROM_VRAM |
                                 GPGPU_DMA_IRQ_ENABLE);
            if (val & GPGPU_DMA_START) {
                gpgpu_dma_start(s, val & 0xffffffff);
            }
            break;
        case GPGPU_REG_RING_BASE_LO:
        case GPGPU_REG_RING_BASE_HI:
        case GPGPU_REG_RING_SIZE:
        case GPGPU_REG_RING_TAIL:
        case GPGPU_REG_RING_CTRL:
        case GPGPU_REG_COPY_RING_BASE_LO:
        case GPGPU_REG_COPY_RING_BASE_HI:
        case GPGPU_REG_COPY_RING_SIZE:
        case GPGPU_REG_COPY_RING_TAIL:
        case GPGPU_REG_COPY_RING_CTRL:
            gpgpu_ring_write(s, addr, val);
            break;
        case GPGPU_REG_FAULT_INJECT:
            s->fault_inject = val & GPGPU_FAULT_HANG_NEXT;
            break;
        case GPGPU_REG_ASYNC_DELAY_ONCE:
            s->async_delay_once_ns = MIN((uint64_t)val, 10000000ULL);
            break;
        case GPGPU_REG_PERF_CTRL:
            if (val & GPGPU_PERF_RESET) {
                memset(&s->perf, 0, sizeof(s->perf));
            }
            break;
        case GPGPU_REG_FAST_PERF_SELECT:
            if (val < GPGPU_FAST_OP_COUNT) {
                s->fast_perf_select = val;
            } else {
                gpgpu_raise_error(s, GPGPU_ERR_BAD_ABI);
            }
            break;
        case GPGPU_REG_VM_CONTEXT_SELECT:
            if (val < GPGPU_VM_MAX_CONTEXTS) {
                s->vm_context_select = val;
            } else {
                gpgpu_raise_error(s, GPGPU_ERR_BAD_ABI);
            }
            break;
        case GPGPU_REG_VM_ROOT_LO:
            gpgpu_fast_mapping_invalidate_context(
                s, s->vm_context_select);
            gpgpu_reg64_write_lo(&s->vm_contexts[s->vm_context_select].root,
                                  val);
            break;
        case GPGPU_REG_VM_ROOT_HI:
            gpgpu_fast_mapping_invalidate_context(
                s, s->vm_context_select);
            gpgpu_reg64_write_hi(&s->vm_contexts[s->vm_context_select].root,
                                  val);
            break;
        case GPGPU_REG_VM_GENERATION:
            s->vm_contexts[s->vm_context_select].generation = val;
            gpgpu_vm_invalidate(s, s->vm_context_select);
            break;
        case GPGPU_REG_VM_CONTROL:
            s->vm_contexts[s->vm_context_select].control =
                val & GPGPU_VM_CONTROL_ENABLE;
            gpgpu_vm_invalidate(s, s->vm_context_select);
            break;
        case GPGPU_REG_VM_INVALIDATE:
            if (val & GPGPU_VM_INVALIDATE_CONTEXT) {
                gpgpu_vm_invalidate(s, s->vm_context_select);
            } else if (val & GPGPU_VM_INVALIDATE_RANGE) {
                uint64_t end = (uint64_t)s->vm_invalidate_start +
                    (uint64_t)s->vm_invalidate_pages * GPGPU_VM_PAGE_SIZE;

                if (!s->vm_invalidate_pages ||
                    (s->vm_invalidate_start & GPGPU_VM_PAGE_MASK) ||
                    end > (1ULL << 32)) {
                    gpgpu_raise_error(s, GPGPU_ERR_BAD_ABI);
                } else {
                    gpgpu_vm_invalidate_range(s, s->vm_context_select,
                                              s->vm_invalidate_start,
                                              s->vm_invalidate_pages);
                }
            }
            break;
        case GPGPU_REG_VM_INVALIDATE_START:
            s->vm_invalidate_start = val;
            break;
        case GPGPU_REG_VM_INVALIDATE_PAGES:
            s->vm_invalidate_pages = val;
            break;
        case GPGPU_REG_MANAGED_FAULT_RECORD_SELECT:
            if (val) {
                gpgpu_raise_error(s, GPGPU_ERR_BAD_ABI);
            }
            break;
        case GPGPU_REG_MANAGED_ACTION_TOKEN_LO:
            gpgpu_reg64_write_lo(&s->managed_fault.action_token, val);
            break;
        case GPGPU_REG_MANAGED_ACTION_TOKEN_HI:
            gpgpu_reg64_write_hi(&s->managed_fault.action_token, val);
            break;
        case GPGPU_REG_MANAGED_FAULT_ACTION:
            if (!s->managed_fault.valid ||
                s->managed_fault.action_token != s->managed_fault.token ||
                s->managed_fault.reset_generation != s->reset_generation ||
                !s->continuation.active) {
                break;
            }
            if (val == GPGPU_MANAGED_ACTION_RESUME) {
                if (!gpgpu_core_resolve_fault(s, s->managed_fault.group)) {
                    break;
                }
                s->managed_fault.valid = false;
                gpgpu_trace_emit_command(s, GPGPU_TRACE_GPUVA_RESUME,
                                         &s->continuation.outer, 0,
                                         s->continuation.ib_cursor);
                s->managed_fault.action_token = 0;
                s->irq_status &= ~GPGPU_IRQ_MANAGED_FAULT;
                gpgpu_update_irq(s);
                gpgpu_ring_async_schedule(s);
            } else if (val == GPGPU_MANAGED_ACTION_ABORT) {
                gpgpu_core_cancel_kernel(s);
                s->continuation.abort = true;
                gpgpu_trace_emit_command(s, GPGPU_TRACE_GPUVA_ABORT,
                                         &s->continuation.outer, -1,
                                         s->continuation.ib_cursor);
                s->managed_fault.valid = false;
                s->managed_fault.action_token = 0;
                s->irq_status &= ~GPGPU_IRQ_MANAGED_FAULT;
                gpgpu_update_irq(s);
                gpgpu_ring_async_schedule(s);
            }
            break;
        case GPGPU_REG_IRQ_ENABLE:
            s->irq_enable = val&0xffffffff;
            gpgpu_update_irq(s);
            break;
        case GPGPU_REG_IRQ_STATUS:
            break;
        case GPGPU_REG_IRQ_ACK:
            s->irq_status &= ~(val & 0xffffffff);
            gpgpu_update_irq(s);
            break;
        case GPGPU_REG_TRACE_GPA_LO:
            gpgpu_reg64_write_lo(&s->trace.mailbox_gpa, val);
            break;
        case GPGPU_REG_TRACE_GPA_HI:
            gpgpu_reg64_write_hi(&s->trace.mailbox_gpa, val);
            break;
        case GPGPU_REG_TRACE_COMMIT:
            gpgpu_trace_mailbox_commit(s, val);
            break;
        case GPGPU_REG_THREAD_ID_X:
            s->simt.thread_id[0] = val&0xffffffff;
            break;
        case GPGPU_REG_THREAD_ID_Y:
            s->simt.thread_id[1] = val&0xffffffff;
            break;
        case GPGPU_REG_THREAD_ID_Z:
            s->simt.thread_id[2] = val&0xffffffff;
            break;
        case GPGPU_REG_BLOCK_ID_X:
            s->simt.block_id[0] = val&0xffffffff;
            break;
        case GPGPU_REG_BLOCK_ID_Y:
            s->simt.block_id[1] = val&0xffffffff;
            break;
        case GPGPU_REG_BLOCK_ID_Z:
            s->simt.block_id[2] = val&0xffffffff;
            break;
        case GPGPU_REG_WARP_ID:
            s->simt.warp_id = val&0xffffffff;
            break;
        case GPGPU_REG_LANE_ID:
            s->simt.lane_id = val&0xffffffff;
            break;
        case GPGPU_REG_THREAD_MASK:
            s->simt.thread_mask = val&0xffffffff;
            break;
        case GPGPU_REG_KERNEL_ADDR_LO:
            gpgpu_reg64_write_lo(&s->kernel.kernel_addr, val);
            break;
        case GPGPU_REG_KERNEL_ADDR_HI:
            gpgpu_reg64_write_hi(&s->kernel.kernel_addr, val);
            break;
        case GPGPU_REG_KERNEL_ARGS_LO:
            gpgpu_reg64_write_lo(&s->kernel.kernel_args, val);
            break;
        case GPGPU_REG_KERNEL_ARGS_HI:
            gpgpu_reg64_write_hi(&s->kernel.kernel_args, val);
            break;
        case GPGPU_REG_DISPATCH:
            if (!(s->global_ctrl & GPGPU_CTRL_ENABLE)) {
                gpgpu_raise_error(s, GPGPU_ERR_DISABLED);
                break;
            }
            if (s->global_status & GPGPU_STATUS_BUSY) {
                gpgpu_raise_error(s, GPGPU_ERR_BUSY);
                break;
            }
            if (!gpgpu_dispatch_validate(s)) {
                gpgpu_raise_error(s, 0);
                break;
            }
            s->global_status &= ~GPGPU_STATUS_READY;
            s->global_status |= GPGPU_STATUS_BUSY;
            s->irq_status &= ~GPGPU_IRQ_KERNEL_DONE;
            s->kernel.context_id = 0;
            gpgpu_update_irq(s);
            int exec_result = gpgpu_execute_current(s, false);
            s->kernel_failed = exec_result < 0;
            if (exec_result < 0) {
                gpgpu_raise_error(s, GPGPU_ERR_KERNEL_FAULT);
            }
            if (exec_result == GPGPU_EXEC_RUNNING ||
                exec_result == GPGPU_EXEC_WAITING) {
                s->direct_dispatch_active = true;
                gpgpu_ring_async_schedule(s);
            } else {
                gpgpu_kernel_complete(s);
            }
            break;
        
        case GPGPU_REG_ERROR_STATUS:
            s->error_status &= ~val;
            if (!s->error_status) {
                s->global_status &= ~GPGPU_STATUS_ERROR;
            }
            break;
        
        default:

            break;
    }
    
    
    (void)size;
}

static const MemoryRegionOps gpgpu_ctrl_ops = {
    .read = gpgpu_ctrl_read,
    .write = gpgpu_ctrl_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
};

static uint64_t gpgpu_vram_read(void *opaque, hwaddr addr, unsigned size)
{
    GPGPUState *s = opaque;
    uint64_t val=0;
    if (addr > s->vram_size || size > s->vram_size - addr) {
        gpgpu_raise_error(s, GPGPU_ERR_VRAM_FAULT);
        return 0;
    }
    gpgpu_vm_access_lock_all(s);
    memcpy(&val, s->vram_ptr + addr, size);
    gpgpu_vm_access_unlock_all(s);
    
    
    return val;
}

static void gpgpu_vram_write(void *opaque, hwaddr addr, uint64_t val,
                             unsigned size)
{
    GPGPUState *s = opaque;
    if (addr > s->vram_size || size > s->vram_size - addr) {
        gpgpu_raise_error(s, GPGPU_ERR_VRAM_FAULT);
        return;
    }
    gpgpu_vm_access_lock_all(s);
    memcpy(s->vram_ptr + addr, &val, size);
    gpgpu_vm_access_unlock_all(s);

}

static const MemoryRegionOps gpgpu_vram_ops = {
    .read = gpgpu_vram_read,
    .write = gpgpu_vram_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = {
        .min_access_size = 1,
        .max_access_size = 8,
    },
};

static uint64_t gpgpu_doorbell_read(void *opaque, hwaddr addr, unsigned size)
{
    GPGPUState *s = opaque;

    (void)size;
    if (addr == GPGPU_DOORBELL_SUBMIT) {
        return s->ring.head;
    }
    return addr == GPGPU_DOORBELL_COPY_SUBMIT ? s->copy_ring.head : 0;
}

static void gpgpu_doorbell_write(void *opaque, hwaddr addr, uint64_t val,
                                 unsigned size)
{
    GPGPUState *s = opaque;

    (void)size;
    s->perf.doorbells++;
    if (addr == GPGPU_DOORBELL_COPY_SUBMIT) {
        if ((uint32_t)val != s->copy_ring.tail ||
            !gpgpu_copy_ring_valid(s)) {
            gpgpu_raise_error(s, GPGPU_ERR_RING_FAULT);
            return;
        }
        if (s->copy_ring.head != s->copy_ring.tail) {
            qemu_bh_schedule(s->copy_ring_bh);
        }
        return;
    }
    if (addr != GPGPU_DOORBELL_SUBMIT ||
        (uint32_t)val != s->ring.tail) {
        gpgpu_raise_error(s, GPGPU_ERR_RING_FAULT);
        return;
    }
    if (s->ring.ctrl & GPGPU_RING_ASYNC) {
        if (!gpgpu_ring_preflight(s) || s->ring.head == s->ring.tail) {
            return;
        }
        if (!(s->global_status & GPGPU_STATUS_BUSY)) {
            s->global_status &= ~GPGPU_STATUS_READY;
            s->global_status |= GPGPU_STATUS_BUSY;
            gpgpu_ring_async_schedule(s);
        }
    } else {
        gpgpu_ring_process(s);
    }
}

static const MemoryRegionOps gpgpu_doorbell_ops = {
    .read = gpgpu_doorbell_read,
    .write = gpgpu_doorbell_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
};

static void gpgpu_kernel_complete(void *opaque)
{
    GPGPUState *s = opaque;
    s->global_status &= ~GPGPU_STATUS_BUSY;
    s->global_status |= GPGPU_STATUS_READY;
    if (!s->kernel_failed) {
        s->irq_status |= GPGPU_IRQ_KERNEL_DONE;
    }
    s->kernel_failed = false;
    s->async_delay_once_ns = 0;
    s->fault_inject = 0;
    gpgpu_update_irq(s);
}

static int gpgpu_load_blob(GPGPUState *s, const char *path,
                           uint64_t offset, uint64_t *size, Error **errp)
{
    if (!path) {
        *size = 0;
        return 0;
    }

    FILE *file = fopen(path, "rb");
    if (!file) {
        error_setg_errno(errp, errno, "gpgpu: cannot open '%s'", path);
        return -1;
    }

    int64_t file_size;
    if (fseeko(file, 0, SEEK_END) != 0 ||
        (file_size = ftello(file)) < 0 ||
        fseeko(file, 0, SEEK_SET) != 0) {
        error_setg_errno(errp, errno, "gpgpu: cannot size '%s'", path);
        fclose(file);
        return -1;
    }
    if (offset > s->vram_size ||
        (uint64_t)file_size > s->vram_size - offset) {
        error_setg(errp, "gpgpu: '%s' does not fit in VRAM", path);
        fclose(file);
        return -1;
    }

#ifdef CONFIG_POSIX
    if (s->vram_is_mmap && !(offset & (qemu_real_host_page_size() - 1))) {
        int map_flags = MAP_PRIVATE | MAP_FIXED;
#ifdef MAP_POPULATE
        /* Qwen touches almost the complete FP32 weight file for every token.
         * Populate it once during device realization so first-touch faults
         * and WSL file-cache readahead are outside the measured decode path. */
        map_flags |= MAP_POPULATE;
#endif
#ifdef POSIX_FADV_WILLNEED
        posix_fadvise(fileno(file), 0, file_size, POSIX_FADV_WILLNEED);
#endif
        void *mapped = mmap(s->vram_ptr + offset, file_size,
                            PROT_READ,
                            map_flags, fileno(file), 0);
        if (mapped != MAP_FAILED) {
#ifdef MADV_WILLNEED
            madvise(mapped, file_size, MADV_WILLNEED);
#endif
            fclose(file);
            *size = file_size;
            return 0;
        }
    }
#endif

    size_t bytes_read = fread(s->vram_ptr + offset, 1, file_size, file);
    fclose(file);
    if (bytes_read != (size_t)file_size) {
        error_setg(errp, "gpgpu: short read on '%s'", path);
        return -1;
    }

    *size = file_size;
    return 0;
}

static bool gpgpu_vram_alloc(GPGPUState *s)
{
#ifdef CONFIG_POSIX
    if (s->vram_size >= GiB || s->preload_file || s->sincos_file) {
        int flags = MAP_PRIVATE | MAP_ANONYMOUS;
#ifdef MAP_NORESERVE
        flags |= MAP_NORESERVE;
#endif
        s->vram_ptr = mmap(NULL, s->vram_size, PROT_READ | PROT_WRITE,
                           flags, -1, 0);
        if (s->vram_ptr != MAP_FAILED) {
            s->vram_is_mmap = true;
            return true;
        }
        s->vram_ptr = NULL;
    }
#endif
    s->vram_ptr = g_try_malloc0(s->vram_size);
    return s->vram_ptr != NULL;
}

static void gpgpu_vram_free(GPGPUState *s)
{
    if (!s->vram_ptr) {
        return;
    }
#ifdef CONFIG_POSIX
    if (s->vram_is_mmap) {
        munmap(s->vram_ptr, s->vram_size);
    } else
#endif
    {
        g_free(s->vram_ptr);
    }
    s->vram_ptr = NULL;
    s->vram_is_mmap = false;
}

static void gpgpu_realize(PCIDevice *pdev, Error **errp)
{
    GPGPUState *s = GPGPU(pdev);
    uint8_t *pci_conf = pdev->config;

    if (current_machine &&
        object_property_find(OBJECT(current_machine), "model-clock-hz")) {
        s->model_clock_hz = object_property_get_uint(
            OBJECT(current_machine), "model-clock-hz", &error_abort);
    }

    pci_config_set_interrupt_pin(pci_conf, 1);

    if (!GPGPU_WARP_WORKERS_VALID(s->warp_workers)) {
        error_setg(errp,
                   "gpgpu: warp_workers is fixed at 8 (got %u)",
                   s->warp_workers);
        return;
    }
    if (s->resident_warps_per_sm < GPGPU_RESIDENT_WARPS_MIN ||
        s->resident_warps_per_sm > GPGPU_RESIDENT_WARPS_MAX) {
        error_setg(errp,
                   "gpgpu: resident_warps_per_sm must be in [1, 32] "
                   "(got %u)", s->resident_warps_per_sm);
        return;
    }
    if (s->global_mem_latency_cycles > GPGPU_GLOBAL_MEM_LATENCY_MAX) {
        error_setg(errp,
                   "gpgpu: global_mem_latency_cycles must be in "
                   "[0, 1000000] (got %u)",
                   s->global_mem_latency_cycles);
        return;
    }

    if (!gpgpu_vram_alloc(s)) {
        error_setg(errp, "GPGPU: failed to allocate VRAM");
        return;
    }

    if (gpgpu_load_blob(s, s->preload_file, s->preload_offset,
                        &s->preload_size, errp) < 0 ||
        gpgpu_load_blob(s, s->sincos_file, s->sincos_offset,
                        &s->sincos_size, errp) < 0) {
        gpgpu_vram_free(s);
        return;
    }
    if (s->preload_size && s->sincos_size &&
        s->preload_offset < s->sincos_offset + s->sincos_size &&
        s->sincos_offset < s->preload_offset + s->preload_size) {
        error_setg(errp, "gpgpu: preload and sincos ranges overlap");
        gpgpu_vram_free(s);
        return;
    }

    /* BAR 0: control registers */
    memory_region_init_io(&s->ctrl_mmio, OBJECT(s), &gpgpu_ctrl_ops, s,
                          "gpgpu-ctrl", GPGPU_CTRL_BAR_SIZE);
    pci_register_bar(pdev, 0,
                     PCI_BASE_ADDRESS_SPACE_MEMORY |
                     PCI_BASE_ADDRESS_MEM_TYPE_64,
                     &s->ctrl_mmio);

    /* BAR 2: VRAM */
    memory_region_init_io(&s->vram, OBJECT(s), &gpgpu_vram_ops, s,
                          "gpgpu-vram", s->vram_size);
    pci_register_bar(pdev, 2,
                     PCI_BASE_ADDRESS_SPACE_MEMORY |
                     PCI_BASE_ADDRESS_MEM_TYPE_64 |
                     PCI_BASE_ADDRESS_MEM_PREFETCH,
                     &s->vram);

    /* BAR 4: doorbell registers */
    memory_region_init_io(&s->doorbell_mmio, OBJECT(s), &gpgpu_doorbell_ops, s,
                          "gpgpu-doorbell", GPGPU_DOORBELL_BAR_SIZE);
    pci_register_bar(pdev, 4,
                     PCI_BASE_ADDRESS_SPACE_MEMORY,
                     &s->doorbell_mmio);

    if (msix_init(pdev, GPGPU_MSIX_VECTORS,
                  &s->ctrl_mmio, 0, 0xFE000,
                  &s->ctrl_mmio, 0, 0xFF000,
                  0, errp)) {
        gpgpu_vram_free(s);
        return;
    }

    if (msi_init(pdev, 0, 1, true, false, errp) < 0) {
        goto fail_msix;
    }
    if (pcie_endpoint_cap_init(pdev, 0x80) < 0) {
        error_setg(errp, "gpgpu: PCIe endpoint capability unavailable");
        goto fail_msi;
    }
    pcie_cap_flr_init(pdev);
    pcie_cap_deverr_init(pdev);
    if (pcie_aer_init(pdev, 1, 0x100, 0x40, errp) < 0) {
        goto fail_pcie;
    }
    for (unsigned i = 0; i < GPGPU_MSIX_VECTORS; i++) {
        msix_vector_use(pdev, i);
    }

    s->ring_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL,
                                 gpgpu_ring_async_tick, s);
    s->ring_bh = qemu_bh_new(gpgpu_ring_async_tick, s);
    s->copy_ring_bh = qemu_bh_new(gpgpu_copy_ring_tick, s);
    s->copy_buffer = g_malloc(64 * KiB);
    gpgpu_core_pool_init(s);
    if (!gpgpu_fast_init(s)) {
        gpgpu_core_pool_cleanup(s);
        qemu_bh_delete(s->ring_bh);
        qemu_bh_delete(s->copy_ring_bh);
        g_free(s->copy_buffer);
        s->copy_buffer = NULL;
        timer_free(s->ring_timer);
        error_setg(errp, "gpgpu: fixed 8-thread fast pool unavailable");
        msix_unuse_all_vectors(pdev);
        pcie_aer_exit(pdev);
        goto fail_pcie;
    }

    gpgpu_trace_init(s);
    s->global_status = GPGPU_STATUS_READY;
    return;

fail_pcie:
    pcie_cap_exit(pdev);
fail_msi:
    msi_uninit(pdev);
fail_msix:
    msix_uninit(pdev, &s->ctrl_mmio, &s->ctrl_mmio);
    gpgpu_vram_free(s);
}

static void gpgpu_exit(PCIDevice *pdev)
{
    GPGPUState *s = GPGPU(pdev);

    gpgpu_fast_cleanup(s);
    gpgpu_core_pool_cleanup(s);
    gpgpu_trace_reset(s);
    gpgpu_trace_cleanup(s);
    timer_free(s->ring_timer);
    qemu_bh_delete(s->ring_bh);
    qemu_bh_delete(s->copy_ring_bh);
    g_free(s->copy_buffer);
    s->copy_buffer = NULL;
    gpgpu_vram_free(s);
    pcie_aer_exit(pdev);
    pcie_cap_exit(pdev);
    msix_unuse_all_vectors(pdev);
    msix_uninit(pdev, &s->ctrl_mmio, &s->ctrl_mmio);
    msi_uninit(pdev);
}

static void gpgpu_reset(DeviceState *dev)
{
    GPGPUState *s = GPGPU(dev);

    /* Invalidate all asynchronous completions before cancelling workers. */
    s->reset_generation++;
    gpgpu_core_pool_reset(s);
    /* Generation changes reject stale commits.  Wait before invalidating
     * mappings or clearing VRAM so a retired worker cannot write afterward. */
    gpgpu_fast_async_reset(s);
    gpgpu_trace_reset(s);
    gpgpu_fast_mapping_reset(s);
    s->fast_perf_select = 0;
    s->fast_active_op = GPGPU_FAST_OP_NONE;
    s->global_ctrl = 0;
    s->global_status = GPGPU_STATUS_READY;
    s->error_status = 0;
    s->irq_enable = 0;
    s->irq_status = 0;
    memset(&s->kernel, 0, sizeof(s->kernel));
    memset(&s->dma, 0, sizeof(s->dma));
    memset(&s->ring, 0, sizeof(s->ring));
    memset(&s->copy_ring, 0, sizeof(s->copy_ring));
    memset(&s->copy_continuation, 0, sizeof(s->copy_continuation));
    memset(&s->continuation, 0, sizeof(s->continuation));
    memset(&s->managed_fault, 0, sizeof(s->managed_fault));
    memset(&s->simt, 0, sizeof(s->simt));
    memset(s->vm_contexts, 0, sizeof(s->vm_contexts));
    memset(s->tlb, 0, sizeof(s->tlb));
    s->vm_context_select = 0;
    s->vm_fault_addr = 0;
    s->vm_fault_context = 0;
    s->vm_fault_access = 0;
    s->vm_invalidate_start = 0;
    s->vm_invalidate_pages = 0;
    s->tlb_clock = 0;
    s->kernel_failed = false;
    s->direct_dispatch_active = false;
    s->async_delay_once_ns = 0;
    timer_del(s->ring_timer);
    qemu_bh_cancel(s->ring_bh);
    qemu_bh_cancel(s->copy_ring_bh);
    gpgpu_update_irq(s);
    if (s->vram_ptr && !s->preload_file && !s->sincos_file) {
#ifdef __linux__
        /* Reset the anonymous backing without faulting in 24 GiB on six cards. */
        if (s->vram_is_mmap && !madvise(s->vram_ptr, s->vram_size, MADV_DONTNEED)) {
            return;
        }
#endif
        memset(s->vram_ptr, 0, s->vram_size);
    }
}

static const Property gpgpu_properties[] = {
    DEFINE_PROP_UINT32("num_cus", GPGPUState, num_cus,
                       GPGPU_DEFAULT_NUM_CUS),
    DEFINE_PROP_UINT32("warps_per_cu", GPGPUState, warps_per_cu,
                       GPGPU_DEFAULT_WARPS_PER_CU),
    DEFINE_PROP_UINT32("warp_size", GPGPUState, warp_size,
                       GPGPU_DEFAULT_WARP_SIZE),
    DEFINE_PROP_UINT32("trace-device-id", GPGPUState, trace_device_id, UINT32_MAX),
    DEFINE_PROP_UINT64("vram_size", GPGPUState, vram_size,
                       GPGPU_DEFAULT_VRAM_SIZE),
    DEFINE_PROP_STRING("preload-file", GPGPUState, preload_file),
    DEFINE_PROP_UINT64("preload-offset", GPGPUState, preload_offset, 0),
    DEFINE_PROP_STRING("sincos-file", GPGPUState, sincos_file),
    DEFINE_PROP_UINT64("sincos-offset", GPGPUState, sincos_offset, 0),
    DEFINE_PROP_UINT32("fast_threads", GPGPUState, fast_threads, 8),
    DEFINE_PROP_UINT32("warp_workers", GPGPUState, warp_workers,
                       GPGPU_WARP_WORKERS_DEFAULT),
    DEFINE_PROP_UINT32("resident_warps_per_sm", GPGPUState,
                       resident_warps_per_sm,
                       GPGPU_RESIDENT_WARPS_DEFAULT),
    DEFINE_PROP_UINT32("global_mem_latency_cycles", GPGPUState,
                       global_mem_latency_cycles,
                       GPGPU_GLOBAL_MEM_LATENCY_DEFAULT),
};

static const VMStateDescription vmstate_gpgpu = {
    .name = "gpgpu",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_PCI_DEVICE(parent_obj, GPGPUState),
        VMSTATE_UINT32(global_ctrl, GPGPUState),
        VMSTATE_UINT32(global_status, GPGPUState),
        VMSTATE_UINT32(error_status, GPGPUState),
        VMSTATE_UINT32(irq_enable, GPGPUState),
        VMSTATE_UINT32(irq_status, GPGPUState),
        VMSTATE_END_OF_LIST()
    }
};

static void gpgpu_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *pc = PCI_DEVICE_CLASS(klass);

    pc->realize = gpgpu_realize;
    pc->exit = gpgpu_exit;
    pc->config_write = gpgpu_write_config;
    pc->vendor_id = GPGPU_VENDOR_ID;
    pc->device_id = GPGPU_DEVICE_ID;
    pc->revision = GPGPU_REVISION;
    pc->class_id = GPGPU_CLASS_CODE;

    device_class_set_legacy_reset(dc, gpgpu_reset);
    dc->desc = "Educational GPGPU Device";
    dc->vmsd = &vmstate_gpgpu;
    device_class_set_props(dc, gpgpu_properties);
    set_bit(DEVICE_CATEGORY_MISC, dc->categories);
}

static void gpgpu_instance_init(Object *obj)
{
    GPGPUState *s = GPGPU(obj);

    s->model_clock_hz = GPGPU_MODEL_CLOCK_HZ_DEFAULT;
    object_property_add_uint32_ptr(obj, "model-clock-hz", &s->model_clock_hz,
                                   OBJ_PROP_FLAG_READ);
}

static const TypeInfo gpgpu_type_info = {
    .name          = TYPE_GPGPU,
    .parent        = TYPE_PCI_DEVICE,
    .instance_size = sizeof(GPGPUState),
    .instance_init = gpgpu_instance_init,
    .class_init    = gpgpu_class_init,
    .interfaces    = (InterfaceInfo[]) {
        { INTERFACE_PCIE_DEVICE },
        { }
    },
};

static void gpgpu_register_types(void)
{
    type_register_static(&gpgpu_type_info);
}

type_init(gpgpu_register_types)
