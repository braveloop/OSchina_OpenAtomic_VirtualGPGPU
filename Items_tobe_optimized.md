# Items to be optimized

我调研了近期仍活跃、与本项目最相关的 GPGPU/AI Infra 训练路线。结论很明确：你的项目已经不缺 API 数量，下一阶段应从“功能齐全的教学 GPU”升级为“具备并发执行、调度隔离、跨卡通信和可量化性能分析的 GPU 系统”。

## 值得参考的训练路线

| 资源 | 值得借鉴的重点 |
|---|---|
| [QEMU Camp 2026](https://qemu.gevico.online/) | PCIe、MMIO、设备建模、MMU、中断和 QTest。你的项目已经明显超过基础 Camp 项目，应继续深化设备并发模型 |
| [GPU MODE](https://github.com/gpu-mode) / [课程仓库](https://github.com/gpu-mode/lectures) | Profiling、FlashAttention、NCCL/NVSHMEM、多 GPU Kernel、性能竞赛。最值得学习的是“基准—归因—优化—回归”的方法 |
| [TileLang Puzzle](https://github.com/tile-ai/tilelang-puzzles) | 从 Copy、GEMM 到 Attention 的渐进优化和形状调优。适合用来改进你的算子 benchmark，不建议现在移植整个编译器 |
| [Stanford CS336](https://cs336.stanford.edu/) | 模型逐层分析、FlashAttention、显存优化和分布式训练，适合作为 Qwen 与多卡路径参考 |
| [NVIDIA DLI](https://www.nvidia.com/en-us/training/) | Nsight、CUDA并发、Multi-GPU、AI Infrastructure；真实 GPU 的性能分析方法可迁移到模拟器 |
| [AMD ROCm Training](https://www.amd.com/en/developer/browse-by-resource-type/training.html) | HIP、异步队列、Profiling、运行时和多 GPU，尤其适合参考开源 UMD 路线 |
| [NVIDIA AI/HPC Infrastructure](https://www.nvidia.com/en-us/training/academy/) | NCCL、DCGM、集群验证、故障定位和 GPU 运维，适合项目未来的 Infra 扩展 |

## 对当前项目的判断

你已经具备比较完整的纵向闭环：

- RVOS、KMD、UMD、CUDA 风格 Runtime；
- PCIe、BAR、Doorbell、Ring、Fence、IRQ、Reset；
- 两级 GPU 页表、TLB、GPUVA、Managed Memory；
- Stream、Event、GraphExec、异步内存池；
- RV32 SIMT、驻留 Warp、Scoreboard；
- 六张独立虚拟 GPGPU，runner 默认 6 卡并接受 1～6；
- Qwen 用户态推理和 Host Fast 算子。

现在最大的短板不再是“还缺哪个 CUDA API”，而是底层执行仍没有形成真正的并发 GPU 系统：

- 每卡仍以单物理 Ring 为核心，UMD 已有 Stream 优先级调度，不能重复实现一遍：[gpgpu_umd.c（第 1199 行）](quard-star/os/src/gpgpu_umd.c#L1199)。
- 设备只有一个主要 continuation，Graph IB 仍顺序推进：[gpgpu.c（第 279 行）](camp-rvosgpgpu/hw/gpgpu/gpgpu.c#L279)。
- DMA 在设备命令处理路径中同步执行，没有独立 Copy Engine：[gpgpu.c（第 214 行）](camp-rvosgpgpu/hw/gpgpu/gpgpu.c#L214)。
- Runtime 的 Device-to-Device Copy 仍明确返回不支持：[tgpu_runtime_api.c（第 307 行）](quard-star/os/lib/tgpu_runtime_api.c#L307)。

因此，即使接口叫 `MemcpyAsync`，目前也主要是“CPU 提交异步”，还不是 NVIDIA/AMD 意义上的 Copy/Compute 真正重叠。

## 最合理的优化顺序

### 1. 已完成统一 GPU 时间线基础

现有计数器已经贯通为一条可选的完整链路：

```
Runtime提交
→ KMD接收
→ Stream软件队列等待
→ Ring发布
→ Command Processor开始Copy/Compute工作
→ Command Processor结束工作
→ Fence发布
→ IRQ进入
→ RVOS任务Blocked→Ready
```

每条任务携带：

```
device_id
context_id
stream_id
dispatch_id
seqno
engine_id
```

设置 `RVOSGPGPU_TRACE=1` 后，runner 会打印 `GPU_TRACE_PATH`，逐设备 NDJSON 可导出为 Chrome/Perfetto JSON。当前实现同时区分：

- 宿主单调时间、QEMU 虚拟时间与 RVOS tick；
- 仅 RV32 软件模型有效的 GPU cycle；
- 队列等待时间；
- Copy/Compute执行时间；
- Fence到IRQ唤醒时间；
- GPUVA fault和迁移时间。

当前设备仍只有一个串行 Command Processor，因此所有记录固定为 `engine_id=0`，时间线不会伪造 Copy/Compute overlap；`Task Ready` 只表示任务进入 Ready，不表示已经 Running。导出器按设备、reset generation、dispatch/work、seqno/node 精确配对，并报告 dropped、errors 与 incomplete；这套基础用于定位端到端停顿，不代表直接提升 tokens/s。方法上仍可参考 [Nsight Compute Profiling Guide](https://docs.nvidia.com/nsight-compute/ProfilingGuide/) 和 [ROCProfiler SDK](https://rocm.docs.amd.com/projects/rocprofiler-sdk/en/latest/quick-reference/quick_guide.html)。

### 2. 实现独立 Copy Engine 与 Compute Engine

这是当前含金量最高的一项。

目标结构：

```
Stream/Graph
    ├── Copy Engine Queue
    └── Compute Engine Queue
             ↓
     Dependency/Fence retirement
```

实现后才真正支持：

```
H2D(n+1) || Kernel(n) || D2H(n-1)
```

关键点不是简单增加第二个线程，而是重新设计完成语义。多引擎允许后提交任务先完成，因此不能再把：

```
completed_seqno >= target_seqno
```

直接解释为此前所有任务都完成。应采用：

- 每 Engine timeline；
- 或全局连续退休窗口；
- Event建立跨 Engine 依赖；
- Stream内部仍保持FIFO；
- Reset、Fault和Free/Unmap传播到所有在途引用。

验收必须证明：

- 无依赖 Copy 与 Kernel 在时间线上重叠；
- 有 Event 依赖时严格串行；
- 后完成的高 seqno 不会让早期 Fence 被误判完成；
- Reset 后不会产生晚到写回；
- 六张卡之间状态互不污染。

### 3. 增加跨 Context 调度，而不是重复做 Stream 调度

当前已有单 Context 内的 Stream 优先级和轮转。下一步应做设备级 Context 仲裁：

```css
Context A：长Kernel
Context B：短延迟请求
Context C：DMA/Graph任务
              ↓
      设备级公平调度器
```

建议先实现命令边界或 Warp 安全点切换，不应夸大为真实硬件的任意指令级抢占。

重点指标：

- 短任务 P50/P99 延迟；
- 长任务吞吐损失；
- Context 最大等待时间；
- Fault/Reset 是否只影响目标 Context；
- 高优先级是否会饿死低优先级任务。

### 4. 让三张卡形成通信闭环

不要直接移植 NCCL。当前连 D2D 都未完成，直接接 NCCL 只会得到CPU中转包装层。

合理顺序是：

```rust
卡内D2D
→ 跨卡Host-staged Copy
→ 显式Peer Mapping/Peer Copy
→ tgpuComm
→ Ring AllReduce
→ ReduceScatter + AllGather
```

第一版可以诚实命名为 `host-staged`，不能宣称 P2P、NVLink 或 RDMA。

验收包括：

- 3张卡全部有向卡对拷贝；
- 非法Peer权限拒绝；
- Reset后旧Peer引用失效；
- 不同数据规模的延迟和逻辑带宽曲线；
- 三卡FP32 AllReduce与CPU结果一致。

### 5. 增加一个真正的训练工作负载

完成通信后，再加入小型数据并行训练，不必直接训练 Qwen：

```
Tiny MLP/Transformer
→ Forward
→ Backward
→ Gradient AllReduce
→ Optimizer Step
```

这样项目才能从“多卡推理设备模拟”进一步覆盖：

- 梯度同步；
- 通信计算重叠；
- 显存生命周期；
- 多卡故障；
- Collective性能分析。

这比继续增加几十个 CUDA 风格薄封装 API 更能体现 AI Infra 工程能力。

## 最推荐的下一阶段

如果只选择一个主题，我建议定为：

> 双引擎异步执行与可验证的跨引擎依赖完成。

执行顺序是：

1. 以已完成的统一 Trace 作为正确性与性能基线；
2. 用约2～3周实现 Copy/Compute 双引擎和正确 Fence retirement；
3. 再做跨 Context 公平调度；
4. 最后接三卡 D2D 和 `tgpuComm` Collective。

暂时不建议投入：

- 直接移植 NCCL/RDMA；
- 再扩充大量 CUDA API；
- 引入完整 TileLang/Triton 编译器；
- Kubernetes/Serving；
- 仅把 VRAM 从4GiB调到8GiB；
- 没有安全点定义的“任意Kernel抢占”。

这些要么依赖尚未完成的执行基础设施，要么会绕开你最有价值的 RVOS、KMD、GPUVM 和设备模型主线。
