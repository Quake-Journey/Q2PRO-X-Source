project('q2pro', 'c', 'cpp',
  license: 'GPL-2.0-or-later',
  version: run_command(find_program('python3'), 'version.py', check: true).stdout().strip(),
  meson_version: '>= 0.59.0',
  default_options: [
    'c_std=c11',
    'cpp_std=c++17',
    'buildtype=debugoptimized',
  ],
)

common_src = [
  'src/common/bsp.c',
  'src/common/cmd.c',
  'src/common/cmodel.c',
  'src/common/common.c',
  'src/common/crc.c',
  'src/common/cvar.c',
  'src/common/q2prox_cmd_catalog.c',
  'src/common/q2px_otx_control.c',
  'src/common/q2prox_config_ownership.c',
  # Which logical CPUs are the fast ones. AVFX's job pool and the map
  # generator both ask, and one detection with two readers is the only
  # arrangement in which they cannot disagree about what a P-core is.
  'src/common/q2prox_cpu_topology.c',
  'src/common/q2prox_session_only.c',
  'src/common/q2prox_session_only_registry.c',
  'src/common/q2prox_modcfg_catalog.c',
  'src/common/q2prox_modcfg_runtime.c',
  'src/common/q2prox_obituary.c',
  'src/common/q2prox_snake_combat_policy.c',
  'src/common/q2prox_snake_life.c',
  'src/common/q2prox_surface_topology.c',
  'src/common/error.c',
  'src/common/field.c',
  'src/common/fifo.c',
  'src/common/files.c',
  'src/common/hash_map.c',
  'src/common/math.c',
  'src/common/mdfour.c',
  'src/common/msg.c',
  'src/common/net/chan.c',
  'src/common/net/net.c',
  'src/common/pmove/common.c',
  'src/common/pmove/new.c',
  'src/common/pmove/old.c',
  'src/common/prompt.c',
  'src/common/sizebuf.c',
  'src/common/utils.c',
  'src/common/zone.c',
  'src/shared/shared.c',
]

client_src = [
  'src/client/opentdm_x.c',
  'src/client/otx_archive.c',
  'src/client/otx_schedule.c',
  'src/client/otx_host.c',
  'src/client/otx_json.c',
  'src/client/otx_session.c',
  'src/client/otx_update.c',
  'src/client/ascii.c',
  'src/client/avfx.c',
  'src/client/avfx_black_hole_consumption.c',
  'src/client/avfx_black_hole_capture.c',
  'src/client/avfx_black_hole_surface_lift.c',
  'src/client/avfx_contact.c',
  'src/client/avfx_contact_core.c',
  'src/client/avfx_contact_fixture.c',
  'src/client/avfx_contact_material.c',
  'src/client/avfx_contact_preset.c',
  'src/client/lighting_preset.c',
  'src/client/visibility_preset.c',
  'src/client/avfx_stain_receiver.c',
  'src/client/avfx_surface_materials.c',
  'src/client/avfx_surface_coverings.c',
  'src/client/avfx_surface_volumes.c',
  'src/client/avfx_surface_drawing.c',
  'src/client/avfx_jobs.c',
  'src/client/avfx_mirror_surfaces.c',
  'src/client/avfx_preset_generator.c',
  'src/client/avfx_preset_generator_core.c',
  'src/client/avfx_surface_field.c',
  'src/client/avfx_surface_inventory.c',
  'src/client/avfx_surface_objects.c',
  'src/client/avfx_surface_foliage.c',
  'src/shared/surface_foliage.c',
  'src/client/console.c',
  'src/client/cvar_browser.c',
  'src/client/cvar_browser_registry.c',
  'src/client/cvar_browser_search.c',
  'src/client/cvar_browser_state.c',
  'src/client/demo.c',
  'src/client/demo_browser.c',
  'src/client/demo_browser_state.c',
  'src/client/demo_index.c',
  'src/client/demo_library.c',
  'src/client/demo_library_query.c',
  'src/client/demo_match_facts.c',
  'src/client/demo_offline_decoder.c',
  'src/client/demo_scoreboard.c',
  'src/client/game_stats_fixture.c',
  'src/client/game_stats_intro.c',
  'src/client/game_stats_layout.c',
  'src/client/game_stats_overlay.c',
  'src/client/q2prox_textfield.c',
  'src/client/q2prox_text_echo.c',
  'src/client/demo_player_overlay.c',
  'src/client/demo_playlist.c',
  'src/client/download.c',
  'src/client/effects.c',
  'src/client/emissive_lights.c',
  'src/client/entities.c',
  'src/client/ghost.c',
  'src/client/vis_items.c',
  'src/client/item_jelly.c',
  'src/client/model_group.c',
  'src/client/predict_player.c',
  'src/client/input.c',
  'src/client/keys.c',
  'src/client/laghax.c',
  'src/client/locs.c',
  'src/client/main.c',
  'src/client/connect_resolver.c',
  'src/client/reconnect_history.c',
  'src/client/own_hit_filter_core.c',
  'src/client/q2prox_legacy_migration.c',
  'src/client/q2prox_modcfg.c',
  'src/client/mod_skin_override.c',
  'src/client/player_appearance.c',
  'src/client/net_autoport.c',
  'src/client/network_god.c',
  'src/client/network_god_core.c',
  'src/client/network_god_guidance.c',
  'src/client/network_god_hostnet.c',
  'src/client/network_god_guardian.c',
  'src/client/network_god_jitter.c',
  'src/client/network_god_lab.c',
  'src/client/network_god_overlay.c',
  'src/client/network_god_report.c',
  'src/client/wgl_hdr_transition.c',
  'src/client/wgl_hdr_transition_core.c',
  'src/client/modhelp.c',
  'src/client/mod_ui.c',
  'src/common/q2prox_mod_ui.c',
  'src/client/q2prox_modscan.c',
  'src/client/mvd_nextfrag.c',
  'src/client/demo_analytics.c',
  'src/client/demo_item_timers.c',
  'src/client/live_item_timers.c',
  'src/client/live_item_timer_auth.c',
  'src/client/live_item_timer_auth_protocol.c',
  'src/client/opentdm_team_hud.c',
  'src/client/perf_budget_hud.c',
  'src/client/esports.c',
  'src/client/online_music.c',
  'src/client/music_visualizer.c',
  'src/client/menu_colors.c',
  'src/client/appearance_preset.c',
  'src/client/health_ambient.c',
  'src/client/sound/health_ambient_audio.c',
  'src/client/online_music_promodj.c',
  'src/client/online_music_overlay.c',
  'src/client/sound/online_music_stream.c',
  'src/client/serverbrowser.c',
  'src/client/q2servers_cache.c',
  'src/client/q2servers_cache_codec.c',
  'src/client/newfx.c',
  'src/client/parse.c',
  'src/client/ping_adaptation.c',
  'src/client/ping_adaptation_core.c',
  'src/client/post_avfx_perf.c',
  'src/client/precache.c',
  'src/client/predict.c',
  'src/client/refresh.c',
  'src/client/screen.c',
    'src/client/arena_hud.c',
  'src/client/crosshair_design.c',
  'src/client/crosshair_target.c',
  'src/client/server_timing.c',
  'src/client/server_timing_core.c',
  'src/client/remote_player_lerp.c',
  'src/client/sound/main.c',
  'src/client/sound/mem.c',
  'src/client/q2prox_cvar_info.c',
  'src/client/q2prox_view_sway.c',
  'src/client/q2prox_cvar_info_q2pro.c',
  'src/client/q2prox_cvar_info_q2prox.c',
  'src/client/q2prox_particle_family.c',
  'src/client/q2prox_particle_fixture.c',
  'src/client/q2prox_pickup_icons.c',
  'src/client/frag_feed.c',
  'src/client/trail_fx.c',
  'src/client/q2prox_sp_geo_deform_bridge.c',
  'src/client/q2prox_sp_monster_variants.c',
  'src/client/q2prox_sp_snake_combat_bridge.c',
  'src/client/ru_input.c',
  'src/client/translate.c',
  'src/client/overlay_window.c',
  'src/client/console_chat_translate.c',
  'src/client/console_translate_overlay.c',
  'src/client/voicechat.c',
  'src/client/voicechat_lk.cpp',
  'src/client/tent.c',
  'src/client/hitsound.c',
  'src/client/view.c',
  'src/client/vwep.c',
  'src/client/weaponfx.c',
  'src/common/async.c',
  'src/server/bots.c',
  'src/server/opentdm_x.c',
  'src/server/commands.c',
  'src/server/entities.c',
  'src/server/game.c',
  'src/server/init.c',
  'src/server/main.c',
  'src/server/send.c',
  'src/server/user.c',
  'src/server/world.c',
  'src/shared/m_flash.c',
]

ui_src = [
  'src/client/console_font.c',
    'src/client/custom_font.c',
  'src/client/interface_font.c',
  'src/client/ui/avfx_preset_confirm.c',
  'src/client/ui/modcfg_presets.c',
  'src/client/ui/demos.c',
  'src/client/ui/menu.c',
  'src/client/ui/menu_book.c',
  'src/client/ui/menu_weather.c',
  'src/client/ui/menu_holidays.c',
  'src/client/ui/menu_choice.c',
  'src/client/ui/menu_favorites.c',
  'src/client/ui/menu_visual.c',
  'src/client/ui/menu_search.c',
  'src/client/ui/mods.c',
  'src/client/ui/otx_menu.c',
  'src/client/ui/otx_update_dialog.c',
  'src/client/ui/coverings_picker.c',
  'src/client/ui/menu_font.c',
    'src/client/ui/menu_font_native.c',
    'src/client/ui/menu_font_picker.c',
  'src/client/ui/q2prox_music_buttons.c',
  'src/client/ui/mapgen_notice.c',
  'src/client/ui/network_god_confirm.c',
  'src/client/ui/playerconfig.c',
  'src/client/ui/playermodels.c',
  'src/client/ui/script.c',
  'src/client/ui/servers.c',
  'src/client/ui/ui.c',
  'src/client/ui/voicemic.c',
  'src/client/ui/sounddriver.c',
  'src/client/ui/vis_player_models.c',
  'src/client/ui/player_appearance.c',
  'src/client/ui/personal_menu_store.c',
  'src/client/ui/personal_menus.c',
  'src/client/ui/demo_analytics_colors.c',
  'src/client/ui/demo_item_timer_colors.c',
]

refresh_src = [
  'src/refresh/avfx_grass.c',
  'src/refresh/avfx_foliage.c',
  'src/refresh/avfx_object_shadows.c',
  'src/refresh/avfx_surface_snakes.c',
  'src/refresh/draw.c',
  'src/refresh/hq2x.c',
  'src/refresh/images.c',
  'src/refresh/legacy.c',
  'src/refresh/main.c',
  'src/refresh/bloom.c',
  'src/refresh/mesh.c',
  'src/refresh/models.c',
  'src/refresh/q2prox_sp_geo_deform.c',
  'src/refresh/q2prox_bsp_tess.c',
  'src/refresh/qgl.c',
  'src/refresh/shader.c',
  'src/refresh/sky.c',
  'src/refresh/state.c',
  'src/refresh/surf.c',
  'src/refresh/tess.c',
  'src/refresh/texture.c',
  'src/refresh/vis_highlight_composer.c',
  'src/refresh/world.c',
  'src/refresh/world_style.c',
  'src/refresh/item_pose.c',
  'src/refresh/item_pose_math.c',
  'src/refresh/avfx_black_hole.c',
  'src/refresh/avfx_black_hole_consumption.c',
  'src/refresh/avfx_contact.c',
  'src/refresh/avfx_contact_geo_cache.c',
  'src/refresh/avfx_contact_wound_batch.c',
  'src/refresh/avfx_liquid_planar.c',
  'src/refresh/gl_gpu_query_ring.c',
  'src/refresh/avfx_black_hole_surface_lift.c',
  'src/refresh/avfx_planet_reflection.c',
  'src/refresh/avfx_mirror_surfaces.c',
  'src/refresh/avfx_surface_materials.c',
  'src/refresh/avfx_surface_volumes.c',
]

server_src = [
  'src/client/null.c',
  'src/server/bots.c',
  'src/server/opentdm_x.c',
  'src/server/commands.c',
  'src/server/entities.c',
  'src/server/game.c',
  'src/server/init.c',
  'src/server/main.c',
  'src/server/send.c',
  'src/server/user.c',
  'src/server/world.c',
]

game_src = [
  'src/common/q2prox_snake_combat_policy.c',
  'src/game/g_ai.c',
  'src/game/g_chase.c',
  'src/game/g_cmds.c',
  'src/game/g_combat.c',
  'src/game/g_func.c',
  'src/game/g_items.c',
  'src/game/g_main.c',
  'src/game/g_misc.c',
  'src/game/g_monster.c',
  'src/game/g_phys.c',
  'src/game/g_ptrs.c',
  'src/game/g_save.c',
  'src/game/g_spawn.c',
  'src/game/g_svcmds.c',
  'src/game/q2prox_sp_free_world.c',
  'src/game/q2prox_sp_mutator.c',
  'src/game/q2prox_sp_snake_combat.c',
  'src/game/g_target.c',
  'src/game/g_trigger.c',
  'src/game/g_turret.c',
  'src/game/g_utils.c',
  'src/game/g_weapon.c',
  'src/game/m_actor.c',
  'src/game/m_berserk.c',
  'src/game/m_boss2.c',
  'src/game/m_boss31.c',
  'src/game/m_boss32.c',
  'src/game/m_boss3.c',
  'src/game/m_brain.c',
  'src/game/m_chick.c',
  'src/game/m_flipper.c',
  'src/game/m_float.c',
  'src/game/m_flyer.c',
  'src/game/m_gladiator.c',
  'src/game/m_gunner.c',
  'src/game/m_hover.c',
  'src/game/m_infantry.c',
  'src/game/m_insane.c',
  'src/game/m_medic.c',
  'src/game/m_move.c',
  'src/game/m_mutant.c',
  'src/game/m_parasite.c',
  'src/game/m_soldier.c',
  'src/game/m_supertank.c',
  'src/game/m_tank.c',
  'src/game/p_client.c',
  'src/game/p_hud.c',
  'src/game/p_trail.c',
  'src/game/p_view.c',
  'src/game/p_weapon.c',
  'src/shared/m_flash.c',
  'src/shared/shared.c',
]

cc = meson.get_compiler('c')

win32 = host_machine.system() == 'windows'
x86 = host_machine.cpu_family() == 'x86'

cpuremap = {
  'x86': win32 ? 'x86' : 'i386',
  'aarch64': 'arm64',
}

cpu = host_machine.cpu_family()
if cpu in cpuremap
  cpu = cpuremap[cpu]
endif

if win32
  sys = cpu.endswith('64') ? 'Win64' : 'Win32'
else
  sys = host_machine.system()
  if sys.endswith('bsd')
    sys = sys.substring(0, -3) + sys.substring(-3).to_upper()
  endif
  sys = sys[0].to_upper() + sys.substring(1)
endif

datadir = '.'
libdir = '.'
homedir = ''

system_wide = not win32 and get_option('system-wide')
if system_wide
  datadir = get_option('prefix') / get_option('datadir') / meson.project_name()
  libdir = get_option('prefix') / get_option('libdir') / meson.project_name()
  homedir = get_option('homedir')
endif

common_args = ['-DHAVE_CONFIG_H']
if win32
  common_args += '-D_USE_MATH_DEFINES'
else
  common_args += '-D_GNU_SOURCE'
endif

engine_args = []
if win32
  engine_args += '-D_WIN32_WINNT=0x0601'
endif

common_link_args = []
exe_link_args = []
dll_link_args = []

if cc.get_argument_syntax() == 'gcc'
  if x86
    add_global_arguments('-msse2', '-mfpmath=sse', language: 'c')
  endif

  test_args = [
    '-Werror=vla',
    '-Wformat-security',
    '-Wno-microsoft-anon-tag',
    '-Wpointer-arith',
    '-Wstrict-prototypes',
    '-fms-extensions',
    '-fno-math-errno',
    '-fno-trapping-math',
    '-fsigned-char',
  ]

  common_args += cc.get_supported_arguments(test_args)
  engine_args += cc.get_supported_arguments(['-Wmissing-prototypes'])

  if win32
    common_args += '-D__USE_MINGW_ANSI_STDIO=1'
    common_link_args += '-Wl,--nxcompat,--dynamicbase'

    if cpu == 'x86_64'
      exe_link_args += '-Wl,--high-entropy-va,--image-base=0x140000000'
      dll_link_args += '-Wl,--high-entropy-va,--image-base=0x180000000'
    endif

    dll_link_args += '-static-libgcc'

    # Strip debug info at link time (release builds). Saves ~20 MB on
    # Q2PRO-X.exe once the LiveKit static libs are linked in.
    if get_option('buildtype') == 'release' or get_option('buildtype') == 'debugoptimized'
      exe_link_args += '-Wl,-s'
      dll_link_args += '-Wl,-s'
    endif
  endif
elif cc.get_id() == 'msvc'
  common_args += ['/wd4146', '/wd4244', '/wd4305']
endif

add_project_arguments(common_args, language: 'c')
add_project_link_arguments(common_link_args, language: 'c')

config = configuration_data()
config.set10('USE_MAPGEN', get_option('mapgen'))

texture_formats = []

fallback_opt = ['default_library=static']

zlib = dependency('zlib',
  fallback:        'zlib-ng',
  required:        get_option('zlib'),
  default_options: fallback_opt + [ 'tests=disabled', 'zlib-compat=true', 'force-sse2=true' ],
)

if not zlib.found()
  warning('zlib not found, client will be unable to connect to protocol 35 servers')
endif

png = dependency('libpng',
  version:         '>= 1.6.11',
  required:        get_option('libpng'),
  default_options: fallback_opt,
)
if png.found()
  texture_formats += 'png'
endif

config.set10('USE_ZLIB', zlib.found())
config.set10('USE_PNG', png.found())

curl = dependency('libcurl',
  version:         '>= 7.68.0',
  required:        get_option('libcurl'),
  default_options: fallback_opt,
)

if curl.found()
  client_src += [
    'src/client/http.c',
    'src/client/http_progress_core.c',
  ]
  config.set10('USE_CURL', true)
endif

sdl2 = dependency('sdl2', required: get_option('sdl2'))
if sdl2.found()
  client_src += 'src/unix/video/sdl.c'
  config.set('USE_SDL', 'USE_CLIENT')
endif

common_deps = [zlib]
client_deps = [png, curl, sdl2]
server_deps = []
game_deps = [zlib]

jpeg = dependency('libjpeg',
  required:        get_option('libjpeg'),
  default_options: fallback_opt + [ 'jpeg-turbo=disabled', 'tests=disabled' ]
)
if jpeg.found()
  if jpeg.type_name() == 'internal'
    has_rgba = true
  else
    has_rgba = cc.has_header_symbol('jpeglib.h', 'JCS_EXT_RGBA',
      prefix:       '#include <stdio.h>',
      dependencies: jpeg,
      required:     get_option('libjpeg'))
  endif
  if has_rgba
    client_deps += jpeg
    texture_formats += 'jpg'
    config.set10('USE_JPG', true)
  endif
endif

if get_option('tga')
  texture_formats += 'tga'
endif

openal = dependency('openal',
  version:         '>= 1.18.0',
  required:        get_option('openal'),
  default_options: fallback_opt,
)
if openal.found()
  client_src += [ 'src/client/sound/al.c', 'src/client/sound/qal.c', 'src/client/sound/qal_bridge.c' ]
  client_deps += openal.partial_dependency(compile_args: true, includes: true)
  config.set10('USE_OPENAL', true)
endif

# require FFmpeg >= 5.1.3
avcodec_opt = get_option('avcodec')
ffmpeg_root = get_option('ffmpeg-root')
ffmpeg_deps = []
have_ffmpeg = false

if not avcodec_opt.disabled()
  # 1) standard pkg-config / system lookup (required:false so we can fall back
  #    to a portable root when the env has no pkg-config / no system FFmpeg).
  avcodec = dependency('libavcodec', version: '>= 59.37.100', required: false)
  avformat = dependency('libavformat', version: '>= 59.27.100', required: false)
  avutil = dependency('libavutil', version: '>= 57.28.100', required: false)
  swresample = dependency('libswresample', version: '>= 4.7.100', required: false)
  swscale = dependency('libswscale', version: '>= 6.7.100', required: false)
  if avcodec.found() and avformat.found() and avutil.found() and swresample.found() and swscale.found()
    ffmpeg_deps = [avcodec, avformat, avutil, swresample, swscale]
    have_ffmpeg = true
  endif

  # 2) portable-root fallback (TZ 2026-06-12 online music). The package ships
  #    headers + MinGW import libs + DLLs but no .pc, and this env has no
  #    pkg-config; discover directly under ffmpeg-root\{include,lib}.
  if not have_ffmpeg and ffmpeg_root != ''
    ffmpeg_incdir = ffmpeg_root / 'include'
    ffmpeg_libdir = ffmpeg_root / 'lib'
    fav = [
      cc.find_library('avcodec',    dirs: [ffmpeg_libdir], required: false),
      cc.find_library('avformat',   dirs: [ffmpeg_libdir], required: false),
      cc.find_library('avutil',     dirs: [ffmpeg_libdir], required: false),
      cc.find_library('swresample', dirs: [ffmpeg_libdir], required: false),
      cc.find_library('swscale',    dirs: [ffmpeg_libdir], required: false),
    ]
    fav_ok = fav[0].found() and fav[1].found() and fav[2].found() and fav[3].found() and fav[4].found()
    fav_hdr = cc.has_header('libavcodec/avcodec.h', args: ['-I' + ffmpeg_incdir])
    fav_major = '0'
    if fav_ok and fav_hdr
      ver = cc.get_define('LIBAVCODEC_VERSION_MAJOR',
                          prefix: '#include <libavcodec/version.h>',
                          args: ['-I' + ffmpeg_incdir])
      if ver != ''
        fav_major = ver
      endif
    endif
    if fav_ok and fav_hdr and fav_major.to_int() >= 59
      ffmpeg_deps = [declare_dependency(compile_args: ['-I' + ffmpeg_incdir], dependencies: fav)]
      have_ffmpeg = true
      message('online music: using portable FFmpeg root ' + ffmpeg_root + ' (libavcodec major ' + fav_major + ')')
    elif avcodec_opt.enabled()
      error('ffmpeg-root set but FFmpeg libs/headers/version not usable under ' + ffmpeg_root)
    endif
  endif

  if avcodec_opt.enabled() and not have_ffmpeg
    error('avcodec=enabled but FFmpeg not found; set -Dffmpeg-root=<portable FFmpeg root>')
  endif
endif

if have_ffmpeg
  client_src += ['src/client/cin.c', 'src/client/sound/ogg.c',
                 'src/client/sound/startup_intro_pack.c']
  client_deps += ffmpeg_deps
  config.set10('USE_AVCODEC', true)
endif

if win32
  subdir('src/windows')
else
  subdir('src/unix')
endif

if get_option('client-gtv')
  client_src += 'src/client/gtv.c'
  config.set10('USE_CLIENT_GTV', true)
endif

if get_option('client-ui')
  client_src += ui_src
  config.set10('USE_UI', true)
  if system_wide
    install_data('src/client/ui/q2pro.menu', install_dir: datadir / get_option('base-game'))
  endif
endif

if get_option('software-sound').require(win32 or sdl2.found()).allowed()
  client_src += 'src/client/sound/dma.c'
  client_src += 'src/client/sound/resample.c'
  if sdl2.found()
    client_src += 'src/unix/sound/sdl.c'
  endif
  config.set10('USE_SNDDMA', true)
elif not openal.found()
  warning('Neither software sound nor OpenAL enabled, this is not supported')
endif

if get_option('anticheat-server')
  server_src += 'src/server/ac.c'
  config.set('USE_AC_SERVER', 'USE_SERVER')
endif

if get_option('mvd-server')
  common_src += 'src/server/mvd.c'
  config.set10('USE_MVD_SERVER', true)
endif

if get_option('mvd-client')
  common_src += [
    'src/server/mvd/client.c',
    'src/server/mvd/game.c',
    'src/server/mvd/parse.c'
  ]
  config.set10('USE_MVD_CLIENT', true)
endif

if get_option('save-games')
  common_src += 'src/server/save.c'
  config.set10('USE_SAVEGAMES', true)
endif

if get_option('system-console')
  if not win32
    common_src += 'src/unix/tty.c'
  endif
  config.set10('USE_SYSCON', true)
endif

if get_option('tests')
  common_src += 'src/common/tests.c'
  config.set10('USE_TESTS', true)
endif

if get_option('debug')
  refresh_src += 'src/refresh/debug.c'
endif
# Q2PRO-X AVFX Perf P3G-fix5 2026-05-11 — debug.c stays
# debug-only because its prototypes clash with the
# gl.h !USE_DEBUG macro stubs.  The rain-flow debug overlay
# routes through `V_AddAvfxOverlay` with bright debug colours
# instead, so release builds keep getting the visual without
# pulling in the debug-build-only R_AddDebug* API.

if get_option('game-abi-hack').require(x86 and cc.get_id() == 'gcc' and cc.has_argument('-mstackrealign')).allowed()
  config.set10('USE_GAME_ABI_HACK', true)
  engine_args += '-mstackrealign'
endif

# LiveKit C++ SDK (built from source into deps/lk-sdk-build with GCC 14)
lk_inc = include_directories(
  'deps/client-sdk-cpp/include',
)
lk_build = meson.current_source_dir() / 'deps/lk-sdk-build/build'
lk_absl = lk_build / '_deps/absl-build/absl'
lk_pb = lk_build / '_deps/protobuf-build'
lk_link_args = [
  '-L' + lk_absl / 'base',
  '-L' + lk_absl / 'container',
  '-L' + lk_absl / 'crc',
  '-L' + lk_absl / 'debugging',
  '-L' + lk_absl / 'flags',
  '-L' + lk_absl / 'hash',
  '-L' + lk_absl / 'log',
  '-L' + lk_absl / 'numeric',
  '-L' + lk_absl / 'profiling',
  '-L' + lk_absl / 'random',
  '-L' + lk_absl / 'status',
  '-L' + lk_absl / 'strings',
  '-L' + lk_absl / 'synchronization',
  '-L' + lk_absl / 'time',
  '-L' + lk_absl / 'types',
  '-L' + lk_pb,
  '-L' + lk_pb / 'third_party/utf8_range',
  '-Wl,--start-group',
  lk_build / 'liblivekit.a',
  lk_build / 'liblivekit_proto.a',
  lk_build / '_deps/spdlog-build/libspdlog.a',
  '-lprotobuf',
  '-lutf8_range', '-lutf8_validity',
  '-labsl_log_internal_check_op', '-labsl_log_internal_message',
  '-labsl_log_internal_nullguard', '-labsl_log_internal_format',
  '-labsl_log_internal_log_sink_set', '-labsl_log_sink',
  '-labsl_log_globals', '-labsl_log_entry', '-labsl_log_severity',
  '-labsl_log_internal_conditions', '-labsl_log_internal_globals',
  '-labsl_log_internal_proto', '-labsl_log_internal_fnmatch',
  '-labsl_vlog_config_internal', '-labsl_log_flags',
  '-labsl_log_initialize', '-labsl_die_if_null',
  '-labsl_flags_parse', '-labsl_flags_reflection',
  '-labsl_flags_usage', '-labsl_flags_usage_internal',
  '-labsl_flags_internal', '-labsl_flags_marshalling',
  '-labsl_flags_config', '-labsl_flags_commandlineflag',
  '-labsl_flags_commandlineflag_internal',
  '-labsl_flags_private_handle_accessor', '-labsl_flags_program_name',
  '-labsl_strerror', '-labsl_examine_stack',
  '-labsl_stacktrace', '-labsl_symbolize',
  '-labsl_synchronization', '-labsl_graphcycles_internal',
  '-labsl_kernel_timeout_internal',
  '-labsl_time', '-labsl_time_zone', '-labsl_civil_time',
  '-labsl_str_format_internal', '-labsl_strings',
  '-labsl_strings_internal', '-labsl_string_view',
  '-labsl_cord', '-labsl_cord_internal',
  '-labsl_cordz_functions', '-labsl_cordz_info',
  '-labsl_cordz_handle', '-labsl_cordz_sample_token',
  '-labsl_crc32c', '-labsl_crc_cord_state',
  '-labsl_crc_internal', '-labsl_crc_cpu_detect',
  '-labsl_hash', '-labsl_city', '-labsl_low_level_hash',
  '-labsl_raw_hash_set', '-labsl_hashtablez_sampler',
  '-labsl_status', '-labsl_statusor', '-labsl_leak_check',
  '-labsl_raw_logging_internal', '-labsl_base',
  '-labsl_spinlock_wait', '-labsl_throw_delegate',
  '-labsl_malloc_internal', '-labsl_int128',
  '-labsl_debugging_internal', '-labsl_demangle_internal',
  '-labsl_exponential_biased', '-labsl_periodic_sampler',
  '-labsl_scoped_set_env', '-labsl_failure_signal_handler',
  '-labsl_random_distributions', '-labsl_random_seed_sequences',
  '-labsl_random_internal_pool_urbg', '-labsl_random_internal_randen',
  '-labsl_random_internal_randen_hwaes', '-labsl_random_internal_randen_hwaes_impl',
  '-labsl_random_internal_randen_slow', '-labsl_random_internal_platform',
  '-labsl_random_internal_seed_material', '-labsl_random_seed_gen_exception',
  '-labsl_bad_any_cast_impl', '-labsl_bad_optional_access',
  '-labsl_bad_variant_access',
  meson.current_source_dir() / 'deps/lk-sdk-build/livekit_ffi.dll.a',
  '-Wl,--end-group',
  '-lpthread',
  '-lws2_32', '-lcrypt32', '-lbcrypt', '-liphlpapi', '-ladvapi32',
  '-lsecur32', '-lwinmm', '-ldbghelp', '-luserenv',
  '-lntdll', '-lole32', '-lmsdmo',
]

# MAPGEN-1: the SEAM, which is what the client is allowed to have.
#
# The Controller owns the worker process - launching it, framing the
# conversation, cancelling it, reaping it - and the job state machine is what
# turns that into one terminal event per request. None of it builds a map:
# contract 5.3 keeps the generator in the other process, and the list below is
# the whole of what crosses back.
mapgen_seam_src = [
  'src/client/mapgen_client.c',
  'src/mapgen/mapgen_controller.c',
  'src/mapgen/mapgen_job.c',
  'src/mapgen/mapgen_ipc.c',
  # A recipe is a DOCUMENT - versioned, length-bounded, checksummed - and the
  # client reads one to rebuild a map from the record that travelled with it
  # rather than from whatever the menu currently says. It is not one of the
  # heavy owners contract 5.3 keeps out of the client: no parser, no
  # extractor, no generator, no validator, no compiler adapter comes with it.
  'src/mapgen/mapgen_recipe.c',
  'src/mapgen/mapgen_digest.c',
]
if get_option('mapgen')
  client_src += mapgen_seam_src
else
  # Only the no-op lifecycle seam; no controller, IPC or recipe reader.
  client_src += ['src/client/mapgen_client.c']
endif

# MAPGEN-1: the packaged helper and everything it owns.
#
# The client links NONE of this. The worker is a separate process by contract
# 5.3 - no client Z_*, no UI, no renderer state, no command buffer, no AVFX job
# pool - and keeping the source lists apart is how that stays true rather than
# how it is described.
mapgen_src = [
  'src/mapgen/mapgen_bsp.c',
  'src/mapgen/mapgen_trace.c',
  'src/mapgen/mapgen_digest.c',
  'src/mapgen/mapgen_geometry.c',
  'src/mapgen/mapgen_geometry_edit.c',
  'src/mapgen/mapgen_rooms.c',
  'src/mapgen/mapgen_bundle.c',
  'src/mapgen/mapgen_closure.c',
  'src/mapgen/mapgen_movers.c',
  'src/mapgen/mapgen_pmove.c',
  'src/mapgen/mapgen_reach.c',
  'src/mapgen/mapgen_certificate.c',
  'src/mapgen/mapgen_divergence.c',
  'src/mapgen/mapgen_generate.c',
  'src/mapgen/mapgen_compiler.c',
  'src/mapgen/mapgen_pipeline.c',
  # The per-edit transaction the pipeline IS above fidelity zero. It was
  # written after this list was last touched, so the worker did not link and
  # nothing said so until the whole chain was assembled here.
  'src/mapgen/mapgen_transaction.c',
  # Fidelity zero: the chain that invents a map out of what a corpus taught,
  # and everything it is built on. The pipeline calls it, so the worker links
  # it - a generator that could only be driven by hand was the reason F0 had
  # never been through the product's own gates.
  'src/mapgen/mapgen_synthesis.c',
  'src/mapgen/mapgen_architecture.c',
  'src/mapgen/mapgen_blueprint.c',
  'src/mapgen/mapgen_brush.c',
  'src/mapgen/mapgen_entities.c',
  'src/mapgen/mapgen_mapfile.c',
  'src/mapgen/mapgen_layout.c',
  'src/mapgen/mapgen_topology.c',
  'src/mapgen/mapgen_recipe.c',
  'src/mapgen/mapgen_mix.c',
  'src/mapgen/mapgen_random.c',
  'src/mapgen/mapgen_lineage.c',
  'src/mapgen/mapgen_training.c',
  'src/mapgen/mapgen_snapshot.c',
  'src/mapgen/mapgen_features.c',
  'src/mapgen/mapgen_wiring.c',
  'src/mapgen/mapgen_space.c',
  'src/mapgen/mapgen_genome.c',
  'src/common/pmove/old.c',
  'src/common/pmove/common.c',
]

faq_python = find_program('python3')
faq_source = run_command(faq_python, files('tools/build_cvar_faq.py'), meson.project_source_root(), '--locate', check: true).stdout().strip()
faq_header = custom_target('cvar-browser-faq',
  input: faq_source, output: 'q2prox_faq_data.h', depfile: 'q2prox_faq_data.d',
  command: [faq_python, '-X', 'utf8', '-B', files('tools/build_cvar_faq.py'), meson.project_source_root(),
            '--input', '@INPUT@', '--output', '@OUTPUT@', '--depfile', '@DEPFILE@'])
executable('Q2PRO-X', common_src, client_src, refresh_src, faq_header,
  dependencies:          common_deps + client_deps,
  include_directories:   ['inc', lk_inc],
  gnu_symbol_visibility: 'hidden',
  win_subsystem:         'windows,6.0',
  link_args:             exe_link_args + lk_link_args,
  c_args:                ['-DUSE_CLIENT=1', '-DUSE_REF=1', engine_args],
  install:               system_wide,
)

# The packaged helper. It links the frame codec and the MAPGEN modules and
# nothing else: no client, no renderer, no server. A console subsystem, because
# it is a worker and not a window.
if get_option('mapgen')
executable('q2pro-x-mapgen',
  ['src/mapgen_worker/main.c', 'src/mapgen_worker/host.c',
   'src/mapgen_worker/generate.c',
   'src/mapgen/mapgen_ipc.c'] + mapgen_src
  + ['src/shared/shared.c', 'src/common/math.c',
     # The same P-core detection AVFX uses: the compiler is given the
     # machine's fast cores rather than a number somebody guessed.
     'src/common/q2prox_cpu_topology.c'],
  # A snapshot is deflated, and the helper both writes and reads one now that
  # fidelity zero learns from it.
  dependencies:          [zlib],
  include_directories:   ['inc', 'src/mapgen'],
  gnu_symbol_visibility: 'hidden',
  win_subsystem:         'console,6.0',
  link_args:             exe_link_args,
  c_args:                ['-DUSE_CLIENT=0', '-DUSE_SERVER=0',
                          '-DUSE_NEW_GAME_API=0', engine_args],
  install:               system_wide,
)

endif

executable('q2proded', common_src, server_src,
  dependencies:          common_deps + server_deps,
  include_directories:   'inc',
  gnu_symbol_visibility: 'hidden',
  win_subsystem:         'console,6.0',
  link_args:             exe_link_args,
  c_args:                ['-DUSE_SERVER=1', engine_args],
  install:               system_wide,
)

# A crash report from a stripped DLL is an address and nothing else.  The map is
# a link-time side effect - the DLL is byte-identical with or without it - and it
# turns `gamex86_64 + 0x2f11` into `ai_charge + 0x11` without rebuilding anything.
game_link_args = dll_link_args + ['-Wl,-Map=gamex86_64.map']

shared_library('game' + cpu, game_src,
  name_prefix:           '',
  dependencies:          game_deps,
  include_directories:   'inc',
  gnu_symbol_visibility: 'hidden',
  link_args:             game_link_args,
  install:               system_wide,
  install_dir:           libdir / get_option('base-game'),
  override_options:      get_option('game-build-options'),
)

# Clean export: the independent OpenTDM-X bot module (server-mods/opentdm-x)
# is not part of this repository. The client keeps its OpenTDM-X integration
# (src/common/q2px_otx_control.c, bundle installer and menus).
if get_option('mapgen')
  error('The external MAPGEN generator is not part of this repository; configure with -Dmapgen=false')
endif

config.set('REVISION',            meson.project_version().substring(1).split('~')[0].to_int())
config.set_quoted('VERSION',      meson.project_version())
# The visible Q2PRO-X banner is a build identity, not a release-note constant.
# The canonical deploy script always reconfigures Meson, so derive the local
# calendar date at configure time instead of letting every test build inherit a
# stale hand-edited literal.
brand_build_date = run_command(
  find_program('python3'),
  '-c', 'import datetime; print(datetime.date.today().isoformat())',
  check: true,
).stdout().strip()
config.set_quoted('BRAND_VERSION',   '1.6.1 HF6 by ly, ' + brand_build_date)
config.set_quoted('BRAND_COMPANY',   'QuakeJourney')
config.set_quoted('BRAND_COPYRIGHT', 'Copyright © ' + brand_build_date.substring(0, 4) + ' QuakeJourney')
config.set_quoted('CPUSTRING',    cpu)
config.set_quoted('BUILDSTRING',  sys)
config.set_quoted('BASEGAME',     get_option('base-game'))
config.set_quoted('DEFGAME',      get_option('default-game'))
if not win32
  config.set_quoted('DATADIR',    datadir)
  config.set_quoted('LIBDIR',     libdir)
  config.set_quoted('HOMEDIR',    homedir)
endif
config.set_quoted('R_TEXTURE_FORMATS', ' '.join(texture_formats))
config.set_quoted('VID_GEOMETRY', get_option('vid-geometry'))
config.set_quoted('VID_MODELIST', get_option('vid-modelist'))

config.set10('USE_AUTOREPLY',     get_option('auto-reply'))
config.set10('USE_DEBUG',         get_option('debug'))
config.set10('USE_FPS',           get_option('variable-fps'))
config.set10('USE_GLES',          get_option('opengl-es1'))
config.set10('USE_ICMP',          get_option('icmp-errors').require(win32 or cc.has_header('linux/errqueue.h')).allowed())
config.set10('USE_MD3',           get_option('md3'))
config.set10('USE_MD5',           get_option('md5'))
config.set10('USE_PACKETDUP',     get_option('packetdup-hack'))
config.set10('USE_TGA',           get_option('tga'))
config.set10('USE_' + host_machine.endian().to_upper() + '_ENDIAN', true)

if host_machine.system() == 'darwin'
  config.set_quoted('DEFGLPROFILE', 'gl3.2')
elif get_option('opengl-es1')
  config.set_quoted('DEFGLPROFILE', 'es1')
else
  config.set_quoted('DEFGLPROFILE', '')
endif

# protocol extensions are always on
config.set10('USE_PROTOCOL_EXTENSIONS', true)

# new game API flag is *always on* for engine,
# and can be enabled here for game as well
if get_option('game-new-api')
  config.set10('USE_NEW_GAME_API', true)
endif

configure_file(output: 'config.h', configuration: config)

if system_wide
  summary({'datadir': datadir, 'libdir': libdir, 'homedir': homedir}, section: 'Directories')
endif

summary({
  'anticheat-server'   : config.get('USE_AC_SERVER', '') != '',
  'auto-reply'         : config.get('USE_AUTOREPLY', 0) != 0,
  'avcodec'            : config.get('USE_AVCODEC', 0) != 0,
  'client-gtv'         : config.get('USE_CLIENT_GTV', 0) != 0,
  'client-ui'          : config.get('USE_UI', 0) != 0,
  'debug'              : config.get('USE_DEBUG', 0) != 0,
  'game-abi-hack'      : config.get('USE_GAME_ABI_HACK', 0) != 0,
  'game-new-api'       : config.get('USE_NEW_GAME_API', 0) != 0,
  'icmp-errors'        : config.get('USE_ICMP', 0) != 0,
  'libcurl'            : config.get('USE_CURL', 0) != 0,
  'libjpeg'            : config.get('USE_JPG', 0) != 0,
  'libpng'             : config.get('USE_PNG', 0) != 0,
  'md3'                : config.get('USE_MD3', 0) != 0,
  'md5'                : config.get('USE_MD5', 0) != 0,
  'mvd-client'         : config.get('USE_MVD_CLIENT', 0) != 0,
  'mvd-server'         : config.get('USE_MVD_SERVER', 0) != 0,
  'openal'             : config.get('USE_OPENAL', 0) != 0,
  'packetdup-hack'     : config.get('USE_PACKETDUP', 0) != 0,
  'save-games'         : config.get('USE_SAVEGAMES', 0) != 0,
  'sdl2'               : config.get('USE_SDL', '') != '',
  'software-sound'     : config.get('USE_SNDDMA', 0) != 0,
  'system-console'     : config.get('USE_SYSCON', 0) != 0,
  'tests'              : config.get('USE_TESTS', 0) != 0,
  'tga'                : config.get('USE_TGA', 0) != 0,
  'variable-fps'       : config.get('USE_FPS', 0) != 0,
  'wayland'            : config.get('USE_WAYLAND', 0) != 0,
  'windows-crash-dumps': config.get('USE_DBGHELP', 0) != 0,
  'windows-egl'        : config.get('USE_WIN32EGL', 0) != 0,
  'windows-service'    : config.get('USE_WINSVC', '') != '',
  'x11'                : config.get('USE_X11', 0) != 0,
  'zlib'               : config.get('USE_ZLIB', 0) != 0,
  }, section: 'Features', bool_yn: true)
