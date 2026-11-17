#!/usr/bin/env python3
"""Release guard for automatic Q2PRO-X shader-cache upgrades.

The renderer program cache and ANGLE's opaque D3D blob cache are one
compatibility domain.  A pre-1.5 installation must remove every old shader
`.bin` before video/Intro startup (without deleting generated AVFX resources),
while an already-current installation must retain its warm cache.  ANGLE
additionally namespaces and validates every blob by the shared epoch, so
correctness never depends on a successful best-effort prune.

Run with ``--self-test`` for controlled-RED mutations of the static contract.
"""

from __future__ import annotations

import argparse
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path


REQUIRED_EPOCH = 192


def function_body(text: str, name: str) -> str:
    """Return the braced body of a C function whose name is *name*."""
    match = re.search(
        rf"\b{re.escape(name)}\s*\([^;{{]*\)\s*\{{",
        text,
        re.MULTILINE,
    )
    if not match:
        return ""
    brace = text.find("{", match.start())
    return braced_at(text, brace)


def braced_at(text: str, brace: int) -> str:
    if brace < 0 or brace >= len(text) or text[brace] != "{":
        return ""
    depth = 0
    for pos in range(brace, len(text)):
        if text[pos] == "{":
            depth += 1
        elif text[pos] == "}":
            depth -= 1
            if depth == 0:
                return text[brace : pos + 1]
    return ""


def block_after(text: str, anchor: str) -> str:
    start = text.find(anchor)
    if start < 0:
        return ""
    return braced_at(text, text.find("{", start + len(anchor)))


def define_value(text: str, name: str) -> str:
    match = re.search(rf"^\s*#define\s+{re.escape(name)}\s+([^\s/]+)",
                      text, re.MULTILINE)
    return match.group(1) if match else ""


def numeric_macro(value: str) -> int | None:
    match = re.fullmatch(r"(\d+)[uUlL]*", value)
    return int(match.group(1)) if match else None


def check(root: Path, *, emit: bool = True) -> tuple[int, list[str]]:
    paths = {
        "common": root / "inc/common/common.h",
        "files_h": root / "inc/common/files.h",
        "files": root / "src/common/files.c",
        "client": root / "src/client/main.c",
        "shader": root / "src/refresh/shader.c",
        "egl": root / "src/windows/egl.c",
    }
    missing = [str(path) for path in paths.values() if not path.is_file()]
    if missing:
        failures = ["missing source input: " + ", ".join(missing)]
        if emit:
            for failure in failures:
                print(f"SHADER CACHE UPGRADE: {failure}")
            print("==== Q2PRO-X shader-cache upgrade: 0 checks, 1 failures")
        return 1, failures

    source = {name: path.read_text(encoding="utf-8")
              for name, path in paths.items()}
    failures: list[str] = []
    checks = 0

    def need(ok: bool, why: str) -> None:
        nonlocal checks
        checks += 1
        if not ok:
            failures.append(why)

    common_epoch_value = define_value(source["common"],
                                      "Q2PROX_SHADER_CACHE_EPOCH")
    common_epoch = numeric_macro(common_epoch_value)
    shbin_value = define_value(source["shader"], "SHBIN_SCHEMA_VER")
    shbin_numeric = numeric_macro(shbin_value)
    shbin_shared = shbin_value == "Q2PROX_SHADER_CACHE_EPOCH" or (
        shbin_numeric == common_epoch
        and re.search(
            r"_?Static_assert\s*\(\s*SHBIN_SCHEMA_VER\s*==\s*"
            r"Q2PROX_SHADER_CACHE_EPOCH\b",
            source["shader"],
        ) is not None
    )
    angle_value = define_value(source["egl"],
                               "Q2PROX_ANGLE_BLOB_SCHEMA")
    angle_numeric = numeric_macro(angle_value)
    angle_shared = angle_value == "Q2PROX_SHADER_CACHE_EPOCH" or (
        angle_numeric == common_epoch
        and re.search(
            r"_?Static_assert\s*\(\s*Q2PROX_ANGLE_BLOB_SCHEMA\s*==\s*"
            r"Q2PROX_SHADER_CACHE_EPOCH\b",
            source["egl"],
        ) is not None
    )

    need(common_epoch is not None and common_epoch >= REQUIRED_EPOCH,
         f"shared Q2PROX_SHADER_CACHE_EPOCH is missing or below {REQUIRED_EPOCH}")
    need(shbin_shared,
         "SHBIN cache is not compile-time bound to the shared shader-cache epoch")
    need(angle_shared,
         "ANGLE blob cache is not compile-time bound to the shared shader-cache epoch")

    path_body = function_body(source["egl"], "qegl_blob_path_")
    need(bool(path_body)
         and re.search(r'"[^"\n]*angle_e%u_', path_body) is not None
         and ("Q2PROX_ANGLE_BLOB_SCHEMA" in path_body
              or "Q2PROX_SHADER_CACHE_EPOCH" in path_body),
         "ANGLE blob filename does not contain the shared epoch")

    set_body = function_body(source["egl"], "qegl_angle_blob_set_")
    get_body = function_body(source["egl"], "qegl_angle_blob_get_")
    schema_check = get_body.find("hdr.schema == Q2PROX_ANGLE_BLOB_SCHEMA")
    value_copy = get_body.find("memcpy(value")
    need("hdr.schema = Q2PROX_ANGLE_BLOB_SCHEMA;" in set_body
         and 0 <= schema_check < value_copy,
         "ANGLE blob header is not written and rejected by epoch before value use")

    register = function_body(source["egl"], "egl_register_angle_blob_cache")
    set_cache = register.find("set_blob_cache(egl.dpy")
    prune_match = re.search(r"\b(qegl_[A-Za-z0-9_]*prune[A-Za-z0-9_]*)\s*\(",
                            register[:set_cache] if set_cache >= 0 else "")
    prune_name = prune_match.group(1) if prune_match else ""
    prune_body = function_body(source["egl"], prune_name) if prune_name else ""
    need(set_cache >= 0 and prune_match is not None,
         "stale ANGLE prune is not called before eglSetBlobCacheFuncsANDROID")
    need(bool(prune_body)
         and "FS_ListFiles" in prune_body
         and "angle_" in prune_body
         and "FS_RemoveFileEx" in prune_body,
         "stale ANGLE prune does not enumerate and remove legacy angle blobs")
    # The current epoch must participate in the keep decision.  Merely deleting
    # every angle_ file on every launch would be correct but would destroy the
    # warm-cache guarantee and reintroduce the cold-start cost.
    keep_tokens = ("Q2PROX_ANGLE_BLOB_SCHEMA" in prune_body
                   or "Q2PROX_SHADER_CACHE_EPOCH" in prune_body)
    has_name_decision = any(token in prune_body for token in
                            ("Q_stricmp", "Q_strnicmp", "Q_stricmpn",
                             "strncmp", "strstr", "current_prefix"))
    need(keep_tokens and has_name_decision,
         "stale ANGLE prune has no current-epoch keep decision")

    clear_declared = "bool FS_Q2PROX_ClearShaderCache(" in source["files_h"]
    clear_body = function_body(source["files"],
                               "FS_Q2PROX_ClearShaderCache")
    name_filter = function_body(source["files"],
                                "fs_q2prox_shader_binary_name_")
    need(clear_declared and bool(clear_body),
         "shared pre-renderer shader-cache cleanup API is missing")
    need(re.search(
            r"FS_ListFiles\s*\(\s*cache_dir\s*,\s*\"\.bin\"\s*,"
            r"[\s\S]*?FS_TYPE_REAL\s*\|\s*root",
            clear_body,
        ) is not None
         and "FS_RemoveFileEx(rel, root)" in clear_body
         and "fs_q2prox_shader_binary_name_(name)" in clear_body,
         "upgrade cleanup does not inspect the complete real .bin set from its exact root")
    need(bool(name_filter)
         and 'fs_q2prox_hex_name_(name, "", 32)' in name_filter
         and 'fs_q2prox_hex_name_(name, "n_", 32)' in name_filter
         and 'fs_q2prox_hex_name_(name, "n4_", 32)' in name_filter
         and any(token in name_filter for token in
                 ('Q_strnicmp(name, "angle_", 6)',
                  'Q_strncasecmp(name, "angle_", 6)')),
         "upgrade cleanup does not cover every renderer and ANGLE shader-binary family")
    need("avfx_cloud_noise_" in name_filter
         and "return true;" not in name_filter,
         "upgrade cleanup can delete unrelated current AVFX resource binaries")
    need("failed++" in clear_body and "return failed == 0;" in clear_body,
         "upgrade cleanup does not report any removal failure to its caller")

    epoch_declared = "bool FS_Q2PROX_PrepareShaderCacheEpoch(" in source["files_h"]
    epoch_body = function_body(source["files"],
                               "FS_Q2PROX_PrepareShaderCacheEpoch")
    need(epoch_declared and bool(epoch_body)
         and '"/shcache/shader_epoch_%u.ready"' in epoch_body,
         "independent per-root shader-cache epoch marker is missing")
    marker_hit = epoch_body.find("if (FS_FileExistsEx(marker")
    clear_call = epoch_body.find("FS_Q2PROX_ClearShaderCache(")
    marker_open = epoch_body.find("FS_OpenFile(marker")
    migrated_true = epoch_body.find("*migrated_p = true;")
    need(0 <= marker_hit < clear_call < marker_open < migrated_true,
         "current cache is not retained by an early epoch-marker hit")
    need("if (!FS_Q2PROX_ClearShaderCache(" in epoch_body
         and "return false;" in epoch_body[:marker_open]
         and "if (write_ret < 0 || close_ret < 0)" in epoch_body
         and "FS_RemoveFileEx(marker, root);" in epoch_body
         and epoch_body.rfind("return true;") > migrated_true,
         "failed clear or marker publication can advance the cache epoch")

    clear_helper = function_body(source["client"],
                                 "q2prox_prepare_15_shader_caches")
    need(bool(clear_helper)
         and "FS_Q2PROX_PrepareShaderCacheEpoch(" in clear_helper
         and "FS_PATH_BASE" in clear_helper
         and "FS_PATH_GAME" in clear_helper
         and "Q2PROX_SHADER_CACHE_EPOCH" in clear_helper
         and "&& ok" in clear_helper,
         "pre-1.5 migration does not clear and combine every selected writable root")

    migration = function_body(source["client"],
                              "Q2PROX_RunConfigSchemaMigrations")
    pre15 = block_after(migration, "if (code < 105)")
    success = block_after(pre15, "if (shader_cache_ready)")
    marker_set = 'Cvar_SetByVar(cl_q2prox_cfg_version, "1.5", FROM_CODE);'
    cache_ready_pos = migration.find(
        "const bool shader_cache_ready = q2prox_prepare_15_shader_caches();")
    pre15_pos = migration.find("if (code < 105)")
    need(0 <= cache_ready_pos < pre15_pos
         and bool(pre15) and bool(success)
         and marker_set in success
         and "code = 105;" in success
         and pre15.count(marker_set) == 1
         and pre15.count("code = 105;") == 1,
         "pre-1.5 marker can advance without a completely successful cache clear")
    need("else" in pre15
         and "shader-cache migration incomplete" in pre15
         and "if (code >= 105 && code < 151)" in migration,
         "failed cache cleanup can fall through to a newer persisted cfg marker")
    need(migration.count("q2prox_prepare_15_shader_caches()") == 1
         and marker_hit >= 0,
         "current cfg schemas do not preserve their already-valid shader cache")

    cl_init = function_body(source["client"], "CL_Init")
    order = [
        cl_init.find("Q2PROX_RunConfigSchemaMigrations();"),
        cl_init.find("CL_InitRefresh();"),
        cl_init.find("OGG_Init();"),
        cl_init.find("S_Init();"),
    ]
    need(all(pos >= 0 for pos in order) and order == sorted(order),
         "cache migration is not ordered before CL_InitRefresh, OGG_Init and S_Init")

    if emit:
        for failure in failures:
            print(f"SHADER CACHE UPGRADE: {failure}")
        print(f"==== Q2PRO-X shader-cache upgrade: {checks} checks, "
              f"{len(failures)} failures")
    return (1 if failures else 0), failures


def run_guard(root: Path) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [sys.executable,
         str(root / "tools/check_q2prox_shader_cache_upgrade_contract.py")],
        cwd=root,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        check=False,
    )


def controlled_red(root: Path) -> int:
    rels = (
        "inc/common/common.h",
        "inc/common/files.h",
        "src/common/files.c",
        "src/client/main.c",
        "src/refresh/shader.c",
        "src/windows/egl.c",
        "tools/check_q2prox_shader_cache_upgrade_contract.py",
    )
    with tempfile.TemporaryDirectory(prefix="q2px-shader-cache-upgrade-red-") as td:
        scratch = Path(td)
        for rel in rels:
            dst = scratch / rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(root / rel, dst)

        baseline = run_guard(scratch)
        if baseline.returncode:
            print(baseline.stdout + baseline.stderr, end="")
            print("SHADER CACHE UPGRADE RED: baseline is not GREEN")
            return 1

        mutations = (
            ("src/refresh/shader.c",
             "_Static_assert(SHBIN_SCHEMA_VER == Q2PROX_SHADER_CACHE_EPOCH,",
             "_Static_assert(SHBIN_SCHEMA_VER != Q2PROX_SHADER_CACHE_EPOCH,",
             "SHBIN cache is not compile-time bound"),
            ("src/windows/egl.c",
             "#define Q2PROX_ANGLE_BLOB_SCHEMA       Q2PROX_SHADER_CACHE_EPOCH",
             "#define Q2PROX_ANGLE_BLOB_SCHEMA       2u",
             "ANGLE blob cache is not compile-time bound"),
            ("src/windows/egl.c", "/angle_e%u_%016llx_%x.bin",
             "/angle_%016llx_%x.bin",
             "ANGLE blob filename does not contain"),
            ("src/windows/egl.c",
             "hdr.schema == Q2PROX_ANGLE_BLOB_SCHEMA",
             "hdr.schema != Q2PROX_ANGLE_BLOB_SCHEMA",
             "ANGLE blob header is not written and rejected"),
            ("src/common/files.c", 'fs_q2prox_hex_name_(name, "n4_", 32)',
             'fs_q2prox_hex_name_(name, "n4_", 31)',
             "upgrade cleanup does not cover every renderer"),
            ("src/common/files.c", "return failed == 0;", "return true;",
             "upgrade cleanup does not report any removal failure"),
            ("src/client/main.c",
             "if (shader_cache_ready) {",
             "if (true) {",
             "pre-1.5 marker can advance"),
            ("src/client/main.c", "if (code >= 105 && code < 151) {",
             "if (code < 151) {",
             "failed cache cleanup can fall through"),
            ("src/client/main.c",
             "Q2PROX_RunConfigSchemaMigrations();\n\n    CL_InitRefresh();",
             "CL_InitRefresh();\n\n    Q2PROX_RunConfigSchemaMigrations();",
             "cache migration is not ordered"),
        )

        for rel, old, new, expected in mutations:
            path = scratch / rel
            original = path.read_text(encoding="utf-8")
            if original.count(old) != 1:
                print(f"SHADER CACHE UPGRADE RED: non-unique anchor in {rel}: {old!r}")
                return 1
            path.write_text(original.replace(old, new, 1),
                            encoding="utf-8", newline="")
            result = run_guard(scratch)
            path.write_text(original, encoding="utf-8", newline="")
            if result.returncode != 1 or expected not in result.stdout:
                print(result.stdout + result.stderr, end="")
                print(f"SHADER CACHE UPGRADE RED: mutation escaped in {rel}: {old!r}")
                return 1

        print("==== Q2PRO-X shader-cache upgrade controlled RED: "
              f"{len(mutations)} mutations rejected")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument(
        "--self-test",
        action="store_true",
        help="run controlled-RED mutations after requiring a GREEN baseline",
    )
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    if args.self_test:
        return controlled_red(root)
    return check(root)[0]


if __name__ == "__main__":
    sys.exit(main())
