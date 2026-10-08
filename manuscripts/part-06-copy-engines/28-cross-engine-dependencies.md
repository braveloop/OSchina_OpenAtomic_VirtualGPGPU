# U28：跨引擎依赖与 Runtime Stream/Event

[U22](../part-05-asynchronous-runtime/22-events.md) 的 Event 已能固定 Stream 前缀，[U27](27-copy-compute-engines.md) 则提供真实 Copy/Compute 双引擎；U28 将二者放进一条受检数据路径。一个 Stream 先 H2D，另一个等待其 Copy 前缀完成再执行 RV32 加法 Kernel，第一条 Stream 最后等待 Compute Event 并 D2H 读回。Runtime 的小型入口负责跨流提交，Event 快照与各引擎票据共同保证后续作业不越过生产者。

## 依赖究竟固定在何时

Stream 是由一个 Context 拥有的有序命令队列，Event 是队列中某个已记录前缀的完成标记。`EventRecord(E, P)` 捕获调用当时 P 的前缀，`StreamWaitEvent(Q, E)` 将这个前缀加到 Q 的后续工作之前；随后再次记录 E，不应把已经插入 Q 的等待改指到新前缀。U28 的 H2D、RV32、D2H 因此形成 `P: A,B → E`、`Q: wait E → add → F`、`P: wait F → X → E`，其中箭头表达必须先完成，不承诺两个物理引擎一定同时运行。

这个选择参照 [CUDA Runtime Stream Management](https://docs.nvidia.com/cuda/cuda-runtime-api/cuda_runtime_api/group__CUDART__STREAM.html)、[CUDA Runtime Event Management](https://docs.nvidia.com/cuda/cuda-runtime-api/cuda_runtime_api/group__CUDART__EVENT.html) 与 [CUDA Driver Event Management](https://docs.nvidia.com/cuda/cuda-driver-api/cuda_driver_api/group__CUDA__EVENT.html) 对记录、查询和等待的定义。[HIP 7.15 Stream Management](https://rocm.docs.amd.com/projects/HIP/en/latest/doxygen/html/group___stream.html) 与 [HIP 7.15 Event Management](https://rocm.docs.amd.com/projects/HIP/en/latest/reference/hip_runtime_api/modules/event_management.html) 也区分提交后的等待与 Event 完成。U28 的接口范围为同设备 Context 内的队列前缀、调用时 Event 快照及跨 Copy/Compute 依赖，使用本项目私有状态码与时间戳。执行由 QEMU 软件 RV32 Warp 和双引擎调度完成。

## 创建入口怎样确定归属

用户态的 `reference/user/runtime.c` 中，创建 Stream 先检查输出指针，然后经既有 Runtime Resolve 取得当前 Context；当前栈为空时，Resolve 会取得选中设备的 Primary Context。`SetDevice` 激活所选卡的 Primary 并将它设为当前栈顶，已有 Stream 的归属仍保留在创建时的 Context handle。失败时不写输出指针，调用者的旧值仍可作为回滚哨兵。

完整当前源码：{download}`runtime.c <../../examples/tutorial/reference/user/runtime.c>`、{download}`runtime.h <../../examples/tutorial/reference/user/runtime.h>`、{download}`development/runtime.c <../../examples/tutorial/development/user/runtime.c>`。以下为参考实现中的完整 Stream 创建函数；development 同名入口保留 `NOT_SUPPORTED`，要求逐章实现而非借用参考对象。

```c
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
```

输入只有可写输出指针，Context 由已有 Resolve 决定。NULL 在任何 Resolve 副作用之前返回 `INVALID`，因此不会仅为了创建一个无处保存的对象而激活 Primary。UAPI 失败保留输出值，成功才发布新 handle。内核随后验证 owner、Context 与资源代；Runtime 不在这里维护第二份对象注册表。

Event 创建遵循同一个归属边界，但它有自己的 UAPI 类型。下方函数完整保留成功写回条件，因此测试能够用非零哨兵区分“失败后未写”与意外覆盖。Stream 和 Event 的创建都只通过一次 Resolve、一次创建请求；对象生命周期由内核拥有。

```c
TuS64 tu_runtime_event_create(TuU64 *event)
{
    TuRuntimeResolve resolved;
    TuEventCreate request = {0};
    TuS64 status;

    if (!event)
        return TU_UAPI_INVALID;
    status = tu_runtime_resolve(&resolved);
    if (status != TU_UAPI_OK)
        return status;
    tu_runtime_header(&request.header, sizeof(request));
    request.context = resolved.context;
    status = tu_gpu_request(TU_UAPI_EVENT_CREATE, &request, sizeof(request));
    if (status == TU_UAPI_OK)
        *event = request.event;
    return status;
}
```

`event` 是输出地址，不是 Event handle；NULL 的拒绝必须发生在 Resolve 前。成功返回时 handle 来自 `TU_UAPI_EVENT_CREATE`，失败时调用者的原值仍在。若显式 Driver Context 已被销毁但仍在当前栈上，Resolve 应返回 `STALE`，不能悄悄切到 Primary 创建另一个 Event。U28 的真实用户程序通过哨兵和随后清除当前选择验证这个生命周期边界。

## Primary 生命周期如何暴露旧代对象

Driver Context 的当前栈与 Runtime 选择的设备分别记录状态；当前栈为空时，Runtime Resolve 可以取得所选设备的 Primary。`SetDevice` 还会激活目标卡的 Primary 并替换栈顶，所以 U28 查询该 Primary 的 handle 与资源代，随后显式将常规 Context R 设回当前。先前创建的 Stream/Event 仍归 R，换卡后按原 handle 查询仍须成功。Primary Reset 则使先前的资源代失效，旧 Stream/Event handle 应由既有内核验证返回 `STALE`。

下方是 `tests/user/u28.c` 的完整 Primary 检查函数。它先试 NULL 输出，再创建两个真实对象，Reset 后查旧对象并创建新对象。两个新对象被正常销毁，最后将当前 Context 选择清除，为逐卡 R Context 路径准备可预测入口。

```c
static int initial_primary(void)
{
    TuRuntimeResolve resolved;
    TuU64 stream = 0x3001ULL, event = 0x3002ULL;

    U28_STATUS(0U, 3U, tu_runtime_stream_create(0), TU_UAPI_INVALID);
    U28_STATUS(0U, 4U, tu_runtime_event_create(0), TU_UAPI_INVALID);
    U28_STATUS(0U, 5U, tu_runtime_stream_create(&stream), TU_UAPI_OK);
    U28_STATUS(0U, 6U, tu_runtime_event_create(&event), TU_UAPI_OK);
    U28_STATUS(0U, 7U, tu_runtime_resolve(&resolved), TU_UAPI_OK);
    U28_MATCH(0U, 8U, resolved.device == 0U);
    U28_MATCH(0U, 9U, resolved.context != 0U);
    U28_STATUS(0U, 10U, tu_runtime_stream_query(stream), TU_UAPI_OK);
    U28_STATUS(0U, 11U, tu_runtime_event_query(event), TU_UAPI_OK);
    U28_STATUS(0U, 12U, primary_reset(0U), TU_UAPI_OK);
    U28_STATUS(0U, 13U, tu_runtime_stream_query(stream), TU_UAPI_STALE);
    U28_STATUS(0U, 14U, tu_runtime_event_query(event), TU_UAPI_STALE);
    U28_STATUS(0U, 15U, tu_runtime_stream_create(&stream), TU_UAPI_OK);
    U28_STATUS(0U, 16U, tu_runtime_event_create(&event), TU_UAPI_OK);
    U28_STATUS(0U, 17U, tu_runtime_stream_destroy(stream), TU_UAPI_OK);
    U28_STATUS(0U, 18U, tu_runtime_event_destroy(event), TU_UAPI_OK);
    U28_STATUS(0U, 19U, current(0U), TU_UAPI_OK);
    return 0;
}
```

两个创建请求在 NULL 情况下应立刻失败，因此不会靠隐式 Primary 激活替非法调用兜底。Reset 后旧 handle 的查询必须确切是 `STALE`，而新建 handle 的创建与销毁必须成功；这样同时验证失效和继续使用的能力。这里调用的是 Primary Context Reset，不是整个 QEMU GPU 设备 Reset，固定程序另外检查设备 reset generation 没变。清除当前选择之后，各卡测试通过 Driver Context Create 建立自己的 R，不复用这个 Primary 对象。

## 已有 handle 为何不再解析当前 Context

对象操作只携带 handle，内核已可由 handle 找回 owner、Context 和资源代。再次 Resolve 会在 `SetDevice` 后引入无关的所选卡状态，也可能意外激活 Primary；在 Runtime 包装层重试还会掩盖 UAPI 的 `BUSY`、`STALE` 或故障终态。参考入口因此构造原有请求，直接调用一次 UAPI；是否等待完成由明确的 Sync 操作决定。

以下完整函数是 Stream 的共同 handle 请求助手。Destroy、Query 与 Sync 各调用它一次，直接把请求结果返回调用者。完整源中 Event 有等价的 Event handle 助手，Record 与 Wait 则使用双 handle 请求。

```c
static TuS64 tu_runtime_stream_handle(TuU32 operation, TuU64 stream)
{
    TuStreamHandle request = {0};

    tu_runtime_header(&request.header, sizeof(request));
    request.stream = stream;
    return tu_gpu_request(operation, &request, sizeof(request));
}
```

`operation` 选择已有 UAPI 操作，而 `stream` 始终是创建时取得的 handle。该函数没有本地当前卡缓存，也不对 `BUSY` 作隐式循环。旧代、外 Task 或已销毁 handle 的拒绝由内核验证，并通过原状态向上传递。这样同一 Stream 在选择其他设备后仍指向原 Context，且不能被当作新设备对象重用。

等待函数把 Event 与目标 Stream 一起交给 UAPI。内核在调用时固定 Event 已记录的前缀，同时验证两个 handle 的归属与 Context；它不把 Event 的未来重录作为等待条件。U28 使用该操作连接 H2D 与 Kernel，也连接 Kernel 与 D2H。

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

两个输入都是已存在的 handle，因此这里没有 Resolve 或创建动作。UAPI 成功只表示等待命令被接受，不能推论先前 Copy 已完成。若某个 handle 属于其他 Task 或 Context，内核返回拒绝且不插入半条等待。用户程序随后对 Event 和两个 Stream 显式 Sync，才读取 CPU 端结果。

## 两个 Task 如何提交真实数据流

`tests/user/u28.c` 是独立的 RVOS 用户 ELF，固定程序经 `reference/kernel/task.c` 装载它并按原有 Task 容量运行两个实例。两个 Task 各查询实际设备数，在单卡或六卡拓扑上逐卡执行两轮；每轮的输入包含卡号、Task slot、轮次和 lane，使错卡、错 Task、旧轮数据不能轻易碰巧通过。每张卡创建常规 Driver Context R，Runtime Stream P/Q 和 Event E/F 绑定 R；另建 Context 只用于跨 Context handle 拒绝，之后回到 R 完成真实工作。

完整当前源码：{download}`u28 用户程序 <../../examples/tutorial/tests/user/u28.c>`、{download}`module_add.S <../../examples/tutorial/tests/gpu/module_add.S>`、{download}`reference/task.c <../../examples/tutorial/reference/kernel/task.c>`、{download}`development/task.c <../../examples/tutorial/development/kernel/task.c>`。用户 ELF 的 GPU blob 是此前已经使用的 `module_add.S`，不是在测试中用 CPU 伪算出的设备输出。下面的完整 `main` 说明拓扑来自真实设备查询，并把两个 Task 的差异交给 `one_card` 的 `slot` 输入。

```c
int main(int slot)
{
    TuDeviceQuery query = {0};

    header(&query.header, sizeof(query));
    U28_STATUS(0U, 1U, tu_gpu_request(TU_UAPI_DEVICE_QUERY, &query,
               sizeof(query)), TU_UAPI_OK);
    U28_MATCH(0U, 2U, query.count == 1U || query.count == 6U);
    {
        int status = initial_primary();

        if (status)
            return status;
    }
    for (TuU32 card = 0; card < query.count; ++card) {
        int status = one_card(card, query.count, (TuU32)slot);

        if (status)
            return status >= (int)U28_DIAG_BASE ? status : 10 + status;
    }
    return 0;
}
```

`DEVICE_QUERY` 的实际计数决定循环上界，只有规定的一卡与六卡拓扑被接受。`initial_primary` 先验证 NULL 输出、Primary 创建、Primary Reset 后旧 handle 失效及新 handle 可创建。`one_card` 在六卡时确实选过另一张卡，核对该卡 Primary 的当前身份和资源代，并证明 R 的旧 Event/Stream handle 仍可查询，然后显式恢复 R。每轮都做 pinned H2D A/B、Event E、Q 上的 RV32 加法、Event F、P 上的 D2H X、E 重录和同步，检查 32 个结果及主机尾部哨兵。

`one_card` 中的换卡片段直接检查目标 Primary 状态和 Resolve 结果。`SetDevice(card)` 也会选择该卡 Primary，因此随后用 `current(context)` 显式恢复常规 R。这里不把所选卡与当前 Context 混为同一字段；旧 P/E handle 的查询单独验证原对象归属。

```c
    U28_STATUS(card, 20U, tu_runtime_set_device(target), TU_UAPI_OK);
    U28_STATUS(card, 21U, primary_state(target, &target_state), TU_UAPI_OK);
    U28_MATCH(card, 22U, target_state.active && target_state.handle);
    U28_STATUS(card, 23U, tu_runtime_resolve(&resolved), TU_UAPI_OK);
    U28_MATCH(card, 24U, resolved.device == target &&
              resolved.context == target_state.handle &&
              resolved.resource_epoch == target_state.resource_epoch);
    U28_STATUS(card, 25U, tu_runtime_stream_query(p), TU_UAPI_OK);
    U28_STATUS(card, 26U, tu_runtime_event_query(e), TU_UAPI_OK);
    U28_STATUS(card, 27U, tu_runtime_set_device(card), TU_UAPI_OK);
    U28_STATUS(card, 28U, current(context), TU_UAPI_OK);
    U28_STATUS(card, 29U, tu_runtime_resolve(&resolved), TU_UAPI_OK);
    U28_MATCH(card, 30U, resolved.context == context &&
              resolved.device == card);
```

`target` 在单卡时为 `card`，六卡时为下一张实际卡。状态查询给出目标 Primary 的 handle 和资源代，Resolve 必须与它们逐项一致。P/E 查询成功说明换卡没有改写既有对象。恢复 R 后再次 Resolve，后续 H2D、Kernel 和 D2H 都在 R 所拥有的资源上执行。

创建和释放在同一个 Context 下闭合。三块 64 KiB BO 分别映射 GPUVA，三张用户页注册为 pinned host buffer；输出 BO 的整页读回又检查 32 个结果之外的字节仍为零。另建 O 时栈为 `[R,O]`，弹出并核对 O 后恢复 `[R]`，再以 SET 切换 O/R 验证跨 Context 拒绝；这避免逐卡循环积累重复 R 栈帧。用户先卸 Module、注销 Pin、销毁 Event/Stream，再解除映射、释放 GPUVA/BO；最后创建备用 S、销毁埋在 `[R,S]` 中的 R，弹出 S 后从失效 R 验证创建返回 `STALE` 且输出哨兵不变，接着 SetDevice 恢复准确的 Primary、销毁 S 并清空当前栈。

收尾代码直接保留两个非零输出哨兵，避免把失败的 Create 误读为成功写回。弹出 S 后，原 R 留在栈顶但已被销毁，所以两个 Runtime Create 都须返回 `STALE`。恢复当前 Primary 后还读取 ContextGet 的实际 handle，销毁 S 并清空栈后要求 ContextGet 返回空值。

```c
    if (create_context(card, &spare) != TU_UAPI_OK ||
        destroy_context(context) != TU_UAPI_OK ||
        current_handle(TU_UAPI_CONTEXT_POP, &seen) != TU_UAPI_OK ||
        seen != spare)
        return 14;
    {
        TuU64 stale_stream = 0x30a0ULL;
        TuU64 stale_event = 0x30b0ULL;

        if (tu_runtime_stream_create(&stale_stream) != TU_UAPI_STALE ||
            stale_stream != 0x30a0ULL ||
            tu_runtime_event_create(&stale_event) != TU_UAPI_STALE ||
            stale_event != 0x30b0ULL ||
            tu_runtime_set_device(card) != TU_UAPI_OK ||
            primary_state(card, &card_state) != TU_UAPI_OK ||
            !card_state.active || !card_state.handle ||
            current_handle(TU_UAPI_CONTEXT_GET, &seen) != TU_UAPI_OK ||
            seen != card_state.handle ||
            destroy_context(spare) != TU_UAPI_OK ||
            current(0U) != TU_UAPI_OK ||
            current_handle(TU_UAPI_CONTEXT_GET, &seen) != TU_UAPI_OK ||
            seen != 0U)
            return 15;
    }
```

备用 S 的 Create 只负责把尚有效的 Context 压到 R 上方，销毁 R 不会自动移除埋在栈中的旧 handle。Pop 返回 S，使下一次 Resolve 看见失效 R 并拒绝创建；两个哨兵保持原值。`SetDevice(card)` 替换失效栈顶后，当前值必须等于 card 的真实 Primary handle。销毁 S 与清空当前值结束这一轮，下一张卡从空栈开始。

## 固定程序怎样证明顺序和数值

`tests/units/u28.c` 以受信内核 fixture 建立 BO、GPUVA、Pin、Module、Stream 和 Event，再用现有底层函数提交跨引擎序列。初始查询要求 E/F 为 `NOT_READY` 且 Compute accepted 计数保持；一次 `tu_stream_progress` 后计数仍保持，说明 Kernel 等待 H2D 前缀。后续循环推进已有状态直到 Event 终止，以 Event 与 Engine 计数作为顺序证据。

完整当前源码：{download}`u28 固定程序 <../../examples/tutorial/tests/units/u28.c>`、{download}`Engine ABI <../../examples/tutorial/support/tu_engine_abi.h>`、{download}`Event 实现 <../../examples/tutorial/reference/kernel/event.c>`、{download}`Stream 实现 <../../examples/tutorial/reference/kernel/stream.c>`。以下完整辅助函数读取只读 MMIO trace 的序列戳，避免把撕裂的多字寄存器当作一次完成记录。它还核对 reset 代、引擎、终态与保留字，因此不会把别的引擎或旧代的 trace 当成 U28 结果。

```c
static int trace(u32 address, u32 engine, u32 generation,
                 TuEngineTrace *out)
{
    volatile u32 *mmio =
        (volatile u32 *)tu_devices[0].bar[0].addr;
    u32 words[TU_ENGINE_TRACE_BYTES / sizeof(u32)];
    u64 first, last;

    first = counter(mmio, address, address + 4U);
    if (!first || (first & 1U))
        return TU_UAPI_NOT_READY;
    mmio_acquire();
    for (u32 i = 0; i < TU_ENGINE_TRACE_BYTES / sizeof(u32); ++i)
        words[i] = mmio[address / sizeof(u32) + i];
    mmio_acquire();
    last = counter(mmio, address, address + 4U);
    if (first != last ||
        ((u64)words[0] | ((u64)words[1] << 32)) != first)
        return TU_UAPI_NOT_READY;
    out->stamp = first;
    out->reset_generation = words[2];
    out->engine = words[3];
    out->engine_seq = (u64)words[4] | ((u64)words[5] << 32);
    out->global_seq = (u64)words[6] | ((u64)words[7] << 32);
    out->begin_ns = (u64)words[8] | ((u64)words[9] << 32);
    out->end_ns = (u64)words[10] | ((u64)words[11] << 32);
    out->status = words[12];
    if (out->reset_generation != generation || out->engine != engine ||
        out->status != TU_ENGINE_TRACE_DONE ||
        words[13] || words[14] || words[15])
        return TU_UAPI_STALE;
    return TU_UAPI_OK;
}
```

调用方先保存当前 reset generation，再从对应 Copy 或 Compute trace 偏移读取。序列戳首尾一致且状态为 DONE 才发布到 `out`；尚在写入或版本不同返回 `NOT_READY`。Compute 的 Engine 序号须比提交前 accepted 值恰好多一，绑定到本次 Kernel。Copy trace 的 `begin_ns >= compute.end_ns` 与 D2H 数值共同确认输出读取在计算完成之后。

异步完成由真实状态推进。固定程序在有限上界内重复查询目标 Event；返回 `NOT_READY` 时调用一次既有 Stream progress，查询终态则立即结束循环。Event 返回 OK 表示目标完成，达到上界或返回错误则带阶段名失败。

```c
static int progress_event(TuU28Fixture *fixture, u64 event)
{
    int status = TU_UAPI_NOT_READY;

    for (u32 attempt = 0; attempt < U28_LIMIT; ++attempt) {
        status = tu_event_query(&fixture->owner, event);
        if (status != TU_UAPI_NOT_READY)
            break;
        if (tu_stream_progress() != TU_UAPI_OK)
            return fail("progress", -1);
    }
    return status == TU_UAPI_OK ? 0 : fail("event-result", status);
}
```

输入的 `event` 已由 fixture 的 owner 创建，查询仍经过真正的 Event 状态机。进展调用只是让项目的异步队列继续运行，返回 OK 不代表目标 Event 已完成。只有查询终态为 OK 才让测试继续读取 trace 和数据；超出上界或得到其他错误会带着阶段名失败。该函数没有修改 Event、Stream 或设备的顺序规则，也没有按宿主时间延迟来碰运气。

固定程序通过另一受信 Task 的 handle 操作要求 `STALE`，并在用户程序前后记录每张卡 BO 空闲字节与设备 reset generation。它检查用户程序释放每张实际卡的资源、generation 保持，以及固定 fixture 清理后卡 0 空闲字节回到入口值。`TU U28 CHECK runtime=1 snapshot=1 copy-compute-copy=1 guards=1` 在这些检查完成后输出，外层还要求累计 `TU UNIT PASS unit=28` 与 `TU RUN PASS unit=28 markers=31`。单卡与六卡运行各自保存对应日志和源码身份。

## 运行边界与下一步

本章在 `stages.json` 中承接 U27 的全部开发模块、固定测试、GPU 输入与用户 ELF 列表，再增加 `tests/units/u28.c`、`tests/user/u28.c` 及该用户 ELF 对 `module_add.S` 的 blob 依赖。参考版应在服务器 Ubuntu 上分别用 `PROFILE=reference UNIT=28 DEVICES=1` 和 `DEVICES=6` 构建运行，检查 U00–U28 的 31 个有序标记、20 个实际用户 ELF 以及输入指纹和固件来源。development 仍保留 TODO，必须按正文完成自己的入口并经同样拓扑验证；参考版通过不能转记成 development 通过。站点导航保持 U00–U28，待完整 61 配置矩阵与严格站点验收后才能另行发布候选章。

## 遇到失败时先核对哪条证据

若用户程序返回非零，首先读取其 Task slot 与 `one_card` 阶段码，而不是只看外层缺少的 PASS。创建阶段失败应对照当前 Context 栈、Primary 资源代和输出哨兵；跨 Context 拒绝失败应核对两个 handle 的创建 owner。若真实数据轮次失败，应检查被选中的卡、注册的三张主机页、三个 GPUVA 映射和用户 ELF 中实际嵌入的 `module_add.S` 哈希。保持这些身份对应，才能分清输入路径、依赖边和算术结果。

若固定程序在 `queued-dependency` 或 `copy-before-kernel` 失败，先观察 Compute accepted 计数与 E/F 的实际 Query 状态。该阶段要求 Compute 尚未被接纳，所以成功的最终数值无法替它证明队列先后。若在 `compute-terminal` 失败，应读取同代 Compute trace 的序号和终态，再核对 Event F 是否真正完成。若在 `copy-after-compute` 失败，重点是 D2H 对应 Copy trace 的开始时间是否晚于 Compute 结束，以及输出主机页是否保留尾部哨兵。

资源核对同样是语义的一部分。用户两 Task 在各卡退出后，固定程序要求每卡 BO 空闲字节恢复且设备 reset generation 不变；这排除了用残留分配或整个设备 Reset 掩盖问题。可信 fixture 随后注销 Pin、解除 GPUVA、销毁 BO 和 Context，检查卡 0 的空闲字节再次回到入口值。任何一项失败都应保留本轮源码指纹、固件哈希、外层日志和第一个失败标记，不能把此前 U27 日志或一个单卡 PASS 代入 U28 另一拓扑。

| 检查点 | 必须观察的证据 | 排除的误判 |
|---|---|---|
| E/F 首次查询 | `NOT_READY` | 把提交当作完成 |
| 首次推进 | Compute accepted 不变 | Kernel 越过 H2D |
| F 完成 | 同代 Compute DONE 与新序号 | 复用旧 Kernel trace |
| D2H 完成 | Copy 开始不早于 Compute 结束 | 提前读输出 |
| 数值与尾部 | 32 个逐字结果及主机守卫 | 仅比较局部样本 |
| Task 退出 | 各卡空闲字节与设备代保持 | 遗漏资源或借 Reset 清场 |

这些观测分别覆盖接受、执行、完成和回收，不能彼此替换。表中的时间只用于检查顺序关系，不形成吞吐率或硬件并行度声明。完整判定仍由同一份源码和固件的两次真实拓扑运行给出。

[U29](../part-07-memory-coherence/29-memory-pools.md) 在同一 Stream 完成顺序上引入可复用的 Pool 块，让后续异步分配和释放有明确的 backing 所有者。U28 的 Event 只固定依赖前缀，不能替 Pool 决定块是否仍被在途 Copy 或 Compute 使用；Pool 必须继承现有票据、引用与 quiet 条件。
