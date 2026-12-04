#include <rvos/os.h>
#include <rvos/gpgpu.h>

#define USER_STACK_SIZE (4096 * 2)
#define KERNEL_STACK_SIZE (4096 * 2)

#define MAX_TASKS 10
static int _current = 0;
static int _top = 0;
static bool _started;
static u64 _switches;
static u64 _blocks;
static u64 _wakes;
static int _wakeup_hint = -1;
static volatile u32 _boot_gate_mask;
static volatile u32 _boot_gate_failed;

uint8_t KernelStack[MAX_TASKS][KERNEL_STACK_SIZE];
uint8_t UserStack[MAX_TASKS][USER_STACK_SIZE];

struct TaskControlBlock tasks[MAX_TASKS];


struct TaskContext tcx_init(reg_t kstack_ptr) {
    struct TaskContext task_ctx;

    task_ctx.ra = (reg_t)trap_return;
    task_ctx.sp = kstack_ptr;
    task_ctx.s0 = 0;
    task_ctx.s1 = 0;
    task_ctx.s2 = 0;
    task_ctx.s3 = 0;
    task_ctx.s4 = 0;
    task_ctx.s5 = 0;
    task_ctx.s6 = 0;
    task_ctx.s7 = 0;
    task_ctx.s8 = 0;
    task_ctx.s9 = 0;
    task_ctx.s10 = 0;
    task_ctx.s11 = 0;

    return task_ctx;
}


/* 为每个应用程序映射内核栈,内核空间以及进行了映射 */
void proc_mapstacks(PageTable* kpgtbl)
{
  struct TaskControlBlock *p;
  
  for(p = tasks; p < &tasks[MAX_TASKS]; p++) {
    char *pa = (char*)phys_addr_from_phys_page_num(kalloc()).value;
    if(pa == 0)
      panic("kalloc");
    u64 va = KSTACK((int) (p - tasks));
    PageTable_map(kpgtbl, virt_addr_from_size_t(va + PAGE_SIZE), phys_addr_from_size_t((u64)pa), \
                  PAGE_SIZE, PTE_R | PTE_W);
    // 给应用内核栈赋值 
    p->kstack = va + 2 * PAGE_SIZE;
  }
}


/* 为每个应用程序分配一页内存用与存放trap，同时初始化任务上下文 */
void proc_trap(struct TaskControlBlock *p)
{
  // 为每个程序分配一页trap物理内存
  p->trap_cx_ppn = phys_addr_from_phys_page_num(kalloc()).value;
  // 初始化任务上下文全部为0
  memset(&p->task_context, 0 ,sizeof(p->task_context));
}

extern char trampoline[];
/* 为用户程序创建页表，映射跳板页和trap上下文页*/
void proc_pagetable(struct TaskControlBlock *p)
{
  // 创建一个空的用户的页表，分配一页内存
  PageTable pagetable;
  pagetable.root_ppn = kalloc();
  
  //映射跳板页
  PageTable_map(&pagetable,virt_addr_from_size_t(TRAMPOLINE),phys_addr_from_size_t((u64)trampoline),\
                PAGE_SIZE , PTE_R | PTE_X);
  //映射用户程序的trap页
  PageTable_map(&pagetable,virt_addr_from_size_t(TRAPFRAME),phys_addr_from_size_t(p->trap_cx_ppn), \
                PAGE_SIZE, PTE_R | PTE_W );
  p->pagetable = pagetable;
}

TaskControlBlock* task_create_pt(size_t app_id)
{
  if(_top < MAX_TASKS)
  {

    //为应用程序分配一页内存用与存放trap
    proc_trap(&tasks[app_id]);
    //为用户程序创建页表，映射跳板页和trap上下文页
    proc_pagetable(&tasks[app_id]); 
    tasks[app_id].slot_id = (u32)app_id + 1U;
    _top++;
  }
  
  return &tasks[app_id];
}

extern u64 kernel_satp;
void app_init(size_t app_id)
{
    TrapContext* cx_ptr = (TrapContext *)tasks[app_id].trap_cx_ppn;
    reg_t sstatus = r_sstatus();
    /* Build the status restored by sret without changing the live kernel
     * status.  SPP=0 returns to U-mode, SIE=0 keeps the restore window
     * non-interruptible, and SPIE=1 enables interrupts after sret. */
    sstatus &= ~(SSTATUS_SPP | SSTATUS_SIE);
    sstatus |= SSTATUS_SPIE;
    // 设置程序入口地址
    cx_ptr->sepc = tasks[app_id].entry;
    // 
    cx_ptr->sstatus = sstatus; 
    // 设置用户栈虚拟地址
    cx_ptr->sp = tasks[app_id].ustack;
    // 设置内核页表token
    cx_ptr->kernel_satp = kernel_satp;
    // 设置内核栈虚拟地址
    cx_ptr->kernel_sp = tasks[app_id].kstack;
    // 设置内核trap_handler的地址
    cx_ptr->trap_handler = (u64)trap_handler;

    /* 构造每个任务任务控制块中的任务上下文，设置 ra 寄存器为 trap_return 的入口地址*/
    /* trap_return() is an ordinary C function until it jumps into the
     * trampoline, so its prologue needs the mapped per-task kernel stack.
     * Using the TrapContext page base here writes below that allocation. */
    tasks[app_id].task_context = tcx_init(tasks[app_id].kstack);
    // 初始化 TaskStatus 字段为 Ready
    tasks[app_id].task_state = Ready;
}

/* 返回当前执行的应用程序的trap上下文的地址 */
TrapContext *get_current_trap_cx(void)
{
  return (TrapContext *)tasks[_current].trap_cx_ppn;
}
/* 返回当前执行的应用程序的satp token*/
u64 current_user_token()
{
   return MAKE_SATP(tasks[_current].pagetable.root_ppn.value);
}
void schedule()
{
	if (_top <= 0) {
		panic("Num of task should be greater than zero!\n");
		return;
	}
    
    int next = -1;
    if (_wakeup_hint >= 0 && _wakeup_hint < _top &&
        _wakeup_hint != _current &&
        tasks[_wakeup_hint].task_state == Ready) {
        next = _wakeup_hint;
    } else {
        for (int offset = 1; offset <= _top; offset++) {
            int candidate = (_current + offset) % _top;
            if (tasks[candidate].task_state == Ready) {
                next = candidate;
                break;
            }
        }
    }
    if (next < 0) {
        return;
    }

    struct TaskContext *current_task_cx_ptr =
        &(tasks[_current].task_context);
    struct TaskContext *next_task_cx_ptr = &(tasks[next].task_context);
    if (tasks[_current].task_state == Running) {
        tasks[_current].task_state = Ready;
    }
    tasks[next].task_state = Running;
    if (next == _wakeup_hint) {
        _wakeup_hint = -1;
    }
    _current = next;
    _switches++;
    __switch(current_task_cx_ptr, next_task_cx_ptr);
}

bool task_block_current(void)
{
    int blocked;
    int next = -1;

    if (!_started || _top < 2 || tasks[_current].task_state != Running) {
        return false;
    }
    for (int offset = 1; offset < _top; offset++) {
        int candidate = (_current + offset) % _top;
        if (tasks[candidate].task_state == Ready) {
            next = candidate;
            break;
        }
    }
    if (next < 0) {
        return false;
    }

    blocked = _current;
    tasks[blocked].task_state = Blocked;
    tasks[next].task_state = Running;
    _current = next;
    _blocks++;
    _switches++;
    __switch(&tasks[blocked].task_context, &tasks[next].task_context);
    return true;
}

void task_exit_current(void)
{
    int exited;
    int next;

    if (!_started || _top <= 0 || tasks[_current].task_state != Running) {
        panic("invalid task exit");
    }
    exited = _current;
    gpu_umd_task_exit(&tasks[exited]);
    tasks[exited].task_state = Exited;
    for (;;) {
        next = -1;
        for (int offset = 1; offset < _top; offset++) {
            int candidate = (exited + offset) % _top;

            if (tasks[candidate].task_state == Ready) {
                next = candidate;
                break;
            }
        }
        if (next >= 0) {
            tasks[next].task_state = Running;
            _current = next;
            _switches++;
            __switch(&tasks[exited].task_context,
                     &tasks[next].task_context);
            panic("exited task resumed");
        }
        /* A GPU waiter may still be Blocked when the last Ready task exits.
         * An ecall leaves SIE clear, so the old unconditional WFI could
         * neither service its completion IRQ nor schedule it after wakeup. */
        reg_t old_sstatus = r_sstatus();

        set_next_trigger();
        w_sstatus(old_sstatus | SSTATUS_SIE);
        asm volatile("wfi" ::: "memory");
        w_sstatus(old_sstatus);
    }
}

void task_boot_gate_complete(u32 participant, bool success)
{
    if (participant != 1U && participant != 2U) {
        return;
    }
    if (!success) {
        __atomic_fetch_or(&_boot_gate_failed, participant, __ATOMIC_RELEASE);
    }
    __atomic_fetch_or(&_boot_gate_mask, participant, __ATOMIC_RELEASE);
}

int task_boot_gate_wait(void)
{
    while ((__atomic_load_n(&_boot_gate_mask, __ATOMIC_ACQUIRE) & 3U) != 3U) {
        int before = _current;

        schedule();
        if (_current == before) {
            reg_t old_sstatus = r_sstatus();

            w_sstatus(old_sstatus | SSTATUS_SIE);
            asm volatile("wfi" ::: "memory");
            w_sstatus(old_sstatus);
        }
    }
    return __atomic_load_n(&_boot_gate_failed, __ATOMIC_ACQUIRE) ? -1 : 0;
}

void task_wake(TaskControlBlock *task)
{
    if (task >= tasks && task < &tasks[_top] &&
        task->task_state == Blocked) {
        task->task_state = Ready;
        _wakeup_hint = task - tasks;
        _wakes++;
    }
}

TaskControlBlock *task_current(void)
{
    return _started && _top > 0 ? &tasks[_current] : NULL;
}

u64 task_slot_id(const TaskControlBlock *task)
{
    return task ? task->slot_id : 0;
}

bool task_scheduler_started(void)
{
    return _started;
}

u64 task_switch_count(void)
{
    return _switches;
}

u64 task_block_count(void)
{
    return _blocks;
}

u64 task_wake_count(void)
{
    return _wakes;
}

void run_first_task()
{
    tasks[0].task_state = Running;
    _started = true;
    struct TaskContext *next_task_cx_ptr = &(tasks[0].task_context);
    struct TaskContext _unused ;
    __switch(&_unused,next_task_cx_ptr);
    panic("unreachable in run_first_task!");
}
