# GPU高性能算子库与执行基础路线

本文把单卡执行基础和项目原生 `tgpu-ops` 高性能算子库收敛为十个待实施阶段。设计跟进 CUTLASS 3.x/4.x
的分层组合方法，并借鉴 FlagOS 项目 FlagGems 的后端中立注册、模板生成与热点手调思路；`tgpu-ops`
不直接依赖 CUDA、CuTe、Triton、PyTorch 或 ATen，也不声称兼容它们的 ABI、源码或性能。

## 1. 当前事实与完成边界

[`linux-gpgpu-driver/kernels/Makefile`](linux-gpgpu-driver/kernels/Makefile) 当前列出 20 个 RV32 C++ kernel，
其中 `fmadd`、`shuffle`、`divergence`、`vexp` 等承担 ISA/执行语义测试，不能全算作 Qwen 热算子。
`rmsnorm` 仍有 896 专用循环，`pv_decode` 对非 32 倍 head dimension 会漏尾，`argmax` 每级归约仍写 debug；
这些是基线缺口，不是已经具备高性能库的证据。`tgpu-ops`、新模板、manifest 和 autotune 目前都未实现。

[`gpgpu_core.c`](tgpgpuos/hw/gpgpu/gpgpu_core.c) 已有 resident warp、异步 load completion 和寄存器
scoreboard，可在等待时切换 warp；但没有真正的 Block shared memory/barrier、多 warp Block 所有权、
cache line/coalescing、带宽与冲突模型、设备 stack/spill 或 Dot/MMA。前三阶段必须补齐这八类基础，
Linux launch 当前同步等待的问题也必须在阶段 3 改成真正的异步队列。

当前 [`tgpuqwen.c`](rscvos/os/user/tgpuqwen.c) 同时有单卡完整模型路径和六卡四层分片路径；六卡各自持有局部权重、KV 与 Graph，并经 host-staged transport 交接 hidden state，算子执行仍主要走 Host Fast。单独优化 RV32 不会自动提高当前 Qwen `tok/s`；生产级 `tgpu-ops`、Dot/MMA、cache/coalescing、autotune 和异步 launch 仍是下文待实施阶段。统一 Trace 继续由 [`gpgpu_trace.c`](tgpgpuos/hw/gpgpu/gpgpu_trace.c)
和 [`export-gpgpu-trace.py`](scripts/export-gpgpu-trace.py) 提供；只有 `dropped/errors/incomplete` 全零的样本进入结论。
RV32 算子瓶颈可另开 `RVOSGPGPU_CYCLE_TRACE=1`，按设备、dispatch 或 Worker 限定采集；
`gpgpu-cycle-summary.json` 汇总每个 Kernel/PC 的发射、活跃 lane、load latency 与等待区间。
这些是软件模型 cycle，不是 Host Fast 或真实 GPU 的硬件计数，且 `cycle_dropped` 也必须为零。

## 2. 十阶段总表

| 阶段 | 状态 | 核心交付 | 阶段出口 |
|---:|---|---|---|
| 1 | 待实施 | Thread Block、shared、barrier、stack/spill | 多 warp Block 与 ABI 生命周期通过 |
| 2 | 待实施 | cache line/coalescing、cache、带宽、bank/partition 冲突 | 事务、等待和失效结果可预测 |
| 3 | 待实施 | Dot/MMA/Copy Atom 与 Linux 异步 launch | Atom 回退一致，提交非阻塞可等待 |
| 4 | 待实施 | `tgpu-ops` 分层、registry、契约与基线 | manifest 分派与 CPU oracle 通过 |
| 5 | 待实施 | Pointwise/Reduction 模板与融合 epilogue | 通用/热点变体可回退且流量可解释 |
| 6 | 待实施 | GEMV/LM-head 特化 | Dot/标量选择正确，tie 规则稳定 |
| 7 | 待实施 | Host Fast 与有限 autotune | 选择可复现、缓存可失效、无热路径搜索 |
| 8 | 待实施 | Decode Attention | online/block softmax 逐 token 正确 |
| 9 | 待实施 | Tiled Copy/MMA GEMM | 真实 prefill/microbatch 获得受控变体 |
| 10 | 待实施 | suite、Fault、Trace 与端到端收口 | 现有 20 项及新增 manifest 变体可复现 |

阶段 1～3 是所有高性能 kernel 的硬前置，阶段 4 建立唯一分层和分派入口，阶段 5～9 在证据下优化热点。
阶段 10 不扩大容差、不关闭 Trace，也不以 Host Fast 的结果代替 RV32 backend 验收。

## 3. 前三阶段：执行基础

### 阶段 1：Thread Block、共享存储与设备 ABI（待实施）

在 [`gpgpu.h`](tgpgpuos/hw/gpgpu/gpgpu.h) 与 [`gpgpu_core.c`](tgpgpuos/hw/gpgpu/gpgpu_core.c)
建立 Block context，统一拥有 block id、warp 集合、shared allocation、barrier 槽、fault 和回收。shared 是
Block 生命周期内真实独立的地址空间，跨 worker warp 也共享同一实例；首版要求整个 Block 可同时驻留，
资源不足拒绝准入，不允许部分驻留后死等 barrier。

Barrier 以 `block_id/slot/generation` 标识，按有效线程与 tail mask 计算到达集合。分歧、提前退出、Fault、
取消和 Reset 都将等待者推进到 terminal error，回收后迟到完成不能复活旧代。launch ABI 必须区分现有
Host Fast magic 与显式 shared bytes，Runtime、KMD、wire command、QEMU 同步校验版本和保留位。

设备 ABI 增加 private/local memory、每线程 stack 以及 spill/fill，定义对齐、上限、权限、调用约定与 Fault。
`audit-kernel.sh` 区分 legacy 无栈 blob 和 new ABI：后者允许受约束 `sp`，但继续检查入口、重定位、符号、
栈上限和越界。出口覆盖多 warp/Block、shared 可见性、barrier 重用、tail、stack/spill 与 Reset 回收。

### 阶段 2：访存事务、Cache 与争用模型（待实施）

warp load/store 收集活跃 lane 的地址、宽度和 mask，再按可配置 cache line 合并事务；计数 lane request、
transaction、requested/transferred bytes、hit/miss、queue wait 与 stall。数据 cache 明确容量、关联度、
替换、写策略和延迟；这些是确定性模型参数，不复制厂商硬件常数。

global transaction 进入有容量和每周期额度的带宽队列，再映射到 memory partition；shared 按 bank 映射并
计算同周期 bank conflict，广播规则显式化。设备级 memory timeline 按 model cycle、dispatch/warp 身份和
稳定次序裁决，避免宿主 worker 到达顺序改变命中或逐出；DMA、map/unmap、写入可执行对象与 Reset 都有
cache 失效规则，旧 generation 响应不能填充 cache、写回 VRAM 或唤醒新工作。

出口用连续、广播、跨 line、stride、随机、冷热 cache、同/异 bank 和 partition 的合成 kernel 验证，
要求事务和 stall 可手算且重复运行一致；队列饱和必须表现为背压，不能表现为无限带宽。

### 阶段 3：Dot/MMA/Copy Atom 与 Linux 异步提交（待实施）

把 Dot、MMA 和 Copy 定义为 `tgpu-ops` 最小 Atom 能力，每个 Atom 声明 dtype、tile/fragment 布局、lane
映射、mask/tail、资源、scoreboard 依赖、模型 latency 与 fallback。Dot/MMA 可落到自定义 opcode/intrinsic，
Copy 可落到现有同步访存；任何不支持组合必须显式退回标量或普通 copy。软件 MMA opcode 不是 Tensor Core，
也不冒充 AMD Matrix Core 或 Intel XMX；三类 Atom 的契约先于后续 Tiled/Collective 组合。

把 [`gpgpu_drv.c`](linux-gpgpu-driver/gpgpu_drv.c) 的同步 launch ioctl 改为有界提交队列。提交持有
`file/context/queue/generation/submit_id` 和所引用对象，返回可 query/wait 的 Fence/Event；队列满稳定背压，
close/cancel/reset 进入终态并唤醒等待者，迟到工作核对 generation 后才能写回。保留同步 wrapper，验收必须
证明 ioctl 先返回、多任务独立完成且无泄漏；这不等于 RVOS/QEMU 双引擎或当前 Qwen 已切换 RV32。

## 4. 后七阶段：`tgpu-ops` 算子落地

### 阶段 4：`tgpu-ops` 分层、registry、契约与基线（待实施）

1. 建立 `Atom(Dot/MMA/Copy) → Tiled Copy/MMA → Collective mainloop/epilogue → Kernel → Device adapter`
   分层，明确 Collective 只表示 Thread Block 内协作，不表示 NCCL-style 跨卡 Collective。
2. 扩展现有 `gpgpu_kernels` registry 作为唯一注册入口，不另建平行表；将当前 Makefile 的 20 项
   作为基线，使新增实现、生成变体和 Host Fast adapter 都进入同一 manifest。
3. 让 manifest 按 op、shape、layout、dtype、backend、capability 分派，同时携带 alignment、tail、
   shared、register、stack 与 fallback 约束，供选择变体时核对。
4. 对资源或能力不足的组合，从 manifest 选择已验证的低阶实现，并将这一回退纳入分派契约。
5. 为 GEMV、GEMM、Attention、RMSNorm、Softmax、SwiGLU、LM-head 建立首批契约，记录参数、别名、
   NaN/Inf、tie、CPU oracle 和固定条件性能基线。

### 阶段 5：Pointwise/Reduction 模板与融合 epilogue（待实施）

1. 借鉴 FlagGems 的后端中立注册、通用 pointwise 模板/生成与热点手调思路，将实现落在本项目
   RV32/Host Fast 代码中，并让模板复用 broadcast、layout、tail 和 reduction 组件。
2. 将 bias、residual、activation、SwiGLU 组合进 epilogue；对每个融合报告中间流量及
   shared/register/stack、occupancy 代价，不支持或超资源时回退非融合路径。
3. 修复 `pv_decode` 的尾部处理，覆盖非完整 tile；清理 `argmax` 生产路径的分级 debug 写回，
   同时保留最大值相同时取最小下标的规则。
4. 将 896 专用 RMSNorm/Softmax 与通用形状分开注册，让专用路径与通用路径均可被选择。
5. 对所有 shuffle 控制流继续进行 collective audit，并保留 ISA 测试 kernel 的测试职责，
   避免算子重构移除原有语义测试。

### 阶段 6：GEMV/LM-head 特化（待实施）

1. 为 decode `M=1` 注册 GEMV 与 LM-head 变体，让相邻 lane 处理相邻输出，并依据阶段 2 的
   访存事务结果选择 tile。
2. 由 registry 按 shape、alignment、capability 选择 Dot Atom 或标量 mainloop，再组合
   bias epilogue，使选择与资源能力相符。
3. 覆盖 hidden/intermediate/vocab、非 tile 倍数和 bias/no-bias 组合，核对各变体结果。
4. 评估 GEMV+Argmax 融合时与未融合结果比较，保持最大值相同时取最小词表下标的 tie 规则，
   并保留可诊断的 logits 回退。

### 阶段 7：Host Fast 与有限 autotune（待实施）

1. 复用 [`gpgpu_fast.c`](tgpgpuos/hw/gpgpu/gpgpu_fast.c) 中的 AVX2、标量尾部、worker pool
   和融合实现，通过 manifest 为 Host Fast 提供有限候选集。
2. 对 autotune 候选先跑 correctness 筛选，再按固定次数测量；只在正确候选中选择 variant。
3. 让 cache key 包含 shape、layout、dtype、backend、capability、code ABI 和 config，记录
   所选 variant、测量条件及 fallback，任一版本变化时使缓存失效。
4. 禁止热路径无限搜索或跨机器套用结果；Qwen `tok/s` 仅在固定宿主配置和完整上下文下报告。

### 阶段 8：Decode Attention（待实施）

1. 围绕 QK、Softmax、PV 比较 block/online softmax 与受控融合，明确 scores 是保留、分块
   还是完全消除，并记录求和顺序、中间字节及调试回退。
2. 按 sequence、head、head-dimension 做逐 token CPU 对照，逐项核对 decode Attention 结果。
3. 将交付限定为本项目 decode Attention 变体，不称作完整 FlashAttention，也不将单 token
   结果外推到 prefill。

### 阶段 9：Tiled Copy/MMA GEMM（待实施）

1. 在真实 prefill/microbatch 形状下组合 Tiled Copy、shared layout、Block barrier、
   多 stage mainloop、Dot/MMA Atom 与 fused epilogue。
2. 异步 copy 能力不存在时使用同步 Copy Atom 和显式 barrier，不将同步实现仅改名为 async。
3. 让 selector 按 M/N/K、layout、alignment、tail、shared/register/stack 在 GEMV、朴素 GEMM、
   tiled 标量、tiled MMA 间分派，并在资源不足时明确 fallback。
4. 将候选纳入 manifest 和有限 autotune 后，再把通过选择的变体设为默认。

### 阶段 10：suite、精度、Trace 与端到端收口（待实施）

1. 让 suite 覆盖现有 20 个 kernel 及所有新增 manifest 变体，以 FP32 CPU oracle 对照 RV32
   与 Host Fast，核对两条 backend 的结果。
2. 将近似指数、累加顺序、Atom 和融合误差设为可关闭实验，分别记录其精度影响。
3. 使 Trace 能追溯 registry variant、tile、epilogue、tune key、fallback、资源与流量，
   并以这些记录关联运行结果。
4. 最终覆盖 prefill/decode、固定 prompt token/EOS、Fault/Reset、Linux async 与重复性能矩阵；
   六卡组合可作为附加测试，但不能替代本路线门禁。

## 5. 统一验收矩阵

| 维度 | 必测组合 | 通过判定 |
|---|---|---|
| Block/ABI | 多 warp、tail、shared/barrier、stack/spill | 所有权正确，Fault/Reset 最终回收 |
| memory | line/coalescing、cache、bank/partition、饱和 | transaction、bytes、stall 可重复 |
| Atom | Dot/MMA/Copy、dtype/tile/tail/fallback | 结果符合 oracle，资源和依赖正确 |
| Linux async | 多在途、query/wait、close/reset、满队列 | 非阻塞提交，无误唤醒和晚写回 |
| Registry/dispatch | op/shape/layout/dtype/backend/capability | 唯一命中或可靠 fallback，理由可追溯 |
| 模板/融合 | pointwise/reduction、四类 epilogue | 数值一致，流量与资源有对照 |
| GEMV/GEMM | `M=1`/`M>1`、tail、bias、资源不足 | 选择正确，同后端收益有证据 |
| Attention | 多 sequence/head/dim、scores 策略 | 逐 token 正确，中间流量可解释 |
| Autotune | 冷/热 cache、ABI/config 变化 | 候选有限，错误候选淘汰，版本失效 |
| Suite/Qwen | 20 项+manifest、prefill/decode/token/EOS | Trace 三项为零，结果和性能可复现 |

每份结果记录 worktree、宿主 CPU、QEMU 参数、backend、shape、seed、warm-up/重复次数、worker、Block、
cache/shared/Atom 配置及 tune key。RV32 model cycle 与宿主 wall time分开报告；Fault、fallback 或 Trace
不完整样本只作诊断，性能数字必须注明是本次分布、历史高值还是失败样本。

## 6. 官方参考与采用边界

| 官方资料 | 采用内容 | 不复制内容 |
|---|---|---|
| [CUTLASS Overview](https://docs.nvidia.com/cutlass/latest/overview.html) / [CUTLASS 3.x Design](https://docs.nvidia.com/cutlass/latest/media/docs/cpp/cutlass_3x_design.html) | Atom→Tiled→Collective→Kernel→Device 分层、mainloop/epilogue 和资源化分派 | 不依赖 CUDA/CuTe，不复制 Tensor Core 指令、SM 参数或模板源码 |
| [FlagGems（FlagOS）](https://github.com/flagos-ai/FlagGems) | 后端中立 operator registry、通用生成与热点手调思路 | 不依赖 Triton/PyTorch/ATen，不声称算子覆盖或性能等价 |
| [CUDA Best Practices](https://docs.nvidia.com/cuda/cuda-c-best-practices-guide/) / [PTX ISA](https://docs.nvidia.com/cuda/parallel-thread-execution/) | coalescing、shared、barrier、local memory 和矩阵指令契约 | 不复制 compute capability、cache/bank 常数或吞吐 |
| [AMD HIP Performance Guidelines](https://rocm.docs.amd.com/projects/HIP/en/latest/how-to/performance_guidelines.html) | 访问模式、LDS、归约与工作粒度 | 不复制 wavefront/CU/LDS 参数或 Matrix Core 语义 |
| [Linux dma-fence](https://docs.kernel.org/driver-api/dma-buf.html) / [Intel Xe](https://docs.kernel.org/gpu/xe/) | Fence、exec queue、事件、reset 生命周期 | 不搬入 DRM、Xe EU/XMX、固件或真实 GPUVM ABI |

这些资料只约束设计分层、契约和验证方法。本项目仍以 RV32 软件 warp、确定性 model cycle、QEMU 内存、
自定义 opcode 和现有 Host Fast 为准；CUTLASS 的 Block Collective 与跨卡通信 Collective 是两个概念。
