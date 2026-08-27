#ifndef RVOS_SPINLOCK_H
#define RVOS_SPINLOCK_H

#include <rvos/types.h>

/*
 * Small RVOS spinlock for KMD metadata and selector-based MMIO windows.
 * Acquiring the lock also masks S-mode interrupts on the local hart so an
 * interrupt handler cannot deadlock by taking the same lock recursively.
 */
typedef struct RvosSpinLock {
    volatile u32 locked;
} RvosSpinLock;

#define RVOS_SPINLOCK_INITIALIZER { 0 }

reg_t spin_lock_irqsave(RvosSpinLock *lock);
void spin_unlock_irqrestore(RvosSpinLock *lock, reg_t flags);

#endif
