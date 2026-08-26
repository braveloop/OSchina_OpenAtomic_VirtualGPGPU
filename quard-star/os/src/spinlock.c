#include <timeros/riscv.h>
#include <timeros/spinlock.h>

reg_t spin_lock_irqsave(TimerSpinLock *lock)
{
    reg_t flags = r_sstatus();

    w_sstatus(flags & ~SSTATUS_SIE);
    while (__atomic_exchange_n(&lock->locked, 1, __ATOMIC_ACQUIRE)) {
        while (__atomic_load_n(&lock->locked, __ATOMIC_RELAXED)) {
            asm volatile("nop");
        }
    }
    return flags;
}

void spin_unlock_irqrestore(TimerSpinLock *lock, reg_t flags)
{
    __atomic_store_n(&lock->locked, 0, __ATOMIC_RELEASE);
    if (flags & SSTATUS_SIE) {
        w_sstatus(r_sstatus() | SSTATUS_SIE);
    }
}
