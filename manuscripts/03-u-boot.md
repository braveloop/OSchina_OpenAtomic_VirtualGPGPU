# 第03章　U-Boot、A/B 选槽与系统装载

SPL 和 U-Boot 主程序来自同一份源码。
S1 和 S2 则是本工程划分的两段启动逻辑。
**SPL 解决主程序从哪里来，S1 解决这次选哪个系统，S2 解决如何把一整套系统放进内存。**
如果升级后的 S2 自己已经损坏，S1 仍要具备读盘、选另一槽和进入恢复入口的能力。

**本章讨论 U-Boot 2025.10。**
默认构建的启动程序运行在 RV64 虚拟平台。
它承担三种工作，排查时要先区分执行的是哪一种。

| 程序 | 保存在什么地方 | 有权决定什么 | 完成标志 |
| --- | --- | --- | --- |
| SPL | NOR 中的早期程序 | 固件 FIT 的组合是否可以运行 | 进入 OpenSBI |
| 主程序中的 S1 | 与 U-Boot 一同打包 | 选择和持久化系统槽，调用 S2，最终进入 Linux | 发布交接序号，关停启动盘 |
| 本槽 S2 | NVMe 的 p1 或 p2 | 解释本槽的镜像，返回装载结果 | S1 取得内存盘长度和启动参数 |

本章先跟随默认盘启动一次，再把上电过程中可能遇到的断电、签名失败和恢复分开讨论。

## 1 从 SPL 到板级启动命令

### 1.1 为什么 U-Boot 出现两次

- **U-Boot SPL**　由 NOR 中的早期代码装入。
  它用 `spl.dtb` 中的公钥检查固件 FIT，准备 OpenSBI、U-Boot 主程序和控制树。
  这里无需访问 GPT。
- **OpenSBI**　接收下一阶段入口、特权级与参数，留在 M 态提供 SBI 服务。
  进入 U-Boot 后，主程序仍可借助固件管理其他 hart。
- **U-Boot proper**　主程序先完成重定位前的基础准备，确定可用内存和自身运行位置。
  重定位后建立可持续使用的控制台、内存分配器与设备模型。
  此时才适合枚举 PCIe、分配队列并验证多份系统镜像。

### 1.2 U-Boot 主程序怎样进入 S1

- **位置**　[默认板级配置](../u-boot-2025.10/configs/qemu-riscv64_spl_defconfig) 选择 RV64 和 SPL。
  构建脚本打开 `CONFIG_CMD_TGPU_BOOT`、设置 `CONFIG_BOOTCOMMAND="tgpu_boot"` 和 `CONFIG_BOOTDELAY=-2`。
- **命令注册**　板级 Makefile 把 S1 编进主程序。
  板级 `tgpu_boot.c` 链接到 S1 源文件，文件末尾的 `U_BOOT_CMD` 把命令名绑定到 `do_tgpu_boot`。
- **运行**　主程序初始化设备模型和控制台后执行默认命令。
  看到 `U-Boot 2025.10` 只说明主程序已开始运行。
  出现 `NVMe boot_a attempt 1` 才表明 S1 已经读盘并选中了 A。

整条路径使用 OpenSBI 和 U-Boot。
本机的机器态服务由 OpenSBI 提供，S1 的设备管理和系统装载服务由 U-Boot 提供。
串口最后出现的交互式 shell 由 Linux 用户空间启动。

### 1.3 控制树交给谁

`spl.dtb` 供 SPL 使用，`control.dtb` 供 U-Boot 主程序使用。
前者决定哪些主程序组合可以装载，后者保存校验 S2 需要的公钥。
最终交给 Linux 的树来自本槽 `dtbo`，还要补入这次启动实际产生的参数。
换掉 Linux 的 DTB 无法修复更早的 SPL 验签问题。

### 1.4 主程序能执行哪些启动动作

**配置从哪里生效**

构建先使用 `qemu-riscv64_spl_defconfig`，再按本板的启动介质、验签策略和命令选择更新配置。
主程序与 SPL 共用一棵源码树，最终编入的功能分别由各阶段的选项控制。
一个命令在主程序可用，不代表早期 SPL 已包含相应设备驱动。

| 构建选择 | 为什么这样选 | 现场验证 |
| --- | --- | --- |
| SPL 从 RAM 读取 FIT | SE 已将两段拼合到连续地址 | `Trying to boot from RAM` |
| SPL 和主程序分别打开 FIT 签名检查 | 两个程序批准的内容不同 | 先看 `spl+`，读系统槽以后看 `fit+` |
| 环境使用内建默认值 | 让本次启动命令由构建确定 | `Loading Environment from nowhere... OK` |
| `BOOTCOMMAND=tgpu_boot` | 启动介质和选槽逻辑在板级命令里 | 出现存储根端口的日志 |
| `BOOTDELAY=-2` | 普通启动不依赖串口倒计时或用户交互 | 主程序继续进入 S1 |
| 关闭通用 PCI 自动配置 | 板级逻辑按启动盘需要控制桥和端点 | 先看到根端口，再看到两个 BAR |
| `CMD_BOOTI` 和原始内存盘支持 | S2 返回原始 Image 和内存盘地址、长度 | 看到内核搬移与 DTB 地址 |

**为什么没有在主程序启动后直接看到提示符？**

普通路径会自动执行 `tgpu_boot`。
开发态两槽都不能使用时才会走板级恢复协议。
正常启动后出现的命令行由 Linux 的 BusyBox 提供。等开发镜像提示按 Enter，再按回车接通键盘。`~ #` 是 Linux 的提示符。此时可以执行 `uname -a`，U-Boot 已经退出。
三者使用 AP 串口，允许输入的命令集合不同。SE 口只记录早期验证，不能接收恢复命令。

如果板级命令已经打印端口状态，说明命令已经注册并开始运行。
此时应检查端口、寄存器窗口和命名空间，继续改自动启动延迟没有帮助。

## 2 系统加载器

把读盘选槽和加载 Linux 分成 S1、S2 两段，解决的是更新系统时谁先工作的问题。
新系统可能连加载器都启动不了，板子必须先有一段独立于待更新槽的代码，能够读盘、改选另一槽并验证它。

- **S1（ABSelect）**　作为 U-Boot 的命令随 NOR 固件发布。
  它知道启动盘的布局，负责选择系统、保存尝试结果、检查 S2 并提供恢复入口。
  NOR 的两份固件包都包含这段代码。
- **S2（Linux Loader）**　单独编译，分别封装到 NVMe 的 `s2_a`、`s2_b`。
  它决定本槽需要验证哪些分区，怎样从镜像中取出内核、内存盘和启动参数。
- **两者怎么配合**　S1 调用 S2 时传入一个 `struct loader` 指针。
  S2 通过其中的 `verify`、`format` 和 `log` 回调使用 U-Boot 的服务，组装好参数后返回。
  最终执行 `booti` 的仍是 S1。

### 2.1 ABSelect（S1）怎样选择启动槽

#### 2.1.1 启动盘从上电到第一次读盘

内核镜像就在 NVMe 上。
要读出它，U-Boot 必须先让 PCIe 配置访问到达控制器，再让控制器用 DMA 把扇区送进 RAM。
Linux 启动以后，会用自己的驱动重新做一遍控制器初始化。
两边使用同一块盘，各自管理队列和内存。

**第一步　确定哪个端口连接启动盘**

- **硬件条件**　实体板要先确认供电、参考时钟、复位信号和 PHY 配置，再检查链路。
  NVIDIA 的 [Jetson AGX Orin PCIe 适配说明](https://docs.nvidia.com/jetson/archives/r36.4.4/DeveloperGuide/HR/JetsonModuleAdaptationAndBringUp/JetsonAgxOrinSeries.html) 给出了电源与链路训练的先后关系。
  本机由 QEMU 提供已经实例化的端口和端点，固件能直接操作的是 PCI 配置空间。
- **入口**　`tgpu_storage_start` 通过 U-Boot 的设备模型和通用 ECAM 驱动访问根总线。
  先确认 `00:01.0` 是 RISC-V IOMMU，再给 `00:03.0` 到 `00:09.0` 依次分配下游总线 1 到 7。
- **复位范围**　轮到 `00:09.0` 时，`wait_link` 检查 PCIe 能力、端口类型和插槽在位位。
  它只对这个桥置位 Secondary Bus Reset，等待 2 ms 后解除，再给下游设备 100 ms 恢复。
  六张 GPU 各自连接在其他端口上。
- **就绪条件**　最多轮询 1 秒。
  训练位清零、速度和宽度字段均有效才继续。
  如果端口声明支持数据链路层活动状态报告，还要求 `DLLLA=1`。

这次串口读到 `LnkSta=2011`，低 4 位为 1，协商宽度为 x1。
启动参数中的 `x-width=4,x-speed=16` 配置的是端口能力。
该读数来自 QEMU 状态寄存器，不能用它证明实体板的 LTSSM 经历了哪些状态，或推算 SSD 的实测速率。

**第二步　让 CPU 能访问控制器寄存器**

S1 写入桥的 Secondary 和 Subordinate 总线号后，设备模型才扫描它下面的设备。
对 `07:00.0`，还要核对设备类型和 NVMe 类码 `0x010802`。
`map_bar0` 关闭地址解码，向 64 位 BAR 的高低两半写全 1，读回容量，检查大小和对齐，再写基址、读回确认并打开内存解码。

| S1 配置的资源 | 固件阶段的地址 | 用途 |
| --- | --- | --- |
| IOMMU BAR0 | `0x40000000`，4 KiB | 读能力寄存器，设置设备目录 |
| 存储桥下游窗口 | `0x40100000–0x401fffff` | 将这 1 MiB 范围的访问转发给总线 7 |
| NVMe BAR0 | `0x40100000–0x40103fff` | 访问控制器寄存器和队列门铃 |

**第三步　允许启动盘 DMA**

设备请求中带的是端点的 Requester ID。
`07:00.0` 的 RID 是 `0x0700`，十进制 1792。
一个目录叶页只能装 64 个扩展设备上下文，因此 S1 启用两级设备目录。
第 28 项指向叶页，叶页第 0 项指向 NVMe 使用的 Sv39 页表。
其余设备没有有效上下文。

两条根叶项各覆盖 1 GiB，把客体 RAM 的地址恒等映射为 DMA 地址。
这一阶段按设备限制访问，获准的启动盘可读写全部 2 GiB 客体 RAM。
Linux 接管后再按自己的 DMA 需求建立映射。

**第四步　让 U-Boot 的 NVMe 驱动读盘**

1. S1 等 `DDTP` 退出忙状态并回读核对，才调用 `device_probe(controller)`。
   `nvme_probe` 映射 BAR0，给端点开启总线主控，进入 `nvme_init`。
2. 本版 U-Boot 的 `nvme_init` 先调 `nvme_configure_admin_queue` 建管理队列，再调 `nvme_setup_io_queues` 建 I/O 队列。
   随后 `nvme_get_info_from_identify` 读取控制器信息，驱动逐个查询命名空间。
   S1 从这个控制器取得块设备，要求命名空间编号为 1、逻辑块大小为 512 字节且容量非零。
   此时才具备读 GPT 的条件。
3. `check_disk` 逐一核对 15 个分区的名称、起始扇区和长度。
   S1 读出 `misc` 的两个扇区，准备选择系统槽。
   若 GPT 无效，会停掉 NVMe 并终止本次启动。

把上述步骤和串口对照，第一行属于桥，第二、三行分别属于 IOMMU 和 NVMe。
只有最后一行出现，S1 才开始检查磁盘上的分区。

```text
TGPU PCIe: RP 00:09.0 link ready, LnkSta=2011 speed-code=1 x1
TGPU PCIe: RID=0008 BAR0=40000000 bytes=4096
TGPU PCIe: RID=0700 BAR0=40100000 bytes=16384
TGPU IOMMU: DDT2 active, NVMe RID=0700 only
TGPU NVMe: 07:00.0 ready, NSID=1 blocks=33554432 block-size=512
```

### 2.2 NVMe 上的分区

在这块 16 GiB 的 NVMe 盘上，S2 和启动所需的小镜像各有两份。
大文件系统放在同一个 `super` 分区中，内部再分 A、B。
下表的 p1 表示 Linux 中的 `/dev/nvme0n1p1`，其余依次类推。

| 名称 | A / B 分区号 | 每份容量 | 读取者和内容 |
| --- | --- | --- | --- |
| s2 | p1 / p2 | 4 MiB | S1 读取带签名的第二阶段加载器 |
| boot | p3 / p4 | 64 MiB | S2 读取 Linux Image、公共启动参数和分区尾部的 AVB 数据 |
| init_boot | p5 / p6 | 16 MiB | 通用 ramdisk |
| vendor_boot | p7 / p8 | 16 MiB | 板级 ramdisk、配置、逻辑分区表摘要 |
| dtbo | p9 / p10 | 2 MiB | 本板的完整设备树 |
| vbmeta | p11 / p12 | 1 MiB | 主签名和分区描述符 |
| super | p13 | 8 GiB | 六个逻辑分区及 LP 元数据 |
| userdata | p14 | 7968 MiB | 预留数据区，当前启动不挂载 |
| misc | p15 | 16 MiB | 前两个 512 字节扇区保存选槽记录 |

例如本次选 B，S1 从 p2 取 S2，后面读的是 p4、p6、p8、p10 和 p12。
进入 Linux 后，根文件系统也要用 `system_b`。
NOR 里备用的 GBI 与这里的 B 槽独立选择。

## 3 ABSelect 如何保证断电后仍有决定依据

### 3.1 misc 怎么选槽

- **位置**　p15 开头的两个扇区各有一份记录。
  先检查 CRC，再从有效记录中选序号较新的一份。
- **作用**　记录上一次选了谁、还允许重试几次、Linux 有没有确认系统可用。
- **关键点**　两份记录各自都保存 A 和 B 的信息。
  写下一份记录时可以保留上一份，避免一次写入中断就失去选择依据。

| 字段 | 新盘 A / B | 含义 |
| --- | --- | --- |
| priority | 15 / 14 | 合格槽中优先选数值大的，同分优先上次的活动槽 |
| bootable | 1 / 1 | 这个槽能否参加本次选择 |
| successful_boot | 0 / 0 | Linux 是否已经确认过这个槽 |
| tries_remaining | 7 / 7 | 未确认的槽还允许尝试多少次 |
| pending | 0 / 0 | 已确认槽连续交接给 Linux、尚未收到成功确认的次数 |

选择时先排除不可启动的槽。
没有成功过的槽还要有剩余次数。
再按优先级选，同分时参考上次的活动槽。

写盘时，`persist` 选择另一个扇区，更新序号和 CRC。
写完立即读回，逐字节比较一致才更新 `last`。
CRC 用来发现记录损坏。
能否运行所选槽的代码，仍由签名和版本检查决定。

`tgpu_select` 只返回候选槽编号，扣次数和写盘在它的调用方完成。

### 3.2 两份记录与两个系统槽如何配合

[`struct tgpu_meta`](../platform/boot/include/slot.h) 的前 16 字节依次为标识、序号、活动槽和系统版本。
随后两个四字节数组分别属于 A 和 B，数组内部按上表前四行排列。
偏移 24、25 分别存储 A、B 的 `pending`。
最后四个字节是前 508 字节的 CRC32。

```text
文件        扇区有效序号槽版本  A             B             pending
misc.init  0   True 0   0  0   [15, 1, 0, 7] [14, 1, 0, 7] [0, 0]
misc.init  1   True 1   0  0   [15, 1, 0, 7] [14, 1, 0, 7] [0, 0]
```

#### 3.2.1 从新盘第一次成功启动，哪个扇区会变

以系统版本 1、无故障、此前从未启动过的盘为例。
新盘两份记录都有效，扇区 1 的序号更大，S1 先采用序号 1。
下面是按 `S1` 和 `boot-ok` 的写入顺序推演的结果。

| 谁刚写完 | 写到哪个扇区 | 新序号 | 系统版本 | A 的四个字段 |
| --- | --- | --- | --- | --- |
| S1 选中 A，预扣一次 | 0 | 2 | 0 | `[15, 1, 0, 6]` |
| S2 校验通过，S1 写入版本 | 1 | 3 | 1 | `[15, 1, 0, 6]` |
| 六卡通过检查，Linux 确认 | 0 | 4 | 1 | `[15, 1, 1, 6]` |

因此，开机后同时读到一个 `successful_boot=0` 和一个 `successful_boot=1` 是正常的。
看哪个扇区更新，才能知道本轮有没有确认。
若开机停在挂载系统分区，最新记录应停在第二次写入。
此时 S2 已经放行内核，Linux 还没有认可这个系统。

## 4 为什么剩余次数为 0 还能看到 A 启动

看一次新盘连续挂载失败的过程。

1. 第一次开机，A 的优先级高。
   S1 先把 A 从 7 减到 6，写回 `misc` 后才运行 S2。
   这样后面即使断电，这次尝试也已计入。
2. 第七次开机，选择时 A 还有 1 次。
   写回时 S1 把 `bootable` 清零，串口显示 `remaining=0`。
   这只影响下一次选择，本次仍会加载 A。
3. 如果第七次成功，Linux 可以确认 A，此后改用连续未确认次数判断。
   如果仍失败，第八次开机时 A 已用尽次数，S1 改选 B。

这里举的是 Linux 已经接管后才发现问题的情况。
如果 S1 发现 S2 签名不对，控制权还在加载器，它可以当场排除这个槽，转去检查另一个槽。

### 4.1 已经成功启动过的系统，后来损坏怎么办

假设 A 上周正常开机，今天 `system_a` 中一个数据块损坏。
S2 检查的小镜像仍然完好，直到 Linux 挂载根目录时，dm-verity 才发现问题。
如果 S1 每次都只看历史上的 `successful_boot=1`，这台机器就会反复选择 A。

这里借鉴 [NVIDIA Jetson 的根文件系统重试机制](https://docs.nvidia.com/jetson/archives/r36.4.4/DeveloperGuide/SD/RootFileSystem.html)。
Jetson 用片上暂存寄存器保存计数，本机把两个计数放在 `misc` 中，关掉 QEMU 再启动也能保留。

1. S1 选中已经确认的 A。
   若 `pending[A]` 小于 3，继续验证本次 S2 和系统镜像。
   验签直接失败时，仍按原规则立即停用 A 并尝试 B。
2. S2 验证成功返回，S1 先递增 A 的 `pending`，写回并核对 `misc`，再把这份记录的序号放进 `tgpu.seq`。
   从这次写盘到 Linux 确认之间，即使掉电也会留下这次记录。
3. Linux 切根、装好驱动并看到六个加速器后，`boot-ok` 比较槽号、版本和序号。
   三者都匹配才清零 A 的计数，再递增序号并写盘。
   同一条确认重复执行时，原序号已经过期。
4. 若连续三次都没有确认，下一次开机 S1 将 A 标为不可启动，重新选择候选槽。
   B 也不合格时，开发配置进入串口恢复，生产配置关闭启动盘后停机。

**计数的含义**　挂载损坏、驱动加载失败、用户在确认前断电都会留下未确认记录。
仅凭计数无法区分原因。
该机制在下一次开机时生效，没有新增硬件看门狗。
若内核卡住且机器没有重启，S1 就还没有机会重新选槽。

### 4.2 选定以后，怎样进入 S2

1. `load_s2` 先把第一个扇区读到 `0x90000000`。
   从 FIT 头取得总长度，限制在 4 MiB 内，再读完整包并核对格式。
2. 先用 U-Boot 控制树中的公钥校验 `boot` 配置，再校验它选中的固件载荷。
   还要检查 `TGPUS202`、槽号和版本下限。
   生命周期字段非零时还要核对载荷中的固件证书摘要。
3. 载荷开头含版本、槽号、证书摘要和 AVB 公钥。
   S1 保留指向这段数据的指针，只把后面的程序复制到 `0x88800000`。
   执行 `fence.i` 后，`execute_s2` 把这个地址作为函数入口。
4. `load_s2` 或 `execute_s2` 返回错误时，S1 清掉该槽的 `bootable` 和 `successful_boot`，保存后立即重新选槽。
   这条路径在同一次开机中就能改试 B。

**未确认槽还有一种失败发生得更晚。**
如果 Linux 已经接管，后来挂载根文件系统失败，S1 已经交出控制权，无法在本轮启动中重选。
本次尝试已经扣过，下一次加电再从 `misc` 判断。
第七次选中 A 时，S1 把 1 扣成 0，同时清除 `bootable`，但仍执行刚刚选中的 A。
如果这一次启动成功，`boot-ok` 可以把它重新设为可启动。

两槽都不合格或两份记录都无效时，S1 进入 `recover`。
开发生命周期 1 会打印 `minifastboot` 并处理命令，生产配置会关闭存储并停机。
它支持查询槽数、接收数据、向指定启动分区写入和重新选择活动槽。
`set_active` 要求目标 S2 和系统先通过验证。
这个接口的传输介质是串口，详见本章第 6 节。

## 5 S2 校验与装载

### 5.1 LoadImageAndAuth 如何取得一套相互匹配的镜像

如果启动时把整个 `super` 读一遍，首个进程就要等大量暂时用不到的数据。
这里把检查分成两个时机。
**启动内核前，先验证本次要执行的内容和后续校验的依据。挂载文件系统后，读取哪个数据块，内核就校验哪个数据块。**

S2 请求四份启动镜像。
验证这些镜像所需的 `vbmeta` 由 libavb 另外读取。
以 A 槽为例，实际顺序如下。

1. `l->verify` 回到 S1 的 `verify_avb`。
   它传给 `avb_slot_verify` 的后缀是 `_a`。
   读盘回调 `resolve` 只允许访问本槽指定的分区，避免本次验证混入 B 槽的镜像。
2. libavb 验证 `vbmeta_a`。
   S1 的 `trust` 将主公钥与已经通过 FIT 校验的 S2 载荷中的 520 字节公钥比对。
   签名正确、签名者符合要求、回滚检查通过，才接受这份元数据。
3. 主表中的三类描述符解决不同问题。

   - **Hash**　`init_boot_a`、`vendor_boot_a`、`dtbo_a`。
     按描述符指定的实际镜像长度计算摘要，与签名元数据中的值比较。
     分区预留容量和有效内容长度要区分开。
   - **Chain**　主表授权另一把公钥校验 `boot_a`。
     从分区末尾的页脚定位子 vbmeta，验过子表后再用它的 Hash 描述符检查内核镜像。
   - **Hashtree**　主表保存 `system`、`vendor`、`product` 各自的树根摘要、块大小和树的位置。
     Linux 之后用这些参数建立 dm-verity。

4. 回调要求结果中有两份 vbmeta 和四个加载好的分区。
   两份元数据依次应为 `vbmeta`、`boot`，标志为零，回滚索引都要与 S2 的版本一致。
   然后按名称把四个缓冲区填入 `parts[0..3]`。
5. 以主表在前、子表在后的顺序计算组合摘要。
   S2 将它写入 bootconfig。
   首阶段 init 再次读盘后，就能检查自己读到的元数据是否和启动时通过验证的那一对相同。

**`S2 AVB verified` 出现在 `assemble` 之前。**
这时镜像已验过，程序还要检查镜像头、长度和内存布局。
后续组装直接读已经验证的缓冲区，避免再从分区读取另一份内容。

### 5.2 BootLinux 如何在 RAM 中分配位置

`assemble` 按本板约定解析 Android v4 启动镜像。
这里复用了镜像格式，里面运行的是 RV64 Linux。
读源码时可以把地址常量和 `loader.h` 放在一起看。

1. **Kernel**　检查 `boot` 和 `init_boot` 的 `ANDROID!` 标记、头长度、版本与载荷边界。
   `boot` 提供内核，`init_boot` 提供通用内存盘。
   跳过 4096 字节头页，把 `Image` 复制到 `0x80400000`，最大允许 64 MiB。
2. **Ramdisk**　从 `0x89000000` 开始，先复制 `init_boot` 的通用包，再紧接着复制 `vendor_boot` 的板级包。
   前者带 BusyBox、`/init`，后者带 `/verity` 和 `/lp.sha256`。
   两段压缩数据合计最多 32 MiB。
   这是本项目制盘脚本和加载器共同约定的顺序。
3. **Cmdline**　公共参数来自 `boot`，包括 `console=ttyS0,115200 earlycon=sbi`。
   板级参数来自 `vendor_boot`，包括 `iommu.passthrough=0 iommu.strict=1 panic=-1`。
   S2 再追加 `bootconfig`、`tgpu.slot`、`tgpu.version` 和 `tgpu.life`。
   S1 提交本次 `misc` 记录后再追加 `tgpu.seq`。
   进入 Linux 后可以从 `/proc/cmdline` 看到它们。
4. **Bootconfig**　先复制板级的 `androidboot.hardware`，再追加组合摘要、验证状态和槽后缀。
   文本补齐到 4 字节边界，尾部写入长度、字节和与 `#BOOTCONFIG` 结束标记。
   `rd_size` 包含这段尾部。
   首阶段从 `/proc/bootconfig` 读取摘要。
5. **DTB**　这台虚拟机在 `dtbo` 分区中存放完整 DTB。
   S2 复制到 `0x88000000`。
   U-Boot 随后更新 `/chosen` 下的 `bootargs`、`linux,initrd-start` 和 `linux,initrd-end`，告诉内核去哪里取启动参数和内存盘。
6. **交回 S1**　S2 返回后，`execute_s2` 释放 libavb 持有的缓冲区。
   已经复制到目标地址的镜像和 `loader` 中的参数仍然有效。
   S1 写回版本、设置 `bootargs`、撤销启动阶段的 DMA 配置，然后执行 `booti`。

### 5.3 装载完成后，哪些内存可以回收

这里有两个容易出错的时刻。
S2 返回时，内核、DTB、内存盘和参数必须已经脱离验证服务的临时缓冲区。
进入 Linux 时，控制器还可能使用的队列和数据页也必须停止被访问。
前一条靠复制和明确长度保证，后一条靠设备状态确认。

S2 返回以后，S1 还要把版本和本次交接序号写回 `misc`。
这次写入是固件最后一次用盘。
接下来按顺序处理三件事。

1. `nvme_shutdown` 写 `CC.SHN` 请求正常关闭，等 `CSTS.SHST` 报告关闭完成。
   再清 `CC.EN`，等 `CSTS.RDY=0`。
   此时仍保留队列的 DMA 映射。
2. 清端点 PCI Command 的总线主控位，读回确认 `BME=0`。
   最后把 IOMMU 的 `DDTP` 切到 OFF，等忙位清零并核对读回值。
3. 三项都成功才允许执行 `booti`。
   任一步失败都会阻止内核启动，避免 Linux 重用设备还可能访问的内存。

在这次启动中，Linux 重新分配了 BAR。
NVMe BAR0 移到 `0x40c00000`，固件用过的 `0x40100000` 交给第一张 GPU 的 BAR4。
排查内核驱动时要读 Linux 给出的资源地址。

### 5.4 booti 怎样确定真正的入口

下面是本次串口日志中前后相邻的几个关键点，中间省略了其他输出。

```text
TGPU: OS slot A verified, version 1
TGPU NVMe: shutdown complete, RDY=0 BME=0 DDTP=OFF
Moving Image from 0x80400000 to 0x80200000, end=0x81383000
## Flattened Device Tree blob at 88000000
Starting kernel ...
Booting Linux on hartid 3
Load bootconfig: 201 bytes 10 nodes
Run /init as init process
```

**为什么出现两个内核地址？**
`0x80400000` 是 S2 交给 `booti` 的位置。
`booti_setup` 读取 RISC-V Image 头里的 `text_offset`。
本次 RAM 基址为 `0x80000000`，偏移为 `0x200000`，因此 `booti` 用 `memmove` 把镜像移到 `0x80200000`，再更新入口。
这个位置此前放的是已经用完的固件 FIT。

[`boot_jump_linux`](../u-boot-2025.10/arch/riscv/lib/bootm.c) 调用内核入口时，`a0` 传启动 hart 编号，`a1` 传最终设备树地址。
`head.S` 是 RV64 内核入口，随后进入 `start_kernel`。
这里的 `hartid 3` 来自本次日志，其他轮次可能选中不同的启动 hart。

## 6 两个槽都不能启动时

**实验要回答的问题**　两份 S2 都不能执行时，机器靠谁收下新镜像？
修复完成后，哪一步才允许继续启动？
按 `recover` 和测试程序的顺序看一遍。

### 6.1 进入恢复入口

1. 测试在虚拟磁盘副本的 1 MiB 和 5 MiB 处分别再偏移 1024 字节，各改动一个字节。
   命中 `s2_a` 和 `s2_b`。
   BROM 和 NOR 中的固件仍然可用，U-Boot 可以执行恢复程序。
2. S1 先后拒绝两份 S2，把每个失败槽的 `bootable` 和 `successful_boot` 清零，并写回 `misc`。
   下一轮选槽找不到候选，转入 `recover`。
3. 检查 `S2-recovery.log`。
   应该按顺序看到以下四行，并且后面没有 `Starting kernel`。

```text
TGPU: OS slot A rejected (-13)
TGPU: OS slot B rejected (-13)
TGPU: OS Authentication Fail
TGPU: minifastboot
```

**看到提示后没有响应怎么办？**
`recover` 先打印入口名称，再读 OTP 的生命周期。
只有值为 1 时才会接收串口命令。
生产策略在这里停止。
若串口只到 `invalid NVMe layout`，S1 还没有取得可用的分区表，连选槽都没开始。

### 6.2 为什么修复过程会出现三个 OKAY

测试程序重新启动同一份测试盘。
收到恢复提示后，它把本次构建出的 `s2-0.itb` 按二进制原样发给 S1。
传送的是镜像字节。
接收端不解析宿主文件名。

| 串口交互 | S1 具体做了什么 | 如何判断这一步通过 |
| --- | --- | --- |
| `download:` 加八位十六进制长度 | 长度必须在 1 字节到 64 MiB 之间。S1 返回 `DATA` 和长度，随后从串口接收指定字节数，暂存在 `0x94000000` | 第一个 `OKAY` 表示已收齐，最后一个扇区的空余字节已补零 |
| `flash:s2_a` | 只在前 12 个 GPT 分区中按名字查找，检查扇区数是否放得下，再调用 `blk_dwrite` | 第二个 `OKAY` 表示块写入成功，签名尚待检查 |
| `set_active:a` | `load_s2` 重新读盘验 FIT，`execute_s2` 继续检查系统镜像。全部成功后把 A 设为 `[15, 1, 0, 7]` 并写回 | 第三个 `OKAY` 允许 S1 返回选槽循环。验签失败会收到 `FAILverification` |

### 6.3 谁把最后一个 0 改成了 1

`S2-repair.log` 中，S1 在同一次启动里重新选择 A，先扣掉一次尝试。
Linux 启动后，第二阶段 init 确认六张卡可用，`boot-ok` 才把 `successful_boot` 置 1。
下一轮复用这块盘，读取 `S2-confirmed.log`。

```bash
(
    cd build/linux-stack/test-logs || exit 1
    grep -E '^(DATA|OKAY|TGPU: NVMe boot_|TGPU: S1 misc|TGPU: OS slot)' \
        S2-repair.log S2-confirmed.log
)
```

```text
S2-repair.log:TGPU: NVMe boot_a attempt 1
S2-repair.log:TGPU: S1 misc committed slot=a remaining=6 success=0
S2-repair.log:TGPU: OS slot A confirmed
S2-confirmed.log:TGPU: NVMe boot_a previously confirmed
S2-confirmed.log:TGPU: S1 misc committed slot=a remaining=6 success=1
```

两次都是 `remaining=6`，第二次的 `success` 已变为 1。
这里同时证明两件事，Linux 的确认结果已写到盘上，S1 也识别了它。
若每次都打印 `attempt 1`，先确认启动命令有没有重新制盘或把 `misc.init` 复制回测试盘。

## 7 修改以后怎样判断用对了固件

- 修改 S1 和启动盘初始化逻辑，重建 U-Boot，再把新主程序装回 NOR。
  仅替换 NVMe 上的 `s2_a`，S1 的行为仍然不变。
- 修改 S2 或系统分区，制盘时必须生成相互匹配的签名与元数据。
  要验证升级回退，应保留实验盘上的 `misc`，逐次记录启动结果。
  每次从新盘开始会反复看见第 1 次尝试。
- 若已经看到 `S2 AVB verified`，接着却没有 `Starting kernel`，先检查组装边界、最后一次写盘和 NVMe 停机状态，再检查内核入口。
  验证通过只允许继续装载。

关键入口为 [S1 选槽](../platform/boot/s1/tgpu_boot.c)、[启动盘管理](../platform/boot/s1/storage.c) 和 [S2 装载](../platform/boot/s2/loader.c)。
