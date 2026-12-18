# 第06章　驱动签名与安全启动实验

Linux 已经起来，为什么还可能没有 `/dev/accel/accel0`？从装驱动到执行向量加，还会检查两份文件。内核先检查驱动模块，驱动再检查要交给 GPU 的 RV32 程序。下面先看两次检查在哪发生，再用一组破坏镜像的实验验证各级能否拦住错误。

## 1. 从装入模块到加载 GPU 程序

### 1.1 Linux 装入 tgpu.ko

- **位置**　模块签名密钥在内核构建目录。模块装入时由 Linux 检查签名。
- **作用**　决定是否允许这段驱动代码进入内核运行。若 `insmod` 已报签名错误，PCI 核心还没有机会调用它的 `probe`。
- **下一步**　模块注册 PCI 驱动。每匹配一张卡，`tgpu_probe` 都要为这张卡准备固件。

### 1.2 驱动加载 rv32.bin

驱动分别申请程序包 `rv32.bin` 和分离签名 `rv32.p7s`。检查长度后，把可信证书加入临时密钥环，调用 `verify_pkcs7_signature` 检查程序包。

[`tgpu_fw.c`](../../linux-6.18/drivers/gpu/tgpu/tgpu_fw.c) · 第 10–51 行

```c
int tgpu_load_firmware(struct tgpu_card *d)
{
    struct device *dev = &d->pci->dev;
    const struct firmware *sig;
    struct key *ring;
    key_ref_t key;
    int ret;

    ret = request_firmware(&d->fw, "tgpu/rv32.bin", dev);
    if (ret)
        return ret;
    ret = request_firmware(&sig, "tgpu/rv32.p7s", dev);
    if (ret)
        goto out;
    ret = -EINVAL;
    if (!d->fw->size || d->fw->size != GPU_KERNEL_COUNT * PAGE64)
        goto put_sig;
    ring = keyring_alloc(".tgpu", GLOBAL_ROOT_UID, GLOBAL_ROOT_GID,
                         current_cred(), KEY_POS_ALL, KEY_ALLOC_NOT_IN_QUOTA,
                         NULL, NULL);
    if (IS_ERR(ring)) {
        ret = PTR_ERR(ring);
        goto put_sig;
    }
    key = key_create_or_update(make_key_ref(ring, true), "asymmetric", NULL,
                               tgpu_fw_cert, sizeof(tgpu_fw_cert), KEY_POS_ALL,
                               KEY_ALLOC_NOT_IN_QUOTA);
    if (IS_ERR(key)) {
        ret = PTR_ERR(key);
    } else {
        key_ref_put(key);
        ret = verify_pkcs7_signature(d->fw->data, d->fw->size, sig->data,
                sig->size, ring, VERIFYING_FIRMWARE_SIGNATURE, NULL, NULL);
    }
    key_put(ring);
put_sig:
    release_firmware(sig);
out:
    if (ret)
        release_firmware(d->fw);
    return ret;
}
```

通过后驱动保留程序内容供初始化使用。失败时顺着 `put_sig` 和 `out` 看哪些资源已经释放。如果串口出现 `RV32 firmware refused`，说明驱动已经运行到这里，应核对程序包、签名和证书是否配套。

## 2. 准备两套互不影响的实验环境

1. 在宿主机执行 `make all` 生成开发镜像。`root.key` 委派生成 `boot.cert` 后可以离线保管。`boot.key` 签 GBI，`spl.key` 和 `fit.key` 分别签固件 FIT 和 S2 FIT。
2. `avb.key` 和 `bootavb.key` 分别签主、子 vbmeta，`fw.key` 单独签 GPU 程序。保留各自的公钥，方便定位是哪一级拒绝了镜像。
3. 测试升级时可用 `IMAGE_VERSION=2 make image` 同时设置 GBI 和两个系统槽的版本。提高版本下限要单独指定 `--floor`，最多 32。先确认备用镜像也满足新下限。
4. 模拟生产策略使用独立目录，执行 `OUT=$PWD/build/locked TGPU_LIFECYCLE=prod make all`，再执行 `OUT=$PWD/build/locked make run`。正常启动后只有串口状态，没有交互式 root shell。密钥和镜像与开发目录分开保存。

## 3. 怎样证明每一级都做了检查

在开发目录对应的仓库根目录运行 `make security`。[测试程序](../../tests/linux/check.py) 从当前构建复制测试盘，用 `misc.init` 还原新盘状态。只有连续开机的实验复用同一份测试盘。下表的 S1～S10 是用例编号，日志里的 S1、S2 则是加载器名称。

| 编号 | 操作 | 实际观察 |
| --- | --- | --- |
| S1 | 改两槽头部已签区域 | BootROM 拒绝启动 |
| S2 | 改 SE、PM、PBL、OpenSBI 或 U-Boot 所在段，再单独破坏内层签名 | 外层失败时不放行 SPL。外层合法、内层失败时停在 SPL |
| S3 | 分别替换根公钥或委派公钥的一个字节 | 两种情况均未进入 SPL |
| S4 | 临时提高 OTP 版本下限，再单独签发更高版本 GBI 并保留旧 OS | 第一次在 BootROM 被拒，第二次在 U-Boot 拒绝两个旧系统 |
| S5 | 改 super 中 system_a 首个数据块 | dm-verity 报损坏，拒绝挂载 |
| S6 | 从临时目录插入未签名的模块 | Linux 打印 Loading of unsigned module is rejected |
| S7 | 在客体 tmpfs 覆盖固件内容并重新加载模块 | 六卡均拒绝注册。恢复原文件后向量加通过 |
| S8 | 测试生产 ROM 的调试标志及交互入口 | 未锁时拒绝启动，锁定后正常验签但不提供客体 shell |
| S9 | 破坏 GBI A。另在同一份盘让 system_a 七次挂载失败 | 固件可选备用副本。第八次开机选择系统 B，p15 记录 A 剩 0 次，B 剩 6 次且已确认 |
| S10 | 分别向开发和生产策略 ROM 提供全零 OTP | 开发态告警并用内置开发信任根验签，生产态拒绝 |

### 3.1 只破坏内层签名

以 S2 用例为例。要测 SPL，就必须让前面的 ROM 顺利通过。测试先改固件 FIT 的配置签名，再给外面的 GBI 重新签名。

[`check.py`](../../tests/linux/check.py) · 第 283–291 行

```python
firmware = bytearray((OUT / "firmware.itb").read_bytes())
sig = subprocess.check_output(["fdtget", "-t", "bx", OUT / "firmware.itb",
                               "/configurations/boot/signature-1", "value"])
signature = bytes(int(b, 16) for b in sig.split())
firmware[firmware.index(signature)] ^= 1
log = boot("S2-spl", "SPL: failed to boot", TGPU_FLASH=sign_fixture(tmp, firmware),
           forbidden=("OpenSBI v", "Starting kernel"))
require(log, "GBI A verified", "Failed to verify required signature")
print("PASS S2-spl", flush=True)
```

在宿主机检查 `build/linux-stack/test-logs/S2-spl.log`，按顺序找下面两行。

```text
TGPU BROM: GBI A verified (P-384/SHA-384)
Failed to verify required signature 'key-spl'
```

若只出现 `Authentication Fail`，错误提前被 ROM 截住了。若后面还有 OpenSBI 或 `Starting kernel`，说明出错后仍继续执行。测试同时检查允许出现和禁止出现的文字，才能区分这两种情况。

### 3.2 对照恢复过程

S7 用例换入损坏的 GPU 程序，检查六张卡是否都拒绝注册，再换回正确程序运行向量加。选槽实验则要把多次开机的记录放在一起看，尤其要区分最后一次尝试和下次重选。

| 看哪个日志 | 改了哪里 | 关键证据 |
| --- | --- | --- |
| S2-os.log、boot-chain.log | 分别改 S2 载荷或 boot 内核数据 | A 拒绝、B 确认。boot 用例还必须出现 AVB 错误 |
| init_boot.log、vendor_boot.log、dtbo.log、vbmeta.log | 每次只改一个 A 分区 | 都在同一次启动选中 B |
| S2-recovery.log、S2-repair.log | 两个 S2 都损坏，随后通过开发串口刷回签过的 A | 第一次没有进入 Linux，刷回后重新验签并启动 |
| S2-confirmed.log | 复用刚确认的 A | `remaining=6 success=1`，已成功的槽不再扣次数 |
| misc-backup.log、misc-invalid.log | 坏一份或同时坏两份记录 | 第一种使用可读副本，第二种进入恢复入口 |
| lp-backup.log、lp-invalid.log | 坏一份或同时坏两份 LP 表 | 第一种使用备份，第二种禁止切换根 |
| S5-root.log、S9-retry7.log、S9-os.log | 保留同一份坏块测试盘 | 第七次 A 剩 0 次，第八次 B 启动并确认 |

在宿主机执行以下命令，对照第 05 章的七次尝试。

```bash
cd build/linux-stack/test-logs
grep -E 'attempt|misc committed|corrupted|verification failed|confirmed' \
    S5-root.log S9-retry7.log S9-os.log
```
