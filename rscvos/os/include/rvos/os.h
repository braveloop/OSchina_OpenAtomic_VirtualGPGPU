#ifndef RVOS_OS_H__
#define RVOS_OS_H__


#include <stdarg.h>
#include <rvos/types.h>
#include <rvos/address.h>
#include <rvos/assert.h>
#include <rvos/context.h>
#include <rvos/loader.h>
#include <rvos/memory.h>
#include <rvos/riscv.h>
#include <rvos/sbi.h>
#include <rvos/stack.h>
#include <rvos/stdio.h>
#include <rvos/string.h>
#include <rvos/syscall.h>
#include <rvos/task.h>

/* trap.c */
extern void trap_init();
extern void trap_handler();
extern void trap_return();
extern void set_kernel_trap_entry();
/* kerneltrap.S*/
extern void __alltraps(void);
extern void __restore(TrapContext *next);


/* switch.S */
extern void __switch(TaskContext *current_task_cx_ptr,TaskContext* next_task_cx_ptr );

/* timer.c */
#define TIMER_TIMEBASE_HZ 10000000ULL
#define TIMER_TICKS_PER_SEC 100ULL
void sbi_set_timer(uint64_t stime_value);
void timer_init();
void set_next_trigger();
extern uint64_t get_time_us();

#endif /* __OS_H__ */
