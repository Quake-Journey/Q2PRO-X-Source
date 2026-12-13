#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Generate every SPRGB-1 particle-family surface from the ONE catalog.

Inputs
    tools/q2prox_particle_family_catalog.py     the catalog (source of truth)
    $Q2PROX_STOCK_PAK0 (stock Quake II baseq2/pak0.pak)    the canonical stock palette

Outputs
    src/client/q2prox_particle_families.inc      X-macro family table
    src/client/q2prox_particle_shade.inc         stock brightness LUT
    src/client/q2prox_cvar_info_particles.inc    bilingual cvar info
    src/client/ui/q2pro-x.menu2                  spliced generated regions
    src/client/ui/q2pro-x-mp.menu2               same regions (identical subtrees)
    doc/manifests/Q2PROX_PARTICLE_COVERAGE_MANIFEST.md   Coverage Manifest

One authored table drives the code, the menu rows and the hover tooltips, so a
row and its tooltip can never disagree and no registered cvar can be missing
from either (Hard Rule #26).

`--check-only` regenerates in memory and byte-compares.

Run: python tools/gen_q2prox_particle_families.py [--check-only]
"""

from __future__ import annotations

import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import q2prox_particle_family_catalog as CAT  # noqa: E402

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SRC = os.path.join(REPO, "src", "client")
MENUS = (
    os.path.join(SRC, "ui", "q2pro-x.menu2"),
    os.path.join(SRC, "ui", "q2pro-x-mp.menu2"),
)
INC_FAMILIES = os.path.join(SRC, "q2prox_particle_families.inc")
INC_SHADE = os.path.join(SRC, "q2prox_particle_shade.inc")
INC_CVARINFO = os.path.join(SRC, "q2prox_cvar_info_particles.inc")
MANIFEST = os.path.join(REPO, "doc", "manifests",
                        "Q2PROX_PARTICLE_COVERAGE_MANIFEST.md")

MENU_MAX_LINE_BYTES = 1023

M_ENTRY_B = "// >>> GENERATED q2prox standard particles entry - do not edit by hand"
M_ENTRY_E = "// <<< GENERATED q2prox standard particles entry"
M_PAGES_B = "// >>> GENERATED q2prox standard particles menu - do not edit by hand"
M_PAGES_E = "// <<< GENERATED q2prox standard particles menu"


def m_avfx_b(page):
    return f"// >>> GENERATED q2prox particle colours {page} - do not edit by hand"


def m_avfx_e(page):
    return f"// <<< GENERATED q2prox particle colours {page}"


RESET_CMD = "q2prox_particle_reset"

# --------------------------------------------------------------------------
# Shared row text
# --------------------------------------------------------------------------

EN_ENABLE = ("Emit this family. Off stops only future particles of this exact "
             "family, before they are allocated or submitted; particles "
             "already in the air finish normally, and nothing else about the "
             "event changes. The broad Particles master and the legacy "
             "per-effect switches still apply on top.")
RU_ENABLE = ("Выпускать это семейство. «Выкл.» останавливает только будущие "
             "частицы именно этого семейства, до их выделения и отправки на "
             "отрисовку; уже летящие частицы доживают штатно, и больше в "
             "событии ничего не меняется. Общий выключатель частиц и старые "
             "переключатели отдельных эффектов действуют дополнительно.")
EN_ENABLE_VALS = "0=stop future particles of this family | 1=emit (default)"
RU_ENABLE_VALS = ("0=не выпускать новые частицы этого семейства | "
                  "1=выпускать (по умолчанию)")

EN_CUSTOM = ("Use the Red/Green/Blue below instead of the family's stock "
             "colour. Off reproduces the original output exactly. The sliders "
             "keep their value while this is off.")
RU_CUSTOM = ("Использовать «Красный/Зелёный/Синий» ниже вместо стокового цвета "
             "семейства. «Выкл.» точно воспроизводит исходный вывод. Ползунки "
             "сохраняют значение, пока переключатель выключен.")
EN_CUSTOM_VALS = "0=stock colour (default) | 1=use the colour below"
RU_CUSTOM_VALS = "0=стоковый цвет (по умолчанию) | 1=использовать цвет ниже"

CHANNELS = (("r", "Red", "Красный", "red", "красного"),
            ("g", "Green", "Зелёный", "green", "зелёного"),
            ("b", "Blue", "Синий", "blue", "синего"))

# Menu rows carry the short form; the hover tooltip renders the cvar info,
# which carries the full precedence and ownership wording.
M_EN_ENABLE = ("Emit this family. Off stops only its future particles, before "
               "they are allocated; particles already in the air finish "
               "normally.")
M_RU_ENABLE = ("Выпускать это семейство. «Выкл.» останавливает только его "
               "будущие частицы, до их выделения; уже летящие доживают штатно.")
M_EN_CUSTOM = ("Use the Red/Green/Blue below instead of the stock colour of "
               "this family. Off reproduces the original output exactly.")
M_RU_CUSTOM = ("Использовать «Красный/Зелёный/Синий» ниже вместо стокового "
               "цвета этого семейства. «Выкл.» точно воспроизводит исходный "
               "вывод.")


def m_en_channel(en_ch):
    return (f"{en_ch} channel of the custom colour. The family keeps its stock "
            f"brightness curve.")


def m_ru_channel(ru_ch):
    return (f"{ru_ch} канал своего цвета. Семейство сохраняет стоковую кривую "
            f"яркости.")


def en_channel(en_ch, name_en):
    return (f"{en_ch} channel of the colour used for {name_en} when Custom "
            f"colour is on. The family keeps its original brightness curve, so "
            f"darker samples stay darker.")


def ru_channel(ru_ch, name_ru):
    return (f"{ru_ch} канал цвета, применяемого к семейству «{name_ru}» при "
            f"включённом своём цвете. Семейство сохраняет исходную кривую "
            f"яркости, поэтому тёмные частицы остаются тёмными.")


# --------------------------------------------------------------------------
# Helpers
# --------------------------------------------------------------------------

def cstr(s: str) -> str:
    return s.replace("\\", "\\\\").replace('"', '\\"')


def fam_by_page(page_key):
    return [f for f in CAT.STANDARD_FAMILIES if f["page"] == page_key]


def avfx_pages():
    order = []
    for f in CAT.AVFX_FAMILIES:
        if f["avfx_menu"] not in order:
            order.append(f["avfx_menu"])
    return [(p, [f for f in CAT.AVFX_FAMILIES if f["avfx_menu"] == p])
            for p in order]


# --------------------------------------------------------------------------
# src/client/q2prox_particle_shade.inc
# --------------------------------------------------------------------------

def build_shade(pal):
    out = []
    out.append("/* GENERATED by tools/gen_q2prox_particle_families.py - "
               "DO NOT EDIT.")
    out.append(" *")
    out.append(" * Stock brightness lookup: max(r,g,b) of every entry of the "
               "canonical")
    out.append(" * Quake II palette (pics/colormap.pcx inside baseq2/PAK0.PAK, "
               "the exact")
    out.append(" * table IMG_GetPalette() loads).  Custom colour mode uses")
    out.append(" *")
    out.append(" *     shade = q2prox_particle_stock_shade[index] / 255")
    out.append(" *")
    out.append(" * so a recoloured family keeps the brightness curve of the "
               "ramp it")
    out.append(" * replaces.  Stock mode never reads this table, so a mod that "
               "ships its")
    out.append(" * own colormap keeps working unchanged.")
    out.append(f" * Palette sha256[0:16] = {CAT.PALETTE_SHA256_PREFIX}")
    out.append(" */")
    out.append("")
    out.append("static const uint8_t q2prox_particle_stock_shade[256] = {")
    for row in range(0, 256, 16):
        vals = ", ".join(f"{max(pal[i]):3d}" for i in range(row, row + 16))
        out.append(f"    {vals},")
    out.append("};")
    out.append("")
    return "\n".join(out)


# --------------------------------------------------------------------------
# src/client/q2prox_particle_families.inc
# --------------------------------------------------------------------------

def build_families(pal):
    out = []
    out.append("/* GENERATED by tools/gen_q2prox_particle_families.py - "
               "DO NOT EDIT.")
    out.append(" *")
    out.append(" * The Particle Family catalog.  Source of truth:")
    out.append(" *     tools/q2prox_particle_family_catalog.py")
    out.append(" * Consumers define PFAM(...) and include this file.")
    out.append(" *")
    out.append(" *   PFAM(enum, key, owner, page, cv_enable, cv_custom, "
               "cv_r, cv_g, cv_b,")
    out.append(" *        def_r, def_g, def_b, en_name, ru_name)")
    out.append(" *")
    out.append(" * owner  : PFAM_OWNER_STANDARD or PFAM_OWNER_AVFX")
    out.append(" * page   : standard menu page key, or the owning AVFX menu id")
    out.append(" * def_*  : the family base colour normalised to full "
               "brightness, so the")
    out.append(" *          base sample reproduces its stock colour exactly in "
               "custom mode")
    out.append(" */")
    out.append("")
    for f in CAT.FAMILIES:
        cv = CAT.cvars_for(f)
        r, g, b = CAT.reference_for(f, pal)
        owner = ("PFAM_OWNER_STANDARD" if f["owner"] == "standard"
                 else "PFAM_OWNER_AVFX")
        page = f["page"] if f["owner"] == "standard" else f["avfx_menu"]
        out.append(f'PFAM({CAT.enum_name(f["key"])}, "{f["key"]}", {owner}, '
                   f'"{page}",')
        out.append(f'     "{cv["enable"]}", "{cv["custom"]}",')
        out.append(f'     "{cv["r"]}", "{cv["g"]}", "{cv["b"]}",')
        out.append(f'     {r:.6f}f, {g:.6f}f, {b:.6f}f,')
        out.append(f'     "{cstr(f["en"])}", "{cstr(f["ru"])}")')
    out.append("")
    return "\n".join(out)


# --------------------------------------------------------------------------
# src/client/q2prox_cvar_info_particles.inc
# --------------------------------------------------------------------------

def info_entry(name, en_desc, en_vals, ru_desc, ru_vals):
    return (f'    {{ "{name}",\n'
            f'      "{cstr(en_desc)}",\n'
            f'      "{cstr(en_vals)}",\n'
            f'      QX,\n'
            f'      "{cstr(ru_desc)}",\n'
            f'      "{cstr(ru_vals)}" }},\n')


def build_cvarinfo(pal):
    out = []
    out.append("/* GENERATED by tools/gen_q2prox_particle_families.py - "
               "DO NOT EDIT.\n"
               " *\n"
               " * Bilingual cvar info for every standard-particle and "
               "AVFX-particle family\n"
               " * control.  The SAME catalog generates the menu rows, so a "
               "row and its\n"
               " * hover tooltip can never disagree (Hard Rule #26).\n"
               " */\n\n")
    out.append(info_entry(
        "cl_particle_rgb_enable",
        "Immediate master for standard-particle CUSTOM COLOUR only. Off makes "
        "every standard family draw its stock colour while keeping each "
        "family's own Custom colour choice stored. It never enables or "
        "disables particle emission: that stays with cl_particles, the legacy "
        "per-effect switches and each family's own Particles switch. It also "
        "never reaches an AVFX or Player Contact family: ordinary AVFX "
        "particle colours follow only their own local Custom control.",
        "0=every standard family draws its stock colour | "
        "1=per-family Custom colour applies (default)",
        "Немедленный главный переключатель ТОЛЬКО своего цвета стандартных "
        "частиц. При выключении все стандартные семейства рисуются стоковым "
        "цветом, а выбор «свой цвет» у каждого семейства сохраняется. Он "
        "никогда не включает и не выключает выпуск частиц: этим управляют "
        "cl_particles, старые переключатели отдельных эффектов и собственный "
        "переключатель частиц у каждого семейства. Он также никогда не "
        "затрагивает семейства AVFX и контактных эффектов: цвета частиц "
        "обычного AVFX подчиняются только своему локальному переключателю "
        "«свой цвет».",
        "0=все стандартные семейства рисуются стоковым цветом | "
        "1=свой цвет семейств применяется (по умолчанию)"))

    for f in CAT.FAMILIES:
        cv = CAT.cvars_for(f)
        scope_en = ("This is a global Q2PRO-X setting: it survives maps, mods, "
                    "servers and ordinary AVFX or Player Contact preset "
                    "changes."
                    if f["owner"] == "standard" else
                    "This is an ordinary AVFX setting: it belongs to ordinary "
                    "AVFX presets, does not follow the standard-particle "
                    "colour master, and never changes the global standard "
                    "particle settings or the Player Contact domain.")
        scope_ru = ("Это глобальная настройка Q2PRO-X: она переживает карты, "
                    "моды, серверы и смену обычных пресетов AVFX или "
                    "контактных пресетов."
                    if f["owner"] == "standard" else
                    "Это обычная настройка AVFX: она принадлежит обычным "
                    "пресетам AVFX, не зависит от главного переключателя "
                    "цвета стандартных частиц и никогда не меняет глобальные "
                    "настройки стандартных частиц и контактный домен.")
        out.append(info_entry(
            cv["enable"],
            f'{f["en"]}: {f["en_help"]} {EN_ENABLE} {scope_en}',
            EN_ENABLE_VALS,
            f'{f["ru"]}: {f["ru_help"]} {RU_ENABLE} {scope_ru}',
            RU_ENABLE_VALS))
        out.append(info_entry(
            cv["custom"],
            f'{f["en"]}: {EN_CUSTOM} {scope_en}',
            EN_CUSTOM_VALS,
            f'{f["ru"]}: {RU_CUSTOM} {scope_ru}',
            RU_CUSTOM_VALS))
        r, g, b = CAT.reference_for(f, pal)
        for key, en_ch, ru_ch, _lo_en, lo_ru in CHANNELS:
            dflt = {"r": r, "g": g, "b": b}[key]
            out.append(info_entry(
                cv[key],
                en_channel(en_ch, f'"{f["en"]}"'),
                f"0.00..1.00 | {dflt:.2f} default (the family's stock hue)",
                ru_channel(ru_ch, f["ru"]),
                f"0.00..1.00 | {dflt:.2f} по умолчанию (стоковый оттенок "
                f"семейства)"))
    return "".join(out)


# --------------------------------------------------------------------------
# Menu
# --------------------------------------------------------------------------

def row_action(name_en, name_ru, status_en, status_ru, command, extra=""):
    flags = "--q2prox" + (" " + extra if extra else "")
    return (f'    action {flags} --status "{status_en}" '
            f'--status-ru "{status_ru}" --name-ru "{name_ru}" '
            f'"{name_en}" {command}')


def row_toggle(name_en, name_ru, status_en, status_ru, cvar,
               items_ru="Выкл.|Вкл."):
    return (f'    toggle --q2prox --live --status "{status_en}" '
            f'--status-ru "{status_ru}" --name-ru "{name_ru}" '
            f'--items-ru "{items_ru}" "{name_en}" {cvar}')


def row_range(name_en, name_ru, status_en, status_ru, cvar):
    return (f'    range --q2prox --live --precision 2 --status "{status_en}" '
            f'--status-ru "{status_ru}" --name-ru "{name_ru}" '
            f'"{name_en}" {cvar} 0 1 0.02')


def bullet_smoke_row():
    # A model, not an RGB particle family. Keep family resets independent.
    return row_toggle(
        "Bullet impact smoke", "Дым от попаданий пуль и дроби",
        "Show smoke puffs at bullet and pellet impacts. Turning this off keeps flashes, dust and marks. Independent of AVFX.",
        "Показывает клубы дыма при попадании пуль и дроби. При выключении остаются вспышки, пыль и следы. Работает независимо от AVFX.",
        "cl_bullet_impact_smoke")


def family_rows(f, indent_reset=True):
    cv = CAT.cvars_for(f)
    rows = [
        row_toggle("Particles", "Частицы",
                   f.get("enable_help_en") or M_EN_ENABLE,
                   f.get("enable_help_ru") or M_RU_ENABLE,
                   cv["enable"]),
        row_toggle("Custom color", "Свой цвет", M_EN_CUSTOM, M_RU_CUSTOM,
                   cv["custom"]),
    ]
    for key, en_ch, ru_ch, _a, _b in CHANNELS:
        rows.append(row_range(en_ch, ru_ch, m_en_channel(en_ch),
                              m_ru_channel(ru_ch), cv[key]))
    scope = "avfx" if f["owner"] == "avfx" else "family"
    rows.append("    blank")
    rows.append(row_action(
        "Reset color to stock", "Сбросить цвет на стоковый",
        "Turn Custom colour off and restore the stock reference Red/Green/Blue "
        "for this family. The Particles switch is left as it is.",
        "Выключить свой цвет и вернуть стоковые «Красный/Зелёный/Синий» этого "
        "семейства. Переключатель частиц остаётся как есть.",
        f'"{RESET_CMD} color {scope} {f["key"]}"',
        extra="--align --refresh"))
    rows.append(row_action(
        "Reset this family", "Сбросить это семейство",
        "Turn Particles on, turn Custom colour off and restore the stock "
        "reference Red/Green/Blue for this family.",
        "Включить частицы, выключить свой цвет и вернуть стоковые "
        "«Красный/Зелёный/Синий» этого семейства.",
        f'"{RESET_CMD} {scope} {f["key"]}"',
        extra="--align --refresh"))
    return rows


def build_menu_pages():
    L = [M_PAGES_B, ""]

    # ---------------------------------------------------------------- hub ---
    L.append("begin q2prox_particle_colors")
    L.append('    title "Standard Particles"')
    L.append('    title-ru "Стандартные частицы"')
    L.append("    style --no-compact")
    L.append('    section --name-ru "Цвет" "Colour"')
    L.append(row_toggle(
        "Custom colours", "Свои цвета",
        "Master for the custom colours of STANDARD families only. Off draws "
        "their stock colour and keeps each choice stored. Never changes "
        "emission, AVFX or Player Contact.",
        "Главный переключатель своих цветов ТОЛЬКО стандартных семейств. "
        "«Выкл.» — стоковый цвет, выбор сохраняется. Не меняет выпуск частиц, "
        "AVFX и контактные эффекты.",
        "cl_particle_rgb_enable"))
    L.append("    blank")
    L.append('    section --name-ru "Семейства" "Families"')
    for key, menu_id, en_title, ru_title, en_row, ru_row in CAT.STANDARD_PAGES:
        n = len(fam_by_page(key))
        L.append(row_action(f"{en_title}...", f"{ru_title}...",
                            f"{en_row} {n} families on this page.",
                            f"{ru_row} Семейств на странице: {n}.",
                            f"pushmenu {menu_id}"))
    L.append("    blank")
    L.append('    section --name-ru "Как это работает" "How this works"')
    L.append(row_action(
        "Global settings", "Глобальные настройки",
        "These are global Q2PRO-X preferences for the standard Quake II "
        "particle families. They survive maps, mods, servers and ordinary "
        "AVFX or Player Contact preset changes.",
        "Это глобальные настройки Q2PRO-X для стандартных семейств частиц "
        "Quake II. Они переживают карты, моды, серверы и смену обычных "
        "пресетов AVFX или контактных пресетов.",
        '"echo Standard particle settings are global Q2PRO-X preferences."'))
    L.append(row_action(
        "Particles off", "Выключенные частицы",
        "Turning a family off stops only its future particles, before they "
        "are allocated or submitted. Particles already in the air finish "
        "normally, and the event's count, physics, lifetime, sound and "
        "gameplay are unchanged.",
        "Выключение семейства останавливает только его будущие частицы, до "
        "их выделения и отправки на отрисовку. Уже летящие частицы доживают "
        "штатно, а количество, физика, время жизни, звук и игровая механика "
        "события не меняются.",
        '"echo Particles off suppresses only future particles of that family."'))
    L.append(row_action(
        "Order of the switches", "Порядок переключателей",
        "The broad Particles master and the legacy per-effect switches decide "
        "first and always win when they hide something; the family switch is "
        "the finest step after them. The colour master above changes the "
        "colour of STANDARD families only.",
        "Сначала решают общий выключатель частиц и старые переключатели "
        "отдельных эффектов: если они что-то скрывают, это всегда сильнее. "
        "Переключатель семейства — самая тонкая ступень после них. Главный "
        "переключатель цвета выше меняет цвет ТОЛЬКО стандартных семейств.",
        '"echo cl_particles and the legacy switches take precedence over the '
        'family switches."'))
    L.append(row_action(
        "AVFX and Player Contact", "AVFX и контактные эффекты",
        "AVFX effects that reuse a stock particle producer are switched and "
        "recoloured on their own AVFX pages and in ordinary AVFX presets. "
        "Player Contact blood is tuned in Player Contact presets. Nothing "
        "here touches either of them.",
        "Эффекты AVFX, переиспользующие стоковый генератор частиц, "
        "включаются и перекрашиваются на своих страницах AVFX и в обычных "
        "пресетах AVFX. Кровь контактных эффектов настраивается в контактных "
        "пресетах. Ничто на этой странице их не затрагивает.",
        '"echo AVFX and Player Contact particles have their own controls."'))
    L.append("    blank")
    L.append('    section --name-ru "Связанные страницы" "Related pages"')
    L.append(row_action(
        "Particles & effect visibility...", "Частицы и видимость эффектов...",
        "Choose which particles and explosion sprites to show. Adjust particle and beam appearance.",
        "Выбери видимые частицы и спрайты взрывов. Настрой вид частиц и лучей.",
        "pushmenu g_particles"))
    L.append(row_action(
        "Weapon effects...", "Эффекты оружия...",
        "Customize rocket and rail trails and filter effects by source and type.",
        "Настрой следы ракеты и рейла и выбери, чьи эффекты показывать.",
        "pushmenu q2prox_weaponfx --path"))
    L.append("    blank")
    L.append(row_action(
        "Reset all standard particles", "Сбросить все стандартные частицы",
        "Turn every standard family's Particles back on, turn every Custom "
        "colour off and restore every stock reference colour. AVFX, Player "
        "Contact, the broad visibility switches, particle shape and rail "
        "geometry are not touched.",
        "Вернуть частицы всех стандартных семейств во включённое состояние, "
        "выключить все «свои цвета» и вернуть все стоковые цвета. AVFX, "
        "контактные эффекты, общие переключатели видимости, форма частиц и "
        "геометрия Railgun не затрагиваются.",
        f'"{RESET_CMD} all"', extra="--refresh"))
    L.append("end")
    L.append("")

    # -------------------------------------------------------- group pages ---
    for key, menu_id, en_title, ru_title, _e, _r in CAT.STANDARD_PAGES:
        L.append(f"begin {menu_id}")
        L.append(f'    title "Standard Particles: {en_title}"')
        L.append(f'    title-ru "Стандартные частицы: {ru_title.lower()}"')
        L.append("    style --no-compact")
        if key == "weapons":
            L.append(bullet_smoke_row())
        L.append('    section --name-ru "Семейства" "Families"')
        for f in fam_by_page(key):
            L.append(row_action(
                f'{f["en"]}...', f'{f["ru"]}...',
                f["en_help"], f["ru_help"],
                f'pushmenu q2prox_pfx_f_{f["key"]}'))
        L.append("    blank")
        L.append('    section --name-ru "Сброс" "Reset"')
        L.append(row_action(
            "Reset this page", "Сбросить эту страницу",
            "Turn Particles on, turn Custom colour off and restore the stock "
            "reference colour for every family listed on this page. No other "
            "page and no AVFX or Player Contact setting is touched.",
            "Включить частицы, выключить свой цвет и вернуть стоковый цвет "
            "каждому семейству этой страницы. Другие страницы и настройки "
            "AVFX или контактных эффектов не затрагиваются.",
            f'"{RESET_CMD} page {key}"', extra="--refresh"))
        L.append(row_action(
            "Back to Standard particles...", "Назад в «Стандартные частицы»...",
            "Return to the standard particle hub.",
            "Вернуться в хаб стандартных частиц.",
            "pushmenu q2prox_particle_colors"))
        L.append("end")
        L.append("")

    # ------------------------------------------------------- family pages ---
    for key, menu_id, en_title, ru_title, _e, _r in CAT.STANDARD_PAGES:
        for f in fam_by_page(key):
            L.append(f'begin q2prox_pfx_f_{f["key"]}')
            L.append(f'    title "{f["en"]}"')
            L.append(f'    title-ru "{f["ru"]}"')
            L.append("    style --no-compact")
            if f["key"] == "gun_puff":
                L.append(bullet_smoke_row())
            L.extend(family_rows(f))
            L.append(row_action(
                f"Back to {en_title}...", f"Назад в «{ru_title}»...",
                f"Return to the {en_title.lower()} page.",
                f"Вернуться на страницу «{ru_title}».",
                f"pushmenu {menu_id}", extra="--align"))
            L.append("end")
            L.append("")

    L.append(M_PAGES_E)
    return "\n".join(L)


def build_entry_row():
    return "\n".join([
        M_ENTRY_B,
        row_action(
            "Standard particles", "Стандартные частицы",
            "Standard particles: switch each standard Quake II particle family "
            "on or off and give it your own colour. Global Q2PRO-X settings.",
            "Стандартные частицы: включение и выключение каждого стандартного "
            "семейства частиц Quake II и свой цвет для него. Глобальные "
            "настройки Q2PRO-X.",
            "pushmenu q2prox_particle_colors"),
        M_ENTRY_E,
    ])


def build_avfx_region(page, fams):
    L = [m_avfx_b(page)]
    for f in fams:
        L.append(f'    section --name-ru "Частицы: {f["ru"].lower()}" '
                 f'"Particles: {f["en"].lower()}"')
        L.extend(family_rows(f))
    L.append("    blank")
    L.append(m_avfx_e(page))
    return "\n".join(L)


def splice(text, begin, end, block, what):
    if begin not in text:
        raise SystemExit(f"gen particles: RED - marker missing for {what}: "
                         f"{begin}")
    i = text.index(begin)
    j = text.index(end) + len(end)
    return text[:i] + block + text[j:]


AVFX_REGION_RE = re.compile(
    r"^// >>> GENERATED q2prox particle colours (?P<page>[a-z0-9_]+) "
    r"- do not edit by hand\r?\n.*?"
    r"^// <<< GENERATED q2prox particle colours (?P=page)\r?(?:\n|$)",
    re.M | re.S,
)


def drop_stale_avfx_regions(text, expected_pages):
    """Remove generated mount regions whose catalog owner moved elsewhere.

    The old generator only spliced pages still named by the catalog.  Moving a
    family therefore left its complete old block alive forever, duplicating
    controls after the new destination was generated.  Page scaffolds remain
    authored, but generated regions follow the catalog automatically.
    """
    expected = set(expected_pages)
    return AVFX_REGION_RE.sub(
        lambda match: match.group(0)
        if match.group("page") in expected else "",
        text,
    )


def build_menu_text(path):
    with open(path, "r", encoding="utf-8", newline="") as fh:
        text = fh.read()
    pages = avfx_pages()
    text = drop_stale_avfx_regions(text, (page for page, _fams in pages))
    text = splice(text, M_ENTRY_B, M_ENTRY_E, build_entry_row(), "hub entry")
    text = splice(text, M_PAGES_B, M_PAGES_E, build_menu_pages(),
                  "standard particle pages")
    for page, fams in pages:
        text = splice(text, m_avfx_b(page), m_avfx_e(page),
                      build_avfx_region(page, fams), page)
    return text


# --------------------------------------------------------------------------
# Coverage Manifest
# --------------------------------------------------------------------------

def build_manifest(pal):
    L = []
    L.append("# Q2PRO-X 1.6 — Particle Family Coverage Manifest")
    L.append("")
    L.append("GENERATED by `tools/gen_q2prox_particle_families.py` from "
             "`tools/q2prox_particle_family_catalog.py`. Do not edit by hand.")
    L.append("")
    L.append("This manifest is the test-consumed inventory required by SPRGB-1 "
             "§14.1. It maps every stock particle producer and every semantic "
             "callsite to a family, an owner domain, its controls and its menu "
             "page, or to an explicit exclusion. "
             "`tools/check_q2prox_particle_family_contract.py` fails when a "
             "producer or callsite appears without a classification.")
    L.append("")
    L.append("## Colour model")
    L.append("")
    L.append("```text")
    L.append("stock  : the producer's palette byte is written unchanged "
             "(byte-identical output)")
    L.append("custom : shade = STOCK_SHADE[palette] / 255")
    L.append("         rgb   = reference_rgb * shade")
    L.append("         a     = 0 for palette index 255, else 255")
    L.append("")
    L.append("reference_rgb defaults to base_rgb / max(base_rgb), so the "
             "family's BASE sample")
    L.append("reproduces its stock colour exactly, and a pure grey ramp "
             "reproduces exactly")
    L.append("end to end. STOCK_SHADE comes from pics/colormap.pcx in "
             "baseq2/PAK0.PAK")
    L.append(f"(sha256[0:16] {CAT.PALETTE_SHA256_PREFIX}); stock mode never "
             f"reads it.")
    L.append("```")
    L.append("")
    L.append("## Emission gate")
    L.append("")
    L.append("```text")
    L.append("emit = cl_particles allows particles")
    L.append("   AND the applicable legacy cl_disable_particles category "
             "allows the event")
    L.append("   AND the applicable source gate (cl_own_blood, WFX "
             "visibility) allows it")
    L.append("   AND cl_particle_<family>_enable is On            (standard)")
    L.append("    or cl_avfx_particle_<family>_enable is On       (AVFX)")
    L.append("")
    L.append("Standard custom = emit AND cl_particle_rgb_enable")
    L.append("                       AND cl_particle_rgb_<family>_custom")
    L.append("AVFX custom     = emit AND cl_avfx_particle_rgb_<family>_custom")
    L.append("```")
    L.append("")
    L.append("`cl_particle_rgb_enable` is the STANDARD colour master and "
             "nothing else. It never reaches an ordinary-AVFX family, so a "
             "global standard setting - and `q2prox_particle_reset all`, which "
             "resets it - cannot change AVFX rendering. There is deliberately "
             "no AVFX colour master: an AVFX family's custom colour depends "
             "only on its own local Custom control.")
    L.append("")
    L.append("A disabled family runs a **Dry Emission Pass**: the producer "
             "body executes with allocation redirected to one static scratch "
             "particle that never enters `active_particles` and never reaches "
             "`V_AddParticle`. The scratch allocator succeeds exactly as many "
             "times as the real allocator would have. This keeps the shared "
             "`Q_rand` stream bit-identical for every other family and for "
             "ricochet/spark sound selection, and it keeps the post-loop trail "
             "bookkeeping (`ent->lerp_origin`, `ent->trailcount`) correct so "
             "re-enabling a trail cannot replay the accumulated path. Zero "
             "pool slots are consumed and zero renderer work is done. Under "
             "pool saturation a disabled family therefore frees capacity that "
             "enabled families may use — the intended consequence of "
             "\"Off creates zero renderer work\".")
    L.append("")

    def table(fams, standard):
        rows = ["| Family | Menu page | Enable | Custom | R / G / B | "
                "Default reference | Producers and callsites |",
                "| --- | --- | --- | --- | --- | --- | --- |"]
        for f in fams:
            cv = CAT.cvars_for(f)
            r, g, b = CAT.reference_for(f, pal)
            if standard:
                page = next(p for p in CAT.STANDARD_PAGES
                            if p[0] == f["page"])[1]
            else:
                page = f["avfx_menu"]
            prods = "<br>".join(f"`{p}`" for p in f["producers"])
            rows.append(f'| **{f["en"]}** / {f["ru"]} | `{page}` | '
                        f'`{cv["enable"]}` | `{cv["custom"]}` | '
                        f'`{cv["r"]}` `{cv["g"]}` `{cv["b"]}` | '
                        f'{r:.2f} {g:.2f} {b:.2f} | {prods} |')
        return rows

    L.append("## Standard families — owner `PFAM_OWNER_STANDARD`, "
             "`CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL`")
    L.append("")
    for key, menu_id, en_title, ru_title, _e, _r in CAT.STANDARD_PAGES:
        fams = fam_by_page(key)
        L.append(f"### {en_title} / {ru_title} — `{menu_id}` "
                 f"({len(fams)} families)")
        L.append("")
        L.extend(table(fams, True))
        L.append("")

    L.append("## AVFX families — owner `PFAM_OWNER_AVFX`, "
             "`AVFX_FLAGS = CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL`")
    L.append("")
    L.append("Every one of these is an AVFX effect that reuses a stock "
             "particle producer. Each is switched and recoloured on the page "
             "of the effect that owns it, is serialized into ordinary AVFX "
             "presets, and never appears in the global standard settings or in "
             "the Player Contact preset domain.")
    L.append("")
    L.extend(table(CAT.AVFX_FAMILIES, False))
    L.append("")

    L.append("## Owner domains")
    L.append("")
    L.append("```text")
    L.append("Standard event -> Standard adapter -> "
             "cl_particle_<family>_enable   -> global RGB or stock")
    L.append("AVFX event     -> AVFX adapter     -> "
             "cl_avfx_particle_<family>_enable -> AVFX-local RGB or stock")
    L.append("Contact event  -> Contact adapter  -> accepted PCE controls "
             "-> Contact RGB")
    L.append("```")
    L.append("")
    L.append("A disabled family consumes its event with zero particles for "
             "that owner. It never hands the event to another adapter and "
             "never resurrects an event that was already handled.")
    L.append("")
    L.append("### Player Contact boundary")
    L.append("")
    L.append("`CL_AVFX_Contact_QueueFleshTE()` returning false runs the "
             "ordinary stock path immediately. When it returns true and the "
             "event ends up unattributed, `CL_Contact_EmitStockBlood()` "
             "replays **the ordinary stock visual** through the same "
             "`CL_OwnHit_SubmitVisual(Q2PX_OWN_HIT_BLOOD, …)` helper and the "
             "same recorded stock gate. It is therefore a TRUE standard "
             "fallback and resolves to `blood_red` / `blood_heavy`. Contact's "
             "own blood is submitted through `r_avfx_contact_frame_t` with the "
             "accepted Contact colours and is untouched by SPRGB-1; neither "
             "`src/client/avfx_contact.c` nor `src/refresh/avfx_contact.c` "
             "calls any stock producer.")
    L.append("")
    L.append("### Prediction parity")
    L.append("")
    L.append("Predicted (`ghost.c`, `CL_Ghost*`) and server-confirmed paths "
             "call the same producers with the same family, so both routes "
             "resolve identically by construction:")
    L.append("")
    L.append("| Event | Predicted callsite | Server callsite | Family |")
    L.append("| --- | --- | --- | --- |")
    L.append("| Flesh hit | `ghost.c:1426`, `ghost.c:1733` | "
             "`tent.c` `TE_BLOOD` | `blood_red` |")
    L.append("| Bullet wall puff | `ghost.c:1687` | `tent.c` `TE_GUNSHOT` | "
             "`gun_puff` |")
    L.append("| Shotgun pellet wall puff | `tent.c:CL_GhostShotgunHit` solid | "
             "`tent.c` `TE_SHOTGUN` | `gun_puff` |")
    L.append("| Shotgun pellet in fluid | `tent.c:CL_GhostShotgunHit` fluid | "
             "`tent.c` `TE_SPLASH` blue water | `splash_water` |")
    L.append("| Rocket trail | `ghost.c:982` | `entities.c` `EF_ROCKET` | "
             "`rocket_smoke` + `rocket_fire` |")
    L.append("| Rocket explosion | `tent.c:CL_GhostRocketExplosion` | "
             "`tent.c` `TE_ROCKET_EXPLOSION` | `explosion_rocket` |")
    L.append("| Hyperblaster impact | `tent.c:CL_GhostHBImpact` | "
             "`tent.c` `TE_BLASTER` | `blaster_impact` |")
    L.append("| Rail beam | `tent.c:CL_GhostRailTrail` | "
             "`tent.c` `TE_RAILTRAIL` | rail families |")
    L.append("")

    L.append("## Explicit exclusions")
    L.append("")
    L.append("| Producer / callsite | Internal family | Reason |")
    L.append("| --- | --- | --- |")
    for site, internal, why in CAT.EXCLUSIONS:
        L.append(f"| `{site}` | "
                 f"{('`' + internal + '`') if internal else '—'} | {why} |")
    L.append("")
    L.append("## Counts")
    L.append("")
    L.append(f"* standard families: {len(CAT.STANDARD_FAMILIES)}")
    L.append(f"* AVFX families: {len(CAT.AVFX_FAMILIES)}")
    L.append(f"* new cvars: {len(CAT.FAMILIES) * 5 + 1} "
             f"({len(CAT.STANDARD_FAMILIES) * 5 + 1} global, "
             f"{len(CAT.AVFX_FAMILIES) * 5} AVFX-local)")
    L.append(f"* generated menu pages: 1 hub + {len(CAT.STANDARD_PAGES)} "
             f"group pages + {len(CAT.STANDARD_FAMILIES)} family pages")
    L.append("")
    return "\n".join(L)


# --------------------------------------------------------------------------

def write_or_check(path, content, check_only, failures):
    if check_only:
        if not os.path.exists(path):
            print(f"PARTICLE FAMILIES: RED - missing {path}")
            return failures + 1
        with open(path, "r", encoding="utf-8", newline="") as fh:
            if fh.read() != content:
                print(f"PARTICLE FAMILIES: RED - stale "
                      f"{os.path.relpath(path, REPO)}")
                return failures + 1
        return failures
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w", encoding="utf-8", newline="\n") as fh:
        fh.write(content)
    return failures


def main():
    check_only = "--check-only" in sys.argv
    pal = CAT.load_stock_palette()

    keys = [f["key"] for f in CAT.FAMILIES]
    if len(set(keys)) != len(keys):
        print("PARTICLE FAMILIES: RED - duplicate family key")
        return 1

    artifacts = {
        INC_SHADE: build_shade(pal),
        INC_FAMILIES: build_families(pal),
        INC_CVARINFO: build_cvarinfo(pal),
        MANIFEST: build_manifest(pal),
    }
    for path in MENUS:
        artifacts[path] = build_menu_text(path)

    for path, content in artifacts.items():
        if not path.endswith(".menu2"):
            continue
        for n, line in enumerate(content.split("\n"), 1):
            if len(line.encode("utf-8")) > MENU_MAX_LINE_BYTES:
                print(f"PARTICLE FAMILIES: RED - {os.path.basename(path)} "
                      f"line {n} is {len(line.encode('utf-8'))} bytes "
                      f"(limit {MENU_MAX_LINE_BYTES})")
                return 1

    failures = 0
    for path, content in artifacts.items():
        failures = write_or_check(path, content, check_only, failures)
    if failures:
        print("PARTICLE FAMILIES: RED")
        return 1

    print(f"  {len(CAT.STANDARD_FAMILIES)} standard + "
          f"{len(CAT.AVFX_FAMILIES)} AVFX families, "
          f"{len(CAT.FAMILIES) * 5 + 1} cvars covered in code, menu, "
          f"cvar info and manifest")
    print("PARTICLE FAMILIES: GREEN")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
