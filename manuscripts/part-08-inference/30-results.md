# 第30章　系统验收与推理实测

验收分三步。第一步确认系统能从签名镜像启动，六张卡都能得到正确结果。第二步故意提供错误输入，观察哪一层拒绝它、下一次还能不能工作。第三步在输出 ID 和算子数一致的条件下比较速度。本章保留已有实验记录，复测时请以新生成的串口日志为准。

## 1. 每项测试应当观察到什么

在宿主仓库根目录按需要选择测试。只有 `make bench` 需要模型文件。脚本和判定逻辑在 [check.py](../../tests/linux/check.py)，系统日志位于 `build/linux-stack/test-logs/`，推理日志位于 `build/linux-stack/bench/test-logs/`。

| 入口 | 必须观察到的结果 |
| --- | --- |
| make qtest | 设备、命令环、SIMT 与 Managed 测试通过，Trace 能报告非法邮箱和缓冲区溢出 |
| [IOMMU qtest](../part-03-pcie/09-dma.md) | 在 virt 上验证五项地址翻译用例，以及 GPGPU 跨已映射页和未映射页的 DMA 故障 |
| make test | M 模式验签和 U-Boot 验签成功，Linux 挂载 dm-verity 根，六组设备都在翻译 DMA 域，四向量 MSI-X 可用 |
| tgpu-vec-add 0 至 5 | 六个客体进程并发启动。第 i 张卡的第 j 项必须为 3j+i+1，逐项比对 |
| tgpu-vec-add 0 managed | 首次使用三个数组时，触发三次可恢复缺页。完成后 32 项仍须正确 |
| tgpu-memory-test | 同地址不同 Context、非对齐跨页传输、D2D、权限撤销与整批预检 |
| FLR | 在 Linux sysfs 指定 flr，复位第一张卡后，重新在第一张和最后一张卡提交并回读 |
| make security | 见 [S1–S10 条件与覆盖范围](../part-02-security/06-security-tests.md) |
| make trace | 每卡独立生成带身份的设备阶段与 Cycle，导出时检查设备数、丢包和区间完整性 |
| make bench | 校验本地模型资产和六份分片。第 65 项参数故意错位，预检应拒绝整批且门铃数不变。随后单卡、六卡按同一输入生成，核对参考 token ID、算子数与门铃，分别报告首 token 延迟和后续吞吐 |

### 1.1 从启动日志核对运行环境

原测试运行在 QEMU 10.2.50 的 riscv64-softmmu 上，配置 4 个 hart、2 GiB 客体 RAM 和六张各有 4 GiB VRAM 的虚拟卡。软件版本为 Linux 6.18.0、U-Boot 2025.10、OpenSBI 1.7。

1. 先找 `GBI A verified` 和 `sha256,rsa3072:spl+ OK`，确认固件验签已经通过。
2. 再找 `S2 AVB verified`、`init verified vbmeta digest` 和 `Linux on verified NVMe root`，确认 Linux 已核对启动器传来的摘要并切换根文件系统。
3. NVMe 控制器位于 `0000:00:02.0`，`nvme0n1` 下有 15 个分区。六张卡的 BDF 为 `01:00.0` 至 `06:00.0`，该次启动位于 IOMMU 组 8～13。组号要以本机枚举为准。

### 1.2 对照功能和故障记录

- **设备**　67 个不同的 qtest 用例中，61 个覆盖 GPGPU，6 个覆盖 IOMMU。另在启用 Trace 时检查非法邮箱和容量为 1 时的丢弃计数。跨页 DMA 同时比对主存、显存和两条 IOMMU 故障记录。
- **计算与内存**　六个客体进程逐项核对 32 个整数。卡 0 首末项为 1、94，卡 5 为 6、99。Managed 记录三次成功缺页，结果仍为 1、94。隔离、权限、D2D 和空闲卡 FLR 后复用均通过。
- **签名**　[安全用例](../part-02-security/06-security-tests.md) 中，外层 GBI 正确但内层 FIT 损坏，SPL 仍拒绝启动。GPU 程序损坏时六张卡均拒绝初始化，恢复签名程序后向量加成功。
- **回退**　在同一张临时盘上，A 的 system 块连续七次未通过校验。第八次选择 B，六卡就绪后 B 写回成功，剩余 6 次。另一组实验损坏两份 S2，开发串口刷回正确镜像。确认成功以后再开机，次数保持不变。
- **Trace**　一次短采集有 201 条设备时间线记录、359 条周期事件、214 条 Linux 事件。7 次 Kernel 共发射 98 次。`dropped`、`errors`、`incomplete` 和 `cycle_dropped` 都是 0。中断到达时机可能改变事件数量。

## 2. 为什么专门让第 65 个算子出错

一个间接缓冲区最多装 64 条命令。把 65 个位置都填成合法算子，再把最后一个参数偏移改为 1。如果驱动查完一组就发一组，第一组会在发现错误之前被执行。

[`qwen.c`](../../tests/linux/qwen.c) · 第 173–194 行

```c
/* An invalid entry in the second IB must reject the entire list before
 * ringing the first doorbell. Use a private stream for the expected error. */
static int check_batch_rejection(struct stage *s)
{
    struct tgpu_fast_op ops[GPGPU_IB_MAX_COMMANDS + 1];
    struct tgpu_perf before, after;
    TgpuStream stream;

    for (unsigned i = 0; i < LENGTH(ops); i++)
        ops[i] = s->ops[0];
    ops[GPGPU_IB_MAX_COMMANDS].arg_offset = 1;
    TRY(tgpuGetPerf(s->ctx, &before));
    TRY(tgpuStreamCreate(s->ctx, &stream));
    int rc = tgpuLaunchFastBatchAsync(s->ctx, stream, s->mem, ops, LENGTH(ops));
    int status = tgpuStreamDestroy(s->ctx, stream);
    TRY(tgpuGetPerf(s->ctx, &after));
    if (rc || status != -EINVAL || after.doorbells != before.doorbells ||
        after.fast != before.fast)
        return -EIO;
    puts("QWEN_BATCH rejected malformed second IB before submission");
    return 0;
}
```

这个实验需要同时满足三个条件。`rc=0` 表示 Runtime 接收了异步工作。销毁测试流时得到 `-EINVAL`，说明驱动识别出错位参数。设备的 `doorbells` 和 `fast` 前后都没变，才说明前 64 项也没发出去。串口相应标志为 `QWEN_BATCH rejected malformed second IB before submission`。

## 3. 单卡和六卡用同一条输入比较

### 3.1 固定工作量

[客体程序](../../tests/linux/qwen.c) 使用“什么是人工智能？”加 ChatML 标记，共 12 个输入 token，单请求贪心生成 32 个 token。每卡 8 个 Host Fast 工作线程。预热一次后从位置 0 重新计算，正式执行 9395 个算子。

- **单卡**　每个位置发 4 个计算门铃和 1 个状态上传门铃。43 个位置另加 32 次回读，合计 `43 × 5 + 32 = 247`。
- **六卡**　每个位置发 6 个计算门铃、6 个状态上传门铃，另有 5 对跨卡下载和上传。合计 `43 × 22 + 32 = 978`。每张卡只算四层，但同一个请求仍要等上一张卡传来隐藏向量。

### 3.2 不同宿主和分块的历史记录

以下每行是对应配置的一次观测。首 token 包括预填充和首次回读，解码一栏只计算其后 31 次生成，最后一栏是两段合计。结果描述 QEMU Host Fast 的软件执行速度。

| 宿主 CPU | 提交及分块方式 | 卡数 | 首 token | 解码 token/s | 总耗时 |
| --- | --- | ---: | ---: | ---: | ---: |
| 本地 i9-13980HX | 逐算子 | 1 | 3.743 s | 6.54 | 8.487 s |
| 本地 i9-13980HX | 批量，默认 | 1 | 0.845 s | 11.30 | 3.589 s |
| 本地 i9-13980HX | 逐算子 | 6 | 4.277 s | 2.21 | 18.308 s |
| 本地 i9-13980HX | 批量，默认 | 6 | 0.930 s | 10.51 | 3.881 s |
| 远程 i9-14900KF | 逐算子 | 1 | 20.832 s | 0.96 | 53.202 s |
| 远程 i9-14900KF | 逐算子 | 6 | 3.011 s | 2.62 | 14.821 s |
| 远程 i9-14900KF | 批量，默认 | 1 | 0.623 s | 15.47 | 2.627 s |
| 远程 i9-14900KF | 批量，默认 | 6 | 0.694 s | 14.29 | 2.864 s |
| 远程 i9-14900KF | 批量，小分块 | 1 | 0.604 s | 15.91 | 2.552 s |
| 远程 i9-14900KF | 批量，小分块 | 6 | 0.788 s | 13.01 | 3.170 s |
| 远程 i9-14900KF | 最终可切换版本，默认 | 1 | 0.711 s | 14.07 | 2.915 s |

远程逐算子单卡那次首 token 用了 20.832 秒，异常原因没有单独确定，不宜拿它估算固定加速倍数。远程两次默认批量单卡的设备执行计数分别为 2.536 秒和 2.816 秒，客体总计时分别为 2.627 秒和 2.915 秒。按后一份记录，包含首 token 的输出速度为 `32 ÷ 2.915 ≈ 10.98` token/s。

### 3.3 和旧版的 16 token/s 比较时先核对输入

旧日志 `qwen-nihao-iommu-normal-full-78cd42-1.serial.log` 使用按图提交的 Host Fast 路径。下表以对应的原始输入 ID 重跑单卡，速度单位均为解码 token/s。

| 测例 | 输入 / 输出 token | 计时解码步数 | RVOS 历史记录 | Linux 批量默认 | Linux 批量小分块 |
| --- | ---: | ---: | ---: | ---: | ---: |
| `regression` 你好 | 20 / 8 | 7 | 16.465 | 12.17 | 16.06 |
| `challenge` 为什么天空是蓝色 | 29 / 42 | 41 | 16.023 | 15.33 | 14.07 |

短输入用小分块更快，长输入在这次记录中相反，所以仍保留原分块为默认设置。最终可切换版本还跑过六卡小分块的 `regression`，解码为 13.19 token/s。标准测例逐项比对早期 Linux 输出，另外两组逐项比对 RVOS 历史输出。三组贪心 ID 一致，尚未用独立模型核对每个位置的 logits。

## 4. 自己从一份日志复算吞吐

客体用 `CLOCK_MONOTONIC` 计时。时间包括 Linux 提交、同步、跨卡拷贝和回读，排除启动、装载权重、分词、预热和显示。

[`qwen.c`](../../tests/linux/qwen.c) · 第 196–202 行

```c
static uint64_t now_ns(void)
{
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t))
        exit(1);
    return (uint64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}
```

取另一份本地单卡日志。`prefill_ns` 与 `decode_ns` 是客体测出的两段时间。`exec_ns` 是设备累计值，与客体时间有重叠，不应再加一次。

```text
QWEN_PERF profile=standard submit=batch fast=9395 doorbells=247 exec_ns=4114840713
QWEN cards=1 input=12 generated=32 prefill_ns=1038157700 decode_ns=3187685600
```

这次首个输出用了 1.038 秒，后 31 个输出用了 3.188 秒。单看解码是 `31 ÷ 3.188 ≈ 9.72` token/s。把首个输出也算进去，则是 `32 ÷ (1.038 + 3.188) ≈ 7.57` token/s。下面的脚本从实际生成长度计算，遇到提前结束也能使用。

```bash
python3 - <<'PY'
from pathlib import Path
import re

for log in sorted(Path('build/linux-stack/bench/test-logs').glob('qwen-*-standard-batch*.log')):
    text = log.read_text(errors='replace')
    row = re.search(r'QWEN cards=(\d+) input=(\d+) generated=(\d+) prefill_ns=(\d+) decode_ns=(\d+)', text)
    if not row:
        print(log.name, '没有找到完整计时记录')
        continue
    cards, inputs, n, first, decode = map(int, row.groups())
    assert n > 1 and first > 0 and decode > 0
    print(log.name, f'首个输出 {first/1e9:.3f} s',
          f'解码 {(n-1)*1e9/decode:.2f} token/s',
          f'全程 {n*1e9/(first+decode):.2f} token/s')
PY
```

### 4.1 六卡更慢，时间究竟花在哪里

先读同一目录的两份 `standard` 批量日志。下面用同一组样本，逐步排除输入、算子数和传输量的差异。

```text
QWEN_PERF profile=standard submit=batch fast=9395 doorbells=247 exec_ns=4114840713
QWEN cards=1 input=12 generated=32 prefill_ns=1038157700 decode_ns=3187685600

QWEN_PERF profile=standard submit=batch fast=9395 doorbells=978 exec_ns=4086310059
QWEN cards=6 input=12 generated=32 prefill_ns=1202211700 decode_ns=3413695200
```

#### 4.1.1 先看两次计算的结果

在宿主机仓库根目录执行。这里选取上面的两份原始日志。新脚本如果给文件名增加了分块后缀，应同时选取同一种分块。

```bash
python3 - <<'PY'
from pathlib import Path
logs = Path("build/linux-stack/bench/test-logs")
def output(cards):
    file = logs / f"qwen-{cards}-standard-batch.log"
    lines = file.read_text(errors="replace").splitlines()
    row, = [s for s in lines if s.startswith("QWEN_IDS ")]
    return list(map(int, row.split()[1:]))
a, b = output(1), output(6)
for i, (x, y) in enumerate(zip(a, b)):
    if x != y:
        raise SystemExit(f"第 {i+1} 个输出开始不同，单卡 {x}，六卡 {y}")
assert len(a) == len(b) == 32, (len(a), len(b))
print(len(a), a[:3], a[-3:])
PY
```

这组记录输出 `32 [104455, 9909, 9286] [5373, 113272, 5373]`。上面的循环检查全部 32 个 ID。两次输出相同还可能来自同一个实现错误，因此正式验收还要用 `check.py` 对照参考 ID。若第一个差异出现在第二项，就沿第 27 章的 `pos=12` 查找，之后的输入已经发生改变。

#### 4.1.2 把多出来的 731 次门铃分开

- **状态上传**　原来每个位置上传 1 份，现在每张卡各 1 份，增加 `43 × 5 = 215` 次。
- **跨卡交接**　每个位置交接 5 次，每次一读一写，增加 `43 × 5 × 2 = 430` 次。对应的有效数据合计 `430 × 3584 = 1541120` 字节。
- **计算提交**　原来每个位置拆 4 组。分层后每卡一组，共 6 组，增加 `43 × 2 = 86` 次。
- **输出回读**　两次都只回读 32 个 ID。这一项没有增加。

加起来是 `215 + 430 + 86 = 731`，与 `978 − 247` 一致。若换成逐条提交或输入提前结束，必须重新计算这四项。

#### 4.1.3 计时器分别围住了哪段代码

[客体 bench()](../../tests/linux/qwen.c) 在预热后开始计时，首个输出多用了约 164.05 ms，后续解码多用了约 226.01 ms。[设备模型](../../qemu-10.2.50/hw/gpgpu/gpgpu.c) 则按设备累计命令执行时间。六卡相加的 `exec_ns` 反而比单卡少约 28.53 ms。

两份日志能证明同样的输出经历了更多次提交和交接。要确定有多少时间花在等待上一张卡，需要跟踪同一个位置，依次标出上一张卡计算完成、下载返回、下一张卡上传返回和开始计算的时刻。客体计时和宿主设备累计值覆盖的范围不同，直接相减得不到 DMA 耗时。

## 5. 现有记录还不能证明什么

- 空闲卡 FLR 不能证明在途任务能够按 Context 单独终止。还要检查错误 Fence、其他 Context 的结果、AER 回调顺序和 DMA 页面回收。
- 还需要覆盖跨 IOMMU 域拒绝、共享主存并发读写、映射与解除映射竞态、多卡共享 BO 和原子操作顺序。当前显式回迁实验也没有验证 CPU 缺页自动回迁。
- 启动实验还需覆盖升级写盘时断电、从备用记录恢复和新版本确认后提高版本下限。模拟调试锁无法验证物理熔丝和真实板级保护。
- 性能结果保留单次样本。比较优化时应按[同一组命令](29-sharding.md)固定输入和宿主环境，增加重复次数并报告波动。
