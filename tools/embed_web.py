"""PlatformIO pre-build script: embed web/index.html into the firmware.

The page is gzipped (deterministically: mtime 0) and written as a byte
array to .pio/generated/web_page.h, which remote.cpp serves with
"Content-Encoding: gzip".  The header is only rewritten when the page
changes, so unchanged builds stay incremental.  Edit web/index.html, never
the generated header.
"""
Import("env")  # noqa: F821  (provided by PlatformIO/SCons)

import gzip
import os

project_dir = env.subst("$PROJECT_DIR")  # noqa: F821
source = os.path.join(project_dir, "web", "index.html")
gen_dir = os.path.join(project_dir, ".pio", "generated")
target = os.path.join(gen_dir, "web_page.h")

with open(source, "rb") as f:
    page = f.read()
packed = gzip.compress(page, compresslevel=9, mtime=0)

lines = [
    "// Generated from web/index.html by tools/embed_web.py. Do not edit.",
    "#pragma once",
    "#include <stddef.h>",
    "#include <stdint.h>",
    "#include <pgmspace.h>",
    "",
    "static const size_t WEB_PAGE_GZ_LEN = %d;  // %d bytes uncompressed" % (len(packed), len(page)),
    "static const uint8_t WEB_PAGE_GZ[] PROGMEM = {",
]
for i in range(0, len(packed), 20):
    lines.append("  " + ", ".join("0x%02x" % b for b in packed[i:i + 20]) + ",")
lines.append("};")
content = "\n".join(lines) + "\n"

os.makedirs(gen_dir, exist_ok=True)
old = open(target).read() if os.path.exists(target) else None
if old != content:
    with open(target, "w") as f:
        f.write(content)
    print("embed_web: web/index.html -> %s (%d -> %d bytes gzipped)" % (target, len(page), len(packed)))

env.Append(CPPPATH=[gen_dir])  # noqa: F821
