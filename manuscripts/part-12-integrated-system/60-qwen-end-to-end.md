# 第60章：Qwen端到端推理验证

配套程序：U59；运行时使用 `UNIT=59`。

[U58](59-reset-and-recovery.md) 验证 reset 后旧工作收口与新任务复用；U59 将私有双输入推理接到正式模型正确性门禁。H=8、vocab=8 的程序检查两种输入、八个私有 logits 与重开恢复；生产门禁对 pinned Qwen2-0.5B-Instruct 新建镜像并运行。私有累计程序与正式模型验证均成功，才发布 `TU RUN PASS unit=59`；当前累计标记数为 60，正式路径另有 `TU REAL MODEL PASS`。

```bash
make -C examples/tutorial build UNIT=59 PROFILE=development
make -C examples/tutorial run UNIT=59 PROFILE=reference DEVICES=1
make -C examples/tutorial run UNIT=59 PROFILE=reference DEVICES=6
```

正式 token 比较覆盖回归八项和挑战四十二项完整序列；hidden/KV 位比较覆盖回归的 27 个位置、24 层。每次从本地 pinned 资产开始并创建新证据目录，以当次源码和构建身份匹配日志。门禁固定 `diagnostic=1`，其中 `QWEN PERF SNAPSHOT` 标记阶段而非正常吞吐；独立测量见 [U60：正式 Qwen 性能运行](61-integrated-system-workload.md#正式-qwen-性能运行)。

## 一、私有双输入合同

### 1. 私有会话入口

`examples/tutorial/tests/user/u59.c` 第 1–30 行：

```c
#include "transformer.h"
#include "transformer_layout.h"
#include "transformer_oracle_generated.h"

#define U59_POISON 0xdeadbeefU

extern const unsigned char tu_user_gpu_transformer_bundle_start[];
extern const unsigned char tu_user_gpu_transformer_bundle_end[];

static TuTransformer session;
static TuU32 arena[TU_TRANSFORMER_ARENA / 4U];
static TuU32 logits[8];

static int close_session(void)
{
    return !session.context || tu_transformer_close(&session) == TU_UAPI_OK;
}

static int seed(TuU32 card)
{
    TuU32 bytes = (TuU32)(tu_user_gpu_transformer_bundle_end -
                           tu_user_gpu_transformer_bundle_start);
    if (tu_transformer_open(&session, card,
                            tu_user_gpu_transformer_bundle_start,
                            bytes) != TU_UAPI_OK)
        return -1;
    for (TuU32 i = 0; i < TU_TRANSFORMER_ARENA / 4U; ++i)
        arena[i] = U59_POISON;
    if (tu_transformer_copy(&session, 0U, arena, TU_TRANSFORMER_ARENA,
                            TU_BO_COPY_H2D) != TU_UAPI_OK ||
```

私有会话从 `seed` 打开 Context，并把本次卡号交给 Transformer 初始化。每次会话都重新拥有资源，失败后必须关闭才能检验下一次打开是否干净。这个边界防止上一轮 KV 或句柄污染双输入比较。

### 2. 样本权重与浮点判定

`examples/tutorial/tests/user/u59.c` 第 31–60 行：

```c
        tu_transformer_copy(&session, TU_T_LAYER_BASE,
                            (void *)tu_t_weights[0],
                            sizeof(tu_t_weights[0]), TU_BO_COPY_H2D) !=
                            TU_UAPI_OK ||
        tu_transformer_copy(&session, TU_T_GAMMA1,
                            (void *)tu_t_gamma, sizeof(tu_t_gamma),
                            TU_BO_COPY_H2D) != TU_UAPI_OK ||
        tu_transformer_copy(&session, TU_T_GAMMA2,
                            (void *)tu_t_gamma, sizeof(tu_t_gamma),
                            TU_BO_COPY_H2D) != TU_UAPI_OK ||
        tu_transformer_copy(&session, TU_T_ROPE,
                            (void *)tu_t_rope, sizeof(tu_t_rope),
                            TU_BO_COPY_H2D) != TU_UAPI_OK ||
        tu_transformer_copy(&session, TU_T_EMBED,
                            (void *)tu_t_embedding, sizeof(tu_t_embedding),
                            TU_BO_COPY_H2D) != TU_UAPI_OK ||
        tu_transformer_copy(&session, TU_T_HEAD,
                            (void *)tu_t_head, sizeof(tu_t_head),
                            TU_BO_COPY_H2D) != TU_UAPI_OK)
        return -1;
    return 0;
}

static int near_fp(TuU32 actual, TuU32 expected)
{
    TuU32 a, b;
    if ((actual & 0x7f800000U) == 0x7f800000U)
        return 0;
    a = actual & 0x80000000U ? ~actual : actual ^ 0x80000000U;
    b = expected & 0x80000000U ? ~expected : expected ^ 0x80000000U;
```

这里复制的是私有八维权重，不读取生产模型资产。`near_fp` 先排除非有限值，再以有界 ULP 距离比较位模式。固定数组让运行结果可复现，同时避免把近似浮点误差当作精确位一致。

### 3. 两个预填充位置

`examples/tutorial/tests/user/u59.c` 第 61–90 行：

```c
    return a >= b ? a - b <= 8192U : b - a <= 8192U;
}

static int run_input(TuU32 card, TuU32 input)
{
    TuU32 token = U59_POISON;
    int result = -1;

    if (seed(card))
        goto done;
    for (TuU32 position = 0; position < 2U; ++position)
        if (tu_transformer_embed(&session,
                                  tu_t_prompts[input][position]) !=
                                  TU_UAPI_OK ||
            tu_transformer_layer(&session, 0U, position) != TU_UAPI_OK ||
            tu_transformer_step(&session, position) != TU_UAPI_OK)
            goto done;
    for (TuU32 generated = 0; generated < 2U; ++generated) {
        if (tu_transformer_head(&session) != TU_UAPI_OK ||
            tu_transformer_copy(&session, TU_T_LOGITS, logits, 32U,
                                TU_BO_COPY_D2H) != TU_UAPI_OK ||
            tu_transformer_copy(&session, TU_T_TOKEN, &token, 4U,
                                TU_BO_COPY_D2H) != TU_UAPI_OK ||
            token != tu_t_generated[input][generated])
            goto done;
        for (TuU32 index = 0; index < 8U; ++index)
            if (!near_fp(logits[index],
                         tu_t_generated_logits[input][generated][index]))
                goto done;
        if (generated == 0U &&
```

两个提示各自从位置零开始预填充，输入 token 依次经过 embedding、层计算和 step。下一位置只能读取本会话已写入的 KV；另一提示的状态必须通过重新打开会话隔离。任一步失败都会终止该输入的后续比较。

### 4. 生成与重开

`examples/tutorial/tests/user/u59.c` 第 91–122 行：

```c
            (tu_transformer_embed(&session, token) != TU_UAPI_OK ||
             tu_transformer_layer(&session, 0U, session.position) !=
                 TU_UAPI_OK ||
             tu_transformer_step(&session, session.position) != TU_UAPI_OK))
            goto done;
    }
    if (token != 7U || session.position != 3U)
        goto done;
    result = 0;
done:
    if (!close_session())
        result = -1;
    return result;
}

int main(int slot)
{
    TuDeviceQuery query = {0};
    (void)slot;
    query.header.version = TU_UAPI_VERSION;
    query.header.size = sizeof(query);
    if (tu_gpu_request(TU_UAPI_DEVICE_QUERY, &query,
                       sizeof(query)) != TU_UAPI_OK ||
        (query.count != 1U && query.count != 6U) ||
        tu_user_yield() != TU_UAPI_OK)
        return 1;
    for (TuU32 card = 0; card < query.count; ++card)
        if (run_input(card, 0U) || run_input(card, 1U) ||
            run_input(card, 0U))
            return 2;
    return 0;
}
```

生成阶段逐步比较 token，并检查八个私有 logits 的数值。随后重新打开输入零的会话，要求它给出与首次相同的结果。这样同时覆盖生成顺序和资源关闭后的状态残留。

### 5. 生产源码指纹

`examples/tutorial/real_model_gate.py` 的早期正确性门禁摘录：

> **示意片段**：说明正式模型输入指纹覆盖重建与运行所依赖的源码。

```python
#!/usr/bin/env python3
"""Fresh production Qwen gate for the cumulative U59/U60 reference runs."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[2]
OUTPUT = ROOT / "build/tutorial-system/real-model"
EXPECTED = [108386, 6313, 104139, 111728, 103929, 101037, 11319, 151645]
SOURCE_DIRS = (ROOT / "rscvos/os", ROOT / "tgpgpuos/hw/gpgpu")
SOURCE_FILES = (ROOT / "rvosgpgpu.sh",
                ROOT / "scripts/run-rvosgpgpu.sh", ROOT / "scripts/build-rvosgpgpu.sh",
                ROOT / "scripts/compare-qwen-hidden.sh",
                ROOT / "scripts/prepare-qwen-assets.py",
                ROOT / "tgpgpuos/Makefile.rvosgpgpu", ROOT / "tgpgpuos/tests/qtest/gpgpu-test.c")


def source_fingerprint():
    paths = list(SOURCE_FILES)
    for directory in SOURCE_DIRS:
        paths.extend(path for path in directory.rglob("*") if path.is_file()
                     and path.suffix in {".c", ".h", ".S", ".s", ".py", ".sh"}
```

生产指纹逐文件吸收 OS、设备、实际执行的 qtest 和构建配方。任一输入变化都会改变证据身份，后续门禁因此重新构建并保存新日志。单元号标识章节，源码完整性由输入指纹校验。

### 6. 唯一证据目录

以下继续展示早期指纹函数的其余部分：

> **示意片段**：说明每次正式模型运行新建证据目录并保存资产、二进制与日志身份。

```python
                     and "build" not in path.relative_to(directory).parts)
    digest = hashlib.sha256()
    for path in sorted(paths):
        digest.update(str(path.relative_to(ROOT)).encode() + b"\0")
        digest.update(hashlib.sha256(path.read_bytes()).digest())
    return digest.hexdigest(), len(paths)


def sha256(path):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def invoke(command, log, env=None):
    with log.open("w", encoding="utf-8") as output:
        result = subprocess.run(command, cwd=ROOT, env=env,
                                stdout=output, stderr=subprocess.STDOUT)
    if result.returncode:
        tail = log.read_text(errors="replace").splitlines()[-24:]
        raise RuntimeError(f"{command[0]} exited {result.returncode}: " +
                           " | ".join(tail))


def tokens(serial, prefix, suffix, count):
    values = re.findall(rf"^{re.escape(prefix)} .* id=(\d+) {suffix}$",
                        serial, re.MULTILINE)
    if len(values) != count:
```

每次门禁创建独立证据目录，再把命令输出写入其中。运行异常时保留日志并显示尾部，便于定位首个失败。只有真实命令成功后，后续步骤才读取这些文件生成元数据。

## 二、生产 Qwen 独立门禁

### 7. 运行环境和时间

以下展示早期正式运行及 token 采集路径：

> **示意片段**：说明正式模型运行固定诊断开关与超时口径。

```python
        raise RuntimeError(f"{prefix}: expected {count}, observed {len(values)}")
    return [int(value) for value in values]


def run_case(card_count, run_id, directory, trace):
    label = f"{run_id}-d{card_count}"
    environment = os.environ.copy()
    environment.update(RVOSGPGPU_DEVICE_COUNT=str(card_count),
                       RVOSGPGPU_QWEN_DIAGNOSTIC="1",
                       RVOSGPGPU_RUN_LABEL=label,
                       RVOSGPGPU_TRACE=str(trace),
                       RVOSGPGPU_CYCLE_TRACE="0")
    log = directory / f"production-{card_count}.log"
    started = time.time_ns()
    invoke([str(ROOT / "rvosgpgpu.sh"), "run"], log, environment)
    serial_path = ROOT / "logs" / f"qwen-nihao-{label}.serial.log"
    if not serial_path.is_file() or serial_path.stat().st_mtime_ns < started:
        raise RuntimeError("production serial missing or predates this run")
    serial = serial_path.read_bytes().replace(b"\0", b"").replace(
        b"\r", b"").decode("utf-8", errors="replace")
    regression = tokens(serial, "QWEN CHAT TOKEN", "PASS", 8)
    challenge = tokens(serial, "QWEN CHALLENGE TOKEN", "GENERATED", 42)
    chat_start = re.findall(
        r"^QWEN CHAT START .* prompt=(\d+) generate=(\d+)$",
        serial, re.MULTILINE)
    challenge_start = re.findall(
        r"^QWEN CHALLENGE START .* prompt=(\d+) max_new=(\d+) "
        r"oracle=none$", serial, re.MULTILINE)
    chat_prefill = len(re.findall(r"^QWEN PREFILL pos=", serial,
                                  re.MULTILINE))
```

生产 runner 显式接收卡数、诊断开关、运行标签和 Trace 模式。门禁记下启动时刻，只接受晚于这次启动的串口文件。这样同名路径里的旧输出不能混入当前比较。

### 8. 完整 token 序列

以下继续展示早期 token 数量和 Trace 检查：

> **示意片段**：说明回归和挑战的完整 token 序列、长度和 EOS 检查。

```python
    challenge_prefill = len(re.findall(r"^QWEN CHALLENGE PREFILL pos=",
                                       serial, re.MULTILINE))
    steps = len(re.findall(r"^QWEN STEP pos=", serial, re.MULTILINE))
    unexpected = re.findall(r"^(?:.*(?: FAIL|ERROR:)|panic:).*$", serial,
                            re.MULTILINE)
    if regression != EXPECTED or challenge[-1] != 151645 or \
            chat_start != [("20", "8")] or \
            challenge_start != [("29", "48")] or \
            (chat_prefill, challenge_prefill, steps) != (20, 29, 97) or \
            unexpected or \
            f"RVOSGPGPU_RUN_PASS devices={card_count} " not in log.read_text():
        raise RuntimeError("production runner or token contract failed")
    trace_evidence = None
    if trace:
        paths = re.findall(r"^GPU_TRACE_PATH=(.+)$", log.read_text(),
                           re.MULTILINE)
        if len(paths) != 1:
            raise RuntimeError("formal trace exporter did not return one path")
        trace_path = Path(paths[0])
        if (not trace_path.is_file() or
                trace_path.stat().st_mtime_ns < started):
            raise RuntimeError("formal trace export missing")
        capture = json.loads(trace_path.read_text())["metadata"]["gpgpu_capture"]
        if (capture["devices"] != list(range(card_count)) or
                capture["dropped"] or capture["errors"] or
                capture["incomplete"] or capture["cycle_dropped"] or
                capture["cycle_records"] or
                not capture["records"] or
                not capture["rv32_copy_overlap_count"] or
                not capture["host_fast_copy_overlap_count"]):
```

解析器保留回归八项和挑战四十二项的完整 token 序列。门禁逐项检查长度与值，缺失或额外 token 都会失败。只看 EOS 或摘要无法发现中间位置漂移。

### 9. 诊断固件和跨拓扑

以下展示早期证据字段的收集方式：

> **示意片段**：说明诊断固件采集回归 hidden/KV 位并对照单卡与六卡。

```python
            raise RuntimeError("formal trace integrity or overlap failed")
        trace_evidence = {"path": str(trace_path),
                          "sha256": sha256(trace_path),
                          "capture": capture}
    return {"devices": card_count, "run_label": label,
            "serial": str(serial_path), "serial_sha256": sha256(serial_path),
            "runner_log": str(log), "runner_sha256": sha256(log),
            "regression_tokens": regression, "challenge_tokens": challenge,
            "prompt_tokens": {"regression": 20, "challenge": 29},
            "prefill_records": {"regression": chat_prefill,
                                "challenge": challenge_prefill},
            "generated_tokens": {"regression": len(regression),
                                 "challenge": len(challenge)},
            "gpu_step_records": steps,
            "unexpected_error_lines": unexpected,
            "worker_config": {"fast_threads": 8, "warp_workers": 8,
                              "resident_warps_per_sm": 8,
                              "global_mem_latency_cycles": 32},
            "memory_lines": re.findall(r"^RVOSGPGPU_MEMORY .*$",
                                       log.read_text(), re.MULTILINE),
            "perf_lines": re.findall(r"^QWEN PERF .*$", serial, re.MULTILINE),
            "graph_lines": re.findall(r"^QWEN GRAPH .*$", serial, re.MULTILINE),
            "stage_lines": re.findall(r"^QWEN STAGE READY .*$", serial,
                                      re.MULTILINE),
            "trace": trace_evidence}


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--unit", choices=["57", "58"], required=True)
```

正式固件在构建时启用 `diagnostic=1`，运行时也带同一模式。六卡结果与本次新跑的单卡逐项比较 token，并核对回归 hidden/KV 诊断位。这组门禁验收诊断正确性；正常吞吐由 [U60](61-integrated-system-workload.md#正式-qwen-性能运行) 的 `diagnostic=0` 新构建测量。

### 10. 真实标记的边界

以下展示早期门禁主入口；当前版本还区分 correctness 与 performance 模式：

> **示意片段**：说明生产 PASS、门禁 PASS 与累计 TU RUN PASS 的发布条件。

```python
    parser.add_argument("--devices", type=int, choices=[1, 6], required=True)
    parser.add_argument("--trace", type=int, choices=[0, 1], required=True)
    parser.add_argument("--tutorial-source", required=True)
    args = parser.parse_args()
    fingerprint, source_count = source_fingerprint()
    OUTPUT.mkdir(parents=True, exist_ok=True)
    directory = Path(tempfile.mkdtemp(prefix=f"u{args.unit}-{fingerprint[:12]}-",
                                      dir=OUTPUT))
    metadata = {"unit": args.unit, "requested_devices": args.devices,
                "tutorial_source": args.tutorial_source,
                "production_source_sha256": fingerprint,
                "production_source_files": source_count,
                "asset_revision": "c540970f9e29518b1d8f06ab8b24cba66ad77b6d",
                "diagnostic": 1, "trace": args.trace,
                "scope": "exact tokens and hidden/KV bits",
                "full_logits_compared": False, "runs": []}
    invoke([sys.executable, str(ROOT / "scripts/prepare-qwen-assets.py"),
            "--check"], directory / "assets.log")
    metadata["asset_check_log_sha256"] = sha256(directory / "assets.log")
    build_environment = os.environ.copy()
    build_environment["RVOSGPGPU_QWEN_DIAGNOSTIC"] = "1"
    invoke([str(ROOT / "rvosgpgpu.sh"), "build"], directory / "build.log",
           build_environment)
```

元数据把 `full_logits_compared` 明确保持为 false。生产路径输出 token、回归 hidden/KV 诊断位以及最终文本；本章对这些字段逐项或逐位核对。完整词表 logits 若要比较，须另加导出与独立 oracle，当前 PASS 的验收范围维持上述字段。

### 11. 累计标记表

`examples/tutorial/run.py` 第 1–30 行：

```python
#!/usr/bin/env python3
"""Boot a source-built cumulative unit and require its fixed test markers."""

import argparse
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import time

from build import build, selected_unit, stage_table, trace_mode


def pending_range(table):
    pending = [item["id"] for item in table["units"]
               if item["status"] == "pending"]
    return f"{pending[0]}..{pending[-1]}" if pending else "none"


def cards_match(output, count):
    records = re.findall(
        r"^TU S01 CARD bdf=(\d+):(\d+)\.(\d+) bar2=(0x[0-9a-f]+) "
        r"size=(0x[0-9a-f]+)$", output, re.MULTILINE)
    expected = [("0", str(index + 1), "0",
                 f"0x{0x400000000 + index * 0x100000000:016x}",
                 "0x0000000100000000") for index in range(count)]
    return records == expected

```

外层按清单顺序核对从 U00 到当前单元的累计标记。少一项、顺序不符或前驱失败，都会阻止进入正式模型门禁。这样生产 PASS 不会掩盖私有程序链上的回归。

### 12. 开发配置

`examples/tutorial/run.py` 第 31–60 行：

> **示意片段**：12. 开发配置 的阶段性片段；省略或改写了当前源码分支，以本节相邻正文说明为边界。

```python

def run(stage_id, profile, device_count=None):
    if profile == "development" and int(stage_id) >= 57:
        raise SystemExit("U59/U60 development profile is build-only")
    firmware, qemu, work, stage = build(stage_id, profile)
    allowed = stage["device_counts"]
    if allowed == [0]:
        if device_count is not None:
            raise SystemExit("unit 00 has no GPU PCI device; omit DEVICES")
        count = 0
    else:
        count = allowed[-1] if device_count is None else device_count
        if count not in allowed:
            raise SystemExit("unit requires DEVICES=" +
                             " or ".join(map(str, allowed)))
    serial = work / f"stage.devices{count}.serial.log"
    serial.write_bytes(b"")
    cycle_directory = None
    environment = os.environ.copy()
    if stage_id == "45" and trace_mode(stage_id):
        cycle_directory = Path(tempfile.mkdtemp(
            prefix=f"cycle.devices{count}.", dir=work))
        environment["TU_CYCLE_DIR"] = str(cycle_directory)
    devices = []
    for ordinal in range(count):
        devices += ["-device", f"tu-device,addr={ordinal + 1}.0"]
    args = [str(qemu), "-M", "rscvos", "-m", "1G", "-smp", "1",
            "-bios", "none", "-drive",
            f"if=pflash,bus=0,unit=0,format=raw,file={firmware}",
            *devices, "-display", "none", "-serial", f"file:{serial}",
```

运行器对 U59/U60 的 development 配置明确报出 build-only。读者可以构建开发树，但此入口不会给它发布运行 PASS。reference 的正式模型结果只证明对照实现与其生产门禁。

### 13. 私有进程收口

`examples/tutorial/run.py` 第 61–90 行：

> **示意片段**：13. 私有进程收口 的阶段性片段；省略或改写了当前源码分支，以本节相邻正文说明为边界。

```python
            "-serial", "null", "-serial", "null", "-monitor", "none",
            "-parallel", "none"]
    print("+", " ".join(args), flush=True)
    process = subprocess.Popen(args, env=environment)
    deadline = time.monotonic() + (420 if int(stage_id) >= 56 else 120)
    output = ""
    try:
        while time.monotonic() < deadline:
            output = serial.read_bytes().replace(b"\0", b"").replace(
                b"\r", b"").decode("utf-8", errors="replace")
            if re.search(r"^TU (?:STAGE FAIL stage=|UNIT FAIL unit=)|^panic:|^Stack overflow", output,
                         re.MULTILINE):
                raise RuntimeError("unit kernel reported failure")
            found = re.findall(r"^TU (?:STAGE PASS stage|UNIT PASS unit)=\d{2}$",
                               output, re.MULTILINE)
            if found == stage["assertions"] and cards_match(output, count):
                if stage_id == "58":
                    marker = ("TU U60 TRACE ON version=1 scope=production-gate"
                              if trace_mode(stage_id) else
                              "TU U60 TRACE OFF version=1")
                    if marker not in output:
                        raise RuntimeError("U60 Trace mode marker missing")
                process.terminate()
                try:
                    process.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()
                if stage.get("real_model_gate"):
                    if stage["real_model_gate"] != "tokens-hidden-kv":
```

私有累计标记核对完成后，运行器先收口私有 QEMU，再调用生产门禁。这个顺序保证两个较重的系统实例不同时争用内存。若前一实例未成功退出，正式结果也不能替代它的失败。

## 三、指纹、诊断与日志

### 14. 最终 RUN PASS

`examples/tutorial/run.py` 第 91–120 行：

> **示意片段**：14. 最终 RUN PASS 的阶段性片段；省略或改写了当前源码分支，以本节相邻正文说明为边界。

```python
                        raise RuntimeError("unknown mandatory real-model gate")
                    subprocess.run([sys.executable,
                                    str(Path(__file__).parent /
                                        "real_model_gate.py"),
                                    "--unit", stage_id,
                                    "--devices", str(count),
                                    "--trace", str(trace_mode(stage_id)),
                                    "--tutorial-source", work.name],
                                   check=True)
                if stage_id == "44":
                    marker = ("TU U46 TRACE ON version=1 records-per-card=5"
                              if trace_mode(stage_id) else
                              "TU U46 TRACE OFF version=1")
                    if marker not in output:
                        raise RuntimeError("U46 Trace mode marker missing")
                    if trace_mode(stage_id):
                        subprocess.run([sys.executable,
                                        str(Path(__file__).parent /
                                            "trace_fixture.py"), str(serial),
                                        str(work / f"trace.devices{count}"),
                                        "--check-negative"], check=True)
                if stage_id == "45":
                    marker = ("TU U47 CYCLE ON version=2 cards="
                              if trace_mode(stage_id) else
                              "TU U47 CYCLE OFF version=2 cards=") + str(count)
                    if marker not in output or \
                            "TU U47 CHECK single-cta=1 lanes=32 numeric=1" \
                            not in output:
                        raise RuntimeError("U47 Cycle mode or numeric marker missing")
                    if cycle_directory:
```

外层 `RUN PASS` 只在正式门禁返回成功后发布。资产身份、完整 token、回归 hidden 或 KV 任一检查失败，都会使控制流停在 PASS 之前。最终标记因此代表私有累计程序与生产门禁两个独立条件同时成立。

### 15. 阶段继承

`examples/tutorial/build.py` 第 43–72 行：

> **示意片段**：15. 阶段继承 的阶段性片段；省略或改写了当前源码分支，以本节相邻正文说明为边界。

```python
    value = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            value.update(block)
    return value.hexdigest()


def stage_table():
    data = json.loads((HERE / "stages.json").read_text())
    if data.get("version") != 2 or len(data.get("units", [])) != 59:
        raise SystemExit("unit manifest must declare version 2 and 59 units")
    units = data["units"]
    for index, item in enumerate(units):
        if item.get("extends"):
            if index == 0 or item["extends"] != units[index - 1]["id"]:
                raise SystemExit("unit may extend only its immediate predecessor")
            previous = units[index - 1]
            inherited = copy.deepcopy(previous)
            for field in ("id", "slug", "title", "status", "document",
                          "device_level", "depends", "device_counts"):
                inherited[field] = item[field]
            for field in ("fixed_tests", "user_tests", "device_modules",
                          "device_headers", "gpu_tests", "gpu_fp_tests",
                          "development_modules", "provided_extra",
                          "user_modules", "shared_headers", "fixed_headers"):
                inherited[field] = [*inherited.get(field, []),
                                    *item.get("add_" + field, [])]
            inherited["user_gpu_blobs"].update(item.get("add_user_gpu_blobs", {}))
            if "real_model_gate" in item:
                inherited["real_model_gate"] = item["real_model_gate"]
```

U59 从 U58 的累计源继续构建，并新增自己的固定程序。继承保留此前五十七个标记的检查，不允许只跑最后一章。新增断言和前驱结果必须在同一次客体运行中按顺序出现。

### 16. 门禁源码入指纹

`examples/tutorial/build.py` 第 250–279 行：

> **示意片段**：16. 门禁源码入指纹 的阶段性片段；省略或改写了当前源码分支，以本节相邻正文说明为边界。

```python
            raise SystemExit("user GPU blob source directory is symlinked")
        for item in stage["user_gpu_blobs"]:
            path = HERE / item
            if path.is_symlink() or path.resolve().parent != HERE / "tests/user":
                raise SystemExit(f"user GPU blob owner escapes its source directory: {path}")
        for items in stage["user_gpu_blobs"].values():
            for item in items:
                path = HERE / item
                if path.is_symlink() or path.resolve().parent != HERE / "tests/gpu":
                    raise SystemExit(f"user GPU blob escapes its source directory: {path}")
    if stage.get("user_tests", []):
        sources += [HERE / item for item in USER_SUPPORT]
        sources += [HERE / item for item in stage["user_tests"]]
    sources += [HERE / profile / item for item in
                stage["device_modules"] + stage["device_headers"]]
    sources += [HERE / "support/tu_contract.h", OS / "os.ld",
                HERE / "stages.json", HERE / "build.py",
                HERE / "qemu_build.py"]
    if int(stage["id"]) >= 44:
        sources.append(HERE / "support/tu_trace.h")
    if stage.get("real_model_gate"):
        sources += [HERE / "real_model_gate.py", HERE / "run.py"]
    sources += [HERE / item for item in stage.get("shared_headers", [])]
    for path in sources:
        if not path.is_file():
            raise SystemExit(f"missing stage source: {path}")
    return sources


def qemu_files():
```

门禁脚本本身进入构建输入集合。规则改动会改变工作目录指纹，使旧的固件与日志不再匹配本轮。运行器由此能把源码、验收逻辑和证据目录对应起来。

### 17. 模式指纹

`examples/tutorial/build.py` 第 300–329 行：

> **示意片段**：17. 模式指纹 的阶段性片段；省略或改写了当前源码分支，以本节相邻正文说明为边界。

```python
    files = sorted(set(source_paths(stage, profile, table)) |
                   {RSCVOS / "boot/start.s", RSCVOS / "boot/boot.lds",
                    RSCVOS / "trusted_domain/startup.s",
                    RSCVOS / "trusted_domain/link.lds",
                    RSCVOS / "dts/rscvos_sbi.dts",
                    ROOT / "shared/gpgpu_abi.h",
                    ROOT / "shared/gpgpu_trace.h",
                    *qemu_files(), *source_tree_files(OS / "include"),
                    *source_tree_files(RSCVOS / "opensbi-1.2")})
    return {str(path.relative_to(ROOT)): digest(path) for path in files}


def trace_mode(stage_id):
    value = os.environ.get("TU_TRACE", "0")
    if value not in ("0", "1"):
        raise SystemExit("TU_TRACE must be 0 or 1")
    return int(value) if stage_id in ("44", "45", "58") else 0


def work_path(stage_id, profile, inputs):
    encoded = json.dumps({"inputs": inputs, "trace_mode": trace_mode(stage_id)},
                         sort_keys=True, separators=(",", ":"))
    fingerprint = hashlib.sha256(encoded.encode()).hexdigest()[:16]
    return OUTPUT / profile / stage_id / fingerprint, fingerprint


def boot_components(work):
    boot = work / "boot"
    low = boot / "lowlevel"
    trusted = boot / "trusted"
```

Trace 开关也参与 U60 的构建身份。ON 与 OFF 得到不同指纹，旧 OFF 日志不能填补 ON 的验收记录。该约束只区分证据模式，不把 Trace 行解释成 tok/s。

### 18. 正式设备配置

`scripts/run-rvosgpgpu.sh` 第 1–30 行：

```bash
#!/usr/bin/env bash
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
QEMU="$ROOT/tgpgpuos/build/qemu-system-riscv64"
FW=${RVOSGPGPU_FIRMWARE:-"$ROOT/rscvos/output/fw/fw.bin"}
RUN_LABEL=${RVOSGPGPU_RUN_LABEL:-}
SERIAL="$ROOT/logs/qwen-nihao${RUN_LABEL:+-$RUN_LABEL}.serial.log"
TRACE="$ROOT/logs/qwen-nihao.trace.log"
TOKENS="$ROOT/logs/qwen-nihao.tokens.txt"
CHALLENGE_TOKENS="$ROOT/logs/qwen-challenge.tokens.txt"
MODEL="$ROOT/model-assets/qwen2-0.5b-fp32.bin"
SINCOS="$ROOT/model-assets/sincos.bin"
TOKENIZER="$ROOT/model-assets/tokenizer"
EXPECTED='108386 6313 104139 111728 103929 101037 11319 151645'
PASS_MARKER='QWEN CHAT PASS tokens=108386,6313,104139,111728,103929,101037,11319,151645'
MIN_MEM_KIB=${RVOSGPGPU_MIN_MEM_KIB:-$((4 * 1024 * 1024))}
FAST_THREADS=8
WARP_WORKERS=8
RESIDENT_WARPS_PER_SM=8
GLOBAL_MEM_LATENCY_CYCLES=32
TRACE_INTERRUPTS=${RVOSGPGPU_TRACE_INTERRUPTS:-0}
GPU_TRACE=${RVOSGPGPU_TRACE:-0}
CYCLE_TRACE=${RVOSGPGPU_CYCLE_TRACE:-0}
DEVICE_COUNT=${RVOSGPGPU_DEVICE_COUNT:-6}
QWEN_DIAGNOSTIC=${RVOSGPGPU_QWEN_DIAGNOSTIC:-0}

if ! [[ "$DEVICE_COUNT" =~ ^[1-6]$ ]]; then
    echo 'ERROR: RVOSGPGPU_DEVICE_COUNT must be in 1..6' >&2
    exit 1
fi
```

正式 runner 固定 Host Fast 线程、软件 Warp Worker 与驻留参数，并随日志保存这些生产模型执行配置。私有八维程序验证自己的数值路径；正式配置下的性能由 [U60 performance 入口](61-integrated-system-workload.md#正式-qwen-性能运行) 独立采样。

### 19. 回归八 token

`scripts/run-rvosgpgpu.sh` 第 100–126 行：

```bash
deadline=$((SECONDS + ${QWEN_TIMEOUT_SECONDS:-420}))
marker=
while kill -0 "$qemu_pid" 2>/dev/null; do
    marker=$(serial_text |
        grep -E 'QWEN CHAT PASS|panic:|QWEN CHAT MISMATCH|QWEN USER FAIL' | tail -n 1 || true)
    if [ -n "$marker" ]; then
        break
    fi
    if [ "$SECONDS" -ge "$deadline" ]; then
        echo 'ERROR: timed out waiting for Qwen chat result' >&2
        exit 1
    fi
    sleep 1
done
printf 'QWEN_MARKER=%s\n' "$marker"
test "$marker" = "$PASS_MARKER"
! grep -aq 'panic:' "$SERIAL"
! grep -aq 'Stack overflow' "$SERIAL"
serial_text | grep -Eq '^GPU DMA RECYCLE PASS order=5 zeroed=1$'
if [ "$TRACE_INTERRUPTS" = 1 ]; then
    ! grep -Eq 'desc=[a-z_]*(page|access)_fault' "$TRACE"
fi
grep -aq '^QWEN CHAT START execution=user ' "$SERIAL"
serial_text | grep '^QWEN CHAT TOKEN ' |
    sed -E 's/.* id=([0-9]+) PASS/\1/' |
    tr '\n' ' ' | sed 's/ $/\n/' > "$TOKENS"
test "$(cat "$TOKENS")" = "$EXPECTED"
```

回归输入的八个输出 ID 与 pinned 参考序列逐项匹配，任一 ID 不同即使解码文本相近也使门禁失败。此处核对生成顺序、长度和 EOS；诊断 hidden/KV 的比较范围由后面的元数据单独记录。

## 四、固定资产和正式运行

### 20. 挑战四十二 token

`scripts/run-rvosgpgpu.sh` 第 128–156 行：

```bash
challenge_deadline=$((SECONDS + ${QWEN_CHALLENGE_TIMEOUT_SECONDS:-360}))
challenge_marker=
until [ -n "$challenge_marker" ]; do
    challenge_marker=$(serial_text |
        grep -E '^QWEN CHALLENGE GENERATED oracle=none count=42 eos=1 tokens=([0-9]+,){41}151645$' |
        tail -n 1 || true)
    if grep -aq '^QWEN USER FAIL ' "$SERIAL"; then
        echo 'ERROR: Qwen user task failed during challenge' >&2
        exit 1
    fi
    if ! kill -0 "$qemu_pid" 2>/dev/null; then
        echo 'ERROR: QEMU exited before the no-oracle Qwen challenge' >&2
        exit 1
    fi
    if [ "$SECONDS" -ge "$challenge_deadline" ]; then
        echo 'ERROR: timed out waiting for no-oracle Qwen challenge' >&2
        exit 1
    fi
    sleep 1
done
printf 'QWEN_CHALLENGE_MARKER=%s\n' "$challenge_marker"
[[ "$challenge_marker" =~ ^QWEN\ CHALLENGE\ GENERATED\ oracle=none\ count=42\ eos=1\ tokens=.*,151645$ ]]
serial_text | grep '^QWEN CHALLENGE TOKEN ' |
    sed -E 's/.* id=([0-9]+) GENERATED/\1/' |
    tr '\n' ' ' | sed 's/ $/\n/' > "$CHALLENGE_TOKENS"
test -s "$CHALLENGE_TOKENS"
test "$(wc -w < "$CHALLENGE_TOKENS")" -eq 42
test "$(awk '{print $NF}' "$CHALLENGE_TOKENS")" = 151645
test "$(tr ' ' ',' < "$CHALLENGE_TOKENS")" = "${challenge_marker#*tokens=}"
```

RVOS 通过串口分段发布较长的挑战结果，旧等待条件只要求非空前缀，曾在仅写出 11 个 ID 时提前继续。当前正则须先看到 42 个 ID 且末项为 EOS `151645`，才允许离开等待循环；任务失败、QEMU 退出和超时仍各自非零终止。随后原有校验继续逐项比较 42 条 token 记录与整行序列，六卡还须与本次单卡完整一致；此修正不更改模型答案或放宽验收。

### 21. 诊断与 Graph

`scripts/run-rvosgpgpu.sh` 第 180–209 行：

```bash
test "$(serial_text | grep -c '^QWEN STEP pos=')" -eq 97
if [ "$QWEN_DIAGNOSTIC" -eq 0 ]; then
    serial_text |
        grep -Eq '^QWEN PERF mode=regression .*decode_tps_milli=[1-9][0-9]* '
    serial_text |
        grep -Eq '^QWEN PERF mode=challenge .*decode_tps_milli=[1-9][0-9]* '
else
    "$ROOT/scripts/compare-qwen-hidden.sh" "$SERIAL" "$SERIAL"
    "$ROOT/scripts/compare-qwen-hidden.sh" --kv "$SERIAL" "$SERIAL"
fi
qwen_nodes=219
if [ "$QWEN_DIAGNOSTIC" -eq 1 ]; then
    qwen_nodes=243
fi
qwen_graph_marker="^QWEN USER PASS execution=user graph_count=$qwen_cards layers_per_graph=$((24 / qwen_cards)) nodes_per_token=$qwen_nodes control_graphs=0 queue_depth=64$"
serial_text | grep -Eq "$qwen_graph_marker"
if [ "$DEVICE_COUNT" -eq 6 ]; then
    stage_weights=(783136768 238598144 238598144 238598144 238598144 783140352)
    stage_nodes=(37 36 36 36 36 38)
    for ((card = 0; card < 6; card++)); do
        first=$((card * 4))
        last=$((first + 3))
        nodes=${stage_nodes[$card]}
        if [ "$QWEN_DIAGNOSTIC" -eq 1 ]; then
            nodes=$((nodes + 4))
        fi
        serial_text | grep -Eq "^QWEN STAGE READY card=$card layers=$first-$last weights_bytes=${stage_weights[$card]} kv_bytes=262144/262144 nodes=$nodes graph_exec=1$"
    done
    serial_text | grep -Eq '^TGPU RUNTIME TRANSPORT PASS active-preserved=1 bounds-context=1 complete-reused=1$'
    serial_text | grep -Eq '^QWEN TRANSPORT steps_bytes=1738628 operations=582 hidden_dma_per_token=10 token_dma_per_token=2$'
```

诊断构建为每个 token 增加观测节点，Graph 节点数随之改变。runner 根据模式检查节点断言，普通固件混入诊断运行会直接失败。因此诊断门禁与正常性能行必须分别构建和解释。

### 22. 正式收口

`scripts/run-rvosgpgpu.sh` 第 330–359 行：

```bash
    grep -Eq '^GPU SCHED WAIT PASS seq=[0-9a-f]+ blocks=0*[1-9a-f][0-9a-f]* wakes=0*[1-9a-f][0-9a-f]* switches=0*[1-9a-f][0-9a-f]*$'
serial_text |
    grep -Eq '^PLIC GPU IRQ PASS ordinal=0 irq=15 context=1 '
serial_text |
    grep -Eq '^GPU PLIC IRQ PASS .*error=0+ .*spurious=0+$'
serial_text |
    grep -Eq '^GPU RAS PASS .*old_generation=1 new_generation=2 old_fence=-4 '
printf 'RVOS_OUTPUT_IDS=%s\n' "$(cat "$TOKENS")"
if [ ! -x "$ROOT/.venv-tokenizer/bin/python" ] || [ ! -d "$TOKENIZER" ]; then
    echo 'ERROR: local tokenizer unavailable; refusing to print hard-coded text' >&2
    exit 1
fi
"$ROOT/.venv-tokenizer/bin/python" - "$TOKENS" "$CHALLENGE_TOKENS" "$TOKENIZER" <<'PY'
import sys
from pathlib import Path
from transformers import AutoTokenizer
ids = [int(value) for value in Path(sys.argv[1]).read_text().split()]
challenge_ids = [int(value) for value in Path(sys.argv[2]).read_text().split()]
tokenizer = AutoTokenizer.from_pretrained(sys.argv[3], local_files_only=True)
print("RVOS_OUTPUT_TEXT=" + tokenizer.decode(ids, skip_special_tokens=True))
print("RVOS_CHALLENGE_TEXT=" +
      tokenizer.decode(challenge_ids, skip_special_tokens=True))
PY
printf 'RVOSGPGPU_KMD_PASS plic=claim-ack-complete ras=hang-reset-generation perf=gated-mlp-counters scheduler=multiwaiter-irq-wake gpuva=interval-tree vm_bind=atomic-range-invalidate umd=context-memory-stream-event spurious=0\n'
printf 'RVOSGPGPU_RUN_PASS devices=%s qtest=17/17 kmd=11/11 gpuva_random=100000 vm_bind=5/5 qwen_tokens=8 challenge=generated faults=0\n' \
    "$DEVICE_COUNT"
if [ "$GPU_TRACE" = 1 ]; then
    kill -TERM "$qemu_pid"
    wait "$qemu_pid"
    trap - EXIT
```

正式运行使用本地 pinned tokenizer 与已校验模型文件。模型结束后，KMD 和完整系统的后续检查仍要通过，才可发布总成功标记。某个 token 序列正确不能覆盖清理或设备状态错误。

### 23. hidden 比较

`scripts/compare-qwen-hidden.sh` 第 1–28 行：

```bash
#!/usr/bin/env bash
set -euo pipefail

kind=HIDDEN
values_per_layer=896
if [ "${1:-}" = --kv ]; then
    kind=KV
    values_per_layer=256
    shift
fi
if [ "$#" -ne 2 ]; then
    printf 'Usage: %s [--kv] single-card.serial.log six-card.serial.log\n' "${0##*/}" >&2
    exit 2
fi

python3 - "$kind" "$values_per_layer" "$1" "$2" <<'PY'
import re
import sys
from pathlib import Path

kind, count_text, first, second = sys.argv[1:]
expected = int(count_text)
pattern = re.compile(rf"^QWEN {kind} pos=([0-9]+) layer=([0-9]+) bits=([0-9a-f,]+)$")
hex_word = re.compile(r"^[0-9a-f]{8}$")


def read(path):
    observed = []
```

hidden 比较器从本轮新串口解析诊断行，覆盖回归的 27 个位置与 24 层。先做单卡自比较可检查记录数量与格式，再将六卡位模式与单卡对齐。挑战输入没有这组 hidden 逐位比较。

### 24. KV 比较

`scripts/compare-qwen-hidden.sh` 第 29–56 行：

```bash
    seen = set()
    with Path(path).open("rb") as stream:
        for raw in stream:
            line = raw.replace(b"\0", b"").replace(b"\r", b"").decode(
                "ascii", errors="replace").rstrip("\n")
            if not line.startswith(f"QWEN {kind} "):
                continue
            match = pattern.fullmatch(line)
            if match is None:
                raise ValueError(f"malformed {kind} line in {path}")
            position, layer = map(int, match.group(1, 2))
            key = (position, layer)
            if not (0 <= position < 27 and 0 <= layer < 24) or key in seen:
                raise ValueError(f"duplicate or out-of-range {kind} key {key}")
            seen.add(key)
            words = match.group(3).split(",")
            if len(words) != expected or any(
                    hex_word.fullmatch(word) is None or
                    int(word, 16) & 0x7f800000 == 0x7f800000
                    for word in words):
                raise ValueError(f"invalid {kind} values at {key}")
            observed.append((key, match.group(3)))
    if len(observed) != 27 * 24 or len(seen) != 27 * 24:
        raise ValueError(f"incomplete {kind} lattice in {path}: {len(observed)}")
    return observed


try:
```

KV 模式独立解析回归期间的 K/V 字段，同样限定为 27 个位置和 24 层。缺少一层、一位置或字段都应视为失败，不能因两边同时缺项就报告一致。逐位结果只针对已输出的诊断数据。

### 25. 资产身份

`scripts/prepare-qwen-assets.py` 第 1–30 行：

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
```

资产文件由固定 revision 和 SHA256 共同定位。门禁逐个核对资产的实际字节；任一文件与记录的 SHA256 不匹配时，在启动模型前失败。

### 26. 离线检查

`scripts/prepare-qwen-assets.py` 第 50–78 行：

```python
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
```

`--check` 只读取本地资产并按 `SHA256SUMS` 验证。正式门禁不下载模型，也不修改现有文件。这样每次结果都对应同一批已安装字节。

## 五、证据解释与外部参照

2026-10-08 源码输入指纹 `85a43aebd909f39f` 的 U59 reference 单卡与六卡分别通过 58 个累计标记及正式模型门禁。服务器执行日志为 `build/tutorial-system/u57-reference-dev1-markerfix-final.log` 与 `build/tutorial-system/u57-reference-dev6-markerfix-final.log`。六卡门禁在同轮重新运行单卡与六卡，比较完整 token 序列和回归位置的 hidden/KV 位。

证据 JSON 记录源码与资产身份、诊断开关、卡数、日志哈希和完整 token 序列。六卡两个输入的 token 与同轮新鲜单卡一致；hidden/KV 位比较覆盖回归 27 个位置 × 24 层，单卡自比较验证记录格式。诊断门禁据此发布正确性结果；正常 tok/s 由 [U60 的 performance 入口](61-integrated-system-workload.md#正式-qwen-性能运行) 用 Trace OFF、`diagnostic=0` 单独测量。

[Qwen2 pinned config](https://huggingface.co/Qwen/Qwen2-0.5B-Instruct/blob/c540970f9e29518b1d8f06ab8b24cba66ad77b6d/config.json) 提供正式模型形状，八维私有样本承担独立故障定位。[Level Zero queues](https://oneapi-src.github.io/level-zero-spec/level-zero/latest/core/api/apis/command_queue.html) 提供队列与 Fence 语义参照；[Perfetto clock synchronization](https://perfetto.dev/docs/concepts/clock-sync) 提醒跨时钟域时间需明确口径。本章以 token 与 hidden/KV 位比较验收正确性，[U60](61-integrated-system-workload.md) 继续用两个 Task 的混合负载验收隔离、取消和 Trace。
