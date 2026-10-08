# U45：RV32 模型周期与固定单 CTA 的 Cycle Trace

[U44](44-timeline-tracing.md) 的 v1 时间线已给出 Copy、Ring 与 Fence 的外部完成顺序，U45 进一步记录 RV32 Kernel 内部 Worker、Warp、PC 和记分牌的真实状态转移。固定单 CTA 探针在解释器 issue、load 等待/完成及 Worker 退休处生成 v2 Cycle 行，仍交给正式 exporter 校验。v2 记录模型周期与捕获位置的 host_ns，不把两种时钟直接相减；[U46](../part-10-operators-model-assets/46-gemv-kernel.md) 再用受检数值算子消费这条执行路径。

本章涉及三个相互独立的时间概念：QEMU 主机纳秒、RVOS 客体 tick、RV32 模型周期。固定探针的 v2 行以 cycle_begin/cycle_end 保存本地模型周期，以 host_ns 标记采集时的主机位置；跨时钟差值无定义。v2 是主机文件格式，设备邮箱 ABI 保持原样。本章以固定地址、grid=1、block=32 接入私有设备的 Cycle 观测，生产设备另有 v1 时间线与更广的 v2 Cycle 范围。

| 采样对象 | 状态来源 | 本章用途 |
|---|---|---|
| Kernel 身份 | 命令 seqno、Reset generation、context | 将同次固定派发的事件归组 |
| PC 与指令 | SIMT 解释器实际取指 | 聚合固定 GPU blob 的模型指令热点 |
| wait 与 idle | 记分牌判定、模型周期跳转 | 解释软件 Warp 在本轮的等待或空闲 |
| load 起止 | scoreboard_issue/complete | 配对并计算模型周期延迟 |
| 文件终态 | Worker 结束后逐卡原子改名 | 核对已保存前缀和逐卡丢弃计数 |

## 1. 字段与边界

`reference/device/tu_cycle.h` 将单条事件、Kernel 捕获身份与 Worker/Warp 状态分开声明，写盘端和执行端共用这些字段。每个事件仍绑定原 dispatch seq、reset generation 和设备卡。字段不足或身份不匹配会被后续 exporter 拒绝。

```c
#ifndef TU_CYCLE_H
#define TU_CYCLE_H

#include <stdbool.h>
#include <stdint.h>
#include "../../../shared/gpgpu_abi.h"

#define TU_CYCLE_PROBE_CODE 0xb0000U
#define TU_CYCLE_DEFAULT_CAPACITY 4096U

typedef enum TuCycleEvent {
    TU_CYCLE_KERNEL_BEGIN,
    TU_CYCLE_KERNEL_END,
    TU_CYCLE_KERNEL_CANCEL,
    TU_CYCLE_WORKER_BEGIN,
    TU_CYCLE_WORKER_END,
    TU_CYCLE_RESIDENT,
    TU_CYCLE_RETIRE,
    TU_CYCLE_ISSUE,
    TU_CYCLE_LOAD_ISSUE,
    TU_CYCLE_LOAD_COMPLETE,
    TU_CYCLE_SCOREBOARD_WAIT,
    TU_CYCLE_LOAD_FULL_WAIT,
    TU_CYCLE_IDLE,
} TuCycleEvent;

typedef struct TuCycleRecord {
    TuCycleEvent event;
    uint32_t worker, warp, slot, pc, insn, mask;
    uint64_t begin, end, host_ns;
} TuCycleRecord;

typedef struct TuCycleCapture {
    TuCycleRecord *records;
    char *directory;
    uint32_t device_id, reset_generation, context_id;
    uint32_t capacity, count;
    uint64_t dropped, seqno, epoch;
    bool armed, closed, cancelled, flushed;
} TuCycleCapture;

TuCycleCapture *tu_cycle_create(uint32_t device_id);
void tu_cycle_destroy(TuCycleCapture *capture);
void tu_cycle_arm(TuCycleCapture *capture, const GPGPUCommand *command,
                  uint32_t reset_generation);
void tu_cycle_emit(TuCycleCapture *capture, TuCycleEvent event,
                   uint32_t worker, uint32_t warp, uint32_t pc,
                   uint32_t insn, uint32_t mask, uint64_t begin,
                   uint64_t end);
void tu_cycle_close(TuCycleCapture *capture, bool passed, uint64_t cycle);
bool tu_cycle_flush(TuCycleCapture *capture);

#endif
```

TuCycleRecord 保存一次实际转移的 Worker、Warp、PC、指令、活跃 lane 和模型周期区间。TuCycleCapture 保存设备与 Reset 身份、固定容量、保留条数及丢弃数，因此溢出时仍能解释已保存的前缀。probe 地址固定在 0xb0000，对应的单 CTA 形状进入 ARM。U45 累计设备配置两个 Worker；生产设备的八 Worker 与控制缓冲按自己的记录集合验收。

## 2. 创建与容量

`reference/device/tu_cycle.c` 从 QEMU 启动目录启用逐卡捕获，客体不提供主机路径。每张卡独立分配默认 4096 条的缓冲，受限容量用于溢出负例。没有目录时保持 Trace OFF，数值计算路径不变。

```c
#include "qemu/osdep.h"
#include "qemu/timer.h"
#include <glib/gstdio.h>
#include "tu_cycle.h"

static const char *const names[] = {
    "kernel_begin", "kernel_end", "kernel_cancel", "worker_begin",
    "worker_end", "resident", "retire", "issue", "load_issue",
    "load_complete", "scoreboard_wait", "load_full_wait", "idle",
};

TuCycleCapture *tu_cycle_create(uint32_t device_id)
{
    const char *directory = getenv("TU_CYCLE_DIR");
    const char *limit = getenv("TU_CYCLE_CAPACITY");
    char *end = NULL;
    unsigned long capacity = TU_CYCLE_DEFAULT_CAPACITY;
    TuCycleCapture *capture;

    if (!directory || !*directory)
        return NULL;
    if (limit) {
        errno = 0;
        capacity = strtoul(limit, &end, 10);
        if (errno || !*limit || *end || !capacity || capacity > 65536U)
            return NULL;
    }
    capture = g_new0(TuCycleCapture, 1);
    capture->records = g_new0(TuCycleRecord, capacity);
    capture->directory = g_strdup(directory);
    capture->capacity = capacity;
    capture->device_id = device_id;
    return capture;
}

void tu_cycle_destroy(TuCycleCapture *capture)
{
    if (!capture)
        return;
    g_free(capture->records);
    g_free(capture->directory);
    g_free(capture);
}

```

目录缺失时返回空指针，热路径因此只需一次空指针判断。容量解析拒绝零、非数字和超过 65536 的数值，避免无界分配。记录数组与目录归设备对象所有，退出时释放；容量单位是事件条数，模型执行时间由各记录的 cycle 字段及配置参数解释。

## 3. 实际事件写入

`reference/device/tu_cycle.c` 在 ARM 至 CLOSE 的窗口内接受执行点写入的事件。host_ns 来自 QEMU 主机时钟，模型周期由调用者提供并保留原单位。缓冲满后只增加 dropped，不覆盖已保留前缀。

```c
void tu_cycle_emit(TuCycleCapture *capture, TuCycleEvent event,
                   uint32_t worker, uint32_t warp, uint32_t pc,
                   uint32_t insn, uint32_t mask, uint64_t begin,
                   uint64_t end)
{
    if (!capture || !capture->armed || capture->closed)
        return;
    if (capture->count == capture->capacity) {
        ++capture->dropped;
        return;
    }
    capture->records[capture->count++] = (TuCycleRecord){
        .event = event, .worker = worker, .warp = warp, .slot = warp,
        .pc = pc, .insn = insn, .mask = mask, .begin = begin, .end = end,
        .host_ns = qemu_clock_get_ns(QEMU_CLOCK_REALTIME),
    };
}

void tu_cycle_arm(TuCycleCapture *capture, const GPGPUCommand *command,
                  uint32_t reset_generation)
{
    if (!capture || capture->armed || capture->closed ||
        command->kernel_addr != TU_CYCLE_PROBE_CODE ||
        command->grid_dim[0] != 1U || command->block_dim[0] != 32U)
        return;
    capture->reset_generation = reset_generation;
    capture->context_id = command->flags & 0xffU;
    capture->seqno = command->seqno;
    capture->epoch = command->seqno;
    capture->armed = true;
    tu_cycle_emit(capture, TU_CYCLE_KERNEL_BEGIN, 0, 0, 0, 0, 0, 0, 0);
}

void tu_cycle_close(TuCycleCapture *capture, bool passed, uint64_t cycle)
{
    if (!capture || !capture->armed || capture->closed)
        return;
    capture->cancelled = !passed;
    tu_cycle_emit(capture, passed ? TU_CYCLE_KERNEL_END :
                  TU_CYCLE_KERNEL_CANCEL, 0, 0, 0, 0, 0, cycle, cycle);
    capture->closed = true;
}

```

缓冲已满时只增加 dropped，先前记录原样保留，调度与指令执行不会被观测器改写。slot 在固定单 CTA 路径上与 Warp 序号对应，slot_generation 固定为这次驻留的一代；扩大到通用多 CTA 调度时必须重新定义分配与复用。ARM 同时绑定 reset_generation、context_id 和 seqno，exporter 用这些字段分组。CLOSE 只由生产者停止后的 Worker 路径调用，并写入 kernel_end 或 kernel_cancel。

## 4. 文件发布前半段

`reference/device/tu_cycle.c` 将 Worker 结果写成逐卡 NDJSON，数据行之后另写 summary。写盘发生在设备主循环收到 Worker 终态后，故不会把仍运行的 CTA 当作完整文件。正式 exporter 读取这些行，不读取私有结构体内存。

```c
bool tu_cycle_flush(TuCycleCapture *capture)
{
    g_autofree char *path = NULL;
    g_autofree char *temporary = NULL;
    FILE *output;
    int fd;
    bool failed = false;

    if (!capture || !capture->closed || capture->flushed)
        return true;
    if (g_mkdir_with_parents(capture->directory, 0755) != 0)
        return false;
    path = g_strdup_printf("%s/device-%u.ndjson", capture->directory,
                           capture->device_id);
    temporary = g_strdup_printf("%s.tmp.XXXXXX", path);
    fd = g_mkstemp(temporary);
    output = fd >= 0 ? fdopen(fd, "w") : NULL;
    if (!output) {
        if (fd >= 0)
            close(fd);
        return false;
    }
    for (uint32_t i = 0; i < capture->count; ++i) {
        const TuCycleRecord *r = &capture->records[i];

        if (fprintf(output,
            "{\"version\":2,\"record_type\":\"cycle\",\"event\":\"%s\","
            "\"device_id\":%u,\"reset_generation\":%u,"
            "\"context_id\":%u,\"dispatch_id\":%" PRIu64 ","
            "\"work_id\":%" PRIu64 ",\"seqno\":%" PRIu64 ","
            "\"node_index\":0,\"kernel_epoch\":%" PRIu64 ","
            "\"worker_id\":%u,\"warp_id\":%u,\"slot_id\":%u,"
            "\"slot_generation\":1,\"cycle_begin\":%" PRIu64 ","
            "\"cycle_end\":%" PRIu64 ",\"pc\":%u,\"insn\":%u,"
            "\"lane_mask\":%u,\"host_ns\":%" PRIu64 "}\n",
            names[r->event], capture->device_id,
            capture->reset_generation, capture->context_id,
            capture->seqno, capture->seqno, capture->seqno,
            capture->epoch, r->worker, r->warp, r->slot,
            r->begin, r->end, r->pc, r->insn, r->mask, r->host_ns) < 0) {
            failed = true;
            break;
```

目录创建和临时文件打开失败时返回失败，设备会打印发布错误。字段名与正式 v2 校验器逐个匹配，未观测的 node_index 使用零，dispatch_id、work_id 与 seqno 在固定探针里绑定同一提交身份。pc 与 insn 来源是解释器实际取指点，不由模型总 cycles 分摊。host_ns 只用于主机事件定位，不能和 cycle_begin 直接相减。

## 5. 文件终止与原子性

`reference/device/tu_cycle.c` 在全部数据行之后写 summary，随后 flush、fsync 并于同目录发布文件。这个顺序让解析器对记录数和 dropped 做一致性核对。原子发布只覆盖这一卡的文件，跨卡完整性由外层 exporter 再检查。

```c
        }
    }
    if (!failed && fprintf(output,
        "{\"summary\":true,\"device_id\":%u,\"records\":0,"
        "\"dropped\":0,\"errors\":0,\"cycle_records\":%u,"
        "\"cycle_dropped\":%" PRIu64 "}\n", capture->device_id,
        capture->count, capture->dropped) < 0)
        failed = true;
    if (fflush(output) != 0 || fsync(fileno(output)) != 0)
        failed = true;
    if (fclose(output) != 0)
        failed = true;
    if (failed || g_rename(temporary, path) != 0) {
        g_unlink(temporary);
        return false;
    }
    capture->armed = false;
    capture->flushed = true;
    return true;
}
```

成功改名后设置 flushed，后续无关 Kernel 的完成不会再次覆盖这次数据。失败时删除临时文件并报告错误；它不会制造一个看似完整的最终文件。六卡各有独立改名，不构成六文件事务，观察者必须用 expect-devices 再核对集合。cycle_dropped 非零时可以保存已采到的前缀，但 require-lossless 会明确拒绝。

## 6. Worker 取单 CTA

`reference/device/tu_worker.c` 的线程领取 CTA、计入 running 后才发出 worker_begin 与 resident。事件因此属于已真实开始的 Worker，而非候选队列项。它随后仍调用原 SIMT 解释器计算数值。

> **示意片段**：说明 Cycle 模型在 Worker 取得单 CTA 时固定 VM 快照与时钟参数。

```c
        snapshot = pool->vm_snapshot;
        vm = (TuVmRun) {
            .vram = pool->vram,
            .vram_size = pool->vram_size,
#if TU_STAGE >= 17
            .memory = pool->memory,
#endif
            .snapshot = &snapshot,
            .tlb = TU_STAGE >= 15 ? &pool->tlb[id] : NULL,
            .fault = &vm_fault,
            .counts = &vm_counts,
#if TU_STAGE >= 19
            .wait_opaque = &wait_context,
            .wait_fault = tu_worker_wait_fault,
#endif
        };
#endif
        generation = pool->dispatch_generation;
#if TU_STAGE >= 22
        if (pool->cycle && pool->cycle->armed && cta == 0) {
            tu_cycle_emit(pool->cycle, TU_CYCLE_WORKER_BEGIN,
                          id, 0, 0, 0, 0, 0, 0);
            tu_cycle_emit(pool->cycle, TU_CYCLE_RESIDENT,
                          id, 0, 0, 0, 0, 0, 0);
        }
#endif
        qemu_mutex_unlock(&pool->lock);

        passed = tu_simt_execute(pool->vram, pool->vram_size, &command,
                                 &stats, cta, &pool->work_generation,
                                 generation, &cancelled_inside
#if TU_STAGE >= 14
                                 , &vm
#endif
#if TU_STAGE >= 22
                                 , pool->cycle, id
#endif
                                 );

        qemu_mutex_lock(&pool->lock);
#if TU_STAGE >= 22
        if (pool->cycle && pool->cycle->armed && cta == 0) {
            tu_cycle_emit(pool->cycle, TU_CYCLE_RETIRE, id, 0, 0, 0,
                          0, stats.model_cycles, stats.model_cycles);
            tu_cycle_emit(pool->cycle, TU_CYCLE_WORKER_END, id, 0, 0, 0,
                          0, stats.model_cycles, stats.model_cycles);
            tu_cycle_close(pool->cycle, passed && !pool->reset_requested,
                           stats.model_cycles);
        }
```

Worker id 是池内线程下标。固定 grid=1 使 CTA 0 由 Worker 0 取得，因此当前捕获只有该 Worker 的采样数据。resident 表示模型 Warp 在 Worker 上进入解释器。执行参数中的 cycle 指针只传给已存在的状态转移，未启用时为零指针。

## 7. Worker 完成与收口

`reference/device/tu_worker.c` 在解释器返回后持池锁区分成功、故障和 Reset，再写 retire、worker_end、kernel_end。running 递减和设备完成回调发生在这些终态记录之后。旧代 Worker 不得在新代文件中发布成功。

```c
#endif
        --pool->running;
        if (passed && !pool->reset_requested && !pool->faulted &&
            generation == qatomic_read(&pool->work_generation)) {
            ++pool->cta_completions;
            tu_worker_merge(&pool->stats, &stats);
#if TU_STAGE >= 14
            pool->vm_counts.hits += vm_counts.hits;
            pool->vm_counts.misses += vm_counts.misses;
#endif
        } else if (pool->reset_requested) {
            if (pool->reset_eligible && cancelled_inside)
                pool->reset_cancel_observed = true;
        } else if (!pool->faulted &&
                   generation == qatomic_read(&pool->work_generation)) {
            /* A real instruction fault invalidates queued and running CTAs;
             * it never publishes the dispatch's success fence. */
            pool->faulted = true;
#if TU_STAGE >= 14
            if (vm_fault.valid && !pool->vm_fault.valid)
                pool->vm_fault = vm_fault;
            pool->vm_counts.hits += vm_counts.hits;
            pool->vm_counts.misses += vm_counts.misses;
#endif
            pool->next_cta[0] = pool->next_cta[1] =
                pool->command.grid_dim[0];
            qatomic_inc(&pool->work_generation);
        }
        if (pool->active && !pool->reset_requested && !pool->completed &&
            !pool->running && (pool->faulted || tu_worker_all_issued(pool))) {
#if TU_STAGE >= 17
            TuEngineTrace next = pool->trace;

            next.end_ns = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
            next.status = pool->faulted ? TU_ENGINE_TRACE_FAILED :
                                          TU_ENGINE_TRACE_DONE;
            tu_worker_trace_publish(pool, &next);
#endif
            pool->completed = true;
            qemu_bh_schedule(pool->done_bh);
        }
        qemu_cond_broadcast(&pool->quiet);
        qemu_mutex_unlock(&pool->lock);
    }
}

```

retire 与 worker_end 使用该 CTA 已累计的最后模型周期，不额外发明一个周期。Reset 已请求时选择 kernel_cancel，正常成功才选择 kernel_end。固定探针只有一个驻留 Warp，所以一对 resident/retire 可以严格配对；多 Warp 通用观测尚未接入这套私有简化路径。结果合并仍走既有统计与 Fence 完成逻辑，采样不改变它们的排序。

## 8. ARM 与派发身份

`reference/device/tu_worker.c` 在唤醒 Worker 前 ARM 固定单 CTA 探针，并绑定当前 reset generation 与命令 seq。只有代码地址和几何同时匹配才捕获。这样 kernel_begin 先于首个真实 issue，其他负载继续沿原计算路径。

```c
bool tu_worker_submit(TuWorkerPool *pool, const GPGPUCommand *command
#if TU_STAGE >= 14
                      , const TuVmSnapshot *snapshot
#endif
#if TU_STAGE >= 17
                      , uint32_t reset_generation, uint64_t engine_seq
#endif
                      )
{
    bool accepted = false;

    qemu_mutex_lock(&pool->lock);
    if (!pool->active && command &&
#if TU_STAGE >= 14
        snapshot &&
#endif
        command->grid_dim[0] >= 1U &&
        command->grid_dim[0] <= 16U) {
        pool->command = *command;
#if TU_STAGE >= 17
        TuEngineTrace next = {.reset_generation = reset_generation,
                              .engine = TU_ENGINE_COMPUTE,
                              .engine_seq = engine_seq,
                              .global_seq = command->seqno,
                              .status = TU_ENGINE_TRACE_INVALID};

        tu_worker_trace_publish(pool, &next);
#endif
#if TU_STAGE >= 22
        tu_cycle_arm(pool->cycle, command, reset_generation);
#endif
#if TU_STAGE >= 14
        pool->vm_snapshot = *snapshot;
        memset(&pool->vm_fault, 0, sizeof(pool->vm_fault));
        memset(&pool->vm_counts, 0, sizeof(pool->vm_counts));
#endif
        pool->next_cta[0] = 0;
        pool->next_cta[1] = 1;
        pool->jobs_started[0] = pool->jobs_started[1] = 0;
        pool->cta_completions = 0;
        pool->running = 0;
        pool->faulted = false;
        pool->completed = false;
        pool->reset_requested = false;
        pool->reset_eligible = false;
        pool->reset_cancel_observed = false;
        memset(&pool->stats, 0, sizeof(pool->stats));
        pool->dispatch_generation = qatomic_read(&pool->work_generation);
#if TU_STAGE >= 19
        pool->reset_generation = reset_generation;
        pool->wait_fault = (TuWorkerWaitFault){0};
```

原有提交条件仍验证 active、snapshot、grid 范围，U45 不绕开这些边界。预先写的 kernel_begin 是已被接受命令的边界，而不是 Runtime API 开始时间。参数中 engine_seq 仍服务于 v1 引擎窗口；v2 使用 command seqno 作为此探针的分组身份。重复或其他 Kernel 不会重置已关闭捕获，避免把不同事务拼成一份文件。

## 9. 完成回调与 Reset

`reference/device/tu_worker.c` 只在 active、completed 且未请求 Reset 时提取结果。Reset 先阻止新 CTA、更新 work_generation，再等待运行线程退出。文件 flush 另由 Trace 收口执行，不能由 Reset 标志代替。

```c
bool tu_worker_take_result(TuWorkerPool *pool, bool *faulted,
                           TuSimtStats *stats
#if TU_STAGE >= 14
                           , TuVmFault *vm_fault, TuVmCounts *vm_counts
#endif
                           )
{
    bool ready = false;

    qemu_mutex_lock(&pool->lock);
    if (pool->active && pool->completed && !pool->reset_requested) {
        *faulted = pool->faulted;
        *stats = pool->stats;
#if TU_STAGE >= 14
        *vm_fault = pool->vm_fault;
        *vm_counts = pool->vm_counts;
#endif
        pool->active = false;
        pool->completed = false;
        ready = true;
    }
    qemu_mutex_unlock(&pool->lock);
    return ready;
}

void tu_worker_reset(TuWorkerPool *pool)
{
    qemu_mutex_lock(&pool->lock);
    if (pool->active) {
        pool->reset_requested = true;
        pool->reset_eligible = !pool->faulted;
        pool->next_cta[0] = pool->next_cta[1] =
            pool->command.grid_dim[0];
        qatomic_inc(&pool->work_generation);
        qemu_cond_broadcast(&pool->wake);
        while (pool->running)
            qemu_cond_wait(&pool->quiet, &pool->lock);
#if TU_STAGE >= 22
        /* A queued probe may never reach a worker; Reset closes its identity.
         * File publication is deferred until producers are stopped. */
        tu_cycle_close(pool->cycle, false, pool->stats.model_cycles);
#endif
        if (pool->reset_eligible && pool->reset_cancel_observed)
            ++pool->reset_aborted_dispatches;
        pool->active = false;
        pool->completed = false;
        pool->reset_requested = false;
    }
    pool->jobs_started[0] = pool->jobs_started[1] = 0;
```

take_result 让原有设备主循环持有稳定的 Worker 结果，随后写 NDJSON。取消中的解释器通过 generation 检查返回，Worker 写 kernel_cancel 终态。当前固定测试覆盖正常结束和格式负例；Reset 中途取消的发布时机需用独立注入场景验证。严格导出只接受具有完整配对与 summary 的文件。

## 10. 加载响应的真正时点

`reference/device/tu_simt.c` 每轮先比较 pending load 的 ready_cycle，再让 scoreboard 写回到期结果。U45 在真实写回前观察 load_complete，事件的 cycle 对应响应可用时点。未到期的依赖仍阻止当前 Warp issue。

```c
        if (qatomic_read(work_generation) != expected_generation) {
            *cancelled_inside = step != 0U;
            return false;
        }
#endif
#if TU_STAGE >= 7
        bool blocked_dependency[TU_WARPS] = {false};
        uint32_t next_ready_cycle = UINT32_MAX;

        /* Retire every response due at this model cycle before testing GPR
         * readiness. A response to x0 still counts but never changes x0. */
        for (uint32_t peer = 0; peer < warp_count; ++peer) {
#if TU_STAGE >= 22
            if (warps[peer].pending.valid &&
                warps[peer].pending.ready_cycle <= stats->model_cycles)
                tu_cycle_emit(cycle, TU_CYCLE_LOAD_COMPLETE, worker_id,
                              peer, pending_pc[peer], pending_insn[peer],
                              warps[peer].pending.mask,
                              stats->model_cycles, stats->model_cycles);
#endif
            tu_scoreboard_complete(&warps[peer].pending, warps[peer].regs,
                                   stats->model_cycles,
                                   &stats->load_completions);
            if (warps[peer].pending.valid &&
                warps[peer].pending.ready_cycle < next_ready_cycle)
                next_ready_cycle = warps[peer].pending.ready_cycle;
        }
#endif

        for (uint32_t attempt = 0; attempt < warp_count; ++attempt) {
            uint32_t candidate = (next_warp + attempt) % warp_count;
            uint32_t ready = warps[candidate].live_mask;
#if TU_STAGE >= 19
            if (warps[candidate].waiting_fault)
                continue;
#endif
#if TU_STAGE >= 6
            ready &= ~cta.arrived[candidate];
#endif
            if (!ready)
                continue;
#if TU_STAGE >= 7
            uint32_t candidate_pc, candidate_mask;
```

pending_pc 与 pending_insn 在该 load 发射时保存，完成记录才可回到同一 PC。x0 目标虽不改变架构寄存器，响应仍由记分牌完成函数计数，记录也保留这个事件。模型周期是单 Worker 解释器的局部计数，不是 QEMU host_ns。若将来加入多个并行 CTA，不能直接把它们的局部周期拼成全卡全序。

## 11. 记分牌阻塞归因

`reference/device/tu_simt.c` 译码候选 PC 后，用 scoreboard 判定 RAW/WAW、Load 容量及 drain。U45 在这些判定点记录等待原因和实际 PC。没有依赖的其它 Warp 仍可 issue，不能由最终计数倒填等待区间。

```c
            TuScoreboardBlock block = TU_SCOREBOARD_READY;
#if TU_STAGE >= 22
            uint32_t candidate_ins = 0;
#endif

            tu_issue_group(&warps[candidate], ready,
                           &candidate_pc, &candidate_mask);
            uint32_t candidate_physical;
#if TU_STAGE >= 14
            bool candidate_valid = tu_word_address(vm, candidate_pc,
                TU_VM_ACCESS_X, false, &candidate_physical);
#else
            bool candidate_valid = tu_word_in_vram(vram_size, candidate_pc);

            candidate_physical = candidate_pc;
#endif
            if (candidate_valid) {
#if TU_STAGE >= 22
                candidate_ins = tu_read_word(vram, candidate_physical
                                              TU_MEMORY_ARG);
#else
                uint32_t candidate_ins =
                    tu_read_word(vram, candidate_physical TU_MEMORY_ARG);
#endif
                TuInstructionUse use = tu_instruction_use(candidate_ins);

                block = tu_scoreboard_block(&warps[candidate].pending,
                                            candidate_mask, &use);
            }
            if (block == TU_SCOREBOARD_DEPENDENCY) {
                blocked_dependency[candidate] = true;
                ++stats->scoreboard_waits;
            }
#if TU_STAGE >= 22
            if (block == TU_SCOREBOARD_DEPENDENCY ||
                block == TU_SCOREBOARD_CAPACITY)
                tu_cycle_emit(cycle, block == TU_SCOREBOARD_DEPENDENCY ?
                              TU_CYCLE_SCOREBOARD_WAIT :
                              TU_CYCLE_LOAD_FULL_WAIT, worker_id,
                              candidate, candidate_pc, candidate_ins,
                              candidate_mask, stats->model_cycles,
                              stats->model_cycles + 1U);
#endif
            if (block == TU_SCOREBOARD_READY && selected == warp_count) {
                selected = candidate;
                ready_mask = ready;
            }
#else
```

这里的等待区间使用当前模型周期到下一周期，表示候选本轮未就绪；另一个 Warp 可能同时取得进展。多个 Warp 的等待量因此可能重叠，不能简单相加当作 Kernel 墙钟时长。candidate_insn 来自同一取指地址，既不使用最终 issues 计数，也不把 producer PC 错写成 consumer PC。无效候选取指不会被伪造为一个已经译码成功的阻塞。

## 12. 全局空转与下个响应

`reference/device/tu_simt.c` 在没有可运行 Warp 时寻找最近 pending ready_cycle，并把 idle 区间记录为实际周期跳跃。若仍有可运行者，就正常选择下一 Warp，不虚增 idle。事件起止周期保持同一模型时钟域。

```c
            {
                selected = candidate;
                ready_mask = ready;
                break;
            }
#endif
        }
        if (selected == warp_count) {
#if TU_STAGE >= 7
            if (next_ready_cycle != UINT32_MAX) {
#if TU_STAGE >= 22
                tu_cycle_emit(cycle, TU_CYCLE_IDLE, worker_id, 0,
                              0, 0, 0, stats->model_cycles,
                              next_ready_cycle);
#endif
                stats->model_cycles = next_ready_cycle;
                continue;
            }
#endif
#if TU_STAGE >= 19
            for (uint32_t peer = 0; peer < warp_count; ++peer) {
                TuVmFault parked;

                if (!warps[peer].waiting_fault)
                    continue;
                parked = warps[peer].parked_fault;
                if (!vm->wait_fault(vm->wait_opaque, &parked))
                    return false;
                for (uint32_t retry = 0; retry < warp_count; ++retry)
                    if (warps[retry].waiting_fault &&
                        warps[retry].parked_fault.context == parked.context &&
                        (warps[retry].parked_fault.va >> TU_VM_PAGE_SHIFT) ==
                            (parked.va >> TU_VM_PAGE_SHIFT))
                        warps[retry].waiting_fault = false;
                goto issue_done;
            }
#endif
            for (uint32_t peer = 0; peer < warp_count; ++peer) {
                if (warps[peer].live_mask)
                    return false;
            }
#if TU_STAGE >= 6
            if (tu_cta_has_waiters(&cta))
                return false;
#endif
            return true;
        }
        warp = &warps[selected];
        next_warp = (selected + 1U) % warp_count;
```

idle 的长度来自代码实际推进的模型周期，不是通过 host_ns 差值估计。一个已阻塞 Warp 的 scoreboard_wait 可以与同段 idle 重叠，所以 exporter 分别报告两类量。没有待完成响应却仍有活跃 lane 时，解释器报失败而不猜测一个等待结束点。这个分支也是严格完整性应关注的故障边界。

## 13. 取指、PC 和活跃 lane

`reference/device/tu_simt.c` 先按最小 PC 选活跃 lane 组，再翻译地址并读取指令字。issue 事件紧跟这次真实取指，身份包括 Warp、PC 和 insn。一次 Warp issue 不等于 32 个 lane 各执行一次独立命令。

```c
#if TU_STAGE >= 7
        for (uint32_t peer = 0; peer < warp_count; ++peer) {
            if (peer != selected && blocked_dependency[peer]) {
                ++stats->other_warp_progress;
                break;
            }
        }
        ++stats->model_cycles;
#endif
        for (uint32_t lane = 0; lane < TU_LANES; ++lane) {
            if ((ready_mask & (1U << lane)) && warp->pc[lane] < pc)
                pc = warp->pc[lane];
        }
        for (uint32_t lane = 0; lane < TU_LANES; ++lane) {
            if ((ready_mask & (1U << lane)) && warp->pc[lane] == pc)
                issue_mask |= 1U << lane;
        }
        uint32_t physical_pc;
#if TU_STAGE >= 14
        if (!tu_word_address(vm, pc, TU_VM_ACCESS_X, true, &physical_pc)) {
#if TU_STAGE >= 19
            if (tu_warp_park_fault(vm, warp))
                continue;
#endif
            return false;
        }
#else
        if (!tu_word_in_vram(vram_size, pc))
            return false;
        physical_pc = pc;
#endif
        ++step;
        stats->issues++;
        if (split_seen[selected] && issue_mask == UINT32_MAX)
            stats->full_mask_after_split++;
        ins = tu_read_word(vram, physical_pc TU_MEMORY_ARG);
#if TU_STAGE >= 22
        tu_cycle_emit(cycle, TU_CYCLE_ISSUE, worker_id, selected, pc,
                      ins, issue_mask, stats->model_cycles,
                      stats->model_cycles);
#endif
        opcode = ins & 0x7fU;
        rd = (ins >> 7) & 31U;
        funct3 = (ins >> 12) & 7U;
        rs1 = (ins >> 15) & 31U;
        rs2 = (ins >> 20) & 31U;
        funct7 = ins >> 25;
        next_pc = pc + 4U;

        if (ins == 0x00100073U) {
```

lane_mask 指出此 PC 实际参与的 lane，exporter 的 active_lanes 为 mask 位数之和。取指失败发生在 issue 之前时不产生命令记录，之后的架构错误可使已发 issue 属于失败 Kernel。pc 是固定 GPU blob 在 VRAM 中的地址，可用对应 RV32 反汇编定位指令；它与本章软件周期同属 QEMU 执行域。

## 14. 异步 load 的起点

`reference/device/tu_simt.c` 的 LW 路径逐 lane 做权限检查并准备返回值，再由 scoreboard_issue 建 pending 组。U45 在这次状态转移后写 load_issue 并保存 PC/insn。统一取指处的普通 issue 仍只计一次。

```c

            /* Check each lane before sampling its local value; only a fully
             * valid group publishes pending architectural load state. */
            for (uint32_t lane = 0; lane < TU_LANES; ++lane) {
#if TU_STAGE < 19
                uint32_t at;
#endif

                if (!(issue_mask & (1U << lane)))
                    continue;
#if TU_STAGE >= 19
                values[lane] = memory_value[lane];
#else
                at = warp->regs[lane][rs1] + imm;
                uint32_t physical;
#if TU_STAGE >= 14
                if (!tu_word_address(vm, at, TU_VM_ACCESS_R, true,
                                     &physical))
                    return false;
#else
                if (!tu_word_in_vram(vram_size, at))
                    return false;
                physical = at;
#endif
                values[lane] = tu_read_word(vram, physical TU_MEMORY_ARG);
#endif
            }
            tu_scoreboard_issue(&warp->pending, issue_mask, rd, values,
                                stats->model_cycles);
#if TU_STAGE >= 22
            pending_pc[selected] = pc;
            pending_insn[selected] = ins;
            tu_cycle_emit(cycle, TU_CYCLE_LOAD_ISSUE, worker_id,
                          selected, pc, ins, issue_mask,
                          stats->model_cycles, stats->model_cycles);
#endif
            for (uint32_t lane = 0; lane < TU_LANES; ++lane) {
                if (issue_mask & (1U << lane))
                    warp->pc[lane] = next_pc;
            }
            continue;
        }
```

load_issue 是对同一条 LW 的附加状态事件，不应计为第二条指令。scoreboard 保存 ready_cycle，后续 load_complete 与它用 Worker、slot generation、PC 配对。若访问在发射前失败，不能写出一个无对应响应的成功 load 起点。固定探针的数值验证会检查写回结果，避免只有 Trace 看似完整而计算错误。

## 15. 记分牌实现

`reference/device/tu_scoreboard.c` 每 Warp 只允许一组异步整数 LW，ready_cycle 由固定模型延迟得出。RAW、WAW、容量和 drain 分别阻止不同指令。Trace 等待类型必须来自这些实际阻塞条件，不能从最后数值倒推。

```c
#include "qemu/osdep.h"
#include "tu_scoreboard.h"

TuScoreboardBlock tu_scoreboard_block(const TuPendingLoad *pending,
                                     uint32_t issue_mask,
                                     const TuInstructionUse *use)
{
    if (!pending->valid)
        return TU_SCOREBOARD_READY;
    if ((pending->mask & issue_mask) && pending->rd &&
        ((use->reads_rs1 && use->rs1 == pending->rd) ||
         (use->reads_rs2 && use->rs2 == pending->rd) ||
         (use->writes_rd && use->rd == pending->rd)))
        return TU_SCOREBOARD_DEPENDENCY;
    if (use->starts_load)
        return TU_SCOREBOARD_CAPACITY;
    if (use->drains_load)
        return TU_SCOREBOARD_DRAIN;
    return TU_SCOREBOARD_READY;
}

bool tu_scoreboard_complete(TuPendingLoad *pending,
                            uint32_t regs[TU_SCOREBOARD_LANES]
                                         [TU_SCOREBOARD_REGS],
                            uint32_t cycle, uint32_t *responses)
{
    if (!pending->valid || pending->ready_cycle > cycle)
        return false;
    for (uint32_t lane = 0; lane < TU_SCOREBOARD_LANES; ++lane) {
        if (!(pending->mask & (1U << lane)))
            continue;
        if (pending->rd)
            regs[lane][pending->rd] = pending->values[lane];
        ++*responses;
    }
    pending->valid = false;
    return true;
}

void tu_scoreboard_issue(TuPendingLoad *pending, uint32_t issue_mask,
                         uint32_t rd, const uint32_t values[TU_SCOREBOARD_LANES],
                         uint32_t cycle)
{
    pending->valid = true;
    pending->mask = issue_mask;
    pending->rd = rd;
    pending->ready_cycle = cycle + TU_LOAD_LATENCY;
    memcpy(pending->values, values, sizeof(pending->values));
}
```

依赖判定检查 pending 的 lane mask 与目标寄存器，不能把所有未就绪状态都标成 RAW。完成函数在到期时对每个活跃 lane 写回并增加响应计数；x0 响应只计数不写寄存器。U45 的 wait 与 load 事件分别挂在调用此模块的前后边界，因此更容易核对事件是否由真实状态驱动。模型的固定延迟是解释器设定，不是 DRAM 或 PCIe 实测延迟。

## 16. 固定探针指令

`tests/gpu/cycle_probe.S` 以一个 CTA 的 32 lane 读取输入/输出地址，再按 lane id 访问同一输入并制造依赖。它用真实 LW/ADD/SW 写回值，最后 EBREAK 结束。固定数值与周期事件因此共享一份设备执行输入。

```asm
/* U45: one CTA / one Warp, with observed load and dependency transitions. */
    .option norvc
    .option norelax
    .section .text
    .globl _start
_start:
    lw      a1, 0(a0)
    lw      a2, 4(a0)
    csrrs   t0, mhartid, x0
    slli    t1, t0, 2
    add     a1, a1, t1
    add     a2, a2, t1
    lw      t2, 0(a1)
    addi    t3, t0, 7
    add     t4, t2, t3
    lw      t5, 0(a1)
    add     t6, t4, t5
    sw      t6, 0(a2)
    ebreak
```

这段程序让 issue、load_issue、load_complete 与 scoreboard_wait 都有确定触发条件。期望结果是 `2 × input[lane] + lane + 7`，由 D2H 数值逐项断言，Trace 条数用于核对事件路径。固定代码地址提供本探针的过滤键；生产观测用设备、命令与实际调度身份绑定。程序执行 RV32 Load/ALU 路径，Host Fast 的时序由其专用观测记录。

## 17. 客体固定测试前半

`tests/units/u45.c` 为每张卡准备 Ring、GPU blob 与一页 DMA bounce，上传前验证 `.text` 大小和对齐。U 态小程序先完成既有 Runtime 门禁，Cycle 探针随后以同一源码运行单卡或六卡。错误 blob 不进入设备提交。

```c
#include "tu_test_support.h"

#ifndef TU_TRACE
#define TU_TRACE 0
#endif

#define TU_U45_CODE 0xb0000U
#define TU_U45_ARGS 0xb1000U
#define TU_U45_INPUT 0xb2000U
#define TU_U45_OUTPUT 0xb3000U

extern const u8 tu_gpu_cycle_probe_start[];
extern const u8 tu_gpu_cycle_probe_end[];

static TuRing rings[TU_CARD_COUNT];
static u32 input[32], output[32];

#define TU_U45_STEP(number, expression) do { \
    phase = (number); \
    if ((expression) != 0) \
        goto done; \
} while (0)

int tu_test_unit45(void)
{
    DmaBuffer page = {0};
    u32 args[2] = {TU_U45_INPUT, TU_U45_OUTPUT};
    u64 bytes = tu_gpu_cycle_probe_end - tu_gpu_cycle_probe_start;
    u32 count = 0, phase = 0, failed_lane = 0;
    int result = -1;

    if (!bytes || bytes > TU_DMA_PAGE_BYTES || (bytes & 3U) ||
        (tu_device_count != 1U && tu_device_count != TU_CARD_COUNT))
        return -1;
    phase = 1;
    if (tu_run_user_unit(45U) != 0)
        goto done;
    phase = 2;
    if (dma_alloc_pages(0, &page) != 0)
        goto done;
    for (u32 card = 0; card < tu_device_count; ++card) {
        TuRing *ring = &rings[card];
        u64 seqno;

        ring->card = &tu_devices[card];
```

输入数组和输出数组为静态存储，不压小型 RVOS 内核栈。每卡生成不同数值，便于识别错误的跨卡数据。Trace OFF 与 ON 都执行完全相同的 GPU 指令和数值断言，只改变主机观测与串口模式标记。若前驱累计程序失败，U45 标记不会被打印。

## 18. 客体固定测试后半

`tests/units/u45.c` 上传程序、参数、输入和输出后，提交 grid=1、block=32 的 Kernel。Ring 等待真实完成才 D2H 回读并逐 lane 校验数值。资源沿 reset_all 既有路径回收，不靠 Trace 文件存在判断计算成功。

```c
        count = card + 1U;
        for (u32 lane = 0; lane < 32U; ++lane) {
            input[lane] = 45U + card * 100U + lane * 3U;
            output[lane] = 0xdeadbeefU;
        }
        TU_U45_STEP(3, tu_ring_init(ring, ring->card, TU_RING_OFFSET,
                                   TU_RING_ENTRIES));
        TU_U45_STEP(4, tu_dispatch_upload(ring, TU_U45_CODE,
                     tu_gpu_cycle_probe_start, (u32)bytes));
        TU_U45_STEP(5, tu_unit_copy(ring, &page, TU_U45_ARGS, args,
                                    sizeof(args), false));
        TU_U45_STEP(6, tu_unit_copy(ring, &page, TU_U45_INPUT, input,
                                    sizeof(input), false));
        TU_U45_STEP(7, tu_unit_copy(ring, &page, TU_U45_OUTPUT, output,
                                    sizeof(output), false));
        TU_U45_STEP(8, tu_dispatch_launch_geometry(ring, TU_U45_CODE,
                     TU_U45_ARGS, 1U, 32U, 0U, &seqno));
        TU_U45_STEP(9, tu_ring_wait(ring, seqno));
        TU_U45_STEP(10, tu_unit_copy(ring, &page, TU_U45_OUTPUT, output,
                                     sizeof(output), true));
        for (u32 lane = 0; lane < 32U; ++lane)
            if (output[lane] != 2U * input[lane] + lane + 7U) {
                phase = 11;
                failed_lane = lane;
                goto done;
            }
    }
#if TU_TRACE
    tu_puts("TU U45 CYCLE ON version=2 cards=");
#else
    tu_puts("TU U45 CYCLE OFF version=2 cards=");
#endif
    tu_print_dec(tu_device_count);
    tu_puts("\nTU U45 CHECK single-cta=1 lanes=32 numeric=1\n");
    result = 0;
done:
    if (result != 0) {
        tu_puts("TU U45 DIAG phase="); tu_print_dec(phase);
        tu_puts(" card="); tu_print_dec(count ? count - 1U : 0U);
        tu_puts(" lane="); tu_print_dec(failed_lane);
        tu_puts(" actual="); tu_print_hex(output[failed_lane]);
        tu_puts("\n");
    }
    return tu_unit_reset_all(rings, count, &page) == 0 ? result : -1;
}
```

完成 Fence 是客体数值路径的条件，设备完成回调随后发布 Cycle 文件。模式标记包含卡数与 v2 版本，使外层脚本可拒绝错配运行。Reset 在本次 Kernel 完成后发生；同一固定测试用逐 lane 公式验收 Trace ON/OFF 的数值结果。文件发布、Reset 与数值比较分别对应不同的完成边界。

## 19. 运行器门禁

`examples/tutorial/run.py` 只在 U45 Trace ON 时为 QEMU 建独立捕获目录。它先核累计 46 个客体标记和本轮退出状态，再调用 Cycle fixture。OFF 路径不创建 Cycle 文件，也不借旧 ON 目录补证。

> **示意片段**：说明运行器对 Cycle 日志设置截止时间并校验 PASS 字段。

```python
    args = [str(qemu), "-M", "rscvos", "-m", "1G", "-smp", "1",
            "-bios", "none", "-drive",
            f"if=pflash,bus=0,unit=0,format=raw,file={firmware}",
            *devices, "-display", "none", "-serial", f"file:{serial}",
            "-serial", "null", "-serial", "null", "-monitor", "none",
            "-parallel", "none"]
    print("+", " ".join(args), flush=True)
    process = subprocess.Popen(args, env=environment)
    deadline = time.monotonic() + 120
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
                if stage_id == "44":
                    marker = ("TU U44 TRACE ON version=1 records-per-card=5"
                              if trace_mode(stage_id) else
                              "TU U44 TRACE OFF version=1")
                    if marker not in output:
                        raise RuntimeError("U44 Trace mode marker missing")
                    if trace_mode(stage_id):
                        subprocess.run([sys.executable,
                                        str(Path(__file__).parent /
                                            "trace_fixture.py"), str(serial),
                                        str(work / f"trace.devices{count}"),
                                        "--check-negative"], check=True)
                if stage_id == "45":
                    marker = ("TU U45 CYCLE ON version=2 cards="
                              if trace_mode(stage_id) else
                              "TU U45 CYCLE OFF version=2 cards=") + str(count)
                    if marker not in output or \
                            "TU U45 CHECK single-cta=1 lanes=32 numeric=1" \
                            not in output:
                        raise RuntimeError("U45 Cycle mode or numeric marker missing")
                    if cycle_directory:
                        command = [sys.executable,
                                   str(Path(__file__).parent /
                                       "cycle_fixture.py"),
                                   str(cycle_directory), str(count)]
                        if environment.get("TU_CYCLE_EXPECT_OVERFLOW") == "1":
                            command.append("--expect-overflow")
                        subprocess.run(command, check=True)
                print(f"TU RUN PASS unit={stage_id} profile={profile} "
                      f"devices={count} markers={len(found)} "
                      f"serial={serial}")
```

目录放在服务端 build 输出下，不属于源文件或同步清单。OFF 模式不提供目录，设备不分配采样缓冲；ON 模式的能力仍受固定代码地址和单 CTA 形状限制。串口标记不能替代文件验收，文件验收也不能替代客体的数值断言。六卡时 expect-devices 必须与设备枚举数量相同。

## 20. 文件验证入口

`examples/tutorial/cycle_fixture.py` 读取 QEMU 实际产生的逐卡 NDJSON，先核文件、卡号和末尾 summary，再拒绝非 v2 行。通过输入检查后原样调用正式 `scripts/export-gpgpu-trace.py`。文件缺失或字段畸形直接失败，不生成成功摘要。

```python
#!/usr/bin/env python3
"""Validate live U45 Cycle records with the unchanged formal exporter."""

import argparse
import json
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
EXPORTER = ROOT / "scripts/export-gpgpu-trace.py"


def invoke(paths, output, *flags):
    return subprocess.run([sys.executable, str(EXPORTER),
                           *(str(path) for path in paths),
                           "-o", str(output), *flags],
                          capture_output=True, text=True)


def write_rows(path, rows):
    path.write_text("".join(json.dumps(row, separators=(",", ":")) + "\n"
                            for row in rows))


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("directory", type=Path)
    parser.add_argument("devices", type=int)
    parser.add_argument("--expect-overflow", action="store_true")
    args = parser.parse_args()
    files = [args.directory / f"device-{card}.ndjson"
             for card in range(args.devices)]
    if not all(path.is_file() for path in files):
        raise SystemExit("U45 live capture file missing")
    captures = []
    for card, path in enumerate(files):
        rows = [json.loads(line) for line in path.read_text().splitlines()]
        if not rows or rows[-1].get("summary") is not True or \
                rows[-1].get("device_id") != card:
            raise SystemExit("U45 capture has no matching terminal summary")
        if any(row.get("version") != 2 or row.get("device_id") != card
               for row in rows[:-1]):
            raise SystemExit("U45 capture contains foreign or non-v2 data")
        captures.append(rows)
    output = args.directory / "cycle.json"
```

这里没有把总 issues 倒推出 PC 事件，也没有修改正式 exporter。正式 exporter 的输入是这些设备生成的行，而非脚本临时编造的正常样本。正常路径同时请求设备数、lossless 与 complete 三个门禁。溢出路径故意让正式 exporter 失败，并要求存在真实的 `cycle_dropped`。

## 21. 事件与负例

`examples/tutorial/cycle_fixture.py` 在正式导出后核 summary 数量、dropped=0、errors=0 和 incomplete 为空。固定探针应出现的 Worker/Warp/PC 事件还逐类检查。两个故障输入由真实行改造，验证缺尾或畸形不能得到 PASS。

```python
    flags = ("--expect-devices", str(args.devices), "--require-lossless",
             "--require-complete")
    result = invoke(files, output, *flags,
                    "--cycle-summary", args.directory / "cycle-summary.json")
    if args.expect_overflow:
        if result.returncode == 0 or output.exists() or not any(
                rows[-1]["cycle_dropped"] for rows in captures):
            raise SystemExit("bounded capture did not reject overflow")
        print("TU CYCLE NEGATIVE PASS overflow rejected")
        return
    if result.returncode:
        raise SystemExit(result.stderr or result.stdout)
    if not all(rows[-1]["cycle_records"] == len(rows) - 1 and
               rows[-1]["cycle_dropped"] == 0 and
               rows[-1]["dropped"] == 0 and rows[-1]["errors"] == 0
               for rows in captures):
        raise SystemExit("U45 summary count or loss mismatch")
    events = [row["event"] for rows in captures for row in rows[:-1]]
    required = {"kernel_begin", "kernel_end", "worker_begin", "worker_end",
                "resident", "retire", "issue", "load_issue",
                "load_complete", "scoreboard_wait", "idle"}
    if not required <= set(events):
        raise SystemExit(f"U45 missing live transitions: {required-set(events)}")
    exported = json.loads(output.read_text())
    capture = exported["metadata"]["gpgpu_capture"]
    if capture["cycle_dropped"] or capture["incomplete"] or \
            capture["cycle_records"] != sum(len(rows)-1 for rows in captures):
        raise SystemExit("U45 formal exporter mismatch")
    first = captures[0]
    missing = first[:-2] + [{**first[-1],
                             "cycle_records": len(first) - 2}]
    for name, rows in (("missing-terminal", missing),
                       ("malformed", [{**first[0], "slot_id": 32}] +
                        first[1:])):
        bad = args.directory / f"negative-{name}.ndjson"
        rejected = args.directory / f"negative-{name}.json"
        write_rows(bad, rows)
        outcome = invoke([bad], rejected, "--require-lossless",
                         "--require-complete")
        if outcome.returncode == 0 or rejected.exists():
            raise SystemExit(f"strict exporter accepted {name}")
    print(result.stdout.strip())
    print(f"TU CYCLE FIXTURE PASS devices={args.devices} "
          f"records={capture['cycle_records']} dropped=0 "
          "errors=0 incomplete=0")
    print("TU CYCLE NEGATIVE PASS missing-terminal malformed rejected")


if __name__ == "__main__":
    main()
```

缺终态负例让 Kernel 配对失败，字段畸形负例把 slot_id 置到校验边界之外。两个负例都必须无成功 JSON 输出，不能只检查退出码。正常输出中的 cycle_analysis 由正式 exporter 汇总，验证脚本只校验其完整性与条数。未来增加事件时，应先找到真实状态转移，再扩充期望集合。

## 22. v2 格式严格性

`scripts/export-gpgpu-trace.py` 将共享 v1 时间线与 v2 Cycle 放在不同校验分支。v2 要求精确字段集合、非负整数、合法事件及正向区间。生产 Trace 与 U45 fixture 使用同一解析入口，但仍按各自记录类型校验。

```python
CYCLE_EVENTS = {
    "kernel_begin", "kernel_end", "kernel_cancel", "worker_begin",
    "worker_end", "resident", "retire", "issue", "load_issue",
    "load_complete", "scoreboard_wait", "load_full_wait", "idle",
    "fault_wait", "fault_resume", "fault_retry", "fault_abort", "drop",
}
CYCLE_FIELDS = {
    "version", "record_type", "event", "device_id", "reset_generation",
    "context_id", "dispatch_id", "work_id", "seqno", "node_index",
    "kernel_epoch", "worker_id", "warp_id", "slot_id", "slot_generation",
    "cycle_begin", "cycle_end", "pc", "insn", "lane_mask", "host_ns",
}
CYCLE_U32 = {
    "version", "device_id", "reset_generation", "context_id",
    "node_index", "worker_id", "warp_id", "slot_id", "pc", "insn",
    "lane_mask",
}


def unsigned(item: dict, field: str) -> bool:
    return type(item.get(field)) is int and item[field] >= 0


def validate_record(item: dict, location: str) -> str:
    if not isinstance(item, dict):
        raise ValueError(f"{location}: expected JSON object")
    if item.get("summary") is True:
        if set(item) != {"summary", "device_id", "records", "dropped", "errors"} \
                and set(item) != {"summary", "device_id", "records", "dropped", "errors", "cycle_records", "cycle_dropped"}:
            raise ValueError(f"{location}: invalid summary fields")
        if not all(unsigned(item, field) and item[field] <=
                   (0xffffffff if field == "device_id" else
                    0xffffffffffffffff)
                   for field in item if field != "summary"):
            raise ValueError(f"{location}: invalid summary integer")
        return "summary"
    if item.get("version") == 2:
        if set(item) != CYCLE_FIELDS or item.get("record_type") != "cycle" or \
                item.get("event") not in CYCLE_EVENTS or \
                not all(unsigned(item, field) for field in CYCLE_FIELDS -
                        {"record_type", "event"}) or \
                item["cycle_end"] < item["cycle_begin"] or \
                item["worker_id"] >= 9 or item["slot_id"] >= 32 or \
                any(item[field] > 0xffffffff for field in CYCLE_U32) or \
                any(item[field] > 0xffffffffffffffff for field in
                    CYCLE_FIELDS - CYCLE_U32 - {"record_type", "event"}):
            raise ValueError(f"{location}: invalid cycle trace record")
        return "cycle"
    if item.get("version") != 1:
        raise ValueError(f"{location}: unknown trace version")
    if set(item) != RECORD_FIELDS or item.get("stage") not in STAGES or \
```

record_type 必须为 cycle，version 必须为 2，slot_id 与 worker_id 有上限。U45 固定探针使用两 Worker，生产设备可配置八 Worker；两者分别按各自的配置校验。未提供字段或多出字段都会失败，避免版本漂移被静默吞掉。状态机不变量还由对应的完成与顺序断言检验。

## 23. 按身份聚合

`scripts/export-gpgpu-trace.py` 以 device、reset、context、dispatch、work、seq、node 和 epoch 组成捕获身份。Worker、Warp 与 PC 的计数分别在这一身份内聚合。这样不同卡或 Reset 后同名 PC 不会混成同一运行。

```python
def analyze_cycles(cycles: list[dict], incomplete: list[dict]) -> dict:
    grouped: dict[tuple[int, ...], list[dict]] = defaultdict(list)
    identity = ("device_id", "reset_generation", "context_id",
                "dispatch_id", "work_id", "seqno", "node_index",
                "kernel_epoch")
    for item in cycles:
        grouped[tuple(item[field] for field in identity)].append(item)
    kernels = []
    for key, records in sorted(grouped.items()):
        summary = dict(zip(identity, key))
        workers: dict[int, dict] = defaultdict(
            lambda: {"issues": 0, "active_lanes": 0,
                     "scoreboard_stall_cycles": 0,
                     "load_full_stall_cycles": 0, "idle_cycles": 0,
                     "resident_peak": 0, "model_cycles": 0})
        warps: dict[tuple[int, int, int], dict] = defaultdict(
            lambda: {"issues": 0, "active_lanes": 0})
        pcs: dict[int, dict] = defaultdict(
            lambda: {"issues": 0, "active_lanes": 0,
                     "compute_issues": 0, "memory_issues": 0,
                     "other_issues": 0,
                     "scoreboard_stall_cycles": 0,
                     "load_full_stall_cycles": 0})
        resident = defaultdict(int)
        pending_loads: dict[tuple[int, int, int, int], list[int]] = \
            defaultdict(list)
        pending_faults: dict[tuple[int, int, int], list[int]] = \
            defaultdict(list)
        load_latencies = []
        fault_host_ns = []
        kernel_begin = kernel_end = 0
        cancelled = False
        for item in records:
            event = item["event"]
            worker = item["worker_id"]
            clock = item["cycle_begin"]
            interval = item["cycle_end"] - clock
            if event == "kernel_begin":
                kernel_begin += 1
            elif event == "kernel_end":
                kernel_end += 1
                summary["model_cycles"] = clock
            elif event == "kernel_cancel":
                cancelled = True
            elif event == "worker_end":
                workers[worker]["model_cycles"] = clock
            elif event == "issue":
                lanes = item["lane_mask"].bit_count()
                workers[worker]["issues"] += 1
```

kernel_begin/end 与 worker_end 给出模型周期边界，issue 才增加指令与活跃 lane 计数。指令种类取实际 insn opcode，不靠最终统计寄存器猜测。相同 PC 的多次执行会聚合在一行，但原始事件仍保留在 cycleEvents 中。活跃 lane 比例按软件解释器的发射宽度计算。

## 24. 驻留与响应配对

`scripts/export-gpgpu-trace.py` 维护 resident Warp、pending load 与 fault 的活动集合。kernel_end 时集合未清空就报告 incomplete，不能用行数相符替代状态闭合。U45 的固定单 CTA 正常运行应使各集合归零。

```python
                fault_key = (worker, item["slot_id"],
                             item["slot_generation"])
                if pending_faults[fault_key]:
                    begin_ns = pending_faults[fault_key].pop(0)
                    if item["host_ns"] < begin_ns:
                        incomplete.append({**summary, "name": "Cycle fault",
                                           "reason": "host clock reversed"})
                    else:
                        fault_host_ns.append(item["host_ns"] - begin_ns)
                else:
                    incomplete.append({**summary, "name": "Cycle fault",
                                       "reason": "terminal without wait"})
        if kernel_begin and not (kernel_end or cancelled):
            incomplete.append({**summary, "name": "Cycle kernel",
                               "reason": "missing terminal"})
        if kernel_begin > 1 or kernel_end > 1:
            incomplete.append({**summary, "name": "Cycle kernel",
                               "reason": "duplicate begin or end"})
        if any(count for count in resident.values()) and not cancelled:
            incomplete.append({**summary, "name": "Cycle resident",
                               "reason": "resident not retired"})
        if any(queue for queue in pending_loads.values()) and not cancelled:
            incomplete.append({**summary, "name": "Cycle load",
                               "reason": "issue not completed"})
        if any(queue for queue in pending_faults.values()) and not cancelled:
            incomplete.append({**summary, "name": "Cycle fault",
                               "reason": "wait not resumed"})
        summary["cancelled"] = cancelled
        total_issues = sum(pc["issues"] for pc in pcs.values())
        total_lanes = sum(pc["active_lanes"] for pc in pcs.values())
        summary["issue_mix"] = {
            "issues": total_issues,
            "compute_issues": sum(pc["compute_issues"] for pc in pcs.values()),
            "memory_issues": sum(pc["memory_issues"] for pc in pcs.values()),
            "other_issues": sum(pc["other_issues"] for pc in pcs.values()),
            "active_lane_ratio": total_lanes / (32 * total_issues)
                                 if total_issues else 0,
        }
        summary["workers"] = [
            {"worker_id": worker, **values,
             "active_lane_ratio": values["active_lanes"] /
                                  (32 * values["issues"])
                                  if values["issues"] else 0}
            for worker, values in sorted(workers.items())]
        summary["warps"] = [
            {"worker_id": worker, "warp_id": warp,
             "slot_generation": generation, **values,
             "active_lane_ratio": values["active_lanes"] /
                                  (32 * values["issues"])
                                  if values["issues"] else 0}
            for (worker, warp, generation), values in sorted(warps.items())]
        summary["pcs"] = [
```

resident_peak 统计文件中可配对的模型 Warp 驻留事件。load latency 是同 Worker、slot、代和 PC 的模型周期差，跨时钟域换算须另有标定。取消路径使用明确的 kernel_cancel 终结未正常退休的队列项。严格模式核对本章声明的事件配对与状态规则，其他生命周期由对应门禁验收。

## 25. 导出门禁

`scripts/export-gpgpu-trace.py` 先加载所有逐卡文件，再建立 Chrome JSON 与 Cycle 聚合。只有 lossless、字段和状态完整性全部通过才发布成功文件。负例按同一顺序检查没有遗留成功输出。

```python
def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("inputs", nargs="+")
    parser.add_argument("-o", "--output", required=True)
    parser.add_argument("--expect-devices", type=int)
    parser.add_argument("--require-lossless", action="store_true")
    parser.add_argument("--require-complete", action="store_true")
    parser.add_argument("--require-rv32-copy-overlap", action="store_true")
    parser.add_argument("--require-host-fast-copy-overlap",
                        action="store_true")
    parser.add_argument("--cycle-summary", type=Path,
                        help="write per-kernel RV32 model-cycle analysis JSON")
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
    temporary = None
    try:
        with tempfile.NamedTemporaryFile("w", encoding="utf-8",
                                         dir=output.parent,
                                         prefix=output.name + ".tmp.",
                                         delete=False) as stream:
            temporary = Path(stream.name)
            json.dump(result, stream, separators=(",", ":"))
```

require-lossless 同时查看 v1 dropped/errors 与 v2 cycle_dropped。require-complete 检查 exporter 识别到的 incomplete 列表，包括固定探针的终态、驻留和 load 配对。输出是可由 Perfetto 导入的 Chrome JSON，不是 Perfetto 原生 `.pftrace`。正式 exporter 未被 U45 修改，两个章节因此共享同一严格解析合同。

## 26. 生产实现边界

`tgpgpuos/hw/gpgpu/gpgpu_trace.c` 是正式设备的 Trace 管理器，逐卡覆盖的记录范围比 U45 固定探针更广。U45 复用共享字段与 exporter，却不调用这段生产写盘路径。两者都要求在退出或显式收口时给文件明确终态。

```c
    g_autofree char *temporary = NULL;
    FILE *output;
    int fd;
    bool failed = false;
    uint64_t cycle_count = 0, cycle_dropped = 0;

    if (!trace->enabled || trace->flushed || !directory) {
        return;
    }
    if (g_mkdir_with_parents(directory, 0755) != 0) {
        trace->error = true;
        trace->errors++;
        return;
    }
    path = g_strdup_printf("%s/gpgpu-trace-device-%u.ndjson", directory,
                           trace->device_id);
    temporary = g_strdup_printf("%s.tmp.XXXXXX", path);
    fd = g_mkstemp(temporary);
    output = fd >= 0 ? fdopen(fd, "w") : NULL;
    if (!output) {
        if (fd >= 0) {
            close(fd);
            g_unlink(temporary);
        }
        trace->error = true;
        trace->errors++;
        return;
    }
    for (uint64_t index = 0; index < trace->count; index++) {
        const GPGPUTraceRecord *r = &trace->records[index];

        if (fprintf(output,
                "{\"version\":%u,\"stage\":%u,\"work_kind\":%u,"
                "\"status\":%d,\"device_id\":%u,\"context_id\":%u,"
                "\"stream_id\":%u,\"dispatch_id\":%" PRIu64 ","
                "\"seqno\":%" PRIu64 ",\"engine_id\":%u,"
                "\"reset_generation\":%u,\"task_id\":%" PRIu64 ","
                "\"work_id\":%" PRIu64 ",\"node_index\":%u,"
                "\"opcode\":%u,\"fault\":%u,\"migration\":%u,"
                "\"guest_tick\":%" PRIu64 ",\"host_ns\":%" PRIu64 ","
                "\"virtual_ns\":%" PRIu64 ",\"cycle_valid\":%u,"
                "\"gpu_cycle\":%" PRIu64 ",\"payload\":%" PRIu64 "}\n",
                r->version, r->stage, r->work_kind, (int32_t)r->status,
                r->device_id, r->context_id, r->stream_id, r->dispatch_id,
                r->seqno, r->engine_id, r->reset_generation,
                r->task_id, r->work_id,
                r->node_index, r->opcode, r->fault, r->migration,
                r->guest_tick, r->host_ns, r->virtual_ns, r->cycle_valid,
                r->gpu_cycle, r->payload) < 0) {
            failed = true;
```

正式设备对 v1 和 v2 记录分别计数，并把它们写入同一逐卡 NDJSON。U45 文件只有 v2 Cycle 行与 summary，因此 v1 records 为零是正确结果。两条实现都先写临时文件再改名，失败要显式记错。U45 固定探针与正式设备各按自己的 Worker 数、捕获过滤和记录集合验收。

## 复现与可解释范围

在唯一允许的服务端 Ubuntu-24.04 WSL2 执行环境中，先运行 `TU_TRACE=0 make -C examples/tutorial run UNIT=45 PROFILE=reference DEVICES=1`，再将 `TU_TRACE` 改为 1；六卡重复同一矩阵。每次都是从同一棵累计 reference 源构建，输出需出现 46 个顺序标记和逐 lane 数值校验。ON 路径还需看到 `GPU_TRACE_PASS`、`GPU_CYCLE_SUMMARY` 与 `TU CYCLE FIXTURE PASS`，其中 dropped、errors 与 incomplete 均为零。OFF 路径不创建 Cycle 目录，数值公式仍完全相同。

溢出实验可把 `TU_CYCLE_CAPACITY=8` 和 `TU_CYCLE_EXPECT_OVERFLOW=1` 同时提供给 U45 单卡 ON 运行。这个设置保留缓冲前缀并增加 cycle_dropped，正式 exporter 的 require-lossless 必须拒绝；它不能用于正常零损失验收。缺少 kernel_end 或字段畸形也由 `cycle_fixture.py` 的负例验证。若文件未生成，先查 QEMU 启动环境中的 TU_CYCLE_DIR、固定代码地址和单 CTA 形状；若数值失败，先查客体 Ring、DMA 与 GPU blob，而不是把 Trace 文件存在当成成功。

可打开 `cycle.json` 观察 Chrome JSON 时间线，也可读 `cycle-summary.json` 的 PC 与 Worker 聚合。[Perfetto 外部格式](https://perfetto.dev/docs/getting-started/other-formats)说明该格式的导入方式，[时钟同步](https://perfetto.dev/docs/concepts/clock-sync)要求显式的 clock snapshot。U45 将事件归因于 QEMU 软件 Warp、Worker 和命令身份，并分别保留模型周期与主机时间字段。两种时钟没有共同标定，分析时分别按各自单位比较。

[U46](../part-10-operators-model-assets/46-gemv-kernel.md) 使用同一 RV32 指令、DMA 与完成链执行受检形状的 GEMV。U45 的 Cycle 事件记录软件 Warp 的内部等待与执行归属；算子结果由 D2H 数值和错误边界独立验证。模型周期按本章解释器的计时规则使用。
