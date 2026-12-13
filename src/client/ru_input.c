/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.
*/

/*
 * ru_input.c -- Q2PRO-X Russian console input safety + transliteration
 *               + Phase 4 quick menu aliases.
 *
 * Storage convention: console/chat input fields hold CP1251 bytes after
 * the WM_CHAR boundary converts UTF-16 codepoints into single-byte
 * CP1251. ASCII bytes (< 0x80) are stored unchanged. This keeps the
 * existing console renderer's per-byte dual-font path working without
 * modification: Cyrillic bytes 0xA8/0xB8/0xC0..0xFF route to the
 * Cyrillic atlas, ASCII routes to the conchars atlas.
 *
 * String literals containing Cyrillic in this file are written as
 * explicit hex escape sequences (CP1251 byte values) to make the file
 * source-encoding-independent. Each is annotated with the original
 * Russian word.
 */

#include "shared/shared.h"
#include "common/common.h"
#include "common/cvar.h"
#include "common/cmd.h"
#include "common/zone.h"
#include "client/client.h"
#include "client/ru_input.h"

/* Cvar: transliteration style for `х` (CP1251 0xF5 / 0xD5).
 * 0 -> kh (default, less ambiguous with English `h`).
 * 1 -> h  (compact, matches some legacy conventions). */
static cvar_t *cl_translit_x_style;

/* ============================================================ */
/* CP1251 / UTF-8 helpers                                       */
/* ============================================================ */

uint8_t Q2PROX_Cp1251FromCodepoint(uint32_t cp)
{
    /* ASCII passes straight through. */
    if (cp < 0x80)
        return (uint8_t)cp;

    /* Russian Cyrillic block: U+0410..U+044F maps linearly to 0xC0..0xFF. */
    if (cp >= 0x0410 && cp <= 0x044F)
        return (uint8_t)(0xC0 + (cp - 0x0410));

    /* Ё / ё are out-of-block special cases in CP1251. */
    if (cp == 0x0401)   /* CYRILLIC CAPITAL LETTER IO */
        return 0xA8;
    if (cp == 0x0451)   /* CYRILLIC SMALL LETTER IO */
        return 0xB8;

    /* A handful of common typographic punctuation that Russian keyboard
     * layouts sometimes emit. CP1251 has them at high byte slots; map
     * the common ones so paste from Russian word processors doesn't get
     * lost. */
    switch (cp) {
    case 0x00A0: return 0xA0;   /* NBSP */
    case 0x00AB: return 0xAB;   /* « */
    case 0x00BB: return 0xBB;   /* » */
    case 0x2013: return 0x96;   /* – */
    case 0x2014: return 0x97;   /* — */
    case 0x2018: return 0x91;   /* ' */
    case 0x2019: return 0x92;   /* ' */
    case 0x201C: return 0x93;   /* " */
    case 0x201D: return 0x94;   /* " */
    case 0x2026: return 0x85;   /* … */
    default:     return 0;
    }
}

bool Q2PROX_HasCyrillic(const char *s)
{
    if (!s)
        return false;
    for (const uint8_t *p = (const uint8_t *)s; *p; p++) {
        uint8_t b = *p;
        if (b == 0xA8 || b == 0xB8 || (b >= 0xC0 && b <= 0xFF))
            return true;
    }
    return false;
}

/* Map a CP1251 high byte to the Unicode codepoint the input layer
 * would have produced before the WM_CHAR -> CP1251 store.  Mirrors the
 * accept set of Q2PROX_Cp1251FromCodepoint() so a round-trip through
 * the input field plus this helper is lossless for everything the
 * input layer actually accepts.  Returns 0 for unmapped bytes; the
 * caller drops them. */
static uint32_t q2prox_cp1251_high_to_codepoint(uint8_t b)
{
    if (b == 0xA8) return 0x0401;           /* Ё */
    if (b == 0xB8) return 0x0451;           /* ё */
    if (b >= 0xC0 && b <= 0xFF)             /* А..я */
        return 0x0410 + (b - 0xC0);
    /* Punctuation slots accepted by Q2PROX_Cp1251FromCodepoint. */
    switch (b) {
    case 0xA0: return 0x00A0;               /* NBSP   */
    case 0xAB: return 0x00AB;               /* «      */
    case 0xBB: return 0x00BB;               /* »      */
    case 0x96: return 0x2013;               /* –      */
    case 0x97: return 0x2014;               /* —      */
    case 0x91: return 0x2018;               /* '      */
    case 0x92: return 0x2019;               /* '      */
    case 0x93: return 0x201C;               /* "      */
    case 0x94: return 0x201D;               /* "      */
    case 0x85: return 0x2026;               /* …      */
    default:   return 0;
    }
}

size_t Q2PROX_Cp1251ToUtf8(const char *src, char *out, size_t outsz)
{
    if (!out || outsz == 0)
        return 0;
    size_t n = 0;
    if (!src) {
        out[0] = '\0';
        return 0;
    }
    for (const uint8_t *p = (const uint8_t *)src; *p; p++) {
        uint8_t b = *p;
        uint32_t cp;
        if (b < 0x80) {
            cp = b;
        } else {
            cp = q2prox_cp1251_high_to_codepoint(b);
            if (!cp)
                continue;                   /* drop unmapped high byte */
        }
        /* Encode codepoint as UTF-8.  Bail out before partial writes
         * so truncated output is still valid UTF-8. */
        if (cp < 0x80) {
            if (n + 1 + 1 > outsz) break;
            out[n++] = (char)cp;
        } else if (cp < 0x800) {
            if (n + 2 + 1 > outsz) break;
            out[n++] = (char)(0xC0 | (cp >> 6));
            out[n++] = (char)(0x80 | (cp & 0x3F));
        } else {
            if (n + 3 + 1 > outsz) break;
            out[n++] = (char)(0xE0 | (cp >> 12));
            out[n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            out[n++] = (char)(0x80 | (cp & 0x3F));
        }
    }
    out[n] = '\0';
    return n;
}

/* ============================================================ */
/* Phase 2: Russian -> ASCII transliteration                    */
/* ============================================================ */

/* Lowercase translit for CP1251 0xE0..0xFF (а..я). */
static const char *rus_translit_lower[32] = {
    /* 0xE0 а */ "a",  /* 0xE1 б */ "b",  /* 0xE2 в */ "v",  /* 0xE3 г */ "g",
    /* 0xE4 д */ "d",  /* 0xE5 е */ "e",  /* 0xE6 ж */ "zh", /* 0xE7 з */ "z",
    /* 0xE8 и */ "i",  /* 0xE9 й */ "y",  /* 0xEA к */ "k",  /* 0xEB л */ "l",
    /* 0xEC м */ "m",  /* 0xED н */ "n",  /* 0xEE о */ "o",  /* 0xEF п */ "p",
    /* 0xF0 р */ "r",  /* 0xF1 с */ "s",  /* 0xF2 т */ "t",  /* 0xF3 у */ "u",
    /* 0xF4 ф */ "f",  /* 0xF5 х */ "kh", /* 0xF6 ц */ "ts", /* 0xF7 ч */ "ch",
    /* 0xF8 ш */ "sh", /* 0xF9 щ */ "shch",/* 0xFA ъ */ "",  /* 0xFB ы */ "y",
    /* 0xFC ь */ "",   /* 0xFD э */ "e",  /* 0xFE ю */ "yu", /* 0xFF я */ "ya",
};

/* Capitalize the first letter of `lower` into `out` (size>=8) and
 * return out. Used for uppercase Cyrillic ranges. */
static const char *cap_translit(const char *lower, char *out, size_t outsz)
{
    if (!lower || !lower[0]) {
        if (outsz)
            out[0] = 0;
        return out;
    }
    size_t n = strlen(lower);
    if (n + 1 > outsz)
        n = outsz - 1;
    out[0] = (char)Q_toupper((unsigned char)lower[0]);
    for (size_t i = 1; i < n; i++)
        out[i] = lower[i];
    out[n] = 0;
    return out;
}

static const char *translit_byte(uint8_t b, char *capbuf, size_t capsz)
{
    /* Special: Ё / ё. */
    if (b == 0xA8) {        /* Ё */
        const char *low = "yo";
        return cap_translit(low, capbuf, capsz);
    }
    if (b == 0xB8) {        /* ё */
        return "yo";
    }
    /* Lowercase block 0xE0..0xFF. */
    if (b >= 0xE0 && b <= 0xFF) {
        const char *low = rus_translit_lower[b - 0xE0];
        /* `х` style override. */
        if (b == 0xF5 && cl_translit_x_style && cl_translit_x_style->integer == 1)
            low = "h";
        return low;
    }
    /* Uppercase block 0xC0..0xDF (А..Я). Reuse the lowercase table by
     * dropping the case bit, then capitalize the first ASCII letter. */
    if (b >= 0xC0 && b <= 0xDF) {
        const char *low = rus_translit_lower[b - 0xC0];
        if (b == 0xD5 && cl_translit_x_style && cl_translit_x_style->integer == 1)
            low = "h";
        return cap_translit(low, capbuf, capsz);
    }
    return NULL;
}

size_t Q2PROX_RuChatTranslit(const char *src, char *out, size_t outsz)
{
    if (!out || outsz == 0)
        return 0;
    if (!src) {
        out[0] = 0;
        return 0;
    }
    size_t n = 0;
    char capbuf[8];
    for (const uint8_t *p = (const uint8_t *)src; *p; p++) {
        uint8_t b = *p;
        if (b < 0x80) {
            /* ASCII byte: preserve byte-for-byte. Strip CR/LF — they
             * have no place in chat transliteration. */
            if (b == '\r' || b == '\n')
                continue;
            if (n + 1 < outsz)
                out[n] = (char)b;
            n++;
            continue;
        }
        const char *rep = translit_byte(b, capbuf, sizeof(capbuf));
        if (!rep)
            continue;   /* drop unmappable high bytes silently */
        for (const char *r = rep; *r; r++) {
            if (n + 1 < outsz)
                out[n] = *r;
            n++;
        }
    }
    if (n >= outsz)
        n = outsz - 1;
    out[n] = 0;
    return n;
}

/* ============================================================ */
/* Phase 2 prepare/replace command-prefix logic                 */
/* ============================================================ */

/* Recognized leading first-token command prefixes that the user typed
 * explicitly, which Phase 2 must preserve while transliterating only
 * the message tail. Order matters: longest first to avoid /cmd matching
 * ahead of /cmd say. */
static const char *const explicit_prefixes[] = {
    "cmd say_team",
    "cmd say",
    "say_team",
    "say",
    NULL,
};

/* If `s` starts with an optional `/` or `\` followed by one of the
 * explicit prefixes, return the byte length of the prefix (including
 * the leading slash if present and the trailing space-or-EOL). Returns
 * 0 if no match. The matched span is what the caller must preserve
 * verbatim; the tail is transliterated. */
static size_t match_explicit_prefix(const char *s)
{
    if (!s || !*s)
        return 0;
    size_t off = 0;
    if (s[0] == '/' || s[0] == '\\')
        off = 1;
    for (int i = 0; explicit_prefixes[i]; i++) {
        const char *p = explicit_prefixes[i];
        size_t plen = strlen(p);
        if (Q_strncasecmp(s + off, p, plen) != 0)
            continue;
        char after = s[off + plen];
        /* Must be followed by whitespace or end-of-line so that, e.g.,
         * "say_teamhello" does not match "say_team". */
        if (after == 0 || after == ' ' || after == '\t')
            return off + plen + (after ? 1 : 0);
    }
    return 0;
}

bool Q2PROX_RuPrepareConsoleSubmit(const char *cmd, char *out, size_t outsz)
{
    if (!cmd || !out || outsz == 0)
        return false;
    if (!Q2PROX_HasCyrillic(cmd))
        return false;

    size_t prefix = match_explicit_prefix(cmd);
    /* Copy the preserved prefix byte-for-byte (it is ASCII command
     * syntax, never Cyrillic — we only matched ASCII letters above). */
    size_t n = 0;
    for (size_t i = 0; i < prefix && cmd[i]; i++) {
        if (n + 1 < outsz)
            out[n] = cmd[i];
        n++;
    }
    /* Transliterate the tail. */
    char tail[2048];
    Q2PROX_RuChatTranslit(cmd + prefix, tail, sizeof(tail));
    for (size_t i = 0; tail[i]; i++) {
        if (n + 1 < outsz)
            out[n] = tail[i];
        n++;
    }
    if (n >= outsz)
        n = outsz - 1;
    out[n] = 0;
    return true;
}

bool Q2PROX_RuPrepareChatSubmit(const char *cmd, char *out, size_t outsz)
{
    if (!cmd || !out || outsz == 0)
        return false;
    if (!Q2PROX_HasCyrillic(cmd))
        return false;
    /* Chat target is implicit (con.chat); no /say prefix to preserve. */
    Q2PROX_RuChatTranslit(cmd, out, outsz);
    return true;
}

/* ============================================================ */
/* Phase 4: quick menu aliases                                  */
/* ============================================================ */

/* Phase 2 cvar-browser follow-up (TZ
 * tz_2026-04-27_cvar_browser_commands_phase2_ru_search_groups_expansion.md):
 *
 * Storage refactor — public q2prox_quick_command_t in ru_input.h holds
 * UTF-8 RU strings + group + action.  Internal storage adds private
 * CP1251 alias arrays for the console matcher (input fields are
 * CP1251), kept out of the public surface.
 *
 * `Q2PROX_QuickCommand_Get` returns the embedded public struct —
 * no layout-compatible cast.
 *
 * `en_aliases_csv` / `ru_aliases_csv` are populated at init time by
 * `build_alias_csvs()` from the en_aliases[] / cp1251_aliases[]
 * arrays so authors don't hand-maintain three parallel lists. */
typedef struct {
    q2prox_quick_command_t   pub;             /* public face — exported */
    /* Private below this line (matcher / init only). */
    const char *const       *en_aliases;      /* ASCII aliases (also matcher) */
    const char *const       *cp1251_aliases;  /* CP1251 RU aliases (matcher) */
} quick_command_internal_t;

/* English (ASCII) accepted aliases — used by the matcher AND the
 * cvar browser display (joined into en_aliases_csv at init). */
static const char *const en_video[]      = { "video", NULL };
static const char *const en_hdr[]        = { "hdr", "HDR", NULL };
static const char *const en_sound[]      = { "sound", "audio", NULL };
static const char *const en_binaural[]   = { "binaural", "3d", "hrtf", NULL };
static const char *const en_volumes[]    = { "volumes", "volume", "soundvol", "soundvolumes", NULL };
static const char *const en_weaponvol[]  = { "weaponvol", "weaponvolume", "weaponvols", "weapons", NULL };
static const char *const en_othervol[]   = { "othervol", "othervolume", "othervols", "other", NULL };
static const char *const en_avfxvol[]    = { "avfxvol", "avfxvolume", "avfxvols", NULL };
static const char *const en_voice[]      = { "voice", NULL };
static const char *const en_mic[]        = { "mic", "microphone", NULL };
static const char *const en_soundactive[] = { "soundactive", "activesound", "activeaudio", NULL };
/* Q2PRO-X 1.4 — online music (PROMODJ) quick-commands (TZ §6). The fine-grained
 * playback commands (next/prev/seek/pause/stop/genre/probe/...) stay console/bind
 * only by design; these three cover the user-facing quick entries. */
static const char *const en_onlinemusic[]     = { "onlinemusic", "musicplayer", "promodj", NULL };
static const char *const en_onlinemusicmenu[] = { "onlinemusicmenu", "musicsettings", NULL };
static const char *const en_musiclucky[]      = { "musiclucky", "lucky", NULL };
/* Q2PRO-X 1.4 2026-06-05 (Codex review item #2) — shader binary cache diagnostics. */
static const char *const en_shadercacheinfo[]  = { "shadercacheinfo", "shadercache", "shader_cache_info", NULL };
static const char *const en_shadercacheclear[] = { "shadercacheclear", "shader_cache_clear", NULL };
static const char *const en_oled[]       = { "oled", NULL };
static const char *const en_config[]     = { "config", "cfg", "settings", NULL };
static const char *const en_network[]    = { "network", NULL };
static const char *const en_servers[]    = { "servers", "server", NULL };
static const char *const en_demos[]      = { "demos", "demo", NULL };
static const char *const en_cvars[]      = { "cvars", "cvar", NULL };
static const char *const en_sb_set[]     = { "serverbrowser", NULL };
static const char *const en_db_set[]     = { "demobrowser", NULL };
static const char *const en_gs_set[]     = { "gamestats", "gamestatistics", NULL };
static const char *const en_cb_set[]     = { "cvarbrowser", NULL };
static const char *const en_controls[]   = { "controls", "control", NULL };
static const char *const en_input[]      = { "input", NULL };
static const char *const en_keys[]       = { "keys", "binds", "keyboard", NULL };
static const char *const en_weaponbinds[]= { "weaponbinds", "weapons", NULL };
static const char *const en_weaponview[] = { "weaponview", NULL };
static const char *const en_mouse[]      = { "mouse", "zoom", NULL };
static const char *const en_xhair[]      = { "crosshair", NULL };
static const char *const en_laghax[]     = { "laghax", NULL };
static const char *const en_predict[]    = { "predict", "weaponpredict", NULL };
static const char *const en_weaponfx[]   = { "weaponfx", "projectiles", "muzzle", NULL };
static const char *const en_movement[]   = { "movement", NULL };
static const char *const en_movbasic[]   = { "movementbasics", "physics", "fixedmove", NULL };
static const char *const en_visibility[] = { "visibility", "highlights", "highlight", NULL };
static const char *const en_itemtog[]    = { "itemtoggles", NULL };
static const char *const en_itemcol[]    = { "itemcolors", NULL };
static const char *const en_weaptog[]    = { "weapontoggles", NULL };
static const char *const en_weapcol[]    = { "weaponcolors", NULL };
static const char *const en_pmcolors[]   = { "playermodelcolors", NULL };
static const char *const en_vfx[]        = { "vfx", "bloom", "fog", "sharpen", "visualfx", NULL };
static const char *const en_avfx[]       = { "avfx", NULL };
static const char *const en_avfxp[]      = { "avfxp", "avfxpresets", NULL };
static const char *const en_rain[]       = { "rain", NULL };
static const char *const en_water[]      = { "water", NULL };
static const char *const en_puddles[]    = { "puddles", "puddle", NULL };
static const char *const en_snow[]       = { "snow", NULL };
static const char *const en_snowflakes[] = { "snowflakes", "flakes", NULL };
static const char *const en_snowcover[]  = { "snowcover", "snowdrifts", "drifts", NULL };
static const char *const en_sky[]        = { "sky", NULL };
static const char *const en_storm[]      = { "storm", NULL };
static const char *const en_avfxs[]      = { "avfxs", "avfxsound", "avfxsounds", NULL };
static const char *const en_steam[]      = { "steam", NULL };
static const char *const en_avfxr[]      = { "avfxr", "avfxreset", NULL };
static const char *const en_avfxi[]      = { "avfxi", "avfxinfo", NULL };
static const char *const en_particles[]  = { "particles", NULL };
static const char *const en_railtrail[]  = { "railtrail", NULL };
static const char *const en_skins[]      = { "skins", NULL };
static const char *const en_downloads[]  = { "downloads", NULL };
static const char *const en_dplayer[]    = { "demoplayer", NULL };
static const char *const en_dana[]       = { "demoanalytics", "analytics", "heatmap", NULL };
static const char *const en_dana_col[]   = { "analyticscolors", NULL };
static const char *const en_ditt[]       = { "itemtimers", "timers", NULL };
static const char *const en_ditt_col[]   = { "itemtimercolors", NULL };
/* Q2PRO-X 1.5 live item timers — aliases deliberately disjoint from the
 * demo-timer set above (/itemtimers /timers) to avoid collision. */
static const char *const en_lit[]        = { "liveitemtimers", "livetimers", "itemrespawn", "respawntimers", NULL };
static const char *const en_iface[]      = { "interface", "ui", "hud", NULL };
static const char *const en_layout[]     = { "layout", NULL };
static const char *const en_alpha[]      = { "alpha", NULL };
static const char *const en_modhelp[]    = { "modhelp", NULL };
static const char *const en_teamhud[]    = { "teamhud", NULL };
static const char *const en_scripts[]    = { "scripts", NULL };
static const char *const en_pre_basic[] = { "basicpresets", "presetsbasic", NULL };
static const char *const en_pre_space[] = { "spacepresets", NULL };
static const char *const en_pre_misc[] = { "miscpresets", NULL };
static const char *const en_pre_music[] = { "musicpresets", NULL };
static const char *const en_pre_extra[] = { "extrapresets", NULL };
static const char *const en_pre_canrun[] = { "canrunpresets", NULL };
static const char *const en_pre_hdr[] = { "hdrpresets", "presetshdr", NULL };
static const char *const en_pre_custom[] = { "custompresets", NULL };
static const char *const en_details[] = { "avfxdetails", "details", NULL };
static const char *const en_enhanced[] = { "avfxenhanced", "enhanced", NULL };
static const char *const en_ashdust[] = { "ashdustmist", NULL };
static const char *const en_wimp[] = { "weaponimpacts", NULL };
static const char *const en_wsimp[] = { "snowimpacts", NULL };
static const char *const en_lightning[] = { "lightning", NULL };
static const char *const en_discharges[] = { "discharges", NULL };
static const char *const en_wsurf[] = { "watersurface", NULL };
static const char *const en_wreal[] = { "realwater", NULL };
static const char *const en_watcol[] = { "watercolor", NULL };
static const char *const en_wfoam[] = { "waterfoam", NULL };
static const char *const en_wref[] = { "waterreflections", NULL };
static const char *const en_pdet[] = { "puddledetail", NULL };
static const char *const en_pref[] = { "puddlereflections", NULL };
static const char *const en_sflk[] = { "fractalsnow", NULL };
static const char *const en_scvshp[] = { "snowshape", NULL };
static const char *const en_scvvol[] = { "snowvolume", NULL };
static const char *const en_scvlit[] = { "snowlight", NULL };
static const char *const en_sun[] = { "sun", NULL };
static const char *const en_sunb[] = { "sunbeams", NULL };
static const char *const en_moon[] = { "moon", NULL };
static const char *const en_stars[] = { "stars", NULL };
static const char *const en_starvis[] = { "starvisibility", NULL };
static const char *const en_starcat[] = { "starcatalog", NULL };
static const char *const en_starcol[] = { "starcolors", NULL };
static const char *const en_skyobj[] = { "skyobjects", NULL };
static const char *const en_milky[] = { "milkyway", NULL };
static const char *const en_planets[] = { "planets", NULL };
static const char *const en_masters[] = { "masters", NULL };
static const char *const en_blackhole[] = { "blackhole", NULL };
static const char *const en_earth[] = { "earth", NULL };
static const char *const en_spaceships[] = { "spaceships", NULL };
static const char *const en_grass[] = { "grass", NULL };
static const char *const en_mirrors[] = { "mirrors", NULL };
static const char *const en_tessellation[] = { "tessellation", NULL };
static const char *const en_surfacematerials[] = { "surfacematerials", NULL };
static const char *const ru_surfacematerials[] = { "\xec\xe0\xf2\xe5\xf0\xe8\xe0\xeb\xfb\xef\xee\xe2\xe5\xf0\xf5\xed\xee\xf1\xf2\xe5\xe9", NULL };  /* материалыповерхностей */
static const char *const en_constel[] = { "constellations", NULL };
static const char *const en_meteors[] = { "meteors", NULL };
static const char *const en_comets[] = { "comets", NULL };
static const char *const en_impmet[] = { "impactmeteors", NULL };
static const char *const en_metdmg[] = { "meteordamage", NULL };
static const char *const en_volfog[] = { "volfog", "fogvolume", NULL };
static const char *const en_fogshp[] = { "fogshape", NULL };
static const char *const en_foglook[] = { "foglook", NULL };
static const char *const en_foglit[] = { "foglighting", NULL };
static const char *const en_volcl[] = { "volclouds", "cloudvolume", NULL };
static const char *const en_clshp[] = { "cloudshape", NULL };
static const char *const en_cldet[] = { "clouddetail", NULL };
static const char *const en_cllit[] = { "cloudlighting", NULL };
static const char *const en_cllay[] = { "cloudlayers", NULL };
static const char *const en_cllay1[] = { "cloudlayer1", NULL };
static const char *const en_cllay2[] = { "cloudlayer2", NULL };
static const char *const en_cllay3[] = { "cloudlayer3", NULL };
static const char *const en_flash[] = { "flashlight", NULL };
static const char *const en_flashsh[] = { "flashlightshadows", NULL };
static const char *const en_moncon[] = { "monstercontacts", NULL };
static const char *const en_spexp[] = { "experiments", NULL };
static const char *const en_sptr[] = { "training", NULL };
static const char *const en_spdmtr[] = { "dmtraining", NULL };
static const char *const en_spmut[] = { "mutator", NULL };
static const char *const en_spgeo[] = { "geometry", NULL };
static const char *const en_spmv[] = { "monstervariants", NULL };
static const char *const en_splq[] = { "liquidswap", NULL };

/* Russian accepted aliases as CP1251 hex literals — used by the
 * matcher (engine console / chat input is CP1251). The cvar browser
 * does NOT read these directly; it gets pre-formatted UTF-8 CSVs at
 * runtime. Comments above each row name the original UTF-8 word so
 * grep/maintenance stays sane. */
/* видео */
static const char *const ru_video[]      = { "\xe2\xe8\xe4\xe5\xee", NULL };
/* хдр */
static const char *const ru_hdr[]        = { "\xf5\xe4\xf0", NULL };
/* звук, аудио */
static const char *const ru_sound[]      = { "\xe7\xe2\xf3\xea",
                                              "\xe0\xf3\xe4\xe8\xee", NULL };
/* бинаурал, наушники */
static const char *const ru_binaural[]   = { "\xe1\xe8\xed\xe0\xf3\xf0\xe0\xeb",
                                              "\xed\xe0\xf3\xf8\xed\xe8\xea\xe8", NULL };
/* громкость, громкости, звуки, громкостьзвуков */
static const char *const ru_volumes[]    = { "\xe3\xf0\xee\xec\xea\xee\xf1\xf2\xfc",
                                              "\xe3\xf0\xee\xec\xea\xee\xf1\xf2\xe8",
                                              "\xe7\xe2\xf3\xea\xe8",
                                              "\xe3\xf0\xee\xec\xea\xee\xf1\xf2\xfc\xe7\xe2\xf3\xea\xee\xe2", NULL };
/* громкостьоружия, оружие */
static const char *const ru_weaponvol[]  = { "\xe3\xf0\xee\xec\xea\xee\xf1\xf2\xfc\xee\xf0\xf3\xe6\xe8\xff",
                                              "\xee\xf0\xf3\xe6\xe8\xe5", NULL };
/* прочиезвуки, прочее, громкостьпрочих */
static const char *const ru_othervol[]   = { "\xef\xf0\xee\xf7\xe8\xe5\xe7\xe2\xf3\xea\xe8",
                                              "\xef\xf0\xee\xf7\xe5\xe5",
                                              "\xe3\xf0\xee\xec\xea\xee\xf1\xf2\xfc\xef\xf0\xee\xf7\xe8\xf5", NULL };
/* громкостьavfx, avfxгромкость */
static const char *const ru_avfxvol[]    = { "\xe3\xf0\xee\xec\xea\xee\xf1\xf2\xfc" "avfx",
                                              "avfx\xe3\xf0\xee\xec\xea\xee\xf1\xf2\xfc", NULL };
/* голос */
static const char *const ru_voice[]      = { "\xe3\xee\xeb\xee\xf1", NULL };
/* микрофон */
static const char *const ru_mic[]        = { "\xec\xe8\xea\xf0\xee\xf4\xee\xed", NULL };
/* активныйзвук, звукканалы — conservative RU aliases for soundactive */
static const char *const ru_soundactive[] = {
    "\xe0\xea\xf2\xe8\xe2\xed\xfb\xe9\xe7\xe2\xf3\xea",
    "\xe7\xe2\xf3\xea\xea\xe0\xed\xe0\xeb\xfb",
    NULL };
/* музыка, плеер, промодж */
static const char *const ru_onlinemusic[]     = {
    "\xec\xf3\xe7\xfb\xea\xe0", "\xef\xeb\xe5\xe5\xf0", "\xef\xf0\xee\xec\xee\xe4\xe6", NULL };
/* музыкаменю */
static const char *const ru_onlinemusicmenu[] = { "\xec\xf3\xe7\xfb\xea\xe0\xec\xe5\xed\xfe", NULL };
/* повезёт, повезет */
static const char *const ru_musiclucky[]      = {
    "\xef\xee\xe2\xe5\xe7\xb8\xf2", "\xef\xee\xe2\xe5\xe7\xe5\xf2", NULL };
/* олед */
static const char *const ru_oled[]       = { "\xee\xeb\xe5\xe4", NULL };
/* конфиг, настройки */
static const char *const ru_config[]     = { "\xea\xee\xed\xf4\xe8\xe3",
                                              "\xed\xe0\xf1\xf2\xf0\xee\xe9\xea\xe8", NULL };
/* сеть */
static const char *const ru_network[]    = { "\xf1\xe5\xf2\xfc", NULL };
/* серверы, сервер */
static const char *const ru_servers[]    = { "\xf1\xe5\xf0\xe2\xe5\xf0\xfb",
                                              "\xf1\xe5\xf0\xe2\xe5\xf0", NULL };
/* демки, демо */
static const char *const ru_demos[]      = { "\xe4\xe5\xec\xea\xe8",
                                              "\xe4\xe5\xec\xee", NULL };
/* квары, цвары, переменные */
static const char *const ru_cvars[]      = { "\xea\xe2\xe0\xf0\xfb",
                                              "\xf6\xe2\xe0\xf0\xfb",
                                              "\xef\xe5\xf0\xe5\xec\xe5\xed\xed\xfb\xe5", NULL };
/* браузерсерверов */
static const char *const ru_sb_set[]     = { "\xe1\xf0\xe0\xf3\xe7\xe5\xf0\xf1\xe5\xf0\xe2\xe5\xf0\xee\xe2", NULL };
/* браузердемок */
static const char *const ru_db_set[]     = { "\xe1\xf0\xe0\xf3\xe7\xe5\xf0\xe4\xe5\xec\xee\xea", NULL };
/* статистикаигры */
static const char *const ru_gs_set[]     = { "\xf1\xf2\xe0\xf2\xe8\xf1\xf2\xe8\xea\xe0\xe8\xe3\xf0\xfb", NULL };
/* справочник */
static const char *const ru_cb_set[]     = { "\xf1\xef\xf0\xe0\xe2\xee\xf7\xed\xe8\xea", NULL };
/* управление */
static const char *const ru_controls[]   = { "\xf3\xef\xf0\xe0\xe2\xeb\xe5\xed\xe8\xe5", NULL };
/* ввод */
static const char *const ru_input[]      = { "\xe2\xe2\xee\xe4", NULL };
/* клавиши, бинды, клавиатура */
static const char *const ru_keys[]       = { "\xea\xeb\xe0\xe2\xe8\xf8\xe8",
                                              "\xe1\xe8\xed\xe4\xfb",
                                              "\xea\xeb\xe0\xe2\xe8\xe0\xf2\xf3\xf0\xe0", NULL };
/* биндыоружия, оружиебинды */
static const char *const ru_wbinds[]     = { "\xe1\xe8\xed\xe4\xfb\xee\xf0\xf3\xe6\xe8\xff", NULL };
/* видоружия */
static const char *const ru_wview[]      = { "\xe2\xe8\xe4\xee\xf0\xf3\xe6\xe8\xff", NULL };
/* мышь, зум */
static const char *const ru_mouse[]      = { "\xec\xfb\xf8\xfc",
                                              "\xe7\xf3\xec", NULL };
/* прицел */
static const char *const ru_xhair[]      = { "\xef\xf0\xe8\xf6\xe5\xeb", NULL };
/* лагхакс */
static const char *const ru_laghax[]     = { "\xeb\xe0\xe3\xf5\xe0\xea\xf1", NULL };
/* предикт, предсказание, предикторужия */
static const char *const ru_predict[]    = { "\xef\xf0\xe5\xe4\xe8\xea\xf2",
                                              "\xef\xf0\xe5\xe4\xf1\xea\xe0\xe7\xe0\xed\xe8\xe5",
                                              "\xef\xf0\xe5\xe4\xe8\xea\xf2\xee\xf0\xf3\xe6\xe8\xff", NULL };
/* частиоружия, выстрелы, снаряды */
static const char *const ru_wfx[]        = { "\xf7\xe0\xf1\xf2\xe8\xee\xf0\xf3\xe6\xe8\xff",
                                              "\xe2\xfb\xf1\xf2\xf0\xe5\xeb\xfb",
                                              "\xf1\xed\xe0\xf0\xff\xe4\xfb", NULL };
/* движение */
static const char *const ru_move[]       = { "\xe4\xe2\xe8\xe6\xe5\xed\xe8\xe5", NULL };
/* физика, фиксдмув */
static const char *const ru_movbasic[]   = { "\xf4\xe8\xe7\xe8\xea\xe0",
                                              "\xf4\xe8\xea\xf1\xe4\xec\xf3\xe2", NULL };
/* подсветка, видимость, хайлайт */
static const char *const ru_vis[]        = { "\xef\xee\xe4\xf1\xe2\xe5\xf2\xea\xe0",
                                              "\xe2\xe8\xe4\xe8\xec\xee\xf1\xf2\xfc",
                                              "\xf5\xe0\xe9\xeb\xe0\xe9\xf2", NULL };
/* предметы */
static const char *const ru_items[]      = { "\xef\xf0\xe5\xe4\xec\xe5\xf2\xfb", NULL };
/* цветапредметов */
static const char *const ru_itemcol[]    = { "\xf6\xe2\xe5\xf2\xe0\xef\xf0\xe5\xe4\xec\xe5\xf2\xee\xe2", NULL };
/* подсветкаоружия */
static const char *const ru_wtog[]       = { "\xef\xee\xe4\xf1\xe2\xe5\xf2\xea\xe0\xee\xf0\xf3\xe6\xe8\xff", NULL };
/* цветаоружия */
static const char *const ru_wcol[]       = { "\xf6\xe2\xe5\xf2\xe0\xee\xf0\xf3\xe6\xe8\xff", NULL };
/* цветамоделей */
static const char *const ru_pmcol[]      = { "\xf6\xe2\xe5\xf2\xe0\xec\xee\xe4\xe5\xeb\xe5\xe9", NULL };
/* эффекты, визуал, блум */
static const char *const ru_vfx[]        = { "\xfd\xf4\xf4\xe5\xea\xf2\xfb",
                                              "\xe2\xe8\xe7\xf3\xe0\xeb",
                                              "\xe1\xeb\xf3\xec", NULL };
/* дождь */
static const char *const ru_rain[]       = { "\xe4\xee\xe6\xe4\xfc", NULL };
/* вода */
static const char *const ru_water[]      = { "\xe2\xee\xe4\xe0", NULL };
/* лужи */
static const char *const ru_puddles[]    = { "\xeb\xf3\xe6\xe8", NULL };
/* снег */
static const char *const ru_snow[]       = { "\xf1\xed\xe5\xe3", NULL };
/* снежинки */
static const char *const ru_snowflakes[] = { "\xf1\xed\xe5\xe6\xe8\xed\xea\xe8", NULL };
/* покров */
static const char *const ru_snowcover[]  = { "\xef\xee\xea\xf0\xee\xe2", NULL };
/* небо */
static const char *const ru_sky[]        = { "\xed\xe5\xe1\xee", NULL };
/* гроза */
static const char *const ru_storm[]      = { "\xe3\xf0\xee\xe7\xe0", NULL };
/* пар */
static const char *const ru_steam[]      = { "\xef\xe0\xf0", NULL };
/* частицы */
static const char *const ru_particles[]  = { "\xf7\xe0\xf1\xf2\xe8\xf6\xfb", NULL };
/* рейлтрейл */
static const char *const ru_railtrail[]  = { "\xf0\xe5\xe9\xeb\xf2\xf0\xe5\xe9\xeb", NULL };
/* скины */
static const char *const ru_skins[]      = { "\xf1\xea\xe8\xed\xfb", NULL };
/* загрузки */
static const char *const ru_downloads[]  = { "\xe7\xe0\xe3\xf0\xf3\xe7\xea\xe8", NULL };
/* плеердемо */
static const char *const ru_dplayer[]    = { "\xef\xeb\xe5\xe5\xf0\xe4\xe5\xec\xee", NULL };
/* аналитика, аналитикадемо, хитмап */
static const char *const ru_dana[]       = { "\xe0\xed\xe0\xeb\xe8\xf2\xe8\xea\xe0",
                                              "\xe0\xed\xe0\xeb\xe8\xf2\xe8\xea\xe0\xe4\xe5\xec\xee",
                                              "\xf5\xe8\xf2\xec\xe0\xef", NULL };
/* цветааналитики */
static const char *const ru_dana_col[]   = { "\xf6\xe2\xe5\xf2\xe0\xe0\xed\xe0\xeb\xe8\xf2\xe8\xea\xe8", NULL };
/* таймеры, таймерыпредметов */
static const char *const ru_ditt[]       = { "\xf2\xe0\xe9\xec\xe5\xf0\xfb",
                                              "\xf2\xe0\xe9\xec\xe5\xf0\xfb\xef\xf0\xe5\xe4\xec\xe5\xf2\xee\xe2", NULL };
/* цветатаймеров */
static const char *const ru_ditt_col[]   = { "\xf6\xe2\xe5\xf2\xe0\xf2\xe0\xe9\xec\xe5\xf0\xee\xe2", NULL };
/* лайвтаймеры, респавнтаймеры, таймерыреспавна (живые таймеры 1.5;
 * не пересекаются с демо-алиасами /таймеры /таймерыпредметов) */
static const char *const ru_lit[]        = { "\xeb\xe0\xe9\xe2\xf2\xe0\xe9\xec\xe5\xf0\xfb",
                                             "\xf0\xe5\xf1\xef\xe0\xe2\xed\xf2\xe0\xe9\xec\xe5\xf0\xfb",
                                             "\xf2\xe0\xe9\xec\xe5\xf0\xfb\xf0\xe5\xf1\xef\xe0\xe2\xed\xe0", NULL };
/* интерфейс, худ */
static const char *const ru_iface[]      = { "\xe8\xed\xf2\xe5\xf0\xf4\xe5\xe9\xf1",
                                              "\xf5\xf3\xe4", NULL };
/* размер */
static const char *const ru_layout[]     = { "\xf0\xe0\xe7\xec\xe5\xf0", NULL };
/* прозрачность */
static const char *const ru_alpha[]      = { "\xef\xf0\xee\xe7\xf0\xe0\xf7\xed\xee\xf1\xf2\xfc", NULL };
/* оверлеймода */
static const char *const ru_modhelp[]    = { "\xee\xe2\xe5\xf0\xeb\xe5\xe9\xec\xee\xe4\xe0", NULL };
/* командныйhud */
static const char *const ru_teamhud[]    = { "\xea\xee\xec\xe0\xed\xe4\xed\xfb\xe9hud", NULL };
/* скрипты */
static const char *const ru_scripts[]    = { "\xf1\xea\xf0\xe8\xef\xf2\xfb", NULL };
/* базовыепресеты, базовые */
static const char *const ru_pre_basic[] = { "\xe1\xe0\xe7\xee\xe2\xfb\xe5\xef\xf0\xe5\xf1\xe5\xf2\xfb", "\xe1\xe0\xe7\xee\xe2\xfb\xe5", NULL };
/* космос, космическиепресеты */
static const char *const ru_pre_space[] = { "\xea\xee\xf1\xec\xee\xf1", "\xea\xee\xf1\xec\xe8\xf7\xe5\xf1\xea\xe8\xe5\xef\xf0\xe5\xf1\xe5\xf2\xfb", NULL };
/* разныепресеты, прочиепресеты */
static const char *const ru_pre_misc[] = { "\xf0\xe0\xe7\xed\xfb\xe5\xef\xf0\xe5\xf1\xe5\xf2\xfb", "\xef\xf0\xee\xf7\xe8\xe5\xef\xf0\xe5\xf1\xe5\xf2\xfb", NULL };
/* музыкальные, музыкальныепресеты */
static const char *const ru_pre_music[] = { "\xec\xf3\xe7\xfb\xea\xe0\xeb\xfc\xed\xfb\xe5", "\xec\xf3\xe7\xfb\xea\xe0\xeb\xfc\xed\xfb\xe5\xef\xf0\xe5\xf1\xe5\xf2\xfb", NULL };
/* экстра, экстрапресеты */
static const char *const ru_pre_extra[] = { "\xfd\xea\xf1\xf2\xf0\xe0", "\xfd\xea\xf1\xf2\xf0\xe0\xef\xf0\xe5\xf1\xe5\xf2\xfb", NULL };
/* тестпк, потянетли */
static const char *const ru_pre_canrun[] = { "\xf2\xe5\xf1\xf2\xef\xea", "\xef\xee\xf2\xff\xed\xe5\xf2\xeb\xe8", NULL };
/* хдрпресеты */
static const char *const ru_pre_hdr[] = { "\xf5\xe4\xf0\xef\xf0\xe5\xf1\xe5\xf2\xfb", NULL };
/* пользовательские, своипресеты */
static const char *const ru_pre_custom[] = { "\xef\xee\xeb\xfc\xe7\xee\xe2\xe0\xf2\xe5\xeb\xfc\xf1\xea\xe8\xe5", "\xf1\xe2\xee\xe8\xef\xf0\xe5\xf1\xe5\xf2\xfb", NULL };
/* деталиavfx, детали */
static const char *const ru_details[] = { "\xe4\xe5\xf2\xe0\xeb\xe8\x61\x76\x66\x78", "\xe4\xe5\xf2\xe0\xeb\xe8", NULL };
/* расширенныеavfx, расширенные */
static const char *const ru_enhanced[] = { "\xf0\xe0\xf1\xf8\xe8\xf0\xe5\xed\xed\xfb\xe5\x61\x76\x66\x78", "\xf0\xe0\xf1\xf8\xe8\xf0\xe5\xed\xed\xfb\xe5", NULL };
/* пепел, пыльдымка */
static const char *const ru_ashdust[] = { "\xef\xe5\xef\xe5\xeb", "\xef\xfb\xeb\xfc\xe4\xfb\xec\xea\xe0", NULL };
/* попаданияоружия, попадания */
static const char *const ru_wimp[] = { "\xef\xee\xef\xe0\xe4\xe0\xed\xe8\xff\xee\xf0\xf3\xe6\xe8\xff", "\xef\xee\xef\xe0\xe4\xe0\xed\xe8\xff", NULL };
/* попаданиявснег */
static const char *const ru_wsimp[] = { "\xef\xee\xef\xe0\xe4\xe0\xed\xe8\xff\xe2\xf1\xed\xe5\xe3", NULL };
/* молния, молнии */
static const char *const ru_lightning[] = { "\xec\xee\xeb\xed\xe8\xff", "\xec\xee\xeb\xed\xe8\xe8", NULL };
/* разряды */
static const char *const ru_discharges[] = { "\xf0\xe0\xe7\xf0\xff\xe4\xfb", NULL };
/* поверхностьводы */
static const char *const ru_wsurf[] = { "\xef\xee\xe2\xe5\xf0\xf5\xed\xee\xf1\xf2\xfc\xe2\xee\xe4\xfb", NULL };
/* реалвода, реалистичнаявода */
static const char *const ru_wreal[] = { "\xf0\xe5\xe0\xeb\xe2\xee\xe4\xe0", "\xf0\xe5\xe0\xeb\xe8\xf1\xf2\xe8\xf7\xed\xe0\xff\xe2\xee\xe4\xe0", NULL };
/* цветводы */
static const char *const ru_watcol[] = { "\xf6\xe2\xe5\xf2\xe2\xee\xe4\xfb", NULL };
/* пенаводы */
static const char *const ru_wfoam[] = { "\xef\xe5\xed\xe0\xe2\xee\xe4\xfb", NULL };
/* отраженияводы */
static const char *const ru_wref[] = { "\xee\xf2\xf0\xe0\xe6\xe5\xed\xe8\xff\xe2\xee\xe4\xfb", NULL };
/* деталилуж */
static const char *const ru_pdet[] = { "\xe4\xe5\xf2\xe0\xeb\xe8\xeb\xf3\xe6", NULL };
/* отражениялуж */
static const char *const ru_pref[] = { "\xee\xf2\xf0\xe0\xe6\xe5\xed\xe8\xff\xeb\xf3\xe6", NULL };
/* снежинкиформа, формаснежинок */
static const char *const ru_sflk[] = { "\xf1\xed\xe5\xe6\xe8\xed\xea\xe8\xf4\xee\xf0\xec\xe0", "\xf4\xee\xf0\xec\xe0\xf1\xed\xe5\xe6\xe8\xed\xee\xea", NULL };
/* краяснега */
static const char *const ru_scvshp[] = { "\xea\xf0\xe0\xff\xf1\xed\xe5\xe3\xe0", NULL };
/* сугробы */
static const char *const ru_scvvol[] = { "\xf1\xf3\xe3\xf0\xee\xe1\xfb", NULL };
/* светснега */
static const char *const ru_scvlit[] = { "\xf1\xe2\xe5\xf2\xf1\xed\xe5\xe3\xe0", NULL };
/* солнце */
static const char *const ru_sun[] = { "\xf1\xee\xeb\xed\xf6\xe5", NULL };
/* лучисолнца */
static const char *const ru_sunb[] = { "\xeb\xf3\xf7\xe8\xf1\xee\xeb\xed\xf6\xe0", NULL };
/* луна */
static const char *const ru_moon[] = { "\xeb\xf3\xed\xe0", NULL };
/* звёзды, звезды */
static const char *const ru_stars[] = { "\xe7\xe2\xb8\xe7\xe4\xfb", "\xe7\xe2\xe5\xe7\xe4\xfb", NULL };
/* видимостьзвезд */
static const char *const ru_starvis[] = { "\xe2\xe8\xe4\xe8\xec\xee\xf1\xf2\xfc\xe7\xe2\xe5\xe7\xe4", NULL };
/* каталогзвезд */
static const char *const ru_starcat[] = { "\xea\xe0\xf2\xe0\xeb\xee\xe3\xe7\xe2\xe5\xe7\xe4", NULL };
/* цветазвезд */
static const char *const ru_starcol[] = { "\xf6\xe2\xe5\xf2\xe0\xe7\xe2\xe5\xe7\xe4", NULL };
/* объектынеба */
static const char *const ru_skyobj[] = { "\xee\xe1\xfa\xe5\xea\xf2\xfb\xed\xe5\xe1\xe0", NULL };
/* млечныйпуть */
static const char *const ru_milky[] = { "\xec\xeb\xe5\xf7\xed\xfb\xe9\xef\xf3\xf2\xfc", NULL };
/* планеты */
static const char *const ru_planets[] = { "\xef\xeb\xe0\xed\xe5\xf2\xfb", NULL };
static const char *const ru_masters[] = { "\xec\xe0\xf1\xf2\xe5\xf0\xfb", NULL };                        /* мастеры */
static const char *const ru_blackhole[] = { "\xf7\xb8\xf0\xed\xe0\xff\xe4\xfb\xf0\xe0",                 /* чёрнаядыра */
                                             "\xf7\xe5\xf0\xed\xe0\xff\xe4\xfb\xf0\xe0", NULL };         /* чернаядыра */
static const char *const ru_earth[] = { "\xe7\xe5\xec\xeb\xff", NULL };                                 /* земля */
static const char *const ru_spaceships[] = { "\xea\xee\xf0\xe0\xe1\xeb\xe8", NULL };                    /* корабли */
static const char *const ru_grass[] = { "\xf2\xf0\xe0\xe2\xe0", NULL };                                 /* трава */
static const char *const ru_mirrors[] = { "\xe7\xe5\xf0\xea\xe0\xeb\xe0", NULL };                       /* зеркала */
static const char *const ru_tessellation[] = { "\xf2\xe5\xf1\xf1\xe5\xeb\xff\xf6\xe8\xff", NULL };      /* тесселяция */
/* созвездия */
static const char *const ru_constel[] = { "\xf1\xee\xe7\xe2\xe5\xe7\xe4\xe8\xff", NULL };
/* метеоры */
static const char *const ru_meteors[] = { "\xec\xe5\xf2\xe5\xee\xf0\xfb", NULL };
/* кометы */
static const char *const ru_comets[] = { "\xea\xee\xec\xe5\xf2\xfb", NULL };
/* падающиеметеоры */
static const char *const ru_impmet[] = { "\xef\xe0\xe4\xe0\xfe\xf9\xe8\xe5\xec\xe5\xf2\xe5\xee\xf0\xfb", NULL };
/* уронметеоров */
static const char *const ru_metdmg[] = { "\xf3\xf0\xee\xed\xec\xe5\xf2\xe5\xee\xf0\xee\xe2", NULL };
/* туман, объёмныйтуман */
static const char *const ru_volfog[] = { "\xf2\xf3\xec\xe0\xed", "\xee\xe1\xfa\xb8\xec\xed\xfb\xe9\xf2\xf3\xec\xe0\xed", NULL };
/* форматумана */
static const char *const ru_fogshp[] = { "\xf4\xee\xf0\xec\xe0\xf2\xf3\xec\xe0\xed\xe0", NULL };
/* видтумана */
static const char *const ru_foglook[] = { "\xe2\xe8\xe4\xf2\xf3\xec\xe0\xed\xe0", NULL };
/* светтумана */
static const char *const ru_foglit[] = { "\xf1\xe2\xe5\xf2\xf2\xf3\xec\xe0\xed\xe0", NULL };
/* облака, объёмныеоблака */
static const char *const ru_volcl[] = { "\xee\xe1\xeb\xe0\xea\xe0", "\xee\xe1\xfa\xb8\xec\xed\xfb\xe5\xee\xe1\xeb\xe0\xea\xe0", NULL };
/* формаоблаков */
static const char *const ru_clshp[] = { "\xf4\xee\xf0\xec\xe0\xee\xe1\xeb\xe0\xea\xee\xe2", NULL };
/* деталиоблаков */
static const char *const ru_cldet[] = { "\xe4\xe5\xf2\xe0\xeb\xe8\xee\xe1\xeb\xe0\xea\xee\xe2", NULL };
/* светоблаков */
static const char *const ru_cllit[] = { "\xf1\xe2\xe5\xf2\xee\xe1\xeb\xe0\xea\xee\xe2", NULL };
/* слоиоблаков */
static const char *const ru_cllay[] = { "\xf1\xeb\xee\xe8\xee\xe1\xeb\xe0\xea\xee\xe2", NULL };
/* слойоблаков1 */
static const char *const ru_cllay1[] = { "\xf1\xeb\xee\xe9\xee\xe1\xeb\xe0\xea\xee\xe2\x31", NULL };
/* слойоблаков2 */
static const char *const ru_cllay2[] = { "\xf1\xeb\xee\xe9\xee\xe1\xeb\xe0\xea\xee\xe2\x32", NULL };
/* слойоблаков3 */
static const char *const ru_cllay3[] = { "\xf1\xeb\xee\xe9\xee\xe1\xeb\xe0\xea\xee\xe2\x33", NULL };
/* фонарик */
static const char *const ru_flash[] = { "\xf4\xee\xed\xe0\xf0\xe8\xea", NULL };
/* тенифонарика */
static const char *const ru_flashsh[] = { "\xf2\xe5\xed\xe8\xf4\xee\xed\xe0\xf0\xe8\xea\xe0", NULL };
/* контактымонстров */
static const char *const ru_moncon[] = { "\xea\xee\xed\xf2\xe0\xea\xf2\xfb\xec\xee\xed\xf1\xf2\xf0\xee\xe2", NULL };
/* эксперименты */
static const char *const ru_spexp[] = { "\xfd\xea\xf1\xef\xe5\xf0\xe8\xec\xe5\xed\xf2\xfb", NULL };
/* тренировка */
static const char *const ru_sptr[] = { "\xf2\xf0\xe5\xed\xe8\xf0\xee\xe2\xea\xe0", NULL };
/* дмтренировка */
static const char *const ru_spdmtr[] = { "\xe4\xec\xf2\xf0\xe5\xed\xe8\xf0\xee\xe2\xea\xe0", NULL };
/* мутатор */
static const char *const ru_spmut[] = { "\xec\xf3\xf2\xe0\xf2\xee\xf0", NULL };
/* геометрия */
static const char *const ru_spgeo[] = { "\xe3\xe5\xee\xec\xe5\xf2\xf0\xe8\xff", NULL };
/* монстрывнешность */
static const char *const ru_spmv[] = { "\xec\xee\xed\xf1\xf2\xf0\xfb\xe2\xed\xe5\xf8\xed\xee\xf1\xf2\xfc", NULL };
/* подменажидкостей */
static const char *const ru_splq[] = { "\xef\xee\xe4\xec\xe5\xed\xe0\xe6\xe8\xe4\xea\xee\xf1\xf2\xe5\xe9", NULL };
/* кешшейдеров, инфокешшейдеров, шейдеркеш */
static const char *const ru_shadercacheinfo[] = { "\xea\xe5\xf8\xf8\xe5\xe9\xe4\xe5\xf0\xee\xe2", "\xe8\xed\xf4\xee\xea\xe5\xf8\xf8\xe5\xe9\xe4\xe5\xf0\xee\xe2", "\xf8\xe5\xe9\xe4\xe5\xf0\xea\xe5\xf8", NULL };
/* очиститькешшейдеров, сброскешшейдеров */
static const char *const ru_shadercacheclear[] = { "\xee\xf7\xe8\xf1\xf2\xe8\xf2\xfc\xea\xe5\xf8\xf8\xe5\xe9\xe4\xe5\xf0\xee\xe2", "\xf1\xe1\xf0\xee\xf1\xea\xe5\xf8\xf8\xe5\xe9\xe4\xe5\xf0\xee\xe2", NULL };
/* avfx, авфх, погодаavfx */
static const char *const ru_avfx[] = { "\x61\x76\x66\x78", "\xe0\xe2\xf4\xf5", "\xef\xee\xe3\xee\xe4\xe0\x61\x76\x66\x78", NULL };
/* пресеты, пресетыavfx, avfxпресеты */
static const char *const ru_avfxp[] = { "\xef\xf0\xe5\xf1\xe5\xf2\xfb", "\xef\xf0\xe5\xf1\xe5\xf2\xfb\x61\x76\x66\x78", "\x61\x76\x66\x78\xef\xf0\xe5\xf1\xe5\xf2\xfb", NULL };
/* звукиavfx, avfxзвуки, погодазвуки */
static const char *const ru_avfxs[] = { "\xe7\xe2\xf3\xea\xe8\x61\x76\x66\x78", "\x61\x76\x66\x78\xe7\xe2\xf3\xea\xe8", "\xef\xee\xe3\xee\xe4\xe0\xe7\xe2\xf3\xea\xe8", NULL };
/* сбросavfx, avfxсброс */
static const char *const ru_avfxr[] = { "\xf1\xe1\xf0\xee\xf1\x61\x76\x66\x78", "\x61\x76\x66\x78\xf1\xe1\xf0\xee\xf1", NULL };
/* инфоavfx, avfxинфо, диагностикаavfx */
static const char *const ru_avfxi[] = { "\xe8\xed\xf4\xee\x61\x76\x66\x78", "\x61\x76\x66\x78\xe8\xed\xf4\xee", "\xe4\xe8\xe0\xe3\xed\xee\xf1\xf2\xe8\xea\xe0\x61\x76\x66\x78", NULL };

/* The quick-command table. RU strings are UTF-8 (this source file
 * is UTF-8 — the cvar browser draw path expects UTF-8). The CP1251
 * matcher uses the separate `cp1251_aliases` arrays above. The
 * `en_aliases_csv` / `ru_aliases_csv` strings in the public face
 * are populated at init by build_alias_csvs() so authors don't
 * hand-maintain three parallel lists. */
#define G_SYSAUDIO  Q2PROX_QCMD_GROUP_SYSTEM_AUDIO
#define G_BROWSERS  Q2PROX_QCMD_GROUP_BROWSERS
#define G_CONTROLS  Q2PROX_QCMD_GROUP_CONTROLS
#define G_GAMEPLAY  Q2PROX_QCMD_GROUP_GAMEPLAY
#define G_VISUALS   Q2PROX_QCMD_GROUP_VISUALS
#define G_AVFX      Q2PROX_QCMD_GROUP_AVFX
#define G_DEMOS     Q2PROX_QCMD_GROUP_DEMOS
#define G_MOD_HUD   Q2PROX_QCMD_GROUP_MOD_HUD

#define A_MENU      Q2PROX_QCMD_ACTION_MENU_RETURN
#define A_OVERLAY   Q2PROX_QCMD_ACTION_OVERLAY_CLOSE
#define A_NOOP      Q2PROX_QCMD_ACTION_SELF_NOOP
#define A_COMMAND   Q2PROX_QCMD_ACTION_COMMAND

static const char *const en_esports[] = { "esports", NULL };
static const char *const ru_esports[] = { "\xea\xe8\xe1\xe5\xf0", "\xea\xe8\xe1\xe5\xf0\xf1\xef\xee\xf0\xf2", NULL };
static const char *const en_modhud[] = { "modhud", NULL };
static const char *const ru_modhud[] = { "\xf5\xf3\xe4\xec\xee\xe4\xe0", NULL };
static const char *const en_modsettings[] = { "modsettings", NULL };
static const char *const ru_modsettings[] = { "\xec\xee\xe4\xfb\xed\xe0\xf1\xf2\xf0\xee\xe9\xea\xe8", NULL };
static const char *const en_menuthemes[] = { "menuthemes", "orbital", NULL };
static const char *const ru_menuthemes[] = { "\xe0\xed\xe8\xec\xe0\xf6\xe8\xe8", "\xee\xf0\xe1\xe8\xf2\xfb", "\xf2\xe5\xec\xfb\xec\xe5\xed\xfe", "\xef\xee\xe3\xee\xe4\xe0", NULL };
static const char *const en_modconfigs[] = { "modconfigs", NULL };
static const char *const ru_modconfigs[] = { "\xea\xee\xed\xf4\xe8\xe3\xe8\xec\xee\xe4\xee\xe2", NULL };
static const char *const en_modellight[] = { "modellight", NULL };
static const char *const ru_modellight[] = { "\xf1\xe2\xe5\xf2\xec\xee\xe4\xe5\xeb\xe5\xe9", NULL };
static const char *const en_presets[] = { "presets", NULL };
static const char *const ru_presets[] = { "\xef\xf0\xe5\xf1\xe5\xf2\xfb", NULL };
static const char *const en_menutabs[] = { "menutabs", NULL };
static const char *const ru_menutabs[] = { "\xe7\xe0\xea\xeb\xe0\xe4\xea\xe8", "\xe8\xe7\xe1\xf0\xe0\xed\xed\xee\xe5", NULL };
static const char *const en_visualtools[] = { "visualtools", NULL };
static const char *const ru_visualtools[] = { "\xe8\xed\xf1\xf2\xf0\xf3\xec\xe5\xed\xf2\xfb", NULL };
static const char *const en_mymenu[] = { "mymenu", NULL };
static const char *const ru_mymenu[] = { "\xec\xee\xb8\xec\xe5\xed\xfe", "\xec\xee\xe5\xec\xe5\xed\xfe", NULL };
static const char *const en_menusettings[] = { "menusettings", NULL };
static const char *const ru_menusettings[] = { "\xed\xe0\xf1\xf2\xf0\xee\xe9\xea\xe8\xec\xe5\xed\xfe", NULL };
static const char *const en_colorthemes[] = { "colorthemes", NULL };
static const char *const ru_colorthemes[] = { "\xf6\xe2\xe5\xf2\xee\xe2\xfb\xe5\xf2\xe5\xec\xfb", NULL };
static const char *const en_loadouthud[] = { "loadouthud", NULL };
static const char *const ru_loadouthud[] = { "\xe0\xf0\xf1\xe5\xed\xe0\xeb", NULL };
static const char *const en_arenahud[] = { "arenahud", NULL };
static const char *const ru_arenahud[] = { "\xef\xe0\xed\xe5\xeb\xe8", NULL };
static const char *const en_routes[] = { "routes", NULL };
static const char *const ru_routes[] = { "\xec\xe0\xf0\xf8\xf0\xf3\xf2", NULL };
static const char *const en_itemsymbols[] = { "itemsymbols", NULL };
static const char *const ru_itemsymbols[] = { "\xe7\xed\xe0\xf7\xea\xe8", NULL };
static const char *const en_duelstats[] = { "duelstats", NULL };
static const char *const ru_duelstats[] = { "\xe8\xf2\xee\xe3\xe8\xe4\xf3\xfd\xeb\xe8", NULL };
static const char *const en_sightedit[] = { "sightedit", NULL };
static const char *const ru_sightedit[] = { "\xf0\xe5\xe4\xe0\xea\xf2\xee\xf0\xef\xf0\xe8\xf6\xe5\xeb\xe0", NULL };
static const char *const en_zoomsight[] = { "zoomsight", NULL };
static const char *const ru_zoomsight[] = { "\xe7\xf3\xec\xef\xf0\xe8\xf6\xe5\xeb", NULL };
static const char *const en_zoomblur[] = { "zoomblur", NULL };
static const char *const ru_zoomblur[] = { "\xe7\xf3\xec\xe1\xeb\xfe\xf0", NULL };
static const char *const en_clientupdates[] = { "clientupdates", NULL };
static const char *const ru_clientupdates[] = { "\xee\xe1\xed\xee\xe2\xeb\xe5\xed\xe8\xff", NULL };
static const char *const en_eyeadapt[] = { "eyeadapt", NULL };
static const char *const ru_eyeadapt[] = { "\xe0\xe4\xe0\xef\xf2\xe0\xf6\xe8\xff", NULL };
static const char *const en_shadowsao[] = { "shadowsao", NULL };
static const char *const ru_shadowsao[] = { "\xea\xee\xed\xf2\xe0\xea\xf2\xed\xfb\xe5\xf2\xe5\xed\xe8", NULL };
static const char *const en_worldstyle[] = { "worldstyle", NULL };
static const char *const ru_worldstyle[] = { "\xf3\xef\xf0\xee\xf9\xe5\xed\xe8\xe5", NULL };
static const char *const en_itemmotion[] = { "itemmotion", NULL };
static const char *const ru_itemmotion[] = { "\xef\xf0\xe5\xe4\xec\xe5\xf2\xfb", NULL };
static const char *const en_serverrate[] = { "serverrate", NULL };
static const char *const ru_serverrate[] = { "\xf7\xe0\xf1\xf2\xee\xf2\xe0", NULL };
static const char *const en_smoothing[] = { "smoothing", NULL };
static const char *const ru_smoothing[] = { "\xf1\xe3\xeb\xe0\xe6\xe8\xe2\xe0\xed\xe8\xe5", NULL };
static const char *const en_createserver[] = { "createserver", NULL };
static const char *const ru_createserver[] = { "\xf1\xee\xe7\xe4\xe0\xf2\xfc\xf1\xe5\xf0\xe2\xe5\xf0", NULL };
static const char *const en_duelbots[] = { "duelbots", NULL };
static const char *const ru_duelbots[] = { "\xe4\xf3\xfd\xeb\xfc\xe1\xee\xf2\xfb", NULL };
static const char *const en_contacts[] = { "contacts", NULL };
static const char *const ru_contacts[] = { "\xea\xee\xed\xf2\xe0\xea\xf2\xfb", NULL };
static const char *const en_contactpresets[] = { "contactpresets", NULL };
static const char *const ru_contactpresets[] = { "\xef\xf0\xe5\xf1\xe5\xf2\xfb\xea\xee\xed\xf2\xe0\xea\xf2\xee\xe2", NULL };
static const char *const en_particlecolors[] = { "particlecolors", NULL };
static const char *const ru_particlecolors[] = { "\xf6\xe2\xe5\xf2\xe0\xf7\xe0\xf1\xf2\xe8\xf6", NULL };
static const char *const en_lightpresets[] = { "lightpresets", NULL };
static const char *const ru_lightpresets[] = { "\xef\xf0\xe5\xf1\xe5\xf2\xfb\xf1\xe2\xe5\xf2\xe0", NULL };
static const char *const en_hdrshots[] = { "hdrshots", NULL };
static const char *const ru_hdrshots[] = { "\xf5\xe4\xf0\xf1\xed\xe8\xec\xea\xe8", NULL };
static const char *const en_soundbridge[] = { "soundbridge", NULL };
static const char *const ru_soundbridge[] = { "\xe7\xe2\xf3\xea\xee\xe2\xee\xe9\xec\xee\xf1\xf2", NULL };
static const char *const en_translator[] = { "translator", NULL };
static const char *const ru_translator[] = { "\xef\xe5\xf0\xe5\xe2\xee\xe4\xf7\xe8\xea", NULL };
static const char *const en_systemkeys[] = { "systemkeys", NULL };
static const char *const ru_systemkeys[] = { "\xf1\xe8\xf1\xf2\xe5\xec\xed\xfb\xe5\xea\xeb\xe0\xe2\xe8\xf8\xe8", NULL };
static const char *const en_menufonts[] = { "menufonts", NULL };
static const char *const ru_menufonts[] = { "\xf8\xf0\xe8\xf4\xf2\xfb\xec\xe5\xed\xfe", NULL };
static const char *const en_consolefonts[] = { "consolefonts", NULL };
static const char *const ru_consolefonts[] = { "\xf8\xf0\xe8\xf4\xf2\xfb\xea\xee\xed\xf1\xee\xeb\xe8", NULL };
static const char *const en_browserfonts[] = { "browserfonts", NULL };
static const char *const ru_browserfonts[] = { "\xf8\xf0\xe8\xf4\xf2\xfb\xe1\xf0\xe0\xf3\xe7\xe5\xf0\xee\xe2", NULL };
static const char *const en_hudfonts[] = { "hudfonts", NULL };
static const char *const ru_hudfonts[] = { "\xf8\xf0\xe8\xf4\xf2\xfb\xf5\xf3\xe4", NULL };
static const char *const en_faq[] = { "faq", NULL };
static const char *const ru_faq[] = { "\xf7\xe0\xe2\xee", NULL };

static quick_command_internal_t quick_commands[] = {
    { { "esports", G_MOD_HUD, A_MENU,
        "/esports", "/кибер",
        "Esports by mod", "Киберспортивная игра",
        "Open Esports by mod.", "Открывает раздел «Киберспортивная игра».",
        NULL, NULL, "pushmenu q2prox_esports", NULL },
      en_esports, ru_esports },
    { { "modhud", G_MOD_HUD, A_MENU,
        "/modhud", "/худмода",
        "Mod scoreboards and HUD", "Таблицы счёта и HUD модов",
        "Open Mod scoreboards and HUD.", "Открывает раздел «Таблицы счёта и HUD модов».",
        NULL, NULL, "pushmenu q2prox_modui", NULL },
      en_modhud, ru_modhud },
    { { "modsettings", G_MOD_HUD, A_MENU,
        "/modsettings", "/модынастройки",
        "Online mod settings", "Настройки сетевых модов",
        "Open Online mod settings.", "Открывает раздел «Настройки сетевых модов».",
        NULL, NULL, "pushmenu q2prox_mods", NULL },
      en_modsettings, ru_modsettings },
    { { "menuthemes", G_VISUALS, A_MENU,
        "/menuthemes", "/анимации",
        "Animated themes and orbital flights", "Анимационные темы и орбитальные облёты",
        "Open Animated themes and orbital flights.", "Открывает раздел «Анимационные темы и орбитальные облёты».",
        NULL, NULL, "pushmenu g_menu_weather", NULL },
      en_menuthemes, ru_menuthemes },
    { { "modconfigs", G_MOD_HUD, A_MENU,
        "/modconfigs", "/конфигимодов",
        "Mod configuration profiles", "Профили конфигурации модов",
        "Open Mod configuration profiles.", "Открывает раздел «Профили конфигурации модов».",
        NULL, NULL, "pushmenu q2prox_modcfg", NULL },
      en_modconfigs, ru_modconfigs },
    { { "modellight", G_VISUALS, A_MENU,
        "/modellight", "/светмоделей",
        "Lighting by model group", "Освещение групп моделей",
        "Open Lighting by model group.", "Открывает раздел «Освещение групп моделей».",
        NULL, NULL, "pushmenu q2prox_model_group_modulation", NULL },
      en_modellight, ru_modellight },
    { { "presets", G_VISUALS, A_MENU,
        "/presets", "/пресеты",
        "Game presets", "Игровые пресеты",
        "Open Game presets.", "Открывает раздел «Игровые пресеты».",
        NULL, NULL, "pushmenu q2prox_presets", NULL },
      en_presets, ru_presets },
    { { "menutabs", G_BROWSERS, A_MENU,
        "/menutabs", "/закладки",
        "Menu tabs and favorites", "Закладки и избранное меню",
        "Open Menu tabs and favorites.", "Открывает раздел «Закладки и избранное меню».",
        NULL, NULL, "pushmenu g_menu_book", NULL },
      en_menutabs, ru_menutabs },
    { { "visualtools", G_VISUALS, A_MENU,
        "/visualtools", "/инструменты",
        "Visual menu tools", "Визуальные инструменты меню",
        "Open Visual menu tools.", "Открывает раздел «Визуальные инструменты меню».",
        NULL, NULL, "pushmenu g_menu_visual_tools", NULL },
      en_visualtools, ru_visualtools },
    { { "mymenu", G_BROWSERS, A_MENU,
        "/mymenu", "/моёменю",
        "My menus", "Моё меню",
        "Open My menus.", "Открывает раздел «Моё меню».",
        NULL, NULL, "pushmenu q2prox_personal", NULL },
      en_mymenu, ru_mymenu },
    { { "menusettings", G_BROWSERS, A_MENU,
        "/menusettings", "/настройкименю",
        "Menu settings and search", "Настройки меню и поиска",
        "Open Menu settings and search.", "Открывает раздел «Настройки меню и поиска».",
        NULL, NULL, "pushmenu g_menu_settings", NULL },
      en_menusettings, ru_menusettings },
    { { "colorthemes", G_VISUALS, A_MENU,
        "/colorthemes", "/цветовыетемы",
        "Interface colour presets", "Цветовые пресеты интерфейса",
        "Open Interface colour presets.", "Открывает раздел «Цветовые пресеты интерфейса».",
        NULL, NULL, "pushmenu g_appearance_presets", NULL },
      en_colorthemes, ru_colorthemes },
    { { "loadouthud", G_VISUALS, A_MENU,
        "/loadouthud", "/арсенал",
        "Arena HUD", "HUD арены",
        "Health, armor, owned weapons and ammunition.", "Здоровье, броня, имеющееся оружие и боезапас.",
        NULL, NULL, "pushmenu q2prox_loadout", NULL },
      en_loadouthud, ru_loadouthud },
    { { "arenahud", G_VISUALS, A_MENU,
        "/arenahud", "/панели",
        "Movement and HUD", "Движение и HUD",
        "Speed graph, health, armor and HUD layouts.", "Скорость, здоровье, броня и компоновка панелей.",
        NULL, NULL, "pushmenu q2prox_arena_hud", NULL },
      en_arenahud, ru_arenahud },
    { { "routes", G_VISUALS, A_MENU,
        "/routes", "/маршрут",
        "Route practice", "Тренировка маршрутов",
        "Local start, checkpoints and finish.", "Старт, отсечки и финиш в локальной игре.",
        NULL, NULL, "pushmenu q2prox_routes", NULL },
      en_routes, ru_routes },
    { { "itemsymbols", G_VISUALS, A_MENU,
        "/itemsymbols", "/значки",
        "Pickup icons", "Значки предметов",
        "Set distance and per-group item symbols.", "Вид предметов по группам и дистанция смены.",
        NULL, NULL, "pushmenu q2prox_symbols", NULL },
      en_itemsymbols, ru_itemsymbols },
    { { "duelstats", G_VISUALS, A_MENU,
        "/duelstats", "/итогидуэли",
        "Duel comparison", "Сравнение в дуэли",
        "Enable the two-player summary in game statistics.", "Включить сравнение двух игроков в статистике матчей.",
        NULL, NULL, "pushmenu q2prox_game_statistics", NULL },
      en_duelstats, ru_duelstats },
    { { "sightedit", G_VISUALS, A_MENU,
        "/sightedit", "/редакторприцела",
        "Crosshair designer", "Редактор прицела",
        "Edit the regular crosshair and target response.", "Форма и реакция обычного прицела на цель.",
        NULL, NULL, "pushmenu g_crosshair_design", NULL },
      en_sightedit, ru_sightedit },
    { { "zoomsight", G_VISUALS, A_MENU,
        "/zoomsight", "/зумприцел",
        "Zoom crosshair", "Зум-прицел",
        "Zoom reticle size, shape and target response.", "Размер, форма и реакция зум-прицела на цель.",
        NULL, NULL, "pushmenu g_zoom_crosshair_design", NULL },
      en_zoomsight, ru_zoomsight },
    { { "zoomblur", G_VISUALS, A_MENU,
        "/zoomblur", "/зумблюр",
        "Peripheral zoom blur", "Размытие при зуме",
        "Set the clear radius and peripheral blur strength.", "Радиус чёткой области и сила размытия по краям.",
        NULL, NULL, "pushmenu g_zoom_crosshair_design", NULL },
      en_zoomblur, ru_zoomblur },
    { { "clientupdates", G_VISUALS, A_MENU,
        "/clientupdates", "/обновления",
        "Client updates", "Обновления клиента",
        "Open the update settings and release notes.", "Параметры обновления клиента и список изменений.",
        NULL, NULL, "pushmenu q2prox_client_updates", NULL },
      en_clientupdates, ru_clientupdates },
    { { "eyeadapt", G_VISUALS, A_MENU,
        "/eyeadapt", "/адаптация",
        "Eye adaptation", "Адаптация зрения",
        "Open HDR exposure and adaptation settings.", "Настройки экспозиции HDR и адаптации зрения.",
        NULL, NULL, "pushmenu q2prox_hdr", NULL },
      en_eyeadapt, ru_eyeadapt },
    { { "shadowsao", G_VISUALS, A_MENU,
        "/shadowsao", "/контактныетени",
        "Contact shadows", "Контактные тени",
        "Set the strength and radius of ambient occlusion.", "Интенсивность и радиус затемнения стыков.",
        NULL, NULL, "pushmenu q2prox_world_style", NULL },
      en_shadowsao, ru_shadowsao },
    { { "worldstyle", G_VISUALS, A_MENU,
        "/worldstyle", "/упрощение",
        "Visual simplification", "Визуальное упрощение",
        "Open Visual simplification.", "Открывает раздел «Визуальное упрощение».",
        NULL, NULL, "pushmenu q2prox_world_style", NULL },
      en_worldstyle, ru_worldstyle },
    { { "itemmotion", G_VISUALS, A_MENU,
        "/itemmotion", "/предметы",
        "Item animation", "Анимация предметов",
        "Open Item animation.", "Открывает раздел «Анимация предметов».",
        NULL, NULL, "pushmenu q2prox_item_jelly", NULL },
      en_itemmotion, ru_itemmotion },
    { { "serverrate", G_GAMEPLAY, A_MENU,
        "/serverrate", "/частота",
        "Server update rate", "Серверная частота",
        "Open Server update rate.", "Открывает раздел «Серверная частота».",
        NULL, NULL, "pushmenu q2prox_server_rate", NULL },
      en_serverrate, ru_serverrate },
    { { "smoothing", G_GAMEPLAY, A_MENU,
        "/smoothing", "/сглаживание",
        "Remote player smoothing", "Сглаживание движения игроков",
        "Open Remote player smoothing.", "Открывает раздел «Сглаживание движения игроков».",
        NULL, NULL, "pushmenu q2prox_player_smoothing", NULL },
      en_smoothing, ru_smoothing },
    { { "createserver", G_GAMEPLAY, A_MENU,
        "/createserver", "/создатьсервер",
        "Create a local server", "Создание локального сервера",
        "Open Create a local server.", "Открывает раздел «Создание локального сервера».",
        NULL, NULL, "pushmenu startserver", NULL },
      en_createserver, ru_createserver },
    { { "duelbots", G_GAMEPLAY, A_MENU,
        "/duelbots", "/дуэльботы",
        "OpenTDM-X duel bots", "Дуэльные боты OpenTDM-X",
        "Open OpenTDM-X duel bots.", "Открывает раздел «Дуэльные боты OpenTDM-X».",
        NULL, NULL, "otx_menu", NULL },
      en_duelbots, ru_duelbots },
    { { "contacts", G_AVFX, A_MENU,
        "/contacts", "/контакты",
        "AVFX contact effects", "Контактные эффекты AVFX",
        "Open AVFX contact effects.", "Открывает раздел «Контактные эффекты AVFX».",
        NULL, NULL, "pushmenu q2prox_avfx_contact_settings", NULL },
      en_contacts, ru_contacts },
    { { "contactpresets", G_AVFX, A_MENU,
        "/contactpresets", "/пресетыконтактов",
        "AVFX contact presets", "Пресеты контактных эффектов AVFX",
        "Open AVFX contact presets.", "Открывает раздел «Пресеты контактных эффектов AVFX».",
        NULL, NULL, "pushmenu q2prox_avfx_contact_presets", NULL },
      en_contactpresets, ru_contactpresets },
    { { "particlecolors", G_VISUALS, A_MENU,
        "/particlecolors", "/цветачастиц",
        "Particle colours", "Цвета частиц",
        "Open Particle colours.", "Открывает раздел «Цвета частиц».",
        NULL, NULL, "pushmenu q2prox_particle_colors", NULL },
      en_particlecolors, ru_particlecolors },
    { { "lightpresets", G_VISUALS, A_MENU,
        "/lightpresets", "/пресетысвета",
        "Lighting presets", "Пресеты освещения",
        "Open Lighting presets.", "Открывает раздел «Пресеты освещения».",
        NULL, NULL, "pushmenu q2prox_lighting_presets_hub", NULL },
      en_lightpresets, ru_lightpresets },
    { { "hdrshots", G_VISUALS, A_MENU,
        "/hdrshots", "/хдрснимки",
        "HDR screenshot formats", "Форматы снимков HDR",
        "Open HDR screenshot formats.", "Открывает раздел «Форматы снимков HDR».",
        NULL, NULL, "pushmenu q2prox_hdr_screenshots", NULL },
      en_hdrshots, ru_hdrshots },
    { { "soundbridge", G_SYSAUDIO, A_MENU,
        "/soundbridge", "/звуковоймост",
        "32-bit OpenAL bridge", "32-битный мост OpenAL",
        "Open 32-bit OpenAL bridge.", "Открывает раздел «32-битный мост OpenAL».",
        NULL, NULL, "pushmenu q2prox_sound_bridge", NULL },
      en_soundbridge, ru_soundbridge },
    { { "translator", G_BROWSERS, A_MENU,
        "/translator", "/переводчик",
        "Chat translation settings", "Настройки перевода чата",
        "Open Chat translation settings.", "Открывает раздел «Настройки перевода чата».",
        NULL, NULL, "pushmenu q2prox_console_translator", NULL },
      en_translator, ru_translator },
    { { "systemkeys", G_CONTROLS, A_MENU,
        "/systemkeys", "/системныеклавиши",
        "System key behavior", "Системные клавиши",
        "Open System key behavior.", "Открывает раздел «Системные клавиши».",
        NULL, NULL, "pushmenu g_system_keys", NULL },
      en_systemkeys, ru_systemkeys },
    { { "menufonts", G_BROWSERS, A_MENU,
        "/menufonts", "/шрифтыменю",
        "Menu fonts", "Шрифты меню",
        "Open Menu fonts.", "Открывает раздел «Шрифты меню».",
        NULL, NULL, "pushmenu g_menu_fonts", NULL },
      en_menufonts, ru_menufonts },
    { { "consolefonts", G_BROWSERS, A_MENU,
        "/consolefonts", "/шрифтыконсоли",
        "Console fonts", "Шрифты консоли",
        "Open Console fonts.", "Открывает раздел «Шрифты консоли».",
        NULL, NULL, "pushmenu g_console_fonts", NULL },
      en_consolefonts, ru_consolefonts },
    { { "browserfonts", G_BROWSERS, A_MENU,
        "/browserfonts", "/шрифтыбраузеров",
        "Browser fonts", "Шрифты браузеров",
        "Open Browser fonts.", "Открывает раздел «Шрифты браузеров».",
        NULL, NULL, "pushmenu g_browser_fonts", NULL },
      en_browserfonts, ru_browserfonts },
    { { "hudfonts", G_MOD_HUD, A_MENU,
        "/hudfonts", "/шрифтыхуд",
        "HUD fonts", "Шрифты HUD",
        "Open HUD fonts.", "Открывает раздел «Шрифты HUD».",
        NULL, NULL, "pushmenu g_hud_fonts", NULL },
      en_hudfonts, ru_hudfonts },
    { { "faq", G_BROWSERS, A_COMMAND,
        "/faq", "/чаво",
        "Frequently asked questions", "Часто задаваемые вопросы",
        "Open Frequently asked questions.", "Открывает раздел «Часто задаваемые вопросы».",
        NULL, NULL, "cvar_browser_open faq", NULL },
      en_faq, ru_faq },
    /* ===== System / Audio ===== */
    { { "video",       G_SYSAUDIO, A_MENU,
        "/video",      "/видео",
        "Video menu",  "Видео",
        "Open video / display settings.",
        "Открывает настройки видео.",
        NULL, NULL, "pushmenu q2prox_video", NULL },
      en_video, ru_video },
    { { "hdr",         G_SYSAUDIO, A_MENU,
        "/HDR",        "/хдр",
        "HDR settings", "Настройки HDR",
        "Open HDR rendering and HDR output settings.",
        "Открывает настройки HDR-рендера и HDR-вывода.",
        NULL, NULL, "pushmenu q2prox_hdr", NULL },
      en_hdr, ru_hdr },
    { { "sound",       G_SYSAUDIO, A_MENU,
        "/sound",      "/звук",
        "Sound menu",  "Звук",
        "Open sound / acoustics settings.",
        "Открывает настройки звука.",
        NULL, NULL, "pushmenu q2prox_sound", NULL },
      en_sound, ru_sound },
    { { "soundactive", G_SYSAUDIO, A_COMMAND,
        "/soundactive", "/активныйзвук",
        "Active sound channels", "Активные звуковые каналы",
        "Print currently reserved AVFX ambient channels, audible one-shot sounds, autosounds and the last submitted AVFX ambient loops. Useful for diagnosing stuck rain/wind/snow ambience.",
        "Печатает текущие зарезервированные AVFX-каналы эмбиента, слышимые one-shot звуки, autosound и последние отправленные AVFX ambient loops. Полезно для диагностики зависшего дождя, ветра или снежного эмбиента.",
        NULL, NULL, "soundactive", NULL },
      en_soundactive, ru_soundactive },
    { { "binaural",    G_SYSAUDIO, A_MENU,
        "/binaural",   "/бинаурал",
        "Binaural / 3D", "Бинаурал / 3D",
        "Headphone binaural 3D sound + HRTF tuning.",
        "Бинауральный 3D-звук в наушниках + HRTF.",
        NULL, NULL, "pushmenu q2prox_binaural", NULL },
      en_binaural, ru_binaural },
    { { "volumes",     G_SYSAUDIO, A_MENU,
        "/volumes",    "/громкость",
        "Sound volumes", "Громкость звуков",
        "Open sound volume controls: weapons, other sound categories, AVFX sounds.",
        "Открывает громкость звуков: оружие, прочие категории, AVFX-звуки.",
        NULL, NULL, "pushmenu q2prox_sound_vol", NULL },
      en_volumes, ru_volumes },
    { { "weaponvol",   G_SYSAUDIO, A_MENU,
        "/weaponvol",  "/громкостьоружия",
        "Weapon volumes", "Громкость оружия",
        "Open per-weapon volume sliders (blaster, shotgun, machinegun, etc.).",
        "Открывает слайдеры громкости по оружию.",
        NULL, NULL, "pushmenu q2prox_weaponvol", NULL },
      en_weaponvol, ru_weaponvol },
    { { "othervol",    G_SYSAUDIO, A_MENU,
        "/othervol",   "/прочиезвуки",
        "Other sound volumes", "Громкость прочих звуков",
        "Open non-weapon category volumes (player, voice, environment, demo player, ambient, etc.).",
        "Открывает прочие категории (игрок, голос, окружение, демо-плеер, фон и т.д.).",
        NULL, NULL, "pushmenu q2prox_othervol", NULL },
      en_othervol, ru_othervol },
    { { "avfxvol",     G_SYSAUDIO, A_MENU,
        "/avfxvol",    "/громкостьavfx",
        "AVFX sound volumes", "Громкость AVFX-звуков",
        "Open AVFX sound layer settings (rain, snow, wind, water, steam, thunder, meteor, surface steps).",
        "Открывает настройки слоёв AVFX-звуков.",
        NULL, NULL, "pushmenu q2prox_avfxvol", NULL },
      en_avfxvol, ru_avfxvol },
    { { "voice",       G_SYSAUDIO, A_MENU,
        "/voice",      "/голос",
        "Voice chat",  "Голос",
        "Open voice chat settings.",
        "Открывает настройки голосового чата.",
        NULL, NULL, "pushmenu q2prox_voice", NULL },
      en_voice, ru_voice },
    { { "mic",         G_SYSAUDIO, A_MENU,
        "/mic",        "/микрофон",
        "Microphone",  "Микрофон",
        "Pick voice chat microphone.",
        "Выбор микрофона для голосового чата.",
        NULL, NULL, "pushmenu q2prox_voice_mic_pick", NULL },
      en_mic, ru_mic },
    { { "onlinemusic", G_SYSAUDIO, A_COMMAND,
        "/onlinemusic", "/музыка",
        "Online music player", "Онлайн музыка",
        "Open the online music (PROMODJ) overlay player: search, play, queue.",
        "Открывает оверлей онлайн-музыки (PROMODJ): поиск, воспроизведение, очередь.",
        NULL, NULL, "music_online_open", NULL },
      en_onlinemusic, ru_onlinemusic },
    { { "onlinemusicmenu", G_SYSAUDIO, A_MENU,
        "/onlinemusicmenu", "/музыкаменю",
        "Online music settings", "Настройки онлайн-музыки",
        "Open the online music settings menu (provider, genres, queue, overlay).",
        "Открывает меню настроек онлайн-музыки (провайдер, жанры, очередь, оверлей).",
        NULL, NULL, "pushmenu q2prox_online_music", NULL },
      en_onlinemusicmenu, ru_onlinemusicmenu },
    { { "musiclucky",  G_SYSAUDIO, A_COMMAND,
        "/musiclucky", "/повезёт",
        "Online music: lucky", "Онлайн музыка: мне повезёт",
        "Pick and play a random online track by the current lucky scope.",
        "Подбирает и играет случайный онлайн-трек по текущей области «повезёт».",
        NULL, NULL, "music_online_lucky", NULL },
      en_musiclucky, ru_musiclucky },
    { { "oled",        G_SYSAUDIO, A_MENU,
        "/oled",       "/олед",
        "OLED protection", "OLED-защита",
        "Open OLED protection / idle dim settings.",
        "Открывает настройки OLED-защиты и затемнения при простое.",
        NULL, NULL, "pushmenu q2prox_oled", NULL },
      en_oled, ru_oled },
    { { "config",      G_SYSAUDIO, A_MENU,
        "/config",     "/конфиг",
        "Config",      "Конфиг",
        "Open Q2PRO-X config / save / reset menu.",
        "Открывает конфиг / сохранение / сброс.",
        NULL, NULL, "pushmenu g_config", NULL },
      en_config, ru_config },
    { { "network",     G_SYSAUDIO, A_MENU,
        "/network",    "/сеть",
        "Network",     "Сеть",
        "Open advanced network settings.",
        "Открывает расширенные сетевые настройки.",
        NULL, NULL, "pushmenu q2prox_advanced_network", NULL },
      en_network, ru_network },

    /* ===== Browsers / Tools ===== */
    { { "servers",     G_BROWSERS, A_OVERLAY,
        "/servers",    "/серверы",
        "Server browser", "Браузер серверов",
        "Open the modern server browser.",
        "Открывает браузер серверов.",
        NULL, NULL, "serverbrowser_open", NULL },
      en_servers, ru_servers },
    { { "demos",       G_BROWSERS, A_OVERLAY,
        "/demos",      "/демки",
        "Demo browser", "Браузер демок",
        "Open the modern demo browser.",
        "Открывает браузер демок.",
        NULL, NULL, "demo_browser_open", NULL },
      en_demos, ru_demos },
    { { "cvars",       G_BROWSERS, A_NOOP,
        "/cvars",      "/квары",
        "Cvar browser", "Справочник переменных",
        "Toggle the cvar reference browser.",
        "Переключает справочник переменных.",
        NULL, NULL, "cvar_browser_toggle", "" },
      en_cvars, ru_cvars },
    { { "serverbrowser_settings", G_BROWSERS, A_MENU,
        "/serverbrowser", "/браузерсерверов",
        "Server browser settings", "Настройки браузера серверов",
        "Settings page for the server browser overlay.",
        "Страница настроек оверлея браузера серверов.",
        NULL, NULL, "pushmenu q2prox_serverbrowser", NULL },
      en_sb_set, ru_sb_set },
    { { "demobrowser_settings", G_BROWSERS, A_MENU,
        "/demobrowser", "/браузердемок",
        "Demo browser settings", "Настройки браузера демок",
        "Settings page for the demo browser overlay.",
        "Страница настроек оверлея браузера демок.",
        NULL, NULL, "pushmenu q2prox_demobrowser", NULL },
      en_db_set, ru_db_set },
    { { "game_statistics", G_DEMOS, A_OVERLAY,
        "/gamestats", "/статистикаигры",
        "Game statistics", "Статистика игры",
        "Open the Game Statistics overlay built from the demo library.",
        "Открыть оверлей статистики игры по библиотеке демок.",
        NULL, NULL, "game_stats_toggle", NULL },
      en_gs_set, ru_gs_set },
    { { "cvarbrowser_settings", G_BROWSERS, A_MENU,
        "/cvarbrowser", "/справочник",
        "Cvar browser settings", "Настройки справочника",
        "Settings page for the cvar reference overlay.",
        "Страница настроек оверлея справочника переменных.",
        NULL, NULL, "pushmenu q2prox_cvarbrowser", NULL },
      en_cb_set, ru_cb_set },

    /* ===== Controls ===== */
    { { "controls",    G_CONTROLS, A_MENU,
        "/controls",   "/управление",
        "Controls",    "Управление",
        "Open general controls / input settings.",
        "Открывает настройки управления.",
        NULL, NULL, "pushmenu g_controls", NULL },
      en_controls, ru_controls },
    { { "input",       G_CONTROLS, A_MENU,
        "/input",      "/ввод",
        "Input",       "Ввод",
        "Open input settings page.",
        "Открывает страницу ввода.",
        NULL, NULL, "pushmenu g_input", NULL },
      en_input, ru_input },
    { { "keys",        G_CONTROLS, A_MENU,
        "/keys",       "/клавиши",
        "Key bindings","Клавиши",
        "Open key-binding settings.",
        "Открывает настройки клавиш.",
        NULL, NULL, "pushmenu g_keys", NULL },
      en_keys, ru_keys },
    { { "weaponbinds", G_CONTROLS, A_MENU,
        "/weaponbinds","/биндыоружия",
        "Weapon binds","Бинды оружия",
        "Open weapon-bind settings.",
        "Открывает настройки биндов оружия.",
        NULL, NULL, "pushmenu g_weapons", NULL },
      en_weaponbinds, ru_wbinds },
    { { "weaponview",  G_CONTROLS, A_MENU,
        "/weaponview", "/видоружия",
        "Weapon view", "Вид оружия",
        "Open weapon-view (model) settings.",
        "Открывает настройки вида/модели оружия.",
        NULL, NULL, "pushmenu g_weapon_view", NULL },
      en_weaponview, ru_wview },
    { { "mouse",       G_CONTROLS, A_MENU,
        "/mouse",      "/мышь",
        "Mouse / zoom","Мышь / зум",
        "Open mouse and zoom settings.",
        "Открывает настройки мыши и зума.",
        NULL, NULL, "pushmenu q2prox_mouse", NULL },
      en_mouse, ru_mouse },
    { { "crosshair",   G_CONTROLS, A_MENU,
        "/crosshair",  "/прицел",
        "Crosshair",   "Прицел",
        "Open crosshair settings.",
        "Открывает настройки прицела.",
        NULL, NULL, "pushmenu g_interface_crosshair", NULL },
      en_xhair, ru_xhair },

    /* ===== Gameplay / Prediction ===== */
    { { "laghax",      G_GAMEPLAY, A_MENU,
        "/laghax",     "/лагхакс",
        "Laghax",      "Лагхакс",
        "Adaptive prediction-error smoothing tuning.",
        "Адаптивное сглаживание ошибки предикта.",
        NULL, NULL, "pushmenu q2prox_laghax", NULL },
      en_laghax, ru_laghax },
    { { "predict",     G_GAMEPLAY, A_MENU,
        "/predict",    "/предикт",
        "Weapon predicts", "Предикт оружия",
        "Ghost weapon prediction toggles + debug.",
        "Предсказание оружия (ghost) и его отладка.",
        NULL, NULL, "pushmenu q2prox_predict", NULL },
      en_predict, ru_predict },
    { { "weaponfx",    G_GAMEPLAY, A_MENU,
        "/weaponfx",   "/частиоружия",
        "Weapon effects", "Эффекты оружия",
        "Rocket and rail trails, flash, projectile and impact visibility.",
        "Следы ракеты и рейла, видимость вспышек, снарядов и попаданий.",
        NULL, NULL, "pushmenu q2prox_weaponfx", NULL },
      en_weaponfx, ru_wfx },
    { { "movement",    G_GAMEPLAY, A_MENU,
        "/movement",   "/движение",
        "Movement",    "Движение",
        "FPS-independent movement and player predict.",
        "Движение и предикт игрока.",
        NULL, NULL, "pushmenu q2prox_movement", NULL },
      en_movement, ru_move },
    { { "movementbasics", G_GAMEPLAY, A_MENU,
        "/movementbasics", "/физика",
        "Movement basics", "Физика движения",
        "Q2PRO movement-basics page (fixedmove etc.).",
        "Базовая физика движения (fixedmove и т.п.).",
        NULL, NULL, "pushmenu g_movement_basics", NULL },
      en_movbasic, ru_movbasic },

    { { "sp_experiments", G_GAMEPLAY, A_MENU,
        "/experiments", "/эксперименты",
        "SP experiments", "Эксперименты",
        "Open the single-player experiments menu.",
        "Открывает меню одиночных экспериментов.",
        NULL, NULL, "pushmenu q2prox_sp_experiments", NULL },
      en_spexp, ru_spexp },
    { { "sp_training", G_GAMEPLAY, A_MENU,
        "/training", "/тренировка",
        "Training", "Тренировка",
        "Open the training menu.",
        "Открывает меню тренировки.",
        NULL, NULL, "pushmenu q2prox_sp_training_root", NULL },
      en_sptr, ru_sptr },
    { { "sp_dm_training", G_GAMEPLAY, A_MENU,
        "/dmtraining", "/дмтренировка",
        "DM training", "DM-тренировка",
        "Open the deathmatch training menu.",
        "Открывает меню тренировки в DM.",
        NULL, NULL, "pushmenu q2prox_sp_dm_training", NULL },
      en_spdmtr, ru_spdmtr },
    { { "sp_mutator", G_GAMEPLAY, A_MENU,
        "/mutator", "/мутатор",
        "Mutator", "Мутатор",
        "Open the single-player mutator menu.",
        "Открывает меню мутатора.",
        NULL, NULL, "pushmenu q2prox_sp_mutator", NULL },
      en_spmut, ru_spmut },
    { { "sp_geo_deform", G_GAMEPLAY, A_MENU,
        "/geometry", "/геометрия",
        "Geometry deform", "Деформация геометрии",
        "Open the geometry deformation menu.",
        "Открывает меню деформации геометрии.",
        NULL, NULL, "pushmenu q2prox_sp_geo_deform", NULL },
      en_spgeo, ru_spgeo },
    { { "sp_monster_variants", G_GAMEPLAY, A_MENU,
        "/monstervariants", "/монстрывнешность",
        "Monster variants", "Внешность монстров",
        "Open the monster appearance variants menu.",
        "Открывает меню вариантов внешности монстров.",
        NULL, NULL, "pushmenu q2prox_sp_monster_variants", NULL },
      en_spmv, ru_spmv },
    { { "sp_liquid_swap", G_GAMEPLAY, A_MENU,
        "/liquidswap", "/подменажидкостей",
        "Liquid swap", "Подмена жидкостей",
        "Open the liquid swap menu.",
        "Открывает меню подмены жидкостей.",
        NULL, NULL, "pushmenu q2prox_sp_liquid_swap", NULL },
      en_splq, ru_splq },
    /* ===== Visuals / Highlights ===== */
    { { "tessellation", G_VISUALS, A_MENU,
        "/tessellation", "/тесселяция",
        "Tessellation", "Тесселяция",
        "Open the WGL BSP hardware tessellation settings.",
        "Открывает настройки аппаратной тесселяции BSP (WGL).",
        NULL, NULL, "pushmenu q2prox_bsp_tessellation", NULL },
      en_tessellation, ru_tessellation },
    { { "visibility",  G_VISUALS, A_MENU,
        "/visibility", "/подсветка",
        "Visibility",  "Подсветка / видимость",
        "Item and player highlights with colors.",
        "Подсветка предметов и игроков с цветами.",
        NULL, NULL, "pushmenu q2prox_vis", NULL },
      en_visibility, ru_vis },
    { { "itemtoggles", G_VISUALS, A_MENU,
        "/itemtoggles","/предметы",
        "Item toggles","Тогглы предметов",
        "Per-item highlight on/off toggles.",
        "Тогглы подсветки по типам предметов.",
        NULL, NULL, "pushmenu q2prox_vis_toggles", NULL },
      en_itemtog, ru_items },
    { { "itemcolors",  G_VISUALS, A_MENU,
        "/itemcolors", "/цветапредметов",
        "Item colors", "Цвета предметов",
        "Per-item highlight colors.",
        "Цвета подсветки предметов.",
        NULL, NULL, "pushmenu q2prox_vis_colors", NULL },
      en_itemcol, ru_itemcol },
    { { "weapontoggles", G_VISUALS, A_MENU,
        "/weapontoggles", "/подсветкаоружия",
        "Weapon toggles", "Тогглы оружия",
        "Per-weapon highlight on/off toggles.",
        "Тогглы подсветки по типам оружия.",
        NULL, NULL, "pushmenu q2prox_vis_weapon_toggles", NULL },
      en_weaptog, ru_wtog },
    { { "weaponcolors", G_VISUALS, A_MENU,
        "/weaponcolors", "/цветаоружия",
        "Weapon colors", "Цвета оружия",
        "Per-weapon highlight colors.",
        "Цвета подсветки оружия.",
        NULL, NULL, "pushmenu q2prox_vis_weapon_colors", NULL },
      en_weapcol, ru_wcol },
    { { "playermodelcolors", G_VISUALS, A_MENU,
        "/playermodelcolors", "/цветамоделей",
        "Player model colors", "Цвета моделей игроков",
        "Per-model color overrides for player visibility.",
        "Цветовые переопределения моделей игроков.",
        NULL, NULL, "pushmenu q2prox_vis_player_model_colors", NULL },
      en_pmcolors, ru_pmcol },
    { { "vfx",         G_VISUALS, A_MENU,
        "/vfx",        "/эффекты",
        "Visual FX",   "Эффекты",
        "Bloom / fog / sharpen / colour grading.",
        "Блум / туман / резкость / цветокоррекция.",
        NULL, NULL, "pushmenu q2prox_vfx", NULL },
      en_vfx, ru_vfx },
    { { "particles",   G_VISUALS, A_MENU,
        "/particles",  "/частицы",
        "Particles",   "Частицы",
        "Particle effects settings.",
        "Настройки частиц.",
        NULL, NULL, "pushmenu g_particles", NULL },
      en_particles, ru_particles },
    { { "railtrail",   G_VISUALS, A_MENU,
        "/railtrail",  "/рейлтрейл",
        "Rail trail",  "След рейла",
        "Beam style, duration, colours and animated rail effects.",
        "Вид луча, длительность, цвета и анимированные эффекты рейла.",
        NULL, NULL, "pushmenu g_railtrail", NULL },
      en_railtrail, ru_railtrail },
    { { "skins",       G_VISUALS, A_MENU,
        "/skins",      "/скины",
        "Skins",       "Скины",
        "Player/enemy skin overrides.",
        "Скины игроков и противников.",
        NULL, NULL, "pushmenu g_skins", NULL },
      en_skins, ru_skins },
    { { "downloads",   G_VISUALS, A_MENU,
        "/downloads",  "/загрузки",
        "Downloads",   "Загрузки",
        "Auto-download / paks settings.",
        "Настройки авто-загрузок и pak-файлов.",
        NULL, NULL, "pushmenu g_downloads", NULL },
      en_downloads, ru_downloads },

    /* Q2PRO-X 1.4 2026-06-05 — persistent shader binary cache diagnostics
     * (Codex review item #2).  Same console commands as the menu actions /
     * cvar-browser entries; surfaced here for TAB quick-command discovery. */
    { { "shadercacheinfo", G_VISUALS, A_COMMAND,
        "/shadercacheinfo", "/кешшейдеров",
        "Shader cache info", "Инфо о кеше шейдеров",
        "Print persistent shader binary cache status: supported, formats, enabled, hits, misses, loaded_from_binary, compiled_from_source, saved, last_error. Diagnostic only.",
        "Печатает статус постоянного бинарного кеша шейдеров: поддержка, форматы, вкл, попадания, промахи, загружено из бинарника, скомпилировано из исходника, сохранено, последняя ошибка. Только диагностика.",
        NULL, NULL, "shader_cache_info", NULL },
      en_shadercacheinfo, ru_shadercacheinfo },
    { { "shadercacheclear", G_VISUALS, A_COMMAND,
        "/shadercacheclear", "/очиститькешшейдеров",
        "Clear shader cache", "Очистить кеш шейдеров",
        "Delete cached shader binary FILES under baseq2/q2pro-x/shcache. GL programs already loaded this renderer session stay active; the cache refills from source after a renderer/game restart or when a program is created again.",
        "Удаляет ФАЙЛЫ бинарников шейдеров в baseq2/q2pro-x/shcache. Уже загруженные в этой сессии GL-программы остаются активными; кеш заполнится из исходника после перезапуска рендера/игры или когда программа создаётся заново.",
        NULL, NULL, "shader_cache_clear", NULL },
      en_shadercacheclear, ru_shadercacheclear },

    /* ===== AVFX / Weather ===== */
    { { "avfx",        G_AVFX, A_MENU,
        "/avfx",       "/avfx",
        "AVFX",        "AVFX",
        "Open the main Advanced Visual Effects menu.",
        "Открывает главное меню продвинутых визуальных эффектов.",
        NULL, NULL, "pushmenu q2prox_avfx", NULL },
      en_avfx, ru_avfx },
    { { "avfx_presets", G_AVFX, A_MENU,
        "/avfxp",      "/пресеты",
        "AVFX presets", "Пресеты AVFX",
        "Open AVFX preset packs for rain, storm and snow quality modes.",
        "Открывает пресеты AVFX для дождя, грозы и снега по уровням качества.",
        NULL, NULL, "pushmenu q2prox_avfx_presets", NULL },
      en_avfxp, ru_avfxp },
    { { "avfx_rain",   G_AVFX, A_MENU,
        "/rain",       "/дождь",
        "Rain",        "Настройки дождя",
        "Open rain settings: close raindrops, rain ripples on water, hard-surface splashes, rain-on-eyes wet lens.",
        "Открывает настройки дождя: близкие капли, круги от дождя на воде, брызги на твёрдых поверхностях, мокрая линза.",
        NULL, NULL, "pushmenu q2prox_avfx_rain", NULL },
      en_rain, ru_rain },
    { { "avfx_water",  G_AVFX, A_MENU,
        "/water",      "/вода",
        "Water",       "Настройки воды",
        "Open water surface settings: enhanced water, quality, color, ripples, foam, celestial response.",
        "Открывает настройки воды: улучшенная вода, качество, цвет, рябь, пена, реакция на солнце/луну.",
        NULL, NULL, "pushmenu q2prox_avfx_water", NULL },
      en_water, ru_water },
    { { "avfx_puddles", G_AVFX, A_MENU,
        "/puddles",    "/лужи",
        "Puddles",     "Настройки луж",
        "Open puddle settings: life cycle, rings, runoff, dust, water contact, step splashes, specular.",
        "Открывает настройки луж: жизненный цикл, кольца, стекание, грязь, контакт с водой, брызги от шагов, блики.",
        NULL, NULL, "pushmenu q2prox_avfx_puddles", NULL },
      en_puddles, ru_puddles },
    { { "avfx_snow",   G_AVFX, A_MENU,
        "/snow",       "/снег",
        "Snow",        "Снег",
        "Open general snow settings.",
        "Открывает общие настройки снега.",
        NULL, NULL, "pushmenu q2prox_avfx_snow", NULL },
      en_snow, ru_snow },
    { { "avfx_snowflakes", G_AVFX, A_MENU,
        "/snowflakes", "/снежинки",
        "Snowflakes",  "Снежинки",
        "Open snowflake density, 3D flakes, shape, size and tumble settings.",
        "Открывает плотность, 3D-снежинки, форму, размер и вращение снежинок.",
        NULL, NULL, "pushmenu q2prox_avfx_snowflakes", NULL },
      en_snowflakes, ru_snowflakes },
    { { "avfx_snowcover", G_AVFX, A_MENU,
        "/snowcover",  "/покров",
        "Snow cover",  "Снежный покров",
        "Open accumulation, snowdrift, footprint and soft-edge settings.",
        "Открывает накопление, сугробы, следы и мягкие края снежного покрова.",
        NULL, NULL, "pushmenu q2prox_avfx_snow_cover", NULL },
      en_snowcover, ru_snowcover },
    { { "avfx_sky",    G_AVFX, A_MENU,
        "/sky",        "/небо",
        "Sky & clouds", "Небо и облака",
        "Open weather sky, cloud overlay and fog settings.",
        "Открывает погодное небо, облака и туман.",
        NULL, NULL, "pushmenu q2prox_avfx_storm_sky", NULL },
      en_sky, ru_sky },
    { { "avfx_storm",  G_AVFX, A_MENU,
        "/storm",      "/гроза",
        "Storm",       "Гроза",
        "Open thunderstorm, lightning, surface arcs, water reactions, monster wraps, and lightning damage settings.",
        "Открывает настройки грозы, молний, поверхностных разрядов, реакций воды, разрядов на монстрах и урона молнии.",
        NULL, NULL, "pushmenu q2prox_avfx_storm_settings", NULL },
      en_storm, ru_storm },
    { { "avfx_sounds", G_AVFX, A_MENU,
        "/avfxs",      "/звукиavfx",
        "AVFX sounds", "Звуки AVFX",
        "Open AVFX sound volume layers: ambience, rain, snow, water, steam, thunder, meteor and surface-step sounds.",
        "Открывает громкость AVFX-звуков: эмбиент, дождь, снег, вода, пар, гром, метеоры и шаги по поверхностям.",
        NULL, NULL, "pushmenu q2prox_avfxvol", NULL },
      en_avfxs, ru_avfxs },
    { { "avfx_steam",  G_AVFX, A_MENU,
        "/steam",      "/пар",
        "Steam / other effects", "Пар / прочие эффекты",
        "Open visual steam, ash ember lights and other AVFX effects.",
        "Открывает визуальный пар, свет углей пепла и прочие эффекты AVFX.",
        NULL, NULL, "pushmenu q2prox_avfx_other", NULL },
      en_steam, ru_steam },
    { { "avfx_reset",  G_AVFX, A_COMMAND,
        "/avfxr",      "/сбросavfx",
        "AVFX runtime reset", "Сброс AVFX runtime",
        "Clear already generated AVFX runtime state: puddles, snow fields, particles and transient marks.",
        "Очищает уже сформированное runtime-состояние AVFX: лужи, снег, частицы и временные следы.",
        NULL, NULL, "avfx_reset", NULL },
      en_avfxr, ru_avfxr },
    { { "avfx_info",   G_AVFX, A_COMMAND,
        "/avfxi",      "/инфоavfx",
        "AVFX diagnostics", "Диагностика AVFX",
        "Print current AVFX state, renderer gates and diagnostic counters to the console.",
        "Печатает в консоль текущее состояние AVFX, гейты рендера и диагностические счётчики.",
        NULL, NULL, "cl_avfx_info", NULL },
      en_avfxi, ru_avfxi },

    { { "avfx_presets_basic", G_AVFX, A_MENU,
        "/basicpresets", "/базовыепресеты",
        "Basic presets", "Базовые пресеты",
        "Open the basic AVFX preset folder.",
        "Открывает папку базовых пресетов AVFX.",
        NULL, NULL, "pushmenu q2prox_avfx_presets_basic", NULL },
      en_pre_basic, ru_pre_basic },
    { { "avfx_presets_space", G_AVFX, A_MENU,
        "/spacepresets", "/космос",
        "Space presets", "Космические пресеты",
        "Open the space-themed AVFX preset folder.",
        "Открывает папку космических пресетов AVFX.",
        NULL, NULL, "pushmenu q2prox_avfx_presets_space", NULL },
      en_pre_space, ru_pre_space },
    { { "avfx_presets_misc", G_AVFX, A_MENU,
        "/miscpresets", "/разныепресеты",
        "Misc presets", "Разные пресеты",
        "Open the miscellaneous AVFX preset folder.",
        "Открывает папку разных пресетов AVFX.",
        NULL, NULL, "pushmenu q2prox_avfx_presets_misc", NULL },
      en_pre_misc, ru_pre_misc },
    { { "avfx_presets_music", G_AVFX, A_MENU,
        "/musicpresets", "/музыкальные",
        "Music presets", "Музыкальные пресеты",
        "Open the music-themed AVFX preset folder.",
        "Открывает папку музыкальных пресетов AVFX.",
        NULL, NULL, "pushmenu q2prox_avfx_presets_music", NULL },
      en_pre_music, ru_pre_music },
    { { "avfx_presets_extra", G_AVFX, A_MENU,
        "/extrapresets", "/экстра",
        "Extra presets", "Экстра-пресеты",
        "Open the extra AVFX preset folder.",
        "Открывает папку экстра-пресетов AVFX.",
        NULL, NULL, "pushmenu q2prox_avfx_presets_extra", NULL },
      en_pre_extra, ru_pre_extra },
    { { "avfx_presets_can_run", G_AVFX, A_MENU,
        "/canrunpresets", "/тестпк",
        "Can-run presets", "Потянет ли ПК",
        "Open presets tuned to test what your PC can run.",
        "Открывает пресеты для проверки, что потянет ПК.",
        NULL, NULL, "pushmenu q2prox_avfx_presets_can_run", NULL },
      en_pre_canrun, ru_pre_canrun },
    { { "avfx_presets_hdr", G_AVFX, A_MENU,
        "/hdrpresets", "/хдрпресеты",
        "HDR presets", "HDR-пресеты",
        "Open AVFX presets tuned for HDR rendering.",
        "Открывает AVFX-пресеты, настроенные под HDR-рендер.",
        NULL, NULL, "pushmenu q2prox_avfx_presets_hdr", NULL },
      en_pre_hdr, ru_pre_hdr },
    { { "avfx_presets_custom", G_AVFX, A_MENU,
        "/custompresets", "/пользовательские",
        "Custom presets", "Пользовательские пресеты",
        "Open your saved custom AVFX presets.",
        "Открывает сохранённые пользовательские пресеты AVFX.",
        NULL, NULL, "pushmenu q2prox_avfx_presets_custom", NULL },
      en_pre_custom, ru_pre_custom },
    { { "avfx_details", G_AVFX, A_MENU,
        "/avfxdetails", "/деталиavfx",
        "AVFX details", "Детальная настройка AVFX",
        "Open the detailed AVFX tuning menu.",
        "Открывает меню детальной настройки AVFX.",
        NULL, NULL, "pushmenu q2prox_avfx_details", NULL },
      en_details, ru_details },
    { { "avfx_enhanced", G_AVFX, A_MENU,
        "/avfxenhanced", "/расширенныеavfx",
        "Enhanced AVFX", "Расширенные AVFX",
        "Open enhanced AVFX effect settings.",
        "Открывает расширенные настройки эффектов AVFX.",
        NULL, NULL, "pushmenu q2prox_avfx_enhanced", NULL },
      en_enhanced, ru_enhanced },
    { { "avfx_ash_dust_mist", G_AVFX, A_MENU,
        "/ashdustmist", "/пепел",
        "Ash, dust, mist", "Пепел, пыль, дымка",
        "Open ash, dust and mist air-effect settings.",
        "Открывает настройки пепла, пыли и дымки.",
        NULL, NULL, "pushmenu q2prox_avfx_ash_dust_mist", NULL },
      en_ashdust, ru_ashdust },
    { { "avfx_weapon_impacts", G_AVFX, A_MENU,
        "/weaponimpacts", "/попаданияоружия",
        "Weapon impacts", "Попадания оружия",
        "Open weapon impact effect settings.",
        "Открывает настройки эффектов попаданий оружия.",
        NULL, NULL, "pushmenu q2prox_avfx_weapon_impacts", NULL },
      en_wimp, ru_wimp },
    { { "avfx_weapon_snow_impacts", G_AVFX, A_MENU,
        "/snowimpacts", "/попаданиявснег",
        "Weapon snow impacts", "Попадания в снег",
        "Open weapon-on-snow impact settings.",
        "Открывает настройки попаданий оружия в снег.",
        NULL, NULL, "pushmenu q2prox_avfx_weapon_snow_impacts", NULL },
      en_wsimp, ru_wsimp },
    { { "avfx_lightning", G_AVFX, A_MENU,
        "/lightning", "/молния",
        "Lightning", "Молния",
        "Open lightning and thunderstorm settings.",
        "Открывает настройки молнии и грозы.",
        NULL, NULL, "pushmenu q2prox_avfx_lightning_settings", NULL },
      en_lightning, ru_lightning },
    { { "avfx_lightning_discharges", G_AVFX, A_MENU,
        "/discharges", "/разряды",
        "Lightning discharges", "Разряды молнии",
        "Open surface arc and discharge settings.",
        "Открывает настройки поверхностных разрядов молнии.",
        NULL, NULL, "pushmenu q2prox_avfx_lightning_discharges", NULL },
      en_discharges, ru_discharges },
    { { "avfx_water_surface", G_AVFX, A_MENU,
        "/watersurface", "/поверхностьводы",
        "Water surface", "Поверхность воды",
        "Open realistic water surface settings.",
        "Открывает настройки поверхности воды.",
        NULL, NULL, "pushmenu q2prox_avfx_water_realistic_surface", NULL },
      en_wsurf, ru_wsurf },
    { { "avfx_water_realistic", G_AVFX, A_MENU,
        "/realwater", "/реалвода",
        "Realistic water", "Реалистичная вода",
        "Open realistic water reflection settings.",
        "Открывает настройки реалистичной воды.",
        NULL, NULL, "pushmenu q2prox_avfx_water_realistic_reflect", NULL },
      en_wreal, ru_wreal },
    { { "avfx_water_color", G_AVFX, A_MENU,
        "/watercolor", "/цветводы",
        "Water color & depth", "Цвет и глубина воды",
        "Open water color and depth settings.",
        "Открывает настройки цвета и глубины воды.",
        NULL, NULL, "pushmenu q2prox_avfx_water_color_depth", NULL },
      en_watcol, ru_watcol },
    { { "avfx_water_foam", G_AVFX, A_MENU,
        "/waterfoam", "/пенаводы",
        "Water foam & shore", "Пена и берег",
        "Open water foam and shoreline settings.",
        "Открывает настройки пены и берега воды.",
        NULL, NULL, "pushmenu q2prox_avfx_water_foam_shore", NULL },
      en_wfoam, ru_wfoam },
    { { "avfx_water_reflections", G_AVFX, A_MENU,
        "/waterreflections", "/отраженияводы",
        "Water reflections", "Отражения воды",
        "Open water reflection settings.",
        "Открывает настройки отражений воды.",
        NULL, NULL, "pushmenu q2prox_avfx_water_reflections", NULL },
      en_wref, ru_wref },
    { { "avfx_puddle_detail", G_AVFX, A_MENU,
        "/puddledetail", "/деталилуж",
        "Puddle detail", "Детали луж",
        "Open detailed puddle settings.",
        "Открывает детальные настройки луж.",
        NULL, NULL, "pushmenu q2prox_avfx_puddle_detail", NULL },
      en_pdet, ru_pdet },
    { { "avfx_puddle_reflections", G_AVFX, A_MENU,
        "/puddlereflections", "/отражениялуж",
        "Puddle reflections", "Отражения луж",
        "Open puddle reflection settings.",
        "Открывает настройки отражений луж.",
        NULL, NULL, "pushmenu q2prox_avfx_puddle_reflections", NULL },
      en_pref, ru_pref },
    { { "avfx_snowflakes_fractal", G_AVFX, A_MENU,
        "/fractalsnow", "/снежинкиформа",
        "Fractal snowflakes", "Форма снежинок",
        "Open fractal snowflake shape settings.",
        "Открывает настройки формы снежинок.",
        NULL, NULL, "pushmenu q2prox_avfx_snowflakes_fractal", NULL },
      en_sflk, ru_sflk },
    { { "avfx_snowcover_shape", G_AVFX, A_MENU,
        "/snowshape", "/краяснега",
        "Snow cover shape", "Края снега",
        "Open snow cover edge and shape settings.",
        "Открывает настройки краёв снежного покрова.",
        NULL, NULL, "pushmenu q2prox_avfx_snow_cover_shape", NULL },
      en_scvshp, ru_scvshp },
    { { "avfx_snowcover_volume", G_AVFX, A_MENU,
        "/snowvolume", "/сугробы",
        "Snowdrifts", "Сугробы",
        "Open snowdrift volume settings.",
        "Открывает настройки сугробов.",
        NULL, NULL, "pushmenu q2prox_avfx_snow_cover_volume", NULL },
      en_scvvol, ru_scvvol },
    { { "avfx_snowcover_lighting", G_AVFX, A_MENU,
        "/snowlight", "/светснега",
        "Snow lighting", "Свет снега",
        "Open snow cover lighting settings.",
        "Открывает настройки освещения снега.",
        NULL, NULL, "pushmenu q2prox_avfx_snow_cover_lighting", NULL },
      en_scvlit, ru_scvlit },
    { { "avfx_sun", G_AVFX, A_MENU,
        "/sun", "/солнце",
        "Sun", "Солнце",
        "Open sun disk, lighting and ray settings.",
        "Открывает настройки солнца, света и лучей.",
        NULL, NULL, "pushmenu q2prox_avfx_sun", NULL },
      en_sun, ru_sun },
    { { "avfx_sunbeams", G_AVFX, A_MENU,
        "/sunbeams", "/лучисолнца",
        "Sun beams", "Лучи солнца",
        "Open sun cloud-beam settings.",
        "Открывает настройки солнечных лучей.",
        NULL, NULL, "pushmenu q2prox_avfx_sun_cloud_beams", NULL },
      en_sunb, ru_sunb },
    { { "avfx_moon", G_AVFX, A_MENU,
        "/moon", "/луна",
        "Moon", "Луна",
        "Open moon disk and moonlight settings.",
        "Открывает настройки луны и лунного света.",
        NULL, NULL, "pushmenu q2prox_avfx_moon", NULL },
      en_moon, ru_moon },
    { { "avfx_stars", G_AVFX, A_MENU,
        "/stars", "/звёзды",
        "Stars", "Звёзды",
        "Open star field settings.",
        "Открывает настройки звёздного неба.",
        NULL, NULL, "pushmenu q2prox_avfx_stars", NULL },
      en_stars, ru_stars },
    { { "avfx_earth", G_AVFX, A_MENU,
        "/earth", "/земля",
        "Earth", "Земля",
        "Open the AVFX Earth body settings.",
        "Открывает настройки небесного тела Земля AVFX.",
        NULL, NULL, "pushmenu q2prox_avfx_earth", NULL },
      en_earth, ru_earth },
    { { "avfx_blackhole", G_AVFX, A_MENU,
        "/blackhole", "/чёрнаядыра",
        "Black hole", "Чёрная дыра",
        "Open the AVFX Black Hole settings.",
        "Открывает настройки чёрной дыры AVFX.",
        NULL, NULL, "pushmenu q2prox_avfx_blackhole", NULL },
      en_blackhole, ru_blackhole },
    { { "avfx_surface_materials", G_AVFX, A_MENU,
        "/surfacematerials", "/материалыповерхностей",
        "Surface materials", "Материалы поверхностей",
        "Open the AVFX Surface Materials settings.",
        "Открывает настройки материалов поверхностей AVFX.",
        NULL, NULL, "pushmenu q2prox_avfx_surface_materials", NULL },
      en_surfacematerials, ru_surfacematerials },
    { { "avfx_spaceships", G_AVFX, A_MENU,
        "/spaceships", "/корабли",
        "Spaceships", "Корабли",
        "Open the AVFX sky spaceship settings.",
        "Открывает настройки небесных кораблей AVFX.",
        NULL, NULL, "pushmenu q2prox_avfx_spaceships", NULL },
      en_spaceships, ru_spaceships },
    { { "avfx_grass", G_AVFX, A_MENU,
        "/grass", "/трава",
        "Grass", "Трава",
        "Open the AVFX surface objects (grass) settings.",
        "Открывает настройки объектов поверхностей (травы) AVFX.",
        NULL, NULL, "pushmenu q2prox_avfx_surface_objects", NULL },
      en_grass, ru_grass },
    { { "avfx_mirrors", G_AVFX, A_MENU,
        "/mirrors", "/зеркала",
        "Mirrors", "Зеркала",
        "Open the AVFX mirror surfaces settings.",
        "Открывает настройки зеркальных поверхностей AVFX.",
        NULL, NULL, "pushmenu q2prox_avfx_mirror_surfaces", NULL },
      en_mirrors, ru_mirrors },
    { { "avfx_stars_visibility", G_AVFX, A_MENU,
        "/starvisibility", "/видимостьзвезд",
        "Star visibility", "Видимость звёзд",
        "Open star visibility settings.",
        "Открывает настройки видимости звёзд.",
        NULL, NULL, "pushmenu q2prox_avfx_stars_visibility", NULL },
      en_starvis, ru_starvis },
    { { "avfx_stars_catalog", G_AVFX, A_MENU,
        "/starcatalog", "/каталогзвезд",
        "Star catalog", "Каталог звёзд",
        "Open the star catalog settings.",
        "Открывает настройки каталога звёзд.",
        NULL, NULL, "pushmenu q2prox_avfx_stars_catalog", NULL },
      en_starcat, ru_starcat },
    { { "avfx_stars_color", G_AVFX, A_MENU,
        "/starcolors", "/цветазвезд",
        "Star colors", "Цвета звёзд",
        "Open star color settings.",
        "Открывает настройки цветов звёзд.",
        NULL, NULL, "pushmenu q2prox_avfx_stars_color", NULL },
      en_starcol, ru_starcol },
    { { "avfx_stars_objects", G_AVFX, A_MENU,
        "/skyobjects", "/объектынеба",
        "Sky objects", "Объекты неба",
        "Open extra sky object settings.",
        "Открывает настройки объектов неба.",
        NULL, NULL, "pushmenu q2prox_avfx_stars_objects", NULL },
      en_skyobj, ru_skyobj },
    { { "avfx_milky_way", G_AVFX, A_MENU,
        "/milkyway", "/млечныйпуть",
        "Milky Way", "Млечный путь",
        "Open Milky Way settings.",
        "Открывает настройки Млечного пути.",
        NULL, NULL, "pushmenu q2prox_avfx_stars_milky_way", NULL },
      en_milky, ru_milky },
    { { "avfx_planets", G_AVFX, A_MENU,
        "/planets", "/планеты",
        "Planets", "Планеты",
        "Open planet settings.",
        "Открывает настройки планет.",
        NULL, NULL, "pushmenu q2prox_avfx_stars_planets", NULL },
      en_planets, ru_planets },
    { { "avfx_constellations", G_AVFX, A_MENU,
        "/constellations", "/созвездия",
        "Constellations", "Созвездия",
        "Open constellation settings.",
        "Открывает настройки созвездий.",
        NULL, NULL, "pushmenu q2prox_avfx_stars_constellations", NULL },
      en_constel, ru_constel },
    { { "avfx_meteors", G_AVFX, A_MENU,
        "/meteors", "/метеоры",
        "Meteors", "Метеоры",
        "Open meteor shower settings.",
        "Открывает настройки метеоров.",
        NULL, NULL, "pushmenu q2prox_avfx_meteors", NULL },
      en_meteors, ru_meteors },
    { { "avfx_comets", G_AVFX, A_MENU,
        "/comets", "/кометы",
        "Comets", "Кометы",
        "Open comet settings.",
        "Открывает настройки комет.",
        NULL, NULL, "pushmenu q2prox_avfx_comets", NULL },
      en_comets, ru_comets },
    { { "avfx_impact_meteors", G_AVFX, A_MENU,
        "/impactmeteors", "/падающиеметеоры",
        "Impact meteors", "Падающие метеоры",
        "Open falling/impact meteor settings.",
        "Открывает настройки падающих метеоров.",
        NULL, NULL, "pushmenu q2prox_avfx_meteor_impact", NULL },
      en_impmet, ru_impmet },
    { { "avfx_meteor_damage", G_AVFX, A_MENU,
        "/meteordamage", "/уронметеоров",
        "Meteor damage", "Урон метеоров",
        "Open meteor impact damage settings.",
        "Открывает настройки урона от метеоров.",
        NULL, NULL, "pushmenu q2prox_avfx_meteor_impact_damage", NULL },
      en_metdmg, ru_metdmg },
    { { "avfx_volfog", G_AVFX, A_MENU,
        "/volfog", "/туман",
        "Volumetric fog", "Объёмный туман",
        "Open volumetric fog settings.",
        "Открывает настройки объёмного тумана.",
        NULL, NULL, "pushmenu q2prox_avfx_volfog", NULL },
      en_volfog, ru_volfog },
    { { "avfx_volfog_shape", G_AVFX, A_MENU,
        "/fogshape", "/форматумана",
        "Fog shape", "Форма тумана",
        "Open fog shape settings.",
        "Открывает настройки формы тумана.",
        NULL, NULL, "pushmenu q2prox_avfx_volfog_shape", NULL },
      en_fogshp, ru_fogshp },
    { { "avfx_volfog_look", G_AVFX, A_MENU,
        "/foglook", "/видтумана",
        "Fog look", "Вид тумана",
        "Open fog appearance settings.",
        "Открывает настройки вида тумана.",
        NULL, NULL, "pushmenu q2prox_avfx_volfog_look", NULL },
      en_foglook, ru_foglook },
    { { "avfx_volfog_lighting", G_AVFX, A_MENU,
        "/foglighting", "/светтумана",
        "Fog lighting", "Свет тумана",
        "Open fog lighting settings.",
        "Открывает настройки освещения тумана.",
        NULL, NULL, "pushmenu q2prox_avfx_volfog_lighting", NULL },
      en_foglit, ru_foglit },
    { { "avfx_volclouds", G_AVFX, A_MENU,
        "/volclouds", "/облака",
        "Volumetric clouds", "Объёмные облака",
        "Open volumetric cloud settings.",
        "Открывает настройки объёмных облаков.",
        NULL, NULL, "pushmenu q2prox_avfx_volclouds", NULL },
      en_volcl, ru_volcl },
    { { "avfx_volclouds_shape", G_AVFX, A_MENU,
        "/cloudshape", "/формаоблаков",
        "Cloud shape", "Форма облаков",
        "Open cloud shape settings.",
        "Открывает настройки формы облаков.",
        NULL, NULL, "pushmenu q2prox_avfx_volclouds_shape", NULL },
      en_clshp, ru_clshp },
    { { "avfx_volclouds_detail", G_AVFX, A_MENU,
        "/clouddetail", "/деталиоблаков",
        "Cloud detail", "Детали облаков",
        "Open cloud detail settings.",
        "Открывает настройки деталей облаков.",
        NULL, NULL, "pushmenu q2prox_avfx_volclouds_detail", NULL },
      en_cldet, ru_cldet },
    { { "avfx_volclouds_lighting", G_AVFX, A_MENU,
        "/cloudlighting", "/светоблаков",
        "Cloud lighting", "Свет облаков",
        "Open cloud lighting settings.",
        "Открывает настройки освещения облаков.",
        NULL, NULL, "pushmenu q2prox_avfx_volclouds_lighting", NULL },
      en_cllit, ru_cllit },
    { { "avfx_volclouds_layers", G_AVFX, A_MENU,
        "/cloudlayers", "/слоиоблаков",
        "Cloud layers", "Слои облаков",
        "Open cloud layer settings.",
        "Открывает настройки слоёв облаков.",
        NULL, NULL, "pushmenu q2prox_avfx_volclouds_layers", NULL },
      en_cllay, ru_cllay },
    { { "avfx_cloud_layer1", G_AVFX, A_MENU,
        "/cloudlayer1", "/слойоблаков1",
        "Cloud layer 1", "Слой облаков 1",
        "Open cloud layer 1 settings.",
        "Открывает настройки слоя облаков 1.",
        NULL, NULL, "pushmenu q2prox_avfx_volclouds_layer1", NULL },
      en_cllay1, ru_cllay1 },
    { { "avfx_cloud_layer2", G_AVFX, A_MENU,
        "/cloudlayer2", "/слойоблаков2",
        "Cloud layer 2", "Слой облаков 2",
        "Open cloud layer 2 settings.",
        "Открывает настройки слоя облаков 2.",
        NULL, NULL, "pushmenu q2prox_avfx_volclouds_layer2", NULL },
      en_cllay2, ru_cllay2 },
    { { "avfx_cloud_layer3", G_AVFX, A_MENU,
        "/cloudlayer3", "/слойоблаков3",
        "Cloud layer 3", "Слой облаков 3",
        "Open cloud layer 3 settings.",
        "Открывает настройки слоя облаков 3.",
        NULL, NULL, "pushmenu q2prox_avfx_volclouds_layer3", NULL },
      en_cllay3, ru_cllay3 },
    { { "avfx_flashlight", G_AVFX, A_MENU,
        "/flashlight", "/фонарик",
        "Flashlight", "Фонарик",
        "Open flashlight settings.",
        "Открывает настройки фонарика.",
        NULL, NULL, "pushmenu q2prox_avfx_flashlight", NULL },
      en_flash, ru_flash },
    { { "avfx_flashlight_shadows", G_AVFX, A_MENU,
        "/flashlightshadows", "/тенифонарика",
        "Flashlight shadows", "Тени фонарика",
        "Open flashlight shadow settings.",
        "Открывает настройки теней фонарика.",
        NULL, NULL, "pushmenu q2prox_avfx_flashlight_shadows", NULL },
      en_flashsh, ru_flashsh },
    { { "avfx_monster_contacts", G_AVFX, A_MENU,
        "/monstercontacts", "/контактымонстров",
        "Monster contacts", "Контакты монстров",
        "Open monster-environment contact settings.",
        "Открывает настройки контактов монстров со средой.",
        NULL, NULL, "pushmenu q2prox_avfx_monster_contacts", NULL },
      en_moncon, ru_moncon },
    /* ===== Demos ===== */
    { { "demoplayer",  G_DEMOS, A_MENU,
        "/demoplayer", "/плеердемо",
        "Demo player", "Плеер демо",
        "Modern demo player overlay settings.",
        "Настройки оверлея плеера демо.",
        NULL, NULL, "pushmenu q2prox_demoplayer", NULL },
      en_dplayer, ru_dplayer },
    { { "demoanalytics", G_DEMOS, A_MENU,
        "/demoanalytics", "/аналитикадемо",
        "Demo analytics", "Аналитика демо",
        "Demo analytics / heatmap settings.",
        "Аналитика демо / heatmap.",
        NULL, NULL, "pushmenu q2prox_demoanalytics", NULL },
      en_dana, ru_dana },
    { { "analyticscolors", G_DEMOS, A_MENU,
        "/analyticscolors", "/цветааналитики",
        "Analytics colors", "Цвета аналитики",
        "Demo analytics palette.",
        "Палитра аналитики демо.",
        NULL, NULL, "pushmenu q2prox_demoanalytics_colors", NULL },
      en_dana_col, ru_dana_col },
    { { "itemtimers",  G_DEMOS, A_MENU,
        "/itemtimers", "/таймеры",
        "Item timers", "Таймеры предметов",
        "Demo-only item respawn timers.",
        "Таймеры респауна предметов (только демо).",
        NULL, NULL, "pushmenu q2prox_demoitemtimers", NULL },
      en_ditt, ru_ditt },
    { { "liveitemtimers", G_GAMEPLAY, A_MENU,
        "/liveitemtimers", "/\xeb\xe0\xe9\xe2\xf2\xe0\xe9\xec\xe5\xf0\xfb",
        "Live item timers", "\xc6\xe8\xe2\xfb\xe5 \xf2\xe0\xe9\xec\xe5\xf0\xfb",
        "Live multiplayer item respawn timers.",
        "\xc6\xe8\xe2\xfb\xe5 \xf2\xe0\xe9\xec\xe5\xf0\xfb \xe2\xee\xe7\xf0\xee\xe6\xe4\xe5\xed\xe8\xff \xef\xf0\xe5\xe4\xec\xe5\xf2\xee\xe2 \xe2 \xec\xf3\xeb\xfc\xf2\xe8\xef\xeb\xe5\xe5\xf0\xe5.",
        NULL, NULL, "pushmenu q2prox_live_item_timers", NULL },
      en_lit, ru_lit },
    { { "itemtimercolors", G_DEMOS, A_MENU,
        "/itemtimercolors", "/цветатаймеров",
        "Item timer colors", "Цвета таймеров",
        "Per-item timer colour overrides.",
        "Цвета таймеров по типам предметов.",
        NULL, NULL, "pushmenu q2prox_demoitemtimers_colors", NULL },
      en_ditt_col, ru_ditt_col },

    /* ===== Interface / Mod / HUD ===== */
    { { "masters",     G_MOD_HUD, A_MENU,
        "/masters", "/мастеры",
        "Primary masters", "Основные мастеры",
        "Open the primary settings masters page.",
        "Открывает страницу основных мастеров настроек.",
        NULL, NULL, "pushmenu q2prox_primary_masters", NULL },
      en_masters, ru_masters },
    { { "interface",   G_MOD_HUD, A_MENU,
        "/interface",  "/интерфейс",
        "Interface / HUD", "Интерфейс / HUD",
        "Open interface / HUD settings.",
        "Открывает настройки интерфейса / HUD.",
        NULL, NULL, "pushmenu g_interface", NULL },
      en_iface, ru_iface },
    { { "layout",      G_MOD_HUD, A_MENU,
        "/layout",     "/размер",
        "Interface size", "Размер интерфейса",
        "HUD size / layout sub-page.",
        "Подстраница размера / лэйаута HUD.",
        NULL, NULL, "pushmenu g_interface_size", NULL },
      en_layout, ru_layout },
    { { "alpha",       G_MOD_HUD, A_MENU,
        "/alpha",      "/прозрачность",
        "Interface alpha", "Прозрачность интерфейса",
        "HUD alpha / transparency sub-page.",
        "Подстраница прозрачности HUD.",
        NULL, NULL, "pushmenu g_interface_alpha", NULL },
      en_alpha, ru_alpha },
    { { "modhelp",     G_MOD_HUD, A_MENU,
        "/modhelp",    "/оверлеймода",
        "Mod overlay", "Оверлей мода",
        "Mod help / overlay settings (OpenTDM, OpenFFA).",
        "Настройки оверлея мода (OpenTDM, OpenFFA).",
        NULL, NULL, "pushmenu q2prox_modhelp", NULL },
      en_modhelp, ru_modhelp },
    { { "teamhud",     G_MOD_HUD, A_MENU,
        "/teamhud",    "/командныйhud",
        "OpenTDM team HUD", "Командный HUD OpenTDM",
        "Passive same-team HUD for OpenTDM matches.",
        "Пассивный HUD союзников для OpenTDM.",
        NULL, NULL, "pushmenu q2prox_opentdm_teamhud", NULL },
      en_teamhud, ru_teamhud },
    { { "scripts",     G_MOD_HUD, A_MENU,
        "/scripts",    "/скрипты",
        "Scripts / binds", "Скрипты / бинды",
        "Q2PRO-X command-bind macros and scripts.",
        "Скрипты и macro-бинды Q2PRO-X.",
        NULL, NULL, "pushmenu q2prox_scripts", NULL },
      en_scripts, ru_scripts },
};

#define QUICK_COMMAND_COUNT  ((int)q_countof(quick_commands))

/* Case-fold a single byte to lower for both ASCII and CP1251 Cyrillic. */
static uint8_t qa_tolower(uint8_t b)
{
    if (b >= 'A' && b <= 'Z')
        return (uint8_t)(b + 32);
    /* CP1251: 0xC0..0xDF (А..Я) -> 0xE0..0xFF (а..я). */
    if (b >= 0xC0 && b <= 0xDF)
        return (uint8_t)(b + 32);
    /* Ё (0xA8) -> ё (0xB8). */
    if (b == 0xA8)
        return 0xB8;
    return b;
}

static bool qa_token_equals(const char *a, size_t alen, const char *b)
{
    size_t blen = strlen(b);
    if (alen != blen)
        return false;
    for (size_t i = 0; i < alen; i++)
        if (qa_tolower((uint8_t)a[i]) != qa_tolower((uint8_t)b[i]))
            return false;
    return true;
}

static void enqueue_quick_command(const quick_command_internal_t *qi)
{
    const char *cmd=qi->pub.console_action;
    Cbuf_AddText(&cmd_buffer,cmd);
    if (!strncmp(cmd,"pushmenu ",9) && !strpbrk(cmd+9," ;\r\n")) {
        Cbuf_AddText(&cmd_buffer," --path");
        const char *alias=qi->pub.en_primary;
        if (!strcmp(alias,"/arenahud")) Cbuf_AddText(&cmd_buffer," scr_motion_graph");
        else if (!strcmp(alias,"/loadouthud")) Cbuf_AddText(&cmd_buffer," scr_loadout");
        else if (!strcmp(alias,"/routes")) Cbuf_AddText(&cmd_buffer," cl_practice_route");
        else if (!strcmp(alias,"/itemsymbols")) Cbuf_AddText(&cmd_buffer," cl_item_symbols");
        else if (!strcmp(alias,"/worldstyle")) Cbuf_AddText(&cmd_buffer," gl_world_style_enable");
        else if (!strcmp(alias,"/shadowsao")) Cbuf_AddText(&cmd_buffer," gl_world_ssao");
        else if (!strcmp(alias,"/duelstats")) Cbuf_AddText(&cmd_buffer," cl_duel_summary");
        else if (!strcmp(alias,"/zoomblur")) Cbuf_AddText(&cmd_buffer," cl_zoom_blur");
        else if (!strcmp(alias,"/eyeadapt")) Cbuf_AddText(&cmd_buffer," gl_hdr_adaptation");
    }
    Cbuf_AddText(&cmd_buffer,"\n");
}

bool Q2PROX_QuickAlias_Try(const char *line)
{
    if (!line || !*line)
        return false;
    /* Strip a single leading slash/backslash — Con_Action passes us
     * the post-slash command body, but quick alias may be invoked
     * directly elsewhere with the slash intact. */
    if (line[0] == '/' || line[0] == '\\')
        line++;
    /* Skip leading whitespace. */
    while (*line == ' ' || *line == '\t')
        line++;
    if (!*line)
        return false;
    /* Find end of the first token. */
    const char *tok = line;
    const char *end = tok;
    while (*end && *end != ' ' && *end != '\t')
        end++;
    size_t toklen = end - tok;
    /* Reject if there is a non-whitespace remainder after the first
     * token: aliases never take arguments. */
    const char *rest = end;
    while (*rest == ' ' || *rest == '\t')
        rest++;
    if (*rest)
        return false;

    for (int i = 0; i < QUICK_COMMAND_COUNT; i++) {
        const quick_command_internal_t *qi = &quick_commands[i];
        if (qi->en_aliases) {
            for (int j = 0; qi->en_aliases[j]; j++)
                if (qa_token_equals(tok, toklen, qi->en_aliases[j])) {
                    enqueue_quick_command(qi);
                    return true;
                }
        }
        if (qi->cp1251_aliases) {
            for (int j = 0; qi->cp1251_aliases[j]; j++)
                if (qa_token_equals(tok, toklen, qi->cp1251_aliases[j])) {
                    enqueue_quick_command(qi);
                    return true;
                }
        }
    }
    return false;
}

/* ============================================================ */
/* Q2PRO-X 2026-05-02 — TAB completion source for quick aliases. */
/* ============================================================ */

/* Case-insensitive prefix match across ASCII + CP1251 Cyrillic.
 * Returns true when `partial` is a prefix of `name`, ignoring case
 * via qa_tolower (covers A-Z, А-Я, Ё). */
static bool qa_prefix_match(const char *partial, size_t plen,
                            const char *name)
{
    for (size_t i = 0; i < plen; i++) {
        uint8_t a = (uint8_t)partial[i];
        uint8_t b = (uint8_t)name[i];
        if (!b)
            return false;       /* name shorter than partial */
        if (qa_tolower(a) != qa_tolower(b))
            return false;
    }
    return true;
}

/* Quick aliases are appended after registered commands, cvars and ordinary
 * aliases.  Some useful quick-command spellings intentionally equal a real
 * command (for example shader_cache_clear), so suppress an exact match already
 * present in the shared completion result.  Use the same ASCII+CP1251 folding
 * as quick-command matching instead of Prompt_AddMatch's ASCII-only compare. */
static bool qa_completion_has_match(const genctx_t *ctx, const char *name)
{
    for (int i = 0; i < ctx->count; i++) {
        const char *match = ctx->matches[i];
        if (match && qa_token_equals(match, strlen(match), name))
            return true;
    }
    return false;
}

/* Public TAB completion generator.  Walks quick_commands[] and adds
 * each alias (English + CP1251 Russian) whose prefix matches
 * `ctx->partial` to `ctx->matches` directly.
 *
 * Bypass Prompt_AddMatch: it filters via Q_strncasecmp, which only
 * folds ASCII A..Z.  CP1251 uppercase Cyrillic (ВИД) wouldn't match
 * lowercase aliases (виде) under that filter.  qa_prefix_match here
 * does qa_tolower-based folding for both ASCII and CP1251 ranges.
 *
 * Wired from prompt.c command-name completion path so users see
 * `/vide<TAB>` -> `/video` and `/ВИД<TAB>` -> `/видео`. */
void Q2PROX_QuickCommand_g(genctx_t *ctx)
{
    if (!ctx || !ctx->partial)
        return;

    size_t plen = ctx->length;

    for (int i = 0; i < QUICK_COMMAND_COUNT; i++) {
        const quick_command_internal_t *qi = &quick_commands[i];

        const char *const *groups[2] = { qi->en_aliases, qi->cp1251_aliases };
        for (int g = 0; g < 2; g++) {
            const char *const *aliases = groups[g];
            if (!aliases)
                continue;
            for (int j = 0; aliases[j]; j++) {
                const char *name = aliases[j];
                if (!name[0])
                    continue;
                if (ctx->count >= ctx->size)
                    return;
                if (plen != 0 && !qa_prefix_match(ctx->partial, plen, name))
                    continue;
                if (qa_completion_has_match(ctx, name))
                    continue;
                /* Reuse Prompt_AddMatch's allocation semantics, but
                 * skip its built-in prefix filter (already passed). */
                ctx->matches = Z_Realloc(ctx->matches,
                    Q_ALIGN(ctx->count + 1, 16) * sizeof(char *));
                ctx->matches[ctx->count++] = Z_CopyString(name);
            }
        }
    }
}

/* ============================================================ */
/* Public read-only accessors over the quick-command table.     */
/* Used by the cvar browser Commands tab so it does not carry a */
/* duplicate hand-maintained list. Returned pointers are stable */
/* for the lifetime of the process — the table is static const. */
/* ============================================================ */

int Q2PROX_QuickCommand_Count(void)
{
    return QUICK_COMMAND_COUNT;
}

const q2prox_quick_command_t *Q2PROX_QuickCommand_Get(int index)
{
    if (index < 0 || index >= QUICK_COMMAND_COUNT)
        return NULL;
    return &quick_commands[index].pub;
}

const char *Q2PROX_QuickCommand_GroupNameEN(q2prox_quick_command_group_t g)
{
    switch (g) {
    case Q2PROX_QCMD_GROUP_SYSTEM_AUDIO: return "System / Audio";
    case Q2PROX_QCMD_GROUP_BROWSERS:     return "Browsers / Tools";
    case Q2PROX_QCMD_GROUP_CONTROLS:     return "Controls";
    case Q2PROX_QCMD_GROUP_GAMEPLAY:     return "Gameplay / Prediction";
    case Q2PROX_QCMD_GROUP_VISUALS:      return "Visuals / Highlights";
    case Q2PROX_QCMD_GROUP_AVFX:         return "AVFX / Weather";
    case Q2PROX_QCMD_GROUP_DEMOS:        return "Demos";
    case Q2PROX_QCMD_GROUP_MOD_HUD:      return "Interface / Mod / HUD";
    default:                             return "Other";
    }
}

const char *Q2PROX_QuickCommand_GroupNameRU(q2prox_quick_command_group_t g)
{
    switch (g) {
    case Q2PROX_QCMD_GROUP_SYSTEM_AUDIO: return "Системные / звук";
    case Q2PROX_QCMD_GROUP_BROWSERS:     return "Браузеры / инструменты";
    case Q2PROX_QCMD_GROUP_CONTROLS:     return "Управление";
    case Q2PROX_QCMD_GROUP_GAMEPLAY:     return "Игра / предикт";
    case Q2PROX_QCMD_GROUP_VISUALS:      return "Визуал / подсветка";
    case Q2PROX_QCMD_GROUP_AVFX:         return "AVFX / погода";
    case Q2PROX_QCMD_GROUP_DEMOS:        return "Демо";
    case Q2PROX_QCMD_GROUP_MOD_HUD:      return "Интерфейс / mod / HUD";
    default:                             return "Прочее";
    }
}

/* CP1251 byte → Unicode codepoint → UTF-8 helper (private; used to
 * build the public ru_aliases_csv display strings at init). */
static size_t cp1251_alias_to_utf8(const char *src, char *out, size_t outsz)
{
    if (!out || outsz == 0)
        return 0;
    size_t n = 0;
    for (const uint8_t *p = (const uint8_t *)src; *p; p++) {
        uint8_t b = *p;
        uint32_t cp;
        if (b < 0x80)                       cp = b;
        else if (b == 0xA8)                 cp = 0x0401;
        else if (b == 0xB8)                 cp = 0x0451;
        else if (b >= 0xC0 && b <= 0xFF)    cp = 0x0410 + (b - 0xC0);
        else                                cp = b;
        if (cp < 0x80) {
            if (n + 1 < outsz) out[n] = (char)cp;
            n++;
        } else if (cp < 0x800) {
            if (n + 2 < outsz) {
                out[n]   = (char)(0xC0 | (cp >> 6));
                out[n+1] = (char)(0x80 | (cp & 0x3F));
            }
            n += 2;
        } else {
            if (n + 3 < outsz) {
                out[n]   = (char)(0xE0 | (cp >> 12));
                out[n+1] = (char)(0x80 | ((cp >> 6) & 0x3F));
                out[n+2] = (char)(0x80 | (cp & 0x3F));
            }
            n += 3;
        }
    }
    if (n >= outsz) n = outsz - 1;
    out[n] = 0;
    return n;
}

/* Build the en_aliases_csv / ru_aliases_csv display strings from
 * the per-command alias arrays. Called once from
 * Q2PROX_RuInput_Init.  Allocates with Z_Malloc; lifetime = process.
 * Each element is "/alias1, /alias2, ...". */
static void build_alias_csvs(void)
{
    for (int i = 0; i < QUICK_COMMAND_COUNT; i++) {
        quick_command_internal_t *qi = &quick_commands[i];

        /* EN CSV */
        char en_buf[512];
        en_buf[0] = 0;
        if (qi->en_aliases) {
            for (int j = 0; qi->en_aliases[j]; j++) {
                if (j > 0) Q_strlcat(en_buf, ", ", sizeof(en_buf));
                Q_strlcat(en_buf, "/", sizeof(en_buf));
                Q_strlcat(en_buf, qi->en_aliases[j], sizeof(en_buf));
            }
        }
        size_t en_len = strlen(en_buf);
        char *en_dup = Z_Malloc(en_len + 1);
        memcpy(en_dup, en_buf, en_len + 1);
        qi->pub.en_aliases_csv = en_dup;

        /* RU CSV — convert CP1251 aliases to UTF-8 then join. */
        char ru_buf[1024];
        ru_buf[0] = 0;
        if (qi->cp1251_aliases) {
            for (int j = 0; qi->cp1251_aliases[j]; j++) {
                if (j > 0) Q_strlcat(ru_buf, ", ", sizeof(ru_buf));
                Q_strlcat(ru_buf, "/", sizeof(ru_buf));
                char utf8_alias[64];
                cp1251_alias_to_utf8(qi->cp1251_aliases[j], utf8_alias, sizeof(utf8_alias));
                Q_strlcat(ru_buf, utf8_alias, sizeof(ru_buf));
            }
        }
        size_t ru_len = strlen(ru_buf);
        char *ru_dup = Z_Malloc(ru_len + 1);
        memcpy(ru_dup, ru_buf, ru_len + 1);
        qi->pub.ru_aliases_csv = ru_dup;
    }
}

/* ============================================================ */
/* Init                                                         */
/* ============================================================ */

void Q2PROX_RuInput_Init(void)
{
    cl_translit_x_style = Cvar_Get("cl_translit_x_style", "0",
                                    CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    /* 0 = kh, 1 = h. */

    /* Q2PRO-X 2026-04-28 Phase 2 follow-up: populate the public
     * en_aliases_csv / ru_aliases_csv strings from the per-command
     * alias arrays.  Done once at init; pointers are stable for
     * process lifetime. */
    build_alias_csvs();
}
