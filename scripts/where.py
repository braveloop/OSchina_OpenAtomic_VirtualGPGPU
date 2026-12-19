#!/usr/bin/env python3
"""Search the README's source index, even before the first build."""
import argparse
from itertools import groupby
import os
from pathlib import Path
import re

ROOT = Path(__file__).resolve().parents[1]


def entries(index="source-index"):
    text = (ROOT / "README.md").read_text(encoding="utf-8")
    start, end = f"<!-- {index} -->", f"<!-- /{index} -->"
    if text.count(start) != 1 or text.count(end) != 1:
        raise SystemExit("请检查 README.md 中的源码索引标记")
    for line in text.split(start)[1].split(end)[0].splitlines():
        if not line.startswith("| ") or "](" not in line:
            continue
        _, area, topic, links, _ = line.split("|")
        for label, path in re.findall(r"\[([^\]]+)\]\(([^)]+)\)", links):
            if not (ROOT / path).is_file():
                raise SystemExit(f"源码入口不存在 {path}")
            yield area.strip(), topic.strip(), label, path


def definition(path, symbol):
    """Locate ordinary function definitions or assembler labels in indexed files."""
    if not re.fullmatch(r"[A-Za-z_]\w*", symbol):
        return None
    source = ROOT / path
    if source.suffix in (".h", ".c"):
        pattern = rf"^[A-Za-z_][\w \t*]*\b({symbol})\s*\([^;{{}}]*\)\s*\{{"
    elif source.suffix == ".S":
        pattern = rf"^({symbol}):"
    elif source.suffix == ".py":
        pattern = rf"^def +({symbol})\("
    elif source.suffix == ".sh" or source.name == "init":
        pattern = rf"^({symbol})\(\)\s*[({{]"
    else:
        return None
    text = source.read_text(encoding="utf-8")
    match = re.search(pattern, text, re.MULTILINE | re.IGNORECASE)
    if match:
        return text.count("\n", 0, match.start(1)) + 1
    return None


# Only these two device files are exercises at function granularity. Keep
# boundaries symbolic so a student's edits above them don't move the task.
RANGES = {
    "gpgpu.c": [
        ("gpgpu_update_irq", "gpgpu_dma_start"),
        ("gpgpu_ring_write", "gpgpu_ring_write"),
        ("gpgpu_vram_read", "gpgpu_kernel_complete"),
        ("gpgpu_realize", "gpgpu_reset"),
    ],
    "gpgpu_core.c": [
        ("gpgpu_core_init_warp", "gpgpu_dispatch_validate"),
        ("worker_init_slot", "worker_complete_loads"),
        ("scheduler_queue_fault", "scheduler_queue_fault"),
        ("worker_run_scheduler", "worker_run_scheduler"),
        ("gpgpu_core_start_kernel", "gpgpu_core_start_kernel"),
        ("gpgpu_core_poll_kernel", "gpgpu_core_resolve_fault"),
    ],
}


def core_sections(source):
    lines = source.read_text(encoding="utf-8").splitlines()
    if source.name not in RANGES:
        yield 1, len(lines), "整文件"
        return
    prev = 0
    for first, last in RANGES[source.name]:
        start, stop = definition(source, first), definition(source, last)
        if not start or not stop or not prev < start <= stop:
            raise SystemExit(f"请核对 {source} 中的函数范围 {first} … {last}")
        # In these QEMU sources the closing brace of a function is at column 1.
        try:
            end = lines.index("}", stop) + 1
        except ValueError:
            raise SystemExit(f"未找到 {source} 中 {last} 的结束位置") from None
        yield start, end, first if first == last else f"{first} … {last}"
        prev = end


def show_core(query):
    key = query.strip().casefold().rstrip("/")
    # The two shortcuts select GPU implementations, excluding platform glue.
    module = {
        "linux": "linux-6.18/drivers/gpu/tgpu",
        "qemu": "qemu-10.2.50/hw/gpgpu",
    }.get(key)
    total = 0
    files = set()
    rows = entries("rewrite-index")
    for group, items in groupby(rows, key=lambda row: row[0]):
        subtotal = 0
        for _, _, _, path in items:
            source = Path(path)
            if source in files:
                raise SystemExit(f"重写清单重复列出 {path}")
            if module and not source.is_relative_to(module):
                continue
            for start, end, label in core_sections(ROOT / source):
                if key not in f"{group} {path} {label}".casefold():
                    continue
                if not subtotal:
                    print(f"\n{group}")
                count = end - start + 1
                print(f"  {count:4} 行  {source}:{start}-{end}  {label}")
                files.add(source)
                subtotal += count
        if subtotal:
            print(f"  小计 {subtotal} 行")
        total += subtotal
    if not total:
        raise SystemExit("未找到重写范围，请检查 README.md 重写清单和 TOPIC。")
    print(f"\n共 {len(files)} 个文件，{total} 行（含注释和空行）")


def main():
    parser = argparse.ArgumentParser(description="按模块、文件名或函数名查找工程源码")
    parser.add_argument("query", nargs="?", default=os.environ.get("TOPIC", ""))
    parser.add_argument("--check", action="store_true")
    parser.add_argument("--core", action="store_true", help="列出核心重写范围和当前行数")
    args = parser.parse_args()
    if args.core:
        return show_core(args.query)
    rows = list(entries())
    if not rows:
        raise SystemExit("README 缺少源码入口")
    if args.check:
        for _, _, label, path in rows:
            if Path(path).suffix in (".c", ".S") and label.isidentifier():
                if not definition(path, label):
                    raise SystemExit(f"入口已移动，请检查 {path} 中的 {label}")
        rewrite = list(entries("rewrite-index"))
        if not rewrite:
            raise SystemExit("README 缺少重写清单")
        print(f"已核对 {len(rows)} 个源码入口和 {len(rewrite)} 个重写文件")
        return
    key = args.query.strip().casefold()
    last = None
    for area, topic, label, path in rows:
        line = definition(path, key) if key else None
        if line:
            label = args.query.strip()
        elif key in " ".join((area, topic, label, path)).casefold():
            line = definition(path, label)
        else:
            continue
        if last != area:
            print(f"\n{area}")
            last = area
        location = f"{path}:{line}" if line else path
        print(f"  {location}  {label} · {topic}")
    if last is None:
        raise SystemExit("未匹配到入口。运行 make where 查看全部模块。")


if __name__ == "__main__":
    main()
