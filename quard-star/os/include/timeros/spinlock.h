#ifndef TOS_SPINLOCK_H
#define TOS_SPINLOCK_H

#include <timeros/types.h>

/*
 * Small timeros spinlock for KMD metadata and selector-based MMIO windows.
 * Acquiring the lock also masks S-mode interrupts on the local hart so an
 * interrupt handler cannot deadlock by taking the same lock recursively.
 */
typedef struct TimerSpinLock {
    volatile u32 locked;
} TimerSpinLock;

#define TIMER_SPINLOCK_INITIALIZER { 0 }

reg_t spin_lock_irqsave(TimerSpinLock *lock);
void spin_unlock_irqrestore(TimerSpinLock *lock, reg_t flags);

#endif
