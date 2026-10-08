#!/usr/bin/env python3
"""Check manuscript quality, generated pages, links, and Chinese search."""

import argparse
from collections import Counter
from html.parser import HTMLParser
import json
from pathlib import Path
import re
from urllib.parse import unquote, urlsplit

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
if (manifest.get("version") != 2 or len(units) != 59 or
        [item["id"] for item in implemented] !=
        [f"{i:02d}" for i in range(len(implemented))]):
    raise SystemExit("site catalog must be reviewed when unit status changes")
catalog = {Path("start.md"),
           *(Path(item["document"]) for item in implemented)}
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
if len(catalog) != 1 + len(implemented):
    raise SystemExit("unexpected current program page catalog size")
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
part_rows = [f"{index:02d} · U{part['first']}–U{part['last']}"
             for index, part in enumerate(manifest["parts"], 1)]
if headers != ["单元", "主题", "核心问题"] or rows != part_rows:
    raise SystemExit("root README table headers or twelve row order changed")
landings = []
seen_parts = set()
for item in implemented:
    source = Path(item["document"])
    if source.parts[0].startswith("part-") and source.parts[0] not in seen_parts:
        landings.append("manuscripts/" + str(source))
        seen_parts.add(source.parts[0])
if len(landings) != 12 or directory_links != landings:
    raise SystemExit("root README content directory must link exactly 12 ordered part landings")
start = (MANUSCRIPTS / "start.md").read_text()
toctree_parts = re.findall(r"^part-[a-z0-9-]+/\S+$", start, re.MULTILINE)
expected_parts = [str(Path(item["document"]).with_suffix(""))
                  for item in implemented if item["id"] != "00"]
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
        valid = 60 <= lines <= 170 and "## 从这里开始" in body
    else:
        valid = 250 <= lines <= 1500 and body.count("\n## ") >= 4
        if source.parts[0] == "part-07-memory-coherence":
            valid = valid and lines >= 1000
        if source.parts[0] == "part-08-graphs":
            valid = valid and lines >= 800
        if source.parts[0] == "part-09-multicard-observability":
            valid = valid and (1200 <= lines <= 1500 if source.stem[:2]
                               in ("44", "45") else 800 <= lines <= 1200)
        if source.parts[0] == "part-10-operators-model-assets":
            valid = valid and 800 <= lines <= 1200
        if source.parts[0] == "part-11-transformer-generation":
            valid = valid and 800 <= lines <= 1200
        if source.parts[0] == "part-12-integrated-system":
            valid = valid and 800 <= lines <= 1200
    if not valid:
        raise SystemExit(f"published page depth/structure: {source} lines={lines}")


def check_prose(path):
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
                 *(MANUSCRIPTS / source for source in sorted(catalog))]:
    for paragraph in check_prose(document):
        duplicates[" ".join(paragraph.split())] += 1
repeated = [paragraph[:80] for paragraph, count in duplicates.items()
            if count >= 6]
if repeated:
    raise SystemExit("repeated paragraph template: " + repeated[0])
if args.static:
    print(f"BOOK STATIC PASS pages={len(catalog)} table=12 order=checked prose=checked")
    raise SystemExit(0)


class Links(HTMLParser):
    def __init__(self):
        super().__init__()
        self.ids = set()
        self.links = []
        self.navigation = {}

    def handle_starttag(self, tag, attrs):
        fields = dict(attrs)
        if "id" in fields:
            self.ids.add(fields["id"])
        if tag in ("a", "link", "script", "img"):
            target = fields.get("href") or fields.get("src")
            if target:
                self.links.append(target)
                if tag == "link" and fields.get("rel") in ("prev", "next"):
                    self.navigation[fields["rel"]] = target


pages = sorted(SITE.rglob("*.html"))
auxiliary = {SITE / name for name in
             ("search.html", "genindex.html", "py-modindex.html", "index.html")}
content = [path for path in pages if path not in auxiliary]
expected = {SITE / source.with_suffix(".html") for source in catalog}
missing = [path for path in expected if not path.is_file()]
if missing:
    raise SystemExit("missing generated pages: " + ", ".join(map(str, missing)))
if set(content) != expected:
    raise SystemExit("generated content pages differ from implemented catalog")
if not (SITE / "index.html").is_file():
    raise SystemExit("missing root redirect to start.html")

parsed = {}
for page in pages:
    parser = Links()
    parser.feed(page.read_text(errors="replace"))
    parsed[page] = parser
sequence = [Path("start.md"), *(Path(item["document"]) for item in implemented)]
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
if len(content) != 60 or len(implemented) != 59:
    raise SystemExit("Part 12 site count must be 60 pages and 59 programs")
print(f"BOOK SITE PASS pages={len(content)} programs={len(implemented)} links=checked anchors=checked search=zh")
