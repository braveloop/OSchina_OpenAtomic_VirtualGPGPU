"""Check the links a reader can follow, including Furo navigation and downloads."""
from html.parser import HTMLParser
from pathlib import Path
from urllib.parse import unquote, urlsplit
import json

from check_sources import BOOK, ROOT, check

SITE = ROOT / "build" / "book-site"


class Page(HTMLParser):
    def __init__(self, path):
        super().__init__()
        self.links = []
        self.ids = set()
        self.nav = {}
        self.feed(path.read_text(encoding="utf-8"))
        self.close()

    def handle_starttag(self, tag, attrs):
        attrs = dict(attrs)
        if "id" in attrs:
            self.ids.add(attrs["id"])
        if tag in {"a", "link", "script", "img"}:
            url = attrs.get("href") or attrs.get("src")
            if url:
                self.links.append(url)
                if tag == "link" and attrs.get("rel") in ("prev", "next"):
                    self.nav[attrs["rel"]] = url


def redirects(pages):
    destinations = [p.relative_to(BOOK).with_suffix(".html") for p in pages]
    old = json.loads(Path(__file__).with_name("chapter_redirects.json").read_text())
    old["index.html"] = 0
    for path, number in old.items():
        if (Path(path).is_absolute() or ".." in Path(path).parts or
                not path.endswith(".html") or not 0 <= number < len(destinations)):
            raise ValueError(f"无效的旧书签 {path}")
        yield Path(path), destinations[number]


def check_site(site, pages):
    site = site.resolve()
    files = [site / p.relative_to(BOOK).with_suffix(".html") for p in pages]
    script = (site / "searchindex.js").read_text(encoding="utf-8")
    index = json.loads(script.removeprefix("Search.setIndex(").removesuffix(")"))
    for term in ("命令环", "安全启动", "缺页", "iommu", "gpuvm", "qwen"):
        if term not in index["terms"] and term not in index["titleterms"]:
            raise ValueError(f"索引缺少搜索词 {term}")
    html = {path: Page(path) for path in [*files, site / "search.html"]}
    for i, path in enumerate(files):
        if path.relative_to(site).with_suffix("").as_posix() not in index["docnames"]:
            raise ValueError(f"搜索索引缺少 {path}")
        for rel, j in [("prev", i - 1), ("next", i + 1)]:
            if 0 <= j < len(files):
                link = html[path].nav.get(rel, "")
                if (path.parent / link).resolve() != files[j]:
                    raise ValueError(f"{path} 的 {rel} 导航错误 {link}")
    for old, new in redirects(pages):
        page = Page(site / old)
        if len(page.links) != 1 or (site / old.parent / page.links[0]).resolve() != site / new:
            raise ValueError(f"{old} 跳转错误")
    downloads = set()
    for path, page in html.items():
        for link in page.links:
            url = urlsplit(link)
            if url.scheme or url.netloc:
                continue
            dest = (path.parent / unquote(url.path)).resolve() if url.path else path
            if not dest.is_relative_to(site) or not dest.is_file():
                raise ValueError(f"{path.name} 链接无效 {link}")
            if dest in html and url.fragment and unquote(url.fragment) not in html[dest].ids:
                raise ValueError(f"{path.name} 锚点无效 {link}")
            if "_downloads" in dest.parts:
                downloads.add(dest)
    print(f"网页检查通过，共 {len(files)-1} 章，{len(downloads)} 个源码和附件下载，"
          f"{len(list(redirects(pages)))-1} 个旧书签。", flush=True)


if __name__ == "__main__":
    check_site(SITE, check())
