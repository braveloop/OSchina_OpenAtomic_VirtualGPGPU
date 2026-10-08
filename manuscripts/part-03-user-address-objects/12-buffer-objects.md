# U12：Context 所有的 BO、真实 DMA 与失败后保活

> 本页 `tu-source mode=replace` 按 `part` 保存 U12 的 BO、DMA 与 Context 历史文件，供本章 backing 寿命重放；当前参考实现以 `examples/tutorial/reference/` 为准。

从 [U11](11-context-isolation.md) 的开发版结果继续：已有两个独立 U 态 Task 和 Context，但尚无可由它们拥有的显存对象。本章新增 Buffer Object（BO），用户只得到带代际、不透露地址的对象句柄；backing 是存放 BO 数据的物理显存存储，first-fit arena 是按地址寻找首个可用区间的显存分配区。DMA bounce 页是内核临时 DMA 中转页；它的 guest 物理地址、CPU 用户虚拟地址和设备 VRAM offset 是三种不同地址，不能直接互换。

本页给出 `examples/tutorial/development/kernel/` 下六份完整源码：`context.h` 一段、`context.c` 四段、`bo.h` 一段、`bo.c` 十段、`task.c` 六段、`uapi.c` 六段；同一路径按编号拼接后覆盖该文件。完整 `context`、`task` 与 `uapi` 也展示了 U11 已有代码，读者不必另找被省略的函数。私有 op5–7 的字节结构由已提供的 `support/tu_uapi.h` 定义；`tests/user/u12.c` 和 `tests/units/u12.c` 是固定消费者，不能把断言改成只打印成功。前驱未改的其它文件继续沿用。

```bash
make -C examples/tutorial run UNIT=12 PROFILE=development DEVICES=1
make -C examples/tutorial run UNIT=12 PROFILE=development DEVICES=6
```

两条命令分别从 U11 development 累积新增 BO，构建 U12 开发版单卡和六卡固件及设备镜像。待实现的 TODO 返回非零，正文机制完成后才可达到 `TU UNIT PASS unit=12`。reference 单、六卡作为独立对照；按正文累积生成的隔离开发版 U12 单、六卡已有服务器运行 PASS。

## 地址、容量与生命周期

BO 以 64 KiB 为分配粒度，最多有 64 个活槽。每卡 4 GiB VRAM 的前 2 MiB 留给 ring、程序与旧固定数据；`TuVram` 管理余下 `4 GiB - 2 MiB` 的相对 offset，只有提交设备命令时才加上 2 MiB。CPU BAR2 的 16 MiB 映射窗口不等于 VRAM 总容量，也不限制设备 DMA 访问的 4 GiB backing。

BO handle 低 32 位为槽号加一，高 32 位为槽代际。内核先根据当前 Task 的 `(slot,generation)` 验证 Context，再要求 BO 记录同一 Context 与 owner；跨所有者、旧 handle 或旧代际统一 STALE。BO 建立时长期持有 Context 引用，所以活 BO 令 ContextDestroy 返回 BUSY；提交 DMA 还临时持有 BO 引用，所以 begin 与 Fence 退休之间 BO_DESTROY 也必须 BUSY。

[Linux DMA 指南](https://docs.kernel.org/core-api/dma-api-howto.html)区分 CPU 虚拟地址、物理地址与设备总线 DMA 地址，并要求处理访问顺序和缓冲寿命。本项目采用地址域分离与完成前保活原则：当前端点接收受检 guest 物理页，使用本项目的直接 DMA 路径。[Linux DRM 内存管理文档](https://docs.kernel.org/gpu/drm-mm.html)可对照对象及资源生命周期；本章具体使用 64 KiB 粒度、私有 handle 和 2 MiB 保留区。

## Context 的长期引用入口

下面 1 段即完整的 `examples/tutorial/development/kernel/context.h`。

<!-- tu-source unit=12 path=kernel/context.h mode=replace part=1/1 -->
```c
#ifndef RVOS_TUTORIAL_CONTEXT_H
#define RVOS_TUTORIAL_CONTEXT_H

#include "task.h"

#define TU_CONTEXT_CAPACITY 32U

typedef struct TuContext TuContext;

int tu_context_create(TuTask *owner, u32 device, u64 *handle);
int tu_context_destroy(TuTask *owner, u64 handle);
int tu_context_info(TuTask *owner, u64 handle, u32 *device,
                    u64 *device_generation);
void tu_context_rollback(TuTask *owner, u64 handle);
void tu_context_drop_owner(TuTask *owner);
#if TU_UNIT >= 12
int tu_context_resolve(TuTask *owner, u64 handle, TuContext **out);
int tu_context_acquire(TuTask *owner, u64 handle, TuContext **out);
void tu_context_put(TuContext *context);
u32 tu_context_device(const TuContext *context);
#endif

#endif
```
<!-- /tu-source -->

`context.h` 仍把 `TuContext` 定义隐藏在内核对象文件中，只向 BO 暴露受信指针与操作入口。`resolve` 借用当前 Task 的 handle 身份；`acquire` 另作设备代际核对并取得引用，成功后必须 `put`。`tu_context_device` 只从已受检对象读卡号，不接受用户裸 ordinal。完整头文件保持了 U11 Create/Destroy/Info 的原接口。

U12 只新增借用身份解析、带设备代际检查的 acquire 和成对 put。BO 保留不透明 Context 指针，不读取私有字段。长期引用让 ContextDestroy 在 BO 存活时返回 BUSY。

## 所有者与 reset 代际

完整 `examples/tutorial/development/kernel/context.c` 共 4 段，按编号拼接。

<!-- tu-source unit=12 path=kernel/context.c mode=replace part=1/4 -->
```c
#include "context.h"
#include "tu_contract.h"

struct TuContext {
    u32 slot_generation;
    u32 owner_slot;
    u32 owner_generation;
    u32 device;
    u32 device_generation;
    u32 references;
    bool active;
};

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
```
<!-- /tu-source -->

`tu_context_owned` 同时比较 handle 槽代际与当前 Task 的槽/代际，跨 Task 即使知道句柄也无法解析。Create 从非活跃且未耗尽代际的槽选择位置，再读取设备 BAR0 Reset 代际。对象结构记录 owner、设备代际和引用数，供 BO 长期持有。单纯槽号并非所有权凭证。

<!-- tu-source unit=12 path=kernel/context.c mode=replace part=2/4 -->
```c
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
```
<!-- /tu-source -->

`Create` 成功时递增槽代际、记录 owner/device/reset generation 并发布不透明 handle。Destroy 若发现引用不为零返回 BUSY，不能让仍活 BO 的 Context 失活。Info 返回创建时设备序号和 reset generation，不把 handle 高位误当设备代际。copyout 失败的 rollback 仅撤销刚创建的对象，不回退已用过的槽代际。

`resolve` 只借用当前 Task 的 Context 身份，不增加引用，供 Destroy 等清理路径使用。Task 退出时先检长期引用，避免在 BO 活着时将 Context 标为 inactive。这里把私有结构改为显式定义，但对外仍只暴露不透明指针，BO 不读取它的字段。

<!-- tu-source unit=12 path=kernel/context.c mode=replace part=3/4 -->
```c

void tu_context_drop_owner(TuTask *owner)
{
    if (!owner)
        return;
    for (u32 slot = 0; slot < TU_CONTEXT_CAPACITY; ++slot) {
        TuContext *context = &tu_contexts[slot];

        if (context->active && context->owner_slot == owner->slot &&
            context->owner_generation == owner->generation) {
#if TU_UNIT >= 12
            if (context->references)
                panic("tutorial Context owner cleanup still referenced");
#endif
            context->active = false;
        }
    }
}

#if TU_UNIT >= 12
int tu_context_resolve(TuTask *owner, u64 handle, TuContext **out)
{
    TuContext *context = tu_context_owned(owner, handle);

    if (!out)
        return TU_UAPI_INVALID;
    if (!context)
        return TU_UAPI_STALE;
    *out = context;
    return TU_UAPI_OK;
}

int tu_context_acquire(TuTask *owner, u64 handle, TuContext **out)
{
    TuContext *context;
    volatile u32 *regs;
    int status = tu_context_resolve(owner, handle, &context);

    if (status != TU_UAPI_OK)
        return status;
    regs = (volatile u32 *)tu_devices[context->device].bar[0].addr;
    if (!regs)
        return TU_UAPI_NOT_READY;
    if (regs[GPGPU_REG_RESET_GENERATION / sizeof(u32)] !=
        context->device_generation)
        return TU_UAPI_STALE;
    if (context->references == ~0U)
        return TU_UAPI_NO_MEMORY;
    ++context->references;
    *out = context;
    return TU_UAPI_OK;
}
```
<!-- /tu-source -->

`tu_context_drop_owner` 在 Task 退出时逐槽筛选当前 owner；U12 若仍有引用便 fail-stop，避免 BO 未清就失活 Context。`resolve` 只借用匹配对象，不增加引用，适合身份清理路径。`acquire` 额外读该卡当前 Reset generation，旧绑定返回 STALE；只有核验成功且引用计数未满才递增。失败不向调用者发布对象引用。

<!-- tu-source unit=12 path=kernel/context.c mode=replace part=4/4 -->
```c

void tu_context_put(TuContext *context)
{
    if (!context || !context->references)
        panic("tutorial Context reference underflow");
    --context->references;
}

u32 tu_context_device(const TuContext *context)
{
    return context ? context->device : TU_CARD_COUNT;
}
#endif
```
<!-- /tu-source -->

`tu_context_put` 对空指针或零引用触发内核错误，防止一次 BO 生命周期被释放两次。`tu_context_device` 只供持有受检指针的内核路径取卡号，无对象时返回无效卡数。引用计数使 BO 存续与 ContextDestroy 的 BUSY 判定相接。四段 `context.c` 按编号拼为完整文件，借用的 resolve 不与 acquire/put 混用。

`acquire` 在 `resolve` 之后读取设备 Reset 代际：已失效的绑定可以走清理路径，却不能再进入 DMA 数据路径。成功时才增加临时引用并输出受检对象，失败不会泄漏引用。`put` 与成功 acquire 成对，设备序号 accessor 只供可信内核调用，用户不能传裸 ordinal 绕过 owner 核验。

## BO 令牌与对象接口

下面 1 段即完整的 `examples/tutorial/development/kernel/bo.h`。

<!-- tu-source unit=12 path=kernel/bo.h mode=replace part=1/1 -->
```c
#ifndef RVOS_TUTORIAL_BO_H
#define RVOS_TUTORIAL_BO_H

#include "context.h"
#include "tu_contract.h"

#define TU_BO_CAPACITY 64U
#define TU_BO_GRANULARITY 65536ULL
#define TU_BO_RESERVED_BYTES 0x200000ULL

typedef struct TuBo TuBo;

typedef struct TuBoTransfer {
    TuBo *bo;
    TuRing *ring;
    u64 seqno;
    bool submitted;
    bool quiet;
} TuBoTransfer;

int tu_bo_init(void);
int tu_bo_create(TuTask *owner, u64 context_handle, u64 bytes, u64 *handle);
int tu_bo_destroy(TuTask *owner, u64 context_handle, u64 handle);
int tu_bo_transfer_begin(TuTask *owner, u64 context_handle, u64 handle,
                         u64 offset, u64 guest_phys, u32 bytes,
                         bool from_vram, TuBoTransfer *transfer);
int tu_bo_transfer_wait(TuBoTransfer *transfer);
void tu_bo_transfer_end(TuBoTransfer *transfer);
int tu_bo_copy_user(TuTask *owner, u64 context_handle, u64 handle,
                    u64 offset, u64 user_va, u64 bytes, u32 direction);
int tu_bo_drop_owner(TuTask *owner);
u64 tu_bo_free_bytes(u32 device);

#endif
```
<!-- /tu-source -->

BO 头只供内核使用，用户不见显存 offset。Transfer 令牌跟踪提交序号和 quiet，真实固定检查由此验证 BUSY。begin、wait、end 分离，Fence 前不得回收 bounce 页。

## 显存 arena、DMA 与清理

完整 `examples/tutorial/development/kernel/bo.c` 共 10 段，按编号拼接。

<!-- tu-source unit=12 path=kernel/bo.c mode=replace part=1/10 -->
```c
#include "bo.h"
#include "usercopy.h"

struct TuBo {
    u32 slot_generation;
    u32 owner_slot;
    u32 owner_generation;
    u32 device;
    u32 references;
    u64 arena_offset;
    u64 bytes;
    TuContext *context;
    DmaBuffer held_page;
    bool active;
    bool quarantined;
};

static TuBo tu_bos[TU_BO_CAPACITY];
static TuVram tu_bo_arenas[TU_CARD_COUNT];
static TuRing tu_bo_rings[TU_CARD_COUNT];
static bool tu_bo_ready;

static TuBo *tu_bo_owned(TuTask *owner, TuContext *context, u64 handle)
{
    u32 lower = (u32)handle;
    u32 generation = (u32)(handle >> 32);
    TuBo *bo;

    if (!owner || !context || !lower || lower > TU_BO_CAPACITY ||
        !generation)
        return NULL;
    bo = &tu_bos[lower - 1U];
    if (!bo->active || bo->slot_generation != generation ||
        bo->owner_slot != owner->slot ||
        bo->owner_generation != owner->generation ||
        bo->context != context)
        return NULL;
    return bo;
}
```
<!-- /tu-source -->

`TuBo` 同时保存公开 handle 的槽代、可信 Task 身份和实际 arena offset，不能把这三个域混成用户可指定的物理地址。`tu_bo_owned` 先检槽号与代际，再检 owner 和 Context 对象身份；任一项不符都不返回对象指针。`held_page` 与 `quarantined` 用于设备尚未确认 quiet 的失败路径，避免后续操作把仍可能被 DMA 访问的页释放或复用。

<!-- tu-source unit=12 path=kernel/bo.c mode=replace part=2/10 -->
```c

int tu_bo_init(void)
{
    if (tu_bo_ready)
        return TU_UAPI_OK;
    if (!tu_device_count || tu_device_count > TU_CARD_COUNT)
        return TU_UAPI_NOT_READY;
    for (u32 card = 0; card < tu_device_count; ++card) {
        if (tu_vram_init(&tu_bo_arenas[card],
                         TU_VRAM_SIZE - TU_BO_RESERVED_BYTES) != 0 ||
            tu_ring_init(&tu_bo_rings[card], &tu_devices[card],
                         TU_RING_OFFSET, TU_RING_ENTRIES) != 0)
            return TU_UAPI_EXECUTION;
    }
    tu_bo_ready = true;
    return TU_UAPI_OK;
}
```
<!-- /tu-source -->

`tu_bo_init` 为每张实际发现的卡建立独立 allocator 与命令 ring，arena 只管理去掉前 2 MiB 后的相对 offset。设备读写时再加保留区基址，所以 allocator 的 free 始终使用原相对值。初始化必须早于创建 Context 和 BO，因为 ring 初始化可能触发 Reset 并改变设备代际；任何一张卡失败都不能设置全局 ready。

<!-- tu-source unit=12 path=kernel/bo.c mode=replace part=3/10 -->
```c

static int tu_bo_zero(TuBo *bo, u32 card)
{
    DmaBuffer page = {0};
    u64 done = 0;

    if (dma_alloc_pages(0, &page) != 0)
        return TU_UAPI_NO_MEMORY;
    memset(page.cpu_addr, 0, TU_DMA_PAGE_BYTES);
    while (done < bo->bytes) {
        u32 bytes = bo->bytes - done < TU_DMA_PAGE_BYTES ?
                    (u32)(bo->bytes - done) : TU_DMA_PAGE_BYTES;

        if (tu_dma_transfer(&tu_bo_rings[card], page.phys_addr,
                            TU_BO_RESERVED_BYTES + bo->arena_offset + done,
                            bytes, false) != 0) {
            if (tu_ring_init(&tu_bo_rings[card], &tu_devices[card],
                             TU_RING_OFFSET, TU_RING_ENTRIES) != 0) {
                bo->held_page = page;
                bo->quarantined = true;
                tu_puts("TU BO CLEANUP FAIL: DMA page retained\n");
                return TU_UAPI_EXECUTION;
            }
            dma_free_pages(&page);
            return TU_UAPI_EXECUTION;
        }
        done += bytes;
    }
    dma_free_pages(&page);
    return TU_UAPI_OK;
}
```
<!-- /tu-source -->

`tu_bo_zero` 取得一页可供 PCI DMA 访问的缓冲，将其置零后以最多 4096 字节的真实命令覆盖新 backing。每块提交都等待完成，正常结束才释放缓冲并允许发布 BO handle。失败时重新配置 ring 以确认设备 quiet；无法确认静止时，缓冲留在 `held_page` 且 BO 被隔离，此前已完成的块保持原状态。

<!-- tu-source unit=12 path=kernel/bo.c mode=replace part=4/10 -->
```c

int tu_bo_create(TuTask *owner, u64 context_handle, u64 bytes, u64 *handle)
{
    TuContext *context;
    TuBo *bo = NULL;
    u32 device;
    u64 arena_offset;
    int status;

    if (!owner || !handle || !bytes ||
        (bytes & (TU_BO_GRANULARITY - 1U)) ||
        bytes > TU_VRAM_SIZE - TU_BO_RESERVED_BYTES)
        return TU_UAPI_INVALID;
    if (!tu_bo_ready)
        return TU_UAPI_NOT_READY;
    status = tu_context_acquire(owner, context_handle, &context);
    if (status != TU_UAPI_OK)
        return status;
    device = tu_context_device(context);
    for (u32 slot = 0; slot < TU_BO_CAPACITY; ++slot) {
        if (!tu_bos[slot].active && !tu_bos[slot].quarantined &&
            tu_bos[slot].slot_generation != ~0U) {
            bo = &tu_bos[slot];
            break;
        }
    }
    if (!bo || tu_vram_alloc(&tu_bo_arenas[device], bytes,
                             TU_BO_GRANULARITY, &arena_offset) != 0) {
        tu_context_put(context);
        return TU_UAPI_NO_MEMORY;
    }
    bo->arena_offset = arena_offset;
    bo->bytes = bytes;
    bo->owner_slot = owner->slot;
    bo->owner_generation = owner->generation;
    bo->context = context;
    bo->device = device;
    status = tu_bo_zero(bo, device);
    if (status != TU_UAPI_OK) {
        if (!bo->quarantined) {
            tu_vram_free(&tu_bo_arenas[device], arena_offset, bytes);
            tu_context_put(context);
            bo->context = NULL;
        }
        return status;
    }
    ++bo->slot_generation;
    /* The live BO retains the Context reference acquired before zeroing. */
    bo->references = 0;
    bo->active = true;
    *handle = ((u64)bo->slot_generation << 32) |
              (u32)(bo - tu_bos + 1U);
    return TU_UAPI_OK;
}
```
<!-- /tu-source -->

`tu_bo_create` 要求非零且 64 KiB 对齐的大小，先取得当前 owner 对 Context 的引用，再从全局 BO 槽和目标卡 arena 取空间。写入 owner、Context、设备和 offset 后才调用零化；这样零化失败但设备未 quiet 时，隔离对象仍有完整清理身份。只有零化成功才递增槽代并发布 handle，活 BO 长期持有 Context 引用；普通失败撤销新分配但不倒退代际。

<!-- tu-source unit=12 path=kernel/bo.c mode=replace part=5/10 -->
```c

int tu_bo_destroy(TuTask *owner, u64 context_handle, u64 handle)
{
    TuContext *context;
    TuBo *bo;
    int status = tu_context_resolve(owner, context_handle, &context);

    if (status != TU_UAPI_OK)
        return status;
    bo = tu_bo_owned(owner, context, handle);
    if (!bo)
        return TU_UAPI_STALE;
    if (bo->references || bo->quarantined)
        return TU_UAPI_BUSY;
    if (tu_vram_free(&tu_bo_arenas[bo->device], bo->arena_offset,
                     bo->bytes) != 0)
        return TU_UAPI_EXECUTION;
    bo->active = false;
    tu_context_put(bo->context);
    bo->context = NULL;
    return TU_UAPI_OK;
}
```
<!-- /tu-source -->

`tu_bo_destroy` 用当前 Task 与 Context 共同核对 opaque BO handle，不能由用户给出一个 arena offset 来释放别人的 backing。未退休 DMA 引用或隔离状态返回 BUSY，成功释放时使用原相对 offset 与长度。最后才放掉 BO 持有的 Context 引用，因此 ContextDestroy 在 BO 活着时仍会受 BUSY 保护。

<!-- tu-source unit=12 path=kernel/bo.c mode=replace part=6/10 -->
```c

int tu_bo_transfer_begin(TuTask *owner, u64 context_handle, u64 handle,
                         u64 offset, u64 guest_phys, u32 bytes,
                         bool from_vram, TuBoTransfer *transfer)
{
    TuContext *context;
    TuBo *bo;
    GPGPUCommand command = {0};
    u64 seqno;
    int status;

    if (!transfer || !bytes || bytes > TU_DMA_PAGE_BYTES ||
        guest_phys < KERNBASE || guest_phys >= PHYSTOP ||
        bytes > PHYSTOP - guest_phys ||
        bytes > TU_DMA_PAGE_BYTES - (guest_phys & (TU_DMA_PAGE_BYTES - 1U)))
        return TU_UAPI_INVALID;
    status = tu_context_acquire(owner, context_handle, &context);
    if (status != TU_UAPI_OK)
        return status;
    bo = tu_bo_owned(owner, context, handle);
    if (!bo) {
        tu_context_put(context);
        return TU_UAPI_STALE;
    }
    if (bo->quarantined) {
        tu_context_put(context);
        return TU_UAPI_BUSY;
    }
    if (offset > bo->bytes || bytes > bo->bytes - offset) {
        tu_context_put(context);
        return TU_UAPI_INVALID;
    }
    if (bo->references == ~0U) {
        tu_context_put(context);
        return TU_UAPI_NO_MEMORY;
    }
    ++bo->references;
    command.version = GPGPU_CMD_VERSION;
    command.opcode = GPGPU_CMD_DMA;
    command.kernel_addr = guest_phys;
    command.kernel_args = TU_BO_RESERVED_BYTES + bo->arena_offset + offset;
    command.grid_dim[0] = bytes;
    command.flags = from_vram ? GPGPU_CMD_FLAG_DMA_FROM_VRAM : 0U;
    status = tu_ring_submit(&tu_bo_rings[bo->device], &command, &seqno);
    tu_context_put(context);
    if (status != 0) {
        --bo->references;
        return TU_UAPI_EXECUTION;
    }
    *transfer = (TuBoTransfer){bo, &tu_bo_rings[bo->device], seqno,
                               true, false};
    return TU_UAPI_OK;
}
```
<!-- /tu-source -->

`tu_bo_transfer_begin` 对 guest 物理页、单页边界、BO 范围和当前设备代际逐项检查；隔离 BO 在引用增加之前就被拒绝。它先增加 BO 引用，再把物理页地址与加上 2 MiB 基址的显存 offset 写进 DMA 描述符。提交失败撤销新增引用，提交成功只返回包含 seqno 的令牌；这一步尚不代表 GPU 已完成读写，也不允许回收 bounce 页。

<!-- tu-source unit=12 path=kernel/bo.c mode=replace part=7/10 -->
```c

int tu_bo_transfer_wait(TuBoTransfer *transfer)
{
    if (!transfer || !transfer->submitted || !transfer->bo)
        return TU_UAPI_INVALID;
    if (tu_ring_wait(transfer->ring, transfer->seqno) == 0) {
        transfer->quiet = true;
        return TU_UAPI_OK;
    }
    if (tu_ring_init(transfer->ring, transfer->ring->card,
                     transfer->ring->offset,
                     transfer->ring->entries) == 0)
        transfer->quiet = true;
    return TU_UAPI_EXECUTION;
}

void tu_bo_transfer_end(TuBoTransfer *transfer)
{
    if (!transfer || !transfer->submitted || !transfer->quiet ||
        !transfer->bo || !transfer->bo->references)
        panic("tutorial BO transfer not quiet");
    --transfer->bo->references;
    transfer->submitted = false;
    transfer->bo = NULL;
}
```
<!-- /tu-source -->

`tu_bo_transfer_wait` 在 Fence 成功后才把令牌标为 quiet，并依赖 ring 的 acquire 顺序读取 DMA 输出。等待失败会尝试重新初始化同一 ring，只有设备 Reset/重配置确认 quiet 才允许后续回收。`tu_bo_transfer_end` 拒绝未 quiet 的令牌并减少 BO 引用；它不伪造一个已完成 Fence，也不负责决定用户地址的读写权限。

<!-- tu-source unit=12 path=kernel/bo.c mode=replace part=8/10 -->
```c

int tu_bo_copy_user(TuTask *owner, u64 context_handle, u64 handle,
                    u64 offset, u64 user_va, u64 bytes, u32 direction)
{
    TuContext *context;
    TuBo *bo;
    u64 done = 0;
    int status;

    if (!owner || !bytes || (direction != TU_BO_COPY_H2D &&
                             direction != TU_BO_COPY_D2H))
        return TU_UAPI_INVALID;
    if (user_va > ~0ULL - bytes)
        return TU_UAPI_FAULT;
    if (tu_user_access(&owner->user_table, user_va, bytes,
                       direction == TU_BO_COPY_H2D ? PTE_R : PTE_W) != 0)
        return TU_UAPI_FAULT;
    status = tu_context_acquire(owner, context_handle, &context);
    if (status != TU_UAPI_OK)
        return status;
    bo = tu_bo_owned(owner, context, handle);
    if (!bo) {
        tu_context_put(context);
        return TU_UAPI_STALE;
    }
    if (offset > bo->bytes || bytes > bo->bytes - offset) {
        tu_context_put(context);
        return TU_UAPI_INVALID;
    }
    tu_context_put(context);
```
<!-- /tu-source -->

`tu_bo_copy_user` 在第一个 DMA 之前对整个用户 payload 做页权限预检：H2D 需要可读，D2H 需要可写。随后以当前 Task 身份核对 Context、BO 与完整 offset 范围，避免前几块已写入后才发现末尾越界。此处的用户 VA 只给受检 CPU 拷贝使用，不能直接作为设备的 guest 物理 DMA 地址。

<!-- tu-source unit=12 path=kernel/bo.c mode=replace part=9/10 -->
```c
    while (done < bytes) {
        DmaBuffer page = {0};
        TuBoTransfer transfer = {0};
        u32 chunk = bytes - done < TU_DMA_PAGE_BYTES ?
                    (u32)(bytes - done) : TU_DMA_PAGE_BYTES;

        if (dma_alloc_pages(0, &page) != 0)
            return TU_UAPI_NO_MEMORY;
        if (direction == TU_BO_COPY_H2D &&
            tu_copy_from_user(&owner->user_table, page.cpu_addr,
                              user_va + done, chunk) != 0) {
            dma_free_pages(&page);
            return TU_UAPI_FAULT;
        }
        status = tu_bo_transfer_begin(owner, context_handle, handle,
                                      offset + done, page.phys_addr, chunk,
                                      direction == TU_BO_COPY_D2H,
                                      &transfer);
        if (status != TU_UAPI_OK) {
            dma_free_pages(&page);
            return status;
        }
        status = tu_bo_transfer_wait(&transfer);
        if (!transfer.quiet) {
            transfer.bo->held_page = page;
            transfer.bo->quarantined = true;
            tu_puts("TU BO CLEANUP FAIL: DMA page retained\n");
            return TU_UAPI_EXECUTION;
        }
        if (status == TU_UAPI_OK && direction == TU_BO_COPY_D2H &&
            tu_copy_to_user(&owner->user_table, user_va + done,
                            page.cpu_addr, chunk) != 0)
            status = TU_UAPI_FAULT;
        tu_bo_transfer_end(&transfer);
        dma_free_pages(&page);
        if (status != TU_UAPI_OK)
            return status;
        done += chunk;
    }
    return TU_UAPI_OK;
}
```
<!-- /tu-source -->

`tu_bo_copy_user` 的循环一次只分配一页 bounce，并把长请求拆成单页 DMA 命令。H2D 先从用户页复制到 bounce，D2H 则在 Fence 确认后复制回用户页；若设备不能 quiet，保留该页并把 BO 隔离，不进入正常 free。此前已经完成的块可能可见，所以后续失败只能返回错误，不能把这条同步 UAPI 说成原子事务。

<!-- tu-source unit=12 path=kernel/bo.c mode=replace part=10/10 -->
```c

int tu_bo_drop_owner(TuTask *owner)
{
    if (!owner)
        return TU_UAPI_INVALID;
    for (u32 slot = 0; slot < TU_BO_CAPACITY; ++slot) {
        TuBo *bo = &tu_bos[slot];

        if ((!bo->active && !bo->quarantined) ||
            bo->owner_slot != owner->slot ||
            bo->owner_generation != owner->generation)
            continue;
        if (bo->references || bo->quarantined ||
            tu_vram_free(&tu_bo_arenas[bo->device], bo->arena_offset,
                         bo->bytes) != 0)
            return TU_UAPI_EXECUTION;
        bo->active = false;
        tu_context_put(bo->context);
        bo->context = NULL;
    }
    return TU_UAPI_OK;
}

u64 tu_bo_free_bytes(u32 device)
{
    u64 free = 0;
    TuVram *arena;

    if (!tu_bo_ready || device >= tu_device_count)
        return ~(u64)0;
    arena = &tu_bo_arenas[device];
    for (u32 i = 0; i < arena->free_count; ++i)
        free += arena->free_extents[i].size;
    return free;
}
```
<!-- /tu-source -->

`tu_bo_drop_owner` 在 Task 退出时逐个检查本 Task 的活 BO；有 DMA 引用、隔离状态或 allocator 释放失败就返回错误，让上层在释放 Task RAM 前 fail-stop。正常路径先释放 backing 再放长期 Context 引用，避免悬空对象。`tu_bo_free_bytes` 只遍历内核 allocator 的空闲 extent，供固定测试核对真实回收量；它不是暴露给用户的显存物理布局接口。

## Task 退出时先释放 BO

完整 `examples/tutorial/development/kernel/task.c` 共 6 段，按编号拼接。

<!-- tu-source unit=12 path=kernel/task.c mode=replace part=1/6 -->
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

extern u64 kernel_satp;
extern void tu_irq_entry(void);
extern u8 tu_user_u10_start[], tu_user_u10_end[];
#if TU_UNIT >= 11
extern u8 tu_user_u11_start[], tu_user_u11_end[];
#endif
#if TU_UNIT >= 12
extern u8 tu_user_u12_start[], tu_user_u12_end[];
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

`task.c` 在 U12 条件下引用 BO 头和 U12 用户 ELF，同时保留 U10/U11 的独立入口。两条永久内核栈及 guard 页仍由 `proc_mapstacks` 建立。`tu_task_current` 从调度器状态返回受信 owner，不采用请求体里的伪造指针。六段同路径源码拼为完整文件，前驱页表与协作切换仍在其中。

<!-- tu-source unit=12 path=kernel/task.c mode=replace part=2/6 -->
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

`tu_task_allocate_page` 把分配页及种类记入当前 Task 账本，并守住 128 页容量。`tu_task_map_page` 对用户 4 KiB 叶子检查 RAM 物理范围、对齐与 W⇒R/W^X 权限。中层已是叶子时拒绝，不接受外来 superpage。BO backing 属于设备 VRAM，不通过此函数映成用户 CPU 页。

<!-- tu-source unit=12 path=kernel/task.c mode=replace part=3/6 -->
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
```
<!-- /tu-source -->

`tu_task_release` 先 `tu_bo_drop_owner`，只有它确认 DMA 已静止并释放本 owner BO 后才清 Context。BO 收口失败触发 fail-stop，用户页账本不被提前释放。Context 清理之后才逐页归还用户页、Trap 页和页表。这个顺序保护 bounce 页与长期引用，不让设备仍可能访问的页被回收。

<!-- tu-source unit=12 path=kernel/task.c mode=replace part=4/6 -->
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

`tu_task_prepare` 为槽递增 Task generation，建立用户页表、装载 ELF 与 Trap 上下文。准备失败走统一 release，仍遵守 BO→Context→页的顺序。`tu_task_yield` 只将当前 Task 置 READY、切回调度器；恢复后再置 RUNNING。BO 的 owner 从这个内核 Task 身份取得，不从 ELF 初始 a0 自选。

<!-- tu-source unit=12 path=kernel/task.c mode=replace part=5/6 -->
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

`tu_task_exit` 记录退出状态并切回调度器，不在用户栈上执行对象回收。`tu_run_user_unit` 选择 U10/U11/U12 已嵌入的 ELF，并为两个槽分别准备页表。最多 64 轮协作调度，前驱和本章用户程序均需实际退出。带 BO 正常退出的实例依赖后段 cleanup 触发 owner 定向释放。

<!-- tu-source unit=12 path=kernel/task.c mode=replace part=6/6 -->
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

调度器只运行 READY Task，返回时核退出码；两实例都退出且各 yield 后才成功。cleanup 在无当前 RUNNING Task 时逐槽调用 release，使 BO、Context 与用户页按序归还。之后恢复内核 trap 入口和原 SIE 状态。设备未确认 quiet 时 cleanup 不会把页释放当作成功收口。

Task 退出先释放本所有者 BO，再清 Context 与用户页。未确认 quiet 时 fail-stop，不能释放仍可能被设备访问的页。本章选择 u12 ELF 两次装载，前驱选择保持不变。

## op5–7 的 U 态边界

完整 `examples/tutorial/development/kernel/uapi.c` 共 6 段，按编号拼接。

<!-- tu-source unit=12 path=kernel/uapi.c mode=replace part=1/6 -->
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

`uapi.c` 保留 U10 Device Query 的完整 copyin、版本/零输出字段校验与 BAR0 属性读取。请求整段可写性预检发生在读设备属性前。U12 只条件引入 BO 头，不改变 Query 的权限和返回值。完整分发文件仍含 U11 Context 分支。

<!-- tu-source unit=12 path=kernel/uapi.c mode=replace part=2/6 -->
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

`Context Create` 在输入语义和整段可写范围合格后才分配对象；copyout 异常失败会 rollback。Destroy 仍由当前 Task owner 解析句柄，活引用返回 BUSY。U12 的 BO 请求不绕过这两条已有 Context 生命周期入口。输入错误和用户范围错误保持原优先级。

<!-- tu-source unit=12 path=kernel/uapi.c mode=replace part=3/6 -->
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

`Context Info` 仍输出 owner 对象的设备序号、ACTIVE 与创建时 Reset generation。它完整 copyin 并预检输出范围，不会把 BO 句柄误当 Context handle。接下来的 BO handler 复用同一 `tu_header_valid`，但分别执行各自的输入/输出权限要求。Context 代码并不直接复制 BO payload。

Create 是三个 BO 操作中唯一要写回请求结构的入口，因此它在副作用前预检整个结构可写。对象只在零化和分配成功后取得 handle，随后 copyout 才把它交给用户。若这个写回仍意外失败，立即销毁新 BO 并返回 FAULT；不能留下用户看不到但占住 Context 的对象。

<!-- tu-source unit=12 path=kernel/uapi.c mode=replace part=4/6 -->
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

`BO Create` 完整读取请求，要求 flags、reserved 与输入 handle 为零，并在分配对象前预检请求页可写。成功后才把生成句柄 copyout；若写回异常，立即销毁该 BO，避免不可见活对象占住 Context。BO Destroy 只有输入字段，读整个请求并核头即可，不要求请求页可写。对象 owner 与设备代际由 BO 原语验证，不由 dispatcher 猜测。

<!-- tu-source unit=12 path=kernel/uapi.c mode=replace part=5/6 -->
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

`BO Copy` 完整读取请求并校验头、reserved 和 H2D/D2H 方向，再把 offset、用户 payload VA 与长度交给 BO 数据路径。数据路径另行按方向检查 payload 可读或可写，不能把请求体权限和数据权限混为一谈。分发器保留 Device Query 与 Context 三操作的条件分支。错误的 BO handle、越界与 DMA 失败由受检对象路径返回精确状态。

<!-- tu-source unit=12 path=kernel/uapi.c mode=replace part=6/6 -->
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
    return TU_UAPI_NOT_SUPPORTED;
}
```
<!-- /tu-source -->

`op5–7` 的分发分支各自要求精确结构字节数，错长在调用对象原语前返回 INVALID。未知操作仍返回 NOT_SUPPORTED，不把输入只读的 Destroy/Copy 错误要求为可写。Create 的输出 copyout 由专门 handler 处理。六段拼接的 `uapi.c` 因而同时覆盖前驱 Query、Context 与本章 BO 请求。

Destroy 和 Copy 请求只含输入，读取整个结构并验证版本、大小和保留字段即可，不要求 request 本身可写。Copy payload 是另一块用户内存，由 BO 数据路径按 H2D 或 D2H 单独预检读写权限。分发器还按每个 op 的精确结构大小拒绝错位请求，未知操作保持 NOT_SUPPORTED，不把任何失败偷换成成功标记。

## 固定消费者怎样证明真实复制

用户 ELF 为每个 Task 创建 Context 和 128 KiB BO，先从新 BO 的起始处 D2H 读取 4097 个零字节。随后从 BO offset 65532 开始 H2D 上传 8193 字节：该范围跨 64 KiB backing 边界，用户源与目标也跨 CPU 页。两个 Task 各在 BO 活跃时真实 yield 一次，恢复后 D2H 回读并逐字节比较 `(i*17+slot*29+device)&255`，不能只比较一个尾元素。

固定负例拒绝零长度及非 64 KiB BO、错误 header/version/reserved、错误方向、BO offset/bytes 越界、坏用户 VA 与只读 D2H payload。成功复制后的目标哨兵再逐字节检查，确保无效请求没有额外改写。用另一个 Context 销毁 BO 得到 STALE；活 BO 下 ContextDestroy 得到 BUSY。BO 销毁再创建时 handle 代际不同，D2H 验证重新清零；slot 1 刻意带着第二个 BO 正常退出。

内核固定检查分配真实 DMA 页并提交 H2D，在软件仍持有提交引用时直接 BO_DESTROY，必须返回 BUSY；等 Fence 后 D2H 回读 4096 字节并比较 `(i*3+7)&255`。另一提交后人为 Reset，旧 seq 不能再被当成成功 Fence：wait 返回 EXECUTION，确认 quiet 并重配 ring 后才回收 bounce。旧 Context 数据操作 STALE，仍可按 owner 回收；新 Context 再做 H2D/D2H 数值恢复。Reset 发生时命令可能已完成，故此检查不证明每次都取消在途 DMA。

内核另用真实只读用户页发送合法 BO_COPY 与 BO_DESTROY 输入请求，确认 request 不必可写；D2H payload 则仍必须可写。用户 Task 清理之后，固定检查创建满 64 个最小 BO，第 65 个返回 NO_MEMORY，逐个销毁后 Context 才能销毁。这个容量检查会暴露 slot 1 活 BO 未回收的错误，不通过手工清全局表伪装。

## 失败清理与下一章

若新 BO 零态失败，先查创建时是否在发布 handle 前逐页提交真实 H2D 清零，以及每个 4096 字节块的 Fence 与 acquire。若 offset 65532 的值错误，分清 CPU 页边界、BO 的 64 KiB 分配粒度、单条 DMA 的 4096 字节上限；本章仍使用受检 guest 物理模式而非 GPUVA 翻译。若旧 Context 在 Reset 后还能继续 DMA，检查 acquire 对设备 reset generation 快照的比较；Destroy 可以用 owner resolve 清理，不能把 stale 理解为无法回收。

BO_COPY 按最多 4096 字节的 DMA 块推进；后续块失败时，已经完成的块保持其已写结果，调用者须按错误码处理部分进度。Reset 未确认设备 quiet 时，BO 与 bounce 页保留隔离引用，提交、销毁和 Task 退出清理均不得假报成功；该故障注入路径尚无独立远端 PASS 记录。[U13](13-gpuva-reservations.md) 在 Context 下新增独立的虚拟地址区间账本，让 BO backing 与 GPUVA reservation 分别管理。
