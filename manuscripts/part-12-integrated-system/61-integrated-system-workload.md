# 第61章：多任务系统集成与性能验证

配套程序：U60；运行时使用 `UNIT=60`。

[U59](60-qwen-end-to-end.md) 已将双输入生成接到正式模型正确性门禁；U60 让两个独立 Task 交织提交资源与命令。每个 Task 拥有自己的 Context、BO、两条 Stream、Event、Fast GEMV/residual、小 Graph、固定用户页与分段 Copy，先提交各自工作再等待。六卡拓扑把两个 Task 放在不同卡，单卡拓扑以两个 Context 隔离；一方追加排队工作后退出，由 owner cancellation 收口，另一方仍核对数值并成功，随后重置空闲卡再运行。当前累计标记数为 61。

```bash
make -C examples/tutorial build UNIT=60 PROFILE=development
make -C examples/tutorial run UNIT=60 PROFILE=reference DEVICES=1 TU_TRACE=0
make -C examples/tutorial run UNIT=60 PROFILE=reference DEVICES=6 TU_TRACE=0
make -C examples/tutorial run UNIT=60 PROFILE=reference DEVICES=1 TU_TRACE=1
make -C examples/tutorial run UNIT=60 PROFILE=reference DEVICES=6 TU_TRACE=1
```

U60 的 `TU_TRACE` 模式进入源码指纹。正确性门禁以 `diagnostic=1` 构建并运行正式 Qwen，Trace ON 时记录逐卡时间线，再由 exporter 检查无丢失、事件完整性及两类 Copy/Compute 重叠；这次门禁还要求 `cycle_records=0`、`cycle_dropped=0`。私有双 Task 程序验证资源与取消，正式模型提供独立 PASS。文末的性能入口使用 `diagnostic=0`、Trace/Cycle/interrupt trace 全关的独立新构建，按回归和挑战各一轮记录 tok/s。

正常吞吐的命令与单次结果见文末[正式 Qwen 性能运行](#正式-qwen-性能运行)。

## 一、两个 Task 的独立资源

### 1. 受限数据区

`examples/tutorial/tests/user/u60.c` 第 1–30 行：

```c
#include "transformer.h"
#include "tu_device_abi.h"

#define PAGE_BYTES 65536U
#define W_OFF 0U
#define X_OFF 64U
#define B_OFF 80U
#define Y_OFF 96U
#define R_OFF 112U
#define Z_OFF 128U

extern const unsigned char tu_user_gpu_transformer_bundle_start[];
extern const unsigned char tu_user_gpu_transformer_bundle_end[];

static const TuU32 gemv_image[4] = {TU_FAST_MAGIC, TU_FAST_VERSION,
                                    TU_FAST_GEMV, 0U};
static const TuU32 residual_image[4] = {TU_FAST_MAGIC, TU_FAST_VERSION,
                                        TU_FAST_RESIDUAL, 0U};
_Alignas(4096) static TuU32 source[PAGE_BYTES / 4U];
_Alignas(4096) static TuU32 result[PAGE_BYTES / 4U];

static void hdr(TuUapiHeader *h, TuU32 bytes)
{
    h->version = TU_UAPI_VERSION;
    h->size = bytes;
    h->reserved[0] = h->reserved[1] = 0;
}

static TuS64 call(TuU32 op, void *arg, TuU32 bytes)
{
```

输入和结果各占一页固定大小的用户内存，偏移常量限定可读写区域。两个 Task 各有页表与 BSS，不能借用对方指针。后续 Pin 和 Copy 都以这些边界为输入，越界应在提交或核对时暴露。

### 2. UAPI 忙状态

`examples/tutorial/tests/user/u60.c` 第 31–60 行：

```c
    for (TuU32 n = 0; n < 8192U; ++n) {
        TuS64 status = tu_gpu_request(op, arg, bytes);
        if (status != TU_UAPI_BUSY)
            return status;
        if (tu_user_yield() != TU_UAPI_OK)
            return TU_UAPI_EXECUTION;
    }
    return TU_UAPI_TIMEOUT;
}

static TuS64 stream(TuU32 op, TuU64 handle)
{
    TuStreamHandle q = {0};
    hdr(&q.header, sizeof(q)); q.stream = handle;
    return call(op, &q, sizeof(q));
}

static TuS64 event(TuU32 op, TuU64 handle, TuU64 stream_handle)
{
    TuEventStreamOp q = {0};
    hdr(&q.header, sizeof(q)); q.event = handle; q.stream = stream_handle;
    return call(op, &q, sizeof(q));
}

static TuS64 module(TuU64 context, const TuU32 image[4], TuU32 bytes,
                    TuU64 *module_handle, TuU64 *function)
{
    TuModuleLoad q = {0};
    TuFunctionGet f = {0};
    hdr(&q.header, sizeof(q)); q.context = context;
```

UAPI 返回 Busy 时，调用方让出 CPU，让另一个 Task 有机会推进队列。重试次数有上限，超出即返回超时，而非永久占用调度器。其他状态直接交给上层处理，避免掩盖真实错误。

### 3. Module 与 Stream 封装

`examples/tutorial/tests/user/u60.c` 第 61–90 行：

```c
    q.image_uva = (TuU64)(unsigned long)image;
    q.image_bytes = 16U; q.param_bytes = bytes;
    if (call(TU_UAPI_MODULE_LOAD, &q, sizeof(q)) != TU_UAPI_OK)
        return TU_UAPI_EXECUTION;
    *module_handle = q.module;
    hdr(&f.header, sizeof(f)); f.module = q.module;
    f.name[0] = 'm'; f.name[1] = 'a'; f.name[2] = 'i'; f.name[3] = 'n';
    if (call(TU_UAPI_FUNCTION_GET, &f, sizeof(f)) != TU_UAPI_OK)
        return TU_UAPI_EXECUTION;
    *function = f.function;
    return TU_UAPI_OK;
}

static TuS64 launch(TuU64 context, TuU64 stream_handle, TuU64 function,
                    const TuU32 *params, TuU32 words)
{
    TuLaunchAsync q = {0};
    hdr(&q.header, sizeof(q)); q.context = context; q.stream = stream_handle;
    q.function = function; q.params_uva = (TuU64)(unsigned long)params;
    q.param_bytes = words * 4U; q.grid = 1U; q.block = 32U;
    return call(TU_UAPI_LAUNCH_ASYNC, &q, sizeof(q));
}

static TuS64 host_pin(void *page, TuU32 access, TuU64 *pin)
{
    TuHostRegister q = {0};
    hdr(&q.header, sizeof(q));
    q.user_va = (TuU64)(unsigned long)page;
    q.bytes = PAGE_BYTES; q.access = access;
    if (call(TU_UAPI_HOST_REGISTER, &q, sizeof(q)) != TU_UAPI_OK)
```

Module 装入受限 Fast 镜像后，只取得 GEMV 或 residual 函数句柄。Stream 与函数都由本 Task 的 Context 创建，后续提交必须保持同一归属。任一加载或查找失败，调用方不能继续用半初始化句柄。

### 4. 固定用户页

`examples/tutorial/tests/user/u60.c` 第 91–120 行：

```c
        return TU_UAPI_EXECUTION;
    *pin = q.pin;
    return TU_UAPI_OK;
}

static TuS64 copy(TuTransformer *session, TuU64 queue, TuU64 pin,
                  TuU32 direction)
{
    TuCopyAsync q = {0};
    hdr(&q.header, sizeof(q)); q.context = session->context;
    q.stream = queue; q.pin = pin; q.bo = session->bo;
    q.bytes = PAGE_BYTES; q.direction = direction;
    return call(TU_UAPI_COPY_ASYNC, &q, sizeof(q));
}

static TuS64 capture(TuTransformer *session, TuU64 queue, TuU64 function,
                     const TuU32 *params, TuU64 *graph, TuU64 *exec)
{
    TuGraphBegin begin = {0};
    TuGraphEnd end = {0};
    TuGraphInstantiate instance = {0};
    hdr(&begin.header, sizeof(begin));
    begin.context = session->context; begin.stream = queue;
    if (call(TU_UAPI_GRAPH_BEGIN, &begin, sizeof(begin)) != TU_UAPI_OK ||
        launch(session->context, queue, function, params, 4U) != TU_UAPI_OK)
        return TU_UAPI_EXECUTION;
    hdr(&end.header, sizeof(end)); end.stream = queue;
    if (call(TU_UAPI_GRAPH_END, &end, sizeof(end)) != TU_UAPI_OK)
        return TU_UAPI_EXECUTION;
    *graph = end.graph;
```

Pin 把用户页固定到异步 Copy 安静为止。host-staged 数据借这页跨源 D2H 与目标 H2D 阶段交接，两个方向完成后窗口回到 READY。传输期间页由 DMA 引用持有，目标设备再把字节写入自己的显存 BO。

### 5. Graph 捕获

`examples/tutorial/tests/user/u60.c` 第 121–150 行：

```c
    hdr(&instance.header, sizeof(instance)); instance.graph = *graph;
    if (call(TU_UAPI_GRAPH_INSTANTIATE, &instance,
             sizeof(instance)) != TU_UAPI_OK)
        return TU_UAPI_EXECUTION;
    *exec = instance.exec;
    return TU_UAPI_OK;
}

static TuS64 graph_launch(TuU64 exec, TuU64 queue)
{
    TuGraphLaunch q = {0};
    hdr(&q.header, sizeof(q)); q.exec = exec; q.stream = queue;
    return call(TU_UAPI_GRAPH_LAUNCH, &q, sizeof(q));
}

static TuS64 drop_graph(TuU32 op, TuU64 handle)
{
    if (op == TU_UAPI_GRAPH_DESTROY) {
        TuGraphHandle q = {0};
        hdr(&q.header, sizeof(q)); q.graph = handle;
        return call(op, &q, sizeof(q));
    }
    TuGraphExecDestroy q = {0};
    hdr(&q.header, sizeof(q)); q.exec = handle;
    return call(op, &q, sizeof(q));
}

static TuS64 unpin(TuU64 pin)
{
    TuHostUnregister q = {0};
```

Graph 捕获只收进一次 residual kernel，避免把整个任务队列隐式并入。捕获完成后再实例化为 Exec，提交时引用 Exec 句柄。捕获或实例化失败则不得发布可执行对象。

### 6. 对象销毁接口

`examples/tutorial/tests/user/u60.c` 第 151–180 行：

```c
    hdr(&q.header, sizeof(q)); q.pin = pin;
    return call(TU_UAPI_HOST_UNREGISTER, &q, sizeof(q));
}

static TuS64 unload(TuU64 module_handle)
{
    TuModuleUnload q = {0};
    hdr(&q.header, sizeof(q)); q.module = module_handle;
    return call(TU_UAPI_MODULE_UNLOAD, &q, sizeof(q));
}

int main(int slot)
{
    static const TuU32 numbers[8] = {0x3f800000U, 0x40000000U,
        0x40400000U, 0x40800000U, 0x40a00000U, 0x40c00000U,
        0x40e00000U, 0x41000000U};
    TuDeviceQuery devices = {0};
    TuTransformer session = {0};
    TuStreamCreate a = {0}, b = {0};
    TuEventCreate e = {0};
    TuEventHandle ed = {0};
    TuU64 gm = 0, gf = 0, rm = 0, rf = 0;
    TuU64 input_pin = 0, output_pin = 0, graph = 0, exec = 0;
    TuU32 card;
    TuU32 gemv[7] = {TU_TRANSFORMER_VA + W_OFF,
                     TU_TRANSFORMER_VA + X_OFF,
                     TU_TRANSFORMER_VA + B_OFF,
                     TU_TRANSFORMER_VA + Y_OFF, 4U, 4U, 1U};
    TuU32 add[4] = {TU_TRANSFORMER_VA + Y_OFF,
                    TU_TRANSFORMER_VA + R_OFF,
```

正常 Task 在读回结果后按自己的 handle 销毁 Graph、Pin 与 Module，并等待相关 Stream 的工作完成。槽零故意在追加排队工作后退出，无法再从用户态逐个调用销毁接口；内核退出路径必须取消尚未开始的队列项，为每项退还它取得的对象引用。已经启动的 Kernel 或 Copy 则要等本卡 Worker/DMA 静止，才能释放它们持有的 BO、Pin 和 Context。槽一保留自己的 Task 与设备身份，继续完成队列和数值比较，槽零退出不能全局清空槽一的资源。

## 二、队列、取消与新任务

### 7. 按槽选择卡

`examples/tutorial/tests/user/u60.c` 第 181–210 行：

```c
                    TU_TRANSFORMER_VA + Z_OFF, 4U};
    int phase = 1;
    hdr(&devices.header, sizeof(devices));
    if (call(TU_UAPI_DEVICE_QUERY, &devices, sizeof(devices)) != TU_UAPI_OK ||
        (devices.count != 1U && devices.count != 6U))
        return phase;
    card = devices.count == 6U ? (TuU32)slot : 0U;
    phase = 2;
    if (tu_transformer_open(&session, card,
                            tu_user_gpu_transformer_bundle_start,
                            (TuU32)(tu_user_gpu_transformer_bundle_end -
                                    tu_user_gpu_transformer_bundle_start)) !=
        TU_UAPI_OK)
        return phase;
    for (TuU32 i = 0; i < PAGE_BYTES / 4U; ++i) {
        source[i] = 0xa5a5a5a5U;
        result[i] = 0xb6b6b6b6U;
    }
    for (TuU32 row = 0; row < 4U; ++row) {
        for (TuU32 col = 0; col < 4U; ++col)
            source[W_OFF / 4U + row * 4U + col] =
                row == col ? 0x3f800000U : 0U;
        source[X_OFF / 4U + row] = numbers[row + (TuU32)slot];
        source[B_OFF / 4U + row] = 0x3f800000U;
        source[R_OFF / 4U + row] = 0x3f800000U;
    }
    phase = 3;
    if (module(session.context, gemv_image, 28U, &gm, &gf) != TU_UAPI_OK ||
        module(session.context, residual_image, 16U, &rm, &rf) != TU_UAPI_OK)
        return phase;
```

任务槽号决定设备选择：六卡运行时两个槽分属不同卡。单卡运行时它们共享设备，却仍拥有独立 Context。两种拓扑分别检查跨卡与同卡隔离，不能把设备号相同理解成对象共享。

### 8. 提交与等待

客体先提交异步工作，再等待相应完成条件，以便区分入队与实际退休；固定程序实现见 `examples/tutorial/tests/user/u60.c` 第 211–240 行：

```c
    hdr(&a.header, sizeof(a)); a.context = session.context;
    hdr(&b.header, sizeof(b)); b.context = session.context;
    hdr(&e.header, sizeof(e)); e.context = session.context;
    if (call(TU_UAPI_STREAM_CREATE, &a, sizeof(a)) != TU_UAPI_OK ||
        call(TU_UAPI_STREAM_CREATE, &b, sizeof(b)) != TU_UAPI_OK ||
        call(TU_UAPI_EVENT_CREATE, &e, sizeof(e)) != TU_UAPI_OK ||
        host_pin(source, TU_HOST_ACCESS_READ, &input_pin) != TU_UAPI_OK ||
        host_pin(result, TU_HOST_ACCESS_READ | TU_HOST_ACCESS_WRITE,
                 &output_pin) != TU_UAPI_OK ||
        capture(&session, b.stream, rf, add, &graph, &exec) != TU_UAPI_OK)
        return phase;
    phase = 4;
    if (copy(&session, a.stream, input_pin, TU_BO_COPY_H2D) != TU_UAPI_OK ||
        launch(session.context, a.stream, gf, gemv, 7U) != TU_UAPI_OK ||
        event(TU_UAPI_EVENT_RECORD, e.event, a.stream) != TU_UAPI_OK ||
        event(TU_UAPI_STREAM_WAIT_EVENT, e.event, b.stream) != TU_UAPI_OK ||
        launch(session.context, b.stream, rf, add, 4U) != TU_UAPI_OK ||
        graph_launch(exec, b.stream) != TU_UAPI_OK ||
        copy(&session, b.stream, output_pin, TU_BO_COPY_D2H) != TU_UAPI_OK)
        return phase;
    /* Both Tasks have submitted independent work before either waits. */
    if (tu_user_yield() != TU_UAPI_OK)
        return 5;
    if (slot == 0) {
        TuGraphLaunch q = {0};
        hdr(&q.header, sizeof(q)); q.exec = exec; q.stream = b.stream;
        /* Test-only atomic enqueue→exit: the normal scheduler owns the
         * queued cancellation, with no guessed worker delay. */
        (void)tu_gpu_request(TU_UAPI_GRAPH_LAUNCH_EXIT_TEST,
                             &q, sizeof(q));
```

每个 Task 先把 H2D、GEMV、Event、residual、Graph 和 D2H 按依赖提交到队列。提交间的显式 yield 允许另一 Task 交织进入调度，而等待放在队列建立之后。错误会使当前 Task 停止继续提交，避免把失败链当成完成链。

### 9. 退出与结果

`examples/tutorial/tests/user/u60.c` 第 241–263 行：

```c
        return 6;
    }
    phase = 7;
    if (stream(TU_UAPI_STREAM_SYNC, b.stream) != TU_UAPI_OK ||
        stream(TU_UAPI_STREAM_SYNC, a.stream) != TU_UAPI_OK)
        return phase;
    for (TuU32 i = 0; i < 4U; ++i) {
        if (result[Y_OFF / 4U + i] != numbers[i + (TuU32)slot + 1U] ||
            result[Z_OFF / 4U + i] != numbers[i + (TuU32)slot + 2U])
            return 8;
    }
    for (TuU32 i = (Z_OFF + 16U) / 4U; i < PAGE_BYTES / 4U; ++i)
        if (result[i] != 0xa5a5a5a5U)
            return 9;
    phase = 10;
    ed.event = e.event; hdr(&ed.header, sizeof(ed));
    if (drop_graph(TU_UAPI_GRAPH_EXEC_DESTROY, exec) != TU_UAPI_OK ||
        drop_graph(TU_UAPI_GRAPH_DESTROY, graph) != TU_UAPI_OK ||
        unpin(input_pin) != TU_UAPI_OK || unpin(output_pin) != TU_UAPI_OK ||
        call(TU_UAPI_EVENT_DESTROY, &ed, sizeof(ed)) != TU_UAPI_OK ||
        stream(TU_UAPI_STREAM_DESTROY, a.stream) != TU_UAPI_OK ||
        stream(TU_UAPI_STREAM_DESTROY, b.stream) != TU_UAPI_OK ||
        unload(gm) != TU_UAPI_OK || unload(rm) != TU_UAPI_OK ||
```

槽零在排队工作后直接进入 Task 退出；若最后调用反而返回，就以状态 6 报错。槽一继续等待自己的完成并比较结果与 poison 边界。错值、多写或意外返回都会变成非零退出，不能发布成功标记。

### 9.1 调用排队与退出

`examples/tutorial/reference/kernel/uapi.c` 第 148–163 行：

```c
#if TU_HAS_UNIT_60
    if (operation == TU_UAPI_GRAPH_LAUNCH_EXIT_TEST) {
        if (bytes != sizeof(launch) ||
            tu_copy_from_user(&task->user_table, &launch, address,
                              sizeof(launch)) != 0)
            return bytes == sizeof(launch) ? TU_UAPI_FAULT : TU_UAPI_INVALID;
        if (!tu_header_valid(&launch.header, sizeof(launch)))
            return TU_UAPI_INVALID;
        status = tu_graph_launch(task, launch.exec, launch.stream);
        if (status != TU_UAPI_OK)
            return status;
        /* The scheduler cancels this real queued Graph before progressing
         * another Stream; this test-only exit boundary avoids a timing race. */
        tu_task_exit(0);
    }
#endif
```

这个入口属于 U60 的固定 reference 测试。它先经原有 Graph 提交函数接受真实 Job，再在同一次系统调用中切回调度器。调度器对退出 Task 调用原有 `tu_stream_cancel_owner`，在下一次 Stream 进展前处理其排队后缀。单元随后读取实际的 Graph 取消计数；若没有增加，即使用户 Task 报零也不能通过。

### 10. 两轮运行与重置

`examples/tutorial/tests/units/u60.c` 第 1–33 行：

```c
#include "bo.h"
#include "task.h"
#include "stream.h"
#include "tu_contract.h"

#ifndef TU_TRACE
#define TU_TRACE 0
#endif

int tu_test_unit60(void)
{
    u64 cancelled_before = tu_stream_exit_cancel_graph_count();
    for (u32 card = 0; card < tu_device_count; ++card)
        if (tu_bo_rebase_idle_card(card)) {
            tu_puts("TU U60 DIAG initial-rebase card=");
            tu_print_dec(card);
            tu_puts("\n");
            return -1;
        }
    if (tu_run_user_unit(60U)) {
        tu_puts("TU U60 DIAG first-user\n");
        return -1;
    }
    if (tu_stream_exit_cancel_graph_count() <= cancelled_before) {
        tu_puts("TU U60 DIAG first-graph-cancel\n");
        return -1;
    }
    /* Both user Tasks have exited and the scheduler has made their owners
     * quiet. Reset only at this quiescent point, then prove fresh reuse. */
    for (u32 card = 0; card < tu_device_count; ++card)
        if (tu_ring_init(tu_bo_device_ring(card), &tu_devices[card],
                         TU_RING_OFFSET, TU_RING_ENTRIES) != 0) {
            tu_puts("TU U60 DIAG reset-rebase card=");
```

固定程序先完成两个 Task 的一轮交织，再对已安静的 Ring 重置并重做。第二轮检验旧 owner 的资源已经释放，且新对象能正常获取队列。若取消或清理遗漏，会以 Busy 或数值错误暴露。

### 11. 调度器退出处理

`examples/tutorial/reference/kernel/task.c` 第 630–659 行：

```c
                counted[slot] = true;
                ++*exited;
            }
        }
        for (u32 slot = 0; slot < TU_TASK_CAPACITY; ++slot) {
            TuTask *task = &tu_tasks[slot];

            if (task->state != TU_TASK_READY)
                continue;
            runnable = true;
            task->state = TU_TASK_RUNNING;
            tu_running = task;
            __switch((TaskContext *)&tu_scheduler_context,
                     (TaskContext *)&task->switch_context);
            tu_running = NULL;
            if (task->state == TU_TASK_EXITED) {
                if (tu_stream_cancel_owner(task) != TU_UAPI_OK ||
                    tu_gpu_vm_async_cancel_owner(task) != TU_UAPI_OK)
                    result = -1;
                if (task->exit_status) {
                    tu_puts("TU USER EXIT FAIL unit=");
                    tu_print_dec(unit);
                    tu_puts(" slot=");
                    tu_print_dec(slot);
                    tu_puts(" exit_status=");
                    tu_print_dec(task->exit_status);
                    tu_puts("\n");
                }
            }
        }
```

Task 退出时，真实调度器沿该 owner 取消 Stream 与 VM 工作。取消范围按所有者划定，不能直接清空全局队列。另一 Task 的已提交工作因此仍可完成。

### 12. 安静与计数

`examples/tutorial/reference/kernel/task.c` 第 660–689 行：

```c
        if (runnable || *exited == TU_TASK_CAPACITY)
            continue;
        u64 now = r_mtime();
        u64 wake = now + TIMER_TIMEBASE_HZ / 1000ULL;

        if (wake > deadline)
            wake = deadline;
        sbi_set_timer(wake);
        /* SIE stays clear across the check and WFI; local STIE/SEIE wake it. */
        ++tu_gpu_idle_wfi_count;
        __asm__ volatile("wfi" ::: "memory");
        w_sstatus(r_sstatus() | SSTATUS_SIE);
        __asm__ volatile("nop" ::: "memory");
        w_sstatus(r_sstatus() & ~SSTATUS_SIE);
    }
    sbi_set_timer(~0ULL);
    w_sie(previous_sie);
    return result;
}
#endif

int tu_run_user_unit(u32 unit)
{
    const u8 *start, *end;
    u32 exited = 0;
    u32 turns = 0;
    int result = 0;
    u64 saved_sie = r_sstatus() & SSTATUS_SIE;

    if (unit == 12U) {
```

调度器看到槽零请求退出后，先沿该 Task 的 owner 身份取消尚在队列中的工作，再等待已经接纳到设备的操作完成或被 reset 确认停止。随后 Stream、Event、Graph、Pin 和 BO 各自退还持有的引用，页表与用户页才可归还；退出计数在这条清理链成功后增加。槽一在等待期间仍可运行自己的 Stream，并最终核对输出。若只在退出请求出现时就增加计数，测试可能在旧 DMA 仍引用物理页时误报成功。

## 三、正式 Trace 记录

### 13. Trace 模式标记

`examples/tutorial/run.py` 第 50–79 行：

> **示意片段**：13. Trace 模式标记 的阶段性片段；省略或改写了当前源码分支，以本节相邻正文说明为边界。

```python
    if stage_id == "45" and trace_mode(stage_id):
        cycle_directory = Path(tempfile.mkdtemp(
            prefix=f"cycle.devices{count}.", dir=work))
        environment["TU_CYCLE_DIR"] = str(cycle_directory)
    devices = []
    for ordinal in range(count):
        devices += ["-device", f"tu-device,addr={ordinal + 1}.0"]
    args = [str(qemu), "-M", "rscvos", "-m", "1G", "-smp", "1",
            "-bios", "none", "-drive",
            f"if=pflash,bus=0,unit=0,format=raw,file={firmware}",
            *devices, "-display", "none", "-serial", f"file:{serial}",
            "-serial", "null", "-serial", "null", "-monitor", "none",
            "-parallel", "none"]
    print("+", " ".join(args), flush=True)
    process = subprocess.Popen(args, env=environment)
    deadline = time.monotonic() + (420 if int(stage_id) >= 56 else 120)
    output = ""
    try:
        while time.monotonic() < deadline:
            output = serial.read_bytes().replace(b"\0", b"").replace(
                b"\r", b"").decode("utf-8", errors="replace")
            if re.search(r"^TU (?:STAGE FAIL stage=|UNIT FAIL unit=)|^panic:|^Stack overflow", output,
                         re.MULTILINE):
                raise RuntimeError("unit kernel reported failure")
            found = re.findall(r"^TU (?:STAGE PASS stage|UNIT PASS unit)=\d{2}$",
                               output, re.MULTILINE)
            if found == stage["assertions"] and cards_match(output, count):
                if stage_id == "58":
                    marker = ("TU U60 TRACE ON version=1 scope=production-gate"
                              if trace_mode(stage_id) else
```

U60 的 ON/OFF 标记首先与本次启动的 `TU_TRACE` 模式核对。私有程序只证明自身按该模式编译和运行，不导出生产时间线。正式 Trace 记录由随后启动的生产门禁提供。

### 14. 正式门禁顺序

`examples/tutorial/run.py` 第 80–109 行：

> **示意片段**：14. 正式门禁顺序 的阶段性片段；省略或改写了当前源码分支，以本节相邻正文说明为边界。

```python
                              "TU U60 TRACE OFF version=1")
                    if marker not in output:
                        raise RuntimeError("U60 Trace mode marker missing")
                process.terminate()
                try:
                    process.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()
                if stage.get("real_model_gate"):
                    if stage["real_model_gate"] != "tokens-hidden-kv":
                        raise RuntimeError("unknown mandatory real-model gate")
                    subprocess.run([sys.executable,
                                    str(Path(__file__).parent /
                                        "real_model_gate.py"),
                                    "--unit", stage_id,
                                    "--devices", str(count),
                                    "--trace", str(trace_mode(stage_id)),
                                    "--tutorial-source", work.name],
                                   check=True)
                if stage_id == "44":
                    marker = ("TU U46 TRACE ON version=1 records-per-card=5"
                              if trace_mode(stage_id) else
                              "TU U46 TRACE OFF version=1")
                    if marker not in output:
                        raise RuntimeError("U46 Trace mode marker missing")
                    if trace_mode(stage_id):
                        subprocess.run([sys.executable,
                                        str(Path(__file__).parent /
                                            "trace_fixture.py"), str(serial),
```

私有 QEMU 退出且累计标记完成后，外层才启动生产 QEMU。Trace 模式作为显式参数传入真实模型门禁，使两轮证据对应同一请求。前一阶段失败时不会继续生成貌似完整的生产结果。

### 15. 最终状态文本

`examples/tutorial/run.py` 第 145–174 行：

> **示意片段**：15. 最终状态文本 的阶段性片段；省略或改写了当前源码分支，以本节相邻正文说明为边界。

```python
            try:
                process.wait(timeout=5)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()


def run_implemented(profile):
    table, _ = stage_table()
    implemented = [item["id"] for item in table["units"]
                   if item["status"] == "implemented"]
    for stage_id in implemented:
        stage = next(item for item in table["units"] if item["id"] == stage_id)
        if profile == "development" and int(stage_id) >= 57:
            _, _, work, _ = build(stage_id, profile)
            print(f"TU BUILD-ONLY unit={stage_id} profile=development "
                  f"source={work.name}")
            continue
        for count in stage["device_counts"]:
            run(stage_id, profile, None if count == 0 else count)
    outcome = "RUN+BUILD-ONLY" if profile == "development" else "PASS"
    print(f"TU IMPLEMENTED {outcome} units={','.join(implemented)} "
          f"profile={profile}; units={pending_range(table)} pending")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--unit")
    parser.add_argument("--stage")
    parser.add_argument("--profile", default="development")
```

最终 `RUN PASS` 由累计程序与正式模型门禁共同控制。任一阶段失败都阻止该文本出现，避免只凭私有 Task 标记宣布系统收口。U59/U60 的 development 运行入口仍只报告 build-only。

### 16. 生产运行身份

`examples/tutorial/real_model_gate.py` 的早期诊断运行摘录：

> **示意片段**：说明 U60 生产运行将 Task 混合负载与正式模型证据绑定。

```python
                       RVOSGPGPU_RUN_LABEL=label,
                       RVOSGPGPU_TRACE=str(trace),
                       RVOSGPGPU_CYCLE_TRACE="0")
    log = directory / f"production-{card_count}.log"
    started = time.time_ns()
    invoke([str(ROOT / "rvosgpgpu.sh"), "run"], log, environment)
    serial_path = ROOT / "logs" / f"qwen-nihao-{label}.serial.log"
    if not serial_path.is_file() or serial_path.stat().st_mtime_ns < started:
        raise RuntimeError("production serial missing or predates this run")
    serial = serial_path.read_bytes().replace(b"\0", b"").replace(
        b"\r", b"").decode("utf-8", errors="replace")
    regression = tokens(serial, "QWEN CHAT TOKEN", "PASS", 8)
    challenge = tokens(serial, "QWEN CHALLENGE TOKEN", "GENERATED", 42)
    chat_start = re.findall(
        r"^QWEN CHAT START .* prompt=(\d+) generate=(\d+)$",
        serial, re.MULTILINE)
    challenge_start = re.findall(
        r"^QWEN CHALLENGE START .* prompt=(\d+) max_new=(\d+) "
        r"oracle=none$", serial, re.MULTILINE)
    chat_prefill = len(re.findall(r"^QWEN PREFILL pos=", serial,
                                  re.MULTILINE))
    challenge_prefill = len(re.findall(r"^QWEN CHALLENGE PREFILL pos=",
                                       serial, re.MULTILINE))
    steps = len(re.findall(r"^QWEN STEP pos=", serial, re.MULTILINE))
    unexpected = re.findall(r"^(?:.*(?: FAIL|ERROR:)|panic:).*$", serial,
                            re.MULTILINE)
    if regression != EXPECTED or challenge[-1] != 151645 or \
            chat_start != [("20", "8")] or \
            challenge_start != [("29", "48")] or \
            (chat_prefill, challenge_prefill, steps) != (20, 29, 97) or \
```

生产运行环境明确携带新标签、卡数和 `diagnostic=1`。门禁要求串口文件由本次启动生成，再核对本次源码指纹与模型数值记录。诊断模式输出正确性证据；独立性能入口以 `diagnostic=0` 取得正常 `QWEN PERF mode=...` 行。

### 17. 实际 Trace 输出

以下展示早期 Trace 检查摘录：

> **示意片段**：说明 Trace ON 运行导出事件流并核对丢失与不完整记录。

```python
            unexpected or \
            f"RVOSGPGPU_RUN_PASS devices={card_count} " not in log.read_text():
        raise RuntimeError("production runner or token contract failed")
    trace_evidence = None
    if trace:
        paths = re.findall(r"^GPU_TRACE_PATH=(.+)$", log.read_text(),
                           re.MULTILINE)
        if len(paths) != 1:
            raise RuntimeError("formal trace exporter did not return one path")
        trace_path = Path(paths[0])
        if (not trace_path.is_file() or
                trace_path.stat().st_mtime_ns < started):
            raise RuntimeError("formal trace export missing")
        capture = json.loads(trace_path.read_text())["metadata"]["gpgpu_capture"]
        if (capture["devices"] != list(range(card_count)) or
                capture["dropped"] or capture["errors"] or
                capture["incomplete"] or capture["cycle_dropped"] or
                capture["cycle_records"] or
                not capture["records"] or
                not capture["rv32_copy_overlap_count"] or
                not capture["host_fast_copy_overlap_count"]):
            raise RuntimeError("formal trace integrity or overlap failed")
        trace_evidence = {"path": str(trace_path),
                          "sha256": sha256(trace_path),
                          "capture": capture}
    return {"devices": card_count, "run_label": label,
            "serial": str(serial_path), "serial_sha256": sha256(serial_path),
            "runner_log": str(log), "runner_sha256": sha256(log),
            "regression_tokens": regression, "challenge_tokens": challenge,
            "prompt_tokens": {"regression": 20, "challenge": 29},
```

正式 runner 返回本次 exporter 生成的时间线路径。门禁核对设备集合、丢失、错误、事件完整性与两类 Copy/Compute 重叠。当前 U60 Trace ON 配置关闭 Cycle，故要求 `cycle_records` 与 `cycle_dropped` 都为零；Copy/Compute 的真实区间继续按 v1 记录验收。

### 18. 证据元数据

以下展示早期证据字段摘录：

> **示意片段**：说明证据元数据记录 Trace 计数、重叠、时钟与运行身份。

```python
            "prefill_records": {"regression": chat_prefill,
                                "challenge": challenge_prefill},
            "generated_tokens": {"regression": len(regression),
                                 "challenge": len(challenge)},
            "gpu_step_records": steps,
            "unexpected_error_lines": unexpected,
            "worker_config": {"fast_threads": 8, "warp_workers": 8,
                              "resident_warps_per_sm": 8,
                              "global_mem_latency_cycles": 32},
            "memory_lines": re.findall(r"^RVOSGPGPU_MEMORY .*$",
                                       log.read_text(), re.MULTILINE),
            "perf_lines": re.findall(r"^QWEN PERF .*$", serial, re.MULTILINE),
            "graph_lines": re.findall(r"^QWEN GRAPH .*$", serial, re.MULTILINE),
            "stage_lines": re.findall(r"^QWEN STAGE READY .*$", serial,
                                      re.MULTILINE),
            "trace": trace_evidence}


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--unit", choices=["57", "58"], required=True)
    parser.add_argument("--devices", type=int, choices=[1, 6], required=True)
    parser.add_argument("--trace", type=int, choices=[0, 1], required=True)
    parser.add_argument("--tutorial-source", required=True)
    args = parser.parse_args()
    fingerprint, source_count = source_fingerprint()
    OUTPUT.mkdir(parents=True, exist_ok=True)
    directory = Path(tempfile.mkdtemp(prefix=f"u{args.unit}-{fingerprint[:12]}-",
                                      dir=OUTPUT))
    metadata = {"unit": args.unit, "requested_devices": args.devices,
```

证据 JSON 保存 Trace 路径、哈希和解析后的捕获摘要。单卡与六卡的完整 token 序列仍须一致，回归的 hidden/KV 位也须逐项核对。Trace 完整并不替代这些模型数值条件。

## 四、指纹、导出与证据

### 19. 严格导出条件

`scripts/export-gpgpu-trace.py` 第 780–809 行：

```python
    options = parser.parse_args()
    try:
        records, summaries, cycles = load(options.inputs)
        result = export(records, summaries, cycles)
    except (OSError, ValueError) as error:
        print(f"ERROR: {error}", file=sys.stderr)
        return 1
    capture = result["metadata"]["gpgpu_capture"]
    if options.expect_devices is not None and \
            capture["devices"] != list(range(options.expect_devices)):
        print("ERROR: unexpected trace device count", file=sys.stderr)
        return 1
    if options.require_lossless and (capture["dropped"] or capture["errors"] or
                                     capture["cycle_dropped"]):
        print("ERROR: trace capture reported loss", file=sys.stderr)
        return 1
    if options.require_complete and capture["incomplete"]:
        print("ERROR: trace capture is incomplete", file=sys.stderr)
        return 1
    if (options.require_rv32_copy_overlap and
            not capture["rv32_copy_overlap_count"]):
        print("ERROR: trace has no concurrent RV32/Copy engine interval",
              file=sys.stderr)
        return 1
    if (options.require_host_fast_copy_overlap and
            not capture["host_fast_copy_overlap_count"]):
        print("ERROR: trace has no concurrent Host Fast/Copy engine interval",
              file=sys.stderr)
        return 1
    output = Path(options.output)
```

正式 exporter 在发布 JSON 前检查预期设备数、无丢失和完整事件配对。U60 还要求 RV32 Copy 与 Host Fast Copy 两种重叠都在真实记录中出现。输入不满足条件时命令失败，不会产生新的成功时间线。

### 20. 时间线文件发布

`scripts/export-gpgpu-trace.py` 第 810–839 行：

```python
    temporary = None
    try:
        with tempfile.NamedTemporaryFile("w", encoding="utf-8",
                                         dir=output.parent,
                                         prefix=output.name + ".tmp.",
                                         delete=False) as stream:
            temporary = Path(stream.name)
            json.dump(result, stream, separators=(",", ":"))
            stream.write("\n")
            stream.flush()
            os.fsync(stream.fileno())
        os.replace(temporary, output)
        if options.cycle_summary is not None:
            summary_path = options.cycle_summary
            with tempfile.NamedTemporaryFile(
                    "w", encoding="utf-8", dir=summary_path.parent,
                    prefix=summary_path.name + ".tmp.",
                    delete=False) as stream:
                temporary = Path(stream.name)
                json.dump(result["metadata"]["gpgpu_cycle_analysis"],
                          stream, separators=(",", ":"))
                stream.write("\n")
                stream.flush()
                os.fsync(stream.fileno())
            os.replace(temporary, summary_path)
    except OSError as error:
        if temporary is not None:
            temporary.unlink(missing_ok=True)
        print(f"ERROR: trace export failed: {error}", file=sys.stderr)
        return 1
```

导出器先写临时文件，所有检查通过后才原子替换目标时间线。这样半写入内容不会被后续步骤读取成成功 JSON。失败仍可保留源 NDJSON 供诊断，但不会发布新的完成文件。

### 21. 计数与重叠输出

`scripts/export-gpgpu-trace.py` 第 840–855 行：

```python
    print(f"GPU_TRACE_PASS devices={len(capture['devices'])} "
          f"dropped={capture['dropped']}")
    print(f"GPU_TRACE_SUMMARY records={capture['records']} "
          f"errors={capture['errors']} "
          f"incomplete={len(capture['incomplete'])} "
          f"cycle_records={capture['cycle_records']} "
          f"cycle_dropped={capture['cycle_dropped']}")
    if capture["cycle_records"]:
        kernels = result["metadata"]["gpgpu_cycle_analysis"]["kernels"]
        print(f"GPU_CYCLE_SUMMARY kernels={len(kernels)} "
              f"issues={sum(pc['issues'] for kernel in kernels for pc in kernel['pcs'])} "
              f"scoreboard_cycles={sum(worker['scoreboard_stall_cycles'] for kernel in kernels for worker in kernel['workers'])} "
              f"load_full_cycles={sum(worker['load_full_stall_cycles'] for kernel in kernels for worker in kernel['workers'])} "
              f"idle_cycles={sum(worker['idle_cycles'] for kernel in kernels for worker in kernel['workers'])}")
    if options.require_rv32_copy_overlap:
        print("GPU_TRACE_OVERLAP_PASS "
```

记录数和两类 Copy 重叠计数来自实际捕获，不能由脚本填入预期值。输出也报告 Cycle 计数；本次 U60 正式门禁要求它为零且没有丢失。Host Fast 不制造 RV32 Cycle 事件，U47 的 Cycle 探针属于另一种负载。

### 22. 生产 Trace 入口

`scripts/run-rvosgpgpu.sh` 第 355–375 行：

```bash
    "$DEVICE_COUNT"
if [ "$GPU_TRACE" = 1 ]; then
    kill -TERM "$qemu_pid"
    wait "$qemu_pid"
    trap - EXIT
    cycle_export_args=()
    if [ "$CYCLE_TRACE" = 1 ]; then
        cycle_export_args=(--cycle-summary "$GPU_TRACE_DIR/gpgpu-cycle-summary.json")
    fi
    "$ROOT/scripts/export-gpgpu-trace.py" \
        "$GPU_TRACE_DIR"/gpgpu-trace-device-*.ndjson \
        -o "$GPU_TRACE_DIR/gpgpu-trace.json" \
        --expect-devices "$DEVICE_COUNT" --require-lossless \
        --require-complete --require-rv32-copy-overlap \
        --require-host-fast-copy-overlap "${cycle_export_args[@]}"
    printf 'GPU_TRACE_PATH=%s\n' "$GPU_TRACE_DIR/gpgpu-trace.json"
    if [ "$CYCLE_TRACE" = 1 ]; then
        printf 'GPU_CYCLE_SUMMARY_PATH=%s\n' "$GPU_TRACE_DIR/gpgpu-cycle-summary.json"
    fi
fi
```

生产 QEMU 把每设备 NDJSON 交给正式 exporter 统一解析。脚本负责校验并发布时间线，不手工拼接成功记录。缺卡或记录不完整会在 exporter 门禁处失败。

### 23. 模式进入指纹

`examples/tutorial/build.py` 第 305–329 行：

> **示意片段**：23. 模式进入指纹 的阶段性片段；省略或改写了当前源码分支，以本节相邻正文说明为边界。

```python
                    ROOT / "shared/gpgpu_abi.h",
                    ROOT / "shared/gpgpu_trace.h",
                    *qemu_files(), *source_tree_files(OS / "include"),
                    *source_tree_files(RSCVOS / "opensbi-1.2")})
    return {str(path.relative_to(ROOT)): digest(path) for path in files}


def trace_mode(stage_id):
    value = os.environ.get("TU_TRACE", "0")
    if value not in ("0", "1"):
        raise SystemExit("TU_TRACE must be 0 or 1")
    return int(value) if stage_id in ("44", "45", "58") else 0


def work_path(stage_id, profile, inputs):
    encoded = json.dumps({"inputs": inputs, "trace_mode": trace_mode(stage_id)},
                         sort_keys=True, separators=(",", ":"))
    fingerprint = hashlib.sha256(encoded.encode()).hexdigest()[:16]
    return OUTPUT / profile / stage_id / fingerprint, fingerprint


def boot_components(work):
    boot = work / "boot"
    low = boot / "lowlevel"
    trusted = boot / "trusted"
```

`TU_TRACE` 对 U60 生效，并写入工作目录指纹。模式变化会生成不同的构建与日志身份，旧 OFF 镜像不能满足 ON 门禁。正式模型的 Trace 仍由外层独立开启和校验。

### 23.1 模式编译

`examples/tutorial/build.py` 第 674–682 行：

> **示意片段**：23.1 模式编译 的阶段性片段；省略或改写了当前源码分支，以本节相邻正文说明为边界。

```python
    objects.mkdir(parents=True, exist_ok=True)
    object_map = []
    kernel_flags = [*FLAGS, f"-DTU_STAGE={stage['device_level']}"]
    if stage["id"] in ("44", "45", "58"):
        kernel_flags.append(f"-DTU_TRACE={trace_mode(stage['id'])}")
    if stage.get("user_tests", []):
        kernel_flags += [f"-DTU_UNIT={int(stage['id'])}",
                         "-msmall-data-limit=0", "-mno-relax"]
    kernel_includes = [f"-I{OS / 'include'}", f"-I{HERE / 'support'}"]
```

指纹分离仍须落实到固件编译参数，否则 ON 目录可以装入 OFF 的模式行。这里把 U60 与早期 Trace 单元一起传入 `TU_TRACE`，让运行器检查到的标记来自真实编译模式。构建 provenance 同样记录这项参数，以便事后复核。正式生产模型的 Trace 开关仍由外层门禁单独传递，两种模式证据不会混用。

## 五、验收与外部参照

参考运行先要求私有 `TU U60 CHECK`、模式行和 `TU UNIT PASS unit=60`，再进入正式 Qwen 门禁并输出独立 `TU REAL MODEL PASS unit=60`；外层最后才是 `TU RUN PASS ... markers=61`。Trace ON 的 metadata 须满足 dropped=0、errors=0、incomplete=[]、两类引擎重叠非零，以及 `cycle_records=0`、`cycle_dropped=0`。Trace 文件来自正式生产负载；token 比较覆盖回归和挑战全序列，hidden/KV 位覆盖回归 27 个位置 × 24 层。

2026-10-08 源码输入指纹 `85a43aebd909f39f` 的 U60 Trace ON 六卡运行达到 `TU REAL MODEL PASS unit=60` 与 `TU RUN PASS ... markers=59`。正式六卡 exporter 记录 103484 条事件，dropped、errors、incomplete、cycle_records 和 cycle_dropped 均为零，RV32/Copy 与 Host Fast/Copy 重叠各有一对。服务器执行产物为 `build/tutorial-system/u58-reference-on-dev6-markerfix-j4.log` 和 `build/tutorial-system/real-model/u58-85a43aebd909-8_0v8loh/evidence.json`；Trace ON 使用诊断固件，不用于推算正常 tok/s。

[Linux kref](https://docs.kernel.org/core-api/kref.html) 与 [DMA API](https://docs.kernel.org/core-api/dma-api-howto.html) 分别提供异步引用和固定传输缓冲区的官方原则；本私有实现借鉴寿命边界，不等价于 Linux 内核 API。[Level Zero queues](https://oneapi-src.github.io/level-zero-spec/level-zero/latest/core/api/apis/command_queue.html) 说明队列、命令列表与 Fence 必须按上下文归属；这里的 Stream/Event 是私有合同。[Perfetto clock synchronization](https://perfetto.dev/docs/concepts/clock-sync) 提醒 host_ns、guest_tick、virtual_ns 与 gpu_cycle 不可直接混算。正式 exporter 保留时钟域标签，Host Fast 不会获得虚假的 RV32 周期数据。[Xe command submission](https://docs.kernel.org/gpu/xe/xe_cs.html) 则是显式 VM_BIND 与执行依赖分离的生产参照，不能拿本章小 Graph 当成 Xe 实现。

## 正式 Qwen 性能运行

`examples/tutorial` 已可运行与主仓相同的正式 Qwen2-0.5B-Instruct，并输出 prefill、decode 和端到端 tok/s。入口是 [Makefile 的 `qwen-perf` 目标](https://gitee.com/bravexyz/OSchina_OpenAtomic_VirtualGPGPU/blob/tutorial/gpgpu-os/examples/tutorial/Makefile#L18)，由 [real_model_gate.py](https://gitee.com/bravexyz/OSchina_OpenAtomic_VirtualGPGPU/blob/tutorial/gpgpu-os/examples/tutorial/real_model_gate.py) 的 `main()`、`run_case()` 和 `parse_performance()` 复用正式资产、构建与运行路径。它不编入 U59 的 H=8、vocab=8 私有 Transformer；两条命令分别只测所选拓扑。

需要直接运行完整正式构建与回归时，可在仓库根目录执行 `make -C examples/tutorial formal DEVICES=6`。

```bash
make -C examples/tutorial qwen-perf DEVICES=1
make -C examples/tutorial qwen-perf DEVICES=6
```

每次调用都新建服务器证据目录，重新生成正式 RVOS 固件和用户态 `tgpuqwen`，运行完整 regression 与 challenge。`DEVICES` 只接受 1 或 6，六卡命令不会暗中增加一轮单卡性能样本。资产、构建或验证失败时返回非零状态，也不会输出 `TU QWEN PERF PASS`；历史串口日志不能替代本次运行。

运行时它依次完成七项工作：

1. 校验 pinned 模型权重、sincos 与 tokenizer 资产，建立源码输入指纹和新证据目录。
2. 持有服务器操作锁，清除递归 Make 覆盖环境与旧固件选择，固定 `diagnostic=0`，关闭 Trace、Cycle Trace 和中断 Trace。
3. 调用主仓正式构建入口构建 QEMU，重新生成 RVOS 固件及 `tgpuqwen`，核对构建前后的输入指纹。
4. 只按所选设备数启动一次正式完整运行，让 regression 和 challenge 都经过 RVOS Runtime/UMD、KMD、QEMU PCI GPGPU 与 Host Fast。
5. 要求正式 runner PASS，并核对八个 regression token、四十二个 challenge token、EOS、prompt、prefill 与总步数。
6. 精确解析恰好两条非 SNAPSHOT 的 `QWEN PERF mode=regression/challenge execution=user` 和对应 Graph 记录，核对正时间、总时间、整数速率公式及 Worker 配置。
7. 保存资产、源码、二进制、串口及运行日志哈希和时钟口径，打印两行三位小数 tok/s、实际 tokenizer 文本及 `TU QWEN PERF PASS` 的证据路径。

回归的 prompt/generated/decode 步/总步数为 20/8/7/27，challenge 为 29/42/41/70。串口中的 `prefill_tps_milli`、`decode_tps_milli`、`e2e_tps_milli` 分别取整数 `prompt × 10^9 / prefill_us`、`(generated−1) × 10^9 / decode_us`、`generated × 10^9 / total_us`，且 `total_us=prefill_us+decode_us`；除以 1000 后才是表中的 tok/s。时间来自 RVOS 客体 `mtime` 换算的微秒，不是 Trace 的宿主 `host_ns` 或软件 Warp 的模型 cycle。U59/U60 reference 固定诊断固件，可能只有 `QWEN PERF SNAPSHOT`，不能从中读取正常吞吐。

2026-10-08 在 Ubuntu 24.04 WSL2 服务器上，以源码输入指纹 `85a43aebd909f39f` 对 Qwen2-0.5B-Instruct 的单卡和六卡各运行一次。`diagnostic`、Trace、Cycle Trace、中断 Trace 均为 0；每卡 Fast threads=8、Warp workers=8、resident warps=8、global memory latency=32 cycles，客体内存 1 GiB、8 Hart。表中的 prompt/generated 为输入和生成 token 数，三个 tok/s 速率均是上述配置的一次样本；稳定吞吐需同配置重复运行后统计。

| 设备 | 输入 | prompt/generated | prefill | decode | 端到端 |
|---:|---|---:|---:|---:|---:|
| 1 | regression | 20/8 | 15.859 | 15.815 | 4.695 |
| 1 | challenge | 29/42 | 15.776 | 15.733 | 9.450 |
| 6 | regression | 20/8 | 13.257 | 13.451 | 3.942 |
| 6 | challenge | 29/42 | 13.411 | 13.398 | 8.042 |

Graph 的 `nodes` 是每个输入完整推理过程累计的节点数，regression/challenge 分别为 5913/15330；`decode_graph_launches` 是各卡启动次数之和，单卡为 27/70，六卡为 162/420。并发请求数与单 token 节点数须用各自字段表达。服务器证据位于 `build/tutorial-system/real-model/perf-d1-85a43aebd909-z4ib72t1/evidence.json` 与 `build/tutorial-system/real-model/perf-d6-85a43aebd909-2zfom8d5/evidence.json`；文件保留原始性能字段、配置以及资产、源码、二进制、串口与运行日志哈希。这些 `build/` 路径属于服务器执行产物。

六卡对单个请求逐 token 顺序计算，每个 token 依次经过六个四层 Graph。相邻卡经 host-staged D2H/H2D 交接 hidden，末卡再把 token 回送首卡；该拓扑尚未调度多个请求的阶段流水。六张虚拟卡共享宿主 CPU 与 DDR，本次六卡单样本的四项 tok/s 均低于对应单卡样本。各计算、交接与回送环节的耗时占比需要另行分段测量。

### 与主仓的关系和入口差异

正式执行链是 `tgpuqwen → Runtime/UMD → RVOS KMD → QEMU PCI GPGPU → 六卡分片 Graph 与 Host Fast → token/文本`。tutorial 的 `qwen-perf` 调用主仓构建与运行路径，将资产检查、所选 1 或 6 卡的一次运行及证据收集合为入口；它校验串口 `QWEN PERF`、Graph/Worker 字段，并输出三位 tok/s。U59/U60 reference 的 `diagnostic=1` 验收 token、hidden/KV 与可选 Trace；性能入口用 `diagnostic=0`、Trace OFF 测量当次吞吐，不发布正确性 `TU RUN PASS`。

U01–U60 的设备、VM、队列、多卡、观测与推理链在本章的双 Task 取消和正式负载中完成收口；诊断正确性、Trace 完整性和性能测量分别使用自己的 PASS 与证据。本次记录是 QEMU 软件 GPGPU 与宿主 CPU 路径的单次样本，同配置跨运行分布需要另行采样。后续阶段 5 的多请求流水仍待实现，需要在现有 owner、generation、依赖与证据合同上增加并发请求调度。
