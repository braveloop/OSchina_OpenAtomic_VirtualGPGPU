#include <rvos/os.h>
#include <rvos/pci.h>
#include <rvos/mmio.h>
#include <rvos/gpgpu_abi.h>
#include <rvos/gpgpu.h>
#include <rvos/vram.h>
#include <rvos/plic.h>
#include <rvos/spinlock.h>
#include <rvos/iommu.h>

#define GPU_MAX_WAITERS 8U
#define GPU_RING_ENTRIES 64U

typedef struct GpuDmaBatch {
    RvosIommuMapping *maps[GPGPU_IB_MAX_COMMANDS + 1U];
    DmaBuffer shadow;
    u64 seqno;
    u32 generation;
    u32 count;
    bool active;
} GpuDmaBatch;

typedef struct GpuWaiter {
    TaskControlBlock *task;
    u64 seqno;
    u32 engine;
    u64 deadline;
    GpuTraceIdentity identity;
} GpuWaiter;

typedef struct GpuTraceBinding {
    u64 seqno;
    u32 generation;
    u32 engine;
    GpuTraceIdentity identity;
} GpuTraceBinding;

struct GpuDevice {
    u32 ordinal;
    u64 control_base;
    u64 vram_base;
    u64 doorbell_base;
    u64 vram_size;
    u64 ring_offset;
    u64 copy_ring_offset;
    u64 next_seqno;
    u64 copy_next_seqno;
    u64 pending_seqno;
    u64 submitted;
    u64 completed;
    u64 failed;
    u64 abandoned;
    u64 dma_completed;
    u32 ring_tail;
    u32 copy_ring_tail;
    u32 generation;
    u32 reset_count;
    u32 last_error;
    volatile u64 irq_completed_seqno;
    volatile u64 irq_copy_completed_seqno;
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
    u64 system_vm_root;
    u32 system_vm_generation;
    u64 system_l2[GPGPU_VM_TABLE_ENTRIES] __attribute__((aligned(16)));
    RvosSpinLock vm_mmio_lock;
    RvosSpinLock ring_submit_lock;
    RvosSpinLock trace_lock;
    bool trace_enabled;
    bool umd_restore_pending;
    u64 next_dispatch_id;
    GpuTraceBinding trace_bindings[128];
    GPGPUTraceRecord trace_record __attribute__((aligned(64)));
    RvosIommuMapping *trace_mapping;
    u64 trace_iova;
    GpuDmaBatch dma_slots[GPGPU_ENGINE_COUNT][GPU_RING_ENTRIES];
    GpuDmaBatch dma_staging[GPU_RING_ENTRIES];
    GPGPUCommand dma_wire[GPU_RING_ENTRIES];
};

static GpuDevice devices[GPU_MAX_DEVICES];
__attribute__((noreturn)) static void gpu_dma_failstop(const char *reason);

GpuDevice *gpu_device_get(u32 ordinal)
{
    return ordinal < gpu_pci_device_count ? &devices[ordinal] : NULL;
}

GpuDevice *gpu_device_probe_slot(u32 ordinal)
{
    return ordinal < GPU_MAX_DEVICES ? &devices[ordinal] : NULL;
}

u32 gpu_device_count(void)
{
    return gpu_pci_device_count;
}

u32 gpu_device_ordinal(const GpuDevice *gpu)
{
    return gpu ? gpu->ordinal : GPU_MAX_DEVICES;
}

#define gpu_state (*gpu)

#define control_base   gpu_state.control_base
#define vram_base      gpu_state.vram_base
#define doorbell_base  gpu_state.doorbell_base
#define vram_size      gpu_state.vram_size
#define ring_offset    gpu_state.ring_offset
#define copy_ring_offset gpu_state.copy_ring_offset
#define next_seqno     gpu_state.next_seqno
#define copy_next_seqno gpu_state.copy_next_seqno
#define pending_seqno  gpu_state.pending_seqno
#define ring_tail      gpu_state.ring_tail
#define copy_ring_tail gpu_state.copy_ring_tail
#define system_vm_root gpu_state.system_vm_root
#define system_vm_generation gpu_state.system_vm_generation
#define system_l2 gpu_state.system_l2
#define vm_mmio_lock gpu_state.vm_mmio_lock
#define ring_submit_lock gpu_state.ring_submit_lock

static void mmio_write_pair(GpuDevice *gpu, u64 low_register, u64 value)
{
    mmio_write32(control_base + low_register, (u32)value);
    mmio_write32(control_base + low_register + 4, (u32)(value >> 32));
}

static u16 gpu_trace_work_kind(const GPGPUCommand *command)
{
    if (command->opcode == GPGPU_CMD_DMA ||
        command->opcode == GPGPU_CMD_DMA_2D ||
        command->opcode == GPGPU_CMD_D2D) {
        return GPGPU_TRACE_WORK_COPY;
    }
    if (command->opcode == GPGPU_CMD_EVENT_RECORD) {
        return GPGPU_TRACE_WORK_EVENT;
    }
    return (command->shared_mem_size & GPGPU_FAST_KERNEL_MASK) ==
           GPGPU_FAST_KERNEL_MAGIC
         ? GPGPU_TRACE_WORK_COMPUTE_HOST_FAST
         : GPGPU_TRACE_WORK_COMPUTE_RV32;
}

static u64 gpu_trace_alloc_dispatch(GpuDevice *gpu)
{
    reg_t flags;
    u64 dispatch_id;

    if (!gpu_state.trace_enabled) {
        return 0;
    }
    flags = spin_lock_irqsave(&gpu_state.trace_lock);
    dispatch_id = gpu_state.next_dispatch_id++;
    spin_unlock_irqrestore(&gpu_state.trace_lock, flags);
    return dispatch_id;
}

static void gpu_trace_emit(GpuDevice *gpu, u16 stage, u16 work_kind,
                           const GpuTraceIdentity *identity, u64 seqno,
                           u32 opcode, u32 migration,
                           u64 payload, int status, u64 guest_tick)
{
    GPGPUTraceRecord *record;
    reg_t flags;

    if (!gpu_state.trace_enabled) {
        return;
    }
    flags = spin_lock_irqsave(&gpu_state.trace_lock);
    record = &gpu_state.trace_record;
    memset(record, 0, sizeof(*record));
    record->magic = GPGPU_TRACE_MAGIC;
    record->version = GPGPU_TRACE_VERSION;
    record->size = sizeof(*record);
    record->stage = stage;
    record->work_kind = work_kind;
    record->status = status;
    record->device_id = gpu_state.ordinal;
    record->context_id = identity ? identity->context_id : 0;
    record->stream_id = identity ? identity->stream_id : 0;
    record->engine_id = work_kind == GPGPU_TRACE_WORK_COPY
                      ? GPGPU_ENGINE_COPY : GPGPU_ENGINE_COMPUTE;
    record->reset_generation = gpu_state.generation;
    record->opcode = opcode;
    record->migration = migration;
    record->node_index = identity ? identity->node_index : 0;
    record->dispatch_id = identity ? identity->dispatch_id : 0;
    record->seqno = seqno;
    record->task_id = identity ? identity->task_id : 0;
    record->work_id = identity ? identity->work_id : 0;
    record->guest_tick = guest_tick ? guest_tick : r_mtime();
    record->payload = payload;
    mmio_write_pair(gpu, GPGPU_REG_TRACE_GPA_LO, gpu_state.trace_iova);
    mmio_release();
    mmio_write32(control_base + GPGPU_REG_TRACE_COMMIT,
                 GPGPU_TRACE_MAGIC);
    spin_unlock_irqrestore(&gpu_state.trace_lock, flags);
}

void gpu_trace_migration(GpuDevice *gpu, bool begin, bool to_device,
                         const GpuTraceIdentity *identity, u64 bytes,
                         int status)
{
    gpu_trace_emit(gpu,
                   begin ? GPGPU_TRACE_MIGRATION_BEGIN
                         : GPGPU_TRACE_MIGRATION_END,
                   GPGPU_TRACE_WORK_MIGRATION, identity, 0,
                   GPGPU_CMD_DMA, to_device ? 1U : 2U, bytes, status, 0);
}

bool gpu_trace_resolve_dispatch(GpuDevice *gpu, u64 dispatch_id,
                                GpuTraceIdentity *identity)
{
    if (!gpu || !dispatch_id || !identity) {
        return false;
    }
    for (u32 index = 0;
         index < GPU_RING_ENTRIES * GPGPU_ENGINE_COUNT; index++) {
        GpuTraceBinding *binding = &gpu_state.trace_bindings[index];

        if (binding->generation == gpu_state.generation &&
            binding->identity.dispatch_id == dispatch_id) {
            *identity = binding->identity;
            return true;
        }
    }
    return false;
}

bool gpu_trace_enabled(GpuDevice *gpu)
{
    return gpu && gpu_state.trace_enabled;
}

bool gpu_trace_marker_begin(GpuDevice *gpu, u32 context_id,
                            u32 stream_id, u32 operation,
                            u64 user_request, u64 request_size,
                            u64 user_tick)
{
    TaskControlBlock *task = task_current();
    GpuTraceIdentity identity;

    if (!task || !gpu_trace_enabled(gpu)) {
        return false;
    }
    task->gpu_trace_active = false;
    task->gpu_trace_pending = false;
    task->gpu_trace_device = gpu_state.ordinal;
    task->gpu_trace_context = context_id;
    task->gpu_trace_stream = stream_id;
    task->gpu_trace_operation = operation;
    task->gpu_trace_generation = gpu_state.generation;
    task->gpu_trace_request = user_request;
    task->gpu_trace_request_size = request_size;
    task->gpu_trace_user_tick = user_tick;
    task->gpu_trace_dispatch = gpu_trace_alloc_dispatch(gpu);
    task->gpu_trace_pending = true;
    identity = (GpuTraceIdentity) {
        .dispatch_id = task->gpu_trace_dispatch,
        .task_id = task_slot_id(task),
        .context_id = context_id,
        .stream_id = stream_id,
    };
    gpu_trace_emit(gpu, GPGPU_TRACE_RUNTIME_SUBMIT,
                   GPGPU_TRACE_WORK_NONE, &identity, 0,
                   operation, 0, user_request, 0, user_tick);
    return true;
}

void gpu_trace_syscall_begin(GpuDevice *gpu, u32 context_id,
                             u32 stream_id, u32 operation,
                             u64 user_request, u64 request_size)
{
    TaskControlBlock *task = task_current();
    GpuTraceIdentity identity;

    if (!task) {
        return;
    }
    task->gpu_trace_active = false;
    if (!gpu || !gpu_state.trace_enabled) {
        return;
    }
    bool marker_matches = task->gpu_trace_pending &&
        task->gpu_trace_device == gpu_state.ordinal &&
        task->gpu_trace_context == context_id &&
        task->gpu_trace_stream == stream_id &&
        task->gpu_trace_operation == operation &&
        task->gpu_trace_generation == gpu_state.generation &&
        task->gpu_trace_request == user_request &&
        task->gpu_trace_request_size == request_size;

    task->gpu_trace_pending = false;
    task->gpu_trace_device = gpu_state.ordinal;
    task->gpu_trace_context = context_id;
    task->gpu_trace_stream = stream_id;
    task->gpu_trace_operation = operation;
    if (!marker_matches) {
        task->gpu_trace_dispatch = gpu_trace_alloc_dispatch(gpu);
    }
    task->gpu_trace_active = true;
    identity = (GpuTraceIdentity) {
        .dispatch_id = task->gpu_trace_dispatch,
        .task_id = task_slot_id(task),
        .context_id = context_id,
        .stream_id = stream_id,
    };
    gpu_trace_emit(gpu, GPGPU_TRACE_KMD_RECEIVE,
                   GPGPU_TRACE_WORK_NONE, &identity, 0,
                   operation, 0, 0, 0, 0);
}

void gpu_trace_syscall_end(int status)
{
    TaskControlBlock *task = task_current();

    if (task && task->gpu_trace_active) {
        GpuDevice *gpu = gpu_device_get(task->gpu_trace_device);
        GpuTraceIdentity identity = {
            .dispatch_id = task->gpu_trace_dispatch,
            .task_id = task_slot_id(task),
            .context_id = task->gpu_trace_context,
            .stream_id = task->gpu_trace_stream,
        };

        gpu_trace_emit(gpu, GPGPU_TRACE_API_RETURN,
                       GPGPU_TRACE_WORK_NONE, &identity, 0,
                       task->gpu_trace_operation, 0, 0, status, 0);
        task->gpu_trace_active = false;
    }
}

void gpu_trace_work_identity(GpuDevice *gpu, u32 context_id,
                             u32 stream_id, u64 work_id, u32 node_index,
                             GpuTraceIdentity *identity)
{
    TaskControlBlock *task = task_current();

    memset(identity, 0, sizeof(*identity));
    if (!gpu_state.trace_enabled) {
        return;
    }
    identity->task_id = task_slot_id(task);
    identity->context_id = context_id;
    identity->stream_id = stream_id;
    identity->work_id = work_id;
    identity->node_index = node_index;
    if (task && task->gpu_trace_active &&
        task->gpu_trace_device == gpu_state.ordinal &&
        task->gpu_trace_context == context_id &&
        task->gpu_trace_stream == stream_id) {
        identity->dispatch_id = task->gpu_trace_dispatch;
    } else {
        identity->dispatch_id = gpu_trace_alloc_dispatch(gpu);
        gpu_trace_emit(gpu, GPGPU_TRACE_KMD_RECEIVE,
                       GPGPU_TRACE_WORK_NONE, identity, 0, 0, 0, 0, 0, 0);
    }
}

void gpu_trace_stream_enqueue(GpuDevice *gpu,
                              const GpuTraceIdentity *identity,
                              const GPGPUCommand *command)
{
    if (!identity || !identity->dispatch_id || !command) {
        return;
    }
    gpu_trace_emit(gpu, GPGPU_TRACE_STREAM_ENQUEUE,
                   gpu_trace_work_kind(command), identity, 0,
                   command->opcode, 0, 0, 0, 0);
}

static void gpu_trace_ring_binding(GpuDevice *gpu,
                                   const GpuTraceIdentity *identity,
                                   u64 seqno, u16 work_kind)
{
    if (!identity || !identity->dispatch_id || !seqno) {
        return;
    }
    gpu_trace_emit(gpu, GPGPU_TRACE_RING_PUBLISH,
                   work_kind, identity, seqno, 0,
                   0, 1, 0, 0);
}

int gpu_vm_context_program(GpuDevice *gpu, u32 context_id, u64 root, u32 generation,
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
    mmio_write_pair(gpu, GPGPU_REG_VM_ROOT_LO, root);
    mmio_write32(control_base + GPGPU_REG_VM_GENERATION, generation);
    mmio_write32(control_base + GPGPU_REG_VM_CONTROL,
                 enable ? GPGPU_VM_CONTROL_ENABLE : 0);
    mmio_write32(control_base + GPGPU_REG_VM_INVALIDATE,
                 GPGPU_VM_INVALIDATE_CONTEXT);
    mmio_mb();
    spin_unlock_irqrestore(&vm_mmio_lock, flags);
    return 0;
}

int gpu_vm_range_invalidate(GpuDevice *gpu, u32 context_id, u64 va_start, u32 page_count)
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

int gpu_vm_system_init(GpuDevice *gpu)
{
    u64 root_entries[GPGPU_VM_TABLE_ENTRIES] = { 0 };
    u64 mapped_pages = vram_size >> GPGPU_VM_PAGE_SHIFT;

    if (!mapped_pages || (vram_size & GPGPU_VM_PAGE_MASK) || mapped_pages >
        (u64)GPGPU_VM_TABLE_ENTRIES * GPGPU_VM_TABLE_ENTRIES) {
        return -1;
    }
    system_vm_root = vram_alloc_ctrl_aligned(gpu,
        GPGPU_VM_TABLE_ALIGN, GPGPU_VM_TABLE_ALIGN);
    if (system_vm_root == VRAM_ALLOC_FAIL) {
        return -1;
    }
    for (u32 l1 = 0; l1 < GPGPU_VM_TABLE_ENTRIES && mapped_pages; l1++) {
        u64 l2 = vram_alloc_ctrl_aligned(gpu,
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
        gpu_upload(gpu, l2, system_l2, sizeof(system_l2));
        root_entries[l1] = l2 | GPGPU_VM_PTE_VALID;
        mapped_pages -= count;
    }
    gpu_upload(gpu, system_vm_root, root_entries, sizeof(root_entries));
    if (gpu_vm_context_program(gpu, 0, system_vm_root,
                               system_vm_generation, true) != 0) {
        return -1;
    }
    printk("GPU VM SYSTEM PASS root=%lx contexts=%d page_kib=%d\n",
           system_vm_root, GPGPU_VM_MAX_CONTEXTS,
           GPGPU_VM_PAGE_SIZE / 1024);
    return 0;
}

static u64 read_seqno(GpuDevice *gpu, u64 low_register)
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

static int gpu_dma_discard(GpuDmaBatch *batch)
{
    for (u32 index = 0; index < batch->count; index++) {
        if (!batch->maps[index])
            continue;
        if (rvos_iommu_unmap(batch->maps[index]) != 0)
            gpu_dma_failstop("retired DMA unmap");
        batch->maps[index] = NULL;
    }
    batch->count = 0;
    if (batch->shadow.cpu_addr)
        dma_free_pages(&batch->shadow);
    batch->active = false;
    return 0;
}

static int gpu_dma_retire(GpuDevice *gpu, u32 engine, u64 completed,
                          bool reset_acknowledged)
{
    for (u32 slot = 0; slot < GPU_RING_ENTRIES; slot++) {
        GpuDmaBatch *batch = &gpu_state.dma_slots[engine][slot];

        if (batch->active && (reset_acknowledged ||
            (batch->generation == gpu_state.generation &&
             batch->seqno <= completed))) {
            if (gpu_dma_discard(batch) != 0)
                return -1;
        }
    }
    return 0;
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

static int gpu_ring_program(GpuDevice *gpu)
{
    if (ring_offset == VRAM_ALLOC_FAIL || copy_ring_offset == VRAM_ALLOC_FAIL ||
        !doorbell_base) {
        return -1;
    }
    ring_tail = 0;
    copy_ring_tail = 0;
    mmio_write_pair(gpu, GPGPU_REG_RING_BASE_LO, ring_offset);
    mmio_write32(control_base + GPGPU_REG_RING_SIZE, GPU_RING_ENTRIES);
    mmio_write32(control_base + GPGPU_REG_RING_CTRL,
                 GPGPU_RING_ENABLE |
                 (gpu_state.async_ring ? GPGPU_RING_ASYNC : 0));
    mmio_write_pair(gpu, GPGPU_REG_COPY_RING_BASE_LO, copy_ring_offset);
    mmio_write32(control_base + GPGPU_REG_COPY_RING_SIZE,
                 GPU_RING_ENTRIES);
    mmio_write32(control_base + GPGPU_REG_COPY_RING_CTRL,
                 GPGPU_RING_ENABLE | GPGPU_RING_ASYNC);
    mmio_mb();
    if (!(mmio_read32(control_base + GPGPU_REG_RING_CTRL) &
          GPGPU_RING_ENABLE) ||
        !(mmio_read32(control_base + GPGPU_REG_COPY_RING_CTRL) &
          GPGPU_RING_ENABLE)) {
        ring_offset = VRAM_ALLOC_FAIL;
        return -1;
    }
    printk("GPU RING PASS entries=%d offset=%lx generation=%d\n",
           GPU_RING_ENTRIES, ring_offset,
           mmio_read32(control_base + GPGPU_REG_RESET_GENERATION));
    gpu_state.generation = mmio_read32(
        control_base + GPGPU_REG_RESET_GENERATION);
    return 0;
}

static int gpu_ring_init(GpuDevice *gpu)
{
    if (ring_offset != VRAM_ALLOC_FAIL) {
        return 0;
    }
    if (!doorbell_base ||
        mmio_read32(control_base + GPGPU_REG_DEV_CAPS) <
            GPGPU_ABI_VERSION) {
        return -1;
    }

    ring_offset = vram_alloc_ctrl(gpu,
                                  GPU_RING_ENTRIES * GPGPU_CMD_SIZE);
    if (ring_offset == VRAM_ALLOC_FAIL || ring_offset > vram_size ||
        GPU_RING_ENTRIES * GPGPU_CMD_SIZE > vram_size - ring_offset) {
        ring_offset = VRAM_ALLOC_FAIL;
        return -1;
    }
    copy_ring_offset = vram_alloc_ctrl(gpu,
                                      GPU_RING_ENTRIES * GPGPU_CMD_SIZE);
    if (copy_ring_offset == VRAM_ALLOC_FAIL ||
        copy_ring_offset > vram_size ||
        GPU_RING_ENTRIES * GPGPU_CMD_SIZE >
            vram_size - copy_ring_offset) {
        copy_ring_offset = VRAM_ALLOC_FAIL;
        return -1;
    }
    return gpu_ring_program(gpu);
}

static int gpu_engine_recover_core(GpuDevice *gpu)
{
    reg_t old_sstatus = r_sstatus();
    u32 old_generation;
    u64 accounted;
    u64 outstanding;

    /* IRQ timer progress can submit work; it must never see a half-reset
     * device before the deferred-restore gate is published. */
    w_sstatus(old_sstatus & ~SSTATUS_SIE);
    old_generation = gpu_state.generation;
    accounted = gpu_state.completed + gpu_state.abandoned;
    outstanding = gpu_state.submitted > accounted
                ? gpu_state.submitted - accounted : 0;
    mmio_write32(control_base + GPGPU_REG_GLOBAL_CTRL, GPGPU_CTRL_RESET);
    mmio_mb();
    gpu_state.generation = mmio_read32(
        control_base + GPGPU_REG_RESET_GENERATION);
    if (gpu_state.generation == old_generation)
        gpu_dma_failstop("reset generation acknowledgment");
    if (gpu_dma_retire(gpu, GPGPU_ENGINE_COPY, 0, true) != 0 ||
        gpu_dma_retire(gpu, GPGPU_ENGINE_COMPUTE, 0, true) != 0)
        gpu_dma_failstop("reset DMA retirement");

    gpu_state.abandoned += outstanding;
    gpu_state.reset_count++;
    gpu_state.last_error = GPGPU_ERR_ENGINE_HANG;
    gpu_state.irq_completed_seqno = 0;
    gpu_state.irq_copy_completed_seqno = 0;
    gpu_state.irq_error_latched = 0;
    memset(gpu_state.trace_bindings, 0,
           sizeof(gpu_state.trace_bindings));
    for (u32 index = 0; index < GPU_MAX_WAITERS; index++) {
        if (gpu_state.waiters[index].task) {
            gpu_state.waiters[index].task->wait_result = -4;
            task_wake(gpu_state.waiters[index].task);
            gpu_state.waiters[index].task = NULL;
        }
    }
    pending_seqno = 0;
    mmio_write32(control_base + GPGPU_REG_GLOBAL_CTRL,
                 GPGPU_CTRL_ENABLE);
    mmio_write32(control_base + GPGPU_REG_IRQ_ENABLE,
                 GPGPU_IRQ_KERNEL_DONE | GPGPU_IRQ_DMA_DONE |
                 GPGPU_IRQ_ERROR | GPGPU_IRQ_MANAGED_FAULT);
    mmio_write32(control_base + GPGPU_REG_IRQ_ACK, 0xffffffffu);
    if (gpu_ring_program(gpu) != 0)
        gpu_dma_failstop("reset ring reprogramming");
    if (system_vm_root != VRAM_ALLOC_FAIL &&
        gpu_vm_context_program(gpu, 0, system_vm_root,
                               system_vm_generation, true) != 0) {
        gpu_dma_failstop("reset system VM reprogramming");
    }
    /* Engine DMA is quiet and its maps retired here.  User VM restoration
     * takes context->vm_lock, so defer it to a lock-free edge. */
    gpu_state.umd_restore_pending = true;
    printk("GPU RECOVERY QUIET generation=%d->%d abandoned=%lx\n",
           old_generation, gpu_state.generation, outstanding);
    w_sstatus(old_sstatus);
    return 0;
}

/* An unacknowledged reset leaves PCI DMA free to touch its original backing.
 * Returning to a caller that can release host memory is never safe then. */
__attribute__((noreturn)) static void gpu_dma_failstop(const char *reason)
{
    __asm__ volatile("csrci sstatus, 2" ::: "memory");
    printk("GPU DMA FAILSTOP %s\n", reason);
    for (;;)
        __asm__ volatile("wfi" ::: "memory");
}

void gpu_finish_deferred_recovery(GpuDevice *gpu)
{
    reg_t old_sstatus;

    if (!gpu || !gpu_state.umd_restore_pending)
        return;
    /* Keep IRQs masked through restore: timer progress cannot recurse into
     * a half-restored VM.  Callers hold neither VM nor ring locks. */
    old_sstatus = r_sstatus();
    w_sstatus(old_sstatus & ~SSTATUS_SIE);
    if (!gpu_state.umd_restore_pending) {
        w_sstatus(old_sstatus);
        return;
    }
    if (gpu_umd_vm_restore(gpu) != 0)
        gpu_dma_failstop("deferred user VM restore");
    gpu_state.umd_restore_pending = false;
    printk("GPU RECOVERY PASS generation=%d\n", gpu_state.generation);
    w_sstatus(old_sstatus);
}

static int gpu_engine_recover(GpuDevice *gpu)
{
    if (gpu_engine_recover_core(gpu) != 0)
        return -1;
    gpu_finish_deferred_recovery(gpu);
    return 0;
}

int gpu_init(GpuDevice *gpu, const PciDevice *pci, u32 ordinal)
{
    if (!gpu || !pci) {
        return -1;
    }
    gpu_state.ordinal = ordinal;
    ring_offset = VRAM_ALLOC_FAIL;
    copy_ring_offset = VRAM_ALLOC_FAIL;
    next_seqno = 1;
    copy_next_seqno = 1;
    system_vm_root = VRAM_ALLOC_FAIL;
    system_vm_generation = 1;
    control_base = pci->bar[0].addr;
    vram_base = pci->bar[2].addr;
    doorbell_base = pci->bar[4].addr;
    vram_size = pci->bar[2].size;
    gpu_state.next_dispatch_id = 1;
    gpu_state.umd_restore_pending = false;

    if (rvos_iommu_attach(pci, ordinal) != 0) {
        printk("IOMMU attach failed ordinal=%d\n", gpu_state.ordinal);
        return -1;
    }
    if (rvos_iommu_map(gpu_state.ordinal, (u64)&gpu_state.trace_record,
                       sizeof(gpu_state.trace_record), false,
                       &gpu_state.trace_mapping,
                       &gpu_state.trace_iova) != 0) {
        printk("IOMMU trace map failed ordinal=%d physical=%lx\n",
               gpu_state.ordinal, (u64)&gpu_state.trace_record);
        return -1;
    }

    if (mmio_read32(control_base + GPGPU_REG_DEV_ID) !=
        GPGPU_DEV_ID_VALUE) {
        return -1;
    }

    mmio_write32(control_base + GPGPU_REG_PERF_CTRL, GPGPU_PERF_RESET);
    mmio_write32(control_base + GPGPU_REG_GLOBAL_CTRL,
                 GPGPU_CTRL_ENABLE);
    mmio_write32(control_base + GPGPU_REG_IRQ_ENABLE, 0);
    mmio_write32(control_base + GPGPU_REG_IRQ_ACK, 0xffffffffu);
    mmio_mb();
    gpu_state.trace_enabled =
        (mmio_read32(control_base + GPGPU_REG_TRACE_STATUS) &
         GPGPU_TRACE_STATUS_ENABLED) != 0;
    return 0;
}

void gpu_probe_cleanup(GpuDevice *gpu)
{
    if (!gpu)
        return;
    if (control_base) {
        mmio_write32(control_base + GPGPU_REG_IRQ_ENABLE, 0);
        mmio_write32(control_base + GPGPU_REG_IRQ_ACK, 0xffffffffu);
        mmio_write32(control_base + GPGPU_REG_GLOBAL_CTRL, 0);
        mmio_mb();
    }
    if (gpu_state.trace_mapping) {
        rvos_iommu_unmap(gpu_state.trace_mapping);
        gpu_state.trace_mapping = NULL;
    }
    rvos_iommu_detach(gpu_state.ordinal);
}

int gpu_enable_async_ring(GpuDevice *gpu)
{
    u32 status;
    u32 ctrl;

    /* Secondary cards may not have submitted a boot self-test command yet. */
    if (ring_offset == VRAM_ALLOC_FAIL && gpu_ring_init(gpu) != 0) {
        return -1;
    }
    if (!doorbell_base) {
        return -1;
    }
    status = mmio_read32(control_base + GPGPU_REG_GLOBAL_STATUS);
    if (status & GPGPU_STATUS_BUSY) {
        return -2;
    }
    gpu_state.async_ring = true;
    mmio_write32(control_base + GPGPU_REG_RING_CTRL,
                 GPGPU_RING_ENABLE | GPGPU_RING_ASYNC);
    mmio_write32(control_base + GPGPU_REG_COPY_RING_CTRL,
                 GPGPU_RING_ENABLE | GPGPU_RING_ASYNC);
    mmio_mb();
    ctrl = mmio_read32(control_base + GPGPU_REG_RING_CTRL);
    if ((ctrl & (GPGPU_RING_ENABLE | GPGPU_RING_ASYNC)) !=
        (GPGPU_RING_ENABLE | GPGPU_RING_ASYNC)) {
        gpu_state.async_ring = false;
        return -1;
    }
    printk("GPU RING ASYNC PASS head=%d tail=%d\n",
           mmio_read32(control_base + GPGPU_REG_RING_HEAD), ring_tail);
    return 0;
}

void gpu_handle_irq(GpuDevice *gpu)
{
    u32 status = mmio_read32(control_base + GPGPU_REG_IRQ_STATUS);
    u64 completed = read_seqno(gpu, GPGPU_REG_COMPLETED_SEQ_LO);
    u64 copy_completed = read_seqno(
        gpu, GPGPU_REG_COPY_COMPLETED_SEQ_LO);
    int wait_result = 1;

    if (status & GPGPU_IRQ_KERNEL_DONE) {
        gpu_trace_emit(gpu, GPGPU_TRACE_IRQ_ENTRY,
                       GPGPU_TRACE_WORK_COMPUTE_RV32, NULL, completed,
                       0, 0, completed, (int)status, 0);
    }
    if (status & GPGPU_IRQ_DMA_DONE) {
        gpu_trace_emit(gpu, GPGPU_TRACE_IRQ_ENTRY,
                       GPGPU_TRACE_WORK_COPY, NULL, copy_completed,
                       0, 0, copy_completed, (int)status, 0);
    }
    if (status & ~(GPGPU_IRQ_KERNEL_DONE | GPGPU_IRQ_DMA_DONE)) {
        gpu_trace_emit(gpu, GPGPU_TRACE_IRQ_ENTRY,
                       GPGPU_TRACE_WORK_NONE, NULL, completed,
                       0, 0, completed, (int)status, 0);
    }

    if (status & GPGPU_IRQ_MANAGED_FAULT) {
        u64 token = read_seqno(gpu, GPGPU_REG_MANAGED_FAULT_TOKEN_LO);
        u64 dispatch = read_seqno(gpu, GPGPU_REG_MANAGED_FAULT_DISPATCH_LO);
        u32 context = mmio_read32(
            control_base + GPGPU_REG_MANAGED_FAULT_CONTEXT);
        u32 va = mmio_read32(control_base + GPGPU_REG_MANAGED_FAULT_VA);
        u32 access = mmio_read32(
            control_base + GPGPU_REG_MANAGED_FAULT_ACCESS);
        u32 generation = mmio_read32(
            control_base + GPGPU_REG_MANAGED_FAULT_RESET_GENERATION);
        int fault_status = gpu_umd_managed_fault_service(
            gpu, context, va, access, generation, dispatch);

        mmio_write_pair(gpu, GPGPU_REG_MANAGED_ACTION_TOKEN_LO, token);
        mmio_release();
        mmio_write32(control_base + GPGPU_REG_MANAGED_FAULT_ACTION,
                     fault_status == 0
                   ? GPGPU_MANAGED_ACTION_RESUME
                   : GPGPU_MANAGED_ACTION_ABORT);
        status &= ~GPGPU_IRQ_MANAGED_FAULT;
    }

    if (status & GPGPU_IRQ_KERNEL_DONE) {
        if (completed > gpu_state.irq_completed_seqno) {
            gpu_state.irq_completed_seqno = completed;
        }
        gpu_state.irq_kernel_events++;
    }
    if (status & GPGPU_IRQ_DMA_DONE) {
        if (copy_completed > gpu_state.irq_copy_completed_seqno) {
            gpu_state.irq_copy_completed_seqno = copy_completed;
        }
        gpu_state.irq_dma_events++;
    }
    if (status & GPGPU_IRQ_ERROR) {
        gpu_state.last_error = mmio_read32(
            control_base + GPGPU_REG_ERROR_STATUS);
        gpu_state.irq_error_latched |= gpu_state.last_error;
        gpu_state.irq_error_events++;
        wait_result = -2;
    }
    if (status) {
        mmio_acquire();
        mmio_write32(control_base + GPGPU_REG_IRQ_ACK, status);
        mmio_mb();
    }
    for (u32 index = 0; index < GPU_MAX_WAITERS; index++) {
        GpuWaiter *waiter = &gpu_state.waiters[index];

        if (waiter->task &&
            (wait_result < 0 ||
             (waiter->engine == GPGPU_ENGINE_COPY
                ? gpu_state.irq_copy_completed_seqno
                : gpu_state.irq_completed_seqno) >= waiter->seqno)) {
            TaskControlBlock *task = waiter->task;

            waiter->task = NULL;
            task->wait_result = wait_result < 0 ? wait_result : 0;
            task_wake(task);
            waiter->identity.task_id = task_slot_id(task);
            gpu_trace_emit(gpu, GPGPU_TRACE_TASK_READY,
                           waiter->engine == GPGPU_ENGINE_COPY
                             ? GPGPU_TRACE_WORK_COPY
                             : GPGPU_TRACE_WORK_COMPUTE_RV32,
                           &waiter->identity,
                           waiter->seqno, 0, 0,
                           waiter->engine == GPGPU_ENGINE_COPY
                             ? gpu_state.irq_copy_completed_seqno
                             : gpu_state.irq_completed_seqno,
                           task->wait_result, 0);
        }
    }
}

bool gpu_irq_pending(GpuDevice *gpu)
{
    u32 enabled = mmio_read32(control_base + GPGPU_REG_IRQ_ENABLE);
    u32 pending = mmio_read32(control_base + GPGPU_REG_IRQ_STATUS);

    return (enabled & pending) != 0;
}

void gpu_handle_irq_ordinal(u32 ordinal)
{
    GpuDevice *target = gpu_device_get(ordinal);

    if (!target) {
        return;
    }
    gpu_handle_irq(target);
}

void gpu_handle_timer_tick(void)
{
    u64 now = r_mtime();

    for (u32 ordinal = 0; ordinal < gpu_pci_device_count; ordinal++) {
        GpuDevice *gpu = &devices[ordinal];
        for (u32 index = 0; index < GPU_MAX_WAITERS; index++) {
            GpuWaiter *waiter = &gpu_state.waiters[index];

            if (waiter->task && now >= waiter->deadline) {
                TaskControlBlock *task = waiter->task;

                waiter->task = NULL;
                task->wait_result = -3;
                task_wake(task);
            }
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

void gpu_upload(GpuDevice *gpu, u64 offset, const void *source, size_t size)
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

void gpu_write_pte(GpuDevice *gpu, u64 offset, u64 entry)
{
    check_window(offset, sizeof(entry));
    if (offset & (sizeof(entry) - 1)) {
        panic("GPU PTE is not naturally aligned");
    }
    mmio_write64(vram_base + offset, entry);
    mmio_mb();
}

void gpu_download(GpuDevice *gpu, void *destination, u64 offset, size_t size)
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
             command->opcode == GPGPU_CMD_DMA_2D ||
             command->opcode == GPGPU_CMD_D2D;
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
        if (command->opcode == GPGPU_CMD_D2D) {
            return !command->grid_dim[0] ||
                   command->grid_dim[0] > GPGPU_DMA_MAX_BYTES ||
                   command->kernel_addr > 0xffffffffULL ||
                   command->kernel_args > 0xffffffffULL ||
                   command->grid_dim[1] || command->grid_dim[2] ||
                   command->block_dim[0] || command->block_dim[1] ||
                   command->block_dim[2] || command->shared_mem_size ||
                   command->kernel_addr + command->grid_dim[0] >
                       (1ULL << 32) ||
                   command->kernel_args + command->grid_dim[0] >
                       (1ULL << 32) ||
                   (command->kernel_addr <
                        command->kernel_args + command->grid_dim[0] &&
                    command->kernel_args <
                        command->kernel_addr + command->grid_dim[0]) ||
                   (command->flags & GPGPU_CMD_FLAG_DMA_FROM_VRAM)
                 ? -1 : 0;
        }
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

static int gpu_dma_bind(GpuDevice *gpu, GpuDmaBatch *batch,
                        u64 physical, u64 bytes, bool device_writes,
                        u64 *iova)
{
    RvosIommuMapping *mapping;

    if (batch->count >= GPGPU_IB_MAX_COMMANDS + 1U ||
        rvos_iommu_map(gpu_state.ordinal, physical, bytes,
                       device_writes, &mapping, iova) != 0)
        return -1;
    batch->maps[batch->count++] = mapping;
    return 0;
}

static int gpu_dma_prepare_leaf(GpuDevice *gpu, GpuDmaBatch *batch,
                                GPGPUCommand *wire)
{
    u64 bytes;

    if (wire->opcode == GPGPU_CMD_EVENT_RECORD)
        bytes = 8;
    else if (wire->opcode == GPGPU_CMD_DMA)
        bytes = wire->grid_dim[0];
    else if (wire->opcode == GPGPU_CMD_DMA_2D)
        bytes = (u64)(wire->grid_dim[1] - 1U) *
                wire->grid_dim[2] + wire->grid_dim[0];
    else
        return 0;
    return gpu_dma_bind(gpu, batch, wire->kernel_addr, bytes,
                        wire->opcode == GPGPU_CMD_EVENT_RECORD ||
                        (wire->flags & GPGPU_CMD_FLAG_DMA_FROM_VRAM),
                        &wire->kernel_addr);
}

static int gpu_dma_prepare(GpuDevice *gpu, GpuDmaBatch *batch,
                           GPGPUCommand *wire)
{
    u64 source = wire->kernel_addr;
    u32 count = wire->grid_dim[0];
    GPGPUCommand *embedded;

    if (wire->opcode != GPGPU_CMD_INDIRECT)
        return gpu_dma_prepare_leaf(gpu, batch, wire);
    if (source < KERNBASE || source >= PHYSTOP ||
        (u64)count * sizeof(*embedded) > PHYSTOP - source ||
        dma_alloc_pages(0, &batch->shadow) != 0)
        return -1;
    embedded = batch->shadow.cpu_addr;
    memcpy(embedded, (void *)source, count * sizeof(*embedded));
    for (u32 index = 0; index < count; index++) {
        if (embedded[index].opcode == GPGPU_CMD_INDIRECT ||
            validate_command(&embedded[index]) != 0 ||
            gpu_dma_prepare_leaf(gpu, batch, &embedded[index]) != 0)
            return -1;
    }
    mmio_release();
    return gpu_dma_bind(gpu, batch, batch->shadow.phys_addr,
                        count * sizeof(*embedded), false,
                        &wire->kernel_addr);
}

static int gpu_submit_batch_locked(GpuDevice *gpu,
                                   const GPGPUCommand *commands,
                                   const GpuTraceIdentity *identities,
                                   const GpuTraceNodeList *nodes,
                                   u32 count,
                                   GpuFence *fence)
{
    u32 head;
    u32 status;
    u64 last_seqno = 0;
    bool copy_engine;
    u64 submit_offset;
    u32 *submit_tail;

    if (gpu_state.umd_restore_pending)
        return -3;
    if (!commands || !count || count > GPU_RING_ENTRIES || !fence ||
        gpu_ring_init(gpu) != 0) {
        return -1;
    }
    status = mmio_read32(control_base + GPGPU_REG_GLOBAL_STATUS);
    if (!(mmio_read32(control_base + GPGPU_REG_GLOBAL_CTRL) &
          GPGPU_CTRL_ENABLE) ||
        (!gpu_state.async_ring && (status & GPGPU_STATUS_BUSY))) {
        return -2;
    }
    for (u32 index = 0; index < count; index++) {
        if (validate_command(&commands[index]) != 0) {
            return -1;
        }
    }

    copy_engine = commands[0].opcode == GPGPU_CMD_DMA ||
                  commands[0].opcode == GPGPU_CMD_DMA_2D ||
                  commands[0].opcode == GPGPU_CMD_D2D;
    for (u32 index = 1; index < count; index++) {
        bool current_copy = commands[index].opcode == GPGPU_CMD_DMA ||
                            commands[index].opcode == GPGPU_CMD_DMA_2D ||
                            commands[index].opcode == GPGPU_CMD_D2D;
        if (current_copy != copy_engine) {
            return -1;
        }
    }
    submit_offset = copy_engine ? copy_ring_offset : ring_offset;
    submit_tail = copy_engine ? &copy_ring_tail : &ring_tail;

    head = mmio_read32(control_base + (copy_engine
        ? GPGPU_REG_COPY_RING_HEAD : GPGPU_REG_RING_HEAD));
    if ((u32)(*submit_tail - head) > GPU_RING_ENTRIES - count) {
        return -3;
    }
    if (gpu_dma_retire(gpu, copy_engine ? GPGPU_ENGINE_COPY :
                            GPGPU_ENGINE_COMPUTE,
                       read_seqno(gpu, copy_engine
                         ? GPGPU_REG_COPY_COMPLETED_SEQ_LO
                         : GPGPU_REG_COMPLETED_SEQ_LO), false) != 0)
        return -2;
    memset(gpu_state.dma_staging, 0,
           count * sizeof(gpu_state.dma_staging[0]));
    for (u32 index = 0; index < count; index++) {
        u32 slot = (copy_engine ? copy_next_seqno : next_seqno) + index;
        GpuDmaBatch *staged = &gpu_state.dma_staging[index];

        if (gpu_state.dma_slots[copy_engine ? GPGPU_ENGINE_COPY :
                                GPGPU_ENGINE_COMPUTE]
                               [slot % GPU_RING_ENTRIES].active)
            goto dma_rollback;
        gpu_state.dma_wire[index] = commands[index];
        if (gpu_dma_prepare(gpu, staged, &gpu_state.dma_wire[index]) != 0)
            goto dma_rollback;
    }
    for (u32 index = 0; index < count; index++) {
        GPGPUCommand command = gpu_state.dma_wire[index];
        GpuTraceIdentity identity = identities
                                  ? identities[index]
                                  : (GpuTraceIdentity) { 0 };

        if (!identity.dispatch_id && gpu_state.trace_enabled) {
            identity.dispatch_id = gpu_trace_alloc_dispatch(gpu);
            identity.task_id = task_slot_id(task_current());
            identity.context_id = command.flags & GPGPU_CMD_CONTEXT_MASK;
            gpu_trace_emit(gpu, GPGPU_TRACE_KMD_RECEIVE,
                           gpu_trace_work_kind(&command), &identity, 0,
                           command.opcode, 0, 0, 0, 0);
        }

        command.flags |= GPGPU_CMD_FLAG_VM;
        command.seqno = copy_engine ? copy_next_seqno++ : next_seqno++;
        GpuDmaBatch *slot = &gpu_state.dma_slots[
            copy_engine ? GPGPU_ENGINE_COPY : GPGPU_ENGINE_COMPUTE]
            [command.seqno % GPU_RING_ENTRIES];
        *slot = gpu_state.dma_staging[index];
        memset(&gpu_state.dma_staging[index], 0,
               sizeof(gpu_state.dma_staging[index]));
        slot->seqno = command.seqno;
        slot->generation = gpu_state.generation;
        slot->active = true;
        gpu_trace_emit(gpu, GPGPU_TRACE_RING_PUBLISH,
                       gpu_trace_work_kind(&command), &identity,
                       command.seqno, command.opcode, 0, 0, 0, 0);
        gpu_state.trace_bindings[(copy_engine ? GPU_RING_ENTRIES : 0) +
            command.seqno % GPU_RING_ENTRIES] =
            (GpuTraceBinding) {
                .seqno = command.seqno,
                .generation = gpu_state.generation,
                .engine = copy_engine ? GPGPU_ENGINE_COPY
                                      : GPGPU_ENGINE_COMPUTE,
                .identity = identity,
            };
        if (nodes && nodes[index].identities) {
            for (u32 node = 0; node < nodes[index].count; node++) {
                gpu_trace_ring_binding(gpu, &nodes[index].identities[node],
                                       command.seqno,
                                       gpu_trace_work_kind(&command));
            }
        }
        gpu_upload(gpu, submit_offset +
                   (*submit_tail & (GPU_RING_ENTRIES - 1)) * GPGPU_CMD_SIZE,
                   &command, sizeof(command));
        (*submit_tail)++;
        last_seqno = command.seqno;
    }

    pending_seqno = last_seqno;
    gpu_state.submitted += count;
    fence->seqno = last_seqno;
    fence->device = gpu;
    fence->generation = gpu_state.generation;
    fence->engine = copy_engine ? GPGPU_ENGINE_COPY : GPGPU_ENGINE_COMPUTE;
    fence->context_id = commands[count - 1].flags &
                        GPGPU_CMD_CONTEXT_MASK;
    fence->status = 0;
    mmio_write32(control_base + (copy_engine
        ? GPGPU_REG_COPY_RING_TAIL : GPGPU_REG_RING_TAIL), *submit_tail);
    mmio_release();
    mmio_write32(doorbell_base + (copy_engine
        ? GPGPU_DOORBELL_COPY_SUBMIT : GPGPU_DOORBELL_SUBMIT),
        *submit_tail);
    return 0;

dma_rollback:
    for (u32 index = 0; index < count; index++) {
        if (gpu_state.dma_staging[index].count ||
            gpu_state.dma_staging[index].shadow.cpu_addr) {
            if (gpu_dma_discard(&gpu_state.dma_staging[index]) != 0)
                return -2;
        }
    }
    return -1;
}

int gpu_submit_batch(GpuDevice *gpu, const GPGPUCommand *commands, u32 count,
                     GpuFence *fence)
{
    return gpu_submit_batch_traced(gpu, commands, NULL, count, fence);
}

int gpu_submit_batch_traced(GpuDevice *gpu,
                            const GPGPUCommand *commands,
                            const GpuTraceIdentity *identities, u32 count,
                            GpuFence *fence)
{
    return gpu_submit_batch_nodes_traced(gpu, commands, identities, NULL,
                                         count, fence);
}

int gpu_submit_batch_nodes_traced(GpuDevice *gpu,
                                  const GPGPUCommand *commands,
                                  const GpuTraceIdentity *identities,
                                  const GpuTraceNodeList *nodes, u32 count,
                                  GpuFence *fence)
{
    reg_t flags = spin_lock_irqsave(&ring_submit_lock);
    int status = gpu_submit_batch_locked(gpu, commands, identities, nodes,
                                         count, fence);

    spin_unlock_irqrestore(&ring_submit_lock, flags);
    return status;
}

int gpu_submit_indirect(GpuDevice *gpu, u64 ib_guest_pa, u32 command_count,
                        u32 context_id, GpuFence *fence)
{
    return gpu_submit_indirect_traced(gpu, ib_guest_pa, command_count,
                                      context_id, NULL, fence);
}

int gpu_submit_indirect_traced(GpuDevice *gpu, u64 ib_guest_pa,
                               u32 command_count, u32 context_id,
                               const GpuTraceIdentity *identity,
                               GpuFence *fence)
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
    return gpu_submit_batch_traced(gpu, &command, identity, 1, fence);
}

int gpu_launch(GpuDevice *gpu, u64 kernel_offset, u64 args_offset,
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
        (!gpu_state.async_ring && (status & GPGPU_STATUS_BUSY))) {
        return -2;
    }

    if (gpu_ring_init(gpu) != 0) {
        return -2;
    }
    command.version = GPGPU_CMD_VERSION;
    command.opcode = GPGPU_CMD_DISPATCH;
    command.kernel_addr = kernel_offset;
    command.kernel_args = args_offset;
    for (int index = 0; index < 3; index++) {
        command.grid_dim[index] = grid[index];
        command.block_dim[index] = block[index];
    }
    command.shared_mem_size = shared_memory;
    command.flags = GPGPU_CMD_FLAG_VM;
    GpuFence fence;
    return gpu_submit_batch(gpu, &command, 1, &fence);
}

static int gpu_check_seqno(GpuDevice *gpu, u32 engine, u64 seqno)
{
    u32 status = mmio_read32(control_base + GPGPU_REG_IRQ_STATUS);
    u32 done_irq = engine == GPGPU_ENGINE_COPY
                 ? GPGPU_IRQ_DMA_DONE : GPGPU_IRQ_KERNEL_DONE;

    if (gpu_state.irq_error_latched || (status & GPGPU_IRQ_ERROR)) {
        u32 error = gpu_state.irq_error_latched;
        if (!error) {
            error = mmio_read32(control_base + GPGPU_REG_ERROR_STATUS);
        }
        u64 fault_seq = read_seqno(gpu, GPGPU_REG_FAULT_SEQ_LO);
        printk("GPU ERROR irq=%x error=%x seq=%lx vm_ctx=%d "
               "vm_addr=%x access=%x\n",
               status, error, fault_seq,
               mmio_read32(control_base + GPGPU_REG_VM_FAULT_CONTEXT),
               mmio_read32(control_base + GPGPU_REG_VM_FAULT_ADDR_LO),
               mmio_read32(control_base + GPGPU_REG_VM_FAULT_ACCESS));
        gpu_state.last_error = error;
        gpu_state.irq_error_latched = 0;
        gpu_state.failed++;
        mmio_write32(control_base + GPGPU_REG_IRQ_ACK, status);
        mmio_write32(control_base + GPGPU_REG_ERROR_STATUS, error);
        if (gpu_engine_recover_core(gpu) != 0)
            gpu_dma_failstop("fault reset acknowledgment");
        return -2;
    }
    u64 irq_completed = engine == GPGPU_ENGINE_COPY
                      ? gpu_state.irq_copy_completed_seqno
                      : gpu_state.irq_completed_seqno;
    u64 completed = read_seqno(gpu, engine == GPGPU_ENGINE_COPY
        ? GPGPU_REG_COPY_COMPLETED_SEQ_LO : GPGPU_REG_COMPLETED_SEQ_LO);
    if ((seqno && (irq_completed >= seqno || completed >= seqno)) ||
        (!seqno && (status & GPGPU_IRQ_KERNEL_DONE))) {
        mmio_acquire();
        if ((!seqno || irq_completed < seqno) &&
            (!seqno || completed >= seqno)) {
            gpu_trace_emit(gpu, GPGPU_TRACE_FENCE_OBSERVED,
                           engine == GPGPU_ENGINE_COPY
                             ? GPGPU_TRACE_WORK_COPY
                             : GPGPU_TRACE_WORK_NONE,
                           NULL, completed, 0, 0, completed,
                           (int)status, 0);
        }
        gpu_state.completed = gpu_state.submitted - gpu_state.abandoned;
        if (status & done_irq) {
            mmio_write32(control_base + GPGPU_REG_IRQ_ACK, done_irq);
            mmio_mb();
        }
        if (gpu_dma_retire(gpu, engine, completed, false) != 0)
            gpu_dma_failstop("completed DMA unmap");
        return 1;
    }
    return 0;
}

int gpu_query_fence(GpuDevice *gpu, GpuFence *fence)
{
    int result;

    if (!fence || fence->device != gpu || !fence->seqno ||
        fence->engine >= GPGPU_ENGINE_COUNT ||
        fence->generation != mmio_read32(
            control_base + GPGPU_REG_RESET_GENERATION)) {
        return -4;
    }
    result = gpu_check_seqno(gpu, fence->engine, fence->seqno);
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

u32 gpu_reset_generation(GpuDevice *gpu)
{
    return mmio_read32(control_base + GPGPU_REG_RESET_GENERATION);
}

void gpu_delay_next_async_batch(GpuDevice *gpu, u32 nanoseconds)
{
    mmio_write32(control_base + GPGPU_REG_ASYNC_DELAY_ONCE,
                 nanoseconds);
}

static int gpu_timeout_recover(GpuDevice *gpu, u32 engine, u64 seqno)
{
    int result = gpu_check_seqno(gpu, engine, seqno);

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
           read_seqno(gpu, GPGPU_REG_COMPLETED_SEQ_LO),
           mmio_read32(control_base + GPGPU_REG_RING_HEAD), ring_tail,
           mmio_read32(control_base + GPGPU_REG_GLOBAL_STATUS),
           mmio_read32(control_base + GPGPU_REG_ERROR_STATUS));
    gpu_state.failed++;
    if (gpu_engine_recover(gpu) != 0)
        gpu_dma_failstop("timeout reset acknowledgment");
    return -3;
}

static int gpu_wait_idle(GpuDevice *gpu, u32 engine, u64 seqno,
                         u64 timeout_ticks)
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
        result = gpu_check_seqno(gpu, engine, seqno);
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
    return gpu_timeout_recover(gpu, engine, seqno);
}

static int gpu_wait_seqno_impl(GpuDevice *gpu, u32 engine, u64 seqno,
                               u64 timeout_ticks)
{
    int result = gpu_check_seqno(gpu, engine, seqno);
    TaskControlBlock *current;
    GpuWaiter *slot = NULL;

    if (result) {
        return result > 0 ? 0 : result;
    }
    current = task_current();
    if (task_scheduler_started() && current) {
        for (u32 index = 0; index < GPU_MAX_WAITERS; index++) {
            if (!gpu_state.waiters[index].task) {
                slot = &gpu_state.waiters[index];
                break;
            }
        }
    }
    if (slot) {
        GpuTraceBinding *binding =
            &gpu_state.trace_bindings[(engine == GPGPU_ENGINE_COPY
                ? GPU_RING_ENTRIES : 0) + seqno % GPU_RING_ENTRIES];

        current->wait_result = 1;
        slot->task = current;
        slot->seqno = seqno;
        slot->engine = engine;
        slot->deadline = r_mtime() + timeout_ticks;
        memset(&slot->identity, 0, sizeof(slot->identity));
        if (binding->seqno == seqno && binding->engine == engine &&
            binding->generation == gpu_state.generation) {
            slot->identity = binding->identity;
        }
        slot->identity.task_id = task_slot_id(current);
        if (task_block_current()) {
            gpu_state.wait_block_calls++;
            result = current->wait_result;
            if (result == -3) {
                return gpu_timeout_recover(gpu, engine, seqno);
            }
            if (result < 0) {
                /* Consume and report the latched error in process context. */
                result = gpu_check_seqno(gpu, engine, seqno);
                return result < 0 ? result : current->wait_result;
            }
            result = gpu_check_seqno(gpu, engine, seqno);
            return result > 0 ? 0 : result;
        }
        if (slot->task == current) {
            slot->task = NULL;
        }
    }

    gpu_state.wait_idle_calls++;
    return gpu_wait_idle(gpu, engine, seqno, timeout_ticks);
}

static int gpu_wait_seqno(GpuDevice *gpu, u32 engine, u64 seqno,
                          u64 timeout_ticks)
{
    u64 started = r_mtime();
    int result = gpu_wait_seqno_impl(gpu, engine, seqno, timeout_ticks);

    gpu_state.wait_calls++;
    gpu_state.wait_ticks += r_mtime() - started;
    return result;
}

int gpu_wait_fence(GpuDevice *gpu, GpuFence *fence, u64 timeout_spins)
{
    if (!fence || fence->device != gpu || !fence->seqno ||
        fence->engine >= GPGPU_ENGINE_COUNT ||
        fence->generation != mmio_read32(
            control_base + GPGPU_REG_RESET_GENERATION)) {
        return -4;
    }
    fence->status = gpu_wait_seqno(gpu, fence->engine, fence->seqno,
                                   timeout_spins);
    return fence->status;
}

int gpu_wait_done(GpuDevice *gpu, u64 timeout_spins)
{
    return gpu_wait_seqno(gpu, GPGPU_ENGINE_COMPUTE, pending_seqno,
                          timeout_spins);
}

int gpu_dma_copy(GpuDevice *gpu, u64 guest_pa, u64 vram_offset, u32 length,
                 bool to_vram, u64 timeout_spins)
{
    RvosIommuMapping *mapping;
    u64 iova;

    if (gpu_state.umd_restore_pending)
        return -3;
    if (!length || length > GPGPU_DMA_MAX_BYTES ||
        (guest_pa & 3) || (vram_offset & 3) || (length & 3) ||
        guest_pa < KERNBASE || guest_pa + length < guest_pa ||
        guest_pa + length > PHYSTOP || vram_offset > vram_size ||
        length > vram_size - vram_offset) {
        return -1;
    }
    if (rvos_iommu_map(gpu_state.ordinal, guest_pa, length, !to_vram,
                       &mapping, &iova) != 0)
        return -1;

    mmio_write32(control_base + GPGPU_REG_IRQ_ACK, GPGPU_IRQ_DMA_DONE);
    mmio_write_pair(gpu, GPGPU_REG_DMA_SRC_LO,
                    to_vram ? iova : vram_offset);
    mmio_write_pair(gpu, GPGPU_REG_DMA_DST_LO,
                    to_vram ? vram_offset : iova);
    mmio_write32(control_base + GPGPU_REG_DMA_SIZE, length);
    mmio_release();
    mmio_write32(control_base + GPGPU_REG_DMA_CTRL,
                 GPGPU_DMA_START | GPGPU_DMA_IRQ_ENABLE |
                 (to_vram ? GPGPU_DMA_DIR_TO_VRAM :
                            GPGPU_DMA_DIR_FROM_VRAM));

    for (u64 spin = 0; spin < timeout_spins; spin++) {
        u32 status = mmio_read32(control_base + GPGPU_REG_DMA_STATUS);

        if (status & GPGPU_DMA_ERROR) {
            gpu_state.last_error = mmio_read32(
                control_base + GPGPU_REG_ERROR_STATUS);
            gpu_state.failed++;
            rvos_iommu_drain_faults();
            if (gpu_engine_recover(gpu) != 0)
                gpu_dma_failstop("direct DMA fault reset acknowledgment");
            if (rvos_iommu_unmap(mapping) != 0)
                gpu_dma_failstop("direct DMA fault unmap");
            return -2;
        }
        if (status & GPGPU_DMA_COMPLETE) {
            mmio_acquire();
            mmio_write32(control_base + GPGPU_REG_IRQ_ACK,
                         GPGPU_IRQ_DMA_DONE);
            gpu_state.dma_completed++;
            if (rvos_iommu_unmap(mapping) != 0)
                gpu_dma_failstop("direct DMA completion unmap");
            return 0;
        }
    }
    gpu_state.failed++;
    if (gpu_engine_recover(gpu) != 0)
        gpu_dma_failstop("direct DMA timeout reset acknowledgment");
    if (rvos_iommu_unmap(mapping) != 0)
        gpu_dma_failstop("direct DMA timeout unmap");
    return -3;
}

void gpu_dump_stats(GpuDevice *gpu)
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
           gpu_state.submitted, gpu_state.completed, gpu_state.failed,
           gpu_state.abandoned, gpu_state.dma_completed,
           gpu_state.generation, gpu_state.reset_count, gpu_state.last_error,
           read_seqno(gpu, GPGPU_REG_COMPLETED_SEQ_LO),
           gpu_state.irq_kernel_events, gpu_state.irq_dma_events,
           gpu_state.irq_error_events, plic_external_count(),
           plic_spurious_count());
    printk("GPU PERF commands=%lx fast=%lx rv32=%lx doorbells=%lx "
           "dma_h2d=%lx dma_d2h=%lx errors=%lx exec_ns=%lx "
           "mlp_fused=%lx vram_saved=%lx tlb_hit=%lx tlb_miss=%lx "
           "walk=%lx vm_fault=%lx\n",
           read_seqno(gpu, GPGPU_REG_PERF_COMMANDS_LO),
           read_seqno(gpu, GPGPU_REG_PERF_FAST_LO),
           read_seqno(gpu, GPGPU_REG_PERF_RV32_LO),
           read_seqno(gpu, GPGPU_REG_PERF_DOORBELLS_LO),
           read_seqno(gpu, GPGPU_REG_PERF_DMA_TO_VRAM_LO),
           read_seqno(gpu, GPGPU_REG_PERF_DMA_FROM_VRAM_LO),
           read_seqno(gpu, GPGPU_REG_PERF_ERRORS_LO),
           read_seqno(gpu, GPGPU_REG_PERF_EXEC_NS_LO),
           read_seqno(gpu, GPGPU_REG_PERF_MLP_FUSED_LO),
           read_seqno(gpu, GPGPU_REG_PERF_VRAM_SAVED_LO),
           read_seqno(gpu, GPGPU_REG_PERF_TLB_HIT_LO),
           read_seqno(gpu, GPGPU_REG_PERF_TLB_MISS_LO),
           read_seqno(gpu, GPGPU_REG_PERF_PAGE_WALK_LO),
           read_seqno(gpu, GPGPU_REG_PERF_VM_FAULT_LO));
    printk("GPU VM PERF ctx_inv=%lx range_inv=%lx\n",
           read_seqno(gpu, GPGPU_REG_PERF_TLB_CTX_INV_LO),
           read_seqno(gpu, GPGPU_REG_PERF_TLB_RANGE_INV_LO));
    printk("GPU WAIT PERF calls=%lx ticks=%lx blocked=%lx idle=%lx\n",
           gpu_state.wait_calls, gpu_state.wait_ticks,
           gpu_state.wait_block_calls, gpu_state.wait_idle_calls);
    printk("GPU WARP PERF workers=%d batches=%lx jobs=%lx simt_insn=%lx "
           "lane_insn=%lx worker_busy_ns=%lx max_parallel=%d\n",
           mmio_read32(control_base + GPGPU_REG_WARP_WORKERS),
           read_seqno(gpu, GPGPU_REG_PERF_WARP_BATCHES_LO),
           read_seqno(gpu, GPGPU_REG_PERF_WARP_JOBS_LO),
           read_seqno(gpu, GPGPU_REG_PERF_SIMT_INSNS_LO),
           read_seqno(gpu, GPGPU_REG_PERF_LANE_INSNS_LO),
           read_seqno(gpu, GPGPU_REG_PERF_WORKER_BUSY_NS_LO),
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
           read_seqno(gpu, GPGPU_REG_DISPATCH_SIM_CYCLES_LO),
           read_seqno(gpu, GPGPU_REG_SM_CYCLES_SUM_LO),
           read_seqno(gpu, GPGPU_REG_IDLE_CYCLES_SUM_LO),
           read_seqno(gpu, GPGPU_REG_SCOREBOARD_STALL_WARP_CYCLES_LO),
           read_seqno(gpu, GPGPU_REG_LOAD_ISSUES_LO),
           read_seqno(gpu, GPGPU_REG_LOAD_COMPLETIONS_LO),
           read_seqno(gpu, GPGPU_REG_WARP_SWITCHES_LO),
           read_seqno(gpu, GPGPU_REG_RESIDENT_WARPS_PEAK_LO),
           read_seqno(gpu, GPGPU_REG_PENDING_LOADS_PEAK_LO));
    printk("GPU FAST MAP hit=%lx miss=%lx invalidated=%lx entries=%d\n",
           read_seqno(gpu, GPGPU_REG_FAST_MAP_HIT_LO),
           read_seqno(gpu, GPGPU_REG_FAST_MAP_MISS_LO),
           read_seqno(gpu, GPGPU_REG_FAST_MAP_INVALIDATE_LO),
           mmio_read32(control_base + GPGPU_REG_FAST_MAP_ENTRIES));
    for (u32 op = 0; op < GPGPU_FAST_OP_COUNT; op++) {
        mmio_write32(control_base + GPGPU_REG_FAST_PERF_SELECT, op);
        mmio_acquire();
        printk("GPU FAST OP name=%s calls=%lx exec_ns=%lx vm_check_ns=%lx "
               "pool_wait_ns=%lx weight_bytes=%lx write_bytes=%lx\n",
               fast_op_names[op],
               read_seqno(gpu, GPGPU_REG_FAST_PERF_CALLS_LO),
               read_seqno(gpu, GPGPU_REG_FAST_PERF_EXEC_NS_LO),
               read_seqno(gpu, GPGPU_REG_FAST_PERF_VM_CHECK_NS_LO),
               read_seqno(gpu, GPGPU_REG_FAST_PERF_POOL_WAIT_NS_LO),
               read_seqno(gpu, GPGPU_REG_FAST_PERF_WEIGHT_BYTES_LO),
               read_seqno(gpu, GPGPU_REG_FAST_PERF_WRITE_BYTES_LO));
    }
}

void gpu_inject_hang_next(GpuDevice *gpu)
{
    mmio_write32(control_base + GPGPU_REG_FAULT_INJECT,
                 GPGPU_FAULT_HANG_NEXT);
    mmio_mb();
}

void gpu_irq_selftest(GpuDevice *gpu)
{
    if (!gpu_state.irq_kernel_events || !gpu_state.irq_dma_events ||
        gpu_state.irq_error_events || !plic_external_count() ||
        plic_spurious_count()) {
        panic("GPU PLIC IRQ selftest failed");
    }
    printk("GPU PLIC IRQ PASS kernel=%lx dma=%lx error=%lx plic=%lx "
           "spurious=%lx\n",
           gpu_state.irq_kernel_events, gpu_state.irq_dma_events,
           gpu_state.irq_error_events, plic_external_count(),
           plic_spurious_count());
}

void gpu_multidevice_reset_selftest(void)
{
    u32 before[GPU_MAX_DEVICES];

    if (gpu_pci_device_count != GPU_MAX_DEVICES) {
        return;
    }
    for (u32 ordinal = 0; ordinal < GPU_MAX_DEVICES; ordinal++) {
        before[ordinal] = gpu_reset_generation(&devices[ordinal]);
    }
    if (gpu_engine_recover(&devices[1]) != 0) {
        panic("GPU multi-device reset isolation failed");
    }
    for (u32 ordinal = 0; ordinal < GPU_MAX_DEVICES; ordinal++) {
        u32 expected = before[ordinal] + (ordinal == 1U ? 1U : 0U);

        if (gpu_reset_generation(&devices[ordinal]) != expected ||
            !(mmio_read32(gpu_pci_devices[ordinal]->bar[0].addr +
                          GPGPU_REG_GLOBAL_CTRL) & GPGPU_CTRL_ENABLE)) {
            panic("GPU multi-device reset isolation failed");
        }
    }
    printk("GPU MULTI RESET PASS target=1 devices=%d survivors=5\n",
           GPU_MAX_DEVICES);
}

void gpu_shared_irq_selftest(void)
{
    static u64 timestamps[GPU_MAX_DEVICES] __attribute__((aligned(8)));
    const u32 pairs[2][2] = { { 0, 4 }, { 1, 5 } };

    if (gpu_pci_device_count != GPU_MAX_DEVICES) {
        return;
    }
    for (u32 pair = 0; pair < 2; pair++) {
        GpuFence fences[2];
        u64 before[2];
        reg_t old_sstatus;
        u64 spins;

        if (gpu_pci_devices[pairs[pair][0]]->plic_irq !=
            gpu_pci_devices[pairs[pair][1]]->plic_irq) {
            panic("GPU shared IRQ route mismatch");
        }
        old_sstatus = r_sstatus();
        w_sstatus(old_sstatus & ~SSTATUS_SIE);
        for (u32 member = 0; member < 2; member++) {
            u32 ordinal = pairs[pair][member];
            GpuDevice *gpu = &devices[ordinal];
            GPGPUCommand command = { 0 };

            before[member] = gpu_state.irq_kernel_events;
            command.version = GPGPU_CMD_VERSION;
            command.opcode = GPGPU_CMD_EVENT_RECORD;
            command.kernel_addr = (u64)&timestamps[ordinal];
            command.flags = GPGPU_CMD_FLAG_VM;
            if (gpu_submit_batch(gpu, &command, 1, &fences[member]) != 0) {
                w_sstatus(old_sstatus);
                panic("GPU shared IRQ submit failed");
            }
        }
        for (spins = 0; spins < GPU_TIMEOUT_SPINS; spins++) {
            if (gpu_irq_pending(&devices[pairs[pair][0]]) &&
                gpu_irq_pending(&devices[pairs[pair][1]])) {
                break;
            }
        }
        w_sstatus(old_sstatus);
        if (spins == GPU_TIMEOUT_SPINS) {
            panic("GPU shared IRQ simultaneous pending failed");
        }
        for (u32 member = 0; member < 2; member++) {
            u32 ordinal = pairs[pair][member];
            GpuDevice *gpu = &devices[ordinal];

            if (gpu_wait_fence(gpu, &fences[member], GPU_TIMEOUT_SPINS) != 0 ||
                gpu_state.irq_kernel_events <= before[member]) {
                panic("GPU shared IRQ fanout failed");
            }
        }
    }
    printk("GPU SHARED IRQ PASS pairs=0/4,1/5 lines=15,16 ack=all\n");
}

#if RVOS_IOMMU_FIXTURE
#define IOMMU_FIXTURE_BYTES 32768U
extern char kernelend[];
static u8 iommu_fixture_vram[IOMMU_FIXTURE_BYTES];
static GPGPUCommand iommu_fixture_ib[2] __attribute__((aligned(64)));

static void iommu_fixture_idle(GpuDevice *gpu)
{
    reg_t flags = spin_lock_irqsave(&ring_submit_lock);

    if (gpu_dma_retire(gpu, GPGPU_ENGINE_COPY,
                       read_seqno(gpu, GPGPU_REG_COPY_COMPLETED_SEQ_LO),
                       false) ||
        gpu_dma_retire(gpu, GPGPU_ENGINE_COMPUTE,
                       read_seqno(gpu, GPGPU_REG_COMPLETED_SEQ_LO), false))
        panic("IOMMU fixture retirement failed");
    for (u32 engine = 0; engine < GPGPU_ENGINE_COUNT; engine++) {
        for (u32 slot = 0; slot < GPU_RING_ENTRIES; slot++) {
            GpuDmaBatch *batch = &gpu_state.dma_slots[engine][slot];
            if (batch->active || batch->count || batch->shadow.cpu_addr)
                panic("IOMMU fixture occupied DMA slot");
        }
    }
    for (u32 slot = 0; slot < GPU_RING_ENTRIES; slot++) {
        GpuDmaBatch *batch = &gpu_state.dma_staging[slot];
        if (batch->active || batch->count || batch->shadow.cpu_addr)
            panic("IOMMU fixture retained staging");
    }
    spin_unlock_irqrestore(&ring_submit_lock, flags);
}

static void iommu_fixture_baseline(GpuDevice *gpu,
                                   RvosIommuSnapshot baseline)
{
    RvosIommuSnapshot now;

    iommu_fixture_idle(gpu);
    now = rvos_iommu_snapshot(gpu_state.ordinal);
    if (now.occupied_pages != baseline.occupied_pages ||
        now.active_maps != baseline.active_maps)
        panic("IOMMU fixture mapping leak");
    if (rvos_iommu_drain_faults() != 0)
        panic("IOMMU fixture unexpected fault");
}

static void iommu_fixture_published_maps(GpuDevice *gpu, DmaBuffer *host,
                                         const GpuFence *fence, u32 host_pitch,
                                         bool from_vram, bool indirect)
{
    u64 span = (u64)2 * host_pitch + 64U;
    u32 pages = ((host->phys_addr & (RV_IOMMU_PAGE_SIZE - 1U)) +
                 span + RV_IOMMU_PAGE_SIZE - 1U) / RV_IOMMU_PAGE_SIZE;
    reg_t flags = spin_lock_irqsave(&ring_submit_lock);
    GpuDmaBatch *batch;
    RvosIommuMapping *host_map;
    RvosIommuMapping *ib_map;

    if (fence->engine >= GPGPU_ENGINE_COUNT)
        panic("IOMMU fixture invalid fence engine");
    batch = &gpu_state.dma_slots[fence->engine]
                                [fence->seqno % GPU_RING_ENTRIES];
    host_map = batch->maps[0];
    ib_map = indirect ? batch->maps[1] : NULL;

    /* This boot-time fixture runs before task/timer progress can reap a slot. */
    if (fence->device != gpu || !fence->seqno ||
        fence->engine != (indirect ? GPGPU_ENGINE_COMPUTE : GPGPU_ENGINE_COPY) ||
        fence->generation != gpu_state.generation || !batch->active ||
        batch->seqno != fence->seqno ||
        batch->generation != fence->generation ||
        batch->count != (indirect ? 2U : 1U) || !host_map ||
        !host_map->active || host_map->domain != gpu_state.ordinal ||
        host_map->physical != host->phys_addr || host_map->pages != pages ||
        host_map->write != from_vram ||
        host_map->iova < RV_IOMMU_IOVA_BASE ||
        host_map->iova == host_map->physical ||
        (host_map->iova & (RV_IOMMU_PAGE_SIZE - 1U)) !=
            (host->phys_addr & (RV_IOMMU_PAGE_SIZE - 1U)) ||
        (indirect && (!ib_map || !ib_map->active ||
                      !batch->shadow.cpu_addr ||
                      ib_map->domain != gpu_state.ordinal ||
                      ib_map->physical != batch->shadow.phys_addr ||
                      ib_map->pages != 1U || ib_map->write ||
                      ib_map->iova < RV_IOMMU_IOVA_BASE ||
                      ib_map->iova == ib_map->physical)))
        panic("IOMMU fixture published map metadata mismatch");
    spin_unlock_irqrestore(&ring_submit_lock, flags);
}

static void iommu_fixture_copy(GpuDevice *gpu, DmaBuffer *host,
                               u64 vram, u32 host_pitch, u32 vram_pitch,
                               bool from_vram, bool indirect,
                               RvosIommuSnapshot baseline)
{
    GPGPUCommand command = {0};
    GpuFence fence = {0};
    u8 *host_bytes = host->cpu_addr;

    memset(host_bytes, 0xa5, IOMMU_FIXTURE_BYTES);
    memset(iommu_fixture_vram, 0x5a, IOMMU_FIXTURE_BYTES);
    for (u32 row = 0; row < 3; row++) {
        for (u32 byte = 0; byte < 64; byte++) {
            u8 value = (u8)(0x30U + row * 37U + byte);
            if (from_vram)
                iommu_fixture_vram[row * vram_pitch + byte] = value;
            else
                host_bytes[row * host_pitch + byte] = value;
        }
    }
    gpu_upload(gpu, vram, iommu_fixture_vram, IOMMU_FIXTURE_BYTES);
    command.version = GPGPU_CMD_VERSION;
    command.opcode = GPGPU_CMD_DMA_2D;
    command.kernel_addr = host->phys_addr;
    command.kernel_args = vram;
    command.grid_dim[0] = 64;
    command.grid_dim[1] = 3;
    command.grid_dim[2] = host_pitch;
    command.block_dim[0] = vram_pitch;
    command.flags = GPGPU_CMD_FLAG_VM |
                    (from_vram ? GPGPU_CMD_FLAG_DMA_FROM_VRAM : 0);
    if (indirect) {
        iommu_fixture_ib[0] = command;
        if (gpu_submit_indirect(gpu, (u64)iommu_fixture_ib, 1, 0,
                                &fence))
            panic("IOMMU fixture IB submit failed");
    } else if (gpu_submit_batch(gpu, &command, 1, &fence)) {
        panic("IOMMU fixture Ring submit failed");
    }
    iommu_fixture_published_maps(gpu, host, &fence, host_pitch,
                                 from_vram, indirect);
    if (gpu_wait_fence(gpu, &fence, GPU_TIMEOUT_SPINS))
        panic("IOMMU fixture fence failed");
    gpu_download(gpu, iommu_fixture_vram, vram, IOMMU_FIXTURE_BYTES);
    for (u32 byte = 0; byte < IOMMU_FIXTURE_BYTES; byte++) {
        u32 row = byte / host_pitch;
        bool selected = row < 3 && byte % host_pitch < 64;
        u8 value = (u8)(0x30U + row * 37U + byte % host_pitch);
        if (host_bytes[byte] != (from_vram && selected ? value :
                                 (!from_vram && selected ? value : 0xa5)))
            panic("IOMMU fixture host byte/padding mismatch");
    }
    for (u32 byte = 0; byte < IOMMU_FIXTURE_BYTES; byte++) {
        u32 row = byte / vram_pitch;
        bool selected = row < 3 && byte % vram_pitch < 64;
        u8 value = (u8)(0x30U + row * 37U + byte % vram_pitch);
        if (iommu_fixture_vram[byte] != (selected ? value : 0x5a))
            panic("IOMMU fixture VRAM byte/padding mismatch");
    }
    iommu_fixture_baseline(gpu, baseline);
}

static void iommu_fixture_reject(GpuDevice *gpu, DmaBuffer *host,
                                 u64 vram, bool indirect,
                                 RvosIommuSnapshot baseline)
{
    GPGPUCommand commands[2] = {0};
    GpuFence fence;
    u8 fence_before[sizeof(fence)];
    u32 old_tail = ring_tail;
    u32 old_copy_tail = copy_ring_tail;
    u32 old_hw_tail = mmio_read32(control_base + GPGPU_REG_RING_TAIL);
    u32 old_hw_copy_tail = mmio_read32(control_base +
                                      GPGPU_REG_COPY_RING_TAIL);
    u64 old_next = next_seqno;
    u64 old_copy_next = copy_next_seqno;
    u64 old_done = read_seqno(gpu, GPGPU_REG_COMPLETED_SEQ_LO);
    u64 old_copy_done = read_seqno(gpu, GPGPU_REG_COPY_COMPLETED_SEQ_LO);

    memset(host->cpu_addr, 0xa5, IOMMU_FIXTURE_BYTES);
    memset(iommu_fixture_vram, 0x5a, IOMMU_FIXTURE_BYTES);
    gpu_upload(gpu, vram, iommu_fixture_vram, IOMMU_FIXTURE_BYTES);
    memset(&fence, 0x5c, sizeof(fence));
    memcpy(fence_before, &fence, sizeof(fence));

    commands[0].version = GPGPU_CMD_VERSION;
    commands[0].opcode = GPGPU_CMD_DMA_2D;
    commands[0].kernel_addr = host->phys_addr;
    commands[0].kernel_args = vram;
    commands[0].grid_dim[0] = 64;
    commands[0].grid_dim[1] = 3;
    commands[0].grid_dim[2] = 8192;
    commands[0].block_dim[0] = 128;
    commands[0].flags = GPGPU_CMD_FLAG_VM;
    commands[1] = commands[0];
    commands[1].grid_dim[1] = 2;
    commands[1].grid_dim[2] = 0xfffffff0U;
    commands[1].block_dim[0] = 64;
    if (indirect) {
        iommu_fixture_ib[0] = commands[0];
        iommu_fixture_ib[1] = commands[1];
        iommu_fixture_ib[1].opcode = 0xffU;
        if (gpu_submit_indirect(gpu, (u64)iommu_fixture_ib, 2, 0,
                                &fence) != -1)
            panic("IOMMU fixture malformed IB accepted");
    } else if (gpu_submit_batch(gpu, commands, 2, &fence) != -1) {
        panic("IOMMU fixture overflow batch accepted");
    }
    if (ring_tail != old_tail || copy_ring_tail != old_copy_tail ||
        mmio_read32(control_base + GPGPU_REG_RING_TAIL) != old_hw_tail ||
        mmio_read32(control_base + GPGPU_REG_COPY_RING_TAIL) !=
            old_hw_copy_tail || next_seqno != old_next ||
        copy_next_seqno != old_copy_next ||
        read_seqno(gpu, GPGPU_REG_COMPLETED_SEQ_LO) != old_done ||
        read_seqno(gpu, GPGPU_REG_COPY_COMPLETED_SEQ_LO) != old_copy_done)
        panic("IOMMU fixture prepublish state changed");
    for (u32 byte = 0; byte < sizeof(fence); byte++) {
        if (((u8 *)&fence)[byte] != fence_before[byte])
            panic("IOMMU fixture rejected fence changed");
    }
    gpu_download(gpu, iommu_fixture_vram, vram, IOMMU_FIXTURE_BYTES);
    for (u32 byte = 0; byte < IOMMU_FIXTURE_BYTES; byte++) {
        if (((u8 *)host->cpu_addr)[byte] != 0xa5U ||
            iommu_fixture_vram[byte] != 0x5aU)
            panic("IOMMU fixture reject canary changed");
    }
    iommu_fixture_baseline(gpu, baseline);
}

void gpu_iommu_dma_fixture(void)
{
    GpuDevice *gpu = gpu_device_get(0);
    DmaBuffer host;
    u64 vram;
    u64 highwater = 0;
    u32 fq_count;
    RvosIommuSnapshot baseline, warm;

    if (dma_alloc_pages(3, &host))
        panic("IOMMU fixture 32K allocation failed");
    vram = vram_alloc_ctrl_aligned(gpu, IOMMU_FIXTURE_BYTES, 64U);
    if (vram == VRAM_ALLOC_FAIL)
        panic("IOMMU fixture VRAM allocation failed");
    iommu_fixture_idle(gpu);
    if (rvos_iommu_drain_faults() != 0)
        panic("IOMMU fixture preexisting fault");
    baseline = rvos_iommu_snapshot(0);
    for (u32 shape = 0; shape < 2; shape++) {
        u32 host_pitch = shape ? 128 : 8192;
        u32 vram_pitch = shape ? 8192 : 128;
        for (u32 direction = 0; direction < 2; direction++) {
            for (u32 path = 0; path < 2; path++)
                iommu_fixture_copy(gpu, &host, vram, host_pitch,
                                   vram_pitch, direction, path, baseline);
        }
    }
    iommu_fixture_reject(gpu, &host, vram, false, baseline);
    iommu_fixture_reject(gpu, &host, vram, true, baseline);
    for (u32 cycle = 0; cycle < 32; cycle++) {
        iommu_fixture_copy(gpu, &host, vram, 8192, 128, false,
                           true, baseline);
        if ((cycle & 7U) == 7U) {
            if (gpu_engine_recover(gpu))
                panic("IOMMU fixture reset failed");
            iommu_fixture_baseline(gpu, baseline);
        }
        if (cycle == 7U) {
            warm = rvos_iommu_snapshot(0);
            highwater = frame_allocator_highwater();
        } else if (cycle > 7U &&
                   (rvos_iommu_snapshot(0).retained_leaf_pages !=
                        warm.retained_leaf_pages ||
                    frame_allocator_highwater() != highwater)) {
            panic("IOMMU fixture allocation plateau changed");
        }
    }
    if (vram_free_ctrl(gpu, vram, IOMMU_FIXTURE_BYTES))
        panic("IOMMU fixture VRAM free failed");
    dma_free_pages(&host);
    fq_count = rvos_iommu_drain_faults();
    if (fq_count != 0)
        panic("IOMMU fixture unexpected fault");
    printk("IOMMU DMA FIXTURE PASS paths=ring,ib directions=2 "
           "shapes=5pages,1page rollback=overflow,malformed "
           "replays=32 resets=4 fq_count=%d occupied=%d active=%d retained_l0=%d "
           "host_kib=32 kernelend=%lx phys_limit=%lx "
           "allocator_highwater=%lx alloc_budget_mib=8 headroom=%lx\n",
           fq_count, baseline.occupied_pages, baseline.active_maps,
           warm.retained_leaf_pages, (u64)kernelend, (u64)PHYSTOP,
           highwater, (u64)PHYSTOP - highwater);
}
#endif
