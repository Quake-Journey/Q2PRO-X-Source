/*
 * Item animation: the refresh resolver — see item_pose.h.
 *
 * Once per R_RenderFrame and per pickup id:
 *   1. measure the model the base draw really uses: frame bounds x the final
 *      item scale (with its MD5 replacement), upright models only;
 *   2. reduce the requested amount to the hard limits (ItemPose_SafeAmount),
 *      cut the rise to the room under a lower ceiling — the map's, cached per
 *      spot, and every door, lift or train above it, every frame — and build
 *      the pose:
 *      lift plus a vertical scale about the lowest point of the resting
 *      model, horizontal 1/sqrt;
 *   3. test the ordinary mesh from the current eye, using the map PVS,
 *      area bits, solid world and all drawn brush models. A hop, an enlarged
 *      shell or a symbol cannot establish visibility;
 *   4. ease in over IP_EASE_SEC, drop immediately on loss of visibility,
 *      and write the same result into every record of that id: the base
 *      draw, its shell, highlights, glow, shadow and reflections draw one pose.
 */

#include "gl.h"
#include "common/cmodel.h"
#include "refresh/item_pose_math.h"
#include "refresh/q2prox_bsp_tess.h"
#include "item_pose.h"

#define IP_MAX_IDS          128     /* pickups resolved per frame */
#define IP_EASE_SEC         0.25f   /* ease in only */
#define IP_CEILING_GAP      0.25f   /* the hop stops this far below a ceiling */
#define IP_MAX_TILT         0.5f    /* degrees of pitch / roll still upright */
#define IP_MAX_LEAFS        64
#define IP_MAX_BRUSHES      MAX_ENTITIES     /* drawn doors, lifts, trains per frame */

/* What a hop may not rise into: every drawn brush (area portals and clip
 * brushes are never drawn). */
#define IP_ROOM_MASK        (MASK_ALL & ~(CONTENTS_AREAPORTAL | CONTENTS_PLAYERCLIP \
                                          | CONTENTS_MONSTERCLIP | CONTENTS_PROJECTILECLIP))

typedef struct {
    uint32_t                id;
    entity_t                *primary;       /* the base draw: its model is measured */
    r_item_pose_result_t    result;
    float                   vscale, dz;     /* full pose */
    float                   applied_vscale; /* after the ease; 0 = ordinary */
    float                   applied_dz;
    vec3_t                  env[2];         /* every pose of the cycle, world */
    vec3_t                  mb[2];          /* measured model-space bounds (unscaled) */
    float                   dist2;
    bool                    measured;
    bool                    ceiling;        /* rise limited by the room above */
    float                   radius, height; /* measured, for the report */
    float                   oz, zmax;       /* ordinary origin z, model top above it */
    float                   rest_top;       /* resting model top without the bob, world z */
    float                   room;           /* room above rest_top this frame, -1 = not asked */
    float                   up;             /* highest top growth of this frame's cycle */
} ip_slot_t;

/* The room above one pickup, kept while its spot and hop stay the same. */
typedef struct {
    float           key[12];
    float           room;
} ip_room_t;

typedef struct {
    bool            all;                    /* no vis data: every leaf may be seen */
    visrow_t        row;
} ip_pvs_t;

/* A drawn brush entity at its drawn transform, with world bounds that hold it. */
typedef struct {
    const mnode_t   *headnode;
    vec3_t          origin, angles;
    vec3_t          absmin, absmax;
    bool            rotated;                /* any angle: the swept box becomes a square */
    bool            tilted;                 /* pitch or roll: a cube */
} ip_brush_t;

static cvar_t               *gl_item_pose_debug;

static ip_slot_t            ip_slots[IP_MAX_IDS];
static int                  ip_num_slots;
static uint32_t             ip_frame;
static uint32_t             ip_slot_stamp[MAX_EDICTS + 1];
static uint8_t              ip_slot_index[MAX_EDICTS + 1];
static float                ip_blend[MAX_EDICTS + 1];
static float                ip_seen_time[MAX_EDICTS + 1];
static ip_room_t            ip_room[MAX_EDICTS + 1];
static float                ip_last_time;
static const void           *ip_last_world;
static ip_brush_t           ip_brushes[IP_MAX_BRUSHES];
static int                  ip_num_brushes;

static r_item_pose_stats_t  ip_last, ip_total;

/* ---------------------------------------------------------------- slots */

static ip_slot_t *ip_find(uint32_t id)
{
    if (id == 0 || id > MAX_EDICTS || ip_slot_stamp[id] != ip_frame)
        return NULL;
    return &ip_slots[ip_slot_index[id]];
}

static ip_slot_t *ip_add(uint32_t id)
{
    ip_slot_t *slot = ip_find(id);

    if (slot || id == 0 || id > MAX_EDICTS)
        return slot;
    if (ip_num_slots >= IP_MAX_IDS)
        return NULL;
    slot = &ip_slots[ip_num_slots];
    memset(slot, 0, sizeof(*slot));
    slot->id = id;
    slot->result = R_ITEM_POSE_V_MODEL;
    slot->room = -1;
    ip_slot_stamp[id] = ip_frame;
    ip_slot_index[id] = (uint8_t)ip_num_slots++;
    return slot;
}

/* ---------------------------------------------------------------- measurement */

static bool ip_tilted(float a)
{
    float m = fmodf(fabsf(a), 360.0f);
    return m > IP_MAX_TILT && m < 360.0f - IP_MAX_TILT;
}

static unsigned ip_frame_index(const model_t *model, unsigned frame)
{
    if (glr.fd.extended)
        return frame % model->numframes;
    return frame < (unsigned)model->numframes ? frame : 0;
}

#if USE_MD5
/* MD5 replacement bounds per (model, frame): skinned once, then reused. */
typedef struct {
    const model_t   *model;
    unsigned        sequence;
    unsigned        frame;
    bool            ok;
    vec3_t          b[2];
} ip_md5_bounds_t;

static ip_md5_bounds_t  ip_md5_cache[64];
static unsigned         ip_md5_next;

static bool ip_md5_frame_bounds(const model_t *model, unsigned frame, vec3_t b[2])
{
    ip_md5_bounds_t *c;

    for (unsigned i = 0; i < q_countof(ip_md5_cache); i++) {
        c = &ip_md5_cache[i];
        if (c->model == model && c->sequence == model->registration_sequence && c->frame == frame) {
            VectorCopy(c->b[0], b[0]);
            VectorCopy(c->b[1], b[1]);
            return c->ok;
        }
    }
    c = &ip_md5_cache[ip_md5_next++ % q_countof(ip_md5_cache)];
    c->model = model;
    c->sequence = model->registration_sequence;
    c->frame = frame;
    c->ok = R_Md5FrameBounds(model, frame, c->b[0], c->b[1]);
    VectorCopy(c->b[0], b[0]);
    VectorCopy(c->b[1], b[1]);
    return c->ok;
}
#endif

static void ip_add_bounds(vec3_t b[2], const vec3_t mins, const vec3_t maxs)
{
    for (int k = 0; k < 3; k++) {
        b[0][k] = min(b[0][k], mins[k]);
        b[1][k] = max(b[1][k], maxs[k]);
    }
}

/* Model-space bounds of everything this record can draw: the lerped MD2/MD3
 * frames and, when a replacement skeleton may be drawn at this distance, its
 * skinned frames too.  False when the drawn geometry cannot be measured. */
static bool ip_frame_bounds(const entity_t *e, const model_t *model, vec3_t b[2])
{
    const unsigned nfi = ip_frame_index(model, e->frame);
    const unsigned ofi = ip_frame_index(model, e->oldframe);
    const maliasframe_t *nf = &model->frames[nfi];
    const maliasframe_t *of = &model->frames[ofi];

    VectorCopy(nf->bounds[0], b[0]);
    VectorCopy(nf->bounds[1], b[1]);
    if (e->backlerp != 0)
        ip_add_bounds(b, of->bounds[0], of->bounds[1]);
#if USE_MD5
    if (model->skeleton && gl_md5_use->integer) {
        vec3_t m[2];
        if (!ip_md5_frame_bounds(model, nfi, m))
            return false;
        ip_add_bounds(b, m[0], m[1]);
        if (e->backlerp != 0) {
            if (!ip_md5_frame_bounds(model, ofi, m))
                return false;
            ip_add_bounds(b, m[0], m[1]);
            /* joint interpolation between two skinned frames may bulge */
            for (int k = 0; k < 3; k++) {
                b[0][k] -= 1;
                b[1][k] += 1;
            }
        }
    }
#endif
    return true;
}

// The map entity is a pivot, not the visible center. A pickup can be
// suspended above it (rotating weapons), or rest below it (ammo). Keep
// yaw out of a camera-facing symbol, but use the real pose, including
// the hop already applied to origin and the stretch about this pivot.
bool R_ItemSymbolRect(const entity_t *e, vec3_t center, float *half_w, float *half_h)
{
    if (!e->item_symbol_visible || !e->item_symbol || !e->model || (e->model & BIT(31))) return false;
    const model_t *model=MOD_ForHandle(e->model);
    if (!model || model->type!=MOD_ALIAS || model->numframes<1) return false;
    const image_t *image=IMG_ForHandle(e->item_symbol);
    if (!image->width || !image->height) return false;
    vec3_t bounds[2];
    if (!ip_frame_bounds(e,model,bounds)) {
        const maliasframe_t *fr=&model->frames[ip_frame_index(model,e->frame)];
        VectorCopy(fr->bounds[0],bounds[0]);
        VectorCopy(fr->bounds[1],bounds[1]);
    }
    const float s=e->scale>0 ? e->scale : 1;
    const float v=e->item_pose.vscale>0 ? e->item_pose.vscale : 1;
    // Bound padding compensation for replacement artwork with sparse alpha.
    const float span = image->icon_span > 0 ? max(image->icon_span, 0.5f) : 1;
    const float unit = .5f * s * e->item_symbol_size / (max(image->width, image->height) * span);
    *half_w=image->width*unit/sqrtf(v);
    *half_h=image->height*unit*v;
    VectorCopy(e->origin,center);
    center[2]+=.5f*(bounds[0][2]+bounds[1][2])*s*v;
    // At large sizes avoid cutting the bottom off against the supporting
    // floor. Preserve the same lift throughout a hop, even for ammo boxes.
    if (*half_h>.5f*(bounds[1][2]-bounds[0][2])*s*v) {
        float bottom=e->origin[2]+bounds[0][2]*s*v;
        if (bounds[0][2]>-15 && gl_static.world.cache) {
            trace_t tr;
            vec3_t end;
            VectorCopy(center,end);
            end[2]-=*half_h+.25f;
            CM_BoxTrace(&tr,center,end,vec3_origin,vec3_origin,gl_static.world.cache->nodes,
                        MASK_SOLID,glr.fd.extended);
            if (!tr.startsolid) bottom=min(bottom,tr.endpos[2]);
        }
        center[2]=max(center[2],bottom+*half_h+.25f);
    }
    return true;
}

static r_item_pose_result_t ip_measure(const entity_t *e, float *radius, float *zmin, float *zmax,
                                       vec3_t mb[2])
{
    const model_t *model;
    vec3_t b[2];
    float s, r = 0;

    if (e->model & BIT(31))
        return R_ITEM_POSE_V_MODEL;
    model = MOD_ForHandle(e->model);
    if (!model || model->type != MOD_ALIAS || model->numframes < 1)
        return R_ITEM_POSE_V_MODEL;
    if (ip_tilted(e->angles[PITCH]) || ip_tilted(e->angles[ROLL]))
        return R_ITEM_POSE_V_TILT;
    if (!ip_frame_bounds(e, model, b))
        return R_ITEM_POSE_V_MODEL;
    VectorCopy(b[0], mb[0]);
    VectorCopy(b[1], mb[1]);
    s = e->scale ? e->scale : 1.0f;
    for (int i = 0; i < 2; i++)                 /* yaw-invariant radius */
        for (int j = 0; j < 2; j++)
            r = max(r, sqrtf(b[i][0] * b[i][0] + b[j][1] * b[j][1]));
    *radius = r * s;
    *zmin = b[0][2] * s;
    *zmax = b[1][2] * s;
    if (!isfinite(*radius) || !isfinite(*zmin) || !isfinite(*zmax) || *zmax < *zmin)
        return R_ITEM_POSE_V_MODEL;
    return R_ITEM_POSE_PERMITTED;
}

/* Footprint of the model box at the entity's current yaw, about its origin:
 * x0, x1, y0, y1. */
static void ip_footprint(const entity_t *e, const vec3_t mb[2], float f[4])
{
    const float s = e->scale ? e->scale : 1.0f;
    vec3_t ax[3];

    AnglesToAxis(e->angles, ax);
    f[0] = f[2] = 1e9f;
    f[1] = f[3] = -1e9f;
    for (int i = 0; i < 2; i++) {
        for (int j = 0; j < 2; j++) {
            const float x = mb[i][0] * s, y = mb[j][1] * s;
            const float wx = x * ax[0][0] + y * ax[1][0], wy = x * ax[0][1] + y * ax[1][1];
            f[0] = min(f[0], wx);
            f[1] = max(f[1], wx);
            f[2] = min(f[2], wy);
            f[3] = max(f[3], wy);
        }
    }
}

/* ---------------------------------------------------------------- visibility */

/* The eye's PVS exactly as GL_MarkLeaves takes it (the eye's cluster and the
 * one 16 units across a water surface). */
static void ip_eye_pvs(const vec3_t eye, ip_pvs_t *pvs)
{
    const bsp_t *bsp = gl_static.world.cache;
    const mleaf_t *leaf = BSP_PointLeaf(bsp->nodes, eye);
    int cluster1, cluster2;
    vec3_t tmp;

    cluster1 = cluster2 = leaf->cluster;
    VectorCopy(eye, tmp);
    tmp[2] += leaf->contents[0] ? 16 : -16;
    leaf = BSP_PointLeaf(bsp->nodes, tmp);
    if (!(leaf->contents[0] & CONTENTS_SOLID))
        cluster2 = leaf->cluster;

    pvs->all = !bsp->vis || cluster1 == -1;
    if (pvs->all)
        return;
    BSP_ClusterVis(bsp, &pvs->row, cluster1, DVIS_PVS);
    if (cluster2 != cluster1 && cluster2 != -1) {
        visrow_t row2;
        BSP_ClusterVis(bsp, &row2, cluster2, DVIS_PVS);
        for (int i = 0; i < VIS_FAST_LONGS(bsp->visrowsize); i++)
            pvs->row.l[i] |= row2.l[i];
    }
}

/* Any leaf the box touches is in the PVS. */
static bool ip_in_pvs(const ip_pvs_t *pvs, const vec3_t box[2])
{
    const bsp_t *bsp = gl_static.world.cache;
    const mleaf_t *leafs[IP_MAX_LEAFS];
    int n;

    if (pvs->all)
        return true;
    n = CM_BoxLeafs_headnode(box[0], box[1], leafs, IP_MAX_LEAFS, bsp->nodes, NULL);
    if (n >= IP_MAX_LEAFS)
        return true;
    for (int i = 0; i < n; i++)
        if (leafs[i]->cluster != -1 && Q_IsBitSet(pvs->row.b, leafs[i]->cluster))
            return true;
    return false;
}

/* ---------------------------------------------------------------- resolve */

static void ip_reset_history(void)
{
    memset(ip_blend, 0, sizeof(ip_blend));
    memset(ip_seen_time, 0, sizeof(ip_seen_time));
    memset(ip_room, 0, sizeof(ip_room));
}

/* Both ceiling sweeps go up from the resting model's top with the footprint of
 * the whole hop (`mins`/`maxs`, about the origin).  Where that footprint
 * already starts inside something — a wall or a door beside the pickup that it
 * only grazes — the sweep is repeated with the core of the model's own
 * footprint (`cmins`/`cmaxs`): free there means the obstacle is beside and the
 * core finds the ceiling above; solid there means it reaches into the pickup
 * and leaves no room. */

/* Room above the resting top against the map (world units, at most `dist`).
 * Swept once per spot. */
static float ip_headroom(uint32_t id, const entity_t *e, float top_z, const vec3_t mins,
                         const vec3_t maxs, const vec3_t cmins, const vec3_t cmaxs, float dist)
{
    const bsp_t *bsp = gl_static.world.cache;
    const float key[12] = { e->origin[0], e->origin[1], top_z, mins[0], mins[1], maxs[0], maxs[1], dist,
                            cmins[0], cmins[1], cmaxs[0], cmaxs[1] };
    ip_room_t *c = &ip_room[id];
    vec3_t start, end;
    trace_t tr;

    if (!memcmp(c->key, key, sizeof(key)))
        return c->room;
    VectorSet(start, e->origin[0], e->origin[1], top_z);
    VectorSet(end, start[0], start[1], top_z + dist);
    CM_BoxTrace(&tr, start, end, mins, maxs, bsp->nodes, IP_ROOM_MASK, glr.fd.extended);
    ip_last.room_traces++;
    if (tr.startsolid || tr.allsolid) {
        CM_BoxTrace(&tr, start, end, cmins, cmaxs, bsp->nodes, IP_ROOM_MASK, glr.fd.extended);
        ip_last.room_traces++;
    }
    memcpy(c->key, key, sizeof(key));
    c->room = (tr.startsolid || tr.allsolid) ? 0 : tr.fraction * dist;
    return c->room;
}

/* Every drawn brush entity this frame (doors, lifts, trains, walls that move). */
static void ip_build_brushes(void)
{
    const bsp_t *bsp = gl_static.world.cache;

    ip_num_brushes = 0;
    for (int i = 0; i < glr.fd.num_entities && ip_num_brushes < IP_MAX_BRUSHES; i++) {
        const entity_t *e = &glr.fd.entities[i];
        const int index = ~e->model;
        const mmodel_t *m;
        ip_brush_t *b;

        if (!(e->model & BIT(31)) || index < 1 || index >= bsp->nummodels)
            continue;
        m = &bsp->models[index];
        b = &ip_brushes[ip_num_brushes++];
        b->headnode = m->headnode;
        VectorCopy(e->origin, b->origin);
        VectorCopy(e->angles, b->angles);
        b->rotated = !VectorEmpty(e->angles);
        b->tilted = e->angles[PITCH] != 0 || e->angles[ROLL] != 0;
        for (int k = 0; k < 3; k++) {
            b->absmin[k] = e->origin[k] + (b->rotated ? -m->radius : m->mins[k]);
            b->absmax[k] = e->origin[k] + (b->rotated ? m->radius : m->maxs[k]);
        }
    }
}

static bool ip_point_visible(const ip_pvs_t *pvs, const vec3_t point)
{
    const bsp_t *world = gl_static.world.cache;
    const mleaf_t *leaf = BSP_PointLeaf(world->nodes, point);
    const float *eye = glr.fd.vieworg;
    trace_t tr;

    if ((leaf->contents[0] & CONTENTS_SOLID) ||
        (!pvs->all && (leaf->cluster < 0 || !Q_IsBitSet(pvs->row.b, leaf->cluster))) ||
        (glr.fd.areabits && !Q_IsBitSet(glr.fd.areabits, leaf->area)))
        return false;

    CM_BoxTrace(&tr, eye, point, vec3_origin, vec3_origin, world->nodes,
                MASK_SOLID, glr.fd.extended);
    if (tr.startsolid || tr.allsolid || tr.fraction < 1)
        return false;

    for (int i = 0; i < ip_num_brushes; i++) {
        const ip_brush_t *b = &ip_brushes[i];
        if (b->absmax[0] < min(eye[0], point[0]) || b->absmin[0] > max(eye[0], point[0]) ||
            b->absmax[1] < min(eye[1], point[1]) || b->absmin[1] > max(eye[1], point[1]) ||
            b->absmax[2] < min(eye[2], point[2]) || b->absmin[2] > max(eye[2], point[2]))
            continue;
        CM_TransformedBoxTrace(&tr, eye, point, vec3_origin, vec3_origin,
                               b->headnode, MASK_SOLID, b->origin, b->angles, glr.fd.extended);
        if (tr.startsolid || tr.allsolid || tr.fraction < 1)
            return false;
    }
    return true;
}

static bool ip_base_visible(const entity_t *e, const ip_pvs_t *pvs)
{
    item_surface_t surface;
    entity_t base = *e;
    // A paused frame can already contain the preceding render's resolved hop.
    if (base.item_pose.id) {
        base.origin[2] = base.item_pose.oz;
        base.oldorigin[2] = base.item_pose.ooz;
        memset(&base.item_pose, 0, sizeof(base.item_pose));
    }
    if (base.cull_scale > 0 && base.scale > base.cull_scale)
        base.scale = base.cull_scale;
    base.item_symbol = 0;
    if (!R_ItemBaseSurface(&base, &surface))
        return false;
    for (int i = 0; i < (int)q_countof(surface.point); i++)
        if (ip_point_visible(pvs, surface.point[i]))
            return true;
    return false;
}

/* The box the transformed trace sweeps: axis-aligned in the brush's own space,
 * so a rotated brush gets a square (a cube when tilted) that holds the box at
 * any angle. */
static void ip_brush_box(const ip_brush_t *b, const vec3_t half, vec3_t out)
{
    if (b->rotated) {
        const float l = sqrtf(half[0] * half[0] + half[1] * half[1] + half[2] * half[2]);
        VectorSet(out, l, l, b->tilted ? l : half[2]);
    } else {
        VectorCopy(half, out);
    }
}

/* Room above the resting top against the drawn brush entities, now (Codex R1
 * 2026-11-02: a door or lift above a pickup is a ceiling too).  Only brushes
 * whose bounds meet the swept column are traced. */
static float ip_brush_headroom(const entity_t *e, float top_z, const vec3_t mins, const vec3_t maxs,
                               const vec3_t cmins, const vec3_t cmaxs, float dist)
{
    vec3_t c, half, oc, ohalf, lo, hi, end, oend, bh, bmax;
    float room = dist;
    trace_t tr;

    for (int k = 0; k < 2; k++) {
        c[k] = e->origin[k] + 0.5f * (mins[k] + maxs[k]);
        half[k] = 0.5f * (maxs[k] - mins[k]);
        oc[k] = e->origin[k] + 0.5f * (cmins[k] + cmaxs[k]);
        ohalf[k] = 0.5f * (cmaxs[k] - cmins[k]);
    }
    c[2] = oc[2] = top_z;
    half[2] = ohalf[2] = 0;
    VectorSet(lo, c[0] - half[0], c[1] - half[1], top_z);
    VectorSet(hi, c[0] + half[0], c[1] + half[1], top_z + dist);
    VectorSet(end, c[0], c[1], top_z + dist);
    VectorSet(oend, oc[0], oc[1], top_z + dist);

    for (int i = 0; i < ip_num_brushes; i++) {
        const ip_brush_t *b = &ip_brushes[i];

        if (b->absmax[0] < lo[0] || b->absmin[0] > hi[0] || b->absmax[1] < lo[1] || b->absmin[1] > hi[1]
            || b->absmax[2] < lo[2] || b->absmin[2] > hi[2])
            continue;
        ip_brush_box(b, half, bmax);
        VectorNegate(bmax, bh);
        CM_TransformedBoxTrace(&tr, c, end, bh, bmax, b->headnode, IP_ROOM_MASK,
                               b->origin, b->angles, glr.fd.extended);
        ip_last.brush_traces++;
        if (tr.startsolid || tr.allsolid) {
            ip_brush_box(b, ohalf, bmax);
            VectorNegate(bmax, bh);
            CM_TransformedBoxTrace(&tr, oc, oend, bh, bmax, b->headnode, IP_ROOM_MASK,
                                   b->origin, b->angles, glr.fd.extended);
            ip_last.brush_traces++;
            if (tr.startsolid || tr.allsolid)
                return 0;
        }
        room = min(room, tr.fraction * dist);
    }
    return room;
}

static void ip_build(ip_slot_t *slot, float relief)
{
    const entity_t *e = slot->primary;
    const r_item_pose_t *c = &e->item_pose;
    float radius, zmin, zmax, a, rest_z, height, up, side, f[4];

    slot->result = ip_measure(e, &radius, &zmin, &zmax, slot->mb);
    if (slot->result != R_ITEM_POSE_PERMITTED)
        return;
    rest_z = c->oz - c->bob;
    slot->radius = radius;
    slot->height = zmax - zmin;
    slot->dist2 = DistanceSquared(e->origin, glr.fd.vieworg);
    slot->oz = c->oz;
    slot->zmax = zmax;
    slot->rest_top = rest_z + zmax;
    slot->room = -1;

    a = ItemPose_SafeAmount(c->amount, c->height, c->stretch, c->squash, radius, zmax - zmin);
    if (!(a > 0)) {
        slot->result = R_ITEM_POSE_V_AMOUNT;
        return;
    }
    height = c->height;

    /* Footprint about the origin: a spinning pickup sweeps the circle of its
     * corners; one that does not spin keeps its own box at its fixed yaw. */
    if (c->rotating) {
        f[0] = f[2] = -radius;
        f[1] = f[3] = radius;
    } else {
        ip_footprint(e, (const vec3_t *)slot->mb, f);
    }

    /* PO 2026-11-01: a ceiling lower than the requested rise limits this
     * pickup's rise to the room above its top, over everything the hop can
     * occupy (and below the ceiling's own relief); the shape stays.  The map
     * is swept once per spot; doors, lifts and trains every frame, so a
     * moving ceiling changes the allowed hop while it moves. */
    ItemPose_Extent(a, height, c->stretch, c->squash, radius, zmax - zmin, &up, &side);
    if (up > 0) {
        const vec3_t hmins = { f[0] - side - 0.01f, f[2] - side - 0.01f, 0 };
        const vec3_t hmaxs = { f[1] + side + 0.01f, f[3] + side + 0.01f, 0 };
        /* The core: the middle half of the model's own footprint. */
        const vec3_t cmins = { 0.75f * f[0] + 0.25f * f[1], 0.75f * f[2] + 0.25f * f[3], 0 };
        const vec3_t cmaxs = { 0.25f * f[0] + 0.75f * f[1], 0.25f * f[2] + 0.75f * f[3], 0 };
        const float dist = up + relief + IP_CEILING_GAP;
        float room = ip_headroom(slot->id, e, rest_z + zmax, hmins, hmaxs, cmins, cmaxs, dist);
        room = min(room, ip_brush_headroom(e, rest_z + zmax, hmins, hmaxs, cmins, cmaxs, dist));
        room -= relief + IP_CEILING_GAP;
        slot->room = room;
        if (up > room) {
            const float shape_up = a * c->stretch * (zmax - zmin);
            if (room > shape_up) {
                height = (room - shape_up) / a;
            } else {
                height = 0;
                if (c->stretch * (zmax - zmin) > 0)
                    a = min(a, max(room, 0.0f) / (c->stretch * (zmax - zmin)));
            }
            slot->ceiling = true;
            if (!(a > 0)) {
                slot->result = R_ITEM_POSE_V_AMOUNT;
                return;
            }
            ItemPose_Extent(a, height, c->stretch, c->squash, radius, zmax - zmin, &up, &side);
        }
    }

    slot->up = up;
    slot->vscale = 1 + a * c->deform;
    /* The resting model's lowest point stays put while it scales; the lift
     * replaces the cosmetic bob that is inside the ordinary origin. */
    slot->dz = -c->bob + zmin * (1 - slot->vscale) + a * height * c->lift01;

    /* Every pose of the cycle at this amount, around the ordinary pose and
     * its bob: what the PVS has to hold, and what the debug check asserts the
     * drawn model stays inside. */
    side += 0.01f;
    up += 0.01f;
    VectorSet(slot->env[0], e->origin[0] + f[0] - side, e->origin[1] + f[2] - side,
              rest_z + zmin - c->bob_amp);
    VectorSet(slot->env[1], e->origin[0] + f[1] + side, e->origin[1] + f[3] + side,
              rest_z + zmax + max(up, c->bob_amp));
    slot->measured = true;
}

static void ip_apply_record(r_item_pose_t *p, vec3_t origin, vec3_t oldorigin, const ip_slot_t *slot)
{
    p->occluded = !slot || slot->result == R_ITEM_POSE_V_HIDDEN;
    if (slot && slot->applied_vscale > 0) {
        p->vscale = slot->applied_vscale;
        p->dz = slot->applied_dz;
    } else {
        p->vscale = 0;
        p->dz = 0;
    }
    origin[2] = p->oz + p->dz;
    oldorigin[2] = p->ooz + p->dz;
}

void R_ItemPose_ResolveFrame(void)
{
    ip_pvs_t pvs;
    uint64_t t0;
    float dt, relief;

    if (!gl_static.world.cache || (glr.fd.rdflags & RDF_NOWORLDMODEL))
        return;
    if (glr.fd.num_item_poses <= 0) {
        /* Retire the preceding world frame's diagnostic snapshot once. */
        if (ip_last.frames || ip_num_slots) {
            memset(&ip_last, 0, sizeof(ip_last));
            ip_num_slots = 0;
        }
        return;
    }

    t0 = Sys_Microseconds();
    memset(&ip_last, 0, sizeof(ip_last));
    ip_last.frames = 1;
    if (++ip_frame == 0)
        ip_frame = 1;
    ip_num_slots = 0;

    ip_eye_pvs(glr.fd.vieworg, &pvs);
    ip_build_brushes();
    dt = glr.fd.time - ip_last_time;
    if (ip_last_world != gl_static.world.cache || dt < 0 || dt > 1) {
        ip_reset_history();
        dt = 0;
    }

    for (int i = 0; i < glr.fd.num_entities; i++) {
        entity_t *e = &glr.fd.entities[i];
        ip_slot_t *slot;

        if (e->item_symbol)
            e->item_symbol_visible = ip_base_visible(e, &pvs);
        if (!e->item_pose.id)
            continue;
        ip_last.records++;
        slot = ip_add(e->item_pose.id);
        if (!slot) {
            ip_last.result[R_ITEM_POSE_V_TABLE]++;
            continue;
        }
        /* The base draw comes first; colour shells and highlight copies follow. */
        if (!slot->primary && !(e->flags & (RF_SHELL_MASK | RF_VIS_SHELL | RF_VIS_TINT | RF_VIS_COMBINED)))
            slot->primary = e;
    }
    for (int i = 0; i < glr.fd.num_vis_overlays; i++)
        if (glr.fd.vis_overlays[i].item_pose.id)
            ip_last.records++;

    relief = Q2PX_BspTess_MaxSolidOutwardDisplacement();
    if (!(relief > 0))
        relief = 0;

    for (int i = 0; i < ip_num_slots; i++) {
        ip_slot_t *slot = &ip_slots[i];
        const uint32_t id = slot->id;
        float b = 0;

        if (slot->primary) {
            ip_build(slot, relief);
            if (slot->ceiling)
                ip_last.ceiling_limited++;
            const entity_t *e = slot->primary;
            if (slot->measured && (!ip_in_pvs(&pvs, (const vec3_t *)slot->env) ||
                !(e->item_symbol ? e->item_symbol_visible : ip_base_visible(e, &pvs))))
                slot->result = R_ITEM_POSE_V_HIDDEN;
        }

        // Never ease a previously visible hop through a new occluder.
        if (slot->measured && slot->result == R_ITEM_POSE_PERMITTED) {
            const float step = dt / IP_EASE_SEC;
            b = ip_blend[id];
            if (ip_seen_time[id] < ip_last_time - 0.0005f)
                b = 0;                              /* absent last frame: start over */
            b = min(1.0f, b + step);
        }
        ip_blend[id] = b;
        ip_seen_time[id] = glr.fd.time;
        if (b > 0) {
            slot->applied_vscale = 1 + b * (slot->vscale - 1);
            slot->applied_dz = b * slot->dz;
        } else {
            slot->applied_vscale = 0;
            slot->applied_dz = 0;
        }
        ip_last.result[slot->result]++;
        ip_last.ids++;
    }

    for (int i = 0; i < glr.fd.num_entities; i++) {
        entity_t *e = &glr.fd.entities[i];
        if (e->item_pose.id)
            ip_apply_record(&e->item_pose, e->origin, e->oldorigin, ip_find(e->item_pose.id));
    }
    for (int i = 0; i < glr.fd.num_vis_overlays; i++) {
        r_vis_overlay_t *ov = &glr.fd.vis_overlays[i];
        if (ov->item_pose.id)
            ip_apply_record(&ov->item_pose, ov->origin, ov->oldorigin, ip_find(ov->item_pose.id));
    }

    ip_last_time = glr.fd.time;
    ip_last_world = gl_static.world.cache;

    ip_last.resolve_us = (unsigned)(Sys_Microseconds() - t0);
    ip_last.resolve_us_max = ip_last.resolve_us;
    ip_total.frames += ip_last.frames;
    ip_total.records += ip_last.records;
    ip_total.ids += ip_last.ids;
    for (int i = 0; i < R_ITEM_POSE_NUM_RESULTS; i++)
        ip_total.result[i] += ip_last.result[i];
    ip_total.room_traces += ip_last.room_traces;
    ip_total.brush_traces += ip_last.brush_traces;
    ip_total.resolve_us += ip_last.resolve_us;
    ip_total.resolve_us_max = max(ip_total.resolve_us_max, ip_last.resolve_us);
    ip_total.ceiling_limited += ip_last.ceiling_limited;
}

/* ---------------------------------------------------------------- consumers */

void R_ItemPose_ApplyAxis(const entity_t *e)
{
    const r_item_pose_t *p = &e->item_pose;

    if (gl_item_pose_debug->integer) {
        const ip_slot_t *slot = ip_find(p->id);
        if (!slot || slot->applied_vscale != p->vscale || slot->applied_dz != p->dz) {
            ip_last.pose_mismatches++;
            ip_total.pose_mismatches++;
        }
    }
    if (!(p->vscale > 0))
        return;

    const float v = p->vscale;
    const float h = 1.0f / sqrtf(v);
    const float m = max(h, v);

    /* Model-local vertical squash; upright models only, so local z is world up. */
    VectorScale(glr.entaxis[0], h, glr.entaxis[0]);
    VectorScale(glr.entaxis[1], h, glr.entaxis[1]);
    VectorScale(glr.entaxis[2], v, glr.entaxis[2]);
    glr.entrotated = true;
    glr.entscale *= m;
    if (glr.entcullscale)
        glr.entcullscale *= m;

    if (gl_item_pose_debug->integer) {
        const ip_slot_t *slot = ip_find(p->id);
        if (slot && slot->measured) {
            for (int i = 0; i < 8; i++) {
                vec3_t q;
                VectorCopy(e->origin, q);
                for (int k = 0; k < 3; k++)
                    VectorMA(q, slot->mb[(i >> k) & 1][k], glr.entaxis[k], q);
                for (int k = 0; k < 3; k++) {
                    if (q[k] < slot->env[0][k] - 0.01f || q[k] > slot->env[1][k] + 0.01f) {
                        ip_last.bound_violations++;
                        ip_total.bound_violations++;
                        i = 8;
                        break;
                    }
                }
            }
        }
    }
}

void R_ItemPose_NormalScale(const entity_t *e, vec4_t out)
{
    const float v = e->item_pose.vscale;

    if (v > 0) {
        /* Inverse transpose of diag(h, h, v), h = 1/sqrt(v). */
        const float sv = sqrtf(v);
        Vector4Set(out, sv, sv, 1.0f / v, 1.0f);
    } else {
        Vector4Set(out, 1.0f, 1.0f, 1.0f, 0.0f);
    }
}

/* ---------------------------------------------------------------- reports */

int R_ItemPose_GetLastItems(r_item_pose_item_t *out, int max)
{
    int n = 0;

    for (int i = 0; i < ip_num_slots && n < max; i++, n++) {
        const ip_slot_t *slot = &ip_slots[i];
        out[n].id = slot->id;
        out[n].result = slot->result;
        out[n].vscale = slot->applied_vscale;
        out[n].dz = slot->applied_dz;
        out[n].dist = sqrtf(slot->dist2);
        out[n].radius = slot->radius;
        out[n].height = slot->height;
        out[n].rotating = slot->primary && slot->primary->item_pose.rotating;
        out[n].ceiling = slot->ceiling;
        out[n].top = slot->rest_top;
        out[n].room = slot->room;
        out[n].allowed = slot->measured ? slot->up : 0;
        /* The drawn top now (after the ease) above the resting top. */
        out[n].growth = slot->measured
            ? slot->oz + (slot->applied_vscale > 0 ? slot->applied_dz + slot->zmax * slot->applied_vscale
                                                   : slot->zmax) - slot->rest_top
            : 0;
    }
    return n;
}

void R_ItemPose_GetStats(r_item_pose_stats_t *last, r_item_pose_stats_t *total)
{
    if (last)
        *last = ip_last;
    if (total)
        *total = ip_total;
}

void R_ItemPose_ResetStats(void)
{
    memset(&ip_last, 0, sizeof(ip_last));
    memset(&ip_total, 0, sizeof(ip_total));
}

void R_ItemPose_Register(void)
{
    gl_item_pose_debug = Cvar_Get("gl_item_pose_debug", "0", 0);
}

void R_ItemPose_Unregister(void)
{
    ip_reset_history();
    ip_last_world = NULL;
}
