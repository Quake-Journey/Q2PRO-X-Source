# About this repository

This repository is a clean developer copy of the accepted **Q2PRO-X 1.6.1 HF1 by
ly** client source. It starts a new history; the internal development and
recovery repositories remain authoritative and are not linked from here.

* Accepted 1.6.1 HF1 source commit: `f9a01310f45fab44751e535295bb1e58b1288b4b`.
* Every file of this tree is listed in `EXPORT_MANIFEST.json` with size,
  SHA-256, purpose and provenance (the source Git blob, an export transform,
  or an export-authored file).
* It is not a release: no new version, no binaries in Git. The release
  assets hold reviewed resources and dependencies only.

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

## Verification of this export

* Built from a fresh clone of this repository with the documented steps only;
  no file of the internal trees was used (build graph audited).
* Every non-built file of the assembled `dist\` equals the accepted HF5
  distribution (text files with line endings normalised).
* The required-feature guard, the build-profile gates, the 32-bit helper gates
  and the maintained checks in `tools/checks.json` pass.
* Tree, history and both release assets (including nested PAK/ZIP members)
  were scanned for credentials and private data before the first push.

The FAQ source index records hashes of cited external documents. The portable checker resolves client references in this checkout and verifies that external citations belong to the reviewed reference index. The distribution embeds only player-facing fields.
