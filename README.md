<div align="center">

# 🚀 RVOS GPGPU

**从自研 RVOS、原生 KMD 到两级 GPU 页表、SIMT 算子与 Qwen2-0.5B FP32 用户态推理的可验证全栈实现**

简体中文 · RISC-V RV64 OS · QEMU PCI GPGPU · CUDA 风格 `tgpu` Runtime

[![License](https://img.shields.io/badge/License-AGPL%20v3-blue.svg)](LICENSE)
[![Status](https://img.shields.io/badge/Status-Active-success.svg)]()
[![Platform](https://img.shields.io/badge/Platform-RISC--V%20RV64-orange.svg)]()
[![Device](https://img.shields.io/badge/Device-QEMU%20GPGPU-8a2be2.svg)]()
[![KMD](https://img.shields.io/badge/KMD-RVOS%20Native-0a7f5a.svg)]()
[![QTest](https://img.shields.io/badge/QTest-17%2F17%20%7C%2011%2F11-brightgreen.svg)]()

[项目亮点](#-项目亮点) · [核心链路](#-核心链路) · [tgpu API](#-tgpu-api) · [验证结果](#-验证结果) · [快速开始](#-快速开始)

</div>

RVOS GPGPU 不是“在 QEMU 里写几个矩阵乘法函数”，而是把 GPU 当作由操作系统拥有和调度的异构计算资源来重建。项目从 ROM Loader、OpenSBI、RVOS kernel、Trap、Sv39、ELF 用户态开始，继续向下实现 PCI ECAM 枚举、BAR 分配、MMIO 映射、INTx→PLIC 中断、DMA、Command Ring、Doorbell、Fence、Watchdog 和 Reset Generation。也就是说，GPU 的发现、映射、提交、完成、故障和恢复都经过 RVOS KMD，而不是绕过操作系统直接写宿主函数。

驱动栈的核心是“安全地址空间 + 异步命令提交”。用户程序通过 UMD/Runtime 拿到的是 context、BO、GPUVA、Stream、Event、Graph 等受 KMD 校验的句柄；设备侧访问的是独立于 CPU Sv39 的 GPUVA，并通过 `{context_id → L1/L2 GPU page table → context-tagged TLB → physical VRAM}` 完成翻译。固定 DAG 在 `Instantiate` 阶段被 KMD 编译为常驻 GraphExec/Indirect Buffer，`Launch` 阶段只提交 handle 与动态状态，避免每个 token 反复复制和校验上百条命令。

计算面同时保留“教学真实性”和“模型可跑通性”：RV32IMF SIMT 解释器支持 Grid、Block、Warp、32 Lane、active mask、min-PC 分歧和 warp shuffle；完整 Qwen2-0.5B FP32 推理则作为普通 U-mode ELF 运行，只通过 CUDA 风格 `tgpu` API 导入只读模型 BO、创建 GPUVA、提交 Stream/Graph、等待 Fence/IRQ，并用 Host Fast 等价算子、Device-side KV Cache、LM Head + Argmax 贯通一个真实 token 的生成闭环。

<div align="center">

**打开 GPU 软件栈黑盒：从一次 UAPI 调用追踪到页表翻译、Ring 提交、中断唤醒和一个真实生成的 token。**

</div>

## ✨ 项目亮点

<table>
<tr>
<td width="50%" valign="top">

**🧠 RVOS 原生 KMD**

在自研 RVOS 中实现 PCIe 设备发现、BAR/MMIO、DMA、Command Ring、Doorbell、Fence、IRQ、Watchdog 与 Reset，不依赖 Linux DRM、`libcuda.so` 或 ROCm。

</td>
<td width="50%" valign="top">

**🗺️ 两级 GPUVM**

每个 context 拥有独立 GPUVA、L1/L2 页表、R/W/X 权限、VMA split/merge、range TLB invalidate 和 context-tagged TLB，context 销毁后验证 VMA/BO/PT page 零泄漏。

</td>
</tr>
<tr>
<td width="50%" valign="top">

**🔄 CUDA 风格 Runtime**

提供 `tgpuMalloc`、`tgpuMemcpyAsync`、`tgpuMemcpy2DAsync`、pinned host memory、Stream、Event、DeviceSynchronize、Graph capture/instantiate/launch、grid/block kernel launch。

</td>
<td width="50%" valign="top">

**📦 GraphExec + IB**

参考 CUDA/HIP Graph 与 GPU pushbuffer/IB 思路，Capture 记录 DAG，Instantiate 完成权限和对象引用校验并生成 KMD 常驻 IB，Launch 只走常数规模提交。

</td>
</tr>
<tr>
<td width="50%" valign="top">

**🧵 RV32 SIMT 与 Fast 算子**

RV32IMF warp/lane 解释器覆盖基础 kernel；Qwen 热点路径使用数值等价 Host Fast、8 worker pool、GPUVA 映射缓存、GEMV 微内核和融合算子。

</td>
<td width="50%" valign="top">

**🤖 Qwen 用户态推理**

Qwen2-0.5B FP32 由 RVOS ELF Loader 启动为 U-mode 程序，模型权重通过只读 imported BO 映射进 GPUVM，推理经过 KMD/UMD、Graph、Fence 和 INTx→PLIC。

</td>
</tr>
</table>

<div align="center">

[![RISC-V](https://img.shields.io/badge/RISC--V-RV64%20OS%20%7C%20RV32IMF%20SIMT-bf1e2e)]()
[![QEMU](https://img.shields.io/badge/QEMU-10.2.50-ffcc00)]()
[![C](https://img.shields.io/badge/C-KMD%20%7C%20UMD%20%7C%20Runtime-555555)]()
[![PCIe](https://img.shields.io/badge/PCIe-ECAM%20%7C%20BAR%20%7C%20INTx-0077b6)]()
[![GPUVM](https://img.shields.io/badge/GPUVM-L1%2FL2%20%7C%20TLB%20%7C%20VM__BIND-8a2be2)]()
[![AI](https://img.shields.io/badge/AI-Qwen2--0.5B%20FP32-76b900)]()

</div>

## 🏗️ 核心链路

```text
ROM Loader → OpenSBI → RVOS ELF Loader → U-mode tgpuqwen
    → tgpu Runtime / UMD → sys_gpu UAPI → RVOS KMD
    → PCIe ECAM / BAR / MMIO / DMA
    → VRAM Command Ring 或 KMD-resident GraphExec IB
    → BAR4 Doorbell → QEMU GPGPU Command Processor
    → context_id → L1/L2 GPU page walk → context-tagged TLB
    → RV32 SIMT 或 Host Fast 算子
    → Fence → INTx → PLIC → Blocked task wakeup
```

8 Hart 冷启动使用显式发布协议：只有 Hart 0 从 Flash 向 DRAM 搬运 OpenSBI、DTB、trusted firmware 和 RVOS，其他 Hart 在 SRAM `0x8000` 等待。OpenSBI cold winner 用 release store 发布搬运完成，所有 Hart 执行 `fence.i` 后再携带真实 `mhartid` 进入 `0x80000000`；QEMU system reset 会先把发布字清零。该边界保证 Hart 0 是 cold boot Hart，Hart 7 仍由 OpenSBI domain 选为 trusted boot Hart。

**KMD 是可信边界。** 它负责校验 task owner、opaque handle generation、GPUVA range、R/W/X 权限、BO/imported/read-only 生命周期和 reset generation；提交普通 64B descriptor 或 GraphExec INDIRECT IB；故障时传播 illegal command、page fault、timeout 和 stale fence。

**GPUVM 是异构地址空间。** CPU 访问用户 VA 或 MMIO VA，GPU 访问 GPUVA。GPUVA 不是 CPU 指针，而是由 KMD 建立的设备虚拟地址；QEMU 设备执行命令时用 context id 选择页表，再把 GPUVA 翻译成 BAR2 VRAM offset。

**Managed v1 是可恢复的软件一致性路径。** `tgpuMallocManaged` 在 `0xc0000000..0xd0000000` 为 CPU Sv39 与 GPUVM 保留同数值 VA，按 64 KiB 块在 RAM/VRAM 间排他迁移。提交先撤 CPU PTE 建立 GPU lease；首次 GPU 访问只让 faulting resident Warp Slot 进入 WAITING，同 Worker 与其他 Worker 的 Runnable Slot 继续执行。KMD 按“撤旧映射→失效→DMA→发布新映射”迁入并用匹配 token 恢复关联 fault group，原 Warp 从同一指令继续；CPU 普通解引用再由 Sv39 fault 路径迁回并重试。它不是共享硬件页表、不是 cache-line 硬件一致性，也不支持 oversubscription、Host Fast 直访或多 GPU。

**Graph 是降低提交开销的执行对象。** 普通 Stream 仍是 FIFO 工作队列；Graph 把重复出现的 Qwen token decode DAG 固化成 KMD 常驻 IB。当前 Token Graph 由 221 个逻辑节点编译为 4 个 resident IB，对外只需要一次 Doorbell、一次完成 Fence 和一次 IRQ。

**RV32 SIMT 是可验证的软件时序模型。** 固定 8 个 Host Warp Worker 对应 8 个虚拟 SM 域，每域默认保留 8 个 resident warp slot。slot 原位保存 32-lane 寄存器、PC、活跃掩码、GPR/FPR scoreboard 与最多 4 个 load completion；worker 以 round-robin 每周期最多发射一条 min-PC 指令。全局 load 在 issue 时完成一次 GPUVM 权限检查并取得模拟值，在默认 32 model cycles 后 writeback，期间只有无 RAW/WAW 的顺序后继指令或其他 resident warp 可以前进。这里的 model cycle 不等于 host ns，也不代表真实 NVIDIA SM、AMD CU 或 Intel Xe EU 的片上寄存器与物理调度开销。

## 🧩 项目结构

| 路径 | 职责 |
|---|---|
| `shared/gpgpu_abi.h` | QEMU 设备与 RVOS KMD 共用 wire ABI：寄存器、command、PTE、DMA、Event、Graph/IB |
| `camp-rvosgpgpu/` | QEMU 10.2.50、quard-star 机器、PCI GPGPU 设备、SIMT/Fast 后端和 QTest |
| `quard-star/` | ROM Loader、OpenSBI、RVOS、KMD/UMD、Runtime、GPU kernels、用户态 Qwen |
| `linux-gpgpu-driver/` | Linux 参考驱动、RV32 算子和数值 oracle；不属于最终运行路径 |
| `model-assets/` | Qwen2-0.5B FP32 权重、sincos、tokenizer 本地资源 |
| `rvosgpgpu.sh` | `deps/build/run/all/sync` 统一入口 |
| `scripts/build-rvosgpgpu.sh` | 构建 QEMU/RVOS 并执行 17+11+21 项 QTest |
| `scripts/run-rvosgpgpu.sh` | 启动整机、运行 GPUVA/VM_BIND/tgpu/Qwen 门禁并解析日志 |
| `scripts/sync-rvosgpgpu-server.sh` | 受控同步到私有执行服务器的底层辅助脚本 |
| `Items_tobe_optimized.md` | Copy/Compute 双引擎、跨 Context 调度和三卡通信的后续路线图 |

## 🔁 tgpu API

`tgpu` 不是把 CUDA 函数简单换个名字，而是把 CUDA Runtime 常见概念落到 RVOS 自己的 KMD/UMD 协议上：`tgpuMalloc` 背后是 BO + GPUVA + 两级页表，`tgpuMemcpyAsync` 背后是 Stream FIFO + DMA command + Fence，`tgpuGraphLaunch` 背后是 KMD 常驻 GraphExec/IB，`tgpuDeviceSynchronize` 背后是 RVOS 阻塞等待和 IRQ 唤醒。

```c
tgpuSetDevice(0);
tgpuStream_t stream;
tgpuStreamCreate(&stream);

float *x_device;
tgpuMalloc(&x_device, bytes);
tgpuMemcpyAsync(x_device, x_host, bytes, tgpuMemcpyHostToDevice, stream);

tgpuLaunchKernelById(kernel_id, args_device,
                     TGPU_GRID(blocks, 1, 1), TGPU_BLOCK(32, 1, 1),
                     0, stream);

tgpuStreamSynchronize(stream);
tgpuFree(x_device);
```

当前公开 API 按能力分为六组：

- **Device / Context**：`tgpuGetDeviceCount`、`tgpuGetDeviceProperties`、`tgpuSetDevice`、`tgpuGetDevice`、`tgpuGetCurrentContext`、`tgpuDeviceSynchronize`。负责选择设备、惰性创建 current context，并等待调用前该 context 中 default stream、显式 stream、VM_BIND fence 和 Graph work 完成。
- **Device / Host / Managed Memory**：`tgpuMalloc`、`tgpuMallocManaged`、`tgpuRuntimeManagedGetInfo`、`tgpuFree`、`tgpuImportPreloaded`、`tgpuMallocHost`、`tgpuFreeHost`、`tgpuHostRegister`、`tgpuHostUnregister`。普通 device pointer 是 GPUVA；managed pointer 才是 CPU Sv39 与 GPUVM 的同数值 VA，并受排他 lease/fault migration 约束；preloaded 模型权重仍是只读 imported BO。
- **Copy / DMA**：`tgpuMemcpy`、`tgpuMemcpyAsync`、`tgpuMemcpy2DAsync`。同步版本用于简单 H2D/D2H；异步版本排入指定 Stream，通过 Fence 判断完成；2D copy 支持 pitch/width/height 形式的数据搬运。
- **Stream / Event**：`tgpuStreamCreate*`、`tgpuStreamDestroy`、`tgpuStreamQuery`、`tgpuStreamSynchronize`、`tgpuStreamWaitEvent`、`tgpuEventCreate*`、`tgpuEventRecord`、`tgpuEventQuery`、`tgpuEventSynchronize`、`tgpuEventElapsedTime`。Stream 是有序队列，Event 是插入队列中的完成标记，可用于细粒度同步和计时。
- **Graph**：`tgpuStreamBeginCapture`、`tgpuStreamEndCapture`、`tgpuGraphInstantiate`、`tgpuGraphLaunch`、`tgpuGraphDestroy`、`tgpuGraphExecDestroy`。Capture 记录 DAG，Instantiate 在 KMD 中完成对象引用、权限验证和 resident IB 生成，Launch 重放已实例化图。
- **Kernel / Error**：`tgpuLaunchKernelById`、`tgpuMakeDim3`、`TGPU_GRID`、`TGPU_BLOCK`、`tgpuGetErrorName`、`tgpuGetErrorString`、`tgpuGetLastError`、`tgpuPeekAtLastError`。Kernel launch 显式传入 grid/block/shared memory/stream，错误接口返回最近一次 Runtime 或异步执行错误。

边界也很明确：`tgpu` 对齐的是 CUDA 的编程习惯和可观察语义，不兼容 CUDA ABI、PTX、SASS、NVIDIA RM/UVM 或 ROCm/HSA；`tgpuMallocManaged` 只是单 GPU RV32 SIMT 的软件一致性 v1，没有 oversubscription、并发 CPU/GPU ownership、跨进程共享、真实硬件抢占和多 GPU 通信。

## 🧮 算子与模型优化

基础 RV32 kernel 覆盖向量、GEMM、RMSNorm、RoPE、Softmax、QK/PV Attention、SiLU、Embedding、Argmax、Shuffle 和 Divergence。完整 Qwen 路径使用 18 个 FP32 Fast ABI，并集中优化真正占带宽和提交开销的路径：

- Decoder layer 命令数由 `25 → 15 → 12 → 10`，减少 60%；
- GatedMLP 避免 `50,429,952 B` 中间 VRAM 流量；
- Fast GPUVA 映射缓存复用长期驻留权重的页表验证结果；
- GEMV 使用 K=128、64列 tile、AVX2寄存器累加、固定8线程 Fast Pool；
- QKV 合并为一次 Pool 批次，GatedMLP + Down Projection + Residual 融合，LM Head + Argmax 不再落盘完整 logits。

## 📊 验证结果

| 门禁 | 当前结果 |
|---|---:|
| 基础设备 QTest | `17/17` |
| KMD/ABI QTest | `11/11` |
| 软件驻留 Warp / Scoreboard QTest | `21/21` |
| Managed per-Warp wait/resume QTest | `11/11` |
| GPUVA 随机状态机 | `100,000` 次 |
| VM_BIND 整机门禁 | `5/5` 批 |
| context 销毁 | `VMA=0、BO=0、PT page=0` |
| CUDA 风格门面 | `UAPI 13`，覆盖 Stream/Event/Graph/Host pin/2D async/Managed v1/Stream-ordered Memory Pool |
| Graph 提交微基准 | `31.634x` 历史整机样本 |
| Worker 配置 | `8 Fast + 8 Warp Worker`；每个 Warp Worker 默认 8 resident slots，load latency 32 model cycles |
| Token Graph | `221节点 → 4个常驻IB → 1次Doorbell/Fence/IRQ` |
| Fast GPUVA 缓存 | `126,134 hit / 742 miss / 742 entries` |
| 权重流量归因 | MLP `63.52%`、LM Head `27.56%`、QKV+O `8.92%` |
| 用户态完整推理 | 24层 Qwen、U-mode ELF、只读 imported BO、GPU fault=0 |

第一阶段精简等价性样本的短回归/42-token Challenge decode，从`19.333/19.263 tokens/s`变为三次中位数`19.134/19.106 tokens/s`（约`-1.0%/-0.8%`）。这是特定时点的同机对照，不是当前稳定吞吐：多Hart启动修复后，同一组最终二进制最新三次完整运行中位数为`11.508/11.437 tokens/s`。三次Fast调用数与逻辑字节相同，耗时由`pool_wait_ns`主导且宿主load上升；因此既不宣称稳定保持`19 tokens/s`，也不把新样本直接归因于启动修复。业务核心实际净删312行（不计docs/tests），完整功能门禁与token/faults=0/exit=0保持通过；Graph微基准仅用于调度诊断。

预期尾标记：

```text
GPGPU_TESTS_PASS 17/17
GPGPU_KMD_TESTS_PASS 11/11
GPGPU_SIMT_SCHEDULER_PASS 21/21
TGPU CUDA FACADE PASS ...
RVOSGPGPU_RUN_PASS qtest=17/17 kmd=11/11 gpuva_random=100000 vm_bind=5/5 qwen_tokens=8 challenge=generated faults=0
```

## 🚀 快速开始

推荐 WSL2 Ubuntu 24.04 或原生 Ubuntu 24.04。完整模型运行建议至少 4GiB `MemAvailable` 和 15GiB 磁盘；BAR2 4GiB 是稀疏虚拟地址范围，不等于启动时提交 4GiB RAM。

```bash
# 首次安装依赖
./rvosgpgpu.sh deps

# 构建QEMU/RVOS，执行QTest并运行完整推理
./rvosgpgpu.sh all

# 只构建
./rvosgpgpu.sh build

# 只启动整机门禁
./rvosgpgpu.sh run

# 预览私有执行服务器同步
./rvosgpgpu.sh sync --dry-run
```

## ⚠️ 工程边界

- 这是 QEMU 软件设备与 RVOS KMD，不代表 RTX 或 RDNA 真实硬件性能。
- RV32 SIMT ISA、command descriptor、GPU页表和UAPI均为项目自定义格式。
- Fast-kernel 是设备后端中的数值等价路径；完整模型默认不会逐条解释全部 GEMM 指令。
- resident warp、scoreboard、completion queue 和 model cycle 都是 QEMU 内的软件状态；它们用于复现延迟隐藏和依赖停顿，不声称占用真实 GPU 的物理寄存器，也不声称 host 切换为零开销。
- `tgpuMemcpyAsync/tgpuMemcpy2DAsync` 支持 H2D/D2H；D2D、SG DMA 和 copy/compute overlap 尚未实现。
- 已实现单 GPU、RV32 SIMT 的 `tgpuMallocManaged` 软件一致性 v1：64 KiB 迁移块、可恢复 GPU fault、CPU fault 回迁与同 VA；尚无 oversubscription、并发 CPU/GPU ownership、Host Fast 直访、真实硬件抢占、跨进程 dma-buf 或多GPU/NCCL数据通路。
- RTX 4060 Laptop GPU 只作为 CUDA 数值 oracle 与性能基线参考，不替代 RVOS、QEMU 设备或 RV32 kernel。

## 🔎 三厂与 Linux 参考边界

设计核对同时覆盖 NVIDIA CUDA/Open GPU Kernel Modules、Linux AMDGPU 与 ROCm/HIP、Linux `drm/xe`、Mesa ANV/Iris、oneAPI Level Zero 与 Intel Compute Runtime。采用的是公开层次中的队列、命令提交、资源生命周期、地址空间、fence 和可观测性原则；没有复制任何厂商的固件协议、真实 ISA、命令编码或硬件线程调度。Intel 路线也按 backend/代际区分：Xe KMD、ANV Vulkan、Iris Gallium 与 Level Zero/Compute Runtime 是不同层，不能把某一层的实现细节当成通用 GPU 事实。

- Linux Xe KMD：<https://docs.kernel.org/gpu/xe/> 与 <https://docs.kernel.org/gpu/driver-uapi.html>
- Mesa Intel UMD：<https://docs.mesa3d.org/drivers/anv.html> 与 <https://docs.mesa3d.org/sourcetree.html>
- oneAPI Level Zero / Intel Compute Runtime：<https://github.com/oneapi-src/level-zero-spec> 与 <https://github.com/intel/compute-runtime>

## 📜 许可证

本项目采用 [GNU Affero General Public License v3.0](LICENSE)。第三方组件分别遵循其原始许可证。

<div align="center">

**从 RVOS 到 GPGPU，从页表和 Ring 到一个真实生成的 token。**

</div>
