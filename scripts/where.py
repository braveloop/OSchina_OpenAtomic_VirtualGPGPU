#!/usr/bin/env python3
"""Search the README's source index, even before the first build."""
import argparse
import os
from pathlib import Path
import re

ROOT = Path(__file__).resolve().parents[1]


def entries():
    text = (ROOT / "README.md").read_text(encoding="utf-8")
    start, end = "<!-- source-index -->", "<!-- /source-index -->"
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


def main():
    parser = argparse.ArgumentParser(description="按模块、文件名或函数名查找工程源码")
    parser.add_argument("query", nargs="?", default=os.environ.get("TOPIC", ""))
    parser.add_argument("--check", action="store_true")
    args = parser.parse_args()
    rows = list(entries())
    if not rows:
        raise SystemExit("README 缺少源码入口")
    if args.check:
        for _, _, label, path in rows:
            if Path(path).suffix in (".c", ".S") and label.isidentifier():
                if not definition(path, label):
                    raise SystemExit(f"入口已移动，请检查 {path} 中的 {label}")
        print(f"已核对 {len(rows)} 个源码入口")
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
