/*
 * Q2PRO-X demo index — Demo Browser projection over the Demo Library Module.
 *
 * This file used to BE the index: it owned two `FS_ListFiles` passes, a
 * line-oriented text cache opened with FS_PATH_GAME (which is why the release
 * tree grew five overlapping `demo_index.txt` copies), a `(path,size,mtime)`
 * reuse key that could not tell `baseq2/demos/foo.dm2` from
 * `openffa/demos/foo.dm2`, and a fully synchronous rebuild on the main
 * thread.
 *
 * All of that now lives in `demo_library.c`.  What remains here is the
 * Browser's read-only PROJECTION: the accepted `di_entry_t` shape, built from
 * the one immutable all-mod snapshot, with exact physical-source keys.
 * `demo_browser.c` talks only to DI_*.
 *
 * There is exactly one discovery pipeline and one analysis cache.  Nothing in
 * this file opens a demo, walks a directory or writes a cache.
 */

#include "client.h"
#include "demo_index.h"
#include "client/demo_library.h"

/* ------------------------------------------------------------------ */
/* Cvars                                                               */
/* ------------------------------------------------------------------ */

static cvar_t *cl_demo_index_autoscan;

/* ------------------------------------------------------------------ */
/* Projection state                                                    */
/* ------------------------------------------------------------------ */

static di_entry_t *di_entries;
static int         di_count;
static int         di_capacity;
static bool        di_loaded;
static unsigned    di_revision;
static unsigned    di_projected_generation = (unsigned)-1;
static bool        di_projection_dirty = true;

/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */

static char *di_dup(const char *s)
{
    if (!s) s = "";
    size_t n = strlen(s);
    char *p = Z_Malloc(n + 1);
    memcpy(p, s, n + 1);
    return p;
}

static void di_free_entry(di_entry_t *e)
{
    Z_Free(e->path);
    Z_Free(e->source_mod);
    Z_Free(e->filename);
    Z_Free(e->display_filename);
    Z_Free(e->display_path);
    Z_Free(e->map);
    Z_Free(e->pov);
    Z_Free(e->mod);
    Z_Free(e->players);
    Z_Free(e->maps);
    Z_Free(e->mods);
    Z_Free(e->pov_keys);
    memset(e, 0, sizeof(*e));
}

static void di_clear_entries(void)
{
    for (int i = 0; i < di_count; i++)
        di_free_entry(&di_entries[i]);
    di_count = 0;
}

static void di_reserve(int needed)
{
    if (needed <= di_capacity)
        return;
    int cap = di_capacity ? di_capacity : 128;
    while (cap < needed)
        cap *= 2;
    di_entries = Z_Realloc(di_entries, cap * sizeof(di_entries[0]));
    memset(di_entries + di_capacity, 0,
           (cap - di_capacity) * sizeof(di_entries[0]));
    di_capacity = cap;
}

static di_type_t di_type_from_path(const char *path)
{
    switch (DLI_TypeFromPath(path)) {
    case DLI_TYPE_DM2:  return DI_TYPE_DM2;
    case DLI_TYPE_MVD2: return DI_TYPE_MVD2;
    default:            return DI_TYPE_UNKNOWN;
    }
}

const char *DI_TypeLabel(di_type_t t)
{
    switch (t) {
    case DI_TYPE_DM2:  return "dm2";
    case DI_TYPE_MVD2: return "mvd2";
    default:           return "?";
    }
}

di_type_t DI_TypeFromPath(const char *path)
{
    return di_type_from_path(path);
}

void DI_MakeDisplayLabel(char *dst, size_t dst_size, const char *src)
{
    static const char hex[] = "0123456789ABCDEF";
    if (!dst_size) return;
    if (!src) { dst[0] = 0; return; }

    size_t o = 0;
    for (size_t i = 0; src[i]; i++) {
        unsigned char b = (unsigned char)src[i];
        if ((b >= 0x20 && b <= 0x7E) || b >= 0x80) {
            if (o + 1 >= dst_size) break;
            dst[o++] = (char)b;
        } else {
            if (o + 5 > dst_size) break;
            dst[o++] = '\\';
            dst[o++] = 'x';
            dst[o++] = hex[(b >> 4) & 0xF];
            dst[o++] = hex[b & 0xF];
        }
    }
    dst[o] = 0;
}

/* ------------------------------------------------------------------ */
/* Projection build                                                    */
/* ------------------------------------------------------------------ */

static unsigned di_flags_from(const dli_file_t *f)
{
    unsigned flags = 0;
    if (f->flags & DLI_F_BROKEN)  flags |= DI_FLAG_BROKEN;
    if (f->flags & DLI_F_PARTIAL) flags |= DI_FLAG_PARTIAL;
    if (f->flags & DLI_F_PACKED)  flags |= DI_FLAG_PACKED;
    if (f->type == DLI_TYPE_MVD2) flags |= DI_FLAG_MVD;
    return flags;
}

static bool di_build_projection(void)
{
    const dli_snapshot_t *s = DLI_GetSnapshot();

    if (!di_projection_dirty && s->generation == di_projected_generation)
        return false;

    di_clear_entries();

    for (int i = 0; i < s->num_files; i++) {
        const dli_file_t *f = &s->files[i];

        char source[MAX_OSPATH];
        if (f->root_id < 0 || f->root_id >= s->num_roots ||
            !FS_DemoSourcePath(source, sizeof(source), s->roots[f->root_id].home,
                              f->game_dir, f->rel_path))
            continue;

        di_reserve(di_count + 1);
        di_entry_t *e = &di_entries[di_count++];
        memset(e, 0, sizeof(*e));

        /* Raw path bytes stay byte-exact for engine I/O; the display strings
         * are the sanitised UI-only forms.  Same contract as before. */
        e->path             = di_dup(source);
        e->source_mod       = di_dup(f->game_dir);
        e->filename         = di_dup(f->filename);
        char display[MAX_OSPATH * 4];
        DI_MakeDisplayLabel(display, sizeof(display), source + 6);
        e->display_path     = di_dup(display);
        e->display_filename = di_dup(f->display_filename);
        e->map              = di_dup(f->map);
        e->pov              = di_dup(f->pov);
        e->mod              = di_dup(f->mod);
        e->players          = di_dup(f->players);
        e->maps             = di_dup(f->maps);
        e->mods             = di_dup(f->mods);
        e->pov_keys         = di_dup(f->pov_keys);
        e->segment_count    = f->segment_count > 0 ? f->segment_count : 1;
        e->size             = f->size;
        e->mtime            = f->mtime;
        e->type             = di_type_from_path(f->rel_path);
        e->flags            = di_flags_from(f);
    }

    di_projected_generation = s->generation;
    di_projection_dirty     = false;
    di_loaded               = true;
    di_revision++;
    return true;
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

int DI_EntryCount(void)
{
    if (!di_loaded) di_build_projection();
    return di_count;
}

const di_entry_t *DI_GetEntry(int index)
{
    if (!di_loaded) di_build_projection();
    if (index < 0 || index >= di_count)
        return NULL;
    return &di_entries[index];
}

bool DI_IsRebuilding(void)
{
    return DLI_IsBusy();
}

bool DI_EnsureLoaded(void)
{
    return di_build_projection();
}

void DI_BrowserOpened(void)
{
    DI_EnsureLoaded();
    // Once per open, never once per draw. Empty libraries must not spin the
    // worker forever; nonempty libraries must still discover newly copied files.
    if (cl_demo_index_autoscan && cl_demo_index_autoscan->integer)
        DLI_RequestRefresh(DLI_REASON_BROWSER, false);
}

unsigned DI_Revision(void) { return di_revision; }

const char *DI_ResolveLegacyPath(const char *path)
{
    if (!path || path[0] == '@') return path;
    const char *best = NULL;
    int best_rank = -1;
    const char *active = FS_ActiveGame();
    if (!*active) active = BASEGAME;
    for (int i = 0; i < di_count; i++) {
        const di_entry_t *e = &di_entries[i];
        const char *qualified = e->path + 6;
        const char *relative = strchr(qualified, '/');
        bool exact_mod = !FS_pathcmp(qualified, path);
        if (!relative || (!exact_mod && FS_pathcmp(relative + 1, path))) continue;
        int rank = exact_mod ? 8 : !Q_stricmp(e->source_mod, active) ? 4 :
                                  !Q_stricmp(e->source_mod, BASEGAME) ? 2 : 0;
        if (e->path[1] == 'h') rank++;
        if (rank > best_rank) { best = e->path; best_rank = rank; }
    }
    return best ? best : path;
}

const di_entry_t *DI_FindEntryByPath(const char *path)
{
    if (!path || !*path) return NULL;
    path = DI_ResolveLegacyPath(path);
    for (int i = 0; i < di_count; i++)
        if (!FS_pathcmp(di_entries[i].path, path)) return &di_entries[i];
    return NULL;
}

void DI_Rebuild(void)
{
    DLI_RequestRefresh(DLI_REASON_BROWSER | DLI_REASON_REBUILD_ALL, true);
    di_projection_dirty = true;
    Com_Printf("demo_index: full rebuild requested (Demo Library worker; the "
               "main thread is not blocked).\n");
}

void DI_Refresh(void)
{
    DLI_RequestRefresh(DLI_REASON_BROWSER, false);
    di_projection_dirty = true;
    Com_Printf("demo_index: incremental refresh requested (Demo Library "
               "worker; the main thread is not blocked).\n");
}

/* Build a comma-joined list from the live client's clientinfo slots. */
static void di_players_from_live(char *out, size_t outsz)
{
    out[0] = 0;
    size_t used = 0;
    for (int i = 0; i < MAX_CLIENTS; i++) {
        const char *n = cl.clientinfo[i].name;
        if (!n || !*n) continue;
        size_t nl  = strlen(n);
        size_t add = nl + (used ? 1 : 0);
        if (used + add + 1 >= outsz) break;
        if (used)
            out[used++] = ',';
        memcpy(out + used, n, nl);
        used += nl;
        out[used] = 0;
    }
}

void DI_TryRefreshPartialFromLive(const char *path)
{
    /* Unchanged behaviour for the user: a demo whose one-shot metadata scan
     * came back partial gets its map / mod / players filled in from live
     * playback state.  The upgrade now lands in the Browser projection only;
     * persistence comes from the next Demo Library refresh, which re-decodes
     * the file in full rather than trusting a live-state patch.  That is the
     * honest direction: live client state is evidence about THIS playback,
     * not about the recorded stream. */
    if (!path || !*path)
        return;

    di_build_projection();

    di_entry_t *e = (di_entry_t *)DI_FindEntryByPath(path);
    if (!e) return;
    if (!(e->flags & DI_FLAG_PARTIAL)) return;
    if (e->flags & DI_FLAG_BROKEN) return;

    bool changed = false;

    if ((!e->map || !e->map[0]) && cl.mapname[0]) {
        Z_Free(e->map);
        e->map = di_dup(cl.mapname);
        changed = true;
    }

    if (!e->mod || !e->mod[0]) {
        cvar_t *fs_game_var = Cvar_FindVar("fs_game");
        if (fs_game_var && fs_game_var->string && fs_game_var->string[0]) {
            Z_Free(e->mod);
            e->mod = di_dup(fs_game_var->string);
            changed = true;
        }
    }

    if (!e->players || !e->players[0]) {
        char buf[1024];
        di_players_from_live(buf, sizeof(buf));
        if (buf[0]) {
            Z_Free(e->players);
            e->players = di_dup(buf);
            changed = true;
        }
    }

    if (!changed)
        return;

    if ((e->map && e->map[0]) && (e->players && e->players[0]))
        e->flags &= ~DI_FLAG_PARTIAL;
}

/* ------------------------------------------------------------------ */
/* Commands                                                            */
/* ------------------------------------------------------------------ */

static void DI_Rebuild_f(void)
{
    DI_Rebuild();
}

static void DI_Refresh_f(void)
{
    DI_Refresh();
}

static const cmdreg_t di_cmds[] = {
    { "demo_index_rebuild", DI_Rebuild_f },
    { "demo_index_refresh", DI_Refresh_f },
    { NULL }
};

/* ------------------------------------------------------------------ */
/* Init / shutdown                                                     */
/* ------------------------------------------------------------------ */

void DI_Init(void)
{
    cl_demo_index_autoscan = Cvar_Get("cl_demo_index_autoscan", "1",
                                      CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    Cmd_Register(di_cmds);
}

void DI_Shutdown(void)
{
    Cmd_Deregister(di_cmds);
    di_clear_entries();
    Z_Free(di_entries);
    di_entries  = NULL;
    di_capacity = 0;
    di_loaded   = false;
    di_projection_dirty = true;
    di_projected_generation = (unsigned)-1;
}
