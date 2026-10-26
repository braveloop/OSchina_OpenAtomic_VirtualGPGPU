# 第46章：多GPU数据交换实现

配套程序：U45；运行时使用 `UNIT=45`。

[U44](45-host-staged-transport.md) 已把源 D2H、pinned host window 和目标 H2D 定为七操作状态机；U45 在六张卡之间逐个运行 6×5=30 个有向端点对。卡对遍历只选择已验证的 Endpoint，数据进度仍由每条边的 Post、Progress 和 Complete 决定。目标 BO 的逐字节模式与来源位图一起要求每个非自身来源恰好到达一次；单卡拓扑只验证两个 BO 经同一状态机传输。

## 有向矩阵和资源预算

六卡情形中，src==dst 的六个对角元素跳过；剩下 6×5=30 条边逐条执行。每个目标有一个来源位图，成功核对字节后才设置来源位；重复来源立即失败，最终位图须等于全卡集合减去目标自身。逐边读回目标 BO 的 4096+43 字节，并与源卡、Task slot 和字节位置共同决定的模式比较。单卡配置用同卡两个不同 BO 验证相同的 D2H→Pin→H2D 状态机。

| 资源 | 既有容量 | U45 的使用方式 |
|---|---:|---|
| Stream | 全局 8 | 每条边临时 2 条，完成即销毁 |
| Graph 模板 | 2 | 不创建 |
| Task 用户页 | 每 Task 128 | 四个 64 KiB slot 加 ELF、栈和页表 |
| Host pin | 全局 16 | 两 Task 各 4 个，共 8 个 |
| BO | 全局 64 | 两 Task 各 6 源 6 目标，共 24 个 |

源 BO 在遍历前逐卡建立并写入带卡号的模式；目标 BO 也逐卡建立，但每一条边完成后立即读回验证，再让下一来源覆盖同一个目标。这样二十四个 BO 已足以检验三十条边，不需要为每条边预留一个目标 BO。四个固定窗口按边序轮换，窗口在 Complete 后才重新使用；这个选择避免增加 Pin 容量，也使 DMA 静止成为轮换的真实条件。

## 有向对检查

固定程序按目标逐个遍历非对角来源，共 6×5=30 条边；每次 Complete 后比较 4139 字节，只有成功才设置 `visits[dst]` 的来源位。重复或缺失来源均失败，单卡改用两个 BO 跑同一状态机。四个 64 KiB slot 轮换使用，每条边临时两条 Stream，Complete 后释放以遵守全局八条 Stream 的预算。

## 沿用 U44 的七操作

[U44](45-host-staged-transport.md) 的 `reference/user/transport.c` 已完整给出 Endpoint、Window、Post、Progress、Complete、Abort、Unregister。每条边沿 D2H→host window→H2D 前进，两端 quiet 后才置 READY；U45 只增加有向对选择和来源位图检查。

## 每卡 Primary 与 BO 创建

`reference/user/runtime.c` 的 SetDevice/Resolve/Malloc/Copy 作用域决定本次端点绑定哪张卡和哪个 Primary Context。目标 BO 的数值地址即使与源相同也不能越过 Context 身份检查。卡对循环每次重新选择设备并核对 epoch。

```c
#include "runtime.h"

static void tu_runtime_header(TuUapiHeader *header, TuU32 bytes)
{
    header->version = TU_UAPI_VERSION;
    header->size = bytes;
    header->reserved[0] = 0;
    header->reserved[1] = 0;
}

TuS64 tu_runtime_set_device(TuU32 device)
{
    TuPrimaryDevice request = {0};

    tu_runtime_header(&request.header, sizeof(request));
    request.device = device;
    return tu_gpu_request(TU_UAPI_RUNTIME_SET_DEVICE, &request,
                          sizeof(request));
}

TuS64 tu_runtime_resolve(TuRuntimeResolve *resolved)
{
    TuRuntimeResolve request = {0};
    TuS64 status;

    if (!resolved)
        return TU_UAPI_INVALID;
    tu_runtime_header(&request.header, sizeof(request));
    status = tu_gpu_request(TU_UAPI_RUNTIME_RESOLVE, &request,
                            sizeof(request));
    if (status == TU_UAPI_OK) {
        resolved->header.version = request.header.version;
        resolved->header.size = request.header.size;
        resolved->header.reserved[0] = request.header.reserved[0];
        resolved->header.reserved[1] = request.header.reserved[1];
        resolved->device = request.device;
        resolved->reserved = request.reserved;
        resolved->context = request.context;
        resolved->resource_epoch = request.resource_epoch;
    }
    return status;
}
```

这一段沿用 KMD 的异步 Copy 与 Stream 完成模型，没有再开第二条复制实现。Runtime SetDevice、Resolve、Malloc、Copy 的作用域是上层选择边的依据。切卡后旧卡 BO 不再是当前复制对象，错误必须沿原有 owner 路径处理。每个 BO 的 Context 和 epoch 始终随对象保存也因此可以与 U44 的尾块和中止测试共用边界。

```c
static TuS64 tu_runtime_check(const TuRuntimeBuffer *buffer)
{
    TuRuntimeResolve resolved;
    TuS64 status;

    if (!buffer || !buffer->bo || !buffer->context ||
        !buffer->resource_epoch)
        return TU_UAPI_INVALID;
    status = tu_runtime_resolve(&resolved);
    if (status != TU_UAPI_OK)
        return status;
    return resolved.context == buffer->context &&
           resolved.resource_epoch == buffer->resource_epoch ?
           TU_UAPI_OK : TU_UAPI_STALE;
}

TuS64 tu_runtime_malloc(TuU64 bytes, TuRuntimeBuffer *buffer)
{
    TuRuntimeResolve resolved;
    TuBoCreate request = {0};
    TuS64 status;

    if (!buffer || !bytes)
        return TU_UAPI_INVALID;
    status = tu_runtime_resolve(&resolved);
    if (status != TU_UAPI_OK)
        return status;
    tu_runtime_header(&request.header, sizeof(request));
    request.context = resolved.context;
    request.bytes = bytes;
    status = tu_gpu_request(TU_UAPI_BO_CREATE, &request,
                            sizeof(request));
    if (status != TU_UAPI_OK)
        return status;
    buffer->context = resolved.context;
    buffer->bo = request.handle;
    buffer->resource_epoch = resolved.resource_epoch;
    buffer->bytes = bytes;
    return TU_UAPI_OK;
}
```

这段代码把Runtime SetDevice、Resolve、Malloc、Copy 的作用域放进固定的调用顺序。先有 Task 所拥有的卡本地对象，后有跨卡边的选择，不能颠倒这两个阶段。切卡后旧卡 BO 不再是当前复制对象，任何重复或越界都应停止当前边。每个 BO 的 Context 和 epoch 始终随对象保存给成功判据提供了逐条证据。

```c
TuS64 tu_runtime_copy(const TuRuntimeBuffer *buffer, TuU64 offset,
                      void *user, TuU64 bytes, TuU32 direction)
{
    TuBoCopy request = {0};
    TuS64 status = tu_runtime_check(buffer);

    if (status != TU_UAPI_OK)
        return status;
    if (!user || !bytes || offset > buffer->bytes ||
        bytes > buffer->bytes - offset)
        return TU_UAPI_INVALID;
    tu_runtime_header(&request.header, sizeof(request));
    request.context = buffer->context;
    request.handle = buffer->bo;
    request.offset = offset;
    request.user_va = (TuU64)(unsigned long)user;
    request.bytes = bytes;
    request.direction = direction;
    return tu_gpu_request(TU_UAPI_BO_COPY, &request, sizeof(request));
}

TuS64 tu_runtime_free(TuRuntimeBuffer *buffer)
{
    TuBoDestroy request = {0};
    TuS64 status = tu_runtime_check(buffer);

    if (status != TU_UAPI_OK)
        return status;
    tu_runtime_header(&request.header, sizeof(request));
    request.context = buffer->context;
    request.handle = buffer->bo;
    status = tu_gpu_request(TU_UAPI_BO_DESTROY, &request,
                            sizeof(request));
    if (status == TU_UAPI_OK) {
        buffer->context = 0;
        buffer->bo = 0;
        buffer->resource_epoch = 0;
        buffer->bytes = 0;
    }
    return status;
}
```

循环变量代表有向边的两个端点，而不是两个对称的复制方向。Runtime SetDevice、Resolve、Malloc、Copy 的作用域把源和目标的角色写进请求。切卡后旧卡 BO 不再是当前复制对象，目标卡只接收自己 Context 下的 H2D。每个 BO 的 Context 和 epoch 始终随对象保存让卡对统计无法掩盖错误来源。

```c
#if TU_HAS_UNIT_37
TuS64 tu_runtime_stream_create(TuU64 *stream)
{
    TuRuntimeResolve resolved;
    TuStreamCreate request = {0};
    TuS64 status;

    if (!stream)
        return TU_UAPI_INVALID;
    status = tu_runtime_resolve(&resolved);
    if (status != TU_UAPI_OK)
        return status;
    tu_runtime_header(&request.header, sizeof(request));
    request.context = resolved.context;
    status = tu_gpu_request(TU_UAPI_STREAM_CREATE, &request, sizeof(request));
    if (status == TU_UAPI_OK)
        *stream = request.stream;
    return status;
}

static TuS64 tu_runtime_stream_handle(TuU32 operation, TuU64 stream)
{
    TuStreamHandle request = {0};

    tu_runtime_header(&request.header, sizeof(request));
    request.stream = stream;
    return tu_gpu_request(operation, &request, sizeof(request));
}

TuS64 tu_runtime_stream_destroy(TuU64 stream)
{
    return tu_runtime_stream_handle(TU_UAPI_STREAM_DESTROY, stream);
}

TuS64 tu_runtime_stream_query(TuU64 stream)
{
    return tu_runtime_stream_handle(TU_UAPI_STREAM_QUERY, stream);
}

TuS64 tu_runtime_stream_sync(TuU64 stream)
{
    return tu_runtime_stream_handle(TU_UAPI_STREAM_SYNC, stream);
}
```

资源生命周期比矩阵大小短：一条边只占用完成前所需的 Stream 与窗口。围绕Runtime SetDevice、Resolve、Malloc、Copy 的作用域的代码使这段生命周期可追踪。切卡后旧卡 BO 不再是当前复制对象，临时对象不能延续到下一条边。每个 BO 的 Context 和 epoch 始终随对象保存解释了为何现有容量已足够。

```c
TuS64 tu_runtime_stream_wait_event(TuU64 stream, TuU64 event)
{
    TuEventStreamOp request = {0};

    tu_runtime_header(&request.header, sizeof(request));
    request.stream = stream;
    request.event = event;
    return tu_gpu_request(TU_UAPI_STREAM_WAIT_EVENT, &request,
                          sizeof(request));
}
```

来源位图是对数据验证后的记账，而不是发起请求时的乐观计数。Runtime SetDevice、Resolve、Malloc、Copy 的作用域先提供可读回的目标字节。切卡后旧卡 BO 不再是当前复制对象，在途或失败的边不应被标记为完成。每个 BO 的 Context 和 epoch 始终随对象保存可以发现重复、缺失和错向。

## 卡本地 Stream 进度

`reference/kernel/stream.c` 按各自设备的 FIFO 退休临时源、目标 Stream，完成身份由该 Stream 的真实 ticket 决定。窗口复用必须等两端都 quiet，不能只凭源侧 D2H 成功。Task 退出沿同一引用寿命释放 pin 与 BO。

```c
#include "stream.h"
#if TU_HAS_UNIT_30
#include "module.h"
#endif
#include "task.h"
#include "tu_contract.h"
#if TU_HAS_UNIT_33
#include "copy.h"
#endif
#if TU_HAS_UNIT_18
#include "pool.h"
#endif
#if TU_HAS_UNIT_38
#include "graph.h"
#endif
#if TU_HAS_UNIT_31
#include "event.h"
#define TU_STREAM_ENTRY_WAIT 1U
#endif
#if TU_HAS_UNIT_30
#define TU_STREAM_ENTRY_JOB 0U
#endif
#if TU_HAS_UNIT_33
#define TU_STREAM_ENTRY_COPY 2U
#endif
#if TU_HAS_UNIT_18
#define TU_STREAM_ENTRY_FREE 3U
#endif
#if TU_HAS_UNIT_40
#define TU_STREAM_ENTRY_GRAPH 4U
#endif

typedef struct TuStreamEntry {
    u64 job;
    u64 tail;
    u64 order;
#if TU_HAS_UNIT_31
    TuEventSnapshot *snapshot;
#endif
#if TU_HAS_UNIT_31 || TU_HAS_UNIT_18
    u32 kind;
#endif
#if TU_HAS_UNIT_18
    TuPoolFreeToken free;
#endif
} TuStreamEntry;
```

这里每个 handle 都留在原来的 Task 与卡作用域里。临时源与目标 Stream 的 FIFO 及资源寿命没有创造一个全局共享 VRAM 地址。任一 Stream 的完成不能代替另一条 Stream 完成，跨卡联系只存在于 pinned host slot 的阶段交接。两侧结束后才能读目标或销毁中间 pin保证遍历顺序与资源释放顺序一致。

```c
typedef struct TuStream {
    TuTask *owner;
    TuContext *context;
    u64 context_handle;
    u64 resource_epoch;
    u64 accepted_tail;
    u64 retired_tail;
    u64 first_error_seq;
    u32 generation;
    u32 owner_slot;
    u32 owner_generation;
    u32 device;
    u32 head;
    u32 count;
    u32 internal_refs;
    int first_error;
    bool active;
#if TU_HAS_UNIT_31 || TU_HAS_UNIT_18
    u64 canceled_tail;
    u64 canceled_first;
#endif
#if TU_HAS_UNIT_32 || TU_HAS_UNIT_18
    bool closing;
#endif
    TuStreamEntry fifo[TU_STREAM_FIFO_CAPACITY];
} TuStream;

typedef struct TuStreamCard {
    TuStream *active_stream;
    TuTask *sync_owner;
    u64 active_job;
    u64 sync_job;
    u64 next_order;
#if TU_HAS_UNIT_36
    TuStream *copy_stream;
    u64 copy_job;
#endif
} TuStreamCard;
```

把函数返回的 OK 与数据正确分开检查，是这一段的重点。临时源与目标 Stream 的 FIFO 及资源寿命能证明请求已进入既有路径，但目标字节仍需读取比较。任一 Stream 的完成不能代替另一条 Stream 完成，只看提交成功会遗漏错误方向。两侧结束后才能读目标或销毁中间 pin给出了更强的终态条件。

> **示意片段**：示意 Stream 表按 Task 和设备身份隔离的索引关系。

```c
static TuStream tu_streams[TU_STREAM_CAPACITY];
static TuStreamCard tu_stream_cards[TU_CARD_COUNT];
#if TU_UNIT >= 25
static u64 tu_exit_cancel_jobs;
static u64 tu_exit_cancel_waits;
#if TU_UNIT >= 32
static u64 tu_exit_cancel_frees;
static u64 tu_retired_frees;

u64 tu_stream_exit_cancel_free_count(void)
{
    return tu_exit_cancel_frees;
}

u64 tu_stream_free_retire_count(void)
{
    return tu_retired_frees;
}
#endif

u64 tu_stream_exit_cancel_job_count(void)
{
    return tu_exit_cancel_jobs;
}

u64 tu_stream_exit_cancel_wait_count(void)
{
    return tu_exit_cancel_waits;
}
#endif
```

卡号、Context 和 BO 的关联在切换当前卡后仍然保存在对象包装中。临时源与目标 Stream 的 FIFO 及资源寿命用这些字段重新建立当前作用域。任一 Stream 的完成不能代替另一条 Stream 完成，旧卡 handle 不能因为仍非零就被借用。两侧结束后才能读目标或销毁中间 pin是多次切卡时保持隔离的基础。

```c
bool tu_stream_device_busy(u32 device)
{
    if (device >= tu_device_count || device >= TU_CARD_COUNT)
        return false;
    if (tu_stream_cards[device].active_job ||
        tu_stream_cards[device].sync_job)
        return true;
#if TU_HAS_UNIT_36
    if (tu_stream_cards[device].copy_job)
        return true;
#endif
    for (u32 i = 0; i < TU_STREAM_CAPACITY; ++i)
        if (tu_streams[i].active && tu_streams[i].device == device &&
            tu_streams[i].count)
            return true;
    return false;
}

static TuStream *tu_stream_owned(TuTask *owner, u64 handle)
{
    u32 slot = (u32)handle;
    u32 generation = (u32)(handle >> 32);
    TuStream *stream;

    if (!owner || !generation || !slot || slot > TU_STREAM_CAPACITY)
        return NULL;
    stream = &tu_streams[slot - 1U];
    if (!stream->active || stream->generation != generation ||
        stream->owner_slot != owner->slot ||
        stream->owner_generation != owner->generation)
        return NULL;
    return stream;
}

static u64 tu_stream_handle(TuStream *stream)
{
    return ((u64)stream->generation << 32) |
           (u32)(stream - tu_streams + 1U);
}
```

`tu_stream_handle` 将当前槽位与 generation 编成一个可复核句柄。后续解析还须检查 Task owner 与 Context 身份，旧代句柄因而不能命中新建 Stream。U45 的源、目标临时 Stream 各自拥有 FIFO 与完成前缀；两侧都完成后，目标 BO 才可读取，中间 pin 才可释放。

```c
static int tu_stream_identity(TuStream *stream)
{
    TuContext *current;
    int status = tu_context_acquire(stream->owner,
                                     stream->context_handle, &current);

    if (status != TU_UAPI_OK)
        return status;
    status = current == stream->context &&
             tu_context_resource_epoch(current) == stream->resource_epoch ?
             TU_UAPI_OK : TU_UAPI_STALE;
    tu_context_put(current);
    return status;
}

#if TU_HAS_UNIT_38
int tu_stream_capture_check(TuTask *owner, u64 handle,
                            TuContext *expected)
{
    TuStream *stream = tu_stream_owned(owner, handle);

    if (!stream || stream->context != expected)
        return TU_UAPI_STALE;
    if (stream->closing || stream->count ||
        tu_stream_cards[stream->device].sync_job)
        return TU_UAPI_BUSY;
    return tu_stream_identity(stream);
}
#endif

static int tu_stream_prefix(TuStream *stream, u64 tail)
{
    if (stream->retired_tail < tail)
        return TU_UAPI_NOT_READY;
    if (stream->first_error_seq && stream->first_error_seq <= tail)
        return stream->first_error;
    return TU_UAPI_OK;
}
```

`tu_stream_identity` 复核 Context 指针与 resource epoch，身份变化返回 STALE；`tu_stream_prefix` 则要求目标 tail 已退休，且将该前缀内首个错误原样返回。两项检查分别约束资源归属与执行结果，单侧 Stream 完成不会替另一侧取得成功。每条边完成并使窗口恢复 READY 后，四个 slot 才能安全轮换使用同一批 pin 页。

```c
#if TU_HAS_UNIT_32 || TU_HAS_UNIT_18
static void tu_stream_note_error(TuStream *stream, u64 tail, int result)
{
    if (result != TU_UAPI_OK &&
        (!stream->first_error_seq || tail < stream->first_error_seq)) {
        stream->first_error_seq = tail;
        stream->first_error = result;
    }
}
#endif

#if TU_HAS_UNIT_31
int tu_stream_prefix_capture(TuTask *owner, u64 handle,
                             TuContext *expected, TuStreamPrefix *prefix)
{
    TuStream *stream = tu_stream_owned(owner, handle);
    TuContext *context;
    u32 device;
    u64 generation;
    int status;

    if (!prefix || !expected)
        return TU_UAPI_INVALID;
    if (!stream || stream->context != expected)
        return TU_UAPI_STALE;
    status = tu_context_acquire(owner, stream->context_handle, &context);
    if (status != TU_UAPI_OK)
        return status;
    if (context != expected ||
        tu_context_resource_epoch(context) != stream->resource_epoch) {
```

这一段沿用 KMD 的异步 Copy 与 Stream 完成模型，没有再开第二条复制实现。临时源与目标 Stream 的 FIFO 及资源寿命是上层选择边的依据。任一 Stream 的完成不能代替另一条 Stream 完成，错误必须沿原有 owner 路径处理。两侧结束后才能读目标或销毁中间 pin也因此可以与 U44 的尾块和中止测试共用边界。

## 显存对象和设备本地 Ring

`reference/kernel/bo.c` 把 BO owner、device ordinal、Context 与 arena backing 保存在同一对象身份下。源读取和目标写入分别解析各自卡的 BO，不因有向对遍历复用错误 backing。错误卡号或旧代 BO 必须在 DMA 提交前拒绝。

```c
#include "bo.h"
#include "usercopy.h"
#if TU_HAS_UNIT_26 || TU_HAS_UNIT_17
#include "gpu_vm.h"
#endif
#if TU_HAS_UNIT_29
#include "module.h"
#include <rvos/mmio.h>
#endif
#if TU_HAS_UNIT_30
#include "stream.h"
#endif

struct TuBo {
    u32 slot_generation;
    u32 owner_slot;
    u32 owner_generation;
    u32 device;
    u32 references;
#if TU_HAS_UNIT_17
    u32 transfer_refs;
#endif
#if TU_HAS_UNIT_17
    u32 role;
#endif
#if TU_HAS_UNIT_17
    TuPool *pool;
#endif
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
```

`TuBo` 保存 owner、Context、卡号和 arena 偏移；`tu_bo_owned` 只在 handle 代际与 Task、Context 同时匹配时返回对象。`tu_bo_init` 为每张卡分别初始化 arena 和 Ring，因而一张卡的 BO 不会被另一卡 Context 解析。初始化失败会返回错误，不发布可用状态。

```c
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

static int tu_bo_zero(TuBo *bo, u32 card, bool recover)
{
    DmaBuffer page = {0};
    u64 done = 0;
```

`tu_bo_zero` 为清零申请一页 bounce buffer，每次只向所属卡的 arena 传输当前分段。失败时尝试 Ring 恢复；若恢复也失败，保留 DMA 页并隔离 BO，避免释放仍可能被设备使用的内存。成功路径逐段推进偏移，直至覆盖整个 BO。

```c
    if (dma_alloc_pages(0, &page) != 0)
        return TU_UAPI_NO_MEMORY;
    memset(page.cpu_addr, 0, TU_DMA_PAGE_BYTES);
    while (done < bo->bytes) {
        u32 bytes = bo->bytes - done < TU_DMA_PAGE_BYTES ?
                    (u32)(bo->bytes - done) : TU_DMA_PAGE_BYTES;

        if (tu_dma_transfer(&tu_bo_rings[card], page.phys_addr,
                            TU_BO_RESERVED_BYTES + bo->arena_offset + done,
                            bytes, false) != 0) {
            if (!recover ||
#if TU_HAS_UNIT_35
                tu_ring_recover(&tu_bo_rings[card]) != 0) {
#else
                tu_ring_init(&tu_bo_rings[card], &tu_devices[card],
                             TU_RING_OFFSET, TU_RING_ENTRIES) != 0) {
#endif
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
```

最后一段清零完成后才释放 bounce 页；恢复失败时 `quarantined` BO 保留页引用。这个失败边界属于卡本地 BO 管理，与上面的有向传输矩阵共用同一对象归属规则。单条边完成即回收临时 Stream 和窗口占用，矩阵大小不会线性增加在途资源。

## 运行结果解释

两种设备数均核对 46 个累计标记；单卡打印 `ordered-pairs=1`，六卡打印 `TU U45 CHECK ordered-pairs=30 source-once=1 host-staged=1`，外层还核对六条 BDF。

如果第 k 条边失败，先分清它是在注册端点、源 D2H、目标 H2D、目标读回还是位图记账。字节模式同时编码来源卡和 Task slot，所以一个错误的当前设备选择通常在第一字节就暴露；尾部偏差则指向分段长度或目标写入范围。位图重复意味着同一 src→dst 被遍历两次，即使最后总次数仍可能正确。只要 DMA 未被证明静止，失败清理仍不能 Unregister pinned slot。

## 可比机制与边界

[U46](47-timeline-tracing.md) 将 U45 的设备执行与 Copy 完成区间接入共享 v1 Trace，进一步区分真实采样与派生的提交/退休边界。U45 的结果由三十条有向边的逐字节值、来源位图和每个 Stream 的完成状态构成，模型 cycle 与 host 时间不参与成功计数。跨卡数据仍经 host-staged 窗口，设备作用域可与 CUDA/HIP/Level Zero 的对象归属原则对照。

## Development 复现

`run` 先构建本章 development profile，再启动固定程序；以下两档分别覆盖单卡和六卡。

```bash
make -C examples/tutorial run UNIT=45 PROFILE=development DEVICES=1
make -C examples/tutorial run UNIT=45 PROFILE=development DEVICES=6
```

单卡检查本章的局部状态、数值与错误边界。六卡沿同一机制逐卡核对对象身份和完成结果。通过与否以本次构建和运行输出为准。
