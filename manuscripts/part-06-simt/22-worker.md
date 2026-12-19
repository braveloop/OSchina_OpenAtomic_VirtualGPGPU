# 第22章　Worker 调度与 Scoreboard

Warp 0 执行加载后，下一条加法马上要用到返回值。此时 Warp 1 的寄存器都准备好了。Worker 能先让 Warp 1 执行，等数据返回再继续 Warp 0。要看清这个过程，先区分本轮选哪些线程、哪些指令就绪、最后选哪个 Warp 三件事。

## 1. QEMU 怎么建立 Worker

- **位置**　宿主 QEMU 进程中的 `gpgpu_core_pool_init`。
- **数量**　每卡有 8 个 RV32 Worker，默认每个 Worker 可保留 8 个 Warp 的运行状态。
- **作用**　每个槽保存一个 Warp、尚未返回的加载和槽复用代次。线程池可以连续处理多个任务。只有一个 Warp 的向量加，即使池里有 8 个 Worker，也只有一份工作可分。

[`gpgpu_core.c`](../../qemu-10.2.50/hw/gpgpu/gpgpu_core.c) · 第 1634–1652 行

```c
void gpgpu_core_pool_init(GPGPUState *s)
{
    GPGPUWarpScheduler *scheduler = &s->warp_scheduler;

    g_mutex_init(&scheduler->lock);
    g_cond_init(&scheduler->start_cond);
    g_cond_init(&scheduler->done_cond);
    g_cond_init(&scheduler->work_cond);
    scheduler->initialized = true;
    for (unsigned i = 0; i < GPGPU_WARP_POOL_SIZE; i++) {
        GPGPUWarpWorker *worker = &scheduler->workers[i];
        g_autofree char *name = g_strdup_printf("gpgpu-warp-%u", i);

        worker->device = s;
        worker->id = i;
        g_mutex_init(&worker->vm_access_lock);
        worker->thread = g_thread_new(name, gpgpu_warp_worker_thread, worker);
    }
}
```

## 2. Scoreboard 如何发现一条指令还不能执行

### 2.1 先找出本轮使用的寄存器

`warp_min_pc_mask` 选出当前执行同一条指令的线程。`decode_dependencies` 从指令中解出要读写的寄存器。`scoreboard_blocked` 再用它们检查尚未返回的写入。

假设 `lw t3,0(t2)` 的结果还没全部返回。`t3` 对应 x28，低 16 个 lane 仍在等数据，`pending_gpr[28]` 就是 `0x0000ffff`。如果下一条加法的掩码为 `0xffffffff`，两者有交集，要等。如果这次只有高 16 个 lane 参加，这一项依赖就不会挡住它们。

[`gpgpu_core.c`](../../qemu-10.2.50/hw/gpgpu/gpgpu_core.c) · 第 698–742 行

```c
static bool scoreboard_blocked(const GPGPUWarpSlot *slot,
                               const GPGPUInsnDeps *deps,
                               uint32_t current_mask, uint32_t insn)
{
    uint32_t registers = deps->gpr_sources;

    while (registers) {
        uint32_t reg = __builtin_ctz(registers);

        if (slot->pending_gpr[reg] & current_mask) {
            return true;
        }
        registers &= registers - 1;
    }
    registers = deps->fpr_sources;
    while (registers) {
        uint32_t reg = __builtin_ctz(registers);

        /* Shuffle consumes the XOR-selected donor lane, not this lane. */
        if (!deps->shuffle && (slot->pending_fpr[reg] & current_mask)) {
            return true;
        }
        registers &= registers - 1;
    }
    if (deps->gpr_dest > 0 &&
        (slot->pending_gpr[deps->gpr_dest] & current_mask)) {
        return true;
    }
    if (deps->fpr_dest >= 0 &&
        (slot->pending_fpr[deps->fpr_dest] & current_mask)) {
        return true;
    }
    if (deps->shuffle) {
        uint32_t rs1 = (insn >> 15) & 0x1f;
        uint32_t selector = (insn >> 20) & 0x1f;

        for (unsigned lane = 0; lane < GPGPU_WARP_SIZE; lane++) {
            if ((current_mask & (1U << lane)) &&
                (slot->pending_fpr[rs1] & (1U << (lane ^ selector)))) {
                return true;
            }
        }
    }
    return false;
}
```

### 2.2 为什么连目的寄存器也要检查

旧的加载还没写回时，另一条指令若先写了同一个寄存器，旧值稍后返回就可能覆盖新值。前面防的是读到旧值，这里防的是两次写入次序颠倒。遇到 Shuffle 还要查提供数据的线程。lane 3 做 XOR 1，实际要等的是 lane 2 的寄存器。

## 3. 多个 Warp 就绪时谁先执行

`worker_run_scheduler` 从 `rr_cursor` 指向的槽开始，绕一圈检查所有槽。跳过空槽和正在等缺页处理的槽，对其余槽准备下一条指令。

[`gpgpu_core.c`](../../qemu-10.2.50/hw/gpgpu/gpgpu_core.c) · 第 1428–1445 行

```c
g_mutex_lock(&worker->vm_access_lock);
for (unsigned offset = 0; offset < worker->resident_slots; offset++) {
    unsigned index = (worker->rr_cursor + offset) %
                     worker->resident_slots;
    GPGPUWarpSlot *slot = &worker->slots[index];
    GPGPUSlotState state;

    if (!slot->occupied ||
        qatomic_read(&slot->run_state) != GPGPU_WARP_SLOT_RUNNABLE) {
        continue;
    }
    if (qatomic_xchg(&slot->trace_resume_pending, false)) {
        cycle_slot(worker, GPGPU_CYCLE_FAULT_RESUME, slot, 0, 0,
                   worker->sim_cycle, worker->sim_cycle);
        slot->trace_retry_pending = true;
    }
    worker_clear_fault(worker);
    state = gpgpu_core_prepare_slot(worker, slot, &issues[index]);
```

假设只有四个槽，起点是 2。扫描顺序为 2、3、0、1。其中 2 在等寄存器，3 为空，0 和 1 都就绪。`ready_index < 0` 让第一个就绪候选 0 得以保留。继续扫描可以同时统计其他槽等待的原因。

[`gpgpu_core.c`](../../qemu-10.2.50/hw/gpgpu/gpgpu_core.c) · 第 1463–1471 行

```c
    if (state == GPGPU_SLOT_SCOREBOARD) {
        scoreboard_waiters++;
        scoreboard_slots[index] = true;
    } else if (state == GPGPU_SLOT_QUEUE_FULL) {
        full_slots[index] = true;
    } else if (state == GPGPU_SLOT_READY && ready_index < 0) {
        ready_index = index;
    }
}
```

本轮发射槽 0 后，把下一轮起点改成 1。若和上一次发射的槽不同，Warp 切换计数加一，同时更新本 Worker 的模型周期。

[`gpgpu_core.c`](../../qemu-10.2.50/hw/gpgpu/gpgpu_core.c) · 第 1504–1512 行

```c
if (worker->last_issued_slot >= 0 &&
    worker->last_issued_slot != ready_index) {
    worker->warp_switches++;
}
worker->last_issued_slot = ready_index;
worker->rr_cursor = (ready_index + 1) % worker->resident_slots;
worker->scoreboard_stall_warp_cycles += scoreboard_waiters;
worker->fault_wait_warp_cycles += waiting;
worker->sim_cycle++;
```

## 4. 所有槽都在等的时候

若还有加载会返回，模型可以把周期推进到最近一次完成，记录中间的空闲时间。若只剩下等待缺页恢复的任务，执行器返回 WAITING，等驱动应答。只有既无就绪任务，也没有能推进的等待事件时，才进入异常处理。

在[设备测试](../../qemu-10.2.50/tests/qtest/gpgpu-test.c) 中分别查 `raw-scoreboard`、`waw-scoreboard` 和 `shuffle-donor`。对照[第 24 章](../part-07-trace/24-cycle.md)的实测记录时要注意，一个 Warp 等待的同一周期，另一个 Warp 仍可能成功发射。不能把所有 Warp 的等待周期相加当作 Worker 空闲时间。

## 5. 加载返回时，怎样确认结果仍属于这个 Warp

等待寄存器时，执行器还要记住返回值应该交给谁。一个 Worker 槽可以反复容纳不同的 Warp，单靠槽号和目标寄存器号无法确定接收者。

1. `worker_init_slot` 先把旧 `slot_generation` 加 1，暂存在局部变量。清空整个槽后，把新代次和线性 Warp 编号写回，再初始化每个 lane 的 PC 和寄存器。
2. 加载发射后，模型保留这条加载对应的目标寄存器、参与线程掩码和可返回周期。还没到 `ready_cycle` 时，后续依赖它的指令要继续等待。
3. 到达返回周期时，先检查调度器有无取消当前工作，再依次检查 dispatch、设备复位代次和槽的代次。通过后，才按掩码给相应线程写回。

[`gpgpu_core.c`](../../qemu-10.2.50/hw/gpgpu/gpgpu_core.c) · 第 1206–1215 行

```c
if (!completion->valid || completion->ready_cycle >
                          worker->sim_cycle) {
    continue;
}
if (!qatomic_read(&s->warp_scheduler.cancelled) &&
    completion->dispatch_epoch == worker->dispatch_epoch &&
    completion->reset_generation ==
        worker->dispatch_reset_generation &&
    completion->reset_generation == s->reset_generation &&
    completion->slot_generation == slot->slot_generation) {
```

**这三种编号分别防什么错误？** 假设 Worker 0 的槽 2 被复用。即使没有发生卡复位，同一次计算里先后占用该槽的两个 Warp 仍要靠 `slot_generation` 区分。换了一次计算要看 `dispatch_epoch`。整张卡复位后，还要用 `reset_generation` 排除旧代执行结果。这些字段都属于执行器内部，应用程序不负责填写。
