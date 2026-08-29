<div align="center">

# 🚀 RVOS GPGPU

## 从自研 RVOS、原生 KMD 到两级 GPU 页表、SIMT 算子与 Qwen 推理的可验证全栈实现

简体中文

**适合操作系统、GPU 驱动、异构计算、体系结构与 AI Infra 学习和研究**

[![License](https://img.shields.io/badge/License-AGPL%20v3-blue.svg)](LICENSE)
[![Status](https://img.shields.io/badge/Status-Active-success.svg)]()
[![Platform](https://img.shields.io/badge/Platform-RISC--V%20RV64-orange.svg)]()
[![Device](https://img.shields.io/badge/Device-QEMU%20GPGPU-8a2be2.svg)]()
[![KMD](https://img.shields.io/badge/KMD-RVOS%20Native-0a7f5a.svg)]()
[![QTest](https://img.shields.io/badge/QTest-17%2F17%20%7C%2010%2F10-brightgreen.svg)]()

[🌟 项目亮点](#-项目亮点) · [🧩 项目矩阵](#-项目矩阵) · [🔁 CUDA能力对应](#cuda-api-map) · [📊 验证结果](#-验证结果) · [🚀 快速开始](#-快速开始) · [📖 复现文档](#-复现文档)

## 为什么做这个项目

</div>

GPU 软件栈通常被拆成硬件、KMD、UMD、Runtime 和算子多个黑盒。只学习 CUDA API，难以看清
一次 kernel launch 如何经过地址翻译、命令提交、中断完成和故障恢复；只写一个 QEMU 设备，
又无法回答操作系统如何安全地把 GPU 暴露给用户程序。

RVOS GPGPU 选择从系统边界重新构建这条链路：在 QEMU 中实现 PCI GPGPU，在自研 RVOS 中
实现原生 KMD 与 UMD，以两级 GPU 页表隔离 context，通过 command ring、doorbell、fence、
IRQ 和 reset generation 完成异步执行，最终让 RV32 SIMT 算子和 Qwen2-0.5B FP32 推理运行在
同一套可观测协议上。

项目借鉴 Linux DRM、NVIDIA UVM/CUDA 和 AMDGPU 的工程原则，但不复制厂商私有寄存器、页表
格式或二进制 ABI。目标是得到一套能够逐层阅读、修改、构建、注入故障和量化验证的GPGPU研究平台。

<div align="center">

**打开 GPU 软件栈黑盒，从一次 MMIO 写入追踪到一个真实 token**

</div>

## ✨ 项目亮点

<table>
<tr>
<td width="50%" valign="top">

### 🧠 RVOS 原生 KMD

在非 Linux guest 中实现 PCI ECAM、BAR 分配、Sv39 MMIO、INTx→PLIC、DMA、ring、fence、
IRQ、watchdog 和 reset，不依赖 DRM、`libcuda.so` 或 ROCm。

</td>
<td width="50%" valign="top">

### 🗺️ 独立 GPUVM

每个 context 拥有 32 位两级 GPU 页表、GPUVA 空间和 16 项 context-tagged TLB；支持
R/W/X 权限、page fault、range invalidate 与销毁零泄漏。

</td>
</tr>
<tr>
<td width="50%" valign="top">

### ⚙️ 原子异步 VM_BIND

VA reservation、物理 BO 与 VMA 映射分离；支持 fixed reserve、空洞复用、split/merge、
partial unmap、protect、shadow transaction、in/out fence 和失败整批回滚。

</td>
<td width="50%" valign="top">

### 🔄 CUDA 风格异构门面

提供 `tgpuMalloc`、`tgpuMemcpyAsync`、stream/event、`tgpuDim3`、grid/block launch 和
`tgpuDeviceSynchronize`；DMA 与 compute 进入同一 ring timeline，同时保留显式 context/BO
API 作为 KMD 精确测试接口。

</td>
</tr>
<tr>
<td width="50%" valign="top">

### 🧵 RV32 SIMT 与算子栈

实现 RV32I/M/F warp/lane 解释器、active mask、min-PC 分歧调度和 warp shuffle，运行
GEMM、RMSNorm、RoPE、Softmax、Attention、Gated MLP 等算子。

</td>
<td width="50%" valign="top">

### 🤖 Qwen 端到端推理

贯通 24 层 Qwen2-0.5B-Instruct FP32 decode、device-side KV cache、真实 LM head 与设备
argmax；融合后每层命令由 25 条降至 10 条。

</td>
</tr>
</table>

## 📦 技术栈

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

### [QEMU GPGPU](camp-rvosgpgpu/hw/gpgpu/)

PCI 设备、BAR0/BAR2/BAR4、command ring、DMA、IRQ、GPU MMU/TLB、RV32 SIMT 和
FP32 fast-kernel 后端。

</td>
<td width="33%" align="center" valign="top">

### [RVOS KMD](quard-star/os/src/gpgpu_runtime.c)

设备初始化、ring/doorbell、fence、PLIC IRQ、Blocked→Ready 唤醒、watchdog、reset 和
性能计数器。

</td>
<td width="33%" align="center" valign="top">

### [GPUVM / UAPI](quard-star/os/src/gpgpu_umd.c)

context、BO、GPUVA、两级页表、VMA treap、异步 VM_BIND、stream/event、用户复制和
所有权校验。

</td>
</tr>
<tr>
<td width="33%" align="center" valign="top">

### [tgpu Runtime](quard-star/os/include/rvos/tgpu_runtime_api.h)

CUDA 风格 current device/context、device pointer、malloc/free、同步/异步 memcpy、dim3、
stream、event、device synchronize 与错误接口。

</td>
<td width="33%" align="center" valign="top">

### [SIMT 与算子](quard-star/os/gpu-kernels/)

RV32 汇编 kernel、warp/lane 执行、基础算子、Transformer 融合算子和逐层性能归因。

</td>
<td width="33%" align="center" valign="top">

### [Qwen 与复现文档](docs/移植-P00-项目二从零复现总入口.md)

模型资产、24 层 decode、数值 oracle、多问题真实性测试，以及 P00–P26 全链路复现手册。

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
| `docs/` | P00–P26设计、源码和完整复现文档 |
| `rvosgpgpu.sh` | `deps/build/run/all`统一入口 |
| `build-rvosgpgpu.sh` | 构建QEMU/RVOS并执行17+10项QTest |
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

### KMD 控制面

RVOS KMD 不是简单的 MMIO wrapper，而是负责以下安全与生命周期合同：

- 枚举 PCI 设备、探测并分配 BAR、开启 Memory Space 与 Bus Master；
- 校验 task owner、opaque handle generation、GPUVA 范围、R/W/X 权限和整数溢出；
- 发布 64 字节 descriptor，维护单调 ring head/tail 和 seqno fence；
- 通过 BAR4 doorbell 通知设备，由 PLIC IRQ 唤醒 Blocked 任务；
- 传播 illegal command、page fault、timeout 和 reset 错误；
- context 销毁时回收 VMA、BO、L2 和 root 页表页。

### GPUVA 与异步 VM_BIND

GPGPU 使用独立于 CPU Sv39 的 32 位两级地址空间：

```text
GPUVA[31:24] → L1 PDE → GPUVA[23:16] → L2 PTE → 64 KiB physical VRAM page
```

L1/L2 各 256 项；leaf PTE 携带 `VALID/LEAF/R/W/X`。TLB 以
`{context_id, generation, VPN}` 标记，避免不同 context 或 reset 代际错误复用翻译。

一次 VM_BIND batch 最多包含 32 个 MAP/UNMAP/PROTECT 操作。KMD 先在 shadow VMA 树验证
整批操作并预分配页表页，成功后一次发布 PTE、合并范围并执行一次 TLB invalidate；任何
操作失败都不会改变已发布地址空间。

### 提交、同步与恢复

`tgpuDeviceSynchronize()`在KMD锁内捕获调用前的default stream、全部活动stream、最新
VM_BIND fence 和 reset generation，随后释放锁等待。它还收割快照水位内的异步D2H暂存区，
把完成数据安全回写调用task的用户缓冲区；不会因其他线程继续提交而无限延长，并返回本次
快照观察到的首个异步执行错误。

watchdog 触发 reset 后 generation 递增，旧 fence 返回 stale，不能与新一代相同 seqno
错误匹配。compute fence等待使用RVOS scheduler的`Running → Blocked → IRQ wake → Ready`
路径；异步VM_BIND的软件timeline也被纳入同一个DeviceSynchronize入口水位。

## 💻 异构编程模型

CPU 负责资源与提交，GPU 负责 device address space 中的执行。CPU Sv39 指针不能直接作为
GPUVA，GPU device pointer 也不能被普通用户代码直接解引用；数据通过 KMD 管理的 DMA 在
host memory 与 GPU global memory 之间移动。

```c
#include <rvos/tgpu_runtime_api.h>

tgpuStream_t stream;
void *input_dev;
void *output_dev;
void *args_dev;

tgpuSetDevice(0);
tgpuStreamCreate(&stream);
tgpuMalloc(&input_dev, bytes);
tgpuMalloc(&output_dev, bytes);
tgpuMalloc(&args_dev, sizeof(args));

tgpuMemcpyAsync(input_dev, input, bytes,
                tgpuMemcpyHostToDevice, stream);
tgpuMemcpyAsync(args_dev, &args, sizeof(args),
                tgpuMemcpyHostToDevice, stream);

tgpuLaunchKernelById(kernel_id, args_dev,
                     TGPU_GRID(grid_x, grid_y, grid_z),
                     TGPU_BLOCK(block_x, block_y, block_z),
                     dynamic_shared_bytes, stream);

tgpuMemcpyAsync(output, output_dev, bytes,
                tgpuMemcpyDeviceToHost, stream);
tgpuDeviceSynchronize();
```

普通或物理离散host buffer通过16 MiB KMD暂存池传输；`tgpuMallocHost`创建物理连续、CPU可访问
的page-locked buffer，`tgpuHostRegister`登记已有buffer，连续页可直接DMA。host对象用generation
handle与in-flight引用防止在DMA完成前释放。`tgpuMemcpy2DAsync`把独立host/device pitch的完整
矩形作为一个stream work提交。当前支持H2D/D2H；尚未实现D2D、scatter/gather和独立copy
engine并行。

`tgpuDim3`、`TGPU_GRID()`和`TGPU_BLOCK()`表达三维执行几何。设备按照
`grid → block → warp → lane`展开，一个warp为32 lane；kernel仍由本项目数值ID注册表选择，
不执行PTX/SASS，也不把host function pointer伪装成GPU kernel。

<a id="cuda-api-map"></a>

## 🔁 CUDA 概念与 tgpu 能力对应

这里的“对应”表示解决相似的异构计算问题，不代表CUDA源码兼容、二进制ABI兼容或底层硬件
实现相同。CUDA Runtime使用隐式current device/context；RVOS的新门面提供相似使用方式，
底层显式context/BO接口继续服务KMD测试与VMM控制。

| CUDA概念/API | RVOS GPGPU对应能力 | 当前语义与边界 |
|---|---|---|
| `cudaMalloc` | `tgpuMalloc` | 分配GPU global memory并返回GPUVA形态的device pointer；CPU不能直接解引用 |
| CUDA Driver VMM | `tgpuVaReserve` + `tgpuMemCreate` + `tgpuVmBind` | VA、物理BO、映射与R/W/X权限分离；支持异步原子batch、in/out fence、split/merge和range TLB invalidate |
| `cudaFree` | `tgpuFree` | 由UMD device-pointer registry找到BO并同步释放；只接受allocation起始地址 |
| `cudaMemcpy` | `tgpuMemcpy` | 支持H2H、H2D、D2H和Default方向推断；设备搬运当前为context同步后的4 KiB bounce DMA；D2D返回NOT_SUPPORTED |
| `cudaMemcpyAsync` | `tgpuMemcpyAsync` | H2D/D2H进入指定stream；连续registered/allocated host区间走direct DMA，其余走staging；D2D未实现 |
| `cudaMemcpy2DAsync` | `tgpuMemcpy2DAsync` | 支持独立src/dst pitch的H2D/D2H；一个矩形对应一个stream ticket和DMA2D descriptor |
| `cudaMallocHost` / `cudaFreeHost` | `tgpuMallocHost` / `tgpuFreeHost` | KMD分配连续DMA页并映射到用户态；有在途DMA时free返回BUSY |
| `cudaHostRegister` / `cudaHostUnregister` | `tgpuHostRegister` / `tgpuHostUnregister` | 登记已有用户VA；连续页direct DMA，离散页回退staging；unregister不释放用户内存 |
| CUDA stream | `tgpuStream_t`、`tgpuStreamCreate/Destroy/Query/Synchronize` | 一个default加最多8个显式stream；每流16项software FIFO、logical ticket、IRQ等待，destroy立即失效并延迟回收 |
| stream flags/priority | `tgpuStreamCreateWithFlags/Priority`、`tgpuStreamGetFlags/Priority` | non-blocking控制legacy default栅栏；priority参与ready FIFO选择和同级轮转，不抢占已运行kernel |
| stream event依赖 | `tgpuStreamWaitEvent` | 把event logical point加入目标流未来work的依赖集 |
| CUDA event | `tgpuEventCreateWithFlags/Record/Query/Synchronize/ElapsedTime` | 真实marker进入stream FIFO和物理ring；设备执行点写纳秒时间戳，支持disable timing、重复record和跨流依赖 |
| `cudaStreamSynchronize` | `tgpuStreamSynchronize` | 等待调用时固定logical ticket，软件FIFO发布后通过RVOS Blocked/IRQ wake等待hardware fence |
| `cudaDeviceSynchronize` | `tgpuDeviceSynchronize()` | 快照当前context的default、active与retiring stream timeline、VM_BIND fence和reset generation；不追逐后续提交 |
| `cudaLaunchKernel` | `tgpuLaunchKernelById` | 使用`tgpuDim3`、grid、block、dynamic shared bytes和stream；kernel是项目注册ID，不是CUDA function pointer/PTX/SASS |
| CUDA Grid/Block/Thread | `tgpuDim3`、`TGPU_GRID()`、`TGPU_BLOCK()`与RV32线程身份ABI | 支持三维launch geometry和32-lane warp；当前汇编kernel主要使用线性thread身份，不等价于CUDA C++内建变量 |
| CUDA global memory | GPUVA映射的BAR2 VRAM | 每个用户context拥有独立两级GPU页表；TLB以context、generation和VPN隔离 |
| CUDA block shared memory | launch中的`shared_memory`字段与64 KiB上限校验 | 尚未实现可由所有RV32 load/store完整访问的per-block scratchpad，不能宣称等价于`__shared__` |
| `cudaMallocManaged` | 暂无完整对应 | 尚无CPU/GPU同指针、可恢复fault、页迁移、dirty ownership和自动一致性 |
| CUDA error API | `tgpuGetErrorName/String/GetLastError/PeekAtLastError` | 已提供门面sticky error；异步执行错误在query/synchronize边界被观察和记录 |

完整逐API地图见
[P23 CUDA API与RVOS能力对应审计](docs/移植-P23-CUDA-API与RVOS能力对应审计.md)，
stream对象、UAPI、fence、event依赖和延迟销毁的逐文件重建见
[P24 CUDA Stream语义与RVOS底层实现](docs/移植-P24-CUDA-Stream底层实现.md)，Event marker与计时见
[P26 CUDA Event底层实现](docs/移植-P26-CUDA-Event底层实现.md)。

## 🧮 算子与模型优化

基础 kernel 覆盖向量运算、GEMM、RMSNorm、RoPE、Softmax、QK/PV attention、SiLU、
embedding、argmax、shuffle 和 divergence。Qwen 热点进一步形成 18 个 FP32 fast-kernel
ABI，主要融合边界包括：

- GEMM + bias/residual；
- SwiGLU 与 gated MLP；
- Q/K/V projection；
- KV append；
- attention decode。

一次 decoder layer 的提交经历 `25 → 15 → 12 → 10` 条命令的收敛，最终减少 60%；
Gated MLP 融合避免 `50,429,952 B` 中间 VRAM 流量。fast-kernel读取相同GPUVA权重与参数，
保持FP32累加顺序；最终token仍来自真实LM head和device argmax。

## 📊 验证结果

以下结果由构建或运行脚本中的硬断言检查，不是人工填写的宣传数字：

| 门禁 | 当前结果 | 证明的能力 |
|---|---:|---|
| GPGPU device QTest | **27/27（含17项原始用例）** | BAR、MMIO、DMA、RV32、ring、IRQ、Event marker、异常与reset |
| KMD/ABI QTest | **10/10** | 共享ABI、GPUVM、fence、RAS、context/TLB隔离与fault |
| GPUVA随机状态机 | **100,000次** | reserve/map/protect/unmap、split/merge与空洞复用 |
| VM_BIND整机门禁 | **5/5批** | 原子batch、依赖fence、一次发布和范围失效 |
| context销毁 | **VMA=0、BO=0、PT page=0** | GPUVA、显存和页表生命周期无泄漏 |
| CUDA风格门面 | **UAPI 7、host pin、2D async copy与Event timing** | stream、device sync、direct/staging DMA、独立pitch二维传输、真实ring marker计时 |
| Transformer提交 | **25 → 10条/层** | 融合后每层命令减少60% |
| 完整推理 | **24层、GPU fault=0** | RVOS→KMD/UMD→GPGPU→argmax端到端闭环 |

最近一次整机门禁：

```text
TGPU CUDA FACADE PASS uapi=7 streams=1 vm_fence=0000000000000008 generation=2 async_bytes=280 async_query=1 2d=13x4 grid=1x1x1 block=32x1x1 event_ms_bits=<非零IEEE754> value=32
RVOSGPGPU_RUN_PASS qtest=17/17 kmd=10/10 gpuva_random=100000 vm_bind=5/5 qwen_tokens=8 challenge=generated faults=0
```

受控空闲宿主上的纯decode历史观测约为`6.1–6.6 tokens/s`；完整联合门禁样本为
`4.953/5.570 tokens/s`，高宿主负载时曾降至`2.4–2.7 tokens/s`。吞吐不是功能门槛，必须
连同宿主内存、线程与日志口径解释，详见
[P20 Qwen多问题真实性与吞吐复现](docs/移植-P20-Qwen多问题真实性与吞吐复现.md)。

## 🚀 快速开始

推荐使用WSL2 Ubuntu 24.04或原生Ubuntu 24.04。完整模型运行前建议至少有4 GiB
`MemAvailable`和15 GiB磁盘；BAR2的4 GiB是稀疏虚拟地址范围，不等于启动时提交4 GiB RAM。

### 一键构建与运行

```bash
# 首次安装依赖
./rvosgpgpu.sh deps

# 校验模型、构建QEMU/RVOS、执行全部QTest并运行完整推理
./rvosgpgpu.sh all
```

<details>
<summary>📖 分阶段执行与预期门禁</summary>

```bash
# 只构建QEMU、用户程序、RVOS和固件，并执行17+10项QTest
./rvosgpgpu.sh build

# 启动整机，运行GPUVA、VM_BIND、tgpu门面和Qwen门禁
./rvosgpgpu.sh run
```

预期尾标记：

```text
GPGPU_TESTS_PASS 17/17
GPGPU_KMD_TESTS_PASS 10/10
TGPU CUDA FACADE PASS ...
RVOSGPGPU_RUN_PASS ... faults=0
```

</details>

## 📖 复现文档

完整文档保存在`docs/`，从零学习应先进入
[P00 项目二从零复现总入口](docs/移植-P00-项目二从零复现总入口.md)，再按P01–P26顺序推进。

| 学习方向 | 推荐文档 |
|---|---|
| QEMU设备、BAR、ring与QTest | [P05 造GPU设备与17项QTest](docs/移植-P05-造GPU设备与17项QTest.md) |
| KMD、UAPI与算子调用链 | [P16 KMD与算子深度优化复现手册](docs/移植-P16-KMD与算子深度优化复现手册.md) |
| scheduler阻塞与IRQ唤醒 | [P19 异步Ring与调度器等待](docs/移植-P19-异步Ring与调度器等待复现.md) |
| 两级GPU页表与TLB | [P21 GPU两级页表与Context TLB](docs/移植-P21-GPU两级页表与Context-TLB复现.md) |
| GPUVA与异步VM_BIND | [P22 GPUVA与异步VM_BIND](docs/移植-P22-GPUVA与异步VM_BIND复现.md) |
| CUDA风格API与能力边界 | [P23 CUDA API与RVOS能力对应审计](docs/移植-P23-CUDA-API与RVOS能力对应审计.md) |
| CUDA Stream底层实现 | [P24 CUDA Stream语义与RVOS底层实现](docs/移植-P24-CUDA-Stream底层实现.md) |
| RVOS与GPGPU内存管理 | [P25 完整内存管理复现](docs/移植-P25-RVOS与GPGPU内存管理完整复现.md) |
| CUDA Event底层实现 | [P26 Event marker与设备计时](docs/移植-P26-CUDA-Event底层实现.md) |

## ⚠️ 工程边界

- 这是QEMU软件设备与RVOS KMD，不代表RTX或RDNA真实硬件性能。
- RV32 SIMT ISA、command descriptor、GPU页表和UAPI均为项目自定义格式，不兼容
  CUDA、NVIDIA RM/UVM、ROCm、HSA或AMDGPU ioctl二进制ABI。
- fast-kernel是设备后端中的数值等价路径；基础kernel和QTest仍覆盖RV32解释器，但完整模型
  默认不会逐条解释全部GEMM指令。
- 当前`tgpuMemcpyAsync/tgpuMemcpy2DAsync`支持H2D/D2H，host allocation/registration支持
  连续页direct DMA与离散页staging fallback；D2D、scatter/gather DMA和计算/传输重叠尚未实现。
- 尚未实现`cudaMallocManaged`式统一内存、可恢复缺页迁移、完整block shared scratchpad、
  真实硬件抢占、跨进程dma-buf或多GPU/NCCL数据通路。
- RTX 4060 Laptop GPU只作为CUDA数值oracle与Nsight性能基线，不替代RVOS、QEMU设备或
  RV32 kernel。

## 🔗 官方参考资料

项目只吸收以下资料中的设计原则；没有复制厂商私有ABI或宣称硬件兼容。

### NVIDIA / CUDA

- [CUDA Programming Model](https://docs.nvidia.com/cuda/cuda-programming-guide/01-introduction/programming-model.html)：grid/block/thread、SIMT与host/device分层。
- [CUDA Runtime Memory Management](https://docs.nvidia.com/cuda/cuda-runtime-api/group__CUDART__MEMORY.html)：global、managed、shared memory与copy语义边界。
- [CUDA Runtime Device Management](https://docs.nvidia.com/cuda/cuda-runtime-api/group__CUDART__DEVICE.html)：DeviceSynchronize与异步错误返回语义。
- [CUDA Virtual Memory Management](https://docs.nvidia.com/cuda/cuda-programming-guide/04-special-topics/virtual-memory-management.html)：VA reserve、physical create、map与access分离。
- [NVIDIA Open GPU Kernel Modules](https://github.com/NVIDIA/open-gpu-kernel-modules)：KMD/UVM模块边界、fault信息与对象生命周期。
- [NVIDIA UVM TLB batching](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/main/kernel-open/nvidia-uvm/uvm_tlb_batch.c)：聚合页表更新范围后批量失效。

### AMD / Linux DRM

- [AMDGPU Ring Buffer](https://docs.kernel.org/gpu/amdgpu/ring-buffer.html)：rptr/wptr、producer-consumer与doorbell发布。
- [AMDGPU Driver Core](https://docs.kernel.org/gpu/amdgpu/driver-core.html)：queue、IB、BO、VM与interrupt职责划分。
- [AMDGPU GPUVM](https://github.com/torvalds/linux/blob/master/drivers/gpu/drm/amd/amdgpu/amdgpu_vm.c)：per-VM页表、VMID、更新fence与TLB flush。
- [DRM GPUVM](https://github.com/torvalds/linux/blob/master/drivers/gpu/drm/drm_gpuvm.c)：GPUVA mapping元数据与BO生命周期分离。
- [DRM VM_BIND Locking](https://docs.kernel.org/gpu/drm-vm-bind-locking.html)：VM、VMA、BO与fence的锁顺序。
- [DRM Asynchronous VM_BIND](https://docs.kernel.org/6.15/gpu/drm-vm-bind-async.html)：operation batch、输入依赖和输出完成fence。
- [Linux DMA Fence](https://docs.kernel.org/driver-api/dma-buf.html)：异步工作完成、错误传播和资源生命周期。

### QEMU / RISC-V

- [QEMU Device Emulation](https://www.qemu.org/docs/master/devel/index.html)：QOM、MemoryRegion、PCI设备生命周期与QTest。
- [RISC-V ISA Specifications](https://github.com/riscv/riscv-isa-manual)：RV32I/M/F解释执行语义。
- [OpenSBI Documentation](https://github.com/riscv-software-src/opensbi/tree/master/docs)：M-mode固件、platform ops与Supervisor入口。

## 📜 许可证

本项目采用 [GNU Affero General Public License v3.0](LICENSE)。仓内引入或参考的第三方组件
仍分别遵循其原始许可证。

<div align="center">

## 🌟 学习、复现与改进

如果这个项目帮助你理解GPU驱动、GPU虚拟内存或异构计算，欢迎在
[Gitee仓库](https://gitee.com/bravexyz/qemucamp-rvos-gpgpu)中提出问题和改进建议。

**从RVOS到GPGPU，从页表和ring到一个真实生成的token。**

</div>
