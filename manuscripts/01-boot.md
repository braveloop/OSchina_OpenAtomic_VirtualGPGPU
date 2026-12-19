# 第01章　启动链与固件交接

本章按 RV64 虚拟开发板冷启动的顺序，说明 CPU 从第一条指令到串口出现 Linux 命令行，中间分别执行了哪些程序。
以新盘第一次选中 A 槽为例，最后再看三种真实的失败记录。

**完整启动顺序**

- **启动准备**　复位向量 → BROM → SE FW → PM → U-Boot SPL → OpenSBI → U-Boot 主程序。
- **系统加载**　ABSelect（S1）→ 槽内加载器（S2）→ 返回 S1 → 关闭启动盘 → `booti` → Linux。
- **Init**　首阶段挂载 → 板型与文件检查 → 切换根目录 → 第二阶段加载驱动 → 确认系统槽。

**启动时先看哪路串口？**

执行 `make run` 即可在同一终端看到两路输出。先看 SE 的 `GBI A verified` 或 `GBI B verified`，再看 AP 的 `U-Boot SPL`。第一行表明固件包通过验证，第二行表明 SPL 已开始执行。只有第一行时，还不能断定交接完成。

| 串口 | 谁在输出 | 去哪里看 | 能否输入 |
| --- | --- | --- | --- |
| SE · UART1 | BROM → SE FW → PM 检查 → BROM 报告整包结果 | `se.log` 和启动终端 | 只输出，不接收键盘输入 |
| AP · UART0 | PBL（U-Boot SPL）→ OpenSBI → U-Boot → S1/S2 → Linux → 两阶段 init | `ap.log` 和启动终端 | 开发态恢复协议或 Linux shell 接收输入 |

[虚拟板](../qemu-10.2.50/hw/riscv/virt.c)为这两路各建一个 16550 串口。
固件写不同的 MMIO 地址，宿主分别记到两个文件。即使两边打印完全相同的文字，来源也由端口决定。

- **SE 口**　`tgpu-se-uart=on` 在八个 virtio-mmio 窗口之后启用 `0x10009000`，接中断源 12。
  [BROM](../platform/boot/bootrom/auth.c) 轮询发送保持寄存器空闲位，向偏移 0 逐字节写入。超过轮询预算就放弃本次打印，验签仍按原来的条件执行。
  SE 调用 BROM 传入的输出函数。`TGPU PM` 由 SE 根据 PM 的返回值打印，PM 自身只管理放行标志。
- **AP 口**　`0x10000000` 接中断源 10。SPL 开始使用这一路，设备树的 `/chosen/stdout-path` 与 `serial0` 仍指向它，Linux 使用 `ttyS0`。
  SE 的 UART 只供早期固件使用，不列入 AP 设备树。两路串口分开了日志，板上没有因此增加安全核或硬件访问隔离。
- **宿主接线**　[virt.sh](../platform/qemu/virt.sh) 先接 AP 的 `stdio`，再接 SE 的 `null` 后端。顺序决定 `serial_hd(0)` 和 `serial_hd(1)`。
  两边的 `logfile` 都记录设备发送的字节。串口编号决定硬件接线，屏幕上仍是 SE 先输出。

**怎样从启动日志进入命令行？**

下面是远程服务器用开发镜像启动一次的终端节选。第一行给出计时起点的 UTC 时间，左侧的秒数从 BROM 第一行算起。看到 `[AP] Linux 已就绪` 后，单独按一次 Enter。等 `~ #` 出现，输入 `tgpu-vec-add 0`。

```text
[控制台] 串口计时起点 2026-12-19 15:20:13.424521 UTC
[0.000000s] [SE] [DEBUG] [BROM] M-mode verifier entry, reading OTP policy
[0.000408s] [SE] [INFO] [BROM] TGPU BROM: checking GBI A
[0.150862s] [SE] [INFO] [SE] TGPU SE: RAM check passed
[0.151231s] [SE] [INFO] [PM] TGPU PM: hart gate closed
[0.185289s] [SE] [INFO] [BROM] TGPU BROM: GBI A verified (P-384/SHA-384)
[0.195458s] [SE → AP] 切换到 AP 串口 UART0
[0.195519s] [AP] [INFO] [SPL] U-Boot SPL 2025.10 (Dec 19 2026 - 23:12:18 +0800)
[0.214451s] [AP] [DEBUG] [SPL] loaded opensbi dst=0x80100000 bytes=273048
[0.245493s] [AP] [INFO] [OpenSBI] OpenSBI v1.7
[0.300722s] [AP] [INFO] [U-BOOT] U-Boot 2025.10 (Dec 19 2026 - 23:12:18 +0800)
[0.647860s] [AP] [DEBUG] [NVME] admin SQ/CQ online qid=0 depth=2 cq_phase=1
[1.199390s] [AP] [DEBUG] [AVB] avb_slot_verify slot=a rc=0 elapsed_ms=472
[1.391169s] [AP] [INFO] [U-BOOT] Starting kernel ...
...
[2.810221s] [AP] [WARN] [LINUX] pci-host-generic 30000000.pci: Memory resource size exceeds max for 32 bits
[3.068665s] [AP] [INFO] [INIT] Run /init as init process
[3.594948s] [AP] [DEBUG] [GPU] tgpu 0000:01:00.0: compute ring base=0x0 entries=64 control=0x3
[4.225243s] [AP] [INFO] [INIT] TGPU: OS slot A confirmed
[4.257425s] [AP] [INFO] [INIT] Run tgpu-vec-add [card ordinal] to submit a SIMT kernel.
[AP] Linux 已就绪，启动耗时 4.257 秒。按 Enter 进入命令行。正常关机请执行 poweroff -f
~ # tgpu-vec-add 0
accel0 dma RV32 vec_add: 32/32 lanes, C[0]=1 C[31]=94
~ # poweroff -f
<0>reboot: Power down
```

1. **看 SE 日志。** [控制台程序](../platform/qemu/console.py) 从本轮 `se.log` 读取每行的时间戳和正文。第一条记录的时间为零点。固件启动期间提前按下的键会被丢弃。
2. **切换到 AP。** 收到 AP 的第一个字节后，控制台先读完 SE 的末尾，再提示 `[SE → AP]`。AP 输出逐行取 `ap.log` 中的时间戳，继续用 SE 的零点。若 BROM 验证两包都失败，AP 没有输出，屏幕也不会出现切换提示。
3. **确认 Linux 就绪。** [第二阶段 init](../platform/linux/rootfs/init) 加载驱动、检查六个设备节点并确认系统槽，然后列出加速卡。开发镜像在这之后打印 `Run tgpu-vec-add`。本轮系统槽在 4.225 秒确认，开发终端在 4.257 秒收到就绪标记。量产镜像用 `production guest shell disabled` 作为计时终点，并保持命令行关闭。
4. **激活开发终端。** 按一次回车，宿主显示 BusyBox Shell 实际发来的提示符并转发按键。等回车的时间不计入启动耗时，后续命令和输出也不加时间前缀。回车只激活键盘，不参与权限校验。通过管道输入的命令无需额外回车。自动测试用 `virt.sh batch` 直接操作 AP。
5. **退出。** 正常执行 `poweroff -f`。在 Shell 中按 Ctrl+C 可以中断前台程序。客体无法接受命令时，Ctrl+] 可以强制结束这次虚拟机，未写回的客体数据可能丢失。

**这次启动到底打印了多少行？**

执行 `make boot-status`。上面这轮从 BROM 首条记录到开发终端就绪，SE 有 31 行，AP 有 1,479 行，共 1,510 条非空记录。控制台的切换提示、等待回车的时间和后续 Shell 输入都不计入。下表用同一份记录回放，行数会随镜像、探测结果和回退次数变化。

| 想看什么 | 如何查看 | 本轮行数 |
| --- | --- | ---: |
| 常规启动、警告和错误 | `make boot-log LOG_LEVEL=INFO`，也可写 `RELEASE` | 502 |
| 每个初始化函数的返回值与耗时，省略调用入口 | `make boot-log LOG_LEVEL=NORMAL` | 1,166 |
| 同时看入口和返回，追最后一个没有返回的函数 | `make boot-log`，默认 `DEBUG` | 1,498 |
| 再展开 SE 回读、IOMMU 表切换和验签细节 | `make boot-log LOG_LEVEL=TRACE` | 1,510 |

表中只统计就绪标记之前及标记本身。`make boot-log` 还会回放关机等后续串口记录。只查警告和错误可以执行 `make boot-log LOG_LEVEL=WARN`，只查错误用 `ERROR`。`make run`、`make boot-live` 和 `make boot-status` 接受相同的 `LOG_LEVEL`。`make boot-status` 的阶段判断始终读取原始记录。

**怎么用这些日志判断卡在哪一步？**

1. **SE 已校验，AP 没有输出。** 对照 `hart gate closed`、各段镜像的目的地址和校验结果、`hart release accepted`，最后再看 SPL 横幅。这里记录的是虚拟板上对 RAM 的读写检查和 hart 放行，无法据此判断实体板的 DDR 训练或电源时序。
2. **SPL 能运行，找不到启动盘。** 先核对 PCIe 根端口的总线号、桥窗口和 NVMe 的 BAR，再看 IOMMU 的 RID 和 DDTP 读回值。`admin SQ/CQ online` 说明管理队列已初始化，还要看到控制器就绪、IO 队列和 `Identify namespace`。若后面已出现 `avb_slot_verify`，说明 S1 已经能读到待校验镜像。
3. **Linux 启动慢。** 开发模式的 [S2](../platform/boot/s2/loader.c) 加入 `initcall_debug`。本轮有 332 组调用和返回，共 664 条。看 `returned ... after ... usecs` 找耗时较长的初始化函数。只看到入口时先核实串口记录完整，再查该函数在等哪个资源。第二阶段 init 在进入 Shell 前调低控制台输出级别。
4. **看到 PCI 资源警告。** 本轮出现了 `Memory resource size exceeds max for 32 bits`。继续按 BDF 查每张卡的 BAR2、IOMMU 组、MSI-X 和双环配置。本轮六卡均注册成功，卡 0 的向量加结果正确。`compute ring base=0x0` 是[驱动配置](../linux-6.18/drivers/gpu/tgpu/tgpu_hw.c)的显存起始偏移，拷贝环另从 `0x1000` 开始。

**日志级别从哪里来？** 开发固件显式写入模块和级别。Linux 通过 `console_msg_format=syslog` 保留消息优先级，宿主把它转换为屏幕上的级别。没有标签的旧固件文本由[日志程序](../platform/qemu/bootlog.py)按阶段和关键词归类，排错时还应核对原文。`RELEASE` 只是显示方式。量产镜像在源头关闭新增的开发输出，切到 `TRACE` 也读不到未产生的记录。

**为什么量产设备能看到日志，却不能敲命令？**

能读日志、能向串口写入、系统启动了 Shell，是三个不同条件。
[TI J784S4 的 QNX 参考配置](https://software-dl.ti.com/jacinto7/esd/processor-sdk-qnx-j784s4/10_01_00_04/exports/docs/build_steps_j784s4.html) 把 SBL 和 BootAPP 的日志放在 MCU UART1，把 U-Boot 和 QNX 放在 Main UART0。
[ChromeOS 的调试接口说明](https://chromium.googlesource.com/chromiumos/platform/ec/+/cr50_stab/docs/case_closed_debugging_gsc.md) 还区分了串口通路和系统权限。即使调试芯片可读写 AP 串口，量产设备也可以关闭 AP 控制台。

本项目分别处理这几种情况。

- **开发镜像正常启动**　回车激活的交互方式参考 [OpenWrt askfirst](https://github.com/openwrt/procd/blob/master/utils/askfirst.c)。OpenWrt 在系统内等待回车，本项目由宿主控制显示和按键转发。
- **开发态两槽不可用**　看到 `TGPU: minifastboot` 时，可以输入 `getvar:slot-count` 查看返回的 `OKAY2`。此时 S1 正在处理恢复协议，不能执行 Linux 命令。
- **模拟生产镜像**　客体 init 打印 `production guest shell disabled` 后进入等待，按回车也没有 Shell。U-Boot 继续使用 `BOOTDELAY=-2`，启动阶段不会被按键打断。

| 设计职责 | 这块开发板的实现 | 怎样确认已经交接 |
| --- | --- | --- |
| 固定的第一段验证程序 | 宿主指定 BROM 和只读 OTP | 收到 `SE verified` |
| 准备运行内存，控制其他核启动 | SE 检查 RAM，PM 控制共享标志 | SPL 开始输出版本 |
| 早期加载器 PBL | U-Boot SPL 选择已签名 FIT 配置 | OpenSBI 开始报告平台信息 |
| 保留高特权运行时 | M 模式的 OpenSBI | 下一阶段入口和 S 模式正确 |
| 提供启动设备与加载服务 | U-Boot 主程序、内建 S1 命令 | 识别启动盘和命名空间 |
| 加载操作系统 | NVMe A/B 两份 S2，使用 S1 服务 | 内核打印启动 hart 和版本 |
| 准备用户空间 | Linux 内存盘和磁盘中的两段 init | 串口确认本次系统槽 |

平台没有独立安全核、TEE、UEFI 或 Android 应用框架。
下文按本板实际执行的固件、加载器和用户进程说明每一步交接。

## 1 启动准备

### 1.1 BROM（BootROM）

- **位置**　[QEMU virt 板级代码](../qemu-10.2.50/hw/riscv/virt.c) 在 `0x1000` 放复位跳板。
  启动脚本用 `-bios brom.elf` 指定本项目的验证程序，[链接脚本](../platform/boot/bootrom/rom.ld) 把入口放在 `0x87000000`。
- **输入**　`otp.bin` 模拟 4 KiB 的一次性配置区，映射到 `0x10101000`。
  `flash.bin` 是 32 MiB 的只读 NOR 镜像，从 `0x20000000` 开始。
  前者保存信任依据，后者保存待检查的程序。
- **作用**　让第一个执行的固件有明确的来源。
  这里信任的是宿主机指定的 BROM 和 OTP，宿主机本身属于信任范围。
  真机的片内 ROM、熔丝和物理防写不在模型内。

#### 1.1.1 上电前的板级布局

- **执行环境**　QEMU 创建 4 个 RV64 硬件线程（hart）、2 GiB RAM、两路串口、中断控制器和 PCIe 主桥。
  此时主桥下已经挂了设备，但客体固件还没为启动盘配置队列。
- **起点**　复位向量负责把执行权送给 `brom.elf`。
  BROM 在客体 RAM 中执行。固定它与 OTP 内容的责任在宿主启动环境。
- **早期固件**　只读 pflash 可通过客体物理地址直接读。
  BROM 因此可以在 PCIe 和 NVMe 驱动出现前找到 SE、PM 和 SPL。
- **系统盘**　`nvme.img` 对宿主是文件，对客体是按块访问的盘。
  S1 必须先建立 PCIe、DMA 和 NVMe 队列，才有办法读取选槽记录。
  把系统放在另一块介质，也让系统更新不必同时改写早期固件。

**为什么复位时要准备两种存储？**

1. CPU 可以从 NOR 的映射区直接取数据。
   BROM 只要知道包的固定偏移，就能访问第一份清单。
2. NVMe 暴露的是控制器寄存器。要读一个扇区，必须先有队列、主存缓冲和允许该控制器使用的 DMA 地址。
3. 因此负责把 NVMe 准备好的那段程序必须能从别处启动。
   本板把它编进 NOR 里的 U-Boot。
4. 系统镜像则放在 NVMe。更新一套内核和根文件系统时，可以保留另一套系统和独立的早期启动入口。

#### 1.1.2 先区分文件偏移、物理地址和执行地址

以主包里的 SE 为例。它从 `flash.bin` 的 `0x41000` 开始。
加上 NOR 的映射基址，CPU 读取源数据的地址是 `0x20041000`。
校验后 CPU 去 `0x86200000` 取指。
第一个数用于制盘，第二个用于读介质，第三个用于执行。
排查“镜像存在却跳不到入口”时，要逐项对上。

#### 1.1.3 bootloader1、bootloader2 和 bootloader3

- **位置**　签名工具生成 32 MiB 的 `flash.bin`。
  `QEMU` 把它映射到客体物理地址 `0x20000000`。
- **作用**　保存两份可独立检查的固件包 GBI。
  每份占 4 MiB，主、副两份在文件中的起点分别是 `0x40000` 和 `0x440000`。
- **读表方法**　下表的偏移从一份 GBI 的开头算。
  以 A 包为例，U-Boot 所在的文件位置是 `0x40000 + 0x200000 = 0x240000`。
  固件读这个位置时用的客体地址就是 `0x20240000`。

| 区域 | 相对偏移 | 内容 | 放到哪里 |
| --- | --- | --- | --- |
| bootloader1 | `0x000000` | GBI v2 头、签名与委派证书 | ROM 原地读取 |
| bootloader1 | `0x001000`、`0x011000` | SE 和 PM | `0x86200000`、`0x86300000` |
| bootloader1 | `0x021000`、`0x080000` | PBL 即 U-Boot SPL、SPL 控制树 | `0x80000000`、`0x86000000` |
| bootloader2 | `0x100000` | 固件 FIT 前段，含 OpenSBI | 暂存到 `0x80200000` |
| bootloader3 | `0x200000` | 从 U-Boot 数据开始的 FIT 后段，含控制树和签名配置 | 紧接上一段 |

打包时，`mkimage` 先签好一份完整的 `firmware.itb`。
工具在 FIT 中找到唯一的 U-Boot 二进制，从它的第一个字节切开，分别存到 bootloader2 和 bootloader3。
开机时 SE 调用 ROM 的加载接口，把两段连续放回内存。
SPL 收到的仍是一份完整的 FIT，可以照常验签。

三个名称标识同一包内的布局区域。
固件主备各有完整的一套区域。
另一份包从 `0x20440000` 开始，其 SE 的源地址为 `0x20441000`，校验成功后仍去 `0x86200000` 执行。
切换副本改变了代码来源，后级入口的约定保持不变。

#### 1.1.4 上电后哪个核先工作？

各 hart 进入 [`_start`](../platform/boot/bootrom/start.S) 后关闭中断，只有 hart 0 建栈并调用 [`authenticate`](../platform/boot/bootrom/auth.c)。
其余三个 hart 反复读取同一个 `ready`。
这样，只有一个执行者写入下一阶段要运行的内存。

1. `authenticate` 检查 OTP 中的标识、生命周期、调试限制和最低允许版本。
   开发镜像对全空 OTP 有专门处理，见[Security](02-security.md)。
2. `boot_slot` 先从 `0x20040000` 读取 NOR A 包。
   核对清单格式、版本、根公钥摘要、启动公钥授权和清单签名，再检查六项载荷的偏移与长度。
3. `load_verified(base, 0)` 把 SE 复制到 RAM，对**实际将执行的副本**计算摘要。
   通过后打印 `SE verified`，执行 `fence.i`，进入 SE。
4. 如果 A 包验证失败，或者 SE 在放行其他 hart 前返回失败，BROM 再试 `0x20440000` 的 B 包。
   两个包都不能用时打印 `Authentication Fail` 并停在等待循环里。

此时还没有读取 NVMe。**NOR 选 B 后，系统仍然可以从 NVMe 的 A 槽启动。**
本章末尾有这次试验的串口记录。

**哪一段才是 CPU 执行的第一条指令？**

QEMU 先生成一小段机器复位代码，供所有 hart 从 `0x1000` 开始执行。
它提供 hart 编号和平台参数，把控制权送到指定固件入口。
当前脚本指定 `-bios brom.elf`，所以接下来运行的是 ELF 装载地址上的验证程序。
在这条路径中，NOR 的首地址、GBI A 的起点和 BROM 的入口是三个不同的位置。

**为什么验证失败之前其他核不能放行？**

- SPL 的入口地址固定。加载过程中同一片 RAM 先后可能存放未写完的数据、A 包副本或 B 包副本。
- 如果其他核在完成校验前就开始取指，主核即使发现错误，已经执行的指令也无法收回。
- 所以等待发生在最早的入口。放行后所有 hart 都从同一份已完成装载的 SPL 起步。
- 这个标志只控制早期启动。稍后 Linux 将哪个 hart 加入调度，另有自己的启动协议。

### 1.2 SE FW（安全启动准备）

- **位置**　NOR 包内偏移 `0x1000`，运行地址 `0x86200000`，入口 [`se_main`](../platform/boot/early/se.c)。
- **作用**　先检查一小块 RAM，再通过 BROM 传入的 `load` 回调装载后续程序。
  回调的两个参数分别是当前 NOR 包的基址和清单项编号。
- **关键点**　SE 从 `0x86400000` 起写入 256 个 64 位机器字，内容为 `0x5a5a5a5a ^ i`，随后逐个读回。
  通过只说明这 2 KiB 可按预期读写。QEMU 已经提供 RAM，项目没有模拟 DDR 训练或另起一个安全核。

**加载失败时由谁决定重试？**

1. BROM 把当前包基址、放行标志、验证加载接口和串口输出接口交给 SE。
2. SE 先用固定测试区做写后读回。测试区与待执行的 SE、PM 和 SPL 分开，避免检查 RAM 时破坏程序。
3. SE 请求装入 PM。加载接口负责按照清单找数据，拷贝后比对摘要。
   SE 要等返回成功才把 PM 的地址当作入口。
4. PM 确认其他核仍在等待。随后 SE 依次请求 SPL、SPL 设备树、FIT 前段和后段。
5. 任一请求失败都沿调用关系返回。BROM 仍然知道失败的是哪个包，可以重新从另一份清单开始。
6. 全部成功后才进入 PM 的第二次调用。此时串口能看到 `verified PBL, firmware and SPL DT`。

如果只看到 `RAM check passed`，接着出现 `bad payload digest, PM`，最早未通过的是 PM 的内容检查。
这个现场不能说明 PM 已经执行，更不能据此推断发生了电源故障。

### 1.3 PM（其他 hart 的放行条件）

- **位置**　NOR 包内偏移 `0x11000`，运行地址 `0x86300000`，入口 `pm_main`。
- **作用**　在启动核完成检查前，让其余三个 hart 等在复位代码中。
- **第一次调用**　`pm(ready, 0)` 检查放行标志仍为 0。
  成功后，由调用者 SE 输出 `TGPU PM: hart gate closed`。
- **第二次调用**　四项载荷全部通过后，`pm(ready, 1)` 先做内存屏障，再把 `ready` 写成 1。
  这是本板模拟的多核放行操作。电源轨、时钟和 PMIC 没有在这里建模。

等待方看到 `ready=1` 后先执行 `fence r, rw`，再执行 `fence.i`，然后把自己的 hart 编号放入 `a0`，SPL 设备树地址 `0x86000000` 放入 `a1`，跳到 `0x80000000`。
hart 0 则在 SE 返回后走到同一段汇编。

**排查**　若串口只有 `hart gate closed`，先查后续四个清单项和是否重试了 B 包。
此时连 SPL 都还没接到控制权，查 Linux 驱动不会得到原因。

**主核与等待核各自要保证什么？**

| 时刻 | hart 0 做什么 | 其他 hart 能做什么 |
| --- | --- | --- |
| 复位 | 建立栈，开始校验 | 在共享字上等待 |
| PM 第一次被调用 | 确认标志还为 0 | 继续等 |
| SPL、树和 FIT 装载完 | 先排序前面的写入，再写 1 | 看到 1 后才继续 |
| 进入 SPL | 从 ROM 返回到共同入口 | 排序读取，同步本核的取指视图 |

`fence rw,rw` 处理的是数据访问顺序。
`fence.i` 解决另一个问题，CPU 刚写入 RAM 的内容马上会被当作指令执行，每个即将取指的核都要同步自己的取指视图。
这两项操作都不负责检查数字签名。

### 1.4 PBL（U-Boot SPL）

- **位置**　源码在 U-Boot 的 SPL 目录，输出为 `uboot/spl/u-boot-spl.bin`。
  它存放在 NOR 包内偏移 `0x21000`，运行于 `0x80000000`。
- **输入**　`spl.dtb` 带有签名验证用的 `key-spl`。
  RAM 中的 `firmware.itb` 包含 OpenSBI、U-Boot 主程序和另一份控制设备树。
- **分工**　前一级按 NOR 清单检查写到 RAM 的字节。
  SPL 按 FIT 配置选择这次要启动的程序组合，再核对组合中的镜像。
  FIT 是把多个镜像和启动配置放在一起的容器。

对照 [`spl_load_simple_fit`](../u-boot-2025.10/common/spl/spl_fit.c) 和串口看这四项检查。

```text
## Checking hash(es) for config boot ... sha256,rsa3072:spl+ OK
## Checking hash(es) for Image opensbi ... sha256+ OK
## Checking hash(es) for Image uboot ... sha256+ OK
## Checking hash(es) for Image board ... sha256+ OK
```

1. `config boot` 把 `firmware` 指向 OpenSBI，把 `loadables` 指向 U-Boot，把 `fdt` 指向控制树。
   第一行确认这组选择的签名。
2. 后面三行分别确认三个镜像的内容。OpenSBI 装到 `0x80100000`，U-Boot 装到 `0x81200000`，控制树装到 `0x86080000`。
3. SPL 准备好下一阶段的入口和参数后进入 OpenSBI。
   如果有 `GBI A verified`，随后却出现 `Failed to verify required signature`，应先看 SPL 的公钥和这份 FIT，NVMe 的 A/B 选择还没开始。

**为什么日志写着 Trying to boot from RAM？**

SE 已经把 FIT 放到 `0x80200000`。
SPL 配置的 RAM 加载地址正是这里。
因此它读到的是内存里拼好的 FIT，早期这次读取与后来 S1 的 NVMe 读盘相隔几个阶段。

SPL 使用的设备树告诉它怎样访问平台以及信任哪把验证密钥。
FIT 通过检查以后，SPL 还要准备一份描述下一阶段的信息，告诉 OpenSBI 在启动后进入哪个地址、使用哪一特权级。
交给 OpenSBI 的控制树和 U-Boot 主程序属于同一套已验证的配置。

### 1.5 OpenSBI（机器模式运行时）

- **位置**　构建脚本从 `qemu-10.2.50/pc-bios/` 取出 `opensbi-riscv64-generic-fw_dynamic.bin`，打进固件 FIT。
- **作用**　OpenSBI 在机器模式（M 模式）提供运行时服务。
  后续 U-Boot 和 Linux 在监督模式（S 模式）运行，需要机器模式协助时可以通过 SBI 请求定时器、核间中断等服务。
- **交接**　`spl_opensbi.c` 填写下一阶段地址与特权级。
  启动时核对以下三行即可知道 OpenSBI 准备跳到哪里。

```text
Domain0 Next Address        : 0x0000000081200000
Domain0 Next Arg1           : 0x0000000086080000
Domain0 Next Mode           : S-mode
```

`Next Arg1` 是 U-Boot 要用的控制树地址。
它和前面交给 SPL 的 `0x86000000` 相差 `0x80000`。
排查公钥问题时要分清这两棵树。

**哪些服务在跳转后仍然存在？**

本次固件横幅为 `OpenSBI v1.7`，对外报告 SBI 规范版本 3.0。
前者是固件实现版本，后者是监督态程序能够使用的接口版本。
Linux 进入 S 模式以后仍可向 M 模式请求服务。

- **核管理**　Linux 通过 HSM 启动其他 hart，给出新的内核入口。
  PM 放行过的核还需要进入 Linux 自己的启动流程。
- **核间协作**　SBI 提供 IPI、RFENCE 等接口。
  内核会按实际平台能力选择相应的后端。
- **复位与关机**　固件报告系统复位服务。客体关机后，宿主侧的 QEMU 进程可以结束。

Linux 串口中可以核对两个保留区。
`0x80100000～0x8013ffff` 覆盖 256 KiB，`0x80140000～0x8015ffff` 覆盖 128 KiB。
这两段对应仍由 M 模式使用的区域。
内核把它们作为不可普通分配的区域，避免把仍在工作的固件内存交给应用。

### 1.6 U-Boot 主程序（平台启动环境）

- **位置**　固件 FIT 中的 U-Boot，初始地址 `0x81200000`，在 S 模式执行。
- **职责**　准备串口、设备模型和动态内存，建立能执行板级启动命令的环境。
- **启动策略**　构建时选择 `tgpu_boot` 作为默认命令。
  环境来自编译配置，串口显示 `Loading Environment from nowhere... OK`。
- **交接**　S1 已经编进这个程序。看到主程序版本后无需再从磁盘寻找一份 S1。

串口中有两次 U-Boot 名称，带 SPL 的横幅在 OpenSBI 之前，主程序横幅在它之后。
如果第一条已经出现，第二条没有出现，排查范围在 FIT 装载、签名检查和 OpenSBI 交接。
此时仍不涉及系统分区。

## 2 系统加载

- **NOR 主备**　由 BROM 决定。它回答这次由哪一份固件继续启动。
- **NVMe 系统槽**　由 S1 决定。它回答这次尝试哪一套加载器、内核和根文件系统。
  系统槽的写回不会更换本次正在执行的 BROM 或 SPL。

### 2.1 ABSelect（S1）怎样选出一套系统

**为什么把加载器拆成两段？**

S1 有读盘、验签、写回和受限恢复能力。只要 NOR 固件还能运行，就能检查两个系统槽。
S2 与当前系统一起更新，负责理解本版启动镜像的布局。
这样更新镜像格式时仍有一段可独立运行的代码决定该尝试哪一份。

#### 2.1.1 取得启动盘

1. 对 `00:09.0` 的存储根端口完成复位和链路状态检查，建立下游总线号。
2. 识别 `07:00.0` 的控制器，给系统 IOMMU 和控制器分配寄存器窗口。
3. 只给启动盘的请求者 ID `0x0700` 配置临时 DMA 翻译。
   此时的队列页和数据页都要允许盘访问。
4. 建立 NVMe 管理队列，协商数量并创建一对读写队列，再查询控制器与命名空间。
   检查 NSID、块大小和容量。
5. 核对 GPT 的分区位置、长度和名称，读出 p15 开头两个扇区。
   到这一步才有了选槽依据。

没有检测到盘和没有可用的系统槽是两种不同的现场。
前者连 `misc` 都无法读取，后者已经具备通过盘上的记录判断系统状态的条件。
从控制器到宿主文件的实际读盘过程见[NVMe](05-nvme.md)。

#### 2.1.2 读取并更新 misc

每个扇区都保存了 A 和 B 两套状态。
先检查记录格式、活动槽和 CRC，再从有效记录中选较新的一个。
不能把扇区 0 当作槽 A、扇区 1 当作槽 B。

| 属性 | A 初值 | B 初值 | 对选择的影响 |
| --- | --- | --- | --- |
| `priority` | 15 | 14 | 两槽都合格时先看优先级，同分参考上次活动槽 |
| `bootable` | 1 | 1 | 为 0 时不参加本轮选择 |
| `successful_boot` | 0 | 0 | Linux 是否已经确认过这一槽 |
| `tries_remaining` | 7 | 7 | 未确认槽还可以尝试几次 |
| `pending` | 0 | 0 | 已确认槽还有几次交接没有收到确认 |

**新盘第一次选 A**

1. 当前有效记录序号为 1。两个槽都能启动，A 优先。
2. A 从 7 次扣到 6 次，写另一个扇区，记录序号变成 2。
   写后读回确认。
3. S1 验证并调用 A 的 S2。系统验证成功，写入实际系统版本，记录序号变成 3。
4. 命令行携带 `tgpu.seq=3`。Linux 只能确认这个序号对应的启动。
5. 如果成功写回，下一份记录序号为 4，A 的成功位变成 1。

**后续重启如何处理**

- 新槽最后一次尝试会把 1 扣到 0，同时取消后续候选资格。
  这次已经取得的执行机会仍可使用，成功后能恢复资格。
- 已确认的槽不再消耗新槽次数。每次系统验证通过并准备交接时才增加 `pending`，收到确认后清零。
- 若连续三次没有确认，下一次 S1 检查时停用它并重选。
  这里依赖下一次开机，不会靠计数器自动重启卡死的机器。
- 若两槽均不合格，开发生命周期可进入串口恢复。
  模拟生产策略关闭存储并停机。

### 2.2 槽内加载器（S2）

#### 2.2.1 LoadImageAndAuth　先确认启动所需的内容

以 A 槽为例，先加载 p1 的 `s2_a`。
S1 根据控制树中的密钥验证 S2 FIT，核对槽号、版本和证书摘要，再把程序代码放在 `0x88800000`。
S2 带着本槽使用的 AVB 公钥，请求 S1 的 libavb 服务读取如下内容。

| 镜像 | A / B 分区 | 本阶段要得到什么 |
| --- | --- | --- |
| boot | p3 / p4 | 内核 Image 和基本命令行 |
| init_boot | p5 / p6 | 通用内存盘，含 BusyBox 与首阶段脚本 |
| vendor_boot | p7 / p8 | 板级内存盘、基础 bootconfig 和板级命令行 |
| dtbo | p9 / p10 | 完整的 Linux DTB |
| vbmeta | p11 / p12 | 认证上面各项及后续文件系统的验证依据 |

1. 主 vbmeta 的公钥须与已授权 S2 提供的一致。
2. `boot` 使用链式子表，主表指定验证子表的公钥。
   其余三个小镜像由对应的摘要描述符检查。
3. 两份表还要满足本槽版本和标志要求。启动时把两份元数据的组合摘要传到 Linux。
4. 大分区留在 p13 的 `super` 内。
   此时先取得它们的可信树根，Linux 挂载和读块时再检查实际内容。

分开验证的理由是启动内核只需要有限的镜像。
即使每次都在加载器里扫描整盘，也无法保护 Linux 稍后重新读取的每一块数据。
哪一级有权批准下一份公钥，见[Security](02-security.md)。

#### 2.2.2 BootLinux　把镜像摆进内存

1. **Kernel**　从已验证的 boot 缓冲里去掉头部，将原始 Image 复制到 `0x80400000`。
2. **Ramdisk**　从 `0x89000000` 起拼接通用包和板级包。
   前者提供脚本解释器，后者提供校验工具及预期的逻辑分区表摘要。
3. **Cmdline**　合并两份镜像的固定参数以及槽号、生命周期、版本等动态参数。
   本次记录号要等 S1 持久化后才追加。
4. **Bootconfig**　加入板型、vbmeta 组合摘要、验证状态和槽后缀。
   补齐后写长度、校验和及结束标志，计入内存盘总长度。
5. **DTB**　把 `dtbo` 分区中的完整树放到 `0x88000000`。
   本板这里使用完整树，不需要再叠加一份外部板级树。
6. **返回**　S2 将内存盘总长和命令行交回 S1。
   它没有独立的磁盘驱动，也不直接跳转到内核。

**U-Boot 最后的移交**

这里有两种不同的失败。验证阶段由 S1 掌控，仍有机会换槽。
硬件停机无法确认时，继续启动可能让设备改写 Linux 正要接管的内存，必须停在移交之前。
具体的选择与写回顺序见[U-Boot](03-u-boot.md)。

1. S1 确认这一轮记录已经持久化，设置 `bootargs`。
2. 关闭 NVMe，确认控制器停止，清总线主控并关闭临时翻译目录。
   这样固件使用过的 RAM 才能安全地被 Linux 复用。
3. `booti` 按 Image 头部信息安排最终入口。
   本次串口显示从 `0x80400000` 移到 `0x80200000`。
4. U-Boot 准备最终设备树，在 `/chosen` 传递命令行和内存盘边界。
5. 最后按 RV64 启动协议进入 Linux。
   `a0` 给出启动 hart，`a1` 给出最终 DTB 的物理地址。

**为什么 `0x80200000` 又出现了一次？**

启动早期这里保存整份固件 FIT。此时 OpenSBI 和 U-Boot 已经装入各自的执行区域，U-Boot 主程序也已完成重定位。
内核最终入口可以复用早期暂存区。
相同的地址出现在两个阶段，要结合内容最后一次被读取的时刻判断是否冲突。

#### 2.2.3 Kernel　接管机器与设备

| 交接内容 | 提供方 | 消费方 | 丢失时的表现 |
| --- | --- | --- | --- |
| 启动 hart 编号和最终 DTB 地址 | U-Boot，以 `a0`、`a1` 传入 | 内核早期入口 | 内核找不到正确的板级描述 |
| 内存盘边界 | DTB 中的 `/chosen` | 内核解包程序 | 找不到预期的 `/init` |
| 槽号、版本、生命周期、本次序号 | 命令行 | 两阶段 init 和确认程序 | 无法将启动成功写回正确记录 |
| vbmeta 组合摘要、槽后缀 | 内存盘末尾的 bootconfig | 首阶段完整性检查 | 无法确认磁盘元数据与启动时一致 |

本板运行 Linux 6.18.0，目标架构 RV64，启用 SMP。
启动 hart 建立页表、解析设备树和保留内存，随后启动其他 hart。
内核重新发现 PCIe 端点，自己配置 IOMMU、NVMe 队列和中断。

- **看见启动 hart**　说明 U-Boot 已经交出执行权。
- **看见四个 CPU 上线**　说明 Linux 已经完成这一轮多核启动。
- **看见 nvme0n1 和 p1～p15**　说明内核能够按块读盘并解析分区。
- **看见 Run /init**　说明内核正在尝试执行内存盘中的第一个用户程序。
  还要等脚本自己的第一条日志。

内核版本、构建配置、内存管理和驱动初始化顺序见[Linux](04-linux.md)。

## 3 Init

Init 是系统的第一个用户进程，PID 为 1。
本板有两份脚本，中间做一次启动条件检查。
切根时通过 `exec` 替换执行内容，进程号不变。

### 3.1 FirstStage　先把系统盘挂起来

- **位置**　`init_boot` 提供 `/init` 和静态 BusyBox，`vendor_boot` 提供 `/verity` 和 `/lp.sha256`。
- **作用**　让尚未挂载根盘的系统具备读盘、核对元数据、创建设备和挂载文件系统的能力。

1. 挂载 devtmpfs、proc 和 sysfs，解析内核命令行中的本次启动身份。
2. 等待 `/dev/nvme0n1p15` 出现，循环最多 100 次，每次休眠 100 ms。
3. 调用 `/verity`，从所选槽重新取得主表和子表，核对组合摘要。
4. 用板级内存盘提供的摘要核对 LP 元数据，取得三个逻辑分区的起始扇区和长度。
5. 先建立 linear 映射，把逻辑地址落在 p13 对应的区间。
   再建立 verity 映射，按可信树根检查读出的块。
6. 按 system、vendor、product 的顺序只读挂载。
   先挂根目录，后两个挂载点才会出现在正确的目录树里。

以 `vendor_a` 为例，文件系统看到的是自己从零开始的一组块。
本次记录显示底层从 `super` 内的第 133120 扇区开始。
读取一个驱动文件时，上层检查数据和哈希路径，下层把访问换算到正确的盘面区间。

### 3.2 Policy Check　切根前检查什么

- 新根中的 `product/etc/board` 必须包含 `tgpu-virt`。
- `vendor/lib/modules/tgpu.ko` 必须可读。
  后续加载时仍须接受内核的签名检查。
- 若关键检查失败，首阶段拒绝继续启动。本板在此只检查启动所需的板型和文件，没有加载 Android SELinux 策略。

检查完成以后，把 `/dev`、`/sys`、`/proc` 移到新根，再使用 `switch_root` 进入 `/sbin/init`。
向第二阶段传入槽号、版本、生命周期和序号。
如果只传槽号，旧进程留下的确认信息就无法和同槽下一次启动区分。

### 3.3 SecondStage　从加载模块到命令行

1. 设置可执行文件查找路径，挂载临时文件系统和 tracefs。
2. 加载 `/lib/modules/tgpu.ko`。
   内核验签通过后，模块向 PCI 子系统注册驱动。
3. 各卡分别探测并加载经过签名检查的 RV32 程序。
   确认 `accel0` 至 `accel5` 全部是字符设备。
4. `boot-ok` 从 p15 重新读出最新记录，核对活动槽、版本、交接序号。
5. 把成功标志和可启动标志都设为 1，清本槽 `pending`，递增序号并向另一个扇区写回，等待同步完成。
6. 只有这些操作都成功，才打印确认记录。开发模式执行 BusyBox 的 `setsid`、`cttyhack` 和 `sh`。
   模拟生产模式保持运行并关闭交互入口。

**为什么出现提示符仍要跑向量加？**

第二阶段确认的是驱动装载、目标设备节点和成功记录。
它没有逐张提交计算。
应用仍需验证命令能送到设备、数据能搬回、每项结果都正确。

### 3.4 用一次启动核对三次写回

从一份新盘副本抓取的串口中，可以把同一次启动的写入顺序串起来。
初始有效记录序号为 1。选中 A 后先记一次尝试，交给 Linux 前再写版本，Linux 看到的交接序号便是 3。

```text
TGPU: S1 misc committed slot=a remaining=6 success=0
TGPU: S2 AVB verified, assembling boot v4 + bootconfig
TGPU: handoff slot=a seq=3 pending=0
TGPU NVMe: shutdown complete, RDY=0 BME=0 DDTP=OFF
Booting Linux on hartid 0
TGPU: init first_stage
TGPU: init policy check
TGPU: init second_stage
TGPU: OS slot A confirmed
```

如果串口在 `handoff` 后中断，不能从 `seq=3` 推断用户空间已经启动。
要分清开机失败发生在哪一段，先从最后一条可信输出向后查，再决定看[内核启动](04-linux.md)还是[安全校验](02-security.md)。

## 4 常见问题与实战排查

### 4.1 怎样知道卡在哪一步

`make run` 已经顺序显示 SE 和 AP。要单独看某一路，或确认两阶段相隔多久，可以另开一个宿主终端。
[日志工具](../platform/qemu/bootlog.py) 按 UTC 日期、时间和随机后缀建立独立目录。`latest` 指向最近发起的这次启动。要保留同一次的对照，先用 `readlink -f` 固定目录。

```bash
out=${OUT:-build/linux-stack}
run=$(readlink -f "$out/boot-logs/latest")
make boot-status                     # 当前阶段、回退记录和下一项检查
make boot-time                       # 最近一次启动的关键阶段
make boot-log                        # 两路日志按时间合并
make boot-time BOOT_DIR="$run" UART=ap
```

**旁路观察。** `make boot-live` 只读日志，输入命令仍用 `make run` 所在的终端。没有启动记录时，查看器会等第一组文件出现。已有记录时，它从最近一轮的开头显示，下一次启动后自动切换目录并重新计时。宿主添加的切换和回车提示不会写进原始串口文件。

- 只看早期固件时用 `make boot-live UART=se`。只看主处理器时用 `UART=ap`。两种显示方式保留相同的计时起点。
- 加上 `BOOT_DIR="$run"` 可以固定在一轮启动。查看器只显示已换行的记录，未换行的 shell 提示符请看 `make run` 终端。对查看器按 Ctrl+C 不会关闭客体。
- `make boot-status` 从两个端口找已出现的阶段标记。SE 已经报告 `GBI A verified` 且 AP 暂时为空时，只能确认固件通过验证。只有看到 `Authentication Fail` 才能据此判定 BROM 拒绝了启动。
- 如果 SE 报告 `GBI A rejected, trying B`，随后验证了 B 包，而 AP 最后打印 `OS slot A confirmed`，报告会同时显示 **NOR 固件包 B** 和 **NVMe 系统槽 A**。系统槽确认后就停止分析启动阶段，后续 shell 输出不会改写判断。

**怎样理解时间？** QEMU 在宿主收到每行首字节时写入 UTC 时间。`make run` 和 `make boot-time` 共用首条串口记录作为零点。这个区间不含启动 QEMU 到固件第一条输出之间的时间。宿主负载和系统校时都可能影响结果。

要判断一个阶段花了多久，可以用两行左侧的秒数相减。以本章开头的启动为例，`Starting kernel ...` 在 1.391169 秒，`Run /init as init process` 在 3.068665 秒。从 U-Boot 提示跳转到内核准备执行 `/init`，两条记录相隔 **1.677496 秒**。开发镜像记录大量初始化事件，串口输出本身也需要时间。调低宿主显示级别不会关闭客体的打印。

如果控制台提示 AP 时间戳不可用，后面的读数改用宿主接收时间估算。此时优先检查本轮 `ap.log` 是否完整。键盘和 Shell 仍由 AP 的实时字节流驱动。

**测试失败到哪里找？** `make test` 使用临时盘。默认在 `$out/test-logs/linux/latest/` 分别保存 `se.log`、`ap.log` 和宿主诊断 `qemu.log`。
同一用例重跑会生成新目录。`$out/test-logs/linux.log` 仍提供去掉时间戳的兼容文本，先列 SE 再列 AP，供原有检查脚本使用。
`TGPU_TEST_LOG` 可以改测试输出根目录。若要比较两个端口的交接时刻，请直接查看该次的原始记录。

```bash
out=${OUT:-build/linux-stack}
make boot-status BOOT_DIR="$out/test-logs/linux/latest"
grep -E 'TGPU|U-Boot|OpenSBI|Next Address|Moving Image|Starting kernel|nvme0n1:|Run /init|tgpu 0000:|Run tgpu' "$out/test-logs/linux.log"
```

| 最后一条有用的输出 | 这时可以确定什么 | 下一步查哪里 |
| --- | --- | --- |
| 连 `TGPU BROM` 都没看到 | 还不能确认 `authenticate` 运行到串口打印处 | 先查宿主错误和 `se.log`，再看 `-bios`、OTP 文件长度、第二个 `-serial` 后端 |
| `SE verified` | SE 已装载并校验 | 查 `se_main` 的 RAM 检查和 B 包回退日志 |
| `hart gate closed` | 已完成第一次 PM 调用 | 依次查 SPL、SPL 控制树和两段 FIT |
| SE 已有 `GBI A verified`，AP 仍无输出 | BROM 已认可该包，尚无 SPL 运行证据 | 查 hart 放行、`0x80000000` 入口、SPL 控制树和 AP 连接 |
| `U-Boot SPL` 后有 `Failed to verify required signature` | SPL 已运行，固件 FIT 未获放行 | 对照 `spl.dtb` 的 `key-spl`、`firmware.itb` 和打包批次 |
| `slot empty` 或 `link timeout` | 存储端口未就绪 | 检查 `bus=storage`、插槽在位状态和 `LnkSta`，此时尚未选择系统槽 |
| `DDT2 active` 后缺少 `NSID=1` | 已装好启动盘的 DMA 目录 | 查 NVMe 队列初始化、命名空间编号和块大小 |
| `S1 misc committed` | 尝试次数已保存 | 看后面有没有 `S2 verifying`，区分 S2 自身验证和系统 AVB 校验 |
| `S2 AVB verified` | 四个启动镜像已通过验证 | 查 `assemble` 的镜像头、长度和命令行返回值 |
| `handoff refused` | 存储未能安全交接 | 查控制器停机超时、BME 读回和 DDTP 状态 |
| `Starting kernel ...` | U-Boot 已进入内核交接路径 | 查实际重定位地址、Linux DTB 和 `earlycon` |
| `init first_stage` | 正在从内存盘运行 | 查 15 个分区、`early mount refused`、vbmeta 摘要和 LP 表 |
| `Linux on verified NVMe root` | 已经切根 | 查 `insmod`、每卡 `probe`、六个节点及 `boot-ok` |
| `OS slot A confirmed` | 操作系统已写回确认 | 对照 `tgpu.life` 判断是否应出现 shell |

### 4.2 三次故障，为什么看见的都是 A 和 B

以下为 [`make security` 的测试记录](02-security.md) 摘录。
每段都保留了能区别故障阶段的行，不同测试的磁盘互相独立。

**情形一　NOR A 包损坏，NVMe A 槽正常。**
在 `S9-fallback.log` 中，固件已经换到 B，但系统仍能选 A。
判断依据是前两行写的是 `GBI`，后两行写的是 `slot`。

```text
TGPU BROM: GBI A rejected, trying B
TGPU BROM: GBI B verified (P-384/SHA-384)
TGPU: S1 misc committed slot=a remaining=6 success=0
TGPU: OS slot A confirmed
```

**情形二　A 槽的启动镜像校验失败。** `boot-chain.log` 里 A 还剩 6 次，S1 却在同一次开机里改试 B。
原因是 S2 明确返回了错误，S1 立即禁用了 A。

```text
TGPU: S1 misc committed slot=a remaining=6 success=0
TGPU: AVB verification failed (3)
TGPU: OS slot A rejected (-1)
TGPU: NVMe boot_b attempt 1
TGPU: OS slot B confirmed
```

**情形三　A 槽的系统数据损坏。** 这次 AVB 已经通过，Linux 在读 ext4 数据时才发现错误。
测试用同一张临时盘反复启动。前三行来自 `S9-retry7.log`，最后两行来自下一次开机的 `S9-os.log`。

```text
TGPU: S1 misc committed slot=a remaining=0 success=0
device-mapper: verity: 254:0: data block 0 is corrupted
TGPU: root verification failed, refusing startup
TGPU: S1 misc committed slot=b remaining=6 success=0
TGPU: OS slot B confirmed
```

排查时先看出错时谁还在运行。BROM 可以改选固件包，S1 可以改选系统槽。
Linux 接管后，失败信息会留在串口中，下一次启动由持久化的 `misc` 记录决定还能不能再试。
