# OSCHINA OpenAtomic VirtualGPGPU 开源项目学习文档

[![Project docs: 12 parts](https://img.shields.io/badge/Project%20docs-12%20parts-2ea44f)](manuscripts/start.md) [![license: AGPL-3.0](https://img.shields.io/badge/license-AGPL--3.0-blue)](LICENSE) [![Star on Gitee](https://img.shields.io/badge/Star-Gitee?logo=gitee&style=social)](https://gitee.com/bravexyz/OSchina_OpenAtomic_VirtualGPGPU)

**简体中文** · [从这里开始](#从这里开始) · [章节目录](#内容目录) · [仓库结构](#仓库结构) · [本地阅读](#本地构建)

> **阅读与实践**
>
> - **从这里开始**：[U00 起点与逐步实现](manuscripts/start.md#从这里开始) · [阶段与主题目录](#内容目录)
> - **本地阅读网站**：[构建步骤](#本地构建) · [网站依赖](website/requirements.txt)
> - **完整系统**：[QEMU qtest](#配套计算与实验) · [Qwen 资产](model-assets/README.md) · [构建与运行](#完整系统构建与运行)

本项目源于 2026 QEMU Camp GPGPU 实验，在 QEMU RV64 平台上由 RVOS 管理 1–6 个软件 PCI GPU。请求经 Runtime、Driver 和内核驱动提交，设备完成后通过 fence、IRQ 唤醒任务。每卡独立管理 context、内存、地址空间与完成时间线。

## 从这里开始

在仓库页面切换到 **`tutorial/gpgpu-os` 分支并 Fork**，克隆后沿 `examples/tutorial/development/` 完成 U00–U60。

```bash
git clone --branch tutorial/gpgpu-os <你的-fork-URL> virtual-gpgpu
cd virtual-gpgpu
```

在 Ubuntu 24.04 中阅读[项目文档入口](manuscripts/start.md#从这里开始)，从 U00 开始：

```bash
make -C examples/tutorial run UNIT=00
```

默认使用 `PROFILE=development`。61 个程序沿同一棵 `development/` 源码树从 U00 累计到 U60。[固定测试](examples/tutorial/tests/)记录每章输入与结果，`support/` 提供启动、链接和共享 ABI。`PROFILE=reference` 运行同一组固定测试，对照预期行为。

## 适合谁读

具备 C 或 RISC-V 基础即可追踪 RVOS 用户任务与软件 GPU 的请求路径。实验运行在 QEMU RV64 平台上，无需物理 GPU。正文从 PCI 设备发现、驱动对象管理和 GPUVA 地址翻译讲到异步提交与完成。除真实 Qwen 门禁章节外，无需模型资产。

U00 准备环境，十二个部分含第 01–61 章。第 06 章讲解 QEMU GPGPU C-model，不分配 UNIT，其余 60 章对应 U01–U60。内容涵盖 PCI、VRAM、命令环、IOMMU、RV32 SIMT、Context、GPUVA、Managed 内存、异步队列、Graph、多卡通信与六卡 Qwen 分片。程序章节给出源码、输入、命令和验收标记。

## 内容目录

各单元入口指向首篇正文，后续章节见文档站导航。

<table align="center">
  <thead><tr><th align="center">单元</th><th align="center">主题</th><th align="center">核心问题</th></tr></thead>
  <tbody>
    <tr><td align="center">01 · 第01–05章</td><td align="center"><a href="manuscripts/part-01-device-foundation/01-pci-enumeration.md">PCI、BAR、命令环与 IOMMU</a></td><td align="center">设备怎样安全提交命令并限制 DMA？</td></tr>
    <tr><td align="center">02 · 第06–12章</td><td align="center"><a href="manuscripts/part-02-simt-execution/06-gpgpu-c-model.md">GPGPU C-model、RV32 SIMT、Warp 与共享内存</a></td><td align="center">设备模型怎样承接命令并执行线程束？</td></tr>
    <tr><td align="center">03 · 第13–17章</td><td align="center"><a href="manuscripts/part-03-user-address-objects/13-user-gpu-uapi.md">用户 Context、BO 与 GPUVA</a></td><td align="center">用户任务怎样获得隔离的 GPU 资源？</td></tr>
    <tr><td align="center">04 · 第18–24章</td><td align="center"><a href="manuscripts/part-04-memory-coherence/18-memory-pools.md">显存池、Managed 内存与缺页恢复</a></td><td align="center">页怎样迁移、复用并恢复访问？</td></tr>
    <tr><td align="center">05 · 第25–29章</td><td align="center"><a href="manuscripts/part-05-vm-context-management/25-context-tlb.md">GPU 页表、VM_BIND 与 Context 生命周期</a></td><td align="center">虚拟地址怎样映射、撤销并避免旧访问？</td></tr>
    <tr><td align="center">06 · 第30–34章</td><td align="center"><a href="manuscripts/part-06-asynchronous-runtime/30-module-kernel-arguments.md">Module、Stream/Event 与异步资源</a></td><td align="center">任务怎样提交异步工作并管理依赖？</td></tr>
    <tr><td align="center">07 · 第35–38章</td><td align="center"><a href="manuscripts/part-07-copy-engines/35-pitched-copies.md">Copy 引擎与跨引擎依赖</a></td><td align="center">数据搬运怎样与计算保持正确顺序？</td></tr>
    <tr><td align="center">08 · 第39–43章</td><td align="center"><a href="manuscripts/part-08-graphs/39-graph-capture.md">Graph 捕获、回放与间接命令缓冲区</a></td><td align="center">重复工作怎样安全地预先编排？</td></tr>
    <tr><td align="center">09 · 第44–48章</td><td align="center"><a href="manuscripts/part-09-multicard-observability/44-multi-device-contexts.md">六卡传输、统一 Trace 与 Cycle 观测</a></td><td align="center">跨卡工作怎样传输并核对时间线？</td></tr>
    <tr><td align="center">10 · 第49–53章</td><td align="center"><a href="manuscripts/part-10-operators-model-assets/49-gemv-kernel.md">GPU 算子与模型资产导入</a></td><td align="center">模型权重怎样进入可验证的算子路径？</td></tr>
    <tr><td align="center">11 · 第54–57章</td><td align="center"><a href="manuscripts/part-11-transformer-generation/54-transformer-block.md">Transformer 生成、六卡分片与异步 Fast</a></td><td align="center">生成请求怎样跨六卡执行并交接？</td></tr>
    <tr><td align="center">12 · 第58–61章</td><td align="center"><a href="manuscripts/part-12-integrated-system/58-fast-mapping-cache.md">映射缓存、Reset、真实 Qwen 与系统收口</a></td><td align="center">缓存、恢复与生产模型怎样接受联合验收？</td></tr>
  </tbody>
</table>

## 配套计算与实验

可从 [U01 的 PCI 窗口](manuscripts/part-01-device-foundation/01-pci-enumeration.md)、[U02 的 VRAM](manuscripts/part-01-device-foundation/02-sv39-vram.md) 和 [U03 的 DMA](manuscripts/part-01-device-foundation/03-ring-dma-irq.md) 开始实验。

```bash
# 在开发版分支发布并 fork 后，把 URL 换成你自己的 fork
git clone --branch tutorial/gpgpu-os <你的-fork-URL> rvos-gpgpu
cd rvos-gpgpu

# 安装 Ubuntu 24.04 构建依赖
./rvosgpgpu.sh deps

# 运行四组不依赖模型权重的 QEMU 机制测试
./rvosgpgpu.sh smoke
```

`smoke` 不需要模型资产，完成时打印 `RVOSGPGPU_SMOKE_PASS device=17/17 kmd=11/11 managed=11/11 simt=21/21`。

完整系统需按[模型资产说明](model-assets/README.md)准备 Qwen2-0.5B-Instruct，再检查文件：

```bash
python3 scripts/prepare-qwen-assets.py --check
```

通过标记为 `QWEN_ASSETS_PASS`，随后运行[完整系统回归](#完整系统构建与运行)。

## 本地构建

**阅读网站**（Python 3，先准备 `python3-venv`，无需模型资产）：

```bash
python3 website/build_site.py
python3 website/build_site.py --serve
```

本地预览地址为 <http://127.0.0.1:8000>，生成的 HTML 位于 `build/book-site/`。

## 完整系统构建与运行

### 本地前置条件

使用 Ubuntu 24.04，运行前至少留出 4 GiB 可用内存。完整运行前按[模型资产说明](model-assets/README.md)准备模型文件和 tokenizer。

```bash
./rvosgpgpu.sh deps
./rvosgpgpu.sh smoke
./rvosgpgpu.sh build
./rvosgpgpu.sh run
```

`deps` 安装构建依赖和 tokenizer 环境，`build` 构建 QEMU 与 RVOS 固件，`run` 启动完整回归。成功标记分别为 `RVOSGPGPU_BUILD_PASS` 和 `RVOSGPGPU_RUN_PASS`。

也可从[示例目录的正式系统入口](examples/tutorial/README.md#正式系统入口)执行同一构建与运行链：`make -C examples/tutorial formal DEVICES=6`。

`tgpgpuos/` 是仓库维护的 QEMU 10.2.50 源码。正式系统用 `Makefile.rvosgpgpu` 构建 RISC-V softmmu 和 Linux user。配套程序用 `examples/tutorial/qemu_build.py` 从同一源码生成单元配置。两者共享源码与离线依赖，正式系统构建 GPGPU 设备，配套程序构建 tu-device，产物各自独立。

### 常用运行选项与 Trace

```bash
RVOSGPGPU_DEVICE_COUNT=1 ./rvosgpgpu.sh run
RVOSGPGPU_TRACE=1 ./rvosgpgpu.sh run
RVOSGPGPU_TRACE_INTERRUPTS=1 ./rvosgpgpu.sh run
RVOSGPGPU_MODEL_CLOCK_HZ=500000000 ./rvosgpgpu.sh run
```

设备数可设为 1–6，默认 6。`RVOSGPGPU_TRACE=1` 将每设备 NDJSON 保存到 `logs/gpgpu-trace.*`，正常结束后导出 Chrome/Perfetto 可打开的 `gpgpu-trace.json`，并打印 `GPU_TRACE_PATH`。`RVOSGPGPU_TRACE_INTERRUPTS=1` 独立开启 QEMU 中断日志。时间线按宿主时间绘制，QEMU 虚拟时间、RVOS tick 和模型 cycle 不能与它直接混算。

`RVOSGPGPU_MODEL_CLOCK_HZ` 同时设置 rscvos 每个 hart 和 GPU 的只读名义模型频率，默认 1 GHz；也可直接指定 `-M rscvos,model-clock-hz=500000000`。在 500 MHz 下一个模型 cycle 换算为 2 ns，默认 1 GHz 下为 1 ns。GPU BAR0 `0x080c` 和设备 trace summary 可读出该频率，导出器据此换算 RV32 kernel/worker 模型时长；旧 trace 若无频率字段则保留未知。RVOS `mtime` 仍使用 10 MHz 时基，宿主运行耗时和 Host Fast 执行速度不受这个配置约束。

正式 Qwen 的吞吐命令、单次结果及测量边界见 [U60：正式 Qwen 性能运行](manuscripts/part-12-integrated-system/61-integrated-system-workload.md#正式-qwen-性能运行)。

## 系统架构与驱动栈

用户程序通过 `rscvos/userspace/lib/` 的用户态接口进入 `sys_gpu`，内核的 `rscvos/os/drivers/gpu/rvos/gpgpu_umd.c` 管理 context、BO、GPUVA、Stream、Event 和 Graph 等对象。KMD（Kernel-Mode Driver，内核驱动）核对对象所属 context 与访问权限，再将命令写入 command ring，并通过 doorbell 通知 QEMU 设备。设备完成后，fence 和 IRQ 把完成身份交回 RVOS，等待任务才可以继续读取结果。这条路径也是章节与实验共同追踪的主线。设备发现可沿 [设备树解析](rscvos/os/drivers/device-tree/fdt.c)、[公共设备核心](rscvos/os/drivers/base/core.c)、[platform 绑定](rscvos/os/drivers/base/platform.c)、[ECAM 控制器绑定](rscvos/os/drivers/pci/controller/pci_platform.c)、[PCI 枚举](rscvos/os/drivers/pci/pci.c) 和 [GPU PCI probe](rscvos/os/drivers/gpu/rvos/gpu_pci_driver.c) 顺序查阅。

Runtime 为设备提供隐式 primary context，Driver 接口让应用显式管理 current context；若已有 Driver current，普通 Runtime 调用会使用它。GraphExec 将实例化后的命令保存为 IB（Indirect Buffer，间接命令缓冲区），提交时由 command ring 引用。Compute 与 Copy 各有独立的 ring 和 seqno/fence 时间线，Stream 与 Event 依赖约束跨命令的提交与完成顺序。

设备有两条计算路径：SIMT 解释器执行固定 32 lane 的 RV32 warp，用分歧掩码、scoreboard 和 resident warp 建模调度与访存；Host Fast 由宿主 CPU 执行受支持的算子，同时沿用 GPUVA 映射检查和设备完成路径。

## 内存管理与多设备执行

每个 GPU context 拥有独立的设备虚拟地址空间；BO（内存对象）经 GPUVA（设备虚拟地址）和 VM_BIND 风格映射事务供设备访问。CPU 使用 Sv39 页表，GPU 使用自己的页表，驱动分别管理两侧的映射与访问权。单设备 Managed 内存以 64 KiB 块在 guest RAM 与设备 VRAM 之间排他迁移；GPU 缺页时，相关 warp 等待 KMD 搬运数据并发布映射，再由 `RESUME` 重试故障指令。

同一 RVOS 任务可在不同 GPU Context 中注册同一块物理连续的 pinned host RAM；Host handle 仍归各自 Context，被完整包含的物理别名共用 backing。KMD 按 backing 为各卡 Copy 安排依赖：新 H2D 读等待先前写，新 D2H 写等待先前读写；同步拷贝与 Graph Host Copy 也遵循此顺序。最后一个 Context 引用撤销后，KMD 才回收该 backing；已有共享物理页与非连续注册重叠时拒绝注册，独立的非连续注册仍可走暂存拷贝。普通 CPU 读写不自动加入 GPU 完成点：CPU 读前等 GPU 写，CPU 写前等此前所有 GPU 读写，并在访问期间排除有冲突的新提交。机制见[第34章正式工程对照](manuscripts/part-06-asynchronous-runtime/34-host-pinning.md)。

KMD 的共享 host RAM 记录最多 128 个 backing、512 个完成点，每个 backing 最多保留 32 个未完成读取；容量耗尽时新拷贝返回 `BUSY`，不会发布半个请求。成功完成的记录可在容量紧张时回收，失败记录保留错误状态直到相应 backing 销毁。此机制只约束经 KMD 提交的拷贝，不提供普通 CPU 访问的自动一致性。

Qwen2-0.5B-Instruct 的 24 层可分到 6 个虚拟 GPGPU 设备，每卡四层顺序执行，并各自保存权重、KV 缓存与 GraphExec。相邻分片经 pinned host-staged transport 以 D2H/H2D 交接 hidden，末卡将 next token 显式回送首卡。Trace 可导出 Chrome/Perfetto 时间线，用于观察提交、完成与跨卡交接。

## 接口范围

用户态 UAPI 当前版本为 17，覆盖 Runtime/UMD 到 KMD 的请求结构、对象句柄和错误返回。设备 wire ABI 当前版本为 14，覆盖 KMD 与 QEMU 设备共享的寄存器、命令描述符和页表格式。

| **接口组**          | **当前范围**                                                                                           |
| ---------------- | -------------------------------------------------------------------------------------------------- |
| 设备与 context      | Runtime 隐式 primary；Driver 的 Create/Destroy、Get/Set/Push/Pop current 与 Primary Retain/Release/Reset |
| 内存与映射            | BO 分配/释放、32 位 GPUVA、只读预加载导入、Host pin、单设备 Managed                                                   |
| 数据传输             | H2D、D2H、2D 与卡内 D2D 由 Copy Engine 执行；H2H 由 CPU 同步完成；跨卡提供显式 host-staged transport                    |
| Stream、Event、内存池 | Stream 队内有序、Event 记录/等待、按 Stream 排序的异步分配与释放                                                        |
| Graph 与 kernel   | 捕获、实例化、GraphExec/IB 重放，以及显式 grid/block/shared-memory 启动参数                                          |
| 错误与可观测性          | 异步错误在查询或同步点返回，另有 fence、性能计数器和可选 Trace                                                              |

句柄、context、generation、GPUVA 权限和对象生命周期在相应边界校验。具体结构与枚举见 `gpgpu_uapi.h` 和共享 wire ABI 头文件。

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

host-thread current stack 由 RVOS `Task` 承载。

## 仓库结构

| 目录 | 内容 |
| --- | --- |
| [manuscripts/](manuscripts/start.md) | 十二个单元的正文、源码解释与程序入口 |
| [website/](website/requirements.txt)、[conf.py](website/conf.py) | Furo 阅读站的依赖、样式与导航 |
| [examples/tutorial/tests/](examples/tutorial/tests/) | U00–U60 的固定输入、GPU 程序与验收用例 |
| [rscvos/os/arch/riscv/boot/](rscvos/os/arch/riscv/boot/) | pflash loader、OpenSBI domain 启动代码与设备树；RVOS 启动配置见 [rscvos_sbi.dts](rscvos/os/arch/riscv/boot/dts/rscvos_sbi.dts) |
| [rscvos/os/arch/riscv/kernel/](rscvos/os/arch/riscv/kernel/) 与 [init/](rscvos/os/init/) | S 态入口、Trap、上下文切换、链接脚本与 `os_main` |
| [rscvos/os/kernel/](rscvos/os/kernel/) 与 [mm/](rscvos/os/mm/) | Task、syscall、调度及 Sv39 内存管理 |
| [rscvos/os/drivers/](rscvos/os/drivers/) | 设备树解析、platform/PCI 枚举、PLIC、IOMMU、SBI、计时器和 RVOS GPGPU 驱动 |
| [rscvos/os/drivers/gpu/rvos/](rscvos/os/drivers/gpu/rvos/) | PCI GPU 驱动、KMD/UMD 对象服务、GPUVA、VRAM 与 Runtime 提交；[kernels/](rscvos/os/drivers/gpu/rvos/kernels/) 存放 RV32 汇编核 |
| [rscvos/os/drivers/gpu/rvos/tests/](rscvos/os/drivers/gpu/rvos/tests/) | RVOS 驱动侧 DMA、算子与预加载自检 |
| [rscvos/userspace/](rscvos/userspace/) 与 [lib/](rscvos/userspace/lib/) | 用户程序、Qwen 应用、用户态 Runtime 与 Driver 接口 |
| [tgpgpuos/hw/gpgpu/](tgpgpuos/hw/gpgpu/) | QEMU PCI 设备、GPUVM、SIMT 与 Host Fast |
| [tgpgpuos/tests/qtest/](tgpgpuos/tests/qtest/) | 四组设备机制 qtest 的用例 |
| [shared/](shared/gpgpu_abi.h) | KMD 与 QEMU 设备共用的 wire ABI |
| [scripts/](scripts/) | 依赖、资产、构建、运行与检查脚本 |
| [model-assets/](model-assets/README.md) | 模型来源、资产校验与分发边界 |

启动时，[ROM Loader](rscvos/os/arch/riscv/boot/loader/start.s) 把 DTB 放入客体内存，OpenSBI 将它的地址交给 [`os_main`](rscvos/os/init/main.c)。[`drivers/device-tree/fdt.c`](rscvos/os/drivers/device-tree/fdt.c) 校验并保存 DTB；进入 Sv39 后，[驱动初始化](rscvos/os/init/driver.c) 实例化根节点的子设备与一级 `simple-bus` 的子设备，依次注册 PLIC、IOMMU、ECAM 和 GPU 驱动。[`ecam_probe()`](rscvos/os/drivers/pci/controller/pci_platform.c) 核对已绑定的供应者、映射根总线 ECAM，再由 [`pci_host_probe()`](rscvos/os/drivers/pci/pci.c) 探测 BAR、分配地址并发布 PCI 设备。公共设备核心把注册成功、单设备 probe 错误和成功绑定分别记录；GPU 的 [`gpu_probe()`](rscvos/os/drivers/gpu/rvos/gpu_pci_driver.c) 完成资源检查、IOMMU 与 IRQ 初始化后才发布设备序号并开启总线主控。

## 参与贡献

在 [Gitee 问题页](https://gitee.com/bravexyz/OSchina_OpenAtomic_VirtualGPGPU/issues)报告章节或源码位置，并附版本、复现命令、预期与实际结果。修改机制时说明对象归属和完成条件。

- **修正错误**：发现 [U02](manuscripts/part-01-device-foundation/02-sv39-vram.md) 的 BAR 映射/VRAM 分配断言，或 [U06](manuscripts/part-02-simt-execution/07-rv32-simt.md) 的 GPU 程序数值解释与源码不符，可附原文位置和对应代码、日志。
- **改进说明**：若 [U01](manuscripts/part-01-device-foundation/01-pci-enumeration.md) 的 BAR 地址或 [U03](manuscripts/part-01-device-foundation/03-ring-dma-irq.md) 的完成条件难以衔接，可指出缺失的前提并给出具体改写。
- **补齐机制**：为后续章节增加开发版源码、独立固定程序和故障边界。
- **修复实验**：在 [qtest](tgpgpuos/tests/qtest/) 或 [运行脚本](scripts/)中加入可复现的错误路径，说明用例输入、期望标记和首次失败输出。
- **改进阅读站**：调整[站点配置](website/conf.py)或[阅读样式](website/_static/tutorial.css)时，核对章节导航、代码块与窄屏页面的实际呈现。
- **组织翻译**：以[简体中文正文](manuscripts/start.md)为来源，先在问题页说明覆盖章节、依据的源码版本与维护方式，避免译文与实验条件脱节。

`manuscripts/` 是正文与网站的共同来源，修改后请检查导航。实验结论应附输入和验收标记。欢迎加入 OpenAtomic VirtualGPGPU 项目讨论群。
<p align="center"><img src=".github/assets/openatomic-virtualgpgpu-group.svg" alt="OpenAtomic VirtualGPGPU 项目讨论群二维码" width="420"></p>

## 许可

本仓库原创正文与代码采用 [GNU Affero General Public License v3.0](LICENSE)。

第三方组件、参考资料与模型资产仍受各自来源许可约束，不因进入本仓库而自动改用 AGPL-3.0。尤其是模型文件的取得和再分发，需要按[模型资产说明](model-assets/README.md)及上游条款分别确认。
