#ifndef RVOS_TASK_H__
#define RVOS_TASK_H__

#include <rvos/os.h>
#include <rvos/gpgpu_uapi.h>
typedef enum TaskState
{
	UnInit, // 未初始化
    Ready, // 准备运行
    Running, // 正在运行
    Blocked, // 等待设备或内核事件
    Exited, // 已退出
}TaskState;

typedef struct TaskControlBlock
{
    TaskState task_state;       //任务状态
    TaskContext task_context;   //任务上下文
    u64 trap_cx_ppn;            //Trap 上下文所在物理地址
    u64  base_size;             //应用数据大小
    u64  kstack;                //应用内核栈的虚拟地址
    u64  ustack;                //应用用户栈的虚拟地址
    u64  entry;                 //应用程序入口地址
    PageTable pagetable;        //应用页表所在物理页
    volatile int wait_result;   //异步内核事件的任务私有完成状态
    u32 slot_id;                //稳定的调度任务标识（0 保留给内核）
    bool gpu_trace_active;
    u32 gpu_trace_device;
    u32 gpu_trace_context;
    u32 gpu_trace_stream;
    u32 gpu_trace_operation;
    u64 gpu_trace_dispatch;
    bool gpu_trace_pending;
    u32 gpu_trace_generation;
    u64 gpu_trace_request;
    u64 gpu_trace_request_size;
    u64 gpu_trace_user_tick;
    u32 gpu_context_stack[TGPU_CONTEXT_STACK_DEPTH];
    u32 gpu_context_stack_depth;
}TaskControlBlock;

/* 映射用户程序内核栈 */
void proc_mapstacks(PageTable* kpgtbl);
/* 创建应用页表 */
TaskControlBlock*  task_create_pt(size_t app_id);
/* 初始化应用程序 */
void app_init(size_t app_id);
/* 获取当前执行应用程序trap上下文地址 */
TrapContext *get_current_trap_cx(void);
/*返回当前执行的应用程序的satp token*/
u64 current_user_token();
/* 任务调度*/
void schedule();
/* 调度器启动后，阻塞当前任务；没有其它可运行任务时返回 false。 */
bool task_block_current(void);
/* Permanently remove the current user task from the run queue. */
void task_exit_current(void) __attribute__((noreturn));
void task_boot_gate_complete(u32 participant, bool success);
int task_boot_gate_wait(void);
/* IRQ/定时器上下文只负责把 Blocked 任务重新放回 Ready。 */
void task_wake(TaskControlBlock *task);
TaskControlBlock *task_current(void);
u64 task_slot_id(const TaskControlBlock *task);
bool task_scheduler_started(void);
u64 task_switch_count(void);
u64 task_block_count(void);
u64 task_wake_count(void);
/* 启动第一个任务*/
void run_first_task();
#endif
