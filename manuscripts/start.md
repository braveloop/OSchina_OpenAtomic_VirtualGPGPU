# VirtualGPGPU 系统设计手册

在 QEMU 的 RV64 机器上，U-Boot 从 PCIe NVMe 读取签名系统，Linux 接管六张虚拟 GPU。沿着一次启动、一笔数据拷贝和一次推理，下面 15 篇分别说明系统如何交接控制权、数据和任务结果。

第一次运行可先看页末的构建步骤。排查问题时，优先找已经成功的最后一个阶段，再顺着它交出去的地址、序号或日志进入下一篇。

## 第一单元 · 启动、信任与 Linux

- [第01章　启动链与固件交接](01-boot.md)
  从复位向量到六卡就绪，哪个阶段在运行？下一阶段依赖什么？

- [第02章　Security · 安全启动、版本约束与故障验证](02-security.md)
  谁授权了下一阶段的公钥？如何从拒绝记录区分镜像损坏、版本不符和运行时校验失败？

- [第03章　U-Boot、A/B 选槽与系统装载](03-u-boot.md)
  启动盘还没有驱动时谁来读盘？一次失败怎样改变下次选择？

- [第04章　Linux 内核启动与两阶段 init](04-linux.md)
  内核怎样接管四个 hart、发现启动盘，并让 PID 1 切到可信根目录？

## 第二单元 · 存储、总线与 DMA

- [第05章　NVMe 控制器与虚拟盘模拟](05-nvme.md)
  从读取 misc 的 1 KiB 请求看队列、DMA、后端文件和完成通知。

- [第06章　PCIe 拓扑、枚举与 BAR](06-pcie.md)
  主桥和端点如何分别匹配？CPU 写下一个地址，哪张卡会响应？

- [第07章　IOMMU、设备身份与地址隔离](07-iommu.md)
  从固件临时映射到 Linux 翻译域，对照 Arm SMMU 理解设备访存。

- [第08章　PCIe DMA 与主存生命周期](08-dma.md)
  从一次跨页拷贝看固定页、分段、可见性和出错后的资源释放。

## 第三单元 · GPU 内存与执行

- [第09章　GPU 命令环、Fence 与故障恢复](09-ring.md)
  一笔命令什么时候能执行、何时算成功、复位后谁来收尾？

- [第10章　GPUVM 与 Managed 内存](10-gpuvm.md)
  从两个相同的 GPUVA 到一次可恢复缺页，追踪数据在哪一侧有效。

- [第11章　Runtime、Stream 与 Event](11-runtime.md)
  用两条流完成一次向量加，区分入队、依赖满足和硬件完成。

- [第12章　SIMT 执行与 Warp 调度](12-simt.md)
  从一条 RV32 指令看线程分歧、跨线程通信和访存等待。

- [第13章　SIMD、AVX2 与 Host Fast](13-simd.md)
  宿主 CPU 如何一次累加 64 列？批量提交又节省了哪部分时间？

## 第四单元 · 观测与推理

- [第14章　Trace 与性能定位](14-trace.md)
  把一次缺页的客体时间、宿主时间和模型周期对应到同一条命令。

- [第15章　Qwen2 推理与六卡实验](15-inference.md)
  追踪一个 token 在 24 层间的数据流，复算输出、提交次数和吞吐。

## 构建与运行

在 Ubuntu 宿主机的仓库根目录执行以下命令。仓库根目录下的 `u-boot-2025.10/`、`linux-6.18/` 和 `qemu-10.2.50/` 分别存放启动程序、内核和模拟器源码。首次构建还会下载 BusyBox 1.37.0 和 AOSP avbtool，使用前校验 SHA-256。

```bash
sudo apt install build-essential gcc-riscv64-linux-gnu binutils-riscv64-linux-gnu \
    libc6-dev-riscv64-cross python3 python3-venv python3-cryptography python3-setuptools \
    ninja-build pkg-config libglib2.0-dev libpixman-1-dev zlib1g-dev libssl-dev \
    libelf-dev libgmp-dev libzstd-dev flex bison bc device-tree-compiler xxd openssl swig libgnutls28-dev \
    curl xz-utils bzip2 gzip fdisk e2fsprogs util-linux
JOBS=8 make all
```

构建完成后执行 `make run`。`make run` 启动 QEMU，当前终端随后接到客体串口。开机时先出现固件日志。等到 `Run tgpu-vec-add` 和 shell 提示符出现，再输入下面的命令。最后一行关闭的是虚拟机。

```sh
ls /dev/accel/
tgpu-vec-add 0
tgpu-vec-add 0 managed
tgpu-vec-add 5
poweroff -f
```

- `/dev/accel/` 下应有 `accel0` 到 `accel5`。这里只确认驱动创建设备节点成功。
- 第二、三条命令使用同一张卡，分别走普通显存和 Managed 内存。先确认两种路径得到相同的结果。
- 第四条换到卡 5。程序把卡号加进输入，因此换卡后结果也要改变。

```text
accel0 dma RV32 vec_add: 32/32 lanes, C[0]=1 C[31]=94
accel0 managed RV32 vec_add: 32/32 lanes, C[0]=1 C[31]=94
accel5 dma RV32 vec_add: 32/32 lanes, C[0]=6 C[31]=99
```

## 改动后需要重新生成哪些镜像

`make run` 直接使用已有产物。`make image` 会重建开发盘和 A/B 记录。需要保留旧盘时，先备份，或者在独立终端设 `export OUT="$PWD/build/experiment"`，从 `make all` 开始。旧版系统 FIT 迁移到当前分阶段启动时，应先执行 `make kernel uboot image`，让内核支持 bootconfig、U-Boot 支持 libavb。

| 修改位置 | 最短重建命令 |
| --- | --- |
| Linux / KMD / 内核配置 | `make kernel image` |
| QEMU 或设备树布局 | `make qemu image` |
| `u-boot-2025.10/`、S1 或 `platform/boot/include/` | `make uboot image` |
| 用户库、示例、RV32 汇编、BootROM、SE、PM、S2、init | `make image` |
| 设备与内核共用 ABI | `make qemu kernel image` |

单独运行 `make uboot` 可以检查启动程序能否编译。默认输出目录是 `build/linux-stack/uboot/`，其中有 `spl/u-boot-spl.bin`、`u-boot.bin` 和 `tools/mkimage`。改源码时请编辑仓库根目录下的文件。旧版构建留下的 `build/linux-stack/u-boot-2025.10/` 已不参与编译。
