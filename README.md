<div align="center">

# RVOS GPGPU

**在 RISC-V RV64 自研操作系统中贯通原生 GPU 驱动、虚拟设备、SIMT 执行与 Qwen 用户态推理**

*把系统画清楚，把边界讲明白。*

<img src=".github/assets/rvos-gpgpu-crayon-banner.png" alt="蜡笔小新与芯片小助手在电路工作台前的蜡笔手绘横幅" width="100%">

[🚀 快速开始](#快速开始) · [🧩 核心能力](#核心能力) · [🖥️ 多卡 GPGPU 虚拟化](#多卡-gpgpu-虚拟化) · [🧠 HMM 软件一致性](#hmm-软件一致性与执行模型) · [🛠️ API 能力](#api-能力)

[![License: AGPL v3](https://img.shields.io/badge/License-AGPL%20v3-blue.svg)](LICENSE)
[![Platform: RISC-V RV64](https://img.shields.io/badge/Platform-RISC--V%20RV64-orange.svg)](https://riscv.org/)
[![Device: QEMU 10.2.50](https://img.shields.io/badge/Device-QEMU%2010.2.50-ffcc00.svg)](https://www.qemu.org/)
[![ABI: UAPI 15 / Wire 12](https://img.shields.io/badge/ABI-UAPI%2015%20%7C%20Wire%2012-6f42c1.svg)](#工程边界)

</div>

RVOS GPGPU 在自研 RVOS 与 QEMU 中重建一条可追踪的 GPU 软件栈：U-mode 程序经 Runtime、UMD 和原生 KMD 访问 PCI GPGPU，设备发现、地址映射、命令提交、完成中断及 reset 都经过操作系统。应用只持有受校验的 context、BO、GPUVA、Stream、Event 和 Graph 句柄；QEMU 设备消费 KMD 发布的 wire command，不依赖 Linux GPU 驱动、`libcuda.so` 或 ROCm。

计算侧同时提供 RV32IMF SIMT 软件执行模型和数值等价的 Host Fast 后端：前者复现 32-lane warp、分歧、scoreboard、resident slot 与可恢复缺页等待，后者支撑 Qwen2-0.5B FP32 用户态推理。模型权重以只读 imported BO 进入 GPUVM，token decode 重放 KMD 常驻 GraphExec/IB；所有性能结论都区分软件模型与真实 GPU 硬件。

## 快速开始

推荐使用原生 Ubuntu 24.04 或 WSL2 Ubuntu 24.04。运行脚本要求至少有 4 GiB `MemAvailable`；默认六设备完整模型的实际占用取决于模型映射和执行状态。BAR2 的 4 GiB 是稀疏虚拟地址范围，不代表启动时立即提交等量宿主内存。

```bash
# 安装依赖
./rvosgpgpu.sh deps

# 构建并启动完整运行
./rvosgpgpu.sh all

# 分开执行
./rvosgpgpu.sh build
./rvosgpgpu.sh run

# 可选：启用统一 GPU 时间线
RVOSGPGPU_TRACE=1 ./rvosgpgpu.sh run
```

启用时间线后，运行结果会打印 `GPU_TRACE_PATH`；对应的 `logs/gpgpu-trace.*` 目录同时保存逐设备 NDJSON 原始记录和可由 Chrome/Perfetto 打开的 JSON。

## 核心能力

以下名称采用常见 GPU 编程与驱动术语，具体能力以 RVOS 当前实现为准，不表示 CUDA API、ABI 或硬件兼容。

| 能力 | 当前实现 |
|---|---|
| TGPU Driver Stack / Multi-Device | RVOS KMD 贯通 PCI、MMIO、DMA、提交与完成，默认 6 卡隔离并支持定向 reset |
| TGPU VMM / Unified Memory | 每 context 使用独立两级页表；Managed 保持同数值 VA，并以 64 KiB 块排他迁移 |
| TGPU Stream / Event / Graph | Stream、Event 与 Graph 落到 RVOS 对象，重复 DAG 可实例化为常驻 GraphExec/IB |
| TGPU Stream-ordered Memory Pool | 异步分配和释放遵守 Stream/Event 顺序，并提供阈值与用量统计 |
| TGPU SIMT / Warp Scheduler | 32-lane warp 由 resident slot、scoreboard 与 round-robin 推进，并支持 per-warp 可恢复缺页 |
| TGPU Host Fast Backend | GPUVA mapping cache、AVX2 GEMV 与融合算子提供数值等价执行路径 |
| TGPU Profiling / Trace | 可选统一时间线贯通 Runtime、KMD、软件队列、Engine 工作、Fence、IRQ、Task Ready 与 fault/migration，并导出 Chrome/Perfetto JSON |

## 执行链路

```text
U-mode 应用 → tgpu Runtime / UMD → sys_gpu UAPI → RVOS KMD
  → GPUVA / BO / Stream / GraphExec → Command Ring 或 resident IB
  → BAR4 Doorbell → QEMU GPGPU → RV32 SIMT 或 Host Fast
  → Fence → INTx → PLIC → RVOS 唤醒等待任务
```

普通 Stream 以 FIFO 顺序推进，重复 DAG 则在 Instantiate 阶段固化为常驻 GraphExec/IB；当前 Token Graph 把 221 个逻辑节点编译为 4 个 resident IB，一次 Launch 最终对应 1 次 doorbell、1 个完成 fence 和 1 次 IRQ。Managed 缺页进入可恢复迁移；只有不可恢复的非法命令、GPUVA 权限违规、超时或过期 fence 才在所属设备故障域内终止，不允许跨设备复用句柄或静默继续执行。

## 多卡 GPGPU 虚拟化

<img src=".github/assets/rvos-gpgpu-six-device-flow.svg" alt="RVOS Runtime、KMD、PCIe BAR、DMA、六卡目标拓扑、设备执行分支与中断唤醒的逐卡动态演示" width="100%">

图示把控制、MMIO 与 DMA 三条路径分开：Runtime/UMD 通过 UAPI 进入 KMD；KMD 经 BAR2 CPU MMIO 窗口把 Ring 和页表写入设备 VRAM，再更新 BAR0 并敲响 BAR4 Doorbell；INDIRECT 命令则由设备通过 `pci_dma_read` 从 Guest RAM 读取常驻 IB。真正的数据 DMA 使用 `pci_dma_read/write + memcpy` 在 Guest RAM 与设备 VRAM 间搬运，完成路径为 Fence/seqno → INTx → GPEX → PLIC → RVOS。

当前默认运行 6 卡，已验证逐卡枚举、`tgpuSetDevice`、按设备惰性建立 context、资源隔离、共享 INTx 成对服务与目标设备 reset 后其余 5 卡继续工作；`RVOSGPGPU_DEVICE_COUNT` 接受 1～6。当前不支持 D2D、P2P、NCCL、RDMA 或跨 GPU managed。

## HMM 软件一致性与执行模型

<img src=".github/assets/rvos-gpgpu-hmm-flow.svg" alt="CPU Sv39 与 GPU 两级页表之间按十二个阶段演示的 HMM-style 排他迁移、缺页恢复和指令重试" width="100%">

HMM（Heterogeneous Memory Management，异构内存管理）协调 CPU 内存与 GPU 显存，让程序以统一虚拟地址访问数据，由系统管理映射与迁移，减少手动复制与地址转换。TGPU Managed 借鉴这一思路，为绑定单设备的分配提供 HMM-style 软件一致性：CPU 与 GPU 使用同一数值 VA，数据按 64 KiB 在 RAM 与 VRAM 间排他迁移，同一块仅一侧可访问。两侧页表独立：CPU 使用 Sv39 页表，GPU 使用 context 两级页表，GPU TLB 也带 context 标签。项目自有实现未接入 Linux HMM，不提供硬件一致性或跨 GPU Managed。

假设一块 64 KiB 数据原本由 CPU 使用，现在交给 GPU 计算：提交任务时，驱动先建立访问租约（lease），暂时收回 CPU 的访问权，删除 CPU 页表中的地址映射，并用 `sfence.vma` 清除旧的地址翻译缓存（TLB）。GPU 随后访问这块数据时，发现自己的页表还不能访问它，便触发缺页：只有发生缺页的驻留执行槽位进入等待（`WAITING`），再通过中断通知内核驱动（KMD）。驱动用 DMA 把数据从内存（RAM）搬到显存（VRAM），确认传输成功、设备未被重置且状态仍有效后，建立 GPU 地址映射并清除该范围的旧翻译缓存，最后发送 `RESUME`，让故障线程组（Warp）重新执行刚才的指令；等待期间，其他已驻留且可运行的执行槽位仍可推进，但不保证任意 Stream 都能继续。

之后 CPU 再访问这块数据时，由于自己的映射已被撤销，会触发 CPU 缺页，进入驱动的回迁处理。如果 GPU 访问租约仍有效，驱动先等待对应的 GPU 上下文完成工作，再撤销这块数据的 GPU 映射并清除旧翻译缓存，确保 GPU 不再访问它。随后通过 DMA 将数据从显存搬回内存，成功后恢复 CPU 映射、执行 `sfence.vma`，再返回原程序重试刚才的 CPU 指令。两条迁移路径互斥，同一块数据只能由一侧访问；任何传输、状态校验或映射失效步骤失败，都不会留下可用的目标映射，而是进入错误处理，必要时将该块标记为不可用（poison）。

## API 能力

`tgpu` 对齐的是常见 GPU Runtime 的编程习惯和可观察语义。

<table>
<tr>
<td width="50%" valign="top">
<p><strong><code>tgpuGetDevice*</code>、<code>tgpuSetDevice</code>、<code>tgpuDeviceSynchronize</code></strong></p>
<p>选择设备、惰性建立当前 context，并等待该 context 已提交的工作</p>
</td>
<td width="50%" valign="top">
<p><strong><code>tgpuMalloc*</code>、<code>tgpuFree*</code>、<code>tgpuImportPreloaded</code>、Host pin API</strong></p>
<p>普通分配返回 GPUVA；Managed 绑定单设备并按 64 KiB 排他迁移；导入权重保持只读</p>
</td>
</tr>
<tr>
<td width="50%" valign="top">
<p><strong><code>tgpuMallocAsync</code>、<code>tgpuFreeAsync</code>、<code>tgpuMemPool*</code>、<code>tgpuDevice*MemPool</code></strong></p>
<p>按 Stream 排序分配/释放；复用遵守同 Stream、Event 依赖或已完成状态，支持 release threshold 及 reserved/used current/high-water 统计</p>
</td>
<td width="50%" valign="top">
<p><strong><code>tgpuMemcpy*</code>、<code>tgpuMemcpy2DAsync</code></strong></p>
<p>设备 DMA 支持 H2D/D2H 与 2D；H2H 由 CPU 同步完成；D2D 当前返回 Not Supported</p>
</td>
</tr>
<tr>
<td width="50%" valign="top">
<p><strong><code>tgpuStream*</code>、<code>tgpuEvent*</code></strong></p>
<p>Stream 保证队内有序，Event 在队列中记录完成或时间点，等待通过 fence/IRQ 收敛</p>
</td>
<td width="50%" valign="top">
<p><strong><code>tgpuGraph*</code>、<code>tgpuLaunchKernelById</code>、错误查询 API</strong></p>
<p>Graph 重放已验证 DAG；Kernel 显式携带 grid/block/shared memory；异步错误在查询或同步点返回</p>
</td>
</tr>
</table>

## 项目结构

| 路径 | 职责 |
|---|---|
| `shared/gpgpu_abi.h` | RVOS KMD 与 QEMU 设备共享的 wire ABI、命令、寄存器和页表格式 |
| `camp-rvosgpgpu/` | QEMU PCI GPGPU 设备、GPUVM、RV32 SIMT、Host Fast 后端与 QTest |
| `quard-star/` | 启动链、OpenSBI、RVOS、KMD/UMD、Runtime、kernel 与用户态程序 |
| `scripts/`、`rvosgpgpu.sh` | 依赖、构建、门禁、运行、同步与统一入口 |
| `linux-gpgpu-driver/`、`model-assets/` | Linux 数值参考与本地模型资源，不属于 RVOS 最终设备路径 |

## 工程边界

- 设备是 QEMU 软件模型，RV32 SIMT ISA、页表和 UAPI 均为项目自定义格式；Host Fast 只是数值等价后端，不代表真实 GPU，也不兼容 CUDA ABI、PTX、SASS、ROCm/HSA 或厂商固件。
- 默认运行 6 个隔离设备，`RVOSGPGPU_DEVICE_COUNT` 接受 1～6；六设备已验证资源隔离、共享 INTx fanout 和按目标设备 reset，不表示支持跨卡执行或通信。
- Managed v1 仅覆盖绑定单设备的 RV32 SIMT 软件一致性，不支持 oversubscription、并发 CPU/GPU ownership、Host Fast 直接访问、跨进程共享或跨 GPU 共享迁移/一致性。
- 设备 DMA 支持 H2D/D2H 与 2D copy；H2H 由 CPU 同步完成，D2D、P2P、NCCL、RDMA 与 SG DMA 不在当前能力内。Stream 工作最终进入同一条 physical command ring，当前没有独立 copy/compute engine，也没有 copy/compute overlap。
- 当前没有跨 context 抢占或时间片，也不兼容真实 CUDA 二进制；统计用于归因当前软件模型，不承诺固定 tokens/s、加速倍数或稳定吞吐。
- Trace 为可选诊断路径：当前单串行 Command Processor 固定使用 `engine_id=0`，没有 Copy/Compute overlap；宿主单调时间、QEMU 虚拟时间、RVOS tick 与模型 cycle 分域保存，只有 RV32 模型工作声明 cycle 有效。`Task Ready` 只表示 Blocked→Ready，不代表已运行；导出会报告 dropped、errors 与 incomplete 完整性计数。

## 官方参考

项目只借鉴以下公开资料中的地址空间、资源生命周期、同步、故障与 reset 原则，仍使用自己的 KMD、wire ABI、软件 RV32 warp 与 QEMU 设备模型。

- NVIDIA：[CUDA Documentation](https://docs.nvidia.com/cuda/) 与 [Open GPU Kernel Modules](https://github.com/NVIDIA/open-gpu-kernel-modules)。
- AMD：[Linux AMDGPU Driver](https://docs.kernel.org/gpu/amdgpu/) 与 [ROCm HIP Documentation](https://rocm.docs.amd.com/projects/HIP/en/latest/)。
- Intel：[Linux Xe KMD](https://docs.kernel.org/gpu/xe/)、[Mesa ANV](https://docs.mesa3d.org/drivers/anv.html)、[oneAPI Level Zero](https://github.com/oneapi-src/level-zero-spec) 与 [Compute Runtime](https://github.com/intel/compute-runtime)；Xe、ANV 和 Level Zero/Compute Runtime 属于不同层次，不能互相替代。
- Linux：[DMA API](https://docs.kernel.org/core-api/dma-api.html)、[Heterogeneous Memory Management](https://docs.kernel.org/mm/hmm.html) 与 [Driver API](https://docs.kernel.org/driver-api/index.html)。

## 许可证

本项目采用 [GNU Affero General Public License v3.0](LICENSE)。仓库中的第三方组件继续遵循各自原始许可证。
