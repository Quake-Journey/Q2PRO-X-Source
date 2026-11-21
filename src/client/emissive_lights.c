/*
Copyright (C) 2026 Q2PRO-X authors

Q2PRO-X 1.4 TZ #2 (E0 + E1 v4) 2026-05-27 — `gl_emissive_lights`
map-emissive local illumination.  Source brief:
`doc/archive/specifications/tz_2026-05-26_emissive_map_lights_local_illumination.md`.

v3 architecture replaces v2's PVS-gated selection after PO smoke
2026-05-27 16:50: PVS gating makes lamps "turn on" as the camera enters
new clusters ("освещение включается как лампочка в умном доме"), which
contradicts PO's intent that map lamps and spawn markers behave as
static lights — always present, never camera-activated.

The v4/B-prime design:

  * Source cache built on map load from visible, non-warp BSP `SURF_LIGHT`
    faces and destination-style marker entries such as
    `misc_teleporter_dest`.  All point `light` / `light_*` entries from the
    compiler entity lump are deliberately rejected: they have no rendered
    source and otherwise create unexplained spherical pools on water/floors.
    Per-source `cluster` is still cached but only consulted when the
    OPTIONAL PVS gate cvar is on.
  * Selection is STABLE per source — top-N by `kind_weight ×
    base_strength × effective_radius` (no proximity tie-breaker, no
    camera-position dependence).  As long as the source set and cvars
    don't change, the SAME N sources win every frame.  Walking around
    the map does not flip which sources emit.
  * Optional PVS gate via `gl_emissive_lights_pvs_gate` (default 0).
    Off = pure priority selection (PO's expected feel).  On = restrict
    to PVS-visible sources (saves slots on huge maps; brings back the
    activation pop trade-off).
  * Legacy `V_AddLight` activation `active_t` (0..1) is smoothed by
    `gl_emissive_lights_fade_ms` and is budgeted against MAX_DLIGHTS.
    AVFX material UBOs are fed directly from the static source cache so
    map lamps do not vanish just because the legacy dlight budget is full.
  * Hard slot reservation via `V_LightSlotsAvailable()` — gameplay
    dlights (queued earlier in `CL_AddEntities` via `CL_AddDLights`)
    win the `MAX_DLIGHTS` budget first; emissive uses leftovers.
  * Emissive dlights are tagged (we remember which `dl->origin` we
    emitted this frame).  Renderer-side `shader_setup_3d` excludes them
    from the AVFX `gl_dynamic_local_*` top-8 UBO scan so projectile /
    muzzle / spark / explosion dlights keep dominating that path.
  * AVFX materials use two dedicated static-emissive UBO families:
    visible map surfaces (SURF_LIGHT) and spawn markers.  The
    shader path is still gated by `gl_dynamic` and inherits
    `gl_dynamic_radius`, `gl_dynamic_softness`, and `gl_dynamic_alpha`
    so the menu's dynamic-light controls shape all dynamic illumination.
  * Player spawn entities (`info_player_*`) are invisible Quake II
    gameplay markers, not emissive sources.  They are deliberately not
    lit directly: lighting the raw origin creates "mystery pools" with
    no visible lamp/model.  Instead the spawn family snaps player starts
    to compact nearby support geometry, plus non-player destination-style
    markers that are intentionally opted in.
*/

#include "client/esports.h"
#include "client.h"
#include "emissive_lights.h"
#include "common/bsp.h"
#include "common/cvar.h"
#include "format/bsp.h"

/* ------------------------------------------------------------------ */
/* Cvars                                                              */
/* ------------------------------------------------------------------ */

static cvar_t *gl_emissive_lights;
static cvar_t *gl_emissive_lights_surfaces;
static cvar_t *gl_emissive_lights_spawn_points;
static cvar_t *gl_emissive_lights_intensity;
static cvar_t *gl_emissive_lights_range;
static cvar_t *gl_emissive_lights_range_scale;
static cvar_t *gl_emissive_lights_flicker;
static cvar_t *gl_emissive_lights_dark_adapt;
static cvar_t *gl_emissive_lights_max_sources;
static cvar_t *gl_emissive_lights_max_active;
static cvar_t *gl_emissive_lights_fade_ms;
static cvar_t *gl_emissive_lights_pvs_gate;   /* optional, default off */
static cvar_t *gl_emissive_lights_debug;

static cvar_t *gl_dynamic_ref;
static cvar_t *gl_dynamic_radius_ref;
static cvar_t *gl_dynamic_softness_ref;
static cvar_t *gl_dynamic_alpha_ref;
static cvar_t *cl_avfx_ref;
static cvar_t *cl_avfx_quality_ref;
static cvar_t *cl_avfx_render_lod_ref;

/* ------------------------------------------------------------------ */
/* Source cache                                                       */
/* ------------------------------------------------------------------ */

#define EMISSIVE_KIND_SURFACE  0
#define EMISSIVE_KIND_SPAWN    1
#define EMISSIVE_KIND_COUNT    2

#define EMISSIVE_CACHE_HARD_CAP 1024
#define EMISSIVE_TRACK_CAP       128  /* per-frame emit tracker */

/* Subkind for debug dump — identifies which entity classname created
 * a SPAWN-kind source so PO can verify "is there a teleporter dest
 * here?" without needing the BSP entity dump. */
#define EMISSIVE_SUB_SURF         0
#define EMISSIVE_SUB_PLAYER_START 1
#define EMISSIVE_SUB_PLAYER_DM    2
#define EMISSIVE_SUB_PLAYER_COOP  3
#define EMISSIVE_SUB_TELEP_DEST   4
#define EMISSIVE_SUB_SPAWN_PAD    5
#define EMISSIVE_SUB_COUNT        6

typedef struct {
    vec3_t   origin;
    vec3_t   normal;
    vec3_t   color;
    float    base_radius;
    float    base_strength;
    uint32_t seed;
    int      cluster;       /* for optional PVS gate */
    float    active_t;
    uint8_t  kind;
    uint8_t  subkind;       /* EMISSIVE_SUB_* */
} emissive_source_t;

static emissive_source_t s_sources[EMISSIVE_CACHE_HARD_CAP];
static int               s_source_count;
static int               s_skipped_cache;
static int               s_ignored_compiler_lights;

#define EMISSIVE_PLAYER_SPAWN_CAP 128
static vec3_t            s_player_spawn_origins[EMISSIVE_PLAYER_SPAWN_CAP];
static int               s_player_spawn_count;

/* Per-frame emission tracker for the shader_setup_3d filter. */
static vec3_t            s_emit_track_origin[EMISSIVE_TRACK_CAP];
static uint8_t           s_emit_track_kind[EMISSIVE_TRACK_CAP];
static int               s_emit_track_count;
static int               s_emit_track_frame_ms;

/* Diagnostics */
static int               s_last_eligible;
static int               s_last_emitted;
static int               s_last_fading;
static int               s_last_skipped_pvs;
static int               s_last_skipped_budget;
static int               s_last_skipped_gate;
static int               s_last_available_slots;
static int               s_last_effective_active_cap;
static int               s_last_view_cluster1;
static int               s_last_view_cluster2;
static char              s_cached_map[64];

/* ------------------------------------------------------------------ */
/* Helpers                                                            */
/* ------------------------------------------------------------------ */

static uint32_t emissive_hash_(uint32_t a, uint32_t b, uint32_t c)
{
    uint32_t h = 0x9e3779b9u;
    h ^= a + 0x9e3779b9u + (h << 6) + (h >> 2);
    h ^= b + 0x9e3779b9u + (h << 6) + (h >> 2);
    h ^= c + 0x9e3779b9u + (h << 6) + (h >> 2);
    return h;
}

static void emissive_face_geom_(const bsp_t *bsp, const mface_t *face,
                                vec3_t out_origin, vec3_t out_normal,
                                float *out_area_proxy)
{
    VectorClear(out_origin);
    int n = face->numsurfedges;
    if (n <= 0) {
        VectorClear(out_normal);
        *out_area_proxy = 1.0f;
        return;
    }
    for (int i = 0; i < n; i++) {
        const msurfedge_t *se = &face->firstsurfedge[i];
        const medge_t *edge = bsp->edges + se->edge;
        const mvertex_t *v = bsp->vertices + edge->v[se->vert];
        VectorAdd(out_origin, v->point, out_origin);
    }
    VectorScale(out_origin, 1.0f / (float)n, out_origin);

    if (face->plane) {
        VectorCopy(face->plane->normal, out_normal);
        if (face->drawflags & DSURF_PLANEBACK)
            VectorNegate(out_normal, out_normal);
    } else {
        VectorClear(out_normal);
    }

    {
        const msurfedge_t *se0 = &face->firstsurfedge[0];
        const medge_t *e0 = bsp->edges + se0->edge;
        const vec3_t *v0 = &(bsp->vertices + e0->v[se0->vert])->point;
        float max_d2 = 0.0f;
        for (int i = 1; i < n; i++) {
            const msurfedge_t *se = &face->firstsurfedge[i];
            const medge_t *edge = bsp->edges + se->edge;
            const vec3_t *vp = &(bsp->vertices + edge->v[se->vert])->point;
            vec3_t d;
            VectorSubtract(*vp, *v0, d);
            float d2 = DotProduct(d, d);
            if (d2 > max_d2) max_d2 = d2;
        }
        *out_area_proxy = (max_d2 > 1.0f) ? sqrtf(max_d2) : 1.0f;
    }

    VectorMA(out_origin, 1.5f, out_normal, out_origin);
}

static bool emissive_parse_vec3_(const char *src, vec3_t out)
{
    if (!src || !*src) return false;
    return sscanf(src, "%f %f %f", &out[0], &out[1], &out[2]) == 3;
}

static int emissive_cluster_for_origin_(const bsp_t *bsp, const vec3_t origin)
{
    if (!bsp || !bsp->nodes) return -1;
    const mleaf_t *leaf = BSP_PointLeaf(bsp->nodes, origin);
    if (!leaf) return -1;
    return leaf->cluster;
}

static cvar_t *emissive_find_cvar_ref_(cvar_t **ref, const char *name)
{
    if (!*ref)
        *ref = Cvar_FindVar(name);
    return *ref;
}

/* ------------------------------------------------------------------ */
/* Cache rebuild                                                      */
/* ------------------------------------------------------------------ */

static void emissive_cache_clear_(void)
{
    s_source_count = 0;
    s_skipped_cache = 0;
    s_ignored_compiler_lights = 0;
    s_player_spawn_count = 0;
    s_last_eligible = 0;
    s_last_emitted = 0;
    s_last_fading = 0;
    s_last_skipped_pvs = 0;
    s_last_skipped_budget = 0;
    s_last_skipped_gate = 0;
    s_last_available_slots = 0;
    s_last_effective_active_cap = 0;
    s_last_view_cluster1 = -1;
    s_last_view_cluster2 = -1;
    s_emit_track_count = 0;
    s_emit_track_frame_ms = 0;
}

static bool emissive_cache_push_(const emissive_source_t *src)
{
    int cap = gl_emissive_lights_max_sources
            ? Q_clip(gl_emissive_lights_max_sources->integer, 0, EMISSIVE_CACHE_HARD_CAP)
            : 256;
    if (s_source_count >= cap) {
        s_skipped_cache++;
        return false;
    }
    s_sources[s_source_count++] = *src;
    return true;
}

static void emissive_collect_player_spawn_origins_(const bsp_t *bsp)
{
    s_player_spawn_count = 0;
    if (!bsp || !bsp->entitystring) return;

    const char *p = bsp->entitystring;
    char block[8192];

    while (*p) {
        while (*p && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) p++;
        if (*p != '{') break;
        p++;
        size_t blen = 0;
        while (*p && *p != '}' && blen < sizeof(block) - 1)
            block[blen++] = *p++;
        block[blen] = 0;
        if (*p == '}') p++;

        char classname[64] = "";
        vec3_t origin = { 0, 0, 0 };
        bool has_origin = false;
        const char *bp = block;

        while (*bp) {
            while (*bp == ' ' || *bp == '\t' || *bp == '\r' || *bp == '\n') bp++;
            if (*bp != '"') break;
            bp++;
            char key[64]; size_t klen = 0;
            while (*bp && *bp != '"' && klen < sizeof(key) - 1) key[klen++] = *bp++;
            key[klen] = 0;
            if (*bp == '"') bp++;
            while (*bp == ' ' || *bp == '\t') bp++;
            if (*bp != '"') break;
            bp++;
            char val[256]; size_t vlen = 0;
            while (*bp && *bp != '"' && vlen < sizeof(val) - 1) val[vlen++] = *bp++;
            val[vlen] = 0;
            if (*bp == '"') bp++;

            if (!strcmp(key, "classname")) {
                Q_strlcpy(classname, val, sizeof(classname));
            } else if (!strcmp(key, "origin")) {
                if (emissive_parse_vec3_(val, origin))
                    has_origin = true;
            }
        }

        if (!has_origin || !classname[0]) continue;
        if (strcmp(classname, "info_player_start")
         && strcmp(classname, "info_player_deathmatch")
         && strcmp(classname, "info_player_coop"))
            continue;

        if (s_player_spawn_count < EMISSIVE_PLAYER_SPAWN_CAP) {
            VectorCopy(origin, s_player_spawn_origins[s_player_spawn_count]);
            s_player_spawn_count++;
        }
    }
}

static void emissive_scan_surfaces_(const bsp_t *bsp)
{
    if (!bsp || !bsp->faces) return;
    for (int i = 0; i < bsp->numfaces; i++) {
        const mface_t *face = &bsp->faces[i];
        if (!face->texinfo) continue;
        const csurface_t *cs = &face->texinfo->c;
        if (!(cs->flags & SURF_LIGHT)) continue;
        if (cs->value <= 0) continue;
        /* WARP surfaces include water textures that may carry a light value
         * for the BSP compiler.  Water is a receiver, never a visible lamp. */
        if (cs->flags & (SURF_SKY | SURF_NODRAW | SURF_WARP)) continue;

        emissive_source_t src = { 0 };
        float area_proxy = 1.0f;
        emissive_face_geom_(bsp, face, src.origin, src.normal, &area_proxy);

        src.base_strength = (float)cs->value / 200.0f;
        if (src.base_strength < 0.1f) src.base_strength = 0.1f;
        if (src.base_strength > 5.0f) src.base_strength = 5.0f;

        float r = (float)cs->value * 1.2f + area_proxy * 1.5f;
        if (r < 64.0f)   r = 64.0f;
        if (r > 1024.0f) r = 1024.0f;
        src.base_radius = r;

        VectorSet(src.color, 1.00f, 0.93f, 0.80f);

        src.seed = emissive_hash_(
            (uint32_t)(src.origin[0] * 7.0f),
            (uint32_t)(src.origin[1] * 11.0f),
            (uint32_t)i);
        src.kind = EMISSIVE_KIND_SURFACE;
        src.subkind = EMISSIVE_SUB_SURF;
        src.cluster = emissive_cluster_for_origin_(bsp, src.origin);
        src.active_t = 0.0f;

        if (!emissive_cache_push_(&src))
            break;
    }
}

static bool emissive_spawn_pad_candidate_(const vec3_t spawn_origin,
                                          const vec3_t face_origin,
                                          const vec3_t face_normal,
                                          const csurface_t *cs,
                                          float area_proxy,
                                          float *out_score)
{
    if (!cs) return false;
    if (cs->flags & (SURF_SKY | SURF_NODRAW | SURF_WARP)) return false;

    /* Spawn lights are gameplay markers, but the light must come from
     * plausible nearby floor/pad geometry, not from arbitrary wall lamps
     * or the invisible info_player_* origin itself.  Keep this deliberately
     * texture-agnostic: maps skin spawn pads differently, but a usable spawn
     * support is compact, mostly horizontal, and close to the player start. */
    if (face_normal[2] < 0.65f) return false;
    if (area_proxy < 16.0f || area_proxy > 280.0f) return false;

    vec3_t d;
    VectorSubtract(face_origin, spawn_origin, d);
    float dxy2 = d[0] * d[0] + d[1] * d[1];
    if (dxy2 > (128.0f * 128.0f)) return false;
    if (d[2] < -80.0f || d[2] > 40.0f) return false;

    float dxy = sqrtf(dxy2);
    /* Large BSP floor polygons can sit near a stale/technical spawn origin
     * and produce the "mystery arena pool" PO reported on q2dm1.  Allow
     * larger supports only when the face is very close to the start. */
    if (area_proxy > 230.0f && dxy > 64.0f) return false;
    if (area_proxy > 260.0f && dxy > 48.0f) return false;

    float dxy_t = 1.0f - dxy / 128.0f;
    float dz_t = 1.0f - fabsf(d[2]) / 80.0f;
    float size_t = 1.0f - (area_proxy - 16.0f) / (280.0f - 16.0f);
    if (dxy_t < 0.0f) dxy_t = 0.0f;
    if (dz_t < 0.0f) dz_t = 0.0f;
    if (size_t < 0.0f) size_t = 0.0f;

    *out_score = face_normal[2] * 3.0f + dxy_t * 2.0f + dz_t + size_t * 0.35f;
    return true;
}

static void emissive_scan_player_spawn_pads_(const bsp_t *bsp)
{
    if (!bsp || !bsp->faces || s_player_spawn_count <= 0) return;

    for (int si = 0; si < s_player_spawn_count; si++) {
        const vec3_t *spawn = &s_player_spawn_origins[si];
        float best_score = -1.0f;
        int best_face = -1;
        vec3_t best_origin, best_normal;
        float best_area = 1.0f;

        VectorClear(best_origin);
        VectorClear(best_normal);

        for (int i = 0; i < bsp->numfaces; i++) {
            const mface_t *face = &bsp->faces[i];
            if (!face->texinfo) continue;

            const csurface_t *cs = &face->texinfo->c;
            vec3_t origin, normal;
            float area_proxy = 1.0f;
            float score = 0.0f;

            emissive_face_geom_(bsp, face, origin, normal, &area_proxy);
            if (!emissive_spawn_pad_candidate_(*spawn, origin, normal, cs, area_proxy, &score))
                continue;

            if (score > best_score) {
                best_score = score;
                best_face = i;
                best_area = area_proxy;
                VectorCopy(origin, best_origin);
                VectorCopy(normal, best_normal);
            }
        }

        if (best_face < 0)
            continue;

        emissive_source_t src = { 0 };
        VectorCopy(best_origin, src.origin);
        VectorCopy(best_normal, src.normal);
        VectorSet(src.color, 1.00f, 0.48f, 0.24f);

        float r = best_area * 1.10f + 48.0f;
        if (r < 112.0f) r = 112.0f;
        if (r > 192.0f) r = 192.0f;
        src.base_radius = r;
        src.base_strength = 0.70f;

        src.seed = emissive_hash_(
            (uint32_t)((*spawn)[0] * 7.0f),
            (uint32_t)((*spawn)[1] * 11.0f),
            (uint32_t)best_face);
        src.kind = EMISSIVE_KIND_SPAWN;
        src.subkind = EMISSIVE_SUB_SPAWN_PAD;
        src.cluster = emissive_cluster_for_origin_(bsp, src.origin);
        src.active_t = 0.0f;

        if (!emissive_cache_push_(&src))
            break;
    }
}

static void emissive_scan_entitystring_(const bsp_t *bsp)
{
    if (!bsp || !bsp->entitystring) return;

    const char *p = bsp->entitystring;
    char block[8192];

    while (*p) {
        while (*p && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) p++;
        if (*p != '{') break;
        p++;
        size_t blen = 0;
        while (*p && *p != '}' && blen < sizeof(block) - 1)
            block[blen++] = *p++;
        block[blen] = 0;
        if (*p == '}') p++;

        char classname[64] = "";
        vec3_t origin = { 0, 0, 0 };
        bool   has_origin = false;
        const char *bp = block;

        while (*bp) {
            while (*bp == ' ' || *bp == '\t' || *bp == '\r' || *bp == '\n') bp++;
            if (*bp != '"') break;
            bp++;
            char key[64]; size_t klen = 0;
            while (*bp && *bp != '"' && klen < sizeof(key) - 1) key[klen++] = *bp++;
            key[klen] = 0;
            if (*bp == '"') bp++;
            while (*bp == ' ' || *bp == '\t') bp++;
            if (*bp != '"') break;
            bp++;
            char val[256]; size_t vlen = 0;
            while (*bp && *bp != '"' && vlen < sizeof(val) - 1) val[vlen++] = *bp++;
            val[vlen] = 0;
            if (*bp == '"') bp++;

            if (!strcmp(key, "classname")) {
                Q_strlcpy(classname, val, sizeof(classname));
            } else if (!strcmp(key, "origin")) {
                if (emissive_parse_vec3_(val, origin))
                    has_origin = true;
            }
        }

        if (!has_origin || !classname[0]) continue;

        bool is_compiler_light = (!strcmp(classname, "light")
                               || !strncmp(classname, "light_", 6));
        if (is_compiler_light) {
            /* BSP light entities are invisible inputs to the map compiler.
             * Their result already exists in the baked lightmap.  Never feed
             * them into V_AddLight or an AVFX material UBO: doing so invents
             * runtime lamps with no visible source. */
            s_ignored_compiler_lights++;
            continue;
        }

        /* Do NOT treat raw `info_player_*` origins as emissive sources.  They are
         * invisible player-start gameplay markers, and PO smoke on q2dm1
         * showed that lighting them creates large floor pools with no
         * visible source.  Player starts are snapped to compact nearby
         * support geometry in emissive_scan_player_spawn_pads_ instead.
         * Keep only explicit destination-style entity markers here. */
        bool is_spawn = (!strcmp(classname, "misc_teleporter_dest"));

        if (!is_spawn) continue;

        emissive_source_t src = { 0 };
        VectorCopy(origin, src.origin);
        VectorClear(src.normal);
        VectorSet(src.color, 0.60f, 0.75f, 1.00f);
        src.base_radius = 160.0f;
        src.base_strength = 0.50f;
        src.seed = emissive_hash_(
            (uint32_t)(origin[0] * 7.0f),
            (uint32_t)(origin[1] * 11.0f),
            (uint32_t)classname[0]);
        src.kind = EMISSIVE_KIND_SPAWN;
        src.subkind = EMISSIVE_SUB_TELEP_DEST;
        src.cluster = emissive_cluster_for_origin_(bsp, src.origin);
        src.active_t = 0.0f;

        if (!emissive_cache_push_(&src))
            break;
    }
}

void CL_EmissiveLights_RebuildCache(void)
{
    emissive_cache_clear_();
    if (!cl.bsp) {
        s_cached_map[0] = 0;
        return;
    }
    Q_strlcpy(s_cached_map, cl.bsp->name, sizeof(s_cached_map));
    emissive_collect_player_spawn_origins_(cl.bsp);
    emissive_scan_surfaces_(cl.bsp);
    emissive_scan_player_spawn_pads_(cl.bsp);
    emissive_scan_entitystring_(cl.bsp);
    if (gl_emissive_lights_debug && gl_emissive_lights_debug->integer >= 1) {
        int n_surf = 0, n_spawn = 0;
        for (int i = 0; i < s_source_count; i++) {
            switch (s_sources[i].kind) {
            case EMISSIVE_KIND_SURFACE: n_surf++; break;
            case EMISSIVE_KIND_SPAWN:   n_spawn++; break;
            }
        }
        Com_Printf("emissive lights: cached %d (surf %d, spawn %d), "
                   "skipped_cache %d ignored_compiler_light %d, map %s\n",
                   s_source_count, n_surf, n_spawn,
                   s_skipped_cache, s_ignored_compiler_lights, s_cached_map);
    }
}

/* ------------------------------------------------------------------ */
/* Per-frame                                                          */
/* ------------------------------------------------------------------ */

/* Build camera PVS mask (only used when `gl_emissive_lights_pvs_gate 1`). */
static bool emissive_build_view_vis_(const bsp_t *bsp,
                                     const vec3_t vieworg,
                                     visrow_t *out_vis,
                                     int *out_cluster1,
                                     int *out_cluster2)
{
    *out_cluster1 = -1;
    *out_cluster2 = -1;
    if (!bsp || !bsp->nodes || !bsp->vis)
        return false;

    const mleaf_t *leaf = BSP_PointLeaf(bsp->nodes, vieworg);
    if (!leaf) return false;
    int c1 = leaf->cluster;
    int c2 = c1;
    if (c1 < 0) return false;

    vec3_t tmp;
    VectorCopy(vieworg, tmp);
    if (!leaf->contents[0])
        tmp[2] -= 16.0f;
    else
        tmp[2] += 16.0f;
    const mleaf_t *leaf2 = BSP_PointLeaf(bsp->nodes, tmp);
    if (leaf2 && !(leaf2->contents[0] & CONTENTS_SOLID))
        c2 = leaf2->cluster;

    *out_cluster1 = c1;
    *out_cluster2 = c2;

    BSP_ClusterVis(bsp, out_vis, c1, DVIS_PVS);
    if (c2 != c1 && c2 >= 0) {
        visrow_t vis2;
        BSP_ClusterVis(bsp, &vis2, c2, DVIS_PVS);
        int longs = VIS_FAST_LONGS(bsp->visrowsize);
        for (int i = 0; i < longs; i++)
            out_vis->l[i] |= vis2.l[i];
    }
    return true;
}

static float emissive_flicker_(uint32_t seed, float time_s, float strength)
{
    if (strength <= 0.001f) return 1.0f;
    float s = (float)(seed & 0xffff) / 65535.0f;
    float a = sinf(time_s * 2.7f + s * 6.2831853f);
    float b = sinf(time_s * 1.3f + s * 12.566f);
    float c = sinf(time_s * 4.1f + s * 18.849f);
    float n = (a * 0.5f + b * 0.3f + c * 0.2f);
    return 1.0f + n * strength;
}

/* Stable priority — NO camera-position dependence (so the selected set
 * stays the same as the player moves around).  Higher = preferred.
 *
 * Tie-breaker is the seed (stable per source).  Proximity is
 * deliberately NOT in the formula because that's what made v1/v2 feel
 * "smart-home" — walking around changed which sources won. */
static float emissive_priority_(const emissive_source_t *src)
{
    float kind_w = 1.00f;
    switch (src->kind) {
    case EMISSIVE_KIND_SURFACE: kind_w = 1.00f; break;
    case EMISSIVE_KIND_SPAWN:   kind_w = 0.20f; break;
    }
    float base = kind_w * src->base_strength * src->base_radius;
    /* Seed tie-breaker: tiny offset so two sources of identical kind /
     * strength / radius have a deterministic winner instead of array
     * order randomness. */
    float seed_tb = (float)(src->seed & 0xff) / 256.0f;
    return base + seed_tb * 0.001f * (base + 1.0f);
}

static int emissive_legacy_effective_cap_(int user_cap)
{
    cvar_t *avfx = emissive_find_cvar_ref_(&cl_avfx_ref, "cl_avfx");
    if (avfx && !avfx->integer)
        return user_cap;

    cvar_t *quality_cv = emissive_find_cvar_ref_(&cl_avfx_quality_ref, "cl_avfx_quality");
    cvar_t *lod_cv = emissive_find_cvar_ref_(&cl_avfx_render_lod_ref, "cl_avfx_render_lod");

    int q = quality_cv ? quality_cv->integer : 1;
    if (q < 0) q = 0;
    if (q > 2) q = 2;

    bool lod = !lod_cv || lod_cv->integer;
    int cap = user_cap;

    if (lod) {
        if (q <= 0)
            cap = 16;
        else if (q == 1)
            cap = 32;
    } else if (q <= 0) {
        cap = 32;
    }

    if (cap < 0)
        cap = 0;
    if (cap > user_cap)
        cap = user_cap;
    return cap;
}

void CL_EmissiveLights_AddFrameLights(void)
{
    s_last_eligible       = 0;
    s_last_emitted        = 0;
    s_last_fading         = 0;
    s_last_skipped_pvs    = 0;
    s_last_skipped_budget = 0;
    s_last_skipped_gate   = 0;
    s_last_available_slots = 0;
    s_last_effective_active_cap = 0;
    s_emit_track_count = 0;
    s_emit_track_frame_ms = cls.realtime;

    if (cl_esports_mode == ESPORTS_MAXIMUM || !gl_emissive_lights || !gl_emissive_lights->integer) {
        for (int i = 0; i < s_source_count; i++)
            s_sources[i].active_t = 0.0f;
        return;
    }
    if (s_source_count <= 0) return;
    if (!cl.bsp) return;
    cvar_t *dyn = emissive_find_cvar_ref_(&gl_dynamic_ref, "gl_dynamic");
    if (dyn && dyn->integer == 0) {
        s_last_skipped_gate = s_source_count;
        return;
    }

    const bool en_surf  = gl_emissive_lights_surfaces     ? gl_emissive_lights_surfaces->integer  : 1;
    const bool en_spawn = gl_emissive_lights_spawn_points ? gl_emissive_lights_spawn_points->integer : 0;
    const float intensity_cvar = gl_emissive_lights_intensity
                                 ? Q_clipf(gl_emissive_lights_intensity->value, 0.0f, 5.0f) : 1.0f;
    const float range_clamp    = gl_emissive_lights_range
                                 ? Q_clipf(gl_emissive_lights_range->value, 64.0f, 4096.0f) : 512.0f;
    const float range_scale    = gl_emissive_lights_range_scale
                                 ? Q_clipf(gl_emissive_lights_range_scale->value, 0.1f, 4.0f) : 1.0f;
    const float flicker_amt    = gl_emissive_lights_flicker
                                 ? Q_clipf(gl_emissive_lights_flicker->value, 0.0f, 1.0f) : 0.08f;
    const int   user_cap       = gl_emissive_lights_max_active
                                 ? Q_clip(gl_emissive_lights_max_active->integer, 0, 128) : 32;
    const int   fade_ms        = gl_emissive_lights_fade_ms
                                 ? Q_clip(gl_emissive_lights_fade_ms->integer, 0, 1000) : 250;
    const bool  pvs_gate       = gl_emissive_lights_pvs_gate
                                 ? !!gl_emissive_lights_pvs_gate->integer : false;
    const int   effective_user_cap = emissive_legacy_effective_cap_(user_cap);
    s_last_effective_active_cap = effective_user_cap;
    if (effective_user_cap <= 0 || intensity_cvar <= 0.001f) {
        for (int i = 0; i < s_source_count; i++)
            s_sources[i].active_t = 0.0f;
        return;
    }

    /* Hard slot reservation — gameplay dlights already queued in r_dlights[]. */
    int avail = V_LightSlotsAvailable();
    s_last_available_slots = avail;
    if (avail <= 0) {
        for (int i = 0; i < s_source_count; i++)
            s_sources[i].active_t = 0.0f;
        return;
    }
    const int budget = (effective_user_cap < avail) ? effective_user_cap : avail;

    /* Optional PVS gate (default off — v3 PO smoke verdict). */
    visrow_t vis;
    bool has_vis = false;
    int c1 = -1, c2 = -1;
    if (pvs_gate) {
        has_vis = emissive_build_view_vis_(cl.bsp, cl.refdef.vieworg, &vis, &c1, &c2);
    }
    s_last_view_cluster1 = c1;
    s_last_view_cluster2 = c2;

    /* Score every eligible source.  No camera-position term in priority. */
    int   eligible_idx[EMISSIVE_CACHE_HARD_CAP];
    float eligible_score[EMISSIVE_CACHE_HARD_CAP];
    int   eligible_count = 0;
    bool  target[EMISSIVE_CACHE_HARD_CAP] = { false };

    for (int i = 0; i < s_source_count; i++) {
        const emissive_source_t *src = &s_sources[i];
        if (src->kind == EMISSIVE_KIND_SURFACE && !en_surf)  { s_last_skipped_gate++; continue; }
        if (src->kind == EMISSIVE_KIND_SPAWN   && !en_spawn) { s_last_skipped_gate++; continue; }

        if (pvs_gate && has_vis) {
            if (src->cluster < 0) { s_last_skipped_pvs++; continue; }
            if (!Q_IsBitSet(vis.b, src->cluster)) { s_last_skipped_pvs++; continue; }
        }

        eligible_idx[eligible_count] = i;
        eligible_score[eligible_count] = emissive_priority_(src);
        eligible_count++;
    }
    s_last_eligible = eligible_count;

    /* Per-kind slot quota keeps visible emissive surfaces and opt-in spawn
     * geometry from crowding each other out.
     *
     * Algorithm:
     *   1. Count enabled kinds (kinds_on).
     *   2. Per-kind quota = eff_budget / kinds_on (last kind gets remainder).
     *   3. Within each enabled kind, pick top-quota by priority.
     *   4. Any unused quota from kinds with too few visible sources
     *      pools into a "leftover" pass that picks remaining sources
     *      by global priority.
     * Result: each enabled kind is guaranteed at least
     * `eff_budget / kinds_on` slots whenever it has that many visible
     * sources. */
    const int eff_budget = (budget > 128) ? 128 : budget;
    int kinds_on = (en_surf ? 1 : 0) + (en_spawn ? 1 : 0);
    if (kinds_on < 1) kinds_on = 1;

    int per_kind_quota[EMISSIVE_KIND_COUNT] = { 0 };
    {
        int base = eff_budget / kinds_on;
        int remainder = eff_budget - base * kinds_on;
        if (en_surf)  per_kind_quota[EMISSIVE_KIND_SURFACE] = base;
        if (en_spawn) per_kind_quota[EMISSIVE_KIND_SPAWN]   = base;
        if (en_surf && remainder > 0) { per_kind_quota[EMISSIVE_KIND_SURFACE] += 1; remainder--; }
        if (en_spawn && remainder > 0) { per_kind_quota[EMISSIVE_KIND_SPAWN]  += 1; remainder--; }
    }

    int taken_per_kind[EMISSIVE_KIND_COUNT] = { 0 };
    int total_taken = 0;

    /* Pass 1 — within each kind, pick top-quota by priority. */
    for (int slot = 0; slot < eff_budget; slot++) {
        int best = -1;
        float best_score = -1.0f;
        for (int v = 0; v < eligible_count; v++) {
            if (eligible_idx[v] < 0) continue;
            int src_kind = s_sources[eligible_idx[v]].kind;
            if (taken_per_kind[src_kind] >= per_kind_quota[src_kind]) continue;
            if (eligible_score[v] > best_score) {
                best_score = eligible_score[v];
                best = v;
            }
        }
        if (best < 0) break;
        int idx = eligible_idx[best];
        target[idx] = true;
        taken_per_kind[s_sources[idx].kind]++;
        total_taken++;
        eligible_idx[best] = -1;
    }

    /* Pass 2 — fill any unused budget with global top-N by priority
     * (kinds that had fewer sources than their quota leave room here). */
    for (int slot = total_taken; slot < eff_budget; slot++) {
        int best = -1;
        float best_score = -1.0f;
        for (int v = 0; v < eligible_count; v++) {
            if (eligible_idx[v] < 0) continue;
            if (eligible_score[v] > best_score) {
                best_score = eligible_score[v];
                best = v;
            }
        }
        if (best < 0) break;
        target[eligible_idx[best]] = true;
        total_taken++;
        eligible_idx[best] = -1;
    }

    for (int v = 0; v < eligible_count; v++) {
        if (eligible_idx[v] >= 0) s_last_skipped_budget++;
    }

    /* Drive activation and emit. */
    const float time_s = cl.time * 0.001f;
    const float fade_step = (fade_ms > 0)
                          ? (cls.frametime / ((float)fade_ms * 0.001f))
                          : 1.0f;
    for (int i = 0; i < s_source_count; i++) {
        emissive_source_t *src = &s_sources[i];
        float tgt = target[i] ? 1.0f : 0.0f;
        if (fade_ms == 0) {
            src->active_t = tgt;
        } else {
            if (src->active_t < tgt) {
                src->active_t += fade_step;
                if (src->active_t > tgt) src->active_t = tgt;
                if (target[i] && src->active_t < 1.0f) s_last_fading++;
            } else if (src->active_t > tgt) {
                src->active_t -= fade_step;
                if (src->active_t < tgt) src->active_t = tgt;
                if (!target[i] && src->active_t > 0.0f) s_last_fading++;
            }
        }
        if (src->active_t <= 0.01f) continue;

        if (V_LightSlotsAvailable() <= 0) {
            s_last_skipped_budget++;
            continue;
        }

        float eff_r = src->base_radius * range_scale;
        if (eff_r > range_clamp) eff_r = range_clamp;

        float flick = emissive_flicker_(src->seed, time_s, flicker_amt);
        float strength = src->base_strength * intensity_cvar * flick * src->active_t;
        if (strength <= 0.001f) continue;
        float radius = eff_r * strength;
        if (radius < 16.0f) radius = 16.0f;
        if (radius > 4096.0f) radius = 4096.0f;

        V_AddLight(src->origin, radius,
                   src->color[0] * src->active_t,
                   src->color[1] * src->active_t,
                   src->color[2] * src->active_t);
        s_last_emitted++;

        /* Tag this origin + kind so shader_setup_3d can exclude static
         * emissive dlights from the gameplay-only gl_dynamic_local UBO. */
        if (s_emit_track_count < EMISSIVE_TRACK_CAP) {
            VectorCopy(src->origin, s_emit_track_origin[s_emit_track_count]);
            s_emit_track_kind[s_emit_track_count] = src->kind;
            s_emit_track_count++;
        }
    }
}

bool CL_EmissiveLights_IsEmissiveDlight(const vec3_t dl_origin)
{
    return CL_EmissiveLights_GetDlightKind(dl_origin) >= 0;
}

int CL_EmissiveLights_GetDlightKind(const vec3_t dl_origin)
{
    if (s_emit_track_count <= 0) return -1;
    if (s_emit_track_frame_ms != cls.realtime) return -1;
    for (int i = 0; i < s_emit_track_count; i++) {
        float dx = dl_origin[0] - s_emit_track_origin[i][0];
        float dy = dl_origin[1] - s_emit_track_origin[i][1];
        float dz = dl_origin[2] - s_emit_track_origin[i][2];
        if ((dx * dx + dy * dy + dz * dz) < 16.0f)
            return (int)s_emit_track_kind[i];
    }
    return -1;
}

/* ------------------------------------------------------------------ */
/* TZ #2 E1 v4 — static-emissive AVFX material UBO populator           */
/* ------------------------------------------------------------------ */

#define EMISSIVE_MATERIAL_MAP_UBO_SIZE   128
#define EMISSIVE_MATERIAL_SPAWN_UBO_SIZE 32
#define EMISSIVE_MATERIAL_UBO_MAX        128

static int s_last_material_map_count;
static int s_last_material_spawn_count;
static int s_last_material_map_overflow;
static int s_last_material_spawn_overflow;
static int s_last_material_map_limit;
static int s_last_material_spawn_limit;

/* Stable priority for full material UBO selection.  AVFX LOD budgets add a
 * view-near term in emissive_material_fill_family_ so Perf/Balanced do not
 * pay a map-wide static-light loop inside every AVFX material fragment. */
static float emissive_material_priority_(const emissive_source_t *src)
{
    float base = src->base_strength * src->base_radius;
    /* Tiny seed jitter to give deterministic ordering between
     * identical-priority sources. */
    float seed_tb = (float)(src->seed & 0xff) / 256.0f;
    return base + seed_tb * 0.001f * (base + 1.0f);
}

static int emissive_material_effective_limit_(int full_limit, bool spawn_family)
{
    cvar_t *avfx = emissive_find_cvar_ref_(&cl_avfx_ref, "cl_avfx");
    if (avfx && !avfx->integer)
        return full_limit;

    cvar_t *quality_cv = emissive_find_cvar_ref_(&cl_avfx_quality_ref, "cl_avfx_quality");
    cvar_t *lod_cv = emissive_find_cvar_ref_(&cl_avfx_render_lod_ref, "cl_avfx_render_lod");

    int q = quality_cv ? quality_cv->integer : 1;
    if (q < 0) q = 0;
    if (q > 2) q = 2;

    bool lod = !lod_cv || lod_cv->integer;
    int limit = full_limit;

    /* This UBO is sampled inside AVFX water/puddle/snow shaders.  Low-cost
     * AVFX presets must not pay a map-wide static-light loop per fragment. */
    if (lod) {
        if (q <= 0)
            limit = spawn_family ? 8 : 0;
        else if (q == 1)
            limit = spawn_family ? 16 : 32;
        else
            limit = spawn_family ? 32 : 64;
    } else if (q <= 0) {
        limit = spawn_family ? 16 : 32;
    } else if (q == 1) {
        limit = spawn_family ? 24 : 64;
    }

    if (limit < 0)
        limit = 0;
    if (limit > full_limit)
        limit = full_limit;
    return limit;
}

/* Fill one family.  Returns count written. */
static int emissive_material_fill_family_(uint8_t want_surface,
                                          uint8_t want_spawn,
                                          int family_limit,
                                          bool view_lod,
                                          float family_alpha_mul,
                                          float intensity_cvar,
                                          float range_clamp,
                                          float range_scale,
                                          float dynamic_radius_scale,
                                          const vec3_t vieworg,
                                          float flicker_amt,
                                          float time_s,
                                          bool pvs_gate,
                                          const visrow_t *vis,
                                          vec4_t out_origins[],
                                          vec4_t out_colors[],
                                          int *out_overflow,
                                          int *out_skipped_pvs)
{
    int chosen[EMISSIVE_MATERIAL_UBO_MAX];
    int chosen_count = 0;
    int overflow_count = 0;
    int skipped_pvs = 0;
    int eligible_idx[EMISSIVE_CACHE_HARD_CAP];
    float eligible_score[EMISSIVE_CACHE_HARD_CAP];
    bool selected[EMISSIVE_CACHE_HARD_CAP] = { false };
    int eligible_count = 0;

    /* Build the eligible list once so PVS skip diagnostics are not counted
     * repeatedly by the per-kind quota pass below. */
    for (int i = 0; i < s_source_count; i++) {
        const emissive_source_t *src = &s_sources[i];
        bool eligible = false;
        if (src->kind == EMISSIVE_KIND_SURFACE && want_surface) eligible = true;
        if (src->kind == EMISSIVE_KIND_SPAWN   && want_spawn)   eligible = true;
        if (!eligible) continue;
        if (pvs_gate && vis) {
            if (src->cluster < 0) { skipped_pvs++; continue; }
            if (!Q_IsBitSet(vis->b, src->cluster)) { skipped_pvs++; continue; }
        }

        float score = emissive_material_priority_(src);
        if (view_lod) {
            float eff_r = src->base_radius * range_scale;
            if (eff_r > range_clamp) eff_r = range_clamp;
            eff_r *= dynamic_radius_scale;
            if (eff_r < 8.0f) eff_r = 8.0f;

            vec3_t d;
            VectorSubtract(src->origin, vieworg, d);
            float dist2 = DotProduct(d, d);
            float keep_r = eff_r + 1024.0f;
            if (dist2 > keep_r * keep_r)
                continue;

            float dist = sqrtf(dist2);
            float near_t = 1.0f - dist / keep_r;
            if (near_t < 0.0f) near_t = 0.0f;
            if (near_t > 1.0f) near_t = 1.0f;
            score += near_t * 100000.0f;
        }

        eligible_idx[eligible_count] = i;
        eligible_score[eligible_count] = score;
        eligible_count++;
    }

    if (family_limit > EMISSIVE_MATERIAL_UBO_MAX)
        family_limit = EMISSIVE_MATERIAL_UBO_MAX;
    if (family_limit < 0)
        family_limit = 0;

    /* Each material family contains one real source class: visible emissive
     * BSP surfaces for map lights, or opt-in spawn support geometry. */
    while (chosen_count < family_limit) {
        int best = -1;
        float best_score = -1.0f;
        for (int v = 0; v < eligible_count; v++) {
            if (selected[v]) continue;
            if (eligible_score[v] > best_score) {
                best_score = eligible_score[v];
                best = v;
            }
        }
        if (best < 0) break;
        selected[best] = true;
        chosen[chosen_count++] = eligible_idx[best];
    }

    if (eligible_count > chosen_count)
        overflow_count = eligible_count - chosen_count;

    /* Pack selected sources into UBO arrays.
     *
     * v4 bug fix 2026-05-27 (PO smoke 19:27) — `origin.w` is now PURELY
     * geometric (base_radius * range_scale, clamped to range_cvar).
     * Intensity / strength / flicker / fade go into the COLOR amplitude
     * so the GLSL helper's `color * fade * alpha_v` math sees them as
     * brightness, not radius shrinkage.  Previously the multi-factor
     * `radius = eff_r * strength` made spawn markers visually clipped
     * (effective ~92 wu instead of intended 112 wu at PO's `range_scale
     * 0.70`). */
    for (int n = 0; n < chosen_count; n++) {
        const emissive_source_t *src = &s_sources[chosen[n]];
        float eff_r = src->base_radius * range_scale;
        if (eff_r > range_clamp) eff_r = range_clamp;
        eff_r *= dynamic_radius_scale;
        if (eff_r < 8.0f) eff_r = 8.0f;
        float flick = (flicker_amt > 0.001f)
                    ? emissive_flicker_(src->seed, time_s, flicker_amt) : 1.0f;
        /* Color amplitude carries intensity / strength / family
         * multiplier.  GLSL: `acc += colors[i].rgb * (fade * alpha_v)`. */
        float amp = src->base_strength * intensity_cvar * flick * family_alpha_mul;
        if (amp < 0.0f) amp = 0.0f;

        out_origins[n][0] = src->origin[0];
        out_origins[n][1] = src->origin[1];
        out_origins[n][2] = src->origin[2];
        out_origins[n][3] = eff_r;
        out_colors[n][0]  = src->color[0] * amp;
        out_colors[n][1]  = src->color[1] * amp;
        out_colors[n][2]  = src->color[2] * amp;
        out_colors[n][3]  = 1.0f;  /* active flag */
    }
    for (int n = chosen_count; n < family_limit; n++) {
        Vector4Set(out_origins[n], 0.0f, 0.0f, 0.0f, 0.0f);
        Vector4Set(out_colors[n],  0.0f, 0.0f, 0.0f, 0.0f);
    }

    *out_overflow = overflow_count;
    if (out_skipped_pvs)
        *out_skipped_pvs = skipped_pvs;
    return chosen_count;
}

void CL_EmissiveLights_GetMaterialUBO(vec4_t map_origins[128],
                                      vec4_t map_colors[128],
                                      vec4_t map_meta,
                                      vec4_t spawn_origins[32],
                                      vec4_t spawn_colors[32],
                                      vec4_t spawn_meta)
{
    s_last_material_map_count    = 0;
    s_last_material_spawn_count  = 0;
    s_last_material_map_overflow = 0;
    s_last_material_spawn_overflow = 0;
    s_last_material_map_limit = 0;
    s_last_material_spawn_limit = 0;
    Vector4Set(map_meta,   0.0f, 1.0f, 1.0f, 0.0f);
    Vector4Set(spawn_meta, 0.0f, 1.0f, 1.0f, 0.0f);
    for (int n = 0; n < EMISSIVE_MATERIAL_MAP_UBO_SIZE; n++) {
        Vector4Set(map_origins[n],   0.0f, 0.0f, 0.0f, 0.0f);
        Vector4Set(map_colors[n],    0.0f, 0.0f, 0.0f, 0.0f);
    }
    for (int n = 0; n < EMISSIVE_MATERIAL_SPAWN_UBO_SIZE; n++) {
        Vector4Set(spawn_origins[n], 0.0f, 0.0f, 0.0f, 0.0f);
        Vector4Set(spawn_colors[n],  0.0f, 0.0f, 0.0f, 0.0f);
    }

    if (cl_esports_mode == ESPORTS_MAXIMUM || !gl_emissive_lights || !gl_emissive_lights->integer) return;
    if (s_source_count <= 0) return;
    cvar_t *dyn = emissive_find_cvar_ref_(&gl_dynamic_ref, "gl_dynamic");
    if (dyn && dyn->integer == 0) return;

    const bool en_surf  = gl_emissive_lights_surfaces     ? gl_emissive_lights_surfaces->integer  : 1;
    const bool en_spawn = gl_emissive_lights_spawn_points ? gl_emissive_lights_spawn_points->integer : 0;
    const float intensity_cvar = gl_emissive_lights_intensity
                                 ? Q_clipf(gl_emissive_lights_intensity->value, 0.0f, 5.0f) : 1.0f;
    const float range_clamp    = gl_emissive_lights_range
                                 ? Q_clipf(gl_emissive_lights_range->value, 64.0f, 4096.0f) : 512.0f;
    const float range_scale    = gl_emissive_lights_range_scale
                                 ? Q_clipf(gl_emissive_lights_range_scale->value, 0.1f, 4.0f) : 1.0f;
    const float flicker_amt    = gl_emissive_lights_flicker
                                 ? Q_clipf(gl_emissive_lights_flicker->value, 0.0f, 1.0f) : 0.08f;
    const bool  pvs_gate       = gl_emissive_lights_pvs_gate
                                 ? !!gl_emissive_lights_pvs_gate->integer : false;
    cvar_t *dyn_radius_cvar = emissive_find_cvar_ref_(&gl_dynamic_radius_ref, "gl_dynamic_radius");
    cvar_t *dyn_soft_cvar = emissive_find_cvar_ref_(&gl_dynamic_softness_ref, "gl_dynamic_softness");
    cvar_t *dyn_alpha_cvar = emissive_find_cvar_ref_(&gl_dynamic_alpha_ref, "gl_dynamic_alpha");
    const float dyn_radius = dyn_radius_cvar ? Q_clipf(dyn_radius_cvar->value, 0.2f, 10.0f) : 1.0f;
    const float dyn_softness = dyn_soft_cvar ? Q_clipf(dyn_soft_cvar->value, 0.1f, 5.0f) : 1.0f;
    const float dyn_alpha = dyn_alpha_cvar ? Q_clipf(dyn_alpha_cvar->value, 0.0f, 1.0f) : 1.0f;
    if (intensity_cvar <= 0.001f) return;
    if (dyn_alpha <= 0.001f) return;

    const float time_s = cl.time * 0.001f;

    /* Optional PVS gate also applied here (v4 bug fix 2026-05-27 —
     * previously only the V_AddLight path consulted pvs_gate, the
     * material UBO ignored it so PO toggling the cvar saw no effect
     * on lit floor pools). */
    visrow_t vis;
    int c1 = -1, c2 = -1;
    bool has_vis = false;
    if (pvs_gate) {
        has_vis = emissive_build_view_vis_(cl.bsp, cl.refdef.vieworg, &vis, &c1, &c2);
    }
    s_last_view_cluster1 = c1;
    s_last_view_cluster2 = c2;

    int pvs_skipped_map = 0;
    int pvs_skipped_spawn = 0;
    int map_limit = emissive_material_effective_limit_(
        EMISSIVE_MATERIAL_MAP_UBO_SIZE, false);
    int spawn_limit = emissive_material_effective_limit_(
        EMISSIVE_MATERIAL_SPAWN_UBO_SIZE, true);
    bool map_view_lod = map_limit < EMISSIVE_MATERIAL_MAP_UBO_SIZE;
    bool spawn_view_lod = spawn_limit < EMISSIVE_MATERIAL_SPAWN_UBO_SIZE;
    s_last_material_map_limit = map_limit;
    s_last_material_spawn_limit = spawn_limit;

    /* Map family: visible non-warp emissive surfaces only. */
    int map_count = emissive_material_fill_family_(
        en_surf, 0,
        map_limit,
        map_view_lod,
        1.0f, intensity_cvar, range_clamp, range_scale,
        dyn_radius,
        cl.refdef.vieworg,
        flicker_amt, time_s,
        pvs_gate, has_vis ? &vis : NULL,
        map_origins, map_colors,
        &s_last_material_map_overflow,
        &pvs_skipped_map);
    s_last_material_map_count = map_count;
    Vector4Set(map_meta, (float)map_count, dyn_softness, dyn_alpha, 0.0f);

    /* Spawn family. */
    int spawn_count = emissive_material_fill_family_(
        0, en_spawn,
        spawn_limit,
        spawn_view_lod,
        1.0f, intensity_cvar, range_clamp, range_scale,
        dyn_radius,
        cl.refdef.vieworg,
        flicker_amt, time_s,
        pvs_gate, has_vis ? &vis : NULL,
        spawn_origins, spawn_colors,
        &s_last_material_spawn_overflow,
        &pvs_skipped_spawn);
    s_last_material_spawn_count = spawn_count;
    Vector4Set(spawn_meta, (float)spawn_count, dyn_softness, dyn_alpha, 0.0f);

    s_last_skipped_pvs = pvs_skipped_map + pvs_skipped_spawn;
}

/* ------------------------------------------------------------------ */
/* Diagnostics                                                        */
/* ------------------------------------------------------------------ */

static void emissive_lights_info_f(void)
{
    cvar_t *dyn = emissive_find_cvar_ref_(&gl_dynamic_ref, "gl_dynamic");
    cvar_t *dyn_radius_cvar = emissive_find_cvar_ref_(&gl_dynamic_radius_ref, "gl_dynamic_radius");
    cvar_t *dyn_soft_cvar = emissive_find_cvar_ref_(&gl_dynamic_softness_ref, "gl_dynamic_softness");
    cvar_t *dyn_alpha_cvar = emissive_find_cvar_ref_(&gl_dynamic_alpha_ref, "gl_dynamic_alpha");

    Com_Printf("emissive map lights (v4.2 visible-sources-only):\n");
    Com_Printf("  master=%d surfaces=%d spawn=%d pvs_gate=%d\n",
               gl_emissive_lights         ? gl_emissive_lights->integer : 0,
               gl_emissive_lights_surfaces ? gl_emissive_lights_surfaces->integer : 1,
               gl_emissive_lights_spawn_points ? gl_emissive_lights_spawn_points->integer : 0,
               gl_emissive_lights_pvs_gate ? gl_emissive_lights_pvs_gate->integer : 0);
    int n_surf = 0, n_spawn = 0;
    for (int i = 0; i < s_source_count; i++) {
        switch (s_sources[i].kind) {
        case EMISSIVE_KIND_SURFACE: n_surf++; break;
        case EMISSIVE_KIND_SPAWN:   n_spawn++; break;
        }
    }
    Com_Printf("  cached=%d (surf=%d, spawn=%d) skipped_cache=%d "
               "ignored_compiler_light=%d\n",
               s_source_count, n_surf, n_spawn, s_skipped_cache,
               s_ignored_compiler_lights);
    Com_Printf("  last frame: eligible=%d emitted=%d fading=%d slots_avail=%d\n",
               s_last_eligible, s_last_emitted, s_last_fading, s_last_available_slots);
    Com_Printf("    skipped_pvs=%d skipped_budget=%d skipped_gate=%d\n",
               s_last_skipped_pvs, s_last_skipped_budget, s_last_skipped_gate);
    Com_Printf("  material UBO (v4.1 B-prime): map=%d/%d overflow=%d  spawn=%d/%d overflow=%d  selection=%s\n",
               s_last_material_map_count,
               s_last_material_map_limit,
               s_last_material_map_overflow,
               s_last_material_spawn_count,
               s_last_material_spawn_limit,
               s_last_material_spawn_overflow,
               (s_last_material_map_limit < EMISSIVE_MATERIAL_MAP_UBO_SIZE
             || s_last_material_spawn_limit < EMISSIVE_MATERIAL_SPAWN_UBO_SIZE)
               ? "avfx_lod_view_near" : "static_no_camera");
    if (gl_emissive_lights_pvs_gate && gl_emissive_lights_pvs_gate->integer) {
        Com_Printf("  view cluster1=%d cluster2=%d\n",
                   s_last_view_cluster1, s_last_view_cluster2);
    }
    Com_Printf("  intensity=%.2f range=%.0f range_scale=%.2f flicker=%.2f fade_ms=%d\n",
               gl_emissive_lights_intensity ? gl_emissive_lights_intensity->value : 0.85f,
               gl_emissive_lights_range ? gl_emissive_lights_range->value : 320.0f,
               gl_emissive_lights_range_scale ? gl_emissive_lights_range_scale->value : 1.6f,
               gl_emissive_lights_flicker ? gl_emissive_lights_flicker->value : 0.0f,
               gl_emissive_lights_fade_ms ? gl_emissive_lights_fade_ms->integer : 275);
    Com_Printf("  dynamic gate=%d radius=%.2f softness=%.2f alpha=%.2f\n",
               dyn ? dyn->integer : -1,
               dyn_radius_cvar ? dyn_radius_cvar->value : 1.0f,
               dyn_soft_cvar ? dyn_soft_cvar->value : 1.0f,
               dyn_alpha_cvar ? dyn_alpha_cvar->value : 1.0f);
    Com_Printf("  max_sources=%d max_active=%d effective_active=%d cached_map=%s\n",
               gl_emissive_lights_max_sources ? gl_emissive_lights_max_sources->integer : 1024,
               gl_emissive_lights_max_active ? gl_emissive_lights_max_active->integer : 128,
               s_last_effective_active_cap,
               s_cached_map[0] ? s_cached_map : "(none)");

    if (gl_emissive_lights_debug && gl_emissive_lights_debug->integer >= 2) {
        Com_Printf("  per-source dump (subkind=classname):\n");
        static const char *sub_label[] = {
            "surf",
            "ip_start",
            "ip_dm",
            "ip_coop",
            "telep_dest",
            "spawn_pad",
        };
        for (int i = 0; i < s_source_count; i++) {
            const emissive_source_t *src = &s_sources[i];
            const char *sub_s = (src->subkind < EMISSIVE_SUB_COUNT) ? sub_label[src->subkind] : "?";
            float p = emissive_priority_(src);
            Com_Printf("    [%3d] %-10s origin=(%7.1f %7.1f %7.1f) cluster=%4d "
                       "radius=%.0f strength=%.2f priority=%.1f active_t=%.2f\n",
                       i, sub_s,
                       src->origin[0], src->origin[1], src->origin[2],
                       src->cluster,
                       src->base_radius, src->base_strength, p, src->active_t);
        }
    }
}

static int q2prox_reset_cvar_list_(const char *const *names)
{
    int reset = 0;
    for (const char *const *p = names; *p; p++) {
        cvar_t *var = Cvar_FindVar(*p);
        if (!var) continue;
        if (var->flags & (CVAR_CUSTOM | CVAR_ROM)) continue;
        Cvar_SetByVar(var, var->default_string, FROM_CODE);
        reset++;
    }
    return reset;
}

static void q2prox_dynamic_lighting_defaults_f(void)
{
    static const char *const names[] = {
        "gl_dynamic",
        "gl_dynamic_dark_boost",
        "gl_dynamic_radius",
        "gl_dynamic_softness",
        "gl_dynamic_alpha",
        "cl_q2prox_spark_dlight",
        "gl_emissive_lights",
        "gl_emissive_lights_surfaces",
        "gl_emissive_lights_spawn_points",
        "gl_emissive_lights_intensity",
        "gl_emissive_lights_range",
        "gl_emissive_lights_range_scale",
        "gl_emissive_lights_flicker",
        "gl_emissive_lights_fade_ms",
        "gl_emissive_lights_pvs_gate",
        "gl_emissive_lights_max_active",
        "gl_emissive_lights_max_sources",
        "gl_shadows",
        "gl_shadows_light_occlusion",
        NULL,
    };
    int n = q2prox_reset_cvar_list_(names);
    Com_Printf("Q2PRO-X dynamic lighting: %d cvar%s reset to defaults.\n",
               n, n == 1 ? "" : "s");
}

/* ------------------------------------------------------------------ */
/* Init                                                               */
/* ------------------------------------------------------------------ */

void CL_EmissiveLights_Init(void)
{
    const int F = CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL;

    gl_emissive_lights              = Cvar_Get("gl_emissive_lights",              "0",     F);
    gl_emissive_lights_surfaces     = Cvar_Get("gl_emissive_lights_surfaces",     "0",     F);
    gl_emissive_lights_spawn_points = Cvar_Get("gl_emissive_lights_spawn_points", "1",     F);
    gl_emissive_lights_intensity    = Cvar_Get("gl_emissive_lights_intensity",    "0.850000", F);
    gl_emissive_lights_range        = Cvar_Get("gl_emissive_lights_range",        "320",   F);
    gl_emissive_lights_range_scale  = Cvar_Get("gl_emissive_lights_range_scale",  "1.600000", F);
    gl_emissive_lights_flicker      = Cvar_Get("gl_emissive_lights_flicker",      "0",     F);
    gl_emissive_lights_dark_adapt   = Cvar_Get("gl_emissive_lights_dark_adapt",   "1.0",   F);
    gl_emissive_lights_max_sources  = Cvar_Get("gl_emissive_lights_max_sources",  "1024",  F);
    gl_emissive_lights_max_active   = Cvar_Get("gl_emissive_lights_max_active",   "128",   F);
    gl_emissive_lights_fade_ms      = Cvar_Get("gl_emissive_lights_fade_ms",      "275",   F);
    gl_emissive_lights_pvs_gate     = Cvar_Get("gl_emissive_lights_pvs_gate",     "0",     F);
    gl_emissive_lights_debug        = Cvar_Get("gl_emissive_lights_debug",        "0",     0);

    gl_dynamic_ref = Cvar_FindVar("gl_dynamic");
    gl_dynamic_radius_ref = Cvar_FindVar("gl_dynamic_radius");
    gl_dynamic_softness_ref = Cvar_FindVar("gl_dynamic_softness");
    gl_dynamic_alpha_ref = Cvar_FindVar("gl_dynamic_alpha");

    Cmd_AddCommand("emissive_lights_info", emissive_lights_info_f);
    Cmd_AddCommand("q2prox_dynamic_lighting_defaults", q2prox_dynamic_lighting_defaults_f);
}
