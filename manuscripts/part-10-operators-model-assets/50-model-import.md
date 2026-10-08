# U50：模型资产的严格导入与固定 GPU 消费

[U49](49-gated-mlp.md) 的权重直接来自固定 C 数组，U50 把外部资产解释和设备数值消费接起来。可重复路径使用构建时生成的微型 Safetensors 文件：解析 BF16 权重和 F32 bias、转置为 GEMV 布局、生成客体位型数组、上传 VRAM 并执行 U46 GEMV。解析器失败分支由离线测试覆盖，固定 GPU 探针消费验证后的字节；服务器 pinned Qwen2-0.5B-Instruct 资产另行进行 SHA 校验。

## 1. 资产契约与边界

微型资产中 `linear.weight` 的存储形状是 [2,3]、dtype 为 BF16，依次表示两行 `[1,2,3]` 和 `[4,5,6]`。`linear.bias` 是两个 F32 零。设备 GEMV 约定权重形状为 K×N，即三行两列，因此导入时显式转置为 `[1,4,2,5,3,6]`，每个 BF16 原始字左移 16 位成为 FP32 位型。输入 `[1,1,1]` 经 GEMV 后必须得到 `[6,15]`；其后四个字保持 poison。这个小例子检验从文件头、数据区、变换到 GPU 读回的完整通路。

Safetensors 头部是八字节小端长度，后接 UTF-8 JSON，数据偏移相对数据区起点。解析器只接受 F32/BF16、秩一或秩二、正维度、非负整数偏移，且每个张量的数据范围必须恰好覆盖其声明字节数。所有张量范围排序后必须无重叠、无空洞、无未索引尾部。限制头部和张量大小后，才进行数据读取、转置和输出发布；这让截断与过大输入在分配前失败。

| 层次 | 输入 | 验证 | 输出 |
|---|---|---|---|
| 文件解析 | 小端长度、JSON、数据段 | 唯一键、类型、形状、偏移、总覆盖 | 张量表与数据起点 |
| 张量转换 | 指定名称 | 存在、秩满足转置、完整读取 | FP32 原始字序列 |
| 发布 | FP32 字序列 | 临时文件写入与排他链接 | 不覆盖已有目标 |
| 固定 GPU | 生成头与三个向量 | DMA、GEMV、数值与尾部 | U50 CHECK |
| 真实资产 | pinned Qwen 文件 | 大小与 SHA256 | 独立 ASSETS PASS |

## 2. 解析器的逐层约束

### 严格解析 Safetensors

`examples/tutorial/model_import.py` 第 1 至 39 行的连续源码如下。

```python
#!/usr/bin/env python3
"""Strict, bounded Safetensors FP32/BF16 import for the private U50 fixture."""

import argparse
import json
import os
from pathlib import Path
import re
import struct
import tempfile

HEADER_LIMIT = 8 * 1024 * 1024
TENSOR_LIMIT = 256 * 1024 * 1024
NAME = re.compile(r"[A-Za-z0-9_.-]+\Z")


def unique_pairs(pairs):
    result = {}
    for key, value in pairs:
        if key in result:
            raise ValueError(f"duplicate JSON key: {key}")
        result[key] = value
    return result


def reject_constant(value):
    raise ValueError(f"non-JSON numeric constant: {value}")


def inspect(path):
    size = path.stat().st_size
    if size < 10:
        raise ValueError("truncated Safetensors prefix")
    with path.open("rb") as source:
        header_bytes = struct.unpack("<Q", source.read(8))[0]
        if header_bytes < 2 or header_bytes > HEADER_LIMIT or \
                header_bytes > size - 8:
            raise ValueError("invalid or truncated header length")
        raw = source.read(header_bytes)
```

导入器限定头部和单张量字节数，避免未受限分配。
unique_pairs 保存 JSON 键唯一性，重复键直接失败。
reject_constant 拒绝 JSON 标准之外的 NaN 与 Infinity。
inspect 先用文件尺寸约束八字节小端头长。
读头之前尚不触碰数据 payload。
过短文件或超限头长会在 JSON 解码前失败。

`examples/tutorial/model_import.py` 第 40 至 70 行的连续源码如下。

```python
    if not raw.startswith(b"{"):
        raise ValueError("header must begin with a JSON object")
    try:
        table = json.loads(raw.decode("utf-8"),
                           object_pairs_hook=unique_pairs,
                           parse_constant=reject_constant)
    except (UnicodeError, json.JSONDecodeError) as error:
        raise ValueError("invalid UTF-8 JSON header") from error
    if not isinstance(table, dict):
        raise ValueError("header must be an object")
    data_bytes = size - 8 - header_bytes
    spans = []
    for name, item in table.items():
        if name == "__metadata__":
            if not isinstance(item, dict) or any(
                    not isinstance(key, str) or not isinstance(value, str)
                    for key, value in item.items()):
                raise ValueError("invalid metadata")
            continue
        if not NAME.fullmatch(name) or not isinstance(item, dict) or \
                set(item) != {"dtype", "shape", "data_offsets"}:
            raise ValueError(f"invalid tensor entry: {name}")
        dtype, shape, offsets = (item[key] for key in
                                 ("dtype", "shape", "data_offsets"))
        if dtype not in ("F32", "BF16") or \
                not isinstance(shape, list) or len(shape) not in (1, 2) or \
                any(type(dim) is not int or dim <= 0 for dim in shape) or \
                not isinstance(offsets, list) or len(offsets) != 2 or \
                any(type(offset) is not int or offset < 0
                    for offset in offsets):
            raise ValueError(f"invalid dtype, shape or offsets: {name}")
```

头部字节必须以对象起始符开头并可解成 UTF-8 JSON。
顶层必须是字典，__metadata__ 只允许字符串映射。
张量名称受正则约束，字段必须恰好是 dtype、shape、data_offsets。
dtype 仅接受 F32 和 BF16，秩限于一或二。
type(dim) is int 排除 Python 布尔值混入维度。
非法字段在计算实际数据跨度前被拒绝。

`examples/tutorial/model_import.py` 第 71 至 92 行的连续源码如下。

```python
        elements = 1
        for dim in shape:
            elements *= dim
            if elements > TENSOR_LIMIT // 2:
                raise ValueError(f"tensor too large: {name}")
        required = elements * (4 if dtype == "F32" else 2)
        if required > TENSOR_LIMIT:
            raise ValueError(f"tensor too large: {name}")
        begin, end = offsets
        if end < begin or end - begin != required or end > data_bytes:
            raise ValueError(f"truncated or mis-sized tensor: {name}")
        spans.append((begin, end, name))
    if not spans:
        raise ValueError("no tensors")
    cursor = 0
    for begin, end, name in sorted(spans):
        if begin != cursor:
            raise ValueError(f"overlap or gap before tensor: {name}")
        cursor = end
    if cursor != data_bytes:
        raise ValueError("unindexed trailing data")
    return table, 8 + header_bytes
```

维度相乘时先用最小元素字节数限制元素量。
随后按 dtype 计算 required，并再次施加单张量上限。
每个偏移必须非负，长度要恰好等于 required，末端不能越过数据区。
spans 排序后要求每个 begin 等于前一个 end。
最终 cursor 必须到达文件尾，才算覆盖完整数据段。
[13,21] 先触发越界；空洞分支由数据区内、非连续 spans 的独立负例检查。

`examples/tutorial/model_import.py` 第 95 至 118 行的连续源码如下。

```python
def tensor_words(path, name, transpose=False):
    table, base = inspect(path)
    if name not in table or name == "__metadata__":
        raise ValueError(f"missing tensor: {name}")
    item = table[name]
    shape = item["shape"]
    if transpose and len(shape) != 2:
        raise ValueError("transpose requires a matrix")
    begin, end = item["data_offsets"]
    with path.open("rb") as source:
        source.seek(base + begin)
        raw = source.read(end - begin)
    if len(raw) != end - begin:
        raise ValueError("tensor truncated after validation")
    if item["dtype"] == "BF16":
        words = [value << 16 for (value,) in
                 struct.iter_unpack("<H", raw)]
    else:
        words = [value for (value,) in struct.iter_unpack("<I", raw)]
    if transpose:
        rows, cols = shape
        words = [words[row * cols + col]
                 for col in range(cols) for row in range(rows)]
    return words
```

tensor_words 先调用 inspect，再按指定名称寻找张量。
缺失名称或对向量请求转置都会失败。
它只读取该张量的已验证字节范围，并再次检查短读。
BF16 原始半字左移十六位形成 FP32 位型。
F32 则按小端四字原样读取。
二维转置按照原始 row*cols+col 重新排列字序。

`examples/tutorial/model_import.py` 第 121 至 165 行的连续源码如下。

```python
def publish_words(path, words):
    path.parent.mkdir(parents=True, exist_ok=True)
    payload = struct.pack("<" + "I" * len(words), *words)
    temporary = None
    try:
        with tempfile.NamedTemporaryFile(prefix=path.name + ".tmp.",
                                         dir=path.parent, delete=False) as out:
            temporary = Path(out.name)
            out.write(payload)
            out.flush()
            os.fsync(out.fileno())
        os.link(temporary, path)
    finally:
        if temporary is not None:
            temporary.unlink(missing_ok=True)


def fixture_bytes():
    tensors = {
        "linear.weight": {"dtype": "BF16", "shape": [2, 3],
                          "data_offsets": [0, 12]},
        "linear.bias": {"dtype": "F32", "shape": [2],
                        "data_offsets": [12, 20]},
    }
    raw = struct.pack("<6H2f", 0x3f80, 0x4000, 0x4040,
                      0x4080, 0x40a0, 0x40c0, 0.0, 0.0)
    header = json.dumps(tensors, separators=(",", ":")).encode("utf-8")
    return struct.pack("<Q", len(header)) + header + raw


def fixture_header(path):
    with tempfile.TemporaryDirectory(prefix="u50-fixture-") as work:
        fixture = Path(work) / "tiny.safetensors"
        fixture.write_bytes(fixture_bytes())
        weight = tensor_words(fixture, "linear.weight", transpose=True)
        bias = tensor_words(fixture, "linear.bias")
    if weight != [0x3f800000, 0x40800000,
                  0x40000000, 0x40a00000,
                  0x40400000, 0x40c00000] or bias != [0, 0]:
        raise ValueError("fixture conversion changed")
    lines = ["/* Generated by model_import.py from the offline U50 fixture. */",
             "static const u32 tu_u50_weight[6] = {"]
    lines += [f"    0x{value:08x}U," for value in weight]
    lines += ["};", "static const u32 tu_u50_bias[2] = {0U, 0U};", ""]
    path.write_text("\n".join(lines), encoding="utf-8")
```

publish_words 把整数位型打包为小端四字并写到同目录临时文件。
flush 与 fsync 成功后用排他硬链接发布目标。
目标已存在时 os.link 报错，finally 仍清理临时文件。
fixture_bytes 构造两行三列 BF16 权重和两个零偏置。
fixture_header 通过同一解析器生成客体头，并断言转置后的六个固定字。

`examples/tutorial/model_import.py` 第 168 至 190 行的连续源码如下。

```python
def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--input", type=Path)
    parser.add_argument("--output", type=Path)
    parser.add_argument("--name")
    parser.add_argument("--transpose", action="store_true")
    parser.add_argument("--fixture-header", type=Path)
    args = parser.parse_args()
    if args.fixture_header:
        if args.input or args.output or args.name or args.transpose:
            parser.error("fixture header mode takes no import options")
        fixture_header(args.fixture_header)
        print("TU MODEL FIXTURE PASS bf16=1 f32=1 transpose=1")
        return
    if not args.input or not args.output or not args.name:
        parser.error("--input, --output and --name are required")
    words = tensor_words(args.input, args.name, args.transpose)
    publish_words(args.output, words)
    print(f"TU MODEL IMPORT PASS tensor={args.name} words={len(words)}")


if __name__ == "__main__":
    main()
```

命令入口把 fixture-header 与普通导入设为互斥模式。
生成头模式禁止混入 input、output、name 或 transpose 参数。
普通模式要求三个必填字段，再调用 tensor_words 和 publish_words。
只有转换与发布都成功才打印 TU MODEL IMPORT PASS。
缺失参数由 argparse 拒绝，目标已存在由排他发布报错。
GPU 数值运行由后面的客体 GEMV 门禁单独验收。

## 3. 离线负例怎样证明拒绝路径

### 离线负例矩阵

`examples/tutorial/test_model_import.py` 的连续源码如下。

```python
#!/usr/bin/env python3
"""Offline negative matrix for the U50 Safetensors importer."""

import json
from pathlib import Path
import struct
import tempfile
import unittest

import model_import as importer


class ModelImportTests(unittest.TestCase):
    def setUp(self):
        self.work = tempfile.TemporaryDirectory(prefix="u50-model-test-")
        self.addCleanup(self.work.cleanup)
        self.path = Path(self.work.name) / "model.safetensors"
        self.path.write_bytes(importer.fixture_bytes())

    def rewrite(self, transform, payload=None):
        table, base = importer.inspect(self.path)
        data = self.path.read_bytes()[base:] if payload is None else payload
        transform(table)
        header = json.dumps(table, separators=(",", ":")).encode()
        self.path.write_bytes(struct.pack("<Q", len(header)) + header + data)

    def test_import_and_exclusive_publish(self):
        self.assertEqual(importer.tensor_words(
            self.path, "linear.weight", transpose=True),
            [0x3f800000, 0x40800000, 0x40000000,
             0x40a00000, 0x40400000, 0x40c00000])
        self.assertEqual(importer.tensor_words(self.path, "linear.bias"),
                         [0, 0])
        target = Path(self.work.name) / "weights.fp32"
        importer.publish_words(target, importer.tensor_words(
            self.path, "linear.weight", transpose=True))
        self.assertEqual(target.stat().st_size, 24)
        with self.assertRaises(FileExistsError):
            importer.publish_words(target, [0])
```

每个 unittest 在独立临时目录写入相同的微型 Safetensors。
rewrite 先读取有效文件，再修改头表并重算八字节头长。
正例检查转置权重和零偏置的精确位型。
发布后目标应为六个四字，第二次发布必须抛 FileExistsError。
测试结束清理临时目录，不保留生成资产。
正例证明读取、转置和排他发布的基本契约。

`examples/tutorial/test_model_import.py` 的连续源码如下。

```python
    def test_duplicate_key_and_name(self):
        raw = self.path.read_bytes()
        header_size = struct.unpack("<Q", raw[:8])[0]
        header = raw[8:8 + header_size].decode()
        duplicate = header.replace('"dtype":"BF16"',
                                   '"dtype":"BF16","dtype":"F32"', 1)
        self.path.write_bytes(struct.pack("<Q", len(duplicate)) +
                              duplicate.encode() + raw[8 + header_size:])
        with self.assertRaisesRegex(ValueError, "duplicate JSON key"):
            importer.inspect(self.path)
        name = '"linear.weight":'
        header = header.replace(name, name +
            '{"dtype":"BF16","shape":[2,3],"data_offsets":[0,12]},' +
            name, 1)
        self.path.write_bytes(struct.pack("<Q", len(header)) +
                              header.encode() + raw[8 + header_size:])
        with self.assertRaisesRegex(ValueError, "duplicate JSON key"):
            importer.inspect(self.path)

    def test_bad_dtype_shape_offsets_and_truncation(self):
        edits = [
            lambda t: t["linear.weight"].update(dtype="F16"),
            lambda t: t["linear.weight"].update(shape=[2, 0]),
            lambda t: t["linear.weight"].update(shape=[True, 3]),
            lambda t: t["linear.bias"].update(data_offsets=[8, 16]),
            lambda t: t["linear.bias"].update(data_offsets=[13, 21]),
            lambda t: t["linear.bias"].update(data_offsets=[12, 24]),
        ]
        pristine = self.path.read_bytes()
        for edit in edits:
            self.path.write_bytes(pristine)
            self.rewrite(edit)
            with self.subTest(edit=edit), self.assertRaises(ValueError):
                importer.inspect(self.path)
        self.path.write_bytes(pristine[:-1])
        with self.assertRaises(ValueError):
            importer.inspect(self.path)
        self.path.write_bytes(pristine[:13])
        with self.assertRaises(ValueError):
            importer.inspect(self.path)
```

第一组负例把同一对象里的 dtype 键写两次。
另一组把整个 linear.weight 名称写两次，二者都应触发 duplicate JSON key。
坏 dtype、零维度和布尔维度由字段检查拒绝。
错误偏移同时覆盖重叠、越界与长度不匹配的候选输入。
由于 [13,21] 的 end 可能先超过 data_bytes，它本身只证明拒绝，不能单独定位为 gap。
测试只断言 ValueError，没有把不同分支的命中顺序夸大成保证。

`examples/tutorial/test_model_import.py` 的连续源码如下。

```python
    def test_missing_tensor_and_wrong_transpose(self):
        with self.assertRaisesRegex(ValueError, "missing tensor"):
            importer.tensor_words(self.path, "linear.missing")
        with self.assertRaisesRegex(ValueError, "requires a matrix"):
            importer.tensor_words(self.path, "linear.bias", transpose=True)

    def test_metadata_and_trailing_bytes(self):
        self.rewrite(lambda t: t.update(__metadata__={"source": 12}))
        with self.assertRaisesRegex(ValueError, "metadata"):
            importer.inspect(self.path)
        self.path.write_bytes(importer.fixture_bytes() + b"\0")
        with self.assertRaisesRegex(ValueError, "trailing"):
            importer.inspect(self.path)


if __name__ == "__main__":
    unittest.main(verbosity=2)
```

截去 payload 尾字和截短文件头分别测试不完整文件。
请求不存在的 tensor 名称应得到明确的 missing tensor。
对 rank-1 bias 请求转置必须报 requires a matrix。
metadata 中非字符串值会在头表验证时失败。
文件末尾追加未索引字节应触发 trailing 检查。
这些都是离线解析器负例，不会启动 GPU 或下载真实权重。

## 4. 转换后的字节如何进入 GPU

### 从资产生成头到 GPU GEMV

`examples/tutorial/tests/units/u50.c` 的连续源码如下。

```c
#include "tu_test_support.h"
#include "u50_fixture_generated.h"

#define U50_CODE 0xb0000U
#define U50_ARGS 0xb1000U
#define U50_WEIGHT 0xb2000U
#define U50_INPUT 0xb3000U
#define U50_BIAS 0xb4000U
#define U50_OUTPUT 0xb5000U
#define U50_POISON 0xdeadbeefU

extern const u8 tu_gpu_gemv_fp32_start[], tu_gpu_gemv_fp32_end[];
static TuRing rings[TU_CARD_COUNT];
static u32 input[3U] = {0x3f800000U, 0x3f800000U, 0x3f800000U};
static u32 output[6U];

int tu_test_unit50(void)
{
    DmaBuffer page = {0};
    u32 args[7U] = {U50_WEIGHT, U50_INPUT, U50_BIAS,
                    U50_OUTPUT, 3U, 2U, 1U};
    u64 bytes = tu_gpu_gemv_fp32_end - tu_gpu_gemv_fp32_start;
    u32 count = 0;
    int result = -1;

    if (!bytes || bytes > TU_DMA_PAGE_BYTES || (bytes & 3U) ||
        tu_run_user_unit(50U) || dma_alloc_pages(0, &page))
        goto done;
```

固定探针包含构建生成的 u50_fixture_generated.h。
代码把矩阵、输入、bias、输出和参数放在不同 VRAM 窗口。
七字参数指定 K=3、N=2，并开启 bias 地址读取。
输入三个元素都为 FP32 的 1。
程序 blob 长度、用户任务和 DMA 页先经过入口门禁。
每张卡用自己的 ring 和 seqno，不借用上一卡的结果。

`examples/tutorial/tests/units/u50.c` 的连续源码如下。

```c
    for (u32 card = 0; card < tu_device_count; ++card) {
        TuRing *ring = &rings[card];
        u64 seqno;
        ring->card = &tu_devices[card];
        count = card + 1U;
        for (u32 i = 0; i < 6U; ++i)
            output[i] = U50_POISON;
        if (tu_ring_init(ring, ring->card, TU_RING_OFFSET,
                         TU_RING_ENTRIES) ||
            tu_dispatch_upload(ring, U50_CODE,
                               tu_gpu_gemv_fp32_start, (u32)bytes) ||
            tu_unit_copy(ring, &page, U50_ARGS, args,
                         sizeof(args), false) ||
            tu_unit_copy(ring, &page, U50_WEIGHT,
                         (void *)tu_u50_weight,
                         sizeof(tu_u50_weight), false) ||
            tu_unit_copy(ring, &page, U50_INPUT, input,
                         sizeof(input), false) ||
            tu_unit_copy(ring, &page, U50_BIAS,
                         (void *)tu_u50_bias,
                         sizeof(tu_u50_bias), false) ||
            tu_unit_copy(ring, &page, U50_OUTPUT, output,
                         sizeof(output), false) ||
            tu_dispatch_launch_geometry(ring, U50_CODE, U50_ARGS,
                                        1U, 32U, 0U, &seqno) ||
            tu_ring_wait(ring, seqno) ||
            tu_unit_copy(ring, &page, U50_OUTPUT, output,
                         sizeof(output), true))
            goto done;
        if (output[0] != 0x40c00000U ||
            output[1] != 0x41700000U)
            goto done;
        for (u32 i = 2U; i < 6U; ++i)
            if (output[i] != U50_POISON)
                goto done;
    }
```

输出六字先全部填 poison，随后上传 GEMV 程序。
参数、转置权重、输入、零 bias 和输出初值依次复制到设备。
一次 32-lane 派发只应让前两个 lane 写结果。
等待 seqno 后读回六字，数值位型分别对应 6 与 15。
其余四字必须仍为 poison。
任一 DMA、等待或断言失败都会跳到统一清理。

`examples/tutorial/tests/units/u50.c` 的连续源码如下。

```c
    tu_puts("TU U50 CHECK parser=offline fixture=bf16-transpose upload=1 gemv=1 guards=1\n");
    result = 0;
done:
    if (result) {
        tu_puts("TU U50 DIAG card="); tu_print_dec(count);
        tu_puts(" y0="); tu_print_hex(output[0]);
        tu_puts(" y1="); tu_print_hex(output[1]);
        tu_puts("\n");
    }
    return tu_unit_reset_all(rings, count, &page) ? -1 : result;
}
```

只有所有卡的结果都正确才打印 U50 CHECK。
标记中的 parser=offline 指构建期解析和离线测试，并非客体重跑 Python。
失败诊断输出卡序及前两个结果位型。
tu_unit_reset_all 统一清理已建立的 ring 与 DMA 页。
返回值仍反映先前的上传或数值错误。
这个微型矩阵验收资产字节路径；[U57](../part-12-integrated-system/57-qwen-end-to-end.md) 再用正式权重验收完整推理。

### 构建钩子与输入闭包

`examples/tutorial/build.py` 的连续源码如下。

> **示意片段**：说明 U50 构建器将 Safetensors fixture 与生成头纳入输入闭包。

```python
    kernel_includes = [f"-I{OS / 'include'}", f"-I{HERE / 'support'}"]
    if stage["id"] == "50":
        command(sys.executable, HERE / "test_model_import.py")
        command(sys.executable, HERE / "model_import.py",
                "--fixture-header", work / "u50_fixture_generated.h")
        kernel_includes.append(f"-I{work}")
    if stage.get("user_tests", []):
        kernel_includes.append(f"-I{HERE / profile / 'kernel'}")
    for index, source in enumerate(kernel_sources):
        target = objects / f"{index:03d}-{source.stem}.o"
        args = [CROSS + "gcc", *kernel_flags,
                *kernel_includes,
                "-c", source, "-o", target]
        command(*args)
        object_map.append({"source": str(source.relative_to(ROOT)),
                           "sha256": digest(source), "object": str(target),
                           "object_sha256": digest(target), "command": list(map(str, args))})
```

构建器只在 stage id 为 50 时运行 test_model_import.py。
测试通过后调用 model_import.py 的 fixture-header 模式。
生成头放在 work 目录，并被加入该阶段的 kernel include 路径。
u50.c 编译时才会消费这个临时头文件。
若负例测试或转换失败，编译不会继续把旧头当作新结果。
该钩子连接离线解析与固定客体，但不处理真实 Qwen 权重。

### 资产的最后消费者

`examples/tutorial/tests/gpu/gemv_fp32.S` 的连续源码如下。

```text
/* Row-major W[K,N], x[K], optional bias[N], y[N]. One lane owns a column. */
    .option norvc
    .option norelax
    .section .text
    .globl _start
_start:
    lw      a1, 0(a0)       /* W */
    lw      a2, 4(a0)       /* x */
    lw      a3, 8(a0)       /* bias */
    lw      a4, 12(a0)      /* y */
    lw      a5, 16(a0)      /* K */
    lw      a6, 20(a0)      /* N */
    lw      a7, 24(a0)      /* bias enabled */
    csrrs   t0, mhartid, x0
    srli    t1, t0, 13
    slli    t1, t1, 5
    andi    t2, t0, 31
    add     t1, t1, t2
    bgeu    t1, a6, .Ldone
    slli    t2, t1, 2
    add     a1, a1, t2
    add     a4, a4, t2
    slli    a6, a6, 2       /* bytes between consecutive W rows */
    fmv.w.x f1, x0
    beq     a7, x0, .Lloop
    add     a3, a3, t2
    flw     f1, 0(a3)
.Lloop:
    flw     f2, 0(a1)
    flw     f3, 0(a2)
    fmul.s  f4, f2, f3, rne
    fadd.s  f1, f1, f4, rne
    add     a1, a1, a6
    addi    a2, a2, 4
    addi    a5, a5, -1
    bne     a5, x0, .Lloop
    fsw     f1, 0(a4)
.Ldone:
    ebreak
```

GEMV 从参数区取 K=3、N=2 和 bias 开关。
每个有效 lane 拥有一个输出列，其他 lane 在访存前退出。
权重按 W[K,N] 行主序跨行读取。
转置后的六字序列正好让第一列求和为 6、第二列为 15。
两个零 bias 虽不改结果，却让可选地址通路被真实读取。
乘加发生在设备 SIMT FP 寄存器内，Python 没有预先写入 y。

## 5. 真实资产是另一条验证线

### 真实 pinned Qwen 资产核验

`scripts/prepare-qwen-assets.py` 的连续源码如下。

```python
#!/usr/bin/env python3
"""Prepare the pinned Qwen2-0.5B-Instruct assets with checked, atomic output."""

import argparse
import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
ASSETS = ROOT / "model-assets"
REVISION = "c540970f9e29518b1d8f06ab8b24cba66ad77b6d"
MODEL = "Qwen/Qwen2-0.5B-Instruct"
WEIGHTS_SHA = "b48c0aa5edfca38c413ace70357fb91f826d56b359dfec58c20f52c804e7a327"
SINCOS_SHA = "5d927716f64b35190df93ca10e3a70af89497b7f32f499e52b920242b8253462"
WEIGHTS_SIZE = 2520669696
SINCOS_SIZE = 524288
TOKENIZER = (
    "config.json", "generation_config.json", "merges.txt",
    "tokenizer.json", "tokenizer_config.json", "vocab.json",
)


def digest(path):
    h = hashlib.sha256()
    with path.open("rb") as source:
        for chunk in iter(lambda: source.read(8 * 1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def verified(path, size, sha):
    return path.is_file() and path.stat().st_size == size and digest(path) == sha


def publish(candidate, target, size, sha):
    if not verified(candidate, size, sha):
        raise RuntimeError(f"generated {target.name} differs from pinned SHA256SUMS")
    if target.exists():
        if not verified(target, size, sha):
            raise RuntimeError(f"existing {target} conflicts; move it aside manually")
        return
    os.replace(candidate, target)
```

资产脚本固定 Qwen revision、权重与 sincos 的尺寸和 SHA256。
digest 分块读取文件，避免把数 GB 内容一次载入内存。
verified 同时核对文件存在、大小和哈希。
publish 只接受与固定摘要相同的候选文件。
目标已有且冲突时明确报错，不覆盖已有文件。
这里的对象是实际模型资产，和 U50 微型 fixture 不共享输入。

`scripts/prepare-qwen-assets.py` 的连续源码如下。

```python
def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--snapshot", type=Path, help="offline pinned HF snapshot")
    parser.add_argument("--cache-dir", type=Path, help="HF download cache")
    parser.add_argument("--check", action="store_true", help="verify installed assets only")
    parser.add_argument("--verify-reproduction", action="store_true",
                        help="regenerate both assets and compare against installed files")
    args = parser.parse_args()

    weights = ASSETS / "qwen2-0.5b-fp32.bin"
    sincos = ASSETS / "sincos.bin"
    if args.check:
        subprocess.run(["sha256sum", "-c", "SHA256SUMS"], cwd=ASSETS,
                       check=True)
        print(f"QWEN_ASSETS_PASS revision={REVISION}")
        return

    snapshot = args.snapshot
    if snapshot is None:
        try:
            from huggingface_hub import snapshot_download
        except ImportError as error:
            raise RuntimeError("install huggingface_hub or pass --snapshot") from error
        snapshot = Path(snapshot_download(
            repo_id=MODEL, revision=REVISION,
            cache_dir=str(args.cache_dir) if args.cache_dir else None,
            allow_patterns=["*.safetensors", "*.json", "*.txt", "LICENSE"],
        ))
    if not snapshot.is_dir():
        raise RuntimeError(f"snapshot directory missing: {snapshot}")
    for name in TOKENIZER:
        upstream = snapshot / name
        checked_in = ASSETS / "tokenizer" / name
        if not upstream.is_file() or not checked_in.is_file() or \
                digest(upstream) != digest(checked_in):
            raise RuntimeError(f"pinned tokenizer conflict: {name}")
    if digest(snapshot / "LICENSE") != digest(ASSETS / "LICENSE.Qwen2-0.5B-Instruct"):
        raise RuntimeError("pinned model LICENSE conflicts with checked-in copy")
    if weights.exists() and not verified(weights, WEIGHTS_SIZE, WEIGHTS_SHA):
        raise RuntimeError(f"existing {weights} conflicts; move it aside manually")
    if sincos.exists() and not verified(sincos, SINCOS_SIZE, SINCOS_SHA):
        raise RuntimeError(f"existing {sincos} conflicts; move it aside manually")
```

--check 模式在本地 ASSETS 目录执行 SHA256SUMS 核验。
通过后打印 QWEN_ASSETS_PASS，随即返回。
非 check 模式可接受离线 snapshot，或下载固定 revision。
下载的文件模式只覆盖权重分片与必要元数据。
随后 tokenizer 文件逐个与仓库副本比哈希。
若 snapshot 或 tokenizer 冲突，后续权重生成不会开始。

`scripts/prepare-qwen-assets.py` 的连续源码如下。

```python
    with tempfile.TemporaryDirectory(prefix="qwen-assets-", dir=ASSETS) as work:
        stage = Path(work)
        if args.verify_reproduction or not weights.exists():
            parts = stage / "parts"
            subprocess.run([sys.executable,
                            str(ROOT / "linux-gpgpu-driver/tools/dump_weights.py"),
                            "--snapshot", str(snapshot), "--revision", REVISION,
                            "--out", str(parts)], check=True)
            candidate = stage / "qwen2-0.5b-fp32.bin"
            ordered = [parts / "embedding.bin"] + [
                parts / f"layer_{i:02d}.bin" for i in range(24)
            ] + [parts / "final_norm.bin", parts / "lm_head.bin"]
            with candidate.open("wb") as output:
                for part in ordered:
                    with part.open("rb") as source:
                        shutil.copyfileobj(source, output, 8 * 1024 * 1024)
            publish(candidate, weights, WEIGHTS_SIZE, WEIGHTS_SHA)
        if args.verify_reproduction or not sincos.exists():
            binary = stage / "generate-sincos"
            candidate = stage / "sincos.bin"
            subprocess.run(["cc", "-std=c11", "-O0", "-o", str(binary),
                            str(ROOT / "scripts/generate-qwen-sincos.c"),
                            "-lm"], check=True)
            subprocess.run([str(binary), str(candidate)], check=True)
            publish(candidate, sincos, SINCOS_SIZE, SINCOS_SHA)
    subprocess.run(["sha256sum", "-c", "SHA256SUMS"], cwd=ASSETS, check=True)
    if args.verify_reproduction:
        print(f"QWEN_ASSET_REPRODUCTION_PASS revision={REVISION} "
              "weights=2520669696 sincos=524288")
    print(f"QWEN_ASSETS_PASS revision={REVISION}")


if __name__ == "__main__":
    try:
        main()
    except (OSError, RuntimeError, subprocess.CalledProcessError) as error:
        print(f"QWEN_ASSETS_FAIL {error}", file=sys.stderr)
        sys.exit(1)
```

脚本先核对 LICENSE 与现有权重、sincos 的固定摘要。
缺失权重时按固定顺序合并 embedding、24 层、final norm 和 lm head。
缺失 sincos 时编译并运行本地生成程序。
两种候选都要经过 publish 的尺寸和摘要核对。
结束前再次执行 SHA256SUMS，异常由顶层转换为 QWEN_ASSETS_FAIL。
资产摘要检查给出文件身份，设备上传与完整推理由各自的运行门禁验证。

### 用户程序门禁

`examples/tutorial/tests/user/u50.c` 的连续源码如下。

```c
#include "operators.h"

int main(int slot)
{
    (void)slot;
    return tu_user_yield() == TU_UAPI_OK ? 0 : 1;
}
```

用户 ELF 只调用 tu_user_yield 并报告返回状态。
它让 U50 具有独立可调度的客体入口。
解析器位于 host 构建阶段，GPU 数值检查位于固定测试入口。
此 ELF 本身既不读取 Safetensors 也不运行 Qwen。
若调度失败，tu_run_user_unit 会阻止 GPU CHECK。
三者的责任边界可分别从构建日志、用户退出状态和设备读回检查。

## 6. 理解转置、发布与缺失张量

转置不是改写文件中的 shape 标签，而是按 GEMV 的 K×N 读序重新排列输出字。原始两行三列对应输出两条神经元的三个系数；GEMV 按每个输入 k 读取连续的 N 个输出列系数。若直接上传原始顺序，结果将不是 6 和 15，固定探针会立刻失败。BF16 转 FP32 在这里是位级精确扩展：将 16 位编码放进 FP32 高半字，低半字清零，不需客体浮点运算。

导入函数以名称查找张量，名称不存在就拒绝；它不会猜测权重文件中“最像”的张量。对 rank-1 bias 要求转置也拒绝，因为这种请求往往说明上游布局理解有误。输出先写同目录临时文件、flush 与 fsync，然后用排他硬链接发布；如果目标已存在，函数抛出 FileExistsError，并在 finally 清理临时文件。这个选择避免悄悄覆盖已有检查结果，但调用者仍需为自己的目录权限与磁盘空间负责。

`scripts/prepare-qwen-assets.py --check` 验证本地 pinned Qwen 文件的身份；U50 的设备数值探针消费单独构造的 2×3 BF16 fixture。官方 [Safetensors 规范](https://github.com/huggingface/safetensors/blob/main/README.md) 说明头部、相对偏移和无空洞约束，本章解析器接受 F32/BF16、秩一或秩二及声明范围完整覆盖的数据区。[Qwen2 pinned config](https://huggingface.co/Qwen/Qwen2-0.5B-Instruct/blob/c540970f9e29518b1d8f06ab8b24cba66ad77b6d/config.json) 与 [Transformers v4.40.1 源码](https://github.com/huggingface/transformers/blob/v4.40.1/src/transformers/models/qwen2/modeling_qwen2.py) 给出正式形状和命名；其完整推理由 U57 的正式门禁独立验证。

## 7. 复现与结果解释

在 WSL2 服务器运行 `python3 examples/tutorial/test_model_import.py` 可重复全部五个离线测试，再运行 `make -C examples/tutorial UNIT=50 PROFILE=reference DEVICES=1 run` 和 `DEVICES=6 run`。构建自动生成 fixture header；正常串口应包含 `TU U50 CHECK parser=offline fixture=bf16-transpose upload=1 gemv=1 guards=1`，累计期望 `markers=51`。若要单独核验服务器已有的真实资产，运行 `python3 scripts/prepare-qwen-assets.py --check` 并保留其 SHA 检查输出；缺失资产不影响离线 U50 日常测试。development 的本章验收范围为 build-only，运行结果须在 TODO 完成后另行取得。

U50 的微型资产验证了 BF16 解析、布局转置和设备 GEMV 消费，接续 U46–U49 的数值核。[U51](../part-11-transformer-generation/51-transformer-block.md) 已用确定性权重把这些核与 RoPE、KV Cache 连成私有单层，单独检查张量布局、容量和位置推进；完整生产模型则由后续 U57 的正式门禁验证。
