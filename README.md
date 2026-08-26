# QemuCamp RV64OS GPGPU

本项目在 QEMU `quard-star` RISC-V 64 位虚拟平台上，从设备模型、PCIe/MMIO
协议、timeros 原生内核驱动、RV32 SIMT 算子到 Qwen2-0.5B 推理，构建了一条
可编译、可测试、可观测的 GPGPU 全栈路径。

项目保留并继续发展自研的 **timeros**。Linux 目录只承担协议、算子和数值参考
作用；最终交付路径是在 OpenSBI 启动的 timeros 中，由原生 KMD 驱动 GPGPU，
完成模型加载和推理，不依赖 Linux 内核驱动。

## 1. 系统架构

```text
QEMU 10.2.50 / quard-star
├── RV64 CPU + 1 GiB DRAM + 32 MiB Flash
├── gpex PCIe host bridge
│   └── GPGPU PCI device (vendor 1234, device 1337)
│       ├── BAR0：控制寄存器和传统命令接口
│       ├── BAR2：4 GiB 稀疏 VRAM
│       ├── BAR4：command ring doorbell（fence/IRQ/计数器位于BAR0）
│       ├── 两级GPU页表 + 16项context-tagged TLB + range invalidate
│       ├── RV32I/M/F SIMT 解释器
│       └── FP32 host fast-kernel 等价执行后端
└── PLIC IRQ 15
    │
    ▼
OpenSBI 1.2 → timeros
              ├── PCI ECAM 枚举、BAR 探测与映射
              ├── VRAM 双 arena 分配器与 DMA
              ├── 64 项 command ring、seqno fence、超时与 reset
              ├── context 0系统页表与context 1..8 GPUVA区间空间
              ├── reservation/BO/VMA + 异步原子VM_BIND
              ├── Blocked/IRQ wake GPU 等待路径
              ├── RV32 基础算子与 Qwen 融合算子
              └── Qwen2-0.5B FP32 推理与逐 token argmax
```

启动链为 `lowlevel_fw → OpenSBI 1.2 → timeros`。QEMU 设备和 timeros 通过
根目录共享 ABI 定义保持寄存器、描述符、opcode、fast-kernel ID 和状态码一致。

## 2. 项目目录结构

```text
QemuCamp_RV64OS_GPGPU/
├── README.md                       # 项目总览、目录索引和快速复现入口
├── .gitignore                      # 忽略本地docs、编辑器配置、日志、模型和编译产物
├── rvosgpgpu.sh                    # deps/build/run/all 统一入口
├── build-rvosgpgpu.sh              # 构建 QEMU、固件、timeros 并运行门禁测试
├── run-rvosgpgpu.sh                # 启动完整模型，校验输出、吞吐和内存
├── install-deps-ubuntu24.sh         # Ubuntu 24.04 / WSL 依赖安装
│
├── shared/
│   └── gpgpu_abi.h                 # QEMU设备与timeros KMD的唯一wire ABI真源
│
├── camp-rvosgpgpu/                 # QEMU 10.2.50 与 GPGPU 设备模型
│   ├── hw/riscv/quard_star.c        # quard-star 机器、地址空间和 PCIe 接线
│   ├── include/hw/riscv/
│   │   └── quard_star.h             # quard-star 机器状态和内存布局
│   ├── hw/gpgpu/
│   │   ├── gpgpu.c                  # PCI/BAR、ring、DMA、IRQ、fence、reset
│   │   ├── gpgpu.h                  # 设备内部结构和寄存器接口
│   │   ├── gpgpu_core.c             # RV32 SIMT 解释器和线程束执行
│   │   ├── gpgpu_core.h             # 核心执行数据结构
│   │   ├── gpgpu_vm.c               # 两级page walk、TLB、权限和fault
│   │   ├── gpgpu_fast.c             # Qwen FP32 融合 fast-kernel 后端
│   │   ├── Kconfig                  # 设备配置项
│   │   └── meson.build              # QEMU 构建接入
│   ├── tests/qtest/
│   │   └── gpgpu-test.c             # 设备协议、异常和性能计数器 QTests
│   └── Makefile.rvosgpgpu           # 本项目 QEMU 构建入口
│
├── quard-star/                      # 固件、timeros、原生 KMD 与模型运行时
│   ├── boot/                        # lowlevel_fw 启动代码
│   ├── opensbi-1.2/                 # RISC-V SBI 固件
│   ├── trusted_domain/              # Flash 镜像组成部分
│   ├── dts/                         # quard-star 设备树
│   ├── build.sh                     # 固件与 timeros 镜像构建
│   └── os/
│       ├── include/timeros/
│       │   ├── gpgpu_abi.h          # 构建时校验/转接共享 ABI
│       │   ├── gpgpu.h              # timeros GPGPU KMD 接口
│       │   ├── gpgpu_uapi.h         # context/memory/stream/event 用户 ABI
│       │   ├── gpuva.h               # GPUVA区间treap、VMA与split/merge接口
│       │   ├── gpu_runtime.h        # timeros UMD 公开 API
│       │   ├── spinlock.h            # IRQ-save KMD锁
│       │   ├── pci.h / plic.h       # PCI ECAM 与 PLIC 接口
│       │   ├── vram.h               # VRAM 分配和地址管理
│       │   ├── weights.h / qwen.h   # 权重格式与 Qwen 运行时接口
│       │   └── task.h                # 任务状态和阻塞/唤醒语义
│       ├── src/
│       │   ├── pci_ecam.c            # ECAM 配置空间访问
│       │   ├── pci_enumerate.c       # 设备发现、BAR 分配、Bus Master 使能
│       │   ├── gpu_vm.c              # Sv39下ECAM/PLIC/BAR的CPU MMIO映射
│       │   ├── gpgpu_runtime.c       # ring、fence、DMA、IRQ、reset
│       │   ├── gpgpu_umd.c           # UAPI对象、所有权校验和UMD syscall
│       │   ├── gpuva.c                # hole/fixed reserve、map/unmap/protect
│       │   ├── spinlock.c             # acquire/release锁与SIE保存恢复
│       │   ├── gpu_kernels.c         # kernel 镜像注册与命令封装
│       │   ├── gpu_selftest.c        # KMD/ABI/故障恢复自检
│       │   ├── vram.c                # 双 arena VRAM 分配器
│       │   ├── weights.c             # Qwen 权重装载
│       │   ├── qwen.c                # 24 层 Qwen2-0.5B 推理主流程
│       │   ├── task.c / trap.c       # 调度器、陷阱与 IRQ 唤醒
│       │   └── test*.c               # 内核与设备回归测试
│       ├── gpu-kernels/              # RV32 SIMT 基础算子源码
│       ├── lib/gpu_runtime.c          # tgpu* 用户态Runtime实现
│       └── user/
│           ├── gpuumd.c               # UMD端到端vec-add回归
│           └── gpuwait.c              # 用户态等待/唤醒验证程序
│
├── linux-gpgpu-reference/           # Linux 协议、算子和数值参考实现
│   ├── gpgpu_drv.c                  # Linux 参考 KMD
│   ├── lib/
│   │   ├── libgpgpu.c               # 用户态 runtime
│   │   └── src/
│   │       ├── transformer.c         # Transformer/Qwen 参考执行
│   │       ├── weight_loader.c       # 权重加载参考
│   │       ├── buddy.c               # buddy 分配器实验参考
│   │       └── slab_cache.c          # slab cache 实验参考
│   ├── kernels/                     # Linux 侧 RV32 算子参考
│   ├── tests/                       # 协议与算子测试
│   └── tools/                       # 辅助生成和验证工具
│
├── model-assets/                    # 本地模型与 tokenizer 资产
│   ├── SHA256SUMS                   # 不可变模型资产校验
│   └── README.md                    # 模型准备说明
│
└── docs/                            # P00～P22 设计、移植、验证与复现文档
```

## 3. 已实现功能

### 3.1 quard-star 与 PCIe 平台

- 将原始 quard-star 机器迁移到 QEMU 10.2.50。
- 提供 1 GiB guest DRAM、32 MiB Flash 和 OpenSBI/timeros 启动链。
- 接入 gpex PCIe host bridge，支持 ECAM、MMIO32、MMIO64 和 PCI INTx。
- GPGPU 设备固定为 PCI ID `1234:1337`，中断接入 PLIC IRQ 15。
- timeros 原生完成 PCI 枚举、BAR size probe、地址分配、Command/Memory/
  Bus Master 使能，不依赖硬编码的 host 虚拟地址。

### 3.2 GPGPU 设备模型

- **BAR0 1 MiB**：控制寄存器、同步命令和兼容路径。
- **BAR2 4 GiB**：稀疏 VRAM 地址空间；只在实际访问时提交 host 页面。
- **BAR4 64 KiB**：只承载command ring doorbell；ring/fence/IRQ/RAS/性能和GPU VM寄存器均位于BAR0。
- command descriptor 固定为 64 字节；设备使用 acquire/release 顺序消费
  producer/consumer index，支持同步和异步提交。
- 支持最大 16 MiB 单次 DMA、seqno fence、完成状态和错误状态回传。
- 支持 hang 检测、watchdog、reset generation；reset 后旧 fence 会明确失败，
  不会被新一代提交误判为完成。
- ABI v4统一使用32位GPU VA；L1/L2各256项、页大小64 KiB。所有RV32取指、
  load/store和浮点访存都经过页表，16项全相联TLB使用
  `context_id + generation + VPN`标签并检查R/W/X权限。
- BAR0提供context root/generation/control、context/range invalidate及fault
  address/context/access寄存器；hit、miss、page walk、两类TLB失效和VM fault均有64位计数器。
- PLIC 中断路径覆盖 claim、ACK、complete，并统计伪中断。
- RV32 执行核心支持 RV32I、M、F 指令子集、线程/线程束 ID、active mask、
  分歧汇合、共享 barrier 和显存访问。
- 提供逐命令、逐 fast-kernel、访存及故障相关性能计数器，便于区分协议、
  调度、算子和内存瓶颈。

### 3.3 timeros 原生 GPGPU KMD

- 原生 PCI ECAM 探测、BAR 映射、设备初始化和 PLIC IRQ 注册。
- 64 项 command ring 与 BAR4 doorbell 提交，使用单调 seqno 跟踪 fence。
- DMA H2D/D2H、kernel launch、fast-kernel dispatch 和显式 completion 等待。
- VRAM 使用模型区与临时区双 arena；CPU 仅映射 BAR2 前 16 MiB 控制窗口，
  大块权重通过 DMA/设备可见地址访问。
- 支持超时、错误传播、设备 reset、generation 更新和故障后恢复。
- scheduler 提供 8 项 GPU waiter：多个任务等待 fence 时进入 `Blocked`，
  IRQ 按完成 seqno 批量唤醒，
  同时保留启动早期尚未开启完整调度时的有限轮询路径。
- 提供 timeros 原生 UAPI/UMD：每任务 context、opaque generation handle、
  显存分配回收、H2D/D2H、默认及显式 stream、event record/query/synchronize。
- KMD建立`context_id=0`的4 GiB identity页表，Qwen和内核自测虽保留原地址
  数值但不再绕过MMU；UMD使用`context_id=1..8`独立root和从`0x40000000`
  开始的GPUVA空间。
- GPUVA manager使用每context 256节点区间treap，支持first-fit空洞复用、固定地址、
  VMA split/merge、部分unmap和R/W/X protect；VA reservation与物理BO独立创建和销毁。
- 异步VM_BIND每批最多32项、每context队列深度4，携带输入/输出timeline fence。
  KMD先在shadow VMA树完成全批校验和L2预分配，等待执行依赖后一次发布PTE、一次
  范围TLB失效，最后signal输出fence；校验/分配失败不修改已发布页表。
- GPUVM、VRAM页表/BO allocator和selector式VM MMIO均由IRQ-safe spinlock保护；
  context销毁回收全部BO、L2和root页表页。
- UMD 不开放裸 BAR、裸 command 或任意 kernel 地址；KMD 验证任务所有权，
  逐 Sv39 页安全复制用户请求，只允许登记的内置 RV32 kernel。
- 异步 ring 在设备 BUSY 时仍可继续排队，只以 ring 空闲槽位限制提交。
- `gpu_selftest.c` 覆盖 ABI、ring wrap、fence、DMA 边界、非法命令、
  hang/reset、性能计数器和 scheduler 阻塞唤醒。

### 3.4 RV32 基础算子与融合算子

`quard-star/os/gpu-kernels/` 中实现并实际构建的基础算子包括：

- 向量与内存：`vec_add`、`fmadd`、`vmul`、`memcpy_dev`；
- 矩阵与偏置：`gemm`、`broadcast_add`；
- 激活与归一化：`rmsnorm`、`silu`、`vexp`；
- 注意力：`qkt_scale`、`qkt_decode`、`softmax`、`softmax16`、
  `softmax_decode`、`pv`、`pv_decode`；
- 模型辅助：`rope`、`embedding_lookup`、`argmax`；
- SIMT 验证：`shuffle`、`divergence`。

共享 ABI 还定义了 18 个 FP32 fast-kernel ID，覆盖 RMSNorm、GEMM、偏置、
SiLU、逐元素乘、RoPE、Embedding、Argmax、decode attention、Memcpy，以及
SwiGLU、GEMM+Bias、QKV Projection、Attention Decode、KV Append 和
Gated MLP 等融合边界。

其中融合实现不是跳过模型计算：它在 QEMU 设备后端执行与 RV32 kernel 数值
语义等价的 FP32 循环，减少解释器指令、ring 命令数和中间 VRAM 往返。每层
Transformer 的主要提交由 25 条降至 10 条；Gated MLP 融合把gate/up两次投影、
SiLU和逐元素乘放入同一设备命令，避免中间张量反复落入显存；down projection与残差相加仍是独立的第10条命令。

### 3.5 Qwen2-0.5B 完整推理

- 运行 24 层 Qwen2-0.5B FP32 权重。
- 覆盖真实 embedding、RMSNorm、Q/K/V 投影、RoPE、KV cache、
  causal attention、输出投影、gated MLP、final norm、lm head 和设备 argmax。
- 使用确定性的 greedy decode，输出 token 来自设备端 logits argmax。
- 另有无预置答案的问题，运行脚本从生成的 token 日志调用本地 tokenizer
  解码；若 tokenizer 不可用会失败，不会用写死文本替代。
- 在 guest 内分别记录 prefill、TTFT、decode 和端到端吞吐。

### 3.6 内存与吞吐优化

- BAR2 采用 4 GiB `MAP_NORESERVE` 稀疏映射，不预先提交全部物理内存。
- 模型权重使用 `MAP_PRIVATE | MAP_FIXED` 文件映射，避免再复制一份匿名权重。
- fast-kernel 使用 8 个常驻 GLib worker；按独立输出列切分工作，保持每个
  FP32 reduction 的累加顺序不变。
- 编译使用 `-O3 -fno-fast-math -ffp-contract=off`，在提高 host 执行效率的
  同时维持与 oracle 可比较的严格 FP32 语义。
- 宿主空闲、资源充足的受控回归曾达到约6.1–6.6 tokens/s；最近一次完整联合门禁的两题纯decode为4.953/5.570 tokens/s，同一WSL配额下的高负载样本也曾降至约2.4–2.7。吞吐不是固定功能门槛，必须结合本次日志、宿主资源和固定token解释；详见[P20 吞吐复现](docs/移植-P20-Qwen多问题真实性与吞吐复现.md)。

### 3.7 可观测性与验证

- 17 项设备 QTests：BAR、MMIO、ring、DMA、RV32 执行、异常、reset 和计数器。
- 10项KMD/ABI QTests：共享ABI、提交流程、fence、RAS、性能计数器，以及
  context隔离、stale TLB、只读page fault和精确range invalidate。
- 启动期执行10万次确定性GPUVA reserve/map/protect/unmap/split/merge随机门禁；
  UMD覆盖重叠/越界、原子回滚、旧handle、bind/submit依赖和context销毁零泄漏。
- guest 自检输出设备发现、模型 token、性能计数器、内存分类和故障统计。
- 运行门禁同时检查模型资产哈希、QEMU/timeros 构建、测试数量、oracle token、
  challenge 真实解码、GPU fault、swap 和 scheduler IRQ wake。

## 4. 环境要求

推荐环境：

- Windows WSL2 + Ubuntu 24.04，或原生 Ubuntu 24.04；
- 至少 8 GiB 可用 RAM，运行模型前建议 `MemAvailable` 不低于 4 GiB；
- 至少 15 GiB 可用磁盘；
- 首次安装依赖时需要网络；模型和 tokenizer 齐全后可离线构建运行。

4 GiB BAR2 是 guest ABI 可见的虚拟地址范围，并不表示启动时立即占用 4 GiB
物理 RAM。完整 Qwen 运行的 RSS 主要是文件映射权重；应结合 `anon/file/swap`
分类判断内存，而不是只看任务管理器中的总“存储”数值。

## 5. 构建与运行

安装依赖：

```bash
./rvosgpgpu.sh deps
```

执行完整门禁：

```bash
./rvosgpgpu.sh all
```

该命令会校验模型资产、构建 QEMU 10.2.50 和 timeros、运行全部 QTests，
再启动 4 GiB VRAM 设备完成固定问题与独立问题推理。

也可以分开执行：

```bash
./rvosgpgpu.sh build
./rvosgpgpu.sh run
```

脚本执行成功时应出现：

```text
RVOSGPGPU_BUILD_PASS qemu=10.2.50 fw=33554432
TIMEROS_OUTPUT_TEXT=你好！有什么可以帮助你的吗？
TIMEROS_CHALLENGE_TEXT=...
RVOSGPGPU_MEMORY guest=1G fast_threads=8 peak_kib=... anon_kib=... file_kib=... swap_kib=0
GPU VM SYSTEM PASS root=... contexts=9 page_kib=64
GPUVA RANDOM PASS operations=100000 reserves=... releases=... splits=... merges=... nodes=1 reuse=0000000040000000
GPU VM_BIND PASS batches=...5 publishes=...5 range_inv=...5 pt_pages=2 reuse=0000000040000000
GPUVM DESTROY PASS context=1 pt_pages=0 bos=0 vmas=0
GPU UMD PASS abi=4 vram=0000000100000000 stream=00000101 event_query=1 elements=32 value=32
RVOSGPGPU_KMD_PASS ... gpuva=interval-tree vm_bind=atomic-range-invalidate ... spurious=0
RVOSGPGPU_RUN_PASS qtest=17/17 kmd=10/10 gpuva_random=100000 vm_bind=5/5 qwen_tokens=8 challenge=generated faults=0
```

`TIMEROS_OUTPUT_TEXT` 是固定 oracle 回归；证明输出并非写死的关键是同时检查
`TIMEROS_CHALLENGE_TEXT`、对应 token 日志、设备 argmax 计数和
`challenge=generated` 门禁。

## 6. 文档导航

第一次复现建议从
[P00 项目二从零复现总入口](docs/移植-P00-项目二从零复现总入口.md)
开始，再按其中阶段顺序阅读 P01～P22。各文档分别描述环境准备、QEMU 迁移、
ABI、timeros KMD、RV32 算子、融合优化、Qwen 推理、测试和性能归因。

GPU虚拟内存的ABI、两级页表、context-tagged TLB、map/unmap发布顺序和负向
测试见[P21 GPU两级页表与Context-TLB复现](docs/移植-P21-GPU两级页表与Context-TLB复现.md)。
GPUVA区间树、reservation/BO/VMA对象、异步VM_BIND、range invalidate、锁与资源
回收见[P22 GPUVA与异步VM_BIND复现](docs/移植-P22-GPUVA与异步VM_BIND复现.md)。

常用入口：

- [P00 从零复现总入口](docs/移植-P00-项目二从零复现总入口.md)
- [P01 总索引与现状核实](docs/移植-P01-总索引与现状核实.md)
- [P13 Transformer 整合跑通 Qwen](docs/移植-P13-Transformer整合跑通Qwen.md)
- [P15 GPGPU KMD 与算子优化](docs/移植-P15-GPGPU-KMD与算子优化.md)
- [P16 KMD 与算子深度优化复现手册](docs/移植-P16-KMD与算子深度优化复现手册.md)
- [P20 多问题真实性与吞吐复现](docs/移植-P20-Qwen多问题真实性与吞吐复现.md)
- [P21 GPU两级页表与Context-TLB复现](docs/移植-P21-GPU两级页表与Context-TLB复现.md)
- [P22 GPUVA与异步VM_BIND复现](docs/移植-P22-GPUVA与异步VM_BIND复现.md)
