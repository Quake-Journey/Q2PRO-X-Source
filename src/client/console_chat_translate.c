/* Player-authored console chat capture for the translation overlay. */

#include "client.h"
#include "console_chat_translate.h"

#define CCT_RING_SIZE CCT_HISTORY_MESSAGES

static cct_message_t cct_ring[CCT_RING_SIZE];
static uint64_t cct_next_id = 1;

static bool cct_ascii_alt_equal(const char *a, const char *b, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        uint8_t aa = (uint8_t)a[i], bb = (uint8_t)b[i];
        if (aa == bb)
            continue;
        uint8_t al = aa & 0x7f, bl = bb & 0x7f;
        if (al < 32 || al >= 127 || bl < 32 || bl >= 127 || al != bl)
            return false;
    }
    return true;
}

static const char *cct_roster_name(int index, char *buf, size_t size)
{
    const char *name = cl.clientinfo[index].name;
    if (cls.state >= ca_connected && cl.csr.playerskins > 0) {
        const char *raw = cl.configstrings[cl.csr.playerskins + index];
        const char *end = strchr(raw, '\\');
        if (end && end > raw && (size_t)(end - raw) < size) {
            memcpy(buf, raw, end - raw);
            buf[end - raw] = 0;
            name = buf;
        }
    }
    return name;
}

static bool cct_parse_with_roster(const char *raw,
                                  const char *const *names, int num_names,
                                  char *sender, size_t sender_size,
                                  char *body, size_t body_size)
{
    if (!raw || !*raw || !sender || !sender_size || !body || !body_size)
        return false;

    const char *at = raw;
    bool parenthesized = false;
    if (*at == '(') {
        parenthesized = true;
        at++;
    } else if (*at == '[') {
        /* Known mods prefix real chat with a single bracketed role/channel
         * marker (for example [SPEC] or [MVD]).  Accept only that structural
         * form, not an arbitrary sentence which happens to mention a roster
         * name before a colon. */
        const char *close = strchr(at, ']');
        if (!close || close - at > 16 || close[1] != ' ' || !close[2])
            return false;
        at = close + 2;
    }

    const char *best = NULL;
    const char *best_colon = NULL;
    size_t best_len = 0;
    for (int i = 0; i < num_names; i++) {
        const char *name = names[i];
        size_t len = name ? strlen(name) : 0;
        if (!len || len <= best_len)
            continue;
        if (strlen(at) < len || !cct_ascii_alt_equal(at, name, len))
            continue;
        const char *tail = at + len;
        if (parenthesized) {
            if (*tail != ')')
                continue;
            tail++;
        }
        if (*tail != ':')
            continue;
        best = name;
        best_colon = tail;
        best_len = len;
    }
    if (!best || !best_colon)
        return false;

    const char *text = best_colon + 1;
    while (*text == ' ' || *text == '\t')
        text++;
    if (!*text)
        return false;

    size_t len = strlen(text);
    while (len && (text[len - 1] == '\r' || text[len - 1] == '\n'))
        len--;
    if (!len)
        return false;

    Q_strlcpy(sender, best, sender_size);
    if (len >= body_size)
        len = body_size - 1;
    memcpy(body, text, len);
    body[len] = 0;
    return true;
}

uint64_t CCT_CapturePlayerChat(const char *raw)
{
    const char *names[MAX_CLIENTS];
    char roster[MAX_CLIENTS][MAX_QPATH];
    int num_names = 0;
    for (int i = 0; i < MAX_CLIENTS; i++) {
        const char *name = cct_roster_name(i, roster[num_names],
                                           sizeof(roster[num_names]));
        if (name && *name)
            names[num_names++] = name;
    }

    cct_message_t parsed;
    memset(&parsed, 0, sizeof(parsed));
    if (!cct_parse_with_roster(raw, names, num_names,
                               parsed.sender, sizeof(parsed.sender),
                               parsed.body, sizeof(parsed.body)))
        return 0;

    uint64_t id = cct_next_id++;
    if (!id)
        id = cct_next_id++;
    parsed.id = id;
    cct_ring[id % CCT_RING_SIZE] = parsed;
    return id;
}

int CCT_ResolveVisible(const uint64_t *ids, int num_ids,
                       cct_message_t *out, int out_cap)
{
    int count = 0;
    if (!ids || !out || out_cap <= 0)
        return 0;
    for (int i = 0; i < num_ids && count < out_cap; i++) {
        const cct_message_t *record = &cct_ring[ids[i] % CCT_RING_SIZE];
        if (record->id != ids[i])
            continue;
        out[count++] = *record;
    }
    return count;
}

bool CCT_ShouldTranslateBody(const char *body)
{
    static const char *const ignored[] = {
        "gl", "hf", "glhf", "hfgl",
        "gg", "ggs", "ggwp", "wp",
        "goodluck", "havefun", "goodluckhavefun",
        "goodgame", "goodgames", "wellplayed"
    };
    char compact[64];
    size_t used = 0;

    if (!body || !*body)
        return false;

    for (const uint8_t *p = (const uint8_t *)body; *p; p++) {
        uint8_t ch = *p;

        /* Quake's alternate character set stores printable ASCII with bit 7
         * set. It is still the same player phrase for filtering purposes. */
        if (ch & 0x80) {
            uint8_t ascii = ch & 0x7f;
            if ((ascii >= 'A' && ascii <= 'Z') ||
                (ascii >= 'a' && ascii <= 'z') ||
                (ascii >= '0' && ascii <= '9')) {
                ch = ascii;
            } else {
                return true;
            }
        }
        if (ch >= 'A' && ch <= 'Z')
            ch += 'a' - 'A';
        if ((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9')) {
            if (used + 1 >= sizeof(compact))
                return true;
            compact[used++] = (char)ch;
        }
    }
    compact[used] = 0;
    if (!used)
        return false;

    for (int i = 0; i < q_countof(ignored); i++) {
        if (!strcmp(compact, ignored[i]))
            return false;
    }
    return true;
}

static bool cct_valid_utf8(const uint8_t *s)
{
    while (*s) {
        uint32_t cp;
        int need;
        if (*s < 0x80) {
            s++;
            continue;
        } else if ((*s & 0xe0) == 0xc0) {
            cp = *s & 0x1f; need = 1;
            if (cp < 2) return false;
        } else if ((*s & 0xf0) == 0xe0) {
            cp = *s & 0x0f; need = 2;
        } else if ((*s & 0xf8) == 0xf0) {
            cp = *s & 0x07; need = 3;
        } else {
            return false;
        }
        s++;
        for (int i = 0; i < need; i++, s++) {
            if ((*s & 0xc0) != 0x80)
                return false;
            cp = (cp << 6) | (*s & 0x3f);
        }
        if ((need == 2 && cp < 0x800) || (need == 3 && cp < 0x10000) ||
            cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff))
            return false;
    }
    return true;
}

bool CCT_IsValidUtf8(const char *raw)
{
    return raw && cct_valid_utf8((const uint8_t *)raw);
}

static bool cct_append_utf8(char *out, size_t out_size, size_t *used, uint32_t cp)
{
    uint8_t bytes[4];
    size_t count;
    if (cp < 0x80) {
        bytes[0] = (uint8_t)cp; count = 1;
    } else if (cp < 0x800) {
        bytes[0] = 0xc0 | (cp >> 6); bytes[1] = 0x80 | (cp & 0x3f); count = 2;
    } else if (cp < 0x10000) {
        bytes[0] = 0xe0 | (cp >> 12); bytes[1] = 0x80 | ((cp >> 6) & 0x3f);
        bytes[2] = 0x80 | (cp & 0x3f); count = 3;
    } else {
        bytes[0] = 0xf0 | (cp >> 18); bytes[1] = 0x80 | ((cp >> 12) & 0x3f);
        bytes[2] = 0x80 | ((cp >> 6) & 0x3f); bytes[3] = 0x80 | (cp & 0x3f); count = 4;
    }
    if (*used + count >= out_size)
        return false;
    memcpy(out + *used, bytes, count);
    *used += count;
    out[*used] = 0;
    return true;
}

static const uint16_t cct_cp1250[128] = {
0x20AC,0x0081,0x201A,0x0083,0x201E,0x2026,0x2020,0x2021,0x0088,0x2030,0x0160,0x2039,0x015A,0x0164,0x017D,0x0179,
0x0090,0x2018,0x2019,0x201C,0x201D,0x2022,0x2013,0x2014,0x0098,0x2122,0x0161,0x203A,0x015B,0x0165,0x017E,0x017A,
0x00A0,0x02C7,0x02D8,0x0141,0x00A4,0x0104,0x00A6,0x00A7,0x00A8,0x00A9,0x015E,0x00AB,0x00AC,0x00AD,0x00AE,0x017B,
0x00B0,0x00B1,0x02DB,0x0142,0x00B4,0x00B5,0x00B6,0x00B7,0x00B8,0x0105,0x015F,0x00BB,0x013D,0x02DD,0x013E,0x017C,
0x0154,0x00C1,0x00C2,0x0102,0x00C4,0x0139,0x0106,0x00C7,0x010C,0x00C9,0x0118,0x00CB,0x011A,0x00CD,0x00CE,0x010E,
0x0110,0x0143,0x0147,0x00D3,0x00D4,0x0150,0x00D6,0x00D7,0x0158,0x016E,0x00DA,0x0170,0x00DC,0x00DD,0x0162,0x00DF,
0x0155,0x00E1,0x00E2,0x0103,0x00E4,0x013A,0x0107,0x00E7,0x010D,0x00E9,0x0119,0x00EB,0x011B,0x00ED,0x00EE,0x010F,
0x0111,0x0144,0x0148,0x00F3,0x00F4,0x0151,0x00F6,0x00F7,0x0159,0x016F,0x00FA,0x0171,0x00FC,0x00FD,0x0163,0x02D9 };

static const uint16_t cct_cp1252[128] = {
0x20AC,0x0081,0x201A,0x0192,0x201E,0x2026,0x2020,0x2021,0x02C6,0x2030,0x0160,0x2039,0x0152,0x008D,0x017D,0x008F,
0x0090,0x2018,0x2019,0x201C,0x201D,0x2022,0x2013,0x2014,0x02DC,0x2122,0x0161,0x203A,0x0153,0x009D,0x017E,0x0178,
0x00A0,0x00A1,0x00A2,0x00A3,0x00A4,0x00A5,0x00A6,0x00A7,0x00A8,0x00A9,0x00AA,0x00AB,0x00AC,0x00AD,0x00AE,0x00AF,
0x00B0,0x00B1,0x00B2,0x00B3,0x00B4,0x00B5,0x00B6,0x00B7,0x00B8,0x00B9,0x00BA,0x00BB,0x00BC,0x00BD,0x00BE,0x00BF,
0x00C0,0x00C1,0x00C2,0x00C3,0x00C4,0x00C5,0x00C6,0x00C7,0x00C8,0x00C9,0x00CA,0x00CB,0x00CC,0x00CD,0x00CE,0x00CF,
0x00D0,0x00D1,0x00D2,0x00D3,0x00D4,0x00D5,0x00D6,0x00D7,0x00D8,0x00D9,0x00DA,0x00DB,0x00DC,0x00DD,0x00DE,0x00DF,
0x00E0,0x00E1,0x00E2,0x00E3,0x00E4,0x00E5,0x00E6,0x00E7,0x00E8,0x00E9,0x00EA,0x00EB,0x00EC,0x00ED,0x00EE,0x00EF,
0x00F0,0x00F1,0x00F2,0x00F3,0x00F4,0x00F5,0x00F6,0x00F7,0x00F8,0x00F9,0x00FA,0x00FB,0x00FC,0x00FD,0x00FE,0x00FF };

static const uint16_t cct_cp1254[128] = {
0x20AC,0x0081,0x201A,0x0192,0x201E,0x2026,0x2020,0x2021,0x02C6,0x2030,0x0160,0x2039,0x0152,0x008D,0x008E,0x008F,
0x0090,0x2018,0x2019,0x201C,0x201D,0x2022,0x2013,0x2014,0x02DC,0x2122,0x0161,0x203A,0x0153,0x009D,0x009E,0x0178,
0x00A0,0x00A1,0x00A2,0x00A3,0x00A4,0x00A5,0x00A6,0x00A7,0x00A8,0x00A9,0x00AA,0x00AB,0x00AC,0x00AD,0x00AE,0x00AF,
0x00B0,0x00B1,0x00B2,0x00B3,0x00B4,0x00B5,0x00B6,0x00B7,0x00B8,0x00B9,0x00BA,0x00BB,0x00BC,0x00BD,0x00BE,0x00BF,
0x00C0,0x00C1,0x00C2,0x00C3,0x00C4,0x00C5,0x00C6,0x00C7,0x00C8,0x00C9,0x00CA,0x00CB,0x00CC,0x00CD,0x00CE,0x00CF,
0x011E,0x00D1,0x00D2,0x00D3,0x00D4,0x00D5,0x00D6,0x00D7,0x00D8,0x00D9,0x00DA,0x00DB,0x00DC,0x0130,0x015E,0x00DF,
0x00E0,0x00E1,0x00E2,0x00E3,0x00E4,0x00E5,0x00E6,0x00E7,0x00E8,0x00E9,0x00EA,0x00EB,0x00EC,0x00ED,0x00EE,0x00EF,
0x011F,0x00F1,0x00F2,0x00F3,0x00F4,0x00F5,0x00F6,0x00F7,0x00F8,0x00F9,0x00FA,0x00FB,0x00FC,0x0131,0x015F,0x00FF };

static const uint16_t *cct_codepage_for_language(const char *language)
{
    if (language && (!Q_stricmp(language, "pl") || !Q_stricmp(language, "cs") ||
        !Q_stricmp(language, "sk") || !Q_stricmp(language, "hu") ||
        !Q_stricmp(language, "ro") || !Q_stricmp(language, "hr") ||
        !Q_stricmp(language, "sl")))
        return cct_cp1250;
    if (language && !Q_stricmp(language, "tr"))
        return cct_cp1254;
    return cct_cp1252;
}

bool CCT_ToUtf8(const char *raw, const char *source_language,
                char *out, size_t out_size)
{
    if (!raw || !out || out_size < 2)
        return false;
    out[0] = 0;
    if (cct_valid_utf8((const uint8_t *)raw)) {
        Q_strlcpy(out, raw, out_size);
        return strlen(raw) < out_size;
    }

    const uint16_t *table = cct_codepage_for_language(source_language);
    size_t used = 0;
    for (const uint8_t *p = (const uint8_t *)raw; *p; p++) {
        uint32_t cp = *p < 0x80 ? *p : table[*p - 0x80];
        if (cp < 32 || (cp >= 0x7f && cp < 0xa0))
            cp = ' ';
        if (!cct_append_utf8(out, out_size, &used, cp))
            return false;
    }
    return true;
}

bool CCT_RunFixture(void)
{
    const char *names[] = { "Alice", "Bob", "A" };
    const char alt_gl[] = { (char)('g' | 0x80), (char)('l' | 0x80), 0 };
    char sender[MAX_QPATH], body[CCT_BODY_BYTES], utf8[64];
    if (!cct_parse_with_roster("Alice: hello: world\n", names, 3,
                               sender, sizeof(sender), body, sizeof(body)) ||
        strcmp(sender, "Alice") || strcmp(body, "hello: world"))
        return false;
    if (!cct_parse_with_roster("(Bob): team text\n", names, 3,
                               sender, sizeof(sender), body, sizeof(body)) ||
        strcmp(sender, "Bob") || strcmp(body, "team text"))
        return false;
    if (!cct_parse_with_roster("[SPEC] Alice: spectator text\n", names, 3,
                               sender, sizeof(sender), body, sizeof(body)) ||
        strcmp(sender, "Alice") || strcmp(body, "spectator text"))
        return false;
    if (cct_parse_with_roster("Server: announcement\n", names, 3,
                              sender, sizeof(sender), body, sizeof(body)))
        return false;
    if (cct_parse_with_roster("Server says Alice: announcement\n", names, 3,
                              sender, sizeof(sender), body, sizeof(body)))
        return false;
    if (!CCT_ToUtf8("plain ascii", "auto", utf8, sizeof(utf8)) ||
        strcmp(utf8, "plain ascii"))
        return false;
    if (CCT_ShouldTranslateBody("gl") ||
        CCT_ShouldTranslateBody(" GL & HF! ") ||
        CCT_ShouldTranslateBody("ggs") ||
        CCT_ShouldTranslateBody("good game") ||
        CCT_ShouldTranslateBody(alt_gl))
        return false;
    if (!CCT_ShouldTranslateBody("yes") ||
        !CCT_ShouldTranslateBody("now") ||
        !CCT_ShouldTranslateBody("gl friend"))
        return false;
    /* CP1251 roster bytes are identity, not Latin text to be translated. */
    const char *ru_names[] = { "\xC8\xE3\xF0\xEE\xEA", "Alice" };
    if (!cct_parse_with_roster("\xC8\xE3\xF0\xEE\xEA: yes\n", ru_names, 2,
                              sender, sizeof(sender), body, sizeof(body)) ||
        strcmp(sender, ru_names[0]) || strcmp(body, "yes") ||
        cct_parse_with_roster("A", ru_names, 2,
                              sender, sizeof(sender), body, sizeof(body)))
        return false;
    return true;
}

