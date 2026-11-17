/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

/*
 * avfx_surface_volumes.c — AVFX Surface Volumes / Объёмный пар и дым (client).
 *
 * ONE deep client module.  It owns:
 *
 *   - the authoritative REGION document (regions, per-region schema, face-local
 *     source points);
 *   - the strict, non-executable `.q2sv` v1 container, its parser and its
 *     transactional writer;
 *   - preset-bound storage identity (mod / map / BSP checksum / generation);
 *   - undo / redo transactions and dirty / revert / save state;
 *   - exact surface picking through the ONE topology authority (a narrow
 *     Adapter over the accepted Surface Drawing behaviour, never a second
 *     BSP scan and never Q2DR storage);
 *   - the editor overlay and its input ownership;
 *   - the immutable resolved generation the renderer consumes.
 *
 * It owns NO GL.  Candidate lobes, the volume noise, the buffers, the single
 * production program and the late translucent draw belong to
 * src/refresh/avfx_surface_volumes.c.
 *
 * Four properties are load-bearing and asserted by
 * tools/check_avfx_surface_volumes_contract.py rather than left to review:
 *
 *   1. `CL_AvfxSurfaceVolumes_PublishFrame()` is a CHEAP SEAM — it publishes an
 *      immutable pointer/generation plus scalars and nothing else.  No file
 *      I/O, no parse/hash, no BSP/topology scan, no candidate/noise generation,
 *      no GL allocation/upload/compile, no worker wait.  Resolution happens in
 *      `CL_AvfxSurfaceVolumes_Frame()`, and only when the document actually
 *      changed.
 *   2. The container is a BYTE contract, so the open flags are part of it and
 *      are checked at the call site (Hard Rule #51: the FS_FLAG_TEXT defect
 *      this project already paid for).
 *   3. Everything is inert when the master is off and the editor is closed.
 *   4. Lifecycle decisions come from the per-frame SNAPSHOT, never from a cvar
 *      `changed` callback — the exact gap that made Surface Coverings draw
 *      nothing until a map restart (Hard Rule #58).
 */

#include "client.h"
#include "avfx_surface_volumes.h"
#include "avfx.h"
#include "dialog_pixels.h"
#include "interface_font.h"
#include "common/files.h"
#include "common/zone.h"
#include "common/q2prox_surface_topology.h"
#include "common/q2prox_config_ownership.h"

#include <stdio.h>

/* ================================================================== */
/* Constants                                                          */
/* ================================================================== */

#define Q2SV_DIR            "q2pro-x/avfx/surface_volumes/"
#define Q2SV_EXT            ".q2sv"
#define Q2SV_HEADER_BYTES   128
/* Sidecar/shape rel paths exceed MAX_QPATH (64): `user/mod/<slot>/<mod>/<map>-
 * <csum>-<gen>.q2sv` reaches ~134 bytes with 31-byte sanitized components.  A
 * silently truncated path is a DIFFERENT FILE IDENTITY — and appending ".tmp"
 * to an already-full buffer collapses the temp onto the primary, so the
 * "atomic" transaction's failure cleanup DELETED the primary (found by the
 * transaction fixture on 2026-08-14).  Every rel buffer uses this size and
 * both path builders fail CLOSED (empty string) on overflow. */
#define Q2SV_PATH_MAX       192
#define Q2SV_UNDO_LEVELS    32
#define Q2SV_PICK_RANGE_WU  4096.0f
/* Minimum spacing between two painted source points, in world units.  Without
 * it a single drag would store thousands of coincident points that all resolve
 * to the same lobe cluster. */
#define Q2SV_POINT_SPACING  12.0f
/* How many bundle references (one per map) a single preset slot may carry. */
#define Q2SV_MAX_REFS       256

/* Chunk ids of the bounded container.  An id outside this set is a REQUIRED
 * unknown chunk and therefore a hard failure. */
#define Q2SV_CHUNK_RGNS     MakeRawLong('R', 'G', 'N', 'S')
#define Q2SV_CHUNK_PNTS     MakeRawLong('P', 'N', 'T', 'S')

#define Q2SV_REGION_BYTES   172
#define Q2SV_POINT_BYTES    12

/* ================================================================== */
/* Document model                                                     */
/* ================================================================== */

typedef struct {
    int32_t bsp_face;
    float   u, v;          /* canonical FaceBasis coordinates of that face */
} q2sv_point_t;

typedef struct {
    bool     enabled;
    uint8_t  direction;
    uint32_t seed;
    char     name[Q2SV_MAX_NAME];
    float    f[Q2SV_FIELD_COUNT];
    int      first_point;
    int      num_points;
} q2sv_region_t;

typedef struct {
    q2sv_region_t *regions;
    int            num_regions, cap_regions;
    q2sv_point_t  *points;
    int            num_points, cap_points;
    uint32_t       revision;          /* ANY change: undo/save identity */
    uint32_t       struct_revision;   /* points/regions/seed/direction only */
    bool           dirty;
} q2sv_doc_t;

typedef struct {
    char     mod[32];
    char     map[32];
    uint32_t checksum;
    bool     valid;
} q2sv_identity_t;

/* One bundle reference exactly as the cfg carries it. */
typedef struct {
    char          mod[32];
    char          map[32];
    uint32_t      checksum;
    uint32_t      generation;
    unsigned char sha256[32];
} q2sv_ref_t;

/* ================================================================== */
/* The ONE field table: defaults, ranges, labels                      */
/* ================================================================== */

typedef struct {
    const char *key;        /* stable id, used by diagnostics only */
    const char *en, *ru;
    float def, lo, hi, step;
    int   precision;
} q2sv_field_desc_t;

/* TZ §11.4 per-region schema.  This table is the single authority: the parser
 * clamps through it, the editor edits through it, the writer stores in this
 * order and the contract guard compares against it. */
static const q2sv_field_desc_t q2sv_field_table[Q2SV_FIELD_COUNT] = {
 { "color_r",       "Red",              "Красный",           0.78f,  0.0f,   1.0f,    0.01f, 2 },
 { "color_g",       "Green",            "Зелёный",           0.82f,  0.0f,   1.0f,    0.01f, 2 },
 { "color_b",       "Blue",             "Синий",             0.86f,  0.0f,   1.0f,    0.01f, 2 },
 { "intensity",     "Intensity",        "Яркость",           1.00f,  0.0f,   4.0f,    0.05f, 2 },
 { "density",       "Density",          "Плотность",         1.00f,  0.0f,   4.0f,    0.05f, 2 },
 { "opacity",       "Opacity",          "Непрозрачность",    0.55f,  0.0f,   1.0f,    0.01f, 2 },
 { "size",          "Size",             "Размер",            1.00f,  0.10f,  8.0f,    0.05f, 2 },
 { "size_variation","Size variation",   "Разброс размера",   0.35f,  0.0f,   1.0f,    0.01f, 2 },
 { "source_width",  "Source width",     "Ширина источника",  1.00f,  0.10f,  8.0f,    0.05f, 2 },
 { "edge_softness", "Edge softness",    "Мягкость края",     0.65f,  0.0f,   1.0f,    0.01f, 2 },
 { "plume_height",  "Plume height",     "Высота столба",     96.0f,  8.0f,   1024.0f, 4.0f,  0 },
 { "lifetime",      "Lifetime",         "Время жизни",       4.50f,  0.25f,  30.0f,   0.25f, 2 },
 { "rise_speed",    "Rise speed",       "Скорость подъёма",  18.0f,  0.0f,   256.0f,  1.0f,  0 },
 { "normal_push",   "Normal push",      "Толчок по нормали", 0.35f,  0.0f,   1.0f,    0.01f, 2 },
 { "buoyancy",      "Buoyancy blend",   "Всплытие",          0.75f,  0.0f,   1.0f,    0.01f, 2 },
 { "drift_speed",   "Drift speed",      "Скорость сноса",    6.0f,   0.0f,   128.0f,  1.0f,  0 },
 { "drift_angle",   "Drift angle",      "Направление сноса", 0.0f,   0.0f,   359.9f,  5.0f,  0 },
 { "turb_amount",   "Turbulence",       "Турбулентность",    0.45f,  0.0f,   2.0f,    0.05f, 2 },
 { "turb_scale",    "Turbulence scale", "Масштаб турб.",     0.08f,  0.005f, 0.5f,    0.005f,3 },
 { "turb_speed",    "Turbulence speed", "Скорость турб.",    0.20f,  0.0f,   4.0f,    0.05f, 2 },
 { "spread",        "Spread",           "Рассеивание",       0.35f,  0.0f,   2.0f,    0.05f, 2 },
 { "dissipation",   "Dissipation",      "Рассасывание",      1.00f,  0.10f,  4.0f,    0.05f, 2 },
 { "light_response","Lighting response","Отклик на свет",    0.65f,  0.0f,   2.0f,    0.05f, 2 },
};

/* ================================================================== */
/* Module state                                                       */
/* ================================================================== */

typedef enum { Q2SV_MODE_PAINT = 0, Q2SV_MODE_NAVIGATE } q2sv_mode_t;
typedef enum { Q2SV_TOOL_ADD = 0, Q2SV_TOOL_ERASE }      q2sv_tool_t;

typedef struct {
    bool            initialized;
    bool            editor_open;
    q2sv_mode_t     mode;
    q2sv_tool_t     tool;
    bool            painting;
    int             cursor_x, cursor_y;
    int             queued_motion;
    int             picks_this_frame;

    q2sv_doc_t      doc;
    q2sv_identity_t id;
    bool            doc_loaded;
    uint32_t        doc_generation;      /* validated sidecar generation, 0 = none */
    unsigned char   doc_sha256[32];
    q2sv_owner_t    owner;
    int             owner_slot;
    char            owner_shipped[32];

    int             selected;            /* selected region index, -1 = none */
    int             field_scroll;
    bool            rename_active;
    char            rename_buf[Q2SV_MAX_NAME];

    /* undo/redo: whole-document snapshots (a document is small and bounded) */
    q2sv_doc_t      undo[Q2SV_UNDO_LEVELS];
    int             undo_count, undo_head;
    q2sv_doc_t      redo[Q2SV_UNDO_LEVELS];
    int             redo_count;

    /* the resolved immutable generation the renderer holds */
    r_avfx_sv_region_t *res_regions;
    r_avfx_sv_source_t *res_sources;
    int                 res_num_regions, res_num_sources;
    uint32_t            res_generation;        /* STRUCTURAL generation */
    uint32_t            res_revision;          /* doc.revision the values match */
    uint32_t            res_struct_rev;        /* doc.struct_revision matched */
    uint32_t            res_params_generation; /* bumps on scalar-only edits */
    int                *res_doc_map;           /* resolved index -> doc index */
    uint32_t            res_identity_key;
    bool                res_valid;
    bool                res_has_sky_exit;
    /* Dirty authored edits remain fenced even if the user turns the effect
     * off before the renderer acknowledges them.  Trusted parsed/adopted data
     * starts false; a document touch sets true; successful accepted
     * persistence clears it. */
    bool                render_validation_required;

    float           anim_time;
    const char     *last_error;          /* bounded, printed once */
    unsigned        parse_failures;
    unsigned        saves_ok, saves_failed;

    /* preset load context */
    bool            preset_ctx_open;
    q2sv_owner_t    preset_ctx_owner;
    int             preset_ctx_slot;
    char            preset_ctx_shipped[32];
    /* the cfg's `// q2sv-set` family manifest, validated at EndPresetLoad */
    bool            preset_ctx_manifest;
    uint32_t        preset_ctx_manifest_count;
    unsigned char   preset_ctx_manifest_sha[32];
    bool            preset_ctx_invalid;
    q2sv_ref_t      preset_ctx_refs[Q2SV_MAX_REFS];
    int             preset_ctx_num_refs;

    /* Published reference set.  Preset parsing never writes this array: the
     * complete staged set replaces it only after every referenced generation
     * and the replacement dataset descriptor have validated. */
    q2sv_ref_t      refs[Q2SV_MAX_REFS];
    int             num_refs;
    q2sv_owner_t    refs_owner;
    int             refs_slot;
    char            refs_shipped[32];
} q2sv_state_t;

static q2sv_state_t s_sv;

/* Editor panel grabs.  Declared with the module state rather than beside the
 * overlay because the INPUT BARRIER — which runs on every transition, focus
 * loss, `vid_restart` and backend switch — has to release all of them, and a
 * latch the barrier cannot see is exactly what leaves an editor unable to
 * paint or stuck to the mouse. */
static bool s_drag_move;                 /* title-bar drag */
static int  s_drag_dx, s_drag_dy;
static int  s_drag_resize;               /* 1 right, 2 bottom, 3 corner */
static int  s_slider_act = -1;           /* field index being dragged, -1 none */
static int  s_slider_x, s_slider_w;      /* live track geometry of that row */
/* Undo honesty (PO bug 2026-08-13, «отмена не всегда работает»): an undo
 * entry is pushed only when a gesture FIRST CHANGES the document.  Eager
 * pushes filled the 32-deep ring with no-op states (a slider click that
 * never moved, a nudge at the range limit) and with one entry PER PAINTED
 * POINT — so Ctrl+Z either restored an identical document (looks dead) or
 * peeled one invisible point off a thirty-point stroke. */
static bool s_stroke_pushed;             /* this paint stroke owns an entry */
static bool s_slider_pushed;             /* this slider drag owns an entry */
/* Keyboard focus (PO round 4): a clicked slider stays SELECTED; left/right
 * nudge its value by the field's own step, up/down walk the list. */
static int      s_sel_field = -1;
static unsigned s_nudge_undo_ms;         /* coalesce undo across key repeat */

static cvar_t *sv_master;
static cvar_t *sv_quality;
static cvar_t *sv_gpu_budget;
static cvar_t *sv_max_lobes;
static cvar_t *sv_lod;
static cvar_t *sv_debug;

/* TEST ONLY: which save-transaction stage fails next (0 = none).
 * 1 temp create, 2 short write, 3 close, 4 read-back mismatch,
 * 5 atomic sidecar replace.  One-shot: consumed by the writer. */
static int s_sv_save_fail_stage;
/* TEST ONLY: one-shot preset transaction failures.  1 manifest/hash heap,
 * 2 independent-capacity validation, 3 descriptor persistence heap. */
static int s_sv_preset_fail_stage;
/* TEST ONLY: fx_bundle_ builds, resolves and saves a synthetic document inside
 * one console command, before the renderer can consume even one intervening
 * frame and acknowledge it.  This narrowly bypasses ONLY the renderer-ACK
 * precondition for that bundle transaction; every production caller still
 * requires the exact resident generation. */
static bool s_fx_bundle_trusted_doc;

/* TEST ONLY: the live sky-crossing runtime leg must never replace, dirty or
 * persist the player's authored document.  It publishes one fixture-owned
 * immutable snapshot instead.  Two static slots keep the previously published
 * bytes alive if the command is reissued before the renderer consumes a
 * replacement frame. */
typedef struct {
    r_avfx_sv_region_t region;
    r_avfx_sv_source_t source[8];      /* ring of sources = multi-lobe column */
    int                num_sources;
    bool               has_sky_exit;
    uint32_t generation, params_generation, identity_key, bsp_checksum;
} q2sv_sky_fixture_slot_t;
static q2sv_sky_fixture_slot_t s_fx_sky_slots[2];
static int      s_fx_sky_active_slot = -1;
static uint32_t s_fx_sky_serial;

static void sv_refuse_(const char *en, const char *ru);
static void sv_set_mode_(q2sv_mode_t mode);

static const char *L_(const char *en, const char *ru)
{
    return CL_MenuRussianDisplayEnabled() ? ru : en;
}

static int   clampi_(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }
static float clampf_(float v, float lo, float hi)
{
    if (!isfinite(v))
        return lo;
    return v < lo ? lo : (v > hi ? hi : v);
}

static uint32_t mix32_(uint32_t h, uint32_t v)
{
    h ^= v + 0x9e3779b9u + (h << 6) + (h >> 2);
    return h;
}

/* ================================================================== */
/* Cvars                                                              */
/* ================================================================== */

#define SV_FLAGS (CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL)

static void sv_register_cvars_(void)
{
    if (sv_master)
        return;
    sv_master     = Cvar_Get("cl_avfx_surface_volumes", "0", SV_FLAGS);
    sv_quality    = Cvar_Get("cl_avfx_surface_volumes_quality", "2", SV_FLAGS);
    sv_gpu_budget = Cvar_Get("cl_avfx_surface_volumes_gpu_budget_ms", "0.75", SV_FLAGS);
    sv_max_lobes  = Cvar_Get("cl_avfx_surface_volumes_max_lobes", "1400", SV_FLAGS);
    /* PO order 2026-08-13: an explicit LOD parameter.  0 = off, every figure
     * visible; 1..3 = only figures within a growing distance of the camera,
     * each fading as a WHOLE at its cutoff. */
    sv_lod        = Cvar_Get("cl_avfx_surface_volumes_lod", "0", SV_FLAGS);
    /* Session-only by the exact-name registry in q2prox_session_only.c: it is
     * never read from a cfg and never written by any config/preset writer. */
    sv_debug      = Cvar_Get("cl_avfx_surface_volumes_debug", "0", 0);
}

static int sv_doc_independent_regions_(const q2sv_doc_t *d)
{
    int count = 0;
    if (!d)
        return 0;
    for (int i = 0; i < d->num_regions; i++)
        if (d->regions[i].enabled && d->regions[i].num_points > 0)
            count++;
    return count;
}

static int sv_effective_quality_(void)
{
    return clampi_((int)lroundf(sv_quality->value), 0, 3);
}

static bool sv_independent_capacity_allows_(const q2sv_doc_t *d, int extra)
{
    sv_register_cvars_();
    int limit = R_AvfxSurfaceVolumes_MaxIndependentRegions(
        sv_effective_quality_(),
        clampi_(sv_max_lobes->integer, 64, 8192));
    return sv_doc_independent_regions_(d) + extra <= limit;
}

bool CL_AvfxSurfaceVolumes_Configured(void)
{
    sv_register_cvars_();
    return CL_AVFX_MasterEnabled() && sv_master->integer != 0;
}

/* ================================================================== */
/* Identity                                                           */
/* ================================================================== */

static void sv_sanitize_(const char *in, char *out, size_t size)
{
    size_t o = 0;
    if (!out || size == 0)
        return;
    for (const char *p = in ? in : ""; *p && o + 1 < size; p++) {
        int c = Q_tolower(*(const unsigned char *)p);
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-')
            out[o++] = (char)c;
    }
    if (o == 0 && size > 1)
        out[o++] = '_';
    out[o] = 0;
}

static bool sv_resolve_identity_(q2sv_identity_t *out)
{
    memset(out, 0, sizeof(*out));
    /* ca_loading is deliberately included: CL_PrepRefresh publishes this
     * family BEFORE R_BeginRegistration so a SAVED document is loaded,
     * resolved and requested in time for named preparation step 18 under the
     * ordinary loading UI (PO 2026-08-15: saved steam/smoke had to wait for a
     * master toggle or a new stamp).  cl.bsp and cl.mapname are both ready at
     * that call site; every earlier connection state still refuses. */
    if (cls.state < ca_loading || !cl.bsp || cl.bsp->numfaces <= 0
        || !cl.mapname[0])
        return false;
    sv_sanitize_((fs_game && fs_game->string[0]) ? fs_game->string : "baseq2",
                 out->mod, sizeof(out->mod));
    sv_sanitize_(cl.mapname, out->map, sizeof(out->map));
    out->checksum = cl.bsp->checksum;
    out->valid = out->map[0] != 0;
    return out->valid;
}

static bool sv_identity_equal_(const q2sv_identity_t *a, const q2sv_identity_t *b)
{
    return a->valid == b->valid && a->checksum == b->checksum
        && !strcmp(a->mod, b->mod) && !strcmp(a->map, b->map);
}

/* Sidecar ownership and filesystem ownership are the same decision.  Product,
 * global, and global-music data must remain visible from every mod, therefore
 * they live under baseq2.  Mod, mod-music, and the local working copy belong to
 * the active game directory. */
static unsigned sv_owner_path_flags_(q2sv_owner_t owner)
{
    switch (owner) {
    case Q2SV_OWNER_SHIPPED:
    case Q2SV_OWNER_USER_GLOBAL:
    case Q2SV_OWNER_USER_MUSIC_GLOBAL:
        return FS_PATH_BASE;
    case Q2SV_OWNER_USER_MOD:
    case Q2SV_OWNER_USER_MUSIC_MOD:
    case Q2SV_OWNER_LOCAL:
    default:
        return FS_PATH_GAME;
    }
}

/* The owned game-relative path of ONE immutable generation.  Every component is
 * sanitized, so a hostile mod/map/slot can never traverse or escape; no path
 * from a cfg is ever accepted. */
static void sv_sidecar_path_(q2sv_owner_t owner, int slot, const char *shipped,
                             const q2sv_identity_t *id, uint32_t generation,
                             char *out, size_t size)
{
    char sid[32];
    size_t n;
    switch (owner) {
    case Q2SV_OWNER_SHIPPED:
        sv_sanitize_(shipped ? shipped : "default", sid, sizeof(sid));
        n = Q_snprintf(out, size, Q2SV_DIR "shipped/%s/%s/%s/%08x-%u" Q2SV_EXT,
                       sid, id->mod, id->map, id->checksum, generation);
        break;
    case Q2SV_OWNER_USER_GLOBAL:
        n = Q_snprintf(out, size, Q2SV_DIR "user/global/%d/%s/%s/%08x-%u" Q2SV_EXT,
                       clampi_(slot, 1, 99), id->mod, id->map, id->checksum, generation);
        break;
    case Q2SV_OWNER_USER_MOD:
        n = Q_snprintf(out, size, Q2SV_DIR "user/mod/%d/%s/%s/%08x-%u" Q2SV_EXT,
                       clampi_(slot, 1, 99), id->mod, id->map, id->checksum, generation);
        break;
    case Q2SV_OWNER_USER_MUSIC_GLOBAL:
        n = Q_snprintf(out, size, Q2SV_DIR "user/music_global/%d/%s/%s/%08x-%u" Q2SV_EXT,
                       clampi_(slot, 1, 99), id->mod, id->map, id->checksum, generation);
        break;
    case Q2SV_OWNER_USER_MUSIC_MOD:
        n = Q_snprintf(out, size, Q2SV_DIR "user/music_mod/%d/%s/%s/%08x-%u" Q2SV_EXT,
                       clampi_(slot, 1, 99), id->mod, id->map, id->checksum, generation);
        break;
    case Q2SV_OWNER_LOCAL:
        /* ONE file per mod+map, replaced atomically: the working copy. */
        n = Q_snprintf(out, size, Q2SV_DIR "local/%s/%s-%08x" Q2SV_EXT,
                       id->mod, id->map, id->checksum);
        break;
    default:
        out[0] = 0;
        return;
    }
    /* A truncated path is a different file identity, not a shorter spelling of
     * the same one.  Fail CLOSED: every caller treats "" as unwritable. */
    if (n >= size)
        out[0] = 0;
}

/* ================================================================== */
/* Document primitives                                                */
/* ================================================================== */

static void sv_doc_free_(q2sv_doc_t *d)
{
    /* A document edit is rejectable work.  Zone allocation deliberately
     * raises ERR_FATAL on OOM, so it cannot back an editor transaction whose
     * contract is "the click changes everything or nothing".  Documents and
     * undo snapshots therefore use the fallible C heap end to end. */
    free(d->regions);
    free(d->points);
    memset(d, 0, sizeof(*d));
}

static bool sv_reserve_regions_(q2sv_doc_t *d, int need)
{
    if (need <= d->cap_regions)
        return true;
    if (need > Q2SV_MAX_REGIONS)
        return false;
    int cap = d->cap_regions ? d->cap_regions * 2 : 8;
    while (cap < need) cap *= 2;
    if (cap > Q2SV_MAX_REGIONS) cap = Q2SV_MAX_REGIONS;
    q2sv_region_t *p = realloc(d->regions, sizeof(*p) * (size_t)cap);
    if (!p) return false;
    d->regions = p;
    d->cap_regions = cap;
    return true;
}

static bool sv_reserve_points_(q2sv_doc_t *d, int need)
{
    if (need <= d->cap_points)
        return true;
    if (need > Q2SV_MAX_FILE_POINTS)
        return false;
    int cap = d->cap_points ? d->cap_points * 2 : 256;
    while (cap < need) cap *= 2;
    if (cap > Q2SV_MAX_FILE_POINTS) cap = Q2SV_MAX_FILE_POINTS;
    q2sv_point_t *p = realloc(d->points, sizeof(*p) * (size_t)cap);
    if (!p) return false;
    d->points = p;
    d->cap_points = cap;
    return true;
}

static bool sv_doc_copy_(q2sv_doc_t *dst, const q2sv_doc_t *src)
{
    memset(dst, 0, sizeof(*dst));
    if (src->num_regions && !sv_reserve_regions_(dst, src->num_regions))
        return false;
    if (src->num_points && !sv_reserve_points_(dst, src->num_points)) {
        sv_doc_free_(dst);
        return false;
    }
    if (src->num_regions)
        memcpy(dst->regions, src->regions, sizeof(*dst->regions) * (size_t)src->num_regions);
    if (src->num_points)
        memcpy(dst->points, src->points, sizeof(*dst->points) * (size_t)src->num_points);
    dst->num_regions = src->num_regions;
    dst->num_points = src->num_points;
    dst->revision = src->revision;
    dst->struct_revision = src->struct_revision;
    dst->dirty = src->dirty;
    return true;
}

static void sv_region_defaults_(q2sv_region_t *r, int ordinal)
{
    memset(r, 0, sizeof(*r));
    r->enabled = true;
    r->direction = Q2SV_DIR_MIXED;
    for (int i = 0; i < Q2SV_FIELD_COUNT; i++)
        r->f[i] = q2sv_field_table[i].def;
    /* Stable logical seed: never mix a heap/stack address here.  ASLR,
     * allocator growth and a different process/build must not change the same
     * newly-created Area N.  Copies/stamps derive their own seed explicitly
     * from stable source/placement data after applying these defaults. */
    uint32_t h = mix32_(0x5bf03635u, (uint32_t)ordinal + 1u);
    r->seed = h ? h : 0x9e3779b9u;
    Q_snprintf(r->name, sizeof(r->name), "%s %d",
               L_("Volume", "Область"), ordinal + 1);
}

static void sv_clamp_region_(q2sv_region_t *r)
{
    r->direction = (uint8_t)clampi_(r->direction, 0, Q2SV_DIR_COUNT - 1);
    if (!r->seed)
        r->seed = 0x9e3779b9u;
    for (int i = 0; i < Q2SV_FIELD_COUNT; i++)
        r->f[i] = clampf_(r->f[i], q2sv_field_table[i].lo, q2sv_field_table[i].hi);
    r->name[sizeof(r->name) - 1] = 0;
    if (!r->name[0])
        Q_strlcpy(r->name, "volume", sizeof(r->name));
}

/* A SCALAR touch: a slider moved, a name changed.  The structural generation
 * — and with it the candidate set, the preparation and the loading screen —
 * must not move.  The PO's screen flashed on every slider motion because every
 * touch was structural and every structural change scheduled the visible
 * shader-prewarm pass. */
static unsigned s_last_edit_ms;      /* debounces the local autosave */

static void sv_doc_touch_(void)
{
    s_fx_sky_active_slot = -1;
    s_sv.doc.revision++;
    s_sv.doc.dirty = true;
    s_sv.render_validation_required = true;
    s_last_edit_ms = cls.realtime;
}

/* A STRUCTURAL touch: points, regions, seed, direction, enabled.  Only these
 * may rebuild candidates — and even that is a cheap in-context re-bake, never
 * a visible preparation. */
static void sv_doc_touch_struct_(void)
{
    s_fx_sky_active_slot = -1;
    s_sv.doc.revision++;
    s_sv.doc.struct_revision++;
    s_sv.doc.dirty = true;
    s_sv.render_validation_required = true;
    s_last_edit_ms = cls.realtime;
}

/* ================================================================== */
/* `.q2sv` v1 — serialization                                         */
/* ================================================================== */

static void wr_u32_(unsigned char *p, uint32_t v)
{
    p[0] = (unsigned char)(v & 0xff);
    p[1] = (unsigned char)((v >> 8) & 0xff);
    p[2] = (unsigned char)((v >> 16) & 0xff);
    p[3] = (unsigned char)((v >> 24) & 0xff);
}

static uint32_t rd_u32_(const unsigned char *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8)
         | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void wr_f32_(unsigned char *p, float v)
{
    uint32_t bits;
    memcpy(&bits, &v, sizeof(bits));
    wr_u32_(p, bits);
}

static float rd_f32_(const unsigned char *p)
{
    uint32_t bits = rd_u32_(p);
    float v;
    memcpy(&v, &bits, sizeof(v));
    return v;
}

/* Exact serialized size of a document; 64-bit so a cap check can never wrap. */
static uint64_t sv_serialized_size_(const q2sv_doc_t *d)
{
    uint64_t regions = (uint64_t)d->num_regions * Q2SV_REGION_BYTES;
    uint64_t points  = (uint64_t)d->num_points * Q2SV_POINT_BYTES;
    return (uint64_t)Q2SV_HEADER_BYTES + 8 + regions + 8 + points;
}

/* Serialize into a freshly malloc'd buffer.  The payload hash is written by the
 * caller AFTER serialization, over the exact bytes that follow the header. */
static unsigned char *sv_serialize_(const q2sv_doc_t *d,
                                    const q2sv_identity_t *id,
                                    uint32_t generation, size_t *out_len)
{
    uint64_t total = sv_serialized_size_(d);
    if (total > Q2SV_MAX_BYTES)
        return NULL;

    unsigned char *b = calloc(1, (size_t)total);
    if (!b)
        return NULL;

    wr_u32_(b + 0,  Q2SV_MAGIC);
    wr_u32_(b + 4,  Q2SV_VERSION);
    wr_u32_(b + 8,  Q2SV_HEADER_BYTES);
    wr_u32_(b + 12, (uint32_t)total);
    wr_u32_(b + 16, generation);
    wr_u32_(b + 20, id->checksum);
    wr_u32_(b + 24, (uint32_t)d->num_regions);
    wr_u32_(b + 28, (uint32_t)d->num_points);
    Q_strlcpy((char *)(b + 32), id->mod, 32);
    Q_strlcpy((char *)(b + 64), id->map, 32);
    /* b + 96 .. b + 127 is the payload SHA-256, filled by the caller. */

    unsigned char *p = b + Q2SV_HEADER_BYTES;
    wr_u32_(p, Q2SV_CHUNK_RGNS);
    wr_u32_(p + 4, (uint32_t)(d->num_regions * Q2SV_REGION_BYTES));
    p += 8;
    for (int i = 0; i < d->num_regions; i++) {
        const q2sv_region_t *r = &d->regions[i];
        p[0] = r->enabled ? 1 : 0;
        p[1] = r->direction;
        p[2] = 0;
        p[3] = 0;
        wr_u32_(p + 4,  r->seed);
        wr_u32_(p + 8,  (uint32_t)r->first_point);
        wr_u32_(p + 12, (uint32_t)r->num_points);
        for (int k = 0; k < Q2SV_FIELD_COUNT; k++)
            wr_f32_(p + 16 + k * 4, r->f[k]);
        memcpy(p + 16 + Q2SV_FIELD_COUNT * 4, r->name, Q2SV_MAX_NAME);
        p += Q2SV_REGION_BYTES;
    }

    wr_u32_(p, Q2SV_CHUNK_PNTS);
    wr_u32_(p + 4, (uint32_t)(d->num_points * Q2SV_POINT_BYTES));
    p += 8;
    for (int i = 0; i < d->num_points; i++) {
        wr_u32_(p,     (uint32_t)d->points[i].bsp_face);
        wr_f32_(p + 4, d->points[i].u);
        wr_f32_(p + 8, d->points[i].v);
        p += Q2SV_POINT_BYTES;
    }

    *out_len = (size_t)total;
    return b;
}

/* ================================================================== */
/* `.q2sv` v1 — strict parser (fails CLOSED, before any allocation)   */
/* ================================================================== */

static bool sv_finite_(float v) { return isfinite(v) != 0; }

/* Parse into a TEMPORARY document; the caller publishes atomically only after
 * every cross-reference and the payload hash have been validated, so a partial
 * state is never observable. */
static bool sv_parse_(const unsigned char *data, size_t len,
                      const q2sv_identity_t *want, uint32_t want_generation,
                      const unsigned char want_sha[32],
                      q2sv_doc_t *out, const char **why)
{
    memset(out, 0, sizeof(*out));
    *why = NULL;

    if (len < Q2SV_HEADER_BYTES)               { *why = "shorter than the header"; return false; }
    if (len > Q2SV_MAX_BYTES)                  { *why = "over the 16 MiB cap"; return false; }
    if (rd_u32_(data + 0) != Q2SV_MAGIC)       { *why = "not a .q2sv container"; return false; }
    if (rd_u32_(data + 4) != Q2SV_VERSION)     { *why = "unsupported version"; return false; }
    if (rd_u32_(data + 8) != Q2SV_HEADER_BYTES){ *why = "unexpected header size"; return false; }
    if (rd_u32_(data + 12) != (uint32_t)len)   { *why = "declared size does not match the file"; return false; }

    uint32_t generation = rd_u32_(data + 16);
    uint32_t checksum   = rd_u32_(data + 20);
    uint64_t nregions   = rd_u32_(data + 24);
    uint64_t npoints    = rd_u32_(data + 28);

    if (nregions > Q2SV_MAX_REGIONS)           { *why = "region count over the cap"; return false; }
    if (npoints  > Q2SV_MAX_FILE_POINTS)       { *why = "point count over the cap"; return false; }

    char mod[32], map[32];
    memcpy(mod, data + 32, 32);
    memcpy(map, data + 64, 32);
    mod[31] = 0;
    map[31] = 0;
    /* Identifiers are file-name components: a separator in them is a hard
     * failure, never something to sanitize away silently. */
    if (strpbrk(mod, "/\\:") || strpbrk(map, "/\\:")) { *why = "path separator in an identifier"; return false; }
    if (want) {
        if (strcmp(mod, want->mod) || strcmp(map, want->map)
            || checksum != want->checksum) { *why = "belongs to another mod/map/BSP"; return false; }
    }
    if (want_generation && generation != want_generation) { *why = "generation mismatch"; return false; }

    unsigned char digest[32];
    Q2PROX_CfgSha256Raw(data + Q2SV_HEADER_BYTES, len - Q2SV_HEADER_BYTES, digest);
    if (memcmp(digest, data + 96, 32))         { *why = "payload hash mismatch"; return false; }
    if (want_sha && memcmp(digest, want_sha, 32)) { *why = "hash differs from the preset reference"; return false; }

    /* Chunk walk: exactly the two known ids, each exactly once, in any order.
     * Any other id is an unknown REQUIRED chunk and fails the file. */
    bool seen_rgns = false, seen_pnts = false;
    const unsigned char *rgns = NULL, *pnts = NULL;
    size_t off = Q2SV_HEADER_BYTES;
    while (off + 8 <= len) {
        uint32_t id  = rd_u32_(data + off);
        uint64_t sz  = rd_u32_(data + off + 4);
        if ((uint64_t)off + 8 + sz > (uint64_t)len) { *why = "chunk runs past the file"; return false; }
        if (id == Q2SV_CHUNK_RGNS) {
            if (seen_rgns)                      { *why = "duplicate RGNS chunk"; return false; }
            if (sz != nregions * Q2SV_REGION_BYTES) { *why = "RGNS size disagrees with the header"; return false; }
            seen_rgns = true;
            rgns = data + off + 8;
        } else if (id == Q2SV_CHUNK_PNTS) {
            if (seen_pnts)                      { *why = "duplicate PNTS chunk"; return false; }
            if (sz != npoints * Q2SV_POINT_BYTES) { *why = "PNTS size disagrees with the header"; return false; }
            seen_pnts = true;
            pnts = data + off + 8;
        } else {
            *why = "unknown required chunk";
            return false;
        }
        off += 8 + (size_t)sz;
    }
    if (off != len)                            { *why = "trailing bytes after the last chunk"; return false; }
    if (!seen_rgns || !seen_pnts)              { *why = "a required chunk is missing"; return false; }

    /* Cross-reference validation happens BEFORE the document is built. */
    for (uint64_t i = 0; i < nregions; i++) {
        const unsigned char *p = rgns + i * Q2SV_REGION_BYTES;
        uint64_t first = rd_u32_(p + 8);
        uint64_t count = rd_u32_(p + 12);
        if (count > Q2SV_MAX_REGION_POINTS)    { *why = "region point count over the cap"; return false; }
        if (first + count > npoints)           { *why = "region points out of range"; return false; }
        for (int k = 0; k < Q2SV_FIELD_COUNT; k++)
            if (!sv_finite_(rd_f32_(p + 16 + k * 4))) { *why = "non-finite region value"; return false; }
        if (p[3] != 0 || p[2] != 0)            { *why = "reserved region byte set"; return false; }
    }
    for (uint64_t i = 0; i < npoints; i++) {
        int32_t face = (int32_t)rd_u32_(pnts + i * Q2SV_POINT_BYTES);
        if (face < 0)                          { *why = "negative BSP face id"; return false; }
        if (!sv_finite_(rd_f32_(pnts + i * Q2SV_POINT_BYTES + 4))
         || !sv_finite_(rd_f32_(pnts + i * Q2SV_POINT_BYTES + 8))) { *why = "non-finite face-local coordinate"; return false; }
    }

    if (nregions && !sv_reserve_regions_(out, (int)nregions)) { *why = "out of memory"; goto fail; }
    if (npoints  && !sv_reserve_points_(out, (int)npoints))   { *why = "out of memory"; goto fail; }

    for (uint64_t i = 0; i < nregions; i++) {
        const unsigned char *p = rgns + i * Q2SV_REGION_BYTES;
        q2sv_region_t *r = &out->regions[i];
        memset(r, 0, sizeof(*r));
        r->enabled     = p[0] != 0;
        r->direction   = p[1];
        r->seed        = rd_u32_(p + 4);
        r->first_point = (int)rd_u32_(p + 8);
        r->num_points  = (int)rd_u32_(p + 12);
        for (int k = 0; k < Q2SV_FIELD_COUNT; k++)
            r->f[k] = rd_f32_(p + 16 + k * 4);
        memcpy(r->name, p + 16 + Q2SV_FIELD_COUNT * 4, Q2SV_MAX_NAME);
        sv_clamp_region_(r);
    }
    for (uint64_t i = 0; i < npoints; i++) {
        const unsigned char *p = pnts + i * Q2SV_POINT_BYTES;
        out->points[i].bsp_face = (int32_t)rd_u32_(p);
        out->points[i].u = rd_f32_(p + 4);
        out->points[i].v = rd_f32_(p + 8);
    }
    out->num_regions = (int)nregions;
    out->num_points  = (int)npoints;
    out->revision    = 1;
    out->struct_revision = 1;
    out->dirty       = false;
    return true;

fail:
    sv_doc_free_(out);
    return false;
}

/* ================================================================== */
/* Storage                                                            */
/* ================================================================== */

/* READ FLAGS ARE PART OF THE CONTRACT (Hard Rule #51): FS_TYPE_REAL keeps a PAK
 * out, owner path flags select exactly baseq2 or the current mod, and there is
 * NO FS_FLAG_TEXT because the payload hash is taken over exact bytes. */
static unsigned char *sv_read_file_cap_(const char *rel, unsigned path_flags,
                                        size_t max_len, size_t *out_len)
{
    qhandle_t f = 0;
    unsigned char *buf;
    int got;

    if (out_len)
        *out_len = 0;
    int64_t len = FS_OpenFile(rel, &f, FS_MODE_READ | FS_TYPE_REAL | path_flags);
    if (!f)
        return NULL;
    if (len <= 0 || (uint64_t)len > max_len || (uint64_t)len >= SIZE_MAX) {
        FS_CloseFile(f);
        return NULL;
    }
    /* Preset input is rejectable data.  Zone allocation aborts the process on
     * OOM, so it cannot be used on a load path whose contract is to keep the
     * previous preset intact and return false.  The extra byte also makes the
     * helper suitable for the text dataset descriptor without changing the
     * exact binary length used by the .q2sv hash. */
    buf = malloc((size_t)len + 1);
    if (!buf) {
        FS_CloseFile(f);
        return NULL;
    }
    got = FS_Read(buf, (size_t)len, f);
    FS_CloseFile(f);
    if (got != (int)len) {
        free(buf);
        return NULL;
    }
    buf[len] = 0;
    if (out_len)
        *out_len = (size_t)len;
    return buf;
}

static unsigned char *sv_read_file_(const char *rel,
                                    q2sv_owner_t owner, size_t *out_len)
{
    return sv_read_file_cap_(rel, sv_owner_path_flags_(owner),
                             Q2SV_MAX_BYTES, out_len);
}

static bool sv_save_inject_(int stage)
{
    if (s_sv_save_fail_stage != stage)
        return false;
    s_sv_save_fail_stage = 0;
    return true;
}

/* Write ONE immutable sidecar generation as a transaction.
 *
 * Order (TZ §11.5), chosen so a readable primary exists at EVERY instant:
 *
 *     1. write the temporary                      target untouched
 *     2. flush / close and check the close        target untouched
 *     3. read back and compare BYTE-FOR-BYTE      target untouched
 *     4. atomic replace temporary -> target       old or new, never missing
 *
 * Binary FS I/O IS THE CONTRACT.  The read-back requires the bytes on disk to
 * equal the candidate; FS_FLAG_TEXT would expand bytes and no save could ever
 * succeed.  The same owner path flags are used at all four transaction steps. */
static bool sv_write_sidecar_(const q2sv_doc_t *doc, const q2sv_identity_t *id,
                              q2sv_owner_t owner, int slot, const char *shipped,
                              uint32_t generation, unsigned char out_sha[32],
                              const char **why)
{
    char rel[Q2SV_PATH_MAX], tmp[Q2SV_PATH_MAX + 8];
    size_t len = 0;
    unsigned char *bytes = NULL;
    void *back = NULL;
    qhandle_t f = 0;
    unsigned path_flags = sv_owner_path_flags_(owner);
    bool ok = false;

    *why = "the sidecar path is too long";
    sv_sidecar_path_(owner, slot, shipped, id, generation, rel, sizeof(rel));
    if (!rel[0])
        return false;

    *why = "the document could not be serialized";
    bytes = sv_serialize_(doc, id, generation, &len);
    if (!bytes || len <= Q2SV_HEADER_BYTES)
        goto done;
    Q2PROX_CfgSha256Raw(bytes + Q2SV_HEADER_BYTES, len - Q2SV_HEADER_BYTES,
                        bytes + 96);
    memcpy(out_sha, bytes + 96, 32);

    Q_snprintf(tmp, sizeof(tmp), "%s.tmp", rel);

    *why = "the temporary file could not be created";
    if (sv_save_inject_(1)
        || FS_OpenFile(tmp, &f, FS_MODE_WRITE | path_flags) < 0 || !f)
        goto done;
    *why = "the write was short";
    if (FS_Write(bytes, len - (sv_save_inject_(2) ? 7 : 0), f) != (int)len) {
        FS_CloseFile(f);
        f = 0;
        goto done;
    }
    /* A full disk reports itself at close; ignoring it would publish a
     * truncated generation over a good one. */
    *why = "the temporary file could not be closed";
    if ((FS_CloseFile(f) != Q_ERR_SUCCESS) | sv_save_inject_(3)) {
        f = 0;
        goto done;
    }
    f = 0;

    *why = "the read-back was not byte-identical";
    {
        int got = FS_LoadFileEx(tmp, &back, FS_TYPE_REAL | path_flags,
                                TAG_FILESYSTEM);
        bool identical = got == (int)len && back
                       && memcmp(back, bytes, len) == 0
                       && !sv_save_inject_(4);
        if (back)
            FS_FreeFile(back);
        back = NULL;
        if (!identical)
            goto done;
    }

    *why = "the atomic publish failed";
    if (sv_save_inject_(5)
        || FS_ReplaceFileEx(tmp, rel, path_flags) != Q_ERR_SUCCESS)
        goto done;

    *why = NULL;
    ok = true;

done:
    if (f)
        FS_CloseFile(f);
    if (back)
        FS_FreeFile(back);
    if (bytes)
        free(bytes);
    if (!ok)
        FS_RemoveFileEx(tmp, path_flags);
    return ok;
}

/* ================================================================== */
/* Bundle references                                                  */
/* ================================================================== */

static void sv_hex_(const unsigned char *in, int n, char *out)
{
    static const char digits[] = "0123456789abcdef";
    for (int i = 0; i < n; i++) {
        out[i * 2]     = digits[(in[i] >> 4) & 0xf];
        out[i * 2 + 1] = digits[in[i] & 0xf];
    }
    out[n * 2] = 0;
}

static bool sv_unhex_(const char *in, int n, unsigned char *out)
{
    for (int i = 0; i < n; i++) {
        int hi = Q_charhex(in[i * 2]);
        int lo = Q_charhex(in[i * 2 + 1]);
        if (hi < 0 || lo < 0)
            return false;
        out[i] = (unsigned char)((hi << 4) | lo);
    }
    return in[n * 2] == 0 || in[n * 2] == ' ' || in[n * 2] == '\n'
        || in[n * 2] == '\r' || in[n * 2] == '\t';
}

static void sv_refs_reset_(q2sv_owner_t owner, int slot, const char *shipped)
{
    s_sv.num_refs = 0;
    s_sv.refs_owner = owner;
    s_sv.refs_slot = slot;
    Q_strlcpy(s_sv.refs_shipped, shipped ? shipped : "", sizeof(s_sv.refs_shipped));
}

static q2sv_ref_t *sv_ref_find_(const q2sv_identity_t *id)
{
    for (int i = 0; i < s_sv.num_refs; i++) {
        q2sv_ref_t *r = &s_sv.refs[i];
        if (r->checksum == id->checksum && !strcmp(r->mod, id->mod)
            && !strcmp(r->map, id->map))
            return r;
    }
    return NULL;
}

static void sv_ref_format_(const q2sv_ref_t *r, char *out, size_t size)
{
    char hex[65];
    sv_hex_(r->sha256, 32, hex);
    Q_snprintf(out, size, "// q2sv %s %s %08x %u %s\n",
               r->mod, r->map, r->checksum, r->generation, hex);
}

/* Parse ONE `// q2sv …` metadata comment.  It is DATA: it never reaches command
 * execution, carries no path, and a malformed line is ignored after one bounded
 * report rather than being guessed at. */
static bool sv_ref_parse_(const char *line, q2sv_ref_t *out)
{
    char mod[32], map[32], hex[80];
    unsigned csum = 0, gen = 0;

    memset(out, 0, sizeof(*out));
    if (sscanf(line, "// q2sv %31s %31s %8x %u %79s",
               mod, map, &csum, &gen, hex) != 5)
        return false;
    if (strpbrk(mod, "/\\:") || strpbrk(map, "/\\:"))
        return false;
    if (strlen(hex) != 64 || !sv_unhex_(hex, 32, out->sha256))
        return false;
    Q_strlcpy(out->mod, mod, sizeof(out->mod));
    Q_strlcpy(out->map, map, sizeof(out->map));
    out->checksum = csum;
    out->generation = gen;
    return gen != 0;
}

/* ================================================================== */
/* Working-dataset descriptor — the explicit bounded manifest         */
/* ================================================================== */
/* ONE persistent record of the ACTIVE Surface Volumes Authored Surface
 * Dataset (ADR 2026-08-13): which authoring scope owns it (a preset slot or
 * the plain local working set), and the complete bounded map-identity list
 * with per-map counts and hashes.  Ordinary map entry ADOPTS a local working
 * file only when this descriptor lists it — never "any parseable local file
 * wins", which is exactly the stale-local-first resurrection the ADR
 * supersedes.  Legacy per-map files are migrated in ONCE per mod, so maps
 * not visited this session stay part of "current settings".
 *
 * The descriptor is strict, non-executable TEXT under `FS_PATH_BASE` (the
 * dataset is one global authoring state across mods).  Every mutation goes
 * through the same temp / byte read-back / atomic replace transaction as the
 * sidecars and bumps `seq`, which is what invalidates the bounded all-map
 * clear rollback snapshot. */

static void sv_report_(const char *what, const char *why);
static bool s_fx_local_write;

#define Q2SV_DS_PATH        Q2SV_DIR "dataset.q2svds"
#define Q2SV_DS_TMP         Q2SV_DS_PATH ".tmp"
#define Q2SV_DS_VERSION     1
#define Q2SV_DS_MAX_ENTRIES Q2SV_MAX_REFS   /* declared cap, checked before mutation */
#define Q2SV_DS_MAX_MODS    64
#define Q2SV_DS_MAX_BYTES   (512 * 1024)

typedef struct {
    char          mod[32], map[32];
    uint32_t      checksum;
    /* Source in the owning preset storage; 0 = born as a local edit. */
    uint32_t      src_generation;
    unsigned char src_sha256[32];
    /* A materialized per-map working file exists (its whole-file hash). */
    bool          has_local;
    unsigned char local_sha256[32];
    /* Counts for the all-map clear confirmation and preset-save reporting. */
    uint32_t      regions, points;
} q2sv_ds_entry_t;

typedef struct {
    bool            loaded;      /* read or freshly created this session */
    bool            corrupt;     /* strict parse failed: fail closed, latch */
    bool            overflow;    /* migration hit the declared cap: latch  */
    q2sv_owner_t    owner;       /* active authoring scope (NONE = local)  */
    int             slot;
    char            shipped[32];
    uint32_t        epoch;       /* bumps on dataset REPLACEMENT           */
    uint32_t        seq;         /* bumps on EVERY committed mutation      */
    int             num_entries;
    q2sv_ds_entry_t entries[Q2SV_DS_MAX_ENTRIES];
    int             num_migrated;
    char            migrated[Q2SV_DS_MAX_MODS][32];
    bool            dirty;
} q2sv_dataset_t;

static q2sv_dataset_t s_ds;

/* The preset bridge is genuinely two-phase.  ValidatePresetLoad owns these
 * scratch values; neither the published dataset/reference owner nor the live
 * document/undo stack changes until EndPresetLoad has also made the descriptor
 * durable (or deliberately memory-only under the test write barrier). */
static q2sv_dataset_t s_preset_ds_candidate;
static q2sv_doc_t     s_preset_doc_candidate;
static bool           s_preset_candidate_ready;
static uint32_t       s_preset_doc_generation;
static unsigned char  s_preset_doc_sha256[32];

static q2sv_ds_entry_t *sv_ds_find_(const q2sv_identity_t *id)
{
    for (int i = 0; i < s_ds.num_entries; i++) {
        q2sv_ds_entry_t *e = &s_ds.entries[i];
        if (e->checksum == id->checksum && !strcmp(e->mod, id->mod)
            && !strcmp(e->map, id->map))
            return e;
    }
    return NULL;
}

static bool sv_ds_mod_migrated_(const char *mod)
{
    for (int i = 0; i < s_ds.num_migrated; i++)
        if (!strcmp(s_ds.migrated[i], mod))
            return true;
    return false;
}

static void sv_ds_mark_migrated_(const char *mod)
{
    if (sv_ds_mod_migrated_(mod) || s_ds.num_migrated >= Q2SV_DS_MAX_MODS)
        return;
    Q_strlcpy(s_ds.migrated[s_ds.num_migrated++], mod,
              sizeof(s_ds.migrated[0]));
}

/* Render the descriptor.  The buffer is bounded by the entry cap. */
static size_t sv_ds_render_from_(const q2sv_dataset_t *ds,
                                 char *out, size_t size)
{
    size_t used = 0;
    char hex_a[65], hex_b[65];

    used += Q_snprintf(out + used, size - used,
                       "Q2SVDS %d %d %d %s %u %u %d %d\n", Q2SV_DS_VERSION,
                       (int)ds->owner, ds->slot,
                       ds->shipped[0] ? ds->shipped : "-",
                       ds->epoch, ds->seq, ds->num_entries,
                       ds->num_migrated);
    for (int i = 0; i < ds->num_entries && used < size; i++) {
        const q2sv_ds_entry_t *e = &ds->entries[i];
        if (e->src_generation)
            sv_hex_(e->src_sha256, 32, hex_a);
        else
            Q_strlcpy(hex_a, "-", sizeof(hex_a));
        if (e->has_local)
            sv_hex_(e->local_sha256, 32, hex_b);
        else
            Q_strlcpy(hex_b, "-", sizeof(hex_b));
        used += Q_snprintf(out + used, size - used,
                           "E %s %s %08x %u %s %s %u %u\n",
                           e->mod, e->map, e->checksum, e->src_generation,
                           hex_a, hex_b, e->regions, e->points);
    }
    for (int i = 0; i < ds->num_migrated && used < size; i++)
        used += Q_snprintf(out + used, size - used, "M %s\n", ds->migrated[i]);
    used += Q_snprintf(out + used, size - used, "END\n");
    return used;
}

static size_t sv_ds_render_(char *out, size_t size)
{
    return sv_ds_render_from_(&s_ds, out, size);
}

/* Strict parse into a scratch dataset; the live one is replaced only on full
 * success.  Anything malformed fails the WHOLE parse: a half-read manifest
 * adopted as truth is how stale content resurrects. */
static bool sv_ds_parse_(const char *text, size_t len, q2sv_dataset_t *out)
{
    int version = 0, owner = 0, slot = 0, entries = 0, migrated = 0;
    char shipped[64];
    unsigned epoch = 0, seq = 0;
    const char *p = text;
    bool saw_end = false;

    memset(out, 0, sizeof(*out));
    if (len == 0 || len > Q2SV_DS_MAX_BYTES)
        return false;
    if (sscanf(p, "Q2SVDS %d %d %d %63s %u %u %d %d",
               &version, &owner, &slot, shipped, &epoch, &seq,
               &entries, &migrated) != 8)
        return false;
    if (version != Q2SV_DS_VERSION || entries < 0
        || entries > Q2SV_DS_MAX_ENTRIES || migrated < 0
        || migrated > Q2SV_DS_MAX_MODS)
        return false;
    if (owner < Q2SV_OWNER_NONE || owner > Q2SV_OWNER_LOCAL)
        return false;
    out->owner = (q2sv_owner_t)owner;
    out->slot = clampi_(slot, 0, 99);
    if (strcmp(shipped, "-"))
        Q_strlcpy(out->shipped, shipped, sizeof(out->shipped));
    out->epoch = epoch;
    out->seq = seq;

    int got_e = 0, got_m = 0;
    while ((p = strchr(p, '\n')) != NULL) {
        p++;
        if (!*p)
            break;
        if (!strncmp(p, "E ", 2)) {
            char mod[32], map[32], hex_a[80], hex_b[80];
            unsigned csum = 0, gen = 0, regions = 0, points = 0;
            if (got_e >= entries)
                return false;
            if (sscanf(p, "E %31s %31s %8x %u %79s %79s %u %u",
                       mod, map, &csum, &gen, hex_a, hex_b,
                       &regions, &points) != 8)
                return false;
            if (strpbrk(mod, "/\\:.") || strpbrk(map, "/\\:"))
                return false;
            q2sv_ds_entry_t *e = &out->entries[got_e++];
            Q_strlcpy(e->mod, mod, sizeof(e->mod));
            Q_strlcpy(e->map, map, sizeof(e->map));
            e->checksum = csum;
            e->src_generation = gen;
            if (gen) {
                if (strlen(hex_a) != 64 || !sv_unhex_(hex_a, 32, e->src_sha256))
                    return false;
            } else if (strcmp(hex_a, "-")) {
                return false;
            }
            if (!strcmp(hex_b, "-")) {
                e->has_local = false;
            } else {
                if (strlen(hex_b) != 64 || !sv_unhex_(hex_b, 32, e->local_sha256))
                    return false;
                e->has_local = true;
            }
            if (regions > Q2SV_MAX_REGIONS || points > Q2SV_MAX_FILE_POINTS)
                return false;
            e->regions = regions;
            e->points = points;
        } else if (!strncmp(p, "M ", 2)) {
            char mod[32];
            if (got_m >= migrated)
                return false;
            if (sscanf(p, "M %31s", mod) != 1 || strpbrk(mod, "/\\:."))
                return false;
            Q_strlcpy(out->migrated[got_m++], mod, sizeof(out->migrated[0]));
        } else if (!strncmp(p, "END", 3)) {
            saw_end = true;
            break;
        } else {
            return false;
        }
    }
    if (!saw_end || got_e != entries || got_m != migrated)
        return false;
    out->num_entries = entries;
    out->num_migrated = migrated;
    out->loaded = true;
    return true;
}

/* Transactional commit.  Every mutation bumps `seq`; refused silently under
 * the agent write barrier (the in-memory state stays authoritative for this
 * session and simply is not persisted). */
/* Fixture guard: the descriptor is ONE global player-owned file.  While a
 * fixture case exercises dataset behavior it works on the in-memory state
 * only; the case snapshots and restores `s_ds` around itself. */
static bool s_fx_ds_guard;

static bool sv_ds_commit_(void)
{
    char *buf;
    void *back = NULL;
    qhandle_t f = 0;
    size_t len;
    bool ok = false;

    if (s_ds.corrupt)
        return false;
    s_ds.seq++;
    s_ds.dirty = true;
    if (s_fx_ds_guard)
        return true;                     /* fixture: in-memory only */
    if (!s_fx_local_write && Cvar_VariableInteger("q2prox_config_readonly"))
        return false;                    /* barrier: keep in memory only */

    buf = Z_Malloc(Q2SV_DS_MAX_BYTES);
    len = sv_ds_render_(buf, Q2SV_DS_MAX_BYTES);
    if (len == 0 || len >= Q2SV_DS_MAX_BYTES)
        goto out;
    if (FS_OpenFile(Q2SV_DS_TMP, &f, FS_MODE_WRITE | FS_PATH_BASE) < 0 || !f)
        goto out;
    if (FS_Write(buf, len, f) != (int)len) {
        FS_CloseFile(f);
        FS_RemoveFileEx(Q2SV_DS_TMP, FS_PATH_BASE);
        goto out;
    }
    if (FS_CloseFile(f) != Q_ERR_SUCCESS) {
        FS_RemoveFileEx(Q2SV_DS_TMP, FS_PATH_BASE);
        goto out;
    }
    {
        int got = FS_LoadFileEx(Q2SV_DS_TMP, &back, FS_TYPE_REAL | FS_PATH_BASE,
                                TAG_FILESYSTEM);
        ok = got == (int)len && back && memcmp(back, buf, len) == 0;
        if (back)
            FS_FreeFile(back);
        if (!ok) {
            FS_RemoveFileEx(Q2SV_DS_TMP, FS_PATH_BASE);
            goto out;
        }
        ok = false;
    }
    if (FS_ReplaceFileEx(Q2SV_DS_TMP, Q2SV_DS_PATH, FS_PATH_BASE) != Q_ERR_SUCCESS) {
        FS_RemoveFileEx(Q2SV_DS_TMP, FS_PATH_BASE);
        goto out;
    }
    s_ds.dirty = false;
    ok = true;
out:
    Z_Free(buf);
    return ok;
}

/* Migrate every valid legacy per-map working copy of the ACTIVE mod into the
 * descriptor, without changing any document bytes.  Runs at most once per mod
 * (the flag survives clears, or a cleared map would resurrect through a
 * second "migration"). */
static void sv_ds_migrate_active_mod_(void)
{
    char dir[Q2SV_PATH_MAX];
    const char *mod = s_sv.id.valid ? s_sv.id.mod : NULL;
    int count = 0;

    if (!mod || !mod[0] || sv_ds_mod_migrated_(mod))
        return;
    /* A dataset already replaced by a preset supersedes unindexed legacy
     * files (ADR: never inherit a stale unscoped local file).  The files are
     * left on disk untouched, but they do not join the active dataset; the
     * mod is NOT marked migrated, so a future plain-local dataset can still
     * pick them up. */
    if (s_ds.owner != Q2SV_OWNER_NONE && s_ds.owner != Q2SV_OWNER_LOCAL)
        return;

    Q_snprintf(dir, sizeof(dir), Q2SV_DIR "local/%s", mod);
    void **files = FS_ListFiles(dir, Q2SV_EXT,
                                FS_TYPE_REAL | FS_PATH_GAME | FS_SEARCH_SAVEPATH,
                                &count);
    for (int i = 0; i < count; i++) {
        const char *rel = (const char *)files[i];
        const char *base = strrchr(rel, '/');
        base = base ? base + 1 : rel;
        /* `<map>-<csum8>.q2sv` — the identity IS the filename. */
        char map[32];
        unsigned csum = 0;
        const char *dash = strrchr(base, '-');
        if (!dash || dash == base)
            continue;
        size_t n = (size_t)(dash - base);
        if (n >= sizeof(map))
            continue;
        memcpy(map, base, n);
        map[n] = 0;
        if (sscanf(dash + 1, "%8x", &csum) != 1)
            continue;

        q2sv_identity_t id;
        memset(&id, 0, sizeof(id));
        Q_strlcpy(id.mod, mod, sizeof(id.mod));
        Q_strlcpy(id.map, map, sizeof(id.map));
        id.checksum = csum;
        id.valid = true;
        if (sv_ds_find_(&id))
            continue;                    /* already indexed */

        size_t len = 0;
        unsigned char *raw = sv_read_file_(rel, Q2SV_OWNER_LOCAL, &len);
        if (!raw)
            continue;
        q2sv_doc_t parsed;
        const char *why = NULL;
        if (!sv_parse_(raw, len, &id, 0, NULL, &parsed, &why)) {
            free(raw);
            continue;                    /* invalid legacy files stay ignored */
        }
        if (s_ds.num_entries >= Q2SV_DS_MAX_ENTRIES) {
            sv_doc_free_(&parsed);
            free(raw);
            s_ds.overflow = true;        /* latch: clears/saves must refuse */
            sv_report_("the local dataset exceeds the declared cap", dir);
            break;
        }
        q2sv_ds_entry_t *e = &s_ds.entries[s_ds.num_entries++];
        memset(e, 0, sizeof(*e));
        Q_strlcpy(e->mod, id.mod, sizeof(e->mod));
        Q_strlcpy(e->map, id.map, sizeof(e->map));
        e->checksum = id.checksum;
        e->has_local = true;
        /* PAYLOAD hash, the same definition the writer stamps into byte 96,
         * so a migrated entry and a saved entry are comparable. */
        Q2PROX_CfgSha256Raw(raw + Q2SV_HEADER_BYTES, len - Q2SV_HEADER_BYTES,
                            e->local_sha256);
        e->regions = (uint32_t)parsed.num_regions;
        e->points = (uint32_t)parsed.num_points;
        sv_doc_free_(&parsed);
        free(raw);
    }
    if (files)
        FS_FreeList(files);
    if (!s_ds.overflow)
        sv_ds_mark_migrated_(mod);
    sv_ds_commit_();
}

static void sv_clear_recover_(void);

/* Load-or-create, then make sure the active mod's legacy files are indexed.
 * Called lazily by every dataset consumer. */
static void sv_ds_ensure_(void)
{
    static bool recovered;
    if (!s_ds.loaded && !s_ds.corrupt) {
        void *raw = NULL;
        int len = FS_LoadFileEx(Q2SV_DS_PATH, &raw,
                                FS_TYPE_REAL | FS_PATH_BASE, TAG_FILESYSTEM);
        if (len > 0 && raw) {
            q2sv_dataset_t parsed;
            if (sv_ds_parse_((const char *)raw, (size_t)len, &parsed)) {
                s_ds = parsed;
            } else {
                /* Fail CLOSED: no adoption, no clears, no re-migration that
                 * could resurrect cleared maps.  One bounded report. */
                s_ds.corrupt = true;
                sv_report_("the dataset descriptor was rejected",
                           Q2SV_DS_PATH);
            }
        } else {
            /* First use: a fresh plain-local dataset. */
            memset(&s_ds, 0, sizeof(s_ds));
            s_ds.loaded = true;
            s_ds.owner = Q2SV_OWNER_NONE;
            s_ds.epoch = 1;
        }
        if (raw)
            FS_FreeFile(raw);
    }
    if (s_ds.loaded && !s_ds.corrupt && !recovered && !s_fx_ds_guard) {
        recovered = true;
        sv_clear_recover_();             /* finish/roll back an interrupted clear */
    }
    if (s_ds.loaded && !s_ds.corrupt && s_sv.id.valid)
        sv_ds_migrate_active_mod_();
}

/* The document for `id` was saved (or emptied) as a local working file.
 * Keeps the manifest exact; an authored-EMPTY map keeps its entry with no
 * local and no source, which is precisely "explicit empty state". */
static void sv_ds_note_local_saved_(const q2sv_identity_t *id,
                                    const unsigned char sha[32],
                                    uint32_t regions, uint32_t points)
{
    sv_ds_ensure_();
    if (s_ds.corrupt)
        return;
    q2sv_ds_entry_t *e = sv_ds_find_(id);
    if (!e) {
        if (s_ds.num_entries >= Q2SV_DS_MAX_ENTRIES) {
            s_ds.overflow = true;
            sv_report_("the working dataset exceeds the declared cap", id->map);
            return;
        }
        e = &s_ds.entries[s_ds.num_entries++];
        memset(e, 0, sizeof(*e));
        Q_strlcpy(e->mod, id->mod, sizeof(e->mod));
        Q_strlcpy(e->map, id->map, sizeof(e->map));
        e->checksum = id->checksum;
    }
    e->has_local = true;
    memcpy(e->local_sha256, sha, 32);
    e->regions = regions;
    e->points = points;
    sv_ds_commit_();
}

static void sv_ds_note_local_emptied_(const q2sv_identity_t *id)
{
    sv_ds_ensure_();
    if (s_ds.corrupt)
        return;
    q2sv_ds_entry_t *e = sv_ds_find_(id);
    if (!e) {
        if (s_ds.num_entries >= Q2SV_DS_MAX_ENTRIES)
            return;
        e = &s_ds.entries[s_ds.num_entries++];
        memset(e, 0, sizeof(*e));
        Q_strlcpy(e->mod, id->mod, sizeof(e->mod));
        Q_strlcpy(e->map, id->map, sizeof(e->map));
        e->checksum = id->checksum;
    }
    e->has_local = false;
    e->src_generation = 0;
    memset(e->src_sha256, 0, sizeof(e->src_sha256));
    memset(e->local_sha256, 0, sizeof(e->local_sha256));
    e->regions = 0;
    e->points = 0;
    sv_ds_commit_();
}

/* ================================================================== */
/* Resolved immutable generation                                      */
/* ================================================================== */

static void sv_release_resolved_storage_(void)
{
    /* These arrays are deliberately allocated with the fallible C heap in
     * sv_resolve_generation_.  Zone allocation is fatal on OOM, which would
     * turn an otherwise rejectable new stamp into a client crash. */
    if (s_sv.res_regions) free(s_sv.res_regions);
    if (s_sv.res_sources) free(s_sv.res_sources);
    if (s_sv.res_doc_map) free(s_sv.res_doc_map);
    s_sv.res_regions = NULL;
    s_sv.res_sources = NULL;
    s_sv.res_doc_map = NULL;
    s_sv.res_num_regions = 0;
    s_sv.res_num_sources = 0;
    s_sv.res_has_sky_exit = false;
}

static void sv_free_resolved_(void)
{
    /* Only a real drop is a generation CHANGE.  Bumping unconditionally made a
     * disabled family publish a new generation every single frame, which the
     * renderer correctly read as "the candidates are stale" — so every
     * re-enable rebuilt and re-prepared instead of being uniform-only work. */
    bool had = s_sv.res_valid || s_sv.res_regions || s_sv.res_sources;

    sv_release_resolved_storage_();
    s_sv.res_valid = false;
    if (had)
        s_sv.res_generation++;
}

static void sv_emission_dir_(const q2sv_region_t *r, const vec3_t normal,
                             vec3_t out)
{
    switch (r->direction) {
    case Q2SV_DIR_UP:
        VectorSet(out, 0.0f, 0.0f, 1.0f);
        return;
    case Q2SV_DIR_NORMAL:
        VectorCopy(normal, out);
        break;
    default:                        /* Mixed: normal push bending toward up */
        out[0] = normal[0];
        out[1] = normal[1];
        out[2] = normal[2] + 1.0f;
        break;
    }
    if (VectorNormalize(out) <= 0.0f)
        VectorSet(out, 0.0f, 0.0f, 1.0f);
}

/* Free distance from a source along its emission direction.  Resolved ONCE per
 * generation from the client-safe collision model, never per frame, and used
 * only to cap the plume so a lobe is not pushed through a ceiling. */
static float sv_source_clearance_(const vec3_t origin, const vec3_t dir,
                                  float want, bool *out_sky_exit)
{
    vec3_t start, end;
    trace_t tr;

    if (out_sky_exit)
        *out_sky_exit = false;
    VectorMA(origin, 2.0f, dir, start);
    VectorMA(start, want, dir, end);
    /* Authored surface geometry is a function of the BSP only.  CL_Trace also
     * includes moving players, monsters and brush entities; retracing A while
     * adding unrelated B could therefore change A's clearance and silhouette.
     * World-only collision makes the resolved source byte-stable. */
    CM_BoxTrace(&tr, start, end, vec3_origin, vec3_origin,
                cl.bsp->nodes, MASK_SOLID, cl.csr.extended);
    if (tr.fraction >= 1.0f)
        return want;
    /* A sky brush is an exit from the authored level, not a solid ceiling.
     * Keep the full trajectory and carry the identity to the renderer; the
     * accepted physical-sky stencil split supplies visibility beyond it while
     * ordinary walls and ceilings retain the shortening below. */
    if (CL_AVFX_SurfaceIsSky(tr.surface)) {
        if (out_sky_exit)
            *out_sky_exit = true;
        return want;
    }
    float got = want * tr.fraction - 4.0f;
    return got > 8.0f ? got : 8.0f;
}

/* Copy the 23 scalar fields into a published region.  One place, so the full
 * resolve and the scalar-only update can never disagree about a field. */
static void sv_fill_region_scalars_(const q2sv_region_t *src,
                                    r_avfx_sv_region_t *dst)
{
    dst->color[0]           = src->f[Q2SV_F_COLOR_R];
    dst->color[1]           = src->f[Q2SV_F_COLOR_G];
    dst->color[2]           = src->f[Q2SV_F_COLOR_B];
    dst->intensity          = src->f[Q2SV_F_INTENSITY];
    dst->density            = src->f[Q2SV_F_DENSITY];
    dst->opacity            = src->f[Q2SV_F_OPACITY];
    dst->size               = src->f[Q2SV_F_SIZE];
    dst->size_variation     = src->f[Q2SV_F_SIZE_VARIATION];
    dst->source_width       = src->f[Q2SV_F_SOURCE_WIDTH];
    dst->edge_softness      = src->f[Q2SV_F_EDGE_SOFTNESS];
    dst->plume_height       = src->f[Q2SV_F_PLUME_HEIGHT];
    dst->lifetime           = src->f[Q2SV_F_LIFETIME];
    dst->rise_speed         = src->f[Q2SV_F_RISE_SPEED];
    dst->normal_push        = src->f[Q2SV_F_NORMAL_PUSH];
    dst->buoyancy_blend     = src->f[Q2SV_F_BUOYANCY_BLEND];
    dst->drift_speed        = src->f[Q2SV_F_DRIFT_SPEED];
    dst->drift_angle        = src->f[Q2SV_F_DRIFT_ANGLE];
    dst->turbulence_amount  = src->f[Q2SV_F_TURB_AMOUNT];
    dst->turbulence_scale   = src->f[Q2SV_F_TURB_SCALE];
    dst->turbulence_speed   = src->f[Q2SV_F_TURB_SPEED];
    dst->spread             = src->f[Q2SV_F_SPREAD];
    dst->dissipation        = src->f[Q2SV_F_DISSIPATION];
    dst->lighting_response  = src->f[Q2SV_F_LIGHTING_RESPONSE];
}

/* Recompute one region's culling AABB from its already-resolved sources and
 * the CURRENT scalars.  No traces, no allocation, no topology: everything a
 * slider can change is derived here, which is what keeps a slider edit off the
 * structural path entirely. */
static void sv_region_bounds_(const q2sv_region_t *src,
                              const r_avfx_sv_source_t *sources,
                              r_avfx_sv_region_t *dst)
{
    vec3_t mins, maxs;
    float sw     = src->f[Q2SV_F_SOURCE_WIDTH];
    float size   = src->f[Q2SV_F_SIZE];
    float spread = src->f[Q2SV_F_SPREAD];
    float plume  = src->f[Q2SV_F_PLUME_HEIGHT];
    float drift  = src->f[Q2SV_F_DRIFT_SPEED] * src->f[Q2SV_F_LIFETIME];
    if (drift > 96.0f)
        drift = 96.0f;                   /* the shader clamps it the same way */
    /* Radius growth, the outward cone walk and the drift — the same terms the
     * shader applies, so culling follows what is actually drawn. */
    float base_r = 24.0f * sw * size;
    float reach  = base_r * (1.35f + spread * 0.35f)
                 + spread * (24.0f * sw * 0.8f + plume * 0.45f)
                 + drift;

    ClearBounds(mins, maxs);
    for (int k = 0; k < dst->num_sources; k++) {
        const r_avfx_sv_source_t *o = &sources[dst->first_source + k];
        vec3_t dir, tip, lo, hi;
        float clr = o->clearance < plume ? o->clearance : plume;

        sv_emission_dir_(src, o->normal, dir);
        VectorMA(o->origin, clr, dir, tip);
        for (int a = 0; a < 3; a++) {
            lo[a] = (o->origin[a] < tip[a] ? o->origin[a] : tip[a]) - reach;
            hi[a] = (o->origin[a] > tip[a] ? o->origin[a] : tip[a]) + reach;
        }
        AddPointToBounds(lo, mins, maxs);
        AddPointToBounds(hi, mins, maxs);
    }
    VectorCopy(mins, dst->mins);
    VectorCopy(maxs, dst->maxs);
}

/* Scalar-only refresh of the published generation: values and bounds, IN
 * PLACE, with the SAME structural generation.  The renderer sees only a
 * params-generation bump and re-uploads one small texture — no candidates, no
 * preparation, no compile and no loading screen. */
static void sv_update_region_scalars_(void)
{
    if (!s_sv.res_valid || !s_sv.res_doc_map) {
        s_sv.res_revision = s_sv.doc.revision;
        return;
    }
    for (int i = 0; i < s_sv.res_num_regions; i++) {
        int di = s_sv.res_doc_map[i];
        if (di < 0 || di >= s_sv.doc.num_regions)
            continue;
        sv_fill_region_scalars_(&s_sv.doc.regions[di], &s_sv.res_regions[i]);
        sv_region_bounds_(&s_sv.doc.regions[di], s_sv.res_sources,
                          &s_sv.res_regions[i]);
    }
    s_sv.res_revision = s_sv.doc.revision;
    s_sv.res_params_generation++;
}

/* A failed structural resolve is latched by the exact attempted document and
 * rendering controls.  It must neither erase the resident generation nor run
 * the same allocations/topology work every frame.  Any real document edit,
 * quality/cap change or world change makes the key different and retries. */
static bool              s_resolve_failed;
static q2sv_identity_t   s_resolve_fail_id;
static uint32_t          s_resolve_fail_struct_rev;
static int               s_resolve_fail_quality, s_resolve_fail_max_lobes;
static const bsp_t      *s_resolve_fail_bsp;

static bool sv_resolve_failure_matches_(void)
{
    return s_resolve_failed
        && sv_identity_equal_(&s_resolve_fail_id, &s_sv.id)
        && s_resolve_fail_struct_rev == s_sv.doc.struct_revision
        && s_resolve_fail_quality == sv_effective_quality_()
        && s_resolve_fail_max_lobes == clampi_(sv_max_lobes->integer, 64, 8192)
        && s_resolve_fail_bsp == cl.bsp;
}

static bool sv_resolve_reject_(const char *en, const char *ru)
{
    if (!sv_resolve_failure_matches_())
        sv_refuse_(en, ru);
    s_resolve_failed = true;
    s_resolve_fail_id = s_sv.id;
    s_resolve_fail_struct_rev = s_sv.doc.struct_revision;
    s_resolve_fail_quality = sv_effective_quality_();
    s_resolve_fail_max_lobes = clampi_(sv_max_lobes->integer, 64, 8192);
    s_resolve_fail_bsp = cl.bsp;
    return false;
}

static void sv_resolve_failure_clear_(void)
{
    s_resolve_failed = false;
    memset(&s_resolve_fail_id, 0, sizeof(s_resolve_fail_id));
    s_resolve_fail_struct_rev = 0;
    s_resolve_fail_quality = s_resolve_fail_max_lobes = 0;
    s_resolve_fail_bsp = NULL;
}

static uint32_t sv_resolved_identity_key_(void)
{
    uint32_t k = mix32_(0x51ed270bu, s_sv.id.checksum);
    for (const char *p = s_sv.id.mod; *p; p++)
        k = mix32_(k, (unsigned char)*p);
    for (const char *p = s_sv.id.map; *p; p++)
        k = mix32_(k, (unsigned char)*p);
    k = mix32_(k, s_sv.doc_generation);
    for (int i = 0; i < 32; i++)
        k = mix32_(k, s_sv.doc_sha256[i]);
    return k;
}

/* Build the immutable arrays the renderer holds for the life of a generation.
 *
 * This is the ONLY place that touches topology, collision or allocation for the
 * feature's data, and it runs from Frame() when the document actually changed —
 * never from PublishFrame(). */
static bool sv_resolve_generation_(void)
{
    const q2px_surface_topology_t *topo;
    int *bsp_to_topo = NULL;
    r_avfx_sv_region_t *new_regions = NULL;
    r_avfx_sv_source_t *new_sources = NULL;
    int *new_doc_map = NULL;
    int new_num_regions = 0, new_num_sources = 0;
    bool new_has_sky_exit = false;
    bool ok = false;

    if (sv_resolve_failure_matches_())
        return false;

    /* Capacity failure is non-destructive: keep the already published
     * generation and let the user remove a region or lower the per-shape cap. */
    if (!sv_independent_capacity_allows_(&s_sv.doc, 0)) {
        return sv_resolve_reject_(
            "Surface Volumes: independent-shape capacity exceeded; "
            "the previous effects remain active.",
            "Объёмный пар и дым: превышена ёмкость независимых форм; "
            "предыдущие эффекты сохранены.");
    }

    if (!s_sv.doc_loaded || !s_sv.id.valid)
        return false;

    /* An empty document is a successful structural generation too.  Mark it
     * resolved so the editor does not retry this no-op every frame. */
    if (s_sv.doc.num_regions <= 0) {
        sv_release_resolved_storage_();
        s_sv.res_valid = true;
        s_sv.res_revision = s_sv.doc.revision;
        s_sv.res_struct_rev = s_sv.doc.struct_revision;
        s_sv.res_params_generation++;
        s_sv.res_generation++;
        s_sv.res_identity_key = sv_resolved_identity_key_();
        sv_resolve_failure_clear_();
        return true;
    }
    /* ca_loading/ca_precached are included for the same reason as the
     * identity gate: the precache-time Frame must resolve a SAVED document
     * so named step 18 prepares under the loading UI (PO 2026-08-15). */
    if (cls.state < ca_loading || !cl.bsp)
        return false;

    topo = Q2PX_SurfaceTopology_Ensure(cl.bsp, "surface volumes resolve");
    if (!topo || topo->num_faces <= 0)
        return sv_resolve_reject_(
            "Surface Volumes: map topology could not be resolved; the previous effects remain active.",
            "Объёмный пар и дым: топологию карты не удалось разрешить; предыдущие эффекты сохранены.");

    bsp_to_topo = malloc(sizeof(int) * (size_t)cl.bsp->numfaces);
    if (!bsp_to_topo)
        return sv_resolve_reject_(
            "Surface Volumes: not enough memory for the new shape; the previous effects remain active.",
            "Объёмный пар и дым: недостаточно памяти для новой формы; предыдущие эффекты сохранены.");
    for (int i = 0; i < cl.bsp->numfaces; i++)
        bsp_to_topo[i] = -1;
    for (int i = 0; i < topo->num_faces; i++) {
        int b = topo->faces[i].bsp_face_index;
        if (b >= 0 && b < cl.bsp->numfaces)
            bsp_to_topo[b] = i;
    }

    new_regions = calloc((size_t)s_sv.doc.num_regions, sizeof(*new_regions));
    new_sources = calloc((size_t)(s_sv.doc.num_points ? s_sv.doc.num_points : 1),
                         sizeof(*new_sources));
    new_doc_map = calloc((size_t)s_sv.doc.num_regions, sizeof(*new_doc_map));
    if (!new_regions || !new_sources || !new_doc_map)
        goto done;

    for (int i = 0; i < s_sv.doc.num_regions; i++) {
        const q2sv_region_t *src = &s_sv.doc.regions[i];
        r_avfx_sv_region_t *dst = &new_regions[new_num_regions];
        int first = new_num_sources;
        int written = 0;
        int first_valid_tf = -1;

        if (!src->enabled || src->num_points <= 0)
            continue;

        for (int k = 0; k < src->num_points; k++) {
            const q2sv_point_t *pt = &s_sv.doc.points[src->first_point + k];
            vec3_t origin, T, B, normal, dir;
            int tf;

            if (pt->bsp_face < 0 || pt->bsp_face >= cl.bsp->numfaces)
                continue;                       /* stale id: skipped, never guessed */
            tf = bsp_to_topo[pt->bsp_face];
            if (tf < 0)
                continue;
            if (first_valid_tf < 0)
                first_valid_tf = tf;

            Q2PX_SurfaceTopology_FaceBasis(topo, tf, origin, T, B);
            VectorMA(origin, pt->u, T, origin);
            VectorMA(origin, pt->v, B, origin);
            VectorCopy(topo->faces[tf].normal, normal);
            sv_emission_dir_(src, normal, dir);

            r_avfx_sv_source_t *o = &new_sources[new_num_sources++];
            VectorCopy(origin, o->origin);
            VectorCopy(normal, o->normal);
            o->radius = 24.0f;      /* base; the live source width scales it */
            /* Trace once to the schema MAXIMUM plume: the trace is structural,
             * the live plume slider only clamps the reach in the shader, so a
             * slider can never demand a new trace. */
            o->clearance = sv_source_clearance_(origin, dir, 1024.0f,
                                                &o->sky_exit);
            new_has_sky_exit |= o->sky_exit;
            written++;
        }
        if (!written) {
            new_num_sources = first;
            continue;
        }
        dst->cluster = topo->faces[first_valid_tf].cluster;
        dst->area    = topo->faces[first_valid_tf].area;
        dst->first_source = first;
        dst->num_sources  = written;
        dst->direction    = src->direction;
        dst->seed         = src->seed;
        sv_fill_region_scalars_(src, dst);
        sv_region_bounds_(src, new_sources, dst);
        new_doc_map[new_num_regions] = i;
        new_num_regions++;
    }

    ok = true;

done:
    if (bsp_to_topo)
        free(bsp_to_topo);
    if (!ok) {
        free(new_regions);
        free(new_sources);
        free(new_doc_map);
        return sv_resolve_reject_(
            "Surface Volumes: not enough memory for the new shape; the previous effects remain active.",
            "Объёмный пар и дым: недостаточно памяти для новой формы; предыдущие эффекты сохранены.");
    }

    /* Client-side transaction: only a complete new immutable generation may
     * retire the one currently published to the renderer. */
    sv_release_resolved_storage_();
    s_sv.res_regions = new_regions;
    s_sv.res_sources = new_sources;
    s_sv.res_doc_map = new_doc_map;
    s_sv.res_num_regions = new_num_regions;
    s_sv.res_num_sources = new_num_sources;
    s_sv.res_has_sky_exit = new_has_sky_exit;
    s_sv.res_valid = true;
    s_sv.res_revision = s_sv.doc.revision;
    s_sv.res_struct_rev = s_sv.doc.struct_revision;
    s_sv.res_params_generation++;
    s_sv.res_generation++;
    s_sv.res_identity_key = sv_resolved_identity_key_();
    sv_resolve_failure_clear_();
    return true;
}

/* ================================================================== */
/* The cheap frame seam                                               */
/* ================================================================== */

/* PUBLICATION ONLY.  Immutable pointers, generation and scalars.
 *
 * Forbidden here, and enforced by the contract guard plus its controlled RED:
 * file I/O, parse/hash, BSP/topology scan, candidate/noise generation, GL
 * allocation/upload/program work, and waiting for a worker. */
/* One diagnostic line per map load, printed from CL_PrepRefresh right after
 * the precache-time Frame/Publish pair: the cold-load contract needs the
 * saved document REQUESTED before registration.  A requested=0 here with a
 * dataset entry present is the exact regression class of 2026-08-15. */
void CL_AvfxSurfaceVolumes_PrecacheReport(void)
{
    bool on = CL_AVFX_MasterEnabled() && sv_master && sv_master->integer != 0;
    Com_SubsystemPrintf(PRINT_ALL, PRINT_SUBSYSTEM_AVFX_SURFACE_VOLUMES, "precache publish requested=%d "
               "(master=%d loaded=%d regions=%d sources=%d res=%d state=%d)\n",
               (on && s_sv.res_valid && s_sv.res_num_regions > 0) ? 1 : 0,
               on ? 1 : 0, s_sv.doc_loaded ? 1 : 0, s_sv.doc.num_regions,
               s_sv.res_num_sources, s_sv.res_valid ? 1 : 0, (int)cls.state);
}

void CL_AvfxSurfaceVolumes_PublishFrame(void)
{
    r_avfx_surface_volumes_t snap;

    sv_register_cvars_();
    memset(&snap, 0, sizeof(snap));

    bool on = CL_AVFX_MasterEnabled() && sv_master->integer != 0;
    snap.requested = on && s_sv.res_valid && s_sv.res_num_regions > 0;
    snap.has_sky_exit = snap.requested && s_sv.res_has_sky_exit;
    snap.quality       = clampi_((int)lroundf(sv_quality->value), 0, 3);
    snap.gpu_budget_ms = clampf_(sv_gpu_budget->value, 0.10f, 4.00f);
    snap.max_lobes     = clampi_(sv_max_lobes->integer, 64, 8192);
    snap.lod           = clampi_(sv_lod->integer, 0, 3);
    snap.debug         = sv_debug ? clampi_(sv_debug->integer, 0, 3) : 0;

    snap.generation         = s_sv.res_generation;
    snap.params_generation  = s_sv.res_params_generation;
    snap.identity_key       = s_sv.res_identity_key;
    snap.bsp_checksum       = s_sv.id.checksum;
    snap.sidecar_generation = s_sv.doc_generation;
    snap.num_regions        = snap.requested ? s_sv.res_num_regions : 0;
    snap.regions            = snap.requested ? s_sv.res_regions : NULL;
    snap.num_sources        = snap.requested ? s_sv.res_num_sources : 0;
    snap.sources            = snap.requested ? s_sv.res_sources : NULL;
    snap.anim_time          = s_sv.anim_time;

    /* A runtime fixture is a publication override, never an authored edit.
     * Select the complete fixture snapshot atomically; all player doc, undo,
     * resolved, dirty and persistence state remains byte-identical. */
    if (s_fx_sky_active_slot >= 0) {
        const q2sv_sky_fixture_slot_t *fx =
            &s_fx_sky_slots[s_fx_sky_active_slot];
        snap.requested          = on;
        snap.has_sky_exit       = on && fx->has_sky_exit;
        snap.generation         = fx->generation;
        snap.params_generation  = fx->params_generation;
        snap.identity_key       = fx->identity_key;
        snap.bsp_checksum       = fx->bsp_checksum;
        snap.sidecar_generation = 0;
        snap.num_regions        = on ? 1 : 0;
        snap.regions            = on ? &fx->region : NULL;
        snap.num_sources        = on ? fx->num_sources : 0;
        snap.sources            = on ? fx->source : NULL;
    }

    /* Key light from the ONE accepted celestial owner.  These are scalar reads
     * of an already-resolved per-frame structure — no scan, no allocation and
     * no I/O, so the seam stays cheap. */
    snap.ambient = 0.30f;
    if (snap.requested) {
        cl_avfx_celestial_lighting_t cel;
        CL_AVFX_GetCelestialLighting(&cel);
        if (cel.active) {
            float sun = cel.sun_illuminance * cel.sun_cloud_t;
            float moon = cel.moon_illuminance * cel.moon_cloud_t;
            const float *dir = (sun >= moon) ? cel.sun_dir : cel.moon_dir;
            const float *tint = (sun >= moon) ? cel.sun_tint : cel.moon_tint;
            float lum = (sun >= moon) ? sun : moon;
            if (lum > 0.001f) {
                snap.light_dir[0] = dir[0];
                snap.light_dir[1] = dir[1];
                snap.light_dir[2] = dir[2];
                /* Bounded to 1: the celestial illuminance is a scene-lighting
                 * multiplier that can run well above one, and feeding it raw
                 * saturated every lobe to white. */
                snap.light_color[0] = clampf_(tint[0] * (0.6f + lum), 0.0f, 1.0f);
                snap.light_color[1] = clampf_(tint[1] * (0.6f + lum), 0.0f, 1.0f);
                snap.light_color[2] = clampf_(tint[2] * (0.6f + lum), 0.0f, 1.0f);
                snap.light_active = 1.0f;
                snap.ambient = clampf_(0.16f + 0.34f * (1.0f - cel.ambient_darkness),
                                       0.05f, 0.8f);
            }
        }
    }

    R_AvfxSurfaceVolumes_Publish(&snap);
}

/* ================================================================== */
/* Undo / redo                                                        */
/* ================================================================== */

static void sv_undo_clear_(void)
{
    for (int i = 0; i < Q2SV_UNDO_LEVELS; i++) {
        sv_doc_free_(&s_sv.undo[i]);
        sv_doc_free_(&s_sv.redo[i]);
    }
    s_sv.undo_count = s_sv.undo_head = 0;
    s_sv.redo_count = 0;
}

static bool sv_undo_push_(void)
{
    q2sv_doc_t copy;
    if (!sv_doc_copy_(&copy, &s_sv.doc))
        return false;
    sv_doc_free_(&s_sv.undo[s_sv.undo_head]);
    s_sv.undo[s_sv.undo_head] = copy;
    s_sv.undo_head = (s_sv.undo_head + 1) % Q2SV_UNDO_LEVELS;
    if (s_sv.undo_count < Q2SV_UNDO_LEVELS)
        s_sv.undo_count++;
    for (int i = 0; i < s_sv.redo_count; i++)
        sv_doc_free_(&s_sv.redo[i]);
    s_sv.redo_count = 0;
    return true;
}

static bool sv_undo_(void)
{
    if (s_sv.undo_count <= 0)
        return false;
    int target = (s_sv.undo_head + Q2SV_UNDO_LEVELS - 1)
               % Q2SV_UNDO_LEVELS;
    if (!sv_independent_capacity_allows_(&s_sv.undo[target], 0)) {
        sv_refuse_("Surface Volumes: undo would exceed independent-shape capacity.",
                   "Объёмный пар и дым: отмена превысила бы ёмкость независимых форм.");
        return false;
    }
    q2sv_doc_t cur;
    if (!sv_doc_copy_(&cur, &s_sv.doc))
        return false;
    if (s_sv.redo_count < Q2SV_UNDO_LEVELS) {
        s_sv.redo[s_sv.redo_count++] = cur;
    } else {
        sv_doc_free_(&cur);
    }
    s_sv.undo_head = (s_sv.undo_head + Q2SV_UNDO_LEVELS - 1) % Q2SV_UNDO_LEVELS;
    s_sv.undo_count--;
    uint32_t clock_rev  = s_sv.doc.revision;
    uint32_t clock_srev = s_sv.doc.struct_revision;
    sv_doc_free_(&s_sv.doc);
    s_sv.doc = s_sv.undo[s_sv.undo_head];
    memset(&s_sv.undo[s_sv.undo_head], 0, sizeof(s_sv.undo[0]));
    /* The snapshot carries the OLD revision counters, and rewinding them can
     * land touch_struct's +1 EXACTLY on the value the renderer already
     * matched — publish then sees "no change" and the screen keeps drawing a
     * point the document no longer has (the PO's dead Ctrl+Z, 2026-08-13
     * 18:23).  Content comes from the snapshot; the clock stays monotonic. */
    if (s_sv.doc.revision < clock_rev)
        s_sv.doc.revision = clock_rev;
    if (s_sv.doc.struct_revision < clock_srev)
        s_sv.doc.struct_revision = clock_srev;
    sv_doc_touch_struct_();
    s_sv.selected = clampi_(s_sv.selected, -1, s_sv.doc.num_regions - 1);
    return true;
}

static bool sv_redo_(void)
{
    if (s_sv.redo_count <= 0)
        return false;
    if (!sv_independent_capacity_allows_(&s_sv.redo[s_sv.redo_count - 1], 0)) {
        sv_refuse_("Surface Volumes: redo would exceed independent-shape capacity.",
                   "Объёмный пар и дым: повтор превысил бы ёмкость независимых форм.");
        return false;
    }
    q2sv_doc_t cur;
    if (!sv_doc_copy_(&cur, &s_sv.doc))
        return false;
    sv_doc_free_(&s_sv.undo[s_sv.undo_head]);
    s_sv.undo[s_sv.undo_head] = cur;
    s_sv.undo_head = (s_sv.undo_head + 1) % Q2SV_UNDO_LEVELS;
    if (s_sv.undo_count < Q2SV_UNDO_LEVELS)
        s_sv.undo_count++;
    uint32_t clock_rev  = s_sv.doc.revision;
    uint32_t clock_srev = s_sv.doc.struct_revision;
    sv_doc_free_(&s_sv.doc);
    s_sv.doc = s_sv.redo[--s_sv.redo_count];
    memset(&s_sv.redo[s_sv.redo_count], 0, sizeof(s_sv.redo[0]));
    /* Same monotonic-clock rule as sv_undo_ — a redo snapshot is just as old. */
    if (s_sv.doc.revision < clock_rev)
        s_sv.doc.revision = clock_rev;
    if (s_sv.doc.struct_revision < clock_srev)
        s_sv.doc.struct_revision = clock_srev;
    sv_doc_touch_struct_();
    s_sv.selected = clampi_(s_sv.selected, -1, s_sv.doc.num_regions - 1);
    return true;
}

/* ================================================================== */
/* Regions                                                            */
/* ================================================================== */

static int sv_region_add_(void)
{
    if (!sv_reserve_regions_(&s_sv.doc, s_sv.doc.num_regions + 1))
        return -1;
    if (!sv_undo_push_())
        return -1;
    q2sv_region_t *r = &s_sv.doc.regions[s_sv.doc.num_regions];
    sv_region_defaults_(r, s_sv.doc.num_regions);
    r->first_point = s_sv.doc.num_points;
    r->num_points = 0;
    s_sv.doc.num_regions++;
    sv_doc_touch_struct_();
    return s_sv.doc.num_regions - 1;
}

/* Points are stored as one contiguous run per region, so a delete or an insert
 * compacts the pool and re-bases every following region.  Doing it in one place
 * is what keeps `first_point`/`num_points` an invariant rather than a habit. */
static bool sv_region_insert_point_(int region, const q2sv_point_t *pt)
{
    q2sv_region_t *r;
    int at;

    if (region < 0 || region >= s_sv.doc.num_regions)
        return false;
    r = &s_sv.doc.regions[region];
    if (r->num_points >= Q2SV_MAX_REGION_POINTS)
        return false;
    if (r->enabled && r->num_points == 0
        && !sv_independent_capacity_allows_(&s_sv.doc, 1)) {
        sv_refuse_("Surface Volumes: no independent capacity for another shape.",
                   "Объёмный пар и дым: нет ёмкости для ещё одной независимой формы.");
        return false;
    }
    if (!sv_reserve_points_(&s_sv.doc, s_sv.doc.num_points + 1))
        return false;

    at = r->first_point + r->num_points;
    memmove(&s_sv.doc.points[at + 1], &s_sv.doc.points[at],
            sizeof(q2sv_point_t) * (size_t)(s_sv.doc.num_points - at));
    s_sv.doc.points[at] = *pt;
    s_sv.doc.num_points++;
    r->num_points++;
    for (int i = region + 1; i < s_sv.doc.num_regions; i++)
        s_sv.doc.regions[i].first_point++;
    sv_doc_touch_struct_();
    return true;
}

static void sv_region_remove_point_(int region, int index_in_region)
{
    q2sv_region_t *r;
    int at;

    if (region < 0 || region >= s_sv.doc.num_regions)
        return;
    r = &s_sv.doc.regions[region];
    if (index_in_region < 0 || index_in_region >= r->num_points)
        return;
    at = r->first_point + index_in_region;
    memmove(&s_sv.doc.points[at], &s_sv.doc.points[at + 1],
            sizeof(q2sv_point_t) * (size_t)(s_sv.doc.num_points - at - 1));
    s_sv.doc.num_points--;
    r->num_points--;
    for (int i = region + 1; i < s_sv.doc.num_regions; i++)
        s_sv.doc.regions[i].first_point--;
    sv_doc_touch_struct_();
}

static void sv_region_delete_(int region)
{
    if (region < 0 || region >= s_sv.doc.num_regions)
        return;
    if (!sv_undo_push_())
        return;
    q2sv_region_t *r = &s_sv.doc.regions[region];
    int first = r->first_point, count = r->num_points;
    memmove(&s_sv.doc.points[first], &s_sv.doc.points[first + count],
            sizeof(q2sv_point_t) * (size_t)(s_sv.doc.num_points - first - count));
    s_sv.doc.num_points -= count;
    memmove(&s_sv.doc.regions[region], &s_sv.doc.regions[region + 1],
            sizeof(q2sv_region_t) * (size_t)(s_sv.doc.num_regions - region - 1));
    s_sv.doc.num_regions--;
    for (int i = region; i < s_sv.doc.num_regions; i++)
        s_sv.doc.regions[i].first_point -= count;
    if (s_sv.selected >= s_sv.doc.num_regions)
        s_sv.selected = s_sv.doc.num_regions - 1;
    sv_doc_touch_struct_();
}

static void sv_region_duplicate_(int region)
{
    if (region < 0 || region >= s_sv.doc.num_regions)
        return;
    if (s_sv.doc.num_regions >= Q2SV_MAX_REGIONS)
        return;
    q2sv_region_t src = s_sv.doc.regions[region];
    if (src.enabled && src.num_points > 0
        && !sv_independent_capacity_allows_(&s_sv.doc, 1)) {
        sv_refuse_("Surface Volumes: no independent capacity for another copy.",
                   "Объёмный пар и дым: нет ёмкости для ещё одной независимой копии.");
        return;
    }
    if (!sv_reserve_regions_(&s_sv.doc, s_sv.doc.num_regions + 1))
        return;
    if (!sv_reserve_points_(&s_sv.doc, s_sv.doc.num_points + src.num_points))
        return;
    if (!sv_undo_push_())
        return;
    /* The copy is appended, so its points go to the end of the pool and no
     * existing region has to be re-based. */
    int first = s_sv.doc.num_points;
    memcpy(&s_sv.doc.points[first], &s_sv.doc.points[src.first_point],
           sizeof(q2sv_point_t) * (size_t)src.num_points);
    s_sv.doc.num_points += src.num_points;

    q2sv_region_t *dst = &s_sv.doc.regions[s_sv.doc.num_regions];
    *dst = src;
    dst->first_point = first;
    dst->seed = mix32_(src.seed, 0x2545f491u) | 1u;
    Q_snprintf(dst->name, sizeof(dst->name), "%.*s %s",
               (int)sizeof(dst->name) - 8, src.name, L_("copy", "копия"));
    s_sv.doc.num_regions++;
    s_sv.selected = s_sv.doc.num_regions - 1;
    sv_doc_touch_struct_();
}

/* ================================================================== */
/* Picking — the narrow Adapter over the shared topology authority    */
/* ================================================================== */

static bool sv_screen_ray_(int wx, int wy, vec3_t out_start, vec3_t out_dir)
{
    int cx = 0, cy = 0;

    if (!SCR_WindowToContent(wx, wy, &cx, &cy))
        return false;

    const refdef_t *rd = &cl.refdef;
    if (rd->width <= 0 || rd->height <= 0)
        return false;

    float nx = 2.0f * ((float)(cx - rd->x) / (float)rd->width) - 1.0f;
    float ny = 1.0f - 2.0f * ((float)(cy - rd->y) / (float)rd->height);
    if (nx < -1.0f || nx > 1.0f || ny < -1.0f || ny > 1.0f)
        return false;

    float tx = tanf(DEG2RAD(rd->fov_x) * 0.5f);
    float ty = tanf(DEG2RAD(rd->fov_y) * 0.5f);

    vec3_t forward, right, up;
    AngleVectors(rd->viewangles, forward, right, up);

    VectorCopy(rd->vieworg, out_start);
    for (int i = 0; i < 3; i++)
        out_dir[i] = forward[i] + nx * tx * right[i] + ny * ty * up[i];
    if (VectorNormalize(out_dir) <= 0.0f)
        return false;
    return true;
}

/* Resolve the nearest VISIBLE eligible static-world face under the cursor.
 * Behaviour is deliberately identical to the accepted Surface Drawing pick: the
 * client trace is the occlusion gate, and the topology resolver must agree with
 * the collision hit in both plane normal and distance, so a face is never
 * guessed.  Every orientation is accepted here — floors, walls, ceilings and
 * every slope are all valid Volume sources. */
static bool sv_pick_(int wx, int wy, q2px_topo_rayhit_t *hit, const char **why)
{
    vec3_t start, dir, end;
    trace_t tr;

    if (why) *why = NULL;
    if (cls.state != ca_active || !cl.bsp) {
        if (why) *why = L_("no map", "нет карты");
        return false;
    }
    if (!sv_screen_ray_(wx, wy, start, dir)) {
        if (why) *why = L_("outside the 3D view", "вне трёхмерного вида");
        return false;
    }
    VectorMA(start, Q2SV_PICK_RANGE_WU, dir, end);
    CL_Trace(&tr, start, end, vec3_origin, vec3_origin, MASK_SOLID);
    if (tr.fraction >= 1.0f) {
        if (why) *why = L_("nothing under the cursor", "под курсором ничего нет");
        return false;
    }
    if (tr.ent && tr.ent != (struct edict_s *)cl_entities) {
        if (why) *why = L_("a moving object is in the way", "мешает подвижный объект");
        return false;
    }
    if (tr.surface && (tr.surface->flags
        & (SURF_SKY | SURF_WARP | SURF_NODRAW | SURF_TRANS_MASK))) {
        if (why) *why = L_("sky, liquid or a see-through surface",
                           "небо, жидкость или прозрачная поверхность");
        return false;
    }

    const q2px_surface_topology_t *topo =
        Q2PX_SurfaceTopology_Ensure(cl.bsp, "surface volumes pick");
    if (!topo) {
        if (why) *why = L_("no topology", "нет топологии");
        return false;
    }
    float dist = tr.fraction * Q2SV_PICK_RANGE_WU;
    if (!Q2PX_SurfaceTopology_ResolveRayHit(topo, start, dir, Q2SV_PICK_RANGE_WU,
                                            tr.plane.normal, dist, hit)) {
        if (why) *why = L_("not a markable surface", "не размечаемая поверхность");
        return false;
    }
    return true;
}

static void sv_anchor_(const q2px_topo_rayhit_t *hit, float *u, float *v)
{
    const q2px_surface_topology_t *topo = Q2PX_SurfaceTopology_Get();
    vec3_t origin, T, B, rel;

    *u = *v = 0.0f;
    if (!topo)
        return;
    Q2PX_SurfaceTopology_FaceBasis(topo, hit->topo_face, origin, T, B);
    VectorSubtract(hit->point, origin, rel);
    *u = DotProduct(rel, T);
    *v = DotProduct(rel, B);
}

/* Nearest stored point of the selected region to a world position. */
static int sv_nearest_point_(int region, const vec3_t world, float max_dist)
{
    const q2px_surface_topology_t *topo = Q2PX_SurfaceTopology_Get();
    int best = -1;
    float best_d = max_dist * max_dist;

    if (!topo || !cl.bsp || region < 0 || region >= s_sv.doc.num_regions)
        return -1;
    /* ONE reverse map per call, not a linear face scan per stored point: with a
     * 15k-face map and a 4k-point region the naive form is 61M comparisons for
     * a single erase click. */
    int *bsp_to_topo = Z_Malloc(sizeof(int) * (size_t)cl.bsp->numfaces);
    if (!bsp_to_topo)
        return -1;
    for (int i = 0; i < cl.bsp->numfaces; i++)
        bsp_to_topo[i] = -1;
    for (int i = 0; i < topo->num_faces; i++) {
        int b = topo->faces[i].bsp_face_index;
        if (b >= 0 && b < cl.bsp->numfaces)
            bsp_to_topo[b] = i;
    }
    const q2sv_region_t *r = &s_sv.doc.regions[region];
    for (int k = 0; k < r->num_points; k++) {
        const q2sv_point_t *pt = &s_sv.doc.points[r->first_point + k];
        vec3_t origin, T, B, p, d;
        int tf = (pt->bsp_face >= 0 && pt->bsp_face < cl.bsp->numfaces)
               ? bsp_to_topo[pt->bsp_face] : -1;
        if (tf < 0)
            continue;
        Q2PX_SurfaceTopology_FaceBasis(topo, tf, origin, T, B);
        VectorMA(origin, pt->u, T, p);
        VectorMA(p, pt->v, B, p);
        VectorSubtract(p, world, d);
        float dd = DotProduct(d, d);
        if (dd < best_d) {
            best_d = dd;
            best = k;
        }
    }
    Z_Free(bsp_to_topo);
    return best;
}

/* ================================================================== */
/* Document lifecycle                                                 */
/* ================================================================== */

/* The WORKING-COPY autosave: the same persistence principle as every other
 * AVFX parameter (PO, 2026-08-13).  Tweak the steam, quit, come back to the
 * same map in the same mod — the tweaks are there.  Saved through the same
 * transactional binary writer as every generation; gated on the agent
 * config-write barrier so a harness can never leave a test document on the
 * player's path (the exact accident that once cost a q2dm4 drawing). */
static void sv_report_(const char *what, const char *why);

/* Fixture-only bypass of the agent write barrier: the persistence round trip
 * must be provable on the real binary, and the fixture identity ("fixture/
 * fixture") plus its own cleanup keep it off every real map's path. */
static bool s_fx_local_write;

static r_avfx_sv_generation_status_t sv_current_render_status_(void)
{
    /* Disabled/empty documents have no renderer transaction to wait for, and
     * fixture writes live under an isolated identity with their own cleanup. */
    if (s_fx_local_write || !s_sv.render_validation_required)
        return R_AVFX_SV_GENERATION_RESIDENT;
    if (!s_sv.res_valid
        || s_sv.res_struct_rev != s_sv.doc.struct_revision
        || s_sv.res_revision != s_sv.doc.revision)
        return R_AVFX_SV_GENERATION_PENDING;
    /* Empty, all-disabled and all-stale-source documents intentionally publish
     * requested=false.  Once the client has resolved that exact state there is
     * no GPU bundle to acknowledge, so persisting the empty result is valid. */
    if (s_sv.res_num_regions <= 0)
        return R_AVFX_SV_GENERATION_RESIDENT;
    return R_AvfxSurfaceVolumes_GenerationStatus(
        s_sv.res_generation, s_sv.res_identity_key,
        s_sv.res_params_generation);
}

static bool sv_save_local_(void)
{
    unsigned char sha[32];
    const char *why = NULL;
    char rel[Q2SV_PATH_MAX];

    if (!s_sv.initialized || !s_sv.doc_loaded || !s_sv.id.valid)
        return false;
    if (!s_sv.doc.dirty)
        return true;
    /* When this feature is actively drawable, persistence is the second half
     * of the renderer transaction: disk may advance only after the exact
     * structural generation AND scalar-params texture became resident.  A GL
     * allocation/upload failure therefore keeps both the old visible effects
     * and the old working copy; the dirty edit can be changed or retried but
     * can never silently become the next-launch document.  Disabled effects
     * remain authorable, and the fixture has its isolated explicit bypass. */
    if (sv_current_render_status_() != R_AVFX_SV_GENERATION_RESIDENT)
        return false;
    if (!s_fx_local_write && Cvar_VariableInteger("q2prox_config_readonly"))
        return false;                    /* agent barrier: no writes, period */
    if (s_sv.doc.num_regions <= 0) {
        /* An emptied map must PERSIST as empty, not resurrect old steam. */
        sv_sidecar_path_(Q2SV_OWNER_LOCAL, 0, NULL, &s_sv.id, 1,
                         rel, sizeof(rel));
        FS_RemoveFileEx(rel, FS_TYPE_REAL | FS_PATH_GAME);
        s_sv.doc.dirty = false;
        s_sv.render_validation_required = false;
        sv_ds_note_local_emptied_(&s_sv.id);
        return true;
    }
    if (sv_write_sidecar_(&s_sv.doc, &s_sv.id, Q2SV_OWNER_LOCAL, 0, NULL, 1,
                          sha, &why)) {
        s_sv.doc.dirty = false;
        s_sv.render_validation_required = false;
        s_sv.saves_ok++;
        sv_ds_note_local_saved_(&s_sv.id, sha,
                                (uint32_t)s_sv.doc.num_regions,
                                (uint32_t)s_sv.doc.num_points);
        return true;
    } else {
        s_sv.saves_failed++;
        sv_report_("the local volume autosave failed", why);
        return false;
    }
}

/* ================================================================== */
/* Shape presets — «пресеты форм фигур» (PO, 2026-08-13)              */
/* ================================================================== */
/* A GLOBAL, cross-map, cross-mod library of region parameter sets: the 23
 * scalar fields plus direction and seed — the FORM of a figure, never its
 * painted points (marks are map geometry; the form is what travels).  This is
 * deliberately NOT part of the AVFX preset bundle.
 *
 * The display name is the player's exact UTF-8 text — Russian included — and
 * lives INSIDE the file; the FILENAME is a sanitized prefix plus a hash of
 * the exact name, so «Пар у котла» is a first-class name, not an empty
 * transliteration. */

#define Q2SV_SHAPE_DIR      Q2SV_DIR "shapes/"
#define Q2SV_SHAPE_EXT      ".q2svshape"
#define Q2SV_SHAPE_MAGIC    MakeRawLong('Q', '2', 'S', 'F')
#define Q2SV_SHAPE_VERSION  1
#define Q2SV_SHAPE_BYTES    (16 + Q2SV_MAX_NAME + Q2SV_FIELD_COUNT * 4)
#define Q2SV_SHAPE_LIST_MAX 128

typedef struct {
    char     name[Q2SV_MAX_NAME];    /* exact UTF-8 display name */
    uint8_t  direction;
    uint32_t seed;
    float    f[Q2SV_FIELD_COUNT];
} q2sv_shape_t;

/* A loaded shape is a repeatable STAMP, not an implicit mutation of the
 * current region.  Keeping the template in session memory means each click
 * creates a self-contained region in the map document; placed instances never
 * depend on the library file afterwards. */
static bool          s_shape_stamp_armed;
static q2sv_shape_t  s_shape_stamp;
static unsigned      s_shape_stamps_ok;
static unsigned      s_shape_stamps_failed;

static void sv_shape_filename_(const char *display, char *out, size_t size)
{
    unsigned char digest[32];
    char prefix[13];
    size_t o = 0;

    /* The prefix keeps the file browsable for ASCII names; the hash of the
     * EXACT UTF-8 bytes is the identity, so two Russian names can never
     * collide into one sanitized shell. */
    for (const unsigned char *c = (const unsigned char *)display;
         *c && o + 1 < sizeof(prefix); c++) {
        int ch = Q_tolower(*c);
        if ((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9')
            || ch == '_' || ch == '-')
            prefix[o++] = (char)ch;
    }
    prefix[o] = 0;
    Q2PROX_CfgSha256Raw(display, strlen(display), digest);
    if (Q_snprintf(out, size, Q2SV_SHAPE_DIR "%s%s%02x%02x%02x%02x" Q2SV_SHAPE_EXT,
                   prefix, o ? "_" : "",
                   digest[0], digest[1], digest[2], digest[3]) >= size)
        out[0] = 0;                     /* fail closed, never a truncated name */
}

static bool sv_shape_parse_(const unsigned char *data, size_t len,
                            q2sv_shape_t *out)
{
    memset(out, 0, sizeof(*out));
    if (len != Q2SV_SHAPE_BYTES)
        return false;
    if (rd_u32_(data) != Q2SV_SHAPE_MAGIC || rd_u32_(data + 4) != Q2SV_SHAPE_VERSION)
        return false;
    out->direction = (uint8_t)clampi_((int)rd_u32_(data + 8), 0, Q2SV_DIR_COUNT - 1);
    out->seed = rd_u32_(data + 12);
    if (!out->seed)
        out->seed = 0x9e3779b9u;
    memcpy(out->name, data + 16, Q2SV_MAX_NAME);
    out->name[Q2SV_MAX_NAME - 1] = 0;
    for (int i = 0; i < Q2SV_FIELD_COUNT; i++) {
        float v = rd_f32_(data + 16 + Q2SV_MAX_NAME + i * 4);
        if (!isfinite(v))
            return false;
        out->f[i] = clampf_(v, q2sv_field_table[i].lo, q2sv_field_table[i].hi);
    }
    return out->name[0] != 0;
}

static bool sv_shape_exists_(const char *display)
{
    char rel[Q2SV_PATH_MAX];
    sv_shape_filename_(display, rel, sizeof(rel));
    return rel[0] && FS_FileExistsEx(rel, FS_TYPE_REAL | FS_PATH_BASE);
}

/* Transactional save through the FS layer's base path: temp, byte read-back,
 * atomic replace.  Gated on the agent write barrier exactly like the local
 * autosave, with the same fixture bypass. */
static bool sv_shape_save_(const char *display, const q2sv_region_t *r,
                           const char **why)
{
    unsigned char bytes[Q2SV_SHAPE_BYTES];
    char rel[Q2SV_PATH_MAX], tmp[Q2SV_PATH_MAX + 8];
    qhandle_t f = 0;
    void *back = NULL;
    int got;

    *why = NULL;
    if (!display || !display[0]) {
        *why = "empty name";
        return false;
    }
    if (!s_fx_local_write && Cvar_VariableInteger("q2prox_config_readonly")) {
        *why = "config write barrier";
        return false;
    }

    memset(bytes, 0, sizeof(bytes));
    wr_u32_(bytes, Q2SV_SHAPE_MAGIC);
    wr_u32_(bytes + 4, Q2SV_SHAPE_VERSION);
    wr_u32_(bytes + 8, r->direction);
    wr_u32_(bytes + 12, r->seed ? r->seed : 0x9e3779b9u);
    Q_strlcpy((char *)(bytes + 16), display, Q2SV_MAX_NAME);
    for (int i = 0; i < Q2SV_FIELD_COUNT; i++)
        wr_f32_(bytes + 16 + Q2SV_MAX_NAME + i * 4, r->f[i]);

    sv_shape_filename_(display, rel, sizeof(rel));
    if (!rel[0]) {
        *why = "shape filename too long";
        return false;
    }
    Q_snprintf(tmp, sizeof(tmp), "%s.tmp", rel);

    if (FS_OpenFile(tmp, &f, FS_MODE_WRITE | FS_PATH_BASE) < 0 || !f) {
        *why = "temp create";
        return false;
    }
    got = FS_Write(bytes, sizeof(bytes), f);
    FS_CloseFile(f);
    if (got != (int)sizeof(bytes)) {
        FS_RemoveFileEx(tmp, FS_PATH_BASE);
        *why = "short write";
        return false;
    }
    /* Byte-identical read-back BEFORE the publish (Hard Rule #51). */
    got = FS_LoadFileEx(tmp, &back, FS_TYPE_REAL | FS_PATH_BASE, TAG_FILESYSTEM);
    bool identical = got == (int)sizeof(bytes) && back
                  && memcmp(back, bytes, sizeof(bytes)) == 0;
    if (back)
        FS_FreeFile(back);
    if (!identical) {
        FS_RemoveFileEx(tmp, FS_PATH_BASE);
        *why = "read-back mismatch";
        return false;
    }
    if (FS_ReplaceFileEx(tmp, rel, FS_PATH_BASE)) {
        FS_RemoveFileEx(tmp, FS_PATH_BASE);
        *why = "atomic replace";
        return false;
    }
    return true;
}

static bool sv_shape_load_by_rel_(const char *rel, q2sv_shape_t *out)
{
    void *raw = NULL;
    int len = FS_LoadFileEx(rel, &raw, FS_TYPE_REAL | FS_PATH_BASE,
                            TAG_FILESYSTEM);
    bool ok = len > 0 && raw && sv_shape_parse_(raw, (size_t)len, out);
    if (raw)
        FS_FreeFile(raw);
    return ok;
}

/* The saved-shape list, rebuilt on demand (opening the Load dialog). */
static struct {
    char rel[Q2SV_PATH_MAX];
    char name[Q2SV_MAX_NAME];
} s_shape_list[Q2SV_SHAPE_LIST_MAX];
static int s_shape_count;

static int sv_shape_cmp_(const void *a, const void *b)
{
    return Q_strcasecmp(((const char *)a) + Q2SV_PATH_MAX,
                        ((const char *)b) + Q2SV_PATH_MAX);
}

static void sv_shape_list_build_(void)
{
    int count = 0;
    void **files = FS_ListFiles(Q2SV_DIR "shapes", Q2SV_SHAPE_EXT,
                                FS_TYPE_REAL | FS_PATH_BASE | FS_SEARCH_SAVEPATH,
                                &count);
    s_shape_count = 0;
    for (int i = 0; i < count && s_shape_count < Q2SV_SHAPE_LIST_MAX; i++) {
        q2sv_shape_t shape;
        const char *rel = (const char *)files[i];
        if (!sv_shape_load_by_rel_(rel, &shape))
            continue;                    /* unreadable entries are skipped */
        Q_strlcpy(s_shape_list[s_shape_count].rel, rel,
                  sizeof(s_shape_list[s_shape_count].rel));
        Q_strlcpy(s_shape_list[s_shape_count].name, shape.name, Q2SV_MAX_NAME);
        s_shape_count++;
    }
    if (files)
        FS_FreeList(files);
    if (s_shape_count > 1)
        qsort(s_shape_list, s_shape_count, sizeof(s_shape_list[0]),
              sv_shape_cmp_);
}

/* The modal dialogs the PO ordered for shapes: Save asks for a NAME (typed,
 * mouse or keyboard only, Russian included), asks before OVERWRITING an
 * existing one, and has a cancel; Load lists the saved shapes.  While a modal
 * is up it owns every press — nothing behind it is clickable. */
enum {
    SV_MODAL_NONE = 0,
    SV_MODAL_SAVE_NAME,
    SV_MODAL_SAVE_PICK,     /* pick an EXISTING name into the save dialog */
    SV_MODAL_OVERWRITE,
    SV_MODAL_LOAD,
    SV_MODAL_CLEAR_MAP,     /* confirmed current-map clear with counts */
    SV_MODAL_CLEAR_ALL,     /* confirmed all-map dataset clear with counts */
};
static int  s_modal;
static char s_modal_name[Q2SV_MAX_NAME];
static int  s_modal_focus;      /* 0 = primary button, 1 = cancel */
static int  s_modal_sel;        /* load-list keyboard selection */
static int  s_modal_scroll;
static bool s_modal_scroll_drag;
static int  s_modal_scroll_drag_dy;
static int  s_modal_scroll_track_y, s_modal_scroll_track_h;
static int  s_modal_scroll_thumb_y, s_modal_scroll_thumb_h;

/* Atomic copy-on-place seam.  All capacity checks happen before undo or any
 * mutation.  One click then appends one independent region and one source
 * anchor, so portal/PVS ownership and the renderer's budget are not shared by
 * unrelated placements. */
static bool sv_shape_stamp_point_(const q2sv_point_t *pt)
{
    q2sv_region_t *r;
    uint32_t ubits, vbits, seed;
    int region = s_sv.doc.num_regions;

    if (!s_shape_stamp_armed || !pt)
        return false;
    /* EVERY check precedes the undo push and any mutation: a refused click
     * spends nothing.  A face outside the current BSP would poison the saved
     * document — the parser would rightly reject it on the next load. */
    if (pt->bsp_face < 0 || (cl.bsp && pt->bsp_face >= cl.bsp->numfaces)) {
        s_shape_stamps_failed++;
        sv_refuse_("Surface Volumes: that is not a valid surface.",
                   "Объёмный пар и дым: это не подходящая поверхность.");
        return false;
    }
    if (region >= Q2SV_MAX_REGIONS
        || s_sv.doc.num_points >= Q2SV_MAX_FILE_POINTS
        || !sv_independent_capacity_allows_(&s_sv.doc, 1)
        || !sv_reserve_regions_(&s_sv.doc, region + 1)
        || !sv_reserve_points_(&s_sv.doc, s_sv.doc.num_points + 1)) {
        s_shape_stamps_failed++;
        sv_refuse_("Surface Volumes: no room for another placed shape.",
                   "Объёмный пар и дым: больше форм разместить нельзя.");
        return false;
    }

    if (!sv_undo_push_()) {
        s_shape_stamps_failed++;
        sv_refuse_("Surface Volumes: not enough memory to place the shape; nothing changed.",
                   "Объёмный пар и дым: недостаточно памяти для формы; ничего не изменено.");
        return false;
    }
    r = &s_sv.doc.regions[region];
    sv_region_defaults_(r, region);
    r->enabled = true;
    r->direction = s_shape_stamp.direction;
    memcpy(r->f, s_shape_stamp.f, sizeof(r->f));
    Q_strlcpy(r->name, s_shape_stamp.name, sizeof(r->name));
    r->first_point = s_sv.doc.num_points;
    r->num_points = 1;
    memcpy(&ubits, &pt->u, sizeof(ubits));
    memcpy(&vbits, &pt->v, sizeof(vbits));
    seed = mix32_(s_shape_stamp.seed, (uint32_t)pt->bsp_face);
    seed = mix32_(seed, ubits);
    seed = mix32_(seed, vbits);
    seed = mix32_(seed, (uint32_t)region + 1u);
    r->seed = seed ? seed : 0x9e3779b9u;
    sv_clamp_region_(r);

    s_sv.doc.points[s_sv.doc.num_points] = *pt;
    s_sv.doc.num_points++;
    s_sv.doc.num_regions++;
    s_sv.selected = region;
    s_shape_stamps_ok++;
    sv_doc_touch_struct_();
    return true;
}

static bool sv_shape_stamp_at_(int wx, int wy)
{
    q2px_topo_rayhit_t hit;
    q2sv_point_t pt;
    const char *why = NULL;

    if (!sv_pick_(wx, wy, &hit, &why)) {
        s_shape_stamps_failed++;
        if (why)
            SCR_CenterPrint(why, false);
        else
            sv_refuse_("Surface Volumes: no surface under the cursor.",
                       "Объёмный пар и дым: под курсором нет поверхности.");
        return false;
    }
    pt.bsp_face = hit.bsp_face;
    sv_anchor_(&hit, &pt.u, &pt.v);
    return sv_shape_stamp_point_(&pt);
}

/* Latched failure: ONE error per exact identity, zero per-frame retry.  It is
 * released only by an identity change, an explicit editor/save/load action or a
 * renderer restart — never by "try again next frame". */
static uint32_t s_load_failed_key;
static bool     s_load_failed;
static unsigned s_retries_blocked;

static uint32_t sv_identity_key_(const q2sv_identity_t *id, uint32_t generation)
{
    uint32_t k = mix32_(0x1b873593u, id->checksum);
    for (const char *p = id->mod; *p; p++) k = mix32_(k, (unsigned char)*p);
    for (const char *p = id->map; *p; p++) k = mix32_(k, (unsigned char)*p);
    return mix32_(k, generation);
}

static void sv_doc_clear_(void)
{
    s_fx_sky_active_slot = -1;
    sv_doc_free_(&s_sv.doc);
    sv_undo_clear_();
    sv_free_resolved_();
    s_sv.doc_loaded = false;
    s_sv.doc_generation = 0;
    memset(s_sv.doc_sha256, 0, sizeof(s_sv.doc_sha256));
    s_sv.selected = -1;
    s_sv.field_scroll = 0;
    s_sv.rename_active = false;
    s_shape_stamp_armed = false;
    s_sv.render_validation_required = false;
    sv_resolve_failure_clear_();
}

static void sv_report_(const char *what, const char *why)
{
    Com_SubsystemPrintf(PRINT_ERROR, PRINT_SUBSYSTEM_AVFX_SURFACE_VOLUMES, "%s (%s)\n", what, why ? why : "no reason");
    s_sv.last_error = why;
}

/* Publish a document that has already passed parse/hash/capacity validation.
 * This is deliberately infallible: the preset transaction can make its
 * dataset/reference owner visible and call this immediately afterwards with
 * no error edge between the two publications. */
static void sv_doc_publish_validated_(q2sv_doc_t *candidate,
                                      uint32_t generation,
                                      const unsigned char sha256[32])
{
    /* Revert/preset/load is a real document replacement and therefore owns the
     * renderer publication immediately. */
    s_fx_sky_active_slot = -1;
    /* Revision numbers are clocks, not serialized identities.  Force a real
     * structural generation even when two files both carry revision 1. */
    uint32_t next_rev = s_sv.doc.revision;
    uint32_t next_struct = s_sv.doc.struct_revision;
    if (next_rev < s_sv.res_revision)
        next_rev = s_sv.res_revision;
    if (next_struct < s_sv.res_struct_rev)
        next_struct = s_sv.res_struct_rev;
    candidate->revision = next_rev + 1;
    candidate->struct_revision = next_struct + 1;

    sv_doc_free_(&s_sv.doc);
    sv_undo_clear_();
    s_sv.doc = *candidate;
    memset(candidate, 0, sizeof(*candidate));
    /* Parsed sidecar/preset content is already a trusted committed source.
     * Only subsequent authored touches require renderer acknowledgement. */
    s_sv.render_validation_required = false;
    s_sv.doc_loaded = true;
    s_sv.doc_generation = generation;
    if (sha256)
        memcpy(s_sv.doc_sha256, sha256, sizeof(s_sv.doc_sha256));
    else
        memset(s_sv.doc_sha256, 0, sizeof(s_sv.doc_sha256));
    s_sv.selected = s_sv.doc.num_regions ? 0 : -1;
    s_sv.field_scroll = 0;
    s_sv.rename_active = false;
    s_shape_stamp_armed = false;
    sv_resolve_failure_clear_();
}

/* Adopt a fully parsed document in one client-side commit.  Validation and
 * independent-capacity checks happen while the current document, undo state
 * and resident renderer generation are still untouched. */
static bool sv_doc_adopt_loaded_(q2sv_doc_t *candidate, uint32_t generation,
                                 const unsigned char sha256[32])
{
    if (!candidate)
        return false;
    if (!sv_independent_capacity_allows_(candidate, 0)) {
        sv_report_("the volume document was rejected",
                   "independent-shape capacity exceeded");
        sv_refuse_("Surface Volumes: the loaded data exceeds independent-shape capacity; the current effects remain active.",
                   "Объёмный пар и дым: загружаемые данные превышают ёмкость независимых форм; текущие эффекты сохранены.");
        return false;
    }

    sv_doc_publish_validated_(candidate, generation, sha256);
    return true;
}

static bool sv_doc_adopt_empty_(void)
{
    q2sv_doc_t empty;
    memset(&empty, 0, sizeof(empty));
    return sv_doc_adopt_loaded_(&empty, 0, NULL);
}

/* Load the document for the CURRENT identity.  The WORKING COPY — what the
 * player last tweaked on this map — wins over the preset bundle, exactly like
 * a tweaked cvar wins over its preset value until a preset is loaded again.
 * `prefer_local` is false only inside an explicit preset load, where the
 * preset must overwrite the tweaks the way it overwrites every other AVFX
 * parameter. */
static void sv_doc_load_from_(bool prefer_local)
{
    const q2sv_ref_t *ref;
    char rel[Q2SV_PATH_MAX];
    unsigned char *raw;
    size_t len = 0;
    q2sv_doc_t parsed;
    const char *why = NULL;

    if (!s_sv.id.valid) {
        sv_doc_clear_();
        return;
    }

    if (prefer_local) {
        /* Ordinary map entry resolves through the ACTIVE DATASET manifest,
         * never "any parseable local file wins" (ADR 2026-08-13): a stale
         * unscoped working copy from a previous preset may not resurrect.
         * A map the manifest does not list is EXPLICIT EMPTY state. */
        sv_ds_ensure_();
        const q2sv_ds_entry_t *e = s_ds.corrupt ? NULL
                                                : sv_ds_find_(&s_sv.id);
        if (e && e->has_local) {
            sv_sidecar_path_(Q2SV_OWNER_LOCAL, 0, NULL, &s_sv.id, 1,
                             rel, sizeof(rel));
            raw = sv_read_file_(rel, Q2SV_OWNER_LOCAL, &len);
            if (raw) {
                if (sv_parse_(raw, len, &s_sv.id, 0, NULL, &parsed, &why)) {
                    free(raw);
                    if (sv_doc_adopt_loaded_(&parsed, 0, NULL))
                        s_load_failed = false;
                    else
                        sv_doc_free_(&parsed);
                    return;
                }
                free(raw);
                s_sv.parse_failures++;
                sv_report_("the local volume file was rejected", why);
                /* fall through to the entry's source / an empty document */
            }
        }
        if (e && e->src_generation) {
            /* Materialize the dataset's source generation for this map. */
            char srel[Q2SV_PATH_MAX];
            sv_sidecar_path_(s_ds.owner, s_ds.slot,
                             s_ds.shipped[0] ? s_ds.shipped : NULL,
                             &s_sv.id, e->src_generation, srel, sizeof(srel));
            raw = sv_read_file_(srel, s_ds.owner, &len);
            if (raw && sv_parse_(raw, len, &s_sv.id, e->src_generation,
                                 e->src_sha256, &parsed, &why)) {
                free(raw);
                if (!sv_doc_adopt_loaded_(&parsed, e->src_generation,
                                          e->src_sha256)) {
                    sv_doc_free_(&parsed);
                    return;
                }
                s_load_failed = false;
                /* Persist as the working copy so later visits are local. */
                s_sv.doc.dirty = true;
                sv_save_local_();
                return;
            }
            if (raw)
                free(raw);
            s_sv.parse_failures++;
            sv_report_("the dataset source for this map was rejected",
                       why ? why : srel);
            if (!s_sv.doc_loaded)
                sv_doc_adopt_empty_();   /* inert but explicit on first load */
            return;
        }
        /* No entry, an authored-empty entry, or a rejected local file with no
         * source: this map is EMPTY in the active dataset. */
        sv_doc_adopt_empty_();
        return;
    }

    ref = sv_ref_find_(&s_sv.id);
    if (!ref) {
        /* No reference for this map is a VALID empty document, not a failure. */
        sv_doc_adopt_empty_();
        return;
    }

    uint32_t key = sv_identity_key_(&s_sv.id, ref->generation);
    if (s_load_failed && s_load_failed_key == key) {
        s_retries_blocked++;
        return;                     /* latched: no file, no parse, no report */
    }

    sv_sidecar_path_(s_sv.owner, s_sv.owner_slot, s_sv.owner_shipped,
                     &s_sv.id, ref->generation, rel, sizeof(rel));
    raw = sv_read_file_(rel, s_sv.owner, &len);
    if (!raw) {
        s_load_failed = true;
        s_load_failed_key = key;
        s_sv.parse_failures++;
        sv_report_("the referenced generation is missing", rel);
        if (!s_sv.doc_loaded)
            sv_doc_adopt_empty_();  /* inert, but the rest of AVFX keeps working */
        return;
    }
    if (!sv_parse_(raw, len, &s_sv.id, ref->generation, ref->sha256,
                   &parsed, &why)) {
        free(raw);
        s_load_failed = true;
        s_load_failed_key = key;
        s_sv.parse_failures++;
        sv_report_("the referenced generation was rejected", why);
        if (!s_sv.doc_loaded)
            sv_doc_adopt_empty_();
        return;
    }
    free(raw);

    /* Atomic publish of the parsed document — a partial or over-capacity state
     * is never observable because the temporary was fully validated first. */
    if (sv_doc_adopt_loaded_(&parsed, ref->generation, ref->sha256))
        s_load_failed = false;
    else
        sv_doc_free_(&parsed);
}

static void sv_doc_load_(void)
{
    sv_doc_load_from_(true);
}

/* ================================================================== */
/* Complete-dataset clearing (TZ 2026-08-13)                          */
/* ================================================================== */
/* `Очистить пар/дым на всех картах` replaces the COMPLETE active Surface
 * Volumes Dataset with an explicit empty dataset, as ONE old-or-new
 * filesystem transaction:
 *
 *     1. purge the previous rollback snapshot (ONE bounded snapshot);
 *     2. write a PENDING journal naming every planned move;
 *     3. copy the descriptor aside;
 *     4. MOVE every materialized working file into the snapshot;
 *     5. commit the new empty descriptor (epoch+1);
 *     6. finalize the journal into the undo manifest.
 *
 * A crash before 5 rolls the moves back on the next start (the journal names
 * them); a crash after 5 completes the clear (the descriptor seq proves the
 * commit happened).  `Отменить очистку всех карт` reverses everything and is
 * offered until the next dataset-mutating operation (`seq` comparison).  The
 * shape library, other preset slots and Drawing data are never touched: only
 * files this manifest names are moved, and only the descriptor is written. */

#define Q2SV_CLEAR_DIR      Q2SV_DIR "clear_undo/"
#define Q2SV_CLEAR_JOURNAL  Q2SV_CLEAR_DIR "journal.txt"
#define Q2SV_CLEAR_DESCBAK  Q2SV_CLEAR_DIR "descriptor.before"

static void sv_ds_entry_identity_(const q2sv_ds_entry_t *e, q2sv_identity_t *id);
static bool sv_ds_entry_load_doc_(const q2sv_ds_entry_t *e, q2sv_doc_t *out,
                                  const char **why);

/* TEST ONLY: which clear-transaction stage fails next (0 = none).
 * 1 journal write, 2 descriptor backup, 3 first file move,
 * 4 descriptor commit, 5 journal finalize. */
static int s_sv_clear_fail_stage;

static bool sv_clear_inject_(int stage)
{
    if (s_sv_clear_fail_stage != stage)
        return false;
    s_sv_clear_fail_stage = 0;
    return true;
}

/* OS root that CONTAINS the active game directory (its parent). */
static void sv_fs_root_ospath_(char *out, size_t size)
{
    Q_strlcpy(out, fs_gamedir, size);
    char *slash = strrchr(out, '/');
    if (!slash)
        slash = strrchr(out, '\\');
    if (slash)
        *slash = 0;
}

/* OS path of a file under baseq2 (where FS_PATH_BASE writes land). */
static void sv_base_ospath_(const char *rel, char *out, size_t size)
{
    char root[MAX_OSPATH];
    sv_fs_root_ospath_(root, sizeof(root));
    if (Q_snprintf(out, size, "%s/" BASEGAME "/%s", root, rel) >= size)
        out[0] = 0;
}

/* OS path of a LOCAL working file for ANY mod: "<root>/<mod>/<rel>".  Needed
 * because the clear covers every referenced mod while FS_PATH_GAME only
 * reaches the active one. */
static void sv_local_ospath_(const q2sv_ds_entry_t *e, char *out, size_t size)
{
    q2sv_identity_t id;
    char rel[Q2SV_PATH_MAX];

    sv_ds_entry_identity_(e, &id);
    sv_sidecar_path_(Q2SV_OWNER_LOCAL, 0, NULL, &id, 1, rel, sizeof(rel));
    if (!rel[0]) {
        out[0] = 0;
        return;
    }
    /* An entry of the ACTIVE identity's mod lives under the active game
     * directory — always true, including a fixture identity whose synthetic
     * mod differs from the directory name.  A foreign-mod entry was written
     * while ITS mod was active, so the production invariant (gamedir name ==
     * identity mod) locates it under "<root>/<mod>/". */
    if (s_sv.id.valid && !strcmp(e->mod, s_sv.id.mod)) {
        if (Q_snprintf(out, size, "%s/%s", fs_gamedir, rel) >= size)
            out[0] = 0;
        return;
    }
    {
        char root[MAX_OSPATH];
        sv_fs_root_ospath_(root, sizeof(root));
        if (Q_snprintf(out, size, "%s/%s/%s", root, e->mod, rel) >= size)
            out[0] = 0;
    }
}

/* OS path inside the rollback snapshot (always under baseq2). */
static void sv_clear_bak_ospath_(const q2sv_ds_entry_t *e, char *out,
                                 size_t size)
{
    char base[MAX_OSPATH];
    sv_base_ospath_(Q2SV_CLEAR_DIR, base, sizeof(base));
    if (!base[0]
        || Q_snprintf(out, size, "%s%s__%s-%08x" Q2SV_EXT, base, e->mod,
                      e->map, e->checksum) >= size)
        out[0] = 0;
}

/* Fill missing per-entry counts by reading the entry's document once.  Used
 * by the confirmation dialog and the clear report; never per frame. */
static void sv_ds_fill_counts_(void)
{
    for (int i = 0; i < s_ds.num_entries; i++) {
        q2sv_ds_entry_t *e = &s_ds.entries[i];
        if (e->regions || e->points)
            continue;
        if (!e->has_local && !e->src_generation)
            continue;
        q2sv_doc_t doc;
        const char *why = NULL;
        if (sv_ds_entry_load_doc_(e, &doc, &why)) {
            e->regions = (uint32_t)doc.num_regions;
            e->points = (uint32_t)doc.num_points;
            sv_doc_free_(&doc);
        }
    }
}

static void sv_ds_totals_(int *maps, uint32_t *regions, uint32_t *points)
{
    int m = 0;
    uint32_t r = 0, p = 0;
    for (int i = 0; i < s_ds.num_entries; i++) {
        const q2sv_ds_entry_t *e = &s_ds.entries[i];
        if (!e->has_local && !e->src_generation)
            continue;                    /* authored-empty adds nothing */
        m++;
        r += e->regions;
        p += e->points;
    }
    *maps = m;
    *regions = r;
    *points = p;
}

/* Rollback-snapshot state.  `undo_seq` is the descriptor seq the undo would
 * restore ON TOP OF: the offer is valid only while nothing else mutated the
 * dataset. */
static bool     s_clear_undo_valid;
static uint32_t s_clear_undo_seq;
static int      s_clear_undo_files;
/* In-memory twin of descriptor.before, used while the fixture guard keeps the
 * descriptor off the disk. */
static q2sv_dataset_t s_clear_before_mem;

static bool sv_clear_write_journal_(const char *state, uint32_t seq, int count,
                                    const q2sv_dataset_t *from)
{
    const size_t cap = 32 * 1024;
    char *buf = Z_Malloc(cap);
    size_t used = 0;
    qhandle_t f = 0;
    bool ok = false;

    used += Q_snprintf(buf + used, cap - used, "Q2SVCLR 1 %s %u %d\n",
                       state, seq, count);
    for (int i = 0; from && i < from->num_entries && used < cap; i++) {
        const q2sv_ds_entry_t *e = &from->entries[i];
        if (!e->has_local)
            continue;
        used += Q_snprintf(buf + used, cap - used, "F %s %s %08x\n",
                           e->mod, e->map, e->checksum);
    }
    used += Q_snprintf(buf + used, cap - used, "END\n");
    if (used >= cap || sv_clear_inject_(1))
        goto out;
    if (FS_OpenFile(Q2SV_CLEAR_JOURNAL, &f, FS_MODE_WRITE | FS_PATH_BASE) < 0
        || !f)
        goto out;
    ok = FS_Write(buf, used, f) == (int)used;
    ok = (FS_CloseFile(f) == Q_ERR_SUCCESS) && ok;
    if (!ok)
        FS_RemoveFileEx(Q2SV_CLEAR_JOURNAL, FS_PATH_BASE);
out:
    Z_Free(buf);
    return ok;
}

/* Purge the previous bounded snapshot: the journal, the descriptor copy and
 * every moved file it names.  Only paths this code created are deleted. */
static void sv_clear_purge_snapshot_(void)
{
    void *raw = NULL;
    int len = FS_LoadFileEx(Q2SV_CLEAR_JOURNAL, &raw,
                            FS_TYPE_REAL | FS_PATH_BASE, TAG_FILESYSTEM);
    if (len > 0 && raw) {
        const char *p = (const char *)raw;
        while ((p = strchr(p, '\n')) != NULL) {
            p++;
            if (strncmp(p, "F ", 2))
                continue;
            char mod[32], map[32];
            unsigned csum;
            if (sscanf(p, "F %31s %31s %8x", mod, map, &csum) == 3) {
                q2sv_ds_entry_t e;
                memset(&e, 0, sizeof(e));
                Q_strlcpy(e.mod, mod, sizeof(e.mod));
                Q_strlcpy(e.map, map, sizeof(e.map));
                e.checksum = csum;
                char bak[MAX_OSPATH];
                sv_clear_bak_ospath_(&e, bak, sizeof(bak));
                if (bak[0])
                    remove(bak);
            }
        }
    }
    if (raw)
        FS_FreeFile(raw);
    FS_RemoveFileEx(Q2SV_CLEAR_JOURNAL, FS_PATH_BASE);
    FS_RemoveFileEx(Q2SV_CLEAR_DESCBAK, FS_PATH_BASE);
    s_clear_undo_valid = false;
    s_clear_undo_files = 0;
}

/* The all-map clear itself.  Returns false with a reason and the OLD dataset
 * fully intact on any failure. */
/* After ANY clear the editor is not left bare: one fresh empty area is
 * created immediately, carrying the parameters of the area the player had
 * selected last, so painting can continue without re-tuning (PO order,
 * 2026-08-14).  It has no points, so it renders nothing until painted. */
static void sv_clear_seed_region_(const q2sv_region_t *tmpl)
{
    if (s_sv.doc.num_regions != 0
        || !sv_reserve_regions_(&s_sv.doc, 1))
        return;
    q2sv_region_t *r = &s_sv.doc.regions[0];
    sv_region_defaults_(r, 0);
    if (tmpl) {
        memcpy(r->f, tmpl->f, sizeof(r->f));
        r->direction = tmpl->direction;
        r->seed = tmpl->seed;
    }
    r->first_point = 0;
    r->num_points = 0;
    s_sv.doc.num_regions = 1;
    s_sv.selected = 0;
}

static bool sv_clear_all_maps_(const char **why)
{
    const char *reason = NULL;
    if (!why)
        why = &reason;
    *why = NULL;

    if (!s_fx_local_write && Cvar_VariableInteger("q2prox_config_readonly")) {
        *why = "config write barrier";
        return false;
    }
    sv_ds_ensure_();
    if (s_ds.corrupt) {
        *why = "the dataset descriptor is unreadable";
        return false;
    }
    if (s_ds.overflow) {
        *why = "the working dataset exceeds the declared capacity";
        return false;
    }
    /* Keep the last-used settings before anything moves, so the post-clear
     * editor can offer a ready Area 1. */
    static q2sv_region_t clr_tmpl;
    bool have_tmpl = false;
    if (s_sv.doc_loaded && s_sv.doc.num_regions > 0) {
        int src = (s_sv.selected >= 0 && s_sv.selected < s_sv.doc.num_regions)
                ? s_sv.selected : 0;
        clr_tmpl = s_sv.doc.regions[src];
        have_tmpl = true;
    }

    /* Flush the live document first so the manifest is exact. */
    if (!sv_save_local_() && s_sv.doc.dirty) {
        *why = "the current map has not committed to the renderer yet";
        return false;
    }
    sv_ds_fill_counts_();

    /* The pre-clear dataset drives the moves, the rollback and the undo
     * manifest; `s_ds` itself becomes the empty dataset at commit. */
    static q2sv_dataset_t before;
    before = s_ds;

    int moved = 0;
    int planned = 0;
    for (int i = 0; i < before.num_entries; i++)
        if (before.entries[i].has_local)
            planned++;

    /* 1-2: fresh snapshot space, PENDING journal, descriptor copy.  Under the
     * fixture guard the descriptor lives in memory only, so the undo keeps an
     * in-memory snapshot instead of a file copy. */
    sv_clear_purge_snapshot_();
    if (!sv_clear_write_journal_("PENDING", before.seq, planned, &before)) {
        *why = "the clear journal could not be written";
        return false;
    }
    {
        void *desc = NULL;
        int dlen = 0;
        bool copied = false;
        if (!s_fx_ds_guard)
            dlen = FS_LoadFileEx(Q2SV_DS_PATH, &desc,
                                 FS_TYPE_REAL | FS_PATH_BASE, TAG_FILESYSTEM);
        if (sv_clear_inject_(2)) {
            if (desc)
                FS_FreeFile(desc);
            FS_RemoveFileEx(Q2SV_CLEAR_JOURNAL, FS_PATH_BASE);
            *why = "the descriptor could not be copied aside";
            return false;
        }
        if (dlen > 0 && desc) {
            qhandle_t f = 0;
            if (FS_OpenFile(Q2SV_CLEAR_DESCBAK, &f,
                            FS_MODE_WRITE | FS_PATH_BASE) >= 0 && f) {
                copied = FS_Write(desc, dlen, f) == dlen;
                copied = (FS_CloseFile(f) == Q_ERR_SUCCESS) && copied;
            }
            FS_FreeFile(desc);
        } else {
            copied = true;               /* no descriptor file yet: fine */
        }
        if (!copied) {
            FS_RemoveFileEx(Q2SV_CLEAR_JOURNAL, FS_PATH_BASE);
            FS_RemoveFileEx(Q2SV_CLEAR_DESCBAK, FS_PATH_BASE);
            *why = "the descriptor could not be copied aside";
            return false;
        }
    }
    s_clear_before_mem = before;

    /* 4: move every materialized working file into the snapshot. */
    for (int i = 0; i < before.num_entries; i++) {
        const q2sv_ds_entry_t *e = &before.entries[i];
        if (!e->has_local)
            continue;
        char src[MAX_OSPATH], dst[MAX_OSPATH];
        sv_local_ospath_(e, src, sizeof(src));
        sv_clear_bak_ospath_(e, dst, sizeof(dst));
        bool fail = sv_clear_inject_(3) || !src[0] || !dst[0];
        int mret = fail ? -1 : FS_ReplaceFileOsPath(src, dst);
        /* A file the manifest names but the disk lost is NOT a failure of
         * the clear: the map is already empty on disk. */
        if (mret != Q_ERR_SUCCESS && !fail) {
            FILE *still = fopen(src, "rb");
            if (still) {
                fclose(still);
                fail = true;
            }
        }
        if (fail) {
            /* Roll back every completed move; the old dataset survives. */
            for (int j = 0; j < i; j++) {
                const q2sv_ds_entry_t *r = &before.entries[j];
                if (!r->has_local)
                    continue;
                char rsrc[MAX_OSPATH], rdst[MAX_OSPATH];
                sv_local_ospath_(r, rdst, sizeof(rdst));
                sv_clear_bak_ospath_(r, rsrc, sizeof(rsrc));
                if (rsrc[0] && rdst[0])
                    FS_ReplaceFileOsPath(rsrc, rdst);
            }
            FS_RemoveFileEx(Q2SV_CLEAR_JOURNAL, FS_PATH_BASE);
            FS_RemoveFileEx(Q2SV_CLEAR_DESCBAK, FS_PATH_BASE);
            *why = "a working file could not be moved; everything was rolled back";
            return false;
        }
        if (mret == Q_ERR_SUCCESS)
            moved++;
    }

    /* 5: the new EMPTY dataset.  Same owner (the authoring scope survives);
     * new epoch (the dataset was REPLACED); migration flags kept, or a
     * second migration would resurrect the cleared maps. */
    s_ds.num_entries = 0;
    s_ds.epoch++;
    s_ds.overflow = false;
    {
        bool committed = !sv_clear_inject_(4) && sv_ds_commit_();
        if (!committed) {
            s_ds = before;
            for (int j = 0; j < before.num_entries; j++) {
                const q2sv_ds_entry_t *r = &before.entries[j];
                if (!r->has_local)
                    continue;
                char rsrc[MAX_OSPATH], rdst[MAX_OSPATH];
                sv_local_ospath_(r, rdst, sizeof(rdst));
                sv_clear_bak_ospath_(r, rsrc, sizeof(rsrc));
                if (rsrc[0] && rdst[0])
                    FS_ReplaceFileOsPath(rsrc, rdst);
            }
            FS_RemoveFileEx(Q2SV_CLEAR_JOURNAL, FS_PATH_BASE);
            FS_RemoveFileEx(Q2SV_CLEAR_DESCBAK, FS_PATH_BASE);
            *why = "the empty dataset could not be committed; everything was rolled back";
            return false;
        }
    }

    /* 6: the journal becomes the undo manifest, keeping the PRE-CLEAR file
     * list so a later purge can find every snapshot file. */
    if (sv_clear_inject_(5)
        || !sv_clear_write_journal_("COMMITTED", s_ds.seq, moved, &before)) {
        /* The clear IS committed; only the undo offer is lost.  Purge the
         * snapshot so a half-written journal can never roll back later. */
        sv_clear_purge_snapshot_();
    } else {
        s_clear_undo_valid = true;
        s_clear_undo_seq = s_ds.seq;
        s_clear_undo_files = moved;
    }

    /* The live document becomes empty immediately, but the editor still
     * offers a ready Area 1 with the last-used settings.  It stays
     * memory-only (NOT dirty): persisting it would bump the dataset seq
     * and kill the one-shot undo before the player could press it. */
    sv_doc_clear_();
    s_sv.doc_loaded = true;
    s_sv.doc.revision = 1;
    if (have_tmpl)
        sv_clear_seed_region_(&clr_tmpl);
    sv_doc_touch_struct_();
    s_sv.doc.dirty = false;
    s_sv.render_validation_required = false;
    return true;
}

/* `Отменить очистку всех карт`: one-shot, valid until the next
 * dataset-mutating operation. */
static bool sv_clear_all_maps_undo_(const char **why)
{
    const char *reason = NULL;
    if (!why)
        why = &reason;
    *why = NULL;

    if (!s_fx_local_write && Cvar_VariableInteger("q2prox_config_readonly")) {
        *why = "config write barrier";
        return false;
    }
    if (!s_clear_undo_valid || s_ds.seq != s_clear_undo_seq) {
        *why = "the rollback snapshot is no longer valid";
        return false;
    }

    /* Restore the descriptor state first (its own transactional commit),
     * then move the files back; a failure between the two leaves every
     * moved-back file adoptable because the restored descriptor already
     * names it. */
    if (s_fx_ds_guard) {
        s_ds = s_clear_before_mem;
        sv_ds_commit_();
    } else {
        static q2sv_dataset_t parsed;
        void *desc = NULL;
        int dlen = FS_LoadFileEx(Q2SV_CLEAR_DESCBAK, &desc,
                                 FS_TYPE_REAL | FS_PATH_BASE, TAG_FILESYSTEM);
        if (dlen <= 0 || !desc) {
            if (desc)
                FS_FreeFile(desc);
            *why = "the descriptor snapshot is missing";
            return false;
        }
        bool good = sv_ds_parse_((const char *)desc, (size_t)dlen, &parsed);
        FS_FreeFile(desc);
        if (!good) {
            *why = "the descriptor snapshot is unreadable";
            return false;
        }
        s_ds = parsed;
        if (!sv_ds_commit_()) {          /* the undo itself is a mutation */
            *why = "the restored descriptor could not be committed";
            return false;
        }
    }

    /* Move every snapshot file back where its manifest entry says it lives. */
    for (int i = 0; i < s_ds.num_entries; i++) {
        q2sv_ds_entry_t *e = &s_ds.entries[i];
        if (!e->has_local)
            continue;
        char src[MAX_OSPATH], dst[MAX_OSPATH];
        sv_clear_bak_ospath_(e, src, sizeof(src));
        sv_local_ospath_(e, dst, sizeof(dst));
        if (src[0] && dst[0])
            FS_ReplaceFileOsPath(src, dst);
    }
    FS_RemoveFileEx(Q2SV_CLEAR_JOURNAL, FS_PATH_BASE);
    FS_RemoveFileEx(Q2SV_CLEAR_DESCBAK, FS_PATH_BASE);
    s_clear_undo_valid = false;

    /* Bring the restored current-map document back on screen. */
    if (s_sv.id.valid) {
        sv_doc_load_();
        sv_doc_touch_struct_();
    }
    return true;
}

/* `Очистить эту карту`: empty ONLY the current exact-map document.  One undo
 * entry restores it; the autosave path persists the emptiness (deleting the
 * local file and marking the manifest entry authored-empty). */
/* The confirmed current-map clear: one undo entry restores everything. */
static void sv_clear_current_map_apply_(void)
{
    static q2sv_region_t tmpl;
    bool have_tmpl = false;

    if (!s_sv.doc_loaded || !s_sv.id.valid) {
        SCR_CenterPrint(L_("No map document to clear.",
                           "Нет документа карты для очистки."), false);
        return;
    }
    if (s_sv.doc.num_regions <= 0) {
        SCR_CenterPrint(L_("This map is already empty.",
                           "На этой карте уже пусто."), false);
        return;
    }
    {
        int src = (s_sv.selected >= 0 && s_sv.selected < s_sv.doc.num_regions)
                ? s_sv.selected : 0;
        tmpl = s_sv.doc.regions[src];
        have_tmpl = true;
    }
    if (!sv_undo_push_()) {
        sv_refuse_("Surface Volumes: not enough memory to clear the map; nothing changed.",
                   "Объёмный пар и дым: недостаточно памяти для очистки; ничего не изменено.");
        return;
    }
    s_sv.doc.num_regions = 0;
    s_sv.doc.num_points = 0;
    s_sv.selected = -1;
    s_shape_stamp_armed = false;
    sv_clear_seed_region_(have_tmpl ? &tmpl : NULL);
    sv_doc_touch_struct_();
    SCR_CenterPrint(L_("Cleared. Area 1 keeps the last settings; "
                       "Undo restores everything.",
                       "Очищено. Область 1 хранит прежние настройки; "
                       "Отмена вернёт всё."), false);
}

/* Startup recovery: a PENDING journal is an interrupted clear.  If the
 * descriptor seq still matches the journal's pre-clear seq the commit never
 * happened — move everything back; otherwise the clear committed — finalize
 * it as the undo manifest. */
static void sv_clear_recover_(void)
{
    void *raw = NULL;
    int len = FS_LoadFileEx(Q2SV_CLEAR_JOURNAL, &raw,
                            FS_TYPE_REAL | FS_PATH_BASE, TAG_FILESYSTEM);
    if (len <= 0 || !raw) {
        if (raw)
            FS_FreeFile(raw);
        return;
    }
    char state[16];
    unsigned seq = 0;
    int count = 0;
    bool parsed = sscanf((const char *)raw, "Q2SVCLR 1 %15s %u %d",
                         state, &seq, &count) == 3;
    if (!parsed) {
        FS_FreeFile(raw);
        sv_clear_purge_snapshot_();
        return;
    }
    if (!strcmp(state, "COMMITTED")) {
        /* A committed clear whose undo offer survives the restart. */
        s_clear_undo_valid = s_ds.seq == seq;
        s_clear_undo_seq = seq;
        s_clear_undo_files = count;
        FS_FreeFile(raw);
        return;
    }
    /* PENDING: roll the moves back if the empty dataset never committed. */
    if (s_ds.seq == seq) {
        const char *p = (const char *)raw;
        while ((p = strchr(p, '\n')) != NULL) {
            p++;
            if (strncmp(p, "F ", 2))
                continue;
            char mod[32], map[32];
            unsigned csum;
            if (sscanf(p, "F %31s %31s %8x", mod, map, &csum) == 3) {
                q2sv_ds_entry_t e;
                memset(&e, 0, sizeof(e));
                Q_strlcpy(e.mod, mod, sizeof(e.mod));
                Q_strlcpy(e.map, map, sizeof(e.map));
                e.checksum = csum;
                char src[MAX_OSPATH], dst[MAX_OSPATH];
                sv_clear_bak_ospath_(&e, src, sizeof(src));
                sv_local_ospath_(&e, dst, sizeof(dst));
                if (src[0] && dst[0])
                    FS_ReplaceFileOsPath(src, dst);
            }
        }
        FS_FreeFile(raw);
        FS_RemoveFileEx(Q2SV_CLEAR_JOURNAL, FS_PATH_BASE);
        FS_RemoveFileEx(Q2SV_CLEAR_DESCBAK, FS_PATH_BASE);
        return;
    }
    /* The commit happened; the journal never flipped.  Treat it as the undo
     * manifest as-is: the F lines are what a later purge or undo needs. */
    FS_FreeFile(raw);
    s_clear_undo_valid = s_ds.seq == seq + 1;
    s_clear_undo_seq = s_ds.seq;
    s_clear_undo_files = count;
}

/* ================================================================== */
/* Preset bundle bridge                                               */
/* ================================================================== */

void CL_AvfxSurfaceVolumes_BeginPresetLoad(q2sv_owner_t owner, int slot,
                                           const char *shipped_id)
{
    sv_register_cvars_();
    sv_doc_free_(&s_preset_doc_candidate);
    memset(&s_preset_ds_candidate, 0, sizeof(s_preset_ds_candidate));
    s_preset_candidate_ready = false;
    s_preset_doc_generation = 0;
    memset(s_preset_doc_sha256, 0, sizeof(s_preset_doc_sha256));
    s_sv.preset_ctx_open = true;
    s_sv.preset_ctx_owner = owner;
    s_sv.preset_ctx_slot = slot;
    Q_strlcpy(s_sv.preset_ctx_shipped, shipped_id ? shipped_id : "",
              sizeof(s_sv.preset_ctx_shipped));
    s_sv.preset_ctx_manifest = false;
    s_sv.preset_ctx_manifest_count = 0;
    memset(s_sv.preset_ctx_manifest_sha, 0,
           sizeof(s_sv.preset_ctx_manifest_sha));
    s_sv.preset_ctx_invalid = false;
    s_sv.preset_ctx_num_refs = 0;
}

/* One `// q2sv-set 1 <count> <sha256hex>` family manifest line.  DATA, like
 * the references: parsed strictly, never executed, validated as a whole at
 * EndPresetLoad.  Count zero is a VALID explicit empty dataset. */
void CL_AvfxSurfaceVolumes_NoteDatasetManifest(const char *line)
{
    unsigned version = 0, count = 0;
    char hex[80];
    unsigned char sha[32];

    if (!s_sv.preset_ctx_open)
        return;
    if (s_sv.preset_ctx_manifest
        || sscanf(line, "// q2sv-set %u %u %79s", &version, &count, hex) != 3
        || version != 1 || count > Q2SV_MAX_REFS
        || strlen(hex) != 64 || !sv_unhex_(hex, 32, sha)) {
        s_sv.preset_ctx_invalid = true;
        return;
    }
    s_sv.preset_ctx_manifest = true;
    s_sv.preset_ctx_manifest_count = count;
    memcpy(s_sv.preset_ctx_manifest_sha, sha,
           sizeof(s_sv.preset_ctx_manifest_sha));
}

void CL_AvfxSurfaceVolumes_NotePresetReference(const char *line)
{
    q2sv_ref_t ref;

    if (!s_sv.preset_ctx_open) {
        /* One bounded error; a reference offered outside an explicit load
         * context is data from an unknown owner and is never trusted. */
        static bool reported;
        if (!reported) {
            reported = true;
            Com_SubsystemPrintf(PRINT_WARNING, PRINT_SUBSYSTEM_AVFX_SURFACE_VOLUMES, "ignoring a bundle reference "
                        "offered outside a preset load\n");
        }
        return;
    }
    if (!sv_ref_parse_(line, &ref)
        || s_sv.preset_ctx_num_refs >= Q2SV_MAX_REFS) {
        s_sv.preset_ctx_invalid = true;
        return;
    }
    s_sv.preset_ctx_refs[s_sv.preset_ctx_num_refs++] = ref;
}

/* Render every noted reference in cfg order and hash the exact text.  This is
 * the same definition the preset writer uses, so a truncated or edited ref
 * block can never validate against its own manifest line. */
static bool sv_refs_hash_(const q2sv_ref_t *refs, int num_refs,
                          unsigned char out_sha[32])
{
    size_t cap;
    char *buf;
    size_t used = 0;

    if (!refs || num_refs < 0 || num_refs > Q2SV_MAX_REFS)
        return false;
    if (s_sv_preset_fail_stage == 1) {
        s_sv_preset_fail_stage = 0;
        return false;
    }
    cap = (size_t)(num_refs > 0 ? num_refs : 1) * 192 + 1;
    buf = malloc(cap);
    if (!buf)
        return false;

    for (int i = 0; i < num_refs; i++) {
        char line[192];
        sv_ref_format_(&refs[i], line, sizeof(line));
        size_t n = strlen(line);
        if (used + n >= cap) {
            free(buf);
            return false;
        }
        memcpy(buf + used, line, n);
        used += n;
    }
    Q2PROX_CfgSha256Raw(buf, used, out_sha);
    free(buf);
    return true;
}

static void sv_preset_candidate_discard_(void)
{
    sv_doc_free_(&s_preset_doc_candidate);
    memset(&s_preset_ds_candidate, 0, sizeof(s_preset_ds_candidate));
    s_preset_candidate_ready = false;
    s_preset_doc_generation = 0;
    memset(s_preset_doc_sha256, 0, sizeof(s_preset_doc_sha256));
}

/* Read the old descriptor without publishing it.  Preset replacement does not
 * need legacy migration: it retains only the old migration ledger/sequence and
 * replaces the complete entry set.  A malformed existing descriptor is not
 * silently repaired by a preset load. */
static bool sv_preset_base_dataset_(q2sv_dataset_t *out, const char **why)
{
    unsigned char *raw = NULL;
    size_t len = 0;

    if (s_ds.corrupt) {
        *why = "the current dataset descriptor is corrupt";
        return false;
    }
    if (s_ds.loaded) {
        *out = s_ds;
        return true;
    }
    if (!FS_FileExistsEx(Q2SV_DS_PATH, FS_TYPE_REAL | FS_PATH_BASE)) {
        memset(out, 0, sizeof(*out));
        out->loaded = true;
        out->owner = Q2SV_OWNER_NONE;
        out->epoch = 1;
        return true;
    }
    raw = sv_read_file_cap_(Q2SV_DS_PATH, FS_PATH_BASE,
                            Q2SV_DS_MAX_BYTES, &len);
    if (!raw) {
        *why = "the current dataset descriptor is unreadable";
        return false;
    }
    if (!sv_ds_parse_((const char *)raw, len, out)) {
        free(raw);
        *why = "the current dataset descriptor is corrupt";
        return false;
    }
    free(raw);
    return true;
}

/* Validate the WHOLE incoming bundle while every live field remains untouched:
 * manifest, duplicate identities, source existence, payload hash, strict
 * document parse and per-shape capacity for every referenced map.  The current
 * map's parsed document is retained for the infallible EndPresetLoad publish. */
static bool sv_preset_prepare_candidate_(const char **why)
{
    q2sv_dataset_t base;

    *why = NULL;
    if (s_preset_candidate_ready)
        return true;
    sv_preset_candidate_discard_();

    if (s_sv.preset_ctx_invalid) {
        *why = "malformed or over-capacity preset metadata";
        return false;
    }
    if (s_sv.preset_ctx_manifest) {
        unsigned char sha[32];
        if ((uint32_t)s_sv.preset_ctx_num_refs
                != s_sv.preset_ctx_manifest_count
            || !sv_refs_hash_(s_sv.preset_ctx_refs,
                              s_sv.preset_ctx_num_refs, sha)
            || memcmp(sha, s_sv.preset_ctx_manifest_sha, 32) != 0) {
            *why = "the q2sv-set manifest does not match its references";
            return false;
        }
    }
    if (!sv_preset_base_dataset_(&base, why))
        return false;

    s_preset_ds_candidate = base;
    s_preset_ds_candidate.loaded = true;
    s_preset_ds_candidate.corrupt = false;
    s_preset_ds_candidate.overflow = false;
    s_preset_ds_candidate.owner = s_sv.preset_ctx_owner;
    s_preset_ds_candidate.slot = s_sv.preset_ctx_slot;
    Q_strlcpy(s_preset_ds_candidate.shipped, s_sv.preset_ctx_shipped,
              sizeof(s_preset_ds_candidate.shipped));
    s_preset_ds_candidate.epoch++;
    s_preset_ds_candidate.num_entries = 0;

    for (int i = 0; i < s_sv.preset_ctx_num_refs; i++) {
        const q2sv_ref_t *r = &s_sv.preset_ctx_refs[i];
        q2sv_identity_t id;
        q2sv_doc_t parsed;
        q2sv_ds_entry_t *e;
        unsigned char *raw;
        char rel[Q2SV_PATH_MAX];
        size_t len = 0;
        const char *parse_why = NULL;
        bool current;

        memset(&id, 0, sizeof(id));
        Q_strlcpy(id.mod, r->mod, sizeof(id.mod));
        Q_strlcpy(id.map, r->map, sizeof(id.map));
        id.checksum = r->checksum;
        id.valid = true;

        for (int j = 0; j < s_preset_ds_candidate.num_entries; j++) {
            const q2sv_ds_entry_t *old = &s_preset_ds_candidate.entries[j];
            if (old->checksum == id.checksum && !strcmp(old->mod, id.mod)
                && !strcmp(old->map, id.map)) {
                *why = "duplicate map identity in the preset dataset";
                goto fail;
            }
        }
        if (s_preset_ds_candidate.num_entries >= Q2SV_DS_MAX_ENTRIES) {
            *why = "the preset dataset exceeds the declared capacity";
            goto fail;
        }

        sv_sidecar_path_(s_sv.preset_ctx_owner, s_sv.preset_ctx_slot,
                         s_sv.preset_ctx_shipped[0]
                             ? s_sv.preset_ctx_shipped : NULL,
                         &id, r->generation, rel, sizeof(rel));
        if (!rel[0]) {
            *why = "a referenced generation has no valid storage path";
            goto fail;
        }
        raw = sv_read_file_(rel, s_sv.preset_ctx_owner, &len);
        if (!raw) {
            *why = "a referenced generation is missing or unreadable";
            goto fail;
        }
        if (!sv_parse_(raw, len, &id, r->generation, r->sha256,
                       &parsed, &parse_why)) {
            free(raw);
            *why = parse_why ? parse_why : "a referenced generation is corrupt";
            goto fail;
        }
        free(raw);
        if (s_sv_preset_fail_stage == 2) {
            s_sv_preset_fail_stage = 0;
            sv_doc_free_(&parsed);
            *why = "a referenced document exceeds independent-shape capacity";
            goto fail;
        }
        if (!sv_independent_capacity_allows_(&parsed, 0)) {
            sv_doc_free_(&parsed);
            *why = "a referenced document exceeds independent-shape capacity";
            goto fail;
        }

        e = &s_preset_ds_candidate.entries[
            s_preset_ds_candidate.num_entries++];
        memset(e, 0, sizeof(*e));
        Q_strlcpy(e->mod, id.mod, sizeof(e->mod));
        Q_strlcpy(e->map, id.map, sizeof(e->map));
        e->checksum = id.checksum;
        e->src_generation = r->generation;
        memcpy(e->src_sha256, r->sha256, sizeof(e->src_sha256));
        e->regions = (uint32_t)parsed.num_regions;
        e->points = (uint32_t)parsed.num_points;

        current = s_sv.id.valid && s_sv.id.checksum == id.checksum
               && !strcmp(s_sv.id.mod, id.mod) && !strcmp(s_sv.id.map, id.map);
        if (current) {
            s_preset_doc_candidate = parsed;
            memset(&parsed, 0, sizeof(parsed));
            s_preset_doc_generation = r->generation;
            memcpy(s_preset_doc_sha256, r->sha256,
                   sizeof(s_preset_doc_sha256));
        }
        sv_doc_free_(&parsed);
    }

    /* No reference for the current map is explicit empty state. */
    if (!s_preset_doc_generation)
        memset(&s_preset_doc_candidate, 0, sizeof(s_preset_doc_candidate));
    s_preset_candidate_ready = true;
    return true;

fail:
    sv_preset_candidate_discard_();
    return false;
}

/* Persist a scratch descriptor without touching s_ds.  All allocations on
 * this rejectable preset path are fallible.  The readonly/fixture barriers keep
 * the same documented memory-authoritative behavior as sv_ds_commit_. */
static bool sv_preset_persist_dataset_(q2sv_dataset_t *candidate,
                                       const char **why)
{
    char *buf = NULL;
    unsigned char *back = NULL;
    qhandle_t f = 0;
    size_t len = 0, back_len = 0;
    bool ok = false;

    candidate->seq++;
    candidate->dirty = true;
    /* Consume the one-shot fixture failure before the fixture/readonly
     * no-I/O shortcut.  Production never sets this stage; placing it here lets
     * the atomicity fixture exercise descriptor-allocation refusal even under
     * the mandatory readonly test launch. */
    if (s_sv_preset_fail_stage == 3) {
        s_sv_preset_fail_stage = 0;
        *why = "out of memory while rendering the dataset descriptor";
        return false;
    }
    if (s_fx_ds_guard
        || (!s_fx_local_write && Cvar_VariableInteger("q2prox_config_readonly")))
        return true;

    buf = malloc(Q2SV_DS_MAX_BYTES);
    if (!buf) {
        *why = "out of memory while rendering the dataset descriptor";
        return false;
    }
    len = sv_ds_render_from_(candidate, buf, Q2SV_DS_MAX_BYTES);
    if (len == 0 || len >= Q2SV_DS_MAX_BYTES) {
        *why = "the replacement dataset descriptor exceeds its byte cap";
        goto out;
    }
    if (FS_OpenFile(Q2SV_DS_TMP, &f, FS_MODE_WRITE | FS_PATH_BASE) < 0 || !f) {
        *why = "the replacement dataset temp could not be opened";
        goto out;
    }
    if (FS_Write(buf, len, f) != (int)len) {
        *why = "the replacement dataset temp write was short";
        FS_CloseFile(f);
        f = 0;
        goto out;
    }
    if (FS_CloseFile(f) != Q_ERR_SUCCESS) {
        f = 0;
        *why = "the replacement dataset temp could not be closed";
        goto out;
    }
    f = 0;
    back = sv_read_file_cap_(Q2SV_DS_TMP, FS_PATH_BASE,
                             Q2SV_DS_MAX_BYTES, &back_len);
    if (!back || back_len != len || memcmp(back, buf, len) != 0) {
        *why = "the replacement dataset temp failed read-back";
        goto out;
    }
    if (FS_ReplaceFileEx(Q2SV_DS_TMP, Q2SV_DS_PATH, FS_PATH_BASE)
        != Q_ERR_SUCCESS) {
        *why = "the replacement dataset could not be committed";
        goto out;
    }
    candidate->dirty = false;
    ok = true;

out:
    if (f)
        FS_CloseFile(f);
    free(back);
    free(buf);
    if (!ok)
        FS_RemoveFileEx(Q2SV_DS_TMP, FS_PATH_BASE);
    return ok;
}

bool CL_AvfxSurfaceVolumes_ValidatePresetLoad(void)
{
    const char *why = NULL;

    if (!s_sv.preset_ctx_open)
        return false;
    if (!sv_preset_prepare_candidate_(&why)) {
        sv_report_("the preset's Surface Volumes dataset was rejected", why);
        return false;
    }
    return true;
}

void CL_AvfxSurfaceVolumes_AbortPresetLoad(void)
{
    sv_preset_candidate_discard_();
    s_sv.preset_ctx_open = false;
}

bool CL_AvfxSurfaceVolumes_EndPresetLoad(void)
{
    const char *why = NULL;

    if (!s_sv.preset_ctx_open)
        return false;
    if (!sv_preset_prepare_candidate_(&why)
        || !sv_preset_persist_dataset_(&s_preset_ds_candidate, &why)) {
        sv_report_("the preset's Surface Volumes dataset was rejected", why);
        CL_AvfxSurfaceVolumes_AbortPresetLoad();
        return false;
    }

    /* One non-yielding publication: after the descriptor commit there is no
     * fallible work left.  Active refs/owner, dataset and current document now
     * all describe the same validated preset generation. */
    s_ds = s_preset_ds_candidate;
    s_sv.owner = s_sv.preset_ctx_owner;
    s_sv.owner_slot = s_sv.preset_ctx_slot;
    Q_strlcpy(s_sv.owner_shipped, s_sv.preset_ctx_shipped,
              sizeof(s_sv.owner_shipped));
    s_sv.num_refs = s_sv.preset_ctx_num_refs;
    memcpy(s_sv.refs, s_sv.preset_ctx_refs,
           sizeof(s_sv.refs[0]) * (size_t)s_sv.num_refs);
    s_sv.refs_owner = s_sv.preset_ctx_owner;
    s_sv.refs_slot = s_sv.preset_ctx_slot;
    Q_strlcpy(s_sv.refs_shipped, s_sv.preset_ctx_shipped,
              sizeof(s_sv.refs_shipped));
    sv_doc_publish_validated_(&s_preset_doc_candidate,
                              s_preset_doc_generation,
                              s_preset_doc_generation
                                  ? s_preset_doc_sha256 : NULL);
    s_load_failed = false;
    s_sv.preset_ctx_open = false;
    sv_preset_candidate_discard_();
    return true;
}

/* Identity of one dataset entry as a q2sv_identity_t. */
static void sv_ds_entry_identity_(const q2sv_ds_entry_t *e, q2sv_identity_t *id)
{
    memset(id, 0, sizeof(*id));
    Q_strlcpy(id->mod, e->mod, sizeof(id->mod));
    Q_strlcpy(id->map, e->map, sizeof(id->map));
    id->checksum = e->checksum;
    id->valid = true;
}

/* First unused generation number for (owner, slot, id).  Generations are
 * immutable files: an existing number is NEVER overwritten, because an older
 * cfg may still reference it by hash. */
static uint32_t sv_free_generation_(q2sv_owner_t owner, int slot,
                                    const q2sv_identity_t *id, uint32_t start)
{
    char rel[Q2SV_PATH_MAX];
    uint32_t g = start ? start : 1;

    for (int guard = 0; guard < 100000; guard++, g++) {
        sv_sidecar_path_(owner, slot, NULL, id, g, rel, sizeof(rel));
        if (!rel[0])
            return 0;
        if (!FS_FileExistsEx(rel, FS_TYPE_REAL | sv_owner_path_flags_(owner)))
            return g;
    }
    return 0;
}

/* Load the document behind a dataset entry: the materialized local working
 * copy when one exists, else the owning storage's source generation. */
static bool sv_ds_entry_load_doc_(const q2sv_ds_entry_t *e, q2sv_doc_t *out,
                                  const char **why)
{
    q2sv_identity_t id;
    char rel[Q2SV_PATH_MAX];
    unsigned char *raw;
    size_t len = 0;
    bool ok;

    sv_ds_entry_identity_(e, &id);
    if (e->has_local) {
        sv_sidecar_path_(Q2SV_OWNER_LOCAL, 0, NULL, &id, 1, rel, sizeof(rel));
        raw = sv_read_file_(rel, Q2SV_OWNER_LOCAL, &len);
        if (!raw) {
            *why = "a working copy named by the manifest is missing";
            return false;
        }
        ok = sv_parse_(raw, len, &id, 0, NULL, out, why);
        free(raw);
        return ok;
    }
    if (e->src_generation) {
        sv_sidecar_path_(s_ds.owner, s_ds.slot,
                         s_ds.shipped[0] ? s_ds.shipped : NULL, &id,
                         e->src_generation, rel, sizeof(rel));
        raw = sv_read_file_(rel, s_ds.owner, &len);
        if (!raw) {
            *why = "a source generation named by the manifest is missing";
            return false;
        }
        ok = sv_parse_(raw, len, &id, e->src_generation, e->src_sha256,
                       out, why);
        free(raw);
        return ok;
    }
    *why = "the entry is explicit empty state";
    return false;
}

static int sv_ref_cmp_(const void *a, const void *b)
{
    const q2sv_ref_t *ra = a, *rb = b;
    int c = strcmp(ra->mod, rb->mod);
    if (c)
        return c;
    c = strcmp(ra->map, rb->map);
    if (c)
        return c;
    return ra->checksum < rb->checksum ? -1 : ra->checksum > rb->checksum;
}

/* Stage ONE of the preset-save transaction: clone the COMPLETE active
 * dataset — every manifest map, including maps not visited this session, with
 * the live document standing in for the current map — into (owner, slot) as
 * new immutable generations, and return the cfg's canonical metadata block
 * (`// q2sv-set 1 <count> <sha>` plus the ordered references; count zero is a
 * valid explicit empty dataset).  Capacity and source readability are checked
 * BEFORE the first write; nothing is ever silently truncated.  The caller
 * frees *out_block with Z_Free and writes its cfg only on success. */
bool CL_AvfxSurfaceVolumes_CommitDatasetForPresetSave(q2sv_owner_t owner,
                                                      int slot,
                                                      char **out_block,
                                                      const char **why)
{
    const char *reason = NULL;
    q2sv_ref_t *new_refs;
    int num_new = 0;
    bool live_written = false;
    uint32_t live_generation = 0;
    unsigned char live_sha[32];

    if (out_block)
        *out_block = NULL;
    if (!why)
        why = &reason;
    *why = NULL;
    sv_register_cvars_();
    if (owner != Q2SV_OWNER_USER_MOD && owner != Q2SV_OWNER_USER_GLOBAL
        && owner != Q2SV_OWNER_USER_MUSIC_MOD
        && owner != Q2SV_OWNER_USER_MUSIC_GLOBAL) {
        *why = "shipped slots are read-only";
        return false;
    }
    sv_ds_ensure_();
    if (s_ds.corrupt) {
        *why = "the dataset descriptor is unreadable";
        return false;
    }
    if (s_ds.overflow) {
        *why = "the working dataset exceeds the declared capacity";
        return false;
    }
    /* A user preset must never capture an edit whose exact renderer bundle was
     * rejected or is still pending.  This check precedes pass 1 and therefore
     * every destination write; the outer cross-family preset transaction can
     * abort without leaving a partial slot.  Trusted clean source data remains
     * saveable even on a machine where the effect is currently disabled. */
    if (!s_fx_bundle_trusted_doc && s_sv.doc.dirty
        && sv_current_render_status_() != R_AVFX_SV_GENERATION_RESIDENT) {
        *why = "the current Surface Volumes edit has not committed to the renderer";
        return false;
    }

    /* Pass 1 — capacity and readability, BEFORE any mutation. */
    int planned = 0;
    for (int i = 0; i < s_ds.num_entries; i++) {
        const q2sv_ds_entry_t *e = &s_ds.entries[i];
        bool is_live = s_sv.id.valid && e->checksum == s_sv.id.checksum
                    && !strcmp(e->mod, s_sv.id.mod)
                    && !strcmp(e->map, s_sv.id.map);
        if (is_live)
            continue;                       /* the live document stands in */
        if (!e->has_local && !e->src_generation)
            continue;                       /* explicit empty state */
        q2sv_identity_t id;
        char rel[Q2SV_PATH_MAX];
        sv_ds_entry_identity_(e, &id);
        if (e->has_local)
            sv_sidecar_path_(Q2SV_OWNER_LOCAL, 0, NULL, &id, 1,
                             rel, sizeof(rel));
        else
            sv_sidecar_path_(s_ds.owner, s_ds.slot,
                             s_ds.shipped[0] ? s_ds.shipped : NULL, &id,
                             e->src_generation, rel, sizeof(rel));
        unsigned flags = e->has_local ? sv_owner_path_flags_(Q2SV_OWNER_LOCAL)
                                      : sv_owner_path_flags_(s_ds.owner);
        if (!rel[0] || !FS_FileExistsEx(rel, FS_TYPE_REAL | flags)) {
            *why = "a dataset source file is missing; refusing a partial save";
            return false;
        }
        planned++;
    }
    if (s_sv.id.valid && s_sv.doc_loaded && s_sv.doc.num_regions > 0)
        planned++;
    if (planned > Q2SV_DS_MAX_ENTRIES) {
        *why = "the dataset exceeds the declared reference capacity";
        return false;
    }

    /* Pass 2 — write every generation into the destination slot. */
    new_refs = Z_Malloc(sizeof(*new_refs) * (planned > 0 ? planned : 1));
    for (int i = 0; i < s_ds.num_entries; i++) {
        q2sv_ds_entry_t *e = &s_ds.entries[i];
        bool is_live = s_sv.id.valid && e->checksum == s_sv.id.checksum
                    && !strcmp(e->mod, s_sv.id.mod)
                    && !strcmp(e->map, s_sv.id.map);
        if (is_live || (!e->has_local && !e->src_generation))
            continue;
        q2sv_identity_t id;
        q2sv_doc_t doc;
        unsigned char sha[32];
        sv_ds_entry_identity_(e, &id);
        if (!sv_ds_entry_load_doc_(e, &doc, why)) {
            Z_Free(new_refs);
            return false;
        }
        uint32_t gen = sv_free_generation_(owner, slot, &id,
                                           e->src_generation + 1);
        if (!gen || !sv_write_sidecar_(&doc, &id, owner, slot, NULL, gen,
                                       sha, why)) {
            sv_doc_free_(&doc);
            Z_Free(new_refs);
            s_sv.saves_failed++;
            return false;
        }
        e->src_generation = gen;
        memcpy(e->src_sha256, sha, 32);
        sv_doc_free_(&doc);

        q2sv_ref_t *r = &new_refs[num_new++];
        memset(r, 0, sizeof(*r));
        Q_strlcpy(r->mod, id.mod, sizeof(r->mod));
        Q_strlcpy(r->map, id.map, sizeof(r->map));
        r->checksum = id.checksum;
        r->generation = gen;
        memcpy(r->sha256, sha, 32);
    }

    /* The LIVE document last: unsaved edits belong to the snapshot too. */
    if (s_sv.id.valid && s_sv.doc_loaded && s_sv.doc.num_regions > 0) {
        uint32_t gen = sv_free_generation_(owner, slot, &s_sv.id,
                                           s_sv.doc_generation + 1);
        if (!gen || !sv_write_sidecar_(&s_sv.doc, &s_sv.id, owner, slot, NULL,
                                       gen, live_sha, why)) {
            Z_Free(new_refs);
            s_sv.saves_failed++;
            return false;
        }
        live_written = true;
        live_generation = gen;

        q2sv_ref_t *r = &new_refs[num_new++];
        memset(r, 0, sizeof(*r));
        Q_strlcpy(r->mod, s_sv.id.mod, sizeof(r->mod));
        Q_strlcpy(r->map, s_sv.id.map, sizeof(r->map));
        r->checksum = s_sv.id.checksum;
        r->generation = gen;
        memcpy(r->sha256, live_sha, 32);
    }
    s_sv.saves_ok++;

    /* Canonical order, then the block: one manifest line plus the refs. */
    if (num_new > 1)
        qsort(new_refs, num_new, sizeof(*new_refs), sv_ref_cmp_);
    {
        size_t cap = (size_t)(num_new + 1) * 192 + 96;
        char *block = Z_Malloc(cap);
        size_t used = 0, lines_at;
        unsigned char sha[32];
        char hex[65];

        /* Reserve the manifest line slot by rendering refs first. */
        char *lines = Z_Malloc((size_t)(num_new > 0 ? num_new : 1) * 192 + 1);
        lines_at = 0;
        for (int i = 0; i < num_new; i++) {
            char line[192];
            sv_ref_format_(&new_refs[i], line, sizeof(line));
            size_t n = strlen(line);
            memcpy(lines + lines_at, line, n);
            lines_at += n;
        }
        Q2PROX_CfgSha256Raw(lines, lines_at, sha);
        sv_hex_(sha, 32, hex);
        used += Q_snprintf(block + used, cap - used,
                           "// q2sv-set 1 %d %s\n", num_new, hex);
        if (lines_at) {
            memcpy(block + used, lines, lines_at);
            used += lines_at;
        }
        block[used] = 0;
        Z_Free(lines);
        if (out_block)
            *out_block = block;
        else
            Z_Free(block);
    }
    Z_Free(new_refs);

    /* The dataset is now OWNED by the destination slot; content unchanged. */
    s_ds.owner = owner;
    s_ds.slot = slot;
    s_ds.shipped[0] = 0;
    sv_ds_commit_();

    s_sv.owner = owner;
    s_sv.owner_slot = slot;
    s_sv.owner_shipped[0] = 0;
    if (live_written) {
        s_sv.doc_generation = live_generation;
        memcpy(s_sv.doc_sha256, live_sha, sizeof(s_sv.doc_sha256));
        s_sv.doc.dirty = false;
        s_sv.render_validation_required = false;
        /* The live map's dataset entry mirrors the new source. */
        q2sv_ds_entry_t *e = sv_ds_find_(&s_sv.id);
        if (e) {
            e->src_generation = live_generation;
            memcpy(e->src_sha256, live_sha, 32);
        } else {
            sv_ds_note_local_saved_(&s_sv.id, live_sha,
                                    (uint32_t)s_sv.doc.num_regions,
                                    (uint32_t)s_sv.doc.num_points);
            e = sv_ds_find_(&s_sv.id);
            if (e) {
                e->src_generation = live_generation;
                memcpy(e->src_sha256, live_sha, 32);
                e->has_local = false;   /* the live doc is not yet autosaved */
            }
        }
        sv_ds_commit_();
    }
    return true;
}

/* The shipped-preset route is orchestrated by the AVFX preset owner
 * (`CL_AVFX_NoteShippedPresetText`), which stages BOTH surface families as
 * one transaction.  This module only needs Begin/Note/Validate/End; it makes
 * the cvars exist before the engine's exec path feeds references. */
void CL_AvfxSurfaceVolumes_EnsureRegistered(void)
{
    sv_register_cvars_();
}

/* ================================================================== */
/* Frame — the ONLY place that may do work when something changed     */
/* ================================================================== */

void CL_AvfxSurfaceVolumes_Frame(void)
{
    q2sv_identity_t id;

    if (!s_sv.initialized)
        return;
    sv_register_cvars_();

    /* Zero work when the master is off and the editor is closed.  The already
     * resolved generation is KEPT resident rather than dropped: TZ 11.3 makes
     * disable/re-enable of an UNCHANGED generation uniform-and-state work, so
     * it must not reload, re-upload, recompile or reopen preparation.  A cold
     * map that never enables the family still creates nothing at all, because
     * nothing was ever resolved. */
    if (!(CL_AVFX_MasterEnabled() && sv_master->integer != 0)
        && !s_sv.editor_open)
        return;

    if (!sv_resolve_identity_(&id)) {
        /* The identity is momentarily unresolvable during a renderer restart
         * and every other transient where the client leaves ca_active.  DROPPING
         * the document here lost the player's work on a `vid_restart` and on a
         * WGL<->EGL switch.  The single owner of a drop is MapChanged(), which
         * is wired to the real map change / disconnect / gamedir paths. */
        return;
    }
    /* Lifecycle from the per-frame SNAPSHOT, never from a cvar callback: a
     * callback only fires on the write paths routed through it, which is how
     * Surface Coverings kept drawing nothing until a map restart. */
    if (!s_sv.doc_loaded || !sv_identity_equal_(&id, &s_sv.id)) {
        s_sv.id = id;
        s_load_failed = false;
        sv_doc_load_();
    }
    /* Structural change -> full resolve (new generation).  Scalar-only change
     * -> in-place value/bounds refresh with the SAME generation, so a slider
     * can never rebuild candidates or reopen a preparation. */
    if (!s_sv.res_valid || s_sv.res_struct_rev != s_sv.doc.struct_revision)
        sv_resolve_generation_();
    else if (s_sv.res_revision != s_sv.doc.revision)
        sv_update_region_scalars_();

    /* Debounced working-copy autosave: a quiet second and a half after the
     * last edit, the tweaks are on disk — quitting the game never loses them
     * (the map-change / close / shutdown paths also flush, this is the belt). */
    /* Never persist a structural candidate the client itself could not
     * resolve.  The old resident effects remain on screen; disk must keep the
     * same last-known-good document instead of committing a half-applied edit.
     * Scalar edits are already reflected in-place before this gate. */
    bool resolved_current = s_sv.res_valid
                         && s_sv.res_struct_rev == s_sv.doc.struct_revision
                         && s_sv.res_revision == s_sv.doc.revision;
    if (s_sv.doc.dirty && resolved_current
        && cls.realtime - s_last_edit_ms > 1500)
        sv_save_local_();

    {
        float dt = cls.frametime;
        if (!(dt > 0.0f))
            dt = 0.0f;
        if (dt > 0.1f)
            dt = 0.1f;
        s_sv.anim_time += dt;
        if (s_sv.anim_time > 100000.0f)
            s_sv.anim_time -= 100000.0f;
    }
    s_sv.picks_this_frame = 0;
}

/* ================================================================== */
/* Input ownership — the release blocker                              */
/* ================================================================== */

/* THE barrier.  IN_Activate() re-applies the grab decision and the platform
 * layer zeroes its raw accumulator on that call, which is what stops a delta
 * collected while the editor owned the cursor from being replayed as a
 * one-frame camera jump.  Key_ClearStates() sends a key-up for every held key,
 * so no `+attack`, movement or paint action can survive a transition. */
static void sv_input_barrier_(const char *reason)
{
    (void)reason;
    s_sv.painting = false;
    s_sv.rename_active = false;
    s_sv.queued_motion = 0;
    s_sv.picks_this_frame = 0;
    /* Every latch that can swallow input is released at the barrier: a drag
     * interrupted by Esc, a console toggle or an Alt-Tab must not leave the
     * panel stuck to the mouse or the editor unable to paint. */
    s_drag_move = false;
    s_drag_resize = 0;
    s_slider_act = -1;
    Key_ClearStates();
    IN_Activate();
}

void CL_AvfxSurfaceVolumes_InputBarrier(const char *reason)
{
    if (!s_sv.initialized)
        return;
    sv_input_barrier_(reason);
}

bool CL_AvfxSurfaceVolumes_OverlayActive(void)
{
    return s_sv.initialized && s_sv.editor_open;
}

bool CL_AvfxSurfaceVolumes_OwnsMouse(void)
{
    return s_sv.initialized && s_sv.editor_open
        && s_sv.mode == Q2SV_MODE_PAINT;
}

static void sv_refuse_(const char *en, const char *ru)
{
    SCR_CenterPrint(CL_MenuRussianDisplayEnabled() ? ru : en, false);
}

static void sv_set_mode_(q2sv_mode_t mode)
{
    if (!s_sv.editor_open || s_sv.mode == mode)
        return;
    s_sv.mode = mode;
    sv_input_barrier_("surface volumes mode switch");
}

static bool s_return_to_menu;        /* the editor was opened from the menu */

static bool sv_editor_open_(void)
{
    /* A real editor session always owns the ordinary authored snapshot. */
    s_fx_sky_active_slot = -1;
    if (s_sv.editor_open)
        return true;

    /* Leave the menu FIRST: a refusal printed behind an open menu is
     * indistinguishable from "nothing happened".  Remember it, because closing
     * the editor must land the player back in the menu he came from. */
    s_return_to_menu = false;
    if (cls.key_dest & KEY_MENU) {
        extern void UI_ForceMenuOff(void);
        UI_ForceMenuOff();
        s_return_to_menu = true;
    }
    if (cls.state != ca_active || !cl.bsp) {
        sv_refuse_("Surface Volumes: an active map is required.",
                   "Объёмный пар и дым: нужна активная карта.");
        return false;
    }
    if (!CL_AVFX_MasterEnabled()) {
        sv_refuse_("Surface Volumes: AVFX is off (cl_avfx).",
                   "Объёмный пар и дым: выключен AVFX (cl_avfx).");
        return false;
    }
    if (!sv_master->integer) {
        sv_refuse_("Surface Volumes: the master is off.",
                   "Объёмный пар и дым: выключен мастер.");
        return false;
    }
    if (!sv_resolve_identity_(&s_sv.id)) {
        sv_refuse_("Surface Volumes: the map could not be identified.",
                   "Объёмный пар и дым: карта не опознана.");
        return false;
    }
    if (!Q2PX_SurfaceTopology_Ensure(cl.bsp, "surface volumes editor")) {
        sv_refuse_("Surface Volumes: surface topology is unavailable.",
                   "Объёмный пар и дым: нет топологии поверхностей.");
        return false;
    }
    if (!s_sv.doc_loaded) {
        s_load_failed = false;          /* an explicit action is a retry trigger */
        sv_doc_load_();
    }
    s_sv.editor_open = true;
    s_sv.mode = Q2SV_MODE_PAINT;        /* ALWAYS Paint on open */
    s_sv.tool = Q2SV_TOOL_ADD;
    s_sv.cursor_x = r_config.width / 2;
    s_sv.cursor_y = r_config.height / 2;
    if (s_sv.selected < 0 && s_sv.doc.num_regions > 0)
        s_sv.selected = 0;
    sv_input_barrier_("surface volumes editor open");
    return true;
}

static void sv_editor_close_(void)
{
    if (!s_sv.editor_open)
        return;
    s_sv.editor_open = false;
    s_sv.mode = Q2SV_MODE_PAINT;
    s_modal = SV_MODAL_NONE;
    s_shape_stamp_armed = false;
    sv_save_local_();                    /* closing the editor keeps the tweaks */
    sv_input_barrier_("surface volumes editor close");
    if (s_return_to_menu) {
        s_return_to_menu = false;
        Cbuf_AddText(&cmd_buffer, "pushmenu q2prox_avfx_surface_volumes\n");
    }
}

/* ================================================================== */
/* Overlay geometry + drawing                                         */
/* ================================================================== */

/* The panel follows the accepted Surface Drawing toolbox contract, because the
 * PO tested this one against that one and every difference read as a defect:
 *
 *   - it is MOVED by its title bar and RESIZED by its bottom-right grip, its
 *     bottom edge and its right edge, past the screen edge in either direction;
 *   - every numeric parameter is a SLIDER whose whole track is the hit
 *     rectangle and whose value follows the pointer while the button is held —
 *     never a pair of +/- steppers;
 *   - every per-region parameter is reachable HERE, in the overlay, through the
 *     group tabs; the menu owns the four product cvars and the editor entry
 *     point, nothing else.
 */

#define SV_PAD_BASE     8
#define SV_ROW_H_BASE   18
#define SV_CELL_W_BASE  9
#define SV_CELL_H_BASE  14
#define SV_GRIP_BASE    14

static int SV_PAD = SV_PAD_BASE, SV_ROW_H = SV_ROW_H_BASE;
static int SV_CELL_W = SV_CELL_W_BASE, SV_CELL_H = SV_CELL_H_BASE;
static int SV_GRIP = SV_GRIP_BASE;
static int s_box_x, s_box_y, s_box_w, s_box_h;
static int s_field_rows;                 /* rows the current height can show */
static qhandle_t s_sv_font;

/* Panel placement, in window pixels.  Session state on purpose: the product
 * cvar list is closed at four, so the panel must not invent persistent ones. */
static int  s_panel_x = -1, s_panel_y = -1, s_panel_w = -1, s_panel_h = -1;

/* The per-region schema is split into named groups that render as HEADERS in
 * the one flat slider list — never as tabs: with the whole list visible in a
 * normal-height panel, tabs that filter it do nothing and the PO ordered them
 * removed (2026-08-12 round 3).  The table is derived from the ONE field table
 * order, so a field can never end up in no group. */
typedef struct { const char *en, *ru; int first, count; } sv_group_t;
static const sv_group_t s_groups[] = {
    { "Colour",     "Цвет",      Q2SV_F_COLOR_R,     6 },   /* rgb, intensity, density, opacity */
    { "Shape",      "Форма",     Q2SV_F_SIZE,        5 },   /* size..plume height */
    { "Motion",     "Движение",  Q2SV_F_LIFETIME,    6 },   /* lifetime..drift angle */
    { "Turbulence", "Турбул.",   Q2SV_F_TURB_AMOUNT, 5 },   /* turbulence..dissipation */
    { "Light",      "Свет",      Q2SV_F_LIGHTING_RESPONSE, 1 },
};
#define SV_GROUP_COUNT ((int)(sizeof(s_groups) / sizeof(s_groups[0])))

enum {
    SV_ACT_NONE = 0,
    SV_ACT_MODE, SV_ACT_TOOL,
    SV_ACT_REGION_PREV, SV_ACT_REGION_NEXT,
    SV_ACT_REGION_NEW, SV_ACT_REGION_DUP, SV_ACT_REGION_DEL, SV_ACT_RENAME,
    SV_ACT_ENABLED, SV_ACT_DIRECTION, SV_ACT_RESEED,
    SV_ACT_UNDO, SV_ACT_REDO, SV_ACT_REVERT, SV_ACT_SAVE, SV_ACT_CLOSE,
    SV_ACT_SLIDER,         /* arg = field index */
    SV_ACT_SHAPE_SAVE, SV_ACT_SHAPE_LOAD,
    SV_ACT_CLEAR_MAP, SV_ACT_CLEAR_ALL, SV_ACT_CLEAR_ALL_UNDO,
    SV_ACT_MODAL_OK, SV_ACT_MODAL_CANCEL, SV_ACT_MODAL_PICK,
    SV_ACT_MODAL_ROW,      /* arg = load-list index */
    SV_ACT_MODAL_SCROLLBAR,
    SV_ACT_TITLE,          /* move */
    SV_ACT_RESIZE_R, SV_ACT_RESIZE_B, SV_ACT_RESIZE_C,
};

typedef struct { int x, y, w, h, act, arg; } sv_hit_t;
#define SV_MAX_HITS 128
static sv_hit_t s_hits[SV_MAX_HITS];
static int s_num_hits;

static void sv_layout_(void)
{
    float dpi = (r_config.height > 0) ? (float)r_config.height / 1080.0f : 1.0f;
    if (dpi < 1.0f) dpi = 1.0f;
    if (dpi > 4.0f) dpi = 4.0f;

    SV_PAD    = (int)(SV_PAD_BASE    * dpi + 0.5f);
    SV_ROW_H  = (int)(SV_ROW_H_BASE  * dpi + 0.5f);
    SV_CELL_W = (int)(SV_CELL_W_BASE * dpi + 0.5f);
    SV_CELL_H = (int)(SV_CELL_H_BASE * dpi + 0.5f);
    SV_GRIP   = (int)(SV_GRIP_BASE   * dpi + 0.5f);

    /* Fixed chrome: title, mode/tool, region selector, region buttons, region
     * state, action row, SHAPE row, CLEAR row, status, close. */
    const int chrome_rows = 10;
    int min_h = SV_ROW_H * (chrome_rows + 3) + SV_PAD * 2;
    int min_w = SV_CELL_W * 30 + SV_PAD * 2;

    if (s_panel_w < 0) {
        /* Open big: there is no reason to show nine of twenty-three values on a
         * 2160-pixel screen, which is exactly what the first build did. */
        s_panel_w = SV_CELL_W * 46 + SV_PAD * 2;
        s_panel_h = SV_ROW_H * (chrome_rows + SV_GROUP_COUNT + Q2SV_FIELD_COUNT)
                  + SV_PAD * 2;
        if (s_panel_h > r_config.height - SV_PAD * 8)
            s_panel_h = r_config.height - SV_PAD * 8;
    }
    if (s_panel_x < 0) {
        s_panel_x = SV_PAD * 2;
        s_panel_y = SV_PAD * 6;
    }

    if (s_panel_w < min_w) s_panel_w = min_w;
    if (s_panel_h < min_h) s_panel_h = min_h;
    /* Growing PAST the screen edge is allowed, exactly like the other
     * overlays; only the title bar is kept reachable so the panel can always
     * be dragged back. */
    if (s_panel_x > r_config.width - SV_ROW_H * 3)
        s_panel_x = r_config.width - SV_ROW_H * 3;
    if (s_panel_y > r_config.height - SV_ROW_H * 3)
        s_panel_y = r_config.height - SV_ROW_H * 3;
    if (s_panel_x < 0) s_panel_x = 0;
    if (s_panel_y < 0) s_panel_y = 0;

    s_box_x = s_panel_x;
    s_box_y = s_panel_y;
    s_box_w = s_panel_w;
    s_box_h = s_panel_h;

    s_field_rows = (s_box_h - SV_PAD * 2 - SV_ROW_H * chrome_rows) / SV_ROW_H;
    if (s_field_rows < 1)
        s_field_rows = 1;
    if (s_field_rows > SV_GROUP_COUNT + Q2SV_FIELD_COUNT)
        s_field_rows = SV_GROUP_COUNT + Q2SV_FIELD_COUNT;
}

/* A shape library is a real asset browser, not a twelve-row confirmation box.
 * Its height follows the editor (bounded by the screen), which keeps the two
 * related windows visually paired and exposes as much of the library as the
 * current resolution permits. */
static int sv_modal_row_(void)
{ return MenuDialog_PixelRow(SV_ROW_H,SV_CELL_H); }

static int sv_modal_list_rows_(void)
{
#define SV_MODAL_HELP_ROWS 2
    int h = s_box_h;
    int screen_h = r_config.height - SV_PAD * 2;
    if (h > screen_h)
        h = screen_h;
    int rows = (h - SV_PAD * 2) / sv_modal_row_() - 1 - SV_MODAL_HELP_ROWS;
    if (rows < 6)
        rows = 6;
    rows = min(rows, max(1, (screen_h - SV_PAD * 2) / sv_modal_row_() - 1 - SV_MODAL_HELP_ROWS));
    if (s_shape_count > 0 && rows > s_shape_count)
        rows = s_shape_count;
    return rows > 0 ? rows : 1;
}

static void sv_modal_place_next_to_editor_(int mw, int mh, int *mx, int *my)
{
    int x = s_box_x + s_box_w + SV_PAD; /* preferred: immediately to the right */
    int y = s_box_y;

    if (x + mw > r_config.width - SV_PAD) {
        int left = s_box_x - mw - SV_PAD;
        x = left >= SV_PAD ? left : r_config.width - mw - SV_PAD;
    }
    if (x < SV_PAD)
        x = SV_PAD;
    if (y + mh > r_config.height - SV_PAD)
        y = r_config.height - mh - SV_PAD;
    if (y < SV_PAD)
        y = SV_PAD;
    *mx = x;
    *my = y;
}

static void sv_modal_scroll_set_(int top)
{
    int rows = sv_modal_list_rows_();
    int max_scroll = s_shape_count > rows ? s_shape_count - rows : 0;
    s_modal_scroll = clampi_(top, 0, max_scroll);
    if (s_shape_count <= 0) {
        s_modal_sel = 0;
        return;
    }
    if (s_modal_sel < s_modal_scroll)
        s_modal_sel = s_modal_scroll;
    if (s_modal_sel >= s_modal_scroll + rows)
        s_modal_sel = s_modal_scroll + rows - 1;
    s_modal_sel = clampi_(s_modal_sel, 0, s_shape_count - 1);
}

static void sv_modal_scroll_step_(int dir)
{
    int rows = sv_modal_list_rows_();
    int step = rows / 3;
    if (step < 3)
        step = 3;
    sv_modal_scroll_set_(s_modal_scroll + dir * step);
}

static void sv_modal_scroll_from_cursor_(int y)
{
    int rows = sv_modal_list_rows_();
    int max_scroll = s_shape_count > rows ? s_shape_count - rows : 0;
    int travel = s_modal_scroll_track_h - s_modal_scroll_thumb_h;
    if (max_scroll <= 0 || travel <= 0)
        return;
    int py = clampi_(y - s_modal_scroll_drag_dy - s_modal_scroll_track_y,
                     0, travel);
    sv_modal_scroll_set_((py * max_scroll + travel / 2) / travel);
}

static int sv_text_(int x, int y, const char *s)
{
    if (!s_sv_font)
        s_sv_font = R_RegisterFont("conchars");
    return IFaceFont_DrawStringSized(x, y, 0, strlen(s), s,
                                     SV_CELL_W, SV_CELL_H, s_sv_font);
}

/* Width is a count of GLYPHS: every Cyrillic label is two bytes per glyph in
 * UTF-8, so measuring with strlen() would make a label think it is twice as
 * wide and print through the value beside it. */
static int sv_cells_(const char *str)
{
    int n = 0;
    for (const unsigned char *p = (const unsigned char *)str; *p; p++)
        if ((*p & 0xC0) != 0x80)
            n++;
    return n;
}

static size_t sv_bytes_for_cells_(const char *str, int cells)
{
    const unsigned char *p = (const unsigned char *)str;
    const unsigned char *b = p;
    int n = 0;
    while (*p) {
        if ((*p & 0xC0) != 0x80) {
            if (n == cells)
                break;
            n++;
        }
        p++;
    }
    return (size_t)(p - b);
}

static int sv_text_clip_(int x, int y, int max_w, const char *str)
{
    int cells = max_w / (SV_CELL_W > 0 ? SV_CELL_W : 1);
    if (cells <= 0)
        return x;
    if (sv_cells_(str) <= cells)
        return sv_text_(x, y, str);
    if (!s_sv_font)
        s_sv_font = R_RegisterFont("conchars");
    return IFaceFont_DrawStringSized(x, y, 0, sv_bytes_for_cells_(str, cells),
                                     str, SV_CELL_W, SV_CELL_H, s_sv_font);
}

/* Bounded UTF-8 word wrap for explanatory modal text.  Labels and values stay
 * single-line/clipped; only help text enters here, and its geometry reserves
 * exactly max_rows rows before drawing. */
static int sv_text_wrap_(int x, int y, int max_w, int max_rows,
                         const char *str)
{
    if(!s_sv_font)s_sv_font=R_RegisterFont("conchars");
    return MenuDialog_PixelWrap(x,y,max_w,SV_CELL_W,SV_CELL_H,
                               sv_modal_row_(),max_rows,str,s_sv_font,true);
}

static void sv_hit_add_(int x, int y, int w, int h, int act, int arg)
{
    if (s_num_hits >= SV_MAX_HITS)
        return;
    s_hits[s_num_hits++] = (sv_hit_t){ x, y, w, h, act, arg };
}

static bool sv_hover_(int x, int y, int w, int h)
{
    return s_sv.cursor_x >= x && s_sv.cursor_x < x + w
        && s_sv.cursor_y >= y && s_sv.cursor_y < y + h;
}

static void sv_button_(int x, int y, int w, const char *label, int act, int arg)
{
    bool hot = sv_hover_(x, y, w, SV_ROW_H - 2);
    R_DrawFill32(x, y, w, SV_ROW_H - 2,
                 hot ? MakeColor(62, 68, 90, 225) : MakeColor(44, 48, 62, 220));
    R_DrawFill32(x, y, w, 1, MakeColor(96, 100, 128, 220));
    sv_text_clip_(x + 4, y + 2, w - 8, label);
    sv_hit_add_(x, y, w, SV_ROW_H - 2, act, arg);
}

/* One horizontal slider row.  The whole track is the hit rectangle and the
 * value follows the pointer while the button is held — the PO asked for this
 * shape twice, once for the drawing overlay and once here. */
static void sv_slider_(int x, int y, int w, int field, float v)
{
    const q2sv_field_desc_t *d = &q2sv_field_table[field];
    char val[32];
    int tw = w / 2;
    int tx = x + w - tw - 4;
    int th = SV_ROW_H / 4 > 4 ? SV_ROW_H / 4 : 4;
    int ty = y + (SV_ROW_H - th) / 2;
    float t = (d->hi > d->lo) ? (v - d->lo) / (d->hi - d->lo) : 0.0f;

    if (t < 0.0f) t = 0.0f;
    if (t > 1.0f) t = 1.0f;

    R_DrawFill32(x, y, w, SV_ROW_H - 1,
                 field == s_sel_field ? MakeColor(40, 48, 74, 225)
                                      : MakeColor(26, 28, 38, 210));
    if (field == s_sel_field)
        R_DrawFill32(x, y, 2, SV_ROW_H - 1, MakeColor(120, 150, 220, 245));
    Q_snprintf(val, sizeof(val), "%.*f", d->precision, v);
    int vwid = sv_cells_(val) * SV_CELL_W;
    sv_text_clip_(x + 4, y + 2, (tx - 6 - vwid) - (x + 4), L_(d->en, d->ru));
    sv_text_clip_(tx - 6 - vwid, y + 2, vwid, val);

    R_DrawFill32(tx, ty, tw, th, MakeColor(16, 17, 24, 225));
    R_DrawFill32(tx, ty, (int)(tw * t), th, MakeColor(88, 118, 186, 235));
    int kw = SV_CELL_W / 2 > 4 ? SV_CELL_W / 2 : 4;
    int kx = tx + (int)((float)(tw - kw) * t);
    bool hot = sv_hover_(tx, y, tw, SV_ROW_H) || s_slider_act == field;
    R_DrawFill32(kx, y + 2, kw, SV_ROW_H - 4,
                 hot ? MakeColor(236, 238, 255, 245)
                     : MakeColor(176, 182, 208, 235));
    if (s_slider_act == field) {
        s_slider_x = tx;
        s_slider_w = tw;
    }
    sv_hit_add_(tx, y, tw, SV_ROW_H, SV_ACT_SLIDER, field);
    /* Remember the track of every drawn row, so a press anywhere on it can set
     * the value immediately instead of only after the first motion. */
    if (sv_hover_(tx, y, tw, SV_ROW_H)) {
        s_slider_x = tx;
        s_slider_w = tw;
    }
}

static void sv_modal_label_(int x,int y,int width,const char *text,
    menu_dialog_size_t size,menu_color_role_t color)
{
    if(!s_sv_font)s_sv_font=R_RegisterFont("conchars");
    MenuDialog_PixelText(x,y,width,SV_CELL_W,SV_CELL_H,size,color,COLOR_WHITE,text,s_sv_font);
}
static void sv_modal_text_(int x,int y,int width,const char *text)
{ sv_modal_label_(x,y,width,text,MENU_DIALOG_TEXT,MENU_COLOR_DIALOG_TEXT); }
static void sv_modal_title_(int x,int y,int width,const char *text)
{ sv_modal_label_(x,y,width,text,MENU_DIALOG_TITLE,MENU_COLOR_DIALOG_TITLE); }
static void sv_modal_field_(int x,int y,int width,const char *text)
{ sv_modal_label_(x,y,width,text,MENU_DIALOG_TEXT,MENU_COLOR_DIALOG_FIELD_TEXT); }
static void sv_modal_button_(int x, int y, int w, const char *label,
                             int act, int arg, bool focused)
{
    int row=sv_modal_row_();
    bool hot=sv_hover_(x,y,w,row-2),selected=hot||focused;
    uint32_t fill=hot?MakeColor(62,68,90,235):focused?MakeColor(52,62,96,235):MakeColor(44,48,62,230);
    R_DrawFill32(x,y,w,row-2,MenuColors_Get(selected?MENU_COLOR_DIALOG_SELECTED:MENU_COLOR_DIALOG_BUTTON,fill));
    R_DrawFill32(x,y,w,focused?2:1,MenuColors_Get(MENU_COLOR_DIALOG_ACCENT,
        focused?MakeColor(120,150,220,245):MakeColor(96,100,128,220)));
    sv_modal_label_(x+4,y+2,w-8,label,MENU_DIALOG_BUTTON,
        selected?MENU_COLOR_DIALOG_SELECTED_TEXT:MENU_COLOR_DIALOG_BUTTON_TEXT);
    sv_hit_add_(x,y,w,row-2,act,arg);
}

/* Dialog strings that decide the dialog WIDTH live here once, so the
 * measurement and the drawing can never disagree (the fixed 44-cell width
 * truncated the RU clear dialog — PO screenshot 2026-08-14). */
#define SV_TXT_CLEAR_ALL_TITLE \
    L_("Clear steam/smoke on ALL maps?", "Очистить пар/дым на ВСЕХ картах?")
#define SV_TXT_CLEAR_ALL_KEEP \
    L_("Shape library and preset slots are kept.", \
       "Библиотека форм и слоты пресетов не удаляются.")
#define SV_TXT_CLEAR_MAP_TITLE \
    L_("Clear steam/smoke on THIS map?", \
       "Очистить пар/дым на ЭТОЙ карте?")
#define SV_TXT_CLEAR_MAP_SEED \
    L_("An empty Area 1 with the current settings will remain.", \
       "Останется пустая Область 1 с текущими настройками.")
#define SV_TXT_CLEAR_MAP_UNDO \
    L_("The Undo button restores everything; other maps are not touched.", \
       "Кнопка «Отмена» вернёт всё; другие карты не затронуты.")

/* The shape Save/Load dialogs.  Drawn LAST, so their hit rectangles are on
 * top; while one is up sv_press_ routes ONLY modal hits and everything behind
 * the dim is dead. */
static void sv_modal_draw_(void)
{
    char line[192];
    int mw, mh, mx, my, x, y, w;
    int list_rows = 0;
    const int row=sv_modal_row_();

    if (s_modal == SV_MODAL_NONE)
        return;

    bool list_modal = s_modal == SV_MODAL_LOAD || s_modal == SV_MODAL_SAVE_PICK;
    if (list_modal) {
        list_rows = sv_modal_list_rows_();
    }
    int rows = list_modal ? 1 + list_rows + SV_MODAL_HELP_ROWS
             : s_modal == SV_MODAL_CLEAR_MAP ? 5
             : (s_modal == SV_MODAL_CLEAR_ALL ? 4 : 3);

    /* The widest line of THIS dialog decides the width. */
    int need_cells = 44;
    {
        const char *meas[4] = {0};
        switch (s_modal) {
        case SV_MODAL_CLEAR_ALL:
            meas[0] = SV_TXT_CLEAR_ALL_TITLE;
            meas[1] = SV_TXT_CLEAR_ALL_KEEP;
            break;
        case SV_MODAL_CLEAR_MAP:
            meas[0] = SV_TXT_CLEAR_MAP_TITLE;
            meas[1] = SV_TXT_CLEAR_MAP_SEED;
            meas[2] = SV_TXT_CLEAR_MAP_UNDO;
            break;
        default:
            break;
        }
        for (int i = 0; i < 4; i++) {
            int g;
            if (meas[i] && (g = sv_cells_(meas[i]) + 3) > need_cells)
                need_cells = g;
        }
    }
    mw = MenuDialog_PixelCell(SV_CELL_W,MENU_DIALOG_TEXT) * need_cells + SV_PAD * 2;
    if (mw > r_config.width - SV_PAD * 2)
        mw = r_config.width - SV_PAD * 2;
    mh = row * rows + SV_PAD * 2;
    sv_modal_place_next_to_editor_(mw, mh, &mx, &my);

    R_DrawFill32(0, 0, r_config.width, r_config.height, MakeColor(0, 0, 0, 110));
    R_DrawFill32(mx, my, mw, mh, MenuColors_Get(MENU_COLOR_DIALOG_PANEL, MakeColor(20, 22, 32, 245)));
    R_DrawFill32(mx, my, mw, 1, MenuColors_Get(MENU_COLOR_DIALOG_ACCENT, MakeColor(120, 126, 160, 245)));
    R_DrawFill32(mx, my + mh - 1, mw, 1, MenuColors_Get(MENU_COLOR_DIALOG_ACCENT, MakeColor(120, 126, 160, 245)));
    R_DrawFill32(mx, my, 1, mh, MenuColors_Get(MENU_COLOR_DIALOG_ACCENT, MakeColor(120, 126, 160, 245)));
    R_DrawFill32(mx + mw - 1, my, 1, mh, MenuColors_Get(MENU_COLOR_DIALOG_ACCENT, MakeColor(120, 126, 160, 245)));

    x = mx + SV_PAD;
    y = my + SV_PAD;
    w = mw - SV_PAD * 2;

    switch (s_modal) {
    case SV_MODAL_SAVE_NAME: {
        sv_modal_title_(x, y + 2, w, L_("Save shape", "Сохранить форму"));
        y += row;
        /* The name row keeps a picker button on its right: one click (or the
         * DOWN arrow) lists the existing names, so «подредактировал — сохранил
         * под тем же именем» is two actions, not retyping. */
        int pw = SV_CELL_W * 12;
        if (pw > w / 2)
            pw = w / 2;
        R_DrawFill32(x, y, w - pw - 4, row - 2, MenuColors_Get(MENU_COLOR_DIALOG_FIELD, MakeColor(14, 15, 22, 240)));
        Q_snprintf(line, sizeof(line), "%s: %s_", L_("Name", "Имя"),
                   s_modal_name);
        sv_modal_field_(x + 4, y + 2, w - pw - 12, line);
        sv_modal_button_(x + w - pw, y, pw, L_("Pick... (Down)", "Выбрать... (Вниз)"),
                         SV_ACT_MODAL_PICK, 0, false);
        y += row;
    }
        {
            int bw = w / 2 - 2;
            sv_modal_button_(x, y, bw, L_("Save (Enter)", "Сохранить (Enter)"),
                             SV_ACT_MODAL_OK, 0, s_modal_focus == 0);
            sv_modal_button_(x + bw + 4, y, bw, L_("Cancel (Esc)", "Отмена (Esc)"),
                             SV_ACT_MODAL_CANCEL, 0, s_modal_focus == 1);
        }
        break;

    case SV_MODAL_OVERWRITE:
        sv_modal_title_(x, y + 2, w, L_("Save shape", "Сохранить форму"));
        y += row;
        Q_snprintf(line, sizeof(line),
                   L_("\"%s\" already exists. Overwrite?",
                      "«%s» уже есть. Перезаписать?"), s_modal_name);
        sv_modal_text_(x, y + 2, w, line);
        y += row;
        {
            int bw = w / 2 - 2;
            sv_modal_button_(x, y, bw,
                             L_("Overwrite (Enter)", "Перезаписать (Enter)"),
                             SV_ACT_MODAL_OK, 0, s_modal_focus == 0);
            sv_modal_button_(x + bw + 4, y, bw, L_("No (Esc)", "Нет (Esc)"),
                             SV_ACT_MODAL_CANCEL, 0, s_modal_focus == 1);
        }
        break;

    case SV_MODAL_CLEAR_ALL:
        sv_modal_title_(x, y + 2, w, SV_TXT_CLEAR_ALL_TITLE);
        y += row;
        {
            int cmaps;
            uint32_t cregions, cpoints;
            sv_ds_totals_(&cmaps, &cregions, &cpoints);
            Q_snprintf(line, sizeof(line),
                       L_("Affected: %d maps, %u areas, %u points",
                          "Затронет: карт %d, областей %u, точек %u"),
                       cmaps, cregions, cpoints);
        }
        sv_modal_text_(x, y + 2, w, line);
        y += row;
        sv_modal_text_(x, y + 2, w, SV_TXT_CLEAR_ALL_KEEP);
        y += row;
        {
            int bw = w / 2 - 2;
            sv_modal_button_(x, y, bw, L_("Clear (Enter)", "Очистить (Enter)"),
                             SV_ACT_MODAL_OK, 0, s_modal_focus == 0);
            sv_modal_button_(x + bw + 4, y, bw, L_("Cancel (Esc)", "Отмена (Esc)"),
                             SV_ACT_MODAL_CANCEL, 0, s_modal_focus == 1);
        }
        break;

    case SV_MODAL_CLEAR_MAP:
        sv_modal_title_(x, y + 2, w, SV_TXT_CLEAR_MAP_TITLE);
        y += row;
        Q_snprintf(line, sizeof(line),
                   L_("Will delete: %d areas, %d points on the current map",
                      "Будет удалено: областей %d, точек %d на текущей карте"),
                   s_sv.doc.num_regions, s_sv.doc.num_points);
        sv_modal_text_(x, y + 2, w, line);
        y += row;
        sv_modal_text_(x, y + 2, w, SV_TXT_CLEAR_MAP_SEED);
        y += row;
        sv_modal_text_(x, y + 2, w, SV_TXT_CLEAR_MAP_UNDO);
        y += row;
        {
            int bw = w / 2 - 2;
            sv_modal_button_(x, y, bw, L_("Clear (Enter)", "Очистить (Enter)"),
                             SV_ACT_MODAL_OK, 0, s_modal_focus == 0);
            sv_modal_button_(x + bw + 4, y, bw,
                             L_("Cancel (Esc)", "Отмена (Esc)"),
                             SV_ACT_MODAL_CANCEL, 0, s_modal_focus == 1);
        }
        break;

    case SV_MODAL_LOAD:
    case SV_MODAL_SAVE_PICK:
        Q_snprintf(line, sizeof(line), "%s (%d)",
                   s_modal == SV_MODAL_LOAD
                       ? L_("Choose a shape", "Выбрать форму")
                       : L_("Pick a name", "Выбрать название"), s_shape_count);
        sv_modal_title_(x, y + 2, w, line);
        y += row;
        if (s_shape_count <= 0) {
            sv_modal_text_(x, y + 2, w, L_("(no saved shapes yet)",
                                          "(сохранённых форм пока нет)"));
            y += row;
        } else {
            int list_y = y;
            int sbw = SV_CELL_W * 2;
            int list_w = w;
            if (sbw < 12)
                sbw = 12;
            if (s_shape_count > list_rows)
                list_w -= sbw + 4;
            /* keep the keyboard selection scrolled into view */
            if (s_modal_sel < s_modal_scroll)
                s_modal_scroll = s_modal_sel;
            if (s_modal_sel >= s_modal_scroll + list_rows)
                s_modal_scroll = s_modal_sel - list_rows + 1;
            s_modal_scroll = clampi_(s_modal_scroll, 0,
                                     s_shape_count > list_rows
                                     ? s_shape_count - list_rows : 0);
            for (int i = 0; i < list_rows; i++) {
                int idx = s_modal_scroll + i;
                if (idx >= s_shape_count)
                    break;
                bool selq = idx == s_modal_sel;
                bool hot = sv_hover_(x, y, list_w, row - 1);
                R_DrawFill32(x, y, list_w, row - 1,
                             hot ? MenuColors_Get(MENU_COLOR_DIALOG_SELECTED, MakeColor(62, 68, 90, 235))
                                 : selq ? MenuColors_Get(MENU_COLOR_DIALOG_SELECTED, MakeColor(40, 48, 74, 235))
                                        : MenuColors_Get(MENU_COLOR_DIALOG_BUTTON, MakeColor(26, 28, 38, 230)));
                if (selq)
                    R_DrawFill32(x, y, 2, row - 1,
                                 MenuColors_Get(MENU_COLOR_DIALOG_ACCENT, MakeColor(120, 150, 220, 245)));
                sv_modal_text_(x + 6, y + 2, list_w - 12, s_shape_list[idx].name);
                sv_hit_add_(x, y, list_w, row - 1, SV_ACT_MODAL_ROW, idx);
                y += row;
            }
            if (s_shape_count > list_rows) {
                int track_x = x + list_w + 4;
                int max_scroll = s_shape_count - list_rows;
                s_modal_scroll_track_y = list_y;
                s_modal_scroll_track_h = list_rows * row - 1;
                s_modal_scroll_thumb_h = (s_modal_scroll_track_h * list_rows)
                                       / s_shape_count;
                if (s_modal_scroll_thumb_h < row)
                    s_modal_scroll_thumb_h = row;
                int travel = s_modal_scroll_track_h - s_modal_scroll_thumb_h;
                s_modal_scroll_thumb_y = s_modal_scroll_track_y
                    + (max_scroll > 0
                       ? (travel * s_modal_scroll + max_scroll / 2) / max_scroll
                       : 0);
                R_DrawFill32(track_x, s_modal_scroll_track_y, sbw,
                             s_modal_scroll_track_h, MenuColors_Get(MENU_COLOR_DIALOG_FIELD, MakeColor(14, 15, 22, 245)));
                R_DrawFill32(track_x + 2, s_modal_scroll_thumb_y, sbw - 4,
                             s_modal_scroll_thumb_h, MenuColors_Get(MENU_COLOR_DIALOG_ACCENT, MakeColor(92, 108, 152, 245)));
                sv_hit_add_(track_x, s_modal_scroll_track_y, sbw,
                            s_modal_scroll_track_h, SV_ACT_MODAL_SCROLLBAR, 0);
            }
        }
        sv_text_wrap_(x, y + 2, w, SV_MODAL_HELP_ROWS,
                      s_modal == SV_MODAL_LOAD
                          ? L_("Enter/click takes the shape for click-placement",
                               "Enter/клик — взять форму и ставить её по клику")
                          : L_("Enter/click takes the name, Esc goes back",
                               "Enter/клик — взять имя, Esc — назад"));
        break;

    default:
        break;
    }
}

static const char *sv_dir_name_(int dir)
{
    switch (dir) {
    case Q2SV_DIR_UP:     return L_("Up", "Вверх");
    case Q2SV_DIR_NORMAL: return L_("Normal", "По нормали");
    default:              return L_("Mixed", "Смешанное");
    }
}

void CL_AvfxSurfaceVolumes_Draw(void)
{
    char line[192];
    int x, y, w;

    if (!s_sv.initialized || !s_sv.editor_open)
        return;

    sv_layout_();
    s_num_hits = 0;

    R_ClearColor();
    R_DrawFill32(s_box_x, s_box_y, s_box_w, s_box_h, MakeColor(16, 16, 22, 225));
    R_DrawFill32(s_box_x, s_box_y, s_box_w, 1, MakeColor(90, 90, 115, 225));
    R_DrawFill32(s_box_x, s_box_y + s_box_h - 1, s_box_w, 1, MakeColor(90, 90, 115, 225));
    R_DrawFill32(s_box_x, s_box_y, 1, s_box_h, MakeColor(90, 90, 115, 225));
    R_DrawFill32(s_box_x + s_box_w - 1, s_box_y, 1, s_box_h, MakeColor(90, 90, 115, 225));

    x = s_box_x + SV_PAD;
    y = s_box_y + SV_PAD;
    w = s_box_w - SV_PAD * 2;

    /* Title bar — drag to move. */
    R_DrawFill32(s_box_x, s_box_y, s_box_w, SV_ROW_H, MakeColor(34, 38, 52, 235));
    sv_text_clip_(x, y + 2, w, L_("Surface Volumes  (drag to move, corner to resize)",
                                  "Объёмный пар и дым  (тащи за заголовок, угол — размер)"));
    sv_hit_add_(s_box_x, s_box_y, s_box_w, SV_ROW_H, SV_ACT_TITLE, 0);
    y += SV_ROW_H;

    Q_snprintf(line, sizeof(line), "%s: %s", L_("Mode", "Режим"),
               s_sv.mode == Q2SV_MODE_PAINT ? L_("Paint", "Разметка")
                                            : L_("Navigate", "Обзор"));
    sv_button_(x, y, w / 2 - 2, line, SV_ACT_MODE, 0);
    Q_snprintf(line, sizeof(line), "%s: %s", L_("Tool", "Инструмент"),
               s_sv.tool == Q2SV_TOOL_ADD ? L_("Add", "Добавить")
                                          : L_("Erase", "Стереть"));
    sv_button_(x + w / 2 + 2, y, w / 2 - 2, line, SV_ACT_TOOL, 0);
    y += SV_ROW_H;

    {
        int n = s_sv.doc.num_regions;
        int sel = s_sv.selected;
        const char *name = (sel >= 0 && sel < n) ? s_sv.doc.regions[sel].name : "-";
        sv_button_(x, y, SV_CELL_W * 3, "<", SV_ACT_REGION_PREV, 0);
        Q_snprintf(line, sizeof(line), "%d/%d %s", sel + 1, n, name);
        sv_text_clip_(x + SV_CELL_W * 4, y + 2, w - SV_CELL_W * 8, line);
        sv_button_(x + w - SV_CELL_W * 3, y, SV_CELL_W * 3, ">", SV_ACT_REGION_NEXT, 0);
        y += SV_ROW_H;
    }
    {
        int bw = w / 4 - 2;
        sv_button_(x, y, bw, L_("New", "Новая"), SV_ACT_REGION_NEW, 0);
        sv_button_(x + bw + 2, y, bw, L_("Dup", "Копия"), SV_ACT_REGION_DUP, 0);
        sv_button_(x + (bw + 2) * 2, y, bw, L_("Del", "Удал."), SV_ACT_REGION_DEL, 0);
        sv_button_(x + (bw + 2) * 3, y, bw, L_("Name", "Имя"), SV_ACT_RENAME, 0);
        y += SV_ROW_H;
    }

    if (s_sv.selected >= 0 && s_sv.selected < s_sv.doc.num_regions) {
        q2sv_region_t *r = &s_sv.doc.regions[s_sv.selected];
        int bw = w / 3 - 2;
        Q_snprintf(line, sizeof(line), "%s: %s", L_("On", "Вкл"),
                   r->enabled ? L_("yes", "да") : L_("no", "нет"));
        sv_button_(x, y, bw, line, SV_ACT_ENABLED, 0);
        sv_button_(x + bw + 2, y, bw, sv_dir_name_(r->direction), SV_ACT_DIRECTION, 0);
        Q_snprintf(line, sizeof(line), "%s %08x", L_("Seed", "Зерно"), r->seed);
        sv_button_(x + (bw + 2) * 2, y, bw, line, SV_ACT_RESEED, 0);
        y += SV_ROW_H;

        {
            /* ONE flat scrolling list of every parameter, with a header per
             * group.  A tall panel therefore shows all twenty-three values at
             * once and uses the height it was given; a short one scrolls, and
             * the tabs above jump to a group.  Showing one group at a time in a
             * tall panel left a screen of dead space under six sliders. */
            int rows[SV_GROUP_COUNT + Q2SV_FIELD_COUNT];   /* >=0 field, <0 header */
            int nrows = 0;
            for (int g = 0; g < SV_GROUP_COUNT; g++) {
                rows[nrows++] = -(g + 1);
                for (int k = 0; k < s_groups[g].count; k++)
                    rows[nrows++] = s_groups[g].first + k;
            }
            int max_scroll = nrows > s_field_rows ? nrows - s_field_rows : 0;
            int first = clampi_(s_sv.field_scroll, 0, max_scroll);
            s_sv.field_scroll = first;

            for (int i = 0; i < s_field_rows && first + i < nrows; i++) {
                int item = rows[first + i];
                if (item < 0) {
                    int g = -item - 1;
                    R_DrawFill32(x, y, w, SV_ROW_H - 1,
                                 MakeColor(48, 54, 72, 225));
                    sv_text_clip_(x + 4, y + 2, w - 8,
                                  L_(s_groups[g].en, s_groups[g].ru));
                } else {
                    sv_slider_(x, y, w, item, r->f[item]);
                }
                y += SV_ROW_H;
            }
            /* Keep the fixed chrome anchored to the bottom edge, whatever the
             * list length is. */
            int shown = nrows - first;
            if (shown > s_field_rows)
                shown = s_field_rows;
            y += SV_ROW_H * (s_field_rows - shown);
        }
    } else {
        sv_text_clip_(x, y + 2, w, L_("No area selected — press New.",
                                      "Область не выбрана — нажми «Новая»."));
        y += SV_ROW_H * (s_field_rows + 2);
    }

    {
        int bw = w / 4 - 2;
        sv_button_(x, y, bw, L_("Undo", "Отмена"), SV_ACT_UNDO, 0);
        sv_button_(x + bw + 2, y, bw, L_("Redo", "Вернуть"), SV_ACT_REDO, 0);
        sv_button_(x + (bw + 2) * 2, y, bw, L_("Revert", "Откат"), SV_ACT_REVERT, 0);
        sv_button_(x + (bw + 2) * 3, y, bw, L_("Save", "Сохр."), SV_ACT_SAVE, 0);
        y += SV_ROW_H;
    }
    {
        /* The GLOBAL shape library: Apply changes the selected area's
         * parameters; Place arms a repeatable copy-on-click stamp. */
        int bw = w / 2 - 2;
        sv_button_(x, y, bw, L_("Save shape", "Сохранить форму"),
                   SV_ACT_SHAPE_SAVE, 0);
        sv_button_(x + bw + 3, y, bw,
                   L_("Load shape...", "Загрузить форму..."),
                   SV_ACT_SHAPE_LOAD, 0);
        y += SV_ROW_H;
    }
    {
        /* Dataset clearing (TZ 2026-08-13): the current exact map, or the
         * COMPLETE active dataset across every map (confirmed, rollback-able
         * until the next dataset change). */
        int bw = w / 2 - 2;
        sv_button_(x, y, bw, L_("Clear this map", "Очистить эту карту"),
                   SV_ACT_CLEAR_MAP, 0);
        if (s_clear_undo_valid)
            sv_button_(x + bw + 3, y, bw,
                       L_("Undo the all-map clear",
                          "Отменить очистку всех карт"),
                       SV_ACT_CLEAR_ALL_UNDO, 0);
        else
            sv_button_(x + bw + 3, y, bw,
                       L_("Clear on all maps", "Очистить на всех картах"),
                       SV_ACT_CLEAR_ALL, 0);
        y += SV_ROW_H;
    }
    if (s_shape_stamp_armed)
        Q_snprintf(line, sizeof(line), "%s: %s  %s %u  %s %u",
                   L_("STAMP", "ШТАМП"), s_shape_stamp.name,
                   L_("placed", "вставлено"), s_shape_stamps_ok,
                   L_("refused", "отказов"), s_shape_stamps_failed);
    else
        Q_snprintf(line, sizeof(line), "%s %d  %s %d  %s",
                   L_("areas", "областей"), s_sv.doc.num_regions,
                   L_("points", "точек"), s_sv.doc.num_points,
                   s_sv.doc.dirty ? L_("MODIFIED", "ИЗМЕНЕНО")
                                  : L_("saved", "сохранено"));
    sv_text_clip_(x, y + 2, w, line);
    y += SV_ROW_H;
    sv_button_(x, y, w, L_("Close (Esc)", "Закрыть (Esc)"), SV_ACT_CLOSE, 0);

    /* Resize handles: right edge, bottom edge, and the corner grip. */
    R_DrawFill32(s_box_x + s_box_w - 3, s_box_y + SV_ROW_H, 3,
                 s_box_h - SV_ROW_H - SV_GRIP, MakeColor(70, 76, 100, 200));
    R_DrawFill32(s_box_x + SV_GRIP, s_box_y + s_box_h - 3,
                 s_box_w - SV_GRIP * 2, 3, MakeColor(70, 76, 100, 200));
    R_DrawFill32(s_box_x + s_box_w - SV_GRIP, s_box_y + s_box_h - SV_GRIP,
                 SV_GRIP, SV_GRIP, MakeColor(120, 128, 160, 225));
    sv_hit_add_(s_box_x + s_box_w - 6, s_box_y + SV_ROW_H, 10,
                s_box_h - SV_ROW_H - SV_GRIP, SV_ACT_RESIZE_R, 0);
    sv_hit_add_(s_box_x + SV_GRIP, s_box_y + s_box_h - 6,
                s_box_w - SV_GRIP * 2, 10, SV_ACT_RESIZE_B, 0);
    sv_hit_add_(s_box_x + s_box_w - SV_GRIP, s_box_y + s_box_h - SV_GRIP,
                SV_GRIP + 4, SV_GRIP + 4, SV_ACT_RESIZE_C, 0);

    if (s_sv.rename_active) {
        Q_snprintf(line, sizeof(line), "%s: %s_", L_("Name", "Имя"),
                   s_sv.rename_buf);
        R_DrawFill32(s_box_x, s_box_y + s_box_h, s_box_w, SV_ROW_H,
                     MakeColor(40, 44, 60, 235));
        sv_text_clip_(s_box_x + SV_PAD, s_box_y + s_box_h + 2, s_box_w - SV_PAD * 2,
                      line);
    }

    sv_modal_draw_();

    /* The paint cursor.  In Paint mode the OS cursor is visible and ungrabbed,
     * so this cross is the authoritative aim point. */
    if (s_sv.mode == Q2SV_MODE_PAINT) {
        int cx = s_sv.cursor_x, cy = s_sv.cursor_y;
        uint32_t col = MakeColor(255, 240, 200, 220);
        R_DrawFill32(cx - 8, cy, 17, 1, col);
        R_DrawFill32(cx, cy - 8, 1, 17, col);
    }
    R_ClearColor();
}

/* ================================================================== */
/* Editor input                                                       */
/* ================================================================== */

static bool sv_hit_box_(int x, int y)
{
    return x >= s_box_x && x < s_box_x + s_box_w + 4
        && y >= s_box_y && y < s_box_y + s_box_h + 4;
}

/* Add or erase one source point under the cursor.  Painting is bounded per
 * frame so a fast drag cannot turn into an unbounded pick storm. */
static void sv_paint_at_(int wx, int wy)
{
    q2px_topo_rayhit_t hit;
    const char *why = NULL;

    if (s_sv.picks_this_frame >= 4)
        return;
    s_sv.picks_this_frame++;

    if (!sv_pick_(wx, wy, &hit, &why)) {
        if (why)
            SCR_CenterPrint(why, false);
        return;
    }

    /* Creating the first area and inserting its first point is ONE atomic
     * edit.  A refused click must not leave an empty area or spend an undo
     * entry merely because the capacity check happens after area creation. */
    if (s_sv.selected < 0) {
        q2sv_point_t pt;
        if (s_sv.tool == Q2SV_TOOL_ERASE)
            return;
        if (!sv_independent_capacity_allows_(&s_sv.doc, 1)
            || s_sv.doc.num_regions >= Q2SV_MAX_REGIONS
            || s_sv.doc.num_points >= Q2SV_MAX_FILE_POINTS
            || !sv_reserve_regions_(&s_sv.doc, s_sv.doc.num_regions + 1)
            || !sv_reserve_points_(&s_sv.doc, s_sv.doc.num_points + 1)) {
            sv_refuse_("Surface Volumes: no independent capacity for another shape.",
                       "Объёмный пар и дым: нет ёмкости для ещё одной независимой формы.");
            return;
        }
        pt.bsp_face = hit.bsp_face;
        sv_anchor_(&hit, &pt.u, &pt.v);
        if (!s_stroke_pushed) {
            if (!sv_undo_push_()) {
                sv_refuse_("Surface Volumes: not enough memory for this edit; nothing changed.",
                           "Объёмный пар и дым: недостаточно памяти для правки; ничего не изменено.");
                return;
            }
            s_stroke_pushed = true;
        }
        int made = s_sv.doc.num_regions;
        q2sv_region_t *r = &s_sv.doc.regions[made];
        sv_region_defaults_(r, made);
        r->first_point = s_sv.doc.num_points;
        r->num_points = 1;
        s_sv.doc.points[s_sv.doc.num_points++] = pt;
        s_sv.doc.num_regions++;
        s_sv.selected = made;
        sv_doc_touch_struct_();
        return;
    }

    if (s_sv.tool == Q2SV_TOOL_ERASE) {
        int k = sv_nearest_point_(s_sv.selected, hit.point, 48.0f);
        if (k >= 0) {
            if (!s_stroke_pushed) {
                if (!sv_undo_push_()) {
                    sv_refuse_("Surface Volumes: not enough memory for this edit; nothing changed.",
                               "Объёмный пар и дым: недостаточно памяти для правки; ничего не изменено.");
                    return;
                }
                s_stroke_pushed = true;
            }
            sv_region_remove_point_(s_sv.selected, k);
        }
        return;
    }

    /* Spacing keeps a drag from storing thousands of coincident points. */
    if (sv_nearest_point_(s_sv.selected, hit.point, Q2SV_POINT_SPACING) >= 0)
        return;

    q2sv_point_t pt;
    pt.bsp_face = hit.bsp_face;
    sv_anchor_(&hit, &pt.u, &pt.v);
    {
        const q2sv_region_t *r = &s_sv.doc.regions[s_sv.selected];
        if (r->enabled && r->num_points == 0
            && !sv_independent_capacity_allows_(&s_sv.doc, 1)) {
            sv_refuse_("Surface Volumes: no independent capacity for another shape.",
                       "Объёмный пар и дым: нет ёмкости для ещё одной независимой формы.");
            return;                         /* no undo/stroke transaction spent */
        }
    }
    /* Reserve before the undo transaction.  A fallible realloc after the push
     * would consume a no-op Undo and mark the stroke as changed on OOM. */
    if (!sv_reserve_points_(&s_sv.doc, s_sv.doc.num_points + 1)) {
        sv_refuse_("Surface Volumes: not enough memory for this point; nothing changed.",
                   "Объёмный пар и дым: недостаточно памяти для точки; ничего не изменено.");
        return;
    }
    if (!s_stroke_pushed) {
        if (!sv_undo_push_()) {
            sv_refuse_("Surface Volumes: not enough memory for this edit; nothing changed.",
                       "Объёмный пар и дым: недостаточно памяти для правки; ничего не изменено.");
            return;
        }
        s_stroke_pushed = true;
    }
    if (!sv_region_insert_point_(s_sv.selected, &pt))
        sv_refuse_("Surface Volumes: this area is full.",
                   "Объёмный пар и дым: область заполнена.");
}

/* The flat-list row index of a field (headers included) — used to keep the
 * keyboard focus scrolled into view. */
static int sv_row_of_field_(int field)
{
    int row = 0;
    for (int g = 0; g < SV_GROUP_COUNT; g++) {
        row++;                            /* the group header */
        for (int k = 0; k < s_groups[g].count; k++) {
            if (s_groups[g].first + k == field)
                return row;
            row++;
        }
    }
    return 0;
}

static void sv_scroll_to_field_(int field)
{
    int row = sv_row_of_field_(field);
    if (row < s_sv.field_scroll)
        s_sv.field_scroll = row;
    else if (s_field_rows > 0 && row >= s_sv.field_scroll + s_field_rows)
        s_sv.field_scroll = row - s_field_rows + 1;
}

/* One arrow press = one step of the field's own documented increment.  Undo is
 * coalesced across key repeat, so holding the arrow is one undo entry. */
static void sv_field_nudge_(int dir)
{
    q2sv_region_t *r;

    if (s_sv.selected < 0 || s_sv.selected >= s_sv.doc.num_regions)
        return;
    if (s_sel_field < 0 || s_sel_field >= Q2SV_FIELD_COUNT)
        return;
    r = &s_sv.doc.regions[s_sv.selected];
    const q2sv_field_desc_t *d = &q2sv_field_table[s_sel_field];
    float v = clampf_(r->f[s_sel_field] + d->step * (float)dir, d->lo, d->hi);
    if (v == r->f[s_sel_field])
        return;
    if (cls.realtime - s_nudge_undo_ms > 700 && !sv_undo_push_()) {
        sv_refuse_("Surface Volumes: not enough memory for this edit; nothing changed.",
                   "Объёмный пар и дым: недостаточно памяти для правки; ничего не изменено.");
        return;
    }
    s_nudge_undo_ms = cls.realtime;
    r->f[s_sel_field] = v;
    sv_doc_touch_();
}

/* Set a field from a pointer position on its track.  Undo is pushed ONCE per
 * drag, on the press, not per motion sample. */
static void sv_slider_set_(int field, int x)
{
    q2sv_region_t *r;
    float t;

    if (s_sv.selected < 0 || s_sv.selected >= s_sv.doc.num_regions)
        return;
    if (field < 0 || field >= Q2SV_FIELD_COUNT || s_slider_w <= 0)
        return;
    r = &s_sv.doc.regions[s_sv.selected];
    t = (float)(x - s_slider_x) / (float)s_slider_w;
    if (t < 0.0f) t = 0.0f;
    if (t > 1.0f) t = 1.0f;
    const q2sv_field_desc_t *d = &q2sv_field_table[field];
    float v = d->lo + (d->hi - d->lo) * t;
    /* Snap to the field's own step so a drag produces the same values the
     * table documents, instead of an unreadable 0.5271. */
    if (d->step > 0.0f)
        v = d->lo + d->step * floorf((v - d->lo) / d->step + 0.5f);
    v = clampf_(v, d->lo, d->hi);
    if (v == r->f[field])
        return;
    if (!s_slider_pushed) {
        if (!sv_undo_push_()) {
            sv_refuse_("Surface Volumes: not enough memory for this edit; nothing changed.",
                       "Объёмный пар и дым: недостаточно памяти для правки; ничего не изменено.");
            return;
        }
        s_slider_pushed = true;
    }
    r->f[field] = v;
    sv_doc_touch_();
}

static void sv_do_save_(void);
static void sv_do_revert_(void);

/* ---- shape modal logic ------------------------------------------------- */

static void sv_modal_open_save_(void)
{
    if (s_sv.selected < 0 || s_sv.selected >= s_sv.doc.num_regions) {
        sv_refuse_("Surface Volumes: select an area first.",
                   "Объёмный пар и дым: сначала выбери область.");
        return;
    }
    s_modal = SV_MODAL_SAVE_NAME;
    s_modal_focus = 0;
    /* The area's own name is the natural default — Russian included. */
    Q_strlcpy(s_modal_name, s_sv.doc.regions[s_sv.selected].name,
              sizeof(s_modal_name));
}

static void sv_modal_open_load_(void)
{
    sv_shape_list_build_();
    s_modal = SV_MODAL_LOAD;
    s_modal_sel = 0;
    s_modal_scroll = 0;
    s_modal_scroll_drag = false;
}

static void sv_modal_open_pick_(void)
{
    sv_shape_list_build_();
    s_modal = SV_MODAL_SAVE_PICK;
    s_modal_sel = 0;
    s_modal_scroll = 0;
    s_modal_scroll_drag = false;
}

static void sv_modal_commit_save_(void)
{
    const char *why = NULL;
    char msg[192];

    if (!sv_shape_save_(s_modal_name, &s_sv.doc.regions[s_sv.selected], &why)) {
        Com_WPrintf("Surface Volumes: shape save failed (%s).\n",
                    why ? why : "?");
        SCR_CenterPrint(L_("Could not save the shape (write barrier?).",
                           "Не удалось сохранить форму (стоит барьер записи?)."),
                        false);
        s_modal = SV_MODAL_NONE;
        return;
    }
    Q_snprintf(msg, sizeof(msg), "%s «%s»",
               L_("Shape saved:", "Форма сохранена:"), s_modal_name);
    SCR_CenterPrint(msg, false);
    s_modal = SV_MODAL_NONE;
}

static void sv_modal_primary_(void)
{
    char msg[192];

    /* Only the SAVE flow touches the selected region up front; loading,
     * the shape-action choice and the clear dialogs manage their own
     * preconditions. */
    if ((s_modal == SV_MODAL_SAVE_NAME || s_modal == SV_MODAL_OVERWRITE)
        && (s_sv.selected < 0 || s_sv.selected >= s_sv.doc.num_regions)) {
        s_modal = SV_MODAL_NONE;
        return;
    }
    switch (s_modal) {
    case SV_MODAL_SAVE_NAME:
        if (!s_modal_name[0])
            return;                       /* an empty name has nothing to do */
        if (sv_shape_exists_(s_modal_name)) {
            s_modal = SV_MODAL_OVERWRITE; /* ask, exactly as ordered */
            s_modal_focus = 0;
            return;
        }
        sv_modal_commit_save_();
        return;
    case SV_MODAL_SAVE_PICK:
        /* Taking a name is NOT loading its values: the point is the quick
         * «подредактировал — сохранил под тем же именем» loop. */
        if (s_modal_sel >= 0 && s_modal_sel < s_shape_count)
            Q_strlcpy(s_modal_name, s_shape_list[s_modal_sel].name,
                      sizeof(s_modal_name));
        s_modal = SV_MODAL_SAVE_NAME;
        s_modal_focus = 0;
        return;
    case SV_MODAL_OVERWRITE:
        if (s_modal_focus == 0)
            sv_modal_commit_save_();
        else
            s_modal = SV_MODAL_SAVE_NAME; /* «Нет» returns to the name */
        return;
    case SV_MODAL_CLEAR_MAP: {
        if (s_modal_focus != 0) {
            s_modal = SV_MODAL_NONE;
            return;
        }
        sv_clear_current_map_apply_();
        s_modal = SV_MODAL_NONE;
        return;
    }
    case SV_MODAL_CLEAR_ALL: {
        if (s_modal_focus != 0) {
            s_modal = SV_MODAL_NONE;
            return;
        }
        const char *why = NULL;
        if (sv_clear_all_maps_(&why)) {
            SCR_CenterPrint(L_("Steam/smoke cleared on all maps.",
                               "Пар/дым очищены на всех картах."), false);
        } else {
            Q_snprintf(msg, sizeof(msg), "%s (%s)",
                       L_("Nothing was cleared",
                          "Ничего не очищено"), why ? why : "?");
            SCR_CenterPrint(msg, false);
        }
        s_modal = SV_MODAL_NONE;
        return;
    }
    case SV_MODAL_LOAD: {
        q2sv_shape_t shape;
        if (s_modal_sel < 0 || s_modal_sel >= s_shape_count)
            return;
        if (!sv_shape_load_by_rel_(s_shape_list[s_modal_sel].rel, &shape)) {
            SCR_CenterPrint(L_("Could not read that shape.",
                               "Не удалось прочитать эту форму."), false);
            return;
        }
        /* ONE behavior, no extra screens (PO 2026-08-14): the chosen shape
         * arms click-placement.  Each click creates a new area carrying the
         * shape's parameters; the new area is selected immediately, so the
         * editor shows those parameters ready to edit. */
        s_shape_stamp = shape;
        s_shape_stamp_armed = true;
        s_shape_stamps_ok = 0;
        s_shape_stamps_failed = 0;
        s_sv.tool = Q2SV_TOOL_ADD;
        sv_set_mode_(Q2SV_MODE_PAINT);
        Q_snprintf(msg, sizeof(msg),
                   L_("Placement armed: «%s». Click surfaces; Esc cancels.",
                      "Размещение «%s»: кликай по поверхностям, Esc — отмена."),
                   shape.name);
        SCR_CenterPrint(msg, false);
        s_modal = SV_MODAL_NONE;
        return;
    }
    default:
        s_modal = SV_MODAL_NONE;
        return;
    }
}

static void sv_modal_cancel_(void)
{
    if (s_modal == SV_MODAL_OVERWRITE || s_modal == SV_MODAL_SAVE_PICK)
        s_modal = SV_MODAL_SAVE_NAME;    /* back to the name, not gone */
    else
        s_modal = SV_MODAL_NONE;
}

static void sv_activate_(int act, int arg)
{
    switch (act) {
    case SV_ACT_MODE:
        sv_set_mode_(s_sv.mode == Q2SV_MODE_PAINT ? Q2SV_MODE_NAVIGATE
                                                  : Q2SV_MODE_PAINT);
        break;
    case SV_ACT_TOOL:
        s_sv.tool = (s_sv.tool == Q2SV_TOOL_ADD) ? Q2SV_TOOL_ERASE : Q2SV_TOOL_ADD;
        /* A loaded shape is an ADD sub-mode.  The PO can explicitly select
         * Erase while it is armed, so retire the placement and its STAMP
         * status in the same state transition; otherwise K_MOUSE1 would keep
         * adding independent regions while the UI said `Стереть`. */
        if (s_sv.tool == Q2SV_TOOL_ERASE)
            s_shape_stamp_armed = false;
        break;
    case SV_ACT_REGION_PREV:
        if (s_sv.doc.num_regions > 0)
            s_sv.selected = (s_sv.selected <= 0) ? s_sv.doc.num_regions - 1
                                                 : s_sv.selected - 1;
        break;
    case SV_ACT_REGION_NEXT:
        if (s_sv.doc.num_regions > 0)
            s_sv.selected = (s_sv.selected + 1) % s_sv.doc.num_regions;
        break;
    case SV_ACT_REGION_NEW: {
        int made = sv_region_add_();
        if (made >= 0)
            s_sv.selected = made;
        break;
    }
    case SV_ACT_REGION_DUP:
        sv_region_duplicate_(s_sv.selected);
        break;
    case SV_ACT_REGION_DEL:
        sv_region_delete_(s_sv.selected);
        break;
    case SV_ACT_RENAME:
        if (s_sv.selected >= 0 && s_sv.selected < s_sv.doc.num_regions) {
            s_sv.rename_active = true;
            Q_strlcpy(s_sv.rename_buf, s_sv.doc.regions[s_sv.selected].name,
                      sizeof(s_sv.rename_buf));
        }
        break;
    case SV_ACT_ENABLED:
        if (s_sv.selected >= 0 && s_sv.selected < s_sv.doc.num_regions) {
            q2sv_region_t *r = &s_sv.doc.regions[s_sv.selected];
            if (!r->enabled && r->num_points > 0
                && !sv_independent_capacity_allows_(&s_sv.doc, 1)) {
                sv_refuse_("Surface Volumes: no independent capacity to enable this shape.",
                           "Объёмный пар и дым: нет ёмкости для включения этой формы.");
                break;
            }
            if (!sv_undo_push_()) {
                sv_refuse_("Surface Volumes: not enough memory for this edit; nothing changed.",
                           "Объёмный пар и дым: недостаточно памяти для правки; ничего не изменено.");
                break;
            }
            r->enabled = !r->enabled;
            sv_doc_touch_struct_();
        }
        break;
    case SV_ACT_DIRECTION:
        if (s_sv.selected >= 0 && s_sv.selected < s_sv.doc.num_regions) {
            if (!sv_undo_push_()) {
                sv_refuse_("Surface Volumes: not enough memory for this edit; nothing changed.",
                           "Объёмный пар и дым: недостаточно памяти для правки; ничего не изменено.");
                break;
            }
            q2sv_region_t *r = &s_sv.doc.regions[s_sv.selected];
            r->direction = (uint8_t)((r->direction + 1) % Q2SV_DIR_COUNT);
            sv_doc_touch_struct_();
        }
        break;
    case SV_ACT_RESEED:
        if (s_sv.selected >= 0 && s_sv.selected < s_sv.doc.num_regions) {
            if (!sv_undo_push_()) {
                sv_refuse_("Surface Volumes: not enough memory for this edit; nothing changed.",
                           "Объёмный пар и дым: недостаточно памяти для правки; ничего не изменено.");
                break;
            }
            q2sv_region_t *r = &s_sv.doc.regions[s_sv.selected];
            r->seed = mix32_(r->seed, s_sv.doc.revision + 1u) | 1u;
            sv_doc_touch_struct_();
        }
        break;
    case SV_ACT_SHAPE_SAVE: sv_modal_open_save_(); break;
    case SV_ACT_SHAPE_LOAD: sv_modal_open_load_(); break;
    case SV_ACT_CLEAR_MAP:
        if (!s_sv.doc_loaded || s_sv.doc.num_regions <= 0) {
            SCR_CenterPrint(L_("This map is already empty.",
                               "На этой карте уже пусто."), false);
            break;
        }
        s_modal = SV_MODAL_CLEAR_MAP;
        s_modal_focus = 1;               /* default to Cancel */
        break;
    case SV_ACT_CLEAR_ALL:
        /* Counts shown in the modal come from the manifest, so make it
         * exact before the player reads it. */
        sv_ds_ensure_();
        if (!sv_save_local_() && s_sv.doc.dirty) {
            sv_refuse_("Surface Volumes: wait until the current edit appears before clearing all maps.",
                       "Объёмный пар и дым: дождись появления текущей правки перед очисткой всех карт.");
            break;
        }
        sv_ds_fill_counts_();
        s_modal = SV_MODAL_CLEAR_ALL;
        s_modal_focus = 1;               /* default to Cancel */
        break;
    case SV_ACT_CLEAR_ALL_UNDO: {
        const char *why = NULL;
        if (sv_clear_all_maps_undo_(&why))
            SCR_CenterPrint(L_("The all-map clear was undone.",
                               "Очистка всех карт отменена."), false);
        else
            SCR_CenterPrint(why ? why : L_("The rollback is no longer valid.",
                                           "Откат уже недоступен."), false);
        break;
    }
    case SV_ACT_UNDO:   sv_undo_(); break;
    case SV_ACT_REDO:   sv_redo_(); break;
    case SV_ACT_REVERT: sv_do_revert_(); break;
    case SV_ACT_SAVE:   sv_do_save_(); break;
    case SV_ACT_CLOSE:  sv_editor_close_(); break;
    default: break;
    }
}

/* A press inside the panel.  Returns true when the panel consumed it, which is
 * every press over its box: a click on the toolbox must never paint behind it. */
static bool sv_press_(int x, int y)
{
    if (s_modal != SV_MODAL_NONE) {
        for (int i = s_num_hits - 1; i >= 0; i--) {
            const sv_hit_t *h = &s_hits[i];
            if (h->act != SV_ACT_MODAL_OK && h->act != SV_ACT_MODAL_CANCEL
                && h->act != SV_ACT_MODAL_ROW && h->act != SV_ACT_MODAL_PICK
                && h->act != SV_ACT_MODAL_SCROLLBAR)
                continue;
            if (x < h->x || x >= h->x + h->w || y < h->y || y >= h->y + h->h)
                continue;
            switch (h->act) {
            case SV_ACT_MODAL_OK:
                /* A CLICK on the primary button IS the primary intent; the
                 * keyboard focus must not redirect it to Cancel.  Without
                 * this, a modal that opens focused on Cancel silently
                 * swallowed the click (PO video, 2026-08-14). */
                s_modal_focus = 0;
                sv_modal_primary_();
                break;
            case SV_ACT_MODAL_CANCEL:
                sv_modal_cancel_();
                break;
            case SV_ACT_MODAL_PICK:
                sv_modal_open_pick_();
                break;
            case SV_ACT_MODAL_ROW:
                s_modal_sel = h->arg;    /* a click both selects and takes */
                sv_modal_primary_();
                break;
            case SV_ACT_MODAL_SCROLLBAR:
                if (y >= s_modal_scroll_thumb_y
                    && y < s_modal_scroll_thumb_y + s_modal_scroll_thumb_h) {
                    s_modal_scroll_drag = true;
                    s_modal_scroll_drag_dy = y - s_modal_scroll_thumb_y;
                } else {
                    int dir = y < s_modal_scroll_thumb_y ? -1 : 1;
                    int rows = sv_modal_list_rows_();
                    sv_modal_scroll_set_(s_modal_scroll + dir * (rows - 1));
                }
                break;
            }
            return true;
        }
        return true;   /* a press outside the dialog is dead while it is up */
    }
    for (int i = s_num_hits - 1; i >= 0; i--) {
        const sv_hit_t *h = &s_hits[i];
        if (x < h->x || x >= h->x + h->w || y < h->y || y >= h->y + h->h)
            continue;
        switch (h->act) {
        case SV_ACT_TITLE:
            s_drag_move = true;
            s_drag_dx = x - s_box_x;
            s_drag_dy = y - s_box_y;
            return true;
        case SV_ACT_RESIZE_R: s_drag_resize = 1; return true;
        case SV_ACT_RESIZE_B: s_drag_resize = 2; return true;
        case SV_ACT_RESIZE_C: s_drag_resize = 3; return true;
        case SV_ACT_SLIDER:
            /* Undo once per DRAG — but pushed by the first actual CHANGE, in
             * sv_slider_set_: a click that never moves the value must not
             * spend an undo level on a no-op.  The clicked slider becomes the
             * keyboard focus. */
            s_slider_pushed = false;
            s_sel_field = h->arg;
            s_slider_act = h->arg;
            s_slider_x = h->x;
            s_slider_w = h->w;
            sv_slider_set_(h->arg, x);
            return true;
        default:
            sv_activate_(h->act, h->arg);
            return true;
        }
    }
    return sv_hit_box_(x, y);
}

bool CL_AvfxSurfaceVolumes_KeyEvent(unsigned key, bool down)
{
    if (!s_sv.initialized || !s_sv.editor_open)
        return false;

    /* Console / chat / menu are a HIGHER input priority than this overlay.
     * While one of them is up the editor takes NOTHING. */
    if (cls.key_dest & (KEY_CONSOLE | KEY_MENU | KEY_MESSAGE))
        return false;

    if (s_modal != SV_MODAL_NONE) {
        if (key == K_MOUSE1) {
            if (!down) {
                /* same contract as the main path: a release clears every
                 * panel latch, no matter what is on screen */
                s_drag_move = false;
                s_drag_resize = 0;
                s_slider_act = -1;
                s_modal_scroll_drag = false;
                s_sv.painting = false;
            } else {
                sv_press_(s_sv.cursor_x, s_sv.cursor_y);
            }
            return true;
        }
        /* Releases of keys pressed BEFORE the dialog opened must not latch
         * (PO round 2): in Navigate they fall through to the ordinary bind
         * dispatch; a spurious -command release is a no-op. */
        if (!down)
            return s_sv.mode != Q2SV_MODE_NAVIGATE;
        switch (key) {
        case K_ESCAPE:
            sv_modal_cancel_();
            return true;
        case K_ENTER:
        case K_KP_ENTER:
            sv_modal_primary_();
            return true;
        case K_LEFTARROW:
        case K_RIGHTARROW:
            if (s_modal != SV_MODAL_LOAD)
                s_modal_focus = !s_modal_focus;
            return true;
        case K_UPARROW:
        case K_DOWNARROW:
            if (s_modal == SV_MODAL_SAVE_NAME && key == K_DOWNARROW) {
                sv_modal_open_pick_();   /* keyboard route to the name picker */
                return true;
            }
            if ((s_modal == SV_MODAL_LOAD || s_modal == SV_MODAL_SAVE_PICK)
                && s_shape_count > 0)
                s_modal_sel = clampi_(s_modal_sel
                                      + (key == K_DOWNARROW ? 1 : -1),
                                      0, s_shape_count - 1);
            return true;
        case K_MWHEELUP:
        case K_MWHEELDOWN:
            if ((s_modal == SV_MODAL_LOAD || s_modal == SV_MODAL_SAVE_PICK)
                && s_shape_count > 0)
                sv_modal_scroll_step_(key == K_MWHEELDOWN ? 1 : -1);
            return true;
        case K_BACKSPACE:
            if (s_modal == SV_MODAL_SAVE_NAME) {
                size_t n = strlen(s_modal_name);
                while (n > 0 && ((unsigned char)s_modal_name[n - 1] & 0xC0) == 0x80)
                    n--;
                if (n > 0)
                    n--;
                s_modal_name[n] = 0;
            }
            return true;
        default:
            return true;   /* the dialog owns the keyboard */
        }
    }

    if (s_sv.rename_active) {
        if (!down)
            return true;
        switch (key) {
        case K_ESCAPE:
            s_sv.rename_active = false;
            break;
        case K_ENTER:
        case K_KP_ENTER:
            if (s_sv.selected >= 0 && s_sv.selected < s_sv.doc.num_regions) {
                if (!sv_undo_push_()) {
                    sv_refuse_("Surface Volumes: not enough memory for this edit; nothing changed.",
                               "Объёмный пар и дым: недостаточно памяти для правки; ничего не изменено.");
                    s_sv.rename_active = false;
                    break;
                }
                Q_strlcpy(s_sv.doc.regions[s_sv.selected].name, s_sv.rename_buf,
                          sizeof(s_sv.doc.regions[0].name));
                sv_clamp_region_(&s_sv.doc.regions[s_sv.selected]);
                sv_doc_touch_();
            }
            s_sv.rename_active = false;
            break;
        case K_BACKSPACE: {
            size_t n = strlen(s_sv.rename_buf);
            while (n > 0 && ((unsigned char)s_sv.rename_buf[n - 1] & 0xC0) == 0x80)
                n--;
            if (n > 0)
                n--;
            s_sv.rename_buf[n] = 0;
            break;
        }
        default:
            break;
        }
        return true;
    }

    switch (key) {
    case K_ESCAPE:
        if (down) {
            if (s_shape_stamp_armed) {
                s_shape_stamp_armed = false;
                SCR_CenterPrint(L_("Shape placement cancelled.",
                                   "Размещение формы отменено."), false);
            } else {
                sv_editor_close_();
            }
        }
        return true;

    case K_MOUSE2:
        if (down && s_shape_stamp_armed) {
            s_shape_stamp_armed = false;
            SCR_CenterPrint(L_("Shape placement cancelled.",
                               "Размещение формы отменено."), false);
        }
        return true;

    case K_TAB:
        if (down)
            sv_set_mode_(s_sv.mode == Q2SV_MODE_PAINT ? Q2SV_MODE_NAVIGATE
                                                      : Q2SV_MODE_PAINT);
        return true;

    case K_MOUSE1:
        /* RELEASE FIRST, before any early return: every grab the panel can
         * start — the move, a resize, a slider — ends when the button comes up,
         * and it must end even though the cursor is over the panel. */
        if (!down) {
            bool had = s_drag_move || s_drag_resize || s_slider_act >= 0;
            s_drag_move = false;
            s_drag_resize = 0;
            s_slider_act = -1;
            s_sv.painting = false;
            if (had)
                return true;
        }
        if (down && sv_press_(s_sv.cursor_x, s_sv.cursor_y))
            return true;
        if (sv_hit_box_(s_sv.cursor_x, s_sv.cursor_y))
            return true;
        if (s_sv.mode != Q2SV_MODE_PAINT)
            return true;                      /* Navigate never paints */
        if (down) {
            /* Defense in depth for every future state transition: an armed
             * ADD template can never pre-empt an explicitly selected tool. */
            if (s_shape_stamp_armed && s_sv.tool == Q2SV_TOOL_ADD) {
                sv_shape_stamp_at_(s_sv.cursor_x, s_sv.cursor_y);
                return true;
            }
            s_sv.painting = true;
            s_stroke_pushed = false;      /* the stroke's ONE entry is lazy */
            sv_paint_at_(s_sv.cursor_x, s_sv.cursor_y);
        }
        return true;

    case K_MWHEELUP:
    case K_MWHEELDOWN:
        if (down) {
            int dir = (key == K_MWHEELUP) ? -1 : 1;
            s_sv.field_scroll = clampi_(s_sv.field_scroll + dir, 0,
                                        SV_GROUP_COUNT + Q2SV_FIELD_COUNT);
        }
        return true;

    /* Keyboard focus (PO round 4).  Paint mode only: Navigate exists so the
     * player can move, and there the arrows stay his. */
    case K_UPARROW:
    case K_DOWNARROW:
        if (s_sv.mode != Q2SV_MODE_PAINT)
            break;
        if (down) {
            int dir = (key == K_DOWNARROW) ? 1 : -1;
            s_sel_field = clampi_(s_sel_field < 0 ? 0 : s_sel_field + dir,
                                  0, Q2SV_FIELD_COUNT - 1);
            sv_scroll_to_field_(s_sel_field);
        }
        return true;

    case K_LEFTARROW:
    case K_RIGHTARROW:
        if (s_sv.mode != Q2SV_MODE_PAINT)
            break;
        if (down)
            sv_field_nudge_(key == K_RIGHTARROW ? 1 : -1);
        return true;

    case 'z':
    case 'Z':
        if (down && Key_IsDown(K_CTRL))
            sv_undo_();
        return true;

    case 'y':
    case 'Y':
        if (down && Key_IsDown(K_CTRL))
            sv_redo_();
        return true;

    default:
        break;
    }

    /* PAINT swallows everything: the camera is frozen for the whole mode, so no
     * unhandled key may reach a gameplay bind.
     *
     * NAVIGATE is the opposite by design — it exists so the player can go and
     * look somewhere else, so unhandled keys fall through to the ordinary bind
     * dispatch.  Swallowing only the RELEASES here (the first shape of this
     * handler) left every key pressed in Navigate stuck DOWN when the editor
     * closed, and the player walked away on his own. */
    if (s_sv.mode == Q2SV_MODE_NAVIGATE)
        return false;
    return true;
}

bool CL_AvfxSurfaceVolumes_WantsText(void)
{
    return s_sv.initialized && s_sv.editor_open
        && (s_sv.rename_active || s_modal == SV_MODAL_SAVE_NAME);
}

void CL_AvfxSurfaceVolumes_TextEvent(const char *utf8)
{
    char *buf;
    size_t size;

    if (!CL_AvfxSurfaceVolumes_WantsText() || !utf8)
        return;
    /* The shape-name dialog and the rename bar share one text route; the
     * dialog is the higher priority while it is up.  The buffer is UTF-8 as
     * typed — a Russian name is stored exactly as entered. */
    if (s_modal == SV_MODAL_SAVE_NAME) {
        buf = s_modal_name;
        size = sizeof(s_modal_name);
    } else {
        buf = s_sv.rename_buf;
        size = sizeof(s_sv.rename_buf);
    }
    size_t have = strlen(buf), add = strlen(utf8);
    if (have + add + 1 >= size)
        return;
    memcpy(buf + have, utf8, add + 1);
}

void CL_AvfxSurfaceVolumes_MouseEvent(int x, int y)
{
    if (!s_sv.initialized || !s_sv.editor_open)
        return;
    s_sv.cursor_x = clampi_(x, 0, r_config.width - 1);
    s_sv.cursor_y = clampi_(y, 0, r_config.height - 1);

    if (s_modal_scroll_drag) {
        if (Key_IsDown(K_MOUSE1)) {
            sv_modal_scroll_from_cursor_(s_sv.cursor_y);
            return;
        }
        s_modal_scroll_drag = false;
    }

    /* Ask the input layer instead of trusting a flag: if a release was ever
     * consumed elsewhere, the next motion clears the latch and the editor keeps
     * working, instead of going permanently dead. */
    if (s_slider_act >= 0) {
        if (Key_IsDown(K_MOUSE1)) {
            sv_slider_set_(s_slider_act, s_sv.cursor_x);
            return;
        }
        s_slider_act = -1;
    }
    if ((s_drag_move || s_drag_resize) && !Key_IsDown(K_MOUSE1)) {
        s_drag_move = false;
        s_drag_resize = 0;
    }
    if (s_drag_move) {
        s_panel_x = s_sv.cursor_x - s_drag_dx;
        s_panel_y = s_sv.cursor_y - s_drag_dy;
        if (s_panel_x < 0) s_panel_x = 0;
        if (s_panel_y < 0) s_panel_y = 0;
        return;
    }
    if (s_drag_resize) {
        if (s_drag_resize & 1)
            s_panel_w = s_sv.cursor_x - s_panel_x + 4;
        if (s_drag_resize & 2)
            s_panel_h = s_sv.cursor_y - s_panel_y + 4;
        return;
    }

    if (s_sv.painting && s_sv.mode == Q2SV_MODE_PAINT
        && !sv_hit_box_(s_sv.cursor_x, s_sv.cursor_y))
        sv_paint_at_(s_sv.cursor_x, s_sv.cursor_y);
}

/* ================================================================== */
/* Save / revert                                                      */
/* ================================================================== */

static void sv_do_save_(void)
{
    if (!s_sv.doc_loaded || !s_sv.id.valid) {
        sv_refuse_("Surface Volumes: no active map.",
                   "Объёмный пар и дым: нет активной карты.");
        return;
    }
    /* Save = write THIS map's working copy, full stop.  It is what comes back
     * the next time this mod+map is entered.  Presets are a separate act: when
     * the player saves an AVFX user preset, the preset owner captures the
     * current working copy into that preset automatically. */
    s_sv.doc.dirty = true;               /* force the write even when clean */
    sv_save_local_();
    if (!s_sv.doc.dirty)
        SCR_CenterPrint(L_("Saved. The steam on this map returns next visit.",
                           "Сохранено. Пар и дым этой карты вернутся при "
                           "следующем заходе."), false);
    else
        SCR_CenterPrint(L_("Save deferred: the current shapes are still being accepted, or the config write barrier is active.",
                           "Сохранение отложено: текущие формы ещё принимаются рендерером либо включён барьер записи."),
                        false);
}

static void sv_do_revert_(void)
{
    s_load_failed = false;              /* explicit action: a controlled retry */
    sv_doc_load_();
    if (s_sv.doc_loaded)
        sv_resolve_generation_();
    SCR_CenterPrint(L_("Reverted to the last save.",
                       "Возврат к последнему сохранению."), false);
}

/* ================================================================== */
/* Commands                                                           */
/* ================================================================== */

static void sv_editor_f(void)
{
    if (s_sv.editor_open)
        sv_editor_close_();
    else
        sv_editor_open_();
}

static void sv_save_f(void)   { sv_do_save_(); }
static void sv_revert_f(void) { sv_do_revert_(); }

static void sv_clear_map_f(void)
{
    sv_register_cvars_();
    sv_clear_current_map_apply_();
}

static void sv_clear_all_f(void)
{
    sv_register_cvars_();
    if (Cmd_Argc() < 2 || Q_stricmp(Cmd_Argv(1), "confirm")) {
        int cmaps;
        uint32_t cregions, cpoints;
        sv_ds_ensure_();
        sv_ds_fill_counts_();
        sv_ds_totals_(&cmaps, &cregions, &cpoints);
        Com_Printf("avfx_surface_volumes_clear_all_maps confirm\n"
                   "  Replaces the COMPLETE active Surface Volumes dataset "
                   "with an empty one:\n"
                   "  %d maps, %u areas, %u points.  The shape library and "
                   "preset slots are kept.\n"
                   "  One rollback is offered until the next dataset "
                   "change.\n", cmaps, cregions, cpoints);
        return;
    }
    const char *why = NULL;
    if (sv_clear_all_maps_(&why))
        Com_SubsystemPrintf(PRINT_ALL, PRINT_SUBSYSTEM_AVFX_SURFACE_VOLUMES, "cleared on all maps (undo with "
                   "avfx_surface_volumes_clear_all_maps_undo).\n");
    else
        Com_SubsystemPrintf(PRINT_ALL, PRINT_SUBSYSTEM_AVFX_SURFACE_VOLUMES, "nothing was cleared (%s).\n",
                   why ? why : "unknown reason");
}

static void sv_clear_all_undo_f(void)
{
    sv_register_cvars_();
    const char *why = NULL;
    if (sv_clear_all_maps_undo_(&why))
        Com_SubsystemPrintf(PRINT_ALL, PRINT_SUBSYSTEM_AVFX_SURFACE_VOLUMES, "the all-map clear was undone.\n");
    else
        Com_SubsystemPrintf(PRINT_ALL, PRINT_SUBSYSTEM_AVFX_SURFACE_VOLUMES, "rollback unavailable (%s).\n",
                   why ? why : "unknown reason");
}

static const char *sv_owner_name_(q2sv_owner_t o)
{
    switch (o) {
    case Q2SV_OWNER_SHIPPED:            return "shipped";
    case Q2SV_OWNER_USER_MOD:           return "user/mod";
    case Q2SV_OWNER_USER_GLOBAL:        return "user/global";
    case Q2SV_OWNER_USER_MUSIC_MOD:     return "user/music_mod";
    case Q2SV_OWNER_USER_MUSIC_GLOBAL:  return "user/music_global";
    default:                            return "none";
    }
}

static void sv_info_f(void)
{
    r_avfx_sv_info_t gpu;
    char hex[65];
    int region_detail;

    sv_register_cvars_();
    memset(&gpu, 0, sizeof(gpu));
    R_AvfxSurfaceVolumes_Info(&gpu);
    region_detail = Cmd_Argc() > 1 ? atoi(Cmd_Argv(1)) : 0;
    region_detail = clampi_(region_detail, 0, 64);
    sv_hex_(s_sv.doc_sha256, 32, hex);

    Com_Printf("AVFX surface volumes\n");
    Com_Printf("  master/avfx        %d / %d\n",
               sv_master->integer, CL_AVFX_MasterEnabled() ? 1 : 0);
    Com_Printf("  lod                %d (0=off, 1..3=distance)\n",
               clampi_(sv_lod->integer, 0, 3));
    Com_Printf("  quality/per-shape   %d / density %.2f   lobes/shape %d\n",
               clampi_((int)lroundf(sv_quality->value), 0, 3),
               clampf_(sv_gpu_budget->value, 0.10f, 4.00f),
               clampi_(sv_max_lobes->integer, 64, 8192));
    Com_Printf("  identity           mod=%s map=%s bsp=%08x\n",
               s_sv.id.mod, s_sv.id.map, s_sv.id.checksum);
    Com_Printf("  bundle             %s slot %d shipped=%s refs=%d\n",
               sv_owner_name_(s_sv.owner), s_sv.owner_slot,
               s_sv.owner_shipped[0] ? s_sv.owner_shipped : "-", s_sv.num_refs);
    {
        int cmaps;
        uint32_t cregions, cpoints;
        sv_ds_ensure_();
        sv_ds_totals_(&cmaps, &cregions, &cpoints);
        Com_Printf("  dataset            %s: owner=%s slot=%d epoch=%u seq=%u "
                   "maps=%d regions=%u points=%u%s%s\n",
                   s_ds.corrupt ? "CORRUPT (fail-closed)"
                                : (s_ds.loaded ? "loaded" : "none"),
                   sv_owner_name_(s_ds.owner), s_ds.slot, s_ds.epoch, s_ds.seq,
                   cmaps, cregions, cpoints,
                   s_ds.overflow ? " OVERFLOW" : "",
                   s_clear_undo_valid ? "  [all-map clear undo available]" : "");
    }
    Com_Printf("  sidecar            generation %u sha256 %s\n",
               s_sv.doc_generation, hex);
    Com_Printf("  document           %s regions=%d points=%d rev=%u %s\n",
               s_sv.doc_loaded ? "loaded" : "none",
               s_sv.doc.num_regions, s_sv.doc.num_points, s_sv.doc.revision,
               s_sv.doc.dirty ? "MODIFIED" : "saved");
    Com_Printf("  resolved           %s generation=%u regions=%d sources=%d\n",
               s_sv.res_valid ? "valid" : "none", s_sv.res_generation,
               s_sv.res_num_regions, s_sv.res_num_sources);
    Com_Printf("  parse failures     %u   saves ok/failed %u/%u   "
               "retries blocked %u\n",
               s_sv.parse_failures, s_sv.saves_ok, s_sv.saves_failed,
               s_retries_blocked + gpu.retries_blocked);
    Com_Printf("  editor             %s mode=%s tool=%s selected=%d\n",
               s_sv.editor_open ? "open" : "closed",
               s_sv.mode == Q2SV_MODE_PAINT ? "paint" : "navigate",
               s_sv.tool == Q2SV_TOOL_ADD ? "add" : "erase", s_sv.selected);

    /* The renderer half.  These are OBSERVED counters, not cvar echoes: each
     * one is written by the code path it claims ran (Diagnostic = observed
     * work, PO 2026-08-05). */
    Com_Printf("  backend            %s\n", gpu.backend_es ? "GLES/ANGLE" : "desktop GL");
    Com_Printf("  program            %u (from_binary=%d)\n",
               (unsigned)gpu.program, gpu.from_binary);
    Com_Printf("  noise / lobes tex  %u (%d^3) / %u\n",
               (unsigned)gpu.noise_tex, gpu.noise_dim, (unsigned)gpu.lobe_tex);
    Com_Printf("  resident           generation=%u identity=%08x lobes=%d "
               "regions=%d\n",
               gpu.resident_generation, gpu.resident_identity,
               gpu.total_lobes, gpu.candidate_regions);
    Com_Printf("  last frame         visible %d/%d lobes, %d regions "
               "(starved %d), %.0f px, %d draws\n",
               gpu.visible_lobes, gpu.total_lobes, gpu.visible_regions,
               gpu.starved_regions, gpu.projected_pixels, gpu.draw_calls);
    Com_Printf("  cost               cpu %u us   gpu %u us   upload %u bytes\n",
               gpu.cpu_us, gpu.gpu_us, gpu.upload_bytes);
    Com_Printf("  drawn since prep   frames %u   peak visible lobes %d\n",
               gpu.frames_drawn, gpu.peak_visible_lobes);
    Com_Printf("  reflections        draws %u  steps %u  full lobes %u\n",
               gpu.secondary_draws, gpu.secondary_steps,
               gpu.secondary_lobes);
    Com_Printf("  capture scissor    region tests %u  rejected %d  clip %d\n",
               gpu.capture_scissor_tests, gpu.cull_scissor,
               gpu.cull_capture_clip);
    Com_Printf("  capture sources    groups %u/%u  lobes %u/%u  rejected %u  empty %u\n",
               gpu.capture_source_rejects, gpu.capture_source_tests,
               gpu.capture_submitted_lobes, gpu.capture_candidate_lobes,
               gpu.capture_lobes_rejected, gpu.capture_empty_draws);
    /* Short stable row for the WGL/EGL harness; never depend on wrapped human
     * prose when proving that each sky/world pair selected and uploaded once. */
    Com_Printf("SVCOLD|loaded=%d|regions=%d|points=%d|sources=%d|resident=%d"
               "|armed=%d|draws=%u|lobes=%d|px=%.0f\n",
               s_sv.doc_loaded ? 1 : 0, s_sv.doc.num_regions,
               s_sv.doc.num_points, s_sv.res_num_sources,
               sv_current_render_status_() == R_AVFX_SV_GENERATION_RESIDENT
                   ? 1 : 0,
               gpu.draw_armed ? 1 : 0, gpu.frames_drawn,
               gpu.visible_lobes, gpu.projected_pixels);
    Com_Printf("SVSKY|s=%d|d=%u/%u|m=%u/%u|x=%u|ds=%u/%u|ms=%u/%u\n",
               gpu.sky_exit_sources,
               gpu.direct_sky_draws, gpu.direct_world_draws,
               gpu.mirror_sky_draws, gpu.mirror_world_draws,
               gpu.sky_pair_mismatches,
               gpu.direct_split_selections, gpu.direct_split_uploads,
               gpu.mirror_split_selections, gpu.mirror_split_uploads);
    Com_Printf("SVSKYGATE|c=%u|w=%u|t=%u|a=%u|f=%u|z=%u"
               "|mc=%u|mw=%u|mt=%u|ma=%u|mz=%u\n",
               gpu.sky_gate_calls, gpu.sky_gate_wanted, gpu.sky_gate_target,
               gpu.sky_gate_alive, gpu.sky_gate_fwdvis, gpu.sky_gate_nosubmit,
               gpu.msky_gate_calls, gpu.msky_gate_wanted, gpu.msky_gate_target,
               gpu.msky_gate_alive, gpu.msky_gate_nosubmit);
    Com_Printf("  gpu timing         %s (%u results)\n",
               gpu.timer_results ? "async timer" : "unavailable - pixel budget only",
               gpu.timer_results);
    Com_Printf("  regions culled     frustum %d  pvs %d  area %d  budget %d\n",
               gpu.cull_frustum, gpu.cull_pvs, gpu.cull_area, gpu.cull_budget);
    Com_Printf("  preparation        requests=%u run=%u\n",
               gpu.prepare_requests, gpu.prepares_run);
    Com_Printf("  draw armed         %d%s%s\n", gpu.draw_armed ? 1 : 0,
               gpu.draw_armed ? "" : "  reason: ",
               gpu.draw_armed ? "" : (gpu.not_armed_reason ? gpu.not_armed_reason : "unknown"));
    Com_Printf("  failure            %s\n",
               gpu.fail_reason ? gpu.fail_reason
                                : (s_sv.last_error ? s_sv.last_error : "none"));
    for (int i = 0; i < region_detail; i++) {
        r_avfx_sv_region_info_t ri;
        if (!R_AvfxSurfaceVolumes_RegionInfo(i, &ri))
            continue;
        /* Compact on purpose: the in-game console hard-wraps long lines, which
         * would split a 64-bit hash and make the regression parser lie. */
        Com_Printf("SVRI|%d|%08x|%016llx|%d|%d|%d|%.6g|%.6g|%d|%.6g|%.6g\n",
                   i, ri.seed, (unsigned long long)ri.candidate_hash,
                   ri.candidate_lobes, ri.first_frame_sampled ? 1 : 0,
                   ri.first_drawn_lobes, ri.first_optical_weight,
                   ri.first_lod_fade, ri.drawn_lobes, ri.optical_weight,
                   ri.lod_fade);
    }
}

/* ================================================================== */
/* In-binary asserting fixture                                        */
/* ================================================================== */

/* A harness that only PRINTS is not a test (Hard Rule #46).  Every case below
 * ASSERTS, its name is checked against what it actually exercised, and the
 * command ends with one machine-readable result line so a runner can fail on
 * it without reading prose. */

static int s_fx_cases, s_fx_failed;

static void fx_(bool ok, const char *name)
{
    s_fx_cases++;
    if (!ok)
        s_fx_failed++;
    Com_Printf("SV_FIXTURE|%s|%s\n", ok ? "PASS" : "FAIL", name);
}

static void fx_build_doc_(q2sv_doc_t *d)
{
    memset(d, 0, sizeof(*d));
    sv_reserve_regions_(d, 2);
    sv_reserve_points_(d, 5);
    for (int i = 0; i < 2; i++) {
        sv_region_defaults_(&d->regions[i], i);
        d->regions[i].first_point = i * 2;
        d->regions[i].num_points = 2;
        d->regions[i].f[Q2SV_F_OPACITY] = 0.25f + 0.1f * i;
        d->regions[i].f[Q2SV_F_PLUME_HEIGHT] = 120.0f + i;
    }
    d->num_regions = 2;
    for (int i = 0; i < 4; i++) {
        d->points[i].bsp_face = i + 3;
        d->points[i].u = 1.5f * i;
        d->points[i].v = -2.25f * i;
    }
    d->num_points = 4;
    d->revision = 1;
}

static unsigned char *fx_bytes_(const q2sv_doc_t *d, const q2sv_identity_t *id,
                                uint32_t gen, size_t *len)
{
    unsigned char *b = sv_serialize_(d, id, gen, len);
    if (b)
        Q2PROX_CfgSha256Raw(b + Q2SV_HEADER_BYTES, *len - Q2SV_HEADER_BYTES,
                            b + 96);
    return b;
}

static bool fx_rejects_(unsigned char *b, size_t len, const q2sv_identity_t *id,
                        uint32_t gen)
{
    q2sv_doc_t out;
    const char *why = NULL;
    bool ok = sv_parse_(b, len, id, gen, NULL, &out, &why);
    if (ok)
        sv_doc_free_(&out);
    return !ok;
}

static void fx_container_(const q2sv_identity_t *id)
{
    q2sv_doc_t d, back;
    size_t len = 0;
    unsigned char *b;
    const char *why = NULL;

    fx_build_doc_(&d);
    b = fx_bytes_(&d, id, 7, &len);
    if (!b) {
        fx_(false, "serialize");
        sv_doc_free_(&d);
        return;
    }
    fx_(len == sv_serialized_size_(&d), "serialize-size-matches-formula");

    /* round trip */
    if (sv_parse_(b, len, id, 7, b + 96, &back, &why)) {
        bool same = back.num_regions == d.num_regions
                 && back.num_points == d.num_points;
        for (int i = 0; same && i < d.num_regions; i++) {
            same = back.regions[i].direction == d.regions[i].direction
                && back.regions[i].seed == d.regions[i].seed
                && back.regions[i].first_point == d.regions[i].first_point
                && back.regions[i].num_points == d.regions[i].num_points
                && !strcmp(back.regions[i].name, d.regions[i].name);
            for (int k = 0; same && k < Q2SV_FIELD_COUNT; k++)
                same = back.regions[i].f[k] == d.regions[i].f[k];
        }
        for (int i = 0; same && i < d.num_points; i++)
            same = back.points[i].bsp_face == d.points[i].bsp_face
                && back.points[i].u == d.points[i].u
                && back.points[i].v == d.points[i].v;
        fx_(same, "round-trip-is-exact");
        sv_doc_free_(&back);
    } else {
        fx_(false, "round-trip-is-exact");
    }

    /* hash mismatch */
    b[Q2SV_HEADER_BYTES + 8] ^= 0xff;
    fx_(fx_rejects_(b, len, id, 7), "payload-hash-mismatch-rejected");
    b[Q2SV_HEADER_BYTES + 8] ^= 0xff;

    /* wrong map */
    {
        q2sv_identity_t other = *id;
        Q_strlcpy(other.map, "someothermap", sizeof(other.map));
        fx_(fx_rejects_(b, len, &other, 7), "wrong-map-rejected");
        other = *id;
        other.checksum ^= 0x1234u;
        fx_(fx_rejects_(b, len, &other, 7), "wrong-bsp-checksum-rejected");
    }

    /* wrong generation */
    fx_(fx_rejects_(b, len, id, 8), "generation-mismatch-rejected");

    /* declared size lie */
    wr_u32_(b + 12, (uint32_t)len + 1);
    fx_(fx_rejects_(b, len, id, 7), "declared-size-lie-rejected");
    wr_u32_(b + 12, (uint32_t)len);

    /* unknown required chunk */
    wr_u32_(b + Q2SV_HEADER_BYTES, MakeRawLong('X', 'X', 'X', 'X'));
    fx_(fx_rejects_(b, len, id, 7), "unknown-required-chunk-rejected");
    wr_u32_(b + Q2SV_HEADER_BYTES, Q2SV_CHUNK_RGNS);

    /* duplicate chunk id */
    {
        size_t pnts_off = Q2SV_HEADER_BYTES + 8
                        + (size_t)d.num_regions * Q2SV_REGION_BYTES;
        wr_u32_(b + pnts_off, Q2SV_CHUNK_RGNS);
        fx_(fx_rejects_(b, len, id, 7), "duplicate-chunk-rejected");
        wr_u32_(b + pnts_off, Q2SV_CHUNK_PNTS);
    }

    /* region point range out of the pool */
    wr_u32_(b + Q2SV_HEADER_BYTES + 8 + 12, 999999u);
    fx_(fx_rejects_(b, len, id, 7), "region-point-range-rejected");
    wr_u32_(b + Q2SV_HEADER_BYTES + 8 + 12, (uint32_t)d.regions[0].num_points);

    /* non-finite region value */
    {
        uint32_t nan_bits = 0x7fc00000u;
        uint32_t keep = rd_u32_(b + Q2SV_HEADER_BYTES + 8 + 16);
        wr_u32_(b + Q2SV_HEADER_BYTES + 8 + 16, nan_bits);
        fx_(fx_rejects_(b, len, id, 7), "non-finite-value-rejected");
        wr_u32_(b + Q2SV_HEADER_BYTES + 8 + 16, keep);
    }

    /* reserved byte must stay zero */
    b[Q2SV_HEADER_BYTES + 8 + 3] = 1;
    fx_(fx_rejects_(b, len, id, 7), "reserved-region-byte-rejected");
    b[Q2SV_HEADER_BYTES + 8 + 3] = 0;

    /* path separator in an identifier */
    b[64] = '.';
    b[65] = '.';
    b[66] = '/';
    fx_(fx_rejects_(b, len, id, 7), "path-separator-in-identifier-rejected");
    Q_strlcpy((char *)(b + 64), id->map, 32);

    /* truncated file */
    fx_(fx_rejects_(b, Q2SV_HEADER_BYTES / 2, id, 7), "truncated-file-rejected");

    /* region count over the cap */
    wr_u32_(b + 24, Q2SV_MAX_REGIONS + 1u);
    fx_(fx_rejects_(b, len, id, 7), "region-cap-rejected");
    wr_u32_(b + 24, (uint32_t)d.num_regions);

    free(b);
    sv_doc_free_(&d);
}

static void fx_clamp_(void)
{
    q2sv_region_t r;
    bool ok = true;

    sv_region_defaults_(&r, 0);
    for (int i = 0; i < Q2SV_FIELD_COUNT; i++)
        r.f[i] = (i & 1) ? 1.0e9f : -1.0e9f;
    r.direction = 99;
    r.seed = 0;
    sv_clamp_region_(&r);
    for (int i = 0; i < Q2SV_FIELD_COUNT; i++)
        if (r.f[i] < q2sv_field_table[i].lo || r.f[i] > q2sv_field_table[i].hi)
            ok = false;
    fx_(ok, "clamp-brings-every-field-into-range");
    fx_(r.direction < Q2SV_DIR_COUNT, "clamp-bounds-direction");
    fx_(r.seed != 0, "clamp-forces-a-non-zero-seed");
    fx_(sizeof(q2sv_field_table) / sizeof(q2sv_field_table[0]) == Q2SV_FIELD_COUNT,
        "field-table-covers-every-field");
}

static void fx_reference_(void)
{
    q2sv_ref_t a, b;
    char line[192];

    memset(&a, 0, sizeof(a));
    Q_strlcpy(a.mod, "baseq2", sizeof(a.mod));
    Q_strlcpy(a.map, "q2dm1", sizeof(a.map));
    a.checksum = 0xdeadbeefu;
    a.generation = 42;
    for (int i = 0; i < 32; i++)
        a.sha256[i] = (unsigned char)(i * 7 + 1);
    sv_ref_format_(&a, line, sizeof(line));
    fx_(!strncmp(line, "// q2sv ", 8), "reference-is-a-comment-not-a-command");
    fx_(sv_ref_parse_(line, &b)
        && b.checksum == a.checksum && b.generation == a.generation
        && !strcmp(b.mod, a.mod) && !strcmp(b.map, a.map)
        && !memcmp(b.sha256, a.sha256, 32), "reference-round-trip");
    fx_(!sv_ref_parse_("// q2sv baseq2 ../evil deadbeef 1 00", &b),
        "reference-with-a-path-separator-rejected");
    fx_(!sv_ref_parse_("// q2sv baseq2 q2dm1 deadbeef 0 "
                       "0000000000000000000000000000000000000000000000000000000000000000",
                       &b), "reference-with-generation-zero-rejected");
}

/* The save transaction, with a real file and a real injected failure at every
 * stage.  After each injected failure the previously published generation must
 * still be byte-identical — that is the property, not "the function returned
 * false". */
static void fx_transaction_(const q2sv_identity_t *id)
{
    q2sv_doc_t d;
    unsigned char sha_a[32], sha_b[32];
    const char *why = NULL;
    char rel[Q2SV_PATH_MAX], os[MAX_OSPATH];
    size_t good_len = 0;
    unsigned char *good = NULL;

    fx_build_doc_(&d);
    /* The path-identity trap (2026-08-14): a rel path must never truncate.
     * Slot-99 fixture paths exceed the old 64-byte MAX_QPATH; with silent
     * truncation "<rel>.tmp" collapsed onto "<rel>" and the transaction's
     * failure cleanup DELETED the primary.  The builder now fails closed. */
    {
        char full[Q2SV_PATH_MAX], small[64];
        sv_sidecar_path_(Q2SV_OWNER_USER_MOD, 99, NULL, id, 1,
                         full, sizeof(full));
        size_t n = strlen(full), e = strlen(Q2SV_EXT);
        fx_(n > e && !strcmp(full + n - e, Q2SV_EXT),
            "sidecar-path-keeps-its-exact-extension");
        sv_sidecar_path_(Q2SV_OWNER_USER_MOD, 99, NULL, id, 1,
                         small, sizeof(small));
        fx_(small[0] == 0, "sidecar-path-overflow-fails-closed");
    }
    /* slot 99 is a FIXTURE slot: no product path ever writes there. */
    if (!sv_write_sidecar_(&d, id, Q2SV_OWNER_USER_MOD, 99, NULL, 1, sha_a, &why)) {
        fx_(false, "transaction-baseline-publish");
        sv_doc_free_(&d);
        return;
    }
    fx_(true, "transaction-baseline-publish");

    sv_sidecar_path_(Q2SV_OWNER_USER_MOD, 99, NULL, id, 1, rel, sizeof(rel));
    good = sv_read_file_(rel, Q2SV_OWNER_USER_MOD, &good_len);
    fx_(good != NULL && good_len > Q2SV_HEADER_BYTES,
        "transaction-published-a-readable-file");
    Q_snprintf(os, sizeof(os), "%s/%s.tmp", fs_gamedir, rel);

    static const char *const names[5] = {
        "inject-temp-create-keeps-the-old-generation",
        "inject-short-write-keeps-the-old-generation",
        "inject-close-failure-keeps-the-old-generation",
        "inject-readback-mismatch-keeps-the-old-generation",
        "inject-atomic-publish-keeps-the-old-generation",
    };
    for (int stage = 1; stage <= 5; stage++) {
        size_t now_len = 0;
        unsigned char *now;
        d.regions[0].f[Q2SV_F_OPACITY] = 0.9f;   /* a DIFFERENT candidate */
        s_sv_save_fail_stage = stage;
        bool wrote = sv_write_sidecar_(&d, id, Q2SV_OWNER_USER_MOD, 99, NULL,
                                       1, sha_b, &why);
        s_sv_save_fail_stage = 0;
        now = sv_read_file_(rel, Q2SV_OWNER_USER_MOD, &now_len);
        bool intact = !wrote && good && now && now_len == good_len
                   && !memcmp(now, good, good_len);
        fx_(intact, names[stage - 1]);
        if (!intact) {
            /* Name the exact link that broke: a bare FAIL hides whether the
             * injection fired, the write survived, or the primary changed. */
            void *probe = NULL;
            int probe_ret = FS_LoadFileEx(rel, &probe,
                                          FS_TYPE_REAL | FS_PATH_GAME,
                                          TAG_FILESYSTEM);
            if (probe)
                FS_FreeFile(probe);
            char rel_os[MAX_OSPATH];
            Q_snprintf(rel_os, sizeof(rel_os), "%s/%s", fs_gamedir, rel);
            FILE *osf = fopen(rel_os, "rb");
            if (osf)
                fclose(osf);
            Com_Printf("SV_FIXTURE|DETAIL|stage=%d wrote=%d why=%s good=%u "
                       "now=%u same=%d fsload=%d osfile=%d\n", stage,
                       wrote ? 1 : 0, why ? why : "-", (unsigned)good_len,
                       (unsigned)now_len,
                       (good && now && now_len == good_len)
                           ? !memcmp(now, good, good_len) : -1,
                       probe_ret, osf ? 1 : 0);
        }
        if (now)
            free(now);
        /* The candidate temp must never survive a failed transaction: a leftover
         * `.tmp` is what a later run would mistake for a valid generation. */
        {
            FILE *leftover = fopen(os, "rb");
            if (leftover)
                fclose(leftover);
            fx_(leftover == NULL, "inject-leaves-no-temporary-behind");
        }
    }

    /* A clean second write publishes the NEW bytes. */
    if (sv_write_sidecar_(&d, id, Q2SV_OWNER_USER_MOD, 99, NULL, 2, sha_b, &why)) {
        size_t n2 = 0;
        char rel2[Q2SV_PATH_MAX];
        sv_sidecar_path_(Q2SV_OWNER_USER_MOD, 99, NULL, id, 2, rel2, sizeof(rel2));
        unsigned char *b2 = sv_read_file_(rel2, Q2SV_OWNER_USER_MOD, &n2);
        fx_(b2 != NULL && n2 == good_len && memcmp(b2, good, good_len) != 0,
            "clean-write-publishes-the-new-generation");
        if (b2)
            free(b2);
        FS_RemoveFileEx(rel2, FS_TYPE_REAL | FS_PATH_GAME);
    } else {
        fx_(false, "clean-write-publishes-the-new-generation");
    }

    if (good)
        free(good);
    FS_RemoveFileEx(rel, FS_TYPE_REAL | FS_PATH_GAME);
    sv_doc_free_(&d);
}

/* Every preset owner must round-trip through its own filesystem root.  This
 * catches both missing music routes and the much subtler global-in-current-mod
 * failure which a baseq2-only smoke cannot expose. */
static void fx_owner_routes_(const q2sv_identity_t *id)
{
    static const struct {
        q2sv_owner_t owner;
        const char *prefix;
        const char *name;
        unsigned path_flags;
    } cases[] = {
        { Q2SV_OWNER_USER_MOD,          Q2SV_DIR "user/mod/99/",
          "owner-route-user-mod",          FS_PATH_GAME },
        { Q2SV_OWNER_USER_GLOBAL,       Q2SV_DIR "user/global/99/",
          "owner-route-user-global",       FS_PATH_BASE },
        { Q2SV_OWNER_USER_MUSIC_MOD,    Q2SV_DIR "user/music_mod/99/",
          "owner-route-user-music-mod",    FS_PATH_GAME },
        { Q2SV_OWNER_USER_MUSIC_GLOBAL, Q2SV_DIR "user/music_global/99/",
          "owner-route-user-music-global", FS_PATH_BASE },
    };
    q2sv_doc_t d;

    fx_build_doc_(&d);
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        char rel[Q2SV_PATH_MAX];
        unsigned char sha[32];
        unsigned char *raw;
        size_t len = 0;
        const char *why = NULL;
        bool wrote;

        sv_sidecar_path_(cases[i].owner, 99, NULL, id, 77,
                         rel, sizeof(rel));
        fx_(!strncmp(rel, cases[i].prefix, strlen(cases[i].prefix)),
            cases[i].name);
        fx_(sv_owner_path_flags_(cases[i].owner) == cases[i].path_flags,
            cases[i].path_flags == FS_PATH_BASE
                ? "owner-route-uses-baseq2" : "owner-route-uses-current-mod");
        wrote = sv_write_sidecar_(&d, id, cases[i].owner, 99, NULL, 77,
                                  sha, &why);
        raw = wrote ? sv_read_file_(rel, cases[i].owner, &len) : NULL;
        fx_(raw != NULL && len > Q2SV_HEADER_BYTES,
            "owner-route-byte-roundtrip");
        if (raw)
            free(raw);
        FS_RemoveFileEx(rel, cases[i].path_flags);
    }
    sv_doc_free_(&d);
}

/* LIVE-MAP fixture: build a deterministic document from the real topology of
 * the loaded map, so the whole activation path — resolve, publish, named
 * preparation, drawable predicate — can be asserted without a human painting
 * anything.  It touches only in-memory state; nothing is written. */
static void fx_map_(void)
{
    const q2px_surface_topology_t *topo;
    int region, added = 0;

    if (cls.state != ca_active || !cl.bsp) {
        fx_(false, "map-fixture-needs-an-active-map");
        return;
    }
    if (!sv_resolve_identity_(&s_sv.id)) {
        fx_(false, "map-fixture-resolves-the-identity");
        return;
    }
    fx_(true, "map-fixture-resolves-the-identity");

    topo = Q2PX_SurfaceTopology_Ensure(cl.bsp, "surface volumes fixture");
    if (!topo || topo->num_faces <= 0) {
        fx_(false, "map-fixture-has-topology");
        return;
    }
    fx_(true, "map-fixture-has-topology");

    sv_doc_clear_();
    s_sv.doc_loaded = true;
    s_sv.doc.revision = 1;
    region = sv_region_add_();
    if (region < 0) {
        fx_(false, "map-fixture-creates-a-region");
        return;
    }
    s_sv.selected = region;
    fx_(true, "map-fixture-creates-a-region");

    /* Mark floor faces IN FRONT of the current view.  Marking everything around
     * the spawn produced a region that was genuinely off-screen, so the run
     * reported "0 visible lobes" for a correct pass — a test artifact, not a
     * defect.  The fixture therefore authors where the camera is looking. */
    vec3_t fwd, right, up;
    AngleVectors(cl.refdef.viewangles, fwd, right, up);

    /* Deathmatch spawns are random, so a single fixed cone occasionally found
     * nothing at all and the run reported a product failure for a test that had
     * marked zero faces.  Widen the search until real, VISIBLE floor is found;
     * line of sight is never relaxed, because a floor beyond a wall is
     * something the pass is right to cull. */
    static const struct { float min_dot, max_dist; } passes[3] = {
        { 0.35f, 1024.0f }, { 0.00f, 1536.0f }, { -1.01f, 2048.0f }
    };
    for (int pass = 0; pass < 3 && added == 0; pass++)
    for (int i = 0; i < topo->num_faces && added < 24; i++) {
        const q2px_topo_face_t *f = &topo->faces[i];
        vec3_t origin, T, B, rel, to_face;
        q2sv_point_t pt;
        float dist;

        if (f->normal[2] < 0.7f)              /* floors and gentle slopes */
            continue;
        VectorSubtract(f->center, cl.refdef.vieworg, to_face);
        dist = VectorLength(to_face);
        if (dist < 32.0f || dist > passes[pass].max_dist)
            continue;
        if (DotProduct(to_face, fwd) / dist < passes[pass].min_dot)
            continue;                          /* behind or far off the view axis */
        {
            /* "In front" is not "visible": a floor beyond a wall is correctly
             * culled by PVS, and marking one would make this fixture assert
             * something the product is right to refuse.  Require real
             * line of sight from the eye. */
            trace_t tr;
            vec3_t probe;
            VectorMA(f->center, 8.0f, f->normal, probe);
            CL_Trace(&tr, cl.refdef.vieworg, probe, vec3_origin, vec3_origin,
                     MASK_SOLID);
            if (tr.fraction < 0.99f)
                continue;
        }
        Q2PX_SurfaceTopology_FaceBasis(topo, i, origin, T, B);
        VectorSubtract(f->center, origin, rel);
        pt.bsp_face = f->bsp_face_index;
        pt.u = DotProduct(rel, T);
        pt.v = DotProduct(rel, B);
        if (sv_region_insert_point_(region, &pt))
            added++;
    }
    fx_(added > 0, "map-fixture-marks-real-floor-faces");
    Com_Printf("SV_FIXTURE_NOTE|marked %d source points on %s\n",
               added, s_sv.id.map);

    fx_(sv_resolve_generation_(), "map-fixture-resolves-a-generation");
    fx_(s_sv.res_valid && s_sv.res_num_regions == 1,
        "map-fixture-publishes-exactly-one-region");
    fx_(s_sv.res_num_sources == added,
        "map-fixture-publishes-every-marked-source");
    for (int i = 0; i < s_sv.res_num_sources; i++)
        if (!(s_sv.res_sources[i].clearance > 0.0f)) {
            fx_(false, "map-fixture-resolves-a-positive-clearance");
            return;
        }
    fx_(s_sv.res_num_sources > 0, "map-fixture-resolves-a-positive-clearance");

    /* The PO's round-3 defect, asserted at its root: a slider is a SCALAR edit.
     * It may not advance the structural generation, because the structural
     * generation is what schedules candidates and — before this fix — the
     * VISIBLE preparation whose loading pass flashed on every slider motion. */
    {
        uint32_t sr0 = s_sv.doc.struct_revision;
        uint32_t g0  = s_sv.res_generation;
        uint32_t p0  = s_sv.res_params_generation;

        s_sv.doc.regions[0].f[Q2SV_F_OPACITY] = 0.31f;
        sv_doc_touch_();
        fx_(s_sv.doc.struct_revision == sr0, "a-slider-edit-is-not-structural");
        sv_update_region_scalars_();
        fx_(s_sv.res_generation == g0,
            "scalar-edit-keeps-the-structural-generation");
        fx_(s_sv.res_params_generation == p0 + 1,
            "scalar-edit-republishes-only-the-params");
        fx_(s_sv.res_regions[0].opacity > 0.30f
            && s_sv.res_regions[0].opacity < 0.32f,
            "scalar-edit-reaches-the-published-region");

        q2sv_point_t pt = s_sv.doc.points[s_sv.doc.regions[0].first_point];
        pt.u += 24.0f;
        sv_region_insert_point_(0, &pt);
        fx_(s_sv.doc.struct_revision != sr0, "a-point-edit-is-structural");
        fx_(sv_resolve_generation_() && s_sv.res_generation != g0,
            "structural-edit-advances-the-generation");
    }

    /* A library shape is a repeatable PLACEMENT template.  One placement is
     * one independent region/source and one undo step; it is never another
     * point silently appended to the previously selected region. */
    {
        int regions0 = s_sv.doc.num_regions;
        int points0 = s_sv.doc.num_points;
        q2sv_point_t pt = s_sv.doc.points[s_sv.doc.regions[0].first_point];
        q2sv_region_t *src = &s_sv.doc.regions[0];

        memset(&s_shape_stamp, 0, sizeof(s_shape_stamp));
        Q_strlcpy(s_shape_stamp.name, "fixture stamp",
                  sizeof(s_shape_stamp.name));
        s_shape_stamp.direction = src->direction;
        s_shape_stamp.seed = src->seed;
        memcpy(s_shape_stamp.f, src->f, sizeof(s_shape_stamp.f));
        s_shape_stamp_armed = true;
        pt.u += 64.0f;
        fx_(sv_shape_stamp_point_(&pt)
            && s_sv.doc.num_regions == regions0 + 1
            && s_sv.doc.num_points == points0 + 1
            && s_sv.doc.regions[regions0].num_points == 1,
            "shape-stamp-creates-an-independent-region");
        fx_(sv_undo_()
            && s_sv.doc.num_regions == regions0
            && s_sv.doc.num_points == points0,
            "shape-stamp-is-one-undo-step");
        s_shape_stamp_armed = false;
    }
}

/* Physical sky-exit fixture.  It publishes one fixture-owned REAL upward
 * source whose first BSP hit is sky, without touching the player's document,
 * undo or persistence state.  A second real floor under an ordinary ceiling
 * proves that the fix did not turn every solid into open air. */
/* variant: 0 = sky-exit source, 1 = ordinary-roof source (negative pixel
 * control), 2 = mixed (both in ONE region; only the SKY column may cross). */
static void fx_sky_(int variant)
{
    const q2px_surface_topology_t *topo;
    q2sv_identity_t fixture_id;
    q2sv_state_t state_before;
    vec3_t sky_pos = { 0.0f, 0.0f, 0.0f };
    vec3_t solid_pos = { 0.0f, 0.0f, 0.0f };
    float sky_clearance = 0.0f, solid_clearance = 0.0f;
    bool have_sky = false, have_solid = false;
    int sky_tf = -1, solid_tf = -1;
    const vec3_t up = { 0.0f, 0.0f, 1.0f };

    if (cls.state != ca_active || !cl.bsp) {
        fx_(false, "sky-fixture-needs-an-active-map");
        return;
    }
    /* A live renderer fixture is allowed only beside a settled, closed
     * authoring session.  It must never delay or interpose itself into a dirty
     * document's renderer-ACK/persistence transaction. */
    if (!s_sv.doc_loaded || s_sv.editor_open || s_sv.doc.dirty
        || s_sv.render_validation_required) {
        fx_(false, "sky-fixture-requires-a-clean-closed-authoring-session");
        return;
    }
    memcpy(&state_before, &s_sv, sizeof(state_before));
    memset(&fixture_id, 0, sizeof(fixture_id));
    if (!sv_resolve_identity_(&fixture_id)) {
        fx_(false, "sky-fixture-resolves-the-identity");
        return;
    }
    fx_(true, "sky-fixture-resolves-the-identity");
    topo = Q2PX_SurfaceTopology_Ensure(cl.bsp, "surface volumes sky fixture");
    if (!topo || topo->num_faces <= 0) {
        fx_(false, "sky-fixture-has-topology");
        return;
    }
    fx_(true, "sky-fixture-has-topology");

    /* The fallback is a real compatibility rule, not a guess local to this
     * feature.  Assert both accepted identities and an ordinary material. */
    {
        csurface_t flagged = { "fixture", SURF_SKY, 0 };
        csurface_t named = { "maps/sky1", 0, 0 };
        csurface_t solid = { "stone1", 0, 0 };
        csurface_t trailing = { "foo/sky/", 0, 0 };
        csurface_t boundary;
        memset(&boundary, 'x', sizeof(boundary));
        boundary.flags = boundary.value = 0;
        boundary.name[12] = 's';
        boundary.name[13] = 'k';
        boundary.name[14] = 'y';
        boundary.name[15] = '/';
        fx_(CL_AVFX_SurfaceIsSky(&flagged),
            "sky-classifier-accepts-SURF_SKY");
        fx_(CL_AVFX_SurfaceIsSky(&named),
            "sky-classifier-accepts-last-segment-sky-name");
        fx_(!CL_AVFX_SurfaceIsSky(&solid),
            "sky-classifier-keeps-ordinary-solids-closed");
        fx_(!CL_AVFX_SurfaceIsSky(&trailing)
            && !CL_AVFX_SurfaceIsSky(&boundary),
            "sky-classifier-rejects-empty-final-segments-boundedly");
    }

    /* Prefer a screen-picked source so the runtime/pixel leg starts from a
     * genuinely visible authored surface.  The topology fallback still gives
     * a deterministic source-level proof on an unusual starting view. */
    {
        /* Dense REAL screen rays only.  A view-cone/LOS approximation can
         * still select a point outside the frustum and make a correct renderer
         * look broken; sv_pick_ is the accepted visible-world authority. */
        /* The NEAREST sky-exit candidate wins, not the first one scanned.
         * Scanning top-down took whatever appeared highest on screen, which on
         * q2dm1 is a distant elevated ledge (origin z~567): the staged column
         * then rises into the sky far away and mostly out of frame, and the PO
         * reported he could not find it at all (2026-08-17).  A column at the
         * player's feet is the one a human can actually judge. */
        float best_dist = 0.0f;
        for (int py = 30; py <= 95; py += 5) {
            for (int px = 5; px <= 95; px += 5) {
                q2px_topo_rayhit_t hit;
                bool sky_exit = false;
                if (!sv_pick_((r_config.width * px) / 100,
                              (r_config.height * py) / 100,
                              &hit, NULL))
                    continue;
                float clr = sv_source_clearance_(hit.point, up, 1024.0f,
                                                 &sky_exit);
                if (!sky_exit)
                    continue;
                float d = Distance(cl.refdef.vieworg, hit.point);
                if (have_sky && d >= best_dist)
                    continue;
                VectorCopy(hit.point, sky_pos);
                sky_clearance = clr;
                sky_tf = hit.topo_face;
                best_dist = d;
                have_sky = true;
            }
        }
    }

    /* The ordinary-roof source is ALSO screen-picked when a pixel variant
     * needs it visible; the topology fallback keeps the source-level proof
     * on unusual views. */
    float best_solid_dist = 0.0f;
    for (int py = 30; py <= 95; py += 5) {
        for (int px = 5; px <= 95; px += 5) {
            q2px_topo_rayhit_t hit;
            bool sky_exit = false;
            if (!sv_pick_((r_config.width * px) / 100,
                          (r_config.height * py) / 100, &hit, NULL))
                continue;
            float clr = sv_source_clearance_(hit.point, up, 1024.0f,
                                             &sky_exit);
            if (sky_exit || clr < 8.0f || clr >= 1000.0f)
                continue;
            float d = Distance(cl.refdef.vieworg, hit.point);
            if (have_solid && d >= best_solid_dist)
                continue;
            VectorCopy(hit.point, solid_pos);
            solid_clearance = clr;
            solid_tf = hit.topo_face;
            best_solid_dist = d;
            have_solid = true;
        }
    }
    for (int i = 0; i < topo->num_faces && !have_solid; i++) {
        const q2px_topo_face_t *f = &topo->faces[i];
        bool sky_exit = false;

        if (f->normal[2] < 0.70f)
            continue;
        float clr = sv_source_clearance_(f->center, up, 1024.0f, &sky_exit);
        if (!have_solid && !sky_exit && clr < 1000.0f) {
            have_solid = true;
            VectorCopy(f->center, solid_pos);
            solid_clearance = clr;
            solid_tf = i;
        }
    }

    if (variant == 0 || variant == 2) {
        fx_(have_sky, "sky-fixture-finds-a-real-SURF_SKY-exit");
        if (!have_sky)
            return;
        fx_(sky_clearance == 1024.0f,
            "sky-fixture-opens-the-full-authored-plume-distance");
        fx_(sky_tf >= 0 && sky_tf < topo->num_faces,
            "sky-fixture-keeps-the-real-visible-topology-source");
        if (sky_tf < 0 || sky_tf >= topo->num_faces)
            return;
    } else if (sky_tf < 0) {
        sky_tf = (solid_tf >= 0) ? solid_tf : 0;   /* anchor only */
    }
    fx_(have_solid && solid_clearance >= 8.0f && solid_clearance < 1024.0f,
        "sky-fixture-keeps-a-real-ordinary-ceiling-capped");
    if (variant != 0 && !have_solid)
        return;

    q2sv_sky_fixture_slot_t staged;
    q2sv_region_t authored;
    memset(&staged, 0, sizeof(staged));
    sv_region_defaults_(&authored, 0);
    authored.direction = Q2SV_DIR_UP;
    authored.f[Q2SV_F_PLUME_HEIGHT] = 1024.0f;
    authored.f[Q2SV_F_RISE_SPEED] = 128.0f;
    authored.f[Q2SV_F_LIFETIME] = 12.0f;
    /* Pixel legs must render a genuine MULTI-LOBE column (Codex BLOCK-3:
     * a single balloon proves nothing about the form) that still dominates
     * the animation baseline of the near-frozen reference pair. */
    authored.f[Q2SV_F_SOURCE_WIDTH] = 2.0f;
    authored.f[Q2SV_F_SIZE] = 1.4f;
    authored.f[Q2SV_F_DENSITY] = 2.5f;
    authored.f[Q2SV_F_OPACITY] = 0.85f;
    sv_clamp_region_(&authored);

    const q2px_topo_face_t *sky_face = &topo->faces[sky_tf];
    const q2px_topo_face_t *solid_face =
        (solid_tf >= 0) ? &topo->faces[solid_tf] : sky_face;
    staged.num_sources = 0;
    if (variant == 0 || variant == 2) {       /* sky or mixed */
        /* A RING of sources: the pixel legs must show a genuine multi-lobe
         * column with a silhouette, not one translucent balloon (Codex
         * BLOCK-3).  Offsets stay on the picked face plane; each point
         * re-traces its own clearance and must keep the sky exit. */
        static const float ring[][2] = {
            { 0, 0 }, { 20, 0 }, { -20, 0 }, { 0, 20 },
            { 0, -20 }, { 14, 14 }, { -14, 14 }, { 14, -14 },
        };
        const vec3_t up_dir = { 0.0f, 0.0f, 1.0f };
        for (int rp = 0; rp < (int)q_countof(ring)
                         && staged.num_sources < 7; rp++) {
            vec3_t origin;
            bool ring_exit = false;
            VectorCopy(sky_pos, origin);
            origin[0] += ring[rp][0];
            origin[1] += ring[rp][1];
            float clr = sv_source_clearance_(origin, up_dir, 1024.0f,
                                             &ring_exit);
            if (!ring_exit && rp > 0)
                continue;              /* a ledge point: keep the ring pure */
            r_avfx_sv_source_t *src = &staged.source[staged.num_sources++];
            VectorCopy(origin, src->origin);
            VectorCopy(sky_face->normal, src->normal);
            src->radius = 24.0f;
            src->clearance = clr;
            src->sky_exit = true;
        }
    }
    if (variant != 0) {                       /* solid / mixed / hidden */
        if (variant == 3) {
            /* HIDDEN negative (Codex BLOCK-3): an ordinary-roof source in a
             * room the camera cannot see — IN FRONT of the view axis but
             * outside the camera cluster's PVS.  Nothing of it may render;
             * a depthless world-half regression paints it through the walls
             * and the pixel case goes RED. */
            visrow_t vis;
            int cam_cluster = -1;
            vec3_t fwd;
            AngleVectors(cl.refdef.viewangles, fwd, NULL, NULL);
            cam_cluster = BSP_PointLeaf(cl.bsp->nodes,
                                        cl.refdef.vieworg)->cluster;
            have_solid = false;
            if (cam_cluster >= 0 && cl.bsp->vis) {
                BSP_ClusterVis(cl.bsp, &vis, cam_cluster, DVIS_PVS);
                float best = -2.0f;
                for (int i = 0; i < topo->num_faces; i++) {
                    const q2px_topo_face_t *f = &topo->faces[i];
                    bool fx_exit = false;
                    vec3_t to;
                    float d;
                    if (f->normal[2] < 0.70f)
                        continue;
                    int cluster = f->cluster;
                    if (cluster < 0 || Q_IsBitSet(vis.b, cluster))
                        continue;      /* visible: not hidden */
                    float clr = sv_source_clearance_(f->center, up, 1024.0f,
                                                     &fx_exit);
                    if (fx_exit || clr < 48.0f || clr > 1000.0f)
                        continue;      /* needs a REAL ordinary roof */
                    /* The ENTIRE column must be hidden: a tip rising into a
                     * camera-visible cluster is legitimately renderable as
                     * backdrop and would fake a leak (EGL flake,
                     * 2026-08-16). */
                    {
                        bool any_visible = false;
                        for (int hf = 0; hf <= 4 && !any_visible; hf++) {
                            vec3_t hp;
                            VectorMA(f->center, clr * 0.95f * hf / 4.0f,
                                     up, hp);
                            int hc = BSP_PointLeaf(cl.bsp->nodes, hp)->cluster;
                            if (hc >= 0 && Q_IsBitSet(vis.b, hc))
                                any_visible = true;
                        }
                        if (any_visible)
                            continue;
                    }
                    VectorSubtract(f->center, cl.refdef.vieworg, to);
                    VectorNormalize(to);
                    d = DotProduct(to, fwd);
                    if (d > best) {
                        best = d;
                        VectorCopy(f->center, solid_pos);
                        solid_clearance = clr;
                        solid_tf = i;
                        have_solid = true;
                    }
                }
                fx_(have_solid && best > 0.2f,
                    "sky-fixture-finds-a-hidden-roofed-room-ahead");
            }
        } else if (variant == 4) {
            /* DOORWAY vanish arrangement (Codex BLOCK-1.4): the source FLOOR
             * cluster is hidden from the camera cluster, but part of its
             * rising column IS visible — over a wall or through a doorway.
             * This is exactly the approach-vanish class from Bugs/4: a
             * floor-anchored PVS rule culls a plume the player can plainly
             * see; the conservative capture-envelope set must keep it. */
            visrow_t vis;
            int cam_cluster = -1;
            vec3_t fwd;
            AngleVectors(cl.refdef.viewangles, fwd, NULL, NULL);
            cam_cluster = BSP_PointLeaf(cl.bsp->nodes,
                                        cl.refdef.vieworg)->cluster;
            have_solid = false;
            if (cam_cluster >= 0 && cl.bsp->vis) {
                BSP_ClusterVis(cl.bsp, &vis, cam_cluster, DVIS_PVS);
                float best = -2.0f;
                for (int i = 0; i < topo->num_faces; i++) {
                    const q2px_topo_face_t *f = &topo->faces[i];
                    bool fx_exit = false;
                    vec3_t to;
                    float d;
                    if (f->normal[2] < 0.70f)
                        continue;
                    int cluster = f->cluster;
                    if (cluster < 0 || Q_IsBitSet(vis.b, cluster))
                        continue;     /* the floor itself must be hidden */
                    float clr = sv_source_clearance_(f->center, up, 1024.0f,
                                                     &fx_exit);
                    if (clr < 96.0f)
                        continue;     /* needs a real column to poke out */
                    bool col_visible = false;
                    for (int hf = 1; hf <= 4 && !col_visible; hf++) {
                        vec3_t hp;
                        VectorMA(f->center, clr * 0.95f * hf / 4.0f, up, hp);
                        int hc = BSP_PointLeaf(cl.bsp->nodes, hp)->cluster;
                        if (hc >= 0 && Q_IsBitSet(vis.b, hc))
                            col_visible = true;
                    }
                    if (!col_visible)
                        continue;     /* fully hidden: that's variant 3 */
                    VectorSubtract(f->center, cl.refdef.vieworg, to);
                    VectorNormalize(to);
                    d = DotProduct(to, fwd);
                    if (d > best) {
                        best = d;
                        VectorCopy(f->center, solid_pos);
                        solid_clearance = clr;
                        solid_tf = i;
                        have_solid = true;
                    }
                }
                /* The best candidate must sit AHEAD of the initial view so
                 * the pixel A/B happens without any camera scripting. */
                fx_(have_solid && best > 0.2f,
                    "sky-fixture-finds-a-doorway-vanish-arrangement");
                if (best <= 0.2f)
                    have_solid = false;
            }
        }
        if (!have_solid || solid_tf < 0) {
            fx_(false, "sky-fixture-variant-needs-a-visible-ordinary-roof");
            return;
        }
        r_avfx_sv_source_t *src = &staged.source[staged.num_sources++];
        VectorCopy(solid_pos, src->origin);
        VectorCopy(solid_face->normal, src->normal);
        src->radius = 24.0f;
        src->clearance = solid_clearance;
        src->sky_exit = false;
    }
    staged.has_sky_exit = variant == 0 || variant == 2;
    const q2px_topo_face_t *anchor_face =
        (variant == 1 || variant == 3 || variant == 4) ? solid_face
                                                       : sky_face;
    staged.region.cluster = anchor_face->cluster;
    staged.region.area = anchor_face->area;
    staged.region.first_source = 0;
    staged.region.num_sources = staged.num_sources;
    staged.region.direction = authored.direction;
    staged.region.seed = authored.seed;
    sv_fill_region_scalars_(&authored, &staged.region);
    /* sv_region_bounds_ walks region.num_sources itself, so one call covers
     * both columns of the mixed variant. */
    sv_region_bounds_(&authored, staged.source, &staged.region);

    uint32_t serial = ++s_fx_sky_serial;
    if (!serial)
        serial = ++s_fx_sky_serial;
    staged.generation = 0x80000000u | (serial & 0x7fffffffu);
    staged.params_generation = staged.generation;
    staged.identity_key = mix32_(0x6b797376u, fixture_id.checksum);
    staged.identity_key = mix32_(staged.identity_key, serial);
    staged.bsp_checksum = fixture_id.checksum;
    int slot = (int)(serial & 1u);
    s_fx_sky_slots[slot] = staged;
    s_fx_sky_active_slot = slot;          /* atomic publication point */

    if (variant == 0)
        fx_(s_fx_sky_slots[slot].source[0].sky_exit
            && s_fx_sky_slots[slot].source[0].clearance == 1024.0f
            && s_fx_sky_slots[slot].region.num_sources >= 4,
            "sky-fixture-publishes-a-multi-source-crossing-ring");
    else if (variant == 4)
        fx_(!s_fx_sky_slots[slot].has_sky_exit
            && s_fx_sky_slots[slot].region.num_sources == 1
            && s_fx_sky_slots[slot].source[0].clearance >= 96.0f,
            "sky-fixture-publishes-one-doorway-hidden-floor-source");
    else if (variant == 1 || variant == 3)
        fx_(!s_fx_sky_slots[slot].source[0].sky_exit
            && s_fx_sky_slots[slot].source[0].clearance < 1000.0f
            && !s_fx_sky_slots[slot].has_sky_exit
            && s_fx_sky_slots[slot].region.num_sources == 1,
            "sky-fixture-publishes-one-roof-capped-source");
    else
        fx_(s_fx_sky_slots[slot].region.num_sources >= 5
            && s_fx_sky_slots[slot].source[0].sky_exit
            && !s_fx_sky_slots[slot]
                   .source[s_fx_sky_slots[slot].region.num_sources - 1]
                   .sky_exit
            && s_fx_sky_slots[slot].has_sky_exit,
            "sky-fixture-publishes-mixed-per-source-exits");
    fx_(memcmp(&s_sv, &state_before, sizeof(s_sv)) == 0,
        "sky-fixture-preserves-live-doc-undo-resolved-and-dirty-state");
    if (have_sky)
        Com_Printf("Surface Volumes fixture: column staged %.0f units away "
                   "at %.0f %.0f %.0f - look there.\n",
                   Distance(cl.refdef.vieworg, sky_pos),
                   sky_pos[0], sky_pos[1], sky_pos[2]);
    else if (have_solid)
        Com_Printf("Surface Volumes fixture: roofed column staged %.0f units "
                   "away at %.0f %.0f %.0f - look there.\n",
                   Distance(cl.refdef.vieworg, solid_pos),
                   solid_pos[0], solid_pos[1], solid_pos[2]);
    Com_Printf("SV_SKY_FIXTURE|map=%s|origin=%.1f,%.1f,%.1f|"
               "clearance=%.1f|solid_clearance=%.1f|slot=%d|gen=%u\n",
               fixture_id.map, sky_pos[0], sky_pos[1], sky_pos[2],
               sky_clearance, solid_clearance, slot, staged.generation);
}

/* INPUT fixture.  This is the case that would have caught the defect the PO
 * hit: with the editor open in Navigate mode, EVERY key event — press AND
 * release — must fall through to the ordinary bind dispatch.  The first shape
 * of the handler swallowed all releases, so a key pressed in Navigate stayed
 * DOWN after the editor closed and the player walked away on his own. */
static void fx_input_(void)
{
    if (cls.state != ca_active || !cl.bsp) {
        fx_(false, "input-fixture-needs-an-active-map");
        return;
    }
    if (!sv_editor_open_()) {
        fx_(false, "input-fixture-opens-the-editor");
        return;
    }
    fx_(true, "input-fixture-opens-the-editor");
    fx_(s_sv.mode == Q2SV_MODE_PAINT, "editor-opens-in-paint-mode");

    /* PO regression 2026-08-15: a loaded shape leaves repeatable placement
     * armed.  Selecting Erase is an explicit mode transition: it must cancel
     * that placement (including its status line), and the public MOUSE1 route
     * must then erase rather than let the stale stamp pre-empt the tool.
     *
     * Move the player's complete document/undo state aside without freeing it,
     * exercise one REAL topology pick through the public input boundary, then
     * restore every pointer and transient value.  The fixture therefore proves
     * the user-visible chain without persisting or disturbing authored data. */
    {
        static const float pick_x[] = { 0.75f, 0.50f, 0.62f, 0.38f, 0.90f, 0.10f };
        static const float pick_y[] = { 0.72f, 0.58f, 0.84f, 0.46f, 0.90f, 0.36f };
        q2px_topo_rayhit_t hit;
        int px = -1, py = -1;

        sv_layout_();
        for (int y = 0; y < q_countof(pick_y) && px < 0; y++) {
            for (int x = 0; x < q_countof(pick_x); x++) {
                int wx = (int)(r_config.width * pick_x[x]);
                int wy = (int)(r_config.height * pick_y[y]);
                if (!sv_hit_box_(wx, wy) && sv_pick_(wx, wy, &hit, NULL)) {
                    px = wx;
                    py = wy;
                    break;
                }
            }
        }
        fx_(px >= 0, "erase-fixture-finds-a-real-surface");

        if (px >= 0) {
            q2sv_state_t saved = s_sv;
            q2sv_shape_t saved_stamp = s_shape_stamp;
            bool saved_stamp_armed = s_shape_stamp_armed;
            unsigned saved_stamp_ok = s_shape_stamps_ok;
            unsigned saved_stamp_failed = s_shape_stamps_failed;
            bool saved_stroke_pushed = s_stroke_pushed;
            unsigned saved_last_edit_ms = s_last_edit_ms;
            q2sv_point_t original;

            /* Detach the shallow-saved owned pointers before constructing the
             * isolated one-region document. */
            memset(&s_sv.doc, 0, sizeof(s_sv.doc));
            memset(s_sv.undo, 0, sizeof(s_sv.undo));
            memset(s_sv.redo, 0, sizeof(s_sv.redo));
            s_sv.undo_count = s_sv.undo_head = s_sv.redo_count = 0;

            bool made = sv_reserve_regions_(&s_sv.doc, 1)
                     && sv_reserve_points_(&s_sv.doc, 1);
            fx_(made, "erase-fixture-builds-an-isolated-document");
            if (made) {
                sv_region_defaults_(&s_sv.doc.regions[0], 0);
                s_sv.doc.regions[0].first_point = 0;
                s_sv.doc.regions[0].num_points = 1;
                original.bsp_face = hit.bsp_face;
                sv_anchor_(&hit, &original.u, &original.v);
                s_sv.doc.points[0] = original;
                s_sv.doc.num_regions = 1;
                s_sv.doc.num_points = 1;
                s_sv.doc.revision = 1;
                s_sv.doc.struct_revision = 1;
                s_sv.doc_loaded = true;
                s_sv.selected = 0;
                s_sv.mode = Q2SV_MODE_PAINT;
                s_sv.tool = Q2SV_TOOL_ADD;
                s_sv.painting = false;
                s_sv.picks_this_frame = 0;
                s_sv.cursor_x = px;
                s_sv.cursor_y = py;
                s_stroke_pushed = false;

                memset(&s_shape_stamp, 0, sizeof(s_shape_stamp));
                Q_strlcpy(s_shape_stamp.name, "erase regression stamp",
                          sizeof(s_shape_stamp.name));
                s_shape_stamp.direction = Q2SV_DIR_UP;
                s_shape_stamp.seed = 0x1234567u;
                for (int i = 0; i < Q2SV_FIELD_COUNT; i++)
                    s_shape_stamp.f[i] = q2sv_field_table[i].def;
                s_shape_stamp_armed = true;
                s_shape_stamps_ok = s_shape_stamps_failed = 0;

                int regions_before = s_sv.doc.num_regions;
                int points_before = s_sv.doc.num_points;
                int undo_before = s_sv.undo_count;
                sv_activate_(SV_ACT_TOOL, 0);
                fx_(s_sv.tool == Q2SV_TOOL_ERASE && !s_shape_stamp_armed,
                    "erase-selection-cancels-armed-shape-placement");
                fx_(s_sv.doc.num_regions == regions_before
                    && s_sv.doc.num_points == points_before
                    && s_sv.undo_count == undo_before,
                    "erase-selection-is-an-atomic-state-only-transition");

                fx_(CL_AvfxSurfaceVolumes_KeyEvent(K_MOUSE1, true)
                    && CL_AvfxSurfaceVolumes_KeyEvent(K_MOUSE1, false),
                    "erase-mouse1-is-consumed-by-the-public-input-route");
                fx_(s_sv.doc.num_regions == regions_before
                    && s_sv.doc.num_points == points_before - 1
                    && s_shape_stamps_ok == 0,
                    "erase-mouse1-removes-one-point-without-adding-a-region");
                fx_(s_sv.undo_count == undo_before + 1,
                    "erase-mouse1-is-exactly-one-undo-step");
                fx_(sv_undo_()
                    && s_sv.doc.num_regions == regions_before
                    && s_sv.doc.num_points == points_before
                    && s_sv.doc.points[0].bsp_face == original.bsp_face
                    && s_sv.doc.points[0].u == original.u
                    && s_sv.doc.points[0].v == original.v,
                    "erase-undo-restores-the-point-and-region");
            }

            sv_doc_free_(&s_sv.doc);
            sv_undo_clear_();
            s_sv = saved;
            s_shape_stamp = saved_stamp;
            s_shape_stamp_armed = saved_stamp_armed;
            s_shape_stamps_ok = saved_stamp_ok;
            s_shape_stamps_failed = saved_stamp_failed;
            s_stroke_pushed = saved_stroke_pushed;
            s_last_edit_ms = saved_last_edit_ms;
        }
    }

    /* PAINT owns the keyboard: the camera is frozen, so nothing may reach a
     * gameplay bind. */
    fx_(CL_AvfxSurfaceVolumes_KeyEvent('w', true),
        "paint-consumes-a-movement-press");
    fx_(CL_AvfxSurfaceVolumes_KeyEvent('w', false),
        "paint-consumes-a-movement-release");

    sv_set_mode_(Q2SV_MODE_NAVIGATE);
    fx_(s_sv.mode == Q2SV_MODE_NAVIGATE, "tab-reaches-navigate-mode");
    fx_(!CL_AvfxSurfaceVolumes_KeyEvent('w', true),
        "navigate-passes-a-movement-press-through");
    fx_(!CL_AvfxSurfaceVolumes_KeyEvent('w', false),
        "navigate-passes-a-movement-RELEASE-through");
    fx_(!CL_AvfxSurfaceVolumes_KeyEvent(K_SPACE, false),
        "navigate-passes-a-jump-release-through");
    fx_(CL_AvfxSurfaceVolumes_KeyEvent(K_TAB, true),
        "navigate-still-owns-its-own-shortcut");
    fx_(s_sv.mode == Q2SV_MODE_PAINT, "tab-returns-to-paint-mode");

    /* The save dialog's name picker (PO round 8b): DOWN opens the list,
     * Enter takes the NAME ONLY (never the values) and returns to the name
     * entry, Esc goes back leaving the typed name alone. */
    s_modal = SV_MODAL_SAVE_NAME;
    Q_strlcpy(s_modal_name, "черновик", sizeof(s_modal_name));
    fx_(CL_AvfxSurfaceVolumes_KeyEvent(K_DOWNARROW, true)
        && s_modal == SV_MODAL_SAVE_PICK,
        "save-dialog-down-opens-the-name-picker");
    /* Opening the picker re-reads the on-disk library, so the fixture entry
     * is planted AFTER the open, not before. */
    s_shape_count = 1;
    s_modal_sel = 0;
    Q_strlcpy(s_shape_list[0].name, "Пар у котла", sizeof(s_shape_list[0].name));
    s_shape_list[0].rel[0] = 0;
    {
        float before = s_sv.doc.num_regions > 0
                     ? s_sv.doc.regions[0].f[Q2SV_F_OPACITY] : -1.0f;
        fx_(CL_AvfxSurfaceVolumes_KeyEvent(K_ENTER, true)
            && s_modal == SV_MODAL_SAVE_NAME
            && strcmp(s_modal_name, "Пар у котла") == 0,
            "picker-takes-the-name-and-returns");
        fx_(s_sv.doc.num_regions == 0
            || s_sv.doc.regions[0].f[Q2SV_F_OPACITY] == before,
            "picker-never-loads-the-values");
    }
    Q_strlcpy(s_modal_name, "черновик", sizeof(s_modal_name));
    CL_AvfxSurfaceVolumes_KeyEvent(K_DOWNARROW, true);
    fx_(CL_AvfxSurfaceVolumes_KeyEvent(K_ESCAPE, true)
        && s_modal == SV_MODAL_SAVE_NAME
        && strcmp(s_modal_name, "черновик") == 0,
        "picker-escape-keeps-the-typed-name");
    CL_AvfxSurfaceVolumes_KeyEvent(K_ESCAPE, true);
    fx_(s_modal == SV_MODAL_NONE && s_sv.editor_open,
        "escape-closes-the-dialog-before-the-editor");
    s_shape_count = 0;

    /* Closing from Navigate must leave nothing latched. */
    sv_set_mode_(Q2SV_MODE_NAVIGATE);
    s_drag_move = true;
    s_drag_resize = 3;
    s_slider_act = 0;
    s_sv.painting = true;
    CL_AvfxSurfaceVolumes_KeyEvent(K_ESCAPE, true);
    fx_(!s_sv.editor_open, "escape-closes-from-navigate");
    fx_(!s_drag_move && s_drag_resize == 0 && s_slider_act < 0
        && !s_sv.painting,
        "closing-releases-every-panel-latch");
    fx_(!CL_AvfxSurfaceVolumes_KeyEvent('w', true)
        && !CL_AvfxSurfaceVolumes_KeyEvent('w', false),
        "a-closed-editor-consumes-nothing");
    fx_(!CL_AvfxSurfaceVolumes_OwnsMouse(),
        "a-closed-editor-does-not-own-the-mouse");
}

typedef struct {
    q2sv_dataset_t ds;
    q2sv_doc_t     doc;
    q2sv_owner_t   owner;
    int            owner_slot;
    char           owner_shipped[32];
    q2sv_ref_t     refs[Q2SV_MAX_REFS];
    int            num_refs;
    int            undo_count, undo_head, redo_count;
    bool           doc_loaded;
    bool           render_validation_required;
    uint32_t       doc_generation;
    unsigned char  doc_sha256[32];
    bool           load_failed;
    uint32_t       load_failed_key;
    unsigned       retries_blocked;
} q2sv_preset_fx_snapshot_t;

static void fx_preset_snapshot_(q2sv_preset_fx_snapshot_t *snap)
{
    memset(snap, 0, sizeof(*snap));
    snap->ds = s_ds;
    snap->doc = s_sv.doc;
    snap->owner = s_sv.owner;
    snap->owner_slot = s_sv.owner_slot;
    Q_strlcpy(snap->owner_shipped, s_sv.owner_shipped,
              sizeof(snap->owner_shipped));
    snap->num_refs = s_sv.num_refs;
    memcpy(snap->refs, s_sv.refs,
           sizeof(snap->refs[0]) * (size_t)snap->num_refs);
    snap->undo_count = s_sv.undo_count;
    snap->undo_head = s_sv.undo_head;
    snap->redo_count = s_sv.redo_count;
    snap->doc_loaded = s_sv.doc_loaded;
    snap->render_validation_required = s_sv.render_validation_required;
    snap->doc_generation = s_sv.doc_generation;
    memcpy(snap->doc_sha256, s_sv.doc_sha256, sizeof(snap->doc_sha256));
    snap->load_failed = s_load_failed;
    snap->load_failed_key = s_load_failed_key;
    snap->retries_blocked = s_retries_blocked;
}

static bool fx_preset_unchanged_(const q2sv_preset_fx_snapshot_t *snap)
{
    return memcmp(&snap->ds, &s_ds, sizeof(s_ds)) == 0
        && snap->doc.regions == s_sv.doc.regions
        && snap->doc.points == s_sv.doc.points
        && snap->doc.num_regions == s_sv.doc.num_regions
        && snap->doc.num_points == s_sv.doc.num_points
        && snap->doc.revision == s_sv.doc.revision
        && snap->doc.struct_revision == s_sv.doc.struct_revision
        && snap->doc.dirty == s_sv.doc.dirty
        && snap->owner == s_sv.owner
        && snap->owner_slot == s_sv.owner_slot
        && !strcmp(snap->owner_shipped, s_sv.owner_shipped)
        && snap->num_refs == s_sv.num_refs
        && memcmp(snap->refs, s_sv.refs,
                  sizeof(snap->refs[0]) * (size_t)snap->num_refs) == 0
        && snap->undo_count == s_sv.undo_count
        && snap->undo_head == s_sv.undo_head
        && snap->redo_count == s_sv.redo_count
        && snap->doc_loaded == s_sv.doc_loaded
        && snap->render_validation_required == s_sv.render_validation_required
        && snap->doc_generation == s_sv.doc_generation
        && memcmp(snap->doc_sha256, s_sv.doc_sha256,
                  sizeof(snap->doc_sha256)) == 0
        && snap->load_failed == s_load_failed
        && snap->load_failed_key == s_load_failed_key
        && snap->retries_blocked == s_retries_blocked;
}

/* BUNDLE fixture: commit the current document into the fixture slot, drop it,
 * and reload it through the ordinary bundle reference — the real file path,
 * not an injected seam. */
static void fx_bundle_(void)
{
    char meta[256];
    char *block = NULL;
    const char *why = NULL;
    int regions_before = s_sv.doc.num_regions;
    int points_before = s_sv.doc.num_points;

    if (!s_sv.doc_loaded || regions_before <= 0) {
        fx_(false, "bundle-fixture-needs-a-document");
        return;
    }
    sv_refs_reset_(Q2SV_OWNER_USER_MOD, 99, NULL);
    s_sv.owner = Q2SV_OWNER_USER_MOD;
    s_sv.owner_slot = 99;
    s_fx_bundle_trusted_doc = true;
    bool committed = CL_AvfxSurfaceVolumes_CommitDatasetForPresetSave(
        Q2SV_OWNER_USER_MOD, 99, &block, &why);
    s_fx_bundle_trusted_doc = false;
    fx_(committed, "bundle-fixture-commits-the-dataset");
    if (!committed)
        Com_Printf("SV_FIXTURE|DETAIL|bundle commit rejected: %s\n",
                   why ? why : "no reason");
    fx_(block && !strncmp(block, "// q2sv-set 1 ", 14),
        "bundle-fixture-returns-the-canonical-manifest-line");
    /* Extract THIS map's reference line from the block for the reload legs. */
    meta[0] = 0;
    if (block) {
        const char *p = strstr(block, "\n// q2sv ");
        if (p) {
            p++;
            const char *nl = strchr(p, '\n');
            size_t n = nl ? (size_t)(nl - p) + 1 : strlen(p);
            if (n >= sizeof(meta))
                n = sizeof(meta) - 1;
            memcpy(meta, p, n);
            meta[n] = 0;
        }
    }
    fx_(!strncmp(meta, "// q2sv ", 8),
        "bundle-fixture-returns-a-comment-reference");
    /* The manifest validates against its own reference block, and a tampered
     * count refuses the WHOLE load while the old document stays. */
    if (block) {
        q2sv_preset_fx_snapshot_t before;
        char badset[128];
        fx_preset_snapshot_(&before);
        Q_snprintf(badset, sizeof(badset), "// q2sv-set 1 7 "
                   "000000000000000000000000000000000000000000000000"
                   "0000000000000000");
        CL_AvfxSurfaceVolumes_BeginPresetLoad(Q2SV_OWNER_USER_MOD, 99, NULL);
        CL_AvfxSurfaceVolumes_NoteDatasetManifest(badset);
        CL_AvfxSurfaceVolumes_NotePresetReference(meta);
        fx_(!CL_AvfxSurfaceVolumes_EndPresetLoad(),
            "bundle-fixture-refuses-a-mismatched-manifest");
        fx_(fx_preset_unchanged_(&before),
            "bundle-fixture-manifest-failure-is-fully-atomic");
        Z_Free(block);
        block = NULL;
    }

    sv_doc_clear_();
    fx_(s_sv.doc.num_regions == 0, "bundle-fixture-drops-the-document");

    /* Reload exactly the way a preset load does. */
    CL_AvfxSurfaceVolumes_BeginPresetLoad(Q2SV_OWNER_USER_MOD, 99, NULL);
    CL_AvfxSurfaceVolumes_NotePresetReference(meta);
    fx_(CL_AvfxSurfaceVolumes_EndPresetLoad(),
        "bundle-fixture-accepts-the-fully-validated-candidate");
    fx_(s_sv.doc.num_regions == regions_before
        && s_sv.doc.num_points == points_before,
        "bundle-fixture-round-trips-through-the-real-file");
    fx_(s_sv.doc_generation != 0 && !s_sv.doc.dirty,
        "bundle-fixture-reloads-a-clean-saved-document");
    fx_(sv_resolve_generation_() && s_sv.res_num_regions > 0,
        "bundle-fixture-resolves-the-reloaded-generation");

    /* Every failure class leaves the published descriptor, owner/references,
     * document, dirty bit, retry latch and undo/redo state byte-identical. */
    {
        q2sv_preset_fx_snapshot_t before;
        q2sv_ref_t bad = s_sv.refs[0];
        char line[256];
        fx_preset_snapshot_(&before);
        bad.sha256[0] ^= 0xff;
        sv_ref_format_(&bad, line, sizeof(line));
        CL_AvfxSurfaceVolumes_BeginPresetLoad(Q2SV_OWNER_USER_MOD, 99, NULL);
        CL_AvfxSurfaceVolumes_NotePresetReference(line);
        fx_(!CL_AvfxSurfaceVolumes_EndPresetLoad(),
            "bundle-fixture-refuses-a-corrupt-reference-hash");
        fx_(fx_preset_unchanged_(&before),
            "bundle-fixture-corrupt-reference-failure-is-fully-atomic");
    }

    {
        q2sv_preset_fx_snapshot_t before;
        q2sv_ref_t missing = s_sv.refs[0];
        char line[256];
        fx_preset_snapshot_(&before);
        Q_strlcpy(missing.map, "q2sv_missing_fixture", sizeof(missing.map));
        missing.checksum ^= 0x5a5a5a5au;
        missing.generation = UINT32_MAX;
        sv_ref_format_(&missing, line, sizeof(line));
        CL_AvfxSurfaceVolumes_BeginPresetLoad(Q2SV_OWNER_USER_MOD, 99, NULL);
        CL_AvfxSurfaceVolumes_NotePresetReference(meta); /* current is valid */
        CL_AvfxSurfaceVolumes_NotePresetReference(line); /* another source missing */
        fx_(!CL_AvfxSurfaceVolumes_EndPresetLoad(),
            "bundle-fixture-validates-every-reference-not-only-current");
        fx_(fx_preset_unchanged_(&before),
            "bundle-fixture-missing-reference-failure-is-fully-atomic");
    }

    {
        q2sv_preset_fx_snapshot_t before;
        fx_preset_snapshot_(&before);
        CL_AvfxSurfaceVolumes_BeginPresetLoad(Q2SV_OWNER_USER_MOD, 99, NULL);
        CL_AvfxSurfaceVolumes_NotePresetReference(meta);
        s_sv_preset_fail_stage = 2;
        fx_(!CL_AvfxSurfaceVolumes_EndPresetLoad(),
            "bundle-fixture-refuses-an-over-capacity-referenced-document");
        fx_(fx_preset_unchanged_(&before),
            "bundle-fixture-over-capacity-failure-is-fully-atomic");
    }

    {
        q2sv_preset_fx_snapshot_t before;
        unsigned char sha[32];
        char hex[65], one_set[128];
        Q2PROX_CfgSha256Raw(meta, strlen(meta), sha);
        sv_hex_(sha, 32, hex);
        Q_snprintf(one_set, sizeof(one_set), "// q2sv-set 1 1 %s", hex);
        fx_preset_snapshot_(&before);
        CL_AvfxSurfaceVolumes_BeginPresetLoad(Q2SV_OWNER_USER_MOD, 99, NULL);
        CL_AvfxSurfaceVolumes_NoteDatasetManifest(one_set);
        CL_AvfxSurfaceVolumes_NotePresetReference(meta);
        s_sv_preset_fail_stage = 1;
        fx_(!CL_AvfxSurfaceVolumes_EndPresetLoad(),
            "bundle-fixture-survives-manifest-hash-allocation-failure");
        fx_(fx_preset_unchanged_(&before),
            "bundle-fixture-manifest-oom-is-fully-atomic");
    }

    {
        q2sv_preset_fx_snapshot_t before;
        fx_preset_snapshot_(&before);
        CL_AvfxSurfaceVolumes_BeginPresetLoad(Q2SV_OWNER_USER_MOD, 99, NULL);
        CL_AvfxSurfaceVolumes_NotePresetReference(meta);
        s_sv_preset_fail_stage = 3;
        fx_(!CL_AvfxSurfaceVolumes_EndPresetLoad(),
            "bundle-fixture-survives-descriptor-allocation-failure");
        fx_(fx_preset_unchanged_(&before),
            "bundle-fixture-descriptor-oom-is-fully-atomic");
    }

    fx_(sv_resolve_generation_() && s_sv.res_num_regions > 0,
        "bundle-fixture-ends-with-a-drawable-generation");
}

/* The PO's persistence contract, asserted end to end on the REAL local path:
 * tweak -> autosave -> drop everything -> reload -> the tweaks are back. */
static void fx_persist_(const q2sv_identity_t *id)
{
    char rel[Q2SV_PATH_MAX];
    int nr, np;

    sv_doc_clear_();
    s_sv.id = *id;
    fx_build_doc_(&s_sv.doc);
    s_sv.doc_loaded = true;
    s_sv.doc.dirty = true;
    nr = s_sv.doc.num_regions;
    np = s_sv.doc.num_points;

    s_fx_local_write = true;
    sv_save_local_();
    s_fx_local_write = false;
    fx_(!s_sv.doc.dirty, "persist-save-writes-the-working-copy");

    sv_doc_clear_();
    s_sv.id = *id;
    fx_(s_sv.doc.num_regions == 0, "persist-drop-clears-the-document");

    sv_doc_load_from_(true);
    fx_(s_sv.doc_loaded && s_sv.doc.num_regions == nr
        && s_sv.doc.num_points == np,
        "persist-reload-restores-the-tweaks");

    sv_sidecar_path_(Q2SV_OWNER_LOCAL, 0, NULL, id, 1, rel, sizeof(rel));
    FS_RemoveFileEx(rel, FS_TYPE_REAL | FS_PATH_GAME);
    sv_doc_clear_();
}

/* Undo honesty: one paint stroke = one entry removed by ONE undo; gestures
 * that change nothing spend no undo level. */
static void fx_undo_(void)
{
    sv_doc_clear_();
    fx_build_doc_(&s_sv.doc);
    s_sv.doc_loaded = true;
    s_sv.selected = 0;
    sv_undo_clear_();

    int np = s_sv.doc.num_points;
    s_stroke_pushed = false;              /* a stroke opens */
    for (int i = 0; i < 3; i++) {
        q2sv_point_t pt = { .bsp_face = 90 + i, .u = 5.0f * i, .v = 1.0f };
        if (!s_stroke_pushed) {
            sv_undo_push_();
            s_stroke_pushed = true;
        }
        sv_region_insert_point_(0, &pt);
    }
    fx_(s_sv.undo_count == 1 && s_sv.doc.num_points == np + 3,
        "a-paint-stroke-is-one-undo-entry");
    fx_(sv_undo_() && s_sv.doc.num_points == np,
        "one-undo-removes-the-whole-stroke");

    sv_undo_clear_();
    s_slider_pushed = false;              /* a click, no motion */
    s_slider_x = 0;
    s_slider_w = 100;
    s_sv.doc.regions[0].f[0] = q2sv_field_table[0].lo;
    sv_slider_set_(0, 0);                 /* maps to the current value */
    fx_(s_sv.undo_count == 0,
        "a-slider-click-without-change-spends-no-undo");
    sv_slider_set_(0, 100);
    sv_slider_set_(0, 50);
    fx_(s_sv.undo_count == 1, "a-slider-drag-is-one-undo-entry");

    sv_undo_clear_();
    s_sel_field = 0;
    s_nudge_undo_ms = cls.realtime - 1000u;   /* the coalescing window is open */
    s_sv.doc.regions[0].f[0] = q2sv_field_table[0].hi;
    sv_field_nudge_(1);                   /* already at the limit */
    fx_(s_sv.undo_count == 0, "a-nudge-at-the-limit-spends-no-undo");
    sv_field_nudge_(-1);
    fx_(s_sv.undo_count == 1, "a-real-nudge-still-gets-its-entry");

    /* The k=1 collision from the PO's video: ONE structural change, renderer
     * in sync, then undo.  The restored document must present a revision the
     * renderer has NOT matched — otherwise publish sees "no change" and the
     * screen keeps the deleted point. */
    sv_undo_clear_();
    {
        q2sv_point_t pt = { .bsp_face = 77, .u = 1.0f, .v = 2.0f };
        s_stroke_pushed = false;
        if (!s_stroke_pushed) {
            sv_undo_push_();
            s_stroke_pushed = true;
        }
        sv_region_insert_point_(0, &pt);
        uint32_t sr = s_sv.doc.struct_revision;   /* renderer matches THIS */
        uint32_t rr = s_sv.doc.revision;
        fx_(sv_undo_()
            && s_sv.doc.struct_revision > sr && s_sv.doc.revision > rr,
            "undo-never-rewinds-the-revision-clock");
        sr = s_sv.doc.struct_revision;
        rr = s_sv.doc.revision;
        fx_(sv_redo_()
            && s_sv.doc.struct_revision > sr && s_sv.doc.revision > rr,
            "redo-never-rewinds-the-revision-clock");
    }

    s_sel_field = -1;
    sv_doc_clear_();
}

/* The GLOBAL shape library: filename identity for Russian names, the write
 * barrier, the byte-exact roundtrip, the overwrite path, the list, and the
 * one-undo apply — in the real binary against the real base directory. */
static void fx_shapes_(void)
{
    static const char *NAME_RU  = "Пар у котла";
    static const char *NAME_RU2 = "Дым у стены";
    char rel1[Q2SV_PATH_MAX], rel2[Q2SV_PATH_MAX];
    q2sv_shape_t shape;
    const char *why = NULL;
    bool ok;

    sv_doc_clear_();
    fx_build_doc_(&s_sv.doc);
    s_sv.doc_loaded = true;
    s_sv.selected = 0;

    /* Two RUSSIAN names must get two DIFFERENT, stable filenames even though
     * the sanitized ASCII prefix of both is empty. */
    sv_shape_filename_(NAME_RU, rel1, sizeof(rel1));
    sv_shape_filename_(NAME_RU2, rel2, sizeof(rel2));
    fx_(strncmp(rel1, Q2SV_SHAPE_DIR, strlen(Q2SV_SHAPE_DIR)) == 0
        && strstr(rel1, Q2SV_SHAPE_EXT) != NULL,
        "shapes-filename-lives-in-the-shape-dir");
    fx_(strcmp(rel1, rel2) != 0,
        "shapes-two-russian-names-two-files");
    {
        char again[Q2SV_PATH_MAX];
        sv_shape_filename_(NAME_RU, again, sizeof(again));
        fx_(strcmp(rel1, again) == 0, "shapes-filename-is-stable");
    }

    /* The agent write barrier holds for shapes exactly as for the autosave. */
    s_fx_local_write = false;
    ok = sv_shape_save_(NAME_RU, &s_sv.doc.regions[0], &why);
    fx_(!ok && why && strcmp(why, "config write barrier") == 0,
        "shapes-write-barrier-holds");
    s_fx_local_write = true;

    ok = sv_shape_save_(NAME_RU, &s_sv.doc.regions[0], &why);
    fx_(ok, "shapes-save-succeeds-with-the-bypass");
    fx_(sv_shape_exists_(NAME_RU), "shapes-exists-after-save");
    fx_(!sv_shape_exists_(NAME_RU2), "shapes-other-name-does-not-exist");

    /* Byte-exact roundtrip: the NAME comes back exactly as typed, and every
     * scalar, the direction and the seed survive. */
    ok = sv_shape_load_by_rel_(rel1, &shape);
    fx_(ok && strcmp(shape.name, NAME_RU) == 0,
        "shapes-russian-name-roundtrips-exactly");
    fx_(ok && shape.direction == s_sv.doc.regions[0].direction
        && shape.seed == (s_sv.doc.regions[0].seed ? s_sv.doc.regions[0].seed
                                                   : 0x9e3779b9u)
        && memcmp(shape.f, s_sv.doc.regions[0].f, sizeof(shape.f)) == 0,
        "shapes-all-parameters-roundtrip");

    /* Overwrite: a changed value must come back after the second save. */
    s_sv.doc.regions[0].f[Q2SV_F_OPACITY] = 0.77f;
    ok = sv_shape_save_(NAME_RU, &s_sv.doc.regions[0], &why)
      && sv_shape_load_by_rel_(rel1, &shape);
    fx_(ok && shape.f[Q2SV_F_OPACITY] == 0.77f,
        "shapes-overwrite-stores-the-new-values");

    /* The list finds it by its display name. */
    sv_shape_list_build_();
    {
        bool found = false;
        for (int i = 0; i < s_shape_count; i++)
            if (strcmp(s_shape_list[i].name, NAME_RU) == 0)
                found = true;
        fx_(found, "shapes-list-shows-the-saved-name");
    }

    /* A corrupt file is refused, not half-loaded. */
    {
        unsigned char junk[Q2SV_SHAPE_BYTES];
        memset(junk, 0x5a, sizeof(junk));
        fx_(!sv_shape_parse_(junk, sizeof(junk), &shape),
            "shapes-corrupt-magic-is-refused");
        fx_(!sv_shape_parse_(junk, 16, &shape),
            "shapes-short-file-is-refused");
    }

    s_fx_local_write = false;
    FS_RemoveFileEx(rel1, FS_PATH_BASE);
    sv_doc_clear_();
}

/* Write one synthetic LOCAL working file for (mod "fixture", map, csum). */
static bool fx_ds_make_local_(const char *map, uint32_t csum,
                              q2sv_identity_t *out_id)
{
    q2sv_doc_t d;
    unsigned char sha[32];
    const char *why = NULL;

    memset(out_id, 0, sizeof(*out_id));
    Q_strlcpy(out_id->mod, "fixture", sizeof(out_id->mod));
    Q_strlcpy(out_id->map, map, sizeof(out_id->map));
    out_id->checksum = csum;
    out_id->valid = true;
    fx_build_doc_(&d);
    bool ok = sv_write_sidecar_(&d, out_id, Q2SV_OWNER_LOCAL, 0, NULL, 1,
                                sha, &why);
    sv_doc_free_(&d);
    return ok;
}

static bool fx_ds_local_exists_(const q2sv_identity_t *id)
{
    char rel[Q2SV_PATH_MAX];
    sv_sidecar_path_(Q2SV_OWNER_LOCAL, 0, NULL, id, 1, rel, sizeof(rel));
    return rel[0] && FS_FileExistsEx(rel, FS_TYPE_REAL | FS_PATH_GAME);
}

static void fx_ds_remove_local_(const q2sv_identity_t *id)
{
    char rel[Q2SV_PATH_MAX];
    sv_sidecar_path_(Q2SV_OWNER_LOCAL, 0, NULL, id, 1, rel, sizeof(rel));
    if (rel[0])
        FS_RemoveFileEx(rel, FS_TYPE_REAL | FS_PATH_GAME);
}

/* The working-dataset manifest: migration indexes legacy files once, adoption
 * goes through the manifest, and a cleared dataset can NEVER be resurrected
 * by a stale local file — the exact ADR trap. */
static void fx_dataset_(const q2sv_identity_t *id)
{
    q2sv_identity_t ida, idb;
    q2sv_identity_t saved_id = s_sv.id;

    (void)id;
    fx_(fx_ds_make_local_("dsmapa", 0x11111111u, &ida)
        && fx_ds_make_local_("dsmapb", 0x22222222u, &idb),
        "dataset-fixture-creates-two-legacy-files");

    /* Fresh dataset: migration must index both files with counts+hashes. */
    memset(&s_ds, 0, sizeof(s_ds));
    s_ds.loaded = true;
    s_ds.owner = Q2SV_OWNER_NONE;
    s_ds.epoch = 1;
    s_sv.id = ida;
    sv_ds_migrate_active_mod_();
    fx_(sv_ds_mod_migrated_("fixture"), "dataset-migration-marks-the-mod");
    {
        q2sv_ds_entry_t *ea = sv_ds_find_(&ida);
        q2sv_ds_entry_t *eb = sv_ds_find_(&idb);
        fx_(ea && ea->has_local && ea->regions == 2 && ea->points == 4,
            "dataset-migration-indexes-a-file-with-exact-counts");
        fx_(eb && eb->has_local,
            "dataset-migration-indexes-every-legacy-file");
    }

    /* Adoption resolves through the manifest. */
    sv_doc_load_from_(true);
    fx_(s_sv.doc_loaded && s_sv.doc.num_regions == 2,
        "dataset-entry-adopts-the-local-file");

    /* A second migration attempt must NOT duplicate entries. */
    {
        int n = s_ds.num_entries;
        sv_ds_migrate_active_mod_();
        fx_(s_ds.num_entries == n, "dataset-migration-runs-once-per-mod");
    }

    /* THE resurrection trap: the dataset was replaced/cleared, the stale
     * file still exists on disk — and it may not come back. */
    s_ds.num_entries = 0;
    s_ds.epoch++;
    sv_doc_load_from_(true);
    fx_(fx_ds_local_exists_(&ida) && s_sv.doc_loaded
        && s_sv.doc.num_regions == 0,
        "dataset-stale-local-file-does-not-resurrect");

    /* An authored-EMPTY entry is explicit empty state. */
    sv_ds_note_local_emptied_(&ida);
    {
        q2sv_ds_entry_t *e = sv_ds_find_(&ida);
        fx_(e && !e->has_local && !e->src_generation && e->regions == 0,
            "dataset-authored-empty-entry-is-explicit");
    }
    sv_doc_load_from_(true);
    fx_(s_sv.doc.num_regions == 0, "dataset-authored-empty-adopts-as-empty");

    /* Descriptor round trip: render -> strict parse -> identical fields. */
    {
        char buf[8192];
        q2sv_dataset_t parsed;
        s_ds.owner = Q2SV_OWNER_USER_GLOBAL;
        s_ds.slot = 3;
        size_t n = sv_ds_render_(buf, sizeof(buf));
        fx_(n > 0 && n < sizeof(buf), "dataset-descriptor-renders-bounded");
        fx_(sv_ds_parse_(buf, n, &parsed)
            && parsed.owner == s_ds.owner && parsed.slot == s_ds.slot
            && parsed.epoch == s_ds.epoch && parsed.seq == s_ds.seq
            && parsed.num_entries == s_ds.num_entries
            && parsed.num_migrated == s_ds.num_migrated,
            "dataset-descriptor-round-trips");
        buf[n - 5] = 0;                  /* drop END: strict parse must refuse */
        fx_(!sv_ds_parse_(buf, n - 5, &parsed),
            "dataset-descriptor-rejects-corruption");
    }

    fx_ds_remove_local_(&ida);
    fx_ds_remove_local_(&idb);
    s_sv.id = saved_id;
    sv_doc_clear_();
}

/* The all-map clear: counts, one old-or-new transaction, bounded rollback,
 * injected-failure atomicity, and byte-identical preservation of everything
 * the clear must not touch. */
static void fx_clear_all_(const q2sv_identity_t *id)
{
    q2sv_identity_t m1, m2, m3;
    q2sv_identity_t saved_id = s_sv.id;
    const char *why = NULL;

    (void)id;
    bool old_write = s_fx_local_write;
    s_fx_local_write = true;

    /* Three populated maps in the fixture mod. */
    fx_(fx_ds_make_local_("clma", 0xaaaa0001u, &m1)
        && fx_ds_make_local_("clmb", 0xaaaa0002u, &m2)
        && fx_ds_make_local_("clmc", 0xaaaa0003u, &m3),
        "clear-fixture-creates-three-maps");
    memset(&s_ds, 0, sizeof(s_ds));
    s_ds.loaded = true;
    s_ds.owner = Q2SV_OWNER_NONE;
    s_ds.epoch = 1;
    s_sv.id = m1;
    sv_ds_migrate_active_mod_();
    {
        int cmaps;
        uint32_t cregions, cpoints;
        sv_ds_totals_(&cmaps, &cregions, &cpoints);
        fx_(cmaps == 3 && cregions == 6 && cpoints == 12,
            "clear-fixture-counts-the-whole-dataset");
    }
    sv_doc_load_from_(true);
    fx_(s_sv.doc.num_regions == 2, "clear-fixture-loads-the-current-map");

    /* Every injected stage keeps the OLD dataset fully intact. */
    for (int stage = 1; stage <= 4; stage++) {
        s_sv_clear_fail_stage = stage;
        bool ok = sv_clear_all_maps_(&why);
        s_sv_clear_fail_stage = 0;
        char name[64];
        Q_snprintf(name, sizeof(name),
                   "clear-inject-stage-%d-keeps-the-old-dataset", stage);
        fx_(!ok && s_ds.num_entries == 3
            && fx_ds_local_exists_(&m1) && fx_ds_local_exists_(&m2)
            && fx_ds_local_exists_(&m3),
            name);
    }

    /* The shape library must survive a clear byte-identically. */
    unsigned char shape_sha_before[32] = {0};
    {
        size_t len = 0;
        unsigned char *raw = NULL;
        void **files;
        int count = 0;
        files = FS_ListFiles(Q2SV_DIR "shapes", Q2SV_SHAPE_EXT,
                             FS_TYPE_REAL | FS_PATH_BASE | FS_SEARCH_SAVEPATH,
                             &count);
        if (count > 0)
            raw = sv_read_file_((const char *)files[0], Q2SV_OWNER_USER_GLOBAL,
                                &len);
        if (raw) {
            Q2PROX_CfgSha256Raw(raw, len, shape_sha_before);
            free(raw);
        }
        if (files)
            FS_FreeList(files);
    }

    /* The clean clear: files move into the snapshot, the dataset is empty,
     * the current document is empty, the rollback is offered. */
    fx_(sv_clear_all_maps_(&why), "clear-all-maps-succeeds");
    fx_(s_ds.num_entries == 0 && s_ds.epoch == 2,
        "clear-empties-the-dataset-and-bumps-the-epoch");
    fx_(!fx_ds_local_exists_(&m1) && !fx_ds_local_exists_(&m2)
        && !fx_ds_local_exists_(&m3),
        "clear-removes-every-working-file");
    fx_(s_sv.doc_loaded && s_sv.doc.num_regions == 1
        && s_sv.doc.num_points == 0 && !s_sv.doc.dirty,
        "clear-seeds-one-empty-area-and-stays-clean");
    fx_(s_clear_undo_valid && s_clear_undo_files == 3,
        "clear-offers-one-bounded-rollback");
    /* Re-migration after the clear may NOT resurrect (flags survive). */
    sv_ds_migrate_active_mod_();
    fx_(s_ds.num_entries == 0, "clear-survives-a-migration-attempt");

    /* The rollback restores everything. */
    fx_(sv_clear_all_maps_undo_(&why), "clear-undo-succeeds");
    fx_(s_ds.num_entries == 3 && fx_ds_local_exists_(&m1)
        && fx_ds_local_exists_(&m2) && fx_ds_local_exists_(&m3),
        "clear-undo-restores-files-and-manifest");
    fx_(s_sv.doc.num_regions == 2, "clear-undo-reloads-the-current-map");
    fx_(!sv_clear_all_maps_undo_(&why), "clear-undo-is-one-shot");

    /* Stage 5 (journal finalize) still clears; only the offer is lost. */
    s_sv_clear_fail_stage = 5;
    fx_(sv_clear_all_maps_(&why) && !s_clear_undo_valid,
        "clear-finalize-failure-loses-only-the-undo-offer");
    s_sv_clear_fail_stage = 0;

    /* The shape library is byte-identical after everything above. */
    {
        unsigned char after[32] = {0};
        size_t len = 0;
        unsigned char *raw = NULL;
        void **files;
        int count = 0;
        files = FS_ListFiles(Q2SV_DIR "shapes", Q2SV_SHAPE_EXT,
                             FS_TYPE_REAL | FS_PATH_BASE | FS_SEARCH_SAVEPATH,
                             &count);
        if (count > 0)
            raw = sv_read_file_((const char *)files[0], Q2SV_OWNER_USER_GLOBAL,
                                &len);
        if (raw) {
            Q2PROX_CfgSha256Raw(raw, len, after);
            free(raw);
        }
        if (files)
            FS_FreeList(files);
        fx_(memcmp(shape_sha_before, after, 32) == 0,
            "clear-keeps-the-shape-library-byte-identical");
    }

    /* Leave no fixture residue anywhere. */
    fx_ds_remove_local_(&m1);
    fx_ds_remove_local_(&m2);
    fx_ds_remove_local_(&m3);
    sv_clear_purge_snapshot_();
    s_fx_local_write = old_write;
    s_sv.id = saved_id;
    sv_doc_clear_();
}

static void fx_arm_stamp_template_(void)
{
    memset(&s_shape_stamp, 0, sizeof(s_shape_stamp));
    Q_strlcpy(s_shape_stamp.name, "stamps fixture",
              sizeof(s_shape_stamp.name));
    s_shape_stamp.direction = Q2SV_DIR_UP;
    s_shape_stamp.seed = 0x1234567u;
    for (int i = 0; i < Q2SV_FIELD_COUNT; i++)
        s_shape_stamp.f[i] = q2sv_field_table[i].def;
    s_shape_stamp_armed = true;
    s_shape_stamps_ok = s_shape_stamps_failed = 0;
}

static void fx_default_seed_address_independent_(void)
{
    q2sv_region_t a, b;
    sv_region_defaults_(&a, 0);
    sv_region_defaults_(&b, 0);
    fx_(a.seed != 0 && a.seed == b.seed,
        "default-region-seed-is-address-independent");
}

/* Stamp density: 1/8/32/64 independent placements on REAL visible faces, the
 * counts after every batch, one undo per click, a refused click spending
 * nothing, and save/reload round-tripping the exact counts. */
static void fx_stamps_(int want)
{
    const q2px_surface_topology_t *topo;

    if (want <= 0)
        want = 64;
    if (want > 64)
        want = 64;
    if (cls.state != ca_active || !cl.bsp) {
        fx_(false, "stamps-fixture-needs-an-active-map");
        return;
    }
    if (!sv_resolve_identity_(&s_sv.id)) {
        fx_(false, "stamps-fixture-resolves-the-identity");
        return;
    }
    topo = Q2PX_SurfaceTopology_Ensure(cl.bsp, "surface volumes stamps");
    if (!topo || topo->num_faces <= 0) {
        fx_(false, "stamps-fixture-has-topology");
        return;
    }

    sv_doc_clear_();
    s_sv.doc_loaded = true;
    s_sv.doc.revision = 1;

    fx_default_seed_address_independent_();
    fx_arm_stamp_template_();

    /* Put the first two regions on genuinely visible, separated screen rays.
     * The independence regression can then add a VISIBLE B beside A. */
    int placed = 0;
    int visible_face = -1;
    int visible_faces[2] = { -1, -1 };
    vec3_t visible_points[2];
    int visible_target = want < 2 ? want : 2;
    uint32_t seeds[64];
    int batch_marks[4] = { 1, 8, 32, 64 };
    int batch = 0;
    {
        static const float pick_x[] = { 0.25f, 0.75f, 0.50f, 0.38f, 0.62f };
        static const float pick_y[] = { 0.72f, 0.58f, 0.84f, 0.46f };
        for (int y = 0; y < q_countof(pick_y) && placed < visible_target; y++) {
            for (int x = 0; x < q_countof(pick_x) && placed < visible_target; x++) {
                q2px_topo_rayhit_t hit;
                q2sv_point_t pt;
                if (!sv_pick_((int)(r_config.width * pick_x[x]),
                              (int)(r_config.height * pick_y[y]),
                              &hit, NULL))
                    continue;
                bool separated = true;
                for (int old = 0; old < placed; old++)
                    if (Distance(hit.point, visible_points[old]) < 96.0f) {
                        separated = false;
                        break;
                    }
                if (!separated)
                    continue;
                pt.bsp_face = hit.bsp_face;
                sv_anchor_(&hit, &pt.u, &pt.v);
                if (!sv_shape_stamp_point_(&pt))
                    continue;
                if (visible_face < 0)
                    visible_face = hit.topo_face;
                visible_faces[placed] = hit.topo_face;
                VectorCopy(hit.point, visible_points[placed]);
                seeds[placed++] = s_sv.doc.regions[s_sv.doc.num_regions - 1].seed;
            }
        }

        /* Fallback for a pathological fixture view where every sampled ray
         * misses a markable surface.  Keep a positive view-cone dot here: a
         * behind-camera LoS face is not a visible regression anchor. */
        vec3_t fwd, right, up;
        static const struct { float min_dot, max_dist; } passes[2] = {
            { 0.35f, 1024.0f }, { 0.05f, 1536.0f }
        };
        AngleVectors(cl.refdef.viewangles, fwd, right, up);
        for (int pass = 0; pass < 2 && placed == 0; pass++) {
            for (int i = 0; i < topo->num_faces; i++) {
                const q2px_topo_face_t *f = &topo->faces[i];
                vec3_t origin, T, B, rel, to_face, probe;
                q2sv_point_t pt;
                trace_t tr;
                float dist;

                if (f->normal[2] < 0.7f)
                    continue;
                VectorSubtract(f->center, cl.refdef.vieworg, to_face);
                dist = VectorLength(to_face);
                if (dist < 32.0f || dist > passes[pass].max_dist)
                    continue;
                if (DotProduct(to_face, fwd) / dist < passes[pass].min_dot)
                    continue;
                VectorMA(f->center, 8.0f, f->normal, probe);
                CL_Trace(&tr, cl.refdef.vieworg, probe, vec3_origin,
                         vec3_origin, MASK_SOLID);
                if (tr.fraction < 0.99f)
                    continue;
                Q2PX_SurfaceTopology_FaceBasis(topo, i, origin, T, B);
                VectorSubtract(f->center, origin, rel);
                pt.bsp_face = f->bsp_face_index;
                pt.u = DotProduct(rel, T);
                pt.v = DotProduct(rel, B);
                if (!sv_shape_stamp_point_(&pt))
                    continue;
                visible_face = i;
                seeds[placed++] = s_sv.doc.regions[s_sv.doc.num_regions - 1].seed;
                break;
            }
        }
    }
    fx_(visible_face >= 0,
        "stamps-fixture-anchors-region-zero-on-a-visible-surface");
    while (batch < 4 && placed == batch_marks[batch]) {
        char name[64];
        Q_snprintf(name, sizeof(name),
                   "stamps-batch-%d-has-exact-counts", batch_marks[batch]);
        fx_(s_sv.doc.num_regions == placed
            && s_sv.doc.num_points == placed, name);
        batch++;
    }

    /* Collect the rest ACROSS THE MAP (portal areas included: line of sight is
     * deliberately not required — the runtime leg then proves each area draws
     * under its own PVS identity as the camera moves). */
    for (int i = 0; i < topo->num_faces && placed < want; i++) {
        const q2px_topo_face_t *f = &topo->faces[i];
        if (i == visible_faces[0] || i == visible_faces[1])
            continue;
        if (f->normal[2] < 0.7f)
            continue;
        vec3_t origin, T, B, rel;
        q2sv_point_t pt;
        Q2PX_SurfaceTopology_FaceBasis(topo, i, origin, T, B);
        VectorSubtract(f->center, origin, rel);
        pt.bsp_face = f->bsp_face_index;
        pt.u = DotProduct(rel, T);
        pt.v = DotProduct(rel, B);
        if (!sv_shape_stamp_point_(&pt))
            continue;
        seeds[placed] = s_sv.doc.regions[s_sv.doc.num_regions - 1].seed;
        placed++;
        /* Document counts after every batch size the TZ names. */
        while (batch < 4 && placed == batch_marks[batch]) {
            char name[64];
            Q_snprintf(name, sizeof(name),
                       "stamps-batch-%d-has-exact-counts", batch_marks[batch]);
            fx_(s_sv.doc.num_regions == placed
                && s_sv.doc.num_points == placed, name);
            batch++;
        }
    }
    Com_Printf("SV_FIXTURE_NOTE|placed %d independent stamps\n", placed);
    fx_(placed == want, "stamps-fixture-places-the-requested-count");

    /* Every stamp is an INDEPENDENT region with a unique deterministic seed. */
    {
        bool unique = true;
        for (int i = 0; i < placed && unique; i++)
            for (int j = i + 1; j < placed; j++)
                if (seeds[i] == seeds[j]) {
                    unique = false;
                    break;
                }
        fx_(unique, "stamps-have-unique-deterministic-seeds");
    }

    /* One undo removes exactly ONE stamp. */
    fx_(sv_undo_() && s_sv.doc.num_regions == placed - 1
        && s_sv.doc.num_points == placed - 1,
        "stamps-one-undo-removes-one-stamp");
    fx_(sv_redo_() && s_sv.doc.num_regions == placed,
        "stamps-redo-restores-the-stamp");

    /* A refused click spends no undo and mutates nothing: an invalid face. */
    {
        q2sv_point_t bad;
        unsigned failed0 = s_shape_stamps_failed;
        int undo0 = s_sv.undo_count;
        bad.bsp_face = -1;
        bad.u = bad.v = 0.0f;
        fx_(!sv_shape_stamp_point_(&bad)
            && s_sv.doc.num_regions == placed
            && s_sv.undo_count == undo0
            && s_shape_stamps_failed == failed0 + 1,
            "stamps-refused-click-spends-nothing");
    }

    /* Save and reload round-trip the exact counts (fixture identity so the
     * player's real working copy is never touched). */
    {
        q2sv_identity_t real_id = s_sv.id;
        bool old_write = s_fx_local_write;
        s_fx_local_write = true;
        Q_strlcpy(s_sv.id.mod, "fixture", sizeof(s_sv.id.mod));
        Q_strlcpy(s_sv.id.map, "stamps", sizeof(s_sv.id.map));
        s_sv.id.checksum = 0x57a3057au;
        s_sv.doc.dirty = true;
        sv_save_local_();
        fx_(!s_sv.doc.dirty, "stamps-save-persists-the-document");
        {
            char rel[Q2SV_PATH_MAX];
            unsigned char *raw;
            size_t len = 0;
            q2sv_doc_t parsed;
            const char *why = NULL;
            sv_sidecar_path_(Q2SV_OWNER_LOCAL, 0, NULL, &s_sv.id, 1,
                             rel, sizeof(rel));
            raw = sv_read_file_(rel, Q2SV_OWNER_LOCAL, &len);
            bool ok = raw && sv_parse_(raw, len, &s_sv.id, 0, NULL,
                                       &parsed, &why);
            if (ok) {
                fx_(parsed.num_regions == placed
                    && parsed.num_points == placed,
                    "stamps-reload-restores-the-exact-counts");
                sv_doc_free_(&parsed);
            } else {
                fx_(false, "stamps-reload-restores-the-exact-counts");
            }
            if (raw)
                free(raw);
            FS_RemoveFileEx(rel, FS_TYPE_REAL | FS_PATH_GAME);
        }
        s_fx_local_write = old_write;
        s_sv.id = real_id;
    }

    /* Leave the stamped document RESIDENT for the runtime leg: the caller
     * enables the family and asserts visible contribution per instance. */
    s_shape_stamp_armed = false;
    fx_(sv_resolve_generation_() && s_sv.res_num_regions == placed,
        "stamps-resolve-into-independent-candidates");
}

/* The exact A -> A+B regression.  Unlike fx_stamps_(2), this never clears or
 * reconstructs A: it snapshots the existing authored bytes, appends one B
 * through the real placement seam, and proves A survived byte-for-byte. */
static void fx_stamp_append_one_(void)
{
    const q2px_surface_topology_t *topo;
    q2sv_region_t a_region;
    q2sv_point_t a_point;
    int a_point_index;
    bool placed = false;

    if (cls.state != ca_active || !cl.bsp
        || s_sv.doc.num_regions != 1 || s_sv.doc.num_points != 1
        || s_sv.doc.regions[0].num_points != 1) {
        fx_(false, "append-one-requires-the-existing-A-document");
        return;
    }
    if (!sv_resolve_identity_(&s_sv.id)) {
        fx_(false, "append-one-resolves-the-identity");
        return;
    }
    topo = Q2PX_SurfaceTopology_Ensure(cl.bsp, "surface volumes append one");
    if (!topo || topo->num_faces <= 0) {
        fx_(false, "append-one-has-topology");
        return;
    }

    a_region = s_sv.doc.regions[0];
    a_point_index = a_region.first_point;
    if (a_point_index < 0 || a_point_index >= s_sv.doc.num_points) {
        fx_(false, "append-one-A-point-is-valid");
        return;
    }
    a_point = s_sv.doc.points[a_point_index];

    fx_default_seed_address_independent_();
    fx_arm_stamp_template_();
    {
        /* Start opposite the ray used for A in the standalone stamps fixture;
         * all candidates are real screen rays, hence visible at placement. */
        static const float pick_x[] = {
            0.75f, 0.50f, 0.62f, 0.38f, 0.90f, 0.10f, 0.82f, 0.18f
        };
        static const float pick_y[] = {
            0.72f, 0.58f, 0.84f, 0.46f, 0.64f, 0.90f, 0.36f
        };
        for (int y = 0; y < q_countof(pick_y) && !placed; y++) {
            for (int x = 0; x < q_countof(pick_x) && !placed; x++) {
                q2px_topo_rayhit_t hit;
                q2sv_point_t pt;
                float du, dv;

                if (!sv_pick_((int)(r_config.width * pick_x[x]),
                              (int)(r_config.height * pick_y[y]),
                              &hit, NULL))
                    continue;
                pt.bsp_face = hit.bsp_face;
                sv_anchor_(&hit, &pt.u, &pt.v);
                du = pt.u - a_point.u;
                dv = pt.v - a_point.v;
                /* On one face, FaceBasis is orthonormal: this is exact world
                 * separation in its tangent plane.  A different BSP face is
                 * already an independent source identity. */
                if (pt.bsp_face == a_point.bsp_face
                    && du * du + dv * dv < 96.0f * 96.0f)
                    continue;
                placed = sv_shape_stamp_point_(&pt);
            }
        }
    }
    s_shape_stamp_armed = false;

    fx_(placed && s_sv.doc.num_regions == 2 && s_sv.doc.num_points == 2,
        "append-one-adds-one-visible-separated-B");
    fx_(memcmp(&a_region, &s_sv.doc.regions[0], sizeof(a_region)) == 0
        && memcmp(&a_point, &s_sv.doc.points[a_point_index], sizeof(a_point)) == 0,
        "append-one-keeps-A-region-and-point-byte-identical");
    fx_(placed && s_sv.doc.regions[1].seed != a_region.seed,
        "append-one-gives-B-an-independent-seed");
    fx_(placed && sv_resolve_generation_() && s_sv.res_num_regions == 2,
        "append-one-resolves-A-and-B-without-rebuild");
}

static void fx_coldseed_(void)
{
    const q2px_surface_topology_t *topo;
    const vec3_t up = { 0.0f, 0.0f, 1.0f };

    if (Cvar_VariableInteger("q2prox_config_readonly")) {
        fx_(false, "coldseed-refused-under-the-agent-barrier");
        return;
    }
    if (cls.state != ca_active || !cl.bsp) {
        fx_(false, "coldseed-needs-an-active-map");
        return;
    }
    topo = Q2PX_SurfaceTopology_Ensure(cl.bsp, "surface volumes coldseed");
    if (!topo || topo->num_faces <= 0) {
        fx_(false, "coldseed-has-topology");
        return;
    }
    if (!sv_resolve_identity_(&s_sv.id) || !s_sv.id.valid) {
        fx_(false, "coldseed-resolves-the-identity");
        return;
    }
    s_sv.doc_loaded = true;

    /* One region with one screen-picked SKY-EXIT source point, exactly what a
     * player's saved steam column looks like. */
    sv_doc_free_(&s_sv.doc);
    if (!sv_reserve_regions_(&s_sv.doc, 1)
        || !sv_reserve_points_(&s_sv.doc, 1)) {
        fx_(false, "coldseed-allocates");
        return;
    }
    bool have = false;
    q2px_topo_rayhit_t hit;
    for (int py = 35; py <= 95 && !have; py += 5) {
        for (int px = 5; px <= 95; px += 5) {
            bool sky_exit = false;
            if (!sv_pick_((r_config.width * px) / 100,
                          (r_config.height * py) / 100, &hit, NULL))
                continue;
            sv_source_clearance_(hit.point, up, 1024.0f, &sky_exit);
            if (sky_exit)
                have = true;
            if (have)
                break;
        }
    }
    fx_(have, "coldseed-found-a-sky-exit-floor-point");
    if (!have)
        return;

    q2sv_region_t *r = &s_sv.doc.regions[0];
    sv_region_defaults_(r, 0);
    /* Codex BLOCK-3: the SAVED region carries the unmistakable multi-lobe
     * plume material (the same values the staged sky ring proves in pixels),
     * so the NORMAL dataset load path feeds the split a real saved material
     * and the PO can judge the boundary live: seed, then load the map with
     * the master on. */
    r->f[Q2SV_F_SOURCE_WIDTH] = 2.0f;
    r->f[Q2SV_F_SIZE]         = 1.4f;
    r->f[Q2SV_F_DENSITY]      = 2.5f;
    r->f[Q2SV_F_OPACITY]      = 0.85f;
    r->f[Q2SV_F_PLUME_HEIGHT] = 1024.0f;
    r->f[Q2SV_F_RISE_SPEED]   = 128.0f;
    r->f[Q2SV_F_LIFETIME]     = 12.0f;
    sv_clamp_region_(r);
    r->first_point = 0;
    r->num_points = 1;
    s_sv.doc.points[0].bsp_face = hit.bsp_face;
    {
        vec3_t o, T, B, rel;
        Q2PX_SurfaceTopology_FaceBasis(topo, hit.topo_face, o, T, B);
        VectorSubtract(hit.point, o, rel);
        s_sv.doc.points[0].u = DotProduct(rel, T);
        s_sv.doc.points[0].v = DotProduct(rel, B);
    }
    s_sv.doc.num_regions = 1;
    s_sv.doc.num_points = 1;
    s_sv.doc.revision = 1;
    s_sv.doc.struct_revision++;
    s_sv.doc.dirty = true;
    sv_resolve_generation_();
    fx_(s_sv.res_valid && s_sv.res_num_sources > 0,
        "coldseed-resolves-the-source");

    /* The PRODUCTION persistence path: transactional local write + dataset
     * descriptor commit.  sv_save_local_ requires renderer residency first;
     * this seeding process runs with the master ON, so wait was given by the
     * driver script before this command. */
    bool saved = sv_save_local_();
    fx_(saved && !s_sv.doc.dirty, "coldseed-saves-through-production-path");
    {
        char rel[Q2SV_PATH_MAX];
        sv_sidecar_path_(Q2SV_OWNER_LOCAL, 0, NULL, &s_sv.id, 1,
                         rel, sizeof(rel));
        int len = FS_LoadFileEx(rel, NULL, FS_TYPE_REAL | FS_PATH_GAME,
                                TAG_FILESYSTEM);
        fx_(len > 0, "coldseed-working-file-exists-on-disk");
        const q2sv_ds_entry_t *e = sv_ds_find_(&s_sv.id);
        fx_(e && e->has_local, "coldseed-dataset-entry-committed");
    }
}

void CL_AvfxSurfaceVolumes_Fixture_f(void)
{
    q2sv_identity_t id;
    const bool sky_request = Cmd_Argc() > 1
                          && !Q_stricmp(Cmd_Argv(1), "sky");
    if (Cmd_Argc() > 1 && !Q_stricmp(Cmd_Argv(1), "envcover")) {
        /* Codex BLOCK-1.3: per-term shader-support proof of the rejection
         * envelope at EXTREME legal values.  For each motion term a scenario
         * sets ONLY that term high and asserts the production envelope
         * (renderer export) contains the shader's analytic maximum
         * displacement for it — the analytic references below mirror the
         * shader formulas term by term (jitter jr_amp, drift 96 cap,
         * spread walk 0.8*r_src+0.45*reach, turbulence 1.5*16*amt per
         * component, radius incl. size variation and spread inflation, face
         * lift <= radius).  The envelope is direction-agnostic (a full cube
         * half-extent), which the wall+UP and ceiling+MIXED scenarios
         * assert explicitly. */
        extern bool R_AvfxSurfaceVolumes_DebugCaptureBounds(
            const r_avfx_sv_region_t *r, const r_avfx_sv_source_t *src,
            float out_mins[3], float out_maxs[3]);
        s_fx_cases = s_fx_failed = 0;
        struct {
            const char *name;
            float width, size, sizevar, spread, plume, drift, life, turb;
        } sc[] = {
            { "jitter",  8.0f, 0.1f, 0.0f, 0.0f, 1.0f,   0.0f, 1.0f,  0.0f },
            { "drift",   0.1f, 0.1f, 0.0f, 0.0f, 1.0f, 200.0f, 60.0f, 0.0f },
            { "spread",  8.0f, 0.1f, 0.0f, 1.0f, 1024.0f, 0.0f, 1.0f, 0.0f },
            { "turb",    0.1f, 0.1f, 0.0f, 0.0f, 1.0f,   0.0f, 1.0f,  4.0f },
            { "radius",  8.0f, 8.0f, 1.0f, 1.0f, 1.0f,   0.0f, 1.0f,  0.0f },
            { "plume",   0.1f, 0.1f, 0.0f, 0.0f, 1024.0f, 0.0f, 1.0f, 0.0f },
            { "all-max", 8.0f, 8.0f, 1.0f, 1.0f, 1024.0f, 200.0f, 60.0f, 4.0f },
        };
        static const struct { const char *name; float n[3]; uint8_t dir; }
        aims[] = {
            { "floor-up",     { 0, 0, 1 },  Q2SV_DIR_UP },
            { "wall-up",      { 1, 0, 0 },  Q2SV_DIR_UP },
            { "ceiling-mixed",{ 0, 0, -1 }, Q2SV_DIR_MIXED },
        };
        for (int si = 0; si < (int)q_countof(sc); si++) {
            for (int ai = 0; ai < (int)q_countof(aims); ai++) {
                q2sv_region_t authored;
                r_avfx_sv_region_t row;
                r_avfx_sv_source_t src;
                float mn[3], mx[3];
                char what[96];
                sv_region_defaults_(&authored, 0);
                authored.direction = aims[ai].dir;
                authored.f[Q2SV_F_SOURCE_WIDTH]   = sc[si].width;
                authored.f[Q2SV_F_SIZE]           = sc[si].size;
                authored.f[Q2SV_F_SIZE_VARIATION] = sc[si].sizevar;
                authored.f[Q2SV_F_SPREAD]         = sc[si].spread;
                authored.f[Q2SV_F_PLUME_HEIGHT]   = sc[si].plume;
                authored.f[Q2SV_F_DRIFT_SPEED]    = sc[si].drift;
                authored.f[Q2SV_F_LIFETIME]       = sc[si].life;
                authored.f[Q2SV_F_TURB_AMOUNT]    = sc[si].turb;
                sv_clamp_region_(&authored);
                memset(&row, 0, sizeof(row));
                row.first_source = 0;
                row.num_sources = 1;
                row.direction = authored.direction;
                sv_fill_region_scalars_(&authored, &row);
                memset(&src, 0, sizeof(src));
                VectorSet(src.origin, 512.0f, -512.0f, 128.0f);
                VectorCopy(aims[ai].n, src.normal);
                src.radius = 24.0f;
                src.clearance = row.plume_height;
                src.sky_exit = false;
                if (!R_AvfxSurfaceVolumes_DebugCaptureBounds(&row, &src,
                                                             mn, mx)) {
                    Q_snprintf(what, sizeof(what),
                               "envcover-%s-%s-envelope-valid",
                               sc[si].name, aims[ai].name);
                    fx_(false, what);
                    continue;
                }
                /* Analytic shader support, mirrored term by term. */
                float r_src = 24.0f * row.source_width;
                float jit = fminf(r_src, 48.0f);
                float clr = fminf(row.plume_height,
                                  fmaxf(src.clearance, 1.0f));
                float drift = fminf(row.drift_speed
                                    * fmaxf(row.lifetime, 0.05f), 96.0f);
                float spreadw = row.spread * (0.8f * r_src + 0.45f * clr);
                float turb1 = 1.5f * 16.0f * row.turbulence_amount;
                float radius = fmaxf(r_src * row.size
                                     * (1.0f + 0.5f * row.size_variation),
                                     2.0f)
                             * (1.0f + 0.35f * row.spread);
                /* Worst per-axis displacement: every term can project fully
                 * onto one axis except turbulence (per-component 1.5*16*amt)
                 * and the sphere+lift (2*radius). */
                float need = jit + clr + drift + spreadw + turb1
                           + 2.0f * radius;
                bool contain = true;
                for (int a = 0; a < 3 && contain; a++)
                    contain = (src.origin[a] - mn[a]) >= need - 0.5f
                           && (mx[a] - src.origin[a]) >= need - 0.5f;
                Q_snprintf(what, sizeof(what),
                           "envcover-%s-%s-contains-shader-support",
                           sc[si].name, aims[ai].name);
                fx_(contain, what);
            }
        }
        Com_Printf("SV_FIXTURE_RESULT|%d|%d\n", s_fx_cases, s_fx_failed);
        return;
    }
    if (Cmd_Argc() > 1 && !Q_stricmp(Cmd_Argv(1), "pvscover")) {
        /* Codex BLOCK-1 coverage proof: the CLIENT's authoritative live
         * bounds must contain the real emission column for wall+UP and
         * ceiling+MIXED sources, and the renderer's conservative set must
         * cover EVERY interior point of those bounds (or fail open).  The
         * long-column and overflow properties are asserted directly. */
        extern int R_AvfxSurfaceVolumes_DebugBoxClusters(
            const float mins[3], const float maxs[3],
            int *out, int cap, bool *fail_open);
        s_fx_cases = s_fx_failed = 0;
        const q2px_surface_topology_t *topo =
            Q2PX_SurfaceTopology_Ensure(cl.bsp, "surface volumes pvscover");
        if (cls.state != ca_active || !cl.bsp || !topo
            || topo->num_faces <= 0) {
            fx_(false, "pvscover-needs-an-active-map");
            Com_Printf("SV_FIXTURE_RESULT|%d|%d\n", s_fx_cases, s_fx_failed);
            return;
        }
        int wall_tf = -1, ceil_tf = -1, floor_tf = -1;
        for (int i = 0; i < topo->num_faces; i++) {
            const q2px_topo_face_t *f = &topo->faces[i];
            if (wall_tf < 0 && fabsf(f->normal[2]) < 0.30f)
                wall_tf = i;
            if (ceil_tf < 0 && f->normal[2] < -0.70f)
                ceil_tf = i;
            if (floor_tf < 0 && f->normal[2] > 0.70f)
                floor_tf = i;
            if (wall_tf >= 0 && ceil_tf >= 0 && floor_tf >= 0)
                break;
        }
        fx_(wall_tf >= 0 && ceil_tf >= 0 && floor_tf >= 0,
            "pvscover-finds-wall-ceiling-floor-faces");
        struct { int tf; uint8_t dir; const char *name; } cases[] = {
            { wall_tf,  Q2SV_DIR_UP,     "wall-up" },
            { ceil_tf,  Q2SV_DIR_MIXED,  "ceiling-mixed" },
            { floor_tf, Q2SV_DIR_NORMAL, "floor-normal" },
        };
        for (int ci = 0; ci < (int)q_countof(cases); ci++) {
            if (cases[ci].tf < 0)
                continue;
            const q2px_topo_face_t *f = &topo->faces[cases[ci].tf];
            q2sv_region_t authored;
            r_avfx_sv_source_t src;
            r_avfx_sv_region_t row;
            char what[96];
            memset(&src, 0, sizeof(src));
            memset(&row, 0, sizeof(row));
            sv_region_defaults_(&authored, 0);
            authored.direction = cases[ci].dir;
            authored.f[Q2SV_F_PLUME_HEIGHT] = 512.0f;
            sv_clamp_region_(&authored);
            VectorCopy(f->center, src.origin);
            VectorCopy(f->normal, src.normal);
            src.radius = 24.0f;
            {
                vec3_t dir;
                sv_emission_dir_(&authored, src.normal, dir);
                src.clearance = sv_source_clearance_(src.origin, dir,
                                                     512.0f, NULL);
                /* The authoritative bounds come from the SAME production
                 * path every resolve uses. */
                row.first_source = 0;
                row.num_sources = 1;
                row.direction = authored.direction;
                sv_fill_region_scalars_(&authored, &row);
                sv_region_bounds_(&authored, &src, &row);
                /* 1) the client bounds contain the REAL emission line. */
                vec3_t tip;
                VectorMA(src.origin, src.clearance * 0.9f, dir, tip);
                bool inside = true;
                for (int a = 0; a < 3; a++)
                    inside = inside && tip[a] >= row.mins[a] - 1.0f
                                    && tip[a] <= row.maxs[a] + 1.0f;
                Q_snprintf(what, sizeof(what),
                           "pvscover-%s-bounds-contain-the-emission-line",
                           cases[ci].name);
                fx_(inside, what);
                /* 2) the renderer's conservative set covers every interior
                 *    grid point of those bounds, or fails open. */
                int set[16];
                bool fail_open = false;
                int n = R_AvfxSurfaceVolumes_DebugBoxClusters(
                    row.mins, row.maxs, set, 16, &fail_open);
                bool covered = true;
                int distinct = 0;
                for (int gx = 0; gx <= 4 && covered; gx++)
                for (int gy = 0; gy <= 4 && covered; gy++)
                for (int gz = 0; gz <= 4 && covered; gz++) {
                    vec3_t pt;
                    pt[0] = row.mins[0] + (row.maxs[0] - row.mins[0]) * gx / 4.0f;
                    pt[1] = row.mins[1] + (row.maxs[1] - row.mins[1]) * gy / 4.0f;
                    pt[2] = row.mins[2] + (row.maxs[2] - row.mins[2]) * gz / 4.0f;
                    int cluster = BSP_PointLeaf(cl.bsp->nodes, pt)->cluster;
                    if (cluster < 0)
                        continue;
                    bool have = false;
                    for (int c = 0; c < n; c++)
                        if (set[c] == cluster) { have = true; break; }
                    if (!have && !fail_open)
                        covered = false;
                }
                (void)distinct;
                Q_snprintf(what, sizeof(what),
                           "pvscover-%s-set-covers-every-interior-point",
                           cases[ci].name);
                fx_(covered, what);
                Com_Printf("SVPVSCOVER|%s|clearance=%.0f|clusters=%d|"
                           "fail_open=%d\n", cases[ci].name,
                           src.clearance, n, fail_open ? 1 : 0);
                /* 3) long column: a 512u clearance must yield MORE clusters
                 *    than any five-point probe could, or fail open. */
                if (cases[ci].tf == floor_tf && src.clearance > 400.0f)
                    fx_(fail_open || n > 5,
                        "pvscover-long-column-exceeds-five-point-sampling");
            }
        }
        /* 4) overflow: a map-sized box must fail OPEN, never truncate. */
        {
            int set[16];
            bool fail_open = false;
            vec3_t mins = { -4096.0f, -4096.0f, -4096.0f };
            vec3_t maxs = { 4096.0f, 4096.0f, 4096.0f };
            int n = R_AvfxSurfaceVolumes_DebugBoxClusters(
                mins, maxs, set, 16, &fail_open);
            fx_(fail_open && n == 0,
                "pvscover-map-sized-box-fails-open");
        }
        Com_Printf("SV_FIXTURE_RESULT|%d|%d\n", s_fx_cases, s_fx_failed);
        return;
    }
    if (Cmd_Argc() > 1 && !Q_stricmp(Cmd_Argv(1), "pvsprobe")) {
        /* READ-ONLY evidence probe for the approach-vanish class (PO
         * 2026-08-15, Bugs/4): for the CURRENT resolved document, compare
         * floor-only PVS sampling (origin+8 — the old renderer rule) with
         * whole-column sampling, then count the camera CLUSTERS from which
         * the old rule culls a region whose column the new rule keeps.
         * Every such cluster is a spot on this map where the player watched
         * this steam vanish while it stood in plain sight. */
        s_fx_cases = s_fx_failed = 0;
        if (cls.state != ca_active || !cl.bsp || !cl.bsp->vis
            || !s_sv.res_valid || s_sv.res_num_regions <= 0) {
            fx_(false, "pvsprobe-needs-an-active-resolved-map");
            Com_Printf("SV_FIXTURE_RESULT|%d|%d\n", s_fx_cases, s_fx_failed);
            return;
        }
        int vanish_total = 0, cams_total = 0;
        for (int rgn = 0; rgn < s_sv.res_num_regions; rgn++) {
            const r_avfx_sv_region_t *rr = &s_sv.res_regions[rgn];
            enum { PROBE_CAP = 64 };
            int old_set[PROBE_CAP], old_n = 0;
            int new_set[PROBE_CAP], new_n = 0;
            bool new_overflow = false;
            for (int k = 0; k < rr->num_sources; k++) {
                const r_avfx_sv_source_t *src =
                    &s_sv.res_sources[rr->first_source + k];
                static const float fracs[] = { 0.0f, 0.25f, 0.5f, 0.75f, 1.0f };
                for (int f = 0; f < (int)q_countof(fracs); f++) {
                    vec3_t probe;
                    float along = 8.0f + fracs[f]
                                * (src->clearance > 16.0f
                                       ? src->clearance - 16.0f : 0.0f);
                    VectorMA(src->origin, along, src->normal, probe);
                    int cluster =
                        BSP_PointLeaf(cl.bsp->nodes, probe)->cluster;
                    bool have;
                    if (cluster < 0)
                        continue;
                    if (f == 0) {
                        have = false;
                        for (int c = 0; c < old_n; c++)
                            if (old_set[c] == cluster) { have = true; break; }
                        if (!have && old_n < PROBE_CAP)
                            old_set[old_n++] = cluster;
                    }
                    have = false;
                    for (int c = 0; c < new_n; c++)
                        if (new_set[c] == cluster) { have = true; break; }
                    if (!have) {
                        if (new_n < PROBE_CAP)
                            new_set[new_n++] = cluster;
                        else
                            new_overflow = true;
                    }
                }
            }
            int vanish = 0, cams = 0;
            visrow_t vis;
            int num_clusters = cl.bsp->vis->numclusters;
            for (int cam = 0; cam < num_clusters; cam++) {
                bool sees_old = false, sees_new = new_overflow;
                BSP_ClusterVis(cl.bsp, &vis, cam, DVIS_PVS);
                for (int c = 0; c < old_n && !sees_old; c++)
                    sees_old = Q_IsBitSet(vis.b, old_set[c]) != 0;
                for (int c = 0; c < new_n && !sees_new; c++)
                    sees_new = Q_IsBitSet(vis.b, new_set[c]) != 0;
                cams++;
                if (!sees_old && sees_new)
                    vanish++;
            }
            Com_Printf("SVPVSPROBE|region=%d|floor_clusters=%d|"
                       "column_clusters=%d%s|vanish_cams=%d|cams=%d\n",
                       rgn, old_n, new_n, new_overflow ? "+overflow" : "",
                       vanish, cams);
            vanish_total += vanish;
            cams_total = cams;
        }
        fx_(true, "pvsprobe-computed");
        Com_Printf("SVPVSPROBE|TOTAL|vanish_cams=%d|map_cams=%d\n",
                   vanish_total, cams_total);
        Com_Printf("SV_FIXTURE_RESULT|%d|%d\n", s_fx_cases, s_fx_failed);
        return;
    }
    if (Cmd_Argc() > 1 && !Q_stricmp(Cmd_Argv(1), "coldseed")) {
        /* Deliberately OUTSIDE the descriptor guard: persistence is the whole
         * point, and the barrier refusal above keeps agent launches on the
         * player's tree impossible. */
        s_fx_cases = s_fx_failed = 0;
        fx_coldseed_();
        Com_Printf("SV_FIXTURE_RESULT|%d|%d\n", s_fx_cases, s_fx_failed);
        return;
    }
    if (!sky_request)
        s_fx_sky_active_slot = -1;
    /* The dataset descriptor is ONE global player-owned file.  Every fixture
     * path runs against the in-memory copy only and restores it afterwards,
     * so a fixture can never replace the player's active dataset. */
    static q2sv_dataset_t ds_saved;
    ds_saved = s_ds;
    s_fx_ds_guard = true;

    s_fx_cases = s_fx_failed = 0;

    if (Cmd_Argc() > 1 && !Q_stricmp(Cmd_Argv(1), "input")) {
        fx_input_();
        goto done;
    }
    if (Cmd_Argc() > 1 && !Q_stricmp(Cmd_Argv(1), "map")) {
        fx_map_();
        goto done;
    }
    if (Cmd_Argc() > 1 && !Q_stricmp(Cmd_Argv(1), "sky")) {
        int variant = 0;
        if (Cmd_Argc() > 2 && !Q_stricmp(Cmd_Argv(2), "solid"))
            variant = 1;
        else if (Cmd_Argc() > 2 && !Q_stricmp(Cmd_Argv(2), "mixed"))
            variant = 2;
        else if (Cmd_Argc() > 2 && !Q_stricmp(Cmd_Argv(2), "hidden"))
            variant = 3;
        else if (Cmd_Argc() > 2 && !Q_stricmp(Cmd_Argv(2), "door"))
            variant = 4;
        fx_sky_(variant);
        goto done;
    }
    if (Cmd_Argc() > 1 && !Q_stricmp(Cmd_Argv(1), "bundle")) {
        fx_map_();
        fx_bundle_();
        goto done;
    }
    if (Cmd_Argc() > 1 && !Q_stricmp(Cmd_Argv(1), "stamps")) {
        fx_stamps_(Cmd_Argc() > 2 ? atoi(Cmd_Argv(2)) : 64);
        goto done;
    }
    if (Cmd_Argc() > 1 && !Q_stricmp(Cmd_Argv(1), "append-one")) {
        fx_stamp_append_one_();
        goto done;
    }

    memset(&id, 0, sizeof(id));
    Q_strlcpy(id.mod, "fixture", sizeof(id.mod));
    Q_strlcpy(id.map, "fixture", sizeof(id.map));
    id.checksum = 0x5a5a5a5au;
    id.valid = true;

    fx_container_(&id);
    fx_clamp_();
    fx_reference_();
    fx_transaction_(&id);
    fx_owner_routes_(&id);
    fx_persist_(&id);
    fx_shapes_();
    fx_undo_();
    fx_dataset_(&id);
    fx_clear_all_(&id);

done:
    s_fx_ds_guard = false;
    s_ds = ds_saved;
    Com_Printf("SV_FIXTURE_RESULT|%d|%d\n", s_fx_cases, s_fx_failed);
}

/* ================================================================== */
/* Lifecycle                                                          */
/* ================================================================== */

void CL_AvfxSurfaceVolumes_MapChanged(void)
{
    if (!s_sv.initialized)
        return;
    sv_editor_close_();
    sv_save_local_();                    /* flush BEFORE the drop, like Drawing */
    sv_doc_clear_();
    memset(&s_sv.id, 0, sizeof(s_sv.id));
    s_load_failed = false;
}

void CL_AvfxSurfaceVolumes_BeforeGamedirChange(void)
{
    if (!s_sv.initialized)
        return;
    /* The working copy belongs to the OLD mod: flush it to the old mod's path
     * BEFORE the root moves, then drop — never route it into the new mod. */
    sv_editor_close_();
    sv_save_local_();
    sv_doc_clear_();
    memset(&s_sv.id, 0, sizeof(s_sv.id));
    sv_refs_reset_(Q2SV_OWNER_NONE, 0, NULL);
    s_sv.owner = Q2SV_OWNER_NONE;
    s_sv.owner_slot = 0;
}

void CL_AvfxSurfaceVolumes_Init(void)
{
    if (s_sv.initialized)
        return;
    memset(&s_sv, 0, sizeof(s_sv));
    s_sv.selected = -1;
    s_slider_act = -1;                   /* 0 is a valid field index */
    s_sel_field = -1;
    s_drag_move = false;
    s_drag_resize = 0;
    s_sv.initialized = true;
    sv_register_cvars_();
    Cmd_AddCommand("avfx_surface_volumes_editor", sv_editor_f);
    Cmd_AddCommand("avfx_surface_volumes_save", sv_save_f);
    Cmd_AddCommand("avfx_surface_volumes_revert", sv_revert_f);
    Cmd_AddCommand("avfx_surface_volumes_info", sv_info_f);
    Cmd_AddCommand("avfx_surface_volumes_clear_map", sv_clear_map_f);
    Cmd_AddCommand("avfx_surface_volumes_clear_all_maps", sv_clear_all_f);
    Cmd_AddCommand("avfx_surface_volumes_clear_all_maps_undo",
                   sv_clear_all_undo_f);
    Cmd_AddCommand("avfx_surface_volumes_fixture", CL_AvfxSurfaceVolumes_Fixture_f);
}

void CL_AvfxSurfaceVolumes_Shutdown(void)
{
    if (!s_sv.initialized)
        return;
    Cmd_RemoveCommand("avfx_surface_volumes_editor");
    Cmd_RemoveCommand("avfx_surface_volumes_save");
    Cmd_RemoveCommand("avfx_surface_volumes_revert");
    Cmd_RemoveCommand("avfx_surface_volumes_info");
    Cmd_RemoveCommand("avfx_surface_volumes_clear_map");
    Cmd_RemoveCommand("avfx_surface_volumes_clear_all_maps");
    Cmd_RemoveCommand("avfx_surface_volumes_clear_all_maps_undo");
    Cmd_RemoveCommand("avfx_surface_volumes_fixture");
    sv_save_local_();                    /* quitting the game keeps the tweaks */
    sv_doc_clear_();
    s_sv.initialized = false;
}
