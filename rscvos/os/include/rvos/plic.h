#ifndef RVOS_PLIC_H
#define RVOS_PLIC_H

#include <rvos/types.h>

#define PLIC_PRIORITY_BASE   0x00000004UL
#define PLIC_ENABLE_BASE     0x00002000UL
#define PLIC_ENABLE_STRIDE   0x00000080UL
#define PLIC_CONTEXT_BASE    0x00200000UL
#define PLIC_CONTEXT_STRIDE  0x00001000UL

int plic_register_driver(u64 hartid);
int plic_register_irq(u32 irq, void (*handler)(void *), void *cookie);
void plic_unregister_irq(u32 irq, void (*handler)(void *), void *cookie);
int plic_enable_irq(u32 irq);
u32 plic_context_id(void);
u64 plic_irq_enable_address(u32 irq);
u64 plic_claim_address(void);
void plic_handle_external(void);
u64 plic_external_count(void);
u64 plic_spurious_count(void);

#endif
