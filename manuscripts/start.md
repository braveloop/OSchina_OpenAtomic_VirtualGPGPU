# RVOS GPGPU：从 U00 开始累计实现

## 从这里开始

U00 提供一套已经能够启动的 RV64 CPU OS 基线，无需从空白内核开始搭建。基线包含：

- 从 QEMU pflash、OpenSBI 到 RVOS 的完整引导链；
- RVOS 的 S 态汇编入口、内核栈和 C 语言入口 `os_main`；
- SBI 串口输出、基础字符串与格式化输出函数；
- hart ID、OpenSBI 启动参数和 Bare 地址模式检查；
- 交叉编译、固件打包、QEMU 启动和串口结果校验脚本。

若希望进一步了解完整 CPU OS 的构建过程，可以参考 rCore、xv6 或 quard-star 等开源操作系统项目。

运行 U00 会编译并启动这套 CPU OS，确认 RVOS 已经进入 S 态并能通过串口输出结果。随后从 U01 开始，在这套基线上依次加入 PCI GPGPU 枚举、设备地址空间、命令提交、SIMT 执行、内存管理、异步队列、多卡通信和模型推理。开发代码位于 `development/`，`reference/` 提供同一接口的完整实现，`tests/` 负责固定配套程序章节的验收条件。

文档的第 06 章单独解释[QEMU GPGPU C-model](part-02-simt-execution/06-gpgpu-c-model.md)，位于 IOMMU 章节之后、RV32 SIMT 章节之前。它没有新的程序 UNIT；读完后从第 07 章继续实现 U06，命令仍使用 `UNIT=06`。从这里起章节号比程序 UNIT 大一；重排章节的 UNIT 和固定程序文件名已随实施顺序联动，原有断言保留并在对应阶段继续累计验收。

标有 `tu-source mode=replace` 的代码按 `part` 拼接后，是该章完成时的累计文件；`tu-source-file` 指向该章新增或修改的完整文件下载。没有源码增量的章节会明确标出 `tu-source-unchanged`。其他代码块是关键函数或示意片段，需结合页面链接的完整源文件阅读。`development/` 是逐章实现的工作区，`reference/` 是对照实现；运行结果只对应实际选择的 profile、源码和设备配置。

在 Ubuntu 24.04 的仓库根目录运行：

```bash
make -C examples/tutorial run UNIT=00
```

默认运行 `PROFILE=development`。成功时客体打印 `TU STAGE PASS stage=00`，外层打印 `TU RUN PASS unit=00 ... devices=0 markers=1`。随后打开 [U01：PCI 枚举与六卡 BAR](part-01-device-foundation/01-pci-enumeration.md)，按目录顺序继续实现和运行下一章。

U53–U55 和 U59 的私有八维 Transformer 用固定输入证明数值与状态边界，不报告 tok/s。U59/U60 另有 `diagnostic=1` 的正式 Qwen 正确性门禁；完整系统的独立吞吐命令、2026-10-08 单次结果和证据见 [U60：正式 Qwen 性能运行](part-12-integrated-system/61-integrated-system-workload.md#正式-qwen-性能运行)。这些数据来自 QEMU 软件系统，不代表物理 GPU 或稳定吞吐。

```{toctree}
:maxdepth: 1
:caption: 环境准备

preparation
```

```{toctree}
:maxdepth: 1
:caption: 第一单元 · PCI 与设备执行基础

part-01-device-foundation/01-pci-enumeration
part-01-device-foundation/02-sv39-vram
part-01-device-foundation/03-ring-dma-irq
part-01-device-foundation/04-iommu-page-tables
part-01-device-foundation/05-iommu-dma-faults
```

```{toctree}
:maxdepth: 1
:caption: 第二单元 · SIMT 与执行调度

part-02-simt-execution/06-gpgpu-c-model
part-02-simt-execution/07-rv32-simt
part-02-simt-execution/08-simt-control-flow
part-02-simt-execution/09-cta-shared-barrier
part-02-simt-execution/10-warp-scoreboard
part-02-simt-execution/11-rv32-floating-point
part-02-simt-execution/12-worker-dispatch
```

```{toctree}
:maxdepth: 1
:caption: 第三单元 · 用户隔离与地址对象

part-03-user-address-objects/13-user-gpu-uapi
part-03-user-address-objects/14-context-isolation
part-03-user-address-objects/15-buffer-objects
part-03-user-address-objects/16-gpuva-reservations
part-03-user-address-objects/17-gpu-page-walker
```

```{toctree}
:maxdepth: 1
:caption: 第四单元 · GPGPU 虚拟内存与软件一致性

part-04-memory-coherence/18-memory-pools
part-04-memory-coherence/19-stream-ordered-free
part-04-memory-coherence/20-managed-address-space
part-04-memory-coherence/21-managed-cpu-fault
part-04-memory-coherence/22-managed-gpu-fault
part-04-memory-coherence/23-warp-fault-resume
part-04-memory-coherence/24-managed-ownership-transfer
```

```{toctree}
:maxdepth: 1
:caption: 第五单元 · 映射事务与上下文管理

part-05-vm-context-management/25-context-tlb
part-05-vm-context-management/26-vm-bind-transactions
part-05-vm-context-management/27-async-vm-bind
part-05-vm-context-management/28-driver-current-context
part-05-vm-context-management/29-runtime-primary-context
```

```{toctree}
:maxdepth: 1
:caption: 第六单元 · Kernel 提交与异步队列

part-06-asynchronous-runtime/30-module-kernel-arguments
part-06-asynchronous-runtime/31-streams
part-06-asynchronous-runtime/32-events
part-06-asynchronous-runtime/33-resource-lifetimes
part-06-asynchronous-runtime/34-host-pinning
```

```{toctree}
:maxdepth: 1
:caption: 第七单元 · 数据复制与双引擎

part-07-copy-engines/35-pitched-copies
part-07-copy-engines/36-device-to-device-copy
part-07-copy-engines/37-copy-compute-engines
part-07-copy-engines/38-cross-engine-dependencies
```

```{toctree}
:maxdepth: 1
:caption: 第八单元 · Graph 捕获、回放与驻留 IB

part-08-graphs/39-graph-capture
part-08-graphs/40-graph-instantiation
part-08-graphs/41-graph-replay
part-08-graphs/42-resident-indirect-buffers
part-08-graphs/43-graph-update-lifetime
```

```{toctree}
:maxdepth: 1
:caption: 第九单元 · 多设备通信与执行观测

part-09-multicard-observability/44-multi-device-contexts
part-09-multicard-observability/45-host-staged-transport
part-09-multicard-observability/46-multi-device-exchange
part-09-multicard-observability/47-timeline-tracing
part-09-multicard-observability/48-cycle-tracing
```

```{toctree}
:maxdepth: 1
:caption: 第十单元 · 算子与模型资产

part-10-operators-model-assets/49-gemv-kernel
part-10-operators-model-assets/50-normalization-reduction
part-10-operators-model-assets/51-attention-kv-cache
part-10-operators-model-assets/52-gated-mlp
part-10-operators-model-assets/53-model-import
```

```{toctree}
:maxdepth: 1
:caption: 第十一单元 · Transformer 生成与分片

part-11-transformer-generation/54-transformer-block
part-11-transformer-generation/55-autoregressive-generation
part-11-transformer-generation/56-six-card-sharding
part-11-transformer-generation/57-asynchronous-fast-operators
```

```{toctree}
:maxdepth: 1
:caption: 第十二单元 · 缓存、恢复与完整系统

part-12-integrated-system/58-fast-mapping-cache
part-12-integrated-system/59-reset-and-recovery
part-12-integrated-system/60-qwen-end-to-end
part-12-integrated-system/61-integrated-system-workload
```
