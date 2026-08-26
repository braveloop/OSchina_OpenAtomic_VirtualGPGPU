# QemuCamp RV64OS GPGPU

这是一个运行在 QEMU RISC-V `quard-star` 平台上的可验证 GPGPU 全栈原型。项目以
自研 **RVOS** 为实际 guest OS，在不依赖 Linux GPU 驱动和 CUDA Runtime 的条件下，
贯通：

```text
ROM Loader → OpenSBI → RVOS → UMD → RVOS KMD → PCIe/MMIO
           → GPGPU 两级页表/context TLB → command ring
           → RV32 SIMT/fast kernel → IRQ/fence
           → Qwen2-0.5B FP32 decode
```

项目重点不是模拟某一款 NVIDIA 或 AMD GPU 的寄存器，而是把现代 GPGPU 驱动中最关键的
对象、同步、地址空间、错误恢复和性能归因机制，收敛为一套可以从源码重建、逐层测试的
RVOS 原生实现。

## 1. 核心成果

### 1.1 从设备模型到模型推理的完整闭环

- 在 QEMU 10.2.50 中实现 PCI GPGPU 设备，包含 BAR/MMIO、4 GiB 稀疏 VRAM、
  PCI DMA、INTx、command ring、doorbell、fence、watchdog、reset 和性能计数器。
- RVOS 原生实现 PCI ECAM 枚举、BAR 分配、Sv39 MMIO 映射、PLIC IRQ、KMD、
  UAPI 和轻量 UMD，不依赖 Linux DRM、`libcuda.so` 或 ROCm。
- RV32 SIMT 解释器执行基础 kernel；FP32 fast-kernel 后端执行数值等价的模型热点，
  最终运行 Qwen2-0.5B-Instruct 的 24 层 Transformer 和设备端 argmax。

### 1.2 具有工程语义的提交与恢复路径

命令不是通过“写寄存器后一直轮询”完成，而是沿以下路径流动：

```text
UMD request
  → KMD检查任务所有权、handle代际和GPUVA权限
  → 填写64字节descriptor并发布ring tail
  → BAR4 doorbell
  → 设备异步消费64项VRAM ring
  → GPU页表翻译并执行DMA/kernel
  → 先写completion和error，再推进fence
  → INTx → PLIC → RVOS ISR
  → Blocked任务按seqno转回Ready
```

ring 的 head/tail 使用单调序号；descriptor 发布与消费使用 acquire/release 顺序；
超时触发 reset generation 更新，旧 fence 会返回明确错误，不能错误匹配新一代提交。
这条路径同时覆盖正常完成、ring wrap、非法命令、page fault、hang、reset 和伪中断。
BAR0 的 64 位计数器分别记录命令类型、DMA 字节、doorbell、执行时间、融合次数、
TLB hit/miss/page walk、范围失效和 VM fault，使协议、算子与地址翻译开销可以分层归因。

### 1.3 KMD 管理的 GPUVA、两级页表和异步 VM_BIND

地址管理不再把 VRAM offset 直接暴露给普通用户任务：

- 每个 context 拥有独立 GPUVA 空间、两级页表和代际号；系统 context 为 0，
  用户 context 为 1–8。
- GPGPU 使用独立于 CPU Sv39 的 32 位两级页表：`L1[31:24] → L2[23:16]
  → page offset[15:0]`。L1/L2 各 256 项；L1 PDE 保存 `VALID + L2 table base`，
  L2 leaf PTE 保存 `VALID/LEAF/R/W/X + physical VRAM page`，数据页为 64 KiB。
- 16 项全相联 GPU TLB 使用
  `{context_id, generation, VPN}` 标签，并检查 R/W/X 权限。
- 取指、kernel args、RV32 load/store 以及 fast-kernel 参数访问统一经过 GPUVM；
  DMA offset 只保留为 KMD 受控的数据搬运和页表后端。
- GPUVA manager 使用区间 treap 管理 reservation 和 VMA，支持 first-fit 空洞复用、
  fixed reserve、VMA split/merge、部分 unmap 和 protect。
- VA reservation、物理 BO、VMA mapping 三种生命周期相互独立，避免“释放虚拟地址
  等于立刻销毁物理对象”的耦合。
- 一批 VM_BIND 最多包含 32 项 map/unmap/protect，并携带输入、输出 timeline fence。
  KMD 先在 shadow VMA 树中完成整批验证和页表页预分配，成功后才一次发布 PTE、
  合并失效范围并执行一次 range TLB invalidate；失败时不改变已发布地址空间。
- GPUVM、页表页/BO allocator 和 selector 式 VM MMIO 窗口均使用 IRQ-safe spinlock；
  context 销毁时回收 VMA、BO、L2 和 root 页表页。

这里借鉴的是 DRM GPUVM、异步 VM_BIND、NVIDIA UVM TLB batching 和 AMDGPU VMID
背后的工程原则，不是复制这些驱动的 ABI 或硬件页表格式。

### 1.4 SIMT、算子与 Transformer 图优化

设备侧包含 RV32I/M/F warp/lane 解释执行、active mask、min-PC 分歧调度、
shuffle 和线程/线程块索引。基础 kernel 覆盖 GEMM、RMSNorm、RoPE、Softmax、
QK/PV attention、SiLU、逐元素运算、embedding 和 argmax。

Qwen 热点进一步形成 18 个 FP32 fast-kernel ABI，其中主要融合边界包括：

- GEMM + bias/residual；
- SwiGLU 与 gated MLP；
- Q/K/V projection；
- KV append；
- attention decode。

一次 decoder layer 的设备命令经历 `25 → 15 → 12 → 10` 的收敛过程，最终较基础图
减少 60% 提交；Gated MLP 融合避免 `50,429,952` 字节中间 VRAM 流量。fast-kernel
并未使用预置 token 或跳过模型层，而是在设备后端读取相同 VRAM 权重和参数，保持严格
FP32 累加顺序，再由真实 LM head 与 argmax 生成 token。
BAR2 使用 `MAP_NORESERVE` 保留稀疏地址空间，模型权重以文件后备映射直接进入 VRAM；
fast-kernel 使用常驻 worker pool，避免每条模型命令反复创建线程或复制完整权重。

## 2. 以 KMD 为核心的系统架构

RVOS KMD 是整个项目的控制面，而不是一层简单的 MMIO 包装。它负责五类关键工作：

1. **设备生命周期**：完成 PCI ECAM 枚举、BAR size probe 与分配、Bus Master 使能、
   BAR 映射、PLIC IRQ 注册、设备初始化和 reset 后重新建链。
2. **GPU 内存管理**：维护 context、VA reservation、BO、VMA 和页表页；把 UMD 的
   GPUVA 请求转换成 L1/L2 PTE 更新，并负责权限、引用计数、锁和销毁顺序。
3. **提交与同步**：校验 descriptor，向 64 项 command ring 发布命令，通过 BAR4
   doorbell 通知设备，以 seqno fence、stream/event 和 IRQ wake 表达完成依赖。
4. **隔离与安全**：校验任务所有权、opaque handle 代际、GPUVA 范围与 R/W/X 权限；
   普通 UMD 不能访问裸 BAR、任意物理 VRAM offset 或未注册 kernel 地址。
5. **故障恢复与观测**：传播 page fault、非法命令和 timeout，维护 reset generation，
   让旧 fence 明确失败，并读取命令、DMA、TLB、VM fault、IRQ 和融合算子计数器。

CPU 与 GPU 地址翻译由 KMD 清晰分工：RVOS 的 Sv39 页表只负责 CPU 访问 ECAM、PLIC
和 PCI BAR；GPGPU 两级页表负责设备取指、kernel args、RV32 load/store 及 fast-kernel
访存。KMD 创建和发布页表，QEMU GPGPU 执行 page walk，TLB 以 context 和 generation
隔离翻译缓存，VM_BIND 后由 KMD 发起精确的范围失效。

QEMU 设备和 RVOS KMD 共同包含同一份 `shared/gpgpu_abi.h`。该文件是寄存器、
descriptor、opcode、错误码、GPGPU 两级页表格式和 fast-kernel ID 的唯一 wire ABI
真源，避免设备和驱动各自维护一套“看起来相同”的常量。

## 3. CPU–GPU 异构编程模型

RVOS CPU 是控制端：创建 context、管理内存对象、准备 kernel args 并提交命令；
GPGPU 是执行端：通过独立 GPUVA 读取指令、参数和数据。CPU Sv39 虚拟地址不能直接作为
GPU 指针，GPUVA 也不能由普通 RVOS 用户程序直接解引用，数据所有权必须经过 KMD 转换。

### 3.1 CPU 和 GPU 如何交换数据

RVOS KMD 只把 BAR2 前 16 MiB 控制窗口映射进 CPU Sv39，用于 command ring、GPU
页表页和小型控制对象；普通用户任务拿不到该 BAR 地址。大块 BO 位于设备区，不建立
CPU 普通内存映射，CPU 与 GPU 之间通过 KMD 管理的 PCI DMA 显式搬运。这样既避免把
4 GiB BAR2 全部映入 RVOS，也把控制元数据访问和模型数据传输分成两条路径。

一次普通异构计算按以下顺序完成：

1. CPU 在 RVOS 用户地址空间准备输入和 kernel args。
2. CUDA 风格门面中的 `tgpuMalloc()` 创建 VRAM BO、预留 GPUVA，并通过 VM_BIND 建立
   两级页表映射；返回的 `device_ptr` 只能由 GPGPU 使用。旧的显式对象 API 仍可供底层
   测试使用。
3. `tgpuMemcpy(..., TGPU_MEMCPY_HOST_TO_DEVICE)` 先安全复制 RVOS 用户页，再由 KMD
   通过 4 KiB bounce buffer 和 PCI DMA 写入 BO 的物理 VRAM。
4. `tgpuLaunchKernel()` 把 GPUVA 参数、grid、block 和 stream 编入 command ring；
   调用在命令发布后返回，实际完成状态由 stream fence 表示。
5. GPGPU 以 `context_id` 选择 L1 root，经 L1/L2 page walk 或 context-tagged TLB
   把 GPUVA 翻译为物理 VRAM，再执行 RV32 kernel 或等价 fast-kernel。
6. 设备完成后先发布结果和错误码，再更新 fence 并触发 INTx；RVOS KMD 在 PLIC ISR
   中唤醒等待任务。
7. CPU 可通过 event/stream 等待某个完成点，也可调用 `tgpuDeviceSynchronize()` 等待
   调用前已发布到当前 context 的全部 compute 与 VM_BIND 工作，随后用 Device-to-Host
   `tgpuMemcpy()` 取回结果。

新应用应包含 `timeros/tgpu_runtime_api.h`，使用 CUDA 风格门面：

```c
#include <timeros/tgpu_runtime_api.h>

tgpuStream_t stream;
void *input_dev;
void *output_dev;
void *args_dev;

tgpuSetDevice(0);
tgpuStreamCreate(&stream);
tgpuMalloc(&input_dev, bytes);
tgpuMalloc(&output_dev, bytes);
tgpuMalloc(&args_dev, sizeof(args));
tgpuMemcpy(input_dev, input, bytes, tgpuMemcpyHostToDevice);
tgpuMemcpy(args_dev, &args, sizeof(args), tgpuMemcpyHostToDevice);

tgpuLaunchKernelById(kernel_id, args_dev,
                     TGPU_GRID(grid_x, grid_y, grid_z),
                     TGPU_BLOCK(block_x, block_y, block_z),
                     dynamic_shared_bytes, stream);
tgpuDeviceSynchronize();
tgpuMemcpy(output, output_dev, bytes, tgpuMemcpyDeviceToHost);
```

`tgpuDim3`、`TGPU_GRID()` 和 `TGPU_BLOCK()` 表达 CUDA 风格的三维执行几何；kernel
仍由本项目的数值 `kernel_id` 注册表选择，而不是 CUDA function pointer、PTX 或 SASS。
旧的显式 context/BO UMD 调用序列如下，继续作为 KMD 精确测试接口：

```c
tgpuMalloc(context, &input_bo, &input_gva, bytes);
tgpuMalloc(context, &output_bo, &output_gva, bytes);
tgpuMemcpy(context, input_bo, 0, input, bytes,
           TGPU_MEMCPY_HOST_TO_DEVICE);

tgpuLaunchKernel(context, stream, kernel_id, args_bo, 0,
                 grid, block, dynamic_shared_bytes);
tgpuEventRecord(context, done, stream);
tgpuEventSynchronize(context, done);

tgpuMemcpy(context, output_bo, 0, output, bytes,
           TGPU_MEMCPY_DEVICE_TO_HOST);
```

当前 `tgpuMemcpy()` 是同步接口：复制前会等待该 context 的默认 stream 和所有活动
stream，然后按 4 KiB 分块搬运。因此它保证数据可见性，但还没有 pinned user pages、
scatter/gather DMA、stream-ordered async memcpy 或计算/传输重叠。

### 3.2 与 CUDA 内存和同步概念的对应关系

| CUDA 概念 | RVOS GPGPU 对应能力 | 当前语义与边界 |
|---|---|---|
| `cudaMalloc` | `tgpuMalloc` | 分配 GPU global memory；返回 GPUVA，CPU 不可直接解引用 |
| CUDA Driver VMM | `tgpuVaReserve` + `tgpuMemCreate` + `tgpuVmBind` | VA、物理 BO、映射和权限分离，支持异步 batch 与 fence |
| `cudaMemcpy` | `tgpuMemcpy` | 支持 H2D/D2H；当前为 context 同步后的 4 KiB bounce DMA |
| CUDA stream | `TgpuStream` | 每个 stream 保存最后一次提交 fence；最多 8 个显式 stream 和一个默认 stream |
| CUDA event | `TgpuEvent` | 支持 record/query/synchronize，用于等待某个 stream 完成点 |
| `cudaStreamSynchronize` | `tgpuStreamSynchronize` | 等待指定 stream 的最后一个 seqno fence |
| `cudaDeviceSynchronize` | `tgpuDeviceSynchronize()` | 快照并等待调用前当前 context 的默认流、所有活动显式流、已提交 VM_BIND fence 和 reset generation；通过 Blocked/IRQ wake 等待并返回首个异步错误 |
| `cudaMallocManaged` | **尚未实现** | 没有 CPU/GPU 同指针、按需迁移、HMM、replayable page fault 或自动一致性 |
| CUDA block shared memory | 仅有 launch 字段和 64 KiB 上限检查 | 尚未实现可由 RV32 load/store 访问的 per-block scratchpad，不能宣称等价于 `__shared__` |

`cudaMalloc` 本身分配的是 GPU global memory，并不分配 CUDA shared memory；shared
memory 是 block 内线程协作使用的片上 scratchpad。当前项目的 `tgpuMalloc` 对应前者，
而不是后者。GPGPU 两级页表解决的是独立 device global address space 和 context 隔离，
也不等同于 `cudaMallocManaged` 的统一内存迁移机制。

### 3.3 Grid、Block、Thread 与 Warp

`tgpuLaunchKernel()` 接收三维 `grid[3]`、三维 `block[3]` 和动态 shared-memory 字节数。
设备按 `grid.z/y/x → block → warp → lane` 展开执行：

- 每个 block 最多 1,024 个 thread；整个 grid 最多 1,048,576 个 block。
- 每个 warp 固定为 32 个 lane；不足 32 个 thread 的最后一个 warp 使用 active mask。
- RV32 kernel 通过自定义 `mhartid` 获取线性执行身份：高位为 linear block ID，
  中间位为 warp ID，低 5 位为 lane ID。
- 分支由每 lane PC 与 active mask 表示，解释器选择最小活动 PC 推进，支持分歧路径和
  warp shuffle；这是一种可测试的软件 SIMT 模型，不是 NVIDIA 硬件 reconvergence。
- ABI 虽保留三维 grid/block 几何，但当前汇编 kernel 主要使用线性 thread 身份，
  尚未提供与 CUDA `threadIdx/blockIdx/blockDim/gridDim` 完全兼容的内建变量 ABI。
- QEMU 当前按 block、warp 顺序解释执行，不模拟真实 SM 并发驻留、occupancy、warp
  scheduler 或硬件抢占，因此几何语义可验证，墙钟性能不能解释为真实 GPU 并行度。

## 4. 可验证结果

以下结果均由构建或运行脚本中的硬断言检查，而不是 README 中的人工描述：

| 门禁 | 当前结果 | 证明的能力 |
|---|---:|---|
| GPGPU device QTest | 17/17，100/100 | BAR、MMIO、DMA、RV32、ring、IRQ、异常与 reset |
| KMD/ABI QTest | 10/10 | 共享 ABI、两级页表、fence、RAS、context/TLB 隔离与 page fault |
| GPUVA 随机状态机 | 100,000 次 | reserve/map/protect/unmap、split/merge 与空洞复用 |
| VM_BIND 整机门禁 | 5 批/5 次发布/5 次范围失效 | 原子 batch、依赖 fence 和失效合并 |
| context 销毁 | VMA=0、BO=0、PT page=0 | 跨对象生命周期无泄漏 |
| Transformer 提交 | 25 → 10 条/层 | 融合后每层命令减少 60% |
| 融合 MLP | 避免 50,429,952 B | 中间 gate/up/activation VRAM 流量归因 |
| 完整推理 | 24 层、真实 token、GPU fault=0 | RVOS KMD 到设备 argmax 的端到端闭环 |
| CUDA 风格 UMD 门面 | UAPI 3、2 streams、VM fence 已完成 | current device/context、pointer malloc/memcpy、dim3 launch、device synchronize 与 error API |

在宿主空闲且资源充足的受控扫描中，纯 decode 曾达到约 `6.1–6.6 tokens/s`；最近一次
完整联合门禁的固定问题和无答案 oracle 问题分别为 `4.953`、`5.570 tokens/s`。
同一 WSL 内存配额下的高负载样本可降至约 `2.4–2.7 tokens/s`，因此吞吐只作为带
宿主状态的测量值，不作为功能正确性的固定门槛。详细计时公式、原始字段和内存分类见
[P20 Qwen 多问题真实性与吞吐复现](docs/移植-P20-Qwen多问题真实性与吞吐复现.md)。

## 5. 关键源码入口

| 路径 | 作用 |
|---|---|
| `shared/gpgpu_abi.h` | 设备与 KMD 共用的 wire ABI |
| `camp-rvosgpgpu/hw/gpgpu/` | PCI 设备、GPUVM/TLB、RV32 SIMT 与 fast-kernel |
| `camp-rvosgpgpu/tests/qtest/gpgpu-test.c` | 设备与 KMD/ABI 门禁 |
| `quard-star/os/src/gpgpu_runtime.c` | RVOS KMD 的 ring、DMA、fence、IRQ 和 reset |
| `quard-star/os/src/gpgpu_umd.c` | context/BO/stream/event、UAPI 与 VM_BIND |
| `quard-star/os/src/gpuva.c` | GPUVA reservation/VMA 区间 treap |
| `quard-star/os/include/timeros/tgpu_runtime_api.h` | CUDA 风格 `tgpu*` 类型、dim3、内存、stream/event 与同步门面 |
| `quard-star/os/lib/tgpu_runtime_api.c` | current context、device-pointer registry、门面到显式 UMD 的适配 |
| `quard-star/os/user/tgpucuda.c` | 双 stream、VM_BIND、device sync、grid/block 和错误语义整机门禁 |
| `quard-star/os/gpu-kernels/` | RV32 基础算子 |
| `quard-star/os/src/qwen.c` | Qwen 24 层推理和融合图提交 |
| `linux-gpgpu-reference/` | Linux 协议、算子与数值对照，不是最终运行路径 |

## 6. 构建与复现

推荐 WSL2/Ubuntu 24.04 或原生 Ubuntu 24.04。完整模型运行前建议至少有 4 GiB
`MemAvailable`；BAR2 的 4 GiB 是稀疏虚拟地址范围，不等于启动时提交 4 GiB RAM。

```bash
# 首次安装依赖
./rvosgpgpu.sh deps

# 校验模型哈希、构建QEMU与RVOS、执行17/17和10/10门禁、运行完整推理
./rvosgpgpu.sh all

# 也可分阶段执行
./rvosgpgpu.sh build
./rvosgpgpu.sh run
```

从零理解和重建项目应先阅读
[P00 项目二从零复现总入口](docs/移植-P00-项目二从零复现总入口.md)，再按 P01–P23
顺序推进。只研究关键机制时，可直接进入：

- [P05 QEMU GPGPU 设备与 QTest](docs/移植-P05-造GPU设备与17项QTest.md)
- [P15 KMD 与算子优化](docs/移植-P15-GPGPU-KMD与算子优化.md)
- [P16 KMD 与算子深度优化手册](docs/移植-P16-KMD与算子深度优化复现手册.md)
- [P19 异步 ring 与调度器等待](docs/移植-P19-异步Ring与调度器等待复现.md)
- [P21 GPU 两级页表与 context TLB](docs/移植-P21-GPU两级页表与Context-TLB复现.md)
- [P22 GPUVA 与异步 VM_BIND](docs/移植-P22-GPUVA与异步VM_BIND复现.md)
- [P23 CUDA API与RVOS能力对应审计](docs/移植-P23-CUDA-API与RVOS能力对应审计.md)

## 7. 工程边界

- 这是 QEMU 中的软件设备和 RVOS KMD，不代表真实 RTX/RDNA 硬件性能。
- RV32 SIMT ISA、command descriptor、页表和 UAPI 均为项目自定义格式，不与
  CUDA、NVIDIA RM/UVM、ROCm、HSA 或 AMDGPU ioctl 二进制兼容。
- fast-kernel 是 QEMU 设备后端中的等价执行路径；真实 RV32 解释器仍由基础 kernel
  和 QTest 覆盖，但完整大模型默认不会逐条解释全部 GEMM 指令。
- RTX 4060 Laptop GPU 只适合作为 CUDA 数值 oracle 和 Nsight 性能基线，不替代
  RVOS、QEMU GPGPU 或 RV32 kernel。
- 当前实现验证的是单机、最多 8 个用户 context 的隔离和生命周期；未实现真实硬件
  抢占、可恢复缺页、`cudaMallocManaged` 式统一内存、HMM/userptr、完整 block shared
  memory、跨进程 dma-buf 或多 GPU 迁移。

## 8. 官方参考资料与本项目取舍

以下资料用于提取设计原则。项目没有宣称实现对应厂商的私有硬件协议或兼容 ABI。

### NVIDIA

- [CUDA Programming Model](https://docs.nvidia.com/cuda/cuda-programming-guide/01-introduction/programming-model.html)：参考 grid/block/thread、SIMT 和 host/device 分层；本项目使用自定义 RV32 ISA。
- [CUDA Runtime Memory Management](https://docs.nvidia.com/cuda/cuda-runtime-api/group__CUDART__MEMORY.html)：核对 `cudaMalloc`、`cudaMallocManaged` 与 `cudaMemcpy` 的准确语义，避免把 global、managed 和 shared memory 混为一谈。
- [CUDA Runtime Device Management](https://docs.nvidia.com/cuda/cuda-runtime-api/group__CUDART__DEVICE.html)：以 `cudaDeviceSynchronize` 对照 RVOS 的 stream/event fence 与内部 context wait。
- [CUDA Asynchronous Execution](https://docs.nvidia.com/cuda/cuda-programming-guide/02-basics/asynchronous-execution.html)：参考 stream/event 和显式完成点；RVOS 使用自定义 UAPI 与 seqno fence。
- [CUDA Virtual Memory Management](https://docs.nvidia.com/cuda/cuda-programming-guide/04-special-topics/virtual-memory-management.html)：参考 VA reserve、physical create、map 和 access 分离。
- [NVIDIA Open GPU Kernel Modules](https://github.com/NVIDIA/open-gpu-kernel-modules)：参考开源 KMD/UVM 的模块边界、fault 信息和对象生命周期。
- [NVIDIA UVM TLB batching](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/main/kernel-open/nvidia-uvm/uvm_tlb_batch.c)：参考聚合页表更新范围后批量失效；没有复制 NVIDIA invalidate 命令。

### AMD

- [AMDGPU Ring Buffer](https://docs.kernel.org/gpu/amdgpu/ring-buffer.html)：参考 rptr/wptr、producer-consumer 和 doorbell 发布语义。
- [AMDGPU Driver Core](https://docs.kernel.org/gpu/amdgpu/driver-core.html)：参考 KMD 中 queue、IB、BO、VM 和 interrupt 的职责划分。
- [AMDGPU GPUVM source](https://github.com/torvalds/linux/blob/master/drivers/gpu/drm/amd/amdgpu/amdgpu_vm.c)：参考 per-VM 页表、VMID、更新 fence、TLB flush 和 fault 边界。
- [AMD HIP Programming Model](https://rocm.docs.amd.com/projects/HIP/en/latest/understand/programming_model.html)：用于交叉核对 wavefront、work-group 和 SIMT/SIMD 抽象边界。

### Linux DRM、QEMU 与 RISC-V

- [DRM GPUVM implementation](https://github.com/torvalds/linux/blob/master/drivers/gpu/drm/drm_gpuvm.c)：参考 GPUVA mapping 元数据和物理 BO 生命周期分离。
- [DRM VM_BIND locking](https://docs.kernel.org/gpu/drm-vm-bind-locking.html)：参考 VM、VMA、BO 和 fence 的锁顺序与销毁约束。
- [DRM Asynchronous VM_BIND](https://docs.kernel.org/6.15/gpu/drm-vm-bind-async.html)：参考 operation batch、输入依赖和输出完成 fence。
- [Linux DMA fences](https://docs.kernel.org/driver-api/dma-buf.html)：参考异步工作完成、错误传播和资源生命周期语义。
- [QEMU Device Emulation](https://www.qemu.org/docs/master/devel/index.html)：参考 QOM、MemoryRegion、PCI 设备生命周期和 QTest 方法。
- [RISC-V ISA Specifications](https://github.com/riscv/riscv-isa-manual)：作为 RV32I/M/F 解释执行的指令语义来源。
- [OpenSBI Documentation](https://github.com/riscv-software-src/opensbi/tree/master/docs)：作为 M-mode 固件、platform ops 与 supervisor 入口约定来源。
