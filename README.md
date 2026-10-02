<div align="center">

# RVOS GPGPU：自研 RISC-V 多 GPGPU 操作系统与驱动体系

**RVOS、用户态 Runtime、内核驱动与六设备 QEMU GPGPU 的端到端实现**

*从用户态提交到设备执行，再从中断返回任务调度。*

<img src=".github/assets/rvos-gpgpu-crayon-banner.png" alt="蜡笔小新与芯片小助手在电路工作台前的蜡笔手绘横幅" width="100%">

[项目概览](#项目概览) · [系统架构](#系统架构) · [HMM软件一致性](#hmm软件一致性) · [Qwen 应用](#qwen-应用) · [构建与运行](#构建与运行) · [接口范围](#接口范围)

[OA2026 参赛行动计划](competition/oa2026/PLAN.md)

[![License: AGPL v3](https://img.shields.io/badge/License-AGPL%20v3-blue.svg)](LICENSE)
[![Platform: RISC-V RV64](https://img.shields.io/badge/Platform-RISC--V%20RV64-orange.svg)](https://riscv.org/)
[![Device: QEMU 10.2.50](https://img.shields.io/badge/Device-QEMU%2010.2.50-ffcc00.svg)](https://www.qemu.org/)
[![ABI: UAPI 17 / Wire 14](https://img.shields.io/badge/ABI-UAPI%2017%20%7C%20Wire%2014-6f42c1.svg)](#接口与版本)

</div>

## 项目概览

本项目构建了运行在 QEMU RISC-V RV64 虚拟平台上的 RVOS 多 GPGPU 系统。RVOS 枚举并管理 1–6 个自定义 PCI GPGPU，用户程序经 Runtime/UMD、系统调用和 KMD 提交工作，再由设备执行、fence/中断及任务唤醒完成闭环。每卡独立的 context、BO、GPUVA、页表、ring、fence 和 reset generation 提供资源归属与故障隔离；六卡 Qwen 与 Trace 用作这条系统链路的端到端验证。项目以 [2026 QEMU Camp GPGPU 方向实验](https://qemu.gevico.online/exercise/2026/stage2/gpu/gpu-exper-manual/) 为起点持续扩展，边界仍是软件设备模型与 RVOS 驱动体系。

软件栈分为用户态和内核态两层。UMD（User-Mode Driver，用户态驱动）与 `tgpu` Runtime 把应用请求整理为受版本和句柄校验的 UAPI 调用；KMD（Kernel-Mode Driver，内核态驱动）拥有设备、内存对象、页表、命令队列和中断状态。KMD 再通过项目自定义的 wire ABI 与 QEMU 设备通信，因此运行 RVOS 路径不依赖 Linux GPU 驱动、`libcuda.so`、ROCm 或厂商固件。

项目同时保留两种设备计算路径。SIMT（Single Instruction, Multiple Threads）路径用软件解释器执行 RV32 指令，一个 warp 包含 32 个 lane，并建模分歧、scoreboard、驻留槽和可恢复缺页。Host Fast 路径则由宿主 CPU 直接执行对应算子，用于承担 Qwen 推理负载；其正确性由项目回归测试验证，但不承诺与 SIMT 路径或真实 GPU 位级等价。

## 系统架构

### 一次提交如何流动

提交链路围绕三个由驱动管理的对象展开。BO（Buffer Object）表示缓冲区对象，GPUVA（GPU Virtual Address）表示某个 context 内访问 BO 的设备虚拟地址，IB（Indirect Buffer）则是由 KMD 准备、供设备间接读取的一组命令。当前每块 IB 最多包含 64 条命令，应用不能直接把任意 guest 物理地址交给设备执行。

```text
RVOS 用户程序
  → tgpu Runtime / UMD
  → sys_gpu UAPI
  → RVOS KMD：context、BO、GPUVA、Stream、Graph
  → VRAM command ring / resident IB
  → BAR4 doorbell
  → QEMU GPGPU：RV32 SIMT 或 Host Fast
  → fence → INTx → PLIC → RVOS 唤醒等待任务
```

一次普通提交先由 Runtime/UMD 检查参数并进入 `sys_gpu`，KMD 随后解析对象句柄、访问权限和所属 context。KMD 把固定 64 字节的 wire command 放入独立的 Compute 或 Copy ring，更新相应 tail 后通过 BAR4 doorbell 通知设备；图中箭头表示控制权和状态的转移，不表示每一段都使用 DMA。两条 ring 使用独立 seqno/fence 时间线，Stream 和 Event 依赖仍由 KMD 以连续 ticket 完成顺序约束。设备完成工作后触发 INTx，PLIC 把中断交给 RVOS，KMD 更新对应引擎的完成序号并唤醒等待任务。

Graph 面向需要重复执行的有向无环任务图。实例化阶段会校验节点和依赖关系，并把可驻留的命令分块保存为 GraphExec/IB；启动阶段向 ring 提交 INDIRECT 描述符，而不是逐节点重新构造完整调用链。一个 IB 内的命令共享外层提交的故障与完成域，嵌套 INDIRECT 不被接受。

### 多GPGPU虚拟

![RVOS Runtime、KMD、双引擎与六设备拓扑](.github/assets/rvos-gpgpu-six-device-flow.svg)

默认运行配置创建 6 个相互隔离的 QEMU GPGPU 设备，`RVOSGPGPU_DEVICE_COUNT` 可将数量设为 1–6。每个设备有独立 context、GPUVA、BO、fence、reset generation 和 4 GiB VRAM 地址空间，运行脚本同时为 RVOS guest 配置 1 GiB RAM。这里的 4 GiB 是设备地址空间配置，不能解释为启动时立即占用同等数量的宿主物理内存。

图中区分了 MMIO 控制、设备取命令和数据传输。KMD 通过 BAR 窗口配置设备状态并敲 doorbell；INDIRECT 描述符让设备用 `pci_dma_read` 从 guest RAM 读取 KMD 拥有的 IB。H2D 与 D2H 命令分别通过 QEMU PCI DMA API 在 guest RAM 和设备 VRAM 间传输数据，完成通知再沿 INTx、PLIC 和 RVOS 中断处理返回。

多设备测试覆盖枚举、设备选择、资源归属、共享中断分发和定向 reset 后其他设备继续工作。卡内 D2D 走 Copy Engine，跨卡 host-staged transport 经源 D2H、页锁定主机缓冲和目标 H2D 完成；六卡 Qwen 使用这条路径串行交接同一个请求的六段计算。当前没有多请求流水，也不是 vGPU、SR-IOV、Peer、NCCL、RDMA 或跨设备 Managed 一致性。

## HMM软件一致性

### RV32 SIMT 与 Host Fast

RV32 SIMT 解释器以 32-lane warp 为基本执行单位，并用固定宿主 worker pool 推进软件驻留槽。round-robin 选择可运行 warp，scoreboard 跟踪未完成访存，分支掩码处理 lane 分歧；这些周期是模型周期，不是物理 GPU 时钟周期。该路径用于检查调度、访存和故障恢复语义，不代表 NVIDIA SM、AMD CU 或 Intel Xe EU 的实现。

Host Fast 根据受支持的 kernel ID 在宿主 CPU 上执行 GEMV、attention、Gated MLP 等对应算子，并复用 GPUVA 映射检查和设备完成路径。它服务于可重复的 Qwen 功能回归，而不是绕过 KMD 直接运行一个独立的宿主应用。回归测试验证预期 token、算子结果和错误路径，但浮点归约顺序及宿主指令实现可能不同，因此不作位级等价承诺。

### 独立页表与 Managed 迁移

[![CPU Sv39 与 GPU 两级页表之间的 64 KiB 排他迁移、缺页恢复和指令重试](.github/assets/rvos-gpgpu-hmm-flow.gif)](.github/assets/rvos-gpgpu-hmm-flow.svg)

CPU 使用 Sv39 页表，GPU context 使用独立的 32 位两级页表：L1 选择位 `[31:24]`，L2 选择位 `[23:16]`，页内偏移为 `[15:0]`。GPU 数据页因此以 64 KiB 为粒度，GPU TLB 条目带有 context 身份。相同数据在两侧的可访问性由驱动显式改变，不能把它理解为 CPU 与 GPU 共用页表。

Managed 是一种绑定单个设备的内存分配模式，它以 64 KiB 块在 guest RAM 与该设备 VRAM 之间执行排他迁移。提交 GPU 工作时，驱动先建立访问租约并撤销 CPU PTE；GPU 缺页后，只有相关驻留 warp 进入等待，KMD 完成 H2D、发布 GPU PTE 并失效对应 TLB，随后发送 `RESUME` 让故障指令重试。其他已经驻留且可运行的槽可以继续推进，但这不构成对任意 Stream 并发进度的保证。

CPU 再次访问该块时会进入回迁处理。驱动等待有效的 GPU 租约结束，撤销 GPU 映射并失效 TLB，在 D2H 成功后恢复 CPU PTE、执行 `sfence.vma`，最后重试 CPU 指令。迁移、状态校验或映射更新失败时不会发布目标侧可用映射，必要时会将块标记为 poison。

这一设计只借鉴 Linux HMM（Heterogeneous Memory Management，异构内存管理）等机制中的地址空间镜像、所有权切换和迁移思想。项目没有接入 Linux HMM，也没有实现 Linux `hmm_range_fault`、设备私有页框架或硬件缓存一致性。当前 Managed 不支持并发 CPU/GPU ownership、跨设备共享迁移、oversubscription 或跨进程共享。

## Qwen 应用

RVOS 用户态包含 [Qwen2-0.5B-Instruct](model-assets/README.md) 的 FP32 推理应用，模型配置为 24 层。单卡模式预加载完整权重，六卡模式把完整模型按字节范围制成六个实体分片，每卡只导入本段只读权重、正余弦表并保存四层 KV。应用通过 `tgpu` Runtime 创建每卡独立的工作区、Stream 和 GraphExec，按卡 0 的 Embedding 与层 0～3、卡 1～4 的中间层、卡 5 的末层和输出头执行。

普通模式每 token 共执行 219 个纯计算 Graph 节点，六卡图的节点数依次为 37、36、36、36、36、38。每个 3584 字节 hidden 边界在源段完成后用 host-staged transport 做 D2H/H2D，五个边界合计 10 次 DMA 和 35840 字节；末卡把 4 字节 next token 送回首卡再用 2 次 DMA 和 8 字节。输入上传、输出读回、Fence 与控制命令另外计数，当前单请求阶段间没有重叠；诊断图额外插入 24 个快照节点，因而不用于性能测量。

一次固定回归与一次开放 challenge 共运行 97 个完整 token 步；六卡边界合计 582 次 transport、1738628 字节载荷，两端 DMA 的数据量合计 3477256 字节。Qwen 在完成或失败时先中止在途传输，并在各卡所属设备上等待 Stream，再释放 GraphExec、Stream 与应用资源；等待失败会阻止可能仍在使用的资源被释放。运行门禁要求 `QWEN CLEANUP PASS` 先于最终 `QWEN USER PASS`，诊断模式还对 580608 个 hidden 和 165888 个当前槽 K/V FP32 值检查有限性、完整性与单卡/六卡位一致。

运行脚本包含固定 token 回归、无 oracle 的 challenge 生成、Graph 统计以及 KMD/UMD、多设备、GPUVA 和 VM_BIND 检查；全部通过后才打印 `RVOSGPGPU_RUN_PASS`。2026-10-02 的诊断单卡与六卡运行对固定回归的 27 个位置、24 层逐位比较，hidden 580608 值与当前槽 K/V 165888 值完整、有限且一致，日志为 `run-stage4-final-diag1-20261002a.log` 与 `run-stage4-final-diag6-20261002a.log`。同次普通 Trace-off 样本在每卡 8 个 Host Fast threads、8 个 Warp workers、8 个 resident Warp slots、global latency 32 cycles、29-token challenge prompt、生成 42 token、纯 decode 41 token 下，单卡与六卡 decode 分别为 15.119 和 12.777 token/s；日志为 `run-stage4-final-normal1-20261002a.log` 与 `run-stage4-final-normal6-20261002a.log`。这只是各一次样本，不是稳定吞吐或加速结论；六卡 Trace-on 的 `run-stage4-final-trace6-20261002a.log` 有 90787 条记录且 dropped、errors、incomplete 均为零，并通过两项引擎重叠门禁。阶段 5 的多请求流水仍待实现；复现步骤与代码快照见 [优化路线](Items_tobe_optimized.md)。

## 构建与运行

### 本地前置条件

推荐环境是 Ubuntu 24.04，WSL2 Ubuntu 24.04 也可使用。不下载模型可先运行 `./rvosgpgpu.sh smoke`，核对 QEMU 的 Device、KMD、Managed 与 SIMT 测试。完整构建需要 `model-assets/qwen2-0.5b-fp32.bin`、`model-assets/sincos.bin` 和完整 tokenizer；来源、离线快照和重建命令见 [模型资产说明](model-assets/README.md)。运行脚本默认要求 `/proc/meminfo` 中至少有 4 GiB `MemAvailable`，实际宿主占用随设备数、映射和执行状态变化。

```bash
./rvosgpgpu.sh deps
./rvosgpgpu.sh smoke
./rvosgpgpu.sh build
./rvosgpgpu.sh run
```

`deps` 安装 Ubuntu 构建依赖和本地 tokenizer Python 环境，`build` 校验模型校验和并构建 QEMU 与 RVOS 固件，`run` 启动完整回归。成功构建的末尾应出现 `RVOSGPGPU_BUILD_PASS`，成功运行的末尾应出现 `RVOSGPGPU_RUN_PASS`。不要只根据进程退出或中间的单项 PASS 判断整套门禁已经完成。

### 常用运行选项与 Trace

```bash
RVOSGPGPU_DEVICE_COUNT=1 ./rvosgpgpu.sh run
RVOSGPGPU_TRACE=1 ./rvosgpgpu.sh run
RVOSGPGPU_TRACE_INTERRUPTS=1 ./rvosgpgpu.sh run
```

设备数可设为 1–6，默认 6。`RVOSGPGPU_TRACE=1` 将每设备 NDJSON 保存到 `logs/gpgpu-trace.*`，正常结束后导出 Chrome/Perfetto 可打开的 `gpgpu-trace.json`，并打印 `GPU_TRACE_PATH`。`RVOSGPGPU_TRACE_INTERRUPTS=1` 独立开启 QEMU 中断日志。时间线按宿主时间绘制，QEMU 虚拟时间、RVOS tick 和模型 cycle 不能与它直接混算。

## 接口范围

### 接口与版本

用户态 UAPI 当前版本为 17，覆盖 Runtime/UMD 到 KMD 的请求结构、对象句柄和错误返回。设备 wire ABI 当前版本为 14，覆盖 KMD 与 QEMU 设备共享的寄存器、命令描述符和页表格式。两者属于不同边界，版本号不应互换，也不能由此推断 CUDA、ROCm 或其他厂商 ABI 兼容性。

| 接口组 | 当前范围 |
|---|---|
| 设备与 context | Runtime 隐式 primary；Driver 的 Create/Destroy、Get/Set/Push/Pop current 与 Primary Retain/Release/Reset |
| 内存与映射 | BO 分配/释放、32 位 GPUVA、只读预加载导入、Host pin、单设备 Managed |
| 数据传输 | H2D、D2H、2D 与卡内 D2D 由 Copy Engine 执行；H2H 由 CPU 同步完成；跨卡提供显式 host-staged transport |
| Stream、Event、内存池 | Stream 队内有序、Event 记录/等待、按 Stream 排序的异步分配与释放 |
| Graph 与 kernel | 捕获、实例化、GraphExec/IB 重放，以及显式 grid/block/shared-memory 启动参数 |
| 错误与可观测性 | 异步错误在查询或同步点返回，另有 fence、性能计数器和可选 Trace |

这张表描述当前 `tgpu` 外观和可观察语义，而不是 API 兼容声明。句柄、context、generation、GPUVA 权限和对象生命周期都会在相应边界校验，错误不会被静默转换为成功。具体结构与枚举以 `gpgpu_uapi.h` 和共享 wire ABI 头文件为准。

Runtime 调用不要求应用传入 context。`tgpuSetDevice` 选择该设备的隐式 primary context，后续普通 Runtime API 自动使用它：

```c
tgpuSetDevice(0);
tgpuMalloc(&device_ptr, bytes);
tgpuStreamCreate(&stream);
tgpuEventCreate(&event);
/* tgpuLaunchKernel(..., stream); */
```

Driver 风格接口由应用显式管理 current context。Create 会把新 regular context 压到当前 Task 的栈顶；GetCurrent 仅查询；Set、Push 和 Pop 改变当前栈；Primary Retain 返回同一 Task/设备的稳定句柄但不自动设为 current。若已经存在 Driver current context，普通 Runtime API 会隐式采用它：

```c
tgpuContextCreateOnDevice(&context, 0); /* create + push current */
tgpuMalloc(&device_ptr, bytes);         /* Runtime adopts current */
tgpuContextPopCurrent(&context);
tgpuContextDestroy(context);
```

这里的 host-thread current stack 由 RVOS `Task` 承载，因为当前用户进程模型没有进程内多线程共享；项目不提供 CUDA 二进制 ABI，也不承诺 CUDA VMM、green context、MPS 等扩展语义。

## 源码导航

| 路径 | 阅读重点 |
|---|---|
| `shared/gpgpu_abi.h` | wire ABI 14、双引擎寄存器、命令、32 位 GPU 页表和 IB 上限 |
| `tgpgpuos/hw/gpgpu/` | QEMU PCI 设备、GPUVM、command ring、SIMT、Host Fast、fault 与 Trace |
| `rscvos/os/src/gpgpu_runtime.c` | RVOS KMD 的设备初始化、提交、fence、IRQ 与 reset 路径 |
| `rscvos/os/src/gpgpu_umd.c` | UAPI 对象、BO/GPUVA、Stream/Event/Graph 与 Managed 管理 |
| `rscvos/os/lib/`、`rscvos/os/user/` | 用户态 Runtime，以及 Qwen 和接口回归程序 |
| `rscvos/os/gpu-kernels/*.S` | RVOS 当前实际构建的 RV32 设备 kernel 汇编 |
| `scripts/`、`rvosgpgpu.sh` | 依赖安装、构建、运行、门禁、Trace 导出与同步入口 |
| `linux-gpgpu-driver/` | 独立的 Linux 参考与数值验证路径，不是 RVOS 最终执行路径 |

阅读提交路径时，建议先从 UAPI 和共享 ABI 确定边界，再沿 Runtime、KMD、ring 与设备完成方向追踪。

## 工程边界

本项目的设备是 QEMU 软件模型，使用自定义 RV32 指令执行、GPU 页表、UAPI 和 wire command。它不兼容 CUDA ABI、PTX、SASS、ROCm/HSA 或真实厂商固件，也不声称复现物理 GPU 的吞吐、缓存层次和调度器。Host Fast 的宿主并行执行只能用于解释当前软件后端，不能外推为硬件加速结果。

Stream 工作按命令类型进入独立的 Compute 和 Copy ring；两者有独立 fence 身份与完成时间线，显式 Event/Stream 依赖会在前序完成后才发布后继。当前仍没有跨 context 抢占或时间片保证。性能计数与 Trace 用于分析当前软件模型；仓库不承诺固定 tokens/s、加速倍数或稳定吞吐，README 也不记录缺少复现实验上下文的性能数字。

设备复制支持 H2D、D2H、2D 与同 Context 的卡内 D2D，H2H 由 CPU 同步执行。跨卡首版提供有界 pinned host-staged transport；六卡 Qwen 在 `tgpuTransportCompletion` 核对字节数后才提交下一段，它不会自动建立跨设备 Event。P2P、NCCL、RDMA、跨设备 Managed 和多请求六阶段流水仍未实现；多设备隔离不应描述为 vGPU、SR-IOV 或生产级多租户虚拟化。

## 官方参考

项目从主流公开实现中借鉴地址空间、资源生命周期、提交、同步、故障和 reset 的设计语言，但保留自己的 RVOS KMD、wire ABI、软件 warp 与 QEMU 设备模型。不同厂商、代际和 API 层的机制不能直接等同，下面链接用于核对概念边界而非声明兼容。实现细节仍应以本仓库源码和测试门禁为准。

- NVIDIA：[CUDA Driver Context Management](https://docs.nvidia.com/cuda/cuda-driver-api/group__CUDA__CTX.html) · [Primary Context Management](https://docs.nvidia.com/cuda/cuda-driver-api/group__CUDA__PRIMARY__CTX.html) · [Runtime/Driver Interactions](https://docs.nvidia.com/cuda/cuda-runtime-api/group__CUDART__DRIVER.html) · [Open GPU Kernel Modules](https://github.com/NVIDIA/open-gpu-kernel-modules)
- AMD：[Linux AMDGPU Driver](https://docs.kernel.org/gpu/amdgpu/) · [ROCm HIP](https://rocm.docs.amd.com/projects/HIP/en/latest/)
- Intel：[Linux Xe KMD](https://docs.kernel.org/gpu/xe/) · [Mesa ANV](https://docs.mesa3d.org/drivers/anv.html) · [Level Zero](https://github.com/oneapi-src/level-zero-spec) · [Compute Runtime](https://github.com/intel/compute-runtime)
- Linux：[DMA API](https://docs.kernel.org/core-api/dma-api.html) · [HMM](https://docs.kernel.org/mm/hmm.html) · [Driver API](https://docs.kernel.org/driver-api/index.html)

## 许可证

本项目采用 [GNU Affero General Public License v3.0](LICENSE)。仓库中引入或保留的第三方组件继续遵循各自许可证，使用和再分发时应分别核对其许可文件。模型资产也应按其来源条款单独确认，AGPL-3.0 说明不替代第三方资产授权。
