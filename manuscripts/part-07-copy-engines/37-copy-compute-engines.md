# 第37章：Copy与Compute双引擎实现

配套程序：U36；运行时使用 `UNIT=36`。

[U35](36-device-to-device-copy.md) 已在单卡 Copy Engine 上核对双端 GPUVA 和真实显存搬运；U36 把 Copy 与 Compute 分到两个私有 FIFO，同时共享四槽物理 Ring 和八项已接纳顺序窗口。每个引擎拥有自己的票据与完成序号，窗口负责防止跨队列工作越过必要的提交边界。真实 reduction RV32 程序与 Copy 输入共同提供数值和引擎推进证据，供 [U37](38-cross-engine-dependencies.md) 建立 Event 依赖。

## 私有票据与物理显存

本章的 Copy/Compute 命令和票据字段由 tutorial 私有 `tu_engine_abi.h` 定义，设备内存访问由 `tu_memory.h/.c` 实现。配套源码可核对：{download}`tu_engine_abi.h <../../examples/tutorial/support/tu_engine_abi.h>`、{download}`tu_memory.h <../../examples/tutorial/reference/device/tu_memory.h>`、{download}`tu_memory.c <../../examples/tutorial/reference/device/tu_memory.c>`。

| 设备私有字段 | 容量或含义 |
| --- | --- |
| `TU_ENGINE_COPY` / `TU_ENGINE_COMPUTE` | Copy=0，Compute=1；各自有 accepted/done 序号 |
| `TU_ENGINE_WINDOW_CAPACITY` | 8 项软件接纳窗口，共享四槽物理 Ring |
| `TU_ENGINE_TRACE_BYTES` | 每条 trace 为 64 字节，带代际、票据和起止时间 |
| `TU_REG_ENGINE_WINDOW_HIGH_WATER` | 本代实际同时接纳的最大项数 |
| `TU_REG_ENGINE_OVERLAP_COUNT` | 两引擎真实执行区间相交的次数 |

字段和 MMIO 偏移在 `support/tu_engine_abi.h` 中固定；本章直接使用该私有协议。高水位与重叠计数只从真实接纳和执行区间更新，并在 Reset 后归零。用户页不能写这些只读观测寄存器。

### 物理显存访问接口

```c
#ifndef TU_MEMORY_H
#define TU_MEMORY_H

#include <stdbool.h>
#include <stdint.h>
#include "qemu/thread.h"

#define TU_MEMORY_STRIPES 64U

typedef struct TuMemory {
    uint8_t *vram;
    uint64_t size;
    QemuMutex stripe[TU_MEMORY_STRIPES];
} TuMemory;

void tu_memory_init(TuMemory *memory, uint8_t *vram, uint64_t size);
void tu_memory_destroy(TuMemory *memory);
bool tu_memory_read(TuMemory *memory, uint64_t at, void *out, uint32_t bytes);
bool tu_memory_write(TuMemory *memory, uint64_t at, const void *source,
                     uint32_t bytes);
bool tu_memory_copy(TuMemory *memory, uint64_t source, uint64_t destination,
                    uint32_t bytes);
bool tu_memory_load32(TuMemory *memory, uint64_t at, uint32_t *value);
bool tu_memory_load64(TuMemory *memory, uint64_t at, uint64_t *value);
bool tu_memory_store32(TuMemory *memory, uint64_t at, uint32_t value);

#endif
```

物理显存助手把 load、store 和 Copy 统一到 stripe 保护下。其地址单位是设备 BAR2 物理偏移，不是用户 GPU VA。每次最多处理一段 4KiB 有界片段。

### 条带选择

```c
static void tu_memory_add(uint32_t stripes[4], uint32_t *count, uint64_t page)
{
    uint32_t stripe = (uint32_t)(page % TU_MEMORY_STRIPES);
    uint32_t place = 0;

    while (place < *count && stripes[place] < stripe)
        ++place;
    if (place < *count && stripes[place] == stripe)
        return;
    memmove(&stripes[place + 1], &stripes[place],
            (*count - place) * sizeof(stripes[0]));
    stripes[place] = stripe;
    ++*count;
}
```

每张实际物理 4KiB 页映射到一把 stripe 锁。插入时去重并保持升序，所以双端 Copy 最多锁四把且无锁序反转。锁粒度由真实物理页决定。

### 页条带布局

```c
static void tu_memory_pages(uint32_t stripes[4], uint32_t *count,
                            uint64_t at, uint32_t bytes)
{
    tu_memory_add(stripes, count, at >> 12);
    if ((at >> 12) != ((at + bytes - 1U) >> 12))
        tu_memory_add(stripes, count, (at + bytes - 1U) >> 12);
}
```

一个非对齐片段可能碰到两张物理页。该函数把首末两页的 stripe 都纳入集合。源和目标各调用一次即可覆盖 D2D 的四页上界。

### 顺序加锁

```c
static void tu_memory_lock(TuMemory *memory, const uint32_t stripes[4],
                           uint32_t count)
{
    for (uint32_t i = 0; i < count; ++i)
        qemu_mutex_lock(&memory->stripe[stripes[i]]);
}
```

取得锁严格按升序，避免两个方向相反的 D2D 形成环。锁内只做显存内存访问。PCI DMA 或 worker pool 锁不能在这里嵌套。

### 逆序解锁

```c
static void tu_memory_unlock(TuMemory *memory, const uint32_t stripes[4],
                             uint32_t count)
{
    while (count)
        qemu_mutex_unlock(&memory->stripe[stripes[--count]]);
}
```

释放锁按取得顺序的逆序进行。完成这一步后才允许重新进入 worker 汇总锁。它不修改 GPU 的模型 cycle 计数。

### 物理显存读取

```c
bool tu_memory_read(TuMemory *memory, uint64_t at, void *out, uint32_t bytes)
{
    uint32_t stripes[4], count = 0;

    if (!out || !tu_memory_span(memory, at, bytes))
        return false;
    tu_memory_pages(stripes, &count, at, bytes);
    tu_memory_lock(memory, stripes, count);
    memcpy(out, memory->vram + at, bytes);
    tu_memory_unlock(memory, stripes, count);
    return true;
}
```

读路径先验证物理 span，再锁住实际触及的页 stripe。拷到临时缓冲后立刻解锁。D2H 随后的 pci_dma_write 在锁外执行。

### 物理显存写入

```c
bool tu_memory_write(TuMemory *memory, uint64_t at, const void *source,
                     uint32_t bytes)
{
    uint32_t stripes[4], count = 0;

    if (!source || !tu_memory_span(memory, at, bytes))
        return false;
    tu_memory_pages(stripes, &count, at, bytes);
    tu_memory_lock(memory, stripes, count);
    memcpy(memory->vram + at, source, bytes);
    tu_memory_unlock(memory, stripes, count);
    return true;
}
```

写路径先确认输入缓冲与显存范围有效。真实显存写入处于 stripe 锁保护下。H2D 的 pci_dma_read 必须先在锁外完成。

### 物理显存复制

```c
bool tu_memory_copy(TuMemory *memory, uint64_t source, uint64_t destination,
                    uint32_t bytes)
{
    uint32_t stripes[4], count = 0;

    if (!tu_memory_span(memory, source, bytes) ||
        !tu_memory_span(memory, destination, bytes))
        return false;
    tu_memory_pages(stripes, &count, source, bytes);
    tu_memory_pages(stripes, &count, destination, bytes);
    tu_memory_lock(memory, stripes, count);
    memmove(memory->vram + destination, memory->vram + source, bytes);
    tu_memory_unlock(memory, stripes, count);
    return true;
}
```

D2D 同时收集源和目的的 stripe，再在一组排序锁内搬运。两个非对齐端点最多涉及四个物理页。该函数只处理已由 VM walker 校验的物理位置。

### 三十二位读取

```c
bool tu_memory_load32(TuMemory *memory, uint64_t at, uint32_t *value)
{
    uint8_t bytes[4];

    if (!value || !tu_memory_read(memory, at, bytes, sizeof(bytes)))
        return false;
    *value = (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8) |
             ((uint32_t)bytes[2] << 16) | ((uint32_t)bytes[3] << 24);
    return true;
}
```

SIMT 取指或普通 LW 可经这条 32 位 little-endian 读取。底层 read 完成后才组装字节。失败不返回未经验证的显存内容。

### 六十四位读取

```c
bool tu_memory_load64(TuMemory *memory, uint64_t at, uint64_t *value)
{
    uint8_t bytes[8];
    uint64_t result = 0;

    if (!value || !tu_memory_read(memory, at, bytes, sizeof(bytes)))
        return false;
    for (uint32_t i = 0; i < sizeof(bytes); ++i)
        result |= (uint64_t)bytes[i] << (i * 8U);
    *value = result;
    return true;
}
```

VM 页表项用 64 位 little-endian 读，经过相同的 stripe 保护。每次读取都以完整 8 字节为单位。它不把 PTE 的权限检查移到内存助手里。

### 三十二位写入

```c
bool tu_memory_store32(TuMemory *memory, uint64_t at, uint32_t value)
{
    uint8_t bytes[4] = {(uint8_t)value, (uint8_t)(value >> 8),
                        (uint8_t)(value >> 16), (uint8_t)(value >> 24)};

    return tu_memory_write(memory, at, bytes, sizeof(bytes));
}
```

SW 和 FSW 把 32 位值编码为四个 little-endian 字节。实际写入调用受锁保护的通用 write。地址合法性仍由先前设备与 VM 路径决定。

## Worker计算区间

完整当前源码：{download}`tu_worker.c <../../examples/tutorial/reference/device/tu_worker.c>`。

### 计算追踪发布

```c
static void tu_worker_trace_publish(TuWorkerPool *pool,
                                    const TuEngineTrace *next)
{
    uint64_t stamp = pool->trace.stamp;

    pool->trace.stamp = stamp + 1U;
    pool->trace.reset_generation = next->reset_generation;
    pool->trace.engine = TU_ENGINE_COMPUTE;
    pool->trace.engine_seq = next->engine_seq;
    pool->trace.global_seq = next->global_seq;
    pool->trace.begin_ns = next->begin_ns;
    pool->trace.end_ns = next->end_ns;
    pool->trace.status = next->status;
    memset(pool->trace.reserved, 0, sizeof(pool->trace.reserved));
    pool->trace.stamp = stamp + 2U;
}
```

Compute trace 更新在 worker pool 锁内完成，stamp 先奇后偶。读者须在前后取同一个偶数 stamp，并匹配代际与作业。单靠原子 stamp 包住无锁字段读写并不成立。

### 计算追踪读取

```c
void tu_worker_trace_read(TuWorkerPool *pool, TuEngineTrace *out)
{
    qemu_mutex_lock(&pool->lock);
    *out = pool->trace;
    qemu_mutex_unlock(&pool->lock);
}
```

设备 MMIO 读取 Compute 记录时通过同一 pool.lock 复制字段。这样不会与 worker 同时写普通 payload 字段而产生数据竞争。跨多个 MMIO 读仍需用户自己核前后 stamp。

### 计算追踪失效

```c
void tu_worker_trace_invalidate(TuWorkerPool *pool,
                                uint32_t reset_generation)
{
    TuEngineTrace next = {.reset_generation = reset_generation,
                          .engine = TU_ENGINE_COMPUTE,
                          .status = TU_ENGINE_TRACE_INVALID};

    qemu_mutex_lock(&pool->lock);
    tu_worker_trace_publish(pool, &next);
    qemu_mutex_unlock(&pool->lock);
}
```

Reset 失效记录也要更新 stamp，不能把它重置为可复用的零。旧 generation 的观察值因此不会伪装成新作业。该函数不承担 worker join。

### 工作线程执行（上段）

> **示意片段**：说明 Worker 出队后执行作业、写回结果并唤醒等待者。

```c
static void *tu_worker_thread(void *opaque)
{
    TuWorkerThread *worker = opaque;
    TuWorkerPool *pool = worker->pool;
    uint32_t id = worker->index;

    for (;;) {
        GPGPUCommand command;
        TuSimtStats stats = {0};
#if TU_STAGE >= 14
        TuVmSnapshot snapshot;
        TuVmFault vm_fault = {0};
        TuVmCounts vm_counts = {0};
        TuVmRun vm;
#endif
        uint32_t cta, generation;
        bool cancelled_inside = false, passed;

        qemu_mutex_lock(&pool->lock);
        while (!pool->stopping &&
               (!pool->active || pool->reset_requested || pool->faulted ||
                pool->next_cta[id] >= pool->command.grid_dim[0]))
            qemu_cond_wait(&pool->wake, &pool->lock);
        if (pool->stopping) {
            qemu_mutex_unlock(&pool->lock);
            return NULL;
        }
        cta = pool->next_cta[id];
        pool->next_cta[id] += TU_WORKER_COUNT;
        ++pool->jobs_started[id];
        ++pool->running;
#if TU_STAGE >= 17
        if (pool->trace.status != TU_ENGINE_TRACE_RUNNING) {
            TuEngineTrace next = pool->trace;

            next.begin_ns = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
            next.status = TU_ENGINE_TRACE_RUNNING;
            tu_worker_trace_publish(pool, &next);
        }
#endif
        command = pool->command;
#if TU_STAGE >= 14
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
        };
#endif
        generation = pool->dispatch_generation;
```

worker 先从 pool.lock 下取得已接受命令与 VM 快照，记录本代任务身份。计算期间要释放 pool.lock，SIMT 才能取得物理 stripe。第一段先准备本次执行状态，下一段完成真正的 CTA 运算。

### 工作线程执行（下段）

> **示意片段**：说明 Worker 出队释放池锁后执行命令，避免持锁覆盖计算期。

```c
        qemu_mutex_unlock(&pool->lock);

        passed = tu_simt_execute(pool->vram, pool->vram_size, &command,
                                 &stats, cta, &pool->work_generation,
                                 generation, &cancelled_inside
#if TU_STAGE >= 14
                                 , &vm
#endif
                                 );

        qemu_mutex_lock(&pool->lock);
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

真实 CTA 执行在 pool.lock 外进行，结果汇总才重新获取该锁。首个 worker 开始写 trace.begin，最后一个 worker 不再访问 VRAM 后才写 trace.end。完成状态通知 BQL，但 worker 不反向取得 BQL。

### 工作线程提交

> **示意片段**：说明 Worker 提交时绑定命令序号、卡身份与队列容量。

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
        pool->active = true;
        accepted = true;
        qemu_cond_broadcast(&pool->wake);
    }
    qemu_mutex_unlock(&pool->lock);
    return accepted;
}
```

提交只在 worker pool 空闲且 reset generation 允许时接受命令。命令、VM 快照、engine ordinal 和统计区一起初始化。拒绝不会制造一个假作业 trace。

Worker 的结果读取和 fault 汇总沿用 [U11](../part-02-simt-execution/12-worker-dispatch.md) 的受锁交付。Compute 私有 done 可以先到，但全局 `completed_seq` 仍只能按接纳窗口头部连续退休；因此高序号 Copy 不能越过较低 Compute 的失败。

## 设备接纳、退休与 Reset

完整当前源码：{download}`tu_device.c <../../examples/tutorial/reference/device/tu_device.c>`。

### 全局前缀退役

```c
static void tu_window_retire_prefix(TuDeviceState *card)
{
    while (card->window_used &&
           tu_window_at(card, card->window_first)->done &&
           !card->ring_faulted) {
        TuAcceptedCommand *first = tu_window_at(card, card->window_first);

        card->completed_seq = first->command.seqno;
        *first = (TuAcceptedCommand){0};
        ++card->window_first;
        --card->window_used;
    }
    tu_update_intx(card);
}
```

设备只连续退休 accepted-order 窗口头部的 done 记录。高序号 Copy 即使先完成，也不能直接覆盖较低 Compute 的全局 completed_seq。ORDERED barrier 因而仍可等待前缀真实退休。

### 接纳窗口推进（上段）

> **示意片段**：示意 Copy/Compute 窗口按容量与依赖状态接纳一个工作项。

```c
static bool tu_window_admit_one(TuDeviceState *card)
{
    GPGPUCommand command;
    TuVmSnapshot snapshot = {0};
    TuVmFault fault = {0};
    TuAcceptedCommand *entry;
    uint32_t engine;
    uint64_t at;
    bool ordered;

    if (card->window_used == TU_ENGINE_WINDOW_CAPACITY ||
        card->ring_head == card->ring_tail || !card->accepting)
        return false;
    if (card->window_used &&
        tu_window_at(card, card->window_first + card->window_used - 1U)
            ->ordered)
        return false;
    at = card->ring_base +
         (card->ring_head & (card->ring_size - 1U)) * GPGPU_CMD_SIZE;
    if (!tu_memory_read(&card->memory, at, &command, sizeof(command))) {
        tu_fault(card, GPGPU_ERR_RING_FAULT, 0);
        return false;
    }
    ordered = !!(command.flags & TU_CMD_FLAG_ORDERED);
    command.flags &= ~TU_CMD_FLAG_ORDERED;
    if (ordered && card->window_used)
        return false;
    if (command.version != GPGPU_CMD_VERSION ||
        (uint32_t)(command.seqno >> 32) != card->reset_generation ||
        command.seqno <= card->last_seq) {
        tu_fault(card, GPGPU_ERR_INVALID_CMD, command.seqno);
        return false;
    }
    if (command.opcode == GPGPU_CMD_DISPATCH) {
        if (command.flags &&
            (!(command.flags & GPGPU_CMD_FLAG_VM) ||
             (command.flags & ~(GPGPU_CMD_FLAG_VM | 0xffU)) ||
             (command.flags & 0xffU) >= TU_VM_MAX_CONTEXTS)) {
            tu_fault(card, GPGPU_ERR_INVALID_CMD, command.seqno);
            return false;
        }
        engine = TU_ENGINE_COMPUTE;
        if (!tu_vm_capture(card->vm_config, command.flags, TU_BAR2_SIZE,
                           &snapshot, &fault)) {
            card->vm_fault = fault;
```

物理 Ring 有 4 槽，软件窗口总量最多 8 条；满时不消费描述符。每次真实接纳后，设备以当前 `window_used` 更新只增不减的 `window_high_water`，因此测试可以在完成以后检查八项峰值，不必由 RVOS CPU 碰巧读到瞬时八项状态。接纳先核版本、flags、opcode、代际和 VM 快照；第九次提交仍需直接得到 BUSY，并逐项证明 Ring tail、Copy accepted、trace stamp 和调用者票据都没有改变。第一段只验证与捕获，下一段才发布窗口记录和 engine ordinal。

### 接纳窗口推进（下段）

> **示意片段**：说明共享窗口按 Copy/Compute 容量与依赖选择可接纳项。

```c
            tu_fault(card, GPGPU_ERR_KERNEL_FAULT | GPGPU_ERR_PAGE_FAULT,
                     command.seqno);
            return false;
        }
    } else if (command.opcode == GPGPU_CMD_DMA ||
               command.opcode == GPGPU_CMD_D2D) {
        engine = TU_ENGINE_COPY;
        if (command.opcode == GPGPU_CMD_DMA) {
            if (!tu_dma_shape_valid(card, &command)) {
                tu_fault(card, GPGPU_ERR_DMA_FAULT, command.seqno);
                return false;
            }
        } else {
            if (!tu_d2d_shape_valid(card, &command)) {
                tu_fault(card, GPGPU_ERR_INVALID_CMD, command.seqno);
                return false;
            }
            if (!tu_vm_capture(card->vm_config, command.flags, TU_BAR2_SIZE,
                               &snapshot, &fault)) {
                card->vm_fault = fault;
                tu_fault(card, GPGPU_ERR_DMA_FAULT | GPGPU_ERR_PAGE_FAULT,
                         command.seqno);
                return false;
            }
        }
    } else {
        tu_fault(card, GPGPU_ERR_INVALID_CMD, command.seqno);
        return false;
    }
    if (card->engine_accepted[engine] == UINT64_MAX) {
        tu_fault(card, GPGPU_ERR_INVALID_CMD, command.seqno);
        return false; /* An ordinal wrap must not alias an old trace. */
    }
    entry = tu_window_at(card, card->window_first + card->window_used);
    *entry = (TuAcceptedCommand){.command = command,
                                  .vm_snapshot = snapshot,
                                  .engine = engine,
                                  .engine_seq =
                                      card->engine_accepted[engine] + 1U,
                                  .ordered = ordered};
    ++card->engine_accepted[engine];
    ++card->window_used;
    ++card->ring_head;
    card->last_seq = command.seqno;
    return true;
}
```

接纳完成后一次复制命令与 VM 快照，并为 Copy 或 Compute 增加私有序号。Ring head 只有此时才推进；BUSY 不得改写 tail、trace 或引用。ORDERED 保留与此前全退休的屏障关系。

### 计算引擎启动

> **示意片段**：说明 Compute 开始前重置本次 SIMT 统计并固定执行状态。

```c
static void tu_window_start_compute(TuDeviceState *card)
{
    int32_t index = tu_window_next_engine(card, TU_ENGINE_COMPUTE);
    TuAcceptedCommand *entry;

    if (card->dispatch_inflight || index < 0 || card->ring_faulted)
        return;
    entry = &card->window[index];
    memset(&card->simt_stats, 0, sizeof(card->simt_stats));
    memset(&card->vm_counts, 0, sizeof(card->vm_counts));
    if (!tu_worker_submit(&card->workers, &entry->command,
                          &entry->vm_snapshot, card->reset_generation,
                          entry->engine_seq)) {
        tu_fault(card, GPGPU_ERR_KERNEL_FAULT, entry->command.seqno);
        return;
    }
    entry->started = true;
    card->active_index[TU_ENGINE_COMPUTE] = index;
    card->dispatch_inflight = true;
    card->inflight_seq = entry->command.seqno;
}
```

Compute 只从本引擎可运行 FIFO 取头项。worker pool 拒绝时保留 accepted 记录，不把 BUSY 当执行终态。成功才标记 Compute active 与当前 inflight seq。

### 复制引擎负载

> **示意片段**：说明 Copy 按方向与 opcode 选择载荷，并记录连续已写前缀。

```c
static void tu_window_run_copy(TuDeviceState *card)
{
    int32_t index = tu_window_next_engine(card, TU_ENGINE_COPY);
    TuAcceptedCommand *entry;
    TuEngineTrace trace;
    bool passed;

    if (card->copy_inflight || index < 0 || card->ring_faulted)
        return;
    entry = &card->window[index];
    entry->started = true;
    card->active_index[TU_ENGINE_COPY] = index;
    card->copy_inflight = true;
    trace = (TuEngineTrace){.reset_generation = card->reset_generation,
                            .engine = TU_ENGINE_COPY,
                            .engine_seq = entry->engine_seq,
                            .global_seq = entry->command.seqno,
                            .status = TU_ENGINE_TRACE_INVALID};
    tu_copy_trace_publish(card, &trace);
    passed = entry->command.opcode == GPGPU_CMD_DMA ?
             tu_dma_command(card, &entry->command) :
             tu_d2d_command(card, &entry->command, &entry->vm_snapshot);
    trace = card->copy_trace;
    if (trace.begin_ns)
        trace.end_ns = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    trace.status = passed ? TU_ENGINE_TRACE_DONE :
                            TU_ENGINE_TRACE_FAILED;
    tu_copy_trace_publish(card, &trace);
    card->copy_inflight = false;
    card->active_index[TU_ENGINE_COPY] = -1;
    entry->done = true;
    if (!passed) {
        tu_fault(card, entry->command.opcode == GPGPU_CMD_D2D ?
                 GPGPU_ERR_DMA_FAULT | GPGPU_ERR_PAGE_FAULT :
                 GPGPU_ERR_DMA_FAULT, entry->command.seqno);
        return;
    }
    card->engine_done[TU_ENGINE_COPY] = entry->engine_seq;
    card->irq_status |= GPGPU_IRQ_DMA_DONE;
    tu_window_retire_prefix(card);
}
```

Copy 在 BQL 上真实执行 DMA 或 D2D，记录 payload 操作的开始与结束。trace 区间包含短暂 stripe 取得开销，不包括入队等待。Compute 完成回调读取 worker 终态 trace，与同代较高全局序号的 Copy 终态 trace 比较 `compute.begin < copy.end`、`copy.begin < compute.end` 和 `copy.end < compute.end`；只有三式同时成立才递增留存计数。U36 再读取两个具体票据的终态 trace 验证同一组严格区间、输出和全局前缀，避免把只发生过某次重叠的计数误认成当前轮证明。

### 双引擎时钟推进

```c
static void tu_ring_tick_dual(void *opaque)
{
    TuDeviceState *card = opaque;
    uint32_t previous_head = card->ring_head;
    uint64_t previous_copy_done = card->engine_done[TU_ENGINE_COPY];

    if (card->ring_faulted || !tu_ring_configured(card) ||
        (uint32_t)(card->ring_tail - card->ring_head) > card->ring_size) {
        if (!card->ring_faulted)
            tu_fault(card, GPGPU_ERR_RING_FAULT, 0);
        return;
    }
    while (tu_window_admit_one(card))
        ;
    tu_window_start_compute(card);
    tu_window_run_copy(card);
    if (!card->ring_faulted &&
        (tu_window_next_engine(card, TU_ENGINE_COPY) >= 0 ||
         (card->ring_head != card->ring_tail &&
          (card->ring_head != previous_head ||
           card->engine_done[TU_ENGINE_COPY] != previous_copy_done))))
        qemu_bh_schedule(card->ring_bh);
}
```

tick 先尝试接纳新描述符，再分别推动 Compute 和 Copy。两个引擎各只有一个活动头，软件窗口仍共享总容量。若还有可运行 Copy 或新的 Ring head，继续安排本卡 BH。

在 `device/tu_device.c` 的 `tu_reset()` 中，将 [U11](../part-02-simt-execution/12-worker-dispatch.md) 清空接纳窗口的整个 `#if TU_STAGE >= 17` 块替换为以下内容。位置仍在 Ring 状态清零之后、VM 状态清零和 `reset_generation++` 之前。

```c
#if TU_STAGE >= 17
    memset(card->window, 0, sizeof(card->window));
    card->window_first = 0;
    card->window_used = 0;
    card->window_high_water = 0;
    card->overlap_count = 0;
    card->engine_accepted[TU_ENGINE_COPY] = 0;
    card->engine_accepted[TU_ENGINE_COMPUTE] = 0;
    card->engine_done[TU_ENGINE_COPY] = 0;
    card->engine_done[TU_ENGINE_COMPUTE] = 0;
    card->active_index[TU_ENGINE_COPY] = -1;
    card->active_index[TU_ENGINE_COMPUTE] = -1;
    card->copy_inflight = false;
    TuEngineTrace invalid = {.reset_generation =
                                 card->reset_generation + 1U,
                             .engine = TU_ENGINE_COPY,
                             .status = TU_ENGINE_TRACE_INVALID};

    tu_copy_trace_publish(card, &invalid);
    tu_worker_trace_invalidate(&card->workers,
                               card->reset_generation + 1U);
#endif
```

Reset 等待旧 Worker 静止后，清空窗口、两引擎序号和运行统计，并将 Copy、Compute trace 标为下一代无效。最后才递增公开 generation、重新接受命令。旧票据不能冒充新代完成。

## KMD 私有完成票据

完整当前源码：{download}`ring.c <../../examples/tutorial/reference/kernel/ring.c>`。

### 引擎完成发布

```c
int tu_ring_submit_engine(TuRing *ring, const GPGPUCommand *request,
                          TuEngineTicket *ticket)
{
    u64 seqno;

    if (!ticket)
        return TU_UAPI_INVALID;
    return tu_ring_submit_common(ring, request, &seqno, ticket, false);
}
```

受信 Stream 的 engine 提交返回包含 generation、engine 和私有 ordinal 的票据。传统提交仍走全局顺序语义。票据不以非零 global_seq 当作合法性的唯一标志。

### 引擎完成轮询

> **示意片段**：引擎完成轮询 的阶段性片段；省略或改写了当前源码分支，以本节相邻正文说明为边界。

```c
int tu_ring_poll_engine(TuRing *ring, const TuEngineTicket *ticket)
{
    u32 generation, status, error;
    u64 done, fault;

    if (!ring || !ring->card || !ticket ||
        ticket->engine > TU_ENGINE_COMPUTE || !ticket->engine_seq)
        return TU_UAPI_INVALID;
    generation = *tu_reg(ring, GPGPU_REG_RESET_GENERATION);
    if (generation != ticket->reset_generation ||
        ring->generation != generation) {
        mmio_acquire();
        return TU_UAPI_STALE;
    }
    done = ticket->engine == TU_ENGINE_COPY ?
           tu_read64(ring, TU_REG_COPY_DONE_LO, TU_REG_COPY_DONE_HI) :
           tu_read64(ring, TU_REG_COMPUTE_DONE_LO,
                     TU_REG_COMPUTE_DONE_HI);
    if (done > ring->retired_engine[ticket->engine])
        ring->retired_engine[ticket->engine] = done;
    if (done >= ticket->engine_seq) {
        if (ring->active_d2d_seq == ticket->global_seq &&
            ring->active_d2d_generation == generation)
            ring->active_d2d_seq = 0;
        mmio_acquire();
        return TU_UAPI_OK;
    }
    status = *tu_reg(ring, GPGPU_REG_GLOBAL_STATUS);
    error = *tu_reg(ring, GPGPU_REG_ERROR_STATUS);
    fault = tu_read64(ring, GPGPU_REG_FAULT_SEQ_LO,
                      GPGPU_REG_FAULT_SEQ_HI);
    if (error || fault || (status & GPGPU_STATUS_ERROR)) {
        if (ring->active_d2d_seq == ticket->global_seq &&
            ring->active_d2d_generation == generation)
            ring->sticky_d2d_fault = true;
        if (status & GPGPU_STATUS_BUSY)
            return TU_UAPI_NOT_READY;
        if (ring->active_d2d_seq == ticket->global_seq)
            ring->active_d2d_seq = 0;
        mmio_acquire();
        return TU_UAPI_EXECUTION;
    }
    return TU_UAPI_NOT_READY;
}
```

poll 先看同代已完成票据，匹配的 done 保持 OK；尚未完成而出现 ERROR 且 BUSY 时继续 NOT_READY 并保留引用。错误静止后返回 EXECUTION，代际不符返回 STALE。故障不能倒灌推翻此前已确认的成功。

## 可复核的实际计算负载

完整汇编：{download}`u36_reduce.S <../../examples/tutorial/tests/gpu/u36_reduce.S>`。

数值负载使用 `examples/tutorial/tests/gpu/u36_reduce.S`：16 个 CTA、每 CTA 32 lane，合计输出 512 个 word；每个 lane 对 512 个输入 word 执行真实 LW/ADD 规约并写回。测试须逐项核对输出值，再结合 Copy/Compute trace 判断是否发生执行区间重叠；汇编已在测试树中提供，本章无需重复抄写。

## 运行路径与当前状态

```sh
make -C examples/tutorial run UNIT=36 PROFILE=development DEVICES=1
make -C examples/tutorial run UNIT=36 PROFILE=development DEVICES=6
```

单卡与六卡各需核对当次接纳窗口、私有票据、数值规约及错误状态。命令给出本章 development 的复现入口，实际结果由当次输出决定。尤其要逐项核对 512 个规约值，再解释两个引擎 trace 的区间关系。

验收同时检查四槽物理 Ring、八项接纳窗口、Copy/Compute 各自票据与真实 reduction 的 512 个输出，不能以线程或重叠时间单独代替数值。[U37](38-cross-engine-dependencies.md) 让 Event 固定 Copy 前缀，再让 Compute 消费它，最后由 Copy 读取 GPU 结果。

## 本章可重放的完整文件增量

本章引入独立 Compute/Copy engine 序号与完成观察，保持原有单 Stream FIFO、Managed fault 服务及在途 DMA 引用；Graph 仍在后续章节。

- {download}`device/tu_device.c <../../examples/tutorial/chapter_sources/u36/device/tu_device.c>`（替换）。
<!-- tu-source-file unit=36 path=device/tu_device.c source=examples/tutorial/chapter_sources/u36/device/tu_device.c mode=replace -->

- {download}`device/tu_worker.c <../../examples/tutorial/chapter_sources/u36/device/tu_worker.c>`（替换）。
<!-- tu-source-file unit=36 path=device/tu_worker.c source=examples/tutorial/chapter_sources/u36/device/tu_worker.c mode=replace -->

- {download}`device/tu_worker.h <../../examples/tutorial/chapter_sources/u36/device/tu_worker.h>`（替换）。
<!-- tu-source-file unit=36 path=device/tu_worker.h source=examples/tutorial/chapter_sources/u36/device/tu_worker.h mode=replace -->

- {download}`kernel/bo.c <../../examples/tutorial/chapter_sources/u36/kernel/bo.c>`（替换）。
<!-- tu-source-file unit=36 path=kernel/bo.c source=examples/tutorial/chapter_sources/u36/kernel/bo.c mode=replace -->

- {download}`kernel/bo.h <../../examples/tutorial/chapter_sources/u36/kernel/bo.h>`（替换）。
<!-- tu-source-file unit=36 path=kernel/bo.h source=examples/tutorial/chapter_sources/u36/kernel/bo.h mode=replace -->

- {download}`kernel/copy.c <../../examples/tutorial/chapter_sources/u36/kernel/copy.c>`（替换）。
<!-- tu-source-file unit=36 path=kernel/copy.c source=examples/tutorial/chapter_sources/u36/kernel/copy.c mode=replace -->

- {download}`kernel/fence.c <../../examples/tutorial/chapter_sources/u36/kernel/fence.c>`（替换）。
<!-- tu-source-file unit=36 path=kernel/fence.c source=examples/tutorial/chapter_sources/u36/kernel/fence.c mode=replace -->

- {download}`kernel/fence.h <../../examples/tutorial/chapter_sources/u36/kernel/fence.h>`（替换）。
<!-- tu-source-file unit=36 path=kernel/fence.h source=examples/tutorial/chapter_sources/u36/kernel/fence.h mode=replace -->

- {download}`kernel/gpu_vm.c <../../examples/tutorial/chapter_sources/u36/kernel/gpu_vm.c>`（替换）。
<!-- tu-source-file unit=36 path=kernel/gpu_vm.c source=examples/tutorial/chapter_sources/u36/kernel/gpu_vm.c mode=replace -->

- {download}`kernel/module.c <../../examples/tutorial/chapter_sources/u36/kernel/module.c>`（替换）。
<!-- tu-source-file unit=36 path=kernel/module.c source=examples/tutorial/chapter_sources/u36/kernel/module.c mode=replace -->

- {download}`kernel/ring.c <../../examples/tutorial/chapter_sources/u36/kernel/ring.c>`（替换）。
<!-- tu-source-file unit=36 path=kernel/ring.c source=examples/tutorial/chapter_sources/u36/kernel/ring.c mode=replace -->

- {download}`kernel/stream.c <../../examples/tutorial/chapter_sources/u36/kernel/stream.c>`（替换）。
<!-- tu-source-file unit=36 path=kernel/stream.c source=examples/tutorial/chapter_sources/u36/kernel/stream.c mode=replace -->

- {download}`kernel/task.c <../../examples/tutorial/chapter_sources/u36/kernel/task.c>`（替换）。
<!-- tu-source-file unit=36 path=kernel/task.c source=examples/tutorial/chapter_sources/u36/kernel/task.c mode=replace -->
