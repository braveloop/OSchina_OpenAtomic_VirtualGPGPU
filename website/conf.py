"""Build the Furo sidebar from the same links readers use on GitHub."""
from pathlib import Path
import sys

from docutils import nodes

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from check_sources import units

project = "VirtualGPGPU"
author = "VirtualGPGPU contributors"
language = "zh_CN"
html_search_language = "zh"
html_search_options = {"dict": str(HERE / "search-terms.txt")}
extensions = ["myst_parser"]
source_suffix = {".md": "markdown"}
root_doc = "start"
myst_heading_anchors = 4
html_theme = "furo"
html_title = "VirtualGPGPU · RISC-V Linux"
html_theme_options = {
    "navigation_with_keys": True,
    "light_css_variables": {
        "color-brand-primary": "#1967d2",
        "color-brand-content": "#175cc0",
    },
    "dark_css_variables": {
        "color-brand-primary": "#79bcff",
        "color-brand-content": "#8ec8ff",
    },
}
html_static_path = ["_static"]
html_css_files = ["tutorial.css"]
html_show_sourcelink = False
html_copy_source = False


def navigation(app, docname, source):
    if docname == root_doc:
        for caption, entries in units(source[0]):
            paths = "\n".join(link.removesuffix(".md") for _, link in entries)
            source[0] += (f"\n\n```{{toctree}}\n:hidden:\n:maxdepth: 1\n"
                          f":caption: {caption}\n\n{paths}\n```\n")


def size_diagrams(app, doctree):
    # Sphinx links scaled images to the original so small screens can zoom.
    for image in doctree.findall(nodes.image):
        if (image["uri"].endswith(".svg") and
                not {"width", "height", "scale"}.intersection(image.attributes)):
            image["width"] = "100%"


def setup(app):
    app.connect("doctree-read", size_diagrams)
    app.connect("source-read", navigation)
