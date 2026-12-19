# 第03章　从复位到 Linux 串口

在 QEMU 的同一条串口上，先看见 BootROM、SE、PM、SPL 和 OpenSBI 的输出，接着是 U-Boot 中的 S1、NVMe 上的 S2，最后才是 Linux 内核和两个阶段的 init。调试时可以分三段看。

1. **NOR 固件准备**　BootROM 验证 SE，SE 启动 PM 并准备 PBL，随后由 SPL 验证 OpenSBI 和 U-Boot。
2. **NVMe 系统加载**　U-Boot 中的 S1 选择启动槽，读取并验证 S2。S2 验证 Linux 所需的镜像并把它们放入 RAM。
3. **Linux 初始化**　内核启动第一个进程，挂载系统分区，加载 GPU 驱动。六张卡就绪后确认本次启动。

## 1. 从复位到 U-Boot

### 1.1 BootROM

- **位置**　[复位入口](../../platform/boot/bootrom/start.S) 位于 M 模式启动程序中，hart 0 运行 `authenticate`，其余 hart 等待共享标志 `ready`。
- **作用**　读取 OTP，检查 NOR 上启动清单的签名，加载并校验 SE。第一份启动包失败时可尝试备用包。
- **排查**　先找 `TGPU BROM: SE verified`。这句出现，表示 ROM 已经可以把控制权交给 SE。后面的 PM、SPL 仍需各自通过检查。

### 1.2 SE 启动 PM，再准备后续固件

原板上 SE 负责早期硬件准备，PM 参与电源管理。QEMU 已经提供可读写的内存。本项目让 SE 在 `0x86400000` 起写入并读回 256 个机器字，共 2 KiB，再让 PM 控制其他 hart 何时可以离开等待循环。

[`se.c`](../../platform/boot/early/se.c) · 第 15–25 行

```c
log("TGPU SE: RAM check passed\r\n");
if (!load(base, 1))
    return 0;
asm volatile("fence.i" ::: "memory");
if (!pm(ready, 0))
    return 0;
log("TGPU PM: hart gate closed\r\n");
if (!load(base, 2) || !load(base, 3) || !load(base, 4) || !load(base, 5))
    return 0;
log("TGPU SE: verified PBL, firmware and SPL DT\r\n");
return pm(ready, 1);
```

`load` 的第二个参数是清单索引。1 对应 PM，2 和 3 对应 SPL 与它的控制树，4 和 5 拼成固件 FIT。任一项失败，SE 返回 ROM。这里有两次 PM 调用。第一次把 `release` 设成 0，只检查其他 hart 仍在等待。第二次传入 1，才允许它们继续执行。

[`pm.c`](../../platform/boot/early/pm.c) · 第 4–13 行

```c
int pm_main(volatile unsigned *ready, unsigned release)
{
    if (*ready || release > 1)
        return 0;
    if (release) {
        asm volatile("fence rw, rw" ::: "memory");
        *ready = 1;
    }
    return 1;
}
```

写入 `ready` 前先执行内存屏障。等待方在 [start.S](../../platform/boot/bootrom/start.S) 看到标志后执行读屏障和 `fence.i`，然后把自己的 hart 编号放进 `a0`，把 SPL 控制树地址放进 `a1`。如果日志到 `hart gate closed` 就停止，优先查之后的四次镜像加载。

### 1.3 PBL、OpenSBI、U-Boot

这里由 U-Boot SPL 承担 PBL 的加载职责。读取 FIT 的入口是 [spl_load_simple_fit](../../u-boot-2025.10/common/spl/spl_fit.c)。各 hart 跳到 `0x80000000`，SPL 从 `0x86000000` 的控制树取出公钥，检查 [固件 FIT](../../platform/boot/spl/firmware.its) 的配置签名和载荷。OpenSBI 在 M 模式提供运行时服务，再把执行权交给 S 模式的 U-Boot。

原板文档里的 TF-A、TEE、UEFI 分工可对照 [TF-A 的启动说明](https://trustedfirmware-a.readthedocs.io/en/latest/design/trusted-board-boot.html)。当前 RV64 板没有虚拟出独立安全核、物理 DDR 训练、Arm TEE 或原厂 UEFI。SE 与 AP 的日志都输出到 QEMU 的 `-serial stdio`，按前缀区分。

### 1.4 U-Boot 怎样进入 S1

`make uboot` 先加载 [qemu-riscv64_spl_defconfig](../../u-boot-2025.10/configs/qemu-riscv64_spl_defconfig)。[构建脚本](../../scripts/tgpu-linux.sh) 再启用 `CONFIG_CMD_TGPU_BOOT`，将默认启动命令设为 `tgpu_boot`。[板级 Makefile](../../u-boot-2025.10/board/emulation/qemu-riscv/Makefile) 只把这个命令编进 U-Boot 主程序。SPL 负责加载固件，不参与 NVMe 选槽。

板级目录里的 `tgpu_boot.c` 链接到 [S1 源文件](../../platform/boot/s1/tgpu_boot.c)，修改选槽逻辑只需要改这一份。要查命令实现，在仓库根目录执行 `make where TOPIC=do_tgpu_boot`。

## 2. 系统加载器

### 2.1 S1 为什么先初始化 IOMMU

S1 读 `misc` 之前，NVMe 控制器就需要 DMA。此时 Linux 尚未运行，S1 先为 IOMMU 和 NVMe 设置 BAR0，再给 NVMe 的 Requester ID 16 配一个有效设备上下文。

[`tgpu_boot.c`](../../platform/boot/s1/tgpu_boot.c) · 第 51–62 行

```c
    /* Sv39 identity mappings for the two GiB of RAM. U/R/W/A/D, no X. */
    root[2] = (0x80000000UL >> 2) | 0xd7;
    root[3] = (0xc0000000UL >> 2) | 0xd7;
    /* Extended 64-byte DC at RID 16. All other entries stay invalid. */
    ddt[16 * 8 + 3] = (8ULL << 60) | ((ulong)root >> 12);
    ddt[16 * 8] = 1;
    mb();
    writeq(directory, DDTP);
    if (readq(DDTP) != directory || pci_init())
        return -EIO;
    return nvme_scan_namespace();
}
```

两条 Sv39 根表叶项覆盖 2 GiB 客体 RAM。只有虚拟 NVMe 在此阶段得到这组映射。S1 读取 A/B 记录、扣除未确认槽的尝试次数并写回，再从本槽加载 S2 到 `0x88800000`。详细选槽规则见[第 05 章](../part-02-security/05-slots.md)。

### 2.2 S2 先验哪些镜像

S2 是独立编译的程序。它用 [loader.h](../../platform/boot/include/loader.h) 约定的函数指针调用 U-Boot 提供的读盘和 libavb 服务。下面的数组只列四项，主 vbmeta 由 libavb 自行读取，boot 尾部的子 vbmeta 则按主表里的授权关系查找。

[`loader.c`](../../platform/boot/s2/loader.c) · 第 101–110 行

```c
__attribute__((section(".entry")))
int s2_main(struct loader *l)
{
    static const char *const requested[] = {"boot", "init_boot", "vendor_boot", "dtbo", 0};
    l->log("\nTGPU: S2 verifying vbmeta and chained boot\n");
    if (l->verify(l, requested))
        return -1;
    l->log("TGPU: S2 AVB verified, assembling boot v4 + bootconfig\n");
    return assemble(l);
}
```

### 2.3 内核、ramdisk 和设备树摆在哪里

| 输入 | S2 取出的内容 | 交接时的地址或用途 |
| --- | --- | --- |
| boot | v4 头后的 RV64 Image 和公共命令行 | `0x80400000` |
| init_boot | 通用 ramdisk，含 BusyBox 和 `/init` | 从 `0x89000000` 开始 |
| vendor_boot | 板级 ramdisk、厂商命令行、bootconfig | 接在通用 ramdisk 后，补入 `/verity` 和 LP 表摘要 |
| dtbo | 这块虚拟板使用完整 DTB | `0x88000000`，交给 U-Boot 修订 `/chosen` |
| vbmeta 与 boot 的子 vbmeta | 合并计算 SHA-256 | 作为 `androidboot.vbmeta.digest` 进入 bootconfig |

1. 从已经验证过的缓冲区取出 RV64 Image 和完整 DTB。
2. 按这块板的约定先放通用 ramdisk，再接板级 ramdisk。两个包不包含同名文件。[AOSP 的通用布局](https://source.android.com/docs/core/architecture/partitions/vendor-boot-partitions) 对拼接顺序另有规定，移植镜像时须核对。
3. 拼接公共命令行、板级命令行、槽号和版本。把板级配置、AVB 摘要及槽后缀写到 ramdisk 末尾，追加 bootconfig 长度、校验和及结束标记。
4. S2 返回后，S1 撤销早期 DMA 权限，调用 `booti`。U-Boot 更新设备树 `/chosen` 下的 `bootargs`、`linux,initrd-start` 和 `linux,initrd-end`，最后进入 Linux。

[`tgpu_boot.c`](../../platform/boot/s1/tgpu_boot.c) · 第 64–72 行

```c
static void storage_stop(void)
{
    /* Every synchronous block request has completed before revocation. */
    writew(PCI_COMMAND_MEMORY, NVME_CFG + PCI_COMMAND);
    readw(NVME_CFG + PCI_COMMAND);
    writeq(0, DDTP);
    if (readq(DDTP))
        hang();
}
```

## 3. PID 1 怎样启动系统

### 3.1 首阶段 init

内核解包 ramdisk 后执行 [`/init`](../../platform/linux/initramfs/init)。它先挂载 devtmpfs、proc 和 sysfs，等到 NVMe 分区可见，再运行 `/verity`。后者核对 vbmeta 摘要，解析 super 中的逻辑分区表，为 system、vendor、product 分别建立带校验的块设备。

### 3.2 板级检查和切根

`/init` 每隔 100 ms 检查一次 `/dev/nvme0n1p15`，最多等待 100 次。看到分区后仍要检查实际内容。`system` 挂到 `/root`，另外两份分别挂到它下面的 `vendor` 和 `product`。

[`init`](../../platform/linux/initramfs/init) · 第 24–40 行

```sh
echo 'TGPU: init first_stage'
i=0
while [ ! -b /dev/nvme0n1p15 ] && [ "$i" -lt 100 ]; do
    $bb usleep 100000
    i=$((i+1))
done
/verity "$slot" || refuse
for name in system vendor product; do
    target=/root/$name
    [ "$name" != system ] || target=/root
    $bb mount -t ext4 -o ro,noload "/dev/mapper/${name}_$suffix" "$target" || refuse
done
echo 'TGPU: init policy check'
read -r board < /root/product/etc/board || refuse
[ "$board" = tgpu-virt ] && [ -r /root/vendor/lib/modules/tgpu.ko ] || refuse
for dir in dev sys proc; do $bb mount --move "/$dir" "/root/$dir"; done
exec /bin/busybox switch_root /root /sbin/init "$slot" "$version" "$life"
```

`init policy check` 出现时，三个文件系统已经挂好。下一步核对 product 里的板名是否为 `tgpu-virt`，检查 vendor 中的模块是否可读，再把 `/dev`、`/proc`、`/sys` 移到新根下。`switch_root` 让同一个 PID 1 继续运行 `/sbin/init`。这里使用 Linux 板级检查，没有引入 Android 的 SELinux 策略服务、Zygote 和 Java 服务。

### 3.3 第二阶段 init

[`init`](../../platform/linux/rootfs/init) · 第 7–19 行

```sh
all_cards() {
    for card in 0 1 2 3 4 5; do
        [ -c "/dev/accel/accel$card" ] || return 1
    done
}
if insmod /lib/modules/tgpu.ko && all_cards && /sbin/boot-ok "$1" "$2"; then
    echo "TGPU: available accelerators"
    ls -l /dev/accel/
    if [ "$3" = 2 ]; then
        echo "TGPU: production guest shell disabled"
        while :; do sleep 3600; done
    fi
    echo "Run tgpu-vec-add [card ordinal] to submit a SIMT kernel."
```

`insmod` 触发驱动探测。模块加载成功后还要检查六个字符设备，全部存在才让 `boot-ok` 写回成功状态。生产模式在这里保持运行，开发模式通过 BusyBox 打开 `/bin/sh`。串口里最终接受用户命令的程序就是这个 shell。

在客体输入以下命令，依次核对槽号、AVB 摘要、三个文件系统和六个设备节点。

```sh
cat /proc/cmdline
cat /proc/bootconfig
cat /proc/mounts
ls -l /dev/accel/
```

## 4. 对照串口判断停在哪一段

| 在串口看到 | 正在做的事 | 从哪里读起 |
| --- | --- | --- |
| TGPU BROM | hart 0 读 OTP、核验 NOR 清单和 SE，其他 hart 等待 | [start.S](../../platform/boot/bootrom/start.S) · [auth.c](../../platform/boot/bootrom/auth.c) |
| TGPU SE、TGPU PM | 检查 RAM，加载 PM，验证 SPL 和后续镜像，最后放行其他 hart | [se.c](../../platform/boot/early/se.c) · [pm.c](../../platform/boot/early/pm.c) |
| U-Boot SPL | 承担 PBL 的加载职责，检查固件配置签名以及三个载荷的哈希 | [firmware.its](../../platform/boot/spl/firmware.its) |
| OpenSBI | 提供 RV64 M 模式运行时服务，按 SPL 提供的信息进入 S 模式 U-Boot | [固件打包脚本](../../scripts/tgpu-linux.sh) |
| S1 misc committed | 从 NVMe 选槽并记账，验签 S2，跳转到其独立入口 | [tgpu_boot.c](../../platform/boot/s1/tgpu_boot.c) |
| S2 AVB verified | 校验启动分区，摆放 Linux Image、设备树和 ramdisk | [loader.c](../../platform/boot/s2/loader.c) |
| init first_stage | 核对摘要，构造逻辑块设备，挂载三个只读文件系统 | [首阶段 init](../../platform/linux/initramfs/init) |
| init second_stage | 加载 GPU 驱动，确认六张卡就绪，写回启动成功 | [系统 init](../../platform/linux/rootfs/init) |

- **出现 `NVMe IOMMU setup failed`**　S1 还没有读到选槽记录。检查[控制器位置](02-machine.md)以及 `storage_init` 的 BAR 和 DMA 配置。
- **出现 `S2 AVB verified`，还没出现 `Starting kernel`**　先检查 S2 组装镜像的长度和返回值，再看 S1 有没有交给 `booti`。这句日志在调用 `assemble` 前输出。
- **出现 `init first_stage`，随后报告 `root verification failed`**　从 NVMe 节点、vbmeta 摘要、逻辑分区表和文件系统挂载依次检查。多个失败分支都会调用 `refuse`。
- **出现 `Linux on verified NVMe root`，没有 shell**　查看 [第二阶段 init](../../platform/linux/rootfs/init)。驱动失败、设备不全和写回失败会走关机分支。若最后一行是 `production guest shell disabled`，说明模拟生产策略已生效。
