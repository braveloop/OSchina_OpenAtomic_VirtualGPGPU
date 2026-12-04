# RVOS/QEMU 累计独立程序：开发版工作流

先在仓库页面切换到 `tutorial/gpgpu-os` 分支并直接 Fork，再克隆自己的 Fork。该分支提供 RVOS CPU OS 启动基线、累计的 `development/` 源码树、可运行的 `reference/` 对照实现、固定 `tests/`、共享 ABI 与构建脚本。沿 [项目入口](../../manuscripts/start.md#从这里开始) 从 U00 开始，按十二个部分的章节顺序阅读，并在同一棵 `development/` 树中累计完成 U01–U60。

`stages.json` 的 `chapters` 对应文档编号，`units` 对应固定程序 ID、依赖、源文件、固定程序和状态。第 06 章是[设备 C-model 解读](../../manuscripts/part-02-simt-execution/06-gpgpu-c-model.md)，没有新增 UNIT；第 07 章才对应 U06。U00–U60 的 61 个 reference 程序均已实现；默认运行 `PROFILE=development`，`PROFILE=reference` 用相同输入展示预期行为。U57/U58 的 reference 固定程序检查缓存与恢复，development 命令在正文只给出构建示例，其运行结果必须由读者完成实现后自行取得。U59/U60 的 development 则由运行器明确限制为 build-only；其 reference 还要运行独立的正式 Qwen 门禁，不能拿对照结果冒充开发版运行结果。

可回放的完整源码由正文中标记的 `tu-source` 整文件块与 `tu-source-file` 下载共同组成；后一种文件只记录该章实际新增或修改的目标，新建目标须原本不存在，替换前校验前驱与新版本的 SHA-256。没有源码增量的章节明确标为 `tu-source-unchanged`。其余聚焦代码块用于阅读当前参考树中的函数或说明机制，不能拼接覆盖累计文件。逐章回放必须从空白阶段 profile 顺序重建，不能把最终 `reference/` 或读者尚未完成的 `development/` 整树复制成历史答案。

[构建器](build.py) 按 [单元清单](stages.json) 选取 [开发版](development/kernel/boot.c) 或 [对照版](reference/kernel/boot.c) 的阶段源码，并复用 [RVOS 启动装载器](../../rscvos/os/arch/riscv/boot/loader/start.s)、[设备树](../../rscvos/os/arch/riscv/boot/dts/rscvos_sbi.dts) 和内核基础源。[QEMU 构建器](qemu_build.py) 从仓库维护的 [QEMU 10.2.50](../../tgpgpuos/README.md) 构建独立的 `tu-device` 配置。[固定测试](tests/kernel/stage00.c) 存放在 `tests/`，入口和合同代码存放在 `support/`。[`tu_contract.h`](support/tu_contract.h) 固定 ECAM、IRQ 与时基参数，正式 RVOS 则从设备树发现平台配置。

Ubuntu 24.04 需要 RISC-V 交叉编译器、`make`、`dtc`、`ninja` 和 Python 3；`./rvosgpgpu.sh deps` 可准备工程依赖。U00 不需要 Qwen 权重或物理 GPU。

## 正式系统入口

完成环境和[模型资产](../../model-assets/README.md)准备后，可从仓库根目录调用根目录的正式构建与运行脚本。`formal` 复用生产 RVOS 驱动、QEMU GPGPU 设备和 Qwen 负载，运行 U00–U60 的章节程序仍使用 `run UNIT=NN`。

```bash
make -C examples/tutorial formal DEVICES=1
make -C examples/tutorial formal DEVICES=6
RVOSGPGPU_TRACE=1 make -C examples/tutorial formal DEVICES=6
```

`DEVICES` 省略时沿用 `RVOSGPGPU_DEVICE_COUNT` 环境变量，若也未设置则正式脚本默认六卡。Trace 等正式运行环境变量会原样传入，命令和产物见[完整系统构建与运行](../../README.md#完整系统构建与运行)。

### 驱动源码位置

正式系统从设备树读取平台资源，驱动核心完成设备与驱动匹配，PCI GPU 随后绑定。`os_main` 在内核地址空间启用后调用 `rvos_driver_init`，按 PLIC、IOMMU、ECAM 主桥、GPU 驱动的顺序注册。用户库和应用经 GPU UAPI 进入内核。下表给出源码入口，便于沿完整路径阅读。

| 正式系统源码 | 入口与职责 |
|---|---|
| [fdt.c](../../rscvos/os/drivers/device-tree/fdt.c) | `of_open`、`of_next_device` 读取 DTB 节点。 |
| [core.c](../../rscvos/os/drivers/base/core.c)、[platform.c](../../rscvos/os/drivers/base/platform.c) | `device_register`、`driver_register` 与 `of_platform_populate` 发布设备并匹配驱动。 |
| [main.c](../../rscvos/os/init/main.c)、[driver.c](../../rscvos/os/init/driver.c) | `os_main` 调用 `rvos_driver_init`，让供应设备先于 ECAM 主桥绑定。 |
| [plic.c](../../rscvos/os/drivers/irqchip/plic.c)、[riscv_iommu.c](../../rscvos/os/drivers/iommu/riscv_iommu.c) | 注册中断控制器与 IOMMU 平台驱动，供 PCI 中断和 DMA 使用。 |
| [pci_platform.c](../../rscvos/os/drivers/pci/controller/pci_platform.c)、[pci_ecam.c](../../rscvos/os/drivers/pci/controller/pci_ecam.c)、[pci.c](../../rscvos/os/drivers/pci/pci.c) | 解析主桥资源、映射 ECAM，`pci_host_probe` 枚举设备、分配 BAR。 |
| [gpu_pci_driver.c](../../rscvos/os/drivers/gpu/rvos/gpu_pci_driver.c)、[gpgpu_umd.c](../../rscvos/os/drivers/gpu/rvos/gpgpu_umd.c) | `gpu_probe` 绑定每卡 KMD 状态，`gpu_umd_syscall` 处理 GPU UAPI。 |
| [syscall.c](../../rscvos/os/kernel/syscall.c)、[gpu_runtime.c](../../rscvos/userspace/lib/gpu_runtime.c)、[tgpuqwen.c](../../rscvos/userspace/tgpuqwen.c) | 系统调用连接用户库与内核，Qwen 应用通过用户库提交工作。 |

章节 [`tu_contract.h`](support/tu_contract.h) 固定 ECAM、IRQ 与时基，以私有 `TuPciDevice` 保存枚举结果。正式 `PciDevice` 还承载驱动核心状态。章节程序共享 PCI 常量、`PciBar` 和设备 wire ABI 等必要定义，且 [`tu_device_abi.h`](support/tu_device_abi.h) 对每个 UNIT 都进入源指纹。上面的 `formal` 命令进入完整系统，`run UNIT=NN` 进入独立章节程序及固定断言。

## 第一步：U00

先读 [U00 正文](../../manuscripts/preparation.md)，核对已提供的 `development/kernel/boot.c` 和固定测试 `tests/kernel/stage00.c`。第一条程序命令是：

```bash
make -C examples/tutorial run UNIT=00
```

U00 不挂 GPU，不能传 `DEVICES`。客体应按固定断言打印 `TU STAGE PASS stage=00`，外层还要打印 `TU RUN PASS unit=00 ... devices=0 markers=1` 并退出零。若工具或源缺失，先排环境错误；不要换 reference、生产固件或旧串口日志补位。

## 第二步：U01 的完整闭环

读 [U01 正文](../../manuscripts/part-01-device-foundation/01-pci-enumeration.md)，定位 `development/kernel/pci.c:tu_pci_discover` 和 `development/device/tu_device.c:tu_device_realize`。`tests/kernel/stage01.c` 与 `tests/device/stage01.c` 是固定消费者，先不要改测试期望。先运行同一输入的 reference 单卡，确认构建链与断言可达：

```bash
make -C examples/tutorial run UNIT=01 PROFILE=reference DEVICES=1
```

然后在 development 的两份模块中实现 PCI QOM BAR 声明、ECAM 枚举与资源分配。初始 TODO 导致非零是尚未完成的信号，不算门禁通过。修改后按顺序验证：

```bash
make -C examples/tutorial run UNIT=01 PROFILE=development DEVICES=1
make -C examples/tutorial run UNIT=01 PROFILE=development DEVICES=6
make -C examples/tutorial run UNIT=00 PROFILE=development
```

单卡要找到 `0:1.0`，六卡还要依次核对到 `0:6.0`，BAR2 4 GiB 资源必须对齐且不重叠；具体数值和错误边界以 U01 固定程序及正文为准。只有自己的 development 单/六卡与前驱 U00 都通过，才继续 [U02](../../manuscripts/part-01-device-foundation/02-sv39-vram.md)。reference 的绿色结果不自动成为自己的实现结果。

## 后续仍用这一棵树

下表按章节阅读顺序排列，UNIT 编号和运行命令随章节重排；GPU 页表之后先读对应 U17–U23 的内存与软件一致性，再进入映射事务、异步 Runtime 和复制引擎。

| UNIT | 读哪一页 | 本步新增的主要 development 源 | 固定消费者 |
|---|---|---|---|
| U02 | [Sv39 与 VRAM](../../manuscripts/part-01-device-foundation/02-sv39-vram.md) | `kernel/mmio.c`、`kernel/vram.c`、设备 BAR2 | `tests/kernel/stage02.c`、`tests/device/stage02.c` |
| U03 | [Ring、DMA、IRQ](../../manuscripts/part-01-device-foundation/03-ring-dma-irq.md) | `kernel/ring.c`、`irq.c`、`tu_irq_entry.S`、设备命令执行 | `stage03.c` 两侧 |
| U04 | [IOMMU 设备接入与页表](../../manuscripts/part-01-device-foundation/04-iommu-page-tables.md) | `kernel/iommu.c`、DDT/CQ/FQ、每卡 Sv39 根与非恒等 IOVA | `tests/kernel/stage04.c` |
| U05 | [IOMMU DMA 映射与故障](../../manuscripts/part-01-device-foundation/05-iommu-dma-faults.md) | Ring 映射租约、失效和 FQ 故障处理 | `tests/kernel/stage05.c` |
| 第07章 · U06 | [RV32 SIMT](../../manuscripts/part-02-simt-execution/07-rv32-simt.md) | `kernel/dispatch.c`、`device/tu_simt.c` | `stage06.c` 两侧、两份 GPU `.S` |
| U07 | [分支与动态合组](../../manuscripts/part-02-simt-execution/08-simt-control-flow.md) | 扩充 `device/tu_simt.c` | `tests/units/u07.c`、两份新 GPU `.S` |
| U08 | [CTA 共享内存](../../manuscripts/part-02-simt-execution/09-cta-shared-barrier.md) | `device/tu_cta.c`、多 Warp 与 dispatch geometry | `tests/units/u08.c`、两份新 GPU `.S` |
| U09 | [Warp 记分牌](../../manuscripts/part-02-simt-execution/10-warp-scoreboard.md) | `device/tu_scoreboard.c`、异步整数 LW | `tests/units/u09.c`、两份 GPU `.S` |
| U10 | [RV32 浮点](../../manuscripts/part-02-simt-execution/11-rv32-floating-point.md) | `device/tu_fp.c`、浮点译码 | `tests/units/u10.c`、两份 GPU `.S` |
| U11 | [Worker 调度](../../manuscripts/part-02-simt-execution/12-worker-dispatch.md) | `device/tu_worker.c`、CTA 生命周期 | `tests/units/u11.c`、三份 GPU `.S` |
| U12 | [用户 GPU UAPI](../../manuscripts/part-03-user-address-objects/13-user-gpu-uapi.md) | `kernel/task.c`、trap、ELF loader、用户拷贝与 UAPI | `tests/units/u12.c`、`tests/user/u12.c` |
| U13 | [Context 隔离](../../manuscripts/part-03-user-address-objects/14-context-isolation.md) | `kernel/context.c` 与 Task/UAPI 增量 | `tests/units/u13.c`、`tests/user/u13.c` |
| U14 | [显存对象](../../manuscripts/part-03-user-address-objects/15-buffer-objects.md) | `kernel/bo.c`、同步 BO DMA | `tests/units/u14.c`、`tests/user/u14.c` |
| U15 | [GPUVA 预留](../../manuscripts/part-03-user-address-objects/16-gpuva-reservations.md) | `kernel/gpuva.c`、Context 地址区间 | `tests/units/u15.c`、`tests/user/u15.c` |
| U16 | [GPU 页表遍历](../../manuscripts/part-03-user-address-objects/17-gpu-page-walker.md) | `kernel/gpu_vm.c`、`device/tu_vm.c` 与取指/访存翻译 | `tests/units/u16.c`、`tests/user/u16.c` |
| U17 | [显存池](../../manuscripts/part-04-memory-coherence/18-memory-pools.md) | `kernel/pool.h/c`、BO、GPUVA 与 VM 的固定块生命周期 | 本章 `tests/units/u17_pool_base.c`；综合 `u17.c` 与 `tests/user/u17.c` 到 U37 累计验收 |
| U18 | [按 Stream 顺序释放 Pool 块](../../manuscripts/part-04-memory-coherence/19-stream-ordered-free.md) | FREE-only FIFO、真实 DMA/BO 寿命、正常退休和退出取消 | 本章 `tests/units/u18_free_base.c`；综合 `u18.c` 与 `tests/user/u18.c` 到 U37 累计验收 |
| U19 | [Managed 地址空间](../../manuscripts/part-04-memory-coherence/20-managed-address-space.md) | CPU/GPU 同数值 VA 与初始 CPU ownership | `tests/units/u19.c` |
| U20 | [Managed CPU 缺页](../../manuscripts/part-04-memory-coherence/21-managed-cpu-fault.md) | GPU leaf 撤销、D2H、CPU PTE 重新发布 | `tests/units/u20.c` |
| U21 | [Managed GPU 缺页](../../manuscripts/part-04-memory-coherence/22-managed-gpu-fault.md) | Walker 判因和 fault record | `tests/units/u21.c`、`tests/gpu/managed_fault.S` |
| U22 | [Warp 缺页恢复](../../manuscripts/part-04-memory-coherence/23-warp-fault-resume.md) | CTA 状态保留、token、leaf invalidate 与重试 | `tests/units/u22.c`、`tests/gpu/warp_resume.S` |
| U23 | [Managed 所有权迁移](../../manuscripts/part-04-memory-coherence/24-managed-ownership-transfer.md) | GPU lease、fault H2D、CPU D2H 与回滚 | `tests/units/u23.c`、`tests/gpu/managed_ownership.S` |
| U24 | [Context TLB](../../manuscripts/part-05-vm-context-management/25-context-tlb.md) | `kernel/gpu_vm.c` 的同根同代范围失效，复用设备 Worker TLB | `tests/units/u24.c`、`tests/gpu/tlb_probe.S` |
| U25 | [VM_BIND 事务](../../manuscripts/part-05-vm-context-management/26-vm-bind-transactions.md) | `kernel/gpu_vm.c` 的批量验证、影子映射与提交 | `tests/units/u25.c`、`tests/user/u25.c` |
| U26 | [异步 VM_BIND](../../manuscripts/part-05-vm-context-management/27-async-vm-bind.md) | `kernel/fence.c`、`gpu_vm.c` 与绑定依赖安全点 | `tests/units/u26.c`、`tests/user/u26.c`、`tests/gpu/bind_dependency.S` |
| U27 | [Driver 当前 Context](../../manuscripts/part-05-vm-context-management/28-driver-current-context.md) | `kernel/task.c`、`context.c` 与 `uapi.c` 的 Task 私有栈 | `tests/units/u27.c`、`tests/user/u27.c` |
| U28 | [Primary Context](../../manuscripts/part-05-vm-context-management/29-runtime-primary-context.md) | `kernel/primary.c`、`user/runtime.c` 与定向资源回收 | `tests/units/u28.c`、`tests/user/u28.c` |
| U29 | [Module 与 Kernel 参数](../../manuscripts/part-06-asynchronous-runtime/30-module-kernel-arguments.md) | `kernel/module.c`、BO/VM 私有代码与参数 workspace | `tests/units/u29.c`、`tests/user/u29.c`、两份 GPU `.S` |
| U30 | [Stream 队列与 Task 等待](../../manuscripts/part-06-asynchronous-runtime/31-streams.md) | `kernel/stream.c`、Module Job 与 Task WAIT_GPU 安全点 | `tests/units/u30.c`、`tests/user/u30.c`、`tests/gpu/stream_add.S` |
| U31 | [Event 快照与跨 Stream 依赖](../../manuscripts/part-06-asynchronous-runtime/32-events.md) | `kernel/event.c`、Stream 前缀与 Task Event 等待 | `tests/units/u31.c`、`tests/user/u31.c`、继承的 `tests/gpu/stream_add.S` |
| U32 | [异步资源寿命](../../manuscripts/part-06-asynchronous-runtime/33-resource-lifetimes.md) | `kernel/stream.c` 的 closing、取消后缀与 Task 退出收口 | `tests/units/u32.c`、`tests/user/u32.c`、继承的 `tests/gpu/stream_add.S` |
| U33 | [固定用户页与异步复制](../../manuscripts/part-06-asynchronous-runtime/34-host-pinning.md) | `kernel/pin.c`、`copy.c` 与 BO 分段 DMA lease | `tests/units/u33.c`、`tests/user/u33.c`、继承的 `tests/gpu/stream_add.S` |
| U34 | [二维 Pitch 复制](../../manuscripts/part-07-copy-engines/35-pitched-copies.md) | `kernel/copy.c`、`stream.c` 的逐行跨度与异步作业寿命 | `tests/units/u34.c`、`tests/user/u34.c` |
| U35 | [GPUVA 设备内复制](../../manuscripts/part-07-copy-engines/36-device-to-device-copy.md) | `kernel/gpu_vm.c`、`copy.c`、`stream.c` 的双端租约与分段 D2D | `tests/units/u35.c`、`tests/user/u35.c` |
| U36 | [Copy 与 Compute 双引擎](../../manuscripts/part-07-copy-engines/37-copy-compute-engines.md) | 双引擎真实重叠、八项接纳窗口和全局前缀 | `tests/units/u36.c`、`tests/user/u36.c`、`tests/gpu/u36_reduce.S` |
| U37 | [跨引擎依赖](../../manuscripts/part-07-copy-engines/38-cross-engine-dependencies.md) | Event 快照连接 H2D、Kernel、D2H | `tests/units/u37.c`、`tests/user/u37.c` |
| U38 | [Graph 捕获](../../manuscripts/part-08-graphs/39-graph-capture.md) | `kernel/graph.h/c` 的 Task 捕获与 Event 前沿 | `tests/units/u38.c` |
| U39 | [Graph 实例化](../../manuscripts/part-08-graphs/40-graph-instantiation.md) | Kahn 排序、私有参数、BO/Module/Pin 引用 | `tests/units/u39.c` |
| U40 | [Graph 回放](../../manuscripts/part-08-graphs/41-graph-replay.md) | 单 FIFO Graph Job 与串行完成 | `tests/units/u40.c` |
| U41 | [驻留间接命令缓冲区](../../manuscripts/part-08-graphs/42-resident-indirect-buffers.md) | 64 命令 IB 页、八段限制、设备续执行 | `tests/units/u41.c` |
| U42 | [Graph 更新与寿命](../../manuscripts/part-08-graphs/43-graph-update-lifetime.md) | 双 bank 参数快照、排队版本与销毁 | `tests/units/u42.c` |
| U43 | [多卡 Context 与端点](../../manuscripts/part-09-multicard-observability/44-multi-device-contexts.md) | Primary、BO、Stream 现有隔离与端点验证 | `tests/units/u43.c`、`tests/user/u43.c` |
| U44 | [Host-staged 传输](../../manuscripts/part-09-multicard-observability/45-host-staged-transport.md) | 四个固定窗口、D2H→H2D、静止后完成或中止 | `tests/units/u44.c`、`tests/user/u44.c` |
| U45 | [六卡有向交换](../../manuscripts/part-09-multicard-observability/46-multi-device-exchange.md) | 复用 U44 状态机并核对 30 个有向卡对 | `tests/units/u45.c`、`tests/user/u45.c` |
| U46 | [统一时间线 Trace](../../manuscripts/part-09-multicard-observability/47-timeline-tracing.md) | shared v1 记录、双引擎编号映射与正式 exporter | `tests/units/u46.c`、`trace_fixture.py` |
| U47 | [Cycle Trace](../../manuscripts/part-09-multicard-observability/48-cycle-tracing.md) | 单 CTA 的真实 Worker/Warp/PC/scoreboard 采样与 v2 严格导出 | `tests/units/u47.c`、`tests/gpu/cycle_probe.S`、`cycle_fixture.py` |
| U48 | [FP32 GEMV](../../manuscripts/part-10-operators-model-assets/49-gemv-kernel.md) | row-major 权重、列线程与尾块、可选 bias | `tests/units/u48.c`、`tests/gpu/gemv_fp32.S` |
| U49 | [归约与 RMSNorm](../../manuscripts/part-10-operators-model-assets/50-normalization-reduction.md) | CTA 共享内存树归约、FDIV.S 与 FSQRT.S | `tests/units/u49.c`、`tests/gpu/rmsnorm_fp32.S` |
| U50 | [Attention 与 KV Cache](../../manuscripts/part-10-operators-model-assets/51-attention-kv-cache.md) | GPU 写缓存、QK、稳定 softmax、PV 与 GQA | `tests/units/u50.c`、四份 GPU `.S` |
| U51 | [门控 MLP](../../manuscripts/part-10-operators-model-assets/52-gated-mlp.md) | 两次 GEMV、SwiGLU、下投影与残差的五次派发 | `tests/units/u51.c`、两份新增 GPU `.S` |
| U52 | [模型资产导入](../../manuscripts/part-10-operators-model-assets/53-model-import.md) | 离线 Safetensors 小样本校验、BF16 转换与 GPU 上传 | `model_import.py`、`tests/units/u52.c` |
| U53 | [Transformer 单层](../../manuscripts/part-11-transformer-generation/54-transformer-block.md) | 私有八维单层、双 Q 头/单 KV 头、逐步 GPU 中间值 | `tests/units/u53.c`、`tests/user/u53.c` |
| U54 | [自回归生成](../../manuscripts/part-11-transformer-generation/55-autoregressive-generation.md) | GPU embedding、LM head、argmax、两提示与自然 EOS | `transformer_oracle.py`、`tests/user/u54.c` |
| U55 | [六卡分片](../../manuscripts/part-11-transformer-generation/56-six-card-sharding.md) | 六个不同层、五条 32 字节 host-staged 边界 | `tests/user/u55.c`、`user/transport.c` |
| U56 | [异步 Fast 算子](../../manuscripts/part-11-transformer-generation/57-asynchronous-fast-operators.md) | 受限 Host Fast GEMV/残差、双 Stream/Event 与 reset | `tests/user/u56.c`、`device/tu_fast.c` |
| U57 | [Fast 映射缓存](../../manuscripts/part-12-integrated-system/58-fast-mapping-cache.md) | 每 Worker 十六槽、精确权限与范围失效 | `device/tu_vm.c`、`tests/units/u57.c` |
| U58 | [Reset 与恢复](../../manuscripts/part-12-integrated-system/59-reset-and-recovery.md) | SIMT、Copy 前缀、Graph 与 prepared Fast 的终态 | `tests/units/u58.c` |
| U59 | [双输入推理门禁](../../manuscripts/part-12-integrated-system/60-qwen-end-to-end.md) | 私有八维程序与独立正式 Qwen2-0.5B 门禁 | `tests/user/u59.c`、`real_model_gate.py` |
| U60 | [系统交织工作负载](../../manuscripts/part-12-integrated-system/61-integrated-system-workload.md) | 双 Task、取消、重置复用与正式 Trace | `tests/user/u60.c`、`tests/units/u60.c` |

每步仍先读正文，再运行本章 reference 对照、补 development、运行本章自己的 1/6 卡门禁和已完成前驱。一个 `UNIT=NN` 会重新编译本章程序与所有已接入前驱，不是直接调用上一程序的旧镜像。每张卡都必须在串口中有真实 BDF 记录，外层会检查客体累计标记的顺序和数量。`replay_docs.py` 仅重建有完整显式来源链的连续章节前缀；来源校验、构建和真实单/六卡运行是不同门禁，不能用旧编号日志或 reference 结果冒充当前回放验收。

## 哪些文件可以改，哪些先保持固定

| 目录或文件 | 角色 | 当前操作 |
|---|---|---|
| `development/kernel/`、`development/device/` | 累计实现源 | 按当前正文逐模块补齐，保留前驱能力 |
| `reference/` | 已接入章节的运行对照 | 可只读核对接口与结果，不要整棵复制覆盖 development |
| `tests/kernel/`、`tests/device/`、`tests/gpu/`、`tests/units/` | 固定输入与断言 | 先不改，不靠放宽预期制造 PASS |
| `support/`、`stages.json`、共享 ABI 头 | 入口、构建合同与唯一清单 | 接入新程序时才按明确合同更新，不是 TODO 捷径 |
| `tests/user/ch00..16.c` 与旧 `include/tutorial.h` | 早期用户样本参考 | 现有 `make run UNIT=NN` 不编入这些源，不作为起点 |

`PROFILE=reference` 只对 `stages.json` 中标为 `implemented` 的章节提供运行对照；`UNIT` 是独立程序编号，`DEVICES=1/6` 是同一程序的设备拓扑。旧 `STAGE=NN` 只是兼容别名，同时指定不同编号会被拒绝。开发版只累计运行自己已经完成的章节，不能用 reference 的结果代替自己的实现结果。

## 证据和终局边界

`build/tutorial-system/<profile>/<unit>/<source指纹>/` 保存源输入哈希、内核对象、RV32 GPU blob、隔离 QEMU 设备编译清单、固件组件和串口日志。外层 `TU RUN PASS unit=NN` 还检查设备数、guest 标记、panic 与超时；BUILD PASS、reference PASS 和 development PASS 不能相互代替。记录本次 `UNIT`、`PROFILE`、`DEVICES`、source 指纹和首个失败日志，避免拼接不同快照。

U53–U55 与 U59 的私有 Transformer 使用 H=8、vocab=8 固定形状，验证算术、状态和 token 顺序，不记录 tok/s；U56–U58/U60 的私有程序验证异步完成、缓存或恢复，也不声明加速。U59/U60 的 reference 外层在累计标记后，重新校验 pinned 资产，强制以 `diagnostic=1` 构建并运行正式 Qwen。正式比较覆盖 regression 与 challenge 的完整 token 序列；hidden/KV 位比较只覆盖 regression 的 27 个位置、24 层，没有生产完整 logits 数组比较。诊断运行可能只有 `QWEN PERF SNAPSHOT`，其 `perf_lines` 元数据不能当作吞吐；正式 Qwen 的性能入口与单次实测集中见 [U60：正式 Qwen 性能运行](../../manuscripts/part-12-integrated-system/61-integrated-system-workload.md#正式-qwen-性能运行)。

U60 的 `TU_TRACE=1` 指纹要求正式生产 Trace exporter 的实际记录通过 lossless、complete 与双引擎重叠门禁，且本门禁要求 `cycle_records=0`、`cycle_dropped=0`。Trace 来自正式模型运行，不是私有双 Task 程序每条命令的导出；Host Fast 不生成伪 RV32 Cycle 事件。U60 的 reference 已有 Trace OFF/ON、单卡/六卡和正式生产门禁证据，新增 IOMMU 后须重新验证，仍未独立运行 61 单元的 `--all` 总扫。`run-all` 与 `final` 的 reference 合同要求运行所有 61 个单元；development 对 U59/U60 只报告 build-only，不打印最终运行 PASS。U46/U47 的原 Trace 模式保留，完整系统的 smoke 与模型门禁见[根 README](../../README.md#完整系统构建与运行)。
