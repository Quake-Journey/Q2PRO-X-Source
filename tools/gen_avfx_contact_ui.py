#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Generate the Player Contact Effects menu subtree and bilingual cvar info.

ONE authored metadata table drives BOTH user-facing surfaces, so a menu row and
its hover tooltip can never disagree and no registered cvar can be missing from
either (Hard Rule #26):

  src/client/ui/q2pro-x.menu2                 (spliced between markers)
  src/client/ui/q2pro-x-mp.menu2              (same generated subtree)
  src/client/q2prox_cvar_info_contact.inc     (included by the Q2PRO-X table)

Every cvar name, default and range comes from the descriptor registry
src/client/avfx_contact_preset_data.inc - the single source of truth - so a
new cvar cannot be added without appearing here, and a stale row is RED.

`--check-only` regenerates in memory and byte-compares.

Run: python tools/gen_avfx_contact_ui.py [--check-only]
"""

import os
import re
import sys

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DATA_INC = os.path.join(REPO, "src", "client", "avfx_contact_preset_data.inc")
MENUS = (
    os.path.join(REPO, "src", "client", "ui", "q2pro-x.menu2"),
    os.path.join(REPO, "src", "client", "ui", "q2pro-x-mp.menu2"),
)
CVARINFO = os.path.join(REPO, "src", "client", "q2prox_cvar_info_contact.inc")

MARK_BEGIN = "// >>> GENERATED q2prox avfx contact menu - do not edit by hand"
MARK_END = "// <<< GENERATED q2prox avfx contact menu"

WEAPON_SUFFIXES = ("enable", "live_blood", "corpse_blood", "decal",
                   "vaporize", "debris", "debris_size")

# --------------------------------------------------------------------------
# Weapon display names.
# --------------------------------------------------------------------------
WEAPONS = [
    ("generic",         "Generic / fallback",  "Прочее / резерв"),
    ("blaster",         "Blaster",             "Бластер"),
    ("shotgun",         "Shotgun",             "Дробовик"),
    ("supershotgun",    "Super Shotgun",       "Двустволка"),
    ("machinegun",      "Machinegun",          "Пулемёт"),
    ("chaingun",        "Chaingun",            "Чейнган"),
    ("handgrenade",     "Hand Grenade",        "Ручная граната"),
    ("grenadelauncher", "Grenade Launcher",    "Гранатомёт"),
    ("rocketlauncher",  "Rocket Launcher",     "Ракетница"),
    ("hyperblaster",    "Hyperblaster",        "Гипербластер"),
    ("railgun",         "Railgun",             "Рельса"),
    ("bfg",             "BFG10K",              "BFG10K"),
]

WEAPON_PAGES = [
    ("q2prox_avfx_contact_weapons_a", "Weapons: light",  "Оружие: лёгкое",
     ["generic", "blaster", "shotgun", "supershotgun"]),
    ("q2prox_avfx_contact_weapons_b", "Weapons: automatic", "Оружие: автоматическое",
     ["machinegun", "chaingun", "hyperblaster", "railgun"]),
    ("q2prox_avfx_contact_weapons_c", "Weapons: explosive", "Оружие: взрывное",
     ["handgrenade", "grenadelauncher", "rocketlauncher", "bfg"]),
]

SUFFIX_TEXT = {
    "enable": (
        "{en} contacts",
        "Контакты: {ru}",
        "Master switch for every Player Contact effect caused by the {en}. "
        "Off leaves the stock Quake II effect for that weapon untouched.",
        "Главный выключатель всех контактных эффектов от оружия «{ru}». "
        "При выключении для этого оружия остаётся штатный эффект Quake II.",
        "0=off | 1=on (default)",
        "0=выкл. | 1=вкл. (по умолчанию)",
    ),
    "live_blood": (
        "{en} blood on a living target",
        "Кровь на живой цели: {ru}",
        "How much blood a {en} hit puts on a LIVING opponent: the spray, the "
        "wound on the model and the stain it leaves on the world. 0 disables "
        "only the blood for this weapon.",
        "Сколько крови даёт попадание из оружия «{ru}» по ЖИВОМУ противнику: "
        "брызги, рана на модели и пятно на мире. 0 отключает только кровь для "
        "этого оружия.",
        "0.00..4.00 | 0 = no live blood for this weapon",
        "0.00..4.00 | 0 — без крови на живой цели для этого оружия",
    ),
    "corpse_blood": (
        "{en} corpse pool",
        "Лужа у трупа: {ru}",
        "How much blood a {en} kill stores for the corpse: the leak from the "
        "wounds and the pool that grows under the body once death is proven.",
        "Сколько крови откладывает убийство из оружия «{ru}» на труп: "
        "вытекание из ран и лужа, которая растёт под телом после доказанной "
        "смерти.",
        "0.00..4.00 | 0 = no corpse pool for this weapon",
        "0.00..4.00 | 0 — без лужи у трупа для этого оружия",
    ),
    "decal": (
        "{en} surface mark",
        "След на поверхности: {ru}",
        "Size and weight of the mark a {en} impact leaves on a wall, a floor "
        "or another world surface.",
        "Размер и вес следа, который оставляет попадание из оружия «{ru}» на "
        "стене, полу или другой поверхности мира.",
        "0.00..4.00 | 0 = no surface mark for this weapon",
        "0.00..4.00 | 0 — без следа на поверхности для этого оружия",
    ),
    "vaporize": (
        "{en} vaporization",
        "Испарение: {ru}",
        "Add vaporization for the {en}: scorched residue, layered smoke and "
        "heat alongside any blood configured for this weapon. Only the BFG "
        "uses vaporization by default.",
        "Добавить испарение для оружия «{ru}»: обугленный остаток, слоистый "
        "дым и жар одновременно с кровью, настроенной для этого оружия. По "
        "умолчанию испарение использует только BFG.",
        "0=off | 1=add vaporization",
        "0=выкл. | 1=добавить испарение",
    ),
    "debris": (
        "{en} surface debris",
        "Осколки поверхности: {ru}",
        "Amount of physical surface fragments thrown by a {en} impact. 0 "
        "disables only debris for this weapon; the impact mark is independent.",
        "Количество физических осколков поверхности от попадания оружия "
        "«{ru}». 0 отключает только осколки; след попадания независим.",
        "0.00..4.00 | 0 = no surface debris",
        "0.00..4.00 | 0 — без осколков поверхности",
    ),
    "debris_size": (
        "{en} debris size",
        "Размер осколков: {ru}",
        "Size multiplier for surface fragments thrown by a {en} impact.",
        "Множитель размера осколков поверхности от оружия «{ru}».",
        "0.25..4.00",
        "0.25..4.00",
    ),
}

# --------------------------------------------------------------------------
# Authored text for every non-weapon cvar.
#   name -> (widget, page, en_name, ru_name, en_desc, ru_desc, en_vals, ru_vals,
#            extra)
# widget: "toggle" | "range:<precision>" | "values" | "pairs:<spec>"
# --------------------------------------------------------------------------
T = {}


def add(name, widget, page, en_name, ru_name, en_desc, ru_desc, en_vals,
        ru_vals, extra="", short_en=None, short_ru=None):
    """Register one cvar's user-facing text.

    `en_desc` / `ru_desc` are the FULL explanation and go into cvar info, which
    is what the menu hover tooltip renders.  `short_en` / `short_ru` are the
    one-line menu status; they default to the full text and are only supplied
    where the full text would exceed the parser's 1023-byte line budget.
    """
    T[name] = dict(widget=widget, page=page, en_name=en_name, ru_name=ru_name,
                   en_desc=en_desc, ru_desc=ru_desc, en_vals=en_vals,
                   ru_vals=ru_vals, extra=extra,
                   short_en=short_en or en_desc, short_ru=short_ru or ru_desc)


P_GENERAL = "q2prox_avfx_contact_general"
P_SOURCES = "q2prox_avfx_contact_sources"
P_DECALS = "q2prox_avfx_contact_decals_vapor"
P_DEBRIS = "q2prox_avfx_contact_debris"
P_REFLECT = "q2prox_avfx_contact_reflections"
P_BUDGET = "q2prox_avfx_contact_budgets"

add("cl_avfx_contact", "toggle", P_GENERAL,
    "Player Contact Effects", "Контактные эффекты игрока",
    "Master switch for the whole Player Contact layer: blood on living "
    "opponents, sprays and fountains, stains and pools on the world, corpse "
    "leakage, BFG vaporization and weapon-specific impact marks. It is a child "
    "of the AVFX master, so cl_avfx 0 switches everything here off as well. Off "
    "means exactly zero work: no queueing, no attribution, no traces, no ticks, "
    "no particles, no marks and no shader submits.",
    "Главный выключатель всего слоя контактных эффектов: кровь на живых "
    "противниках, брызги и фонтаны, пятна и лужи на мире, вытекание из ран у "
    "трупов, испарение от BFG и следы попаданий, зависящие от оружия. Это "
    "потомок мастера AVFX, поэтому cl_avfx 0 выключает и всё здесь. При "
    "выключении не выполняется ровно никакой работы: ни очередей, ни "
    "атрибуции, ни трассировок, ни тиков, ни частиц, ни следов, ни шейдеров.",
    "0=off | 1=on (default)", "0=выкл. | 1=вкл. (по умолчанию)",
    short_en="Master switch for the whole Player Contact layer. It is a child "
             "of the AVFX master, and off means exactly zero work.",
    short_ru="Главный выключатель всего слоя контактных эффектов. Это потомок "
             "мастера AVFX; при выключении не выполняется никакой работы.")

for suffix, en, ru, desc_en, desc_ru, default in (
    ("player", "Current player", "От текущего игрока",
     "Contacts caused by the current player in live single-player and multiplayer. Demo playback is controlled separately.",
     "Контактные эффекты от текущего игрока в одиночной и сетевой игре. Просмотр демок управляется отдельно.", 1),
    ("demos", "Demo playback (DM2 / MVD2)", "В демках (DM2 / MVD2)",
     "Contacts from recorded server events of all actors during DM2 and MVD2 playback. Independent of live source switches; seeking clears old effects.",
     "Эффекты от записанных серверных событий всех участников при просмотре DM2 и MVD2. Независимо от источников живой игры; перемотка очищает старые эффекты.", 0),
    ("monsters", "Monsters in single-player", "От монстров в одиночной игре",
     "Contacts from monster attacks in single-player, including infighting, world impacts and hits on the player. Own-blood visibility is still respected.",
     "Эффекты от атак монстров в одиночной игре: друг по другу, по миру и по игроку. Настройка видимости собственной крови сохраняется.", 0),
    ("multiplayer", "All multiplayer players", "От всех игроков в мультиплеере",
     "Contacts from all players in live multiplayer, not only the current player's shots. Does not enable demo playback.",
     "Эффекты от всех игроков в живом мультиплеере, а не только от собственных выстрелов. Не включает эффекты в демках.", 0),
):
    add("cl_avfx_contact_source_" + suffix, "toggle", P_SOURCES, en, ru,
        desc_en + " Requires the AVFX and Contact masters. Saved in Contact presets only.",
        desc_ru + " Требует мастеров AVFX и контактов. Сохраняется только в контактных пресетах.",
        f"0=off | 1=on | default {default}", f"0=выкл. | 1=вкл. | по умолчанию {default}")

add("cl_avfx_contact_quality", "pairs:Low 0 Basic 1 High 2 Extra 3", P_GENERAL,
    "Quality", "Качество",
    "Detail and per-frame budget of the contact layer. Each tier carries its "
    "own immutable ceilings on droplets, collision probes, model marks, world "
    "blood, impact marks and vapor; your own caps below can only lower them, "
    "never raise them.",
    "Детализация и бюджет слоя на кадр. У каждого уровня свои неизменяемые "
    "потолки на капли, трассировки столкновений, следы на моделях, кровь на "
    "мире, следы попаданий и пар; ваши собственные лимиты ниже могут только "
    "уменьшить их, но не увеличить.",
    "0=Low | 1=Basic | 2=High (default) | 3=Extra",
    "0=Низкое | 1=Базовое | 2=Высокое (по умолчанию) | 3=Экстра",
    '--items-ru "Низкое|Базовое|Высокое|Экстра"')

add("cl_avfx_contact_distance", "range:0", P_GENERAL,
    "Maximum distance", "Максимальная дистанция",
    "Contacts farther than this from the camera are not submitted for drawing. "
    "Lower values keep a busy fight cheap without changing what actually "
    "happened.",
    "Контакты дальше этой дистанции от камеры не отправляются на отрисовку. "
    "Меньшие значения удешевляют плотный бой, не меняя того, что произошло.",
    "256..8192 world units | 2048 default",
    "256..8192 игровых единиц | 2048 по умолчанию")

add("cl_avfx_contact_lod", "range:2", P_GENERAL,
    "Detail scale", "Масштаб детализации",
    "Scales the AMOUNT of everything the layer emits, inside the hard caps. "
    "Below 1.00 it thins satellites, smoke lobes and collision probes first, "
    "and the immediate hit feedback last.",
    "Масштабирует КОЛИЧЕСТВО всего, что выпускает слой, в пределах жёстких "
    "лимитов. Ниже 1.00 сначала прореживаются спутники, клубы дыма и "
    "трассировки, и в последнюю очередь — мгновенная отдача от попадания.",
    "0.25..2.00 | 1.00 default", "0.25..2.00 | 1.00 по умолчанию")

add("cl_avfx_contact_blood", "toggle", P_GENERAL,
    "Blood", "Кровь",
    "Family switch for every blood visual: model wounds, airborne spray, world "
    "stains, water response and corpse pools. Off keeps the stock Quake II "
    "blood; it does not hide flesh hits.",
    "Выключатель всего семейства крови: раны на моделях, брызги в воздухе, "
    "пятна на мире, реакция воды и лужи у трупов. При выключении остаётся "
    "штатная кровь Quake II; попадания по плоти не скрываются.",
    "0=off | 1=on (default)", "0=выкл. | 1=вкл. (по умолчанию)")

add("cl_avfx_contact_blood_model", "toggle", P_GENERAL,
    "Wounds on models", "Раны на моделях",
    "Irregular wounds projected onto the opponent's model at the real hit "
    "point. They follow the animation instead of sliding, and expire on their "
    "own lifetime or when the model changes.",
    "Неровные раны, спроецированные на модель противника в реальной точке "
    "попадания. Они следуют за анимацией, а не скользят, и исчезают по своему "
    "времени жизни или при смене модели.",
    "0=off | 1=on (default)", "0=выкл. | 1=вкл. (по умолчанию)")

add("cl_avfx_contact_blood_spray", "toggle", P_GENERAL,
    "Sprays and fountains", "Брызги и фонтаны",
    "Ballistic blood in the air: droplets, filaments and mist thrown from the "
    "wound. Sustained fire builds a repeated fountain and it decays naturally "
    "after you release the trigger.",
    "Баллистическая кровь в воздухе: капли, нити и взвесь, выбрасываемые из "
    "раны. Непрерывный огонь наращивает повторяющийся фонтан, который "
    "естественно затухает после отпускания гашетки.",
    "0=off | 1=on (default)", "0=выкл. | 1=вкл. (по умолчанию)")

add("cl_avfx_contact_blood_surface", "toggle", P_GENERAL,
    "Stains on the world", "Пятна на мире",
    "Splashes, stains and running drips on real floors and walls, clipped to "
    "the actual surface so nothing hangs over an edge or runs through a wall.",
    "Брызги, пятна и потёки на реальных полах и стенах, обрезанные по "
    "настоящей поверхности, так что ничего не свисает за край и не течёт "
    "сквозь стену.",
    "0=off | 1=on (default)", "0=выкл. | 1=вкл. (по умолчанию)")

add("cl_avfx_contact_blood_corpse", "toggle", P_GENERAL,
    "Corpse pools", "Лужи у трупов",
    "Wound-fed leakage and a growing pool under a body, released only when "
    "death is actually proven. A disappearance on its own is never treated as "
    "a death, so no phantom pool appears.",
    "Вытекание из ран и растущая лужа под телом, выпускаемые только при "
    "реально доказанной смерти. Само по себе исчезновение никогда не "
    "считается смертью, поэтому призрачная лужа не появляется.",
    "0=off | 1=on (default)", "0=выкл. | 1=вкл. (по умолчанию)")

add("cl_avfx_contact_blood_water", "toggle", P_GENERAL,
    "Blood in water and puddles", "Кровь в воде и лужах",
    "Blood reaching real BSP water spreads as a short-lived dye film on the "
    "animated liquid surface; blood reaching an existing AVFX puddle stays "
    "inside its real boundary and ripples it.",
    "Кровь, попавшая в настоящую воду BSP, расходится недолгой красящей "
    "плёнкой по анимированной поверхности жидкости; кровь, попавшая в "
    "существующую лужу AVFX, остаётся в её реальных границах и даёт по ней "
    "круги.",
    "0=off | 1=on (default)", "0=выкл. | 1=вкл. (по умолчанию)")

for ch, en, ru in (("r", "Red", "Красный"), ("g", "Green", "Зелёный"),
                   ("b", "Blue", "Синий")):
    add(f"cl_avfx_contact_blood_{ch}", "range:2", P_GENERAL,
        f"Blood colour: {en.lower()}", f"Цвет крови: {ru.lower()}",
        f"{en} channel of the blood colour. The same colour is used for model "
        f"wounds, airborne blood and world stains; lighting may darken it but "
        f"never replaces it.",
        f"{ru} канал цвета крови. Один и тот же цвет используется для ран на "
        f"моделях, крови в воздухе и пятен на мире; освещение может его "
        f"затемнить, но не заменяет.",
        "0.00..1.00", "0.00..1.00")

add("cl_avfx_contact_blood_alpha", "range:2", P_GENERAL,
    "Blood opacity", "Непрозрачность крови",
    "Base opacity of every blood visual before age and lighting are applied.",
    "Базовая непрозрачность всех эффектов крови до применения возраста и "
    "освещения.",
    "0.00..1.00 | 0.92 default", "0.00..1.00 | 0.92 по умолчанию")

add("cl_avfx_contact_blood_amount", "range:2", P_GENERAL,
    "Blood amount", "Количество крови",
    "Global multiplier on how much blood a contact produces. It scales the "
    "emission, not the size of a single droplet.",
    "Общий множитель количества крови от одного контакта. Масштабирует объём "
    "выброса, а не размер отдельной капли.",
    "0.00..3.00 | 1.00 default", "0.00..3.00 | 1.00 по умолчанию")

add("cl_avfx_contact_blood_size", "range:2", P_GENERAL,
    "Blood size", "Размер крови",
    "Scales droplets, wounds and stains together.",
    "Масштабирует капли, раны и пятна вместе.",
    "0.25..3.00 | 1.00 default", "0.25..3.00 | 1.00 по умолчанию")

add("cl_avfx_contact_blood_velocity", "range:2", P_GENERAL,
    "Spray velocity", "Скорость брызг",
    "Initial speed of the blood leaving the wound. Higher values throw it "
    "farther before gravity and drag take over.",
    "Начальная скорость крови, покидающей рану. Более высокие значения "
    "отбрасывают её дальше, прежде чем возьмут своё гравитация и сопротивление.",
    "0.25..3.00 | 1.00 default", "0.25..3.00 | 1.00 по умолчанию")

add("cl_avfx_contact_blood_gravity", "range:2", P_GENERAL,
    "Gravity", "Гравитация",
    "How strongly airborne blood falls. 0.00 leaves it floating along its "
    "initial direction.",
    "Насколько сильно падает кровь в воздухе. 0.00 оставляет её лететь по "
    "исходному направлению.",
    "0.00..3.00 | 1.00 default", "0.00..3.00 | 1.00 по умолчанию")

add("cl_avfx_contact_blood_drag", "range:2", P_GENERAL,
    "Air drag", "Сопротивление воздуха",
    "How quickly airborne blood loses speed. Higher values make short, heavy "
    "spatter; lower values make long filaments.",
    "Как быстро кровь в воздухе теряет скорость. Большие значения дают "
    "короткие тяжёлые брызги, меньшие — длинные нити.",
    "0.10..3.00 | 1.00 default", "0.10..3.00 | 1.00 по умолчанию")

add("cl_avfx_contact_blood_spread", "range:2", P_GENERAL,
    "Spread", "Разлёт",
    "Angular width of the spray around the impact direction.",
    "Угловая ширина брызг вокруг направления попадания.",
    "0.10..3.00 | 1.00 default", "0.10..3.00 | 1.00 по умолчанию")

add("cl_avfx_contact_blood_viscosity", "range:2", P_GENERAL,
    "Viscosity", "Вязкость",
    "How thickly blood spreads and runs on a surface. Higher values keep it "
    "tight and slow; lower values let it spread wide and thin.",
    "Насколько густо кровь расходится и течёт по поверхности. Большие значения "
    "держат её плотной и медленной, меньшие дают широко растекаться.",
    "0.10..3.00 | 1.00 default", "0.10..3.00 | 1.00 по умолчанию")

add("cl_avfx_contact_blood_sustained", "range:2", P_GENERAL,
    "Sustained fire gain", "Усиление при непрерывном огне",
    "How much continuous fire on the same target builds the fountain. 0.00 "
    "makes every hit independent.",
    "Насколько непрерывный огонь по одной цели наращивает фонтан. 0.00 делает "
    "каждое попадание независимым.",
    "0.00..3.00 | 1.00 default", "0.00..3.00 | 1.00 по умолчанию")

add("cl_avfx_contact_blood_corpse_flow", "range:2", P_GENERAL,
    "Corpse flow rate", "Скорость вытекания у трупа",
    "How fast the stored blood leaves a proven corpse and feeds its pool.",
    "Как быстро накопленная кровь покидает доказанный труп и питает его лужу.",
    "0.00..3.00 | 1.00 default", "0.00..3.00 | 1.00 по умолчанию")

add("cl_avfx_contact_blood_model_lifetime", "range:0", P_GENERAL,
    "Wound lifetime", "Время жизни раны",
    "How long a wound stays on a living model. 0 disables model wounds "
    "entirely and purges the ones already there.",
    "Сколько рана держится на живой модели. 0 полностью отключает раны на "
    "моделях и убирает уже существующие.",
    "0..600 seconds | 45 default", "0..600 секунд | 45 по умолчанию")

add("cl_avfx_contact_blood_surface_lifetime", "range:0", P_GENERAL,
    "Stain lifetime", "Время жизни пятна",
    "How long a blood stain stays on the world. 0 disables persistent stains "
    "and purges the ones already there.",
    "Сколько пятно крови держится на мире. 0 отключает стойкие пятна и убирает "
    "уже существующие.",
    "0..600 seconds | 90 default", "0..600 секунд | 90 по умолчанию")

add("cl_avfx_contact_blood_corpse_lifetime", "range:0", P_GENERAL,
    "Corpse pool lifetime", "Время жизни лужи у трупа",
    "How long a corpse pool and its leak stay. 0 disables corpse pools "
    "entirely.",
    "Сколько держится лужа у трупа и её подтёк. 0 полностью отключает лужи у "
    "трупов.",
    "0..600 seconds | 120 default", "0..600 секунд | 120 по умолчанию")

add("cl_avfx_contact_decals", "toggle", P_DECALS,
    "Weapon surface marks", "Следы оружия на поверхностях",
    "Weapon- and material-specific impact marks on world surfaces: punctures, "
    "pellet clusters, plasma char, rail grooves and blast soot. Each mark is "
    "clipped to the real surface and never crosses an edge or a wall.",
    "Следы попаданий на поверхностях мира, зависящие от оружия и материала: "
    "пробоины, россыпи дробин, плазменный нагар, рельсовые борозды и копоть от "
    "взрыва. Каждый след обрезан по настоящей поверхности и никогда не "
    "переходит через край или сквозь стену.",
    "0=off | 1=on (default)", "0=выкл. | 1=вкл. (по умолчанию)")

add("cl_avfx_contact_decal_alpha", "range:2", P_DECALS,
    "Mark opacity", "Непрозрачность следа",
    "Base opacity of every weapon impact mark.",
    "Базовая непрозрачность всех следов попаданий оружия.",
    "0.00..1.00 | 0.95 default", "0.00..1.00 | 0.95 по умолчанию")

add("cl_avfx_contact_decal_size", "range:2", P_DECALS,
    "Mark size", "Размер следа",
    "Global multiplier on the size of every weapon impact mark.",
    "Общий множитель размера всех следов попаданий оружия.",
    "0.25..3.00 | 1.00 default", "0.25..3.00 | 1.00 по умолчанию")

add("cl_avfx_contact_decal_roughness", "range:2", P_DECALS,
    "Material response", "Отклик материала",
    "How strongly a mark takes on the surface it landed on. Higher values "
    "deepen the difference between a dry wall, wet stone and metal.",
    "Насколько сильно след перенимает поверхность, на которую лёг. Большие "
    "значения усиливают разницу между сухой стеной, мокрым камнем и металлом.",
    "0.00..2.00 | 1.00 default", "0.00..2.00 | 1.00 по умолчанию")

add("cl_avfx_contact_decal_lifetime", "range:0", P_DECALS,
    "Mark lifetime", "Время жизни следа",
    "How long a weapon impact mark stays. 0 disables persistent marks and "
    "purges the ones already there; the transient stock impact feedback is "
    "kept either way.",
    "Сколько держится след попадания. 0 отключает стойкие следы и убирает уже "
    "существующие; штатная мгновенная отдача от попадания сохраняется в любом "
    "случае.",
    "0..900 seconds | 120 default", "0..900 секунд | 120 по умолчанию")

add("cl_avfx_contact_vaporize", "toggle", P_DECALS,
    "Weapon vaporization", "Испарение от оружия",
    "Family switch for weapon-configured vaporization: a confident hit leaves "
    "scorched residue, layered smoke and heat. This is an additional visual "
    "family and never disables blood; each weapon's live and corpse blood "
    "coefficients decide that independently. The body-shaped vapor release "
    "needs proven death.",
    "Выключатель настраиваемого по оружию испарения: уверенное попадание "
    "оставляет обугленный остаток, слоистый дым и жар. Это дополнительное "
    "семейство эффектов, которое никогда не отключает кровь; кровь живой цели "
    "и трупа независимо задают коэффициенты оружия. Выброс пара по объёму "
    "тела требует доказанной смерти.",
    "0=off | 1=on (default)", "0=выкл. | 1=вкл. (по умолчанию)",
    short_en="Enable configured weapon vapor effects. Vaporization adds "
             "residue, smoke and heat; it never disables independently "
             "configured blood.",
    short_ru="Включить настроенное испарение от оружия. Оно добавляет "
             "остаток, дым и жар и никогда не отключает независимо "
             "настроенную кровь.")

add("cl_avfx_contact_vapor_residue", "range:2", P_DECALS,
    "Residue amount", "Количество остатка",
    "How much scorched residue a vaporizing hit leaves on the target and the "
    "nearest valid surface.",
    "Сколько обугленного остатка оставляет испаряющее попадание на цели и "
    "ближайшей подходящей поверхности.",
    "0.00..3.00 | 1.00 default", "0.00..3.00 | 1.00 по умолчанию")

add("cl_avfx_contact_vapor_residue_lifetime", "range:0", P_DECALS,
    "Residue lifetime", "Время жизни остатка",
    "How long vaporization residue stays. 0 disables it.",
    "Сколько держится остаток от испарения. 0 отключает его.",
    "0..600 seconds | 6 default", "0..600 секунд | 6 по умолчанию")

add("cl_avfx_contact_vapor_smoke", "range:2", P_DECALS,
    "Smoke amount", "Количество дыма",
    "How many smoke lobes rise from a vaporized target.",
    "Сколько клубов дыма поднимается от испарённой цели.",
    "0.00..3.00 | 1.00 default", "0.00..3.00 | 1.00 по умолчанию")

add("cl_avfx_contact_vapor_smoke_lifetime", "range:0", P_DECALS,
    "Smoke lifetime", "Время жизни дыма",
    "How long each smoke lobe lives. 0 disables the smoke.",
    "Сколько живёт каждый клуб дыма. 0 отключает дым.",
    "0..60 seconds | 2 default", "0..60 секунд | 2 по умолчанию")

add("cl_avfx_contact_vapor_smoke_height", "range:2", P_DECALS,
    "Smoke rise height", "Высота подъёма дыма",
    "How high the smoke climbs above the body volume.",
    "Насколько высоко дым поднимается над объёмом тела.",
    "0.25..3.00 | 1.00 default", "0.25..3.00 | 1.00 по умолчанию")

add("cl_avfx_contact_vapor_heat_haze", "toggle", P_DECALS,
    "Heat shimmer", "Марево от жара",
    "Short-lived air distortion over a vaporized body. It is optional by "
    "backend capability: where the renderer cannot provide it, the rest of the "
    "vaporization is unchanged and nothing is substituted.",
    "Кратковременное искажение воздуха над испарённым телом. Опционально по "
    "возможностям бэкенда: там, где рендер его не даёт, остальное испарение не "
    "меняется и ничем не подменяется.",
    "0=off | 1=on (default)", "0=выкл. | 1=вкл. (по умолчанию)")

add("cl_avfx_contact_debris", "toggle", P_DEBRIS,
    "Surface debris", "Осколки поверхностей",
    "Physical chips and fragments thrown from the real impact surface. The "
    "amount and size remain weapon-specific below.",
    "Физические щепки и осколки, отлетающие от реальной поверхности удара. "
    "Количество и размер дополнительно задаются для каждого оружия.",
    "0=off | 1=on (default)", "0=выкл. | 1=вкл. (по умолчанию)")
add("cl_avfx_contact_debris_amount", "range:2", P_DEBRIS,
    "Global debris amount", "Общее количество осколков",
    "Global multiplier for every weapon's debris count.",
    "Общий множитель количества осколков для всего оружия.",
    "0.00..3.00 | 1.00 default", "0.00..3.00 | 1.00 по умолчанию")
add("cl_avfx_contact_debris_size", "range:2", P_DEBRIS,
    "Global debris size", "Общий размер осколков",
    "Global multiplier for fragment size, independent from count.",
    "Общий множитель размера осколков, независимый от количества.",
    "0.25..3.00 | 1.00 default", "0.25..3.00 | 1.00 по умолчанию")
add("cl_avfx_contact_debris_lifetime", "range:2", P_DEBRIS,
    "Debris lifetime", "Время жизни осколков",
    "How long airborne surface fragments remain visible.",
    "Сколько времени видны летящие осколки поверхности.",
    "0.10..5.00 seconds | 1.20 default",
    "0.10..5.00 секунды | 1.20 по умолчанию")
add("cl_avfx_contact_debris_gravity", "range:2", P_DEBRIS,
    "Debris gravity", "Гравитация осколков",
    "Gravity multiplier for surface fragments.",
    "Множитель гравитации для осколков поверхности.",
    "0.00..3.00 | 1.00 default", "0.00..3.00 | 1.00 по умолчанию")

add("cl_avfx_contact_blood_scene_reflection", "toggle", P_REFLECT,
    "Blood-pool scene reflection (SSR)", "Отражение сцены в крови (SSR)",
    "Real screen-space reflection in horizontal blood sheets. Blood owns one "
    "SSR layer on BSP and Surface Materials; on AVFX puddles or water it "
    "inherits the existing liquid reflection to prevent a duplicate pass.",
    "Настоящее экранное отражение в горизонтальных слоях крови. На BSP и "
    "Surface Materials кровь владеет одним слоем SSR; на лужах AVFX и воде "
    "она наследует отражение жидкости без дублирующего прохода.",
    "0=off (default) | 1=on", "0=выкл. (по умолчанию) | 1=вкл.")
add("cl_avfx_contact_blood_scene_reflection_strength", "range:2", P_REFLECT,
    "Scene reflection strength", "Сила отражения сцены",
    "Strength of the world/static SSR contribution in blood.",
    "Сила отражения статического мира в крови.",
    "0.00..1.00 | 0.55 default", "0.00..1.00 | 0.55 по умолчанию")
add("cl_avfx_contact_blood_scene_reflection_quality",
    "pairs:Low 0 Medium 1 High 2 Ultra 3", P_REFLECT,
    "Scene reflection quality", "Качество отражения сцены",
    "SSR march precision. Higher values are crisper and cost more GPU time.",
    "Точность трассировки SSR. Выше — чётче и дороже для GPU.",
    "0=Low | 1=Medium (default) | 2=High | 3=Ultra",
    "0=Низкое | 1=Среднее (по умолчанию) | 2=Высокое | 3=Ультра",
    '--items-ru "Низкое|Среднее|Высокое|Ультра"')
add("cl_avfx_contact_blood_model_reflection", "toggle", P_REFLECT,
    "Blood-pool model reflection", "Отражение моделей в крови",
    "Coloured local model reflections clipped to actual horizontal blood "
    "footprints. At least one category below must be enabled.",
    "Цветные локальные отражения моделей, обрезанные по настоящим пятнам "
    "крови. Нужно включить хотя бы одну категорию ниже.",
    "0=off (default) | 1=on", "0=выкл. (по умолчанию) | 1=вкл.")
add("cl_avfx_contact_blood_model_reflection_strength", "range:2", P_REFLECT,
    "Model reflection strength", "Сила отражения моделей",
    "Opacity of coloured model reflections in blood.",
    "Непрозрачность цветных отражений моделей в крови.",
    "0.00..1.00 | 0.65 default", "0.00..1.00 | 0.65 по умолчанию")
add("cl_avfx_contact_blood_model_reflection_quality",
    "pairs:Performance 0 Medium 1 Quality 2 Ultra 3 Extra 4", P_REFLECT,
    "Model reflection quality", "Качество отражения моделей",
    "Controls receiver population and distance before model replay work.",
    "Управляет числом принимающих пятен и дистанцией до повтора моделей.",
    "0=Performance | 1=Medium | 2=Quality (default) | 3=Ultra | 4=Extra",
    "0=Производительность | 1=Среднее | 2=Качество (по умолчанию) | 3=Ультра | 4=Экстра",
    '--items-ru "Производительность|Среднее|Качество|Ультра|Экстра"')

for _suffix, _en, _ru in (
        ("weapons", "Pickup weapons", "Подбираемое оружие"),
        ("armor", "Armor", "Броня"),
        ("items", "Items", "Предметы"),
        ("actors", "Players and monsters", "Игроки и монстры"),
        ("projectiles", "Projectiles and rail beam", "Снаряды и луч рейлгана")):
    add(f"cl_avfx_contact_blood_model_reflection_{_suffix}", "toggle", P_REFLECT,
        f"Category: {_en}", f"Категория: {_ru}",
        f"Allow {_en.lower()} to reflect in blood pools.",
        f"Разрешить отражение категории «{_ru}» в лужах крови.",
        "0=off (default) | 1=on", "0=выкл. (по умолчанию) | 1=вкл.")

add("cl_avfx_contact_blood_reflection_distort", "range:2", P_REFLECT,
    "Reflection distortion", "Искажение отражения",
    "Optional moving-liquid distortion shared by blood SSR and model reflection.",
    "Необязательная жидкая рябь для SSR и отражения моделей в крови.",
    "0.00..1.00 | 0.00 default", "0.00..1.00 | 0.00 по умолчанию")
add("cl_avfx_contact_blood_reflection_distort_speed", "range:2", P_REFLECT,
    "Distortion speed", "Скорость искажения",
    "Travel speed of reflection ripples; 0 freezes their animation.",
    "Скорость движения ряби отражения; 0 останавливает её движение.",
    "0.00..5.00 | 1.00 default", "0.00..5.00 | 1.00 по умолчанию")

BUDGET_TEXT = {
    "cl_avfx_contact_max_targets": (
        "Tracked targets", "Отслеживаемых целей",
        "How many opponents keep their own wound, burst and reservoir state at "
        "once. The least recently hit target is dropped first.",
        "Сколько противников одновременно держат собственное состояние ран, "
        "серии и запаса крови. Первой отбрасывается наименее давно задетая цель.",
        "1..64 | 32 default", "1..64 | 32 по умолчанию"),
    "cl_avfx_contact_max_droplets": (
        "Airborne droplets", "Капель в воздухе",
        "Hard cap on visible blood droplets. The active quality tier may lower "
        "it further; it can never raise it.",
        "Жёсткий лимит видимых капель крови. Активный уровень качества может "
        "его понизить, но никогда не повышает.",
        "0..2048 | 768 default", "0..2048 | 768 по умолчанию"),
    "cl_avfx_contact_max_collision_probes": (
        "Collision traces per frame", "Трассировок столкновений за кадр",
        "How many representative droplet trajectories may be traced against "
        "the world each frame. Untraced droplets render as satellites of a "
        "traced one.",
        "Сколько представительных траекторий капель можно трассировать по миру "
        "за кадр. Нетрассированные капли рисуются спутниками трассированной.",
        "0..512 | 192 default", "0..512 | 192 по умолчанию"),
    "cl_avfx_contact_max_model_marks": (
        "Wounds on models", "Ран на моделях",
        "Hard cap on animated wounds across every target at once.",
        "Жёсткий лимит анимированных ран сразу по всем целям.",
        "0..256 | 96 default", "0..256 | 96 по умолчанию"),
    "cl_avfx_contact_max_surface_blood": (
        "World blood marks", "Следов крови на мире",
        "Hard cap on blood stains, drips and pools present in the world.",
        "Жёсткий лимит пятен, потёков и луж крови, присутствующих в мире.",
        "0..1024 | 384 default", "0..1024 | 384 по умолчанию"),
    "cl_avfx_contact_max_decals": (
        "Weapon marks", "Следов оружия",
        "Hard cap on weapon impact marks present in the world.",
        "Жёсткий лимит следов попаданий оружия, присутствующих в мире.",
        "0..1536 | 512 default", "0..1536 | 512 по умолчанию"),
    "cl_avfx_contact_max_vapor": (
        "Vapor records", "Записей пара",
        "Hard cap on vaporization residue, smoke and shimmer records.",
        "Жёсткий лимит записей остатка, дыма и марева от испарения.",
        "0..512 | 128 default", "0..512 | 128 по умолчанию"),
    "cl_avfx_contact_max_debris": (
        "Surface debris", "Осколков поверхности",
        "Hard cap on airborne surface fragments across all weapon impacts.",
        "Жёсткий лимит летящих осколков поверхности от всего оружия.",
        "0..1024 | 512 default", "0..1024 | 512 по умолчанию"),
}

for _name, (_en, _ru, _ed, _rd, _ev, _rv) in BUDGET_TEXT.items():
    add(_name, "range:0", P_BUDGET, _en, _ru, _ed, _rd, _ev, _rv)


# --------------------------------------------------------------------------
# Registry
# --------------------------------------------------------------------------

def read_registry():
    simple, weapons = [], []
    with open(DATA_INC, "r", encoding="utf-8") as fh:
        for line in fh:
            s = line.strip()
            m = re.match(r'Q2PX_CONTACT_CVAR\(\s*"([^"]+)"\s*,\s*"([^"]*)"\s*,'
                         r'\s*(\w+)\s*,\s*([0-9.f-]+)\s*,\s*([0-9.f-]+)\s*,'
                         r'\s*(\w+)\s*,\s*(\w+)\s*\)', s)
            if m:
                simple.append(dict(name=m.group(1), default=m.group(2),
                                   type=m.group(3),
                                   lo=float(m.group(4).rstrip("f")),
                                   hi=float(m.group(5).rstrip("f")),
                                   group=m.group(6), owned=m.group(7)))
                continue
            m = re.match(r'Q2PX_CONTACT_WEAPON\(\s*([a-z0-9_]+)\s*,', s)
            if m:
                weapons.append(m.group(1))
    return simple, weapons


def esc(s):
    return s.replace('"', "'")


def widget_row(name, meta, desc):
    """Render one settings row."""
    w = meta["widget"]
    common = (f'--q2prox --live --status "{esc(meta["short_en"])}" '
              f'--status-ru "{esc(meta["short_ru"])}" '
              f'--name-ru "{esc(meta["ru_name"])}"')
    if w == "toggle":
        return (f'    toggle {common} --items-ru "Выкл.|Вкл." '
                f'"{esc(meta["en_name"])}" {name}')
    if w.startswith("range:"):
        prec = int(w.split(":")[1])
        step = 0.05 if prec == 2 else 1
        if prec == 0:
            step = max(1, int(round((desc["hi"] - desc["lo"]) / 60.0)))
            return (f'    range {common} '
                    f'"{esc(meta["en_name"])}" {name} '
                    f'{int(desc["lo"])} {int(desc["hi"])} {step}')
        return (f'    range {common} --precision {prec} '
                f'"{esc(meta["en_name"])}" {name} '
                f'{desc["lo"]:.2f} {desc["hi"]:.2f} {step}')
    if w.startswith("pairs:"):
        spec = w.split(":", 1)[1]
        pairs = []
        parts = spec.split()
        for i in range(0, len(parts), 2):
            pairs.append(f'"{parts[i]}" {parts[i + 1]}')
        return (f'    pairs {common} {meta["extra"]} '
                f'"{esc(meta["en_name"])}" {name} ' + " ".join(pairs))
    raise AssertionError(f"unknown widget for {name}")


def build_menu(simple, weapons):
    by_name = {d["name"]: d for d in simple}
    out = [MARK_BEGIN]

    # ---- hub ----
    out += [
        "begin q2prox_avfx_contact_presets",
        '    title "AVFX Player Contact Presets"',
        '    title-ru "Пресеты контактов игрока AVFX"',
        "    style --no-compact",
        '    section --name-ru "Factory" "Factory"',
        '    action --q2prox --status "Balanced Factory profile: the shipped '
        'defaults for every contact setting." --status-ru "Заводской профиль '
        '«Сбалансированный»: поставляемые значения по умолчанию для всех '
        'контактных настроек." --name-ru "Базовые" "Basic" pushmenu '
        "q2prox_avfx_contact_factory_basic",
        '    action --q2prox --status "Extra Factory profiles: Cinematic Extra '
        '(heavier amount, longer lifetimes, Extra quality) and Bloody World '
        '(the project owner\'s own tuning)." --status-ru '
        '"Заводские профили «Экстра»: «Кинематографичный Extra» (больше '
        'количества, дольше время жизни, качество «Экстра») и «Кровавый мир» '
        '(авторская настройка владельца проекта)." --name-ru "Экстра" "Extra" '
        'pushmenu q2prox_avfx_contact_factory_extra',
        '    section --name-ru "Пользовательские (глобальные)" '
        '"Custom (global)"',
        '    action --q2prox --status "Open 12 global Player Contact preset '
        'slots shared by every mod." --status-ru "Открывает 12 глобальных '
        'пользовательских пресетов контактов, общих для всех модов." '
        '--name-ru "Пользовательские (глобальные)" "Custom (global)" pushmenu '
        "q2prox_avfx_contact_custom_global",
        '    section --name-ru "Настройки" "Settings"',
        '    action --q2prox --status "Open every Player Contact Effect '
        'setting: blood, marks, vaporization, budgets and per-weapon '
        'behaviour." --status-ru "Открывает все настройки контактных эффектов '
        'игрока: кровь, следы, испарение, бюджеты и поведение по оружию." '
        '--name-ru "Настройки контактных эффектов..." '
        '"Player Contact Effect settings..." pushmenu '
        "q2prox_avfx_contact_settings",
        '    action --q2prox --refresh --status "Reset every Player Contact '
        'setting to its Factory default and clear the contact state. Ordinary '
        'AVFX settings are not touched." --status-ru "Сбрасывает все '
        'контактные настройки к заводским и очищает контактное состояние. '
        'Обычные настройки AVFX не затрагиваются." --name-ru "Сбросить '
        'контактные настройки" "Reset contact settings" '
        '"cl_avfx_contact_defaults; q2prox_cfg_save_local"',
        '    section --name-ru "Информация" "Info"',
        '    action --q2prox --status "What this layer does, what it never '
        'does, and how its presets stay separate from the ordinary AVFX '
        'presets." --status-ru "Что делает этот слой, чего он не делает '
        'никогда и как его пресеты остаются отдельными от обычных пресетов '
        'AVFX." --name-ru "Информация" "Info" pushmenu '
        "q2prox_avfx_contact_info",
        "end",
        "",
    ]

    # ---- Factory pages: (block, title_en, title_ru, [profiles]) ----
    factory_pages = (
        ("q2prox_avfx_contact_factory_basic", "Factory: Basic", "Factory: Базовые", [
            ("balanced", "Balanced", "Сбалансированный",
             "Load the Balanced Factory profile: every contact setting "
             "at its shipped default, quality High.",
             "Загружает заводской профиль «Сбалансированный»: все контактные "
             "настройки на поставляемых значениях, качество «Высокое»."),
        ]),
        ("q2prox_avfx_contact_factory_extra", "Factory: Extra", "Factory: Экстра", [
            ("cinematic_extra", "Cinematic Extra", "Кинематографичный Extra",
             "Load the Cinematic Extra Factory profile: the same "
             "weapon behaviour with more blood, longer lifetimes and the Extra "
             "quality tier.",
             "Загружает заводской профиль «Кинематографичный Extra»: то же "
             "поведение оружия, но больше крови, дольше время жизни и уровень "
             "качества «Экстра»."),
            ("bloody_world", "Bloody World", "Кровавый мир",
             "Load the Bloody World Extra profile: the project owner's own "
             "tuning - heavy, long-lived blood, large pools, scene "
             "reflections on, Extra quality.",
             "Загружает профиль «Кровавый мир»: авторская настройка владельца "
             "проекта — много долгоживущей крови, большие лужи, включённые "
             "отражения сцены, качество «Экстра»."),
        ]),
    )
    for block, title_en, title_ru, profiles in factory_pages:
        out += [
            f"begin {block}",
            f'    title "{title_en}"',
            f'    title-ru "{title_ru}"',
            "    style --no-compact",
        ]
        for pid, name_en, name_ru, desc_en, desc_ru in profiles:
            out.append(
                f'    action --q2prox --refresh --status "{desc_en}" '
                f'--status-ru "{desc_ru}" --name-ru "{name_ru}" "{name_en}" '
                f'"cl_avfx_contact_preset_load_factory {pid}; q2prox_cfg_save_local"')
        out += ["end", ""]

    # ---- custom global slots ----
    out.append("begin q2prox_avfx_contact_custom_global")
    out.append('    title "Player Contact Presets (Global)"')
    out.append('    title-ru "Пресеты контактов (глобальные)"')
    out.append("    style --no-compact")
    for slot in range(1, 13):
        out.append(f'    custompresetname --contact --color "#c8d8e4" {slot}')
        out.append(
            f'    action --color "#9fb6c6" --q2prox --refresh --status '
            f'"Load global Player Contact preset slot {slot}." --status-ru '
            f'"Загрузить глобальный пресет контактов {slot}." --name-ru '
            f'"Загрузить" "Load" "ui_avfx_contact_load_global_custom {slot}"')
        out.append(
            f'    action --color "#b7c2ca" --q2prox --refresh --status '
            f'"Save the current Player Contact settings to global slot '
            f'{slot}." --status-ru "Сохранить текущие контактные настройки в '
            f'глобальный пресет {slot}." --name-ru "Сохранить" "Save" '
            f'"ui_avfx_contact_save_global_custom {slot}"')
        out.append(
            f'    action --color "#94a5b2" --q2prox --status "Rename global '
            f'Player Contact preset slot {slot}." --status-ru "Переименовать '
            f'глобальный пресет контактов {slot}." --name-ru "Переименовать" '
            f'"Rename" "ui_avfx_contact_rename_global_custom {slot}"')
    out.append("end")
    out.append("")

    # ---- settings hub ----
    out += [
        "begin q2prox_avfx_contact_settings",
        '    title "Player Contact Effects"',
        '    title-ru "Контактные эффекты игрока"',
        "    style --no-compact",
        '    action --q2prox --status "Choose live and demo contact sources." --status-ru "Источники эффектов в игре и демках." --name-ru "Где действуют эффекты..." "Effect sources..." pushmenu q2prox_avfx_contact_sources',
        '    action --q2prox --status "Layer master, quality, distance and '
        'every blood control." --status-ru "Мастер слоя, качество, дистанция и '
        'все настройки крови." --name-ru "Общие и кровь..." '
        '"General and blood..." pushmenu q2prox_avfx_contact_general',
        '    action --q2prox --status "Weapon surface marks and BFG '
        'vaporization." --status-ru "Следы оружия на поверхностях и испарение '
        'от BFG." --name-ru "Следы и испарение..." "Marks and vaporization..." '
        "pushmenu q2prox_avfx_contact_decals_vapor",
        '    action --q2prox --status "Physical surface fragments and their '
        'global simulation controls." --status-ru "Физические осколки '
        'поверхностей и общие параметры их движения." --name-ru '
        '"Осколки поверхностей..." "Surface debris..." pushmenu '
        'q2prox_avfx_contact_debris',
        '    action --q2prox --status "Independent SSR and model reflections '
        'in blood sheets." --status-ru "Независимые SSR и отражения моделей '
        'в слоях крови." --name-ru "Отражения в крови..." '
        '"Blood reflections..." pushmenu q2prox_avfx_contact_reflections',
        '    action --q2prox --status "Hard caps on everything the layer keeps '
        'alive at once." --status-ru "Жёсткие лимиты на всё, что слой держит '
        'одновременно." --name-ru "Бюджеты..." "Budgets..." pushmenu '
        "q2prox_avfx_contact_budgets",
    ]
    for block, en, ru, _ids in WEAPON_PAGES:
        out.append(
            f'    action --q2prox --status "Per-weapon blood, corpse pool and '
            f'mark behaviour: {en.split(": ")[1]}." --status-ru '
            f'"Поведение крови, лужи у трупа и следа по оружию: '
            f'{ru.split(": ")[1]}." --name-ru "{ru}..." "{en}..." pushmenu '
            f"{block}")
    out.append("end")
    out.append("")

    # ---- settings pages ----
    pages = [
        (P_SOURCES, "Effect sources", "Где действуют эффекты"),
        (P_GENERAL, "General and blood", "Общие и кровь"),
        (P_DECALS, "Marks and vaporization", "Следы и испарение"),
        (P_DEBRIS, "Surface debris", "Осколки поверхностей"),
        (P_REFLECT, "Blood reflections", "Отражения в крови"),
        (P_BUDGET, "Budgets", "Бюджеты"),
    ]
    for page, title_en, title_ru in pages:
        out.append(f"begin {page}")
        out.append(f'    title "{title_en}"')
        out.append(f'    title-ru "{title_ru}"')
        out.append("    style --no-compact")
        for d in simple:
            meta = T.get(d["name"])
            if not meta or meta["page"] != page:
                continue
            out.append(widget_row(d["name"], meta, d))
        out.append("end")
        out.append("")

    # ---- weapon pages ----
    for block, title_en, title_ru, ids in WEAPON_PAGES:
        out.append(f"begin {block}")
        out.append(f'    title "{title_en}"')
        out.append(f'    title-ru "{title_ru}"')
        out.append("    style --no-compact")
        for wid in ids:
            en_w, ru_w = next((e, r) for i, e, r in WEAPONS if i == wid)
            out.append(f'    section --name-ru "{ru_w}" "{en_w}"')
            for suffix in WEAPON_SUFFIXES:
                name = f"cl_avfx_contact_weapon_{wid}_{suffix}"
                en_n, ru_n, en_d, ru_d, en_v, ru_v = SUFFIX_TEXT[suffix]
                en_name = en_n.format(en=en_w)
                ru_name = ru_n.format(ru=ru_w)
                en_desc = en_d.format(en=en_w)
                ru_desc = ru_d.format(ru=ru_w)
                common = (f'--q2prox --live --status "{esc(en_desc)}" '
                          f'--status-ru "{esc(ru_desc)}" '
                          f'--name-ru "{esc(ru_name)}"')
                if suffix in ("enable", "vaporize"):
                    out.append(f'    toggle {common} --items-ru "Выкл.|Вкл." '
                               f'"{esc(en_name)}" {name}')
                elif suffix == "debris_size":
                    out.append(f'    range {common} --precision 2 '
                               f'"{esc(en_name)}" {name} 0.25 4.00 0.05')
                else:
                    out.append(f'    range {common} --precision 2 '
                               f'"{esc(en_name)}" {name} 0.00 4.00 0.05')
                if by_name:
                    pass
        out.append("end")
        out.append("")

    # ---- info ----
    out += [
        "begin q2prox_avfx_contact_info",
        '    title "Player Contact Effects: info"',
        '    title-ru "Контактные эффекты игрока: информация"',
        "    style --no-compact",
        '    section --name-ru "Что это" "What this is"',
        '    action --q2prox --status "Blood effects and weapon impact marks '
        'are configured independently. Weapon vaporization adds scorched '
        'residue, smoke and heat alongside blood; it never disables it." '
        '--status-ru "Кровь и следы попаданий настраиваются независимо. '
        'Испарение от оружия добавляет обугленный остаток, дым и жар '
        'одновременно с кровью и никогда её не отключает." --name-ru '
        '"Эффекты от ваших попаданий" "Effects from your own hits" '
        '"echo Player Contact Effects: effects from your own weapon hits."',
        '    section --name-ru "Чего он не делает" "What it never does"',
        '    action --q2prox --status "It changes nothing about the game '
        'itself: no server authority, no damage, no hit registration, no '
        'prediction, no demo format, no entity visibility and no networking. '
        'It works on ordinary Quake II and Q2PRO servers with no server mod, '
        'and it never shows your own blood from damage you took." '
        '--status-ru "Он не меняет ничего в самой игре: ни серверной власти, '
        'ни урона, ни регистрации попаданий, ни предсказания, ни формата '
        'демо, ни видимости сущностей, ни сети. Работает на обычных серверах '
        'Quake II и Q2PRO без серверного мода и никогда не показывает вашу '
        'собственную кровь от полученного урона." --name-ru '
        '"Только изображение" "Presentation only" '
        '"echo Player Contact Effects: presentation only."',
        '    section --name-ru "Пресеты" "Presets"',
        '    action --q2prox --status "Player Contact presets and ordinary '
        'AVFX presets are separate in both directions: loading one never '
        'changes the other. The 12 custom slots are global files shared by '
        'every mod." --status-ru "Пресеты контактов и обычные пресеты AVFX '
        'раздельны в обе стороны: загрузка одного никогда не меняет другой. '
        '12 пользовательских слотов — глобальные файлы, общие для всех '
        'модов." --name-ru "Отдельные от обычных пресетов AVFX" '
        '"Separate from ordinary AVFX presets" '
        '"echo Player Contact presets are independent of ordinary AVFX presets."',
        "end",
        "",
        MARK_END,
    ]
    return "\n".join(out) + "\n"


def build_cvarinfo(simple, weapons):
    out = ["/* GENERATED by tools/gen_avfx_contact_ui.py - DO NOT EDIT.",
           " *",
           " * Bilingual cvar info for every Player Contact Effects cvar.  The",
           " * SAME authored table generates the menu rows, so a row and its",
           " * hover tooltip can never disagree (Hard Rule #26).",
           " */",
           ""]
    for d in simple:
        meta = T.get(d["name"])
        assert meta, f"no authored text for {d['name']}"
        out += [
            f'    {{ "{d["name"]}",',
            f'      "{meta["en_desc"]}",',
            f'      "{meta["en_vals"]}",',
            "      QX,",
            f'      "{meta["ru_desc"]}",',
            f'      "{meta["ru_vals"]}" }},',
        ]
    for wid in weapons:
        en_w, ru_w = next((e, r) for i, e, r in WEAPONS if i == wid)
        for suffix in WEAPON_SUFFIXES:
            name = f"cl_avfx_contact_weapon_{wid}_{suffix}"
            _en_n, _ru_n, en_d, ru_d, en_v, ru_v = SUFFIX_TEXT[suffix]
            out += [
                f'    {{ "{name}",',
                f'      "{en_d.format(en=en_w)}",',
                f'      "{en_v}",',
                "      QX,",
                f'      "{ru_d.format(ru=ru_w)}",',
                f'      "{ru_v}" }},',
            ]
    # Session-only diagnostics: registered, so they need info too.
    out += [
        '    { "cl_avfx_contact_debug",',
        '      "Session-only Player Contact tracing. Costs exactly zero while '
        'off: no probe, counter, timer or print runs. Never written to any cfg '
        'or preset, so it is off again after a restart.",',
        '      "0=off (default) | 1=on for this session | 2=verbose | 3=+surface pass without depth test | 4=+pass tint: magenta=reflection lift, green=pigment, cyan=wounds",',
        "      QX,",
        '      "Трассировка контактного слоя только на сессию. При выключении '
        'стоит ровно ноль: не выполняется ни один зонд, счётчик, таймер или '
        'вывод. Никогда не пишется в cfg и пресеты, поэтому после перезапуска '
        'снова выключена.",',
        '      "0=выкл. (по умолчанию) | 1=вкл. на эту сессию | 2=подробно | 3=+проход луж без теста глубины | 4=+подкраска проходов: маджента=SSR-подмес, зелёный=пигмент, циан=раны" },',
        '    { "cl_avfx_contact_profile",',
        '      "Session-only Player Contact timing. Measures the simulation and '
        'submission cost of this layer. Costs exactly zero while off and is '
        'never written to any cfg or preset.",',
        '      "0=off (default) | 1=on for this session",',
        "      QX,",
        '      "Замер времени контактного слоя только на сессию. Измеряет '
        'стоимость симуляции и отправки этого слоя. При выключении стоит ровно '
        'ноль и никогда не пишется в cfg и пресеты.",',
        '      "0=выкл. (по умолчанию) | 1=вкл. на эту сессию" },',
    ]
    return "\n".join(out) + "\n"


def splice(path, block):
    with open(path, "r", encoding="utf-8", newline="") as fh:
        text = fh.read()
    if MARK_BEGIN in text:
        start = text.index(MARK_BEGIN)
        end = text.index(MARK_END) + len(MARK_END)
        # Preserve the separator after the marker. Consuming one byte and
        # dropping the generated newline glued the next menu to a comment on
        # repeated runs (the accepted MP lighting hub disappeared).
        out = text[:start] + block.rstrip("\r\n") + text[end:]
    else:
        out = text.rstrip(chr(10)) + chr(10) * 2 + block
    if not out.endswith(chr(10)):
        out += chr(10)
    return out


def main():
    check_only = "--check-only" in sys.argv
    simple, weapons = read_registry()
    owned = [d for d in simple if d["owned"] == "OWNED"]

    missing = [d["name"] for d in owned if d["name"] not in T]
    if missing:
        print("AVFX CONTACT UI: RED - no authored text for: "
              + ", ".join(missing))
        return 1
    extra = [n for n in T if n not in {d["name"] for d in owned}]
    if extra:
        print("AVFX CONTACT UI: RED - authored text for unknown cvars: "
              + ", ".join(extra))
        return 1

    menu_block = build_menu(owned, weapons)
    cvarinfo = build_cvarinfo(owned, weapons)
    new_menus = {path: splice(path, menu_block) for path in MENUS}

    if check_only:
        failures = 0
        for path, new_menu in new_menus.items():
            with open(path, "r", encoding="utf-8", newline="") as fh:
                if fh.read() != new_menu:
                    print(f"AVFX CONTACT UI: RED - "
                          f"{os.path.basename(path)} block is stale")
                    failures += 1
        if not os.path.exists(CVARINFO):
            print("AVFX CONTACT UI: RED - missing q2prox_cvar_info_contact.inc")
            failures += 1
        else:
            with open(CVARINFO, "r", encoding="utf-8", newline="") as fh:
                if fh.read() != cvarinfo:
                    print("AVFX CONTACT UI: RED - cvar info block is stale")
                    failures += 1
        if failures:
            print("AVFX CONTACT UI: RED")
            return 1
        print(f"  {len(owned)} simple + {len(weapons) * 5} weapon cvars "
              f"covered in menu and cvar info")
        print("AVFX CONTACT UI: GREEN")
        return 0

    for path, new_menu in new_menus.items():
        with open(path, "w", encoding="utf-8", newline="\n") as fh:
            fh.write(new_menu)
    with open(CVARINFO, "w", encoding="utf-8", newline="\n") as fh:
        fh.write(cvarinfo)
    print(f"  menu block + cvar info written for {len(owned)} simple and "
          f"{len(weapons) * 5} weapon cvars")
    print("AVFX CONTACT UI: GREEN")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
