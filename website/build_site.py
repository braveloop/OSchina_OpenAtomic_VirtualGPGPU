#!/usr/bin/env python3
"""Build the MyST/Furo tutorial site with strict Sphinx checks."""

from pathlib import Path, PurePosixPath
import argparse
import hashlib
import json
import os
import stat
from datetime import datetime, timezone
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
import subprocess
import sys

from curriculum_routes import reviewed_redirects

ROOT = Path(__file__).resolve().parents[1]
SITE = ROOT / "build/book-site"
CATALOG = json.loads((ROOT / "examples/tutorial/stages.json").read_text())
MIGRATION = json.loads((ROOT / "examples/tutorial/curriculum_migration.json").read_text())
REDIRECT_CATALOG = json.loads((ROOT / "website/chapter_redirects.json").read_text())


reviewed_redirects(CATALOG["chapters"], MIGRATION, REDIRECT_CATALOG)

CHAPTER_REDIRECTS = {
    str(Path(item["old"]).with_suffix(".html")):
    str(Path(item["new"]).with_suffix(".html"))
    for item in REDIRECT_CATALOG["redirects"]
}


def require_real_directories(path):
    """Reject symlink/non-directory ancestors before touching site output."""
    if not path.is_absolute():
        raise SystemExit(f"site path is not absolute: {path}")
    cursor = Path(path.anchor)
    for component in path.parts[1:]:
        cursor /= component
        try:
            mode = os.lstat(cursor).st_mode
        except FileNotFoundError:
            continue
        if not stat.S_ISDIR(mode):
            raise SystemExit(f"refusing symlinked/non-directory site path: {cursor}")


def chapter_redirect(old, new):
    relative = Path(__import__("os").path.relpath(SITE / new, (SITE / old).parent))
    target = relative.as_posix()
    return ('<!doctype html><html lang="zh-CN"><head><meta charset="utf-8">'
            f'<meta http-equiv="refresh" content="0; url={target}">'
            '<title>章节地址已更新</title></head><body>'
            f'<a id="chapter-redirect" href="{target}">打开新章节</a>'
            '<script>location.replace(document.getElementById('
            '"chapter-redirect").href + location.hash)</script>'
            '</body></html>\n')
REDIRECT_HTML = (
    '<!doctype html><html lang="zh-CN"><head><meta charset="utf-8">'
    '<meta http-equiv="refresh" content="0; url=start.html">'
    '<title>OpenAtomic MultiVirtualGPGPU项目文档</title></head><body>'
    '<a href="start.html">打开项目文档</a></body></html>\n'
)
LEGACY_REDIRECT_SHA256 = {
    "512695e75d697b87dce7950f5b5eb938c0970f87dac16325db12bc73e37da02f",
    "abb8f4172199ed93710df128331e2dff7f33a2d03ef364822278ea1a02a889b7",
}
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
    "part-01-device-foundation/04-rv32-simt.html",
    "part-02-simt-execution/05-simt-control-flow.html",
    "part-02-simt-execution/06-cta-shared-barrier.html",
    "part-02-simt-execution/07-warp-scoreboard.html",
    "part-02-simt-execution/08-rv32-floating-point.html",
    "part-02-simt-execution/09-worker-dispatch.html",
    "part-03-user-address-objects/10-user-gpu-uapi.html",
    "part-03-user-address-objects/11-context-isolation.html",
    "part-03-user-address-objects/12-buffer-objects.html",
    "part-03-user-address-objects/13-gpuva-reservations.html",
    "part-03-user-address-objects/14-gpu-page-walker.html",
    "part-04-vm-context-management/15-context-tlb.html",
    "part-04-vm-context-management/16-vm-bind-transactions.html",
    "part-04-vm-context-management/17-async-vm-bind.html",
    "part-04-vm-context-management/18-driver-current-context.html",
    "part-04-vm-context-management/19-runtime-primary-context.html",
    "part-05-asynchronous-runtime/20-module-kernel-arguments.html",
    "part-05-asynchronous-runtime/21-streams.html",
    "part-05-asynchronous-runtime/22-events.html",
    "part-05-asynchronous-runtime/23-resource-lifetimes.html",
    "part-05-asynchronous-runtime/24-host-pinning.html",
    "part-06-copy-engines/25-pitched-copies.html",
    "part-06-copy-engines/26-device-to-device-copy.html",
    "part-06-copy-engines/27-copy-compute-engines.html",
    "part-06-copy-engines/28-cross-engine-dependencies.html",
    "part-07-memory-coherence/29-memory-pools.html",
    "part-07-memory-coherence/30-stream-ordered-free.html",
    "part-07-memory-coherence/31-managed-address-space.html",
    "part-07-memory-coherence/32-managed-cpu-fault.html",
    "part-07-memory-coherence/33-managed-gpu-fault.html",
    "part-07-memory-coherence/34-warp-fault-resume.html",
    "part-07-memory-coherence/35-managed-ownership-transfer.html",
    "part-08-graphs/36-graph-capture.html",
    "part-08-graphs/37-graph-instantiation.html",
    "part-08-graphs/38-graph-replay.html",
    "part-08-graphs/39-resident-indirect-buffers.html",
    "part-08-graphs/40-graph-update-lifetime.html",
    "part-09-multicard-observability/41-multi-device-contexts.html",
    "part-09-multicard-observability/42-host-staged-transport.html",
    "part-09-multicard-observability/43-multi-device-exchange.html",
    "part-09-multicard-observability/44-timeline-tracing.html",
    "part-09-multicard-observability/45-cycle-tracing.html",
    "part-10-operators-model-assets/46-gemv-kernel.html",
    "part-10-operators-model-assets/47-normalization-reduction.html",
    "part-10-operators-model-assets/48-attention-kv-cache.html",
    "part-10-operators-model-assets/49-gated-mlp.html",
    "part-10-operators-model-assets/50-model-import.html",
    "part-11-transformer-generation/51-transformer-block.html",
    "part-11-transformer-generation/52-autoregressive-generation.html",
    "part-11-transformer-generation/53-six-card-sharding.html",
    "part-11-transformer-generation/54-asynchronous-fast-operators.html",
    "part-12-integrated-system/55-fast-mapping-cache.html",
    "part-12-integrated-system/56-reset-and-recovery.html",
    "part-12-integrated-system/57-qwen-end-to-end.html",
    "part-12-integrated-system/58-integrated-system-workload.html",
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
    known = OLD_ROOT_HTML + OLD_NESTED_HTML + list(CHAPTER_REDIRECTS)
    for name in known:
        require_real_directories((SITE / name).parent)
    existing = [SITE / name for name in known
                if (SITE / name).exists() or (SITE / name).is_symlink()]
    existing = list(dict.fromkeys(existing))
    retired = []
    if not existing:
        return
    for page in existing:
        if page.is_symlink() or not page.is_file():
            raise SystemExit(f"refusing to replace non-Sphinx site page: {page}")
        content = page.read_text()
        if (page.name == "index.html" and
                page.read_bytes() == REDIRECT_HTML.encode("utf-8")):
            continue
        relative = page.relative_to(SITE).as_posix()
        if (relative in CHAPTER_REDIRECTS and page.read_bytes() ==
                chapter_redirect(relative, CHAPTER_REDIRECTS[relative]).encode("utf-8")):
            continue
        if relative in CHAPTER_REDIRECTS:
            old = PurePosixPath(relative)
            number, name = old.name.split("-", 1)
            previous_target = old.with_name(f"{int(number) + 1:02d}-{name}").as_posix()
            if page.read_bytes() == chapter_redirect(relative, previous_target).encode("utf-8"):
                retired.append(page)
                continue
        if (page.name == "index.html" and
                hashlib.sha256(page.read_bytes()).hexdigest() in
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
    require_real_directories(quarantine.parent)
    if quarantine.exists():
        raise SystemExit(f"site quarantine already exists: {quarantine}")
    quarantine.mkdir(parents=True)
    for page in retired:
        target = quarantine / page.relative_to(SITE)
        require_real_directories(target.parent)
        target.parent.mkdir(parents=True, exist_ok=True)
        page.rename(target)


def write_root_redirect():
    redirect = SITE / "index.html"
    require_real_directories(SITE)
    if redirect.is_symlink():
        raise SystemExit(f"refusing root symlink: {redirect}")
    if redirect.exists():
        if (not redirect.is_file() or
                redirect.read_bytes() != REDIRECT_HTML.encode("utf-8")):
            raise SystemExit(f"unexpected root page after build: {redirect}")
        return
    with redirect.open("x", encoding="utf-8") as output:
        output.write(REDIRECT_HTML)


def write_chapter_redirects():
    for old in CHAPTER_REDIRECTS:
        require_real_directories((SITE / old).parent)
    for old, new in CHAPTER_REDIRECTS.items():
        redirect = SITE / old
        expected = chapter_redirect(old, new).encode("utf-8")
        if redirect.is_symlink():
            raise SystemExit(f"refusing redirect symlink: {redirect}")
        if redirect.exists():
            if not redirect.is_file() or redirect.read_bytes() != expected:
                raise SystemExit(f"unexpected old chapter page: {redirect}")
            continue
        redirect.parent.mkdir(parents=True, exist_ok=True)
        with redirect.open("xb") as output:
            output.write(expected)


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
write_chapter_redirects()
subprocess.run([str(python), str(ROOT / "website/check_site.py")],
               check=True)
if args.serve:
    import os
    os.chdir(SITE)
    server = ThreadingHTTPServer(("127.0.0.1", 8000), SimpleHTTPRequestHandler)
    print("BOOK SITE SERVE http://127.0.0.1:8000/", flush=True)
    server.serve_forever()
