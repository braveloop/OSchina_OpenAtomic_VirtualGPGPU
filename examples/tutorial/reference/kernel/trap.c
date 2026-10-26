#include "task.h"
#include "trap.h"
#include "uapi.h"
#include "tu_contract.h"
#if TU_HAS_UNIT_20
#include "managed.h"
#endif
#if TU_HAS_UNIT_18
#include "stream.h"
#endif

extern u8 trampoline[];
extern void tu_irq_entry(void);
extern void tu_irq_trap(u64 cause);
extern u64 kernel_satp;

_Noreturn void tu_user_return(void)
{
    TuTask *task = tu_task_current();
    u64 restore;
    u64 user_satp;

    if (!task || !task->trap || task->state != TU_TASK_RUNNING)
        panic("tutorial return without current task");
    /* The trampoline may trap immediately after stvec changes.  Keep SIE
     * disabled until sret restores the Task's SPIE bit. */
    w_sstatus(r_sstatus() & ~SSTATUS_SIE);
    task->trap->sstatus &= ~(SSTATUS_SPP | SSTATUS_SIE | (1UL << 18));
    task->trap->sstatus |= SSTATUS_SPIE;
    task->trap->kernel_satp = kernel_satp;
    task->trap->kernel_sp = task->kernel_stack_top;
    task->trap->trap_handler = (u64)tu_user_trap;
    w_stvec(TRAMPOLINE + (u64)__alltraps - (u64)trampoline);
    restore = TRAMPOLINE + (u64)__restore - (u64)trampoline;
    user_satp = MAKE_SATP(task->user_table.root_ppn.value);
    /* a0 is the supervisor-only TRAPFRAME virtual address, not the
     * identity-mapped physical alias held in task->trap. */
    __asm__ volatile("fence.i\n\t"
                     "mv a0, %0\n\t"
                     "mv a1, %1\n\t"
                     "jr %2\n\t"
                     :: "r"((u64)TRAPFRAME), "r"(user_satp),
                        "r"(restore)
                     : "a0", "a1", "memory");
    __builtin_unreachable();
}

void tu_user_trap(void)
{
    TuTask *task = tu_task_current();
    TuTrapContext *trap;
    u64 cause = r_scause();

    /* From this point a supervisor IRQ must use the kernel IRQ entry, not
     * the user trampoline with a stale sscratch. */
    w_stvec((u64)tu_irq_entry);
    if (!task || !task->trap || task->state != TU_TASK_RUNNING)
        panic("tutorial trap without current task");
    trap = task->trap;
    if (cause == ((1ULL << 63) | 9U)
#if TU_HAS_UNIT_30
        || cause == ((1ULL << 63) | 5U)
#endif
        ) {
        tu_irq_trap(cause);
    } else if (cause == 8U) {
        u64 number = trap->x[17];

        trap->sepc += 4U;
        if (number == TU_UAPI_YIELD) {
            if (trap->x[10] || trap->x[11] || trap->x[12])
                trap->x[10] = (u64)TU_UAPI_INVALID;
            else {
                trap->x[10] = TU_UAPI_OK;
                tu_task_yield();
            }
        } else if (number == TU_UAPI_EXIT) {
            if (trap->x[11] || trap->x[12])
                tu_task_exit(-1);
            tu_task_exit((int)(TuS64)trap->x[10]);
        } else if (number == TU_UAPI_SYSCALL) {
#if TU_HAS_UNIT_45
            u64 operation = trap->x[10];
            u64 user_ra = trap->x[1];
            TuS64 result = tu_uapi_dispatch(task, operation,
                                            trap->x[11], trap->x[12]);

            trap->x[10] = (u64)result;
            if (result < 0) {
                tu_puts("TU UAPI NEGATIVE slot=");
                tu_print_dec(task->slot);
                tu_puts(" generation=");
                tu_print_dec(task->generation);
                tu_puts(" card=");
                tu_print_dec(task->selected_device);
                tu_puts(" operation=");
                tu_print_hex(operation);
                tu_puts(" status=");
                tu_print_hex((u64)result);
                tu_puts(" ra=");
                tu_print_hex(user_ra);
                tu_puts(" sepc=");
                tu_print_hex(trap->sepc);
                tu_puts("\n");
            }
#else
            trap->x[10] = (u64)tu_uapi_dispatch(task, trap->x[10],
                                                 trap->x[11], trap->x[12]);
#endif
        } else {
            trap->x[10] = (u64)TU_UAPI_NOT_SUPPORTED;
        }
    }
#if TU_HAS_UNIT_20
    else if (cause == 13U || cause == 15U) {
        if (tu_managed_cpu_fault(task, r_stval(), cause == 15U) !=
            TU_UAPI_OK)
            tu_task_exit(-1);
        /* Keep sepc unchanged so sret retries the faulting instruction. */
    }
#endif
    else {
        tu_puts("TU USER TRAP unexpected cause=");
        tu_print_hex(cause);
        tu_puts(" sepc=");
        tu_print_hex(trap->sepc);
        tu_puts(" stval=");
        tu_print_hex(r_stval());
        tu_puts("\n");
        tu_task_exit(-1);
    }
#if TU_HAS_UNIT_18
    /* Deferred work is progressed only on the safe S-mode return path. */
    if (tu_stream_progress() != TU_UAPI_OK)
        tu_task_exit(-1);
#endif
    tu_user_return();
}
