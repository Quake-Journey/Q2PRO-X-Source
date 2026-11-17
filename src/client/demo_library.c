/*
 * Q2PRO-X 1.5 — Demo Library Index Module.
 *
 * See inc/client/demo_library.h for the Interface and the vocabulary.
 *
 * This file owns everything the consumers are forbidden to do themselves:
 * physical source discovery, file identity, the one persistent cache, the one
 * serial worker, cancellation, and publication of the one immutable snapshot.
 *
 * Two invariants are worth stating where the code lives, because breaking
 * either one is what the pre-existing implementation actually did:
 *
 *   ONE CACHE.  The v2 text index was opened with FS_PATH_GAME, so the
 *   release tree grew five overlapping copies (3ZB2, baseq2, openffa,
 *   opentdm, rogue).  v3 is opened and replaced through FS_PATH_BASE and is
 *   therefore genuinely global.  `demo_browser_state.txt` stays separate: it
 *   is user intent, not analysis.
 *
 *   ONE WALK.  Discovery happens exactly once per generation, inside the
 *   worker, and everything else — the Browser projection, the Game Statistics
 *   overlay, the Intro card projection — is a query over the published
 *   snapshot.  `game_stats_info` reports the walk counters so this is a
 *   measured fact rather than a promise.
 *
 * Thread rules:
 *   worker thread  raw stdio, malloc/free, the offline decoder, the fact
 *                  builder, pure source-path helpers and private-stdio archive
 *                  visits. Never engine handles, Z_*, Cvar_*, console, renderer.
 *   main thread    everything else, including the cache file replace, which
 *                  deliberately goes through the engine's atomic-replace seam.
 */

#include "client.h"
#include "shared/platform.h"
#include "client/demo_library.h"
#include "game_stats_intro.h"
#include "client/demo_match_facts.h"
#include "client/demo_offline_decoder.h"
#include "system/pthread.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#include <io.h>
#include <windows.h>
#else
#include <dirent.h>
#endif

/* ------------------------------------------------------------------ */
/* Cvars owned by the Module                                           */
/* ------------------------------------------------------------------ */

cvar_t *cl_game_stats_auto;
cvar_t *cl_game_stats_days;
cvar_t *cl_game_stats_min_size_kb;
cvar_t *cl_game_stats_names;
cvar_t *cl_game_stats_intro;
cvar_t *cl_game_stats_intro_greeting;
cvar_t *cl_game_stats_intro_last_game;
cvar_t *cl_game_stats_intro_matches;
cvar_t *cl_game_stats_intro_results;
cvar_t *cl_game_stats_intro_combat;
cvar_t *cl_game_stats_intro_kill_weapon;
cvar_t *cl_game_stats_intro_death_weapon;
cvar_t *cl_game_stats_intro_items;
cvar_t *cl_game_stats_intro_map;
cvar_t *cl_game_stats_intro_mod;
cvar_t *cl_game_stats_intro_opponent;
cvar_t *cl_game_stats_debug;

/* ------------------------------------------------------------------ */
/* Candidate (worker-owned, mutable) and snapshot (published, immutable) */
/* ------------------------------------------------------------------ */

typedef struct {
    dli_root_t      *roots;
    dli_file_t      *files;
    dli_segment_t   *segments;
    dli_epoch_t     *epochs;
    dli_track_t     *tracks;
    dli_part_t      *parts;
    dli_board_row_t  *board_rows;
    dli_weapon_fact_t *weapon_facts;
    dli_pickup_fact_t *pickup_facts;
    int              num_roots, cap_roots;
    int              num_files, cap_files;
    int              num_segments, cap_segments;
    int              num_epochs, cap_epochs;
    int              num_tracks, cap_tracks;
    int              num_parts, cap_parts;
    int              num_board_rows, cap_board_rows;
    int              num_weapon_facts, cap_weapon_facts;
    int              num_pickup_facts, cap_pickup_facts;
} dli_store_t;

typedef struct {
    dli_snapshot_t   pub;
    dli_store_t      store;
} dli_generation_t;

/* ------------------------------------------------------------------ */
/* Module state                                                        */
/* ------------------------------------------------------------------ */

typedef struct {
    char        os_path[MAX_OSPATH];
    bool        home;
} dli_job_root_t;

typedef struct {
    dli_job_root_t  roots[DLI_MAX_ROOTS];
    int             num_roots;
    char            active_game[MAX_QPATH];
    char            base_game[MAX_QPATH];
    int64_t         cutoff;
    int             window_days;
    unsigned        reasons;
    bool            force;
    unsigned        generation;
} dli_job_t;

static struct {
    bool                initialized;
    bool                worker_running;
    pthread_t           worker;
    pthread_mutex_t     lock;
    pthread_cond_t      cond;

    /* Guarded by `lock`. */
    bool                job_pending;
    bool                terminate;
    bool                cancel;
    dli_job_t           job;
    dli_progress_t      progress;
    dli_generation_t   *completed;      /* worker -> main handoff */
    unsigned            completed_generation;
    char                worker_log[1024];

    /* Cancellation token.  `volatile` is not synchronization: the main and
     * worker threads would race, and a worker that cleared the flag could
     * swallow a request issued a microsecond earlier.  Instead every job
     * carries a generation and this atomic holds the highest generation that
     * has been cancelled.  It is monotonic, never cleared by the worker, and
     * a newly issued job simply has a higher generation. */
    atomic_uint         cancel_generation;
    atomic_uint         query_count;
    atomic_uint         join_count;
    dli_fault_t         injected_fault;

    /* Main thread only. */
    dli_generation_t   *current;
    dli_generation_t   *retiring;
    unsigned            next_generation;
    bool                request_queued;
    unsigned            queued_reasons;
    bool                queued_force;
    bool                legacy_cleaned;
    int                 legacy_seen;
    int                 legacy_removed;
    bool                cache_dirty;
    bool                pending_publish;

    /* Prepared Intro projection.  Computed at a main-thread module stage
     * when the snapshot generation, the current name or the date window
     * changes; the Intro draw path only copies it. */
    dli_intro_projection_t intro_proj;
    unsigned            intro_proj_generation;
    char                intro_proj_name[DLI_NAME_SIZE * 4];
    int                 intro_proj_days;
    bool                intro_proj_ready;
} dli;

static const dli_snapshot_t dli_empty_snapshot;

/* Forward: the cancellation predicate is used by the directory walkers,
 * which are defined before the worker context. */
static bool dli_job_cancelled(unsigned generation);

/* ------------------------------------------------------------------ */
/* Tiny helpers                                                        */
/* ------------------------------------------------------------------ */

static char *dli_strdup(const char *s)
{
    if (!s) s = "";
    size_t n = strlen(s) + 1;
    char *p = malloc(n);
    if (p)
        memcpy(p, s, n);
    return p;
}

static void dli_free_str(char **p)
{
    free(*p);
    *p = NULL;
}

#define DLI_GROW(store, field, cap_field, type)                             \
    do {                                                                    \
        if ((store)->field##_used >= (store)->cap_field) {                  \
            int _n = (store)->cap_field ? (store)->cap_field * 2 : 64;      \
            type *_p = realloc((store)->field, _n * sizeof(type));          \
            if (!_p) return false;                                          \
            (store)->field = _p;                                            \
            (store)->cap_field = _n;                                        \
        }                                                                   \
    } while (0)

static bool dli_reserve(void **arr, int *cap, int need, size_t esz)
{
    if (need <= *cap)
        return true;
    int n = *cap ? *cap : 64;
    while (n < need) {
        if (n > (1 << 28) / (int)esz)
            return false;
        n *= 2;
    }
    void *p = realloc(*arr, (size_t)n * esz);
    if (!p)
        return false;
    memset((char *)p + (size_t)*cap * esz, 0, (size_t)(n - *cap) * esz);
    *arr = p;
    *cap = n;
    return true;
}

static void dli_store_free(dli_store_t *st)
{
    for (int i = 0; i < st->num_roots; i++)
        dli_free_str(&st->roots[i].os_path);
    for (int i = 0; i < st->num_files; i++) {
        dli_file_t *f = &st->files[i];
        dli_free_str(&f->game_dir);
        dli_free_str(&f->rel_path);
        dli_free_str(&f->os_path);
        dli_free_str(&f->vfs_path);
        dli_free_str(&f->filename);
        dli_free_str(&f->display_path);
        dli_free_str(&f->display_filename);
        dli_free_str(&f->map);
        dli_free_str(&f->pov);
        dli_free_str(&f->mod);
        dli_free_str(&f->players);
        dli_free_str(&f->maps);
        dli_free_str(&f->mods);
        dli_free_str(&f->pov_keys);
    }
    free(st->roots);
    free(st->files);
    free(st->segments);
    free(st->epochs);
    free(st->tracks);
    free(st->parts);
    free(st->board_rows);
    free(st->weapon_facts);
    free(st->pickup_facts);
    memset(st, 0, sizeof(*st));
}

static bool dli_copy_part_facts(dli_store_t *dst, dli_part_t *dp,
                                const dli_part_t *sp,
                                const dli_weapon_fact_t *src_weapons,
                                int num_src_weapons,
                                const dli_pickup_fact_t *src_pickups,
                                int num_src_pickups)
{
    dp->first_weapon_fact = -1;
    dp->first_pickup_fact = -1;

    int guard = 0;
    for (int i = sp->first_weapon_fact;
         i >= 0 && src_weapons && guard++ <= num_src_weapons;
         i = src_weapons[i].next) {
        if (i >= num_src_weapons)
            break;
        if (!dli_reserve((void **)&dst->weapon_facts, &dst->cap_weapon_facts,
                         dst->num_weapon_facts + 1,
                         sizeof(dli_weapon_fact_t)))
            return false;
        dli_weapon_fact_t *nf = &dst->weapon_facts[dst->num_weapon_facts];
        *nf = src_weapons[i];
        nf->next = dp->first_weapon_fact;
        dp->first_weapon_fact = dst->num_weapon_facts++;
    }

    guard = 0;
    for (int i = sp->first_pickup_fact;
         i >= 0 && src_pickups && guard++ <= num_src_pickups;
         i = src_pickups[i].next) {
        if (i >= num_src_pickups)
            break;
        if (!dli_reserve((void **)&dst->pickup_facts, &dst->cap_pickup_facts,
                         dst->num_pickup_facts + 1,
                         sizeof(dli_pickup_fact_t)))
            return false;
        dli_pickup_fact_t *nf = &dst->pickup_facts[dst->num_pickup_facts];
        *nf = src_pickups[i];
        nf->next = dp->first_pickup_fact;
        dp->first_pickup_fact = dst->num_pickup_facts++;
    }
    return true;
}

static void dli_generation_free(dli_generation_t *g)
{
    if (!g)
        return;
    dli_store_free(&g->store);
    free(g);
}

static void dli_publish_pointers(dli_generation_t *g)
{
    g->pub.roots        = g->store.roots;
    g->pub.num_roots    = g->store.num_roots;
    g->pub.files        = g->store.files;
    g->pub.num_files    = g->store.num_files;
    g->pub.segments     = g->store.segments;
    g->pub.num_segments = g->store.num_segments;
    g->pub.epochs       = g->store.epochs;
    g->pub.num_epochs   = g->store.num_epochs;
    g->pub.tracks       = g->store.tracks;
    g->pub.num_tracks   = g->store.num_tracks;
    g->pub.parts        = g->store.parts;
    g->pub.num_parts    = g->store.num_parts;
    g->pub.board_rows     = g->store.board_rows;
    g->pub.num_board_rows = g->store.num_board_rows;
    g->pub.weapon_facts     = g->store.weapon_facts;
    g->pub.num_weapon_facts = g->store.num_weapon_facts;
    g->pub.pickup_facts     = g->store.pickup_facts;
    g->pub.num_pickup_facts = g->store.num_pickup_facts;
}

/* ------------------------------------------------------------------ */
/* Display sanitiser (identical policy to the accepted browser)        */
/* ------------------------------------------------------------------ */

static void dli_sanitise_display(char *dst, size_t dst_size, const char *src)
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
/* Type helpers                                                        */
/* ------------------------------------------------------------------ */

dli_type_t DLI_TypeFromPath(const char *path)
{
    if (!path || !*path)
        return DLI_TYPE_UNKNOWN;
    size_t n = strlen(path);
    if (n >= 3 && !Q_stricmp(path + n - 3, ".gz"))
        n -= 3;
    if (n >= 4 && !Q_strncasecmp(path + n - 4, ".dm2", 4))
        return DLI_TYPE_DM2;
    if (n >= 5 && !Q_strncasecmp(path + n - 5, ".mvd2", 5))
        return DLI_TYPE_MVD2;
    return DLI_TYPE_UNKNOWN;
}

const char *DLI_TypeLabel(dli_type_t t)
{
    switch (t) {
    case DLI_TYPE_DM2:  return "dm2";
    case DLI_TYPE_MVD2: return "mvd2";
    default:            return "?";
    }
}

const char *DLI_ModeLabel(dli_mode_t mode, bool russian)
{
    switch (mode) {
    case DLI_MODE_FFA:        return russian ? "FFA"           : "FFA";
    case DLI_MODE_DUEL:       return russian ? "Дуэль"         : "Duel";
    case DLI_MODE_TDM:        return russian ? "TDM"           : "TDM";
    case DLI_MODE_INSTA_TDM:  return russian ? "Insta TDM"     : "Insta TDM";
    case DLI_MODE_COOP_OR_SP: return russian ? "Кооп/одиночная": "Coop/SP";
    default:                  return russian ? "Неизвестно"    : "Unknown";
    }
}

const char *DLI_ClassLabel(dli_class_t cls, bool russian)
{
    switch (cls) {
    case DLI_CLASS_SPECTATED:    return russian ? "Наблюдение"    : "Spectated";
    case DLI_CLASS_ACTIVE_PLAY:  return russian ? "Игра"          : "Active play";
    case DLI_CLASS_WARMUP_ONLY:  return russian ? "Только разминка" : "Warmup only";
    case DLI_CLASS_REAL_MATCH:   return russian ? "Матч"          : "Real match";
    case DLI_CLASS_UNVERIFIABLE: return russian ? "Не подтверждено" : "Unverifiable";
    case DLI_CLASS_AMBIGUOUS:    return russian ? "Неоднозначно"  : "Ambiguous";
    default:                     return russian ? "Нет"           : "None";
    }
}

const char *DLI_WeaponLabel(dli_weapon_t weapon, bool russian)
{
    switch (weapon) {
    case DLI_WEAPON_BLASTER:          return russian ? "Бластер" : "Blaster";
    case DLI_WEAPON_SHOTGUN:          return russian ? "Дробовик" : "Shotgun";
    case DLI_WEAPON_SUPER_SHOTGUN:    return russian ? "Супердробовик" : "Super Shotgun";
    case DLI_WEAPON_MACHINEGUN:       return russian ? "Пулемёт" : "Machinegun";
    case DLI_WEAPON_CHAINGUN:         return russian ? "Чейнган" : "Chaingun";
    case DLI_WEAPON_GRENADES:         return russian ? "Гранаты" : "Grenades";
    case DLI_WEAPON_GRENADE_LAUNCHER: return russian ? "Гранатомёт" : "Grenade Launcher";
    case DLI_WEAPON_ROCKET_LAUNCHER:  return russian ? "Ракетница" : "Rocket Launcher";
    case DLI_WEAPON_HYPERBLASTER:     return russian ? "Гипербластер" : "HyperBlaster";
    case DLI_WEAPON_RAILGUN:          return russian ? "Рейлган" : "Railgun";
    case DLI_WEAPON_BFG10K:           return "BFG10K";
    default:                          return russian ? "Неизвестно" : "Unknown";
    }
}

/* ------------------------------------------------------------------ */
/* Local-calendar cutoff                                               */
/* ------------------------------------------------------------------ */

int64_t DLI_LocalCalendarCutoff(int days)
{
    if (days < 0)    days = 0;
    if (days > 3650) days = 3650;

    time_t now = time(NULL);
    struct tm lt;
#ifdef _WIN32
    localtime_s(&lt, &now);
#else
    localtime_r(&now, &lt);
#endif

    /* Local midnight today, then step back N CALENDAR days through mktime so
     * a 23- or 25-hour DST day is handled by the OS rules rather than by
     * subtracting N*86400 from the current instant. */
    lt.tm_hour  = 0;
    lt.tm_min   = 0;
    lt.tm_sec   = 0;
    lt.tm_mday -= days;
    lt.tm_isdst = -1;

    time_t cutoff = mktime(&lt);
    if (cutoff == (time_t)-1)
        return 0;
    return (int64_t)cutoff;
}

/* ------------------------------------------------------------------ */
/* Alias normalization                                                 */
/* ------------------------------------------------------------------ */

void DLI_NormalizeAliasSet(const char *csv, const char *fallback_name,
                           dli_alias_set_t *out)
{
    memset(out, 0, sizeof(*out));
    if (!out)
        return;

    /* The CURRENT name is always part of the tracked identity, and it is added
     * FIRST so it can never be the entry pushed out by an overflowing alias
     * list.  An explicit list EXTENDS that identity — it does not replace it.
     * Replacing it meant that typing one old nickname silently stopped
     * counting every match played under the name in use right now. */
    for (int pass = 0; pass < 2; pass++) {
        const char *src = pass == 0 ? fallback_name : csv;
        if (!src || !*src)
            continue;

        const char *p = src;
        while (*p) {
            const char *comma = strchr(p, ',');
            size_t len = comma ? (size_t)(comma - p) : strlen(p);
            char raw[DLI_NAME_SIZE * 4];
            if (len >= sizeof(raw))
                len = sizeof(raw) - 1;
            memcpy(raw, p, len);
            raw[len] = 0;

            char key[DLI_NAME_SIZE];
            DMF_NormalizeName(key, sizeof(key), raw);
            if (key[0]) {
                bool dup = false;
                for (int i = 0; i < out->count; i++)
                    if (!strcmp(out->keys[i], key)) { dup = true; break; }
                if (!dup) {
                    if (out->count < DLI_MAX_ALIAS_QUERY) {
                        Q_strlcpy(out->keys[out->count], key, DLI_NAME_SIZE);
                        out->count++;
                    } else {
                        out->overflowed = true;
                    }
                }
            }

            if (!comma)
                break;
            p = comma + 1;
        }

    }
}

/* ------------------------------------------------------------------ */
/* Worker: raw OS file reader for the decoder                          */
/* ------------------------------------------------------------------ */

typedef struct {
    FILE       *fp;
    uint64_t    digest;
    int64_t     bytes;
} dli_filereader_t;

static int dli_file_read(void *ud, void *dst, int len)
{
    dli_filereader_t *r = ud;
    size_t got = fread(dst, 1, (size_t)len, r->fp);
    if (got == 0)
        return ferror(r->fp) ? -1 : 0;

    /* Exact-content digest of the raw bytes, computed while streaming so a
     * byte-identical duplicate can be collapsed without a second read. */
    const unsigned char *p = dst;
    uint64_t h = r->digest;
    for (size_t i = 0; i < got; i++) {
        h ^= p[i];
        h *= UINT64_C(0x100000001b3);
    }
    r->digest = h;
    r->bytes += (int64_t)got;
    return (int)got;
}

/* ------------------------------------------------------------------ */
/* Worker: directory walking                                           */
/* ------------------------------------------------------------------ */

typedef void (*dli_file_cb_t)(void *ud, const char *os_path,
                              const char *rel_path,
                              int64_t size, int64_t mtime);

static bool dli_is_demo_name(const char *name)
{
    return DLI_TypeFromPath(name) != DLI_TYPE_UNKNOWN;
}

static void dli_walk_dir(const char *os_dir, const char *rel_prefix,
                         int depth, dli_file_cb_t cb, void *ud,
                         unsigned generation)
{
    if (dli_job_cancelled(generation))
        return;

#ifdef _WIN32
    char pattern[MAX_OSPATH];
    if (Q_concat(pattern, sizeof(pattern), os_dir, "\\*") >= sizeof(pattern))
        return;

    struct _finddatai64_t data;
    intptr_t h = _findfirsti64(pattern, &data);
    if (h == -1)
        return;
    do {
        if (!strcmp(data.name, ".") || !strcmp(data.name, ".."))
            continue;
        if (data.attrib & (_A_HIDDEN | _A_SYSTEM))
            continue;

        char child_os[MAX_OSPATH], child_rel[MAX_OSPATH];
        if (Q_concat(child_os, sizeof(child_os), os_dir, "\\", data.name) >= sizeof(child_os))
            continue;
        if (Q_concat(child_rel, sizeof(child_rel), rel_prefix, *rel_prefix ? "/" : "", data.name) >= sizeof(child_rel))
            continue;

        if (GetFileAttributesA(child_os) & FILE_ATTRIBUTE_REPARSE_POINT)
            continue;
        if (data.attrib & _A_SUBDIR) {
            dli_walk_dir(child_os, child_rel, depth + 1, cb, ud, generation);
        } else if (dli_is_demo_name(data.name) || FS_ExtCmp(".pak;.pkz;.zip", data.name)) {
            cb(ud, child_os, child_rel, (int64_t)data.size, (int64_t)data.time_write);
        }
    } while (!dli_job_cancelled(generation) && _findnexti64(h, &data) == 0);
    _findclose(h);
#else
    DIR *dir = opendir(os_dir);
    if (!dir)
        return;
    struct dirent *de;
    while ((de = readdir(dir)) != NULL) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
            continue;
        if (dli_job_cancelled(generation))
            break;

        char child_os[MAX_OSPATH], child_rel[MAX_OSPATH];
        if (Q_concat(child_os, sizeof(child_os), os_dir, "/", de->d_name) >= sizeof(child_os))
            continue;
        if (Q_concat(child_rel, sizeof(child_rel), rel_prefix, *rel_prefix ? "/" : "", de->d_name) >= sizeof(child_rel))
            continue;

        Q_STATBUF st;
        if (lstat(child_os, &st) == -1)
            continue;
        if (Q_ISDIR(st.st_mode))
            dli_walk_dir(child_os, child_rel, depth + 1, cb, ud, generation);
        else if (Q_ISREG(st.st_mode) && (dli_is_demo_name(de->d_name) || FS_ExtCmp(".pak;.pkz;.zip", de->d_name)))
            cb(ud, child_os, child_rel, (int64_t)st.st_size, (int64_t)st.st_mtime);
    }
    closedir(dir);
#endif
}

/* Enumerate the immediate child directories of a root and accept every one
 * for physical recordings and supported containers at any depth.  A demo-only game directory with no game
 * DLL is deliberately valid, which is exactly why the Mods scanner's list
 * cannot be reused here: its DLL/root policy is intentionally different. */
static void dli_walk_root(const char *root_os, int root_id,
                          void (*gamedir_cb)(void *, int, const char *, const char *),
                          void *ud, unsigned generation)
{
#ifdef _WIN32
    char pattern[MAX_OSPATH];
    if (Q_concat(pattern, sizeof(pattern), root_os, "\\*") >= sizeof(pattern))
        return;
    struct _finddatai64_t data;
    intptr_t h = _findfirsti64(pattern, &data);
    if (h == -1)
        return;
    do {
        if (!(data.attrib & _A_SUBDIR))
            continue;
        if (!strcmp(data.name, ".") || !strcmp(data.name, ".."))
            continue;
        if (data.attrib & (_A_HIDDEN | _A_SYSTEM))
            continue;
        char demos[MAX_OSPATH];
        if (Q_concat(demos, sizeof(demos), root_os, "\\", data.name) >= sizeof(demos))
            continue;
        Q_STATBUF st;
        if (os_stat(demos, &st) == -1 || !Q_ISDIR(st.st_mode))
            continue;
        if (GetFileAttributesA(demos) & FILE_ATTRIBUTE_REPARSE_POINT) continue;
        if (strlen(data.name) >= MAX_QPATH) continue;
        gamedir_cb(ud, root_id, data.name, demos);
    } while (!dli_job_cancelled(generation) && _findnexti64(h, &data) == 0);
    _findclose(h);
#else
    DIR *dir = opendir(root_os);
    if (!dir)
        return;
    struct dirent *de;
    while ((de = readdir(dir)) != NULL) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
            continue;
        if (dli_job_cancelled(generation))
            break;
        char demos[MAX_OSPATH];
        if (Q_concat(demos, sizeof(demos), root_os, "/", de->d_name) >= sizeof(demos))
            continue;
        Q_STATBUF st;
        if (lstat(demos, &st) == -1 || !Q_ISDIR(st.st_mode))
            continue;
        if (strlen(de->d_name) >= MAX_QPATH) continue;
        gamedir_cb(ud, root_id, de->d_name, demos);
    }
    closedir(dir);
#endif
}

/* ------------------------------------------------------------------ */
/* Worker job context                                                  */
/* ------------------------------------------------------------------ */

typedef struct {
    dli_job_t        job;
    dli_generation_t *out;
    const dli_generation_t *prev;   /* read-only reuse source */
    dmf_builder_t   *builder;
    int              cur_root;
    char             cur_gamedir[MAX_QPATH];
    int              stat_walks;
} dli_ctx_t;

/* One acquire load.  A cancellation issued for this generation or any later
 * one stops the job; nothing the worker does can lose that request. */
static bool dli_job_cancelled(unsigned generation)
{
    return atomic_load_explicit(&dli.cancel_generation, memory_order_acquire)
           >= generation;
}

static bool dli_cancel_cb(void *ud)
{
    const dli_ctx_t *c = ud;
    return dli_job_cancelled(c->job.generation);
}

static const dli_file_t *dli_find_prev(const dli_generation_t *prev,
                                       int root_id, const char *game_dir,
                                       const char *rel_path)
{
    if (!prev)
        return NULL;
    for (int i = 0; i < prev->store.num_files; i++) {
        const dli_file_t *f = &prev->store.files[i];
        if (f->root_id != root_id)
            continue;
        if (!f->game_dir || Q_stricmp(f->game_dir, game_dir))
            continue;
        if (!f->rel_path || Q_stricmp(f->rel_path, rel_path))
            continue;
        return f;
    }
    return NULL;
}

static bool dli_copy_facts(dli_ctx_t *c, dli_file_t *dst,
                           const dli_generation_t *prev, const dli_file_t *src)
{
    dst->first_segment = c->out->store.num_segments;
    dst->num_segments  = 0;

    for (int s = 0; s < src->num_segments; s++) {
        const dli_segment_t *ps = &prev->store.segments[src->first_segment + s];
        if (!dli_reserve((void **)&c->out->store.segments,
                         &c->out->store.cap_segments,
                         c->out->store.num_segments + 1, sizeof(dli_segment_t)))
            return false;
        dli_segment_t *ns = &c->out->store.segments[c->out->store.num_segments];
        *ns = *ps;
        ns->file_index  = (int)(dst - c->out->store.files);
        ns->first_track = c->out->store.num_tracks;
        ns->first_epoch = c->out->store.num_epochs;

        for (int t = 0; t < ps->num_tracks; t++) {
            if (!dli_reserve((void **)&c->out->store.tracks,
                             &c->out->store.cap_tracks,
                             c->out->store.num_tracks + 1, sizeof(dli_track_t)))
                return false;
            dli_track_t *nt = &c->out->store.tracks[c->out->store.num_tracks];
            *nt = prev->store.tracks[ps->first_track + t];
            nt->segment_index = c->out->store.num_segments;
            c->out->store.num_tracks++;
        }

        int track_base_old = ps->first_track;
        int track_base_new = ns->first_track;

        for (int e = 0; e < ps->num_epochs; e++) {
            const dli_epoch_t *pe = &prev->store.epochs[ps->first_epoch + e];
            if (!dli_reserve((void **)&c->out->store.epochs,
                             &c->out->store.cap_epochs,
                             c->out->store.num_epochs + 1, sizeof(dli_epoch_t)))
                return false;
            dli_epoch_t *ne = &c->out->store.epochs[c->out->store.num_epochs];
            *ne = *pe;
            ne->segment_index = c->out->store.num_segments;
            ne->first_part    = c->out->store.num_parts;

            /* The board rows are indices into a shared array, so reusing a
             * cached epoch has to re-anchor them exactly like its parts. */
            ne->first_board_row = c->out->store.num_board_rows;
            ne->num_board_rows  = 0;
            for (int r = 0; r < pe->num_board_rows; r++) {
                /* The epoch and its rows are separate cache chunks, so an
                 * epoch claiming rows is not proof the rows arrived. */
                int src = pe->first_board_row + r;
                if (!prev->store.board_rows || src < 0 ||
                    src >= prev->store.num_board_rows) {
                    c->out->pub.stat_board_rows_dropped++;
                    continue;
                }
                if (!dli_reserve((void **)&c->out->store.board_rows,
                                 &c->out->store.cap_board_rows,
                                 c->out->store.num_board_rows + 1,
                                 sizeof(dli_board_row_t)))
                    return false;
                c->out->store.board_rows[c->out->store.num_board_rows++] =
                    prev->store.board_rows[src];
                ne->num_board_rows++;
            }

            for (int p = 0; p < pe->num_parts; p++) {
                if (!dli_reserve((void **)&c->out->store.parts,
                                 &c->out->store.cap_parts,
                                 c->out->store.num_parts + 1, sizeof(dli_part_t)))
                    return false;
                dli_part_t *np = &c->out->store.parts[c->out->store.num_parts];
                const dli_part_t *old_part =
                    &prev->store.parts[pe->first_part + p];
                *np = *old_part;
                np->epoch_index = c->out->store.num_epochs;
                np->track_index = np->track_index - track_base_old + track_base_new;
                if (!dli_copy_part_facts(&c->out->store, np, old_part,
                                         prev->store.weapon_facts,
                                         prev->store.num_weapon_facts,
                                         prev->store.pickup_facts,
                                         prev->store.num_pickup_facts))
                    return false;
                c->out->store.num_parts++;
            }
            c->out->store.num_epochs++;
        }
        c->out->store.num_segments++;
        dst->num_segments++;
    }
    return true;
}

/* Turn the builder's file-local records into snapshot-global ones. */
static bool dli_absorb_facts(dli_ctx_t *c, dli_file_t *dst, dmf_builder_t *b)
{
    const dli_segment_t *bs = DMF_Segments(b);
    const dli_epoch_t   *be = DMF_Epochs(b);
    const dli_track_t   *bt = DMF_Tracks(b);
    const dli_part_t    *bp = DMF_Parts(b);
    const dli_board_row_t *bbr = DMF_BoardRows(c->builder);
    const dli_weapon_fact_t *bwf = DMF_WeaponFacts(b);
    const dli_pickup_fact_t *bpf = DMF_PickupFacts(b);

    dst->first_segment = c->out->store.num_segments;
    dst->num_segments  = 0;

    for (int s = 0; s < DMF_NumSegments(b); s++) {
        if (!dli_reserve((void **)&c->out->store.segments,
                         &c->out->store.cap_segments,
                         c->out->store.num_segments + 1, sizeof(dli_segment_t)))
            return false;
        dli_segment_t *ns = &c->out->store.segments[c->out->store.num_segments];
        *ns = bs[s];
        ns->file_index    = (int)(dst - c->out->store.files);
        ns->duplicate_of  = -1;
        ns->first_track   = c->out->store.num_tracks;
        ns->first_epoch   = c->out->store.num_epochs;

        int track_base_old = bs[s].first_track;
        int track_base_new = c->out->store.num_tracks;

        for (int t = 0; t < bs[s].num_tracks; t++) {
            if (!dli_reserve((void **)&c->out->store.tracks,
                             &c->out->store.cap_tracks,
                             c->out->store.num_tracks + 1, sizeof(dli_track_t)))
                return false;
            dli_track_t *nt = &c->out->store.tracks[c->out->store.num_tracks];
            *nt = bt[track_base_old + t];
            nt->segment_index = c->out->store.num_segments;
            c->out->store.num_tracks++;
        }

        for (int e = 0; e < bs[s].num_epochs; e++) {
            const dli_epoch_t *pe = &be[bs[s].first_epoch + e];
            if (!dli_reserve((void **)&c->out->store.epochs,
                             &c->out->store.cap_epochs,
                             c->out->store.num_epochs + 1, sizeof(dli_epoch_t)))
                return false;
            dli_epoch_t *ne = &c->out->store.epochs[c->out->store.num_epochs];
            *ne = *pe;
            ne->segment_index = c->out->store.num_segments;
            ne->first_part    = c->out->store.num_parts;

            ne->first_board_row = c->out->store.num_board_rows;
            ne->num_board_rows  = 0;
            for (int r = 0; r < pe->num_board_rows; r++) {
                int src = pe->first_board_row + r;
                if (!bbr || src < 0 || src >= DMF_NumBoardRows(b)) {
                    c->out->pub.stat_board_rows_dropped++;
                    continue;
                }
                if (!dli_reserve((void **)&c->out->store.board_rows,
                                 &c->out->store.cap_board_rows,
                                 c->out->store.num_board_rows + 1,
                                 sizeof(dli_board_row_t)))
                    return false;
                c->out->store.board_rows[c->out->store.num_board_rows++] =
                    bbr[src];
                ne->num_board_rows++;
            }

            for (int p = 0; p < pe->num_parts; p++) {
                if (!dli_reserve((void **)&c->out->store.parts,
                                 &c->out->store.cap_parts,
                                 c->out->store.num_parts + 1, sizeof(dli_part_t)))
                    return false;
                dli_part_t *np = &c->out->store.parts[c->out->store.num_parts];
                const dli_part_t *old_part = &bp[pe->first_part + p];
                *np = *old_part;
                np->epoch_index = c->out->store.num_epochs;
                np->track_index = np->track_index - track_base_old + track_base_new;
                if (!dli_copy_part_facts(&c->out->store, np, old_part,
                                         bwf, DMF_NumWeaponFacts(b),
                                         bpf, DMF_NumPickupFacts(b)))
                    return false;
                c->out->store.num_parts++;
            }
            c->out->store.num_epochs++;
        }

        c->out->store.num_segments++;
        dst->num_segments++;
    }
    return true;
}

/* Derive the accepted browser metadata (v2 parity) from the neutral facts so
 * there is exactly one parse feeding both products. */
static void dli_derive_browser_metadata(dli_ctx_t *c, dli_file_t *f)
{
    char maps[1024] = "", mods[512] = "", povs[1024] = "", players[1024] = "";

    for (int s = 0; s < f->num_segments; s++) {
        const dli_segment_t *seg = &c->out->store.segments[f->first_segment + s];
        if (seg->map[0]) {
            if (!strstr(maps, seg->map)) {
                if (maps[0]) Q_strlcat(maps, ",", sizeof(maps));
                Q_strlcat(maps, seg->map, sizeof(maps));
            }
            if (!f->map)
                f->map = dli_strdup(seg->map);
        }
        if (seg->mod[0] && !strstr(mods, seg->mod)) {
            if (mods[0]) Q_strlcat(mods, ",", sizeof(mods));
            Q_strlcat(mods, seg->mod, sizeof(mods));
        }
        for (int t = 0; t < seg->num_tracks; t++) {
            const dli_track_t *tr = &c->out->store.tracks[seg->first_track + t];
            for (int a = 0; a < tr->alias_count; a++) {
                const char *nm = tr->aliases[a];
                if (!nm[0] || strstr(players, nm))
                    continue;
                if (players[0]) Q_strlcat(players, ",", sizeof(players));
                Q_strlcat(players, nm, sizeof(players));
            }
            /* POV keys: the recorder's own identity for a DM2, every captured
             * player for an MVD2 — the same honesty boundary the accepted
             * browser already documents. */
            bool is_pov = tr->is_recorder_pov ||
                          (f->type == DLI_TYPE_MVD2 && tr->active_seen);
            if (is_pov && tr->alias_count) {
                const char *nm = tr->aliases[tr->alias_count - 1];
                if (nm[0] && !strstr(povs, nm)) {
                    if (povs[0]) Q_strlcat(povs, ",", sizeof(povs));
                    Q_strlcat(povs, nm, sizeof(povs));
                }
            }
        }
        if (!f->mod && seg->mod[0])
            f->mod = dli_strdup(seg->mod);
    }

    f->maps          = dli_strdup(maps);
    f->mods          = dli_strdup(mods[0] ? mods : "baseq2");
    f->pov_keys      = dli_strdup(povs);
    f->players       = dli_strdup(players);
    f->segment_count = f->num_segments ? f->num_segments : 1;
    if (!f->map) f->map = dli_strdup("");
    if (!f->mod) f->mod = dli_strdup("");
    if (!f->pov) {
        const char *comma = strchr(povs, ',');
        if (povs[0]) {
            char first[DLI_NAME_SIZE];
            size_t len = comma ? (size_t)(comma - povs) : strlen(povs);
            if (len >= sizeof(first)) len = sizeof(first) - 1;
            memcpy(first, povs, len);
            first[len] = 0;
            f->pov = dli_strdup(first);
        } else {
            f->pov = dli_strdup("");
        }
    }
}

/* ------------------------------------------------------------------ */
/* Worker: per-file processing                                         */
/* ------------------------------------------------------------------ */

static void dli_progress_note(dli_ctx_t *c, const char *display)
{
    pthread_mutex_lock(&dli.lock);
    if (display)
        Q_strlcpy(dli.progress.current, display, sizeof(dli.progress.current));
    pthread_mutex_unlock(&dli.lock);
}

static void dli_on_file(void *ud, const char *os_path, const char *rel_path,
                        int64_t size, int64_t mtime)
{
    dli_ctx_t *c = ud;
    if (dli_job_cancelled(c->job.generation))
        return;
    if (c->out->store.num_files >= DLI_MAX_FILES)
        return;
    if (!dli_reserve((void **)&c->out->store.files, &c->out->store.cap_files,
                     c->out->store.num_files + 1, sizeof(dli_file_t)))
        return;

    dli_file_t *f = &c->out->store.files[c->out->store.num_files];
    memset(f, 0, sizeof(*f));
    f->root_id      = c->cur_root;
    f->game_dir     = dli_strdup(c->cur_gamedir);
    f->rel_path     = dli_strdup(rel_path);
    f->os_path      = dli_strdup(os_path);
    f->filename     = dli_strdup(COM_SkipPath(rel_path));
    f->size         = size;
    f->mtime        = mtime;
    f->type         = DLI_TypeFromPath(rel_path);
    f->duplicate_of = -1;
    f->first_segment = 0;
    f->num_segments  = 0;

    size_t rl = strlen(rel_path);
    bool compressed = rl >= 3 && !Q_stricmp(rel_path + rl - 3, ".gz");
    if (compressed)
        f->flags |= DLI_F_COMPRESSED;
    else if (f->type != DLI_TYPE_UNKNOWN)
        f->flags |= DLI_F_STATS_ELIGIBLE;

    char disp[MAX_OSPATH * 4 + 1];
    dli_sanitise_display(disp, sizeof(disp), rel_path);
    f->display_path = dli_strdup(disp);
    dli_sanitise_display(disp, sizeof(disp), f->filename);
    f->display_filename = dli_strdup(disp);

    char identity[MAX_OSPATH];
    if (FS_DemoSourcePath(identity, sizeof(identity), c->job.roots[c->cur_root].home,
                          c->cur_gamedir, rel_path)) {
        f->flags |= DLI_F_VFS_PLAYABLE;
        f->vfs_path = dli_strdup(identity);
    }

    c->out->store.num_files++;
    c->out->pub.stat_discovered++;
    if (f->flags & DLI_F_STATS_ELIGIBLE)
        c->out->pub.stat_eligible++;

    pthread_mutex_lock(&dli.lock);
    dli.progress.files_discovered = c->out->pub.stat_discovered;
    pthread_mutex_unlock(&dli.lock);
}

typedef struct {
    dli_ctx_t *ctx;
    const char *os_path, *rel_path;
    int64_t mtime;
} dli_archive_visit_t;

static bool dli_on_archive_member(void *ud, const char *member, int64_t size)
{
    dli_archive_visit_t *a = ud;
    dli_ctx_t *c = a->ctx;
    if (dli_job_cancelled(c->job.generation) || c->out->store.num_files >= DLI_MAX_FILES)
        return false;
    if (!member) return true;
    char relative[MAX_OSPATH], physical[MAX_OSPATH];
    if (Q_concat(relative, sizeof(relative), a->rel_path, "/", member) >= sizeof(relative) ||
        Q_concat(physical, sizeof(physical), a->os_path, "/", member) >= sizeof(physical))
        return true;
    int before = c->out->store.num_files;
    dli_on_file(c, physical, relative, size, a->mtime);
    if (c->out->store.num_files > before) {
        dli_file_t *f = &c->out->store.files[before];
        if (f->flags & DLI_F_STATS_ELIGIBLE) c->out->pub.stat_eligible--;
        f->flags &= ~DLI_F_STATS_ELIGIBLE;
        f->flags |= DLI_F_PACKED | DLI_F_PARTIAL;
    }
    return true;
}

static void dli_on_source(void *ud, const char *os_path, const char *rel_path,
                           int64_t size, int64_t mtime)
{
    if (FS_ExtCmp(".pak;.pkz;.zip", rel_path)) {
        dli_archive_visit_t a = { ud, os_path, rel_path, mtime };
        FS_VisitDemoArchive(os_path, dli_on_archive_member, &a);
    } else dli_on_file(ud, os_path, rel_path, size, mtime);
}

static void dli_on_gamedir(void *ud, int root_id, const char *game_dir,
                           const char *demos_os)
{
    dli_ctx_t *c = ud;
    c->cur_root = root_id;
    Q_strlcpy(c->cur_gamedir, game_dir, sizeof(c->cur_gamedir));
    dli_walk_dir(demos_os, "", 0, dli_on_source, c, c->job.generation);
}

static void dli_parse_file(dli_ctx_t *c, int index)
{
    dli_file_t *f = &c->out->store.files[index];
    bool want_facts = (f->flags & DLI_F_STATS_ELIGIBLE) &&
                      f->mtime >= c->job.cutoff;

    const dli_file_t *old = c->job.force ? NULL
        : dli_find_prev(c->prev, f->root_id, f->game_dir, f->rel_path);

    bool meta_ok = old && old->size == f->size && old->mtime == f->mtime &&
                   old->meta_version == DLI_META_DECODER_VERSION &&
                   !(old->flags & DLI_F_BROKEN);
    bool facts_ok = meta_ok && (old->flags & DLI_F_FACTS_PRESENT) &&
                    old->fact_version == DLI_FACT_DECODER_VERSION;

    if (meta_ok && (!want_facts || facts_ok)) {
        f->flags |= old->flags & (DLI_F_PARTIAL | DLI_F_FACTS_PRESENT |
                                  DLI_F_FACTS_PARTIAL);
        f->quality        = old->quality;
        f->meta_version   = old->meta_version;
        f->fact_version   = old->fact_version;
        f->content_digest = old->content_digest;
        f->map      = dli_strdup(old->map);
        f->pov      = dli_strdup(old->pov);
        f->mod      = dli_strdup(old->mod);
        f->players  = dli_strdup(old->players);
        f->maps     = dli_strdup(old->maps);
        f->mods     = dli_strdup(old->mods);
        f->pov_keys = dli_strdup(old->pov_keys);
        f->segment_count = old->segment_count;
        if (old->flags & DLI_F_FACTS_PRESENT)
            dli_copy_facts(c, f, c->prev, old);
        c->out->pub.stat_meta_reused++;
        if (facts_ok)
            c->out->pub.stat_facts_reused++;
        pthread_mutex_lock(&dli.lock);
        dli.progress.meta_reused = c->out->pub.stat_meta_reused;
        dli.progress.facts_reused = c->out->pub.stat_facts_reused;
        pthread_mutex_unlock(&dli.lock);
        return;
    }

    if (f->flags & (DLI_F_COMPRESSED | DLI_F_PACKED)) {
        /* Compressed/packed sources stay in the catalog for the Browser but are
         * filtered out of Statistics.  A flag on the shared catalog, never a
         * second scan. */
        f->map = dli_strdup("");
        f->pov = dli_strdup("");
        f->mod = dli_strdup(f->game_dir);
        f->players = dli_strdup("");
        f->maps = dli_strdup("");
        f->mods = dli_strdup(f->game_dir);
        f->pov_keys = dli_strdup("");
        f->segment_count = 1;
        f->meta_version = DLI_META_DECODER_VERSION;
        f->flags |= DLI_F_PARTIAL;
        return;
    }

    dli_progress_note(c, f->display_filename);

    dli_filereader_t fr = { 0 };
    fr.fp = fopen(f->os_path, "rb");
    if (!fr.fp) {
        f->flags |= DLI_F_BROKEN;
        f->meta_version = DLI_META_DECODER_VERSION;
        f->map = dli_strdup(""); f->pov = dli_strdup("");
        f->mod = dli_strdup(""); f->players = dli_strdup("");
        f->maps = dli_strdup(""); f->mods = dli_strdup("");
        f->pov_keys = dli_strdup(""); f->segment_count = 1;
        c->out->pub.stat_broken++;
        return;
    }

    dof_reader_t rd = { .ud = &fr, .read = dli_file_read };
    DMF_Begin(c->builder, f->game_dir, dli_cancel_cb, c);

    unsigned q = 0;
    int rc = DOF_Decode(&rd, DMF_Sink(c->builder), &q);
    DMF_End(c->builder, q);
    fclose(fr.fp);

    if (rc == DOF_ERR_CANCELLED)
        return;

    f->meta_version   = DLI_META_DECODER_VERSION;
    f->content_digest = fr.digest;
    f->quality        = DMF_Quality(c->builder);

    if (rc != DOF_OK) {
        if (DMF_NumSegments(c->builder) == 0) {
            f->flags |= DLI_F_BROKEN;
            c->out->pub.stat_broken++;
        } else {
            f->flags |= DLI_F_PARTIAL;
        }
    }

    dli_absorb_facts(c, f, c->builder);
    dli_derive_browser_metadata(c, f);

    if (want_facts && DMF_NumSegments(c->builder) > 0) {
        f->flags |= DLI_F_FACTS_PRESENT;
        f->fact_version = DLI_FACT_DECODER_VERSION;
        if (rc != DOF_OK)
            f->flags |= DLI_F_FACTS_PARTIAL;
        c->out->pub.stat_facts_parsed++;
    } else if (!want_facts) {
        c->out->pub.stat_skipped_window++;
    }

    c->out->pub.stat_meta_parsed++;
    c->out->pub.stat_bytes_parsed += fr.bytes;

    pthread_mutex_lock(&dli.lock);
    dli.progress.meta_parsed     = c->out->pub.stat_meta_parsed;
    dli.progress.facts_parsed    = c->out->pub.stat_facts_parsed;
    dli.progress.bytes_processed = c->out->pub.stat_bytes_parsed;
    dli.progress.files_checked   = c->out->pub.stat_meta_parsed +
                                   c->out->pub.stat_meta_reused;
    pthread_mutex_unlock(&dli.lock);
}

/* Collapse byte-identical recordings and flag the merely suspicious ones.
 * A confirmed duplicate never increases a total; an uncertain candidate stays
 * visible in the Data tab instead of being destroyed. */
static void dli_mark_duplicates(dli_generation_t *g)
{
    for (int i = 0; i < g->store.num_files; i++) {
        dli_file_t *a = &g->store.files[i];
        if (!(a->flags & DLI_F_FACTS_PRESENT) || a->duplicate_of >= 0)
            continue;
        for (int j = i + 1; j < g->store.num_files; j++) {
            dli_file_t *b = &g->store.files[j];
            if (!(b->flags & DLI_F_FACTS_PRESENT) || b->duplicate_of >= 0)
                continue;
            if (a->content_digest && a->content_digest == b->content_digest &&
                a->size == b->size) {
                b->duplicate_of = i;
                b->flags |= DLI_F_DUPLICATE_EXACT;
                g->pub.stat_duplicates_exact++;
                continue;
            }
            /* Different bytes, same recorded match: two POVs of one game.
             * Only a strong per-segment fingerprint may collapse those. */
            if (a->num_segments && a->num_segments == b->num_segments) {
                bool all = true;
                for (int s = 0; s < a->num_segments; s++) {
                    const dli_segment_t *sa = &g->store.segments[a->first_segment + s];
                    const dli_segment_t *sb = &g->store.segments[b->first_segment + s];
                    if (!sa->fingerprint || sa->fingerprint != sb->fingerprint) {
                        all = false;
                        break;
                    }
                }
                if (all) {
                    b->duplicate_of = i;
                    b->flags |= DLI_F_DUPLICATE_MAYBE;
                    g->pub.stat_duplicates_maybe++;
                }
            }
        }
    }
}

/* ------------------------------------------------------------------ */
/* Worker thread                                                       */
/* ------------------------------------------------------------------ */

static void *dli_worker_main(void *arg)
{
    (void)arg;
    dmf_builder_t *builder = DMF_Create();

    pthread_mutex_lock(&dli.lock);
    while (1) {
        while (!dli.job_pending && !dli.terminate)
            pthread_cond_wait(&dli.cond, &dli.lock);
        if (dli.terminate)
            break;

        dli_job_t job = dli.job;
        dli.job_pending = false;
        dli.cancel = false;
        memset(&dli.progress, 0, sizeof(dli.progress));
        dli.progress.active     = true;
        dli.progress.generation = job.generation;
        dli.progress.phase      = DLI_PHASE_DISCOVERING;
        const dli_generation_t *prev = dli.current;
        pthread_mutex_unlock(&dli.lock);

        dli_generation_t *out = calloc(1, sizeof(*out));
        if (!out || !builder) {
            pthread_mutex_lock(&dli.lock);
            dli.progress.phase  = DLI_PHASE_FAILED;
            dli.progress.active = false;
            continue;
        }
        out->pub.generation     = job.generation;
        out->pub.stat_cutoff    = job.cutoff;
        out->pub.stat_window_days = job.window_days;

        dli_ctx_t ctx = { 0 };
        ctx.job     = job;
        ctx.out     = out;
        ctx.prev    = prev;
        ctx.builder = builder;

        unsigned t_start = Sys_Milliseconds();
        for (int r = 0; r < job.num_roots; r++) {
            if (!dli_reserve((void **)&out->store.roots, &out->store.cap_roots,
                             out->store.num_roots + 1, sizeof(dli_root_t)))
                break;
            dli_root_t *root = &out->store.roots[out->store.num_roots];
            root->os_path = dli_strdup(job.roots[r].os_path);
            root->home    = job.roots[r].home;
            out->store.num_roots++;
            out->pub.stat_root_walks++;
            dli_walk_root(job.roots[r].os_path, r, dli_on_gamedir, &ctx,
                          job.generation);
            if (dli_job_cancelled(job.generation))
                break;
        }

        unsigned t_walked = Sys_Milliseconds();

        pthread_mutex_lock(&dli.lock);
        dli.progress.phase = DLI_PHASE_METADATA;
        pthread_mutex_unlock(&dli.lock);

        for (int i = 0; i < out->store.num_files &&
                        !dli_job_cancelled(job.generation); i++)
            dli_parse_file(&ctx, i);

        if (!dli_job_cancelled(job.generation))
            dli_mark_duplicates(out);

        unsigned t_done = Sys_Milliseconds();
        out->pub.stat_walk_ms  = (int)(t_walked - t_start);
        out->pub.stat_parse_ms = (int)(t_done - t_walked);
        out->pub.stat_total_ms = (int)(t_done - t_start);

        out->pub.stat_stats_extra_walks = 0;
        out->pub.stat_intro_extra_walks = 0;
        out->pub.stat_memory_bytes =
            (int64_t)out->store.num_files    * (int64_t)sizeof(dli_file_t) +
            (int64_t)out->store.num_segments * (int64_t)sizeof(dli_segment_t) +
            (int64_t)out->store.num_epochs   * (int64_t)sizeof(dli_epoch_t) +
            (int64_t)out->store.num_tracks   * (int64_t)sizeof(dli_track_t) +
            (int64_t)out->store.num_parts    * (int64_t)sizeof(dli_part_t) +
            (int64_t)out->store.num_board_rows *
                                        (int64_t)sizeof(dli_board_row_t) +
            (int64_t)out->store.num_weapon_facts *
                                        (int64_t)sizeof(dli_weapon_fact_t) +
            (int64_t)out->store.num_pickup_facts *
                                        (int64_t)sizeof(dli_pickup_fact_t);
        dli_publish_pointers(out);

        pthread_mutex_lock(&dli.lock);
        if (dli_job_cancelled(job.generation)) {
            dli.progress.phase = DLI_PHASE_CANCELLED;
            pthread_mutex_unlock(&dli.lock);
            dli_generation_free(out);
            pthread_mutex_lock(&dli.lock);
        } else {
            /* A late generation must never replace a newer one; the main
             * thread checks the stamp again before it swaps. */
            dli_generation_free(dli.completed);
            dli.completed = out;
            dli.completed_generation = job.generation;
            dli.progress.phase = DLI_PHASE_DONE;
        }
        dli.progress.active = false;
    }
    pthread_mutex_unlock(&dli.lock);

    DMF_Destroy(builder);
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Cache v3 — bounded chunked binary, temp + validate + atomic replace  */
/* ------------------------------------------------------------------ */

#define DLI_CHUNK_ROOTS     MakeRawLong('R','O','O','T')
#define DLI_CHUNK_FILES     MakeRawLong('F','I','L','E')
#define DLI_CHUNK_SEGMENTS  MakeRawLong('S','E','G','M')
#define DLI_CHUNK_EPOCHS    MakeRawLong('E','P','O','C')
#define DLI_CHUNK_TRACKS    MakeRawLong('T','R','A','K')
#define DLI_CHUNK_PARTS     MakeRawLong('P','A','R','T')
#define DLI_CHUNK_BOARD     MakeRawLong('B','O','R','D')
#define DLI_CHUNK_WEAPONS   MakeRawLong('W','P','N','F')
#define DLI_CHUNK_PICKUPS   MakeRawLong('P','I','C','K')

typedef struct {
    byte   *data;
    size_t  len;
    size_t  cap;
    bool    failed;
} dli_buf_t;

static void dli_buf_put(dli_buf_t *b, const void *src, size_t len)
{
    if (b->failed)
        return;
    if (b->len + len > b->cap) {
        size_t n = b->cap ? b->cap : 65536;
        while (n < b->len + len) {
            if (n > (size_t)1 << 30) { b->failed = true; return; }
            n *= 2;
        }
        byte *p = realloc(b->data, n);
        if (!p) { b->failed = true; return; }
        b->data = p;
        b->cap  = n;
    }
    memcpy(b->data + b->len, src, len);
    b->len += len;
}

static void dli_put_u32(dli_buf_t *b, uint32_t v) { dli_buf_put(b, &v, 4); }
static void dli_put_i32(dli_buf_t *b, int32_t v)  { dli_buf_put(b, &v, 4); }
static void dli_put_u64(dli_buf_t *b, uint64_t v) { dli_buf_put(b, &v, 8); }
static void dli_put_i64(dli_buf_t *b, int64_t v)  { dli_buf_put(b, &v, 8); }

static void dli_put_str(dli_buf_t *b, const char *s)
{
    uint32_t n = s ? (uint32_t)strlen(s) : 0;
    if (n > 4096) n = 4096;
    dli_put_u32(b, n);
    if (n)
        dli_buf_put(b, s, n);
}

typedef struct {
    const byte *data;
    size_t      len;
    size_t      pos;
    bool        failed;
} dli_rd_t;

static bool dli_get(dli_rd_t *r, void *dst, size_t len)
{
    if (r->failed || r->pos + len > r->len) { r->failed = true; return false; }
    memcpy(dst, r->data + r->pos, len);
    r->pos += len;
    return true;
}

static uint32_t dli_get_u32(dli_rd_t *r) { uint32_t v = 0; dli_get(r, &v, 4); return v; }
static int32_t  dli_get_i32(dli_rd_t *r) { int32_t  v = 0; dli_get(r, &v, 4); return v; }
static uint64_t dli_get_u64(dli_rd_t *r) { uint64_t v = 0; dli_get(r, &v, 8); return v; }
static int64_t  dli_get_i64(dli_rd_t *r) { int64_t  v = 0; dli_get(r, &v, 8); return v; }

static char *dli_get_str(dli_rd_t *r)
{
    uint32_t n = dli_get_u32(r);
    if (r->failed || n > 4096 || r->pos + n > r->len) { r->failed = true; return dli_strdup(""); }
    char *s = malloc(n + 1);
    if (!s) { r->failed = true; return NULL; }
    memcpy(s, r->data + r->pos, n);
    s[n] = 0;
    r->pos += n;
    return s;
}

static uint32_t dli_crc32(const byte *p, size_t n)
{
    uint32_t crc = 0xffffffffu;
    for (size_t i = 0; i < n; i++) {
        crc ^= p[i];
        for (int k = 0; k < 8; k++)
            crc = (crc >> 1) ^ (0xedb88320u & (uint32_t)(-(int32_t)(crc & 1)));
    }
    return ~crc;
}

static uint32_t dli_chunks_written;

/* Counts what it writes.  The header used to carry a literal `6` while seven
 * chunks were being written, and the reader loops exactly that many times, so
 * the last chunk was saved in full and never read back.  A literal is only
 * correct until the next chunk is added. */
static void dli_write_chunk(dli_buf_t *payload, uint32_t id,
                            const dli_buf_t *body)
{
    dli_put_u32(payload, id);
    dli_put_u64(payload, (uint64_t)body->len);
    dli_buf_put(payload, body->data, body->len);
    dli_chunks_written++;
}

static bool dli_cache_save(dli_generation_t *g)
{
    dli_buf_t body = { 0 }, payload = { 0 };
    bool ok = false;

    dli_chunks_written = 0;

    /* ROOTS */
    dli_put_i32(&body, g->store.num_roots);
    for (int i = 0; i < g->store.num_roots; i++) {
        dli_put_str(&body, g->store.roots[i].os_path);
        dli_put_i32(&body, g->store.roots[i].home ? 1 : 0);
    }
    dli_write_chunk(&payload, DLI_CHUNK_ROOTS, &body);
    body.len = 0;

    /* FILES */
    dli_put_i32(&body, g->store.num_files);
    for (int i = 0; i < g->store.num_files; i++) {
        const dli_file_t *f = &g->store.files[i];
        dli_put_i32(&body, f->root_id);
        dli_put_str(&body, f->game_dir);
        dli_put_str(&body, f->rel_path);
        dli_put_str(&body, f->os_path);
        dli_put_str(&body, f->vfs_path);
        dli_put_str(&body, f->filename);
        dli_put_i64(&body, f->size);
        dli_put_i64(&body, f->mtime);
        dli_put_i32(&body, (int)f->type);
        dli_put_u32(&body, f->flags);
        dli_put_u32(&body, f->quality);
        dli_put_str(&body, f->map);
        dli_put_str(&body, f->pov);
        dli_put_str(&body, f->mod);
        dli_put_str(&body, f->players);
        dli_put_str(&body, f->maps);
        dli_put_str(&body, f->mods);
        dli_put_str(&body, f->pov_keys);
        dli_put_i32(&body, f->segment_count);
        dli_put_i32(&body, f->meta_version);
        dli_put_i32(&body, f->fact_version);
        dli_put_i32(&body, f->first_segment);
        dli_put_i32(&body, f->num_segments);
        dli_put_u64(&body, f->content_digest);
        dli_put_i32(&body, f->duplicate_of);
    }
    dli_write_chunk(&payload, DLI_CHUNK_FILES, &body);
    body.len = 0;

    /* SEGMENTS / EPOCHS / TRACKS / PARTS are flat POD arrays. */
    dli_put_i32(&body, g->store.num_segments);
    dli_put_i32(&body, (int)sizeof(dli_segment_t));
    dli_buf_put(&body, g->store.segments,
                (size_t)g->store.num_segments * sizeof(dli_segment_t));
    dli_write_chunk(&payload, DLI_CHUNK_SEGMENTS, &body);
    body.len = 0;

    dli_put_i32(&body, g->store.num_epochs);
    dli_put_i32(&body, (int)sizeof(dli_epoch_t));
    dli_buf_put(&body, g->store.epochs,
                (size_t)g->store.num_epochs * sizeof(dli_epoch_t));
    dli_write_chunk(&payload, DLI_CHUNK_EPOCHS, &body);
    body.len = 0;

    dli_put_i32(&body, g->store.num_tracks);
    dli_put_i32(&body, (int)sizeof(dli_track_t));
    dli_buf_put(&body, g->store.tracks,
                (size_t)g->store.num_tracks * sizeof(dli_track_t));
    dli_write_chunk(&payload, DLI_CHUNK_TRACKS, &body);
    body.len = 0;

    dli_put_i32(&body, g->store.num_parts);
    dli_put_i32(&body, (int)sizeof(dli_part_t));
    dli_buf_put(&body, g->store.parts,
                (size_t)g->store.num_parts * sizeof(dli_part_t));
    dli_write_chunk(&payload, DLI_CHUNK_PARTS, &body);
    body.len = 0;

    dli_put_i32(&body, g->store.num_board_rows);
    dli_put_i32(&body, (int)sizeof(dli_board_row_t));
    dli_buf_put(&body, g->store.board_rows,
                (size_t)g->store.num_board_rows * sizeof(dli_board_row_t));
    dli_write_chunk(&payload, DLI_CHUNK_BOARD, &body);
    body.len = 0;

    dli_put_i32(&body, g->store.num_weapon_facts);
    dli_put_i32(&body, (int)sizeof(dli_weapon_fact_t));
    dli_buf_put(&body, g->store.weapon_facts,
                (size_t)g->store.num_weapon_facts * sizeof(dli_weapon_fact_t));
    dli_write_chunk(&payload, DLI_CHUNK_WEAPONS, &body);
    body.len = 0;

    dli_put_i32(&body, g->store.num_pickup_facts);
    dli_put_i32(&body, (int)sizeof(dli_pickup_fact_t));
    dli_buf_put(&body, g->store.pickup_facts,
                (size_t)g->store.num_pickup_facts * sizeof(dli_pickup_fact_t));
    dli_write_chunk(&payload, DLI_CHUNK_PICKUPS, &body);

    if (payload.failed || body.failed)
        goto cleanup;

    dli_buf_t out = { 0 };
    dli_buf_put(&out, "Q2XDI4\0", 8);
    dli_put_u32(&out, DLI_SCHEMA_VERSION);
    dli_put_u32(&out, DLI_ENDIAN_MARKER);
    dli_put_u32(&out, DLI_META_DECODER_VERSION);
    dli_put_u32(&out, DLI_FACT_DECODER_VERSION);
    dli_put_u32(&out, dli_chunks_written);      /* what was written */
    dli_put_u64(&out, (uint64_t)payload.len);
    dli_put_u32(&out, dli_crc32(payload.data, payload.len));
    dli_buf_put(&out, payload.data, payload.len);
    if (out.failed) { free(out.data); goto cleanup; }

    /* Binary mode is part of the contract, not an implementation detail: the
     * commit re-reads the temp file and compares its length and checksum, and
     * FS_FLAG_TEXT would rewrite every 0x0A on the way out.  A static guard
     * asserts this call site keeps the flag out. */
    qhandle_t fh = 0;
    FS_OpenFile(DLI_CACHE_TMP_PATH, &fh,
                FS_MODE_WRITE | FS_TYPE_REAL | FS_PATH_BASE | FS_BUF_FULL);
    if (!fh) { free(out.data); goto cleanup; }

    int written = FS_Write(out.data, out.len, fh);
    FS_CloseFile(fh);
    if (dli.injected_fault == DLI_FAULT_WRITE)
        written = -1;
    if (written != (int)out.len) {
        FS_RemoveFileEx(DLI_CACHE_TMP_PATH, FS_PATH_BASE);
        free(out.data);
        goto cleanup;
    }

    /* Re-open the candidate and validate it before it is allowed to become
     * the live cache.  A write that "succeeded" is not evidence. */
    byte *check = NULL;
    int clen = FS_LoadFileEx(DLI_CACHE_TMP_PATH, (void **)&check,
                             FS_TYPE_REAL | FS_PATH_BASE, TAG_FILESYSTEM);
    bool valid = check && clen == (int)out.len &&
                 !memcmp(check, out.data, out.len);
    if (dli.injected_fault == DLI_FAULT_VALIDATE)
        valid = false;
    if (check)
        FS_FreeFile(check);
    free(out.data);

    if (!valid) {
        FS_RemoveFileEx(DLI_CACHE_TMP_PATH, FS_PATH_BASE);
        goto cleanup;
    }

    if (dli.injected_fault == DLI_FAULT_REPLACE ||
        FS_ReplaceFileEx(DLI_CACHE_TMP_PATH, DLI_CACHE_PATH, FS_PATH_BASE) != 0) {
        FS_RemoveFileEx(DLI_CACHE_TMP_PATH, FS_PATH_BASE);
        goto cleanup;
    }
    /* Report the size that actually committed, not the size we intended. */
    g->pub.stat_cache_bytes = (int64_t)written;
    ok = true;

cleanup:
    free(body.data);
    free(payload.data);
    return ok;
}

static dli_generation_t *dli_cache_load(void)
{
    byte *raw = NULL;
    int len = FS_LoadFileEx(DLI_CACHE_PATH, (void **)&raw,
                            FS_TYPE_REAL | FS_PATH_BASE, TAG_FILESYSTEM);
    if (!raw || len < 40)
        goto fail;

    if (memcmp(raw, "Q2XDI4\0", 7))
        goto fail;

    dli_rd_t hdr = { .data = raw + 8, .len = (size_t)len - 8 };
    uint32_t schema = dli_get_u32(&hdr);
    uint32_t endian = dli_get_u32(&hdr);
    uint32_t metav  = dli_get_u32(&hdr);
    uint32_t factv  = dli_get_u32(&hdr);
    uint32_t chunks = dli_get_u32(&hdr);
    uint64_t plen   = dli_get_u64(&hdr);
    uint32_t crc    = dli_get_u32(&hdr);
    if (hdr.failed || schema != DLI_SCHEMA_VERSION ||
        endian != DLI_ENDIAN_MARKER || chunks == 0 || chunks > 64)
        goto fail;
    if (plen > hdr.len - hdr.pos)
        goto fail;
    if (dli_crc32(hdr.data + hdr.pos, (size_t)plen) != crc)
        goto fail;

    dli_generation_t *g = calloc(1, sizeof(*g));
    if (!g)
        goto fail;

    /* Facts are only trustworthy when the fact decoder that wrote them is
     * the one running now. */
    const bool facts_usable = (factv == DLI_FACT_DECODER_VERSION);

    dli_rd_t r = { .data = hdr.data + hdr.pos, .len = (size_t)plen };
    for (uint32_t c = 0; c < chunks && !r.failed; c++) {
        uint32_t id  = dli_get_u32(&r);
        uint64_t clen = dli_get_u64(&r);
        if (r.failed || clen > r.len - r.pos)
            break;
        size_t end = r.pos + (size_t)clen;

        switch (id) {
        case DLI_CHUNK_ROOTS: {
            int n = dli_get_i32(&r);
            if (n < 0 || n > DLI_MAX_ROOTS) { r.failed = true; break; }
            dli_reserve((void **)&g->store.roots, &g->store.cap_roots, n,
                        sizeof(dli_root_t));
            for (int i = 0; i < n && !r.failed; i++) {
                g->store.roots[i].os_path = dli_get_str(&r);
                g->store.roots[i].home    = dli_get_i32(&r) != 0;
            }
            g->store.num_roots = n;
            break;
        }
        case DLI_CHUNK_FILES: {
            int n = dli_get_i32(&r);
            if (n < 0 || n > DLI_MAX_FILES) { r.failed = true; break; }
            dli_reserve((void **)&g->store.files, &g->store.cap_files, n,
                        sizeof(dli_file_t));
            for (int i = 0; i < n && !r.failed; i++) {
                dli_file_t *f = &g->store.files[i];
                f->root_id  = dli_get_i32(&r);
                f->game_dir = dli_get_str(&r);
                f->rel_path = dli_get_str(&r);
                f->os_path  = dli_get_str(&r);
                f->vfs_path = dli_get_str(&r);
                f->filename = dli_get_str(&r);
                f->size     = dli_get_i64(&r);
                f->mtime    = dli_get_i64(&r);
                f->type     = (dli_type_t)dli_get_i32(&r);
                f->flags    = dli_get_u32(&r);
                f->quality  = dli_get_u32(&r);
                f->map      = dli_get_str(&r);
                f->pov      = dli_get_str(&r);
                f->mod      = dli_get_str(&r);
                f->players  = dli_get_str(&r);
                f->maps     = dli_get_str(&r);
                f->mods     = dli_get_str(&r);
                f->pov_keys = dli_get_str(&r);
                f->segment_count = dli_get_i32(&r);
                f->meta_version  = dli_get_i32(&r);
                f->fact_version  = dli_get_i32(&r);
                f->first_segment = dli_get_i32(&r);
                f->num_segments  = dli_get_i32(&r);
                f->content_digest = dli_get_u64(&r);
                f->duplicate_of  = dli_get_i32(&r);

                char disp[MAX_OSPATH * 4 + 1];
                dli_sanitise_display(disp, sizeof(disp), f->rel_path);
                f->display_path = dli_strdup(disp);
                dli_sanitise_display(disp, sizeof(disp), f->filename);
                f->display_filename = dli_strdup(disp);
            }
            g->store.num_files = n;
            break;
        }
/* A POD chunk is only ever memcpy'd when the file agrees about BOTH the
 * fact decoder version and the exact record size.  Reading a stale layout
 * into the current struct is how a "successfully loaded" cache turns into a
 * crash three frames later, so a mismatch drops the facts and keeps the
 * metadata instead of guessing. */
#define DLI_LOAD_POD(CHUNK, arr, cap, cnt, type, limit)                     \
        case CHUNK: {                                                       \
            int n = dli_get_i32(&r);                                        \
            int rec = dli_get_i32(&r);                                      \
            if (r.failed || n < 0 || n > (limit)) { r.failed = true; break; }\
            if (rec != (int)sizeof(type) || !facts_usable)                  \
                break;              /* skipped by declared length */        \
            if (!dli_reserve((void **)&g->store.arr, &g->store.cap, n,      \
                             sizeof(type))) { r.failed = true; break; }     \
            if (n && !dli_get(&r, g->store.arr, (size_t)n * sizeof(type)))  \
                break;                                                      \
            g->store.cnt = n;                                               \
            break;                                                          \
        }
        DLI_LOAD_POD(DLI_CHUNK_SEGMENTS, segments, cap_segments, num_segments,
                     dli_segment_t, DLI_MAX_FILES * DLI_MAX_SEGMENTS_PER_FILE)
        DLI_LOAD_POD(DLI_CHUNK_EPOCHS, epochs, cap_epochs, num_epochs,
                     dli_epoch_t, 1 << 22)
        DLI_LOAD_POD(DLI_CHUNK_TRACKS, tracks, cap_tracks, num_tracks,
                     dli_track_t, 1 << 22)
        DLI_LOAD_POD(DLI_CHUNK_PARTS, parts, cap_parts, num_parts,
                     dli_part_t, 1 << 23)
        DLI_LOAD_POD(DLI_CHUNK_BOARD, board_rows, cap_board_rows,
                     num_board_rows, dli_board_row_t, 1 << 23)
        DLI_LOAD_POD(DLI_CHUNK_WEAPONS, weapon_facts, cap_weapon_facts,
                     num_weapon_facts, dli_weapon_fact_t, 1 << 24)
        DLI_LOAD_POD(DLI_CHUNK_PICKUPS, pickup_facts, cap_pickup_facts,
                     num_pickup_facts, dli_pickup_fact_t, 1 << 24)
#undef DLI_LOAD_POD
        default:
            /* Unknown chunk from a future build — skipped by declared
             * length, never guessed at. */
            break;
        }
        r.pos = end;
    }

    if (r.failed || metav != DLI_META_DECODER_VERSION ||
        factv != DLI_FACT_DECODER_VERSION) {
        /* A decoder bump does not make the catalog worthless: the metadata
         * and facts are simply revalidated per record on the next refresh. */
        for (int i = 0; i < g->store.num_files; i++) {
            if (metav != DLI_META_DECODER_VERSION)
                g->store.files[i].meta_version = -1;
            if (factv != DLI_FACT_DECODER_VERSION)
                g->store.files[i].fact_version = -1;
        }
        if (r.failed) {
            dli_generation_free(g);
            goto fail;
        }
    }

    /* Cross-reference validation: an index out of range is corruption, and
     * corruption falls back to an empty snapshot plus a rebuild, never to a
     * pointer walk. */
    if (!facts_usable) {
        /* Metadata survives a fact-decoder bump; the facts themselves are
         * re-derived on the next refresh. */
        for (int i = 0; i < g->store.num_files; i++) {
            dli_file_t *f = &g->store.files[i];
            f->flags &= ~(DLI_F_FACTS_PRESENT | DLI_F_FACTS_PARTIAL);
            f->fact_version  = -1;
            f->first_segment = 0;
            f->num_segments  = 0;
        }
    }

    for (int i = 0; i < g->store.num_files; i++) {
        const dli_file_t *f = &g->store.files[i];
        if (f->first_segment < 0 || f->num_segments < 0 ||
            f->first_segment + f->num_segments > g->store.num_segments) {
            dli_generation_free(g);
            goto fail;
        }
    }
    for (int i = 0; i < g->store.num_segments; i++) {
        const dli_segment_t *s = &g->store.segments[i];
        if (s->first_track < 0 || s->num_tracks < 0 ||
            s->first_track + s->num_tracks > g->store.num_tracks ||
            s->first_epoch < 0 || s->num_epochs < 0 ||
            s->first_epoch + s->num_epochs > g->store.num_epochs) {
            dli_generation_free(g);
            goto fail;
        }
    }
    for (int i = 0; i < g->store.num_epochs; i++) {
        const dli_epoch_t *e = &g->store.epochs[i];
        if (e->first_part < 0 || e->num_parts < 0 ||
            e->first_part + e->num_parts > g->store.num_parts) {
            dli_generation_free(g);
            goto fail;
        }
    }
    for (int i = 0; i < g->store.num_parts; i++) {
        const dli_part_t *p = &g->store.parts[i];
        if (p->track_index < 0 || p->track_index >= g->store.num_tracks ||
            p->epoch_index < 0 || p->epoch_index >= g->store.num_epochs ||
            p->first_weapon_fact < -1 ||
            p->first_weapon_fact >= g->store.num_weapon_facts ||
            p->first_pickup_fact < -1 ||
            p->first_pickup_fact >= g->store.num_pickup_facts) {
            dli_generation_free(g);
            goto fail;
        }
    }
    for (int i = 0; i < g->store.num_weapon_facts; i++) {
        const dli_weapon_fact_t *f = &g->store.weapon_facts[i];
        if (f->next < -1 || f->next >= g->store.num_weapon_facts ||
            f->weapon <= DLI_WEAPON_UNKNOWN || f->weapon >= DLI_WEAPON_COUNT ||
            f->kills < 0 || f->deaths < 0) {
            dli_generation_free(g);
            goto fail;
        }
    }
    for (int i = 0; i < g->store.num_pickup_facts; i++) {
        const dli_pickup_fact_t *f = &g->store.pickup_facts[i];
        if (f->next < -1 || f->next >= g->store.num_pickup_facts ||
            f->count < 0 || !memchr(f->name, 0, sizeof(f->name))) {
            dli_generation_free(g);
            goto fail;
        }
    }

    /* A snapshot restored from cache must describe itself honestly the moment
     * it is published: a Data tab that reads "0 catalog files" while holding
     * six thousand records is a lie the user cannot detect. */
    g->pub.stat_cache_bytes = len;
    g->pub.stat_discovered  = g->store.num_files;
    for (int i = 0; i < g->store.num_files; i++) {
        const dli_file_t *f = &g->store.files[i];
        if (f->flags & DLI_F_STATS_ELIGIBLE) g->pub.stat_eligible++;
        if (f->flags & DLI_F_BROKEN)         g->pub.stat_broken++;
        if (f->flags & DLI_F_FACTS_PRESENT)  g->pub.stat_facts_reused++;
        if (f->flags & DLI_F_DUPLICATE_EXACT) g->pub.stat_duplicates_exact++;
        if (f->flags & DLI_F_DUPLICATE_MAYBE) g->pub.stat_duplicates_maybe++;
    }
    g->pub.stat_meta_reused = g->pub.stat_discovered;
    g->pub.stat_memory_bytes =
        (int64_t)g->store.num_files    * (int64_t)sizeof(dli_file_t) +
        (int64_t)g->store.num_segments * (int64_t)sizeof(dli_segment_t) +
        (int64_t)g->store.num_epochs   * (int64_t)sizeof(dli_epoch_t) +
        (int64_t)g->store.num_tracks   * (int64_t)sizeof(dli_track_t) +
        (int64_t)g->store.num_parts    * (int64_t)sizeof(dli_part_t);
    g->pub.stat_memory_bytes +=
        (int64_t)g->store.num_board_rows * (int64_t)sizeof(dli_board_row_t) +
        (int64_t)g->store.num_weapon_facts * (int64_t)sizeof(dli_weapon_fact_t) +
        (int64_t)g->store.num_pickup_facts * (int64_t)sizeof(dli_pickup_fact_t);

    dli_publish_pointers(g);
    FS_FreeFile(raw);
    return g;

fail:
    if (raw)
        FS_FreeFile(raw);
    return NULL;
}

/* Retire the exact legacy generated caches — and nothing else. */
static void dli_retire_legacy(dli_generation_t *g)
{
    if (dli.legacy_cleaned)
        return;

    /* The legacy files sit under OTHER game directories, which the Q2 virtual
     * filesystem cannot address at all — that is precisely why five of them
     * accumulated unnoticed.  Retirement therefore goes through the physical
     * root/gamedir pair the catalog already knows, and touches exactly one
     * generated file name per game directory.  No cfg, demo, favorite,
     * playlist or any other user-owned file is ever a candidate. */
    for (int i = 0; i < g->store.num_files; i++) {
        const dli_file_t *f = &g->store.files[i];
        if (f->flags & DLI_F_PACKED)
            continue;
        if (i && !Q_stricmp(f->game_dir, g->store.files[i - 1].game_dir) &&
            f->root_id == g->store.files[i - 1].root_id)
            continue;
        if (f->root_id < 0 || f->root_id >= g->store.num_roots)
            continue;

        char probe[MAX_OSPATH];
        if (Q_concat(probe, sizeof(probe), g->store.roots[f->root_id].os_path,
                     "/", f->game_dir, "/", DLI_LEGACY_CACHE_NAME)
            >= sizeof(probe))
            continue;

        Q_STATBUF st;
        if (os_stat(probe, &st) == -1 || !Q_ISREG(st.st_mode))
            continue;

        dli.legacy_seen++;
        /* Failure is non-fatal: an unremovable stale file simply stays
         * ignored forever, and `game_stats_info` keeps reporting it. */
        if (os_unlink(probe) == 0)
            dli.legacy_removed++;
    }
    dli.legacy_cleaned = true;
    g->pub.stat_legacy_caches_seen    = dli.legacy_seen;
    g->pub.stat_legacy_caches_removed = dli.legacy_removed;
}

/* ------------------------------------------------------------------ */
/* Public Interface                                                    */
/* ------------------------------------------------------------------ */

const dli_snapshot_t *DLI_GetSnapshot(void)
{
    return dli.current ? &dli.current->pub : &dli_empty_snapshot;
}

dli_progress_t DLI_GetProgress(void)
{
    dli_progress_t copy;
    pthread_mutex_lock(&dli.lock);
    copy = dli.progress;
    pthread_mutex_unlock(&dli.lock);
    return copy;
}

unsigned DLI_QueryCount(void)
{
    return atomic_load_explicit(&dli.query_count, memory_order_relaxed);
}

unsigned DLI_JoinCount(void)
{
    return atomic_load_explicit(&dli.join_count, memory_order_relaxed);
}

unsigned DLI_CurrentGeneration(void)
{
    return dli.current ? dli.current->pub.generation : 0;
}

bool DLI_CancelPending(void)
{
    bool pending;
    pthread_mutex_lock(&dli.lock);
    pending = dli.progress.cancel_requested;
    pthread_mutex_unlock(&dli.lock);
    return pending;
}

void DLI_TestInjectCacheFault(dli_fault_t fault)
{
    dli.injected_fault = fault;
}

void DLI_NoteQuery(void)
{
    atomic_fetch_add_explicit(&dli.query_count, 1, memory_order_relaxed);
}

bool DLI_IsBusy(void)
{
    bool busy;
    pthread_mutex_lock(&dli.lock);
    busy = dli.progress.active || dli.job_pending;
    pthread_mutex_unlock(&dli.lock);
    return busy;
}

int DLI_BrowserEntryCount(void)
{
    const dli_snapshot_t *s = DLI_GetSnapshot();
    return s->num_files;
}

const dli_file_t *DLI_BrowserEntry(int index)
{
    const dli_snapshot_t *s = DLI_GetSnapshot();
    if (index < 0 || index >= s->num_files)
        return NULL;
    return &s->files[index];
}

static void dli_collect_roots(dli_job_t *job)
{
    job->num_roots = 0;

    const char *cand[2] = { sys_basedir ? sys_basedir->string : NULL,
                            sys_homedir ? sys_homedir->string : NULL };
    for (int i = 0; i < 2; i++) {
        if (!cand[i] || !cand[i][0])
            continue;
        if (job->num_roots >= DLI_MAX_ROOTS)
            break;
        bool dup = false;
        for (int j = 0; j < job->num_roots; j++)
            if (!Q_stricmp(job->roots[j].os_path, cand[i]))
                dup = true;
        if (dup)
            continue;
        /* Store an absolute, normalized root: `sys_basedir` is often "."
         * and a relative root makes every diagnostic ambiguous. */
        char abs[MAX_OSPATH];
        if (!_fullpath(abs, cand[i], sizeof(abs)))
            Q_strlcpy(abs, cand[i], sizeof(abs));
        FS_ReplaceSeparators(abs, '/');
        Q_strlcpy(job->roots[job->num_roots].os_path, abs, MAX_OSPATH);
        job->roots[job->num_roots].home = (i == 1);
        job->num_roots++;
    }

    Q_strlcpy(job->base_game, BASEGAME, sizeof(job->base_game));
    Q_strlcpy(job->active_game, fs_game && fs_game->string[0]
              ? fs_game->string : BASEGAME, sizeof(job->active_game));
}

void DLI_RequestRefresh(unsigned reasons, bool force)
{
    if (!dli.initialized)
        return;

    pthread_mutex_lock(&dli.lock);
    bool busy = dli.progress.active || dli.job_pending;
    pthread_mutex_unlock(&dli.lock);

    if (busy) {
        /* A superseding request is remembered, not stacked: the worker stays
         * serial and the newest intent wins once the current pass ends. */
        dli.request_queued = true;
        dli.queued_reasons |= reasons;
        dli.queued_force = dli.queued_force || force;
        return;
    }

    dli_job_t job;
    memset(&job, 0, sizeof(job));
    dli_collect_roots(&job);
    job.window_days = cl_game_stats_days ? cl_game_stats_days->integer : 7;
    job.cutoff      = DLI_LocalCalendarCutoff(job.window_days);
    job.reasons     = reasons;
    job.force       = force || (reasons & DLI_REASON_REBUILD_ALL) != 0;
    job.generation  = ++dli.next_generation;

    if (cl_game_stats_debug && cl_game_stats_debug->integer >= 2)
        Com_Printf("Demo Library: queued generation %u (reasons 0x%x, force %d, "
                   "window %d day(s), %d root(s))\n",
                   job.generation, reasons, (int)job.force,
                   job.window_days, job.num_roots);

    pthread_mutex_lock(&dli.lock);
    dli.job         = job;
    dli.job_pending = true;
    pthread_mutex_unlock(&dli.lock);
    pthread_cond_signal(&dli.cond);
}

void DLI_RequestCancelForMapLoad(void)
{
    if (!dli.initialized)
        return;
    /* Signal and return.  The map-loading path never waits for a join, and
     * the previous snapshot stays readable until a new one is published.
     * The token is stamped with the newest generation ISSUED, so a job that
     * is queued but not yet started is cancelled too, and a job created
     * afterwards gets a higher generation and is unaffected. */
    pthread_mutex_lock(&dli.lock);
    unsigned newest = dli.next_generation;
    dli.progress.cancel_requested = true;
    dli.job_pending = false;
    pthread_mutex_unlock(&dli.lock);

    unsigned prev = atomic_load_explicit(&dli.cancel_generation,
                                         memory_order_relaxed);
    while (prev < newest &&
           !atomic_compare_exchange_weak_explicit(&dli.cancel_generation,
                                                  &prev, newest,
                                                  memory_order_release,
                                                  memory_order_relaxed))
        ;   /* monotonic: never lower an existing cancellation */

    dli.request_queued = false;
}

/* Build a NEW generation carrying the same file metadata and no match
 * facts.  The published snapshot is immutable, so a clear may never edit it
 * in place: it is a transaction that either commits a fresh generation or
 * changes nothing at all. */
static dli_generation_t *dli_clone_without_facts(const dli_generation_t *src)
{
    dli_generation_t *g = calloc(1, sizeof(*g));
    if (!g)
        return NULL;

    g->pub = src->pub;
    g->pub.stat_facts_reused = 0;
    g->pub.stat_facts_parsed = 0;
    g->pub.stat_duplicates_exact = 0;
    g->pub.stat_duplicates_maybe = 0;

    if (src->store.num_roots &&
        !dli_reserve((void **)&g->store.roots, &g->store.cap_roots,
                     src->store.num_roots, sizeof(dli_root_t))) {
        dli_generation_free(g);
        return NULL;
    }
    for (int i = 0; i < src->store.num_roots; i++) {
        g->store.roots[i].os_path = dli_strdup(src->store.roots[i].os_path);
        g->store.roots[i].home    = src->store.roots[i].home;
        g->store.num_roots++;
    }

    if (src->store.num_files &&
        !dli_reserve((void **)&g->store.files, &g->store.cap_files,
                     src->store.num_files, sizeof(dli_file_t))) {
        dli_generation_free(g);
        return NULL;
    }
    for (int i = 0; i < src->store.num_files; i++) {
        const dli_file_t *s = &src->store.files[i];
        dli_file_t *d = &g->store.files[i];
        memset(d, 0, sizeof(*d));
        d->root_id  = s->root_id;
        d->size     = s->size;
        d->mtime    = s->mtime;
        d->type     = s->type;
        d->quality  = s->quality;
        d->flags    = s->flags & ~(DLI_F_FACTS_PRESENT | DLI_F_FACTS_PARTIAL |
                                   DLI_F_DUPLICATE_EXACT | DLI_F_DUPLICATE_MAYBE);
        d->segment_count = s->segment_count;
        d->meta_version  = s->meta_version;
        d->fact_version  = -1;
        d->first_segment = 0;
        d->num_segments  = 0;
        d->content_digest = s->content_digest;
        d->duplicate_of  = -1;
        d->game_dir = dli_strdup(s->game_dir);
        d->rel_path = dli_strdup(s->rel_path);
        d->os_path  = dli_strdup(s->os_path);
        d->vfs_path = s->vfs_path ? dli_strdup(s->vfs_path) : NULL;
        d->filename = dli_strdup(s->filename);
        d->display_path = dli_strdup(s->display_path);
        d->display_filename = dli_strdup(s->display_filename);
        d->map = dli_strdup(s->map);
        d->pov = dli_strdup(s->pov);
        d->mod = dli_strdup(s->mod);
        d->players = dli_strdup(s->players);
        d->maps = dli_strdup(s->maps);
        d->mods = dli_strdup(s->mods);
        d->pov_keys = dli_strdup(s->pov_keys);
        g->store.num_files++;
    }

    dli_publish_pointers(g);
    return g;
}

dli_txn_result_t DLI_ClearMatchFacts(void)
{
    if (!dli.initialized || !dli.current)
        return DLI_TXN_NOTHING_TO_DO;
    if (!dli.current->store.num_segments && !dli.current->store.num_parts)
        return DLI_TXN_NOTHING_TO_DO;

    dli_generation_t *cand = dli_clone_without_facts(dli.current);
    if (!cand)
        return DLI_TXN_FAILED;

    /* A newer generation, so a worker result stamped before this clear can
     * never overwrite it, and every consumer notices the change. */
    cand->pub.generation = ++dli.next_generation;
    cand->pub.built_at   = (int64_t)time(NULL);

    if (!dli_cache_save(cand)) {
        /* Nothing committed: the live snapshot and the on-disk cache are
         * both exactly as they were. */
        dli_generation_free(cand);
        return DLI_TXN_FAILED;
    }

    dli_generation_free(dli.retiring);
    dli.retiring = dli.current;
    dli.current  = cand;
    dli.intro_proj_ready = false;
    return DLI_TXN_OK;
}

void DLI_Frame(void)
{
    if (!dli.initialized)
        return;

    /* Automatic refresh is OFF by default, and even when it is on it runs
     * only on an eligible cold idle start.  `Com_IsColdIdleStartup()` is the
     * single classifier: it is false the moment any explicit late command
     * (+map, connect, demo, cinematic, URL) is present, so this needs no
     * second, drifting allow-list of its own. */
    static bool cold_start_considered;
    if (!cold_start_considered) {
        cold_start_considered = true;
        if (cl_game_stats_auto && cl_game_stats_auto->integer &&
            Com_IsColdIdleStartup())
            DLI_RequestRefresh(DLI_REASON_STARTUP, false);
    }

    /* One publish per frame at most, and the previous snapshot is only freed
     * after a full frame has passed so a consumer that held it across the
     * frame boundary can never read freed memory. */
    if (dli.retiring) {
        dli_generation_free(dli.retiring);
        dli.retiring = NULL;
    }

    dli_generation_t *done = NULL;
    unsigned done_gen = 0;
    pthread_mutex_lock(&dli.lock);
    if (dli.completed) {
        done = dli.completed;
        done_gen = dli.completed_generation;
        dli.completed = NULL;
    }
    pthread_mutex_unlock(&dli.lock);

    if (done) {
        if (dli.current && done_gen <= dli.current->pub.generation) {
            /* A late generation must never replace a newer published one. */
            dli_generation_free(done);
        } else {
            done->pub.built_at = (int64_t)time(NULL);
            /* Legacy files are retired only AFTER the v3 cache has actually
             * committed.  Removing them first would trade a duplicated cache
             * for no cache at all if the commit then failed. */
            if (dli_cache_save(done))
                dli_retire_legacy(done);
            dli.retiring = dli.current;
            dli.current  = done;

            /* Diagnostics cost exactly one integer test while they are off:
             * no counter is collected, no string is built, nothing is
             * measured that nobody asked for. */
            if (cl_game_stats_debug && cl_game_stats_debug->integer >= 1)
                Com_Printf("Demo Library: published generation %u — "
                           "%d catalogued, %d eligible, %d metadata parsed, "
                           "%d facts parsed, %d reused, %lld bytes read\n",
                           done->pub.generation, done->pub.stat_discovered,
                           done->pub.stat_eligible, done->pub.stat_meta_parsed,
                           done->pub.stat_facts_parsed,
                           done->pub.stat_meta_reused,
                           (long long)done->pub.stat_bytes_parsed);
        }
    }

    /* Prepare the Intro projection HERE, on the main thread, when anything
     * it depends on changes.  The draw path must never run a corpus query;
     * it copies this typed, generation-stamped value. */
    {
        const char *name = Cvar_VariableString("name");
        int days = cl_game_stats_days ? cl_game_stats_days->integer : 7;
        unsigned gen = dli.current ? dli.current->pub.generation : 0;
        if (!dli.intro_proj_ready || gen != dli.intro_proj_generation ||
            days != dli.intro_proj_days ||
            strcmp(name, dli.intro_proj_name)) {
            DLI_BuildIntroProjection(&dli.intro_proj);
            dli.intro_proj_generation = gen;
            dli.intro_proj_days = days;
            Q_strlcpy(dli.intro_proj_name, name, sizeof(dli.intro_proj_name));
            dli.intro_proj_ready = true;
        }
    }

    if (dli.request_queued && !DLI_IsBusy()) {
        unsigned reasons = dli.queued_reasons;
        bool force = dli.queued_force;
        dli.request_queued = false;
        dli.queued_reasons = 0;
        dli.queued_force = false;
        DLI_RequestRefresh(reasons, force);
    }
}

/* ------------------------------------------------------------------ */
/* Commands                                                            */
/* ------------------------------------------------------------------ */

bool DLI_GetIntroProjection(dli_intro_projection_t *out)
{
    if (!out)
        return false;
    /* O(1): a copy of a value prepared at a safe main-thread stage. */
    *out = dli.intro_proj;
    return dli.intro_proj_ready && out->valid;
}

void DLI_FormatInfo(char *out, size_t out_size)
{
    const dli_snapshot_t *s = DLI_GetSnapshot();
    dli_progress_t pr = DLI_GetProgress();

    char roots[512] = "";
    for (int i = 0; i < s->num_roots; i++) {
        Q_strlcat(roots, s->roots[i].os_path, sizeof(roots));
        if (i + 1 < s->num_roots)
            Q_strlcat(roots, " | ", sizeof(roots));
    }

    /* A measured 0 ms from a phase that did no work still reads as a
     * number.  A phase that parsed nothing is idle, and says so. */
    char parsed[32];
    if (s->stat_meta_parsed || s->stat_facts_parsed)
        Q_snprintf(parsed, sizeof(parsed), "%d ms", s->stat_parse_ms);
    else
        Q_strlcpy(parsed, "idle (nothing parsed)", sizeof(parsed));

    Q_snprintf(out, out_size,
        "cache path      : %s (FS_PATH_BASE)\n"
        "schema/decoders : v%d meta=%d facts=%d\n"
        "generation      : %u  cache bytes %lld  memory %lld\n"
        "roots           : %s\n"
        "window          : %d day(s), cutoff %lld (local calendar)\n"
        "catalog         : %d discovered, %d stats-eligible\n"
        "metadata        : %d reused, %d parsed, %d broken\n"
        "facts           : %d reused, %d parsed, %d outside window\n"
        "duplicates      : %d exact, %d candidates\n"
        "build           : walk %d ms, parse %s, total %d ms\n"
        "root walks      : %d\n"
        "stats extra directory walks: %d\n"
        "intro extra directory walks: %d\n"
        "legacy caches   : %d seen, %d removed\n"
        "worker          : %s%s\n",
        DLI_CACHE_PATH, DLI_SCHEMA_VERSION,
        DLI_META_DECODER_VERSION, DLI_FACT_DECODER_VERSION,
        s->generation, (long long)s->stat_cache_bytes,
        (long long)s->stat_memory_bytes,
        roots[0] ? roots : "(none)",
        s->stat_window_days, (long long)s->stat_cutoff,
        s->stat_discovered, s->stat_eligible,
        s->stat_meta_reused, s->stat_meta_parsed, s->stat_broken,
        s->stat_facts_reused, s->stat_facts_parsed, s->stat_skipped_window,
        s->stat_duplicates_exact, s->stat_duplicates_maybe,
        s->stat_walk_ms, parsed, s->stat_total_ms,
        s->stat_root_walks,
        s->stat_stats_extra_walks, s->stat_intro_extra_walks,
        s->stat_legacy_caches_seen, s->stat_legacy_caches_removed,
        pr.active ? "running" : "idle",
        pr.cancel_requested ? " (cancel requested)" : "");

    /* Observed work, not intent.  "Intro echoes: 0" without a reason cannot
     * tell "no qualifying match" from "no room beside the panel", and the
     * timeline fixture cannot answer either question because it is fed a
     * layout nobody measured. */
    gsi_diag_t gd;
    GSIntro_GetDiagnostics(&gd);
    static const char *const why[GSI_WHY_COUNT] = {
        "drew an echo",
        "statistics or the intro card master is off",
        "no live intro",
        "no qualifying personal match",
        "intro gain is zero",
        "nothing schedulable in this track",
        "between echoes",
        "no valid anchor beside the composition",
    };
    size_t at = strlen(out);
    Q_snprintf(out + at, out_size > at ? out_size - at : 0,
        "intro echoes    : %s\n"
        "  menu frames   : %d modern, %d on main, %d with a panel\n"
        "  last frame    : canvas %dx%d panel %d,%d %dx%d logo %d,%d %dx%d status y=%d\n"
        "  clock         : t=%.2f of %.2f (tail %.2f), matches %d\n"
        "  decision      : scheduled %d, drawn since last report %d, %s%s\n",
        gd.seen ? "director ran" : "director NEVER ran this session",
        gd.menu_frames, gd.main_frames, gd.panel_frames,
        gd.layout.width, gd.layout.height,
        gd.layout.panel_x, gd.layout.panel_y,
        gd.layout.panel_w, gd.layout.panel_h,
        gd.layout.logo_x, gd.layout.logo_y,
        gd.layout.logo_w, gd.layout.logo_h,
        gd.layout.status_y,
        gd.visual_seconds, gd.duration_seconds, gd.tail_seconds, gd.matches,
        gd.scheduled, gd.drew,
        (gd.why >= 0 && gd.why < GSI_WHY_COUNT) ? why[gd.why] : "?",
        gd.why == GSI_WHY_NO_VALID_ANCHOR ? " (every candidate refused)" : "");
}

static void DLI_Refresh_f(void)
{
    DLI_RequestRefresh(DLI_REASON_USER, false);
    Com_Printf("Demo Library: incremental refresh requested.\n");
}

static void DLI_Rebuild_f(void)
{
    DLI_RequestRefresh(DLI_REASON_USER | DLI_REASON_REBUILD_FACTS, true);
    Com_Printf("Demo Library: rebuild of the current window requested.\n");
}

static void DLI_CacheClear_f(void)
{
    switch (DLI_ClearMatchFacts()) {
    case DLI_TXN_OK:
        Com_Printf("Demo Library: match facts cleared; file metadata and all "
                   "user state kept.\n");
        break;
    case DLI_TXN_NOTHING_TO_DO:
        Com_Printf("Demo Library: no match facts to clear.\n");
        break;
    default:
        Com_WPrintf("Demo Library: clearing match facts FAILED; the cache and "
                    "the live snapshot are unchanged.\n");
        break;
    }
}

/* Result accounting for the CURRENT tracked identity.  Every recognized match
 * has exactly one W/L/D outcome; unresolved candidates are reported outside
 * the match denominator together with the reason they were withheld. */
static void DLI_ResultInfo_f(void)
{
    static const char *const reason_name[DLI_RR_COUNT] = {
        "none", "no_final_scoreboard", "unsupported_scoreboard",
        "truncated_scoreboard", "ambiguous_row_identity",
        "incomplete_scoreboard", "score_conflict", "stale_scoreboard",
    };

    dli_stats_query_t q;
    memset(&q, 0, sizeof(q));
    DLI_NormalizeAliasSet(cl_game_stats_names ? cl_game_stats_names->string : "",
                          Cvar_VariableString("name"), &q.aliases);
    q.cutoff = DLI_LocalCalendarCutoff(cl_game_stats_days
                                       ? cl_game_stats_days->integer : 7);
    q.min_size = DLI_MinDemoSizeBytes();

    static dli_stats_result_t res;
    if (!DLI_QueryGameStats(DLI_GetSnapshot(), &q, &res)) {
        Com_Printf("Demo Library: no snapshot to query.\n");
        return;
    }

    Com_Printf("tracked aliases : %d\n", q.aliases.count);
    Com_Printf("real matches    : %d\n", res.real_matches);
    Com_Printf("W / L / D       : %d / %d / %d\n",
               res.wins, res.losses, res.draws);
    /* A result with nobody on the other side of it is not a result, so the
     * opponent count belongs next to the record rather than one tab away. */
    Com_Printf("opponents named : %d\n", res.num_opponents);
    Com_Printf("excluded by size: %d (under %d KB)\n",
               res.excluded_too_small,
               cl_game_stats_min_size_kb ? cl_game_stats_min_size_kb->integer : 40);
    if (DLI_GetSnapshot()->stat_board_rows_dropped)
        Com_Printf("board rows dropped: %d (a cache disagreed with itself)\n",
                   DLI_GetSnapshot()->stat_board_rows_dropped);
    Com_Printf("unresolved candidates: %d (not matches)\n",
               res.unresolved_candidates);
    Com_Printf("from scoreboard : %d\n", res.results_from_scoreboard);
    for (int i = 1; i < DLI_RR_COUNT; i++)
        if (res.reasons[i])
            Com_Printf("  reason %-22s %d\n", reason_name[i], res.reasons[i]);
    Com_Printf("frags / deaths  : %d / %d\n", res.frags, res.deaths);
    Com_Printf("observed sessions: %d\n", res.observed_sessions);

    /* Per-match evidence, so a result can be checked against the demo file it
     * came from instead of being taken on trust. */
    const dli_snapshot_t *s = DLI_GetSnapshot();
    int shown = 0;
    for (int i = 0; i < res.num_opponents && i < 10; i++)
        Com_Printf("  vs %-18s %d match(es), %d-%d-%d\n",
                   res.opponents[i].key, res.opponents[i].b.count,
                   res.opponents[i].b.wins, res.opponents[i].b.losses,
                   res.opponents[i].b.draws);

    for (int i = 0; i < res.num_rows && shown < 40; i++) {
        const dli_match_row_t *r = &res.rows[i];
        if (r->result == DLI_RESULT_UNKNOWN)
            continue;
        const dli_file_t *f = (r->file_index >= 0 && r->file_index < s->num_files)
                            ? &s->files[r->file_index] : NULL;
        const dli_epoch_t *ep = (r->epoch_index >= 0 && r->epoch_index < s->num_epochs)
                              ? &s->epochs[r->epoch_index] : NULL;
        Com_Printf("  %-7s %-9s %-10s %s/%s\n",
                   r->result == DLI_RESULT_WIN  ? "WIN"  :
                   r->result == DLI_RESULT_LOSS ? "LOSS" : "DRAW",
                   ep && ep->scoreboard_adapter == DLI_ADAPTER_OPENTDM ? "opentdm" :
                   ep && ep->scoreboard_adapter == DLI_ADAPTER_OPENFFA ? "openffa" :
                                                                        "baseq2",
                   r->map,
                   f && f->game_dir ? f->game_dir : "?",
                   f && f->rel_path ? f->rel_path : "?");
        shown++;
    }
}

static void DLI_Info_f(void)
{
    char buf[2048];
    DLI_FormatInfo(buf, sizeof(buf));

    /* Printed one line at a time.  A single multi-kilobyte Com_Printf is at
     * the mercy of whatever the console layer does with a long payload, and a
     * diagnostic that silently prints nothing is worse than no diagnostic —
     * this was observed emitting an empty block once a map was loaded. */
    char *p = buf;
    while (*p) {
        char *nl = strchr(p, '\n');
        if (nl)
            *nl = 0;
        Com_Printf("%s\n", p);
        if (!nl)
            break;
        p = nl + 1;
    }
}

static const cmdreg_t dli_cmds[] = {
    { "game_stats_refresh",     DLI_Refresh_f    },
    { "game_stats_rebuild",     DLI_Rebuild_f    },
    { "game_stats_cache_clear", DLI_CacheClear_f },
    { "game_stats_info",        DLI_Info_f       },
    { "game_stats_results",     DLI_ResultInfo_f },
    { NULL }
};

/* ------------------------------------------------------------------ */
/* Lifecycle                                                           */
/* ------------------------------------------------------------------ */

int64_t DLI_MinDemoSizeBytes(void)
{
    int kb = cl_game_stats_min_size_kb ? cl_game_stats_min_size_kb->integer : 40;
    if (kb < 1)
        kb = 1;                 /* the floor the setting advertises */
    return (int64_t)kb * 1024;
}

void DLI_Init(void)
{
    if (dli.initialized)
        return;

    memset(&dli, 0, sizeof(dli));

    cl_game_stats_auto = Cvar_Get("cl_game_stats_auto", "0",
                                  CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_game_stats_days = Cvar_Get("cl_game_stats_days", "7",
                                  CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    /* A few kilobytes of demo is somebody connecting and leaving.  Default 40
     * KiB; the floor is 1 KiB and there is no ceiling, because how big a match
     * has to be is the player's judgement, not ours. */
    cl_game_stats_min_size_kb = Cvar_Get("cl_game_stats_min_size_kb", "40",
                                         CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_game_stats_names = Cvar_Get("cl_game_stats_names", "",
                                   CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_game_stats_intro = Cvar_Get("cl_game_stats_intro", "1",
                                   CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_game_stats_intro_greeting = Cvar_Get("cl_game_stats_intro_greeting", "1",
                                   CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_game_stats_intro_last_game = Cvar_Get("cl_game_stats_intro_last_game", "1",
                                   CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_game_stats_intro_matches = Cvar_Get("cl_game_stats_intro_matches", "1",
                                   CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_game_stats_intro_results = Cvar_Get("cl_game_stats_intro_results", "1",
                                   CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_game_stats_intro_combat = Cvar_Get("cl_game_stats_intro_combat", "1",
                                   CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_game_stats_intro_kill_weapon = Cvar_Get("cl_game_stats_intro_kill_weapon", "1",
                                   CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_game_stats_intro_death_weapon = Cvar_Get("cl_game_stats_intro_death_weapon", "1",
                                   CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_game_stats_intro_items = Cvar_Get("cl_game_stats_intro_items", "1",
                                   CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_game_stats_intro_map = Cvar_Get("cl_game_stats_intro_map", "1",
                                   CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_game_stats_intro_mod = Cvar_Get("cl_game_stats_intro_mod", "1",
                                   CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_game_stats_intro_opponent = Cvar_Get("cl_game_stats_intro_opponent", "1",
                                   CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    /* Diagnostics are session-only by project policy: accepted from the
     * command line or console for this process, never loaded from or written
     * to a cfg, and costing nothing while it is zero. */
    cl_game_stats_debug = Cvar_Get("cl_game_stats_debug", "0",
                                   CVAR_SESSION_ONLY);

    pthread_mutex_init(&dli.lock, NULL);
    pthread_cond_init(&dli.cond, NULL);

    Cmd_Register(dli_cmds);

    /* Publish the cached snapshot immediately so every consumer has real data
     * before any worker runs — and so `cl_game_stats_auto 0` genuinely means
     * zero background work rather than "work you cannot see". */
    dli.current = dli_cache_load();
    dli.next_generation = dli.current ? dli.current->pub.generation : 0;

    if (pthread_create(&dli.worker, NULL, dli_worker_main, NULL) == 0)
        dli.worker_running = true;

    dli.initialized = true;
}

void DLI_Shutdown(void)
{
    if (!dli.initialized)
        return;

    /* The ONE place allowed to join. */
    atomic_store_explicit(&dli.cancel_generation, UINT_MAX,
                          memory_order_release);
    pthread_mutex_lock(&dli.lock);
    dli.terminate = true;
    dli.job_pending = false;
    pthread_mutex_unlock(&dli.lock);
    pthread_cond_signal(&dli.cond);

    if (dli.worker_running) {
        pthread_join(dli.worker, NULL);
        dli.worker_running = false;
        atomic_fetch_add_explicit(&dli.join_count, 1, memory_order_relaxed);
    }

    Cmd_Deregister(dli_cmds);

    dli_generation_free(dli.completed);
    dli_generation_free(dli.retiring);
    dli_generation_free(dli.current);
    dli.completed = dli.retiring = dli.current = NULL;

    pthread_mutex_destroy(&dli.lock);
    pthread_cond_destroy(&dli.cond);
    dli.initialized = false;
}
