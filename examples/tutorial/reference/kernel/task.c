#include "task.h"
#include "user_loader.h"
#include "trap.h"
#include "tu_contract.h"
#if TU_HAS_UNIT_13
#include "context.h"
#endif
#if TU_HAS_UNIT_14
#include "bo.h"
#endif
#if TU_HAS_UNIT_15
#include "gpuva.h"
#endif
#if TU_HAS_UNIT_16
#include "gpu_vm.h"
#endif
#if TU_HAS_UNIT_26
#include "fence.h"
#endif
#if TU_HAS_UNIT_28
#include "primary.h"
#endif
#if TU_HAS_UNIT_29
#include "module.h"
#endif
#if TU_HAS_UNIT_18
#include "stream.h"
#endif
#if TU_HAS_UNIT_31
#include "event.h"
#endif
#if TU_HAS_UNIT_33
#include "pin.h"
#endif
#if TU_HAS_UNIT_17
#include "pool.h"
#endif
#if TU_HAS_UNIT_19
#include "managed.h"
#endif
#if TU_HAS_UNIT_38
#include "graph.h"
#endif

extern u64 kernel_satp;
extern void tu_irq_entry(void);
extern u8 tu_user_u12_start[], tu_user_u12_end[];
#if TU_HAS_UNIT_13
extern u8 tu_user_u13_start[], tu_user_u13_end[];
#endif
#if TU_HAS_UNIT_14
extern u8 tu_user_u14_start[], tu_user_u14_end[];
#endif
#if TU_HAS_UNIT_15
extern u8 tu_user_u15_start[], tu_user_u15_end[];
#endif
#if TU_HAS_UNIT_16
extern u8 tu_user_u16_start[], tu_user_u16_end[];
#endif
#if TU_HAS_UNIT_25
extern u8 tu_user_u25_start[], tu_user_u25_end[];
#endif
#if TU_HAS_UNIT_26
extern u8 tu_user_u26_start[], tu_user_u26_end[];
#endif
#if TU_HAS_UNIT_27
extern u8 tu_user_u27_start[], tu_user_u27_end[];
#endif
#if TU_HAS_UNIT_28
extern u8 tu_user_u28_start[], tu_user_u28_end[];
#endif
#if TU_HAS_UNIT_29
extern u8 tu_user_u29_start[], tu_user_u29_end[];
#endif
#if TU_HAS_UNIT_30
extern u8 tu_user_u30_start[], tu_user_u30_end[];
#endif
#if TU_HAS_UNIT_31
extern u8 tu_user_u31_start[], tu_user_u31_end[];
#endif
#if TU_HAS_UNIT_32
extern u8 tu_user_u32_start[], tu_user_u32_end[];
#endif
#if TU_HAS_UNIT_33
extern u8 tu_user_u33_start[], tu_user_u33_end[];
#endif
#if TU_HAS_UNIT_34
extern u8 tu_user_u34_start[], tu_user_u34_end[];
#endif
#if TU_HAS_UNIT_35
extern u8 tu_user_u35_start[], tu_user_u35_end[];
#endif
#if TU_HAS_UNIT_36
extern u8 tu_user_u36_start[], tu_user_u36_end[];
#endif
#if TU_HAS_UNIT_37
extern u8 tu_user_u37_start[], tu_user_u37_end[];
#endif
#if TU_HAS_U17_INTEGRATION
extern u8 tu_user_u17_start[], tu_user_u17_end[];
#endif
#if TU_HAS_U18_INTEGRATION
extern u8 tu_user_u18_start[], tu_user_u18_end[];
#endif
#if TU_HAS_UNIT_43
extern u8 tu_user_u43_start[], tu_user_u43_end[];
#endif
#if TU_HAS_UNIT_44
extern u8 tu_user_u44_start[], tu_user_u44_end[];
#endif
#if TU_HAS_UNIT_45
extern u8 tu_user_u45_start[], tu_user_u45_end[];
#endif
#if TU_HAS_UNIT_46
extern u8 tu_user_u46_start[], tu_user_u46_end[];
#endif
#if TU_HAS_UNIT_47
extern u8 tu_user_u47_start[], tu_user_u47_end[];
#endif
#if TU_HAS_UNIT_48
extern u8 tu_user_u48_start[], tu_user_u48_end[];
#endif
#if TU_HAS_UNIT_49
extern u8 tu_user_u49_start[], tu_user_u49_end[];
#endif
#if TU_HAS_UNIT_50
extern u8 tu_user_u50_start[], tu_user_u50_end[];
#endif
#if TU_HAS_UNIT_51
extern u8 tu_user_u51_start[], tu_user_u51_end[];
#endif
#if TU_HAS_UNIT_52
extern u8 tu_user_u52_start[], tu_user_u52_end[];
#endif
#if TU_HAS_UNIT_53
extern u8 tu_user_u53_start[], tu_user_u53_end[];
#endif
#if TU_HAS_UNIT_54
extern u8 tu_user_u54_start[], tu_user_u54_end[];
#endif
#if TU_HAS_UNIT_55
extern u8 tu_user_u55_start[], tu_user_u55_end[];
#if TU_HAS_UNIT_56
extern u8 tu_user_u56_start[], tu_user_u56_end[];
#endif
#if TU_HAS_UNIT_59
extern u8 tu_user_u59_start[], tu_user_u59_end[];
#endif
#if TU_HAS_UNIT_60
extern u8 tu_user_u60_start[], tu_user_u60_end[];
#endif
#endif

static TuTask tu_tasks[TU_TASK_CAPACITY];
static TuTaskContext tu_scheduler_context;
static TuTask *tu_running;
static u32 tu_slot_generation[TU_TASK_CAPACITY];
static u64 tu_kernel_stack_top[TU_TASK_CAPACITY];
static u32 tu_yield_count;

_Static_assert(sizeof(TuTaskContext) == sizeof(TaskContext),
               "assembly switch layout");

/* kvmmake calls this before the first Task exists.  The two stacks are
 * permanent kernel mappings; the intervening pages remain unmapped guards. */
void proc_mapstacks(PageTable *kernel_table)
{
    for (u32 slot = 0; slot < TU_TASK_CAPACITY; ++slot) {
        PhysPageNum frame = kalloc();
        u64 address = phys_addr_from_phys_page_num(frame).value;
        u64 base = KSTACK(slot);

        if (!address)
            panic("tutorial kernel stack allocation");
        PageTable_map(kernel_table, virt_addr_from_size_t(base + PAGE_SIZE),
                      phys_addr_from_size_t(address), PAGE_SIZE,
                      PTE_R | PTE_W);
        tu_kernel_stack_top[slot] = base + 2U * PAGE_SIZE;
    }
}

TuTask *tu_task_current(void)
{
    return tu_running;
}

#if TU_HAS_UNIT_27
static int tu_task_current_valid(TuTask *task, u64 handle)
{
#if TU_HAS_UNIT_28
    return tu_context_validate_identity(task, handle, NULL);
#else
    TuContext *context;
    int status = tu_context_acquire(task, handle, &context);

    if (status == TU_UAPI_OK)
        tu_context_put(context);
    return status;
#endif
}

int tu_task_current_can_push(const TuTask *task)
{
    if (!task)
        return TU_UAPI_INVALID;
    return task->current_depth < TU_CURRENT_STACK_LIMIT ?
           TU_UAPI_OK : TU_UAPI_NO_MEMORY;
}

int tu_task_current_push(TuTask *task, u64 handle)
{
    int status;

    if (!task || !handle)
        return TU_UAPI_INVALID;
    status = tu_task_current_valid(task, handle);
    if (status != TU_UAPI_OK)
        return status;
    status = tu_task_current_can_push(task);
    if (status != TU_UAPI_OK)
        return status;
    task->current_contexts[task->current_depth++] = handle;
    return TU_UAPI_OK;
}

int tu_task_current_get(TuTask *task, u64 *handle)
{
    int status;

    if (!task || !handle)
        return TU_UAPI_INVALID;
    if (!task->current_depth) {
        *handle = 0;
        return TU_UAPI_OK;
    }
    *handle = task->current_contexts[task->current_depth - 1U];
    status = tu_task_current_valid(task, *handle);
    if (status != TU_UAPI_OK)
        *handle = 0;
    return status;
}

void tu_task_current_remove_top(TuTask *task, u64 handle)
{
    if (!task || !task->current_depth ||
        task->current_contexts[task->current_depth - 1U] != handle)
        panic("tutorial current Context stack changed before commit");
    task->current_contexts[--task->current_depth] = 0;
}

int tu_task_current_set(TuTask *task, u64 handle)
{
    int status;

    if (!task)
        return TU_UAPI_INVALID;
    if (!handle) {
        if (task->current_depth)
            task->current_contexts[--task->current_depth] = 0;
        return TU_UAPI_OK;
    }
    status = tu_task_current_valid(task, handle);
    if (status != TU_UAPI_OK)
        return status;
    if (!task->current_depth)
        task->current_contexts[task->current_depth++] = handle;
    else
        task->current_contexts[task->current_depth - 1U] = handle;
    return TU_UAPI_OK;
}
#endif

int tu_task_allocate_page(TuTask *task, TuTaskPageKind kind, u64 *physical)
{
    DmaBuffer *page;

    if (!task || !physical || task->page_count >= TU_TASK_PAGE_LIMIT)
        return -1;
    page = &task->pages[task->page_count];
    if (dma_alloc_pages(0, page) != 0)
        return -1;
    task->page_kind[task->page_count++] = (u8)kind;
    *physical = page->phys_addr;
    return 0;
}

#if TU_HAS_UNIT_19
int tu_task_allocate_block(TuTask *task, u32 order, TuTaskPageKind kind,
                           DmaBuffer **buffer)
{
    DmaBuffer *allocation;

    if (!task || !buffer || order > 4U ||
        task->page_count >= TU_TASK_PAGE_LIMIT)
        return -1;
    allocation = &task->pages[task->page_count];
    if (dma_alloc_pages(order, allocation) != 0)
        return -1;
    task->page_kind[task->page_count++] = (u8)kind;
    *buffer = allocation;
    return 0;
}
#endif

int tu_task_map_page(TuTask *task, u64 virtual_address, u64 physical,
                     u8 permissions)
{
    u64 table_address;
    u64 allowed = PTE_U | PTE_R | PTE_W | PTE_X;

    if (!task || !task->user_table.root_ppn.value ||
        virtual_address >= MAXVA ||
        ((virtual_address | physical) & (PAGE_SIZE - 1U)) ||
        physical < KERNBASE || physical > PHYSTOP - PAGE_SIZE ||
        (permissions & ~allowed) ||
        !(permissions & (PTE_R | PTE_X)) ||
        ((permissions & PTE_W) &&
         (!(permissions & PTE_R) || (permissions & PTE_X))))
        return -1;
    table_address = task->user_table.root_ppn.value << PAGE_SIZE_BITS;
    for (u32 level = 2U; level > 0U; --level) {
        PageTableEntry *table = (PageTableEntry *)table_address;
        u32 index = (virtual_address >> (12U + 9U * level)) & 0x1ffU;
        PageTableEntry *entry = &table[index];

        if (!(entry->bits & PTE_V)) {
            u64 child;

            if (tu_task_allocate_page(task, TU_PAGE_TABLE, &child) != 0)
                return -1;
            entry->bits = ((child >> PAGE_SIZE_BITS) << 10) | PTE_V;
        } else if (entry->bits & (PTE_R | PTE_W | PTE_X)) {
            /* This Task owns only 4 KiB leaves, never a superpage. */
            return -1;
        }
        table_address = (entry->bits >> 10) << PAGE_SIZE_BITS;
    }
    PageTableEntry *leaf = &((PageTableEntry *)table_address)
                           [(virtual_address >> 12U) & 0x1ffU];

    if (leaf->bits & PTE_V)
        return -1;
    leaf->bits = ((physical >> PAGE_SIZE_BITS) << 10) |
                 permissions | PTE_V;
    return 0;
}

void tu_task_release(TuTask *task)
{
    if (!task)
        return;
#if TU_HAS_UNIT_18
    /* Cancel queued controls, then require all peer jobs and refs quiet. */
    if (tu_stream_cancel_owner(task) != TU_UAPI_OK)
        panic("tutorial Stream exit cancellation failed");
    for (u32 slot = 0; slot < TU_TASK_CAPACITY; ++slot)
        if (!tu_stream_owner_quiet(&tu_tasks[slot]))
            panic("tutorial peer Stream cleanup not quiet");
#endif
#if TU_HAS_UNIT_29
    if (tu_bo_owner_preflight(task) != TU_UAPI_OK)
        panic("tutorial private DMA remains unquiet");
#endif
#if TU_HAS_UNIT_27
    /* Borrowed handles do not replace the real per-object owner teardown. */
    while (task->current_depth)
        task->current_contexts[--task->current_depth] = 0;
#endif
#if TU_HAS_UNIT_26
    if (tu_gpu_vm_async_cancel_owner(task) != TU_UAPI_OK)
        panic("tutorial async bind cleanup not quiet");
#if TU_HAS_UNIT_38
    if (tu_graph_drop_owner(task) != TU_UAPI_OK)
        panic("tutorial Graph cleanup not quiet");
#endif
#if TU_HAS_UNIT_31
    if (tu_event_drop_owner(task) != TU_UAPI_OK)
        panic("tutorial Event cleanup not quiet");
#endif
#if TU_HAS_UNIT_33
    if (tu_pin_drop_owner(task) != TU_UAPI_OK)
        panic("tutorial host pin cleanup not quiet");
#endif
#if TU_HAS_UNIT_29
    if (tu_module_drop_owner(task) != TU_UAPI_OK)
        panic("tutorial Module cleanup not quiet");
#endif
    if (tu_fence_drop_owner(task) != TU_UAPI_OK)
        panic("tutorial fence cleanup not quiet");
#endif
#if TU_HAS_UNIT_18
    if (tu_stream_drop_owner(task) != TU_UAPI_OK)
        panic("tutorial Stream cleanup not quiet");
#endif
#if TU_HAS_UNIT_17
    if (tu_pool_drop_owner(task) != TU_UAPI_OK)
        panic("tutorial Pool cleanup not quiet");
#endif
#if TU_HAS_UNIT_19
    if (tu_managed_drop_owner(task) != TU_UAPI_OK)
        panic("tutorial Managed cleanup not quiet");
#endif
#if TU_HAS_UNIT_16
    if (tu_gpu_vm_drop_owner(task) != TU_UAPI_OK)
        panic("tutorial GPUVM owner cleanup not quiet");
#endif
#if TU_HAS_UNIT_15
    if (tu_gpuva_drop_owner(task) != TU_UAPI_OK)
        panic("tutorial GPUVA owner cleanup still referenced");
#endif
#if TU_HAS_UNIT_14
    if (tu_bo_drop_owner(task) != TU_UAPI_OK)
        panic("tutorial BO owner cleanup not quiet");
#endif
#if TU_HAS_UNIT_13
    tu_context_drop_owner(task);
#endif
#if TU_HAS_UNIT_28
    tu_primary_drop_owner(task);
#endif
#if TU_HAS_UNIT_33
    for (u32 i = 0; i < TU_TASK_PAGE_LIMIT; ++i)
        if (task->pin_refs[i])
            panic("tutorial Task page remains pinned");
#endif
    while (task->page_count)
        dma_free_pages(&task->pages[--task->page_count]);
    task->user_table.root_ppn.value = 0;
    task->trap = NULL;
    task->state = TU_TASK_UNUSED;
}

static _Noreturn void tu_task_entry(void)
{
    tu_user_return();
    __builtin_unreachable();
}

int tu_task_prepare(TuTask *task, u32 slot, const u8 *elf, size_t bytes)
{
    u64 root;
    u64 user_status;

    if (!task || slot >= TU_TASK_CAPACITY ||
        !tu_kernel_stack_top[slot] ||
        tu_slot_generation[slot] == ~0U)
        return -1;
    memset(task, 0, sizeof(*task));
    task->slot = slot;
    task->generation = ++tu_slot_generation[slot];
    task->kernel_stack_top = tu_kernel_stack_top[slot];
    if (tu_task_allocate_page(task, TU_PAGE_TABLE, &root) != 0)
        goto fail;
    task->user_table.root_ppn.value = root >> PAGE_SIZE_BITS;
    if (tu_user_load_elf(task, elf, bytes) != 0)
        goto fail;
    user_status = r_sstatus();
    user_status &= ~(SSTATUS_SPP | SSTATUS_SIE | (1UL << 18));
    user_status |= SSTATUS_SPIE;
    task->trap->x[2] = task->user_stack_top;
    task->trap->x[10] = slot;
    task->trap->sstatus = user_status;
    task->trap->sepc = task->entry;
    task->trap->kernel_satp = kernel_satp;
    task->trap->kernel_sp = task->kernel_stack_top;
    task->trap->trap_handler = (u64)tu_user_trap;
    task->switch_context.ra = (u64)tu_task_entry;
    task->switch_context.sp = task->kernel_stack_top;
    task->state = TU_TASK_READY;
    return 0;
fail:
    tu_task_release(task);
    return -1;
}

void tu_task_yield(void)
{
    TuTask *task = tu_running;

    if (!task || task->state != TU_TASK_RUNNING)
        panic("tutorial yield outside running task");
    ++tu_yield_count;
    task->state = TU_TASK_READY;
    tu_running = NULL;
    __switch((TaskContext *)&task->switch_context,
             (TaskContext *)&tu_scheduler_context);
    tu_running = task;
    task->state = TU_TASK_RUNNING;
}

_Noreturn void tu_task_exit(int status)
{
    TuTask *task = tu_running;

    if (!task || task->state != TU_TASK_RUNNING)
        panic("tutorial exit outside running task");
    task->exit_status = status;
    task->state = TU_TASK_EXITED;
    tu_running = NULL;
    __switch((TaskContext *)&task->switch_context,
             (TaskContext *)&tu_scheduler_context);
    panic("resumed exited tutorial task");
    __builtin_unreachable();
}

#if TU_HAS_UNIT_30
#define TU_WAIT_STREAM 1U
#if TU_HAS_UNIT_31
#define TU_WAIT_EVENT 2U
#endif
static u64 tu_gpu_wait_count;
static u64 tu_gpu_idle_wfi_count;

u64 tu_task_gpu_wait_count(void)
{
    return tu_gpu_wait_count;
}

u64 tu_task_gpu_idle_wfi_count(void)
{
    return tu_gpu_idle_wfi_count;
}

static int tu_task_wait_result(TuTask *task)
{
    if (task->wait_kind == TU_WAIT_STREAM)
        return tu_stream_wait_result(task, task->wait_handle,
                                      task->wait_tail);
#if TU_HAS_UNIT_31
    if (task->wait_kind == TU_WAIT_EVENT)
        return tu_event_wait_result(task->wait_snapshot);
#endif
    return TU_UAPI_EXECUTION;
}

static int tu_task_wait_gpu(TuTask *task, u32 kind, u64 handle, u64 tail
#if TU_HAS_UNIT_31
                            , TuEventSnapshot *snapshot
#endif
                            )
{
    int status;

    if (!task || task != tu_running || task->state != TU_TASK_RUNNING)
        return TU_UAPI_EXECUTION;
    w_sstatus(r_sstatus() & ~SSTATUS_SIE);
    if (tu_fence_progress() != TU_UAPI_OK ||
        tu_stream_progress() != TU_UAPI_OK)
        return TU_UAPI_EXECUTION;
    task->wait_kind = kind;
    task->wait_handle = handle;
    task->wait_tail = tail;
#if TU_HAS_UNIT_31
    task->wait_snapshot = snapshot;
#endif
    status = tu_task_wait_result(task);
    if (status != TU_UAPI_NOT_READY) {
        task->wait_kind = 0;
#if TU_HAS_UNIT_31
        task->wait_snapshot = NULL;
#endif
        return status;
    }
    task->state = TU_TASK_WAIT_GPU;
    ++tu_gpu_wait_count;
    tu_running = NULL;
    __switch((TaskContext *)&task->switch_context,
             (TaskContext *)&tu_scheduler_context);
    tu_running = task;
    task->wait_kind = 0;
#if TU_HAS_UNIT_31
    task->wait_snapshot = NULL;
#endif
    return task->wait_result;
}

int tu_task_wait_gpu_stream(TuTask *task, u64 handle, u64 tail)
{
    return tu_task_wait_gpu(task, TU_WAIT_STREAM, handle, tail
#if TU_HAS_UNIT_31
                            , NULL
#endif
                            );
}

#if TU_HAS_UNIT_31
int tu_task_wait_gpu_event(TuTask *task, TuEventSnapshot *snapshot)
{
    if (!snapshot)
        return TU_UAPI_INVALID;
    return tu_task_wait_gpu(task, TU_WAIT_EVENT, 0, 0, snapshot);
}
#endif

static int tu_run_user_unit30(u32 unit, u32 *exited)
{
    bool counted[TU_TASK_CAPACITY] = {false};
    u64 previous_sie = r_sie();
    u64 start = r_mtime();
    u64 deadline = start + TIMER_TIMEBASE_HZ * 30ULL;
    int result = 0;

    tu_gpu_wait_count = 0;
    tu_gpu_idle_wfi_count = 0;
    w_sie(previous_sie | SIE_SEIE | SIE_STIE);
    while (*exited < TU_TASK_CAPACITY) {
        bool runnable = false;

        w_sstatus(r_sstatus() & ~SSTATUS_SIE);
        if (r_mtime() - start >= TIMER_TIMEBASE_HZ * 30ULL) {
            result = -1;
            break;
        }
        if (tu_fence_progress() != TU_UAPI_OK ||
            tu_stream_progress() != TU_UAPI_OK)
            result = -1;
        for (u32 slot = 0; slot < TU_TASK_CAPACITY; ++slot) {
            TuTask *task = &tu_tasks[slot];

            if (task->state == TU_TASK_WAIT_GPU) {
                int status = tu_task_wait_result(task);

                if (status != TU_UAPI_NOT_READY) {
                    task->wait_result = status;
                    task->state = TU_TASK_READY;
                }
            }
            if (task->state == TU_TASK_EXITED && !counted[slot] &&
                tu_stream_owner_quiet(task)) {
                if (task->exit_status)
                    result = -1;
                counted[slot] = true;
                ++*exited;
            }
        }
        for (u32 slot = 0; slot < TU_TASK_CAPACITY; ++slot) {
            TuTask *task = &tu_tasks[slot];

            if (task->state != TU_TASK_READY)
                continue;
            runnable = true;
            task->state = TU_TASK_RUNNING;
            tu_running = task;
            __switch((TaskContext *)&tu_scheduler_context,
                     (TaskContext *)&task->switch_context);
            tu_running = NULL;
            if (task->state == TU_TASK_EXITED) {
                if (tu_stream_cancel_owner(task) != TU_UAPI_OK ||
                    tu_gpu_vm_async_cancel_owner(task) != TU_UAPI_OK)
                    result = -1;
                if (task->exit_status) {
                    tu_puts("TU USER EXIT FAIL unit=");
                    tu_print_dec(unit);
                    tu_puts(" slot=");
                    tu_print_dec(slot);
                    tu_puts(" exit_status=");
                    tu_print_dec(task->exit_status);
                    tu_puts("\n");
                }
            }
        }
        if (runnable || *exited == TU_TASK_CAPACITY)
            continue;
        u64 now = r_mtime();
        u64 wake = now + TIMER_TIMEBASE_HZ / 1000ULL;

        if (wake > deadline)
            wake = deadline;
        sbi_set_timer(wake);
        /* SIE stays clear across the check and WFI; local STIE/SEIE wake it. */
        ++tu_gpu_idle_wfi_count;
        __asm__ volatile("wfi" ::: "memory");
        w_sstatus(r_sstatus() | SSTATUS_SIE);
        __asm__ volatile("nop" ::: "memory");
        w_sstatus(r_sstatus() & ~SSTATUS_SIE);
    }
    sbi_set_timer(~0ULL);
    w_sie(previous_sie);
    return result;
}
#endif

int tu_run_user_unit(u32 unit)
{
    const u8 *start, *end;
    u32 exited = 0;
    u32 turns = 0;
    int result = 0;
    u64 saved_sie = r_sstatus() & SSTATUS_SIE;

    if (unit == 12U) {
        start = tu_user_u12_start;
        end = tu_user_u12_end;
    }
#if TU_HAS_UNIT_13
    else if (unit == 13U) {
        start = tu_user_u13_start;
        end = tu_user_u13_end;
    }
#endif
#if TU_HAS_UNIT_14
    else if (unit == 14U) {
        start = tu_user_u14_start;
        end = tu_user_u14_end;
    }
#endif
#if TU_HAS_UNIT_15
    else if (unit == 15U) {
        start = tu_user_u15_start;
        end = tu_user_u15_end;
    }
#endif
#if TU_HAS_UNIT_16
    else if (unit == 16U) {
        start = tu_user_u16_start;
        end = tu_user_u16_end;
    }
#endif
#if TU_HAS_UNIT_25
    else if (unit == 25U) {
        start = tu_user_u25_start;
        end = tu_user_u25_end;
    }
#endif
#if TU_HAS_UNIT_26
    else if (unit == 26U) {
        start = tu_user_u26_start;
        end = tu_user_u26_end;
    }
#endif
#if TU_HAS_UNIT_27
    else if (unit == 27U) {
        start = tu_user_u27_start;
        end = tu_user_u27_end;
    }
#endif
#if TU_HAS_UNIT_28
    else if (unit == 28U) {
        start = tu_user_u28_start;
        end = tu_user_u28_end;
    }
#endif
#if TU_HAS_UNIT_29
    else if (unit == 29U) {
        start = tu_user_u29_start;
        end = tu_user_u29_end;
    }
#endif
#if TU_HAS_UNIT_30
    else if (unit == 30U) {
        start = tu_user_u30_start;
        end = tu_user_u30_end;
    }
#endif
#if TU_HAS_UNIT_31
    else if (unit == 31U) {
        start = tu_user_u31_start;
        end = tu_user_u31_end;
    }
#endif
#if TU_HAS_UNIT_32
    else if (unit == 32U) {
        start = tu_user_u32_start;
        end = tu_user_u32_end;
    }
#endif
#if TU_HAS_UNIT_33
    else if (unit == 33U) {
        start = tu_user_u33_start;
        end = tu_user_u33_end;
    }
#endif
#if TU_HAS_UNIT_34
    else if (unit == 34U) {
        start = tu_user_u34_start;
        end = tu_user_u34_end;
    }
#endif
#if TU_HAS_UNIT_35
    else if (unit == 35U) {
        start = tu_user_u35_start;
        end = tu_user_u35_end;
    }
#endif
#if TU_HAS_UNIT_36
    else if (unit == 36U) {
        start = tu_user_u36_start;
        end = tu_user_u36_end;
    }
#endif
#if TU_HAS_UNIT_37
    else if (unit == 37U) {
        start = tu_user_u37_start;
        end = tu_user_u37_end;
    }
#endif
#if TU_HAS_U17_INTEGRATION
    else if (unit == 17U) {
        start = tu_user_u17_start;
        end = tu_user_u17_end;
    }
#endif
#if TU_HAS_U18_INTEGRATION
    else if (unit == 18U) {
        start = tu_user_u18_start;
        end = tu_user_u18_end;
    }
#endif
#if TU_HAS_UNIT_43
    else if (unit == 43U) {
        start = tu_user_u43_start;
        end = tu_user_u43_end;
    }
#endif
#if TU_HAS_UNIT_44
    else if (unit == 44U) {
        start = tu_user_u44_start;
        end = tu_user_u44_end;
    }
#endif
#if TU_HAS_UNIT_45
    else if (unit == 45U) {
        start = tu_user_u45_start;
        end = tu_user_u45_end;
    }
#endif
#if TU_HAS_UNIT_46
    else if (unit == 46U) {
        start = tu_user_u46_start;
        end = tu_user_u46_end;
    }
#endif
#if TU_HAS_UNIT_47
    else if (unit == 47U) {
        start = tu_user_u47_start;
        end = tu_user_u47_end;
    }
#endif
#if TU_HAS_UNIT_48
    else if (unit == 48U) {
        start = tu_user_u48_start;
        end = tu_user_u48_end;
    }
#endif
#if TU_HAS_UNIT_49
    else if (unit == 49U) {
        start = tu_user_u49_start;
        end = tu_user_u49_end;
    }
#endif
#if TU_HAS_UNIT_50
    else if (unit == 50U) {
        start = tu_user_u50_start;
        end = tu_user_u50_end;
    }
#endif
#if TU_HAS_UNIT_51
    else if (unit == 51U) {
        start = tu_user_u51_start;
        end = tu_user_u51_end;
    }
#endif
#if TU_HAS_UNIT_52
    else if (unit == 52U) {
        start = tu_user_u52_start;
        end = tu_user_u52_end;
    }
#endif
#if TU_HAS_UNIT_53
    else if (unit == 53U) {
        start = tu_user_u53_start;
        end = tu_user_u53_end;
    }
#endif
#if TU_HAS_UNIT_54
    else if (unit == 54U) {
        start = tu_user_u54_start;
        end = tu_user_u54_end;
    }
#endif
#if TU_HAS_UNIT_55
    else if (unit == 55U) {
        start = tu_user_u55_start;
        end = tu_user_u55_end;
    }
#endif
#if TU_HAS_UNIT_56
    else if (unit == 56U) {
        start = tu_user_u56_start;
        end = tu_user_u56_end;
    }
#endif
#if TU_HAS_UNIT_59
    else if (unit == 59U) {
        start = tu_user_u59_start;
        end = tu_user_u59_end;
    }
#endif
#if TU_HAS_UNIT_60
    else if (unit == 60U) {
        start = tu_user_u60_start;
        end = tu_user_u60_end;
    }
#endif
    else {
        return -1;
    }
    if (end <= start)
        return -1;
    tu_yield_count = 0;
    for (u32 slot = 0; slot < TU_TASK_CAPACITY; ++slot) {
        if (tu_task_prepare(&tu_tasks[slot], slot, start,
                            (size_t)(end - start)) != 0) {
#if TU_HAS_UNIT_35
            tu_puts("TU USER PREPARE FAIL unit=");
            tu_print_dec(unit);
            tu_puts(" slot=");
            tu_print_dec(slot);
            tu_puts(" pages=");
            tu_print_dec(tu_tasks[slot].page_count);
            tu_puts("\n");
#endif
            result = -1;
            goto cleanup;
        }
    }
#if TU_HAS_UNIT_30
    if (unit >= 30U
#if TU_HAS_U17_INTEGRATION
        || unit == 17U
#endif
#if TU_HAS_U18_INTEGRATION
        || unit == 18U
#endif
        ) {
        result = tu_run_user_unit30(unit, &exited);
    } else
#endif
    while (exited < TU_TASK_CAPACITY && turns++ < 64U) {
        for (u32 slot = 0; slot < TU_TASK_CAPACITY; ++slot) {
            TuTask *task = &tu_tasks[slot];

            if (task->state != TU_TASK_READY)
                continue;
            task->state = TU_TASK_RUNNING;
            tu_running = task;
            __switch((TaskContext *)&tu_scheduler_context,
                     (TaskContext *)&task->switch_context);
            tu_running = NULL;
#if TU_HAS_UNIT_26
            if (task->state == TU_TASK_EXITED &&
                tu_gpu_vm_async_cancel_owner(task) != TU_UAPI_OK)
                result = -1;
            if (tu_fence_progress() != TU_UAPI_OK)
                result = -1;
#endif
            if (task->state == TU_TASK_EXITED) {
                if (task->exit_status) {
                    tu_puts("TU USER EXIT FAIL unit=");
                    tu_print_dec(unit);
                    tu_puts(" slot=");
                    tu_print_dec(slot);
                    tu_puts(" exit_status=");
                    tu_print_dec(task->exit_status);
                    tu_puts("\n");
                    result = -1;
                }
                ++exited;
            }
        }
    }
    {
        int scheduler_result = result;
        bool final_gate_failed = (exited != TU_TASK_CAPACITY ||
                                  tu_yield_count < TU_TASK_CAPACITY);

        if (final_gate_failed)
            result = -1;
#if TU_HAS_UNIT_35
        if (final_gate_failed || scheduler_result != 0) {
            tu_puts("TU USER UNIT DIAG unit=");
            tu_print_dec(unit);
            tu_puts(" exited=");
            tu_print_dec(exited);
            tu_puts(" yields=");
            tu_print_dec(tu_yield_count);
            tu_puts(" scheduler=");
            tu_print_hex((u64)(u32)scheduler_result);
            for (u32 slot = 0; slot < TU_TASK_CAPACITY; ++slot) {
                tu_puts(" slot=");
                tu_print_dec(slot);
                tu_puts(" state=");
                tu_print_dec(tu_tasks[slot].state);
                tu_puts(" exit=");
                tu_print_hex((u64)(u32)tu_tasks[slot].exit_status);
            }
            tu_puts("\n");
        }
#endif
    }
cleanup:
    /* No Task is running: only now may its user PT, trap and stack data go. */
    for (u32 slot = 0; slot < TU_TASK_CAPACITY; ++slot)
        tu_task_release(&tu_tasks[slot]);
    w_sstatus(r_sstatus() & ~SSTATUS_SIE);
    w_stvec((u64)tu_irq_entry);
    if (saved_sie)
        w_sstatus(r_sstatus() | SSTATUS_SIE);
    return result;
}
