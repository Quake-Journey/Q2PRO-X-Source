/*
 * Q2PRO-X cvar browser sidecar user state.
 * See cvar_browser_state.h for the architectural rationale.
 *
 * Mirrors the safe parts of demo_browser_state.c:
 *   - sidecar path baseq2/q2pro-x/cvar_browser_state.txt
 *   - versioned text format
 *   - eager save on each mutation
 *   - temp file + atomic replace
 *   - keep dirty on replace failure
 *   - info / prune console commands
 *
 * Identity: canonical cvar name. Comparison is case-insensitive
 * via Q_stricmp; cvar names are ASCII so no UTF-8 concerns.
 */

#include "client.h"
#include "cvar_browser_state.h"
#include "common/files.h"

#include <stdio.h>
#include <ctype.h>

#define CBS_PATH         "q2pro-x/cvar_browser_state.txt"
#define CBS_PATH_TMP     "q2pro-x/cvar_browser_state.txt.tmp"
#define CBS_VERSION      1
#define CBS_MAX_FAVS     2048
#define CBS_MAX_NAME     128
#define CBS_HEADER       "# Q2PRO-X cvar browser user state\n"

typedef struct {
    char **favs;            /* heap-allocated FS_CopyString'd cvar names */
    int    fav_count;
    int    fav_cap;
    bool   loaded;
    bool   dirty_save;      /* true if mutated since last save */
} cbs_state_t;

static cbs_state_t s;

/* ---- helpers ----------------------------------------------------------- */

static void cbs_clear(void)
{
    for (int i = 0; i < s.fav_count; i++)
        Z_Free(s.favs[i]);
    Z_Free(s.favs);
    s.favs = NULL;
    s.fav_count = 0;
    s.fav_cap   = 0;
}

static void cbs_grow(int need)
{
    if (need <= s.fav_cap) return;
    int cap = s.fav_cap ? s.fav_cap : 32;
    while (cap < need) cap *= 2;
    if (cap > CBS_MAX_FAVS) cap = CBS_MAX_FAVS;
    s.favs = Z_Realloc(s.favs, sizeof(char *) * cap);
    s.fav_cap = cap;
}

static int cbs_find(const char *name)
{
    if (!name || !*name) return -1;
    for (int i = 0; i < s.fav_count; i++) {
        if (s.favs[i] && !Q_stricmp(s.favs[i], name))
            return i;
    }
    return -1;
}

/* ---- parser ------------------------------------------------------------ */

/* Strip the value portion of a `tag "value"` line and copy into `out`.
 * Returns true if a balanced double-quoted string was found. Forgiving:
 * leading whitespace ignored, missing closing quote → reject the line. */
static bool cbs_parse_quoted(const char *line, const char *tag,
                             char *out, size_t outsz)
{
    while (*line && isspace((unsigned char)*line)) line++;

    size_t tag_len = strlen(tag);
    if (Q_strncasecmp(line, tag, tag_len) != 0)
        return false;
    line += tag_len;

    if (!isspace((unsigned char)*line)) return false;
    while (*line && isspace((unsigned char)*line)) line++;
    if (*line != '"') return false;
    line++;

    size_t i = 0;
    while (*line && *line != '"' && i + 1 < outsz) {
        out[i++] = *line++;
    }
    if (*line != '"') return false;
    out[i] = 0;
    return true;
}

static void cbs_load_from_disk(void)
{
    void *data = NULL;
    int len = FS_LoadFileEx(CBS_PATH, &data, FS_TYPE_REAL | FS_PATH_BASE,
                            TAG_FILESYSTEM);
    if (len <= 0 || !data) {
        if (data) FS_FreeFile(data);
        return;
    }

    char *p = (char *)data;
    char *end = p + len;
    int parsed_version = 0;
    while (p < end) {
        char *line_start = p;
        while (p < end && *p != '\n' && *p != '\r') p++;
        size_t line_len = p - line_start;
        while (p < end && (*p == '\n' || *p == '\r')) p++;

        char line[1024];
        if (line_len >= sizeof(line)) line_len = sizeof(line) - 1;
        memcpy(line, line_start, line_len);
        line[line_len] = 0;

        char *t = line;
        while (*t && isspace((unsigned char)*t)) t++;
        if (!*t || *t == '#') continue;

        if (Q_strncasecmp(t, "version", 7) == 0 &&
            isspace((unsigned char)t[7])) {
            parsed_version = atoi(t + 7);
            continue;
        }

        if (Q_strncasecmp(t, "favorite", 8) == 0) {
            char name[CBS_MAX_NAME];
            if (cbs_parse_quoted(t, "favorite", name, sizeof(name))) {
                if (s.fav_count < CBS_MAX_FAVS && cbs_find(name) < 0) {
                    cbs_grow(s.fav_count + 1);
                    s.favs[s.fav_count++] = FS_CopyString(name);
                }
            }
            continue;
        }
        /* Unknown tag — silently skip (forward-compat). */
    }

    (void)parsed_version;  /* future: gate features on min version */
    FS_FreeFile(data);
}

/* Atomic save: write to .tmp then replace. */
static void cbs_save_to_disk(void)
{
    if (!s.dirty_save) return;

    qhandle_t f;
    int r = FS_OpenFile(CBS_PATH_TMP, &f,
                        FS_MODE_WRITE | FS_PATH_BASE | FS_FLAG_TEXT);
    if (r < 0 || !f) {
        Com_DPrintf("CBS: failed to open temp file for write (%d)\n", r);
        return;
    }

    FS_FPrintf(f, CBS_HEADER);
    FS_FPrintf(f, "version %d\n", CBS_VERSION);
    for (int i = 0; i < s.fav_count; i++) {
        if (!s.favs[i] || !*s.favs[i]) continue;
        FS_FPrintf(f, "favorite \"%s\"\n", s.favs[i]);
    }
    FS_CloseFile(f);

    /* Atomic replace; same helper the demo browser uses. Keep
     * dirty_save set on failure so the next mutation / shutdown
     * drain retries the save. */
    int rep = FS_ReplaceFileEx(CBS_PATH_TMP, CBS_PATH, FS_PATH_BASE);
    if (rep < 0) {
        Com_DPrintf("CBS: atomic replace failed (%d) — keeping dirty\n", rep);
        return;
    }

    s.dirty_save = false;
}

/* ---- console commands -------------------------------------------------- */

static void CBS_FavoritesInfo_f(void)
{
    CBS_EnsureLoaded();
    Com_Printf("--- Cvar browser favorites ---\n");
    Com_Printf("  count: %d\n", s.fav_count);
    Com_Printf("  file:  baseq2/" CBS_PATH "\n");
    int show = s.fav_count;
    if (show > 32) show = 32;
    for (int i = 0; i < show; i++)
        Com_Printf("  [%2d] %s\n", i, s.favs[i] ? s.favs[i] : "(null)");
    if (s.fav_count > show)
        Com_Printf("  ... %d more\n", s.fav_count - show);
}

static void CBS_FavoritesPrune_f(void)
{
    int removed = CBS_PruneMissingFavorites();
    Com_Printf("Pruned %d missing favorite(s).\n", removed);
}

/* ---- public API -------------------------------------------------------- */

void CBS_Init(void)
{
    memset(&s, 0, sizeof(s));
    Cmd_AddCommand("cvar_browser_favorites_info",  CBS_FavoritesInfo_f);
    Cmd_AddCommand("cvar_browser_favorites_prune", CBS_FavoritesPrune_f);
}

void CBS_Shutdown(void)
{
    if (s.dirty_save)
        cbs_save_to_disk();
    Cmd_RemoveCommand("cvar_browser_favorites_info");
    Cmd_RemoveCommand("cvar_browser_favorites_prune");
    cbs_clear();
    memset(&s, 0, sizeof(s));
}

void CBS_EnsureLoaded(void)
{
    if (s.loaded) return;
    cbs_load_from_disk();
    s.loaded = true;
}

void CBS_MarkDirty(void)
{
    s.loaded = false;
}

bool CBS_IsFavorite(const char *name)
{
    CBS_EnsureLoaded();
    return cbs_find(name) >= 0;
}

void CBS_SetFavorite(const char *name, bool favorite)
{
    if (!name || !*name) return;
    CBS_EnsureLoaded();
    int idx = cbs_find(name);
    if (favorite) {
        if (idx >= 0) return;  /* already a favorite */
        if (s.fav_count >= CBS_MAX_FAVS) {
            Com_DPrintf("CBS: favorite cap reached (%d), refusing\n",
                        CBS_MAX_FAVS);
            return;
        }
        cbs_grow(s.fav_count + 1);
        s.favs[s.fav_count++] = FS_CopyString(name);
        s.dirty_save = true;
    } else {
        if (idx < 0) return;
        Z_Free(s.favs[idx]);
        for (int i = idx; i < s.fav_count - 1; i++)
            s.favs[i] = s.favs[i + 1];
        s.fav_count--;
        s.dirty_save = true;
    }
    /* Eager save — favorite mutations are rare and small. */
    cbs_save_to_disk();
}

void CBS_ToggleFavorite(const char *name)
{
    CBS_SetFavorite(name, !CBS_IsFavorite(name));
}

int CBS_FavoriteCount(void)
{
    CBS_EnsureLoaded();
    return s.fav_count;
}

const char *CBS_FavoriteAt(int idx)
{
    CBS_EnsureLoaded();
    if (idx < 0 || idx >= s.fav_count) return NULL;
    return s.favs[idx];
}

int CBS_PruneMissingFavorites(void)
{
    CBS_EnsureLoaded();
    int removed = 0;

    /* Walk backwards so removals don't shift indices ahead. */
    for (int i = s.fav_count - 1; i >= 0; i--) {
        const char *n = s.favs[i];
        if (!n || !*n) continue;
        cvar_t *v = Cvar_FindVar(n);
        if (!v) {
            Z_Free(s.favs[i]);
            for (int k = i; k < s.fav_count - 1; k++)
                s.favs[k] = s.favs[k + 1];
            s.fav_count--;
            removed++;
        }
    }
    if (removed > 0) {
        s.dirty_save = true;
        cbs_save_to_disk();
    }
    return removed;
}
