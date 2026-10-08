#!/usr/bin/env python3
"""Build the MyST/Furo tutorial site with strict Sphinx checks."""

from pathlib import Path
import argparse
import hashlib
from datetime import datetime, timezone
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
SITE = ROOT / "build/book-site"
REDIRECT_HTML = (
    '<!doctype html><html lang="zh-CN"><head><meta charset="utf-8">'
    '<meta http-equiv="refresh" content="0; url=start.html">'
    '<title>RVOS GPGPU 项目文档</title></head><body>'
    '<a href="start.html">打开项目文档</a></body></html>\n'
)
LEGACY_REDIRECT_SHA256 = "512695e75d697b87dce7950f5b5eb938c0970f87dac16325db12bc73e37da02f"
OLD_ROOT_HTML = [
    "index.html",
    "00-环境准备与学习方法.html",
    "01-用户任务与系统调用.html",
    "02-PCI发现与命令提交.html",
    "03-RV32向量加法.html",
    "04-SIMT分歧与线程通信.html",
    "05-记分牌与延迟隐藏.html",
    "06-内存对象与地址空间.html",
    "07-GPU页表与映射事务.html",
    "08-Runtime与Driver上下文.html",
    "09-页锁定内存与DMA.html",
    "10-异步内存池.html",
    "11-Managed排他所有权.html",
    "12-缺页等待与恢复.html",
    "13-双引擎与流事件.html",
    "14-计算图与间接命令.html",
    "15-六设备通信与故障隔离.html",
    "16-Qwen推理与性能分析.html",
]
OLD_NESTED_HTML = [
    "part-06-copy-pool-engines/25-pitched-copies.html",
    "part-06-copy-pool-engines/26-device-to-device-copy.html",
    "part-06-copy-pool-engines/27-memory-pools.html",
    "part-06-copy-pool-engines/28-stream-ordered-free.html",
    "part-06-copy-pool-engines/29-copy-compute-engines.html",
    "part-07-dependencies-faults/30-cross-engine-dependencies.html",
    "part-07-dependencies-faults/31-managed-address-space.html",
    "part-07-dependencies-faults/32-managed-cpu-fault.html",
    "part-07-dependencies-faults/33-managed-gpu-fault.html",
    *(f"chapters/{number:02d}/{role}.html"
      for number in range(5)
      for role in ("implementation", "mechanism", "exercise")),
    *(f"chapters/{number:02d}/{role}.html"
      for number in range(5, 17)
      for role in ("mechanism", "exercise")),
    *(f"appendices/{name}.html" for name in
      ("source-map", "abi-boundaries", "test-evidence",
       "trace-reading", "vendor-comparison")),
    *(f"development/{name}.html" for name in
      ("build-site", "writing-guide")),
    *(f"units/{number:02d}-{name}.html" for number, name in (
      (0, "boot-contract"), (1, "pci-enumeration"), (2, "sv39-vram"),
      (3, "ring-dma-irq"), (4, "rv32-simt"), (5, "simt-control-flow"),
      (6, "cta-shared-barrier"), (7, "warp-scoreboard"),
      (8, "rv32-floating-point"))),
]


def retire_generated_pages():
    """Quarantine only known obsolete Sphinx HTML, never arbitrary site files."""
    existing = [SITE / name for name in OLD_ROOT_HTML + OLD_NESTED_HTML
                if (SITE / name).exists() or (SITE / name).is_symlink()]
    retired = []
    if not existing:
        return
    for page in existing:
        if any(parent.is_symlink() for parent in page.parents if
               parent != SITE and SITE in parent.parents):
            raise SystemExit(f"refusing symlinked site directory: {page}")
        if page.is_symlink() or not page.is_file():
            raise SystemExit(f"refusing to replace non-Sphinx site page: {page}")
        content = page.read_text()
        if (page.name == "index.html" and
                page.read_bytes() == REDIRECT_HTML.encode("utf-8")):
            continue
        if (page.name == "index.html" and
                hashlib.sha256(page.read_bytes()).hexdigest() ==
                LEGACY_REDIRECT_SHA256):
            retired.append(page)
            continue
        if "<!-- Generated with Sphinx " not in content:
            raise SystemExit(f"refusing to replace non-Sphinx site page: {page}")
        retired.append(page)
    if not retired:
        return
    quarantine = (ROOT / "build/book-site-quarantine" /
                  datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%SZ"))
    if quarantine.exists():
        raise SystemExit(f"site quarantine already exists: {quarantine}")
    quarantine.mkdir(parents=True)
    for page in retired:
        target = quarantine / page.relative_to(SITE)
        target.parent.mkdir(parents=True, exist_ok=True)
        page.rename(target)


def write_root_redirect():
    redirect = SITE / "index.html"
    if redirect.is_symlink():
        raise SystemExit(f"refusing root symlink: {redirect}")
    if redirect.exists():
        if (not redirect.is_file() or
                redirect.read_bytes() != REDIRECT_HTML.encode("utf-8")):
            raise SystemExit(f"unexpected root page after build: {redirect}")
        return
    with redirect.open("x", encoding="utf-8") as output:
        output.write(REDIRECT_HTML)


parser = argparse.ArgumentParser()
parser.add_argument("--serve", action="store_true")
args = parser.parse_args()
retire_generated_pages()
venv = ROOT / "build/book-venv"
if not (venv / "bin/python").is_file():
    subprocess.run([sys.executable, "-m", "venv", str(venv)], check=True)
python = venv / "bin/python"
subprocess.run([str(python), "-m", "pip", "install", "-r",
                str(ROOT / "website/requirements.txt")], check=True)
subprocess.run([str(python), "-m", "sphinx", "-E", "-a", "-W", "--keep-going",
                "-b", "html", "-c", str(ROOT / "website"),
                str(ROOT / "manuscripts"), str(SITE)],
               check=True)
write_root_redirect()
subprocess.run([str(python), str(ROOT / "website/check_site.py")],
               check=True)
if args.serve:
    import os
    os.chdir(SITE)
    server = ThreadingHTTPServer(("127.0.0.1", 8000), SimpleHTTPRequestHandler)
    print("BOOK SITE SERVE http://127.0.0.1:8000/", flush=True)
    server.serve_forever()
