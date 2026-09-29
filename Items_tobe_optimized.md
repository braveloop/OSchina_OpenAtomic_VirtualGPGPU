# 六卡并行推理、NCCL-style 通信库与 RDMA 路线

本文把多卡主线收敛为六个阶段：保留已完成的统一 Trace，依次建立设备侧双引擎、可替换 transport、
六卡模型分片和多请求流水线，最后交付项目自有 `tgpuComm`、Peer/RDMA 模型与完整矩阵。`tgpuComm`
借鉴 NCCL 的 communicator、Collective 与 group call 语义，但仍是待实现的项目接口，不声称 NCCL ABI 兼容。

## 1. 目标与当前边界

当前 [`tgpuqwen.c`](quard-star/os/user/tgpuqwen.c) 固定选择 device 0，并用一个常驻 token `GraphExec`
执行 24 层 Qwen；Runtime D2D 仍返回 `NotSupported`，所以现状不是多卡推理。项目虽可创建六张虚拟卡，
但它们位于同一 QEMU 进程并共享宿主 CPU 和 DDR，不等价于六张物理 GPU，也不能预设线性加速。

目标分片为卡 0 执行 Embedding 与 Decoder 0～3，卡 1～4 执行 Decoder 4～19，卡 5 执行
Decoder 20～23、Final Norm、LM Head 与 Argmax。每卡只驻留自己的权重、KV Cache、临时张量、
Context/GPUVA、Stream 与 GraphExec；先以四层均分验证正确性，再依据 Trace 调整首尾不平衡。

最终门禁要求单请求逐层、逐 token 和 EOS 与 device 0 基线一致，多请求或 microbatch 在六阶段真实重叠，
且 Reset、Fault、取消和 Free/Unmap 后没有跨请求污染或晚写回。性能同时报告 latency、throughput、
通信算法与 transport，并明确 Host Fast 的六卡仍竞争同一宿主 CPU。

## 2. 六阶段总表

| 阶段 | 状态 | 核心交付 | 阶段出口 |
|---:|---|---|---|
| 1 | 已完成 | Runtime→KMD→QEMU→Fence/IRQ 统一 Trace | lossless；阶段 2 已把单一 `engine_id=0` 扩展为按引擎配对 |
| 2 | 已完成 | 每卡 Copy/Compute 引擎与完整完成语义 | 无依赖工作重叠，依赖与回收不误退休 |
| 3 | 待实现 | D2D、transport 抽象与 host-staged 通信 | 30 个有向卡对和失败矩阵通过 |
| 4 | 待实现 | 六卡 Qwen 四层分片 | 单请求逐层、token、EOS 与单卡一致 |
| 5 | 待实现 | request slot 与多请求六阶段流水 | 1/2/4/6 并发重叠且状态隔离 |
| 6 | 待实现 | `tgpuComm`、Peer/RDMA 与收口 | Collective、RDMA 模型、故障和性能矩阵通过 |

阶段 6 不是可选附录；没有 RNIC 时也必须交付确定性 RDMA 模型。训练、梯度同步、跨 Context 抢占和
集群 Serving 不在本路线内，真正跨节点与 GPUDirect RDMA 实机结果也不属于当前单 QEMU 的完成声明。

## 3. 各阶段实施与出口

### 阶段 1：统一 Trace 基线（已完成）

现有 Trace 已贯通 Runtime、KMD 软件队列、物理 Ring、Command Processor、Fence、IRQ 与 RVOS 唤醒，
并能按 device、context、stream、seqno 和 reset generation 配对区间。后续增加 engine、request、
microbatch、stage 与通信字段时必须保持旧记录可解释；任何 `dropped/errors/incomplete` 非零的运行只作诊断。

### 阶段 2：Copy/Compute 双引擎（已完成）

每卡已拆为一条 Copy queue 与一条 Compute queue，并复用 Stream priority、`enqueue_order` 和 ticket。
engine-local timeline 只表示具体引擎完成；每个work保存engine-aware Fence，Stream logical ticket 只从队头逐work查询并连续退休。高 ticket
可以先完成，但不能越过低 ticket 唤醒 Event、wait 或资源回收。Fence 身份包含
`device/context/engine/generation/seqno`，跨 Stream/Engine wait 转成显式完成依赖。混合 Graph 按连续
engine 段提交并聚合完成，纯 Compute Qwen Graph 仍使用常驻 IB。

在途工作持有 BO、mapping、pinned region、GraphExec、Event 与 staging 引用。Reset 在清理 VRAM 与映射前
等待异步 HostFast worker，并以 generation 屏障禁止旧 VRAM/host 写回、Fence 或 IRQ 污染新世代。
Copy 以 64 KiB 分块异步推进；Qwen 实际使用的 HostFast 算子通过 prepare/execute/commit 边界在专用 worker
运行，动态 GPUVA 与物理范围在启动前解析，冲突 Copy 分块等待，非 Qwen Fast 路径仍保持同步。

2026-09-29 的服务器门禁通过 Device 17/17、KMD 11/11、Managed 11/11、SIMT 21/21，并覆盖
`0x100000005` 高 seqno、Copy/HostFast Reset 无晚写及六卡隔离。最终 Trace-on 运行得到
`records=69436 errors=0 incomplete=0 dropped=0`；RV32+Copy 重叠 `47427861 ns`，HostFast+Copy 重叠
`11706 ns`，Context、Runtime facade、六卡和 Qwen 固定 8 token 同时通过。证据为
`build-20260928T183049Z.118328.log`、`run-20260928T183719Z.120505.log` 与
`logs/gpgpu-trace.28KHfu/gpgpu-trace.json`。首版仍只有一条 Copy 加一条 Compute，只证明两路重叠，
不声称 H2D、Kernel、D2H 三路并行。

### 阶段 3：D2D、transport抽象与host-staged通信（待实现）

先实现卡内 D2D 的 GPUVA 范围、权限、重叠与引用规则，由 Copy Engine 执行而不是 Runtime CPU `memcpy`。
在 Runtime/Copy Engine 间定义统一 transport 操作：`capability`、`connect`、`register-window`、`post`、
`progress`、`completion`、`abort`。host-staged 是首个实现；后续 Peer 与 RDMA 复用接口和完成状态，
但必须分别验证数据路径、权限、故障和性能，不能用一种 transport 的通过替代另一种。

跨卡首版按源 D2H、pinned staging slot、目标 H2D 和目标消费依赖推进。slot 记录双端 device/generation、
request、范围、字节数与终态；池耗尽时阻塞或返回稳定可重试状态。任一侧 Reset、Fault 或取消必须
`abort` 并阻止陈旧消费。六卡 `6 × 5 = 30` 个有向卡对全部覆盖边界尺寸、非法 GPUVA、只读目标、
重叠、Free/Unmap 和双端 Reset；此阶段仍称 host-staged，不冒充 Peer、RDMA 或 NCCL。

### 阶段 4：六卡 Qwen 分片（待实现）

把 device 0 单图拆成六个局部图，每卡只创建本段权重映射、KV、scratch 与 GraphExec。FP32 hidden 边界为
`896 × 4 = 3584` 字节，五个边界各一次 D2H 和 H2D，因此主路径每 token 有 10 次 DMA；还要单列
Fence/Event、描述符和 next-token 回送。卡 5 的 next token 通过明确 transport 返回卡 0，不能依赖全局变量。

出口是固定 prompt 的逐层 hidden 误差、逐 token、KV position 与 EOS 满足显式规则，并证明各卡只驻留
分片而非完整模型。单请求串行通过仅验证分片正确性，不代表流水线或 Collective 已完成。

### 阶段 5：多请求六阶段流水线（待实现）

每个 request slot 独立拥有 KV Cache、position、当前 token、hidden staging、Graph 动态参数、scratch、
错误和完成 Event，只共享不可变权重或图模板。有限 in-flight 窗口和逐阶段背压允许请求 A 进入卡 1 后
卡 0 处理请求 B，同时保持单请求 token 的自回归顺序；取消只清理本请求引用，不能 Reset 整卡。

出口覆盖 1/2/4/6 个请求，报告 prefill、decode、end-to-end、tokens/s、requests/s、P50/P99、queue/slot
等待与失败数。Trace 必须显示六阶段稳态处理不同 request id；仅 API 提交接近或同一请求跨卡接力不算重叠。

### 阶段 6：`tgpuComm`通信库、Peer/RDMA与收口（待实现）

实现项目自有 `tgpuComm`：communicator 管理 rank、topology、channel、op sequence 与 error，提供 P2P
send/recv 以及 AllReduce、ReduceScatter、AllGather、Broadcast。每次操作明确 count、dtype、root、order
和 match，group 批量提交只减少提交开销；完成仍以 Stream/Fence 表达，group 返回不能冒充设备已完成。

选择器按 topology 与 message size 在 ring/tree 间选择，以 chunk/slice/credit pipeline 控制在途数据，
并可落到 host-staged、Peer 或 RDMA transport。Trace 记录 comm、rank、channel、algorithm、transport 和 bytes；
CPU oracle 覆盖每种 Collective、尾块与异常输入，小消息报告延迟，大消息报告稳态带宽和协议开销。

RDMA 模型提供项目等价的 MR、PD、QP、CQ、WQE：buffer registration/window 校验 GPUVA 范围、权限及
`lkey/rkey` 等价凭据，progress engine 明确区分本地完成、远端可见和消费许可。registration cache 以
allocation/mapping identity 加 generation 为键；Free/Unmap/Reset 立即撤销，timeout/Fault/abort 必须
终结双方工作并回收 WQE、窗口、引用与 credit，不能留下可被新世代命中的注册项。

当前单 QEMU 且无 RNIC 时交付确定性 RDMA model/loopback，用它验证协议、乱序、背压和故障，但不冒充
跨节点或 GPUDirect RDMA。真正跨节点还需 bootstrap、独立节点连接、RNIC/provider 和实机测量；接口、
连接状态机与失败设计仍须在本阶段完成，不能因无 RNIC 删除 RDMA。最终还要通过 30 卡对长期压力、
Reset/Fault/取消和资源回收；若共享 CPU/DDR 下无收益，按 Trace 归因而不降低门禁。

## 4. 关键约束与验收矩阵

queue 决定可运行性，engine timeline 记录局部完成，Stream ticket 表示用户可见 FIFO，三者不能合并为一个
`completed_seqno`。跨卡对象必须携带双端身份和引用；一个请求的 token `n+1` 依赖 token `n` 的 Argmax，
吞吐只能来自独立请求或 microbatch。五条 host-staged 边界是十次 DMA，不能只用 3584 字节除耗时宣称带宽。

| 维度 | 必测组合 | 判定 |
|---|---|---|
| Trace/引擎 | 全阶段、依赖/无依赖 Copy/Compute | 三项为零；区间按预期重叠或串行 |
| 顺序/生命周期 | 乱序完成、Event、Free/Unmap/Reset | ticket 连续退休，无旧 generation 晚写 |
| 通信 | 30 有向卡对，三种 transport | 字节、权限、路径和错误隔离正确 |
| `tgpuComm` | P2P、四种 Collective、group、ring/tree | order/match 正确，结果符合 CPU oracle |
| RDMA | MR/PD/QP/CQ/WQE、撤销、timeout/abort | 三种完成含义可辨，注册与 credit 最终回收 |
| 数值/分片 | 单卡/六卡、逐层/token/EOS | 显式 FP32 容差通过，仅局部状态驻留 |
| 并发/性能 | 1/2/4/6 请求，小/大消息 | 状态隔离，报告延迟、吞吐、算法和 transport |
| 故障 | 双端 Reset、Copy/Kernel/transport Fault | 其他卡继续，无跨域污染 |

## 5. 官方参考与采用边界

| 官方资料 | 采用机制 | 不复制边界 |
|---|---|---|
| [NCCL communicator](https://docs.nvidia.com/deeplearning/nccl/user-guide/docs/usage/communicators.html)、[Collectives](https://docs.nvidia.com/deeplearning/nccl/user-guide/docs/usage/collectives.html)、[Group Calls](https://docs.nvidia.com/deeplearning/nccl/user-guide/docs/usage/groups.html) | rank/communicator、Collective 契约与批量提交 | 不声称 NCCL ABI、CUDA transport 或算法实现兼容 |
| [rdma-core / libibverbs](https://github.com/linux-rdma/rdma-core) | MR/PD/QP/CQ/WQE、注册和完成模型 | 不复制内核 uverbs/provider ABI，不把 loopback 当 RNIC |
| [GPUDirect RDMA](https://docs.nvidia.com/cuda/gpudirect-rdma/) | GPU 内存注册、映射生命周期与可见性问题 | 不声称 CUDA、peer-memory、DMA-BUF 或实机 GPUDirect 支持 |
| [CUDA 并发执行](https://docs.nvidia.com/cuda/cuda-c-programming-guide/index.html#asynchronous-concurrent-execution) / [Linux dma-fence](https://docs.kernel.org/driver-api/dma-buf.html) | Stream/Event、引擎重叠、Fence 生命周期 | 不假设 CUDA 引擎数量，也不搬入 DRM/dma-buf ABI |
| [AMDGPU driver core](https://docs.kernel.org/gpu/amdgpu/driver-core.html) / [Intel Xe](https://docs.kernel.org/gpu/xe/) | ring、queue、VM、Fence 与 reset 边界 | 不复制固件、真实 GPUVM 或厂商命令编码 |

参考资料只约束接口分层、顺序、生命周期和故障语义。另一路线中的 Linux 异步 launch 只让 launch ioctl
不再同步等待，不等于本路线的 RVOS/QEMU Copy+Compute 双引擎，也不等于 `tgpuComm` 或 RDMA progress。
