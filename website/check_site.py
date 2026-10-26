#!/usr/bin/env python3
"""Check manuscript quality, generated pages, links, and Chinese search."""

import argparse
from collections import Counter
from html.parser import HTMLParser
import json
from pathlib import Path
import re
import unicodedata
from urllib.parse import unquote, urlsplit

from curriculum_routes import expected_unit_ids, reviewed_redirects

ROOT = Path(__file__).resolve().parents[1]
SITE = ROOT / "build/book-site"
MANUSCRIPTS = ROOT / "manuscripts"
arguments = argparse.ArgumentParser()
arguments.add_argument("--static", action="store_true",
                       help="check text only; do not read or build generated HTML")
args = arguments.parse_args()

manifest = json.loads((ROOT / "examples/tutorial/stages.json").read_text())
units = manifest.get("units", [])
implemented = [item for item in units if item["status"] == "implemented"]
chapters = manifest.get("chapters", [])
published = [item for item in chapters if item["unit_id"] is None or
             units[int(item["unit_id"])]["status"] == "implemented"]
redirect_catalog = json.loads((ROOT / "website/chapter_redirects.json").read_text())
migration = json.loads((ROOT / "examples/tutorial/curriculum_migration.json").read_text())
reviewed_redirects(chapters, migration, redirect_catalog)

redirects = {
    Path(item["old"]).with_suffix(".html"):
    Path(item["new"]).with_suffix(".html")
    for item in redirect_catalog["redirects"]
}
expected_units = expected_unit_ids(chapters)
if (manifest.get("version") != 2 or len(units) != 61 or len(chapters) != 62 or
        [item["id"] for item in implemented] !=
        [f"{i:02d}" for i in range(len(implemented))] or
        [item["id"] for item in chapters] !=
        [f"{i:02d}" for i in range(62)] or
        [item["unit_id"] for item in chapters] != expected_units):
    raise SystemExit("site catalog must be reviewed when unit status changes")
catalog = {Path("start.md"),
           *(Path(item["document"]) for item in published)}
pending_sources = {Path(item["document"]) for item in units
                   if item["status"] == "pending"}
actual_sources = {path.relative_to(MANUSCRIPTS)
                  for path in MANUSCRIPTS.rglob("*.md")}
if not (catalog <= actual_sources <= catalog | pending_sources):
    raise SystemExit("source pages differ from implemented/pending catalog")
source_lines = {}
for source in sorted(actual_sources):
    lines = len((MANUSCRIPTS / source).read_text().splitlines())
    if lines > 1500:
        raise SystemExit(f"manuscript exceeds 1500 lines: {source} lines={lines}")
    source_lines[source] = lines
if len(catalog) != 1 + len(published):
    raise SystemExit("unexpected current chapter page catalog size")
readme = (ROOT / "README.md").read_text()
if "## 内容目录\n" not in readme:
    raise SystemExit("root README missing content directory")
directory = readme.split("## 内容目录\n", 1)[1].split("\n## ", 1)[0]
if not re.search(r'<table\s+align="center"\s*>', directory):
    raise SystemExit("root README content directory must use a centered table")
directory_links = re.findall(r'<a\s+href="([^"]+)"\s*>', directory)
headers = re.findall(r'<th\s+align="center">([^<]+)</th>', directory)
rows = re.findall(r'<tr><td\s+align="center">([^<]+)</td>',
                  directory.split("<tbody>", 1)[-1])
part_rows = [f"{index:02d} · 第{part['first']}–{part['last']}章"
             for index, part in enumerate(manifest["parts"], 1)]
if headers != ["单元", "主题", "核心问题"] or rows != part_rows:
    raise SystemExit("root README table headers or twelve row order changed")
landings = []
seen_parts = set()
for item in published:
    source = Path(item["document"])
    if source.parts[0].startswith("part-") and source.parts[0] not in seen_parts:
        landings.append("manuscripts/" + str(source))
        seen_parts.add(source.parts[0])
if len(landings) != 12 or directory_links != landings:
    raise SystemExit("root README content directory must link exactly 12 ordered part landings")
start = (MANUSCRIPTS / "start.md").read_text()
toctree_parts = re.findall(r"^part-[a-z0-9-]+/\S+$", start, re.MULTILINE)
expected_parts = [str(Path(item["document"]).with_suffix(""))
                  for item in published if item["id"] != "00"]
if toctree_parts != expected_parts or not re.search(
        r"(?m)^preparation$", start):
    raise SystemExit("start toctree differs from manifest unit order")
for source in catalog:
    if not (MANUSCRIPTS / source).is_file():
        raise SystemExit(f"missing published document: {source}")
for source in sorted(catalog):
    body = (MANUSCRIPTS / source).read_text()
    if any(legacy in body for legacy in
           ("```diff", "```patch", "mode=patch", "exact_patch",
            "git apply")):
        raise SystemExit(f"legacy patch instructions in published page: {source}")
    lines = source_lines[source]
    if source == Path("start.md"):
        valid = lines <= 170 and "## 从这里开始" in body
    else:
        valid = lines <= 1500 and body.count("\n## ") >= 4
        if source.parts[0] == "part-09-multicard-observability":
            chapter = next(item for item in chapters if item["document"] == str(source))
            if chapter["unit_id"] not in ("46", "47"):
                valid = valid and lines <= 1200
        if source.parts[0] == "part-10-operators-model-assets":
            valid = valid and lines <= 1200
        if source.parts[0] == "part-11-transformer-generation":
            valid = valid and lines <= 1200
        if source.parts[0] == "part-12-integrated-system":
            valid = valid and lines <= 1200
    if not valid:
        raise SystemExit(f"published page depth/structure: {source} lines={lines}")


def check_prose(path, heading_limit=24):
    body = path.read_text()
    lines = body.splitlines()
    fenced = False
    blank = False
    paragraphs = []
    current = []
    short_run = 0
    for number, line in enumerate([*lines, ""], 1):
        if line.startswith("```"):
            if current:
                paragraphs.append(" ".join(current))
                current = []
            fenced = not fenced
            blank = False
            continue
        if fenced:
            continue
        if number <= len(lines) and re.search(
                r"教程|教学|timeros|QemuCamp_RV64OS_GPGPU|vscode-resource:|vscode://",
                line, re.IGNORECASE):
            raise SystemExit(f"banned wording or old resource URL: {path}:{number}")
        if line.startswith("`") and line.count("`") % 2:
            raise SystemExit(f"stray prose-side backtick: {path}:{number}")
        if re.match(r"^#{1,6}[^ #]", line):
            raise SystemExit(f"malformed heading: {path}:{number}")
        if line.startswith("#") and "\\n" in line:
            raise SystemExit(f"literal newline escape in heading: {path}:{number}")
        heading = re.match(r"^#{2,3} (.+?)(?: +#+)?$", line)
        if heading:
            title = heading.group(1)
            width = sum(2 if unicodedata.east_asian_width(char) in "WF"
                        else 1 for char in title)
            if ("`" in title or re.search(r"\btu_[A-Za-z0-9_]+\b", title) or
                    re.search(r"(?:[A-Za-z0-9_.-]+/)+[A-Za-z0-9_.-]+\.[A-Za-z0-9]+", title) or
                    width > heading_limit):
                raise SystemExit(f"source heading unsuitable for TOC: {path}:{number} width={width}: {title}")
        if not line.strip():
            if blank and number <= len(lines):
                raise SystemExit(f"consecutive prose blanks: {path}:{number}")
            blank = True
            if current:
                paragraphs.append(" ".join(current))
                current = []
            continue
        blank = False
        if line.startswith(("#", ">", "|", "- ", "* ", "<", "{")):
            if current:
                paragraphs.append(" ".join(current))
                current = []
            paragraphs.append("")
            continue
        current.append(line.strip())
    if fenced:
        raise SystemExit(f"unclosed fence: {path}")
    for paragraph in paragraphs:
        if paragraph and len(paragraph) < 60 and paragraph.endswith(
                ("。", "！", "？", ".")):
            short_run += 1
            if short_run >= 3:
                raise SystemExit(f"three short prose paragraphs: {path}")
        elif paragraph:
            short_run = 0
        else:
            short_run = 0
    for match in re.finditer(r"(?m)^```[^\n]*\n(.*?)\n```", body, re.DOTALL):
        code_lines = match.group(1).count("\n") + 1
        if code_lines <= 60:
            continue
        preceding = body[:match.start()].splitlines()[-4:]
        if not any(re.search(r"超过\s*60\s*行|不可拆|不能拆", line)
                   for line in preceding):
            raise SystemExit(f"long code block lacks adjacent reason: {path} lines={code_lines}")
    return [x for x in paragraphs if len(x) >= 60]


duplicates = Counter()
for document in [ROOT / "README.md", ROOT / "examples/tutorial/README.md",
                 *(MANUSCRIPTS / source for source in sorted(actual_sources))]:
    limit = 24 if document.is_relative_to(MANUSCRIPTS) else 40
    for paragraph in check_prose(document, limit):
        duplicates[" ".join(paragraph.split())] += 1
repeated = [paragraph[:80] for paragraph, count in duplicates.items()
            if count >= 6]
if repeated:
    raise SystemExit("repeated paragraph template: " + repeated[0])
if args.static:
    print(f"BOOK STATIC PASS pages={len(catalog)} programs={len(implemented)} table=12 order=checked prose=checked")
    raise SystemExit(0)


class Links(HTMLParser):
    def __init__(self):
        super().__init__()
        self.ids = set()
        self.links = []
        self.navigation = {}
        self.tags = []
        self.headings = []
        self.toc = []
        self.heading = None
        self.toc_link = None

    def handle_endtag(self, tag):
        if tag in ("h2", "h3") and self.heading is not None:
            level, section_id, words = self.heading
            self.headings.append((level, "".join(words).strip(), section_id))
            self.heading = None
        if tag == "a" and self.toc_link is not None:
            href, words = self.toc_link
            self.toc.append(("".join(words).strip(), unquote(urlsplit(href).fragment)))
            self.toc_link = None
        for index in range(len(self.tags) - 1, -1, -1):
            if self.tags[index][0] == tag:
                del self.tags[index:]
                break

    def handle_starttag(self, tag, attrs):
        fields = dict(attrs)
        in_article = any(name == "article" and attributes.get("id") ==
                         "furo-main-content" for name, attributes in self.tags)
        in_toc = any(name == "div" and "toc-tree" in
                     attributes.get("class", "").split()
                     for name, attributes in self.tags)
        if tag in ("h2", "h3") and in_article:
            section_id = next((attributes.get("id", "")
                               for name, attributes in reversed(self.tags)
                               if name == "section"), "")
            self.heading = (tag, section_id, [])
        if tag == "a" and in_toc:
            self.toc_link = (fields.get("href", ""), [])
        if tag == "code" and (self.heading is not None or in_toc):
            raise SystemExit("generated heading or page TOC contains code markup")
        if tag not in ("area", "base", "br", "col", "embed", "hr", "img",
                       "input", "link", "meta", "param", "source", "wbr"):
            self.tags.append((tag, fields))
        if "id" in fields:
            self.ids.add(fields["id"])
        if tag in ("a", "link", "script", "img"):
            target = fields.get("href") or fields.get("src")
            if target:
                self.links.append(target)
                if tag == "link" and fields.get("rel") in ("prev", "next"):
                    self.navigation[fields["rel"]] = target

    def handle_data(self, data):
        if self.heading is not None and not any(
                name == "a" and "headerlink" in attributes.get("class", "").split()
                for name, attributes in self.tags):
            self.heading[2].append(data)
        if self.toc_link is not None:
            self.toc_link[1].append(data)


pages = sorted(SITE.rglob("*.html"))
auxiliary = {SITE / name for name in
             ("search.html", "genindex.html", "py-modindex.html", "index.html")}
redirect_pages = {SITE / name for name in redirects}
content = [path for path in pages if path not in auxiliary | redirect_pages]
expected = {SITE / source.with_suffix(".html") for source in catalog}
missing = [path for path in expected if not path.is_file()]
if missing:
    raise SystemExit("missing generated pages: " + ", ".join(map(str, missing)))
if set(content) != expected:
    raise SystemExit("generated content pages differ from implemented catalog")
if not (SITE / "index.html").is_file():
    raise SystemExit("missing root redirect to start.html")
if any(old.with_suffix(".md") in catalog for old in redirects):
    raise SystemExit("approved chapter redirect old URL became a current page")
for old, new in redirects.items():
    page = SITE / old
    if not page.is_file() or page.is_symlink():
        raise SystemExit(f"missing chapter redirect: {old}")
    relative = __import__("os").path.relpath(SITE / new, page.parent).replace(__import__("os").sep, "/")
    expected_redirect = ('<!doctype html><html lang="zh-CN"><head><meta charset="utf-8">'
                         f'<meta http-equiv="refresh" content="0; url={relative}">'
                         '<title>章节地址已更新</title></head><body>'
                         f'<a id="chapter-redirect" href="{relative}">打开新章节</a>'
                         '<script>location.replace(document.getElementById('
                         '"chapter-redirect").href + location.hash)</script>'
                         '</body></html>\n')
    if page.read_text() != expected_redirect or not (SITE / new).is_file():
        raise SystemExit(f"invalid chapter redirect: {old}")

parsed = {}
for page in pages:
    parser = Links()
    parser.feed(page.read_text(errors="replace"))
    parsed[page] = parser
for source in sorted(catalog):
    expected_headings = []
    fenced = False
    for line in (MANUSCRIPTS / source).read_text().splitlines():
        if line.startswith("```"):
            fenced = not fenced
        elif not fenced:
            match = re.fullmatch(r"(#{2,3}) (.+?)(?: +#+)?", line)
            if match:
                expected_headings.append((f"h{len(match[1])}", match[2]))
    page = SITE / source.with_suffix(".html")
    headings = parsed[page].headings
    if [(level, title) for level, title, _ in headings] != expected_headings:
        raise SystemExit(f"generated heading order differs from source: {source}")
    if any(not section_id for _, _, section_id in headings):
        raise SystemExit(f"generated heading lacks section ID: {source}")
    expected_toc = [(title, section_id) for level, title, section_id in headings
                    if level == "h2"]
    source_h1 = re.search(r"(?m)^# (.+)$", (MANUSCRIPTS / source).read_text())
    toc = parsed[page].toc
    if (not source_h1 or not toc or toc[0] != (source_h1[1], "") or
            toc[1:] != expected_toc):
        raise SystemExit(f"page TOC differs from h2 headings: {source}")
sequence = [Path("start.md"), *(Path(item["document"]) for item in published)]
for index, source in enumerate(sequence):
    page = SITE / source.with_suffix(".html")
    navigation = parsed[page].navigation
    for relation, offset in (("prev", -1), ("next", 1)):
        neighbor = index + offset
        if not 0 <= neighbor < len(sequence):
            continue
        target = (page.parent / navigation.get(relation, "")).resolve()
        expected_target = (SITE / sequence[neighbor].with_suffix(".html")).resolve()
        if target != expected_target:
            raise SystemExit(f"generated {relation} order mismatch: {page}")
for page, parser in parsed.items():
    for href in parser.links:
        parts = urlsplit(href)
        if parts.scheme or parts.netloc or href.startswith("data:"):
            continue
        target = (page.parent / unquote(parts.path)).resolve() if parts.path else page
        if target.is_dir():
            target /= "index.html"
        if not target.is_file():
            raise SystemExit(f"broken local link: {page}: {href}")
        if parts.fragment and target.suffix == ".html" and target in parsed:
            if unquote(parts.fragment) not in parsed[target].ids:
                raise SystemExit(f"broken anchor: {page}: {href}")

index = (SITE / "searchindex.js").read_text().strip()
if not index.startswith("Search.setIndex(") or not index.endswith(")"):
    raise SystemExit("unexpected Sphinx search index format")
search = json.loads(index[len("Search.setIndex("):-1])
terms = search["terms"]
if not terms or "simt" not in terms or "dma" not in terms:
    raise SystemExit("program search terms missing from search index")
docnames = {str(source.with_suffix("")) for source in catalog}
if set(search["docnames"]) != docnames:
    raise SystemExit("search index contains pending or unknown pages")
if len(content) != 63 or len(implemented) != 61:
    raise SystemExit("Part 12 site count must be 63 pages and 61 programs")
print(f"BOOK SITE PASS pages={len(content)} programs={len(implemented)} redirects={len(redirects)} links=checked anchors=checked search=zh headings=compact toc=h2")
