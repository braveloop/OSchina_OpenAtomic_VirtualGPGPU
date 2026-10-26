# 第16章：GPUVA地址预留实现

配套程序：U15；运行时使用 `UNIT=15`。

[U14](15-buffer-objects.md) 让 Context 真正拥有 BO backing，并通过受检 guest 物理页做 DMA。但“有一段显存”和“预留一个 GPU 虚拟地址”仍是两件事。本章单独建立每 Context 的 GPUVA 区间账本；预留只占虚拟地址和对象引用，不创建页表、不占用 BO backing，也不会让 GPU 核自动访问这个地址。

从 U14 development 源继续，按各 `tu-source` 的 `path` 与 `part` 拼接本章完整文件，再写入 `examples/tutorial/development/`。`task.c` 沿用 U14 文件，只加入本章列出的四处代码；`uapi.c` 的片段已包含前驱累计代码。`support/tu_uapi.h` 提供 op8/9 的 48/40 字节请求结构，`tests/user/u15.c` 与 `tests/units/u15.c` 检查预留行为。

```bash
make -C examples/tutorial run UNIT=15 PROFILE=development DEVICES=1
make -C examples/tutorial run UNIT=15 PROFILE=development DEVICES=6
```

两条命令都用拼接后的 development 源构建固件、设备镜像与用户 ELF，分别检查单卡和六卡拓扑。客体应先输出 U00–U14 累计标记，再输出 `TU UNIT PASS unit=15`；若预留对象没有正确持有 Context 引用，容量或销毁检查会先失败。

## GPUVA预留与PTE

本项目把合法 GPUVA 区间定为 `[0x10000,0x100000000)`，粒度 64 KiB。`address=0` 请求当前 Context 的最低可用连续空档；非零地址要求精确占用指定区间，若该区间已占用则失败。大小必须是非零的 64 KiB 整数倍，端点用减法检查，避免 `address+bytes` 溢出后误穿过 4 GiB 上界。

同一个 Context 的预留不能交叠，紧邻可以；不同 Context 允许相同 VA，因为后续页表根与所有权会分离。预留对象长期持有 Context 引用，ContextDestroy 因而 BUSY；释放要求原始起点和完整长度，不提供局部拆分。本章没有 BO 引用与映射引用，不能把 reserve 的成功说成已经有设备 PTE、访问权限或数据可读。

[CUDA Driver VMM 文档](https://docs.nvidia.com/cuda/cuda-driver-api/group__CUDA__VA.html)将地址保留、物理内存创建、映射和访问权限分成不同操作。本项目采用同一职责分离，GPUVA ABI 定义 exact 非零地址、64 KiB 粒度、全局 64 槽与自己的错误码。BO backing 由 U14 每卡 arena 管理；reserve 不改变 arena 空闲字节数，这由内核固定测试核对。

## 区间合同与范围常量

先写入 `examples/tutorial/development/kernel/gpuva.h`；下面这一个代码块就是该头文件的完整内容。

<!-- tu-source unit=15 path=kernel/gpuva.h mode=replace part=1/1 -->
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

<!-- tu-source unit=15 path=kernel/gpuva.c mode=replace part=1/4 -->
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

<!-- tu-source unit=15 path=kernel/gpuva.c mode=replace part=2/4 -->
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

<!-- tu-source unit=15 path=kernel/gpuva.c mode=replace part=3/4 -->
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

`release` 要求整个地址与长度精确对应一条当前 Context 的活预留，不能悄悄做部分拆分。若未来映射引用尚在，它返回 BUSY 而不释放；当前 U15 还没有建立这些映射。成功撤销活记录后才放掉长期 Context 引用，重复释放或错误范围返回 INVALID。

<!-- tu-source unit=15 path=kernel/gpuva.c mode=replace part=4/4 -->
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

U15 沿用 U14 的 `kernel/task.c`，只增加 GPUVA 的四处接线。原有 Task 页装载、调度和 BO、Context 清理保留；U15 不用重新复制整份前驱文件。

在 BO include 后加入：

```c
#if TU_HAS_UNIT_15
#include "gpuva.h"
#endif
```

在 U14 ELF extern 后加入：

```c
#if TU_HAS_UNIT_15
extern u8 tu_user_u15_start[], tu_user_u15_end[];
#endif
```

`tu_task_release` 先释放本 Task 的 GPUVA 预留，再清 BO 和 Context，最后释放用户页。若预留仍被映射引用，立即停止回收，不能让后续 BO backing 被提前释放。

```c
#if TU_HAS_UNIT_15
    if (tu_gpuva_drop_owner(task) != TU_UAPI_OK)
        panic("tutorial GPUVA owner cleanup still referenced");
#endif
```

在 `tu_run_user_unit` 的 U14 分支后、最终 `else` 前加入：

```c
#if TU_HAS_UNIT_15
    else if (unit == 15U) {
        start = tu_user_u15_start;
        end = tu_user_u15_end;
    }
#endif
```

U15 用户 ELF 仍装载为两个独立 Task 实例。每个实例的 VA 账本以本人的 owner 槽和代际定位，退出清理不会因另一个 Task 选择了相同数值 GPUVA 而误删其预留。

## op8/9 的用户请求边界

`examples/tutorial/development/kernel/uapi.c` 由下面七段代码拼成完整文件，保留已有请求入口并加入 VA reserve/release。

<!-- tu-source unit=15 path=kernel/uapi.c mode=replace part=1/7 -->
```c
#include "uapi.h"
#include "usercopy.h"
#include "tu_contract.h"
#if TU_UNIT >= 13
#include "context.h"
#endif
#if TU_UNIT >= 14
#include "bo.h"
#endif
#if TU_UNIT >= 15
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

<!-- tu-source unit=15 path=kernel/uapi.c mode=replace part=2/7 -->
```c

#if TU_UNIT >= 13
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

<!-- tu-source unit=15 path=kernel/uapi.c mode=replace part=3/7 -->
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

<!-- tu-source unit=15 path=kernel/uapi.c mode=replace part=4/7 -->
```c

#if TU_UNIT >= 15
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

<!-- tu-source unit=15 path=kernel/uapi.c mode=replace part=5/7 -->
```c

#if TU_UNIT >= 14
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

BO 创建入口沿用 U14 的协议：验证零输出 handle、flags 和保留字段，再确认可写请求页，随后在指定 Context 的设备 arena 中创建 backing。若 handle 写回失败，它会销毁新 BO，防止 backing 泄漏。BO 销毁只需输入结构和有效 header，最终由对象层检查归属与忙状态。这里的 BO backing 与本章 GPUVA reserve 的虚拟地址账本是两个独立对象。

<!-- tu-source unit=15 path=kernel/uapi.c mode=replace part=6/7 -->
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
#if TU_UNIT >= 13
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

BO copy 入口检查方向不超过 D2H，并把 offset、用户 VA、字节数交给 BO 层执行受检传输；请求读取失败与格式错误分别返回 FAULT、INVALID。分发器先拒绝不存在的 Task，再对设备查询和 Context 三种操作逐一核对请求结构的精确字节数。长度匹配后才进入对应处理函数，防止短结构被当作完整请求读取。U14 与 U15 的新增操作在下一段接续同一个分发链。

<!-- tu-source unit=15 path=kernel/uapi.c mode=replace part=7/7 -->
```c
#if TU_UNIT >= 14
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
#if TU_UNIT >= 15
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

分发器在 U14 条件下接受 BO 创建、销毁和复制，在 U15 条件下再开放 VA reserve 与 release。每个 opcode 都先比较 `bytes` 与对应结构的 `sizeof`，不符合即 INVALID，符合才调用上面读取请求的函数。未知 opcode 统一返回 NOT_SUPPORTED，避免落进相似结构的其他入口。这里的 `TU_UNIT` 仅控制阶段可用性，不改变 op8/9 的所有权与精确区间语义。

op9 的请求只有输入，copyin 的读权限足够，不能强制要求用户页可写。它把当前 Task 身份传给区间账本，后者再核对 Context 与精确范围；固定检查会用真实只读用户页调用同一分发器。分发器按 op8/9 的 48/40 字节精确大小拒绝错位请求，未知操作仍返回 NOT_SUPPORTED。

## 输入输出与失败示例

真实 U 态程序在每个 Task 中创建两个 Context，使它们都在 `0x20000` 预留 64 KiB，两个返回都必须是这个地址；同一 Context 再占 `0x20000` 则 INVALID，而紧邻 `0x30000` 成功。之后 `address=0` 的 first-fit 应返回 `0x10000`，释放后再次自动预留仍应复用 `0x10000`。两个 Task 都在预留活跃期间真实 yield，不能把 Task 切换错误地当作释放或转移所有权。

负例覆盖零长度、非 64 KiB 长度、地址未对齐、顶端溢出、`0xffff0000+2*64KiB` 越上界、请求 flags/reserved 非零与传入字节数不符。与越界相对，最后一整页 `0xffff0000+64KiB` 必须成功并能精确释放。已有预留时 ContextDestroy 返回 BUSY；局部释放、错误长度和重复释放均 INVALID，不暗中把一条区间拆成两条。

slot 0 显式释放全部区间和 Context；slot 1 带着第二个 Context 的一个活预留正常退出，触发 Task 的 VA→BO→Context 清理顺序。内核在两份用户实例退出后创建自己的 Context，先用另一个合成 owner 身份触发 STALE，再自动预留满全局 64 槽。第 65 个请求须返回 NO_MEMORY，逐个释放后 ContextDestroy 才成功。跨 owner 检查位于受信原语层，两真实用户 Task 则覆盖各自的系统调用与退出路径。

内核固定检查还把合法 `TuVaRelease` 放进真实只读 U 页，并经同一个 `tu_uapi_dispatch` 入口释放，证明只有输入的 op9 不需要请求页写权限。它在用户运行前后读取每张卡真实 BO arena 的 free extents 总和，数值必须不变；这比另设一个总为零的假“显存占用计数”更能约束 reserve 实现。该检查不说明未来 VM_MAP 也不占 backing 或没有 PTE。

## 清理与排错

如果两个 Context 相同 VA 互相排斥，检查冲突比较是否只过滤当前 Context，而不是扫描所有设备对象。若 first-fit 返回 `0x40000` 而 `0x10000` 明明空闲，检查候选推进时是否按较早结束的冲突区间重新扫描，不能因槽数组顺序跳过可用缝隙。若容量在用户 Task 退出后不足 64 槽，先查 `tu_gpuva_drop_owner` 是否在 `tu_context_drop_owner` 之前释放持有的长期引用。

U15 的 reservation 只占 Context 的虚拟地址区间并持有相应长期引用，BO arena 的空闲量保持不变。用户请求的 CPU 页权限在 UAPI copyin/copyout 处校验，设备对 GPUVA 的权限要等页表发布后逐次检查。[U16](17-gpu-page-walker.md) 把一条完整 reservation 关联到 BO backing，建立 Context L1/L2 PTE 与设备访问故障记录。

## 可重放的完整源码增量

- {download}`kernel/task.c <../../examples/tutorial/chapter_sources/u15/kernel/task.c>`（替换）。
<!-- tu-source-file unit=15 path=kernel/task.c source=examples/tutorial/chapter_sources/u15/kernel/task.c mode=replace -->
