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

在仓库根目录执行 `make core`，可以按开发顺序查看重写范围和当前行数。每一项都指向编译时使用的源码。

| 查询命令 | 源码目录 | 起点 |
| --- | --- | --- |
| `make core TOPIC=linux` | `linux-6.18/drivers/gpu/tgpu/` | [PCI 驱动探测](../linux-6.18/drivers/gpu/tgpu/tgpu_drv.c)、[命令提交](../linux-6.18/drivers/gpu/tgpu/tgpu_queue.c) |
| `make core TOPIC=qemu` | `qemu-10.2.50/hw/gpgpu/` | [设备模型](../qemu-10.2.50/hw/gpgpu/gpgpu.c)、[GPUVM](../qemu-10.2.50/hw/gpgpu/gpgpu_vm.c)、[SIMT](../qemu-10.2.50/hw/gpgpu/gpgpu_core.c) |
| `make core TOPIC=platform` | `platform/` | [虚拟机拓扑](../platform/qemu/virt.sh)、[S1](../platform/boot/s1/tgpu_boot.c)、[首阶段 init](../platform/linux/initramfs/init) |

用户库在 [userspace/libtgpu/tgpu.c](../userspace/libtgpu/tgpu.c)，向量加程序在 [firmware/rv32/vec_add.S](../firmware/rv32/vec_add.S)。

在 Ubuntu 宿主机的仓库根目录执行以下命令。仓库根目录下的 `u-boot-2025.10/`、`linux-6.18/` 和 `qemu-10.2.50/` 分别存放启动程序、内核和模拟器源码。首次构建还会下载 BusyBox 1.37.0 和 AOSP avbtool，使用前校验 SHA-256。

```bash
sudo apt install build-essential gcc-riscv64-linux-gnu binutils-riscv64-linux-gnu \
    libc6-dev-riscv64-cross python3 python3-dev python3-venv python3-cryptography python3-setuptools m4 \
    ninja-build pkg-config libglib2.0-dev libpixman-1-dev zlib1g-dev libssl-dev \
    libelf-dev libgmp-dev libzstd-dev flex bison bc device-tree-compiler xxd openssl swig libgnutls28-dev \
    curl xz-utils bzip2 gzip fdisk e2fsprogs util-linux
JOBS=8 make all
```

构建完成后执行 `make run`。同一终端先打印 SE 口的 BROM、SE 和 PM 日志，出现 `[SE → AP]` 后继续显示 U-Boot SPL 到 Linux 的启动过程。左侧的 `[0.000000s]` 从首条串口记录开始计时，切换到 AP 后接着计时。Linux 就绪时会显示启动总秒数。

开发镜像默认显示 `DEBUG`，可以看到 Linux 初始化函数的入口和返回、每张卡的 BAR、MSI-X 和命令环配置。`make run LOG_LEVEL=NORMAL` 保留初始化结果并省去入口。也可以先用 `make run LOG_LEVEL=INFO` 启动，再用 `make boot-log LOG_LEVEL=TRACE` 查看完整细节。`make boot-status` 统计从首条记录到就绪标记的串口非空行数和本档显示行数，排除随后在 Shell 中执行的命令。

等到提示 **按 Enter 进入命令行**，按一次回车。等待回车的时间不计入启动耗时。出现 `~ #` 后输入下面的命令，最后一行关闭虚拟机。

如果停在某个阶段，可以另开终端执行 `make boot-status` 和 `make boot-time`，查看最近一次启动的阶段和时间点。两路原始日志保存在 `$OUT/boot-logs/latest/`，默认 `OUT=build/linux-stack`。详见[启动链与固件交接](01-boot.md)。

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

## 按故障位置选择测试

先在宿主完成一次 `make all`。修改 `platform/boot/s1/` 或 U-Boot 后先执行 `make uboot`。单独测试客体时，若设备模型也有改动，先执行 `make qemu`。统一入口 `JOBS=6 make test-all` 会先运行 qtest 并更新 QEMU。

| 可以单独执行的目标 | 在哪里运行 | 检查什么 |
| --- | --- | --- |
| `make test-qemu` | 宿主 QEMU qtest | 直接操作虚拟设备和 RISC-V IOMMU，检查队列、翻译、执行与故障状态 |
| `make test-uboot` | 宿主 U-Boot sandbox | 运行上游 pytest 的驱动匹配、FIT 哈希与配置校验用例，板级 S1 另由启动测试覆盖 |
| `make test-kunit` | 客体加载 `tgpu.ko` 时 | 普通和 Managed 叶项、环容量，使用内核自带 KUnit 解析器核对结果 |
| `make test-kselftest` | RV64 客体用户态 | 上游 `hwprobe` 的 5 项检查，以及项目直接访问加速器 ioctl 的 9 项检查 |
| `make test-ltp` | RV64 客体用户态 | LTP 20250130 的 `getpid01`、`mmap01`、`eventfd01`，检查客体基础系统调用 |
| `make test-igt` | 宿主 libigt 调度客体 | 项目自定义的 Context 隔离、Managed 缺页和卡 0 FLR 前后卡 5 运算检查 |
| `make test-runtime` | RV64 客体 | 六卡计算、Stream 依赖、VM_BIND、驱动重绑、重启和 IOMMU 停机超时 |
| `make test-security` | 临时启动盘 | S1–S10 签名、版本、根分区校验、A/B 重试与回退 |

**第一次运行**　U-Boot pytest 使用独立 Python 虚拟环境。LTP 和 IGT 的下载版本及校验值在 [tools.sh](../tests/suites/tools.sh) 中。默认 IGT 使用 x86-64 Debian 软件包，工具会调用 `dpkg-deb` 解包到构建目录。宿主需要可用的 Cairo、libdrm、libdw、libkmod、libudev、libpciaccess、libunwind、libproc2 等运行库。使用自己的 IGT 时同时设置 `IGT_INCLUDE` 和 `IGT_LIB`，分别指向含 `igt_core.h` 和 `libigt.so` 的目录。

**验证环境**　[测试镜像脚本](../tests/suites/image.sh) 复用基础构建的模拟器、U-Boot 和 BusyBox，单独编译启用 KUnit 的内核和签名模块，生成测试镜像。客体测试使用独立 NVMe 副本，日常 `make run` 的槽位状态不参与本次验收。日常快速检查仍可用 `make test`。

**如何读报告**　[执行器](../tests/suites/run.py) 在 `build/linux-stack/validation/` 下按运行批次保留 `summary.json`、`junit.xml` 和日志，指定 `OUT` 时使用 `$OUT/validation/`。顶层报告只代表最近一次调用，单组复测不会改写之前的批次。`SKIP` 表示覆盖不足，也会令目标返回非零。先看失败组的日志，再看该批次的 `serial/` 串口输出。

这里选取了上游测试和项目自写用例。通过这些检查只能说明所列行为符合预期，不能据此认定通过完整 LTP、IGT 或 Android CTS/VTS 认证。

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
