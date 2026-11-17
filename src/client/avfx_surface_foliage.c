/* Q2PRO-X Surface Objects: independent wall ivy and rooted fern categories.
 * GPL-2.0-or-later. Preparation has no camera/PVS/distance input.
 */
#include "client.h"
#include "avfx.h"
#include "avfx_surface_objects.h"
#include "avfx_surface_inventory.h"
#include "avfx_surface_foliage.h"
#include "shared/surface_foliage.h"
#include "refresh/surface_foliage.h"
#include "common/bsp.h"
#include "common/cmodel.h"
#include "system/system.h"
#include <float.h>

#define FOLIAGE_LIMIT 16384
#define FOLIAGE_FLAGS (CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL)
enum {F_ENABLE,F_QUALITY,F_DENSITY,F_SIZE,F_SEED,F_RED,F_GREEN,F_BLUE,
      F_WIND,F_STATIC,F_DYNAMIC,F_ROUGHNESS,F_DIVERSITY,F_CLUMPING,F_TOP,F_SHADOW,F_SPREAD,
      F_COLOR_VARIATION,F_FALLING,F_FALL_SPEED,F_FALL_AMOUNT,F_OUTDOOR,F_LIGHTING,F_LIGHT_MIN_BRIGHTNESS,F_LIGHT_LOCAL_LIFT,F_LIGHT_CELESTIAL,F_LIGHT_CELESTIAL_STRENGTH,F_LIGHT_CELESTIAL_MIN_BRIGHTNESS,F_LIGHT_CELESTIAL_NIGHT_TINT,F_LIGHT_FLASHLIGHT,F_LIGHT_FLASHLIGHT_STRENGTH,F_LIGHT_LIGHTNING,F_LIGHT_LIGHTNING_STRENGTH,F_LIGHT_DYNAMIC,F_LIGHT_DYNAMIC_COLOR,F_LIGHT_EMISSIVE,F_LIGHT_EMISSIVE_STRENGTH,F_LIGHT_EMISSIVE_COLOR,F_COUNT};
typedef struct {
    cvar_t *vars[F_COUNT];
    r_avfx_foliage_category_t snap;
    r_avfx_foliage_instance_t *instances;
    r_avfx_foliage_batch_t *batches;
    uint32_t inv_generation, serial;
    float size, density, diversity, clumping, top_bias, spread;
    int seed, quality;
    bool valid, failed, falling, outdoor;
    unsigned build_us, builds;
} foliage_t;
static foliage_t categories[Q2PX_OBJECT_KINDS];
static const char *const category_names[]={"ivy","ferns","rubble","soil","leaves"};

static uint32_t hash(uint32_t x)
{
    x ^= x >> 16; x *= 0x7feb352dU; x ^= x >> 15;
    x *= 0x846ca68bU; return x ^ (x >> 16);
}
static float random01(uint32_t x) {return (hash(x) & 0xffffff) / 16777216.0f;}

typedef struct {int mesh, x, y, z, index;} sort_key_t;
static int compare_keys(const void *aa, const void *bb)
{
    const sort_key_t *a = aa, *b = bb;
    if (a->mesh != b->mesh) return a->mesh < b->mesh ? -1 : 1;
    if (a->x != b->x) return a->x < b->x ? -1 : 1;
    if (a->y != b->y) return a->y < b->y ? -1 : 1;
    if (a->z != b->z) return a->z < b->z ? -1 : 1;
    return 0;
}
static int compare_order(const void *aa, const void *bb)
{
    int group = compare_keys(aa, bb);
    if (group) return group;
    const sort_key_t *a = aa, *b = bb;
    return (a->index > b->index) - (a->index < b->index);
}

static float setting(const cvar_t *var, float fallback, float lo, float hi)
{
    return var && isfinite(var->value) ? Q_clipf(var->value, lo, hi) : fallback;
}

/* Prepared once per support instance, independent of camera/weather/falling
 * switches. The same nonzero span admits ground litter and its flying copy. */
static float falling_span(const vec3_t root, float radius, float drift, bool outdoor)
{
    vec3_t start,end,mins={-radius-drift,-radius-drift,-radius};
    vec3_t maxs={radius+drift,radius+drift,radius};
    VectorCopy(root,start);start[2]+=radius+0.5f;
    /* Rain/snow convention: 8192 wu upward, SURF_SKY or escape world.
     * Sweeping the full leaf envelope also rejects overhangs at its edges.
     * A room with a high ordinary ceiling is never an outdoor emitter. */
    VectorCopy(start,end);end[2]+=8192;
    trace_t tr;
    CM_BoxTrace(&tr,start,end,mins,maxs,cl.bsp->nodes,MASK_SOLID,cl.csr.extended);
    if(tr.startsolid || tr.allsolid)return 0;
    if(outdoor && tr.fraction<1 && (!tr.surface || !(tr.surface->flags&SURF_SKY)))return 0;
    float clearance=fminf(2048,tr.fraction*8192);
    return clearance>16 ? clearance-1 : 0;
}

bool CL_AVFX_Foliage_Configured(void)
{
    for(int k=0;k<Q2PX_OBJECT_KINDS;k++)
        if(categories[k].vars[F_ENABLE] && categories[k].vars[F_ENABLE]->integer)return true;
    return false;
}

static void release(foliage_t *f)
{
    free(f->instances); free(f->batches);
    f->instances = NULL; f->batches = NULL;
    memset(&f->snap, 0, sizeof(f->snap));
    f->valid = false; f->failed = false;
}

void CL_AVFX_Foliage_Reset(void)
{
    for (int k = 0; k < Q2PX_OBJECT_KINDS; k++) {
        R_AvfxFoliage_Publish(k, NULL);
        release(&categories[k]);
    }
}

static void sample_light(const avfx_inv_face_t *face, const vec3_t p,
                         r_avfx_foliage_instance_t *o)
{
    const mface_t *surf = &cl.bsp->faces[face->bsp_face_index];
    memset(o->light, 0, sizeof(o->light));
    if (!surf->lightmap || !surf->lm_width || !surf->lm_height || !surf->numstyles) {
        VectorSet(o->light[0], 0.20f, 0.20f, 0.20f);
        return;
    }
    float s = Q_clipf(DotProduct(p, surf->lm_axis[0]) + surf->lm_offset[0], 0, surf->lm_width - 1);
    float t = Q_clipf(DotProduct(p, surf->lm_axis[1]) + surf->lm_offset[1], 0, surf->lm_height - 1);
    int x = (int)s, y = (int)t;
    int xx = min(x + 1, surf->lm_width - 1), yy = min(y + 1, surf->lm_height - 1);
    float fx = s - x, fy = t - y;
    for (int style = 0; style < min(surf->numstyles, 4); style++) {
        const byte *data = surf->lightmap + style * surf->lm_width * surf->lm_height * 3;
        for (int c = 0; c < 3; c++) {
            float a = data[(y * surf->lm_width + x) * 3 + c] * (1 - fx)
                    + data[(y * surf->lm_width + xx) * 3 + c] * fx;
            float b = data[(yy * surf->lm_width + x) * 3 + c] * (1 - fx)
                    + data[(yy * surf->lm_width + xx) * 3 + c] * fx;
            o->light[style][c] = (a * (1 - fy) + b * fy) * (2.0f / 255.0f);
        }
        o->light[style][3] = surf->styles[style];
    }
}

static bool build(int kind, foliage_t *f, const avfx_surface_inventory_t *inv,
                  float size, float density, int seed, int quality,
                  float diversity, float clumping, float top_bias,float spread)
{
    unsigned t0 = Sys_Microseconds();
    r_avfx_foliage_instance_t *instances = calloc(1, sizeof(*instances) * FOLIAGE_LIMIT);
    r_avfx_foliage_batch_t *batches = calloc(1, sizeof(*batches) * FOLIAGE_LIMIT);
    q2px_foliage_mesh_t *mesh = calloc(1, sizeof(*mesh));
    if (!instances || !batches || !mesh) {
        free(instances); free(batches); free(mesh);
        Com_WPrintf("AVFX foliage: allocation failed; category remains off\n");
        return false;
    }
    vec3_t bounds[Q2PX_FOLIAGE_VARIANTS][2];
    for (int variant = 0; variant < Q2PX_FOLIAGE_VARIANTS; variant++) {
        /* Union all curve qualities: neither admission nor visibility depends
         * on which approximation happens to hit an extremum of a leaf. */
        ClearBounds(bounds[variant][0], bounds[variant][1]);
        for (int q = 0; q < 4; q++) {
            if (!Q2PX_FoliageBuildMesh(kind, variant, q, diversity, clumping, mesh)) {
                free(instances); free(batches); free(mesh); return false;
            }
            AddPointToBounds(mesh->mins, bounds[variant][0], bounds[variant][1]);
            AddPointToBounds(mesh->maxs, bounds[variant][0], bounds[variant][1]);
        }
        if(kind>=Q2PX_OBJECT_RUBBLE) {
            /* Same worst-case envelope as the stable per-instance shader
             * proportions. Admission and light/view culling share it. */
            for(int axis=0;axis<3;axis++) {
                float scale=1+diversity*(axis==2?.45f:.30f);
                bounds[variant][0][axis]*=scale;bounds[variant][1][axis]*=scale;
            }
        }
    }
    free(mesh);
    int count = 0;
    /* Clumping trades more shoots per crown for fewer, separated colonies.
     * Never multiply the whole map population by the number of branches. */
    float spacing = size * (kind ? 3.2f : 4.2f) / sqrtf(density)
        * sqrtf(1 + 5 * clumping);
    bool overflow = false;
    for (int gi = 0; gi < inv->num_groups && !overflow; gi++) {
        const avfx_inv_group_t *group = &inv->groups[gi];
        const avfx_inv_face_t *plane = &inv->faces[inv->group_faces[group->first_face]];
        if (kind ? plane->normal[2] < 0.80f : fabsf(plane->normal[2]) > 0.20f) continue;
        vec3_t gu, gv;
        if (!kind) {VectorSet(gv, 0, 0, 1); CrossProduct(gv, plane->normal, gu); VectorNormalize(gu);}
        else {Q2PX_FoliageTangent(plane->normal, gu);}
        CrossProduct(plane->normal, gu, gv); VectorNormalize(gv);
        vec2_t lo = {FLT_MAX, FLT_MAX}, hi = {-FLT_MAX, -FLT_MAX};
        for (int fi = 0; fi < group->num_faces; fi++) {
            const avfx_inv_face_t *face = &inv->faces[inv->group_faces[group->first_face + fi]];
            const vec3_t *verts = inv->verts + face->first_vert;
            for (int j = 0; j < face->num_verts; j++) {
                float a = DotProduct(verts[j], gu), b = DotProduct(verts[j], gv);
                lo[0] = fminf(lo[0], a); hi[0] = fmaxf(hi[0], a);
                lo[1] = fminf(lo[1], b); hi[1] = fmaxf(hi[1], b);
            }
        }
        int nx = max(1, (int)ceilf((hi[0] - lo[0]) / spacing));
        int ny = max(1, (int)ceilf((hi[1] - lo[1]) * (1 - 0.88f * top_bias) / spacing));
        if ((double)nx * ny > FOLIAGE_LIMIT * 32) {overflow = true; break;}
        for (int y = 0; y < ny && !overflow; y++) for (int x = 0; x < nx; x++) {
            uint32_t h = hash((uint32_t)x ^ hash((uint32_t)y) ^ hash((uint32_t)seed)
                            ^ hash((uint32_t)(gi + 1)) ^ cl.bsp->checksum);
            int variant = diversity > 0 ? h % Q2PX_FOLIAGE_VARIANTS : 0;
            float scale = size * (1 + diversity * (random01(h + 3) - 0.5f) * 0.6f);
            if(kind>=Q2PX_OBJECT_RUBBLE)scale=Q2PX_SurfaceObjectScale(kind,size,random01(h+3),spread);
            vec3_t u, v;
            float angle = kind ? diversity * random01(h + 6) * 2 * M_PIf : 0;
            VectorScale(gu, cosf(angle), u); VectorMA(u, sinf(angle), gv, u);
            CrossProduct(plane->normal, u, v);
            /* Keep crowns in the support, while long runners descend through
             * adjacent coplanar BSP faces. Top bias is local to this connected
             * wall, not the map altitude and not the camera. */
            vec2_t root_lo, root_hi;
            for (int axis = 0; axis < 2; axis++) {
                root_lo[axis] = lo[axis] + 0.3f;
                root_hi[axis] = hi[axis] - 0.3f;
                if (!kind) {
                    root_lo[axis] -= (bounds[variant][0][axis] - 0.14f) * scale;
                    root_hi[axis] -= (bounds[variant][1][axis] + 0.14f) * scale;
                }
            }
            if (root_lo[0] > root_hi[0] || root_lo[1] > root_hi[1]) continue;
            /* A short/narrow support must not receive a whole lattice cell's
             * density just because ceil() produced one candidate. Account for
             * usable area, including the upper root band, before admission. */
            double usable = (double)(root_hi[0]-root_lo[0]) * (root_hi[1]-root_lo[1])
                * (1 - 0.88f * top_bias);
            /* A pebble in a wide size distribution must not pay a boulder's
             * area cost. Keep the fixed candidate lattice (bounded work),
             * but use this instance's actual scale for area admission. */
            float admission_spacing = kind >= Q2PX_OBJECT_RUBBLE
                ? spacing * scale / size : spacing;
            float probability = (float)fmin(1.0, usable / ((double)nx * ny * admission_spacing * admission_spacing));
            if (random01(h + 13) >= probability * 0.75f) continue;
            float a = root_lo[0] + (root_hi[0] - root_lo[0]) * (x + 0.5f + (random01(h+1)-0.5f)*0.8f) / nx;
            float b = Q2PX_FoliageRootHeight(root_lo[1], root_hi[1],
                (y + 0.5f + (random01(h+2)-0.5f)*0.8f) / ny, top_bias);
            vec3_t root;
            VectorScale(plane->normal, plane->dist, root);
            VectorMA(root, a, gu, root); VectorMA(root, b, gv, root);
            vec2_t footprint_lo, footprint_hi;
            for (int axis = 0; axis < 2; axis++) {
                float center = DotProduct(root, axis ? v : u);
                footprint_lo[axis] = center + (bounds[variant][0][axis] - 0.14f) * scale;
                footprint_hi[axis] = center + (bounds[variant][1][axis] + 0.14f) * scale;
            }
            double area = 0;
            const avfx_inv_face_t *support = NULL;
            for (int fi = 0; fi < group->num_faces; fi++) {
                const avfx_inv_face_t *face = &inv->faces[inv->group_faces[group->first_face + fi]];
                const vec3_t *verts = inv->verts + face->first_vert;
                float covered = Q2PX_FoliageSupportArea(verts, face->num_verts, u, v, footprint_lo, footprint_hi);
                if (covered < 0) {area = -1; break;}
                area += covered;
                if (!support && Q2PX_FoliageSupportClearance(root, face->normal, verts, face->num_verts) >= 0)
                    support = face;
            }
            double wanted = (double)(footprint_hi[0]-footprint_lo[0]) * (footprint_hi[1]-footprint_lo[1]);
            if (!support || area < wanted - fmax(0.005, wanted * 0.00001)) continue;
            bool supported = true;
            vec3_t start;
            VectorMA(root, 0.3f, plane->normal, start);
            for (int corner = 0; corner < 4 && supported; corner++) {
                vec3_t p, end;
                VectorCopy(root, p);
                VectorMA(p, (bounds[variant][(corner & 1) != 0][0] + ((corner&1) ? 0.14f : -0.14f))*scale, u, p);
                VectorMA(p, bounds[variant][(corner & 2) != 0][1]*scale, v, p);
                VectorMA(p, fmaxf(bounds[variant][1][2]*scale, 0.3f), plane->normal, end);
                trace_t tr;
                CM_BoxTrace(&tr, start, end, vec3_origin, vec3_origin, cl.bsp->nodes, MASK_SOLID, cl.csr.extended);
                if (tr.startsolid || tr.allsolid || tr.fraction < 1) supported = false;
            }
            if (kind>=Q2PX_OBJECT_RUBBLE && supported) {
                for(int corner=-1;corner<4 && supported;corner++) {
                    vec3_t point;
                    VectorMA(root,0.3f,plane->normal,point);
                    if(corner>=0) {
                        VectorMA(point,bounds[variant][(corner&1)!=0][0]*scale,u,point);
                        VectorMA(point,bounds[variant][(corner&2)!=0][1]*scale,v,point);
                    }
                    if(CM_PointContents(point,cl.bsp->nodes,cl.csr.extended) & MASK_WATER)supported=false;
                }
            }
            if (!supported) continue;
            vec3_t object_root;
            VectorMA(root,0.18f,plane->normal,object_root);
            float radius=0,drift=0,span=0;
            bool outdoor=f->vars[F_OUTDOOR] && f->vars[F_OUTDOOR]->integer;
            bool falling=f->vars[F_FALLING] && f->vars[F_FALLING]->integer;
            if (kind==Q2PX_OBJECT_LEAVES && (outdoor || falling)) {
                /* Sweep the COMPLETE rotating/drifting envelope once during
                 * preparation, also when falling is off. Ground litter must
                 * not survive under a roof that rejects its falling copy. */
                for(int corner=0;corner<8;corner++) {
                    vec3_t p={bounds[variant][(corner&1)!=0][0],bounds[variant][(corner&2)!=0][1],bounds[variant][(corner&4)!=0][2]};
                    radius=fmaxf(radius,VectorLength(p)*scale);
                }
                radius+=scale*.14f; /* include the maximum wind deformation */
                drift=scale*.6f;
                span=falling_span(object_root,radius,drift,outdoor);
                if(outdoor && span<=0)continue;
            }
            if (count == FOLIAGE_LIMIT) {overflow = true; break;}
            r_avfx_foliage_instance_t *o = &instances[count];
            r_avfx_foliage_batch_t *bch = &batches[count];
            VectorCopy(object_root,o->root_size); o->root_size[3] = scale;
            VectorCopy(u, o->axis_phase); o->axis_phase[3] = random01(h + 4) * 2 * M_PIf;
            VectorCopy(plane->normal, o->normal);
            sample_light(support, root, o);
            if (kind==Q2PX_OBJECT_LEAVES && f->vars[F_FALLING]->integer) {
                o->fall[0]=span;
                o->fall[1]=radius+0.5f;o->fall[2]=drift;
            }
            bch->first = count; bch->count = 1; bch->mesh = kind * Q2PX_FOLIAGE_VARIANTS + variant;
            ClearBounds(bch->mins, bch->maxs);
            for (int corner = 0; corner < 8; corner++) {
                vec3_t p;
                VectorCopy(o->root_size, p);
                VectorMA(p, bounds[variant][(corner&1)!=0][0]*scale, u, p);
                VectorMA(p, bounds[variant][(corner&2)!=0][1]*scale, v, p);
                VectorMA(p, bounds[variant][(corner&4)!=0][2]*scale, plane->normal, p);
                AddPointToBounds(p, bch->mins, bch->maxs);
            }
            for (int j=0;j<3;j++) {bch->mins[j]-=scale*0.14f; bch->maxs[j]+=scale*0.14f;}
            bch->shadow_extent=Distance(bch->mins,bch->maxs);
            if(o->fall[0]>0) {
                float r=o->fall[1]+o->fall[2];
                bch->mins[0]=fminf(bch->mins[0],root[0]-r);bch->maxs[0]=fmaxf(bch->maxs[0],root[0]+r);
                bch->mins[1]=fminf(bch->mins[1],root[1]-r);bch->maxs[1]=fmaxf(bch->maxs[1],root[1]+r);
                bch->maxs[2]=fmaxf(bch->maxs[2],root[2]+o->fall[0]+2*o->fall[1]);
            }
            count++;
        }
    }
    if (overflow) {
        free(instances); free(batches);
        Com_WPrintf("AVFX foliage: category %d exceeds %d fixed plants; reduce density or increase size\n", kind, FOLIAGE_LIMIT);
        return false;
    }
    /* Group compatible plants into fixed world cells. One draw per occupied
     * mesh/cell, not per plant. Visibility never changes these resident arrays. */
    sort_key_t *keys = calloc(1, sizeof(*keys) * max(count, 1));
    r_avfx_foliage_instance_t *sorted = calloc(1, sizeof(*sorted) * max(count, 1));
    r_avfx_foliage_batch_t *grouped = calloc(1, sizeof(*grouped) * max(count, 1));
    if (!keys || !sorted || !grouped) {
        free(keys); free(sorted); free(grouped); free(instances); free(batches);
        Com_WPrintf("AVFX foliage: grouping allocation failed; category remains off\n");
        return false;
    }
    for (int i = 0; i < count; i++) {
        keys[i] = (sort_key_t){batches[i].mesh,
            (int)floorf(instances[i].root_size[0] / 256),
            (int)floorf(instances[i].root_size[1] / 256),
            (int)floorf(instances[i].root_size[2] / 256), i};
    }
    qsort(keys, count, sizeof(*keys), compare_order);
    int groups = 0;
    for (int i = 0; i < count; i++) {
        sorted[i] = instances[keys[i].index];
        const r_avfx_foliage_batch_t *old = &batches[keys[i].index];
        if (!i || compare_keys(&keys[i - 1], &keys[i])) {
            grouped[groups] = *old; grouped[groups].first = i; grouped[groups].count = 0;
            groups++;
        }
        r_avfx_foliage_batch_t *g = &grouped[groups - 1]; g->count++;
        g->shadow_extent=max(g->shadow_extent,old->shadow_extent);
        AddPointToBounds(old->mins, g->mins, g->maxs); AddPointToBounds(old->maxs, g->mins, g->maxs);
    }
    for (int i = 0; i < groups; i++) {
        r_avfx_foliage_batch_t *g = &grouped[i];
        const mleaf_t *leaves[16]; const mnode_t *top = cl.bsp->nodes;
        int n = CM_BoxLeafs_headnode(g->mins, g->maxs, leaves, 16, cl.bsp->nodes, &top);
        g->num_leaves = n >= 16 ? -1 : n;
        for (int j = 0; j < min(n, 16); j++) {g->clusters[j] = leaves[j]->cluster; g->areas[j] = leaves[j]->area;}
    }
    free(keys); free(instances); free(batches);
    instances = sorted; batches = grouped;
    /* Publication is atomic: renderer receives only the complete generation. */
    release(f); f->instances = instances; f->batches = batches;
    f->snap.instances = instances; f->snap.batches = batches;
    f->snap.count = count; f->snap.num_batches = groups; f->snap.quality = quality;
    f->snap.generation = ++f->serial;
    f->snap.diversity = diversity; f->snap.clumping = clumping;
    f->diversity = diversity; f->clumping = clumping; f->top_bias = top_bias;
    f->inv_generation = inv->generation; f->size = size; f->density = density;
    f->seed = seed; f->quality = quality; f->spread=spread; f->valid = true;
    f->falling=f->vars[F_FALLING] && f->vars[F_FALLING]->integer;
    f->outdoor=f->vars[F_OUTDOOR] && f->vars[F_OUTDOOR]->integer;
    f->build_us = Sys_Microseconds() - t0; f->builds++;
    return true;
}

void CL_AVFX_Foliage_AddFrame(void)
{
    bool allowed = CL_AVFX_SurfaceObjects_Active();
    for (int k = 0; k < Q2PX_OBJECT_KINDS; k++) {
        foliage_t *f = &categories[k];
        if (!allowed || !f->vars[F_ENABLE] || !f->vars[F_ENABLE]->integer) {
            R_AvfxFoliage_Publish(k, NULL); continue;
        }
        const avfx_surface_inventory_t *inv = CL_AVFX_SurfaceInventory_Ensure("foliage");
        if (!inv) {R_AvfxFoliage_Publish(k, NULL); continue;}
        float size = setting(f->vars[F_SIZE], k==Q2PX_OBJECT_LEAVES?8:24,
            k==Q2PX_OBJECT_LEAVES?2:8,k==Q2PX_OBJECT_RUBBLE?256:k==Q2PX_OBJECT_LEAVES?16:64);
        float spread=setting(f->vars[F_SPREAD],0,0,1);
        float density = setting(f->vars[F_DENSITY], 0.6f, 0.05f, 4);
        int quality = Q_clip(f->vars[F_QUALITY]->integer, 0, 3);
        int seed = Q_clip(f->vars[F_SEED]->integer, 0, 16777215);
        float diversity = setting(f->vars[F_DIVERSITY], 1, 0, 1);
        float clumping = k == Q2PX_OBJECT_FERN ? 0 : setting(f->vars[F_CLUMPING], 0, 0, 1);
        float top_bias = k ? 0 : setting(f->vars[F_TOP], 0, 0, 1);
        bool changed = f->inv_generation != inv->generation || f->size != size
            || f->density != density || f->quality != quality || f->seed != seed
            || f->diversity != diversity || f->clumping != clumping || f->top_bias != top_bias || f->spread!=spread
            || f->falling!=(f->vars[F_FALLING] && f->vars[F_FALLING]->integer)
            || f->outdoor!=(f->vars[F_OUTDOOR] && f->vars[F_OUTDOOR]->integer);
        if ((!f->valid || changed) && (!f->failed || changed)) {
            if (!build(k, f, inv, size, density, seed, quality, diversity, clumping, top_bias,spread)) {
                f->failed = true; f->inv_generation = inv->generation;
                f->size = size; f->density = density; f->quality = quality; f->seed = seed;
                f->diversity = diversity; f->clumping = clumping; f->top_bias = top_bias;f->spread=spread;
                f->falling=f->vars[F_FALLING] && f->vars[F_FALLING]->integer;
                f->outdoor=f->vars[F_OUTDOOR] && f->vars[F_OUTDOOR]->integer;
                R_AvfxFoliage_Publish(k, NULL); continue;
            }
        }
        if (f->failed) {R_AvfxFoliage_Publish(k, NULL); continue;}
        for (int c = 0; c < 3; c++) f->snap.color[c] = setting(f->vars[F_RED + c], 0.1f, 0, 1);
        f->snap.wind = setting(f->vars[F_WIND], 0, 0, 1);
        f->snap.static_strength = setting(f->vars[F_STATIC], 1, 0, 2);
        f->snap.dynamic_strength = setting(f->vars[F_DYNAMIC], 1, 0, 2);
        f->snap.shadow_strength = setting(f->vars[F_SHADOW], 0, 0, 1);
        Vector4Set(f->snap.light_p0, f->vars[F_LIGHTING]->integer != 0,
            f->snap.static_strength, setting(f->vars[F_LIGHT_MIN_BRIGHTNESS],.02f,0,1),
            setting(f->vars[F_LIGHT_LOCAL_LIFT],1,0,2));
        Vector4Set(f->snap.light_p1,
            f->vars[F_LIGHT_FLASHLIGHT]->integer ? setting(f->vars[F_LIGHT_FLASHLIGHT_STRENGTH],1,0,2):0,
            f->vars[F_LIGHT_LIGHTNING]->integer ? setting(f->vars[F_LIGHT_LIGHTNING_STRENGTH],1,0,2):0,
            f->vars[F_LIGHT_DYNAMIC]->integer ? f->snap.dynamic_strength:0,
            setting(f->vars[F_LIGHT_DYNAMIC_COLOR],1,0,2));
        Vector4Set(f->snap.light_p2,
            f->vars[F_LIGHT_EMISSIVE]->integer ? setting(f->vars[F_LIGHT_EMISSIVE_STRENGTH],1,0,2):0,
            setting(f->vars[F_LIGHT_EMISSIVE_COLOR],1,0,2),0,0);
        Vector4Set(f->snap.light_sky, f->vars[F_LIGHT_CELESTIAL]->integer != 0,
            setting(f->vars[F_LIGHT_CELESTIAL_STRENGTH],1.2f,0,2),
            setting(f->vars[F_LIGHT_CELESTIAL_MIN_BRIGHTNESS],.04f,0,1),
            setting(f->vars[F_LIGHT_CELESTIAL_NIGHT_TINT],.35f,0,1));

        f->snap.color_variation=setting(f->vars[F_COLOR_VARIATION],0,0,1);
        f->snap.falling=f->vars[F_FALLING] && f->vars[F_FALLING]->integer;
        f->snap.fall_speed=setting(f->vars[F_FALL_SPEED],24,4,160);
        f->snap.fall_amount=setting(f->vars[F_FALL_AMOUNT],10,1,100)*0.01f;
        f->snap.roughness = setting(f->vars[F_ROUGHNESS], 0.7f, 0.15f, 1);
        f->snap.enabled = true;
        R_AvfxFoliage_Publish(k, &f->snap);
    }
}

void CL_AVFX_Foliage_Info(void)
{
    R_AvfxFoliage_Info();
    for (int k = 0; k < Q2PX_OBJECT_KINDS; k++) {
        const foliage_t *f = &categories[k];
        Com_Printf("Foliage %s: enabled=%d plants=%d generation=%u builds=%u build_us=%u failed=%d\n",
                   category_names[k], f->vars[F_ENABLE] && f->vars[F_ENABLE]->integer,
                   f->snap.count, f->snap.generation, f->builds, f->build_us, f->failed);
        if(k>=Q2PX_OBJECT_RUBBLE && f->snap.count) {
            float lo=FLT_MAX,hi=0;uint32_t identity=2166136261u;int airborne=0;
            for(int i=0;i<f->snap.count;i++) {
                float size=f->instances[i].root_size[3];lo=fminf(lo,size);hi=fmaxf(hi,size);
                airborne+=f->instances[i].fall[0]>0;
                const byte *data=(const byte *)&f->instances[i];
                for(size_t j=0;j<sizeof(f->instances[i]);j++)identity=(identity^data[j])*16777619u;
            }
            Com_Printf("Ground %s: scale_min=%.6f scale_max=%.6f identity=%08x batches=%d\n",
                category_names[k],lo,hi,identity,f->snap.num_batches);
            if(k==Q2PX_OBJECT_LEAVES)Com_Printf("Falling leaves: enabled=%d eligible=%d speed=%.3f color_variation=%.3f amount=%.3f\n",
                f->snap.falling,airborne,f->snap.fall_speed,f->snap.color_variation,f->snap.fall_amount);
        }
    }
}
void CL_AVFX_Foliage_Defaults(void)
{
    for (int k = 0; k < Q2PX_OBJECT_KINDS; k++) for (int i = 0; i < F_COUNT; i++)
        if (categories[k].vars[i]) Cvar_Reset(categories[k].vars[i]);
}
void CL_AVFX_Foliage_Register(void)
{
    categories[0].vars[F_LIGHTING] = Cvar_Get("cl_avfx_surface_ivy_lighting", "1", FOLIAGE_FLAGS);
    categories[0].vars[F_LIGHT_MIN_BRIGHTNESS] = Cvar_Get("cl_avfx_surface_ivy_light_min_brightness", "0.02", FOLIAGE_FLAGS);
    categories[0].vars[F_LIGHT_LOCAL_LIFT] = Cvar_Get("cl_avfx_surface_ivy_light_local_lift", "1.00", FOLIAGE_FLAGS);
    categories[0].vars[F_LIGHT_CELESTIAL] = Cvar_Get("cl_avfx_surface_ivy_light_celestial", "1", FOLIAGE_FLAGS);
    categories[0].vars[F_LIGHT_CELESTIAL_STRENGTH] = Cvar_Get("cl_avfx_surface_ivy_light_celestial_strength", "1.20", FOLIAGE_FLAGS);
    categories[0].vars[F_LIGHT_CELESTIAL_MIN_BRIGHTNESS] = Cvar_Get("cl_avfx_surface_ivy_light_celestial_min_brightness", "0.04", FOLIAGE_FLAGS);
    categories[0].vars[F_LIGHT_CELESTIAL_NIGHT_TINT] = Cvar_Get("cl_avfx_surface_ivy_light_celestial_night_tint", "0.35", FOLIAGE_FLAGS);
    categories[0].vars[F_LIGHT_FLASHLIGHT] = Cvar_Get("cl_avfx_surface_ivy_light_flashlight", "1", FOLIAGE_FLAGS);
    categories[0].vars[F_LIGHT_FLASHLIGHT_STRENGTH] = Cvar_Get("cl_avfx_surface_ivy_light_flashlight_strength", "1.00", FOLIAGE_FLAGS);
    categories[0].vars[F_LIGHT_LIGHTNING] = Cvar_Get("cl_avfx_surface_ivy_light_lightning", "1", FOLIAGE_FLAGS);
    categories[0].vars[F_LIGHT_LIGHTNING_STRENGTH] = Cvar_Get("cl_avfx_surface_ivy_light_lightning_strength", "1.00", FOLIAGE_FLAGS);
    categories[0].vars[F_LIGHT_DYNAMIC] = Cvar_Get("cl_avfx_surface_ivy_light_dynamic", "1", FOLIAGE_FLAGS);
    categories[0].vars[F_LIGHT_DYNAMIC_COLOR] = Cvar_Get("cl_avfx_surface_ivy_light_dynamic_color", "1.00", FOLIAGE_FLAGS);
    categories[0].vars[F_LIGHT_EMISSIVE] = Cvar_Get("cl_avfx_surface_ivy_light_emissive", "1", FOLIAGE_FLAGS);
    categories[0].vars[F_LIGHT_EMISSIVE_STRENGTH] = Cvar_Get("cl_avfx_surface_ivy_light_emissive_strength", "1.00", FOLIAGE_FLAGS);
    categories[0].vars[F_LIGHT_EMISSIVE_COLOR] = Cvar_Get("cl_avfx_surface_ivy_light_emissive_color", "1.00", FOLIAGE_FLAGS);
    categories[1].vars[F_LIGHTING] = Cvar_Get("cl_avfx_surface_ferns_lighting", "1", FOLIAGE_FLAGS);
    categories[1].vars[F_LIGHT_MIN_BRIGHTNESS] = Cvar_Get("cl_avfx_surface_ferns_light_min_brightness", "0.02", FOLIAGE_FLAGS);
    categories[1].vars[F_LIGHT_LOCAL_LIFT] = Cvar_Get("cl_avfx_surface_ferns_light_local_lift", "1.00", FOLIAGE_FLAGS);
    categories[1].vars[F_LIGHT_CELESTIAL] = Cvar_Get("cl_avfx_surface_ferns_light_celestial", "1", FOLIAGE_FLAGS);
    categories[1].vars[F_LIGHT_CELESTIAL_STRENGTH] = Cvar_Get("cl_avfx_surface_ferns_light_celestial_strength", "1.20", FOLIAGE_FLAGS);
    categories[1].vars[F_LIGHT_CELESTIAL_MIN_BRIGHTNESS] = Cvar_Get("cl_avfx_surface_ferns_light_celestial_min_brightness", "0.04", FOLIAGE_FLAGS);
    categories[1].vars[F_LIGHT_CELESTIAL_NIGHT_TINT] = Cvar_Get("cl_avfx_surface_ferns_light_celestial_night_tint", "0.35", FOLIAGE_FLAGS);
    categories[1].vars[F_LIGHT_FLASHLIGHT] = Cvar_Get("cl_avfx_surface_ferns_light_flashlight", "1", FOLIAGE_FLAGS);
    categories[1].vars[F_LIGHT_FLASHLIGHT_STRENGTH] = Cvar_Get("cl_avfx_surface_ferns_light_flashlight_strength", "1.00", FOLIAGE_FLAGS);
    categories[1].vars[F_LIGHT_LIGHTNING] = Cvar_Get("cl_avfx_surface_ferns_light_lightning", "1", FOLIAGE_FLAGS);
    categories[1].vars[F_LIGHT_LIGHTNING_STRENGTH] = Cvar_Get("cl_avfx_surface_ferns_light_lightning_strength", "1.00", FOLIAGE_FLAGS);
    categories[1].vars[F_LIGHT_DYNAMIC] = Cvar_Get("cl_avfx_surface_ferns_light_dynamic", "1", FOLIAGE_FLAGS);
    categories[1].vars[F_LIGHT_DYNAMIC_COLOR] = Cvar_Get("cl_avfx_surface_ferns_light_dynamic_color", "1.00", FOLIAGE_FLAGS);
    categories[1].vars[F_LIGHT_EMISSIVE] = Cvar_Get("cl_avfx_surface_ferns_light_emissive", "1", FOLIAGE_FLAGS);
    categories[1].vars[F_LIGHT_EMISSIVE_STRENGTH] = Cvar_Get("cl_avfx_surface_ferns_light_emissive_strength", "1.00", FOLIAGE_FLAGS);
    categories[1].vars[F_LIGHT_EMISSIVE_COLOR] = Cvar_Get("cl_avfx_surface_ferns_light_emissive_color", "1.00", FOLIAGE_FLAGS);
    categories[2].vars[F_LIGHTING] = Cvar_Get("cl_avfx_surface_rubble_lighting", "1", FOLIAGE_FLAGS);
    categories[2].vars[F_LIGHT_MIN_BRIGHTNESS] = Cvar_Get("cl_avfx_surface_rubble_light_min_brightness", "0.02", FOLIAGE_FLAGS);
    categories[2].vars[F_LIGHT_LOCAL_LIFT] = Cvar_Get("cl_avfx_surface_rubble_light_local_lift", "1.00", FOLIAGE_FLAGS);
    categories[2].vars[F_LIGHT_CELESTIAL] = Cvar_Get("cl_avfx_surface_rubble_light_celestial", "1", FOLIAGE_FLAGS);
    categories[2].vars[F_LIGHT_CELESTIAL_STRENGTH] = Cvar_Get("cl_avfx_surface_rubble_light_celestial_strength", "1.20", FOLIAGE_FLAGS);
    categories[2].vars[F_LIGHT_CELESTIAL_MIN_BRIGHTNESS] = Cvar_Get("cl_avfx_surface_rubble_light_celestial_min_brightness", "0.04", FOLIAGE_FLAGS);
    categories[2].vars[F_LIGHT_CELESTIAL_NIGHT_TINT] = Cvar_Get("cl_avfx_surface_rubble_light_celestial_night_tint", "0.35", FOLIAGE_FLAGS);
    categories[2].vars[F_LIGHT_FLASHLIGHT] = Cvar_Get("cl_avfx_surface_rubble_light_flashlight", "1", FOLIAGE_FLAGS);
    categories[2].vars[F_LIGHT_FLASHLIGHT_STRENGTH] = Cvar_Get("cl_avfx_surface_rubble_light_flashlight_strength", "1.00", FOLIAGE_FLAGS);
    categories[2].vars[F_LIGHT_LIGHTNING] = Cvar_Get("cl_avfx_surface_rubble_light_lightning", "1", FOLIAGE_FLAGS);
    categories[2].vars[F_LIGHT_LIGHTNING_STRENGTH] = Cvar_Get("cl_avfx_surface_rubble_light_lightning_strength", "1.00", FOLIAGE_FLAGS);
    categories[2].vars[F_LIGHT_DYNAMIC] = Cvar_Get("cl_avfx_surface_rubble_light_dynamic", "1", FOLIAGE_FLAGS);
    categories[2].vars[F_LIGHT_DYNAMIC_COLOR] = Cvar_Get("cl_avfx_surface_rubble_light_dynamic_color", "1.00", FOLIAGE_FLAGS);
    categories[2].vars[F_LIGHT_EMISSIVE] = Cvar_Get("cl_avfx_surface_rubble_light_emissive", "1", FOLIAGE_FLAGS);
    categories[2].vars[F_LIGHT_EMISSIVE_STRENGTH] = Cvar_Get("cl_avfx_surface_rubble_light_emissive_strength", "1.00", FOLIAGE_FLAGS);
    categories[2].vars[F_LIGHT_EMISSIVE_COLOR] = Cvar_Get("cl_avfx_surface_rubble_light_emissive_color", "1.00", FOLIAGE_FLAGS);
    categories[3].vars[F_LIGHTING] = Cvar_Get("cl_avfx_surface_soil_lighting", "1", FOLIAGE_FLAGS);
    categories[3].vars[F_LIGHT_MIN_BRIGHTNESS] = Cvar_Get("cl_avfx_surface_soil_light_min_brightness", "0.02", FOLIAGE_FLAGS);
    categories[3].vars[F_LIGHT_LOCAL_LIFT] = Cvar_Get("cl_avfx_surface_soil_light_local_lift", "1.00", FOLIAGE_FLAGS);
    categories[3].vars[F_LIGHT_CELESTIAL] = Cvar_Get("cl_avfx_surface_soil_light_celestial", "1", FOLIAGE_FLAGS);
    categories[3].vars[F_LIGHT_CELESTIAL_STRENGTH] = Cvar_Get("cl_avfx_surface_soil_light_celestial_strength", "1.20", FOLIAGE_FLAGS);
    categories[3].vars[F_LIGHT_CELESTIAL_MIN_BRIGHTNESS] = Cvar_Get("cl_avfx_surface_soil_light_celestial_min_brightness", "0.04", FOLIAGE_FLAGS);
    categories[3].vars[F_LIGHT_CELESTIAL_NIGHT_TINT] = Cvar_Get("cl_avfx_surface_soil_light_celestial_night_tint", "0.35", FOLIAGE_FLAGS);
    categories[3].vars[F_LIGHT_FLASHLIGHT] = Cvar_Get("cl_avfx_surface_soil_light_flashlight", "1", FOLIAGE_FLAGS);
    categories[3].vars[F_LIGHT_FLASHLIGHT_STRENGTH] = Cvar_Get("cl_avfx_surface_soil_light_flashlight_strength", "1.00", FOLIAGE_FLAGS);
    categories[3].vars[F_LIGHT_LIGHTNING] = Cvar_Get("cl_avfx_surface_soil_light_lightning", "1", FOLIAGE_FLAGS);
    categories[3].vars[F_LIGHT_LIGHTNING_STRENGTH] = Cvar_Get("cl_avfx_surface_soil_light_lightning_strength", "1.00", FOLIAGE_FLAGS);
    categories[3].vars[F_LIGHT_DYNAMIC] = Cvar_Get("cl_avfx_surface_soil_light_dynamic", "1", FOLIAGE_FLAGS);
    categories[3].vars[F_LIGHT_DYNAMIC_COLOR] = Cvar_Get("cl_avfx_surface_soil_light_dynamic_color", "1.00", FOLIAGE_FLAGS);
    categories[3].vars[F_LIGHT_EMISSIVE] = Cvar_Get("cl_avfx_surface_soil_light_emissive", "1", FOLIAGE_FLAGS);
    categories[3].vars[F_LIGHT_EMISSIVE_STRENGTH] = Cvar_Get("cl_avfx_surface_soil_light_emissive_strength", "1.00", FOLIAGE_FLAGS);
    categories[3].vars[F_LIGHT_EMISSIVE_COLOR] = Cvar_Get("cl_avfx_surface_soil_light_emissive_color", "1.00", FOLIAGE_FLAGS);
    categories[4].vars[F_LIGHTING] = Cvar_Get("cl_avfx_surface_leaves_lighting", "1", FOLIAGE_FLAGS);
    categories[4].vars[F_LIGHT_MIN_BRIGHTNESS] = Cvar_Get("cl_avfx_surface_leaves_light_min_brightness", "0.02", FOLIAGE_FLAGS);
    categories[4].vars[F_LIGHT_LOCAL_LIFT] = Cvar_Get("cl_avfx_surface_leaves_light_local_lift", "1.00", FOLIAGE_FLAGS);
    categories[4].vars[F_LIGHT_CELESTIAL] = Cvar_Get("cl_avfx_surface_leaves_light_celestial", "1", FOLIAGE_FLAGS);
    categories[4].vars[F_LIGHT_CELESTIAL_STRENGTH] = Cvar_Get("cl_avfx_surface_leaves_light_celestial_strength", "1.20", FOLIAGE_FLAGS);
    categories[4].vars[F_LIGHT_CELESTIAL_MIN_BRIGHTNESS] = Cvar_Get("cl_avfx_surface_leaves_light_celestial_min_brightness", "0.04", FOLIAGE_FLAGS);
    categories[4].vars[F_LIGHT_CELESTIAL_NIGHT_TINT] = Cvar_Get("cl_avfx_surface_leaves_light_celestial_night_tint", "0.35", FOLIAGE_FLAGS);
    categories[4].vars[F_LIGHT_FLASHLIGHT] = Cvar_Get("cl_avfx_surface_leaves_light_flashlight", "1", FOLIAGE_FLAGS);
    categories[4].vars[F_LIGHT_FLASHLIGHT_STRENGTH] = Cvar_Get("cl_avfx_surface_leaves_light_flashlight_strength", "1.00", FOLIAGE_FLAGS);
    categories[4].vars[F_LIGHT_LIGHTNING] = Cvar_Get("cl_avfx_surface_leaves_light_lightning", "1", FOLIAGE_FLAGS);
    categories[4].vars[F_LIGHT_LIGHTNING_STRENGTH] = Cvar_Get("cl_avfx_surface_leaves_light_lightning_strength", "1.00", FOLIAGE_FLAGS);
    categories[4].vars[F_LIGHT_DYNAMIC] = Cvar_Get("cl_avfx_surface_leaves_light_dynamic", "1", FOLIAGE_FLAGS);
    categories[4].vars[F_LIGHT_DYNAMIC_COLOR] = Cvar_Get("cl_avfx_surface_leaves_light_dynamic_color", "1.00", FOLIAGE_FLAGS);
    categories[4].vars[F_LIGHT_EMISSIVE] = Cvar_Get("cl_avfx_surface_leaves_light_emissive", "1", FOLIAGE_FLAGS);
    categories[4].vars[F_LIGHT_EMISSIVE_STRENGTH] = Cvar_Get("cl_avfx_surface_leaves_light_emissive_strength", "1.00", FOLIAGE_FLAGS);
    categories[4].vars[F_LIGHT_EMISSIVE_COLOR] = Cvar_Get("cl_avfx_surface_leaves_light_emissive_color", "1.00", FOLIAGE_FLAGS);

    categories[0].vars[F_SHADOW] = Cvar_Get("cl_avfx_surface_ivy_shadow_strength", "0", FOLIAGE_FLAGS);
    categories[1].vars[F_SHADOW] = Cvar_Get("cl_avfx_surface_ferns_shadow_strength", "0", FOLIAGE_FLAGS);
    categories[0].vars[0] = Cvar_Get("cl_avfx_surface_ivy", "0", FOLIAGE_FLAGS);
    categories[0].vars[1] = Cvar_Get("cl_avfx_surface_ivy_quality", "3", FOLIAGE_FLAGS);
    categories[0].vars[2] = Cvar_Get("cl_avfx_surface_ivy_density", "0.6", FOLIAGE_FLAGS);
    categories[0].vars[3] = Cvar_Get("cl_avfx_surface_ivy_size", "24", FOLIAGE_FLAGS);
    categories[0].vars[4] = Cvar_Get("cl_avfx_surface_ivy_seed", "0", FOLIAGE_FLAGS);
    categories[0].vars[5] = Cvar_Get("cl_avfx_surface_ivy_color_r", "0.12", FOLIAGE_FLAGS);
    categories[0].vars[6] = Cvar_Get("cl_avfx_surface_ivy_color_g", "0.28", FOLIAGE_FLAGS);
    categories[0].vars[7] = Cvar_Get("cl_avfx_surface_ivy_color_b", "0.045", FOLIAGE_FLAGS);
    categories[0].vars[8] = Cvar_Get("cl_avfx_surface_ivy_wind", "0.4", FOLIAGE_FLAGS);
    categories[0].vars[9] = Cvar_Get("cl_avfx_surface_ivy_static_light", "1", FOLIAGE_FLAGS);
    categories[0].vars[10] = Cvar_Get("cl_avfx_surface_ivy_dynamic_light", "1", FOLIAGE_FLAGS);
    categories[0].vars[11] = Cvar_Get("cl_avfx_surface_ivy_roughness", "0.7", FOLIAGE_FLAGS);
    categories[1].vars[0] = Cvar_Get("cl_avfx_surface_ferns", "0", FOLIAGE_FLAGS);
    categories[1].vars[1] = Cvar_Get("cl_avfx_surface_ferns_quality", "3", FOLIAGE_FLAGS);
    categories[1].vars[2] = Cvar_Get("cl_avfx_surface_ferns_density", "0.6", FOLIAGE_FLAGS);
    categories[1].vars[3] = Cvar_Get("cl_avfx_surface_ferns_size", "24", FOLIAGE_FLAGS);
    categories[1].vars[4] = Cvar_Get("cl_avfx_surface_ferns_seed", "0", FOLIAGE_FLAGS);
    categories[1].vars[5] = Cvar_Get("cl_avfx_surface_ferns_color_r", "0.12", FOLIAGE_FLAGS);
    categories[1].vars[6] = Cvar_Get("cl_avfx_surface_ferns_color_g", "0.28", FOLIAGE_FLAGS);
    categories[1].vars[7] = Cvar_Get("cl_avfx_surface_ferns_color_b", "0.045", FOLIAGE_FLAGS);
    categories[1].vars[8] = Cvar_Get("cl_avfx_surface_ferns_wind", "0.4", FOLIAGE_FLAGS);
    categories[1].vars[9] = Cvar_Get("cl_avfx_surface_ferns_static_light", "1", FOLIAGE_FLAGS);
    categories[1].vars[10] = Cvar_Get("cl_avfx_surface_ferns_dynamic_light", "1", FOLIAGE_FLAGS);
    categories[1].vars[11] = Cvar_Get("cl_avfx_surface_ferns_roughness", "0.7", FOLIAGE_FLAGS);
    categories[0].vars[F_DIVERSITY] = Cvar_Get("cl_avfx_surface_ivy_diversity", "1", FOLIAGE_FLAGS);
    categories[0].vars[F_CLUMPING] = Cvar_Get("cl_avfx_surface_ivy_clumping", "0", FOLIAGE_FLAGS);
    categories[0].vars[F_TOP] = Cvar_Get("cl_avfx_surface_ivy_top_bias", "0", FOLIAGE_FLAGS);
    categories[1].vars[F_DIVERSITY] = Cvar_Get("cl_avfx_surface_ferns_diversity", "1", FOLIAGE_FLAGS);
    categories[2].vars[F_ENABLE] = Cvar_Get("cl_avfx_surface_rubble", "0", FOLIAGE_FLAGS);
    categories[2].vars[F_QUALITY] = Cvar_Get("cl_avfx_surface_rubble_quality", "3", FOLIAGE_FLAGS);
    categories[2].vars[F_DENSITY] = Cvar_Get("cl_avfx_surface_rubble_density", "0.6", FOLIAGE_FLAGS);
    categories[2].vars[F_SIZE] = Cvar_Get("cl_avfx_surface_rubble_size", "16", FOLIAGE_FLAGS);
    categories[2].vars[F_SEED] = Cvar_Get("cl_avfx_surface_rubble_seed", "0", FOLIAGE_FLAGS);
    categories[2].vars[F_RED] = Cvar_Get("cl_avfx_surface_rubble_color_r", "0.33", FOLIAGE_FLAGS);
    categories[2].vars[F_GREEN] = Cvar_Get("cl_avfx_surface_rubble_color_g", "0.31", FOLIAGE_FLAGS);
    categories[2].vars[F_BLUE] = Cvar_Get("cl_avfx_surface_rubble_color_b", "0.28", FOLIAGE_FLAGS);
    categories[2].vars[F_STATIC] = Cvar_Get("cl_avfx_surface_rubble_static_light", "1", FOLIAGE_FLAGS);
    categories[2].vars[F_DYNAMIC] = Cvar_Get("cl_avfx_surface_rubble_dynamic_light", "1", FOLIAGE_FLAGS);
    categories[2].vars[F_ROUGHNESS] = Cvar_Get("cl_avfx_surface_rubble_roughness", "0.85", FOLIAGE_FLAGS);
    categories[2].vars[F_DIVERSITY] = Cvar_Get("cl_avfx_surface_rubble_diversity", "1", FOLIAGE_FLAGS);
    categories[2].vars[F_CLUMPING] = Cvar_Get("cl_avfx_surface_rubble_clumping", "0.5", FOLIAGE_FLAGS);
    categories[2].vars[F_SHADOW] = Cvar_Get("cl_avfx_surface_rubble_shadow_strength", "0", FOLIAGE_FLAGS);
    categories[3].vars[F_ENABLE] = Cvar_Get("cl_avfx_surface_soil", "0", FOLIAGE_FLAGS);
    categories[3].vars[F_QUALITY] = Cvar_Get("cl_avfx_surface_soil_quality", "3", FOLIAGE_FLAGS);
    categories[3].vars[F_DENSITY] = Cvar_Get("cl_avfx_surface_soil_density", "0.6", FOLIAGE_FLAGS);
    categories[3].vars[F_SIZE] = Cvar_Get("cl_avfx_surface_soil_size", "24", FOLIAGE_FLAGS);
    categories[3].vars[F_SEED] = Cvar_Get("cl_avfx_surface_soil_seed", "0", FOLIAGE_FLAGS);
    categories[3].vars[F_RED] = Cvar_Get("cl_avfx_surface_soil_color_r", "0.24", FOLIAGE_FLAGS);
    categories[3].vars[F_GREEN] = Cvar_Get("cl_avfx_surface_soil_color_g", "0.12", FOLIAGE_FLAGS);
    categories[3].vars[F_BLUE] = Cvar_Get("cl_avfx_surface_soil_color_b", "0.055", FOLIAGE_FLAGS);
    categories[3].vars[F_STATIC] = Cvar_Get("cl_avfx_surface_soil_static_light", "1", FOLIAGE_FLAGS);
    categories[3].vars[F_DYNAMIC] = Cvar_Get("cl_avfx_surface_soil_dynamic_light", "1", FOLIAGE_FLAGS);
    categories[3].vars[F_ROUGHNESS] = Cvar_Get("cl_avfx_surface_soil_roughness", "0.95", FOLIAGE_FLAGS);
    categories[3].vars[F_DIVERSITY] = Cvar_Get("cl_avfx_surface_soil_diversity", "1", FOLIAGE_FLAGS);
    categories[3].vars[F_CLUMPING] = Cvar_Get("cl_avfx_surface_soil_clumping", "0.5", FOLIAGE_FLAGS);
    categories[4].vars[F_ENABLE] = Cvar_Get("cl_avfx_surface_leaves", "0", FOLIAGE_FLAGS);
    categories[4].vars[F_QUALITY] = Cvar_Get("cl_avfx_surface_leaves_quality", "3", FOLIAGE_FLAGS);
    categories[4].vars[F_DENSITY] = Cvar_Get("cl_avfx_surface_leaves_density", "0.6", FOLIAGE_FLAGS);
    categories[4].vars[F_SIZE] = Cvar_Get("cl_avfx_surface_leaves_size", "8", FOLIAGE_FLAGS);
    categories[4].vars[F_SEED] = Cvar_Get("cl_avfx_surface_leaves_seed", "0", FOLIAGE_FLAGS);
    categories[4].vars[F_RED] = Cvar_Get("cl_avfx_surface_leaves_color_r", "0.38", FOLIAGE_FLAGS);
    categories[4].vars[F_GREEN] = Cvar_Get("cl_avfx_surface_leaves_color_g", "0.20", FOLIAGE_FLAGS);
    categories[4].vars[F_BLUE] = Cvar_Get("cl_avfx_surface_leaves_color_b", "0.055", FOLIAGE_FLAGS);
    categories[4].vars[F_STATIC] = Cvar_Get("cl_avfx_surface_leaves_static_light", "1", FOLIAGE_FLAGS);
    categories[4].vars[F_DYNAMIC] = Cvar_Get("cl_avfx_surface_leaves_dynamic_light", "1", FOLIAGE_FLAGS);
    categories[4].vars[F_ROUGHNESS] = Cvar_Get("cl_avfx_surface_leaves_roughness", "0.8", FOLIAGE_FLAGS);
    categories[4].vars[F_DIVERSITY] = Cvar_Get("cl_avfx_surface_leaves_diversity", "1", FOLIAGE_FLAGS);
    categories[4].vars[F_CLUMPING] = Cvar_Get("cl_avfx_surface_leaves_clumping", "0.5", FOLIAGE_FLAGS);
    categories[4].vars[F_WIND] = Cvar_Get("cl_avfx_surface_leaves_wind", "0.25", FOLIAGE_FLAGS);
    categories[2].vars[F_SPREAD] = Cvar_Get("cl_avfx_surface_rubble_size_spread", "0.75", FOLIAGE_FLAGS);
    categories[3].vars[F_SPREAD] = Cvar_Get("cl_avfx_surface_soil_size_spread", "0.4", FOLIAGE_FLAGS);
    categories[4].vars[F_SPREAD] = Cvar_Get("cl_avfx_surface_leaves_size_spread", "0.5", FOLIAGE_FLAGS);
    categories[2].vars[F_COLOR_VARIATION] = Cvar_Get("cl_avfx_surface_rubble_color_variation", "0.4", FOLIAGE_FLAGS);
    categories[3].vars[F_COLOR_VARIATION] = Cvar_Get("cl_avfx_surface_soil_color_variation", "0.4", FOLIAGE_FLAGS);
    categories[4].vars[F_COLOR_VARIATION] = Cvar_Get("cl_avfx_surface_leaves_color_variation", "0.5", FOLIAGE_FLAGS);
    categories[4].vars[F_FALLING] = Cvar_Get("cl_avfx_surface_leaves_falling", "0", FOLIAGE_FLAGS);
    categories[4].vars[F_FALL_SPEED] = Cvar_Get("cl_avfx_surface_leaves_fall_speed", "24", FOLIAGE_FLAGS);
    categories[4].vars[F_FALL_AMOUNT] = Cvar_Get("cl_avfx_surface_leaves_fall_amount", "10", FOLIAGE_FLAGS);
    categories[4].vars[F_OUTDOOR] = Cvar_Get("cl_avfx_surface_leaves_outdoor_only", "1", FOLIAGE_FLAGS);
    static bool registered;
    if (!registered) {
        Cmd_AddCommand("avfx_surface_foliage_info", CL_AVFX_Foliage_Info);
        registered = true;
    }
}
