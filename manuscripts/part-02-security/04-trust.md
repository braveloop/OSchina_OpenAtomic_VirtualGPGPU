# 第04章　OTP、GBI 与固件验签

开机时先验证 NOR 里的固件，再验证 NVMe 上的系统。每一级都要解决两个问题。第一，我拿到的公钥是谁认可的？第二，用这把公钥可以放行哪些代码？下面从 CPU 复位后读到的第一份公钥讲起。

## 1. BootROM 如何确认第一份固件可信

### 1.1 NOR 里放了什么

- **位置**　[签名工具](../../platform/security/tgpu-sign.py) 生成 32 MiB 的 `flash.bin`。[QEMU](../../qemu-10.2.50/hw/riscv/virt.c) 把它映射到客体物理地址 `0x20000000`。
- **作用**　保存两份可独立检查的固件包 GBI。每份占 4 MiB，主、副两份在文件中的起点分别是 `0x40000` 和 `0x440000`。
- **读表方法**　下表的偏移从一份 GBI 的开头算。以主副本为例，U-Boot 所在的文件位置是 `0x40000 + 0x200000 = 0x240000`。ROM 读这个位置时用的客体地址就是 `0x20240000`。

| 区域 | 相对偏移 | 内容 | 放到哪里 |
| --- | --- | --- | --- |
| bootloader1 | `0x000000` | GBI v2 头、签名与委派证书 | ROM 原地读取 |
| bootloader1 | `0x001000`、`0x011000` | SE 和 PM | `0x86200000`、`0x86300000` |
| bootloader1 | `0x021000`、`0x080000` | PBL 即 U-Boot SPL、SPL 控制树 | `0x80000000`、`0x86000000` |
| bootloader2 | `0x100000` | 固件 FIT 前段，含 OpenSBI | 暂存到 `0x80200000` |
| bootloader3 | `0x200000` | 从 U-Boot 数据开始的 FIT 后段，含控制树和签名配置 | 紧接上一段 |

打包时，`mkimage` 先签好一份完整的 `firmware.itb`。工具在 FIT 中找到唯一的 U-Boot 二进制，从它的第一个字节切开，分别存到 bootloader2 和 bootloader3。开机时 SE 调用 ROM 的加载接口，把两段连续放回内存。SPL 收到的仍是一份完整的 FIT，可以照常验签。

### 1.2 OTP 为什么单独存放

假设把 NOR 中的程序、公钥和签名一起替换掉，只用包里的公钥验包里的签名，三者仍能对上。工程在 NOR 外另存了一份根公钥摘要，ROM 先用它核实公钥身份。

`otp.bin` 占 4 KiB，客体在 `0x10101000` 只读访问。这里假定宿主提供的 ROM 和 OTP 可信。能替换宿主文件的人也能改变信任起点，所以实验只验证客体介质的完整性。

| 偏移 | 内容 | 为什么要存 |
| --- | --- | --- |
| `0x00`、`0x04` | 魔数、生命周期 | 区分开发与模拟生产策略 |
| `0x08–0x37` | 根公钥 SHA-384 | 拒绝被整体替换的根公钥与证书 |
| `0x38`、`0x3c` | 最低版本位图、调试禁用位 | 约束回滚，生产策略还检查调试锁 |
| `0x40–0x6f` | GPU 固件证书 SHA-384 | 约束 GBI 与 S2 中的证书身份 |

### 1.3 ROM 按什么顺序验包

1. 读最低版本位图。低位连续三个 1 表示最低接受版本 3。签出版本 4 或成功启动一次，都不会自动改变这项设置。
2. 检查 GBI 格式、版本和镜像数量。对包中的根公钥算 SHA-384，与 OTP 比较。
3. 用根公钥验证启动公钥的委派证书，再用获准的启动公钥验证 GBI 头。这样平时签镜像只需使用启动私钥。
4. 检查每个镜像的范围。ROM 按规定地址加载 SE，对复制后的内容重新计算摘要。通过后才交给 SE，后续镜像也要逐份验证。

[`auth.c`](../../platform/boot/bootrom/auth.c) · 第 119–135 行

```c
for (uint32_t mask = otp->floor_mask; mask; mask >>= 1)
    floor++;
if (memcmp(h->magic, "TGPUGBI2", 8) || h->format != 2 || h->count != 6 ||
    h->total != 0x400000 || h->version < floor ||
    !hash_ok(h->issuer, 97, otp->root) ||
    memcmp(h->firmware_key, otp->fw_hash, 48) ||
    !verify(h->public_key, 97, h->issuer, h->cert_r, h->cert_s) ||
    !verify(h, 512, h->public_key, h->r, h->s))
    return 0;
for (int i = 0; i < 6; i++) {
    const struct image *im = h->image + i;
    if (im->offset != offsets[i] || !im->size ||
        im->size > offsets[i + 1] - offsets[i])
        return 0;
}
if (!load_verified(base, 0))
    return 0;
```

受签名保护的头共 512 字节。前 128 字节存固定信息，中间 6 项各占 56 字节，记录偏移、长度和 SHA-384，最后 48 字节存 GPU 固件证书摘要。加载地址由 ROM 指定。SE 在交给 SPL 前发现镜像损坏，可以退回 ROM 尝试另一份 GBI。若已进入 SPL，FIT 验签失败由 SPL 处理。

## 2. 从 SPL 到 Linux，下一把公钥放在哪里

| 验证方 | 公钥或信任信息来自哪里 | 放行什么 |
| --- | --- | --- |
| SPL | GBI 中的 `spl.dtb`，必选 `key-spl` | [firmware.its](../../platform/boot/spl/firmware.its) 指定的 OpenSBI、U-Boot、控制树，配置签名和各载荷摘要都要通过 |
| U-Boot 中的 S1 | 上一步的 `control.dtb`，必选 `key-fit` | [S2 FIT](../../platform/boot/s2/s2.its) 内的代码、槽号、版本、证书摘要与 AVB 公钥 |
| S2 请求的 libavb 服务 | S2 载荷中的 AVB 公钥 | 主 vbmeta 的签名、版本、标志以及各启动分区的描述符 |
| Linux 首阶段 init | S2 交给内核的 vbmeta 摘要、签过的板级 ramdisk | 三个逻辑分区的映射和哈希树根 |
| Linux 与 GPU 驱动 | 内核模块签名密钥、内核信任的 GPU 证书 | `tgpu.ko` 和 [RV32 程序包](../../linux-6.18/drivers/gpu/tgpu/tgpu_fw.c) |

以主 vbmeta 为例，验证服务从 S2 取得允许使用的 AVB 公钥。下面的 `trust` 同时比较长度和内容。`rollback` 则返回可接受的最低版本，当前两个回滚索引共用一个下限。

[`tgpu_boot.c`](../../platform/boot/s1/tgpu_boot.c) · 第 181–196 行

```c
static AvbIOResult trust(AvbOps *ops, const uint8_t *key, size_t len,
                         const uint8_t *meta, size_t size, bool *ok)
{
    const struct loader *l = ops->user_data;
    *ok = len == sizeof(l->image->avb_key) && !memcmp(key, l->image->avb_key, len);
    return AVB_IO_RESULT_OK;
}

static AvbIOResult rollback(AvbOps *ops, size_t loc, uint64_t *floor)
{
    const struct loader *l = ops->user_data;
    if (loc > 1)
        return AVB_IO_RESULT_ERROR_IO;
    *floor = l->floor;
    return AVB_IO_RESULT_OK;
}
```

## 3. 如何核对手里的镜像

### 3.1 从一条 SE 记录找到实际执行的程序

在宿主仓库根目录执行这一组命令。每条记录先给出相对于当前 GBI 的位置，再给出实际字节数。以 SE 为例，清单只占 512 字节，第一项程序却从 `0x1000` 开始。中间还要存放清单签名、签发者公钥和委派签名。[打包工具](../../platform/security/tgpu-sign.py)在制作镜像时把剩余空间填充到规定的边界。

```bash
cd build/linux-stack
python3 - <<'PY'
from pathlib import Path
from struct import unpack
from hashlib import sha384
with Path("flash.bin").open("rb") as flash:
    for slot in (0x40000, 0x440000):
        flash.seek(slot)
        magic, fmt, version, count, size = unpack("<8s4I", flash.read(24))
        print(hex(slot), magic, fmt, version, count, size)
        assert (magic, fmt, count, size) == (b"TGPUGBI2", 2, 6, 4 << 20)
        flash.seek(slot + 128)
        offset, length, expected = unpack("<II48s", flash.read(56))
        assert offset == 0x1000 and 0 < length <= 0x10000
        flash.seek(slot + offset)
        image = flash.read(length)
        assert len(image) == length
        print("SE", hex(slot + offset), length, sha384(image).digest() == expected)
PY
```

一次版本 1 开发镜像的输出如下。重新编译 SE 后，长度和摘要会随程序变化。

```text
0x40000 b'TGPUGBI2' 2 1 6 4194304
SE 0x41000 464 True
0x440000 b'TGPUGBI2' 2 1 6 4194304
SE 0x441000 464 True
```

1. 第一行中，`2` 是 GBI 格式，`1` 是这次发行的镜像版本。升级镜像时可以只改变后者。
2. `0x41000` 是宿主文件偏移。加上 NOR 窗口起点，ROM 从 `0x20041000` 取出这 464 字节，复制到 `0x86200000` 运行。即使换用备用包，目标地址仍然相同。
3. 最后一列只比较文件内容与清单记录。要知道**谁批准了这份清单**，还要回到第 1.3 节，查 ROM 对根公钥、委派证书和头部签名的检查。

### 3.2 怎样核对主 vbmeta 和 boot 子镜像

继续在 `build/linux-stack/` 下执行。保留 `boot.img` 和 `vbmeta.img` 在同一目录，计算组合摘要时工具会按子分区名查找文件。

```bash
python3 avbtool.py info_image --image vbmeta.img
python3 avbtool.py info_image --image boot.img
python3 avbtool.py calculate_vbmeta_digest --image vbmeta.img --hash_algorithm sha256
```

- **主表**　先找 `Chain Partition descriptor` 中的 `boot`，它使用回滚索引位置 1。再找三个 Hash 和三个 Hashtree 描述符。`system` 的 `Image Size` 是 33554432 字节，`Tree Offset` 也是 33554432。这表示第一块树数据紧接在文件系统数据之后。
- **子表**　打开 `boot.img` 时，工具从镜像尾部读出子 vbmeta。通过其中 `boot` 的 Hash 描述符，才找到需要校验的镜像范围。
- **最后一条命令**　把输出与本轮串口的 `init verified vbmeta digest` 逐位比较。这里比较的是主、子两份 vbmeta 的组合摘要。对 `vbmeta.img` 文件单独执行 `sha256sum` 会遗漏子表。

### 3.3 为什么固件能启动，两个系统槽却都被拒绝

假定开发镜像的 GBI、S2、主表和子表起初都是版本 1。现在把最低允许版本提高到 2。观察[版本实验](../../tests/linux/check.py)中的两个步骤。

1. 盘和固件都保持原样。ROM 读到最低版本 2，两个版本 1 的 GBI 都不合格。串口在 `Authentication Fail` 停下，S1 根本没有读盘。
2. 仅把外层固件包更新到版本 2。现在能看到 `GBI A verified`。S1 从盘上读到的两份 S2 仍是版本 1，`load_s2` 先后拒绝 A、B。此时应核对 NVMe 上的版本。

假如 S2 也升到 2，就轮到 [`verify_avb`](../../platform/boot/s1/tgpu_boot.c) 检查主、子两份表。`rollback` 给位置 0 和 1 返回同一个最低版本。项目另外要求两张表的版本都**等于所选 S2 的版本**。例如 S2 为 2、子表为 3，尽管都高于下限 1，混合版本仍会被拒绝。诊断时应分别记录最低版本、固件版本和这一槽的系统版本。

**全零 OTP 怎么处理？** 开发 ROM 逐字节检查 4096 字节，确实全零时才告警并使用内嵌开发策略。这个动作只改变 ROM 内部读策略的位置，OTP 设备仍保持原值。模拟生产 ROM 要求已配置的 OTP 和调试锁。相关串口断言见[第 06 章](06-security-tests.md)。
