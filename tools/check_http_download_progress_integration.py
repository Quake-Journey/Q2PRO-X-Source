#!/usr/bin/env python3
"""Guard the HTTP download-progress engine integration.

The behavioural rules of the progress selector live in
``http_progress_core`` and are tested by its standalone C harness.  This
guard covers the engine seams that a pure test cannot see: per-handle event
identity, HTTP result classification, publication to ``cls.download``, and
the one-frame terminal acknowledgement from the console renderer.

The guard intentionally accepts formatting changes, but not a return to the
old single shared callback slot or to a completion state that is erased
before it has been drawn.
"""

from __future__ import annotations

import argparse
import re
from pathlib import Path


REQUIRED = (
    "meson.build",
    "src/client/http.c",
    "src/client/http_progress_core.c",
    "src/client/http_progress_core.h",
    "src/client/client.h",
    "src/client/console.c",
)


def _mask_c(text: str) -> str:
    """Mask comments and literals while preserving offsets and newlines."""

    pattern = re.compile(
        r"/\*.*?\*/|//[^\n]*|\"(?:\\.|[^\"\\\n])*\"|'(?:\\.|[^'\\\n])*'",
        re.S,
    )

    def mask(match: re.Match[str]) -> str:
        return "".join("\n" if ch == "\n" else " " for ch in match.group(0))

    return pattern.sub(mask, text)


def _brace_block(text: str, anchor: str, start_at: int = 0) -> tuple[str, int, int]:
    """Return the brace-delimited block following *anchor* and its offsets."""

    masked = _mask_c(text)
    anchor_at = masked.find(anchor, start_at)
    if anchor_at < 0:
        return "", -1, -1
    open_at = masked.find("{", anchor_at + len(anchor))
    if open_at < 0:
        return "", -1, -1
    depth = 0
    for pos in range(open_at, len(masked)):
        if masked[pos] == "{":
            depth += 1
        elif masked[pos] == "}":
            depth -= 1
            if depth == 0:
                return text[anchor_at:pos + 1], anchor_at, pos + 1
    return "", -1, -1


def _curl_meson_block(meson: str) -> str:
    match = re.search(r"(?ms)^if\s+curl\.found\(\)\s*$.*?^endif\s*$", meson)
    return match.group(0) if match else ""


def check_root(root: Path) -> tuple[int, list[str]]:
    failures: list[str] = []
    checks = 0

    def need(condition: bool, message: str) -> None:
        nonlocal checks
        checks += 1
        if not condition:
            failures.append(message)

    contents: dict[str, str] = {}
    for rel in REQUIRED:
        path = root / rel
        need(path.is_file(), f"required integration file exists: {rel}")
        contents[rel] = path.read_text(encoding="utf-8", errors="strict") \
            if path.is_file() else ""

    meson = contents["meson.build"]
    http = contents["src/client/http.c"]
    core_h = contents["src/client/http_progress_core.h"]
    client_h = contents["src/client/client.h"]
    console = contents["src/client/console.c"]
    http_code = _mask_c(http)

    # Build ownership: the pure core is a CURL-only client source and sits
    # next to its adapter, rather than becoming an unrelated global source.
    curl_block = _curl_meson_block(meson)
    need(bool(curl_block), "Meson has a curl.found() client-source block")
    curl_sources = re.findall(r"['\"](src/client/[^'\"]+\.c)['\"]", curl_block)
    need(curl_sources.count("src/client/http.c") == 1,
         "Meson includes http.c exactly once in the CURL block")
    need(curl_sources.count("src/client/http_progress_core.c") == 1,
         "Meson includes http_progress_core.c exactly once in the CURL block")
    if ("src/client/http.c" in curl_sources
            and "src/client/http_progress_core.c" in curl_sources):
        distance = abs(curl_sources.index("src/client/http.c")
                       - curl_sources.index("src/client/http_progress_core.c"))
        need(distance == 1, "http.c and its progress core are adjacent CURL sources")
    else:
        need(False, "http.c and its progress core are adjacent CURL sources")

    # Stable identity must survive x64 pointer width, while the source slot
    # makes reuse of one CURL handle explicit and bounded.
    need(re.search(r"typedef\s+uintptr_t\s+q2px_http_progress_id_t\s*;", core_h) is not None,
         "progress queue identity is uintptr_t-wide")
    need(re.search(r"\b(?:unsigned|uint\w+_t|size_t)\s+source\s*;", core_h) is not None,
         "progress events carry an explicit source slot")
    need('#include "http_progress_core.h"' in http,
         "http.c includes the pure progress contract")
    need("q2px_http_progress_model_t" in http_code,
         "http.c owns one progress model")

    # The three former globals implement last-callback-wins and must never
    # return, even as dead compatibility variables.
    for old in ("download_current", "download_position", "download_percent"):
        need(re.search(rf"\b{old}\b", http_code) is None,
             f"legacy shared progress slot is absent: {old}")

    # The adapter constructs every event from both dimensions of identity.
    need(re.search(r"\.source\s*=\s*(?:\([^)]*\)\s*)?\(?\s*dl\s*-\s*download_handles\s*\)?",
                   http_code) is not None,
         "HTTP progress event source is the dlhandle array slot")
    need(re.search(r"\.id\s*=\s*(?:\([^)]*\)\s*)*dl->queue\b", http_code) is not None,
         "HTTP progress event id is the full queue pointer identity")
    need(re.search(r"\bQ2PX_HttpProgressEvent\s*\(", http_code) is not None,
         "http.c feeds events through the pure progress API")

    progress, _, _ = _brace_block(http, "static int progress_func(")
    progress_code = _mask_c(progress)
    need(bool(progress), "libcurl progress callback is present")
    need("Q2PX_HTTP_PROGRESS_RUNNING" in progress_code,
         "libcurl callback emits RUNNING for its own handle")
    need("dl" in progress_code and "dltotal" in progress_code and "dlnow" in progress_code,
         "RUNNING callback forwards its handle, total and transferred bytes")

    start, _, _ = _brace_block(http, "static bool start_download(")
    start_code = _mask_c(start)
    need(bool(start), "HTTP start_download is present")
    need("Q2PX_HTTP_PROGRESS_RUNNING" in start_code,
         "a newly assigned handle publishes its initial RUNNING identity")

    process, _, _ = _brace_block(http, "static void process_downloads(")
    process_code = _mask_c(process)
    need(bool(process), "HTTP completion processor is present")
    need(re.search(r"dl->result\s*==\s*CURLE_OK\s*&&\s*response\s*==\s*200", process_code)
         is not None,
         "SUCCESS is gated by CURLE_OK and exact HTTP 200")
    need(process_code.count("Q2PX_HTTP_PROGRESS_SUCCESS") == 1,
         "process_downloads has one successful-terminal emission site")
    need(process_code.count("Q2PX_HTTP_PROGRESS_FAILURE") == 1,
         "all HTTP failures converge on one non-terminal FAILURE emission site")

    size_at = process_code.find("CURLINFO_SIZE_DOWNLOAD_T")
    success_at = process_code.find("Q2PX_HTTP_PROGRESS_SUCCESS")
    need(size_at >= 0 and success_at > size_at,
         "final size is queried before SUCCESS is emitted")
    need(re.search(
        r"http_progress_event\s*\(\s*dl\s*,\s*Q2PX_HTTP_PROGRESS_SUCCESS\s*,"
        r"\s*dlsize\s*,\s*dlsize\s*\)",
        process_code,
    ) is not None,
         "SUCCESS publishes CURL's final downloaded byte count")

    fail_label = process_code.find("fail2:")
    failure_at = process_code.find("Q2PX_HTTP_PROGRESS_FAILURE")
    fail_free = process_code.find("atomic_store(&dl->state, DL_FREE)", fail_label)
    need(fail_label >= 0 and failure_at > fail_label
         and fail_free > failure_at,
         "FAILURE is emitted on the shared error path before handle reuse")

    finished_block, finished_at, finished_end = _brace_block(process, "if (finished)")
    finished_code = _mask_c(finished_block)
    need(bool(finished_block), "finished transfers request the next download")
    need("CL_RequestNextDownload" in finished_code,
         "finished transfers continue the download queue")
    need(re.search(r"\breturn\b", finished_code) is None,
         "finished handling does not return before progress publication")
    need("cls.download.current" not in finished_code
         and "cls.download.percent" not in finished_code
         and "cls.download.position" not in finished_code,
         "finished handling does not erase the public snapshot")

    view_match = re.search(r"\bQ2PX_HttpProgressView\s*\(", process_code)
    view_at = view_match.start() if view_match else -1
    need(view_at >= 0 and (finished_end < 0 or view_at > finished_end),
         "the progress View is resolved after completion handling")
    publish_tail = process_code[view_at:] if view_at >= 0 else ""
    for field in ("current", "percent", "position"):
        need(re.search(rf"cls\.download\.{field}\s*=.*?\bview\b", publish_tail) is not None,
             f"progress View publishes cls.download.{field}")

    # The terminal latch is consumed only after a real console draw.  Merely
    # processing another event is not an acknowledgement.
    ack_impl, _, _ = _brace_block(http, "void HTTP_DownloadProgressDrawn(")
    ack_code = _mask_c(ack_impl)
    need(bool(ack_impl), "HTTP_DownloadProgressDrawn implementation is present")
    need(re.search(r"\bQ2PX_HttpProgressDrawn\s*\(", ack_code) is not None,
         "the engine draw acknowledgement reaches the pure terminal latch")
    need("pthread_mutex_lock" in ack_code and "pthread_mutex_unlock" in ack_code,
         "draw acknowledgement is synchronized with CURL callbacks")

    http_header_at = client_h.find("// http.c")
    http_header_tail = client_h[http_header_at:] if http_header_at >= 0 else ""
    http_api = re.search(r"(?ms)^#if USE_CURL\s*$.*?^#else\s*$.*?^#endif\s*$",
                         http_header_tail)
    api_block = http_api.group(0) if http_api else ""
    need(bool(api_block), "client.h has the USE_CURL HTTP API block")
    use_curl, no_curl = api_block.split("#else", 1) if "#else" in api_block else ("", "")
    need(re.search(r"void\s+HTTP_DownloadProgressDrawn\s*\(\s*(?:const\s+)?dlqueue_t\s*\*",
                   use_curl) is not None,
         "USE_CURL exposes the draw-ack function")
    need(re.search(r"#define\s+HTTP_DownloadProgressDrawn\s*\([^)]*\)\s*\(void\)0",
                   no_curl) is not None,
         "no-CURL builds receive a draw-ack no-op")

    download, _, _ = _brace_block(console, "static void Con_DrawConsole(")
    if not download:
        # The exact enclosing function name differs across upstream revisions;
        # the local comment is a stable semantic anchor.
        start_at = console.find("// draw the download bar")
        end_at = console.find("} else if (cls.state == ca_loading)", start_at)
        download = console[start_at:end_at] if start_at >= 0 and end_at > start_at else ""
    else:
        marker = download.find("// draw the download bar")
        end_at = download.find("} else if (cls.state == ca_loading)", marker)
        download = download[marker:end_at] if marker >= 0 and end_at > marker else ""
    download_code = _mask_c(download)
    ack_at = download_code.find("HTTP_DownloadProgressDrawn")
    last_draw = max(download_code.rfind("con_draw_string", 0, ack_at if ack_at >= 0 else len(download_code)),
                    download_code.rfind("con_draw_stock_glyph", 0, ack_at if ack_at >= 0 else len(download_code)))
    need(ack_at >= 0, "console download block acknowledges a rendered progress snapshot")
    need(last_draw >= 0 and ack_at > last_draw,
         "draw acknowledgement occurs after the progress bar and suffix are drawn")
    need("cls.download.current" in download_code[ack_at:ack_at + 160],
         "console acknowledges the queue identity it actually drew")

    return checks, failures


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument(
        "--root", "--repo",
        dest="root",
        type=Path,
        default=Path(__file__).resolve().parents[1],
        help="repository root",
    )
    args = parser.parse_args()
    checks, failures = check_root(args.root.resolve())
    for failure in failures:
        print(f"RED: {failure}")
    if failures:
        print(f"HTTP download progress integration: {checks} checks, "
              f"{len(failures)} failures")
        return 1
    print(f"HTTP download progress integration: {checks} checks, 0 failures")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
