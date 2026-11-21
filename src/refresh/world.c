/*
Copyright (C) 2003-2006 Andrey Nazarov

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License along
with this program; if not, write to the Free Software Foundation, Inc.,
51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.
*/

#include "gl.h"
#include "avfx_liquid_planar.h"
#include "refresh/q2prox_bsp_tess.h"
#include "../client/avfx.h"
#include "../client/avfx_mirror_surfaces.h"
#include "avfx_black_hole_consumption.h"   /* Package 2 Phase 1: Moon-dust bridge */
#include "avfx_black_hole_surface_lift.h"  /* Package 2 Phase 7: surface matter lift */
#include "avfx_surface_volumes.h"          /* early physical-sky half (P0 2026-08-15) */
#include "avfx_surface_materials.h"        /* compact Surface Coverings replay */


unsigned r_world_diag_markleaves_us_last;
unsigned r_world_diag_marklights_us_last;
unsigned r_world_diag_clear_sky_us_last;
unsigned r_world_diag_setup_us_last;
unsigned r_world_diag_traverse_us_last;
unsigned r_world_diag_geo_us_last;
unsigned r_world_diag_lightmaps_us_last;
unsigned r_world_diag_drawsolid_us_last;
unsigned r_world_diag_flushsolid_us_last;
unsigned r_world_diag_skybox_us_last;
unsigned r_world_diag_sky_overlays_us_last;
void GL_SampleLightPoint(vec3_t color)
{
    const mface_t       *surf = glr.lightpoint.surf;
    const byte          *lightmap;
    const byte          *b1, *b2, *b3, *b4;
    const lightstyle_t  *style;
    float               fracu, fracv;
    float               w1, w2, w3, w4;
    vec3_t              temp;
    int                 s, t, smax, tmax, size;

    s = glr.lightpoint.s;
    t = glr.lightpoint.t;

    fracu = glr.lightpoint.s - s;
    fracv = glr.lightpoint.t - t;

    // compute weights of lightmap blocks
    w1 = (1.0f - fracu) * (1.0f - fracv);
    w2 = fracu * (1.0f - fracv);
    w3 = fracu * fracv;
    w4 = (1.0f - fracu) * fracv;

    smax = surf->lm_width;
    tmax = surf->lm_height;
    size = smax * tmax * 3;

    VectorClear(color);

    // add all the lightmaps with bilinear filtering
    lightmap = surf->lightmap;
    for (int i = 0; i < surf->numstyles; i++) {
        b1 = &lightmap[3 * ((t + 0) * smax + (s + 0))];
        b2 = &lightmap[3 * ((t + 0) * smax + (s + 1))];
        b3 = &lightmap[3 * ((t + 1) * smax + (s + 1))];
        b4 = &lightmap[3 * ((t + 1) * smax + (s + 0))];

        temp[0] = w1 * b1[0] + w2 * b2[0] + w3 * b3[0] + w4 * b4[0];
        temp[1] = w1 * b1[1] + w2 * b2[1] + w3 * b3[1] + w4 * b4[1];
        temp[2] = w1 * b1[2] + w2 * b2[2] + w3 * b3[2] + w4 * b4[2];

        style = LIGHT_STYLE(surf->styles[i]);
        VectorMA(color, style->white, temp, color);

        lightmap += size;
    }
}

static bool GL_LightGridPoint(const lightgrid_t *grid, const vec3_t start, vec3_t color)
{
    vec3_t point, avg;
    uint32_t point_i[3];
    vec3_t samples[8];
    int i, j, mask, numsamples;

    if (!grid->numleafs || !gl_lightgrid->integer)
        return false;

    point[0] = (start[0] - grid->mins[0]) * grid->scale[0];
    point[1] = (start[1] - grid->mins[1]) * grid->scale[1];
    point[2] = (start[2] - grid->mins[2]) * grid->scale[2];

    VectorCopy(point, point_i);
    VectorClear(avg);

    for (i = mask = numsamples = 0; i < 8; i++) {
        uint32_t tmp[3];

        tmp[0] = point_i[0] + ((i >> 0) & 1);
        tmp[1] = point_i[1] + ((i >> 1) & 1);
        tmp[2] = point_i[2] + ((i >> 2) & 1);

        const lightgrid_sample_t *s = BSP_LookupLightgrid(grid, tmp);
        if (!s)
            continue;

        VectorClear(samples[i]);

        for (j = 0; j < grid->numstyles && s->style != 255; j++, s++) {
            const lightstyle_t *style = LIGHT_STYLE(s->style);
            VectorMA(samples[i], style->white, s->rgb, samples[i]);
        }

        // count non-occluded samples
        if (j) {
            mask |= BIT(i);
            VectorAdd(avg, samples[i], avg);
            numsamples++;
        }
    }

    if (!mask)
        return false;

    // replace occluded samples with average
    if (mask != 255) {
        VectorScale(avg, 1.0f / numsamples, avg);
        for (i = 0; i < 8; i++)
            if (!(mask & BIT(i)))
                VectorCopy(avg, samples[i]);
    }

    // trilinear interpolation
    float fx, fy, fz;
    float bx, by, bz;
    vec3_t lerp_x[4];
    vec3_t lerp_y[2];

    fx = point[0] - point_i[0];
    fy = point[1] - point_i[1];
    fz = point[2] - point_i[2];

    bx = 1.0f - fx;
    by = 1.0f - fy;
    bz = 1.0f - fz;

    LerpVector2(samples[0], samples[1], bx, fx, lerp_x[0]);
    LerpVector2(samples[2], samples[3], bx, fx, lerp_x[1]);
    LerpVector2(samples[4], samples[5], bx, fx, lerp_x[2]);
    LerpVector2(samples[6], samples[7], bx, fx, lerp_x[3]);

    LerpVector2(lerp_x[0], lerp_x[1], by, fy, lerp_y[0]);
    LerpVector2(lerp_x[2], lerp_x[3], by, fy, lerp_y[1]);

    LerpVector2(lerp_y[0], lerp_y[1], bz, fz, color);

    GL_AdjustColor(color);

    return true;
}

/* Geometry-only lightpoint query.  Reflection receivers need a current BSP
 * surface/plane even when gl_fullbright skips all colour sampling.  Keeping
 * that contract separate prevents a stale glr.lightpoint from a previous
 * entity from becoming the next model's liquid plane. */
bool GL_QueryLightPoint(const vec3_t start)
{
    const bsp_t     *bsp = gl_static.world.cache;
    int             index;
    lightpoint_t    pt;
    vec3_t          end, mins, maxs;
    const entity_t  *ent;
    const mmodel_t  *model;
    const vec_t     *angles;

    memset(&glr.lightpoint, 0, sizeof(glr.lightpoint));
    glr.lightpoint.fraction = 1.0f;
    VectorCopy(start, glr.lightpoint.pos);

    if (!bsp || !bsp->lightmap || !bsp->nodes)
        return false;

    end[0] = start[0];
    end[1] = start[1];
    end[2] = start[2] - 8192;

    // get base lightpoint from world
    BSP_LightPoint(&glr.lightpoint, start, end, bsp->nodes, gl_static.nolm_mask | SURF_TRANS_MASK);

    // trace to other BSP models
    for (ent = glr.ents.bmodels; ent; ent = ent->next) {
        index = ~ent->model;
        if (index < 1 || index >= bsp->nummodels)
            continue;

        model = &bsp->models[index];
        if (!model->numfaces)
            continue;

        // cull in X/Y plane
        if (!VectorEmpty(ent->angles)) {
            if (fabsf(start[0] - ent->origin[0]) > model->radius)
                continue;
            if (fabsf(start[1] - ent->origin[1]) > model->radius)
                continue;
            angles = ent->angles;
        } else {
            VectorAdd(model->mins, ent->origin, mins);
            VectorAdd(model->maxs, ent->origin, maxs);
            if (start[0] < mins[0] || start[0] > maxs[0])
                continue;
            if (start[1] < mins[1] || start[1] > maxs[1])
                continue;
            angles = NULL;
        }

        BSP_TransformedLightPoint(&pt, start, end, model->headnode,
                                  gl_static.nolm_mask | SURF_TRANS_MASK, ent->origin, angles);

        if (pt.fraction < glr.lightpoint.fraction)
            glr.lightpoint = pt;
    }

    return glr.lightpoint.surf != NULL;
}

static bool GL_LightPoint_(const vec3_t start, vec3_t color)
{
    const bsp_t *bsp = gl_static.world.cache;

    GL_QueryLightPoint(start);
    if (!bsp || !bsp->lightmap)
        return false;

    if (GL_LightGridPoint(&bsp->lightgrid, start, color))
        return true;

    if (!glr.lightpoint.surf)
        return false;

    GL_SampleLightPoint(color);

    GL_AdjustColor(color);

    return true;
}

/* Keep BSP node selection on the exact same radius contract as the lightmap,
 * model-lighting and shader material paths.  Before 2026-07-27 those paths
 * multiplied by gl_dynamic_radius while this traversal used raw intensity.
 * A gently varying source (notably the flashlight's optional 5% flicker)
 * could therefore cross the raw BSP split threshold and pop whole faces even
 * though its requested effective radius was far beyond that split. */
static inline vec_t GL_DynamicLightEffectiveIntensity(const dlight_t *light)
{
    const vec_t radius_scale = gl_dynamic_radius ? gl_dynamic_radius->value : 1.0f;
    return light->intensity * radius_scale;
}

static void GL_MarkLights_r(const mnode_t *node, const dlight_t *light, uint64_t lightbit)
{
    mface_t *face;
    vec_t dot;
    const vec_t effective_intensity = GL_DynamicLightEffectiveIntensity(light);
    int i;

    while (node->plane) {
        dot = PlaneDiffFast(light->transformed, node->plane);
        if (dot > effective_intensity - DLIGHT_CUTOFF) {
            node = node->children[0];
            continue;
        }
        if (dot < -effective_intensity + DLIGHT_CUTOFF) {
            node = node->children[1];
            continue;
        }

        for (i = 0, face = node->firstface; i < node->numfaces; i++, face++) {
            if (face->drawflags & gl_static.nolm_mask)
                continue;
            if (face->dlightframe != glr.dlightframe) {
                face->dlightframe = glr.dlightframe;
                face->dlightbits = 0;
            }
            face->dlightbits |= lightbit;
        }

        GL_MarkLights_r(node->children[0], light, lightbit);
        node = node->children[1];
    }
}

/* World lightmap samples depend on exact lighting inputs, not the camera or
 * frame counter. Compare the complete evaluator input, preserving light order
 * (the darkness boost depends on earlier lights). No time/distance tolerance,
 * reduced update rate or quantization is permitted here. */
typedef struct {
    float lights[MAX_DLIGHTS][7]; /* world origin, colour, intensity */
    float styles[MAX_LIGHTSTYLES];
    float celestial[4];
    float radius, softness, alpha, dark_boost, lm_add, lm_modulate, lm_scale;
    int count, dynamic, falloff, shaders, numfaces;
} world_light_inputs_t;

/* World lightmap samples depend on this frame's lights/styles, not its camera.
 * Keep one CPU result per face across forward, planar and environment views.
 * Brush models own separate transformed-light epochs and must never enter this
 * cache. The small stamp array survives map/context changes; lighting changes
 * advance its epoch, and world/atlas rebuilds explicitly invalidate its inputs. */
static struct {
    const bsp_t *bsp;
    uint32_t *stamp;
    int capacity, frame, dlightframe;
    uint32_t epoch;
    unsigned updates, reused;
    bool prepared;
    bool inputs_valid;
    world_light_inputs_t inputs;
} world_lights;

void GL_InvalidateWorldLights(void)
{
    world_lights.inputs_valid = false;
}

static bool GL_WorldLightsInputsChanged(const bsp_t *bsp)
{
    world_light_inputs_t inputs = {0};
    if (!glr.fd.lightstyles || glr.fd.num_dlights < 0
        || glr.fd.num_dlights > MAX_DLIGHTS) {
        world_lights.inputs_valid = false;
        return true;
    }
    inputs.count = glr.fd.num_dlights;
    inputs.numfaces = bsp->numfaces;
    for (int i = 0; i < inputs.count; i++) {
        VectorCopy(glr.fd.dlights[i].origin, inputs.lights[i]);
        VectorCopy(glr.fd.dlights[i].color, inputs.lights[i] + 3);
        inputs.lights[i][6] = glr.fd.dlights[i].intensity;
    }
    for (int i = 0; i < MAX_LIGHTSTYLES; i++)
        inputs.styles[i] = (LIGHT_STYLE(i))->white;
    CL_AVFX_GetCelestialWorldUniform(inputs.celestial);
    inputs.radius = gl_dynamic_radius ? gl_dynamic_radius->value : 1.0f;
    inputs.softness = gl_dynamic_softness ? gl_dynamic_softness->value : 1.0f;
    inputs.alpha = gl_dynamic_alpha ? gl_dynamic_alpha->value : 1.0f;
    inputs.dark_boost = gl_dynamic_dark_boost ? gl_dynamic_dark_boost->value : 0.0f;
    inputs.dynamic = R_EffectiveDynamic();
    inputs.falloff = gl_dlight_falloff->integer;
    inputs.shaders = gl_static.use_shaders;
    inputs.lm_add = lm.add;
    inputs.lm_modulate = lm.modulate;
    inputs.lm_scale = lm.scale;
    const bool changed = !world_lights.inputs_valid || world_lights.bsp != bsp
        || memcmp(&world_lights.inputs, &inputs, sizeof(inputs));
    world_lights.inputs = inputs;
    world_lights.inputs_valid = true;
    return changed;
}

static void GL_WorldLightsBeginFrame(void)
{
    const bsp_t *bsp = gl_static.world.cache;
    if (!bsp || !bsp->faces || bsp->numfaces <= 0)
        return;
    if (world_lights.capacity < bsp->numfaces) {
        world_lights.stamp = Z_Realloc(world_lights.stamp,
            (size_t)bsp->numfaces * sizeof(*world_lights.stamp));
        world_lights.capacity = bsp->numfaces;
        memset(world_lights.stamp, 0,
            (size_t)world_lights.capacity * sizeof(*world_lights.stamp));
    }
    if (GL_WorldLightsInputsChanged(bsp) || !world_lights.epoch) {
        if (++world_lights.epoch == 0) {
            memset(world_lights.stamp, 0,
                (size_t)world_lights.capacity * sizeof(*world_lights.stamp));
            world_lights.epoch = 1;
        }
    }
    world_lights.bsp = bsp;
    world_lights.frame = glr.drawframe;
    world_lights.dlightframe = glr.dlightframe;
    world_lights.updates = world_lights.reused = 0;
    world_lights.prepared = false;
}

static void GL_PushWorldLights(mface_t *face)
{
    const bsp_t *bsp = gl_static.world.cache;
    const ptrdiff_t index = face - bsp->faces;
    if (world_lights.bsp != bsp || !world_lights.epoch
        || index < 0 || index >= bsp->numfaces
        || index >= world_lights.capacity) {
        GL_PushLights(face);
        return;
    }
    if (world_lights.stamp[index] == world_lights.epoch) {
        world_lights.reused++;
        return;
    }
    GL_PushLights(face);
    world_lights.stamp[index] = world_lights.epoch;
    world_lights.updates++;
}

static void GL_WorldLightsPrepareNode(const mnode_t *node)
{
    while (node && node->plane) {
        for (int i = 0; i < node->numfaces; i++)
            GL_PushWorldLights(&node->firstface[i]);
        GL_WorldLightsPrepareNode(node->children[0]);
        node = node->children[1];
    }
}

static void GL_WorldLightsPrepare(void)
{
    const bsp_t *bsp = gl_static.world.cache;
    if (!R_EffectiveDynamic() || !glr.avfx_mirror_capture_alive
        || !CL_AVFX_MirrorCaptureWanted()
        || !bsp || !bsp->nodes)
        return;
    /* Prepare only the static world, never inline brush-model faces. Lighting
     * is independent of camera visibility. Publish the atlas once before the
     * forward draw: updating it between reflected draws serializes queued GPU
     * readers of the same texture. Unchanged styles remain cheap no-ops. */
    /* Q2PRO leaves models[0].firstface empty; the world node tree, unlike the
     * global face array, contains exactly the static-world face owners. */
    GL_WorldLightsPrepareNode(bsp->nodes);
    world_lights.prepared = true;
}

typedef struct {
    bool active;
    int dlightframe, count;
    vec3_t transformed[MAX_DLIGHTS];
} world_light_scope_t;

static void GL_WorldLightsBeginReplay(world_light_scope_t *scope)
{
    scope->active = world_lights.bsp == gl_static.world.cache
        && world_lights.epoch && world_lights.frame == glr.drawframe
        && glr.fd.num_dlights >= 0 && glr.fd.num_dlights <= MAX_DLIGHTS;
    if (!scope->active)
        return;
    scope->dlightframe = glr.dlightframe;
    scope->count = glr.fd.num_dlights;
    glr.dlightframe = world_lights.dlightframe;
    for (int i = 0; i < scope->count; i++) {
        VectorCopy(glr.fd.dlights[i].transformed, scope->transformed[i]);
        VectorCopy(glr.fd.dlights[i].origin, glr.fd.dlights[i].transformed);
    }
}

static void GL_WorldLightsEndReplay(const world_light_scope_t *scope)
{
    if (!scope->active)
        return;
    glr.dlightframe = scope->dlightframe;
    for (int i = 0; i < scope->count; i++)
        VectorCopy(scope->transformed[i], glr.fd.dlights[i].transformed);
}

void GL_PrintWorldLightReuse(void)
{
    Com_Printf("  mirror world lightmaps: unique_faces=%u reused_faces=%u epoch=%u prepared=%d\n",
               world_lights.updates, world_lights.reused, world_lights.epoch,
               world_lights.prepared);
}

static void GL_MarkLights(void)
{
    int i;
    dlight_t *light;

    glr.dlightframe++;

    for (i = 0, light = glr.fd.dlights; i < glr.fd.num_dlights; i++, light++) {
        VectorCopy(light->origin, light->transformed);
        GL_MarkLights_r(gl_static.world.cache->nodes, light, BIT_ULL(i));
    }
    GL_WorldLightsBeginFrame();
    GL_WorldLightsPrepare();
}

static void GL_TransformLights(const mmodel_t *model)
{
    int i;
    dlight_t *light;
    vec3_t temp;

    glr.dlightframe++;

    for (i = 0, light = glr.fd.dlights; i < glr.fd.num_dlights; i++, light++) {
        VectorSubtract(light->origin, glr.ent->origin, temp);
        VectorRotate(temp, glr.entaxis, light->transformed);
        GL_MarkLights_r(model->headnode, light, BIT_ULL(i));
    }
}

static void GL_AddLights(const vec3_t origin, vec3_t color)
{
    dlight_t *light;
    vec_t f;
    int i;

    /* Q2PRO-X 1.4 — gl_dynamic_dark_boost: same adaptive-darkness scheme
     * as the surface lightmap path in surf.c.  `color` is the per-entity
     * incoming light estimate (already includes static lightmap +
     * celestial-aware ambient).  Use its luminance directly as the
     * receiver-local brightness signal.  Skip the math entirely when the
     * cvar is zero for byte-exact legacy behavior. */
    const float boost_cvar = gl_dynamic_dark_boost ? gl_dynamic_dark_boost->value : 0.0f;
    const bool  boost_on   = boost_cvar > 0.0001f;

    /* Q2PRO-X 1.4 — global radius / softness / alpha (mirror of the
     * surf.c lightmap path so model lighting and surface lighting stay
     * coherent under the same cvars). */
    const float rad_scale = gl_dynamic_radius ? gl_dynamic_radius->value : 1.0f;
    const float softness  = gl_dynamic_softness ? gl_dynamic_softness->value : 1.0f;
    const float alpha     = gl_dynamic_alpha ? gl_dynamic_alpha->value : 1.0f;
    const bool  softness_on = fabsf(softness - 1.0f) > 0.001f;
    const float softness_inv = (softness > 0.0001f) ? (1.0f / softness) : 1.0f;
    if (alpha <= 0.0001f)
        return;  /* fully transparent: skip the dlight pass for this entity */

    for (i = 0, light = glr.fd.dlights; i < glr.fd.num_dlights; i++, light++) {
        /* Apply radius scale via effective intensity. */
        float eff_intensity = light->intensity * rad_scale;
        f = eff_intensity - DLIGHT_CUTOFF - Distance(light->origin, origin);
        if (f > 0) {
            f *= (1.0f / 255);
            /* Softness reshape on the model-side falloff curve.  `f` is
             * already normalized to roughly [0..effective_intensity/255];
             * normalize against `eff_intensity/255` for the pow() shape. */
            if (softness_on && eff_intensity > 0.0001f) {
                float t01 = f / (eff_intensity * (1.0f / 255));
                if (t01 < 0.0f) t01 = 0.0f;
                if (t01 > 1.0f) t01 = 1.0f;
                t01 = powf(t01, softness_inv);
                f = (eff_intensity * (1.0f / 255)) * t01;
            }
            f *= alpha;
            if (boost_on) {
                float base_luma = 0.2126f * color[0] + 0.7152f * color[1] + 0.0722f * color[2];
                if (base_luma < 0.0f) base_luma = 0.0f;
                if (base_luma > 1.0f) base_luma = 1.0f;
                float dark_t = 1.0f - base_luma;
                float boost = 1.0f + dark_t * boost_cvar;
                if (boost < 1.0f) boost = 1.0f;
                if (boost > 20.0f) boost = 20.0f;
                VectorMA(color, f * boost, light->color, color);
            } else {
                VectorMA(color, f, light->color, color);
            }
        }
    }
}

void GL_LightPoint(const vec3_t origin, vec3_t color)
{
    if (gl_fullbright->integer) {
        VectorSet(color, 1, 1, 1);
        return;
    }

    // get lighting from world
    if (!GL_LightPoint_(origin, color))
        VectorSet(color, 1, 1, 1);

    // add dynamic lights
    GL_AddLights(origin, color);

    /* Q2PRO-X P1j-B 2026-05-23 — AVFX celestial entity ambient delta.
     * Adds the pre-computed sun + moon tinted contributions AFTER
     * dynamic lights and BEFORE doublelight scaling (Codex Q3 binding).
     * The struct is evaluated once per frame inside CL_AVFX_GetCelestial
     * and cached; `entity_delta_rgb` is exactly zero when the lighting
     * layer is off, so the addition is a fast no-op in that case. */
    {
        cl_avfx_celestial_lighting_t L;
        CL_AVFX_GetCelestialLighting(&L);
        color[0] += L.entity_delta_rgb[0];
        color[1] += L.entity_delta_rgb[1];
        color[2] += L.entity_delta_rgb[2];
    }
    CL_AVFX_AddFlashlightEntityLight(origin, color);

    if (gl_doublelight_entities->integer) {
        // apply modulate twice to mimic original ref_gl behavior
        VectorScale(color, gl_static.entity_modulate, color);
    }
}

void R_LightPoint(const vec3_t origin, vec3_t color)
{
    GL_LightPoint(origin, color);

    color[0] = Q_clipf(color[0], 0, 1);
    color[1] = Q_clipf(color[1], 0, 1);
    color[2] = Q_clipf(color[2], 0, 1);
}

/* Q2PRO-X 1.5 Surface Objects / Grass 2026-07-11 — STATIC world-only light
 * sample, safe to call from the CLIENT outside R_RenderFrame (e.g. from
 * CL_AVFX grass cell build inside CL_AddEntities).  Unlike R_LightPoint /
 * GL_LightPoint_, this deliberately does NOT iterate glr.ents.bmodels (the
 * refresh per-frame entity list, only valid mid-R_RenderFrame — a stale
 * pointer here crashes on the first frame of a new map), and skips dynamic
 * lights + AVFX celestial/flashlight deltas.  It samples only the world
 * lightmap / light grid, which depend on gl_static.world.cache (map-static),
 * so grass gets a stable per-cell static light without a render-time context. */
void R_AVFX_SampleStaticWorldLight(const vec3_t start, vec3_t color)
{
    const bsp_t  *bsp = gl_static.world.cache;
    vec3_t        end;
    lightpoint_t  lp;

    /* Neutral mid default: not fullbright, not black.  Used when there is no
     * lightmap surface below the point (grass color cvars scale from here). */
    VectorSet(color, 0.5f, 0.5f, 0.5f);
    if (!bsp || !bsp->lightmap)
        return;

    end[0] = start[0];
    end[1] = start[1];
    end[2] = start[2] - 8192;

    /* BSP_LightPoint only traces the BSP for the surface + lightmap texel
     * coords (surf / s / t); it does NOT read lightstyles, so it is safe from
     * the client outside R_RenderFrame.  Use a LOCAL lightpoint_t so we never
     * touch the refresh per-frame scratch glr.lightpoint. */
    memset(&lp, 0, sizeof(lp));
    BSP_LightPoint(&lp, start, end, bsp->nodes,
                   gl_static.nolm_mask | SURF_TRANS_MASK);
    if (!lp.surf || !lp.surf->lightmap
     || lp.surf->lm_width <= 0 || lp.surf->lm_height <= 0)
        return;   /* leave neutral default */

    /* Sample the BASE lightmap texel (style 0) directly.  Deliberately NO
     * LIGHT_STYLE lookup (GL_SampleLightPoint / GL_LightGridPoint both read
     * glr.lightstyles, a render-frame array that is NULL here on the first map
     * frame -> the crash this replaces), NO dynamic lights and NO bilinear
     * +1 texel fetch (bounds-clamped nearest sample avoids an OOB read). */
    int smax = lp.surf->lm_width;
    int tmax = lp.surf->lm_height;
    int s = (int)lp.s;
    int t = (int)lp.t;
    if (s < 0) s = 0; else if (s > smax - 1) s = smax - 1;
    if (t < 0) t = 0; else if (t > tmax - 1) t = tmax - 1;

    const byte *tex = &lp.surf->lightmap[3 * (t * smax + s)];
    /* ~2x overbright so grass reads at a natural brightness; clamp to [0,1]. */
    color[0] = Q_clipf(tex[0] * (2.0f / 255.0f), 0.0f, 1.0f);
    color[1] = Q_clipf(tex[1] * (2.0f / 255.0f), 0.0f, 1.0f);
    color[2] = Q_clipf(tex[2] * (2.0f / 255.0f), 0.0f, 1.0f);
}

static void GL_MarkLeaves(void)
{
    const bsp_t *bsp = gl_static.world.cache;
    const mleaf_t *leaf;
    visrow_t vis1, vis2;
    int i, cluster1, cluster2;
    vec3_t tmp;

    if (gl_lockpvs->integer)
        return;

    leaf = BSP_PointLeaf(bsp->nodes, glr.fd.vieworg);
    cluster1 = cluster2 = leaf->cluster;
    VectorCopy(glr.fd.vieworg, tmp);
    if (!leaf->contents[0])
        tmp[2] -= 16;
    else
        tmp[2] += 16;
    leaf = BSP_PointLeaf(bsp->nodes, tmp);
    if (!(leaf->contents[0] & CONTENTS_SOLID))
        cluster2 = leaf->cluster;

    if (cluster1 == glr.viewcluster1 && cluster2 == glr.viewcluster2)
        return;

    glr.visframe++;
    glr.viewcluster1 = cluster1;
    glr.viewcluster2 = cluster2;

    if (!bsp->vis || gl_novis->integer || cluster1 == -1) {
        // mark everything visible
        for (i = 0; i < bsp->numnodes; i++)
            bsp->nodes[i].visframe = glr.visframe;

        for (i = 0; i < bsp->numleafs; i++)
            bsp->leafs[i].visframe = glr.visframe;

        glr.nodes_visible = bsp->numnodes;
        return;
    }

    BSP_ClusterVis(bsp, &vis1, cluster1, DVIS_PVS);
    if (cluster1 != cluster2) {
        BSP_ClusterVis(bsp, &vis2, cluster2, DVIS_PVS);
        int longs = VIS_FAST_LONGS(bsp->visrowsize);
        for (i = 0; i < longs; i++)
            vis1.l[i] |= vis2.l[i];
    }

    glr.nodes_visible = 0;
    for (i = 0, leaf = bsp->leafs; i < bsp->numleafs; i++, leaf++) {
        cluster1 = leaf->cluster;
        if (cluster1 == -1)
            continue;
        if (!Q_IsBitSet(vis1.b, cluster1))
            continue;
        // mark parent nodes visible
        for (mnode_t *node = (mnode_t *)leaf; node && node->visframe != glr.visframe; node = node->parent) {
            node->visframe = glr.visframe;
            glr.nodes_visible++;
        }
    }
}

#define BACKFACE_EPSILON    0.01f

void GL_DrawBspModel(mmodel_t *model)
{
    mface_t *face;
    vec3_t bounds[2];
    vec_t dot;
    vec3_t transformed, temp;
    entity_t *ent = glr.ent;
    glCullResult_t cull;
    glStateBits_t skymask;
    int i;

    if (!model->numfaces)
        return;

    if (glr.entrotated) {
        cull = GL_CullSphere(ent->origin, model->radius);
        if (cull == CULL_OUT) {
            c.spheresCulled++;
            return;
        }
        if (cull == CULL_CLIP) {
            VectorCopy(model->mins, bounds[0]);
            VectorCopy(model->maxs, bounds[1]);
            cull = GL_CullLocalBox(ent->origin, bounds);
            if (cull == CULL_OUT) {
                c.rotatedBoxesCulled++;
                return;
            }
        }
        VectorSubtract(glr.fd.vieworg, ent->origin, temp);
        VectorRotate(temp, glr.entaxis, transformed);
    } else {
        VectorAdd(model->mins, ent->origin, bounds[0]);
        VectorAdd(model->maxs, ent->origin, bounds[1]);
        cull = GL_CullBox(bounds);
        if (cull == CULL_OUT) {
            c.boxesCulled++;
            return;
        }
        VectorSubtract(glr.fd.vieworg, ent->origin, transformed);
    }

    GL_TransformLights(model);

    GL_RotateForEntity();

    skymask = gl_static.use_bmodel_skies ? GLS_SKY_MASK : 0;

    GL_BindArrays(VA_3D);

    const float backface_eps = BACKFACE_EPSILON
                             + Q2PX_BspTess_MaxOutwardDisplacement();

    GL_ClearSolidFaces();

    // draw visible faces
    for (i = 0, face = model->firstface; i < model->numfaces; i++, face++) {
        // sky faces don't have their polygon built
        if (face->drawflags & SURF_SKY && !(face->statebits & skymask))
            continue;
        if (face->drawflags & SURF_NODRAW)
            continue;

        dot = PlaneDiffFast(transformed, face->plane);
        /* A displaced surface occupies space IN FRONT of its authored plane, so
         * that plane is no longer the last thing a viewer can see of it.  Keep
         * the face until the camera is past everything the displacement can
         * reach; otherwise a wall drops its whole relief the instant the camera
         * crosses the plane, which reads as tessellation switching off as soon
         * as the surface turns edge-on.  With displacement at zero this is the
         * original epsilon exactly. */
        if ((face->drawflags & DSURF_PLANEBACK) ? (dot > backface_eps) : (dot < -backface_eps)) {
            c.facesCulled++;
            continue;
        }

        if (R_EffectiveDynamic())
            GL_PushLights(face);

        if (face->drawflags & SURF_TRANS_MASK) {
            if (model->drawframe != glr.drawframe)
                GL_AddAlphaFace(face);
            continue;
        }

        GL_AddSolidFace(face);
    }

    if (R_EffectiveDynamic())
        GL_UploadLightmaps();

    GL_DrawSolidFaces();

    GL_Flush3D();

    // protect against infinite loop if the same inline model
    // with alpha faces is referenced by multiple entities
    model->drawframe = glr.drawframe;
}

/* Opaque architectural movers are part of the planar SCENE, not the optional
 * alias-model layer. The caller already owns a coherent reflected camera,
 * frustum, clip projection, winding and full scene target. Reuse the real BSP
 * draw so translation/rotation, backfaces, lightmaps and tessellation match.
 * Never invent unavailable network entities or replay all BSP submodels. */
void GL_DrawBspModelsReflected(void)
{
    bsp_t *const bsp = gl_static.world.cache;
    if (!bsp || !glr.ents.bmodels)
        return;

    entity_t *const saved_ent = glr.ent;
    vec3_t saved_axis[3];
    memcpy(saved_axis, glr.entaxis, sizeof(saved_axis));
    const bool saved_rotated = glr.entrotated;
    const float saved_scale = glr.entscale, saved_cullscale = glr.entcullscale;
    mat4_t saved_matrix;
    memcpy(saved_matrix, glr.entmatrix, sizeof(saved_matrix));
    const glUniformBlock_t saved_block = gls.u_block;
    const bool saved_alpha_queued = glr.avfx_water_depth_alpha_queued;
    GL_PushAlphaFaceScope();
    const int saved_water_recv = R_AvfxWaterReflectPushScope();
    GL_RestoreEngineVertexArrays();

    for (entity_t *ent = glr.ents.bmodels; ent; ent = ent->next) {
        const int index = ~ent->model;
        if (!(ent->model & BIT(31)) || index < 1 || index >= bsp->nummodels)
            continue;
        mmodel_t *const model = &bsp->models[index];
        const int saved_drawframe = model->drawframe;
        glr.ent = ent;
        GL_SetEntityAxis();
        GL_DrawBspModel(model);
        model->drawframe = saved_drawframe;
        glr.avfx_bmodels_reflected++;
        glr.avfx_bmodels_reflected_total++;
    }

    /* A reflected transparent face must never re-thread the still-live
     * forward alpha chain. No transparent-BSP replay is introduced here. */
    GL_PopAlphaFaceScope();
    R_AvfxWaterReflectPopScope(saved_water_recv);
    glr.avfx_water_depth_alpha_queued = saved_alpha_queued;
    glr.ent = saved_ent;
    memcpy(glr.entaxis, saved_axis, sizeof(saved_axis));
    glr.entrotated = saved_rotated;
    glr.entscale = saved_scale;
    glr.entcullscale = saved_cullscale;
    memcpy(glr.entmatrix, saved_matrix, sizeof(saved_matrix));
    GL_ForceMatrix(glr.viewmatrix);
    gls.u_block = saved_block;
    gls.u_block_dirty = true;
    GL_LoadUniforms();
}

#define NODE_CLIPPED    0
#define NODE_UNCLIPPED  MASK(4)

static inline bool GL_ClipNode(const mnode_t *node, int *clipflags)
{
    int flags = *clipflags;
    box_plane_t bits;
    const vec_t *mins = node->mins;
    const vec_t *maxs = node->maxs;
    vec3_t expanded_mins, expanded_maxs;

    if (flags == NODE_UNCLIPPED)
        return true;

    /* A flat BSP node can be just outside the camera frustum while its
     * outward tessellated relief reaches into it.  Expand the normal traversal
     * bounds instead of drawing raw PVS faces after traversal: all original
     * PVS, area and BSP-side visibility rules remain authoritative. */
    const float expand = Q2PX_BspTess_WorldCullExpansion();
    if (expand > 0.0f) {
        for (int axis = 0; axis < 3; axis++) {
            expanded_mins[axis] = node->mins[axis] - expand;
            expanded_maxs[axis] = node->maxs[axis] + expand;
        }
        mins = expanded_mins;
        maxs = expanded_maxs;
    }

    for (int i = 0, mask = 1; i < 4; i++, mask <<= 1) {
        if (flags & mask)
            continue;
        bits = BoxOnPlaneSide(mins, maxs, &glr.frustumPlanes[i]);
        if (bits == BOX_BEHIND)
            return false;
        if (bits == BOX_INFRONT)
            flags |= mask;
    }

    *clipflags = flags;
    return true;
}

static inline void GL_DrawLeaf(const mleaf_t *leaf)
{
    // FIXME: use `&' here?
    if (leaf->contents[0] == CONTENTS_SOLID)
        return; // solid leaf

    if (glr.fd.areabits && !Q_IsBitSet(glr.fd.areabits, leaf->area))
        return; // door blocks sight

    for (int i = 0; i < leaf->numleaffaces; i++)
        leaf->firstleafface[i]->drawframe = glr.drawframe;

    c.leavesDrawn++;
}

static inline void GL_DrawNode(const mnode_t *node, bool world_lighting)
{
    mface_t *face;
    int i;

    for (i = 0, face = node->firstface; i < node->numfaces; i++, face++) {
        if (face->drawframe != glr.drawframe)
            continue;

        if (face->drawflags & SURF_SKY && !(face->statebits & GLS_SKY_MASK)) {
            R_AddSkySurface(face);
            continue;
        }

        if (face->drawflags & SURF_NODRAW)
            continue;

        if (R_EffectiveDynamic()) {
            if (world_lighting)
                GL_PushWorldLights(face);
            else
                GL_PushLights(face);
        }

        if (face->drawflags & SURF_TRANS_MASK)
            GL_AddAlphaFace(face);
        else
            GL_AddSolidFace(face);
    }

    c.nodesDrawn++;
}

static void GL_WorldNode_r(const mnode_t *node, int clipflags)
{
    int side;
    vec_t dot;

    while (node->visframe == glr.visframe) {
        if (!GL_ClipNode(node, &clipflags)) {
            c.nodesCulled++;
            break;
        }

        if (!node->plane) {
            GL_DrawLeaf((const mleaf_t *)node);
            break;
        }

        dot = PlaneDiffFast(glr.fd.vieworg, node->plane);
        side = dot < 0;

        GL_WorldNode_r(node->children[side], clipflags);

        GL_DrawNode(node, true);

        node = node->children[side ^ 1];
    }
}

/*
 * TZ 2026-07-10 (AVFX Mirror Surfaces P2) — REFLECTED world pass for the planar
 * mirror capture.  Lives here because the node walk (GL_WorldNode_r) is file-local.
 *
 * Geometry: the caller passes view*Rm (Rm = reflection about the mirror plane).
 * Drawing the world through proj * (view*Rm) puts the MIRROR IMAGE of a world
 * point exactly on the pixel where its reflection belongs, so the receiver can
 * sample the capture at its own screen UV.  This is what makes content that is
 * OFF-SCREEN for the forward camera (behind the player) appear in the mirror —
 * a real mirror shows it, so it must be rendered.
 *
 * Deliberate choices:
 *  - PVS is anchored to the BSP leaves adjacent to every exact receiver face
 *    on the canonical mirror plane.  The reflected camera can be inside solid
 *    space (a floor mirror puts it below the floor), while the player's PVS
 *    changes abruptly at leaf boundaries and used to remove hundreds of faces
 *    from an otherwise unchanged reflection.  Receiver PVS is conservative,
 *    stable and still much smaller than rendering the whole map.
 *  - Clip against the capture owner's frustum. Planar mirrors reflect all
 *    four side planes together with the camera before entering this scope;
 *    cubemap captures install their own face frustum. The player's FORWARD
 *    frustum must never be used here. Oblique clipping changes only projection
 *    Z, so these side planes still match the complete capture target. The
 *    shared clipper expands node bounds for the full tessellated displacement.
 *  - face->drawframe is SAVED and RESTORED around the walk.  Bumping glr.drawframe
 *    alone is NOT isolation: the walk re-stamps the shared face marks, so the
 *    forward frame's "visible this frame" signal — which the mirror selection and
 *    the receiver draw both consume — would be destroyed (proven: receiver drew
 *    0 faces).  The bump is still needed so the collector does not dedup the
 *    faces away as "already added this frame".
 *  - Reflected views reuse this frame's world lightmaps. Faces first reached here
 *    receive their current world-space lighting once, uploaded before drawing.
 *    The caller's brush-light transform/epoch is restored on exit.
 *
 * Caller owns the target FBO, the CCW winding (a reflection reverses it), the
 * viewport, and the full state restore.
 */
static int *s_reflect_saved_drawframe;
static int  s_reflect_saved_cap;

static uint32_t *s_reflect_face_mark;
static uint32_t *s_reflect_node_mark;
static uint32_t *s_reflect_leaf_mark;
static int s_reflect_face_cap, s_reflect_node_cap, s_reflect_leaf_cap;
static uint32_t s_reflect_mark_generation;
static bool s_reflect_all_visible;

static bool GL_ReflectedNodeVisible(const bsp_t *bsp, const mnode_t *node)
{
    if (s_reflect_all_visible)
        return true;
    if (!node->plane) {
        const ptrdiff_t index = (const mleaf_t *)node - bsp->leafs;
        return index >= 0 && index < bsp->numleafs
            && s_reflect_leaf_mark[index] == s_reflect_mark_generation;
    }
    const ptrdiff_t index = node - bsp->nodes;
    return index >= 0 && index < bsp->numnodes
        && s_reflect_node_mark[index] == s_reflect_mark_generation;
}

static void GL_WorldNodeReflected_r(const bsp_t *bsp, const mnode_t *node,
                                    int clipflags, bool world_lighting)
{
    while (GL_ReflectedNodeVisible(bsp, node)) {
        if (!GL_ClipNode(node, &clipflags)) {
            c.nodesCulled++;
            break;
        }
        if (!node->plane) {
            GL_DrawLeaf((const mleaf_t *)node);
            break;
        }

        const int side = PlaneDiffFast(glr.fd.vieworg, node->plane) < 0;
        GL_WorldNodeReflected_r(bsp, node->children[side], clipflags, world_lighting);
        GL_DrawNode(node, world_lighting);
        node = node->children[side ^ 1];
    }
}

static bool GL_BuildReflectedReceiverPVS(const bsp_t *bsp,
                                         const int *receiver_faces,
                                         int num_receiver_faces)
{
    if (!bsp || !bsp->faces || !bsp->nodes || !bsp->leafs
        || ((!receiver_faces || num_receiver_faces <= 0) && !glr.avfx_environment_capture))
        return false;

    bool resized = false;
    if (s_reflect_face_cap < bsp->numfaces) {
        s_reflect_face_mark = Z_Realloc(s_reflect_face_mark,
            (size_t)bsp->numfaces * sizeof(*s_reflect_face_mark));
        s_reflect_face_cap = bsp->numfaces;
        resized = true;
    }
    if (s_reflect_node_cap < bsp->numnodes) {
        s_reflect_node_mark = Z_Realloc(s_reflect_node_mark,
            (size_t)bsp->numnodes * sizeof(*s_reflect_node_mark));
        s_reflect_node_cap = bsp->numnodes;
        resized = true;
    }
    if (s_reflect_leaf_cap < bsp->numleafs) {
        s_reflect_leaf_mark = Z_Realloc(s_reflect_leaf_mark,
            (size_t)bsp->numleafs * sizeof(*s_reflect_leaf_mark));
        s_reflect_leaf_cap = bsp->numleafs;
        resized = true;
    }
    if (resized) {
        memset(s_reflect_face_mark, 0,
            (size_t)s_reflect_face_cap * sizeof(*s_reflect_face_mark));
        memset(s_reflect_node_mark, 0,
            (size_t)s_reflect_node_cap * sizeof(*s_reflect_node_mark));
        memset(s_reflect_leaf_mark, 0,
            (size_t)s_reflect_leaf_cap * sizeof(*s_reflect_leaf_mark));
        s_reflect_mark_generation = 0;
    }

    if (++s_reflect_mark_generation == 0) {
        memset(s_reflect_face_mark, 0,
            (size_t)s_reflect_face_cap * sizeof(*s_reflect_face_mark));
        memset(s_reflect_node_mark, 0,
            (size_t)s_reflect_node_cap * sizeof(*s_reflect_node_mark));
        memset(s_reflect_leaf_mark, 0,
            (size_t)s_reflect_leaf_cap * sizeof(*s_reflect_leaf_mark));
        s_reflect_mark_generation = 1;
    }

    for (int i = 0; i < num_receiver_faces; i++) {
        const int fi = receiver_faces[i];
        if (fi >= 0 && fi < bsp->numfaces)
            s_reflect_face_mark[fi] = s_reflect_mark_generation;
    }

    visrow_t seed_clusters, receiver_pvs, cluster_pvs;
    memset(&seed_clusters, 0, sizeof(seed_clusters));
    memset(&receiver_pvs, 0, sizeof(receiver_pvs));
    int seed_count = 0;
    if (glr.avfx_environment_capture) {
        /* A cubemap uses its own fixed BSP cluster, NOT player PVS and NOT
         * an unpruned traversal of every room on the map. */
        const mleaf_t *leaf = BSP_PointLeaf(bsp->nodes,glr.fd.vieworg);
        if (leaf->cluster < 0) return false;
        BSP_ClusterVis(bsp,&receiver_pvs,leaf->cluster,DVIS_PVS);
        seed_count = 1;
    }
    for (int i = 0; i < bsp->numleafs; i++) {
        if (glr.avfx_environment_capture) break;
        const mleaf_t *leaf = &bsp->leafs[i];
        if (leaf->contents[0] == CONTENTS_SOLID || leaf->cluster < 0)
            continue;

        bool touches_receiver = false;
        for (int f = 0; f < leaf->numleaffaces; f++) {
            const ptrdiff_t fi = leaf->firstleafface[f] - bsp->faces;
            if (fi >= 0 && fi < bsp->numfaces
                && s_reflect_face_mark[fi] == s_reflect_mark_generation) {
                touches_receiver = true;
                break;
            }
        }
        if (!touches_receiver || Q_IsBitSet(seed_clusters.b, leaf->cluster))
            continue;

        Q_SetBit(seed_clusters.b, leaf->cluster);
        memset(&cluster_pvs, 0, sizeof(cluster_pvs));
        BSP_ClusterVis(bsp, &cluster_pvs, leaf->cluster, DVIS_PVS);
        for (int b = 0; b < bsp->visrowsize; b++)
            receiver_pvs.b[b] |= cluster_pvs.b[b];
        seed_count++;
    }
    if (seed_count <= 0)
        return false;

    for (int i = 0; i < bsp->numleafs; i++) {
        mleaf_t *leaf = &bsp->leafs[i];
        if (leaf->cluster < 0 || !Q_IsBitSet(receiver_pvs.b, leaf->cluster))
            continue;

        s_reflect_leaf_mark[i] = s_reflect_mark_generation;
        for (mnode_t *node = leaf->parent; node; node = node->parent) {
            const ptrdiff_t ni = node - bsp->nodes;
            if (ni < 0 || ni >= bsp->numnodes)
                break;
            if (s_reflect_node_mark[ni] == s_reflect_mark_generation)
                break;
            s_reflect_node_mark[ni] = s_reflect_mark_generation;
        }
    }
    return true;
}

void GL_DrawWorldReflected(const GLfloat *mirror_view,
                           const int *receiver_faces, int num_receiver_faces,
                           r_reflected_world_sky_callback_t sky_complete,
                           void *sky_opaque)
{
    if (!gl_static.world.cache || !gl_static.world.cache->nodes || !mirror_view)
        return;

    bsp_t *const bsp = gl_static.world.cache;
    if (!bsp->faces || bsp->numfaces <= 0)
        return;

    /* Snapshot the forward frame's face marks before the reflected walk clobbers
     * them, and restore them verbatim afterwards. */
    if (s_reflect_saved_cap < bsp->numfaces) {
        s_reflect_saved_drawframe = Z_Realloc(s_reflect_saved_drawframe,
                                              sizeof(int) * bsp->numfaces);
        s_reflect_saved_cap = bsp->numfaces;
    }
    for (int i = 0; i < bsp->numfaces; i++)
        s_reflect_saved_drawframe[i] = bsp->faces[i].drawframe;

    entity_t *const saved_ent = glr.ent;
    GLfloat saved_view[16];
    memcpy(saved_view, glr.viewmatrix, sizeof(saved_view));
    const int saved_drawframe = glr.drawframe;

    /* Malformed/custom BSP data can lack leaf adjacency for a surface.  In
     * that case correctness wins: use an unpruned walk for this capture rather
     * than silently falling back to the unstable player PVS. */
    s_reflect_all_visible = !GL_BuildReflectedReceiverPVS(
        bsp, receiver_faces, num_receiver_faces);
    world_light_scope_t light_scope;
    GL_WorldLightsBeginReplay(&light_scope);

    /* Bugs/91 #5/#6 — this walk re-enters the world COLLECTORS, which append to
     * per-frame lists the forward frame still owns and consumes after us:
     *  - the alpha chain is threaded through mface_t::next itself, so re-adding
     *    an already-listed face makes it CYCLIC and GL_DrawAlphaFaces spins
     *    forever (the PO's black screen + the nvoglv64 fault);
     *  - the water receiver list would collect duplicate faces.
     * Both are scoped to this pass and restored verbatim.  Only maps with
     * TRANSPARENT world faces could hit the cyclic chain, which is why q2dm1
     * (opaque water) tested green and cor_ffa_d hangs on the spawn view.
     * The transparent faces this walk collects are dropped for now: drawing them
     * reflected is a §5.2 capture item, not part of the hang fix. */
    GL_PushAlphaFaceScope();
    const int saved_water_recv = R_AvfxWaterReflectPushScope();
    const bool saved_alpha_queued = glr.avfx_water_depth_alpha_queued;

    glr.ent = &gl_world;
    glr.drawframe++;              /* so the collector does not dedup the faces away */

    memcpy(glr.viewmatrix, mirror_view, sizeof(saved_view));
    /* glr.viewmatrix keeps the same address while its bytes change. The normal
     * pointer-identity cache therefore cannot detect this reflected camera. */
    GL_ForceMatrix(glr.viewmatrix);

    R_ClearSkyBox();
    /* AVFX receiver/celestial passes own private VAOs.  On native WGL the
     * element-array binding belongs to the physically active VAO, while
     * GL_BindArrays below is cache-driven.  Restore the engine VAO and
     * invalidate its VBO/EBO cache before this nested world draw; otherwise
     * the first visible SURF_SKY batch can upload/read the streaming indices
     * through a private AVFX VAO and fault inside nvoglv64. */
    GL_RestoreEngineVertexArrays();
    GL_BindArrays(VA_3D);
    GL_ClearSolidFaces();
    GL_WorldNodeReflected_r(bsp, bsp->nodes, NODE_CLIPPED, light_scope.active);
    R_AvfxLiquidPlanar_CostMark("world-traverse");

    GL_AddGeoRoundFaces();
    /* Planar consumers already have the complete current world atlas before
     * the forward draw. Only an independent environment-only capture may need
     * previously unseen faces here; never re-upload between prepared mirrors. */
    if (light_scope.active && R_EffectiveDynamic() && !world_lights.prepared)
        GL_UploadLightmaps();
    GL_DrawSolidFacesSkyLast();
    GL_Flush3D();
    /* Surface Coverings is a compact final-BSP replay.  Run it while the
     * reflected traversal's exact face marks and camera are still live; the
     * module then restores the ordinary batcher before the sky callback. */
    R_AvfxLiquidPlanar_CostMark("world-solid");
    R_AvfxSurfaceMaterials_DrawCoverings();
    R_AvfxSurfaceMaterials_DrawPostCoverings();
    R_AvfxSurfaceMaterials_DrawCrawlers();
    R_AvfxLiquidPlanar_CostMark("world-materials");
    R_DrawSkyBox();
    R_AvfxLiquidPlanar_CostMark("world-sky");
    if (sky_complete) {
        /* Overlay passes drawn from this callback belong to the OWNER's
         * drawframe: the reflected Surface Volumes SKY half stamps a ticket
         * its post-alias world half must find under the restored frame
         * number.  The nested value returns right after, for the pops that
         * still compare against the reflected walk's marks. */
        const int nested_drawframe = glr.drawframe;
        glr.drawframe = saved_drawframe;
        sky_complete(sky_opaque);
        glr.drawframe = nested_drawframe;
    }

    GL_PopAlphaFaceScope();
    GL_WorldLightsEndReplay(&light_scope);
    R_AvfxWaterReflectPopScope(saved_water_recv);
    glr.avfx_water_depth_alpha_queued = saved_alpha_queued;

    glr.drawframe = saved_drawframe;
    memcpy(glr.viewmatrix, saved_view, sizeof(saved_view));
    GL_ForceMatrix(glr.viewmatrix);
    glr.ent = saved_ent;

    /* Restore the forward frame's face marks EXACTLY as they were. */
    for (int i = 0; i < bsp->numfaces; i++)
        bsp->faces[i].drawframe = s_reflect_saved_drawframe[i];

    /* The forward frame's solid-face batch was consumed by this pass; leave the
     * batcher empty and consistent for whatever draws next. */
    GL_ClearSolidFaces();
}

void GL_DrawWorld(void)
{
    uint64_t _stage_t0;


    /* P3-tex — SP liquid swap: recompute statebits if the swap eligibility
     * changed since the last frame (latched deathmatch applied after a reload,
     * or a live cvar toggle).  Cheap no-op when unchanged. */
    R_Q2ProX_LiquidSwapFrameCheck();

    r_world_diag_markleaves_us_last = 0;
    r_world_diag_marklights_us_last = 0;
    r_world_diag_clear_sky_us_last = 0;
    r_world_diag_setup_us_last = 0;
    r_world_diag_traverse_us_last = 0;
    r_world_diag_geo_us_last = 0;
    r_world_diag_lightmaps_us_last = 0;
    r_world_diag_drawsolid_us_last = 0;
    r_world_diag_flushsolid_us_last = 0;
    r_world_diag_skybox_us_last = 0;
    r_world_diag_sky_overlays_us_last = 0;

    // auto cycle the world frame for texture animation
    gl_world.frame = (int)(glr.fd.time * 2);

    glr.ent = &gl_world;

    _stage_t0 = Sys_Microseconds();
    GL_MarkLeaves();
    r_world_diag_markleaves_us_last = (unsigned)(Sys_Microseconds() - _stage_t0);

    _stage_t0 = Sys_Microseconds();
    GL_MarkLights();
    r_world_diag_marklights_us_last = (unsigned)(Sys_Microseconds() - _stage_t0);

    _stage_t0 = Sys_Microseconds();
    R_ClearSkyBox();
    r_world_diag_clear_sky_us_last = (unsigned)(Sys_Microseconds() - _stage_t0);

    _stage_t0 = Sys_Microseconds();
    GL_LoadMatrix(glr.viewmatrix);

    /* WGL BSP tessellation — lazily build/validate patch resources and latch
     * the per-frame effective flag before the solid-face batcher runs.  The
     * build (when it happens) scrubs the binding caches, so it precedes the
     * GL_BindArrays(VA_3D) that re-specifies the world VA state. */
    Q2PX_BspTess_BeginFrameWorld();

    GL_BindArrays(VA_3D);

    GL_ClearSolidFaces();
    r_world_diag_setup_us_last = (unsigned)(Sys_Microseconds() - _stage_t0);

    _stage_t0 = Sys_Microseconds();
    GL_WorldNode_r(gl_static.world.cache->nodes,
                   gl_cull_nodes->integer ? NODE_CLIPPED : NODE_UNCLIPPED);
    r_world_diag_traverse_us_last = (unsigned)(Sys_Microseconds() - _stage_t0);

    _stage_t0 = Sys_Microseconds();
    GL_AddGeoRoundFaces();
    r_world_diag_geo_us_last = (unsigned)(Sys_Microseconds() - _stage_t0);

    if (R_EffectiveDynamic()) {
        _stage_t0 = Sys_Microseconds();
        GL_UploadLightmaps();
        r_world_diag_lightmaps_us_last = (unsigned)(Sys_Microseconds() - _stage_t0);
    }

    _stage_t0 = Sys_Microseconds();
    GL_ResetFlush3DDiag();
    GL_DrawSolidFaces();
    r_world_diag_drawsolid_us_last = (unsigned)(Sys_Microseconds() - _stage_t0);

    _stage_t0 = Sys_Microseconds();
    GL_Flush3D();
    r_world_diag_flushsolid_us_last = (unsigned)(Sys_Microseconds() - _stage_t0);

    _stage_t0 = Sys_Microseconds();
    R_DrawSkyBox();
    GL_DrawAvfxMistBillowsSkyPass();
    R_DrawAvfxBlackHoleSurfaceLiftSkyPass();
    /* Surface Volumes early physical-sky half — the same authoritative seam
     * as the reference sky passes above: the forward world still owns its SKY
     * stencil and sky bounds here.  The late WORLD half consumes the paired
     * ticket in the ordinary direct draw later this same drawframe. */
    R_AvfxSurfaceVolumes_DrawSkyPass();
    /* NOTE: AVFX spaceships are drawn in the normal entity pass (GL_DrawEntities),
     * NOT here.  A mid-GL_DrawWorld GL_DrawAliasModel faulted inside ANGLE/libGLESv2
     * on the PO's machine (CrashReport04/05, identical 0xC0000005 offset) even after
     * a shared-VAO rebind — the overlay-hooked (RTSS/ShadowPlay) driver does not
     * tolerate an alias draw at this point.  See
     * memory/reference_avfx_celestial_alias_draw_needs_vao_rebind. */
    r_world_diag_skybox_us_last = (unsigned)(Sys_Microseconds() - _stage_t0);

    _stage_t0 = Sys_Microseconds();
    /* Package 2 Phase 1 — Moon-dust bridge.  Drawn first among the celestial-dome
     * billboard passes (right after the sky composite that carries the Package 1
     * black hole and the Moon body), so it reads as the deepest layer: dim dust
     * behind the brighter stars/comets/meteors.  It fades out at the Moon limb
     * (emerges from behind the body) and into the black-hole core.  No-op with
     * zero GL work when its master is off. */
    R_DrawAvfxBlackHoleConsumptionPass();

    /* M2.2.2 Phase 3a — heat-shimmer billboard halo around each impact
     * meteor head.  Runs BEFORE the M2 impacts head/tail draws so the
     * bolide itself is not distorted by its own heat field (per Codex
     * Q3 frame-ordering rule).  No-op when shimmer pass is not wanted. */
    R_DrawAvfxMeteorImpactShimmerPass();

    /* M2 impact-meteor descent is a world-space bolide over the already
     * rendered sky.  Opaque world depth is present, so the pass can
     * depth-test against walls/brushes, but it must not write depth or
     * it cuts rectangular holes into the later sky/composite path. */
    R_DrawAvfxMeteorImpactsPass();

    /* Package 2 Phase 7 — matching world half of the accepted SURF_SKY split.
     * The earlier sky half crosses sky brushes; this half preserves real wall
     * and level occlusion.  Both consume one immutable owner snapshot. */
    R_DrawAvfxBlackHoleSurfaceLiftWorldPass();

    /* 2026-05-31 — AVFX dedicated stars geometry pass.  Runs after
     * the sky pass (sky stencil mark is now committed) and before
     * any later transparent / postprocess passes so additive star
     * contribution is bloom-eligible.  No-op when keep-alive
     * `glr.avfx_stars_pass_alive` is false. */
    R_DrawAvfxStarsPass();
    /* P1j-CM1 Phase 3 2026-06-04 — AVFX comets pass.  Drawn AFTER the
     * stars pass so comet coma + tails overdraw the star field where
     * they overlap (comets are brighter sky bodies than catalog stars
     * per the TZ).  Same depth class — celestial dome (depth test
     * disabled inside the pass; relies on draw order). */
    R_DrawAvfxCometsPass();
    /* P1k-M1 2026-06-02 — AVFX dedicated meteors / comets geometry
     * pass.  Trains first (faded streaks behind any live meteor),
     * then live meteors.  Same stencil bit + stencil test as stars
     * (AVFX_STENCIL_BIT_SKY, Codex M1 binding rule #3).  No-op when
     * `glr.avfx_meteors_pass_alive` is false. */
    R_DrawAvfxMeteorTrainsPass();
    R_DrawAvfxMeteorParticlesPass();
    /* M1 head: prefer the new sphere pass (Codex 2026-06-03 followup).
     * The legacy R_DrawAvfxMeteorsPass quad/streak head + bloom path
     * is retained only as a fallback for backward compat — it skips
     * the head + bloom draws when the new program is bound. */
    R_DrawAvfxMeteorSkyHeadsPass();
    R_DrawAvfxMeteorsPass();
    r_world_diag_sky_overlays_us_last = (unsigned)(Sys_Microseconds() - _stage_t0);
}
