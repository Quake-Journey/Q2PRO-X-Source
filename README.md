# Q2PRO-X 1.6.2 HF3 — source

This repository contains the Windows x64 source of **Q2PRO-X 1.6.2 HF3 by ly**. The client extends Q2PRO with GL/GLES rendering (WGL and ANGLE/EGL), AVFX, contact effects, HUD and menus, OpenAL sound with a 32-bit bridge, LiveKit voice chat, online music via FFmpeg, demo browsing and playback, game statistics and the local game module.

In HF3, open **Q2PRO-X updates** to check the version and progress of an automatic download. Selecting the command again brings the same window back. Installation starts after you quit the game. Your current updater handles the first upgrade to HF3.

In HF2, **Fullbright colors** in **Model parts** applies the selected color to weapons held by other players. Turn it off to keep the weapon texture. In the OpenTDM-X menu, a single click opens the map rotation or per-map style editor. **Back** returns to the previous page without reopening the editor.

HF1 fixes the colors of player bodies left behind after respawning. Both Model and Model parts now use the displayed player model when the body receives a new entity number. The standalone regression test is in [tools/test_player_body_colors.c](tools/test_player_body_colors.c).

See [docs/EXPORT.md](docs/EXPORT.md) for the scope of this developer copy and [README_RU.md](README_RU.md) for the Russian summary.

## Quick start (Windows x64)

Requirements (details in [docs/BUILD.md](docs/BUILD.md)):

* MinGW-w64 **GCC 14.1** with 32-bit multilib (`-m32`), win32 thread model,
  on `PATH` (`x86_64-w64-mingw32-gcc`, `gcc`, `objdump`, `windres`);
* Python 3.12+ with `pip install meson==1.10.2 ninja==1.12.1`;
* an internet connection for the first download of public dependencies. No GitHub sign-in is required.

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
| `DEPENDENCIES.json` | pinned external inputs and the public release assets |
| `EXPORT_MANIFEST.json` | every file of this tree with size, SHA-256 and provenance |

## Checks

`python tools\run_checks.py` runs the maintained source/contract checks
(after `fetch_dependencies.py`; some need the build directory). The build
entry always runs the build-profile gates and the required-feature guard.

## License

GPL-2.0, see [LICENSE](LICENSE). Third-party components and their licences:
[docs/THIRD_PARTY.md](docs/THIRD_PARTY.md).

## HDR screenshot codecs

The Windows distribution fetches the pinned HDR codec dependency and places q2prox-hdr-codecs.dll beside the executable. To rebuild the DLL separately, use Python, CMake, Ninja and MinGW-w64:

    python tools/build_hdr_codecs.py --cache .hdr-codecs-cache --out build-win64/q2prox-hdr-codecs.dll --mingw C:/msys64/mingw64

The distribution uses the verified dependency asset. Third-party notices ship with it.
