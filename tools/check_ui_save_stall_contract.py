#!/usr/bin/env python3
"""Guard the two synchronous UI save paths that caused multi-second stalls.

The custom AVFX preset overwrite must remain an atomic same-directory replace,
but it must not request a synchronous physical-device flush on the game thread.
Automatic screenshot naming must discover occupied slots with one directory
enumeration rather than issuing one failing exclusive-create syscall per prior
screenshot.  The final create remains exclusive to preserve race safety.
"""

from __future__ import annotations

import re
import sys
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
FILES_C = ROOT / "src" / "common" / "files.c"
IMAGES_C = ROOT / "src" / "refresh" / "images.c"
ASCII_C = ROOT / "src" / "client" / "ascii.c"
WGL_C = ROOT / "src" / "windows" / "wgl.c"


def function_body(text: str, signature: str, next_signature: str) -> str:
    try:
        return text.split(signature, 1)[1].split(next_signature, 1)[0]
    except IndexError:
        return ""


def probes_names_in_loop(source: str) -> bool:
    exclusive = re.compile(r'FS_FLAG_EXCL|Q_fopen\s*\([^,]+,\s*"wxb?"')
    if not exclusive.search(source):
        return False
    loops = re.compile(r"for\s*\(\s*(?:int\s+)?\w+\s*=\s*0\s*;[^)]*\)\s*\{")
    tokens = re.compile(r'''//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\])*"|'(?:\\.|[^'\\])*'|[{}]''', re.S)
    for loop in loops.finditer(source):
        depth = 1
        for token in tokens.finditer(source, loop.end()):
            if token.group() == "{":
                depth += 1
            elif token.group() == "}":
                depth -= 1
                if depth == 0:
                    if exclusive.search(source, loop.end(), token.start()):
                        return True
                    break
    return False


def main() -> int:
    errors: list[str] = []
    files = FILES_C.read_text(encoding="utf-8", errors="ignore")
    images = IMAGES_C.read_text(encoding="utf-8", errors="ignore")
    ascii_text = ASCII_C.read_text(encoding="utf-8", errors="ignore")
    wgl = WGL_C.read_text(encoding="utf-8", errors="ignore")

    # 2026-08-09: both replace callers now share ONE Windows helper, so the
    # contract is checked where the atomic replace actually lives.
    replace = function_body(files, "static int q2px_replace_win32_(",
                            "int FS_ReplaceFileEx(")
    if not replace:
        errors.append("files.c: FS_ReplaceFileEx body not found")
    else:
        # 2026-08-09: the ANSI entry point was replaced by MoveFileExW so a
        # non-ASCII profile path is not lossy (Codex, tester sparkq2).  The
        # contract is the ATOMIC no-delete replace, not the character width.
        if "MoveFileExW" not in replace or "MOVEFILE_REPLACE_EXISTING" not in replace:
            errors.append("files.c: Windows preset commit lost its atomic replace")
        if "MoveFileExA" in replace:
            errors.append("files.c: atomic replace went back to the lossy ANSI API")
        if "DeleteFile" in replace:
            errors.append("files.c: atomic replace grew a delete-destination fallback")
        if "MOVEFILE_WRITE_THROUGH" in replace:
            errors.append("files.c: atomic replace still forces a synchronous device flush")

    create = function_body(images, "static int create_screenshot_ex(",
                           "static void screenshot_work_cb(")
    if not create:
        errors.append("images.c: create_screenshot_ex body not found")
    else:
        wrapper = function_body(images, "static int create_screenshot(", "static pending_screenshot_t")
        if 'return create_screenshot_ex(buffer, size, f, name, ext, "", false)' not in wrapper:
            errors.append("images.c: ordinary screenshots bypass exclusive shared helper")
        if "Sys_ListFiles_r" not in images:
            errors.append("images.c: automatic naming does not enumerate the directory once")
        if not re.search(r'Q_fopen\s*\([^,]+,\s*"wxb"\s*\)', create):
            errors.append("images.c: final screenshot reservation is not race-safe/exclusive")
        old_probe = re.search(
            r"for\s*\(\s*i\s*=\s*0\s*;\s*i\s*<\s*count\s*;[^)]*\)\s*\{[^{}]*"
            r'Q_fopen\s*\([^,]+,\s*"wxb"\s*\)',
            create,
            flags=re.S,
        )
        if old_probe:
            errors.append("images.c: automatic naming still probes every prior slot with Q_fopen")

    # Scoreboard text captures used the same latent O(N) exclusive-create
    # probe as screenshots.  Keep all user-visible automatic naming on the
    # single-directory-enumeration path.
    if "Sys_ListFiles_r" not in ascii_text:
        errors.append("ascii.c: scoreshot automatic naming does not enumerate the directory once")
    if re.search(
        r"for\s*\(\s*i\s*=\s*0\s*;\s*i\s*<\s*1000\s*;[^)]*\)\s*\{"
        r".{0,1000}?FS_FLAG_EXCL",
        ascii_text,
        flags=re.S,
    ):
        errors.append("ascii.c: scoreshot still probes every prior slot with an exclusive open")

    # Physical-device durability waits are never acceptable in an ordinary
    # save path on the game thread.  The only exception is the explicitly
    # enabled forensic WGL trace, whose purpose is to survive a renderer hang.
    durability_tokens = (
        "MOVEFILE_WRITE_THROUGH",
        "FILE_FLAG_WRITE_THROUGH",
    )
    # The two places a flush is legitimate, each for its own stated reason.
    #
    #   wgl.c        - the forensic idle trace, behind its own cvar, off by
    #                  default, and asserted below to be isolated behind it.
    #   mapgen_store - contract 17 makes a revision commit DURABLE, and a store
    #                  that reported a revision it had not got onto the disk
    #                  would lose a Project on a power cut. It runs on the
    #                  MAPGEN worker and Controller path; the client never calls
    #                  it, which is asserted rather than assumed.
    MAPGEN_STORE = ROOT / "src" / "windows" / "mapgen_store.c"
    FLUSH_ALLOWED = {WGL_C, MAPGEN_STORE}

    source_files = [
        source for source in (ROOT / "src").rglob("*")
        if source.suffix.lower() in {".c", ".h", ".cc", ".cpp", ".cxx"}
    ]
    for source in source_files:
        body = source.read_text(encoding="utf-8", errors="ignore")
        for token in durability_tokens:
            if token in body:
                errors.append(f"{source.relative_to(ROOT)}: forbidden game-thread durability flag {token}")
        if re.search(r"\b(?:fsync|fdatasync|_commit)\s*\(", body):
            errors.append(f"{source.relative_to(ROOT)}: forbidden game-thread durability syscall")
        if "FlushFileBuffers" in body and source not in FLUSH_ALLOWED:
            errors.append(f"{source.relative_to(ROOT)}: FlushFileBuffers outside the forensic WGL trace")

        # General form of the screenshot/scoreshot defect: automatic names
        # probed from zero with one exclusive-create syscall per occupied slot.
        if probes_names_in_loop(body):
            errors.append(f"{source.relative_to(ROOT)}: linear exclusive-create auto-name probe")
    # What actually keeps the store's flush off the game thread: nothing in the
    # client calls it. A text ban on the word would pass a client that called
    # MapGenStore_Commit through three layers of indirection; this does not.
    client_callers = [
        source.relative_to(ROOT)
        for source in (ROOT / "src" / "client").rglob("*.c")
        if "MapGenStore_" in source.read_text(encoding="utf-8", errors="ignore")
    ]
    if client_callers:
        errors.append(
            "the client calls the MAPGEN store directly: "
            + ", ".join(str(c) for c in client_callers)
            + " - a durable commit on the game thread is the stall this "
              "contract exists to prevent"
        )

    if "FlushFileBuffers" in wgl and (
        'Cvar_VariableInteger("r_wgl_menu_idle_trace")' not in wgl
        or "static void wgl_menu_idle_trace_" not in wgl
    ):
        errors.append("wgl.c: FlushFileBuffers is not isolated behind the explicit forensic trace cvar")

    if errors:
        print("UI save stall contract: FAIL")
        for error in errors:
            print(f"  - {error}")
        return 1

    print("UI save stall contract: OK (non-flushing atomic replace; enumerated screenshot/scoreshot names)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
