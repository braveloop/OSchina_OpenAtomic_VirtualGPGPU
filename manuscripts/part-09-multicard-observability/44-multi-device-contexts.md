# 第44章：多GPU Context实现

配套程序：U43；运行时使用 `UNIT=43`。

[U42](../part-08-graphs/43-graph-update-lifetime.md) 已让排队 Graph Job 持有 Context、Version 与 resource epoch；六卡拓扑要求这些身份再绑定明确设备。U43 沿用 Context、Primary、BO 与 Stream 隔离，把端点注册前的 device、owner、epoch 和容量验证集中为一项受检操作。一个数值 handle 只有在当前 Task、指定设备和同代资源表中解析成功，才能成为 [U44](45-host-staged-transport.md) 的源或目标端点。

## 边界和执行条件

这里的端点是 RVOS 用户态保存的一份对象描述，包含卡号、Context handle、资源 epoch、BO handle 和容量。它不创建跨卡 GPUVA，也不给另一张卡暴露本卡 VRAM；卡间数据稍后要经过已锁定的客体主机页。端点注册先在指定卡上 SetDevice，再 Resolve 当前 Primary，并把解析得到的 Context/epoch 同调用者给出的 BO 包装对比。一个 Task 的旧 Primary 身份或另一张卡的 Context 不能凭一个数值相同的 handle 通过检查。

固定程序在一个和六个 PCI 设备配置下各运行两个 RVOS Task。每个 Task 都独立创建卡本地 BO，逐个注册端点，并尝试错误卡号与不对齐窗口；成功路径清理 BO 和 pin。设备数不是数组上限的替代品：Context 表 32 项、Stream 表 8 项，U43 没有扩大这些容量。状态标记只在固定测试和真实用户程序都通过后产生。

| 身份 | 由谁建立 | 每次使用前核对 | 失败结果 |
|---|---|---|---|
| Task | RVOS 调度器 | slot 与 generation | 外来对象 STALE |
| Context | KMD Context 表 | owner、device generation、resource epoch | 旧代际 STALE |
| Primary | 每 Task 每卡状态 | 选中卡与资源活动期 | 失活或旧 epoch STALE |
| BO | Context 名下显存对象 | handle、所属 Context、长度 | 错误归属或越界拒绝 |
| Window | HostRegister pin | 4 KiB 对齐、64 KiB 范围、READ 与 WRITE | INVALID 或 BUSY |

## Context与Primary归属

下面按实际调用顺序阅读源码。KMD 在 RVOS 内核态核对 Task、Context 与 BO 归属；Runtime 在当前 Task 的用户态解析选中卡和 Primary 的 epoch。端点注册只保存经过验证的本卡对象描述，QEMU 设备随后只执行经 KMD 接纳的命令。这里没有 Peer BAR 映射或跨 Context 共用页表。

## Context 代际与归属

`examples/tutorial/reference/kernel/context.c` 中的以下片段负责Context 的 owner、设备代际和引用。把它与上一层的返回码连起来读，才能判断一个非零 handle 究竟仍属于哪个 Task 和哪张卡。这里保留源代码的调用顺序，较长函数在相邻代码块中续接。

```c
#include "context.h"
#include "tu_contract.h"
#if TU_HAS_UNIT_16
#include "gpu_vm.h"
#endif

struct TuContext {
    u32 slot_generation;
    u32 owner_slot;
    u32 owner_generation;
    u32 device;
    u32 device_generation;
    u32 references;
    bool active;
#if TU_HAS_UNIT_17
    u64 resource_epoch;
#endif
#if TU_HAS_UNIT_28
    bool primary;
    bool resources_active;
    bool poisoned;
#endif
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
```

`tu_context_owned` 把 handle 低 32 位解释为表项编号、高 32 位解释为槽代际，先拒绝零值和越界编号。找到表项后，它要求 `active`、槽代际、owner Task 槽和 owner 代际全部匹配，才返回 Context 指针。跨 Task 或已经销毁并复用槽位的旧 handle 得到空指针，调用者据此返回 STALE。下一段的 Create 负责填这些字段；查询函数本身不会创建或增加引用。

```c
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
        regs[GPGPU_REG_RESET_GENERATION / sizeof(u32)];
    context->references = 0;
    context->active = true;
#if TU_HAS_UNIT_17
    context->resource_epoch = 1;
#endif
#if TU_HAS_UNIT_28
    context->primary = false;
    context->resources_active = true;
    context->poisoned = false;
#endif
    *handle = ((u64)context->slot_generation << 32) |
              (u32)(context - tu_contexts + 1U);
    return TU_UAPI_OK;
}

int tu_context_destroy(TuTask *owner, u64 handle)
{
    TuContext *context = tu_context_owned(owner, handle);
```

`tu_context_create` 先确认 owner、输出地址和设备编号，再找一个 inactive 且槽代际尚可递增的表项；没有空槽返回 NO_MEMORY，设备 BAR0 不可访问返回 NOT_READY。成功时它增加槽代际，写入 owner 槽与代际、卡号及该卡当前 reset generation，并把引用数清零、状态置 active。返回给用户的 handle 由高 32 位槽代际和低 32 位表项编号加一组成，后续查找会重新校验这些字段。创建只登记 Context 身份，不会替其他卡创建资源或修改它们的状态。

```c
    if (!context)
        return TU_UAPI_STALE;
#if TU_HAS_UNIT_28
    if (context->primary)
        return TU_UAPI_NOT_SUPPORTED; /* Use Primary release/reset. */
#endif
    if (context->references)
        return TU_UAPI_BUSY;
#if TU_HAS_UNIT_16
    if (tu_gpu_vm_drop_context(context) != TU_UAPI_OK)
        return TU_UAPI_EXECUTION;
#endif
    context->active = false;
#if TU_HAS_UNIT_27
    if (owner->current_depth &&
        owner->current_contexts[owner->current_depth - 1U] == handle)
        tu_task_current_remove_top(owner, handle);
#endif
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

Destroy 先用 `tu_context_owned` 验证 handle 仍属于当前 Task；Primary Context 必须走自己的 release/reset 接口，普通 Destroy 返回 NOT_SUPPORTED。普通 Context 若仍有引用返回 BUSY，若 GPU VM 清理失败返回 EXECUTION，只有清理成功才把 `active` 置假并在需要时移除当前栈顶。Info 用同一归属检查读取卡号与设备 reset generation，输出指针无效则返回 INVALID。创建请求的回滚入口只把本次仍能查到的 Context 置 inactive，使输出失败时不留下不可见的活动句柄。

```c
void tu_context_drop_owner(TuTask *owner)
{
    if (!owner)
        return;
    for (u32 slot = 0; slot < TU_CONTEXT_CAPACITY; ++slot) {
        TuContext *context = &tu_contexts[slot];

        if (context->active && context->owner_slot == owner->slot &&
            context->owner_generation == owner->generation) {
#if TU_HAS_UNIT_14
            if (context->references)
                panic("tutorial Context owner cleanup still referenced");
#endif
#if TU_HAS_UNIT_16
            if (tu_gpu_vm_drop_context(context) != TU_UAPI_OK)
                panic("tutorial Context GPUVM cleanup not quiet");
#endif
            context->active = false;
        }
    }
}

#if TU_HAS_UNIT_14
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
#if !TU_HAS_UNIT_28
    volatile u32 *regs;
#endif
    int status;
```

`tu_context_acquire` 先解析 handle，再检查 Task owner 与设备代际，成功后才增加引用并交给调用者。已失效的 Primary 返回 NOT_READY，poisoned Context 返回 EXECUTION，旧代际返回 STALE。引用溢出被拒绝；释放 Context 前必须退还这些引用。

```c
#if TU_HAS_UNIT_28
    status = tu_context_validate_identity(owner, handle, &context);
    if (status != TU_UAPI_OK)
        return status;
    if (context->poisoned)
        return TU_UAPI_EXECUTION;
    if (context->primary && !context->resources_active)
        return TU_UAPI_NOT_READY;
#else
    status = tu_context_resolve(owner, handle, &context);
    if (status != TU_UAPI_OK)
        return status;
    regs = (volatile u32 *)tu_devices[context->device].bar[0].addr;
    if (!regs)
        return TU_UAPI_NOT_READY;
    if (regs[GPGPU_REG_RESET_GENERATION / sizeof(u32)] !=
        context->device_generation)
        return TU_UAPI_STALE;
#endif
    if (context->references == ~0U)
        return TU_UAPI_NO_MEMORY;
    ++context->references;
    *out = context;
    return TU_UAPI_OK;
}

#if TU_HAS_UNIT_17
int tu_context_validate_identity(TuTask *owner, u64 handle,
                                 TuContext **out)
{
    TuContext *context;
    volatile u32 *regs;
    int status = tu_context_resolve(owner, handle, &context);
```

这一段展示失败边界怎样与正常路径共用同一入口。对Context 的 owner、设备代际和引用的检查通过后，调用者才会获得继续操作所需的稳定对象。跨 Task 或旧代际 handle 必须返回 STALE，不会用自动重试掩盖身份错误。对象释放前引用必须归零解释了为什么引用和销毁顺序都要明确。

```c
    if (status != TU_UAPI_OK)
        return status;
    regs = (volatile u32 *)tu_devices[context->device].bar[0].addr;
    if (!regs)
        return TU_UAPI_NOT_READY;
    if (regs[GPGPU_REG_RESET_GENERATION / sizeof(u32)] !=
        context->device_generation)
        return TU_UAPI_STALE;
    if (out)
        *out = context;
    return TU_UAPI_OK;
}

u64 tu_context_resource_epoch(const TuContext *context)
{
    return context ? context->resource_epoch : 0;
}
#endif

#if TU_HAS_UNIT_28
int tu_context_create_primary(TuTask *owner, u32 device, u64 *handle)
{
    TuContext *context;
    int status = tu_context_create(owner, device, handle);

    if (status != TU_UAPI_OK)
        return status;
    context = tu_context_owned(owner, *handle);
    if (!context)
        panic("tutorial primary creation lost owner");
    context->primary = true;
    return TU_UAPI_OK;
}

bool tu_context_is_primary(const TuContext *context)
```

当前代码的关键是给已有对象加上可验证的作用域。Context 的 owner、设备代际和引用使 Runtime 和 KMD 对卡号的理解一致。跨 Task 或旧代际 handle 必须返回 STALE，所以不必扩大 Stream 或 Context 表。对象释放前引用必须归零在单卡和六卡配置下使用同一套检查。

## Primary 与当前选择

[U28](../part-05-vm-context-management/29-runtime-primary-context.md) 已给出 `reference/kernel/primary.c` 的登记、snapshot/retain 与 scope reset。本章复用其代际边界：`SetDevice` 只改变后续 Resolve 的选择，已创建 Context、BO 和 Stream 仍按原 owner、device、epoch 核对。

## Runtime 解析与 BO 包装

`examples/tutorial/reference/user/runtime.c` 中的以下片段负责SetDevice、Resolve、Malloc 与 Copy 的组合。把它与上一层的返回码连起来读，才能判断一个非零 handle 究竟仍属于哪个 Task 和哪张卡。这里保留源代码的调用顺序，较长函数在相邻代码块中续接。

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

`tu_runtime_check` 将缓存的 BO 包装与当前 Resolve 的 Context、resource epoch 再比较。SetDevice 后若选择了另一张卡，即使数值 handle 相同也返回 STALE。Malloc 只在当前解析成功后创建 BO，并把当时的 Context 与 epoch 写回包装；后续 Copy 继续按这个身份验收。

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

这一段展示失败边界怎样与正常路径共用同一入口。对SetDevice、Resolve、Malloc 与 Copy 的组合的检查通过后，调用者才会获得继续操作所需的稳定对象。缓存的 BO 必须和当前 Context 与 epoch 再次匹配，不会用自动重试掩盖身份错误。失败不会把错误卡号的 BO 解释为可用解释了为什么引用和销毁顺序都要明确。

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

当前代码的关键是给已有对象加上可验证的作用域。SetDevice、Resolve、Malloc 与 Copy 的组合使 Runtime 和 KMD 对卡号的理解一致。缓存的 BO 必须和当前 Context 与 epoch 再次匹配，所以不必扩大 Stream 或 Context 表。失败不会把错误卡号的 BO 解释为可用在单卡和六卡配置下使用同一套检查。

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
```

从调用者视角看，输入是卡号与私有 handle，输出是成功或精确的拒绝码。中间路径用SetDevice、Resolve、Malloc 与 Copy 的组合确认身份，成功时才保存可复用的端点描述。缓存的 BO 必须和当前 Context 与 epoch 再次匹配，旧值不能因为结构仍在内存中就被接受。失败不会把错误卡号的 BO 解释为可用是后续传输能安全借用端点的原因。

## 最小端点及窗口验证

`examples/tutorial/reference/user/transport.c` 中的以下片段负责端点注册时的卡号、Context 与 BO 长度校验。把它与上一层的返回码连起来读，才能判断一个非零 handle 究竟仍属于哪个 Task 和哪张卡。这里保留源代码的调用顺序，较长函数在相邻代码块中续接。

```c
#include "transport.h"

#define TU_WINDOW_READY 1U
#define TU_WINDOW_D2H 2U
#define TU_WINDOW_H2D 3U

static void header(TuUapiHeader *value, TuU32 size)
{
    value->version = TU_UAPI_VERSION;
    value->size = size;
    value->reserved[0] = value->reserved[1] = 0;
}

static TuS64 on_card(TuU32 card, const TuTransportEndpoint *endpoint)
{
    TuRuntimeResolve current;
    TuS64 status = tu_runtime_set_device(card);

    if (status != TU_UAPI_OK)
        return status;
    status = tu_runtime_resolve(&current);
    if (status != TU_UAPI_OK)
        return status;
    return current.device == card &&
           current.context == endpoint->buffer.context &&
           current.resource_epoch == endpoint->buffer.resource_epoch ?
           TU_UAPI_OK : TU_UAPI_STALE;
}

TuS64 tu_transport_endpoint(TuTransport *transport, TuU32 index,
                            TuU32 device,
                            const TuRuntimeBuffer *buffer)
{
    return tu_transport_endpoint_span(transport, index, device, buffer,
                                      0U, 0U);
}

TuS64 tu_transport_endpoint_span(TuTransport *transport, TuU32 index,
                                 TuU32 device,
                                 const TuRuntimeBuffer *buffer,
                                 TuU32 source_offset, TuU32 target_offset)
{
    TuTransportEndpoint endpoint;
    TuS64 status;
```

`tu_transport_endpoint` 是零偏移便捷入口，实际注册由 `tu_transport_endpoint_span` 完成。它先拒绝非法索引、卡号、空身份和越界偏移，再调用 `on_card` 核对当前 Task 在该卡的 Primary Context 与 epoch。验证成功才保存端点副本；此处既不提交 DMA，也不取得另一卡的显存地址。窗口注册是后续独立步骤，失败时应保留原状态和返回码。

```c
    if (!transport || !buffer || index >= TU_TRANSPORT_ENDPOINTS ||
        device >= 6U || !buffer->context ||
        !buffer->bo || !buffer->resource_epoch ||
        buffer->bytes < TU_TRANSPORT_PAGE ||
        source_offset >= buffer->bytes || target_offset >= buffer->bytes)
        return TU_UAPI_INVALID;
    endpoint.buffer = *buffer;
    endpoint.device = device;
    endpoint.source_offset = source_offset;
    endpoint.target_offset = target_offset;
    status = on_card(device, &endpoint);
    if (status != TU_UAPI_OK)
        return status;
    transport->endpoints[index] = endpoint;
    if (transport->count <= index)
        transport->count = index + 1U;
    return TU_UAPI_OK;
}

TuS64 tu_transport_window(TuTransport *transport, TuU32 slot,
                          void *aligned_page)
{
    TuHostRegister request = {0};
    TuTransportWindow *window;
    TuS64 status;

    if (!transport || slot >= TU_TRANSPORT_SLOTS || !aligned_page ||
        ((TuU64)(unsigned long)aligned_page & 4095U))
        return TU_UAPI_INVALID;
    window = &transport->windows[slot];
    if (window->state)
        return TU_UAPI_BUSY;
    header(&request.header, sizeof(request));
    request.user_va = (TuU64)(unsigned long)aligned_page;
    request.bytes = TU_TRANSPORT_PAGE;
    request.access = TU_HOST_ACCESS_READ | TU_HOST_ACCESS_WRITE;
    status = tu_gpu_request(TU_UAPI_HOST_REGISTER, &request,
                            sizeof(request));
    if (status == TU_UAPI_OK) {
        window->host = aligned_page;
        window->pin = request.pin;
        window->state = TU_WINDOW_READY;
    }
    return status;
}
```

窗口注册先检查用户页按 4 KiB 对齐且长度符合本阶段固定 host staging 大小，再用 `TU_UAPI_HOST_REGISTER` 请求给它建立可读可写 Pin。成功时把 `aligned_page`、返回的 pin handle 与 READY 状态一起存进窗口；失败时窗口仍不可用于 Post。Pin 属于当前 Task 的用户页，后续跨卡传输通过 source D2H 和 target H2D 轮流使用它，并不让一张卡直接访问另一张卡的 BO。Unregister 必须等窗口不再有在途 Stream，才能退还这份 Pin。

> **示意片段**：说明传输窗口将源/目标卡、字节数和 owner 一并绑定。

```c
static TuS64 copy(TuTransport *transport, TuTransportWindow *window,
                  TuU32 endpoint_index, TuU64 stream, TuU32 direction)
{
    const TuTransportEndpoint *endpoint = &transport->endpoints[endpoint_index];
    TuCopyAsync request = {0};
    TuS64 status = on_card(endpoint->device, endpoint);

    if (status != TU_UAPI_OK)
        return status;
    header(&request.header, sizeof(request));
    request.context = endpoint->buffer.context;
    request.stream = stream;
    request.pin = window->pin;
    request.bo = endpoint->buffer.bo;
    request.bytes = window->bytes;
    request.direction = direction;
```

成功值只有在先前的验证仍成立时才有意义。围绕端点注册时的卡号、Context 与 BO 长度校验的代码保留了 owner、epoch 与设备代际的联系，避免把句柄当成裸地址。页窗口必须对齐且不得重复 pin，固定测试会把这种拒绝当作预期行为。继续阅读时可用U43 只建立端点身份，不跨设备直接寻址检查每一处释放。

## 端点检查

`tests/user/u43.c` 在单卡与六卡分别创建 Context 和 BO，验证 Endpoint 的 device、Context、resource epoch 与 BO 范围；Host Window 注册、重复注册和跨 Task 访问按原 pin 规则返回对应状态。单卡和六卡使用相同的端点身份与窗口检查。

## 运行与验收

两种配置均核对 44 个累计标记和 `TU U43 CHECK endpoint-context=1 window=1 cards=N`；六卡串口还需列出六个真实 BDF。新增标记只在前驱通过后出现。

若错误卡号被接受，首先检查 Resolve 是否真的在指定卡后执行，再检查 Context 与 epoch 是否都参与比较。若 HostRegister 返回 BUSY，核对窗口是否已注册或页区间是否与另一 pin 重叠；若卸载时仍 BUSY，先查还有没有异步 Copy 引用。这个检查路径避免把端点注册误认为数据已经传输，也让 U44 的窗口生命周期有可以复用的前置条件。

## 与现有机制的关系

[U44](45-host-staged-transport.md) 将 U43 已核对的端点接到源 D2H、pinned host slot 与目标 H2D，窗口状态继续沿 owner/device/epoch 验证。U43 本身只登记身份，不提交跨卡 DMA；注册成功与实际数据完成由不同标记证明。CUDA、HIP 与 Level Zero 的设备作用域可作为对象归属参照，本章端点字段和错误码仍由 RVOS 私有路径定义。

## Development 复现

`run` 先构建本章 development profile，再启动固定程序；以下两档分别覆盖单卡和六卡。

```bash
make -C examples/tutorial run UNIT=43 PROFILE=development DEVICES=1
make -C examples/tutorial run UNIT=43 PROFILE=development DEVICES=6
```

单卡检查本章的局部状态、数值与错误边界。六卡沿同一机制逐卡核对对象身份和完成结果。通过与否以本次构建和运行输出为准。
