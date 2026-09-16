#include <rvos/os.h>
#include <rvos/gpgpu.h>
#include <rvos/plic.h>

void __attribute__((interrupt("supervisor"), aligned(4))) trap_from_kernel()
{
    reg_t scause = r_scause();
    reg_t cause_code = scause & 0xfff;

    if (!(scause & (1ULL << 63))) {
        panic("exception from kernel");
    }
    if (cause_code == 9) {
        plic_handle_external();
    } else if (cause_code == 5) {
        set_next_trigger();
        gpu_handle_timer_tick();
    } else {
        panic("unknown interrupt from kernel");
    }
}

void set_kernel_trap_entry()
{
    w_stvec((reg_t)trap_from_kernel);
}

void set_user_trap_entry()
{
    w_stvec((reg_t)TRAMPOLINE);
}

void trap_handler()
{
    extern u64 kernel_satp;
    set_kernel_trap_entry();
    TrapContext* cx = get_current_trap_cx();

    reg_t scause = r_scause();
    reg_t cause_code = scause & 0xfff;
    if (scause & 0x8000000000000000)
    {
        switch (cause_code)
        {
        case 5:
            set_next_trigger();
            gpu_handle_timer_tick();
            schedule();
            break;
        case 9:
            plic_handle_external();
            /* GPU IRQ completion changes its waiter from Blocked to Ready
             * and installs a wakeup hint.  Schedule before returning to the
             * interrupted idle task; otherwise that task can execute WFI
             * again and defer the completed GPU waiter until a later timer. */
            schedule();
            break;
        default:
            printk("undfined interrrupt scause:%x\n", scause);
            break;
        }
    }
    else
    {
        switch (cause_code)
        {
        case 8:
            cx->a0 = __SYSCALL(cx->a7, cx->a0, cx->a1, cx->a2);
            cx->sepc += 4;
            break;
        case 13:
        case 15:
            if (gpu_umd_managed_cpu_fault(r_stval(),
                                          cause_code == 15) != 0) {
                printk("USER MANAGED FAULT FAILED scause=%x sepc=%lx "
                       "stval=%lx\n", scause, cx->sepc, r_stval());
                panic("unhandled user page fault");
            }
            /* Keep sepc unchanged: Sv39 retries the original access after
             * Linux-HMM-style ownership transfer restores CPU PTEs. */
            break;
        default:
            printk("USER EXCEPTION scause=%x sepc=%lx stval=%lx "
                   "satp=%lx kernel_satp=%lx\n",
                   scause, cx->sepc, r_stval(), r_satp(), kernel_satp);
            panic("unhandled user exception");
        }
    }
    trap_return();
}

void trap_return()
{
    /* stvec is about to point at the user trampoline and satp will soon
     * switch to the user page table.  A timer interrupt in that window
     * would enter __alltraps before sscratch contains TRAPFRAME, corrupting
     * the trap stack.  sret restores SIE from the saved SPIE bit. */
    w_sstatus(r_sstatus() & ~SSTATUS_SIE);
    set_user_trap_entry();
    u64 trap_cx_ptr = TRAPFRAME;
    u64 user_satp = current_user_token();
    PageTable user_pt = {
        .root_ppn = { .value = user_satp & ((1ULL << 44) - 1) }
    };
    PageTableEntry *trampoline_pte = find_pte(
        &user_pt, floor_virts(virt_addr_from_size_t(TRAMPOLINE)));
    if (!trampoline_pte ||
        (trampoline_pte->bits & (PTE_V | PTE_X)) != (PTE_V | PTE_X)) {
        printk("TRAMPOLINE MAP FAIL satp=%lx pte=%lx\n", user_satp,
               trampoline_pte ? trampoline_pte->bits : 0);
        panic("user trampoline mapping invalid");
    }
    u64 restore_va = (u64)__restore - (u64)__alltraps + TRAMPOLINE;
    asm volatile (
            "fence.i\n\t"
            "mv a0, %0\n\t"
            "mv a1, %1\n\t"
            "jr %2\n\t"
            :
            : "r" (trap_cx_ptr),
              "r" (user_satp),
              "r" (restore_va)
            : "a0", "a1"
        );
}
