# RVOS GPGPU：从 U00 开始累计实现

## 从这里开始

U00 提供一套已经能够启动的 RV64 CPU OS 基线，无需从空白内核开始搭建。基线包含：

- 从 QEMU pflash、OpenSBI 到 RVOS 的完整引导链；
- RVOS 的 S 态汇编入口、内核栈和 C 语言入口 `os_main`；
- SBI 串口输出、基础字符串与格式化输出函数；
- hart ID、OpenSBI 启动参数和 Bare 地址模式检查；
- 交叉编译、固件打包、QEMU 启动和串口结果校验脚本。

若希望进一步了解完整 CPU OS 的构建过程，可以参考 rCore、xv6 或 quard-star 等开源操作系统项目。

运行 U00 会编译并启动这套 CPU OS，确认 RVOS 已经进入 S 态并能通过串口输出结果。随后从 U01 开始，在这套基线上依次加入 PCI GPGPU 枚举、设备地址空间、命令提交、SIMT 执行、内存管理、异步队列、多卡通信和模型推理。开发代码位于 `development/`，`reference/` 提供同一接口的完整实现，`tests/` 负责固定每章的验收条件。

U00–U08、U10–U13、U15 页面中标有 `tu-source mode=replace` 的代码，是对应章节完成时可拼接的最小完整文件，用于理解和回放当时的累计状态。其他页面多选取当前 `reference/` 中的关键函数，必须结合所链接的完整源文件阅读，不可把摘录当成覆盖当前实现的整文件。旧章节的历史回放证据与当前 59 个 reference 程序的实现状态分别记录，不代表所有章节页面都重放了现行开发过程。

在 Ubuntu 24.04 的仓库根目录运行：

```bash
make -C examples/tutorial run UNIT=00
```

默认运行 `PROFILE=development`。成功时客体打印 `TU STAGE PASS stage=00`，外层打印 `TU RUN PASS unit=00 ... devices=0 markers=1`。随后打开 [U01：PCI 枚举与六卡 BAR](part-01-device-foundation/01-pci-enumeration.md)，按目录顺序继续实现和运行下一章。

U51–U53 和 U57 的私有八维 Transformer 用固定输入证明数值与状态边界，不报告 tok/s。U57/U58 另有 `diagnostic=1` 的正式 Qwen 正确性门禁；完整系统的独立吞吐命令、2026-10-08 单次结果和证据见 [U58：正式 Qwen 性能运行](part-12-integrated-system/58-integrated-system-workload.md#正式-qwen-性能运行)。这些数据来自 QEMU 软件系统，不代表物理 GPU 或稳定吞吐。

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
part-01-device-foundation/04-rv32-simt
```

```{toctree}
:maxdepth: 1
:caption: 第二单元 · SIMT 与执行调度

part-02-simt-execution/05-simt-control-flow
part-02-simt-execution/06-cta-shared-barrier
part-02-simt-execution/07-warp-scoreboard
part-02-simt-execution/08-rv32-floating-point
part-02-simt-execution/09-worker-dispatch
```

```{toctree}
:maxdepth: 1
:caption: 第三单元 · 用户隔离与地址对象

part-03-user-address-objects/10-user-gpu-uapi
part-03-user-address-objects/11-context-isolation
part-03-user-address-objects/12-buffer-objects
part-03-user-address-objects/13-gpuva-reservations
part-03-user-address-objects/14-gpu-page-walker
```

```{toctree}
:maxdepth: 1
:caption: 第四单元 · 映射事务与上下文管理

part-04-vm-context-management/15-context-tlb
part-04-vm-context-management/16-vm-bind-transactions
part-04-vm-context-management/17-async-vm-bind
part-04-vm-context-management/18-driver-current-context
part-04-vm-context-management/19-runtime-primary-context
```

```{toctree}
:maxdepth: 1
:caption: 第五单元 · Kernel 提交与异步队列

part-05-asynchronous-runtime/20-module-kernel-arguments
part-05-asynchronous-runtime/21-streams
part-05-asynchronous-runtime/22-events
part-05-asynchronous-runtime/23-resource-lifetimes
part-05-asynchronous-runtime/24-host-pinning
```

```{toctree}
:maxdepth: 1
:caption: 第六单元 · 数据复制与双引擎

part-06-copy-engines/25-pitched-copies
part-06-copy-engines/26-device-to-device-copy
part-06-copy-engines/27-copy-compute-engines
part-06-copy-engines/28-cross-engine-dependencies
```

```{toctree}
:maxdepth: 1
:caption: 第七单元 · GPGPU 虚拟内存与软件一致性

part-07-memory-coherence/29-memory-pools
part-07-memory-coherence/30-stream-ordered-free
part-07-memory-coherence/31-managed-address-space
part-07-memory-coherence/32-managed-cpu-fault
part-07-memory-coherence/33-managed-gpu-fault
part-07-memory-coherence/34-warp-fault-resume
part-07-memory-coherence/35-managed-ownership-transfer
```

```{toctree}
:maxdepth: 1
:caption: 第八单元 · Graph 捕获、回放与驻留 IB

part-08-graphs/36-graph-capture
part-08-graphs/37-graph-instantiation
part-08-graphs/38-graph-replay
part-08-graphs/39-resident-indirect-buffers
part-08-graphs/40-graph-update-lifetime
```

```{toctree}
:maxdepth: 1
:caption: 第九单元 · 多设备通信与执行观测

part-09-multicard-observability/41-multi-device-contexts
part-09-multicard-observability/42-host-staged-transport
part-09-multicard-observability/43-multi-device-exchange
part-09-multicard-observability/44-timeline-tracing
part-09-multicard-observability/45-cycle-tracing
```

```{toctree}
:maxdepth: 1
:caption: 第十单元 · 算子与模型资产

part-10-operators-model-assets/46-gemv-kernel
part-10-operators-model-assets/47-normalization-reduction
part-10-operators-model-assets/48-attention-kv-cache
part-10-operators-model-assets/49-gated-mlp
part-10-operators-model-assets/50-model-import
```

```{toctree}
:maxdepth: 1
:caption: 第十一单元 · Transformer 生成与分片

part-11-transformer-generation/51-transformer-block
part-11-transformer-generation/52-autoregressive-generation
part-11-transformer-generation/53-six-card-sharding
part-11-transformer-generation/54-asynchronous-fast-operators
```

```{toctree}
:maxdepth: 1
:caption: 第十二单元 · 缓存、恢复与完整系统

part-12-integrated-system/55-fast-mapping-cache
part-12-integrated-system/56-reset-and-recovery
part-12-integrated-system/57-qwen-end-to-end
part-12-integrated-system/58-integrated-system-workload
```
