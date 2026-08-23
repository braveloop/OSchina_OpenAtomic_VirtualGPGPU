#ifndef TOS_PLIC_H
#define TOS_PLIC_H

#include <timeros/types.h>

#define PLIC_BASE            0x0c000000UL
#define PLIC_SIZE            0x00210000UL
#define PLIC_PRIORITY_BASE   0x00000004UL
#define PLIC_ENABLE_BASE     0x00002000UL
#define PLIC_ENABLE_STRIDE   0x00000080UL
#define PLIC_CONTEXT_BASE    0x00200000UL
#define PLIC_CONTEXT_STRIDE  0x00001000UL
#define PLIC_HART0_S_CONTEXT 1U

void plic_init(void);
void plic_handle_external(void);
u64 plic_external_count(void);
u64 plic_spurious_count(void);

#endif
