#ifndef RVOS_TUTORIAL_TASK_H
#define RVOS_TUTORIAL_TASK_H

#include <rvos/os.h>
#include "tu_uapi.h"

#define TU_TASK_CAPACITY       2U
#define TU_TASK_PAGE_LIMIT     128U
#define TU_USER_STACK_TOP      0x200000ULL
#if TU_HAS_UNIT_31
typedef struct TuEventSnapshot TuEventSnapshot;
#endif
#if TU_HAS_UNIT_27
#define TU_CURRENT_STACK_LIMIT 8U
#endif

typedef struct TuTrapContext {
    u64 x[32];
    u64 sstatus;
    u64 sepc;
    u64 kernel_satp;
    u64 kernel_sp;
    u64 trap_handler;
} TuTrapContext;

typedef struct TuTaskContext {
    u64 ra;
    u64 sp;
    u64 s[12];
} TuTaskContext;

typedef enum TuTaskState {
    TU_TASK_UNUSED,
    TU_TASK_READY,
    TU_TASK_RUNNING,
#if TU_HAS_UNIT_30
    TU_TASK_WAIT_GPU,
#endif
    TU_TASK_EXITED,
} TuTaskState;

typedef enum TuTaskPageKind {
    TU_PAGE_TABLE,
    TU_PAGE_USER,
    TU_PAGE_TRAP,
} TuTaskPageKind;

typedef struct TuTask {
    TuTaskContext switch_context;
    PageTable user_table;
    TuTrapContext *trap;
    DmaBuffer pages[TU_TASK_PAGE_LIMIT];
    u8 page_kind[TU_TASK_PAGE_LIMIT];
#if TU_HAS_UNIT_33
    u32 pin_refs[TU_TASK_PAGE_LIMIT];
#endif
    u32 page_count;
    u32 slot;
    u32 generation;
    TuTaskState state;
    int exit_status;
    u64 kernel_stack_top;
    u64 user_stack_top;
    u64 entry;
#if TU_HAS_UNIT_27
    u64 current_contexts[TU_CURRENT_STACK_LIMIT];
    u32 current_depth;
#endif
#if TU_HAS_UNIT_28
    u32 selected_device;
#endif
#if TU_HAS_UNIT_30
    u64 wait_handle;
    u64 wait_tail;
    u32 wait_kind;
    int wait_result;
#if TU_HAS_UNIT_31
    TuEventSnapshot *wait_snapshot;
#endif
#endif
} TuTask;

_Static_assert(sizeof(TuTrapContext) == 296 &&
               __builtin_offsetof(TuTrapContext, sstatus) == 256 &&
               __builtin_offsetof(TuTrapContext, sepc) == 264 &&
               __builtin_offsetof(TuTrapContext, kernel_satp) == 272 &&
               __builtin_offsetof(TuTrapContext, kernel_sp) == 280 &&
               __builtin_offsetof(TuTrapContext, trap_handler) == 288,
               "trampoline trap context ABI");
_Static_assert(sizeof(TuTaskContext) == 112 &&
               __builtin_offsetof(TuTaskContext, ra) == 0 &&
               __builtin_offsetof(TuTaskContext, sp) == 8 &&
               __builtin_offsetof(TuTaskContext, s) == 16,
               "switch context ABI");

TuTask *tu_task_current(void);
int tu_task_allocate_page(TuTask *task, TuTaskPageKind kind, u64 *physical);
int tu_task_map_page(TuTask *task, u64 virtual_address, u64 physical,
                     u8 permissions);
#if TU_HAS_UNIT_19
int tu_task_allocate_block(TuTask *task, u32 order, TuTaskPageKind kind,
                           DmaBuffer **buffer);
#endif
int tu_task_prepare(TuTask *task, u32 slot, const u8 *elf, size_t bytes);
void tu_task_release(TuTask *task);
#if TU_HAS_UNIT_27
int tu_task_current_can_push(const TuTask *task);
int tu_task_current_push(TuTask *task, u64 handle);
int tu_task_current_get(TuTask *task, u64 *handle);
void tu_task_current_remove_top(TuTask *task, u64 handle);
int tu_task_current_set(TuTask *task, u64 handle);
#endif
int tu_run_user_unit(u32 unit);
void tu_task_yield(void);
_Noreturn void tu_task_exit(int status);
#if TU_HAS_UNIT_30
int tu_task_wait_gpu_stream(TuTask *task, u64 handle, u64 tail);
#if TU_HAS_UNIT_31
int tu_task_wait_gpu_event(TuTask *task, TuEventSnapshot *snapshot);
#endif
u64 tu_task_gpu_wait_count(void);
u64 tu_task_gpu_idle_wfi_count(void);
#endif

#endif
