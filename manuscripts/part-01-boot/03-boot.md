# 第03章　从复位到 Linux 串口

在宿主机执行 `make run`，直到串口能输入 `tgpu-vec-add 0`，中间经过三段程序。

1. **启动准备**　QEMU 复位入口 → BROM → SE → PM → U-Boot SPL（PBL）→ OpenSBI → U-Boot 主程序。到这里，板子有了一个能访问启动盘的加载环境。
2. **系统加载**　S1 选择 A/B 槽 → 验证并运行该槽的 S2 → S2 校验和组装镜像 → U-Boot 执行 `booti` → Linux 接管。到这里，内核已得到自己的代码、设备树和初始文件系统。
3. **用户空间初始化**　`/init` 挂载系统分区 → 检查板型并切根 → `/sbin/init` 加载 GPU 驱动 → 六卡就绪 → 写回启动成功。开发模式最后打开串口 shell。

全程只有一路串口。`TGPU SE` 和 `TGPU PM` 标出固件执行到了哪里，`TGPU: init` 标出 Linux 的用户进程执行到了哪里。**看到 `Starting kernel ...`、看到根文件系统挂好、看到 `OS slot A confirmed`，分别回答三个不同的问题。** 本章按这三个交接点读一次真实启动。示例取自默认开发镜像的 `build/linux-stack/test-logs/linux.log`。

## 1. 启动准备

### 1.1 BROM（BootROM）怎样找到第一份可信固件

- **位置**　[QEMU virt 板级代码](../../qemu-10.2.50/hw/riscv/virt.c) 在 `0x1000` 放复位跳板。[启动脚本](../../platform/qemu/virt.sh) 用 `-bios brom.elf` 指定本项目的验证程序，[链接脚本](../../platform/boot/bootrom/rom.ld) 把入口放在 `0x87000000`。
- **输入**　`otp.bin` 模拟 4 KiB 的一次性配置区，映射到 `0x10101000`。`flash.bin` 是 32 MiB 的只读 NOR 镜像，从 `0x20000000` 开始。前者保存信任依据，后者保存待检查的程序。
- **作用**　让第一个执行的固件有明确的来源。这里信任的是宿主机指定的 BROM 和 OTP，宿主机本身属于信任范围。真机的片内 ROM、熔丝和物理防写不在模型内。

**上电后哪个核先工作？** 默认启动四个 RISC-V 硬件线程，文中称为 hart。各 hart 进入 [`_start`](../../platform/boot/bootrom/start.S) 后关闭中断，只有 hart 0 建栈并调用 [`authenticate`](../../platform/boot/bootrom/auth.c)。其余三个 hart 反复读取同一个 `ready`。这样，只有一个执行者写入下一阶段要运行的内存。

1. `authenticate` 检查 OTP 中的标识、生命周期、调试限制和最低允许版本。开发镜像对全空 OTP 有专门处理，见[第 04 章](../part-02-security/04-trust.md)。
2. `boot_slot` 先从 `0x20040000` 读取 NOR A 包。核对清单格式、版本、根公钥摘要、启动公钥授权和清单签名，再检查六项载荷的偏移与长度。
3. `load_verified(base, 0)` 把 SE 复制到 RAM，对**实际将执行的副本**计算摘要。通过后打印 `SE verified`，执行 `fence.i`，进入 SE。
4. 如果 A 包验证失败，或者 SE 在放行其他 hart 前返回失败，BROM 再试 `0x20440000` 的 B 包。两个包都不能用时打印 `Authentication Fail` 并停在等待循环里。

此时还没有读取 NVMe。**NOR 选 B 后，系统仍然可以从 NVMe 的 A 槽启动。** 第 4 节给出了这次试验的串口记录。

### 1.2 SE FW（安全引擎固件）怎样准备 RAM

- **位置**　NOR 包内偏移 `0x1000`，运行地址 `0x86200000`，入口 [`se_main`](../../platform/boot/early/se.c)。
- **作用**　先检查一小块 RAM，再通过 BROM 传入的 `load` 回调装载后续程序。回调的两个参数分别是当前 NOR 包的基址和清单项编号。
- **关键点**　SE 从 `0x86400000` 起写入 256 个 64 位机器字，内容为 `0x5a5a5a5a ^ i`，随后逐个读回。通过只说明这 2 KiB 可按预期读写。QEMU 已经提供 RAM，项目没有模拟 DDR 训练或另起一个安全核。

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

读这段代码时，先看两次 `pm` 之间发生了什么。清单从 0 编号，第 0 项是已经运行的 SE，第 1 项是 PM。第 2、3 项分别是 SPL 和给 SPL 使用的设备树。第 4、5 项把一份完整的 `firmware.itb` 分两段存进 NOR，装载时又连续拼回 `0x80200000`。其中任何一项校验失败，SE 都会返回 BROM。

### 1.3 PM（电源管理固件）何时放行其他 hart

- **位置**　NOR 包内偏移 `0x11000`，运行地址 `0x86300000`，入口 [`pm_main`](../../platform/boot/early/pm.c)。
- **第一次调用**　`pm(ready, 0)` 检查放行标志仍为 0。成功后，由调用者 SE 输出 `TGPU PM: hart gate closed`。
- **第二次调用**　四项载荷全部通过后，`pm(ready, 1)` 先做内存屏障，再把 `ready` 写成 1。这是本板模拟的多核放行操作。电源轨、时钟和 PMIC 没有在这里建模。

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

等待方看到 `ready=1` 后先执行 `fence r, rw`，再执行 `fence.i`，然后把自己的 hart 编号放入 `a0`，SPL 设备树地址 `0x86000000` 放入 `a1`，跳到 `0x80000000`。hart 0 则在 SE 返回后走到同一段汇编。

**排查**　若串口只有 `hart gate closed`，先查后续四个清单项和是否重试了 B 包。此时连 SPL 都还没接到控制权，查 Linux 驱动不会得到原因。

### 1.4 PBL（U-Boot SPL）为什么还要再验一次

- **位置**　源码在 [U-Boot 的 SPL 目录](../../u-boot-2025.10/common/spl/spl.c)，输出为 `uboot/spl/u-boot-spl.bin`。它存放在 NOR 包内偏移 `0x21000`，运行于 `0x80000000`。
- **输入**　`spl.dtb` 带有签名验证用的 `key-spl`。RAM 中的 `firmware.itb` 包含 OpenSBI、U-Boot 主程序和另一份控制设备树。
- **分工**　前一级按 NOR 清单检查写到 RAM 的字节。SPL 按 [FIT 配置](../../platform/boot/spl/firmware.its) 选择这次要启动的程序组合，再核对组合中的镜像。FIT 是把多个镜像和启动配置放在一起的容器。

对照 [`spl_load_simple_fit`](../../u-boot-2025.10/common/spl/spl_fit.c) 和串口看这四项检查。

```text
## Checking hash(es) for config boot ... sha256,rsa3072:spl+ OK
## Checking hash(es) for Image opensbi ... sha256+ OK
## Checking hash(es) for Image uboot ... sha256+ OK
## Checking hash(es) for Image board ... sha256+ OK
```

1. `config boot` 把 `firmware` 指向 OpenSBI，把 `loadables` 指向 U-Boot，把 `fdt` 指向控制树。第一行确认这组选择的签名。
2. 后面三行分别确认三个镜像的内容。OpenSBI 装到 `0x80100000`，U-Boot 装到 `0x81200000`，控制树装到 `0x86080000`。
3. SPL 准备好下一阶段的入口和参数后进入 OpenSBI。如果有 `GBI A verified`，随后却出现 `Failed to verify required signature`，应先看 SPL 的公钥和这份 FIT，NVMe 的 A/B 选择还没开始。

### 1.5 OpenSBI 怎样把执行权交给 U-Boot

- **位置**　构建脚本从 `qemu-10.2.50/pc-bios/` 取出 `opensbi-riscv64-generic-fw_dynamic.bin`，打进固件 FIT。
- **作用**　OpenSBI 在机器模式（M 模式）提供运行时服务。后续 U-Boot 和 Linux 在监督模式（S 模式）运行，需要机器模式协助时可以通过 SBI 请求定时器、核间中断等服务。
- **交接**　[`spl_opensbi.c`](../../u-boot-2025.10/common/spl/spl_opensbi.c) 填写下一阶段地址与特权级。启动时核对以下三行即可知道 OpenSBI 准备跳到哪里。

```text
Domain0 Next Address        : 0x0000000081200000
Domain0 Next Arg1           : 0x0000000086080000
Domain0 Next Mode           : S-mode
```

`Next Arg1` 是 U-Boot 要用的控制树地址。它和前面交给 SPL 的 `0x86000000` 相差 `0x80000`。排查公钥问题时要分清这两棵树。

### 1.6 U-Boot 主程序怎样进入 S1

- **位置**　[默认板级配置](../../u-boot-2025.10/configs/qemu-riscv64_spl_defconfig) 选择 RV64 和 SPL。[构建脚本](../../scripts/tgpu-linux.sh) 打开 `CONFIG_CMD_TGPU_BOOT`、设置 `CONFIG_BOOTCOMMAND="tgpu_boot"` 和 `CONFIG_BOOTDELAY=-2`。
- **命令注册**　[板级 Makefile](../../u-boot-2025.10/board/emulation/qemu-riscv/Makefile) 把 S1 编进主程序。板级 `tgpu_boot.c` 链接到 [S1 源文件](../../platform/boot/s1/tgpu_boot.c)，文件末尾的 `U_BOOT_CMD` 把命令名绑定到 `do_tgpu_boot`。
- **运行**　主程序初始化设备模型和控制台后执行默认命令。看到 `U-Boot 2025.10` 只说明主程序已开始运行。出现 `NVMe boot_a attempt 1` 才表明 S1 已经读盘并选中了 A。

整条路径使用 OpenSBI 和 U-Boot。参考平台里的 TF-A、TEE、UEFI 没有在这台 RV64 虚拟机上逐个运行。串口最后出现的交互式 shell 由 Linux 用户空间启动。

在宿主机检查编译结果时，先进入仓库根目录。

```bash
make where TOPIC=do_tgpu_boot
out=${OUT:-build/linux-stack}
grep -E '^CONFIG_(CMD_TGPU_BOOT|BOOTCOMMAND|BOOTDELAY|SPL_FIT_SIGNATURE|FIT_SIGNATURE)=' "$out/uboot/.config"
```

## 2. 系统加载器

把读盘选槽和加载 Linux 分成 S1、S2 两段，解决的是更新系统时谁先工作的问题。新系统可能连加载器都启动不了，板子必须先有一段独立于待更新槽的代码，能够读盘、改选另一槽并验证它。

- **S1（ABSelect）**　作为 U-Boot 的命令随 NOR 固件发布。它知道启动盘的布局，负责选择系统、保存尝试结果、检查 S2 并提供恢复入口。NOR 的两份固件包都包含这段代码。
- **S2（Linux Loader）**　单独编译，分别封装到 NVMe 的 `s2_a`、`s2_b`。它决定本槽需要验证哪些分区，怎样从镜像中取出内核、内存盘和启动参数。
- **两者怎么配合**　S1 调用 S2 时传入一个 [`struct loader`](../../platform/boot/include/loader.h) 指针。S2 通过其中的 `verify`、`format` 和 `log` 回调使用 U-Boot 的服务，组装好参数后返回。最终执行 `booti` 的仍是 S1。

### 2.1 ABSelect（S1）怎样选择启动槽

#### 2.1.1 先让 NVMe 读到磁盘

NVMe 控制器要把读出的扇区写进 RAM。此时 Linux 的 IOMMU 驱动还没有启动，谁允许这次 DMA？答案在 [`storage_init`](../../platform/boot/s1/tgpu_boot.c)。

1. 从 ECAM 的 `0x30008000` 和 `0x30010000` 读设备身份，确认根总线上的 `00:01.0` 是 RISC-V IOMMU，`00:02.0` 是 NVMe。
2. 为两个设备分别配置 BAR0，地址为 `0x40000000` 和 `0x40010000`。检查 IOMMU 的目录指针处于关闭状态，并确认支持所需的地址翻译能力。
3. 在两条 Sv39 根表叶项中建立恒等映射，覆盖从 `0x80000000` 开始的 2 GiB 客体 RAM。只有 NVMe 的请求者编号 RID 16 取得有效设备上下文。这个阶段给了 NVMe 很大的可访问范围，六张 GPU 均未取得该映射。
4. 发布目录并回读确认，执行 `pci_init()` 和 `nvme_scan_namespace()`。此后才可以使用块设备接口读取分区表。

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

若日志为 `NVMe IOMMU setup failed`，先检查设备位置、BAR 和目录配置。若为 `invalid NVMe layout`，则程序已走到取块设备、检查 512 字节扇区、核对 GPT 或读取 `misc`。两处错误都会停机，此时没有可靠的选槽依据。

#### 2.1.2 从两份记录里选一份，再从两个系统里选一个

`misc` 在 `/dev/nvme0n1p15`。开头两个扇区各放一份完整的 `tgpu_meta`，每份都描述 A **和** B。先决定哪份记录有效，才能用这份记录决定启动哪个槽。

1. [`tgpu_latest`](../../platform/boot/include/slot.h) 检查格式标识、活动槽编号和 CRC。只剩一份有效就用那份，两份都有效就按 `sequence` 取更新的一份。
2. `tgpu_select` 先看槽是否有资格参加选择，再比较优先级。初次制盘由 [`metadata()`](../../platform/images/image.py) 写入以下四个字段。

   - `priority` 表示优先级。A 为 15，B 为 14。合格槽中优先级高的胜出，同分才参考 `active`。
   - `bootable` 表示允许启动。初值都为 1，只有值为 1 才能参加这次选择。
   - `successful_boot` 表示 Linux 是否确认过本槽。初值为 0。已经确认的槽仍要验签，但不再扣尝试次数。
   - `tries_remaining` 表示未确认槽剩余的尝试次数。初值为 7。未确认且次数已耗尽的槽不再入选。

3. 第一次应选 A。S1 把 `active` 设为 0，先把 A 的次数从 7 减到 6，再用 `persist` 写入另一扇区。写后读回比对，通过才去加载 A 的 S2。
4. 如果断电发生在写回之后，下一次开机会看见已经扣过的次数。假如等系统成功才扣，坏系统每次都在记账之前崩溃，就会一直抢先于 B 被选中。

**一次正常启动要写几次记录？** 新盘从 `sequence=1` 开始。S1 第一次写入尝试信息，序号变成 2。S2 返回成功后，S1 保存镜像版本，序号变成 3。Linux 在六张卡都就绪后再写一次确认，序号变成 4。下次看到 `previously confirmed` 时，剩余次数仍可为 6。

#### 2.1.3 从 s2_a 加载代码，失败后怎么处理

1. `load_s2` 先把第一个扇区读到 `0x90000000`。从 FIT 头取得总长度，限制在 4 MiB 内，再读完整包并核对格式。
2. 先用 U-Boot 控制树中的公钥校验 `boot` 配置，再校验它选中的固件载荷。还要检查 `TGPUS202`、槽号和版本下限。生命周期字段非零时还要核对载荷中的固件证书摘要。
3. 载荷开头含版本、槽号、证书摘要和 AVB 公钥。S1 保留指向这段数据的指针，只把后面的程序复制到 `0x88800000`。执行 `fence.i` 后，`execute_s2` 把这个地址作为函数入口。
4. `load_s2` 或 `execute_s2` 返回错误时，S1 清掉该槽的 `bootable` 和 `successful_boot`，保存后立即重新选槽。这条路径在同一次开机中就能改试 B。

[`tgpu_boot.c`](../../platform/boot/s1/tgpu_boot.c) · 第 419–428 行

```c
rc = load_s2(slot, &l);
if (!rc)
    rc = execute_s2(&l);
if (rc) {
    printf("\nTGPU: OS slot %c rejected (%d)\n", 'A' + slot, rc);
    s->bootable = s->successful_boot = 0;
    if (persist(&last, &m))
        hang();
    continue;
}
```

**还有一种失败发生得更晚。** 如果 Linux 已经接管，后来挂载根文件系统失败，就没有机会返回上面的 `continue`。本次尝试已经扣过，下一次加电再从 `misc` 判断。第七次选中 A 时，S1 把 1 扣成 0，同时清除 `bootable`，但仍执行刚刚选中的 A。如果这一次启动成功，`boot-ok` 可以把它重新设为可启动。

两槽都不合格或两份记录都无效时，S1 进入 `recover`。串口会打印 `minifastboot`，只有开发生命周期 1 才继续处理命令。它支持查询槽数、接收数据、向指定启动分区写入和重新选择活动槽。`set_active` 要求目标 S2 和系统先通过验证。这个接口的传输介质是串口，详见[第 06 章的恢复试验](../part-02-security/06-security-tests.md)。

### 2.2 Linux Loader（S2）怎样把一套系统交给内核

#### 2.2.1 LoadImageAndAuth　读取并验证本槽镜像

如果启动时把整个 `super` 读一遍，首个进程就要等大量暂时用不到的数据。这里把检查分成两个时机。**启动内核前，先验证本次要执行的内容和后续校验的依据。挂载文件系统后，读取哪个数据块，内核就校验哪个数据块。**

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

数组中只有四个名字，为什么日志里还出现 `vbmeta`？因为四项是 S2 要取回的镜像，验证这些镜像所需的元数据由 libavb 读取。以 A 槽为例，实际顺序如下。

1. `l->verify` 回到 S1 的 [`verify_avb`](../../platform/boot/s1/tgpu_boot.c)。它传给 `avb_slot_verify` 的后缀是 `_a`。读盘回调 `resolve` 只允许访问本槽指定的分区，避免本次验证混入 B 槽的镜像。
2. libavb 验证 `vbmeta_a`。S1 的 `trust` 将主公钥与已经通过 FIT 校验的 S2 载荷中的 520 字节公钥比对。签名正确、签名者符合要求、回滚检查通过，才接受这份元数据。
3. 主表中的三类描述符解决不同问题。

   - **Hash**　`init_boot_a`、`vendor_boot_a`、`dtbo_a`。按描述符指定的实际镜像长度计算摘要，与签名元数据中的值比较。分区预留容量和有效内容长度要区分开。
   - **Chain**　主表授权另一把公钥校验 `boot_a`。从分区末尾的页脚定位子 vbmeta，验过子表后再用它的 Hash 描述符检查内核镜像。
   - **Hashtree**　主表保存 `system`、`vendor`、`product` 各自的树根摘要、块大小和树的位置。Linux 之后用这些参数建立 dm-verity。

4. 回调要求结果中有两份 vbmeta 和四个加载好的分区。两份元数据依次应为 `vbmeta`、`boot`，标志为零，回滚索引都要与 S2 的版本一致。然后按名称把四个缓冲区填入 `parts[0..3]`。
5. 以主表在前、子表在后的顺序计算组合摘要。S2 将它写入 bootconfig。首阶段 init 再次读盘后，就能检查自己读到的元数据是否和启动时通过验证的那一对相同。

**`S2 AVB verified` 出现在 `assemble` 之前。** 这时镜像已验过，程序还要检查镜像头、长度和内存布局。后续组装直接读已经验证的缓冲区，避免再从分区读取另一份内容。

#### 2.2.2 BootLinux　摆放内核、ramdisk、启动参数和设备树

[`assemble`](../../platform/boot/s2/loader.c) 按本板约定解析 Android v4 启动镜像。这里复用了镜像格式，里面运行的是 RV64 Linux。读源码时可以把地址常量和 [`loader.h`](../../platform/boot/include/loader.h) 放在一起看。

1. **Kernel**　检查 `boot` 和 `init_boot` 的 `ANDROID!` 标记、头长度、版本与载荷边界。`boot` 提供内核，`init_boot` 提供通用内存盘。跳过 4096 字节头页，把 `Image` 复制到 `0x80400000`，最大允许 64 MiB。
2. **Ramdisk**　从 `0x89000000` 开始，先复制 `init_boot` 的通用包，再紧接着复制 `vendor_boot` 的板级包。前者带 BusyBox、`/init`，后者带 `/verity` 和 `/lp.sha256`。两段压缩数据合计最多 32 MiB。这是[本项目制盘脚本](../../platform/images/image.py)和加载器共同约定的顺序。
3. **Cmdline**　公共参数来自 `boot`，包括 `console=ttyS0,115200 earlycon=sbi`。板级参数来自 `vendor_boot`，包括 `iommu.passthrough=0 iommu.strict=1 panic=-1`。S2 再追加 `bootconfig`、`tgpu.slot`、`tgpu.version` 和 `tgpu.life`。进入 Linux 后可以从 `/proc/cmdline` 看到它们。
4. **Bootconfig**　先复制板级的 `androidboot.hardware`，再追加组合摘要、验证状态和槽后缀。文本补齐到 4 字节边界，尾部写入长度、字节和与 `#BOOTCONFIG` 结束标记。`rd_size` 包含这段尾部。首阶段从 `/proc/bootconfig` 读取摘要。
5. **DTB**　这台虚拟机在 `dtbo` 分区中存放完整 DTB。S2 复制到 `0x88000000`。U-Boot 随后更新 `/chosen` 下的 `bootargs`、`linux,initrd-start` 和 `linux,initrd-end`，告诉内核去哪里取启动参数和内存盘。
6. **交回 S1**　S2 返回后，`execute_s2` 释放 libavb 持有的缓冲区。已经复制到目标地址的镜像和 `loader` 中的参数仍然有效。S1 写回版本、设置 `bootargs`、撤销启动阶段的 DMA 配置，然后执行 `booti`。

[`loader.c`](../../platform/boot/s2/loader.c) · 第 72–83 行

```c
copy((void *)KERNEL_ADDR, boot + 4096, kernel);
copy((void *)DT_ADDR, dt, l->parts[3].size);
copy(rd, generic + 4096, first);
copy(rd + first, vendor + 4096, second);
used = first + second;
copy(rd + used, vendor + cfg, len);
for (int i = 0; i < 32; i++)
    l->format(digest + i * 2, 3, "%02x", l->digest[i]);
n = l->format((char *)rd + used + len, 512,
              "androidboot.vbmeta.digest = \"%s\"\n"
              "androidboot.verifiedbootstate = \"green\"\n"
              "androidboot.slot_suffix = \"_%c\"\n", digest, 'a' + l->image->slot);
```

**为什么跳转前还要操作 NVMe？** 前面 S1 给控制器提供了一套临时 DMA 映射。现在同步块读写已经返回，需要先关闭 NVMe 的总线主控权限并读回，再把 IOMMU 的目录指针清零。Linux 会建立自己的映射。清零后回读异常时，这段代码直接停机。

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

#### 2.2.3 Kernel　从 booti 到第一个进程

下面是本次串口日志中前后相邻的几个关键点，中间省略了其他输出。

```text
TGPU: OS slot A verified, version 1
Moving Image from 0x80400000 to 0x80200000, end=0x81383000
## Flattened Device Tree blob at 88000000
Starting kernel ...
Booting Linux on hartid 0
Load bootconfig: 202 bytes 10 nodes
Run /init as init process
```

**为什么出现两个内核地址？** `0x80400000` 是 S2 交给 `booti` 的位置。[`booti_setup`](../../u-boot-2025.10/arch/riscv/lib/image.c) 读取 RISC-V Image 头里的 `text_offset`。本次 RAM 基址为 `0x80000000`，偏移为 `0x200000`，因此 [`booti`](../../u-boot-2025.10/cmd/booti.c) 用 `memmove` 把镜像移到 `0x80200000`，再更新入口。这个位置此前放的是已经用完的固件 FIT。

[`boot_jump_linux`](../../u-boot-2025.10/arch/riscv/lib/bootm.c) 调用内核入口时，`a0` 传启动 hart 编号，`a1` 传最终设备树地址。[`head.S`](../../linux-6.18/arch/riscv/kernel/head.S) 是 RV64 内核入口，随后进入 [`start_kernel`](../../linux-6.18/init/main.c)。这里的 `hartid 0` 来自本次日志，其他轮次可能选中不同的启动 hart。

**从内核入口到 `/init`，谁来创建 PID 1？**

1. `start_kernel()` 在内核中完成早期初始化，随后进入 [rest_init()](../../linux-6.18/init/main.c)。这里调用 `user_mode_thread(kernel_init, NULL, CLONE_FS)`，让新任务先执行内核中的 `kernel_init()`。它取得 PID 1，此时还没有运行 shell 脚本。
2. `kernel_init_freeable()` 通过 `do_basic_setup()` 执行内核初始化调用。其中的 [populate_rootfs()](../../linux-6.18/init/initramfs.c) 安排解包工作。等 `wait_for_initramfs()` 返回，内核才能可靠地在内存文件系统中找 `/init`。
3. `ramdisk_execute_command` 默认指向 `/init`。如果访问检查失败，内核打印 `check access for rdinit=... failed`，清掉这个选择，转入 `prepare_namespace()`。本项目把解析 `super` 和建立校验映射的步骤放在 `/init` 里，缺少它就无法按本章的流程挂载系统。
4. 能访问 `/init` 时，`kernel_init()` 通过 `run_init_process()` 请求执行它。内核的[脚本加载器](../../linux-6.18/fs/binfmt_script.c) 读取第一行 `#!/bin/busybox sh`，继续打开解释器 `/bin/busybox`。它和脚本必须在切根之前就能读到。

[`main.c`](../../linux-6.18/init/main.c) · 第 1392–1405 行

```c
static int run_init_process(const char *init_filename)
{
	const char *const *p;

	argv_init[0] = init_filename;
	pr_info("Run %s as init process\n", init_filename);
	pr_debug("  with arguments:\n");
	for (p = argv_init; *p; p++)
		pr_debug("    %s\n", *p);
	pr_debug("  with environment:\n");
	for (p = envp_init; *p; p++)
		pr_debug("    %s\n", *p);
	return kernel_execve(init_filename, argv_init, envp_init);
}
```

**串口只到 `Run /init as init process` 怎么查？** 上面代码先打印路径，再调用 `kernel_execve()`。如果后面出现 `Failed to execute /init`，先核对文件权限、脚本第一行和解释器是否进了同一套镜像。若已经看到 `TGPU: init first_stage`，脚本至少完成了基础挂载和选槽参数检查，可以继续查 NVMe 和 `/verity`。

**修改板级配置时，先分清下面三处。**

- **源码与编译结果**　源码在 `linux-6.18/`。脚本把 [`virt.config`](../../platform/linux/virt.config) 作为 `KCONFIG_ALLCONFIG` 输入运行 `alldefconfig`。在默认输出目录里，`kernel/.config` 是依赖解析后的最终配置，`kernel/arch/riscv/boot/Image` 是用于制盘的内核。
- **设备树**　[`virt.sh`](../../platform/qemu/virt.sh) 按启动时的拓扑生成 `virt.dtb`。构建脚本先复制出 SPL 和 U-Boot 的控制树，再修改 Linux 使用的树。SPL 读 `spl.dtb`，U-Boot 读 `control.dtb`，Linux 读 `dtbo_a` 或 `dtbo_b` 中那份。三份树的公钥和用途各有区别。
- **启动必需的驱动**　PCIe 主桥、IOMMU、NVMe、GPT、设备映射器、dm-verity、ext4 都需在切根前就绪。GPU 驱动 `CONFIG_DRM_TGPU=m` 放在 vendor 分区内，等挂载后再加载。若把读取 vendor 本身必需的驱动也只放在 vendor 中，系统就无法先读出它。

宿主机上可以核对本次实际使用的配置。

```bash
out=${OUT:-build/linux-stack}
grep -E '^CONFIG_(PCI_HOST_GENERIC|RISCV_IOMMU|BLK_DEV_NVME|EFI_PARTITION|BLK_DEV_DM|DM_VERITY|EXT4_FS|BOOT_CONFIG|DRM_TGPU)=' "$out/kernel/.config"
grep -E 'Moving Image|Booting Linux|Kernel command line|nvme0n1:|Run /init' "$out/test-logs/linux.log"
```

#### 2.2.4 关键设备　Linux 要先认出谁

从串口挑出以下几行。主桥出现后，可以同时找到 NVMe 和 GPU，但启动过程中用到它们的时间相隔很远。

```text
pci-host-generic 30000000.pci: PCI host bridge to bus 0000:00
pci 0000:01:00.0: [1234:1337] type 00 class 0x030200 PCIe Endpoint
nvme nvme0: pci function 0000:00:02.0
 nvme0n1: p1 p2 p3 p4 p5 p6 p7 p8 p9 p10 p11 p12 p13 p14 p15
Run /init as init process
```

1. **PCIe**　Linux 从设备树的 `pci-host-ecam-generic` 节点建立根总线，读出端点身份，给每个 BAR 分配资源。此时看见 `1234:1337`，只说明 PCI 核心读到了卡的身份。下一步先要把装驱动的盘读出来。
2. **NVMe**　Linux 接管 `00:02.0`，为它准备队列和 DMA 映射。`nvme0` 表示控制器，`nvme0n1` 是它的第一个命名空间，`p1` 到 `p15` 是从 GPT 读出的分区。若只看到控制器，看不到 `p13` 和 `p15`，先检查命名空间容量与 GPT。
3. **GPU**　等用户空间挂载 `vendor` 后，才有条件加载 `tgpu.ko`。此时同一个 `01:00.0` 会再次出现在日志中，前缀从 `pci` 变为 `tgpu`。从第一行到驱动开始运行的两次匹配，详见[第 07 章](../part-03-pcie/07-enumeration.md)。

如果主桥和 NVMe 日志都有，`/init` 仍可能因为元数据或块校验失败而停机。下面就从这个时刻开始，按执行顺序查看两个 init 脚本。

## 3. Init　从第一个用户进程到可用的六张卡

内核解开 ramdisk 后，先运行 `/init`。磁盘上的 `/sbin/init` 此刻还读不到。前一个脚本要先把系统分区找出来、验证并挂载，才能把工作交给后一个脚本。整个过程由 PID 1 主持。

### 3.1 FirstStage　从 super 找到真正的根文件系统

#### 3.1.1 第一段脚本靠什么运行

- **位置**　[`platform/linux/initramfs/init`](../../platform/linux/initramfs/init) 和 `/bin/busybox` 打进通用 ramdisk。`/verity` 和 `/lp.sha256` 来自板级 ramdisk。两段在内核启动时已经可以使用。
- **准备工作**　脚本先挂载 devtmpfs、proc、sysfs，使设备节点、启动参数和内核设备信息可读。接着从 `/proc/cmdline` 取出 `tgpu.slot`、`tgpu.version` 和 `tgpu.life`。槽号 0 对应 `a`，1 对应 `b`。
- **等待条件**　每隔 100 ms 检查一次 `/dev/nvme0n1p15`，最多 100 次。循环结束后脚本就会调用 `/verity`，后者还要实际打开各分区。看到 p15 只能说明分区节点已出现。

**同名的 init 和 vendor 文件容易拿错，怎样找到要改的那份？**

| 要改变的行为 | 应当编辑的文件 | 构建时放在哪里 | 首次可用的时刻 |
| --- | --- | --- | --- |
| 等待 NVMe、决定挂载后缀 | [initramfs/init](../../platform/linux/initramfs/init) | `initrd.gz` 内的 `/init`，封装进 `init_boot` | 内核解包完成 |
| 解析逻辑分区、建立校验映射 | [verity.c](../../platform/linux/initramfs/verity.c) | `vendor.gz` 内的 `/verity`，封装进 `vendor_boot` | 与第一段脚本一起可用 |
| 加载 GPU 模块、开放调试终端 | [rootfs/init](../../platform/linux/rootfs/init) | `system` 内的 `/sbin/init` | 挂载 system 后可读，切根时执行 |
| 决定能否写回启动成功 | [boot-ok.c](../../platform/linux/rootfs/boot-ok.c) | `system` 内的 `/sbin/boot-ok` | 第二段脚本确认设备齐全后调用 |

例如，`/verity` 必须先读到 `vendor` 的位置，才能建立映射并挂载它。如果把 `/verity` 只放在磁盘上的 `vendor` 文件系统里，这一步就会陷入循环依赖。因此它随 `vendor_boot` 中的内存盘提前到达。 `tgpu.ko` 可以留到挂载 `vendor` 以后再读。

用下面的命令从宿主机核对[制盘脚本](../../scripts/tgpu-linux.sh)准备的输入。`awk` 输出归档路径和权限，`cmp` 核对切根后那份脚本。

```bash
out=${OUT:-build/linux-stack}
awk '$1 == "file" {print FILENAME, $2, $4}' "$out/init.cpio.list" "$out/vendor.cpio.list"
gzip -t "$out/initrd.gz" "$out/vendor.gz"
cmp platform/linux/rootfs/init "$out/system.dir/sbin/init"
readlink "$out/system.dir/lib"
```

通用清单里应有 `/bin/busybox` 和 `/init`，板级清单里应有 `/verity` 和 `/lp.sha256`。前三个可执行文件的权限都是 `0755`。最后一行应输出 `vendor/lib`。这些检查针对制盘时的文件。排查旧盘启动的问题时，还要按[第 05 章](../part-02-security/05-slots.md)确认实际选中的槽。

#### 3.1.2 为什么要在 Linux 里再读一次 vbmeta

S2 验证过的缓冲区已经释放了。现在 PID 1 要从磁盘取出文件系统的树根摘要。它怎样知道读到的仍是当时那份材料？

1. [`measure`](../../platform/linux/initramfs/verity.c) 按槽号选择主表和 boot。A 用 p11、p3，B 用 p12、p4。先读主表的 256 字节头，按认证区和附加区长度取出有效内容。
2. 在 boot 分区最后 64 字节找到 `AVBf` 页脚。按页脚中的偏移和长度读出子表，检查实际长度。
3. 按主表在前、子表在后的顺序计算 SHA-256。只计算两份有效元数据，分区填充不参与计算。
4. 从 `/proc/bootconfig` 读取 `androidboot.vbmeta.digest`。程序要求只找到一个匹配项。看到 `init verified vbmeta digest` 后，才可以从这份内存副本中取出各文件系统的树根摘要。

这里有两个容易混淆的摘要。**vbmeta 组合摘要**确认刚才读回的是哪一对元数据。**每个逻辑分区的根摘要**则用来校验该分区里的数据块。前者可以保护后者的来源，二者的值并不相同。

#### 3.1.3 动态分区怎样从一块 NVMe 盘变成三个设备

从 Linux 看，`super` 是一个分区 `/dev/nvme0n1p13`，里面同时放了 A、B 两套 `system`、`vendor`、`product`。要挂载 `system_a`，首先需要知道它在 `super` 内从哪里开始、占多大。记录这些范围的表称为逻辑分区元数据，简称 LP 表。

1. **找表**　从已经通过启动校验的板级 ramdisk 读取 32 字节的 `/lp.sha256`。A 槽在 `super` 内先读编号为 3 的 4 KiB 页，失败再试第 5 页。B 用第 4 和第 6 页。这里从第 0 页开始编号。
2. **核表**　对读到的 4096 字节做 SHA-256，与 `/lp.sha256` 比较。在同一份缓冲区中检查版本和表项布局。主表损坏时可以换备份，换 LP 副本不会切换系统槽。
3. **查范围**　[`map_partition`](../../platform/linux/initramfs/verity.c) 查找带槽后缀的分区名，再通过索引找到 extent，即这段数据的起始扇区和扇区数。本板每个逻辑分区只占一个连续区间。
4. **做地址映射**　建立 `system_a-linear`。当上层读取它的第 0 个扇区时，dm-linear 把请求转交给 `super` 的第 2048 个扇区。
5. **加上内容校验**　取出主 vbmeta 中 `system` 的 Hashtree 描述符，创建 `system_a`。这个设备把数据和哈希树的读取都交给 `system_a-linear`，向文件系统只暴露数据区。

[`verity.c`](../../platform/linux/initramfs/verity.c) · 第 208–214 行

```c
snprintf(args, sizeof(args), SUPER " %lu", (unsigned long)start);
mapper(linear, "linear", count, args);
hex(d + 180 + strlen(name), root);
snprintf(args, sizeof(args), "1 /dev/mapper/%s /dev/mapper/%s 4096 4096 %lu %lu sha256 %s -",
         linear, linear, (unsigned long)(bytes/4096), (unsigned long)(bytes/4096), root);
mapper(full, "verity", bytes/512, args);
printf("TGPU: %s -> verity -> linear -> super @%lu\n", full, (unsigned long)start);
```

以测试日志中的 `system_a -> verity -> linear -> super @2048` 为例，最后的 `2048` 是相对 `super` 的扇区号。一个扇区为 512 字节，2048 个扇区就是 1 MiB。`super` 本身从整盘的 207 MiB 处开始，所以 `system_a` 第一个数据块在**整盘的 208 MiB 处**。把相对扇区号直接当整盘地址会读错分区。

#### 3.1.4 dm-verity 怎样发现文件内容被改过

- **制盘时**　[`super_image`](../../platform/images/image.py) 建立 ext4 文件系统，再用 avbtool 为每个镜像生成哈希树。以 `system` 为例，32 MiB 数据分成 8192 个 4 KiB 块。每块的 SHA-256 摘要占 32 字节，一页可存 128 个摘要。
- **树如何缩小**　8192 个数据块产生的摘要占 64 个哈希块。再对这 64 块分别求摘要，可以放到 1 个上层块。对这个上层块求摘要得到树根。哈希块留在镜像的数据区之后，根摘要写进主 vbmeta 的描述符。
- **挂载时**　`/verity` 用 `DM_DEV_CREATE` 创建设备，`DM_TABLE_LOAD` 装入映射参数，再用未设置挂起标志的 `DM_DEV_SUSPEND` 使映射生效。每个分区先建 linear，再建 verity。三个分区合计建立六个映射设备。
- **读取时**　例如 ext4 第一次读取 `system_a` 的第一个块，内核根据树里的摘要检查该块，并确认相应哈希路径能连到已知树根。已验证的哈希块可复用。若内容不匹配，读取会报错。启动需要的数据读不到，挂载也就无法继续。

为什么已经打印了三行 `verity -> linear -> super` 还会挂载失败？这三行表示映射已建立。数据块实际被读到的时刻可能更晚。第 4 节的第七次启动恰好发生了这种情况。

### 3.2 板级检查与切根

到这一步，根分区、模块和板型文件分别位于三个文件系统。挂载顺序决定了后面能否从正确路径读出它们。

1. 把 `system_a` 只读挂到 `/root`。这将成为新的 `/`。
2. 把 `vendor_a` 和 `product_a` 分别挂到 `/root/vendor` 和 `/root/product`。三个分区均以 `ro,noload` 挂载。
3. 打印 `init policy check` 后，读 `/root/product/etc/board`，要求板名为 `tgpu-virt`，并检查 `/root/vendor/lib/modules/tgpu.ko` 可读。模块的签名检查要等下一阶段执行 `insmod`。
4. 把已有的 `/dev`、`/sys`、`/proc` 挪到新根下面，再用 `exec` 执行 `switch_root`。第二段脚本仍是 PID 1，并收到了槽号、版本和生命周期三个参数。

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

参考平台在这个阶段还会准备 SELinux 策略。本工程这里做的是板型和文件检查。遇到 `init policy check` 后停机，先查 product 的板名、vendor 的挂载和模块路径。

### 3.3 SecondStage　加载驱动并确认启动成功

#### 3.3.1 谁先执行，谁失败会中断启动

[`platform/linux/rootfs/init`](../../platform/linux/rootfs/init) 在新根文件系统内以 `/sbin/init` 运行。脚本先挂载临时目录和 tracefs，随后打印 `Linux on verified NVMe root`。这时还没有执行 `insmod`。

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

这里的 `&&` 决定了执行顺序。下面以卡 5 缺失为例。

1. `insmod /lib/modules/tgpu.ko` 通过制盘时创建的 `/lib → vendor/lib` 链接找到模块。内核先验模块签名，再注册 PCI 驱动。匹配到的每张卡分别进入 [`tgpu_probe`](../../linux-6.18/drivers/gpu/tgpu/tgpu_drv.c)。
2. 假设模块加载成功，但只出现 `accel0` 到 `accel4`。`all_cards` 检查 `accel5` 时返回 1。脚本不会执行 `boot-ok`，而会打印 `accelerator setup or boot confirmation failed` 并请求关机。
3. 六个节点均存在时，才会调用 `/sbin/boot-ok "$1" "$2"`。若启动槽或版本已变化，它也会拒绝写回。这时可以看到六张卡的驱动日志，但不会看到 `confirmed`。

#### 3.3.2 为什么必须写回 misc

[`boot-ok.c`](../../platform/linux/rootfs/boot-ok.c) 再次读取最新的记录，确认活动槽和版本都与刚启动的系统相同。然后把当前槽的 `successful_boot` 与 `bootable` 置 1，递增序号、更新 CRC，写到另一扇区并调用 `fsync`。

[`boot-ok.c`](../../platform/linux/rootfs/boot-ok.c) · 第 19–29 行

```c
index = tgpu_latest(pair);
if (index < 0 || pair[index].active != strtoul(argv[1], NULL, 10) ||
    pair[index].version != strtoul(argv[2], NULL, 10))
    return 1;
next = pair[index];
next.slot[next.active].successful_boot = 1;
next.slot[next.active].bootable = 1;
next.sequence++;
next.checksum = tgpu_checksum(&next);
if (pwrite(fd, &next, sizeof(next), (1 - index) * 512) != sizeof(next) || fsync(fd))
    return 1;
```

**确认的范围**　当前系统已切根，GPU 模块加载成功，六个设备节点存在，槽位记录已经写回。向量加结果是否正确还要由应用测试。另一个容易忽略的细节是，已经确认的槽再次启动时不会自动扣次数。若它在内核接管后才发生新的挂载故障，不能指望七次后一定自动切换。

#### 3.3.3 最后是谁在接收键盘输入

- **开发模式**　打印 `Run tgpu-vec-add`，然后执行 `setsid → cttyhack → /bin/sh`。前两步建立会话并安排控制终端，BusyBox 的 shell 负责解析输入。QEMU 的 `-serial stdio` 把这个终端接到宿主机。
- **模拟生产模式**　写回确认后打印 `production guest shell disabled` 并进入睡眠循环。此时没有交互提示符是预期行为。
- **服务范围**　本机的启动动作都能在两段 shell 脚本里找到。这里没有 Android 的 `init.rc` 解析器、Zygote、SystemServer 和桌面服务。要增加一个开机检查，应先确定它需要哪个分区，再决定它是否应该影响 `boot-ok`。

例如想在切根后检查卡 0 的 PCI 地址，可以先在开发模式的客体 shell 里执行下列命令。前两条确认系统选择，接下来两条确认设备。最后一条才真正提交 GPU 工作。

```sh
cat /proc/cmdline
cat /proc/bootconfig
ls -l /dev/accel/
ls -l /sys/class/accel/accel0/device
tgpu-vec-add 0
```

#### 3.3.4 实例　跟着 A 槽的三个参数走一遍

在宿主机上把一次正常开机的输出按原顺序筛出来。重点看 `slot`、`version` 和 `life` 如何分别影响分区名、确认动作和最后的终端。

```bash
out=${OUT:-build/linux-stack}
grep -aE '^Kernel command line:|^Run /init |^TGPU: init |^TGPU: OS slot [AB] confirmed|^Run tgpu-vec-add' "$out/test-logs/linux.log"
```

这次内核命令行末尾是 `tgpu.slot=0 tgpu.version=1 tgpu.life=1`。这三个数从哪里进来，切根时会不会丢？先看第一段脚本如何拆开命令行。

[`init`](../../platform/linux/initramfs/init) · 第 12–23 行

```sh
for arg in $($bb cat /proc/cmdline); do
    case "$arg" in
        tgpu.slot=*) slot=${arg#*=} ;;
        tgpu.version=*) version=${arg#*=} ;;
        tgpu.life=*) life=${arg#*=} ;;
    esac
done
case ${slot:-} in
    0) suffix=a ;;
    1) suffix=b ;;
    *) refuse ;;
esac
```

1. **读参数**　`for` 每次取出一个参数。遇到 `tgpu.slot=0` 时，`${arg#*=}` 去掉等号及之前的部分，得到 `0`。第二个 `case` 再把 0 转成后缀 `a`。找不到合法槽号时，代码直接调用 `refuse`，不会自行猜一个默认槽。
2. **按后缀挂载**　`/verity` 接收数字 0。挂载循环使用后缀 `a`，依次寻找 `system_a`、`vendor_a`、`product_a`。因此日志中看见 `system_b` 时，先回看本次的 `tgpu.slot`。
3. **传给第二段脚本**　把数值代入第 3.2 节最后一行，得到 `exec /bin/busybox switch_root /root /sbin/init 0 1 1`。切根以后，第二段通过 `$1`、`$2`、`$3` 取出三个值。它不用从挂载路径倒推版本号。
4. **确认并决定是否给终端**　设备齐全后执行 `/sbin/boot-ok 0 1`，检查 A 槽和版本 1。成功后再查 `$3`。本次是 1，所以出现 `Run tgpu-vec-add`。若生命周期为 2，确认成功后留在睡眠循环。

这也解释了为什么同一台机器能看到 `OS slot A confirmed`，却没有 shell 提示符。先查本次启动的生命周期以及是否打印 `production guest shell disabled`，再决定是否排查串口。

## 4. 常见问题与串口排查

### 4.1 怎样知道卡在哪一步

在宿主机仓库根目录执行 `make test` 会启动临时盘上的客体，默认串口日志保存在 `build/linux-stack/test-logs/linux.log`。有日志时直接筛选即可。

```bash
out=${OUT:-build/linux-stack}
grep -E 'TGPU|U-Boot|OpenSBI|Next Address|Moving Image|Starting kernel|nvme0n1:|Run /init|tgpu 0000:|Run tgpu' "$out/test-logs/linux.log"
```

| 最后一条有用的输出 | 这时可以确定什么 | 下一步查哪里 |
| --- | --- | --- |
| 连 `TGPU BROM` 都没看到 | 还不能确认 `authenticate` 运行到串口打印处 | 查宿主机启动错误、`-bios`、OTP 文件长度和 `-serial stdio` |
| `SE verified` | SE 已装载并校验 | 查 `se_main` 的 RAM 检查和 B 包回退日志 |
| `hart gate closed` | 已完成第一次 PM 调用 | 依次查 SPL、SPL 控制树和两段 FIT |
| `U-Boot SPL` 后有 `Failed to verify required signature` | SPL 已运行，固件 FIT 未获放行 | 对照 `spl.dtb` 的 `key-spl`、`firmware.itb` 和打包批次 |
| `S1 misc committed` | 尝试次数已保存 | 看后面有没有 `S2 verifying`，区分 S2 自身验证和系统 AVB 校验 |
| `S2 AVB verified` | 四个启动镜像已通过验证 | 查 `assemble` 的镜像头、长度和命令行返回值 |
| `Starting kernel ...` | U-Boot 已进入内核交接路径 | 查实际重定位地址、Linux DTB 和 `earlycon` |
| `init first_stage` | 正在从内存盘运行 | 查 15 个分区、`early mount refused`、vbmeta 摘要和 LP 表 |
| `Linux on verified NVMe root` | 已经切根 | 查 `insmod`、每卡 `probe`、六个节点及 `boot-ok` |
| `OS slot A confirmed` | 操作系统已写回确认 | 对照 `tgpu.life` 判断是否应出现 shell |

### 4.2 三次故障，为什么看见的都是 A 和 B

以下为 [`make security` 的测试记录](../part-02-security/06-security-tests.md) 摘录。每段都保留了能区别故障阶段的行，不同测试的磁盘互相独立。

**情形一　NOR A 包损坏，NVMe A 槽正常。** 在 `S9-fallback.log` 中，固件已经换到 B，但系统仍能选 A。判断依据是前两行写的是 `GBI`，后两行写的是 `slot`。

```text
TGPU BROM: GBI A rejected, trying B
TGPU BROM: GBI B verified (P-384/SHA-384)
TGPU: S1 misc committed slot=a remaining=6 success=0
TGPU: OS slot A confirmed
```

**情形二　A 槽的启动镜像校验失败。** `boot-chain.log` 里 A 还剩 6 次，S1 却在同一次开机里改试 B。原因是 S2 明确返回了错误，S1 立即禁用了 A。

```text
TGPU: S1 misc committed slot=a remaining=6 success=0
TGPU: AVB verification failed (3)
TGPU: OS slot A rejected (-1)
TGPU: NVMe boot_b attempt 1
TGPU: OS slot B confirmed
```

**情形三　A 槽的系统数据损坏。** 这次 AVB 已经通过，Linux 在读 ext4 数据时才发现错误。测试用同一张临时盘反复启动。前三行来自 `S9-retry7.log`，最后两行来自下一次开机的 `S9-os.log`。

```text
TGPU: S1 misc committed slot=a remaining=0 success=0
device-mapper: verity: 254:0: data block 0 is corrupted
TGPU: root verification failed, refusing startup
TGPU: S1 misc committed slot=b remaining=6 success=0
TGPU: OS slot B confirmed
```

排查时先看出错时谁还在运行。BROM 可以改选固件包，S1 可以改选系统槽。Linux 接管后，失败信息会留在串口中，下一次启动由持久化的 `misc` 记录决定还能不能再试。
