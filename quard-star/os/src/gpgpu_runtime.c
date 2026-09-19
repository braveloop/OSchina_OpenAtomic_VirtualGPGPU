#include <rvos/os.h>
#include <rvos/pci.h>
#include <rvos/mmio.h>
#include <rvos/gpgpu_abi.h>
#include <rvos/gpgpu.h>
#include <rvos/vram.h>
#include <rvos/plic.h>
#include <rvos/spinlock.h>

#define GPU_MAX_WAITERS 8U

typedef struct GpuWaiter {
    TaskControlBlock *task;
    u64 seqno;
    u64 deadline;
} GpuWaiter;

typedef struct GPGPUDevice {
    u64 control_base;
    u64 vram_base;
    u64 doorbell_base;
    u64 vram_size;
    u64 ring_offset;
    u64 next_seqno;
    u64 pending_seqno;
    u64 submitted;
    u64 completed;
    u64 failed;
    u64 abandoned;
    u64 dma_completed;
    u32 ring_tail;
    u32 generation;
    u32 reset_count;
    u32 last_error;
    volatile u64 irq_completed_seqno;
    volatile u64 irq_kernel_events;
    volatile u64 irq_dma_events;
    volatile u64 irq_error_events;
    volatile u32 irq_error_latched;
    u64 wait_calls;
    u64 wait_ticks;
    u64 wait_block_calls;
    u64 wait_idle_calls;
    GpuWaiter waiters[GPU_MAX_WAITERS];
    bool async_ring;
} GPGPUDevice;

static GPGPUDevice device = {
    .ring_offset = VRAM_ALLOC_FAIL,
    .next_seqno = 1,
};

#define control_base   device.control_base
#define vram_base      device.vram_base
#define doorbell_base  device.doorbell_base
#define vram_size      device.vram_size
#define ring_offset    device.ring_offset
#define next_seqno     device.next_seqno
#define pending_seqno  device.pending_seqno
#define ring_tail      device.ring_tail

#define GPU_RING_ENTRIES 64U

static u64 system_vm_root = VRAM_ALLOC_FAIL;
static u32 system_vm_generation = 1;
static u64 system_l2[GPGPU_VM_TABLE_ENTRIES]
    __attribute__((aligned(16)));
static RvosSpinLock vm_mmio_lock = RVOS_SPINLOCK_INITIALIZER;
static RvosSpinLock ring_submit_lock = RVOS_SPINLOCK_INITIALIZER;

int gpu_vm_context_program(u32 context_id, u64 root, u32 generation,
                           bool enable)
{
    reg_t flags;

    if (context_id >= GPGPU_VM_MAX_CONTEXTS || !generation ||
        (root & (GPGPU_VM_TABLE_ALIGN - 1)) || root >= vram_size ||
        sizeof(u64) * GPGPU_VM_TABLE_ENTRIES > vram_size - root) {
        return -1;
    }
    flags = spin_lock_irqsave(&vm_mmio_lock);
    mmio_write32(control_base + GPGPU_REG_VM_CONTEXT_SELECT, context_id);
    mmio_write32(control_base + GPGPU_REG_VM_ROOT_LO, (u32)root);
    mmio_write32(control_base + GPGPU_REG_VM_ROOT_HI, (u32)(root >> 32));
    mmio_write32(control_base + GPGPU_REG_VM_GENERATION, generation);
    mmio_write32(control_base + GPGPU_REG_VM_CONTROL,
                 enable ? GPGPU_VM_CONTROL_ENABLE : 0);
    mmio_write32(control_base + GPGPU_REG_VM_INVALIDATE,
                 GPGPU_VM_INVALIDATE_CONTEXT);
    mmio_mb();
    spin_unlock_irqrestore(&vm_mmio_lock, flags);
    return 0;
}

void gpu_vm_context_invalidate(u32 context_id)
{
    reg_t flags;

    if (context_id >= GPGPU_VM_MAX_CONTEXTS) {
        return;
    }
    flags = spin_lock_irqsave(&vm_mmio_lock);
    mmio_write32(control_base + GPGPU_REG_VM_CONTEXT_SELECT, context_id);
    mmio_write32(control_base + GPGPU_REG_VM_INVALIDATE,
                 GPGPU_VM_INVALIDATE_CONTEXT);
    mmio_mb();
    spin_unlock_irqrestore(&vm_mmio_lock, flags);
}

int gpu_vm_range_invalidate(u32 context_id, u64 va_start, u32 page_count)
{
    reg_t flags;

    if (context_id >= GPGPU_VM_MAX_CONTEXTS || !page_count ||
        va_start >= (1ULL << 32) || (va_start & GPGPU_VM_PAGE_MASK) ||
        (u64)page_count > ((1ULL << 32) - va_start) /
                          GPGPU_VM_PAGE_SIZE) {
        return -1;
    }
    flags = spin_lock_irqsave(&vm_mmio_lock);
    mmio_write32(control_base + GPGPU_REG_VM_CONTEXT_SELECT, context_id);
    mmio_write32(control_base + GPGPU_REG_VM_INVALIDATE_START,
                 (u32)va_start);
    mmio_write32(control_base + GPGPU_REG_VM_INVALIDATE_PAGES, page_count);
    mmio_release();
    mmio_write32(control_base + GPGPU_REG_VM_INVALIDATE,
                 GPGPU_VM_INVALIDATE_RANGE);
    mmio_mb();
    spin_unlock_irqrestore(&vm_mmio_lock, flags);
    return 0;
}

int gpu_vm_system_init(void)
{
    u64 root_entries[GPGPU_VM_TABLE_ENTRIES] = { 0 };
    u64 mapped_pages = vram_size >> GPGPU_VM_PAGE_SHIFT;

    if (!mapped_pages || (vram_size & GPGPU_VM_PAGE_MASK) || mapped_pages >
        (u64)GPGPU_VM_TABLE_ENTRIES * GPGPU_VM_TABLE_ENTRIES) {
        return -1;
    }
    system_vm_root = vram_alloc_ctrl_aligned(
        GPGPU_VM_TABLE_ALIGN, GPGPU_VM_TABLE_ALIGN);
    if (system_vm_root == VRAM_ALLOC_FAIL) {
        return -1;
    }
    for (u32 l1 = 0; l1 < GPGPU_VM_TABLE_ENTRIES && mapped_pages; l1++) {
        u64 l2 = vram_alloc_ctrl_aligned(
            GPGPU_VM_TABLE_ALIGN, GPGPU_VM_TABLE_ALIGN);
        u32 count = mapped_pages > GPGPU_VM_TABLE_ENTRIES
                  ? GPGPU_VM_TABLE_ENTRIES : (u32)mapped_pages;

        if (l2 == VRAM_ALLOC_FAIL) {
            return -1;
        }
        memset(system_l2, 0, sizeof(system_l2));
        for (u32 index = 0; index < count; index++) {
            u64 physical = ((u64)l1 * GPGPU_VM_TABLE_ENTRIES + index)
                         << GPGPU_VM_PAGE_SHIFT;
            system_l2[index] = physical | GPGPU_VM_PTE_VALID |
                GPGPU_VM_PTE_READ | GPGPU_VM_PTE_WRITE |
                GPGPU_VM_PTE_EXEC | GPGPU_VM_PTE_LEAF;
        }
        gpu_upload(l2, system_l2, sizeof(system_l2));
        root_entries[l1] = l2 | GPGPU_VM_PTE_VALID;
        mapped_pages -= count;
    }
    gpu_upload(system_vm_root, root_entries, sizeof(root_entries));
    if (gpu_vm_context_program(0, system_vm_root,
                               system_vm_generation, true) != 0) {
        return -1;
    }
    printk("GPU VM SYSTEM PASS root=%lx contexts=%d page_kib=%d\n",
           system_vm_root, GPGPU_VM_MAX_CONTEXTS,
           GPGPU_VM_PAGE_SIZE / 1024);
    return 0;
}

static u64 read_seqno(u64 low_register)
{
    u32 high_before;
    u32 low;
    u32 high_after;

    do {
        high_before = mmio_read32(control_base + low_register + 4);
        low = mmio_read32(control_base + low_register);
        high_after = mmio_read32(control_base + low_register + 4);
    } while (high_before != high_after);
    return ((u64)high_after << 32) | low;
}

static bool product3_at_most(const u32 value[3], u64 limit)
{
    u64 product = 1;

    if (!value) {
        return false;
    }
    for (int index = 0; index < 3; index++) {
        if (!value[index] || product > limit / value[index]) {
            return false;
        }
        product *= value[index];
    }
    return true;
}

static int gpu_ring_program(void)
{
    if (ring_offset == VRAM_ALLOC_FAIL || !doorbell_base) {
        return -1;
    }
    ring_tail = 0;
    mmio_write32(control_base + GPGPU_REG_RING_BASE_LO, (u32)ring_offset);
    mmio_write32(control_base + GPGPU_REG_RING_BASE_HI,
                 (u32)(ring_offset >> 32));
    mmio_write32(control_base + GPGPU_REG_RING_SIZE, GPU_RING_ENTRIES);
    mmio_write32(control_base + GPGPU_REG_RING_CTRL,
                 GPGPU_RING_ENABLE |
                 (device.async_ring ? GPGPU_RING_ASYNC : 0));
    mmio_mb();
    if (!(mmio_read32(control_base + GPGPU_REG_RING_CTRL) &
          GPGPU_RING_ENABLE)) {
        ring_offset = VRAM_ALLOC_FAIL;
        return -1;
    }
    printk("GPU RING PASS entries=%d offset=%lx generation=%d\n",
           GPU_RING_ENTRIES, ring_offset,
           mmio_read32(control_base + GPGPU_REG_RESET_GENERATION));
    device.generation = mmio_read32(
        control_base + GPGPU_REG_RESET_GENERATION);
    return 0;
}

static int gpu_ring_init(void)
{
    if (ring_offset != VRAM_ALLOC_FAIL) {
        return 0;
    }
    if (!doorbell_base ||
        mmio_read32(control_base + GPGPU_REG_DEV_CAPS) <
            GPGPU_ABI_VERSION) {
        return -1;
    }

    ring_offset = vram_alloc_ctrl(GPU_RING_ENTRIES * GPGPU_CMD_SIZE);
    if (ring_offset == VRAM_ALLOC_FAIL || ring_offset > vram_size ||
        GPU_RING_ENTRIES * GPGPU_CMD_SIZE > vram_size - ring_offset) {
        ring_offset = VRAM_ALLOC_FAIL;
        return -1;
    }
    return gpu_ring_program();
}

static int gpu_engine_recover(void)
{
    u32 old_generation = device.generation;
    u64 accounted = device.completed + device.abandoned;
    u64 outstanding = device.submitted > accounted
                    ? device.submitted - accounted : 0;

    mmio_write32(control_base + GPGPU_REG_GLOBAL_CTRL, GPGPU_CTRL_RESET);
    mmio_mb();
    device.generation = mmio_read32(
        control_base + GPGPU_REG_RESET_GENERATION);
    if (device.generation == old_generation) {
        return -1;
    }

    device.abandoned += outstanding;
    device.reset_count++;
    device.last_error = GPGPU_ERR_ENGINE_HANG;
    device.irq_completed_seqno = 0;
    device.irq_error_latched = 0;
    for (u32 index = 0; index < GPU_MAX_WAITERS; index++) {
        if (device.waiters[index].task) {
            device.waiters[index].task->wait_result = -4;
            task_wake(device.waiters[index].task);
            device.waiters[index].task = NULL;
        }
    }
    pending_seqno = 0;
    mmio_write32(control_base + GPGPU_REG_GLOBAL_CTRL,
                 GPGPU_CTRL_ENABLE);
    mmio_write32(control_base + GPGPU_REG_IRQ_ENABLE,
                 GPGPU_IRQ_KERNEL_DONE | GPGPU_IRQ_DMA_DONE |
                 GPGPU_IRQ_ERROR | GPGPU_IRQ_MANAGED_FAULT);
    mmio_write32(control_base + GPGPU_REG_IRQ_ACK, 0xffffffffu);
    if (gpu_ring_program() != 0) {
        return -1;
    }
    if (system_vm_root != VRAM_ALLOC_FAIL &&
        gpu_vm_context_program(0, system_vm_root,
                               system_vm_generation, true) != 0) {
        return -1;
    }
    gpu_umd_vm_restore();
    printk("GPU RECOVERY PASS generation=%d->%d abandoned=%lx\n",
           old_generation, device.generation, outstanding);
    return 0;
}

int gpu_init(void)
{
    control_base = g_gpu.bar[0].addr;
    vram_base = g_gpu.bar[2].addr;
    doorbell_base = g_gpu.bar[4].addr;
    vram_size = g_gpu.bar[2].size;

    if (mmio_read32(control_base + GPGPU_REG_DEV_ID) !=
        GPGPU_DEV_ID_VALUE) {
        return -1;
    }

    mmio_write32(control_base + GPGPU_REG_PERF_CTRL, GPGPU_PERF_RESET);
    mmio_write32(control_base + GPGPU_REG_GLOBAL_CTRL,
                 GPGPU_CTRL_ENABLE);
    mmio_write32(control_base + GPGPU_REG_IRQ_ENABLE,
                 GPGPU_IRQ_KERNEL_DONE | GPGPU_IRQ_DMA_DONE |
                 GPGPU_IRQ_ERROR | GPGPU_IRQ_MANAGED_FAULT);
    mmio_write32(control_base + GPGPU_REG_IRQ_ACK, 0xffffffffu);
    mmio_mb();
    return 0;
}

int gpu_enable_async_ring(void)
{
    u32 status;
    u32 ctrl;

    if (ring_offset == VRAM_ALLOC_FAIL || !doorbell_base) {
        return -1;
    }
    status = mmio_read32(control_base + GPGPU_REG_GLOBAL_STATUS);
    if (status & GPGPU_STATUS_BUSY) {
        return -2;
    }
    device.async_ring = true;
    mmio_write32(control_base + GPGPU_REG_RING_CTRL,
                 GPGPU_RING_ENABLE | GPGPU_RING_ASYNC);
    mmio_mb();
    ctrl = mmio_read32(control_base + GPGPU_REG_RING_CTRL);
    if ((ctrl & (GPGPU_RING_ENABLE | GPGPU_RING_ASYNC)) !=
        (GPGPU_RING_ENABLE | GPGPU_RING_ASYNC)) {
        device.async_ring = false;
        return -1;
    }
    printk("GPU RING ASYNC PASS head=%d tail=%d\n",
           mmio_read32(control_base + GPGPU_REG_RING_HEAD), ring_tail);
    return 0;
}

void gpu_handle_irq(void)
{
    u32 status = mmio_read32(control_base + GPGPU_REG_IRQ_STATUS);
    int wait_result = 1;

    if (status & GPGPU_IRQ_MANAGED_FAULT) {
        u64 token = read_seqno(GPGPU_REG_MANAGED_FAULT_TOKEN_LO);
        u64 dispatch = read_seqno(GPGPU_REG_MANAGED_FAULT_DISPATCH_LO);
        u32 context = mmio_read32(
            control_base + GPGPU_REG_MANAGED_FAULT_CONTEXT);
        u32 va = mmio_read32(control_base + GPGPU_REG_MANAGED_FAULT_VA);
        u32 access = mmio_read32(
            control_base + GPGPU_REG_MANAGED_FAULT_ACCESS);
        u32 generation = mmio_read32(
            control_base + GPGPU_REG_MANAGED_FAULT_RESET_GENERATION);
        int fault_status = gpu_umd_managed_fault_service(
            context, va, access, generation, dispatch);

        mmio_write32(control_base + GPGPU_REG_MANAGED_ACTION_TOKEN_LO,
                     (u32)token);
        mmio_write32(control_base + GPGPU_REG_MANAGED_ACTION_TOKEN_HI,
                     (u32)(token >> 32));
        mmio_release();
        mmio_write32(control_base + GPGPU_REG_MANAGED_FAULT_ACTION,
                     fault_status == 0
                   ? GPGPU_MANAGED_ACTION_RESUME
                   : GPGPU_MANAGED_ACTION_ABORT);
        status &= ~GPGPU_IRQ_MANAGED_FAULT;
    }

    if (status & GPGPU_IRQ_KERNEL_DONE) {
        u64 completed = read_seqno(GPGPU_REG_COMPLETED_SEQ_LO);
        if (completed > device.irq_completed_seqno) {
            device.irq_completed_seqno = completed;
        }
        device.irq_kernel_events++;
    }
    if (status & GPGPU_IRQ_DMA_DONE) {
        device.irq_dma_events++;
    }
    if (status & GPGPU_IRQ_ERROR) {
        device.last_error = mmio_read32(
            control_base + GPGPU_REG_ERROR_STATUS);
        device.irq_error_latched |= device.last_error;
        device.irq_error_events++;
        wait_result = -2;
    }
    if (status) {
        mmio_acquire();
        mmio_write32(control_base + GPGPU_REG_IRQ_ACK, status);
        mmio_mb();
    }
    for (u32 index = 0; index < GPU_MAX_WAITERS; index++) {
        GpuWaiter *waiter = &device.waiters[index];

        if (waiter->task &&
            (wait_result < 0 ||
             device.irq_completed_seqno >= waiter->seqno)) {
            TaskControlBlock *task = waiter->task;

            waiter->task = NULL;
            task->wait_result = wait_result < 0 ? wait_result : 0;
            task_wake(task);
        }
    }
}

void gpu_handle_timer_tick(void)
{
    u64 now = r_mtime();

    for (u32 index = 0; index < GPU_MAX_WAITERS; index++) {
        GpuWaiter *waiter = &device.waiters[index];

        if (waiter->task && now >= waiter->deadline) {
            TaskControlBlock *task = waiter->task;

            waiter->task = NULL;
            task->wait_result = -3;
            task_wake(task);
        }
    }
    gpu_umd_progress();
}

static void check_window(u64 offset, size_t size)
{
    if ((offset & 3) || offset + size < offset ||
        offset + size > GPU_CONTROL_WINDOW_SIZE) {
        panic("GPU control-window range invalid");
    }
}

void gpu_upload(u64 offset, const void *source, size_t size)
{
    const u8 *bytes = source;
    size_t index = 0;

    check_window(offset, size);
    for (; index + 4 <= size; index += 4) {
        u32 value = (u32)bytes[index]
                  | (u32)bytes[index + 1] << 8
                  | (u32)bytes[index + 2] << 16
                  | (u32)bytes[index + 3] << 24;
        mmio_write32(vram_base + offset + index, value);
    }
    if (index < size) {
        u32 value = mmio_read32(vram_base + offset + index);
        for (size_t tail = 0; index + tail < size; tail++) {
            value &= ~(0xffu << (tail * 8));
            value |= (u32)bytes[index + tail] << (tail * 8);
        }
        mmio_write32(vram_base + offset + index, value);
    }
    mmio_mb();
}

void gpu_write_pte(u64 offset, u64 entry)
{
    check_window(offset, sizeof(entry));
    if (offset & (sizeof(entry) - 1)) {
        panic("GPU PTE is not naturally aligned");
    }
    mmio_write64(vram_base + offset, entry);
    mmio_mb();
}

void gpu_download(void *destination, u64 offset, size_t size)
{
    u8 *bytes = destination;
    size_t index = 0;

    check_window(offset, size);
    mmio_mb();
    for (; index + 4 <= size; index += 4) {
        u32 value = mmio_read32(vram_base + offset + index);
        bytes[index] = value;
        bytes[index + 1] = value >> 8;
        bytes[index + 2] = value >> 16;
        bytes[index + 3] = value >> 24;
    }
    if (index < size) {
        u32 value = mmio_read32(vram_base + offset + index);
        for (size_t tail = 0; index + tail < size; tail++) {
            bytes[index + tail] = value >> (tail * 8);
        }
    }
}

static int validate_command(const GPGPUCommand *command)
{
    bool is_dma;
    bool is_event;

    if (!command) {
        return -1;
    }
    if (command->opcode == GPGPU_CMD_INDIRECT) {
        return command->version != GPGPU_CMD_VERSION ||
               !command->kernel_addr ||
               (command->kernel_addr & (GPGPU_CMD_SIZE - 1)) ||
               !command->grid_dim[0] ||
               command->grid_dim[0] > GPGPU_IB_MAX_COMMANDS ||
               command->kernel_args || command->grid_dim[1] ||
               command->grid_dim[2] || command->block_dim[0] ||
               command->block_dim[1] || command->block_dim[2] ||
               command->shared_mem_size ||
               (command->flags & ~GPGPU_CMD_FLAG_VALID_MASK) ||
               (command->flags & GPGPU_CMD_FLAG_DMA_FROM_VRAM) ||
               ((command->flags & GPGPU_CMD_CONTEXT_MASK) >=
                GPGPU_VM_MAX_CONTEXTS) ? -1 : 0;
    }
    is_dma = command->opcode == GPGPU_CMD_DMA ||
             command->opcode == GPGPU_CMD_DMA_2D;
    is_event = command->opcode == GPGPU_CMD_EVENT_RECORD;
    if (command->version != GPGPU_CMD_VERSION ||
        (command->opcode != GPGPU_CMD_DISPATCH && !is_dma && !is_event) ||
        (command->flags & ~GPGPU_CMD_FLAG_VALID_MASK) ||
        ((command->flags & GPGPU_CMD_CONTEXT_MASK) >=
         GPGPU_VM_MAX_CONTEXTS)) {
        return -1;
    }
    if (is_event) {
        return !command->kernel_addr || (command->kernel_addr & 7) ||
               command->kernel_args || command->grid_dim[0] ||
               command->grid_dim[1] || command->grid_dim[2] ||
               command->block_dim[0] || command->block_dim[1] ||
               command->block_dim[2] || command->shared_mem_size ||
               (command->flags & GPGPU_CMD_FLAG_DMA_FROM_VRAM) ? -1 : 0;
    }
    if (is_dma) {
        if (command->opcode == GPGPU_CMD_DMA) {
            return !command->grid_dim[0] ||
                   command->grid_dim[0] > GPGPU_DMA_MAX_BYTES ? -1 : 0;
        }
        return !command->grid_dim[0] || !command->grid_dim[1] ||
               command->grid_dim[0] > command->grid_dim[2] ||
               command->grid_dim[0] > command->block_dim[0] ||
               (u64)command->grid_dim[0] * command->grid_dim[1] >
                   GPGPU_DMA_MAX_BYTES ? -1 : 0;
    }
    if ((command->flags & GPGPU_CMD_FLAG_DMA_FROM_VRAM) ||
        command->kernel_addr > 0xffffffffULL ||
        command->kernel_args > 0xffffffffULL ||
        !product3_at_most(command->grid_dim, GPGPU_MAX_GRID_BLOCKS) ||
        !product3_at_most(command->block_dim,
                         GPGPU_MAX_THREADS_PER_BLOCK) ||
        (((command->shared_mem_size & GPGPU_FAST_KERNEL_MASK) !=
          GPGPU_FAST_KERNEL_MAGIC) &&
         command->shared_mem_size > GPGPU_MAX_SHARED_MEM)) {
        return -1;
    }
    return 0;
}

static int gpu_submit_batch_locked(const GPGPUCommand *commands, u32 count,
                                   GpuFence *fence)
{
    u32 head;
    u32 status;
    u64 last_seqno = 0;

    if (!commands || !count || count > GPU_RING_ENTRIES || !fence ||
        gpu_ring_init() != 0) {
        return -1;
    }
    status = mmio_read32(control_base + GPGPU_REG_GLOBAL_STATUS);
    if (!(mmio_read32(control_base + GPGPU_REG_GLOBAL_CTRL) &
          GPGPU_CTRL_ENABLE) ||
        (!device.async_ring && (status & GPGPU_STATUS_BUSY))) {
        return -2;
    }
    for (u32 index = 0; index < count; index++) {
        if (validate_command(&commands[index]) != 0) {
            return -1;
        }
    }

    head = mmio_read32(control_base + GPGPU_REG_RING_HEAD);
    if ((u32)(ring_tail - head) > GPU_RING_ENTRIES - count) {
        return -3;
    }
    for (u32 index = 0; index < count; index++) {
        GPGPUCommand command = commands[index];

        command.flags |= GPGPU_CMD_FLAG_VM;
        command.seqno = next_seqno++;
        gpu_upload(ring_offset +
                   (ring_tail & (GPU_RING_ENTRIES - 1)) * GPGPU_CMD_SIZE,
                   &command, sizeof(command));
        ring_tail++;
        last_seqno = command.seqno;
    }

    pending_seqno = last_seqno;
    device.submitted += count;
    fence->seqno = last_seqno;
    fence->generation = device.generation;
    fence->status = 0;
    mmio_write32(control_base + GPGPU_REG_RING_TAIL, ring_tail);
    mmio_release();
    mmio_write32(doorbell_base + GPGPU_DOORBELL_SUBMIT, ring_tail);
    return 0;
}

int gpu_submit_batch(const GPGPUCommand *commands, u32 count,
                     GpuFence *fence)
{
    reg_t flags = spin_lock_irqsave(&ring_submit_lock);
    int status = gpu_submit_batch_locked(commands, count, fence);

    spin_unlock_irqrestore(&ring_submit_lock, flags);
    return status;
}

int gpu_submit_indirect(u64 ib_guest_pa, u32 command_count,
                        u32 context_id, GpuFence *fence)
{
    GPGPUCommand command;

    if (!ib_guest_pa || (ib_guest_pa & (GPGPU_CMD_SIZE - 1)) ||
        !command_count || command_count > GPGPU_IB_MAX_COMMANDS ||
        context_id >= GPGPU_VM_MAX_CONTEXTS || !fence) {
        return -1;
    }
    memset(&command, 0, sizeof(command));
    command.version = GPGPU_CMD_VERSION;
    command.opcode = GPGPU_CMD_INDIRECT;
    command.kernel_addr = ib_guest_pa;
    command.grid_dim[0] = command_count;
    command.flags = GPGPU_CMD_FLAG_VM | context_id;
    return gpu_submit_batch(&command, 1, fence);
}

int gpu_submit_dma(u64 guest_pa, u64 vram_offset, u32 length,
                   bool from_vram, u32 context_id, GpuFence *fence)
{
    GPGPUCommand command;

    if (context_id >= GPGPU_VM_MAX_CONTEXTS || !fence) {
        return -1;
    }
    memset(&command, 0, sizeof(command));
    command.version = GPGPU_CMD_VERSION;
    command.opcode = GPGPU_CMD_DMA;
    command.kernel_addr = guest_pa;
    command.kernel_args = vram_offset;
    command.grid_dim[0] = length;
    command.flags = GPGPU_CMD_FLAG_VM | context_id;
    if (from_vram) {
        command.flags |= GPGPU_CMD_FLAG_DMA_FROM_VRAM;
    }
    return gpu_submit_batch(&command, 1, fence);
}

int gpu_launch(u64 kernel_offset, u64 args_offset,
               const u32 grid[3], const u32 block[3], u32 shared_memory)
{
    GPGPUCommand command;
    u32 status;

    if (!grid || !block || kernel_offset > vram_size ||
        sizeof(u32) > vram_size - kernel_offset ||
        args_offset >= vram_size ||
        !product3_at_most(grid, GPGPU_MAX_GRID_BLOCKS) ||
        !product3_at_most(block, GPGPU_MAX_THREADS_PER_BLOCK) ||
        (((shared_memory & GPGPU_FAST_KERNEL_MASK) !=
          GPGPU_FAST_KERNEL_MAGIC) &&
         shared_memory > GPGPU_MAX_SHARED_MEM)) {
        return -1;
    }

    status = mmio_read32(control_base + GPGPU_REG_GLOBAL_STATUS);
    if (!(mmio_read32(control_base + GPGPU_REG_GLOBAL_CTRL) &
          GPGPU_CTRL_ENABLE) ||
        (!device.async_ring && (status & GPGPU_STATUS_BUSY))) {
        return -2;
    }

    if (gpu_ring_init() == 0) {
        command.version = GPGPU_CMD_VERSION;
        command.opcode = GPGPU_CMD_DISPATCH;
        command.seqno = 0;
        command.kernel_addr = kernel_offset;
        command.kernel_args = args_offset;
        for (int index = 0; index < 3; index++) {
            command.grid_dim[index] = grid[index];
            command.block_dim[index] = block[index];
        }
        command.shared_mem_size = shared_memory;
        command.flags = GPGPU_CMD_FLAG_VM;
        GpuFence fence;
        return gpu_submit_batch(&command, 1, &fence);
    }

    /* ABI v1 compatibility path for older device models. */
    mmio_write32(control_base + GPGPU_REG_KERNEL_ADDR_LO,
                 (u32)kernel_offset);
    mmio_write32(control_base + GPGPU_REG_KERNEL_ADDR_HI,
                 (u32)(kernel_offset >> 32));
    mmio_write32(control_base + GPGPU_REG_KERNEL_ARGS_LO,
                 (u32)args_offset);
    mmio_write32(control_base + GPGPU_REG_KERNEL_ARGS_HI,
                 (u32)(args_offset >> 32));
    mmio_write32(control_base + GPGPU_REG_GRID_DIM_X, grid[0]);
    mmio_write32(control_base + GPGPU_REG_GRID_DIM_Y, grid[1]);
    mmio_write32(control_base + GPGPU_REG_GRID_DIM_Z, grid[2]);
    mmio_write32(control_base + GPGPU_REG_BLOCK_DIM_X, block[0]);
    mmio_write32(control_base + GPGPU_REG_BLOCK_DIM_Y, block[1]);
    mmio_write32(control_base + GPGPU_REG_BLOCK_DIM_Z, block[2]);
    mmio_write32(control_base + GPGPU_REG_SHARED_MEM_SIZE, shared_memory);
    mmio_mb();
    mmio_write32(control_base + GPGPU_REG_DISPATCH, 1);
    pending_seqno = 0;
    return 0;
}

static int gpu_check_seqno(u64 seqno)
{
    u32 status = mmio_read32(control_base + GPGPU_REG_IRQ_STATUS);

    if (device.irq_error_latched || (status & GPGPU_IRQ_ERROR)) {
        u32 error = device.irq_error_latched;
        if (!error) {
            error = mmio_read32(control_base + GPGPU_REG_ERROR_STATUS);
        }
        u64 fault_seq = read_seqno(GPGPU_REG_FAULT_SEQ_LO);
        printk("GPU ERROR irq=%x error=%x seq=%lx vm_ctx=%d "
               "vm_addr=%x access=%x\n",
               status, error, fault_seq,
               mmio_read32(control_base + GPGPU_REG_VM_FAULT_CONTEXT),
               mmio_read32(control_base + GPGPU_REG_VM_FAULT_ADDR_LO),
               mmio_read32(control_base + GPGPU_REG_VM_FAULT_ACCESS));
        device.last_error = error;
        device.irq_error_latched = 0;
        device.failed++;
        mmio_write32(control_base + GPGPU_REG_IRQ_ACK, status);
        mmio_write32(control_base + GPGPU_REG_ERROR_STATUS, error);
        return -2;
    }
    if ((seqno && (device.irq_completed_seqno >= seqno ||
         read_seqno(GPGPU_REG_COMPLETED_SEQ_LO) >= seqno)) ||
        (!seqno && (status & GPGPU_IRQ_KERNEL_DONE))) {
        mmio_acquire();
        device.completed = device.submitted - device.abandoned;
        mmio_write32(control_base + GPGPU_REG_IRQ_ACK,
                     GPGPU_IRQ_KERNEL_DONE);
        mmio_mb();
        return 1;
    }
    return 0;
}

int gpu_query_fence(GpuFence *fence)
{
    int result;

    if (!fence || !fence->seqno ||
        fence->generation != mmio_read32(
            control_base + GPGPU_REG_RESET_GENERATION)) {
        return -4;
    }
    result = gpu_check_seqno(fence->seqno);
    if (result > 0) {
        fence->status = 0;
        return 0;
    }
    if (result < 0) {
        fence->status = result;
        return result;
    }
    return 1;
}

u32 gpu_reset_generation(void)
{
    return mmio_read32(control_base + GPGPU_REG_RESET_GENERATION);
}

void gpu_delay_next_async_batch(u32 nanoseconds)
{
    mmio_write32(control_base + GPGPU_REG_ASYNC_DELAY_ONCE,
                 nanoseconds);
}

static int gpu_timeout_recover(u64 seqno)
{
    int result = gpu_check_seqno(seqno);

    /*
     * The completion IRQ may land after the wait loop's deadline check but
     * before recovery starts.  Re-read the monotonic completion timeline at
     * the recovery boundary; otherwise an already completed fence can be
     * turned into TGPU_ERROR_STALE by an unnecessary engine reset.
     */
    if (result) {
        return result > 0 ? 0 : result;
    }
    printk("GPU wait timeout seq=%lx completed=%lx head=%d tail=%d "
           "status=%x error=%x\n",
           seqno,
           read_seqno(GPGPU_REG_COMPLETED_SEQ_LO),
           mmio_read32(control_base + GPGPU_REG_RING_HEAD), ring_tail,
           mmio_read32(control_base + GPGPU_REG_GLOBAL_STATUS),
           mmio_read32(control_base + GPGPU_REG_ERROR_STATUS));
    device.failed++;
    if (ring_offset != VRAM_ALLOC_FAIL && gpu_engine_recover() == 0) {
        return -3;
    }
    return -1;
}

static int gpu_wait_idle(u64 seqno, u64 timeout_ticks)
{
    u64 deadline = r_mtime() + timeout_ticks;
    reg_t old_sie = r_sie();
    reg_t old_sstatus = r_sstatus();
    int result;

    /* An ecall clears live SIE while saving the user interrupt state in
     * SPIE.  Waiting from syscall context must therefore open a deliberate
     * kernel interrupt window; testing old SIE and falling back to polling
     * keeps the TCG vCPU runnable and can starve QEMU's ring BH. */
    sbi_set_timer(deadline);
    w_sie(old_sie | SIE_STIE);
    w_sstatus(old_sstatus | SSTATUS_SIE);
    for (;;) {
        result = gpu_check_seqno(seqno);
        if (result) {
            w_sstatus(old_sstatus);
            w_sie(old_sie);
            if (old_sie & SIE_STIE) {
                set_next_trigger();
            } else {
                sbi_set_timer(~0ULL);
            }
            return result > 0 ? 0 : result;
        }
        if (r_mtime() >= deadline) {
            break;
        }
        asm volatile("wfi" ::: "memory");
    }
    w_sstatus(old_sstatus);
    w_sie(old_sie);
    if (old_sie & SIE_STIE) {
        set_next_trigger();
    } else {
        sbi_set_timer(~0ULL);
    }
    return gpu_timeout_recover(seqno);
}

static int gpu_wait_seqno_impl(u64 seqno, u64 timeout_ticks)
{
    int result = gpu_check_seqno(seqno);
    TaskControlBlock *current;
    GpuWaiter *slot = NULL;

    if (result) {
        return result > 0 ? 0 : result;
    }
    current = task_current();
    if (task_scheduler_started() && current) {
        for (u32 index = 0; index < GPU_MAX_WAITERS; index++) {
            if (!device.waiters[index].task) {
                slot = &device.waiters[index];
                break;
            }
        }
    }
    if (slot) {
        current->wait_result = 1;
        slot->task = current;
        slot->seqno = seqno;
        slot->deadline = r_mtime() + timeout_ticks;
        if (task_block_current()) {
            device.wait_block_calls++;
            result = current->wait_result;
            if (result == -3) {
                return gpu_timeout_recover(seqno);
            }
            if (result < 0) {
                /* Consume and report the latched error in process context. */
                result = gpu_check_seqno(seqno);
                return result < 0 ? result : current->wait_result;
            }
            result = gpu_check_seqno(seqno);
            return result > 0 ? 0 : result;
        }
        if (slot->task == current) {
            slot->task = NULL;
        }
    }

    device.wait_idle_calls++;
    return gpu_wait_idle(seqno, timeout_ticks);
}

static int gpu_wait_seqno(u64 seqno, u64 timeout_ticks)
{
    u64 started = r_mtime();
    int result = gpu_wait_seqno_impl(seqno, timeout_ticks);

    device.wait_calls++;
    device.wait_ticks += r_mtime() - started;
    return result;
}

int gpu_wait_fence(GpuFence *fence, u64 timeout_spins)
{
    if (!fence || !fence->seqno ||
        fence->generation != mmio_read32(
            control_base + GPGPU_REG_RESET_GENERATION)) {
        return -4;
    }
    fence->status = gpu_wait_seqno(fence->seqno, timeout_spins);
    return fence->status;
}

int gpu_wait_done(u64 timeout_spins)
{
    return gpu_wait_seqno(pending_seqno, timeout_spins);
}

int gpu_dma_copy(u64 guest_pa, u64 vram_offset, u32 length,
                 bool to_vram, u64 timeout_spins)
{
    if (!length || length > GPGPU_DMA_MAX_BYTES ||
        (guest_pa & 3) || (vram_offset & 3) || (length & 3) ||
        guest_pa < KERNBASE || guest_pa + length < guest_pa ||
        guest_pa + length > PHYSTOP || vram_offset > vram_size ||
        length > vram_size - vram_offset) {
        return -1;
    }

    mmio_write32(control_base + GPGPU_REG_IRQ_ACK, GPGPU_IRQ_DMA_DONE);
    if (to_vram) {
        mmio_write32(control_base + GPGPU_REG_DMA_SRC_LO, (u32)guest_pa);
        mmio_write32(control_base + GPGPU_REG_DMA_SRC_HI,
                     (u32)(guest_pa >> 32));
        mmio_write32(control_base + GPGPU_REG_DMA_DST_LO,
                     (u32)vram_offset);
        mmio_write32(control_base + GPGPU_REG_DMA_DST_HI,
                     (u32)(vram_offset >> 32));
    } else {
        mmio_write32(control_base + GPGPU_REG_DMA_SRC_LO,
                     (u32)vram_offset);
        mmio_write32(control_base + GPGPU_REG_DMA_SRC_HI,
                     (u32)(vram_offset >> 32));
        mmio_write32(control_base + GPGPU_REG_DMA_DST_LO, (u32)guest_pa);
        mmio_write32(control_base + GPGPU_REG_DMA_DST_HI,
                     (u32)(guest_pa >> 32));
    }
    mmio_write32(control_base + GPGPU_REG_DMA_SIZE, length);
    mmio_release();
    mmio_write32(control_base + GPGPU_REG_DMA_CTRL,
                 GPGPU_DMA_START | GPGPU_DMA_IRQ_ENABLE |
                 (to_vram ? GPGPU_DMA_DIR_TO_VRAM :
                            GPGPU_DMA_DIR_FROM_VRAM));

    for (u64 spin = 0; spin < timeout_spins; spin++) {
        u32 status = mmio_read32(control_base + GPGPU_REG_DMA_STATUS);

        if (status & GPGPU_DMA_ERROR) {
            device.last_error = mmio_read32(
                control_base + GPGPU_REG_ERROR_STATUS);
            device.failed++;
            return -2;
        }
        if (status & GPGPU_DMA_COMPLETE) {
            mmio_acquire();
            mmio_write32(control_base + GPGPU_REG_IRQ_ACK,
                         GPGPU_IRQ_DMA_DONE);
            device.dma_completed++;
            return 0;
        }
    }
    device.failed++;
    return -3;
}

void gpu_dump_stats(void)
{
    static const char *const fast_op_names[GPGPU_FAST_OP_COUNT] = {
        [GPGPU_FAST_OP_RMSNORM] = "rmsnorm",
        [GPGPU_FAST_OP_QKV] = "qkv",
        [GPGPU_FAST_OP_ROPE] = "rope",
        [GPGPU_FAST_OP_ATTENTION] = "attention",
        [GPGPU_FAST_OP_O_PROJ] = "o_proj",
        [GPGPU_FAST_OP_GATED_MLP] = "gated_mlp",
        [GPGPU_FAST_OP_DOWN_PROJ] = "down_proj",
        [GPGPU_FAST_OP_LM_HEAD] = "lm_head",
        [GPGPU_FAST_OP_ARGMAX] = "argmax",
    };

    printk("GPU STATS head=%d tail=%d submitted=%lx completed=%lx "
           "failed=%lx abandoned=%lx dma=%lx generation=%d resets=%d last_error=%x "
           "seq=%lx irq_kernel=%lx irq_dma=%lx irq_error=%lx "
           "plic=%lx spurious=%lx\n",
           mmio_read32(control_base + GPGPU_REG_RING_HEAD), ring_tail,
           device.submitted, device.completed, device.failed,
           device.abandoned, device.dma_completed,
           device.generation, device.reset_count, device.last_error,
           read_seqno(GPGPU_REG_COMPLETED_SEQ_LO),
           device.irq_kernel_events, device.irq_dma_events,
           device.irq_error_events, plic_external_count(),
           plic_spurious_count());
    printk("GPU PERF commands=%lx fast=%lx rv32=%lx doorbells=%lx "
           "dma_h2d=%lx dma_d2h=%lx errors=%lx exec_ns=%lx "
           "mlp_fused=%lx vram_saved=%lx tlb_hit=%lx tlb_miss=%lx "
           "walk=%lx vm_fault=%lx\n",
           read_seqno(GPGPU_REG_PERF_COMMANDS_LO),
           read_seqno(GPGPU_REG_PERF_FAST_LO),
           read_seqno(GPGPU_REG_PERF_RV32_LO),
           read_seqno(GPGPU_REG_PERF_DOORBELLS_LO),
           read_seqno(GPGPU_REG_PERF_DMA_TO_VRAM_LO),
           read_seqno(GPGPU_REG_PERF_DMA_FROM_VRAM_LO),
           read_seqno(GPGPU_REG_PERF_ERRORS_LO),
           read_seqno(GPGPU_REG_PERF_EXEC_NS_LO),
           read_seqno(GPGPU_REG_PERF_MLP_FUSED_LO),
           read_seqno(GPGPU_REG_PERF_VRAM_SAVED_LO),
           read_seqno(GPGPU_REG_PERF_TLB_HIT_LO),
           read_seqno(GPGPU_REG_PERF_TLB_MISS_LO),
           read_seqno(GPGPU_REG_PERF_PAGE_WALK_LO),
           read_seqno(GPGPU_REG_PERF_VM_FAULT_LO));
    printk("GPU VM PERF ctx_inv=%lx range_inv=%lx\n",
           read_seqno(GPGPU_REG_PERF_TLB_CTX_INV_LO),
           read_seqno(GPGPU_REG_PERF_TLB_RANGE_INV_LO));
    printk("GPU WAIT PERF calls=%lx ticks=%lx blocked=%lx idle=%lx\n",
           device.wait_calls, device.wait_ticks,
           device.wait_block_calls, device.wait_idle_calls);
    printk("GPU WARP PERF workers=%d batches=%lx jobs=%lx simt_insn=%lx "
           "lane_insn=%lx worker_busy_ns=%lx max_parallel=%d\n",
           mmio_read32(control_base + GPGPU_REG_WARP_WORKERS),
           read_seqno(GPGPU_REG_PERF_WARP_BATCHES_LO),
           read_seqno(GPGPU_REG_PERF_WARP_JOBS_LO),
           read_seqno(GPGPU_REG_PERF_SIMT_INSNS_LO),
           read_seqno(GPGPU_REG_PERF_LANE_INSNS_LO),
           read_seqno(GPGPU_REG_PERF_WORKER_BUSY_NS_LO),
           mmio_read32(control_base + GPGPU_REG_PERF_MAX_PARALLEL));
    printk("GPU SIMT MODEL version=%d resident_warps_per_sm=%d "
           "global_mem_latency_cycles=%d dispatch_sim_cycles=%lx "
           "sm_cycles_sum=%lx idle_cycles_sum=%lx "
           "scoreboard_stall_warp_cycles=%lx load_issues=%lx "
           "load_completions=%lx warp_switches=%lx resident_peak=%lx "
           "pending_peak=%lx\n",
           mmio_read32(control_base + GPGPU_REG_SIMT_MODEL_VERSION),
           mmio_read32(control_base + GPGPU_REG_RESIDENT_WARPS_PER_SM),
           mmio_read32(control_base + GPGPU_REG_GLOBAL_MEM_LATENCY_CYCLES),
           read_seqno(GPGPU_REG_DISPATCH_SIM_CYCLES_LO),
           read_seqno(GPGPU_REG_SM_CYCLES_SUM_LO),
           read_seqno(GPGPU_REG_IDLE_CYCLES_SUM_LO),
           read_seqno(GPGPU_REG_SCOREBOARD_STALL_WARP_CYCLES_LO),
           read_seqno(GPGPU_REG_LOAD_ISSUES_LO),
           read_seqno(GPGPU_REG_LOAD_COMPLETIONS_LO),
           read_seqno(GPGPU_REG_WARP_SWITCHES_LO),
           read_seqno(GPGPU_REG_RESIDENT_WARPS_PEAK_LO),
           read_seqno(GPGPU_REG_PENDING_LOADS_PEAK_LO));
    printk("GPU FAST MAP hit=%lx miss=%lx invalidated=%lx entries=%d\n",
           read_seqno(GPGPU_REG_FAST_MAP_HIT_LO),
           read_seqno(GPGPU_REG_FAST_MAP_MISS_LO),
           read_seqno(GPGPU_REG_FAST_MAP_INVALIDATE_LO),
           mmio_read32(control_base + GPGPU_REG_FAST_MAP_ENTRIES));
    for (u32 op = 0; op < GPGPU_FAST_OP_COUNT; op++) {
        mmio_write32(control_base + GPGPU_REG_FAST_PERF_SELECT, op);
        mmio_acquire();
        printk("GPU FAST OP name=%s calls=%lx exec_ns=%lx vm_check_ns=%lx "
               "pool_wait_ns=%lx weight_bytes=%lx write_bytes=%lx\n",
               fast_op_names[op],
               read_seqno(GPGPU_REG_FAST_PERF_CALLS_LO),
               read_seqno(GPGPU_REG_FAST_PERF_EXEC_NS_LO),
               read_seqno(GPGPU_REG_FAST_PERF_VM_CHECK_NS_LO),
               read_seqno(GPGPU_REG_FAST_PERF_POOL_WAIT_NS_LO),
               read_seqno(GPGPU_REG_FAST_PERF_WEIGHT_BYTES_LO),
               read_seqno(GPGPU_REG_FAST_PERF_WRITE_BYTES_LO));
    }
}

void gpu_inject_hang_next(void)
{
    mmio_write32(control_base + GPGPU_REG_FAULT_INJECT,
                 GPGPU_FAULT_HANG_NEXT);
    mmio_mb();
}

void gpu_irq_selftest(void)
{
    if (!device.irq_kernel_events || !device.irq_dma_events ||
        device.irq_error_events || !plic_external_count() ||
        plic_spurious_count()) {
        panic("GPU PLIC IRQ selftest failed");
    }
    printk("GPU PLIC IRQ PASS kernel=%lx dma=%lx error=%lx plic=%lx "
           "spurious=%lx\n",
           device.irq_kernel_events, device.irq_dma_events,
           device.irq_error_events, plic_external_count(),
           plic_spurious_count());
}
