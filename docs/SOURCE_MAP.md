# Source map

Q2PRO-X keeps the Q2PRO structure: one engine source tree compiled into the
client (`Q2PRO-X.exe`, `USE_CLIENT=1 USE_REF=1`), the dedicated server
(`q2proded.exe`, `USE_SERVER=1`) and the local game module (`gamex86_64.dll`).
The build lists every file explicitly in `meson.build` (`common_src`,
`client_src`, `refresh_src`, `server_src`, `game_src`).

## Engine core

| Path | What |
|---|---|
| `src/common/` | command/cvar system, filesystem, zone memory, BSP/collision (`cmodel.c`), net channel (`net/`), player movement (`pmove/`), Q2PRO-X config ownership, session-only settings, mod UI/config catalogues, CPU topology, OpenTDM-X control channel (`q2px_otx_control.c`) |
| `src/shared/` | shared math and string helpers |
| `src/server/` | server, MVD/GTV (`mvd/`), local bot host, 32-bit game-DLL bridge (`game32_bridge*`, helper `game32_host.c`) |
| `src/game/` | local/single-player game module with the Q2PRO-X free-world, mutator and snake-combat additions |
| `src/windows/`, `src/unix/` | platform layers: WGL and EGL/ANGLE video, input (`mouse_input.h`, cursor clip), sound backends, crash dumps, `openal32_helper.c` (32-bit OpenAL bridge program) |
| `inc/` | public headers by subsystem (`client/`, `common/`, `refresh/`, `server/`, `shared/`, `format/`, `system/`) |

## Client (`src/client/`)

| Area | Main files |
|---|---|
| main loop, input, prediction | `main.c`, `input.c`, `predict*.c`, `server_timing*.c`, `ping_adaptation*.c` |
| screen, HUD, console | `screen.c`, `console*.c`, `frag_feed.c`, `opentdm_team_hud.c`, `live_item_timer*.c` |
| AVFX (weather, sky, surfaces, contact effects) | `avfx*.c` (`avfx.c` is the core; `avfx_surface_*` coverings/materials/volumes/drawing/foliage; `avfx_contact*` impact effects; `avfx_preset_generator*`), `weaponfx.c` |
| presets | `lighting_preset.c`, `visibility_preset.c`, AVFX presets in `avfx.c`; factory files in `baseq2/q2pro-x/` |
| sound | `sound/` — OpenAL (`al.c`, `qal.c`), DMA, OGG, resampler, 32-bit OpenAL bridge client (`qal_bridge*`), health ambient, startup intro PAK reader, online music stream |
| voice chat | `voicechat.c`, `voicechat_lk.cpp` (LiveKit C++ SDK) |
| online music | `online_music*.c` (FFmpeg decoding) |
| demos and statistics | `demo*.c` (browser, player overlay, library, offline decoder, analytics, item timers), `game_stats_*.c` |
| network tools | `network_god*.c`, `http*.c`, `serverbrowser.c`, `q2servers_cache*.c` |
| OpenTDM-X integration | `opentdm_x.c`, `otx_*.c` (bundle archive/install/update, host, schedule) |
| UI | `ui/` — menu engine (`menu.c`, `script.c`), menus (`q2pro-x.menu`, `q2pro-x.menu2`, `q2pro-x-mp.menu2`, `q2pro-x.menu.ru`), mods, servers, player setup, personal menus, dialogs |
| cvar browser and help | `cvar_browser*.c`, `q2prox_cvar_info_*.c` |

## Renderer (`src/refresh/`)

GL/GLES renderer: `main.c` (frame), `shader.c` (GLSL programs), `world.c`,
`surf.c`, `tess.c`, `mesh.c`, `models.c`, `images.c`, `texture.c`, `sky.c`,
`bloom.c`, `draw.c`; AVFX render passes in `avfx_*.c` (black hole, contact
wounds, foliage/grass, liquids, mirrors/reflections, object shadows, surface
materials/snakes/volumes); `vis_highlight_composer.c` (visibility highlights).

## Data and tools

* `baseq2/q2pro-x/` — factory presets (lighting, visibility, contact effects,
  AVFX visual presets) and shipped preset data.
* `assets/` — sources of shipped audio and surface catalogues.
* `tools/` — `build_windows.ps1`, `fetch_dependencies.py`, `assemble_dist.py`,
  `run_checks.py` and the checks it runs, asset generators/builders
  (`build_*`, `gen_*`), `weapon_menu_renamer/`, `star_catalog/`.
* `tests/` — C unit tests compiled by their `tools/check_*.py` drivers.
