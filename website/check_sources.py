"""Validate the book's Git-readable contents page, links and source excerpts."""
from pathlib import Path
import re
from textwrap import dedent
from urllib.parse import unquote, urlsplit

ROOT = Path(__file__).resolve().parents[1]
BOOK = ROOT / "manuscripts"
CONTENTS = BOOK / "start.md"
UNIT = re.compile(r"^## (第.+单元 · .+)$", re.M)
ENTRY = re.compile(r"^- \[(第\d+章.+?)\]\(([^)]+\.md)\)$", re.M)
EXCERPT = re.compile(
    r"^\[`([^`]+)`\]\(([^)]+)\) · 第 (\d+)–(\d+) 行\n\n"
    r"```\w*\n(.*?)\n```$", re.M | re.S
)


def units(text):
    sections = UNIT.split(text)
    for caption, body in zip(sections[1::2], sections[2::2]):
        yield caption, ENTRY.findall(body)


def check():
    pages = [CONTENTS]
    for caption, entries in units(CONTENTS.read_text(encoding="utf-8")):
        if not entries:
            raise ValueError(f"{caption} 缺少章节")
        for title, relative in entries:
            page = BOOK / relative
            n = f"{len(pages):02d}"
            if not (page.name.startswith(n + "-") and title.startswith(f"第{n}章")):
                raise ValueError(f"第 {n} 章编号不一致，检查 {page}")
            if page.read_text(encoding="utf-8").splitlines()[0] != "# " + title:
                raise ValueError(f"{page} 与目录标题不一致")
            pages.append(page)
    if len(pages) < 2 or set(pages) != set(BOOK.rglob("*.md")):
        raise ValueError(f"目录和正文文件不一致 {set(BOOK.rglob('*.md')) ^ set(pages)}")

    snippets = 0
    for page in pages:
        text = page.read_text(encoding="utf-8")
        if len(re.findall(r"^```", text, re.M)) % 2:
            raise ValueError(f"{page} 代码块未闭合")
        for link in re.findall(r"\]\(([^)]+)\)", text):
            url = urlsplit(link)
            if url.scheme or not url.path:
                continue
            target = (page.parent / unquote(url.path)).resolve()
            if not target.is_relative_to(ROOT) or not target.is_file():
                raise ValueError(f"{page} 链接无效 {link}")

        matches = EXCERPT.findall(text)
        if len(matches) != text.count(") · 第 "):
            raise ValueError(f"{page} 请检查源码行号和代码块格式")
        for name, link, start, end, code in matches:
            path = page.parent / link
            lines = path.read_text(encoding="utf-8").splitlines()
            a, b = int(start), int(end)
            expected = dedent("\n".join(line.rstrip() for line in lines[a-1:b]))
            if name != path.name or not 1 <= a <= b <= len(lines) or code != expected.strip("\n"):
                raise ValueError(f"{page.name} 与 {name} 第 {a}–{b} 行不一致")
            snippets += 1
    print(f"正文检查通过，共 {len(pages)-1} 章，核对 {snippets} 处源码摘录。", flush=True)
    return pages


if __name__ == "__main__":
    check()
