# About this repository

This repository contains the **Q2PRO-X 1.6.2 HF3 by ly** client source. It has its own Git history. The export is based on source commit `934d447a2fdbbb91ad4b75a39dea54f70a45cc13`.

* `EXPORT_MANIFEST.json` records the size, SHA-256, purpose and provenance of each tracked file except the manifest itself.
* Release assets supply the reviewed resources and dependencies. The repository excludes compiled client binaries.
* HF3 adds progress reporting and coordinates manual and automatic updates for the same installation.
* HF2 applies **Fullbright colors** to held weapons in **Model parts**. The OpenTDM-X rotation and per-map style editors use the same activation path for a mouse click and Enter.
* HF1 changes player model color selection in `src/client/vis_items.c`. The test in `tools/test_player_body_colors.c` exercises both color modes and the skin fallback.

## Contents and replacements

| Area | In this repository | Not included, and its replacement |
|---|---|---|
| Client source | `src/`, `inc/`, build files, Meson wraps | the external MAPGEN generator (`src/mapgen`, worker): the client is always built with `-Dmapgen=false`, only its no-op seam is compiled |
| Bot module | client-side OpenTDM-X integration (bundle installer, menus, control channel) | the independent OpenTDM-X bot module: a separate product; its published bundle is installed from the client's bot menu |
| Runtime data | factory presets and shipped preset data (text) in `baseq2/q2pro-x` | large or binary runtime data (textures, materials, sounds, PAKs, font atlases, icons): the `runtime-resources` release asset, byte-exact from the HF5 distribution |
| Dependencies | wraps, LiveKit patch and build wrapper | FFmpeg and `livekit_ffi.dll`: pinned public downloads; LiveKit static libraries, ANGLE, Vulkan loader, D3DCompiler, OpenAL Soft: the `build-deps` release asset |
| Fonts | — | font files are "All rights reserved"; the generated atlases are in `runtime-resources` |
| Intro music | — | the 26 tracks are inside `q2prox_startup_intro.pak` in `runtime-resources`; the source FLAC folder and its PAK builder are not included |
| Tests | C unit tests, synthetic session fixtures, maintained checks (`tools/checks.json`) | a corpus of third-party player configurations and checks that depend on it, on internal release scripts or on internal history |
| Tools | build entry, dependency fetcher, dist assembler, checks, asset generators/builders | internal release, packaging, deployment and diagnostic tooling |
| Documents | this `docs/` folder | internal reports, player guides, changelogs and project records |

## Export transforms

Small, recorded changes to otherwise byte-identical files:

* `meson.build` (T1): the bot module `subdir()` is removed and configuring
  with `-Dmapgen=true` stops with a clear error.
* `meson_options.txt` (T2): `mapgen` defaults to `false`.
* tools (P1–P6): a workstation compiler path becomes `gcc` from `PATH`, two
  check outputs go to `build-checks/`, and the stock palette input is read
  from `Q2PROX_STOCK_PAK0` (your own `baseq2/pak0.pak`).

## Updates

A later accepted client version is brought here as a new commit on `main`
by the same export process: pinned accepted source, the same explicit
inclusion rules, a fresh secret/privacy scan of the changed content and of any
new release asset, a rebuild from a fresh clone, and new release assets under
a new tag when resources change. It is an explicit update, not a mirror; the
history of this repository only grows.

## Verifying this export

Use the [Windows build instructions](BUILD.md) and run `python tools/run_checks.py` from the repository root. The build checks the required features, build profile and 32-bit helpers. The source checks are listed in `tools/checks.json`.

To run the additional HF1 regression test, compile `tools/test_player_body_colors.c` with the GCC command in its header and run the resulting executable. The test captures the colors that the client sends to the renderer.

The FAQ source index records hashes of cited external documents. The portable checker resolves client references in this checkout and verifies that external citations belong to the reviewed reference index. The distribution embeds only player-facing fields.
