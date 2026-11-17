#!/usr/bin/env python3
"""Guard the classic console download bar's font-atlas routing.

The progress bar is made from Quake conchars bytes 0x80..0x83.  Those bytes
are not CP1251 text: they must use the stock ``con_font`` atlas even while the
rest of the status line uses the selected modern/legacy console typography.
"""

from __future__ import annotations

import argparse
import re
from pathlib import Path


def check_source(source: str) -> tuple[int, list[str]]:
    failures: list[str] = []
    checks = 0

    def need(condition: bool, message: str) -> None:
        nonlocal checks
        checks += 1
        if not condition:
            failures.append(message)

    start = source.find("// draw the download bar")
    end = source.find("} else if (cls.state == ca_loading)", start)
    need(start >= 0 and end > start, "download draw block is present")
    download = source[start:end] if start >= 0 and end > start else ""

    helper_start = source.find("static int con_draw_stock_glyph(")
    helper_end = source.find("\n}\n", helper_start)
    need(helper_start >= 0 and helper_end > helper_start,
         "dedicated stock-conchars glyph helper is present")
    helper = source[helper_start:helper_end + 3] \
        if helper_start >= 0 and helper_end > helper_start else ""

    need("if (ConFont_ModernEnabled())" in helper,
         "stock helper owns an explicit modern-font branch")
    need(re.search(
        r"R_DrawCharStretch\(x,\s*y,\s*Con_FontW\(\),\s*Con_FontH\(\),"
        r"\s*flags,\s*c,\s*con\.charsetImage\);",
        helper,
    ) is not None,
         "modern mode stretches the stock conchars cell to console metrics")
    need(re.search(
        r"R_DrawChar\(x,\s*y,\s*flags,\s*c,\s*con\.charsetImage\);",
        helper,
    ) is not None,
         "legacy mode draws the byte through the stock conchars atlas")
    need("return x + Con_FontW();" in helper,
         "stock helper advances by the active console cell width")

    for byte_literal in ("'\\x80'", "'\\x81'", "'\\x82'", "'\\x83'"):
        need(byte_literal in download,
             f"classic progress glyph {byte_literal} is retained")

    need("int bar_start, bar_end;" in download,
         "download code records the exact classic-glyph span")
    need(re.search(r"bar_start\s*=\s*i;\s*buffer\[i\+\+\]\s*=\s*'\\x80';",
                   download) is not None,
         "bar span starts at the opening 0x80 glyph")
    need(re.search(r"buffer\[i\+\+\]\s*=\s*'\\x82';\s*bar_end\s*=\s*i;",
                   download) is not None,
         "bar span ends immediately after the closing 0x82 glyph")
    need(re.search(
        r"x\s*=\s*con_draw_string\(fw,\s*y,\s*0,\s*bar_start,\s*buffer,\s*NULL\);",
        download,
    ) is not None,
         "filename prefix keeps ordinary console typography")
    need(re.search(
        r"for\s*\(i\s*=\s*bar_start;\s*i\s*<\s*bar_end;\s*i\+\+\)\s*"
        r"x\s*=\s*con_draw_stock_glyph\(x,\s*y,\s*0,\s*\(byte\)buffer\[i\]\);",
        download,
    ) is not None,
         "only the recorded bar span uses stock conchars")
    need(re.search(
        r"con_draw_string\(x,\s*y,\s*0,\s*\(int\)strlen\(buffer\)\s*-\s*bar_end,"
        r"\s*buffer\s*\+\s*bar_end,\s*NULL\);",
        download,
    ) is not None,
         "percentage suffix keeps ordinary console typography")
    need("con_draw_cstring(fw, y, 0, buffer);" not in download,
         "download bar no longer sends the whole mixed string through NULL-cflags routing")

    return checks, failures


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument(
        "--root",
        type=Path,
        default=Path(__file__).resolve().parents[1],
        help="repository root containing src/client/console.c",
    )
    args = parser.parse_args()
    source_path = args.root / "src" / "client" / "console.c"
    source = source_path.read_text(encoding="utf-8")
    checks, failures = check_source(source)

    if failures:
        for failure in failures:
            print(f"RED: {failure}")
        print(f"Console download bar font contract: {checks} checks, "
              f"{len(failures)} failures")
        return 1

    print(f"Console download bar font contract: {checks} checks, 0 failures")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
