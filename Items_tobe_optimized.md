# 六卡并行推理、NCCL-style 通信库与 RDMA 路线

本文把多卡主线收敛为六个阶段：保留已完成的统一 Trace，依次建立设备侧双引擎、可替换 transport、
六卡模型分片和多请求流水线，最后交付项目自有 `tgpuComm`、Peer/RDMA 模型与完整矩阵。`tgpuComm`
借鉴 NCCL 的 communicator、Collective 与 group call 语义，但仍是待实现的项目接口，不声称 NCCL ABI 兼容。

## 1. 目标与当前边界

U00–U58 的 59 个学习与参考程序已实现，验证的是分章合同及参考路径；这不表示本路线的生产阶段 5/6 已完成。多请求六阶段流水、项目自有通信库、Peer 与 RDMA 仍须按下文的独立门禁实现和验收。

当前 [`tgpuqwen.c`](rscvos/os/user/tgpuqwen.c) 在六卡配置下把 24 层 Qwen 分成六段，每卡持有一个
常驻 `GraphExec` 与四层局部权重、KV。阶段 3 的 host-staged transport 负责相邻阶段 hidden state 和
末卡 token 回送，单卡配置仍使用原始完整权重与 219 节点图。六张虚拟卡位于同一 QEMU 进程并共享
宿主 CPU 和 DDR，不等价于六张物理 GPU，也不能预设线性加速。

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
| 4 | 已完成 | 六卡 Qwen 四层分片 | 27 个位置的 24 层 hidden 580608 值与 K/V 165888 值位级一致；固定 token、EOS 通过 |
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
RV32 内部另有可选 Cycle Trace：按 Worker 有界采集 issue、load、stall 和 fault，导出 PC/活跃 lane
及等待聚合；它只用于归因软件模型，不改变跨层时间线或宣称提高 `tok/s`。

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
4. Copy 按 64 KiB 分块异步推进。Qwen 的 Host Fast 在执行前解析动态 GPUVA 与物理范围；
   当前四类有界微小算子可在设备 BH 内执行，重算子及第九个连续小算子仍由专用 worker
   按 prepare/execute/commit 执行，冲突的 Copy 分块等待相应计算；非 Qwen Fast 路径仍同步执行。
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

1. [`gpgpu_umd.c`](rscvos/os/src/gpgpu_umd.c) 的 `memory_copy_d2d_async` 校验同一 Context 的源读、
   目标写、GPUVA 范围及物理别名重叠，并让在途 Copy 持有双端 BO。`GPGPU_CMD_D2D` 进入设备 Copy
   ring；[`gpgpu_vm.c`](tgpgpuos/hw/gpgpu/gpgpu_vm.c) 按描述符 Context 翻译双端地址，先探测，
   再按 64 KiB 分块复制，不经 Runtime CPU `memcpy`。
2. [`gpu_runtime.c`](rscvos/os/lib/gpu_runtime.c) 实现 `capability`、`connect`、`register-window`、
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

### 阶段 4：六卡 Qwen 分片（已完成）

本节保留 2026-10-02 的阶段验收和调优记录作为历史基线；2026-10-08 新增的正式 tutorial 性能入口与当次数据见本节末尾及 [U58 的正式 Qwen 性能运行](manuscripts/part-12-integrated-system/58-integrated-system-workload.md#正式-qwen-性能运行)。不同日期、固件和源码输入的单次样本不能合并为稳定吞吐序列。

#### 问题分析

原始实现把完整权重、24 层 KV 与单个 219 节点图放在 device 0；其他五卡只运行隔离测试，不能证明
六卡参与同一请求。Stage 4 保留单卡路径作为数值基线，并让六卡运行由同一源模型的连续字节范围生成的
实体权重分片。生成脚本核对完整模型的 SHA-256、每段长度与字节内容，分片只在服务器执行空间生成。

#### 本阶段目标

24 层被切成六个四层局部图：卡 0 执行 Embedding 与层 0～3，卡 1～4 各执行接续四层，卡 5 执行
层 20～23 与最终 Norm、LM Head。每卡各自导入权重和 sincos、分配 262144 字节 K 与 V 缓存、
scratch、Stream 和 GraphExec，节点数依次为 37、36、36、36、36、38。六段仍按单请求顺序执行；
每段完成后，下一段才通过完成验证的 host-staged transport 消费 hidden state。

#### 实施步骤

1. [`prepare-qwen-shards.sh`](scripts/prepare-qwen-shards.sh) 先校验完整模型 SHA-256，再按原文件字节范围生成六份实体权重。大小依次为 783136768、238598144、238598144、238598144、238598144、783140352 字节，合计 2520669696 字节；逐段字节与完整模型一致才进入运行。
2. [`tgpuqwen.c`](rscvos/os/user/tgpuqwen.c) 为每卡建立本卡 Context、权重导入、四层 K/V、scratch、owning Stream 和局部 GraphExec。首卡执行 Embedding，末卡执行最终 Norm 与 LM Head，普通图共有 219 个节点；诊断构建增加 24 个逐层快照节点，供 27 个固定回归位置比较。
3. Runtime 用显式源/目标 Context 定位双方 BO，给五个 hidden 边界和末卡返回首卡的 token 建立窗口。Transport 到 `COMPLETE` 后直接 Post 复用窗口元数据，每次仍重验两端代际、BO、GPUVA、权限并临时注册 Host 引用；显式 RegisterWindow 可更换范围。Graph 后仍显式同步本卡 Stream，transport 完成字节数是消费下一卡输入的条件，任一段失败即停止后续 token。每个完整 token 有五次 3584 字节 hidden 交接和一次 4 字节 token 交接，分别触发 10 与 2 次 D2H/H2D；transport 有效载荷为 17924 字节，两端 DMA 数据传输量为 35848 字节。
4. 固定回归执行 20 次 prefill 与 7 次 decode 步，开放 challenge 执行 29 次 prefill 与 41 次 decode 步，共 97 步。六卡传输为 `97 × 6 = 582` 次操作、`97 × (5 × 3584 + 4) = 1738628` 字节载荷；两端 DMA 的数据字节合计 3477256。位置写入、输入上传、输出读回、Fence 与控制提交另行计数，不能把这组载荷当作总 PCI 流量。
5. 结束时先中止仍在途的 transport，再逐卡切换到 Stream 所属设备并等待完成，随后销毁 GraphExec、Stream 与本应用分配。任何中止、等待或释放失败都报告卡号和操作；等待失败时不继续释放可能仍被使用的资源，`QWEN USER PASS` 只在 `QWEN CLEANUP PASS` 后输出。这里的清理标记只覆盖 Qwen 应用拥有的资源，不表示 Primary Context 销毁或进程退出已经完成。

这条生命周期借鉴 [CUDA Runtime 同步行为](https://docs.nvidia.com/cuda/cuda-runtime-api/api-sync-behavior.html) 对异步操作完成点的区分、[HIP Stream 管理](https://rocm.docs.amd.com/projects/HIP/en/latest/reference/hip_runtime_api/modules/stream_management.html) 的设备归属，以及 [Linux DMA API](https://docs.kernel.org/core-api/dma-api-howto.html) 与 [Intel Xe execution queue](https://docs.kernel.org/gpu/xe/xe_exec_queue.html) 对在途访问和队列资源寿命的约束。这里实际执行仍是 RVOS Runtime、KMD 和 QEMU 软件设备，不实现这些厂商的物理执行单元或命令协议。

#### 验收条件

单卡与六卡分别运行相同固定 prompt，八个生成 token 与 42 个 token 的 challenge EOS 完全一致。
诊断构建在 Graph 内用 `MEMCPY_DEV` 保存每层 residual，图总节点数为 243；它对固定回归的 27 个位置、
24 层、每层 896 个 FP32 值逐位比较，得到 `QWEN_HIDDEN_EXACT_PASS ... comparisons=580608`。同一批位置还检查每层当前槽的 K/V 共 256 个 FP32 值，得到 165888 次位比较，并拒绝 NaN/Inf、缺行、重复行和截断行；最后一层当前槽又与实时 scratch K/V 对照。`run-rvosgpgpu.sh` 还核对 42 个真实生成 token 的末尾 EOS、97 个完整步骤、Runtime transport 状态标记、传输操作与字节计数，以及清理标记。

以下命令按注释切换执行位置，运行标签应选未用过的值，才能保留两份独立串口日志。诊断构建先把逐层快照编进用户 ELF；单卡和六卡均运行完整整机门禁，比较时仍使用同一诊断固件配置。

```bash
# 本地源码树：同步并在服务器构建、分别运行
RVOSGPGPU_QWEN_DIAGNOSTIC=1 ./rvosgpgpu.sh sync --build
RVOSGPGPU_QWEN_DIAGNOSTIC=1 RVOSGPGPU_DEVICE_COUNT=1 RVOSGPGPU_RUN_LABEL=stage4-repro-one ./rvosgpgpu.sh sync --run
RVOSGPGPU_QWEN_DIAGNOSTIC=1 RVOSGPGPU_DEVICE_COUNT=6 RVOSGPGPU_RUN_LABEL=stage4-repro-six ./rvosgpgpu.sh sync --run

# 服务器执行树：比较两份保留的串口日志
./scripts/compare-qwen-hidden.sh logs/qwen-nihao-stage4-repro-one.serial.log logs/qwen-nihao-stage4-repro-six.serial.log
./scripts/compare-qwen-hidden.sh --kv logs/qwen-nihao-stage4-repro-one.serial.log logs/qwen-nihao-stage4-repro-six.serial.log

# 返回本地源码树：恢复无快照的普通固件
RVOSGPGPU_QWEN_DIAGNOSTIC=0 ./rvosgpgpu.sh sync --build
```

比较器分别检查 648 行 hidden 和 648 行 K/V 的位置、层号、长度、有限值与位表示，才输出两个 `EXACT_PASS`。诊断图每 token 为 243 节点，不能拿它的墙钟作为普通图吞吐样本。恢复普通构建后，可分别用 `RVOSGPGPU_DEVICE_COUNT=1` 与 `6` 运行 Trace-off 门禁，再用 `RVOSGPGPU_TRACE=1 RVOSGPGPU_DEVICE_COUNT=6` 验证 Trace 完整性与两项重叠；这些运行需另设唯一标签并保留各自日志。
诊断运行不用于吞吐报告。2026-10-02 验证的代码快照生成号为 `1f8ffc709c75b92dd36b00e49bf57dd8636bc2b6e894ff69aebf7b7c6faca229`；诊断构建 `build-20261001T180910Z.518005.log` 通过设备 17/17、KMD 11/11、Managed 11/11、SIMT 21/21。诊断运行 `run-stage4-final-diag1-20261002a.log` 与 `run-stage4-final-diag6-20261002a.log` 在同一固件配置下通过 hidden 580608 值和 K/V 165888 值完整、有限且位级一致。两次都生成固定八个 token 与相同的 challenge 42-token 向量，末项为 EOS `151645`；六卡还确认六个实体分片、各卡 262144/262144 字节 K/V、582 次 transport、1738628 字节载荷和清理成功标记。

同快照普通构建 `build-stage4-final-normal-20261002a.log` 通过四组完整 qtest。Trace-off 的 `run-stage4-final-normal1-20261002a.log` 与 `run-stage4-final-normal6-20261002a.log`、六卡 Trace-on 的 `run-stage4-final-trace6-20261002a.log` 全部通过 `RVOSGPGPU_RUN_PASS`；后者导出 90787 条记录，dropped/errors/incomplete 均为零，RV32/Copy 与 HostFast/Copy 的严格重叠各有一对。普通模式每卡配置 8 个 Host Fast threads、8 个 Warp workers、8 个 resident Warp slots、global memory latency 32 cycles，challenge prompt 为 29 token、生成 42 token、纯 decode 计 41 token；本轮 Trace-off 的单卡与六卡 decode 分别为 15.119 与 12.777 token/s。它们只是各一次样本，不代表稳定吞吐或加速结论；此前 `run-20261001T170240Z.483967.log` 和 `run-20261001T164349Z.474872.log` 的 15.169/12.892 token/s 仍仅为历史样本。六卡单请求当前按阶段串行且显式交接，阶段 5 的多请求流水、Collective 与 Peer/RDMA 仍待实现。

2026-10-02 历史基线来自 generation `9e3593f857a9aa9d2028230910f26a4fc5a6e768a9006fadd562ab9e373e06db`、普通固件 SHA256 `11f5af20e70991c1b8e48819ff411302af295ce477e0bed8f6fb01327c47de9b`。`build-20261002T044648Z.149492.log` 通过设备 17/17、KMD 11/11、Managed 11/11、SIMT 21/21；三轮六卡 challenge 纯 decode 为 12.758、12.804、12.725 tok/s，中位数 **12.758 tok/s**，范围 12.725–12.804 tok/s。三轮单卡参照为 15.157、15.171、15.069 tok/s。日志、原始微秒、prefill/decode/e2e 分母与内存见 [P39](docs/移植-P39-六卡Qwen分片与端到端推理复现.md)；这些旧记录不作为本次窗口复用修改后的稳定吞吐。

本次窗口复用的最终固件 `build-20261002T090233Z.261964.log` 通过同样四组构建门禁，六轮普通模式整机运行也全部通过。六卡 challenge decode 为 12.571、12.867、12.884 tok/s，中位数 **12.867 tok/s**、范围 **12.571–12.884 tok/s**；单卡参照为 14.853、15.088、15.183 tok/s，中位数 15.088 tok/s。与旧六卡范围 12.725–12.804 重叠，因此这次元数据复用没有可确认的稳定吞吐提升，不能把单轮高点当作新速度。最终普通固件 SHA256 为 `d5e1426b4f6f86964b2523de5a961a39dd5fbbdb2b94e0aaeaa352a35734ca15`，QEMU SHA256 为 `2b7e1e42abec9519551126bd52474a9813d28590b7ad53310a86afcc1af932a9`；同固件六卡 Trace-on 的 96492 条记录 dropped/errors/incomplete 均零，两类严格 overlap 均通过。完整原始微秒、RSS/swap、generation 与日志见 [P39](docs/移植-P39-六卡Qwen分片与端到端推理复现.md)。最终源码的诊断固件在单/六卡完整运行后，跨日志比较 hidden 580608 个值和 KV 165888 个值均逐位一致；诊断图为 243 节点，其速度不混入普通图吞吐。

2026-10-02 有界微小 HostFast inline 的普通固件 `build-20261002T104857Z.332483.log` 与诊断后恢复构建 `build-20261002T113447Z.361514.log` 均通过 Device 17/17、KMD 11/11、Managed 11/11、SIMT 21/21 和 RVOS。六卡三轮 challenge 纯 decode 为 13.367、13.250、13.310 tok/s，中位数 **13.310 tok/s**、范围 **13.250–13.367**；单卡三轮 15.758、15.716、15.791，中位数 **15.758 tok/s**。相对窗口复用中间基线的三轮观测范围不重叠，但仅说明本 QEMU 软件设备、同宿主/模型配置下的提升；不代表物理 GPU 或六卡流水。每轮仍有 219 节点/token、六卡 582 次 transport/1,738,628 B 载荷，每卡 Graph 后显式 Stream 同步未变。最终源码 generation `5f3b9d73272919cfe3db6309df29f7711b8f44587d8f09d523bf0037b8473646`，测量时普通固件 SHA256 `d5e1426b4f6f86964b2523de5a961a39dd5fbbdb2b94e0aaeaa352a35734ca15`、QEMU SHA256 `ccc270765b2589f8e2ec1c2c7d84b850f9c2e2f78166bfc54f6339ca3ec07ffc`。Trace-on `run-20261002T111011Z.346311.log` 的 96498 条记录 dropped/errors/incomplete 均零，两种 overlap 通过；纯 decode 的 5002 个微小算子 Engine 区间每步由 3214.199 降到 328.193 μs。诊断 `run-20261002T112101Z.352902.log` 与 `run-20261002T112729Z.356916.log` 跨单/六卡比较 hidden 580608、KV 165888 个值逐位一致；恢复普通固件后，诊断图速度不混入上述吞吐。完整原始微秒、RSS/swap 和六轮日志见 [P39](docs/移植-P39-六卡Qwen分片与端到端推理复现.md)。

#### 2026-10-08 正式 tutorial 性能入口（单次观测）

正式 Qwen2-0.5B 的独立性能入口、四组单次 tok/s、完整配置和服务器证据集中见 [U58：正式 Qwen 性能运行](manuscripts/part-12-integrated-system/58-integrated-system-workload.md#正式-qwen-性能运行)。本轮测量固定非诊断及 Trace OFF；它不替代 U57/U58 的诊断正确性与 Trace 验收，也不代表物理 GPU 或稳定吞吐。单请求六卡仍顺序接力，阶段 5 的多请求流水与阶段 6 的通信库、Peer/RDMA 均待实现。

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
| 数值/分片 | 单卡/六卡、逐层/token/EOS | hidden 580608 值与当前槽 K/V 165888 值位级一致；六卡只驻留局部权重与四层 KV |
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
