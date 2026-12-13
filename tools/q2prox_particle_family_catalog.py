#!/usr/bin/env python3
"""Q2PRO-X 1.6 SPRGB-1 — canonical Particle Family catalog.

THIS FILE IS THE SINGLE SOURCE OF TRUTH for every semantic particle family
exposed by SPRGB-1.  Everything else is generated from it or checked against it:

  src/client/q2prox_particle_families.inc            (X-macro table + shade LUT)
  src/client/ui/q2pro-x.menu2  (generated regions)   (RU/EN menu)
  src/client/q2prox_cvar_info_q2prox.c               (generated region, EN+RU)
  doc/manifests/Q2PROX_PARTICLE_COVERAGE_MANIFEST.md (Coverage Manifest)
  tools/check_q2prox_particle_family_contract.py     (guard)

Run `python tools/gen_q2prox_particle_families.py` after editing this file.

------------------------------------------------------------------------------
Colour model (see the Coverage Manifest for the full derivation)
------------------------------------------------------------------------------
Every stock producer selects an 8-bit palette index.  In *Stock* mode the index
is written unchanged, so the output is byte-identical to the engine without
SPRGB-1.  In *Custom* mode the producer's index is converted to

    shade      = STOCK_SHADE[index] / 255            (STOCK_SHADE = max(r,g,b))
    rgb        = reference_rgb * shade
    alpha byte = 0 for palette index 255, else 255   (stock transparency rule)

`reference_rgb` defaults to the family's own base colour normalised to full
brightness (base_rgb / max(base_rgb)), so the family's BASE sample reproduces
its stock colour EXACTLY under Custom mode, and the rest of the ramp keeps the
stock brightness curve in the chosen hue.  Pure grey ramps (base index 0 and
friends) use a white reference and therefore reproduce the whole ramp exactly.

STOCK_SHADE is derived from the canonical Quake II palette
(`pics/colormap.pcx` in `baseq2/PAK0.PAK`), captured once and embedded, so the
client needs no renderer palette dependency at spawn time.
"""

from __future__ import annotations

import struct
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

# --------------------------------------------------------------------------
# Palette
# --------------------------------------------------------------------------

PALETTE_PAK = Path(__import__("os").environ.get("Q2PROX_STOCK_PAK0", "pak0.pak"))  # stock Quake II baseq2/pak0.pak (commercial data, not in this repository)
PALETTE_ENTRY = "pics/colormap.pcx"
# SHA256 of the 768 palette bytes actually used, recorded so a silent asset
# swap is detectable.
PALETTE_SHA256_PREFIX = "5b27187f27c0c825"


def load_stock_palette() -> list[tuple[int, int, int]]:
    """Return the 256-entry stock Quake II palette from the canonical PAK."""
    data = PALETTE_PAK.read_bytes()
    if data[:4] != b"PACK":
        raise RuntimeError(f"{PALETTE_PAK} is not a PACK file")
    dirofs, dirlen = struct.unpack_from("<ii", data, 4)
    blob = None
    for i in range(dirlen // 64):
        off = dirofs + i * 64
        name = data[off:off + 56].split(b"\0", 1)[0].decode("latin-1")
        if name.replace("\\", "/").lower() == PALETTE_ENTRY:
            filepos, filelen = struct.unpack_from("<ii", data, off + 56)
            blob = data[filepos:filepos + filelen]
            break
    if blob is None:
        raise RuntimeError(f"{PALETTE_ENTRY} not found in {PALETTE_PAK}")
    if len(blob) < 769 or blob[-769] != 0x0C:
        raise RuntimeError("colormap.pcx carries no trailing 768-byte palette")
    pal = blob[-768:]
    return [(pal[i * 3], pal[i * 3 + 1], pal[i * 3 + 2]) for i in range(256)]


def reference_rgb_for_index(pal, index: int) -> tuple[float, float, float]:
    """Normalise a palette entry to full brightness; grey/black -> white."""
    r, g, b = pal[index]
    m = max(r, g, b)
    if m == 0:
        return (1.0, 1.0, 1.0)
    return (r / m, g / m, b / m)


# --------------------------------------------------------------------------
# Menu pages
# --------------------------------------------------------------------------

# key, menu id, EN title, RU title, EN hub row, RU hub row
STANDARD_PAGES = [
    ("blood", "q2prox_pfx_g_blood",
     "Blood and biological", "Кровь и биология",
     "Blood, heavy blood, green blood and gib trails.",
     "Кровь, обильная кровь, зелёная кровь и следы кусков."),
    ("weapons", "q2prox_pfx_g_weapons",
     "Weapons and trails", "Оружие и следы",
     "Smoke from bullet and pellet impacts, projectile trails and weapon auras.",
     "Дым от попаданий пуль и дроби, следы снарядов и ауры оружия."),
    ("impacts", "q2prox_pfx_g_impacts",
     "Impacts, explosions and sparks", "Попадания, взрывы и искры",
     "Wall puffs, explosion debris, heat beam and spark families.",
     "Пыль от попаданий, обломки взрывов, тепловой луч и искры."),
    ("water", "q2prox_pfx_g_water",
     "Water, splashes and teleport", "Вода, всплески и телепорт",
     "Splash subtypes, bubbles and teleport particles.",
     "Подтипы всплесков, пузыри и частицы телепорта."),
    ("world", "q2prox_pfx_g_world",
     "World and entity effects", "Мир и сущности",
     "Login, respawn, flags, flies, muzzle puffs and smoke particles.",
     "Вход, возрождение, флаги, мухи, дульная пыль и частицы дыма."),
    ("expansion", "q2prox_pfx_g_expansion",
     "Expansion and advanced", "Дополнения и расширенное",
     "Expansion pack effects and families whose colour comes from the server.",
     "Эффекты дополнений и семейства, цвет которых задаёт сервер."),
    ("rail", "q2prox_pfx_g_rail",
     "Rail compatibility", "Совместимость Railgun",
     "Classic and modern rail particle families and the legacy colour bridge.",
     "Классические и современные частицы Railgun и мост со старыми цветами."),
]

# --------------------------------------------------------------------------
# Standard families
#
# ref:  int            -> palette index used as the family base colour
#       "white"        -> pure grey ramp, reference (1,1,1)
#       ("legacy", n)  -> reference imported from the legacy colour cvar `n`
# --------------------------------------------------------------------------

F = []  # type: list[dict]


def fam(key, page, ref, en, ru, en_help, ru_help, producers, owner="standard",
        avfx_menu=None, notes=None, enable_help_en=None, enable_help_ru=None):
    F.append(dict(key=key, page=page, ref=ref, en=en, ru=ru,
                  en_help=en_help, ru_help=ru_help, producers=producers,
                  owner=owner, avfx_menu=avfx_menu, notes=notes or "",
                  enable_help_en=enable_help_en,
                  enable_help_ru=enable_help_ru))


# ---------------------------------------------------------------- blood -----
fam("blood_red", "blood", 0xE8,
    "Red blood", "Красная кровь",
    "Ordinary flesh-hit blood: the server TE_BLOOD event, the predicted local "
    "copy, and the Player Contact replay of an unattributed flesh event.",
    "Обычная кровь от попадания по плоти: серверное событие TE_BLOOD, "
    "предсказанная локальная копия и повтор неатрибутированного события "
    "контактным слоем.",
    ["tent.c:CL_OwnHit_EmitVisual — Q2PX_OWN_HIT_BLOOD (0xe8, 60)",
     "tent.c:CL_Contact_EmitStockBlood — Contact-declined stock replay",
     "ghost.c:1426,1733 — predicted local flesh hit (0xe8, 60)"])

fam("blood_heavy", "blood", 0xE8,
    "Heavy blood", "Обильная кровь",
    "The gib-scale flesh burst: TE_MOREBLOOD and the Contact replay of it.",
    "Мощный выброс крови масштаба гибов: TE_MOREBLOOD и его повтор контактным слоем.",
    ["tent.c:CL_ParseTEnt TE_MOREBLOOD (0xe8, 250)",
     "tent.c:CL_Contact_EmitStockBlood gib branch (0xe8, 250)"])

fam("blood_green", "blood", 0xDF,
    "Green blood", "Зелёная кровь",
    "The TE_GREENBLOOD event used by non-human targets (exact palette entry, "
    "no ramp).",
    "Событие TE_GREENBLOOD для нечеловеческих целей (точный элемент палитры, "
    "без градиента).",
    ["tent.c:CL_ParseTEnt TE_GREENBLOOD — CL_ParticleEffect2 (0xdf, 30)"])

fam("gib_trail_red", "blood", 0xE8,
    "Red gib trail", "След красного куска",
    "The blood trail dragged behind flying gibs (EF_GIB).",
    "Кровавый след, тянущийся за летящими кусками (EF_GIB).",
    ["effects.c:CL_DiminishingTrail DT_GIB (0xe8)",
     "entities.c:1359 — EF_GIB routing"])

fam("gib_trail_green", "blood", 0xDB,
    "Green gib trail", "След зелёного куска",
    "The trail dragged behind EF_GREENGIB debris.",
    "След, тянущийся за обломками EF_GREENGIB.",
    ["effects.c:CL_DiminishingTrail DT_GREENGIB (0xdb)",
     "entities.c:1417 — EF_GREENGIB routing"])

# -------------------------------------------------------------- weapons -----
fam("blaster_trail", "weapons", 0xE0,
    "Blaster trail", "След бластера",
    "The yellow particle trail behind a blaster bolt; also used by the "
    "EF_PLASMA projectile trail.",
    "Жёлтый след частиц за зарядом бластера; тот же генератор использует след "
    "снаряда EF_PLASMA.",
    ["effects.c:CL_BlasterTrail (0xe0)",
     "entities.c:1342 — EF_BLASTER routing",
     "entities.c:1428 — EF_PLASMA routing"])

fam("blaster_impact", "weapons", 0xE0,
    "Blaster impact", "Попадание бластера",
    "The yellow impact burst of a blaster bolt: TE_BLASTER, both blue "
    "hyperblaster temp entities, and the predicted local impact.",
    "Жёлтый выброс частиц при попадании заряда бластера: TE_BLASTER, оба "
    "временных объекта синего гипербластера и предсказанное локальное попадание.",
    ["effects.c:CL_BlasterParticles (0xe0..0xe7, 40)",
     "tent.c:2400,2412 — TE_BLUEHYPERBLASTER / _2",
     "tent.c:2451 — TE_BLASTER",
     "tent.c:2009 — CL_GhostHBImpact predicted copy"])

fam("hyperblaster_trail", "weapons", 0xD0,
    "Green bolt trail", "След зелёного заряда",
    "The green particle trail of a tracker-flagged blaster bolt.",
    "Зелёный след частиц за зарядом бластера с флагом tracker.",
    ["newfx.c:CL_BlasterTrail2 (0xd0)",
     "entities.c:1334 — EF_BLASTER|EF_TRACKER routing"])

fam("hyperblaster_impact", "weapons", 0xD0,
    "Green bolt impact", "Попадание зелёного заряда",
    "The green impact burst of TE_BLASTER2.",
    "Зелёный выброс частиц при попадании TE_BLASTER2.",
    ["newfx.c:CL_BlasterParticles2 (base 0xd0, 40)",
     "tent.c:2464 — TE_BLASTER2"])

fam("flechette_impact", "weapons", 0x6F,
    "Flechette impact", "Попадание флешетты",
    "The cold blue impact burst of TE_FLECHETTE.",
    "Холодный синий выброс частиц при попадании TE_FLECHETTE.",
    ["newfx.c:CL_BlasterParticles2 (base 0x6f, 40)",
     "tent.c:2492 — TE_FLECHETTE"])

fam("rocket_smoke", "weapons", 0x04,
    "Rocket smoke trail", "Дымный след ракеты",
    "The grey diminishing smoke stream behind a rocket. Independent from the "
    "rocket fire sub-stream.",
    "Серый затухающий дымный поток за ракетой. Не зависит от огненного "
    "подпотока ракеты.",
    ["effects.c:CL_DiminishingTrail DT_ROCKET smoke branch (0x04)",
     "entities.c:1321 — EF_ROCKET routing",
     "ghost.c:982 — predicted rocket trail"])

fam("rocket_fire", "weapons", 0xDC,
    "Rocket fire trail", "Огненный след ракеты",
    "The bright non-diminishing fire sparks inside the rocket trail. "
    "Independent from the rocket smoke stream.",
    "Яркие незатухающие огненные искры внутри следа ракеты. Не зависят от "
    "дымного потока ракеты.",
    ["effects.c:CL_DiminishingTrail DT_ROCKET fire branch (0xdc..0xdf)"])

fam("grenade_smoke", "weapons", 0x04,
    "Grenade smoke trail", "Дымный след гранаты",
    "The grey diminishing smoke stream behind a grenade.",
    "Серый затухающий дымный поток за гранатой.",
    ["effects.c:CL_DiminishingTrail DT_GRENADE (0x04)",
     "entities.c:1364 — EF_GRENADE routing"])

fam("fireball_trail", "weapons", 0xD8,
    "Fireball trail", "След огненного шара",
    "The trail of an EF_ROCKET|EF_GIB fireball; its shade follows the "
    "projectile's own trail counter instead of a random draw.",
    "След огненного шара EF_ROCKET|EF_GIB; оттенок следует счётчику следа "
    "самого снаряда, а не случайной величине.",
    ["effects.c:CL_DiminishingTrail DT_FIREBALL (0xd8 + trailcount ramp)",
     "entities.c:1316 — EF_ROCKET|EF_GIB routing"])

fam("bfg_aura", "weapons", 0xD0,
    "BFG aura", "Аура BFG",
    "The green particle sphere that surrounds a flying BFG ball; its shade "
    "follows the distance from the ball centre.",
    "Зелёная сфера частиц вокруг летящего шара BFG; оттенок зависит от "
    "расстояния до центра шара.",
    ["effects.c:CL_BfgParticles (0xd0 + distance ramp)",
     "entities.c:1375 — EF_BFG|EF_ANIM_ALLFAST routing"])

fam("ionripper_trail", "weapons", 0xE4,
    "Ionripper trail", "След Ionripper",
    "The alternating warm trail behind an EF_IONRIPPER projectile.",
    "Чередующийся тёплый след за снарядом EF_IONRIPPER.",
    ["newfx.c:CL_IonripperTrail (0xe4..0xe7)",
     "entities.c:1424 — EF_IONRIPPER routing"])

fam("tracker_trail", "weapons", "white",
    "Tracker trail", "След Tracker",
    "The dark weaving trail behind an EF_TRACKER projectile.",
    "Тёмный вьющийся след за снарядом EF_TRACKER.",
    ["newfx.c:CL_TrackerTrail (palette 0)",
     "entities.c:1414 — EF_TRACKER routing"])

fam("tracker_shell", "weapons", "white",
    "Tracker shell", "Оболочка Tracker",
    "The dark particle shell around an entity carrying EF_TRACKERTRAIL.",
    "Тёмная оболочка из частиц вокруг сущности с EF_TRACKERTRAIL.",
    ["newfx.c:CL_Tracker_Shell (palette 0)",
     "entities.c:1410 — EF_TRACKERTRAIL routing"])

fam("monster_plasma_shell", "weapons", 0xE0,
    "Monster plasma shell", "Плазменная оболочка монстра",
    "The warm particle shell drawn at a monster plasma beam origin.",
    "Тёплая оболочка из частиц в начале плазменного луча монстра.",
    ["newfx.c:CL_MonsterPlasma_Shell (0xe0)",
     "tent.c:1589 — monster plasma beam"])

# -------------------------------------------------------------- impacts -----
fam("gun_puff", "impacts", "white",
    "Bullet wall puff", "Пыль от пули",
    "The grey dust puff of a bullet or shotgun pellet hitting a wall, for both "
    "the server event and the predicted local copy. The smoke sprite beside it "
    "is a separate model effect.",
    "Серая пыль от пули или дробины, попавшей в стену, и для серверного "
    "события, и для предсказанной локальной копии. Спрайт дыма рядом — "
    "отдельный модельный эффект.",
    ["tent.c:2286 — TE_GUNSHOT (palette 0, 40)",
     "tent.c:2336 — TE_SHOTGUN (palette 0, 20)",
     "ghost.c:1687 — predicted gunshot",
     "tent.c:2119 — CL_GhostShotgunHit solid branch"])

fam("armor_sparks", "impacts", 0xE0,
    "Armor sparks", "Искры по броне",
    "The small warm spark burst of TE_SPARKS / TE_BULLET_SPARKS on armor.",
    "Небольшой тёплый выброс искр TE_SPARKS / TE_BULLET_SPARKS по броне.",
    ["tent.c:CL_OwnHit_EmitVisual — armor spark visuals (0xe0, 6)"])

fam("explosion_grenade", "impacts", 0xE0,
    "Grenade explosion debris", "Обломки взрыва гранаты",
    "The warm debris cloud of a grenade explosion. The legacy "
    "cl_disable_particles grenade bit still applies on top.",
    "Тёплое облако обломков от взрыва гранаты. Старый бит гранаты в "
    "cl_disable_particles продолжает действовать дополнительно.",
    ["effects.c:CL_ExplosionParticles (0xe0..0xe7, 256)",
     "tent.c:2556 — TE_GRENADE_EXPLOSION / _WATER"])

fam("explosion_rocket", "impacts", 0xE0,
    "Rocket explosion debris", "Обломки взрыва ракеты",
    "The warm debris cloud of a rocket explosion, server and predicted. The "
    "legacy cl_disable_particles rocket bit still applies on top.",
    "Тёплое облако обломков от взрыва ракеты, серверного и предсказанного. "
    "Старый бит ракеты в cl_disable_particles продолжает действовать "
    "дополнительно.",
    ["tent.c:2643 — TE_ROCKET_EXPLOSION / _WATER",
     "tent.c:1965 — CL_GhostRocketExplosion predicted copy"])

fam("explosion_generic", "impacts", 0xE0,
    "Other explosion debris", "Обломки прочих взрывов",
    "The warm debris cloud of every other explosion event: TE_EXPLOSION1, "
    "TE_EXPLOSION2, their no-light variants and TE_PLASMA_EXPLOSION.",
    "Тёплое облако обломков всех прочих взрывов: TE_EXPLOSION1, TE_EXPLOSION2, "
    "их варианты без света и TE_PLASMA_EXPLOSION.",
    ["tent.c:2587 — TE_EXPLOSION2 / _NL",
     "tent.c:2662 — TE_EXPLOSION1 / _NL / TE_PLASMA_EXPLOSION"])

fam("bfg_explosion", "impacts", 0xD0,
    "BFG explosion debris", "Обломки взрыва BFG",
    "The green debris cloud of TE_BFG_BIGEXPLOSION.",
    "Зелёное облако обломков TE_BFG_BIGEXPLOSION.",
    ["effects.c:CL_BFGExplosionParticles (0xd0..0xd7, 256)",
     "tent.c:2697 — TE_BFG_BIGEXPLOSION"])

fam("tracker_explosion", "impacts", "white",
    "Tracker explosion", "Взрыв Tracker",
    "The dark particle burst of TE_TRACKER_EXPLOSION.",
    "Тёмный выброс частиц TE_TRACKER_EXPLOSION.",
    ["newfx.c:CL_ColorExplosionParticles (base 0, run 1, 128)",
     "tent.c:2834 — TE_TRACKER_EXPLOSION"])

fam("heatbeam_particles", "impacts", 0xD8,
    "Heat beam particles", "Частицы теплового луча",
    "The rotating particle sleeve that forms the heat beam itself.",
    "Вращающийся рукав из частиц, образующий сам тепловой луч.",
    ["newfx.c:CL_Heatbeam (223 - rand&7)",
     "tent.c:1565 — player/monster heat beam"])

fam("heatbeam_sparks", "impacts", "white",
    "Heat beam sparks", "Искры теплового луча",
    "The grey spark puff of TE_HEATBEAM_SPARKS at the beam impact point.",
    "Серая вспышка искр TE_HEATBEAM_SPARKS в точке попадания луча.",
    ["newfx.c:CL_ParticleSteamEffect (base 0x08, 50)",
     "tent.c:2794 — TE_HEATBEAM_SPARKS"])

fam("heatbeam_steam", "impacts", 0xE0,
    "Heat beam steam", "Пар теплового луча",
    "The warm steam puff of TE_HEATBEAM_STEAM.",
    "Тёплая струя пара TE_HEATBEAM_STEAM.",
    ["newfx.c:CL_ParticleSteamEffect (base 0xe0, 20)",
     "tent.c:2799 — TE_HEATBEAM_STEAM"])

fam("screen_sparks", "impacts", 0xD0,
    "Screen sparks", "Искры экрана",
    "The green spark burst of TE_SCREEN_SPARKS.",
    "Зелёный выброс искр TE_SCREEN_SPARKS.",
    ["tent.c:2317 — TE_SCREEN_SPARKS (0xd0, 40)"])

fam("shield_sparks", "impacts", 0xB0,
    "Shield sparks", "Искры щита",
    "The blue spark burst of TE_SHIELD_SPARKS.",
    "Синий выброс искр TE_SHIELD_SPARKS.",
    ["tent.c:2321 — TE_SHIELD_SPARKS (0xb0, 40)"])

fam("electric_sparks", "impacts", 0x75,
    "Electric sparks", "Электрические искры",
    "The cold spark burst of TE_ELECTRIC_SPARKS.",
    "Холодный выброс искр TE_ELECTRIC_SPARKS.",
    ["tent.c:2827 — TE_ELECTRIC_SPARKS (0x75, 40)"])

# ---------------------------------------------------------------- water -----
fam("splash_generic", "water", "white",
    "Unclassified splash", "Всплеск без подтипа",
    "TE_SPLASH with no subtype, or a subtype the client does not know: the "
    "stock grey splash.",
    "TE_SPLASH без подтипа или с неизвестным клиенту подтипом: стоковый серый "
    "всплеск.",
    ["tent.c:2364 — TE_SPLASH, splash_color[SPLASH_UNKNOWN] = 0x00"])

fam("splash_water", "water", 0xB0,
    "Water splash", "Всплеск воды",
    "The blue-water subtype of TE_SPLASH, and the predicted local pellet "
    "splash when a shotgun pellet lands in a fluid.",
    "Подтип синей воды TE_SPLASH и предсказанный локальный всплеск, когда "
    "дробина попадает в жидкость.",
    ["tent.c:2364 — TE_SPLASH, splash_color[SPLASH_BLUE_WATER] = 0xb0",
     "tent.c:2117 — CL_GhostShotgunHit fluid branch (0x74, 8)"])

fam("splash_brown_water", "water", 0x50,
    "Brown water splash", "Всплеск мутной воды",
    "The brown-water subtype of TE_SPLASH.",
    "Подтип мутной воды TE_SPLASH.",
    ["tent.c:2364 — TE_SPLASH, splash_color[SPLASH_BROWN_WATER] = 0x50"])

fam("splash_slime", "water", 0xD0,
    "Slime splash", "Всплеск слизи",
    "The slime subtype of TE_SPLASH.",
    "Подтип слизи TE_SPLASH.",
    ["tent.c:2364 — TE_SPLASH, splash_color[SPLASH_SLIME] = 0xd0"])

fam("splash_lava", "water", 0xE0,
    "Lava splash", "Всплеск лавы",
    "The lava subtype of TE_SPLASH.",
    "Подтип лавы TE_SPLASH.",
    ["tent.c:2364 — TE_SPLASH, splash_color[SPLASH_LAVA] = 0xe0"])

fam("splash_sparks", "water", 0xE0,
    "Spark splash", "Всплеск искр",
    "The spark subtype of TE_SPLASH. Its ricochet sound is independent of this "
    "family.",
    "Искровой подтип TE_SPLASH. Звук рикошета от этого семейства не зависит.",
    ["tent.c:2364 — TE_SPLASH, splash_color[SPLASH_SPARKS] = 0xe0"])

fam("splash_blood", "water", 0xE8,
    "Blood splash", "Кровавый всплеск",
    "The blood subtype of TE_SPLASH. Separate from the flesh-hit blood family.",
    "Кровавый подтип TE_SPLASH. Отличается от семейства крови при попадании по "
    "плоти.",
    ["tent.c:2364 — TE_SPLASH, splash_color[SPLASH_BLOOD] = 0xe8"])

fam("splash_electric_n64", "water", 0x6C,
    "Electric splash (N64)", "Электрический всплеск (N64)",
    "The mixed electric splash of the extended TE_SPLASH variant: both of its "
    "colour bands keep their stock brightness curve.",
    "Смешанный электрический всплеск расширенного варианта TE_SPLASH: обе его "
    "цветовые полосы сохраняют стоковую кривую яркости.",
    ["tent.c:2356-2357 — SPLASH_ELECTRIC_N64 (0x6c and 0xb0 bands)"])

fam("bubble_trail", "water", 0x04,
    "Bubble trail", "След пузырей",
    "Underwater bubbles: both the TE_BUBBLETRAIL and TE_BUBBLETRAIL2 "
    "implementations.",
    "Подводные пузыри: обе реализации, TE_BUBBLETRAIL и TE_BUBBLETRAIL2.",
    ["effects.c:CL_BubbleTrail (4 + rand&7)",
     "newfx.c:CL_BubbleTrail2 (4 + rand&7)",
     "tent.c:2717,2808 — TE_BUBBLETRAIL / _2"])

fam("teleporter_idle", "water", 0xDB,
    "Teleporter idle", "Свечение телепорта",
    "The steady yellow particles rising from an idle teleporter pad: both "
    "implementations.",
    "Постоянные жёлтые частицы, поднимающиеся с площадки телепорта: обе "
    "реализации.",
    ["effects.c:CL_TeleporterParticles (0xdb, 8)",
     "newfx.c:CL_TeleporterParticles2 (0xdb, 8)",
     "entities.c:274,277 — teleporter entity effect"])

fam("teleport_burst", "water", 0x07,
    "Teleport burst", "Вспышка телепортации",
    "The grey particle cube produced when a player teleports.",
    "Серый куб частиц при телепортации игрока.",
    ["effects.c:CL_TeleportParticles (7 + rand&7)",
     "tent.c:2841 — TE_TELEPORT_EFFECT / TE_DBALL_GOAL"])

fam("big_teleport", "water", 0x10,
    "Boss teleport burst", "Вспышка телепорта босса",
    "The large four-band swirl of TE_BOSSTPORT.",
    "Крупный четырёхполосный вихрь TE_BOSSTPORT.",
    ["effects.c:CL_BigTeleportParticles (bands 16/104/168/144, 4096)",
     "tent.c:2728 — TE_BOSSTPORT"])

# ---------------------------------------------------------------- world -----
fam("login", "world", 0xD0,
    "Player login", "Вход игрока",
    "The green column of particles when a player joins the game.",
    "Зелёный столб частиц при входе игрока в игру.",
    ["effects.c:CL_LogoutEffect (0xd0, 500) via MZ_LOGIN"])

fam("logout", "world", 0x40,
    "Player logout", "Выход игрока",
    "The red column of particles when a player leaves the game.",
    "Красный столб частиц при выходе игрока из игры.",
    ["effects.c:CL_LogoutEffect (0x40, 500) via MZ_LOGOUT"])

fam("respawn", "world", 0xE0,
    "Player respawn", "Возрождение игрока",
    "The yellow column of particles when a player respawns.",
    "Жёлтый столб частиц при возрождении игрока.",
    ["effects.c:CL_LogoutEffect (0xe0, 500) via MZ_RESPAWN"])

fam("item_respawn", "world", 0xD4,
    "Item respawn", "Возрождение предмета",
    "The green sparkle when an item respawns on its pad.",
    "Зелёные искры при появлении предмета на его площадке.",
    ["effects.c:CL_ItemRespawnParticles (0xd4..0xd7, 64)",
     "entities.c:291 — item respawn entity effect"])

fam("flies", "world", "white",
    "Flies", "Мухи",
    "The dark swarm circling a corpse (EF_FLIES).",
    "Тёмный рой вокруг трупа (EF_FLIES).",
    ["effects.c:CL_FlyParticles (palette 0)",
     "entities.c:1369 — EF_FLIES routing"])

fam("flag_trail_red", "world", 242,
    "Red flag trail", "След красного флага",
    "The red trail behind a carried EF_FLAG1 flag.",
    "Красный след за переносимым флагом EF_FLAG1.",
    ["effects.c:CL_FlagTrail (242)",
     "entities.c:1393 — EF_FLAG1 routing"])

fam("flag_trail_blue", "world", 115,
    "Blue flag trail", "След синего флага",
    "The blue trail behind a carried EF_FLAG2 flag.",
    "Синий след за переносимым флагом EF_FLAG2.",
    ["effects.c:CL_FlagTrail (115)",
     "entities.c:1397 — EF_FLAG2 routing"])

fam("tag_trail", "world", 220,
    "Tag trail", "След метки",
    "The yellow trail behind an EF_TAGTRAIL entity.",
    "Жёлтый след за сущностью EF_TAGTRAIL.",
    ["newfx.c:CL_TagTrail (220)",
     "entities.c:1401 — EF_TAGTRAIL routing"])

fam("monster_muzzle_puff", "world", "white",
    "Monster muzzle puff", "Дульная пыль монстра",
    "The grey particle puff at a monster muzzle flash. The flash model and its "
    "dynamic light are separate effects.",
    "Серая пыль у дульной вспышки монстра. Модель вспышки и её динамический "
    "свет — отдельные эффекты.",
    ["effects.c:CL_MuzzleFlash2 — nine palette-0 puffs (40 each)"])

fam("chainfist_smoke", "world", "white",
    "Chainfist smoke", "Дым бензопилы",
    "The grey particle smoke of TE_CHAINFIST_SMOKE.",
    "Серый дым частиц TE_CHAINFIST_SMOKE.",
    ["newfx.c:CL_ParticleSmokeEffect (base 0, 20)",
     "tent.c:2823 — TE_CHAINFIST_SMOKE"])

fam("barrel_smoke", "world", 52,
    "Exploding barrel smoke", "Дым взрыва бочки",
    "The four-band smoke of an exploding barrel, emitted from six points "
    "around it; all four bands keep their stock brightness curve.",
    "Четырёхполосный дым взрывающейся бочки из шести точек вокруг неё; все "
    "четыре полосы сохраняют стоковую кривую яркости.",
    ["newfx.c:CL_BarrelExplodingParticles -> CL_ParticleSmokeEffect "
     "(bands 52/64/96/112)"])

# ------------------------------------------------------------ expansion -----
fam("trap", "expansion", 0xE0,
    "Trap particles", "Частицы ловушки",
    "The warm column and the sparkling cluster of an EF_TRAP entity.",
    "Тёплый столб и искрящееся скопление сущности EF_TRAP.",
    ["newfx.c:CL_TrapParticles (0xe0 column + 0xe0..0xe3 cluster)",
     "entities.c:1389 — EF_TRAP routing"])

fam("hologram", "expansion", 0xD0,
    "Hologram", "Голограмма",
    "The rotating green particle sphere of the EFX_HOLOGRAM effect.",
    "Вращающаяся зелёная сфера частиц эффекта EFX_HOLOGRAM.",
    ["newfx.c:CL_HologramParticles (0xd0)",
     "entities.c:1295 — EFX_HOLOGRAM routing"])

fam("widow_beamout", "expansion", 0x10,
    "Widow beam-out", "Уход Widow",
    "The four-band particle sphere of the Widow beam-out sustain effect.",
    "Четырёхполосная сфера частиц эффекта ухода Widow.",
    ["newfx.c:CL_Widowbeamout (bands 16/104/168/144, 300 per tick)",
     "tent.c:2846 — TE_WIDOWBEAMOUT"])

fam("widow_splash", "expansion", 0x10,
    "Widow splash", "Всплеск Widow",
    "The four-band particle burst of TE_WIDOWSPLASH.",
    "Четырёхполосный выброс частиц TE_WIDOWSPLASH.",
    ["newfx.c:CL_WidowSplash (bands 16/104/168/144, 256)",
     "tent.c:2854 — TE_WIDOWSPLASH"])

fam("nuke_blast", "expansion", 110,
    "Nuke blast", "Ядерная вспышка",
    "The expanding four-band sphere of the nuke sustain effect.",
    "Расширяющаяся четырёхполосная сфера эффекта ядерного взрыва.",
    ["newfx.c:CL_Nukeblast (bands 110/112/114/116, 700 per tick)",
     "tent.c:2850 — TE_NUKEBLAST"])

fam("berserk_slam", "expansion", 110,
    "Berserk slam", "Удар Berserk",
    "The four-band ground burst of TE_BERSERK_SLAM.",
    "Четырёхполосный наземный выброс TE_BERSERK_SLAM.",
    ["newfx.c:CL_BerserkSlamParticles (bands 110/112/114/116, 700)",
     "tent.c:2858 — TE_BERSERK_SLAM"])

fam("power_splash", "expansion", 208,
    "Power splash", "Всплеск защиты",
    "The green shell burst of TE_POWER_SPLASH around a protected entity.",
    "Зелёный выброс оболочки TE_POWER_SPLASH вокруг защищённой сущности.",
    ["newfx.c:CL_PowerSplash (bands 208..211, 256)",
     "tent.c:2884 — TE_POWER_SPLASH"])

fam("server_sparks", "expansion", "white",
    "Server-coloured sparks", "Искры с цветом сервера",
    "Laser, welding and tunnel sparks whose colour is chosen by the server or "
    "the mod. Stock keeps the incoming colour; Custom replaces it.",
    "Лазерные, сварочные и тоннельные искры, цвет которых задаёт сервер или "
    "мод. В стоковом режиме приходящий цвет сохраняется, в своём — заменяется.",
    ["newfx.c:CL_ParticleEffect2 — TE_LASER_SPARKS, TE_WELDING_SPARKS",
     "newfx.c:CL_ParticleEffect3 — TE_TUNNEL_SPARKS",
     "tent.c:2395,2738,2758"])

fam("server_steam", "expansion", "white",
    "Server steam", "Пар с цветом сервера",
    "TE_STEAM and its sustained variant, whose colour, count and magnitude "
    "come from the server message. Stock keeps the incoming colour.",
    "TE_STEAM и его длящийся вариант: цвет, количество и сила приходят из "
    "серверного сообщения. В стоковом режиме приходящий цвет сохраняется.",
    ["newfx.c:CL_ParticleSteamEffect via CL_ParseSteam",
     "newfx.c:CL_ParticleSteamEffect2 — sustained TE_STEAM",
     "tent.c:1716 — CL_ParseSteam"])

fam("force_wall", "expansion", "white",
    "Force wall", "Силовая стена",
    "The falling curtain of TE_FORCEWALL, whose colour comes from the server "
    "message. Stock keeps the incoming colour.",
    "Падающая завеса TE_FORCEWALL, цвет которой приходит из серверного "
    "сообщения. В стоковом режиме приходящий цвет сохраняется.",
    ["newfx.c:CL_ForceWall (te.color)",
     "tent.c:2780 — TE_FORCEWALL"])

# ----------------------------------------------------------------- rail -----
fam("rail_classic_spiral", "rail", 0x74,
    "Classic rail spiral", "Классическая спираль Railgun",
    "The blue particle spiral of the classic rail trail (rail trail type "
    "'default').",
    "Синяя спираль частиц классического следа Railgun (тип следа «по "
    "умолчанию»).",
    ["effects.c:CL_OldRailTrailInternal spiral loop (0x74..0x7b)"])

fam("rail_classic_core", "rail", "white",
    "Classic rail core particles", "Частицы ядра классического Railgun",
    "The grey particle core of the classic rail trail. This is the particle "
    "core, not the modern laser beam.",
    "Серое ядро из частиц классического следа Railgun. Это именно частицы "
    "ядра, а не современный лазерный луч.",
    ["effects.c:CL_OldRailTrailInternal core loop (rand&15)"])

fam("rail_modern_spiral", "rail", ("legacy", "cl_railspiral_color"),
    "Modern rail spiral", "Современная спираль Railgun",
    "The modern rail spiral. Its colour is shared with the classic Spiral "
    "colour list on the rail trail page: the sliders and that list are two "
    "views of one setting.",
    "Современная спираль Railgun. Её цвет общий со списком «Цвет спирали» на "
    "странице следа Railgun: ползунки и этот список — два вида одной настройки.",
    ["tent.c:CL_RailSpiral (direct RGBA from cl_railspiral_color)"])

# --------------------------------------------------------------------------
# AVFX families (AVFX-local / ordinary AVFX preset domain)
# --------------------------------------------------------------------------

fam("wildlife_blood", None, 0xE8,
    "Airborne wildlife blood", "Кровь живности в воздухе",
    "The blood burst thrown by a wounded, killed or striking snake. Its stains "
    "and sounds are separate controls.",
    "Выброс крови при ранении, гибели или укусе змеи. Пятна и звуки "
    "настраиваются отдельно.",
    ["avfx.c:9671 — wildlife death/vaporize burst (0xe8)",
     "avfx.c:9680 — wildlife wound burst (0xe8)",
     "avfx.c:9694 — wildlife strike burst (0xe8)"],
    owner="avfx",
    avfx_menu="q2prox_avfx_surface_materials_crawlers_environment",
    enable_help_en=(
        "Emit future airborne wildlife-blood bursts. This is independent of "
        "the Surface blood switch above: turn either channel off without "
        "changing the other; particles already in the air finish normally."),
    enable_help_ru=(
        "Выпускать новые воздушные выбросы крови живности. Этот канал не "
        "зависит от переключателя «Кровь на поверхностях» выше: любой из них "
        "можно выключить отдельно; уже летящие частицы доживают штатно."))

fam("wpn_water_droplets", None, 0xB0,
    "Water impact droplets", "Капли от попадания в воду",
    "The blue droplet fountain thrown up when a weapon hits water. Rings, "
    "steam, stains and sounds are separate controls.",
    "Синий фонтан капель при попадании оружия в воду. Круги, пар, пятна и "
    "звуки настраиваются отдельно.",
    ["avfx.c:avfx_weapon_impact_emit_splash_ — blue-water calls "
     "(33863/33919/33932/33980/33996/34011/34026)",
     "avfx.c:34033 — rocket radial water spray"],
    owner="avfx", avfx_menu="q2prox_avfx_weapon_water_particles")

fam("wpn_water_warm", None, 0xE0,
    "Water impact warm spray", "Тёплые брызги от попадания в воду",
    "The warm spray mixed into a weapon water impact, visually distinct from "
    "the blue droplets.",
    "Тёплые брызги, подмешанные к попаданию оружия в воду; визуально "
    "отличаются от синих капель.",
    ["avfx.c:avfx_weapon_impact_emit_splash_ — warm calls "
     "(33942/33951/33961/33971/33982/33998/34013/34028/34051)"],
    owner="avfx", avfx_menu="q2prox_avfx_weapon_water_particles")

fam("wpn_snow_dust", None, 0xD7,
    "Snow impact dust", "Снежная пыль от попадания",
    "The light snow dust thrown up when a weapon hits snow, including the "
    "rocket's radial sprays.",
    "Светлая снежная пыль при попадании оружия в снег, включая радиальные "
    "выбросы ракеты.",
    ["avfx.c:avfx_weapon_impact_emit_snow_dust_ (0xd7)",
     "avfx.c:34806 — rocket radial snow spray"],
    owner="avfx", avfx_menu="q2prox_avfx_weapon_snow_impacts")

fam("lightning_debris", None, 0xE0,
    "Lightning impact debris", "Обломки от удара молнии",
    "The warm debris bursts at a lightning strike point. The smoke flash, "
    "surface arcs and water reaction are separate controls.",
    "Тёплые выбросы обломков в точке удара молнии. Вспышка дыма, разряды по "
    "поверхности и реакция воды настраиваются отдельно.",
    ["avfx.c:32274 — lightning impact burst loop (CL_ExplosionParticles)"],
    owner="avfx", avfx_menu="q2prox_avfx_lightning_discharge_particles")

fam("lightning_water_droplets", None, 0xB0,
    "Lightning water droplets", "Капли от удара молнии по воде",
    "The blue droplets thrown up where lightning hits or crawls across real "
    "BSP water and visible AVFX puddles. Weapon-water droplets are a separate "
    "family and are never changed by this control.",
    "Синие капли в местах удара молнии или ползания разрядов по реальной "
    "BSP-воде и видимым AVFX-лужам. Капли от оружия — отдельное семейство и "
    "никогда не меняются этой настройкой.",
    ["avfx.c:q2prox_lightning_water_react_at — lightning-only water "
     "splash via PFAM_LIGHTNING_WATER_DROPLETS"],
    owner="avfx", avfx_menu="q2prox_avfx_lightning_discharge_particles",
    enable_help_en=(
        "Emit future lightning-water droplets when the Lightning water "
        "reaction and Lightning water splashes switches allow them. Off does "
        "not affect weapon-water droplets; particles already in the air finish "
        "normally."),
    enable_help_ru=(
        "Выпускать новые капли от молнии по воде, когда разрешены «Реакция "
        "воды на молнию» и «Брызги при ударе». Выключение не затрагивает капли "
        "от оружия; уже летящие частицы доживают штатно."))

fam("meteor_snow_dust", None, 0xD7,
    "Meteor snow dust", "Снежная пыль метеорита",
    "The snow dust thrown up by a meteor landing on snow, including its radial "
    "sprays.",
    "Снежная пыль, поднятая падением метеорита в снег, включая радиальные "
    "выбросы.",
    ["avfx.c:37964 — meteor snow crater dust",
     "avfx.c:37978 — meteor radial snow spray"],
    owner="avfx", avfx_menu="q2prox_avfx_meteor_particles_snow")

fam("meteor_debris_warm", None, 0xE0,
    "Meteor debris (warm)", "Обломки метеорита (тёплые)",
    "The main warm debris burst at a meteor impact point.",
    "Основной тёплый выброс обломков в точке падения метеорита.",
    ["avfx.c:38228 — meteor primary impact burst (0xe0)"],
    owner="avfx", avfx_menu="q2prox_avfx_meteor_particles_debris")

fam("meteor_debris_red", None, 0xE8,
    "Meteor debris (red)", "Обломки метеорита (красные)",
    "The red half of the meteor's radial debris ring.",
    "Красная половина радиального кольца обломков метеорита.",
    ["avfx.c:38237 — meteor radial burst, odd spokes (0xe8)"],
    owner="avfx", avfx_menu="q2prox_avfx_meteor_particles_debris")

fam("meteor_debris_energy", None, 0xD0,
    "Meteor debris (energy)", "Обломки метеорита (энергия)",
    "The green half of the meteor's radial debris ring.",
    "Зелёная половина радиального кольца обломков метеорита.",
    ["avfx.c:38237 — meteor radial burst, even spokes (0xd0)"],
    owner="avfx", avfx_menu="q2prox_avfx_meteor_particles_debris")


FAMILIES = F
STANDARD_FAMILIES = [f for f in FAMILIES if f["owner"] == "standard"]
AVFX_FAMILIES = [f for f in FAMILIES if f["owner"] == "avfx"]

# --------------------------------------------------------------------------
# Explicit exclusions — producers/callsites deliberately outside the user
# product surface.  The guard requires every stock allocation site to be either
# a family above or listed here.
# --------------------------------------------------------------------------

EXCLUSIONS = [
    ("newfx.c:CL_DebugTrail", "PFAM_EXCLUDED_DEBUG_TRAIL",
     "TE_DEBUGTRAIL is a map/mod debugging aid, not a player-facing effect. It "
     "keeps the internal excluded owner so the compiler still forces it to be "
     "classified, and it exposes no user control."),
    ("view.c:cl_testparticles", None,
     "Debug-build-only particle stress preview; it writes r_particles directly "
     "and never allocates a cparticle_t."),
    ("tent.c:CL_SmokeAndFlash", None,
     "Smoke and flash are explosion_t model/sprite entities, not particles."),
    ("tent.c:CL_RailCore", None,
     "The modern rail core is a laser_t beam with its own colour/width "
     "controls (cl_railcore_color, cl_railcore_width); it is not a particle "
     "family and gains no particle gate."),
    ("tent.c:CL_ParseLaser / CL_ParseBeam / CL_ParsePlayerBeam", None,
     "Beam and laser visuals are laser_t / beam entities."),
    ("effects.c:CL_AllocDlight callers", None,
     "Spark, muzzle and explosion dynamic lights are cdlight_t, not particles."),
    ("demo_analytics.c:786", None,
     "Demo Analytics submits direct-RGBA particles built from its own "
     "demo-only colour/alpha/scale cvars."),
    ("avfx.c: direct V_AddParticle producers", None,
     "Rain, snow, ash, dust, mist, steam, foam, puddle spray, spaceship and "
     "black-hole particles submit direct RGBA through their own AVFX pools and "
     "controls; they call no stock producer and are outside SPRGB-1."),
    ("avfx.c: meteor and comet tail/head pools", None,
     "Sky and impact meteor tails use dedicated instanced render passes, not "
     "the stock particle queue. Only their ground-impact debris is in scope."),
    ("avfx_contact.c", None,
     "AVFX Player Contact particles, stains, decals and vapour are submitted "
     "in r_avfx_contact_frame_t and drawn by contact-specific passes; their "
     "colour stays in the accepted Contact preset domain."),
    ("avfx.c: CL_SmokeAndFlash reuse (wildlife corpse, lightning smoke)", None,
     "Reuses the explosion sprite entity, not a particle producer."),
]

# --------------------------------------------------------------------------
# Derived helpers
# --------------------------------------------------------------------------


def enum_name(fam_key: str) -> str:
    return "PFAM_" + fam_key.upper()


def cvars_for(f: dict) -> dict:
    if f["owner"] == "standard":
        p = "cl_particle"
        return {
            "enable": f"{p}_{f['key']}_enable",
            "custom": f"{p}_rgb_{f['key']}_custom",
            "r": f"{p}_rgb_{f['key']}_r",
            "g": f"{p}_rgb_{f['key']}_g",
            "b": f"{p}_rgb_{f['key']}_b",
        }
    p = "cl_avfx_particle"
    return {
        "enable": f"{p}_{f['key']}_enable",
        "custom": f"{p}_rgb_{f['key']}_custom",
        "r": f"{p}_rgb_{f['key']}_r",
        "g": f"{p}_rgb_{f['key']}_g",
        "b": f"{p}_rgb_{f['key']}_b",
    }


def reference_for(f: dict, pal) -> tuple[float, float, float]:
    ref = f["ref"]
    if ref == "white":
        return (1.0, 1.0, 1.0)
    if isinstance(ref, tuple) and ref[0] == "legacy":
        # cl_railspiral_color defaults to "blue" -> U32_BLUE.
        return (0.0, 0.0, 1.0)
    return reference_rgb_for_index(pal, int(ref))


def base_index_for(f: dict):
    ref = f["ref"]
    if ref == "white":
        return 0
    if isinstance(ref, tuple):
        return None
    return int(ref)
