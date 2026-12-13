# Building Q2PRO-X (Windows x64)

## Toolchain

| Tool | Version used for the accepted HF5 build | Notes |
|---|---|---|
| MinGW-w64 GCC | 14.1.0, x86_64-w64-mingw32 with i686 multilib, win32 thread model, MSVCRT (Equation Solution build) | must provide `x86_64-w64-mingw32-gcc`, `gcc`, `objdump`, `windres`, `strip` on `PATH`; `-m32` builds the two 32-bit helpers |
| Python | 3.14 (3.12+ works) | runs Meson, version.py and the tools |
| Meson | 1.10.2 | `pip install meson==1.10.2` |
| Ninja | 1.12.1 | `pip install ninja==1.12.1` |

The prebuilt LiveKit/Abseil/Protobuf/spdlog static libraries in the build-deps
asset are GCC 14.1 objects (win32 threads). Another GCC 14 build normally links
them; a different major version or the posix thread model may not. In that case
rebuild them with `third_party/livekit/` (see THIRD_PARTY.md).

## Steps

```powershell
python tools\fetch_dependencies.py
powershell -ExecutionPolicy Bypass -File tools\build_windows.ps1 -SkipFetch [-Jobs N] [-BuildDir build-win64] [-DistDir dist]
```

`fetch_dependencies.py` downloads the inputs pinned in `DEPENDENCIES.json` into
`.deps-cache\`, checks SHA-256 and unpacks:

| Item | Where | Source |
|---|---|---|
| runtime-resources | `baseq2\…` (paths listed in its `RESOURCE_MANIFEST.json`), `third_party\runtime\alsoft.ini` | release asset of this repository |
| build-deps | `deps\` (LiveKit headers and static libraries), `third_party\runtime\` (ANGLE, Vulkan loader, D3DCompiler, OpenAL Soft) | release asset of this repository |
| ffmpeg | `third_party\ffmpeg\` (include, lib, five DLLs) | GyanD/codexffmpeg 8.1.1 public release |
| livekit-ffi | `third_party\runtime\livekit_ffi.dll` | livekit/client-sdk-cpp v0.3.3 public release |

It never overwrites a file with different content and writes nothing outside
the repository. `python tools\fetch_dependencies.py --verify` re-checks the
unpacked files.

`build_windows.ps1` then:

1. configures Meson with the shipped client profile:
   `--cross-file my-win64.txt -Dbuildtype=release -Doptimization=3 -Dwrap_mode=forcefallback
   -Dsdl2=disabled -Davcodec=enabled -Dffmpeg-root=third_party/ffmpeg -Dmapgen=false -Dvariable-fps=true`
   (Meson downloads zlib-ng, libpng, libjpeg-turbo, curl and OpenAL Soft from
   the URLs in `subprojects/*.wrap` and verifies their pinned SHA-256);
2. builds `Q2PRO-X.exe`, the local game module `gamex86_64.dll` and the
   dedicated server `q2proded.exe`;
3. checks `config.h` (MAPGEN off; variable FPS, FFmpeg, OpenAL, ANGLE/EGL,
   curl, PNG, JPEG, zlib, UI, MVD client and crash dumps on) and runs
   `tools/check_q2prox_required_product_features.py` on the source and the EXE;
4. builds `q2pro-x-bridge32.exe` (32-bit game-DLL bridge) and
   `q2pro-x-openal32.exe` (32-bit OpenAL bridge) and checks that both are i386,
   that the OpenAL helper imports only system DLLs and speaks the same protocol
   as the x64 client;
5. builds the optional client updater with the Windows .NET Framework 4.x C# compiler;
6. assembles `dist\` with `tools/assemble_dist.py` from
   `tools/runtime_layout.json`; every non-built file is checked against the
   accepted 1.6.1 HF5 distribution.

The visible version is `Q2PRO-X 1.6.1 HF5 by ly, <build date>`; the date is the
configure date.

## Running

`dist\` has no Quake II game data. Copy the stock `baseq2\pak0.pak`… of your
own Quake II into `dist\baseq2\`, or copy `dist\` into a Quake II folder. To
keep a test session from saving settings, start with
`Q2PRO-X.exe +set q2prox_config_readonly 1`.

The OpenTDM-X bot package (`baseq2\q2pro-x\otx_bundle\`) is a separate product
and is not built here; the client's bot menu can install it.

## Checks

```powershell
python tools\run_checks.py            # all maintained checks
python tools\run_checks.py --list     # names and purposes
```

Some checks compile small C programs with `gcc`; a few need `numpy` and
`pillow` (`pip install numpy pillow`). Checks that need the stock palette read
`Q2PROX_STOCK_PAK0` (path to your `baseq2\pak0.pak`).

HF8 adds the menu scenery PAK and the accepted HDR codec binaries to the pinned runtime dependencies. The bilingual FAQ is generated from tools/q2prox_faq/faq.json during compilation.
