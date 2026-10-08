# U39：驻留 IB 与设备续执行

[U38](38-graph-replay.md) 已把一张图作为单个 Stream 作业，U39 把其已排序内层命令预写入私有、页对齐的 resident IB。每次 Launch 最多批量提交八个 outer INDIRECT，outer 各有唯一 Ring seq、Context、reset generation、Engine、IB 地址和命令数，inner seq 固定为零。设备以 cursor 逐条执行内层命令，一个 outer 只有在本段所有 inner 退休后才完成；IB 页在所有引用和在途执行结束前保持驻留。

## 预算、地址和外层身份

每条命令 64 B，一页 4 KiB 只能容纳 64 条；跨页的 IB 被拒绝。每个段必须是连续的同引擎命令，最多八段、总计最多 256 条。Copy 和 Compute 的分段边界显式编码在 outer flags，而不是让设备猜 inner opcode。实例化预先分配与写入 IB；Ring 提交只检验全部外层可被接纳，然后写完描述符并单次发布 tail/doorbell。若预算不满足，Launch 前就失败，不出现半张图已经提交的状态。

## 编译时固定参数与 IB 页

代码先按稳定拓扑产生 DISPATCH/DMA，再按引擎与 64 命令页界划段。Kernel 参数始终引用版本私有 GPUVA，Copy 用已固定客体页的 DMA 段。编译时的 256 命令和 64 KiB 参数门禁互相独立。

```c
static int tu_graph_emit(TuGraphVersion *version,
                          const GPGPUCommand *command)
{
    if (version->command_count == TU_GRAPH_NODE_LIMIT)
        return TU_UAPI_NO_MEMORY;
    version->commands[version->command_count++] = *command;
    return TU_UAPI_OK;
}

static int tu_graph_version_compile(TuGraphExec *exec,
                                     TuGraphVersion *version,
                                     const TuGraph *source)
{
    u32 param_offset = 0;
    int status;

    version->param_bytes = 0;
    version->command_count = 0;
    version->segment_count = 0;
    version->ready = false;
    if (!version->param_bo) {
        status = tu_graph_version_param_create(exec, version);
        if (status != TU_UAPI_OK)
            return status;
    }
    for (u32 position = 0; position < exec->node_count; ++position) {
        u32 index = exec->topo[position];
        const TuGraphNode *node = &source->nodes[index];
        const TuGraphResource *resource = &exec->resources[index];
        GPGPUCommand command = {.version = GPGPU_CMD_VERSION};

        if (node->kind == TU_GRAPH_KERNEL) {
            param_offset = (param_offset + 3U) & ~3U;
            if (node->param_bytes > TU_GRAPH_PARAM_LIMIT - param_offset)
                return TU_UAPI_NO_MEMORY;
            memcpy(version->params + param_offset, node->params,
                    node->param_bytes);
            command.opcode = GPGPU_CMD_DISPATCH;
            command.kernel_addr = exec->topology[index].code_va;
            command.kernel_args = version->param_va +
                                  (param_offset == TU_GRAPH_PARAM_LIMIT ?
                                   0U : param_offset);
            command.grid_dim[0] = node->grid;
            command.grid_dim[1] = command.grid_dim[2] = 1U;
            command.block_dim[0] = node->block;
            command.block_dim[1] = command.block_dim[2] = 1U;
            command.shared_mem_size = node->shared_bytes;
            command.flags = GPGPU_CMD_FLAG_VM |
                            tu_context_slot(exec->context);
            status = tu_graph_emit(version, &command);
            if (status != TU_UAPI_OK)
                return status;
            param_offset += node->param_bytes;
        } else {
            u64 done = 0;

```

`tu_pin_segment` 让 IB 内 Copy 节点保留用户页的受检段和引用，外层 INDIRECT 仍须带当前 Context 与 engine。设备 cursor 只在内层命令真正退休后推进；IB 页在整段结束前不可释放。页段数或权限失败使 Launch 在提交前拒绝。

```c
            while (done < node->copy.bytes) {
                u64 guest_phys;
                u32 chunk;

                status = tu_pin_segment(resource->pin,
                         node->copy.host_offset + done,
                         node->copy.bytes - done, &guest_phys, &chunk);
                if (status != TU_UAPI_OK)
                    return status;
                command.opcode = GPGPU_CMD_DMA;
                command.kernel_addr = guest_phys;
                command.kernel_args = tu_bo_graph_copy_physical(
                                           &resource->copy, done);
                command.grid_dim[0] = chunk;
                command.flags = node->copy.direction == TU_BO_COPY_D2H ?
                                GPGPU_CMD_FLAG_DMA_FROM_VRAM : 0;
                status = tu_graph_emit(version, &command);
                if (status != TU_UAPI_OK)
                    return status;
                done += chunk;
            }
        }
    }
    version->param_bytes = param_offset;
    status = tu_bo_graph_write(exec->owner, exec->context_handle,
                               version->param_bo, 0, version->params,
                               param_offset);
    if (status != TU_UAPI_OK)
        return status;
    for (u32 first = 0; first < version->command_count;) {
        TuGraphSegment *segment;
        u32 engine = version->commands[first].opcode == GPGPU_CMD_DISPATCH ?
                     TU_ENGINE_COMPUTE : TU_ENGINE_COPY;
        u32 count = 0;

        if (version->segment_count == TU_GRAPH_SEGMENT_LIMIT)
            return TU_UAPI_NO_MEMORY;
        segment = &version->segments[version->segment_count++];
        segment->first = first;
        segment->engine = engine;
        while (first + count < version->command_count && count < 64U &&
               (version->commands[first + count].opcode ==
                    GPGPU_CMD_DISPATCH ? TU_ENGINE_COMPUTE :
                                          TU_ENGINE_COPY) == engine)
            ++count;
        segment->count = count;
        if (dma_alloc_pages(0, &segment->page) != 0)
            return TU_UAPI_NO_MEMORY;
        memcpy(segment->page.cpu_addr, &version->commands[first],
                count * sizeof(GPGPUCommand));
        first += count;
    }
    version->ready = true;
    return TU_UAPI_OK;
}
#endif
```

## 批量写入与一次发布

Ring 批量路径先读稳定的 head/window/completion 快照，确认容量与 ordinal 空间，再给所有 outer 分配 seq 并写 VRAM Ring。只有最后一条写完后才发布 tail 和 doorbell。任何预检失败都不推进 Ring tail。

```c
int tu_ring_submit_graph_batch(TuRing *ring,
                                const GPGPUCommand *requests, u32 count,
                                u64 *last_seq)
{
    u32 head, used, head_again, used_again;
    u64 completed;
    u64 engine_count[2] = {0, 0};

    if (!ring || !ring->card || !requests || !last_seq || !count ||
        count > 8U || count >= ring->entries ||
        (u32)ring->next_seq > ~0U - count)
        return TU_UAPI_INVALID;
    for (u32 i = 0; i < count; ++i) {
        const GPGPUCommand *command = &requests[i];
        u32 engine = command->flags & TU_CMD_FLAG_GRAPH_COPY ?
                     TU_ENGINE_COPY : TU_ENGINE_COMPUTE;

```

`TU_ENGINE_COMPUTE` 标识 outer 的目标引擎，IB 中各 inner 命令须与这一段同引擎。外层序号在 Ring 接受时确定，页地址与 reset generation 随后由设备再校验。任何无效 inner 都让这一 outer 进入 fault 终态，不推进成功 seq。

```c
        if (command->version != GPGPU_CMD_VERSION ||
            command->opcode != GPGPU_CMD_INDIRECT || command->seqno ||
            command->kernel_addr < KERNBASE ||
            command->kernel_addr >= PHYSTOP ||
            (command->kernel_addr & (GPGPU_CMD_SIZE - 1U)) ||
            command->kernel_args || !command->grid_dim[0] ||
            command->grid_dim[0] > GPGPU_IB_MAX_COMMANDS ||
            (u64)command->grid_dim[0] * GPGPU_CMD_SIZE >
                TU_DMA_PAGE_BYTES -
                (command->kernel_addr & (TU_DMA_PAGE_BYTES - 1U)) ||
            command->grid_dim[1] || command->grid_dim[2] ||
            command->block_dim[0] || command->block_dim[1] ||
            command->block_dim[2] || command->shared_mem_size ||
            !(command->flags & GPGPU_CMD_FLAG_VM) ||
            (command->flags & ~(GPGPU_CMD_FLAG_VM |
                                TU_CMD_FLAG_GRAPH_COPY | 0xffU)) ||
            (command->flags & 0xffU) >= TU_VM_MAX_CONTEXTS)
            return TU_UAPI_INVALID;
        ++engine_count[engine];
    }
    if (ring->published_engine[TU_ENGINE_COPY] >
            ~(u64)0 - engine_count[TU_ENGINE_COPY] ||
        ring->published_engine[TU_ENGINE_COMPUTE] >
            ~(u64)0 - engine_count[TU_ENGINE_COMPUTE])
        return TU_UAPI_BUSY;
    head = *tu_reg(ring, GPGPU_REG_RING_HEAD);
    used = *tu_reg(ring, TU_REG_ENGINE_WINDOW_USED);
    head_again = *tu_reg(ring, GPGPU_REG_RING_HEAD);
    used_again = *tu_reg(ring, TU_REG_ENGINE_WINDOW_USED);
    completed = tu_read64(ring, GPGPU_REG_COMPLETED_SEQ_LO,
                          GPGPU_REG_COMPLETED_SEQ_HI);
    if (head != head_again || used != used_again ||
        used > TU_ENGINE_WINDOW_CAPACITY ||
        (u32)(ring->tail - head) + count > ring->entries ||
        (completed && (u32)(completed >> 32) != ring->generation) ||
        (completed && (u32)completed >= (u32)ring->next_seq) ||
        ((u32)ring->next_seq - 1U) - (u32)completed >=
            TU_ENGINE_WINDOW_CAPACITY)
        return TU_UAPI_BUSY;
    for (u32 i = 0; i < count; ++i) {
        GPGPUCommand command = requests[i];
        u32 engine = command.flags & TU_CMD_FLAG_GRAPH_COPY ?
                     TU_ENGINE_COPY : TU_ENGINE_COMPUTE;

```

`TU_ENGINE_COMPUTE` 是当前片段的收束点，后续 `TU_CMD_FLAG_ORDERED` 仍共享本次调用的对象。页外地址或无效 opcode 不能跳过 fault 终态。返回码仍由原调用链向上层传播。

```c
        command.seqno = ring->next_seq++;
        command.flags |= TU_CMD_FLAG_ORDERED;
        ++ring->published_engine[engine];
        *((volatile GPGPUCommand *)(ring->card->bar[2].addr +
            ring->offset +
            ((ring->tail + i) & (ring->entries - 1U)) *
            GPGPU_CMD_SIZE)) = command;
        *last_seq = command.seqno;
    }
    mmio_release();
    ring->tail += count;
    *tu_reg(ring, GPGPU_REG_RING_TAIL) = ring->tail;
    *tu_reg(ring, GPGPU_REG_RING_CTRL) = GPGPU_RING_ENABLE;
    mmio_mb();
    *(volatile u32 *)ring->card->bar[4].addr = 1U;
    return TU_UAPI_OK;
}
```

## INDIRECT 边界与设备接纳

设备拒绝 nested INDIRECT、错误 Context/Engine、reserved flags、非页内范围、未对齐地址、零长度和 DMA 形状不合法的内层命令。它一次 DMA 读取整页内 IB 到接纳窗口，之后只使用该私有副本，避免用户或 KMD 后改 resident 页影响本次执行。

```c
static bool tu_indirect_load(TuDeviceState *card,
                              const GPGPUCommand *outer, bool copy,
                              TuAcceptedCommand *entry)
{
    uint32_t context = outer->flags & 0xffU;
    uint64_t bytes = (uint64_t)outer->grid_dim[0] * GPGPU_CMD_SIZE;

    if (outer->opcode != GPGPU_CMD_INDIRECT ||
        !(outer->flags & GPGPU_CMD_FLAG_VM) ||
        (outer->flags & ~(GPGPU_CMD_FLAG_VM | 0xffU)) ||
        context >= TU_VM_MAX_CONTEXTS || !outer->kernel_addr ||
        (outer->kernel_addr & (GPGPU_CMD_SIZE - 1U)) ||
        outer->kernel_addr < TU_GUEST_RAM_BASE ||
        outer->kernel_addr >= TU_GUEST_RAM_END ||
        !outer->grid_dim[0] ||
        outer->grid_dim[0] > GPGPU_IB_MAX_COMMANDS ||
        bytes > TU_GUEST_RAM_END - outer->kernel_addr ||
        bytes > TU_DMA_PAGE -
                (outer->kernel_addr & (TU_DMA_PAGE - 1U)) ||
        outer->kernel_args || outer->grid_dim[1] || outer->grid_dim[2] ||
        outer->block_dim[0] || outer->block_dim[1] ||
        outer->block_dim[2] || outer->shared_mem_size ||
        !(pci_get_word(PCI_DEVICE(card)->config + PCI_COMMAND) &
          PCI_COMMAND_MASTER))
        return false;
    if (pci_dma_read(PCI_DEVICE(card), outer->kernel_addr,
                     entry->ib, bytes) != MEMTX_OK)
        return false;
    for (uint32_t i = 0; i < outer->grid_dim[0]; ++i) {
        const GPGPUCommand *inner = &entry->ib[i];

        if (inner->version != GPGPU_CMD_VERSION || inner->seqno)
            return false;
        if (copy) {
            if (inner->opcode != GPGPU_CMD_DMA ||
                !tu_dma_shape_valid(card, inner))
                return false;
        } else if (inner->opcode != GPGPU_CMD_DISPATCH ||
                   inner->flags != (GPGPU_CMD_FLAG_VM | context) ||
                   !inner->grid_dim[0] || inner->grid_dim[0] > 16U ||
                   inner->grid_dim[1] != 1U ||
                   inner->grid_dim[2] != 1U ||
                   inner->block_dim[0] < 32U ||
                   inner->block_dim[0] > 128U ||
                   (inner->block_dim[0] & 31U) ||
                   inner->block_dim[1] != 1U ||
                   inner->block_dim[2] != 1U ||
                   inner->shared_mem_size > 4096U ||
                   (inner->kernel_addr & 3U) ||
                   (inner->kernel_args & 3U)) {
            return false;
        }
    }
    entry->ib_count = outer->grid_dim[0];
    entry->ib_cursor = 0;
    entry->indirect = true;
    return true;
}
#endif

```

`tu_window_admit_one` 先确认所有 outer 描述符都能进入受限接纳窗口，随后才统一发布 Ring tail。`tu_dma_shape_valid` 限制 IB 页和命令范围。设备以 cursor 执行本段 inner，一个 outer 的完成序号代表整段而非某个 inner。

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
#if TU_STAGE >= 20
    bool graph_copy;
#endif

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
#if TU_STAGE >= 20
    graph_copy = !!(command.flags & TU_CMD_FLAG_GRAPH_COPY);
    command.flags &= ~(TU_CMD_FLAG_ORDERED | TU_CMD_FLAG_GRAPH_COPY);
    if (graph_copy && command.opcode != GPGPU_CMD_INDIRECT) {
        tu_fault(card, GPGPU_ERR_INVALID_CMD, command.seqno);
        return false;
    }
#else
    command.flags &= ~TU_CMD_FLAG_ORDERED;
#endif
    if (ordered && card->window_used)
        return false;
    if (command.version != GPGPU_CMD_VERSION ||
        (uint32_t)(command.seqno >> 32) != card->reset_generation ||
        command.seqno <= card->last_seq) {
        tu_fault(card, GPGPU_ERR_INVALID_CMD, command.seqno);
        return false;
    }
```

前一块处理到 `tu_fault`，后一块由 `TU_STAGE` 推进下一步。IB 页驻留期间，设备按受限命令数和段数续执行。只有满足后续条件才能发布完成状态。

```c
#if TU_STAGE >= 20
    entry = tu_window_at(card, card->window_first + card->window_used);
    *entry = (TuAcceptedCommand){0};
    if (command.opcode == GPGPU_CMD_INDIRECT) {
        if (!ordered || !tu_indirect_load(card, &command,
                                          graph_copy, entry)) {
            tu_fault(card, GPGPU_ERR_INVALID_CMD, command.seqno);
            return false;
        }
        engine = graph_copy ? TU_ENGINE_COPY : TU_ENGINE_COMPUTE;
        if (!graph_copy &&
            !tu_vm_capture(card->vm_config, command.flags,
                           TU_BAR2_SIZE, &snapshot, &fault)) {
            card->vm_fault = fault;
            tu_fault(card, GPGPU_ERR_KERNEL_FAULT | GPGPU_ERR_PAGE_FAULT,
                     command.seqno);
            return false;
        }
    } else
#endif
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
```

`tu_vm_capture` 固定本次 Context 的页表身份，outer 和 inner 后续都按该身份检查访问。`tu_fault` 使非法地址或 opcode 直接进入命令故障，cursor 不越过失败项。旧代 IB 页仍由 Job 引用保护到设备 quiet。

```c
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
#if TU_STAGE < 20
    entry = tu_window_at(card, card->window_first + card->window_used);
    *entry = (TuAcceptedCommand){0};
#endif
    entry->command = command;
    entry->vm_snapshot = snapshot;
    entry->engine = engine;
    entry->engine_seq = card->engine_accepted[engine] + 1U;
    entry->ordered = ordered;
    ++card->engine_accepted[engine];
    ++card->window_used;
    if (card->window_used > card->window_high_water)
        card->window_high_water = card->window_used;
    ++card->ring_head;
    card->last_seq = command.seqno;
    return true;
}
```

## 内层 Compute 与 Copy 启动

内层 DISPATCH 传入 worker 时覆盖为 outer seq 身份，使 Managed mailbox、fault/resume 和 Reset 都指向同一被接纳的外层。Copy 使用同一 outer seq 进行每段 DMA。续执行保留 cursor，等待状态不提前推进，更不重跑已完成的内层。

```c
static void tu_window_start_compute(TuDeviceState *card)
{
    int32_t index = tu_window_next_engine(card, TU_ENGINE_COMPUTE);
    TuAcceptedCommand *entry;

    if (card->dispatch_inflight || index < 0 || card->ring_faulted)
        return;
    entry = &card->window[index];
#if TU_STAGE >= 20
    GPGPUCommand current = entry->indirect ?
                           entry->ib[entry->ib_cursor] : entry->command;

    if (entry->indirect)
        current.seqno = entry->command.seqno;
#endif
    memset(&card->simt_stats, 0, sizeof(card->simt_stats));
    memset(&card->vm_counts, 0, sizeof(card->vm_counts));
    if (!tu_worker_submit(&card->workers,
#if TU_STAGE >= 20
                          &current,
#else
                          &entry->command,
#endif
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

static void tu_window_run_copy(TuDeviceState *card)
{
    int32_t index = tu_window_next_engine(card, TU_ENGINE_COPY);
    TuAcceptedCommand *entry;
    TuEngineTrace trace;
    bool passed;

```

`TU_ENGINE_COPY` 的 outer 只能携带同引擎连续 inner 命令，设备仍逐条核 opcode、IB 页范围和 Reset 代际。页外地址或无效命令把本段置为 fault 终态。另一引擎的后继段不能把失败 outer 的 seq 当作成功依赖。

```c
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
#if TU_STAGE >= 20
    if (entry->indirect) {
        passed = true;
        while (entry->ib_cursor < entry->ib_count) {
            GPGPUCommand current = entry->ib[entry->ib_cursor];

            current.seqno = entry->command.seqno;
            if (!tu_dma_command(card, &current)) {
                passed = false;
                break;
            }
            ++entry->ib_cursor;
        }
    } else
#endif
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

## 完成、续执行与错误

Compute 完成回调在每条 inner 后推进 cursor；未到末尾就把同一窗口项重新标成可启动，末尾才标记 Engine done、IRQ 和 Ring 前缀退休。若首个故障已锁存，后续成功不能覆盖它。Reset 丢弃窗口及 cursor，不能在新一代中恢复旧 IB。

> **示意片段**：说明内层 IB 完成、续执行和错误终态如何推进外层序号。

```c
static void tu_dispatch_complete(void *opaque)
{
    TuDeviceState *card = opaque;
    TuSimtStats stats;
    bool faulted;
#if TU_STAGE >= 14
    TuVmFault vm_fault;
    TuVmCounts vm_counts;
#endif

    if (!card->dispatch_inflight ||
        !tu_worker_take_result(&card->workers, &faulted, &stats
#if TU_STAGE >= 14
                               , &vm_fault, &vm_counts
#endif
                               ))
        return;
    card->dispatch_inflight = false;
#if TU_STAGE >= 17
    if (card->active_index[TU_ENGINE_COMPUTE] >= 0) {
        TuAcceptedCommand *entry =
            &card->window[card->active_index[TU_ENGINE_COMPUTE]];

        entry->done = true;
        card->active_index[TU_ENGINE_COMPUTE] = -1;
        if (!card->ring_faulted && !faulted) {
            TuEngineTrace compute_trace;

```

`tu_worker_trace_read` 记录 worker 对 inner 命令的实际执行阶段，`TU_ENGINE_COMPUTE` outer 仍以一个 Ring seq 代表整段。设备 cursor 与 inner 零 seq 区分段内位置和公开完成身份。全部 inner 成功后才推进 outer completed。

```c
            tu_worker_trace_read(&card->workers, &compute_trace);
            if (card->copy_trace.reset_generation ==
                    card->reset_generation &&
                card->copy_trace.status == TU_ENGINE_TRACE_DONE &&
                compute_trace.status == TU_ENGINE_TRACE_DONE &&
                card->copy_trace.global_seq > 0 &&
                card->copy_trace.global_seq >
                    compute_trace.global_seq &&
                compute_trace.begin_ns < card->copy_trace.end_ns &&
                card->copy_trace.begin_ns < compute_trace.end_ns &&
                card->copy_trace.end_ns < compute_trace.end_ns &&
                card->overlap_count != UINT32_MAX)
                ++card->overlap_count;
#if TU_STAGE >= 20
            if (entry->indirect &&
                entry->ib_cursor + 1U < entry->ib_count) {
                ++entry->ib_cursor;
                entry->started = false;
                entry->done = false;
                qemu_bh_schedule(card->ring_bh);
                return; /* Outer seq remains pending across inner kernels. */
            }
            if (entry->indirect)
                ++entry->ib_cursor;
#endif
            card->engine_done[TU_ENGINE_COMPUTE] = entry->engine_seq;
            card->simt_stats = stats;
            card->vm_counts = vm_counts;
            if (vm_fault.valid)
                card->vm_fault = vm_fault;
            card->irq_status |= GPGPU_IRQ_KERNEL_DONE;
            tu_window_retire_prefix(card);
        } else if (!card->ring_faulted) {
            if (vm_fault.valid)
                card->vm_fault = vm_fault;
            tu_fault(card, GPGPU_ERR_KERNEL_FAULT |
                           (vm_fault.valid ? GPGPU_ERR_PAGE_FAULT : 0),
                     entry->command.seqno);
        }
    }
```

`TU_STAGE` 选择支持 resident IB 的设备分支，`tu_fault` 仍按同一 outer seq 报错。设备按最多八段、每段最多 64 命令的 cursor 续执行；在途页由 GraphExec/Job 引用固定。Reset 后旧 outer 不得借新代 cursor 报成功。

```c
    if (!card->ring_faulted)
        qemu_bh_schedule(card->ring_bh);
    return;
#endif
    /* Another asynchronous MMIO error may have faulted the ring while the
     * workers ran. Its first fault remains authoritative; no late success. */
    if (card->ring_faulted)
        return;
    card->simt_stats = stats;
#if TU_STAGE >= 14
    card->vm_counts = vm_counts;
    if (vm_fault.valid)
        card->vm_fault = vm_fault;
#endif
    if (faulted) {
        tu_fault(card, GPGPU_ERR_KERNEL_FAULT
#if TU_STAGE >= 14
                  | (vm_fault.valid ? GPGPU_ERR_PAGE_FAULT : 0)
#endif
                  , card->inflight_seq);
        return;
    }
    card->irq_status |= GPGPU_IRQ_KERNEL_DONE;
    card->last_seq = card->inflight_seq;
    card->completed_seq = card->inflight_seq;
    tu_update_intx(card);
    if (card->ring_head != card->ring_tail)
        qemu_bh_schedule(card->ring_bh);
}
```

## 命令 ABI 的外层与内层约束

> **示意片段**：标明 Ring enable 寄存器在 IB 派发前后的控制位置。

```c
#define GPGPU_RING_ENABLE           (1U << 0)
#define GPGPU_RING_ASYNC            (1U << 1)
#define GPGPU_RING_MIN_ENTRIES      2U
#define GPGPU_RING_MAX_ENTRIES      1024U
#define GPGPU_FAULT_HANG_NEXT       (1U << 0)
#define GPGPU_PERF_RESET            (1U << 0)
#define GPGPU_CMD_VERSION           1U
#define GPGPU_CMD_DISPATCH          1U
#define GPGPU_CMD_DMA               2U
#define GPGPU_CMD_DMA_2D            3U
#define GPGPU_CMD_EVENT_RECORD      4U
#define GPGPU_CMD_INDIRECT          5U
#define GPGPU_CMD_D2D               6U
#define GPGPU_IB_MAX_COMMANDS       64U
#define GPGPU_CMD_SIZE              64U
#define GPGPU_CMD_FLAG_VM           (1U << 31)
#define GPGPU_CMD_FLAG_DMA_FROM_VRAM (1U << 30)
#define GPGPU_CMD_FLAG_NO_IRQ       (1U << 29)
#define GPGPU_CMD_CONTEXT_MASK      0xffU
#define GPGPU_CMD_FLAG_VALID_MASK   (GPGPU_CMD_FLAG_VM | \
                                     GPGPU_CMD_FLAG_DMA_FROM_VRAM | \
                                     GPGPU_CMD_FLAG_NO_IRQ | \
                                     GPGPU_CMD_CONTEXT_MASK)

```

## IB 的 ABI 说明

`INDIRECT` 是本设备的 outer Ring opcode；最多 64 条 64-byte inner 命令恰好占一个 4 KiB 页。outer 承担 seq/context/reset/engine 身份，inner 的 seq 必须为零，且不得再次使用 `INDIRECT`。这里仅借鉴 resident IB 的组织方式，不主张与任何厂商命令格式兼容。

> **示意片段**：标明 DISPATCH 命令编码如何连接外层 IB 与内层任务。

```c
#define GPGPU_CMD_DISPATCH          1U
#define GPGPU_CMD_DMA               2U
#define GPGPU_CMD_DMA_2D            3U
#define GPGPU_CMD_EVENT_RECORD      4U
#define GPGPU_CMD_INDIRECT          5U
#define GPGPU_CMD_D2D               6U
#define GPGPU_IB_MAX_COMMANDS       64U
#define GPGPU_CMD_SIZE              64U
```

## 边界固定测试

固定测试用零参数的 RV32 `ebreak` Kernel 构造 63、64、65、128、256 节点图。读取 Ring tail 的变化值分别要求 1、1、2、2、4 个 outer，然后等待每张图完整退休。这些点覆盖一页内、刚好一页、跨页和 256 条上限。另将一张 65 节点图提交后、首次轮询前 Reset，要求 Stream/Fence 以旧代 STALE 退休；随后逐例检验外层预拒绝及设备对 nested/seq/context/engine/DMA 异常内层的精确故障。

```c
#include "graph.h"
#include "module.h"
#include "stream.h"
#include "task.h"
#include "tu_contract.h"
#include <rvos/mmio.h>

#define U39_PROGRESS_LIMIT 20000000U

static TuTask tu_u39_owner;
static const u32 tu_u39_ebreak = 0x00100073U;

static int fail(const char *phase, u32 card, int status)
{
    tu_puts("TU U39 FAIL phase=");
    tu_puts(phase);
    tu_puts(" card/status=");
    tu_print_dec(card);
    tu_puts("/");
    tu_print_hex((u64)(long)status);
    tu_puts("\n");
    return -1;
}

static int drain(TuTask *owner, u64 stream, u32 card)
{
    int status = TU_UAPI_NOT_READY;

    for (u32 attempt = 0; attempt < U39_PROGRESS_LIMIT; ++attempt) {
        status = tu_stream_query(owner, stream);
        if (status != TU_UAPI_NOT_READY)
            break;
        if (tu_stream_progress() != TU_UAPI_OK)
            return fail("progress", card, -1);
    }
    return status == TU_UAPI_OK ? 0 : fail("terminal", card, status);
}

static int boundary(TuTask *owner, u32 card, u64 context, u64 stream,
                    u64 function, u32 nodes, u32 segments)
{
    volatile u32 *regs = (volatile u32 *)tu_devices[card].bar[0].addr;
    u64 graph = 0, exec = 0;
    u32 before, after;
    int status = TU_UAPI_OK;

```

`tu_graph_begin` 只记录模板，实例化才为同引擎段写入 resident IB。`TU_UAPI_OK` 后续仍须检查八段与 256 命令预算，并在 Launch 前取得全部 outer 接纳容量。失败保持旧 Ring tail，不留下半张图。

```c
    if (tu_graph_begin(owner, context, stream) != TU_UAPI_OK)
        return fail("begin", card, (int)nodes);
    for (u32 i = 0; i < nodes; ++i)
        if (tu_graph_capture_kernel(owner, context, stream,
                    function, NULL, 0, 1U, 32U, 0U) != TU_UAPI_OK) {
            status = fail("capture", card, (int)i);
            goto done;
        }
    if (tu_graph_end(owner, stream, &graph) != TU_UAPI_OK || !graph ||
        tu_graph_instantiate(owner, graph, &exec) != TU_UAPI_OK || !exec) {
        status = fail("instantiate", card, (int)nodes);
        goto done;
    }
    before = regs[GPGPU_REG_RING_TAIL / sizeof(u32)];
    if (tu_graph_launch(owner, exec, stream) != TU_UAPI_OK ||
        tu_stream_progress() != TU_UAPI_OK) {
        status = fail("submit", card, (int)nodes);
        goto done;
    }
    after = regs[GPGPU_REG_RING_TAIL / sizeof(u32)];
    if ((after + TU_RING_ENTRIES - before) % TU_RING_ENTRIES != segments ||
        drain(owner, stream, card)) {
        status = fail("segment-count", card, (int)nodes);
        goto done;
    }
done:
    if (exec && tu_graph_exec_destroy(owner, exec) != TU_UAPI_OK)
        status = -1;
    if (graph && tu_graph_destroy(owner, graph) != TU_UAPI_OK)
        status = -1;
    return status;
}

static int reset_inflight(TuTask *owner, u32 card, u64 context,
                          u64 stream, u64 function)
{
    TuRing *ring = tu_bo_device_ring(card);
    volatile u32 *regs = (volatile u32 *)tu_devices[card].bar[0].addr;
    u64 graph = 0, exec = 0;
    u32 generation;
    int status = TU_UAPI_NOT_READY;
    int result = -1;

```

`TU_UAPI_NOT_READY` 是当前片段的收束点，后续 `tu_graph_begin` 仍共享本次调用的对象。页外地址或无效 opcode 不能跳过 fault 终态。返回码仍由原调用链向上层传播。

```c
    if (!ring || tu_graph_begin(owner, context, stream) != TU_UAPI_OK)
        return fail("reset-begin", card, -1);
    for (u32 i = 0; i < 65U; ++i)
        if (tu_graph_capture_kernel(owner, context, stream, function,
                                     NULL, 0U, 1U, 32U, 0U) != TU_UAPI_OK)
            goto done;
    if (tu_graph_end(owner, stream, &graph) != TU_UAPI_OK || !graph ||
        tu_graph_instantiate(owner, graph, &exec) != TU_UAPI_OK || !exec ||
        tu_graph_launch(owner, exec, stream) != TU_UAPI_OK ||
        tu_stream_progress() != TU_UAPI_OK)
        goto done;
    generation = regs[GPGPU_REG_RESET_GENERATION / sizeof(u32)];
    if (tu_ring_init(ring, ring->card, TU_RING_OFFSET,
                     TU_RING_ENTRIES) != 0 ||
        regs[GPGPU_REG_RESET_GENERATION / sizeof(u32)] != generation + 1U)
        goto done;
    for (u32 attempt = 0; attempt < U39_PROGRESS_LIMIT; ++attempt) {
        if (tu_stream_progress() != TU_UAPI_OK)
            goto done;
        status = tu_stream_query(owner, stream);
        if (status != TU_UAPI_NOT_READY)
            break;
    }
    if (status != TU_UAPI_STALE)
        goto done;
    result = 0;
done:
    if (exec && tu_graph_exec_destroy(owner, exec) != TU_UAPI_OK)
        result = -1;
    if (graph && tu_graph_destroy(owner, graph) != TU_UAPI_OK)
        result = -1;
    return result ? fail("reset-inflight", card, status) : 0;
}

/* Malformed outer descriptors must fail before publication. Malformed inner
 * descriptors reach the device and must fault with an exact outer identity. */
static int reject_indirect(u32 card)
{
    TuRing *ring = tu_bo_device_ring(card);
    volatile u32 *regs = (volatile u32 *)tu_devices[card].bar[0].addr;
    DmaBuffer page = {0};
    GPGPUCommand outer = {0};
    GPGPUCommand *inner;
    u64 seq = 0, next_seq;
    u32 tail, generation;
    int result = -1;

```

`tu_ring_submit_graph_batch` 对已编译的 outer 集合一次检查容量并发布 tail，`tu_devices` 提供目标卡身份。IB 的每页地址、命令数和 engine 均来自当前 GraphExec，不由用户临时指针直传。任何描述符不合法则整批拒绝。

```c
    if (!ring || dma_alloc_pages(0, &page) != 0)
        return fail("negative-page", card, -1);
    inner = (GPGPUCommand *)page.cpu_addr;
    outer.version = GPGPU_CMD_VERSION;
    outer.opcode = GPGPU_CMD_INDIRECT;
    outer.kernel_addr = page.phys_addr;
    outer.grid_dim[0] = 1U;
    outer.flags = GPGPU_CMD_FLAG_VM;
    tail = regs[GPGPU_REG_RING_TAIL / sizeof(u32)];
    next_seq = ring->next_seq;
    outer.flags |= 1U << 20;
    if (tu_ring_submit_graph_batch(ring, &outer, 1U, &seq) !=
        TU_UAPI_INVALID)
        goto done;
    outer.flags = GPGPU_CMD_FLAG_VM;
    outer.kernel_addr = page.phys_addr + 1U;
    if (tu_ring_submit_graph_batch(ring, &outer, 1U, &seq) !=
        TU_UAPI_INVALID)
        goto done;
    outer.kernel_addr = page.phys_addr + TU_DMA_PAGE_BYTES -
                        GPGPU_CMD_SIZE;
    outer.grid_dim[0] = 2U;
    if (tu_ring_submit_graph_batch(ring, &outer, 1U, &seq) !=
        TU_UAPI_INVALID)
        goto done;
    outer.kernel_addr = page.phys_addr;
    outer.grid_dim[0] = GPGPU_IB_MAX_COMMANDS + 1U;
    if (tu_ring_submit_graph_batch(ring, &outer, 1U, &seq) !=
        TU_UAPI_INVALID ||
        regs[GPGPU_REG_RING_TAIL / sizeof(u32)] != tail ||
        ring->next_seq != next_seq)
        goto done;
    outer.grid_dim[0] = 1U;
    for (u32 kind = 0; kind < 5U; ++kind) {
        memset(inner, 0, sizeof(*inner));
        inner->version = GPGPU_CMD_VERSION;
        inner->opcode = GPGPU_CMD_DISPATCH;
        inner->flags = GPGPU_CMD_FLAG_VM;
        inner->grid_dim[0] = 1U;
        inner->grid_dim[1] = 1U;
        inner->grid_dim[2] = 1U;
        inner->block_dim[0] = 32U;
        inner->block_dim[1] = 1U;
        inner->block_dim[2] = 1U;
        outer.flags = GPGPU_CMD_FLAG_VM;
```

这段先构造 VM 模式的 outer/inner 命令，inner 具有合法 DISPATCH 几何和零 seqno。下一段逐种改坏 inner opcode、seqno、Context flag、引擎或 DMA 长度，保持 outer 作为同一批次入口。设备必须在解释 inner 时给出 INVALID_CMD，原成功水位不能因此推进。

```c
        if (kind == 0U)
            inner->opcode = GPGPU_CMD_INDIRECT; /* nested */
        if (kind == 1U)
            inner->seqno = 1U; /* inner must not own a ticket */
        if (kind == 2U)
            inner->flags |= 1U; /* different VM Context */
        if (kind == 3U)
            inner->opcode = GPGPU_CMD_DMA; /* wrong engine */
        if (kind == 4U) {
            outer.flags |= TU_CMD_FLAG_GRAPH_COPY;
            inner->opcode = GPGPU_CMD_DMA;
            inner->flags = 0;
            inner->kernel_addr = page.phys_addr;
            inner->grid_dim[0] = TU_DMA_PAGE_BYTES + 1U;
            inner->grid_dim[1] = 0;
            inner->grid_dim[2] = 0;
            inner->block_dim[0] = 0;
            inner->block_dim[1] = 0;
            inner->block_dim[2] = 0;
        }
        mmio_release();
        if (tu_ring_submit_graph_batch(ring, &outer, 1U, &seq) !=
            TU_UAPI_OK)
            goto done;
        int status = TU_UAPI_NOT_READY;

        for (u32 attempt = 0; attempt < U39_PROGRESS_LIMIT; ++attempt) {
            status = tu_ring_poll(ring, seq);
            if (status != TU_UAPI_NOT_READY)
                break;
        }
        if (status != TU_UAPI_EXECUTION ||
            regs[GPGPU_REG_ERROR_STATUS / sizeof(u32)] !=
                GPGPU_ERR_INVALID_CMD)
            goto done;
        generation = regs[GPGPU_REG_RESET_GENERATION / sizeof(u32)];
        if (tu_ring_init(ring, ring->card, TU_RING_OFFSET,
                         TU_RING_ENTRIES) != 0 ||
            regs[GPGPU_REG_RESET_GENERATION / sizeof(u32)] !=
                generation + 1U ||
            regs[GPGPU_REG_ERROR_STATUS / sizeof(u32)] != 0)
            goto done;
    }
    result = 0;
done:
    dma_free_pages(&page);
    return result ? fail("negative-indirect", card, result) : 0;
}

```

五种坏 inner 均经 outer batch 接纳，再由 `tu_ring_poll` 得到 EXECUTION 与 INVALID_CMD。每例之后 `tu_ring_init` 推进 reset generation 并清错误，下一例使用新代 ring。退出时释放本 fixture 的 DMA 页；任一状态不符则返回带卡号的 `negative-indirect` 失败，正向 `one_card` 在独立入口继续验收。

```c
static int one_card(u32 card)
{
    static const char main_name[8] = {'m', 'a', 'i', 'n'};
    static const u32 sizes[5] = {63U, 64U, 65U, 128U, 256U};
    static const u32 segments[5] = {1U, 1U, 2U, 2U, 4U};
    TuTask *owner = &tu_u39_owner;
    u64 context = 0, module = 0, function = 0, stream = 0;
    int result = -1;

    memset(owner, 0, sizeof(*owner));
    owner->slot = 0;
    owner->generation = 0x3900U + card;
    if (tu_context_create(owner, card, &context) != TU_UAPI_OK ||
        tu_module_load(owner, context, &tu_u39_ebreak,
                       sizeof(tu_u39_ebreak), 0U, 0U,
                       &module) != TU_UAPI_OK ||
        tu_module_function_get(owner, module, main_name,
                                &function) != TU_UAPI_OK ||
        tu_stream_create(owner, context, &stream) != TU_UAPI_OK)
        goto done;
    for (u32 i = 0; i < 5U; ++i)
        if (boundary(owner, card, context, stream, function,
                      sizes[i], segments[i]))
            goto done;
    if (reset_inflight(owner, card, context, stream, function))
        goto done;
    result = 0;
done:
    if (tu_graph_drop_owner(owner) != TU_UAPI_OK)
        result = -1;
    if (stream && tu_stream_destroy(owner, stream) != TU_UAPI_OK)
        result = -1;
    if (module && tu_module_unload(owner, module) != TU_UAPI_OK)
        result = -1;
    if (context && tu_context_destroy(owner, context) != TU_UAPI_OK)
        result = -1;
    tu_task_release(owner);
    if (!result && reject_indirect(card))
        result = -1;
    return result ? fail("cleanup", card, result) : 0;
}

int tu_test_unit39(void)
{
    for (u32 card = 0; card < tu_device_count; ++card)
        if (one_card(card))
            return -1;
    tu_puts("TU U39 CHECK ib=1 boundaries=63,64,65,128,256 segments=1,1,2,2,4 malformed=1 reset=1\n");
    return 0;
}
```

## RV64 入口负路径

```c
#include "runtime.h"

int main(int slot)
{
    TuU64 stream = 0;

    (void)slot;
    if (tu_runtime_set_device(0) != TU_UAPI_OK ||
        tu_runtime_stream_create(&stream) != TU_UAPI_OK ||
        tu_runtime_graph_launch(~0ULL, stream) != TU_UAPI_STALE ||
        tu_runtime_stream_destroy(stream) != TU_UAPI_OK)
        return 39;
    return 0;
}
```

## 验收与参照边界

服务端执行 `python3 examples/tutorial/build.py --unit 39 --profile reference`，再分别以 `--devices 1`、`--devices 6` 运行 `examples/tutorial/run.py --unit 39 --profile reference`。检查 `TU U39 CHECK ib=1 boundaries=63,64,65,128,256 segments=1,1,2,2,4 malformed=1 reset=1` 与累计 `TU UNIT PASS unit=39`。development 当前验收为 build-only；完成 INDIRECT TODO 后再以自己的构建产物运行同一边界与错误矩阵。

[U40](40-graph-update-lifetime.md) 在 U39 的 resident IB 上增加双版本参数 bank，排队 Job 继续持有其启动时的 IB 页和参数快照。U39 的外层 seq、八段预算和页边界仍约束每次 Launch；更新不能借新版本修改已在途的内层命令。[AMDGPU IB 文档](https://docs.kernel.org/gpu/amdgpu/driver-core.html) 仅提供 Ring 指向预制存储的结构参照，字段和错误结果按本项目私有 ABI 解释。
