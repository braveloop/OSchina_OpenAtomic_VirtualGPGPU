# OSCHINA OpenAtomic VirtualGPGPU 开源项目学习文档

[![Project docs: 15 chapters](https://img.shields.io/badge/Project%20docs-15%20chapters-2ea44f)](manuscripts/start.md) [![License: AGPL-3.0](https://img.shields.io/badge/license-AGPL--3.0-blue)](LICENSE) [![Star on Gitee](https://img.shields.io/badge/Star-Gitee?logo=gitee&style=social)](https://gitee.com/bravexyz/OSchina_OpenAtomic_VirtualGPGPU)

**简体中文** · [核心代码重写清单](#核心代码重写清单) · [从这里开始](#从这里开始) · [15 章教程](manuscripts/start.md) · [本地阅读](#本地阅读) · [内容目录](#内容目录) · [系统架构与驱动栈](#系统架构与驱动栈) · [配套计算与实验](#配套计算与实验) · [本地构建](#本地构建) · [仓库结构](#仓库结构)

这个工程从 2026 QEMU Camp GPGPU 实验发展而来。在一台 x86-64 Linux 主机上运行 QEMU 10.2.50，模拟一块 RISC-V 开发板、一块 NVMe 盘和六张 PCIe GPGPU。客体使用 Linux 6.18，每张卡有 4 GiB 显存。没有物理独立显卡也可以运行。

第一次看代码建议跟着两件事走。先跟着[启动链与固件交接](manuscripts/01-boot.md)看固件选槽、加载镜像和两阶段 init，直到六张卡就绪、系统写回启动成功。再跟着一笔向量加，看应用给出的地址怎样变成设备命令，最后一个线程又怎样把 31 和 63 相加得到 94。

## 从这里开始

### 1. 在宿主机编译和启动

按[首页的构建步骤](manuscripts/start.md)安装依赖，在仓库根目录执行下列命令。仓库包含 [U-Boot 2025.10](u-boot-2025.10/)、[Linux 6.18](linux-6.18/) 和 [QEMU 10.2.50](qemu-10.2.50/) 的源码。首次构建还会下载并校验 BusyBox 和 avbtool。

```bash
JOBS=8 make all
make run
```

`make run` 先显示 **SE 串口**的 BROM、SE、PM 日志。出现 `[SE → AP]` 后，同一终端继续打印 U-Boot SPL、OpenSBI、U-Boot 和 Linux 的日志。首条串口记录给出 UTC 起始时间，每行左侧显示从这时起经过的秒数，切换串口时连续计时。

开发镜像默认用 `DEBUG`。例如 `[0.000000s] [SE] [DEBUG] [BROM]` 依次表示启动秒数、串口、级别和模块。想保留每个 Linux 初始化函数的返回值和耗时，省去入口记录，用 `make run LOG_LEVEL=NORMAL`。只看常规信息、警告和错误，用 `make run LOG_LEVEL=INFO`。

**Linux 已就绪** 时，终端给出启动总耗时。开发镜像等你按一次 Enter 才显示 `~ #`，这段等待不计入启动时间。进入命令行后，提示符和命令输出保持原样。启动时提前按的键会丢弃。

正常关机用 `poweroff -f`。只有客体卡死、停在固件或无法使用 Shell 时，才用 `Ctrl+]` 强制结束这次虚拟机。两路原始日志分别存放在 `build/linux-stack/boot-logs/latest/`。详见[控制台与故障判断](manuscripts/01-boot.md)。

```bash
make boot-time      # 从首条串口记录开始，查看关键阶段相对时间
make boot-log       # 合并最近一次启动的 SE / AP 日志
make boot-status    # 查看固件包、系统槽、两路非空行数和启动耗时
make boot-log LOG_LEVEL=TRACE UART=se  # 包含开发固件写出的跟踪记录
make boot-log LOG_LEVEL=WARN           # 复盘警告和错误
make boot-live      # 另开终端实时查看两路输出，Ctrl+C 停止查看
make boot-live UART=se  # 仅看 SE 口，UART=ap 仅看 AP 口
```

`make boot-live` 会自动跟随下一次启动。要复盘某一次测试，可指定日志目录，如 `make boot-status BOOT_DIR=build/linux-stack/test-logs/linux/latest`。

`LOG_LEVEL` 只过滤宿主显示。开发镜像记录的寄存器、队列和验签细节可以在启动后回放。量产模式关闭新增的开发调试输出和 Shell，`TRACE` 也无法开启它们。旧镜像升级到本版日志需要 `JOBS=8 make kernel uboot image`，尚未支持双串口时先执行 `make qemu`。**重建镜像会重新制盘**，有数据要保留时请另设 `OUT` 运行 `make all`。

### 2. 在 Linux 命令行里和 Qwen 对话

宿主机按[模型准备说明](model-assets/README.md)备好权重后，执行 `make run`。六张卡随 Linux 初始化，系统就绪后按 Enter，在 `~ #` 下选一条命令。

- 输入 `qwen tgpu=1`，卡 0 计算全部 24 层。
- 输入 `qwen tgpu=6`，每张卡依次计算连续的 4 层。

出现 `You >` 就能直接输入中文或英文，自由提问和追问。`/clear` 清空对话上下文，`/exit` 返回 Linux。换卡时先退出再输入另一条命令，无需重启。每次运行 `qwen` 都开启新对话。问答会出现在宿主的 AP 串口日志中。

`make bench` 单独保留固定输入和逐 token 验收。普通对话走[客体命令行](userspace/qwen/chat.c)和[分词器](userspace/qwen/tokenizer.c)。两条路径共用[推理引擎](userspace/qwen/inference.c)。详见[第 15 章](manuscripts/15-inference.md)。

### 3. 在客体里检查设备和结果

在客体的 `~ #` 提示符下输入下列命令。前两次用同一张卡比较两种内存访问方式，最后一次换卡。最后一行关闭虚拟机。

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

**从开机到进入 Shell。** [启动链](manuscripts/01-boot.md)先给出每一次控制权交接的位置。[Security](manuscripts/02-security.md)解释下一阶段的镜像凭什么能执行。[U-Boot](manuscripts/03-u-boot.md)沿一份开发盘追踪选槽与回退。[Linux](manuscripts/04-linux.md)接着讲内核如何接管设备、挂载可信根目录，最后确认这次启动。

**从读盘到上传数组。** [NVMe](manuscripts/05-nvme.md)跟踪读取 `misc` 的 1 KiB 请求。[PCIe](manuscripts/06-pcie.md)解释 CPU 写门铃时哪个端点会响应。[IOMMU](manuscripts/07-iommu.md)换到设备一侧，计算控制器能写入哪一页主存。换成 GPU 上传数组，[DMA](manuscripts/08-dma.md)再说明用户页何时可以归还。

**从命令提交到拿回结果。** 在[命令环](manuscripts/09-ring.md)里找到这笔 Copy 的序号，接着用 [GPUVM](manuscripts/10-gpuvm.md) 追踪两个 Context 里相同的地址。回到应用，[Runtime](manuscripts/11-runtime.md)解释为什么流间要记录事件。[SIMT](manuscripts/12-simt.md)和 [SIMD](manuscripts/13-simd.md)分别说明向量加和矩阵投影走了哪条执行路径。

**从时间线到一次对话。** [Trace](manuscripts/14-trace.md)把提交、缺页、重试和完成关联起来。[Qwen2 推理](manuscripts/15-inference.md)从自由问答进入 24 层模型，算清楚六卡多出来的提交次数，以及首字等待和连续解码该怎样分别计时。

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

以向量加为例，`tgpuContextCreateOnDevice` 选定一张卡。应用用 `tgpuMalloc` 或 `tgpuManagedAlloc` 准备数组，需要调整权限时再用 `tgpuVmBind`。两条流由 `tgpuStreamCreate` 建立。上传流用 `tgpuMemcpyAsync` 接收数据，`tgpuEventRecord` 记下要等到哪一步。计算流通过 `tgpuStreamWaitEvent` 等到输入可读后执行 `tgpuLaunchKernel`。

要让 CPU 看见结果，还要等下载完成。`tgpuEventQuery` 检查记录时的进度，`tgpuStreamQuery` 查看当前流。只需等一条流时用 `tgpuStreamSynchronize`，等待范围需要覆盖当前上下文时再用 `tgpuDeviceSynchronize`。确认最后一次访问结束后才能 `tgpuFree`，最后调用 `tgpuContextDestroy`。同卡显存对象之间的拷贝另有 `tgpuCopyDeviceAsync`。

Qwen 用 `tgpuMapModel` 映射预载权重，`tgpuLaunchFastBatchAsync` 提交一批算子。对照计算前后的 `tgpuGetPerf` 计数，就能检查同一次生成到底执行了多少项计算、写过几次门铃。

## 核心代码重写清单

**写 GPU 驱动和设备模型，只需打开两个目录。** 沿一条命令读源码时，从驱动提交读到设备接收，再回到驱动看完成处理。

- [`linux-6.18/drivers/gpu/tgpu/`](linux-6.18/drivers/gpu/tgpu/)　从 [`tgpu_probe`](linux-6.18/drivers/gpu/tgpu/tgpu_drv.c) 看驱动如何接管设备。提交看 [`tgpu_issue`](linux-6.18/drivers/gpu/tgpu/tgpu_queue.c)，中断看 [`tgpu_irq`](linux-6.18/drivers/gpu/tgpu/tgpu_irq.c)。[Kbuild](linux-6.18/drivers/gpu/tgpu/Kbuild) 列出参与编译的驱动文件。
- [`qemu-10.2.50/hw/gpgpu/`](qemu-10.2.50/hw/gpgpu/)　从 [`gpgpu_realize`](qemu-10.2.50/hw/gpgpu/gpgpu.c) 看设备如何创建。提交后从同文件的 `gpgpu_doorbell_write` 跟进命令环。设备侧的 GPUVM、SIMT、Host Fast 和 Trace 都在这里，参与编译的 C 文件见 [meson.build](qemu-10.2.50/hw/gpgpu/meson.build)。

`make core` 只列本次选定的重写范围。平台适配、共享 ABI 和测试继续由各自的子系统维护，位置见[仓库结构](#仓库结构)。

```bash
make core                  # 全部 28 个文件的路径、函数区间与当前行数
make core TOPIC=linux      # 只看 TGPU 驱动重写范围
make core TOPIC=qemu       # 只看 GPGPU 设备模型重写范围
make core TOPIC=platform   # 包括 platform/qemu 和 platform/linux
make core TOPIC=09-simt    # 只看 SIMT 调度和向量加
```

- [platform](platform/)（1686 行）　虚拟机拓扑、BootROM、SE/PM、NVMe 授权、S1/S2、两段 init 和启动确认。
- [Linux TGPU](linux-6.18/drivers/gpu/tgpu/)（1348 行）　项目接入的 DRM Accel 驱动。PCI、NVMe 和 DMA 通用接口沿用 Linux，另有 [RISC-V IOMMU 适配](linux-6.18/drivers/iommu/riscv/iommu.c)。
- [QEMU GPGPU](qemu-10.2.50/hw/gpgpu/)（2700 行）　在训练营 PCI 设备、RV32 和 Host Fast 基础上扩展双环与调度。新增 GPUVM 和 Trace，本次保留 Trace 实现。
- [用户库](userspace/libtgpu/tgpu.c) 与 [向量加](firmware/rv32/vec_add.S)（524 行）　用两个 Stream 验证上传、事件依赖、计算和回读。

6258 行是选定版本的练习量，含空行、注释和已有实现。需要查项目改动时，可用 `git diff --stat 0ad47dc6a:camp-rvosgpgpu/hw/gpgpu HEAD:qemu-10.2.50/hw/gpgpu` 对照最初导入的设备。Linux 源码和 TGPU 驱动在同一次提交中引入，核对内核改动需另对照 [Linux v6.18](https://github.com/torvalds/linux/tree/v6.18)。

<details>
<summary>展开 10 步重写清单、QEMU 函数区间和分阶段验收方法</summary>

### 1 按什么顺序写

先跑通固件读盘和系统启动，再跟着一笔向量加从驱动走到设备。表内链接直达编译使用的原文件。26 个文件整份重写，`gpgpu.c` 和 `gpgpu_core.c` 只写下面列出的函数区间，行号包含首尾。

<!-- rewrite-index -->

| 步骤 | 目标与检查点 | 源码与行数 |
| --- | --- | --- |
| 01-boot | 虚拟板与固件 · 420 行。主 hart 先验证镜像，内存检查和装载成功后才放行其他 hart | [virt.sh](platform/qemu/virt.sh) 77、[start.S](platform/boot/bootrom/start.S) 25、[auth.c](platform/boot/bootrom/auth.c) 266、[se.c](platform/boot/early/se.c) 39、[pm.c](platform/boot/early/pm.c) 13 |
| 02-loader | NVMe 与 A/B · 905 行。S1 让启动盘获得 DMA 权限，写回选槽记录，验证并调用 S2。交给 Linux 前确认 NVMe 停机和 DMA 授权已撤销 | [storage.c](platform/boot/s1/storage.c) 293、[slot.h](platform/boot/include/slot.h) 61、[tgpu_boot.c](platform/boot/s1/tgpu_boot.c) 428、[loader.c](platform/boot/s2/loader.c) 123 |
| 03-init | Linux 接管 · 361 行。只挂载选中槽的受保护分区。六张卡就绪后核对槽号、版本和序号，再写成功回执 | [initramfs/init](platform/linux/initramfs/init) 51、[initramfs/verity.c](platform/linux/initramfs/verity.c) 228、[rootfs/init](platform/linux/rootfs/init) 39、[rootfs/boot-ok.c](platform/linux/rootfs/boot-ok.c) 43 |
| 04-device | PCIe 设备 · 1192 行。注册 BAR，驱动两条 Ring，分别发布成功和故障状态。复位后旧任务不能提交结果 | [gpgpu.c](qemu-10.2.50/hw/gpgpu/gpgpu.c) 选四段 |
| 05-driver | Linux 驱动接入 · 584 行。PCI 匹配 `1234:1337`，校验 RV32 固件，配置双环、四个 MSI-X 向量与 Accel 节点 | [tgpu.h](linux-6.18/drivers/gpu/tgpu/tgpu.h) 118、[tgpu_drv.c](linux-6.18/drivers/gpu/tgpu/tgpu_drv.c) 355、[tgpu_hw.c](linux-6.18/drivers/gpu/tgpu/tgpu_hw.c) 26、[tgpu_fw.c](linux-6.18/drivers/gpu/tgpu/tgpu_fw.c) 51、[tgpu_irq.c](linux-6.18/drivers/gpu/tgpu/tgpu_irq.c) 34 |
| 06-memory | 主存与显存 · 333 行。两次打开产生不同 Context。申请 65537 字节占两页，其他 Context 不能释放本次分配 | [tgpu_ctx.c](linux-6.18/drivers/gpu/tgpu/tgpu_ctx.c) 56、[tgpu_mem.c](linux-6.18/drivers/gpu/tgpu/tgpu_mem.c) 163、[tgpu_gpuvm.c](linux-6.18/drivers/gpu/tgpu/tgpu_gpuvm.c) 114 |
| 07-gpuvm | 设备地址翻译 · 510 行。同一 GPUVA 在不同 Context 下可以指向不同页。权限变更后，旧的 TLB 翻译失效 | [gpgpu_vm.c](qemu-10.2.50/hw/gpgpu/gpgpu_vm.c) 510 |
| 08-submit | 提交与恢复 · 431 行。发布命令后按引擎和代次确认完成。可恢复缺页要先搬页并更新映射，再用原 token 应答 | [tgpu_queue.c](linux-6.18/drivers/gpu/tgpu/tgpu_queue.c) 289、[tgpu_fault.c](linux-6.18/drivers/gpu/tgpu/tgpu_fault.c) 142 |
| 09-simt | RV32 SIMT · 1031 行。用最小 PC 选 lane，用记分牌检查依赖，阻塞时调度其他 Warp。缺页恢复后重试原访问 | [gpgpu_core.c](qemu-10.2.50/hw/gpgpu/gpgpu_core.c) 选六段 998、[vec_add.S](firmware/rv32/vec_add.S) 33 |
| 10-runtime | 用户态 Runtime · 491 行。上传流记录事件，计算流等该事件再执行。事件记录后追加的工作不扩大本次等待范围 | [tgpu.c](userspace/libtgpu/tgpu.c) 491 |

<!-- /rewrite-index -->

### 2 两个大文件各写哪几段

先沿调用关系读，再按段替换。改写以后，下面的原始行号会移动。`make core` 会重新定位首尾函数，保留函数名即可继续使用。

#### 2.1 QEMU 如何接收一条命令

先写设备创建和复位，再写 BAR 回调，最后写两条环的消费逻辑。把已有的 `gpgpu_ctrl_read`、`gpgpu_ctrl_write` 当成寄存器分发表使用，能省下数百行重复的地址分支。

1. `gpgpu_realize` → `gpgpu_reset`（208 行，见 [1758–1965](qemu-10.2.50/hw/gpgpu/gpgpu.c#L1758-L1965)）。六个实例如何各自拥有显存、中断和执行状态？复位怎样阻止旧 Worker 继续写入？
2. `gpgpu_ring_write`（50 行，见 [1187–1236](qemu-10.2.50/hw/gpgpu/gpgpu.c#L1187-L1236)）。驱动在什么时候可以改环基址和容量？
3. `gpgpu_vram_read` → `gpgpu_kernel_complete`（111 行，见 [1542–1652](qemu-10.2.50/hw/gpgpu/gpgpu.c#L1542-L1652)）。BAR2 读写如何落到显存？BAR4 如何选择要唤醒的引擎？
4. `gpgpu_update_irq` → `gpgpu_dma_start`（823 行，见 [52–874](qemu-10.2.50/hw/gpgpu/gpgpu.c#L52-L874)）。取命令、校验、分派、等待、报告缺页、成功或失败时，各自更新哪些状态？

对照 [tgpu_issue](linux-6.18/drivers/gpu/tgpu/tgpu_queue.c#L55) 阅读第 4 段。驱动先写命令，再更新 TAIL，最后敲门铃。设备有可能已取到命令，但还在等一次缺页恢复。此时把完成序号提前写回，CPU 就可能在运算结束前读走结果。

#### 2.2 一条 RV32 访存如何完成或重试

1. `gpgpu_core_init_warp` → `gpgpu_dispatch_validate`（524 行，见 [536–1059](qemu-10.2.50/hw/gpgpu/gpgpu_core.c#L536-L1059)）。每个 lane 有私有 PC。分支后只让本次掩码选中的 lane 发射，相关寄存器就绪后才能读取。
2. `worker_init_slot` → `worker_complete_loads`（111 行，见 [1134–1244](qemu-10.2.50/hw/gpgpu/gpgpu_core.c#L1134-L1244)）。装入 Warp，等待模型周期到达，再把加载结果写回目标寄存器。
3. `scheduler_queue_fault`（62 行，见 [1315–1376](qemu-10.2.50/hw/gpgpu/gpgpu_core.c#L1315-L1376)）。记录同一缺页影响的 Warp，保留重试所需状态。
4. `worker_run_scheduler`（145 行，见 [1404–1548](qemu-10.2.50/hw/gpgpu/gpgpu_core.c#L1404-L1548)）。从轮转位置选择就绪 Warp，区分等待加载、等待缺页和真正结束。
5. `gpgpu_core_start_kernel`（57 行，见 [1730–1786](qemu-10.2.50/hw/gpgpu/gpgpu_core.c#L1730-L1786)）。发布任务、唤醒 Worker，允许命令处理器稍后再查结果。
6. `gpgpu_core_poll_kernel` → `gpgpu_core_resolve_fault`（99 行，见 [1832–1930](qemu-10.2.50/hw/gpgpu/gpgpu_core.c#L1832-L1930)）。区分执行中、待恢复和结束，恢复对应缺页组。

### 3 哪些内容保留现成实现

- **启动**　保留 OpenSBI、U-Boot SPL、libavb、签名和制盘工具。S1 的两份板级构建入口已经指向 `platform/boot/s1/`，只改一份源码。`virt.sh` 负责连接 NVMe 控制器和镜像，S1 负责让固件能读盘。QEMU 的 NVMe 控制器和 Linux 的 NVMe 主机驱动直接复用。
- **接口**　先读 [tgpu_uapi.h](userspace/include/abi/tgpu_uapi.h) 和 [gpgpu_abi.h](userspace/include/abi/gpgpu_abi.h)。前者约定用户请求，后者约定 KMD 与设备之间的命令和寄存器。保留它们可以逐组替换实现。
- **平台扩展**　[Linux IOMMU](linux-6.18/drivers/iommu/riscv/iommu.c) 的队列停机、[QEMU IOMMU](qemu-10.2.50/hw/riscv/riscv-iommu.c) 的 RID 与队列状态、[virt.c](qemu-10.2.50/hw/riscv/virt.c) 的高位 PCIe 窗口和 OTP 都有本项目改动。它们继续参与运行，留作对照。
- **执行后端**　沿用已有单指令运算辅助函数、Worker 线程池、Host Fast、AVX2 算子、Trace 采集、其余 RV32 算子和 Qwen 应用。首版用 RV32 向量加验收。重写范围不包含整套推理优化。

### 4 如何知道自己写对了

先按[构建与测试说明](manuscripts/start.md)完成 `make all`。保留现有镜像作对照时，可以从一开始在独立终端设置 `export OUT="$PWD/build/rewrite"`，在该终端里完成构建和验证。

1. **01–03**　改过 S1 或它的头文件先 `make uboot`。用 `make test-security` 检查正常启动、错误镜像拒绝、连续未确认后的槽位回退和成功确认。
2. **04–07**　`make test-qemu` 重编模拟器并跑设备测试。`make test-kunit` 检查叶项和环满边界，`make test-kselftest` 从用户态直接检查 ioctl。
3. **08–10**　`make test-runtime` 检查双流依赖、六卡、Managed 缺页和复位。`make test-igt` 单独检查跨 Context 隔离、三次缺页和卡间复位影响。只运行需要的组，完整验收用 `make test-all`。
4. **最终结果**　[向量加程序](tests/linux/vec_add.c) 逐项核对 32 个结果。卡 0 走普通 DMA 和 Managed 两种路径均应得到 `C[31]=94`，卡 5 的普通 DMA 应得到 `C[31]=99`。

</details>

## 配套计算与实验

在宿主仓库根目录按需执行。`make bench` 和 `make test-chat` 需要模型权重。

- `make test-all`　运行八组测试，输出 JSON 与 JUnit 报告。参见[各组用途与环境](manuscripts/start.md) · [执行器](tests/suites/run.py)。
- `make qtest`　单独测试 QEMU 设备、IOMMU、SIMT 与 Trace 异常处理。参见[设备用例](qemu-10.2.50/tests/qtest/gpgpu-test.c)。
- `make test`　启动 Linux，检查六卡计算、VM_BIND、Managed 缺页与空闲单卡 FLR 后复用。参见[集成测试](tests/linux/check.py)。
- `make security`　在临时镜像中修改签名、版本和根文件系统等，检查拒绝与回退行为。参见[S1–S10 测试矩阵](manuscripts/02-security.md)。
- `make trace`　采集六次普通向量加和一次 Managed 向量加。参见[采集与导出](manuscripts/14-trace.md)。
- `make bench`　用相同输入运行 Qwen2 单卡和六卡分层推理，逐项核对输出 token。参见[模型资产](manuscripts/15-inference.md)。
- `make test-chat`　在临时盘上实测分词、双语问答、追问、清空上下文和同次启动切卡。参见[串口回归](tests/linux/test_qwen_chat.py)。

**用 Trace 找一笔慢任务**

从 `build/linux-stack/trace/capture-*/` 中取同一轮的 `guest.ftrace` 和 `perfetto.json`。先在 Timeline 上找到入队、门铃、执行和完成。若时间消耗在 RV32 计算中，再用 Cycle Trace 查看哪条指令在等寄存器。模型周期如何换算，以及怎样避免把两条环的序号混在一起，见[第 14 章](manuscripts/14-trace.md)。

**比较单卡和六卡推理**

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
| 启动 | SE 与 AP 双串口、终端交接、启动日志时间线 | [se_uart_puts](platform/boot/bootrom/auth.c) · [console.py](platform/qemu/console.py) · [bootlog.py](platform/qemu/bootlog.py) |
| 启动 | 开发模式的 U-Boot 日志、Linux 启动参数和六卡状态 | [tgpu_bootlog.h](u-boot-2025.10/include/tgpu_bootlog.h) · [loader.c](platform/boot/s2/loader.c) · [tgpu_probe_snapshot](linux-6.18/drivers/gpu/tgpu/tgpu_drv.c) |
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
| 平台适配 | Linux RISC-V IOMMU 队列停机与 MSI 地址保留 | [riscv_iommu_queue_stop](linux-6.18/drivers/iommu/riscv/iommu.c) · [virt_dma_regions](linux-6.18/drivers/iommu/riscv/iommu.c) |
| 平台适配 | QEMU RISC-V IOMMU 的请求者 ID 和队列停机保护 | [riscv_iommu_rid](qemu-10.2.50/hw/riscv/riscv-iommu.c) · [riscv_iommu_queue_write_blocked](qemu-10.2.50/hw/riscv/riscv-iommu.c) |
| 用户态 | Runtime API、Context、Stream、Event | [tgpu.h](userspace/include/tgpu.h) · [tgpuLaunchKernel](userspace/libtgpu/tgpu.c) |
| 接口 | ioctl 与设备命令格式、Trace 记录 | [tgpu_uapi.h](userspace/include/abi/tgpu_uapi.h) · [gpgpu_abi.h](userspace/include/abi/gpgpu_abi.h) · [gpgpu_trace.h](userspace/include/abi/gpgpu_trace.h) |
| KMD | PCI 绑定、硬件初始化和 GPU 固件验签 | [tgpu_probe](linux-6.18/drivers/gpu/tgpu/tgpu_drv.c) · [tgpu_init_hw](linux-6.18/drivers/gpu/tgpu/tgpu_hw.c) · [tgpu_fw.c](linux-6.18/drivers/gpu/tgpu/tgpu_fw.c) |
| KMD | Context、显存 BO、DMA 和 GPUVM 页表 | [tgpu_open](linux-6.18/drivers/gpu/tgpu/tgpu_ctx.c) · [tgpu_memory](linux-6.18/drivers/gpu/tgpu/tgpu_mem.c) · [tgpu_bind](linux-6.18/drivers/gpu/tgpu/tgpu_gpuvm.c) |
| KMD | Ring 提交、Fence、中断、Managed 缺页与复位 | [tgpu_submit](linux-6.18/drivers/gpu/tgpu/tgpu_queue.c) · [tgpu_irq](linux-6.18/drivers/gpu/tgpu/tgpu_irq.c) · [tgpu_fault](linux-6.18/drivers/gpu/tgpu/tgpu_fault.c) |
| QEMU | PCIe 设备创建、BAR 回调、DMA 与 GPUVM 缺页 | [gpgpu_realize](qemu-10.2.50/hw/gpgpu/gpgpu.c) · [vm_translate_page](qemu-10.2.50/hw/gpgpu/gpgpu_vm.c) |
| QEMU | RV32 SIMT、Warp 调度与 Host Fast | [gpgpu_core_start_kernel](qemu-10.2.50/hw/gpgpu/gpgpu_core.c) · [gpgpu_fast_start_kernel](qemu-10.2.50/hw/gpgpu/gpgpu_fast.c) |
| 算子 | GPU 向量加和矩阵乘法汇编 | [vec_add.S](firmware/rv32/vec_add.S) · [gemm.S](firmware/rv32/gemm.S) |
| Trace | 设备记录、Linux 事件与 Perfetto 导出 | [gpgpu_trace.c](qemu-10.2.50/hw/gpgpu/gpgpu_trace.c) · [tgpu_trace.h](linux-6.18/drivers/gpu/tgpu/tgpu_trace.h) · [merge-linux-trace.py](scripts/trace/merge-linux-trace.py) |
| 测试 | Linux KUnit 与 kselftest | [tgpu_kunit.c](linux-6.18/drivers/gpu/tgpu/tgpu_kunit.c) · [tgpu_ioctl.c](linux-6.18/tools/testing/selftests/drivers/tgpu/tgpu_ioctl.c) |
| 测试 | QEMU 设备与 IOMMU 的 qtest | [gpgpu-test.c](qemu-10.2.50/tests/qtest/gpgpu-test.c) · [iommu-riscv-test.c](qemu-10.2.50/tests/qtest/iommu-riscv-test.c) |
| 测试 | 启动安全、六卡向量加与内存测试 | [check.py](tests/linux/check.py) · [vec_add.c](tests/linux/vec_add.c) · [memory.c](tests/linux/memory.c) |
| Qwen | Linux 交互入口、分词与多卡计算 | [chat.c](userspace/qwen/chat.c) · [tokenizer.c](userspace/qwen/tokenizer.c) · [inference.c](userspace/qwen/inference.c) |
| Qwen | 权重准备、分片和固定测例 | [prepare-qwen-assets.py](scripts/model/prepare-qwen-assets.py) · [prepare-qwen-shards.sh](scripts/model/prepare-qwen-shards.sh) · [qwen.c](tests/linux/qwen.c) |
| 教程 | 15 章正文、网站构建与源码核对 | [start.md](manuscripts/start.md) · [build_site.py](website/build_site.py) · [check_sources.py](website/check_sources.py) |
<!-- /source-index -->

## 参与贡献

教程正文只在 `manuscripts/` 维护。修改实现时同步检查设计说明和实验数据，运行 `python3 website/check_sources.py` 核对章节和链接。章节顺序由 [start.md](manuscripts/start.md) 统一管理。

反馈问题请在 [Gitee](https://gitee.com/bravexyz/OSchina_OpenAtomic_VirtualGPGPU/issues) 附上版本、复现命令、预期结果和第一处异常日志。希望补充测试时，可以从[尚未覆盖的场景](manuscripts/15-inference.md)选一项。

## 许可

项目许可见 [GNU Affero General Public License v3.0](LICENSE)。Linux、QEMU、驱动和其他组件沿用各自的许可声明。权重和分词器的使用与分发条件见[模型许可](model-assets/LICENSE.Qwen2-0.5B-Instruct)。
