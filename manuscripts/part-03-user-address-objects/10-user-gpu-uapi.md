# U10：独立 U 态 Task 与设备查询 UAPI

> 本页 `tu-source mode=replace` 按 `part` 保存 U10 的 Task、Trap、用户页表及 Query UAPI 历史文件，供该阶段独立重放；当前参考实现以 `examples/tutorial/reference/` 为准。

[U09](../part-02-simt-execution/09-worker-dispatch.md) 的固定程序仍在 S 态直接操作 PCI BAR，尚无用户指针或 Task 所有者。U10 将同一 RV64 U 态 ELF 装载为两个独立 Task，各有 Sv39 用户页表、零初始化 BSS、Trap 页和用户栈。用户通过 ecall 查询设备数量、版本、能力和 VRAM 容量；内核以 copyin/copyout 验证用户缓冲区，返回属性而不泄露 BAR 地址或物理页。

从 [U09](../part-02-simt-execution/09-worker-dispatch.md) 的 development 文件继续，本章需把下面带标记的十个 `kernel/` 文件按路径完整替换；`support/tu_uapi.h`、`tu_userlib.c`、`user_start.S`、`user.ld` 与纯 CPU `kerneltrap.S`/`switch.S` 是构建底座已提供的输入。目标路径均相对 `examples/tutorial/development/`：`kernel/task.h` 分两段、`kernel/task.c` 分五段，`kernel/user_loader.h`、`kernel/usercopy.h`、`kernel/trap.h`、`kernel/uapi.h` 各一段，`kernel/user_loader.c`、`kernel/usercopy.c`、`kernel/trap.c` 各两段，`kernel/uapi.c` 一段。固定消费者是 `tests/user/u10.c` 的真实 RV64 ELF 和 `tests/units/u10.c` 的边界断言，不能改它们的期望来绕过实现。每个 `tu-source` 块都是该文件的完整片段；同一文件按 part 顺序拼接，普通节选和日志没有标记。

```bash
make -C examples/tutorial run UNIT=10 PROFILE=development DEVICES=1
make -C examples/tutorial run UNIT=10 PROFILE=development DEVICES=6
```

两条命令分别为 U10 构建单卡和六卡开发版固件、用户 ELF 与设备镜像；每个 ELF 都装载成两个页表独立的 Task 实例。开发版 TODO 保持非零，完成代码后须以自己的构建与运行结果验收。客体保留 U00–U09 累计标记，之后输出 `TU UNIT PASS unit=10`；外层还检查设备数、超时与固件来源。reference 单、六卡和逐章完成后的隔离开发版已有各自运行证据，初始 TODO 骨架仍按未完成状态处理。

## 已提供的 CPU 边界

已提供的 `kerneltrap.S` 在 `__alltraps` 中先以 `sscratch` 取得固定虚拟地址 `TRAPFRAME`，把用户 x1、x3–x31、原 sp、sstatus 和 sepc 保存到 296 字节页内；接着读出受信的 kernel_sp、kernel_satp 与 handler，切换页表后进入 C 内核栈。当前 Task 由 trapframe 的受信字段定位，用户 gp/tp 保持用户寄存器语义。`__restore` 收到 `a0=TRAPFRAME` 与 `a1=user_satp`，在两套页表共同映射的 trampoline 页内切换 satp 并执行 sret。构建对本章内核禁用 small-data/relax，并审查实际 trap/switch 符号及重定位。

`support/tu_uapi.h` 定义 16 字节头、40 字节 Device Query 与错误码：`0` 成功，`-1` 表示语义字段无效，`-7` 表示 U10 尚不支持的 op，`-8` 表示用户范围或权限错误。私有 GPU ecall 寄存器为 `a7=0x5455,a0=op,a1=requestVA,a2=exactSize`，返回值在 a0；CPU 协作让出为 a7=124，退出为 a7=93。固定 `_start` 保留内核初始 a0 作为本项目 Task 槽号并调用 `main(int slot)`，这不是宿主进程的 argc，也不是请求可以选择对象所有者的字段。下面的代码把这些已提供的 ABI 接到独立 Task、用户指针和设备查询路径。

## Task状态与页账本

`TuTask` 同时保存 Trap 返回状态和可回收页账本，后续用户入口依赖这些字段；完整 `examples/tutorial/development/kernel/task.h` 共 2 段，按编号拼接。

<!-- tu-source unit=10 path=kernel/task.h mode=replace part=1/2 -->
```c
#ifndef RVOS_TUTORIAL_TASK_H
#define RVOS_TUTORIAL_TASK_H

#include <rvos/os.h>
#include "tu_uapi.h"

#define TU_TASK_CAPACITY       2U
#define TU_TASK_PAGE_LIMIT     128U
#define TU_USER_STACK_TOP      0x200000ULL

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
    u32 page_count;
    u32 slot;
    u32 generation;
    TuTaskState state;
    int exit_status;
    u64 kernel_stack_top;
    u64 user_stack_top;
    u64 entry;
} TuTask;

_Static_assert(sizeof(TuTrapContext) == 296 &&
```
<!-- /tu-source -->

`TuTrapContext` 的 37 个 64 位槽与已提供的 CPU trampoline 汇编一一对应；这里的 `kernel_sp` 是受保护的内核栈顶，不是用户可以传入的指针。`TuTaskContext` 只有 14 个槽，供纯 CPU `__switch` 保存内核协作切换状态。两个静态断言使布局漂移在编译阶段暴露，而不是在第一次 `sret` 后才变成难定位的跳转故障。

<!-- tu-source unit=10 path=kernel/task.h mode=replace part=2/2 -->
```c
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
int tu_task_prepare(TuTask *task, u32 slot, const u8 *elf, size_t bytes);
void tu_task_release(TuTask *task);
int tu_run_user_unit(u32 unit);
void tu_task_yield(void);
_Noreturn void tu_task_exit(int status);

#endif
```
<!-- /tu-source -->

`TuTask` 把页表根、用户 Trap 页和每个由自己申请的 DMA 页放在同一生命周期内。页种类与 `page_count` 提供释放时的账本，不依赖生产 Task 或隐藏全局分配器替本章回收。槽号与代际是内核分配的身份；用户启动参数里的槽号只是固定程序观察值，不能参与 Context 所有者判定。

## 内核栈与Sv39切换

每个 Task 使用自己的内核栈，Sv39 映射和协作切换共同维护陷入期间的地址可达性；完整 `examples/tutorial/development/kernel/task.c` 共 5 段，按编号拼接。

<!-- tu-source unit=10 path=kernel/task.c mode=replace part=1/5 -->
```c
#include "task.h"
#include "user_loader.h"
#include "trap.h"

extern u64 kernel_satp;
extern void tu_irq_entry(void);
extern u8 tu_user_u10_start[], tu_user_u10_end[];

static TuTask tu_tasks[TU_TASK_CAPACITY];
static TuTaskContext tu_scheduler_context;
static TuTask *tu_running;
static u32 tu_slot_generation[TU_TASK_CAPACITY];
static u64 tu_kernel_stack_top[TU_TASK_CAPACITY];
static u32 tu_yield_count;

_Static_assert(sizeof(TuTaskContext) == sizeof(TaskContext),
               "assembly switch layout");

/* kvmmake calls this before the first Task exists.  The two stacks are
 * permanent kernel mappings; the intervening pages remain unmapped guards. */
void proc_mapstacks(PageTable *kernel_table)
{
    for (u32 slot = 0; slot < TU_TASK_CAPACITY; ++slot) {
        PhysPageNum frame = kalloc();
        u64 address = phys_addr_from_phys_page_num(frame).value;
        u64 base = KSTACK(slot);

        if (!address)
            panic("tutorial kernel stack allocation");
        PageTable_map(kernel_table, virt_addr_from_size_t(base + PAGE_SIZE),
                      phys_addr_from_size_t(address), PAGE_SIZE,
                      PTE_R | PTE_W);
        tu_kernel_stack_top[slot] = base + 2U * PAGE_SIZE;
    }
}

TuTask *tu_task_current(void)
{
    return tu_running;
}

int tu_task_allocate_page(TuTask *task, TuTaskPageKind kind, u64 *physical)
{
    DmaBuffer *page;

    if (!task || !physical || task->page_count >= TU_TASK_PAGE_LIMIT)
        return -1;
    page = &task->pages[task->page_count];
    if (dma_alloc_pages(0, page) != 0)
        return -1;
    task->page_kind[task->page_count++] = (u8)kind;
    *physical = page->phys_addr;
    return 0;
}

```
<!-- /tu-source -->

两条永久内核栈先由 `proc_mapstacks` 映射，guard 页刻意保持无效。用户页账本与它分开，后续 Task 退出只释放后者。这里还保留与汇编 `__switch` 一致的上下文大小断言。

<!-- tu-source unit=10 path=kernel/task.c mode=replace part=2/5 -->
```c

int tu_task_map_page(TuTask *task, u64 virtual_address, u64 physical,
                     u8 permissions)
{
    u64 table_address;
    u64 allowed = PTE_U | PTE_R | PTE_W | PTE_X;

    if (!task || !task->user_table.root_ppn.value ||
        virtual_address >= MAXVA ||
        ((virtual_address | physical) & (PAGE_SIZE - 1U)) ||
        physical < KERNBASE || physical > PHYSTOP - PAGE_SIZE ||
        (permissions & ~allowed) ||
        !(permissions & (PTE_R | PTE_X)) ||
        ((permissions & PTE_W) &&
         (!(permissions & PTE_R) || (permissions & PTE_X))))
        return -1;
    table_address = task->user_table.root_ppn.value << PAGE_SIZE_BITS;
    for (u32 level = 2U; level > 0U; --level) {
        PageTableEntry *table = (PageTableEntry *)table_address;
        u32 index = (virtual_address >> (12U + 9U * level)) & 0x1ffU;
        PageTableEntry *entry = &table[index];

        if (!(entry->bits & PTE_V)) {
            u64 child;

            if (tu_task_allocate_page(task, TU_PAGE_TABLE, &child) != 0)
                return -1;
            entry->bits = ((child >> PAGE_SIZE_BITS) << 10) | PTE_V;
        } else if (entry->bits & (PTE_R | PTE_W | PTE_X)) {
            /* This Task owns only 4 KiB leaves, never a superpage. */
            return -1;
        }
        table_address = (entry->bits >> 10) << PAGE_SIZE_BITS;
    }
    PageTableEntry *leaf = &((PageTableEntry *)table_address)
                           [(virtual_address >> 12U) & 0x1ffU];

    if (leaf->bits & PTE_V)
        return -1;
    leaf->bits = ((physical >> PAGE_SIZE_BITS) << 10) |
                 permissions | PTE_V;
    return 0;
}

void tu_task_release(TuTask *task)
{
    if (!task)
        return;
    while (task->page_count)
        dma_free_pages(&task->pages[--task->page_count]);
    task->user_table.root_ppn.value = 0;
    task->trap = NULL;
    task->state = TU_TASK_UNUSED;
}

static _Noreturn void tu_task_entry(void)
```
<!-- /tu-source -->

`tu_task_map_page` 只接收 4 KiB 用户叶子，并逐级分配自己账本里的页表页。每次映射检查物理范围、页对齐、W⇒R 与 W^X；中级条目若已经是叶子就拒绝。这样用户页表不依赖生产 GPU 的地址转换实现。

<!-- tu-source unit=10 path=kernel/task.c mode=replace part=3/5 -->
```c
{
    tu_user_return();
    __builtin_unreachable();
}

int tu_task_prepare(TuTask *task, u32 slot, const u8 *elf, size_t bytes)
{
    u64 root;
    u64 user_status;

    if (!task || slot >= TU_TASK_CAPACITY ||
        !tu_kernel_stack_top[slot] ||
        tu_slot_generation[slot] == ~0U)
        return -1;
    memset(task, 0, sizeof(*task));
    task->slot = slot;
    task->generation = ++tu_slot_generation[slot];
    task->kernel_stack_top = tu_kernel_stack_top[slot];
    if (tu_task_allocate_page(task, TU_PAGE_TABLE, &root) != 0)
        goto fail;
    task->user_table.root_ppn.value = root >> PAGE_SIZE_BITS;
    if (tu_user_load_elf(task, elf, bytes) != 0)
        goto fail;
    user_status = r_sstatus();
    user_status &= ~(SSTATUS_SPP | SSTATUS_SIE | (1UL << 18));
    user_status |= SSTATUS_SPIE;
    task->trap->x[2] = task->user_stack_top;
    task->trap->x[10] = slot;
    task->trap->sstatus = user_status;
    task->trap->sepc = task->entry;
    task->trap->kernel_satp = kernel_satp;
    task->trap->kernel_sp = task->kernel_stack_top;
    task->trap->trap_handler = (u64)tu_user_trap;
    task->switch_context.ra = (u64)tu_task_entry;
    task->switch_context.sp = task->kernel_stack_top;
    task->state = TU_TASK_READY;
    return 0;
fail:
    tu_task_release(task);
    return -1;
}

void tu_task_yield(void)
{
    TuTask *task = tu_running;

    if (!task || task->state != TU_TASK_RUNNING)
        panic("tutorial yield outside running task");
    ++tu_yield_count;
    task->state = TU_TASK_READY;
    tu_running = NULL;
    __switch((TaskContext *)&task->switch_context,
             (TaskContext *)&tu_scheduler_context);
    tu_running = task;
    task->state = TU_TASK_RUNNING;
```
<!-- /tu-source -->

`tu_task_release` 在调度器重新取得控制权后逐页释放账本，而不在仍使用的内核栈上释放资源。准备阶段分配根页、加载 ELF、设定用户栈与 Trap 上下文；失败统一回收。用户初始 `a0` 只是 Task 槽号观察值，不是可信所有者输入。

<!-- tu-source unit=10 path=kernel/task.c mode=replace part=4/5 -->
```c
}

_Noreturn void tu_task_exit(int status)
{
    TuTask *task = tu_running;

    if (!task || task->state != TU_TASK_RUNNING)
        panic("tutorial exit outside running task");
    task->exit_status = status;
    task->state = TU_TASK_EXITED;
    tu_running = NULL;
    __switch((TaskContext *)&task->switch_context,
             (TaskContext *)&tu_scheduler_context);
    panic("resumed exited tutorial task");
    __builtin_unreachable();
}

int tu_run_user_unit(u32 unit)
{
    const u8 *start, *end;
    u32 exited = 0;
    u32 turns = 0;
    int result = 0;
    u64 saved_sie = r_sstatus() & SSTATUS_SIE;

    if (unit == 10U) {
        start = tu_user_u10_start;
        end = tu_user_u10_end;
    }
    else {
        return -1;
    }
    if (end <= start)
        return -1;
    tu_yield_count = 0;
    for (u32 slot = 0; slot < TU_TASK_CAPACITY; ++slot) {
        if (tu_task_prepare(&tu_tasks[slot], slot, start,
                            (size_t)(end - start)) != 0) {
            result = -1;
            goto cleanup;
        }
    }
    while (exited < TU_TASK_CAPACITY && turns++ < 64U) {
        for (u32 slot = 0; slot < TU_TASK_CAPACITY; ++slot) {
            TuTask *task = &tu_tasks[slot];

            if (task->state != TU_TASK_READY)
                continue;
            task->state = TU_TASK_RUNNING;
            tu_running = task;
            __switch((TaskContext *)&tu_scheduler_context,
                     (TaskContext *)&task->switch_context);
            tu_running = NULL;
            if (task->state == TU_TASK_EXITED) {
                if (task->exit_status)
```
<!-- /tu-source -->

用户 ecall 的 yield 把当前 Task 标为 READY 并切回调度器，恢复时重新标为 RUNNING。exit 记录状态后不再返回用户态；调度器随后清理其用户页。`__switch` 保存协作切换所需的内核寄存器，本阶段的切换点由 yield、阻塞或 exit 显式触发。

<!-- tu-source unit=10 path=kernel/task.c mode=replace part=5/5 -->
```c
                    result = -1;
                ++exited;
            }
        }
    }
    if (exited != TU_TASK_CAPACITY || tu_yield_count < TU_TASK_CAPACITY)
        result = -1;
cleanup:
    /* No Task is running: only now may its user PT, trap and stack data go. */
    for (u32 slot = 0; slot < TU_TASK_CAPACITY; ++slot)
        tu_task_release(&tu_tasks[slot]);
    w_sstatus(r_sstatus() & ~SSTATUS_SIE);
    w_stvec((u64)tu_irq_entry);
    if (saved_sie)
        w_sstatus(r_sstatus() | SSTATUS_SIE);
    return result;
}
```
<!-- /tu-source -->

`tu_run_user_unit` 在 U10 只选一个已嵌入的 U10 ELF，创建两个独立页表的 Task 实例。固定最多 64 轮协作调度，两个实例都退出且至少各让出一次才返回成功。清理末尾恢复内核陷阱入口与原 SIE 状态，避免给后续内核固定检查留下改变。

## 用户 ELF 与可回收页

下面 1 段即完整的 `examples/tutorial/development/kernel/user_loader.h`。

<!-- tu-source unit=10 path=kernel/user_loader.h mode=replace part=1/1 -->
```c
#ifndef RVOS_TUTORIAL_USER_LOADER_H
#define RVOS_TUTORIAL_USER_LOADER_H

#include "task.h"

/* Load the complete embedded RV64 ELF into pages owned by this Task. */
int tu_user_load_elf(TuTask *task, const u8 *image, size_t bytes);

#endif
```
<!-- /tu-source -->

加载入口接收内核已嵌入的完整 ELF 字节及明确长度，输出对象是当前 `TuTask`。分配经过 Task 页账本，失败时按已取得页面逆序回收。固定入口、段类型与虚拟地址布局由下一段实现检查，装载范围由本章 ELF 子集定义。

## ELF段与用户栈

装载器按 `PT_LOAD` 复制文件内容、清零 `BSS`，再建立用户栈；完整 `examples/tutorial/development/kernel/user_loader.c` 共 2 段，按编号拼接。

<!-- tu-source unit=10 path=kernel/user_loader.c mode=replace part=1/2 -->
```c
#include "user_loader.h"

#define TU_USER_ENTRY 0x10000ULL

extern u8 trampoline[];

static int tu_load_segment(TuTask *task, const u8 *image, size_t bytes,
                           const elf64_phdr_t *segment)
{
    u8 permissions = PTE_U | PTE_R;
    u64 limit = TU_USER_STACK_TOP - 2U * PAGE_SIZE;

    if (segment->p_filesz > segment->p_memsz ||
        segment->p_offset > bytes ||
        segment->p_filesz > bytes - segment->p_offset ||
        segment->p_vaddr < TU_USER_ENTRY ||
        segment->p_vaddr >= limit ||
        segment->p_memsz > limit - segment->p_vaddr ||
        (segment->p_vaddr & (PAGE_SIZE - 1U)) ||
        (segment->p_flags & ~(PF_R | PF_W | PF_X)) ||
        !(segment->p_flags & PF_R) ||
        ((segment->p_flags & PF_W) &&
         (segment->p_flags & PF_X)))
        return -1;
    if (segment->p_flags & PF_W)
        permissions |= PTE_W;
    if (segment->p_flags & PF_X)
        permissions |= PTE_X;
    for (u64 offset = 0; offset < segment->p_memsz;
         offset += PAGE_SIZE) {
        u64 physical;

        if (tu_task_allocate_page(task, TU_PAGE_USER, &physical) != 0)
            return -1;
        if (offset < segment->p_filesz) {
            u64 count = segment->p_filesz - offset;

            if (count > PAGE_SIZE)
                count = PAGE_SIZE;
            memcpy((void *)physical,
                   image + segment->p_offset + offset, count);
        }
        if (tu_task_map_page(task, segment->p_vaddr + offset,
                             physical, permissions) != 0)
            return -1;
    }
    return 0;
}

int tu_user_load_elf(TuTask *task, const u8 *image, size_t bytes)
{
    const elf64_ehdr_t *header;
    bool entry_mapped = false;
    u64 physical;

```
<!-- /tu-source -->

每个可装入段先校验文件范围、虚拟范围、权限和页对齐，再为每页分配新的真实内存。文件字节按页复制；页分配器预先清零，使 `p_memsz-p_filesz` 的 BSS 保持零，而不是指向镜像旧内容。RW 与 RX 被分开，不把程序段错误地设为可写可执行。

<!-- tu-source unit=10 path=kernel/user_loader.c mode=replace part=2/2 -->
```c
    if (!task || !image || bytes < sizeof(elf64_ehdr_t) ||
        ((u64)image & (_Alignof(elf64_ehdr_t) - 1U)))
        return -1;
    header = (const elf64_ehdr_t *)image;
    if (header->e_ident[0] != 0x7f || header->e_ident[1] != 'E' ||
        header->e_ident[2] != 'L' || header->e_ident[3] != 'F' ||
        header->e_ident[EI_CLASS] != ELFCLASS64 ||
        header->e_ident[5] != 1U ||
        header->e_type != 2U || header->e_machine != EM_RISCV ||
        header->e_entry != TU_USER_ENTRY ||
        header->e_ehsize != sizeof(elf64_ehdr_t) ||
        header->e_phentsize != sizeof(elf64_phdr_t) ||
        !header->e_phnum || header->e_phnum > 16U ||
        header->e_phoff > bytes ||
        (header->e_phoff & (_Alignof(elf64_phdr_t) - 1U)) ||
        header->e_phnum >
            (bytes - header->e_phoff) / sizeof(elf64_phdr_t))
        return -1;
    for (u32 index = 0; index < header->e_phnum; ++index) {
        const elf64_phdr_t *segment =
            (const elf64_phdr_t *)(image + header->e_phoff +
                                   index * sizeof(elf64_phdr_t));

        if (segment->p_type != PT_LOAD)
            continue;
        if (segment->p_filesz > segment->p_memsz)
            return -1;
        if (!segment->p_memsz)
            continue;
        if ((segment->p_flags & PF_X) &&
            segment->p_vaddr <= header->e_entry &&
            header->e_entry - segment->p_vaddr < segment->p_memsz)
            entry_mapped = true;
        if (tu_load_segment(task, image, bytes, segment) != 0)
            return -1;
    }
    if (!entry_mapped ||
        tu_task_map_page(task, TRAMPOLINE, (u64)trampoline,
                         PTE_R | PTE_X) != 0 ||
        tu_task_allocate_page(task, TU_PAGE_TRAP, &physical) != 0)
        return -1;
    task->trap = (TuTrapContext *)physical;
    if (tu_task_map_page(task, TRAPFRAME, physical,
                         PTE_R | PTE_W) != 0 ||
        tu_task_allocate_page(task, TU_PAGE_USER, &physical) != 0 ||
        tu_task_map_page(task, TU_USER_STACK_TOP - PAGE_SIZE, physical,
                         PTE_U | PTE_R | PTE_W) != 0)
        return -1;
    task->entry = header->e_entry;
    task->user_stack_top = TU_USER_STACK_TOP;
    return 0;
}
```
<!-- /tu-source -->

ELF 头检查 RV64、小端、RISC-V、固定入口、程序头数量及对齐，错误在解引用程序头前拒绝。段循环处理 `PT_LOAD`，入口必须位于可执行段内；任一映射失败使 Task 准备失败并释放已取得的页。本阶段接受固定地址的静态 ELF，按 4 KiB 页映射，不处理动态解释器和重定位。

## 用户指针信任边界

用户指针来自 U 态请求，不能直接当作可信内核指针解引用，必须先检查所属页与权限；下面 1 段即完整的 `examples/tutorial/development/kernel/usercopy.h`。

<!-- tu-source unit=10 path=kernel/usercopy.h mode=replace part=1/1 -->
```c
#ifndef RVOS_TUTORIAL_USERCOPY_H
#define RVOS_TUTORIAL_USERCOPY_H

#include <rvos/os.h>

/* The caller supplies the current Task's page table, never a user-provided
 * owner or page-table token. A whole range is validated before any copyout. */
int tu_user_access(PageTable *table, u64 address, size_t bytes, u8 flags);
int tu_copy_from_user(PageTable *table, void *destination,
                      u64 source, size_t bytes);
int tu_copy_to_user(PageTable *table, u64 destination,
                    const void *source, size_t bytes);

#endif
```
<!-- /tu-source -->

这里显式传当前 Task 的页表，不接受 request 中的页表或 owner 指针。`tu_user_access` 用于副作用前的全范围预检，`tu_copy_from_user` 与 `tu_copy_to_user` 再完成逐页搬运。接口故意不链接生产的 `copy_from_user/to_user`，因为那些路径会触发当前生产 GPU Managed fault 逻辑，与本章独立 UAPI 不同。

## 逐页预检与copyout

`copyout` 先预检所有目标页的权限，再按页复制，避免后一页失败时留下前缀写入；完整 `examples/tutorial/development/kernel/usercopy.c` 共 2 段，按编号拼接。

<!-- tu-source unit=10 path=kernel/usercopy.c mode=replace part=1/2 -->
```c
#include "usercopy.h"

static int tu_user_page(PageTable *table, u64 address, u8 flags,
                        u64 *physical_page)
{
    PageTableEntry *entry = find_pte(
        table, floor_virts(virt_addr_from_size_t(address)));
    u64 required = PTE_V | PTE_U | flags;
    u64 physical;

    if (!entry || (entry->bits & required) != required ||
        !(entry->bits & (PTE_R | PTE_X)) ||
        ((entry->bits & PTE_W) && !(entry->bits & PTE_R)))
        return -1;
    physical = (entry->bits >> 10) << PAGE_SIZE_BITS;
    if (physical < KERNBASE || physical > PHYSTOP - PAGE_SIZE)
        return -1;
    *physical_page = physical;
    return 0;
}

int tu_user_access(PageTable *table, u64 address, size_t bytes, u8 flags)
{
    u64 end, unused;

    if (!table || (flags & ~(PTE_R | PTE_W)) || address >= MAXVA ||
        bytes > MAXVA - address)
        return -1;
    end = address + bytes;
    for (u64 page = PGROUNDDOWN(address); page < end;
         page += PAGE_SIZE) {
        if (tu_user_page(table, page, flags, &unused) != 0)
            return -1;
    }
    return 0;
}

/* User mappings stay owned by the selected Task for the whole syscall. */
static int tu_copy_validated(PageTable *table, void *kernel_buffer,
                             u64 user_address, size_t bytes, bool to_user)
{
    u8 *kernel_bytes = kernel_buffer;

    while (bytes) {
        u64 physical_page;
        size_t offset = user_address & (PAGE_SIZE - 1U);
        size_t chunk = PAGE_SIZE - offset;

        /* tu_user_access already validated every page and permission. */
        if (tu_user_page(table, user_address, 0, &physical_page) != 0)
            return -1;
        if (chunk > bytes)
            chunk = bytes;
        if (to_user)
            memcpy((void *)(physical_page + offset), kernel_bytes, chunk);
```
<!-- /tu-source -->

单页检查要求有效、用户可访问、满足本次读写权限，并拒绝 W&&!R 的 Sv39 非法叶子。读出的物理页还必须落在本仓库受管 RAM 范围，BAR 地址和其它物理区间都会被拒绝。walker 遍历当前 Task 建立的 4 KiB 表；若遇到不属于该格式的 leaf，按非法映射处理。

<!-- tu-source unit=10 path=kernel/usercopy.c mode=replace part=2/2 -->
```c
        else
            memcpy(kernel_bytes, (const void *)(physical_page + offset),
                   chunk);
        user_address += chunk;
        kernel_bytes += chunk;
        bytes -= chunk;
    }
    return 0;
}

int tu_copy_from_user(PageTable *table, void *destination,
                      u64 source, size_t bytes)
{
    if ((!destination && bytes) ||
        tu_user_access(table, source, bytes, PTE_R) != 0)
        return -1;
    return tu_copy_validated(table, destination, source, bytes, false);
}

int tu_copy_to_user(PageTable *table, u64 destination,
                    const void *source, size_t bytes)
{
    if ((!source && bytes) ||
        tu_user_access(table, destination, bytes, PTE_W) != 0)
        return -1;
    return tu_copy_validated(table, (void *)source, destination, bytes,
                             true);
}
```
<!-- /tu-source -->

`tu_user_access` 先验证整个请求覆盖的每一页，防止跨页 copyout 在第二页失败时已改写第一页前缀。真正复制仍按页内剩余长度切块，并在每块使用已核对的物理页地址。固定负例会给 RW 页尾接一页 RO，确认整段拒绝后 RW 前缀字节保持不变；该断言覆盖用户拷贝原语的跨页预检，GPU DMA 与事务回滚由各自的门禁检验。

## CPU陷入跳板

这里沿用已有的纯 CPU `trampoline`，将用户态陷入与返回接到 RVOS 的任务状态；下面 1 段即完整的 `examples/tutorial/development/kernel/trap.h`。

<!-- tu-source unit=10 path=kernel/trap.h mode=replace part=1/1 -->
```c
#ifndef RVOS_TUTORIAL_USER_TRAP_H
#define RVOS_TUTORIAL_USER_TRAP_H

void tu_user_trap(void);
_Noreturn void tu_user_return(void);

#endif
```
<!-- /tu-source -->

`tu_user_trap` 是进入内核页表后的 C 分发入口，`tu_user_return` 是回到 U 态的唯一出口。两者与生产 GPU trap 分发不同，不链接生产 task/trap/syscall。汇编主体仍复用已提供的纯 CPU `kerneltrap.S`，其 37 槽布局由 Task 头中的静态断言保护。

## 陷入窗口、ecall 与返回

完整 `examples/tutorial/development/kernel/trap.c` 共 2 段，按编号拼接。

<!-- tu-source unit=10 path=kernel/trap.c mode=replace part=1/2 -->
```c
#include "task.h"
#include "trap.h"
#include "uapi.h"

extern u8 trampoline[];
extern void tu_irq_entry(void);
extern void tu_irq_trap(u64 cause);
extern u64 kernel_satp;

_Noreturn void tu_user_return(void)
{
    TuTask *task = tu_task_current();
    u64 restore;
    u64 user_satp;

    if (!task || !task->trap || task->state != TU_TASK_RUNNING)
        panic("tutorial return without current task");
    /* The trampoline may trap immediately after stvec changes.  Keep SIE
     * disabled until sret restores the Task's SPIE bit. */
    w_sstatus(r_sstatus() & ~SSTATUS_SIE);
    task->trap->sstatus &= ~(SSTATUS_SPP | SSTATUS_SIE | (1UL << 18));
    task->trap->sstatus |= SSTATUS_SPIE;
    task->trap->kernel_satp = kernel_satp;
    task->trap->kernel_sp = task->kernel_stack_top;
    task->trap->trap_handler = (u64)tu_user_trap;
    w_stvec(TRAMPOLINE + (u64)__alltraps - (u64)trampoline);
    restore = TRAMPOLINE + (u64)__restore - (u64)trampoline;
    user_satp = MAKE_SATP(task->user_table.root_ppn.value);
    /* a0 is the supervisor-only TRAPFRAME virtual address, not the
     * identity-mapped physical alias held in task->trap. */
    __asm__ volatile("fence.i\n\t"
                     "mv a0, %0\n\t"
                     "mv a1, %1\n\t"
                     "jr %2\n\t"
                     :: "r"((u64)TRAPFRAME), "r"(user_satp),
                        "r"(restore)
                     : "a0", "a1", "memory");
    __builtin_unreachable();
}

void tu_user_trap(void)
{
    TuTask *task = tu_task_current();
    TuTrapContext *trap;
    u64 cause = r_scause();

    /* From this point a supervisor IRQ must use the kernel IRQ entry, not
     * the user trampoline with a stale sscratch. */
    w_stvec((u64)tu_irq_entry);
    if (!task || !task->trap || task->state != TU_TASK_RUNNING)
        panic("tutorial trap without current task");
    trap = task->trap;
    if (cause == ((1ULL << 63) | 9U)) {
        tu_irq_trap(cause);
    } else if (cause == 8U) {
```
<!-- /tu-source -->

返回前先关 SIE，再把 user stvec 指向两份页表共同映射的 trampoline 高地址。传给 `__restore` 的 `a0` 必须是固定 `TRAPFRAME` 虚拟地址，绝不能用内核可见的物理别名；`a1` 则是当前 Task 的 Sv39 satp。保存的状态清 SPP/SIE/SUM、设 SPIE，使最终 `sret` 才重新启用用户中断。

<!-- tu-source unit=10 path=kernel/trap.c mode=replace part=2/2 -->
```c
        u64 number = trap->x[17];

        trap->sepc += 4U;
        if (number == TU_UAPI_YIELD) {
            if (trap->x[10] || trap->x[11] || trap->x[12])
                trap->x[10] = (u64)TU_UAPI_INVALID;
            else {
                trap->x[10] = TU_UAPI_OK;
                tu_task_yield();
            }
        } else if (number == TU_UAPI_EXIT) {
            if (trap->x[11] || trap->x[12])
                tu_task_exit(-1);
            tu_task_exit((int)(TuS64)trap->x[10]);
        } else if (number == TU_UAPI_SYSCALL) {
            trap->x[10] = (u64)tu_uapi_dispatch(task, trap->x[10],
                                                 trap->x[11], trap->x[12]);
        } else {
            trap->x[10] = (u64)TU_UAPI_NOT_SUPPORTED;
        }
    } else {
        tu_puts("TU USER TRAP unexpected cause=");
        tu_print_hex(cause);
        tu_puts(" sepc=");
        tu_print_hex(trap->sepc);
        tu_puts(" stval=");
        tu_print_hex(r_stval());
        tu_puts("\n");
        tu_task_exit(-1);
    }
    tu_user_return();
}
```
<!-- /tu-source -->

用户陷入进入 C 后尽早恢复 kernel stvec，避免内核 IRQ 误沿用户 `sscratch` 路径。`YIELD(124)` 只在 a0..a2 全零时协作切换，并在恢复前写 a0=0；`EXIT(93)` 记录有符号状态后终止当前 Task。私有 GPU ecall 走 `a7=0x5455` 的请求分发，未知号返回本项目的 NOT_SUPPORTED。异常打印 cause/sepc/stval，并以非零状态退出该 Task。

## 请求单入口分发

所有 GPU 请求通过同一分发入口读取操作号与受检请求长度，避免不同入口绕过 Task 身份核对；下面 1 段即完整的 `examples/tutorial/development/kernel/uapi.h`。

<!-- tu-source unit=10 path=kernel/uapi.h mode=replace part=1/1 -->
```c
#ifndef RVOS_TUTORIAL_UAPI_DISPATCH_H
#define RVOS_TUTORIAL_UAPI_DISPATCH_H

#include "task.h"

TuS64 tu_uapi_dispatch(TuTask *task, u64 operation, u64 request,
                       u64 bytes);

#endif
```
<!-- /tu-source -->

分发器只接收当前内核 Task 指针和从 Trap 上下文取得的操作号、请求虚拟地址与精确字节数。用户不能附带一个伪造的 owner 令内核改查别人的 Context。具体请求结构由已提供的 `support/tu_uapi.h` 固定布局，避免在每个 C 文件重复声明可能漂移的 wire 类型。

## Device Query边界

U10 的 Device Query 只公开受检设备信息，后续 Context 操作仍由当前 Task 身份约束；下面 1 段即完整的 `examples/tutorial/development/kernel/uapi.c`。

<!-- tu-source unit=10 path=kernel/uapi.c mode=replace part=1/1 -->
```c
#include "uapi.h"
#include "usercopy.h"
#include "tu_contract.h"

static bool tu_header_valid(const TuUapiHeader *header, u32 exact)
{
    return header->version == TU_UAPI_VERSION &&
           header->size == exact &&
           !header->reserved[0] && !header->reserved[1];
}

static TuS64 tu_query(TuTask *task, u64 address)
{
    TuDeviceQuery request;
    volatile u32 *regs;
    u64 size;

    if (tu_copy_from_user(&task->user_table, &request, address,
                          sizeof(request)) != 0)
        return TU_UAPI_FAULT;
    if (!tu_header_valid(&request.header, sizeof(request)) ||
        request.ordinal >= tu_device_count || request.count ||
        request.device_version || request.caps || request.vram_bytes)
        return TU_UAPI_INVALID;
    if (tu_user_access(&task->user_table, address, sizeof(request),
                       PTE_W) != 0)
        return TU_UAPI_FAULT;
    regs = (volatile u32 *)tu_devices[request.ordinal].bar[0].addr;
    if (!regs)
        return TU_UAPI_NOT_READY;
    request.count = tu_device_count;
    request.device_version = regs[GPGPU_REG_DEV_VERSION / sizeof(u32)];
    request.caps = regs[GPGPU_REG_DEV_CAPS / sizeof(u32)];
    size = regs[GPGPU_REG_VRAM_SIZE_HI / sizeof(u32)];
    size = (size << 32) | regs[GPGPU_REG_VRAM_SIZE_LO / sizeof(u32)];
    request.vram_bytes = size;
    if (tu_copy_to_user(&task->user_table, address, &request,
                        sizeof(request)) != 0)
        return TU_UAPI_FAULT;
    return TU_UAPI_OK;
}


TuS64 tu_uapi_dispatch(TuTask *task, u64 operation, u64 address,
                       u64 bytes)
{
    if (!task)
        return TU_UAPI_EXECUTION;
    if (operation == TU_UAPI_DEVICE_QUERY) {
        if (bytes != sizeof(TuDeviceQuery))
            return TU_UAPI_INVALID;
        return tu_query(task, address);
    }
    return TU_UAPI_NOT_SUPPORTED;
}
```
<!-- /tu-source -->

U10 只处理设备查询：先完整 copyin，再校验版本、精确长度、保留字段与必须清零的输出字段。整段可写性预检在读取设备寄存器之前完成；随后返回枚举数、设备版本、能力值与显存容量。代码只读已经枚举的 BAR0 属性寄存器，不向用户交出 BAR 地址或物理页。

## 隔离与错误码核验

`tests/user/u10.c` 在每个 Task 的 BSS 先要求 `task_witness==0`，写入含槽号的不同值，调用真实 yield 后要求仍是自身的值。两实例从同一 ELF 装载，却有独立物理页；若错误地共用数据页，第二个 Task 的写入会污染第一个。固定用户程序还逐张卡查询精确 `0x54550000 | TU_STAGE` 版本、能力位零和 4 GiB 容量，检查未知 op、错误字节数、空指针、坏头、越界 ordinal 的错误码。这个版本值是当前开发版端点的设备级别，不是请求头的版本 1。

只读 `static const TuDeviceQuery` 保证输入本身有效，调用后必须得到 FAULT，字节保持不变；这独立约束 copyout 权限检查。一个按页对齐的 8192 字节 RW 数组把 40 字节请求放在页尾前 24 字节，查询应跨两页成功；另把请求放在 `__user_image_end-24`，使后 16 字节落在未映射页，copyin 阶段须返回 FAULT 且前 24 字节不变。内核固定测试另外建立 RW+RO 两页 Task 页表，令跨界 `tu_copy_to_user` 在整段可写性预检时失败，并保持 RW 前缀哨兵。两个负例分别验证未映射后缀的 copyin 和只读后缀的 copyout 原子预检。

`tests/units/u10.c` 还以未对齐 ELF 基址和未对齐程序头偏移触发装载拒绝；这只覆盖本章固定 ELF 子集，不测试通用动态链接器。全部失败后 Task 页账本必须回收，下一次同槽分配使用新代际而不继承先前用户页内容。若某个用户程序返回非零，Task 以 a7=93 把状态交回调度器，`tu_run_user_unit` 返回非零，不会打印伪造的 U10 PASS。

记录复现时写下 `UNIT=10`、`PROFILE`、`DEVICES`、源码指纹与客体前驱标记。若固件链接失败，先核对本页十个目标的完整拼接、提供的纯 CPU trap/switch 是否各只有一个符号，以及用户 ELF 是否被嵌入；若陷入后停在异常，先检查 `sscratch=TRAPFRAME`、两套页表的 trampoline 映射、SIE 关闭窗口和用户段权限。若只在 RO/跨页负例失败，先区分 copyin 范围、copyout 全页预检与单页物理搬运，不能靠放宽 FAULT 期望使程序通过。下一章 [U11](11-context-isolation.md) 会在当前 Task 身份上建立 Context handle；U10 仍只开放 Device Query。
