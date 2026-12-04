# 第06章：GPGPU C-model 实现

第 05 章已经说明：设备要访问客体 RAM，必须先经过 IOMMU 授权。本章沿一份工作从 RVOS 进入 QEMU 设备模型，看到它怎样搬数据、执行计算、报告完成。这里没有新增程序 UNIT，也没有独立验收命令；下一章的 [RV32 SIMT 与配套 U06](07-rv32-simt.md) 会接着展开执行器。下文讲当前正式设备实现，`examples/tutorial/reference/` 的分阶段代码只在需要辨别能力边界时引用。

![C-model双层总览：图A左下Managed软件一致性旁注，图B为单块64KiB缺页迁移与CPU/GPU访问权交接](../assets/gpgpu-c-model-managed-overview.svg)

图 A 把客体驱动、QEMU 设备、RAM 和 VRAM 放在一起；图 B 展开一块 Managed 内存在 CPU 与 GPU 之间交接访问权的顺序。先跟随普通向量加：CPU 准备 A、B，上传到 VRAM，设备计算 C，下载 C，然后 CPU 等待并读取结果。Managed 是另一种按缺页迁移的内存方式，不能把图 B 直接套在每次普通上传或下载上。

## 客体与宿主

客体是运行在 QEMU 虚拟 RV64 CPU 上的 RVOS，包含用户程序、内核驱动、RAM 和页表。宿主是运行 QEMU 的机器；`tgpgpuos/hw/gpgpu/` 里的 C 代码属于 QEMU 进程，保存每张虚拟卡的寄存器、VRAM、命令环和执行状态。RVOS 通过 PCI 设备接口操作它，并不会直接调用宿主 C 函数；一次 CPU MMIO 访问会由 QEMU 路由到设备的 `MemoryRegionOps` 回调。

设备暴露三个 BAR，即 PCI 分配给客体的地址窗口。BAR0 是 1 MiB 控制寄存器，BAR4 是 64 KiB 门铃；BAR2 大小取可配置的 `vram_size`，默认 64 MiB，正式脚本可以配置为 4 GiB，但这不是固定容量。CPU 可以经已映射的 BAR2 访问 VRAM，其中驱动的直接控制窗口是前 16 MiB，而非全容量。设备初始化与窗口注册可读 `tgpgpuos/hw/gpgpu/gpgpu.c` 的 `gpgpu_realize` 和 `gpgpu.h` 的 BAR 常量。

下面是 `gpgpu_realize` 注册三个窗口的原代码。`MemoryRegionOps` 把客体访问交给不同的设备回调，PCI BAR 声明则让 RVOS 在枚举时发现这些窗口。

```c
    /* BAR 0: control registers */
    memory_region_init_io(&s->ctrl_mmio, OBJECT(s), &gpgpu_ctrl_ops, s,
                          "gpgpu-ctrl", GPGPU_CTRL_BAR_SIZE);
    pci_register_bar(pdev, 0,
                     PCI_BASE_ADDRESS_SPACE_MEMORY |
                     PCI_BASE_ADDRESS_MEM_TYPE_64,
                     &s->ctrl_mmio);

    /* BAR 2: VRAM */
    memory_region_init_io(&s->vram, OBJECT(s), &gpgpu_vram_ops, s,
                          "gpgpu-vram", s->vram_size);
    pci_register_bar(pdev, 2,
                     PCI_BASE_ADDRESS_SPACE_MEMORY |
                     PCI_BASE_ADDRESS_MEM_TYPE_64 |
                     PCI_BASE_ADDRESS_MEM_PREFETCH,
                     &s->vram);

    /* BAR 4: doorbell registers */
    memory_region_init_io(&s->doorbell_mmio, OBJECT(s), &gpgpu_doorbell_ops, s,
                          "gpgpu-doorbell", GPGPU_DOORBELL_BAR_SIZE);
    pci_register_bar(pdev, 4,
                     PCI_BASE_ADDRESS_SPACE_MEMORY,
                     &s->doorbell_mmio);
```

代码中的 `s` 是这张卡的设备状态，不是客体驱动持有的 C 指针。BAR0 和 BAR2 声明为 64 位内存 BAR，BAR4 独立承载通知；注册只公布窗口，不执行命令。随后客体给 BAR 分配地址并建立 CPU 映射，读写才会到达对应回调。若设备初始化前的资源检查失败，RVOS 不会获得可用的设备实例。

三个地址路径并列存在，解决的是不同访问者的权限问题，不能串成一次翻译：

| 谁访问什么 | 地址如何到达数据 | 谁检查权限 |
| --- | --- | --- |
| RVOS CPU 读写 BAR | CPU 虚拟地址 → Sv39 → BAR 物理地址 → QEMU MMIO 回调 | CPU 页表与 BAR 窗口 |
| 设备 DMA 读写客体 RAM | IOVA → 按设备 RID 选 IOMMU 上下文与页表 → RAM 物理页 | IOMMU 读/写授权 |
| RV32 Kernel 访问本卡 VRAM | GPUVA → 当前 Context 的 GPUVM 页表 → VRAM 偏移 | GPUVM 的取指/读/写权限 |

例如客体 RAM 与本卡 VRAM 都由宿主进程内存承载，但它们不是同一个地址空间。QEMU 保存 VRAM 的宿主指针 `vram_ptr`；BAR2 偏移只有经过设备回调才落到对应 backing，IOVA 只有经 IOMMU 才能到客体 RAM。相同数值的 CPU 虚拟地址、IOVA 和 GPUVA 可以指向完全不同的地方，不能相互替代。

## 准备资源与地址

向量加的输入 A、B 先在客体 RAM 中，输出 C 需要一块设备可写的 VRAM。KMD 为每块显存分配 BO，记录位置、大小、归属与使用期；再为 Context 预留 GPUVA 区间，并通过 VMA 把该区间绑定到 BO。BO 是存储，GPUVA 是程序使用的地址，VMA/PTE 才让地址指向存储；只做其中一步，Kernel 还不能安全访问。不同 Context 有各自 GPU 地址空间，页表根与映射代次参与解析和隔离。

搬运还需要 DMA 可访问的客体页。普通异步复制可能使用注册且物理连续的 host 区域，也可能使用 KMD staging 页；KMD 通过 `rvos_iommu_map` 把物理页映射成 IOVA，并按方向给设备读或写权限。写完 IOMMU PTE 后，必须经过 `IOTINVAL.VMA` 和 `IOFENCE.C` 确认旧翻译失效。CPU 自己写 staging 走 Sv39，设备稍后访问同一页走 IOMMU，这不是同一条地址链；相关路径见 `rscvos/os/drivers/gpu/rvos/gpgpu_runtime.c` 的 `gpu_dma_bind`。

程序代码也要在设备可取指的位置。当前内置 Kernel 的首次上传发生在 `gpgpu_umd.c` 的 `kernel_launch → kernel_offset` 内：按卡和 Kernel ID 查缓存，未上传则分配控制区 VRAM，用 `gpu_upload` 写入内置 blob，再给当前 Context 建立可执行、可读映射。它不是名为 `module_load` 的独立正式步骤，也不需要 CPU 先等普通输入 H2D 完成才调用 Launch。前提是代码在设备真正执行前就绪；对尚未确认的 VM_BIND，当前 `kernel_launch` 会返回 `NOT_READY`，不会盲目接收依赖它的 DISPATCH。

下面是 `rscvos/os/drivers/gpu/rvos/gpgpu_umd.c` 中完整的 `kernel_offset`，展示首次上传及后续复用同一偏移的两个分支。

```c
static int kernel_offset(GpuDevice *device, u32 kernel_id, u64 *offset)
{
    const GpuKernelBlob *blob;
    size_t size;
    u32 ordinal = gpu_device_ordinal(device);
    if (kernel_id >= GPU_KERNEL_COUNT || !offset) {
        return TGPU_ERROR_INVALID;
    }
    if (!kernel_uploaded[ordinal][kernel_id]) {
        blob = gpu_kernel_blob((GpuKernelId)kernel_id);
        if (!blob || blob->end <= blob->start) {
            return TGPU_ERROR_INVALID;
        }
        size = (size_t)blob->end - (size_t)blob->start;
        kernel_offsets[ordinal][kernel_id] = vram_alloc_ctrl(device, size);
        if (kernel_offsets[ordinal][kernel_id] == VRAM_ALLOC_FAIL) {
            return TGPU_ERROR_NO_MEMORY;
        }
        gpu_upload(device, kernel_offsets[ordinal][kernel_id],
                   blob->start, size);
        kernel_uploaded[ordinal][kernel_id] = true;
    }
    *offset = kernel_offsets[ordinal][kernel_id];
    return TGPU_SUCCESS;
}
```

输入是设备、内置 Kernel ID 和输出偏移指针；无效 ID、空 blob 或分配失败都在提交前返回。`kernel_uploaded` 按卡和 ID 缓存写入结果，后续 Launch 只取同一个设备偏移。`gpu_upload` 是 CPU 逐字写 BAR2 的 MMIO 路径，函数尾有 `mmio_mb()`，不是把程序字节装进 H2D DMA payload。当前 Context 还需 RX 映射，设备执行时才能合法取指。

```text
首次 Launch：查缓存未命中 → vram_alloc_ctrl 分配 → BAR2 MMIO 写 blob
后续 Launch：查同卡同 Kernel ID 缓存 → 复用已有代码偏移
两者共有：必要时建立当前 Context 的 RX 映射 → DISPATCH 进入 Stream 队列
设备执行：等待前序 Stream 依赖满足，再按 DISPATCH 取指
```

这四行分别是代码放置、地址授权和命令执行，不能压成一条“上传 Kernel 的 DMA 命令”。若另行设计“用 DMA 搬程序”，它仍需与 DISPATCH 建立先后关系，但这不是当前正式内置 Kernel 装载路径。CPU 可以提前接受带有 Stream 依赖的 Launch，而设备不能在输入 H2D 尚未完成时实际读取 A、B。`kernel_launch` 对未确认的 VM_BIND 则明确拒绝提交。

## 命令怎样到达

资源准备好后，客体驱动要告诉设备“做哪件事”。一条 `GPGPUCommand` 固定 64 字节，放在本卡 VRAM 的环槽内；它是说明书，不是待搬的大块数据。复制和计算复用同一结构，但字段解释由 opcode 决定：

| 字段 | `GPGPU_CMD_DMA` | `GPGPU_CMD_DISPATCH` |
| --- | --- | --- |
| `kernel_addr` | 设备访问 RAM 的 IOVA | Kernel 程序的 GPUVA |
| `kernel_args` | VRAM 字节偏移 | 参数区的 GPUVA |
| `grid_dim` | 搬运长度（1D 的第 0 项） | Grid 三维布局 |
| `block_dim` | 不承载普通 1D DMA 的线程布局 | 每个 Block 的线程布局 |
| `flags` | 方向位决定是否从 VRAM 读 | Context 与 GPUVM 等命令标志 |

H2D 和 D2H 的 opcode 都是 `GPGPU_CMD_DMA`；D2H 设置 `GPGPU_CMD_FLAG_DMA_FROM_VRAM`，H2D 不设置。描述符初始的 RAM 地址在提交前由 `gpu_dma_prepare_leaf → gpu_dma_bind → rvos_iommu_map` 转成 IOVA，写入的是 wire 副本的 `kernel_addr`。表里的 GPUVA 则留给计算指令访问 VRAM，不能把 DMA 的 IOVA 或 VRAM offset 当成它。

下面是 `rscvos/os/drivers/gpu/rvos/gpgpu_runtime.c` 中 `gpu_submit_batch_locked` 的连续源码片段。它从循环内的环槽上传处开始，接着给批次 Fence 记录末条命令的 seqno、设备、代次、引擎、Context 与状态，再发布 TAIL 和门铃。前面的批量验证、DMA 准备与 Trace 记账见同一函数。复制工作使用 Copy Ring，计算工作使用 Compute Ring。

```c
        gpu_upload(gpu, submit_offset +
                   (*submit_tail & (GPU_RING_ENTRIES - 1)) * GPGPU_CMD_SIZE,
                   &command, sizeof(command));
        (*submit_tail)++;
        last_seqno = command.seqno;
    }

    pending_seqno = last_seqno;
    gpu_state.submitted += count;
    fence->seqno = last_seqno;
    fence->device = gpu;
    fence->generation = gpu_state.generation;
    fence->engine = copy_engine ? GPGPU_ENGINE_COPY : GPGPU_ENGINE_COMPUTE;
    fence->context_id = commands[count - 1].flags &
                        GPGPU_CMD_CONTEXT_MASK;
    fence->status = 0;
    mmio_write32(control_base + (copy_engine
        ? GPGPU_REG_COPY_RING_TAIL : GPGPU_REG_RING_TAIL), *submit_tail);
    mmio_release();
    mmio_write32(doorbell_base + (copy_engine
        ? GPGPU_DOORBELL_COPY_SUBMIT : GPGPU_DOORBELL_SUBMIT),
        *submit_tail);
    return 0;
```

循环按环槽上传每条 64 字节命令并推进软件尾指针，循环结束后为这一批次填好 Fence 字段。`gpu_upload` 逐字写 BAR2 环槽，并在函数尾执行 `mmio_mb()`。驱动随后写 BAR0 的 TAIL，以 `mmio_release()` 排序，再写 BAR4 门铃。门铃让 QEMU 安排后续处理，返回时数据搬运或 Kernel 仍可能在进行。屏障建立当前提交路径所需的访问顺序。RING_CTRL 在环准备或复位路径配置，批量提交此处发布的是 TAIL 与门铃。

设备只在没有待续命令时才从环里取新槽：空环直接返回，有 active continuation 则复用保存的 outer 命令。下面是 `tgpgpuos/hw/gpgpu/gpgpu.c` 的 `gpgpu_ring_process_one` 中“取新槽”分支内的连续摘录，不是完整函数；它从显存中读 64 字节，并建立后续可能继续执行的状态。

```c
        offset = s->ring.base +
            ((s->ring.head & (s->ring.size - 1)) * GPGPU_CMD_SIZE);
        memcpy(&command, s->vram_ptr + offset, sizeof(command));
        gpgpu_command_from_le(&command);
        indirect = command.opcode == GPGPU_CMD_INDIRECT;
        if ((!indirect && !gpgpu_command_valid(&command, false)) ||
            (indirect && !gpgpu_indirect_valid(&command)) ||
            command.seqno <= s->ring.last_seq) {
            s->ring.fault_seq = command.seqno;
            s->ring.head++;
            s->global_status &= ~GPGPU_STATUS_BUSY;
            s->global_status |= GPGPU_STATUS_READY;
            gpgpu_raise_error(s, GPGPU_ERR_BAD_ABI | GPGPU_ERR_RING_FAULT);
            return false;
        }
        s->ring.last_seq = command.seqno;
        *continuation = (GPGPURingContinuation) {
            .active = true,
            .indirect = indirect,
            .outer = command,
        };
        continuation->trace_outer_valid = gpgpu_trace_snapshot_outer(
            s, command.seqno, &continuation->trace_outer);
```

输入是环基址、HEAD、大小和显存中的描述符；校验还会在后续具体命令执行时继续进行。非法描述符由独立错误分支消费，记录 fault seqno 并报告错误，不推进成功完成水位。有效命令先保存在 continuation 中，因此 RUNNING 或可恢复 WAITING 可以回到同一命令而不误取下一槽。真正终结后才消费该命令；HEAD、成功水位和 IRQ 分别代表消费位置、成功状态和通知，不能互替。

## COPY 数据搬运

上传 A、B 时，CPU 先把输入写入客体 RAM，设备随后执行 H2D。比如 IOVA `0x100000000` 指向已授权的 staging 页，VRAM 目标偏移为 `0x2000`；`pci_dma_read` 站在设备视角“读主存”，经 IOMMU 找到 RAM，再写入 `vram_ptr + 0x2000`。下载 C 时方向反过来，设备用 `pci_dma_write` 经 IOMMU 写权限把 VRAM 内容送回 RAM。CPU 经 BAR2 访问同一 VRAM 偏移是另一条路径，不经过这次 PCI DMA。

```text
H2D：客体 RAM → pci_dma_read（IOMMU）→ QEMU 设备暂存 → memcpy → VRAM
D2H：VRAM → memcpy → QEMU 设备暂存 → pci_dma_write（IOMMU）→ 客体 RAM
```

这里的“QEMU 设备暂存”是一次 `gpgpu_dma_transfer` 内的宿主缓冲区，不是 KMD 为用户复制分配的 staging 页。两个方向都先核对 VRAM 范围，最多按 64 KiB 一块推进；下面保留 `tgpgpuos/hw/gpgpu/gpgpu.c` 的完整函数，能看到方向、失败和统计如何共用一个生命周期。

```c
static bool gpgpu_dma_transfer(GPGPUState *s, uint64_t guest_addr,
                               uint64_t vram_offset, uint32_t size,
                               bool from_vram)
{
    const uint32_t chunk_size = 64 * KiB;
    uint8_t *buffer;
    uint32_t done = 0;
    MemTxResult tx_result = MEMTX_OK;

    if (vram_offset > s->vram_size ||
        size > s->vram_size - vram_offset) {
        return false;
    }

    buffer = g_malloc(MIN(size, chunk_size));
    while (done < size) {
        uint32_t bytes = MIN(size - done, chunk_size);

        if (from_vram) {
            gpgpu_vm_access_lock_all(s);
            memcpy(buffer, s->vram_ptr + vram_offset + done, bytes);
            gpgpu_vm_access_unlock_all(s);
            tx_result = pci_dma_write(PCI_DEVICE(s), guest_addr + done,
                                      buffer, bytes);
        } else {
            tx_result = pci_dma_read(PCI_DEVICE(s), guest_addr + done,
                                     buffer, bytes);
            if (tx_result == MEMTX_OK) {
                gpgpu_vm_access_lock_all(s);
                memcpy(s->vram_ptr + vram_offset + done, buffer, bytes);
                gpgpu_vm_access_unlock_all(s);
            }
        }
        if (tx_result != MEMTX_OK) {
            break;
        }
        done += bytes;
    }
    g_free(buffer);

    if (tx_result != MEMTX_OK) {
        return false;
    }
    if (from_vram) {
        s->perf.dma_from_vram_bytes += size;
    } else {
        s->perf.dma_to_vram_bytes += size;
    }
    return true;
}
```

`guest_addr` 是送进 PCI DMA API 的 IOVA，`vram_offset` 是本卡显存内部偏移。`from_vram` 选 D2H 时先取 VRAM，再写客体 RAM；H2D 则先确认 DMA 读成功，才改 VRAM。缓冲区在本函数内申请并释放，失败不会把整个长度计入成功字节数。若后续块失败，先前写成的块不会自动回滚；环描述符本身仍是 BAR2 MMIO 写入，不属于这个 payload DMA。

KMD 对普通异步复制还要区分 direct 与 staging：注册且物理连续的 host 区域可直接进入 DMA，其他区域走暂存页。H2D staging 先 `copy_from_user`；D2H staging 要等这笔复制自己的 Fence 完成，再 `copy_to_user`。因此“设备搬完”和“应用缓冲区已有结果”之间可能还有一次收尾，不应把 QEMU 的局部 `buffer` 与 KMD staging 混为一谈。

以一个元素从 10 变成 20 为例，普通 VRAM 对象不会因为 CPU 写 RAM 就自动同步。顺序如下，数字表示同一份逻辑数据在两处的不同副本：

```text
CPU 写入： RAM=10，VRAM=旧值或未初始化
H2D 完成：RAM=10，VRAM=10
Kernel 写入：RAM=10，VRAM=20
D2H 完成：RAM=20，VRAM=20（staging 还需完成应用缓冲区回拷）
```

因此 A、B 的 H2D 必须在读取它们的 Kernel 真正执行前完成，C 的 D2H 必须在 CPU 读 C 前完成。Stream 顺序或跨 Stream Event 可以在任务仍异步排队时表达前一项完成后再运行下一项，不等于每次 Launch 前都由 CPU 阻塞等待。CPU 对完成水位做 acquire 只限制“先看完成、再读 RAM”的顺序；它不把 VRAM 内容搬回 RAM，更不代替 D2H 自身 Fence 和可能的用户缓冲区回拷。

## COMPUTE 与代码

上传输入后，`kernel_launch` 校验 Context、Stream、参数 BO 与偏移，并将 Grid/Block 写入命令；设备在执行前检查布局是否合法。参数地址是该设备对象的 GPUVA 加 offset，不是交给 QEMU 的应用栈指针。它确认所需 VM_BIND 已被确认，必要时取得 Managed lease 并给程序建 RX 映射，然后构造 `DISPATCH` 入 Stream 软件队列。接受请求只说明工作已排队；调度器稍后把描述符送入 Compute Ring，QEMU 校验后才进入执行。`shared_mem_size` 在这里是请求字段，不能据此宣称正式 RV32 后端已经有完整 CTA shared/Barrier 执行闭环。

普通 DISPATCH 进入 `gpgpu_core_start_kernel` 的 RV32 软件 SIMT 路径。一个 Warp 有 32 个 lane，每个 lane 有自己的寄存器和 PC；`min-PC` 选择当前同址的活跃 lane 组发射指令。分支后各 lane 可走不同 PC，是否再相遇由实际控制流决定。完整的 CTA shared/Barrier 闭环只在 `examples/tutorial/reference/device/tu_cta.c`，不能归给当前正式 RV32 后端。

Scoreboard 阻止尚未就绪的 RAW/WAW 依赖，等待时 Worker 可切换到其他 Warp slot。Load 在 issue 时读值，但目标寄存器要等 `ready_cycle` 对应的 completion 才写回；旧 slot 或 reset 代次的结果不能写入新工作。`-M rscvos,model-clock-hz=500000000` 为各 hart 和 GPU 指定同一个 500 MHz 名义模型频率，此时一个模型 cycle 可换算为 2 ns；默认 1 GHz 则为 1 ns。该换算不改变软件调度周期、宿主执行速度或独立的 10 MHz `mtime` 时基，也不代表物理 GPU 的 SM、硬件线程或实测 DRAM 延迟。第 07 章会从基本指令推进继续展开这些软件状态。

Host Fast 是同一条 DISPATCH 合同下的另一种执行方式：`shared_mem_size` 中的 Fast magic 选择 QEMU 进程里的宿主 C 算子，并非 `flags` 或一个上传到 VRAM 的 C 函数。它仍经过命令、参数和 GPUVM 权限/范围检查，`fast_map` 才取得可用的宿主指针；算子可 inline 或交给 Host Worker，完成后仍走原有 Fence/错误路径。Host Fast 也使用公共的 `kernel_offset` 和代码 EXEC 映射准备，但真正运算不解释这些 RV32 字节；它不接 RV32 Managed fault 恢复，也没有 RV32 Cycle 事件。

设备怎样选两条路径，可从 `tgpgpuos/hw/gpgpu/gpgpu.c` 的完整 `gpgpu_execute_current` 看出。`started` 标明同一命令是否已启动；后续轮询不是重新提交一条 DISPATCH。

```c
static int gpgpu_execute_current(GPGPUState *s, bool started)
{
    bool is_fast = (s->kernel.shared_mem_size & GPGPU_FAST_KERNEL_MASK) ==
                   GPGPU_FAST_KERNEL_MAGIC;
    int result;

    if (is_fast) {
        if (!started) {
            s->fast_async.started_ns =
                qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
            result = gpgpu_fast_start_kernel(s);
        } else {
            result = gpgpu_fast_poll_kernel(s);
        }
        if (result == GPGPU_EXEC_DONE || result == GPGPU_EXEC_FAILED) {
            s->perf.commands++;
            s->perf.fast_commands++;
            s->perf.exec_ns += qemu_clock_get_ns(QEMU_CLOCK_REALTIME) -
                               s->fast_async.started_ns;
            s->fast_async.started_ns = 0;
        }
        return result;
    }
    result = started ? gpgpu_core_poll_kernel(s)
                     : gpgpu_core_start_kernel(s);
    if (result == GPGPU_EXEC_DONE || result == GPGPU_EXEC_FAILED) {
        s->perf.commands++;
        s->perf.rv32_commands++;
        s->perf.exec_ns += qemu_clock_get_ns(QEMU_CLOCK_REALTIME) -
                           s->warp_scheduler.dispatch_started_ns;
        s->warp_scheduler.dispatch_started_ns = 0;
    }
    return result;
}
```

输入是设备当前 Kernel 状态和是否已启动的标志，返回 DONE、FAILED 或尚未终结的状态。Fast magic 只选择执行后端，不能绕过先前的命令校验。两个分支只在终态累加命令数和宿主耗时，避免轮询一次就重复记一条命令。`exec_ns` 来自 QEMU 宿主时钟，不能当物理 GPU 周期或吞吐率。

真实 CUDA 的 `<<<...>>>` 是 launch 语法，首次调用可能伴随初始化、懒加载或 PTX JIT，并非“每次 launch 都由 CPU 编译 SASS”。PTX 是虚拟 ISA，工具链或驱动可把它生成目标 GPU 的 cubin/本机码，GPU 执行的不是 PTX 文本；也不能说真实系统绝不加载模块。这里仅作边界对照，RVOS 正式内置 blob 的首次 `gpu_upload` 是本项目自己的路径。可参看 [NVIDIA PTX 说明](https://developer.nvidia.com/blog/understanding-ptx-the-assembly-language-of-cuda-gpu-computing/) 与 [CUDA Lazy Loading](https://docs.nvidia.com/cuda/cuda-programming-guide/04-special-topics/lazy-loading.html)。

(host-fast-avx2)=
## Host Fast与AVX2

Host Fast 在宿主 CPU 上可使用 SIMD：一条指令处理多个浮点数，不是创建多个 RV32 lane。`__m256` 宽 256 位，容纳八个 FP32，因此一次向量运算可推进八个独立输出列。正式函数名带 AVX2 且标记 `target("avx2")`；下列浮点 intrinsic 本身已有 AVX 对应指令，不必把每个都称为 AVX2 新指令。指令归属可核 [Intel Intrinsics Guide](https://www.intel.com/content/www/us/en/docs/intrinsics-guide/index.html) 与 [Intel 编译器说明](https://www.intel.com/content/dam/develop/external/us/en/documents/cpp_compiler_classic.pdf)。

以 GEMV 的一行为例，`y[j] = Σ(k) x[k] × W[k,j] + bias[j]`，权重 W 按 K×N 的行顺序存放。固定一个 k，`W[k,j..j+7]` 连续，于是广播同一个 `x[k]`，分别乘这八个权重并更新八列的部分和。八个向量元素各自沿 K 累加，不是在这八列之间做水平求和。

下面是依据 `tgpgpuos/hw/gpgpu/gpgpu_fast.c` 计算关系写的说明性重写，不是原函数连续源码或完整热循环。它预设宿主支持指令、范围有效、`j+8<=N` 且输入输出不重叠。正式路径由 `fast_gemm_impl` 在热循环前经 `fast_f32_map`/`fast_map` 核对 GPUVM 范围与权限并取得宿主指针，不是每一轮 K 累加都重新查 GPUVM。

> **示意片段**：AVX2 八列累加示意，省略正式 `fast_gemv_tile_avx2_64_kblock` 的 64 列分块、对齐分支与尾列处理。

```c
__attribute__((target("avx2")))
static void explain_eight_columns(const float *x, const float *w,
                                  float *y, const float *bias,
                                  uint32_t K, uint32_t N, uint32_t j)
{
    __m256 acc = _mm256_setzero_ps();
    for (uint32_t k = 0; k < K; k++) {
        __m256 input = _mm256_set1_ps(x[k]);
        __m256 weight = _mm256_loadu_ps(w + (uint64_t)k * N + j);
        acc = _mm256_add_ps(acc, _mm256_mul_ps(input, weight));
    }
    if (bias)
        acc = _mm256_add_ps(acc, _mm256_loadu_ps(bias + j));
    _mm256_storeu_ps(y + j, acc);
}
```

`set1` 复制 `x[k]` 到八个位置，`loadu` 读八个可非对齐但必须合法的权重，乘、加更新八列。bias 在 K 循环后才加，`storeu` 写八列结果；不足八列必须走尾部，非对齐读取并不允许越界。示例明确写乘法再加法，不声称执行 FMA，也不承诺未知编译配置下的逐位结果。

正式 `fast_gemv_tile_avx2_64_kblock` 用八个向量累加器一次覆盖 64 列，并把 K 轴每 128 项分块。块内重复广播输入、读取连续权重、更新八组部分和；块尾保存部分和，下一块再读入。这样避免每个 k 都把同一输出反复从内存取回，但没有改变每列沿 K 累加的基本计算关系。

完整 64 列之后，通用向量块处理剩余列，最后不足八列走标量。满足 `aligned_64` 才用对齐 load/store，否则用 `loadu/storeu`，但非对齐并不允许越界。x86 且 GCC/Clang 的分支会检测宿主 AVX2，不能使用就回到标量 C；“标量源码”不保证编译器绝不自动向量化。

Gate/Up 则把一次广播的输入送往两组权重，分别累加后按列求 `SiLU(gate) × up`。它复用的是输入加载，不是把两套权重合并为同一组输出。融合 down pair 路径一次覆盖 32 列，gate/up 共八个向量累加器，不套 GEMV 的 64 列块。激活阶段的逐列 `expf` 也不能误写成这里的向量乘加已经加速它。

“向量寄存器有多少”还要给出架构和模式，不能把名称当成互不重叠的物理寄存器池：

| x86-64 架构视图 | 可见编号与宽度 | 一次容纳的 FP32 |
| --- | --- | --- |
| 传统 SSE | XMM0–15，128 位 | 4 个 |
| AVX/AVX2 的 VEX 编码 | YMM0–15，256 位 | 8 个 |
| AVX-512 的 EVEX 编码 | ZMM0–31，512 位 | 16 个 |

同编号的 XMM、YMM、ZMM 低位重叠，不能把表中数量相加；EVEX 还能寻址扩展的 XMM/YMM16–31。32 位模式下传统 SSE/AVX 常见可见编号为 0–7，实际可用还取决于 CPU 与 OS 的状态管理支持。这里数的是软件可见的架构寄存器，不是处理器内部的物理重命名槽；本项目没有 AVX-512 后端。详见 [Intel SDM 第 1 卷](https://cdrdv2-public.intel.com/843827/253665-sdm-vol-1-dec-24.pdf) 与 [Intel 扩展状态说明](https://www.intel.com/content/dam/develop/external/us/en/documents/319433-024-697869.pdf)。

## GPUVM 与访问权

Kernel 使用 GPUVA 访问程序、参数和输入/输出 BO。设备用当前 Context 的 GPUVM 两级页表把 GPUVA 译成 VRAM 偏移，取指要求 X，Load 要 R，Store 要 W；同数值地址在另一个 Context 下可能映到别的 BO。GPU 页是 64 KiB，TLB 缓存还须匹配 Context 与映射代次。修改 PTE 后要失效旧 GPU TLB 项，再允许依赖新映射的工作执行；VM_BIND 先做软件预检，但不承诺意外硬件发布失败能完整回滚。源码入口可从 `tgpgpuos/hw/gpgpu/gpgpu_vm.c` 的翻译/失效与 `rscvos/os/drivers/gpu/rvos/gpgpu_umd.c` 的 VM_BIND 连着看。

BAR0 控制回调和 BAR2 显存窗口回调都属于同一张卡的 `GPGPUState`，但承担不同工作。CPU 写 BAR0 的 GPUVM 控制寄存器会要求设备清除缓存的地址翻译；CPU 经 BAR2 访问显存 backing，不经过设备执行器的 GPU TLB，也不存在“BAR2 自带一张 TLB”。GPU TLB 缓存的是当前 Context、GPUVA 页到 VRAM 偏移及权限的翻译，供设备侧 RV32 访存复用。

例如同一 Context 的 GPUVA `0x200000` 原先映向 VRAM 偏移 `0x10000`，随后 PTE 改成偏移 `0x50000`；三个地址均按 64 KiB 页对齐。若只写新 PTE，旧 TLB 项仍可能命中 `0x10000`，所以修改映射后还要针对该 Context 和这一页发失效。以 `gpu_vm_range_invalidate(gpu, context_id, 0x200000, 1)` 为例，客体在 `rscvos/os/drivers/gpu/rvos/gpgpu_runtime.c` 中先验证范围，再执行如下原代码的完整加锁/发布段；这里省略的是函数前面的参数检查。

```c
    flags = spin_lock_irqsave(&vm_mmio_lock);
    mmio_write32(control_base + GPGPU_REG_VM_CONTEXT_SELECT, context_id);
    mmio_write32(control_base + GPGPU_REG_VM_INVALIDATE_START,
                 (u32)va_start);
    mmio_write32(control_base + GPGPU_REG_VM_INVALIDATE_PAGES, page_count);
    mmio_release();
    mmio_write32(control_base + GPGPU_REG_VM_INVALIDATE,
                 GPGPU_VM_INVALIDATE_RANGE);
    mmio_mb();
    spin_unlock_irqrestore(&vm_mmio_lock, flags);
    return 0;
```

锁保证这组多寄存器参数不被另一位提交者交错改写，三个参数寄存器的 BAR0 偏移分别是 `0x700`、`0x728`、`0x72c`。`mmio_release()` 对应 RISC-V 的 `fence rw, ow`，先排列参数写，再以普通 32 位 MMIO store 写 BAR0 `0x714` 的失效控制寄存器，值 `GPGPU_VM_INVALIDATE_RANGE` 为 2。此处的 store 可理解为通常的 `sw`，并非一条专用的“GPU TLB 失效指令”，也不指定某个反汇编寄存器编号。尾部 `mmio_mb()` 对应 `fence iorw, iorw`；真正触发设备清理的是前面的控制寄存器写，屏障负责排序。

```text
CPU 写 BAR0 + 0x714，值 2 → gpgpu_ctrl_write 识别范围失效
  → gpgpu_vm_invalidate_range 按 Context 和 GPUVA 页范围查设备 TLB
  → 匹配项及各 Worker TLB 项的 valid 清为 false
  → Host Fast 映射缓存同步失效，下次访问重新读 GPU PTE
```

设备在 `gpgpu_vm.c` 中按 Context 和页号筛选有效项，并清掉设备 TLB 与已初始化 Worker 的匹配项。它随后让对应 Host Fast 映射缓存失效，避免宿主快速路径继续复用旧指针；下次相关 GPUVA 访问须重新翻译并检查 PTE。这个操作不清空 VRAM，也不删除刚写入的 PTE；它只撤掉旧翻译的缓存副本。CPU TLB 与 IOMMU IOTLB 仍各有自己的失效办法，下面的对照继续区分它们。

三套页表各有自己的旧翻译清理动作：CPU Sv39 用 `sfence.vma`，IOMMU 用 `IOTINVAL.VMA + IOFENCE.C`，GPUVM 用 GPU TLB 失效。它们目的相近，作用对象却不同；清 GPU TLB 不会替 CPU 清 CPU TLB，也不会替设备清 IOTLB。命令发布、完成后读取、数据副本更新和页表失效也各解决一件不同的事：

| 问题 | 必要动作 | 不负责什么 |
| --- | --- | --- |
| CPU 如何发布命令 | 先写完整描述符，再按 MMIO 屏障与 release 顺序发布 TAIL/门铃 | 不代表设备已执行完成 |
| CPU 如何安全读完成后的 RAM | 核对自己的 Fence，再 acquire，随后读结果 | 不刷出 VRAM 数据，也不自动 D2H |
| RAM 与 VRAM 哪份数据更新 | H2D、Kernel、D2H；有 staging 时还需用户缓冲区回拷 | 不自动改 CPU/IOMMU/GPU 页表 |
| 新 PTE 如何取代缓存旧翻译 | 对相应 CPU TLB、IOTLB 或 GPU TLB 做失效与确认 | 不复制业务数据 |

普通 VRAM 对象仍靠显式 H2D/D2H 更新副本，Managed 才由软件缺页迁移接管其中的搬运。这个对照也说明：一个 fence 或 TLB 失效动作不能包办整个“数据一致性”过程。接下来只看 Managed 块怎样交接访问权。

Managed 则把这种搬运改为软件按需交接。一个 Managed 块是 64 KiB，对应 16 个 4 KiB CPU 页；`CPU_RESIDENT` 时 CPU PTE 指 RAM，GPU PTE 是缺页标记。GPU 工作开始 lease 时，KMD 撤 CPU 用户映射并做 `sfence.vma`，但不立刻全量上传。此时 CPU 已不能继续按旧 PTE 访问，GPU 第一次访问则会触发受控缺页。

RV32 首次访问该块时，Warp 保留 fault 原 PC 与 lane mask，进入 WAITING。KMD 校验 Context、地址、权限和代次后，经独立 MMIO DMA 控制路径搬 64 KiB H2D。数据到位才发布 GPU PTE、失效 GPU TLB，再 RESUME 原指令；迁移不能排在正等 fault 解除的同一 Ring 后面。这条恢复只适用于当前受控 RV32 路径，Host Fast 不接它。

CPU 随后再访问会因旧 CPU PTE 已撤销而进入 CPU 缺页处理。KMD 先等所属 Context 的在途 GPU 工作；若块仍为 `CPU_RESIDENT`，只恢复 CPU PTE，无须 D2H。若已到 `GPU_RESIDENT`，先撤 GPU 映射并失效，再把 64 KiB 回迁 RAM，恢复 16 个 CPU PTE 与 `sfence.vma`，让 CPU 原指令重试。这里没有 CPU/GPU 硬件 cache snoop，也不保证任意宿主线程并发访问都自然同步。

```text
CPU→GPU：撤 CPU 映射/失效 → RV32 fault → H2D 64 KiB → 发布 GPU 映射/失效 → RESUME
GPU→CPU：CPU fault → 等该 Context 工作；CPU_RESIDENT 仅恢复 CPU 映射
                         GPU_RESIDENT 撤 GPU 映射/失效 → D2H 64 KiB
                                      → 恢复 CPU 映射/失效 → 原 CPU 访问重试
```

上行保留 RV32 原 PC，待映射修复后重试原指令；它不同于 CTA Barrier 抵达后推进 PC 的等待。下行的 `CPU_RESIDENT` 是真正的免下载捷径，不能把所有 CPU 回访都写成 D2H。迁移或失效失败的 Managed 块可能标为 `POISONED`，这与普通 DMA/IOMMU 回收的 quarantine/fail-stop 是不同状态。两者都不能仅凭超时就认定设备已停或内存可释放。

## 完成与故障

设备可以先接受命令，再逐步运行。COPY 或 COMPUTE 真正成功终结时才发布对应引擎的完成水位，客体 Fence 用设备、引擎、seqno 和 reset 代次辨认自己的工作；需要通知时设备可发 IRQ，RVOS 经 PLIC 处理并 ACK。IRQ 是提醒“去查看”，不代替完成状态；错误命令记录 fault seqno/状态，不把它伪装成成功。`GPGPU_EXEC_WAITING` 的 Managed fault 保留 continuation 等待修复与 RESUME，RESUME 本身也不是 Kernel 成功。

CPU 看到自己的 Fence 成功后用 acquire 约束后续 RAM 读取，但 D2H staging 仍需由 KMD 在该复制自身 Fence 完成后回拷到用户缓冲区。普通对象若只有 Kernel 写了 VRAM、没有 D2H，CPU 读到的 RAM 副本仍旧。异步工作持有 BO、staging 页、IOVA 与映射，API 返回时不能释放；底层 `gpu_dma_retire` 负责相应 IOVA 的解除，KMD finalizer 处理复制回拷和引用。失败回收必须先确认工作完成或设备可靠停止，再撤映射、确认翻译失效、释放 backing；超时不等于停机。

最后把一条应用路径连起来，箭头表示先后依赖，不要求 CPU 在每个箭头前都阻塞：

```text
CPU 在 RAM 准备 A、B
  → H2D(A/B) 经 IOMMU 把输入写入 VRAM
  → DISPATCH 通过 GPUVM 读 A/B、写 C
  → D2H(C) 经 IOMMU 把结果送回 RAM
  → 等 D2H 自身 Fence，必要时完成 staging→用户缓冲区回拷
  → CPU 读取 C
```

如果链中出错，先分清是命令校验、IOMMU 的 RID/IOVA/权限、GPUVM 的 Context/GPUVA/权限，还是可恢复 Managed 缺页。IOMMU 故障队列是诊断，不是成功回执；设备报错也不自动证明所有在途 DMA 都停止。Timeline Trace 用宿主 `host_ns` 观察提交、执行、Fence 与 IRQ；Cycle Trace 只记录 RV32 Worker/Warp/PC 的软件模型周期，Host Fast 不补造 RV32 Cycle。下一步沿 [第 07 章](07-rv32-simt.md) 实现配套 U06，本章没有改变任何程序 UNIT 或运行配置。
