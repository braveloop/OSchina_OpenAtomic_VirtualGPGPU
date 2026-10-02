# RVOS GPGPU 开放原子大赛行动计划

> 工作版本：2026-10-02。本文区分已有工程事实、比赛前目标和赛后路线；报名资格、材料细节以组委会确认结果为准。固定定位：**RVOS GPGPU：从零理解并构建多 GPU 操作系统与驱动的软件实验生态。**

## 1. 要解决的学习断层

学生能在操作系统课中写页表、陷入和调度，也可能在 GPU 课中写 kernel，却难以解释一个 GPU 程序怎样从 lane 指令运行到访存、等待、故障恢复和多设备交接。本项目拟把已有 RVOS/QEMU 底座整理成十六课：用户任务 → 设备指令与 SIMT → warp 依赖和延迟隐藏 → 内存对象/地址翻译/搬运 → 异步完成与 fault replay → 双引擎、Graph 与六卡交接。每课都让学生实际修改、实现或诊断一段源代码，从输出值、状态和负向测试三处核对。

GPU 程序的基本问题是：哪个 lane 执行哪条指令，分歧时谁被屏蔽，load 尚未完成时哪条指令要等待，以及下一条 warp 能否遮住等待时间。内存主线接着回答：数据对象何时存在、GPUVA 如何映射、CPU 与 GPU 谁持有页、跨地址空间如何搬运、缺页后如何安全重试。Context、BO、fence、IRQ 和 reset generation 把执行问题连接到 RVOS 驱动责任，六卡试验检验源端完成和目标端完成不能混同。Qwen 推理留作可选综合验证。

这里的“GPU OS”指运行在 RV64 CPU 上的 RVOS 管理 QEMU PCI GPGPU 的系统软件，不暗示操作系统运行在 GPU 芯片上或实现厂商固件。现有工程已覆盖原生 RVOS KMD/UMD、QEMU 设备、GPUVM、Compute/Copy ring、fence/IRQ/reset、软件 RV32 SIMT 与宿主 CPU 执行模型算子的 Host Fast。六卡 Qwen2-0.5B-Instruct 当前是一个请求依次经过卡 0–5、每卡四层，下一 token 显式经 host staging 回到卡 0。它没有真实 NVIDIA/AMD/Intel GPU 性能，也未实现多请求流水、Peer/RDMA 或生产驱动兼容；公开课程、独立试学和稳定社区仍待建设。

## 2. 赛道约束如何变成证据

[官方赛页](https://www.oschina.net/oa2026/)把“开源基础软件与解决方案”强调为场景落地；软件/硬件方向评分是技术创新 30%、场景落地 30%、开源治理 20%、长期发展 20%。官网展示的“1000+”是开源项目团队规模信息，不是已核实本赛道报名队数；本文用它构造高竞争情景，不能从中推断获奖概率。提交项为源码链接、项目介绍文档（PDF 推荐）和演示视频链接；本赛道未核实视频必须 3–5 分钟，本文建议五分钟只是答辩节奏。

| 官方维度 | 本作品要回答的问题 | 比赛前可交付证据 | 不得越界的表述 |
|---|---|---|---|
| 技术创新 30% | 原生 OS 如何管理多 GPU 的隔离、异步完成与故障？ | 六卡源代码地图、UAPI/设备 ABI、qtest、RVOS 运行日志、资源所有权与 Trace 图 | Host Fast 是 CPU 数值后端，不是硬件 GPU 加速；不宣称“世界首个/唯一” |
| 场景落地 30% | 高校课程与驱动培训的新人能否独立写出 GPU kernel、解释 warp/内存故障并复现六卡交接？ | P0 L03/L05/L15、两次非作者无模型 clean run、学生补丁与正负 checker 记录 | 当前材料未提供可核验的试学、企业试点或学习效果数据；形成证据前只写目标 |
| 开源治理 20% | 陌生贡献者能否合法取得源码、运行、报错和贡献？ | 非递归 clone 路径、公开许可/第三方来源审计、独立贡献说明、issue 模板与 review 规则 | 私有 `docs/`、维护者 SSH 执行机不能成为公开必需步骤 |
| 长期发展 20% | 比赛后谁维护课程和回归、如何处理破坏性变更？ | 双轨版本、十六课分级路线、90 天责任、门禁和发布节奏 | 不把规划中的十六课、社区规模或合作承诺写成既成事实 |

官方页面给出的截止为 **2026-10-31 24:00**，入围节点为 11 月 6 日，线下决赛为 11 月 13 日；获奖公布文字有前后矛盾，材料不写具体公布日期。团队上限八人且需一名负责人；官网招募文本面向单位主体，个人或拟建社区是否符合资格要向组委会核实。报名邮件、附件、视频时长和资格说明以组委会答复为准，项目文档不自动承担报名或发送邮件。

## 3. 目标用户、真实任务与试点

高校 OS 课程可把本项目作为“页表、调度、异常”之后的跨设备实验，GPU 课程则可从 RV32 kernel、lane mask 和 scoreboarding 进入可改的执行路径。两类学生都要在 L03 写完整向量核、在 L05 解释 load 依赖与延迟隐藏，再从 L06–L12 顺次处理实体内存、映射、context、DMA、复用、所有权和 fault replay。之后才把异步完成、Graph 和六卡隔离连起来；教师可按实际基础提供前置骨架，不把未发布的课程硬设为门槛。

企业驱动培训可用可重复的“跨 context 误用 BO”“旧 fence 在 reset 后到达”“某卡故障时其他卡继续”场景训练根因定位。开发者排障可沿 Trace、ABI、队列头尾和唤醒点缩小范围，并提交最小复现；这是一种教学/原型价值，不等于已被企业部署。计划中的试点由非作者参与：至少两人分别在干净环境运行首个实验，记录命令、时间、机器资源、卡点、错误文本与独立解释，再由维护者按证据修订。五至八名试学者是资源允许时的扩展目标，当前材料没有可核验的样本记录。

## 4. 与现有课程的关系

[rCore Tutorial Book v3](https://rcore-os.cn/rCore-Tutorial-Book-v3/)、[rCore Tutorial Guide](https://learningos.cn/rCore-Tutorial-Guide/index.html)和[其课程代码仓库](https://github.com/LearningOS/rCore-Tutorial-Code-2025S)展示了章节递进，以及环境准备、章节目标、代码练习与测试反馈相互对应的组织方式。RVOS GPGPU 借鉴这种“一个机制配一个可改任务和自动反馈”的课程结构，以多 GPU OS/驱动纵向链条补充通用 OS 教学；比赛前不声称达到 rCore 的课程成熟度或替代它。[GPU MODE lectures](https://github.com/gpu-mode/lectures)聚焦 kernel、CUDA/PyTorch 与 profiling，[Accel-Sim](https://github.com/accel-sim/accel-sim-framework)侧重 trace 驱动 GPU 架构/性能研究，都是可相互衔接的学习资源，不应笼统说它们“没有 OS”。

[2026 QEMU Camp GPU 实验手册](https://qemu.gevico.online/exercise/2026/stage2/gpu/gpu-exper-manual/)已有 GPU 基础测题、类 CUDA 软件栈与 Vortex 等进阶方向。本项目源自这一脉络，差异应具体落在已核验的 RVOS 原生资源所有权、异步 fault/reset 和六卡请求闭环，而非把 Camp 简化成 MMIO 入门。对标方法是公开“学习目标 → 代码 TODO → 失败测试 → 独立运行 → 反馈”的全套证据，让评审能复现教学路径。成熟度差距也要坦白：本项目目前有工程回归，当前材料未提供公开课程 checker、非作者试学或贡献者群体的可核验证据。

## 5. 工程能力、证据与边界

| 能力 | 当前源码和证据锚点 | 当前边界与比赛行动 |
|---|---|---|
| RVOS 启动与任务 | [`entry.S`](../../rscvos/os/src/entry.S)、[`main.c`](../../rscvos/os/src/main.c)、[`task.c`](../../rscvos/os/src/task.c) | 有运行回归；建立无模型 RVOS 首次运行命令并由非作者验证 |
| PCI 探测与设备状态 | [`pci_ecam.c`](../../rscvos/os/src/pci_ecam.c)、[`pci_enumerate.c`](../../rscvos/os/src/pci_enumerate.c)、[`gpgpu.c`](../../tgpgpuos/hw/gpgpu/gpgpu.c) | QEMU 虚拟 PCI 设备，不代表真实 GPU 驱动可用 |
| UAPI/UMD/KMD | [`gpgpu_uapi.h`](../../rscvos/os/include/rvos/gpgpu_uapi.h)、[`gpgpu_umd.c`](../../rscvos/os/src/gpgpu_umd.c)、[`gpgpu_runtime.c`](../../rscvos/os/src/gpgpu_runtime.c) | 接口为项目自有；课程需标出版本/size/owner 校验和失败返回 |
| BO/GPUVA/页表 | [`gpu_vm.c`](../../rscvos/os/src/gpu_vm.c)、[`gpuva.c`](../../rscvos/os/src/gpuva.c)、[`gpgpu_vm.c`](../../tgpgpuos/hw/gpgpu/gpgpu_vm.c) | 页表、映射与权限只适用于模拟设备；负向测试须覆盖跨 context/越界 |
| 队列、fence、IRQ/reset | [`gpgpu_runtime.c`](../../rscvos/os/src/gpgpu_runtime.c)、[`plic.c`](../../rscvos/os/src/plic.c)、[`trap.c`](../../rscvos/os/src/trap.c) | 当前有运行与 qtest；教程需要任务状态时间线和可诊断失败 |
| SIMT 与 Host Fast | [`gpgpu_core.c`](../../tgpgpuos/hw/gpgpu/gpgpu_core.c)、[`gpgpu_fast.c`](../../tgpgpuos/hw/gpgpu/gpgpu_fast.c) | 软件 RV32 warp 与宿主 CPU 算子，不能外推硬件吞吐 |
| 六卡 Qwen 验证 | [`tgpuqwen.c`](../../rscvos/os/user/tgpuqwen.c)、[`compare-qwen-hidden.sh`](../../scripts/compare-qwen-hidden.sh) | 单请求、host staged；模型资产成本和普通机器可达性尚待实测 |

教学时先让学习者说出一个不可破坏的不变量，再让他们寻找守护它的代码和测试。下表把“知道名词”提升为“能解释失败”的具体练习；每行的错误注入都应在隔离实验分支执行，避免破坏正式基线。

| OS 不变量 | 学习者可动手的故障注入 | 应观察的证据与解释 |
|---|---|---|
| context 与 BO 的 owner 必须匹配 | 以 A context 的 handle 在 B context 提交 | UAPI/KMD 拒绝且 A/B 对象引用数不变；说清验证属于哪个信任边界 |
| GPUVA 映射须落在保留区间且满足权限 | 写只读页或越界地址 | fault/错误码和页表状态可见；指出 BO 存在不等于地址合法 |
| fence 只完成对应队列与 generation 的工作 | 复用现有旧 fence/reset 与共享 IRQ 测试，核对设备身份和完成序号 | 旧 fence/generation 不被误报成功，别卡完成不完成本卡 fence；错误可唤醒等待者并返回失败，指出清理与唤醒的先后条件 |
| reset 只收敛目标设备的在飞资源 | 在两卡同时工作时重置其中一张 | 目标卡失败、其他卡继续；说明 per-device 状态边界 |
| transport 完成之前 source/target 缓冲区仍被持有 | 提前释放 staged BO 或复用序号 | 拒绝/延迟清理可检查；说明六卡链不是设备间 Peer 访问 |

Runtime 与 Driver 路径对 context 的差异放在 L08：Runtime 风格按设备使用隐式 primary context，Driver 风格允许显式 context 句柄。学习者在 L06/L07 已见过 BO 与 GPUVA，因而能对比两个入口最终如何进入同一 owner 检查；可沿 [`tgpu_runtime_api.c`](../../rscvos/os/lib/tgpu_runtime_api.c) 与 [`gpgpu_umd.c`](../../rscvos/os/src/gpgpu_umd.c) 核对 per-device 选择、当前栈和句柄生命周期。该区分是项目 API 教学点，不等于完整 CUDA Driver/Runtime 行为。

和厂商机制的比对用来明确边界，不拿术语相同推导实现等价。NVIDIA [CUDA Programming Guide](https://docs.nvidia.com/cuda/cuda-programming-guide/)提供 Runtime、stream、event、graph 的官方语义，[open-gpu-kernel-modules](https://github.com/NVIDIA/open-gpu-kernel-modules)提供公开 KMD 源码；Linux [AMDGPU 文档](https://docs.kernel.org/gpu/amdgpu/)与 [ROCm/HIP 文档](https://rocm.docs.amd.com/projects/HIP/en/latest/)可比对 VM、ring、fence 与 API 责任。Intel 的 [Xe KMD 文档](https://docs.kernel.org/gpu/xe/)、Mesa [ANV](https://docs.mesa3d.org/drivers/anv.html) 及 [Level Zero 规范](https://github.com/oneapi-src/level-zero-spec)覆盖不同后端/层次，不能混为单一 Intel GPU 模型。课程只借鉴公开的所有权和同步问题，不复制物理 SM/CU/EU 调度、固件协议或生产命令编码。

现有 [`smoke-rvosgpgpu.sh`](../../scripts/smoke-rvosgpgpu.sh)只构建并执行 QEMU 四组 qtest，不启动 RVOS。现有 [`build-rvosgpgpu.sh`](../../scripts/build-rvosgpgpu.sh)先校验完整模型 SHA，随后构建固件；因此 L01–L15 要求的“无需模型从 fresh clone 启动 RVOS”尚未交付。`main.c` 的 `weight_status == 0` 分支已将预载资源测试限定在有权重的情况，可作为工程改造起点，但 `user/Makefile` 默认构建 `tgpuqwen`、应用选择与退出门禁仍需审查；L10 用例还要从模型预载路径抽取纯数据入口。现有 qtest PASS 不能替代独立 fresh clone 或学习效果证据。

下表保留 2026-10-02 Stage 4 的历史工程记录；此次文档整理未重新构建、运行或导出模型。日志留在私有执行机，公开索引只列相对日志名和非敏感散列；后续受管清单 generation 只能证明同步文件一致，不能作为新运行证据。

| 历史证据 | 快照、日志与观察边界 |
|---|---|
| 输入身份与源码快照 | Qwen/Qwen2-0.5B-Instruct revision `c540970f9e29518b1d8f06ab8b24cba66ad77b6d`；`qwen2-0.5b-fp32.bin` 目标 SHA256 `b48c0aa5edfca38c413ace70357fb91f826d56b359dfec58c20f52c804e7a327`，`sincos.bin` 目标 SHA256 `5d927716f64b35190df93ca10e3a70af89497b7f32f499e52b920242b8253462`。六个 tokenizer 文件与上游逐字节一致；完整权重重新导出仍待核验。历史受管源码 generation 为 `1f8ffc709c75b92dd36b00e49bf57dd8636bc2b6e894ff69aebf7b7c6faca229`。 |
| 构建与 qtest | `build-20261001T180910Z.518005.log` 与 `build-stage4-final-normal-20261002a.log` 均有 `RVOSGPGPU_BUILD_PASS`；Device 17/17、KMD 11/11、Managed 11/11、SIMT 21/21。qtest 不启动 RVOS，也不证明课程已交付。 |
| 单卡/六卡诊断 | `run-stage4-final-diag1-20261002a.log`、`run-stage4-final-diag6-20261002a.log` 均通过 8 个固定 token、42-token challenge EOS、`QWEN CLEANUP PASS` 和总 PASS；27 个位置 × 24 层的 hidden 580608 值与当前槽 K/V 165888 值完整、有限且逐位一致。六卡有 6 个局部 Graph、每卡 K/V 各 262144 字节、582 次 transport 和 1738628 字节载荷。串口日志为 `qwen-nihao-stage4-final-diag1-20261002a.serial.log`、`qwen-nihao-stage4-final-diag6-20261002a.serial.log`，比较使用 [`compare-qwen-hidden.sh`](../../scripts/compare-qwen-hidden.sh) 的 `--kv` 模式。 |
| 比较器与旧样本 | 修正完整前导空格记录误报后，夹具精确标记为 `COMPARATOR_FIXTURE_PASS kinds=hidden,kv finite=2 invalid=20`；同一修正版对两份诊断串口日志的 hidden 580608 和 K/V 165888 值均给出 `EXACT_PASS`。更早 90756 条 Trace 及旧 hidden 比较仅作历史备注：旧比较器未拒绝非有限值，不能替代此次完整有限值核验。 |
| 普通运行与 Trace | `run-stage4-final-normal1-20261002a.log`、`run-stage4-final-normal6-20261002a.log`、`run-stage4-final-trace6-20261002a.log` 均有总 PASS；六卡 Trace 为 90787 条，dropped/errors/incomplete 均为 0。RV32/Copy 与 HostFast/Copy 的两项 overlap 是非 Qwen 诊断，不能推断 Qwen 多请求流水或硬件吞吐。 |

## 6. 一个底座，两条发布轨

工程轨保留已存在的 RVOS KMD/UMD、QEMU PCI 设备、共享 ABI 和回归门禁，不另造“教学版 KMD”。教学轨只增加实验说明、局部 TODO 分支/补丁、checker 和学习日志；每项实验都指向同一源码锚点，以明确的基线版本和恢复方法避免教材随主线漂移。工程修复先在主线获得测试，课程再联动更新任务、答案、checker 和负向测试；教学练习的预期失败不能污染正式主线。发布至少标出工程基线与课程适配基线、兼容关系、已知问题、迁移步骤、回退办法，以及模型可选/必需、执行环境和资源测量。

公开入口的目标是非递归 clone 即可取得所有必需教程和源码。当前 `docs/` 是私有 SSH 子模块且工作树有改动，公开初学路径不能链接它作为必需内容，也不能要求 `--recursive` 才能读到基础说明。项目 skill 中的维护者执行机与双模型路由要求不能作为普通贡献者的公开必需步骤，后续需提供普通机器可执行的安装、smoke、报告问题与提交说明。许可证与第三方代码来源仍需逐项审计并形成公开说明，模型来源与分发边界见[模型资产说明](../../model-assets/README.md)。公开宣传前仍须核对模型权利，源码可运行性与模型权利分别说明。

治理任务按实际认领推进：issue 模板分复现报告、课程勘误、代码 bug 与提案，分别要求版本、命令、预期/实际、最小日志或课程基线，并由认领者给出可承担的首次回复目标，不预设服务级承诺。PR 模板要求工程/课程基线、问题、改动和验证证据；涉及课件时答案、checker 与负向测试联动审核。新贡献者可从复现和报告进入小修复，再由明确授权的维护者 review，完成前一步不自动晋级为下一步权限。双轨版本的兼容、known issues、迁移和回退信息按发布记录维护；这些都是后续任务，不表示已有社区运行成效。

目标首次运行门禁是“新目录、非递归 clone、无模型、公开依赖、可观察 RVOS 用户态任务退出”。记录下载字节、磁盘峰值、编译耗时、峰值 RSS、首次成功耗时、系统配置和失败原因，再给不同机器推荐配置；没有测量前不宣称“普通任何电脑六卡可用”。模型轨在读者明确选择后才下载或重建 Qwen，并用固定 revision 与 SHA 验证；它服务 L16 和完整回归，不阻断 L01–L15 的目标路径。若无模型路径短期无法通过，比赛演示必须显式标记为未达标，不能把 QEMU qtest 包装成 RVOS 运行。

## 7. 十六课递进实验设计：从执行到内存，再到多 GPU

课程从 GPU 程序怎样真正执行开始：L01–L03 接通 RVOS 用户任务、设备提交和 RV32 kernel；L04–L05 研究 lane 分歧、warp 依赖与延迟隐藏；L06–L12 连续研究设备内存实体、地址翻译、context、搬运、异步复用、统一地址所有权和 fault 恢复；L13–L15 把两类引擎、Graph 与六卡完成串起来；L16 才使用可选模型资产检查系统级负载。这条顺序对应 [NVIDIA 官方编程模型](https://docs.nvidia.com/cuda/cuda-programming-guide/01-introduction/programming-model.html)中 host/device、kernel、SIMT 和分层存储等问题，但每课只承诺本项目的 RVOS/QEMU 软件机制，不推导物理 SM 或 CUDA 兼容性。

每课交付仍须包含固定版本、输入/前置、可编辑 TODO、预期值和失败边界、checker 与独立提交证据；下文是课程设计，不表示这些 TODO、checker 或无模型 RVOS 入口已经存在。L01–L15 目标都能走无模型 RVOS 路径；当前 `smoke` 仅跑 QEMU qtest，完整构建仍先校验模型，故入口改造和纯数据用例抽取是实际前置。比赛前 P0 只建 L03、L05、L15 加无模型入口与两位非作者 clean run；必要的 L01/L02/L06–L10/L13 操作可暂用冻结基线和随课提供的骨架，不要求先发布全部课程。P1 仅在预算有余时做 L04、L07、L09；其余进入赛后计划。

### L01：RVOS 用户任务、Trap 与系统调用

前置是能启动 RV64 RVOS。用户程序从 `rscvos/boot/start.s` 到 `rscvos/os/src/entry.S`、`main.c`、`task.c`、`trap.c`、`syscall.c` 和 `rscvos/os/lib/app.c` 走一次任务切换，`a7` 指定调用号、`a0` 携带参数与返回值，`sepc` 决定返回哪条用户指令。学生输入最小用户任务，建立后面 GPU 用户程序所需的“提交者是谁、失败返回哪里”基线。

L01 的实验把“用户程序正常打印”拆成可检查的返回路径：调度器选中任务后，trap 保存寄存器并让 syscall 分派取参数，返回时把结果写回再恢复下一条用户指令。学生应看到一次 yield 使任务暂时让出 CPU，而退出使资源不再回到可运行队列。未知调用号返回错误是该分派分支的已知行为，未映射指针等异常另由陷入路径处理。

1. 在隔离练习分支补最小用户任务，顺序输出身份、取时、主动 yield 并正常退出；记录每次 trap 前后任务身份与状态。
2. 在调用包装或分派处补一个有界 TODO，使 `a7`、`a0` 与 `sepc += 4` 的关系可由日志核对；解释返回值如何到达用户态。
3. 调用一个冻结基线中未分配的 syscall 号，检查返回 `(uint64_t)-1` 后下一次合法调用仍能退出；记录非法调用与正常退出两个标记。

验收是无模型 RVOS 串口中的任务退出和源码对应关系，不以 QEMU qtest 代替。未处理的坏指针或坏 fd 可能走不同错误路径，不能把该 syscall 负例概括为任意坏参数都可恢复。

### L02：PCI 发现、MMIO 与提交门铃

承接 L01 的用户任务，学生在 `pci_ecam.c`、`pci_enumerate.c`、`gpgpu_runtime.c`、共享 `shared/gpgpu_abi.h` 与 QEMU `hw/gpgpu/gpgpu.c` 中识别设备序号、BAR 和 wire ABI。输入两张虚拟卡，观察 ring tail 先发布、BAR4 doorbell 后触发消费；门铃通知设备查看描述符，不承载全部数据载荷，也不构成真实 PCIe 带宽测量。

L02 的关键状态是软件先准备描述符和队列尾，再写门铃请求设备读取；若顺序或身份错，设备可能看到不完整命令或把错误归给另一张卡。ECAM 枚举发现配置，BAR 暴露寄存器窗口，UAPI 则防止用户直接写设备描述符。实验同时保留 guest 层拒绝和 wire 层拒绝两种证据，定位时才不会把设备 ABI 错误当成用户选卡错误。

1. 补一处只读枚举输出，让用户选择设备 0/1 后打印身份和绑定的提交队列，并把 UAPI 层 device ordinal 与设备 wire ID 对上。
2. 跟踪一次合法提交的 tail、doorbell、设备读取描述符与完成路径，给每个边界写出拥有者及允许的状态。
3. 以不存在的 guest device ordinal 触发用户/驱动层拒绝；另用已有设备 qtest 的错误 wire version 或零启动维度检查设备侧拒绝，不能把两层错误混成一种。

验收是两卡身份、一次 doorbell 消费和两种拒绝证据。L03 可先使用现成枚举与 ABI 骨架，L02 完整课不成为 P0 发布前提。

### L03：RV32 指令到完整向量 kernel（P0）

输入两组各 32 个整数，学生先在 `rscvos/os/gpu-kernels/vec_add.S` 写每个有效 lane 的地址计算、load、add、store，再沿 `os/Makefile`、`src/gpu_kernels.c`、`user/gpuumd.c`、`lib/gpu_runtime.c`、`src/gpgpu_runtime.c` 到 `hw/gpgpu/gpgpu_core.c` 连接构建与执行。必须逐项核对 `.S → ELF → bin → embedded kernel → kernel ID`，随后由 RVOS 用户任务分配对象、H2D、传参、launch、wait、D2H、逐值比较并清理。该例仍是软件 RV32 SIMT 的固定 32 lane 核，合法 active-thread count 变化只允许写有效元素，不据此宣称任意 grid 通用。

L03 的 kernel 只负责并行数据运算，内存所有权、搬运和等待仍由 RVOS 用户程序与驱动负责。每个 lane 的索引决定它读写哪一项，active guard 限定实际工作集合；尾部哨兵能查出边界写坏，即使前 32 项数值碰巧正确也不能通过。提交完成与数据可读之间必须经过 wait，错误路径同样释放对象，才能让下一次运行复现同一状态。

1. 在 `vec_add.S` 的练习 TODO 中补每个 lane 的偏移、两个输入读入、结果写回和有效 lane guard；用 32 项已知数组标出期望值。
2. 在用户态练习入口补分配、两次 H2D、kernel 参数与 launch、等待完成、D2H、逐元素断言，以及成功/失败两条清理路径。
3. 记录 kernel ID 对应的 embedded 二进制与实际 RV32 指令计数，再以较少的合法 active lane 运行，检查尾部哨兵值未被改写。
4. 对零 geometry 或无效 kernel handle 复用当前拒绝路径，要求没有错误写回和对象泄漏；把错误发生在 UMD、KMD 或设备哪一层写清楚。

验收需同时出现 RVOS 任务完成/IRQ 唤醒、RV32 执行计数、数值正确、guard 原值和资源回收。Host Fast 后端完成算子不算本课通过。

### L04：SIMT lane mask、分支分歧与 shuffle

有了 L03 的每 lane 数据，学生用 `divergence.S` 和 `shuffle.S` 观察同一 warp 内奇偶 lane 走不同 PC 的过程。QEMU `gpgpu_core.c` 的分支执行和 `warp_min_pc_mask` 选择下一组活跃 lane；分歧后的不同 mask 是正常控制流，关键不变量是只让活跃 lane 改写属于它的结果。课程可先提供已构建 kernel，让学生专注控制流。

L04 的一条指令只对当前 mask 中的 lane 生效，未活跃 lane 的寄存器和输出不能被旁路修改。分支路径可能按不同 PC 分批执行，随后才汇合；shuffle 的 donor 选择还须受当前参与 lane 约束。学生需要同时给出值和 mask 的轨迹，才能区分条件错、索引错和汇合错。

1. 修改奇偶条件和两支写回表达式，先手算 32 lane 输出，再比较设备输出和未参与 lane 的哨兵。
2. 跟踪每次 PC、lane mask 与汇合点，解释 `warp_min_pc_mask` 如何选出下一条要执行的路径；补一个检查活跃 mask 的局部断言。
3. 在隔离分支故意改错分支条件或输出索引，使用输出值及 guard 找到错误；再复用 `divergence-lane-mask`、`shuffle-donor`、`cross-page-permission` qtest 验证机制边界。

验收提交包含实际 32 项结果、mask 时间线、负例定位和恢复基线后的 PASS。qtest 是机制回归，RVOS 用户结果另行记录。

### L05：resident warp、记分牌与内存延迟隐藏（P0）

在 `hw/gpgpu/gpgpu_core.h` 的 `GPGPUWarpSlot`、`GPGPULoadCompletion` 与 `gpgpu_core.c` 的 `scoreboard_blocked`、load issue、`gpgpu_core_prepare_slot` 中，load 发出时取值并延后“完成”，所以后继读寄存器要等依赖解除；这不是硬件访存事务模拟。学生用“load 后立刻使用”“中间插独立指令”“多个 outstanding load”三段 RV32 kernel 保持同一数值结果，比较 stall、model cycle 与 resident warp 统计。resident=1/8 是软件调度参数，host worker 数量不是设备 core 或 resident warp 数；model cycle 也不是 host ns、guest 时间或 QEMU 时钟。

L05 的依赖判断发生在 issue 前：读目标未就绪寄存器是 RAW，覆盖尚待写回的寄存器是 WAW；pending mask 必须按实际活跃 lane 检查。独立指令可以在同一 warp 中继续或由其他 resident warp 填补等待，但队列容量和可运行工作量限制收益。故意制造 queue-full 或 fault 后，旧完成项若残留会污染下一次 dispatch，因此结果值与清理断言同样重要。

1. 写三段同输入、同输出的 kernel 变体，记录每段 load 数、依赖位置、结果与 `gpu_dump_stats` 所见统计。
2. 在教学分支补一处 RAW/WAW pending mask 判定，分别让依赖指令停住、独立指令继续；检查 `raw`、`waw`、shuffle 相关 qtest。
3. 固定 load latency，对 resident=1/8 各跑三段，保存 loads、stall、model cycle、peak resident 和数值结果，解释有无可覆盖的等待。
4. 复用 queue-full 与 fault-next-dispatch 场景，确认 pending/完成队列清理后下一个 dispatch 不继承旧依赖。

验收同时需要 RVOS 数值与统计、qtest 机制证据及失败路径清理；不要求所有 kernel 提高 resident 都变快，也不把模型周期换算为硬件吞吐。

### L06：VRAM、BO 生命周期与五种地址

从 L03 的输入对象进入内存主线。学生在 RVOS `src/vram.c`、`src/memory.c`、`src/gpgpu_umd.c` 的 create/destroy 与 QEMU `gpgpu_vm.c` 中追踪：CPU 用户虚址、guest 物理地址、GPUVA、VRAM offset、QEMU 宿主指针各在哪一层出现；普通 device pointer 不能由 RVOS CPU 随意解引用。图只画目前的寄存器、guest RAM、设备 VRAM 和 QEMU backing，不补画未实现的 shared/L1/L2。

L06 把 BO 看成带 owner 和引用的设备内存实体，地址只是不同观察者对它的定位方式。用户虚址经 CPU 页表找到 guest RAM，而 GPUVA 经设备页表找到 VRAM offset；QEMU 宿主指针仅是模拟器实现 backing 的内部地址。销毁时既要撤去映射也要处理在飞引用，失败分支若漏回滚，即使一次 vecadd 成功也会积累泄漏。

1. 输入不同大小对象，补分配、对齐或失败回收 TODO，打印 BO handle、大小、VRAM offset 和 owner，不泄漏宿主指针作为用户 ABI。
2. 沿一次 H2D 和 kernel load 标出五种地址的转换边界，检查释放后空闲计数恢复到基线。
3. 在另一个 context 使用 handle，以及在 mapped/inflight 状态请求 destroy，按当前引用规则核对拒绝或延迟回收与最终清理。

验收是对象生命周期、地址分类与正负例的数值/引用证据。L07 接着把“有 BO”推进到“这个 GPUVA 为什么可用”。

### L07：GPUVA、VM_BIND、页表权限与 TLB

输入四页 BO 和一段预留 GPUVA，学生沿 `gpuva.c`、`gpu_vm.c`、UMD 的 `vm_apply_operation`/`vm_publish` 与 `user/gpuumd.c` 的 `run_vm_bind_test` 做 map、protect、unmap。VMA 表示虚拟区间规则，PTE 决定实际翻译与权限，TLB 缓存翻译而不是数据；第二个操作若冲突，影子状态必须回滚，不能发布半张页表。设备 QEMU `gpgpu_vm.c` 的访问检查是另一端证据。

L07 的 VM_BIND 先在影子 VMA/PTE 上试算，再整体发布；操作二失败时操作一不能泄露为部分成功。权限保护和 TLB invalidate 只决定后续地址翻译是否合法，不能代替 BO 的 owner 与引用检查。学生要比较提交前、fence 完成后和失败回滚后三个时点，避免把“调用返回”误解成设备已可使用新页表。

1. 补一次四页区间的 VMA split/merge、引用计数与 publish/invalidate TODO，保存每页 map/protect/unmap 前后的权限。
2. 提交两操作 bind，其中第二个故意冲突，确认原状态、引用和发布 generation 均保持原值；合法 bind 完成前沿当前用例检查 VM fence 的 NOT_READY。
3. 用跨页 load 和只读页写入核对 fault 的 context、地址、访问类型与未写区，复用 `cross-page-permission` qtest。

验收要求正例读写、回滚、权限负例和清理证据。不能把漏掉 TLB invalidate 简化成“必然读到旧值”的可重复断言。

### L08：Runtime primary 与 Driver 显式 context

承接 L06 的 BO 和 L07 的 GPUVA，学生在 `lib/tgpu_runtime_api.c`、`lib/gpu_runtime.c`、`user/tgpucuda.c` 的 `run_context_test` 和 `src/gpgpu_umd.c` 中比较 Runtime 按设备选择的 primary context 与 Driver 显式 Create/Push/Pop/Set。输入同一个 GPUVA 数值在两个 context 各自映射不同数据，地址相同不意味着对象共享；GPU 故障有 context 归属，但当前 IRQ_ERROR 可能影响同卡其他等待者。

L08 的 primary context 由 Runtime 入口按设备管理，Driver 入口通过 current 栈选择显式对象，二者最后都必须落到 KMD 的 context/owner 检查。GPUVA 数值只在某个地址空间内有意义，A 与 B 的同一数值可以指向不同 BO。reset/retain/release/current 是不同生命周期操作，混淆它们会使旧 handle 看似还能使用。

1. 补一组 Driver Create、Push、Pop、Set 和 Runtime 分配调用，逐步预测每次 current context，再打印实际对象 owner。
2. 为 A/B context 映射相同数值 GPUVA、不同 BO，分别执行读回，核对隔离值；跨 owner handle 的操作应被拒绝。
3. 测试 primary reset 后旧引用失效，再区分 retain/release 引用计数与 current 栈变化，检查所有 context 最终释放。

验收是 current 时间线、A/B 数值、失效/拒绝返回和资源清理。此课只教项目 API 与 KMD 检查，不外推完整 CUDA Driver/Runtime 语义。

### L09：pinned guest RAM、DMA 与显式复制

从 L08 的地址空间进入数据搬运。学生在 `src/gpgpu_umd.c` 的 host alloc/register/release、`memory_copy_2d_async`、D2D copy，以及 `user/tgpucuda.c`/`user/gpuumd.c` 中完成 H2D → device kernel → D2H；这里 host 指 RVOS guest CPU/RAM，QEMU 进程的宿主内存只负责模拟，并非给学生直接使用的 pinned host API。有效 GPUVA、页权限、尺寸、pitch 和在飞引用共同决定复制是否合法。

L09 的 pinned host 区域允许 DMA 在提交后持有 guest RAM 页，只有对应完成退休后才能安全解除注册。二维复制每行按 pitch 跳转，width 是有效数据宽度；若用 width 代替 pitch 算下一行，padding 哨兵就会暴露越界或错位。D2D 在同 context 内省去 CPU 回读，但仍依赖目标 GPUVA 权限和源/目标重叠规则。

1. 补一个二维输入矩阵的 width/height/pitch 边界检查和每行拷贝，给行尾填哨兵；D2H 后核对有效区域与 padding。
2. 在同一个 context 做 D2D，再让 kernel 使用结果，分别记录 host 注册、提交、fence 与 release 的时序。
3. 输入错 pitch、无效 GPUVA、只读目标及重叠区域，按现行规则收集拒绝或允许的具体返回；在复制在飞时请求 pinned 释放，核对引用与完成后回收。

验收是数值、行界哨兵、负例和资源计数；本课没有 Peer copy。L10 将把“复制完成前不能复用”推广到异步池顺序。

### L10：异步内存池与按流复用

学生在 `src/gpgpu_umd.c` 的 `mem_pool_find_reuse_locked`、async alloc/free、`mem_pool_host_synchronize` 与 Runtime 头文件中追踪物理对象、逻辑指针和 stream 完成点。输入同一 stream 的 allocate→use→free→allocate 与双 stream event 依赖样例；当前策略也可能允许内部依赖或 opportunistic 复用，不能把“无 event”统一写成禁止复用。课件需提供 Stream/Event 入口骨架，并从 `tgpucuda.c` 中抽出纯合成数据用例，避免现有 ImportPreloadedSincos 模型预载成为无模型课程依赖。

L10 的“free”先改变用户逻辑所有权，物理对象何时能重用还取决于流顺序和在飞命令。相同 stream 的先后次序、跨 stream 的 event 依赖及策略允许的内部依赖都可能成为复用条件，地址相同本身不能证明安全。同步时 release_threshold 影响保留字节，current 与 high 需要分开读；GraphExec 引用会阻止池对象被错误回收。

1. 补同 stream 复用样例，记录两次 pointer、保留字节和 current/high watermark，核对旧工作完成前资源未被非法回收。
2. 在两 stream 间加入 event 依赖，对照关闭某复用策略后的结果，说明是哪一种顺序证据使复用安全。
3. 调整 release_threshold 并同步，记录 current/high 的变化；验证 ManagedFreeAsync 不支持或 Graph 引用占用时的实际错误边界。

验收是指针/水位/值/依赖四类证据。只使用已存在的池接口，不设计当前不存在的 TrimTo API。

### L11：64 KiB 统一地址与 CPU/GPU 排他所有权

在 L07 映射和 L09 搬运之后，学生沿 `managed_alloc`、`managed_begin_lease_locked`、CPU block map/unmap、`gpu_vm.c`、`trap.c` 与 managed 用户用例观察同一用户 VA 的两套页表。输入跨 64 KiB 边界的两端数据，顺序做 CPU 初始化、GPU 改写、CPU 读回；状态机要求 CPU 访问撤销后才能授权 GPU，源端未撤销及搬运未完成时目标端不得同时有效。它是项目单卡 64 KiB exclusive 模型，不等于完整 Linux HMM。

L11 的同一 VA 在 CPU 和 GPU 两端并不意味着同一份随时有效的页表映射。迁移是一个先撤销旧端访问、再复制、最后发布新端权限的状态转移；数据值正确但中间双有效仍违反排他不变量。跨 64 KiB 边界输入能迫使学生处理两个 block 的所有权，而不能只验证单块直线路径。

1. 补跨两个 block 的初始化、kernel 使用和读回断言，记录每端页表有效位、resident 与 owner。
2. 在教学分支补一个“撤销 CPU 映射 → 搬运 → 发布 GPU PTE”的顺序断言，反向迁移时检查 GPU lease 已静止。
3. 用当前 API 对不支持的查询或无效请求做可恢复负例；不让无效 CPU 地址访问进入成功门禁，因为未处理的用户页故障可能使 RVOS panic。

验收是两块边界值、排他状态时间线和合法/非法 API 返回。L12 进一步解释 GPU 因缺页停住以后怎样继续执行。

### L12：fault lease、warp WAIT、replay 与 poison

学生沿 `gpu_umd_managed_fault_service`、`gpu_umd_managed_cpu_fault`、`gpgpu_runtime.c` 的 IRQ 和 `gpgpu_core.c` 的 `scheduler_queue_fault` 追踪一次访问：warp 等待、服务端搬运与权限发布、按 token/context/access/dispatch/generation 验证完成、再 RESUME 或 ABORT。现有 `managed-warp-progress` 与 `managed-fault-coalesce` qtest 可观察等待与合并键；合并记录并不是全局访存事务。可继续运行的是其他 runnable warp，不能据此承诺任意 stream 都独立推进。

L12 的 GPU fault 令发起访问的 warp 进入 WAIT，服务端只在确认页和权限就绪后给同一个等待实例 RESUME。令牌中的 context、访问类型、dispatch 和 generation 防止旧 fault 完成误唤醒新工作；失败时要 ABORT 并收口引用。poison 负例还检查目标端不会在错误后发布有效映射，故障记录合并只减少重复服务记录，不替代独立等待实例的校验。

1. 在隔离教学分支补一处 fault 完成令牌校验或服务后 RESUME 判定，记录请求与回复的 context、地址、access、dispatch、generation。
2. 输入 CPU fault 造成 GPU lease 静止、GPU 映射撤销、D2H、CPU PTE 有效再 retry 的路径，核对任意瞬间没有 CPU/GPU 双有效。
3. 复用等待中的 reset、fatal fault 与 poison 场景，检查 ABORT/错误唤醒及目标数据未被错误发布；记录同卡其他等待者受到 IRQ_ERROR 影响的实际范围。

验收是等待与恢复时间线、正例数值、负例错误和下次 dispatch 清理。未处理 CPU fault 可 panic，故障有 context 身份不等于影响只局限于该 context。

### L13：双 Compute/Copy 引擎、Stream/Event 与退休次序

学生把 L05 的长 RV32 kernel 与 L09 的 copy 放入两个无依赖 stream，再加 event 消费者，沿 `src/gpgpu_umd.c` stream queue/ticket、`src/gpgpu_runtime.c`、QEMU `gpgpu.c` 与 Trace 导出检查完成。设备有 Compute/Copy 两类引擎，不能描述成 H2D、kernel、D2H 三个独立引擎；Trace 应关联 device、seqno、engine、generation 和用户 stream ticket。高 ticket 可以先完成，但低 ticket 未退休前不能提前释放 event 或资源。

L13 的提交 ticket 是用户可见次序，设备 seqno/engine/generation 标识实际命令；两者需要映射，才能解释一个 Copy 比先提交的 Compute 更早完成。Event 的可见完成必须遵守其依赖和退休点，否则消费者可能读到尚未可用的缓冲区。设备 reset 时唤醒是错误完成，不是把失败变成成功；Trace 完整性与数值检查共同判定实验。

1. 补无依赖 copy+长 kernel 的提交，比较串行与交叠的 Trace 区间，并各自核对数据与完成标记。
2. 插入跨 stream event wait，让消费者只在生产者完成后运行，记录提交 ticket、设备 seqno 和退休次序。
3. 复用 reset/错误唤醒夹具，检查旧 generation 的完成不变为成功、event 引用在失败路径回收；记录 Trace errors/dropped/incomplete。

验收是结果正确、事件顺序、双引擎 Trace 与完整性为零错误。model cycle、guest 时间、host 墙钟和 Trace 时间域须分开报告。

### L14：Graph 捕获、resident IB 与资源引用

输入 copy→两个 compute→readback 的 DAG，学生在 Runtime capture、`src/gpgpu_umd.c` 的 GraphExec/`graph_refs`、共享 ABI 与 `user/tgpucuda.c` 中追踪依赖、实例化和提交。QEMU `GPGPU_CMD_INDIRECT` 只接收已准备的命令缓冲地址/数量，捕获阶段不应提前提交。重复启动用不同输入核对结果与 doorbell 次数；减少用户 API 调用不自动等于硬件加速。

L14 的 capture 记录依赖图而不立即向设备发命令，instantiate 后的 GraphExec 固定了会被重复提交的命令和资源引用。DAG 的两条 compute 分支必须 rejoin 后才读回，否则某支晚完成会产生偶发旧值。template 与 exec 的引用寿命不同，释放模板后已有 exec 仍可重放，最终销毁 exec 才能释放其持有对象。

1. 补两条 compute 分支后的 rejoin 依赖与 capture 期间未提交断言，实例化后打印 DAG 节点和引用对象。
2. 用两组不同输入重复 launch，核对输出、IB/doorbell 与各次完成身份；检查保留 GraphExec 时资源 free 返回 BUSY。
3. 释放 template 后重放已有 exec，最后释放 exec 并检查引用回零；对未 rejoin 的图或坏节点输入检查负例与回滚。

验收是 DAG/数值/doorbell/引用四项证据，且不会把模型后端的批量提交说成物理 GPU 指令缓存。

### L15：六设备 host-staged 交接与故障隔离（P0）

承接 L03 数值核和 L13 完成语义，学生在 `user/tgpucuda.c` 的 `run_multigpu_test`、`user/gpuumd.c` 的 `run_host_staged_test`/`run_transport_fault_case`、`lib/gpu_runtime.c` 与 `src/gpgpu_runtime.c` 中实现一段有限状态交接：source D2H 完成 → pinned slot 可读 → target H2D 完成 → consumer kernel → 清理。输入 4 字节和 65,537 字节载荷，遍历六卡 30 条有向路径；64 KiB slot、四槽池、pool-full/cancel/stale-window 都要保持字节数与 generation 正确。这是 host staged transport，没有 P2P、NCCL 或 RDMA；L06–L10/L13 的完成骨架可随本课提供，不要求先交付那些完整课。

L15 的每一跳都有明确的 source、slot 和 target 完成身份，consumer 只能在 target H2D 的 byte count 与 generation 均匹配后启动。65,537 字节跨越 64 KiB slot 边界，迫使学生验证多槽切分/重组以及压力下的回收；4 字节则检验最小载荷。目标卡故障不改变其他卡已经提交的身份，旧窗口到来的完成也不能替新一代 transfer 签收。

1. 补 source、slot、target 三方状态与 completion byte count 校验，确保 source complete 只开放 host slot，不提前认定 target complete。
2. 用两个尺寸和所有 30 条有向边运行，target 完成后才启动消费 kernel；逐项比较 payload、结果及槽池复用与回收。
3. 制造 pool-full、cancel、stale completion window，检查槽和两端对象不会被旧完成复用；记录每次最终成功或失败身份。
4. 在目标卡 reset/fault 时确认目标完成为 terminal error、旧 generation 不报成功，其他卡按当前规则继续；最后检查六卡资源均收口。

验收需要 30 条路径的数值、双端 fence/字节数、四槽压力与定向错误日志。只画状态图不足以通过，学生须提交可运行的状态处理代码。

### L16：可选 Qwen 分片、KV 与性能归因

此课才引入固定版本的 Qwen2-0.5B-Instruct 模型资产。学生沿 `user/tgpuqwen.c`、权重加载、`prepare-qwen-assets.py`、`prepare-qwen-shards.sh`、`compare-qwen-hidden.sh`、Host Fast/core 与 Trace 追踪六卡各四层、局部 KV、hidden 与下一 token 回卡 0 的资源路径。已有工程诊断的 hidden 580,608 值、K/V 165,888 值、EOS 42 token、582 次 transport 和 Trace 90,787 条属于既有快照证据，不表示本课已有 checker；Host Fast 是宿主 CPU 数值后端，六卡一次仅一请求，没有多请求流水。

L16 的模型资产、数值结果与性能日志是三套不同证据：SHA 保证输入身份，hidden/KV 的有限值逐位比较保证诊断一致，Trace/时间分解解释运行过程。一个坏 shard hash 应在加载前拒绝，NaN 和缺失记录应由比较器指出具体位置，而不应被统计均值掩盖。只有记录完整配置和执行后端，单卡与六卡的差别才有可解释范围。

1. 在练习分析代码中提取每层/卡/token 的局部资源身份、hidden 与 KV 对比记录，检查记录数量、有限值和逐位一致。
2. 在隔离副本改错一个 shard hash、NaN 或缺失记录，要求资产校验或比较器定位 layer/position/context；不得改动正式模型资产。
3. 按算子、搬运、等待、VM 四类归因，并报告 prompt、prefill/decode、token 数、worker、Graph、fault 与完整配置；对比单卡/六卡时保留原始日志。

验收是资产 revision/SHA、单卡与六卡有限值逐位比较、错误定位和带条件的归因报告。RV32 小核的优化不会自动转换成 Qwen 性能收益。

### 赛后研究扩展：R1/R2

R1 研究多 warp block 所有权、真正的 shared memory、barrier、tail lane 与 private stack/spill；当前 `shared_mem_size` 字段不能证明这些已经实现。R2 再研究 data cache、coalescing、带宽、存储体（Bank）冲突与内存分区冲突和 Dot/MMA/Copy atoms，需单独定义模型与门禁；现有软件 pending load 只是 issue 取值、延后完成，managed fault 合并也不是内存事务，Host Fast mapping cache 不是 GPU 数据 cache。两项均不计入 P0/P1 十六课承诺；与既有 [`GPU_operator_optimized.md`](../../GPU_operator_optimized.md) 的阶段一至三可建立赛后衔接，但需重新核对其中固定 device 0 等过时叙述，不能把它当当前六卡实现说明。

## 8. 非作者学习与可靠性指标

第一个指标是“从公开新 clone 到 RVOS 用户态任务退出”的成功率与中位时长，按实际参加者和机器条件记录，失败也入账。第二个指标是 P0 三课 L03/L05/L15 的独立完成率、提示次数、错误定位准确率和每课耗时，不用维护者代做后的成功样本充数。第三个指标是问题报告质量：能否附版本、命令、最小日志、预期/实际和执行/资源状态；这比 star 数更能说明课程能否支撑独立探索。比赛前最低证据为两次不同非作者 clean run 加三课练习与复盘；五至八人扩展试学只有完成后才汇报样本数与分布。

课程 checker 要对故意错误给可解释反馈，至少覆盖 L03 的数值与 guard、L05 的 RAW/WAW 与统计、L15 的跨卡完成/错误收口，并复用权限、所有权、过期 fence 和单卡 reset 机制回归。每个实验保存基线提交、练习补丁、测试命令、退出码、机器信息与时长，避免把“执行了命令”误当“理解了机制”。受试者可匿名提交困惑和卡点，维护者记录文档修订前后的变化；公开材料只汇总经许可的非敏感数据。若两位试学者都卡在环境入口，暂停新增课程，优先修复安装/无模型运行。

公开教学证据仍有下列缺口。QEMU qtest、无模型 RVOS 用户任务首跑与学习者完成课程分别验证机制回归、环境可达性和教学效果，三者不能互相代替；已有源码和工程用例只可作为课程骨架。

| 门禁 | 当前缺口 | 目标证据 |
|---|---|---|
| 公开获取 | 非递归 fresh clone 与公开依赖未由非维护者核验；私有 `docs/` 不可成为必需路径 | 新目录获取命令、公开链接、下载字节、磁盘与依赖清单 |
| 无模型 RVOS 首跑 | 现有 smoke 仅运行 QEMU qtest，完整 build 先校验模型 | RVOS 用户态任务退出标记、命令/退出码、机器配置、耗时与峰值 RSS |
| P0 三课 L03/L05/L15 | 可试学 TODO、checker、负向测试与学生补丁尚未交付 | L03 数值/guard/清理、L05 依赖与统计、L15 双端完成/字节数/故障隔离，均附基线、补丁与失败解释 |
| 两次非作者 clean run | 当前无两份可核验独立记录 | 两位参与者的空目录运行、卡点/修复复盘和匿名统计 |
| 贡献与许可 | 普通贡献者步骤、第三方来源及模型分发边界待审 | 公开贡献说明、许可证/来源清单和模型权利核查 |
| P1/P2 | P1 L04/L07/L09 三课尚是预算有余时的计划；P0 加 P1 才是六课，P2 为其余十课 | 只按实际交付版本、正负例 checker、非作者记录和资源成本汇报，不预填结果 |

## 9. 证据包与答辩叙事

源码链接指向冻结 commit 或可核验快照，介绍 PDF 用“问题 → 程序执行 → 内存状态 → 异步完成 → 六卡场景 → 边界”组织。第一张图画 kernel 从 RVOS 用户任务进入 RV32 lane/warp 的路径，第二张图画 BO、GPUVA、页所有权、fault replay 和 fence 的状态，第三张图画双引擎与六卡 host-staged 完成；每张图落到源码/测试索引。证据包包含机器条件、依赖与模型哈希、准确命令、PASS 标记、原始日志、Trace 摘要、失败样例、非作者试学记录和许可来源清单。内部审核逐条核对本计划第 5 节的历史证据与第 8 节的教学缺口，若日志与文案不符即删减文案。

五分钟只是团队建议的讲述长度，未确认为本赛道硬性规定。正式拍摄锁定同一源码快照和原始日志，核对命令、机型、公开链接与组委会实际视频要求；P0 课程和无模型入口尚未交付时，相关镜头须标成规划或已有工程机制。

| 建议时段 | 画面与旁白 | 可核对证据及拍摄边界 |
|---|---|---|
| 0:00–0:55 | 用户在 RVOS 发起 32 元素向量加法，展示 `vec_add.S` 的 lane 地址计算、load/add/store、有效 lane guard，再切到用户态 H2D→launch→wait→D2H 的完整结果。 | 对照本计划 L03、`rscvos/os/gpu-kernels/vec_add.S`、`rscvos/os/user/gpuumd.c` 和实际 RV32 计数；P0 未完时只展示当前工程核与既有日志，不称为学生 checker PASS。 |
| 0:55–1:40 | 同一结果的三个 kernel 改变 load 与依赖指令距离，展示 warp 等待和另一 resident warp 继续。 | 对照 L05 与 `tgpgpuos/hw/gpgpu/gpgpu_core.c` 的 `scoreboard_blocked`，同屏给出数值、load/stall/model cycle/peak resident；模型周期不等于主机耗时或真实 GPU 吞吐。 |
| 1:40–2:30 | 内存状态图顺次展示 BO→GPUVA/PTE→context→pinned DMA→异步复用→CPU/GPU 排他页→fault replay，解释数据位置、权限和重试时机。 | 对照 L06–L12 与 `rscvos/os/src/gpgpu_umd.c`、`tgpgpuos/hw/gpgpu/gpgpu_vm.c` 的已有机制测试；七课尚未作为教学课交付。 |
| 2:30–3:25 | 六卡选 source/target，展示 D2H→pinned slot→H2D→consumer kernel，分开 source complete 与 target complete，最后观察目标卡故障后的隔离。 | 对照 L15 的 4/65,537 字节、30 条有向路径、四槽压力和定向 reset 目标；只有实测完成项可放实录，当前协同为 host staging，没有 Peer/RDMA。 |
| 3:25–4:15 | 非作者从空目录无模型启动 RVOS，打开 L03/L05/L15 的 TODO、负例反馈和独立补丁，展示卡点修订。 | 此段属于第 8 节 P0 待验收项，需要两份 clean run 原始记录和 checker 输出；未通过时展示缺口，现有 smoke 的 QEMU qtest 不充作 RVOS 首跑。 |
| 4:15–5:00 | 以 Stage 4 六卡 Qwen 与 Trace 作可选集成收尾，说明十六课路线、实际交付与治理状态。 | 第 5 节历史 Device 17/KMD 11/Managed 11/SIMT 21、hidden/KV 逐位比较和 Trace 可作同快照证据；换冻结版须另建日志索引。Host Fast 是宿主 CPU 后端，六卡一次只处理一个请求。 |

完整 `./rvosgpgpu.sh build` 目前先校验模型哈希，无模型 RVOS 首跑还需工程改造。长时间构建可展示同一冻结快照的原始日志片段及完整命令、运行时间和机器条件，不得把历史日志说成当次运行；若字幕出现模型吞吐，须同时给设备数、prompt、prefill/decode、token 数、worker、Graph 与 Trace/fault 状态，否则不展示数字。答辩准备三个可现场核对的问题：哪个 lane 写了该值、某个 GPUVA 为什么可访问、source 完成后 target 何时才可以消费。Qwen 八 token/hidden 比较只证明集成路径一致性，不承担教学价值的全部论证。

## 10. 比赛前实施阶段与止损

从 10 月 2 日到 10 月 31 日约 29 天，计划总量 **24–40 人日，另计独立试学者时间**。十六课是完整教学路线，不是这 29 天的发布承诺；P0 固定 L03、L05、L15、无模型 RVOS 入口和两个非作者 clean run。P1 只在总预算余量内补 L04、L07、L09，P2 为其余十课和社区建设；课程可随 P0 附必要的冻结骨架，不将骨架计成已交付完整课。每阶段只把验收通过的结果从“目标”移到“现状”。

### 阶段 A（10 月 2–4 日）：源流与公开入口审查，P0，约 3–5 人日

**问题分析。** 私有 `docs/` 子模块、维护者执行机、模型强制校验和现有 smoke 范围会使陌生人误判项目可复现性。来源与许可若未理清，公开课程很容易把第三方素材或模型资产混成原创交付。比赛资格与材料格式也有待组委会确认，不能在文案中先下结论。

**本阶段目标。** 固定公开必需文件列表、授权边界、无模型首跑目标命令和 P0 三课 L03/L05/L15 的完成定义，形成可追踪的缺口表。把官方评分与项目证据逐项配对，标明每项证据的负责人和获取方式。确认报名主体与视频/附件要求的实际渠道，保留答复记录。

**实施步骤。**

1. 课程负责人从非递归 clone 路径遍历 README、模型说明、贡献说明和实验源码链接，列出私有/失效/循环引用。
2. 工程负责人梳理 `smoke`、`build`、RVOS 应用选择及 `weight_status` 分支，给出不下载模型也能退出的最小变更和独立门禁。
3. 治理负责人核对源码、子模块、字体/图、模型与导出工具的许可及来源，形成“可发布/需替换/只在本机”的清单。
4. 参赛负责人用官方渠道确认主体资格、附件与视频要求；未知项留为待确认，不自动报名或发信。

**验收条件。** 每个公开必需路径都可由非递归 clone 取得或已有替代方案；模型和私有文档依赖在首跑方案中均被隔离。缺口表有所有者、截止日和失败回退；评分证据索引与官方维度一一对应。尚未解决的问题明确写入冻结风险，不靠未来口头解释。

### 阶段 B（10 月 5–10 日）：无模型入口与核心三课，P0，约 8–12 人日

**问题分析。** QEMU qtest 的通过只证明设备/部分驱动机制，不能让新人看到 RVOS 任务从启动到退出。核心三课若只有讲义没有可编辑 TODO 和负向测试，评委无法区分“读了项目”与“学会了 OS/驱动状态转移”。根目录脚本和公开贡献说明的工程修改属于后续任务，不由本计划文本冒充完成。

**本阶段目标。** 交付新 clone、无模型、真实 RVOS 首跑门禁，以及 L03/L05/L15 的源码 TODO、checker、失败解释和示例提交。L03 所需用户/PCI，L05 所需 kernel，L15 所需内存/双引擎可沿现有工程骨架讲解或随课提供最小前置，不将 L01/L02/L06–L10/L13 全部发布设为阻塞条件。模型完整运行保留为独立可选轨。

**实施步骤。**

1. 工程负责人拆分构建入口，让无模型模式构建 QEMU、固件与非 Qwen 用户任务，并对模型加载、Qwen 应用选择和退出条件设显式门禁。
2. 为首跑输出稳定的 RVOS 启动、用户任务和退出标记，记录真实依赖、资源用量及失败日志；原有模型回归保持独立。
3. 课程负责人按 L03/L05/L15 编写可修改 TODO：向量核与数值 guard、warp 依赖与模型周期、六卡双端完成与定向故障；checker 给具体错误、源码入口及清理结果。
4. 审核人用另一目录演练说明，检查 `docs/` 不在必需链上；治理负责人改写面向普通贡献者的公开步骤并完成许可清单。

**验收条件。** 新目录非递归 clone 无模型启动 RVOS 并让用户任务退出，日志含明确标记、耗时和机器条件；QEMU qtest 与 RVOS 首跑两种门禁各有独立结果。三课的 TODO、负向测试和完成证据由非作者按说明触发；模型轨原有回归不能因入口拆分失效。若 10 月 10 日首跑未成，冻结新增课程，把资源转给入口修复。

### 阶段 C（10 月 11–18 日）：非作者试学与修补，P0/P1，约 5–9 人日

**问题分析。** 作者机器上的 PASS 不揭示缺依赖、叙述跳步、错误信息不可懂或实验答案泄漏。试学者可能在安装阶段耗尽时间，导致课程深度没有实际被验证。此阶段的决策依据应是原始卡点而非主观满意度。

**本阶段目标。** 完成两位非作者的无模型 clean run 与 L03/L05/L15 独立操作记录，基于失败修正入口和教材。P0 稳定且总预算有余量时补 L04/L07/L09，不能挤占两个独立样本和证据冻结。目标扩招五至八人，但只报告真实参与人数。

**实施步骤。**

1. 邀请两位不参与实现者按公开说明从空目录执行，记录系统、下载、磁盘、峰值 RSS、耗时、原始错误与求助次数。
2. 让试学者在三课中各提交一个成功断言、一个失败诊断和一段所有权解释，不在任务过程中给隐藏答案。
3. 维护者把环境失败与概念失败分开修，改 checker、术语和源码锚点后由原试学者复测对应卡点。
4. 若 P0 稳定且预算有余量，课程与工程负责人交叉完成 L04/L07/L09，并由独立审核者验证练习边界和 ABI 一致性。

**验收条件。** 两份独立 clean run 有可核验命令、机器条件、成功/失败记录与修订闭环；三课的完成率和提示次数有分母。若试学者持续无法进入 RVOS，停止 P1 扩课并在介绍材料中陈述真实限制。任何学习数据在未经本人许可前不公开个人身份。

### 阶段 D（10 月 19–24 日）：证据冻结，P0，约 4–6 人日

**问题分析。** 赛前反复改主线会让视频、PDF 与日志指向不同快照；单个峰值或旧诊断结果也容易被误作最新稳定结论。技术创新、场景证据和治理文件需要可追溯到同一版本。模型轨的大资产和六卡成本若未测量，只能在适用边界中说明。

**本阶段目标。** 冻结源码/课程版本，产出评分对应的证据包和五分钟视频素材。核对 qtest、无模型 RVOS、三课、模型可选回归、Trace、负向测试与试学记录的版本号。介绍 PDF 准备截图和链接，但只写已实际通过的门禁。

**实施步骤。**

1. 证据负责人记录源快照、测试命令、退出码、PASS 标记、原始日志和模型哈希，并把每条宣传语映射到一个证据。
2. 工程负责人在冻结版运行与改动范围相称的 QEMU/RVOS/模型轨回归；课程负责人复核题目与 checker 的基线一致。
3. 治理负责人检查许可、第三方声明、模型分发说明、公开贡献入口和问题模板，不把私有服务器写成普通用户前提。
4. 演示负责人录制真实机制路径、教学失败/修复与边界说明，保存镜头所用命令和日志索引。

**验收条件。** PDF、视频和源码链接指向相同冻结版，所有数字都有条件、分母和原始来源。无模型门禁与两次试学若未完成，就在“未达”栏陈述，不用 qtest 顶替；模型轨未就绪不阻断已独立验收的无模型核心课，其余课程仍按规划状态标注。新功能过冻结线只修阻断复现的缺陷。

### 阶段 E（10 月 25–28 日）：彩排与审稿，P0，约 3–5 人日

**问题分析。** 五分钟内若只播放模型推理，OS 精髓和课程价值会被吞没；若大量展示尚未完成的课程，又会削弱可信度。高竞争情景下，需要答辩者能现场指向所有权、异常和故障隔离的具体源码与日志。还需防止资格和材料细节被团队臆测。

**本阶段目标。** 完成一次陌生评审视角的计时彩排、一次技术问答彩排和一轮事实审查。准备详细 PDF 与短视频的相互索引，快速回答“谁能学、如何验收、为何是 OS 项目”。确认实际报名要求后把附件格式定稿。

**实施步骤。**

1. 非作者按视频从公开仓库复核三个跳转点：RV32 kernel、warp 依赖、六卡双端完成，记录找不到的证据。
2. 技术审核人分别挑战 lane guard、RAW/WAW 停顿、GPUVA 权限、跨 context BO、旧 fence 和单卡 reset，要求答辩者现场给源码与日志。
3. 内容审核人逐项标出“已有、比赛目标、赛后路线”，删除未证实的采用、学习效果和唯一性措辞。
4. 参赛负责人依据组委会回复核对资格、附件、链接访问权与截止时区，保留提交前缓冲。

**验收条件。** 讲述在建议五分钟内覆盖机制、试学和边界；评审能从 PDF 找到代码、测试和日志，不需私有 `docs/`。所有未证实事实有显式状态，材料格式与资格问题有实际来源。彩排发现阻断复现问题时只做定点修复并重新核对冻结证据。

### 阶段 F（10 月 29–30 日）：提交缓冲，P0，约 1–3 人日

**问题分析。** 10 月 31 日 24:00 是官方截止，临界提交易遭遇链接权限、视频处理或表单变化。最终材料若引用临时文件或私有日志，会使评审无法核验。提交动作需要负责人按真实官方要求执行，本计划不授权自动报名、邮件或发布。

**本阶段目标。** 在截止前留出至少一天缓冲，把源码、PDF、视频链接与实际附件逐项打开核对。若某证据仍失败，按事实降级叙事，不在最后一夜改成未经验证的功能。保留最终提交内容与回执以供团队内部核验。

**实施步骤。**

1. 负责人用非维护者视角打开全部公开链接，确认冻结版本、下载权限、视频播放和 PDF 内部跳转。
2. 审核人最后对照官方要求与事实矩阵，确认提交项、主体信息和未达风险；提交由获授权负责人执行。
3. 记录提交时间、材料版本与回执；如官方接口失败，只按确认渠道重试，不把失败写成已报名。

**验收条件。** 官方实际接收回执与材料版本对应；所有链接在无私有权限的浏览器中可访问。若资格或通道未获确认，明确记录阻断原因和已完成可公开证据包。比赛结果、入围与获奖在官方公布前均不预设。

## 11. 人日、责任与资源优先级

| 优先级 | 交付与成本估计 | 主责与交叉审核 | 降级规则 |
|---|---|---|---|
| P0 | 无模型 RVOS 首跑与资源测量 6–9 人日；L03/L05/L15 与 checker 7–10；证据/治理/视频 8–12；试学修补 3–5，合计约 24–36 人日 | 工程、课程、治理、证据/演示可兼任，但每项至少有一位非作者复核 | 先保入口、P0 三课、两次 clean run、证据一致性；接近总预算上限即停止扩课 |
| P1 | L04/L07/L09 与更多试学估计 4–8 人日，只从 40 人日总上限内 P0 的实际剩余额度分配 | 课程主责，工程审核 ABI/测试，非作者复核 | 10 月 10 日入口失败或 10 月 18 日试学失败即停止扩课 |
| P2 | L01/L02/L06/L08/L10/L11/L12/L13/L14/L16 与公开维护流程、试点扩展列入赛后路线 | 课程与维护者共同维护，外部试点自愿参加 | 骨架与既有工程测试不计作完整课程已经交付；L16 资产可选 |

估计按工作量，不等于已经投入的人日；独立试学者时间单列。阶段 A–F 的 24–40 人日是按时间分段的总估计，上表是按优先级拆分的另一种视角，不能把两表相加；P0 实耗接近 40 人日就停止 P1。团队不超过八人，角色可由少数人兼任，实际认领人、兼任边界与备份人须登记；无人接手的职责标为待认领，不能虚设负责人。若实际只有一两名开发者，P0 聚焦入口、核心三课和两位试学者；技术性能调优和多请求流水不占用竞赛教学预算，除非阻断既有证据。

## 12. 赛后 90 天社区路线

第 1–30 天目标是解决试学失败最多的入口、术语和 checker 问题，发布可标记的工程/课程双轨版本，公开每课预计时间与机器需求。第 31–60 天优先完成 P1 L04/L07/L09 的独立试学，并开放带复现模板的 issue、课程勘误和小型贡献任务；每课仍需负向测试与非作者证据。第 61–90 天按前置关系推进 P2：先补 L01/L02/L06/L08/L10，再完善 L11–L14 与可选 L16，必要时延续到 90 天之后；试点邀请与复盘以实际参与为准。十六课的完整发布不限定 90 天完成。

路线评估以新用户首跑成功率、实验完成证据、问题关闭时长、有效贡献者数量和版本回归稳定性为主，不虚构 star、学生或企业采用。若模型资产让参与门槛过高，先验收已完成的无模型课程，再把 L16 Qwen 作为可选高阶模块维护；L01–L15 无模型仍是规划目标。原工程路线中的阶段五/六多请求、Collective、Peer 与 RDMA 任务继续推进，其中阶段六的无 RNIC 确定性 RDMA 模型也非可选项；竞赛教学交付不以这些任务完成为前提，软件模型不等同硬件 RDMA。项目的竞争力需由可读、可改、可测、能解释失败的 GPU 执行/内存/多设备路径和非作者学习证据来证明。
