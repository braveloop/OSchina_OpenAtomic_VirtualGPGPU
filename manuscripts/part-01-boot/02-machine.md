# 第02章　QEMU virt 与六卡拓扑

QEMU 启动一台六卡机器时，先建立 PCIe 根总线，再把 IOMMU、NVMe 和六个 Root Port 接到根总线，最后在每个 Root Port 下面挂一张 GPGPU。Linux 启动后通过设备树找到主桥，沿这棵总线树逐个发现设备。

## 1. 主桥在哪里创建

- **板级入口**　[virt.c](../../qemu-10.2.50/hw/riscv/virt.c) 的 `gpex_pcie_init`。它负责创建 GPEX 主桥，把配置空间和 PCI 内存窗口接入客体物理地址空间。
- **启动参数**　[virt.sh](../../platform/qemu/virt.sh) 指定 4 个 hart、2 GiB 客体 RAM、APLIC 和 IMSIC。`large-pcie-window=on` 为大容量 BAR 留出高地址空间。
- **设备树**　制盘时用同一套机器参数导出 `virt.dtb`，让启动固件和 Linux 都能拿到板级资源信息。

[`virt.c`](../../qemu-10.2.50/hw/riscv/virt.c) · 第 1219–1229 行

```c
dev = qdev_new(TYPE_GPEX_HOST);

/* Set GPEX object properties for the virt machine */
object_property_set_uint(OBJECT(dev), PCI_HOST_ECAM_BASE,
                        ecam_base, NULL);
object_property_set_int(OBJECT(dev), PCI_HOST_ECAM_SIZE,
                        ecam_size, NULL);
object_property_set_uint(OBJECT(dev), PCI_HOST_BELOW_4G_MMIO_BASE,
                         mmio_base, NULL);
object_property_set_int(OBJECT(dev), PCI_HOST_BELOW_4G_MMIO_SIZE,
                        mmio_size, NULL);
```

这里先创建并初始化主桥对象，再把主桥的不同地址窗口映射到系统内存。CPU 读配置空间时会进入主桥的配置访问路径，访问已经分配好的 BAR 则会到相应的设备。

## 2. 存储和 GPU 怎么挂上去

### 2.1 NVMe 控制器

`-drive` 先把宿主文件 `nvme.img` 注册为块存储后端，给它取名 `system`。随后 `-device nvme,drive=system` 创建 PCIe NVMe 控制器。这里可以分别改存储内容和设备位置。

[`virt.sh`](../../platform/qemu/virt.sh) · 第 6–10 行

```bash
machine=virt,aia=aplic-imsic,large-pcie-window=on
args=(-m 2G -smp 4 -cpu rv64 -display none -serial stdio -monitor none
      -nodefaults -no-reboot -device riscv-iommu-pci,addr=1
      -drive "if=none,format=raw,id=system,file=${TGPU_NVME:-$out/nvme.img},cache=writethrough"
      -device nvme,drive=system,serial=TGPU001,addr=2)
```

控制器在 `00:02.0`，IOMMU 在 `00:01.0`。启动早期 S1 直接按这个位置找设备。如果只改这里的 `addr`，没有同步修改 [storage_init](../../platform/boot/s1/tgpu_boot.c)，机器会在读取系统槽之前停下来。

### 2.2 六张卡的地址为什么都写 0

一个 Root Port 可以把根总线接到一条下游总线。启动脚本为每个端口设置独立的 `id`，然后用 `bus=rpN` 指定 GPU 挂在哪个端口下面。

[`virt.sh`](../../platform/qemu/virt.sh) · 第 22–23 行

```bash
args+=(-device "pcie-root-port,id=rp$i,addr=$((i+3)),chassis=$((i+1)),slot=$((i+1))"
       -device "gpgpu,id=gpu$i,bus=rp$i,addr=0,trace-device-id=$i,vram_size=4294967296$preload")
```

`addr=0` 指各自下游总线的第 0 号设备。PCI 地址由总线号、设备号、功能号共同决定。以下是一轮启动中 Linux 分配的地址。

```text
根总线上的功能          Linux 分配的下游总线     卡的 BDF
00:03.0  rp0            01                      01:00.0
00:04.0  rp1            02                      02:00.0
00:05.0  rp2            03                      03:00.0
00:06.0  rp3            04                      04:00.0
00:07.0  rp4            05                      05:00.0
00:08.0  rp5            06                      06:00.0
```

以第一张卡为例，`00:03.0` 是桥，`01:00.0` 才是 GPU。驱动给它创建的 `accel0` 又是另一套编号。调整插接顺序后要重新核对三者的对应关系。

## 3. 设备树里要看哪些字段

在宿主机检查打包时导出的设备树。

```bash
dtc -I dtb -O dts build/linux-stack/virt.dtb | grep -E 'pci-host-ecam-generic|pci@|iommu-map|msi-parent'
```

1. `compatible` 让 Linux 找到通用 ECAM 主桥驱动。`reg` 提供配置窗口的基址和长度，`bus-range` 说明可以扫描哪些总线号。
2. `ranges` 描述 PCI 地址怎样对应 CPU 物理地址。Linux 根据这些窗口为设备的 BAR 分配资源。
3. `iommu-map` 描述 PCI 请求者和 IOMMU 的关联。MSI 相关属性告诉内核消息中断应交给哪个控制器。

GPU 的 Vendor ID 和 Device ID 由 Linux 读取配置空间获得。设备树主要解决主桥和平台资源的发现问题，不需要为六张卡各写一个固定的设备节点。

### 3.1 六个 4 GiB 的 BAR2 能不能放下

直接查看 `ranges` 比单看命令行更可靠。仍在宿主执行。

```bash
dtb=build/linux-stack/virt.dtb
for field in reg bus-range ranges; do
    fdtget -tx "$dtb" /soc/pci@30000000 "$field"
done
```

最后一组的七个数为 `3000000 8 0 8 0 8 0`。第一个数表示 PCI 地址类型，接下来的三对高低位依次给出 PCI 侧起点、CPU 侧起点和窗口长度。每对 `8 0` 都表示 32 GiB。因此高位窗口从 32 GiB 开始，到 64 GiB 之前结束。

六张卡总共需要 24 GiB。Linux 把第一张卡的显存窗口放在 32 GiB 处，最后一张放在 52 GiB 处。下面两行是本次验证时的分配结果。

```text
pci 0000:01:00.0: BAR 2 [mem 0x800000000-0x8ffffffff 64bit pref]: assigned
pci 0000:06:00.0: BAR 2 [mem 0xd00000000-0xdffffffff 64bit pref]: assigned
```

### 3.2 为什么一台机器有三份设备树

同一台虚拟机，SPL 要找验证固件的公钥，U-Boot 主程序要找验证 S2 的公钥，Linux 则要知道哪些设备可以交给自己的驱动。三份 DTB 的起点相同，制作过程从复制文件这一步开始分开。

1. [制盘脚本](../../scripts/tgpu-linux.sh) 调用 `virt.sh dtb`，使用与开机相同的 CPU、内存、PCIe 和中断控制器参数。脚本传入 `-bios none` 和 `dumpdtb`，QEMU 导出 `virt.dtb` 后退出。此时终端没有 Linux 输出是正常现象。
2. 脚本写入 `/chosen/bootargs` 作为初始命令行，再复制出 `control.dtb` 和 `spl.dtb`。仅在交给 Linux 的那份树中，把地址为 `0x24000000` 和 `0x0c000000` 的机器态中断控制器标成 `disabled`。监督态 Linux 使用它自己的中断资源。
3. [制作 S2](../../platform/images/image.py) 时，`mkimage` 用 `-K control.dtb -r` 写入必需的验证公钥。`control.dtb` 接下来会被装入[固件 FIT](../../platform/boot/spl/firmware.its)。先完成这一步，才能保证交给 U-Boot 的那棵树已经含有正确的公钥。
4. 制作固件 FIT 时，`mkimage` 再把验证它的公钥写入 `spl.dtb`。最终，SPL 的树受外层 GBI 保护，U-Boot 的树受固件 FIT 保护，Linux 的树以 `dtbo.img` 的名字进入系统镜像，受主 vbmeta 中的摘要保护。

#### 3.2.1 按使用者检查 DTB

在宿主机执行下面几条只读命令。文件都来自同一次 `make image`。

```bash
(
    cd build/linux-stack || exit 1
    fdtget -l spl.dtb /signature
    fdtget -l control.dtb /signature
    fdtget -t s virt.dtb /soc/interrupt-controller@24000000 status
    fdtget -t s virt.dtb /chosen bootargs
    cmp virt.dtb dtbo.img
)
```

前四条命令在默认镜像上依次读到以下内容。最后一条 `cmp` 成功时不打印内容。

```text
key-spl
key-fit
disabled
console=ttyS0,115200 earlycon=sbi iommu.passthrough=0 iommu.strict=1 panic=-1
```

**为什么这里看不到本次的槽号？** 生成 `virt.dtb` 时还不知道本次会选 A 还是 B。槽号和本次启动的校验信息在运行时确定。进入客体执行 `cat /proc/cmdline` 和 `cat /proc/bootconfig`，能看到最终传给 Linux 的内容。两者的来源见[第 03 章](03-boot.md)第 2.2.2 节。

## 4. 少一张卡时从哪里查

进入客体后把下面三组结果放在一起看。

```sh
ls /sys/bus/pci/devices/
ls /dev/nvme*
ls /dev/accel/
```

- 根总线上缺端口，先查 QEMU 的设备参数和端口编号。
- 有端口却没有下游 GPU，检查 `bus=rpN`，再查桥下的总线号。
- 六个 BDF 都有，`accel` 节点却不全，转到[第 07 章](../part-03-pcie/07-enumeration.md)检查 BAR 分配和驱动探测。如果启动未到 Linux，先按[第 03 章](03-boot.md)定位最后一条固件日志。
