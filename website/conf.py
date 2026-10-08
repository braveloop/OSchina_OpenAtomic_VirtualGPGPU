import json
from pathlib import Path

project = "RVOS GPGPU"
author = "RVOS GPGPU contributors"
copyright = "2026, RVOS GPGPU contributors"
language = "zh_CN"
html_search_language = "zh"
html_search_options = {"dict": str(Path(__file__).resolve().with_name("search-terms.txt"))}
extensions = ["myst_parser"]
source_suffix = {".md": "markdown"}
root_doc = "start"
manifest = json.loads((Path(__file__).resolve().parents[1] /
                       "examples/tutorial/stages.json").read_text())
exclude_patterns = [item["document"] for item in manifest["units"]
                    if item["status"] == "pending"]
myst_enable_extensions = ["colon_fence", "deflist", "tasklist"]
myst_heading_anchors = 4
html_theme = "furo"
html_title = "RVOS GPGPU · 项目文档"
html_theme_options = {
    "navigation_with_keys": True,
    "sidebar_hide_name": False,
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
