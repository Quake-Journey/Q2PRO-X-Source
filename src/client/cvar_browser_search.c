#include "client.h"
#include "cvar_browser_search.h"
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif



void CBQ_Clear(cb_query_t *q)
{
    for (int i = 0; i < q->count; i++) Z_Free(q->alternates[i]);
    Z_Free(q->alternates); Z_Free(q->query);
    q->alternates = NULL; q->query = NULL; q->count = 0;
}



/* Standard Russian layout remains available for pasted text even when the
 * user has already switched away from it or it is not installed locally. */
static char cbq_russian_key(uint32_t cp)
{
    static const char keys[] = "f,dult;pbqrkvyjghcnea[wxio]sm'.z";
    if (cp >= 0x0410 && cp <= 0x042f) cp += 0x20;
    if (cp >= 0x0430 && cp <= 0x044f) return keys[cp - 0x0430];
    if (cp == 0x0401 || cp == 0x0451) return 96; /* ё -> grave */
    return 0;
}

#ifdef _WIN32
static char cbq_windows_key(uint32_t cp, HKL layout)
{
    if (cp > 0xffff) return 0;
    SHORT key = VkKeyScanExW((WCHAR)cp, layout);
    if (key == -1) return 0;
    UINT scan = MapVirtualKeyExW(key & 255, MAPVK_VK_TO_VSC, layout);
    char c = 0;
    if (scan >= 0x02 && scan <= 0x0d) c = "1234567890-="[scan - 0x02];
    else if (scan >= 0x10 && scan <= 0x1b) c = "qwertyuiop[]"[scan - 0x10];
    else if (scan >= 0x1e && scan <= 0x28) c = "asdfghjkl;'"[scan - 0x1e];
    else if (scan >= 0x2c && scan <= 0x35) c = "zxcvbnm,./"[scan - 0x2c];
    else if (scan == 0x29) c = 96;
    else if (scan == 0x2b) c = '\\';
    else if (scan == 0x39) c = ' ';
    /* Letter case is irrelevant to search; shifted punctuation is not. */
    if (c && (key & 0x100)) {
        static const char plain[] = "1234567890-=[];'\\,./";
        static const char shift[] = "!@#$%^&*()_+{}:\"|<>?";
        const char *p = strchr(plain, c);
        if (p) c = shift[p - plain];
        else if (c == 96) c = '~';
    }
    return c;
}
#endif

static void cbq_add(cb_query_t *q, const char *text)
{
    if (!strcmp(text, q->query)) return;
    for (int i = 0; i < q->count; i++)
        if (!strcmp(text, q->alternates[i])) return;
    q->alternates = Z_Realloc(q->alternates, (q->count + 1) * sizeof(*q->alternates));
    q->alternates[q->count++] = Z_CopyString(text);
}

void CBQ_Build(cb_query_t *q, const char *text)
{
    if (q->query && !strcmp(q->query, text)) return;
    CBQ_Clear(q);
    q->query = Z_CopyString(text);
    if (!*text) return;
    char *out = Z_Malloc(strlen(text) + 1);
#ifdef _WIN32
    int n = GetKeyboardLayoutList(0, NULL);
    HKL *layouts = n > 0 ? Z_Malloc(n * sizeof(*layouts)) : NULL;
    if (n > 0) n = GetKeyboardLayoutList(n, layouts);
#else
    int n = 0;
#endif
    /* -1 is the deterministic Russian fallback; then each installed layout.
     * Pure read-only Win32 queries: no activation, input events or dead-key
     * state changes. Unknown codepoints stay byte-exact, never disappear. */
    for (int i = -1; i < n; i++) {
        const char *p = text;
        char *dst = out;
        while (*p) {
            const char *start = p;
            uint32_t cp = UTF8_ReadCodePoint(&p);
            char c = cbq_russian_key(cp);
#ifdef _WIN32
            if (i >= 0) c = cbq_windows_key(cp, layouts[i]);
#endif
            if (c) *dst++ = c;
            else { memcpy(dst, start, p - start); dst += p - start; }
        }
        *dst = 0;
        cbq_add(q, out);
    }
#ifdef _WIN32
    Z_Free(layouts);
#endif
    Z_Free(out);
}

/* Q2PRO-X 2026-04-28 Phase 2: Cyrillic-aware case fold for one
 * Unicode codepoint.  Covers ASCII and the Russian Cyrillic block
 * (U+0410..U+044F) plus Ё/ё (U+0401/U+0451).  Anything else passes
 * through unchanged. */
static uint32_t cb_codepoint_tolower(uint32_t cp)
{
    if (cp >= 'A' && cp <= 'Z')              return cp + ('a' - 'A');
    if (cp >= 0x0410 && cp <= 0x042F)        return cp + 0x20;       /* А-Я → а-я */
    if (cp == 0x0401)                        return 0x0451;          /* Ё → ё */
    return cp;
}

/* UTF-8-aware case-insensitive substring search.  Walks both haystack
 * and needle codepoint-by-codepoint, applying the Cyrillic/ASCII fold
 * above to each codepoint before comparing.  Empty needle = match. */
static bool contains_ci(const char *s, const char *needle, bool fold_yo, bool word_start)
{
    if (!needle || !*needle) return true;
    if (!s || !*s)           return false;

    bool inside_word = false;
    while (*s) {
        const char *hp = s;
        const char *np = needle;
        bool ok = !inside_word;
        while (ok && *np) {
            if (!*hp) { ok = false; break; }
            uint32_t a = cb_codepoint_tolower(UTF8_ReadCodePoint(&hp));
            uint32_t b = cb_codepoint_tolower(UTF8_ReadCodePoint(&np));
            if (fold_yo) {
                if (a == 0x451) a = 0x435;
                if (b == 0x451) b = 0x435;
            }
            if (a != b) { ok = false; break; }
        }
        if (ok) return true;
        /* Advance one codepoint in the haystack. */
        uint32_t cp = UTF8_ReadCodePoint(&s);
        inside_word = word_start && (Q_isalpha(cp) || (cp >= 0x0410 && cp <= 0x044f) ||
                                     cp == 0x0401 || cp == 0x0451);
    }
    return false;
}

bool CBQ_ContainsCI(const char *s, const char *needle) { return contains_ci(s, needle, false, false); }
bool CBQ_ContainsWordStartCI(const char *s, const char *needle) { return contains_ci(s, needle, false, true); }
bool CBQ_ContainsFAQ(const char *s, const char *needle) { return contains_ci(s, needle, true, false); }

void CBQ_AddRussian(cb_query_t *q)
{
    static const char latin[] = "f,dult;pbqrkvyjghcnea[wxio]sm'.z";
    char *out = Z_Malloc(strlen(q->query)*2 + 1);
    char *p = out;
    for (const unsigned char *s = (const unsigned char *)q->query; *s; s++) {
        if (*s >= 128) { Z_Free(out); return; }
        const char *at = strchr(latin, Q_tolower(*s));
        int cp = at ? 0x430 + (int)(at-latin) : *s == 96 ? 0x451 : 0;
        if (cp) { *p++ = 0xc0 | (cp >> 6); *p++ = 0x80 | (cp & 63); }
        else *p++ = *s;
    }
    *p = 0;
    cbq_add(q,out);
    Z_Free(out);
}
