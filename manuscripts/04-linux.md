# 第04章　Linux 内核启动与两阶段 init

本板使用仓库内的 **Linux 6.18.0，RISC-V 64 位，支持 SMP**。
QEMU 运行在宿主机上，Linux 内核运行在 QEMU 提供的四个虚拟 hart 上。
GPU 内核驱动也运行在这个客体 Linux 中。
应用调用 `ioctl` 先进入客体内核，访问设备寄存器时才会触发宿主中的设备模型。

从 U-Boot 交接开始，启动可以分为四步。

1. 建立内核虚拟地址空间，确认哪些物理页可以分配。
2. 准备中断、时钟、调度器和其他 CPU，使内核可以运行进程。
3. 启动内建驱动，找到系统盘，解包内存盘并执行第一个用户程序。
4. 由两段 init 脚本完成可信挂载、切根、GPU 模块装载和启动确认。

## 1 采用的 Linux 内核

### 1.1 版本、架构和源码位置

- **版本来源**　仓库随附 [Linux 顶层 Makefile](../linux-6.18/Makefile) 中的主版本、次版本和修订号分别为 6、18、0。
  构建目录中的 `include/config/kernel.release` 记录本次实际生成的版本。
- **运行平台**　设备树的机器型号为 `riscv-virtio,qemu`。
  系统有四个 hart 和 2 GiB RAM。
  主机上的 `uname -r` 只表示宿主内核版本。
- **工程修改**　保留 Linux 的 RISC-V 入口、PCI 核心、块层、设备映射器和进程模型。
  板级配置选择所需子系统，项目驱动放在 `drivers/gpu/tgpu/`，通过 DRM 加速器节点提供计算服务。
- **用户空间**　首个程序是由静态 BusyBox 解释的脚本。
  镜像使用 Android v4 的部分封装约定和 AVB，运行的用户空间由本仓库生成。

**如何知道正在运行哪一份内核？**

串口中 `Linux version 6.18.0` 来自已经进入执行的内核。
本次日志还带有 `riscv64-linux-gnu-gcc 13.2.0`、`GNU ld 2.42` 和 `#6 SMP`。
其中 `#6` 是这次构建的编号，重新编译可能改变。
不要用它推断内核分支或在线 CPU 数量。

排查“刚改完内核，开机却没变化”时，依次核对源码、输出目录、制盘输入和正在使用的槽。
两次编译完全可能生成同样的版本字符串。
若只比较第一段版本号，无法区分用了旧盘还是本次打包的内容。

### 1.2 内核是怎样配置出来的

构建脚本把架构设为 `riscv`，默认交叉编译器前缀是 `riscv64-linux-gnu-`。
内核构建和 U-Boot 构建分别有自己的配置空间。
例如，两边都需要一个 NVMe 驱动，但 U-Boot 的开关不会替 Linux 选中任何驱动。

1. **输入**　板级片段 `platform/linux/virt.config` 记录明确要求的选项。
2. **求值**　脚本以该文件作为 `KCONFIG_ALLCONFIG`，运行 `alldefconfig`。
   其余符号按 Kconfig 的依赖、选择和默认值生成。
3. **生效**　最终结果保存在 `build/linux-stack/kernel/.config`。
   修改片段后要检查这里，尤其要区分内建、模块和未生效。
4. **编译**　在独立的输出目录并行生成 `Image` 和模块。
   构建时生成的头文件、模块签名材料也属于这棵输出树。
5. **装盘**　制盘程序读取 Image 生成 boot，取签好名的驱动放入 vendor，并更新启动验证所需的数据。

**源码、符号和最终启动文件分别在哪里？**

| 默认输出目录下的相对路径 | 内容 | 实际使用者 |
| --- | --- | --- |
| `kernel/.config` | 所有依赖求值后的配置 | 内核构建系统 |
| `kernel/vmlinux` | 包含节信息和符号的 ELF | 宿主调试工具 |
| `kernel/System.map` | 链接地址与符号的对应 | 定位调用栈、对照链接布局 |
| `kernel/arch/riscv/boot/Image` | 原始 RV64 内核映像 | 制盘工具 |
| `boot.img` | 带镜像头和验证元数据的启动镜像 | S2 通过 S1 读取并验证 |
| `kernel/drivers/gpu/tgpu/tgpu.ko` | 编译目录中的模块 | 模块签名步骤 |
| `tgpu.ko` | 签名后的模块 | 制盘工具放入 vendor |
| `initrd.gz`、`vendor.gz` | 通用和板级归档 | 分别封入 init_boot 和 vendor_boot |

### 1.3 这份配置对系统行为有什么影响

下表对照本次输出的 `.config`。
`y` 表示直接编入，`m` 表示生成独立模块。
同一项硬件在固件中工作，也要在内核中重新建立对应的运行环境。

| 选项 | 本次结果 | 板级含义 |
| --- | --- | --- |
| `ARCH_RV64I`、`ARCH_VIRT` | y | RV64 的 virt 平台支持 |
| `MMU`、`PAGE_SIZE_4KB` | y | CPU 基本页为 4096 字节 |
| `SMP`、`NR_CPUS` | y、16 | 编译上限 16，启动时按机器实际提供的 CPU 上线 |
| `PREEMPT_NONE`、`HZ_250` | y | 本次内核抢占模型和周期时钟配置，不能据此推断设备的执行周期 |
| `RISCV_SBI`、`RISCV_TIMER` | y | 使用平台运行时服务和 RISC-V 定时器 |
| `RISCV_APLIC`、`RISCV_IMSIC` | y | 适配本次 AIA 中断拓扑 |
| `PCI_HOST_GENERIC`、`PCI_MSI` | y | 建立 ECAM 主桥，支持消息中断 |
| `RISCV_IOMMU_PCI` | y | 接管通过 PCI 枚举的系统 IOMMU |
| `BLK_DEV_NVME`、`EFI_PARTITION` | y | 识别控制器及 GPT 分区 |
| `BLK_DEV_INITRD`、`RD_GZIP` | y | 接收、解压拼接的启动归档 |
| `BINFMT_SCRIPT`、`BINFMT_ELF` | y | 识别首阶段脚本及其解释器 |
| `BOOT_CONFIG` | y | 从启动归档尾部接收扩展参数 |
| `BLK_DEV_DM`、`DM_VERITY` | y | 为逻辑设备提供映射和按块校验 |
| `EXT4_FS` | y | 挂载 system、vendor、product |
| `MODULE_SIG_FORCE` | y | 内核强制检查装入模块的签名 |
| `DRM_ACCEL`、`DRM_TGPU` | y、m | 加速器框架内建，具体卡驱动稍后装入 |

**三个容易看错的数字**

- 配置允许 16 个 CPU，本次只有 4 个上线。
  六张 GPU 和每卡的宿主 Worker 数都不计入这里。
- 基本页为 4 KiB，GPU 页为 64 KiB。
  一个 GPU 页的有效载荷相当于 16 个基本页，物理上是否连续由具体分配方式决定。
- `HZ=250` 对应周期节拍的标称间隔 4 ms。
  串口里的 10 MHz 是平台计时基准。
  应用测量耗时也不必以 4 ms 为最小单位。

### 1.4 设备树怎样随同内核到达

1. 制盘时让 QEMU 按同一组板型参数导出设备树。
   主桥窗口、CPU 数量和中断控制器来自虚拟硬件布局。
2. 复制出两份控制树，分别用于 SPL 和 U-Boot 主程序。
   签名工具把下一阶段公钥写进相应控制树。
3. Linux 使用的树单独处理，将机器模式专用中断控制器标为禁用。
   固件保留的机器态地址不能交给 Linux 普通驱动使用。
4. 这份树作为完整 DTB 进入本槽的 dtbo 分区。
   签名元数据保护的是制盘时的输入。
5. U-Boot 验证后还需更新内存盘范围和命令行，并把最终树的地址传到内核。
   运行中的树包含交接时才确定的参数。

**举例**　设备树里的 `/soc/pci@30000000` 让 Linux 找到主桥。
树中给出配置空间、资源窗口和中断关联。
六张 GPU 的厂商号、设备号和 BAR 则在运行时通过 PCI 配置事务发现。
新增一张端点时要同时考虑桥窗口、枚举结果和第二阶段的卡数检查。

`Starting kernel ...` 是 U-Boot 最后几条输出之一。
紧接着，Linux 必须靠启动 hart 手里的两个参数建立自己的执行环境。
它先认识内存和 CPU，随后让驱动发现硬件，再运行第一个用户进程。
直到 `/init` 找到系统盘，磁盘上的文件才真正参与这一阶段的启动。

## 2 从一条物理地址上的指令进入内核虚拟地址空间

### 2.1 入口拿到的三样东西

- **执行位置**　`booti` 按 Image 头把内核搬到 `0x80200000`。
  CPU 还没有使用 Linux 的最终页表。
  内核入口必须先建立可工作的栈和早期地址映射。
- **寄存器**　`a0` 标识当前 hart，`a1` 指向二进制设备树。
  启动 hart 可以随启动轮次改变。
  早期固件由 hart 0 检查，不代表 Linux 的启动 hart 一定是 0。
- **已保留的物理范围**　内核本体、设备树、尚未解包的内存盘，以及留在 M 态的固件占用不同区域。
  只有确定哪些页已经有人使用，内核才能把剩余 RAM 交给分配器。

### 2.2 开 MMU 时，为什么还要一套临时页表

程序刚跳进来时能用的是物理地址，内核链接时的函数和全局变量却按虚拟地址安排。
如果直接切换页表，下一次取指和访问栈都可能落到尚未映射的位置。
RV64 入口分两步处理这个问题。

1. `head.S` 的启动路径调用 `setup_vm`。
   先用静态保留的页表覆盖内核早期所需范围，并通过固定映射窗口访问设备树。
   此时不能依赖常规页分配器。
2. `relocate_enable_mmu` 配置过渡映射和异常入口，切换 `satp`，使执行流落到内核虚拟地址，再换到早期内核页表。
   切换时执行地址翻译同步，随后才能按新的地址布局使用内核符号。
3. 进入 `start_kernel` 后，`setup_arch` 解析 RAM 和保留区，`paging_init` 完善正式映射。
   内核现在知道可用物理范围，可以为常规内存分配和其他 hart 的运行准备资源。

### 2.3 同一份设备树为什么读两次

早期扫描直接读取扁平的 DTB，找内存范围、命令行、保留内存和内存盘边界。
此时的目标是把系统启动起来。
稍后内核展开设备树，形成可遍历、可通过引用互相查找的节点。
驱动在这个阶段才方便取得主桥资源、IRQ 控制器和 IOMMU 的关联。

启动日志能验证这两个用途。
默认 2 GiB 内存从 `0x80000000` 延伸到 `0xffffffff`，日志把它列在 DMA32 区间。
本次还有两段 `mmode_resv`，合起来覆盖 `0x80100000～0x8015ffff`。
这些页在地址范围内，却不能拿去存用户数据。
稍后的 `30000000.pci` 则来自设备节点，与内存容量没有关系。

## 3 从一个 hart 到能调度进程的 Linux

### 3.1 四个 hart 分别在等什么

启动 hart 负责建立全局状态。
内核通过 SBI 发现可用服务，用 CPU 节点把 hart ID 对应到逻辑 CPU。
调度器、时钟、异常和中断的基础设施建立之后，内核才能安全接收其他 CPU 的调度请求。
系统在 PID 1 的内核初始化阶段启动其余 CPU，每个 CPU 都要建立自己的运行上下文。

本次日志先出现 `SBI HSM extension detected`，再出现 `smp: Brought up 1 node, 4 CPUs`。
前者表示固件提供 hart 状态管理接口，后者说明四个 CPU 已进入 Linux 的 SMP 环境。
QEMU 命令行的 `-smp 4` 只规定提供几个 hart，不能代替后一个检查。

### 3.2 PID 1 与驱动初始化的先后关系

1. `start_kernel()` 在内核中完成早期初始化，随后进入 `rest_init()`。
   这里调用 `user_mode_thread(kernel_init, NULL, CLONE_FS)`，让新任务先执行内核中的 `kernel_init()`。
   它取得 PID 1，此时还没有运行 shell 脚本。
2. `kernel_init_freeable()` 通过 `do_basic_setup()` 执行内核初始化调用。
   其中的 `populate_rootfs()` 安排解包工作。
   等 `wait_for_initramfs()` 返回，内核才能可靠地在内存文件系统中找 `/init`。
3. `ramdisk_execute_command` 默认指向 `/init`。
   如果访问检查失败，内核打印 `check access for rdinit=... failed`，清掉这个选择，转入 `prepare_namespace()`。
   本项目把解析 `super` 和建立校验映射的步骤放在 `/init` 里，缺少它就无法按本章的流程挂载系统。
4. 能访问 `/init` 时，`kernel_init()` 通过 `run_init_process()` 请求执行它。
   内核的脚本加载器读取第一行 `#!/bin/busybox sh`，继续打开解释器 `/bin/busybox`。
   它和脚本必须在切根之前就能读到。

内核初始化调用按层次组织，但设备出现的顺序还受总线扫描、供应者是否就绪和异步探测影响。
例如发现一个 PCI 功能以后，IOMMU 尚未准备好时，驱动绑定可能延后。
排查时分别记录设备出现、驱动绑定、块设备注册三个时刻。
只看驱动注册函数的排列顺序无法推断磁盘已经能读。

**串口只到 `Run /init as init process` 怎么查？**
内核先打印路径，再调用 `kernel_execve()`。
如果后面出现 `Failed to execute /init`，先核对文件权限、脚本第一行和解释器是否进了同一套镜像。
若已经看到 `TGPU: init first_stage`，脚本至少完成了基础挂载和选槽参数检查，可以继续查 NVMe 和 `/verity`。

## 4 挂载系统根分区之前，Linux 怎样找到 NVMe 启动盘

### 4.1 构建边界

- **源码与编译结果**　源码在 `linux-6.18/`。
  脚本把 [`virt.config`](../platform/linux/virt.config) 作为 `KCONFIG_ALLCONFIG` 输入运行 `alldefconfig`。
  在默认输出目录里，`kernel/.config` 是依赖解析后的最终配置，`kernel/arch/riscv/boot/Image` 是用于制盘的内核。
- **设备树**　`virt.sh` 按启动时的拓扑生成 `virt.dtb`。
  构建脚本先复制出 SPL 和 U-Boot 的控制树，再修改 Linux 使用的树。
  SPL 读 `spl.dtb`，U-Boot 读 `control.dtb`，Linux 读 `dtbo_a` 或 `dtbo_b` 中那份。
  前两份树携带不同的验签公钥，第三份负责向 Linux 描述硬件。
- **启动必需的驱动**　PCIe 主桥、IOMMU、NVMe、GPT、设备映射器、dm-verity、ext4 都需在切根前就绪。
  GPU 驱动 `CONFIG_DRM_TGPU=m` 放在 vendor 分区内，等挂载后再加载。
  若把读取 vendor 本身必需的驱动也只放在 vendor 中，系统就无法先读出它。

宿主机上可以核对本次实际使用的配置。

```bash
out=${OUT:-build/linux-stack}
grep -E '^CONFIG_(PCI_HOST_GENERIC|RISCV_IOMMU|BLK_DEV_NVME|EFI_PARTITION|BLK_DEV_DM|DM_VERITY|EXT4_FS|BOOT_CONFIG|DRM_TGPU)=' "$out/kernel/.config"
grep -E 'Moving Image|Booting Linux|Kernel command line|nvme0n1:|Run /init' "$out/test-logs/linux.log"
```

### 4.2 设备就绪顺序

从串口挑出以下几行。
主桥出现后，可以同时找到 NVMe 和 GPU，但启动过程中用到它们的时间相隔很远。

```text
pci-host-generic 30000000.pci: PCI host bridge to bus 0000:00
pci 0000:01:00.0: [1234:1337] type 00 class 0x030200 PCIe Endpoint
nvme nvme0: pci function 0000:07:00.0
nvme nvme0: 4/0/0 default/read/poll queues
 nvme0n1: p1 p2 p3 p4 p5 p6 p7 p8 p9 p10 p11 p12 p13 p14 p15
Run /init as init process
```

1. **PCIe**　Linux 从设备树的 `pci-host-ecam-generic` 节点建立根总线，读出端点身份，给每个 BAR 分配资源。
   此时看见 `1234:1337`，只说明 PCI 核心读到了卡的身份。
   下一步先要把装驱动的盘读出来。
2. **NVMe**　Linux 的 `nvme_probe` 接管 `07:00.0`。
   `nvme_pci_enable` 建立管理队列，`nvme_init_ctrl_finish` 识别控制器，`nvme_setup_io_queues` 配置 I/O 队列，随后 `nvme_start_ctrl` 启动控制器并安排命名空间扫描。
   日志中的 `4/0/0` 表示 4 条默认 I/O 队列，专用读队列和轮询队列均为 0。
   `nvme0` 表示控制器，`nvme0n1` 是它的第一个命名空间，`p1` 到 `p15` 是从 GPT 读出的分区。
   若只看到控制器，看不到 `p13` 和 `p15`，先检查命名空间容量与 GPT。
3. **GPU**　等用户空间挂载 `vendor` 后，才有条件加载 `tgpu.ko`。
   此时同一个 `01:00.0` 会再次出现在日志中，前缀从 `pci` 变为 `tgpu`。
   从第一行到驱动开始运行的两次匹配，详见[第 06 章](06-pcie.md)。

如果主桥和 NVMe 日志都有，`/init` 仍可能因为元数据或块校验失败而停机。
下面就从这个时刻开始，按执行顺序查看两个 init 脚本。

## 5 Init　从第一个用户进程到可用的六张卡

内核解开 ramdisk 后，先运行 `/init`。
磁盘上的 `/sbin/init` 此刻还读不到。
前一个脚本要先把系统分区找出来、验证并挂载，才能把工作交给后一个脚本。
整个过程由 PID 1 主持。

### 5.1 FirstStage　从 super 找到真正的根文件系统

#### 5.1.1 第一段脚本靠什么运行

- **位置**　`platform/linux/initramfs/init` 和 `/bin/busybox` 打进通用 ramdisk。
  `/verity` 和 `/lp.sha256` 来自板级 ramdisk。
  两段在内核启动时已经可以使用。
- **准备工作**　脚本先挂载 devtmpfs、proc、sysfs，使设备节点、启动参数和内核设备信息可读。
  接着从 `/proc/cmdline` 取出 `tgpu.slot`、`tgpu.version`、`tgpu.life` 和 `tgpu.seq`。
  槽号 0 对应 `a`，1 对应 `b`。
- **等待条件**　每隔 100 ms 检查一次 `/dev/nvme0n1p15`，最多 100 次。
  循环结束后脚本就会调用 `/verity`，后者还要实际打开各分区。
  看到 p15 只能说明分区节点已出现。

**同名的 init 和 vendor 文件容易拿错，怎样找到要改的那份？**

| 要改变的行为 | 应当编辑的文件 | 构建时放在哪里 | 首次可用的时刻 |
| --- | --- | --- | --- |
| 等待 NVMe、决定挂载后缀 | `initramfs/init` | `initrd.gz` 内的 `/init`，封装进 `init_boot` | 内核解包完成 |
| 解析逻辑分区、建立校验映射 | [verity.c](../platform/linux/initramfs/verity.c) | `vendor.gz` 内的 `/verity`，封装进 `vendor_boot` | 与第一段脚本一起可用 |
| 加载 GPU 模块、开放调试终端 | `rootfs/init` | `system` 内的 `/sbin/init` | 挂载 system 后可读，切根时执行 |
| 决定能否写回启动成功 | `boot-ok.c` | `system` 内的 `/sbin/boot-ok` | 第二段脚本确认设备齐全后调用 |

例如，`/verity` 必须先读到 `vendor` 的位置，才能建立映射并挂载它。
如果把 `/verity` 只放在磁盘上的 `vendor` 文件系统里，这一步就会陷入循环依赖。
因此它随 `vendor_boot` 中的内存盘提前到达。
`tgpu.ko` 可以留到挂载 `vendor` 以后再读。

用下面的命令从宿主机核对制盘脚本准备的输入。
`awk` 输出归档路径和权限，`cmp` 核对切根后那份脚本。

```bash
out=${OUT:-build/linux-stack}
awk '$1 == "file" {print FILENAME, $2, $4}' "$out/init.cpio.list" "$out/vendor.cpio.list"
gzip -t "$out/initrd.gz" "$out/vendor.gz"
cmp platform/linux/rootfs/init "$out/system.dir/sbin/init"
readlink "$out/system.dir/lib"
```

通用清单里应有 `/bin/busybox` 和 `/init`，板级清单里应有 `/verity` 和 `/lp.sha256`。
前三个可执行文件的权限都是 `0755`。
最后一行应输出 `vendor/lib`。
这些检查针对制盘时的文件。
排查旧盘启动的问题时，还要按[第 03 章](03-u-boot.md)确认实际选中的槽。

#### 5.1.2 为什么要在 Linux 里再读一次 vbmeta

S2 验证过的缓冲区已经释放了。
现在 PID 1 要从磁盘取出文件系统的树根摘要。
它怎样知道读到的仍是当时那份材料？

1. `measure` 按槽号选择主表和 boot。
   A 用 p11、p3，B 用 p12、p4。
   先读主表的 256 字节头，按认证区和附加区长度取出有效内容。
2. 在 boot 分区最后 64 字节找到 `AVBf` 页脚。
   按页脚中的偏移和长度读出子表，检查实际长度。
3. 按主表在前、子表在后的顺序计算 SHA-256。
   只计算两份有效元数据，分区填充不参与计算。
4. 从 `/proc/bootconfig` 读取 `androidboot.vbmeta.digest`。
   程序要求只找到一个匹配项。
   看到 `init verified vbmeta digest` 后，才可以从这份内存副本中取出各文件系统的树根摘要。

这里有两个容易混淆的摘要。
**vbmeta 组合摘要**确认刚才读回的是哪一对元数据。
**每个逻辑分区的根摘要**则用来校验该分区里的数据块。
前者可以保护后者的来源，二者的值并不相同。

#### 5.1.3 动态分区怎样从一块 NVMe 盘变成三个设备

从 Linux 看，`super` 是一个分区 `/dev/nvme0n1p13`，里面同时放了 A、B 两套 `system`、`vendor`、`product`。
要挂载 `system_a`，首先需要知道它在 `super` 内从哪里开始、占多大。
记录这些范围的表称为逻辑分区元数据，简称 LP 表。

1. **找表**　从已经通过启动校验的板级 ramdisk 读取 32 字节的 `/lp.sha256`。
   A 槽在 `super` 内先读编号为 3 的 4 KiB 页，失败再试第 5 页。
   B 用第 4 和第 6 页。
   这里从第 0 页开始编号。
2. **核表**　对读到的 4096 字节做 SHA-256，与 `/lp.sha256` 比较。
   在同一份缓冲区中检查版本和表项布局。
   主表损坏时可以换备份，换 LP 副本不会切换系统槽。
3. **查范围**　`map_partition` 查找带槽后缀的分区名，再通过索引找到 extent，即这段数据的起始扇区和扇区数。
   本板每个逻辑分区只占一个连续区间。
4. **做地址映射**　建立 `system_a-linear`。
   当上层读取它的第 0 个扇区时，dm-linear 把请求转交给 `super` 的第 2048 个扇区。
5. **加上内容校验**　取出主 vbmeta 中 `system` 的 Hashtree 描述符，创建 `system_a`。
   这个设备把数据和哈希树的读取都交给 `system_a-linear`，向文件系统只暴露数据区。

以测试日志中的 `system_a -> verity -> linear -> super @2048` 为例，最后的 `2048` 是相对 `super` 的扇区号。
一个扇区为 512 字节，2048 个扇区就是 1 MiB。
`super` 本身从整盘的 207 MiB 处开始，所以 `system_a` 第一个数据块在**整盘的 208 MiB 处**。
把相对扇区号直接当整盘地址会读错分区。

#### 5.1.4 dm-verity 怎样发现文件内容被改过

- **制盘时**　`super_image` 建立 ext4 文件系统，再用 avbtool 为每个镜像生成哈希树。
  以 `system` 为例，32 MiB 数据分成 8192 个 4 KiB 块。
  每块的 SHA-256 摘要占 32 字节，一页可存 128 个摘要。
- **树如何缩小**　8192 个数据块产生的摘要占 64 个哈希块。
  再对这 64 块分别求摘要，可以放到 1 个上层块。
  对这个上层块求摘要得到树根。
  哈希块留在镜像的数据区之后，根摘要写进主 vbmeta 的描述符。
- **挂载时**　`/verity` 用 `DM_DEV_CREATE` 创建设备，`DM_TABLE_LOAD` 装入映射参数，再用未设置挂起标志的 `DM_DEV_SUSPEND` 使映射生效。
  每个分区先建 linear，再建 verity。
  三个分区合计建立六个映射设备。
- **读取时**　例如 ext4 第一次读取 `system_a` 的第一个块，内核根据树里的摘要检查该块，并确认相应哈希路径能连到已知树根。
  已验证的哈希块可复用。
  若内容不匹配，读取会报错。
  启动需要的数据读不到，挂载也就无法继续。

为什么已经打印了三行 `verity -> linear -> super` 还会挂载失败？
这三行表示映射已建立。
数据块实际被读到的时刻可能更晚。
在系统块损坏的回退实验中，前七次启动都在这里失败。

#### 5.1.5 串口里的 @133120 是怎样算出来的

制盘程序在 `super` 内给 A、B 各保留一片空间。
A 的第一份数据从相对偏移 1 MiB 开始，B 再向后移 4096 MiB。
同一槽内，每下一个分区的起点相隔 64 MiB。
LP 表中的偏移单位是 512 字节扇区。

| 逻辑分区 | 文件系统数据 | 分配区间长度 | A 相对 p13 起点 | B 相对 p13 起点 |
| --- | --- | --- | --- | --- |
| system | 32 MiB | 34 MiB | 1 MiB | 4097 MiB |
| vendor | 16 MiB | 18 MiB | 65 MiB | 4161 MiB |
| product | 8 MiB | 10 MiB | 129 MiB | 4225 MiB |

以 `vendor_a` 为例，系统启动后 `insmod /lib/modules/tgpu.ko` 会经过 `/lib` 到 `vendor/lib` 的符号链接。
驱动文件所在的分区可以按下面的方法找到。

1. 从 `super` 内部算，`65 × 2048 = 133120` 个扇区。
   串口打印 `vendor_a -> verity -> linear -> super @133120`。
2. 从整块盘算，还要加上 p13 前面的 207 MiB，所以 `vendor_a` 从盘上第 272 MiB 开始。
   对 `/dev/nvme0n1p13` 建表时直接使用相对扇区号，不能再加一次 207 MiB。
3. 前 16 MiB 是文件系统。
   余下空间容纳校验树、签名元数据及填充。
   驱动文件在文件系统中的具体块号由 ext4 决定。
   读取时，dm-verity 检查相应数据块，dm-linear 负责找到盘上对应的位置。

如果只有 `vendor_a` 的块校验失败，先对照本次选槽和上述偏移，再核对 `vendor` 的树根。
已经成功挂载 `system_a` 只能说明这一段路径可用。

### 5.2 板级检查与切根

到这一步，根分区、模块和板型文件分别位于三个文件系统。
挂载顺序决定了后面能否从正确路径读出它们。

1. 把 `system_a` 只读挂到 `/root`。
   这将成为新的 `/`。
2. 把 `vendor_a` 和 `product_a` 分别挂到 `/root/vendor` 和 `/root/product`。
   三个分区均以 `ro,noload` 挂载。
3. 打印 `init policy check` 后，读 `/root/product/etc/board`，要求板名为 `tgpu-virt`，并检查 `/root/vendor/lib/modules/tgpu.ko` 可读。
   模块的签名检查要等下一阶段执行 `insmod`。
4. 把已有的 `/dev`、`/sys`、`/proc` 挪到新根下面，再用 `exec` 执行 `switch_root`。
   第二段脚本仍是 PID 1，并收到了槽号、版本、生命周期和交接序号四个参数。

本板在切根前检查板型和必需文件。
遇到 `init policy check` 后停机，先查 product 的板名、vendor 的挂载和模块路径。

### 5.3 SecondStage　加载驱动并确认启动成功

#### 5.3.1 谁先执行，谁失败会中断启动

`platform/linux/rootfs/init` 在新根文件系统内以 `/sbin/init` 运行。
脚本先挂载临时目录和 tracefs，随后打印 `Linux on verified NVMe root`。
这时还没有执行 `insmod`。

三个条件按顺序检查，前一步失败就不再继续。
下面以卡 5 缺失为例。

1. `insmod /lib/modules/tgpu.ko` 通过制盘时创建的 `/lib → vendor/lib` 链接找到模块。
   内核先验模块签名，再注册 PCI 驱动。
   匹配到的每张卡分别进入 `tgpu_probe`。
2. 假设模块加载成功，但只出现 `accel0` 到 `accel4`。
   `all_cards` 检查 `accel5` 时返回 1。
   脚本不会执行 `boot-ok`，而会打印 `accelerator setup or boot confirmation failed` 并请求关机。
3. 六个节点均存在时，才会调用 `/sbin/boot-ok "$1" "$2" "$4"`。
   若启动槽、版本或交接序号已变化，它也会拒绝写回。
   这时可以看到六张卡的驱动日志，但不会看到 `confirmed`。

#### 5.3.2 为什么必须写回 misc

[`boot-ok.c`](../platform/linux/rootfs/boot-ok.c) 再次读取最新的记录，确认活动槽、版本和交接序号都与刚启动的系统相同。
然后清零该槽的 `pending`，把当前槽的 `successful_boot` 与 `bootable` 置 1，递增序号、更新 CRC，写到另一扇区并调用 `fsync`。

**确认的范围**　当前系统已切根，GPU 模块加载成功，六个设备节点存在，槽位记录已经写回。
向量加结果是否正确还要由应用测试。
另一个容易忽略的细节是，已经确认的槽再次启动时不会自动扣次数。
若它在内核接管后才发生新的挂载故障，不能指望七次后一定自动切换。

#### 5.3.3 最后是谁在接收键盘输入

- **开发模式**　打印 `Run tgpu-vec-add`，然后执行 `setsid → cttyhack → /bin/sh`。
  前两步建立会话并安排控制终端，BusyBox 的 shell 负责解析输入。
  QEMU 用 `-chardev stdio,id=ap,…` 和 `-serial chardev:ap` 把 `ttyS0` 接到[宿主控制台](../platform/qemu/console.py)。开发镜像在客体里启动 Shell，宿主等用户按下回车再转发键盘输入并显示实际提示符。回车只控制终端交互，不提供身份认证。
  `ap.log` 记录客体输出，终端回显的命令也可能出现在日志里。运行 `poweroff -f` 可以关机。`Ctrl+C` 会送到客体，可用来中断前台命令。
- **模拟生产模式**　写回确认后打印 `production guest shell disabled` 并进入睡眠循环。
  此时没有交互提示符是预期行为。
- **服务范围**　本机的启动动作都能在两段 shell 脚本里找到。
  这里没有 Android 的 `init.rc` 解析器、Zygote、SystemServer 和桌面服务。
  要增加一个开机检查，应先确定它需要哪个分区，再决定它是否应该影响 `boot-ok`。

例如想在切根后检查卡 0 的 PCI 地址，可以先在开发模式的客体 shell 里执行下列命令。
前两条确认系统选择，接下来两条确认设备。
最后一条才真正提交 GPU 工作。

```sh
cat /proc/cmdline
cat /proc/bootconfig
ls -l /dev/accel/
ls -l /sys/class/accel/accel0/device
tgpu-vec-add 0
```

#### 5.3.4 实例　跟着 A 槽的四个参数走一遍

在宿主机上把一次正常开机的输出按原顺序筛出来。
`slot` 决定分区后缀，`version` 和 `seq` 参与核对本次确认，`life` 决定是否开放终端。

```bash
out=${OUT:-build/linux-stack}
grep -aE '^Kernel command line:|^Run /init |^TGPU: init |^TGPU: OS slot [AB] confirmed|^Run tgpu-vec-add' "$out/test-logs/linux.log"
```

这次内核命令行末尾是 `tgpu.slot=0 tgpu.version=1 tgpu.life=1 tgpu.seq=3`。
最后一个数由 S1 在 S2 返回后追加。
这四个数从哪里进来，切根时会不会丢？
先看第一段脚本如何拆开命令行。

1. **读参数**　`for` 每次取出一个参数。
   遇到 `tgpu.slot=0` 时，`${arg#*=}` 去掉等号及之前的部分，得到 `0`。
   第二个 `case` 再把 0 转成后缀 `a`。
   找不到合法槽号时，代码直接调用 `refuse`，不会自行猜一个默认槽。
2. **按后缀挂载**　`/verity` 接收数字 0。
   挂载循环使用后缀 `a`，依次寻找 `system_a`、`vendor_a`、`product_a`。
   因此日志中看见 `system_b` 时，先回看本次的 `tgpu.slot`。
3. **传给第二段脚本**　把数值代入切根时的参数列表，得到 `exec /bin/busybox switch_root /root /sbin/init 0 1 1 3`。
   切根以后，第二段通过 `$1` 到 `$4` 取出槽号、版本、生命周期和交接序号。
   它不用从挂载路径倒推版本号。
4. **确认并决定是否给终端**　设备齐全后执行 `/sbin/boot-ok 0 1 3`，检查 A 槽、版本 1 和第 3 号记录。
   成功后再查 `$3`。
   本次是 1，所以出现 `Run tgpu-vec-add`。
   若生命周期为 2，确认成功后留在睡眠循环。

这也解释了为什么同一台机器能看到 `OS slot A confirmed`，却没有 shell 提示符。
先查本次启动的生命周期以及是否打印 `production guest shell disabled`，再决定是否排查串口。

## 6 从最后一条输出反推故障位置

| 最后一个可确认的状态 | 此时还没有证明什么 | 优先核对 |
| --- | --- | --- |
| U-Boot 准备跳转 | 内核能取指并打印 | Image 入口、DTB 物理地址、`earlycon=sbi` |
| 识别到四个 CPU | NVMe 可以完成 DMA | PCIe 桥资源、翻译域、控制器队列 |
| 出现 `nvme0n1p13` | 已找到对应槽的逻辑分区 | LP 表副本、槽后缀和相对扇区 |
| 已建 verity 设备 | 文件系统每个块都能通过校验 | 首个失败的数据块及其树根 |
| 进入第二阶段 | 驱动加载和所有 probe 成功 | 模块签名、固件、每卡探测日志 |
| 六个节点齐全 | 本次尝试已持久确认 | 最新 `misc` 的序号、槽号与回写结果 |

内核入口之后的公共初始化在 [init/main.c](../linux-6.18/init/main.c)。
本板切根前后的决策分别在 [首阶段 init](../platform/linux/initramfs/init) 和 [第二阶段 init](../platform/linux/rootfs/init)。

## 7 设备节点已经出现，怎么验证驱动真能用

假设 `/dev/accel/accel0` 已经出现，但分配显存后另一个进程竟能释放它。此时先把问题缩小到驱动如何查找对象。两个文件描述符都指向卡 0，能否访问某块内存取决于各自打开设备时得到的 Context。

### 7.1 先从用户态直接发请求

`make test-kselftest` 会让 [tgpu_ioctl.c](../linux-6.18/tools/testing/selftests/drivers/tgpu/tgpu_ioctl.c) 对同一设备独立执行两次 `open`，得到 A 和 B。它直接发 `DRM_IOCTL_TGPU_EXEC`，避免用户库提前拦下错误参数。

1. 从 A 和 B 各查询一次设备。两次应得到不同的 Context ID。这里必须分别打开，`dup` 得到的描述符会共享同一打开文件。
2. A 申请 65537 字节，刚好跨过一页。测试检查返回的 GPUVA 按 64 KiB 对齐，保留返回的句柄。
3. B 的对象表为空。B 使用这个数字申请释放，应返回 `-ENOENT`。如果返回成功，检查 [tgpu_memory](../linux-6.18/drivers/gpu/tgpu/tgpu_mem.c) 是否按本次打开得到的 Context 查表。
4. A 自己释放一次应成功，再释放应得到 `-ENOENT`。这两步分别验证 B 的失败没改变 A 的对象，以及第一次合法释放确实移除了句柄。

### 7.2 再向下检查页表和命令环

`make test-kunit` 在加载签名模块时执行 [三个 KUnit 用例](../linux-6.18/drivers/gpu/tgpu/tgpu_kunit.c)，直接调用驱动使用的两个判断函数。

- **页表**　同一个 Managed 页尚在主存时保留显存偏移和 `MANAGED` 标志，设备访问会请求迁移。设置驻留位后，叶项才带有效位和读写权限。权限清零时应返回空项。
- **环容量**　`HEAD=193`、`TAIL=256` 时有 63 项在环上，还可写一个。`TAIL=257` 时差值达到 64，环满。两者取模都等于 1，单看槽号会把满环当成空环。

如果上面两组都通过，仍要检查设备执行。`make test-igt` 的 `managed-fault` 用例同时核对 32 个 lane 的结果和三条缺页记录。只对结果无法确认是否发生过迁移，只数缺页也无法确认 Warp 恢复后算对了。

若 `make test-ltp` 的 `eventfd01` 报 `SKIP`，先在该批次的 `serial/ltp.log` 查跳过原因。LTP 会读取客体的 `/proc/config.gz`，所以还要确认测试镜像里能执行 `zcat`。缺少解压工具会让测试在调用目标系统调用前就退出。
