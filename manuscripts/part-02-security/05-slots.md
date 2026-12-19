# 第05章　NVMe 双槽与 dm-verity

S1 每次开机都要先决定用哪一套系统。它读 `misc` 选 A 或 B，把这次尝试记到盘上，再加载同一槽里的 S2。S2 校验启动镜像，Linux 挂载系统分区，最后由用户空间写回启动成功。中间在哪一步失败，决定了什么时候会换槽。

## 1. S1 从哪里找系统

### 1.1 NVMe 上的分区

在这块 16 GiB 的 NVMe 盘上，S2 和启动所需的小镜像各有两份。大文件系统放在同一个 `super` 分区中，内部再分 A、B。下表的 p1 表示 Linux 中的 `/dev/nvme0n1p1`，其余依次类推。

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

例如本次选 B，S1 从 p2 取 S2，后面读的是 p4、p6、p8、p10 和 p12。进入 Linux 后，根文件系统也要用 `system_b`。NOR 里备用的 GBI 与这里的 B 槽独立选择。

### 1.2 misc 怎么选槽

- **位置**　p15 开头的两个扇区各有一份记录。先检查 CRC，再从有效记录中选序号较新的一份。
- **作用**　记录上一次选了谁、还允许重试几次、Linux 有没有确认系统可用。
- **关键点**　两份记录各自都保存 A 和 B 的信息。写下一份记录时可以保留上一份，避免一次写入中断就失去选择依据。

| 字段 | 新盘 A / B | 含义 |
| --- | --- | --- |
| priority | 15 / 14 | 合格槽中优先选数值大的，同分优先上次的活动槽 |
| bootable | 1 / 1 | 这个槽能否参加本次选择 |
| successful_boot | 0 / 0 | Linux 是否已经确认过这个槽 |
| tries_remaining | 7 / 7 | 未确认的槽还允许尝试多少次 |

选择时先排除不可启动的槽。没有成功过的槽还要有剩余次数。再按优先级选，同分时参考上次的活动槽。

写盘时，`persist` 选择另一个扇区，更新序号和 CRC。写完立即读回，逐字节比较一致才更新 `last`。CRC 用来发现记录损坏。能否运行所选槽的代码，仍由签名和版本检查决定。

[`tgpu_boot.c`](../../platform/boot/s1/tgpu_boot.c) · 第 102–115 行

```c
static int persist(int *last, struct tgpu_meta *m)
{
    int next = 1 - *last;
    struct tgpu_meta check __aligned(64);
    m->sequence++;
    m->checksum = tgpu_checksum(m);
    sectors[next] = *m;
    if (blk_dwrite(disk, gpt[14].start + next, 1, &sectors[next]) != 1 ||
        blk_dread(disk, gpt[14].start + next, 1, &check) != 1 ||
        memcmp(&check, m, sizeof(check)))
        return -EIO;
    *last = next;
    return 0;
}
```

下面的 `tgpu_select` 只返回候选槽编号，扣次数和写盘在它的调用方完成。

[`slot.h`](../../platform/boot/include/slot.h) · 第 42–56 行

```c
static inline int tgpu_select(const struct tgpu_meta *m)
{
    int best = -1;
    for (int i = 0; i < 2; i++) {
        const struct slot_info *s = &m->slot[i];
        if (s->bootable != 1 || s->successful_boot > 1 || !s->priority ||
            s->priority > 15 || s->tries_remaining > TGPU_MAX_TRIES ||
            (!s->successful_boot && !s->tries_remaining))
            continue;
        if (best < 0 || s->priority > m->slot[best].priority ||
            (s->priority == m->slot[best].priority && m->active == i))
            best = i;
    }
    return best;
}
```

### 1.3 在宿主机读出两份选槽记录

先关闭使用这块盘的虚拟机，再在仓库根目录执行。下面只读取数据，`misc.init` 留着制盘时的原始状态，`nvme.img` 则保留实际开机留下的记录。默认布局里 p15 从第 16367 MiB 起。

```bash
python3 - <<'PY'
from pathlib import Path
from struct import unpack_from
from zlib import crc32

out = Path("build/linux-stack")
for name, offset in (("misc.init", 0), ("nvme.img", 16367 << 20)):
    with (out / name).open("rb") as disk:
        disk.seek(offset)
        for i in range(2):
            raw = disk.read(512)
            if len(raw) != 512:
                raise SystemExit("记录不足一个扇区")
            magic, seq, active, ver, *state = unpack_from("<4I8B", raw)
            checksum, = unpack_from("<I", raw, 508)
            valid = (magic == 0x32425454 and active < 2 and
                     crc32(raw[:508]) == checksum)
            print(name, i, valid, seq, active, ver, state[:4], state[4:])
PY
```

[`struct tgpu_meta`](../../platform/boot/include/slot.h) 的前 16 字节依次为标识、序号、活动槽和系统版本。随后两个四字节数组分别属于 A 和 B，数组内部按上表顺序排列。最后四个字节是前 508 字节的 CRC32。

```text
文件        扇区 有效 序号 槽 版本  A             B
misc.init  0   True 0   0  0   [15, 1, 0, 7] [14, 1, 0, 7]
misc.init  1   True 1   0  0   [15, 1, 0, 7] [14, 1, 0, 7]
```

#### 1.3.1 从新盘第一次成功启动，哪个扇区会变

以系统版本 1、无故障、此前从未启动过的盘为例。新盘两份记录都有效，扇区 1 的序号更大，S1 先采用序号 1。下面是按 [S1](../../platform/boot/s1/tgpu_boot.c) 和 [boot-ok](../../platform/linux/rootfs/boot-ok.c) 的写入顺序推演的结果。

| 谁刚写完 | 写到哪个扇区 | 新序号 | 系统版本 | A 的四个字段 |
| --- | --- | --- | --- | --- |
| S1 选中 A，预扣一次 | 0 | 2 | 0 | `[15, 1, 0, 6]` |
| S2 校验通过，S1 写入版本 | 1 | 3 | 1 | `[15, 1, 0, 6]` |
| 六卡通过检查，Linux 确认 | 0 | 4 | 1 | `[15, 1, 1, 6]` |

因此，开机后同时读到一个 `successful_boot=0` 和一个 `successful_boot=1` 是正常的。看哪个扇区更新，才能知道本轮有没有确认。若开机停在挂载系统分区，最新记录应停在第二次写入。此时 S2 已经放行内核，Linux 还没有认可这个系统。

## 2. 为什么剩余次数为 0 还能看到 A 启动

看一次新盘连续挂载失败的过程。

1. 第一次开机，A 的优先级高。S1 先把 A 从 7 减到 6，写回 `misc` 后才运行 S2。这样后面即使断电，这次尝试也已计入。
2. 第七次开机，选择时 A 还有 1 次。写回时 S1 把 `bootable` 清零，串口显示 `remaining=0`。这只影响下一次选择，本次仍会加载 A。
3. 如果第七次成功，Linux 可以确认 A，以后不再扣次数。如果仍失败，第八次开机时 A 已用尽次数，S1 改选 B。

[`tgpu_boot.c`](../../platform/boot/s1/tgpu_boot.c) · 第 404–421 行

```c
m = sectors[last];
s = &m.slot[slot];
m.active = slot;
if (s->successful_boot)
    printf("TGPU: NVMe boot_%c previously confirmed\n", 'a' + slot);
if (!s->successful_boot) {
    printf("TGPU: NVMe boot_%c attempt %u\n", 'a' + slot,
           TGPU_MAX_TRIES + 1 - s->tries_remaining);
    if (!--s->tries_remaining)
        s->bootable = 0; /* This attempt still owns its last try. */
}
if (persist(&last, &m))
    hang();
printf("TGPU: S1 misc committed slot=%c remaining=%u success=%u\n",
       'a' + slot, s->tries_remaining, s->successful_boot);
rc = load_s2(slot, &l);
if (!rc)
    rc = execute_s2(&l);
```

这里举的是 Linux 已经接管后才发现问题的情况。如果 S1 发现 S2 签名不对，控制权还在加载器，它可以当场排除这个槽，转去检查另一个槽。

## 3. S2 和 Linux 各检查哪些数据

### 3.1 先验证启动所需的镜像

S1 先核验 S2 的 FIT 配置、载荷、槽号和版本，把代码复制到 `0x88800000`，执行 `fence.i` 再跳到 `s2_main`。S2 调用 [AVB](https://android.googlesource.com/platform/external/avb/+/master/README.md) 验证服务。主 vbmeta 的公钥、签名、版本和标志通过后，按描述符分别处理。

- **Hash**　读取 `init_boot`、`vendor_boot` 和 `dtbo` 的指定内容，计算摘要，与主 vbmeta 中的记录逐个比较。
- **Chain**　主 vbmeta 为 `boot` 指定子公钥。沿 boot 尾部 `AVBf` 指向的位置找到子 vbmeta，先验子签名，再用其中的摘要校验内核镜像。
- **Hashtree**　为 `system`、`vendor` 和 `product` 提供可信的哈希树根。大分区留到 Linux 读取数据块时验证，缩短进入内核前的等待时间。

### 3.2 再挂载 super 里的文件系统

[verify_avb](../../platform/boot/s1/tgpu_boot.c) 要求两份 vbmeta 的版本都与本槽 S2 一致，标志位为零。加载器把两份 vbmeta 的组合摘要传给 Linux。首阶段 init 重新读取这两份数据，算出 SHA-256，与 `/proc/bootconfig` 中的 `androidboot.vbmeta.digest` 对照。

接下来用板级 ramdisk 中的 `/lp.sha256` 核对逻辑分区主表，主表不匹配就检查备用表。组合摘要确认启动元数据，LP 表摘要确认分区位置，哈希树根确认真正读到的数据块。

本工程支持 [LP 元数据](https://android.googlesource.com/platform/system/core/+/master/fs_mgr/liblp/include/liblp/metadata_format.h) 的 10.0 版子集，每个逻辑分区使用一段连续区间。比如 `system_a` 从 `super` 内第 2048 个 512 字节扇区开始。`super` 起点在盘上 207 MiB，因此系统数据从 208 MiB 开始。`dm-linear` 负责把逻辑块换算到 p13 的位置，`dm-verity` 在它上面按块核对哈希树。文件系统挂在校验后的设备上。

[`verity.c`](../../platform/linux/initramfs/verity.c) · 第 205–214 行

```c
REQUIRE(start >= 2048 && start < (1UL<<24) && count <= (1UL<<24)-start &&
        bytes && !(bytes % 4096) && bytes < count*512 && be64(d+28) == bytes &&
        be64(d+36) <= count*512 - bytes);
snprintf(args, sizeof(args), SUPER " %lu", (unsigned long)start);
mapper(linear, "linear", count, args);
hex(d + 180 + strlen(name), root);
snprintf(args, sizeof(args), "1 /dev/mapper/%s /dev/mapper/%s 4096 4096 %lu %lu sha256 %s -",
         linear, linear, (unsigned long)(bytes/4096), (unsigned long)(bytes/4096), root);
mapper(full, "verity", bytes/512, args);
printf("TGPU: %s -> verity -> linear -> super @%lu\n", full, (unsigned long)start);
```

#### 3.2.1 串口里的 @133120 是怎样算出来的

[制盘程序](../../platform/images/image.py) 在 `super` 内给 A、B 各保留一片空间。A 的第一份数据从相对偏移 1 MiB 开始，B 再向后移 4096 MiB。同一槽内，每下一个分区的起点相隔 64 MiB。LP 表中的偏移单位是 512 字节扇区。

| 逻辑分区 | 文件系统数据 | 分配区间长度 | A 相对 p13 起点 | B 相对 p13 起点 |
| --- | --- | --- | --- | --- |
| system | 32 MiB | 34 MiB | 1 MiB | 4097 MiB |
| vendor | 16 MiB | 18 MiB | 65 MiB | 4161 MiB |
| product | 8 MiB | 10 MiB | 129 MiB | 4225 MiB |

以 `vendor_a` 为例，系统启动后 `insmod /lib/modules/tgpu.ko` 会经过 `/lib` 到 `vendor/lib` 的符号链接。驱动文件所在的分区可以按下面的方法找到。

1. 从 `super` 内部算，`65 × 2048 = 133120` 个扇区。串口打印 `vendor_a -> verity -> linear -> super @133120`。
2. 从整块盘算，还要加上 p13 前面的 207 MiB，所以 `vendor_a` 从盘上第 272 MiB 开始。对 `/dev/nvme0n1p13` 建表时直接使用相对扇区号，不能再加一次 207 MiB。
3. 前 16 MiB 是文件系统。余下空间容纳校验树、签名元数据及填充。驱动文件在文件系统中的具体块号由 ext4 决定。读取时，dm-verity 检查相应数据块，dm-linear 负责找到盘上对应的位置。

如果只有 `vendor_a` 的块校验失败，先对照本次选槽和上述偏移，再核对 `vendor` 的树根。已经成功挂载 `system_a` 只能说明这一段路径可用。

## 4. 谁来确认本次启动成功

系统完成挂载并检查六个加速器节点后，`boot-ok` 再读一次最新记录，核实当前槽号和版本，设置成功和可启动标记，写到另一个扇区并执行 `fsync`。只看见 `Starting kernel` 时，这次确认还没有发生。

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

| 发生什么 | 谁发现 | 后续动作 |
| --- | --- | --- |
| S2 签名错误、主或子 vbmeta 校验失败 | S1 或 S2 | 本槽标记不可启动，同一次上电立即重选 |
| 未确认的系统槽挂载失败 | 首阶段 init | 拒绝启动并关机，下一次开机继续按剩余次数选择 |
| 已确认槽以后才发生运行期坏块 | Linux | verity 拒绝有问题的读取。当前没有常驻健康服务自动撤销既有成功标记 |
| 两槽均不可用或 misc 两份都无效 | S1 | 进入恢复入口。模拟生产策略停机，开发态开放受限串口命令 |

开发态的恢复入口支持受限串口下载、向 p1～p12 刷写和选择活动槽。它不提供完整的 USB Fastboot。在开发态，`set_active` 验证通过后就返回 S1 选槽循环，当次开机可以继续进入 Linux。再次开机用来检验确认状态是否持久保存，操作过程见[第 06 章](06-security-tests.md)。
