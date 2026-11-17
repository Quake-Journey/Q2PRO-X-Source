/* Pure strict obituary parser. Legacy analytics retain their permissive API.
 * Anchored templates come from stock Q2, OpenFFA and OpenTDM p_client.c.
 * No score inference, allocations, rendering or engine state. */
#pragma once
#include "common/q2prox_obituary.h"
#include "legacy_text.h"

#define FF_TEXT 1024
#define FF_NAME 128
typedef struct {
    unsigned short glyph[FF_TEXT];
    int byte_offset[FF_TEXT + 1], length;
} ff_text_t;
typedef struct {
    unsigned short glyph[FF_NAME];
    int length;
} ff_name_t;
typedef struct {
    int killer, victim, killer_begin, killer_end, victim_end;
    bool teamkill;
    q2px_obit_weapon_t weapon;
} ff_obituary_t;

/* Same alphabet/provenance convention as the existing console. */
static int FF_Codepoint(uint32_t cp)
{
    if (cp >= 0x410 && cp <= 0x44f) return 0xc0 + cp - 0x410;
    if (cp == 0x401) return 0xa8;
    if (cp == 0x451) return 0xb8;
    switch (cp) {
    case 0x2014: return 0x97; case 0x2013: return 0x96;
    case 0x2026: return 0x85; case 0x2018: return 0x91;
    case 0x2019: return 0x92; case 0x201c: return 0x93;
    case 0x201d: return 0x94; case 0x2022: return 0x95;
    case 0x2116: return 0xb9; case 0x20ac: return 0x88;
    case 0xa0: case 0xa7: case 0xa9: case 0xab: case 0xae:
    case 0xb0: case 0xb1: case 0xb5: case 0xb6: case 0xb7: case 0xbb:
        return cp;
    default: return 0;
    }
}

static void FF_Decode(const char *s, ff_text_t *out)
{
    const char *start = s;
    size_t remaining = strlen(s);
    q2px_text_cursor_t cursor = {0};
    out->length = 0;
    while (*s && out->length < FF_TEXT - 1 && s - start < FF_TEXT - 1) {
        byte b = (byte)*s; bool ru;
        out->byte_offset[out->length] = (int)(s - start);
        size_t n = Q2PX_TextNext(s, remaining, &cursor, FF_Codepoint, &b, &ru);
        out->glyph[out->length++] = ru ? 0x100 | b :
            ((b & 127) < 32 || (b & 127) == 127) ? 0x200 | b : b & 127;
        s += n;
        remaining -= n;
    }
    out->byte_offset[out->length] = (int)(s - start);
}

static void FF_Name(const char *s, ff_name_t *name)
{
    ff_text_t t;
    FF_Decode(s, &t);
    name->length = t.length < FF_NAME ? t.length : 0;
    memcpy(name->glyph, t.glyph, name->length * sizeof(*t.glyph));
}

static bool FF_AtName(const ff_text_t *t, int pos, const ff_name_t *n)
{
    return n->length && pos + n->length <= t->length &&
        !memcmp(t->glyph + pos, n->glyph, n->length * sizeof(*n->glyph));
}

static int FF_AtLiteral(const ff_text_t *t, int pos, const char *s)
{
    while (*s) {
        if (pos >= t->length || t->glyph[pos++] != (byte)*s++) return -1;
    }
    return pos;
}

static bool FF_Parse(const char *line, const ff_name_t *names, int count,
                     ff_obituary_t *out)
{
    static const struct {
        const char *verb, *suffix;
        q2px_obit_weapon_t weapon;
    } formats[] = {
        {"was blasted by", "", Q2PX_OBIT_WEAPON_BLASTER},
        {"was gunned down by", "", Q2PX_OBIT_WEAPON_SHOTGUN},
        {"was blown away by", "'s super shotgun", Q2PX_OBIT_WEAPON_SUPER_SHOTGUN},
        {"was machinegunned by", "", Q2PX_OBIT_WEAPON_MACHINEGUN},
        {"was cut in half by", "'s chaingun", Q2PX_OBIT_WEAPON_CHAINGUN},
        {"was popped by", "'s grenade", Q2PX_OBIT_WEAPON_GRENADE_LAUNCHER},
        {"was shredded by", "'s shrapnel", Q2PX_OBIT_WEAPON_GRENADE_LAUNCHER},
        {"ate", "'s rocket", Q2PX_OBIT_WEAPON_ROCKET_LAUNCHER},
        {"almost dodged", "'s rocket", Q2PX_OBIT_WEAPON_ROCKET_LAUNCHER},
        {"was melted by", "'s hyperblaster", Q2PX_OBIT_WEAPON_HYPERBLASTER},
        {"was railed by", "", Q2PX_OBIT_WEAPON_RAILGUN},
        {"saw the pretty lights from", "'s BFG", Q2PX_OBIT_WEAPON_BFG10K},
        {"was disintegrated by", "'s BFG blast", Q2PX_OBIT_WEAPON_BFG10K},
        {"couldn't hide from", "'s BFG", Q2PX_OBIT_WEAPON_BFG10K},
        {"caught", "'s handgrenade", Q2PX_OBIT_WEAPON_GRENADES},
        {"didn't see", "'s handgrenade", Q2PX_OBIT_WEAPON_GRENADES},
        {"feels", "'s pain", Q2PX_OBIT_WEAPON_GRENADES},
        {"tried to invade", "'s personal space", Q2PX_OBIT_WEAPON_UNKNOWN},
    };
    static const char *const deaths[] = {
        "suicides.", "cratered.", "was squished.", "sank like a rock.",
        "melted.", "does a back flip into the lava.", "blew up.",
        "found a way out.", "saw the light.", "got blasted.",
        "was in the wrong place.", "tried to put the pin back in.",
        "tripped on its own grenade.", "tripped on her own grenade.",
        "tripped on his own grenade.", "blew itself up.", "blew herself up.",
        "blew himself up.", "should have used a smaller gun.",
        "killed itself.", "killed herself.", "killed himself.", "died."
    };
    ff_text_t t;
    ff_obituary_t match = {0};
    int matches = 0;
    FF_Decode(line, &t);
    for (int v = 0; v < count; v++) {
        if (!FF_AtName(&t, 0, &names[v])) continue;
        int start = FF_AtLiteral(&t, names[v].length, " ");
        if (start < 0) continue;
        for (size_t d = 0; d < q_countof(deaths); d++) {
            if (FF_AtLiteral(&t, start, deaths[d]) != t.length) continue;
            match = (ff_obituary_t){.killer = -1, .victim = v,
                .victim_end = t.byte_offset[names[v].length]};
            if (++matches > 1) return false;
        }
        for (size_t f = 0; f < q_countof(formats); f++) {
            int kpos = FF_AtLiteral(&t, start, formats[f].verb);
            if (kpos < 0 || (kpos = FF_AtLiteral(&t, kpos, " ")) < 0) continue;
            for (int k = 0; k < count; k++) {
                if (k == v || !FF_AtName(&t, kpos, &names[k])) continue;
                int end = kpos + names[k].length;
                int tail = FF_AtLiteral(&t, end, formats[f].suffix);
                if (tail < 0) continue;
                /* Stock/mod punctuation, then OpenTDM's high-bit TK marker. */
                if (tail < t.length && t.glyph[tail] == '.') tail++;
                bool tk = FF_AtLiteral(&t, tail, " ** team kill **") == t.length;
                if (tail != t.length && !tk) continue;
                match = (ff_obituary_t){k, v, t.byte_offset[kpos],
                    t.byte_offset[end], t.byte_offset[names[v].length],
                    tk, formats[f].weapon};
                if (++matches > 1) return false;
            }
        }
    }
    if (matches != 1) return false;
    *out = match;
    return true;
}
