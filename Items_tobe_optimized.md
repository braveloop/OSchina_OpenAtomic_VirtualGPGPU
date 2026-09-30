# 六卡并行推理、NCCL-style 通信库与 RDMA 路线

本文把多卡主线收敛为六个阶段：保留已完成的统一 Trace，依次建立设备侧双引擎、可替换 transport、
六卡模型分片和多请求流水线，最后交付项目自有 `tgpuComm`、Peer/RDMA 模型与完整矩阵。`tgpuComm`
借鉴 NCCL 的 communicator、Collective 与 group call 语义，但仍是待实现的项目接口，不声称 NCCL ABI 兼容。

## 1. 目标与当前边界

当前 [`tgpuqwen.c`](quard-star/os/user/tgpuqwen.c) 固定选择 device 0，并用一个常驻 token `GraphExec`
执行 24 层 Qwen。阶段 3 已打通卡内 D2D 和显式 host-staged 跨卡传输，但尚未把权重、层图和请求状态分片，
所以现状仍不是多卡推理。六张虚拟卡位于同一 QEMU 进程并共享宿主 CPU 和 DDR，不等价于六张物理 GPU，
也不能预设线性加速。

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
| 3 | 已完成 | 卡内 D2D、七操作 transport 与有界 pinned host-staged | 30 个有向卡对、边界与故障矩阵通过；不宣称 Peer/RDMA |
| 4 | 待实现 | 六卡 Qwen 四层分片 | 单请求逐层、token、EOS 与单卡一致 |
| 5 | 待实现 | request slot 与多请求六阶段流水 | 1/2/4/6 并发重叠且状态隔离 |
| 6 | 待实现 | `tgpuComm`、Peer/RDMA 与收口 | Collective、RDMA 模型、故障和性能矩阵通过 |

阶段 6 不是可选附录；没有 RNIC 时也必须交付确定性 RDMA 模型。训练、梯度同步、跨 Context 抢占和
集群 Serving 不在本路线内，真正跨节点与 GPUDirect RDMA 实机结果也不属于当前单 QEMU 的完成声明。

## 3. 各阶段实施与出口

### 阶段 1：统一 Trace 基线（已完成）

#### 问题分析

单靠算子耗时无法解释 Runtime 排队、驱动提交、设备执行与任务唤醒之间的差距，也无法区分宿主时间、
QEMU 虚拟时间和模型 cycle。没有跨层身份字段时，即使发生等待或故障，也难把同一任务的记录配对。

#### 本阶段目标

建立 Runtime→KMD→Ring→Engine→Fence/IRQ→RVOS 唤醒的统一时间线，使每个任务按 device、context、
stream、seqno 和 reset generation 定位，并明确记录所属时间域。

#### 实施步骤

现有实现已把软件队列和设备记录接入同一导出路径，阶段 2 又增加了 Copy/Compute 的 `engine_id`。
后续添加 request、microbatch、pipeline stage 和 transport 字段时沿用原身份，不改变旧记录的含义。

#### 验收条件

导出能配对提交、执行与完成区间，并分别报告 `dropped`、`errors` 和 `incomplete`；任一项非零的运行
仅可用于定位问题，不能作为完整性能证据。

### 阶段 2：Copy/Compute 双引擎（已完成）

#### 问题分析

单条物理队列串行执行复制和计算，即使 Runtime 同时提交两类工作，也不能产生设备侧重叠。拆成双引擎后，
两条完成时间线可能乱序前进：若把高 seqno 的引擎完成当成整个 Stream 完成，就会过早唤醒等待者或回收资源。
Reset 还须等两条队列及异步写入静止，才能安全清理或复用设备内存。

#### 本阶段目标

每卡用一条 Copy queue 和一条 Compute queue 实现无依赖复制与计算的两路重叠；Stream 内保持提交顺序，
跨引擎依赖、Event、资源回收和 Reset 均以真实完成状态为准。

#### 实施步骤

1. 每卡把复制命令送入 Copy queue、计算命令送入 Compute queue；两条队列沿用 Stream priority、
   `enqueue_order` 和 ticket 选择工作。无依赖的两类工作可同时推进，引擎各自的 timeline 只记录本引擎完成。
2. 每项工作保存 engine-aware Fence，其身份为 `device/context/engine/generation/seqno`。Stream logical
   ticket 逐项查询队头工作的 Fence 并连续退休；高 ticket 先完成时，仍不能越过未完成的低 ticket
   唤醒 Event、wait 或释放引用。
3. 跨 Stream、跨引擎的 wait 转为显式完成依赖，避免 Copy 和 Compute 各自推进时破坏消费顺序。
   混合 Graph 按连续 engine 段提交并聚合完成；纯 Compute 的 Qwen Graph 继续使用常驻 IB。
4. Copy 按 64 KiB 分块异步推进。Qwen 实际使用的 Host Fast 算子在专用 worker 上按
   prepare/execute/commit 执行：启动前解析动态 GPUVA 与物理范围，冲突的 Copy 分块等待相应计算，
   非 Qwen Fast 路径仍同步执行。
5. 在途工作持有 BO、mapping、pinned region、GraphExec、Event 和 staging 引用。Reset 先等异步
   Host Fast worker 与在途写入静止，再清理或复用 VRAM 与映射；generation 校验拒绝旧 Fence、IRQ
   和 Host 侧提交。Host Fast worker 能直接写共享 VRAM，generation 不能撤销已发生的 VRAM 写入，
   因而不能替代 Reset 的静止顺序。

#### 验收条件

2026-09-29 的服务器门禁通过 Device 17/17、KMD 11/11、Managed 11/11、SIMT 21/21，并覆盖
`0x100000005` 高 seqno、Copy/HostFast Reset 无晚写及六卡隔离。最终 Trace-on 运行得到
`records=69436 errors=0 incomplete=0 dropped=0`；RV32+Copy 重叠 `47427861 ns`，HostFast+Copy 重叠
`11706 ns`，Context、Runtime facade、六卡和 Qwen 固定 8 token 同时通过。证据为
`build-20260928T183049Z.118328.log`、`run-20260928T183719Z.120505.log` 与
`logs/gpgpu-trace.28KHfu/gpgpu-trace.json`。首版仍只有一条 Copy 加一条 Compute，只证明两路重叠，
不声称 H2D、Kernel、D2H 三路并行。

### 阶段 3：D2D、transport 抽象与 host-staged 通信（已完成）

#### 问题分析

六张虚拟卡拥有相互独立的 Context 与 GPUVA；相同数值的 VA 不能标识跨卡对象。仅有 H2D/D2H
无法表达卡内双 GPUVA 的复制，也无法安全地把一张卡的输出交给另一张卡。跨卡请求必须记录两端身份、
资源世代和传输终态，明确区分“目标 DMA 完成”与“目标计算可以开始”。

#### 本阶段目标

卡内 D2D 交给设备 Copy Engine；跨卡以有界 pinned host-staged transport 交接数据，并用七项操作
约束双端身份、窗口、完成和中止。Peer 与 RDMA 后续复用接口，仍须分别验收数据路径。

#### 实施步骤

1. [`gpgpu_umd.c`](quard-star/os/src/gpgpu_umd.c) 的 `memory_copy_d2d_async` 校验同一 Context 的源读、
   目标写、GPUVA 范围及物理别名重叠，并让在途 Copy 持有双端 BO。`GPGPU_CMD_D2D` 进入设备 Copy
   ring；[`gpgpu_vm.c`](camp-rvosgpgpu/hw/gpgpu/gpgpu_vm.c) 按描述符 Context 翻译双端地址，先探测，
   再按 64 KiB 分块复制，不经 Runtime CPU `memcpy`。
2. [`gpu_runtime.c`](quard-star/os/lib/gpu_runtime.c) 实现 `capability`、`connect`、`register-window`、
   `post`、`progress`、`completion`、`abort` 七项操作。`connect` 固定双端 device、Context、reset
   generation 和 resource epoch；`register-window` 经 KMD 校验 BO、GPUVA、权限和连续偏移，
   `post` 再检验窗口，拒绝注册后发生的 Free/Unmap。
3. host-staged 先让源卡 D2H 写入 pinned slot；源 Stream 完成且双端窗口仍有效后，目标卡 H2D
   读取同一 slot。四个 slot 共用独立的进程期 Context，每个 slot 至多承载一块 64 KiB 在途数据；
   池满返回可重试 `BUSY`。`completion` 在目标 H2D 完成后才成功，调用者随后提交目标消费，
   当前不会自动注入跨设备 Event。
4. `progress` 检查双端世代、Stream 错误及每块窗口。任一侧 Reset、GPU fault 或显式取消都使传输
   进入 `abort`；中止同步在途操作并阻止陈旧目标消费，避免只凭源端完成就释放 slot 或启动目标计算。

配套修复将 ≤32 页连续 DMA 块按阶数回收复用，并把 DMA 与普通页分配的高水位更新纳入同一短临界区；
任务退出空闲路径开启 SIE，唤醒后重新检查 Ready 任务，使等待 Copy Fence 的 Qwen 能继续运行。
复现与故障背景见 [`P38`](docs/移植-P38-卡内D2D与六卡Host-staged通信复现.md)。

#### 验收条件

服务器整机门禁逐对验证 `6 × 5 = 30` 个有向卡对的 4 字节、65537 字节数据与跨 64 KiB slot 边界；每一对还覆盖非法 GPUVA、只读目标、注册后 Unmap/Free，以及源端、目标端各自 Primary Reset。六张卡各自验证卡内 D2D 重叠拒绝；另验第五个请求 `BUSY`、显式取消、GPUVA fault 后 `abort` 且目标原值不变。

最终 `build-20260929T211038Z.779621.log` 与两次 Trace-on 运行 `run-20260929T211038Z.779621.log`、`run-20260929T211423Z.782309.log` 通过设备 17/17、KMD 11/11、Managed 11/11、SIMT 21/21、`GPU DMA RECYCLE PASS`、`RVOSGPGPU_RUN_PASS devices=6`、Qwen 固定 8 token/challenge 与 Trace 零 dropped/errors/incomplete；RV32/Copy 与 HostFast/Copy 都有真实区间重叠。复现命令为 `RVOSGPGPU_TRACE=1 ./rvosgpgpu.sh sync --build-and-run`，重复运行用 `RVOSGPGPU_TRACE=1 ./rvosgpgpu.sh sync --run`。这证明首版 host-staged 正确性，不是 Peer、RDMA、NCCL 或六卡联合推理性能证明。

### 阶段 4：六卡 Qwen 分片（待实现）

#### 问题分析

现在的 Qwen 图及权重、KV 均固定在 device 0；单卡通过不能证明六卡参与同一请求。简单把完整模型
复制六份也只是数据并行，不是本路线要求的四层一段模型分片。

#### 本阶段目标

把 24 层切成六个局部图，每卡只驻留本段权重、KV、scratch 与 GraphExec，以显式 transport 交接
hidden state，并让最后一张卡把 next token 返回第一张卡。

#### 实施步骤

把 device 0 单图拆成六个局部图，每卡只创建本段权重映射、KV、scratch 与 GraphExec。FP32 hidden 边界为
`896 × 4 = 3584` 字节，五个边界各一次 D2H 和 H2D，因此主路径每 token 有 10 次 DMA；还要单列
Fence/Event、描述符和 next-token 回送。卡 5 的 next token 通过明确 transport 返回卡 0，不能依赖全局变量。

#### 验收条件

出口是固定 prompt 的逐层 hidden 误差、逐 token、KV position 与 EOS 满足显式规则，并证明各卡只驻留
分片而非完整模型。单请求串行通过仅验证分片正确性，不代表流水线或 Collective 已完成。

### 阶段 5：多请求六阶段流水线（待实现）

#### 问题分析

单请求自回归 decode 的 token 顺序不可打破，即使拆成六卡也可能只是串行接力。要形成阶段重叠，
必须同时有多个独立请求，并让它们的 KV、位置、错误和完成状态互不污染。

#### 本阶段目标

建立有界 request slot 与背压，让请求 A 在卡 1 计算时卡 0 可以处理请求 B，同时保留每个请求自身
的 token 顺序与取消边界。

#### 实施步骤

每个 request slot 独立拥有 KV Cache、position、当前 token、hidden staging、Graph 动态参数、scratch、
错误和完成 Event，只共享不可变权重或图模板。有限 in-flight 窗口和逐阶段背压允许请求 A 进入卡 1 后
卡 0 处理请求 B，同时保持单请求 token 的自回归顺序；取消只清理本请求引用，不能 Reset 整卡。

#### 验收条件

出口覆盖 1/2/4/6 个请求，报告 prefill、decode、end-to-end、tokens/s、requests/s、P50/P99、queue/slot
等待与失败数。Trace 必须显示六阶段稳态处理不同 request id；仅 API 提交接近或同一请求跨卡接力不算重叠。

### 阶段 6：`tgpuComm`通信库、Peer/RDMA与收口（待实现）

#### 问题分析

host-staged 只证明经 CPU 内存中转的正确性，不能代表直接 Peer、RDMA 或 NCCL。Collective 还需要
rank 匹配、顺序和故障广播；没有独立门禁时，单一 transport 的通过容易被误写成通信系统完成。

#### 本阶段目标

交付项目自有 `tgpuComm`、Peer transport 与确定性 RDMA 模型，并分别验证数据路径、权限、完成
语义、故障回收和性能；不宣称真实 NCCL ABI 或实机 RNIC。

#### 实施步骤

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
连接状态机与失败设计仍须在本阶段完成，不能因无 RNIC 删除 RDMA。

#### 验收条件

通过 Collective CPU oracle、30 卡对长期压力、Reset/Fault/取消和资源回收矩阵；小消息报告延迟，
大消息报告稳态带宽与协议开销。若共享 CPU/DDR 下无收益，应按 Trace 归因，不降低正确性门禁。

## 4. 关键约束与验收矩阵

queue 决定可运行性，engine timeline 记录局部完成，Stream ticket 表示用户可见 FIFO，三者不能合并为一个
`completed_seqno`。跨卡对象必须携带双端身份和引用；一个请求的 token `n+1` 依赖 token `n` 的 Argmax，
吞吐只能来自独立请求或 microbatch。五条 host-staged 边界是十次 DMA，不能只用 3584 字节除耗时宣称带宽。

| 维度 | 必测组合 | 判定 |
|---|---|---|
| Trace/引擎 | 全阶段、依赖/无依赖 Copy/Compute | 三项为零；区间按预期重叠或串行 |
| 顺序/生命周期 | 乱序完成、Event、Free/Unmap/Reset | ticket 连续退休；旧完成被拒，Reset 等在途写静止后清理 |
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
| [CUDA Runtime 内存复制](https://docs.nvidia.com/cuda/cuda-runtime-api/cuda_runtime_api/group__CUDART__MEMORY.html) / [异步执行](https://docs.nvidia.com/cuda/cuda-programming-guide/02-basics/asynchronous-execution.html) | D2D 不重叠、跨设备显式端点、异步传输使用 pinned host 缓冲区 | host-staged 两次 DMA 不是 `cudaMemcpyPeerAsync` 的 Peer 数据路径 |
| [ROCm HIP 多设备](https://rocm.docs.amd.com/projects/HIP/en/latest/how-to/hip_runtime_api/multi_device.html) / [Host memory](https://rocm.docs.amd.com/projects/HIP/en/docs-7.14.0/how-to/hip_runtime_api/memory_management/host_memory.html) | 按设备区分分配与拷贝端点，使用页锁定 staging | 不宣称 HIP ABI、直接 peer mapping 或 AMD 设备带宽 |
| [AMDGPU driver core](https://docs.kernel.org/gpu/amdgpu/driver-core.html) / [Intel Xe](https://docs.kernel.org/gpu/xe/) | ring、queue、VM、Fence 与 reset 边界 | 不复制固件、真实 GPUVM 或厂商命令编码 |

参考资料只约束接口分层、顺序、生命周期和故障语义。另一路线中的 Linux 异步 launch 只让 launch ioctl
不再同步等待，不等于本路线的 RVOS/QEMU Copy+Compute 双引擎，也不等于 `tgpuComm` 或 RDMA progress。
