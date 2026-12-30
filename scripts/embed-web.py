#!/usr/bin/env python3
"""Build the web pages.

Usage: embed-web.py <output directory>

Writes the C headers the daemons include (include/) and the files the PS4 app installs (pages/).
ORBISCAST_GOOGLE_CLIENT_ID and ORBISCAST_GOOGLE_CLIENT_SECRET fill in web/oauth.js.
"""

import os
import sys
from pathlib import Path

WEB = Path(__file__).resolve().parent.parent / "web"
VIEWER = WEB / "viewer"


def read(path):
    return path.read_text(encoding="utf-8")


def fill(text, marker, value):
    if text.count(marker) != 1:
        sys.exit(f"expected {marker} once")
    return text.replace(marker, value)


def c_string(name, text):
    for char, escaped in (("\\", "\\\\"), ('"', '\\"'), ("\r", ""), ("\n", "\\n"), ("?", r"\?")):
        text = text.replace(char, escaped)
    return f'static const char {name}[] = "{text}";\n'


out = Path(sys.argv[1])
include, pages = out / "include", out / "pages"
include.mkdir(parents=True)
pages.mkdir()

overlay = app = index = read(WEB / "app.html")
oauth = ""
for name, text in (("index.html", index), ("overlay.html", overlay), ("app.html", app), ("oauth.js", oauth)):
    (pages / name).write_text(text, encoding="utf-8")

viewer = index
(include / "webui.h").write_text("#pragma once\n" + c_string("PBS_H264_HTML", viewer), encoding="utf-8")
(include / "orbiscast_pages.h").write_text(
    "#pragma once\n"
    + c_string("OC_OVERLAY_HTML", overlay)
    + c_string("OC_APP_HTML", app)
    + c_string("OC_OAUTH_JS", oauth),
    encoding="utf-8",
)
