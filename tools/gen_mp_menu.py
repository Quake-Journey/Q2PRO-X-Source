#!/usr/bin/env python3
"""Generate the simplified Multiplayer standalone menu q2pro-x-mp.menu2.

Q2PRO-X 1.5 (TZ 2026-07-06). Guided mode loads exactly ONE standalone menu
file, so the multiplayer profile file must be self-contained: it needs every
script-defined submenu it references. Rather than hand-maintain a second copy,
this generator reads src/client/ui/q2pro-x.menu2 and replaces ONLY the three
root blocks `main`, `game`, `options` with shorter multiplayer-focused roots,
keeping every other block (all submenus, including the full g_config with its
menu-profile + global-AVFX-disable rows) verbatim. Re-run after editing
q2pro-x.menu2 so the MP file stays in sync.

Usage:  python tools/gen_mp_menu.py
Writes: src/client/ui/q2pro-x-mp.menu2
"""
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SRC = os.path.join(ROOT, "src", "client", "ui", "q2pro-x.menu2")
DST = os.path.join(ROOT, "src", "client", "ui", "q2pro-x-mp.menu2")

# The three replacement root blocks (multiplayer-focused), each including its
# terminating `end`. Adapted from doc/archive/misc/menu_draft_2026-07-06_q2prox_multiplayer_menu.menu2.
MP_MAIN = '''begin main
    plaque m_main_plaque m_main_logo

    section --name-ru "Сетевая игра" "Multiplayer"
    action --q2prox --status "OpenTDM-X duel bots: local play, active-server settings and saved sessions." --status-ru "Дуэльные боты OpenTDM-X: локальная игра, настройки текущего сервера и сохранения." --name-ru "Боты OpenTDM-X..." "OpenTDM-X bots..." otx_menu
    action --status "Server browsers, favorites and direct/legacy join paths." --status-ru "Браузеры серверов, избранное и прямой/классический вход." --name-ru "Присоединиться..." "Join online..." pushmenu join_online
    action --q2prox --status "Q2PRO-X online tuning: laghax, movement, weapon predicts, visibility, timers, player profile, downloads and demos." --status-ru "Онлайн-настройки Q2PRO-X: laghax, движение, предикт оружия, видимость, таймеры, профиль игрока, загрузки и демо." --name-ru "Настройки онлайн-игры..." "Online play setup..." pushmenu j_online_setup
    action --q2prox --status "Live respawn timers for strategic items: manual and own-pickup timers with HUD/sound controls." --status-ru "Живые таймеры возрождения стратегических предметов: ручные и по своему подбору, с настройками HUD/звука." --name-ru "Таймеры предметов..." "Item respawn timers..." pushmenu q2prox_live_item_timers
    action --q2prox --status "Choose pickup icons and configure highlighting for items, weapons and players." --status-ru "Выбери значки предметов на карте и настрой подсветку предметов, оружия и игроков." --name-ru "Видимость и подсветка..." "Visibility & highlights..." pushmenu q2prox_vis

    section --name-ru "Игрок и сеть" "Player & Network"
    action --status "Built-in player setup with 3D model preview." --status-ru "Встроенная настройка игрока с 3D-превью модели." --name-ru "Настройка игрока" "Player setup" pushmenu players
    action --q2prox --status "Modern server browser scale, layout, filters and sources." --status-ru "Масштаб, раскладка, фильтры и источники современного браузера серверов." --name-ru "Браузер серверов..." "Server browser..." pushmenu q2prox_serverbrowser
    action --q2prox --status "Bandwidth, packet/update rates, async networking and auto UDP port." --status-ru "Канал, частоты пакетов/обновлений, async-сеть и авто UDP-порт." --name-ru "Сеть..." "Network..." pushmenu q2prox_advanced_network
    action --q2prox --status "Ready/vote/drop/follow binds and useful online commands." --status-ru "Бинды ready/vote/drop/follow и полезные сетевые команды." --name-ru "Команды и бинды..." "Commands & binds..." pushmenu q2prox_scripts

    section --name-ru "Медиа и система" "Media & System"
    action --status "Built-in demo browser for .dm2/.mvd2 playback." --status-ru "Встроенный браузер демок для воспроизведения .dm2/.mvd2." --name-ru "Демо" "Demos" pushmenu demos
    action --q2prox --status "Demo playback options, MVD director and overlay controls." --status-ru "Настройки воспроизведения демо, MVD director и overlay." --name-ru "Настройки демок..." "Demo options..." pushmenu q2prox_demoplayer
    action --status "Sound engine, volumes, OpenAL, HRTF and voice-chat submenus." --status-ru "Звуковой движок, громкости, OpenAL, HRTF и подменю voice-chat." --name-ru "Звук..." "Sound..." pushmenu g_sound
    action --status "Display mode, render scale, gamma, HDR, GL and renderer submenus." --status-ru "Режим экрана, масштаб рендера, гамма, HDR, GL и подменю рендера." --name-ru "Видео и экран..." "Video & display..." pushmenu g_video
    action --q2prox --status "One compact page with the primary startup and visual-system master switches." --status-ru "Одна компактная страница с главными переключателями запуска и визуальных систем." --name-ru "Основные мастеры настроек" "Primary settings masters" pushmenu q2prox_primary_masters
    action --q2prox --status "Open the main AVFX settings menu." --status-ru "Открывает главное меню настроек AVFX." --name-ru "AVFX..." "AVFX..." pushmenu q2prox_avfx
    action --q2prox --status "Choose colour appearance, AVFX, player contact, lighting or visibility presets." --status-ru "Общие цветовые темы, пресеты AVFX, контактов игрока, освещения и видимости." --name-ru "Пресеты..." "Presets..." pushmenu q2prox_presets
    action --q2prox --status "Open the online music player (PROMODJ): search, play, overlay." --status-ru "Открывает плеер онлайн-музыки (PROMODJ): поиск, воспроизведение и overlay." --name-ru "Онлайн музыка..." "Online music..." pushmenu q2prox_online_music
    action --q2prox --status "Full Q2PRO-X Config menu, including the menu-profile selector and global AVFX disable." --status-ru "Полное меню конфигов Q2PRO-X, включая выбор профиля меню и глобальное отключение AVFX." --name-ru "Конфиг и файлы..." "Config & files..." pushmenu g_config
    action --q2prox --status "Interface, HUD, controls, effects and system keys." --status-ru "Интерфейс и HUD, управление, эффекты и системные клавиши." --name-ru "Другие настройки..." "More settings..." pushmenu options
    action --q2prox --status "Menu behavior, language, font, scale, opacity, badges and hints." --status-ru "Поведение меню, язык, шрифт, масштаб, прозрачность, метки и хинты." --name-ru "Настройки меню..." "Menu settings..." pushmenu g_menu_settings
    action --q2prox --name-ru "Обновление Q2PRO-X..." --status "Check for client updates and read release notes." --status-ru "Проверить обновления клиента и прочитать изменения." "Q2PRO-X updates..." pushmenu q2prox_client_updates
    action --status "Cvar reference and diagnostic information." --status-ru "Справочник cvar и диагностическая информация." --name-ru "Помощь / о Q2PRO-X..." "Help / about Q2PRO-X..." pushmenu g_help

    section --name-ru "Система" "System"
    action --status "Quit the game." --status-ru "Выходит из игры." --name-ru "Выход" "Quit" quit
    blank
    pairs --q2prox --live --status "Interface language: Auto follows the Windows language; English and Russian are explicit choices. A separate game-menu language can override this choice for menus only." --status-ru "Язык интерфейса: Авто учитывает язык Windows; English и Русский задают язык явно. Отдельная настройка языка игрового меню может переопределить этот выбор только для меню." --name-ru "Язык интерфейса" --items-ru "Авто|English|Русский" "Interface language" cl_console_utf8_ru "Auto" -1 "English" 0 "Русский" 1
    action --q2prox --show-if "cl_boosty_link 1" --status "Opens boosty.to/quakejourney in your web browser. To hide this row: Config & Files, Boosty link in menus." --status-ru "Открывает boosty.to/quakejourney в браузере. Скрыть строку: Конфиг и файлы, Ссылка Boosty в меню." --name-ru "Поддержать проект на Boosty" "Support the project on Boosty" boosty_open
end'''

MP_GAME = '''begin game
    background #0000ff20
    style --compact
    action --q2prox --show-if "cl_menu_screen_picker 1" --status "Click a pickup, icon or model on the map to open Visibility & highlights. The crosshair, view weapon and HUD open their own settings. Esc goes back." --status-ru "Щёлкни по предмету, значку или модели на карте, чтобы открыть «Видимость и подсветка». У прицела, оружия в руках и HUD свои настройки. Esc возвращает в меню." --name-ru "Что на экране настроить?" "Pick a setting on screen" menu_pick_screen

    section --name-ru "Сетевая игра" "Multiplayer"
    action --q2prox --status "OpenTDM-X duel bots: local play, active-server settings and saved sessions." --status-ru "Дуэльные боты OpenTDM-X: локальная игра, настройки текущего сервера и сохранения." --name-ru "Боты OpenTDM-X..." "OpenTDM-X bots..." otx_menu
    action --status "Close the menu and return to the game." --status-ru "Закрывает меню и возвращает управление игре." --name-ru "Продолжить игру" "Resume game" forcemenuoff
    action --q2prox --name-ru "Обзор серверов..." --status "Modern Q2PRO-X server browser overlay." --status-ru "Современный overlay-браузер серверов Q2PRO-X." "Browse servers..." serverbrowser_open_modern
    action --status "Server browsers, favorites and direct/legacy join paths." --status-ru "Браузеры серверов, избранное и прямой/классический вход." --name-ru "Присоединиться..." "Join online..." pushmenu join_online
    action --q2prox --status "Q2PRO-X online tuning: laghax, movement, weapon predicts, visibility, item timers, player profile and downloads." --status-ru "Онлайн-настройки Q2PRO-X: laghax, движение, предикт оружия, видимость, таймеры, профиль игрока и загрузки." --name-ru "Настройки онлайн-игры..." "Online play setup..." pushmenu j_online_setup
    action --q2prox --status "Live respawn timers for strategic items." --status-ru "Живые таймеры возрождения стратегических предметов." --name-ru "Таймеры предметов..." "Item respawn timers..." pushmenu q2prox_live_item_timers
    action --q2prox --status "Choose pickup icons and configure highlighting for items, weapons and players." --status-ru "Выбери значки предметов на карте и настрой подсветку предметов, оружия и игроков." --name-ru "Видимость и подсветка..." "Visibility & highlights..." pushmenu q2prox_vis

    section --name-ru "Медиа и настройки" "Media & Settings"
    action --status "Built-in demo browser for .dm2/.mvd2 playback." --status-ru "Встроенный браузер демок для воспроизведения .dm2/.mvd2." --name-ru "Демо" "Demos" pushmenu demos
    action --q2prox --status "One compact page with the primary startup and visual-system master switches." --status-ru "Одна компактная страница с главными переключателями запуска и визуальных систем." --name-ru "Основные мастеры настроек" "Primary settings masters" pushmenu q2prox_primary_masters
    action --q2prox --status "Open the main AVFX settings menu." --status-ru "Открывает главное меню настроек AVFX." --name-ru "AVFX..." "AVFX..." pushmenu q2prox_avfx
    action --q2prox --status "Choose colour appearance, AVFX, player contact, lighting or visibility presets." --status-ru "Общие цветовые темы, пресеты AVFX, контактов игрока, освещения и видимости." --name-ru "Пресеты..." "Presets..." pushmenu q2prox_presets
    action --q2prox --status "Open the online music player (PROMODJ): search, play, overlay." --status-ru "Открывает плеер онлайн-музыки (PROMODJ): поиск, воспроизведение и overlay." --name-ru "Онлайн музыка..." "Online music..." pushmenu q2prox_online_music
    action --q2prox --status "Full Q2PRO-X Config menu, including the menu-profile selector and global AVFX disable." --status-ru "Полное меню конфигов Q2PRO-X, включая выбор профиля меню и глобальное отключение AVFX." --name-ru "Конфиг и файлы..." "Config & files..." pushmenu g_config
    action --q2prox --status "Interface, HUD, controls, effects and system keys." --status-ru "Интерфейс и HUD, управление, эффекты и системные клавиши." --name-ru "Другие настройки..." "More settings..." pushmenu options
    action --q2prox --status "Menu behavior, language, font, scale, opacity, badges and hints." --status-ru "Поведение меню, язык, шрифт, масштаб, прозрачность, метки и хинты." --name-ru "Настройки меню..." "Menu settings..." pushmenu g_menu_settings
    action --q2prox --name-ru "Обновление Q2PRO-X..." --status "Check for client updates and read release notes." --status-ru "Проверить обновления клиента и прочитать изменения." "Q2PRO-X updates..." pushmenu q2prox_client_updates
    action --status "Cvar reference and diagnostic information." --status-ru "Справочник cvar и диагностическая информация." --name-ru "Помощь / о Q2PRO-X..." "Help / about Q2PRO-X..." pushmenu g_help

    section --name-ru "Сеанс" "Session"
    action --status "Disconnect from the current server." --status-ru "Отключается от текущего сервера." --name-ru "Отключиться" "Disconnect" disconnect
    action --status "Quit the game." --status-ru "Выходит из игры." --name-ru "Выход" "Quit" quit
    blank
    action --q2prox --show-if "cl_boosty_link 1" --status "Opens boosty.to/quakejourney in your web browser. To hide this row: Config & Files, Boosty link in menus." --status-ru "Открывает boosty.to/quakejourney в браузере. Скрыть строку: Конфиг и файлы, Ссылка Boosty в меню." --name-ru "Поддержать проект на Boosty" "Support the project on Boosty" boosty_open
end'''

MP_OPTIONS = '''begin options
    action --q2prox --name-ru "Моё меню..." --status "Open your personal menus. Enable Edit My menus in Settings / Menu settings to create groups, add items with + or Insert, and organize their placement." --status-ru "Открыть личные меню. Для создания разделов, добавления через + или Insert и размещения включи «Редактировать моё меню» в Настройки / Настройки меню." "My menus..." pushmenu q2prox_personal
    title "Multiplayer Setup"
    title-ru "Настройка мультиплеера"
    style --no-compact

    section --name-ru "Сетевая игра" "Multiplayer"
    action --status "Server browsers, favorites and direct/legacy join paths." --status-ru "Браузеры серверов, избранное и прямой/классический вход." --name-ru "Присоединиться..." "Join online..." pushmenu join_online
    action --q2prox --status "Q2PRO-X online tuning: laghax, movement, weapon predicts, visibility, timers, player profile, downloads and demos." --status-ru "Онлайн-настройки Q2PRO-X: laghax, движение, предикт оружия, видимость, таймеры, профиль игрока, загрузки и демо." --name-ru "Настройки онлайн-игры..." "Online play setup..." pushmenu j_online_setup
    action --q2prox --status "Modern server browser scale, layout, filters and sources." --status-ru "Масштаб, раскладка, фильтры и источники современного браузера серверов." --name-ru "Браузер серверов..." "Server browser..." pushmenu q2prox_serverbrowser
    action --q2prox --status "Bandwidth, packet/update rates, async networking and auto UDP port." --status-ru "Канал, частоты пакетов/обновлений, async-сеть и авто UDP-порт." --name-ru "Сеть..." "Network..." pushmenu q2prox_advanced_network

    section --name-ru "HUD и видимость" "HUD & visibility"
    action --q2prox --status "Sizes, opacity, crosshair and panels." --status-ru "Размеры, прозрачность, прицел и панели." --name-ru "Интерфейс и HUD..." "Interface and HUD..." pushmenu g_interface
    action --q2prox --status "Configure the OpenTDM team HUD." --status-ru "Настройки командного HUD OpenTDM." --name-ru "Командный HUD..." "Team HUD..." pushmenu q2prox_opentdm_teamhud
    action --q2prox --status "Live item respawn timers." --status-ru "Живые таймеры возрождения предметов." --name-ru "Таймеры предметов..." "Item respawn timers..." pushmenu q2prox_live_item_timers
    action --q2prox --status "Choose pickup icons and configure highlighting for items, weapons and players." --status-ru "Выбери значки предметов на карте и настрой подсветку предметов, оружия и игроков." --name-ru "Видимость и подсветка..." "Visibility & highlights..." pushmenu q2prox_vis
    section --name-ru "Управление" "Controls"
    action --q2prox --status "Mouse, key bindings and weapons." --status-ru "Мышь, клавиши и оружие." --name-ru "Управление..." "Controls..." pushmenu g_controls
    action --q2prox --status "Ready/vote/drop/follow binds and useful online commands." --status-ru "Бинды ready/vote/drop/follow и полезные сетевые команды." --name-ru "Команды и бинды..." "Commands & binds..." pushmenu q2prox_scripts

    section --name-ru "Эффекты" "Effects"
    action --q2prox --status "Customize rocket and rail trails. Choose whose flashes, projectiles, trails and explosions to show." --status-ru "Настрой следы ракеты и рейла. Выбери, чьи вспышки, снаряды, следы и взрывы показывать." --name-ru "Эффекты оружия..." "Weapon effects..." pushmenu q2prox_weaponfx
    action --q2prox --status "Choose which particles and explosion sprites to show. Open Standard particles to change colours and toggle impact smoke." --status-ru "Включи частицы и спрайты взрывов. В «Стандартных частицах» можно менять цвета и выключить дым от попаданий." --name-ru "Частицы и видимость эффектов..." "Particles & effect visibility..." pushmenu g_particles

    section --name-ru "Демо и общение" "Demos & communication"
    action --q2prox --status "Demo browser settings." --status-ru "Настройки браузера демо." --name-ru "Браузер демо..." "Demo browser..." pushmenu q2prox_demobrowser
    action --q2prox --status "Demo playback options, MVD director and overlay controls." --status-ru "Настройки воспроизведения демо, MVD director и overlay." --name-ru "Настройки демок..." "Demo options..." pushmenu q2prox_demoplayer
    action --q2prox --status "Chat translation." --status-ru "Перевод сообщений чата." --name-ru "Переводчик консоли..." "Console translator..." pushmenu q2prox_console_translator
    section --name-ru "Видео и звук" "Video & audio"
    action --status "Display mode, render scale, gamma, HDR, GL and renderer submenus." --status-ru "Режим экрана, масштаб рендера, гамма, HDR, GL и рендер." --name-ru "Видео и экран..." "Video & display..." pushmenu g_video
    action --q2prox --status "Display and capture settings." --status-ru "Настройки вывода и захвата экрана." --name-ru "Вывод и захват экрана..." "Display and capture..." pushmenu q2prox_video
    action --q2prox --status "Configure output, volume, hit sound, spatial audio, voice chat and music." --status-ru "Настрой устройство вывода, громкость и звук попадания, пространственный звук, голосовой чат и музыку." --name-ru "Звук и акустика..." "Sound & acoustics..." pushmenu g_sound

    section --name-ru "Система" "System"
    action --q2prox --status "Full Q2PRO-X Config menu." --status-ru "Полное меню конфигов Q2PRO-X." --name-ru "Конфиг и файлы..." "Config & files..." pushmenu g_config
    action --q2prox --status "Menu behavior, language, font, scale, opacity, badges and hints." --status-ru "Поведение меню, язык, шрифт, масштаб, прозрачность, метки и хинты." --name-ru "Настройки меню..." "Menu settings..." pushmenu g_menu_settings
    action --q2prox --status "Block accidental system shortcuts only while this game window is active." --status-ru "Блокировка случайных системных сочетаний только при активном окне игры." --name-ru "Поведение системных клавиш..." "System key behavior..." pushmenu g_system_keys
    action --status "Cvar reference and diagnostics." --status-ru "Справочник cvar и диагностика." --name-ru "Помощь / о Q2PRO-X..." "Help / about Q2PRO-X..." pushmenu g_help
end'''

REPLACEMENTS = {"main": MP_MAIN, "game": MP_GAME, "options": MP_OPTIONS}

# Menus provided by the engine (code-built), not defined as `begin` blocks.
# pushmenu/command targets in the MP roots that resolve to these are OK.
CODE_BUILT = {
    "q2prox_personal",
    "players", "demos", "g_sound", "g_video", "g_help", "join_online",
}
# Non-menu commands used by the MP roots (not pushmenu targets).
KNOWN_COMMANDS = {"quit", "forcemenuoff", "disconnect", "serverbrowser_open_modern"}


def main():
    with open(SRC, "r", encoding="utf-8") as f:
        src = f.read()

    lines = src.split("\n")
    out = []
    i = 0
    replaced = set()
    defined_blocks = set()
    while i < len(lines):
        line = lines[i]
        m = re.match(r"^begin\s+(\S+)\s*$", line)
        if m and m.group(1) in REPLACEMENTS:
            name = m.group(1)
            # skip original block through its terminating `end`
            j = i + 1
            while j < len(lines) and lines[j].rstrip() != "end":
                j += 1
            out.append(REPLACEMENTS[name])
            replaced.add(name)
            defined_blocks.add(name)
            i = j + 1
            continue
        if m:
            defined_blocks.add(m.group(1))
        out.append(line)
        i += 1

    result = "\n".join(out)

    # Sanity: every root we intended to replace must have been present.
    missing_roots = set(REPLACEMENTS) - replaced
    if missing_roots:
        sys.stderr.write("gen_mp_menu: ERROR root block(s) not found in source: %s\n"
                         % ", ".join(sorted(missing_roots)))
        return 1

    # Collect the whole set of blocks defined in the output (all submenus kept).
    for m in re.finditer(r"^begin\s+(\S+)\s*$", result, re.M):
        defined_blocks.add(m.group(1))

    # Verify every pushmenu target used by the MP roots exists as a block here
    # or is a known code-built menu (self-containment check per the TZ).
    problems = []
    for name in REPLACEMENTS:
        for tgt in re.findall(r"pushmenu\s+(\S+)", REPLACEMENTS[name]):
            if tgt not in defined_blocks and tgt not in CODE_BUILT:
                problems.append("%s -> pushmenu %s (not a block, not code-built)" % (name, tgt))
    if problems:
        sys.stderr.write("gen_mp_menu: ERROR unresolved MP-root pushmenu target(s):\n")
        for p in problems:
            sys.stderr.write("  " + p + "\n")
        return 1

    header = ("// AUTO-GENERATED by tools/gen_mp_menu.py from q2pro-x.menu2 — DO NOT EDIT BY HAND.\n"
              "// Q2PRO-X 1.5 simplified Multiplayer standalone menu profile (cl_q2prox_menu_profile multiplayer).\n"
              "// Only the main/game/options root blocks differ from q2pro-x.menu2; every submenu\n"
              "// (including the full g_config) is copied verbatim so the file is self-contained.\n"
              "// Re-run tools/gen_mp_menu.py after editing q2pro-x.menu2.\n\n")

    with open(DST, "w", encoding="utf-8", newline="\n") as f:
        f.write(header + result)

    print("gen_mp_menu: wrote %s (%d bytes), roots replaced: %s"
          % (DST, len(header + result), ", ".join(sorted(replaced))))
    return 0


if __name__ == "__main__":
    sys.exit(main())
