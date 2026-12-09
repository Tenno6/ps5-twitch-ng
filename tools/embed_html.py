#!/usr/bin/env python3
"""Embed twitch-ng/web/index.html as a C string.

    embed_html.py [--no-preview] <in.html> <out.h>

--no-preview drops the Twitch preview, which the page marks with
<!--PV-->...<!--/PV--> (HTML) and /*PV*/.../*/PV*/ (CSS and script).
The marker lines are removed in both builds."""
import re
import sys

args = sys.argv[1:]
no_preview = "--no-preview" in args
args = [a for a in args if a != "--no-preview"]
html = open(args[0], encoding="utf-8").read()
if no_preview:
    html = re.sub(r"^<!--PV-->\n.*?^<!--/PV-->\n", "", html, flags=re.S | re.M)
    html = re.sub(r"^/\*PV\*/\n.*?^/\*/PV\*/\n", "", html, flags=re.S | re.M)
    if "player.twitch.tv" in html or "pvhead" in html:
        sys.exit("embed_html.py: preview markup left after --no-preview")
html = re.sub(r"^(<!--/?PV-->|/\*/?PV\*/)\n", "", html, flags=re.M)
with open(args[1], "w") as f:
    f.write("/* Generated from twitch-ng/web/index.html by tools/embed_html.py */\n")
    f.write("#ifndef WEB_INDEX_H\n#define WEB_INDEX_H\nstatic const char WEB_INDEX_HTML[] =\n")
    for line in html.splitlines(True):
        esc = line.replace("\\", "\\\\").replace('"', '\\"').replace("\n", "\\n")
        f.write('  "%s"\n' % esc)
    f.write(";\n#endif\n")
