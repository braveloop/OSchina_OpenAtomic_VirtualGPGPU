# OSCHINA OpenAtomic VirtualGPGPU 开源项目学习文档

[![Project docs: 15 chapters](https://img.shields.io/badge/Project%20docs-15%20chapters-2ea44f)](manuscripts/start.md) [![License: AGPL-3.0](https://img.shields.io/badge/license-AGPL--3.0-blue)](LICENSE) [![Star on Gitee](https://img.shields.io/badge/Star-Gitee?logo=gitee&style=social)](https://gitee.com/bravexyz/OSchina_OpenAtomic_VirtualGPGPU)

**简体中文** · [从这里开始](#从这里开始) · [15 章教程](manuscripts/start.md) · [本地阅读](#本地阅读) · [内容目录](#内容目录) · [系统架构与驱动栈](#系统架构与驱动栈) · [配套计算与实验](#配套计算与实验) · [本地构建](#本地构建) · [仓库结构](#仓库结构)

这个工程从 2026 QEMU Camp GPGPU 实验发展而来。在一台 x86-64 Linux 主机上运行 QEMU 10.2.50，模拟一块 RISC-V 开发板、一块 NVMe 盘和六张 PCIe GPGPU。客体使用 Linux 6.18，每张卡有 4 GiB 显存。没有物理独立显卡也可以运行。

第一次看代码建议跟着两件事走。先跟着[启动链与固件交接](manuscripts/01-boot.md)看固件选槽、加载镜像和两阶段 init，直到六张卡就绪、系统写回启动成功。再跟着一笔向量加，看应用给出的地址怎样变成设备命令，最后一个线程又怎样把 31 和 63 相加得到 94。

## 从这里开始

### 1. 在宿主机编译和启动

按[首页的构建步骤](manuscripts/start.md)安装依赖，在仓库根目录执行下列命令。仓库包含 [U-Boot 2025.10](u-boot-2025.10/)、[Linux 6.18](linux-6.18/) 和 [QEMU 10.2.50](qemu-10.2.50/) 的源码。首次构建还会下载并校验 BusyBox 和 avbtool。

```bash
JOBS=8 make all
make run
```

### 2. 在客体里检查设备和结果

等串口打印 `Run tgpu-vec-add` 并出现 shell 提示符，再输入下列命令。前两次用同一张卡比较两种内存访问方式，最后一次换卡。最后一行关闭虚拟机。

```sh
ls /dev/accel/
tgpu-vec-add 0
tgpu-vec-add 0 managed
tgpu-vec-add 5
poweroff -f
```

[测试程序](tests/linux/vec_add.c) 把卡号加到 A 里。第 `i` 个线程应算出 `3 × i + 卡号 + 1`。程序检查全部 32 个元素后，才打印首尾两项。

```text
accel0 dma RV32 vec_add: 32/32 lanes, C[0]=1 C[31]=94
accel0 managed RV32 vec_add: 32/32 lanes, C[0]=1 C[31]=94
accel5 dma RV32 vec_add: 32/32 lanes, C[0]=6 C[31]=99
```

## 本地阅读

在仓库中直接打开[教程首页](manuscripts/start.md)，或在宿主机执行 `python3 website/build_site.py --serve`，用浏览器访问 <http://127.0.0.1:8000/>。首次构建网站需要 Python 3.11 或 3.12、`python3-venv` 和网络，依赖安装到 `build/book-venv/`。只读教程无需编译内核。

已在本机预览时，修改正文后执行 `python3 website/build_site.py` 更新 `build/book-site/`，刷新原页面即可。若需另选端口，启动预览时加 `--port 8001`。

## 内容目录

| 章节 | 设计问题 |
| --- | --- |
| [第01章　启动链与固件交接](manuscripts/01-boot.md) | 从复位向量到六卡就绪，哪个阶段在运行？下一阶段依赖什么？ |
| [第02章　Security · 安全启动、版本约束与故障验证](manuscripts/02-security.md) | 谁授权了下一阶段的公钥？如何从拒绝记录区分镜像损坏、版本不符和运行时校验失败？ |
| [第03章　U-Boot、A/B 选槽与系统装载](manuscripts/03-u-boot.md) | 启动盘还没有驱动时谁来读盘？一次失败怎样改变下次选择？ |
| [第04章　Linux 内核启动与两阶段 init](manuscripts/04-linux.md) | 内核怎样接管四个 hart、发现启动盘，并让 PID 1 切到可信根目录？ |
| [第05章　NVMe 控制器与虚拟盘模拟](manuscripts/05-nvme.md) | 从读取 misc 的 1 KiB 请求看队列、DMA、后端文件和完成通知。 |
| [第06章　PCIe 拓扑、枚举与 BAR](manuscripts/06-pcie.md) | 主桥和端点如何分别匹配？CPU 写下一个地址，哪张卡会响应？ |
| [第07章　IOMMU、设备身份与地址隔离](manuscripts/07-iommu.md) | 从固件临时映射到 Linux 翻译域，对照 Arm SMMU 理解设备访存。 |
| [第08章　PCIe DMA 与主存生命周期](manuscripts/08-dma.md) | 从一次跨页拷贝看固定页、分段、可见性和出错后的资源释放。 |
| [第09章　GPU 命令环、Fence 与故障恢复](manuscripts/09-ring.md) | 一笔命令什么时候能执行、何时算成功、复位后谁来收尾？ |
| [第10章　GPUVM 与 Managed 内存](manuscripts/10-gpuvm.md) | 从两个相同的 GPUVA 到一次可恢复缺页，追踪数据在哪一侧有效。 |
| [第11章　Runtime、Stream 与 Event](manuscripts/11-runtime.md) | 用两条流完成一次向量加，区分入队、依赖满足和硬件完成。 |
| [第12章　SIMT 执行与 Warp 调度](manuscripts/12-simt.md) | 从一条 RV32 指令看线程分歧、跨线程通信和访存等待。 |
| [第13章　SIMD、AVX2 与 Host Fast](manuscripts/13-simd.md) | 宿主 CPU 如何一次累加 64 列？批量提交又节省了哪部分时间？ |
| [第14章　Trace 与性能定位](manuscripts/14-trace.md) | 把一次缺页的客体时间、宿主时间和模型周期对应到同一条命令。 |
| [第15章　Qwen2 推理与六卡实验](manuscripts/15-inference.md) | 追踪一个 token 在 24 层间的数据流，复算输出、提交次数和吞吐。 |

## 系统架构与驱动栈

### 1. 上电后谁先运行

1. **创建机器**　[virt.sh](platform/qemu/virt.sh) 在 PCIe 根总线上接入 IOMMU 和七个根端口。前六个端口各接一张 GPU，`00:09.0` 单独连接 NVMe 启动盘。构建设备树时使用相同的拓扑。
2. **准备固件**　[BootROM](platform/boot/bootrom/auth.c) 检查 OTP 和 NOR 中的启动包，验证 SE。SE 准备 PM、SPL 和固件 FIT。SPL 验证后，经 OpenSBI 进入 U-Boot。
3. **选择系统**　[S1](platform/boot/s1/tgpu_boot.c) 先[初始化存储端口](platform/boot/s1/storage.c)，给 `07:00.0` 配置临时 DMA 映射，再从 NVMe 的 `misc` 选择启动槽，验证并启动 [S2](platform/boot/s2/loader.c)。后者校验操作系统镜像，准备内核、ramdisk 和设备树。S1 等 NVMe 停机，撤销总线主控权限和临时映射后才进入 Linux。
4. **挂载根目录**　[首阶段 init](platform/linux/initramfs/init) 对照启动时传入的摘要，在 `super` 中找到 system、vendor、product，建立带 dm-verity 校验的映射并切换根目录。

### 2. Linux 怎么找到六张卡

第一次匹配在平台总线上完成。[通用主桥驱动](linux-6.18/drivers/pci/controller/pci-host-generic.c) 匹配设备树的 `pci-host-ecam-generic`，PCI 核心通过 ECAM 扫描根总线和下游端点，为各个 BAR 分配地址。

第二次匹配发生在 PCI 总线上。每个 `1234:1337` 端点都能命中 [TGPU 驱动](linux-6.18/drivers/gpu/tgpu/tgpu_drv.c) 的设备表。`tgpu_probe` 检查 DMA 域、映射窗口、验证 RV32 程序、申请四个 MSI-X 向量并配置两条命令环，再注册 DRM Accel 节点。[第二阶段 init](platform/linux/rootfs/init) 检查六个节点后才确认本次启动成功。

### 3. 一次向量加如何经过软件和设备

下面四行来自 [vec_add.c](tests/linux/vec_add.c)。运行到这里时，upload 流已接收 A、B 和参数表三笔上传。

```c
TRY(tgpuEventRecord(c, ready, upload));
TRY(tgpuStreamWaitEvent(c, compute, ready, 0));
TRY(tgpuLaunchKernel(c, compute, GPU_KERNEL_VEC_ADD, buffers[3], 0, grid, block, 0));
TRY(tgpuMemcpyAsync(c, buffers[2], 0, sum, sizeof(sum), TGPU_MEMCPY_DEVICE_TO_HOST, compute));
```

1. [Runtime](userspace/libtgpu/tgpu.c) 让 `ready` 记住上传流的第 3 项，compute 在这项结束后才启动计算。此后追加的第 4 项不改变这次等待。
2. [Linux 驱动](linux-6.18/drivers/gpu/tgpu/tgpu_queue.c) 收到 ioctl，检查参数，生成命令和 Fence。经 BAR2 写槽，再经 BAR0 更新队尾，最后写 BAR4 通知设备。
3. [QEMU](qemu-10.2.50/hw/gpgpu/gpgpu.c) 取出计算命令。[解释器](qemu-10.2.50/hw/gpgpu/gpgpu_core.c) 执行 [RV32 程序](firmware/rv32/vec_add.S)。每个线程有自己的 PC 和寄存器，第 31 个线程在三个数组中的偏移都是 124 字节。
4. 设备发布完成序号。[中断函数](linux-6.18/drivers/gpu/tgpu/tgpu_irq.c) 确认来源，唤醒等待者。驱动核对复位代次、错误和完成序号，通知 Fence。计算流接着下载 C，应用等下载成功才检查结果。

## 内存管理与多设备执行

- **主存**　普通上传前，[内核](linux-6.18/drivers/gpu/tgpu/tgpu_mem.c)固定用户页，调用 DMA API 取得当前卡可用的地址。IOMMU 检查设备访问权限。任务结束或设备可靠停机后，内核解除映射并归还用户页。
- **显存**　每个 Context 有独立的[两级页表](linux-6.18/drivers/gpu/tgpu/tgpu_gpuvm.c)。[GPUVM](qemu-10.2.50/hw/gpgpu/gpgpu_vm.c) 以 64 KiB 为单位翻译地址并核对访问权限。两个 Context 中相同的 GPU 地址可以落到不同的显存页。
- **Managed**　GPU 第一次访问未驻留页时，[等待线程](linux-6.18/drivers/gpu/tgpu/tgpu_fault.c)用 BAR0 直接 DMA 搬入一页，更新映射并应答。应用显式回读时，驱动先把有关页面恢复到主存。
- **并发**　每张卡有 Compute 和 Copy 两条环，各 64 槽。应用可以异步入队，Linux 驱动按卡串行处理请求。不同卡可并发工作。跨卡读写同一份数据仍要安排先后顺序。

## 接口范围

应用包含 [tgpu.h](userspace/include/tgpu.h)。查 ioctl 数据结构看 [tgpu_uapi.h](userspace/include/abi/tgpu_uapi.h)，查设备寄存器和命令看 [gpgpu_abi.h](userspace/include/abi/gpgpu_abi.h)。接口调用顺序和出错处理从[第 11 章](manuscripts/11-runtime.md)开始。

| 功能 | 常用接口 |
| --- | --- |
| 选卡与 Context | `tgpuContextCreateOnDevice`、`tgpuContextSetCurrent`、`tgpuContextDestroy` |
| 显存与映射 | `tgpuMalloc`、`tgpuManagedAlloc`、`tgpuVmBind`、`tgpuFree` |
| 拷贝与计算 | `tgpuMemcpyAsync`、`tgpuCopyDeviceAsync`、`tgpuLaunchKernel` |
| 流与事件 | `tgpuStreamCreate`、`tgpuEventRecord`、`tgpuStreamWaitEvent`、`tgpuEventQuery` |
| 查询与同步 | `tgpuStreamQuery`、`tgpuStreamSynchronize`、`tgpuDeviceSynchronize` |
| 模型与性能统计 | `tgpuMapModel`、`tgpuLaunchFastBatchAsync`、`tgpuGetPerf` |

## 配套计算与实验

在宿主仓库根目录按需执行。除 `make bench` 外，以下实验均可在没有模型权重的环境下完成。

| 命令 | 实验内容 | 对照材料 |
| --- | --- | --- |
| `make qtest` | 单独测试 QEMU 设备、IOMMU、SIMT 与 Trace 异常处理 | [设备用例](qemu-10.2.50/tests/qtest/gpgpu-test.c) |
| `make test` | 启动 Linux，检查六卡计算、VM_BIND、Managed 缺页与空闲单卡 FLR 后复用 | [集成测试](tests/linux/check.py) |
| `make security` | 在临时镜像中修改签名、版本和根文件系统等，检查拒绝与回退行为 | [S1–S10 测试矩阵](manuscripts/02-security.md) |
| `make trace` | 采集六次普通向量加和一次 Managed 向量加 | [采集与导出](manuscripts/14-trace.md) |
| `make bench` | 用相同输入运行 Qwen2 单卡和六卡分层推理，逐项核对输出 token | [模型资产](manuscripts/15-inference.md) |

### 1. 用 Trace 找一笔慢任务

从 `build/linux-stack/trace/capture-*/` 中取同一轮的 `guest.ftrace` 和 `perfetto.json`。先在 Timeline 上找到入队、门铃、执行和完成。若时间消耗在 RV32 计算中，再用 Cycle Trace 查看哪条指令在等寄存器。模型周期如何换算，以及怎样避免把两条环的序号混在一起，见[第 14 章](manuscripts/14-trace.md)。

### 2. 比较单卡和六卡推理

按[模型准备说明](model-assets/README.md)完成文件校验，再运行 `make bench`。Qwen2-0.5B-Instruct FP32 使用 [Host Fast](qemu-10.2.50/hw/gpgpu/gpgpu_fast.c) 的宿主 C 算子。支持 AVX2 时，矩阵向量乘法可走向量化路径。单卡把 219 个算子分成四组。六卡各存连续四层，同一个输入逐卡传递隐藏向量。

在 i9-14900KF 上，标准测例两次默认分块的单卡解码记录为 15.47 和 14.07 token/s，六卡为 14.29 token/s。该数值只统计首个输出之后的 31 步。比较性能时先核对输入、生成长度、提交方式及宿主机。详见[计时与历史记录](manuscripts/15-inference.md)。

## 本地构建

首次使用 `make all`。增量开发时按改动范围选择下面一条命令。**重建镜像会重建 NVMe 盘和 A/B 记录**。要保留当前环境，可用 `OUT` 指定独立构建目录，见[构建说明](manuscripts/start.md)。

```bash
make kernel uboot image # 从旧版系统 FIT 迁移到分阶段启动，先备份开发盘
make uboot image        # U-Boot、SPL、S1，或将旧的直连 NVMe 镜像迁移至独立端口（先备份开发盘）
make kernel image       # Linux 内核、TGPU 驱动或内核配置
make qemu image         # QEMU 设备模型或 PCIe 拓扑
make image              # 用户库、测试程序或 RV32 汇编
make qemu kernel image  # 设备与驱动共用的命令格式
```

## 仓库结构

查启动代码时，先看 `platform/boot/` 下的各阶段固件，再到 [U-Boot 板级目录](u-boot-2025.10/board/emulation/qemu-riscv/) 看 S1 命令如何接入。Linux 配置和两段 init 在 `platform/linux/`。制盘与签名工具在 `platform/images/` 和 `platform/security/`。按一次任务找文件，先查 `userspace/`，再查 `linux-6.18/drivers/gpu/tgpu/`，最后到 `qemu-10.2.50/hw/gpgpu/` 看设备执行。`build/` 保存构建副本、开发密钥、镜像和日志。

终端运行 `make where` 可以查看下方索引。加上 `TOPIC=S2`、`TOPIC=缺页` 或 `TOPIC=tgpu_submit` 可以按阶段、现象或函数名查找位置。`make help` 列出常用目标。

<!-- source-index -->
| 模块 | 要找的代码 | 源码入口 |
| --- | --- | --- |
| 构建 | 编译目标、交叉工具链和打包 | [Makefile](Makefile) · [tgpu-linux.sh](scripts/tgpu-linux.sh) · [env.sh](platform/env.sh) |
| 启动 | QEMU virt 设备树、PCIe 拓扑、NVMe 与 OTP | [virt.sh](platform/qemu/virt.sh) · [virt.c](qemu-10.2.50/hw/riscv/virt.c) |
| 启动 | BROM 复位入口、信任根、GBI 验签 | [_start](platform/boot/bootrom/start.S) · [authenticate](platform/boot/bootrom/auth.c) |
| 启动 | SE 内存检查与 PM 多核放行 | [se_main](platform/boot/early/se.c) · [pm_main](platform/boot/early/pm.c) |
| 启动 | U-Boot 默认配置、板级选项、S1 编译入口 | [qemu-riscv64_spl_defconfig](u-boot-2025.10/configs/qemu-riscv64_spl_defconfig) · [Kconfig](u-boot-2025.10/board/emulation/qemu-riscv/Kconfig) · [Makefile](u-boot-2025.10/board/emulation/qemu-riscv/Makefile) |
| 启动 | SPL 验证 OpenSBI、U-Boot 和控制树 | [spl_load_simple_fit](u-boot-2025.10/common/spl/spl_fit.c) · [firmware.its](platform/boot/spl/firmware.its) |
| 启动 | 启动盘 PCIe 复位、BAR、IOMMU、NVMe 交接 | [tgpu_storage_start](platform/boot/s1/storage.c) · [tgpu_storage_stop](platform/boot/s1/storage.c) |
| 启动 | S1 选择 A/B、写 misc、验证 S2、串口恢复 | [do_tgpu_boot](platform/boot/s1/tgpu_boot.c) · [tgpu_select](platform/boot/include/slot.h) |
| 启动 | S2 请求 AVB 校验、拼装内核与 bootconfig | [s2_main](platform/boot/s2/loader.c) · [loader.h](platform/boot/include/loader.h) · [s2.its](platform/boot/s2/s2.its) |
| 镜像 | NOR 签名、GPT 分区、AVB 和 super | [tgpu-sign.py](platform/security/tgpu-sign.py) · [image.py](platform/images/image.py) |
| Linux | 内核配置、RISC-V 入口、内核初始化 | [virt.config](platform/linux/virt.config) · [head.S](linux-6.18/arch/riscv/kernel/head.S) · [start_kernel](linux-6.18/init/main.c) |
| Linux | 首阶段 init、dm-linear 和 dm-verity | [/init](platform/linux/initramfs/init) · [map_partition](platform/linux/initramfs/verity.c) |
| Linux | 切根后的模块加载、六卡检查、启动确认 | [/sbin/init](platform/linux/rootfs/init) · [boot-ok.c](platform/linux/rootfs/boot-ok.c) |
| Linux | PCIe 主桥、RISC-V IOMMU 与 NVMe 驱动 | [pci-host-generic.c](linux-6.18/drivers/pci/controller/pci-host-generic.c) · [iommu-pci.c](linux-6.18/drivers/iommu/riscv/iommu-pci.c) · [pci.c](linux-6.18/drivers/nvme/host/pci.c) |
| 用户态 | Runtime API、Context、Stream、Event | [tgpu.h](userspace/include/tgpu.h) · [tgpuLaunchKernel](userspace/libtgpu/tgpu.c) |
| 接口 | ioctl 与设备命令格式、Trace 记录 | [tgpu_uapi.h](userspace/include/abi/tgpu_uapi.h) · [gpgpu_abi.h](userspace/include/abi/gpgpu_abi.h) · [gpgpu_trace.h](userspace/include/abi/gpgpu_trace.h) |
| KMD | PCI 绑定、硬件初始化和 GPU 固件验签 | [tgpu_probe](linux-6.18/drivers/gpu/tgpu/tgpu_drv.c) · [tgpu_init_hw](linux-6.18/drivers/gpu/tgpu/tgpu_hw.c) · [tgpu_fw.c](linux-6.18/drivers/gpu/tgpu/tgpu_fw.c) |
| KMD | Context、显存 BO、DMA 和 GPUVM 页表 | [tgpu_open](linux-6.18/drivers/gpu/tgpu/tgpu_ctx.c) · [tgpu_memory](linux-6.18/drivers/gpu/tgpu/tgpu_mem.c) · [tgpu_bind](linux-6.18/drivers/gpu/tgpu/tgpu_gpuvm.c) |
| KMD | Ring 提交、Fence、中断、Managed 缺页与复位 | [tgpu_submit](linux-6.18/drivers/gpu/tgpu/tgpu_queue.c) · [tgpu_irq](linux-6.18/drivers/gpu/tgpu/tgpu_irq.c) · [tgpu_fault](linux-6.18/drivers/gpu/tgpu/tgpu_fault.c) |
| QEMU | PCIe 设备创建、BAR 回调、DMA 与 GPUVM 缺页 | [gpgpu_realize](qemu-10.2.50/hw/gpgpu/gpgpu.c) · [vm_translate_page](qemu-10.2.50/hw/gpgpu/gpgpu_vm.c) |
| QEMU | RV32 SIMT、Warp 调度与 Host Fast | [gpgpu_core_start_kernel](qemu-10.2.50/hw/gpgpu/gpgpu_core.c) · [gpgpu_fast_start_kernel](qemu-10.2.50/hw/gpgpu/gpgpu_fast.c) |
| 算子 | GPU 向量加和矩阵乘法汇编 | [vec_add.S](firmware/rv32/vec_add.S) · [gemm.S](firmware/rv32/gemm.S) |
| Trace | 设备记录、Linux 事件与 Perfetto 导出 | [gpgpu_trace.c](qemu-10.2.50/hw/gpgpu/gpgpu_trace.c) · [tgpu_trace.h](linux-6.18/drivers/gpu/tgpu/tgpu_trace.h) · [merge-linux-trace.py](scripts/trace/merge-linux-trace.py) |
| 测试 | 启动安全、六卡向量加与内存测试 | [check.py](tests/linux/check.py) · [vec_add.c](tests/linux/vec_add.c) · [memory.c](tests/linux/memory.c) |
| Qwen | 权重准备、分片和端到端推理 | [prepare-qwen-assets.py](scripts/model/prepare-qwen-assets.py) · [prepare-qwen-shards.sh](scripts/model/prepare-qwen-shards.sh) · [qwen.c](tests/linux/qwen.c) |
| 教程 | 15 章正文、网站构建与源码核对 | [start.md](manuscripts/start.md) · [build_site.py](website/build_site.py) · [check_sources.py](website/check_sources.py) |
<!-- /source-index -->

## 参与贡献

教程正文只在 `manuscripts/` 维护。修改实现时同步检查设计说明和实验数据，运行 `python3 website/check_sources.py` 核对章节和链接。章节顺序由 [start.md](manuscripts/start.md) 统一管理。

反馈问题请在 [Gitee](https://gitee.com/bravexyz/OSchina_OpenAtomic_VirtualGPGPU/issues) 附上版本、复现命令、预期结果和第一处异常日志。希望补充测试时，可以从[尚未覆盖的场景](manuscripts/15-inference.md)选一项。

## 许可

项目许可见 [GNU Affero General Public License v3.0](LICENSE)。Linux、QEMU、驱动和其他组件沿用各自的许可声明。权重和分词器的使用与分发条件见[模型许可](model-assets/LICENSE.Qwen2-0.5B-Instruct)。
