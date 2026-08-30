<div align="center">

# 🚀 RVOS GPGPU

**从自研 RVOS、原生 KMD 到两级 GPU 页表、SIMT 算子与 Qwen 推理的可验证全栈实现**

简体中文

**适合操作系统、GPU 驱动、异构计算、体系结构与 AI Infra 学习和研究**

[![License](https://img.shields.io/badge/License-AGPL%20v3-blue.svg)](LICENSE)
[![Status](https://img.shields.io/badge/Status-Active-success.svg)]()
[![Platform](https://img.shields.io/badge/Platform-RISC--V%20RV64-orange.svg)]()
[![Device](https://img.shields.io/badge/Device-QEMU%20GPGPU-8a2be2.svg)]()
[![KMD](https://img.shields.io/badge/KMD-RVOS%20Native-0a7f5a.svg)]()
[![QTest](https://img.shields.io/badge/QTest-17%2F17%20%7C%2011%2F11-brightgreen.svg)]()

[🌟 项目亮点](#-项目亮点) · [🧩 项目矩阵](#-项目矩阵) · [🔁 CUDA能力对应](#cuda-api-map) · [📊 验证结果](#-验证结果) · [🚀 快速开始](#-快速开始)

</div>

RVOS GPGPU 的核心不是在 QEMU 中增加几个计算函数，而是由自研操作系统掌握 GPU 的资源、地址空间与执行生命周期。在这套系统中，RVOS KMD 负责 PCI ECAM 枚举、BAR 分配、VRAM对象、GPUVA、页表、命令提交、Fence、中断、超时和 Reset；UMD 通过受校验的 UAPI 把context、BO、Stream、Event 与 CUDA 风格 `tgpu` Runtime 暴露给用户程序。GPU 不再是一个可被任意 MMIO 写入驱动的外设，而是一个具有所有权、地址权限、异步依赖和故障代际的内核资源。

一次 kernel launch 会先经过 task owner、opaque handle、VMA 和 R/W/X 权限检查，再由 KMD把 64 字节 descriptor 发布到 VRAM Command Ring 并写 BAR4 Doorbell。QEMU 设备以`context_id` 选择 L1/L2 GPU 页表，通过 context-tagged TLB 将 GPUVA 翻译为物理 VRAM，随后执行 RV32 SIMT Kernel 或数值等价 Fast-kernel；完成、page fault、非法命令和 timeout
都通过 Fence 与 INTx→PLIC 返回，等待任务沿 `Running → Blocked → Ready` 被中断唤醒。Watchdog Reset 会递增 generation，使旧 Fence、旧 Handle 与新一代任务无法错误匹配。

计算面同时保留真实性路径和整机推理路径：21 个 RV32 汇编 Kernel 运行在支持 Grid、Block、Warp、32 Lane、active mask、min-PC 分歧和 Shuffle 的解释器上，并可由 1/2/4 个持久 CPU Worker 并行模拟；Qwen2-0.5B FP32 则使用 18 个设备侧 Fast-kernel ID 完成 24 层 Decode，但仍完整经过 RVOS KMD、GPUVM、Ring、Fence 和 IRQ。这样既能逐指令验证 SIMT 与 GPUVA，又能在同一套驱动协议上完成真实 LM Head、Device-side KV Cache 和 Argmax 的端到端生成。

<div align="center">

**打开 GPU 软件栈黑盒，从一次 MMIO 写入追踪到一个真实 token**

</div>

## ✨ 项目亮点

<table>
<tr>
<td width="50%" valign="top">

**🧠 RVOS 原生 KMD**

在非 Linux guest 中实现 PCI ECAM、BAR 分配、Sv39 MMIO、INTx→PLIC、DMA、ring、fence、IRQ、watchdog 和 reset，不依赖 DRM、`libcuda.so` 或 ROCm。

</td>
<td width="50%" valign="top">

**🗺️ 独立 GPUVM**

每个 context 拥有 32 位两级 GPU 页表、GPUVA 空间和 16 项 context-tagged TLB；支持 R/W/X 权限、page fault、range invalidate 与销毁零泄漏。

</td>
</tr>
<tr>
<td width="50%" valign="top">

**⚙️ 原子异步 VM_BIND**

VA reservation、物理 BO 与 VMA 映射分离；支持 fixed reserve、空洞复用、split/merge、partial unmap、protect、shadow transaction、in/out fence 和失败整批回滚。

</td>
<td width="50%" valign="top">

**🔄 CUDA 风格异构门面**

提供 `tgpuMalloc`、`tgpuMemcpyAsync`、stream/event、`tgpuDim3`、grid/block launch 和`tgpuDeviceSynchronize`；DMA 与 compute 进入同一 ring timeline，同时保留显式 context/BO API 作为 KMD 精确测试接口。

</td>
</tr>
<tr>
<td width="50%" valign="top">

**🧵 RV32 SIMT 与算子栈**

实现 RV32I/M/F warp/lane 解释器、active mask、min-PC 分歧调度和 warp shuffle，运行GEMM、RMSNorm、RoPE、Softmax、Attention、Gated MLP 等算子。

</td>
<td width="50%" valign="top">

**🤖 Qwen 端到端推理**

贯通 24 层 Qwen2-0.5B-Instruct FP32 decode、device-side KV cache、真实 LM head 与设备argmax；融合后每层命令由 25 条降至 10 条。

</td>
</tr>
</table>

**📦 技术栈**

<div align="center">

[![RISC-V](https://img.shields.io/badge/RISC--V-RV64%20OS%20%7C%20RV32IMF%20SIMT-bf1e2e)]()
[![QEMU](https://img.shields.io/badge/QEMU-10.2.50-ffcc00)]()
[![C](https://img.shields.io/badge/C-KMD%20%7C%20UMD%20%7C%20Runtime-555555)]()
[![PCIe](https://img.shields.io/badge/PCIe-ECAM%20%7C%20BAR%20%7C%20INTx-0077b6)]()
[![GPUVM](https://img.shields.io/badge/GPUVM-L1%2FL2%20%7C%20TLB%20%7C%20VM__BIND-8a2be2)]()
[![AI](https://img.shields.io/badge/AI-Qwen2--0.5B%20FP32-76b900)]()

</div>

## 🧩 项目矩阵

<table>
<tr>
<td width="33%" align="center" valign="top">

**[QEMU GPGPU](camp-rvosgpgpu/hw/gpgpu/)**

PCI 设备、BAR0/BAR2/BAR4、command ring、DMA、IRQ、GPU MMU/TLB、RV32 SIMT 和FP32 fast-kernel 后端。

</td>
<td width="33%" align="center" valign="top">

**[RVOS KMD](quard-star/os/src/gpgpu_runtime.c)**

设备初始化、ring/doorbell、fence、PLIC IRQ、Blocked→Ready 唤醒、watchdog、reset 和性能计数器。

</td>
<td width="33%" align="center" valign="top">

**[GPUVM / UAPI](quard-star/os/src/gpgpu_umd.c)**

context、BO、GPUVA、两级页表、VMA treap、异步 VM_BIND、stream/event、用户复制和所有权校验。

</td>
</tr>
<tr>
<td width="33%" align="center" valign="top">

**[tgpu Runtime](quard-star/os/include/rvos/tgpu_runtime_api.h)**

CUDA 风格 current device/context、device pointer、malloc/free、同步/异步 memcpy、dim3、stream、event、device synchronize 与错误接口。

</td>
<td width="33%" align="center" valign="top">

**[SIMT 与算子](quard-star/os/gpu-kernels/)**

RV32 汇编 kernel、warp/lane 执行、基础算子、Transformer 融合算子和逐层性能归因。

</td>
<td width="33%" align="center" valign="top">

**Qwen 与工程交付**

模型资产、24 层 decode、数值 oracle、多问题真实性测试与整机硬门禁。

</td>
</tr>
</table>

<details>
<summary>📁 根目录与构建入口</summary>

| 路径 | 职责 |
|---|---|
| `shared/gpgpu_abi.h` | QEMU设备与RVOS KMD共用的wire ABI唯一真源 |
| `camp-rvosgpgpu/` | QEMU 10.2.50、quard-star平台、GPGPU设备与QTest |
| `quard-star/` | ROM Loader、OpenSBI、RVOS、KMD/UMD、算子与用户程序 |
| `linux-gpgpu-reference/` | Linux协议、算子和数值参考，不是最终运行路径 |
| `model-assets/` | Qwen FP32权重、sincos和tokenizer资产 |
| `rvosgpgpu.sh` | `deps/build/run/all`统一入口 |
| `build-rvosgpgpu.sh` | 构建QEMU/RVOS并执行17+11项QTest |
| `run-rvosgpgpu.sh` | 整机启动、Qwen生成、内存统计与硬断言 |

</details>

## 🏗️ 系统链路

```text
ROM Loader → OpenSBI → RVOS → tgpu UMD → RVOS KMD
           → PCIe ECAM / BAR / DMA → command ring → BAR4 doorbell
           → context_id → L1/L2 GPU page walk → context-tagged TLB
           → RV32 SIMT / fast kernel → fence → INTx → PLIC → task wakeup
           → Qwen2-0.5B FP32 decode → LM head → device argmax
```

**KMD 控制面**

RVOS KMD 不是简单的 MMIO wrapper，而是负责以下安全与生命周期合同：

- 枚举 PCI 设备、探测并分配 BAR、开启 Memory Space 与 Bus Master；
- 校验 task owner、opaque handle generation、GPUVA 范围、R/W/X 权限和整数溢出；
- 发布 64 字节 descriptor，维护单调 ring head/tail 和 seqno fence；
- 通过 BAR4 doorbell 通知设备，由 PLIC IRQ 唤醒 Blocked 任务；
- 传播 illegal command、page fault、timeout 和 reset 错误；
- context 销毁时回收 VMA、BO、L2 和 root 页表页。

**GPUVA 与异步 VM_BIND**

GPGPU 使用独立于 CPU Sv39 的 32 位两级地址空间：

```text
GPUVA[31:24] → L1 PDE → GPUVA[23:16] → L2 PTE → 64 KiB physical VRAM page
```

L1/L2 各 256 项；leaf PTE 携带 `VALID/LEAF/R/W/X`。TLB 以
`{context_id, generation, VPN}` 标记，避免不同 context 或 reset 代际错误复用翻译。

一次 VM_BIND batch 最多包含 32 个 MAP/UNMAP/PROTECT 操作。KMD 先在 shadow VMA 树验证
整批操作并预分配页表页，成功后一次发布 PTE、合并范围并执行一次 TLB invalidate；任何
操作失败都不会改变已发布地址空间。

**提交、同步与恢复**

`tgpuDeviceSynchronize()`在KMD锁内捕获调用前的default stream、全部活动stream、最新 VM_BIND fence 和 reset generation，随后释放锁等待。它还收割快照水位内的异步D2H暂存区，把完成数据安全回写调用task的用户缓冲区；不会因其他线程继续提交而无限延长，并返回本次快照观察到的首个异步执行错误。

watchdog 触发 reset 后 generation 递增，旧 fence 返回 stale，不能与新一代相同 seqno 错误匹配。compute fence等待使用RVOS scheduler的`Running → Blocked → IRQ wake → Ready`
路径；异步VM_BIND的软件timeline也被纳入同一个DeviceSynchronize入口水位。

<a id="cuda-api-map"></a>

## 🔁 CUDA 风格 tgpu API

以下只列当前`tgpu_runtime_api.h`真实公开的CUDA风格门面。它对齐的是使用习惯和可观察语义，不承诺CUDA源码、二进制ABI、PTX或SASS兼容。

| 当前工程API | RVOS GPGPU当前对应能力 |
|---|---|
| `tgpuGetDeviceCount` | 探测已绑定GPGPU；当前固定一台 |
| `tgpuGetDeviceProperties` | 返回VRAM、Grid/Block、shared-memory上限与GPUVM能力 |
| `tgpuSetDevice` | 选择device 0并惰性创建current context |
| `tgpuGetDevice` | 返回当前device ordinal |
| `tgpuGetCurrentContext` | 返回当前CUDA风格门面使用的context handle |
| `tgpuDeviceSynchronize` | 快照并等待当前context调用前的全部stream与VM_BIND工作 |
| `tgpuMalloc` | 分配Device Memory并返回GPUVA device pointer |
| `tgpuFree` | 同步并释放device allocation起始地址 |
| `tgpuMemcpy` | 同步H2H、H2D、D2H与Default方向推断 |
| `tgpuMemcpyAsync` | 将H2D或D2H DMA排入指定stream并立即返回 |
| `tgpuMemcpy2DAsync` | 按独立src/dst pitch异步传输二维矩形 |
| `tgpuMallocHost` | 分配连续DMA页并映射为page-locked host memory |
| `tgpuFreeHost` | 释放无在途引用的host allocation |
| `tgpuHostRegister` | 验证并登记已有Sv39用户VA页区间 |
| `tgpuHostUnregister` | 注销host区间但不释放用户原始内存 |
| `tgpuStreamCreate` | 创建默认属性的显式有序stream |
| `tgpuStreamCreateWithFlags` | 创建default或non-blocking stream |
| `tgpuStreamCreateWithPriority` | 创建带调度优先级提示的stream |
| `tgpuStreamDestroy` | 立即失效handle，未完成work结束后延迟回收 |
| `tgpuStreamQuery` | 非阻塞查询调用时stream完成水位 |
| `tgpuStreamSynchronize` | 阻塞等待指定stream的固定ticket |
| `tgpuStreamGetFlags` | 读取stream创建flags |
| `tgpuStreamGetPriority` | 读取stream调度优先级 |
| `tgpuDeviceGetStreamPriorityRange` | 返回设备支持的stream优先级范围 |
| `tgpuStreamWaitEvent` | 让目标stream后续work依赖Event point |
| `tgpuEventCreate` | 创建可记录时间戳的Event对象 |
| `tgpuEventCreateWithFlags` | 创建blocking-sync或disable-timing Event |
| `tgpuEventDestroy` | 失效Event handle并按引用生命周期回收 |
| `tgpuEventRecord` | 向stream尾部插入真实设备marker |
| `tgpuEventQuery` | 非阻塞查询最近一次record是否到达 |
| `tgpuEventSynchronize` | 阻塞到Event marker完成，不等待其后work |
| `tgpuEventElapsedTime` | 返回两个已完成Event间的毫秒时间差 |
| `tgpuLaunchKernelById` | 以Grid、Block、动态shared bytes和stream提交注册Kernel ID |
| `tgpuMakeDim3` | 构造三维Grid或Block参数 |
| `TGPU_GRID` | 构造Grid维度的CUDA风格辅助宏 |
| `TGPU_BLOCK` | 构造Block维度的CUDA风格辅助宏 |
| `tgpuGetErrorName` | 返回tgpu错误码的稳定名称 |
| `tgpuGetErrorString` | 返回tgpu错误码的人类可读说明 |
| `tgpuGetLastError` | 读取并清除当前门面的sticky error |
| `tgpuPeekAtLastError` | 读取但不清除当前门面的sticky error |

## 🧮 算子与模型优化

基础 kernel 覆盖向量运算、GEMM、RMSNorm、RoPE、Softmax、QK/PV attention、SiLU、embedding、argmax、shuffle 和 divergence。Qwen 热点进一步形成 18 个 FP32 fast-kernel ABI，主要融合边界包括：

- GEMM + bias/residual；
- SwiGLU 与 gated MLP；
- Q/K/V projection；
- KV append；
- attention decode。

一次 decoder layer 的提交经历 `25 → 15 → 12 → 10` 条命令的收敛，最终减少 60%；
Gated MLP 融合避免 `50,429,952 B` 中间 VRAM 流量。fast-kernel读取相同GPUVA权重与参数，
保持FP32累加顺序；最终token仍来自真实LM head和device argmax。ABI 7按RMSNorm、QKV、
RoPE、Attention、O Projection、GatedMLP、Down Projection、LM Head与Argmax分别统计调用、
执行/页表/线程池时间和张量字节，并用带context、权限、VM/reset generation的1024项缓存
复用已验证GPUVA宿主映射。Decode的rows=1投影进一步使用4096列上层block、64列micro-tile、
8元素AVX2和4/8/16 shape target；独立mul/add保持inner维FP32舍入次序，非AVX2宿主自动回退
标量实现。

## 📊 验证结果

以下结果由构建或运行脚本中的硬断言检查，不是人工填写的宣传数字：

| 门禁 | 当前结果 | 证明的能力 |
|---|---:|---|
| 基础设备 QTest | **17/17** | PCI配置、BAR、MMIO、DMA、SIMT寄存器、RV32/FP与低精度转换 |
| KMD/ABI QTest | **11/11** | 共享ABI、GPUVM、fence、RAS、context/TLB隔离、fault与1/2/4 Warp Worker |
| GPUVA随机状态机 | **100,000次** | reserve/map/protect/unmap、split/merge与空洞复用 |
| VM_BIND整机门禁 | **5/5批** | 原子batch、依赖fence、一次发布和范围失效 |
| context销毁 | **VMA=0、BO=0、PT page=0** | GPUVA、显存和页表生命周期无泄漏 |
| CUDA风格门面 | **UAPI 7、host pin、2D async copy与Event timing** | stream、device sync、direct/staging DMA、独立pitch二维传输、真实ring marker计时 |
| 4 Worker微基准 | **计算3.592890x、连续VRAM 3.485935x** | 7个独立QEMU进程、每进程5次中位数；相对1 Worker |
| Transformer提交 | **25 → 10条/层** | 融合后每层命令减少60% |
| Fast GPUVA缓存 | **35,641 hit / 404 miss / 404 entries** | 长期驻留权重首次验证后复用；权限与VM/reset代际参与命中 |
| Qwen权重流量归因 | **MLP 63.52%、LM Head 27.56%、QKV+O 8.92%** | 同次运行九类算子逻辑字节计数 |
| FP32 GEMV吞吐 | **4/8/16线程平均8.075/8.083/7.151 tokens/s** | 每组3个独立QEMU进程；默认4，16线程因内存竞争回退 |
| 完整推理 | **24层、GPU fault=0** | RVOS→KMD/UMD→GPGPU→argmax端到端闭环 |

最近一次整机门禁：

```text
TGPU CUDA FACADE PASS uapi=7 streams=1 vm_fence=0000000000000008 generation=2 async_bytes=280 async_query=1 2d=13x4 grid=1x1x1 block=32x1x1 event_ms_bits=<非零IEEE754> value=32
RVOSGPGPU_RUN_PASS qtest=17/17 kmd=11/11 gpuva_random=100000 vm_bind=5/5 qwen_tokens=8 challenge=generated faults=0
```

最终4096列GEMV block配置下，challenge纯decode三次平均为4线程`8.075`、8线程`8.083`、
16线程`7.151 tokens/s`；4线程中位数`8.079`且e2e略高，因此默认选择4。调优中出现过
`9.052 tokens/s`单次峰值，但不作为稳定结论。吞吐不是功能门槛，必须连同WSL负载、
CPU调度、页缓存、`fast_threads`和相同负载下的多次中位数一起解释。

## 🚀 快速开始

推荐使用WSL2 Ubuntu 24.04或原生Ubuntu 24.04。完整模型运行前建议至少有4 GiB
`MemAvailable`和15 GiB磁盘；BAR2的4 GiB是稀疏虚拟地址范围，不等于启动时提交4 GiB RAM。

**一键构建与运行**

```bash
# 首次安装依赖
./rvosgpgpu.sh deps

# 校验模型、构建QEMU/RVOS、执行全部QTest并运行完整推理
./rvosgpgpu.sh all
```

<details>
<summary>📖 分阶段执行与预期门禁</summary>

```bash
# 只构建QEMU、用户程序、RVOS和固件，并执行17+11项QTest
./rvosgpgpu.sh build

# 启动整机，运行GPUVA、VM_BIND、tgpu门面和Qwen门禁
./rvosgpgpu.sh run
```

预期尾标记：

```text
GPGPU_TESTS_PASS 17/17
GPGPU_KMD_TESTS_PASS 11/11
TGPU CUDA FACADE PASS ...
RVOSGPGPU_RUN_PASS ... faults=0
```

</details>

## ⚠️ 工程边界

- 这是QEMU软件设备与RVOS KMD，不代表RTX或RDNA真实硬件性能。
- RV32 SIMT ISA、command descriptor、GPU页表和UAPI均为项目自定义格式，不兼容CUDA、NVIDIA RM/UVM、ROCm、HSA或AMDGPU ioctl二进制ABI。
- fast-kernel是设备后端中的数值等价路径；基础kernel和QTest仍覆盖RV32解释器，但完整模型默认不会逐条解释全部GEMM指令。
- 当前`tgpuMemcpyAsync/tgpuMemcpy2DAsync`支持H2D/D2H，host allocation/registration支持
  连续页direct DMA与离散页staging fallback；D2D、scatter/gather DMA和计算/传输重叠尚未实现。
- 尚未实现`cudaMallocManaged`式统一内存、可恢复缺页迁移、完整block shared scratchpad、
  真实硬件抢占、跨进程dma-buf或多GPU/NCCL数据通路。
- RTX 4060 Laptop GPU只作为CUDA数值oracle与Nsight性能基线，不替代RVOS、QEMU设备或 RV32 kernel。

**📜 许可证**

本项目采用 [GNU Affero General Public License v3.0](LICENSE)。仓内引入或参考的第三方组件
仍分别遵循其原始许可证。

<div align="center">

**🌟 学习、复现与改进**

如果这个项目帮助你理解GPU驱动、GPU虚拟内存或异构计算，欢迎在
[Gitee仓库](https://gitee.com/bravexyz/qemucamp-rvos-gpgpu)中提出问题和改进建议。

**从RVOS到GPGPU，从页表和ring到一个真实生成的token。**

</div>
