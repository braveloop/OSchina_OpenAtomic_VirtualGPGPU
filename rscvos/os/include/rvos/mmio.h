#ifndef RVOS_MMIO_H
#define RVOS_MMIO_H

#include <rvos/types.h>

static inline u32 mmio_read32(u64 address)
{
    return *(volatile u32 *)address;
}

static inline void mmio_write32(u64 address, u32 value)
{
    *(volatile u32 *)address = value;
}

static inline void mmio_write64(u64 address, u64 value)
{
    *(volatile u64 *)address = value;
}

static inline void mmio_mb(void)
{
    asm volatile("fence iorw, iorw" ::: "memory");
}

/* Publish normal/VRAM writes before an MMIO doorbell. */
static inline void mmio_release(void)
{
    asm volatile("fence rw, ow" ::: "memory");
}

/* Do not consume device-written state before observing completion. */
static inline void mmio_acquire(void)
{
    asm volatile("fence ir, irw" ::: "memory");
}

#endif
