# U13：按 Context 预留 GPU 虚拟地址，不分配显存

> 本页 `tu-source mode=replace` 按 `part` 保存 U13 的 GPUVA 区间账本历史文件，供 reservation 行为重放；当前参考实现以 `examples/tutorial/reference/` 为准。

[U12](12-buffer-objects.md) 让 Context 真正拥有 BO backing，并通过受检 guest 物理页做 DMA。但“有一段显存”和“预留一个 GPU 虚拟地址”仍是两件事。本章单独建立每 Context 的 GPUVA 区间账本；预留只占虚拟地址和对象引用，不创建页表、不占用 BO backing，也不会让 GPU 核自动访问这个地址。

从 U12 development 源继续，按每条 `tu-source` 的 `path` 收集代码块，并按 `part` 顺序拼接成相应文件的完整内容，再写入 `examples/tutorial/development/`。本章给出的 `task.c`、`uapi.c` 已包含前驱累计代码；每个路径只写入拼接后的完整文件。`support/tu_uapi.h` 已提供 op8/9 的 48/40 字节请求结构，`tests/user/u13.c` 与 `tests/units/u13.c` 是固定消费者。

```bash
make -C examples/tutorial run UNIT=13 PROFILE=development DEVICES=1
make -C examples/tutorial run UNIT=13 PROFILE=development DEVICES=6
```

两条命令都用拼接后的 development 源构建真实固件、独立设备镜像与用户 ELF；六卡拓扑不是六个新的程序。历史冻结回放记录表明，按 U00–U13 正文累积生成的隔离开发版曾在单、六卡配置通过 U13，参考版也曾通过；这不是对当前文稿编辑后的重新运行。核对当前运行时先看 U00–U12 累计标记，再看 `TU UNIT PASS unit=13`。

## GPUVA预留与PTE

本项目把合法 GPUVA 区间定为 `[0x10000,0x100000000)`，粒度 64 KiB。`address=0` 请求当前 Context 的最低可用连续空档；非零地址要求精确占用指定区间，若该区间已占用则失败。大小必须是非零的 64 KiB 整数倍，端点用减法检查，避免 `address+bytes` 溢出后误穿过 4 GiB 上界。

同一个 Context 的预留不能交叠，紧邻可以；不同 Context 允许相同 VA，因为后续页表根与所有权会分离。预留对象长期持有 Context 引用，ContextDestroy 因而 BUSY；释放要求原始起点和完整长度，不提供局部拆分。本章没有 BO 引用与映射引用，不能把 reserve 的成功说成已经有设备 PTE、访问权限或数据可读。

[CUDA Driver VMM 文档](https://docs.nvidia.com/cuda/cuda-driver-api/group__CUDA__VA.html)将地址保留、物理内存创建、映射和访问权限分成不同操作。本项目采用同一职责分离，GPUVA ABI 定义 exact 非零地址、64 KiB 粒度、全局 64 槽与自己的错误码。BO backing 由 U12 每卡 arena 管理；reserve 不改变 arena 空闲字节数，这由内核固定测试核对。

## 区间合同与范围常量

先写入 `examples/tutorial/development/kernel/gpuva.h`；下面这一个代码块就是该头文件的完整内容。

<!-- tu-source unit=13 path=kernel/gpuva.h mode=replace part=1/1 -->
```c
#ifndef RVOS_TUTORIAL_GPUVA_H
#define RVOS_TUTORIAL_GPUVA_H

#include "context.h"

#define TU_GPUVA_CAPACITY 64U
#define TU_GPUVA_GRANULARITY 65536ULL
#define TU_GPUVA_FIRST 0x10000ULL
#define TU_GPUVA_LIMIT 0x100000000ULL

int tu_gpuva_reserve(TuTask *owner, u64 context_handle, u64 requested,
                     u64 bytes, u64 *address);
int tu_gpuva_release(TuTask *owner, u64 context_handle, u64 address,
                     u64 bytes);
int tu_gpuva_drop_owner(TuTask *owner);

#endif
```
<!-- /tu-source -->

此接口只管理地址区间，不返回 BO backing 或设备页表根。范围从 0x10000 到 4 GiB 上界，64 KiB 对齐。release 必须精确匹配原预留，不能把 partial free 当成拆分。

## Context区间账本

每个 Context 的预留区间使用独立的 `first-fit` 账本，复用空洞时仍须检查本 Context 的重叠范围。`examples/tutorial/development/kernel/gpuva.c` 由下面四段代码按顺序拼成完整文件，区间记录和 reserve/release 的实现都在这里。

<!-- tu-source unit=13 path=kernel/gpuva.c mode=replace part=1/4 -->
```c
#include "gpuva.h"

typedef struct TuGpuVaRange {
    TuContext *context;
    u64 address;
    u64 bytes;
    u32 owner_slot;
    u32 owner_generation;
    u32 mapping_refs;
    bool active;
} TuGpuVaRange;

static TuGpuVaRange tu_gpuva_ranges[TU_GPUVA_CAPACITY];

static bool tu_gpuva_valid(u64 address, u64 bytes)
{
    return bytes && !(bytes & (TU_GPUVA_GRANULARITY - 1U)) &&
           address >= TU_GPUVA_FIRST &&
           !(address & (TU_GPUVA_GRANULARITY - 1U)) &&
           bytes <= TU_GPUVA_LIMIT - TU_GPUVA_FIRST &&
           address <= TU_GPUVA_LIMIT - bytes;
}

static bool tu_gpuva_intersects(const TuGpuVaRange *range,
                                u64 address, u64 bytes)
{
    return range->address < address + bytes &&
           address < range->address + range->bytes;
}
```
<!-- /tu-source -->

`TuGpuVaRange` 记录真实 Context 指针、Task 代际与地址区间，但此时没有显存 backing 或页表项。范围校验用减法保证结尾不越过 4 GiB，并要求起点和长度都是 64 KiB 粒度。相交判断只比较半开区间，邻接的两段因此可以并存；后续扫描还须限定同一个 Context。

<!-- tu-source unit=13 path=kernel/gpuva.c mode=replace part=2/4 -->
```c

int tu_gpuva_reserve(TuTask *owner, u64 context_handle, u64 requested,
                     u64 bytes, u64 *address)
{
    TuContext *context;
    TuGpuVaRange *free_slot = NULL;
    u64 candidate;
    int status;

    if (!owner || !address || !bytes ||
        (bytes & (TU_GPUVA_GRANULARITY - 1U)) ||
        bytes > TU_GPUVA_LIMIT - TU_GPUVA_FIRST ||
        (requested && !tu_gpuva_valid(requested, bytes)))
        return TU_UAPI_INVALID;
    status = tu_context_acquire(owner, context_handle, &context);
    if (status != TU_UAPI_OK)
        return status;
    for (u32 slot = 0; slot < TU_GPUVA_CAPACITY; ++slot) {
        if (!tu_gpuva_ranges[slot].active) {
            free_slot = &tu_gpuva_ranges[slot];
            break;
        }
    }
    if (!free_slot) {
        tu_context_put(context);
        return TU_UAPI_NO_MEMORY;
    }
    candidate = requested ? requested : TU_GPUVA_FIRST;
    for (;;) {
        bool conflict = false;
        u64 next = TU_GPUVA_LIMIT;

        if (!tu_gpuva_valid(candidate, bytes)) {
            tu_context_put(context);
            return TU_UAPI_NO_MEMORY;
        }
        for (u32 slot = 0; slot < TU_GPUVA_CAPACITY; ++slot) {
            const TuGpuVaRange *range = &tu_gpuva_ranges[slot];

            if (!range->active || range->context != context ||
                !tu_gpuva_intersects(range, candidate, bytes))
                continue;
            if (requested) {
                tu_context_put(context);
                return TU_UAPI_INVALID;
            }
            if (range->address + range->bytes < next)
                next = range->address + range->bytes;
            conflict = true;
        }
        if (!conflict)
            break;
        candidate = next;
    }
    *free_slot = (TuGpuVaRange){context, candidate, bytes,
                                owner->slot, owner->generation, 0, true};
    *address = candidate;
    return TU_UAPI_OK; /* The reservation holds the acquired Context ref. */
}
```
<!-- /tu-source -->

`reserve` 从可信当前 Task 的 Context 取得引用，确认 64 个全局槽中仍有空位。指定非零地址时只接受精确落点，重叠立即 INVALID；自动地址则从最低合法页开始，把冲突候选推进到最早结束的区间末尾并重新扫描。找到完整空洞后才发布记录，长期持有已取得的 Context 引用，但没有动 BO arena。

<!-- tu-source unit=13 path=kernel/gpuva.c mode=replace part=3/4 -->
```c

int tu_gpuva_release(TuTask *owner, u64 context_handle, u64 address,
                     u64 bytes)
{
    TuContext *context;
    int status;

    if (!tu_gpuva_valid(address, bytes))
        return TU_UAPI_INVALID;
    status = tu_context_resolve(owner, context_handle, &context);
    if (status != TU_UAPI_OK)
        return status;
    for (u32 slot = 0; slot < TU_GPUVA_CAPACITY; ++slot) {
        TuGpuVaRange *range = &tu_gpuva_ranges[slot];

        if (!range->active || range->context != context ||
            range->address != address || range->bytes != bytes)
            continue;
        if (range->mapping_refs)
            return TU_UAPI_BUSY;
        range->active = false;
        tu_context_put(range->context);
        range->context = NULL;
        return TU_UAPI_OK;
    }
    return TU_UAPI_INVALID;
}
```
<!-- /tu-source -->

`release` 要求整个地址与长度精确对应一条当前 Context 的活预留，不能悄悄做部分拆分。若未来映射引用尚在，它返回 BUSY 而不释放；当前 U13 还没有建立这些映射。成功撤销活记录后才放掉长期 Context 引用，重复释放或错误范围返回 INVALID。

<!-- tu-source unit=13 path=kernel/gpuva.c mode=replace part=4/4 -->
```c

int tu_gpuva_drop_owner(TuTask *owner)
{
    if (!owner)
        return TU_UAPI_INVALID;
    for (u32 slot = 0; slot < TU_GPUVA_CAPACITY; ++slot) {
        TuGpuVaRange *range = &tu_gpuva_ranges[slot];

        if (!range->active || range->owner_slot != owner->slot ||
            range->owner_generation != owner->generation)
            continue;
        if (range->mapping_refs)
            return TU_UAPI_EXECUTION;
        range->active = false;
        tu_context_put(range->context);
        range->context = NULL;
    }
    return TU_UAPI_OK;
}
```
<!-- /tu-source -->

`drop_owner` 在 Task 正常退出时核对可信 owner 槽与代际，逐条撤销其活预留。若存在映射引用，返回错误让上层先停止清理，不能释放仍被 GPUVM 使用的区间。正常路径释放各区间所持的 Context 引用，使后续 BO、Context 和 Task 页清理按既定顺序继续。

## Task 退出的清理顺序

`examples/tutorial/development/kernel/task.c` 由下面六段代码拼成完整文件；前驱的 Task 装载与调度逻辑也包含在内。

<!-- tu-source unit=13 path=kernel/task.c mode=replace part=1/6 -->
```c
#include "task.h"
#include "user_loader.h"
#include "trap.h"
#if TU_UNIT >= 11
#include "context.h"
#endif
#if TU_UNIT >= 12
#include "bo.h"
#endif
#if TU_UNIT >= 13
#include "gpuva.h"
#endif

extern u64 kernel_satp;
extern void tu_irq_entry(void);
extern u8 tu_user_u10_start[], tu_user_u10_end[];
#if TU_UNIT >= 11
extern u8 tu_user_u11_start[], tu_user_u11_end[];
#endif
#if TU_UNIT >= 12
extern u8 tu_user_u12_start[], tu_user_u12_end[];
#endif
#if TU_UNIT >= 13
extern u8 tu_user_u13_start[], tu_user_u13_end[];
#endif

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
```
<!-- /tu-source -->

`task.c` 在 U13 条件下引入 GPUVA 清理接口和 u13 用户 ELF，保留前驱 Context、BO 的条件编译入口。每个 Task 槽有自己的代际和内核栈顶，`proc_mapstacks` 为各槽分配一页可读写物理页，并在栈间留下未映射的 guard 页。映射失败在启动阶段直接终止，避免之后切换到没有有效内核栈的 Task；这里尚未操作 GPU 虚拟地址。

<!-- tu-source unit=13 path=kernel/task.c mode=replace part=2/6 -->
```c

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
```
<!-- /tu-source -->

`tu_task_current` 返回调度器正在运行的 Task，后续 UAPI 以它作为 owner，而不信任用户传入的身份。页分配记录物理页及用途，达到 Task 页数上限或 DMA 分配失败时停止。`tu_task_map_page` 先检查用户 VA、物理页对齐和 R/W/X 组合，再逐级建立 CPU 用户页表；遇到已有超级页项会拒绝，避免把 4 KiB 页误接到叶节点。末级叶项的占用检查和写入紧接在下一段。

<!-- tu-source unit=13 path=kernel/task.c mode=replace part=3/6 -->
```c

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
#if TU_UNIT >= 13
    if (tu_gpuva_drop_owner(task) != TU_UAPI_OK)
        panic("tutorial GPUVA owner cleanup still referenced");
#endif
#if TU_UNIT >= 12
    if (tu_bo_drop_owner(task) != TU_UAPI_OK)
        panic("tutorial BO owner cleanup not quiet");
#endif
#if TU_UNIT >= 11
    tu_context_drop_owner(task);
#endif
    while (task->page_count)
        dma_free_pages(&task->pages[--task->page_count]);
    task->user_table.root_ppn.value = 0;
    task->trap = NULL;
    task->state = TU_TASK_UNUSED;
}

static _Noreturn void tu_task_entry(void)
{
    tu_user_return();
    __builtin_unreachable();
}

int tu_task_prepare(TuTask *task, u32 slot, const u8 *elf, size_t bytes)
{
    u64 root;
    u64 user_status;
```
<!-- /tu-source -->

末级 CPU 页表项只有在未占用时才写入物理页号、权限与有效位，重复映射返回失败。`tu_task_release` 的顺序是先撤销 GPUVA 预留，再清理 BO、Context，最后归还 Task 的 CPU 页；这样预留持有的 Context 引用不会阻止 Context 清理。若 GPUVA 仍有映射引用，清理函数返回错误并触发 panic，不能释放仍被使用的地址。`tu_task_prepare` 的入口随后建立新 Task，失败时也走同一个释放顺序。

<!-- tu-source unit=13 path=kernel/task.c mode=replace part=4/6 -->
```c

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
}
```
<!-- /tu-source -->

`tu_task_prepare` 为槽分配新的代际号和用户根页表，装载 ELF 后设置用户栈、入口和返回内核的陷入上下文。任一步失败都跳到 `tu_task_release`，防止留下半初始化的页或对象。`tu_task_yield` 只接受 RUNNING Task，切成 READY 后把控制权交回调度器，回来时恢复 RUNNING；GPUVA 预留仍属于原 Task 和 Context，yield 本身不释放它。

<!-- tu-source unit=13 path=kernel/task.c mode=replace part=5/6 -->
```c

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
#if TU_UNIT >= 11
    else if (unit == 11U) {
        start = tu_user_u11_start;
        end = tu_user_u11_end;
    }
#endif
#if TU_UNIT >= 12
    else if (unit == 12U) {
        start = tu_user_u12_start;
        end = tu_user_u12_end;
    }
#endif
```
<!-- /tu-source -->

`tu_task_exit` 记录退出码并把任务标为 EXITED，再切回调度器；已退出任务若意外恢复会触发 panic。`tu_run_user_unit` 保存原来的中断使能状态，按 unit 号选择内嵌 ELF 的起止边界。这里列出 U10–U12 的选择，U13 分支在下一段接续；这些边界只决定装载哪个用户程序，不参与 GPUVA 范围分配。

<!-- tu-source unit=13 path=kernel/task.c mode=replace part=6/6 -->
```c
#if TU_UNIT >= 13
    else if (unit == 13U) {
        start = tu_user_u13_start;
        end = tu_user_u13_end;
    }
#endif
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

U13 分支选择 u13 ELF，空 ELF 或未知 unit 立即失败。运行器为各 Task 槽装载独立实例，最多调度 64 轮，并要求所有实例退出且每个槽都至少 yield 一次。调度器在用户 Task 停止运行后才调用 `tu_task_release`，因此 GPUVA→BO→Context→用户页的回收顺序有明确静止边界。最后恢复中断状态并返回累计结果，用户检查失败或未按预期 yield 都会使该 unit 失败。

本章再加一个 u13 ELF 选择，装载为两份独立 Task 实例。Task 退出先丢预留，再清 BO 与 Context，最后释放用户页。这里并没有新增用户态 GPU launch 或显存映射。

## op8/9 的用户请求边界

`examples/tutorial/development/kernel/uapi.c` 由下面七段代码拼成完整文件，保留已有请求入口并加入 VA reserve/release。

<!-- tu-source unit=13 path=kernel/uapi.c mode=replace part=1/7 -->
```c
#include "uapi.h"
#include "usercopy.h"
#include "tu_contract.h"
#if TU_UNIT >= 11
#include "context.h"
#endif
#if TU_UNIT >= 12
#include "bo.h"
#endif
#if TU_UNIT >= 13
#include "gpuva.h"
#endif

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
```
<!-- /tu-source -->

`tu_header_valid` 要求 ABI 版本、结构大小和两个保留字段都精确匹配，后面的各请求共用此门槛。设备查询先从当前 Task 的 CPU 用户页复制请求，检查 ordinal 和输出字段初值，再确认请求区域可写。BAR 尚未就绪返回 NOT_READY；成功时读取设备版本、能力和 64 位 VRAM 大小并写回用户页。copyin/copyout 的失败是 FAULT，输入格式错误则是 INVALID，二者不混用。

<!-- tu-source unit=13 path=kernel/uapi.c mode=replace part=2/7 -->
```c

#if TU_UNIT >= 11
static TuS64 tu_create(TuTask *task, u64 address)
{
    TuContextCreate request;
    u64 handle;
    int result;

    if (tu_copy_from_user(&task->user_table, &request, address,
                          sizeof(request)) != 0)
        return TU_UAPI_FAULT;
    if (!tu_header_valid(&request.header, sizeof(request)) ||
        request.flags || request.handle ||
        request.device >= tu_device_count)
        return TU_UAPI_INVALID;
    if (tu_user_access(&task->user_table, address, sizeof(request),
                       PTE_W) != 0)
        return TU_UAPI_FAULT;
    result = tu_context_create(task, request.device, &handle);
    if (result != TU_UAPI_OK)
        return result;
    request.handle = handle;
    if (tu_copy_to_user(&task->user_table, address, &request,
                        sizeof(request)) != 0) {
        tu_context_rollback(task, handle);
        return TU_UAPI_FAULT;
    }
    return TU_UAPI_OK;
}

static TuS64 tu_destroy(TuTask *task, u64 address)
{
    TuContextDestroy request;

    if (tu_copy_from_user(&task->user_table, &request, address,
                          sizeof(request)) != 0)
        return TU_UAPI_FAULT;
    if (!tu_header_valid(&request.header, sizeof(request)))
        return TU_UAPI_INVALID;
    if (tu_user_access(&task->user_table, address, sizeof(request),
                       PTE_W) != 0)
        return TU_UAPI_FAULT;
    return tu_context_destroy(task, request.handle);
}
```
<!-- /tu-source -->

ContextCreate 只接受零 flags、零输出 handle 和有效设备序号，并要求请求页可写后才创建 Context。创建成功却无法把 handle 写回时，`tu_context_rollback` 撤销新对象，避免留下用户无法引用的 Context。ContextDestroy 复制并校验输入后交给对象层处理；有 GPUVA 预留持有 Context 引用时，对象层会拒绝销毁。两条入口都使用当前 Task 的身份，用户请求不能指定其他 owner。

<!-- tu-source unit=13 path=kernel/uapi.c mode=replace part=3/7 -->
```c

static TuS64 tu_info(TuTask *task, u64 address)
{
    TuContextInfo request;
    u32 device;
    u64 generation;
    int result;

    if (tu_copy_from_user(&task->user_table, &request, address,
                          sizeof(request)) != 0)
        return TU_UAPI_FAULT;
    if (!tu_header_valid(&request.header, sizeof(request)) ||
        request.device || request.state || request.device_generation)
        return TU_UAPI_INVALID;
    if (tu_user_access(&task->user_table, address, sizeof(request),
                       PTE_W) != 0)
        return TU_UAPI_FAULT;
    result = tu_context_info(task, request.handle, &device,
                             &generation);
    if (result != TU_UAPI_OK)
        return result;
    request.device = device;
    request.state = TU_CONTEXT_ACTIVE;
    request.device_generation = generation;
    if (tu_copy_to_user(&task->user_table, address, &request,
                        sizeof(request)) != 0)
        return TU_UAPI_FAULT;
    return TU_UAPI_OK;
}
#endif
```
<!-- /tu-source -->

ContextInfo 把用户请求复制到内核后，验证输出字段初值为零且请求页可写。`tu_context_info` 用 handle 和当前 Task 身份解析对象，返回设备号与设备代际。成功后才写入 ACTIVE 状态和结果；解析失败原样返回对象层错误，copyout 失败单独报告 FAULT。这段仅查询现有 Context，不建立 GPUVA 预留。

<!-- tu-source unit=13 path=kernel/uapi.c mode=replace part=4/7 -->
```c

#if TU_UNIT >= 13
static TuS64 tu_va_reserve_request(TuTask *task, u64 address)
{
    TuVaReserve request;
    u64 reserved;
    int status;

    if (tu_copy_from_user(&task->user_table, &request, address,
                          sizeof(request)) != 0)
        return TU_UAPI_FAULT;
    if (!tu_header_valid(&request.header, sizeof(request)) ||
        request.flags || request.reserved)
        return TU_UAPI_INVALID;
    if (tu_user_access(&task->user_table, address, sizeof(request),
                       PTE_W) != 0)
        return TU_UAPI_FAULT;
    status = tu_gpuva_reserve(task, request.context, request.address,
                              request.bytes, &reserved);
    if (status != TU_UAPI_OK)
        return status;
    request.address = reserved;
    if (tu_copy_to_user(&task->user_table, address, &request,
                        sizeof(request)) != 0) {
        if (tu_gpuva_release(task, request.context, reserved,
                             request.bytes) != TU_UAPI_OK)
            panic("tutorial GPUVA reserve rollback failed");
        return TU_UAPI_FAULT;
    }
    return TU_UAPI_OK;
}

static TuS64 tu_va_release_request(TuTask *task, u64 address)
{
    TuVaRelease request;

    if (tu_copy_from_user(&task->user_table, &request, address,
                          sizeof(request)) != 0)
        return TU_UAPI_FAULT;
    if (!tu_header_valid(&request.header, sizeof(request)))
        return TU_UAPI_INVALID;
    return tu_gpuva_release(task, request.context, request.address,
                            request.bytes);
}
#endif
```
<!-- /tu-source -->

op8 的 reserve 请求先通过 copyin、header/flags 检查和整段可写性检查，才把 Context、地址与长度交给区间账本。若自动选址，账本返回的地址经 `request.address` 写回；copyout 失败会精确释放刚创建的预留，回滚失败则表明内核状态已不可信。op9 的 release 只有输入，copyin 和 header 检查后直接按原地址与长度释放，不要求请求页可写。两者都把当前 Task 作为 owner，不能凭用户填写 Context handle 越过所有权检查。

op8 可能把自动选中的地址写回，因此先完整 copyin、核对 header/flags，再检查整段请求可写。预留成功后才修改输出地址；若 copyout 意外失败，立即按同一 Context 与完整范围释放刚发布的预留。回滚失败是内核不变量被破坏，不可把这类状态报告为普通 FAULT 后继续运行。

<!-- tu-source unit=13 path=kernel/uapi.c mode=replace part=5/7 -->
```c

#if TU_UNIT >= 12
static TuS64 tu_bo_create_request(TuTask *task, u64 address)
{
    TuBoCreate request;
    u64 handle;
    int status;

    if (tu_copy_from_user(&task->user_table, &request, address,
                          sizeof(request)) != 0)
        return TU_UAPI_FAULT;
    if (!tu_header_valid(&request.header, sizeof(request)) ||
        request.handle || request.flags || request.reserved)
        return TU_UAPI_INVALID;
    if (tu_user_access(&task->user_table, address, sizeof(request),
                       PTE_W) != 0)
        return TU_UAPI_FAULT;
    status = tu_bo_create(task, request.context, request.bytes, &handle);
    if (status != TU_UAPI_OK)
        return status;
    request.handle = handle;
    if (tu_copy_to_user(&task->user_table, address, &request,
                        sizeof(request)) != 0) {
        if (tu_bo_destroy(task, request.context, handle) != TU_UAPI_OK)
            panic("tutorial BO create rollback failed");
        return TU_UAPI_FAULT;
    }
    return TU_UAPI_OK;
}

static TuS64 tu_bo_destroy_request(TuTask *task, u64 address)
{
    TuBoDestroy request;

    if (tu_copy_from_user(&task->user_table, &request, address,
                          sizeof(request)) != 0)
        return TU_UAPI_FAULT;
    if (!tu_header_valid(&request.header, sizeof(request)))
        return TU_UAPI_INVALID;
    return tu_bo_destroy(task, request.context, request.handle);
}
```
<!-- /tu-source -->

BO 创建入口沿用 U12 的协议：验证零输出 handle、flags 和保留字段，再确认可写请求页，随后在指定 Context 的设备 arena 中创建 backing。若 handle 写回失败，它会销毁新 BO，防止 backing 泄漏。BO 销毁只需输入结构和有效 header，最终由对象层检查归属与忙状态。这里的 BO backing 与本章 GPUVA reserve 的虚拟地址账本是两个独立对象。

<!-- tu-source unit=13 path=kernel/uapi.c mode=replace part=6/7 -->
```c

static TuS64 tu_bo_copy_request(TuTask *task, u64 address)
{
    TuBoCopy request;

    if (tu_copy_from_user(&task->user_table, &request, address,
                          sizeof(request)) != 0)
        return TU_UAPI_FAULT;
    if (!tu_header_valid(&request.header, sizeof(request)) ||
        request.reserved || request.direction > TU_BO_COPY_D2H)
        return TU_UAPI_INVALID;
    return tu_bo_copy_user(task, request.context, request.handle,
                           request.offset, request.user_va, request.bytes,
                           request.direction);
}
#endif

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
#if TU_UNIT >= 11
    if (operation == TU_UAPI_CONTEXT_CREATE) {
        if (bytes != sizeof(TuContextCreate))
            return TU_UAPI_INVALID;
        return tu_create(task, address);
    }
    if (operation == TU_UAPI_CONTEXT_DESTROY) {
        if (bytes != sizeof(TuContextDestroy))
            return TU_UAPI_INVALID;
        return tu_destroy(task, address);
    }
    if (operation == TU_UAPI_CONTEXT_INFO) {
        if (bytes != sizeof(TuContextInfo))
            return TU_UAPI_INVALID;
        return tu_info(task, address);
    }
#endif
```
<!-- /tu-source -->

BO copy 入口检查方向不超过 D2H，并把 offset、用户 VA、字节数交给 BO 层执行受检传输；请求读取失败与格式错误分别返回 FAULT、INVALID。分发器先拒绝不存在的 Task，再对设备查询和 Context 三种操作逐一核对请求结构的精确字节数。长度匹配后才进入对应处理函数，防止短结构被当作完整请求读取。U12 与 U13 的新增操作在下一段接续同一个分发链。

<!-- tu-source unit=13 path=kernel/uapi.c mode=replace part=7/7 -->
```c
#if TU_UNIT >= 12
    if (operation == TU_UAPI_BO_CREATE) {
        if (bytes != sizeof(TuBoCreate))
            return TU_UAPI_INVALID;
        return tu_bo_create_request(task, address);
    }
    if (operation == TU_UAPI_BO_DESTROY) {
        if (bytes != sizeof(TuBoDestroy))
            return TU_UAPI_INVALID;
        return tu_bo_destroy_request(task, address);
    }
    if (operation == TU_UAPI_BO_COPY) {
        if (bytes != sizeof(TuBoCopy))
            return TU_UAPI_INVALID;
        return tu_bo_copy_request(task, address);
    }
#endif
#if TU_UNIT >= 13
    if (operation == TU_UAPI_VA_RESERVE) {
        if (bytes != sizeof(TuVaReserve))
            return TU_UAPI_INVALID;
        return tu_va_reserve_request(task, address);
    }
    if (operation == TU_UAPI_VA_RELEASE) {
        if (bytes != sizeof(TuVaRelease))
            return TU_UAPI_INVALID;
        return tu_va_release_request(task, address);
    }
#endif
    return TU_UAPI_NOT_SUPPORTED;
}
```
<!-- /tu-source -->

分发器在 U12 条件下接受 BO 创建、销毁和复制，在 U13 条件下再开放 VA reserve 与 release。每个 opcode 都先比较 `bytes` 与对应结构的 `sizeof`，不符合即 INVALID，符合才调用上面读取请求的函数。未知 opcode 统一返回 NOT_SUPPORTED，避免落进相似结构的其他入口。这里的 `TU_UNIT` 仅控制阶段可用性，不改变 op8/9 的所有权与精确区间语义。

op9 的请求只有输入，copyin 的读权限足够，不能强制要求用户页可写。它把当前 Task 身份传给区间账本，后者再核对 Context 与精确范围；固定检查会用真实只读用户页调用同一分发器。分发器按 op8/9 的 48/40 字节精确大小拒绝错位请求，未知操作仍返回 NOT_SUPPORTED。

## 输入输出与失败示例

真实 U 态程序在每个 Task 中创建两个 Context，使它们都在 `0x20000` 预留 64 KiB，两个返回都必须是这个地址；同一 Context 再占 `0x20000` 则 INVALID，而紧邻 `0x30000` 成功。之后 `address=0` 的 first-fit 应返回 `0x10000`，释放后再次自动预留仍应复用 `0x10000`。两个 Task 都在预留活跃期间真实 yield，不能把 Task 切换错误地当作释放或转移所有权。

负例覆盖零长度、非 64 KiB 长度、地址未对齐、顶端溢出、`0xffff0000+2*64KiB` 越上界、请求 flags/reserved 非零与传入字节数不符。与越界相对，最后一整页 `0xffff0000+64KiB` 必须成功并能精确释放。已有预留时 ContextDestroy 返回 BUSY；局部释放、错误长度和重复释放均 INVALID，不暗中把一条区间拆成两条。

slot 0 显式释放全部区间和 Context；slot 1 带着第二个 Context 的一个活预留正常退出，触发 Task 的 VA→BO→Context 清理顺序。内核在两份用户实例退出后创建自己的 Context，先用另一个合成 owner 身份触发 STALE，再自动预留满全局 64 槽。第 65 个请求须返回 NO_MEMORY，逐个释放后 ContextDestroy 才成功。跨 owner 检查位于受信原语层，两真实用户 Task 则覆盖各自的系统调用与退出路径。

内核固定检查还把合法 `TuVaRelease` 放进真实只读 U 页，并经同一个 `tu_uapi_dispatch` 入口释放，证明只有输入的 op9 不需要请求页写权限。它在用户运行前后读取每张卡真实 BO arena 的 free extents 总和，数值必须不变；这比另设一个总为零的假“显存占用计数”更能约束 reserve 实现。该检查不说明未来 VM_MAP 也不占 backing 或没有 PTE。

## 清理与排错

如果两个 Context 相同 VA 互相排斥，检查冲突比较是否只过滤当前 Context，而不是扫描所有设备对象。若 first-fit 返回 `0x40000` 而 `0x10000` 明明空闲，检查候选推进时是否按较早结束的冲突区间重新扫描，不能因槽数组顺序跳过可用缝隙。若容量在用户 Task 退出后不足 64 槽，先查 `tu_gpuva_drop_owner` 是否在 `tu_context_drop_owner` 之前释放持有的长期引用。

U13 的 reservation 只占 Context 的虚拟地址区间并持有相应长期引用，BO arena 的空闲量保持不变。用户请求的 CPU 页权限在 UAPI copyin/copyout 处校验，设备对 GPUVA 的权限要等页表发布后逐次检查。[U14](14-gpu-page-walker.md) 把一条完整 reservation 关联到 BO backing，建立 Context L1/L2 PTE 与设备访问故障记录。
