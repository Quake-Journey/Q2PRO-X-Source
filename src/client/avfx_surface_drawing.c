/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

/*
 * avfx_surface_drawing.c — AVFX Surface Materials: Drawing / Рисование.
 *
 * ONE deep client module.  It owns:
 *
 *   - the authoritative VECTOR document (layers, strokes, face-local anchors);
 *   - the strict, non-executable Q2DR v1 container and its parser;
 *   - per-mod / per-map / per-BSP-checksum storage with an atomic publish;
 *   - undo / redo transactions;
 *   - exact surface picking through the ONE topology authority;
 *   - the editor overlay and its input ownership;
 *   - CPU raster staging for the derived pages the renderer composes.
 *
 * It owns NO GL: derived page residency and the final composition belong to the
 * existing refresh-side Surface Materials module and its single BSP draw seam.
 *
 * Three properties are load-bearing and are asserted by
 * tools/check_avfx_surface_drawing_contract.py rather than left to review:
 *
 *   1. the camera is frozen for the WHOLE of Paint mode, because the module
 *      declares itself in IN_GetCurrentGrab() and the platform layer therefore
 *      never drains a raw delta at all (see drawing_input_barrier_);
 *   2. the container is a BYTE contract, so the open flags are part of it and
 *      are checked at the call site — an injected storage seam cannot see them
 *      (Hard Rule #51, the FS_FLAG_TEXT defect this project already paid for);
 *   3. everything is inert when the family master is off and the editor is
 *      closed — no document, filesystem, topology or raster work at all.
 */

#include "client.h"
#include "avfx_surface_drawing.h"
#include "avfx.h"
#include "avfx_surface_materials.h"
#include "dialog_pixels.h"
#include "interface_font.h"
#include "common/files.h"
#include "common/async.h"
#include "common/zone.h"
#include "common/q2prox_surface_topology.h"
#include "common/q2prox_config_ownership.h"

#include <stdio.h>
#include <stdatomic.h>

static const char *L_(const char *en, const char *ru);

/* ================================================================== */
/* Constants                                                          */
/* ================================================================== */

#define Q2DR_DIR            "q2pro-x/surface_drawings/"
#define Q2DR_BACKUP_DIR     "q2pro-x/surface_drawings/backups/"
#define Q2DR_EXT            ".q2draw"
#define Q2DR_BACKUPS        3

#define Q2DR_HEADER_BYTES   128

/* Chunk ids, ASCII so a hexdump is readable without a tool. */
#define Q2DR_CHUNK_META     MakeRawLong('M', 'E', 'T', 'A')
#define Q2DR_CHUNK_LAYR     MakeRawLong('L', 'A', 'Y', 'R')
#define Q2DR_CHUNK_STRK     MakeRawLong('S', 'T', 'R', 'K')
#define Q2DR_CHUNK_PNTS     MakeRawLong('P', 'N', 'T', 'S')
#define Q2DR_CHUNK_INDX     MakeRawLong('I', 'N', 'D', 'X')
/* v2: the mod + map identity as STRINGS.  v1 wrote only their lengths into the
 * header, so nothing on disk actually stated which mod and map a file belonged
 * to and the parser could not check it. */
#define Q2DR_CHUNK_IDNT     MakeRawLong('I', 'D', 'N', 'T')
/* v3: the effect-group table and the canonical contour regions. */
#define Q2DR_CHUNK_EFCT     MakeRawLong('E', 'F', 'C', 'T')
#define Q2DR_CHUNK_REGN     MakeRawLong('R', 'E', 'G', 'N')

/* Brush shapes — a fixed public vocabulary, never reordered. */
enum {
    Q2DR_SHAPE_PENCIL_HARD = 0,
    Q2DR_SHAPE_BRUSH_SOFT,
    Q2DR_SHAPE_SQUARE,
    Q2DR_SHAPE_CHISEL,
    Q2DR_SHAPE_PENCIL_FINE,
    Q2DR_SHAPE_COUNT
};

/* Tool ids are a PUBLIC vocabulary: they are stored in every document, so
 * 0 and 1 keep their meaning for ever.  The order the player sees is a
 * separate presentation list (brush, fill, eraser). */
/* Drawing style: what the two ends of a drag MEAN.  Freehand is the default
 * and is the accepted behaviour; every other style takes the press point and
 * the release point and lays that figure with the current brush.
 *
 * This is editor state, not document state: a committed stroke is just points,
 * so a document never has to know which style produced it. */
enum {
    Q2DR_STYLE_FREE = 0,
    Q2DR_STYLE_LINE,
    Q2DR_STYLE_CIRCLE,
    Q2DR_STYLE_ELLIPSE,
    Q2DR_STYLE_SQUARE,
    Q2DR_STYLE_RECT,
};
#define Q2DR_STYLE_COUNT 6

/* APPEND ONLY.  These ids are on disk in every saved document, so a new tool
 * takes the next free number and the presentation order lives in s_tool_order,
 * never in the numbering. */
enum { Q2DR_TOOL_BRUSH = 0, Q2DR_TOOL_ERASER = 1, Q2DR_TOOL_FILL = 2,
       Q2DR_TOOL_CONTOUR_FILL = 3 };
#define Q2DR_TOOL_COUNT 4

/* World-unit brush bounds.  A stroke is measured in world units, so one saved
 * line has ONE physical thickness and simply looks smaller at distance; it never
 * inflates with screen resolution or FOV. */
#define Q2DR_BRUSH_MIN_WU   0.5f
#define Q2DR_BRUSH_MAX_WU   64.0f

/* Bounded per-frame input work (TZ §4.4): queued events are coalesced, endpoints
 * are preserved, and a stroke can never grow an unbounded tail. */
#define Q2DR_MAX_PICKS_PER_FRAME    24
#define Q2DR_MAX_QUEUED_MOTION      256

#define Q2DR_PICK_RANGE_WU  8192.0f

/* Undo window: bounded in memory, and it never deletes committed content that
 * is already outside the window. */
#define Q2DR_UNDO_MAX       64

/* ================================================================== */
/* Document model                                                     */
/* ================================================================== */

typedef struct {
    int32_t bsp_face;       /* exact BSP face id, valid only inside this checksum */
    float   u, v;           /* canonical face-local plane coordinates */
    float   coverage;       /* 0..1 sampled pressure/coverage */
} q2dr_point_t;

typedef struct {
    uint32_t layer_id;
    uint8_t  tool;          /* Q2DR_TOOL_* */
    uint8_t  shape;         /* Q2DR_SHAPE_* */
    uint8_t  rgba[4];
    float    size_wu;
    float    hardness;      /* 0..1 */
    float    opacity;       /* 0..1 */
    int32_t  first_point;
    int32_t  num_points;
    /* v3.  0 == STATIC, and a v1/v2 document migrates to exactly that, which is
     * why the field can be appended without changing any old pixel. */
    uint32_t effect_group;
    uint32_t region_id;     /* 0 == none; a Contour Fill names its region */
} q2dr_stroke_t;

/* One effect group.  Identity is the id: strokes reference it, so tuning a
 * slider changes every member at once and the phase stays shared - that is
 * what makes a multi-stroke arrow blink as ONE object. */
typedef struct {
    uint32_t id;            /* non-zero and unique; 0 is the static sentinel */
    uint32_t flags;         /* Q2DR_EFFECT_* */
    float    blink_hz;
    float    blink_depth;   /* 0..1 fade depth at the dimmest point */
    float    deform_hz;
    float    deform_wu;
    uint32_t phase_seed;    /* deterministic; saved, so a reload keeps the phase */
} q2dr_effect_t;

/* One loop of a resolved contour region, in canonical face-local coordinates.
 * Outer loops and holes are distinguished explicitly rather than by winding
 * alone, so a validator never has to guess. */
typedef struct {
    int32_t  first_point;   /* into doc.region_points */
    int32_t  num_points;
    uint8_t  is_hole;
} q2dr_loop_t;

/* An authoritative contour region: vector geometry, never a bitmap copy. */
typedef struct {
    uint32_t id;            /* non-zero, unique, referenced by a stroke */
    int32_t  bsp_face;      /* the face whose canonical basis the loops use */
    int32_t  first_loop;
    int32_t  num_loops;
} q2dr_region_t;

/* Region loop vertex: canonical face-local (u,v), same frame as an anchor. */
typedef struct {
    float u, v;
} q2dr_uv_t;

typedef struct {
    uint32_t id;
    char     name[Q2DR_MAX_NAME + 1];
    uint8_t  visible;
    float    opacity;       /* 0..1 */
    int32_t  order;         /* ascending = composed later */
} q2dr_layer_t;

typedef struct {
    q2dr_layer_t  *layers;
    int            num_layers, cap_layers;
    q2dr_stroke_t *strokes;
    int            num_strokes, cap_strokes;
    q2dr_point_t  *points;
    int            num_points, cap_points;

    /* v3 tables.  Empty for a static document, which is what keeps the static
     * fast path byte-identical to the accepted build. */
    q2dr_effect_t *effects;
    int            num_effects, cap_effects;
    q2dr_region_t *regions;
    int            num_regions, cap_regions;
    q2dr_loop_t   *loops;
    int            num_loops, cap_loops;
    q2dr_uv_t     *region_points;
    int            num_region_points, cap_region_points;

    float          opacity;         /* whole-document opacity */
    uint32_t       next_layer_id;
    /* Which allocator owns the arrays.  A snapshot handed to a background
     * worker lives on the C heap: the Zone allocator is main-thread-only and
     * a worker growing a Zone-backed table (drawing_contour_apply_doc_ on a
     * capacity boundary) raced the main thread inside Z_Realloc (Codex B1,
     * 2026-08-06).  The flag travels with the struct on assignment. */
    bool           heap_c;
    uint32_t       next_effect_id;
    uint32_t       next_region_id;
    uint32_t       revision;        /* monotonic; every receiver reads ONE value */
    int            repaired_dup_layers;  /* >0: loaded with colliding layer ids */
    bool           migrated_from_v1;     /* read through the legacy path */
    bool           dirty;
} q2dr_doc_t;

/* Identity: the exact mod + normalized map name + BSP checksum.  A document is
 * only ever applied when all three match, so a rebuilt map under the same name
 * selects a different file and old face ids are never auto-applied. */
typedef struct {
    char     mod[MAX_QPATH];
    char     map[MAX_QPATH];
    unsigned checksum;
    int      face_count;
    uint32_t topo_schema;
    bool     valid;
} q2dr_identity_t;

/* ================================================================== */
/* Module state                                                       */
/* ================================================================== */

typedef enum { Q2DR_MODE_PAINT = 0, Q2DR_MODE_NAVIGATE = 1 } q2dr_mode_t;

typedef enum {
    Q2DR_SAVE_IDLE = 0,
    Q2DR_SAVE_RUNNING,
    Q2DR_SAVE_OK,
    Q2DR_SAVE_FAILED,
} q2dr_save_state_t;

/* Editor state that belongs to the DOCUMENT (the META chunk), snapshotted with
 * it so the worker never reads live client state. */
typedef struct {
    uint8_t  tool;
    uint8_t  shape;
    uint8_t  rgba[4];
    float    size_wu;
    float    hardness;
    float    opacity;
    /* v3: the last slider positions only.  Deliberately NOT the two effect
     * checkboxes — reopening the editor must never resume animating by
     * itself, so an active effect is session state and is never restored. */
    float    blink_hz;
    float    blink_depth;
    float    deform_hz;
    float    deform_wu;
    float    gap_tol_wu;
} q2dr_editor_state_t;

/* One save job.  It OWNS everything it needs: its own document snapshot, its
 * own identity, and ABSOLUTE paths resolved from the root it was submitted
 * with.  Nothing here is re-read from `s_dr` or from `fs_gamedir` afterwards,
 * because a map or mod change can move both while the job runs — that is how a
 * late completion published one mod's drawing into another mod's tree. */
typedef struct {
    q2dr_doc_t          snap;       /* immutable document copy, job-owned */
    q2dr_editor_state_t editor;
    q2dr_identity_t     id;
    uint32_t            generation; /* the document generation that produced it */
    uint32_t            revision;

    char  target_os[MAX_OSPATH];
    char  tmp_os[MAX_OSPATH];
    char  backup_os[Q2DR_BACKUPS][MAX_OSPATH];

    /* worker result */
    int   status;                   /* 0 ok, negative = failure stage */
    bool  backup_failed;            /* published, but the ladder did not rotate */
    /* The completion flag is an ATOMIC with release/acquire ordering: the
     * worker publishes every result field BEFORE the release store, and every
     * waiter's acquire load is what makes those fields visible.  `volatile`
     * promises none of that - it was a C data race that only x86's strong
     * cache model papered over (Codex review, 2026-08-06). */
    unsigned char payload_sha[32]; /* stamped by the worker for the manifest */
    atomic_bool worker_done;        /* set LAST by the worker: the barrier's flag */
} q2dr_save_job_t;

static struct {
    bool            initialized;

    /* editor */
    bool            editor_open;
    q2dr_mode_t     mode;
    int             cursor_x, cursor_y;     /* window pixels */
    bool            painting;
    int             selected_layer;         /* index, -1 = none */

    /* current tool state (persisted in the document META chunk) */
    uint8_t         tool;
    uint8_t         shape;
    uint8_t         rgba[4];
    float           size_wu;
    float           hardness;
    float           opacity;

    /* Effect controls.  The two checkboxes are SESSION state and are never
     * restored from the document: reopening the editor must not resume
     * animating by itself.  The slider positions below are restored, because
     * a remembered speed cannot animate anything on its own. */
    bool            fx_blink_on;
    bool            fx_deform_on;
    float           fx_blink_hz;
    float           fx_blink_depth;
    float           fx_deform_hz;
    float           fx_deform_wu;
    float           fx_gap_tol_wu;
    /* Fill straight over shapes that lie INSIDE the one being filled.
     *
     * A paint bucket stops at every closed contour it meets, so a triangle
     * with a circle drawn in it fills as a triangle with a hole - which is
     * what every paint program does and what the PO saw as "the triangle
     * never fills completely".  With this on, the holes of the resolved
     * region are dropped and the fill covers the whole outer contour. */
    bool            fx_fill_inner;
    /* Play the animation WHILE THE EDITOR IS OPEN.  Off by default and never
     * restored: drawing on top of moving ink is uncomfortable, and building
     * the animated bundle on every re-raster is what makes the editor feel
     * heavy.  With it off the editor composes the static image only — the
     * effect tags are still recorded — and everything animates the moment the
     * editor is closed. */
    bool            fx_preview;
    /* Drawing style: Q2DR_STYLE_*.  Session state, freehand by default. */
    uint8_t         style;
    /* The open effect group, or 0 when new strokes are static.  Opened when an
     * effect is switched on and closed when both are off, so everything drawn
     * inside one enable shares an id — and therefore one phase. */
    uint32_t        fx_active_group;
    /* An opacity drag is in flight: the value is already in the document but
     * the derived pages have not been rebuilt for it yet. */
    bool            alpha_drag_pending;
    /* The last contour result, for the status line.  NULL means the last
     * attempt succeeded; a refusal always says WHY in the player's language
     * instead of silently doing nothing. */
    const char     *contour_status;
    unsigned        contour_us;

    /* document */
    q2dr_doc_t      doc;
    q2dr_identity_t id;
    bool            doc_loaded;
    bool            load_attempted;         /* one lookup per identity, never per frame */
    const char     *load_reason;            /* truthful status, never a retry loop */
    bool            load_failed;

    /* Document generation.  Bumped whenever the loaded document is destroyed
     * (map change, mod change, shutdown) so a save job that outlives it can be
     * recognised as belonging to a document that no longer exists here. */
    uint32_t        doc_generation;

    /* save */
    q2dr_save_state_t save_state;
    q2dr_save_job_t  *save_job;             /* in flight, worker-owned while RUNNING */
    bool              save_pending;         /* a newer revision wants saving */
    uint32_t          saved_revision;
    unsigned          autosave_at_ms;
    const char       *save_reason;
    /* Short-lived, editor-visible result of an interactive operation.  This
     * is not document state and is never serialized. */
    const char       *edit_reason;
    unsigned          edit_reason_until_ms;

    /* input */
    int             queued_motion;
    int             picks_this_frame;
} s_dr;

/* Drawing Materials lifecycle seam (defined with the material code below):
 * the whole material UI session ends with the editor / the map. */
static void drawing_materials_session_reset_(void);
static void drds_note_local_saved_(const q2dr_identity_t *id,
                                   const unsigned char payload_sha[32],
                                   uint32_t layers, uint32_t strokes,
                                   uint32_t points);
/* Dataset adoption verdict for drawing_load_: 0 = load the local file,
 * 1 = explicit EMPTY document, 2 = a sidecar was materialized (done). */
static int drds_adoption_(void);

/* -------- capture: «Создание материала» ---------------------------------- */
/* The material is simply the VISIBLE DRAWING at save time.  The PO's real
 * flow is draw-first-enable-later (2026-08-14: the checkbox was on, the
 * drawing was on screen, and the save still refused) — so the checkbox only
 * gates the save, it never watermarks membership, and nothing can silently
 * "reset the capture" behind the player's back. */
static struct {
    bool     active;
} s_cap;


static cvar_t *dr_editor_alpha;
static cvar_t *dr_editor_scale;
static cvar_t *dr_editor_x;
static cvar_t *dr_editor_y;
static cvar_t *dr_editor_width;
static cvar_t *dr_editor_height;

/* Master + lanes are owned by the Surface Materials client registry (one cvar
 * owner for the whole subsystem); this module only READS the resolved values. */
static cvar_t *dr_master;
static cvar_t *dr_walls;
static cvar_t *dr_floors;

/* ================================================================== */
/* Small helpers                                                      */
/* ================================================================== */

/* The family master and both lanes belong to the ONE Surface Materials
 * registry, which registers after this module initialises.  Resolving the
 * handles lazily is therefore not a style choice: binding them at Init would
 * latch NULL forever and the whole feature would read as permanently off. */
static void drawing_bind_cvars_(void)
{
    if (!dr_master)
        dr_master = Cvar_FindVar("cl_avfx_surface_materials_drawing");
    if (!dr_walls)
        dr_walls  = Cvar_FindVar("cl_avfx_surface_materials_drawing_walls");
    if (!dr_floors)
        dr_floors = Cvar_FindVar("cl_avfx_surface_materials_drawing_floors");
}

static bool drawing_master_on_(void)
{
    drawing_bind_cvars_();
    return dr_master && dr_master->integer != 0;
}

/* Should the derived pages carry the animated bundle right now?
 *
 * Closed editor: always — that is the whole point of the feature.
 * Open editor:   only when the player asked for a preview, because drawing on
 *                top of moving ink is uncomfortable and rebuilding two extra
 *                planes on every stroke is what makes the editor feel heavy. */
/* A worker may not read the editor's live state: it carries the answer it
 * was queued with.  -1 = no override (the main thread's own builds). */
/* AMBIENT BUILD/RASTER STATE IS THREAD-LOCAL.
 *
 * A background job (stroke raster, contour fill) retargets the ambient page
 * set, source document and pass registers while its worker runs.  These were
 * plain globals: the moment the worker pointed s_pg at the job-owned set, ANY
 * main-thread raster (the editor preview while the player keeps moving the
 * mouse) followed that pointer into the job's set, rebuilt or freed it under
 * the worker and crashed in the stamping loop (PO, 2026-08-06: access
 * violation in drawing_blend_texel_ <- drawing_stamp_segment_ <-
 * drawing_raster_full_ <- drawing_contour_work_cb_).  Thread-local storage
 * makes the retarget invisible outside the worker: the main thread can never
 * observe anything but its own ambient set. */
static _Thread_local int s_bd_bundle = -1;

static bool drawing_bundle_wanted_(void)
{
    if (s_bd_bundle >= 0)
        return s_bd_bundle != 0;
    return !s_dr.editor_open || s_dr.fx_preview;
}

/* TRUE while THIS thread is a drawing background worker.  Zone is
 * main-thread-only: every doc allocation below routes through the helpers,
 * and the Zone branch counts any worker-context call - the counter is the
 * runtime proof (asserted by the fixtures) that a worker makes ZERO
 * Z_Malloc/Z_Realloc/Z_Free calls. */
static _Thread_local bool s_dr_worker_ctx;
static _Atomic int        s_dr_worker_zone_calls;

static void *dr_doc_realloc_(const q2dr_doc_t *d, void *ptr, size_t n)
{
    if (d->heap_c)
        return realloc(ptr, n);
    if (s_dr_worker_ctx)
        s_dr_worker_zone_calls++;      /* a worker must NEVER reach the Zone */
    return Z_Realloc(ptr, n);
}

static void dr_doc_free_mem_(const q2dr_doc_t *d, void *ptr)
{
    if (!ptr)
        return;
    if (d->heap_c) {
        free(ptr);
        return;
    }
    if (s_dr_worker_ctx)
        s_dr_worker_zone_calls++;
    Z_Free(ptr);
}

static void drawing_doc_free_(q2dr_doc_t *d)
{
    if (!d)
        return;
    dr_doc_free_mem_(d, d->layers);
    dr_doc_free_mem_(d, d->strokes);
    dr_doc_free_mem_(d, d->points);
    dr_doc_free_mem_(d, d->effects);
    dr_doc_free_mem_(d, d->regions);
    dr_doc_free_mem_(d, d->loops);
    dr_doc_free_mem_(d, d->region_points);
    memset(d, 0, sizeof(*d));
}

static bool drawing_doc_reserve_layers_(q2dr_doc_t *d, int need)
{
    if (need <= d->cap_layers)
        return true;
    if (need > Q2DR_MAX_LAYERS)
        return false;
    int cap = d->cap_layers ? d->cap_layers * 2 : 8;
    while (cap < need) cap *= 2;
    if (cap > Q2DR_MAX_LAYERS) cap = Q2DR_MAX_LAYERS;
    q2dr_layer_t *p = dr_doc_realloc_(d, d->layers, sizeof(*p) * (size_t)cap);
    if (!p) return false;
    d->layers = p;
    d->cap_layers = cap;
    return true;
}

static bool drawing_doc_reserve_strokes_(q2dr_doc_t *d, int need)
{
    if (need <= d->cap_strokes)
        return true;
    if (need > Q2DR_MAX_STROKES)
        return false;
    int cap = d->cap_strokes ? d->cap_strokes * 2 : 64;
    while (cap < need) cap *= 2;
    if (cap > Q2DR_MAX_STROKES) cap = Q2DR_MAX_STROKES;
    q2dr_stroke_t *p = dr_doc_realloc_(d, d->strokes, sizeof(*p) * (size_t)cap);
    if (!p) return false;
    d->strokes = p;
    d->cap_strokes = cap;
    return true;
}

static bool drawing_doc_reserve_points_(q2dr_doc_t *d, int need)
{
    if (need <= d->cap_points)
        return true;
    if (need > Q2DR_MAX_POINTS)
        return false;
    int cap = d->cap_points ? d->cap_points * 2 : 512;
    while (cap < need) cap *= 2;
    if (cap > Q2DR_MAX_POINTS) cap = Q2DR_MAX_POINTS;
    q2dr_point_t *p = dr_doc_realloc_(d, d->points, sizeof(*p) * (size_t)cap);
    if (!p) return false;
    d->points = p;
    d->cap_points = cap;
    return true;
}

/* The v3 tables use the same grow-checked pattern: refuse past the documented
 * maximum BEFORE any allocation, so an oversized file can never be believed
 * far enough to reserve memory for it. */
#define DR_RESERVE_(NAME, FIELD, CAPF, COUNTF, TYPE, MAXV, SEED)                 static bool NAME(q2dr_doc_t *d, int need)                                    {                                                                                if (need <= d->CAPF)  return true;                                           if (need > (MAXV))    return false;                                          int cap = d->CAPF ? d->CAPF * 2 : (SEED);                                    while (cap < need) cap *= 2;                                                 if (cap > (MAXV)) cap = (MAXV);                                              TYPE *p = dr_doc_realloc_(d, d->FIELD, sizeof(*p) * (size_t)cap);                     if (!p) return false;                                                        d->FIELD = p;                                                                d->CAPF = cap;                                                               (void)d->COUNTF;                                                             return true;                                                             }

DR_RESERVE_(drawing_doc_reserve_effects_, effects, cap_effects, num_effects,
            q2dr_effect_t, Q2DR_MAX_EFFECTS, 8)
DR_RESERVE_(drawing_doc_reserve_regions_, regions, cap_regions, num_regions,
            q2dr_region_t, Q2DR_MAX_REGIONS, 8)
DR_RESERVE_(drawing_doc_reserve_loops_, loops, cap_loops, num_loops,
            q2dr_loop_t, Q2DR_MAX_REGIONS * 4, 16)
DR_RESERVE_(drawing_doc_reserve_region_points_, region_points, cap_region_points,
            num_region_points, q2dr_uv_t, Q2DR_MAX_REGION_POINTS, 512)

/* Sanitize a map name into the file-name component.  Only [a-z0-9_-] survive, so
 * a hostile map name can never traverse, escape or collide with a device name. */
static void drawing_sanitize_map_(const char *in, char *out, size_t size)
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

/* The canonical mod id: the exact active game directory, or "baseq2" when none.
 * Storage isolation follows FS_PATH_GAME, so the id in the header is a CHECK,
 * never the thing that chooses the directory. */
static void drawing_mod_id_(char *out, size_t size)
{
    const char *g = (fs_game && fs_game->string[0]) ? fs_game->string : "baseq2";
    Q_strlcpy(out, g, size);
}

/* ================================================================== */
/* Identity                                                           */
/* ================================================================== */

static bool drawing_resolve_identity_(q2dr_identity_t *out)
{
    memset(out, 0, sizeof(*out));
    if (cls.state != ca_active || !cl.bsp || cl.bsp->numfaces <= 0)
        return false;

    drawing_mod_id_(out->mod, sizeof(out->mod));
    drawing_sanitize_map_(cl.mapname, out->map, sizeof(out->map));
    out->checksum = cl.bsp->checksum;
    out->face_count = cl.bsp->numfaces;
    out->topo_schema = Q2PX_SURFACE_TOPOLOGY_SCHEMA;
    out->valid = out->map[0] != 0;
    return out->valid;
}

static void drawing_doc_path_(const q2dr_identity_t *id, char *out, size_t size)
{
    Q_snprintf(out, size, Q2DR_DIR "%s@%08x" Q2DR_EXT, id->map, id->checksum);
}

/* ================================================================== */
/* Q2DR v1 — serialization                                            */
/* ================================================================== */

static void wr_u32_(unsigned char *p, uint32_t v)
{
    p[0] = (unsigned char)(v);
    p[1] = (unsigned char)(v >> 8);
    p[2] = (unsigned char)(v >> 16);
    p[3] = (unsigned char)(v >> 24);
}

static uint32_t rd_u32_(const unsigned char *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8)
         | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void wr_f32_(unsigned char *p, float f)
{
    uint32_t bits;
    memcpy(&bits, &f, sizeof(bits));
    wr_u32_(p, bits);
}

static float rd_f32_(const unsigned char *p)
{
    uint32_t bits = rd_u32_(p);
    float f;
    memcpy(&f, &bits, sizeof(f));
    return f;
}

typedef struct {
    unsigned char *base;
    size_t         len, cap;
    bool           overflow;
} q2dr_buf_t;

static void buf_need_(q2dr_buf_t *b, size_t extra)
{
    if (b->overflow)
        return;
    if (b->len + extra <= b->cap)
        return;
    size_t cap = b->cap ? b->cap * 2 : 4096;
    while (cap < b->len + extra) {
        if (cap > (size_t)Q2DR_MAX_BYTES) { b->overflow = true; return; }
        cap *= 2;
    }
    if (cap > (size_t)Q2DR_MAX_BYTES + Q2DR_HEADER_BYTES) { b->overflow = true; return; }
    /* The C allocator, NOT the Zone: this buffer is grown ON THE SAVE
     * WORKER, and the Zone is one global intrusive list with no lock - the
     * exact defect class that already corrupted the client once (Codex
     * blocker 1, 2026-08-06).  Every consumer of a serialize buffer frees it
     * with free(). */
    unsigned char *p = realloc(b->base, cap);
    if (!p) { b->overflow = true; return; }
    b->base = p;
    b->cap = cap;
}

static void buf_u32_(q2dr_buf_t *b, uint32_t v)
{
    buf_need_(b, 4);
    if (b->overflow) return;
    wr_u32_(b->base + b->len, v);
    b->len += 4;
}

static void buf_f32_(q2dr_buf_t *b, float f)
{
    uint32_t bits;
    memcpy(&bits, &f, sizeof(bits));
    buf_u32_(b, bits);
}

static void buf_bytes_(q2dr_buf_t *b, const void *src, size_t n)
{
    buf_need_(b, n);
    if (b->overflow) return;
    memcpy(b->base + b->len, src, n);
    b->len += n;
}

/* One chunk: id, byte length, payload.  The INDX chunk closes the file with the
 * validated directory, so a truncated file can never look complete. */
static size_t buf_chunk_begin_(q2dr_buf_t *b, uint32_t id)
{
    buf_u32_(b, id);
    buf_u32_(b, 0);           /* length patched at end */
    return b->len;            /* payload start */
}

static void buf_chunk_end_(q2dr_buf_t *b, size_t payload_start)
{
    if (b->overflow) return;
    uint32_t len = (uint32_t)(b->len - payload_start);
    wr_u32_(b->base + payload_start - 4, len);
}

/* Serialize the complete immutable candidate.  The payload hash is left ZERO
 * here: the async worker computes it and patches the header, so the O(n) hash
 * never runs on the client thread. */
static unsigned char *drawing_serialize_(const q2dr_doc_t *d,
                                         const q2dr_identity_t *id,
                                         const q2dr_editor_state_t *ed,
                                         size_t *out_len)
{
    q2dr_buf_t b = { 0 };
    size_t chunk_count = 0;

    buf_need_(&b, Q2DR_HEADER_BYTES);
    if (b.overflow) return NULL;
    memset(b.base, 0, Q2DR_HEADER_BYTES);
    b.len = Q2DR_HEADER_BYTES;

    /* META */
    size_t p = buf_chunk_begin_(&b, Q2DR_CHUNK_META);
    buf_f32_(&b, d->opacity);
    buf_u32_(&b, (uint32_t)ed->tool);
    buf_u32_(&b, (uint32_t)ed->shape);
    buf_u32_(&b, ((uint32_t)ed->rgba[0]) | ((uint32_t)ed->rgba[1] << 8)
                | ((uint32_t)ed->rgba[2] << 16) | ((uint32_t)ed->rgba[3] << 24));
    buf_f32_(&b, ed->size_wu);
    buf_f32_(&b, ed->hardness);
    buf_f32_(&b, ed->opacity);
    buf_u32_(&b, d->next_layer_id);
    /* v3 slider defaults.  Positions only: no checkbox, no active group. */
    buf_f32_(&b, ed->blink_hz);
    buf_f32_(&b, ed->blink_depth);
    buf_f32_(&b, ed->deform_hz);
    buf_f32_(&b, ed->deform_wu);
    buf_f32_(&b, ed->gap_tol_wu);
    buf_chunk_end_(&b, p);
    chunk_count++;

    /* IDNT — the identity the document was made for, as STRINGS.  The header
     * carried only their lengths, so nothing on disk actually said which mod
     * and map a file belonged to and the parser could not check it. */
    p = buf_chunk_begin_(&b, Q2DR_CHUNK_IDNT);
    buf_u32_(&b, (uint32_t)strlen(id->mod));
    buf_bytes_(&b, id->mod, strlen(id->mod));
    buf_u32_(&b, (uint32_t)strlen(id->map));
    buf_bytes_(&b, id->map, strlen(id->map));
    buf_chunk_end_(&b, p);
    chunk_count++;

    /* LAYR */
    p = buf_chunk_begin_(&b, Q2DR_CHUNK_LAYR);
    buf_u32_(&b, (uint32_t)d->num_layers);
    for (int i = 0; i < d->num_layers; i++) {
        const q2dr_layer_t *l = &d->layers[i];
        uint32_t nlen = (uint32_t)strlen(l->name);
        buf_u32_(&b, l->id);
        buf_u32_(&b, (uint32_t)l->visible);
        buf_f32_(&b, l->opacity);
        buf_u32_(&b, (uint32_t)l->order);
        buf_u32_(&b, nlen);
        buf_bytes_(&b, l->name, nlen);
    }
    buf_chunk_end_(&b, p);
    chunk_count++;

    /* STRK */
    p = buf_chunk_begin_(&b, Q2DR_CHUNK_STRK);
    buf_u32_(&b, (uint32_t)d->num_strokes);
    for (int i = 0; i < d->num_strokes; i++) {
        const q2dr_stroke_t *s = &d->strokes[i];
        buf_u32_(&b, s->layer_id);
        buf_u32_(&b, (uint32_t)s->tool);
        buf_u32_(&b, (uint32_t)s->shape);
        buf_u32_(&b, ((uint32_t)s->rgba[0]) | ((uint32_t)s->rgba[1] << 8)
                    | ((uint32_t)s->rgba[2] << 16) | ((uint32_t)s->rgba[3] << 24));
        buf_f32_(&b, s->size_wu);
        buf_f32_(&b, s->hardness);
        buf_f32_(&b, s->opacity);
        buf_u32_(&b, (uint32_t)s->first_point);
        buf_u32_(&b, (uint32_t)s->num_points);
        buf_u32_(&b, s->effect_group);
        buf_u32_(&b, s->region_id);
    }
    buf_chunk_end_(&b, p);
    chunk_count++;

    /* EFCT — the effect-group table.  Always written, even when empty: a
     * required chunk that appears only sometimes is a chunk the parser cannot
     * tell from a truncation. */
    p = buf_chunk_begin_(&b, Q2DR_CHUNK_EFCT);
    buf_u32_(&b, (uint32_t)d->num_effects);
    for (int i = 0; i < d->num_effects; i++) {
        const q2dr_effect_t *e = &d->effects[i];
        buf_u32_(&b, e->id);
        buf_u32_(&b, e->flags);
        buf_f32_(&b, e->blink_hz);
        buf_f32_(&b, e->blink_depth);
        buf_f32_(&b, e->deform_hz);
        buf_f32_(&b, e->deform_wu);
        buf_u32_(&b, e->phase_seed);
    }
    buf_chunk_end_(&b, p);
    chunk_count++;

    /* REGN — canonical contour regions: three counts, then regions, loops and
     * loop vertices, each table addressed by index into the next. */
    p = buf_chunk_begin_(&b, Q2DR_CHUNK_REGN);
    buf_u32_(&b, (uint32_t)d->num_regions);
    buf_u32_(&b, (uint32_t)d->num_loops);
    buf_u32_(&b, (uint32_t)d->num_region_points);
    for (int i = 0; i < d->num_regions; i++) {
        const q2dr_region_t *r = &d->regions[i];
        buf_u32_(&b, r->id);
        buf_u32_(&b, (uint32_t)r->bsp_face);
        buf_u32_(&b, (uint32_t)r->first_loop);
        buf_u32_(&b, (uint32_t)r->num_loops);
    }
    for (int i = 0; i < d->num_loops; i++) {
        const q2dr_loop_t *l = &d->loops[i];
        buf_u32_(&b, (uint32_t)l->first_point);
        buf_u32_(&b, (uint32_t)l->num_points);
        buf_u32_(&b, (uint32_t)l->is_hole);
    }
    for (int i = 0; i < d->num_region_points; i++) {
        buf_f32_(&b, d->region_points[i].u);
        buf_f32_(&b, d->region_points[i].v);
    }
    buf_chunk_end_(&b, p);
    chunk_count++;

    /* PNTS */
    p = buf_chunk_begin_(&b, Q2DR_CHUNK_PNTS);
    buf_u32_(&b, (uint32_t)d->num_points);
    for (int i = 0; i < d->num_points; i++) {
        const q2dr_point_t *q = &d->points[i];
        buf_u32_(&b, (uint32_t)q->bsp_face);
        buf_f32_(&b, q->u);
        buf_f32_(&b, q->v);
        buf_f32_(&b, q->coverage);
    }
    buf_chunk_end_(&b, p);
    chunk_count++;

    /* INDX closes the payload and counts ITSELF, so the directory and the
     * header state the same total.  (The fixture caught this: writing the
     * pre-increment value made every document fail its own chunk check.) */
    chunk_count++;
    p = buf_chunk_begin_(&b, Q2DR_CHUNK_INDX);
    buf_u32_(&b, (uint32_t)chunk_count);
    buf_chunk_end_(&b, p);

    if (b.overflow) {
        if (b.base) free(b.base);
        return NULL;
    }

    /* header */
    unsigned char *h = b.base;
    size_t payload = b.len - Q2DR_HEADER_BYTES;
    wr_u32_(h + 0,  Q2DR_MAGIC);
    wr_u32_(h + 4,  Q2DR_VERSION);
    wr_u32_(h + 8,  Q2DR_HEADER_BYTES);
    wr_u32_(h + 12, 0);                         /* flags: unknown bits rejected */
    wr_u32_(h + 16, (uint32_t)strlen(id->mod));
    wr_u32_(h + 20, (uint32_t)strlen(id->map));
    wr_u32_(h + 24, id->checksum);
    wr_u32_(h + 28, (uint32_t)id->face_count);
    wr_u32_(h + 32, id->topo_schema);
    wr_u32_(h + 36, d->revision);
    wr_u32_(h + 40, (uint32_t)d->num_layers);
    wr_u32_(h + 44, (uint32_t)d->num_strokes);
    wr_u32_(h + 48, (uint32_t)d->num_points);
    wr_u32_(h + 52, (uint32_t)chunk_count);
    wr_u32_(h + 56, (uint32_t)payload);
    wr_f32_(h + 60, d->opacity);
    /* 64..95 payload sha256 (patched by the worker).
     * 96..111 are the v3 table counts, so every count is known and checked
     * BEFORE a chunk is believed; 112..127 stay reserved zero. */
    wr_u32_(h + 96,  (uint32_t)d->num_effects);
    wr_u32_(h + 100, (uint32_t)d->num_regions);
    wr_u32_(h + 104, (uint32_t)d->num_loops);
    wr_u32_(h + 108, (uint32_t)d->num_region_points);

    *out_len = b.len;
    return b.base;
}

/* ================================================================== */
/* Q2DR v1 — strict parser (fails CLOSED, before any allocation)      */
/* ================================================================== */

static const char *drawing_parse_(const unsigned char *data, size_t len,
                                  const q2dr_identity_t *id, q2dr_doc_t *out,
                                  q2dr_editor_state_t *out_editor)
{
    memset(out, 0, sizeof(*out));
    if (out_editor)
        memset(out_editor, 0, sizeof(*out_editor));

    if (len < Q2DR_HEADER_BYTES)                    return "truncated header";
    if (len > (size_t)Q2DR_MAX_BYTES)               return "document too large";
    if (rd_u32_(data + 0) != (uint32_t)Q2DR_MAGIC)  return "bad magic";
    uint32_t version = rd_u32_(data + 4);
    /* v1 is accepted ONLY through the explicit migration below, which is also
     * the only place a legacy defect signature may be repaired.  Everything
     * else stays fail-closed. */
    const bool legacy = (version == Q2DR_VERSION_LEGACY);
    /* v2 is read as-is and migrates in memory to effect group 0; it is never
     * rewritten merely because it was opened. */
    const bool pre_v3 = (version == Q2DR_VERSION_LEGACY || version == Q2DR_VERSION_V2);
    if (version != Q2DR_VERSION && !pre_v3)         return "unsupported version";
    if (rd_u32_(data + 8) != Q2DR_HEADER_BYTES)     return "bad header size";
    if (rd_u32_(data + 12) != 0)                    return "unknown flags";

    /* v3 spends the first four reserved words on its table counts; everything
     * after them stays reserved, and a pre-v3 file must have the whole area
     * zero — that is what stops a v2 document from smuggling v3 tables. */
    for (int i = pre_v3 ? 96 : 112; i < Q2DR_HEADER_BYTES; i++)
        if (data[i] != 0)                           return "reserved bytes not zero";

    uint32_t n_effects = pre_v3 ? 0 : rd_u32_(data + 96);
    uint32_t n_regions = pre_v3 ? 0 : rd_u32_(data + 100);
    uint32_t n_loops   = pre_v3 ? 0 : rd_u32_(data + 104);
    uint32_t n_rpoints = pre_v3 ? 0 : rd_u32_(data + 108);

    uint32_t checksum   = rd_u32_(data + 24);
    uint32_t face_count = rd_u32_(data + 28);
    uint32_t schema     = rd_u32_(data + 32);
    uint32_t revision   = rd_u32_(data + 36);
    uint32_t n_layers   = rd_u32_(data + 40);
    uint32_t n_strokes  = rd_u32_(data + 44);
    uint32_t n_points   = rd_u32_(data + 48);
    uint32_t n_chunks   = rd_u32_(data + 52);
    uint32_t payload    = rd_u32_(data + 56);
    float    doc_alpha  = rd_f32_(data + 60);

    /* Identity is a HARD gate: the same map name under a different BSP checksum
     * is a different world and its face ids mean nothing here. */
    if (checksum != id->checksum)                   return "BSP checksum mismatch";
    if (face_count != (uint32_t)id->face_count)     return "face count mismatch";
    if (schema != id->topo_schema)                  return "topology schema mismatch";

    /* The header's own idea of how long the identity strings are.  In v2 the
     * IDNT chunk must agree with these AND with the live identity. */
    uint32_t mod_len = rd_u32_(data + 16);
    uint32_t map_len = rd_u32_(data + 20);
    if (mod_len >= MAX_QPATH || map_len >= MAX_QPATH)
        return "identity string length out of range";
    if (mod_len != (uint32_t)strlen(id->mod) || map_len != (uint32_t)strlen(id->map))
        return "identity string length mismatch";

    if (n_layers  > Q2DR_MAX_LAYERS)                return "layer count over limit";
    if (n_strokes > Q2DR_MAX_STROKES)               return "stroke count over limit";
    if (n_points  > Q2DR_MAX_POINTS)                return "point count over limit";
    if (n_chunks == 0 || n_chunks > 64)             return "bad chunk count";
    if (n_effects > Q2DR_MAX_EFFECTS)               return "effect count over limit";
    if (n_regions > Q2DR_MAX_REGIONS)               return "region count over limit";
    if (n_loops   > (uint32_t)Q2DR_MAX_REGIONS * 4) return "loop count over limit";
    if (n_rpoints > Q2DR_MAX_REGION_POINTS)         return "region point count over limit";
    /* A region needs at least one loop and a loop at least three vertices, so
     * these are structural facts, not style. */
    if (n_regions != 0 && n_loops < n_regions)      return "region table without loops";
    if (n_loops   != 0 && n_rpoints < n_loops * 3u) return "loop table without vertices";

    /* Checked 64-bit arithmetic before believing any length. */
    if ((uint64_t)Q2DR_HEADER_BYTES + (uint64_t)payload != (uint64_t)len)
        return "payload length disagrees with file size";

    unsigned char digest[32];
    Q2PROX_CfgSha256Raw(data + Q2DR_HEADER_BYTES, payload, digest);
    if (memcmp(digest, data + 64, 32) != 0)         return "payload hash mismatch";

    if (!isfinite(doc_alpha) || doc_alpha < 0.0f || doc_alpha > 1.0f)
        return "document opacity out of range";

    /* --- walk the chunks --- */
    size_t off = Q2DR_HEADER_BYTES;
    bool seen_meta = false, seen_layr = false, seen_strk = false;
    bool seen_pnts = false, seen_indx = false, seen_idnt = false;
    bool seen_efct = false, seen_regn = false;
    uint32_t walked = 0;

    out->opacity = doc_alpha;
    out->revision = revision;

    while (off < len) {
        if (len - off < 8)                          goto fail_trailing;
        uint32_t cid = rd_u32_(data + off);
        uint32_t clen = rd_u32_(data + off + 4);
        off += 8;
        if ((uint64_t)clen > (uint64_t)(len - off))  goto fail_overlap;
        const unsigned char *cp = data + off;
        if (++walked > n_chunks)                     goto fail_overlap;

        switch (cid) {
        case Q2DR_CHUNK_META: {
            if (seen_meta) goto fail_dup;
            seen_meta = true;
            /* META is opacity, tool, shape, rgba, size, hardness, brush
             * opacity, next_layer_id — 32 bytes.  Reading the counter at +24
             * took the BRUSH OPACITY instead: every reloaded document came
             * back with next_layer_id = 0x3F800000 (the bit pattern of 1.0f),
             * so layers created after a reload collided with layers created
             * before it and the whole document was then rejected as
             * "duplicate id".  That cost the PO a drawing on 2026-08-04. */
            /* v3 appends five slider defaults after the id counter. */
            if (clen < (pre_v3 ? 32u : 52u)) goto fail_short;
            /* Full round-trip: every META field is parsed and range-checked,
             * not just the counter.  Writing seven fields and reading one back
             * meant the tool, shape, colour and brush the player left with were
             * silently lost on reload. */
            {
                float m_doc  = rd_f32_(cp + 0);
                uint32_t m_tool  = rd_u32_(cp + 4);
                uint32_t m_shape = rd_u32_(cp + 8);
                uint32_t m_col   = rd_u32_(cp + 12);
                float m_size = rd_f32_(cp + 16);
                float m_hard = rd_f32_(cp + 20);
                float m_alpha = rd_f32_(cp + 24);
                if (!isfinite(m_doc) || m_doc < 0.0f || m_doc > 1.0f) goto fail_range;
                if (m_tool > (pre_v3 ? (uint32_t)Q2DR_TOOL_FILL
                                     : (uint32_t)Q2DR_TOOL_CONTOUR_FILL)) goto fail_range;
                if (m_shape >= Q2DR_SHAPE_COUNT)                      goto fail_range;
                if (!isfinite(m_size) || m_size < Q2DR_BRUSH_MIN_WU
                    || m_size > Q2DR_BRUSH_MAX_WU)                    goto fail_range;
                if (!isfinite(m_hard) || m_hard < 0.0f || m_hard > 1.0f) goto fail_range;
                if (!isfinite(m_alpha) || m_alpha < 0.0f || m_alpha > 1.0f) goto fail_range;
                if (out_editor) {
                    out_editor->tool    = (uint8_t)m_tool;
                    out_editor->shape   = (uint8_t)m_shape;
                    out_editor->rgba[0] = (uint8_t)(m_col);
                    out_editor->rgba[1] = (uint8_t)(m_col >> 8);
                    out_editor->rgba[2] = (uint8_t)(m_col >> 16);
                    out_editor->rgba[3] = (uint8_t)(m_col >> 24);
                    out_editor->size_wu  = m_size;
                    out_editor->hardness = m_hard;
                    out_editor->opacity  = m_alpha;
                }
            }
            out->next_layer_id = rd_u32_(cp + 28);
            {
                /* Validation is UNCONDITIONAL; only the assignment below is
                 * optional.  Hanging the range checks off `out_editor` meant a
                 * load that did not ask for editor state accepted a poisoned
                 * slider, and the fixture caught exactly that.
                 * A pre-v3 document simply has no stored positions, so the
                 * editor starts from the documented defaults. */
                float e_bhz = pre_v3 ? Q2DR_BLINK_HZ_DEFAULT   : rd_f32_(cp + 32);
                float e_bdp = pre_v3 ? Q2DR_BLINK_DEPTH_DEF    : rd_f32_(cp + 36);
                float e_dhz = pre_v3 ? Q2DR_DEFORM_HZ_DEFAULT  : rd_f32_(cp + 40);
                float e_dwu = pre_v3 ? Q2DR_DEFORM_WU_DEFAULT  : rd_f32_(cp + 44);
                float e_gap = pre_v3 ? Q2DR_GAP_TOL_DEFAULT    : rd_f32_(cp + 48);
                if (!isfinite(e_bhz) || e_bhz < Q2DR_BLINK_HZ_MIN
                    || e_bhz > Q2DR_BLINK_HZ_MAX)                    goto fail_range;
                if (!isfinite(e_bdp) || e_bdp < 0.0f || e_bdp > 1.0f) goto fail_range;
                if (!isfinite(e_dhz) || e_dhz < Q2DR_DEFORM_HZ_MIN
                    || e_dhz > Q2DR_DEFORM_HZ_MAX)                   goto fail_range;
                if (!isfinite(e_dwu) || e_dwu < 0.0f
                    || e_dwu > Q2DR_DEFORM_WU_MAX)                   goto fail_range;
                if (!isfinite(e_gap) || e_gap < 0.0f
                    || e_gap > Q2DR_GAP_TOL_MAX)                     goto fail_range;
                if (out_editor) {
                    out_editor->blink_hz    = e_bhz;
                    out_editor->blink_depth = e_bdp;
                    out_editor->deform_hz   = e_dhz;
                    out_editor->deform_wu   = e_dwu;
                    out_editor->gap_tol_wu  = e_gap;
                }
            }
            break;
        }
        case Q2DR_CHUNK_IDNT: {
            if (seen_idnt) goto fail_dup;
            seen_idnt = true;
            /* The identity as it was WRITTEN, compared byte-for-byte with the
             * identity we are loading into. */
            if (clen < 8) goto fail_short;
            uint32_t ml = rd_u32_(cp + 0);
            if (ml >= MAX_QPATH || clen < 4 + ml + 4) goto fail_short;
            if (ml != mod_len || memcmp(cp + 4, id->mod, ml) != 0)
                goto fail_identity;
            uint32_t pl = rd_u32_(cp + 4 + ml);
            if (pl >= MAX_QPATH || clen < 4 + ml + 4 + pl) goto fail_short;
            if (pl != map_len || memcmp(cp + 8 + ml, id->map, pl) != 0)
                goto fail_identity;
            /* Display-safe: identity strings reach console lines and the
             * status block, so no control bytes may hide in them. */
            for (uint32_t k = 0; k < ml; k++)
                if ((unsigned char)cp[4 + k] < 0x20) goto fail_identity;
            for (uint32_t k = 0; k < pl; k++)
                if ((unsigned char)cp[8 + ml + k] < 0x20) goto fail_identity;
            break;
        }
        case Q2DR_CHUNK_LAYR: {
            if (seen_layr) goto fail_dup;
            seen_layr = true;
            if (clen < 4) goto fail_short;
            uint32_t n = rd_u32_(cp);
            if (n != n_layers) goto fail_count;
            if (!drawing_doc_reserve_layers_(out, (int)n)) goto fail_alloc;
            size_t q = 4;
            for (uint32_t i = 0; i < n; i++) {
                if (clen - q < 20) goto fail_short;
                q2dr_layer_t *l = &out->layers[i];
                l->id      = rd_u32_(cp + q + 0);
                l->visible = rd_u32_(cp + q + 4) ? 1 : 0;
                l->opacity = rd_f32_(cp + q + 8);
                l->order   = (int32_t)rd_u32_(cp + q + 12);
                uint32_t nlen = rd_u32_(cp + q + 16);
                q += 20;
                if (nlen > Q2DR_MAX_NAME) goto fail_name;
                if (clen - q < nlen) goto fail_short;
                memcpy(l->name, cp + q, nlen);
                l->name[nlen] = 0;
                q += nlen;
                if (!isfinite(l->opacity) || l->opacity < 0.0f || l->opacity > 1.0f)
                    goto fail_range;
                /* Names are DISPLAY text.  Reject control bytes so nothing can
                 * smuggle a newline / escape into a console line. */
                for (uint32_t k = 0; k < nlen; k++)
                    if ((unsigned char)l->name[k] < 0x20) goto fail_name;
                out->num_layers++;
            }
            break;
        }
        case Q2DR_CHUNK_STRK: {
            if (seen_strk) goto fail_dup;
            seen_strk = true;
            if (clen < 4) goto fail_short;
            uint32_t n = rd_u32_(cp);
            if (n != n_strokes) goto fail_count;
            if (!drawing_doc_reserve_strokes_(out, (int)n)) goto fail_alloc;
            size_t q = 4;
            const size_t strk_rec = pre_v3 ? 36u : 44u;
            for (uint32_t i = 0; i < n; i++) {
                if (clen - q < strk_rec) goto fail_short;
                q2dr_stroke_t *s = &out->strokes[i];
                s->layer_id = rd_u32_(cp + q + 0);
                s->tool     = (uint8_t)rd_u32_(cp + q + 4);
                s->shape    = (uint8_t)rd_u32_(cp + q + 8);
                uint32_t col = rd_u32_(cp + q + 12);
                s->rgba[0] = (uint8_t)(col);
                s->rgba[1] = (uint8_t)(col >> 8);
                s->rgba[2] = (uint8_t)(col >> 16);
                s->rgba[3] = (uint8_t)(col >> 24);
                s->size_wu     = rd_f32_(cp + q + 16);
                s->hardness    = rd_f32_(cp + q + 20);
                s->opacity     = rd_f32_(cp + q + 24);
                s->first_point = (int32_t)rd_u32_(cp + q + 28);
                s->num_points  = (int32_t)rd_u32_(cp + q + 32);
                /* v1/v2 knew neither field, so they migrate to STATIC with no
                 * region — the whole reason old documents keep their pixels. */
                s->effect_group = pre_v3 ? 0u : rd_u32_(cp + q + 36);
                s->region_id    = pre_v3 ? 0u : rd_u32_(cp + q + 40);
                q += strk_rec;
                if (s->tool > (pre_v3 ? Q2DR_TOOL_FILL : Q2DR_TOOL_CONTOUR_FILL))
                    goto fail_range;
                /* A region reference and the contour tool imply each other. */
                if ((s->tool == Q2DR_TOOL_CONTOUR_FILL) != (s->region_id != 0))
                    goto fail_range;
                if (s->shape >= Q2DR_SHAPE_COUNT)    goto fail_range;
                if (!isfinite(s->size_wu) || s->size_wu < Q2DR_BRUSH_MIN_WU
                    || s->size_wu > Q2DR_BRUSH_MAX_WU) goto fail_range;
                if (!isfinite(s->hardness) || s->hardness < 0.0f || s->hardness > 1.0f)
                    goto fail_range;
                if (!isfinite(s->opacity) || s->opacity < 0.0f || s->opacity > 1.0f)
                    goto fail_range;
                if (s->first_point < 0 || s->num_points < 0)  goto fail_range;
                if ((uint64_t)s->first_point + (uint64_t)s->num_points
                    > (uint64_t)n_points)                     goto fail_range;
                out->num_strokes++;
            }
            break;
        }
        case Q2DR_CHUNK_PNTS: {
            if (seen_pnts) goto fail_dup;
            seen_pnts = true;
            if (clen < 4) goto fail_short;
            uint32_t n = rd_u32_(cp);
            if (n != n_points) goto fail_count;
            if ((uint64_t)clen < 4u + (uint64_t)n * 16u) goto fail_short;
            if (!drawing_doc_reserve_points_(out, (int)n)) goto fail_alloc;
            for (uint32_t i = 0; i < n; i++) {
                const unsigned char *r = cp + 4 + (size_t)i * 16;
                q2dr_point_t *pt = &out->points[i];
                pt->bsp_face = (int32_t)rd_u32_(r + 0);
                pt->u        = rd_f32_(r + 4);
                pt->v        = rd_f32_(r + 8);
                pt->coverage = rd_f32_(r + 12);
                if (pt->bsp_face < 0 || pt->bsp_face >= id->face_count) goto fail_face;
                if (!isfinite(pt->u) || !isfinite(pt->v) || !isfinite(pt->coverage))
                    goto fail_range;
                if (fabsf(pt->u) > 1.0e6f || fabsf(pt->v) > 1.0e6f)     goto fail_range;
                if (pt->coverage < 0.0f || pt->coverage > 1.0f)          goto fail_range;
                out->num_points++;
            }
            break;
        }
        case Q2DR_CHUNK_EFCT: {
            if (seen_efct) goto fail_dup;
            if (pre_v3) goto fail_unknown;     /* a v2 file cannot carry it */
            seen_efct = true;
            if (clen < 4) goto fail_short;
            uint32_t n = rd_u32_(cp);
            if (n != n_effects) goto fail_count;
            if ((uint64_t)clen < 4u + (uint64_t)n * 28u) goto fail_short;
            if (n && !drawing_doc_reserve_effects_(out, (int)n)) goto fail_alloc;
            for (uint32_t i = 0; i < n; i++) {
                const unsigned char *r = cp + 4 + (size_t)i * 28;
                q2dr_effect_t *e = &out->effects[i];
                e->id          = rd_u32_(r + 0);
                e->flags       = rd_u32_(r + 4);
                e->blink_hz    = rd_f32_(r + 8);
                e->blink_depth = rd_f32_(r + 12);
                e->deform_hz   = rd_f32_(r + 16);
                e->deform_wu   = rd_f32_(r + 20);
                e->phase_seed  = rd_u32_(r + 24);
                /* 0 is the static sentinel and is never a stored group. */
                if (e->id == 0) goto fail_range;
                /* UNKNOWN BITS REJECT: refuse an effect we cannot present
                 * rather than silently draw it static. */
                if (e->flags & ~Q2DR_EFFECT_KNOWN_MASK) goto fail_unknown;
                if (e->flags == 0) goto fail_range;     /* an empty group is static */
                /* Both parameter pairs are range-checked whether or not their
                 * flag is set, because the editor may re-enable the other one
                 * and must not find a poisoned value waiting for it. */
                if (!isfinite(e->blink_hz) || e->blink_hz < Q2DR_BLINK_HZ_MIN
                    || e->blink_hz > Q2DR_BLINK_HZ_MAX) goto fail_range;
                if (!isfinite(e->blink_depth) || e->blink_depth < 0.0f
                    || e->blink_depth > 1.0f) goto fail_range;
                if (!isfinite(e->deform_hz) || e->deform_hz < Q2DR_DEFORM_HZ_MIN
                    || e->deform_hz > Q2DR_DEFORM_HZ_MAX) goto fail_range;
                if (!isfinite(e->deform_wu) || e->deform_wu < 0.0f
                    || e->deform_wu > Q2DR_DEFORM_WU_MAX) goto fail_range;
                for (uint32_t k = 0; k < i; k++)
                    if (out->effects[k].id == e->id) goto fail_dup;
                out->num_effects++;
            }
            break;
        }
        case Q2DR_CHUNK_REGN: {
            if (seen_regn) goto fail_dup;
            if (pre_v3) goto fail_unknown;
            seen_regn = true;
            if (clen < 12) goto fail_short;
            uint32_t nr = rd_u32_(cp + 0);
            uint32_t nl = rd_u32_(cp + 4);
            uint32_t np = rd_u32_(cp + 8);
            if (nr != n_regions || nl != n_loops || np != n_rpoints) goto fail_count;
            if ((uint64_t)clen < 12u + (uint64_t)nr * 16u + (uint64_t)nl * 12u
                                     + (uint64_t)np * 8u) goto fail_short;
            if (nr && !drawing_doc_reserve_regions_(out, (int)nr)) goto fail_alloc;
            if (nl && !drawing_doc_reserve_loops_(out, (int)nl)) goto fail_alloc;
            if (np && !drawing_doc_reserve_region_points_(out, (int)np)) goto fail_alloc;

            const unsigned char *rr = cp + 12;
            const unsigned char *lr = rr + (size_t)nr * 16;
            const unsigned char *pr = lr + (size_t)nl * 12;

            for (uint32_t i = 0; i < np; i++) {
                q2dr_uv_t *uv = &out->region_points[i];
                uv->u = rd_f32_(pr + (size_t)i * 8 + 0);
                uv->v = rd_f32_(pr + (size_t)i * 8 + 4);
                if (!isfinite(uv->u) || !isfinite(uv->v)) goto fail_range;
                if (fabsf(uv->u) > 1.0e6f || fabsf(uv->v) > 1.0e6f) goto fail_range;
                out->num_region_points++;
            }
            for (uint32_t i = 0; i < nl; i++) {
                q2dr_loop_t *l = &out->loops[i];
                l->first_point = (int32_t)rd_u32_(lr + (size_t)i * 12 + 0);
                l->num_points  = (int32_t)rd_u32_(lr + (size_t)i * 12 + 4);
                uint32_t hole  = rd_u32_(lr + (size_t)i * 12 + 8);
                if (hole > 1) goto fail_range;
                l->is_hole = (uint8_t)hole;
                /* A loop is a closed polygon: fewer than three vertices is not
                 * a shape, and more than the documented maximum is refused
                 * before anything walks it. */
                if (l->first_point < 0 || l->num_points < 3
                    || l->num_points > Q2DR_MAX_LOOP_POINTS) goto fail_range;
                if ((uint64_t)l->first_point + (uint64_t)l->num_points
                    > (uint64_t)np) goto fail_range;
                out->num_loops++;
            }
            for (uint32_t i = 0; i < nr; i++) {
                q2dr_region_t *rg = &out->regions[i];
                rg->id         = rd_u32_(rr + (size_t)i * 16 + 0);
                rg->bsp_face   = (int32_t)rd_u32_(rr + (size_t)i * 16 + 4);
                rg->first_loop = (int32_t)rd_u32_(rr + (size_t)i * 16 + 8);
                rg->num_loops  = (int32_t)rd_u32_(rr + (size_t)i * 16 + 12);
                if (rg->id == 0) goto fail_range;
                if (rg->bsp_face < 0 || rg->bsp_face >= id->face_count) goto fail_face;
                if (rg->first_loop < 0 || rg->num_loops < 1
                    || rg->num_loops > Q2DR_MAX_REGION_LOOPS) goto fail_range;
                if ((uint64_t)rg->first_loop + (uint64_t)rg->num_loops
                    > (uint64_t)nl) goto fail_range;
                /* The first loop of a region is its outer boundary; holes may
                 * only follow it.  Deciding that by winding alone would leave
                 * a degenerate loop to be guessed at. */
                if (out->loops[rg->first_loop].is_hole) goto fail_range;
                for (uint32_t k = 0; k < i; k++)
                    if (out->regions[k].id == rg->id) goto fail_dup;
                out->num_regions++;
            }
            break;
        }
        case Q2DR_CHUNK_INDX:
            if (seen_indx) goto fail_dup;
            seen_indx = true;
            if (clen < 4) goto fail_short;
            if (rd_u32_(cp) != n_chunks) goto fail_count;
            break;
        default:
            goto fail_unknown;
        }
        off += clen;
    }

    if (!seen_meta || !seen_layr || !seen_strk || !seen_pnts || !seen_indx)
        goto fail_missing;
    if (!legacy && !seen_idnt)
        goto fail_missing;                  /* v2+ must state its identity */
    if (legacy && seen_idnt)
        goto fail_unknown;                  /* a v1 file cannot carry a v2 chunk */
    if (!pre_v3 && (!seen_efct || !seen_regn))
        goto fail_missing;                  /* v3 always states both tables */
    if (off != len)
        goto fail_trailing;
    if (walked != n_chunks)
        goto fail_count;

    /* Duplicate layer ids make the stroke->layer lookup ambiguous, so ordinarily
     * they FAIL CLOSED.  There is exactly one narrow exception, and only inside
     * the v1 migration: the signature of this project's own META-offset defect,
     * where the id counter was read from the brush-opacity field and every
     * post-reload layer therefore got an id in the 0x3F800000 family (the bit
     * pattern of 1.0f).  Even then the colliding rows must be INDISTINGUISHABLE
     * — same visibility, same opacity, same name — because otherwise there is no
     * honest way to say which row a stroke belonged to.  Anything else is
     * corruption and is refused. */
    out->repaired_dup_layers = 0;
    for (int i = 0; i < out->num_layers; i++) {
        for (int k = i + 1; k < out->num_layers; ) {
            if (out->layers[i].id != out->layers[k].id) {
                k++;
                continue;
            }
            if (!legacy)
                goto fail_dup;
            if ((out->layers[i].id & 0xFFFFFF00u) != 0x3F800000u)
                goto fail_dup;              /* not the known defect signature */
            if (out->layers[i].visible != out->layers[k].visible
                || out->layers[i].opacity != out->layers[k].opacity
                || strcmp(out->layers[i].name, out->layers[k].name) != 0)
                goto fail_dup;              /* rows differ: ownership is ambiguous */
            for (int m = k; m + 1 < out->num_layers; m++)
                out->layers[m] = out->layers[m + 1];
            out->num_layers--;
            out->repaired_dup_layers++;
        }
    }
    for (int i = 0; i < out->num_layers; i++)
        out->layers[i].order = i;

    /* Cross-record identity: a stroke must name a layer that exists. */
    for (int i = 0; i < out->num_strokes; i++) {
        bool found = false;
        for (int k = 0; k < out->num_layers && !found; k++)
            if (out->layers[k].id == out->strokes[i].layer_id) found = true;
        if (!found) goto fail_orphan;
    }

    /* Every effect and region a stroke names must exist.  A dangling reference
     * would present as silently static paint or a region that draws nothing,
     * which is exactly the class of failure this parser exists to refuse. */
    for (int i = 0; i < out->num_strokes; i++) {
        uint32_t g = out->strokes[i].effect_group;
        if (g) {
            bool found = false;
            for (int k = 0; k < out->num_effects && !found; k++)
                if (out->effects[k].id == g) found = true;
            if (!found) goto fail_orphan;
        }
        uint32_t rid = out->strokes[i].region_id;
        if (rid) {
            bool found = false;
            for (int k = 0; k < out->num_regions && !found; k++)
                if (out->regions[k].id == rid) found = true;
            if (!found) goto fail_orphan;
        }
    }

    /* The id counter is DERIVED, never trusted: a stored value at or below an
     * id already in use would hand the next layer a colliding id, which is the
     * exact failure this document arrived with. */
    for (int i = 0; i < out->num_layers; i++)
        if (out->layers[i].id >= out->next_layer_id)
            out->next_layer_id = out->layers[i].id + 1;
    if (!out->next_layer_id)
        out->next_layer_id = 1;

    /* Same rule for the v3 tables: the next id comes from what is actually in
     * the document, so a hand-edited counter cannot mint a collision. */
    out->next_effect_id = 1;
    for (int i = 0; i < out->num_effects; i++)
        if (out->effects[i].id >= out->next_effect_id)
            out->next_effect_id = out->effects[i].id + 1;
    if (!out->next_effect_id) out->next_effect_id = 1;
    out->next_region_id = 1;
    for (int i = 0; i < out->num_regions; i++)
        if (out->regions[i].id >= out->next_region_id)
            out->next_region_id = out->regions[i].id + 1;
    if (!out->next_region_id) out->next_region_id = 1;

    out->migrated_from_v1 = legacy;
    return NULL;    /* accepted */

fail_identity: drawing_doc_free_(out); return "document belongs to another mod or map";
fail_alloc:    drawing_doc_free_(out); return "allocation refused";
fail_short:    drawing_doc_free_(out); return "chunk shorter than its records";
fail_count:    drawing_doc_free_(out); return "chunk count disagrees with header";
fail_range:    drawing_doc_free_(out); return "value outside the documented range";
fail_face:     drawing_doc_free_(out); return "anchor names a face outside this BSP";
fail_name:     drawing_doc_free_(out); return "invalid layer name";
fail_dup:      drawing_doc_free_(out); return "duplicate id or duplicate chunk";
fail_overlap:  drawing_doc_free_(out); return "overlapping or oversized chunk";
fail_unknown:  drawing_doc_free_(out); return "unknown required chunk";
fail_missing:  drawing_doc_free_(out); return "missing required chunk";
fail_trailing: drawing_doc_free_(out); return "trailing bytes after the last chunk";
fail_orphan:   drawing_doc_free_(out); return "stroke references a missing layer";
}

/* ================================================================== */
/* Storage                                                            */
/* ================================================================== */

/* Adopt the tool state a document was saved with.  The values are already
 * range-checked by the parser; publishing them is what makes the brush the
 * player left with the brush they come back to. */
static void drawing_adopt_editor_state_(const q2dr_editor_state_t *ed)
{
    if (!ed)
        return;
    s_dr.tool  = ed->tool;
    s_dr.shape = ed->shape;
    memcpy(s_dr.rgba, ed->rgba, sizeof(s_dr.rgba));
    s_dr.size_wu  = ed->size_wu;
    s_dr.hardness = ed->hardness;
    s_dr.opacity  = ed->opacity;
    /* An all-zero colour would make an invisible brush out of a valid file. */
    if (!s_dr.rgba[3])
        s_dr.rgba[3] = 255;
    /* Slider positions only.  fx_blink_on / fx_deform_on stay off and the
     * active group stays closed, so a reload never resumes an animation. */
    s_dr.fx_blink_hz    = ed->blink_hz;
    s_dr.fx_blink_depth = ed->blink_depth;
    s_dr.fx_deform_hz   = ed->deform_hz;
    s_dr.fx_deform_wu   = ed->deform_wu;
    s_dr.fx_gap_tol_wu  = ed->gap_tol_wu;
}

/* Read the document for the current identity.  READ FLAGS ARE PART OF THE
 * CONTRACT (Hard Rule #51): FS_TYPE_REAL keeps a PAK out, FS_PATH_GAME keeps
 * another mod out, and no FS_FLAG_TEXT because the payload hash is over exact
 * bytes.  A single wrong flag here silently changes what the parser sees. */
static unsigned char *drawing_read_file_(const char *rel, size_t *out_len)
{
    qhandle_t f = 0;
    int64_t len = FS_OpenFile(rel, &f, FS_MODE_READ | FS_TYPE_REAL | FS_PATH_GAME);
    if (!f)
        return NULL;
    if (len <= 0 || len > Q2DR_MAX_BYTES) {
        FS_CloseFile(f);
        return NULL;
    }
    unsigned char *buf = Z_Malloc((size_t)len);
    if (!buf) {
        FS_CloseFile(f);
        return NULL;
    }
    int got = FS_Read(buf, (size_t)len, f);
    FS_CloseFile(f);
    if (got != (int)len) {
        Z_Free(buf);
        return NULL;
    }
    *out_len = (size_t)len;
    return buf;
}

static void drawing_backup_name_(const q2dr_identity_t *id, int n,
                                 char *out, size_t size)
{
    Q_snprintf(out, size, Q2DR_BACKUP_DIR "%s@%08x" Q2DR_EXT ".%d",
               id->map, id->checksum, n);
}

/* --- async save ------------------------------------------------------
 *
 * The job OWNS its document snapshot, its identity and ABSOLUTE paths resolved
 * from the root it was submitted with.  The worker does everything O(n) —
 * serialize, hash, write, byte-identical read-back, backup ladder and the
 * atomic publish — so neither a large document nor the file transaction can
 * stall a frame, and a map/mod change mid-save cannot reroute the result.
 *
 * Transaction order, chosen so a readable primary exists at EVERY instant:
 *
 *     1. write + verify the temporary          primary untouched
 *     2. rotate backups .2 -> .3, .1 -> .2     primary untouched
 *     3. COPY primary -> .1                    primary untouched
 *     4. atomic replace temporary -> primary   old or new, never missing
 *
 * The old code moved the primary into .1 first and published afterwards, so a
 * failure between the two left no primary at all while the code claimed the
 * save was atomic. */

static bool drawing_copy_file_(const char *from_os, const char *to_os)
{
    enum { CHUNK = 64 * 1024 };
    FILE *in = fopen(from_os, "rb");
    if (!in)
        return false;                    /* nothing to back up yet is not an error */
    FILE *out = fopen(to_os, "wb");
    if (!out) { fclose(in); return false; }

    unsigned char *buf = malloc(CHUNK);
    bool ok = buf != NULL;
    while (ok) {
        size_t got = fread(buf, 1, CHUNK, in);
        if (got && fwrite(buf, 1, got, out) != got) { ok = false; break; }
        if (got < CHUNK) { ok = !ferror(in); break; }
    }
    if (buf)
        free(buf);
    if (fclose(out) != 0)
        ok = false;
    fclose(in);
    return ok;
}

/* TEST ONLY: which save-transaction stage fails next (0 = none).
 * 1 temp create, 2 short write, 3 close, 4 read-back mismatch,
 * 5 backup copy, 6 atomic replace.  One-shot: consumed by the worker. */
static _Atomic int s_save_fail_stage;   /* test hook: set on main, consumed on the save worker */

static bool drawing_save_inject_(q2dr_save_job_t *job, int stage)
{
    (void)job;
    if (s_save_fail_stage != stage)
        return false;
    s_save_fail_stage = 0;
    return true;
}

static void drawing_save_work_cb_(void *arg)
{
    s_dr_worker_ctx = true;
    q2dr_save_job_t *job = arg;
    unsigned char *bytes = NULL;
    size_t len = 0;
    FILE *fp;

    job->status = -5;
    /* Serialization is O(layers + strokes + points) and runs HERE, on the
     * worker, over the job's own snapshot — never on the client thread. */
    bytes = drawing_serialize_(&job->snap, &job->id, &job->editor, &len);
    if (!bytes || len <= Q2DR_HEADER_BYTES)
        goto done;

    job->status = -6;
    Q2PROX_CfgSha256Raw(bytes + Q2DR_HEADER_BYTES, len - Q2DR_HEADER_BYTES,
                        bytes + 64);
    memcpy(job->payload_sha, bytes + 64, 32);

    /* "wb" ON PURPOSE.  The verify below requires the bytes on disk to be
     * byte-identical to the candidate; text mode would expand every 0x0A and no
     * save could ever succeed.  This is the exact defect Hard Rule #51 records,
     * so the mode is asserted statically at this call site by the contract
     * guard, not merely believed. */
    job->status = -1;
    fp = drawing_save_inject_(job, 1) ? NULL : fopen(job->tmp_os, "wb");
    if (!fp)
        goto done;
    job->status = -2;
    if (fwrite(bytes, 1, len - (drawing_save_inject_(job, 2) ? 7 : 0), fp)
        != len) {
        fclose(fp);
        goto done;
    }
    /* A full disk reports itself at close; ignoring it would publish a truncated
     * document over a good one. */
    job->status = -3;
    if ((fclose(fp) != 0) | drawing_save_inject_(job, 3))
        goto done;

    /* Read back and compare byte-for-byte — this is what catches a short write,
     * a filter driver and a translation mode. */
    job->status = -4;
    fp = fopen(job->tmp_os, "rb");
    if (!fp)
        goto done;
    unsigned char *back = malloc(len);
    if (!back) { fclose(fp); goto done; }
    size_t got = fread(back, 1, len, fp);
    int extra = fgetc(fp);
    fclose(fp);
    bool identical = (got == len) && (extra == EOF)
                   && memcmp(back, bytes, len) == 0
                   && !drawing_save_inject_(job, 4);
    free(back);
    if (!identical)
        goto done;

    /* --- 2. rotate the ladder; the primary is not touched yet.  A missing
     * rung is a NORMAL state (first saves, or a rung removed by hand) and is
     * skipped silently — rotating a hole spammed "temporary file
     * disappeared" errors into the console (PO, 2026-08-14). --- */
    for (int n = Q2DR_BACKUPS - 1; n >= 1; n--) {
        FILE *have = fopen(job->backup_os[n - 1], "rb");
        if (!have)
            continue;
        fclose(have);
        FS_ReplaceFileOsPath(job->backup_os[n - 1], job->backup_os[n]);
    }
    /* --- 3. the previous document becomes .1 by COPY, so it stays readable
     * as the primary until the publish below actually succeeds --- */
    if (drawing_save_inject_(job, 5)
        || !drawing_copy_file_(job->target_os, job->backup_os[0]))
        job->backup_failed = true;       /* reported; never blocks the save */

    /* --- 4. publish; absolute paths, so the root cannot move under us --- */
    job->status = -7;
    if (drawing_save_inject_(job, 6)
        || FS_ReplaceFileOsPath(job->tmp_os, job->target_os) != Q_ERR_SUCCESS)
        goto done;

    job->status = 0;

done:
    if (bytes)
        free(bytes);
    /* LAST, and after every store above: the barrier spins on this flag. */
    s_dr_worker_ctx = false;
    atomic_store_explicit(&job->worker_done, true, memory_order_release);
}

static void drawing_save_done_cb_(void *arg)
{
    q2dr_save_job_t *job = arg;

    /* Publish to shared state ONLY for the generation that produced the job.
     * A late completion after a map/mod change owns a document that no longer
     * exists here; its file transaction already happened in the worker against
     * its own root, and touching s_dr now would stamp another document's save
     * state (and, before this, build its backups from the WRONG identity). */
    if (job->generation == s_dr.doc_generation) {
        if (job->status == 0) {
            s_dr.save_state = Q2DR_SAVE_OK;
            s_dr.saved_revision = job->revision;
            drds_note_local_saved_(&job->id, job->payload_sha,
                                   (uint32_t)job->snap.num_layers,
                                   (uint32_t)job->snap.num_strokes,
                                   (uint32_t)job->snap.num_points);
            s_dr.save_reason = job->backup_failed
                             ? "saved, but the backup ladder did not rotate"
                             : NULL;
            if (s_dr.doc.revision == job->revision)
                s_dr.doc.dirty = false;    /* nothing changed while we saved */
        } else {
            s_dr.save_state = Q2DR_SAVE_FAILED;
            s_dr.save_reason =
                  job->status == -1 ? "could not create the temporary file"
                : job->status == -2 ? "write failed"
                : job->status == -3 ? "close failed (disk full?)"
                : job->status == -4 ? "the temporary file did not survive the write"
                : job->status == -5 ? "the document could not be serialized"
                : job->status == -6 ? "the payload could not be hashed"
                                    : "atomic replace refused";
            /* Keep the last good target and stay dirty; never retry every frame. */
        }
        if (s_dr.save_job == job)
            s_dr.save_job = NULL;
    }

    drawing_doc_free_(&job->snap);
    Z_Free(job);
}

/* Bounded ownership handoff: three memcpys of already-packed arrays, not a
 * per-record serialization pass.  This is what keeps a 100000-anchor document
 * off the client thread while still giving the worker something immutable. */
static bool drawing_snapshot_doc_(q2dr_doc_t *dst, const q2dr_doc_t *src)
{
    memset(dst, 0, sizeof(*dst));
    dst->heap_c        = true;     /* worker-safe: never touches the Zone */
    dst->opacity       = src->opacity;
    dst->next_layer_id = src->next_layer_id;
    dst->revision      = src->revision;

    if (src->num_layers > 0) {
        if (!drawing_doc_reserve_layers_(dst, src->num_layers)) goto fail;
        memcpy(dst->layers, src->layers, sizeof(*dst->layers) * (size_t)src->num_layers);
        dst->num_layers = src->num_layers;
    }
    if (src->num_strokes > 0) {
        if (!drawing_doc_reserve_strokes_(dst, src->num_strokes)) goto fail;
        memcpy(dst->strokes, src->strokes, sizeof(*dst->strokes) * (size_t)src->num_strokes);
        dst->num_strokes = src->num_strokes;
    }
    if (src->num_points > 0) {
        if (!drawing_doc_reserve_points_(dst, src->num_points)) goto fail;
        memcpy(dst->points, src->points, sizeof(*dst->points) * (size_t)src->num_points);
        dst->num_points = src->num_points;
    }
    /* v3 tables travel with the snapshot: an async save that dropped them would
     * write a document whose strokes reference effects and regions the file no
     * longer contains, and the next load would reject it as orphaned. */
    dst->next_effect_id = src->next_effect_id;
    dst->next_region_id = src->next_region_id;
    if (src->num_effects > 0) {
        if (!drawing_doc_reserve_effects_(dst, src->num_effects)) goto fail;
        memcpy(dst->effects, src->effects, sizeof(*dst->effects) * (size_t)src->num_effects);
        dst->num_effects = src->num_effects;
    }
    if (src->num_regions > 0) {
        if (!drawing_doc_reserve_regions_(dst, src->num_regions)) goto fail;
        memcpy(dst->regions, src->regions, sizeof(*dst->regions) * (size_t)src->num_regions);
        dst->num_regions = src->num_regions;
    }
    if (src->num_loops > 0) {
        if (!drawing_doc_reserve_loops_(dst, src->num_loops)) goto fail;
        memcpy(dst->loops, src->loops, sizeof(*dst->loops) * (size_t)src->num_loops);
        dst->num_loops = src->num_loops;
    }
    if (src->num_region_points > 0) {
        if (!drawing_doc_reserve_region_points_(dst, src->num_region_points)) goto fail;
        memcpy(dst->region_points, src->region_points,
               sizeof(*dst->region_points) * (size_t)src->num_region_points);
        dst->num_region_points = src->num_region_points;
    }
    return true;
fail:
    drawing_doc_free_(dst);
    return false;
}

/* A TEST DOCUMENT IS NOT THE PLAYER'S, AND MAY NEVER BE WRITTEN AS ONE.
 *
 * Every fixture swaps a scratch document in and puts the player's back.  If it
 * dies in between - an assertion, a fatal, a crash - the scratch is what the
 * shutdown/map-change save then writes to the player's path, and their drawing
 * is gone.  That is not hypothetical: it cost the PO's q2dm4 document
 * (2026-08-06, recovered from the backup ladder).  While this counter is up,
 * every save path refuses and says why. */
static int s_fx_scratch_depth;

static void drawing_scratch_enter_(void)
{
    s_fx_scratch_depth++;
}

static void drawing_scratch_leave_(void)
{
    if (s_fx_scratch_depth > 0)
        s_fx_scratch_depth--;
}

static bool drawing_scratch_active_(void)
{
    return s_fx_scratch_depth > 0;
}

static void drawing_request_save_(const char *reason)
{
    char rel[MAX_QPATH], dir[MAX_OSPATH];

    if (!s_dr.doc_loaded || !s_dr.id.valid)
        return;
    if (drawing_scratch_active_()) {
        /* A fixture has the player's document swapped out.  Writing now would
         * put a TEST document on their path - which is exactly how the PO's
         * q2dm4 drawing was lost when a fixture died mid-run (2026-08-06). */
        Com_WPrintf("AVFX drawing: refusing to save (%s) while a test document "
                    "is in place.\n", reason ? reason : "no reason");
        return;
    }
    if (s_dr.save_state == Q2DR_SAVE_RUNNING) {
        s_dr.save_pending = true;      /* coalesce: one in-flight save, newest wins */
        return;
    }
    if (!s_dr.doc.dirty && s_dr.saved_revision == s_dr.doc.revision)
        return;

    Q_snprintf(dir, sizeof(dir), "%s/" Q2DR_BACKUP_DIR, fs_gamedir);
    FS_CreatePath(dir);

    q2dr_save_job_t *job = Z_Mallocz(sizeof(*job));
    if (!drawing_snapshot_doc_(&job->snap, &s_dr.doc)) {
        Z_Free(job);
        s_dr.save_state = Q2DR_SAVE_FAILED;
        s_dr.save_reason = "the document could not be snapshotted";
        return;
    }
    job->id         = s_dr.id;
    job->generation = s_dr.doc_generation;
    job->revision   = s_dr.doc.revision;
    job->editor.tool     = s_dr.tool;
    job->editor.shape    = s_dr.shape;
    memcpy(job->editor.rgba, s_dr.rgba, sizeof(job->editor.rgba));
    job->editor.size_wu  = s_dr.size_wu;
    job->editor.hardness = s_dr.hardness;
    job->editor.opacity  = s_dr.opacity;
    job->editor.blink_hz    = s_dr.fx_blink_hz;
    job->editor.blink_depth = s_dr.fx_blink_depth;
    job->editor.deform_hz   = s_dr.fx_deform_hz;
    job->editor.deform_wu   = s_dr.fx_deform_wu;
    job->editor.gap_tol_wu  = s_dr.fx_gap_tol_wu;

    /* Absolute, resolved ONCE from the root this job belongs to. */
    drawing_doc_path_(&s_dr.id, rel, sizeof(rel));
    Q_snprintf(job->target_os, sizeof(job->target_os), "%s/%s", fs_gamedir, rel);
    Q_snprintf(job->tmp_os, sizeof(job->tmp_os), "%s/%s.tmp", fs_gamedir, rel);
    for (int n = 1; n <= Q2DR_BACKUPS; n++) {
        char bak[MAX_QPATH];
        drawing_backup_name_(&s_dr.id, n, bak, sizeof(bak));
        Q_snprintf(job->backup_os[n - 1], sizeof(job->backup_os[0]),
                   "%s/%s", fs_gamedir, bak);
    }

    s_dr.save_job = job;
    s_dr.save_state = Q2DR_SAVE_RUNNING;
    s_dr.save_pending = false;
    s_dr.save_reason = reason;

    asyncwork_t work = {
        .work_cb = drawing_save_work_cb_,
        .done_cb = drawing_save_done_cb_,
        .cb_arg = job,
    };
    Com_QueueAsyncWork(&work);
}

/* A REAL barrier for the Drawing save.
 *
 * `Com_CompleteAsyncWork()` is not one: it `pthread_mutex_trylock`s and drains
 * only work that has ALREADY finished, so a running save survived a map or mod
 * change and its late completion then ran against a freed document, a new root
 * and a foreign identity.  Here we wait on the job's own completion flag, then
 * let the ordinary completion path run while the old root is still current.
 *
 * Bounded: a wedged worker must not hang the client.  On timeout the job is
 * DISOWNED, not freed — it owns its snapshot and its absolute paths, finishes
 * its own transaction, and its completion sees a different generation and
 * touches nothing shared. */
#define Q2DR_SAVE_BARRIER_MS 4000

static bool drawing_save_barrier_(const char *why)
{
    q2dr_save_job_t *job = s_dr.save_job;
    unsigned t0;

    (void)why;
    if (!job || s_dr.save_state != Q2DR_SAVE_RUNNING) {
        Com_CompleteAsyncWork();
        return true;
    }

    t0 = Sys_Milliseconds();
    while (!atomic_load_explicit(&job->worker_done, memory_order_acquire)) {
        if (Sys_Milliseconds() - t0 >= Q2DR_SAVE_BARRIER_MS) {
            Com_WPrintf("AVFX drawing: a save is still running after %u ms; "
                        "it will finish on its own root and publish nothing "
                        "into the new one.\n", (unsigned)Q2DR_SAVE_BARRIER_MS);
            s_dr.save_job = NULL;      /* disowned; the job frees itself */
            s_dr.save_state = Q2DR_SAVE_FAILED;
            s_dr.save_reason = "the previous save did not finish in time";
            return false;
        }
        Sys_Sleep(1);
    }
    /* The worker is finished; run its completion now, with this root current. */
    Com_CompleteAsyncWork();
    return true;
}

/* Load the document for the current identity, walking the bounded backup ladder
 * newest to oldest.  Recovery is reported truthfully and never overwrites the
 * corrupt primary until an explicit successful save. */
static void drawing_load_(void)
{
    char rel[MAX_QPATH];
    size_t len = 0;
    unsigned char *data;
    const char *err;
    q2dr_doc_t doc;

    s_dr.load_failed = false;
    s_dr.load_reason = NULL;

    /* ADR 2026-08-13: ordinary map entry resolves through the ACTIVE dataset
     * manifest.  A map the manifest does not list is EXPLICIT EMPTY state --
     * never a stale local file from a previous preset. */
    switch (drds_adoption_()) {
    case 1: goto fresh_empty;
    case 2: return;
    default: break;
    }

    drawing_doc_path_(&s_dr.id, rel, sizeof(rel));
    data = drawing_read_file_(rel, &len);
    if (data) {
        q2dr_editor_state_t ed;
        err = drawing_parse_(data, len, &s_dr.id, &doc, &ed);
        if (!err) {
            drawing_doc_free_(&s_dr.doc);
            s_dr.doc = doc;
            s_dr.doc_loaded = true;
            s_dr.saved_revision = doc.revision;
            drawing_adopt_editor_state_(&ed);
            if (doc.migrated_from_v1) {
                /* Keep the ORIGINAL v1 bytes next to the document before this
                 * session's first save rewrites it as v2.  A migration that
                 * destroys its own input is not a migration. */
                char keep[MAX_QPATH];
                Q_snprintf(keep, sizeof(keep), Q2DR_BACKUP_DIR "%s@%08x" Q2DR_EXT ".v1",
                           s_dr.id.map, s_dr.id.checksum);
                if (!FS_FileExistsEx(keep, FS_TYPE_REAL | FS_PATH_GAME)) {
                    char dir[MAX_OSPATH];
                    Q_snprintf(dir, sizeof(dir), "%s/" Q2DR_BACKUP_DIR, fs_gamedir);
                    FS_CreatePath(dir);
                    FS_WriteFile(keep, data, len);
                }
                Com_Printf("AVFX drawing: migrated a v1 document to v2; the "
                           "original is kept as %s\n", keep);
                s_dr.doc.dirty = true;
            }
            if (doc.repaired_dup_layers > 0) {
                /* Say it out loud and mark the document dirty so the next save
                 * writes the repaired form; silently carrying a broken file
                 * forward is how it stayed broken. */
                Com_Printf("AVFX drawing: repaired %d duplicate layer id(s) "
                           "on load; every stroke was kept.\n",
                           doc.repaired_dup_layers);
                s_dr.doc.dirty = true;
            }
            Z_Free(data);
            return;
        }
        Z_Free(data);
        s_dr.load_reason = err;
        s_dr.load_failed = true;
    }

    for (int n = 1; n <= Q2DR_BACKUPS; n++) {
        char bak[MAX_QPATH];
        q2dr_editor_state_t ed;
        drawing_backup_name_(&s_dr.id, n, bak, sizeof(bak));
        data = drawing_read_file_(bak, &len);
        if (!data)
            continue;
        err = drawing_parse_(data, len, &s_dr.id, &doc, &ed);
        Z_Free(data);
        if (!err) {
            drawing_doc_free_(&s_dr.doc);
            s_dr.doc = doc;
            s_dr.doc_loaded = true;
            s_dr.saved_revision = doc.revision;
            drawing_adopt_editor_state_(&ed);
            Com_Printf("AVFX drawing: recovered from backup %d "
                       "(the primary file was rejected: %s)\n",
                       n, s_dr.load_reason ? s_dr.load_reason : "missing");
            return;
        }
    }

fresh_empty:
    /* No valid file: an empty document is a normal state, not an error. */
    drawing_doc_free_(&s_dr.doc);
    s_dr.doc.opacity = 1.0f;
    s_dr.doc.next_layer_id = 1;
    s_dr.doc.next_effect_id = 1;
    s_dr.doc.next_region_id = 1;
    s_dr.doc_loaded = true;
    s_dr.saved_revision = 0;
}

/* ================================================================== */
/* Undo / redo                                                        */
/* ================================================================== */

typedef enum {
    Q2DR_TX_STROKE = 0,     /* additive: the inverse is a truncation */
    Q2DR_TX_SNAPSHOT,       /* destructive: before/after document images */
} q2dr_tx_kind_t;

typedef struct {
    q2dr_tx_kind_t kind;
    /* stroke */
    int            stroke_index;
    int            point_first;
    int            point_count;
    /* snapshot */
    unsigned char *before;
    size_t         before_len;
    unsigned char *after;
    size_t         after_len;
} q2dr_tx_t;

static q2dr_tx_t s_undo[Q2DR_UNDO_MAX];
static int       s_undo_count;      /* entries currently in the window */
static int       s_undo_head;       /* next write slot (ring) */
static int       s_redo_count;      /* entries above the head that can be redone */

static void drawing_tx_free_(q2dr_tx_t *tx)
{
    if (tx->before) free(tx->before);
    if (tx->after)  free(tx->after);
    memset(tx, 0, sizeof(*tx));
}

static void drawing_undo_clear_(void)
{
    for (int i = 0; i < Q2DR_UNDO_MAX; i++)
        drawing_tx_free_(&s_undo[i]);
    s_undo_count = s_undo_head = s_redo_count = 0;
}

static void drawing_fx_collect_(void);

static q2dr_tx_t *drawing_tx_push_(void)
{
    /* A new action invalidates the redo tail. */
    for (int i = 0; i < s_redo_count; i++) {
        int slot = (s_undo_head + i) % Q2DR_UNDO_MAX;
        drawing_tx_free_(&s_undo[slot]);
    }
    s_redo_count = 0;
    /* The redo tail is gone, so a group whose only member was undone can no
     * longer come back and may be collected.  Doing this on UNDO instead would
     * delete the group a pending redo still references, and the next save
     * would write a stroke pointing at nothing. */
    drawing_fx_collect_();

    q2dr_tx_t *tx = &s_undo[s_undo_head];
    drawing_tx_free_(tx);                 /* the window drops the oldest entry;
                                           * committed document content is NOT
                                           * touched, only the ability to undo it */
    s_undo_head = (s_undo_head + 1) % Q2DR_UNDO_MAX;
    if (s_undo_count < Q2DR_UNDO_MAX)
        s_undo_count++;
    return tx;
}

/* An undo image carries the DOCUMENT plus the tool state that produced it, so
 * undo/redo restores what the player actually had. */
static void drawing_current_editor_state_(q2dr_editor_state_t *ed)
{
    ed->tool  = s_dr.tool;
    ed->shape = s_dr.shape;
    memcpy(ed->rgba, s_dr.rgba, sizeof(ed->rgba));
    ed->size_wu  = s_dr.size_wu;
    ed->hardness = s_dr.hardness;
    ed->opacity  = s_dr.opacity;
    ed->blink_hz    = s_dr.fx_blink_hz;
    ed->blink_depth = s_dr.fx_blink_depth;
    ed->deform_hz   = s_dr.fx_deform_hz;
    ed->deform_wu   = s_dr.fx_deform_wu;
    ed->gap_tol_wu  = s_dr.fx_gap_tol_wu;
}

static unsigned char *drawing_snapshot_(size_t *len)
{
    q2dr_editor_state_t ed;
    drawing_current_editor_state_(&ed);
    return drawing_serialize_(&s_dr.doc, &s_dr.id, &ed, len);
}

static bool drawing_restore_(const unsigned char *bytes, size_t len)
{
    q2dr_doc_t doc;
    const char *err;

    if (!bytes || len == 0)
        return false;
    /* The snapshot never left this process, so the payload hash was never
     * patched in; validate structurally by re-parsing with the hash recomputed. */
    unsigned char *copy = Z_Malloc(len);
    if (!copy)
        return false;
    memcpy(copy, bytes, len);
    Q2PROX_CfgSha256Raw(copy + Q2DR_HEADER_BYTES, len - Q2DR_HEADER_BYTES, copy + 64);
    err = drawing_parse_(copy, len, &s_dr.id, &doc, NULL);
    Z_Free(copy);
    if (err) {
        Com_EPrintf("AVFX drawing: undo image rejected (%s)\n", err);
        return false;
    }
    uint32_t rev = s_dr.doc.revision;
    drawing_doc_free_(&s_dr.doc);
    s_dr.doc = doc;
    s_dr.doc.revision = rev + 1;
    s_dr.doc.dirty = true;
    return true;
}

/* Record a destructive action.  Call BEFORE mutating, then commit after. */
static unsigned char *drawing_tx_begin_snapshot_(size_t *len)
{
    return drawing_snapshot_(len);
}

static void drawing_tx_commit_snapshot_(unsigned char *before, size_t before_len)
{
    q2dr_tx_t *tx;
    size_t after_len = 0;
    unsigned char *after = drawing_snapshot_(&after_len);

    if (!before || !after) {
        if (before) free(before);
        if (after)  free(after);
        return;
    }
    tx = drawing_tx_push_();
    tx->kind = Q2DR_TX_SNAPSHOT;
    tx->before = before;
    tx->before_len = before_len;
    tx->after = after;
    tx->after_len = after_len;
}

static bool drawing_undo_(void)
{
    if (s_undo_count <= 0)
        return false;
    int slot = (s_undo_head - 1 + Q2DR_UNDO_MAX) % Q2DR_UNDO_MAX;
    q2dr_tx_t *tx = &s_undo[slot];

    if (tx->kind == Q2DR_TX_STROKE) {
        if (tx->stroke_index < 0 || tx->stroke_index >= s_dr.doc.num_strokes)
            return false;
        s_dr.doc.num_strokes = tx->stroke_index;
        s_dr.doc.num_points  = tx->point_first;
        s_dr.doc.revision++;
        s_dr.doc.dirty = true;
    } else if (!drawing_restore_(tx->before, tx->before_len)) {
        return false;
    }

    s_undo_head = slot;
    s_undo_count--;
    s_redo_count++;
    return true;
}

static bool drawing_redo_(void)
{
    if (s_redo_count <= 0)
        return false;
    q2dr_tx_t *tx = &s_undo[s_undo_head];

    if (tx->kind == Q2DR_TX_STROKE) {
        /* The stroke's records were never freed — the arrays were only
         * truncated — so redo restores them by extending the counts again. */
        if (tx->stroke_index != s_dr.doc.num_strokes
            || tx->point_first != s_dr.doc.num_points)
            return false;
        if (tx->stroke_index + 1 > s_dr.doc.cap_strokes)
            return false;
        if (tx->point_first + tx->point_count > s_dr.doc.cap_points)
            return false;
        s_dr.doc.num_strokes = tx->stroke_index + 1;
        s_dr.doc.num_points  = tx->point_first + tx->point_count;
        s_dr.doc.revision++;
        s_dr.doc.dirty = true;
    } else if (!drawing_restore_(tx->after, tx->after_len)) {
        return false;
    }

    s_undo_head = (s_undo_head + 1) % Q2DR_UNDO_MAX;
    s_undo_count++;
    s_redo_count--;
    return true;
}

/* ================================================================== */
/* Layers                                                             */
/* ================================================================== */

static int drawing_doc_layer_index_(const q2dr_doc_t *doc, uint32_t id)
{
    for (int i = 0; i < doc->num_layers; i++)
        if (doc->layers[i].id == id)
            return i;
    return -1;
}

static int drawing_layer_index_by_id_(uint32_t id)
{
    return drawing_doc_layer_index_(&s_dr.doc, id);
}

static int drawing_layer_new_(const char *name)
{
    if (s_dr.doc.num_layers >= Q2DR_MAX_LAYERS)
        return -1;
    if (!drawing_doc_reserve_layers_(&s_dr.doc, s_dr.doc.num_layers + 1))
        return -1;

    q2dr_layer_t *l = &s_dr.doc.layers[s_dr.doc.num_layers];
    memset(l, 0, sizeof(*l));
    l->id = s_dr.doc.next_layer_id ? s_dr.doc.next_layer_id : 1;
    s_dr.doc.next_layer_id = l->id + 1;
    if (name && name[0]) {
        Q_strlcpy(l->name, name, sizeof(l->name));
    } else {
        /* Numbered by the layer's own id, so two layers never share a default
         * name even after deletions - three rows all reading "Drawing" is
         * exactly what the PO could not tell apart. */
        Q_snprintf(l->name, sizeof(l->name),
                   CL_RussianDisplayEnabled() ? "Слой %u" : "Layer %u",
                   (unsigned)l->id);
    }
    l->visible = 1;
    l->opacity = 1.0f;
    l->order = s_dr.doc.num_layers;
    s_dr.doc.num_layers++;
    s_dr.doc.revision++;
    s_dr.doc.dirty = true;
    return s_dr.doc.num_layers - 1;
}

static int drawing_active_layer_(void)
{
    if (s_dr.selected_layer >= 0 && s_dr.selected_layer < s_dr.doc.num_layers)
        return s_dr.selected_layer;
    if (s_dr.doc.num_layers > 0) {
        s_dr.selected_layer = 0;
        return 0;
    }
    s_dr.selected_layer = drawing_layer_new_(NULL);
    return s_dr.selected_layer;
}

/* ================================================================== */
/* Picking — screen point to an exact, stable face anchor             */
/* ================================================================== */

static bool drawing_screen_ray_(int wx, int wy, vec3_t out_start, vec3_t out_dir)
{
    int cx = 0, cy = 0;

    /* Outside the presented content (letterbox / pillarbox) is not a target. */
    if (!SCR_WindowToContent(wx, wy, &cx, &cy))
        return false;

    const refdef_t *rd = &cl.refdef;
    if (rd->width <= 0 || rd->height <= 0)
        return false;

    float nx = 2.0f * ((float)(cx - rd->x) / (float)rd->width) - 1.0f;
    float ny = 1.0f - 2.0f * ((float)(cy - rd->y) / (float)rd->height);
    if (nx < -1.0f || nx > 1.0f || ny < -1.0f || ny > 1.0f)
        return false;                       /* over the HUD, not the 3D viewport */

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
 * The client trace is the occlusion gate: when a dynamic entity or a moving
 * brush submodel is nearer, the cursor is invalid and nothing is painted
 * through it.  The topology resolver is then required to agree with the
 * collision hit in both plane normal and distance, so a face is never guessed. */
static bool drawing_pick_(int wx, int wy, q2px_topo_rayhit_t *hit,
                          const char **why)
{
    vec3_t start, dir, end;
    trace_t tr;

    if (why) *why = NULL;
    if (cls.state != ca_active || !cl.bsp) {
        if (why) *why = "no map";
        return false;
    }
    if (!drawing_screen_ray_(wx, wy, start, dir)) {
        if (why) *why = "outside the 3D view";
        return false;
    }

    VectorMA(start, Q2DR_PICK_RANGE_WU, dir, end);
    CL_Trace(&tr, start, end, vec3_origin, vec3_origin, MASK_SOLID);
    if (tr.fraction >= 1.0f) {
        if (why) *why = "nothing under the cursor";
        return false;
    }
    if (tr.ent && tr.ent != (struct edict_s *)cl_entities) {
        if (why) *why = "a moving object is in the way";
        return false;
    }
    if (tr.surface && (tr.surface->flags
        & (SURF_SKY | SURF_WARP | SURF_NODRAW | SURF_TRANS_MASK))) {
        if (why) *why = "sky, liquid or a see-through surface";
        return false;
    }

    const q2px_surface_topology_t *topo =
        Q2PX_SurfaceTopology_Ensure(cl.bsp, "surface drawing pick");
    if (!topo) {
        if (why) *why = "no topology";
        return false;
    }

    float dist = tr.fraction * Q2DR_PICK_RANGE_WU;
    if (!Q2PX_SurfaceTopology_ResolveRayHit(topo, start, dir, Q2DR_PICK_RANGE_WU,
                                            tr.plane.normal, dist, hit)) {
        if (why) *why = "not a paintable surface";
        return false;
    }

    /* Lane gates decide both presentation AND whether a face is a valid target.
     * They never touch stored data — turning a lane back on restores exactly
     * the drawings that were already there. */
    bool floorish = hit->normal[2] >= 0.35f;
    bool wallish  = hit->normal[2] > -0.35f && hit->normal[2] < 0.35f;
    bool ceiling  = hit->normal[2] <= -0.35f;
    if ((wallish || ceiling) && !(dr_walls && dr_walls->integer)) {
        if (why) *why = "walls and ceilings are off";
        return false;
    }
    if (floorish && !(dr_floors && dr_floors->integer)) {
        if (why) *why = "floors and slopes are off";
        return false;
    }
    return true;
}

/* World hit -> canonical face-local (u,v).  The basis comes from the topology
 * owner, so an anchor means the same thing to the editor and to the renderer. */
static void drawing_anchor_(const q2px_topo_rayhit_t *hit, float *u, float *v)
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

/* ================================================================== */
/* Strokes                                                            */
/* ================================================================== */

/* Panel drag state: the title bar moves the toolbox, which is how the
 * position cvars get their values without typing them. */
static bool s_drag_active;
static int  s_drag_dx, s_drag_dy;
static bool s_stroke_active;
static int  s_stroke_first_point;
static int  s_stroke_index;
static int  s_stroke_last_x, s_stroke_last_y;
static bool s_stroke_has_last;


/* ================================================================== */
/* Effect groups                                                      */
/* ================================================================== */
/*
 * The two checkboxes describe what FUTURE content receives.  They never retag
 * content that is already committed, so a flag change CLOSES the open group
 * instead of editing it, and the next stroke opens a new one.
 *
 * A group record is created at the first COMMIT, never when the checkbox is
 * ticked: an enable that never drew anything must not reach the file.
 */
static uint32_t drawing_fx_flags_(void)
{
    return (s_dr.fx_blink_on  ? Q2DR_EFFECT_BLINK  : 0u)
         | (s_dr.fx_deform_on ? Q2DR_EFFECT_DEFORM : 0u);
}

static int drawing_doc_fx_index_(const q2dr_doc_t *doc, uint32_t id)
{
    if (!id)
        return -1;
    for (int i = 0; i < doc->num_effects; i++)
        if (doc->effects[i].id == id)
            return i;
    return -1;
}

static int drawing_fx_index_(uint32_t id)
{
    return drawing_doc_fx_index_(&s_dr.doc, id);
}

/* A checkbox moved.  The open group keeps exactly the parameters its members
 * were committed with; only what comes NEXT is affected. */
static void drawing_fx_flags_changed_(void)
{
    s_dr.fx_active_group = 0;
}

/* Deterministic phase: no clock and no RNG, so a reload and every receiver in
 * the frame agree on where in the cycle a group is. */
static uint32_t drawing_fx_seed_(uint32_t id)
{
    uint32_t h = id * 2654435761u;
    h ^= (s_dr.doc.revision + 1u) * 2246822519u;
    h ^= h >> 15;
    h *= 2654435761u;
    return h ? h : 1u;
}

/* A slider moved.  Before the first commit there is no record yet, so only the
 * pending values change; after it the OPEN group is tuned live and its already
 * committed members follow - that is the "tune the object while drawing it"
 * behaviour, and it is exactly why a FLAG change may not do the same. */
static void drawing_fx_params_changed_(void)
{
    int i = drawing_fx_index_(s_dr.fx_active_group);
    if (i < 0)
        return;
    q2dr_effect_t *e = &s_dr.doc.effects[i];
    e->blink_hz    = s_dr.fx_blink_hz;
    e->blink_depth = s_dr.fx_blink_depth;
    e->deform_hz   = s_dr.fx_deform_hz;
    e->deform_wu   = s_dr.fx_deform_wu;
    s_dr.doc.revision++;
    s_dr.doc.dirty = true;
    s_dr.autosave_at_ms = cls.realtime + 1500;
}

/* Capture at COMMIT.  Returns false only when the bounded table is full, and
 * the caller then refuses the whole edit rather than quietly committing paint
 * that the player asked to animate and would get back static. */
static bool drawing_fx_capture_(uint8_t tool, uint32_t *out)
{
    uint32_t flags = drawing_fx_flags_();

    *out = 0;
    /* The eraser removes accumulated coverage; there is nothing for it to
     * animate, and tagging it would make a group that owns no ink. */
    if (!flags || tool == Q2DR_TOOL_ERASER)
        return true;
    if (drawing_fx_index_(s_dr.fx_active_group) >= 0) {
        *out = s_dr.fx_active_group;
        return true;
    }
    if (s_dr.doc.num_effects >= Q2DR_MAX_EFFECTS)
        return false;
    if (!drawing_doc_reserve_effects_(&s_dr.doc, s_dr.doc.num_effects + 1))
        return false;

    uint32_t id = s_dr.doc.next_effect_id;
    if (!id)
        id = 1;
    q2dr_effect_t *e = &s_dr.doc.effects[s_dr.doc.num_effects];
    memset(e, 0, sizeof(*e));
    e->id          = id;
    e->flags       = flags;
    e->blink_hz    = s_dr.fx_blink_hz;
    e->blink_depth = s_dr.fx_blink_depth;
    e->deform_hz   = s_dr.fx_deform_hz;
    e->deform_wu   = s_dr.fx_deform_wu;
    e->phase_seed  = drawing_fx_seed_(id);
    s_dr.doc.num_effects++;
    s_dr.doc.next_effect_id = id + 1;
    s_dr.fx_active_group = id;
    *out = id;
    return true;
}

/* Drop groups nothing references any more.  Undo restores whole documents, so
 * a group can survive its last member; leaving it would grow the table by one
 * record per undone enable. */
static void drawing_fx_collect_(void)
{
    for (int i = 0; i < s_dr.doc.num_effects; ) {
        uint32_t id = s_dr.doc.effects[i].id;
        bool used = false;
        for (int k = 0; k < s_dr.doc.num_strokes && !used; k++)
            if (s_dr.doc.strokes[k].effect_group == id)
                used = true;
        if (used || id == s_dr.fx_active_group) {
            i++;
            continue;
        }
        for (int m = i; m + 1 < s_dr.doc.num_effects; m++)
            s_dr.doc.effects[m] = s_dr.doc.effects[m + 1];
        s_dr.doc.num_effects--;
    }
}

static bool drawing_stroke_begin_(void)
{
    int layer = drawing_active_layer_();
    uint32_t group = 0;
    if (layer < 0)
        return false;
    if (s_dr.doc.num_strokes >= Q2DR_MAX_STROKES)
        return false;
    if (!drawing_doc_reserve_strokes_(&s_dr.doc, s_dr.doc.num_strokes + 1))
        return false;
    /* Capture BEFORE anything is written: a full effect table refuses the
     * stroke instead of committing it silently static. */
    if (!drawing_fx_capture_(s_dr.tool, &group))
        return false;

    s_stroke_index = s_dr.doc.num_strokes;
    s_stroke_first_point = s_dr.doc.num_points;
    s_stroke_active = true;
    s_stroke_has_last = false;

    q2dr_stroke_t *s = &s_dr.doc.strokes[s_stroke_index];
    memset(s, 0, sizeof(*s));
    s->layer_id = s_dr.doc.layers[layer].id;
    s->tool = s_dr.tool;
    s->shape = s_dr.shape;
    memcpy(s->rgba, s_dr.rgba, 4);
    s->size_wu = s_dr.size_wu;
    s->hardness = s_dr.hardness;
    s->opacity = s_dr.opacity;
    s->first_point = s_stroke_first_point;
    s->num_points = 0;
    s->effect_group = group;
    s->region_id = 0;
    return true;
}

static void drawing_stroke_point_(const q2px_topo_rayhit_t *hit)
{
    if (!s_stroke_active)
        return;
    if (s_dr.doc.num_points >= Q2DR_MAX_POINTS)
        return;
    if (!drawing_doc_reserve_points_(&s_dr.doc, s_dr.doc.num_points + 1))
        return;

    q2dr_point_t *p = &s_dr.doc.points[s_dr.doc.num_points];
    p->bsp_face = hit->bsp_face;
    drawing_anchor_(hit, &p->u, &p->v);
    p->coverage = 1.0f;
    s_dr.doc.num_points++;
}

/* Abort an in-flight stroke without creating a transaction.  In particular a
 * fill which cannot fit the complete page budget must leave revision, dirty
 * state, undo history and autosave scheduling exactly as they were. */
static void drawing_stroke_cancel_(void)
{
    if (!s_stroke_active)
        return;
    s_dr.doc.num_points = s_stroke_first_point;
    if (s_stroke_index >= 0 && s_stroke_index < s_dr.doc.cap_strokes)
        memset(&s_dr.doc.strokes[s_stroke_index], 0,
               sizeof(s_dr.doc.strokes[s_stroke_index]));
    s_stroke_active = false;
    s_stroke_has_last = false;
}

static void drawing_stroke_commit_(void)
{
    if (!s_stroke_active)
        return;
    s_stroke_active = false;

    int count = s_dr.doc.num_points - s_stroke_first_point;
    if (count <= 0) {
        /* Nothing landed on a valid face: not a transaction at all. */
        s_dr.doc.num_points = s_stroke_first_point;
        return;
    }

    q2dr_stroke_t *s = &s_dr.doc.strokes[s_stroke_index];
    s->num_points = count;
    s_dr.doc.num_strokes = s_stroke_index + 1;
    s_dr.doc.revision++;
    s_dr.doc.dirty = true;

    q2dr_tx_t *tx = drawing_tx_push_();
    tx->kind = Q2DR_TX_STROKE;
    tx->stroke_index = s_stroke_index;
    tx->point_first = s_stroke_first_point;
    tx->point_count = count;

    /* Debounced after a completed transaction — never per sampled point. */
    s_dr.autosave_at_ms = cls.realtime + 1500;
}

/* ================================================================== */
/* Derived sparse raster pages (CPU staging)                          */
/* ================================================================== */

/* The vector document is authoritative; everything below is a disposable
 * cache.  Arbitrary user strokes must never become an unbounded GLSL loop or a
 * draw call per stroke, so transactions are converted here into fixed-size
 * pages in the face's canonical plane basis.
 *
 * Layout: every PAINTED face owns one contiguous block of pages covering the
 * bounding rectangle of its painted tiles.  That is genuinely sparse (unpainted
 * faces own nothing) and needs no shader-side hash probing — the face record
 * gives base layer, extent and origin, and the fragment computes one index. */

#define Q2DR_PAGE_TEXELS   (Q2DR_PAGE_DIM * Q2DR_PAGE_DIM)
#define Q2DR_PAGE_BYTES    (Q2DR_PAGE_TEXELS * 4)
/* Fixed GPU budget: 64 MiB by default (TZ §14), expressed in pages. */
#define Q2DR_MAX_PAGES     ((64 * 1024 * 1024) / Q2DR_PAGE_BYTES)

/* In-flight stroke state (defined with the editing code below; declared here
 * because the rasterizer now includes the ACTIVE stroke - a line must appear
 * under the moving brush, not after the button is released). */
static bool s_stroke_active;
static int  s_stroke_first_point;
static int  s_stroke_index;

/* Toolbox latches.  Declared here, with the rest of the transient input state,
 * because the input barrier lives above the toolbox and EVERY latch that can
 * swallow motion has to be released there. */
static int  s_slider_act;            /* slider being dragged, 0 = none */
static int  s_dropdown;              /* 0, DR_ACT_TOOL or DR_ACT_SHAPE */
static bool s_rename_active;

/* Editor state (tool, shape, colour, brush) lives in the document's META
 * chunk, so changing it makes the document dirty exactly like a stroke does.
 * Without this an explicit Save right after picking a new brush wrote nothing
 * and the choice was lost on reload. */
static void drawing_mark_editor_dirty_(void);

/* Live-preview bookkeeping: which atlas layers the ACTIVE stroke touched in
 * this raster (so the renderer re-uploads only those), a layout identity so
 * it knows when sub-image updates are valid, and a sequence that advances per
 * preview raster (the document revision must NOT move for a preview - it is
 * undo/save identity, and the stroke is not committed yet). */
#define Q2DR_PREVIEW_DIRTY_MAX 48

/* ONE PAGE SET.
 *
 * Everything a build produces and everything the publisher shows, as ONE
 * value with ONE owner.  The published set belongs to the main thread; a
 * background job owns ITS OWN set and builds into it, so nothing the
 * renderer is showing is ever touched by a worker, and adoption is a
 * main-thread pointer swap gated on exact generation + revision (Codex
 * blocker 4, 2026-08-06). */
typedef struct q2dr_pages_s {
    int32_t  dirty[Q2DR_PREVIEW_DIRTY_MAX];
    int      num_dirty;                /* -1 = full update required */
    uint32_t layout_key;
    uint32_t preview_seq;
    int      points_done;              /* doc.num_points at the last raster */
    uint32_t baked_revision;           /* document revision the pixels match */
    int      baked_strokes;            /* committed strokes already baked */
    int      baked_points;             /* points already baked (incl. live tail) */
    unsigned us_alloc, us_stamp, us_aux, us_compact;
    int      fill_faces;               /* face-fills stamped in the last pass */
    r_avfx_drawing_face_t *faces;
    int      num_faces;
    uint8_t *pixels;
    int      layers;
    uint8_t *cov;
    int      cov_stroke;
    int      cov_touched;              /* -1 = overflowed, clear everything */
    r_avfx_drawing_effect_t *effects;  /* derived, indexed like doc.effects */
    int      num_effects;
    bool     bundle_baked;
    bool     bundle_failed;
    uint32_t *tile_group;              /* per BASE layer: the owning group */
    int32_t  *tile_aux;                /* per BASE layer: first aux layer */
    int32_t  *aux_effect;              /* per AUX PAIR: index into doc.effects */
    int      num_aux;                  /* number of aux PAIRS */
    int      base_layers;              /* layers of the composed base image */
    uint32_t revision;                 /* revision the pages were built from */
    bool     valid;
    const char *reason;                /* truthful capacity/failure reason */
} q2dr_pages_t;

/* The published set (main-thread owned; what the renderer sees) and the
 * BUILD TARGET the raster functions write through.  The target is switched
 * to a job's own set ONLY inside that job's worker callback; every
 * main-thread path that dereferences it first joins the job (the barrier
 * protocol), so the pointer is never read concurrently with that switch.
 * Publication and UI status read the PUBLISHED instance explicitly. */
static q2dr_pages_t  s_pg_pub;
static _Thread_local q2dr_pages_t *s_pg = &s_pg_pub;

#define s_pg_dirty          (s_pg->dirty)
#define s_pg_num_dirty      (s_pg->num_dirty)
#define s_pg_layout_key     (s_pg->layout_key)
#define s_pg_preview_seq    (s_pg->preview_seq)
#define s_pg_points_done    (s_pg->points_done)
#define s_pg_baked_revision (s_pg->baked_revision)
#define s_pg_baked_strokes  (s_pg->baked_strokes)
#define s_pg_baked_points   (s_pg->baked_points)
#define s_pg_us_alloc       (s_pg->us_alloc)
#define s_pg_us_stamp       (s_pg->us_stamp)
#define s_pg_us_aux         (s_pg->us_aux)
#define s_pg_us_compact     (s_pg->us_compact)
#define s_pg_fill_faces     (s_pg->fill_faces)
#define s_pg_faces          (s_pg->faces)
#define s_pg_num_faces      (s_pg->num_faces)
#define s_pg_pixels         (s_pg->pixels)
#define s_pg_layers         (s_pg->layers)
#define s_pg_cov            (s_pg->cov)
#define s_pg_cov_stroke     (s_pg->cov_stroke)
#define s_pg_cov_touched    (s_pg->cov_touched)
#define s_pg_effects        (s_pg->effects)
#define s_pg_num_effects    (s_pg->num_effects)
#define s_pg_bundle_baked   (s_pg->bundle_baked)
#define s_pg_bundle_failed  (s_pg->bundle_failed)
#define s_pg_tile_group     (s_pg->tile_group)
#define s_pg_tile_aux       (s_pg->tile_aux)
#define s_pg_aux_effect     (s_pg->aux_effect)
#define s_pg_num_aux        (s_pg->num_aux)
#define s_pg_base_layers    (s_pg->base_layers)
#define s_pg_revision       (s_pg->revision)
#define s_pg_valid          (s_pg->valid)
#define s_pg_reason         (s_pg->reason)

/* Persistent CPU page cache.  The pages survive between frames and a growing
 * stroke only STAMPS THE NEW SEGMENTS onto them; the whole document is
 * replayed only when the composition really changes (undo, clear, visibility,
 * order, opacity) or when the painted area needs pages that do not exist yet.
 * These three fields say exactly what is already baked into `s_pg_pixels`. */
/* Written by whichever thread runs the pass (a worker builds a job set with
 * the same drawing_raster_full_), read by the main thread - and
 * s_pg_last_full_us is LOAD-BEARING: drawing_raster_background_ picks
 * sync-vs-async by it.  Plain ints here were a C data race the moment the
 * TLS ambient state legalised concurrent passes (Codex B2, 2026-08-06). */
static _Atomic int      s_pg_full_rebuilds;  /* diagnostics: full passes */
static _Atomic int      s_pg_incremental;    /* diagnostics: append passes */
static _Atomic unsigned s_pg_last_full_us;   /* cost of the last full pass */
static _Atomic unsigned s_pg_last_inc_us;    /* cost of the last append */

/* Per-stroke coverage plane, one byte per texel, same layout as the pixels.
 * It holds how much of the CURRENT stroke has reached each texel, which is what
 * lets an overlapping chain of capsules composite as ONE mask at the stroke's
 * opacity instead of stacking SRC_OVER until everything is opaque. */
/* Which pages the CURRENT stroke has written into.  The plane is per stroke,
 * so it has to be cleared between strokes - and clearing the whole plane cost
 * one 8 MB memset per stroke on a big document, which was 2.3 of the 6.7
 * seconds a map load spent rebuilding the PO's q2dm3 drawing.  A stroke
 * touches a handful of pages; those are the only ones that need clearing. */
#define Q2DR_COV_TOUCH_MAX 4096
static _Thread_local int32_t s_pg_cov_touch[Q2DR_COV_TOUCH_MAX];
/* The animated bundle.  It exists ONLY for tiles that actually carry tagged
 * ink; a document with no effect group allocates nothing here and follows the
 * accepted static path byte for byte.
 *
 * Per animated tile the atlas gains two more pages in the SAME array texture:
 * the underlay (everything that is not this tile's animated run) and the
 * animated ink itself.  Ownership is per TILE, so an arrow on one part of a
 * wall and a differently animated arrow on another part both keep their own
 * effect; two groups inside ONE 64-unit tile is the bounded case, and there the
 * later run owns the tile while the earlier one flattens into the underlay. */
/* Was the animated bundle built into the pages that are resident now?  It is
 * part of the derived state, so a change of mind re-rasters exactly once.
 *
 * `failed` is the honest third state: the bundle was WANTED and could not be
 * allocated.  Without it the pages claimed to be up to date, the frame never
 * tried again, and the animation stayed dead until something else moved the
 * revision — which is exactly what the PO hit after drawing and then toggling
 * the preview (2026-08-05). */

/* Page-build memory.
 *
 * The FULL page build runs on the async worker, and the engine's zone
 * allocator is a global intrusive list with no lock: allocating from two
 * threads corrupts it, which is exactly the fatal
 * `Z_LeakTest: (z)->magic == Z_MAGIC` the PO hit (2026-08-05).  Everything the
 * build allocates therefore comes from the C allocator, which is thread-safe,
 * and is freed the same way.  These are large opaque blocks with no engine
 * bookkeeping - nothing else about them wants the zone. */
static void *dr_pg_alloc_(size_t n)
{
    return malloc(n ? n : 1);
}

static void *dr_pg_calloc_(size_t n)
{
    return calloc(1, n ? n : 1);
}

static void dr_pg_free_(void *p)
{
    free(p);
}

static void drawing_pages_free_(void)
{
    if (s_pg_faces)  dr_pg_free_(s_pg_faces);
    if (s_pg_pixels) dr_pg_free_(s_pg_pixels);
    s_pg_faces = NULL;
    s_pg_pixels = NULL;
    s_pg_num_faces = 0;
    s_pg_layers = 0;
    if (s_pg_cov) { dr_pg_free_(s_pg_cov); s_pg_cov = NULL; }
    s_pg_cov_touched = 0;
    if (s_pg_tile_group) { dr_pg_free_(s_pg_tile_group); s_pg_tile_group = NULL; }
    if (s_pg_tile_aux)   { dr_pg_free_(s_pg_tile_aux);   s_pg_tile_aux = NULL; }
    if (s_pg_aux_effect) { dr_pg_free_(s_pg_aux_effect); s_pg_aux_effect = NULL; }
    if (s_pg_effects) { dr_pg_free_(s_pg_effects); s_pg_effects = NULL; }
    s_pg_num_effects = 0;
    s_pg_num_aux = 0;
    s_pg_base_layers = 0;
    s_pg_bundle_baked = false;
    s_pg_bundle_failed = false;
    s_pg_cov_stroke = -1;
    s_pg_valid = false;
}

/* One brush footprint, evaluated in page-local texels.  Shapes differ in the
 * distance metric and in how hardness shapes the falloff — they are not five
 * names for one round dot. */
static float drawing_brush_cov_(int shape, float dx, float dy, float radius,
                                float hardness)
{
    float d;

    if (radius <= 0.0f)
        return 0.0f;

    switch (shape) {
    case Q2DR_SHAPE_SQUARE:
        d = max(fabsf(dx), fabsf(dy)) / radius;
        break;
    case Q2DR_SHAPE_CHISEL: {
        /* A flat marker nib: wide across, thin along its own axis. */
        float ax = dx * 0.9f + dy * 0.44f;
        float ay = -dx * 0.44f + dy * 0.9f;
        d = sqrtf((ax * ax) + (ay * ay) * 9.0f) / radius;
        break;
    }
    case Q2DR_SHAPE_PENCIL_FINE:
        d = sqrtf(dx * dx + dy * dy) / max(radius * 0.45f, 0.35f);
        break;
    default:
        d = sqrtf(dx * dx + dy * dy) / radius;
        break;
    }

    if (d >= 1.0f)
        return 0.0f;

    switch (shape) {
    case Q2DR_SHAPE_PENCIL_HARD:
    case Q2DR_SHAPE_PENCIL_FINE:
    case Q2DR_SHAPE_SQUARE:
        /* Hard tools stay hard: only the outermost texel is feathered, so a
         * pencil line does not read as an airbrush. */
        return Q_clipf(( 1.0f - d) * (radius * 2.0f), 0.0f, 1.0f);
    default: {
        float soft = 1.0f - Q_clipf(hardness, 0.0f, 1.0f);
        float inner = 1.0f - soft * 0.95f;
        if (d <= inner)
            return 1.0f;
        float t = (d - inner) / max(1.0f - inner, 1e-4f);
        return Q_clipf(1.0f - t * t * (3.0f - 2.0f * t), 0.0f, 1.0f);
    }
    }
}

/* Distance from a point to a segment, in page-local texels — a stroke is a
 * chain of capsules, not a string of dots, so speed never leaves gaps. */
static void drawing_seg_closest_(float px, float py, float ax, float ay,
                                 float bx, float by, float *ox, float *oy)
{
    float vx = bx - ax, vy = by - ay;
    float len2 = vx * vx + vy * vy;
    float t = len2 > 1e-6f ? ((px - ax) * vx + (py - ay) * vy) / len2 : 0.0f;
    t = Q_clipf(t, 0.0f, 1.0f);
    *ox = ax + vx * t;
    *oy = ay + vy * t;
}

/* Composite one capsule into a page.  Brush is premultiplied SRC_OVER; eraser
 * is an ordered destructive coverage operation, which is exactly why it lives
 * in the vector history and reproduces deterministically on reload. */
/* Composite one texel of the CURRENT stroke.
 *
 * `cov_new` is the stroke's coverage at this texel (0..1) and `cov` remembers
 * what it already contributed.  The delta below is the exact amount that makes
 * the result identical to compositing the whole stroke once at its opacity:
 *
 *     a1 = cov_old * k,  a2 = cov_new * k,  delta = (a2 - a1) / (1 - a1)
 *
 * Without it a stroke was composited once per overlapping capsule and 20%
 * opacity reached 99% after a handful of samples — the slider did nothing. */
static void drawing_blend_texel_(uint8_t *px, uint8_t *cov,
                                 const q2dr_stroke_t *s,
                                 float cov_new, float k)
{
    float cov_old = *cov / 255.0f;
    if (cov_new <= cov_old + (0.5f / 255.0f))
        return;                          /* this stroke already covered it more */

    float a1 = cov_old * k;
    float a2 = cov_new * k;
    float da = (a2 - a1) / max(1.0f - a1, 1e-4f);
    da = Q_clipf(da, 0.0f, 1.0f);
    *cov = (uint8_t)Q_clipf(cov_new * 255.0f + 0.5f, 0.0f, 255.0f);
    if (da <= 0.0f)
        return;

    float da_ = da;
    float dr = px[0] / 255.0f, dg = px[1] / 255.0f, db = px[2] / 255.0f;
    float dal = px[3] / 255.0f;

    if (s->tool == Q2DR_TOOL_ERASER) {
        float kf = 1.0f - da_;
        dr *= kf; dg *= kf; db *= kf; dal *= kf;
    } else {
        float sr = (s->rgba[0] / 255.0f) * da_;
        float sg = (s->rgba[1] / 255.0f) * da_;
        float sb = (s->rgba[2] / 255.0f) * da_;
        dr = sr + dr * (1.0f - da_);
        dg = sg + dg * (1.0f - da_);
        db = sb + db * (1.0f - da_);
        dal = da_ + dal * (1.0f - da_);
    }
    px[0] = (uint8_t)Q_clipf(dr * 255.0f + 0.5f, 0.0f, 255.0f);
    px[1] = (uint8_t)Q_clipf(dg * 255.0f + 0.5f, 0.0f, 255.0f);
    px[2] = (uint8_t)Q_clipf(db * 255.0f + 0.5f, 0.0f, 255.0f);
    px[3] = (uint8_t)Q_clipf(dal * 255.0f + 0.5f, 0.0f, 255.0f);
}

/* Defined with the raster passes below; the stamping code above needs to know
 * which plane the CURRENT pass writes for a tile. */
static int drawing_pass_layer_(int layer, const q2dr_stroke_t *s);

/* Remember that this page's coverage was written by the current stroke. */
static void drawing_cov_touch_(int layer)
{
    if (s_pg_cov_touched < 0)
        return;
    for (int i = 0; i < s_pg_cov_touched; i++)
        if (s_pg_cov_touch[i] == layer)
            return;
    if (s_pg_cov_touched >= Q2DR_COV_TOUCH_MAX) {
        s_pg_cov_touched = -1;           /* too many: fall back to a full clear */
        return;
    }
    s_pg_cov_touch[s_pg_cov_touched++] = layer;
}

/* Hand the coverage plane to a new stroke. */
static void drawing_cov_reset_(int stroke, int layers)
{
    const size_t page = (size_t)Q2DR_PAGE_DIM * Q2DR_PAGE_DIM;

    if (!s_pg_cov) {
        s_pg_cov_stroke = stroke;
        return;
    }
    if (s_pg_cov_touched < 0 || s_pg_cov_stroke < 0) {
        memset(s_pg_cov, 0, (size_t)layers * page);
    } else {
        for (int i = 0; i < s_pg_cov_touched; i++)
            memset(s_pg_cov + (size_t)s_pg_cov_touch[i] * page, 0, page);
    }
    s_pg_cov_touched = 0;
    s_pg_cov_stroke = stroke;
}

static void drawing_stamp_page_(uint8_t *page, uint8_t *cov_page,
                                const q2dr_stroke_t *s,
                                float ax, float ay, float bx, float by,
                                float radius, float layer_alpha)
{
    float lo_x = min(ax, bx) - radius - 1.0f;
    float hi_x = max(ax, bx) + radius + 1.0f;
    float lo_y = min(ay, by) - radius - 1.0f;
    float hi_y = max(ay, by) + radius + 1.0f;

    int x0 = (int)floorf(lo_x), x1 = (int)ceilf(hi_x);
    int y0 = (int)floorf(lo_y), y1 = (int)ceilf(hi_y);
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > Q2DR_PAGE_DIM - 1) x1 = Q2DR_PAGE_DIM - 1;
    if (y1 > Q2DR_PAGE_DIM - 1) y1 = Q2DR_PAGE_DIM - 1;

    for (int y = y0; y <= y1; y++) {
        for (int x = x0; x <= x1; x++) {
            float cx = (float)x + 0.5f, cy = (float)y + 0.5f;
            float qx, qy;
            drawing_seg_closest_(cx, cy, ax, ay, bx, by, &qx, &qy);
            float cov = drawing_brush_cov_(s->shape, cx - qx, cy - qy,
                                           radius, s->hardness);
            if (cov <= 0.0f)
                continue;

            size_t at = (size_t)y * Q2DR_PAGE_DIM + x;
            float k = s->opacity * layer_alpha
                    * (s->tool == Q2DR_TOOL_ERASER ? 1.0f : s->rgba[3] / 255.0f);
            drawing_blend_texel_(page + at * 4, cov_page + at, s, cov, k);
        }
    }
}

/* Stamp ONE segment of one stroke into the pages it touches.  Shared by the
 * full pass and the incremental append, so both produce identical pixels by
 * construction rather than by two similar loops staying in step.
 * Returns false when the segment needs a page that does not exist yet — the
 * caller must then do a full rebuild with grown bounds. */
/* Topology face index for a BSP face index.  The document stores BSP ids
 * because that is what the renderer's metadata is keyed by; the topology owns
 * the polygon.  Linear once per fill, not per texel. */
static int drawing_topo_face_of_bsp_(const q2px_surface_topology_t *topo, int bsp_face)
{
    if (!topo)
        return -1;
    for (int i = 0; i < topo->num_faces; i++)
        if (topo->faces[i].bsp_face_index == bsp_face)
            return i;
    return -1;
}

static bool drawing_stamp_segment_(const q2dr_stroke_t *s,
                                   const q2dr_point_t *a, const q2dr_point_t *b,
                                   float radius, float layer_alpha,
                                   bool mark_dirty)
{
    const int nfaces = s_pg_num_faces;

    if (a->bsp_face < 0 || a->bsp_face >= nfaces)
        return true;                     /* nothing to draw, not a failure */
    /* A segment only exists inside one face; a crossing is split into
     * face-local fragments by construction, because each anchor names its own
     * face. */
    if (b->bsp_face != a->bsp_face)
        b = a;

    const r_avfx_drawing_face_t *rec = &s_pg_faces[a->bsp_face];
    if (rec->base_layer < 0)
        return !mark_dirty;              /* unpainted face: only the full pass
                                          * may decide it needs pages */

    float pad = s->size_wu + 1.0f;
    int lu = (int)floorf((min(a->u, b->u) - pad) / Q2DR_PAGE_WORLD);
    int hu = (int)floorf((max(a->u, b->u) + pad) / Q2DR_PAGE_WORLD);
    int lv = (int)floorf((min(a->v, b->v) - pad) / Q2DR_PAGE_WORLD);
    int hv = (int)floorf((max(a->v, b->v) + pad) / Q2DR_PAGE_WORLD);

    for (int tv = lv; tv <= hv; tv++) {
        for (int tu = lu; tu <= hu; tu++) {
            int ix = tu - rec->origin_u;
            int iy = tv - rec->origin_v;
            if (ix < 0 || iy < 0 || ix >= rec->tiles_u || iy >= rec->tiles_v) {
                if (mark_dirty)
                    return false;        /* outside the cached block: rebuild */
                continue;
            }
            int layer = rec->base_layer + iy * rec->tiles_u + ix;
            if (mark_dirty && s_pg_num_dirty >= 0) {
                bool seen = false;
                for (int q = 0; q < s_pg_num_dirty; q++)
                    if (s_pg_dirty[q] == layer) { seen = true; break; }
                if (!seen) {
                    if (s_pg_num_dirty < Q2DR_PREVIEW_DIRTY_MAX)
                        s_pg_dirty[s_pg_num_dirty++] = layer;
                    else
                        s_pg_num_dirty = -1;   /* overflow: full GPU update */
                }
            }
            int dst = drawing_pass_layer_(layer, s);
            if (dst < 0)
                continue;
            drawing_cov_touch_(dst);
            uint8_t *page = s_pg_pixels + (size_t)dst * Q2DR_PAGE_BYTES;
            uint8_t *cvp  = s_pg_cov
                          + (size_t)dst * Q2DR_PAGE_DIM * Q2DR_PAGE_DIM;
            float sc = (float)Q2DR_PAGE_DIM / Q2DR_PAGE_WORLD;
            float ox = (float)tu * Q2DR_PAGE_WORLD;
            float oy = (float)tv * Q2DR_PAGE_WORLD;
            drawing_stamp_page_(page, cvp, s,
                                (a->u - ox) * sc, (a->v - oy) * sc,
                                (b->u - ox) * sc, (b->v - oy) * sc,
                                radius, layer_alpha);
        }
    }
    return true;
}

/* Pour: cover the WHOLE face the anchor sits on, bounded by its own perimeter —
 * i.e. up to the neighbouring BSP faces — with the stroke's colour and opacity.
 * Hardness feathers the polygon edge: 1.0 is a clean cut at the boundary, lower
 * values fade inwards over a band proportional to the brush size.
 *
 * The polygon, its projection axis and its winding stay owned by the topology;
 * this walks texels and asks. */
/* Which faces a pour covers.
 *
 * HARDNESS decides how crude the pour is, which is what the PO asked for:
 *   1.0  exactly the face you poured on, cut hard at its perimeter;
 *   <1.0 the whole connected COPLANAR group — one click covers a whole floor
 *        with no seam where two faces meet — and the feather applies only to
 *        the outside of that group, widening as hardness falls.
 *
 * The group is dynamically sized from the topology's exact count.  A fixed
 * prefix is not safe: on a group larger than that prefix the clicked face may
 * not even be present, making the pour paint a different part of the map. */
typedef struct {
    int     *faces;
    uint8_t *in_set;             /* indexed by topology face */
    int      count;
} q2dr_fill_set_t;

static void drawing_fill_set_free_(q2dr_fill_set_t *set)
{
    if (!set)
        return;
    if (set->faces)  dr_pg_free_(set->faces);
    if (set->in_set) dr_pg_free_(set->in_set);
    memset(set, 0, sizeof(*set));
}

static bool drawing_fill_set_(const q2px_surface_topology_t *topo, int tf,
                              float hardness, q2dr_fill_set_t *set)
{
    int count, copied;
    bool clicked = false;

    if (!set)
        return false;
    memset(set, 0, sizeof(*set));
    if (!topo || tf < 0 || tf >= topo->num_faces || topo->num_faces <= 0)
        return false;

    count = hardness < 0.999f
          ? Q2PX_SurfaceTopology_GroupFaceCount(topo, tf) : 1;
    if (count <= 0 || count > topo->num_faces)
        return false;

    set->faces = dr_pg_alloc_(sizeof(*set->faces) * (size_t)count);
    set->in_set = dr_pg_calloc_((size_t)topo->num_faces);
    if (!set->faces || !set->in_set) {
        drawing_fill_set_free_(set);
        return false;
    }

    if (hardness < 0.999f)
        copied = Q2PX_SurfaceTopology_GroupFaces(topo, tf, set->faces, count);
    else {
        set->faces[0] = tf;
        copied = 1;
    }
    if (copied != count) {
        drawing_fill_set_free_(set);
        return false;
    }

    for (int i = 0; i < count; i++) {
        int fi = set->faces[i];
        if (fi < 0 || fi >= topo->num_faces || set->in_set[fi]) {
            drawing_fill_set_free_(set);
            return false;        /* invalid or duplicate topology membership */
        }
        set->in_set[fi] = 1;
        if (fi == tf)
            clicked = true;
    }
    if (!clicked) {
        drawing_fill_set_free_(set);
        return false;
    }
    set->count = count;
    return true;
}

/* Sorted crossings of one horizontal line with a projected polygon.  The
 * polygon comes from the topology; this is only the arithmetic. */
#define Q2DR_FILL_MAX_VERTS 64
static int dr_poly_spans_(const float *uv, int n, float v, float *xs, int max_xs)
{
    int cnt = 0;

    for (int i = 0, j = n - 1; i < n; j = i++) {
        float vi = uv[i * 2 + 1], vj = uv[j * 2 + 1];
        if ((vi > v) == (vj > v))
            continue;
        if (cnt >= max_xs)
            break;
        xs[cnt++] = uv[i * 2] + (v - vi) / (vj - vi) * (uv[j * 2] - uv[i * 2]);
    }
    for (int i = 1; i < cnt; i++) {
        float t = xs[i];
        int k = i - 1;
        while (k >= 0 && xs[k] > t) { xs[k + 1] = xs[k]; k--; }
        xs[k + 1] = t;
    }
    return cnt;
}

static void drawing_fill_one_face_(const q2dr_stroke_t *s, const q2px_surface_topology_t *topo,
                                   int tf, const uint8_t *in_set, float feather,
                                   float k)
{
    int bsp = topo->faces[tf].bsp_face_index;
    if (bsp < 0 || bsp >= s_pg_num_faces)
        return;
    const r_avfx_drawing_face_t *rec = &s_pg_faces[bsp];
    if (rec->base_layer < 0)
        return;

    vec3_t o, T, B;
    Q2PX_SurfaceTopology_FaceBasis(topo, tf, o, T, B);
    const float texel = Q2DR_PAGE_WORLD / (float)Q2DR_PAGE_DIM;
    /* Asked ONCE per face, not per texel. */
    const bool interior = Q2PX_SurfaceTopology_FaceInteriorToSet(topo, tf, in_set);
    /* And the polygon ONCE per face, not once per row: projecting every
     * perimeter vertex again for every texel row was 2.3 of the 2.4 seconds a
     * q2dm3 load spent rebuilding pages (measured, 2026-08-05). */
    float poly[Q2DR_FILL_MAX_VERTS * 2];
    int poly_n = Q2PX_SurfaceTopology_FacePolygonUV(topo, tf, poly,
                                                    Q2DR_FILL_MAX_VERTS);
    if (poly_n < 3)
        return;

    for (int iy = 0; iy < rec->tiles_v; iy++) {
        for (int ix = 0; ix < rec->tiles_u; ix++) {
            int layer = rec->base_layer + iy * rec->tiles_u + ix;
            int dst = drawing_pass_layer_(layer, s);
            if (dst < 0)
                continue;
            drawing_cov_touch_(dst);
            uint8_t *page = s_pg_pixels + (size_t)dst * Q2DR_PAGE_BYTES;
            uint8_t *cvp  = s_pg_cov + (size_t)dst * Q2DR_PAGE_DIM * Q2DR_PAGE_DIM;
            float ou = (float)(rec->origin_u + ix) * Q2DR_PAGE_WORLD;
            float ov = (float)(rec->origin_v + iy) * Q2DR_PAGE_WORLD;

            for (int y = 0; y < Q2DR_PAGE_DIM; y++) {
                float v = ov + ((float)y + 0.5f) * texel;
                float xs[Q2DR_FILL_MAX_VERTS];
                int nx = dr_poly_spans_(poly, poly_n, v, xs, q_countof(xs));
                /* ONE question per row instead of one per texel.  Asking the
                 * topology "is this point inside?" 4096 times per page cost
                 * seconds on a document with a few large pours. */
                for (int c = 0; c + 1 < nx; c += 2) {
                    float fx0 = (xs[c] - ou) / texel - 0.5f;
                    float fx1 = (xs[c + 1] - ou) / texel - 0.5f;
                    int x0 = (int)ceilf(fx0), x1 = (int)floorf(fx1);
                    if (x0 < 0) x0 = 0;
                    if (x1 > Q2DR_PAGE_DIM - 1) x1 = Q2DR_PAGE_DIM - 1;
                    for (int x = x0; x <= x1; x++) {
                        float cov = 1.0f;
                        if (feather > 0.01f && !interior) {
                            /* Only a face that actually touches the group's
                             * outer boundary can be feathered, so an interior
                             * face of a big floor skips this entirely. */
                            vec3_t wp;
                            float u = ou + ((float)x + 0.5f) * texel;
                            VectorCopy(o, wp);
                            VectorMA(wp, u, T, wp);
                            VectorMA(wp, v, B, wp);
                            float d = Q2PX_SurfaceTopology_FaceOuterEdgeDistance(
                                          topo, tf, wp, in_set);
                            cov = Q_clipf(d / feather, 0.0f, 1.0f);
                            cov = cov * cov * (3.0f - 2.0f * cov);
                            if (cov <= 0.0f)
                                continue;
                        }
                        size_t a = (size_t)y * Q2DR_PAGE_DIM + x;
                        drawing_blend_texel_(page + a * 4, cvp + a, s, cov, k);
                    }
                }
            }
        }
    }
}

static void drawing_fill_face_(const q2dr_stroke_t *s, const q2dr_point_t *at,
                               float layer_alpha)
{
    const q2px_surface_topology_t *topo = Q2PX_SurfaceTopology_Get();
    if (!topo || !s_pg_faces || !s_pg_pixels || !s_pg_cov)
        return;
    if (at->bsp_face < 0 || at->bsp_face >= s_pg_num_faces)
        return;
    int tf = drawing_topo_face_of_bsp_(topo, at->bsp_face);
    if (tf < 0)
        return;

    q2dr_fill_set_t set;
    if (!drawing_fill_set_(topo, tf, s->hardness, &set))
        return;

    /* Feather band in world units: none at hardness 1, up to the brush size at
     * hardness 0, so the same slider means the same thing as for the brush. */
    float feather = (1.0f - Q_clipf(s->hardness, 0.0f, 1.0f)) * s->size_wu;
    float k = s->opacity * layer_alpha
            * (s->tool == Q2DR_TOOL_ERASER ? 1.0f : s->rgba[3] / 255.0f);

    for (int i = 0; i < set.count; i++) {
        s_pg_fill_faces++;
        drawing_fill_one_face_(s, topo, set.faces[i], set.in_set, feather, k);
    }

    drawing_fill_set_free_(&set);
}

/* Rebuild the complete derived generation from the vector document.
 * Deterministic: the same document always produces the same bytes, which is
 * what makes a save/reload raster hash a real test. */
/* The stamping pass, in document order.  It is a function rather than a loop
 * inside the full raster because the animated bundle runs it AGAIN over the
 * same geometry with a different stroke filter — same order, same brush, same
 * compositor, so an animated document cannot drift away from the static one.
 *
 * `s_pg_pass` is the filter.  Q2DR_PASS_ALL is the accepted path and behaves
 * exactly as before: no stroke is skipped and no branch is taken. */
enum {
    Q2DR_PASS_ALL = 0,     /* every stroke: the composed base page */
    Q2DR_PASS_STATIC,      /* only untagged strokes: the underlay */
    Q2DR_PASS_ANIMATED,    /* only the strokes of one effect group */
};
static _Thread_local int      s_pg_pass;
static _Thread_local uint32_t s_pg_pass_group;

static bool drawing_pass_wants_(const q2dr_stroke_t *s)
{
    /* A cheap reject only.  Which PLANE a stroke reaches is decided per tile
     * by drawing_pass_layer_(), because ownership is a property of the tile,
     * not of the document. */
    if (s_pg_pass == Q2DR_PASS_ANIMATED)
        return s->effect_group != 0 || s->tool == Q2DR_TOOL_ERASER;
    return true;
}

/* Where this pass writes for a base tile, or -1 when it writes nothing.
 *
 * The eraser belongs to BOTH planes: it removes accumulated coverage, and
 * leaving it out of either one would resurrect erased paint the moment an
 * animated document was built. */
static int drawing_pass_layer_(int layer, const q2dr_stroke_t *s)
{
    if (s_pg_pass == Q2DR_PASS_ALL)
        return layer;
    if (layer < 0 || layer >= s_pg_base_layers
        || !s_pg_tile_group || !s_pg_tile_aux)
        return -1;
    int aux = s_pg_tile_aux[layer];
    if (aux < 0)
        return -1;                      /* this tile carries no animated ink */
    uint32_t owner = s_pg_tile_group[layer];
    /* EVERY tagged stroke of this tile goes to the animated plane, whichever
     * group it belongs to; the OWNER only decides the parameters.
     *
     * Splitting them by group tore the picture apart: a flag drawn as an
     * outline, two dividing lines and three contour fills ends up as several
     * groups, and the parts that stayed in the static underlay did not follow
     * the ones that deformed - so slits opened along the seams (PO,
     * 2026-08-05).  Content that shares a surface must move together; the
     * bound we accept instead is that two differently tuned groups on ONE
     * face animate with the owner's parameters. */
    bool mine = (owner != 0 && s->effect_group != 0);
    bool eraser = (s->tool == Q2DR_TOOL_ERASER);
    if (s_pg_pass == Q2DR_PASS_ANIMATED)
        return (mine || eraser) ? aux : -1;
    return (!mine || eraser) ? aux + 1 : -1;
}

/* ================================================================== */
/* Contour Fill                                                       */
/* ================================================================== */
/*
 * The second fill tool.  The existing Fill covers a whole eligible surface;
 * this one covers only the bounded interior of a contour the player DREW, and
 * it must refuse an open shape rather than guess a closure and flood a wall.
 *
 * Everything below happens in ONE canonical analysis grid whose cell is a
 * fixed world size.  That is deliberate: an analysis done in the presentation
 * atlas would make the saved geometry depend on quality, backend and mip
 * level, so the same drawing would fill differently on two machines.
 *
 * The result is VECTOR: loops in face-local coordinates, stored in the
 * document.  The pages are derived from them, never the other way round.
 */
#define Q2DR_CONTOUR_DIM     1024    /* cells per axis, hard bound */
/* How far a face may sit from the seed plane and still be painted by a
 * contour.  A floor made of many faces, a step and a gentle curve are all
 * inside this slab; the ceiling above it is not. */
/* How far off the seed plane ink may still belong to the same picture.
 * A wall is not flat: q2dm1's has ledges and trim, and the PO's circle put
 * 155 of its 771 anchors 24.1 to 42.8 units proud of the plane he clicked
 * on.  At 24 those anchors were dropped, the outline came apart where it
 * crossed each ledge, and the fill answered "not closed" at every
 * tolerance (measured, 2026-08-06).  A face still has to FACE the same way
 * (Q2DR_CONTOUR_COS) and overlap the shape in projection, so this is the
 * depth of a step, not a licence to reach through a wall. */
#define Q2DR_CONTOUR_SLAB_WU 64.0f
#define Q2DR_CONTOUR_COS     0.5f    /* 60 degrees off the seed normal */
#define Q2DR_CONTOUR_MAX_PTS 4096    /* raw boundary vertices before simplify */

enum {
    DR_CELL_FREE = 0,        /* empty, floodable */
    DR_CELL_INK  = 1,        /* drawn boundary of the selected layer */
    DR_CELL_OUT  = 2,        /* outside the eligible topology: a real wall */
    DR_CELL_IN   = 3,        /* the flooded interior */
};

/* The seed plane.  EVERY coordinate in the solver lives here: an anchor is
 * turned into world space through ITS OWN face basis and then projected onto
 * this one frame, so a contour drawn across a dozen BSP faces is one shape
 * rather than a dozen unrelated fragments in a dozen unrelated frames. */
typedef struct {
    vec3_t o, T, B, n;
} q2dr_frame_t;

static void drawing_frame_of_face_(const q2px_surface_topology_t *topo, int tf,
                                   q2dr_frame_t *fr)
{
    Q2PX_SurfaceTopology_FaceBasis(topo, tf, fr->o, fr->T, fr->B);
    CrossProduct(fr->T, fr->B, fr->n);
    VectorNormalize(fr->n);
}

static void drawing_frame_world_(const q2dr_frame_t *fr, float u, float v,
                                 vec3_t out)
{
    VectorCopy(fr->o, out);
    VectorMA(out, u, fr->T, out);
    VectorMA(out, v, fr->B, out);
}

static void drawing_frame_project_(const q2dr_frame_t *fr, const vec3_t wp,
                                   float *u, float *v)
{
    vec3_t rel;
    VectorSubtract(wp, fr->o, rel);
    *u = DotProduct(rel, fr->T);
    *v = DotProduct(rel, fr->B);
}

/* An anchor's world position, through the basis of the face IT belongs to. */
/* THE SOLVER'S INPUT, COPIED.
 *
 * The analysis is 40-80 ms on a real drawing and the player is holding the
 * mouse: it belongs on the worker.  A worker may not read the live document -
 * the editor keeps changing it - so everything the solve needs is snapshotted
 * first, and from there the solve is a pure function of this struct plus the
 * topology (which is immutable for the life of the map). */
typedef struct {
    float   u, v;
    int32_t bsp_face;
} q2dr_cin_point_t;

typedef struct {
    int32_t first, count;
    float   size_wu;
    bool    eraser;
} q2dr_cin_stroke_t;

typedef struct {
    q2dr_cin_stroke_t *strokes;
    int                num_strokes;
    q2dr_cin_point_t  *points;
    int                num_points;
    int                seed_tf;          /* topology face under the click */
    vec3_t             seed_point;
    float              gap_wu;
    bool               fill_inner;       /* cover the shapes inside this one */
} q2dr_contour_input_t;

static bool drawing_anchor_world_(const q2px_surface_topology_t *topo,
                                  const q2dr_point_t *p, vec3_t out)
{
    int tf = drawing_topo_face_of_bsp_(topo, p->bsp_face);
    q2dr_frame_t fr;

    if (tf < 0)
        return false;
    drawing_frame_of_face_(topo, tf, &fr);
    drawing_frame_world_(&fr, p->u, p->v, out);
    return true;
}

typedef struct {
    uint8_t *cell;           /* DIM * DIM */
    uint8_t *tmp;
    int      dim;
    float    cell_wu;
    float    origin_u, origin_v;   /* face-local coordinate of cell (0,0) */
} q2dr_grid_t;

static void drawing_grid_free_(q2dr_grid_t *g)
{
    if (!g)
        return;
    if (g->cell) dr_pg_free_(g->cell);
    if (g->tmp)  dr_pg_free_(g->tmp);
    memset(g, 0, sizeof(*g));
}

static inline int dr_cell_at_(const q2dr_grid_t *g, int x, int y)
{
    if (x < 0 || y < 0 || x >= g->dim || y >= g->dim)
        return DR_CELL_OUT;
    return g->cell[(size_t)y * g->dim + x];
}

/* Stamp one capsule of a stroke into the grid.  The SAME geometry the raster
 * uses — segment distance against the brush radius — so what the player sees
 * as a closed line is closed here too. */
static void drawing_grid_stroke_(q2dr_grid_t *g, float size_wu,
                                 float pau, float pav, float pbu, float pbv,
                                 uint8_t value)
{
    float r = size_wu * 0.5f;
    float au = (pau - g->origin_u) / g->cell_wu;
    float av = (pav - g->origin_v) / g->cell_wu;
    float bu = (pbu - g->origin_u) / g->cell_wu;
    float bv = (pbv - g->origin_v) / g->cell_wu;
    float rc = r / g->cell_wu;
    int x0 = (int)floorf(min(au, bu) - rc - 1.0f);
    int x1 = (int)ceilf(max(au, bu) + rc + 1.0f);
    int y0 = (int)floorf(min(av, bv) - rc - 1.0f);
    int y1 = (int)ceilf(max(av, bv) + rc + 1.0f);

    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > g->dim - 1) x1 = g->dim - 1;
    if (y1 > g->dim - 1) y1 = g->dim - 1;

    for (int y = y0; y <= y1; y++) {
        for (int x = x0; x <= x1; x++) {
            float qx, qy;
            drawing_seg_closest_((float)x + 0.5f, (float)y + 0.5f,
                                 au, av, bu, bv, &qx, &qy);
            float dx = (float)x + 0.5f - qx, dy = (float)y + 0.5f - qy;
            if (dx * dx + dy * dy > rc * rc)
                continue;
            g->cell[(size_t)y * g->dim + x] = value;
        }
    }
}

/* Dilate/erode by one cell, 8-connected.  Closing = dilate then erode, which
 * bridges a gap up to twice the radius WITHOUT painting the bridge: the bridge
 * is a solver boundary only and never reaches the document.
 *
 * OUTSIDE THE WINDOW COUNTS AS INK WHILE ERODING.  A closing may only ever ADD
 * ink; treating the missing neighbours beyond the border as empty made the
 * erosion eat the drawing itself from the edge of the window inwards, one cell
 * per pass.  At the maximum tolerance that is twelve cells - more than the
 * margin the window keeps - so a perfectly closed rectangle lost its outline
 * and the fill answered "this contour is not closed" (PO, 2026-08-05:
 * measured on his own document, FILLED at tolerance 0/3/6 and refused at 12). */
static void drawing_grid_morph_(q2dr_grid_t *g, bool dilate)
{
    memcpy(g->tmp, g->cell, (size_t)g->dim * g->dim);
    for (int y = 0; y < g->dim; y++) {
        for (int x = 0; x < g->dim; x++) {
            uint8_t here = g->tmp[(size_t)y * g->dim + x];
            if (here == DR_CELL_OUT)
                continue;
            bool ink = (here == DR_CELL_INK);
            bool any = false, all = true;
            for (int dy = -1; dy <= 1; dy++) {
                for (int dx = -1; dx <= 1; dx++) {
                    int nx = x + dx, ny = y + dy;
                    int v = (nx < 0 || ny < 0 || nx >= g->dim || ny >= g->dim)
                          ? (dilate ? DR_CELL_OUT : DR_CELL_INK)
                          : g->tmp[(size_t)ny * g->dim + nx];
                    if (v == DR_CELL_INK) any = true;
                    else                   all = false;
                }
            }
            g->cell[(size_t)y * g->dim + x] =
                dilate ? (any ? DR_CELL_INK : here)
                       : (ink && all ? DR_CELL_INK
                                     : (ink ? DR_CELL_FREE : here));
        }
    }
}

/* Flood the empty component containing the seed.  Returns false when the
 * component escapes: it reached the analysis window or a real wall, which is
 * exactly the "clearly open shape" the reference forbids filling. */
static bool drawing_grid_flood_(q2dr_grid_t *g, int sx, int sy, int *out_count,
                                bool *out_on_ink)
{
    int *stack = dr_pg_alloc_(sizeof(int) * (size_t)g->dim * g->dim);
    int top = 0, count = 0;
    bool closed = true;

    if (out_on_ink)
        *out_on_ink = false;
    if (!stack)
        return false;
    if (dr_cell_at_(g, sx, sy) != DR_CELL_FREE) {
        /* The click landed ON the line.  Saying "not closed" here sent the
         * player looking for a hole in a shape that has none. */
        if (out_on_ink)
            *out_on_ink = true;
        dr_pg_free_(stack);
        return false;
    }
    stack[top++] = sy * g->dim + sx;
    g->cell[(size_t)sy * g->dim + sx] = DR_CELL_IN;

    while (top > 0) {
        int idx = stack[--top];
        int x = idx % g->dim, y = idx / g->dim;
        count++;
        static const int dxs[4] = { 1, -1, 0, 0 };
        static const int dys[4] = { 0, 0, 1, -1 };
        for (int k = 0; k < 4; k++) {
            int nx = x + dxs[k], ny = y + dys[k];
            if (nx < 0 || ny < 0 || nx >= g->dim || ny >= g->dim) {
                closed = false;              /* ran out of the window */
                continue;
            }
            uint8_t *c = &g->cell[(size_t)ny * g->dim + nx];
            if (*c == DR_CELL_OUT) {
                closed = false;              /* reached a real BSP boundary */
                continue;
            }
            if (*c != DR_CELL_FREE)
                continue;
            *c = DR_CELL_IN;
            stack[top++] = ny * g->dim + nx;
        }
    }
    dr_pg_free_(stack);
    if (out_count)
        *out_count = count;
    return closed;
}


/* Trace the boundary of the flooded component as closed loops.
 *
 * The boundary runs along CELL EDGES, not through cell centres: every side of
 * a filled cell whose neighbour is empty is one unit segment, directed so the
 * interior is always on its left.  Following those segments head to tail gives
 * exact closed rectilinear loops — an outer loop for the shape and one loop
 * per hole — and the sign of a loop's area says which it is.
 *
 * The first version walked cell CENTRES with a left-hand rule and called every
 * loop after the first a hole.  On a real hand-drawn shape that produced
 * spurious loops which the even-odd test then subtracted, and the PO saw
 * unfilled notches and a thin line inside his filled figure (2026-08-05).
 */
static bool dr_in_(const q2dr_grid_t *g, int x, int y)
{
    return dr_cell_at_(g, x, y) == DR_CELL_IN;
}

/* Collinear-point removal: the only simplification that cannot change the
 * shape, so validation stays trivial. */
static int dr_simplify_(q2dr_uv_t *pts, int n)
{
    int w = 0;
    for (int i = 0; i < n; i++) {
        const q2dr_uv_t *a = &pts[(i + n - 1) % n];
        const q2dr_uv_t *b = &pts[i];
        const q2dr_uv_t *c = &pts[(i + 1) % n];
        float cross = (b->u - a->u) * (c->v - a->v) - (b->v - a->v) * (c->u - a->u);
        if (fabsf(cross) < 1e-4f)
            continue;                        /* b sits on the line a->c */
        pts[w++] = *b;
    }
    return w;
}

/* The four sides of a cell, as directed unit segments with the interior on the
 * left.  Corner (x,y) is the top-left corner of cell (x,y). */
typedef struct {
    int32_t from, to;        /* corner indices into a (dim+1) x (dim+1) lattice */
    uint8_t used;
} dr_edge_t;

typedef struct {
    dr_edge_t *seg;
    int        num;
    int32_t   *head;         /* per corner: first edge index, -1 = none */
    int32_t   *next;         /* per edge: next edge from the same corner */
    int        stride;       /* dim + 1 */
} dr_edges_t;

static void dr_edges_free_(dr_edges_t *e)
{
    if (!e)
        return;
    if (e->seg) dr_pg_free_(e->seg);
    if (e->head)  dr_pg_free_(e->head);
    if (e->next)  dr_pg_free_(e->next);
    memset(e, 0, sizeof(*e));
}

static void dr_edge_add_(dr_edges_t *e, int fx, int fy, int tx, int ty)
{
    int i = e->num++;
    int c = fy * e->stride + fx;

    e->seg[i].from = c;
    e->seg[i].to   = ty * e->stride + tx;
    e->seg[i].used = 0;
    e->next[i] = e->head[c];
    e->head[c] = i;
}

static bool dr_edges_build_(const q2dr_grid_t *g, dr_edges_t *e)
{
    size_t corners = (size_t)(g->dim + 1) * (g->dim + 1);
    size_t cap = 0;

    memset(e, 0, sizeof(*e));
    e->stride = g->dim + 1;
    for (int y = 0; y < g->dim; y++)
        for (int x = 0; x < g->dim; x++) {
            if (!dr_in_(g, x, y))
                continue;
            if (!dr_in_(g, x, y - 1)) cap++;
            if (!dr_in_(g, x + 1, y)) cap++;
            if (!dr_in_(g, x, y + 1)) cap++;
            if (!dr_in_(g, x - 1, y)) cap++;
        }
    if (!cap)
        return false;
    e->seg = dr_pg_alloc_(sizeof(*e->seg) * cap);
    e->next  = dr_pg_alloc_(sizeof(*e->next) * cap);
    e->head  = dr_pg_alloc_(sizeof(*e->head) * corners);
    if (!e->seg || !e->next || !e->head) {
        dr_edges_free_(e);
        return false;
    }
    for (size_t i = 0; i < corners; i++)
        e->head[i] = -1;

    for (int y = 0; y < g->dim; y++) {
        for (int x = 0; x < g->dim; x++) {
            if (!dr_in_(g, x, y))
                continue;
            /* interior on the left of the direction of travel */
            if (!dr_in_(g, x, y - 1)) dr_edge_add_(e, x,     y,     x + 1, y);
            if (!dr_in_(g, x + 1, y)) dr_edge_add_(e, x + 1, y,     x + 1, y + 1);
            if (!dr_in_(g, x, y + 1)) dr_edge_add_(e, x + 1, y + 1, x,     y + 1);
            if (!dr_in_(g, x - 1, y)) dr_edge_add_(e, x,     y + 1, x,     y);
        }
    }
    return true;
}

/* Follow one closed loop from an unused edge.  At a pinch point two loops meet
 * at one corner; taking the first unused edge is deterministic and closes both
 * of them, which is all the contract needs. */
static int dr_edges_loop_(dr_edges_t *e, int start, int32_t *out, int max_out)
{
    int n = 0;
    int cur = start;

    for (;;) {
        if (n >= max_out)
            return -1;
        e->seg[cur].used = 1;
        out[n++] = e->seg[cur].from;
        int32_t c = e->seg[cur].to;
        if (c == e->seg[start].from)
            break;                        /* closed */
        int nxt = -1;
        for (int i = e->head[c]; i >= 0; i = e->next[i])
            if (!e->seg[i].used) { nxt = i; break; }
        if (nxt < 0)
            return -1;                    /* not closed: refuse rather than guess */
        cur = nxt;
    }
    return n;
}

/* Everything the solver produced, before it is allowed near the document. */
typedef struct {
    q2dr_frame_t frame;      /* the seed plane every loop point lives in */
    q2dr_uv_t *pts;
    int        num_pts;
    q2dr_loop_t loops[Q2DR_MAX_REGION_LOOPS];
    int        num_loops;
    int        cells;
    const char *error_en;
    const char *error_ru;
} q2dr_contour_t;

static void drawing_contour_free_(q2dr_contour_t *c)
{
    if (c && c->pts)
        dr_pg_free_(c->pts);
    if (c)
        memset(c, 0, sizeof(*c));
}

/* Resolve the contour around one clicked point.  Pure analysis: it reads the
 * document and produces geometry, and touches no document state at all, which
 * is what lets the caller reject the whole thing atomically. */

static void drawing_contour_input_free_(q2dr_contour_input_t *in)
{
    if (!in)
        return;
    if (in->strokes) dr_pg_free_(in->strokes);
    if (in->points)  dr_pg_free_(in->points);
    memset(in, 0, sizeof(*in));
}

/* Main thread only: copy the layer's ink out of the live document. */
static bool drawing_contour_input_build_(const q2px_topo_rayhit_t *hit,
                                         uint32_t layer_id, float gap_wu,
                                         q2dr_contour_input_t *in)
{
    memset(in, 0, sizeof(*in));
    in->seed_tf = hit->topo_face;
    VectorCopy(hit->point, in->seed_point);
    in->gap_wu = gap_wu;
    in->fill_inner = s_dr.fx_fill_inner;

    /* THE BOUNDARY IS THE PICTURE, NOT THE SELECTED LAYER.  The player draws
     * an outline on one layer and pours on another so the outline's layer can
     * later be hidden or deleted while the fill stays: the committed region's
     * loops are frozen at commit, so nothing rebinds them.  Filtering the
     * boundary to the SELECTED layer answered "на этом слое нет контура" to a
     * click inside a perfectly closed figure (PO, 2026-08-06).  A hidden
     * layer is not part of the picture, so its ink is no wall. */
    (void)layer_id;
    int ns = 0, np = 0;
    for (int si = 0; si < s_dr.doc.num_strokes; si++) {
        const q2dr_stroke_t *st = &s_dr.doc.strokes[si];
        int sli = drawing_layer_index_by_id_(st->layer_id);
        if (sli < 0 || !s_dr.doc.layers[sli].visible)
            continue;
        ns++;
        np += st->num_points;
    }
    if (ns <= 0 || np <= 0)
        return true;                     /* an empty layer solves to "nothing" */
    in->strokes = dr_pg_alloc_(sizeof(*in->strokes) * (size_t)ns);
    in->points  = dr_pg_alloc_(sizeof(*in->points) * (size_t)np);
    if (!in->strokes || !in->points) {
        drawing_contour_input_free_(in);
        return false;
    }
    for (int si = 0; si < s_dr.doc.num_strokes; si++) {
        const q2dr_stroke_t *st = &s_dr.doc.strokes[si];
        int sli = drawing_layer_index_by_id_(st->layer_id);
        if (sli < 0 || !s_dr.doc.layers[sli].visible)
            continue;
        q2dr_cin_stroke_t *d = &in->strokes[in->num_strokes++];
        d->first   = in->num_points;
        d->count   = st->num_points;
        d->size_wu = st->size_wu;
        d->eraser  = (st->tool == Q2DR_TOOL_ERASER);
        for (int pi = 0; pi < st->num_points; pi++) {
            const q2dr_point_t *a = &s_dr.doc.points[st->first_point + pi];
            q2dr_cin_point_t *q = &in->points[in->num_points++];
            q->u = a->u;
            q->v = a->v;
            q->bsp_face = a->bsp_face;
        }
    }
    return true;
}

/* COOPERATIVE CANCELLATION.  A worker that reads the topology may not outlive
 * it, and a lifecycle barrier therefore may not "disown" a running job and
 * walk on to destroy what the job is reading (Codex blocker 3, 2026-08-06).
 * The barrier's only bounded exit is to ask the worker to STOP - this flag,
 * polled at every coarse step of the build and the solve - and then join it.
 * NULL when no cancellable job is running. */
static _Thread_local atomic_bool *s_bd_cancel;

/* TEST ONLY: a pause injected at the start of a worker callback, so the
 * harness can hold a job in flight while the main thread edits, changes maps
 * or churns the Zone.  Zero in production; set by the fixtures. */
static int s_bd_test_delay_ms;

static void drawing_test_delay_(int ms)
{

    while (ms > 0) {
        Sys_Sleep(10);
        ms -= 10;
        if (s_bd_cancel
            && atomic_load_explicit(s_bd_cancel, memory_order_acquire))
            return;               /* a cancelled job stops pausing too */
    }
}

/* Main-thread cost of the last contour COMMIT seam (apply + adopt), in
 * microseconds.  The TZ's stall budget is 8 ms; the whole point of the
 * worker-built page set is that this number cannot contain a raster. */
static unsigned s_contour_commit_us;

static bool drawing_build_cancelled_(void)
{
    return s_bd_cancel
        && atomic_load_explicit(s_bd_cancel, memory_order_acquire);
}

/* ==================================================================== */
/* The surface, UNROLLED                                                */
/* ==================================================================== */
/*
 * WHICH FACES A CONTOUR COVERS - AND WHERE THE DRAWING LIES ON THEM.
 *
 * Working in the seed face's PLANE was wrong twice over on a curved wall:
 * projecting the ink into it FOLDS once the wall turns far enough, so one
 * closed outline became several overlapping pieces (the PO's triangle
 * filled by halves), and transferring the resolved shape back out
 * foreshortened or cut it.  The surface itself is the only honest domain.
 *
 * So the surface is DEVELOPED: starting at the clicked face, faces are
 * unfolded across their shared edges onto one 2D plane, like flattening a
 * paper model.  Each face gets a rigid transform (rotation + translation)
 * from its own canonical frame to the development; shared edges keep their
 * exact length, so for a cylinder-like wall the development is exact.  The
 * solver rasterizes ink THROUGH these transforms, and every consumer of
 * the region walks the same development back onto the faces - one isometry
 * in, the inverse isometry out, nothing folded, nothing foreshortened.
 *
 * The walk crosses an edge only while the two faces CONTINUE each other
 * (per-seam dihedral within Q2DR_CONTOUR_COS): a real corner ends the
 * surface.  A wall behind the one being painted shares no edge with it, so
 * it can never join, however close it is.  There is deliberately NO depth
 * bound: a wall that steps back is still behind the shape.
 */
typedef struct {
    uint8_t *in;        /* by topology face: part of the development */
    float   *rc, *rs;   /* per-face rotation...                      */
    float   *tx, *ty;   /* ...and translation: developed = R*(u,v) + t */
    int      count;
} q2dr_unroll_t;

static void drawing_unroll_free_(q2dr_unroll_t *un)
{
    if (!un)
        return;
    if (un->in) dr_pg_free_(un->in);
    if (un->rc) dr_pg_free_(un->rc);
    if (un->rs) dr_pg_free_(un->rs);
    if (un->tx) dr_pg_free_(un->tx);
    if (un->ty) dr_pg_free_(un->ty);
    memset(un, 0, sizeof(*un));
}

/* face-frame (u,v) -> development */
static void drawing_unroll_point_(const q2dr_unroll_t *un, int tf,
                                  float u, float v, float *U, float *V)
{
    *U = un->rc[tf] * u - un->rs[tf] * v + un->tx[tf];
    *V = un->rs[tf] * u + un->rc[tf] * v + un->ty[tf];
}

/* development -> face-frame (u,v): the exact inverse isometry */
static void drawing_unroll_inv_(const q2dr_unroll_t *un, int tf,
                                float U, float V, float *u, float *v)
{
    float du = U - un->tx[tf], dv = V - un->ty[tf];

    *u =  un->rc[tf] * du + un->rs[tf] * dv;
    *v = -un->rs[tf] * du + un->rc[tf] * dv;
}

/* Deterministic: the BFS order depends only on the topology and the seed
 * face, so the click, the raster, the allocation and the tagging all place
 * every face at exactly the same spot of the development - across rebuilds
 * and across sessions. */
#define Q2DR_UNROLL_MAX_FACES 4096

static void drawing_unroll_expand_(const q2px_surface_topology_t *topo,
                                   q2dr_unroll_t *un, int *queue,
                                   int *io_head, int *io_tail);

static bool drawing_unroll_build_(const q2px_surface_topology_t *topo,
                                  int seed_tf, q2dr_unroll_t *un)
{
    memset(un, 0, sizeof(*un));
    if (!topo || topo->num_faces <= 0 || !topo->face_edges
        || seed_tf < 0 || seed_tf >= topo->num_faces)
        return false;
    int n = topo->num_faces;
    un->in = dr_pg_calloc_((size_t)n);
    un->rc = dr_pg_alloc_(sizeof(float) * (size_t)n);
    un->rs = dr_pg_alloc_(sizeof(float) * (size_t)n);
    un->tx = dr_pg_alloc_(sizeof(float) * (size_t)n);
    un->ty = dr_pg_alloc_(sizeof(float) * (size_t)n);
    int *queue = dr_pg_alloc_(sizeof(int) * (size_t)n);
    if (!un->in || !un->rc || !un->rs || !un->tx || !un->ty || !queue) {
        if (queue) dr_pg_free_(queue);
        drawing_unroll_free_(un);
        return false;
    }

    int head = 0, tail = 0;
    un->in[seed_tf] = 1;
    un->rc[seed_tf] = 1.0f; un->rs[seed_tf] = 0.0f;
    un->tx[seed_tf] = 0.0f; un->ty[seed_tf] = 0.0f;
    un->count = 1;
    queue[tail++] = seed_tf;

    drawing_unroll_expand_(topo, un, queue, &head, &tail);

    /* ISLANDS OF THE SAME SURFACE.
     *
     * The bands of a panelled wall are often edge-DISCONNECTED in the
     * topology: the trim between them is a rejected face, so no walk along
     * shared edges can cross - measured on the PO's q2dm1 wall as 1655 of
     * 2840 anchors on unreachable faces, every one of them lying exactly in
     * the plane of a face already developed.  To the eye - and to the
     * drawing - those bands are one wall.
     *
     * So an unplaced face that lies IN the plane of a placed face (same
     * cone, within the slab, and close in world) is placed by that plane
     * correspondence, and its own island then unfolds from it by edges.
     * The anchor is chosen deterministically (smallest plane distance,
     * lowest index), so every consumer develops the identical picture. */
    for (bool changed = true; changed && un->count < Q2DR_UNROLL_MAX_FACES; ) {
        changed = false;
        for (int t2 = 0; t2 < n; t2++) {
            const q2px_topo_face_t *f2 = &topo->faces[t2];
            int best = -1;
            float bestd = 1e9f;
            if (un->in[t2])
                continue;
            for (int pa = 0; pa < n; pa++) {
                const q2px_topo_face_t *fp = &topo->faces[pa];
                float d;
                if (!un->in[pa])
                    continue;
                if (DotProduct(f2->normal, fp->normal) < Q2DR_CONTOUR_COS)
                    continue;
                d = fabsf(DotProduct(f2->center, fp->normal) - fp->dist);
                if (d > Q2DR_CONTOUR_SLAB_WU)
                    continue;
                if (f2->maxs[0] < fp->mins[0] - Q2DR_CONTOUR_SLAB_WU
                    || f2->mins[0] > fp->maxs[0] + Q2DR_CONTOUR_SLAB_WU
                    || f2->maxs[1] < fp->mins[1] - Q2DR_CONTOUR_SLAB_WU
                    || f2->mins[1] > fp->maxs[1] + Q2DR_CONTOUR_SLAB_WU
                    || f2->maxs[2] < fp->mins[2] - Q2DR_CONTOUR_SLAB_WU
                    || f2->mins[2] > fp->maxs[2] + Q2DR_CONTOUR_SLAB_WU)
                    continue;
                if (d < bestd) {
                    bestd = d;
                    best = pa;
                }
            }
            if (best < 0)
                continue;
            {
                q2dr_frame_t f2f, paf;
                vec3_t w1;
                float o_u, o_v, x_u, x_v, q0u, q0v, q1u, q1v;
                drawing_frame_of_face_(topo, t2, &f2f);
                drawing_frame_of_face_(topo, best, &paf);
                drawing_frame_project_(&paf, f2f.o, &o_u, &o_v);
                VectorAdd(f2f.o, f2f.T, w1);
                drawing_frame_project_(&paf, w1, &x_u, &x_v);
                drawing_unroll_point_(un, best, o_u, o_v, &q0u, &q0v);
                drawing_unroll_point_(un, best, x_u, x_v, &q1u, &q1v);
                float dx = q1u - q0u, dy = q1v - q0v;
                float l = sqrtf(dx * dx + dy * dy);
                if (l < 0.5f)
                    continue;
                un->rc[t2] = dx / l;
                un->rs[t2] = dy / l;
                un->tx[t2] = q0u;
                un->ty[t2] = q0v;
                un->in[t2] = 1;
                un->count++;
                queue[tail++] = t2;
                drawing_unroll_expand_(topo, un, queue, &head, &tail);
                changed = true;
            }
        }
    }
    if (false) {
        int t = queue[head++];
        (void)t;
    }
    dr_pg_free_(queue);
    return true;
}

/* Drain the queue: unfold every face reachable across shared edges. */
static void drawing_unroll_expand_(const q2px_surface_topology_t *topo,
                                   q2dr_unroll_t *un, int *queue,
                                   int *io_head, int *io_tail)
{
    int head = *io_head, tail = *io_tail;

    while (head < tail && un->count < Q2DR_UNROLL_MAX_FACES) {
        int t = queue[head++];
        const q2px_topo_face_t *f = &topo->faces[t];
        q2dr_frame_t fa;
        drawing_frame_of_face_(topo, t, &fa);
        for (int e = 0; e < f->num_verts; e++) {
            int slot = topo->face_edges[f->first_vert + e];
            if (slot < 0 || slot >= topo->num_edges)
                continue;
            const q2px_topo_edge_t *ed = &topo->edges[slot];
            int nb = (ed->face_a == t) ? ed->face_b : ed->face_a;
            if (nb < 0 || nb >= topo->num_faces || un->in[nb])
                continue;
            /* the SEAM decides: two faces continue each other, or they
             * meet in a corner and the surface ends here */
            if (DotProduct(topo->faces[nb].normal, f->normal) < Q2DR_CONTOUR_COS)
                continue;
            /* unfold nb about the shared edge: the rigid transform that
             * lays its frame onto the development so the edge coincides
             * with the placed image of itself */
            const float *w0 = topo->verts[f->first_vert + e];
            const float *w1 = topo->verts[f->first_vert
                                          + (e + 1) % f->num_verts];
            float a0u, a0v, a1u, a1v, b0u, b0v, b1u, b1v;
            float q0u, q0v, q1u, q1v;
            q2dr_frame_t fb;
            drawing_frame_project_(&fa, w0, &a0u, &a0v);
            drawing_frame_project_(&fa, w1, &a1u, &a1v);
            drawing_unroll_point_(un, t, a0u, a0v, &q0u, &q0v);
            drawing_unroll_point_(un, t, a1u, a1v, &q1u, &q1v);
            drawing_frame_of_face_(topo, nb, &fb);
            drawing_frame_project_(&fb, w0, &b0u, &b0v);
            drawing_frame_project_(&fb, w1, &b1u, &b1v);
            float eqx = q1u - q0u, eqy = q1v - q0v;
            float ebx = b1u - b0u, eby = b1v - b0v;
            float lq = sqrtf(eqx * eqx + eqy * eqy);
            float lb = sqrtf(ebx * ebx + eby * eby);
            if (lq < 0.001f || lb < 0.001f)
                continue;               /* a degenerate seam places nothing */
            eqx /= lq; eqy /= lq;
            ebx /= lb; eby /= lb;
            /* the PROPER rotation mapping the edge direction of nb's frame
             * onto its placed direction - never a reflection, because both
             * frames are right-handed with their outward normals */
            float rc = ebx * eqx + eby * eqy;
            float rs = ebx * eqy - eby * eqx;
            un->rc[nb] = rc;
            un->rs[nb] = rs;
            un->tx[nb] = q0u - (rc * b0u - rs * b0v);
            un->ty[nb] = q0v - (rs * b0u + rc * b0v);
            un->in[nb] = 1;
            un->count++;
            queue[tail++] = nb;
        }
    }
    *io_head = head;
    *io_tail = tail;
}

/* A face's own box on the development. */
static bool drawing_unroll_face_aabb_(const q2px_surface_topology_t *topo,
                                      const q2dr_unroll_t *un, int tf,
                                      float *lo_u, float *hi_u,
                                      float *lo_v, float *hi_v)
{
    const q2px_topo_face_t *f = &topo->faces[tf];
    q2dr_frame_t fr;

    if (!un->in[tf] || f->num_verts < 3)
        return false;
    drawing_frame_of_face_(topo, tf, &fr);
    for (int i = 0; i < f->num_verts; i++) {
        float u, v, U, V;
        drawing_frame_project_(&fr, topo->verts[f->first_vert + i], &u, &v);
        drawing_unroll_point_(un, tf, u, v, &U, &V);
        if (!i) {
            *lo_u = *hi_u = U;
            *lo_v = *hi_v = V;
        } else {
            if (U < *lo_u) *lo_u = U;
            if (U > *hi_u) *hi_u = U;
            if (V < *lo_v) *lo_v = V;
            if (V > *hi_v) *hi_v = V;
        }
    }
    return true;
}

/* Does this face lie under the given box of the development? */
static bool drawing_unroll_face_overlaps_(const q2px_surface_topology_t *topo,
                                          const q2dr_unroll_t *un, int tf,
                                          float lo_u, float hi_u,
                                          float lo_v, float hi_v)
{
    float f_lo_u, f_hi_u, f_lo_v, f_hi_v;

    if (!drawing_unroll_face_aabb_(topo, un, tf, &f_lo_u, &f_hi_u,
                                   &f_lo_v, &f_hi_v))
        return false;
    return !(f_hi_u < lo_u - 1.0f || f_lo_u > hi_u + 1.0f
             || f_hi_v < lo_v - 1.0f || f_lo_v > hi_v + 1.0f);
}

/* How many faces of the development lie under the box. */
static int drawing_unroll_overlap_count_(const q2px_surface_topology_t *topo,
                                         const q2dr_unroll_t *un,
                                         float lo_u, float hi_u,
                                         float lo_v, float hi_v)
{
    int count = 0;

    for (int t = 0; t < topo->num_faces; t++)
        if (drawing_unroll_face_overlaps_(topo, un, t, lo_u, hi_u,
                                          lo_v, hi_v))
            count++;
    return count;
}

/* A snapshot anchor, on the development.  False = ink of some OTHER
 * surface: its face is not part of this one's unrolling. */
static bool drawing_cin_unroll_(const q2px_surface_topology_t *topo,
                                const q2dr_unroll_t *un,
                                const q2dr_cin_point_t *p, float *U, float *V)
{
    int tf = drawing_topo_face_of_bsp_(topo, p->bsp_face);

    if (tf < 0 || !un->in[tf])
        return false;
    drawing_unroll_point_(un, tf, p->u, p->v, U, V);
    return true;
}

static bool drawing_contour_solve_un_(const q2px_surface_topology_t *topo,
                                      const q2dr_unroll_t *un,
                                      q2dr_contour_input_t *in,
                                      q2dr_contour_t *out)
{
    float gap_wu = in->gap_wu;
    q2dr_grid_t g;
    q2dr_frame_t fr;
    float su, sv;
    int tf = in->seed_tf;
    float lo_u = 0, hi_u = 0, lo_v = 0, hi_v = 0;
    bool any_ink = false;

    memset(out, 0, sizeof(*out));
    memset(&g, 0, sizeof(g));
    out->error_en = "the contour could not be resolved";
    out->error_ru = "не удалось определить контур";

    if (!topo || tf < 0 || tf >= topo->num_faces)
        return false;

    drawing_frame_of_face_(topo, tf, &fr);
    drawing_frame_project_(&fr, in->seed_point, &su, &sv);
    out->frame = fr;

    /* The window has to CONTAIN the drawing, not a fixed box around the click.
     * A circle 300 units across on a floor is perfectly ordinary, and a fixed
     * 256-unit window made the flood run off the edge and report the shape as
     * open — which is exactly what the PO saw (2026-08-05). */
    /* THE INK, ON THE DEVELOPMENT.  An anchor whose face is not part of the
     * unrolled surface is ink on some OTHER wall; it neither sizes the
     * window nor closes this contour.  On the surface itself nothing is
     * dropped any more - a ledge, a bend, a full wrap of a round wall all
     * develop flat, which is what filling by halves and by crescents kept
     * coming back to. */
    for (int si = 0; si < in->num_strokes; si++) {
        const q2dr_cin_stroke_t *st = &in->strokes[si];
        if (drawing_build_cancelled_())
            return false;
        if (st->eraser)
            continue;
        for (int pi = 0; pi < st->count; pi++) {
            const q2dr_cin_point_t *a = &in->points[st->first + pi];
            float pu, pv, pad = st->size_wu;
            if (!drawing_cin_unroll_(topo, un, a, &pu, &pv))
                continue;
            if (!any_ink) {
                lo_u = pu - pad; hi_u = pu + pad;
                lo_v = pv - pad; hi_v = pv + pad;
                any_ink = true;
            } else {
                if (pu - pad < lo_u) lo_u = pu - pad;
                if (pu + pad > hi_u) hi_u = pu + pad;
                if (pv - pad < lo_v) lo_v = pv - pad;
                if (pv + pad > hi_v) hi_v = pv + pad;
            }
        }
    }
    if (!any_ink) {
        out->error_en = "there is no outline here to fill inside";
        out->error_ru = "рядом нет контура, внутри которого заливать";
        return false;
    }
    /* Two cells of empty margin on every side, so an escaping flood always has
     * somewhere to escape TO and an open shape is recognised as open. */
    {
        float cw = Q2DR_CONTOUR_CELL_WU;
        float need;
        int dim;
        if (su < lo_u) lo_u = su;
        if (su > hi_u) hi_u = su;
        if (sv < lo_v) lo_v = sv;
        if (sv > hi_v) hi_v = sv;
        /* The margin has to outlast the CLOSING as well, or the dilation runs
         * into the border of the window: the outside would be sealed shut and
         * an open shape would read as closed.  The closing reaches half the
         * gap tolerance, so the window keeps that much plus its two cells. */
        need = max(hi_u - lo_u, hi_v - lo_v)
             + Q_clipf(gap_wu, 0.0f, Q2DR_GAP_TOL_MAX) + 8.0f * cw;
        dim = (int)ceilf(need / cw) + 4;
        if (dim > Q2DR_CONTOUR_DIM) {
            /* Still bounded: a bigger drawing gets a coarser cell rather than
             * an unbounded allocation.  The cell stays a function of the
             * DOCUMENT, never of the backend, quality or resolution. */
            cw = need / (float)(Q2DR_CONTOUR_DIM - 4);
            dim = Q2DR_CONTOUR_DIM;
        }
        if (dim < 32) dim = 32;
        g.dim = dim;
        g.cell_wu = cw;
        g.origin_u = 0.5f * (lo_u + hi_u) - 0.5f * (float)dim * cw;
        g.origin_v = 0.5f * (lo_v + hi_v) - 0.5f * (float)dim * cw;
    }
    g.cell = dr_pg_calloc_((size_t)g.dim * g.dim);
    g.tmp  = dr_pg_calloc_((size_t)g.dim * g.dim);
    if (!g.cell || !g.tmp) {
        drawing_grid_free_(&g);
        out->error_en = "not enough memory for the contour analysis";
        out->error_ru = "не хватило памяти для анализа контура";
        return false;
    }

    /* 1. The boundary, and ONLY the boundary.
     *
     *    BSP geometry is deliberately not consulted.  The product rule is the
     *    player's: what is inside the drawn shape gets filled, no matter how
     *    many faces it crosses.  Earlier this treated everything outside the
     *    clicked face's coplanar group as a wall, and a circle drawn across an
     *    ordinary tiled floor was reported "not closed" while its fill stopped
     *    dead on a face seam (PO, 2026-08-05).
     *
     *    The accumulated result of the SELECTED layer, in document order, so
     *    an eraser really opens a contour again.  Every anchor is resolved
     *    through its OWN face and projected into the seed frame, which is what
     *    makes a shape spanning many faces one shape. */
    for (int si = 0; si < in->num_strokes; si++) {
        const q2dr_cin_stroke_t *st = &in->strokes[si];
        uint8_t value = st->eraser ? DR_CELL_FREE : DR_CELL_INK;
        if (drawing_build_cancelled_()) {
            drawing_grid_free_(&g);
            return false;
        }
        for (int pi = 0; pi < st->count; pi++) {
            const q2dr_cin_point_t *a = &in->points[st->first + pi];
            const q2dr_cin_point_t *b = (pi + 1 < st->count)
                                      ? &in->points[st->first + pi + 1] : a;
            float au, av, bu, bv;
            if (!drawing_cin_unroll_(topo, un, a, &au, &av))
                continue;               /* ink of some other surface */
            if (b == a || !drawing_cin_unroll_(topo, un, b, &bu, &bv)) {
                bu = au;
                bv = av;
            }
            /* consecutive anchors on two faces of the surface develop to
             * NEIGHBOURING points, so the segment is drawn once, straight,
             * with no seam-splitting and no projection */
            drawing_grid_stroke_(&g, st->size_wu, au, av, bu, bv, value);
        }
    }

    /* 3. Close gaps within the tolerance, and ONLY within it.  The bridge is a
     *    solver boundary; it is never painted. */
    {
        int r = (int)floorf(Q_clipf(gap_wu, 0.0f, Q2DR_GAP_TOL_MAX)
                            / (2.0f * g.cell_wu) + 0.5f);
        for (int i = 0; i < r && !drawing_build_cancelled_(); i++)
            drawing_grid_morph_(&g, true);
        for (int i = 0; i < r && !drawing_build_cancelled_(); i++)
            drawing_grid_morph_(&g, false);
        if (drawing_build_cancelled_()) {
            drawing_grid_free_(&g);
            return false;
        }
    }

    /* 4. Flood the component under the click. */
    int cells = 0;
    int seed_x = (int)floorf((su - g.origin_u) / g.cell_wu);
    int seed_y = (int)floorf((sv - g.origin_v) / g.cell_wu);
    bool seed_on_ink = false;
    if (!drawing_grid_flood_(&g, seed_x, seed_y, &cells, &seed_on_ink)) {
        drawing_grid_free_(&g);
        if (seed_on_ink) {
            out->error_en = "click INSIDE the shape, not on the line";
            out->error_ru = "нажмите ВНУТРИ фигуры, а не по линии";
        } else {
            out->error_en = "this contour is not closed";
            out->error_ru = "этот контур не замкнут";
        }
        return false;
    }
    if (cells <= 0) {
        drawing_grid_free_(&g);
        out->error_en = "there is nothing to fill here";
        out->error_ru = "здесь нечего заливать";
        return false;
    }
    out->cells = cells;

    /* 5. Trace every boundary loop of the component. */
    {
        dr_edges_t ed;
        int32_t *raw = NULL;

        if (!dr_edges_build_(&g, &ed)) {
            drawing_grid_free_(&g);
            out->error_en = "this contour is not closed";
            out->error_ru = "этот контур не замкнут";
            return false;
        }
        raw = dr_pg_alloc_(sizeof(*raw) * (size_t)ed.num + 4);
        out->pts = dr_pg_alloc_(sizeof(q2dr_uv_t) * (size_t)ed.num + 4);
        if (!raw || !out->pts) {
            if (raw) dr_pg_free_(raw);
            dr_edges_free_(&ed);
            drawing_grid_free_(&g);
            drawing_contour_free_(out);
            out->error_en = "not enough memory for the contour analysis";
            out->error_ru = "не хватило памяти для анализа контура";
            return false;
        }

        int best = -1;
        float best_area = 0.0f;
        for (int i = 0; i < ed.num && out->num_loops < Q2DR_MAX_REGION_LOOPS; i++) {
            if (ed.seg[i].used)
                continue;
            int n = dr_edges_loop_(&ed, i, raw, ed.num);
            if (n < 4)
                continue;                  /* a degenerate loop is not a shape */
            /* corners -> face-local world units */
            q2dr_uv_t *dst = &out->pts[out->num_pts];
            for (int k = 0; k < n; k++) {
                int cx = raw[k] % ed.stride, cy = raw[k] / ed.stride;
                dst[k].u = g.origin_u + (float)cx * g.cell_wu;
                dst[k].v = g.origin_v + (float)cy * g.cell_wu;
            }
            n = dr_simplify_(dst, n);
            if (n < 3)
                continue;
            if (n > Q2DR_MAX_LOOP_POINTS) {
                dr_pg_free_(raw);
                dr_edges_free_(&ed);
                drawing_grid_free_(&g);
                drawing_contour_free_(out);
                out->error_en = "this contour is too complex";
                out->error_ru = "этот контур слишком сложный";
                return false;
            }
            /* Signed area decides outer from hole - no scan-order guess. */
            float area = 0.0f;
            for (int k = 0, j = n - 1; k < n; j = k++)
                area += (dst[j].u * dst[k].v) - (dst[k].u * dst[j].v);
            q2dr_loop_t *lp = &out->loops[out->num_loops];
            lp->first_point = out->num_pts;
            lp->num_points = n;
            lp->is_hole = (area < 0.0f);
            if (fabsf(area) > best_area) {
                best_area = fabsf(area);
                best = out->num_loops;
            }
            out->num_pts += n;
            out->num_loops++;
        }
        dr_pg_free_(raw);
        dr_edges_free_(&ed);

        /* The document requires the region's FIRST loop to be its outer one,
         * and the biggest loop is the outer one by construction. */
        if (best > 0) {
            q2dr_loop_t t = out->loops[0];
            out->loops[0] = out->loops[best];
            out->loops[best] = t;
        }
        if (out->num_loops > 0)
            out->loops[0].is_hole = 0;
        /* FILL OVER THE SHAPES INSIDE THIS ONE.  A paint bucket stops at every
         * closed contour it meets, so a triangle with a circle drawn in it
         * fills as a triangle with a hole.  When the player asks for the whole
         * outer contour instead, the holes are simply dropped - the outline
         * itself stays on the wall, the fill just runs underneath it. */
        if (in->fill_inner && out->num_loops > 1) {
            out->num_pts = out->loops[0].num_points;
            if (out->loops[0].first_point > 0) {
                memmove(out->pts, out->pts + out->loops[0].first_point,
                        sizeof(*out->pts) * (size_t)out->num_pts);
                out->loops[0].first_point = 0;
            }
            out->num_loops = 1;
        }
    }

    drawing_grid_free_(&g);
    if (out->num_loops < 1) {
        drawing_contour_free_(out);
        out->error_en = "this contour is not closed";
        out->error_ru = "этот контур не замкнут";
        return false;
    }
    out->error_en = NULL;
    out->error_ru = NULL;
    return true;
}

/* Snapshot in, region out: build the development, run the solve on it. */
static bool drawing_contour_solve_input_(const q2px_surface_topology_t *topo,
                                         q2dr_contour_input_t *in,
                                         q2dr_contour_t *out)
{
    q2dr_unroll_t un;
    bool ok;

    memset(out, 0, sizeof(*out));
    out->error_en = "the contour could not be resolved";
    out->error_ru = "\u043d\u0435 \u0443\u0434\u0430\u043b\u043e\u0441\u044c \u043e\u043f\u0440\u0435\u0434\u0435\u043b\u0438\u0442\u044c \u043a\u043e\u043d\u0442\u0443\u0440";
    if (!topo || !drawing_unroll_build_(topo, in->seed_tf, &un))
        return false;
    ok = drawing_contour_solve_un_(topo, &un, in, out);
    drawing_unroll_free_(&un);
    return ok;
}




/* The synchronous entry: snapshot, solve, drop the snapshot.  Tests and the
 * probe use it because a deterministic answer is what they assert; the click
 * path uses the async pair below. */
static bool drawing_contour_solve_(const q2px_surface_topology_t *topo,
                                   const q2px_topo_rayhit_t *hit,
                                   uint32_t layer_id, float gap_wu,
                                   q2dr_contour_t *out)
{
    q2dr_contour_input_t in;
    bool ok;

    memset(out, 0, sizeof(*out));
    out->error_en = "the contour could not be resolved";
    out->error_ru = "не удалось определить контур";
    if (!drawing_contour_input_build_(hit, layer_id, gap_wu, &in))
        return false;
    ok = drawing_contour_solve_input_(topo, &in, out);
    drawing_contour_input_free_(&in);
    return ok;
}

/* A region is a shape on a PLANE, not on a face: the player draws a circle on
 * the floor and expects the whole inside of it filled, however many BSP faces
 * the floor happens to be cut into.  These two helpers answer "which faces are
 * under this region" and "is this world point inside it", and both the page
 * allocation and the rasterizer use them, so pages can never be allocated for
 * one set of faces and painted for another. */
static bool drawing_region_frame_(const q2dr_region_t *rg, q2dr_frame_t *fr,
                                  const q2px_surface_topology_t **out_topo)
{
    const q2px_surface_topology_t *topo = Q2PX_SurfaceTopology_Get();
    int tf;

    if (!topo)
        return false;
    tf = drawing_topo_face_of_bsp_(topo, rg->bsp_face);
    if (tf < 0)
        return false;
    drawing_frame_of_face_(topo, tf, fr);
    if (out_topo)
        *out_topo = topo;
    return true;
}

/* Is this face close enough to the region's plane, and parallel enough to it,
 * to be part of the same surface?  A tiled floor, a low step and a gentle
 * curve are; the ceiling directly above is not. */
static bool drawing_region_face_eligible_(const q2px_surface_topology_t *topo,
                                          const q2dr_frame_t *fr, int tf)
{
    const q2px_topo_face_t *f = &topo->faces[tf];
    float plane = DotProduct(fr->o, fr->n);
    float d;

    if (DotProduct(f->normal, fr->n) < Q2DR_CONTOUR_COS)
        return false;
    d = DotProduct(f->center, fr->n) - plane;
    return fabsf(d) <= Q2DR_CONTOUR_SLAB_WU;
}

/* Paint one contour region.
 *
 * The region is a shape on a PLANE, so it is transformed ONCE into each
 * candidate face's own frame and then filled by scanlines.  The first version
 * tested every texel of every tile of every face against every polygon edge:
 * correct, and slow enough to freeze the game for ten seconds on a map with a
 * few filled contours (PO, 2026-08-05).
 */
typedef struct {
    q2dr_uv_t *pts;          /* the region's loops, in ONE face's frame */
    int        num_pts;
    const q2dr_loop_t *loops;
    int        num_loops;
    int        base;         /* first_point of loop 0 in the document */
    float      lo_u, hi_u, lo_v, hi_v;
} q2dr_shape_t;

/* Even-odd crossings of one horizontal line, as sorted span boundaries. */
static int drawing_shape_spans_(const q2dr_shape_t *sh, float v,
                                float *xs, int max_xs)
{
    int n = 0;

    for (int li = 0; li < sh->num_loops; li++) {
        const q2dr_loop_t *lp = &sh->loops[li];
        const q2dr_uv_t *pts = &sh->pts[lp->first_point - sh->base];
        int cnt = lp->num_points;
        for (int i = 0, j = cnt - 1; i < cnt; j = i++) {
            float v0 = pts[j].v, v1 = pts[i].v;
            if ((v0 > v) == (v1 > v))
                continue;
            if (n >= max_xs)
                return n;
            xs[n++] = pts[i].u + (v - v1) / (v0 - v1) * (pts[j].u - pts[i].u);
        }
    }
    for (int i = 1; i < n; i++) {         /* insertion sort: n is tiny */
        float t = xs[i];
        int j = i - 1;
        while (j >= 0 && xs[j] > t) { xs[j + 1] = xs[j]; j--; }
        xs[j + 1] = t;
    }
    return n;
}

/* THE DOCUMENT THIS BUILD READS.
 *
 * A synchronous build reads the live document.  A background build reads a
 * SNAPSHOT taken when it was queued, because the editor keeps changing the
 * live one under it: with the editor open a full rebuild of the PO's q2dm1
 * document costs 845.9 ms, and paying that on the client thread is the freeze
 * he reported.  Only one build exists at a time, and no path touches the page
 * state while one is in flight, so a single pointer is the whole protocol. */
static _Thread_local const q2dr_doc_t *s_pg_src;
#define PG_DOC (*s_pg_src)


/* Is there an in-flight stroke IN THE DOCUMENT THIS BUILD READS?
 *
 * The live stroke is main-thread state: its record sits one past num_strokes
 * and its points keep arriving while the player holds the mouse.  A snapshot
 * has neither, so a worker that trusted `s_stroke_active` read strokes[0] of a
 * document that had just been cleared - a null dereference on the worker
 * thread, which is the crash the PO hit right after "Очистить слой". */
static _Thread_local bool s_pg_src_live;

static void drawing_fill_region_(const q2dr_stroke_t *st, float layer_alpha)
{
    int ri = -1;
    q2dr_frame_t fr;
    const q2px_surface_topology_t *topo = NULL;
    vec3_t wmin, wmax;
    bool any = false;

    for (int i = 0; i < PG_DOC.num_regions; i++)
        if (PG_DOC.regions[i].id == st->region_id)
            ri = i;
    if (ri < 0)
        return;
    const q2dr_region_t *rg = &PG_DOC.regions[ri];
    if (rg->bsp_face < 0 || rg->bsp_face >= s_pg_num_faces)
        return;
    if (!drawing_region_frame_(rg, &fr, &topo))
        return;

    /* World bounds once, so a face far from the shape is rejected by a box
     * test instead of by a million polygon tests. */
    int first_pt = PG_DOC.loops[rg->first_loop].first_point;
    int total_pts = 0;
    for (int li = 0; li < rg->num_loops; li++)
        total_pts += PG_DOC.loops[rg->first_loop + li].num_points;
    if (total_pts <= 0)
        return;
    for (int li = 0; li < rg->num_loops; li++) {
        const q2dr_loop_t *lp = &PG_DOC.loops[rg->first_loop + li];
        for (int k = 0; k < lp->num_points; k++) {
            const q2dr_uv_t *uv = &PG_DOC.region_points[lp->first_point + k];
            vec3_t wp;
            drawing_frame_world_(&fr, uv->u, uv->v, wp);
            if (!any) {
                VectorCopy(wp, wmin);
                VectorCopy(wp, wmax);
                any = true;
            } else {
                for (int c = 0; c < 3; c++) {
                    if (wp[c] < wmin[c]) wmin[c] = wp[c];
                    if (wp[c] > wmax[c]) wmax[c] = wp[c];
                }
            }
        }
    }
    if (!any)
        return;

    float k = st->opacity * layer_alpha
            * (st->tool == Q2DR_TOOL_ERASER ? 1.0f : st->rgba[3] / 255.0f);
    const float texel = Q2DR_PAGE_WORLD / (float)Q2DR_PAGE_DIM;

    q2dr_uv_t *local = dr_pg_alloc_(sizeof(*local) * (size_t)total_pts);
    float *xs = dr_pg_alloc_(sizeof(float) * (size_t)(total_pts + 4));
    if (!local || !xs) {
        if (local) dr_pg_free_(local);
        if (xs) dr_pg_free_(xs);
        return;
    }

    /* The shape's own extent, in the plane it was drawn in. */
    float sh_lo_u = 0, sh_hi_u = 0, sh_lo_v = 0, sh_hi_v = 0;
    for (int i = 0; i < total_pts; i++) {
        const q2dr_uv_t *uv = &PG_DOC.region_points[first_pt + i];
        if (!i) {
            sh_lo_u = sh_hi_u = uv->u;
            sh_lo_v = sh_hi_v = uv->v;
        } else {
            if (uv->u < sh_lo_u) sh_lo_u = uv->u;
            if (uv->u > sh_hi_u) sh_hi_u = uv->u;
            if (uv->v < sh_lo_v) sh_lo_v = uv->v;
            if (uv->v > sh_hi_v) sh_hi_v = uv->v;
        }
    }
    q2dr_unroll_t un;
    int seed_tf = drawing_topo_face_of_bsp_(topo, rg->bsp_face);
    if (seed_tf < 0 || !drawing_unroll_build_(topo, seed_tf, &un)) {
        dr_pg_free_(local);
        dr_pg_free_(xs);
        return;
    }
    for (int t = 0; t < topo->num_faces; t++) {
        int bspf = topo->faces[t].bsp_face_index;
        if (drawing_build_cancelled_())
            break;
        if (bspf < 0 || bspf >= s_pg_num_faces)
            continue;
        const r_avfx_drawing_face_t *rec = &s_pg_faces[bspf];
        if (rec->base_layer < 0)
            continue;
        if (!drawing_unroll_face_overlaps_(topo, &un, t, sh_lo_u, sh_hi_u,
                                           sh_lo_v, sh_hi_v))
            continue;

        /* The shape, once, in THIS face's frame. */
        q2dr_shape_t sh;
        sh.pts = local;
        sh.num_pts = total_pts;
        sh.loops = &PG_DOC.loops[rg->first_loop];
        sh.num_loops = rg->num_loops;
        sh.base = first_pt;
        /* THE REGION LIVES ON THE DEVELOPMENT.  Each loop point comes back
         * to this face by the INVERSE of the face's own unrolling - one
         * exact isometry, so the shape is neither foreshortened on a turned
         * face (yesterday's crescents) nor folded by a wrapped wall (the
         * halves and the spilled rectangles of today). */
        for (int i = 0; i < total_pts; i++) {
            const q2dr_uv_t *uv = &PG_DOC.region_points[first_pt + i];
            drawing_unroll_inv_(&un, t, uv->u, uv->v,
                                &local[i].u, &local[i].v);
            if (!i) {
                sh.lo_u = sh.hi_u = local[i].u;
                sh.lo_v = sh.hi_v = local[i].v;
            } else {
                if (local[i].u < sh.lo_u) sh.lo_u = local[i].u;
                if (local[i].u > sh.hi_u) sh.hi_u = local[i].u;
                if (local[i].v < sh.lo_v) sh.lo_v = local[i].v;
                if (local[i].v > sh.hi_v) sh.hi_v = local[i].v;
            }
        }

        for (int iy = 0; iy < rec->tiles_v; iy++) {
            for (int ix = 0; ix < rec->tiles_u; ix++) {
                float ou = (float)(rec->origin_u + ix) * Q2DR_PAGE_WORLD;
                float ov = (float)(rec->origin_v + iy) * Q2DR_PAGE_WORLD;
                /* Tile-level cull: most tiles of a big face are nowhere near
                 * the shape. */
                if (ou > sh.hi_u || ou + Q2DR_PAGE_WORLD < sh.lo_u
                    || ov > sh.hi_v || ov + Q2DR_PAGE_WORLD < sh.lo_v)
                    continue;
                int layer = rec->base_layer + iy * rec->tiles_u + ix;
                int dst = drawing_pass_layer_(layer, st);
                if (dst < 0)
                    continue;
                drawing_cov_touch_(dst);
                uint8_t *page = s_pg_pixels + (size_t)dst * Q2DR_PAGE_BYTES;
                uint8_t *cvp  = s_pg_cov
                              + (size_t)dst * Q2DR_PAGE_DIM * Q2DR_PAGE_DIM;

                for (int y = 0; y < Q2DR_PAGE_DIM; y++) {
                    /* Two sub-scanlines per texel row: enough to soften the
                     * cell-quantised edge without a per-texel polygon test. */
                    for (int sub = 0; sub < 2; sub++) {
                        float v = ov + ((float)y + 0.25f + 0.5f * sub) * texel;
                        int n = drawing_shape_spans_(&sh, v, xs, total_pts + 4);
                        for (int c = 0; c + 1 < n; c += 2) {
                            float x0 = (xs[c] - ou) / texel - 0.5f;
                            float x1 = (xs[c + 1] - ou) / texel - 0.5f;
                            int ix0 = (int)ceilf(x0), ix1 = (int)floorf(x1);
                            if (ix0 < 0) ix0 = 0;
                            if (ix1 > Q2DR_PAGE_DIM - 1) ix1 = Q2DR_PAGE_DIM - 1;
                            for (int x = ix0; x <= ix1; x++) {
                                size_t at = (size_t)y * Q2DR_PAGE_DIM + x;
                                drawing_blend_texel_(page + at * 4, cvp + at,
                                                     st, 0.5f + 0.5f * sub, k);
                            }
                        }
                    }
                }
            }
        }
    }
    drawing_unroll_free_(&un);
    dr_pg_free_(local);
    dr_pg_free_(xs);
}

/* The straight-line rubber band: where the button went down, in window
 * pixels, and whether it is still held.  The stroke itself is committed on
 * RELEASE, so nothing has to be un-stamped while the end point moves. */
static bool   s_line_active;
static int    s_line_x0, s_line_y0;
/* Where the figure starts ON THE SURFACE: the topology face under the press
 * and its exact world point.  The figure is generated in that face's plane,
 * so it is a true rectangle/circle on the wall and not a screen shape
 * projected onto it. */
static int    s_line_face = -1;
static vec3_t s_line_world;

/* Defined below with the raster; the contour commit needs the complete result
 * resident before it may accept the edit. */
static bool drawing_raster_full_(void);

static bool drawing_rasterize_(void);

static void drawing_publish_pages_(void);
static void drawing_pages_discard_(q2dr_pages_t *set);

/* Everything the fill stroke copies from the editor, captured at CLICK time
 * so a worker never reads the editor's live state. */
typedef struct {
    uint32_t layer_id;
    uint8_t  shape;
    uint8_t  rgba[4];
    float    size_wu, hardness, opacity;
    uint32_t fx_flags;
    uint32_t fx_active_group;
    float    fx_blink_hz, fx_blink_depth, fx_deform_hz, fx_deform_wu;
} q2dr_fill_look_t;

static void drawing_fill_look_capture_(q2dr_fill_look_t *lk)
{
    memset(lk, 0, sizeof(*lk));
    {
        int li = drawing_active_layer_();
        lk->layer_id = (li >= 0) ? s_dr.doc.layers[li].id : 0;
    }
    lk->shape = s_dr.shape;
    memcpy(lk->rgba, s_dr.rgba, 4);
    lk->size_wu = s_dr.size_wu;
    lk->hardness = s_dr.hardness;
    lk->opacity = s_dr.opacity;
    lk->fx_flags = drawing_fx_flags_();
    lk->fx_active_group = s_dr.fx_active_group;
    lk->fx_blink_hz = s_dr.fx_blink_hz;
    lk->fx_blink_depth = s_dr.fx_blink_depth;
    lk->fx_deform_hz = s_dr.fx_deform_hz;
    lk->fx_deform_wu = s_dr.fx_deform_wu;
}

/* The effect group for a captured look, in DOC.  Deterministic: applied to
 * the worker's snapshot and re-applied to the live document, both must mint
 * the same id - which they do, because the id comes from doc state alone. */
static bool drawing_fx_capture_doc_(q2dr_doc_t *doc,
                                    const q2dr_fill_look_t *lk, uint32_t *out)
{
    *out = 0;
    if (!lk->fx_flags)
        return true;
    if (lk->fx_active_group
        && drawing_doc_fx_index_(doc, lk->fx_active_group) >= 0) {
        *out = lk->fx_active_group;
        return true;
    }
    if (doc->num_effects >= Q2DR_MAX_EFFECTS)
        return false;
    if (!drawing_doc_reserve_effects_(doc, doc->num_effects + 1))
        return false;
    uint32_t id = doc->next_effect_id;
    if (!id)
        id = 1;
    q2dr_effect_t *e = &doc->effects[doc->num_effects];
    memset(e, 0, sizeof(*e));
    e->id          = id;
    e->flags       = lk->fx_flags;
    e->blink_hz    = lk->fx_blink_hz;
    e->blink_depth = lk->fx_blink_depth;
    e->deform_hz   = lk->fx_deform_hz;
    e->deform_wu   = lk->fx_deform_wu;
    e->phase_seed  = drawing_fx_seed_(id);
    doc->num_effects++;
    doc->next_effect_id = id + 1;
    *out = id;
    return true;
}

/* Append the resolved region, its loops and its owning stroke to DOC.  Pure
 * DOCUMENT mutation, byte-deterministic: the worker applies it to its own
 * snapshot to build the prospective pages, and the commit re-applies it to
 * the live document only after the revision gate has proven both documents
 * identical.  Any refusal leaves DOC untouched. */
static bool drawing_contour_apply_doc_(q2dr_doc_t *doc,
                                       const q2px_topo_rayhit_t *hit,
                                       const q2dr_contour_t *c,
                                       const q2dr_fill_look_t *lk)
{
    uint32_t group = 0;

    if (!c || c->num_loops < 1 || !lk->layer_id)
        return false;
    if (doc->num_regions >= Q2DR_MAX_REGIONS
        || doc->num_strokes >= Q2DR_MAX_STROKES)
        return false;
    if (!drawing_doc_reserve_regions_(doc, doc->num_regions + 1)
        || !drawing_doc_reserve_loops_(doc, doc->num_loops + c->num_loops)
        || !drawing_doc_reserve_region_points_(doc,
                                               doc->num_region_points + c->num_pts)
        || !drawing_doc_reserve_strokes_(doc, doc->num_strokes + 1)
        || !drawing_doc_reserve_points_(doc, doc->num_points + 1))
        return false;
    if (!drawing_fx_capture_doc_(doc, lk, &group))
        return false;

    uint32_t rid = doc->next_region_id ? doc->next_region_id : 1;
    int first_loop = doc->num_loops;
    int first_pt = doc->num_region_points;

    memcpy(&doc->region_points[first_pt], c->pts,
           sizeof(*c->pts) * (size_t)c->num_pts);
    doc->num_region_points += c->num_pts;
    for (int i = 0; i < c->num_loops; i++) {
        q2dr_loop_t lp = c->loops[i];
        lp.first_point += first_pt;
        doc->loops[first_loop + i] = lp;
    }
    doc->num_loops += c->num_loops;

    q2dr_region_t *rg = &doc->regions[doc->num_regions++];
    rg->id = rid;
    rg->bsp_face = hit->bsp_face;
    rg->first_loop = first_loop;
    rg->num_loops = c->num_loops;
    doc->next_region_id = rid + 1;

    q2dr_point_t *anchor = &doc->points[doc->num_points];
    memset(anchor, 0, sizeof(*anchor));
    anchor->bsp_face = hit->bsp_face;
    anchor->coverage = 1.0f;
    {
        const q2px_surface_topology_t *topo = Q2PX_SurfaceTopology_Get();
        if (topo && hit->topo_face >= 0) {
            vec3_t o, T, B, rel;
            Q2PX_SurfaceTopology_FaceBasis(topo, hit->topo_face, o, T, B);
            VectorSubtract(hit->point, o, rel);
            anchor->u = DotProduct(rel, T);
            anchor->v = DotProduct(rel, B);
        }
    }

    q2dr_stroke_t *st = &doc->strokes[doc->num_strokes];
    memset(st, 0, sizeof(*st));
    st->layer_id = lk->layer_id;
    st->tool = Q2DR_TOOL_CONTOUR_FILL;
    st->shape = lk->shape;
    memcpy(st->rgba, lk->rgba, 4);
    st->size_wu = lk->size_wu;
    st->hardness = lk->hardness;
    st->opacity = lk->opacity;
    st->first_point = doc->num_points;
    st->num_points = 1;
    st->effect_group = group;
    st->region_id = rid;
    doc->num_points++;
    doc->num_strokes++;

    doc->revision++;
    doc->dirty = true;
    return true;
}

/* Commit a resolved contour: the region, its loops and one stroke that owns
 * it, as ONE transaction.  Any refusal here leaves the document exactly as it
 * was — no revision, no dirty bit, no undo record, no page change, no partial
 * fill; the TZ calls that an atomic failure and it is the whole reason the
 * solver above touches nothing. */
static bool drawing_contour_commit_(const q2px_topo_rayhit_t *hit,
                                    const q2dr_contour_t *c)
{
    int layer = drawing_active_layer_();
    uint32_t group = 0;
    size_t before_len = 0;
    unsigned char *before;

    if (layer < 0 || !c || c->num_loops < 1)
        return false;
    if (s_dr.doc.num_regions >= Q2DR_MAX_REGIONS
        || s_dr.doc.num_strokes >= Q2DR_MAX_STROKES)
        return false;
    /* Reserve EVERYTHING first: a half-built region whose loops did not fit
     * would be a document that cannot be saved. */
    if (!drawing_doc_reserve_regions_(&s_dr.doc, s_dr.doc.num_regions + 1)
        || !drawing_doc_reserve_loops_(&s_dr.doc, s_dr.doc.num_loops + c->num_loops)
        || !drawing_doc_reserve_region_points_(&s_dr.doc,
                                               s_dr.doc.num_region_points + c->num_pts)
        || !drawing_doc_reserve_strokes_(&s_dr.doc, s_dr.doc.num_strokes + 1)
        || !drawing_doc_reserve_points_(&s_dr.doc, s_dr.doc.num_points + 1))
        return false;
    if (!drawing_fx_capture_(Q2DR_TOOL_CONTOUR_FILL, &group))
        return false;

    before = drawing_tx_begin_snapshot_(&before_len);

    uint32_t rid = s_dr.doc.next_region_id ? s_dr.doc.next_region_id : 1;
    int first_loop = s_dr.doc.num_loops;
    int first_pt = s_dr.doc.num_region_points;

    memcpy(&s_dr.doc.region_points[first_pt], c->pts,
           sizeof(*c->pts) * (size_t)c->num_pts);
    s_dr.doc.num_region_points += c->num_pts;
    for (int i = 0; i < c->num_loops; i++) {
        q2dr_loop_t lp = c->loops[i];
        lp.first_point += first_pt;
        s_dr.doc.loops[first_loop + i] = lp;
    }
    s_dr.doc.num_loops += c->num_loops;

    q2dr_region_t *rg = &s_dr.doc.regions[s_dr.doc.num_regions++];
    rg->id = rid;
    rg->bsp_face = hit->bsp_face;
    rg->first_loop = first_loop;
    rg->num_loops = c->num_loops;
    s_dr.doc.next_region_id = rid + 1;

    q2dr_point_t *anchor = &s_dr.doc.points[s_dr.doc.num_points];
    memset(anchor, 0, sizeof(*anchor));
    anchor->bsp_face = hit->bsp_face;
    anchor->coverage = 1.0f;
    {
        /* The seed, in the same canonical face-local frame as every other
         * anchor, so the record is meaningful after a reload. */
        const q2px_surface_topology_t *topo = Q2PX_SurfaceTopology_Get();
        if (topo && hit->topo_face >= 0) {
            vec3_t o, T, B, rel;
            Q2PX_SurfaceTopology_FaceBasis(topo, hit->topo_face, o, T, B);
            VectorSubtract(hit->point, o, rel);
            anchor->u = DotProduct(rel, T);
            anchor->v = DotProduct(rel, B);
        }
    }

    q2dr_stroke_t *st = &s_dr.doc.strokes[s_dr.doc.num_strokes];
    memset(st, 0, sizeof(*st));
    st->layer_id = s_dr.doc.layers[layer].id;
    st->tool = Q2DR_TOOL_CONTOUR_FILL;
    st->shape = s_dr.shape;
    memcpy(st->rgba, s_dr.rgba, 4);
    st->size_wu = s_dr.size_wu;
    st->hardness = s_dr.hardness;
    st->opacity = s_dr.opacity;
    st->first_point = s_dr.doc.num_points;
    st->num_points = 1;
    st->effect_group = group;
    st->region_id = rid;
    s_dr.doc.num_points++;
    s_dr.doc.num_strokes++;

    s_dr.doc.revision++;
    s_dr.doc.dirty = true;

    /* The complete result must be resident BEFORE the edit is accepted: the
     * accepted Fill learned this the hard way, and a contour that could not
     * be allocated must roll back rather than half-appear. */
    if (!drawing_raster_full_()) {
        s_dr.doc.num_strokes--;
        s_dr.doc.num_points--;
        s_dr.doc.num_regions--;
        s_dr.doc.num_loops = first_loop;
        s_dr.doc.num_region_points = first_pt;
        s_dr.doc.next_region_id = rid;
        s_dr.doc.revision--;
        if (before) free(before);     /* a serialize buffer is C memory */
        drawing_rasterize_();
        return false;
    }

    drawing_tx_commit_snapshot_(before, before_len);
    s_dr.autosave_at_ms = cls.realtime + 1500;
    return true;
}

/* One click of the contour tool. */
/* ---- the contour solve, off the click ------------------------------------
 *
 * The analysis costs 40-80 ms on a real drawing, and it used to run inside the
 * click: the game stopped for it while the player was still holding the mouse.
 * It runs on the worker now, over the snapshot built above.  The COMMIT stays
 * on the main thread - it edits the document and rebuilds pages - and it is
 * refused if the document moved on while the solve was running, because the
 * region it produced belongs to the ink it was given. */
typedef struct {
    atomic_bool          worker_done;   /* release in the worker, acquire in waiters */
    atomic_bool          cancel;        /* the barrier's stop request */
    int                  test_delay_ms; /* harness pause, latched at queue time */
    bool                 ok;
    q2dr_contour_input_t in;
    q2dr_contour_t       out;
    q2px_topo_rayhit_t   hit;
    uint32_t             generation;
    uint32_t             revision;
    unsigned             t0;
    /* THE PROSPECTIVE RESULT, built entirely on the worker: the document as
     * it would be after this fill, and the complete page set for it.  The
     * commit on the main thread only re-applies the same append and adopts
     * the pages - no raster ever runs at the click seam again (Codex
     * blocker 5; a full pass measured 845.9 ms on the PO's document). */
    q2dr_fill_look_t     look;
    q2dr_doc_t           doc_snap;
    bool                 has_doc;
    bool                 bundle;
    bool                 raster_ok;
    q2dr_pages_t         pages;
} q2dr_contour_job_t;

static q2dr_contour_job_t *s_contour_job;

static void drawing_contour_work_cb_(void *arg)
{
    q2dr_contour_job_t *job = arg;

    s_dr_worker_ctx = true;
    s_bd_cancel = &job->cancel;
    drawing_test_delay_(job->test_delay_ms);
    job->ok = drawing_contour_solve_input_(Q2PX_SurfaceTopology_Get(),
                                           &job->in, &job->out);
    if (job->ok && job->has_doc
        && drawing_contour_apply_doc_(&job->doc_snap, &job->hit, &job->out,
                                      &job->look)) {
        /* the pages this fill would produce, in the job's OWN set */
        s_pg_src = &job->doc_snap;
        s_pg_src_live = false;
        s_pg = &job->pages;
        s_bd_bundle = job->bundle ? 1 : 0;
        job->raster_ok = drawing_raster_full_();
        s_bd_bundle = -1;
        s_pg = &s_pg_pub;
        s_pg_src = &s_dr.doc;
    }
    s_bd_cancel = NULL;
    s_dr_worker_ctx = false;
    atomic_store_explicit(&job->worker_done, true, memory_order_release);
}

static void drawing_contour_done_cb_(void *arg)
{
    q2dr_contour_job_t *job = arg;

    if (job != s_contour_job) {              /* disowned by a map/doc change */
        drawing_contour_input_free_(&job->in);
        drawing_contour_free_(&job->out);
        free(job);
        return;
    }
    s_contour_job = NULL;
    s_dr.contour_us = (unsigned)(Sys_Microseconds() - job->t0);

    if (!job->ok) {
        s_dr.contour_status = CL_MenuRussianDisplayEnabled() ? job->out.error_ru
                                                             : job->out.error_en;
    } else if (job->generation != s_dr.doc_generation
               || job->revision != s_dr.doc.revision) {
        /* The player kept drawing while it ran: this region describes ink that
         * is no longer what is on the wall.  Refuse rather than commit a stale
         * shape - the click is cheap to repeat, a wrong fill is not. */
        s_dr.contour_status = L_("the drawing changed while the fill was being "
                                 "computed - click again",
                                 "рисунок изменился, пока считалась заливка — "
                                 "нажмите ещё раз");
    } else if (!job->raster_ok || !job->pages.valid) {
        s_dr.contour_status = L_("the fill did not fit the page budget",
                                 "заливка не поместилась в бюджет страниц");
    } else {
        /* THE COMMIT SEAM DOES NO RASTER.  Re-apply the byte-identical append
         * to the live document (the revision gate proved both documents
         * equal), adopt the worker-built set, done.  The undo snapshot is the
         * only O(document) work left here. */
        unsigned commit_t0 = (unsigned)Sys_Microseconds();
        size_t before_len = 0;
        unsigned char *before = drawing_tx_begin_snapshot_(&before_len);
        if (drawing_contour_apply_doc_(&s_dr.doc, &job->hit, &job->out,
                                       &job->look)) {
            drawing_pages_free_();               /* the OLD published set */
            s_pg_pub = job->pages;
            memset(&job->pages, 0, sizeof(job->pages));
            /* the touch list is the WORKER's thread-local scratch */
            s_pg_pub.cov_stroke = -1;
            s_pg_pub.cov_touched = -1;
            drawing_tx_commit_snapshot_(before, before_len);
            s_dr.autosave_at_ms = cls.realtime + 1500;
            s_dr.contour_status = NULL;
            drawing_publish_pages_();
            s_contour_commit_us = (unsigned)Sys_Microseconds() - commit_t0;
        } else {
            if (before) free(before);
            s_dr.contour_status = L_("the fill did not fit the page budget",
                                     "заливка не поместилась в бюджет страниц");
        }
    }
    drawing_pages_discard_(&job->pages);
    if (job->has_doc)
        drawing_doc_free_(&job->doc_snap);
    drawing_contour_input_free_(&job->in);
    drawing_contour_free_(&job->out);
    free(job);
}

/* Bounded like the page-build barrier below; the analysis is far shorter than
 * a page build, but a wedged worker must not hang the client either. */
#define Q2DR_CONTOUR_BARRIER_MS 8000

/* Wait for an in-flight solve.  Bounded, like the page-build barrier: a wedged
 * worker must not hang the client.  This is NOT optional at a map change - the
 * worker reads the TOPOLOGY snapshot, which dies with the map. */
static void drawing_contour_barrier_(void)
{
    q2dr_contour_job_t *job = s_contour_job;
    unsigned t0;

    if (!job)
        return;
    t0 = Sys_Milliseconds();
    while (!atomic_load_explicit(&job->worker_done, memory_order_acquire)) {
        if (Sys_Milliseconds() - t0 >= Q2DR_CONTOUR_BARRIER_MS) {
            /* NEVER disown: the solve reads the topology, which dies with the
             * map.  Cancel and JOIN (see the page-build barrier). */
            if (!atomic_load_explicit(&job->cancel, memory_order_relaxed)) {
                Com_WPrintf("AVFX drawing: the contour solve is still running "
                            "after %u ms; cancelling and joining.\n",
                            (unsigned)Q2DR_CONTOUR_BARRIER_MS);
                atomic_store_explicit(&job->cancel, true,
                                      memory_order_release);
            }
        }
        Sys_Sleep(1);
    }
    Com_CompleteAsyncWork();
}

/* Start a solve for an already-resolved surface point.  The click resolves the
 * point from the cursor; a test resolves it from a face it chose.  ONE path. */
static bool drawing_contour_begin_(const q2px_topo_rayhit_t *hit)
{
    q2dr_contour_job_t *job;

    if (drawing_active_layer_() < 0) {
        s_dr.contour_status = L_("select a layer first", "сначала выберите слой");
        return false;
    }
    if (s_contour_job) {
        s_dr.contour_status = L_("a fill is still being computed",
                                 "заливка ещё считается");
        return false;
    }
    /* malloc, not the zone: the worker owns this memory and the zone allocator
     * is not thread safe (it took the client down once already). */
    job = calloc(1, sizeof(*job));
    if (!job) {
        s_dr.contour_status = L_("not enough memory for the contour analysis",
                                 "не хватило памяти для анализа контура");
        return false;
    }
    if (!drawing_contour_input_build_(hit,
                                      s_dr.doc.layers[drawing_active_layer_()].id,
                                      s_dr.fx_gap_tol_wu, &job->in)) {
        free(job);
        s_dr.contour_status = L_("not enough memory for the contour analysis",
                                 "не хватило памяти для анализа контура");
        return false;
    }
    job->hit = *hit;
    job->generation = s_dr.doc_generation;
    job->revision = s_dr.doc.revision;
    job->t0 = (unsigned)Sys_Microseconds();
    job->test_delay_ms = s_bd_test_delay_ms;
    drawing_fill_look_capture_(&job->look);
    job->bundle = drawing_bundle_wanted_();
    if (drawing_snapshot_doc_(&job->doc_snap, &s_dr.doc))
        job->has_doc = true;
    s_contour_job = job;
    s_dr.contour_status = L_("computing the fill...", "считаю заливку…");

    asyncwork_t work = {
        .work_cb = drawing_contour_work_cb_,
        .done_cb = drawing_contour_done_cb_,
        .cb_arg = job,
    };
    Com_QueueAsyncWork(&work);
    return true;
}

static void drawing_contour_click_(void)
{
    q2px_topo_rayhit_t hit;
    const char *why = NULL;

    if (!drawing_pick_(s_dr.cursor_x, s_dr.cursor_y, &hit, &why)) {
        s_dr.contour_status = why ? why : L_("no surface under the cursor",
                                             "под курсором нет поверхности");
        return;
    }
    drawing_contour_begin_(&hit);
}

/* A map change, a document swap or shutdown disowns an in-flight solve: its
 * result would describe a document that no longer exists. */
static void drawing_contour_disown_(void)
{
    s_contour_job = NULL;
}

/* One tagged face, and with it the coplanar surface it belongs to. */
static void drawing_tag_face_(const q2px_surface_topology_t *topo, int tf,
                              int bspf, uint32_t group, uint32_t *face_group,
                              uint32_t *group_owner, int num_groups)
{
    face_group[bspf] = group;
    if (!topo || !group_owner || tf < 0 || tf >= topo->num_faces)
        return;
    int g = topo->faces[tf].group;
    if (g >= 0 && g < num_groups)
        group_owner[g] = group;             /* last tagged stroke wins */
}

/* Which effect group owns each FACE.  The last tagged stroke to touch a face
 * owns it, which is the "topmost visible animated run" rule; anything tagged
 * with another group flattens into that face's underlay and stays visible, it
 * simply stops animating.  Ownership is per face rather than per texel because
 * a per-texel profile page would cost a third plane and a third fetch for a
 * workflow that draws one animated object per surface.
 *
 * ONE COPLANAR SURFACE PRESENTS ONE CLOCK.  The deformation is evaluated in
 * canonical in-plane units which every face of a connected coplanar group
 * shares, so two faces of the same wall carrying different effect groups - or
 * one of them left static - slide against each other and open a slit along
 * their shared edge.  A picture may not be torn by the seams of the geometry it
 * was drawn on, so the tag is resolved per surface, not per face. */
static void drawing_mark_face_groups_(int total_strokes, int nfaces,
                                      uint32_t *face_group)
{
    const q2px_surface_topology_t *topo = Q2PX_SurfaceTopology_Get();
    int num_groups = (topo && topo->num_groups > 0) ? topo->num_groups : 0;
    uint32_t *group_owner = num_groups
                          ? dr_pg_calloc_(sizeof(*group_owner) * (size_t)num_groups)
                          : NULL;
    if (!group_owner)
        num_groups = 0;                     /* per-face marking still holds */

    for (int si = 0; si < total_strokes; si++) {
        const q2dr_stroke_t *s = &PG_DOC.strokes[si];
        if (!s->effect_group)
            continue;
        int li = drawing_doc_layer_index_(s_pg_src, s->layer_id);
        if (li < 0 || !PG_DOC.layers[li].visible)
            continue;
        bool is_live = (si >= PG_DOC.num_strokes);
        int s_count = is_live ? (PG_DOC.num_points - s->first_point)
                              : s->num_points;
        /* A contour fill covers whole FACES its shape reaches - the very set
         * the allocation and the rasterizer walk through these same helpers -
         * so the tag follows the paint.  Tagging only the clicked face left the
         * rest of the filled area static beside animated neighbours. */
        if (s->tool == Q2DR_TOOL_CONTOUR_FILL && topo) {
            int rgi = -1;
            for (int q = 0; q < PG_DOC.num_regions; q++)
                if (PG_DOC.regions[q].id == s->region_id)
                    rgi = q;
            q2dr_frame_t fr;
            if (rgi >= 0 && drawing_region_frame_(&PG_DOC.regions[rgi], &fr, NULL)) {
                const q2dr_region_t *rg = &PG_DOC.regions[rgi];
                vec3_t wmin, wmax;
                bool any = false;
                for (int li2 = 0; li2 < rg->num_loops; li2++) {
                    const q2dr_loop_t *lp = &PG_DOC.loops[rg->first_loop + li2];
                    for (int k2 = 0; k2 < lp->num_points; k2++) {
                        const q2dr_uv_t *uv =
                            &PG_DOC.region_points[lp->first_point + k2];
                        vec3_t wp;
                        drawing_frame_world_(&fr, uv->u, uv->v, wp);
                        if (!any) {
                            VectorCopy(wp, wmin);
                            VectorCopy(wp, wmax);
                            any = true;
                        } else {
                            for (int c = 0; c < 3; c++) {
                                if (wp[c] < wmin[c]) wmin[c] = wp[c];
                                if (wp[c] > wmax[c]) wmax[c] = wp[c];
                            }
                        }
                    }
                }
                float a_lo_u = 0, a_hi_u = 0, a_lo_v = 0, a_hi_v = 0;
                for (int li2 = 0, seen2 = 0; li2 < rg->num_loops; li2++) {
                    const q2dr_loop_t *lp = &PG_DOC.loops[rg->first_loop + li2];
                    for (int k2 = 0; k2 < lp->num_points; k2++, seen2++) {
                        const q2dr_uv_t *uv =
                            &PG_DOC.region_points[lp->first_point + k2];
                        if (!seen2) {
                            a_lo_u = a_hi_u = uv->u;
                            a_lo_v = a_hi_v = uv->v;
                        } else {
                            if (uv->u < a_lo_u) a_lo_u = uv->u;
                            if (uv->u > a_hi_u) a_hi_u = uv->u;
                            if (uv->v < a_lo_v) a_lo_v = uv->v;
                            if (uv->v > a_hi_v) a_hi_v = uv->v;
                        }
                    }
                }
                q2dr_unroll_t un2;
                int rtf = drawing_topo_face_of_bsp_(topo, rg->bsp_face);
                bool have_set = any && rtf >= 0
                    && drawing_unroll_build_(topo, rtf, &un2);
                for (int t2 = 0; have_set && t2 < topo->num_faces; t2++) {
                    int bspf = topo->faces[t2].bsp_face_index;
                    if (bspf < 0 || bspf >= nfaces)
                        continue;
                    if (!drawing_unroll_face_overlaps_(topo, &un2, t2,
                                                       a_lo_u, a_hi_u,
                                                       a_lo_v, a_hi_v))
                        continue;
                    drawing_tag_face_(topo, t2, bspf, s->effect_group,
                                      face_group, group_owner, num_groups);
                }
                if (have_set)
                    drawing_unroll_free_(&un2);
            }
        }
        for (int pi = 0; pi < s_count; pi++) {
            const q2dr_point_t *a = &PG_DOC.points[s->first_point + pi];
            if (a->bsp_face < 0 || a->bsp_face >= nfaces)
                continue;
            int tf = topo ? drawing_topo_face_of_bsp_(topo, a->bsp_face) : -1;
            drawing_tag_face_(topo, tf, a->bsp_face, s->effect_group,
                              face_group, group_owner, num_groups);
            /* A pour covers its whole connected coplanar group, so the tag
             * follows the paint rather than only the clicked face. */
            if (s->tool == Q2DR_TOOL_FILL && topo) {
                q2dr_fill_set_t set;
                if (tf >= 0 && drawing_fill_set_(topo, tf, s->hardness, &set)) {
                    for (int i = 0; i < set.count; i++) {
                        int bf = topo->faces[set.faces[i]].bsp_face_index;
                        if (bf >= 0 && bf < nfaces)
                            drawing_tag_face_(topo, set.faces[i], bf,
                                              s->effect_group, face_group,
                                              group_owner, num_groups);
                    }
                    drawing_fill_set_free_(&set);
                }
            }
        }
    }

    /* Every painted face of a surface that carries animated ink joins that
     * surface's clock.  A face reached only by an interpolated brush segment,
     * or only by a fill's interior, never received a tag of its own - and a
     * single such face standing still among eighteen deforming neighbours is
     * exactly the hole this feature was reported with. */
    for (int t = 0; topo && t < topo->num_faces && num_groups; t++) {
        int g = topo->faces[t].group;
        int bspf = topo->faces[t].bsp_face_index;
        if (g < 0 || g >= num_groups || !group_owner[g])
            continue;
        if (bspf < 0 || bspf >= nfaces)
            continue;
        face_group[bspf] = group_owner[g];
    }
    if (group_owner)
        dr_pg_free_(group_owner);
}

/* Seam audit of the CURRENT pages: a picture tears exactly where one
 * continuous surface presents its ink with two different clocks.  `mixed`
 * counts coplanar surfaces where some painted faces animate and others do not,
 * `split` those carrying two different effect groups; both must be zero.  This
 * is the invariant the fixture asserts and the `seams` diagnostic prints, so
 * neither can drift away from the other. */
static bool drawing_seam_scan_(int *out_painted, int *out_animated,
                               int *out_surfaces, int *out_mixed, int *out_split)
{
    const q2px_surface_topology_t *topo = Q2PX_SurfaceTopology_Get();
    if (out_painted) *out_painted = 0;
    if (out_animated) *out_animated = 0;
    if (out_surfaces) *out_surfaces = 0;
    if (out_mixed) *out_mixed = 0;
    if (out_split) *out_split = 0;
    if (!topo || !s_pg_faces || s_pg_num_faces <= 0)
        return false;

    int ng = topo->num_groups > 0 ? topo->num_groups : 1;
    int8_t  *seen  = dr_pg_calloc_(sizeof(*seen) * (size_t)ng);
    int32_t *first = dr_pg_alloc_(sizeof(*first) * (size_t)ng);
    int8_t  *split = dr_pg_calloc_(sizeof(*split) * (size_t)ng);
    int8_t  *mixed = dr_pg_calloc_(sizeof(*mixed) * (size_t)ng);
    if (!seen || !first || !split || !mixed) {
        if (seen) dr_pg_free_(seen);
        if (first) dr_pg_free_(first);
        if (split) dr_pg_free_(split);
        if (mixed) dr_pg_free_(mixed);
        return false;
    }
    int painted = 0, animated = 0, surfaces = 0, n_split = 0, n_mixed = 0;
    for (int t = 0; t < topo->num_faces; t++) {
        int bspf = topo->faces[t].bsp_face_index;
        if (bspf < 0 || bspf >= s_pg_num_faces)
            continue;
        const r_avfx_drawing_face_t *rec = &s_pg_faces[bspf];
        if (rec->base_layer < 0)
            continue;
        painted++;
        if (rec->aux_layer >= 0)
            animated++;
        int g = topo->faces[t].group;
        if (g < 0 || g >= ng)
            continue;
        int fx = rec->aux_layer >= 0 ? rec->effect_index : -1;
        if (!seen[g]) {
            seen[g] = 1;
            first[g] = fx;
            surfaces++;
        } else if (first[g] != fx) {
            if (first[g] < 0 || fx < 0) {
                if (!mixed[g]) { mixed[g] = 1; n_mixed++; }
            } else if (!split[g]) {
                split[g] = 1; n_split++;
            }
        }
    }
    dr_pg_free_(seen); dr_pg_free_(first);
    dr_pg_free_(split); dr_pg_free_(mixed);

    if (out_painted) *out_painted = painted;
    if (out_animated) *out_animated = animated;
    if (out_surfaces) *out_surfaces = surfaces;
    if (out_mixed) *out_mixed = n_mixed;
    if (out_split) *out_split = n_split;
    return true;
}

/* Total alpha of the animated planes and of their underlays, each block
 * counted exactly ONCE: several faces of one surface share a block now, and
 * summing it per face would multiply what the measurement reports. */
static void drawing_aux_alpha_(double *out_anim, double *out_under)
{
    double anim = 0.0, und = 0.0;

    if (s_pg_pixels && s_pg_faces) {
        for (int f = 0; f < s_pg_num_faces; f++) {
            const r_avfx_drawing_face_t *rec = &s_pg_faces[f];
            bool seen = false;
            if (rec->base_layer < 0 || rec->aux_layer < 0)
                continue;
            for (int q = 0; q < f && !seen; q++)
                if (s_pg_faces[q].base_layer >= 0
                    && s_pg_faces[q].aux_layer == rec->aux_layer)
                    seen = true;
            if (seen)
                continue;
            int n = rec->aux_tiles_u * rec->aux_tiles_v;
            for (int t = 0; t < n; t++)
                for (int i = 0; i < Q2DR_PAGE_DIM * Q2DR_PAGE_DIM; i++) {
                    anim += s_pg_pixels[(size_t)(rec->aux_layer + t * 2)
                                        * Q2DR_PAGE_BYTES + i * 4 + 3];
                    und  += s_pg_pixels[(size_t)(rec->aux_layer + t * 2 + 1)
                                        * Q2DR_PAGE_BYTES + i * 4 + 3];
                }
        }
    }
    if (out_anim) *out_anim = anim;
    if (out_under) *out_under = und;
}

static void drawing_raster_strokes_(int total_strokes, int nfaces, int layers)
{
    for (int si = 0; si < total_strokes; si++) {
        if (drawing_build_cancelled_())
            return;
        const q2dr_stroke_t *s = &PG_DOC.strokes[si];
        bool is_live = (si >= PG_DOC.num_strokes);
        /* Each stroke owns the coverage plane while it is being stamped. */
        if (s_pg_cov_stroke != si)
            drawing_cov_reset_(si, layers);
        int s_count = is_live ? (PG_DOC.num_points - s->first_point)
                              : s->num_points;
        if (!drawing_pass_wants_(s))
            continue;
        int li = drawing_doc_layer_index_(s_pg_src, s->layer_id);
        if (li < 0 || !PG_DOC.layers[li].visible)
            continue;
        float layer_alpha = PG_DOC.layers[li].opacity * PG_DOC.opacity;
        if (layer_alpha <= 0.0f)
            continue;

        float radius = s->size_wu * ((float)Q2DR_PAGE_DIM / Q2DR_PAGE_WORLD);
        if (radius < 0.5f) radius = 0.5f;

        if (s->tool == Q2DR_TOOL_FILL) {
            if (s_count > 0)
                drawing_fill_face_(s, &PG_DOC.points[s->first_point],
                                   layer_alpha);
            continue;
        }
        if (s->tool == Q2DR_TOOL_CONTOUR_FILL) {
            drawing_fill_region_(s, layer_alpha);
            continue;
        }

        for (int pi = 0; pi < s_count; pi++) {
            const q2dr_point_t *a = &PG_DOC.points[s->first_point + pi];
            const q2dr_point_t *b = (pi + 1 < s_count)
                                  ? &PG_DOC.points[s->first_point + pi + 1] : a;
            if (a->bsp_face < 0 || a->bsp_face >= nfaces)
                continue;
            /* A segment only exists inside one face; a crossing is split into
             * face-local fragments by construction, because each anchor names
             * its own face. */
            if (b->bsp_face != a->bsp_face)
                b = a;

            (void)is_live;
            drawing_stamp_segment_(s, a, b, radius, layer_alpha, false);
        }
    }
}


/* Drop the pages that ended up completely transparent.
 *
 * The allocation pass reserves pages from the ANCHORS, and an eraser stroke
 * has anchors too: a drawing that was painted and then rubbed out still
 * claimed every page it ever touched.  On the PO's q2dm3 that was 2938 pages -
 * 47 MB of atlas plus its mip chain - for a document with nothing visible left
 * in it, and uploading that is what froze the game for ten seconds when the
 * map loaded or the editor opened (2026-08-05).
 *
 * Faces are compacted whole: a face whose every page is empty loses its block
 * and goes back to "unpainted", which is exactly one texel fetch and an early
 * out in the shader. */
static int drawing_pages_compact_(int layers)
{
    if (!s_pg_pixels || !s_pg_faces || layers <= 0)
        return layers;

    bool *empty = dr_pg_calloc_(sizeof(bool) * (size_t)layers);
    int32_t *remap = dr_pg_alloc_(sizeof(int32_t) * (size_t)layers);
    if (!empty || !remap) {
        if (empty) dr_pg_free_(empty);
        if (remap) dr_pg_free_(remap);
        return layers;
    }

    for (int l = 0; l < layers; l++) {
        const uint8_t *px = s_pg_pixels + (size_t)l * Q2DR_PAGE_BYTES;
        bool blank = true;
        /* An eraser composites alpha towards zero and rounding leaves 1/255
         * behind, so "exactly zero" would keep every page a player ever
         * rubbed out.  Below this an 8-bit texel cannot be seen at all. */
        for (int i = 0; i < Q2DR_PAGE_DIM * Q2DR_PAGE_DIM && blank; i++)
            if (px[i * 4 + 3] > 3)
                blank = false;
        empty[l] = blank;
        remap[l] = -1;
    }

    /* Decide per face, then lay the survivors out in order. */
    int next = 0;
    for (int f = 0; f < s_pg_num_faces; f++) {
        r_avfx_drawing_face_t *rec = &s_pg_faces[f];
        int n;
        if (rec->base_layer < 0)
            continue;
        n = rec->tiles_u * rec->tiles_v;
        bool keep = false;
        for (int i = 0; i < n && !keep; i++)
            if (!empty[rec->base_layer + i])
                keep = true;
        if (!keep) {
            /* Nothing visible on this face at all. */
            rec->base_layer = -1;
            rec->aux_layer = -1;
            rec->effect_index = -1;
            continue;
        }
        for (int i = 0; i < n; i++)
            remap[rec->base_layer + i] = next++;
        /* The animated block belongs to the SURFACE, so several faces name the
         * same one: lay it out at the first face that does, and let the others
         * follow the same remap.  Renumbering it once per face would hand the
         * later faces layers that no longer exist. */
        if (rec->aux_layer >= 0 && remap[rec->aux_layer] < 0)
            for (int i = 0; i < rec->aux_tiles_u * rec->aux_tiles_v * 2; i++)
                remap[rec->aux_layer + i] = next++;
    }

    if (next == layers) {                  /* nothing to drop */
        dr_pg_free_(empty);
        dr_pg_free_(remap);
        return layers;
    }

    uint8_t *packed = dr_pg_alloc_((size_t)max(next, 1) * Q2DR_PAGE_BYTES);
    if (!packed) {
        dr_pg_free_(empty);
        dr_pg_free_(remap);
        return layers;
    }
    for (int l = 0; l < layers; l++) {
        if (remap[l] < 0)
            continue;
        memcpy(packed + (size_t)remap[l] * Q2DR_PAGE_BYTES,
               s_pg_pixels + (size_t)l * Q2DR_PAGE_BYTES, Q2DR_PAGE_BYTES);
    }
    for (int f = 0; f < s_pg_num_faces; f++) {
        r_avfx_drawing_face_t *rec = &s_pg_faces[f];
        if (rec->base_layer >= 0)
            rec->base_layer = remap[rec->base_layer];
        if (rec->aux_layer >= 0)
            rec->aux_layer = remap[rec->aux_layer];
    }

    dr_pg_free_(s_pg_pixels);
    s_pg_pixels = packed;
    dr_pg_free_(empty);
    dr_pg_free_(remap);
    /* The per-tile arrays described the OLD layout and nothing may consult
     * them again for these pages. */
    if (s_pg_tile_group) { dr_pg_free_(s_pg_tile_group); s_pg_tile_group = NULL; }
    if (s_pg_tile_aux)   { dr_pg_free_(s_pg_tile_aux);   s_pg_tile_aux = NULL; }
    return next;
}

static bool drawing_raster_full_(void)
{
    const int nfaces = s_dr.id.face_count;
    uint64_t t_full0 = Sys_Microseconds();
    bool allocation_incomplete = false;

    drawing_pages_free_();
    s_pg_reason = NULL;

    /* The ACTIVE stroke is part of the picture: its record already exists at
     * doc.strokes[num_strokes] (begin wrote it), only its point count is
     * still open-ended. */
    bool live = s_pg_src_live
             && PG_DOC.num_points > s_stroke_first_point;
    bool strict_fill = live
                    && PG_DOC.strokes[PG_DOC.num_strokes].tool == Q2DR_TOOL_FILL;
    int  total_strokes = PG_DOC.num_strokes + (live ? 1 : 0);
    s_pg_num_dirty = 0;
    if (nfaces <= 0 || total_strokes <= 0)
        return false;

    s_pg_faces = dr_pg_calloc_(sizeof(*s_pg_faces) * (size_t)nfaces);
    s_pg_num_faces = nfaces;
    for (int i = 0; i < nfaces; i++) {
        s_pg_faces[i].base_layer = -1;
        s_pg_faces[i].aux_layer = -1;
        s_pg_faces[i].effect_index = -1;
    }

    /* Pass 1 — painted tile bounds per face, from the anchors themselves. */
    typedef struct { int lo_u, hi_u, lo_v, hi_v; bool any; } bounds_t;
    bounds_t *bb = dr_pg_calloc_(sizeof(*bb) * (size_t)nfaces);

    for (int si = 0; si < total_strokes; si++) {
        const q2dr_stroke_t *s = &PG_DOC.strokes[si];
        int s_count = (si < PG_DOC.num_strokes)
                    ? s->num_points
                    : (PG_DOC.num_points - s->first_point);
        int li = drawing_doc_layer_index_(s_pg_src, s->layer_id);
        if (li < 0 || !PG_DOC.layers[li].visible)
            continue;                       /* hidden layers stay saved, not drawn */
        float pad = s->size_wu + 1.0f;
        for (int pi = 0; pi < s_count; pi++) {
            const q2dr_point_t *p = &PG_DOC.points[s->first_point + pi];
            if (p->bsp_face < 0 || p->bsp_face >= nfaces)
                continue;
            bounds_t *b = &bb[p->bsp_face];
            if (s->tool == Q2DR_TOOL_CONTOUR_FILL) {
                /* A contour claims every eligible face its shape covers, in
                 * that face's own frame.  The rasterizer walks the same set
                 * through the same helpers, so a face can never be painted
                 * without pages or given pages it never paints. */
                const q2px_surface_topology_t *tp = Q2PX_SurfaceTopology_Get();
                int rgi = -1;
                for (int q = 0; q < PG_DOC.num_regions; q++)
                    if (PG_DOC.regions[q].id == s->region_id)
                        rgi = q;
                if (!tp || rgi < 0) {
                    allocation_incomplete = true;
                    s_pg_reason = "a contour fill has no region";
                    continue;
                }
                const q2dr_region_t *rg = &PG_DOC.regions[rgi];
                q2dr_frame_t fr;
                if (!drawing_region_frame_(rg, &fr, NULL)) {
                    allocation_incomplete = true;
                    s_pg_reason = "a contour region has no surface";
                    continue;
                }
                /* World bounds of the loops, once. */
                vec3_t wmin, wmax;
                bool any = false;
                for (int li2 = 0; li2 < rg->num_loops; li2++) {
                    const q2dr_loop_t *lp = &PG_DOC.loops[rg->first_loop + li2];
                    for (int k2 = 0; k2 < lp->num_points; k2++) {
                        const q2dr_uv_t *uv =
                            &PG_DOC.region_points[lp->first_point + k2];
                        vec3_t wp;
                        drawing_frame_world_(&fr, uv->u, uv->v, wp);
                        if (!any) {
                            VectorCopy(wp, wmin);
                            VectorCopy(wp, wmax);
                            any = true;
                        } else {
                            for (int c = 0; c < 3; c++) {
                                if (wp[c] < wmin[c]) wmin[c] = wp[c];
                                if (wp[c] > wmax[c]) wmax[c] = wp[c];
                            }
                        }
                    }
                }
                float g_lo_u2 = 0, g_hi_u2 = 0, g_lo_v2 = 0, g_hi_v2 = 0;
                for (int li2 = 0, seen2 = 0; li2 < rg->num_loops; li2++) {
                    const q2dr_loop_t *lp = &PG_DOC.loops[rg->first_loop + li2];
                    for (int k2 = 0; k2 < lp->num_points; k2++, seen2++) {
                        const q2dr_uv_t *uv =
                            &PG_DOC.region_points[lp->first_point + k2];
                        if (!seen2) {
                            g_lo_u2 = g_hi_u2 = uv->u;
                            g_lo_v2 = g_hi_v2 = uv->v;
                        } else {
                            if (uv->u < g_lo_u2) g_lo_u2 = uv->u;
                            if (uv->u > g_hi_u2) g_hi_u2 = uv->u;
                            if (uv->v < g_lo_v2) g_lo_v2 = uv->v;
                            if (uv->v > g_hi_v2) g_hi_v2 = uv->v;
                        }
                    }
                }
                q2dr_unroll_t un3;
                int rtf = drawing_topo_face_of_bsp_(tp, rg->bsp_face);
                bool have_set = any && rtf >= 0
                    && drawing_unroll_build_(tp, rtf, &un3);
                for (int t2 = 0; have_set && t2 < tp->num_faces; t2++) {
                    int bspf = tp->faces[t2].bsp_face_index;
                    float f0u, f0v, f1u, f1v;
                    if (bspf < 0 || bspf >= nfaces)
                        continue;
                    if (!drawing_unroll_face_overlaps_(tp, &un3, t2,
                                                       g_lo_u2, g_hi_u2,
                                                       g_lo_v2, g_hi_v2))
                        continue;
                    if (!Q2PX_SurfaceTopology_FaceExtentUV(tp, t2, &f0u, &f0v,
                                                           &f1u, &f1v))
                        continue;
                    bounds_t *fb = &bb[bspf];
                    int lu2 = (int)floorf(f0u / Q2DR_PAGE_WORLD);
                    int hu2 = (int)floorf(f1u / Q2DR_PAGE_WORLD);
                    int lv2 = (int)floorf(f0v / Q2DR_PAGE_WORLD);
                    int hv2 = (int)floorf(f1v / Q2DR_PAGE_WORLD);
                    if (!fb->any) {
                        fb->lo_u = lu2; fb->hi_u = hu2;
                        fb->lo_v = lv2; fb->hi_v = hv2;
                        fb->any = true;
                    } else {
                        if (lu2 < fb->lo_u) fb->lo_u = lu2;
                        if (hu2 > fb->hi_u) fb->hi_u = hu2;
                        if (lv2 < fb->lo_v) fb->lo_v = lv2;
                        if (hv2 > fb->hi_v) fb->hi_v = hv2;
                    }
                }
                if (have_set)
                    drawing_unroll_free_(&un3);
                continue;
            }
            if (s->tool == Q2DR_TOOL_FILL) {
                /* A pour covers whole FACES - and below full hardness the
                 * whole coplanar group - so every face of the set claims its
                 * own in-plane extent rather than a brush footprint. */
                const q2px_surface_topology_t *tp = Q2PX_SurfaceTopology_Get();
                int tf = drawing_topo_face_of_bsp_(tp, p->bsp_face);
                if (tp && tf >= 0) {
                    q2dr_fill_set_t set;
                    bool complete = drawing_fill_set_(tp, tf, s->hardness, &set);
                    if (!complete) {
                        allocation_incomplete = true;
                        s_pg_reason = "the complete fill group could not be acquired";
                    }
                    for (int q = 0; complete && q < set.count; q++) {
                        int bspf = tp->faces[set.faces[q]].bsp_face_index;
                        float f0u, f0v, f1u, f1v;
                        if (bspf < 0 || bspf >= nfaces) {
                            allocation_incomplete = true;
                            s_pg_reason = "a fill group contains an invalid BSP face";
                            continue;
                        }
                        if (!Q2PX_SurfaceTopology_FaceExtentUV(tp, set.faces[q], &f0u,
                                                               &f0v, &f1u, &f1v)) {
                            allocation_incomplete = true;
                            s_pg_reason = "a fill face extent could not be acquired";
                            continue;
                        }
                        bounds_t *fb = &bb[bspf];
                        int lu2 = (int)floorf((f0u - pad) / Q2DR_PAGE_WORLD);
                        int hu2 = (int)floorf((f1u + pad) / Q2DR_PAGE_WORLD);
                        int lv2 = (int)floorf((f0v - pad) / Q2DR_PAGE_WORLD);
                        int hv2 = (int)floorf((f1v + pad) / Q2DR_PAGE_WORLD);
                        if (!fb->any) {
                            fb->lo_u = lu2; fb->hi_u = hu2;
                            fb->lo_v = lv2; fb->hi_v = hv2;
                            fb->any = true;
                        } else {
                            if (lu2 < fb->lo_u) fb->lo_u = lu2;
                            if (hu2 > fb->hi_u) fb->hi_u = hu2;
                            if (lv2 < fb->lo_v) fb->lo_v = lv2;
                            if (hv2 > fb->hi_v) fb->hi_v = hv2;
                        }
                    }
                    int fill_count = complete ? set.count : 0;
                    if (complete)
                        drawing_fill_set_free_(&set);
                    if (fill_count > 0)
                        continue;
                } else {
                    allocation_incomplete = true;
                    s_pg_reason = "the fill target has no topology face";
                }
            }
            int lu = (int)floorf((p->u - pad) / Q2DR_PAGE_WORLD);
            int hu = (int)floorf((p->u + pad) / Q2DR_PAGE_WORLD);
            int lv = (int)floorf((p->v - pad) / Q2DR_PAGE_WORLD);
            int hv = (int)floorf((p->v + pad) / Q2DR_PAGE_WORLD);
            if (!b->any) {
                b->lo_u = lu; b->hi_u = hu; b->lo_v = lv; b->hi_v = hv;
                b->any = true;
            } else {
                if (lu < b->lo_u) b->lo_u = lu;
                if (hu > b->hi_u) b->hi_u = hu;
                if (lv < b->lo_v) b->lo_v = lv;
                if (hv > b->hi_v) b->hi_v = hv;
            }
        }
    }

    s_pg_us_alloc = (unsigned)(Sys_Microseconds() - t_full0);
    /* Pass 2 — allocate contiguous blocks inside the page budget.
     *
     * The budget is the SMALLER of our own memory bound and what this GPU's
     * array texture can hold.  Building past the hardware limit made the
     * upload fail closed - the drawing was simply invisible - while the CPU
     * went on rebuilding every page of it. */
    int budget = Q2DR_MAX_PAGES;
    {
        int gpu = R_AvfxSurfaceDrawing_MaxResidentLayers();
        if (gpu > 0 && gpu < budget)
            budget = gpu;
    }
    int layers = 0;
    for (int f = 0; f < nfaces; f++) {
        if (!bb[f].any)
            continue;
        int tu = bb[f].hi_u - bb[f].lo_u + 1;
        int tv = bb[f].hi_v - bb[f].lo_v + 1;
        if (tu < 1 || tv < 1 || tu > Q2DR_MAX_TILES || tv > Q2DR_MAX_TILES) {
            s_pg_reason = "a face's painted area is out of range";
            allocation_incomplete = true;
            continue;
        }
        int need = tu * tv;
        /* One face may not eat the whole budget.  A pour on a large face can
         * ask for more pages than exist, and STOPPING there left the entire
         * document with zero pages - the whole drawing vanished.  Skip the
         * face that does not fit, keep allocating the rest, and say so. */
        if (need > budget / 4) {
            s_pg_reason = "a painted face is too large for the page budget";
            allocation_incomplete = true;
            continue;
        }
        if (layers + need > budget) {
            /* Bounded residency: report it truthfully instead of silently
             * hiding far drawings.  The vector data keeps full precision. */
            s_pg_reason = "page budget reached; some faces are not resident";
            allocation_incomplete = true;
            continue;
        }
        s_pg_faces[f].base_layer = layers;
        s_pg_faces[f].tiles_u = tu;
        s_pg_faces[f].tiles_v = tv;
        s_pg_faces[f].origin_u = bb[f].lo_u;
        s_pg_faces[f].origin_v = bb[f].lo_v;
        layers += need;
    }

    /* A NEW interactive pour is atomic.  The existing load path may publish a
     * truthful degraded residency for an old over-budget document, but a click
     * may not commit a vector stroke whose complete visible result was skipped
     * or partially allocated.  Its caller cancels the in-flight stroke and
     * rebuilds the previous immutable document. */
    if (strict_fill && allocation_incomplete) {
        dr_pg_free_(bb);
        drawing_pages_free_();
        return false;
    }

    if (layers <= 0) {
        dr_pg_free_(bb);
        drawing_pages_free_();
        return false;
    }

    /* --- the animated bundle -------------------------------------------
     * A document with no effect group allocates NOTHING here and follows the
     * accepted static path byte for byte; that equality is a release gate. */
    s_pg_base_layers = layers;
    s_pg_bundle_baked = drawing_bundle_wanted_();
    s_pg_bundle_failed = false;
    if (PG_DOC.num_effects > 0 && s_pg_bundle_baked) {
        uint32_t *face_group = dr_pg_calloc_(sizeof(uint32_t) * (size_t)nfaces);
        s_pg_tile_group = dr_pg_calloc_(sizeof(*s_pg_tile_group) * (size_t)layers);
        s_pg_tile_aux   = dr_pg_alloc_(sizeof(*s_pg_tile_aux) * (size_t)layers);
        if (!face_group || !s_pg_tile_group || !s_pg_tile_aux) {
            if (face_group) dr_pg_free_(face_group);
            if (s_pg_tile_group) { dr_pg_free_(s_pg_tile_group); s_pg_tile_group = NULL; }
            if (s_pg_tile_aux) { dr_pg_free_(s_pg_tile_aux); s_pg_tile_aux = NULL; }
        } else {
            for (int i = 0; i < layers; i++)
                s_pg_tile_aux[i] = -1;
            drawing_mark_face_groups_(total_strokes, nfaces, face_group);

            /* ONE ANIMATED GRID PER SURFACE.
             *
             * The deformation displaces the LOOKUP, so a pixel near a seam
             * reads ink that lives on the neighbouring face.  While every face
             * owned its own animated block that read fell outside the block and
             * came back empty: measured on the PO's flag, 7.0% of its texels
             * over one period - the slits he reported.  So the animated pair
             * belongs to the whole connected coplanar group, addressed in
             * absolute tile coordinates, and every face of the surface reads
             * and writes the same pages. */
            const q2px_surface_topology_t *tp = Q2PX_SurfaceTopology_Get();
            int ng = (tp && tp->num_groups > 0) ? tp->num_groups : 0;
            int *g_lo_u = NULL, *g_hi_u = NULL, *g_lo_v = NULL, *g_hi_v = NULL;
            int *g_base = NULL, *bsp_group = NULL;
            int8_t *g_any = NULL;
            if (ng > 0) {
                g_lo_u = dr_pg_alloc_(sizeof(int) * (size_t)ng);
                g_hi_u = dr_pg_alloc_(sizeof(int) * (size_t)ng);
                g_lo_v = dr_pg_alloc_(sizeof(int) * (size_t)ng);
                g_hi_v = dr_pg_alloc_(sizeof(int) * (size_t)ng);
                g_base = dr_pg_alloc_(sizeof(int) * (size_t)ng);
                g_any  = dr_pg_calloc_(sizeof(int8_t) * (size_t)ng);
                bsp_group = dr_pg_alloc_(sizeof(int) * (size_t)nfaces);
                if (!g_lo_u || !g_hi_u || !g_lo_v || !g_hi_v || !g_base
                    || !g_any || !bsp_group) {
                    ng = 0;                 /* per-face grids, as before */
                } else {
                    for (int i = 0; i < ng; i++)
                        g_base[i] = -1;
                    for (int i = 0; i < nfaces; i++)
                        bsp_group[i] = -1;
                    for (int t = 0; t < tp->num_faces; t++) {
                        int bf = tp->faces[t].bsp_face_index;
                        if (bf >= 0 && bf < nfaces)
                            bsp_group[bf] = tp->faces[t].group;
                    }
                }
            }
            /* Pass A — the union rect of each surface, over its painted and
             * tagged faces only. */
            for (int f = 0; ng > 0 && f < nfaces; f++) {
                const r_avfx_drawing_face_t *rec = &s_pg_faces[f];
                if (!face_group[f] || rec->base_layer < 0)
                    continue;
                int g = bsp_group[f];
                if (g < 0 || g >= ng)
                    continue;
                int lo_u = rec->origin_u, hi_u = rec->origin_u + rec->tiles_u - 1;
                int lo_v = rec->origin_v, hi_v = rec->origin_v + rec->tiles_v - 1;
                if (!g_any[g]) {
                    g_any[g] = 1;
                    g_lo_u[g] = lo_u; g_hi_u[g] = hi_u;
                    g_lo_v[g] = lo_v; g_hi_v[g] = hi_v;
                } else {
                    if (lo_u < g_lo_u[g]) g_lo_u[g] = lo_u;
                    if (hi_u > g_hi_u[g]) g_hi_u[g] = hi_u;
                    if (lo_v < g_lo_v[g]) g_lo_v[g] = lo_v;
                    if (hi_v > g_hi_v[g]) g_hi_v[g] = hi_v;
                }
            }
            /* Pass B — what the whole bundle costs. */
            int animated_tiles = 0;
            for (int g = 0; g < ng; g++) {
                if (!g_any[g])
                    continue;
                int tu = g_hi_u[g] - g_lo_u[g] + 1;
                int tv = g_hi_v[g] - g_lo_v[g] + 1;
                if (tu < 1 || tv < 1 || tu > Q2DR_MAX_TILES
                    || tv > Q2DR_MAX_TILES || tu * tv > budget / 4) {
                    /* A surface whose painted areas lie far apart would ask for
                     * the empty middle as well.  Say so and fall back to
                     * per-face grids there: seams instead of no animation. */
                    s_pg_reason = "an animated surface is too large for one grid";
                    g_any[g] = 0;
                    continue;
                }
                animated_tiles += tu * tv;
            }
            for (int f = 0; f < nfaces; f++) {
                const r_avfx_drawing_face_t *rec = &s_pg_faces[f];
                if (!face_group[f] || rec->base_layer < 0)
                    continue;
                int g = (ng > 0) ? bsp_group[f] : -1;
                if (g >= 0 && g < ng && g_any[g])
                    continue;               /* covered by its surface grid */
                animated_tiles += rec->tiles_u * rec->tiles_v;
            }
            if (animated_tiles > 0
                && layers + animated_tiles * 2 <= budget) {
                int next = layers;
                for (int g = 0; g < ng; g++) {
                    if (!g_any[g])
                        continue;
                    g_base[g] = next;
                    next += (g_hi_u[g] - g_lo_u[g] + 1)
                          * (g_hi_v[g] - g_lo_v[g] + 1) * 2;
                }
                for (int f = 0; f < nfaces; f++) {
                    const r_avfx_drawing_face_t *rec = &s_pg_faces[f];
                    if (!face_group[f] || rec->base_layer < 0)
                        continue;
                    int n = rec->tiles_u * rec->tiles_v;
                    int g = (ng > 0) ? bsp_group[f] : -1;
                    if (g >= 0 && g < ng && g_any[g]) {
                        s_pg_faces[f].aux_layer   = g_base[g];
                        s_pg_faces[f].aux_origin_u = g_lo_u[g];
                        s_pg_faces[f].aux_origin_v = g_lo_v[g];
                        s_pg_faces[f].aux_tiles_u = g_hi_u[g] - g_lo_u[g] + 1;
                        s_pg_faces[f].aux_tiles_v = g_hi_v[g] - g_lo_v[g] + 1;
                    } else {
                        s_pg_faces[f].aux_layer   = next;
                        s_pg_faces[f].aux_origin_u = rec->origin_u;
                        s_pg_faces[f].aux_origin_v = rec->origin_v;
                        s_pg_faces[f].aux_tiles_u = rec->tiles_u;
                        s_pg_faces[f].aux_tiles_v = rec->tiles_v;
                        next += n * 2;
                    }
                    s_pg_faces[f].effect_index = drawing_doc_fx_index_(s_pg_src, face_group[f]);
                    for (int t = 0; t < n; t++) {
                        int au = rec->origin_u + (t % rec->tiles_u)
                               - s_pg_faces[f].aux_origin_u;
                        int av = rec->origin_v + (t / rec->tiles_u)
                               - s_pg_faces[f].aux_origin_v;
                        s_pg_tile_group[rec->base_layer + t] = face_group[f];
                        s_pg_tile_aux[rec->base_layer + t] =
                            s_pg_faces[f].aux_layer
                            + (av * s_pg_faces[f].aux_tiles_u + au) * 2;
                    }
                }
                s_pg_num_aux = animated_tiles;
                layers = next;
                /* The effect table travels WITH the pages, so a receiver can
                 * never read parameters from one revision and pixels from
                 * another. */
                s_pg_effects = dr_pg_calloc_(sizeof(*s_pg_effects)
                                         * (size_t)PG_DOC.num_effects);
                if (s_pg_effects) {
                    for (int i = 0; i < PG_DOC.num_effects; i++) {
                        const q2dr_effect_t *e = &PG_DOC.effects[i];
                        s_pg_effects[i].flags       = e->flags;
                        s_pg_effects[i].blink_hz    = e->blink_hz;
                        s_pg_effects[i].blink_depth = e->blink_depth;
                        s_pg_effects[i].deform_hz   = e->deform_hz;
                        s_pg_effects[i].deform_wu   = e->deform_wu;
                        s_pg_effects[i].phase_seed  = e->phase_seed;
                    }
                    s_pg_num_effects = PG_DOC.num_effects;
                }
            } else if (animated_tiles > 0) {
                /* Truthful degradation: the document keeps its composed base
                 * pages and simply does not animate, rather than losing paint.
                 * It is recorded as a FAILURE, not as "built": the frame must
                 * be able to tell "nothing to animate" from "could not". */
                s_pg_reason = "page budget reached; animation is not resident";
                s_pg_bundle_failed = true;
                allocation_incomplete = true;
                dr_pg_free_(s_pg_tile_group); s_pg_tile_group = NULL;
                dr_pg_free_(s_pg_tile_aux);   s_pg_tile_aux = NULL;
            }
            if (g_lo_u) dr_pg_free_(g_lo_u);
            if (g_hi_u) dr_pg_free_(g_hi_u);
            if (g_lo_v) dr_pg_free_(g_lo_v);
            if (g_hi_v) dr_pg_free_(g_hi_v);
            if (g_base) dr_pg_free_(g_base);
            if (g_any) dr_pg_free_(g_any);
            if (bsp_group) dr_pg_free_(bsp_group);
            dr_pg_free_(face_group);
        }
    }

    s_pg_pixels = dr_pg_calloc_((size_t)layers * Q2DR_PAGE_BYTES);
    s_pg_cov    = dr_pg_calloc_((size_t)layers * Q2DR_PAGE_DIM * Q2DR_PAGE_DIM);
    s_pg_cov_stroke = -1;
    s_pg_cov_touched = 0;
    s_pg_layers = layers;

    /* Pass 3 — rasterize in document order, so an eraser really erases what was
     * committed before it and the result is reproducible after a reload. */
    uint64_t t_stamp0 = Sys_Microseconds();
    s_pg_fill_faces = 0;
    s_pg_pass = Q2DR_PASS_ALL;
    drawing_raster_strokes_(total_strokes, nfaces, layers);
    s_pg_us_stamp = (unsigned)(Sys_Microseconds() - t_stamp0);
    uint64_t t_aux0 = Sys_Microseconds();
    if (s_pg_num_aux > 0) {
        /* The SAME pass over the SAME geometry, twice more: the animated run
         * of each face and everything under it.  Reusing the one stamping path
         * is what stops an animated document drifting away from the static
         * image it must fall back to. */
        s_pg_cov_stroke = -1;
        s_pg_pass = Q2DR_PASS_ANIMATED;
        drawing_raster_strokes_(total_strokes, nfaces, layers);
        s_pg_cov_stroke = -1;
        s_pg_pass = Q2DR_PASS_STATIC;
        drawing_raster_strokes_(total_strokes, nfaces, layers);
        s_pg_pass = Q2DR_PASS_ALL;
    }
    s_pg_us_aux = (unsigned)(Sys_Microseconds() - t_aux0);

    dr_pg_free_(bb);
    /* Only the pages that actually carry ink go to the GPU. */
    uint64_t t_comp0 = Sys_Microseconds();
    layers = drawing_pages_compact_(layers);
    s_pg_us_compact = (unsigned)(Sys_Microseconds() - t_comp0);
    s_pg_layers = layers;
    if (s_pg_num_aux > 0 && !s_pg_tile_aux)
        s_pg_base_layers = layers;         /* the layout was repacked */
    s_pg_revision = PG_DOC.revision;
    s_pg_points_done = PG_DOC.num_points;
    {
        /* Layout identity over the face records: while a growing stroke stays
         * inside its existing pages the renderer may sub-image only the dirty
         * layers; the moment bounds grow, the key changes and it rebuilds. */
        uint32_t k = 2166136261u;
        const uint8_t *pb = (const uint8_t *)s_pg_faces;
        size_t nb = sizeof(*s_pg_faces) * (size_t)nfaces;
        for (size_t i = 0; i < nb; i++) { k ^= pb[i]; k *= 16777619u; }
        k ^= (uint32_t)layers;
        s_pg_layout_key = k ? k : 1u;
    }
    if (live)
        s_pg_preview_seq++;
    /* A FULL pass always demands a full GPU update: it just rebuilt every page,
     * so a dirty list from it would be a lie and the renderer would upload only
     * part of the new image. */
    s_pg_num_dirty = -1;

    /* What is now baked into the pixels: the whole document plus, if a stroke
     * is in flight, its points so far.  The append path below extends exactly
     * this. */
    s_pg_baked_revision = PG_DOC.revision;
    s_pg_baked_strokes  = PG_DOC.num_strokes;
    s_pg_baked_points   = PG_DOC.num_points;
    s_pg_full_rebuilds++;
    s_pg_last_full_us = (unsigned)(Sys_Microseconds() - t_full0);
    s_pg_valid = true;
    return true;
}

/* Append-only incremental raster.
 *
 * Valid when the document has only GROWN at its end since the last bake: the
 * live stroke gained points, or a stroke was committed without changing any
 * pixel.  Anything that can change an already-drawn pixel — undo, clear,
 * visibility, order, opacity, a new layer — moves the revision in a way this
 * refuses, and the caller falls back to the full pass.
 *
 * Cost is proportional to the NEW points, not to the document. */
static bool drawing_raster_append_(void)
{
    if (!s_pg_valid || !s_pg_pixels || !s_pg_faces || s_pg_layers <= 0)
        return false;
    /* The append path writes the composed base image only.  If the bundle is
     * supposed to be there (or supposed to be gone) it cannot express that,
     * so it declines and the full pass rebuilds. */
    if (s_pg_bundle_baked != drawing_bundle_wanted_())
        return false;
    if (s_pg_bundle_baked && s_pg_num_aux > 0)
        return false;                      /* the animated planes must follow */
    if (s_pg_src != &s_dr.doc)
        return false;                      /* an append is a LIVE-document path */
    if (PG_DOC.num_points < s_pg_baked_points)
        return false;                      /* points went away: not an append */
    if (PG_DOC.num_strokes < s_pg_baked_strokes)
        return false;

    /* A COMMIT adds exactly one stroke record over points that are already
     * baked, so the pixels cannot differ: re-base and do no work at all.
     * Equal point COUNT alone is not enough — points can be removed and
     * replaced at the same count, and those are different pixels. */
    if (PG_DOC.num_points == s_pg_baked_points
        && PG_DOC.num_strokes == s_pg_baked_strokes + 1) {
        s_pg_baked_revision = PG_DOC.revision;
        s_pg_baked_strokes  = PG_DOC.num_strokes;
        s_pg_revision       = PG_DOC.revision;
        s_pg_points_done    = PG_DOC.num_points;
        s_pg_num_dirty      = 0;           /* nothing changed on the GPU either */
        return true;
    }

    /* Only an in-flight stroke may extend the point array. */
    if (!s_stroke_active || PG_DOC.num_strokes != s_pg_baked_strokes)
        return false;
    const q2dr_stroke_t *s = &PG_DOC.strokes[PG_DOC.num_strokes];
    if (s->first_point > s_pg_baked_points)
        return false;
    /* A fill changes the residency and pixels of a whole topology group.  It
     * can never use the brush append path: doing so would turn the click into
     * one small stamp and, worse, bypass the complete-raster atomic preflight. */
    if (s->tool == Q2DR_TOOL_FILL)
        return false;

    int li = drawing_doc_layer_index_(s_pg_src, s->layer_id);
    if (li < 0 || !PG_DOC.layers[li].visible)
        return false;
    float layer_alpha = PG_DOC.layers[li].opacity * PG_DOC.opacity;
    if (layer_alpha <= 0.0f)
        return false;
    float radius = s->size_wu * ((float)Q2DR_PAGE_DIM / Q2DR_PAGE_WORLD);
    if (radius < 0.5f) radius = 0.5f;

    uint64_t t0 = Sys_Microseconds();
    /* The in-flight stroke keeps the coverage plane between frames; that is what
     * makes the appended segments composite as one mask at its opacity. */
    if (!s_pg_cov)
        return false;
    if (s_pg_cov_stroke != PG_DOC.num_strokes)
        return false;                    /* a different stroke owns the plane */
    s_pg_num_dirty = 0;
    /* Redo the last baked segment as well: it was stamped with b == a (an end
     * cap) and now has a real successor, so the join must be drawn. */
    int from = s_pg_baked_points - 1;
    if (from < s->first_point)
        from = s->first_point;
    for (int i = from; i < PG_DOC.num_points; i++) {
        const q2dr_point_t *a = &PG_DOC.points[i];
        const q2dr_point_t *b = (i + 1 < PG_DOC.num_points)
                              ? &PG_DOC.points[i + 1] : a;
        if (!drawing_stamp_segment_(s, a, b, radius, layer_alpha, true))
            return false;                  /* needs pages we do not have */
    }

    s_pg_baked_points = PG_DOC.num_points;
    s_pg_revision     = PG_DOC.revision;
    s_pg_points_done  = PG_DOC.num_points;
    s_pg_preview_seq++;
    s_pg_incremental++;
    s_pg_last_inc_us = (unsigned)(Sys_Microseconds() - t0);
    return true;
}

/* The one entry point the frame uses: append if the change was an append,
 * rebuild otherwise. */
/* ================================================================== */
/* Background page build                                              */
/* ================================================================== */
/*
 * A map load must never wait for a drawing.  The PO's q2dm3 document costs
 * ~2 seconds of pure texel compositing (measured: 10473 face-fills), and paying
 * that on the client thread is a black screen at spawn — "кто это будет
 * пользоваться" is a fair question.
 *
 * So a FULL rebuild runs on the async worker whenever the editor is CLOSED,
 * which is exactly the map-load case.  While it runs the client publishes what
 * it already had (nothing, on a fresh map) and the world is playable; the
 * drawing appears when its pages are ready.
 *
 * The protocol is deliberately small rather than clever:
 *
 *   - only ONE job exists at a time;
 *   - while it runs the client does not raster, does not publish and does not
 *     touch the document.  Every path that could is preceded by the barrier;
 *   - opening the editor barriers first, so every interactive rebuild is the
 *     ordinary synchronous one the player is watching anyway;
 *   - a map or mod change barriers before the topology and the document die.
 */
typedef struct {
    atomic_bool   worker_done;      /* release in the worker, acquire in waiters */
    atomic_bool   cancel;           /* the barrier's stop request */
    int           test_delay_ms;    /* harness pause, latched at queue time */
    bool          ok;
    uint32_t      generation;      /* the document generation it was built for */
    uint32_t      revision;
    /* A rebuild started from an OPEN editor reads a SNAPSHOT: the player keeps
     * editing and a worker may not follow a document that moves under it. */
    bool          has_snap;
    q2dr_doc_t    snap;
    /* THE JOB OWNS ITS OUTPUT.  It builds into this set and never touches the
     * published one, so the picture the renderer is showing simply STAYS
     * shown for the length of the rebuild - no hand-off, no revoke, nothing
     * for a worker to free under the driver.  Adoption is a main-thread
     * value swap, gated on exact generation + revision. */
    q2dr_pages_t  out;
} q2dr_raster_job_t;

static q2dr_raster_job_t *s_raster_job;
static bool               s_raster_adopt_pending;

static void drawing_raster_work_cb_(void *arg)
{
    q2dr_raster_job_t *job = arg;

    s_dr_worker_ctx = true;
    s_pg_src = job->has_snap ? &job->snap : &s_dr.doc;
    /* A snapshot has no in-flight stroke; the live document's one is still the
     * main thread's and may be growing right now. */
    s_pg_src_live = job->has_snap ? false : s_stroke_active;
    s_bd_cancel = &job->cancel;
    drawing_test_delay_(job->test_delay_ms);
    s_pg = &job->out;                  /* the job's OWN set - never the published one */
    job->ok = drawing_raster_full_();
    s_pg = &s_pg_pub;
    s_bd_cancel = NULL;
    s_pg_src = &s_dr.doc;
    s_pg_src_live = false;
    s_dr_worker_ctx = false;
    atomic_store_explicit(&job->worker_done, true, memory_order_release);
}

/* Free a job-owned set without disturbing the build target. */
static void drawing_pages_discard_(q2dr_pages_t *set)
{
    q2dr_pages_t *bt = s_pg;

    s_pg = set;
    drawing_pages_free_();
    s_pg = bt;
}

static void drawing_raster_done_cb_(void *arg)
{
    q2dr_raster_job_t *job = arg;

    if (job == s_raster_job)
        s_raster_job = NULL;
    /* ADOPTION IS GATED ON EXACT IDENTITY.  A build whose document moved on
     * while it ran describes pages that are no longer true; adopting it -
     * even for one frame - would show the player a stale picture.  It is
     * freed here, the published set is untouched, and the frame's own
     * "pages do not match the document" condition starts the next build
     * (Codex blocker 4). */
    if (job->ok
        && job->generation == s_dr.doc_generation
        && job->revision == s_dr.doc.revision
        && job->out.valid) {
        drawing_pages_free_();             /* the OLD published set */
        s_pg_pub = job->out;
        memset(&job->out, 0, sizeof(job->out));
        /* the touch list is the WORKER's thread-local scratch */
        s_pg_pub.cov_stroke = -1;
        s_pg_pub.cov_touched = -1;
        s_raster_adopt_pending = true;     /* publish on this frame */
    } else {
        drawing_pages_discard_(&job->out);
    }
    if (job->has_snap)
        drawing_doc_free_(&job->snap);
    Z_Free(job);
}

/* Wait for an in-flight page build.  Bounded, like the save barrier: a wedged
 * worker must not hang the client, and a disowned job writes only into page
 * state that the caller is about to discard anyway. */
#define Q2DR_RASTER_BARRIER_MS 8000

/* A full rebuild slower than this goes to the worker even while the editor is
 * open.  Below it the hand-off (snapshot + a second page set) costs more than
 * the pass itself, and an inline rebuild keeps the preview exact. */
#define Q2DR_BG_REBUILD_US     40000

static void drawing_raster_barrier_(void)
{
    q2dr_raster_job_t *job = s_raster_job;
    unsigned t0;

    if (!job) {
        if (s_raster_adopt_pending)
            Com_CompleteAsyncWork();
        return;
    }
    t0 = Sys_Milliseconds();
    while (!atomic_load_explicit(&job->worker_done, memory_order_acquire)) {
        if (Sys_Milliseconds() - t0 >= Q2DR_RASTER_BARRIER_MS) {
            /* NEVER disown: the worker reads the document and the topology,
             * and the caller is about to destroy them.  Ask it to stop and
             * KEEP WAITING - the build polls the flag at every coarse step,
             * so the join is prompt; the warning is for the log, not an
             * excuse to walk away (Codex blocker 3). */
            if (!atomic_load_explicit(&job->cancel, memory_order_relaxed)) {
                Com_WPrintf("AVFX drawing: the page build is still running "
                            "after %u ms; cancelling and joining.\n",
                            (unsigned)Q2DR_RASTER_BARRIER_MS);
                atomic_store_explicit(&job->cancel, true,
                                      memory_order_release);
            }
        }
        Sys_Sleep(1);
    }
    Com_CompleteAsyncWork();
}

static bool drawing_raster_in_flight_(void)
{
    return s_raster_job != NULL;
}

/* Start a background build, or say that this one has to be synchronous. */
static bool drawing_raster_background_(void)
{
    q2dr_raster_job_t *job;

    if (s_raster_job)
        return false;                  /* one build at a time */
    if (s_dr.editor_open) {
        /* WITH THE EDITOR OPEN the rebuild still goes to the worker - a full
         * pass on the PO's q2dm1 document is 845.9 ms and he is holding the
         * mouse - but only when it is worth the swap: a small document rebuilds
         * faster than the hand-off costs, and doing it inline keeps the preview
         * exact.  The threshold is the LAST measured full pass, not a guess. */
        if (s_pg_last_full_us < Q2DR_BG_REBUILD_US)
            return false;
    }
    job = Z_Mallocz(sizeof(*job));
    if (!job)
        return false;
    if (s_dr.editor_open) {
        /* The document keeps changing under an open editor: the worker gets a
         * copy, and the result is discarded if the document moved on. */
        if (!drawing_snapshot_doc_(&job->snap, &s_dr.doc)) {
            Z_Free(job);
            return false;
        }
        job->has_snap = true;
    }
    /* The published set is NOT revoked and NOT handed anywhere: the job owns
     * its own output set, so the renderer keeps showing exactly what it was
     * showing until adoption swaps in the finished build. */
    job->generation = s_dr.doc_generation;
    job->revision = s_dr.doc.revision;
    job->test_delay_ms = s_bd_test_delay_ms;
    s_raster_job = job;

    asyncwork_t work = {
        .work_cb = drawing_raster_work_cb_,
        .done_cb = drawing_raster_done_cb_,
        .cb_arg = job,
    };
    Com_QueueAsyncWork(&work);
    return true;
}

static bool drawing_rasterize_(void)
{
    /* The worker owns the page state while it runs.  Waiting here is what keeps
     * every caller's answer truthful - an atomic fill has to know whether its
     * result is really resident - and it costs the REMAINDER of a rebuild, not
     * the whole of it. */
    if (drawing_raster_in_flight_())
        drawing_raster_barrier_();
    s_pg_src = &s_dr.doc;
    s_pg_src_live = s_stroke_active;
    if (drawing_raster_append_())
        return true;
    return drawing_raster_full_();
}

/* Commit a one-click fill only after the complete prospective raster exists.
 * On failure the vector stroke is cancelled, the prior raster is rebuilt and
 * every persistent/document transaction field remains unchanged. */
static bool drawing_fill_commit_(void)
{
    const char *reason;

    if (!s_stroke_active)
        return false;
    if (drawing_rasterize_()) {
        drawing_stroke_commit_();
        s_dr.edit_reason = NULL;
        s_dr.edit_reason_until_ms = 0;
        return true;
    }

    reason = s_pg_reason ? s_pg_reason : "the complete fill could not be rasterized";
    drawing_stroke_cancel_();
    /* Restore the exact derived image of the unmodified document.  The reason
     * is static storage; keep it after the rebuild resets s_pg_reason. */
    (void)drawing_rasterize_();
    s_pg_reason = reason;
    s_dr.edit_reason = reason;
    s_dr.edit_reason_until_ms = cls.realtime + 6000u;
    Com_Printf("%s%s\n",
               L_("Drawing: fill rejected atomically — ",
                  "Рисование: заливка атомарно отклонена — "), reason);
    return false;
}

/* Publish the complete derived generation.  The renderer swaps atomically:
 * every receiver in a frame sees either the previous complete revision or this
 * one, never a mixture of offsets and pages. */
static void drawing_publish_pages_(void)
{
    /* The PUBLISHED instance, named explicitly: this runs every frame, also
     * while a background job is building into its own set, and it must never
     * follow the ambient build target there. */
    if (!s_pg_pub.valid) {
        R_AvfxSurfaceDrawing_Publish(NULL);
        return;
    }
    r_avfx_drawing_pages_t pub = {
        .revision   = s_pg_pub.revision,
        .preview_seq = s_pg_pub.preview_seq,
        .layout_key  = s_pg_pub.layout_key,
        .num_dirty   = s_pg_pub.num_dirty,
        .dirty       = s_pg_pub.dirty,
        .num_faces  = s_pg_pub.num_faces,
        .faces      = s_pg_pub.faces,
        .num_layers = s_pg_pub.layers,
        .pixels     = s_pg_pub.pixels,
        .num_effects = s_pg_pub.num_effects,
        .effects     = s_pg_pub.effects,
        /* Seconds, from the client's own frame clock.  Not the document
         * revision and not a cache key: presentation only. */
        .anim_time   = (float)cls.realtime * 0.001f,
    };
    R_AvfxSurfaceDrawing_Publish(&pub);
}

/* ================================================================== */
/* Input ownership — the release blocker                              */
/* ================================================================== */

/* THE barrier.  Every transition goes through here and nowhere else.
 *
 * IN_Activate() re-applies the grab decision, and the platform layer zeroes its
 * raw accumulator on that call — which is exactly what stops a delta collected
 * while the editor owned the cursor from being replayed as a one-frame camera
 * jump when the scene comes back.  Key_ClearStates() sends a key-up for every
 * held key, so no `+attack`, movement or paint action can survive a transition.
 *
 * Called on: editor open/close, Paint<->Navigate, console/menu/chat priority
 * change, focus loss / Alt-Tab, `vid_restart` and a WGL/EGL switch. */
static void drawing_input_barrier_(const char *reason)
{
    (void)reason;
    s_dr.painting = false;
    s_stroke_active = false;
    s_drag_active = false;
    /* Transient TOOLBOX state belongs here too.  A held slider makes the
     * motion handler return before it can paint, and nothing outside a
     * MOUSE1-up clears it — so a drag interrupted by Esc, a console toggle or
     * an Alt-Tab left the editor permanently unable to draw, which is exactly
     * what the PO hit on 2026-08-04 ("веду мышкой, ничего не рисуется").
     * Every latch that can swallow input is released at the barrier. */
    s_slider_act = 0;
    s_dropdown = 0;
    s_rename_active = false;
    s_stroke_has_last = false;
    s_dr.queued_motion = 0;
    s_dr.picks_this_frame = 0;
    Key_ClearStates();
    IN_Activate();
}

void CL_AvfxSurfaceDrawing_InputBarrier(const char *reason)
{
    if (!s_dr.initialized)
        return;
    drawing_input_barrier_(reason);
}

static void drawing_set_mode_(q2dr_mode_t mode)
{
    if (!s_dr.editor_open || s_dr.mode == mode)
        return;
    /* Finish or drop the in-flight stroke safely BEFORE the mode changes, so a
     * half stroke can never continue while the camera is moving. */
    if (s_stroke_active)
        drawing_stroke_commit_();
    s_dr.mode = mode;
    drawing_input_barrier_("drawing mode switch");
}

/* A refusal must be VISIBLE.  The editor is opened from a menu row, so a reason
 * printed only to the console lands behind the menu and the player just sees
 * "nothing happened" — which is exactly how this first failed. */
static void drawing_refuse_(const char *en, const char *ru)
{
    const char *msg = CL_MenuRussianDisplayEnabled() ? ru : en;
    /* Centre-print already echoes to the console; printing as well made every
     * refusal appear twice in the log. */
    SCR_CenterPrint(msg, false);
}

static bool drawing_editor_open_(void)
{
    /* The editor is about to own the document: every rebuild from here is the
     * synchronous one the player is watching, so no background build may be
     * in flight behind it. */
    drawing_raster_barrier_();
    if (s_dr.editor_open)
        return true;

    /* The editor ALWAYS opens ready to draw.  Brush size, shape and colour are
     * worth remembering between sessions; the ERASER is not — it is a mode you
     * step into for a moment, and restoring it means the player opens the
     * editor, drags across a wall and nothing happens.  That reads exactly like
     * a broken feature, and it did: it cost the PO four rounds. */
    s_dr.tool = Q2DR_TOOL_BRUSH;

    /* Leave the menu FIRST, before any gate can refuse.  The row is normally
     * clicked from a menu, and a refusal printed behind an open menu is
     * indistinguishable from "nothing happened" — which is exactly how this
     * failed its first test.  Either the editor appears, or the reason is on an
     * otherwise clear screen; the player never just stays in the menu. */
    if (cls.key_dest & KEY_MENU) {
        extern void UI_ForceMenuOff(void);
        UI_ForceMenuOff();
    }

    if (cls.state != ca_active || !cl.bsp) {
        drawing_refuse_("Drawing: an active map is required.",
                        "Рисование: нужна активная карта.");
        return false;
    }
    /* Name the EXACT control that is off.  "Drawing is off" is useless when the
     * player is looking at a Drawing menu that says Yes. */
    if (!CL_AVFX_MasterEnabled()) {
        drawing_refuse_("Drawing: AVFX is off (cl_avfx).",
                        "Рисование: выключен AVFX (cl_avfx).");
        return false;
    }
    if (!drawing_master_on_()) {
        drawing_refuse_("Drawing: the Drawing master is off.",
                        "Рисование: выключен мастер «Рисование».");
        return false;
    }
    if (!CL_AVFX_SurfaceMaterials_Configured()) {
        drawing_refuse_(
            "Drawing: the Surface materials master is off - turn it on one menu up.",
            "Рисование: выключен мастер «Материалы поверхностей» - включи его на уровень выше.");
        return false;
    }
    if (!drawing_resolve_identity_(&s_dr.id)) {
        drawing_refuse_("Drawing: the map could not be identified.",
                        "Рисование: карта не опознана.");
        return false;
    }
    if (!Q2PX_SurfaceTopology_Ensure(cl.bsp, "surface drawing editor")) {
        drawing_refuse_("Drawing: surface topology is unavailable.",
                        "Рисование: нет топологии поверхностей.");
        return false;
    }

    if (!s_dr.doc_loaded)
        drawing_load_();

    s_dr.editor_open = true;
    s_dr.mode = Q2DR_MODE_PAINT;      /* ALWAYS Paint on open, never Navigate */
    s_dr.cursor_x = r_config.width / 2;
    s_dr.cursor_y = r_config.height / 2;

    drawing_input_barrier_("drawing editor open");
    return true;
}

static void drawing_editor_close_(void)
{
    if (!s_dr.editor_open)
        return;
    if (s_stroke_active)
        drawing_stroke_commit_();
    s_dr.editor_open = false;
    s_dr.mode = Q2DR_MODE_PAINT;
    drawing_materials_session_reset_();
    if (s_dr.doc.dirty)
        drawing_request_save_("editor closed");
    drawing_input_barrier_("drawing editor close");
}

bool CL_AvfxSurfaceDrawing_OverlayActive(void)
{
    return s_dr.initialized && s_dr.editor_open;
}

int CL_AvfxSurfaceDrawing_ResidentPages(void)
{
    /* the PUBLISHED set: may be asked while a background build runs */
    return (s_dr.initialized && s_pg_pub.valid) ? s_pg_pub.layers : 0;
}

uint32_t CL_AvfxSurfaceDrawing_Revision(void)
{
    return s_dr.initialized ? s_dr.doc.revision : 0u;
}

/* Paint mode owns the mouse for its WHOLE lifetime — not only while a button is
 * held.  IN_GetCurrentGrab() consumes this, so the platform layer never drains a
 * raw delta and the view angles are bit-identical across Paint frames. */
bool CL_AvfxSurfaceDrawing_OwnsMouse(void)
{
    return s_dr.initialized && s_dr.editor_open && s_dr.mode == Q2DR_MODE_PAINT;
}

/* ================================================================== */
/* Overlay geometry + drawing                                         */
/* ================================================================== */

/* Base metrics at scale 1 on a 1080p screen.  EVERY one of them is scaled
 * at layout time: scaling only the frame while the glyph cell stayed 9x14
 * is what made the panel unreadable at 5K, with the content crammed into
 * a corner of a large empty box. */
#define DR_PAD_BASE     8
#define DR_ROW_H_BASE   18
#define DR_CELL_W_BASE  9
#define DR_CELL_H_BASE  14

static int DR_PAD    = DR_PAD_BASE;
static int DR_ROW_H  = DR_ROW_H_BASE;
static int DR_CELL_W = DR_CELL_W_BASE;
static int DR_CELL_H = DR_CELL_H_BASE;

static qhandle_t s_dr_font;
static int s_box_x, s_box_y, s_box_w, s_box_h;
/* Measured content height of the last frame; the panel is never allowed to be
 * shorter than its own UI (a default that could not fit its rows put the
 * bottom controls outside the interactive box). */
/* The size the panel settled on.  These are running MAXIMA, not per-frame
 * measurements: the status block prints live counters whose text length
 * changes every frame, so a width recomputed from scratch each frame made the
 * panel visibly breathe while painting.  They are re-armed only when the
 * layout itself changes (scale, resolution, language). */
static int s_content_h;
static int s_content_w;
static int s_layout_key;

static const char *L_(const char *en, const char *ru)
{
    return CL_MenuRussianDisplayEnabled() ? ru : en;
}

static const char *drawing_edit_reason_display_(const char *reason)
{
    if (!reason || !CL_MenuRussianDisplayEnabled())
        return reason;
    if (!strcmp(reason, "a face's painted area is out of range"))
        return "слишком большая область грани";
    if (!strcmp(reason, "a painted face is too large for the page budget"))
        return "грань не помещается в бюджет рисунка";
    if (!strcmp(reason, "page budget reached; some faces are not resident"))
        return "группа не помещается в бюджет рисунка";
    if (!strcmp(reason, "the complete fill group could not be acquired"))
        return "не удалось получить всю связанную область";
    return "не удалось подготовить полную заливку";
}

static void drawing_layout_(void)
{
    float scale = dr_editor_scale ? dr_editor_scale->value : 1.0f;
    if (!isfinite(scale) || scale < 0.5f) scale = 0.5f;
    if (scale > 4.0f) scale = 4.0f;

    /* Automatic DPI factor from the real framebuffer height, so the panel
     * is usable at 4K/5K WITHOUT the player having to discover a slider.
     * The cvar then multiplies on top of it. */
    float dpi = (r_config.height > 0) ? (float)r_config.height / 1080.0f : 1.0f;
    if (dpi < 1.0f) dpi = 1.0f;
    if (dpi > 4.0f) dpi = 4.0f;
    float eff = scale * dpi;

    /* Any real layout change invalidates the settled size; nothing else does. */
    /* The effect sections are optional rows, so which of them is showing is
     * part of the layout: keyed here, the settled size re-measures once when a
     * section opens or closes and stays perfectly still while painting. */
    int lkey = (int)(eff * 64.0f) * 31 + r_config.width * 7 + r_config.height
             + (CL_MenuRussianDisplayEnabled() ? 1 : 0)
             + (s_dr.fx_blink_on ? 2 : 0) + (s_dr.fx_deform_on ? 4 : 0)
             + (s_dr.tool == Q2DR_TOOL_CONTOUR_FILL ? 8 : 0)
             + (s_dr.fx_preview ? 16 : 0);
    if (lkey != s_layout_key) {
        s_layout_key = lkey;
        s_content_w = 0;
        s_content_h = 0;
    }

    DR_PAD    = (int)(DR_PAD_BASE    * eff + 0.5f);
    DR_ROW_H  = (int)(DR_ROW_H_BASE  * eff + 0.5f);
    DR_CELL_W = (int)(DR_CELL_W_BASE * eff + 0.5f);
    DR_CELL_H = (int)(DR_CELL_H_BASE * eff + 0.5f);
    if (DR_PAD < 2) DR_PAD = 2;
    if (DR_ROW_H < 8) DR_ROW_H = 8;
    if (DR_CELL_W < 5) DR_CELL_W = 5;
    if (DR_CELL_H < 7) DR_CELL_H = 7;

    /* Width/height are the base size and scale multiplies it.  They are REAL
     * inputs, not decoration: a registered archived cvar with no consumer is a
     * dead control, which is exactly what the cvar-consumer rule forbids. */
    int base_w = dr_editor_width  ? dr_editor_width->integer  : 260;
    int base_h = dr_editor_height ? dr_editor_height->integer : 330;
    if (base_w < 160) base_w = 160;
    if (base_w > 640) base_w = 640;
    if (base_h < 200) base_h = 200;
    if (base_h > 900) base_h = 900;

    s_box_w = (int)((float)base_w * eff);
    s_box_h = (int)((float)base_h * eff);

    /* D10: the panel must not be shorter than the UI it draws.  The content
     * height is MEASURED while drawing (immediate mode, so it is last frame's
     * value and converges in one frame); a default that could not fit its own
     * rows left the bottom controls outside the interactive box, where clicks
     * either missed them or fell through to the canvas. */
    if (s_content_w > 0 && s_box_w < s_content_w)
        s_box_w = s_content_w;
    if (s_box_w > r_config.width - DR_PAD * 2)
        s_box_w = r_config.width - DR_PAD * 2;
    if (s_content_h > 0 && s_box_h < s_content_h)
        s_box_h = s_content_h;
    if (s_box_h > r_config.height - DR_PAD * 2)
        s_box_h = r_config.height - DR_PAD * 2;

    int wx = dr_editor_x ? dr_editor_x->integer : -1;
    int wy = dr_editor_y ? dr_editor_y->integer : -1;
    s_box_x = (wx < 0) ? DR_PAD * 2 : wx;
    s_box_y = (wy < 0) ? DR_PAD * 6 : wy;

    /* Keep the toolbox fully inside the current content bounds. */
    if (s_box_x + s_box_w > r_config.width)  s_box_x = r_config.width - s_box_w - DR_PAD;
    if (s_box_y + s_box_h > r_config.height) s_box_y = r_config.height - s_box_h - DR_PAD;
    if (s_box_x < DR_PAD) s_box_x = DR_PAD;
    if (s_box_y < DR_PAD) s_box_y = DR_PAD;
    /* Dragging past the window edge must not park the panel where its title
     * bar cannot be grabbed again. */
    if (s_box_x > r_config.width - DR_ROW_H * 2)
        s_box_x = r_config.width - DR_ROW_H * 2;
    if (s_box_y > r_config.height - DR_ROW_H * 2)
        s_box_y = r_config.height - DR_ROW_H * 2;
}

/* Width is a count of GLYPHS, not of bytes.  Every Cyrillic label is two bytes
 * per glyph in UTF-8, so measuring with strlen() made every right-aligned value
 * think it was twice as wide and print itself on top of its own label. */
static int dr_cells_(const char *s)
{
    int n = 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++)
        if ((*p & 0xC0) != 0x80)
            n++;
    return n;
}

/* Byte length of the first `cells` glyphs — never splits a UTF-8 sequence. */
static size_t dr_bytes_for_cells_(const char *s, int cells)
{
    const unsigned char *p = (const unsigned char *)s;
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

/* A section caption: what the rows beneath it belong to.  The panel grew row
 * by row until the eyes swim in it (PO, 2026-08-06); the captions make it
 * scannable without adding a single control.  Each section also hands its
 * rows a tint of their own, so where one block ends and the next begins is
 * visible from the corner of the eye. */
#define DR_SEC_H (DR_ROW_H + 6)

static uint32_t s_sec_bg;               /* the CURRENT section's row tint */

static void dr_section_tint_(int r, int g, int b)
{
    s_sec_bg = MakeColor(r, g, b, 255);
}

static uint32_t dr_row_bg_(int a8)
{
    if (!s_sec_bg)
        return MakeColor(28, 30, 40, a8);
    return (s_sec_bg & 0x00FFFFFFu) | ((uint32_t)a8 << 24);
}


static int drawing_text_(int x, int y, const char *s)
{
    if (!s_dr_font)
        s_dr_font = R_RegisterFont("conchars");
    return IFaceFont_DrawStringSized(x, y, 0, strlen(s), s,
                                     DR_CELL_W, DR_CELL_H, s_dr_font);
}

/* Draw at most `max_w` pixels of text.  Nothing in this panel may leave the
 * box it was laid out in, so every label and value goes through here. */
static int drawing_text_clip_(int x, int y, int max_w, const char *str)
{
    int cells = max_w / max(DR_CELL_W, 1);
    (void)0;
    if (cells <= 0)
        return x;
    if (dr_cells_(str) <= cells)
        return drawing_text_(x, y, str);
    if (!s_dr_font)
        s_dr_font = R_RegisterFont("conchars");
    return IFaceFont_DrawStringSized(x, y, 0, dr_bytes_for_cells_(str, cells),
                                     str, DR_CELL_W, DR_CELL_H, s_dr_font);
}

/* The widest row seen this frame, so the layout can refuse to be narrower than
 * its own content. */
static void dr_want_w_(int right_edge)
{
    /* +8 covers the 4px inset a row keeps on both sides; without it the panel
     * settles exactly one glyph short of the longest line. */
    int need = right_edge - s_box_x + DR_PAD + 8;
    if (need > s_content_w)
        s_content_w = need;
}

/* ------------------------------------------------------------------
 * Immediate-mode toolbox.
 *
 * Rows are registered while drawing and re-used by the click handler, so what
 * the player sees and what a click hits are the same rectangles by
 * construction — there is no second layout that can drift out of step.
 * Appearance is PO visual acceptance; what is asserted here is only that a
 * click over the toolbox never reaches the canvas. */

enum {
    DR_ACT_NONE = 0,
    DR_ACT_MODE, DR_ACT_TOOL, DR_ACT_SHAPE,
    DR_ACT_SIZE_DN, DR_ACT_SIZE_UP,
    DR_ACT_HARD_DN, DR_ACT_HARD_UP,
    DR_ACT_ALPHA_DN, DR_ACT_ALPHA_UP,
    DR_ACT_UNDO, DR_ACT_REDO,
    DR_ACT_LAYER_NEW, DR_ACT_LAYER_DEL,
    DR_ACT_LAYER_UP, DR_ACT_LAYER_DN,
    DR_ACT_CLEAR_LAYER, DR_ACT_CLEAR_ALL, DR_ACT_LAYER_DEL_ALL,
    DR_ACT_SAVE, DR_ACT_CLOSE,
    DR_ACT_DRAG,
    DR_ACT_CONFIRM_YES, DR_ACT_CONFIRM_NO,
    /* Horizontal sliders: dragging one is faster than stepping a value with
     * +/- buttons, which is what the PO asked for. */
    DR_ACT_SLIDER_SIZE, DR_ACT_SLIDER_HARD, DR_ACT_SLIDER_ALPHA,
    DR_ACT_SLIDER_LAYER_ALPHA, DR_ACT_SLIDER_DOC_ALPHA,
    /* Every slider MUST stay inside this contiguous run: the track geometry
     * table and the drag mapping are both indexed by (act - SLIDER_SIZE), and
     * a slider outside it draws a track that no drag can ever reach. */
    DR_ACT_SLIDER_BLINK_HZ, DR_ACT_SLIDER_BLINK_DEPTH,
    DR_ACT_SLIDER_DEFORM_HZ, DR_ACT_SLIDER_DEFORM_WU,
    DR_ACT_SLIDER_GAP,
    DR_ACT_SLIDER_MAT_SCALE, DR_ACT_SLIDER_MAT_ROT,
    DR_ACT_FX_BLINK, DR_ACT_FX_DEFORM, DR_ACT_FX_PREVIEW, DR_ACT_STYLE,
    DR_ACT_FILL_INNER,
    /* Drawing Materials (ADR 2026-08-13). */
    DR_ACT_MAT_CAPTURE, DR_ACT_MAT_SAVE, DR_ACT_MAT_LOAD, DR_ACT_MAT_MIRROR,
    DR_ACT_MAT_MODAL_OK, DR_ACT_MAT_MODAL_CANCEL, DR_ACT_MAT_MODAL_PICK,
    DR_ACT_CLEAR_ALL_MAPS, DR_ACT_CLEAR_ALL_MAPS_UNDO,
    DR_ACT_RENAME_OK, DR_ACT_RENAME_CANCEL,
    DR_ACT_LAYER_DUP,
    DR_ACT_LAYER_SCROLL_UP, DR_ACT_LAYER_SCROLL_DN,
    DR_ACT_PICKER_HUE, DR_ACT_PICKER_SV,
    DR_ACT_SWATCH_BASE = 100,     /* + index into the palette */
    DR_ACT_DD_PICK_BASE = 200,    /* + option index of the OPEN dropdown */
    DR_ACT_LAYER_BASE = 1000 /* + index: select */,
    DR_ACT_LAYER_VIS_BASE = 2000 /* + index: show/hide */,
    DR_ACT_LAYER_RENAME_BASE = 3000, /* + index: open the rename field */
    DR_ACT_MAT_ROW_BASE = 4000       /* + index into the material list */
};

typedef struct { int x, y, w, h, act; } q2dr_hit_t;
#define Q2DR_MAX_HITS 96
static q2dr_hit_t s_hit[Q2DR_MAX_HITS];
static int        s_hits;

/* ================================================================== */
/* Drawing Materials — portable `.q2drmat` vector templates            */
/* ================================================================== */
/* ADR 2026-08-13: a Drawing Material is a NAMED PORTABLE vector template in
 * normalized 2D coordinates around a pivot — ordered strokes, styles, compact
 * effect groups, contour loops — and NEVER a raw Q2DR subset: no BSP face id,
 * no map/mod/checksum, no layer id, no derived raster page ever enters the
 * file.  Placement expands a material through the shared topology Adapter
 * into ordinary document geometry with FRESH ids: one atomic undo per click,
 * no live link back to the library. */

#define Q2DRMAT_DIR         "q2pro-x/avfx/surface_drawing/materials/"
#define Q2DRMAT_EXT         ".q2drmat"
#define Q2DRMAT_MAGIC       MakeRawLong('Q', '2', 'D', 'M')
#define Q2DRMAT_VERSION     1
#define Q2DRMAT_HEADER      96
#define Q2DRMAT_MAX_BYTES   (8 * 1024 * 1024)
#define Q2DRMAT_MAX_STROKES 4096
#define Q2DRMAT_MAX_POINTS  262144
#define Q2DRMAT_MAX_EFFECTS 256
#define Q2DRMAT_MAX_REGIONS 512
#define Q2DRMAT_MAX_LOOPS   2048
#define Q2DRMAT_MAX_RPOINTS 65536
#define Q2DRMAT_NAME_MAX    96      /* bytes incl. terminator */
#define Q2DRMAT_PATH_MAX    192
#define Q2DRMAT_LIST_MAX    128
#define Q2DRMAT_STROKE_BYTES 30
#define Q2DRMAT_POINT_BYTES  12
#define Q2DRMAT_EFFECT_BYTES 24
#define Q2DRMAT_REGION_BYTES 8
#define Q2DRMAT_LOOP_BYTES   9
#define Q2DRMAT_RPOINT_BYTES 8

typedef struct {
    uint8_t  tool, shape, rgba[4];
    float    size_wu, hardness, opacity;    /* layer opacity baked in */
    int32_t  first_point, num_points;
    uint32_t effect_index;                  /* 1-based into effects, 0 none */
    uint32_t region_index;                  /* 1-based into regions, 0 none */
} q2drmat_stroke_t;

typedef struct { float x, y, coverage; } q2drmat_point_t;

typedef struct {
    uint32_t flags;
    float    blink_hz, blink_depth, deform_hz, deform_wu;
    uint32_t phase_seed;                    /* deterministic, travels along */
} q2drmat_effect_t;

typedef struct { int32_t first_loop, num_loops; }               q2drmat_region_t;
typedef struct { int32_t first_point, num_points; uint8_t is_hole; } q2drmat_loop_t;
typedef struct { float x, y; }                                  q2drmat_uv_t;

typedef struct {
    char              name[Q2DRMAT_NAME_MAX];
    int               num_strokes, num_points, num_effects;
    int               num_regions, num_loops, num_rpoints;
    q2drmat_stroke_t *strokes;
    q2drmat_point_t  *points;
    q2drmat_effect_t *effects;
    q2drmat_region_t *regions;
    q2drmat_loop_t   *loops;
    q2drmat_uv_t     *rpoints;
} q2drmat_t;

static void drawing_mat_free_(q2drmat_t *m)
{
    if (m->strokes) Z_Free(m->strokes);
    if (m->points)  Z_Free(m->points);
    if (m->effects) Z_Free(m->effects);
    if (m->regions) Z_Free(m->regions);
    if (m->loops)   Z_Free(m->loops);
    if (m->rpoints) Z_Free(m->rpoints);
    memset(m, 0, sizeof(*m));
}

/* Fixture-only bypass of the agent write barrier, same shape as the SV one. */
static bool s_fxm_write;

static void drawing_capture_begin_(void)
{
    s_cap.active = true;
}

static void drawing_capture_end_(void)
{
    /* Turning the checkbox off never deletes the drawing (TZ): it only ends
     * the material session. */
    s_cap.active = false;
}

static bool drawing_capture_nonempty_(void)
{
    return s_cap.active && s_dr.doc.num_strokes > 0;
}

/* -------- container ------------------------------------------------------ */

static unsigned char *drawing_mat_serialize_(const q2drmat_t *m, size_t *out_len)
{
    size_t len = Q2DRMAT_HEADER + Q2DRMAT_NAME_MAX
               + (size_t)m->num_strokes * Q2DRMAT_STROKE_BYTES
               + (size_t)m->num_points  * Q2DRMAT_POINT_BYTES
               + (size_t)m->num_effects * Q2DRMAT_EFFECT_BYTES
               + (size_t)m->num_regions * Q2DRMAT_REGION_BYTES
               + (size_t)m->num_loops   * Q2DRMAT_LOOP_BYTES
               + (size_t)m->num_rpoints * Q2DRMAT_RPOINT_BYTES;
    unsigned char *b = Z_Mallocz(len);
    size_t o = Q2DRMAT_HEADER;

    wr_u32_(b + 0, Q2DRMAT_MAGIC);
    wr_u32_(b + 4, Q2DRMAT_VERSION);
    wr_u32_(b + 8,  (uint32_t)m->num_strokes);
    wr_u32_(b + 12, (uint32_t)m->num_points);
    wr_u32_(b + 16, (uint32_t)m->num_effects);
    wr_u32_(b + 20, (uint32_t)m->num_regions);
    wr_u32_(b + 24, (uint32_t)m->num_loops);
    wr_u32_(b + 28, (uint32_t)m->num_rpoints);
    /* bytes 32..63 reserved zero; 64..95 payload sha, patched below */

    memcpy(b + o, m->name, Q2DRMAT_NAME_MAX);
    b[o + Q2DRMAT_NAME_MAX - 1] = 0;
    o += Q2DRMAT_NAME_MAX;
    for (int i = 0; i < m->num_strokes; i++) {
        const q2drmat_stroke_t *s = &m->strokes[i];
        b[o] = s->tool; b[o + 1] = s->shape;
        memcpy(b + o + 2, s->rgba, 4);
        wr_f32_(b + o + 6,  s->size_wu);
        wr_f32_(b + o + 10, s->hardness);
        wr_f32_(b + o + 14, s->opacity);
        wr_u32_(b + o + 18, (uint32_t)s->first_point);
        wr_u32_(b + o + 22, (uint32_t)s->num_points);
        /* effect and region indices share two u16 slots: both are bounded far
         * below 65536 by the caps above. */
        b[o + 26] = (uint8_t)(s->effect_index & 0xff);
        b[o + 27] = (uint8_t)(s->effect_index >> 8);
        b[o + 28] = (uint8_t)(s->region_index & 0xff);
        b[o + 29] = (uint8_t)(s->region_index >> 8);
        o += Q2DRMAT_STROKE_BYTES;
    }
    for (int i = 0; i < m->num_points; i++) {
        wr_f32_(b + o, m->points[i].x);
        wr_f32_(b + o + 4, m->points[i].y);
        wr_f32_(b + o + 8, m->points[i].coverage);
        o += Q2DRMAT_POINT_BYTES;
    }
    for (int i = 0; i < m->num_effects; i++) {
        const q2drmat_effect_t *e = &m->effects[i];
        wr_u32_(b + o, e->flags);
        wr_f32_(b + o + 4, e->blink_hz);
        wr_f32_(b + o + 8, e->blink_depth);
        wr_f32_(b + o + 12, e->deform_hz);
        wr_f32_(b + o + 16, e->deform_wu);
        wr_u32_(b + o + 20, e->phase_seed);
        o += Q2DRMAT_EFFECT_BYTES;
    }
    for (int i = 0; i < m->num_regions; i++) {
        wr_u32_(b + o, (uint32_t)m->regions[i].first_loop);
        wr_u32_(b + o + 4, (uint32_t)m->regions[i].num_loops);
        o += Q2DRMAT_REGION_BYTES;
    }
    for (int i = 0; i < m->num_loops; i++) {
        wr_u32_(b + o, (uint32_t)m->loops[i].first_point);
        wr_u32_(b + o + 4, (uint32_t)m->loops[i].num_points);
        b[o + 8] = m->loops[i].is_hole ? 1 : 0;
        o += Q2DRMAT_LOOP_BYTES;
    }
    for (int i = 0; i < m->num_rpoints; i++) {
        wr_f32_(b + o, m->rpoints[i].x);
        wr_f32_(b + o + 4, m->rpoints[i].y);
        o += Q2DRMAT_RPOINT_BYTES;
    }
    Q2PROX_CfgSha256Raw(b + Q2DRMAT_HEADER, len - Q2DRMAT_HEADER, b + 64);
    *out_len = len;
    return b;
}

/* Strict bounded parse.  Every count, index, range and float is validated
 * BEFORE any allocation is trusted; anything off fails CLOSED with one exact
 * reason and no partial material. */
static const char *drawing_mat_parse_(const unsigned char *b, size_t len,
                                      q2drmat_t *m)
{
    memset(m, 0, sizeof(*m));
    if (len < Q2DRMAT_HEADER + Q2DRMAT_NAME_MAX || len > Q2DRMAT_MAX_BYTES)
        return "wrong size";
    if (rd_u32_(b) != Q2DRMAT_MAGIC)
        return "not a material file";
    if (rd_u32_(b + 4) != Q2DRMAT_VERSION)
        return "unsupported version";
    uint32_t ns = rd_u32_(b + 8), np = rd_u32_(b + 12), ne = rd_u32_(b + 16);
    uint32_t nr = rd_u32_(b + 20), nl = rd_u32_(b + 24), nrp = rd_u32_(b + 28);
    for (int i = 32; i < 64; i++)
        if (b[i])
            return "reserved bytes are not zero";
    if (ns == 0 || ns > Q2DRMAT_MAX_STROKES || np > Q2DRMAT_MAX_POINTS
        || ne > Q2DRMAT_MAX_EFFECTS || nr > Q2DRMAT_MAX_REGIONS
        || nl > Q2DRMAT_MAX_LOOPS || nrp > Q2DRMAT_MAX_RPOINTS)
        return "a table exceeds its cap";
    {
        uint64_t want = (uint64_t)Q2DRMAT_HEADER + Q2DRMAT_NAME_MAX
                      + (uint64_t)ns * Q2DRMAT_STROKE_BYTES
                      + (uint64_t)np * Q2DRMAT_POINT_BYTES
                      + (uint64_t)ne * Q2DRMAT_EFFECT_BYTES
                      + (uint64_t)nr * Q2DRMAT_REGION_BYTES
                      + (uint64_t)nl * Q2DRMAT_LOOP_BYTES
                      + (uint64_t)nrp * Q2DRMAT_RPOINT_BYTES;
        if ((uint64_t)len != want)
            return "length does not match the tables";
    }
    {
        unsigned char sha[32];
        Q2PROX_CfgSha256Raw(b + Q2DRMAT_HEADER, len - Q2DRMAT_HEADER, sha);
        if (memcmp(sha, b + 64, 32))
            return "payload hash mismatch";
    }

    size_t o = Q2DRMAT_HEADER;
    memcpy(m->name, b + o, Q2DRMAT_NAME_MAX);
    m->name[Q2DRMAT_NAME_MAX - 1] = 0;
    if (!m->name[0])
        return "empty name";
    o += Q2DRMAT_NAME_MAX;

    m->strokes = Z_Mallocz(sizeof(*m->strokes) * ns);
    m->points  = np ? Z_Mallocz(sizeof(*m->points) * np) : NULL;
    m->effects = ne ? Z_Mallocz(sizeof(*m->effects) * ne) : NULL;
    m->regions = nr ? Z_Mallocz(sizeof(*m->regions) * nr) : NULL;
    m->loops   = nl ? Z_Mallocz(sizeof(*m->loops) * nl) : NULL;
    m->rpoints = nrp ? Z_Mallocz(sizeof(*m->rpoints) * nrp) : NULL;
    m->num_strokes = (int)ns;
    m->num_points = (int)np;
    m->num_effects = (int)ne;
    m->num_regions = (int)nr;
    m->num_loops = (int)nl;
    m->num_rpoints = (int)nrp;

    for (uint32_t i = 0; i < ns; i++) {
        q2drmat_stroke_t *s = &m->strokes[i];
        s->tool = b[o]; s->shape = b[o + 1];
        memcpy(s->rgba, b + o + 2, 4);
        s->size_wu  = rd_f32_(b + o + 6);
        s->hardness = rd_f32_(b + o + 10);
        s->opacity  = rd_f32_(b + o + 14);
        s->first_point = (int32_t)rd_u32_(b + o + 18);
        s->num_points  = (int32_t)rd_u32_(b + o + 22);
        s->effect_index = (uint32_t)b[o + 26] | ((uint32_t)b[o + 27] << 8);
        s->region_index = (uint32_t)b[o + 28] | ((uint32_t)b[o + 29] << 8);
        o += Q2DRMAT_STROKE_BYTES;
        if (!isfinite(s->size_wu) || !isfinite(s->hardness)
            || !isfinite(s->opacity))
            return "a stroke value is not finite";
        if (s->size_wu <= 0.0f || s->size_wu > 512.0f)
            return "a stroke size is out of range";
        if (s->tool >= 8 || s->shape >= 8)
            return "an unknown tool or shape";
        if (s->first_point < 0 || s->num_points < 0
            || s->first_point + s->num_points > (int)np)
            return "a stroke's point range dangles";
        if (s->effect_index > ne)
            return "a stroke's effect reference dangles";
        if (s->region_index > nr)
            return "a stroke's region reference dangles";
    }
    for (uint32_t i = 0; i < np; i++) {
        m->points[i].x = rd_f32_(b + o);
        m->points[i].y = rd_f32_(b + o + 4);
        m->points[i].coverage = rd_f32_(b + o + 8);
        o += Q2DRMAT_POINT_BYTES;
        if (!isfinite(m->points[i].x) || !isfinite(m->points[i].y)
            || !isfinite(m->points[i].coverage)
            || fabsf(m->points[i].x) > 65536.0f
            || fabsf(m->points[i].y) > 65536.0f)
            return "a point is not finite or out of range";
    }
    for (uint32_t i = 0; i < ne; i++) {
        q2drmat_effect_t *e = &m->effects[i];
        e->flags = rd_u32_(b + o);
        e->blink_hz = rd_f32_(b + o + 4);
        e->blink_depth = rd_f32_(b + o + 8);
        e->deform_hz = rd_f32_(b + o + 12);
        e->deform_wu = rd_f32_(b + o + 16);
        e->phase_seed = rd_u32_(b + o + 20);
        o += Q2DRMAT_EFFECT_BYTES;
        if (e->flags & ~Q2DR_EFFECT_KNOWN_MASK)
            return "an unknown effect flag";
        if (!isfinite(e->blink_hz) || !isfinite(e->blink_depth)
            || !isfinite(e->deform_hz) || !isfinite(e->deform_wu))
            return "an effect value is not finite";
    }
    for (uint32_t i = 0; i < nr; i++) {
        m->regions[i].first_loop = (int32_t)rd_u32_(b + o);
        m->regions[i].num_loops = (int32_t)rd_u32_(b + o + 4);
        o += Q2DRMAT_REGION_BYTES;
        if (m->regions[i].first_loop < 0 || m->regions[i].num_loops <= 0
            || m->regions[i].num_loops > Q2DR_MAX_REGION_LOOPS
            || m->regions[i].first_loop + m->regions[i].num_loops > (int)nl)
            return "a region's loop range dangles";
    }
    for (uint32_t i = 0; i < nl; i++) {
        m->loops[i].first_point = (int32_t)rd_u32_(b + o);
        m->loops[i].num_points = (int32_t)rd_u32_(b + o + 4);
        m->loops[i].is_hole = b[o + 8];
        o += Q2DRMAT_LOOP_BYTES;
        if (m->loops[i].first_point < 0 || m->loops[i].num_points < 3
            || m->loops[i].first_point + m->loops[i].num_points > (int)nrp
            || m->loops[i].is_hole > 1)
            return "a loop's point range dangles";
    }
    for (uint32_t i = 0; i < nrp; i++) {
        m->rpoints[i].x = rd_f32_(b + o);
        m->rpoints[i].y = rd_f32_(b + o + 4);
        o += Q2DRMAT_RPOINT_BYTES;
        if (!isfinite(m->rpoints[i].x) || !isfinite(m->rpoints[i].y)
            || fabsf(m->rpoints[i].x) > 65536.0f
            || fabsf(m->rpoints[i].y) > 65536.0f)
            return "a region point is not finite or out of range";
    }
    return NULL;
}

/* Filename identity mirrors the volume shapes: a browsable sanitized prefix
 * plus a hash of the EXACT UTF-8 name, so Russian names are first-class and
 * can never collide into one sanitized shell. */
static void drawing_mat_filename_(const char *display, char *out, size_t size)
{
    unsigned char digest[32];
    char prefix[13];
    size_t o = 0;

    for (const unsigned char *c = (const unsigned char *)display;
         *c && o + 1 < sizeof(prefix); c++) {
        int ch = Q_tolower(*c);
        if ((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9')
            || ch == '_' || ch == '-')
            prefix[o++] = (char)ch;
    }
    prefix[o] = 0;
    Q2PROX_CfgSha256Raw(display, strlen(display), digest);
    if (Q_snprintf(out, size, Q2DRMAT_DIR "%s%s%02x%02x%02x%02x" Q2DRMAT_EXT,
                   prefix, o ? "_" : "",
                   digest[0], digest[1], digest[2], digest[3]) >= size)
        out[0] = 0;                     /* fail closed, never truncate */
}

/* Transactional save: temp, checked close, byte-identical read-back, atomic
 * replace — old-or-new at every stage, behind the agent write barrier. */
static int s_matsave_fail_stage;        /* TEST ONLY: 1..5 like the others */

static bool drawing_mat_inject_(int stage)
{
    if (s_matsave_fail_stage != stage)
        return false;
    s_matsave_fail_stage = 0;
    return true;
}

static bool drawing_mat_save_(const q2drmat_t *m, const char **why)
{
    char rel[Q2DRMAT_PATH_MAX], tmp[Q2DRMAT_PATH_MAX + 8];
    unsigned char *bytes = NULL;
    void *back = NULL;
    size_t len = 0;
    qhandle_t f = 0;
    bool ok = false;

    *why = NULL;
    if (!m->name[0]) {
        *why = "empty name";
        return false;
    }
    if (!s_fxm_write && Cvar_VariableInteger("q2prox_config_readonly")) {
        *why = "config write barrier";
        return false;
    }
    drawing_mat_filename_(m->name, rel, sizeof(rel));
    if (!rel[0]) {
        *why = "the material name is too long";
        return false;
    }
    bytes = drawing_mat_serialize_(m, &len);

    /* The real contract: the SAVED BYTES must load, or the library dialog
     * will silently skip the file (PO 2026-08-14: «Материал...» showed an
     * empty list while the overwrite prompt saw the file — the serializer
     * had written a contour material whose header said zero regions, and
     * only the LOAD side ever validated).  A byte read-back cannot catch
     * that class; parsing the produced bytes before publishing does. */
    {
        q2drmat_t check;
        const char *perr = drawing_mat_parse_(bytes, len, &check);
        if (perr) {
            drawing_mat_free_(&check);
            Z_Free(bytes);
            *why = perr;
            return false;
        }
        drawing_mat_free_(&check);
    }
    Q_snprintf(tmp, sizeof(tmp), "%s.tmp", rel);

    *why = "temp create";
    if (drawing_mat_inject_(1)
        || FS_OpenFile(tmp, &f, FS_MODE_WRITE | FS_PATH_BASE) < 0 || !f)
        goto done;
    *why = "short write";
    if (FS_Write(bytes, len - (drawing_mat_inject_(2) ? 7 : 0), f) != (int)len) {
        FS_CloseFile(f);
        f = 0;
        goto done;
    }
    *why = "close";
    if ((FS_CloseFile(f) != Q_ERR_SUCCESS) | drawing_mat_inject_(3)) {
        f = 0;
        goto done;
    }
    f = 0;
    *why = "read-back mismatch";
    {
        int got = FS_LoadFileEx(tmp, &back, FS_TYPE_REAL | FS_PATH_BASE,
                                TAG_FILESYSTEM);
        bool same = got == (int)len && back && memcmp(back, bytes, len) == 0
                 && !drawing_mat_inject_(4);
        if (back)
            FS_FreeFile(back);
        back = NULL;
        if (!same)
            goto done;
    }
    *why = "atomic replace";
    if (drawing_mat_inject_(5)
        || FS_ReplaceFileEx(tmp, rel, FS_PATH_BASE) != Q_ERR_SUCCESS)
        goto done;
    *why = NULL;
    ok = true;
done:
    if (f)
        FS_CloseFile(f);
    if (bytes)
        Z_Free(bytes);
    if (!ok)
        FS_RemoveFileEx(tmp, FS_PATH_BASE);
    return ok;
}

static bool drawing_mat_load_rel_(const char *rel, q2drmat_t *m,
                                  const char **why)
{
    void *raw = NULL;
    int len = FS_LoadFileEx(rel, &raw, FS_TYPE_REAL | FS_PATH_BASE,
                            TAG_FILESYSTEM);
    if (len <= 0 || !raw) {
        if (raw)
            FS_FreeFile(raw);
        *why = "unreadable";
        return false;
    }
    const char *err = drawing_mat_parse_((const unsigned char *)raw,
                                         (size_t)len, m);
    FS_FreeFile(raw);
    if (err) {
        drawing_mat_free_(m);
        *why = err;
        return false;
    }
    return true;
}

static bool drawing_mat_exists_(const char *display)
{
    char rel[Q2DRMAT_PATH_MAX];
    drawing_mat_filename_(display, rel, sizeof(rel));
    return rel[0] && FS_FileExistsEx(rel, FS_TYPE_REAL | FS_PATH_BASE);
}

/* The live library list, rebuilt when a dialog opens — never per frame. */
static struct {
    char rel[Q2DRMAT_PATH_MAX];
    char name[Q2DRMAT_NAME_MAX];
} s_mat_list[Q2DRMAT_LIST_MAX];
static int s_mat_count;

static int drawing_mat_cmp_(const void *a, const void *b)
{
    return Q_strcasecmp(((const char *)a) + Q2DRMAT_PATH_MAX,
                        ((const char *)b) + Q2DRMAT_PATH_MAX);
}

static void drawing_mat_list_build_(void)
{
    int count = 0;
    void **files = FS_ListFiles(Q2DRMAT_DIR, Q2DRMAT_EXT,
                                FS_TYPE_REAL | FS_PATH_BASE | FS_SEARCH_SAVEPATH,
                                &count);
    s_mat_count = 0;
    for (int i = 0; i < count && s_mat_count < Q2DRMAT_LIST_MAX; i++) {
        const char *rel = (const char *)files[i];
        q2drmat_t m;
        const char *why = NULL;
        if (!drawing_mat_load_rel_(rel, &m, &why))
            continue;                    /* unreadable entries are skipped */
        Q_strlcpy(s_mat_list[s_mat_count].rel, rel,
                  sizeof(s_mat_list[s_mat_count].rel));
        Q_strlcpy(s_mat_list[s_mat_count].name, m.name,
                  sizeof(s_mat_list[s_mat_count].name));
        drawing_mat_free_(&m);
        s_mat_count++;
    }
    if (files)
        FS_FreeList(files);
    if (s_mat_count > 1)
        qsort(s_mat_list, s_mat_count, sizeof(s_mat_list[0]), drawing_mat_cmp_);
}

/* -------- capture -> portable material ----------------------------------- */
/* Normalize every captured object into ONE isometric development seeded at
 * the first captured point's face.  A captured face outside the development
 * is a genuine non-coplanar corner and refuses the save with that exact
 * reason (ADR v1: no flattening, no guessing). */
static const char *drawing_mat_build_from_capture_(q2drmat_t *m)
{
    const q2px_surface_topology_t *topo = Q2PX_SurfaceTopology_Get();
    q2dr_unroll_t un;
    bool have_un = false;
    const char *err = NULL;

    memset(m, 0, sizeof(*m));
    if (!s_cap.active)
        return "creation mode is off";
    if (!topo)
        return "no surface topology";
    if (s_dr.doc.num_strokes <= 0)
        return "the drawing is empty";

    /* Membership and caps: every visible stroke of the document. */
    int n_strokes = 0, n_points = 0;
    for (int si = 0; si < s_dr.doc.num_strokes; si++) {
        const q2dr_stroke_t *s = &s_dr.doc.strokes[si];
        int li = drawing_layer_index_by_id_(s->layer_id);
        if (li < 0 || !s_dr.doc.layers[li].visible)
            continue;                    /* only the visible capture is baked */
        if (s->num_points <= 0)
            continue;
        n_strokes++;
        n_points += s->num_points;
    }
    if (!n_strokes)
        return "the capture has no visible strokes";
    if (n_strokes > Q2DRMAT_MAX_STROKES || n_points > Q2DRMAT_MAX_POINTS)
        return "the capture exceeds the material caps";

    /* Seed the development at the first captured visible point's face. */
    int seed_tf = -1;
    for (int si = 0; si < s_dr.doc.num_strokes && seed_tf < 0;
         si++) {
        const q2dr_stroke_t *s = &s_dr.doc.strokes[si];
        int li = drawing_layer_index_by_id_(s->layer_id);
        if (li < 0 || !s_dr.doc.layers[li].visible || s->num_points <= 0)
            continue;
        seed_tf = drawing_topo_face_of_bsp_(
            topo, s_dr.doc.points[s->first_point].bsp_face);
    }
    if (seed_tf < 0)
        return "the capture's surface is gone";
    if (!drawing_unroll_build_(topo, seed_tf, &un))
        return "the surface development failed";
    have_un = true;

    m->strokes = Z_Mallocz(sizeof(*m->strokes) * n_strokes);
    m->points  = Z_Mallocz(sizeof(*m->points) * n_points);

    /* Order: layer compositing order first, then stroke order — that bakes
     * the visible layering into one flat record list. */
    int *order = Z_Malloc(sizeof(int) * n_strokes);
    int n_order = 0;
    for (int pass_order = -100000; n_order < n_strokes; ) {
        int best = 0x7fffffff, best_si = -1;
        for (int si = 0; si < s_dr.doc.num_strokes; si++) {
            const q2dr_stroke_t *s = &s_dr.doc.strokes[si];
            int li = drawing_layer_index_by_id_(s->layer_id);
            if (li < 0 || !s_dr.doc.layers[li].visible || s->num_points <= 0)
                continue;
            int key = s_dr.doc.layers[li].order * 100000 + si;
            if (key <= pass_order)
                continue;
            if (key < best) {
                best = key;
                best_si = si;
            }
        }
        if (best_si < 0)
            break;
        order[n_order++] = best_si;
        pass_order = best;
    }

    /* Effects used by the capture, remapped into a compact 1-based table. */
    uint32_t eff_ids[Q2DRMAT_MAX_EFFECTS];
    int n_eff = 0;

    float min_u = 1e30f, max_u = -1e30f, min_v = 1e30f, max_v = -1e30f;
    int out_p = 0;

    /* Regions referenced by captured strokes. */
    uint32_t reg_ids[Q2DRMAT_MAX_REGIONS];
    int n_reg = 0, n_loops = 0, n_rp = 0;

    for (int oi = 0; oi < n_order; oi++) {
        const q2dr_stroke_t *s = &s_dr.doc.strokes[order[oi]];
        int li = drawing_layer_index_by_id_(s->layer_id);
        q2drmat_stroke_t *ps = &m->strokes[m->num_strokes++];
        ps->tool = s->tool;
        ps->shape = s->shape;
        memcpy(ps->rgba, s->rgba, 4);
        ps->size_wu = s->size_wu;
        ps->hardness = s->hardness;
        ps->opacity = s->opacity * s_dr.doc.layers[li].opacity;
        ps->first_point = out_p;
        ps->num_points = s->num_points;

        for (int pi = 0; pi < s->num_points; pi++) {
            const q2dr_point_t *p = &s_dr.doc.points[s->first_point + pi];
            int tf = drawing_topo_face_of_bsp_(topo, p->bsp_face);
            float U, V;
            if (tf < 0 || tf >= topo->num_faces || !un.in[tf]) {
                err = "the capture crosses a real corner; a material must "
                      "stay on one connected coplanar surface";
                goto fail;
            }
            drawing_unroll_point_(&un, tf, p->u, p->v, &U, &V);
            m->points[out_p].x = U;
            m->points[out_p].y = V;
            m->points[out_p].coverage = p->coverage;
            if (U < min_u) min_u = U;
            if (U > max_u) max_u = U;
            if (V < min_v) min_v = V;
            if (V > max_v) max_v = V;
            out_p++;
        }

        if (s->effect_group) {
            int found = -1;
            for (int i = 0; i < n_eff; i++)
                if (eff_ids[i] == s->effect_group)
                    found = i;
            if (found < 0) {
                int di = drawing_doc_fx_index_(&s_dr.doc, s->effect_group);
                if (di < 0) {
                    err = "a captured stroke references a missing effect";
                    goto fail;
                }
                if (n_eff >= Q2DRMAT_MAX_EFFECTS) {
                    err = "too many effect groups in one material";
                    goto fail;
                }
                eff_ids[n_eff] = s->effect_group;
                found = n_eff++;
            }
            ps->effect_index = (uint32_t)found + 1;
        }
        if (s->region_id) {
            int found = -1;
            for (int i = 0; i < n_reg; i++)
                if (reg_ids[i] == s->region_id)
                    found = i;
            if (found < 0) {
                int ri = -1;
                for (int i = 0; i < s_dr.doc.num_regions; i++)
                    if (s_dr.doc.regions[i].id == s->region_id)
                        ri = i;
                if (ri < 0) {
                    err = "a captured stroke references a missing region";
                    goto fail;
                }
                if (n_reg >= Q2DRMAT_MAX_REGIONS) {
                    err = "too many contour regions in one material";
                    goto fail;
                }
                n_loops += s_dr.doc.regions[ri].num_loops;
                for (int lj = 0; lj < s_dr.doc.regions[ri].num_loops; lj++)
                    n_rp += s_dr.doc.loops[s_dr.doc.regions[ri].first_loop + lj]
                                .num_points;
                reg_ids[n_reg] = s->region_id;
                found = n_reg++;
            }
            ps->region_index = (uint32_t)found + 1;
        }
    }
    Z_Free(order);
    order = NULL;
    m->num_points = out_p;

    if (n_loops > Q2DRMAT_MAX_LOOPS || n_rp > Q2DRMAT_MAX_RPOINTS) {
        err = "the capture's contour data exceeds the material caps";
        goto fail;
    }

    /* Effects table. */
    if (n_eff) {
        m->effects = Z_Mallocz(sizeof(*m->effects) * n_eff);
        for (int i = 0; i < n_eff; i++) {
            int di = drawing_doc_fx_index_(&s_dr.doc, eff_ids[i]);
            const q2dr_effect_t *e = &s_dr.doc.effects[di];
            m->effects[i].flags = e->flags;
            m->effects[i].blink_hz = e->blink_hz;
            m->effects[i].blink_depth = e->blink_depth;
            m->effects[i].deform_hz = e->deform_hz;
            m->effects[i].deform_wu = e->deform_wu;
            m->effects[i].phase_seed = e->phase_seed;
            m->num_effects++;
        }
    }

    /* Regions, loops and loop points, all in the same development frame. */
    if (n_reg) {
        m->num_regions = n_reg;
        m->regions = Z_Mallocz(sizeof(*m->regions) * n_reg);
        m->loops = Z_Mallocz(sizeof(*m->loops) * (n_loops ? n_loops : 1));
        m->rpoints = Z_Mallocz(sizeof(*m->rpoints) * (n_rp ? n_rp : 1));
        for (int i = 0; i < n_reg; i++) {
            int ri = -1;
            for (int k = 0; k < s_dr.doc.num_regions; k++)
                if (s_dr.doc.regions[k].id == reg_ids[i])
                    ri = k;
            const q2dr_region_t *r = &s_dr.doc.regions[ri];
            int rtf = drawing_topo_face_of_bsp_(topo, r->bsp_face);
            if (rtf < 0 || rtf >= topo->num_faces || !un.in[rtf]) {
                err = "a captured contour crosses a real corner";
                goto fail;
            }
            m->regions[i].first_loop = m->num_loops;
            m->regions[i].num_loops = r->num_loops;
            for (int lj = 0; lj < r->num_loops; lj++) {
                const q2dr_loop_t *lp = &s_dr.doc.loops[r->first_loop + lj];
                m->loops[m->num_loops].first_point = m->num_rpoints;
                m->loops[m->num_loops].num_points = lp->num_points;
                m->loops[m->num_loops].is_hole = lp->is_hole;
                m->num_loops++;
                for (int pj = 0; pj < lp->num_points; pj++) {
                    const q2dr_uv_t *rp =
                        &s_dr.doc.region_points[lp->first_point + pj];
                    float U, V;
                    drawing_unroll_point_(&un, rtf, rp->u, rp->v, &U, &V);
                    m->rpoints[m->num_rpoints].x = U;
                    m->rpoints[m->num_rpoints].y = V;
                    m->num_rpoints++;
                    if (U < min_u) min_u = U;
                    if (U > max_u) max_u = U;
                    if (V < min_v) min_v = V;
                    if (V > max_v) max_v = V;
                }
            }
        }
    }

    /* Normalize around the pivot: the bounding-box centre, in world units. */
    {
        float cx = (min_u + max_u) * 0.5f, cy = (min_v + max_v) * 0.5f;
        for (int i = 0; i < m->num_points; i++) {
            m->points[i].x -= cx;
            m->points[i].y -= cy;
        }
        for (int i = 0; i < m->num_rpoints; i++) {
            m->rpoints[i].x -= cx;
            m->rpoints[i].y -= cy;
        }
    }
    drawing_unroll_free_(&un);
    return NULL;

fail:
    if (order)
        Z_Free(order);
    if (have_un)
        drawing_unroll_free_(&un);
    drawing_mat_free_(m);
    return err;
}

/* -------- placement: repeated atomic copy-on-place ----------------------- */

static struct {
    bool      armed;
    q2drmat_t mat;
    float     scale;            /* 0.25 .. 4.0 */
    float     rot_deg;          /* 0 .. 360 */
    bool      mirror;
    unsigned  ok, failed;
} s_place;

static void drawing_place_disarm_(void)
{
    if (s_place.armed)
        drawing_mat_free_(&s_place.mat);
    memset(&s_place, 0, sizeof(s_place));
}

static void drawing_place_xform_(float x, float y, float *ox, float *oy)
{
    float rad = s_place.rot_deg * ((float)M_PI / 180.0f);
    float c = cosf(rad), sn = sinf(rad);
    if (s_place.mirror)
        x = -x;
    *ox = (x * c - y * sn) * s_place.scale;
    *oy = (x * sn + y * c) * s_place.scale;
}


static bool drawing_hit_box_(int x, int y)
{
    if (x >= s_box_x && x < s_box_x + s_box_w
        && y >= s_box_y && y < s_box_y + s_box_h)
        return true;
    /* A ROW that was drawn also belongs to the panel, even if the settled box
     * is a frame behind the content.  The size is measured while drawing, so
     * the frame in which a section opens draws rows the box does not cover
     * yet - and a click on one of them used to fall through to the canvas and
     * paint a dot instead of operating the control it landed on. */
    for (int i = 0; i < s_hits; i++)
        if (x >= s_hit[i].x && x < s_hit[i].x + s_hit[i].w
            && y >= s_hit[i].y && y < s_hit[i].y + s_hit[i].h)
            return true;
    return false;
}


/* Two rows of twelve: the same twelve hues the PO already had, plus a light and
 * a dark step of each, because "маловато их" was the complaint and a second
 * shade of a hue is what a drawing actually needs.  The RGBA cvars stay
 * unexposed: colour belongs to the document, not to config. */
#define Q2DR_SWATCH_COUNT 24
static const uint8_t s_swatch[Q2DR_SWATCH_COUNT][3] = {
    /* row 1 — the accepted twelve */
    { 235, 230,  60 }, { 235,  70,  60 }, {  90, 210,  95 }, {  80, 150, 245 },
    { 245, 140,  50 }, { 200,  90, 220 }, {  70, 220, 220 }, { 245, 245, 245 },
    { 160, 160, 170 }, {  25,  25,  30 }, { 140,  85,  50 }, { 245, 160, 190 },
    /* row 2 — a deep and a pale companion for each family of hues */
    { 150, 145,  20 }, { 140,  25,  25 }, {  30, 120,  55 }, {  25,  60, 150 },
    { 150,  70,  15 }, { 110,  35, 135 }, {  20, 120, 130 }, { 190, 235, 255 },
    {  95,  95, 105 }, { 200, 235, 150 }, {  80,  45,  25 }, { 255, 215, 165 },
};

static bool s_confirm_active;
static int  s_confirm_act;
static const char *s_confirm_en, *s_confirm_ru;

/* Dropdown / slider / rename state.  All three are UI-only: nothing here
 * touches the document except the rename commit, which is a real transaction
 * like every other document edit. */
static int  s_dd_x, s_dd_y, s_dd_w;  /* where to unfold the open list */
static int  s_rename_layer;

/* Layer list window.  256 layers are supported by the format, so the six that
 * fit on screen are a WINDOW into the list, not the list itself. */
#define DR_LAYER_ROWS 6
static int  s_layer_scroll;

/* Colour picker.  The fixed swatches stay as quick picks; these are the
 * arbitrary-colour controls the TZ requires. */
static float s_pick_h, s_pick_s, s_pick_v;   /* 0..1 */
static int   s_pick_geo[2][4];               /* [0]=hue strip, [1]=SV square */
#define DR_RECENT_MAX 8
static uint8_t s_recent[DR_RECENT_MAX][3];
static int     s_recent_n;

static char s_rename_buf[96];
static int  s_rename_len;
static unsigned s_layer_click_ms;    /* double-click detection on a layer row */
static int      s_layer_click_idx = -1;

static void dr_hit_(int x, int y, int w, int h, int act)
{
    if (s_hits >= Q2DR_MAX_HITS)
        return;
    s_hit[s_hits].x = x; s_hit[s_hits].y = y;
    s_hit[s_hits].w = w; s_hit[s_hits].h = h;
    s_hit[s_hits].act = act;
    s_hits++;
}

static bool dr_hover_(int x, int y, int w, int h)
{
    return s_dr.cursor_x >= x && s_dr.cursor_x < x + w
        && s_dr.cursor_y >= y && s_dr.cursor_y < y + h;
}

/* One clickable row: label on the left, value on the right. */
static void dr_row_(int x, int y, int w, const char *label, const char *value,
                    int act, int a8)
{
    bool hot = act && dr_hover_(x, y, w, DR_ROW_H);
    R_DrawFill32(x, y, w, DR_ROW_H,
                 hot ? MakeColor(52, 58, 84, a8) : MakeColor(28, 30, 40, a8));
    int vw = value ? dr_cells_(value) * DR_CELL_W : 0;
    /* The label gets what the value does not need, and neither may cross into
     * the other: a right-aligned value printed over its own label is exactly
     * what the byte-vs-glyph measurement produced. */
    drawing_text_clip_(x + 4, y + 2, w - 12 - vw, label);
    if (value)
        drawing_text_clip_(x + w - 4 - vw, y + 2, vw, value);
    dr_want_w_(x + 8 + dr_cells_(label) * DR_CELL_W + vw + 4);
    if (act)
        dr_hit_(x, y, w, DR_ROW_H, act);
}

/* A small square button, used for the +/- pairs and the swatches. */
static void dr_btn_(int x, int y, int w, int h, const char *label,
                    uint32_t fill, int act, int a8)
{
    bool hot = act && dr_hover_(x, y, w, h);
    R_DrawFill32(x, y, w, h, fill);
    if (hot) {
        R_DrawFill32(x, y, w, 1, MakeColor(230, 230, 255, a8));
        R_DrawFill32(x, y + h - 1, w, 1, MakeColor(230, 230, 255, a8));
        R_DrawFill32(x, y, 1, h, MakeColor(230, 230, 255, a8));
        R_DrawFill32(x + w - 1, y, 1, h, MakeColor(230, 230, 255, a8));
    }
    if (label && label[0]) {
        int lw = dr_cells_(label) * DR_CELL_W;
        int tx = (lw < w) ? x + (w - lw) / 2 : x + 2;
        drawing_text_clip_(tx, y + (h - DR_CELL_H) / 2, w - 4, label);
        dr_want_w_(x + lw + 4);
    }
    if (act)
        dr_hit_(x, y, w, h, act);
}

static const char *dr_shape_name_(int shape)
{
    switch (shape) {
    case Q2DR_SHAPE_PENCIL_HARD: return L_("Hard pencil", "Твёрдый карандаш");
    case Q2DR_SHAPE_BRUSH_SOFT:  return L_("Soft brush", "Мягкая кисть");
    case Q2DR_SHAPE_SQUARE:      return L_("Square", "Квадрат");
    case Q2DR_SHAPE_CHISEL:      return L_("Marker", "Маркер");
    default:                     return L_("Fine pencil", "Тонкий карандаш");
    }
}

static const char *dr_style_name_(int style)
{
    switch (style) {
    case Q2DR_STYLE_LINE:    return L_("Line", "Прямая");
    case Q2DR_STYLE_CIRCLE:  return L_("Circle", "Окружность");
    case Q2DR_STYLE_ELLIPSE: return L_("Ellipse", "Овал");
    case Q2DR_STYLE_SQUARE:  return L_("Square", "Квадрат");
    case Q2DR_STYLE_RECT:    return L_("Rectangle", "Прямоугольник");
    default:                 return L_("Freehand", "Произвольный");
    }
}

static const char *dr_tool_name_(int tool)
{
    switch (tool) {
    case Q2DR_TOOL_FILL:   return L_("Fill", "Лейка");
    case Q2DR_TOOL_CONTOUR_FILL: return L_("Contour", "Контур");
    case Q2DR_TOOL_ERASER: return L_("Eraser", "Ластик");
    default:               return L_("Brush", "Кисть");
    }
}

/* The ORDER the player sees.  Tool ids are a stored public vocabulary and
 * cannot be renumbered, so the list is its own table: brush, surface fill,
 * contour fill, eraser. */
static const uint8_t s_tool_order[Q2DR_TOOL_COUNT] = {
    Q2DR_TOOL_BRUSH, Q2DR_TOOL_FILL, Q2DR_TOOL_CONTOUR_FILL, Q2DR_TOOL_ERASER
};

static int dr_tool_slot_(int tool)
{
    for (int i = 0; i < Q2DR_TOOL_COUNT; i++)
        if (s_tool_order[i] == tool)
            return i;
    return 0;
}

/* The two choice controls are ONE vocabulary each, so they are one dropdown
 * each: pick from the list instead of cycling a value and reading whatever
 * lands there. */
#define Q2DR_DD_MAX_OPTIONS \
    (Q2DR_SHAPE_COUNT > Q2DR_STYLE_COUNT \
     ? (Q2DR_SHAPE_COUNT > Q2DR_TOOL_COUNT ? Q2DR_SHAPE_COUNT : Q2DR_TOOL_COUNT) \
     : (Q2DR_STYLE_COUNT > Q2DR_TOOL_COUNT ? Q2DR_STYLE_COUNT : Q2DR_TOOL_COUNT))

static int dr_dd_count_(int which)
{
    if (which == DR_ACT_SHAPE)
        return Q2DR_SHAPE_COUNT;
    if (which == DR_ACT_STYLE)
        return Q2DR_STYLE_COUNT;
    return Q2DR_TOOL_COUNT;
}

static const char *dr_dd_option_(int which, int i)
{
    if (which == DR_ACT_SHAPE)
        return dr_shape_name_(i);
    if (which == DR_ACT_STYLE)
        return dr_style_name_(i);
    return dr_tool_name_(s_tool_order[i % Q2DR_TOOL_COUNT]);
}

/* Slider track geometry, recorded while drawing so a drag can map the pointer
 * onto a value using exactly the rectangle the player grabbed.  ONE ENTRY PER
 * SLIDER: sized to three while five existed, the layer- and document-opacity
 * rows recorded nothing and their drags were rejected by the range test, so
 * they simply did not move. */
#define DR_ACT_SLIDER_LAST DR_ACT_SLIDER_MAT_ROT
#define DR_SLIDER_COUNT (DR_ACT_SLIDER_LAST - DR_ACT_SLIDER_SIZE + 1)
static int s_slider_geo[DR_SLIDER_COUNT][2];

static float dr_size_to_t_(float v)
{
    float lo = Q2DR_BRUSH_MIN_WU, hi = Q2DR_BRUSH_MAX_WU;
    if (v < lo) v = lo;
    if (v > hi) v = hi;
    return logf(v / lo) / logf(hi / lo);
}

/* One horizontal slider row.  The whole track is the hit rectangle and the
 * value follows the pointer while the button is held — the PO asked for
 * "подвигав мышкой", not for stepping a number. */
static void dr_slider_(int x, int y, int w, const char *label, float v,
                       float t, int prec, int act, int a8)
{
    char val[32];
    int tw = w / 2;
    int tx = x + w - tw - 4;
    int th = max(4, DR_ROW_H / 4);
    int ty = y + (DR_ROW_H - th) / 2;

    if (act >= DR_ACT_SLIDER_SIZE && act <= DR_ACT_SLIDER_LAST) {
        s_slider_geo[act - DR_ACT_SLIDER_SIZE][0] = tx;
        s_slider_geo[act - DR_ACT_SLIDER_SIZE][1] = tw;
    }

    R_DrawFill32(x, y, w, DR_ROW_H, dr_row_bg_(a8));
    Q_snprintf(val, sizeof(val), prec == 1 ? "%.1f" : "%.2f", v);
    int vwid = dr_cells_(val) * DR_CELL_W;
    /* Label, then the value, then the track — each inside its own span, so a
     * long Russian label can never print through the number next to it. */
    drawing_text_clip_(x + 4, y + 2, (tx - 6 - vwid) - (x + 4), label);
    drawing_text_clip_(tx - 6 - vwid, y + 2, vwid, val);
    /* A FIXED allowance for the number, not its current width: "4.0" and
     * "18.5" are different lengths and would ask for a different panel width
     * on every drag. */
    dr_want_w_(x + 8 + dr_cells_(label) * DR_CELL_W + 6 + DR_CELL_W * 5 + 6 + tw);

    t = Q_clipf(t, 0.0f, 1.0f);
    R_DrawFill32(tx, ty, tw, th, MakeColor(16, 17, 24, a8));
    R_DrawFill32(tx, ty, (int)(tw * t), th, MakeColor(88, 118, 186, a8));
    int kw = max(4, DR_CELL_W / 2);
    int kx = tx + (int)((float)(tw - kw) * t);
    bool hot = dr_hover_(tx, y, tw, DR_ROW_H) || act == s_slider_act;
    R_DrawFill32(kx, y + 2, kw, DR_ROW_H - 4,
                 hot ? MakeColor(236, 238, 255, a8)
                     : MakeColor(176, 182, 208, a8));
    dr_hit_(tx, y, tw, DR_ROW_H, act);
}

/* One checkbox row.  The whole row is the hit rectangle, like every other
 * control here, so the box does not become a two-pixel target. */
static void dr_check_(int x, int y, int w, const char *label, bool on,
                      int act, int a8)
{
    int bs = DR_CELL_H;
    int bx = x + w - bs - 6;
    int by = y + (DR_ROW_H - bs) / 2;

    R_DrawFill32(x, y, w, DR_ROW_H, dr_row_bg_(a8));
    drawing_text_clip_(x + 4, y + 2, (bx - 6) - (x + 4), label);
    R_DrawFill32(bx, by, bs, bs, MakeColor(16, 17, 24, a8));
    R_DrawFill32(bx, by, bs, 1, MakeColor(90, 90, 115, a8));
    R_DrawFill32(bx, by + bs - 1, bs, 1, MakeColor(90, 90, 115, a8));
    R_DrawFill32(bx, by, 1, bs, MakeColor(90, 90, 115, a8));
    R_DrawFill32(bx + bs - 1, by, 1, bs, MakeColor(90, 90, 115, a8));
    if (on)
        R_DrawFill32(bx + 2, by + 2, bs - 4, bs - 4, MakeColor(120, 200, 130, a8));
    dr_want_w_(x + 8 + dr_cells_(label) * DR_CELL_W + 10 + bs);
    dr_hit_(x, y, w, DR_ROW_H, act);
}

/* (section caption below; tint helpers hoisted above the row painters) */
static void dr_section_(int x, int y, int w, const char *label,
                        int ar, int ag, int ab, int a8)
{
    /* half again the glyph size, doubled for bold, in the section's accent */
    int cw = DR_CELL_W + DR_CELL_W / 2;
    int ch = DR_CELL_H + DR_CELL_H / 2;
    int tw = dr_cells_(label) * cw;
    int ty = y + (DR_SEC_H - ch) / 2;

    R_DrawFill32(x, y + 1, w, DR_SEC_H - 2,
                 MakeColor(ar / 6, ag / 6, ab / 6, a8));
    R_DrawFill32(x, y + DR_SEC_H - 2, w, 2, MakeColor(ar, ag, ab, a8));
    if (!s_dr_font)
        s_dr_font = R_RegisterFont("conchars");
    R_SetColor(MakeColor(ar, ag, ab, 255));
    IFaceFont_DrawStringSized(x + 6, ty, 0, strlen(label), label,
                              cw, ch, s_dr_font);
    IFaceFont_DrawStringSized(x + 7, ty, 0, strlen(label), label,
                              cw, ch, s_dr_font);
    R_ClearColor();
    dr_want_w_(x + 14 + tw);
    /* the rows beneath inherit a whisper of the accent */
    dr_section_tint_(22 + ar / 12, 24 + ag / 12, 30 + ab / 12);
}

/* HSV <-> RGB for the picker.  Kept local and tiny: the picker is the only
 * consumer and a shared colour library would be a bigger seam than the need. */
static void dr_hsv_to_rgb_(float h, float sv, float v, uint8_t *out)
{
    float r = v, g = v, b = v;
    h = h - floorf(h);
    sv = Q_clipf(sv, 0.0f, 1.0f);
    v  = Q_clipf(v, 0.0f, 1.0f);
    if (sv > 0.0f) {
        float hh = h * 6.0f;
        int   i  = (int)hh;
        float f  = hh - (float)i;
        float pv = v * (1.0f - sv);
        float qv = v * (1.0f - sv * f);
        float tv = v * (1.0f - sv * (1.0f - f));
        switch (i % 6) {
        case 0: r = v;  g = tv; b = pv; break;
        case 1: r = qv; g = v;  b = pv; break;
        case 2: r = pv; g = v;  b = tv; break;
        case 3: r = pv; g = qv; b = v;  break;
        case 4: r = tv; g = pv; b = v;  break;
        default:r = v;  g = pv; b = qv; break;
        }
    }
    out[0] = (uint8_t)Q_clipf(r * 255.0f + 0.5f, 0.0f, 255.0f);
    out[1] = (uint8_t)Q_clipf(g * 255.0f + 0.5f, 0.0f, 255.0f);
    out[2] = (uint8_t)Q_clipf(b * 255.0f + 0.5f, 0.0f, 255.0f);
}

static void dr_rgb_to_hsv_(const uint8_t *rgb, float *h, float *sv, float *v)
{
    float r = rgb[0] / 255.0f, g = rgb[1] / 255.0f, b = rgb[2] / 255.0f;
    float mx = max(r, max(g, b)), mn = min(r, min(g, b));
    float d = mx - mn;
    *v = mx;
    *sv = (mx > 0.0f) ? d / mx : 0.0f;
    if (d <= 0.0f)          *h = 0.0f;
    else if (mx == r)       *h = (g - b) / d / 6.0f;
    else if (mx == g)       *h = (2.0f + (b - r) / d) / 6.0f;
    else                    *h = (4.0f + (r - g) / d) / 6.0f;
    if (*h < 0.0f) *h += 1.0f;
}

/* Remember a colour that was actually used.  Most-recent first, no repeats. */
static void drawing_remember_colour_(const uint8_t *rgb)
{
    for (int i = 0; i < s_recent_n; i++) {
        if (s_recent[i][0] == rgb[0] && s_recent[i][1] == rgb[1]
            && s_recent[i][2] == rgb[2]) {
            for (int k = i; k > 0; k--)
                memcpy(s_recent[k], s_recent[k - 1], 3);
            memcpy(s_recent[0], rgb, 3);
            return;
        }
    }
    if (s_recent_n < DR_RECENT_MAX)
        s_recent_n++;
    for (int k = s_recent_n - 1; k > 0; k--)
        memcpy(s_recent[k], s_recent[k - 1], 3);
    memcpy(s_recent[0], rgb, 3);
}

static void drawing_set_colour_(const uint8_t *rgb)
{
    s_dr.rgba[0] = rgb[0];
    s_dr.rgba[1] = rgb[1];
    s_dr.rgba[2] = rgb[2];
    s_dr.rgba[3] = 255;
    dr_rgb_to_hsv_(s_dr.rgba, &s_pick_h, &s_pick_s, &s_pick_v);
    drawing_remember_colour_(s_dr.rgba);
    drawing_mark_editor_dirty_();
}

/* Map a pointer position onto the picker geometry recorded while drawing. */
static void drawing_picker_set_(int act, int cx, int cy)
{
    int gi = (act == DR_ACT_PICKER_HUE) ? 0 : 1;
    int gx = s_pick_geo[gi][0], gy = s_pick_geo[gi][1];
    int gw = s_pick_geo[gi][2], gh = s_pick_geo[gi][3];
    uint8_t rgb[3];

    if (gw <= 1 || gh <= 1)
        return;
    if (gi == 0) {
        s_pick_h = Q_clipf((float)(cy - gy) / (float)(gh - 1), 0.0f, 1.0f);
    } else {
        s_pick_s = Q_clipf((float)(cx - gx) / (float)(gw - 1), 0.0f, 1.0f);
        s_pick_v = 1.0f - Q_clipf((float)(cy - gy) / (float)(gh - 1), 0.0f, 1.0f);
    }
    dr_hsv_to_rgb_(s_pick_h, s_pick_s, s_pick_v, rgb);
    s_dr.rgba[0] = rgb[0];
    s_dr.rgba[1] = rgb[1];
    s_dr.rgba[2] = rgb[2];
    s_dr.rgba[3] = 255;
    drawing_mark_editor_dirty_();
}

/* An opacity drag ended: NOW pay for the one full re-raster it needs, and
 * arm the autosave.  Doing this per mouse motion is what made the two opacity
 * sliders unusable on a big drawing. */
static void drawing_alpha_drag_finish_(void)
{
    if (!s_dr.alpha_drag_pending)
        return;
    s_dr.alpha_drag_pending = false;
    s_dr.doc.revision++;
    s_dr.doc.dirty = true;
    s_dr.autosave_at_ms = cls.realtime + 1500;
}

static void drawing_slider_set_(int act, int cx)
{
    int i = act - DR_ACT_SLIDER_SIZE;
    if (i < 0 || i >= DR_SLIDER_COUNT)
        return;
    int sx = s_slider_geo[i][0], sw = s_slider_geo[i][1];
    if (sw <= 1)
        return;
    float t = Q_clipf((float)(cx - sx) / (float)sw, 0.0f, 1.0f);
    switch (act) {
    case DR_ACT_SLIDER_SIZE:
        /* Geometric: a 0.5..64 world-unit range put linearly on one row would
         * make every usable small brush share the first two pixels. */
        s_dr.size_wu = Q2DR_BRUSH_MIN_WU
                     * powf(Q2DR_BRUSH_MAX_WU / Q2DR_BRUSH_MIN_WU, t);
        break;
    case DR_ACT_SLIDER_HARD:
        s_dr.hardness = t;
        break;
    case DR_ACT_SLIDER_ALPHA:
        s_dr.opacity = 0.05f + t * 0.95f;
        break;
    case DR_ACT_SLIDER_LAYER_ALPHA: {
        /* Per-layer opacity is DOCUMENT state.  It acts on the ACTIVE layer -
         * the same one a stroke would go to - so it works straight after the
         * editor opens, when nothing has been clicked in the layer list yet.
         *
         * The revision is NOT bumped per motion.  Opacity multiplies the whole
         * composite, so every bump is a FULL re-raster of the document, and on
         * a big drawing that turned one drag into dozens of full rebuilds and
         * made the two sliders unusable (PO, 2026-08-05).  The value moves
         * live in the panel and the pages are rebuilt once, when the button is
         * released. */
        int li = drawing_active_layer_();
        if (li >= 0 && li < s_dr.doc.num_layers) {
            s_dr.doc.layers[li].opacity = t;
            s_dr.doc.dirty = true;
            s_dr.alpha_drag_pending = true;
        }
        return;                          /* not an editor-state change */
    }
    case DR_ACT_SLIDER_DOC_ALPHA:
        s_dr.doc.opacity = t;
        s_dr.doc.dirty = true;
        s_dr.alpha_drag_pending = true;
        return;
    /* Effect sliders.  Moving one tunes the OPEN group and its already
     * committed members, so an arrow can be adjusted while it is being drawn;
     * a group that is already closed keeps what it was committed with. */
    case DR_ACT_SLIDER_BLINK_HZ:
        s_dr.fx_blink_hz = Q2DR_BLINK_HZ_MIN
                         + t * (Q2DR_BLINK_HZ_MAX - Q2DR_BLINK_HZ_MIN);
        drawing_fx_params_changed_();
        return;
    case DR_ACT_SLIDER_BLINK_DEPTH:
        s_dr.fx_blink_depth = t;
        drawing_fx_params_changed_();
        return;
    case DR_ACT_SLIDER_DEFORM_HZ:
        s_dr.fx_deform_hz = Q2DR_DEFORM_HZ_MIN
                          + t * (Q2DR_DEFORM_HZ_MAX - Q2DR_DEFORM_HZ_MIN);
        drawing_fx_params_changed_();
        return;
    case DR_ACT_SLIDER_DEFORM_WU:
        s_dr.fx_deform_wu = t * Q2DR_DEFORM_WU_MAX;
        drawing_fx_params_changed_();
        return;
    case DR_ACT_SLIDER_GAP:
        s_dr.fx_gap_tol_wu = t * Q2DR_GAP_TOL_MAX;
        return;
    case DR_ACT_SLIDER_MAT_SCALE:
        s_place.scale = 0.25f + t * 3.75f;
        return;
    case DR_ACT_SLIDER_MAT_ROT:
        s_place.rot_deg = t * 360.0f;
        return;
    default:
        break;
    }
}

/* Defined with the shape sampler below; the guide walks the same outline the
 * release will commit. */
/* The refresh's own projection, so the guide is drawn where the figure really
 * is rather than where a screen-space copy of it would be. */
extern bool R_ProjectWorldDirToScreen(const float dir[3], float *out_x,
                                      float *out_y, float *out_fwd_dot);

/* Where a point of the figure's plane lands in WINDOW PIXELS.
 *
 * The projector returns NDC mapped to 0..1, so y = 1 is the TOP of the screen
 * while a window pixel counts y downwards.  Using it directly drew the guide
 * mirrored - cursor low, preview high (PO, 2026-08-05) - which is why this is
 * one helper with one convention, asserted by the fixture. */
static bool drawing_plane_to_screen_(const q2dr_frame_t *fr, float u, float v,
                                     int *out_x, int *out_y)
{
    vec3_t wp, dir;
    float sx = 0.0f, sy = 0.0f, fwd = 0.0f;

    drawing_frame_world_(fr, u, v, wp);
    VectorSubtract(wp, cl.refdef.vieworg, dir);
    if (VectorNormalize(dir) <= 0.0f)
        return false;
    if (!R_ProjectWorldDirToScreen(dir, &sx, &sy, &fwd) || fwd <= 0.0f)
        return false;
    *out_x = (int)(sx * (float)r_config.width);
    *out_y = (int)((1.0f - sy) * (float)r_config.height);
    return true;
}

/* One point of the on-screen guide, given in the FIGURE'S plane. */
/* ---- figures on the development -------------------------------------
 *
 * A circle drawn on the curved arena wall is a circle on the DEVELOPMENT
 * of that wall - the same domain the contour fill solves in.  Generating
 * it in the press face's PLANE drew only the near half: past the bend the
 * samples left the plane's coplanar set and resolved to no face at all
 * (PO, 2026-08-06, "рисуется только половина окружности"). */
typedef struct {
    const q2px_surface_topology_t *topo;
    q2dr_unroll_t un;
    int   *cand;                /* developed faces near the figure */
    float *cbox;                /* their developed boxes, 4 floats each */
    int    ncand;
    bool   ok;
} q2dr_shape_dev_t;

static void dr_shape_dev_free_(q2dr_shape_dev_t *d)
{
    if (!d)
        return;
    if (d->cand) dr_pg_free_(d->cand);
    if (d->cbox) dr_pg_free_(d->cbox);
    if (d->ok) drawing_unroll_free_(&d->un);
    memset(d, 0, sizeof(*d));
}

static bool dr_shape_dev_begin_(q2dr_shape_dev_t *d, int seed_tf)
{
    memset(d, 0, sizeof(*d));
    d->topo = Q2PX_SurfaceTopology_Get();
    if (!d->topo || !drawing_unroll_build_(d->topo, seed_tf, &d->un))
        return false;
    d->ok = true;
    return true;
}

/* The candidate faces under the figure's developed box, cached once. */
static bool dr_shape_dev_focus_(q2dr_shape_dev_t *d, float lo_u, float hi_u,
                                float lo_v, float hi_v)
{
    if (!d->ok)
        return false;
    if (d->cand) dr_pg_free_(d->cand);
    if (d->cbox) dr_pg_free_(d->cbox);
    d->cand = dr_pg_alloc_(sizeof(int) * (size_t)d->topo->num_faces);
    d->cbox = dr_pg_alloc_(sizeof(float) * 4u * (size_t)d->topo->num_faces);
    d->ncand = 0;
    if (!d->cand || !d->cbox)
        return false;
    for (int t = 0; t < d->topo->num_faces; t++) {
        float bl, bh, cl2, ch;
        if (!drawing_unroll_face_aabb_(d->topo, &d->un, t, &bl, &bh,
                                       &cl2, &ch))
            continue;
        if (bh < lo_u || bl > hi_u || ch < lo_v || cl2 > hi_v)
            continue;
        d->cand[d->ncand] = t;
        d->cbox[d->ncand * 4 + 0] = bl;
        d->cbox[d->ncand * 4 + 1] = bh;
        d->cbox[d->ncand * 4 + 2] = cl2;
        d->cbox[d->ncand * 4 + 3] = ch;
        d->ncand++;
    }
    return true;
}

/* Which face of the development carries (U,V)?  Returns the topology face,
 * its own canonical frame coordinates and the world position - or -1 when
 * the point is off the surface (a groove, a hole, past the wall's end). */
static int dr_shape_dev_resolve_(const q2dr_shape_dev_t *d, float U, float V,
                                 int hint, float *fu, float *fv, vec3_t wp)
{
    q2dr_frame_t ff;
    float pu, pv;

    if (!d->ok)
        return -1;
    if (hint >= 0 && hint < d->topo->num_faces && d->un.in[hint]) {
        drawing_unroll_inv_(&d->un, hint, U, V, &pu, &pv);
        drawing_frame_of_face_(d->topo, hint, &ff);
        drawing_frame_world_(&ff, pu, pv, wp);
        if (Q2PX_SurfaceTopology_FaceContainsPoint(d->topo, hint, wp)) {
            *fu = pu;
            *fv = pv;
            return hint;                /* almost always the same face */
        }
    }
    for (int i = 0; i < d->ncand; i++) {
        int t = d->cand[i];
        if (U < d->cbox[i * 4 + 0] - 1.0f || U > d->cbox[i * 4 + 1] + 1.0f
            || V < d->cbox[i * 4 + 2] - 1.0f || V > d->cbox[i * 4 + 3] + 1.0f)
            continue;
        drawing_unroll_inv_(&d->un, t, U, V, &pu, &pv);
        drawing_frame_of_face_(d->topo, t, &ff);
        drawing_frame_world_(&ff, pu, pv, wp);
        if (!Q2PX_SurfaceTopology_FaceContainsPoint(d->topo, t, wp))
            continue;
        *fu = pu;
        *fv = pv;
        return t;
    }
    return -1;
}

/* The far end of the drag, on the development, through ITS OWN face. */
static void dr_shape_dev_endpoint_(const q2dr_shape_dev_t *d,
                                   const q2dr_frame_t *seed_fr,
                                   const q2px_topo_rayhit_t *hit,
                                   float *u, float *v)
{
    if (d->ok && hit->topo_face >= 0 && hit->topo_face < d->topo->num_faces
        && d->un.in[hit->topo_face]) {
        q2dr_frame_t ff;
        float fu, fv;
        drawing_frame_of_face_(d->topo, hit->topo_face, &ff);
        drawing_frame_project_(&ff, hit->point, &fu, &fv);
        drawing_unroll_point_(&d->un, hit->topo_face, fu, fv, u, v);
    } else {
        drawing_frame_project_(seed_fr, hit->point, u, v);
    }
}

static void drawing_guide_dev_dot_(const q2dr_shape_dev_t *d,
                                   float U, float V)
{
    vec3_t wp, dir;
    float fu, fv, sx = 0.0f, sy = 0.0f, fwd = 0.0f;

    if (dr_shape_dev_resolve_(d, U, V, -1, &fu, &fv, wp) < 0)
        return;         /* off the surface: the release paints nothing here */
    VectorSubtract(wp, cl.refdef.vieworg, dir);
    if (VectorNormalize(dir) <= 0.0f)
        return;
    if (!R_ProjectWorldDirToScreen(dir, &sx, &sy, &fwd) || fwd <= 0.0f)
        return;
    R_DrawFill32((int)(sx * (float)r_config.width) - 1,
                 (int)((1.0f - sy) * (float)r_config.height) - 1, 2, 2,
                 MakeColor(s_dr.rgba[0], s_dr.rgba[1], s_dr.rgba[2], 200));
}

static void drawing_guide_plane_dot_(const q2dr_frame_t *fr, float u, float v)
{
    int px, py;

    if (!drawing_plane_to_screen_(fr, u, v, &px, &py))
        return;
    R_DrawFill32(px - 1, py - 1, 2, 2,
                 MakeColor(s_dr.rgba[0], s_dr.rgba[1], s_dr.rgba[2], 200));
}

/* The guide: the SAME figure the release will commit, in the same plane, just
 * drawn instead of painted. */
static void drawing_guide_draw_(void)
{
    const q2px_surface_topology_t *topo = Q2PX_SurfaceTopology_Get();
    q2dr_frame_t fr;
    q2px_topo_rayhit_t hit;
    float u0, v0, u1, v1;

    if (!topo || s_line_face < 0)
        return;
    drawing_frame_of_face_(topo, s_line_face, &fr);
    drawing_frame_project_(&fr, s_line_world, &u0, &v0);
    if (!drawing_pick_(s_dr.cursor_x, s_dr.cursor_y, &hit, NULL))
        return;
    q2dr_shape_dev_t dev;
    if (!dr_shape_dev_begin_(&dev, s_line_face))
        return;
    dr_shape_dev_endpoint_(&dev, &fr, &hit, &u1, &v1);

    float du = u1 - u0, dv = v1 - v0;
    {
        float pad = max(fabsf(du), fabsf(dv)) * 0.5f + 9.0f;
        dr_shape_dev_focus_(&dev,
                            min(u0, u1) - pad, max(u0, u1) + pad,
                            min(v0, v1) - pad, max(v0, v1) + pad);
    }
    switch (s_dr.style) {
    case Q2DR_STYLE_CIRCLE:
    case Q2DR_STYLE_ELLIPSE: {
        float cu = u0 + du * 0.5f, cv = v0 + dv * 0.5f;
        float ru = fabsf(du) * 0.5f, rv = fabsf(dv) * 0.5f;
        if (s_dr.style == Q2DR_STYLE_CIRCLE)
            ru = rv = max(ru, rv);
        for (int i = 0; i < 96; i++) {
            float a = 6.2831853f * (float)i / 96.0f;
            drawing_guide_dev_dot_(&dev, cu + ru * cosf(a), cv + rv * sinf(a));
        }
        dr_shape_dev_free_(&dev);
        return;
    }
    case Q2DR_STYLE_SQUARE:
    case Q2DR_STYLE_RECT: {
        float w = du, h = dv;
        if (s_dr.style == Q2DR_STYLE_SQUARE) {
            float side = max(fabsf(du), fabsf(dv));
            w = (du < 0.0f) ? -side : side;
            h = (dv < 0.0f) ? -side : side;
        }
        const float cu[5] = { u0, u0 + w, u0 + w, u0, u0 };
        const float cv[5] = { v0, v0, v0 + h, v0 + h, v0 };
        for (int e = 0; e < 4; e++)
            for (int i = 0; i < 32; i++) {
                float f = (float)i / 32.0f;
                drawing_guide_dev_dot_(&dev, cu[e] + (cu[e + 1] - cu[e]) * f,
                                            cv[e] + (cv[e + 1] - cv[e]) * f);
            }
        dr_shape_dev_free_(&dev);
        return;
    }
    default:
        for (int i = 0; i <= 64; i++) {
            float f = (float)i / 64.0f;
            drawing_guide_dev_dot_(&dev, u0 + du * f, v0 + dv * f);
        }
        dr_shape_dev_free_(&dev);
        return;
    }
}

/* -------- Drawing Materials: placement commit and preview (state and
 * container live earlier in the file, before the slider table) -------- */

/* One click: plan the COMPLETE projection first — every stroke point and
 * every contour vertex must land on the connected coplanar development under
 * the click — then commit everything as ONE snapshot undo transaction with
 * fresh ids.  Any point that cannot land refuses BEFORE any mutation. */
static bool drawing_place_at_(const q2px_topo_rayhit_t *hit, const char **why)
{
    const q2px_surface_topology_t *topo = Q2PX_SurfaceTopology_Get();
    const q2drmat_t *m = &s_place.mat;
    q2dr_shape_dev_t dev;
    q2dr_frame_t seed_fr;
    float cu, cv;
    bool committed = false;

    *why = NULL;
    if (!s_place.armed || !topo || hit->topo_face < 0) {
        *why = "no valid target surface";
        return false;
    }
    int layer = drawing_active_layer_();
    if (layer < 0) {
        *why = "no visible layer is selected";
        return false;
    }

    /* Capacity BEFORE any work: the whole instance must fit the document. */
    if (s_dr.doc.num_strokes + m->num_strokes > Q2DR_MAX_STROKES
        || s_dr.doc.num_points + m->num_points > Q2DR_MAX_POINTS
        || s_dr.doc.num_effects + m->num_effects > Q2DR_MAX_EFFECTS
        || s_dr.doc.num_regions + m->num_regions > Q2DR_MAX_REGIONS
        || s_dr.doc.num_loops + m->num_loops > Q2DR_MAX_REGIONS * 4
        || s_dr.doc.num_region_points + m->num_rpoints > Q2DR_MAX_REGION_POINTS) {
        *why = "the document has no room for this material";
        return false;
    }

    if (!dr_shape_dev_begin_(&dev, hit->topo_face)) {
        *why = "the surface development failed";
        return false;
    }
    drawing_frame_of_face_(topo, hit->topo_face, &seed_fr);
    {
        float fu, fv;
        drawing_frame_project_(&seed_fr, hit->point, &fu, &fv);
        drawing_unroll_point_(&dev.un, hit->topo_face, fu, fv, &cu, &cv);
    }

    /* Focus the candidate set on the transformed bounding box. */
    {
        float lo_u = 1e30f, hi_u = -1e30f, lo_v = 1e30f, hi_v = -1e30f;
        for (int i = 0; i < m->num_points; i++) {
            float x, y;
            drawing_place_xform_(m->points[i].x, m->points[i].y, &x, &y);
            if (cu + x < lo_u) lo_u = cu + x;
            if (cu + x > hi_u) hi_u = cu + x;
            if (cv + y < lo_v) lo_v = cv + y;
            if (cv + y > hi_v) hi_v = cv + y;
        }
        for (int i = 0; i < m->num_rpoints; i++) {
            float x, y;
            drawing_place_xform_(m->rpoints[i].x, m->rpoints[i].y, &x, &y);
            if (cu + x < lo_u) lo_u = cu + x;
            if (cu + x > hi_u) hi_u = cu + x;
            if (cv + y < lo_v) lo_v = cv + y;
            if (cv + y > hi_v) hi_v = cv + y;
        }
        if (!dr_shape_dev_focus_(&dev, lo_u - 8.0f, hi_u + 8.0f,
                                 lo_v - 8.0f, hi_v + 8.0f)) {
            *why = "the surface development failed";
            goto out;
        }
    }

    /* PLAN: resolve every stroke point onto a face.  Nothing mutates yet. */
    int *pt_face = NULL;
    float *pt_uv = NULL;
    int *rp_face = NULL;
    float *rp_uv = NULL;
    pt_face = Z_Malloc(sizeof(int) * (m->num_points ? m->num_points : 1));
    pt_uv = Z_Malloc(sizeof(float) * 2 *
                     (size_t)(m->num_points ? m->num_points : 1));
    {
        int hint = hit->topo_face;
        for (int i = 0; i < m->num_points; i++) {
            float x, y, fu, fv;
            vec3_t wp;
            drawing_place_xform_(m->points[i].x, m->points[i].y, &x, &y);
            int tf = dr_shape_dev_resolve_(&dev, cu + x, cv + y, hint,
                                           &fu, &fv, wp);
            if (tf < 0) {
                *why = "the material does not fit here: it would leave the "
                       "connected surface or cross a real corner";
                goto out_plan;
            }
            hint = tf;
            pt_face[i] = tf;
            pt_uv[i * 2] = fu;
            pt_uv[i * 2 + 1] = fv;
        }
    }
    /* Contour vertices: each region anchors to the face under its FIRST
     * vertex; every vertex must land on the development (coplanar), and the
     * loop coordinates are expressed in the anchor face's frame. */
    if (m->num_rpoints) {
        rp_face = Z_Malloc(sizeof(int) * m->num_rpoints);
        rp_uv = Z_Malloc(sizeof(float) * 2 * (size_t)m->num_rpoints);
        int hint = hit->topo_face;
        for (int i = 0; i < m->num_rpoints; i++) {
            float x, y, fu, fv;
            vec3_t wp;
            drawing_place_xform_(m->rpoints[i].x, m->rpoints[i].y, &x, &y);
            int tf = dr_shape_dev_resolve_(&dev, cu + x, cv + y, hint,
                                           &fu, &fv, wp);
            if (tf < 0) {
                *why = "the material's contour does not fit here";
                goto out_plan;
            }
            hint = tf;
            rp_face[i] = tf;
            /* stored per-region below, in the anchor face's frame */
            rp_uv[i * 2] = cu + x;
            rp_uv[i * 2 + 1] = cv + y;
        }
    }

    /* COMMIT: one snapshot transaction, fresh ids, no partial state. */
    {
        size_t before_len = 0;
        unsigned char *before = drawing_tx_begin_snapshot_(&before_len);
        if (!before) {
            *why = "could not snapshot the document";
            goto out_plan;
        }
        if (!drawing_doc_reserve_strokes_(&s_dr.doc,
                                          s_dr.doc.num_strokes + m->num_strokes)
            || !drawing_doc_reserve_points_(&s_dr.doc,
                                            s_dr.doc.num_points + m->num_points)
            || (m->num_effects
                && !drawing_doc_reserve_effects_(&s_dr.doc,
                                                 s_dr.doc.num_effects
                                                 + m->num_effects))
            || (m->num_regions
                && !drawing_doc_reserve_regions_(&s_dr.doc,
                                                 s_dr.doc.num_regions
                                                 + m->num_regions))
            || (m->num_loops
                && !drawing_doc_reserve_loops_(&s_dr.doc,
                                               s_dr.doc.num_loops
                                               + m->num_loops))
            || (m->num_rpoints
                && !drawing_doc_reserve_region_points_(&s_dr.doc,
                                                       s_dr.doc.num_region_points
                                                       + m->num_rpoints))) {
            free(before);
            *why = "the document has no room for this material";
            goto out_plan;
        }

        /* Effects: one fresh id per portable effect, sharing preserved. */
        uint32_t eff_map[Q2DRMAT_MAX_EFFECTS + 1];
        memset(eff_map, 0, sizeof(eff_map));
        for (int i = 0; i < m->num_effects; i++) {
            uint32_t id = s_dr.doc.next_effect_id;
            if (!id)
                id = 1;
            q2dr_effect_t *e = &s_dr.doc.effects[s_dr.doc.num_effects];
            memset(e, 0, sizeof(*e));
            e->id = id;
            e->flags = m->effects[i].flags;
            e->blink_hz = m->effects[i].blink_hz;
            e->blink_depth = m->effects[i].blink_depth;
            e->deform_hz = m->effects[i].deform_hz;
            e->deform_wu = m->effects[i].deform_wu;
            /* A fresh deterministic phase for a fresh instance: two placed
             * copies must not blink in perfect lockstep unless they SHARE a
             * group inside one instance. */
            e->phase_seed = drawing_fx_seed_(id);
            s_dr.doc.num_effects++;
            s_dr.doc.next_effect_id = id + 1;
            eff_map[i + 1] = id;
        }

        /* Regions and their loops, anchored per region. */
        uint32_t reg_map[Q2DRMAT_MAX_REGIONS + 1];
        memset(reg_map, 0, sizeof(reg_map));
        for (int i = 0; i < m->num_regions; i++) {
            const q2drmat_region_t *pr = &m->regions[i];
            int anchor_rp = m->loops[pr->first_loop].first_point;
            int anchor_tf = rp_face[anchor_rp];
            q2dr_frame_t unused_fr;
            (void)unused_fr;
            uint32_t id = s_dr.doc.next_region_id;
            if (!id)
                id = 1;
            q2dr_region_t *r = &s_dr.doc.regions[s_dr.doc.num_regions];
            memset(r, 0, sizeof(*r));
            r->id = id;
            r->bsp_face = topo->faces[anchor_tf].bsp_face_index;
            r->first_loop = s_dr.doc.num_loops;
            r->num_loops = pr->num_loops;
            for (int lj = 0; lj < pr->num_loops; lj++) {
                const q2drmat_loop_t *pl = &m->loops[pr->first_loop + lj];
                q2dr_loop_t *l = &s_dr.doc.loops[s_dr.doc.num_loops];
                l->first_point = s_dr.doc.num_region_points;
                l->num_points = pl->num_points;
                l->is_hole = pl->is_hole;
                s_dr.doc.num_loops++;
                for (int pj = 0; pj < pl->num_points; pj++) {
                    int src = pl->first_point + pj;
                    float pu, pv;
                    drawing_unroll_inv_(&dev.un, anchor_tf,
                                        rp_uv[src * 2], rp_uv[src * 2 + 1],
                                        &pu, &pv);
                    q2dr_uv_t *out_rp =
                        &s_dr.doc.region_points[s_dr.doc.num_region_points];
                    out_rp->u = pu;
                    out_rp->v = pv;
                    s_dr.doc.num_region_points++;
                }
            }
            s_dr.doc.num_regions++;
            s_dr.doc.next_region_id = id + 1;
            reg_map[i + 1] = id;
        }

        /* Strokes and points, into the SELECTED layer. */
        uint32_t layer_id = s_dr.doc.layers[layer].id;
        for (int i = 0; i < m->num_strokes; i++) {
            const q2drmat_stroke_t *ps = &m->strokes[i];
            q2dr_stroke_t *s = &s_dr.doc.strokes[s_dr.doc.num_strokes];
            memset(s, 0, sizeof(*s));
            s->layer_id = layer_id;
            s->tool = ps->tool;
            s->shape = ps->shape;
            memcpy(s->rgba, ps->rgba, 4);
            s->size_wu = ps->size_wu * s_place.scale;
            s->hardness = ps->hardness;
            s->opacity = ps->opacity;
            s->first_point = s_dr.doc.num_points;
            s->num_points = ps->num_points;
            s->effect_group = eff_map[ps->effect_index];
            s->region_id = reg_map[ps->region_index];
            for (int pj = 0; pj < ps->num_points; pj++) {
                int src = ps->first_point + pj;
                q2dr_point_t *p = &s_dr.doc.points[s_dr.doc.num_points];
                p->bsp_face = topo->faces[pt_face[src]].bsp_face_index;
                p->u = pt_uv[src * 2];
                p->v = pt_uv[src * 2 + 1];
                p->coverage = m->points[src].coverage;
                s_dr.doc.num_points++;
            }
            s_dr.doc.num_strokes++;
        }

        s_dr.doc.revision++;
        s_dr.doc.dirty = true;
        drawing_tx_commit_snapshot_(before, before_len);
        s_dr.autosave_at_ms = cls.realtime + 1500;
        committed = true;
        s_place.ok++;
    }

out_plan:
    if (pt_face) Z_Free(pt_face);
    if (pt_uv) Z_Free(pt_uv);
    if (rp_face) Z_Free(rp_face);
    if (rp_uv) Z_Free(rp_uv);
out:
    dr_shape_dev_free_(&dev);
    if (!committed && *why)
        s_place.failed++;
    return committed;
}

/* Translucent preview: the SAME transform the click will commit, drawn as a
 * bounded subsample of projected dots.  Editor-only, never published. */
static void drawing_place_preview_(void)
{
    q2px_topo_rayhit_t hit;
    q2dr_shape_dev_t dev;
    q2dr_frame_t fr;
    float cu, cv;

    if (!s_place.armed || s_dr.mode != Q2DR_MODE_PAINT)
        return;
    if (!drawing_pick_(s_dr.cursor_x, s_dr.cursor_y, &hit, NULL))
        return;
    if (!dr_shape_dev_begin_(&dev, hit.topo_face))
        return;
    drawing_frame_of_face_(Q2PX_SurfaceTopology_Get(), hit.topo_face, &fr);
    {
        float fu, fv;
        drawing_frame_project_(&fr, hit.point, &fu, &fv);
        drawing_unroll_point_(&dev.un, hit.topo_face, fu, fv, &cu, &cv);
    }
    {
        const q2drmat_t *m = &s_place.mat;
        int step = m->num_points / 160;
        if (step < 1)
            step = 1;
        float lo_u = 1e30f, hi_u = -1e30f, lo_v = 1e30f, hi_v = -1e30f;
        for (int i = 0; i < m->num_points; i += step) {
            float x, y;
            drawing_place_xform_(m->points[i].x, m->points[i].y, &x, &y);
            if (cu + x < lo_u) lo_u = cu + x;
            if (cu + x > hi_u) hi_u = cu + x;
            if (cv + y < lo_v) lo_v = cv + y;
            if (cv + y > hi_v) hi_v = cv + y;
        }
        dr_shape_dev_focus_(&dev, lo_u - 8.0f, hi_u + 8.0f,
                            lo_v - 8.0f, hi_v + 8.0f);
        for (int i = 0; i < m->num_points; i += step) {
            float x, y;
            drawing_place_xform_(m->points[i].x, m->points[i].y, &x, &y);
            drawing_guide_dev_dot_(&dev, cu + x, cv + y);
        }
    }
    dr_shape_dev_free_(&dev);
}

/* -------- material dialogs: save (name + picker + overwrite) and load ---- */

enum {
    DRM_MODAL_NONE = 0,
    DRM_MODAL_SAVE,          /* type/edit the exact UTF-8 name */
    DRM_MODAL_PICK,          /* pick an EXISTING name into the save dialog */
    DRM_MODAL_OVERWRITE,     /* confirm replacing that name */
    DRM_MODAL_LOAD,          /* choose a material to arm placement */
};
static int  s_mat_modal;
static char s_mat_name[Q2DRMAT_NAME_MAX];
static int  s_mat_name_len;
static int  s_mat_sel, s_mat_scroll;

static void drawing_mat_text_(const char *utf8)
{
    if (s_mat_modal != DRM_MODAL_SAVE || !utf8)
        return;
    size_t n = strlen(utf8);
    if (n == 0 || n > 8)
        return;
    if ((size_t)s_mat_name_len + n + 1 > sizeof(s_mat_name))
        return;
    memcpy(s_mat_name + s_mat_name_len, utf8, n);
    s_mat_name_len += (int)n;
    s_mat_name[s_mat_name_len] = 0;
}

static void drawing_mat_backspace_(void)
{
    while (s_mat_name_len > 0) {
        s_mat_name_len--;
        if (((unsigned char)s_mat_name[s_mat_name_len] & 0xC0) != 0x80)
            break;
    }
    s_mat_name[s_mat_name_len] = 0;
}

static void drawing_mat_modal_open_save_(void)
{
    if (!s_cap.active) {
        drawing_refuse_("Enable «Material creation» first.",
                        "Сначала включи «Создание материала».");
        return;
    }
    if (!drawing_capture_nonempty_()) {
        drawing_refuse_("There is nothing to save yet - draw something.",
                        "Пока нечего сохранять — нарисуй что-нибудь.");
        return;
    }
    drawing_mat_list_build_();
    s_mat_modal = DRM_MODAL_SAVE;
    s_mat_name_len = (int)strlen(s_mat_name);
}

static void drawing_mat_modal_open_load_(void)
{
    drawing_mat_list_build_();
    s_mat_modal = DRM_MODAL_LOAD;
    s_mat_sel = 0;
    s_mat_scroll = 0;
}

/* Committing the save BUILDS the material from the capture at this moment;
 * picking an existing name changes only the NAME, never the values. */
static void drawing_mat_modal_commit_save_(bool overwrite_confirmed)
{
    q2drmat_t m;
    const char *err;
    char msg[192];

    if (!s_mat_name[0]) {
        drawing_refuse_("The material needs a name.",
                        "Материалу нужно имя.");
        return;
    }
    if (!overwrite_confirmed && drawing_mat_exists_(s_mat_name)) {
        s_mat_modal = DRM_MODAL_OVERWRITE;
        return;
    }
    err = drawing_mat_build_from_capture_(&m);
    if (err) {
        Q_snprintf(msg, sizeof(msg), "%s: %s",
                   L_("Cannot save", "Нельзя сохранить"),
                   drawing_edit_reason_display_(err));
        SCR_CenterPrint(msg, false);
        return;
    }
    Q_strlcpy(m.name, s_mat_name, sizeof(m.name));
    if (!drawing_mat_save_(&m, &err)) {
        Q_snprintf(msg, sizeof(msg), "%s (%s)",
                   L_("The material could not be saved",
                      "Материал не сохранился"), err ? err : "?");
        SCR_CenterPrint(msg, false);
    } else {
        Q_snprintf(msg, sizeof(msg), "%s «%s»",
                   L_("Material saved:", "Материал сохранён:"), m.name);
        SCR_CenterPrint(msg, false);
        s_mat_modal = DRM_MODAL_NONE;
    }
    drawing_mat_free_(&m);
}

static void drawing_mat_modal_row_(int idx)
{
    if (idx < 0 || idx >= s_mat_count)
        return;
    if (s_mat_modal == DRM_MODAL_PICK) {
        Q_strlcpy(s_mat_name, s_mat_list[idx].name, sizeof(s_mat_name));
        s_mat_name_len = (int)strlen(s_mat_name);
        s_mat_modal = DRM_MODAL_SAVE;
        return;
    }
    if (s_mat_modal == DRM_MODAL_LOAD) {
        q2drmat_t m;
        const char *why = NULL;
        char msg[192];
        if (!drawing_mat_load_rel_(s_mat_list[idx].rel, &m, &why)) {
            Q_snprintf(msg, sizeof(msg), "%s (%s)",
                       L_("Could not read that material",
                          "Не удалось прочитать материал"), why ? why : "?");
            SCR_CenterPrint(msg, false);
            return;
        }
        drawing_place_disarm_();
        s_place.mat = m;                 /* ownership moves to the armed state */
        s_place.armed = true;
        s_place.scale = 1.0f;
        s_place.rot_deg = 0.0f;
        s_place.mirror = false;
        s_place.ok = s_place.failed = 0;
        drawing_set_mode_(Q2DR_MODE_PAINT);
        s_mat_modal = DRM_MODAL_NONE;
        Q_snprintf(msg, sizeof(msg),
                   L_("Placement armed: «%s». Click surfaces; Esc cancels.",
                      "Размещение «%s»: кликай по поверхностям, Esc — отмена."),
                   s_place.mat.name);
        SCR_CenterPrint(msg, false);
    }
}

static void drawing_mat_modal_primary_(void)
{
    switch (s_mat_modal) {
    case DRM_MODAL_SAVE:      drawing_mat_modal_commit_save_(false); break;
    case DRM_MODAL_OVERWRITE: drawing_mat_modal_commit_save_(true); break;
    case DRM_MODAL_PICK:
    case DRM_MODAL_LOAD:      drawing_mat_modal_row_(s_mat_sel); break;
    default:                  s_mat_modal = DRM_MODAL_NONE; break;
    }
}

static void drawing_mat_modal_cancel_(void)
{
    if (s_mat_modal == DRM_MODAL_OVERWRITE || s_mat_modal == DRM_MODAL_PICK)
        s_mat_modal = DRM_MODAL_SAVE;   /* back to the name, not gone */
    else
        s_mat_modal = DRM_MODAL_NONE;
}

/* Editor close / map change: the material session is editor state. */
static void drawing_materials_session_reset_(void)
{
    drawing_capture_end_();
    drawing_place_disarm_();
    s_mat_modal = DRM_MODAL_NONE;
}

/* ================================================================== */
/* Drawing Authored Surface Dataset (ADR 2026-08-13)                  */
/* ================================================================== */
/* The Drawing twin of the Surface Volumes working-dataset descriptor: ONE
 * persistent bounded manifest of the active Drawing dataset — which preset
 * scope owns it and the complete map-identity list with counts and hashes.
 * Ordinary map entry ADOPTS a per-map working copy only when this descriptor
 * lists it; preset load REPLACES the dataset; a map absent from the active
 * dataset is EXPLICIT EMPTY state, never a stale local file. */

typedef enum {
    Q2DRDS_OWNER_NONE = 0,
    Q2DRDS_OWNER_SHIPPED,
    Q2DRDS_OWNER_USER_MOD,
    Q2DRDS_OWNER_USER_GLOBAL,
    Q2DRDS_OWNER_USER_MUSIC_MOD,
    Q2DRDS_OWNER_USER_MUSIC_GLOBAL,
    Q2DRDS_OWNER_LOCAL,
} q2drds_owner_t;

#define Q2DRDS_PRESET_DIR   "q2pro-x/avfx/surface_drawing/preset/"
#define Q2DRDS_PATH         "q2pro-x/avfx/surface_drawing/dataset.q2drds"
#define Q2DRDS_TMP          Q2DRDS_PATH ".tmp"
#define Q2DRDS_CLEAR_DIR    "q2pro-x/avfx/surface_drawing/clear_undo/"
#define Q2DRDS_CLEAR_JOURNAL Q2DRDS_CLEAR_DIR "journal.txt"
#define Q2DRDS_CLEAR_DESCBAK Q2DRDS_CLEAR_DIR "descriptor.before"
#define Q2DRDS_VERSION      1
#define Q2DRDS_MAX_ENTRIES  256
#define Q2DRDS_MAX_MODS     64
#define Q2DRDS_MAX_BYTES    (512 * 1024)
#define Q2DRDS_PATH_MAX     192

typedef struct {
    char          mod[32], map[32];
    uint32_t      checksum;
    uint32_t      src_generation;   /* owner-storage generation, 0 = local */
    unsigned char src_sha256[32];
    bool          has_local;
    unsigned char local_sha256[32];
    uint32_t      layers, strokes, points;   /* clear/report counts */
} q2drds_entry_t;

typedef struct {
    bool           loaded, corrupt, overflow;
    q2drds_owner_t owner;
    int            slot;
    char           shipped[32];
    uint32_t       epoch, seq;
    int            num_entries;
    q2drds_entry_t entries[Q2DRDS_MAX_ENTRIES];
    int            num_migrated;
    char           migrated[Q2DRDS_MAX_MODS][32];
} q2drds_t;

static q2drds_t s_drds;
static bool s_drds_fx_guard;        /* fixture: in-memory only */

typedef struct {
    char          mod[32], map[32];
    uint32_t      checksum;
    uint32_t      generation;
    unsigned char sha256[32];
} q2drds_ref_t;

/* preset load context */
static bool          s_drds_ctx_open;
static q2drds_owner_t s_drds_ctx_owner;
static int           s_drds_ctx_slot;
static char          s_drds_ctx_shipped[32];
static q2drds_ref_t  s_drds_refs[Q2DRDS_MAX_ENTRIES];
static int           s_drds_num_refs;
static bool          s_drds_ctx_manifest;
static uint32_t      s_drds_ctx_manifest_count;
static unsigned char s_drds_ctx_manifest_sha[32];

static void drds_hex_(const unsigned char *b, int n, char *out)
{
    static const char hexd[] = "0123456789abcdef";
    for (int i = 0; i < n; i++) {
        out[i * 2] = hexd[b[i] >> 4];
        out[i * 2 + 1] = hexd[b[i] & 15];
    }
    out[n * 2] = 0;
}

static bool drds_unhex_(const char *in, int n, unsigned char *out)
{
    for (int i = 0; i < n * 2; i++) {
        char c = in[i];
        int v = (c >= '0' && c <= '9') ? c - '0'
              : (c >= 'a' && c <= 'f') ? c - 'a' + 10
              : (c >= 'A' && c <= 'F') ? c - 'A' + 10 : -1;
        if (v < 0)
            return false;
        if (i & 1)
            out[i / 2] |= (unsigned char)v;
        else
            out[i / 2] = (unsigned char)(v << 4);
    }
    return true;
}

static unsigned drds_owner_path_flags_(q2drds_owner_t owner)
{
    switch (owner) {
    case Q2DRDS_OWNER_SHIPPED:
    case Q2DRDS_OWNER_USER_GLOBAL:
    case Q2DRDS_OWNER_USER_MUSIC_GLOBAL:
        return FS_PATH_BASE;
    default:
        return FS_PATH_GAME;
    }
}

/* Sidecar path of one immutable generation.  Fails CLOSED on truncation. */
static void drds_sidecar_path_(q2drds_owner_t owner, int slot,
                               const char *shipped, const char *mod,
                               const char *map, uint32_t csum,
                               uint32_t generation, char *out, size_t size)
{
    size_t n;
    switch (owner) {
    case Q2DRDS_OWNER_SHIPPED:
        n = Q_snprintf(out, size, Q2DRDS_PRESET_DIR "shipped/%s/%s/%s/%08x-%u"
                       Q2DR_EXT, shipped && shipped[0] ? shipped : "default",
                       mod, map, csum, generation);
        break;
    case Q2DRDS_OWNER_USER_GLOBAL:
        n = Q_snprintf(out, size, Q2DRDS_PRESET_DIR "user/global/%d/%s/%s/%08x-%u"
                       Q2DR_EXT, slot, mod, map, csum, generation);
        break;
    case Q2DRDS_OWNER_USER_MOD:
        n = Q_snprintf(out, size, Q2DRDS_PRESET_DIR "user/mod/%d/%s/%s/%08x-%u"
                       Q2DR_EXT, slot, mod, map, csum, generation);
        break;
    case Q2DRDS_OWNER_USER_MUSIC_GLOBAL:
        n = Q_snprintf(out, size, Q2DRDS_PRESET_DIR "user/music_global/%d/%s/%s/%08x-%u"
                       Q2DR_EXT, slot, mod, map, csum, generation);
        break;
    case Q2DRDS_OWNER_USER_MUSIC_MOD:
        n = Q_snprintf(out, size, Q2DRDS_PRESET_DIR "user/music_mod/%d/%s/%s/%08x-%u"
                       Q2DR_EXT, slot, mod, map, csum, generation);
        break;
    default:
        out[0] = 0;
        return;
    }
    if (n >= size)
        out[0] = 0;                     /* a truncated path is another file */
}

static q2drds_entry_t *drds_find_(const char *mod, const char *map,
                                  uint32_t csum)
{
    for (int i = 0; i < s_drds.num_entries; i++) {
        q2drds_entry_t *e = &s_drds.entries[i];
        if (e->checksum == csum && !strcmp(e->mod, mod)
            && !strcmp(e->map, map))
            return e;
    }
    return NULL;
}

static bool drds_mod_migrated_(const char *mod)
{
    for (int i = 0; i < s_drds.num_migrated; i++)
        if (!strcmp(s_drds.migrated[i], mod))
            return true;
    return false;
}

static size_t drds_render_(char *out, size_t size)
{
    size_t used = 0;
    char ha[65], hb[65];
    used += Q_snprintf(out + used, size - used,
                       "Q2DRDS %d %d %d %s %u %u %d %d\n", Q2DRDS_VERSION,
                       (int)s_drds.owner, s_drds.slot,
                       s_drds.shipped[0] ? s_drds.shipped : "-",
                       s_drds.epoch, s_drds.seq, s_drds.num_entries,
                       s_drds.num_migrated);
    for (int i = 0; i < s_drds.num_entries && used < size; i++) {
        const q2drds_entry_t *e = &s_drds.entries[i];
        if (e->src_generation)
            drds_hex_(e->src_sha256, 32, ha);
        else
            Q_strlcpy(ha, "-", sizeof(ha));
        if (e->has_local)
            drds_hex_(e->local_sha256, 32, hb);
        else
            Q_strlcpy(hb, "-", sizeof(hb));
        used += Q_snprintf(out + used, size - used,
                           "E %s %s %08x %u %s %s %u %u %u\n",
                           e->mod, e->map, e->checksum, e->src_generation,
                           ha, hb, e->layers, e->strokes, e->points);
    }
    for (int i = 0; i < s_drds.num_migrated && used < size; i++)
        used += Q_snprintf(out + used, size - used, "M %s\n",
                           s_drds.migrated[i]);
    used += Q_snprintf(out + used, size - used, "END\n");
    return used;
}

static bool drds_parse_(const char *text, size_t len, q2drds_t *out)
{
    int version = 0, owner = 0, slot = 0, entries = 0, migrated = 0;
    char shipped[64];
    unsigned epoch = 0, seq = 0;
    const char *p = text;
    bool saw_end = false;

    memset(out, 0, sizeof(*out));
    if (len == 0 || len > Q2DRDS_MAX_BYTES)
        return false;
    if (sscanf(p, "Q2DRDS %d %d %d %63s %u %u %d %d",
               &version, &owner, &slot, shipped, &epoch, &seq,
               &entries, &migrated) != 8)
        return false;
    if (version != Q2DRDS_VERSION || entries < 0
        || entries > Q2DRDS_MAX_ENTRIES || migrated < 0
        || migrated > Q2DRDS_MAX_MODS)
        return false;
    if (owner < Q2DRDS_OWNER_NONE || owner > Q2DRDS_OWNER_LOCAL)
        return false;
    out->owner = (q2drds_owner_t)owner;
    out->slot = slot < 0 ? 0 : (slot > 99 ? 99 : slot);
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
            char mod[32], map[32], ha[80], hb[80];
            unsigned csum = 0, gen = 0, layers = 0, strokes = 0, points = 0;
            if (got_e >= entries)
                return false;
            if (sscanf(p, "E %31s %31s %8x %u %79s %79s %u %u %u",
                       mod, map, &csum, &gen, ha, hb, &layers, &strokes,
                       &points) != 9)
                return false;
            if (strpbrk(mod, "/\\:") || strpbrk(map, "/\\:"))
                return false;
            q2drds_entry_t *e = &out->entries[got_e++];
            Q_strlcpy(e->mod, mod, sizeof(e->mod));
            Q_strlcpy(e->map, map, sizeof(e->map));
            e->checksum = csum;
            e->src_generation = gen;
            if (gen) {
                if (strlen(ha) != 64 || !drds_unhex_(ha, 32, e->src_sha256))
                    return false;
            } else if (strcmp(ha, "-")) {
                return false;
            }
            if (!strcmp(hb, "-")) {
                e->has_local = false;
            } else {
                if (strlen(hb) != 64 || !drds_unhex_(hb, 32, e->local_sha256))
                    return false;
                e->has_local = true;
            }
            e->layers = layers;
            e->strokes = strokes;
            e->points = points;
        } else if (!strncmp(p, "M ", 2)) {
            char mod[32];
            if (got_m >= migrated)
                return false;
            if (sscanf(p, "M %31s", mod) != 1 || strpbrk(mod, "/\\:"))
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

static bool drds_commit_(void)
{
    char *buf;
    void *back = NULL;
    qhandle_t f = 0;
    size_t len;
    bool ok = false;

    if (s_drds.corrupt)
        return false;
    s_drds.seq++;
    if (s_drds_fx_guard)
        return true;
    if (!s_fxm_write && Cvar_VariableInteger("q2prox_config_readonly"))
        return false;

    buf = Z_Malloc(Q2DRDS_MAX_BYTES);
    len = drds_render_(buf, Q2DRDS_MAX_BYTES);
    if (len == 0 || len >= Q2DRDS_MAX_BYTES)
        goto out;
    if (FS_OpenFile(Q2DRDS_TMP, &f, FS_MODE_WRITE | FS_PATH_BASE) < 0 || !f)
        goto out;
    if (FS_Write(buf, len, f) != (int)len) {
        FS_CloseFile(f);
        FS_RemoveFileEx(Q2DRDS_TMP, FS_PATH_BASE);
        goto out;
    }
    if (FS_CloseFile(f) != Q_ERR_SUCCESS) {
        FS_RemoveFileEx(Q2DRDS_TMP, FS_PATH_BASE);
        goto out;
    }
    {
        int got = FS_LoadFileEx(Q2DRDS_TMP, &back, FS_TYPE_REAL | FS_PATH_BASE,
                                TAG_FILESYSTEM);
        bool same = got == (int)len && back && memcmp(back, buf, len) == 0;
        if (back)
            FS_FreeFile(back);
        if (!same) {
            FS_RemoveFileEx(Q2DRDS_TMP, FS_PATH_BASE);
            goto out;
        }
    }
    if (FS_ReplaceFileEx(Q2DRDS_TMP, Q2DRDS_PATH, FS_PATH_BASE) != Q_ERR_SUCCESS) {
        FS_RemoveFileEx(Q2DRDS_TMP, FS_PATH_BASE);
        goto out;
    }
    ok = true;
out:
    Z_Free(buf);
    return ok;
}

/* Migrate every valid legacy per-map working copy of the ACTIVE mod, once. */
static void drds_migrate_active_mod_(void)
{
    const char *mod = s_dr.id.valid ? s_dr.id.mod : NULL;
    int count = 0;

    if (!mod || !mod[0] || drds_mod_migrated_(mod))
        return;
    if (s_drds.owner != Q2DRDS_OWNER_NONE && s_drds.owner != Q2DRDS_OWNER_LOCAL)
        return;                          /* a preset dataset supersedes legacy */

    void **files = FS_ListFiles("q2pro-x/surface_drawings", Q2DR_EXT,
                                FS_TYPE_REAL | FS_PATH_GAME | FS_SEARCH_SAVEPATH,
                                &count);
    for (int i = 0; i < count; i++) {
        const char *rel = (const char *)files[i];
        const char *base = strrchr(rel, '/');
        base = base ? base + 1 : rel;
        char map[32];
        unsigned csum = 0;
        const char *at = strrchr(base, '@');
        if (!at || at == base)
            continue;
        size_t n = (size_t)(at - base);
        if (n >= sizeof(map))
            continue;
        memcpy(map, base, n);
        map[n] = 0;
        if (sscanf(at + 1, "%8x", &csum) != 1)
            continue;
        if (drds_find_(mod, map, csum))
            continue;

        size_t len = 0;
        unsigned char *data = drawing_read_file_(rel, &len);
        if (!data)
            continue;
        /* Validate STRUCTURALLY with a synthetic identity: only the mod/map/
         * checksum triple must match the filename; face counts belong to the
         * map's own BSP, which is not loaded here. */
        if (len <= Q2DR_HEADER_BYTES) {
            Z_Free(data);
            continue;
        }
        uint32_t nl = rd_u32_(data + 40), ns = rd_u32_(data + 44),
                 np = rd_u32_(data + 48);
        if (rd_u32_(data) != Q2DR_MAGIC || nl > Q2DR_MAX_LAYERS
            || ns > Q2DR_MAX_STROKES || np > Q2DR_MAX_POINTS) {
            Z_Free(data);
            continue;
        }
        if (s_drds.num_entries >= Q2DRDS_MAX_ENTRIES) {
            Z_Free(data);
            s_drds.overflow = true;
            Com_EPrintf("AVFX drawing: the local dataset exceeds the "
                        "declared cap\n");
            break;
        }
        q2drds_entry_t *e = &s_drds.entries[s_drds.num_entries++];
        memset(e, 0, sizeof(*e));
        Q_strlcpy(e->mod, mod, sizeof(e->mod));
        Q_strlcpy(e->map, map, sizeof(e->map));
        e->checksum = csum;
        e->has_local = true;
        Q2PROX_CfgSha256Raw(data + Q2DR_HEADER_BYTES, len - Q2DR_HEADER_BYTES,
                            e->local_sha256);
        e->layers = nl;
        e->strokes = ns;
        e->points = np;
        Z_Free(data);
    }
    if (files)
        FS_FreeList(files);
    if (!s_drds.overflow && s_drds.num_migrated < Q2DRDS_MAX_MODS)
        Q_strlcpy(s_drds.migrated[s_drds.num_migrated++], mod,
                  sizeof(s_drds.migrated[0]));
    drds_commit_();
}

static void drds_clear_recover_(void);

static void drds_ensure_(void)
{
    static bool recovered;
    if (!s_drds.loaded && !s_drds.corrupt) {
        void *raw = NULL;
        int len = FS_LoadFileEx(Q2DRDS_PATH, &raw,
                                FS_TYPE_REAL | FS_PATH_BASE, TAG_FILESYSTEM);
        if (len > 0 && raw) {
            static q2drds_t parsed;
            if (drds_parse_((const char *)raw, (size_t)len, &parsed)) {
                s_drds = parsed;
            } else {
                s_drds.corrupt = true;
                Com_EPrintf("AVFX drawing: the dataset descriptor was "
                            "rejected (fail closed)\n");
            }
        } else {
            memset(&s_drds, 0, sizeof(s_drds));
            s_drds.loaded = true;
            s_drds.owner = Q2DRDS_OWNER_NONE;
            s_drds.epoch = 1;
        }
        if (raw)
            FS_FreeFile(raw);
    }
    if (s_drds.loaded && !s_drds.corrupt && !recovered && !s_drds_fx_guard) {
        recovered = true;
        drds_clear_recover_();
    }
    if (s_drds.loaded && !s_drds.corrupt && s_dr.id.valid)
        drds_migrate_active_mod_();
}

static void drds_note_local_saved_(const q2dr_identity_t *id,
                                   const unsigned char payload_sha[32],
                                   uint32_t layers, uint32_t strokes,
                                   uint32_t points)
{
    drds_ensure_();
    if (s_drds.corrupt)
        return;
    q2drds_entry_t *e = drds_find_(id->mod, id->map, id->checksum);
    if (!e) {
        if (s_drds.num_entries >= Q2DRDS_MAX_ENTRIES) {
            s_drds.overflow = true;
            return;
        }
        e = &s_drds.entries[s_drds.num_entries++];
        memset(e, 0, sizeof(*e));
        Q_strlcpy(e->mod, id->mod, sizeof(e->mod));
        Q_strlcpy(e->map, id->map, sizeof(e->map));
        e->checksum = id->checksum;
    }
    e->has_local = true;
    memcpy(e->local_sha256, payload_sha, 32);
    e->layers = layers;
    e->strokes = strokes;
    e->points = points;
    drds_commit_();
}

static int drds_adoption_(void)
{
    if (!s_dr.id.valid)
        return 0;
    drds_ensure_();
    if (s_drds.corrupt)
        return 1;                        /* fail closed: explicit empty */
    q2drds_entry_t *e = drds_find_(s_dr.id.mod, s_dr.id.map, s_dr.id.checksum);
    if (!e)
        return 1;
    if (e->has_local)
        return 0;
    if (!e->src_generation)
        return 1;                        /* authored empty */

    /* Materialize the owning generation as the working copy. */
    char rel[Q2DRDS_PATH_MAX];
    void *raw = NULL;
    drds_sidecar_path_(s_drds.owner, s_drds.slot,
                       s_drds.shipped[0] ? s_drds.shipped : NULL,
                       e->mod, e->map, e->checksum, e->src_generation,
                       rel, sizeof(rel));
    int len = rel[0] ? FS_LoadFileEx(rel, &raw,
                                     FS_TYPE_REAL
                                     | drds_owner_path_flags_(s_drds.owner),
                                     TAG_FILESYSTEM) : -1;
    if (len <= Q2DR_HEADER_BYTES || !raw
        || memcmp((unsigned char *)raw + 64, e->src_sha256, 32) != 0) {
        if (raw)
            FS_FreeFile(raw);
        Com_EPrintf("AVFX drawing: the dataset source for this map is "
                    "missing or rejected; the map stays empty\n");
        return 1;
    }
    q2dr_doc_t doc;
    q2dr_editor_state_t ed;
    const char *err = drawing_parse_((unsigned char *)raw, (size_t)len,
                                     &s_dr.id, &doc, &ed);
    FS_FreeFile(raw);
    if (err) {
        Com_EPrintf("AVFX drawing: the dataset source was rejected (%s); "
                    "the map stays empty\n", err);
        return 1;
    }
    drawing_doc_free_(&s_dr.doc);
    s_dr.doc = doc;
    s_dr.doc_loaded = true;
    s_dr.saved_revision = doc.revision;
    drawing_adopt_editor_state_(&ed);
    /* Persist as the working copy so later visits are ordinary local loads. */
    s_dr.doc.dirty = true;
    drawing_request_save_("dataset materialize");
    s_dr.doc.dirty = false;
    return 2;
}

static void drds_totals_(int *maps, uint32_t *layers, uint32_t *strokes,
                         uint32_t *points)
{
    int m = 0;
    uint32_t l = 0, st = 0, p = 0;
    for (int i = 0; i < s_drds.num_entries; i++) {
        const q2drds_entry_t *e = &s_drds.entries[i];
        if (!e->has_local && !e->src_generation)
            continue;
        m++;
        l += e->layers;
        st += e->strokes;
        p += e->points;
    }
    *maps = m;
    *layers = l;
    *strokes = st;
    *points = p;
}

/* -------- the all-map Drawing clear (journaled, one bounded rollback) ---- */

static bool     s_drclear_undo_valid;
static uint32_t s_drclear_undo_seq;
static int      s_drclear_undo_files;
static q2drds_t s_drclear_before_mem;
static int      s_drclear_fail_stage;    /* TEST ONLY, stages 1..5 */

static bool drds_clear_inject_(int stage)
{
    if (s_drclear_fail_stage != stage)
        return false;
    s_drclear_fail_stage = 0;
    return true;
}

static void drds_fs_root_ospath_(char *out, size_t size)
{
    Q_strlcpy(out, fs_gamedir, size);
    char *slash = strrchr(out, '/');
    if (!slash)
        slash = strrchr(out, '\\');
    if (slash)
        *slash = 0;
}

static void drds_local_ospath_(const q2drds_entry_t *e, char *out, size_t size)
{
    q2dr_identity_t id;
    char rel[MAX_QPATH];

    memset(&id, 0, sizeof(id));
    Q_strlcpy(id.mod, e->mod, sizeof(id.mod));
    Q_strlcpy(id.map, e->map, sizeof(id.map));
    id.checksum = e->checksum;
    drawing_doc_path_(&id, rel, sizeof(rel));
    if (s_dr.id.valid && !strcmp(e->mod, s_dr.id.mod)) {
        if (Q_snprintf(out, size, "%s/%s", fs_gamedir, rel) >= size)
            out[0] = 0;
        return;
    }
    char root[MAX_OSPATH];
    drds_fs_root_ospath_(root, sizeof(root));
    if (Q_snprintf(out, size, "%s/%s/%s", root, e->mod, rel) >= size)
        out[0] = 0;
}

static void drds_clear_bak_ospath_(const q2drds_entry_t *e, char *out,
                                   size_t size)
{
    char root[MAX_OSPATH];
    drds_fs_root_ospath_(root, sizeof(root));
    if (Q_snprintf(out, size, "%s/" BASEGAME "/" Q2DRDS_CLEAR_DIR
                   "%s__%s-%08x" Q2DR_EXT, root, e->mod, e->map,
                   e->checksum) >= size)
        out[0] = 0;
}

static bool drds_clear_write_journal_(const char *state, uint32_t seq,
                                      int count, const q2drds_t *from)
{
    const size_t cap = 32 * 1024;
    char *buf = Z_Malloc(cap);
    size_t used = 0;
    qhandle_t f = 0;
    bool ok = false;

    used += Q_snprintf(buf + used, cap - used, "Q2DRCLR 1 %s %u %d\n",
                       state, seq, count);
    for (int i = 0; from && i < from->num_entries && used < cap; i++) {
        const q2drds_entry_t *e = &from->entries[i];
        if (!e->has_local)
            continue;
        used += Q_snprintf(buf + used, cap - used, "F %s %s %08x\n",
                           e->mod, e->map, e->checksum);
    }
    used += Q_snprintf(buf + used, cap - used, "END\n");
    if (used >= cap || drds_clear_inject_(1))
        goto out;
    if (FS_OpenFile(Q2DRDS_CLEAR_JOURNAL, &f, FS_MODE_WRITE | FS_PATH_BASE) < 0
        || !f)
        goto out;
    ok = FS_Write(buf, used, f) == (int)used;
    ok = (FS_CloseFile(f) == Q_ERR_SUCCESS) && ok;
    if (!ok)
        FS_RemoveFileEx(Q2DRDS_CLEAR_JOURNAL, FS_PATH_BASE);
out:
    Z_Free(buf);
    return ok;
}

static void drds_clear_purge_snapshot_(void)
{
    void *raw = NULL;
    int len = FS_LoadFileEx(Q2DRDS_CLEAR_JOURNAL, &raw,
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
                q2drds_entry_t e;
                memset(&e, 0, sizeof(e));
                Q_strlcpy(e.mod, mod, sizeof(e.mod));
                Q_strlcpy(e.map, map, sizeof(e.map));
                e.checksum = csum;
                char bak[MAX_OSPATH];
                drds_clear_bak_ospath_(&e, bak, sizeof(bak));
                if (bak[0])
                    remove(bak);
            }
        }
    }
    if (raw)
        FS_FreeFile(raw);
    FS_RemoveFileEx(Q2DRDS_CLEAR_JOURNAL, FS_PATH_BASE);
    FS_RemoveFileEx(Q2DRDS_CLEAR_DESCBAK, FS_PATH_BASE);
    s_drclear_undo_valid = false;
    s_drclear_undo_files = 0;
}

static bool drds_clear_all_maps_(const char **why)
{
    const char *reason = NULL;
    if (!why)
        why = &reason;
    *why = NULL;

    if (!s_fxm_write && Cvar_VariableInteger("q2prox_config_readonly")) {
        *why = "config write barrier";
        return false;
    }
    drds_ensure_();
    if (s_drds.corrupt) {
        *why = "the dataset descriptor is unreadable";
        return false;
    }
    if (s_drds.overflow) {
        *why = "the working dataset exceeds the declared capacity";
        return false;
    }
    /* Flush the live document into its working copy so the manifest is
     * exact; the async writer owns the snapshot, wait for it. */
    if (s_dr.doc_loaded && s_dr.doc.dirty)
        drawing_request_save_("all-map clear");
    drawing_save_barrier_("all-map clear");

    static q2drds_t before;
    before = s_drds;

    int moved = 0, planned = 0;
    for (int i = 0; i < before.num_entries; i++)
        if (before.entries[i].has_local)
            planned++;

    drds_clear_purge_snapshot_();
    if (!drds_clear_write_journal_("PENDING", before.seq, planned, &before)) {
        *why = "the clear journal could not be written";
        return false;
    }
    {
        void *desc = NULL;
        int dlen = 0;
        bool copied = false;
        if (!s_drds_fx_guard)
            dlen = FS_LoadFileEx(Q2DRDS_PATH, &desc,
                                 FS_TYPE_REAL | FS_PATH_BASE, TAG_FILESYSTEM);
        if (drds_clear_inject_(2)) {
            if (desc)
                FS_FreeFile(desc);
            FS_RemoveFileEx(Q2DRDS_CLEAR_JOURNAL, FS_PATH_BASE);
            *why = "the descriptor could not be copied aside";
            return false;
        }
        if (dlen > 0 && desc) {
            qhandle_t f = 0;
            if (FS_OpenFile(Q2DRDS_CLEAR_DESCBAK, &f,
                            FS_MODE_WRITE | FS_PATH_BASE) >= 0 && f) {
                copied = FS_Write(desc, dlen, f) == dlen;
                copied = (FS_CloseFile(f) == Q_ERR_SUCCESS) && copied;
            }
            FS_FreeFile(desc);
        } else {
            copied = true;
        }
        if (!copied) {
            FS_RemoveFileEx(Q2DRDS_CLEAR_JOURNAL, FS_PATH_BASE);
            FS_RemoveFileEx(Q2DRDS_CLEAR_DESCBAK, FS_PATH_BASE);
            *why = "the descriptor could not be copied aside";
            return false;
        }
    }
    s_drclear_before_mem = before;

    for (int i = 0; i < before.num_entries; i++) {
        const q2drds_entry_t *e = &before.entries[i];
        if (!e->has_local)
            continue;
        char src[MAX_OSPATH], dst[MAX_OSPATH];
        drds_local_ospath_(e, src, sizeof(src));
        drds_clear_bak_ospath_(e, dst, sizeof(dst));
        bool fail = drds_clear_inject_(3) || !src[0] || !dst[0];
        int mret = fail ? -1 : FS_ReplaceFileOsPath(src, dst);
        if (mret != Q_ERR_SUCCESS && !fail) {
            FILE *still = fopen(src, "rb");
            if (still) {
                fclose(still);
                fail = true;
            }
        }
        if (fail) {
            for (int j = 0; j < i; j++) {
                const q2drds_entry_t *r = &before.entries[j];
                if (!r->has_local)
                    continue;
                char rsrc[MAX_OSPATH], rdst[MAX_OSPATH];
                drds_local_ospath_(r, rdst, sizeof(rdst));
                drds_clear_bak_ospath_(r, rsrc, sizeof(rsrc));
                if (rsrc[0] && rdst[0])
                    FS_ReplaceFileOsPath(rsrc, rdst);
            }
            FS_RemoveFileEx(Q2DRDS_CLEAR_JOURNAL, FS_PATH_BASE);
            FS_RemoveFileEx(Q2DRDS_CLEAR_DESCBAK, FS_PATH_BASE);
            *why = "a working file could not be moved; everything was rolled back";
            return false;
        }
        if (mret == Q_ERR_SUCCESS)
            moved++;
    }

    s_drds.num_entries = 0;
    s_drds.epoch++;
    s_drds.overflow = false;
    {
        bool committed = !drds_clear_inject_(4) && drds_commit_();
        if (!committed) {
            s_drds = before;
            for (int j = 0; j < before.num_entries; j++) {
                const q2drds_entry_t *r = &before.entries[j];
                if (!r->has_local)
                    continue;
                char rsrc[MAX_OSPATH], rdst[MAX_OSPATH];
                drds_local_ospath_(r, rdst, sizeof(rdst));
                drds_clear_bak_ospath_(r, rsrc, sizeof(rsrc));
                if (rsrc[0] && rdst[0])
                    FS_ReplaceFileOsPath(rsrc, rdst);
            }
            FS_RemoveFileEx(Q2DRDS_CLEAR_JOURNAL, FS_PATH_BASE);
            FS_RemoveFileEx(Q2DRDS_CLEAR_DESCBAK, FS_PATH_BASE);
            *why = "the empty dataset could not be committed; everything was rolled back";
            return false;
        }
    }

    if (drds_clear_inject_(5)
        || !drds_clear_write_journal_("COMMITTED", s_drds.seq, moved, &before)) {
        drds_clear_purge_snapshot_();
    } else {
        s_drclear_undo_valid = true;
        s_drclear_undo_seq = s_drds.seq;
        s_drclear_undo_files = moved;
    }

    /* The live document becomes empty immediately and STAYS empty. */
    drawing_undo_clear_();
    drawing_doc_free_(&s_dr.doc);
    s_dr.doc.opacity = 1.0f;
    s_dr.doc.next_layer_id = 1;
    s_dr.doc.next_effect_id = 1;
    s_dr.doc.next_region_id = 1;
    s_dr.doc_loaded = true;
    s_dr.doc.revision++;
    s_dr.doc.dirty = false;
    s_dr.saved_revision = s_dr.doc.revision;
    drawing_materials_session_reset_();
    return true;
}

static bool drds_clear_all_maps_undo_(const char **why)
{
    const char *reason = NULL;
    if (!why)
        why = &reason;
    *why = NULL;

    if (!s_fxm_write && Cvar_VariableInteger("q2prox_config_readonly")) {
        *why = "config write barrier";
        return false;
    }
    if (!s_drclear_undo_valid || s_drds.seq != s_drclear_undo_seq) {
        *why = "the rollback snapshot is no longer valid";
        return false;
    }

    if (s_drds_fx_guard) {
        s_drds = s_drclear_before_mem;
        drds_commit_();
    } else {
        static q2drds_t parsed;
        void *desc = NULL;
        int dlen = FS_LoadFileEx(Q2DRDS_CLEAR_DESCBAK, &desc,
                                 FS_TYPE_REAL | FS_PATH_BASE, TAG_FILESYSTEM);
        if (dlen <= 0 || !desc) {
            if (desc)
                FS_FreeFile(desc);
            *why = "the descriptor snapshot is missing";
            return false;
        }
        bool good = drds_parse_((const char *)desc, (size_t)dlen, &parsed);
        FS_FreeFile(desc);
        if (!good) {
            *why = "the descriptor snapshot is unreadable";
            return false;
        }
        s_drds = parsed;
        if (!drds_commit_()) {
            *why = "the restored descriptor could not be committed";
            return false;
        }
    }

    for (int i = 0; i < s_drds.num_entries; i++) {
        const q2drds_entry_t *e = &s_drds.entries[i];
        if (!e->has_local)
            continue;
        char src[MAX_OSPATH], dst[MAX_OSPATH];
        drds_clear_bak_ospath_(e, src, sizeof(src));
        drds_local_ospath_(e, dst, sizeof(dst));
        if (src[0] && dst[0])
            FS_ReplaceFileOsPath(src, dst);
    }
    FS_RemoveFileEx(Q2DRDS_CLEAR_JOURNAL, FS_PATH_BASE);
    FS_RemoveFileEx(Q2DRDS_CLEAR_DESCBAK, FS_PATH_BASE);
    s_drclear_undo_valid = false;

    if (s_dr.id.valid) {
        drawing_load_();
        s_dr.doc.revision++;
        s_dr.doc.dirty = false;
        s_dr.saved_revision = s_dr.doc.revision;
    }
    return true;
}

static void drds_clear_recover_(void)
{
    void *raw = NULL;
    int len = FS_LoadFileEx(Q2DRDS_CLEAR_JOURNAL, &raw,
                            FS_TYPE_REAL | FS_PATH_BASE, TAG_FILESYSTEM);
    if (len <= 0 || !raw) {
        if (raw)
            FS_FreeFile(raw);
        return;
    }
    char state[16];
    unsigned seq = 0;
    int count = 0;
    bool parsed = sscanf((const char *)raw, "Q2DRCLR 1 %15s %u %d",
                         state, &seq, &count) == 3;
    if (!parsed) {
        FS_FreeFile(raw);
        drds_clear_purge_snapshot_();
        return;
    }
    if (!strcmp(state, "COMMITTED")) {
        s_drclear_undo_valid = s_drds.seq == seq;
        s_drclear_undo_seq = seq;
        s_drclear_undo_files = count;
        FS_FreeFile(raw);
        return;
    }
    if (s_drds.seq == seq) {
        const char *p = (const char *)raw;
        while ((p = strchr(p, '\n')) != NULL) {
            p++;
            if (strncmp(p, "F ", 2))
                continue;
            char mod[32], map[32];
            unsigned csum;
            if (sscanf(p, "F %31s %31s %8x", mod, map, &csum) == 3) {
                q2drds_entry_t e;
                memset(&e, 0, sizeof(e));
                Q_strlcpy(e.mod, mod, sizeof(e.mod));
                Q_strlcpy(e.map, map, sizeof(e.map));
                e.checksum = csum;
                char src[MAX_OSPATH], dst[MAX_OSPATH];
                drds_clear_bak_ospath_(&e, src, sizeof(src));
                drds_local_ospath_(&e, dst, sizeof(dst));
                if (src[0] && dst[0])
                    FS_ReplaceFileOsPath(src, dst);
            }
        }
        FS_FreeFile(raw);
        FS_RemoveFileEx(Q2DRDS_CLEAR_JOURNAL, FS_PATH_BASE);
        FS_RemoveFileEx(Q2DRDS_CLEAR_DESCBAK, FS_PATH_BASE);
        return;
    }
    FS_FreeFile(raw);
    s_drclear_undo_valid = s_drds.seq == seq + 1;
    s_drclear_undo_seq = s_drds.seq;
    s_drclear_undo_files = count;
}

/* -------- preset bundle bridge (`// q2dr` metadata) ---------------------- */

static void drds_ref_format_(const q2drds_ref_t *r, char *out, size_t size)
{
    char hex[65];
    drds_hex_(r->sha256, 32, hex);
    Q_snprintf(out, size, "// q2dr %s %s %08x %u %s\n",
               r->mod, r->map, r->checksum, r->generation, hex);
}

static bool drds_ref_parse_(const char *line, q2drds_ref_t *out)
{
    char mod[32], map[32], hex[80];
    unsigned csum = 0, gen = 0;

    memset(out, 0, sizeof(*out));
    if (sscanf(line, "// q2dr %31s %31s %8x %u %79s",
               mod, map, &csum, &gen, hex) != 5)
        return false;
    if (strpbrk(mod, "/\\:") || strpbrk(map, "/\\:"))
        return false;
    if (strlen(hex) != 64 || !drds_unhex_(hex, 32, out->sha256))
        return false;
    Q_strlcpy(out->mod, mod, sizeof(out->mod));
    Q_strlcpy(out->map, map, sizeof(out->map));
    out->checksum = csum;
    out->generation = gen;
    return gen != 0;
}

static bool drds_refs_hash_(unsigned char out_sha[32])
{
    size_t cap = (size_t)Q2DRDS_MAX_ENTRIES * 192 + 1;
    char *buf = Z_Malloc(cap);
    size_t used = 0;

    for (int i = 0; i < s_drds_num_refs; i++) {
        char line[192];
        drds_ref_format_(&s_drds_refs[i], line, sizeof(line));
        size_t n = strlen(line);
        if (used + n >= cap) {
            Z_Free(buf);
            return false;
        }
        memcpy(buf + used, line, n);
        used += n;
    }
    Q2PROX_CfgSha256Raw(buf, used, out_sha);
    Z_Free(buf);
    return true;
}

void CL_AvfxSurfaceDrawing_BeginPresetLoad(int owner, int slot,
                                           const char *shipped_id)
{
    s_drds_ctx_open = true;
    s_drds_ctx_owner = (q2drds_owner_t)owner;
    s_drds_ctx_slot = slot;
    Q_strlcpy(s_drds_ctx_shipped, shipped_id ? shipped_id : "",
              sizeof(s_drds_ctx_shipped));
    s_drds_num_refs = 0;
    s_drds_ctx_manifest = false;
    s_drds_ctx_manifest_count = 0;
    memset(s_drds_ctx_manifest_sha, 0, sizeof(s_drds_ctx_manifest_sha));
}

void CL_AvfxSurfaceDrawing_NotePresetReference(const char *line)
{
    q2drds_ref_t ref;
    if (!s_drds_ctx_open)
        return;
    if (!drds_ref_parse_(line, &ref))
        return;
    if (s_drds_num_refs >= Q2DRDS_MAX_ENTRIES)
        return;
    s_drds_refs[s_drds_num_refs++] = ref;
}

void CL_AvfxSurfaceDrawing_NoteDatasetManifest(const char *line)
{
    unsigned version = 0, count = 0;
    char hex[80];
    if (!s_drds_ctx_open)
        return;
    if (sscanf(line, "// q2dr-set %u %u %79s", &version, &count, hex) != 3)
        return;
    if (version != 1 || count > Q2DRDS_MAX_ENTRIES)
        return;
    if (strlen(hex) != 64 || !drds_unhex_(hex, 32, s_drds_ctx_manifest_sha))
        return;
    s_drds_ctx_manifest = true;
    s_drds_ctx_manifest_count = count;
}

void CL_AvfxSurfaceDrawing_AbortPresetLoad(void)
{
    s_drds_ctx_open = false;
}

/* Validation WITHOUT commitment, so the preset owner can refuse the whole
 * cross-family load while every old state is still untouched. */
bool CL_AvfxSurfaceDrawing_ValidatePresetLoad(void)
{
    if (!s_drds_ctx_open)
        return false;
    if (s_drds_ctx_manifest) {
        unsigned char sha[32];
        if ((uint32_t)s_drds_num_refs != s_drds_ctx_manifest_count
            || !drds_refs_hash_(sha)
            || memcmp(sha, s_drds_ctx_manifest_sha, 32) != 0)
            return false;
    }
    return true;
}

bool CL_AvfxSurfaceDrawing_EndPresetLoad(void)
{
    if (!s_drds_ctx_open)
        return false;
    s_drds_ctx_open = false;
    if (s_drds_ctx_manifest) {
        unsigned char sha[32];
        if ((uint32_t)s_drds_num_refs != s_drds_ctx_manifest_count
            || !drds_refs_hash_(sha)
            || memcmp(sha, s_drds_ctx_manifest_sha, 32) != 0) {
            Com_EPrintf("AVFX drawing: the preset's dataset manifest does "
                        "not match its references; keeping the old dataset\n");
            return false;
        }
    }

    /* REPLACEMENT semantics: the reference set becomes the COMPLETE active
     * Drawing dataset. */
    drds_ensure_();
    if (!s_drds.corrupt) {
        s_drds.owner = s_drds_ctx_owner;
        s_drds.slot = s_drds_ctx_slot;
        Q_strlcpy(s_drds.shipped, s_drds_ctx_shipped, sizeof(s_drds.shipped));
        s_drds.epoch++;
        s_drds.num_entries = 0;
        for (int i = 0; i < s_drds_num_refs
             && s_drds.num_entries < Q2DRDS_MAX_ENTRIES; i++) {
            const q2drds_ref_t *r = &s_drds_refs[i];
            q2drds_entry_t *e = &s_drds.entries[s_drds.num_entries++];
            memset(e, 0, sizeof(*e));
            Q_strlcpy(e->mod, r->mod, sizeof(e->mod));
            Q_strlcpy(e->map, r->map, sizeof(e->map));
            e->checksum = r->checksum;
            e->src_generation = r->generation;
            memcpy(e->src_sha256, r->sha256, 32);
        }
        s_drds.overflow = false;
        drds_commit_();
    }

    /* The current map adopts the new dataset immediately. */
    if (s_dr.id.valid) {
        drawing_raster_barrier_();
        drawing_contour_barrier_();
        drawing_save_barrier_("preset load");
        drawing_undo_clear_();
        drawing_materials_session_reset_();
        drawing_load_();
        s_dr.doc.revision++;
        s_dr.doc.dirty = true;          /* persist the adopted document */
        drawing_request_save_("preset load");
        s_dr.doc.dirty = false;
        s_dr.saved_revision = s_dr.doc.revision;
    }
    return true;
}

/* Stage ONE of the preset save: clone the COMPLETE active Drawing dataset
 * into (owner, slot) as immutable generations and return the cfg metadata
 * block.  Capacity and readability are checked BEFORE the first write. */
bool CL_AvfxSurfaceDrawing_CommitDatasetForPresetSave(int owner_in, int slot,
                                                      char **out_block,
                                                      const char **why)
{
    q2drds_owner_t owner = (q2drds_owner_t)owner_in;
    const char *reason = NULL;
    q2drds_ref_t *new_refs;
    int num_new = 0;

    if (out_block)
        *out_block = NULL;
    if (!why)
        why = &reason;
    *why = NULL;
    if (owner != Q2DRDS_OWNER_USER_MOD && owner != Q2DRDS_OWNER_USER_GLOBAL
        && owner != Q2DRDS_OWNER_USER_MUSIC_MOD
        && owner != Q2DRDS_OWNER_USER_MUSIC_GLOBAL) {
        *why = "shipped slots are read-only";
        return false;
    }
    drds_ensure_();
    if (s_drds.corrupt) {
        *why = "the dataset descriptor is unreadable";
        return false;
    }
    if (s_drds.overflow) {
        *why = "the working dataset exceeds the declared capacity";
        return false;
    }
    /* Flush the live document so the dataset is exact. */
    if (s_dr.doc_loaded && s_dr.doc.dirty)
        drawing_request_save_("preset save");
    drawing_save_barrier_("preset save");

    /* Pass 1: every source must be present BEFORE anything is written. */
    int planned = 0;
    for (int i = 0; i < s_drds.num_entries; i++) {
        const q2drds_entry_t *e = &s_drds.entries[i];
        if (!e->has_local && !e->src_generation)
            continue;
        char rel[Q2DRDS_PATH_MAX];
        unsigned flags;
        if (e->has_local) {
            q2dr_identity_t id;
            memset(&id, 0, sizeof(id));
            Q_strlcpy(id.mod, e->mod, sizeof(id.mod));
            Q_strlcpy(id.map, e->map, sizeof(id.map));
            id.checksum = e->checksum;
            drawing_doc_path_(&id, rel, sizeof(rel));
            flags = FS_PATH_GAME;
        } else {
            drds_sidecar_path_(s_drds.owner, s_drds.slot,
                               s_drds.shipped[0] ? s_drds.shipped : NULL,
                               e->mod, e->map, e->checksum,
                               e->src_generation, rel, sizeof(rel));
            flags = drds_owner_path_flags_(s_drds.owner);
        }
        if (!rel[0] || !FS_FileExistsEx(rel, FS_TYPE_REAL | flags)) {
            *why = "a dataset source file is missing; refusing a partial save";
            return false;
        }
        planned++;
    }
    if (planned > Q2DRDS_MAX_ENTRIES) {
        *why = "the dataset exceeds the declared reference capacity";
        return false;
    }

    /* Pass 2: clone every document into the destination as a NEW generation. */
    new_refs = Z_Malloc(sizeof(*new_refs) * (planned > 0 ? planned : 1));
    for (int i = 0; i < s_drds.num_entries; i++) {
        q2drds_entry_t *e = &s_drds.entries[i];
        if (!e->has_local && !e->src_generation)
            continue;
        char rel[Q2DRDS_PATH_MAX];
        size_t len = 0;
        unsigned char *data;
        if (e->has_local) {
            q2dr_identity_t id;
            memset(&id, 0, sizeof(id));
            Q_strlcpy(id.mod, e->mod, sizeof(id.mod));
            Q_strlcpy(id.map, e->map, sizeof(id.map));
            id.checksum = e->checksum;
            drawing_doc_path_(&id, rel, sizeof(rel));
            data = drawing_read_file_(rel, &len);
        } else {
            drds_sidecar_path_(s_drds.owner, s_drds.slot,
                               s_drds.shipped[0] ? s_drds.shipped : NULL,
                               e->mod, e->map, e->checksum,
                               e->src_generation, rel, sizeof(rel));
            void *raw = NULL;
            int got = FS_LoadFileEx(rel, &raw,
                                    FS_TYPE_REAL
                                    | drds_owner_path_flags_(s_drds.owner),
                                    TAG_FILESYSTEM);
            if (got > 0 && raw) {
                data = Z_Malloc((size_t)got);
                memcpy(data, raw, (size_t)got);
                len = (size_t)got;
                FS_FreeFile(raw);
            } else {
                if (raw)
                    FS_FreeFile(raw);
                data = NULL;
            }
        }
        if (!data || len <= Q2DR_HEADER_BYTES) {
            if (data)
                Z_Free(data);
            Z_Free(new_refs);
            *why = "a dataset source could not be read";
            return false;
        }

        /* Sidecar documents are byte-copies of the source: the identity and
         * payload hash inside stay authoritative; only the FILE (generation)
         * name changes.  Probe the first free generation. */
        uint32_t gen = e->src_generation + 1;
        char dst[Q2DRDS_PATH_MAX];
        unsigned dflags = drds_owner_path_flags_(owner);
        for (int guard = 0; guard < 100000; guard++, gen++) {
            drds_sidecar_path_(owner, slot, NULL, e->mod, e->map, e->checksum,
                               gen, dst, sizeof(dst));
            if (!dst[0])
                break;
            if (!FS_FileExistsEx(dst, FS_TYPE_REAL | dflags))
                break;
        }
        if (!dst[0]) {
            Z_Free(data);
            Z_Free(new_refs);
            *why = "the sidecar path is too long";
            return false;
        }
        /* Transactional write: temp, read back, atomic replace. */
        {
            char tmp[Q2DRDS_PATH_MAX + 8];
            qhandle_t f = 0;
            void *back = NULL;
            bool ok = false;
            Q_snprintf(tmp, sizeof(tmp), "%s.tmp", dst);
            if (FS_OpenFile(tmp, &f, FS_MODE_WRITE | dflags) >= 0 && f) {
                ok = FS_Write(data, len, f) == (int)len;
                ok = (FS_CloseFile(f) == Q_ERR_SUCCESS) && ok;
            }
            if (ok) {
                int got = FS_LoadFileEx(tmp, &back, FS_TYPE_REAL | dflags,
                                        TAG_FILESYSTEM);
                ok = got == (int)len && back && memcmp(back, data, len) == 0;
                if (back)
                    FS_FreeFile(back);
            }
            if (ok)
                ok = FS_ReplaceFileEx(tmp, dst, dflags) == Q_ERR_SUCCESS;
            if (!ok) {
                FS_RemoveFileEx(tmp, dflags);
                Z_Free(data);
                Z_Free(new_refs);
                *why = "a sidecar generation could not be written";
                return false;
            }
        }

        q2drds_ref_t *r = &new_refs[num_new++];
        memset(r, 0, sizeof(*r));
        Q_strlcpy(r->mod, e->mod, sizeof(r->mod));
        Q_strlcpy(r->map, e->map, sizeof(r->map));
        r->checksum = e->checksum;
        r->generation = gen;
        memcpy(r->sha256, data + 64, 32);   /* the payload sha in the header */
        e->src_generation = gen;
        memcpy(e->src_sha256, data + 64, 32);
        Z_Free(data);
    }

    /* Canonical order + the block. */
    if (num_new > 1) {
        for (int i = 0; i < num_new; i++)
            for (int j = i + 1; j < num_new; j++) {
                int c = strcmp(new_refs[i].mod, new_refs[j].mod);
                if (!c)
                    c = strcmp(new_refs[i].map, new_refs[j].map);
                if (c > 0 || (c == 0
                              && new_refs[i].checksum > new_refs[j].checksum)) {
                    q2drds_ref_t t = new_refs[i];
                    new_refs[i] = new_refs[j];
                    new_refs[j] = t;
                }
            }
    }
    {
        size_t cap = (size_t)(num_new + 1) * 192 + 96;
        char *block = Z_Malloc(cap);
        char *lines = Z_Malloc((size_t)(num_new > 0 ? num_new : 1) * 192 + 1);
        size_t used = 0, lat = 0;
        unsigned char sha[32];
        char hex[65];
        for (int i = 0; i < num_new; i++) {
            char line[192];
            drds_ref_format_(&new_refs[i], line, sizeof(line));
            size_t n = strlen(line);
            memcpy(lines + lat, line, n);
            lat += n;
        }
        Q2PROX_CfgSha256Raw(lines, lat, sha);
        drds_hex_(sha, 32, hex);
        used += Q_snprintf(block + used, cap - used,
                           "// q2dr-set 1 %d %s\n", num_new, hex);
        if (lat) {
            memcpy(block + used, lines, lat);
            used += lat;
        }
        block[used] = 0;
        Z_Free(lines);
        if (out_block)
            *out_block = block;
        else
            Z_Free(block);
    }
    Z_Free(new_refs);

    s_drds.owner = owner;
    s_drds.slot = slot;
    s_drds.shipped[0] = 0;
    drds_commit_();
    return true;
}

static int dr_modal_row_(void)
{ return MenuDialog_PixelRow(DR_ROW_H,DR_CELL_H); }
static void dr_modal_label_(int x,int y,int width,const char *text,
    menu_dialog_size_t size,menu_color_role_t color)
{
    if(!s_dr_font)s_dr_font=R_RegisterFont("conchars");
    MenuDialog_PixelText(x,y,width,DR_CELL_W,DR_CELL_H,size,color,COLOR_WHITE,text,s_dr_font);
}
static void dr_modal_text_(int x,int y,int width,const char *text)
{ dr_modal_label_(x,y,width,text,MENU_DIALOG_TEXT,MENU_COLOR_DIALOG_TEXT); }
static void dr_modal_title_(int x,int y,int width,const char *text)
{ dr_modal_label_(x,y,width,text,MENU_DIALOG_TITLE,MENU_COLOR_DIALOG_TITLE); }
static void dr_modal_field_(int x,int y,int width,const char *text)
{ dr_modal_label_(x,y,width,text,MENU_DIALOG_TEXT,MENU_COLOR_DIALOG_FIELD_TEXT); }
static void dr_modal_button_(int x,int y,int w,int h,const char *label,uint32_t fill,int act,int alpha)
{
    bool hot=dr_hover_(x,y,w,h);
    R_DrawFill32(x,y,w,h,MenuColors_Get(hot?MENU_COLOR_DIALOG_SELECTED:MENU_COLOR_DIALOG_BUTTON,fill));
    R_DrawFill32(x,y,w,1,MenuColors_Get(MENU_COLOR_DIALOG_ACCENT,MakeColor(230,230,255,alpha)));
    dr_modal_label_(x+4,y+max(1,(h-MenuDialog_PixelCell(DR_CELL_H,MENU_DIALOG_BUTTON))/2),w-8,label,
        MENU_DIALOG_BUTTON,hot?MENU_COLOR_DIALOG_SELECTED_TEXT:MENU_COLOR_DIALOG_BUTTON_TEXT);
    dr_hit_(x,y,w,h,act);
}

static void drawing_mat_modal_draw_(void)
{
    char line[192];
    const int row=dr_modal_row_();

    if (s_mat_modal == DRM_MODAL_NONE)
        return;

    bool list_modal = s_mat_modal == DRM_MODAL_LOAD
                   || s_mat_modal == DRM_MODAL_PICK;
    int list_rows = 0;
    if (list_modal) {
        list_rows = s_mat_count > 0 ? s_mat_count : 1;
        if (list_rows > 12)
            list_rows = 12;
    }
    list_rows = min(list_rows, max(1, (r_config.height - DR_PAD * 4) / row - 3));
    int rows = list_modal ? 2 + list_rows : 3;
    int mw = min(s_box_w - DR_PAD * 2,r_config.width - DR_PAD * 2);
    int mh = row * rows + DR_PAD * 2 + row;
    int mx = max(DR_PAD,min(s_box_x + DR_PAD,r_config.width - mw - DR_PAD));
    int my = s_box_y + (s_box_h - mh) / 2;
    my = min(my,r_config.height - mh - DR_PAD);
    if (my < DR_PAD)
        my = DR_PAD;

    R_DrawFill32(mx, my, mw, mh, MenuColors_Get(MENU_COLOR_DIALOG_PANEL, MakeColor(20, 22, 30, 248)));
    R_DrawFill32(mx, my, mw, 1, MenuColors_Get(MENU_COLOR_DIALOG_ACCENT, MakeColor(150, 200, 255, 248)));
    R_DrawFill32(mx, my + mh - 1, mw, 1, MenuColors_Get(MENU_COLOR_DIALOG_ACCENT, MakeColor(150, 200, 255, 248)));
    R_DrawFill32(mx, my, 1, mh, MenuColors_Get(MENU_COLOR_DIALOG_ACCENT, MakeColor(150, 200, 255, 248)));
    R_DrawFill32(mx + mw - 1, my, 1, mh, MenuColors_Get(MENU_COLOR_DIALOG_ACCENT, MakeColor(150, 200, 255, 248)));

    int x = mx + DR_PAD, y = my + DR_PAD, w = mw - DR_PAD * 2;

    switch (s_mat_modal) {
    case DRM_MODAL_SAVE:
        dr_modal_title_(x, y, w, L_("Save material (Enter / Esc)",
                               "Сохранить материал (Enter / Esc)"));
        y += row;
        {
            int pw = w / 3;
            R_DrawFill32(x, y, w - pw - 4, row,
                         MenuColors_Get(MENU_COLOR_DIALOG_FIELD, MakeColor(12, 13, 18, 248)));
            Q_snprintf(line, sizeof(line), "%s_", s_mat_name);
            dr_modal_field_(x + 4, y + 2, w - pw - 12, line);
            dr_modal_button_(x + w - pw, y, pw, row,
                    L_("Pick... (Down)", "Выбрать... (Вниз)"),
                    MakeColor(44, 46, 60, 248), DR_ACT_MAT_MODAL_PICK, 248);
            y += row;
        }
        break;
    case DRM_MODAL_OVERWRITE:
        dr_modal_title_(x, y, w, L_("Save material", "Сохранить материал"));
        y += row;
        Q_snprintf(line, sizeof(line),
                   L_("\"%s\" already exists. Overwrite?",
                      "«%s» уже есть. Перезаписать?"), s_mat_name);
        dr_modal_text_(x, y + 2, w, line);
        y += row;
        break;
    case DRM_MODAL_LOAD:
    case DRM_MODAL_PICK:
        Q_snprintf(line, sizeof(line), "%s (%d)",
                   s_mat_modal == DRM_MODAL_LOAD
                       ? L_("Choose material to place",
                            "Выбрать материал для размещения")
                       : L_("Pick a name", "Выбрать название"), s_mat_count);
        dr_modal_title_(x, y + 2, w, line);
        y += row;
        if (s_mat_count <= 0) {
            dr_modal_text_(x, y + 2, w, L_("(no saved materials yet)",
                                               "(сохранённых материалов нет)"));
            y += row;
        } else {
            if (s_mat_sel < s_mat_scroll)
                s_mat_scroll = s_mat_sel;
            if (s_mat_sel >= s_mat_scroll + list_rows)
                s_mat_scroll = s_mat_sel - list_rows + 1;
            if (s_mat_scroll < 0)
                s_mat_scroll = 0;
            if (s_mat_scroll > s_mat_count - list_rows && s_mat_count > list_rows)
                s_mat_scroll = s_mat_count - list_rows;
            for (int i = 0; i < list_rows; i++) {
                int idx = s_mat_scroll + i;
                if (idx >= s_mat_count)
                    break;
                bool selq = idx == s_mat_sel;
                R_DrawFill32(x, y, w, row - 1,
                             selq ? MenuColors_Get(MENU_COLOR_DIALOG_SELECTED, MakeColor(52, 66, 96, 248))
                                  : MenuColors_Get(MENU_COLOR_DIALOG_BUTTON, MakeColor(28, 30, 42, 248)));
                dr_modal_text_(x + 4, y + 2, w - 8, s_mat_list[idx].name);
                dr_hit_(x, y, w, row - 1, DR_ACT_MAT_ROW_BASE + idx);
                y += row;
            }
        }
        break;
    default:
        break;
    }

    {
        int bwid = (mw - DR_PAD * 3) / 2;
        const char *okl = s_mat_modal == DRM_MODAL_OVERWRITE
                        ? L_("Overwrite (Enter)", "Перезаписать (Enter)")
                        : s_mat_modal == DRM_MODAL_SAVE
                        ? L_("Save (Enter)", "Сохранить (Enter)")
                        : L_("Choose (Enter)", "Выбрать (Enter)");
        dr_modal_button_(mx + DR_PAD, my + mh - DR_PAD - row, bwid, row,
                okl, MakeColor(40, 58, 44, 248), DR_ACT_MAT_MODAL_OK, 248);
        dr_modal_button_(mx + DR_PAD * 2 + bwid, my + mh - DR_PAD - row,
                bwid, row, L_("Cancel (Esc)", "Отмена (Esc)"),
                MakeColor(44, 46, 60, 248), DR_ACT_MAT_MODAL_CANCEL, 248);
    }
}

void CL_AvfxSurfaceDrawing_Draw(void)
{
    char line[256];
    int a8;

    if (!s_dr.initialized || !s_dr.editor_open)
        return;

    drawing_layout_();
    s_hits = 0;
    /* NOT reset here: see s_content_w above - the settled width only grows. */

    float alpha = dr_editor_alpha ? dr_editor_alpha->value : 0.92f;
    if (!isfinite(alpha) || alpha < 0.2f) alpha = 0.2f;
    if (alpha > 1.0f) alpha = 1.0f;
    a8 = (int)(alpha * 255.0f);

    R_ClearColor();
    R_DrawFill32(s_box_x, s_box_y, s_box_w, s_box_h, MakeColor(16, 16, 22, a8));
    R_DrawFill32(s_box_x, s_box_y, s_box_w, 1, MakeColor(90, 90, 115, a8));
    R_DrawFill32(s_box_x, s_box_y + s_box_h - 1, s_box_w, 1, MakeColor(90, 90, 115, a8));
    R_DrawFill32(s_box_x, s_box_y, 1, s_box_h, MakeColor(90, 90, 115, a8));
    R_DrawFill32(s_box_x + s_box_w - 1, s_box_y, 1, s_box_h, MakeColor(90, 90, 115, a8));

    const int x = s_box_x + DR_PAD;
    const int w = s_box_w - DR_PAD * 2;
    int y = s_box_y + DR_PAD;

    /* The title bar is the drag handle, so the position cvars are set by
     * MOVING the panel rather than by typing coordinates into the console. */
    dr_hit_(s_box_x, s_box_y, s_box_w, DR_ROW_H, DR_ACT_DRAG);
    drawing_text_(x, y, L_("Drawing", "Рисование"));
    y += DR_ROW_H + 2;

    /* --- mode: the control the whole feel depends on --- */
    dr_row_(x, y, w, L_("Mode", "Режим"),
            s_dr.mode == Q2DR_MODE_PAINT ? L_("Paint", "Рисование")
                                         : L_("Navigate", "Обзор"),
            DR_ACT_MODE, a8);
    y += DR_ROW_H;
    dr_want_w_(x + 4 + dr_cells_(s_dr.mode == Q2DR_MODE_PAINT
                      ? L_("camera frozen - Tab to look around",
                           "камера заморожена - Tab чтобы осмотреться")
                      : L_("camera free - drawing off, Tab to paint",
                           "камера свободна - рисование выкл, Tab чтобы рисовать"))
                 * DR_CELL_W);
    drawing_text_clip_(x + 4, y + 1, w - 8,
                  s_dr.mode == Q2DR_MODE_PAINT
                      ? L_("camera frozen - Tab to look around",
                           "камера заморожена - Tab чтобы осмотреться")
                      : L_("camera free - drawing off, Tab to paint",
                           "камера свободна - рисование выкл, Tab чтобы рисовать"));
    y += DR_ROW_H + 2;

    dr_section_(x, y, w, L_("Brush", "Кисть"), 150, 190, 255, a8);
    y += DR_SEC_H;
    /* --- tool + shape: two dropdowns, unfolded at the end of the frame so
     * the open list is drawn (and hit-tested) above the rows beneath it --- */
    dr_row_(x, y, w, L_("Tool", "Инструмент"), dr_tool_name_(s_dr.tool),
            DR_ACT_TOOL, a8);
    if (s_dropdown == DR_ACT_TOOL) { s_dd_x = x; s_dd_y = y + DR_ROW_H; s_dd_w = w; }
    y += DR_ROW_H;
    dr_row_(x, y, w, L_("Shape", "Форма"), dr_shape_name_(s_dr.shape),
            DR_ACT_SHAPE, a8);
    if (s_dropdown == DR_ACT_SHAPE) { s_dd_x = x; s_dd_y = y + DR_ROW_H; s_dd_w = w; }
    y += DR_ROW_H;

    /* --- the three continuous values, as sliders --- */
    dr_slider_(x, y, w, L_("Size", "Размер"), s_dr.size_wu,
               dr_size_to_t_(s_dr.size_wu), 1, DR_ACT_SLIDER_SIZE, a8);
    y += DR_ROW_H;
    dr_slider_(x, y, w, L_("Hardness", "Жёсткость"), s_dr.hardness,
               s_dr.hardness, 2, DR_ACT_SLIDER_HARD, a8);
    y += DR_ROW_H;
    dr_slider_(x, y, w, L_("Opacity", "Непрозр."), s_dr.opacity,
               (s_dr.opacity - 0.05f) / 0.95f, 2, DR_ACT_SLIDER_ALPHA, a8);
    y += DR_ROW_H;

    dr_row_(x, y, w, L_("Style", "Стиль рисования"),
            dr_style_name_(s_dr.style), DR_ACT_STYLE, a8);
    if (s_dropdown == DR_ACT_STYLE) { s_dd_x = x; s_dd_y = y + DR_ROW_H; s_dd_w = w; }
    y += DR_ROW_H;

    /* --- animation: what the NEXT strokes receive.  The sliders appear only
     * with their own effect, so an editor that animates nothing stays as short
     * as it was before this feature existed. --- */
    y += 2;
    dr_section_(x, y, w, L_("Effects", "Эффекты"), 205, 160, 255, a8);
    y += DR_SEC_H;
    dr_check_(x, y, w, L_("Blink", "Мигание"), s_dr.fx_blink_on,
              DR_ACT_FX_BLINK, a8);
    y += DR_ROW_H;
    if (s_dr.fx_blink_on) {
        dr_slider_(x, y, w, L_("  speed, Hz", "  скорость, Гц"), s_dr.fx_blink_hz,
                   (s_dr.fx_blink_hz - Q2DR_BLINK_HZ_MIN)
                       / (Q2DR_BLINK_HZ_MAX - Q2DR_BLINK_HZ_MIN),
                   2, DR_ACT_SLIDER_BLINK_HZ, a8);
        y += DR_ROW_H;
        dr_slider_(x, y, w, L_("  transparency", "  прозрачность"),
                   s_dr.fx_blink_depth, s_dr.fx_blink_depth, 2,
                   DR_ACT_SLIDER_BLINK_DEPTH, a8);
        y += DR_ROW_H;
    }
    dr_check_(x, y, w, L_("Deformation", "Деформация"), s_dr.fx_deform_on,
              DR_ACT_FX_DEFORM, a8);
    y += DR_ROW_H;
    if (s_dr.fx_deform_on) {
        dr_slider_(x, y, w, L_("  speed, Hz", "  скорость, Гц"), s_dr.fx_deform_hz,
                   (s_dr.fx_deform_hz - Q2DR_DEFORM_HZ_MIN)
                       / (Q2DR_DEFORM_HZ_MAX - Q2DR_DEFORM_HZ_MIN),
                   2, DR_ACT_SLIDER_DEFORM_HZ, a8);
        y += DR_ROW_H;
        dr_slider_(x, y, w, L_("  strength, WU", "  сила, ед."), s_dr.fx_deform_wu,
                   s_dr.fx_deform_wu / Q2DR_DEFORM_WU_MAX, 2,
                   DR_ACT_SLIDER_DEFORM_WU, a8);
        y += DR_ROW_H;
    }
    /* The preview switch sits under both effects, because it is about all of
     * them at once. */
    dr_check_(x, y, w, L_("Play animation", "Включить анимацию"),
              s_dr.fx_preview, DR_ACT_FX_PREVIEW, a8);
    y += DR_ROW_H;
    if (!s_dr.fx_preview) {
        dr_want_w_(x + 4 + dr_cells_(L_("plays when the editor is closed",
                                        "работает при закрытом редакторе"))
                   * DR_CELL_W);
        drawing_text_clip_(x + 4, y + 1, w - 8,
                           L_("plays when the editor is closed",
                              "работает при закрытом редакторе"));
        y += DR_ROW_H;
    }

    /* --- Drawing Materials (ADR 2026-08-13) ----------------------------- */
    dr_section_(x, y, w, L_("Materials", "Материалы"), 150, 200, 255, a8);
    y += DR_SEC_H;
    dr_check_(x, y, w, L_("Create material", "Создание материала"),
              s_cap.active, DR_ACT_MAT_CAPTURE, a8);
    y += DR_ROW_H;
    {
        int bw = w / 2 - 2;
        dr_btn_(x, y, bw, DR_ROW_H - 1,
                L_("Save material", "Сохранить материал"),
                drawing_capture_nonempty_() ? MakeColor(40, 58, 44, a8)
                                            : MakeColor(34, 36, 46, a8),
                DR_ACT_MAT_SAVE, a8);
        dr_btn_(x + bw + 4, y, bw, DR_ROW_H - 1,
                L_("Material...", "Материал..."),
                MakeColor(44, 46, 60, a8), DR_ACT_MAT_LOAD, a8);
        y += DR_ROW_H;
    }
    if (s_place.armed) {
        dr_slider_(x, y, w, L_("Scale", "Масштаб"), s_place.scale,
                   (s_place.scale - 0.25f) / 3.75f, 2,
                   DR_ACT_SLIDER_MAT_SCALE, a8);
        y += DR_ROW_H;
        dr_slider_(x, y, w, L_("Rotation", "Поворот"), s_place.rot_deg,
                   s_place.rot_deg / 360.0f, 1, DR_ACT_SLIDER_MAT_ROT, a8);
        y += DR_ROW_H;
        dr_check_(x, y, w, L_("Mirror", "Зеркально"), s_place.mirror,
                  DR_ACT_MAT_MIRROR, a8);
        y += DR_ROW_H;
        char mline[160];
        Q_snprintf(mline, sizeof(mline), "%s «%s»  %s %u  %s %u",
                   L_("PLACING", "РАЗМЕЩЕНИЕ"), s_place.mat.name,
                   L_("placed", "вставлено"), s_place.ok,
                   L_("refused", "отказов"), s_place.failed);
        drawing_text_clip_(x + 4, y + 1, w - 8, mline);
        y += DR_ROW_H;
    }

    if (s_dr.tool == Q2DR_TOOL_CONTOUR_FILL) {
        dr_section_(x, y, w, L_("Contour fill", "Контурная заливка"),
                    140, 220, 205, a8);
        y += DR_SEC_H;
        dr_slider_(x, y, w, L_("Gap tolerance", "Допуск разрывов"),
                   s_dr.fx_gap_tol_wu, s_dr.fx_gap_tol_wu / Q2DR_GAP_TOL_MAX, 1,
                   DR_ACT_SLIDER_GAP, a8);
        y += DR_ROW_H;
        dr_check_(x, y, w, L_("Fill over inner shapes",
                              "Заливать поверх внутренних фигур"),
                  s_dr.fx_fill_inner, DR_ACT_FILL_INNER, a8);
        y += DR_ROW_H;
        dr_want_w_(x + 4 + dr_cells_(L_("boundary: every visible layer",
                                        "граница: все видимые слои")) * DR_CELL_W);
        drawing_text_clip_(x + 4, y + 1, w - 8,
                           L_("boundary: every visible layer",
                              "граница: все видимые слои"));
        y += DR_ROW_H;
        /* The result of the last click, in the player's language.  A refusal
         * must SAY something: an open contour that silently did nothing is
         * indistinguishable from a broken tool. */
        if (s_pg_bundle_failed) {
            const char *msg = L_("animation does not fit the page budget",
                                 "анимация не помещается в бюджет страниц");
            dr_want_w_(x + 4 + dr_cells_(msg) * DR_CELL_W);
            drawing_text_clip_(x + 4, y + 1, w - 8, msg);
            y += DR_ROW_H;
        }
        if (s_dr.contour_status) {
            char st[160];
            Q_snprintf(st, sizeof(st), "%s (%.1f ms)", s_dr.contour_status,
                       s_dr.contour_us / 1000.0f);
            dr_want_w_(x + 4 + dr_cells_(st) * DR_CELL_W);
            drawing_text_clip_(x + 4, y + 1, w - 8, st);
            y += DR_ROW_H;
        }
    }

    /* --- colour: an arbitrary-colour picker, then quick swatches --- */
    y += 2;
    Q_snprintf(line, sizeof(line), "%s   %3u %3u %3u",
               L_("Colour", "Цвет"), s_dr.rgba[0], s_dr.rgba[1], s_dr.rgba[2]);
    dr_section_(x, y, w, line, 245, 225, 150, a8);
    y += DR_SEC_H;
    {
        /* Saturation/value square + hue strip.  Any colour is reachable; the
         * fixed swatches below stay as quick picks, which is what they were
         * always meant to be. */
        int sq = DR_ROW_H * 4;
        if (sq > w / 2) sq = w / 2;
        int hue_w = max(DR_CELL_W * 2, DR_ROW_H);
        int sw_x = x, sw_y = y;

        /* Draw the square as BLOCKS.  One rectangle per two pixels meant about
         * 20 000 immediate-mode quads EVERY frame while the editor was open,
         * which is what made painting feel like it was lagging.  A 40x40 grid
         * is 1600 and looks the same to pick from. */
        int step = max(sq / 40, 2);
        for (int py = 0; py < sq; py += step) {
            float vv = 1.0f - (float)py / (float)max(sq - 1, 1);
            int hgt = min(step, sq - py);
            for (int px = 0; px < sq; px += step) {
                float ss = (float)px / (float)max(sq - 1, 1);
                uint8_t c[3];
                dr_hsv_to_rgb_(s_pick_h, ss, vv, c);
                R_DrawFill32(sw_x + px, sw_y + py, min(step, sq - px), hgt,
                             MakeColor(c[0], c[1], c[2], a8));
            }
        }
        s_pick_geo[1][0] = sw_x; s_pick_geo[1][1] = sw_y;
        s_pick_geo[1][2] = sq;   s_pick_geo[1][3] = sq;
        dr_hit_(sw_x, sw_y, sq, sq, DR_ACT_PICKER_SV);
        {   /* the current point */
            int mx = sw_x + (int)(s_pick_s * (float)(sq - 1));
            int my = sw_y + (int)((1.0f - s_pick_v) * (float)(sq - 1));
            R_DrawFill32(mx - 3, my, 7, 1, MakeColor(255, 255, 255, a8));
            R_DrawFill32(mx, my - 3, 1, 7, MakeColor(255, 255, 255, a8));
        }

        int hx = sw_x + sq + 6;
        for (int py = 0; py < sq; py += step) {
            uint8_t c[3];
            dr_hsv_to_rgb_((float)py / (float)max(sq - 1, 1), 1.0f, 1.0f, c);
            R_DrawFill32(hx, sw_y + py, hue_w, min(step, sq - py),
                         MakeColor(c[0], c[1], c[2], a8));
        }
        s_pick_geo[0][0] = hx;   s_pick_geo[0][1] = sw_y;
        s_pick_geo[0][2] = hue_w; s_pick_geo[0][3] = sq;
        dr_hit_(hx, sw_y, hue_w, sq, DR_ACT_PICKER_HUE);
        R_DrawFill32(hx, sw_y + (int)(s_pick_h * (float)(sq - 1)), hue_w, 1,
                     MakeColor(255, 255, 255, a8));

        /* current colour + recent */
        int px0 = hx + hue_w + 6;
        int pw = x + w - px0;
        if (pw > 0) {
            R_DrawFill32(px0, sw_y, pw, DR_ROW_H,
                         MakeColor(s_dr.rgba[0], s_dr.rgba[1], s_dr.rgba[2], 255));
            int ry = sw_y + DR_ROW_H + 4;
            int rw = max(pw / DR_RECENT_MAX - 2, 6);
            for (int i = 0; i < s_recent_n; i++)
                dr_btn_(px0 + i * (rw + 2), ry, rw, DR_ROW_H - 4, "",
                        MakeColor(s_recent[i][0], s_recent[i][1], s_recent[i][2], 255),
                        DR_ACT_SWATCH_BASE + Q2DR_SWATCH_COUNT + i, a8);
        }
        y += sq + 4;
    }
    {
        int sw = (w - 11 * 2) / 12;
        if (sw < 8) sw = 8;
        int sh = DR_ROW_H - 2;
        for (int i = 0; i < Q2DR_SWATCH_COUNT; i++) {
            int col = i % 12, row = i / 12;
            int sx = x + col * (sw + 2);
            int sy = y + row * (sh + 2);
            bool cur = s_dr.rgba[0] == s_swatch[i][0]
                    && s_dr.rgba[1] == s_swatch[i][1]
                    && s_dr.rgba[2] == s_swatch[i][2];
            dr_btn_(sx, sy, sw, sh, cur ? "*" : "",
                    MakeColor(s_swatch[i][0], s_swatch[i][1], s_swatch[i][2], 255),
                    DR_ACT_SWATCH_BASE + i, a8);
        }
        y += (sh + 2) * 2 + 2;
    }

    /* --- layers --- */
    dr_section_(x, y, w, L_("Layers", "Слои"), 160, 230, 160, a8);
    y += DR_SEC_H;
    {
        /* A WINDOW into the list: the format allows 256 layers, so the six
         * visible rows scroll with the wheel or the two arrows.  Printing
         * "... N more" and stopping made layers 7..256 unreachable. */
        int total = s_dr.doc.num_layers;
        int maxscroll = total > DR_LAYER_ROWS ? total - DR_LAYER_ROWS : 0;
        if (s_layer_scroll > maxscroll) s_layer_scroll = maxscroll;
        if (s_layer_scroll < 0) s_layer_scroll = 0;
        /* Keep the selection in view; picking a layer must never hide it. */
        if (s_dr.selected_layer >= 0) {
            if (s_dr.selected_layer < s_layer_scroll)
                s_layer_scroll = s_dr.selected_layer;
            else if (s_dr.selected_layer >= s_layer_scroll + DR_LAYER_ROWS)
                s_layer_scroll = s_dr.selected_layer - DR_LAYER_ROWS + 1;
        }
        int aw = DR_CELL_W * 2;
        for (int r = 0; r < DR_LAYER_ROWS; r++) {
            int i = s_layer_scroll + r;
            if (i >= total)
                break;
            const q2dr_layer_t *l = &s_dr.doc.layers[i];
            bool sel = (i == s_dr.selected_layer);
            R_DrawFill32(x, y, w, DR_ROW_H,
                         sel ? MakeColor(60, 70, 110, a8) : MakeColor(24, 26, 34, a8));
            dr_btn_(x + 2, y + 2, DR_CELL_W + 4, DR_ROW_H - 4,
                    l->visible ? "o" : "-",
                    MakeColor(44, 46, 60, a8), DR_ACT_LAYER_VIS_BASE + i, a8);
            drawing_text_clip_(x + DR_CELL_W + 10, y + 2,
                               w - DR_CELL_W - 14, l->name);
            dr_hit_(x + DR_CELL_W + 10, y, w - DR_CELL_W - 10 - aw * 2, DR_ROW_H,
                    DR_ACT_LAYER_BASE + i);
            y += DR_ROW_H;
        }
        if (total == 0) {
            drawing_text_clip_(x + 4, y + 2, w - 8, L_("(none yet)", "(пока нет)"));
            y += DR_ROW_H;
        }
        if (maxscroll > 0) {
            int bw = (w - 6) / 2;
            Q_snprintf(line, sizeof(line), "%d-%d / %d",
                       s_layer_scroll + 1,
                       min(s_layer_scroll + DR_LAYER_ROWS, total), total);
            dr_btn_(x, y, bw, DR_ROW_H - 2, "^",
                    MakeColor(44, 46, 60, a8), DR_ACT_LAYER_SCROLL_UP, a8);
            dr_btn_(x + bw + 6, y, bw, DR_ROW_H - 2, "v",
                    MakeColor(44, 46, 60, a8), DR_ACT_LAYER_SCROLL_DN, a8);
            y += DR_ROW_H;
            drawing_text_clip_(x + 4, y, w - 8, line);
            y += DR_CELL_H + 2;
        }
    }
    {
        int q = (w - 15) / 6;
        dr_btn_(x,              y, q, DR_ROW_H - 2, L_("New", "Новый"),
                MakeColor(44, 46, 60, a8), DR_ACT_LAYER_NEW, a8);
        dr_btn_(x + q + 3,      y, q, DR_ROW_H - 2, L_("Copy", "Копия"),
                MakeColor(44, 46, 60, a8), DR_ACT_LAYER_DUP, a8);
        dr_btn_(x + q * 2 + 6,  y, q, DR_ROW_H - 2, L_("Del", "Удал"),
                MakeColor(44, 46, 60, a8), DR_ACT_LAYER_DEL, a8);
        dr_btn_(x + q * 3 + 9,  y, q, DR_ROW_H - 2, L_("Del all", "Удал.всё"),
                MakeColor(60, 40, 40, a8), DR_ACT_LAYER_DEL_ALL, a8);
        dr_btn_(x + q * 4 + 12, y, q, DR_ROW_H - 2, "^",
                MakeColor(44, 46, 60, a8), DR_ACT_LAYER_UP, a8);
        dr_btn_(x + q * 5 + 15, y, q, DR_ROW_H - 2, "v",
                MakeColor(44, 46, 60, a8), DR_ACT_LAYER_DN, a8);
        y += DR_ROW_H + 2;
    }
    {
        /* The two opacities the TZ asks for, both document state. */
        int li = drawing_active_layer_();
        float la = (li >= 0 && li < s_dr.doc.num_layers)
                 ? s_dr.doc.layers[li].opacity : 1.0f;
        dr_slider_(x, y, w, L_("Layer opacity", "Прозр. слоя"), la, la, 2,
                   DR_ACT_SLIDER_LAYER_ALPHA, a8);
        y += DR_ROW_H;
        dr_slider_(x, y, w, L_("Drawing opacity", "Прозр. рисунка"),
                   s_dr.doc.opacity, s_dr.doc.opacity, 2,
                   DR_ACT_SLIDER_DOC_ALPHA, a8);
        y += DR_ROW_H + 2;
    }

    /* --- history + document --- */
    dr_section_(x, y, w, L_("Actions", "Действия"), 255, 190, 140, a8);
    y += DR_SEC_H;
    {
        int h2 = (w - 3) / 2;
        dr_btn_(x,          y, h2, DR_ROW_H - 2, L_("Undo", "Отменить"),
                MakeColor(44, 46, 60, a8), DR_ACT_UNDO, a8);
        dr_btn_(x + h2 + 3, y, h2, DR_ROW_H - 2, L_("Redo", "Вернуть"),
                MakeColor(44, 46, 60, a8), DR_ACT_REDO, a8);
        y += DR_ROW_H;
        dr_btn_(x,          y, h2, DR_ROW_H - 2, L_("Clear layer", "Очистить слой"),
                MakeColor(60, 40, 40, a8), DR_ACT_CLEAR_LAYER, a8);
        /* TZ 2026-08-13: this clears ONLY the open exact-map document, so it
         * says exactly that — the old «Очистить всё» read as "everything". */
        dr_btn_(x + h2 + 3, y, h2, DR_ROW_H - 2,
                L_("Clear this map", "Очистить эту карту"),
                MakeColor(70, 36, 36, a8), DR_ACT_CLEAR_ALL, a8);
        y += DR_ROW_H;
        if (s_drclear_undo_valid)
            dr_btn_(x, y, w, DR_ROW_H - 2,
                    L_("Undo the all-map clear",
                       "Отменить очистку всех карт"),
                    MakeColor(44, 46, 60, a8), DR_ACT_CLEAR_ALL_MAPS_UNDO, a8);
        else
            dr_btn_(x, y, w, DR_ROW_H - 2,
                    L_("Clear on all maps", "Очистить на всех картах"),
                    MakeColor(70, 36, 36, a8), DR_ACT_CLEAR_ALL_MAPS, a8);
        y += DR_ROW_H;
        dr_btn_(x,          y, h2, DR_ROW_H - 2, L_("Save", "Сохранить"),
                MakeColor(40, 58, 44, a8), DR_ACT_SAVE, a8);
        dr_btn_(x + h2 + 3, y, h2, DR_ROW_H - 2, L_("Close", "Закрыть"),
                MakeColor(44, 46, 60, a8), DR_ACT_CLOSE, a8);
        y += DR_ROW_H + 2;
    }

    /* --- status --- */
    Q_snprintf(line, sizeof(line), "%s@%08x  %d/%d",
               s_dr.id.map, s_dr.id.checksum,
               s_dr.doc.num_strokes, s_dr.doc.num_points);
    drawing_text_clip_(x + 4, y, w - 8, line);
    y += DR_CELL_H + 2;

    const char *state =
        s_dr.save_state == Q2DR_SAVE_RUNNING ? L_("saving...", "сохранение...")
      : s_dr.save_state == Q2DR_SAVE_FAILED  ? L_("save failed", "ошибка сохранения")
      : s_dr.doc.dirty                       ? L_("unsaved changes", "есть несохранённое")
                                             : L_("saved", "сохранено");
    drawing_text_clip_(x + 4, y, w - 8, state);
    y += DR_CELL_H;
    if (s_dr.save_state == Q2DR_SAVE_FAILED && s_dr.save_reason) {
        drawing_text_clip_(x + 4, y, w - 8, s_dr.save_reason);
        y += DR_CELL_H;
    }
    if (s_dr.edit_reason
        && (int)(s_dr.edit_reason_until_ms - (unsigned)cls.realtime) > 0) {
        Q_snprintf(line, sizeof(line), L_("fill rejected: %s", "заливка отклонена: %s"),
                   drawing_edit_reason_display_(s_dr.edit_reason));
        drawing_text_clip_(x + 4, y, w - 8, line);
        y += DR_CELL_H;
    } else if (s_dr.edit_reason) {
        s_dr.edit_reason = NULL;
        s_dr.edit_reason_until_ms = 0;
    }

    /* PERMANENT target-surface line: what the cursor is over right now and,
     * when it is not paintable, why.  A reason that only appears next to the
     * crosshair is invisible the moment the player looks at the panel. */
    {
        q2px_topo_rayhit_t hit;
        const char *why = NULL;
        if (s_dr.mode != Q2DR_MODE_PAINT) {
            Q_snprintf(line, sizeof(line), "%s",
                       L_("target: navigate mode", "цель: режим обзора"));
        } else if (drawing_hit_box_(s_dr.cursor_x, s_dr.cursor_y)) {
            Q_snprintf(line, sizeof(line), "%s",
                       L_("target: over the panel", "цель: над панелью"));
        } else if (drawing_pick_(s_dr.cursor_x, s_dr.cursor_y, &hit, &why)) {
            Q_snprintf(line, sizeof(line),
                       L_("target: face %d  %s", "цель: грань %d  %s"),
                       hit.bsp_face,
                       hit.normal[2] > 0.35f ? L_("floor", "пол")
                     : hit.normal[2] < -0.35f ? L_("ceiling", "потолок")
                                              : L_("wall", "стена"));
        } else {
            Q_snprintf(line, sizeof(line), L_("target: %s", "цель: %s"),
                       why ? why : L_("nothing", "ничего"));
        }
        drawing_text_clip_(x + 4, y, w - 8, line);
        y += DR_CELL_H;
    }

    /* Raster / page preparation, so a big document says what it is doing
     * instead of appearing to do nothing. */
    Q_snprintf(line, sizeof(line),
               L_("pages %d  full %d/%uus  add %d/%uus",
                  "страниц %d  полн %d/%uмкс  дораст %d/%uмкс"),
               s_pg_pub.valid ? s_pg_pub.layers : 0,
               s_pg_full_rebuilds, s_pg_last_full_us,
               s_pg_incremental, s_pg_last_inc_us);
    /* No dr_want_w_ here ON PURPOSE: this line carries live counters, and
     * letting a string that changes every frame set the panel width is what
     * made the panel jitter while painting.  It is clipped instead. */
    drawing_text_clip_(x + 4, y, w - 8, line);
    y += DR_CELL_H;

    /* D10: remember how tall the content actually was, so the next layout can
     * refuse to be shorter than its own UI. */
    {
        int h_now = (y + DR_PAD) - s_box_y;
        if (h_now > s_content_h)
            s_content_h = h_now;
    }

    /* --- an open dropdown, unfolded LAST so it covers the rows under it.
     * The click handler walks the hit list backwards, so being drawn last is
     * also what makes the list win the click. --- */
    if (s_dropdown) {
        int n = dr_dd_count_(s_dropdown);
        int dh = DR_ROW_H * n;
        int dy = s_dd_y;
        if (dy + dh > s_box_y + s_box_h)      /* unfold upwards near the bottom */
            dy = s_dd_y - DR_ROW_H - dh;
        if (dy < s_box_y + DR_ROW_H)
            dy = s_box_y + DR_ROW_H;
        R_DrawFill32(s_dd_x - 1, dy - 1, s_dd_w + 2, dh + 2,
                     MakeColor(120, 128, 160, 250));
        int cur = (s_dropdown == DR_ACT_SHAPE) ? s_dr.shape
                                              : dr_tool_slot_(s_dr.tool);
        for (int i = 0; i < n; i++) {
            int iy = dy + i * DR_ROW_H;
            bool hot = dr_hover_(s_dd_x, iy, s_dd_w, DR_ROW_H);
            R_DrawFill32(s_dd_x, iy, s_dd_w, DR_ROW_H,
                         hot ? MakeColor(64, 74, 112, 250)
                             : (i == cur ? MakeColor(42, 48, 72, 250)
                                         : MakeColor(22, 24, 32, 250)));
            drawing_text_(s_dd_x + 6, iy + 2, dr_dd_option_(s_dropdown, i));
            if (i == cur)
                drawing_text_(s_dd_x + s_dd_w - 4 - DR_CELL_W, iy + 2, "*");
            dr_hit_(s_dd_x, iy, s_dd_w, DR_ROW_H, DR_ACT_DD_PICK_BASE + i);
        }
    }

    /* --- layer rename field --- */
    if (s_rename_active) {
        const int row=dr_modal_row_();
        int mw=min(s_box_w-DR_PAD*2,r_config.width-DR_PAD*2);
        int mh=row*3+DR_PAD*2;
        int mx=max(DR_PAD,min(s_box_x+DR_PAD,r_config.width-mw-DR_PAD));
        int my=max(DR_PAD,min(s_box_y+(s_box_h-mh)/2,r_config.height-mh-DR_PAD));
        R_DrawFill32(mx,my,mw,mh,MenuColors_Get(MENU_COLOR_DIALOG_PANEL,MakeColor(20,22,30,248)));
        R_DrawFill32(mx,my,mw,1,MenuColors_Get(MENU_COLOR_DIALOG_ACCENT,MakeColor(120,150,200,248)));
        dr_modal_title_(mx+DR_PAD,my+DR_PAD,mw-DR_PAD*2,L_("Layer name (Enter / Esc)","Имя слоя (Enter / Esc)"));
        int fy=my+DR_PAD+row;
        R_DrawFill32(mx+DR_PAD,fy,mw-DR_PAD*2,row,MenuColors_Get(MENU_COLOR_DIALOG_FIELD,MakeColor(12,13,18,248)));
        Q_snprintf(line,sizeof(line),"%s_",s_rename_buf);
        dr_modal_field_(mx+DR_PAD+4,fy+2,mw-DR_PAD*2-8,line);
        int bwid=(mw-DR_PAD*3)/2;
        dr_modal_button_(mx+DR_PAD,my+mh-DR_PAD-row+2,bwid,row-2,L_("OK","ОК"),MakeColor(40,58,44,248),DR_ACT_RENAME_OK,248);
        dr_modal_button_(mx+DR_PAD*2+bwid,my+mh-DR_PAD-row+2,bwid,row-2,L_("Cancel","Отмена"),MakeColor(44,46,60,248),DR_ACT_RENAME_CANCEL,248);
    }

    /* Same wrap/row metrics for the visible confirmation and its hit boxes. */
    if (s_confirm_active) {
        const char *msg=L_(s_confirm_en,s_confirm_ru);
        const int row=dr_modal_row_();
        int mw=min(max(220,dr_cells_(msg)*MenuDialog_PixelCell(DR_CELL_W,MENU_DIALOG_TEXT)+DR_PAD*4),r_config.width-DR_PAD*2);
        int rows=MenuDialog_PixelWrap(0,0,mw-DR_PAD*2,DR_CELL_W,DR_CELL_H,row,16,msg,s_dr_font,false);
        int mh=row*(rows+2)+DR_PAD*2;
        int mx=max(DR_PAD,min(s_box_x+(s_box_w-mw)/2,r_config.width-mw-DR_PAD));
        int my=max(DR_PAD,min(s_box_y+(s_box_h-mh)/2,r_config.height-mh-DR_PAD));
        R_DrawFill32(mx,my,mw,mh,MenuColors_Get(MENU_COLOR_DIALOG_PANEL,MakeColor(24,20,20,245)));
        R_DrawFill32(mx,my,mw,1,MenuColors_Get(MENU_COLOR_DIALOG_ACCENT,MakeColor(200,120,120,245)));
        MenuDialog_PixelWrap(mx+DR_PAD,my+DR_PAD,mw-DR_PAD*2,DR_CELL_W,DR_CELL_H,row,16,msg,s_dr_font,true);
        int bwid=(mw-DR_PAD*3)/2;
        dr_modal_button_(mx+DR_PAD,my+mh-DR_PAD-row,bwid,row,L_("Yes","Да"),MakeColor(80,40,40,245),DR_ACT_CONFIRM_YES,245);
        dr_modal_button_(mx+DR_PAD*2+bwid,my+mh-DR_PAD-row,bwid,row,L_("No","Нет"),MakeColor(44,46,60,245),DR_ACT_CONFIRM_NO,245);
    }

    /* --- material dialogs, over everything --- */
    drawing_mat_modal_draw_();

    /* --- the straight-line guide, while the button is held --------------
     * The stroke itself is committed on release, so this is the only thing
     * that tells the player what they are about to get. */
    if (s_line_active)
        drawing_guide_draw_();

    /* --- translucent material preview under the cursor --- */
    if (s_place.armed && !s_confirm_active && s_mat_modal == DRM_MODAL_NONE
        && !drawing_hit_box_(s_dr.cursor_x, s_dr.cursor_y))
        drawing_place_preview_();

    /* --- paint cursor --- */
    if (s_dr.mode == Q2DR_MODE_PAINT && !s_confirm_active
        && !drawing_hit_box_(s_dr.cursor_x, s_dr.cursor_y)) {
        q2px_topo_rayhit_t hit;
        const char *why = NULL;
        bool valid = drawing_pick_(s_dr.cursor_x, s_dr.cursor_y, &hit, &why);
        uint32_t col = valid ? MakeColor(90, 230, 120, 230)
                             : MakeColor(230, 90, 90, 200);
        int cx = s_dr.cursor_x, cy = s_dr.cursor_y;
        R_DrawFill32(cx - 8, cy, 17, 1, col);
        R_DrawFill32(cx, cy - 8, 1, 17, col);
        if (!valid && why)
            drawing_text_(cx + 12, cy + 6, why);
    }
    R_ClearColor();
}

/* ================================================================== */
/* Editor input                                                       */
/* ================================================================== */

/* Bounded motion queue.  Backpressure coalesces intermediate motion while the
 * endpoints are always preserved, so a 1000 Hz pointer can neither grow memory
 * without bound nor leave a stroke tail arriving seconds later. */
static struct { int x, y; } s_motion[Q2DR_MAX_QUEUED_MOTION];

void CL_AvfxSurfaceDrawing_MouseEvent(int x, int y)
{
    if (!s_dr.initialized || !s_dr.editor_open)
        return;

    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (r_config.width  > 0 && x >= r_config.width)  x = r_config.width - 1;
    if (r_config.height > 0 && y >= r_config.height) y = r_config.height - 1;

    s_dr.cursor_x = x;
    s_dr.cursor_y = y;

    /* A slider drag never paints — but it only exists WHILE the button is
     * really down.  Asking the input layer instead of trusting the flag makes
     * the latch fail OPEN: if a release was ever consumed elsewhere, the next
     * motion clears it and drawing keeps working, instead of the editor going
     * permanently dead. */
    if (s_slider_act) {
        if (Key_IsDown(K_MOUSE1)) {
            if (s_slider_act == DR_ACT_PICKER_HUE || s_slider_act == DR_ACT_PICKER_SV)
                drawing_picker_set_(s_slider_act, x, y);
            else
                drawing_slider_set_(s_slider_act, x);
            return;
        }
        s_slider_act = 0;
        drawing_alpha_drag_finish_();
    }

    if (s_drag_active && !Key_IsDown(K_MOUSE1))
        s_drag_active = false;      /* a release that never arrived, released */
    if (s_drag_active) {
        int nx = x - s_drag_dx, ny = y - s_drag_dy;
        if (nx < 0) nx = 0;
        if (ny < 0) ny = 0;
        Cvar_SetInteger(dr_editor_x, nx, FROM_CONSOLE);
        Cvar_SetInteger(dr_editor_y, ny, FROM_CONSOLE);
        return;
    }

    if (!s_dr.painting || s_dr.mode != Q2DR_MODE_PAINT)
        return;

    if (s_dr.queued_motion < Q2DR_MAX_QUEUED_MOTION) {
        s_motion[s_dr.queued_motion].x = x;
        s_motion[s_dr.queued_motion].y = y;
        s_dr.queued_motion++;
    } else {
        /* Full: keep the newest sample as the endpoint rather than dropping it. */
        s_motion[Q2DR_MAX_QUEUED_MOTION - 1].x = x;
        s_motion[Q2DR_MAX_QUEUED_MOTION - 1].y = y;
    }
}

/* Resample the queued screen path at a spacing bounded by the brush radius and
 * pick every resampled point.  A stroke therefore stays smooth at low FPS and
 * with a high-rate mouse without one trace per raw event.  A lost or occluded
 * pick simply breaks the segment; nothing is drawn through empty space. */
/* Turn the press point and the release point into ONE stroke of the chosen
 * style.
 *
 * The outline is walked in SCREEN space and every sample is picked separately,
 * so the figure stays true to the eye and every anchor lands on the face it is
 * really over - a shape crossing a corner is split into face-local fragments
 * exactly like a hand-drawn one, instead of collapsing into a few dots.
 *
 * `emit` is what makes the guide overlay and the committed stroke the same
 * geometry: the preview cannot drift from what the release actually paints.
 */
/* A figure is built ON THE SURFACE, not on the screen.
 *
 * Sampling a screen-space outline through rays looked right from where it was
 * drawn and wrong from anywhere else: perspective turns a screen rectangle
 * into a trapezoid on an oblique wall, and one pixel of ray jitter at a
 * grazing angle bends an edge that should be dead straight (PO, 2026-08-05).
 *
 * So the two ends of the drag are resolved ONCE into the clicked face's own
 * canonical (u,v) plane, the figure is generated there in world units, and
 * each outline point is placed on whatever face actually contains it.  The
 * result is a true rectangle, a true circle and a true ellipse on the wall,
 * independent of where the player stood.
 */
#define Q2DR_SHAPE_MAX_ANCHORS 4000     /* per figure, all edges together */

typedef struct {
    q2dr_frame_t frame;          /* the plane the figure lives in */
    vec3_t  normal;              /* its normal */
    q2dr_shape_dev_t *dev;       /* the development the figure lives on */
    int     last_face;           /* the face the previous point used */
    bool    have;                /* the previous anchor is usable */
    vec3_t  wp;                  /* its world position */
    float   step;                /* world units between samples */
    float   max_gap;             /* world units a capsule may bridge */
    int     budget;              /* anchors left for this figure */
    bool    broke;               /* at least one run ended early */
} q2dr_plane_trace_t;

/* Put one outline point down, on whatever face holds it. */
static void dr_plane_put_(q2dr_plane_trace_t *t, float u, float v)
{
    const q2px_surface_topology_t *topo = Q2PX_SurfaceTopology_Get();
    q2dr_point_t pt;
    vec3_t wp;
    float fu = 0.0f, fv = 0.0f;
    int tf;

    if (t->budget <= 0 || !topo)
        return;
    /* WHICH FACE of the DEVELOPMENT holds this point.  The figure lives in
     * the same domain the contour fill solves in, so a circle on the curved
     * arena wall is a whole circle - generating it in the press face's
     * plane lost every sample past the bend. */
    tf = dr_shape_dev_resolve_(t->dev, u, v, t->last_face, &fu, &fv, wp);
    if (tf < 0) {
        /* Off the surface: END the run.  The raster joins consecutive anchors
         * of one stroke, so leaving it open would draw a bar across the gap. */
        if (t->have && s_stroke_active) {
            drawing_stroke_commit_();
            t->broke = true;
        }
        t->have = false;
        return;
    }
    t->last_face = tf;
    if (!s_stroke_active && !drawing_stroke_begin_())
        return;
    if (t->have && Distance(t->wp, wp) > t->max_gap) {
        /* A jump this big is a different part of the world, not the next
         * step of the outline. */
        drawing_stroke_commit_();
        t->broke = true;
        t->have = false;
        if (!drawing_stroke_begin_())
            return;
    }

    memset(&pt, 0, sizeof(pt));
    pt.bsp_face = topo->faces[tf].bsp_face_index;
    pt.coverage = 1.0f;
    /* The anchor is stored in the canonical frame of ITS OWN face - which is
     * exactly what the inverse of that face's unrolling returns. */
    pt.u = fu;
    pt.v = fv;
    if (pt.bsp_face < 0)
        return;
    if (s_dr.doc.num_points >= Q2DR_MAX_POINTS
        || !drawing_doc_reserve_points_(&s_dr.doc, s_dr.doc.num_points + 1))
        return;
    s_dr.doc.points[s_dr.doc.num_points++] = pt;
    s_dr.doc.strokes[s_stroke_index].num_points++;
    VectorCopy(wp, t->wp);
    t->have = true;
    t->budget--;
}

/* One straight edge of a figure, in plane coordinates. */
static void dr_plane_edge_(q2dr_plane_trace_t *t, float u0, float v0,
                           float u1, float v1)
{
    float du = u1 - u0, dv = v1 - v0;
    float len = sqrtf(du * du + dv * dv);
    int steps = (int)(len / t->step);

    /* The step follows the BRUSH, but a short edge still needs enough anchors
     * to BE an edge: with a 64-unit brush a small rectangle came out as four
     * single points. */
    if (steps < 8) steps = 8;
    if (steps > t->budget) steps = t->budget;
    for (int i = 0; i <= steps; i++) {
        float f = (float)i / (float)steps;
        dr_plane_put_(t, u0 + du * f, v0 + dv * f);
    }
}

static void drawing_shape_commit_(int x1, int y1)
{
    const q2px_surface_topology_t *topo = Q2PX_SurfaceTopology_Get();
    q2dr_plane_trace_t t;
    q2px_topo_rayhit_t hit;
    float u0, v0, u1, v1;

    if (!topo || s_line_face < 0)
        return;

    memset(&t, 0, sizeof(t));
    t.last_face = -1;
    /* The DEVELOPMENT of the surface under the press: the figure may cross
     * face seams, bends and panel borders exactly as the fill does. */
    q2dr_shape_dev_t dev;
    if (!dr_shape_dev_begin_(&dev, s_line_face))
        return;
    t.dev = &dev;
    drawing_frame_of_face_(topo, s_line_face, &t.frame);
    /* The FACE's own normal, not the cross product of the basis: the basis
     * winding can point the other way, and a hint pointing into the wall makes
     * the topology reject every candidate face - so the figure resolved to
     * nothing at all. */
    VectorCopy(topo->faces[s_line_face].normal, t.normal);
    drawing_frame_project_(&t.frame, s_line_world, &u0, &v0);

    /* The far end: its world position projected onto the SAME plane, so an
     * oblique view cannot skew the figure. */
    if (!drawing_pick_(x1, y1, &hit, NULL)) {
        u1 = u0;
        v1 = v0;
    } else {
        dr_shape_dev_endpoint_(&dev, &t.frame, &hit, &u1, &v1);
    }

    t.step = max(s_dr.size_wu * 0.25f, 0.5f);
    t.max_gap = max(s_dr.size_wu * 0.5f, 1.0f);
    t.budget = Q2DR_SHAPE_MAX_ANCHORS;

    float du = u1 - u0, dv = v1 - v0;
    {
        float pad = max(fabsf(du), fabsf(dv)) * 0.5f + t.step + 9.0f;
        dr_shape_dev_focus_(&dev,
                            min(u0, u1) - pad, max(u0, u1) + pad,
                            min(v0, v1) - pad, max(v0, v1) + pad);
    }
    if (du * du + dv * dv < 0.25f) {
        dr_plane_put_(&t, u0, v0);       /* a click is one dot */
        dr_shape_dev_free_(&dev);
        return;
    }

    switch (s_dr.style) {
    case Q2DR_STYLE_CIRCLE:
    case Q2DR_STYLE_ELLIPSE: {
        float cu = u0 + du * 0.5f, cv = v0 + dv * 0.5f;
        float ru = fabsf(du) * 0.5f, rv = fabsf(dv) * 0.5f;
        if (s_dr.style == Q2DR_STYLE_CIRCLE)
            ru = rv = max(ru, rv);
        float peri = 6.2831853f * max(max(ru, rv), 1.0f);
        int steps = (int)(peri / t.step);
        if (steps < 24) steps = 24;
        if (steps > t.budget) steps = t.budget;
        for (int i = 0; i <= steps; i++) {
            float a = 6.2831853f * (float)i / (float)steps;
            dr_plane_put_(&t, cu + ru * cosf(a), cv + rv * sinf(a));
        }
        dr_shape_dev_free_(&dev);
        return;
    }
    case Q2DR_STYLE_SQUARE:
    case Q2DR_STYLE_RECT: {
        float w = du, h = dv;
        if (s_dr.style == Q2DR_STYLE_SQUARE) {
            float side = max(fabsf(du), fabsf(dv));
            w = (du < 0.0f) ? -side : side;
            h = (dv < 0.0f) ? -side : side;
        }
        dr_plane_edge_(&t, u0,     v0,     u0 + w, v0);
        dr_plane_edge_(&t, u0 + w, v0,     u0 + w, v0 + h);
        dr_plane_edge_(&t, u0 + w, v0 + h, u0,     v0 + h);
        dr_plane_edge_(&t, u0,     v0 + h, u0,     v0);
        dr_shape_dev_free_(&dev);
        return;
    }
    default:
        dr_plane_edge_(&t, u0, v0, u1, v1);
        dr_shape_dev_free_(&dev);
        return;
    }
}

static void drawing_consume_motion_(void)
{
    const float spacing = 3.0f;     /* screen pixels between resampled samples */

    /* A straight line is decided by its two ENDS.  The rule lives HERE, with
     * the consumer, so every caller obeys it - a rule that only the frame
     * knew was a rule the fixture could walk straight past. */
    if (s_line_active) {
        s_dr.queued_motion = 0;
        return;
    }
    int budget = Q2DR_MAX_PICKS_PER_FRAME;
    int px = s_stroke_last_x, py = s_stroke_last_y;
    bool have = s_stroke_has_last;

    for (int i = 0; i < s_dr.queued_motion && budget > 0; i++) {
        int tx = s_motion[i].x, ty = s_motion[i].y;
        if (!have) {
            px = tx; py = ty; have = true;
        }
        float dx = (float)(tx - px), dy = (float)(ty - py);
        float len = sqrtf(dx * dx + dy * dy);
        int steps = (int)(len / spacing);
        if (steps < 1) steps = 1;
        if (steps > budget) steps = budget;
        for (int s = 1; s <= steps && budget > 0; s++) {
            float t = (float)s / (float)steps;
            int sx = px + (int)(dx * t);
            int sy = py + (int)(dy * t);
            q2px_topo_rayhit_t hit;
            if (!drawing_hit_box_(sx, sy)
                && drawing_pick_(sx, sy, &hit, NULL))
                drawing_stroke_point_(&hit);
            budget--;
        }
        px = tx; py = ty;
    }

    s_stroke_last_x = px;
    s_stroke_last_y = py;
    s_stroke_has_last = have;
    s_dr.queued_motion = 0;
    s_dr.picks_this_frame = Q2DR_MAX_PICKS_PER_FRAME - budget;
}

/* ------------------------------------------------------------------
 * Toolbox actions.
 *
 * Destructive operations go through one confirmation that NAMES ITS SCOPE, and
 * each of them is a single undoable snapshot transaction — clearing everything
 * by accident must be one Ctrl+Z away, not a lost afternoon. */

static void drawing_mark_editor_dirty_(void)
{
    if (!s_dr.doc_loaded)
        return;
    /* Tool state is not stroke content: it must persist, but it must NOT move
     * the raster revision, or every brush change would rebuild every page. */
    s_dr.doc.dirty = true;
    s_dr.autosave_at_ms = cls.realtime + 1500;
}

static void drawing_confirm_(int act, const char *en, const char *ru)
{
    s_confirm_active = true;
    s_confirm_act = act;
    s_confirm_en = en;
    s_confirm_ru = ru;
}


/* ------------------------------------------------------------------
 * Layer naming.
 *
 * The name is document state, so committing one is a real undoable
 * transaction like every other edit, and it is stored as UTF-8 exactly as
 * typed — the field accepts Russian and English through the same Win32
 * text-event path the console and the menu fields use, so a name survives a
 * save/reload byte for byte. */

static void drawing_rename_open_(int idx)
{
    if (idx < 0 || idx >= s_dr.doc.num_layers)
        return;
    s_rename_active = true;
    s_rename_layer  = idx;
    Q_strlcpy(s_rename_buf, s_dr.doc.layers[idx].name, sizeof(s_rename_buf));
    s_rename_len = (int)strlen(s_rename_buf);
    s_dropdown = 0;
}

static void drawing_rename_commit_(void)
{
    if (!s_rename_active)
        return;
    s_rename_active = false;
    if (s_rename_layer < 0 || s_rename_layer >= s_dr.doc.num_layers)
        return;
    /* An empty field is a cancel, not a nameless layer. */
    if (s_rename_len <= 0)
        return;
    if (!strcmp(s_dr.doc.layers[s_rename_layer].name, s_rename_buf))
        return;                          /* unchanged: no revision, no autosave */

    size_t bl = 0;
    unsigned char *b = drawing_tx_begin_snapshot_(&bl);
    Q_strlcpy(s_dr.doc.layers[s_rename_layer].name, s_rename_buf,
              sizeof(s_dr.doc.layers[s_rename_layer].name));
    s_dr.doc.revision++;
    s_dr.doc.dirty = true;
    drawing_tx_commit_snapshot_(b, bl);
    s_dr.autosave_at_ms = cls.realtime + 1500;
}

/* Append one UTF-8 sequence.  Bounded by the field, and by the 96-byte name
 * the container format states — a partially copied multi-byte sequence would
 * be neither valid UTF-8 nor a name anybody typed, so a sequence is taken
 * whole or not at all. */
static void drawing_rename_text_(const char *utf8)
{
    if (!s_rename_active || !utf8)
        return;
    size_t n = strlen(utf8);
    if (n == 0 || n > 8)
        return;
    if ((size_t)s_rename_len + n + 1 > sizeof(s_rename_buf))
        return;
    memcpy(s_rename_buf + s_rename_len, utf8, n);
    s_rename_len += (int)n;
    s_rename_buf[s_rename_len] = 0;
}

static void drawing_rename_backspace_(void)
{
    /* Remove a whole codepoint: dropping one byte of a Cyrillic letter would
     * leave the field holding invalid UTF-8. */
    while (s_rename_len > 0) {
        s_rename_len--;
        if (((unsigned char)s_rename_buf[s_rename_len] & 0xC0) != 0x80)
            break;
    }
    s_rename_buf[s_rename_len] = 0;
}

static void drawing_layer_delete_(int idx)
{
    if (idx < 0 || idx >= s_dr.doc.num_layers)
        return;
    size_t before_len = 0;
    unsigned char *before = drawing_tx_begin_snapshot_(&before_len);

    uint32_t id = s_dr.doc.layers[idx].id;
    /* Drop the layer's strokes, keeping the remaining anchors packed. */
    int wr_s = 0, wr_p = 0;
    for (int i = 0; i < s_dr.doc.num_strokes; i++) {
        q2dr_stroke_t s = s_dr.doc.strokes[i];
        if (s.layer_id == id)
            continue;
        int first = wr_p;
        for (int k = 0; k < s.num_points; k++)
            s_dr.doc.points[wr_p++] = s_dr.doc.points[s.first_point + k];
        s.first_point = first;
        s_dr.doc.strokes[wr_s++] = s;
    }
    s_dr.doc.num_strokes = wr_s;
    s_dr.doc.num_points = wr_p;

    for (int i = idx; i + 1 < s_dr.doc.num_layers; i++)
        s_dr.doc.layers[i] = s_dr.doc.layers[i + 1];
    s_dr.doc.num_layers--;
    if (s_dr.selected_layer >= s_dr.doc.num_layers)
        s_dr.selected_layer = s_dr.doc.num_layers - 1;
    s_dr.doc.revision++;
    s_dr.doc.dirty = true;
    drawing_tx_commit_snapshot_(before, before_len);
    s_dr.autosave_at_ms = cls.realtime + 1500;
}

static void drawing_layer_move_(int idx, int delta)
{
    int other = idx + delta;
    if (idx < 0 || idx >= s_dr.doc.num_layers
        || other < 0 || other >= s_dr.doc.num_layers)
        return;
    size_t before_len = 0;
    unsigned char *before = drawing_tx_begin_snapshot_(&before_len);
    q2dr_layer_t t = s_dr.doc.layers[idx];
    s_dr.doc.layers[idx] = s_dr.doc.layers[other];
    s_dr.doc.layers[other] = t;
    for (int i = 0; i < s_dr.doc.num_layers; i++)
        s_dr.doc.layers[i].order = i;
    s_dr.selected_layer = other;
    s_dr.doc.revision++;
    s_dr.doc.dirty = true;
    drawing_tx_commit_snapshot_(before, before_len);
    s_dr.autosave_at_ms = cls.realtime + 1500;
}

static void drawing_clear_(bool everything)
{
    size_t before_len = 0;
    unsigned char *before = drawing_tx_begin_snapshot_(&before_len);

    if (everything) {
        s_dr.doc.num_strokes = 0;
        s_dr.doc.num_points = 0;
        s_dr.doc.num_layers = 0;
        s_dr.selected_layer = -1;
    } else {
        int idx = s_dr.selected_layer;
        if (idx < 0 || idx >= s_dr.doc.num_layers) {
            if (before) free(before);
            return;
        }
        uint32_t id = s_dr.doc.layers[idx].id;
        int wr_s = 0, wr_p = 0;
        for (int i = 0; i < s_dr.doc.num_strokes; i++) {
            q2dr_stroke_t s = s_dr.doc.strokes[i];
            if (s.layer_id == id)
                continue;
            int first = wr_p;
            for (int k = 0; k < s.num_points; k++)
                s_dr.doc.points[wr_p++] = s_dr.doc.points[s.first_point + k];
            s.first_point = first;
            s_dr.doc.strokes[wr_s++] = s;
        }
        s_dr.doc.num_strokes = wr_s;
        s_dr.doc.num_points = wr_p;
    }
    s_dr.doc.revision++;
    s_dr.doc.dirty = true;
    drawing_tx_commit_snapshot_(before, before_len);
    s_dr.autosave_at_ms = cls.realtime + 1500;
}

/* One resolution path for the confirmation, shared by the mouse buttons and
 * the keyboard (Enter = yes, Esc = no) — the PO asked for both controls. */
static void drawing_confirm_resolve_(bool yes)
{
    int act = s_confirm_act;
    s_confirm_active = false;
    if (!yes)
        return;
    if (act == DR_ACT_CLEAR_ALL)          drawing_clear_(true);
    else if (act == DR_ACT_LAYER_DEL_ALL) drawing_clear_(true);
    else if (act == DR_ACT_CLEAR_LAYER)   drawing_clear_(false);
    else if (act == DR_ACT_LAYER_DEL)
        drawing_layer_delete_(s_dr.selected_layer);
    else if (act == DR_ACT_CLEAR_ALL_MAPS) {
        const char *why = NULL;
        if (drds_clear_all_maps_(&why))
            SCR_CenterPrint(L_("Drawings cleared on all maps.",
                               "Рисунки очищены на всех картах."), false);
        else {
            static char msg[192];
            Q_snprintf(msg, sizeof(msg), "%s (%s)",
                       L_("Nothing was cleared", "Ничего не очищено"),
                       why ? why : "?");
            SCR_CenterPrint(msg, false);
        }
    }
}

static void drawing_do_action_(int act)
{
    /* Any action other than operating the list itself folds an open dropdown,
     * so the list can never sit over the panel after the player moved on. */
    if (s_dropdown && act != DR_ACT_TOOL && act != DR_ACT_SHAPE
        && act != DR_ACT_STYLE
        && !(act >= DR_ACT_DD_PICK_BASE
             && act < DR_ACT_DD_PICK_BASE + Q2DR_DD_MAX_OPTIONS))
        s_dropdown = 0;

    switch (act) {
    case DR_ACT_MODE:
        drawing_set_mode_(s_dr.mode == Q2DR_MODE_PAINT
                          ? Q2DR_MODE_NAVIGATE : Q2DR_MODE_PAINT);
        return;
    case DR_ACT_TOOL:
    case DR_ACT_SHAPE:
    case DR_ACT_STYLE:
        /* The row is the dropdown handle: clicking it unfolds the list (and
         * clicking it again folds it), never silently advances the value. */
        s_dropdown = (s_dropdown == act) ? 0 : act;
        return;
    /* EVERY slider, not just the first three.  The two opacity rows drew a
     * track and registered a hit, but the action switch did not list them, so
     * a click on them did nothing at all. */
    case DR_ACT_SLIDER_SIZE:
    case DR_ACT_SLIDER_HARD:
    case DR_ACT_SLIDER_ALPHA:
    case DR_ACT_SLIDER_LAYER_ALPHA:
    case DR_ACT_SLIDER_DOC_ALPHA:
    case DR_ACT_SLIDER_BLINK_HZ:
    case DR_ACT_SLIDER_BLINK_DEPTH:
    case DR_ACT_SLIDER_DEFORM_HZ:
    case DR_ACT_SLIDER_DEFORM_WU:
    case DR_ACT_SLIDER_GAP:
    case DR_ACT_SLIDER_MAT_SCALE:
    case DR_ACT_SLIDER_MAT_ROT:
        s_slider_act = act;
        drawing_slider_set_(act, s_dr.cursor_x);
        return;
    case DR_ACT_MAT_CAPTURE:
        if (s_cap.active)
            drawing_capture_end_();      /* the drawing itself stays */
        else
            drawing_capture_begin_();
        return;
    case DR_ACT_MAT_SAVE:
        drawing_mat_modal_open_save_();
        return;
    case DR_ACT_MAT_LOAD:
        drawing_mat_modal_open_load_();
        return;
    case DR_ACT_MAT_MIRROR:
        s_place.mirror = !s_place.mirror;
        return;
    case DR_ACT_FILL_INNER:
        s_dr.fx_fill_inner = !s_dr.fx_fill_inner;
        return;
    case DR_ACT_FX_BLINK:
        s_dr.fx_blink_on = !s_dr.fx_blink_on;
        drawing_fx_flags_changed_();
        drawing_mark_editor_dirty_();
        return;
    case DR_ACT_FX_DEFORM:
        s_dr.fx_deform_on = !s_dr.fx_deform_on;
        drawing_fx_flags_changed_();
        drawing_mark_editor_dirty_();
        return;

    case DR_ACT_FX_PREVIEW:
        /* Presentation only: it changes nothing in the document, so it is not
         * an edit, not a transaction and not a reason to save. */
        s_dr.fx_preview = !s_dr.fx_preview;
        drawing_mark_editor_dirty_();
        return;
    case DR_ACT_RENAME_OK:
        drawing_rename_commit_();
        return;
    case DR_ACT_RENAME_CANCEL:
        s_rename_active = false;
        return;
    case DR_ACT_SIZE_DN:
        s_dr.size_wu = Q_clipf(s_dr.size_wu * 0.8f,
                               Q2DR_BRUSH_MIN_WU, Q2DR_BRUSH_MAX_WU);
        return;
    case DR_ACT_SIZE_UP:
        s_dr.size_wu = Q_clipf(s_dr.size_wu * 1.25f,
                               Q2DR_BRUSH_MIN_WU, Q2DR_BRUSH_MAX_WU);
        return;
    case DR_ACT_HARD_DN: s_dr.hardness = Q_clipf(s_dr.hardness - 0.05f, 0.0f, 1.0f); return;
    case DR_ACT_HARD_UP: s_dr.hardness = Q_clipf(s_dr.hardness + 0.05f, 0.0f, 1.0f); return;
    case DR_ACT_ALPHA_DN: s_dr.opacity = Q_clipf(s_dr.opacity - 0.05f, 0.05f, 1.0f); return;
    case DR_ACT_ALPHA_UP: s_dr.opacity = Q_clipf(s_dr.opacity + 0.05f, 0.05f, 1.0f); return;
    case DR_ACT_UNDO: drawing_undo_(); return;
    case DR_ACT_REDO: drawing_redo_(); return;
    case DR_ACT_LAYER_NEW: {
        /* A layer is document content, so creating one is a real transaction:
         * Ctrl+Z must remove it exactly like it removes a stroke. */
        size_t bl = 0;
        unsigned char *b = drawing_tx_begin_snapshot_(&bl);
        int li = drawing_layer_new_(NULL);
        if (li >= 0) {
            s_dr.selected_layer = li;
            drawing_tx_commit_snapshot_(b, bl);
            s_dr.autosave_at_ms = cls.realtime + 1500;
        } else if (b) {
            free(b);
        }
        return;
    }
    case DR_ACT_LAYER_DUP: {
        int src = s_dr.selected_layer;
        if (src < 0 || src >= s_dr.doc.num_layers)
            return;
        size_t bl = 0;
        unsigned char *b = drawing_tx_begin_snapshot_(&bl);
        char name[96];
        Q_snprintf(name, sizeof(name), "%s%s", s_dr.doc.layers[src].name,
                   CL_MenuRussianDisplayEnabled() ? " (копия)" : " (copy)");
        int li = drawing_layer_new_(name);
        if (li < 0) {
            if (b) free(b);
            return;
        }
        /* Copy the appearance AND every stroke, so a duplicate is a real
         * duplicate rather than an empty row with a similar name. */
        uint32_t new_id = s_dr.doc.layers[li].id;
        uint32_t src_id = s_dr.doc.layers[src].id;
        s_dr.doc.layers[li].visible = s_dr.doc.layers[src].visible;
        s_dr.doc.layers[li].opacity = s_dr.doc.layers[src].opacity;
        int n0 = s_dr.doc.num_strokes;
        for (int i = 0; i < n0; i++) {
            const q2dr_stroke_t *o = &s_dr.doc.strokes[i];
            if (o->layer_id != src_id)
                continue;
            if (!drawing_doc_reserve_strokes_(&s_dr.doc, s_dr.doc.num_strokes + 1))
                break;
            if (!drawing_doc_reserve_points_(&s_dr.doc,
                                             s_dr.doc.num_points + o->num_points))
                break;
            q2dr_stroke_t cp = *o;
            cp.layer_id = new_id;
            cp.first_point = s_dr.doc.num_points;
            memcpy(&s_dr.doc.points[s_dr.doc.num_points],
                   &s_dr.doc.points[o->first_point],
                   sizeof(*s_dr.doc.points) * (size_t)o->num_points);
            s_dr.doc.num_points += o->num_points;
            s_dr.doc.strokes[s_dr.doc.num_strokes++] = cp;
        }
        s_dr.selected_layer = li;
        s_dr.doc.revision++;
        s_dr.doc.dirty = true;
        drawing_tx_commit_snapshot_(b, bl);
        s_dr.autosave_at_ms = cls.realtime + 1500;
        return;
    }
    case DR_ACT_LAYER_SCROLL_UP:
        s_layer_scroll -= DR_LAYER_ROWS;
        if (s_layer_scroll < 0) s_layer_scroll = 0;
        return;
    case DR_ACT_LAYER_SCROLL_DN:
        s_layer_scroll += DR_LAYER_ROWS;
        return;
    case DR_ACT_PICKER_HUE:
    case DR_ACT_PICKER_SV:
        s_slider_act = act;              /* the picker drags like a slider */
        drawing_picker_set_(act, s_dr.cursor_x, s_dr.cursor_y);
        return;
    case DR_ACT_LAYER_DEL:
        if (s_dr.selected_layer >= 0 && s_dr.selected_layer < s_dr.doc.num_layers)
            drawing_confirm_(DR_ACT_LAYER_DEL,
                             "Delete the selected drawing layer?",
                             "Удалить выбранный слой рисунка?");
        return;
    case DR_ACT_LAYER_UP: drawing_layer_move_(s_dr.selected_layer, -1); return;
    case DR_ACT_LAYER_DN: drawing_layer_move_(s_dr.selected_layer, +1); return;
    case DR_ACT_CLEAR_LAYER:
        if (s_dr.selected_layer >= 0 && s_dr.selected_layer < s_dr.doc.num_layers)
            drawing_confirm_(DR_ACT_CLEAR_LAYER,
                             "Clear every stroke on the selected layer?",
                             "Стереть все штрихи выбранного слоя?");
        return;
    case DR_ACT_CLEAR_ALL:
        if (s_dr.doc.num_layers > 0)
            drawing_confirm_(DR_ACT_CLEAR_ALL,
                             "Clear ALL drawings on this map?",
                             "Стереть ВСЕ рисунки на этой карте?");
        return;
    case DR_ACT_LAYER_DEL_ALL:
        if (s_dr.doc.num_layers > 0)
            drawing_confirm_(DR_ACT_LAYER_DEL_ALL,
                             "Delete ALL layers on this map?",
                             "Удалить ВСЕ слои на этой карте?");
        return;
    case DR_ACT_CLEAR_ALL_MAPS: {
        static char en[192], ru[192];
        int cmaps;
        uint32_t clayers, cstrokes, cpoints;
        drds_ensure_();
        if (s_dr.doc_loaded && s_dr.doc.dirty)
            drawing_request_save_("all-map clear confirm");
        drds_totals_(&cmaps, &clayers, &cstrokes, &cpoints);
        Q_snprintf(en, sizeof(en), "Clear drawings on ALL maps? "
                   "(%d maps, %u layers, %u strokes, %u points)",
                   cmaps, clayers, cstrokes, cpoints);
        Q_snprintf(ru, sizeof(ru), "Очистить рисунки на ВСЕХ картах? "
                   "(карт %d, слоёв %u, штрихов %u, точек %u)",
                   cmaps, clayers, cstrokes, cpoints);
        drawing_confirm_(DR_ACT_CLEAR_ALL_MAPS, en, ru);
        return;
    }
    case DR_ACT_CLEAR_ALL_MAPS_UNDO: {
        const char *why = NULL;
        if (drds_clear_all_maps_undo_(&why))
            SCR_CenterPrint(L_("The all-map clear was undone.",
                               "Очистка всех карт отменена."), false);
        else
            SCR_CenterPrint(why ? why
                                : L_("The rollback is no longer valid.",
                                     "Откат уже недоступен."), false);
        return;
    }
    case DR_ACT_DRAG:
        s_drag_active = true;
        s_drag_dx = s_dr.cursor_x - s_box_x;
        s_drag_dy = s_dr.cursor_y - s_box_y;
        return;
    case DR_ACT_SAVE: drawing_request_save_("toolbox save"); return;
    case DR_ACT_CLOSE: drawing_editor_close_(); return;
    default:
        break;
    }

    if (act >= DR_ACT_LAYER_RENAME_BASE) {
        drawing_rename_open_(act - DR_ACT_LAYER_RENAME_BASE);
        return;
    }
    if (act >= DR_ACT_LAYER_VIS_BASE) {
        int i = act - DR_ACT_LAYER_VIS_BASE;
        if (i >= 0 && i < s_dr.doc.num_layers) {
            /* Visibility is document state, so it is a real transaction: it
             * changes what is rasterized and must survive a save. */
            size_t bl = 0;
            unsigned char *b = drawing_tx_begin_snapshot_(&bl);
            s_dr.doc.layers[i].visible = !s_dr.doc.layers[i].visible;
            s_dr.doc.revision++;
            s_dr.doc.dirty = true;
            drawing_tx_commit_snapshot_(b, bl);
            s_dr.autosave_at_ms = cls.realtime + 1500;
        }
        return;
    }
    if (act >= DR_ACT_LAYER_BASE) {
        int i = act - DR_ACT_LAYER_BASE;
        if (i >= 0 && i < s_dr.doc.num_layers) {
            /* Second click on the SAME row inside the double-click window
             * opens the name field; the first click still just selects. */
            bool dbl = (i == s_layer_click_idx)
                    && (unsigned)(cls.realtime - s_layer_click_ms) < 450u;
            s_dr.selected_layer = i;
            s_layer_click_idx = i;
            s_layer_click_ms = cls.realtime;
            if (dbl) {
                s_layer_click_idx = -1;
                drawing_rename_open_(i);
            }
        }
        return;
    }
    if (act >= DR_ACT_DD_PICK_BASE
        && act < DR_ACT_DD_PICK_BASE + Q2DR_DD_MAX_OPTIONS && s_dropdown) {
        int i = act - DR_ACT_DD_PICK_BASE;
        if (s_dropdown == DR_ACT_SHAPE) {
            if (i >= 0 && i < Q2DR_SHAPE_COUNT)
                s_dr.shape = (uint8_t)i;
        } else if (s_dropdown == DR_ACT_STYLE) {
            if (i >= 0 && i < Q2DR_STYLE_COUNT)
                s_dr.style = (uint8_t)i;
        } else if (i >= 0 && i < Q2DR_TOOL_COUNT) {
            s_dr.tool = s_tool_order[i];
        }
        s_dropdown = 0;
        return;
    }
    if (act >= DR_ACT_SWATCH_BASE && act < DR_ACT_SWATCH_BASE + Q2DR_SWATCH_COUNT) {
        drawing_set_colour_(s_swatch[act - DR_ACT_SWATCH_BASE]);
        return;
    }
    if (act >= DR_ACT_SWATCH_BASE + Q2DR_SWATCH_COUNT
        && act < DR_ACT_SWATCH_BASE + Q2DR_SWATCH_COUNT + DR_RECENT_MAX) {
        int i = act - DR_ACT_SWATCH_BASE - Q2DR_SWATCH_COUNT;
        if (i < s_recent_n)
            drawing_set_colour_(s_recent[i]);
        return;
    }
}

static void drawing_ui_click_(void)
{
    for (int i = s_hits - 1; i >= 0; i--) {
        const q2dr_hit_t *h = &s_hit[i];
        if (s_dr.cursor_x < h->x || s_dr.cursor_x >= h->x + h->w
            || s_dr.cursor_y < h->y || s_dr.cursor_y >= h->y + h->h)
            continue;

        if (s_mat_modal != DRM_MODAL_NONE) {
            if (h->act == DR_ACT_MAT_MODAL_OK)
                drawing_mat_modal_primary_();
            else if (h->act == DR_ACT_MAT_MODAL_CANCEL)
                drawing_mat_modal_cancel_();
            else if (h->act == DR_ACT_MAT_MODAL_PICK) {
                s_mat_modal = DRM_MODAL_PICK;
                s_mat_sel = 0;
                s_mat_scroll = 0;
            } else if (h->act >= DR_ACT_MAT_ROW_BASE
                       && h->act < DR_ACT_MAT_ROW_BASE + Q2DRMAT_LIST_MAX) {
                s_mat_sel = h->act - DR_ACT_MAT_ROW_BASE;
                drawing_mat_modal_row_(s_mat_sel);
            }
            return;                     /* the modal owns every click while up */
        }
        if (s_rename_active) {
            if (h->act == DR_ACT_RENAME_OK)          drawing_rename_commit_();
            else if (h->act == DR_ACT_RENAME_CANCEL) s_rename_active = false;
            return;                     /* the field owns every click while up */
        }
        if (s_confirm_active) {
            if (h->act == DR_ACT_CONFIRM_YES)
                drawing_confirm_resolve_(true);
            else if (h->act == DR_ACT_CONFIRM_NO)
                drawing_confirm_resolve_(false);
            return;                     /* the modal owns every click while up */
        }
        drawing_do_action_(h->act);
        return;
    }
}

bool CL_AvfxSurfaceDrawing_KeyEvent(unsigned key, bool down)
{
    if (!s_dr.initialized || !s_dr.editor_open)
        return false;

    /* Console / chat / menu are a HIGHER input priority than this overlay.
     * While one of them is up the editor takes NOTHING — not keys and not mouse
     * buttons.  Letting clicks through meant a press over the world started a
     * stroke behind an open console, which is both a stray edit and a
     * violation of the top-level input order. */
    if (cls.key_dest & (KEY_CONSOLE | KEY_MENU | KEY_MESSAGE))
        return false;

    /* The confirmation owns the keyboard while it is up: Enter confirms,
     * Esc cancels.  Without this, Esc fell through to the generic handler
     * and CLOSED THE EDITOR under the dialog.  The mouse keeps its normal
     * K_MOUSE1 route below, which already knows about the dialog. */
    if (s_confirm_active && key != K_MOUSE1) {
        if (!down)
            return true;
        switch (key) {
        case K_ESCAPE:
            drawing_confirm_resolve_(false);
            return true;
        case K_ENTER:
        case K_KP_ENTER:
            drawing_confirm_resolve_(true);
            return true;
        default:
            return true;   /* the dialog owns the keyboard */
        }
    }

    /* The material dialogs own the keyboard while one is up, exactly like
     * the rename field: mouse-only and keyboard-only paths both work. */
    if (s_mat_modal != DRM_MODAL_NONE) {
        if (!down)
            return true;
        switch (key) {
        case K_ESCAPE:    drawing_mat_modal_cancel_(); break;
        case K_ENTER:
        case K_KP_ENTER:  drawing_mat_modal_primary_(); break;
        case K_BACKSPACE: drawing_mat_backspace_(); break;
        case K_DOWNARROW:
            if (s_mat_modal == DRM_MODAL_SAVE) {
                drawing_mat_list_build_();
                s_mat_modal = DRM_MODAL_PICK;
                s_mat_sel = 0;
                s_mat_scroll = 0;
            } else if (s_mat_sel < s_mat_count - 1) {
                s_mat_sel++;
            }
            break;
        case K_UPARROW:
            if (s_mat_sel > 0)
                s_mat_sel--;
            break;
        case K_MOUSE1:
            drawing_ui_click_();
            break;
        default:
            break;
        }
        return true;
    }

    /* The name field owns the keyboard while it is up: an editor shortcut
     * firing mid-typing would swap the tool under the player's hands. */
    if (s_rename_active) {
        if (!down)
            return true;
        switch (key) {
        case K_ESCAPE:    s_rename_active = false; break;
        case K_ENTER:
        case K_KP_ENTER:  drawing_rename_commit_(); break;
        case K_BACKSPACE: drawing_rename_backspace_(); break;
        case K_MOUSE1:
            if (drawing_hit_box_(s_dr.cursor_x, s_dr.cursor_y))
                drawing_ui_click_();
            break;
        default:
            break;
        }
        return true;
    }

    switch (key) {
    case K_ESCAPE:
        if (down) {
            /* Esc closes what is open, innermost first. */
            if (s_dropdown)
                s_dropdown = 0;
            else if (s_place.armed)
                drawing_place_disarm_();
            else
                drawing_editor_close_();
        }
        return true;

    case K_MOUSE2:
        /* The right button cancels an armed placement, like the volume
         * stamp; otherwise it stays with the game binds. */
        if (down && s_place.armed) {
            drawing_place_disarm_();
            return true;
        }
        return false;

    case K_TAB:
        if (down)
            drawing_set_mode_(s_dr.mode == Q2DR_MODE_PAINT
                              ? Q2DR_MODE_NAVIGATE : Q2DR_MODE_PAINT);
        return true;

    case K_MOUSE1:
        /* RELEASE FIRST, before any early return.  Every grab the toolbox can
         * start - the panel drag, a slider, the colour picker - ends when the
         * button comes up, and it must end even though the cursor is sitting
         * over the panel (it always is, the panel followed the cursor) or over
         * a confirmation.  Testing the hit box before releasing is what made
         * the panel stick to the mouse until Esc. */
        if (!down) {
            bool had = s_drag_active || s_slider_act != 0;
            s_drag_active = false;
            s_slider_act = 0;
            drawing_alpha_drag_finish_();
            if (had)
                return true;
        }
        /* A click over the toolbox operates the UI and NEVER paints behind it,
         * in either mode.  The confirmation, while up, owns every click. */
        if (down && (s_confirm_active
                     || drawing_hit_box_(s_dr.cursor_x, s_dr.cursor_y))) {
            drawing_ui_click_();
            return true;
        }
        if (down && s_dropdown) {
            s_dropdown = 0;                    /* a click outside folds the list */
            return true;
        }
        if (s_confirm_active || drawing_hit_box_(s_dr.cursor_x, s_dr.cursor_y))
            return true;
        if (s_dr.mode != Q2DR_MODE_PAINT)
            return true;                       /* Navigate never paints */
        if (down) {
            if (s_place.armed) {
                /* One click, one atomic material instance; the stamp stays
                 * armed for the next click.  A refused click reports its
                 * exact reason and mutates nothing. */
                q2px_topo_rayhit_t hit;
                const char *why = NULL;
                if (!drawing_pick_(s_dr.cursor_x, s_dr.cursor_y, &hit, &why)) {
                    s_place.failed++;
                    drawing_refuse_("That is not a paintable surface.",
                                    "Это не подходящая поверхность.");
                } else if (!drawing_place_at_(&hit, &why)) {
                    char msg[192];
                    Q_snprintf(msg, sizeof(msg), "%s (%s)",
                               L_("The material was not placed",
                                  "Материал не вставлен"),
                               why ? drawing_edit_reason_display_(why) : "?");
                    SCR_CenterPrint(msg, false);
                }
                s_dr.painting = false;
                s_dr.queued_motion = 0;
                return true;
            }
            if (s_dr.tool == Q2DR_TOOL_CONTOUR_FILL) {
                drawing_contour_click_();
                s_dr.painting = false;
                s_dr.queued_motion = 0;
                return true;
            }
            if (s_dr.tool == Q2DR_TOOL_FILL) {
                /* A pour is ONE click, not a drag: place the anchor and commit
                 * immediately, so the face is covered on the button press. */
                q2px_topo_rayhit_t hit;
                const char *why = NULL;
                if (drawing_pick_(s_dr.cursor_x, s_dr.cursor_y, &hit, &why)
                    && drawing_stroke_begin_()) {
                    drawing_stroke_point_(&hit);
                    drawing_fill_commit_();
                }
                s_dr.painting = false;
                s_dr.queued_motion = 0;
                return true;
            }
            if (drawing_stroke_begin_()) {
                s_dr.painting = true;
                s_dr.queued_motion = 0;
                if (s_dr.style != Q2DR_STYLE_FREE) {
                    /* A figure is decided by its two ENDS, so nothing is
                     * stamped until the button comes up; the overlay draws the
                     * guide in the meantime.  Committing points as the cursor
                     * moves would mean un-stamping them again, and a page
                     * cannot be un-stamped. */
                    q2px_topo_rayhit_t start_hit;
                    if (drawing_pick_(s_dr.cursor_x, s_dr.cursor_y,
                                      &start_hit, NULL)) {
                        s_line_active = true;
                        s_line_x0 = s_dr.cursor_x;
                        s_line_y0 = s_dr.cursor_y;
                        s_line_face = start_hit.topo_face;
                        VectorCopy(start_hit.point, s_line_world);
                    }
                } else {
                    /* The press itself is the stroke's first sample, so a
                     * single click leaves a dot rather than nothing. */
                    CL_AvfxSurfaceDrawing_MouseEvent(s_dr.cursor_x,
                                                     s_dr.cursor_y);
                }
            }
        } else if (s_drag_active) {
            s_drag_active = false;
        } else if (s_dr.painting) {
            if (s_line_active)
                drawing_shape_commit_(s_dr.cursor_x, s_dr.cursor_y);
            /* The tracer may have already committed one or more runs; commit
             * whatever is still open, and nothing if nothing is. */
            if (s_stroke_active)
                drawing_stroke_commit_();
            s_dr.painting = false;
            s_line_active = false;
        }
        return true;

    /* Wheel (TZ 5): over the panel it scrolls the layer window, over the world
     * it steps the brush size — the two things a wheel means in a paint tool. */
    case K_MWHEELUP:
    case K_MWHEELDOWN: {
        if (!down)
            return true;
        bool up = (key == K_MWHEELUP);
        if (drawing_hit_box_(s_dr.cursor_x, s_dr.cursor_y))
            drawing_do_action_(up ? DR_ACT_LAYER_SCROLL_UP : DR_ACT_LAYER_SCROLL_DN);
        else
            drawing_do_action_(up ? DR_ACT_SIZE_UP : DR_ACT_SIZE_DN);
        return true;
    }

    case 'z':
    case 'Z':
        if (down && Key_IsDown(K_CTRL))
            drawing_undo_();
        return true;

    case 'y':
    case 'Y':
        if (down && Key_IsDown(K_CTRL))
            drawing_redo_();
        return true;

    case 'e':
    case 'E':
        if (down) {
            s_dr.tool = (s_dr.tool == Q2DR_TOOL_ERASER)
                      ? Q2DR_TOOL_BRUSH : Q2DR_TOOL_ERASER;
            drawing_mark_editor_dirty_();
        }
        return true;

    case 'f':
    case 'F':
        if (down) {
            s_dr.tool = (s_dr.tool == Q2DR_TOOL_FILL)
                      ? Q2DR_TOOL_BRUSH : Q2DR_TOOL_FILL;
            drawing_mark_editor_dirty_();
        }
        return true;

    /* The keyboard steps go through the SAME actions the panel used before it
     * grew sliders, so there is one clamp per value rather than two. */
    case '[': if (down) drawing_do_action_(DR_ACT_SIZE_DN);  return true;
    case ']': if (down) drawing_do_action_(DR_ACT_SIZE_UP);  return true;
    case ',': if (down) drawing_do_action_(DR_ACT_HARD_DN);  return true;
    case '.': if (down) drawing_do_action_(DR_ACT_HARD_UP);  return true;
    case '-': if (down) drawing_do_action_(DR_ACT_ALPHA_DN); return true;
    case '=': if (down) drawing_do_action_(DR_ACT_ALPHA_UP); return true;

    default:
        break;
    }

    /* PAINT swallows everything: the camera is frozen for the whole mode, so no
     * unhandled key may reach a gameplay bind.
     *
     * NAVIGATE is the opposite by design — it exists so the player can go and
     * look somewhere else.  Swallowing everything here left mlook working but
     * WASD, jump, crouch and +use dead, which is not "navigate".  Unhandled
     * keys therefore fall through to the ordinary bind dispatch, while the
     * editor's own shortcuts above still belong to the editor. */
    if (s_dr.mode == Q2DR_MODE_NAVIGATE)
        return false;
    return true;
}

/* Legacy scancode-synth char path (non-Windows).  The Win32 build delivers
 * real codepoints through _TextEvent below, and keys.c suppresses this synth
 * while that path is live, so the two can never double-insert. */
void CL_AvfxSurfaceDrawing_CharEvent(int ch)
{
    char one[2];

    if (!s_rename_active || ch < 32 || ch > 126)
        return;
    one[0] = (char)ch;
    one[1] = 0;
    drawing_rename_text_(one);
}

/* Does the editor currently want UTF-8 text?  keys.c asks BEFORE routing to
 * the console/menu destinations, which is what lets a Russian layout reach
 * this field instead of the physical-key ASCII synth. */
bool CL_AvfxSurfaceDrawing_WantsText(void)
{
    return s_dr.initialized && s_dr.editor_open
        && (s_rename_active || s_mat_modal == DRM_MODAL_SAVE);
}

void CL_AvfxSurfaceDrawing_TextEvent(const char *utf8)
{
    if (s_mat_modal == DRM_MODAL_SAVE)
        drawing_mat_text_(utf8);
    else
        drawing_rename_text_(utf8);
}

/* ================================================================== */
/* Frame                                                              */
/* ================================================================== */

/* ---- the TZ-14 frame probe ------------------------------------------
 * Samples the CLIENT frame interval and this module's own frame cost over N
 * frames, then prints count / median / p95 / max for both, plus the resident
 * pages.  GPU pass times come from `cl_avfx_info` with gl_gpu_timers 1; the
 * runner captures both into one condump per configuration. */
static unsigned *s_perf_frame_us;
static unsigned *s_perf_draw_us;
static int       s_perf_n, s_perf_want;
static unsigned  s_perf_prev_us;
static char      s_perf_label[64];

static int perf_cmp_(const void *a, const void *b)
{
    unsigned ua = *(const unsigned *)a, ub = *(const unsigned *)b;
    return (ua > ub) - (ua < ub);
}

static void drawing_perf_report_(void)
{
    qsort(s_perf_frame_us, (size_t)s_perf_n, sizeof(unsigned), perf_cmp_);
    qsort(s_perf_draw_us, (size_t)s_perf_n, sizeof(unsigned), perf_cmp_);
    int med = s_perf_n / 2, p95 = (int)(s_perf_n * 0.95f);
    if (p95 >= s_perf_n) p95 = s_perf_n - 1;
    Com_Printf("drawperf[%s]: %d frame(s) @ %dx%d; client frame us "
               "median %u p95 %u max %u; drawing frame us median %u p95 %u "
               "max %u; resident %d page(s) rev %u\n",
               s_perf_label, s_perf_n, r_config.width, r_config.height,
               s_perf_frame_us[med], s_perf_frame_us[p95],
               s_perf_frame_us[s_perf_n - 1],
               s_perf_draw_us[med], s_perf_draw_us[p95],
               s_perf_draw_us[s_perf_n - 1],
               s_pg_pub.valid ? s_pg_pub.layers : 0, s_pg_pub.revision);
    dr_pg_free_(s_perf_frame_us);
    dr_pg_free_(s_perf_draw_us);
    s_perf_frame_us = s_perf_draw_us = NULL;
    s_perf_want = s_perf_n = 0;
}

static void drawing_frame_body_(void);

void CL_AvfxSurfaceDrawing_Frame(void)
{
    unsigned t_in = (unsigned)Sys_Microseconds();
    bool sampling = s_perf_want > 0 && s_perf_frame_us && s_perf_draw_us;

    if (sampling && s_perf_prev_us && s_perf_n < s_perf_want)
        s_perf_frame_us[s_perf_n] = t_in - s_perf_prev_us;
    s_perf_prev_us = t_in;

    drawing_frame_body_();

    if (sampling && s_perf_n < s_perf_want) {
        s_perf_draw_us[s_perf_n] = (unsigned)Sys_Microseconds() - t_in;
        /* the first interval sample is garbage until prev exists */
        if (s_perf_n > 0 || s_perf_frame_us[0])
            s_perf_n++;
        if (s_perf_n >= s_perf_want)
            drawing_perf_report_();
    }
}

static void drawing_frame_body_(void)
{
    /* ZERO WORK: master off and editor closed means we touch nothing at all —
     * no document, no filesystem, no topology, no raster.  The two extra terms
     * are not a leak: they can only be true after the editor has actually been
     * used, and dropping them would silently lose an unsaved drawing the moment
     * the master was switched off. */
    if (!s_dr.initialized
        || (!s_dr.editor_open && !drawing_master_on_()
            && !s_dr.doc.dirty && s_dr.save_state != Q2DR_SAVE_RUNNING))
        return;

    s_dr.picks_this_frame = 0;

    /* An identity change (map / mod / rebuilt BSP) invalidates the document. */
    if (s_dr.doc_loaded) {
        q2dr_identity_t now;
        if (drawing_resolve_identity_(&now)) {
            if (now.checksum != s_dr.id.checksum
                || strcmp(now.map, s_dr.id.map) != 0
                || strcmp(now.mod, s_dr.id.mod) != 0) {
                CL_AvfxSurfaceDrawing_MapChanged();
                return;
            }
        }
    } else if (drawing_master_on_() && !s_dr.load_attempted) {
        /* NORMAL PRESENTATION: with the master on, saved drawings must appear
         * without opening the editor.  Exactly ONE lookup per identity — the
         * latch is what keeps a map with no document from polling the
         * filesystem every frame. */
        if (drawing_resolve_identity_(&s_dr.id)) {
            s_dr.load_attempted = true;
            drawing_load_();
        }
    }

    if (s_dr.editor_open && s_dr.mode == Q2DR_MODE_PAINT
        && s_dr.painting && s_stroke_active)
        drawing_consume_motion_();
    else
        s_dr.queued_motion = 0;

    /* Derived pages follow the document revision.  A stroke edit therefore
     * costs one bounded re-raster, never a shader compile, a topology rebuild
     * or a statebit recompute. */
    if (drawing_master_on_() && s_dr.doc_loaded) {
        /* A build in flight owns the page state: publish what is already
         * resident (nothing, on a fresh map) and let the world run. */
        if (drawing_raster_in_flight_()) {
            Com_CompleteAsyncWork();     /* adopt the moment it finishes */
            if (drawing_raster_in_flight_()) {
                /* the published set stays on the wall while the job builds
                 * its own; nothing here may follow the build target */
                drawing_publish_pages_();
                return;
            }
        }
        if (s_raster_adopt_pending) {
            s_raster_adopt_pending = false;
            drawing_publish_pages_();
        }
        /* LIVE PREVIEW: while the button is held, every batch of new points
         * re-rasters so the line appears under the brush, not on release. */
        bool preview_stale = s_stroke_active
                          && s_dr.doc.num_points != s_pg_points_done;
        /* Turning the preview on or off, and opening or closing the editor,
         * changes what the pages must CONTAIN, not what the document says. */
        /* A bundle that could not be allocated is not retried until the
         * document itself changes; retrying every frame would rebuild every
         * page forever for a document that simply does not fit. */
        if (s_pg_valid && !s_pg_bundle_failed
            && s_pg_bundle_baked != drawing_bundle_wanted_())
            preview_stale = true;
        if ((!s_pg_valid || s_pg_revision != s_dr.doc.revision || preview_stale)
            && !drawing_raster_in_flight_()) {
            /* A map load, a presentation change, or a structural edit with the
             * editor open: it may take most of a second on a big document, so
             * it goes to the worker and the game keeps running.  If the
             * document moves again while that runs, the frame after it lands
             * starts the next one - this is the same condition. */
            s_pg_src = &s_dr.doc;
            s_pg_src_live = s_stroke_active;
            if (!drawing_raster_append_() && !drawing_raster_background_())
                drawing_raster_full_();
        }
        if (!drawing_raster_in_flight_())
            drawing_publish_pages_();
    } else if (s_pg_valid) {
        /* Master off: publish the zero-work state and drop the derived image.
         * The vector document is untouched — nothing the player made is lost.
         * The barrier is not optional: the pages being dropped are the ones a
         * build may be writing this instant. */
        drawing_raster_barrier_();
        drawing_pages_free_();
        R_AvfxSurfaceDrawing_Publish(NULL);
    }

    /* Debounced autosave after a completed transaction. */
    if (s_dr.autosave_at_ms && cls.realtime >= (int)s_dr.autosave_at_ms) {
        s_dr.autosave_at_ms = 0;
        drawing_request_save_("autosave");
    }
    /* One in-flight save; a newer revision was coalesced while it ran. */
    if (s_dr.save_pending && s_dr.save_state != Q2DR_SAVE_RUNNING)
        drawing_request_save_("coalesced save");
}

/* ================================================================== */
/* Lifecycle                                                          */
/* ================================================================== */

void CL_AvfxSurfaceDrawing_MapChanged(void)
{
    if (!s_dr.initialized)
        return;
    drawing_materials_session_reset_();
    if (s_dr.doc_loaded && s_dr.doc.dirty)
        drawing_request_save_("map change");
    /* A REAL barrier before the document dies: the save owns a snapshot, but
     * its completion must run while this generation is still current, or its
     * result is silently attributed to whatever is loaded next.  The page
     * build reads the document AND the topology, so it must be finished
     * before either is freed. */
    drawing_raster_barrier_();
    drawing_contour_barrier_();      /* the worker reads the topology */
    drawing_save_barrier_("map change");
    drawing_contour_disown_();
    if (s_dr.editor_open)
        drawing_editor_close_();
    drawing_undo_clear_();
    drawing_doc_free_(&s_dr.doc);
    s_dr.doc_loaded = false;
    s_dr.load_attempted = false;
    s_dr.load_failed = false;
    s_dr.load_reason = NULL;
    memset(&s_dr.id, 0, sizeof(s_dr.id));
    s_dr.doc_generation++;      /* anything still in flight belongs to the past */
}

void CL_AvfxSurfaceDrawing_BeforeGamedirChange(void)
{
    if (!s_dr.initialized)
        return;
    /* Save into the OLD mod's path before the root moves; a dirty old-mod
     * document is never routed into the new mod.  The job resolved absolute
     * paths from the current root, and the barrier below guarantees its
     * completion runs before `fs_gamedir` moves. */
    if (s_dr.doc_loaded && s_dr.doc.dirty)
        drawing_request_save_("game directory change");
    drawing_save_barrier_("game directory change");
    CL_AvfxSurfaceDrawing_MapChanged();
}

/* ================================================================== */
/* Commands                                                           */
/* ================================================================== */

static void drawing_cmd_editor_(void)
{
    if (s_dr.editor_open)
        drawing_editor_close_();
    else
        drawing_editor_open_();
}

static void drawing_cmd_clear_map_(void)
{
    if (!s_dr.doc_loaded || !s_dr.id.valid) {
        Com_Printf("AVFX drawing: no map document to clear.\n");
        return;
    }
    drawing_clear_(true);
    Com_Printf("AVFX drawing: cleared this map's drawings (Undo restores).\n");
}

static void drawing_cmd_clear_all_maps_(void)
{
    if (Cmd_Argc() < 2 || Q_stricmp(Cmd_Argv(1), "confirm")) {
        int cmaps;
        uint32_t clayers, cstrokes, cpoints;
        drds_ensure_();
        drds_totals_(&cmaps, &clayers, &cstrokes, &cpoints);
        Com_Printf("avfx_surface_drawing_clear_all_maps confirm\n"
                   "  Replaces the COMPLETE active Drawing dataset with an "
                   "empty one:\n"
                   "  %d maps, %u layers, %u strokes, %u points.  Materials "
                   "and preset slots are kept.\n"
                   "  One rollback is offered until the next dataset "
                   "change.\n", cmaps, clayers, cstrokes, cpoints);
        return;
    }
    const char *why = NULL;
    if (drds_clear_all_maps_(&why))
        Com_Printf("AVFX drawing: cleared on all maps (undo with "
                   "avfx_surface_drawing_clear_all_maps_undo).\n");
    else
        Com_Printf("AVFX drawing: nothing was cleared (%s).\n",
                   why ? why : "unknown reason");
}

static void drawing_cmd_clear_all_maps_undo_(void)
{
    const char *why = NULL;
    if (drds_clear_all_maps_undo_(&why))
        Com_Printf("AVFX drawing: the all-map clear was undone.\n");
    else
        Com_Printf("AVFX drawing: rollback unavailable (%s).\n",
                   why ? why : "unknown reason");
}

static void drawing_cmd_save_(void)
{
    if (!s_dr.doc_loaded) {
        Com_Printf("%s", L_("Drawing: no document is open.\n",
                            "Рисование: документ не открыт.\n"));
        return;
    }
    if (!s_dr.doc.dirty) {
        Com_Printf("%s", L_("Drawing: nothing to save.\n",
                            "Рисование: сохранять нечего.\n"));
        return;
    }
    drawing_request_save_("explicit save");
}

static void drawing_cmd_info_(void)
{
    char path[MAX_QPATH];

    Com_Printf("--- AVFX surface drawing ---\n");
    Com_Printf("master           : %s\n", drawing_master_on_() ? "on" : "off");
    {
        int cmaps;
        uint32_t clayers, cstrokes, cpoints;
        drds_ensure_();
        drds_totals_(&cmaps, &clayers, &cstrokes, &cpoints);
        Com_Printf("dataset          : %s owner=%d slot=%d epoch=%u seq=%u "
                   "maps=%d layers=%u strokes=%u points=%u%s%s\n",
                   s_drds.corrupt ? "CORRUPT (fail-closed)"
                                  : (s_drds.loaded ? "loaded" : "none"),
                   (int)s_drds.owner, s_drds.slot, s_drds.epoch, s_drds.seq,
                   cmaps, clayers, cstrokes, cpoints,
                   s_drds.overflow ? " OVERFLOW" : "",
                   s_drclear_undo_valid
                       ? "  [all-map clear undo available]" : "");
    }
    {   /* Panel geometry, so a "too small to read" report can be checked
         * numerically instead of by eye. */
        drawing_layout_();
        Com_Printf("panel            : %dx%d at %d,%d  cell %dx%d  row %d  (screen %dx%d)\n",
                   s_box_w, s_box_h, s_box_x, s_box_y,
                   DR_CELL_W, DR_CELL_H, DR_ROW_H,
                   r_config.width, r_config.height);
    }
    Com_Printf("editor           : %s%s\n",
               s_dr.editor_open ? "open" : "closed",
               s_dr.editor_open
                   ? (s_dr.mode == Q2DR_MODE_PAINT ? " (Paint, camera frozen)"
                                                   : " (Navigate, drawing off)")
                   : "");
    Com_Printf("walls+ceilings   : %s\n",
               (dr_walls && dr_walls->integer) ? "on" : "off");
    Com_Printf("floors+slopes    : %s\n",
               (dr_floors && dr_floors->integer) ? "on" : "off");
    if (!s_dr.id.valid) {
        Com_Printf("document         : (no identified map)\n");
        return;
    }
    drawing_doc_path_(&s_dr.id, path, sizeof(path));
    Com_Printf("mod              : %s\n", s_dr.id.mod);
    Com_Printf("map              : %s\n", s_dr.id.map);
    Com_Printf("bsp checksum     : %08x (%d faces, topology schema %u)\n",
               s_dr.id.checksum, s_dr.id.face_count, s_dr.id.topo_schema);
    Com_Printf("path             : %s\n", path);
    Com_Printf("layers/strokes/pts: %d / %d / %d\n",
               s_dr.doc.num_layers, s_dr.doc.num_strokes, s_dr.doc.num_points);
    Com_Printf("derived pages    : %s, %d page(s) for revision %u%s%s\n",
               s_pg_valid ? "resident" : "none", s_pg_layers, s_pg_revision,
               s_pg_reason ? " - " : "", s_pg_reason ? s_pg_reason : "");
    Com_Printf("renderer         : %d page(s) resident, revision %u, material draw %s\n",
               R_AvfxSurfaceDrawing_ResidentLayers(),
               R_AvfxSurfaceDrawing_ResidentRevision(),
               R_AvfxSurfaceMaterials_DrawArmed() ? "ARMED" : "not armed");
    {
        int fx_res = 0, fx_base = 0;
        float fx_now = 0.0f;
        R_AvfxSurfaceDrawing_AnimationInfo(&fx_res, &fx_base, &fx_now);
        unsigned up_us = 0;
        int up_layers = 0;
        R_AvfxSurfaceDrawing_UploadInfo(&up_us, &up_layers);
        Com_Printf("animation        : %d group(s) in the document, %d resident "
                   "on the GPU, table at texel %d, clock %.2fs\n",
                   s_dr.doc.num_effects, fx_res, fx_base, fx_now);
        Com_Printf("last gpu upload  : %d layer(s) in %.1f ms\n",
                   up_layers, up_us / 1000.0f);
        Com_Printf("raster           : %d full pass(es), last %.1f ms; "
                   "%d append(s), last %.2f ms\n",
                   s_pg_full_rebuilds, s_pg_last_full_us / 1000.0f,
                   s_pg_incremental, s_pg_last_inc_us / 1000.0f);
        Com_Printf("  animation pages: bundle %s, %d animated tile(s), "
                   "editor %s, preview %s\n",
                   s_pg_bundle_failed ? "DID NOT FIT"
                                      : (s_pg_bundle_baked ? "BUILT"
                                                           : "not built"),
                   s_pg_num_aux,
                   s_dr.editor_open ? "open" : "closed",
                   s_dr.fx_preview ? "on" : "off");
        {
            /* What is actually IN the planes.  "The bundle was built" and
             * "the animated plane carries ink" are different claims, and only
             * the second one moves a pixel. */
            double base_a = 0.0, anim_a = 0.0, und_a = 0.0;
            for (int f = 0; f < s_pg_num_faces && s_pg_pixels; f++) {
                const r_avfx_drawing_face_t *rec = &s_pg_faces[f];
                int n = rec->tiles_u * rec->tiles_v;
                if (rec->base_layer < 0)
                    continue;
                for (int t = 0; t < n; t++)
                    for (int i = 0; i < Q2DR_PAGE_DIM * Q2DR_PAGE_DIM; i++)
                        base_a += s_pg_pixels[(size_t)(rec->base_layer + t)
                                              * Q2DR_PAGE_BYTES + i * 4 + 3];
            }
            drawing_aux_alpha_(&anim_a, &und_a);
            Com_Printf("  plane alpha    : base %.0f  animated %.0f  "
                       "underlay %.0f\n", base_a, anim_a, und_a);
        }
        Com_Printf("  full breakdown : alloc %.1f  stamp %.1f  bundle %.1f  "
                   "compact %.1f ms, %d face-fill(s)\n",
                   s_pg_us_alloc / 1000.0f, s_pg_us_stamp / 1000.0f,
                   s_pg_us_aux / 1000.0f, s_pg_us_compact / 1000.0f,
                   s_pg_fill_faces);
    }
    Com_Printf("revision         : %u (saved %u)%s\n",
               s_dr.doc.revision, s_dr.saved_revision,
               s_dr.doc.dirty ? " DIRTY" : "");
    Com_Printf("save state       : %s%s%s\n",
               s_dr.save_state == Q2DR_SAVE_RUNNING ? "running"
             : s_dr.save_state == Q2DR_SAVE_FAILED ? "failed"
             : s_dr.save_state == Q2DR_SAVE_OK ? "ok" : "idle",
               s_dr.save_reason ? " - " : "",
               s_dr.save_reason ? s_dr.save_reason : "");
    if (s_dr.load_failed && s_dr.load_reason)
        Com_Printf("last load reason : %s\n", s_dr.load_reason);
}

/* ------------------------------------------------------------------
 * Deterministic fixture.
 *
 * Hard Rule #46: a harness that only PRINTS is not a test.  Every case below
 * ASSERTS and can fail, the summary is "N asserted, M failed" rather than "N
 * captured", and the cases run against the REAL topology of the loaded map, not
 * against a mock that shares the producer's assumptions.
 *
 * It costs nothing unless the command is typed: no cvar, no per-frame work, no
 * allocation until it runs, and it restores the live document afterwards. */
static int s_fx_pass, s_fx_fail;

static void fx_(bool ok, const char *what)
{
    if (ok) {
        s_fx_pass++;
    } else {
        s_fx_fail++;
        Com_Printf("  FAIL  %s\n", what);
    }
}

/* Payload offset of a chunk, or -1.  The corruption cases below have to reach
 * one exact record, and walking the directory is the only honest way to find
 * it: a hard-coded offset would silently test the wrong bytes the moment a
 * chunk grows. */
static int fx_chunk_at_(const unsigned char *b, size_t len, uint32_t want)
{
    for (size_t o = Q2DR_HEADER_BYTES; o + 8 <= len; ) {
        uint32_t cid = rd_u32_(b + o), cl = rd_u32_(b + o + 4);
        if (cid == want)
            return (int)(o + 8);
        if ((uint64_t)cl > (uint64_t)(len - o - 8))
            break;
        o += 8 + cl;
    }
    return -1;
}

static void fx_rehash_(unsigned char *b, size_t len)
{
    Q2PROX_CfgSha256Raw(b + Q2DR_HEADER_BYTES, len - Q2DR_HEADER_BYTES, b + 64);
}

/* Build a REAL v2 file out of the v3 bytes the production writer produced:
 * drop the two v3-only chunks, shorten every stroke record back to 36 bytes,
 * cut META back to its v2 length, rebuild the directory and re-hash.  Deriving
 * the old file from the new one is deliberate — hand-writing a second v2
 * serializer would only prove that two of my own guesses agree. */
static unsigned char *fx_downgrade_to_v2_(const unsigned char *src, size_t len,
                                          size_t *out_len)
{
    unsigned char *dst = Z_Malloc(len + 64);
    size_t o = Q2DR_HEADER_BYTES, w = Q2DR_HEADER_BYTES;
    uint32_t chunks = 0;

    memcpy(dst, src, Q2DR_HEADER_BYTES);
    memset(dst + 96, 0, Q2DR_HEADER_BYTES - 96);   /* v2 reserves the whole area */
    wr_u32_(dst + 4, Q2DR_VERSION_V2);

    while (o + 8 <= len) {
        uint32_t cid = rd_u32_(src + o), cl = rd_u32_(src + o + 4);
        if ((uint64_t)cl > (uint64_t)(len - o - 8))
            break;
        const unsigned char *cp = src + o + 8;
        o += 8 + cl;
        if (cid == (uint32_t)Q2DR_CHUNK_EFCT || cid == (uint32_t)Q2DR_CHUNK_REGN)
            continue;                       /* v2 knew neither table */
        if (cid == (uint32_t)Q2DR_CHUNK_INDX)
            continue;                       /* rewritten last, with the new count */
        wr_u32_(dst + w, cid);
        w += 8;
        size_t pstart = w;
        if (cid == (uint32_t)Q2DR_CHUNK_META && cl >= 32) {
            memcpy(dst + w, cp, 32);        /* without the v3 slider defaults */
            w += 32;
        } else if (cid == (uint32_t)Q2DR_CHUNK_STRK && cl >= 4) {
            uint32_t n = rd_u32_(cp);
            wr_u32_(dst + w, n);
            w += 4;
            for (uint32_t i = 0; i < n; i++) {
                memcpy(dst + w, cp + 4 + (size_t)i * 44, 36);   /* drop the tags */
                w += 36;
            }
        } else {
            memcpy(dst + w, cp, cl);
            w += cl;
        }
        wr_u32_(dst + pstart - 4, (uint32_t)(w - pstart));
        chunks++;
    }

    chunks++;                               /* INDX counts itself */
    wr_u32_(dst + w, Q2DR_CHUNK_INDX);
    wr_u32_(dst + w + 4, 4);
    w += 8;
    wr_u32_(dst + w, chunks);
    w += 4;
    wr_u32_(dst + 52, chunks);
    wr_u32_(dst + 56, (uint32_t)(w - Q2DR_HEADER_BYTES));
    Q2PROX_CfgSha256Raw(dst + Q2DR_HEADER_BYTES, w - Q2DR_HEADER_BYTES, dst + 64);
    *out_len = w;
    return dst;
}

/* Commit one short stroke on a known face with the CURRENT editor state.  The
 * effect-group cases below are about which group a commit captures, so they
 * have to go through the real commit path, not through a hand-written record. */
static bool fx_commit_stroke_(const q2px_surface_topology_t *topo, int face)
{
    const q2px_topo_face_t *f = &topo->faces[face];
    if (!drawing_stroke_begin_())
        return false;
    for (int k = 0; k < 3; k++) {
        q2px_topo_rayhit_t h;
        memset(&h, 0, sizeof(h));
        h.topo_face = face;
        h.bsp_face  = f->bsp_face_index;
        VectorCopy(f->normal, h.normal);
        VectorCopy(f->center, h.point);
        h.point[0] += (float)k;
        drawing_stroke_point_(&h);
    }
    drawing_stroke_commit_();
    return true;
}

static uint32_t drawing_raster_hash_(void)
{
    unsigned char d[32];
    if (!s_pg_valid || !s_pg_pixels || s_pg_layers <= 0)
        return 0;
    Q2PROX_CfgSha256Raw(s_pg_pixels, (size_t)s_pg_layers * Q2DR_PAGE_BYTES, d);
    return ((uint32_t)d[0] << 24) | ((uint32_t)d[1] << 16)
         | ((uint32_t)d[2] << 8) | (uint32_t)d[3];
}

/* `avfx_surface_drawing_fixture baseline` — print the frozen identity of the
 * CURRENT document's derived raster.  This is the release gate for the static
 * fast path: a document with no animated content must keep exactly this hash,
 * page count and layout after the animation work lands (TZ 8.3). */
static void drawing_cmd_fixture_baseline_(void)
{
    if (cls.state != ca_active || !cl.bsp) {
        Com_Printf("baseline: no active map\n");
        return;
    }
    if (!s_dr.doc_loaded) {
        if (!drawing_resolve_identity_(&s_dr.id)) {
            Com_Printf("baseline: map not identified\n");
            return;
        }
        s_dr.load_attempted = true;
        drawing_load_();
    }
    drawing_pages_free_();
    bool ok = drawing_rasterize_();
    Com_Printf("baseline %s@%08x: layers %d strokes %d points %d "
               "raster %08x rasterized %d\n",
               s_dr.id.map, s_dr.id.checksum, s_pg_layers,
               s_dr.doc.num_strokes, s_dr.doc.num_points,
               drawing_raster_hash_(), ok);
}

/* `avfx_surface_drawing_fixture paint` — commit a visible test stroke on the
 * nearest eligible surface in front of the player and leave it in the LIVE
 * document.  It exists because every CPU-side proof in this feature can be green
 * while zero pixels reach the framebuffer, which is a failure this project has
 * already paid for once.  The stroke is a normal undoable transaction: Ctrl+Z in
 * the editor removes it, and it is not saved unless the document is saved. */
/* `fixture paint up` traces straight UP instead of along the view, so a
 * ceiling test does not depend on how far a scripted +lookup got. */
static bool s_fx_paint_up;

static void drawing_cmd_fixture_paint_(void)
{
    vec3_t start, end;
    trace_t tr;
    const q2px_surface_topology_t *topo;
    q2px_topo_rayhit_t hit;

    if (cls.state != ca_active || !cl.bsp) {
        Com_Printf("%s", L_("Drawing: no active map.\n",
                            "Рисование: нет активной карты.\n"));
        return;
    }
    if (!drawing_master_on_()) {
        Com_Printf("%s", L_("Drawing: the family master is off.\n",
                            "Рисование: мастер семейства выключен.\n"));
        return;
    }
    if (!s_dr.doc_loaded) {
        if (!drawing_resolve_identity_(&s_dr.id)) {
            Com_Printf("%s", L_("Drawing: map not identified.\n",
                                "Рисование: карта не опознана.\n"));
            return;
        }
        s_dr.load_attempted = true;
        drawing_load_();
    }
    topo = Q2PX_SurfaceTopology_Ensure(cl.bsp, "surface drawing paint fixture");
    if (!topo) {
        Com_Printf("%s", L_("Drawing: no topology.\n", "Рисование: нет топологии.\n"));
        return;
    }

    /* Straight ahead from the eye, exactly like a cursor at screen centre —
     * or straight UP, so a ceiling test does not depend on how far a scripted
     * look-up happened to get. */
    vec3_t fwd;
    if (s_fx_paint_up)
        VectorSet(fwd, 0.0f, 0.0f, 1.0f);
    else
        AngleVectors(cl.refdef.viewangles, fwd, NULL, NULL);
    VectorCopy(cl.refdef.vieworg, start);
    VectorMA(start, Q2DR_PICK_RANGE_WU, fwd, end);
    CL_Trace(&tr, start, end, vec3_origin, vec3_origin, MASK_SOLID);
    if (tr.fraction >= 1.0f) {
        Com_Printf("%s", L_("Drawing: nothing in front of you.\n",
                            "Рисование: впереди ничего нет.\n"));
        return;
    }
    if (!Q2PX_SurfaceTopology_ResolveRayHit(topo, start, fwd, Q2DR_PICK_RANGE_WU,
                                            tr.plane.normal,
                                            tr.fraction * Q2DR_PICK_RANGE_WU, &hit)) {
        Com_Printf("%s", L_("Drawing: that surface is not paintable.\n",
                            "Рисование: по этой поверхности рисовать нельзя.\n"));
        return;
    }

    /* Optional swatch index: `fixture paint 2` paints the third swatch.  This
     * is how the "the picked colour must be the colour that appears" claim is
     * MEASURED instead of argued — the console names an exact RGB and the
     * screenshot is compared against it. */
    if (Cmd_Argc() > 2 && !Q_stricmp(Cmd_Argv(1), "paint")) {
        int si = atoi(Cmd_Argv(2));
        if (si >= 0 && si < Q2DR_SWATCH_COUNT) {
            s_dr.rgba[0] = s_swatch[si][0];
            s_dr.rgba[1] = s_swatch[si][1];
            s_dr.rgba[2] = s_swatch[si][2];
            s_dr.rgba[3] = 255;
        }
    }
    Com_Printf("Drawing fixture paint: rgb=%u,%u,%u\n",
               s_dr.rgba[0], s_dr.rgba[1], s_dr.rgba[2]);

    int li = drawing_active_layer_();
    if (li < 0 || !drawing_stroke_begin_()) {
        Com_Printf("%s", L_("Drawing: could not start a stroke.\n",
                            "Рисование: не удалось начать штрих.\n"));
        return;
    }

    if (s_dr.tool == Q2DR_TOOL_FILL) {
        q2dr_stroke_t *st = &s_dr.doc.strokes[s_stroke_index];
        st->tool = Q2DR_TOOL_FILL;
        drawing_stroke_point_(&hit);
        if (!drawing_fill_commit_())
            return;
        /* MEASURE the result instead of trusting the slider: the mean alpha
         * over the covered texels must track the opacity, which is exactly
         * what per-capsule SRC_OVER stacking destroyed. */
        drawing_rasterize_();
        double sum = 0.0;
        long n = 0;
        if (s_pg_pixels && s_pg_layers > 0) {
            size_t texels = (size_t)s_pg_layers * Q2DR_PAGE_DIM * Q2DR_PAGE_DIM;
            for (size_t i = 0; i < texels; i++) {
                unsigned a = s_pg_pixels[i * 4 + 3];
                if (a) { sum += a / 255.0; n++; }
            }
        }
        Com_Printf("Drawing fixture pour: face %d, opacity %.2f, "
                   "covered texels %ld, mean alpha %.3f\n",
                   hit.bsp_face, s_dr.opacity, n, n ? sum / (double)n : 0.0);
        return;
    }

    /* A short diagonal cross, big enough to be unmistakable at any distance. */
    vec3_t o, T, B, rel;
    float u0, v0;
    Q2PX_SurfaceTopology_FaceBasis(topo, hit.topo_face, o, T, B);
    VectorSubtract(hit.point, o, rel);
    u0 = DotProduct(rel, T);
    v0 = DotProduct(rel, B);
    for (int k = -12; k <= 12; k++) {
        q2px_topo_rayhit_t h = hit;
        VectorCopy(o, h.point);
        VectorMA(h.point, u0 + (float)k * 1.5f, T, h.point);
        VectorMA(h.point, v0 + (float)k * 1.5f, B, h.point);
        drawing_stroke_point_(&h);
    }
    drawing_stroke_commit_();
    {
        /* The brush is the case per-capsule stacking destroyed: 25 overlapping
         * samples turned any opacity into ~1.  Report the measured mean. */
        drawing_rasterize_();
        double sum = 0.0;
        long n = 0;
        if (s_pg_pixels && s_pg_layers > 0) {
            size_t texels = (size_t)s_pg_layers * Q2DR_PAGE_DIM * Q2DR_PAGE_DIM;
            for (size_t i = 0; i < texels; i++) {
                unsigned a = s_pg_pixels[i * 4 + 3];
                if (a) { sum += a / 255.0; n++; }
            }
        }
        Com_Printf("Drawing fixture brush: opacity %.2f, covered texels %ld, "
                   "mean alpha %.3f\n",
                   s_dr.opacity, n, n ? sum / (double)n : 0.0);
    }

    /* MEMORY ONLY.  A commit marks the document dirty and arms the autosave,
     * so without these two lines the very next frame writes a TEST STROKE into
     * the player's own file.  That is exactly what happened on 2026-08-05:
     * six fixture strokes and five effect groups reached the PO's q2dm1
     * document and rotated its backup ladder past the clean state.  The stroke
     * stays in memory for the screenshot; nothing reaches the disk. */
    s_dr.doc.dirty = false;
    s_dr.autosave_at_ms = 0;

    {
        int fcls = -1;
        bool armed = false;
        R_AvfxSurfaceDrawing_FaceState(hit.bsp_face, &fcls, &armed);
        Com_Printf("fixture paint: bsp face %d class %d, evaluator %s\n",
                   hit.bsp_face, fcls, armed ? "ARMED" : "NOT ARMED");
    }
    Com_Printf("fixture paint: face normal %.2f %.2f %.2f (%s)\n",
               hit.normal[0], hit.normal[1], hit.normal[2],
               hit.normal[2] <= -0.7f ? "CEILING"
                                      : (hit.normal[2] >= 0.7f ? "floor" : "wall"));
    Com_Printf(L_("Drawing: test stroke on BSP face %d (%d point(s)). "
                  "In memory only - undo removes it and nothing is saved.\n",
                  "Рисование: тестовый штрих на грани BSP %d (%d точек). "
                  "Только в памяти - отмена убирает его, на диск ничего не "
                  "пишется.\n"),
               hit.bsp_face, 25);
}

/* `avfx_surface_drawing_fixture drag` — drive the REAL input path a player
 * uses: the public mouse/key entry points, the frame's motion consumer and the
 * commit, in that order, with the editor genuinely open.
 *
 * Every other proof in this file can be green while pressing the button over a
 * wall paints nothing — this feature has already shipped that failure twice, so
 * the click path gets its own end-to-end assertion instead of a proxy.  The
 * stroke it makes is undone before returning: the player's document is left
 * exactly as it was found. */
static void drawing_cmd_fixture_drag_(void)
{
    q2px_topo_rayhit_t hit;
    const char *why = NULL;

    s_fx_pass = s_fx_fail = 0;
    Com_Printf("--- AVFX surface drawing input drag ---\n");

    if (cls.state != ca_active || !cl.bsp) {
        Com_Printf("RESULT: 0 asserted, 1 failed (no active map)\n");
        return;
    }

    bool was_open = s_dr.editor_open;
    if (!was_open && !drawing_editor_open_()) {
        Com_Printf("RESULT: 0 asserted, 1 failed (editor refused to open)\n");
        return;
    }
    fx_(s_dr.editor_open, "the editor must be open");
    fx_(s_dr.mode == Q2DR_MODE_PAINT, "the editor must open in Paint");
    fx_(CL_AvfxSurfaceDrawing_OwnsMouse(), "Paint must own the mouse");

    /* THE PLAYER'S DOCUMENT IS NOT A TEST FIXTURE.  This one paints through
     * the real input path, so every committed figure lands in whatever
     * document is current - and it grew the PO's own q2dm1 file by a few
     * thousand bytes on each run (2026-08-05).  A scratch document is swapped
     * in for the whole test and theirs is put back with its dirty flag and its
     * autosave deadline exactly as they were. */
    q2dr_doc_t drag_keep = s_dr.doc;
    int drag_sel_keep = s_dr.selected_layer;
    bool drag_dirty_keep = s_dr.doc.dirty;
    unsigned drag_autosave_keep = s_dr.autosave_at_ms;
    drawing_scratch_enter_();
    memset(&s_dr.doc, 0, sizeof(s_dr.doc));
    s_dr.doc.opacity = 1.0f;
    s_dr.doc.next_layer_id = 1;
    s_dr.doc.next_effect_id = 1;
    s_dr.doc.next_region_id = 1;
    s_dr.selected_layer = drawing_layer_new_("input drag");
    drawing_undo_clear_();
    drawing_pages_free_();

    /* A latch that can swallow motion must fail OPEN.  Leave a slider drag
     * "held" with the button already up — the state the editor reached when a
     * drag was interrupted by Esc / console / Alt-Tab — and require the very
     * next motion to release it.  Before the fix this state killed drawing for
     * the rest of the session. */
    s_slider_act = DR_ACT_SLIDER_SIZE;
    CL_AvfxSurfaceDrawing_MouseEvent(r_config.width / 2, r_config.height / 2);
    fx_(s_slider_act == 0,
        "a slider latch must release itself once the button is no longer down");
    drawing_input_barrier_("fixture");
    fx_(s_slider_act == 0 && s_dropdown == 0 && !s_rename_active,
        "the input barrier must release every toolbox latch");

    /* A screen point that is NOT over the toolbox — a click there operates the
     * UI by design and must never reach the canvas. */
    int x = r_config.width  / 2;
    int y = r_config.height / 2;
    if (drawing_hit_box_(x, y))
        x = min(r_config.width - 8, s_box_x + s_box_w + 64);
    fx_(!drawing_hit_box_(x, y), "the test point must be outside the toolbox");

    /* HOSTILE PRECONDITIONS — the states a real session actually passes
     * through before the player paints.  Each one has to leave painting
     * working; this feature has now broken here three times. */
    {
        /* a) the toolbox was used: a dropdown was opened, a slider and the
         *    colour picker were grabbed, and the button was released away
         *    from them. */
        drawing_do_action_(DR_ACT_SHAPE);
        fx_(s_dropdown != 0, "the shape dropdown must open");
        drawing_do_action_(DR_ACT_SLIDER_SIZE);
        drawing_do_action_(DR_ACT_PICKER_SV);
        CL_AvfxSurfaceDrawing_KeyEvent(K_MOUSE1, false);
        CL_AvfxSurfaceDrawing_MouseEvent(r_config.width / 2, r_config.height / 2);
        fx_(s_slider_act == 0, "no slider/picker latch may survive the release");

        /* d) the panel was dragged and the button released while the cursor
         *    was still over the panel — the case that made it stick to the
         *    mouse until Esc. */
        drawing_do_action_(DR_ACT_DRAG);
        fx_(s_drag_active, "the title bar must start a panel drag");
        s_dr.cursor_x = s_box_x + 4;
        s_dr.cursor_y = s_box_y + 4;
        CL_AvfxSurfaceDrawing_KeyEvent(K_MOUSE1, false);
        fx_(!s_drag_active,
            va("releasing over the panel must end the panel drag "
               "(dest %d, confirm %d, rename %d, dropdown %d)",
               (int)cls.key_dest, (int)s_confirm_active,
               (int)s_rename_active, (int)s_dropdown));
        drawing_do_action_(DR_ACT_DRAG);
        CL_AvfxSurfaceDrawing_MouseEvent(r_config.width / 2, r_config.height / 2);
        fx_(!s_drag_active,
            "a drag latch must release itself once the button is no longer down");

        /* b) the console was opened and closed over the editor. */
        Key_SetDest(KEY_CONSOLE);
        Key_SetDest(KEY_GAME);
        fx_(s_dr.editor_open, "the editor must survive a console visit");
        fx_(s_dr.mode == Q2DR_MODE_PAINT,
            "the console must not change the editor mode");

        /* c) whatever those left behind, the editor must still own the mouse
         *    and must still accept a paint click. */
        fx_(CL_AvfxSurfaceDrawing_OwnsMouse(),
            "Paint must still own the mouse after the toolbox and the console");
        fx_(s_dropdown == 0 && !s_rename_active,
            "no toolbox latch may survive a top-level transition");
    }

    /* The freehand cases below are about the FREEHAND path: a press lays a
     * dot immediately.  Straight-line mode deliberately lays nothing until the
     * button comes up, so it is forced off here and tested on its own. */
    const uint8_t keep_style = s_dr.style;
    s_dr.style = Q2DR_STYLE_FREE;

    int s0 = s_dr.doc.num_strokes;
    int p0 = s_dr.doc.num_points;

    /* WHERE the player is looking is the map's business, not this test's.  On a
     * deathmatch spawn that faces the sky the centre of the view is not
     * paintable, and the whole input case used to stop there - roughly one run
     * in five on cor_ffa_d, which reads as a regression and is not one.  Scan
     * the viewport for a point that IS paintable and drive the real input path
     * through THAT; only a viewport with no paintable point at all is a
     * precondition this test cannot satisfy. */
    CL_AvfxSurfaceDrawing_MouseEvent(x, y);
    bool valid = drawing_pick_(x, y, &hit, &why);
    if (!valid) {
        for (int gy = 1; gy <= 5 && !valid; gy++) {
            for (int gx = 1; gx <= 5 && !valid; gx++) {
                int cx = r_config.width * gx / 6;
                int cy = r_config.height * gy / 6;
                const char *w2 = NULL;
                if (drawing_hit_box_(cx, cy))
                    continue;
                if (!drawing_pick_(cx, cy, &hit, &w2))
                    continue;
                x = cx; y = cy;
                valid = true;
                CL_AvfxSurfaceDrawing_MouseEvent(x, y);
            }
        }
    }
    fx_(valid, va("some point of the view must be paintable (%s)",
                  why ? why : "no reason given"));
    if (!valid) {
        if (!was_open) drawing_editor_close_();
        goto drag_done;
    }

    CL_AvfxSurfaceDrawing_KeyEvent(K_MOUSE1, true);
    fx_(s_dr.painting, "pressing the button over the world must start a stroke");
    /* The press queues its own sample; anchors are laid by the frame's motion
     * consumer, so a single click becomes a dot on the NEXT frame. */
    drawing_consume_motion_();
    fx_(s_dr.doc.num_points > p0,
        "one click must leave one anchor (a click is a dot)");

    for (int i = 1; i <= 10; i++)
        CL_AvfxSurfaceDrawing_MouseEvent(x + i * 4, y + i * 3);
    drawing_consume_motion_();
    fx_(s_dr.doc.num_points > p0 + 1,
        va("dragging must add anchors (added %d)", s_dr.doc.num_points - p0));

    /* The live preview: pages must exist BEFORE the button is released. */
    fx_(drawing_rasterize_() && s_pg_layers > 0,
        va("the in-flight stroke must rasterize while the button is held (%s)",
           s_pg_reason ? s_pg_reason : "no reason"));

    CL_AvfxSurfaceDrawing_KeyEvent(K_MOUSE1, false);
    fx_(!s_dr.painting, "releasing the button must end the stroke");
    fx_(s_dr.doc.num_strokes == s0 + 1,
        va("release must commit EXACTLY one stroke (%d -> %d)",
           s0, s_dr.doc.num_strokes));

    /* `drag keep` leaves the stroke on the wall so a screenshot can prove the
     * INPUT path produces pixels, not only document records. */
    bool keep = Cmd_Argc() > 2 && !Q_stricmp(Cmd_Argv(2), "keep");
    if (!keep) {
        drawing_undo_();
        fx_(s_dr.doc.num_strokes == s0 && s_dr.doc.num_points == p0,
            "undo must return the document to exactly what it was");

        /* EVERY slider must be draggable, not just the first three: the two
         * opacity rows were rejected by a range test sized to three, so they
         * silently refused to move.  The track geometry is recorded while the
         * panel is DRAWN, which has not happened yet here, so install a known
         * track and drive the same mapping the pointer uses. */
        {
            float sizes[DR_SLIDER_COUNT];
            for (int i = 0; i < DR_SLIDER_COUNT; i++) {
                s_slider_geo[i][0] = 100;
                s_slider_geo[i][1] = 200;
            }
            int li0 = drawing_active_layer_();
            float keep_layer = (li0 >= 0 && li0 < s_dr.doc.num_layers)
                             ? s_dr.doc.layers[li0].opacity : 1.0f;
            float keep_doc = s_dr.doc.opacity;
            uint32_t keep_rev = s_dr.doc.revision;

            sizes[0] = s_dr.size_wu;
            sizes[1] = s_dr.hardness;
            sizes[2] = s_dr.opacity;
            sizes[3] = keep_layer;
            sizes[4] = keep_doc;

            for (int act = DR_ACT_SLIDER_SIZE; act <= DR_ACT_SLIDER_DOC_ALPHA; act++) {
                int i = act - DR_ACT_SLIDER_SIZE;
                /* grab at 1/4 and then at 3/4: at least one must change it */
                drawing_slider_set_(act, 100 + 50);
                drawing_slider_set_(act, 100 + 150);
                float now = (act == DR_ACT_SLIDER_SIZE)  ? s_dr.size_wu
                          : (act == DR_ACT_SLIDER_HARD)  ? s_dr.hardness
                          : (act == DR_ACT_SLIDER_ALPHA) ? s_dr.opacity
                          : (act == DR_ACT_SLIDER_LAYER_ALPHA)
                              ? ((li0 >= 0 && li0 < s_dr.doc.num_layers)
                                 ? s_dr.doc.layers[li0].opacity : sizes[3])
                              : s_dr.doc.opacity;
                if (act == DR_ACT_SLIDER_LAYER_ALPHA && li0 < 0)
                    continue;            /* no layer exists: nothing to dim */
                fx_(now != sizes[i],
                    va("slider %d must respond to a drag", i));
            }

            s_dr.size_wu  = sizes[0];
            s_dr.hardness = sizes[1];
            s_dr.opacity  = sizes[2];
            if (li0 >= 0 && li0 < s_dr.doc.num_layers)
                s_dr.doc.layers[li0].opacity = keep_layer;
            s_dr.doc.opacity = keep_doc;
            s_dr.doc.revision = keep_rev;
        }


    } else {
        fx_(drawing_rasterize_() && s_pg_layers > 0,
            "the committed stroke must still rasterize");
        drawing_publish_pages_();
    }

    /* --- straight lines ------------------------------------------------
     * Press at A, move to B, release: ONE stroke whose anchors run along the
     * screen segment.  Driven through the public entry points, because "the
     * flag is set" says nothing about what a drag does. */
    {
        /* A BIG figure: the defects the PO photographed only appear when the
         * outline is long enough to cross faces and pages. */
        /* WHERE to draw the test figures.
         *
         * Not "wherever the player happens to look": the same code passed on
         * one spawn and produced one-anchor figures on another, because the
         * crosshair had landed on a tiny face.  Find the roomiest face that is
         * genuinely VISIBLE - its centre projects on screen and a pick at that
         * pixel returns that same face - and size the figure to it. */
        int press_x = x, press_y = y, bx = x, by = y;
        bool placed = false;
        {
            const q2px_surface_topology_t *ftopo = Q2PX_SurfaceTopology_Get();
            float best_ext = 0.0f;
            for (int fi = 0; ftopo && fi < ftopo->num_faces; fi++) {
                float e0u, e0v, e1u, e1v;
                q2dr_frame_t ffr;
                q2px_topo_rayhit_t fh;
                int cx2, cy2, rx2, ry2;
                float cu2, cv2, ext;
                if (!Q2PX_SurfaceTopology_FaceExtentUV(ftopo, fi, &e0u, &e0v,
                                                       &e1u, &e1v))
                    continue;
                ext = min(e1u - e0u, e1v - e0v);
                if (ext <= best_ext)
                    continue;
                drawing_frame_of_face_(ftopo, fi, &ffr);
                drawing_frame_project_(&ffr, ftopo->faces[fi].center, &cu2, &cv2);
                if (!drawing_plane_to_screen_(&ffr, cu2, cv2, &cx2, &cy2))
                    continue;
                if (cx2 < 8 || cy2 < 8 || cx2 > r_config.width - 8
                    || cy2 > r_config.height - 8)
                    continue;
                if (drawing_hit_box_(cx2, cy2))
                    continue;
                if (!drawing_pick_(cx2, cy2, &fh, NULL) || fh.topo_face != fi)
                    continue;               /* something else is in the way */
                /* 15% of the face, so even a CIRCLE - which spans twice the
                 * drag in both axes - stays on the surface; a figure that
                 * runs off it breaks into runs and the checks would be
                 * measuring the map. */
                if (!drawing_plane_to_screen_(&ffr, cu2 + ext * 0.15f,
                                              cv2 + ext * 0.15f, &rx2, &ry2))
                    continue;
                if (rx2 < 4 || ry2 < 4 || rx2 > r_config.width - 4
                    || ry2 > r_config.height - 4 || drawing_hit_box_(rx2, ry2))
                    continue;
                best_ext = ext;
                press_x = cx2; press_y = cy2;
                bx = rx2; by = ry2;
                placed = true;
            }
            fx_(placed, va("a roomy visible face must be available for the "
                           "style cases (best extent %.0f wu)", best_ext));
        }
        if (!placed) {
            s_dr.style = keep_style;
            if (!was_open && !keep)
                drawing_editor_close_();
            goto drag_done;
        }

        static const struct {
            int style; const char *name; int min_pts; bool closed;
        } styles[] = {
            { Q2DR_STYLE_LINE,    "line",      8,  false },
            { Q2DR_STYLE_CIRCLE,  "circle",   24,  true  },
            { Q2DR_STYLE_ELLIPSE, "ellipse",  24,  true  },
            { Q2DR_STYLE_SQUARE,  "square",   16,  true  },
            { Q2DR_STYLE_RECT,    "rectangle", 16, true  },
        };
        for (size_t si = 0; si < q_countof(styles); si++) {
            s_dr.style = (uint8_t)styles[si].style;
            int ls = s_dr.doc.num_strokes, lp = s_dr.doc.num_points;

            /* Press at the CENTRE, which the case above proved paintable: a
             * figure has to START on a surface, and pressing over sky would
             * test the sky, not the style. */
            CL_AvfxSurfaceDrawing_MouseEvent(press_x, press_y);
            CL_AvfxSurfaceDrawing_KeyEvent(K_MOUSE1, true);
            fx_(s_dr.doc.num_points == lp,
                va("%s: nothing is laid while the button is held",
                   styles[si].name));
            /* THE GUIDE IS WHERE THE CURSOR IS.  It is drawn by projecting
             * the figure's plane back to the screen, and a wrong vertical
             * convention mirrors it: cursor low, preview high. */
            if (si == 0 && s_line_face >= 0) {
                const q2px_surface_topology_t *gtopo = Q2PX_SurfaceTopology_Get();
                q2dr_frame_t gfr;
                float gu, gv;
                int gx = -1, gy = -1;
                if (gtopo) {
                    drawing_frame_of_face_(gtopo, s_line_face, &gfr);
                    drawing_frame_project_(&gfr, s_line_world, &gu, &gv);
                    fx_(drawing_plane_to_screen_(&gfr, gu, gv, &gx, &gy)
                        && abs(gx - press_x) <= 8 && abs(gy - press_y) <= 8,
                        va("the guide must land under the cursor "
                           "(%d,%d vs %d,%d)", gx, gy, press_x, press_y));
                }
            }
            /* A crooked path through the middle must not deform the figure:
             * only the two ENDS decide it. */
            CL_AvfxSurfaceDrawing_MouseEvent((press_x + bx) / 2,
                                             (press_y + by) / 2 + 40);
            drawing_consume_motion_();
            fx_(s_dr.doc.num_points == lp,
                va("%s: the path between the ends must not bend it",
                   styles[si].name));
            CL_AvfxSurfaceDrawing_MouseEvent(bx, by);
            CL_AvfxSurfaceDrawing_KeyEvent(K_MOUSE1, false);
            fx_(s_dr.doc.num_strokes >= ls + 1,
                va("%s: releasing must commit the figure", styles[si].name));
            if (s_dr.doc.num_strokes >= ls + 1) {
                /* A figure is ONE run unless the outline left the surface, and
                 * each run is its own stroke - the raster joins consecutive
                 * anchors, so a run that spans a gap would draw a bar across
                 * it.  The checks below therefore look at the LONGEST run. */
                int best = ls;
                for (int q = ls; q < s_dr.doc.num_strokes; q++)
                    if (s_dr.doc.strokes[q].num_points
                        > s_dr.doc.strokes[best].num_points)
                        best = q;
                const q2dr_stroke_t *st = &s_dr.doc.strokes[best];
                /* Enough samples FOR ITS OWN LENGTH, not a fixed count: the
                 * figure's length is now the honest surface distance, and at
                 * a grazing view that is shorter than the old plane-projected
                 * one - a fixed 8 rejected a perfectly sound short line. */
                {
                    const q2px_surface_topology_t *ltopo =
                        Q2PX_SurfaceTopology_Get();
                    float lsum = 0.0f;
                    for (int k = 1; k < st->num_points; k++) {
                        const q2dr_point_t *a =
                            &s_dr.doc.points[st->first_point + k - 1];
                        const q2dr_point_t *b =
                            &s_dr.doc.points[st->first_point + k];
                        vec3_t wa, wb;
                        if (!ltopo || !drawing_anchor_world_(ltopo, a, wa)
                            || !drawing_anchor_world_(ltopo, b, wb))
                            continue;
                        lsum += Distance(wa, wb);
                    }
                    float lstep = max(s_dr.size_wu * 0.25f, 0.5f);
                    int lneed = (int)(lsum / (lstep * 2.0f));
                    if (lneed < 2) lneed = 2;
                    fx_(st->num_points >= lneed,
                        va("%s: the figure must carry its samples "
                           "(%d for %.1f wu)", styles[si].name,
                           st->num_points, lsum));
                }
                /* CONTINUITY.  Consecutive anchors must be close enough in
                 * WORLD units that the raster's capsule cannot leave a hole -
                 * a fixed screen step left square notches wherever the outline
                 * crossed a face seam (PO, 2026-08-05).  A break is allowed
                 * only where the chain legitimately restarts (off-surface or
                 * behind the toolbox), which cannot happen along this drag. */
                const q2px_surface_topology_t *ctopo = Q2PX_SurfaceTopology_Get();
                float worst = 0.0f;
                int worst_at = -1;
                for (int k = 1; k < st->num_points; k++) {
                    const q2dr_point_t *a = &s_dr.doc.points[st->first_point + k - 1];
                    const q2dr_point_t *b = &s_dr.doc.points[st->first_point + k];
                    vec3_t wa, wb;
                    if (!ctopo || !drawing_anchor_world_(ctopo, a, wa)
                        || !drawing_anchor_world_(ctopo, b, wb))
                        continue;
                    float d = Distance(wa, wb);
                    if (d > worst) { worst = d; worst_at = k; }
                }
                fx_(worst <= max(s_dr.size_wu * 0.5f, 1.0f),
                    va("%s: the outline must be CONTINUOUS - worst gap %.1f wu "
                       "at anchor %d (brush %.1f)", styles[si].name, worst,
                       worst_at, s_dr.size_wu));
                /* CLOSURE.  A rectangle that ran out of samples drew its top
                 * and its right side and stopped (PO, 2026-08-05), so a closed
                 * style must put anchors on ALL FOUR sides of its own bounding
                 * box, not merely "enough" of them. */
                /* STRAIGHTNESS.  A rectangle must be a rectangle ON THE
                 * WALL, so its outline may turn only at its CORNERS: four
                 * kinks for a box, none for a line.  Building the figure in
                 * screen space made an oblique wall bend the edges (PO,
                 * 2026-08-05), and only a geometric check tells that apart
                 * from "it looked fine from where I drew it". */
                if (ctopo && (styles[si].style == Q2DR_STYLE_LINE
                              || styles[si].style == Q2DR_STYLE_RECT
                              || styles[si].style == Q2DR_STYLE_SQUARE)) {
                    q2dr_frame_t fr;
                    int seed = drawing_topo_face_of_bsp_(ctopo,
                                   s_dr.doc.points[st->first_point].bsp_face);
                    if (seed >= 0 && st->num_points >= 4) {
                        drawing_frame_of_face_(ctopo, seed, &fr);
                        int kinks = 0;
                        float pu = 0, pv = 0, qu = 0, qv = 0;
                        int have = 0;
                        for (int k = 0; k < st->num_points; k++) {
                            vec3_t w;
                            float cu2, cv2;
                            if (!drawing_anchor_world_(ctopo,
                                    &s_dr.doc.points[st->first_point + k], w))
                                continue;
                            drawing_frame_project_(&fr, w, &cu2, &cv2);
                            if (have < 2) {
                                if (have == 0) { pu = cu2; pv = cv2; }
                                else           { qu = cu2; qv = cv2; }
                                have++;
                                continue;
                            }
                            float ax2 = qu - pu, ay2 = qv - pv;
                            float bx2 = cu2 - qu, by2 = cv2 - qv;
                            float la = sqrtf(ax2 * ax2 + ay2 * ay2);
                            float lb = sqrtf(bx2 * bx2 + by2 * by2);
                            if (la > 0.01f && lb > 0.01f) {
                                float cosang = (ax2 * bx2 + ay2 * by2) / (la * lb);
                                if (cosang < 0.94f)      /* > ~20 degrees */
                                    kinks++;
                            }
                            pu = qu; pv = qv; qu = cu2; qv = cv2;
                        }
                        int allowed = (styles[si].style == Q2DR_STYLE_LINE) ? 0 : 4;
                        fx_(kinks <= allowed,
                            va("%s: the outline may turn only at its corners "
                               "(%d turns, %d allowed)", styles[si].name,
                               kinks, allowed));
                    }
                }
                if (styles[si].closed && ctopo) {
                    vec3_t lo, hi;
                    bool any = false;
                    for (int k = 0; k < st->num_points; k++) {
                        vec3_t w;
                        if (!drawing_anchor_world_(ctopo,
                                &s_dr.doc.points[st->first_point + k], w))
                            continue;
                        if (!any) { VectorCopy(w, lo); VectorCopy(w, hi); any = true; }
                        for (int c = 0; c < 3; c++) {
                            if (w[c] < lo[c]) lo[c] = w[c];
                            if (w[c] > hi[c]) hi[c] = w[c];
                        }
                    }
                    /* The two axes the figure actually spans. */
                    int a0 = 0, a1 = 1;
                    {
                        float ext[3];
                        for (int c = 0; c < 3; c++) ext[c] = hi[c] - lo[c];
                        int smallest = 0;
                        for (int c = 1; c < 3; c++)
                            if (ext[c] < ext[smallest]) smallest = c;
                        a0 = (smallest + 1) % 3;
                        a1 = (smallest + 2) % 3;
                    }
                    int side[4] = { 0, 0, 0, 0 };
                    float mid0 = 0.5f * (lo[a0] + hi[a0]);
                    float mid1 = 0.5f * (lo[a1] + hi[a1]);
                    float q0 = 0.25f * (hi[a0] - lo[a0]);
                    float q1 = 0.25f * (hi[a1] - lo[a1]);
                    for (int k = 0; k < st->num_points; k++) {
                        vec3_t w;
                        if (!drawing_anchor_world_(ctopo,
                                &s_dr.doc.points[st->first_point + k], w))
                            continue;
                        if (w[a0] < mid0 - q0) side[0]++;
                        if (w[a0] > mid0 + q0) side[1]++;
                        if (w[a1] < mid1 - q1) side[2]++;
                        if (w[a1] > mid1 + q1) side[3]++;
                    }
                    fx_(any && side[0] && side[1] && side[2] && side[3],
                        va("%s: a closed figure must reach all four sides "
                           "(%d/%d/%d/%d)", styles[si].name,
                           side[0], side[1], side[2], side[3]));
                }
                fx_(st->tool == s_dr.tool && st->size_wu == s_dr.size_wu
                    && st->hardness == s_dr.hardness
                    && st->opacity == s_dr.opacity,
                    va("%s: it uses the CURRENT brush, like any other stroke",
                       styles[si].name));
            }
        }
        s_dr.style = keep_style;
    }

    if (!was_open && !keep)
        drawing_editor_close_();

drag_done:
    /* The scratch document goes away and the player's comes back exactly as it
     * was - including the two fields that decide whether it gets written. */
    drawing_doc_free_(&s_dr.doc);
    drawing_pages_free_();
    s_dr.doc = drag_keep;
    drawing_scratch_leave_();
    s_dr.selected_layer = drag_sel_keep;
    s_dr.doc.dirty = drag_dirty_keep;
    s_dr.autosave_at_ms = drag_autosave_keep;
    drawing_undo_clear_();
    drawing_rasterize_();
    Com_Printf("RESULT: %d asserted, %d failed\n",
               s_fx_pass + s_fx_fail, s_fx_fail);
}

/* Is this face's own centre resolvable by a ray fired at it from in front?
 * Only such a face can test the picker; an occluded one tests the map. */

/* The reference shapes from `Drawing/Untitled.png`, drawn programmatically on
 * a real face of the loaded map and solved through the REAL solver.
 *
 * The last of them is the one that matters most: a clearly open arc must be
 * REFUSED.  A contour tool that guesses a closure would flood a whole wall on
 * a single misplaced click, and the reference exists precisely to forbid it.
 */
static void drawing_fixture_contour_(const q2px_surface_topology_t *topo,
                                     int face)
{
    const q2px_topo_face_t *f = &topo->faces[face];
    vec3_t o, T, B, rel;
    float cu, cv;
    uint32_t layer_id;
    int li;

    li = drawing_layer_new_("contour");
    if (li < 0) {
        fx_(false, "a contour test layer must be creatable");
        return;
    }
    s_dr.selected_layer = li;
    layer_id = s_dr.doc.layers[li].id;

    Q2PX_SurfaceTopology_FaceBasis(topo, face, o, T, B);
    VectorSubtract(f->center, o, rel);
    cu = DotProduct(rel, T);
    cv = DotProduct(rel, B);

    /* Scale every shape to the FACE.  A circle wider than the wall it is drawn
     * on genuinely is an open contour - its interior runs off the surface -
     * and testing that instead of the shape itself would prove nothing about
     * closure. */
    float ex_u0 = 0.0f, ex_v0 = 0.0f, ex_u1 = 0.0f, ex_v1 = 0.0f;
    float fit = 24.0f;
    if (Q2PX_SurfaceTopology_FaceExtentUV(topo, face, &ex_u0, &ex_v0,
                                          &ex_u1, &ex_v1)) {
        float su = (ex_u1 - ex_u0), sv = (ex_v1 - ex_v0);
        fit = min(su, sv) * 0.30f;
    }
    if (fit < 6.0f)  fit = 6.0f;
    if (fit > 40.0f) fit = 40.0f;

    struct {
        const char *name;
        int   sides;        /* polygon sides, 0 = circle-ish */
        float ru, rv;       /* radii in world units */
        float open_deg;     /* size of the deliberate gap, degrees */
        bool  expect_fill;
    } cases[] = {
        { "a closed circle must fill",              24, 1.00f, 1.00f,  0.0f, true  },
        { "an irregular closed polygon must fill",   7, 1.00f, 0.70f,  0.0f, true  },
        { "a narrow closed shape must fill",        20, 1.00f, 0.35f,  0.0f, true  },
        { "a small hand gap must still fill",       24, 1.00f, 1.00f,  6.0f, true  },
        { "a clearly open shape must NOT fill",     24, 1.00f, 1.00f, 90.0f, false },
        /* The PO's actual case: a circle drawn on a tiled floor is WIDER than
         * the BSP face it was started on.  It must fill anyway - what is
         * inside the shape gets filled, however many faces that crosses. */
        { "a circle wider than its BSP face must fill", 24, 2.60f, 2.60f, 0.0f, true },
    };

    for (size_t ci = 0; ci < q_countof(cases); ci++) {
        /* Each case owns a clean layer, so one shape cannot close another. */
        for (int i = s_dr.doc.num_strokes - 1; i >= 0; i--)
            if (s_dr.doc.strokes[i].layer_id == layer_id)
                s_dr.doc.num_strokes = i;
        s_dr.doc.num_points = 0;
        for (int i = 0; i < s_dr.doc.num_strokes; i++)
            s_dr.doc.num_points += s_dr.doc.strokes[i].num_points;

        s_dr.tool = Q2DR_TOOL_BRUSH;
        s_dr.size_wu = 2.0f;
        s_dr.hardness = 1.0f;
        s_dr.opacity = 1.0f;
        s_dr.fx_blink_on = s_dr.fx_deform_on = false;
        s_dr.fx_active_group = 0;

        if (!drawing_stroke_begin_()) {
            fx_(false, va("%s: the outline must start", cases[ci].name));
            continue;
        }
        int steps = cases[ci].sides > 0 ? cases[ci].sides * 4 : 96;
        float span = 360.0f - cases[ci].open_deg;
        for (int k = 0; k <= steps; k++) {
            float a = (span * (float)k / (float)steps) * (float)M_PI / 180.0f;
            q2px_topo_rayhit_t h;
            memset(&h, 0, sizeof(h));
            h.topo_face = face;
            h.bsp_face  = f->bsp_face_index;
            VectorCopy(f->normal, h.normal);
            VectorCopy(o, h.point);
            VectorMA(h.point, cu + cases[ci].ru * fit * cosf(a), T, h.point);
            VectorMA(h.point, cv + cases[ci].rv * fit * sinf(a), B, h.point);
            drawing_stroke_point_(&h);
        }
        drawing_stroke_commit_();

        q2px_topo_rayhit_t seed;
        memset(&seed, 0, sizeof(seed));
        seed.topo_face = face;
        seed.bsp_face  = f->bsp_face_index;
        VectorCopy(f->normal, seed.normal);
        VectorCopy(f->center, seed.point);

        q2dr_contour_t c;
        unsigned t0 = (unsigned)Sys_Microseconds();
        bool ok = drawing_contour_solve_(topo, &seed, layer_id,
                                         Q2DR_GAP_TOL_DEFAULT, &c);
        unsigned us = (unsigned)(Sys_Microseconds() - t0);
        fx_(ok == cases[ci].expect_fill,
            va("%s (%s, %u us)", cases[ci].name,
               ok ? "filled" : (c.error_en ? c.error_en : "refused"), us));
        if (ok) {
            fx_(c.num_loops >= 1 && c.num_pts >= 3,
                va("%s: the region must be real geometry", cases[ci].name));
            fx_(c.cells > 100,
                va("%s: the interior must be more than a few cells",
                   cases[ci].name));
            /* How many faces does this shape actually cover?  A fill that
             * stops at a face seam is the exact defect the PO reported, and
             * counting the covered faces is what makes the difference
             * visible to a test instead of only to an eye. */
            if (cases[ci].ru > 2.0f) {
                vec3_t wmin, wmax;
                bool any = false;
                int covered = 0;
                for (int li2 = 0; li2 < c.num_loops; li2++) {
                    for (int k2 = 0; k2 < c.loops[li2].num_points; k2++) {
                        const q2dr_uv_t *uv =
                            &c.pts[c.loops[li2].first_point + k2];
                        vec3_t wp;
                        drawing_frame_world_(&c.frame, uv->u, uv->v, wp);
                        if (!any) {
                            VectorCopy(wp, wmin); VectorCopy(wp, wmax);
                            any = true;
                        } else {
                            for (int cc = 0; cc < 3; cc++) {
                                if (wp[cc] < wmin[cc]) wmin[cc] = wp[cc];
                                if (wp[cc] > wmax[cc]) wmax[cc] = wp[cc];
                            }
                        }
                    }
                }
                float d_lo_u = 0, d_hi_u = 0, d_lo_v = 0, d_hi_v = 0;
                for (int li2 = 0, seen2 = 0; li2 < c.num_loops; li2++)
                    for (int k2 = 0; k2 < c.loops[li2].num_points;
                         k2++, seen2++) {
                        const q2dr_uv_t *uv =
                            &c.pts[c.loops[li2].first_point + k2];
                        if (!seen2) {
                            d_lo_u = d_hi_u = uv->u;
                            d_lo_v = d_hi_v = uv->v;
                        } else {
                            if (uv->u < d_lo_u) d_lo_u = uv->u;
                            if (uv->u > d_hi_u) d_hi_u = uv->u;
                            if (uv->v < d_lo_v) d_lo_v = uv->v;
                            if (uv->v > d_hi_v) d_hi_v = uv->v;
                        }
                    }
                q2dr_unroll_t cun;
                if (any && drawing_unroll_build_(topo, face, &cun)) {
                    covered = drawing_unroll_overlap_count_(topo, &cun,
                                                            d_lo_u, d_hi_u,
                                                            d_lo_v, d_hi_v);
                    drawing_unroll_free_(&cun);
                }
                /* Only meaningful when the shape really IS bigger than the
                 * face it started on; on a map whose roomiest face is huge it
                 * would otherwise fail for a reason that says nothing about
                 * the rule. */
                float e0u, e0v, e1u, e1v;
                bool bigger = false;
                if (Q2PX_SurfaceTopology_FaceExtentUV(topo, face, &e0u, &e0v,
                                                      &e1u, &e1v))
                    bigger = (2.0f * cases[ci].ru * fit) > min(e1u - e0u,
                                                               e1v - e0v);
                fx_(!bigger || covered > 1,
                    va("%s: the shape must cover more than one BSP face "
                       "(covered %d)", cases[ci].name, covered));
            }
        }
        drawing_contour_free_(&c);

        /* THE ANSWER MAY NOT DEPEND ON THE TOLERANCE SLIDER.
         *
         * Every case above was solved at the DEFAULT tolerance only, and that
         * is exactly how a closed rectangle came to be refused at the maximum:
         * the closing ate the outline from the edge of the analysis window
         * inwards, one cell per pass (PO, 2026-08-05).  A shape that is closed
         * is closed at every setting, and one that is clearly open stays
         * open. */
        if (cases[ci].open_deg == 0.0f || cases[ci].open_deg >= 90.0f) {
            static const float sweep[3] = { 0.0f, 6.0f, Q2DR_GAP_TOL_MAX };
            for (int t = 0; t < 3; t++) {
                q2dr_contour_t s;
                bool sok = drawing_contour_solve_(topo, &seed, layer_id,
                                                  sweep[t], &s);
                fx_(sok == cases[ci].expect_fill,
                    va("%s - and the same answer at gap tolerance %.0f (%s)",
                       cases[ci].name, sweep[t],
                       sok ? "filled" : (s.error_en ? s.error_en : "refused")));
                drawing_contour_free_(&s);
            }
        }

        /* THE SOLVE RUNS OFF THE CLICK.
         *
         * It costs 40-80 ms on a real drawing and used to run inside the
         * click, so the game stopped for it while the player still held the
         * mouse.  Exercised through the SAME entry the click uses - a resolved
         * surface point - not through the synchronous helper the assertions
         * above use, because "the solver works" and "the click no longer waits
         * for it" are different claims. */
        if (ci == 0) {
            unsigned before_regions = (unsigned)s_dr.doc.num_regions;
            bool started = drawing_contour_begin_(&seed);
            fx_(started && s_contour_job != NULL,
                "the fill must start on the worker, not inside the click");
            fx_(!started || s_dr.contour_status != NULL,
                "and it must say so while it runs");
            drawing_contour_barrier_();
            fx_(s_contour_job == NULL,
                "the barrier must retire the job it waited for");
            fx_((unsigned)s_dr.doc.num_regions == before_regions + 1
                && s_dr.contour_status == NULL,
                va("the worker's region must be committed on the main thread "
                   "(regions %u -> %u, status %s)", before_regions,
                   (unsigned)s_dr.doc.num_regions,
                   s_dr.contour_status ? s_dr.contour_status : "ok"));

            /* And a solve whose document moved on under it may NOT commit: the
             * region describes ink that is no longer on the wall. */
            unsigned stale_regions = (unsigned)s_dr.doc.num_regions;
            if (drawing_contour_begin_(&seed)) {
                s_dr.doc.revision++;          /* as an edit would */
                drawing_contour_barrier_();
                fx_((unsigned)s_dr.doc.num_regions == stale_regions
                    && s_dr.contour_status != NULL,
                    va("a solve whose document changed under it must refuse, "
                       "not commit a stale shape (regions %u -> %u)",
                       stale_regions, (unsigned)s_dr.doc.num_regions));
            }
        }

    }

    /* THE BOUNDARY IS THE PICTURE, NOT THE SELECTED LAYER.  An outline on one
     * layer closes a fill made on another - the player pours on a separate
     * layer precisely so the outline can later be hidden or deleted with the
     * fill staying put.  And a HIDDEN layer is not part of the picture, so
     * its ink is no wall (PO, 2026-08-06). */
    {
        int li_other = drawing_layer_new_("contour-other");
        int li_ring = drawing_layer_index_by_id_(layer_id);
        if (li_other >= 0 && li_ring >= 0) {
            q2px_topo_rayhit_t seed2;
            q2dr_contour_t c2;
            memset(&seed2, 0, sizeof(seed2));
            seed2.topo_face = face;
            seed2.bsp_face  = f->bsp_face_index;
            VectorCopy(f->normal, seed2.normal);
            VectorCopy(f->center, seed2.point);
            s_dr.selected_layer = li_other;
            bool ok2 = drawing_contour_solve_(topo, &seed2,
                                              s_dr.doc.layers[li_other].id,
                                              Q2DR_GAP_TOL_DEFAULT, &c2);
            fx_(ok2, va("an outline on ANOTHER layer closes the fill (%s)",
                        ok2 ? "filled"
                            : (c2.error_en ? c2.error_en : "refused")));
            drawing_contour_free_(&c2);
            s_dr.doc.layers[li_ring].visible = false;
            bool ok3 = drawing_contour_solve_(topo, &seed2,
                                              s_dr.doc.layers[li_other].id,
                                              Q2DR_GAP_TOL_DEFAULT, &c2);
            fx_(!ok3, "a HIDDEN layer is not part of the picture: its ink "
                      "closes nothing");
            drawing_contour_free_(&c2);
            s_dr.doc.layers[li_ring].visible = true;
        }
    }
}

static bool fx_face_probe_(const q2px_surface_topology_t *topo, int fi)
{
    const q2px_topo_face_t *f = &topo->faces[fi];
    vec3_t start, dir;
    q2px_topo_rayhit_t hit;

    VectorMA(f->center, 48.0f, f->normal, start);
    VectorNegate(f->normal, dir);
    return Q2PX_SurfaceTopology_ResolveRayHit(topo, start, dir, 4096.0f,
                                              NULL, -1.0f, &hit)
        && hit.topo_face == fi;
}

/* One synthetic ray hit at a face's centre, the way every map fixture here
 * builds its clicks. */
static void fxm_hit_(const q2px_surface_topology_t *topo, int face,
                     q2px_topo_rayhit_t *h)
{
    const q2px_topo_face_t *f = &topo->faces[face];
    memset(h, 0, sizeof(*h));
    h->topo_face = face;
    h->bsp_face = f->bsp_face_index;
    VectorCopy(f->normal, h->normal);
    VectorCopy(f->center, h->point);
}

/* `avfx_surface_drawing_fixture materials` — the portable material product:
 * capture membership, container round trip, transactional library save, the
 * RU name, repeated atomic placement with fresh ids, one undo per click, a
 * refused click spending nothing, and no live library link. */
static void drawing_cmd_fixture_materials_(void)
{
    const q2px_surface_topology_t *topo = Q2PX_SurfaceTopology_Get();
    static const char *NAME_RU = "\xd0\xa4\xd0\xb8\xd0\xba\xd1\x81\xd1\x82"
                                 "\xd1\x83\xd1\x80\xd0\xb0";   /* «Фикстура» */
    unsigned char *snap;
    size_t snap_len = 0;
    int floor1 = -1, floor2 = -1;

    s_fx_pass = s_fx_fail = 0;
    if (!topo || !s_dr.doc_loaded || !s_dr.id.valid) {
        fx_(false, "materials-fixture-needs-an-active-map");
        Com_Printf("RESULT: %d asserted, %d failed\n",
                   s_fx_pass + s_fx_fail, s_fx_fail);
        return;
    }
    for (int i = 0; i < topo->num_faces && (floor1 < 0 || floor2 < 0); i++) {
        if (topo->faces[i].normal[2] < 0.7f || !fx_face_probe_(topo, i))
            continue;
        if (floor1 < 0)
            floor1 = i;
        else if (i != floor1)
            floor2 = i;
    }
    if (floor1 < 0 || floor2 < 0) {
        fx_(false, "materials-fixture-finds-two-floor-faces");
        Com_Printf("RESULT: %d asserted, %d failed\n",
                   s_fx_pass + s_fx_fail, s_fx_fail);
        return;
    }

    snap = drawing_snapshot_(&snap_len);
    bool old_write = s_fxm_write;
    s_fxm_write = true;
    /* The player's document is swapped OUT for the whole case: the scratch
     * guard refuses every save (including the debounced autosave a placement
     * arms), so no fixture content can ever reach the player's file — the
     * exact leak the first Release-tree run of this case produced. */
    drawing_scratch_enter_();
    drawing_undo_clear_();
    drawing_doc_free_(&s_dr.doc);
    s_dr.doc.opacity = 1.0f;
    s_dr.doc.next_layer_id = 1;
    s_dr.doc.next_effect_id = 1;
    s_dr.doc.next_region_id = 1;
    s_dr.doc_loaded = true;
    s_dr.doc.revision++;

    if (drawing_active_layer_() < 0)
        drawing_layer_new_("fixture");

    /* The material is the VISIBLE DRAWING: an empty document has nothing
     * to save, and a document drawn BEFORE the toggle saves as-is (PO
     * 2026-08-14: draw first, enable later, save must work). */
    drawing_capture_begin_();
    fx_(!drawing_capture_nonempty_(), "materials-capture-starts-empty");
    drawing_capture_end_();
    fx_(fx_commit_stroke_(topo, floor1), "materials-pre-stroke-commits");
    drawing_capture_begin_();
    fx_(drawing_capture_nonempty_(),
        "materials-capture-adopts-the-existing-drawing");
    fx_(fx_commit_stroke_(topo, floor1), "materials-captured-stroke-1");
    bool keep_blink = s_dr.fx_blink_on;
    s_dr.fx_blink_on = true;
    drawing_fx_flags_changed_();
    fx_(fx_commit_stroke_(topo, floor1), "materials-captured-stroke-2-blinks");
    s_dr.fx_blink_on = keep_blink;
    drawing_fx_flags_changed_();
    fx_(drawing_capture_nonempty_(), "materials-capture-is-nonempty");

    q2drmat_t m;
    const char *err = drawing_mat_build_from_capture_(&m);
    fx_(err == NULL, "materials-capture-builds");
    if (err) {
        Com_Printf("  build error: %s\n", err);
        goto out;
    }
    fx_(m.num_strokes == 3 && m.num_points == 9,
        "materials-capture-includes-the-whole-visible-drawing");
    fx_(m.num_effects == 1 && m.strokes[2].effect_index == 1
        && m.strokes[0].effect_index == 0 && m.strokes[1].effect_index == 0,
        "materials-capture-carries-the-blink-group");
    {
        /* Normalized around the pivot: the bounding box straddles zero. */
        float mn = 1e30f, mx = -1e30f;
        for (int i = 0; i < m.num_points; i++) {
            if (m.points[i].x < mn) mn = m.points[i].x;
            if (m.points[i].x > mx) mx = m.points[i].x;
        }
        fx_(mn <= 0.0f && mx >= 0.0f, "materials-pivot-centres-the-bbox");
    }

    /* Container round trip is byte-exact; corruption is refused. */
    {
        size_t l1 = 0, l2 = 0;
        unsigned char *b1, *b2;
        q2drmat_t back;
        Q_strlcpy(m.name, NAME_RU, sizeof(m.name));
        b1 = drawing_mat_serialize_(&m, &l1);
        fx_(drawing_mat_parse_(b1, l1, &back) == NULL,
            "materials-container-parses");
        b2 = drawing_mat_serialize_(&back, &l2);
        fx_(l1 == l2 && memcmp(b1, b2, l1) == 0,
            "materials-container-round-trips-byte-exactly");
        drawing_mat_free_(&back);
        b1[l1 / 2] ^= 0x5a;
        fx_(drawing_mat_parse_(b1, l1, &back) != NULL,
            "materials-container-rejects-corruption");
        drawing_mat_free_(&back);
        Z_Free(b1);
        Z_Free(b2);
    }

    /* Transactional library save with every injected failure old-or-new. */
    {
        const char *why = NULL;
        fx_(drawing_mat_save_(&m, &why), "materials-library-save");
        fx_(drawing_mat_exists_(NAME_RU), "materials-library-file-exists");
        char rel[Q2DRMAT_PATH_MAX];
        drawing_mat_filename_(NAME_RU, rel, sizeof(rel));
        void *good = NULL;
        int glen = FS_LoadFileEx(rel, &good, FS_TYPE_REAL | FS_PATH_BASE,
                                 TAG_FILESYSTEM);
        for (int stage = 1; stage <= 5; stage++) {
            s_matsave_fail_stage = stage;
            bool wrote = drawing_mat_save_(&m, &why);
            s_matsave_fail_stage = 0;
            void *now = NULL;
            int nlen = FS_LoadFileEx(rel, &now, FS_TYPE_REAL | FS_PATH_BASE,
                                     TAG_FILESYSTEM);
            char what[64];
            Q_snprintf(what, sizeof(what),
                       "materials-save-inject-%d-keeps-the-old-file", stage);
            fx_(!wrote && nlen == glen && now && good
                && memcmp(now, good, (size_t)glen) == 0, what);
            if (now)
                FS_FreeFile(now);
        }
        if (good)
            FS_FreeFile(good);
        drawing_mat_list_build_();
        bool found = false;
        for (int i = 0; i < s_mat_count; i++)
            if (!strcmp(s_mat_list[i].name, NAME_RU))
                found = true;
        fx_(found, "materials-list-shows-the-russian-name");
    }

    /* PO round 3 regression trap.  In the shipped 2026-08-14 11:30 build,
     * FIVE silent kill-switches (snapshot undo/redo, layer delete, clear,
     * undo past the watermark) could reset the capture between the draw
     * and the save, producing «Сначала включи...» with the checkbox ON.
     * The exact PO flow - enable, then draw, then save - plus each of the
     * destructive operations in between must save now. */
    {
        drawing_capture_end_();
        drawing_capture_begin_();                      /* галочка включена */
        drawing_clear_(true);                          /* a clear happens  */
        fx_(!drawing_capture_nonempty_(),
            "materials-clear-just-empties-the-drawing");
        fx_(fx_commit_stroke_(topo, floor1),           /* нарисовал фигуру */
            "materials-post-clear-stroke-commits");
        fx_(drawing_capture_nonempty_(),
            "materials-enable-clear-draw-save-works");
        fx_(drawing_undo_(),                           /* и передумал раз  */
            "materials-mid-session-undo-succeeds");
        fx_(fx_commit_stroke_(topo, floor1),
            "materials-post-undo-stroke-commits");
        fx_(drawing_capture_nonempty_(),
            "materials-enable-undo-draw-save-works");
        q2drmat_t trap;
        const char *terr = drawing_mat_build_from_capture_(&trap);
        fx_(terr == NULL && trap.num_strokes >= 1,
            "materials-trapped-flow-actually-builds");
        drawing_mat_free_(&trap);
    }

    /* PO round 4 regression trap: a material carrying a CONTOUR region.
     * The serializer wrote num_regions = 0 for exactly this shape; only the
     * LOAD side validated, so the overwrite prompt saw the file while the
     * library dialog silently skipped it and showed an empty list. */
    {
        const q2px_topo_face_t *tf = &topo->faces[floor1];
        q2px_topo_rayhit_t h;
        q2dr_contour_t c;
        q2dr_uv_t cpts[3];
        const char *why = NULL;
        memset(&h, 0, sizeof(h));
        h.topo_face = floor1;
        h.bsp_face  = tf->bsp_face_index;
        VectorCopy(tf->normal, h.normal);
        VectorCopy(tf->center, h.point);
        memset(&c, 0, sizeof(c));
        cpts[0].u = 0.0f; cpts[0].v = 0.0f;
        cpts[1].u = 8.0f; cpts[1].v = 0.0f;
        cpts[2].u = 0.0f; cpts[2].v = 8.0f;
        c.pts = cpts;
        c.num_pts = 3;
        c.loops[0].first_point = 0;
        c.loops[0].num_points = 3;
        c.loops[0].is_hole = 0;
        c.num_loops = 1;
        fx_(drawing_contour_commit_(&h, &c), "materials-contour-commits");
        q2drmat_t cm;
        const char *cerr = drawing_mat_build_from_capture_(&cm);
        fx_(cerr == NULL && cm.num_regions == 1 && cm.num_loops == 1
            && cm.num_rpoints == 3,
            "materials-contour-region-is-counted");
        if (cerr) {
            Com_Printf("  contour build error: %s\n", cerr);
        } else {
            Q_strlcpy(cm.name, "Заливка-ловушка", sizeof(cm.name));
            fx_(drawing_mat_save_(&cm, &why),
                "materials-contour-save-passes-its-own-parse");
            char crel[Q2DRMAT_PATH_MAX];
            drawing_mat_filename_(cm.name, crel, sizeof(crel));
            q2drmat_t back;
            fx_(drawing_mat_load_rel_(crel, &back, &why)
                && back.num_regions == 1,
                "materials-contour-material-loads-back");
            drawing_mat_free_(&back);
            drawing_mat_list_build_();
            bool cfound = false;
            for (int i = 0; i < s_mat_count; i++)
                if (!strcmp(s_mat_list[i].name, "Заливка-ловушка"))
                    cfound = true;
            fx_(cfound, "materials-contour-material-is-listed");
            FS_RemoveFileEx(crel, FS_PATH_BASE);
        }
        drawing_mat_free_(&cm);
    }

    /* Placement: 1/8/32 repeated ATOMIC copies, fresh ids, one undo each. */
    {
        const char *why = NULL;
        q2px_topo_rayhit_t hit;
        drawing_place_disarm_();
        char rel[Q2DRMAT_PATH_MAX];
        drawing_mat_filename_(NAME_RU, rel, sizeof(rel));
        fx_(drawing_mat_load_rel_(rel, &s_place.mat, &why),
            "materials-load-arms-from-the-library");
        s_place.armed = true;
        s_place.scale = 1.0f;
        s_place.rot_deg = 0.0f;
        s_place.mirror = false;

        int strokes0 = s_dr.doc.num_strokes;
        int effects0 = s_dr.doc.num_effects;
        uint32_t first_ids[32];
        bool counts_ok = true, ids_fresh = true;
        fxm_hit_(topo, floor2, &hit);
        for (int i = 0; i < 32; i++) {
            if (!drawing_place_at_(&hit, &why)) {
                counts_ok = false;
                Com_Printf("  place %d refused: %s\n", i, why ? why : "?");
                break;
            }
            if (s_dr.doc.num_strokes != strokes0 + (i + 1) * 3)
                counts_ok = false;
            uint32_t eid =
                s_dr.doc.strokes[s_dr.doc.num_strokes - 1].effect_group;
            first_ids[i] = eid;
            for (int j = 0; j < i; j++)
                if (first_ids[j] == eid)
                    ids_fresh = false;
        }
        fx_(counts_ok, "materials-32-placements-have-exact-counts");
        fx_(ids_fresh, "materials-every-instance-gets-fresh-effect-ids");
        fx_(s_dr.doc.num_effects == effects0 + 32,
            "materials-instances-do-not-share-library-effects");
        int strokes_now = s_dr.doc.num_strokes;
        fx_(drawing_undo_() && s_dr.doc.num_strokes == strokes_now - 3,
            "materials-one-click-is-one-undo");
        fx_(drawing_redo_() && s_dr.doc.num_strokes == strokes_now,
            "materials-redo-restores-the-instance");

        /* A refused click spends nothing: an implausible scale cannot fit
         * the connected surface, so the plan must refuse BEFORE mutation. */
        {
            unsigned failed0 = s_place.failed;
            int undo_before = s_undo_count;
            s_place.scale = 4.0f;
            float keep = s_place.mat.points ? 1.0f : 1.0f;
            (void)keep;
            /* Blow the template up far past any q2dm1 room. */
            for (int i = 0; i < s_place.mat.num_points; i++) {
                s_place.mat.points[i].x *= 4096.0f;
                s_place.mat.points[i].y *= 4096.0f;
            }
            bool placed = drawing_place_at_(&hit, &why);
            fx_(!placed && s_dr.doc.num_strokes == strokes_now
                && s_undo_count == undo_before
                && s_place.failed == failed0 + 1,
                "materials-refused-click-spends-nothing");
        }

        /* No live library link: deleting the file changes no placed stroke. */
        FS_RemoveFileEx(rel, FS_PATH_BASE);
        fx_(!drawing_mat_exists_(NAME_RU)
            && s_dr.doc.num_strokes == strokes_now,
            "materials-instances-survive-library-deletion");
        drawing_place_disarm_();
    }

out:
    drawing_mat_free_(&m);
    drawing_capture_end_();
    drawing_place_disarm_();
    s_fxm_write = old_write;
    if (snap) {
        drawing_restore_(snap, snap_len);
        free(snap);
        s_dr.doc.dirty = false;
    }
    s_dr.autosave_at_ms = 0;
    drawing_undo_clear_();
    drawing_scratch_leave_();
    Com_Printf("RESULT: %d asserted, %d failed\n",
               s_fx_pass + s_fx_fail, s_fx_fail);
}

/* Write one minimal valid legacy working copy for a synthetic identity. */
static bool fxds_make_local_(const char *map, uint32_t csum,
                             q2dr_identity_t *out_id)
{
    q2dr_doc_t d;
    q2dr_editor_state_t ed;
    unsigned char *bytes;
    size_t len = 0;
    char rel[MAX_QPATH];

    memset(out_id, 0, sizeof(*out_id));
    Q_strlcpy(out_id->mod, "fixture", sizeof(out_id->mod));
    Q_strlcpy(out_id->map, map, sizeof(out_id->map));
    out_id->checksum = csum;
    out_id->face_count = 64;
    out_id->topo_schema = 1;
    out_id->valid = true;

    memset(&d, 0, sizeof(d));
    memset(&ed, 0, sizeof(ed));
    ed.size_wu = 4.0f;
    ed.hardness = 1.0f;
    ed.opacity = 1.0f;
    drawing_doc_reserve_layers_(&d, 1);
    d.layers[0].id = 1;
    Q_strlcpy(d.layers[0].name, "fx", sizeof(d.layers[0].name));
    d.layers[0].visible = 1;
    d.layers[0].opacity = 1.0f;
    d.num_layers = 1;
    drawing_doc_reserve_strokes_(&d, 1);
    drawing_doc_reserve_points_(&d, 2);
    d.strokes[0].layer_id = 1;
    d.strokes[0].size_wu = 4.0f;
    d.strokes[0].hardness = 1.0f;
    d.strokes[0].opacity = 1.0f;
    d.strokes[0].rgba[0] = 255;
    d.strokes[0].rgba[3] = 255;
    d.strokes[0].first_point = 0;
    d.strokes[0].num_points = 2;
    d.num_strokes = 1;
    d.points[0].bsp_face = 1;
    d.points[0].coverage = 1.0f;
    d.points[1].bsp_face = 1;
    d.points[1].u = 4.0f;
    d.points[1].coverage = 1.0f;
    d.num_points = 2;
    d.opacity = 1.0f;
    d.next_layer_id = 2;
    d.next_effect_id = 1;
    d.next_region_id = 1;
    d.revision = 1;

    bytes = drawing_serialize_(&d, out_id, &ed, &len);
    drawing_doc_free_(&d);
    if (!bytes || len <= Q2DR_HEADER_BYTES)
        return false;
    Q2PROX_CfgSha256Raw(bytes + Q2DR_HEADER_BYTES, len - Q2DR_HEADER_BYTES,
                        bytes + 64);
    drawing_doc_path_(out_id, rel, sizeof(rel));
    bool ok = FS_WriteFile(rel, bytes, len) == Q_ERR_SUCCESS;
    free(bytes);
    return ok;
}

static bool fxds_local_exists_(const q2dr_identity_t *id)
{
    char rel[MAX_QPATH];
    drawing_doc_path_(id, rel, sizeof(rel));
    return FS_FileExistsEx(rel, FS_TYPE_REAL | FS_PATH_GAME);
}

static void fxds_remove_local_(const q2dr_identity_t *id)
{
    char rel[MAX_QPATH];
    drawing_doc_path_(id, rel, sizeof(rel));
    FS_RemoveFileEx(rel, FS_TYPE_REAL | FS_PATH_GAME);
}

/* `avfx_surface_drawing_fixture drdataset` — the Drawing dataset manifest:
 * one-shot migration, manifest-gated adoption, the resurrection trap and a
 * strict descriptor round trip. */
static void drawing_cmd_fixture_drdataset_(void)
{
    q2dr_identity_t ida, idb;
    q2dr_identity_t saved_id = s_dr.id;
    static q2drds_t saved_ds;
    saved_ds = s_drds;
    bool old_guard = s_drds_fx_guard;
    s_drds_fx_guard = true;
    /* Scratch: EndPresetLoad materializes/persists the current map's working
     * copy — under a fixture identity that wrote a fixture file onto the
     * player's path (dsmapa leak, 2026-08-14).  The guard refuses saves and
     * the document is restored below. */
    size_t fxsnap_len = 0;
    unsigned char *fxsnap = drawing_snapshot_(&fxsnap_len);
    drawing_scratch_enter_();

    s_fx_pass = s_fx_fail = 0;
    fx_(fxds_make_local_("dsmapa", 0x31313131u, &ida)
        && fxds_make_local_("dsmapb", 0x32323232u, &idb),
        "drdataset-creates-two-legacy-files");

    memset(&s_drds, 0, sizeof(s_drds));
    s_drds.loaded = true;
    s_drds.owner = Q2DRDS_OWNER_NONE;
    s_drds.epoch = 1;
    s_dr.id = ida;
    drds_migrate_active_mod_();
    fx_(drds_mod_migrated_("fixture"), "drdataset-migration-marks-the-mod");
    {
        q2drds_entry_t *ea = drds_find_("fixture", "dsmapa", 0x31313131u);
        q2drds_entry_t *eb = drds_find_("fixture", "dsmapb", 0x32323232u);
        fx_(ea && ea->has_local && ea->layers == 1 && ea->strokes == 1
            && ea->points == 2,
            "drdataset-migration-indexes-a-file-with-exact-counts");
        fx_(eb && eb->has_local, "drdataset-migration-indexes-every-file");
    }
    {
        int n = s_drds.num_entries;
        drds_migrate_active_mod_();
        fx_(s_drds.num_entries == n, "drdataset-migration-runs-once-per-mod");
    }
    fx_(drds_adoption_() == 0, "drdataset-manifest-entry-adopts-the-file");

    /* THE resurrection trap. */
    s_drds.num_entries = 0;
    s_drds.epoch++;
    fx_(fxds_local_exists_(&ida) && drds_adoption_() == 1,
        "drdataset-stale-local-file-does-not-resurrect");

    /* Descriptor round trip + strict truncation reject. */
    {
        char buf[8192];
        static q2drds_t parsed;
        s_drds.owner = Q2DRDS_OWNER_USER_GLOBAL;
        s_drds.slot = 2;
        size_t n = drds_render_(buf, sizeof(buf));
        fx_(n > 0 && n < sizeof(buf), "drdataset-descriptor-renders-bounded");
        fx_(drds_parse_(buf, n, &parsed)
            && parsed.owner == s_drds.owner && parsed.slot == s_drds.slot
            && parsed.epoch == s_drds.epoch
            && parsed.num_entries == s_drds.num_entries
            && parsed.num_migrated == s_drds.num_migrated,
            "drdataset-descriptor-round-trips");
        buf[n - 5] = 0;
        fx_(!drds_parse_(buf, n - 5, &parsed),
            "drdataset-descriptor-rejects-corruption");
    }

    /* The preset bridge refuses a mismatched manifest BEFORE anything moves.
     * The REAL identity is restored first: the bridge's end-of-load
     * materialization must never run under a fixture identity. */
    s_dr.id = saved_id;
    {
        uint32_t epoch0 = s_drds.epoch;
        CL_AvfxSurfaceDrawing_BeginPresetLoad((int)Q2DRDS_OWNER_USER_GLOBAL, 1,
                                              NULL);
        CL_AvfxSurfaceDrawing_NoteDatasetManifest(
            "// q2dr-set 1 7 00000000000000000000000000000000"
            "00000000000000000000000000000000");
        fx_(!CL_AvfxSurfaceDrawing_ValidatePresetLoad(),
            "drdataset-mismatched-manifest-fails-validation");
        fx_(!CL_AvfxSurfaceDrawing_EndPresetLoad()
            && s_drds.epoch == epoch0,
            "drdataset-refused-manifest-keeps-the-dataset");
        /* An empty VALID manifest replaces with the empty dataset. */
        unsigned char sha[32];
        char line[128], hex[65];
        Q2PROX_CfgSha256Raw("", 0, sha);
        drds_hex_(sha, 32, hex);
        Q_snprintf(line, sizeof(line), "// q2dr-set 1 0 %s", hex);
        CL_AvfxSurfaceDrawing_BeginPresetLoad((int)Q2DRDS_OWNER_USER_GLOBAL, 1,
                                              NULL);
        CL_AvfxSurfaceDrawing_NoteDatasetManifest(line);
        fx_(CL_AvfxSurfaceDrawing_ValidatePresetLoad()
            && CL_AvfxSurfaceDrawing_EndPresetLoad()
            && s_drds.epoch == epoch0 + 1 && s_drds.num_entries == 0,
            "drdataset-empty-manifest-replaces-with-empty");
    }

    fxds_remove_local_(&ida);
    fxds_remove_local_(&idb);
    s_dr.id = saved_id;
    s_drds = saved_ds;
    s_drds_fx_guard = old_guard;
    if (fxsnap) {
        drawing_restore_(fxsnap, fxsnap_len);
        free(fxsnap);
        s_dr.doc.dirty = false;
    }
    s_dr.autosave_at_ms = 0;
    drawing_undo_clear_();
    drawing_scratch_leave_();
    Com_Printf("RESULT: %d asserted, %d failed\n",
               s_fx_pass + s_fx_fail, s_fx_fail);
}

/* `avfx_surface_drawing_fixture drclearmaps` — the all-map Drawing clear:
 * exact counts, injected-failure atomicity, the bounded rollback, and the
 * material library surviving byte-identically. */
static void drawing_cmd_fixture_drclearmaps_(void)
{
    q2dr_identity_t m1, m2, m3;
    q2dr_identity_t saved_id = s_dr.id;
    static q2drds_t saved_ds;
    saved_ds = s_drds;
    bool old_guard = s_drds_fx_guard;
    bool old_write = s_fxm_write;
    const char *why = NULL;
    s_drds_fx_guard = true;
    s_fxm_write = true;
    size_t fxsnap_len = 0;
    unsigned char *fxsnap = drawing_snapshot_(&fxsnap_len);
    drawing_scratch_enter_();

    s_fx_pass = s_fx_fail = 0;
    fx_(fxds_make_local_("clma", 0x41414141u, &m1)
        && fxds_make_local_("clmb", 0x42424242u, &m2)
        && fxds_make_local_("clmc", 0x43434343u, &m3),
        "drclear-creates-three-maps");
    memset(&s_drds, 0, sizeof(s_drds));
    s_drds.loaded = true;
    s_drds.owner = Q2DRDS_OWNER_NONE;
    s_drds.epoch = 1;
    s_dr.id = m1;
    /* The manifest is built EXPLICITLY: a directory scan would sweep the
     * player's real working copies into a fixture dataset and the clear
     * would then move REAL files.  Only files this fixture created may ever
     * appear in its manifest.  The migrated flag is set so the
     * survives-a-migration assert exercises the real once-per-mod latch. */
    {
        const q2dr_identity_t *ids[3] = { &m1, &m2, &m3 };
        for (int i = 0; i < 3; i++) {
            q2drds_entry_t *e = &s_drds.entries[s_drds.num_entries++];
            memset(e, 0, sizeof(*e));
            Q_strlcpy(e->mod, ids[i]->mod, sizeof(e->mod));
            Q_strlcpy(e->map, ids[i]->map, sizeof(e->map));
            e->checksum = ids[i]->checksum;
            e->has_local = true;
            e->layers = 1;
            e->strokes = 1;
            e->points = 2;
        }
        Q_strlcpy(s_drds.migrated[0], "fixture", sizeof(s_drds.migrated[0]));
        s_drds.num_migrated = 1;
    }
    {
        int cmaps;
        uint32_t cl_, cs_, cp_;
        drds_totals_(&cmaps, &cl_, &cs_, &cp_);
        fx_(cmaps == 3 && cl_ == 3 && cs_ == 3 && cp_ == 6,
            "drclear-counts-the-whole-dataset");
    }

    for (int stage = 1; stage <= 4; stage++) {
        s_drclear_fail_stage = stage;
        bool ok = drds_clear_all_maps_(&why);
        s_drclear_fail_stage = 0;
        char what[64];
        Q_snprintf(what, sizeof(what),
                   "drclear-inject-stage-%d-keeps-the-old-dataset", stage);
        fx_(!ok && s_drds.num_entries == 3
            && fxds_local_exists_(&m1) && fxds_local_exists_(&m2)
            && fxds_local_exists_(&m3), what);
    }

    fx_(drds_clear_all_maps_(&why), "drclear-all-maps-succeeds");
    fx_(s_drds.num_entries == 0 && s_drds.epoch == 2,
        "drclear-empties-the-dataset-and-bumps-the-epoch");
    fx_(!fxds_local_exists_(&m1) && !fxds_local_exists_(&m2)
        && !fxds_local_exists_(&m3),
        "drclear-removes-every-working-file");
    fx_(s_drclear_undo_valid && s_drclear_undo_files == 3,
        "drclear-offers-one-bounded-rollback");
    drds_migrate_active_mod_();
    fx_(s_drds.num_entries == 0, "drclear-survives-a-migration-attempt");

    fx_(drds_clear_all_maps_undo_(&why), "drclear-undo-succeeds");
    fx_(s_drds.num_entries == 3 && fxds_local_exists_(&m1)
        && fxds_local_exists_(&m2) && fxds_local_exists_(&m3),
        "drclear-undo-restores-files-and-manifest");
    fx_(!drds_clear_all_maps_undo_(&why), "drclear-undo-is-one-shot");

    s_drclear_fail_stage = 5;
    fx_(drds_clear_all_maps_(&why) && !s_drclear_undo_valid,
        "drclear-finalize-failure-loses-only-the-undo-offer");
    s_drclear_fail_stage = 0;

    fxds_remove_local_(&m1);
    fxds_remove_local_(&m2);
    fxds_remove_local_(&m3);
    drds_clear_purge_snapshot_();
    s_fxm_write = old_write;
    s_drds_fx_guard = old_guard;
    s_dr.id = saved_id;
    if (fxsnap) {
        drawing_restore_(fxsnap, fxsnap_len);
        free(fxsnap);
        s_dr.doc.dirty = false;
    }
    s_dr.autosave_at_ms = 0;
    drawing_undo_clear_();
    drawing_scratch_leave_();
    Com_Printf("RESULT: %d asserted, %d failed\n",
               s_fx_pass + s_fx_fail, s_fx_fail);
}

static void drawing_cmd_fixture_(void)
{
    const q2px_surface_topology_t *topo;
    q2dr_doc_t saved;
    int wall = -1, floorf_i = -1, ceil = -1;

    /* THE BACKGROUND BUILD OWNS THE DOCUMENT WHILE IT RUNS.  Every fixture
     * below swaps documents, frees pages and rasters synchronously, and doing
     * that behind a map-load build reads the document the worker is walking:
     * on the PO's own q2dm3 file it segfaulted reproducibly (2026-08-05).  The
     * protocol is that every path which touches either one barriers first, and
     * a diagnostic is not exempt from it. */
    drawing_raster_barrier_();

    if (Cmd_Argc() > 1 && !Q_stricmp(Cmd_Argv(1), "matlist")) {
        /* READ ONLY diagnostic: what the «Материал...» dialog would show,
         * and WHY each library file is or is not in it. */
        int count = 0;
        void **files = FS_ListFiles(Q2DRMAT_DIR, Q2DRMAT_EXT,
                                    FS_TYPE_REAL | FS_PATH_BASE
                                    | FS_SEARCH_SAVEPATH, &count);
        Com_Printf("matlist: FS_ListFiles count=%d\n", count);
        for (int i = 0; i < count; i++) {
            const char *rel = (const char *)files[i];
            q2drmat_t m;
            const char *why = NULL;
            if (drawing_mat_load_rel_(rel, &m, &why)) {
                Com_Printf("  OK   %s -> \"%s\"\n", rel, m.name);
                drawing_mat_free_(&m);
            } else {
                Com_Printf("  SKIP %s (%s)\n", rel, why ? why : "?");
            }
        }
        if (files)
            FS_FreeList(files);
        drawing_mat_list_build_();
        Com_Printf("matlist: dialog would show %d entries\n", s_mat_count);
        Com_Printf("RESULT: %d asserted, %d failed\n", 1, 0);
        return;
    }
    if (Cmd_Argc() > 1 && !Q_stricmp(Cmd_Argv(1), "materials")) {
        drawing_cmd_fixture_materials_();
        return;
    }
    if (Cmd_Argc() > 1 && !Q_stricmp(Cmd_Argv(1), "drdataset")) {
        drawing_cmd_fixture_drdataset_();
        return;
    }
    if (Cmd_Argc() > 1 && !Q_stricmp(Cmd_Argv(1), "drclearmaps")) {
        drawing_cmd_fixture_drclearmaps_();
        return;
    }
    if (Cmd_Argc() > 1 && !Q_stricmp(Cmd_Argv(1), "paint")) {
        s_fx_paint_up = (Cmd_Argc() > 2 && !Q_stricmp(Cmd_Argv(2), "up"));
        drawing_cmd_fixture_paint_();
        return;
    }
    if (Cmd_Argc() > 1 && !Q_stricmp(Cmd_Argv(1), "baseline")) {
        drawing_cmd_fixture_baseline_();
        return;
    }
    if (Cmd_Argc() > 1 && !Q_stricmp(Cmd_Argv(1), "drag")) {
        drawing_cmd_fixture_drag_();
        return;
    }
    if (Cmd_Argc() > 1 && !Q_stricmp(Cmd_Argv(1), "opacity")) {
        /* Same face, same brush, three opacities, with an undo between: the
         * ONLY honest way to say whether the slider reaches the pixels. */
        static const float ops[3] = { 1.0f, 0.5f, 0.2f };
        uint8_t keep_tool = s_dr.tool;
        float   keep_op   = s_dr.opacity;
        /* On an EMPTY scratch document.  Measuring on the live one meant the
         * mean was dominated by the player's existing artwork and every
         * opacity read the same; the player's document is put back untouched. */
        q2dr_doc_t keep_doc = s_dr.doc;
        int keep_sel = s_dr.selected_layer;
        bool keep_dirty = s_dr.doc.dirty;
        unsigned keep_autosave = s_dr.autosave_at_ms;
        Com_Printf("--- AVFX drawing opacity sweep ---\n");
        drawing_scratch_enter_();
        for (int t = 0; t < 2; t++) {
            for (int i = 0; i < 3; i++) {
                memset(&s_dr.doc, 0, sizeof(s_dr.doc));
                s_dr.doc.opacity = 1.0f;
                s_dr.doc.next_layer_id = 1;
                s_dr.selected_layer = drawing_layer_new_("sweep");
                s_dr.tool = t ? Q2DR_TOOL_BRUSH : Q2DR_TOOL_FILL;
                s_dr.opacity = ops[i];
                drawing_cmd_fixture_paint_();
                drawing_doc_free_(&s_dr.doc);
            }
        }
        memset(&s_dr.doc, 0, sizeof(s_dr.doc));
        s_dr.doc = keep_doc;
        drawing_scratch_leave_();
        s_dr.selected_layer = keep_sel;
        s_dr.tool = keep_tool;
        s_dr.opacity = keep_op;
        /* A measurement may not make the player's document dirty, or the
         * autosave writes the scratch state over their file. */
        s_dr.doc.dirty = keep_dirty;
        s_dr.autosave_at_ms = keep_autosave;
        drawing_undo_clear_();
        drawing_pages_free_();
        drawing_rasterize_();
        return;
    }
    if (Cmd_Argc() > 1 && !Q_stricmp(Cmd_Argv(1), "pour")) {
        /* `fixture pour [opacity]` — pour straight ahead and LEAVE it, so a
         * screenshot can answer "does one click cover the whole face" and
         * "does the opacity slider actually make it transparent". */
        float op = (Cmd_Argc() > 2) ? (float)atof(Cmd_Argv(2)) : 1.0f;
        s_dr.tool = Q2DR_TOOL_FILL;
        s_dr.opacity = Q_clipf(op, 0.05f, 1.0f);
        drawing_cmd_fixture_paint_();
        return;
    }

    if (Cmd_Argc() > 1 && !Q_stricmp(Cmd_Argv(1), "ui")) {
        /* `fixture ui <control>` — press a control THROUGH THE REAL CLICK
         * PATH: find the rectangle the panel registered for it, move the
         * cursor there with the public mouse entry point and send a real
         * MOUSE1 down/up.  Flipping the flag from the console proves nothing
         * about what a click does, and that is exactly the difference between
         * my reproduction and the PO's (2026-08-05). */
        static const struct { const char *name; int act; } ui[] = {
            { "blink",   DR_ACT_FX_BLINK },
            { "fill_inner", DR_ACT_FILL_INNER },
            { "deform",  DR_ACT_FX_DEFORM },
            { "preview", DR_ACT_FX_PREVIEW },
            { "style",   DR_ACT_STYLE },
            { "close",   DR_ACT_CLOSE },
        };
        const char *what = (Cmd_Argc() > 2) ? Cmd_Argv(2) : "preview";
        int want = -1, found = -1;

        for (size_t i = 0; i < q_countof(ui); i++)
            if (!Q_stricmp(what, ui[i].name))
                want = ui[i].act;
        /* `ui pick N` presses option N of whatever list is open, which is how
         * a dropdown is really used. */
        if (!Q_stricmp(what, "pick"))
            want = DR_ACT_DD_PICK_BASE + (Cmd_Argc() > 3 ? atoi(Cmd_Argv(3)) : 0);
        if (want < 0) {
            Com_Printf("ui: unknown control '%s'\n", what);
            return;
        }
        for (int i = 0; i < s_hits; i++)
            if (s_hit[i].act == want)
                found = i;
        if (found < 0) {
            Com_Printf("ui: '%s' is not on screen (%d hit rect(s))\n",
                       what, s_hits);
            return;
        }
        int cx = s_hit[found].x + s_hit[found].w / 2;
        int cy = s_hit[found].y + s_hit[found].h / 2;
        Com_Printf("ui: clicking '%s' at %d,%d (box %d,%d %dx%d)\n", what, cx, cy,
                   s_box_x, s_box_y, s_box_w, s_box_h);
        CL_AvfxSurfaceDrawing_MouseEvent(cx, cy);
        CL_AvfxSurfaceDrawing_KeyEvent(K_MOUSE1, true);
        CL_AvfxSurfaceDrawing_KeyEvent(K_MOUSE1, false);
        Com_Printf("ui: after click preview %s, blink %d, deform %d, "
                   "straight %d\n",
                   s_dr.fx_preview ? "on" : "off",
                   s_dr.fx_blink_on, s_dr.fx_deform_on, s_dr.style);
        return;
    }
    if (Cmd_Argc() > 1 && !Q_stricmp(Cmd_Argv(1), "preview")) {
        /* Flip the editor's animation preview from the console, so the exact
         * sequence the PO reported can be reproduced without a mouse. */
        s_dr.fx_preview = (Cmd_Argc() > 2) ? (atoi(Cmd_Argv(2)) != 0)
                                           : !s_dr.fx_preview;
        Com_Printf("preview: %s (editor %s, bundle %s, %d animated tile(s))\n",
                   s_dr.fx_preview ? "on" : "off",
                   s_dr.editor_open ? "open" : "closed",
                   s_pg_bundle_baked ? "built" : "not built", s_pg_num_aux);
        return;
    }
    if (Cmd_Argc() > 1 && !Q_stricmp(Cmd_Argv(1), "contour")) {
        /* `fixture contour [radius]` — draw a big ring on the surface in front
         * of the player and fill it, then LEAVE it, so a screenshot can answer
         * the only question that matters: does the fill cover the whole inside
         * of the shape, across every face seam it crosses.  Memory only. */
        float radius = (Cmd_Argc() > 2) ? (float)atof(Cmd_Argv(2)) : 96.0f;
        vec3_t start, end, fwd, o, T, B, rel;
        q2px_topo_rayhit_t hit;
        const q2px_surface_topology_t *topo;
        trace_t tr;
        float cu, cv;

        if (cls.state != ca_active || !cl.bsp) {
            Com_Printf("contour: no active map\n");
            return;
        }
        topo = Q2PX_SurfaceTopology_Ensure(cl.bsp, "surface drawing fixture");
        AngleVectors(cl.refdef.viewangles, fwd, NULL, NULL);
        VectorCopy(cl.refdef.vieworg, start);
        VectorMA(start, Q2DR_PICK_RANGE_WU, fwd, end);
        CL_Trace(&tr, start, end, vec3_origin, vec3_origin, MASK_SOLID);
        if (!topo || tr.fraction >= 1.0f
            || !Q2PX_SurfaceTopology_ResolveRayHit(topo, start, fwd,
                                                   Q2DR_PICK_RANGE_WU,
                                                   tr.plane.normal,
                                                   tr.fraction * Q2DR_PICK_RANGE_WU,
                                                   &hit)) {
            Com_Printf("contour: nothing under the crosshair\n");
            return;
        }
        if (!s_dr.doc_loaded) {
            if (!drawing_resolve_identity_(&s_dr.id)) {
                Com_Printf("contour: map not identified\n");
                return;
            }
            s_dr.load_attempted = true;
            drawing_load_();
        }
        if (drawing_active_layer_() < 0)
            s_dr.selected_layer = drawing_layer_new_("contour");

        s_dr.tool = Q2DR_TOOL_BRUSH;
        s_dr.size_wu = 4.0f;
        s_dr.hardness = 1.0f;
        s_dr.opacity = 1.0f;
        s_dr.fx_blink_on = s_dr.fx_deform_on = false;
        s_dr.fx_active_group = 0;

        Q2PX_SurfaceTopology_FaceBasis(topo, hit.topo_face, o, T, B);
        VectorSubtract(hit.point, o, rel);
        cu = DotProduct(rel, T);
        cv = DotProduct(rel, B);

        if (drawing_stroke_begin_()) {
            for (int k = 0; k <= 96; k++) {
                float a = (float)k / 96.0f * 2.0f * (float)M_PI;
                q2px_topo_rayhit_t h = hit;
                VectorCopy(o, h.point);
                VectorMA(h.point, cu + radius * cosf(a), T, h.point);
                VectorMA(h.point, cv + radius * sinf(a), B, h.point);
                /* Each anchor keeps the face it is really on, so the ring is
                 * split across seams exactly as a hand-drawn one would be. */
                /* Re-resolve each anchor onto the face it is really on, so
                 * the ring is split across seams exactly as a hand-drawn one
                 * would be. */
                q2px_topo_rayhit_t probe;
                vec3_t above, down;
                VectorMA(h.point, 8.0f, hit.normal, above);
                VectorScale(hit.normal, -1.0f, down);
                if (Q2PX_SurfaceTopology_ResolveRayHit(topo, above, down, 16.0f,
                                                       hit.normal, 8.0f, &probe))
                    h = probe;
                drawing_stroke_point_(&h);
            }
            drawing_stroke_commit_();
        }

        s_dr.tool = Q2DR_TOOL_CONTOUR_FILL;
        s_dr.rgba[0] = 245; s_dr.rgba[1] = 140; s_dr.rgba[2] = 50;
        {
            q2dr_contour_t c;
            unsigned t0 = (unsigned)Sys_Microseconds();
            bool ok = drawing_contour_solve_(topo, &hit,
                          s_dr.doc.layers[drawing_active_layer_()].id,
                          s_dr.fx_gap_tol_wu, &c);
            unsigned us = (unsigned)(Sys_Microseconds() - t0);
            if (ok)
                ok = drawing_contour_commit_(&hit, &c);
            Com_Printf("contour: radius %.0f -> %s (%u us, %d loops, %d cells)\n",
                       radius, ok ? "FILLED" : (c.error_en ? c.error_en : "refused"),
                       us, c.num_loops, c.cells);
            drawing_contour_free_(&c);
        }
        drawing_rasterize_();
        /* MEMORY ONLY: never the player's file. */
        s_dr.doc.dirty = false;
        s_dr.autosave_at_ms = 0;
        return;
    }
    if (Cmd_Argc() > 1 && !Q_stricmp(Cmd_Argv(1), "seams")) {
        /* READ ONLY.  Diagnoses the document that is ALREADY loaded - the
         * player's own - and never touches it: a picture tears exactly where
         * one continuous surface presents its ink with two different clocks,
         * so count that directly instead of guessing from a screenshot.
         *
         * A coplanar group is ONE surface for the deformation: the warp is
         * evaluated in canonical in-plane units, which are identical for every
         * face of the group.  Two faces of that surface holding different
         * effect groups - or one animated and one static - slide against each
         * other and open a slit along their shared edge. */
        int painted, animated, surfaces, n_mixed, n_split;
        if (!drawing_seam_scan_(&painted, &animated, &surfaces,
                                &n_mixed, &n_split)) {
            Com_Printf("seams: no topology or no pages\n");
            return;
        }
        Com_Printf("seams: %d painted face(s), %d animated, on %d coplanar "
                   "surface(s); %d surface(s) mix animated and static ink, "
                   "%d surface(s) carry two effect groups\n",
                   painted, animated, surfaces, n_mixed, n_split);
        return;
    }
    if (Cmd_Argc() > 1 && !Q_stricmp(Cmd_Argv(1), "lifecycle")) {
        /* `fixture lifecycle [N]` - N complete open/edit/raster/undo/close
         * cycles on a SCRATCH document, with the page state torn down and
         * rebuilt every time.  A leak or a stale pointer in that path shows up
         * as a growing page count, a lost raster or a crash; nothing else in
         * the suite runs it more than a handful of times. */
        int cycles = (Cmd_Argc() > 2) ? atoi(Cmd_Argv(2)) : 100;
        const q2px_surface_topology_t *tp =
            Q2PX_SurfaceTopology_Ensure(cl.bsp, "lifecycle");
        int face = -1;
        if (cycles < 1) cycles = 1;
        if (cycles > 1000) cycles = 1000;
        if (!tp || cls.state != ca_active) {
            Com_Printf("lifecycle: no map\n");
            return;
        }
        for (int i = 0; i < tp->num_faces && face < 0; i++)
            if (fx_face_probe_(tp, i))
                face = i;
        if (face < 0) {
            Com_Printf("lifecycle: no probeable face\n");
            return;
        }

        drawing_raster_barrier_();
        drawing_contour_barrier_();

        q2dr_doc_t keep = s_dr.doc;
        int keep_sel = s_dr.selected_layer;
        bool keep_dirty = s_dr.doc.dirty;
        unsigned keep_auto = s_dr.autosave_at_ms;
        bool keep_open = s_dr.editor_open;
        /* The four effect combinations produce four LEGITIMATELY different
         * rasters, so stability is compared within a combination - not across
         * them, which would call the test's own variation a drift. */
        int first_pages[4] = { -1, -1, -1, -1 }, bad = 0, drift = 0;
        uint32_t first_hash[4] = { 0, 0, 0, 0 };
        int last_pages = -1;
        unsigned worst_us = 0;

        int drag_fails = 0, drag_skips = 0;
        bool lc_keep_open = s_dr.editor_open;
        bool lc_keep_prev = s_dr.fx_preview;
        s_dr.editor_open = true;      /* the panel exists only when open */
        s_dr.fx_preview = true;       /* so the effect combinations still bake
                                       * their bundles under the open editor */
        for (int c = 0; c < cycles; c++) {
            unsigned t0 = (unsigned)Sys_Microseconds();
            /* the once-non-reproducible panel-drag latch, once per cycle:
             * grab the title bar, release, and the latch must be gone */
            drawing_do_action_(DR_ACT_DRAG);
            CL_AvfxSurfaceDrawing_KeyEvent(K_MOUSE1, false);
            if (s_drag_active) {
                /* While the console/menu/chat owns input the editor correctly
                 * refuses the release - that is the input-priority contract,
                 * not the latch defect this counter hunts.  It happens in a
                 * fixture run only when something outside steals focus
                 * (measured 2026-08-06: an operator touching the window mid
                 * run turned 30 healthy cycles into "30 stuck"). */
                if (cls.key_dest & (KEY_CONSOLE | KEY_MENU | KEY_MESSAGE))
                    drag_skips++;
                else
                    drag_fails++;
                s_drag_active = false;
            }
            drawing_scratch_enter_();
            memset(&s_dr.doc, 0, sizeof(s_dr.doc));
            s_dr.doc.opacity = 1.0f;
            s_dr.doc.next_layer_id = 1;
            s_dr.doc.next_effect_id = 1;
            s_dr.doc.next_region_id = 1;
            s_dr.selected_layer = drawing_layer_new_("lifecycle");
            s_dr.tool = Q2DR_TOOL_BRUSH;
            s_dr.fx_blink_on = ((c & 1) != 0);
            s_dr.fx_deform_on = ((c & 2) != 0);
            s_dr.fx_active_group = 0;
            drawing_fx_flags_changed_();
            fx_commit_stroke_(tp, face);
            drawing_pages_free_();
            if (!drawing_rasterize_())
                bad++;
            int pages = s_pg_layers;
            uint32_t hash = drawing_raster_hash_();
            int cls = c & 3;
            if (first_pages[cls] < 0) {
                first_pages[cls] = pages;
                first_hash[cls] = hash;
            } else if (first_pages[cls] != pages || first_hash[cls] != hash) {
                drift++;
            }
            last_pages = pages;
            /* undo the stroke, rebuild, then drop the whole document */
            drawing_undo_clear_();
            drawing_doc_free_(&s_dr.doc);
            drawing_pages_free_();
            drawing_scratch_leave_();
            unsigned us = (unsigned)(Sys_Microseconds() - t0);
            if (us > worst_us) worst_us = us;
        }

        s_dr.doc = keep;
        s_dr.selected_layer = keep_sel;
        s_dr.doc.dirty = keep_dirty;
        s_dr.autosave_at_ms = keep_auto;
        s_dr.editor_open = lc_keep_open;
        s_dr.fx_preview = lc_keep_prev;
        (void)keep_open;
        drawing_undo_clear_();
        drawing_pages_free_();
        drawing_rasterize_();

        Com_Printf("lifecycle: panel-drag latch exercised %d time(s), "
                   "%d stuck%s\n", cycles, drag_fails,
                   drag_skips ? " (some releases owned by console/menu focus)" : "");
        Com_Printf("lifecycle: %d cycle(s), %d failed raster(s), %d drift(s); "
                   "pages per effect combination %d/%d/%d/%d (last %d); "
                   "raster %08x/%08x/%08x/%08x; worst cycle %.1f ms - %s\n",
                   cycles, bad, drift, first_pages[0], first_pages[1],
                   first_pages[2], first_pages[3], last_pages,
                   first_hash[0], first_hash[1], first_hash[2], first_hash[3],
                   worst_us / 1000.0f,
                   (bad == 0 && drift == 0) ? "STABLE" : "UNSTABLE");
        return;
    }
    if (Cmd_Argc() > 1 && !Q_stricmp(Cmd_Argv(1), "join")) {
        /* BLOCKER-3 BEHAVIOURAL PROOF: a worker paused BEYOND the barrier
         * timeout must be cancelled and JOINED - the barrier may not disown
         * it and let the caller destroy the topology it reads.  ~9 s. */
        int delay = (Cmd_Argc() > 2) ? atoi(Cmd_Argv(2))
                                     : (int)Q2DR_RASTER_BARRIER_MS + 1500;
        if (cls.state != ca_active || !s_dr.doc_loaded) {
            Com_Printf("join: no active document\n");
            return;
        }
        drawing_raster_barrier_();
        bool keep_open = s_dr.editor_open;
        unsigned keep_cost = s_pg_last_full_us;
        s_dr.editor_open = true;
        s_pg_last_full_us = Q2DR_BG_REBUILD_US * 2;
        s_bd_test_delay_ms = delay;
        bool started = drawing_raster_background_();
        s_bd_test_delay_ms = 0;
        s_dr.editor_open = keep_open;
        s_pg_last_full_us = keep_cost;
        if (!started) {
            Com_Printf("join: the delayed build did not start\n");
            return;
        }
        unsigned t0 = Sys_Milliseconds();
        drawing_raster_barrier_();
        unsigned waited = Sys_Milliseconds() - t0;
        Com_Printf("join: barrier waited %u ms for a worker paused %d ms; "
                   "job %s; %s\n",
                   waited, delay,
                   s_raster_job ? "STILL PRESENT (FAIL)" : "retired",
                   (waited >= (unsigned)Q2DR_RASTER_BARRIER_MS
                    && !s_raster_job)
                       ? "JOINED, never disowned"
                       : "FAIL");
        drawing_rasterize_();
        return;
    }
    if (Cmd_Argc() > 1 && !Q_stricmp(Cmd_Argv(1), "perf")) {
        int frames = (Cmd_Argc() > 2) ? atoi(Cmd_Argv(2)) : 300;
        if (frames < 30) frames = 30;
        if (frames > 4000) frames = 4000;
        Q_strlcpy(s_perf_label,
                  (Cmd_Argc() > 3) ? Cmd_Argv(3) : "unnamed",
                  sizeof(s_perf_label));
        if (s_perf_frame_us) dr_pg_free_(s_perf_frame_us);
        if (s_perf_draw_us) dr_pg_free_(s_perf_draw_us);
        s_perf_frame_us = dr_pg_calloc_(sizeof(unsigned) * (size_t)frames);
        s_perf_draw_us = dr_pg_calloc_(sizeof(unsigned) * (size_t)frames);
        s_perf_n = 0;
        s_perf_prev_us = 0;
        s_perf_want = (s_perf_frame_us && s_perf_draw_us) ? frames : 0;
        Com_Printf("drawperf[%s]: sampling %d frame(s)...\n",
                   s_perf_label, frames);
        return;
    }
    if (Cmd_Argc() > 1 && !Q_stricmp(Cmd_Argv(1), "capacity")) {
        /* THE CONSTRUCTED CAPACITY MATRIX.  Exact accounting first, then each
         * boundary is DRIVEN to its refusal on a scratch document and the
         * refusal must be truthful - no silent seam, no partial drawing. */
        const q2px_surface_topology_t *tp =
            Q2PX_SurfaceTopology_Ensure(cl.bsp, "capacity");
        if (!tp || cls.state != ca_active) {
            Com_Printf("capacity: no map\n");
            return;
        }
        drawing_raster_barrier_();
        drawing_contour_barrier_();
        Com_Printf("capacity: page %dx%d texels, %d B; CPU cap %d page(s) = "
                   "%d MiB exactly; GPU array cap %d layer(s); effective "
                   "budget min(both) = %d\n",
                   Q2DR_PAGE_DIM, Q2DR_PAGE_DIM, (int)Q2DR_PAGE_BYTES,
                   (int)Q2DR_MAX_PAGES,
                   (int)((size_t)Q2DR_MAX_PAGES * Q2DR_PAGE_BYTES
                         / (1024 * 1024)),
                   R_AvfxSurfaceDrawing_MaxResidentLayers(),
                   min((int)Q2DR_MAX_PAGES,
                       R_AvfxSurfaceDrawing_MaxResidentLayers()));
        Com_Printf("capacity: packed-grid bounds %d tiles/axis (u,v pack in "
                   "one float), %d effect record(s), %d region(s), %d loop "
                   "point(s)/doc\n",
                   (int)Q2DR_MAX_TILES, (int)Q2DR_MAX_EFFECTS,
                   (int)Q2DR_MAX_REGIONS, (int)Q2DR_MAX_REGION_POINTS);

        /* the shell we drive the boundaries on */
        int wall = -1;
        for (int i = 0; i < tp->num_faces && wall < 0; i++) {
            float nz = tp->faces[i].normal[2];
            if (nz > -0.35f && nz < 0.35f && fx_face_probe_(tp, i))
                wall = i;
        }
        if (wall < 0) {
            Com_Printf("capacity: no probeable wall\n");
            return;
        }

        q2dr_doc_t keep = s_dr.doc;
        int keep_sel = s_dr.selected_layer;
        bool keep_dirty = s_dr.doc.dirty;
        unsigned keep_auto = s_dr.autosave_at_ms;
        bool ok1 = false, ok2 = false, ok3 = false;
        drawing_scratch_enter_();

        /* one helper stroke per boundary, with FORGED face-local anchors:
         * the allocator sees exactly the (bsp_face, u, v) triples, so the
         * boundaries can be driven precisely without painting a level. */
        memset(&s_dr.doc, 0, sizeof(s_dr.doc));
        s_dr.doc.opacity = 1.0f;
        s_dr.doc.next_layer_id = 1;
        s_dr.doc.next_effect_id = 1;
        s_dr.doc.next_region_id = 1;
        s_dr.selected_layer = drawing_layer_new_("capacity");
        s_dr.tool = Q2DR_TOOL_BRUSH;
        s_dr.size_wu = 2.0f;
        s_dr.fx_blink_on = s_dr.fx_deform_on = false;
        s_dr.fx_active_group = 0;
        drawing_fx_flags_changed_();
        int budget = min((int)Q2DR_MAX_PAGES,
                         R_AvfxSurfaceDrawing_MaxResidentLayers());

        /* --- boundary 1: ONE face whose painted span exceeds budget/4 ----- */
        {
            if (drawing_stroke_begin_()) {
                q2px_topo_rayhit_t h;
                memset(&h, 0, sizeof(h));
                h.topo_face = wall;
                h.bsp_face = tp->faces[wall].bsp_face_index;
                VectorCopy(tp->faces[wall].normal, h.normal);
                VectorCopy(tp->faces[wall].center, h.point);
                drawing_stroke_point_(&h);
                drawing_stroke_commit_();
                if (drawing_doc_reserve_points_(&s_dr.doc,
                                                s_dr.doc.num_points + 1)) {
                    q2dr_point_t p2 = s_dr.doc.points[s_dr.doc.num_points - 1];
                    p2.v += 40000.0f;          /* 625 page rows on one face */
                    s_dr.doc.points[s_dr.doc.num_points++] = p2;
                    s_dr.doc.strokes[s_dr.doc.num_strokes - 1].num_points++;
                }
                s_dr.doc.revision++;
                drawing_pages_free_();
                drawing_rasterize_();
                ok1 = s_pg_reason
                   && strstr(s_pg_reason, "too large for the page budget");
                Com_Printf("capacity: oversized FACE claim (625 rows) -> %s "
                           "(\"%s\")\n",
                           ok1 ? "refused truthfully, face skipped" : "FAIL",
                           s_pg_reason ? s_pg_reason : "no reason");
            }
        }

        /* --- boundary 2: MANY faces, past the whole budget ---------------- */
        {
            memset(&s_dr.doc, 0, sizeof(s_dr.doc));
            s_dr.doc.opacity = 1.0f;
            s_dr.doc.next_layer_id = 1;
            s_dr.doc.next_effect_id = 1;
            s_dr.doc.next_region_id = 1;
            s_dr.selected_layer = drawing_layer_new_("capacity2");
            if (drawing_stroke_begin_()) {
                q2px_topo_rayhit_t h;
                memset(&h, 0, sizeof(h));
                h.topo_face = wall;
                h.bsp_face = tp->faces[wall].bsp_face_index;
                VectorCopy(tp->faces[wall].normal, h.normal);
                VectorCopy(tp->faces[wall].center, h.point);
                drawing_stroke_point_(&h);
                drawing_stroke_commit_();
                q2dr_stroke_t *st =
                    &s_dr.doc.strokes[s_dr.doc.num_strokes - 1];
                st->size_wu = 130.0f;           /* a 5x5-page claim per face */
                int claimed = 25;
                for (int f2 = 0; f2 < tp->num_faces
                     && claimed < budget + budget / 2; f2++) {
                    int bf = tp->faces[f2].bsp_face_index;
                    if (bf < 0 || f2 == wall)
                        continue;
                    if (!drawing_doc_reserve_points_(&s_dr.doc,
                                                     s_dr.doc.num_points + 1))
                        break;
                    q2dr_point_t p2;
                    memset(&p2, 0, sizeof(p2));
                    p2.bsp_face = bf;
                    p2.coverage = 1.0f;
                    s_dr.doc.points[s_dr.doc.num_points++] = p2;
                    st->num_points++;
                    claimed += 25;
                }
                s_dr.doc.revision++;
                drawing_pages_free_();
                bool r = drawing_rasterize_();
                ok2 = r && s_pg_valid && s_pg_layers > 0
                   && s_pg_layers <= budget && s_pg_reason
                   && strstr(s_pg_reason, "budget reached");
                Com_Printf("capacity: budget drive: claimed ~%d of %d -> "
                           "resident %d, valid %d, \"%s\" - %s\n",
                           claimed, budget, s_pg_layers, (int)s_pg_valid,
                           s_pg_reason ? s_pg_reason : "none",
                           ok2 ? "bounded residency, truthful" : "FAIL");
            }
        }

        /* --- boundary 3: a shared animated grid past budget/4 ------------- */
        {
            /* two SMALL claims on one coplanar group, 20 000 wu apart: each
             * face's own block fits, the union grid cannot */
            int g = tp->faces[wall].group;
            int mate = -1;
            for (int f2 = 0; f2 < tp->num_faces && mate < 0; f2++)
                if (f2 != wall && tp->faces[f2].group == g
                    && tp->faces[f2].bsp_face_index >= 0)
                    mate = f2;
            if (mate < 0)
                mate = wall;               /* a 1-face group still unions */
            memset(&s_dr.doc, 0, sizeof(s_dr.doc));
            s_dr.doc.opacity = 1.0f;
            s_dr.doc.next_layer_id = 1;
            s_dr.doc.next_effect_id = 1;
            s_dr.doc.next_region_id = 1;
            s_dr.selected_layer = drawing_layer_new_("capacity3");
            s_dr.fx_blink_on = true;
            drawing_fx_flags_changed_();
            if (drawing_stroke_begin_()) {
                q2px_topo_rayhit_t h;
                memset(&h, 0, sizeof(h));
                h.topo_face = wall;
                h.bsp_face = tp->faces[wall].bsp_face_index;
                VectorCopy(tp->faces[wall].normal, h.normal);
                VectorCopy(tp->faces[wall].center, h.point);
                drawing_stroke_point_(&h);
                drawing_stroke_commit_();
                if (drawing_doc_reserve_points_(&s_dr.doc,
                                                s_dr.doc.num_points + 1)) {
                    q2dr_point_t p2;
                    memset(&p2, 0, sizeof(p2));
                    p2.bsp_face = tp->faces[mate].bsp_face_index;
                    p2.coverage = 1.0f;
                    p2.v = 40000.0f;   /* its own block is small - but FAR */
                    s_dr.doc.points[s_dr.doc.num_points++] = p2;
                    s_dr.doc.strokes[s_dr.doc.num_strokes - 1].num_points++;
                }
                s_dr.doc.revision++;
                s_dr.fx_preview = true;
                drawing_pages_free_();
                drawing_rasterize_();
                bool fell_back = s_pg_reason
                    && strstr(s_pg_reason, "animated surface is too large");
                ok3 = fell_back && s_pg_num_aux > 0 && s_pg_valid;
                Com_Printf("capacity: oversized animated union (625 rows "
                           "apart) -> %s (aux pairs %d, \"%s\") - %s\n",
                           fell_back ? "per-face fallback, said so"
                                     : "NO fallback",
                           s_pg_num_aux,
                           s_pg_reason ? s_pg_reason : "none",
                           ok3 ? "seams instead of lost animation, truthful"
                               : "FAIL");
                s_dr.fx_preview = false;
            }
            s_dr.fx_blink_on = false;
            drawing_fx_flags_changed_();
        }

        Com_Printf("capacity: matrix %s\n",
                   (ok1 && ok2 && ok3) ? "GREEN" : "RED");

        drawing_doc_free_(&s_dr.doc);
        drawing_pages_free_();
        s_dr.doc = keep;
        drawing_scratch_leave_();
        s_dr.selected_layer = keep_sel;
        s_dr.doc.dirty = keep_dirty;
        s_dr.autosave_at_ms = keep_auto;
        drawing_undo_clear_();
        drawing_rasterize_();
        return;
    }
    if (Cmd_Argc() > 1 && !Q_stricmp(Cmd_Argv(1), "wrap360")) {
        /* A FULL 360-DEGREE WRAP develops with ONE far-side seam where the
         * BFS meets itself.  A contour CROSSING that seam is not representable
         * on this chart and must fail ATOMICALLY with the truthful message; a
         * contour that stays inside the chart must fill.  Runs on a SCRATCH
         * document. */
        const q2px_surface_topology_t *tp =
            Q2PX_SurfaceTopology_Ensure(cl.bsp, "wrap360");
        if (!tp || cls.state != ca_active) {
            Com_Printf("wrap360: no map\n");
            return;
        }
        drawing_raster_barrier_();
        drawing_contour_barrier_();
        /* the biggest smooth shell of the map: a candidate wall face whose
         * development carries the most faces */
        int best_tf = -1, best_count = 0;
        for (int t = 0; t < tp->num_faces; t += 7) {
            q2dr_unroll_t un;
            float nz = tp->faces[t].normal[2];
            if (nz < -0.35f || nz > 0.35f)
                continue;
            if (!drawing_unroll_build_(tp, t, &un))
                continue;
            if (un.count > best_count) {
                best_count = un.count;
                best_tf = t;
            }
            drawing_unroll_free_(&un);
        }
        if (best_tf < 0 || best_count < 24) {
            Com_Printf("wrap360: no wrapping shell on this map "
                       "(best %d face(s))\n", best_count);
            return;
        }
        q2dr_unroll_t un;
        if (!drawing_unroll_build_(tp, best_tf, &un)) {
            Com_Printf("wrap360: development failed\n");
            return;
        }
        float lo_u = 0, hi_u = 0, lo_v = 0, hi_v = 0;
        bool first = true;
        int seams = 0;
        float seam_u = 0.0f, seam_v = 0.0f;
        for (int t = 0; t < tp->num_faces; t++) {
            float bl, bh, cl2, ch;
            if (!drawing_unroll_face_aabb_(tp, &un, t, &bl, &bh, &cl2, &ch))
                continue;
            if (first) {
                lo_u = bl; hi_u = bh; lo_v = cl2; hi_v = ch;
                first = false;
            } else {
                if (bl < lo_u) lo_u = bl;
                if (bh > hi_u) hi_u = bh;
                if (cl2 < lo_v) lo_v = cl2;
                if (ch > hi_v) hi_v = ch;
            }
        }
        /* the far-side seam: an edge between two PLACED faces whose placed
         * images do not meet - the BFS met itself there */
        for (int t = 0; t < tp->num_faces; t++) {
            const q2px_topo_face_t *f = &tp->faces[t];
            q2dr_frame_t fa;
            if (!un.in[t])
                continue;
            drawing_frame_of_face_(tp, t, &fa);
            for (int e = 0; e < f->num_verts; e++) {
                int slot = tp->face_edges[f->first_vert + e];
                if (slot < 0 || slot >= tp->num_edges)
                    continue;
                const q2px_topo_edge_t *ed = &tp->edges[slot];
                int nb = (ed->face_a == t) ? ed->face_b : ed->face_a;
                if (nb <= t || nb >= tp->num_faces || !un.in[nb])
                    continue;
                float au, av, U1, V1, U2, V2;
                q2dr_frame_t fb;
                drawing_frame_project_(&fa, tp->verts[f->first_vert + e],
                                       &au, &av);
                drawing_unroll_point_(&un, t, au, av, &U1, &V1);
                drawing_frame_of_face_(tp, nb, &fb);
                drawing_frame_project_(&fb, tp->verts[f->first_vert + e],
                                       &au, &av);
                drawing_unroll_point_(&un, nb, au, av, &U2, &V2);
                if (fabsf(U1 - U2) > 4.0f || fabsf(V1 - V2) > 4.0f) {
                    if (!seams) {
                        seam_u = U1;
                        seam_v = V1;
                    }
                    seams++;
                }
            }
        }
        Com_Printf("wrap360: shell %d face(s), development %.0f x %.0f wu, "
                   "%d far-side seam edge(s)%s\n",
                   un.count, hi_u - lo_u, hi_v - lo_v, seams,
                   seams ? " - the wrap CLOSED on itself" : "");

        /* the scratch document with two rectangles: one INSIDE the chart,
         * one CROSSING its far edge */
        q2dr_doc_t keep = s_dr.doc;
        int keep_sel = s_dr.selected_layer;
        bool keep_dirty = s_dr.doc.dirty;
        unsigned keep_auto = s_dr.autosave_at_ms;
        drawing_scratch_enter_();
        memset(&s_dr.doc, 0, sizeof(s_dr.doc));
        s_dr.doc.opacity = 1.0f;
        s_dr.doc.next_layer_id = 1;
        s_dr.doc.next_effect_id = 1;
        s_dr.doc.next_region_id = 1;
        s_dr.selected_layer = drawing_layer_new_("wrap360");
        s_dr.tool = Q2DR_TOOL_BRUSH;
        s_dr.size_wu = 3.0f;
        if (!seams) {
            Com_Printf("wrap360: the shell does not close on itself; "
                       "nothing to test\n");
            drawing_unroll_free_(&un);
            drawing_doc_free_(&s_dr.doc);
            s_dr.doc = keep;
            drawing_scratch_leave_();
            s_dr.selected_layer = keep_sel;
            s_dr.doc.dirty = keep_dirty;
            s_dr.autosave_at_ms = keep_auto;
            drawing_rasterize_();
            return;
        }
        float vm = seam_v;

        q2dr_shape_dev_t dev;
        memset(&dev, 0, sizeof(dev));
        dev.topo = tp;
        dev.un = un;                 /* borrow; freed once at the end */
        dev.ok = true;
        dr_shape_dev_focus_(&dev, seam_u - 200.0f, seam_u + 80.0f,
                            vm - 80.0f, vm + 80.0f);

        int made[2] = { 0, 0 };
        int seed_tf2[2] = { -1, -1 };
        vec3_t seed_wp2[2];
        for (int rc = 0; rc < 2; rc++) {
            /* rc 0: inside the chart near its far edge; rc 1: CROSSING it */
            float r_lo = (rc == 0) ? seam_u - 150.0f : seam_u - 40.0f;
            float r_hi = (rc == 0) ? seam_u - 60.0f  : seam_u + 40.0f;
            float edges[4][4] = {
                { r_lo, vm - 40.0f, r_hi, vm - 40.0f },
                { r_hi, vm - 40.0f, r_hi, vm + 40.0f },
                { r_hi, vm + 40.0f, r_lo, vm + 40.0f },
                { r_lo, vm + 40.0f, r_lo, vm - 40.0f },
            };
            if (!drawing_stroke_begin_())
                break;
            int laid = 0;
            for (int e = 0; e < 4; e++) {
                for (int i = 0; i <= 24; i++) {
                    float fu2 = edges[e][0]
                              + (edges[e][2] - edges[e][0]) * i / 24.0f;
                    float fv2 = edges[e][1]
                              + (edges[e][3] - edges[e][1]) * i / 24.0f;
                    float au, av;
                    vec3_t wp;
                    int tf2 = dr_shape_dev_resolve_(&dev, fu2, fv2, -1,
                                                    &au, &av, wp);
                    if (tf2 < 0)
                        continue;        /* past the chart: nothing to paint */
                    q2px_topo_rayhit_t h;
                    memset(&h, 0, sizeof(h));
                    h.topo_face = tf2;
                    h.bsp_face = tp->faces[tf2].bsp_face_index;
                    VectorCopy(tp->faces[tf2].normal, h.normal);
                    VectorCopy(wp, h.point);
                    drawing_stroke_point_(&h);
                    laid++;
                }
            }
            drawing_stroke_commit_();
            made[rc] = laid;
            {
                /* a whisker off-centre: the exact centre of a synthetic rect
                 * can coincide with a groove of the panelled wall */
                float au, av;
                seed_tf2[rc] = dr_shape_dev_resolve_(&dev,
                                   0.5f * (r_lo + r_hi) + 13.0f, vm + 9.0f,
                                   -1, &au, &av, seed_wp2[rc]);
                if (seed_tf2[rc] < 0)
                    seed_tf2[rc] = dr_shape_dev_resolve_(&dev,
                                       0.5f * (r_lo + r_hi), vm - 11.0f, -1,
                                       &au, &av, seed_wp2[rc]);
            }
        }
        dev.un.in = NULL;            /* borrowed - do not double free */
        dev.un.rc = dev.un.rs = dev.un.tx = dev.un.ty = NULL;
        dr_shape_dev_free_(&dev);

        /* seed INSIDE each rectangle, through the development */
        int regions0 = s_dr.doc.num_regions;
        const char *r_in = "?", *r_cross = "?";
        bool in_filled = false, cross_refused = false;
        for (int rc = 0; rc < 2; rc++) {
            int tf2 = seed_tf2[rc];
            if (tf2 < 0) {
                if (rc == 1) {
                    r_cross = "seed off the chart";
                    cross_refused = true;
                }
                continue;
            }
            q2px_topo_rayhit_t seed;
            memset(&seed, 0, sizeof(seed));
            seed.topo_face = tf2;
            seed.bsp_face = tp->faces[tf2].bsp_face_index;
            VectorCopy(tp->faces[tf2].normal, seed.normal);
            VectorCopy(seed_wp2[rc], seed.point);
            q2dr_contour_t c;
            bool ok = drawing_contour_solve_(tp, &seed,
                          s_dr.doc.layers[drawing_active_layer_()].id,
                          Q2DR_GAP_TOL_DEFAULT, &c);
            bool committed = ok && drawing_contour_commit_(&seed, &c);
            if (rc == 0) {
                r_in = committed ? "filled" : (c.error_en ? c.error_en
                                                          : "refused");
                in_filled = committed;
            } else {
                r_cross = committed ? "FILLED (must not!)"
                                    : (c.error_en ? c.error_en : "refused");
                cross_refused = !committed;
            }
            drawing_contour_free_(&c);
        }
        int regions_new = s_dr.doc.num_regions - regions0;
        Com_Printf("wrap360: inner rect (%d anchor(s)) -> %s; crossing rect "
                   "(%d anchor(s)) -> %s; regions committed %d - %s\n",
                   made[0], r_in, made[1], r_cross, regions_new,
                   (in_filled && cross_refused && regions_new == 1)
                       ? "GREEN: the seam crossing fails ATOMICALLY with the "
                         "truthful message, the in-chart fill works"
                       : "RED");

        drawing_unroll_free_(&un);
        drawing_doc_free_(&s_dr.doc);
        drawing_pages_free_();
        s_dr.doc = keep;
        drawing_scratch_leave_();
        s_dr.selected_layer = keep_sel;
        s_dr.doc.dirty = keep_dirty;
        s_dr.autosave_at_ms = keep_auto;
        drawing_undo_clear_();
        drawing_rasterize_();
        return;
    }
    if (Cmd_Argc() > 1 && !Q_stricmp(Cmd_Argv(1), "savefail")) {
        /* THE INJECTED FAILURE MATRIX.  Every transaction stage fails once;
         * after each, the previous primary must still parse and the live
         * document must still be DIRTY (nothing pretended to save).  Stage 5
         * (backup copy) is REPORTED but by design does not block the save.
         * ISOLATED ROOTS ONLY. */
        static const char *names[7] = { "none", "temp create", "short write",
                                        "close", "read-back", "backup copy",
                                        "atomic replace" };
        if (!s_dr.doc_loaded || !s_dr.id.valid) {
            Com_Printf("savefail: no loaded document identity\n");
            return;
        }
        /* one clean save first, so a known-good primary exists */
        s_dr.doc.dirty = true;
        s_dr.doc.revision++;
        drawing_request_save_("savefail-baseline");
        drawing_save_barrier_("savefail-baseline");
        if (s_dr.save_state == Q2DR_SAVE_FAILED) {
            Com_Printf("savefail: the baseline save failed; no matrix\n");
            return;
        }
        char rel[MAX_QPATH];
        drawing_doc_path_(&s_dr.id, rel, sizeof(rel));
        int bad = 0;
        for (int stage = 1; stage <= 6; stage++) {
            s_dr.doc.dirty = true;
            s_dr.doc.revision++;
            s_save_fail_stage = stage;
            drawing_request_save_("savefail");
            drawing_save_barrier_("savefail");
            s_save_fail_stage = 0;
            bool failed = (s_dr.save_state == Q2DR_SAVE_FAILED);
            bool dirty = s_dr.doc.dirty;
            /* the primary must still be a readable document */
            qhandle_t f = 0;
            int64_t flen = FS_OpenFile(rel, &f,
                                       FS_MODE_READ | FS_TYPE_REAL
                                       | FS_PATH_GAME);
            bool readable = false;
            if (f) {
                readable = (flen > Q2DR_HEADER_BYTES);
                FS_CloseFile(f);
            }
            bool ok;
            if (stage == 5)
                ok = !failed && readable;   /* reported, never blocks */
            else
                ok = failed && dirty && readable;
            if (!ok)
                bad++;
            Com_Printf("savefail: stage %d (%s) -> save %s, dirty %d, "
                       "primary readable %d - %s\n",
                       stage, names[stage],
                       failed ? "FAILED (as injected)" : "ok",
                       (int)dirty, (int)readable, ok ? "PASS" : "FAIL");
            /* recover: a clean save so the next stage starts from good */
            s_dr.doc.dirty = true;
            drawing_request_save_("savefail-recover");
            drawing_save_barrier_("savefail-recover");
        }
        Com_Printf("savefail: matrix %s\n",
                   bad == 0 ? "GREEN - every stage fails closed and the "
                              "previous primary survives"
                            : "RED");
        return;
    }
    if (Cmd_Argc() > 1 && !Q_stricmp(Cmd_Argv(1), "savestress")) {
        /* BLOCKER-1 BEHAVIOURAL PROOF: saves run on the worker while the
         * main thread churns the Zone allocator as hard as it can.  With
         * any Zone call left in the worker's path this corrupts or crashes;
         * with the C allocator it must complete N clean saves.
         * ISOLATED ROOTS ONLY - the runner script moves the player's
         * drawings directory away. */
        int rounds = (Cmd_Argc() > 2) ? atoi(Cmd_Argv(2)) : 20;
        if (rounds < 1) rounds = 1;
        if (rounds > 100) rounds = 100;
        if (!s_dr.doc_loaded || !s_dr.id.valid) {
            Com_Printf("savestress: no loaded document identity\n");
            return;
        }
        int done = 0, failed = 0;
        for (int r = 0; r < rounds; r++) {
            s_dr.doc.dirty = true;
            s_dr.doc.revision++;
            drawing_request_save_("savestress");
            /* churn the Zone on the MAIN thread while the worker writes */
            while (s_dr.save_state == Q2DR_SAVE_RUNNING) {
                void *chunks[32];
                for (int i = 0; i < 32; i++)
                    chunks[i] = Z_Malloc(64 + (i * 37) % 4096);
                for (int i = 0; i < 32; i++)
                    Z_Free(chunks[i]);
                Com_CompleteAsyncWork();
            }
            drawing_save_barrier_("savestress");
            if (s_dr.save_state == Q2DR_SAVE_FAILED)
                failed++;
            else
                done++;
        }
        Com_Printf("savestress: %d save(s) with concurrent Zone churn, "
                   "%d clean, %d failed - %s\n",
                   rounds, done, failed,
                   failed == 0 ? "the worker path is Zone-free"
                               : "FAIL");
        return;
    }
    if (Cmd_Argc() > 1 && !Q_stricmp(Cmd_Argv(1), "develop")) {
        /* READ ONLY.  Is the development itself sound?  A correct development
         * keeps CONSECUTIVE anchors of one stroke next to each other; a wrong
         * transform shows up as a huge jump at some seam. */
        const q2px_surface_topology_t *tp =
            Q2PX_SurfaceTopology_Ensure(cl.bsp, "develop");
        int want = (Cmd_Argc() > 2) ? atoi(Cmd_Argv(2)) : 0;
        if (!tp || want < 0 || want >= s_dr.doc.num_layers) {
            Com_Printf("develop: no topology or no such layer\n");
            return;
        }
        uint32_t lid = s_dr.doc.layers[want].id;
        int seed_tf = -1;
        for (int si = 0; si < s_dr.doc.num_strokes && seed_tf < 0; si++) {
            const q2dr_stroke_t *st = &s_dr.doc.strokes[si];
            if (st->layer_id != lid || st->num_points <= 0)
                continue;
            seed_tf = drawing_topo_face_of_bsp_(tp,
                          s_dr.doc.points[st->first_point].bsp_face);
        }
        q2dr_unroll_t dun;
        if (seed_tf < 0 || !drawing_unroll_build_(tp, seed_tf, &dun)) {
            Com_Printf("develop: no seed or no development\n");
            return;
        }
        int mapped = 0, unmapped = 0, jumps = 0;
        float worst = 0.0f, lo_u = 0, hi_u = 0, lo_v = 0, hi_v = 0;
        int worst_a = -1, worst_b = -1;
        bool first = true;
        for (int si = 0; si < s_dr.doc.num_strokes; si++) {
            const q2dr_stroke_t *st = &s_dr.doc.strokes[si];
            if (st->layer_id != lid || st->tool == Q2DR_TOOL_CONTOUR_FILL)
                continue;
            bool have_prev = false;
            float pu = 0, pv = 0;
            for (int pi = 0; pi < st->num_points; pi++) {
                const q2dr_point_t *a = &s_dr.doc.points[st->first_point + pi];
                int atf = drawing_topo_face_of_bsp_(tp, a->bsp_face);
                float cu, cv;
                if (atf < 0 || !dun.in[atf]) {
                    unmapped++;
                    have_prev = false;
                    continue;
                }
                drawing_unroll_point_(&dun, atf, a->u, a->v, &cu, &cv);
                mapped++;
                if (first) {
                    lo_u = hi_u = cu; lo_v = hi_v = cv;
                    first = false;
                } else {
                    if (cu < lo_u) lo_u = cu;
                    if (cu > hi_u) hi_u = cu;
                    if (cv < lo_v) lo_v = cv;
                    if (cv > hi_v) hi_v = cv;
                }
                if (have_prev) {
                    float d = sqrtf((cu - pu) * (cu - pu)
                                    + (cv - pv) * (cv - pv));
                    if (d > 8.0f) {
                        jumps++;
                        if (d > worst) {
                            worst = d;
                            worst_a = a->bsp_face;
                            worst_b = pi;
                        }
                    }
                }
                pu = cu; pv = cv;
                have_prev = true;
            }
        }
        Com_Printf("develop: %d face(s) developed; anchors %d mapped, "
                   "%d unmapped; ink %.0f x %.0f wu; %d jump(s) over 8 wu "
                   "between consecutive anchors, worst %.1f wu at bsp face %d "
                   "(anchor %d)\n",
                   dun.count, mapped, unmapped, hi_u - lo_u, hi_v - lo_v,
                   jumps, worst, worst_a, worst_b);
        /* WHY are the unmapped ink faces outside the development? */
        {
            int cone = 0, no_edge = 0, far_off = 0, shown = 0;
            for (int t2 = 0; t2 < tp->num_faces; t2++) {
                bool has_ink = false;
                if (dun.in[t2])
                    continue;
                for (int si = 0; si < s_dr.doc.num_strokes && !has_ink; si++) {
                    const q2dr_stroke_t *st = &s_dr.doc.strokes[si];
                    if (st->layer_id != lid
                        || st->tool == Q2DR_TOOL_CONTOUR_FILL)
                        continue;
                    for (int pi = 0; pi < st->num_points; pi++)
                        if (drawing_topo_face_of_bsp_(tp,
                                s_dr.doc.points[st->first_point + pi].bsp_face)
                            == t2) {
                            has_ink = true;
                            break;
                        }
                }
                if (!has_ink)
                    continue;
                const q2px_topo_face_t *f2 = &tp->faces[t2];
                bool touches_dev = false;
                float worst_dot = 2.0f;
                for (int e = 0; e < f2->num_verts; e++) {
                    int slot = tp->face_edges[f2->first_vert + e];
                    if (slot < 0 || slot >= tp->num_edges)
                        continue;
                    const q2px_topo_edge_t *ed = &tp->edges[slot];
                    int nb = (ed->face_a == t2) ? ed->face_b : ed->face_a;
                    if (nb < 0 || nb >= tp->num_faces || !dun.in[nb])
                        continue;
                    touches_dev = true;
                    float dot = DotProduct(tp->faces[nb].normal, f2->normal);
                    if (dot < worst_dot) worst_dot = dot;
                }
                if (touches_dev) {
                    cone++;
                    if (shown < 6) {
                        float e0u, e0v, e1u, e1v;
                        float du = 0, dv = 0;
                        if (Q2PX_SurfaceTopology_FaceExtentUV(tp, t2, &e0u,
                                                              &e0v, &e1u, &e1v)) {
                            du = e1u - e0u;
                            dv = e1v - e0v;
                        }
                        Com_Printf("develop:   blocked face bsp %d: seam dot "
                                   "%.3f, extent %.1f x %.1f wu\n",
                                   f2->bsp_face_index, worst_dot, du, dv);
                        shown++;
                    }
                } else {
                    bool any_edge = false;
                    for (int e = 0; e < f2->num_verts && !any_edge; e++) {
                        int slot = tp->face_edges[f2->first_vert + e];
                        if (slot >= 0 && slot < tp->num_edges)
                            any_edge = true;
                    }
                    if (any_edge) far_off++;
                    else          no_edge++;
                }
            }
            Com_Printf("develop: unmapped ink faces - %d blocked at a seam of "
                       "the development, %d farther away, %d with no usable "
                       "edges at all\n", cone, far_off, no_edge);
        }
        drawing_unroll_free_(&dun);
        return;
    }
    if (Cmd_Argc() > 1 && !Q_stricmp(Cmd_Argv(1), "fillcheck")) {
        /* DOES THE FILL COVER THE INSIDE OF THE SHAPE?
         *
         * Not "did it paint some faces" - the PO's circle was painted on every
         * face it touched and still had a bare crescent in it.  This samples
         * the plane of the drawing on a fixed grid, keeps the samples that are
         * INSIDE the outline, asks the topology which surface is behind each
         * one (the same question the eye asks), and reads that surface's own
         * texel.  Coverage is the share of them that carry the fill.
         *
         * READ ONLY: the fill is committed to a COPY of the document, and the
         * player's is put back before this returns. */
        const q2px_surface_topology_t *tp =
            Q2PX_SurfaceTopology_Ensure(cl.bsp, "fillcheck");
        int want = (Cmd_Argc() > 2) ? atoi(Cmd_Argv(2)) : s_dr.doc.num_layers - 1;
        if (!tp || want < 0 || want >= s_dr.doc.num_layers) {
            Com_Printf("fillcheck: no topology or no such layer\n");
            return;
        }
        drawing_raster_barrier_();
        drawing_contour_barrier_();

        uint32_t lid = s_dr.doc.layers[want].id;
        int seed_tf = -1;
        for (int si = 0; si < s_dr.doc.num_strokes && seed_tf < 0; si++) {
            const q2dr_stroke_t *st = &s_dr.doc.strokes[si];
            if (st->layer_id != lid || st->num_points <= 0)
                continue;
            seed_tf = drawing_topo_face_of_bsp_(tp,
                          s_dr.doc.points[st->first_point].bsp_face);
        }
        if (seed_tf < 0) {
            Com_Printf("fillcheck: that layer has no resolvable anchor\n");
            return;
        }

        /* the seed point: the centroid of the layer's ink, in its own frame */
        q2dr_frame_t fr;
        drawing_frame_of_face_(tp, seed_tf, &fr);
        q2dr_unroll_t sun;
        if (!drawing_unroll_build_(tp, seed_tf, &sun)) {
            Com_Printf("fillcheck: the surface could not be developed\n");
            return;
        }
        double su = 0.0, sv = 0.0;
        int used = 0;
        float lo_u = 0, hi_u = 0, lo_v = 0, hi_v = 0;
        for (int si = 0; si < s_dr.doc.num_strokes; si++) {
            const q2dr_stroke_t *st = &s_dr.doc.strokes[si];
            if (st->layer_id != lid)
                continue;
            for (int pi = 0; pi < st->num_points; pi++) {
                const q2dr_point_t *a = &s_dr.doc.points[st->first_point + pi];
                int atf = drawing_topo_face_of_bsp_(tp, a->bsp_face);
                float pu, pv;
                if (atf < 0 || !sun.in[atf])
                    continue;
                drawing_unroll_point_(&sun, atf, a->u, a->v, &pu, &pv);
                if (!used) { lo_u = hi_u = pu; lo_v = hi_v = pv; }
                else {
                    if (pu < lo_u) lo_u = pu;
                    if (pu > hi_u) hi_u = pu;
                    if (pv < lo_v) lo_v = pv;
                    if (pv > hi_v) hi_v = pv;
                }
                su += pu; sv += pv; used++;
            }
        }
        if (!used) {
            Com_Printf("fillcheck: that layer has no ink\n");
            drawing_unroll_free_(&sun);
            return;
        }

        /* `fillcheck <layer> <seed> <inner>` - the third argument drives the
         * option, so both answers are measured through the same path. */
        if (Cmd_Argc() > 4)
            s_dr.fx_fill_inner = atoi(Cmd_Argv(4)) != 0;
        static const float ox[5] = { 0.50f, 0.30f, 0.70f, 0.50f, 0.50f };
        static const float oy[5] = { 0.50f, 0.50f, 0.50f, 0.25f, 0.75f };
        int seed_i = (Cmd_Argc() > 3) ? atoi(Cmd_Argv(3)) : 0;
        if (seed_i < 0 || seed_i > 4)
            seed_i = 0;
        q2px_topo_rayhit_t hit;
        vec3_t wp0;
        drawing_frame_world_(&fr, lo_u + (hi_u - lo_u) * ox[seed_i],
                             lo_v + (hi_v - lo_v) * oy[seed_i], wp0);
        memset(&hit, 0, sizeof(hit));
        hit.topo_face = seed_tf;
        hit.bsp_face = tp->faces[seed_tf].bsp_face_index;
        VectorCopy(tp->faces[seed_tf].normal, hit.normal);
        VectorCopy(wp0, hit.point);
        (void)su; (void)sv;

        /* the fill, on a COPY of the player's document */
        q2dr_doc_t keep = s_dr.doc;
        int keep_sel = s_dr.selected_layer;
        bool keep_dirty = s_dr.doc.dirty;
        unsigned keep_auto = s_dr.autosave_at_ms;
        q2dr_doc_t work;
        if (!drawing_snapshot_doc_(&work, &s_dr.doc)) {
            Com_Printf("fillcheck: out of memory\n");
            drawing_unroll_free_(&sun);
            return;
        }
        drawing_scratch_enter_();
        s_dr.doc = work;
        s_dr.selected_layer = want;
        /* The OUTLINES only: a fill this measurement did not make would count
         * as coverage it did not produce, and the wall is already painted. */
        {
            int keepn = 0;
            for (int i = 0; i < s_dr.doc.num_strokes; i++) {
                if (s_dr.doc.strokes[i].tool == Q2DR_TOOL_CONTOUR_FILL)
                    continue;
                s_dr.doc.strokes[keepn++] = s_dr.doc.strokes[i];
            }
            s_dr.doc.num_strokes = keepn;
            s_dr.doc.revision++;
        }

        long deep = 0, deep_in = 0, deep_out = 0;
        float deep_wu = 0.0f;

        drawing_rasterize_();
        uint8_t *before_a = NULL;
        int before_layers = 0;
        if (s_pg_pixels && s_pg_layers > 0) {
            before_layers = s_pg_layers;
            before_a = dr_pg_alloc_((size_t)before_layers * Q2DR_PAGE_DIM
                                    * Q2DR_PAGE_DIM);
            if (before_a)
                for (size_t i = 0; i < (size_t)before_layers * Q2DR_PAGE_DIM
                                        * Q2DR_PAGE_DIM; i++)
                    before_a[i] = s_pg_pixels[i * 4 + 3];
        }
        int before_face_layers[1];
        (void)before_face_layers;
        /* the page LAYOUT must not move under the comparison */
        r_avfx_drawing_face_t *before_faces = NULL;
        if (s_pg_faces && s_pg_num_faces > 0) {
            before_faces = dr_pg_alloc_(sizeof(*before_faces)
                                        * (size_t)s_pg_num_faces);
            if (before_faces)
                memcpy(before_faces, s_pg_faces,
                       sizeof(*before_faces) * (size_t)s_pg_num_faces);
        }

        q2dr_contour_t c;
        bool ok = drawing_contour_solve_(tp, &hit, lid, s_dr.fx_gap_tol_wu, &c);
        bool committed = ok && drawing_contour_commit_(&hit, &c);
        drawing_rasterize_();

        long inside = 0, painted = 0, no_face = 0, outside = 0, spill = 0;
        int reach = 0;
        q2dr_unroll_t fun;
        bool have_un = committed && drawing_unroll_build_(tp, seed_tf, &fun);

        if (have_un) {
            float q_lo_u = 0, q_hi_u = 0, q_lo_v = 0, q_hi_v = 0;
            for (int li2 = 0, seen2 = 0; li2 < c.num_loops; li2++)
                for (int k2 = 0; k2 < c.loops[li2].num_points; k2++, seen2++) {
                    const q2dr_uv_t *uv = &c.pts[c.loops[li2].first_point + k2];
                    if (!seen2) {
                        q_lo_u = q_hi_u = uv->u;
                        q_lo_v = q_hi_v = uv->v;
                    } else {
                        if (uv->u < q_lo_u) q_lo_u = uv->u;
                        if (uv->u > q_hi_u) q_hi_u = uv->u;
                        if (uv->v < q_lo_v) q_lo_v = uv->v;
                        if (uv->v > q_hi_v) q_hi_v = uv->v;
                    }
                }
            reach = drawing_unroll_overlap_count_(tp, &fun, q_lo_u, q_hi_u,
                                                  q_lo_v, q_hi_v);
            /* the faces under the window, with their developed boxes, once */
            int   nfc = 0;
            int   *fcf = dr_pg_alloc_(sizeof(int) * (size_t)tp->num_faces);
            float *fcb = dr_pg_alloc_(sizeof(float) * 4u
                                      * (size_t)tp->num_faces);
            if (fcf && fcb) {
                for (int t2 = 0; t2 < tp->num_faces; t2++) {
                    float bl, bh, cl2, ch;
                    if (!drawing_unroll_face_aabb_(tp, &fun, t2, &bl, &bh,
                                                   &cl2, &ch))
                        continue;
                    if (bh < q_lo_u - 16.0f || bl > q_hi_u + 16.0f
                        || ch < q_lo_v - 16.0f || cl2 > q_hi_v + 16.0f)
                        continue;
                    fcf[nfc] = t2;
                    fcb[nfc * 4 + 0] = bl;
                    fcb[nfc * 4 + 1] = bh;
                    fcb[nfc * 4 + 2] = cl2;
                    fcb[nfc * 4 + 3] = ch;
                    nfc++;
                }
                const float step = 2.0f;
                for (float v = q_lo_v - 8.0f; v <= q_hi_v + 8.0f; v += step) {
                    for (float u = q_lo_u - 8.0f; u <= q_hi_u + 8.0f;
                         u += step) {
                        int wind = 0;
                        for (int li2 = 0; li2 < c.num_loops; li2++) {
                            const q2dr_loop_t *lp = &c.loops[li2];
                            for (int k = 0, j = lp->num_points - 1;
                                 k < lp->num_points; j = k++) {
                                const q2dr_uv_t *a = &c.pts[lp->first_point + k];
                                const q2dr_uv_t *b = &c.pts[lp->first_point + j];
                                if ((a->v > v) == (b->v > v))
                                    continue;
                                float x = (b->u - a->u) * (v - a->v)
                                        / (b->v - a->v) + a->u;
                                if (u < x)
                                    wind++;
                            }
                        }
                        bool is_inside = (wind & 1) != 0;
                        if (is_inside) inside++;
                        else           outside++;
                        /* which face of the development carries this point */
                        int hit_t = -1;
                        float fu = 0.0f, fv = 0.0f;
                        for (int q2 = 0; q2 < nfc && hit_t < 0; q2++) {
                            int t2 = fcf[q2];
                            float pu2, pv2;
                            vec3_t wp2;
                            q2dr_frame_t ff2;
                            if (u < fcb[q2 * 4 + 0] - 1.0f
                                || u > fcb[q2 * 4 + 1] + 1.0f
                                || v < fcb[q2 * 4 + 2] - 1.0f
                                || v > fcb[q2 * 4 + 3] + 1.0f)
                                continue;
                            drawing_unroll_inv_(&fun, t2, u, v, &pu2, &pv2);
                            drawing_frame_of_face_(tp, t2, &ff2);
                            drawing_frame_world_(&ff2, pu2, pv2, wp2);
                            if (!Q2PX_SurfaceTopology_FaceContainsPoint(tp, t2,
                                                                        wp2))
                                continue;
                            hit_t = t2;
                            fu = pu2;
                            fv = pv2;
                        }
                        if (hit_t < 0) {
                            if (is_inside) no_face++;
                            continue;
                        }
                        int bspf = tp->faces[hit_t].bsp_face_index;
                        if (bspf < 0 || bspf >= s_pg_num_faces || !s_pg_pixels) {
                            if (is_inside) no_face++;
                            continue;
                        }
                        const r_avfx_drawing_face_t *rec = &s_pg_faces[bspf];
                        if (rec->base_layer < 0)
                            continue;
                        int tu = (int)floorf(fu / Q2DR_PAGE_WORLD) - rec->origin_u;
                        int tv = (int)floorf(fv / Q2DR_PAGE_WORLD) - rec->origin_v;
                        if (tu < 0 || tv < 0 || tu >= rec->tiles_u
                            || tv >= rec->tiles_v)
                            continue;
                        int px = (int)(fu - floorf(fu / Q2DR_PAGE_WORLD)
                                            * Q2DR_PAGE_WORLD);
                        int py = (int)(fv - floorf(fv / Q2DR_PAGE_WORLD)
                                            * Q2DR_PAGE_WORLD);
                        px = px < 0 ? 0
                           : (px > Q2DR_PAGE_DIM - 1 ? Q2DR_PAGE_DIM - 1 : px);
                        py = py < 0 ? 0
                           : (py > Q2DR_PAGE_DIM - 1 ? Q2DR_PAGE_DIM - 1 : py);
                        int layer = rec->base_layer + tv * rec->tiles_u + tu;
                        size_t at = (size_t)py * Q2DR_PAGE_DIM + px;
                        int now_a = s_pg_pixels[((size_t)layer * Q2DR_PAGE_DIM
                                                 * Q2DR_PAGE_DIM + at) * 4 + 3];
                        int was_a = 0;
                        if (before_a && before_faces
                            && s_pg_num_faces > bspf
                            && before_faces[bspf].base_layer >= 0
                            && before_faces[bspf].tiles_u == rec->tiles_u
                            && before_faces[bspf].origin_u == rec->origin_u
                            && before_faces[bspf].origin_v == rec->origin_v) {
                            int bl2 = before_faces[bspf].base_layer
                                    + tv * before_faces[bspf].tiles_u + tu;
                            if (bl2 >= 0 && bl2 < before_layers)
                                was_a = before_a[(size_t)bl2 * Q2DR_PAGE_DIM
                                                 * Q2DR_PAGE_DIM + at];
                        }
                        /* INSIDE: a texel that was already opaque - the
                         * outline's own ink - cannot record a rise, and is
                         * covered by definition.  OUTSIDE: only a rise
                         * counts, or that same ink would read as spill. */
                        bool rise = (now_a > was_a + 8);
                        bool got = is_inside ? (rise || was_a >= 250) : rise;
                        if (got) {
                            if (is_inside) painted++;
                            else           spill++;
                        }
                        if (got != is_inside) {
                            float best = 1e9f;
                            for (int li2 = 0; li2 < c.num_loops; li2++) {
                                const q2dr_loop_t *lp = &c.loops[li2];
                                for (int k = 0, j = lp->num_points - 1;
                                     k < lp->num_points; j = k++) {
                                    const q2dr_uv_t *a2 =
                                        &c.pts[lp->first_point + k];
                                    const q2dr_uv_t *b2 =
                                        &c.pts[lp->first_point + j];
                                    float ex = b2->u - a2->u;
                                    float ey = b2->v - a2->v;
                                    float len = ex * ex + ey * ey;
                                    float tt = len > 0.0f
                                        ? ((u - a2->u) * ex
                                           + (v - a2->v) * ey) / len
                                        : 0.0f;
                                    tt = tt < 0.0f ? 0.0f
                                       : (tt > 1.0f ? 1.0f : tt);
                                    float dx = u - (a2->u + ex * tt);
                                    float dy = v - (a2->v + ey * tt);
                                    float d2 = dx * dx + dy * dy;
                                    if (d2 < best) best = d2;
                                }
                            }
                            best = sqrtf(best);
                            if (best > deep_wu) deep_wu = best;
                            if (best > 4.0f) {
                                deep++;
                                if (is_inside) deep_in++;
                                else           deep_out++;
                            }
                        }
                    }
                }
            }
            if (fcf) dr_pg_free_(fcf);
            if (fcb) dr_pg_free_(fcb);
        }
        drawing_doc_free_(&s_dr.doc);
        drawing_pages_free_();
        s_dr.doc = keep;
        drawing_scratch_leave_();
        s_dr.selected_layer = keep_sel;
        s_dr.doc.dirty = keep_dirty;
        s_dr.autosave_at_ms = keep_auto;
        drawing_undo_clear_();
        drawing_rasterize_();

        if (before_a) dr_pg_free_(before_a);
        if (before_faces) dr_pg_free_(before_faces);
        Com_Printf("fillcheck: layer %d seed %.0f%%/%.0f%% - %s; %ld sample(s) "
                   "inside the outline, %ld painted (%.1f%%), %ld with no "
                   "surface behind them; OUTSIDE %ld sample(s), %ld painted "
                   "by this fill (%.1f%% spill); %ld mismatch(es) further than "
                   "4 wu from the outline, worst %.1f wu\n",
                   want, ox[seed_i] * 100.0f, oy[seed_i] * 100.0f,
                   committed ? "filled"
                             : (c.error_en ? c.error_en : "REFUSED"),
                   inside, painted,
                   inside ? 100.0 * (double)painted / (double)inside : 0.0,
                   no_face, outside, spill,
                   outside ? 100.0 * (double)spill / (double)outside : 0.0,
                   deep, deep_wu);
        Com_Printf("fillcheck: deep misses %ld inside (unpainted) / %ld outside "
                   "(painted); the development holds %d face(s), %d under the "
                   "region\n",
                   deep_in, deep_out, have_un ? fun.count : 0, reach);
        if (have_un)
            drawing_unroll_free_(&fun);
        drawing_unroll_free_(&sun);
        drawing_contour_free_(&c);
        return;
    }
    if (Cmd_Argc() > 1 && !Q_stricmp(Cmd_Argv(1), "crossfill")) {
        /* THE PO'S CRASH OF 2026-08-06: outline drawn on one layer, fill
         * committed while ANOTHER layer is selected (his round: q2dm1 crate,
         * shape on layer 1, fill from layer 2 -> access violation in the
         * raster worker).  Reproduces the exact document state through the
         * same solve/commit/raster path, read-only against the player's
         * document (copy + restore). */
        const q2px_surface_topology_t *tp =
            Q2PX_SurfaceTopology_Ensure(cl.bsp, "crossfill");
        int want = (Cmd_Argc() > 2) ? atoi(Cmd_Argv(2)) : 0;
        if (!tp || want < 0 || want >= s_dr.doc.num_layers) {
            Com_Printf("crossfill: no topology or no such ink layer\n");
            return;
        }
        drawing_raster_barrier_();
        drawing_contour_barrier_();

        uint32_t lid = s_dr.doc.layers[want].id;
        int seed_tf = -1;
        for (int si = 0; si < s_dr.doc.num_strokes && seed_tf < 0; si++) {
            const q2dr_stroke_t *st = &s_dr.doc.strokes[si];
            if (st->layer_id != lid || st->num_points <= 0)
                continue;
            seed_tf = drawing_topo_face_of_bsp_(tp,
                          s_dr.doc.points[st->first_point].bsp_face);
        }
        if (seed_tf < 0) {
            Com_Printf("crossfill: that layer has no resolvable anchor\n");
            return;
        }
        q2dr_frame_t fr;
        drawing_frame_of_face_(tp, seed_tf, &fr);
        q2dr_unroll_t sun;
        if (!drawing_unroll_build_(tp, seed_tf, &sun)) {
            Com_Printf("crossfill: the surface could not be developed\n");
            return;
        }
        /* Which stroke of that layer is the shape (the PO's crate is the
         * second stroke: its own chart, far from the wall). */
        int want_stroke = (Cmd_Argc() > 4) ? atoi(Cmd_Argv(4)) : 0;
        {
            int ord = 0, pick = -1;
            for (int si = 0; si < s_dr.doc.num_strokes; si++) {
                const q2dr_stroke_t *st = &s_dr.doc.strokes[si];
                if (st->layer_id != lid || st->num_points <= 0)
                    continue;
                if (ord == want_stroke) { pick = si; break; }
                ord++;
            }
            if (pick >= 0) {
                int ptf = drawing_topo_face_of_bsp_(tp,
                              s_dr.doc.points[s_dr.doc.strokes[pick].first_point].bsp_face);
                if (ptf >= 0 && ptf != seed_tf) {
                    drawing_unroll_free_(&sun);
                    seed_tf = ptf;
                    drawing_frame_of_face_(tp, seed_tf, &fr);
                    if (!drawing_unroll_build_(tp, seed_tf, &sun)) {
                        Com_Printf("crossfill: stroke %d chart could not be developed\n",
                                   want_stroke);
                        return;
                    }
                }
            }
        }
        int used = 0;
        float lo_u = 0, hi_u = 0, lo_v = 0, hi_v = 0;
        {
            int ord = 0;
            for (int si = 0; si < s_dr.doc.num_strokes; si++) {
                const q2dr_stroke_t *st = &s_dr.doc.strokes[si];
                if (st->layer_id != lid || st->num_points <= 0)
                    continue;
                bool this_one = (ord == want_stroke);
                ord++;
                if (!this_one)
                    continue;
                for (int pi = 0; pi < st->num_points; pi++) {
                    const q2dr_point_t *a = &s_dr.doc.points[st->first_point + pi];
                    int atf = drawing_topo_face_of_bsp_(tp, a->bsp_face);
                    float pu, pv;
                    if (atf < 0 || !sun.in[atf])
                        continue;
                    drawing_unroll_point_(&sun, atf, a->u, a->v, &pu, &pv);
                    if (!used) { lo_u = hi_u = pu; lo_v = hi_v = pv; }
                    else {
                        if (pu < lo_u) lo_u = pu;
                        if (pu > hi_u) hi_u = pu;
                        if (pv < lo_v) lo_v = pv;
                        if (pv > hi_v) hi_v = pv;
                    }
                    used++;
                }
            }
        }
        if (!used) {
            Com_Printf("crossfill: that stroke has no usable ink\n");
            drawing_unroll_free_(&sun);
            return;
        }
        q2px_topo_rayhit_t hit;
        vec3_t wp0;
        drawing_frame_world_(&fr, lo_u + (hi_u - lo_u) * 0.5f,
                             lo_v + (hi_v - lo_v) * 0.5f, wp0);
        memset(&hit, 0, sizeof(hit));
        hit.topo_face = seed_tf;
        hit.bsp_face = tp->faces[seed_tf].bsp_face_index;
        VectorCopy(tp->faces[seed_tf].normal, hit.normal);
        VectorCopy(wp0, hit.point);

        q2dr_doc_t keep = s_dr.doc;
        int keep_sel = s_dr.selected_layer;
        bool keep_dirty = s_dr.doc.dirty;
        unsigned keep_auto = s_dr.autosave_at_ms;
        q2dr_doc_t work;
        if (!drawing_snapshot_doc_(&work, &s_dr.doc)) {
            Com_Printf("crossfill: out of memory\n");
            drawing_unroll_free_(&sun);
            return;
        }
        drawing_scratch_enter_();
        s_dr.doc = work;

        /* THE CROSS-LAYER STATE: select an EXISTING other layer when asked
         * (`crossfill <ink> <sel> ...`, the PO's case: the layer that already
         * carries an earlier fill), otherwise a fresh empty layer. */
        int want_sel = (Cmd_Argc() > 3) ? atoi(Cmd_Argv(3)) : -1;
        int nl;
        if (want_sel >= 0 && want_sel < s_dr.doc.num_layers) {
            nl = want_sel;
        } else {
            nl = drawing_layer_new_("crossfill");
            if (nl < 0) {
                Com_Printf("crossfill: could not add a layer\n");
                drawing_doc_free_(&s_dr.doc);
                s_dr.doc = keep;
                drawing_scratch_leave_();
                drawing_unroll_free_(&sun);
                return;
            }
        }
        s_dr.selected_layer = nl;
        uint32_t sel_id = s_dr.doc.layers[nl].id;
        int fills_before = 0;
        for (int si = 0; si < s_dr.doc.num_strokes; si++)
            if (s_dr.doc.strokes[si].tool == Q2DR_TOOL_CONTOUR_FILL
                && s_dr.doc.strokes[si].layer_id == sel_id)
                fills_before++;

        drawing_rasterize_();

        /* THE REAL PATH: the same async job the editor click starts (worker
         * solve + prospective raster + main-thread adoption), synchronised by
         * the same barrier.  `crossfill <ink> <sel> <stroke> <editor_open>`
         * lets the run pin the editor state the PO was in. */
        bool keep_open = s_dr.editor_open;
        if (Cmd_Argc() > 5)
            s_dr.editor_open = atoi(Cmd_Argv(5)) != 0;
        bool keep_blink = s_dr.fx_blink_on, keep_deform = s_dr.fx_deform_on;
        bool keep_inner = s_dr.fx_fill_inner;
        if (Cmd_Argc() > 6) {
            int fx = atoi(Cmd_Argv(6));
            s_dr.fx_blink_on   = (fx & 1) != 0;
            s_dr.fx_deform_on  = (fx & 2) != 0;
            s_dr.fx_fill_inner = (fx & 4) != 0;
        }
        /* `crossfill ... <race>`: rebuild the PUBLISHED set on the main
         * thread while the worker builds the job's own set - the exact
         * overlap of the PO's crate crash (editor preview raster during the
         * async fill).  With thread-local ambient state both passes must
         * stay in their own sets; before the fix the main thread followed
         * the worker's retargeted s_pg into the job's pages and died in
         * drawing_blend_texel_. */
        bool race = (Cmd_Argc() > 7) && atoi(Cmd_Argv(7)) != 0;
        if (race)
            s_bd_test_delay_ms = 250;
        int zone_before = s_dr_worker_zone_calls;
        bool began = drawing_contour_begin_(&hit);
        s_bd_test_delay_ms = 0;
        bool race_main_ok = true;
        if (began && race) {
            /* deliberate main-thread Zone churn while the worker runs: if the
             * worker ever reaches Z_Realloc these interleave inside the
             * non-thread-safe Zone (Codex B1) - the counter below must stay
             * zero, this loop is what it must stay zero AGAINST */
            for (int zi = 0; zi < 2000; zi++) {
                void *zp = Z_Malloc(64 + (zi & 127));
                Z_Free(zp);
            }
            drawing_pages_free_();       /* force a FULL main-thread pass */
            race_main_ok = drawing_rasterize_();
        }
        if (began)
            drawing_contour_barrier_();
        int zone_worker = s_dr_worker_zone_calls - zone_before;
        s_dr.editor_open = keep_open;
        s_dr.fx_blink_on = keep_blink;
        s_dr.fx_deform_on = keep_deform;
        s_dr.fx_fill_inner = keep_inner;

        int fills_after = 0;
        for (int si = 0; si < s_dr.doc.num_strokes; si++)
            if (s_dr.doc.strokes[si].tool == Q2DR_TOOL_CONTOUR_FILL
                && s_dr.doc.strokes[si].layer_id == sel_id)
                fills_after++;
        bool committed = began && (fills_after == fills_before + 1);

        Com_Printf("crossfill: async %s, status \"%s\"; fill strokes on the "
                   "selected layer %d -> %d; published pages %d layer(s) "
                   "valid=%d\n",
                   began ? "ran" : "refused to start",
                   s_dr.contour_status ? s_dr.contour_status : "(committed)",
                   fills_before, fills_after,
                   s_pg_pub.layers, (int)s_pg_pub.valid);
        Com_Printf("crossfill: worker zone calls %d (MUST be 0)\n",
                   zone_worker);
        Com_Printf("crossfill RESULT: %s%s\n",
                   (committed && s_pg_pub.valid && race_main_ok
                    && zone_worker == 0)
                       ? "PASS" : "FAIL",
                   race ? " (raced a concurrent main-thread rebuild)" : "");

        drawing_doc_free_(&s_dr.doc);
        drawing_pages_free_();
        s_dr.doc = keep;
        drawing_scratch_leave_();
        s_dr.selected_layer = keep_sel;
        s_dr.doc.dirty = keep_dirty;
        s_dr.autosave_at_ms = keep_auto;
        drawing_undo_clear_();
        drawing_rasterize_();
        drawing_unroll_free_(&sun);
        return;
    }
    if (Cmd_Argc() > 1 && !Q_stricmp(Cmd_Argv(1), "cratefill")) {
        /* THE PO'S CRASH SHAPE, SYNTHESISED: a rectangle drawn on a small
         * free-standing BOX (crate), fill clicked from ANOTHER layer through
         * the real async job.  His autosave never captured the crate strokes
         * (draw -> switch layer -> click within 1.5 s), so the saved document
         * cannot reproduce it; this rebuilds the state on a scratch document.
         * `cratefill [fx_mask] [editor_open]`. */
        const q2px_surface_topology_t *tp =
            Q2PX_SurfaceTopology_Ensure(cl.bsp, "cratefill");
        if (!tp || cls.state != ca_active) {
            Com_Printf("cratefill: no map\n");
            return;
        }
        drawing_raster_barrier_();
        drawing_contour_barrier_();

        /* a crate: a small chart (few faces, tight world box) reachable from
         * a side face */
        int best_tf = -1, best_count = 0;
        float best_ext = 1e9f;
        for (int t = 0; t < tp->num_faces; t++) {
            float nz = tp->faces[t].normal[2];
            if (nz < -0.35f || nz > 0.35f)
                continue;
            q2dr_unroll_t un2;
            if (!drawing_unroll_build_(tp, t, &un2))
                continue;
            if (un2.count >= 3 && un2.count <= 14) {
                float lo_u = 0, hi_u = 0, lo_v = 0, hi_v = 0;
                bool first = true;
                for (int q = 0; q < tp->num_faces; q++) {
                    float bl, bh, cl2, ch;
                    if (!drawing_unroll_face_aabb_(tp, &un2, q, &bl, &bh,
                                                   &cl2, &ch))
                        continue;
                    if (first) {
                        lo_u = bl; hi_u = bh; lo_v = cl2; hi_v = ch;
                        first = false;
                    } else {
                        if (bl < lo_u) lo_u = bl;
                        if (bh > hi_u) hi_u = bh;
                        if (cl2 < lo_v) lo_v = cl2;
                        if (ch > hi_v) hi_v = ch;
                    }
                }
                float ext = (hi_u - lo_u) + (hi_v - lo_v);
                if (!first && ext > 96.0f && ext < 1200.0f && ext < best_ext) {
                    best_ext = ext;
                    best_tf = t;
                    best_count = un2.count;
                }
            }
            drawing_unroll_free_(&un2);
        }
        if (best_tf < 0) {
            Com_Printf("cratefill: no crate-like chart on this map\n");
            return;
        }
        q2dr_unroll_t un;
        if (!drawing_unroll_build_(tp, best_tf, &un)) {
            Com_Printf("cratefill: development failed\n");
            return;
        }
        float b_lo, b_hi, c_lo, c_hi;
        if (!drawing_unroll_face_aabb_(tp, &un, best_tf, &b_lo, &b_hi,
                                       &c_lo, &c_hi)) {
            drawing_unroll_free_(&un);
            Com_Printf("cratefill: seed face has no box\n");
            return;
        }
        float cu = 0.5f * (b_lo + b_hi), cv = 0.5f * (c_lo + c_hi);
        float ru = 0.5f * (b_hi - b_lo), rv = 0.5f * (c_hi - c_lo);
        /* the rectangle leans past the seed face on purpose: the PO's shape
         * ran over the crate's edges onto the neighbouring faces */
        float wu2 = ru * 1.4f, wv2 = rv * 0.6f;

        q2dr_doc_t keep = s_dr.doc;
        int keep_sel = s_dr.selected_layer;
        bool keep_dirty = s_dr.doc.dirty;
        unsigned keep_auto = s_dr.autosave_at_ms;
        drawing_scratch_enter_();
        memset(&s_dr.doc, 0, sizeof(s_dr.doc));
        s_dr.doc.opacity = 1.0f;
        s_dr.doc.next_layer_id = 1;
        s_dr.doc.next_effect_id = 1;
        s_dr.doc.next_region_id = 1;
        s_dr.selected_layer = drawing_layer_new_("outline");
        s_dr.tool = Q2DR_TOOL_BRUSH;
        s_dr.size_wu = 3.0f;

        q2dr_shape_dev_t dev;
        memset(&dev, 0, sizeof(dev));
        dev.topo = tp;
        dev.un = un;                 /* borrow; freed once at the end */
        dev.ok = true;
        dr_shape_dev_focus_(&dev, cu - wu2 - 32.0f, cu + wu2 + 32.0f,
                            cv - wv2 - 32.0f, cv + wv2 + 32.0f);

        float edges[4][4] = {
            { cu - wu2, cv - wv2, cu + wu2, cv - wv2 },
            { cu + wu2, cv - wv2, cu + wu2, cv + wv2 },
            { cu + wu2, cv + wv2, cu - wu2, cv + wv2 },
            { cu - wu2, cv + wv2, cu - wu2, cv - wv2 },
        };
        int laid = 0;
        if (drawing_stroke_begin_()) {
            for (int e = 0; e < 4; e++) {
                for (int i = 0; i <= 24; i++) {
                    float fu2 = edges[e][0]
                              + (edges[e][2] - edges[e][0]) * i / 24.0f;
                    float fv2 = edges[e][1]
                              + (edges[e][3] - edges[e][1]) * i / 24.0f;
                    float au, av;
                    vec3_t wp;
                    int tf2 = dr_shape_dev_resolve_(&dev, fu2, fv2, -1,
                                                    &au, &av, wp);
                    if (tf2 < 0)
                        continue;
                    q2px_topo_rayhit_t h;
                    memset(&h, 0, sizeof(h));
                    h.topo_face = tf2;
                    h.bsp_face = tp->faces[tf2].bsp_face_index;
                    VectorCopy(tp->faces[tf2].normal, h.normal);
                    VectorCopy(wp, h.point);
                    drawing_stroke_point_(&h);
                    laid++;
                }
            }
            drawing_stroke_commit_();
        }

        /* the seed, INSIDE the rectangle */
        float au, av;
        vec3_t seed_wp;
        int seed_tf = dr_shape_dev_resolve_(&dev, cu + 3.0f, cv + 2.0f, -1,
                                            &au, &av, seed_wp);
        dev.un.in = NULL;
        dev.un.rc = dev.un.rs = dev.un.tx = dev.un.ty = NULL;
        dr_shape_dev_free_(&dev);

        /* THE CROSS-LAYER CLICK through the real async job */
        int nl = drawing_layer_new_("fill layer");
        s_dr.selected_layer = nl;
        bool keep_open = s_dr.editor_open;
        bool keep_blink = s_dr.fx_blink_on, keep_deform = s_dr.fx_deform_on;
        bool keep_inner = s_dr.fx_fill_inner;
        s_dr.editor_open = (Cmd_Argc() > 3) ? atoi(Cmd_Argv(3)) != 0 : true;
        if (Cmd_Argc() > 2) {
            int fx = atoi(Cmd_Argv(2));
            s_dr.fx_blink_on   = (fx & 1) != 0;
            s_dr.fx_deform_on  = (fx & 2) != 0;
            s_dr.fx_fill_inner = (fx & 4) != 0;
        }
        drawing_rasterize_();

        bool began = false;
        if (seed_tf >= 0) {
            q2px_topo_rayhit_t seed;
            memset(&seed, 0, sizeof(seed));
            seed.topo_face = seed_tf;
            seed.bsp_face = tp->faces[seed_tf].bsp_face_index;
            VectorCopy(tp->faces[seed_tf].normal, seed.normal);
            VectorCopy(seed_wp, seed.point);
            began = drawing_contour_begin_(&seed);
            if (began)
                drawing_contour_barrier_();
        }
        s_dr.editor_open = keep_open;
        s_dr.fx_blink_on = keep_blink;
        s_dr.fx_deform_on = keep_deform;
        s_dr.fx_fill_inner = keep_inner;

        int fills = 0;
        for (int si = 0; si < s_dr.doc.num_strokes; si++)
            if (s_dr.doc.strokes[si].tool == Q2DR_TOOL_CONTOUR_FILL)
                fills++;
        Com_Printf("cratefill: chart tf=%d count=%d ext=%.0f, rect %d "
                   "anchor(s); async %s, status \"%s\"; fills committed %d; "
                   "published pages %d layer(s) valid=%d\n",
                   best_tf, best_count, best_ext, laid,
                   began ? "ran" : "did not start",
                   s_dr.contour_status ? s_dr.contour_status : "(committed)",
                   fills, s_pg_pub.layers, (int)s_pg_pub.valid);
        Com_Printf("cratefill RESULT: %s\n",
                   (began && fills == 1 && s_pg_pub.valid) ? "PASS" : "FAIL");

        drawing_doc_free_(&s_dr.doc);
        drawing_pages_free_();
        s_dr.doc = keep;
        drawing_scratch_leave_();
        s_dr.selected_layer = keep_sel;
        s_dr.doc.dirty = keep_dirty;
        s_dr.autosave_at_ms = keep_auto;
        drawing_undo_clear_();
        drawing_rasterize_();
        return;
    }
    if (Cmd_Argc() > 1 && !Q_stricmp(Cmd_Argv(1), "contour_probe")) {
        /* READ ONLY.  Ask the solver the question the panel asks, on the
         * document that is already loaded, and print WHY it says no: which
         * layer holds the outline, how many of its anchors the solver can
         * actually use, and what happens at several gap tolerances and several
         * seed points.  "It says not closed" is a symptom; this is the state
         * behind it. */
        const q2px_surface_topology_t *tp =
            Q2PX_SurfaceTopology_Ensure(cl.bsp, "contour probe");
        if (!tp || s_dr.doc.num_layers <= 0) {
            Com_Printf("probe: no topology or no layers\n");
            return;
        }
        int want = (Cmd_Argc() > 2) ? atoi(Cmd_Argv(2)) : -1;
        for (int li = 0; li < s_dr.doc.num_layers; li++) {
            int strokes = 0, anchors = 0;
            for (int si = 0; si < s_dr.doc.num_strokes; si++) {
                if (s_dr.doc.strokes[si].layer_id != s_dr.doc.layers[li].id)
                    continue;
                strokes++;
                anchors += s_dr.doc.strokes[si].num_points;
            }
            Com_Printf("probe: layer %d id %u \"%s\"%s: %d stroke(s), "
                       "%d anchor(s)\n", li, s_dr.doc.layers[li].id,
                       s_dr.doc.layers[li].name,
                       li == s_dr.selected_layer ? " [SELECTED]" : "",
                       strokes, anchors);
        }
        if (want < 0)
            want = s_dr.selected_layer;
        if (want < 0 || want >= s_dr.doc.num_layers) {
            Com_Printf("probe: no layer to probe\n");
            return;
        }
        uint32_t lid = s_dr.doc.layers[want].id;
        /* The seed face: the first anchor of the first stroke of that layer. */
        int seed_tf = -1;
        for (int si = 0; si < s_dr.doc.num_strokes && seed_tf < 0; si++) {
            const q2dr_stroke_t *st = &s_dr.doc.strokes[si];
            if (st->layer_id != lid || st->num_points <= 0)
                continue;
            seed_tf = drawing_topo_face_of_bsp_(tp,
                          s_dr.doc.points[st->first_point].bsp_face);
        }
        if (seed_tf < 0) {
            Com_Printf("probe: that layer has no resolvable anchor\n");
            return;
        }
        q2dr_frame_t fr;
        drawing_frame_of_face_(tp, seed_tf, &fr);
        float plane = DotProduct(fr.o, fr.n);
        double su = 0.0, sv = 0.0;
        int used = 0, unresolved = 0, offplane = 0;
        float off_lo = 0.0f, off_hi = 0.0f;
        float lo_u = 0, hi_u = 0, lo_v = 0, hi_v = 0;
        for (int si = 0; si < s_dr.doc.num_strokes; si++) {
            const q2dr_stroke_t *st = &s_dr.doc.strokes[si];
            if (st->layer_id != lid)
                continue;
            for (int pi = 0; pi < st->num_points; pi++) {
                const q2dr_point_t *a = &s_dr.doc.points[st->first_point + pi];
                vec3_t wp;
                float pu, pv;
                if (!drawing_anchor_world_(tp, a, wp)) { unresolved++; continue; }
                float dd = DotProduct(wp, fr.n) - plane;
                if (fabsf(dd) > Q2DR_CONTOUR_SLAB_WU) {
                    offplane++;
                    if (offplane == 1) { off_lo = dd; off_hi = dd; }
                    else { if (dd < off_lo) off_lo = dd;
                           if (dd > off_hi) off_hi = dd; }
                    continue;
                }
                drawing_frame_project_(&fr, wp, &pu, &pv);
                if (!used) { lo_u = hi_u = pu; lo_v = hi_v = pv; }
                else {
                    if (pu < lo_u) lo_u = pu;
                    if (pu > hi_u) hi_u = pu;
                    if (pv < lo_v) lo_v = pv;
                    if (pv > hi_v) hi_v = pv;
                }
                su += pu; sv += pv; used++;
            }
        }
        Com_Printf("probe: layer %d - %d usable anchor(s), %d unresolved, "
                   "%d off the seed plane (%.1f .. %.1f wu); "
                   "extent %.0f x %.0f wu\n",
                   want, used, unresolved, offplane, off_lo, off_hi,
                   hi_u - lo_u, hi_v - lo_v);
        if (!used)
            return;
        static const float tols[4] = { 0.0f, 3.0f, 6.0f, 12.0f };
        static const float ox[5] = { 0.5f, 0.3f, 0.7f, 0.5f, 0.5f };
        static const float oy[5] = { 0.5f, 0.5f, 0.5f, 0.25f, 0.75f };
        for (int s = 0; s < 5; s++) {
            vec3_t wp;
            q2px_topo_rayhit_t hit;
            drawing_frame_world_(&fr, lo_u + (hi_u - lo_u) * ox[s],
                                 lo_v + (hi_v - lo_v) * oy[s], wp);
            memset(&hit, 0, sizeof(hit));
            hit.topo_face = seed_tf;
            hit.bsp_face = tp->faces[seed_tf].bsp_face_index;
            VectorCopy(tp->faces[seed_tf].normal, hit.normal);
            VectorCopy(wp, hit.point);
            for (int t = 0; t < 4; t++) {
                q2dr_contour_t c;
                unsigned t0 = (unsigned)Sys_Microseconds();
                bool ok = drawing_contour_solve_(tp, &hit, lid, tols[t], &c);
                unsigned us = (unsigned)(Sys_Microseconds() - t0);
                int reach = 0;
                if (ok) {
                    q2dr_unroll_t pun;
                    float p_lo_u = 0, p_hi_u = 0, p_lo_v = 0, p_hi_v = 0;
                    for (int li2 = 0, seen2 = 0; li2 < c.num_loops; li2++)
                        for (int k2 = 0; k2 < c.loops[li2].num_points;
                             k2++, seen2++) {
                            const q2dr_uv_t *uv =
                                &c.pts[c.loops[li2].first_point + k2];
                            if (!seen2) {
                                p_lo_u = p_hi_u = uv->u;
                                p_lo_v = p_hi_v = uv->v;
                            } else {
                                if (uv->u < p_lo_u) p_lo_u = uv->u;
                                if (uv->u > p_hi_u) p_hi_u = uv->u;
                                if (uv->v < p_lo_v) p_lo_v = uv->v;
                                if (uv->v > p_hi_v) p_hi_v = uv->v;
                            }
                        }
                    if (drawing_unroll_build_(tp, seed_tf, &pun)) {
                        reach = drawing_unroll_overlap_count_(tp, &pun,
                                    p_lo_u, p_hi_u, p_lo_v, p_hi_v);
                        drawing_unroll_free_(&pun);
                    }
                }
                Com_Printf("probe: seed %.0f%%/%.0f%% tol %4.1f -> %-24s "
                           "%d loop(s) %d cell(s) %u us; faces reached %d "
                           "on the development\n",
                           ox[s] * 100.0f, oy[s] * 100.0f, tols[t],
                           ok ? "FILLED" : (c.error_en ? c.error_en : "refused"),
                           c.num_loops, c.cells, us, reach);
                drawing_contour_free_(&c);
            }
        }
        return;
    }
    if (Cmd_Argc() > 1 && !Q_stricmp(Cmd_Argv(1), "holes")) {
        /* READ ONLY.  Where can the DEFORMATION reach for ink it will not
         * find?  The animated fetch is confined to the page block of the face
         * the pixel belongs to, so ink displaced across a face boundary is
         * fetched from a block that does not hold it and the pixel comes back
         * empty - a slit in the picture, standing exactly on a BSP seam.
         *
         * The shader's warp is reproduced here texel by texel over one full
         * period, on the CURRENT document, and the escapes are counted. */
        if (!s_pg_pixels || !s_pg_faces || !s_pg_effects) {
            Com_Printf("holes: no pages or no effect table\n");
            return;
        }
        double inked = 0.0, escaped = 0.0, blank = 0.0;
        int faces = 0;
        const int samples = 8;
        for (int f = 0; f < s_pg_num_faces; f++) {
            const r_avfx_drawing_face_t *rec = &s_pg_faces[f];
            if (rec->base_layer < 0 || rec->aux_layer < 0
                || rec->effect_index < 0
                || rec->effect_index >= s_pg_num_effects)
                continue;
            const r_avfx_drawing_effect_t *e = &s_pg_effects[rec->effect_index];
            if (!(e->flags & Q2DR_EFFECT_DEFORM))
                continue;
            faces++;
            float ph = (float)(e->phase_seed & 0xFFFFu) / 65536.0f * 6.2831853f;
            float hz = e->deform_hz > 0.05f ? e->deform_hz : 0.05f;
            for (int iy = 0; iy < rec->tiles_v; iy++)
                for (int ix = 0; ix < rec->tiles_u; ix++) {
                    /* The animated grid belongs to the SURFACE: address it in
                     * absolute tiles, exactly as the shader does. */
                    int gu = rec->origin_u + ix - rec->aux_origin_u;
                    int gv = rec->origin_v + iy - rec->aux_origin_v;
                    if (gu < 0 || gv < 0 || gu >= rec->aux_tiles_u
                        || gv >= rec->aux_tiles_v)
                        continue;
                    int tile = gv * rec->aux_tiles_u + gu;
                    const uint8_t *pg = s_pg_pixels
                        + (size_t)(rec->aux_layer + tile * 2) * Q2DR_PAGE_BYTES;
                    for (int y = 0; y < Q2DR_PAGE_DIM; y++)
                        for (int x = 0; x < Q2DR_PAGE_DIM; x++) {
                            if (!pg[((size_t)y * Q2DR_PAGE_DIM + x) * 4 + 3])
                                continue;
                            inked++;
                            float u = (float)(rec->origin_u + ix) * Q2DR_PAGE_WORLD
                                    + (float)x + 0.5f;
                            float v = (float)(rec->origin_v + iy) * Q2DR_PAGE_WORLD
                                    + (float)y + 0.5f;
                            bool esc = false, bl = false;
                            for (int k = 0; k < samples; k++) {
                                float t = (float)k / (float)samples / hz;
                                float dw = t * e->deform_hz * 6.2831853f + ph;
                                float du = (sinf(dw + v * 0.055f)
                                          + 0.5f * sinf(dw * 1.7f + u * 0.031f))
                                         * e->deform_wu * 0.5f;
                                float dv = (cosf(dw * 1.13f + u * 0.047f)
                                          + 0.5f * cosf(dw * 0.7f + v * 0.029f))
                                         * e->deform_wu * 0.5f;
                                float uw = u + du, vw = v + dv;
                                int t2u = (int)floorf(uw / Q2DR_PAGE_WORLD);
                                int t2v = (int)floorf(vw / Q2DR_PAGE_WORLD);
                                int i2 = t2u - rec->aux_origin_u;
                                int j2 = t2v - rec->aux_origin_v;
                                if (i2 < 0 || j2 < 0 || i2 >= rec->aux_tiles_u
                                    || j2 >= rec->aux_tiles_v) {
                                    esc = true;
                                    continue;
                                }
                                int lx = (int)(uw - (float)t2u * Q2DR_PAGE_WORLD);
                                int ly = (int)(vw - (float)t2v * Q2DR_PAGE_WORLD);
                                lx = lx < 0 ? 0 : (lx > Q2DR_PAGE_DIM - 1
                                                   ? Q2DR_PAGE_DIM - 1 : lx);
                                ly = ly < 0 ? 0 : (ly > Q2DR_PAGE_DIM - 1
                                                   ? Q2DR_PAGE_DIM - 1 : ly);
                                const uint8_t *sp = s_pg_pixels
                                    + (size_t)(rec->aux_layer
                                               + (j2 * rec->aux_tiles_u + i2) * 2)
                                      * Q2DR_PAGE_BYTES;
                                if (!sp[((size_t)ly * Q2DR_PAGE_DIM + lx) * 4 + 3])
                                    bl = true;
                            }
                            if (esc) escaped++;
                            if (bl) blank++;
                        }
                }
        }
        Com_Printf("holes: %d deforming face(s), %.0f inked texel(s); "
                   "%.0f (%.2f%%) reach OUTSIDE their own page block over one "
                   "period; %.0f (%.2f%%) land on an empty texel of it\n",
                   faces, inked, escaped,
                   inked > 0 ? 100.0 * escaped / inked : 0.0, blank,
                   inked > 0 ? 100.0 * blank / inked : 0.0);
        return;
    }
    if (Cmd_Argc() > 1 && !Q_stricmp(Cmd_Argv(1), "animate")) {
        /* `fixture animate [blink|deform|both]` — commit ONE tagged stroke
         * straight ahead and LEAVE it, so two screenshots taken a moment apart
         * can answer the only question that matters: do the pixels move.
         * Every CPU proof in this feature can be green while the framebuffer
         * never changes, which is a failure this project has already paid for. */
        const char *what = (Cmd_Argc() > 2) ? Cmd_Argv(2) : "both";
        s_dr.fx_blink_on  = !Q_stricmp(what, "blink") || !Q_stricmp(what, "both");
        s_dr.fx_deform_on = !Q_stricmp(what, "deform") || !Q_stricmp(what, "both");
        s_dr.fx_active_group = 0;
        s_dr.tool = Q2DR_TOOL_BRUSH;
        drawing_cmd_fixture_paint_();
        /* The planes themselves, not a counter: an aux tile that was allocated
         * but never stamped would present as "animation is on and nothing
         * moves", which is exactly the failure this has to catch. */
        {
            /* Walk the FACE RECORDS, not a layer range: after compaction a
             * face's base block and its animated pair sit next to each other,
             * so "everything after base_layers" is no longer the bundle. */
            double base_a = 0.0, anim_a = 0.0, und_a = 0.0;
            for (int f = 0; f < s_pg_num_faces && s_pg_pixels; f++) {
                const r_avfx_drawing_face_t *rec = &s_pg_faces[f];
                int n = rec->tiles_u * rec->tiles_v;
                if (rec->base_layer < 0)
                    continue;
                for (int t = 0; t < n; t++)
                    for (int i = 0; i < Q2DR_PAGE_DIM * Q2DR_PAGE_DIM; i++)
                        base_a += s_pg_pixels[(size_t)(rec->base_layer + t)
                                              * Q2DR_PAGE_BYTES + i * 4 + 3];
            }
            drawing_aux_alpha_(&anim_a, &und_a);
            Com_Printf("animate: blink %d deform %d groups %d aux tiles %d "
                       "layers %d/%d alpha base %.0f anim %.0f under %.0f\n",
                       s_dr.fx_blink_on, s_dr.fx_deform_on,
                       s_dr.doc.num_effects, s_pg_num_aux,
                       s_pg_base_layers, s_pg_layers, base_a, anim_a, und_a);
        }
        return;
    }

    s_fx_pass = s_fx_fail = 0;
    Com_Printf("--- AVFX surface drawing fixture ---\n");

    /* The fixture measures the STATIC path: it builds its own document and
     * compares byte-for-byte rasters, so it must not inherit a session whose
     * animation preview is on and whose every page carries a bundle.  Saved
     * and restored, like every other piece of live state it touches. */
    const bool fx_keep_preview = s_dr.fx_preview;
    const bool fx_keep_dirty = s_dr.doc.dirty;
    const unsigned fx_keep_autosave = s_dr.autosave_at_ms;
    const bool fx_keep_blink = s_dr.fx_blink_on;
    const bool fx_keep_deform = s_dr.fx_deform_on;
    const uint32_t fx_keep_group = s_dr.fx_active_group;
    s_dr.fx_preview = false;
    s_dr.fx_blink_on = s_dr.fx_deform_on = false;
    s_dr.fx_active_group = 0;
    /* And start from NO pages: a bundle baked by the session would make the
     * first raster a full rebuild and the append assertions would fail for a
     * reason that says nothing about the append path. */
    drawing_pages_free_();

    if (cls.state != ca_active || !cl.bsp) {
        Com_Printf("RESULT: 0 asserted, 1 failed (no active map)\n");
        return;
    }
    if (!drawing_resolve_identity_(&s_dr.id)) {
        Com_Printf("RESULT: 0 asserted, 1 failed (map not identified)\n");
        return;
    }
    topo = Q2PX_SurfaceTopology_Ensure(cl.bsp, "surface drawing fixture");
    if (!topo || topo->num_faces <= 0) {
        Com_Printf("RESULT: 0 asserted, 1 failed (no topology)\n");
        return;
    }

    /* Pick one representative face of each orientation from the REAL map. */
    for (int i = 0; i < topo->num_faces; i++) {
        float nz = topo->faces[i].normal[2];
        /* Take the first candidate of each orientation whose OWN centre is
         * actually reachable from in front of it.  Picking blindly made the
         * probe map-dependent: on q2dm3 the first ceiling face sits behind
         * other geometry, so the ray resolved something else and three
         * assertions failed for a reason that says nothing about picking. */
        if (nz > -0.35f && nz < 0.35f) { if (wall < 0 && fx_face_probe_(topo, i)) wall = i; }
        else if (nz >= 0.35f)          { if (floorf_i < 0 && fx_face_probe_(topo, i)) floorf_i = i; }
        else                           { if (ceil < 0 && fx_face_probe_(topo, i)) ceil = i; }
    }
    fx_(wall >= 0, "the map must contain at least one wall face");
    fx_(floorf_i >= 0, "the map must contain at least one floor face");

    /* --- picking: a ray fired at a face centre from in front must hit THAT
     * face, and the same ray fired from behind must hit nothing.  This is the
     * property the XY helpers cannot satisfy for a wall. --- */
    const int cases[3] = { wall, floorf_i, ceil };
    const char *names[3] = { "wall", "floor", "ceiling" };
    for (int c = 0; c < 3; c++) {
        int fi = cases[c];
        if (fi < 0)
            continue;
        const q2px_topo_face_t *f = &topo->faces[fi];
        vec3_t start, dir, back;
        q2px_topo_rayhit_t hit;

        VectorMA(f->center, 48.0f, f->normal, start);
        VectorNegate(f->normal, dir);
        bool ok = Q2PX_SurfaceTopology_ResolveRayHit(topo, start, dir, 4096.0f,
                                                     NULL, -1.0f, &hit);
        fx_(ok && hit.topo_face == fi,
            va("%s: a ray at the face centre must resolve that exact face", names[c]));
        if (ok) {
            fx_(fabsf(DotProduct(hit.normal, f->normal) - 1.0f) < 1e-3f,
                va("%s: the hit normal must be the face's effective normal", names[c]));
            fx_(fabsf(hit.dist - 48.0f) < 2.0f,
                va("%s: the hit distance must match the ray length", names[c]));
            /* face-local round trip through the canonical basis */
            vec3_t o, T, B, rel, rebuilt;
            float u, v;
            Q2PX_SurfaceTopology_FaceBasis(topo, fi, o, T, B);
            VectorSubtract(hit.point, o, rel);
            u = DotProduct(rel, T);
            v = DotProduct(rel, B);
            VectorCopy(o, rebuilt);
            VectorMA(rebuilt, u, T, rebuilt);
            VectorMA(rebuilt, v, B, rebuilt);
            vec3_t diff;
            VectorSubtract(rebuilt, hit.point, diff);
            fx_(VectorLength(diff) < 0.05f,
                va("%s: (u,v) must round-trip back to the same world point", names[c]));
        }

        /* From behind the plane the face must NOT be hit: a face is never
         * painted from its back side. */
        VectorMA(f->center, -48.0f, f->normal, back);
        VectorCopy(f->normal, dir);
        bool behind = Q2PX_SurfaceTopology_ResolveRayHit(topo, back, dir, 64.0f,
                                                         NULL, -1.0f, &hit);
        fx_(!behind || hit.topo_face != fi,
            va("%s: a back-facing ray must not resolve the face", names[c]));
    }

    /* --- input ownership: the release blocker, asserted against the ENGINE's
     * own grab predicate rather than a copy of it.  While Paint owns the cursor
     * the mouse must be ungrabbed, and an ungrabbed mouse is never drained for
     * deltas at all — that is what freezes the camera for the whole mode
     * instead of only while a button is held. --- */
    {
        bool was_open = s_dr.editor_open;
        q2dr_mode_t was_mode = s_dr.mode;
        bool grab_before = IN_GrabWanted();
        vec3_t ang0, org0;

        VectorCopy(cl.viewangles, ang0);
        VectorCopy(cl.refdef.vieworg, org0);

        if (!was_open)
            drawing_editor_open_();
        fx_(s_dr.editor_open, "the editor must open");
        fx_(s_dr.mode == Q2DR_MODE_PAINT, "opening must enter Paint, never Navigate");
        fx_(CL_AvfxSurfaceDrawing_OwnsMouse(), "Paint must own the mouse");
        fx_(!IN_GrabWanted(),
            "Paint must leave the mouse UNGRABBED: that is the barrier that stops "
            "raw deltas ever reaching yaw/pitch");

        drawing_set_mode_(Q2DR_MODE_NAVIGATE);
        fx_(!CL_AvfxSurfaceDrawing_OwnsMouse(), "Navigate must release mouse ownership");
        /* Only meaningful while the window is actually active: an unfocused
         * window wants no grab at all, and asserting otherwise would make the
         * fixture depend on what has focus rather than on our contract. */
        fx_(cls.active != ACT_ACTIVATED || IN_GrabWanted(),
            "Navigate must re-grab so mlook works normally");
        fx_(!s_dr.painting && !s_stroke_active,
            "Navigate must not leave a stroke in flight");

        drawing_set_mode_(Q2DR_MODE_PAINT);
        fx_(CL_AvfxSurfaceDrawing_OwnsMouse(), "returning to Paint must freeze again");
        fx_(!IN_GrabWanted(), "returning to Paint must un-grab again");
        fx_(s_dr.queued_motion == 0,
            "every transition must leave an EMPTY delta queue - a replayed delta "
            "is exactly the one-frame camera jerk this contract forbids");

        /* The view must not have moved across any of that. */
        fx_(cl.viewangles[0] == ang0[0] && cl.viewangles[1] == ang0[1]
            && cl.viewangles[2] == ang0[2],
            "view angles must be BIT-IDENTICAL across the mode transitions");
        fx_(cl.refdef.vieworg[0] == org0[0] && cl.refdef.vieworg[1] == org0[1]
            && cl.refdef.vieworg[2] == org0[2],
            "view origin must be BIT-IDENTICAL across the mode transitions");

        if (!was_open)
            drawing_editor_close_();
        else
            drawing_set_mode_(was_mode);
        fx_(IN_GrabWanted() == grab_before,
            "closing/mode restore must restore the exact grab decision");
    }

    /* --- document + raster + save/reload determinism --- */
    saved = s_dr.doc;                       /* keep the player's live document */
    drawing_scratch_enter_();
    memset(&s_dr.doc, 0, sizeof(s_dr.doc));
    s_dr.doc.opacity = 1.0f;
    s_dr.doc.next_layer_id = 1;

    if (wall >= 0) {
        const q2px_topo_face_t *f = &topo->faces[wall];
        vec3_t o, T, B, rel;
        float u0, v0;
        Q2PX_SurfaceTopology_FaceBasis(topo, wall, o, T, B);
        VectorSubtract(f->center, o, rel);
        u0 = DotProduct(rel, T);
        v0 = DotProduct(rel, B);

        int li = drawing_layer_new_("fixture");
        fx_(li >= 0, "a layer must be creatable");
        s_dr.selected_layer = li;
        fx_(drawing_stroke_begin_(), "a stroke must start");
        for (int k = 0; k < 8; k++) {
            q2px_topo_rayhit_t h = { .topo_face = wall, .bsp_face = f->bsp_face_index };
            VectorCopy(f->normal, h.normal);
            VectorCopy(o, h.point);
            VectorMA(h.point, u0 + (float)k * 4.0f, T, h.point);
            VectorMA(h.point, v0, B, h.point);
            drawing_stroke_point_(&h);
        }
        /* LIVE PREVIEW: the raster must include the stroke BEFORE the button is
         * released — a line that appears only on commit is the exact complaint
         * this contract exists to prevent. */
        fx_(drawing_rasterize_(), "the IN-FLIGHT stroke must rasterize");
        fx_(s_pg_layers > 0, "preview pages must exist before the stroke commits");
        fx_(s_pg_num_dirty < 0,
            "a full rebuild must demand a FULL gpu update, never a partial one");
        {
            /* Now that pages exist, growing the same stroke must take the
             * APPEND path: bounded work, and a dirty list naming exactly the
             * pages that changed. */
            int full_before = s_pg_full_rebuilds;
            q2px_topo_rayhit_t h2;
            memset(&h2, 0, sizeof(h2));
            h2.topo_face = wall;
            h2.bsp_face  = f->bsp_face_index;
            VectorCopy(f->normal, h2.normal);
            VectorCopy(o, h2.point);
            VectorMA(h2.point, u0 + 6.0f, T, h2.point);
            VectorMA(h2.point, v0, B, h2.point);
            drawing_stroke_point_(&h2);
            fx_(drawing_rasterize_(), "the grown stroke must rasterize");
            fx_(s_pg_full_rebuilds == full_before,
                "extending a stroke must NOT rebuild the whole document");
            fx_(s_pg_num_dirty > 0,
                "an append must name the pages it touched");
            s_dr.doc.num_points--;      /* drop this probe point again */
        }
        uint32_t seq_before = s_pg_preview_seq;
        drawing_stroke_point_(&(q2px_topo_rayhit_t){
            .topo_face = wall, .bsp_face = f->bsp_face_index,
            .normal = { f->normal[0], f->normal[1], f->normal[2] },
            .point = { f->center[0], f->center[1], f->center[2] } });
        fx_(drawing_rasterize_(), "a grown stroke must re-rasterize");
        fx_(s_pg_preview_seq == seq_before + 1,
            "every preview raster must advance the preview sequence");
        /* Drop the extra probe point so the committed stroke stays at 8. */
        s_dr.doc.num_points--;

        drawing_stroke_commit_();
        fx_(s_dr.doc.num_strokes == 1, "the stroke must commit as ONE transaction");
        fx_(s_dr.doc.num_points == 8, "every sampled anchor must be kept");

        fx_(drawing_rasterize_(), "the document must rasterize");
        uint32_t h1 = drawing_raster_hash_();
        fx_(h1 != 0, "the raster must produce pages");
        int layers1 = s_pg_layers;

        /* Undo/redo must be exactly reversible. */
        uint32_t rev_before = s_dr.doc.revision;
        fx_(drawing_undo_(), "undo must succeed");
        fx_(s_dr.doc.num_strokes == 0, "undo must remove the stroke");
        fx_(drawing_redo_(), "redo must succeed");
        fx_(s_dr.doc.num_strokes == 1, "redo must restore the stroke");
        fx_(s_dr.doc.num_points == 8, "redo must restore every anchor");
        fx_(s_dr.doc.revision == rev_before + 2u,
            "undo and redo must each advance the revision exactly once");
        fx_(drawing_rasterize_(), "the restored document must rasterize");
        fx_(drawing_raster_hash_() == h1 && s_pg_layers == layers1,
            "undo+redo must reproduce a BYTE-IDENTICAL raster");

        /* Serialize -> parse -> raster must be byte-identical: this is what
         * makes 'it survives a restart' a fact rather than a hope. */
        size_t len = 0;
        q2dr_editor_state_t fx_ed_in, fx_ed, fx_ed_player;
        /* The player's own brush is RESTORED at the end of this block.  Leaving
         * the probe values behind wrote "Eraser" into the live document, it was
         * autosaved, and every later session opened with an eraser selected —
         * i.e. the player could no longer draw at all.  A test may never leave
         * its fixtures in the player's state. */
        drawing_current_editor_state_(&fx_ed_player);
        /* Distinctive tool state, so a round-trip that silently dropped META
         * cannot pass by coincidence. */
        s_dr.tool = Q2DR_TOOL_ERASER;
        s_dr.shape = Q2DR_SHAPE_CHISEL;
        s_dr.rgba[0] = 17; s_dr.rgba[1] = 200; s_dr.rgba[2] = 99; s_dr.rgba[3] = 255;
        s_dr.size_wu = 9.5f; s_dr.hardness = 0.25f; s_dr.opacity = 0.75f;
        drawing_current_editor_state_(&fx_ed_in);
        unsigned char *bytes = drawing_serialize_(&s_dr.doc, &s_dr.id,
                                                  &fx_ed_in, &len);
        fx_(bytes != NULL && len > Q2DR_HEADER_BYTES, "the document must serialize");
        if (bytes) {
            Q2PROX_CfgSha256Raw(bytes + Q2DR_HEADER_BYTES,
                                len - Q2DR_HEADER_BYTES, bytes + 64);
            q2dr_doc_t back;
            const char *err = drawing_parse_(bytes, len, &s_dr.id, &back, &fx_ed);
            fx_(err == NULL, va("the document must parse back (%s)",
                                err ? err : "ok"));
            if (!err) {
                q2dr_doc_t keep = s_dr.doc;
                s_dr.doc = back;
                fx_(drawing_rasterize_(), "the reloaded document must rasterize");
                fx_(drawing_raster_hash_() == h1 && s_pg_layers == layers1,
                    "save+reload must reproduce a BYTE-IDENTICAL raster");
                /* The counter, not just the pixels: reading it from the wrong
                 * META offset came back as 0x3F800000 (the bit pattern of
                 * 1.0f), and the NEXT layer created after a reload then
                 * collided with an existing one and the whole document was
                 * rejected.  It cost the PO a drawing on 2026-08-04. */
                uint32_t max_id = 0;
                for (int i = 0; i < s_dr.doc.num_layers; i++)
                    if (s_dr.doc.layers[i].id > max_id)
                        max_id = s_dr.doc.layers[i].id;
                fx_(s_dr.doc.next_layer_id > max_id,
                    va("the reloaded id counter must be past every live id "
                       "(next=%u max=%u)",
                       s_dr.doc.next_layer_id, max_id));
                fx_(s_dr.doc.next_layer_id != 0x3F800000u,
                    "the id counter must not be a float bit pattern (wrong "
                    "META field)");
                /* EVERY META field, not only the counter: the file wrote seven
                 * and the parser read one back, so the tool, shape, colour and
                 * brush the player left with were lost on reload. */
                fx_(fx_ed.tool == fx_ed_in.tool && fx_ed.shape == fx_ed_in.shape
                    && fx_ed.rgba[0] == fx_ed_in.rgba[0]
                    && fx_ed.rgba[1] == fx_ed_in.rgba[1]
                    && fx_ed.rgba[2] == fx_ed_in.rgba[2]
                    && fx_ed.rgba[3] == fx_ed_in.rgba[3]
                    && fx_ed.size_wu == fx_ed_in.size_wu
                    && fx_ed.hardness == fx_ed_in.hardness
                    && fx_ed.opacity == fx_ed_in.opacity,
                    "every META editor field must round-trip exactly");
                drawing_doc_free_(&s_dr.doc);
                s_dr.doc = keep;
            }

            /* Colliding layer ids in a CURRENT document are corruption and
             * must fail closed.  The narrow repair exists only inside the v1
             * migration, for this project's own proven defect signature. */
            {
                unsigned char *dup = Z_Malloc(len);
                q2dr_doc_t rep;
                memcpy(dup, bytes, len);
                int lay_off = -1;
                for (size_t o = Q2DR_HEADER_BYTES; o + 8 < len; ) {
                    uint32_t cid = rd_u32_(dup + o), cl = rd_u32_(dup + o + 4);
                    if (cid == (uint32_t)Q2DR_CHUNK_LAYR) { lay_off = (int)(o + 8); break; }
                    o += 8 + cl;
                }
                if (lay_off > 0 && s_dr.doc.num_layers >= 2) {
                    /* second layer record takes the first record's id */
                    uint32_t first_id = rd_u32_(dup + lay_off + 4);
                    uint32_t nlen0 = rd_u32_(dup + lay_off + 4 + 16);
                    int second = lay_off + 4 + 20 + (int)nlen0;
                    wr_u32_(dup + second, first_id);
                    /* re-hash so only the id collision is under test */
                    Q2PROX_CfgSha256Raw(dup + Q2DR_HEADER_BYTES,
                                        len - Q2DR_HEADER_BYTES, dup + 64);
                    const char *e2 = drawing_parse_(dup, len, &s_dr.id, &rep, NULL);
                    fx_(e2 != NULL,
                        "colliding layer ids in a v2 document must fail closed");
                    if (!e2)
                        drawing_doc_free_(&rep);
                }
                Z_Free(dup);
            }

            /* Corruption must fail CLOSED, one class at a time. */
            unsigned char *bad = Z_Malloc(len);
            q2dr_doc_t tmp;
            memcpy(bad, bytes, len); bad[0] ^= 0xFF;
            fx_(drawing_parse_(bad, len, &s_dr.id, &tmp, NULL) != NULL,
                "a corrupt magic must be refused");
            memcpy(bad, bytes, len); bad[4] = 9;
            fx_(drawing_parse_(bad, len, &s_dr.id, &tmp, NULL) != NULL,
                "an unknown version must be refused");
            memcpy(bad, bytes, len); bad[12] = 1;
            fx_(drawing_parse_(bad, len, &s_dr.id, &tmp, NULL) != NULL,
                "an unknown flag bit must be refused");
            memcpy(bad, bytes, len); bad[Q2DR_HEADER_BYTES + 4] ^= 0x5A;
            fx_(drawing_parse_(bad, len, &s_dr.id, &tmp, NULL) != NULL,
                "a payload byte flip must fail the hash");
            /* IDNT: flipping one byte of the stored mod/map identity must be
             * refused even though every count and length still agrees. */
            memcpy(bad, bytes, len);
            {
                int idnt_at = -1;
                for (size_t o = Q2DR_HEADER_BYTES; o + 8 < len; ) {
                    uint32_t cid = rd_u32_(bad + o), cl = rd_u32_(bad + o + 4);
                    if (cid == (uint32_t)Q2DR_CHUNK_IDNT) { idnt_at = (int)(o + 8); break; }
                    o += 8 + cl;
                }
                fx_(idnt_at > 0, "a v2 document must carry its identity chunk");
                if (idnt_at > 0) {
                    bad[idnt_at + 4] ^= 0x20;      /* first byte of the mod id */
                    Q2PROX_CfgSha256Raw(bad + Q2DR_HEADER_BYTES,
                                        len - Q2DR_HEADER_BYTES, bad + 64);
                    fx_(drawing_parse_(bad, len, &s_dr.id, &tmp, NULL) != NULL,
                        "a document naming another mod must be refused");
                }
            }
            memcpy(bad, bytes, len); bad[24] ^= 0x01;
            fx_(drawing_parse_(bad, len, &s_dr.id, &tmp, NULL) != NULL,
                "a foreign BSP checksum must be refused");
            memcpy(bad, bytes, len);
            fx_(drawing_parse_(bad, len - 1, &s_dr.id, &tmp, NULL) != NULL,
                "a truncated file must be refused");
            Z_Free(bad);

            /* --- v3: effect groups and canonical contour regions ---------
             * The whole point of the schema is that a tagged stroke keeps its
             * group and a filled contour keeps its GEOMETRY across a save, and
             * that every way of lying about either one is refused.  The cases
             * below therefore build a real v3 document and then attack exactly
             * one field at a time, re-hashing each time so the payload hash
             * never absorbs the failure being tested. */
            if (s_dr.doc.num_strokes > 0 && s_dr.doc.num_points > 0) {
                q2dr_doc_t v3;
                if (drawing_snapshot_doc_(&v3, &s_dr.doc)) {
                    const int face0 = s_dr.doc.points[0].bsp_face;
                    bool built = drawing_doc_reserve_effects_(&v3, 1)
                              && drawing_doc_reserve_regions_(&v3, 1)
                              && drawing_doc_reserve_loops_(&v3, 2)
                              && drawing_doc_reserve_region_points_(&v3, 8)
                              && drawing_doc_reserve_strokes_(&v3, v3.num_strokes + 1);
                    if (built) {
                        q2dr_effect_t *e = &v3.effects[0];
                        e->id = 7; e->flags = Q2DR_EFFECT_BLINK | Q2DR_EFFECT_DEFORM;
                        e->blink_hz = 1.25f; e->blink_depth = 0.6f;
                        e->deform_hz = 0.8f; e->deform_wu = 2.0f;
                        e->phase_seed = 0xA5A5A5A5u;
                        v3.num_effects = 1;
                        v3.next_effect_id = 8;

                        /* outer square with a triangular hole */
                        static const float ou[4] = { -8, 8, 8, -8 };
                        static const float ov[4] = { -8, -8, 8, 8 };
                        static const float hu[3] = { -2, 2, 0 };
                        static const float hv[3] = { -2, -2, 2 };
                        for (int i = 0; i < 4; i++) {
                            v3.region_points[i].u = ou[i];
                            v3.region_points[i].v = ov[i];
                        }
                        for (int i = 0; i < 3; i++) {
                            v3.region_points[4 + i].u = hu[i];
                            v3.region_points[4 + i].v = hv[i];
                        }
                        v3.num_region_points = 7;
                        v3.loops[0].first_point = 0; v3.loops[0].num_points = 4;
                        v3.loops[0].is_hole = 0;
                        v3.loops[1].first_point = 4; v3.loops[1].num_points = 3;
                        v3.loops[1].is_hole = 1;
                        v3.num_loops = 2;
                        v3.regions[0].id = 11;
                        v3.regions[0].bsp_face = face0;
                        v3.regions[0].first_loop = 0;
                        v3.regions[0].num_loops = 2;
                        v3.num_regions = 1;
                        v3.next_region_id = 12;

                        v3.strokes[0].effect_group = 7;
                        v3.strokes[v3.num_strokes] = v3.strokes[0];
                        v3.strokes[v3.num_strokes].tool = Q2DR_TOOL_CONTOUR_FILL;
                        v3.strokes[v3.num_strokes].effect_group = 7;
                        v3.strokes[v3.num_strokes].region_id = 11;
                        v3.num_strokes++;

                        size_t vlen = 0;
                        unsigned char *vb = drawing_serialize_(&v3, &s_dr.id,
                                                              &fx_ed_in, &vlen);
                        fx_(vb != NULL, "a v3 document must serialize");
                        if (vb) {
                            fx_rehash_(vb, vlen);
                            fx_(rd_u32_(vb + 4) == Q2DR_VERSION,
                                "a save must declare version 3");
                            q2dr_doc_t rt;
                            const char *e3 = drawing_parse_(vb, vlen, &s_dr.id,
                                                            &rt, NULL);
                            fx_(e3 == NULL, va("a v3 document must parse back (%s)",
                                               e3 ? e3 : "ok"));
                            if (!e3) {
                                fx_(rt.num_effects == 1 && rt.effects[0].id == 7
                                    && rt.effects[0].flags == (Q2DR_EFFECT_BLINK
                                                             | Q2DR_EFFECT_DEFORM)
                                    && rt.effects[0].blink_hz == 1.25f
                                    && rt.effects[0].blink_depth == 0.6f
                                    && rt.effects[0].deform_hz == 0.8f
                                    && rt.effects[0].deform_wu == 2.0f
                                    && rt.effects[0].phase_seed == 0xA5A5A5A5u,
                                    "every effect field must round-trip exactly");
                                fx_(rt.num_regions == 1 && rt.regions[0].id == 11
                                    && rt.regions[0].bsp_face == face0
                                    && rt.num_loops == 2 && rt.num_region_points == 7
                                    && rt.loops[0].is_hole == 0
                                    && rt.loops[1].is_hole == 1
                                    && rt.region_points[0].u == -8.0f
                                    && rt.region_points[6].v == 2.0f,
                                    "region geometry must round-trip exactly");
                                fx_(rt.strokes[0].effect_group == 7
                                    && rt.strokes[0].region_id == 0
                                    && rt.strokes[rt.num_strokes - 1].region_id == 11
                                    && rt.strokes[rt.num_strokes - 1].tool
                                       == Q2DR_TOOL_CONTOUR_FILL,
                                    "stroke tags must round-trip exactly");
                                fx_(rt.next_effect_id > 7 && rt.next_region_id > 11,
                                    "the v3 id counters must be derived past every "
                                    "live id");
                                drawing_doc_free_(&rt);
                            }

                            const int ef_at = fx_chunk_at_(vb, vlen, Q2DR_CHUNK_EFCT);
                            const int rg_at = fx_chunk_at_(vb, vlen, Q2DR_CHUNK_REGN);
                            const int st_at = fx_chunk_at_(vb, vlen, Q2DR_CHUNK_STRK);
                            fx_(ef_at > 0 && rg_at > 0 && st_at > 0,
                                "a v3 document must carry EFCT, REGN and STRK");

                            unsigned char *vbad = Z_Malloc(vlen);
                            q2dr_doc_t junk;

#define FX_V3_(SETUP, WHAT)                                                   \
                            do {                                              \
                                memcpy(vbad, vb, vlen);                       \
                                SETUP;                                        \
                                fx_rehash_(vbad, vlen);                       \
                                const char *er = drawing_parse_(vbad, vlen,   \
                                                    &s_dr.id, &junk, NULL);   \
                                fx_(er != NULL, WHAT);                        \
                                if (!er) drawing_doc_free_(&junk);            \
                            } while (0)

                            if (ef_at > 0 && rg_at > 0 && st_at > 0) {
                                const int e0 = ef_at + 4;      /* first effect */
                                const int r0 = rg_at + 12;     /* first region */
                                const int l0 = r0 + 16;        /* first loop */
                                const int s0 = st_at + 4;      /* first stroke */
                                const int s1 = s0 + 44 * (v3.num_strokes - 1);

                                /* KNOWN|unknown, not unknown alone: a bare
                                 * unknown bit would also be caught by the
                                 * empty-group rule, and the case would then
                                 * pass without ever exercising its own check. */
                                FX_V3_(wr_u32_(vbad + e0 + 4,
                                               Q2DR_EFFECT_KNOWN_MASK | 0x40u),
                                    "an unknown effect flag must be refused, not "
                                    "silently drawn static");
                                FX_V3_(wr_u32_(vbad + e0 + 4, 0u),
                                    "an effect group with no effects must be refused");
                                /* Nothing may reference the group either, or
                                 * the orphan rule would refuse the document
                                 * before the id rule was ever consulted. */
                                FX_V3_((wr_u32_(vbad + e0 + 0, 0u),
                                        wr_u32_(vbad + s0 + 36, 0u),
                                        wr_u32_(vbad + s1 + 36, 0u)),
                                    "effect id 0 must be refused: 0 is the static "
                                    "sentinel");
                                FX_V3_(wr_f32_(vbad + e0 + 8, 99.0f),
                                    "a blink speed outside the documented range must "
                                    "be refused");
                                FX_V3_(wr_f32_(vbad + e0 + 20, 500.0f),
                                    "a deformation strength outside the range must be "
                                    "refused");
                                FX_V3_(wr_u32_(vbad + s0 + 36, 4242u),
                                    "a stroke naming a missing effect group must be "
                                    "refused");
                                FX_V3_(wr_u32_(vbad + s1 + 40, 4242u),
                                    "a stroke naming a missing region must be refused");
                                FX_V3_(wr_u32_(vbad + s1 + 40, 0u),
                                    "a contour stroke with no region must be refused");
                                FX_V3_(wr_u32_(vbad + s0 + 40, 11u),
                                    "a brush stroke owning a contour region must be "
                                    "refused");
                                FX_V3_(wr_u32_(vbad + l0 + 8, 1u),
                                    "a region whose first loop is a hole must be "
                                    "refused");
                                FX_V3_(wr_u32_(vbad + l0 + 4, 2u),
                                    "a loop of fewer than three vertices must be "
                                    "refused");
                                FX_V3_(wr_u32_(vbad + r0 + 4, (uint32_t)s_dr.id.face_count),
                                    "a region on a face outside this BSP must be "
                                    "refused");
                                FX_V3_(wr_u32_(vbad + 96, 2u),
                                    "a header effect count disagreeing with EFCT must "
                                    "be refused");
                                FX_V3_(wr_u32_(vbad + 104, 3u),
                                    "a header loop count disagreeing with REGN must be "
                                    "refused");
                                FX_V3_(vbad[112] = 1,
                                    "a non-zero reserved header byte must be refused");
                                FX_V3_(wr_u32_(vbad + 4, Q2DR_VERSION_V2),
                                    "a v2 header over a v3 body must be refused");
                                FX_V3_(wr_f32_(vbad + fx_chunk_at_(vbad, vlen,
                                               Q2DR_CHUNK_META) + 32, 0.0f),
                                    "a stored blink slider outside its range must be "
                                    "refused");
                            }
#undef FX_V3_
                            Z_Free(vbad);
                            free(vb);
                        }
                    }
                    drawing_doc_free_(&v3);
                }
            }

            /* A v2 document already on disk must still load, land STATIC and
             * produce the SAME PIXELS.  Every drawing the PO has saved so far
             * is a v2 file, so this is the promise, not a formality. */
            {
                size_t olen = 0;
                unsigned char *old = fx_downgrade_to_v2_(bytes, len, &olen);
                q2dr_doc_t mig;
                q2dr_editor_state_t mig_ed;
                const char *em = drawing_parse_(old, olen, &s_dr.id, &mig, &mig_ed);
                fx_(em == NULL, va("a v2 document must still load (%s)",
                                   em ? em : "ok"));
                if (!em) {
                    bool all_static = mig.num_effects == 0 && mig.num_regions == 0
                                   && mig.num_loops == 0 && mig.num_region_points == 0;
                    for (int i = 0; i < mig.num_strokes && all_static; i++)
                        if (mig.strokes[i].effect_group || mig.strokes[i].region_id)
                            all_static = false;
                    fx_(all_static,
                        "a v2 document must migrate to effect group 0 with no regions");
                    fx_(mig.num_strokes == s_dr.doc.num_strokes
                        && mig.num_points == s_dr.doc.num_points
                        && mig.num_layers == s_dr.doc.num_layers,
                        "a v2 document must keep every record it had");
                    fx_(mig_ed.blink_hz == Q2DR_BLINK_HZ_DEFAULT
                        && mig_ed.gap_tol_wu == Q2DR_GAP_TOL_DEFAULT,
                        "a v2 document must hand the editor the documented "
                        "slider defaults");
                    q2dr_doc_t keep2 = s_dr.doc;
                    s_dr.doc = mig;
                    fx_(drawing_rasterize_(), "a migrated v2 document must rasterize");
                    fx_(drawing_raster_hash_() == h1 && s_pg_layers == layers1,
                        "a migrated v2 document must produce BYTE-IDENTICAL pixels");
                    drawing_doc_free_(&s_dr.doc);
                    s_dr.doc = keep2;
                }
                /* And a v2 header pasted over v3 records must still be refused:
                 * the migration path is not a way in for a lying header. */
                {
                    q2dr_doc_t junk2;
                    unsigned char *lie = Z_Malloc(len);
                    memcpy(lie, bytes, len);
                    wr_u32_(lie + 4, Q2DR_VERSION_V2);
                    fx_rehash_(lie, len);
                    const char *el = drawing_parse_(lie, len, &s_dr.id, &junk2, NULL);
                    fx_(el != NULL,
                        "a v2 header over v3 records must be refused");
                    if (!el) drawing_doc_free_(&junk2);
                    Z_Free(lie);
                }
                Z_Free(old);
            }

            /* --- Contour Fill against the reference shapes ---------------
             * On the ROOMIEST eligible face of the real map: a shape drawn on
             * a 20-unit wall is thinner than the brush that draws it, and the
             * solver would then be judged on the map instead of on the rule. */
            {
                int best = wall;
                float best_fit = 0.0f;
                for (int i = 0; i < topo->num_faces; i++) {
                    float u0, v0, u1, v1;
                    if (!Q2PX_SurfaceTopology_FaceExtentUV(topo, i, &u0, &v0,
                                                           &u1, &v1))
                        continue;
                    float m = min(u1 - u0, v1 - v0);
                    if (m > best_fit && fx_face_probe_(topo, i)) {
                        best_fit = m;
                        best = i;
                    }
                }
                if (best >= 0)
                    drawing_fixture_contour_(topo, best);
            }

            /* --- the effect-group state machine (TZ 3) -------------------
             * The checkboxes describe what FUTURE content receives.  Every rule
             * below is about the moment of commit, so each case commits a real
             * stroke through the real path and then reads the document back. */
            {
                const bool k_blink  = s_dr.fx_blink_on;
                const bool k_deform = s_dr.fx_deform_on;
                const uint32_t k_grp = s_dr.fx_active_group;
                const float k_hz = s_dr.fx_blink_hz;
                const uint8_t k_tool = s_dr.tool;

                s_dr.fx_blink_on = s_dr.fx_deform_on = false;
                s_dr.fx_active_group = 0;
                s_dr.tool = Q2DR_TOOL_BRUSH;

                int base = s_dr.doc.num_strokes;
                fx_(fx_commit_stroke_(topo, wall), "a static stroke must commit");
                fx_(s_dr.doc.num_strokes == base + 1
                    && s_dr.doc.strokes[base].effect_group == 0,
                    "with both checkboxes clear a stroke must be STATIC");
                fx_(s_dr.doc.num_effects == 0,
                    "a static document must not grow an effect table");

                /* Enabling creates NOTHING until something is drawn. */
                s_dr.fx_blink_on = true;
                drawing_fx_flags_changed_();
                fx_(s_dr.doc.num_effects == 0,
                    "ticking a checkbox alone must not create a group: an "
                    "enable that never drew anything must not reach the file");

                fx_(fx_commit_stroke_(topo, wall), "a blinking stroke must commit");
                uint32_t g1 = s_dr.doc.strokes[base + 1].effect_group;
                fx_(g1 != 0 && s_dr.doc.num_effects == 1
                    && s_dr.doc.effects[0].id == g1
                    && s_dr.doc.effects[0].flags == Q2DR_EFFECT_BLINK,
                    "the first commit after an enable must open ONE group with "
                    "exactly the enabled effect");
                fx_(s_dr.doc.effects[0].phase_seed != 0,
                    "a group must carry a deterministic non-zero phase seed");

                fx_(fx_commit_stroke_(topo, wall), "a second stroke must commit");
                fx_(s_dr.doc.strokes[base + 2].effect_group == g1,
                    "content drawn while the flags are unchanged shares ONE "
                    "group, so a multi-stroke arrow blinks as one object");

                /* Tuning after the first commit moves the whole object. */
                s_dr.fx_blink_hz = 3.5f;
                drawing_fx_params_changed_();
                fx_(s_dr.doc.effects[0].blink_hz == 3.5f
                    && s_dr.doc.strokes[base + 1].effect_group == g1
                    && s_dr.doc.strokes[base + 2].effect_group == g1,
                    "a slider after the first commit must tune the OPEN group "
                    "and keep its committed members");

                /* A FLAG change closes it; the committed arrow keeps its own. */
                s_dr.fx_deform_on = true;
                drawing_fx_flags_changed_();
                fx_(fx_commit_stroke_(topo, wall), "a combined stroke must commit");
                uint32_t g2 = s_dr.doc.strokes[base + 3].effect_group;
                fx_(g2 != 0 && g2 != g1,
                    "changing a flag must open a NEW group, never retag content "
                    "that is already committed");
                fx_(s_dr.doc.effects[0].flags == Q2DR_EFFECT_BLINK,
                    "the closed group must keep exactly the flags it was "
                    "committed with");
                {
                    int i2 = -1;
                    for (int i = 0; i < s_dr.doc.num_effects; i++)
                        if (s_dr.doc.effects[i].id == g2) i2 = i;
                    fx_(i2 >= 0 && s_dr.doc.effects[i2].flags
                        == (Q2DR_EFFECT_BLINK | Q2DR_EFFECT_DEFORM),
                        "blink and deformation must be combinable on one group");
                }

                /* The eraser is never animated. */
                s_dr.tool = Q2DR_TOOL_ERASER;
                fx_(fx_commit_stroke_(topo, wall), "an eraser stroke must commit");
                fx_(s_dr.doc.strokes[s_dr.doc.num_strokes - 1].effect_group == 0,
                    "the eraser is never tagged: it removes accumulated "
                    "coverage and has no ink of its own to animate");
                s_dr.tool = Q2DR_TOOL_BRUSH;

                /* Clearing both makes later content static again. */
                s_dr.fx_blink_on = s_dr.fx_deform_on = false;
                drawing_fx_flags_changed_();
                fx_(fx_commit_stroke_(topo, wall), "a static stroke must commit");
                fx_(s_dr.doc.strokes[s_dr.doc.num_strokes - 1].effect_group == 0,
                    "clearing both checkboxes must close the group");

                /* Re-enabling never revives the old arrow's group. */
                s_dr.fx_blink_on = true;
                drawing_fx_flags_changed_();
                fx_(fx_commit_stroke_(topo, wall), "a re-enabled stroke must commit");
                uint32_t g3 = s_dr.doc.strokes[s_dr.doc.num_strokes - 1].effect_group;
                fx_(g3 != 0 && g3 != g1 && g3 != g2,
                    "re-enabling must create another group rather than silently "
                    "modifying the arrow drawn earlier");

                /* Reopening the editor must never resume animating.  Both
                 * directions, or a rule that simply forced them ON would pass
                 * the half of the test that only checks ON. */
                {
                    q2dr_editor_state_t probe;
                    drawing_current_editor_state_(&probe);
                    s_dr.fx_blink_on = s_dr.fx_deform_on = false;
                    drawing_adopt_editor_state_(&probe);
                    bool stayed_off = !s_dr.fx_blink_on && !s_dr.fx_deform_on;
                    s_dr.fx_blink_on = s_dr.fx_deform_on = true;
                    drawing_adopt_editor_state_(&probe);
                    fx_(stayed_off && s_dr.fx_blink_on && s_dr.fx_deform_on,
                        "adopting a document must not touch the switches in "
                        "either direction: the document has no such field");
                    fx_(s_dr.fx_blink_hz == probe.blink_hz
                        && s_dr.fx_gap_tol_wu == probe.gap_tol_wu,
                        "the slider POSITIONS are what a document restores");
                }

                /* TWO GROUPS ON ONE FACE MUST MOVE TOGETHER.
                 *
                 * The animated plane holds every tagged stroke of a tile; only
                 * the owner decides the parameters.  When it held just the
                 * owner's group, the rest stayed in the static underlay and a
                 * deforming picture tore along the seams - the PO's flag came
                 * apart into slits (2026-08-05). */
                {
                    const bool keep_prev = s_dr.fx_preview;
                    /* A CLEAN document with nothing but two tagged strokes in
                     * different groups: any untagged ink belongs in the
                     * underlay by design and would mask the thing under test.
                     * The scratch document is swapped out whole and put back
                     * afterwards, exactly like the fixture does around the
                     * player's own. */
                    q2dr_doc_t two_keep = s_dr.doc;
                    int two_layer_keep = s_dr.selected_layer;
                    drawing_scratch_enter_();
    memset(&s_dr.doc, 0, sizeof(s_dr.doc));
                    s_dr.doc.opacity = 1.0f;
                    s_dr.doc.next_layer_id = 1;
                    s_dr.doc.next_effect_id = 1;
                    s_dr.doc.next_region_id = 1;
                    s_dr.selected_layer = drawing_layer_new_("two groups");
                    s_dr.fx_blink_on = true;
                    s_dr.fx_deform_on = false;
                    s_dr.fx_active_group = 0;
                    drawing_fx_flags_changed_();
                    fx_commit_stroke_(topo, wall);
                    s_dr.fx_deform_on = true;        /* a different group */
                    drawing_fx_flags_changed_();
                    fx_commit_stroke_(topo, wall);
                    s_dr.fx_preview = true;          /* build the bundle now */
                    drawing_pages_free_();
                    if (drawing_rasterize_() && s_pg_pixels && s_pg_num_aux > 0) {
                        double anim_a = 0.0, und_a = 0.0;
                        drawing_aux_alpha_(&anim_a, &und_a);
                        fx_(anim_a > 0.0 && und_a <= anim_a * 0.02,
                            va("every tagged group on a face must share the "
                               "animated plane (animated %.0f, underlay %.0f)",
                               anim_a, und_a));
                    }
                    s_dr.fx_preview = keep_prev;
                    drawing_doc_free_(&s_dr.doc);
                    drawing_pages_free_();
                    s_dr.doc = two_keep;
                    drawing_scratch_leave_();
                    s_dr.selected_layer = two_layer_keep;
                    drawing_rasterize_();
                }

                /* A SLOW REBUILD DOES NOT STOP THE GAME.
                 *
                 * A full pass on the PO's q2dm1 document measured 845.9 ms,
                 * and with the editor open it ran on the client thread - that
                 * is the freeze he reported.  The condition the fixture forces
                 * is the MEASURED cost of the last pass; everything after it
                 * is the real path. */
                {
                    unsigned keep_cost = s_pg_last_full_us;
                    bool keep_open = s_dr.editor_open;
                    /* What the RENDERER holds, not what the client counts:
                     * the client's own count is exactly the thing the hand-off
                     * zeroes, so asserting on it would prove nothing. */
                    int before_pages = R_AvfxSurfaceDrawing_ResidentLayers();

                    s_dr.editor_open = true;          /* as the player has it */
                    s_pg_last_full_us = Q2DR_BG_REBUILD_US * 2;
                    /* the PUBLISHED instance, explicitly: the ambient
                     * target belongs to the job while it runs */
                    uint8_t *pix_before = s_pg_pub.pixels;
                    bool started = drawing_raster_background_();
                    fx_(started,
                        "a rebuild that measured slower than the threshold goes "
                        "to the worker even with the editor open");
                    if (started) {
                        fx_(s_raster_job != NULL
                            && s_pg_pub.pixels == pix_before,
                            "the job builds its OWN set; the published one is "
                            "untouched while it runs");
                        fx_(s_raster_job->has_snap,
                            "and it reads a SNAPSHOT: the player keeps editing "
                            "while it runs");
                        fx_(R_AvfxSurfaceDrawing_ResidentLayers() == before_pages,
                            va("the drawing stays on the wall for the length of "
                               "the rebuild (%d -> %d page(s))", before_pages,
                               R_AvfxSurfaceDrawing_ResidentLayers()));
                        drawing_raster_barrier_();
                        fx_(s_raster_job == NULL,
                            "the barrier retires the build it waited for");
                        fx_(s_pg_pixels != NULL && s_pg_layers > 0,
                            "and the new page set is the one that survives");
                    }
                    /* A STALE BUILD IS NEVER SHOWN.  Hold the job in
                     * flight, move the document on under it, and the
                     * renderer must keep the old picture until a FRESH
                     * build lands - not even one frame of the stale set
                     * (Codex blocker 4's behavioural case). */
                    {
                        uint32_t pub_rev_before = s_pg_pub.revision;
                        s_dr.editor_open = true;
                        s_pg_last_full_us = Q2DR_BG_REBUILD_US * 2;
                        s_bd_test_delay_ms = 200;
                        bool st3 = drawing_raster_background_();
                        s_bd_test_delay_ms = 0;
                        fx_(st3, "the held rebuild starts");
                        if (st3) {
                            uint32_t stale_rev = s_raster_job->revision;
                            s_dr.doc.revision++;      /* the player edits */
                            drawing_raster_barrier_();
                            fx_(s_raster_job == NULL,
                                "the held build is joined and retired");
                            fx_(s_pg_pub.revision == pub_rev_before,
                                va("a stale build is FREED, never adopted: "
                                   "published revision %u stayed, stale was "
                                   "%u", s_pg_pub.revision, stale_rev));
                            fx_(R_AvfxSurfaceDrawing_ResidentRevision()
                                    != s_dr.doc.revision,
                                "and the renderer never saw the moved-on "
                                "revision from that job");
                            drawing_rasterize_();     /* the FRESH build */
                            fx_(s_pg_revision == s_dr.doc.revision,
                                "the next build lands with the new revision");
                        }
                    }

                    /* THE COMMIT SEAM IS BOUNDED.  The async fill above
                     * committed by apply+adopt; the TZ stall budget is
                     * 8 ms and there is no raster left in it. */
                    fx_(s_contour_commit_us < 8000,
                        va("the contour commit seam does no raster: "
                           "%u us (budget 8000)", s_contour_commit_us));

                    /* AND THE SEQUENCE THAT CRASHED: clear the layer, then
                     * start drawing while the rebuild is still running.  The
                     * in-flight stroke is MAIN-THREAD state - its record sits
                     * one past num_strokes - and a worker that trusted it read
                     * strokes[0] of a document that had just been emptied
                     * (PO crash report 63, 2026-08-06). */
                    {
                        int keep_n = s_dr.doc.num_strokes;
                        int keep_p = s_dr.doc.num_points;
                        s_dr.editor_open = true;
                        s_pg_last_full_us = Q2DR_BG_REBUILD_US * 2;
                        s_dr.doc.num_strokes = 0;      /* as "Очистить слой" does */
                        s_dr.doc.num_points = 0;
                        s_dr.doc.revision++;
                        bool started2 = drawing_raster_background_();
                        fx_(started2, "a rebuild starts after the layer is cleared");
                        if (started2) {
                            bool began = drawing_stroke_begin_();
                            fx_(began, "a stroke may begin while a rebuild runs");
                            /* and it GROWS: the snapshot the worker reads is
                             * older and shorter than the live document, so an
                             * index taken from the live one walks off it. */
                            for (int k = 0; began && k < 3; k++) {
                                q2px_topo_rayhit_t h;
                                memset(&h, 0, sizeof(h));
                                h.topo_face = wall;
                                h.bsp_face = topo->faces[wall].bsp_face_index;
                                VectorCopy(topo->faces[wall].normal, h.normal);
                                VectorCopy(topo->faces[wall].center, h.point);
                                h.point[0] += (float)k;
                                drawing_stroke_point_(&h);
                            }
                            drawing_raster_barrier_();
                            fx_(!drawing_raster_in_flight_(),
                                "and the rebuild lands instead of dying on the "
                                "main thread's in-flight stroke");
                            if (began)
                                drawing_stroke_cancel_();
                        }
                        s_dr.doc.num_strokes = keep_n;
                        s_dr.doc.num_points = keep_p;
                        s_pg_last_full_us = keep_cost;
                        s_dr.editor_open = keep_open;
                        drawing_rasterize_();
                    }
                    s_pg_last_full_us = keep_cost;
                    s_dr.editor_open = keep_open;
                    drawing_rasterize_();
                }

                /* ONE SURFACE, ONE CLOCK.
                 *
                 * The deformation is evaluated in canonical in-plane units that
                 * every face of a coplanar group shares.  A painted face left
                 * outside the group's clock stands still while its neighbours
                 * move, and the picture opens a slit along their shared edge -
                 * measured on the PO's own flag as 18 of 19 faces animated
                 * (2026-08-05). */
                {
                    int multi = -1;
                    for (int i = 0; i < topo->num_faces && multi < 0; i++) {
                        int n = Q2PX_SurfaceTopology_GroupFaceCount(topo, i);
                        float u0, v0, u1, v1;
                        if (n < 2 || n > 8)
                            continue;      /* bounded: the pour covers them all */
                        if (!Q2PX_SurfaceTopology_FaceExtentUV(topo, i, &u0, &v0,
                                                               &u1, &v1))
                            continue;
                        if (u1 - u0 > 384.0f || v1 - v0 > 384.0f)
                            continue;      /* keep the case inside the budget */
                        if (fx_face_probe_(topo, i))
                            multi = i;
                    }
                    if (multi < 0) {
                        Com_Printf("  note: this map has no small multi-face "
                                   "surface; the seam case did not run\n");
                    } else {
                        const bool keep_prev = s_dr.fx_preview;
                        const float keep_hard = s_dr.hardness;
                        q2dr_doc_t seam_keep = s_dr.doc;
                        int seam_layer_keep = s_dr.selected_layer;
                        drawing_scratch_enter_();
    memset(&s_dr.doc, 0, sizeof(s_dr.doc));
                        s_dr.doc.opacity = 1.0f;
                        s_dr.doc.next_layer_id = 1;
                        s_dr.doc.next_effect_id = 1;
                        s_dr.doc.next_region_id = 1;
                        s_dr.selected_layer = drawing_layer_new_("one surface");
                        /* An UNTAGGED pour over the whole surface first: every
                         * face of it is painted and none carries a tag of its
                         * own - the shape of the reported failure. */
                        s_dr.fx_blink_on = s_dr.fx_deform_on = false;
                        s_dr.fx_active_group = 0;
                        drawing_fx_flags_changed_();
                        s_dr.tool = Q2DR_TOOL_FILL;
                        s_dr.hardness = 0.5f;
                        if (drawing_stroke_begin_()) {
                            q2px_topo_rayhit_t h;
                            memset(&h, 0, sizeof(h));
                            h.topo_face = multi;
                            h.bsp_face  = topo->faces[multi].bsp_face_index;
                            VectorCopy(topo->faces[multi].normal, h.normal);
                            VectorCopy(topo->faces[multi].center, h.point);
                            s_dr.doc.strokes[s_stroke_index].tool = Q2DR_TOOL_FILL;
                            drawing_stroke_point_(&h);
                            drawing_fill_commit_();
                        }
                        /* Then ONE tagged stroke, on ONE face of it. */
                        s_dr.tool = Q2DR_TOOL_BRUSH;
                        s_dr.fx_deform_on = true;
                        drawing_fx_flags_changed_();
                        fx_commit_stroke_(topo, multi);
                        s_dr.fx_preview = true;
                        drawing_pages_free_();
                        if (drawing_rasterize_()) {
                            int painted = 0, animated = 0, surf = 0;
                            int mixed = 0, split = 0;
                            bool got = drawing_seam_scan_(&painted, &animated,
                                                          &surf, &mixed, &split);
                            fx_(got && painted >= 2,
                                va("the case needs one surface painted across "
                                   "more than one face (painted %d)", painted));
                            fx_(got && mixed == 0 && split == 0,
                                va("one coplanar surface presents ONE clock: a "
                                   "face left behind tears the picture "
                                   "(mixed %d, split %d)", mixed, split));
                        }
                        s_dr.fx_preview = keep_prev;
                        s_dr.hardness = keep_hard;
                        drawing_doc_free_(&s_dr.doc);
                        drawing_pages_free_();
                        s_dr.doc = seam_keep;
                        drawing_scratch_leave_();
                        s_dr.selected_layer = seam_layer_keep;
                        drawing_rasterize_();
                    }
                }

                s_dr.fx_blink_on = k_blink;
                s_dr.fx_deform_on = k_deform;
                s_dr.fx_active_group = k_grp;
                s_dr.fx_blink_hz = k_hz;
                s_dr.tool = k_tool;
            }

            free(bytes);
        }
        drawing_adopt_editor_state_(&fx_ed_player);   /* the player's brush back */
    }

    drawing_doc_free_(&s_dr.doc);
    drawing_pages_free_();
    s_dr.doc = saved;                       /* the player's document, untouched */
    drawing_scratch_leave_();
    /* ...including the two fields that decide whether it is WRITTEN.  A scratch
     * edit arms the autosave; leaving it armed let a measurement run save over
     * the player's file. */
    s_dr.doc.dirty = fx_keep_dirty;
    s_dr.autosave_at_ms = fx_keep_autosave;
    drawing_undo_clear_();
    s_dr.selected_layer = -1;
    s_dr.fx_preview = fx_keep_preview;
    s_dr.fx_blink_on = fx_keep_blink;
    s_dr.fx_deform_on = fx_keep_deform;
    s_dr.fx_active_group = fx_keep_group;

    Com_Printf("RESULT: %d asserted, %d failed\n", s_fx_pass + s_fx_fail, s_fx_fail);
}

/* Put the toolbox back to its default place without touching anything else.
 * The menu row needs a command because the position is normally set by
 * dragging, not by typing two numbers. */
static void drawing_cmd_panel_reset_(void)
{
    Cvar_Reset(dr_editor_x);
    Cvar_Reset(dr_editor_y);
    Cvar_Reset(dr_editor_width);
    Cvar_Reset(dr_editor_height);
    Cvar_Reset(dr_editor_scale);
    Cvar_Reset(dr_editor_alpha);
}

static void drawing_cmd_defaults_(void)
{
    /* Resets the family master and the editor presentation values.  It does NOT
     * clear, delete or touch any Q2DR document — user content is never removed
     * by a reset or by a preset. */
    drawing_bind_cvars_();
    if (dr_master) Cvar_Reset(dr_master);
    if (dr_walls)  Cvar_Reset(dr_walls);
    if (dr_floors) Cvar_Reset(dr_floors);
    Cvar_Reset(dr_editor_alpha);
    Cvar_Reset(dr_editor_scale);
    Cvar_Reset(dr_editor_x);
    Cvar_Reset(dr_editor_y);
    Cvar_Reset(dr_editor_width);
    Cvar_Reset(dr_editor_height);
    Com_Printf("%s",
               L_("Drawing display and editor settings reset. Saved drawings are untouched.\n",
                  "Настройки показа и редактора сброшены. Сохранённые рисунки не тронуты.\n"));
}

/* ================================================================== */
/* Init / shutdown                                                    */
/* ================================================================== */

void CL_AvfxSurfaceDrawing_Init(void)
{
    if (s_dr.initialized)
        return;

    memset(&s_dr, 0, sizeof(s_dr));

    /* Bound lazily on first use: the Surface Materials registry has not run
     * yet at this point, so a handle taken here would latch NULL. */
    drawing_bind_cvars_();

    dr_editor_alpha = Cvar_Get("cl_avfx_surface_materials_drawing_editor_alpha",
                               "0.92", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    dr_editor_scale = Cvar_Get("cl_avfx_surface_materials_drawing_editor_scale",
                               "1.00", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    dr_editor_x = Cvar_Get("cl_avfx_surface_materials_drawing_editor_x",
                           "-1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    dr_editor_y = Cvar_Get("cl_avfx_surface_materials_drawing_editor_y",
                           "-1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    dr_editor_width = Cvar_Get("cl_avfx_surface_materials_drawing_editor_width",
                               "260", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    dr_editor_height = Cvar_Get("cl_avfx_surface_materials_drawing_editor_height",
                                "330", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);

    s_dr.tool = Q2DR_TOOL_BRUSH;
    s_dr.shape = Q2DR_SHAPE_BRUSH_SOFT;
    s_dr.rgba[0] = 235; s_dr.rgba[1] = 230; s_dr.rgba[2] = 60; s_dr.rgba[3] = 255;
    s_dr.size_wu = 4.0f;
    s_dr.hardness = 0.6f;
    s_dr.opacity = 1.0f;
    s_dr.selected_layer = -1;
    s_dr.doc.opacity = 1.0f;
    s_dr.doc.next_layer_id = 1;
    s_dr.doc.next_effect_id = 1;
    s_dr.doc.next_region_id = 1;
    /* Effects start OFF with documented slider positions: an editor that
     * opened already animating would tag paint nobody asked to animate. */
    s_dr.fx_blink_on    = false;
    s_dr.fx_deform_on   = false;
    s_dr.fx_active_group = 0;
    s_dr.fx_blink_hz    = Q2DR_BLINK_HZ_DEFAULT;
    s_dr.fx_blink_depth = Q2DR_BLINK_DEPTH_DEF;
    s_dr.fx_deform_hz   = Q2DR_DEFORM_HZ_DEFAULT;
    s_dr.fx_deform_wu   = Q2DR_DEFORM_WU_DEFAULT;
    s_dr.fx_gap_tol_wu  = Q2DR_GAP_TOL_DEFAULT;

    Cmd_AddCommand("avfx_surface_drawing_editor", drawing_cmd_editor_);
    Cmd_AddCommand("avfx_surface_drawing_save", drawing_cmd_save_);
    Cmd_AddCommand("avfx_surface_drawing_info", drawing_cmd_info_);
    Cmd_AddCommand("avfx_surface_drawing_clear_map", drawing_cmd_clear_map_);
    Cmd_AddCommand("avfx_surface_drawing_clear_all_maps",
                   drawing_cmd_clear_all_maps_);
    Cmd_AddCommand("avfx_surface_drawing_clear_all_maps_undo",
                   drawing_cmd_clear_all_maps_undo_);
    Cmd_AddCommand("avfx_surface_drawing_fixture", drawing_cmd_fixture_);
    Cmd_AddCommand("avfx_surface_drawing_panel_reset", drawing_cmd_panel_reset_);
    Cmd_AddCommand("cl_avfx_defaults_surface_materials_drawing", drawing_cmd_defaults_);

    s_dr.initialized = true;
}

void CL_AvfxSurfaceDrawing_Shutdown(void)
{
    if (!s_dr.initialized)
        return;
    drawing_raster_barrier_();
    drawing_contour_barrier_();
    drawing_contour_disown_();

    if (s_dr.doc_loaded && s_dr.doc.dirty)
        drawing_request_save_("shutdown");
    /* Wait for the save itself, not merely for whatever already finished:
     * Com_CompleteAsyncWork() trylocks and drains, so on shutdown it used to
     * walk straight past a running save and free the document under it. */
    drawing_save_barrier_("shutdown");
    s_dr.doc_generation++;
    drawing_undo_clear_();
    drawing_doc_free_(&s_dr.doc);

    Cmd_RemoveCommand("avfx_surface_drawing_editor");
    Cmd_RemoveCommand("avfx_surface_drawing_save");
    Cmd_RemoveCommand("avfx_surface_drawing_info");
    Cmd_RemoveCommand("avfx_surface_drawing_clear_map");
    Cmd_RemoveCommand("avfx_surface_drawing_clear_all_maps");
    Cmd_RemoveCommand("avfx_surface_drawing_clear_all_maps_undo");
    Cmd_RemoveCommand("avfx_surface_drawing_fixture");
    Cmd_RemoveCommand("avfx_surface_drawing_panel_reset");
    Cmd_RemoveCommand("cl_avfx_defaults_surface_materials_drawing");

    s_dr.initialized = false;
}
