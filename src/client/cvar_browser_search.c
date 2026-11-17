#include "client.h"
#include "cvar_browser_search.h"
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

static char *query;
static char **alternates;
static int count;

void CBQ_Clear(void)
{
    for (int i = 0; i < count; i++) Z_Free(alternates[i]);
    Z_Free(alternates); Z_Free(query);
    alternates = NULL; query = NULL; count = 0;
}

int CBQ_Count(void) { return count; }
const char *CBQ_At(int index) { return alternates[index]; }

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

static void cbq_add(const char *text)
{
    if (!strcmp(text, query)) return;
    for (int i = 0; i < count; i++)
        if (!strcmp(text, alternates[i])) return;
    alternates = Z_Realloc(alternates, (count + 1) * sizeof(*alternates));
    alternates[count++] = Z_CopyString(text);
}

void CBQ_Build(const char *text)
{
    if (query && !strcmp(query, text)) return;
    CBQ_Clear();
    query = Z_CopyString(text);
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
        cbq_add(out);
    }
#ifdef _WIN32
    Z_Free(layouts);
#endif
    Z_Free(out);
}
