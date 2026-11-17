/*
 * Q2PRO-X demo browser sidecar user state.
 * See demo_browser_state.h for the architectural rationale.
 */

#include "client.h"
#include "demo_browser_state.h"
#include "demo_index.h"
#include "common/files.h"

#include <stdio.h>
#include <ctype.h>

#define DBS_PATH         "q2pro-x/demo_browser_state.txt"
#define DBS_PATH_TMP     "q2pro-x/demo_browser_state.txt.tmp"
#define DBS_VERSION      1
#define DBS_MAX_FAVS     2048
#define DBS_HEADER       "# Q2PRO-X demo browser user state\n"

typedef struct {
    char **favs;            /* heap-allocated FS_CopyString'd paths */
    int    fav_count;
    int    fav_cap;
    unsigned revision;
    bool   loaded;
    bool   dirty_save;      /* true if mutated since last save */
} dbs_state_t;

static dbs_state_t s;

/* ---- helpers ----------------------------------------------------------- */

static void dbs_clear(void)
{
    for (int i = 0; i < s.fav_count; i++)
        Z_Free(s.favs[i]);
    Z_Free(s.favs);
    s.favs = NULL;
    s.fav_count = 0;
    s.fav_cap   = 0;
}

static void dbs_grow(int need)
{
    if (need <= s.fav_cap) return;
    int cap = s.fav_cap ? s.fav_cap : 32;
    while (cap < need) cap *= 2;
    if (cap > DBS_MAX_FAVS) cap = DBS_MAX_FAVS;
    s.favs = Z_Realloc(s.favs, sizeof(char *) * cap);
    s.fav_cap = cap;
}

static int dbs_find(const char *path)
{
    if (!path || !*path) return -1;
    for (int i = 0; i < s.fav_count; i++) {
        if (s.favs[i] && !FS_pathcmp(s.favs[i], path))
            return i;
    }
    return -1;
}

/* ---- parser ------------------------------------------------------------ */

/* Strip the value portion of a `tag "value"` line and copy into `out`.
 * Returns true if a balanced double-quoted string was found. Forgiving:
 * leading whitespace ignored, missing closing quote → reject the line. */
static bool dbs_parse_quoted(const char *line, const char *tag,
                             char *out, size_t outsz)
{
    /* Skip leading whitespace. */
    while (*line && isspace((unsigned char)*line)) line++;

    /* Match tag literally (case-insensitive). */
    size_t tag_len = strlen(tag);
    if (Q_strncasecmp(line, tag, tag_len) != 0)
        return false;
    line += tag_len;

    /* Require whitespace then opening quote. */
    if (!isspace((unsigned char)*line)) return false;
    while (*line && isspace((unsigned char)*line)) line++;
    if (*line != '"') return false;
    line++;

    /* Copy until closing quote — no escape sequences supported (paths
     * cannot legitimately contain double quotes on any sane filesystem). */
    size_t i = 0;
    while (*line && *line != '"' && i + 1 < outsz) {
        out[i++] = *line++;
    }
    if (*line != '"') return false;
    out[i] = 0;
    return true;
}

static void dbs_load_from_disk(void)
{
    void *data = NULL;
    int len = FS_LoadFileEx(DBS_PATH, &data, FS_TYPE_REAL | FS_PATH_BASE,
                            TAG_FILESYSTEM);
    if (len <= 0 || !data) {
        /* No file yet, or unreadable — empty state is fine. */
        if (data) FS_FreeFile(data);
        return;
    }

    /* Walk lines (handle CR/LF gracefully). */
    char *p = (char *)data;
    char *end = p + len;
    int parsed_version = 0;
    while (p < end) {
        char *line_start = p;
        while (p < end && *p != '\n' && *p != '\r') p++;
        size_t line_len = p - line_start;
        /* Consume CR/LF. */
        while (p < end && (*p == '\n' || *p == '\r')) p++;

        /* Make a NUL-terminated buffer for parsing. */
        char line[1024];
        if (line_len >= sizeof(line)) line_len = sizeof(line) - 1;
        memcpy(line, line_start, line_len);
        line[line_len] = 0;

        /* Skip blank lines and comments. */
        char *t = line;
        while (*t && isspace((unsigned char)*t)) t++;
        if (!*t || *t == '#') continue;

        /* version <N>  — informational; tolerate unknown values. */
        if (Q_strncasecmp(t, "version", 7) == 0 &&
            isspace((unsigned char)t[7])) {
            parsed_version = atoi(t + 7);
            continue;
        }

        /* favorite "<path>" */
        if (Q_strncasecmp(t, "favorite", 8) == 0) {
            char path[MAX_OSPATH];
            if (dbs_parse_quoted(t, "favorite", path, sizeof(path))) {
                if (s.fav_count < DBS_MAX_FAVS && dbs_find(path) < 0) {
                    dbs_grow(s.fav_count + 1);
                    s.favs[s.fav_count++] = FS_CopyString(path);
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
static void dbs_save_to_disk(void)
{
    if (!s.dirty_save) return;

    qhandle_t f;
    int r = FS_OpenFile(DBS_PATH_TMP, &f,
                        FS_MODE_WRITE | FS_PATH_BASE | FS_FLAG_TEXT);
    if (r < 0 || !f) {
        Com_DPrintf("DBS: failed to open temp file for write (%d)\n", r);
        return;
    }

    FS_FPrintf(f, DBS_HEADER);
    FS_FPrintf(f, "version %d\n", DBS_VERSION);
    for (int i = 0; i < s.fav_count; i++) {
        if (!s.favs[i] || !*s.favs[i]) continue;
        /* Forward slash, raw bytes — exactly as stored at runtime. */
        FS_FPrintf(f, "favorite \"%s\"\n", s.favs[i]);
    }
    FS_CloseFile(f);

    /* Atomic replace; the existing helper covers Windows MoveFileEx
     * with replace-existing and POSIX rename, without a synchronous
     * storage flush on the UI thread. Use the
     * `Ex` variant with FS_PATH_BASE so both source and destination
     * resolve under baseq2/, not the current mod's gamedir.
     *
     * Q2PRO-X 2026-04-26: keep `dirty_save` set if the replace fails.
     * Previously this function unconditionally cleared the flag, so a
     * transient replace failure (file locked by AV scanner, drive
     * write error) silently dropped the user's pending favorite
     * mutation — Q2PROX_Shutdown would never retry the save.
     * Bailing out before the flag-clear means the next favorite
     * mutation, the next periodic flush, or the shutdown drain will
     * try again. */
    int rep = FS_ReplaceFileEx(DBS_PATH_TMP, DBS_PATH, FS_PATH_BASE);
    if (rep < 0) {
        Com_DPrintf("DBS: atomic replace failed (%d) — keeping dirty\n", rep);
        return;
    }

    s.dirty_save = false;
}

/* ---- console commands -------------------------------------------------- */

static void DBS_FavoritesInfo_f(void)
{
    DBS_EnsureLoaded();
    Com_Printf("--- Demo browser favorites ---\n");
    Com_Printf("  count: %d\n", s.fav_count);
    Com_Printf("  file:  baseq2/" DBS_PATH "\n");
    int show = s.fav_count;
    if (show > 32) show = 32;
    for (int i = 0; i < show; i++)
        Com_Printf("  [%2d] %s\n", i, s.favs[i] ? s.favs[i] : "(null)");
    if (s.fav_count > show)
        Com_Printf("  ... %d more\n", s.fav_count - show);
}

static void DBS_FavoritesPrune_f(void)
{
    int removed = DBS_PruneMissingFavorites();
    Com_Printf("Pruned %d missing favorite(s).\n", removed);
}

/* ---- public API -------------------------------------------------------- */

void DBS_Init(void)
{
    memset(&s, 0, sizeof(s));
    Cmd_AddCommand("demo_browser_favorites_info",  DBS_FavoritesInfo_f);
    Cmd_AddCommand("demo_browser_favorites_prune", DBS_FavoritesPrune_f);
}

void DBS_Shutdown(void)
{
    /* Save any pending mutation before tearing down. */
    if (s.dirty_save)
        dbs_save_to_disk();
    Cmd_RemoveCommand("demo_browser_favorites_info");
    Cmd_RemoveCommand("demo_browser_favorites_prune");
    dbs_clear();
    memset(&s, 0, sizeof(s));
}

void DBS_EnsureLoaded(void)
{
    if (!s.loaded) {
        dbs_load_from_disk();
        s.revision = 0;
        s.loaded = true;
    }
    if (s.revision == DI_Revision()) return;
    s.revision = DI_Revision();
    // Preserve legacy favorites when the catalog gains source-qualified keys.
    // Resolve in memory; only an explicit favorite edit writes the sidecar.
    for (int i = 0; i < s.fav_count; i++) {
        const char *p = DI_ResolveLegacyPath(s.favs[i]);
        if (p != s.favs[i]) {
            char *copy = FS_CopyString(p);
            Z_Free(s.favs[i]);
            s.favs[i] = copy;
        }
    }
}

void DBS_MarkDirty(void)
{
    s.loaded = false;
}

bool DBS_IsFavorite(const char *path)
{
    DBS_EnsureLoaded();
    return dbs_find(path) >= 0;
}

void DBS_SetFavorite(const char *path, bool favorite)
{
    if (!path || !*path) return;
    DBS_EnsureLoaded();
    int idx = dbs_find(path);
    if (favorite) {
        if (idx >= 0) return;  /* already a favorite */
        if (s.fav_count >= DBS_MAX_FAVS) {
            Com_DPrintf("DBS: favorite cap reached (%d), refusing\n",
                        DBS_MAX_FAVS);
            return;
        }
        dbs_grow(s.fav_count + 1);
        s.favs[s.fav_count++] = FS_CopyString(path);
        s.dirty_save = true;
    } else {
        if (idx < 0) return;
        Z_Free(s.favs[idx]);
        for (int i = idx; i < s.fav_count - 1; i++)
            s.favs[i] = s.favs[i + 1];
        s.fav_count--;
        s.dirty_save = true;
    }
    /* Save eagerly — the operation is rare (user-driven) and small,
     * and the next demo-browser session would otherwise have to
     * remember the dirty bit. Eager save also means atomic on-disk
     * state matches in-memory state at every prompt. */
    dbs_save_to_disk();
}

void DBS_ToggleFavorite(const char *path)
{
    DBS_SetFavorite(path, !DBS_IsFavorite(path));
}

int DBS_FavoriteCount(void)
{
    DBS_EnsureLoaded();
    return s.fav_count;
}

const char *DBS_FavoriteAt(int idx)
{
    DBS_EnsureLoaded();
    if (idx < 0 || idx >= s.fav_count) return NULL;
    return s.favs[idx];
}

int DBS_PruneMissingFavorites(void)
{
    DI_EnsureLoaded();
    DBS_EnsureLoaded();
    int total = DI_EntryCount();
    int removed = 0;

    /* Walk backwards so removals don't shift indices ahead. */
    for (int i = s.fav_count - 1; i >= 0; i--) {
        const char *p = s.favs[i];
        if (!p || !*p) continue;
        bool found = false;
        for (int j = 0; j < total; j++) {
            const di_entry_t *e = DI_GetEntry(j);
            if (e && e->path && !FS_pathcmp(e->path, p)) {
                found = true;
                break;
            }
        }
        if (!found) {
            Z_Free(s.favs[i]);
            for (int k = i; k < s.fav_count - 1; k++)
                s.favs[k] = s.favs[k + 1];
            s.fav_count--;
            removed++;
        }
    }
    if (removed > 0) {
        s.dirty_save = true;
        dbs_save_to_disk();
    }
    return removed;
}
