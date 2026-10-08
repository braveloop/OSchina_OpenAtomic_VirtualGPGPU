# U11：Context 所有者、代际 Handle 与任务退出清理

> 本页 `tu-source mode=replace` 按 `part` 保存 U11 的 Context 与 Task 清理历史文件，供本章 owner/代际合同重放；当前参考实现以 `examples/tutorial/reference/` 为准。

[U10](10-user-gpu-uapi.md) 已让两个 U 态 Task 经受检 ecall 查询设备属性，每次请求仍没有长期 GPU 对象。U11 在同一用户页表、Trap 与 copyin/copyout 边界上新增 Context：对象绑定一张已枚举卡和创建它的 Task，用户只持有带代际的 64 位 opaque handle。Create、Info 和 Destroy 每次核对 owner、slot generation 与设备 Reset generation；Task 退出负责释放本任务仍活着的 Context，为 [U12](12-buffer-objects.md) 的 BO 归属提供根对象。

从 U10 的 development 结果继续，本章给出 `examples/tutorial/development/kernel/context.h` 一段、`kernel/context.c` 两段、`kernel/task.c` 六段、`kernel/uapi.c` 四段完整源码；同一路径按 part 顺序拼接后覆盖该文件。U10 只有 Query，本章才把 Create、Destroy、Info 接入私有分发器，并在 Task 退出时清理仍活着的 Context。固定消费者是累计嵌入的 U10、U11 两个用户 ELF 资产；本章选择 U11 ELF 装载为两份页表独立的 Task 实例，并运行 `tests/units/u11.c` 的内核层容量/所有权检查。它们由构建器提供，不能更改测试来掩盖开发版 TODO；普通对照节选不参与源码拼接。

```bash
make -C examples/tutorial run UNIT=11 PROFILE=development DEVICES=1
make -C examples/tutorial run UNIT=11 PROFILE=development DEVICES=6
```

两条命令分别从 U00–U10 前驱源码构建 U11 开发版单卡和六卡固件、用户 ELF 与设备镜像；不会因 reference 已实现而替换开发文件。成功客体在 U10 标记之后输出 `TU UNIT PASS unit=11`，外层汇总 markers=12；若 Create 仍返回 TODO/NOT_SUPPORTED，必须非零失败。reference 单、六卡是另行运行的对照；按正文生成的隔离开发版 U11 单、六卡也已有真实 PASS，原始 development TODO 骨架仍需逐章实现。

## 先区分两种“代际”

Context 表固定为全局 32 槽。用户 handle 的低 32 位是 `slot+1`，高 32 位是该槽的分配代际；低位零或槽外值直接失效，释放后再次使用旧高位也失效。槽代际从零开始，首次分配先变成一，到 `UINT32_MAX` 后退休该槽而不回绕；这阻止旧 handle 在代际回绕后误指新对象。内核查找还同时比较所有者 Task 的 `(slot,generation)`，因此别的 Task 即使获知完整 handle 也不能操作该对象。

另一个字段 `device_generation` 是创建 Context 时从该卡 `GPGPU_REG_RESET_GENERATION` 读出的快照，UAPI Info 把它作为零扩展的 64 位整数返回。它不是 handle 高位的槽代际，也不是本章已经实现的资源 epoch；设备 reset 与 Context 槽复用属于两个不同的生命周期。Info 的 `state=TU_CONTEXT_ACTIVE` 只表示当前所有者的这个对象仍占槽，本章尚不提供自动 primary 再激活或跨设备迁移。把这两类代际混写，会让后续 BO/GPUVA 的 stale 判断无法解释。

下面完整头文件只声明对象容量及三个用户操作与两个清理入口，不公开 `TuContext` 的内部字段给用户程序。所有入口都接受内核已经确定的 `TuTask *owner`，而不是从请求结构里读一个自称的所有者。用户只看到 `support/tu_uapi.h` 的 32/24/40 字节请求布局；固定头文件中的 `TuTask` 则属于内核私有类型。

<!-- tu-source unit=11 path=kernel/context.h mode=replace part=1/1 -->
```c
#ifndef RVOS_TUTORIAL_CONTEXT_H
#define RVOS_TUTORIAL_CONTEXT_H

#include "task.h"

#define TU_CONTEXT_CAPACITY 32U

int tu_context_create(TuTask *owner, u32 device, u64 *handle);
int tu_context_destroy(TuTask *owner, u64 handle);
int tu_context_info(TuTask *owner, u64 handle, u32 *device,
                    u64 *device_generation);
void tu_context_rollback(TuTask *owner, u64 handle);
void tu_context_drop_owner(TuTask *owner);

#endif
```
<!-- /tu-source -->

头文件把全局容量固定为 32，并让所有原语显式接收已在内核确定的 Task 所有者。`create`、`destroy`、`info` 产生错误码，`rollback` 和 `drop_owner` 属于失败与退出清理，不是新增的用户 op。此层只管理身份与生命周期，没有把 Context 指针、BAR 或 VRAM offset 暴露给用户。

## Context 表如何保证复用不产生旧句柄

`tu_context_owned` 是唯一的句柄查找点。它先检查低位槽和高位代际，再检查对象是否 active，最后检查 Task 的槽与代际；任一失败统一返回空，由公开操作转成 STALE。这样不向外泄漏“对象存在但属于别的 Task”和“槽已经释放”的区别。该内核原语有显式 owner 参数只是为了复用当前 Task 身份与固定内核测试，真正 UAPI 的 owner 始终由 `tu_task_current()` 确定，不能让用户选择。

完整 `examples/tutorial/development/kernel/context.c` 共 2 段，按编号拼接。

<!-- tu-source unit=11 path=kernel/context.c mode=replace part=1/2 -->
```c
#include "context.h"
#include "tu_contract.h"

typedef struct TuContext {
    u32 slot_generation;
    u32 owner_slot;
    u32 owner_generation;
    u32 device;
    u32 device_generation;
    u32 references;
    bool active;
} TuContext;

static TuContext tu_contexts[TU_CONTEXT_CAPACITY];

static TuContext *tu_context_owned(TuTask *owner, u64 handle)
{
    u32 lower = (u32)handle;
    u32 generation = (u32)(handle >> 32);
    TuContext *context;

    if (!owner || !lower || lower > TU_CONTEXT_CAPACITY || !generation)
        return NULL;
    context = &tu_contexts[lower - 1U];
    if (!context->active || context->slot_generation != generation ||
        context->owner_slot != owner->slot ||
        context->owner_generation != owner->generation)
        return NULL;
    return context;
}

int tu_context_create(TuTask *owner, u32 device, u64 *handle)
{
    TuContext *context = NULL;
    volatile u32 *regs;

    if (!owner || !handle || device >= tu_device_count)
        return TU_UAPI_INVALID;
    for (u32 slot = 0; slot < TU_CONTEXT_CAPACITY; ++slot) {
        if (!tu_contexts[slot].active &&
            tu_contexts[slot].slot_generation != ~0U) {
            context = &tu_contexts[slot];
            break;
        }
    }
    if (!context)
        return TU_UAPI_NO_MEMORY;
    regs = (volatile u32 *)tu_devices[device].bar[0].addr;
    if (!regs)
        return TU_UAPI_NOT_READY;
    ++context->slot_generation;
    context->owner_slot = owner->slot;
    context->owner_generation = owner->generation;
    context->device = device;
    context->device_generation =
```
<!-- /tu-source -->

内部表保存槽代际、Task 槽与 Task 代际、设备号及创建时的设备 reset generation。`tu_context_owned` 只在所有比较都成立时返回活对象，外部看到的失败统一为 STALE；这避免泄漏其它 Task 是否持有相同低位槽。Create 在可用槽中先跳过已达最大代际的退休槽，再读取本卡 MMIO 快照并发布新的 opaque handle。

<!-- tu-source unit=11 path=kernel/context.c mode=replace part=2/2 -->
```c
        regs[GPGPU_REG_RESET_GENERATION / sizeof(u32)];
    context->references = 0;
    context->active = true;
    *handle = ((u64)context->slot_generation << 32) |
              (u32)(context - tu_contexts + 1U);
    return TU_UAPI_OK;
}

int tu_context_destroy(TuTask *owner, u64 handle)
{
    TuContext *context = tu_context_owned(owner, handle);

    if (!context)
        return TU_UAPI_STALE;
    if (context->references)
        return TU_UAPI_BUSY;
    context->active = false;
    return TU_UAPI_OK;
}

int tu_context_info(TuTask *owner, u64 handle, u32 *device,
                    u64 *device_generation)
{
    TuContext *context = tu_context_owned(owner, handle);

    if (!context)
        return TU_UAPI_STALE;
    if (!device || !device_generation)
        return TU_UAPI_INVALID;
    *device = context->device;
    *device_generation = context->device_generation;
    return TU_UAPI_OK;
}

void tu_context_rollback(TuTask *owner, u64 handle)
{
    TuContext *context = tu_context_owned(owner, handle);

    if (context)
        context->active = false;
}

void tu_context_drop_owner(TuTask *owner)
{
    if (!owner)
        return;
    for (u32 slot = 0; slot < TU_CONTEXT_CAPACITY; ++slot) {
        TuContext *context = &tu_contexts[slot];

        if (context->active && context->owner_slot == owner->slot &&
            context->owner_generation == owner->generation)
            context->active = false;
    }
}
```
<!-- /tu-source -->

Destroy 只有在没有引用时才能清 active，给后续 BO 和 GPUVA 生命周期留出真实 BUSY 边界。Info 返回设备号及创建时的设备代际快照，不把 handle 的槽代际误当设备代际。Rollback 与 Task-exit 清理只处理本 Task 拥有的对象并保留槽代际；它们不会神奇地取消尚未出现的 GPU 工作或异步引用。

`tu_context_create` 在有效卡号与可用槽之后读取当前卡 BAR0 的 reset generation，再写入所有者与 slot generation 并发布 handle。这个 handle 建立 Context 身份；VRAM、GPUVA 页表和命令引用由后续对象分别取得。`tu_context_destroy` 保留槽代际并清 active；有对象持有 `references` 时返回 BUSY，本章正常路径引用数为零。`tu_context_rollback` 撤销 Create 后的 copyout 失败，Task 退出时 `tu_context_drop_owner` 清理该 Task 的活对象。

## 先接 Task 退出清理，再扩展 UAPI

U10 的 Task 只知道 U10 用户 ELF，退出时只回收页表与用户页。U11 在 Task 释放页表前清掉该所有者仍活着的 Context，并把 U11 ELF 纳入可选择的嵌入资产。下面六段拼接为完整 `examples/tutorial/development/kernel/task.c`，前驱页分配、协作切换与本章新增的 Context 清理同处一文件。保留 `#if TU_UNIT >= 11`，让 U10 独立镜像仍按自身可见代码编译。

<!-- tu-source unit=11 path=kernel/task.c mode=replace part=1/6 -->
```c
#include "task.h"
#include "user_loader.h"
#include "trap.h"
#if TU_UNIT >= 11
#include "context.h"
#endif

extern u64 kernel_satp;
extern void tu_irq_entry(void);
extern u8 tu_user_u10_start[], tu_user_u10_end[];
#if TU_UNIT >= 11
extern u8 tu_user_u11_start[], tu_user_u11_end[];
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

TuTask *tu_task_current(void)
{
    return tu_running;
}
```
<!-- /tu-source -->

`task.c` 在 U11 才引入 Context 头与 U11 用户 ELF 符号，U10 独立镜像不链接不存在的对象。两个永久内核栈仍由 `proc_mapstacks` 逐槽映射，并留 guard 页。`tu_task_current` 只从受信调度器状态返回当前 Task，用户请求不能伪造这个指针。六段同路径源码按编号拼成完整文件，包含前驱页表与切换逻辑。

<!-- tu-source unit=11 path=kernel/task.c mode=replace part=2/6 -->
```c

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

`tu_task_allocate_page` 把每个分配页和种类写入当前 Task 账本，容量满或 DMA 分配失败立即返回。`tu_task_map_page` 对用户虚拟地址、RAM 物理地址、页对齐及 W⇒R/W^X 权限先做检查。中间页表项若已是叶子则拒绝，因为本 Task 只建立 4 KiB 叶子。Context 仍通过 Task 身份管理，不借这条映射函数把用户页当显存页。

<!-- tu-source unit=11 path=kernel/task.c mode=replace part=3/6 -->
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
```
<!-- /tu-source -->

`tu_task_release` 在释放用户页账本之前调用 `tu_context_drop_owner`，保证 Context 对象不会引用已回收的所有者。页释放后清根、Trap 指针与 Task 状态，但槽代际由独立数组保留。这个入口只在调度器重新掌握内核栈后调用，不能在即将被释放的用户栈上执行。它为后续对象清理提供顺序挂点，本章尚未拥有 BO 或 GPU 页表。

<!-- tu-source unit=11 path=kernel/task.c mode=replace part=4/6 -->
```c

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
}
```
<!-- /tu-source -->

`tu_task_prepare` 为槽递增 Task generation，分配根页并装载受检 ELF，再准备 Trap 寄存器与内核栈。任一步失败都进入 `tu_task_release`，包括已建立的 Context 所有权清理边界。`tu_task_yield` 仅将当前 Task 置 READY、切回调度器，恢复后再置 RUNNING。Context handle 的 owner 因而是稳定的内核 Task 身份，不来自用户传入槽号。

<!-- tu-source unit=11 path=kernel/task.c mode=replace part=5/6 -->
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
```
<!-- /tu-source -->

`tu_task_exit` 记录退出码、标记 EXITED 并切回调度器，不会在已退出用户栈上继续运行。`tu_run_user_unit` 仅按单元号选择已嵌入的 U10/U11 ELF，非法号直接失败。它为两个 Task 各装载独立页表，然后最多进行 64 轮协作调度。用户程序正常退出仍须由后段调度收口和资源释放确认。

<!-- tu-source unit=11 path=kernel/task.c mode=replace part=6/6 -->
```c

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

调度器只运行 READY Task，返回后检查其退出码；两实例都退出且至少各 yield 一次才算成功。cleanup 阶段没有当前 RUNNING Task，逐槽调用 `tu_task_release` 才安全释放 Context 与用户页。最后恢复内核 trap 入口和原 SIE 状态，避免影响后续固定检查。整个切换没有把用户传来的 Context handle 当作 Task owner。

本段仍使用 `#if TU_UNIT >= 11` 保护新增引用，因此 U10 独立镜像不会链接不存在的 U11 ELF 或 Context 对象。退出清理只发生在调度器重新获得内核控制之后，不能在当前 Task 的用户页或即将销毁的用户栈上执行。槽代际留给后续复用，不能因本次清理归零。

## UAPI 的检查顺序为何不能倒置

U10 的 Query 已要求头版本一、精确大小、两个 reserved 均零，且所有输出字段输入时为零。U11 的 Create 使用 `TuContextCreate` 32 字节，其中 `device` 是输入、`flags` 必须零、`handle` 输入必须零；Destroy 24 字节只带 handle，Info 40 字节带 handle 且 device/state/device_generation 三个输出字段必须先为零。三者先完整 copyin、预检请求所需用户权限，最后才创建、查询或销毁。长度错误返回 INVALID；映射或权限错误返回 FAULT；外属、已释放或代际错误 handle 返回 STALE。下面四段拼成完整 `examples/tutorial/development/kernel/uapi.c`，保留前驱 Query 路径。

<!-- tu-source unit=11 path=kernel/uapi.c mode=replace part=1/4 -->
```c
#include "uapi.h"
#include "usercopy.h"
#include "tu_contract.h"
#if TU_UNIT >= 11
#include "context.h"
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

`uapi.c` 保留 U10 Device Query 的完整 copyin、头/输出字段校验、整段可写预检及 BAR0 读取。`tu_header_valid` 仍要求版本、精确大小和保留字段为零。新增 Context 头只在 U11 编译条件内引用，前驱 Query-only 镜像不需要 Context 对象。未映射或权限不足返回 FAULT，语义字段错误返回 INVALID。

<!-- tu-source unit=11 path=kernel/uapi.c mode=replace part=2/4 -->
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

`Create` 先从当前 Task 用户页完整 copyin，校验设备序号、flags 与输入 handle0，再预检整个输出请求可写。`tu_context_create` 成功后仅将 opaque handle 写回；若最后 copyout 异常失败，使用同一 owner 回滚已创建槽。`Destroy` 同样完整读取并核头/可写范围，再由 Context 原语判定 owner、代际与 BUSY。分发层不把用户提供的 handle 当作可直接解引用的指针。

Create 在全部输入与可写范围通过后才分配 Context；最后 copyout 若异常失败，按同一 owner 回滚。头文件依赖和 Device Query 仍包含在完整 `uapi.c` 前段中，U10 无 Context 分支。Destroy 由同一 Task 身份解析 handle，不将用户整数当内核地址。此顺序使未通过预检的请求不产生对象副作用。

<!-- tu-source unit=11 path=kernel/uapi.c mode=replace part=3/4 -->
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
```
<!-- /tu-source -->

`Info` 在完整读取、头/零输出字段校验和整段可写预检后，才按当前 Task 身份查询对象。成功输出 device、ACTIVE 与创建时设备 reset generation；handle 的槽代际不是该设备代际。分发入口仍先要求非空 Task，对 Device Query 保留精确请求字节数。错误发生时不以部分字段回写伪造成功。

Info 输出设备序号、ACTIVE 状态及创建时的设备 reset generation，不能把 handle 高位槽代际当作设备代际。Destroy 与 Info 都完整 copyin 并核验请求字段，再进行各自规定的用户权限预检。四段按编号拼成同一 `uapi.c` 文件，Info 失败不回写半个请求。这里没有新增用户可传的 owner 指针。

<!-- tu-source unit=11 path=kernel/uapi.c mode=replace part=4/4 -->
```c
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
    return TU_UAPI_NOT_SUPPORTED;
}
```
<!-- /tu-source -->

U11 分发分支对 Create、Destroy、Info 分别要求精确结构大小，未列举的操作仍返回 NOT_SUPPORTED。每条路径进入上面的独立 handler，由 handler 完成用户范围预检和 Context owner 校验。`#if TU_UNIT >= 11` 使 U10 独立镜像仍只有 Query。四段拼接的 `kernel/uapi.c` 包含前驱 Query，不需要其它隐藏分发代码。

分发器增加三种 op 的精确结构大小检查，未列举的 op 仍返回 NOT_SUPPORTED。分支只在 U11 及后续累计镜像编译，U10 的 Query-only 行为不变。完整 `uapi.c` 包含四个片段与前驱 Query，拼接后作为一份文件使用。请求大小错误在对象操作前被拒绝。

> **示意片段**：说明 UAPI 先验证 Task、设备与 Context，再读取用户参数。

```c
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

上述已标记的增量将条件分支加到 U10 的 Query-only `uapi.c`；这段未标记的节选只帮助逐项阅读操作号。U11 的 `TU_UNIT=11` 使新分支进入真实内核对象，仍由 Trap 层的 `a7=0x5455` 进入，不能绕开整段用户内存预检。Create 先取到新 handle，再尝试 copyout；若后一步在已预检之外仍异常失败，立即用同一 Task 身份 rollback，不留下不可访问的活槽。Destroy 不需要输出新字段，但仍按接口约定预检整个可写请求区，然后才删除对象。

本章的 `task.c` 已接入清理调用；它发生在 Task 已退出、调度器重新获得内核栈控制之后，不在将要释放的用户页或旧用户栈上执行。一个正常退出但没有显式 Destroy 的用户实例不能把 Context 留在全局表里，否则下一次 Task 槽复用会泄漏资源。清理保留 Context 槽代际，不把它重置为零，从而下一次 Create 仍生成新 handle。这个顺序为后续 BO 和映射对象的引用清理提供挂点，但本章尚没有那些对象。

### 请求的字节布局与失败优先级

所有请求的前 16 字节都是相同头：`version@0=1`、`size@4=精确结构大小`、`reserved[2]@8=0`。Create 的 `device@16` 必须小于枚举卡数，`flags@20=0`，输入 `handle@24=0`，成功后才把 opaque handle 写回同一位置。Destroy 的 `handle@16` 是唯一对象输入；Info 的 `handle@16` 后还有 `device@24`、`state@28`、`device_generation@32` 三项输出，输入时都必须为零。结构采用自然 8 字节对齐，`support/tu_uapi.h` 的 `sizeof/offsetof/_Alignof` 静态断言防止 RV64 编译器布局漂移。

| 请求或状态 | 输入必须满足 | 成功输出或失败边界 |
|---|---|---|
| Create，32 B | 有效 device、flags=0、handle=0 | 新 handle；容量用尽返回 `NO_MEMORY=-5` |
| Destroy，24 B | 当前 Task 拥有的活 handle | 无新输出；引用尚在则 `BUSY=-2` |
| Info，40 B | 当前 Task 拥有的活 handle、三输出字段原为零 | device、ACTIVE=1、设备代际快照 |
| 任一请求 | header version/size/reserved 精确 | 语义错误 `INVALID=-1` |
| 任一请求 | 完整用户范围可读且可写 | 映射/权限错误 `FAULT=-8` |
| Handle 查找 | 槽、槽代际、owner 槽与代际均一致 | 不符统一 `STALE=-4` |

这张表把“结构无效”和“指针不能访问”分开：先能把结构完整读进内核，再谈版本、字段与 handle 语义。Create 在分配前要求请求所在的全部 32 字节可写，只读页请求因此失败。本章尚无 BO 引用，BUSY 分支先保留内核边界，下一章通过实际引用生命周期验收。未列出的操作号返回本项目定义的 `NOT_SUPPORTED=-7`。

```c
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
```

这段从本章新增的 Create 函数摘取关键顺序，不是需要再复制一次的代码块。copyin 失败没有可用结构，返回 FAULT；字段错误发生在分配之前，返回 INVALID 且不改请求。即使整个 copyout 已预检，代码仍对意外失败做 rollback，避免留下用户永远取不到 handle 的活对象。`tu_copy_to_user` 复用 U10 的逐页预检规则，不从用户传入物理地址或 Task 身份。

### 代际变化的可复算例子

假设一个空表首次选择槽 0，分配前槽代际为 0，那么返回的 handle 是 `0x0000000100000001`；销毁后槽号不变，代际仍保留 1。下次再复用槽 0，会先把槽代际增到 2，handle 变成 `0x0000000200000001`；旧 handle 即使低 32 位相同也只能得到 STALE。这个例子只解释编码规则，实际测试可能因为其它 Task 先分配而选择另一槽，不能把具体十六进制常量硬编码成所有运行的期望。

Task owner 自身也有槽代际。Task 0 退出后即使同槽创建新 Task，新 `(slot,generation)` 仍与旧对象 owner 不匹配；退出路径还须主动 drop 旧 owner。设备 reset generation 是 Context 创建时记录的快照，Info 返回此值，而 handle 高位保存另一种对象代际。后续 BO 与 VM 对象会在此身份边界上定义 reset 后失效与重新绑定。

## 一个 U11 ELF 的两个 Task 实例怎样消费 Context

`tests/user/u11.c` 被编译成一个 U11 ELF，再装载为两个页表独立的 Task 实例。它先执行 U10 Query，再以当前 Task 的设备号创建 Context，并主动让出 CPU；两个 Task 因而都在某一时刻持有自己的活对象。恢复后分别 Info 本人的 handle，验证调度切换后的自有对象仍可查询；本章内核固定测试另以合成 owner 身份检查跨 owner 拒绝。用户程序随后用错误高位测试 STALE、销毁一次再测试重复销毁 STALE、在复用槽后比较新旧 handle。slot0 最终显式 Destroy 第二个对象，slot1 带着第二个活对象正常退出，由 Task 退出清理路径负责。

```c
    first = create.handle;
    if (tu_user_yield() != TU_UAPI_OK)
        return 6;
    info.header.version = TU_UAPI_VERSION;
    info.header.size = sizeof(info);
    info.handle = first;
    if (tu_gpu_request(TU_UAPI_CONTEXT_INFO, &info,
                       sizeof(info)) != TU_UAPI_OK ||
        info.device != device || info.state != TU_CONTEXT_ACTIVE)
        return 7;
```

这里的 `first` 是用户收到的 opaque handle，而 `device` 是本 Task 根据真实枚举数选择的 ordinal；它不包含 BAR 地址。yield 先交给另一个独立 Task，恢复后 Info 验证原对象仍属于当前 Task，而不是被调度切换错误地归给“最近运行的用户”。此节选省略了同文件中的 Create、错误字段及 Destroy 分支，固定 ELF 会实际编译完整 `tests/user/u11.c`；本代码块没有 `tu-source`，不应覆盖用户程序。

`tests/units/u11.c` 在两份 U 态 ELF 正常退出后，以内核固定测试构造两个不同 owner 身份，将同一 handle 用于外来身份查询与销毁，要求两次都返回 STALE。两份用户 Task 则独立验证各自的系统调用和退出清理。随后连续创建满 32 槽，第 33 次须返回 NO_MEMORY；若 slot1 退出时残留 Context，容量断言会提前失败。释放一槽再建须得到不同代际的新 handle，旧 handle 仍 STALE；失败路径调用 owner 清理。

## 复现、清理和下一章的边界

若 U10 前驱标记失败，先定位 U 态 ELF、Trap、页表和 Query。若 Create 返回 NOT_SUPPORTED，检查 `TU_UNIT=11` 编译标志及 `context.c` 所在 profile 清单；U10 镜像在该操作上预期返回 NOT_SUPPORTED。若仅六卡失败，检查 Context 的 device ordinal 与每卡 BAR0 reset generation 是否分别读取。记录当次源码指纹、固件/QEMU 哈希、1/6 卡客体标记和两个用户 ELF 身份，以对应具体构建。

U11 的 Context 只建立 Task、设备与代际身份，还没有显存 backing 或 GPUVA 映射。Task 退出和满 32 槽后的复用都必须使旧 handle 返回 STALE，并让新对象使用新代际。[U12](12-buffer-objects.md) 让这个 Context 持有真实 BO backing 和在途 DMA，因而还要引入 busy 与 quiet 后回收的寿命边界。
