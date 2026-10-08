#include "task.h"

static u64 tu_kernel_stack_top[TU_TASK_CAPACITY];

#if TU_UNIT >= 21
int tu_task_wait_gpu_stream(TuTask *task, u64 handle, u64 tail)
{
    (void)task; (void)handle; (void)tail;
    return TU_UAPI_NOT_SUPPORTED;
}

#if TU_UNIT >= 22
int tu_task_wait_gpu_event(TuTask *task, TuEventSnapshot *snapshot)
{
    (void)task; (void)snapshot;
    return TU_UAPI_NOT_SUPPORTED;
}
#endif

u64 tu_task_gpu_wait_count(void)
{
    return 0; /* TODO: actual scheduler WAIT_GPU transitions. */
}

u64 tu_task_gpu_idle_wfi_count(void)
{
    return 0; /* TODO: actual idle WFI wakeups. */
}
#endif

#if TU_UNIT >= 18
int tu_task_current_can_push(const TuTask *task)
{
    (void)task;
    return TU_UAPI_NOT_SUPPORTED; /* TODO: bounded borrowed-handle stack. */
}

int tu_task_current_push(TuTask *task, u64 handle)
{
    (void)task; (void)handle;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_task_current_get(TuTask *task, u64 *handle)
{
    (void)task; (void)handle;
    return TU_UAPI_NOT_SUPPORTED;
}

void tu_task_current_remove_top(TuTask *task, u64 handle)
{
    (void)task; (void)handle;
}

int tu_task_current_set(TuTask *task, u64 handle)
{
    (void)task; (void)handle;
    return TU_UAPI_NOT_SUPPORTED;
}
#endif

void proc_mapstacks(PageTable *kernel_table)
{
    for (u32 slot = 0; slot < TU_TASK_CAPACITY; ++slot) {
        PhysPageNum frame = kalloc();
        u64 physical = phys_addr_from_phys_page_num(frame).value;
        u64 base = KSTACK(slot);

        if (!physical)
            panic("tutorial kernel stack allocation");
        PageTable_map(kernel_table, virt_addr_from_size_t(base + PAGE_SIZE),
                      phys_addr_from_size_t(physical), PAGE_SIZE,
                      PTE_R | PTE_W);
        tu_kernel_stack_top[slot] = base + 2U * PAGE_SIZE;
    }
}

/* Implement Task-owned PT pages, ELF preparation, scheduling and release
 * here.  The fixed kernel stacks above exist before kvminit finishes. */
int tu_run_user_unit(u32 unit)
{
    (void)unit;
    (void)tu_kernel_stack_top;
    return -1; /* TODO U30: select the real u30 ELF and run two Tasks. */
}

int tu_task_allocate_page(TuTask *task, TuTaskPageKind kind, u64 *physical)
{
    (void)task;
    (void)kind;
    (void)physical;
    return -1; /* TODO: own and ledger a physical page. */
}

int tu_task_map_page(TuTask *task, u64 virtual_address, u64 physical,
                     u8 permissions)
{
    (void)task;
    (void)virtual_address;
    (void)physical;
    (void)permissions;
    return -1; /* TODO: one validated 4 KiB Sv39 leaf. */
}

void tu_task_release(TuTask *task)
{
    (void)task; /* TODO: free each ledger page after the Task stops. */
}
