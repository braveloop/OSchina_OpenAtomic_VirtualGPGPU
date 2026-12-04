# 第45章：Host-staged跨卡传输实现

配套程序：U44；运行时使用 `UNIT=44`。

[U43](44-multi-device-contexts.md) 已核对端点的 device、Context、epoch 与 BO，U44 将它们接到真实跨卡数据路径。源卡先 D2H 到 Task 所有的 64 KiB pinned host window，源 Stream 完成后目标卡才 H2D，两个设备操作各有可观察的静止边界。四个窗口在固定验证中并存，权限与 pin 引用随窗口状态转移而保留。

正式工程中，staging Context 的 HostAlloc 和两个端点各自的 HostRegister handle 可附着于同一连续物理 backing。共享 backing 会为冲突的 GPU Copy 自动建立跨卡完成依赖；本章固定 `tu_*` 状态机仍由 Progress 显式等待 D2H 完成后推进 H2D，不能省略这个可观察的传输阶段。对象、容量和 CPU 同步边界见[第34章正式工程对照](../part-06-asynchronous-runtime/34-host-pinning.md)。

## 七项传输操作

Endpoint 保存已验证的卡号、Context、epoch 和 BO；Window 固定一段页对齐的用户内存；Post 只提交源 D2H；Progress 等源 Stream 完成后才提交目标 H2D。Complete 必须等两个 Stream 静止，再释放临时 Stream 并把窗口恢复到 READY。Abort 无论发生在 D2H 还是 H2D，先等待已经接纳的 DMA 静止，才允许窗口再次被使用；Unregister 只接受 READY。这个分层使用户态能够观察到传输的两个阶段，不能把一次异步接纳误写成完整跨卡完成。

| 操作 | 前置状态 | 主要动作 | 成功后状态 |
|---|---|---|---|
| Endpoint | 有效 Task Primary | 校验设备与 epoch | 已登记 |
| Window | 未注册且页对齐 | pin 64 KiB READ 与 WRITE | READY |
| Post | READY | 创建两条卡本地 Stream，提交 D2H | D2H |
| Progress | D2H | 等源完成，提交 H2D | H2D |
| Complete | H2D | 等两条 Stream 静止并销毁 | READY |
| Abort | D2H 或 H2D | 等已接纳 DMA 静止并销毁 | READY |
| Unregister | READY | 撤销 pin | 空 |

固定程序先把整页源数据写入源 BO，把目标 BO 填成哨兵。随后仅传输 4096+37 字节，读回完整目标页，逐字节检查前缀来自源而尾部仍是哨兵；这个尾块迫使 Copy 走跨页分段。它还在 D2H 已接纳之后中止第二次传输，并核对窗口能够安全地再次解除 pin。单卡配置用同卡两个不同 BO 验证状态机，六卡配置让源卡和目标卡真正不同。

## 七操作状态机

`reference/user/transport.c` 的 Endpoint 与 Window 先固定 owner、两卡 Context/epoch、BO 范围和 pinned slot。Post/Progress 分别启动源 D2H、目标 H2D，Complete/Abort 以两端 Stream quiet 为归还窗口的条件。Unregister 只接收 READY 窗口。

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

零偏移 `tu_transport_endpoint` 调用 `tu_transport_endpoint_span`，后者核对端点身份、两个 BO 偏移及缓冲区范围，再把偏移保存到端点。随后的 Window 操作只为当前 Task 注册页对齐的主机页，尚未提交源卡或目标卡 DMA。Post 与 Progress 分别推进 D2H、H2D；只有两边已静止，Complete 或 Abort 才能归还窗口。任何检查失败都保留可观察的旧状态，调用者据返回码决定清理。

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

窗口的意义在这里变得具体：它是能被 DMA 寻址、也能被 Task 核对的主机页集合。代码围绕端点、窗口、Post、Progress、Complete、Abort 和 Unregister保存必要引用。每次状态跃迁都必须有唯一的下一状态，调用者必须让当前阶段停在原位。未静止时窗口与 Stream 不得释放避免读到尚在写入的字节。

> **示意片段**：说明 host-staged 传输七操作按 D2H、pin、H2D 依赖推进。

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
    return tu_gpu_request(TU_UAPI_COPY_ASYNC, &request, sizeof(request));
}

TuS64 tu_transport_post(TuTransport *transport, TuU32 slot,
                        TuU32 source, TuU32 target, TuU32 bytes)
{
    TuTransportWindow *window;
    TuS64 status;

    if (!transport || slot >= TU_TRANSPORT_SLOTS ||
        source >= transport->count || target >= transport->count ||
        source == target || !bytes || bytes > TU_TRANSPORT_PAGE ||
        !transport->endpoints[source].buffer.bo ||
        !transport->endpoints[target].buffer.bo ||
        (transport->endpoints[source].buffer.bo ==
         transport->endpoints[target].buffer.bo &&
         transport->endpoints[source].device ==
         transport->endpoints[target].device))
        return TU_UAPI_INVALID;
    window = &transport->windows[slot];
    if (window->state != TU_WINDOW_READY)
        return window->state ? TU_UAPI_BUSY : TU_UAPI_STALE;
    window->source = source;
    window->target = target;
    window->bytes = bytes;
    status = on_card(transport->endpoints[source].device,
                     &transport->endpoints[source]);
```

`copy` 先切到端点所属卡，再把端点的 Context、BO、目标 Stream、窗口 pin、字节数和方向写进异步复制请求。`tu_transport_post` 检查端点不同、长度位于一页内且窗口处于 READY，随后记下 source、target 和 bytes；这些字段让后面的 Progress 知道向哪张卡上传。若任一端点或 BO 无效，它在创建 Stream 前返回 INVALID；若窗口已在 D2H/H2D 阶段，则不能重新占用这块 host staging 页。

```c
    if (status != TU_UAPI_OK)
        return status;
    status = tu_runtime_stream_create(&window->source_stream);
    if (status != TU_UAPI_OK)
        return status;
    status = on_card(transport->endpoints[target].device,
                     &transport->endpoints[target]);
    if (status == TU_UAPI_OK)
        status = tu_runtime_stream_create(&window->target_stream);
    if (status != TU_UAPI_OK) {
        (void)tu_runtime_stream_destroy(window->source_stream);
        window->source_stream = 0;
        return status;
    }
    status = copy(transport, window, source, window->source_stream,
                  TU_BO_COPY_D2H);
    if (status != TU_UAPI_OK) {
        (void)tu_runtime_stream_destroy(window->target_stream);
        (void)tu_runtime_stream_destroy(window->source_stream);
        window->target_stream = window->source_stream = 0;
        return status;
    }
    window->state = TU_WINDOW_D2H;
    return TU_UAPI_OK;
}

TuS64 tu_transport_progress(TuTransport *transport, TuU32 slot)
{
    TuTransportWindow *window;
    TuS64 status;
```

Post 先在 source 卡创建 `source_stream`，再在 target 卡创建 `target_stream`，然后把 source BO 的数据以 D2H 异步复制到共用的 pinned host 窗口。第二条 Stream 创建失败时只销毁已经创建的 source Stream；D2H 提交失败时销毁两条 Stream，避免留下无任务却占用资源的窗口。提交成功后窗口状态变为 D2H，表示复制仍可能在途，并不表示 host 字节已可供 target 读取。Progress 必须先同步 source Stream，确认 D2H 完成，才可向 target Stream 提交 H2D。

```c
    if (!transport || slot >= TU_TRANSPORT_SLOTS)
        return TU_UAPI_INVALID;
    window = &transport->windows[slot];
    if (window->state != TU_WINDOW_D2H)
        return TU_UAPI_INVALID;
    status = tu_runtime_stream_sync(window->source_stream);
    if (status != TU_UAPI_OK)
        return status;
    status = copy(transport, window, window->target,
                  window->target_stream, TU_BO_COPY_H2D);
    if (status == TU_UAPI_OK)
        window->state = TU_WINDOW_H2D;
    return status;
}

static TuS64 quiet(TuTransportWindow *window)
{
    TuS64 result = TU_UAPI_OK;
    TuS64 status;

    if (window->source_stream) {
        status = tu_runtime_stream_sync(window->source_stream);
        if (status != TU_UAPI_OK)
            result = status;
    }
    if (window->target_stream) {
        status = tu_runtime_stream_sync(window->target_stream);
        if (status != TU_UAPI_OK)
            result = status;
    }
    if (result != TU_UAPI_OK)
        return result;
    if (window->source_stream &&
        tu_runtime_stream_destroy(window->source_stream) != TU_UAPI_OK)
        return TU_UAPI_EXECUTION;
    if (window->target_stream &&
        tu_runtime_stream_destroy(window->target_stream) != TU_UAPI_OK)
        return TU_UAPI_EXECUTION;
    window->source_stream = window->target_stream = 0;
    window->state = TU_WINDOW_READY;
    return TU_UAPI_OK;
}
```

源码把物理页、BO 和 Stream 三类对象连在一起，却没有改变它们各自的 owner。端点、窗口、Post、Progress、Complete、Abort 和 Unregister因此仍受原有 KMD 约束。每次状态跃迁都必须有唯一的下一状态，不会为了跨卡路径开一个未验证后门。未静止时窗口与 Stream 不得释放让窗口可以按状态机顺序复用。

```c
TuS64 tu_transport_complete(TuTransport *transport, TuU32 slot)
{
    if (!transport || slot >= TU_TRANSPORT_SLOTS ||
        transport->windows[slot].state != TU_WINDOW_H2D)
        return TU_UAPI_INVALID;
    return quiet(&transport->windows[slot]);
}

TuS64 tu_transport_abort(TuTransport *transport, TuU32 slot)
{
    if (!transport || slot >= TU_TRANSPORT_SLOTS)
        return TU_UAPI_INVALID;
    if (transport->windows[slot].state == TU_WINDOW_READY)
        return TU_UAPI_OK;
    if (transport->windows[slot].state != TU_WINDOW_D2H &&
        transport->windows[slot].state != TU_WINDOW_H2D)
        return TU_UAPI_STALE;
    return quiet(&transport->windows[slot]);
}

TuS64 tu_transport_unregister(TuTransport *transport, TuU32 slot)
{
    TuHostUnregister request = {0};
    TuTransportWindow *window;
    TuS64 status;

    if (!transport || slot >= TU_TRANSPORT_SLOTS)
        return TU_UAPI_INVALID;
    window = &transport->windows[slot];
    if (window->state != TU_WINDOW_READY)
        return window->state ? TU_UAPI_BUSY : TU_UAPI_STALE;
    header(&request.header, sizeof(request));
    request.pin = window->pin;
    status = tu_gpu_request(TU_UAPI_HOST_UNREGISTER, &request,
```

对于一次复制，长度和方向都是请求的一部分，而不是事后由目标缓冲区猜测。端点、窗口、Post、Progress、Complete、Abort 和 Unregister把这些值传到已有异步 Copy 路径。每次状态跃迁都必须有唯一的下一状态，错误应在提交前保持原状态。未静止时窗口与 Stream 不得释放是完成之后核对字节的前提。

## Pin 引用与方向

[U33](../part-06-asynchronous-runtime/34-host-pinning.md) 的 `reference/kernel/pin.c::tu_pin_acquire` 以 Task、页范围、权限和 use 计数固定窗口。H2D 从 host 读取，要求 `TU_HOST_ACCESS_READ`；D2H 向 host 写入，要求 `TU_HOST_ACCESS_WRITE`。窗口同时承担两个方向，注册时取得 READ|WRITE；Abort 和 Complete 均须等两端 DMA quiet 后才释放在途引用，Unregister 只接受 READY。

## 异步 Copy 的接纳路径

`reference/kernel/copy.c` 在每次传输段提交前联合核对 Pin、BO、Context 与 Stream 所属卡。源 D2H 要求 host 可写，目标 H2D 要求 host 可读，并各自保留在途引用。失败后窗口仍由 Abort 等待已接纳 DMA 安静。

```c
#include "copy.h"
#include "gpu_vm.h"
#include "pin.h"
#if TU_HAS_UNIT_18
#include "pool.h"
#endif

typedef enum TuCopyJobState {
    TU_COPY_PREPARED,
    TU_COPY_RUNNING,
    TU_COPY_TERMINAL,
} TuCopyJobState;

typedef struct TuCopyJob {
    TuTask *owner;
    TuContext *context;
    TuHostPin *pin;
    TuBoCopyLease lease;
#if TU_HAS_UNIT_35
    TuVmCopyEndpoint source;
    TuVmCopyEndpoint destination;
    u64 copied;
    bool device_copy;
#endif
    TuBoTransfer segment;
    u64 context_handle;
    u64 pin_offset;
    u64 width_bytes;
    u64 height;
    u64 host_pitch;
    u64 bo_pitch;
    u64 row;
    u64 column;
    u64 resource_epoch;
    u32 device;
    u32 generation;
    u32 segment_bytes;
    u32 direction;
    int result;
    TuCopyJobState state;
    bool active;
} TuCopyJob;
```

窗口的意义在这里变得具体：它是能被 DMA 寻址、也能被 Task 核对的主机页集合。代码围绕Pin、BO、Context 和 Stream 的组合验证保存必要引用。错误上下文或越界请求必须在提交前拒绝，调用者必须让当前阶段停在原位。Copy 的资源引用覆盖整个设备在途区间避免读到尚在写入的字节。

```c
static TuCopyJob tu_copy_jobs[TU_COPY_JOB_CAPACITY];

static TuCopyJob *tu_copy_job_get(u64 handle)
{
    u32 slot = (u32)handle;
    u32 generation = (u32)(handle >> 32);
    TuCopyJob *job;

    if (!slot || slot > TU_COPY_JOB_CAPACITY || !generation)
        return NULL;
    job = &tu_copy_jobs[slot - 1U];
    return job->active && job->generation == generation ? job : NULL;
}

static void tu_copy_job_release(TuCopyJob *job)
{
    if (job->segment.submitted && !job->segment.quiet)
        panic("tutorial Copy DMA still owns pinned pages");
    tu_gpu_vm_hold_end(job->context);
#if TU_HAS_UNIT_35
    if (job->device_copy) {
        tu_gpu_vm_copy_endpoint_release(&job->destination);
        tu_gpu_vm_copy_endpoint_release(&job->source);
    } else {
#endif
    tu_bo_copy_release(&job->lease);
    tu_pin_put(job->pin);
#if TU_HAS_UNIT_35
    }
#endif
    tu_context_put(job->context);
    job->active = false;
    job->context = NULL;
    job->pin = NULL;
}
```

把这段看作一次所有权交接更容易理解。Pin、BO、Context 和 Stream 的组合验证先建立可追踪的资源关系，完成事件再把使用权交回用户态。错误上下文或越界请求必须在提交前拒绝，失败不能用清空结构体来掩盖。Copy 的资源引用覆盖整个设备在途区间决定了安全重试的起点。

```c
static int tu_copy_job_prepare_shape(TuTask *owner,
                                     const TuCopy2DAsync *request,
                                     u64 *handle, u32 *device)
{
    TuCopyJob *job = NULL;
    TuContext *context;
    TuHostPin *pin;
    TuBoCopyLease lease;
    u64 host_span;
    u64 bo_span;
    u64 rows;
    u32 access;
    int status;

    if (!owner || !request || !handle || !device || !request->width_bytes ||
        !request->height || request->host_pitch < request->width_bytes ||
        request->bo_pitch < request->width_bytes || request->reserved ||
        request->direction > TU_BO_COPY_D2H)
        return TU_UAPI_INVALID;
    rows = request->height - 1U;
    if (rows > (~0ULL - request->width_bytes) / request->host_pitch ||
        rows > (~0ULL - request->width_bytes) / request->bo_pitch)
        return TU_UAPI_INVALID;
    host_span = rows * request->host_pitch + request->width_bytes;
    bo_span = rows * request->bo_pitch + request->width_bytes;
    if (request->host_offset > ~0ULL - host_span ||
        request->bo_offset > ~0ULL - bo_span)
        return TU_UAPI_INVALID;
    *handle = 0;
    status = tu_context_acquire(owner, request->context, &context);
    if (status != TU_UAPI_OK)
        return status;
#if TU_HAS_UNIT_18
    if (tu_pool_context_closing(context)) {
        status = TU_UAPI_BUSY;
        goto put_context;
    }
#endif
    access = request->direction == TU_BO_COPY_H2D ?
             TU_HOST_ACCESS_READ : TU_HOST_ACCESS_WRITE;
    status = tu_pin_acquire(owner, request->pin, request->host_offset,
                             host_span, access, &pin);
    if (status != TU_UAPI_OK)
```

异步 Host Copy 先以当前 Task 和请求中的 handle 取得 Context 引用，并在 Pool 已 closing 时返回 BUSY。方向决定 Pin 权限：H2D 要设备读取 host 页，所以要求 `TU_HOST_ACCESS_READ`；D2H 要写 host 页，所以要求 WRITE。`tu_pin_acquire` 还核对 host offset 与跨度，失败就退还 Context 引用，不能把未固定的用户页交给 DMA。下一段再取得 BO 区间 lease 与空 Job 槽；这些引用一直由 Job 持有，直到复制完成或取消后确认设备静止。

```c
        goto put_context;
    status = tu_bo_copy_acquire(owner, context, request->bo,
                                request->bo_offset, bo_span, &lease);
    if (status != TU_UAPI_OK)
        goto put_pin;
    for (u32 i = 0; i < TU_COPY_JOB_CAPACITY; ++i)
        if (!tu_copy_jobs[i].active &&
            tu_copy_jobs[i].generation != ~0U) {
            job = &tu_copy_jobs[i];
            break;
        }
    if (!job) {
        status = TU_UAPI_NO_MEMORY;
        goto put_lease;
    }
    status = tu_gpu_vm_copy_hold_begin(context);
    if (status != TU_UAPI_OK)
        goto put_lease;
    u32 generation = job->generation + 1U;

    *job = (TuCopyJob){0};
    job->generation = generation;
    job->owner = owner;
    job->context = context;
    job->pin = pin;
    job->lease = lease;
    job->context_handle = request->context;
    job->pin_offset = request->host_offset;
    job->width_bytes = request->width_bytes;
    job->height = request->height;
    job->host_pitch = request->host_pitch;
    job->bo_pitch = request->bo_pitch;
    job->resource_epoch = tu_context_resource_epoch(context);
    job->device = tu_context_device(context);
    job->direction = request->direction;
    job->state = TU_COPY_PREPARED;
    job->active = true;
    *device = job->device;
    *handle = ((u64)generation << 32) |
              (u32)(job - tu_copy_jobs + 1U);
    return TU_UAPI_OK;
put_lease:
    tu_bo_copy_release(&lease);
```

源码把物理页、BO 和 Stream 三类对象连在一起，却没有改变它们各自的 owner。Pin、BO、Context 和 Stream 的组合验证因此仍受原有 KMD 约束。错误上下文或越界请求必须在提交前拒绝，不会为了跨卡路径开一个未验证后门。Copy 的资源引用覆盖整个设备在途区间让窗口可以按状态机顺序复用。

```c
put_pin:
    tu_pin_put(pin);
put_context:
    tu_context_put(context);
    return status;
}

int tu_copy_job_prepare(TuTask *owner, const TuCopyAsync *request,
                        u64 *handle, u32 *device)
{
    TuCopy2DAsync shape;

    if (!request)
        return TU_UAPI_INVALID;
    shape = (TuCopy2DAsync){.context = request->context,
                            .pin = request->pin,
                            .host_offset = request->host_offset,
                            .bo = request->bo,
                            .bo_offset = request->bo_offset,
                            .width_bytes = request->bytes,
                            .height = 1,
                            .host_pitch = request->bytes,
                            .bo_pitch = request->bytes,
                            .direction = request->direction,
                            .reserved = request->reserved};
    return tu_copy_job_prepare_shape(owner, &shape, handle, device);
}

#if TU_HAS_UNIT_34
int tu_copy_job_prepare_2d(TuTask *owner, const TuCopy2DAsync *request,
                           u64 *handle, u32 *device)
{
    return tu_copy_job_prepare_shape(owner, request, handle, device);
}
#endif
```

对于一次复制，长度和方向都是请求的一部分，而不是事后由目标缓冲区猜测。Pin、BO、Context 和 Stream 的组合验证把这些值传到已有异步 Copy 路径。错误上下文或越界请求必须在提交前拒绝，错误应在提交前保持原状态。Copy 的资源引用覆盖整个设备在途区间是完成之后核对字节的前提。

```c
#if TU_HAS_UNIT_35
int tu_copy_job_prepare_d2d(TuTask *owner, const TuCopyD2DAsync *request,
                            u64 *handle, u32 *device)
{
    TuVmCopyEndpoint source, destination;
    TuContext *context;
    TuCopyJob *job = NULL;
    u32 generation;
    int status;

    if (!owner || !request || !handle || !device || !request->bytes ||
        request->flags || request->reserved ||
        request->src_va < TU_GPUVA_FIRST ||
        request->dst_va < TU_GPUVA_FIRST ||
        request->src_va >= TU_GPUVA_LIMIT ||
        request->dst_va >= TU_GPUVA_LIMIT ||
        request->bytes > TU_GPUVA_LIMIT - request->src_va ||
        request->bytes > TU_GPUVA_LIMIT - request->dst_va)
        return TU_UAPI_INVALID;
```

从时间顺序看，提交、设备执行与主机复用是三件不同的事。Pin、BO、Context 和 Stream 的组合验证只处理当前所在的阶段。错误上下文或越界请求必须在提交前拒绝，所以下一阶段必须显式等待。Copy 的资源引用覆盖整个设备在途区间使 Abort 与 Complete 有共同的安静判据。

## 尾块与中止检查

固定程序传输 4096+37 字节，逐字节比对目标前缀，并确认尾部保留哨兵；单卡使用两个 BO，六卡使用不同设备。第二次传输在 D2H 接纳后 Abort，必须等 DMA quiet 才可解除 pin 或复用 slot。单卡和六卡按同一尾块与 Abort 安静条件核验。

## Stream 完成和等待

`reference/kernel/stream.c` 使同一 Stream 内的 Copy 与控制项按 FIFO 退休，Query/Sync 观察真实终态。Transport Progress 据此决定是否可从源 D2H 转入目标 H2D。Reset 或 Task 退出仍须保留在途对象直到设备 quiet。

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

`TuStreamEntry` 保存 FIFO 项的 tail 和 order；Event 快照、Pool FREE token 等更高单元类型占用同一受检队列项。每项由创建它的 Stream 和 Task 持有，退休时按 kind 归还相应引用。U44 的 Copy 依赖 tail 完成状态，Window 只在两个方向的项都退休后恢复 READY。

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

`TuStreamCard` 为每张卡记录当前 active Stream、同步请求和对应 Job handle；U36 起另有 Copy Stream/Job 槽。调度器用这些字段区分已接纳的 Compute 与 Copy 工作，查询据各自终态推进 FIFO。U44 的源 D2H 与目标 H2D 分别借用卡本地 Stream，只有两侧完成后才归还窗口使用权。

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

这两个只读计数分别记录 Task 退出时实际取消的 Job 和 Wait 项。U44 的清理测试读取前后差值，结合窗口状态与 Pin use 计数确认取消路径。已开始的 DMA 仍按 quiet 边界完成或终止，计数变化自身不会释放其页面引用。窗口在资源收口后回到 READY，下一次 Post 才可重用。

## 构建、运行和失败定位

两种设备数均核对 45 个累计标记，固定摘要为 `TU U44 CHECK staged-dma=1 tail=4133 abort-quiet=1 slots=4`。

若 Post 返回 BUSY，先辨别是当前窗口已在途、Stream 表已满，还是此前 Task 留下未完成 Copy。Progress 失败时保持窗口占用，沿 Abort 路径等待 DMA 安静；静止状态未知时继续保留 pin。若目标尾部被改写，核对请求 bytes、64 KiB BO 边界和每段 4 KiB DMA 长度。若前缀值不对，分别确认源 D2H 和目标 H2D 均已完成，再读取目标数据比较。

## 对照边界

[U45](46-multi-device-exchange.md) 复用 U44 的 Endpoint、Window、Post、Progress、Complete、Abort、Unregister 七操作状态机，在六张卡的三十个有向端点对上逐边验证来源。Host-staged 的 D2H→pinned page→H2D 顺序与两端 quiet 条件保持不变；目标数值和来源位图再检验交换矩阵。CUDA/HIP 的 page-locked memory 与 Stream 完成语义只作为概念参照，本章数据由 RVOS/QEMU 的私有 DMA 路径产生。

## Development 复现

`run` 先构建本章 development profile，再启动固定程序；以下两档分别覆盖单卡和六卡。

```bash
make -C examples/tutorial run UNIT=44 PROFILE=development DEVICES=1
make -C examples/tutorial run UNIT=44 PROFILE=development DEVICES=6
```

单卡检查本章的局部状态、数值与错误边界。六卡沿同一机制逐卡核对对象身份和完成结果。通过与否以本次构建和运行输出为准。
