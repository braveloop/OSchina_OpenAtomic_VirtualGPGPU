# 第14章：GPU Context隔离实现

配套程序：U13；运行时使用 `UNIT=13`。

[U12](13-user-gpu-uapi.md) 已让两个 U 态 Task 经受检 ecall 查询设备属性，每次请求仍没有长期 GPU 对象。U13 在同一用户页表、Trap 与 copyin/copyout 边界上新增 Context：对象绑定一张已枚举卡和创建它的 Task，用户只持有带代际的 64 位 opaque handle。Create、Info 和 Destroy 每次核对 owner、slot generation 与设备 Reset generation；Task 退出负责释放本任务仍活着的 Context，为 [U14](15-buffer-objects.md) 的 BO 归属提供根对象。

从 U12 的 development 结果继续，本章给出 `kernel/context.h` 一段、`kernel/context.c` 两段和 `kernel/uapi.c` 四段完整源码，同一路径按 part 顺序拼接；`kernel/task.c` 沿用 U12 文件，只加入本章列出的四处代码。Create、Destroy、Info 接入私有分发器，Task 退出时清理自己的 Context。构建器将 U13 ELF 装载为两份页表独立的 Task，`tests/units/u13.c` 检查容量与所有权。

```bash
make -C examples/tutorial run UNIT=13 PROFILE=development DEVICES=1
make -C examples/tutorial run UNIT=13 PROFILE=development DEVICES=6
```

两条命令分别从 U00–U12 前驱源码构建 U13 开发版单卡和六卡固件、用户 ELF 与设备镜像。成功客体在 U12 标记之后输出 `TU UNIT PASS unit=13`，外层汇总 markers=14；若 Create 仍返回 TODO/NOT_SUPPORTED，则以非零状态失败。

## 双代际定义

Context 表固定为全局 32 槽。用户 handle 的低 32 位是 `slot+1`，高 32 位是该槽的分配代际；低位零或槽外值直接失效，释放后再次使用旧高位也失效。槽代际从零开始，首次分配先变成一，到 `UINT32_MAX` 后退休该槽而不回绕；这阻止旧 handle 在代际回绕后误指新对象。内核查找还同时比较所有者 Task 的 `(slot,generation)`，因此别的 Task 即使获知完整 handle 也不能操作该对象。

另一个字段 `device_generation` 是创建 Context 时从该卡 `GPGPU_REG_RESET_GENERATION` 读出的快照，UAPI Info 把它作为零扩展的 64 位整数返回。它不是 handle 高位的槽代际，也不是本章已经实现的资源 epoch；设备 reset 与 Context 槽复用属于两个不同的生命周期。Info 的 `state=TU_CONTEXT_ACTIVE` 只表示当前所有者的这个对象仍占槽，本章尚不提供自动 primary 再激活或跨设备迁移。把这两类代际混写，会让后续 BO/GPUVA 的 stale 判断无法解释。

下面完整头文件只声明对象容量及三个用户操作与两个清理入口，不公开 `TuContext` 的内部字段给用户程序。所有入口都接受内核已经确定的 `TuTask *owner`，而不是从请求结构里读一个自称的所有者。用户只看到 `support/tu_uapi.h` 的 32/24/40 字节请求布局；固定头文件中的 `TuTask` 则属于内核私有类型。

<!-- tu-source unit=13 path=kernel/context.h mode=replace part=1/1 -->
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

## Context句柄代际

`tu_context_owned` 是唯一的句柄查找点。它先检查低位槽和高位代际，再检查对象是否 active，最后检查 Task 的槽与代际；任一失败统一返回空，由公开操作转成 STALE。这样不向外泄漏“对象存在但属于别的 Task”和“槽已经释放”的区别。该内核原语有显式 owner 参数只是为了复用当前 Task 身份与固定内核测试，真正 UAPI 的 owner 始终由 `tu_task_current()` 确定，不能让用户选择。

完整 `examples/tutorial/development/kernel/context.c` 共 2 段，按编号拼接。

<!-- tu-source unit=13 path=kernel/context.c mode=replace part=1/2 -->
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

<!-- tu-source unit=13 path=kernel/context.c mode=replace part=2/2 -->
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

## Task清理与UAPI

U13 沿用 U12 的 `kernel/task.c`，只在四处接入 Context：头文件、用户 ELF 符号、Task 退出清理和 unit 选择。将下列片段插入前章对应位置，不把它们当作完整文件替换。前章 `tu_task_alloc_page` 与下一函数之间仅保留一个空行，避免把分段边界额外空行误认为本章代码。

在已有 include 后加入：

```c
#if TU_HAS_UNIT_13
#include "context.h"
#endif
```

在 U12 ELF extern 后加入：

```c
#if TU_HAS_UNIT_13
extern u8 tu_user_u13_start[], tu_user_u13_end[];
#endif
```

`tu_task_release` 释放用户页前，先清当前 Task 所有 Context。此时调度器已回到内核栈；Context 槽代际保留，下一次分配会产生新 handle。

```c
#if TU_HAS_UNIT_13
    tu_context_drop_owner(task);
#endif
```

在 `tu_run_user_unit` 的 U12 选择之后、最终 `else` 之前加入：

```c
#if TU_HAS_UNIT_13
    else if (unit == 13U) {
        start = tu_user_u13_start;
        end = tu_user_u13_end;
    }
#endif
```

这些条件编译分支让 U12 独立镜像继续只选择 U12 ELF，而 U13 累计镜像能运行两个同 ELF、不同页表的 Task 实例。Task 退出后先清对象，再由原有前驱代码释放用户页和页表；用户传入的 handle 不能改变清理者身份。

## UAPI检查顺序

U12 的 Query 已要求头版本一、精确大小、两个 reserved 均零，且所有输出字段输入时为零。U13 的 Create 使用 `TuContextCreate` 32 字节，其中 `device` 是输入、`flags` 必须零、`handle` 输入必须零；Destroy 24 字节只带 handle，Info 40 字节带 handle 且 device/state/device_generation 三个输出字段必须先为零。三者先完整 copyin、预检请求所需用户权限，最后才创建、查询或销毁。长度错误返回 INVALID；映射或权限错误返回 FAULT；外属、已释放或代际错误 handle 返回 STALE。下面四段拼成完整 `examples/tutorial/development/kernel/uapi.c`，保留前驱 Query 路径。

<!-- tu-source unit=13 path=kernel/uapi.c mode=replace part=1/4 -->
```c
#include "uapi.h"
#include "usercopy.h"
#include "tu_contract.h"
#if TU_UNIT >= 13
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

`uapi.c` 保留 U12 Device Query 的完整 copyin、头/输出字段校验、整段可写预检及 BAR0 读取。`tu_header_valid` 仍要求版本、精确大小和保留字段为零。新增 Context 头只在 U13 编译条件内引用，前驱 Query-only 镜像不需要 Context 对象。未映射或权限不足返回 FAULT，语义字段错误返回 INVALID。

<!-- tu-source unit=13 path=kernel/uapi.c mode=replace part=2/4 -->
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

`Create` 先从当前 Task 用户页完整 copyin，校验设备序号、flags 与输入 handle0，再预检整个输出请求可写。`tu_context_create` 成功后仅将 opaque handle 写回；若最后 copyout 异常失败，使用同一 owner 回滚已创建槽。`Destroy` 同样完整读取并核头/可写范围，再由 Context 原语判定 owner、代际与 BUSY。分发层不把用户提供的 handle 当作可直接解引用的指针。

Create 在全部输入与可写范围通过后才分配 Context；最后 copyout 若异常失败，按同一 owner 回滚。头文件依赖和 Device Query 仍包含在完整 `uapi.c` 前段中，U12 无 Context 分支。Destroy 由同一 Task 身份解析 handle，不将用户整数当内核地址。此顺序使未通过预检的请求不产生对象副作用。

<!-- tu-source unit=13 path=kernel/uapi.c mode=replace part=3/4 -->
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

<!-- tu-source unit=13 path=kernel/uapi.c mode=replace part=4/4 -->
```c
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
    return TU_UAPI_NOT_SUPPORTED;
}
```
<!-- /tu-source -->

U13 分发分支对 Create、Destroy、Info 分别要求精确结构大小，未列举的操作仍返回 NOT_SUPPORTED。每条路径进入上面的独立 handler，由 handler 完成用户范围预检和 Context owner 校验。`#if TU_UNIT >= 13` 使 U12 独立镜像仍只有 Query。四段拼接的 `kernel/uapi.c` 包含前驱 Query，不需要其它隐藏分发代码。

分发器增加三种 op 的精确结构大小检查，未列举的 op 仍返回 NOT_SUPPORTED。分支只在 U13 及后续累计镜像编译，U12 的 Query-only 行为不变。完整 `uapi.c` 包含四个片段与前驱 Query，拼接后作为一份文件使用。请求大小错误在对象操作前被拒绝。

### 请求布局与失败优先级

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

### 代际变化的可复算例子

假设一个空表首次选择槽 0，分配前槽代际为 0，那么返回的 handle 是 `0x0000000100000001`；销毁后槽号不变，代际仍保留 1。下次再复用槽 0，会先把槽代际增到 2，handle 变成 `0x0000000200000001`；旧 handle 即使低 32 位相同也只能得到 STALE。这个例子只解释编码规则，实际测试可能因为其它 Task 先分配而选择另一槽，不能把具体十六进制常量硬编码成所有运行的期望。

Task owner 自身也有槽代际。Task 0 退出后即使同槽创建新 Task，新 `(slot,generation)` 仍与旧对象 owner 不匹配；退出路径还须主动 drop 旧 owner。设备 reset generation 是 Context 创建时记录的快照，Info 返回此值，而 handle 高位保存另一种对象代际。后续 BO 与 VM 对象会在此身份边界上定义 reset 后失效与重新绑定。

## 双任务实例的上下文使用

`tests/user/u13.c` 编译为一个 U13 ELF，再装载为两个页表独立的 Task。每个 Task 先 Query 设备、创建自己的 Context 并主动让出 CPU；恢复后用 Info 确认自己的 handle 仍可查询。内核固定测试另外用合成 owner 检查跨 Task 访问会被拒绝。

用户程序再检查错误高位和重复销毁返回 STALE，以及槽位复用后新旧 handle 不同。slot0 显式销毁第二个对象；slot1 带着活对象退出，由 Task 退出路径清理。
`tests/units/u13.c` 在两份 U 态 ELF 正常退出后，以内核固定测试构造两个不同 owner 身份，将同一 handle 用于外来身份查询与销毁，要求两次都返回 STALE。两份用户 Task 则独立验证各自的系统调用和退出清理。随后连续创建满 32 槽，第 33 次须返回 NO_MEMORY；若 slot1 退出时残留 Context，容量断言会提前失败。释放一槽再建须得到不同代际的新 handle，旧 handle 仍 STALE；失败路径调用 owner 清理。

## 复现、清理和下一章的边界

若 U12 前驱标记失败，先定位 U 态 ELF、Trap、页表和 Query。若 Create 返回 NOT_SUPPORTED，检查 `TU_UNIT>=13` 编译条件及 `context.c` 所在 profile 清单；U12 镜像在该操作上预期返回 NOT_SUPPORTED。若仅六卡失败，检查 Context 的 device ordinal 与每卡 BAR0 reset generation 是否分别读取。

U13 的 Context 只建立 Task、设备与代际身份，还没有显存 backing 或 GPUVA 映射。Task 退出和满 32 槽后的复用都必须使旧 handle 返回 STALE，并让新对象使用新代际。[U14](15-buffer-objects.md) 让这个 Context 持有真实 BO backing 和在途 DMA，因而还要引入 busy 与 quiet 后回收的寿命边界。

## 可重放的完整源码增量

- {download}`kernel/task.c <../../examples/tutorial/chapter_sources/u13/kernel/task.c>`（替换）。
<!-- tu-source-file unit=13 path=kernel/task.c source=examples/tutorial/chapter_sources/u13/kernel/task.c mode=replace -->
