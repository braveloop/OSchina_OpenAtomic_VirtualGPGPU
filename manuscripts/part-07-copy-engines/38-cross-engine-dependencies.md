# 第38章：跨引擎Stream/Event同步实现

配套程序：U37；运行时使用 `UNIT=37`。

[U31](../part-06-asynchronous-runtime/32-events.md) 的 Event 已能固定 Stream 前缀，[U36](37-copy-compute-engines.md) 则提供真实 Copy/Compute 双引擎；U37 将二者放进一条受检数据路径。一个 Stream 先 H2D，另一个等待其 Copy 前缀完成再执行 RV32 加法 Kernel，第一条 Stream 最后等待 Compute Event 并 D2H 读回。Runtime 的小型入口负责跨流提交，Event 快照与各引擎票据共同保证后续作业不越过生产者。

## 依赖固定时点

Stream 是由一个 Context 拥有的有序命令队列，Event 是队列中某个已记录前缀的完成标记。`EventRecord(E, P)` 捕获调用当时 P 的前缀，`StreamWaitEvent(Q, E)` 将这个前缀加到 Q 的后续工作之前；随后再次记录 E，不应把已经插入 Q 的等待改指到新前缀。U37 的 H2D、RV32、D2H 因此形成 `P: A,B → E`、`Q: wait E → add → F`、`P: wait F → X → E`，其中箭头表达必须先完成，不承诺两个物理引擎一定同时运行。

这个选择参照 [CUDA Runtime Stream Management](https://docs.nvidia.com/cuda/cuda-runtime-api/cuda_runtime_api/group__CUDART__STREAM.html)、[CUDA Runtime Event Management](https://docs.nvidia.com/cuda/cuda-runtime-api/cuda_runtime_api/group__CUDART__EVENT.html) 与 [CUDA Driver Event Management](https://docs.nvidia.com/cuda/cuda-driver-api/cuda_driver_api/group__CUDA__EVENT.html) 对记录、查询和等待的定义。[HIP 7.15 Stream Management](https://rocm.docs.amd.com/projects/HIP/en/latest/doxygen/html/group___stream.html) 与 [HIP 7.15 Event Management](https://rocm.docs.amd.com/projects/HIP/en/latest/reference/hip_runtime_api/modules/event_management.html) 也区分提交后的等待与 Event 完成。U37 的接口范围为同设备 Context 内的队列前缀、调用时 Event 快照及跨 Copy/Compute 依赖，使用本项目私有状态码与时间戳。执行由 QEMU 软件 RV32 Warp 和双引擎调度完成。

## 创建入口归属

用户态的 `reference/user/runtime.c` 中，创建 Stream 先检查输出指针，然后经既有 Runtime Resolve 取得当前 Context；当前栈为空时，Resolve 会取得选中设备的 Primary Context。`SetDevice` 激活所选卡的 Primary 并将它设为当前栈顶，已有 Stream 的归属仍保留在创建时的 Context handle。失败时不写输出指针，调用者的旧值仍可作为回滚哨兵。

完整当前源码：{download}`runtime.c <../../examples/tutorial/reference/user/runtime.c>`、{download}`runtime.h <../../examples/tutorial/reference/user/runtime.h>`、{download}`development/runtime.c <../../examples/tutorial/development/user/runtime.c>`。以下为参考实现中的完整 Stream 创建函数，逐章实现时应保留相同的输入与输出条件。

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

`event` 是输出地址，不是 Event handle；NULL 的拒绝必须发生在 Resolve 前。成功返回时 handle 来自 `TU_UAPI_EVENT_CREATE`，失败时调用者的原值仍在。若显式 Driver Context 已被销毁但仍在当前栈上，Resolve 应返回 `STALE`，不能悄悄切到 Primary 创建另一个 Event。U37 的真实用户程序通过哨兵和随后清除当前选择验证这个生命周期边界。

## Primary 旧代对象

Primary Reset 使旧 Stream/Event handle 变为 `STALE`，新建对象仍可使用；清除当前选择后，各卡测试另建 Driver Context。`tests/user/u37.c::initial_primary` 检查 NULL 输出、旧代查询和新代创建销毁，设备 Reset generation 不随 Primary Reset 改变。

## handle与Context归属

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

等待函数把 Event 与目标 Stream 一起交给 UAPI。内核在调用时固定 Event 已记录的前缀，同时验证两个 handle 的归属与 Context；它不把 Event 的未来重录作为等待条件。U37 使用该操作连接 H2D 与 Kernel，也连接 Kernel 与 D2H。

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

## 双Task数据流

`tests/user/u37.c` 是独立的 RVOS 用户 ELF，固定程序经 `reference/kernel/task.c` 装载它并按原有 Task 容量运行两个实例。两个 Task 各查询实际设备数，在单卡或六卡拓扑上逐卡执行两轮；每轮的输入包含卡号、Task slot、轮次和 lane，使错卡、错 Task、旧轮数据不能轻易碰巧通过。每张卡创建常规 Driver Context R，Runtime Stream P/Q 和 Event E/F 绑定 R；另建 Context 只用于跨 Context handle 拒绝，之后回到 R 完成真实工作。

完整当前源码：{download}`u37 用户程序 <../../examples/tutorial/tests/user/u37.c>`、{download}`module_add.S <../../examples/tutorial/tests/gpu/module_add.S>`、{download}`reference/task.c <../../examples/tutorial/reference/kernel/task.c>`、{download}`development/task.c <../../examples/tutorial/development/kernel/task.c>`。用户 ELF 的 GPU blob 是此前已经使用的 `module_add.S`，不是在测试中用 CPU 伪算出的设备输出。下面的完整 `main` 说明拓扑来自真实设备查询，并把两个 Task 的差异交给 `one_card` 的 `slot` 输入。

```c
int main(int slot)
{
    TuDeviceQuery query = {0};

    header(&query.header, sizeof(query));
    U37_STATUS(0U, 1U, tu_gpu_request(TU_UAPI_DEVICE_QUERY, &query,
               sizeof(query)), TU_UAPI_OK);
    U37_MATCH(0U, 2U, query.count == 1U || query.count == 6U);
    {
        int status = initial_primary();

        if (status)
            return status;
    }
    for (TuU32 card = 0; card < query.count; ++card) {
        int status = one_card(card, query.count, (TuU32)slot);

        if (status)
            return status >= (int)U37_DIAG_BASE ? status : 10 + status;
    }
    return 0;
}
```

`DEVICE_QUERY` 决定循环上界，只有一卡与六卡拓扑被接受。`slot` 让两真实 Task 的输入不同，`one_card` 对每张卡重复数据链并核对 32 个结果与主机尾部哨兵。跨卡切换和旧 handle 的验证在下一段展开。

`one_card` 中的换卡片段直接检查目标 Primary 状态和 Resolve 结果。`SetDevice(card)` 也会选择该卡 Primary，因此随后用 `current(context)` 显式恢复常规 R。这里不把所选卡与当前 Context 混为同一字段；旧 P/E handle 的查询单独验证原对象归属。

```c
    U37_STATUS(card, 20U, tu_runtime_set_device(target), TU_UAPI_OK);
    U37_STATUS(card, 21U, primary_state(target, &target_state), TU_UAPI_OK);
    U37_MATCH(card, 22U, target_state.active && target_state.handle);
    U37_STATUS(card, 23U, tu_runtime_resolve(&resolved), TU_UAPI_OK);
    U37_MATCH(card, 24U, resolved.device == target &&
              resolved.context == target_state.handle &&
              resolved.resource_epoch == target_state.resource_epoch);
    U37_STATUS(card, 25U, tu_runtime_stream_query(p), TU_UAPI_OK);
    U37_STATUS(card, 26U, tu_runtime_event_query(e), TU_UAPI_OK);
    U37_STATUS(card, 27U, tu_runtime_set_device(card), TU_UAPI_OK);
    U37_STATUS(card, 28U, current(context), TU_UAPI_OK);
    U37_STATUS(card, 29U, tu_runtime_resolve(&resolved), TU_UAPI_OK);
    U37_MATCH(card, 30U, resolved.context == context &&
              resolved.device == card);
```

`target` 在单卡时为 `card`，六卡时为下一张实际卡。状态查询给出目标 Primary 的 handle 和资源代，Resolve 必须与它们逐项一致。P/E 查询成功说明换卡没有改写既有对象。恢复 R 后再次 Resolve，后续 H2D、Kernel 和 D2H 都在 R 所拥有的资源上执行。

三块 64 KiB BO 分别映射 GPUVA，三张用户页注册为 pinned host buffer；输出整页读回还检查结果之外的零值。另建 Context O 后验证跨 Context 拒绝，再恢复 R。清理先卸 Module、注销 Pin、销毁 Event/Stream，随后解除映射并释放 GPUVA/BO；备用 S 与已销毁 R 的栈边界由下方代码单独验证。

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

销毁 R 不会自动清除埋在当前栈中的 handle；弹出 S 后，两个 Create 必须因旧 R 返回 `STALE` 且保留输出哨兵。`SetDevice(card)` 随后恢复真实 Primary，销毁 S 并清空当前值，使下一张卡从空栈开始。

## 顺序与数值核验

`tests/units/u37.c` 以受信内核 fixture 建立 BO、GPUVA、Pin、Module、Stream 和 Event，再用现有底层函数提交跨引擎序列。初始查询要求 E/F 为 `NOT_READY` 且 Compute accepted 计数保持；一次 `tu_stream_progress` 后计数仍保持，说明 Kernel 等待 H2D 前缀。后续循环推进已有状态直到 Event 终止，以 Event 与 Engine 计数作为顺序证据。

完整当前源码：{download}`u37 固定程序 <../../examples/tutorial/tests/units/u37.c>`、{download}`Engine ABI <../../examples/tutorial/support/tu_engine_abi.h>`、{download}`Event 实现 <../../examples/tutorial/reference/kernel/event.c>`、{download}`Stream 实现 <../../examples/tutorial/reference/kernel/stream.c>`。以下完整辅助函数读取只读 MMIO trace 的序列戳，避免把撕裂的多字寄存器当作一次完成记录。它还核对 reset 代、引擎、终态与保留字，因此不会把别的引擎或旧代的 trace 当成 U37 结果。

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

    for (u32 attempt = 0; attempt < U37_LIMIT; ++attempt) {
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

固定程序通过另一受信 Task 的 handle 操作要求 `STALE`，并在用户程序前后记录每张卡 BO 空闲字节与设备 reset generation。它检查用户程序释放每张实际卡的资源、generation 保持，以及固定 fixture 清理后卡 0 空闲字节回到入口值。`TU U37 CHECK runtime=1 snapshot=1 copy-compute-copy=1 guards=1` 在这些检查完成后输出，外层还要求累计 `TU UNIT PASS unit=37`；`TU RUN PASS` 的 markers 数以当前 `stages.json` 的 assertions 列表为准。单卡与六卡运行各自保存对应日志和源码身份。

## 运行边界与下一步

U37 在 `stages.json` 中增加 `tests/units/u37.c`、`tests/user/u37.c` 和用户 ELF 所需的 `module_add.S`。固定核验覆盖单卡、六卡的累计通过标记及 H2D→RV32→D2H 数值链。

## 失败证据核对

用户程序失败时先看 Task slot 和 `one_card` 阶段码。创建错误核当前栈、Primary 资源代和输出哨兵；数据错误核目标卡、三张 Pin 页、三个 GPUVA 映射及 `module_add.S` 输入。这样可区分身份错误与数据链错误。

固定程序的 `queued-dependency` 或 `copy-before-kernel` 错误要核 Compute accepted 计数与 E/F Query，确认 Kernel 尚未越过 H2D。`compute-terminal` 错误要核同代 Compute trace 和 Event F；`copy-after-compute` 错误要核 Copy 开始时间与输出尾部哨兵。最终数值不能代替这些顺序证据。

两 Task 退出后逐卡核对 BO 空闲字节恢复且设备 reset generation 不变。受信 fixture 随后依次注销 Pin、解除 GPUVA、销毁 BO 和 Context，再核卡 0 的空闲字节回到入口值。失败时保留第一个阶段码，便于定位未归还的对象。

| 检查点 | 必须观察的证据 | 排除的误判 |
|---|---|---|
| E/F 首次查询 | `NOT_READY` | 把提交当作完成 |
| 首次推进 | Compute accepted 不变 | Kernel 越过 H2D |
| F 完成 | 同代 Compute DONE 与新序号 | 复用旧 Kernel trace |
| D2H 完成 | Copy 开始不早于 Compute 结束 | 提前读输出 |
| 数值与尾部 | 32 个逐字结果及主机守卫 | 仅比较局部样本 |
| Task 退出 | 各卡空闲字节与设备代保持 | 遗漏资源或借 Reset 清场 |

表中时间只验证执行先后；它不表示吞吐率或硬件并行度。

[U17](../part-04-memory-coherence/18-memory-pools.md) 建立 Pool backing 与块身份，[U18](../part-04-memory-coherence/19-stream-ordered-free.md) 把 FREE 接入同一 Stream FIFO。本章验证两者与 Copy、Compute、Event 的协作；Event 不能代替票据、引用与 quiet 条件决定释放。

## Development 复现

`run` 先构建本章 development profile，再启动固定程序；以下两档分别覆盖单卡和六卡。

```bash
make -C examples/tutorial run UNIT=37 PROFILE=development DEVICES=1
make -C examples/tutorial run UNIT=37 PROFILE=development DEVICES=6
```

单卡检查本章的局部状态、数值与错误边界。六卡沿同一机制逐卡核对对象身份和完成结果。通过与否以本次构建和运行输出为准。

## 本章可重放的完整文件增量

本章仅增加跨引擎固定用户程序的 Task 选择接线。原 Pool/FREE 完整综合断言在此阶段一并到期，前面各章实现不得因这个终点被省略。

- {download}`kernel/task.c <../../examples/tutorial/chapter_sources/u37/kernel/task.c>`（替换）。
<!-- tu-source-file unit=37 path=kernel/task.c source=examples/tutorial/chapter_sources/u37/kernel/task.c mode=replace -->
