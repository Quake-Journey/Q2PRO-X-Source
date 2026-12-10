# Q2PRO-X 1.6.1 HF3 — source

Source of the Q2PRO-X Windows x64 client, version **1.6.1 HF3 by ly**: an
extended Q2PRO-based Quake II client with a GL/GLES renderer (WGL and
ANGLE/EGL), AVFX visual effects, contact effects, HUD/menu system, OpenAL
sound with a 32-bit OpenAL bridge, LiveKit voice chat, online music via
FFmpeg, demo browser/player and game statistics, and the local game module.

This repository is a reviewed developer copy made from the accepted 1.6.1 HF3
source. It has its own history; see [docs/EXPORT.md](docs/EXPORT.md) for what
it contains, what was left out and how it is updated.

Russian summary: [README_RU.md](README_RU.md).

## Quick start (Windows x64)

Requirements (details in [docs/BUILD.md](docs/BUILD.md)):

* MinGW-w64 **GCC 14.1** with 32-bit multilib (`-m32`), win32 thread model,
  on `PATH` (`x86_64-w64-mingw32-gcc`, `gcc`, `objdump`, `windres`);
* Python 3.12+ with `pip install meson==1.10.2 ninja==1.12.1`;
* read access to this repository (GitHub CLI `gh auth login`, Git Credential
  Manager, or a `GH_TOKEN`) — needed once to download the release assets.

```powershell
git clone https://github.com/Quake-Journey/Q2PRO-X-Source.git
cd Q2PRO-X-Source
python tools\fetch_dependencies.py        # pinned downloads, SHA-256 verified
powershell -ExecutionPolicy Bypass -File tools\build_windows.ps1 -SkipFetch
```

The result is `dist\`: `Q2PRO-X.exe`, its DLLs, `baseq2\q2pro-x\…` and the
client resources. It contains no commercial Quake II data: copy the stock
`pak*.pak` files of your own Quake II into `dist\baseq2\`, or copy `dist\`
into a Quake II folder, then start `Q2PRO-X.exe`.

## Layout

| Path | Contents |
|---|---|
| `src/`, `inc/` | client, renderer, sound, network, platform, UI, AVFX, game module, helpers ([docs/SOURCE_MAP.md](docs/SOURCE_MAP.md)) |
| `meson.build`, `meson_options.txt`, `my-win64.txt`, `subprojects/` | build description, options, MinGW cross file, pinned wraps |
| `baseq2/q2pro-x/` | factory presets and shipped preset data (text) |
| `assets/` | asset sources: AVFX audio, health-ambient FLAC, hit sounds, surface catalogues |
| `tests/` | client unit tests, run by `tools/check_*.py` |
| `tools/` | build entry, dependency fetcher, dist assembler, checks, asset generators |
| `third_party/livekit/` | LiveKit SDK patch and the build wrapper of its static libraries |
| `DEPENDENCIES.json` | pinned external inputs and the private release assets |
| `EXPORT_MANIFEST.json` | every file of this tree with size, SHA-256 and provenance |

## Checks

`python tools\run_checks.py` runs the maintained source/contract checks
(after `fetch_dependencies.py`; some need the build directory). The build
entry always runs the build-profile gates and the required-feature guard.

## License

GPL-2.0, see [LICENSE](LICENSE). Third-party components and their licences:
[docs/THIRD_PARTY.md](docs/THIRD_PARTY.md).

## HDR screenshot codecs

The Windows distribution fetches the pinned HF6 codec dependency and places q2prox-hdr-codecs.dll beside the executable. To rebuild the DLL separately, use Python, CMake, Ninja and MinGW-w64:

    python tools/build_hdr_codecs.py --cache .hdr-codecs-cache --out build-win64/q2prox-hdr-codecs.dll --mingw C:/msys64/mingw64

The distribution uses the verified dependency asset. Third-party notices ship with it.
