/* Q2PRO-X: lossless boundary between Quake conchars and supported UTF-8.
 * No protocol/config bytes are changed. Only display cursors use this helper.
 */
#pragma once

/* Unicode scalar for a glyph from the CP1251 atlas. */
static inline uint32_t Q2PX_Cp1251Codepoint(byte b)
{
    if (b < 128) return b;
    if (b >= 192) return 0x410 + b - 192;
    static const uint16_t extra[64] = {
        0x402,0x403,0x201a,0x453,0x201e,0x2026,0x2020,0x2021,
        0x20ac,0x2030,0x409,0x2039,0x40a,0x40c,0x40b,0x40f,
        0x452,0x2018,0x2019,0x201c,0x201d,0x2022,0x2013,0x2014,
        '?',0x2122,0x459,0x203a,0x45a,0x45c,0x45b,0x45f,
        0xa0,0x40e,0x45e,0x408,0xa4,0x490,0xa6,0xa7,
        0x401,0xa9,0x404,0xab,0xac,0xad,0xae,0x407,
        0xb0,0xb1,0x406,0x456,0x491,0xb5,0xb6,0xb7,
        0x451,0x2116,0x454,0xbb,0x458,0x405,0x455,0x457
    };
    return extra[b - 128];
}

typedef struct {
    const char *run_end;
    bool utf8;
} q2px_text_cursor_t;

/* Strict, bounded scalar decode. Zero means leave the input byte untouched. */
static inline size_t Q2PX_TextScalar(const char *s, size_t available,
                                    uint32_t *out)
{
    if (!available)
        return 0;
    unsigned b = (unsigned char)s[0];
    size_t len;
    uint32_t cp, minimum;
    if (b >= 0xC2 && b <= 0xDF) {
        len = 2; cp = b & 0x1F; minimum = 0x80;
    } else if (b >= 0xE0 && b <= 0xEF) {
        len = 3; cp = b & 0x0F; minimum = 0x800;
    } else if (b >= 0xF0 && b <= 0xF4) {
        len = 4; cp = b & 7; minimum = 0x10000;
    } else {
        return 0;
    }
    if (available < len)
        return 0;
    for (size_t i = 1; i < len; i++) {
        b = (unsigned char)s[i];
        if ((b & 0xC0) != 0x80)
            return 0;
        cp = (cp << 6) | (b & 0x3F);
    }
    if (cp < minimum || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
        return 0;
    *out = cp;
    return len;
}

/* Classify a complete contiguous high-byte run once, then consume in O(n).
 * A malformed or unrepresentable run is entirely legacy/raw: never decode a
 * coincidentally valid UTF-8 island in a colored nick or replace green Q2
 * (D1 B2 = unmapped U+0472) by '?'. ASCII boundaries allow Russian and legacy
 * spans to coexist in a print. UTF-8 runs supported by the existing atlas
 * retain their CP1251 provenance. Completely ambiguous byte-identical runs
 * use the existing UTF-8 convention; legacy protocols carry no encoding tag.
 */
static inline size_t Q2PX_TextNext(const char *s, size_t available,
                                  q2px_text_cursor_t *cursor,
                                  int (*map)(uint32_t), byte *out, bool *ru)
{
    *ru = false;
    if (!available || !*s)
        return 0;
    *out = (byte)*s;
    if (*out < 0x80)
        return 1;

    if (!cursor->run_end || s >= cursor->run_end) {
        size_t run = 0, pos = 0;
        while (run < available && (byte)s[run] >= 0x80)
            run++;
        cursor->run_end = s + run;
        cursor->utf8 = true;
        while (pos < run) {
            uint32_t cp;
            size_t len = Q2PX_TextScalar(s + pos, run - pos, &cp);
            if (!len || !map(cp)) {
                cursor->utf8 = false;
                break;
            }
            pos += len;
        }
    }
    if (cursor->utf8) {
        uint32_t cp;
        size_t len = Q2PX_TextScalar(s, available, &cp);
        if (len) {
            int mapped = map(cp);
            if (mapped) {
                *out = (byte)mapped;
                *ru = true;
                return len;
            }
        }
    }
    return 1;
}
