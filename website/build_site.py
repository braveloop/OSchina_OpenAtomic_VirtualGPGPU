"""Build the single-source Linux guide, optionally serving it on loopback."""
import argparse
from functools import partial
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

from check_site import SITE, check_site, redirects
from check_sources import BOOK, ROOT, check

HERE = Path(__file__).resolve().parent
BUILD = ROOT / "build"


def sphinx_python():
    venv = BUILD / "book-venv"
    python = venv / "bin/python"
    if not python.is_file():
        subprocess.run([sys.executable, "-m", "venv", venv], check=True)
    requirements = HERE / "requirements.txt"
    # A second build should work offline with the pinned versions installed.
    installed = json.loads(subprocess.check_output(
        [python, "-m", "pip", "list", "--format=json", "--disable-pip-version-check"]
    ))
    versions = {p["name"].lower(): p["version"] for p in installed}
    pins = (line.strip().split("==") for line in requirements.read_text().splitlines()
            if line.strip() and not line.startswith("#"))
    if any(versions.get(name.lower()) != version for name, version in pins):
        subprocess.run([python, "-m", "pip", "install", "-r", requirements], check=True)
    return python


def build():
    pages = check()
    BUILD.mkdir(exist_ok=True)
    python = sphinx_python()
    with tempfile.TemporaryDirectory(dir=BUILD, prefix="book-") as tmp:
        out = Path(tmp) / "html"
        subprocess.run([python, "-m", "sphinx", "-q", "-W", "--keep-going", "-b", "html",
                        "-c", HERE, "-d", Path(tmp) / "cache", BOOK, out], check=True)
        for alias, dest in redirects(pages):
            page = out / alias
            page.parent.mkdir(parents=True, exist_ok=True)
            url = os.path.relpath(out / dest, page.parent)
            with page.open("x", encoding="utf-8") as f:
                f.write('<!doctype html><html lang="zh-CN"><meta charset="utf-8">'
                        f'<meta http-equiv="refresh" content="0;url={url}">'
                        '<title>VirtualGPGPU</title>'
                        f'<a href="{url}">进入新版 Linux 教程</a></html>\n')
        check_site(out, pages)
        # Never publish a partially built site or remove an unrelated directory.
        if SITE.is_symlink() or (SITE.exists() and not (SITE / ".buildinfo").is_file()):
            raise SystemExit(f"请检查输出目录 {SITE}，无法确认它由 Sphinx 生成。")
        if SITE.exists():
            SITE.rename(Path(tmp) / "previous")
        try:
            out.rename(SITE)
        except OSError:
            if (Path(tmp) / "previous").exists() and not SITE.exists():
                (Path(tmp) / "previous").rename(SITE)
            raise
    print(f"阅读入口 {SITE / 'start.html'}", flush=True)
    return {"/" + str(old): "/" + str(new) for old, new in redirects(pages)}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--serve", action="store_true", help="构建后在本机预览")
    parser.add_argument("--port", type=int, default=8000)
    args = parser.parse_args()
    routes = build()
    if not args.serve:
        return

    class Reader(SimpleHTTPRequestHandler):
        def send_head(self):
            key = self.path.split("?", 1)[0]
            if key in routes:
                self.send_response(302)
                self.send_header("Location", routes[key])
                self.end_headers()
                return None
            return super().send_head()

    handler = partial(Reader, directory=str(SITE))
    with ThreadingHTTPServer(("127.0.0.1", args.port), handler) as server:
        print(f"浏览器打开 http://127.0.0.1:{server.server_port}/", flush=True)
        try:
            server.serve_forever()
        except KeyboardInterrupt:
            pass


if __name__ == "__main__":
    main()
