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

一次普通 kernel launch 会先经过 task owner、opaque handle、VMA 和 R/W/X 权限检查，再由 KMD把 64 字节 descriptor 发布到 VRAM Command Ring并写BAR4 Doorbell；固定DAG则在Instantiate阶段编译为KMD常驻GraphExec，Launch只传16字节handle请求，Ring中只放固定数量的DMA-visible IB描述符。QEMU设备以`context_id`选择L1/L2 GPU页表，通过context-tagged TLB将GPUVA翻译为物理VRAM，随后执行RV32 SIMT Kernel或数值等价Fast-kernel；完成、page fault、非法命令和timeout
都通过 Fence 与 INTx→PLIC 返回，等待任务沿 `Running → Blocked → Ready` 被中断唤醒。Watchdog Reset 会递增 generation，使旧 Fence、旧 Handle 与新一代任务无法错误匹配。

计算面同时保留真实性路径和整机推理路径：21个RV32汇编Kernel运行在支持Grid、Block、Warp、32 Lane、active mask、min-PC分歧和Shuffle的解释器上，由固定8个持久CPU Worker并行模拟；Qwen2-0.5B FP32由RVOS ELF Loader启动为普通U-mode程序，而不是内核启动自测。它只通过CUDA风格`tgpu` Runtime和UAPI创建context、分配GPUVA，并用一个221节点Token GraphExec完成Embedding、24层Decoder、Final Norm、LM Head与Argmax。2.52 GB预加载模型由KMD以只读imported BO映射进该进程的两级GPU页表，宿主层同样使用只读文件页，用户程序既拿不到物理BAR2 offset，也不能把权重改成可写映射；计算仍完整经过KMD、GPUVM、IB/Ring、Fence、IRQ与reset generation。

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

提供`tgpuMalloc`、`tgpuMemcpyAsync`、stream/event、`tgpuDim3`、grid/block launch、`tgpuDeviceSynchronize`与Graph capture/instantiate/launch；Instantiate把固定DAG编译成KMD常驻GraphExec，Launch用一次handle UAPI和常数个INDIRECT描述符重放常驻IB。

</td>
</tr>
<tr>
<td width="50%" valign="top">

**🧵 RV32 SIMT 与算子栈**

实现 RV32I/M/F warp/lane 解释器、active mask、min-PC 分歧调度和 warp shuffle，运行GEMM、RMSNorm、RoPE、Softmax、Attention、Gated MLP 等算子。

</td>
<td width="50%" valign="top">

**🤖 Qwen 端到端推理**

以独立U-mode ELF程序贯通24层Qwen2-0.5B-Instruct FP32 decode、device-side KV cache、真实LM head与设备argmax；每个44节点Decoder GraphExec覆盖连续4层，模型权重通过KMD只读导入而非内核直传物理offset。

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

**[用户态 Qwen](quard-star/os/user/tgpuqwen.c)**

 U-mode Runtime调用、只读预加载BO导入、单个221节点Token GraphExec、数值oracle、多问题生成与整机硬门禁。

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
           → U-mode Qwen ELF → 4-layer GraphExec/IB → LM head → device argmax
```

**KMD 控制面**

RVOS KMD 不是简单的 MMIO wrapper，而是负责以下安全与生命周期合同：

- 枚举 PCI 设备、探测并分配 BAR、开启 Memory Space 与 Bus Master；
- 校验 task owner、opaque handle generation、GPUVA 范围、R/W/X 权限和整数溢出；
- 普通提交发布64字节descriptor；Graph提交管理常驻GraphExec与8槽IB池，Ring只发布INDIRECT；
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
| `tgpuImportPreloaded` | 让KMD按资源种类选择可信预加载区，创建只读imported BO并映射到当前context GPUVA；不向用户暴露物理offset |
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
| `tgpuStreamBeginCapture` | 令显式stream进入捕获态，后续Kernel、1D Async Copy和Event只生成DAG节点而不提交设备 |
| `tgpuStreamEndCapture` | 结束origin stream捕获，校验跨流分支已借Event重新汇合并返回静态Graph模板 |
| `tgpuEventCreate` | 创建可记录时间戳的Event对象 |
| `tgpuEventCreateWithFlags` | 创建blocking-sync或disable-timing Event |
| `tgpuEventDestroy` | 失效Event handle并按引用生命周期回收 |
| `tgpuEventRecord` | 向stream尾部插入真实设备marker |
| `tgpuEventQuery` | 非阻塞查询最近一次record是否到达 |
| `tgpuEventSynchronize` | 阻塞到Event marker完成，不等待其后work |
| `tgpuEventElapsedTime` | 返回两个已完成Event间的毫秒时间差 |
| `tgpuGraphInstantiate` | 检查DAG依赖和环，拓扑排序并生成可重复启动的GraphExec快照 |
| `tgpuGraphLaunch` | 发送16字节KMD GraphExec handle请求，以常数个INDIRECT描述符和一次doorbell重放常驻IB链 |
| `tgpuGraphDestroy` | 销毁静态Graph模板；已经实例化的GraphExec仍可使用 |
| `tgpuGraphExecDestroy` | 销毁可执行图并通过generation拒绝旧handle |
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
保持FP32累加顺序；最终token仍来自真实LM head和device argmax。性能计数器ABI按RMSNorm、QKV、
RoPE、Attention、O Projection、GatedMLP、Down Projection、LM Head与Argmax分别统计调用、
执行/页表/线程池时间和张量字节，并用带context、权限、VM/reset generation的1024项缓存
复用已验证GPUVA宿主映射。Decode的rows=1投影进一步使用128-inner K-block、64列寄存器tile、
8元素AVX2和固定8线程Fast Pool；独立mul/add保持inner维FP32舍入次序，非AVX2宿主自动回退
标量实现。QKV只提交一次Pool批次，GatedMLP、Down Projection与Residual在一次Fast调用内完成，
LM Head与Argmax融合后不再向VRAM落盘完整logits。

## 📊 验证结果

以下结果由构建或运行脚本中的硬断言检查，不是人工填写的宣传数字：

| 门禁 | 当前结果 | 证明的能力 |
|---|---:|---|
| 基础设备 QTest | **17/17** | PCI配置、BAR、MMIO、DMA、SIMT寄存器、RV32/FP与低精度转换 |
| KMD/ABI QTest | **11/11** | 共享ABI、GPUVM、fence、RAS、context/TLB隔离、fault与固定8 Warp Worker |
| GPUVA随机状态机 | **100,000次** | reserve/map/protect/unmap、split/merge与空洞复用 |
| VM_BIND整机门禁 | **5/5批** | 原子batch、依赖fence、一次发布和范围失效 |
| context销毁 | **VMA=0、BO=0、PT page=0** | GPUVA、显存和页表生命周期无泄漏 |
| CUDA风格门面 | **UAPI 10、Graph capture/instantiate/launch** | stream、device sync、host pin、2D async、Event timing、最多64节点DAG与只读预加载BO导入 |
| Graph提交微基准 | **31.634x（本次整机）** | 12节点、8轮；普通提交369,523 μs，Graph handle提交11,681 μs |
| Worker配置 | **8 Fast + 8 Warp Worker** | Fast GEMV与RV32 SIMT分别使用固定常驻线程池；整个QEMU不绑死到8个CPU |
| Token Graph | **221节点 → 4个常驻IB → 1次Doorbell/Fence/IRQ** | Launch不逐节点复制、校验或入Ring |
| Fast GPUVA缓存 | **126,134 hit / 742 miss / 742 entries** | 长期驻留权重首次验证后复用；权限与VM/reset代际参与命中 |
| Qwen权重流量归因 | **MLP 63.52%、LM Head 27.56%、QKV+O 8.92%** | 同次运行九类算子逻辑字节计数 |
| FP32 GEMV | **K=128、64列普通tile、32列Gate/Up双投影tile** | AVX2寄存器累加、固定8 Worker、保持inner顺序且禁用FMA |
| 用户态完整推理 | **24层、1个221节点Token GraphExec、GPU fault=0** | U-mode ELF→Runtime/UAPI v10→KMD GraphExec/IB→GPUVA→GPGPU→argmax闭环 |
| 用户态Graph闭合 | **回归27 launches/5,967 nodes；Challenge 70/15,470** | 每次forward只提交一个Graph work和一个outer Fence |
| 模型内存 | **约142 MiB匿名 + 2.48 GiB文件页，Swap=0** | 权重宿主映射与KMD imported BO均只读，避免MAP_PRIVATE COW |

最近一次整机门禁：

```text
TGPU CUDA FACADE PASS uapi=10 streams=1 vm_fence=0000000000000008 generation=2 async_bytes=280 async_query=1 2d=13x4 grid=1x1x1 block=32x1x1 event_ms_bits=<非零IEEE754> graph=6x2 value=32
TGPU GRAPH PERF rounds=8 nodes=12 ordinary_submit_us=<实测> graph_submit_us=<实测> submit_speedup_milli=<实测>
RVOSGPGPU_RUN_PASS qtest=17/17 kmd=11/11 gpuva_random=100000 vm_bind=5/5 qwen_tokens=8 challenge=generated faults=0
```

当前完整U-mode GraphExec/IB路径同一次运行测得：短回归纯decode `9.004 tokens/s`，42-token Challenge纯decode `10.672 tokens/s`。结果来自固定8/8 Worker、只读文件backing、Fast GPUVA缓存、K=128微内核以及正确BH/IRQ/WFI链路；不是把历史峰值、内核自测或物理offset快路径包装成用户态结果。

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
