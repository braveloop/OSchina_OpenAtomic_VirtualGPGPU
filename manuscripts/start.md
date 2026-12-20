# VirtualGPGPU 系统设计手册

开机看到六个加速器节点以后，应用算了一次向量加。卡 0 的最后一个线程在显存里写下 94。这时 Linux 能不能把 94 打印出来？

**全书阅读顺序**

- **启动、信任与 Linux**　[上电](01-boot.md) → [验证固件](02-security.md) → [选槽读盘](03-u-boot.md) → [启动 Linux](04-linux.md) → [加载六卡驱动](04-linux.md)。
- **存储、总线与 DMA**　[从读盘找出 NVMe 控制器](05-nvme.md) → [沿 PCIe 找到设备](06-pcie.md) → [用 IOMMU 确定访问范围](07-iommu.md) → [搬运一组跨页数据](08-dma.md)。
- **GPU 内存与执行**　[从命令环跟踪一次向量加](09-ring.md) → [查 GPU 页表](10-gpuvm.md) → [还原两条流的依赖](11-runtime.md) → [跟踪线程 31](12-simt.md) → [对照宿主向量运算](13-simd.md)。
- **观测与推理**　[关联 CPU 与设备的记录](14-trace.md) → [解释一次缺页](14-trace.md) → [跟踪一枚 token](15-inference.md) → [核对单卡和六卡的输出与时间](15-inference.md)。

想先找出 94 在哪里，可以从[命令环](09-ring.md)读起。卡 0 先把 C 写进自己的显存，计算完成后，应用的输出数组还要等下一条下载命令。第 8 章解释 CPU 何时可以读这个数组，第 12 章解释 94 是怎么算出来的。

## 第一单元 · 启动、信任与 Linux

先沿一次正常启动找到命令行。要判断哪一份镜像有权运行，就回到验签阶段。要判断同一份镜像为什么第二次开机换了槽，就要看 U-Boot 写下的记录和 Linux 的确认时间。

### 上电与验证固件

沿着 SE、AP 两段串口记录找到第一次控制权交接。再把每次交接前的检查放回去，区分加载者、验证者和下一阶段实际使用的公钥。

- [第01章　启动链与固件交接](01-boot.md)
  从复位向量到六卡就绪，哪个阶段在运行？下一阶段依赖什么？

- [第02章　Security · 安全启动、版本约束与故障验证](02-security.md)
  谁授权了下一阶段的公钥？如何从拒绝记录区分镜像损坏、版本不符和运行时校验失败？

### 选槽读盘

同一份固件可以装入不同系统。追踪一次 A 槽尝试，记下本次写进 `misc` 的序号，下一次判断能否继续尝试时还会用到它。

- [第03章　U-Boot、A/B 选槽与系统装载](03-u-boot.md)
  启动盘还没有驱动时谁来读盘？一次失败怎样改变下次选择？

### 启动 Linux 与加载六卡驱动

现在把同一个序号带进 Linux。只有内核接管启动盘、首阶段完成挂载、第二阶段加载模块并核对六个节点，用户空间才会把确认结果写回去。

- [第04章　Linux 内核启动与两阶段 init](04-linux.md)
  内核怎样接管四个 hart、发现启动盘，并让 PID 1 切到可信根目录？

### 从源码构建第一份开发盘

在 Ubuntu 宿主机上，构建工具要同时产出三类文件。宿主编译器生成运行在本机的 QEMU，RISC-V 交叉工具链生成固件、Linux 和客体应用，制盘工具把启动所需的内容放入 NVMe 镜像。第一次构建还需要获取 BusyBox 和 avbtool。仓库内的 U-Boot、Linux 与 QEMU 已随项目提供。

Ubuntu 的依赖包按用途分为以下几组。

- **编译与交叉工具链**　`build-essential`、`gcc-riscv64-linux-gnu`、`binutils-riscv64-linux-gnu`、`libc6-dev-riscv64-cross`。
- **Python 与构建辅助**　`python3`、`python3-dev`、`python3-venv`、`python3-cryptography`、`python3-setuptools`、`m4`。
- **QEMU 和系统库**　`ninja-build`、`pkg-config`、`libglib2.0-dev`、`libpixman-1-dev`、`zlib1g-dev`、`libssl-dev`、`libelf-dev`、`libgmp-dev`、`libzstd-dev`。
- **配置、签名和镜像处理**　`flex`、`bison`、`bc`、`device-tree-compiler`、`xxd`、`openssl`、`swig`、`libgnutls28-dev`、`curl`、`xz-utils`、`bzip2`、`gzip`、`fdisk`、`e2fsprogs`、`util-linux`。

`make all` 准备各阶段产物并完成制盘，`make run` 启动这套镜像。首次复查建议先从串口确定运行到了哪一阶段，再判断需要检查哪一份产物。分项构建方式见第二单元的镜像更新表。

## 第二单元 · 存储、总线与 DMA

先找出启动盘的两个扇区从哪里读出，再换到同一台机器上的 GPU。两种设备都能主动访问客体主存。把第 5 章的控制器读盘与第 8 章的显存上传并排看，主存的读写方向正好相反。

### 从读盘找出 NVMe 控制器

先看盘面上的两份选槽记录如何经一条读命令进入 RAM。要让这次读取发生，控制器得先获得两组队列，再根据命令里的块号和地址分别找到数据源和目的地。

- [第05章　NVMe 控制器与虚拟盘模拟](05-nvme.md)
  从读取 misc 的 1 KiB 请求看队列、DMA、后端文件和完成通知。

### 沿 PCIe 找到设备

控制器能读盘还需要上游桥转发配置访问和寄存器写入。沿这条总线找到另一类端点，比较 NVMe 与 GPU 的共同条件。

- [第06章　PCIe 拓扑、枚举与 BAR](06-pcie.md)
  主桥和端点如何分别匹配？CPU 写下一个地址，哪张卡会响应？

### 用 IOMMU 确定访问范围，再搬运跨页数据

一旦卡能主动访问主存，就要说明它以什么身份访问、授权何时结束。把连续数组放到页尾，第二段会迫使设备重新检查这些条件。

- [第07章　IOMMU、设备身份与地址隔离](07-iommu.md)
  从固件临时映射到 Linux 翻译域，对照 Arm SMMU 理解设备访存。

- [第08章　PCIe DMA 与主存生命周期](08-dma.md)
  让 128 字节横跨两页，上传再下载。前后两个 64 字节如何接上，第二页被拒绝时还能信哪些结果？

### 改动后需要重新生成哪些镜像

`make run` 直接使用已有产物。`make image` 会重建开发盘和 A/B 记录。需要保留旧盘时，先备份，或者在独立终端设 `export OUT="$PWD/build/experiment"`，从 `make all` 开始。旧版系统 FIT 迁移到当前分阶段启动时，应先执行 `make kernel uboot image`，让内核支持 bootconfig、U-Boot 支持 libavb。

| 修改位置 | 最短重建命令 |
| --- | --- |
| Linux / KMD / 内核配置 | `make kernel image` |
| QEMU 或设备树布局 | `make qemu image` |
| `u-boot-2025.10/`、S1 或 `platform/boot/include/` | `make uboot image` |
| 用户库、示例、RV32 汇编、BootROM、SE、PM、S2、init | `make image` |
| 设备与内核共用 ABI | `make qemu kernel image` |

单独运行 `make uboot` 可以检查启动程序能否编译。默认输出目录是 `build/linux-stack/uboot/`，其中有 `spl/u-boot-spl.bin`、`u-boot.bin` 和 `tools/mkimage`。改源码时请编辑仓库根目录下的文件。旧版构建留下的 `build/linux-stack/u-boot-2025.10/` 已不参与编译。

## 第三单元 · GPU 内存与执行

主存与显存之间已经能搬数据了，接下来让设备对它做一次运算。先跟着一条命令走完全程，再分别展开命令指向的地址、等待的任务和真正执行的指令。

### 从命令环跟踪一次向量加

跟随卡 0 先上传两个数组和参数表，接着派发一次计算，最后下载结果。记录每一步所属的环和成功序号，就能查清第一次可以安全读取结果的时间。

- [第09章　GPU 命令环、DMA、Fence 与中断](09-ring.md)
  跟着一笔上传走过 BAR2、队尾、门铃与 DMA，再看 IMSIC 怎样通知 RV64 CPU、谁确认 Fence，以及计算失败后谁负责复位。

### 查 GPU 页表，还原两条流的依赖

回到刚才那次派发。地址翻译决定加载指令能读到哪一页，上传流的进度决定计算能在什么时候读取该页。两项都满足，设备才有正确的输入。

- [第10章　GPUVM 与 Managed 内存](10-gpuvm.md)
  从两个相同的 GPUVA 到一次可恢复缺页，追踪数据在哪一侧有效。

- [第11章　Runtime、Stream 与 Event](11-runtime.md)
  用两条流完成一次向量加，区分入队、依赖满足和硬件完成。

### 跟踪线程 31，对照宿主向量运算

先跟着一个逻辑线程取数和写回，再把任务换成矩阵投影。两种任务都由设备返回完成状态，内部可以观察的执行单位却不同。

- [第12章　SIMT 执行与 Warp 调度](12-simt.md)
  用同一份输入推导取指、分支重汇合、跨 Warp 交换、记分牌、浮点运算和 Worker 收尾。

- [第13章　SIMD、AVX2 与 Host Fast](13-simd.md)
  宿主 CPU 如何一次累加 64 列？批量提交又节省了哪部分时间？

### 用同一组输入检查两条执行路径

开发镜像从 SE 串口开始，进入 AP 阶段后沿用同一个计时起点。Linux 确认启动槽，按回车才进入客体命令行。六个节点说明驱动完成了注册，模型推理由用户另外启动。

没有模型权重时，普通显存和 Managed 两条路径也都能运行向量加。比较它们时先固定卡号。卡 0 两次都应该得到首项 1、末项 94。换到卡 5，输入 A 的每一项都多 5，结果相应变为 6 和 99。应用检查全部 32 项以后才打印摘要。

```text
accel0 dma RV32 vec_add: 32/32 lanes, C[0]=1 C[31]=94
accel0 managed RV32 vec_add: 32/32 lanes, C[0]=1 C[31]=94
accel5 dma RV32 vec_add: 32/32 lanes, C[0]=6 C[31]=99
```

两条路径输出相同，发生的搬运却不同。普通显存依靠显式复制。Managed 路径在第一次读 A、第一次读 B 和第一次写 C 时交接页面。读到[时间线](14-trace.md)时，可以回头解释为什么同一个 94 对应两组不同的通知。

## 第四单元 · 观测与推理

数组相加只涉及一次内核执行，生成一个 token 却会反复提交算子、搬运数据和等待完成。要把两种工作负载放在同一个视角下分析，可以先用向量加确定一条命令的起止时刻，再用这个方法追踪隐藏状态从第 0 张卡移到第 1 张卡时发生的等待。读完这两章，就可以从一段终端输出回到对应的设备记录，判断时间花在计算、缺页还是卡间交接上。

### 关联 CPU 与设备的记录，解释一次缺页

先用设备序号找出一次计算，再把三次停顿和恢复一一配对。回到应用的入队与返回时刻，才能看出这几次迁移占了多长时间。

- [第14章　Trace 与性能定位](14-trace.md)
  把一次缺页的客体时间、宿主时间和模型周期对应到同一条命令。

### 跟踪一枚 token，核对单卡和六卡的输出与时间

让同一个输入位置经过 24 层。先检查输出 ID，再把六卡多出的交接次数和解码时间放在一起比较。

- [第15章　Qwen2 推理与六卡实验](15-inference.md)
  追踪一个 token 在 24 层间的数据流，复算输出、提交次数和吞吐。

### 按故障位置选择测试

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
