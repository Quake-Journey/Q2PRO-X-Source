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

/*
 * gl_surf.c -- surface post-processing code
 *
 */
#include "gl.h"
#include "common/mdfour.h"
#include "refresh/q2prox_sp_geo_deform.h"
#include "refresh/q2prox_bsp_tess.h"
#include "../client/avfx.h"  /* Q2PRO-X 1.4 — CL_AVFX_GetCelestialWorldUniform for dlight dark-boost */
#include "avfx_black_hole.h" /* TZ 2026-07-15 — re-arm the deep-background staging on world change */

lightmap_builder_t lm;
static byte lm_buffer[0x4000000];

/*
=============================================================================

LIGHTMAP COLOR ADJUSTING

=============================================================================
*/

static inline void
adjust_color_f(vec_t *out, const vec_t *in, float add, float modulate, float scale)
{
    float r, g, b, y, max;

    // add & modulate
    r = (in[0] + add) * modulate;
    g = (in[1] + add) * modulate;
    b = (in[2] + add) * modulate;

    // catch negative lights
    if (r < 0) r = 0;
    if (g < 0) g = 0;
    if (b < 0) b = 0;

    // determine the brightest of the three color components
    max = g;
    if (r > max)
        max = r;
    if (b > max)
        max = b;

    // rescale all the color components if the intensity of the greatest
    // channel exceeds 1.0
    if (max > 255) {
        y = 255.0f / max;
        r *= y;
        g *= y;
        b *= y;
    }

    // transform to grayscale by replacing color components with
    // overall pixel luminance computed from weighted color sum
    if (scale != 1) {
        y = LUMINANCE(r, g, b);
        r = y + (r - y) * scale;
        g = y + (g - y) * scale;
        b = y + (b - y) * scale;
    }

    out[0] = r;
    out[1] = g;
    out[2] = b;
}

void GL_AdjustColor(vec3_t color)
{
    adjust_color_f(color, color, lm.add, gl_static.entity_modulate, lm.scale);
    VectorScale(color, (1.0f / 255), color);
}

/*
=============================================================================

DYNAMIC BLOCKLIGHTS

=============================================================================
*/

#define MAX_LIGHTMAP_EXTENTS    513
#define MAX_BLOCKLIGHTS         (MAX_LIGHTMAP_EXTENTS * MAX_LIGHTMAP_EXTENTS)

#define LM_PIXELS(map, s, t)    ((map)->buffer + ((t) << lm.block_shift) + ((s) << 2))

static float blocklights[MAX_BLOCKLIGHTS * 3];

static void put_blocklights(const mface_t *surf)
{
    float add, modulate, scale = lm.scale;
    int i, j, smax, tmax, stride = 1 << lm.block_shift;
    const float *bl;
    byte *out;

    if (gl_static.use_shaders) {
        add = 0;
        modulate = 1;
    } else {
        add = lm.add;
        modulate = lm.modulate;
    }

    smax = surf->lm_width;
    tmax = surf->lm_height;

    out = LM_PIXELS(surf->light_m, surf->light_s, surf->light_t);

    for (i = 0, bl = blocklights; i < tmax; i++, out += stride) {
        byte *dst;
        for (j = 0, dst = out; j < smax; j++, bl += 3, dst += 4) {
            vec3_t tmp;
            adjust_color_f(tmp, bl, add, modulate, scale);
            dst[0] = (byte)tmp[0];
            dst[1] = (byte)tmp[1];
            dst[2] = (byte)tmp[2];
            dst[3] = 255;
        }
    }
}

static void add_dynamic_lights(const mface_t *surf)
{
    const dlight_t  *light;
    vec3_t          point;
    vec2_t          local;
    vec_t           s_scale, t_scale, sd, td;
    vec_t           dist, rad, minlight, scale, frac;
    float           *bl;
    int             i, smax, tmax, s, t;

    smax = surf->lm_width;
    tmax = surf->lm_height;
    s_scale = surf->lm_scale[0];
    t_scale = surf->lm_scale[1];

    /* Q2PRO-X 1.4 — gl_dynamic_dark_boost: precompute the per-frame
     * celestial world multiplier luma once for this surface (the world
     * uniform is constant for the whole frame).  Skip the entire boost
     * pipeline when the cvar is zero so legacy behavior is byte-exact. */
    const float boost_cvar = gl_dynamic_dark_boost ? gl_dynamic_dark_boost->value : 0.0f;
    const bool  boost_on   = boost_cvar > 0.0001f;
    float celestial_world_luma = 1.0f;
    if (boost_on) {
        float cw[4];
        CL_AVFX_GetCelestialWorldUniform(cw);
        /* Rec.601 luma weights, matches the shader's perception. */
        celestial_world_luma = 0.2126f * cw[0] + 0.7152f * cw[1] + 0.0722f * cw[2];
        if (celestial_world_luma < 0.0f) celestial_world_luma = 0.0f;
        if (celestial_world_luma > 1.0f) celestial_world_luma = 1.0f;
    }

    /* Q2PRO-X 1.4 — global radius / softness / alpha controls.
     * Defaults 1.0 ⇒ legacy math.  Precompute once per surface; the
     * inner loop checks `softness_on` to skip the pow() call when not
     * needed. */
    const float rad_scale = gl_dynamic_radius ? gl_dynamic_radius->value : 1.0f;
    const float softness  = gl_dynamic_softness ? gl_dynamic_softness->value : 1.0f;
    const float alpha     = gl_dynamic_alpha ? gl_dynamic_alpha->value : 1.0f;
    const bool  softness_on = fabsf(softness - 1.0f) > 0.001f;
    const float softness_inv = (softness > 0.0001f) ? (1.0f / softness) : 1.0f;
    if (alpha <= 0.0001f)
        return;  /* fully transparent: skip the whole dlight pass for this surf */

    for (i = 0; i < glr.fd.num_dlights; i++) {
        if (!(surf->dlightbits & BIT_ULL(i)))
            continue;

        light = &glr.fd.dlights[i];
        dist = PlaneDiffFast(light->transformed, surf->plane);
        /* Apply the global radius scale to the dlight's effective
         * intensity.  Surface marking has already committed which
         * surfaces this dlight touches based on the original intensity,
         * so radii > 1 stretch the falloff within those surfaces; radii
         * < 1 shrink the projected glow. */
        rad = (light->intensity * rad_scale) - fabsf(dist);
        if (rad < DLIGHT_CUTOFF)
            continue;

        if (gl_dlight_falloff->integer) {
            minlight = rad - DLIGHT_CUTOFF * 0.8f;
            scale = rad / minlight; // fall off from rad to 0
        } else {
            minlight = rad - DLIGHT_CUTOFF;
            scale = 1;              // fall off from rad to minlight
        }

        VectorMA(light->transformed, -dist, surf->plane->normal, point);

        local[0] = DotProduct(point, surf->lm_axis[0]) + surf->lm_offset[0];
        local[1] = DotProduct(point, surf->lm_axis[1]) + surf->lm_offset[1];

        bl = blocklights;
        for (t = 0; t < tmax; t++) {
            td = fabsf(local[1] - t) * t_scale;
            for (s = 0; s < smax; s++) {
                sd = fabsf(local[0] - s) * s_scale;
                if (sd > td)
                    dist = sd + td * 0.5f;
                else
                    dist = td + sd * 0.5f;
                if (dist < minlight) {
                    frac = rad - dist * scale;
                    /* Softness: reshape the linear `frac/rad` ramp via
                     * pow(t, 1/softness).  softness=1 ⇒ skipped. */
                    if (softness_on && rad > 0.0001f) {
                        float t01 = frac / rad;
                        if (t01 < 0.0f) t01 = 0.0f;
                        if (t01 > 1.0f) t01 = 1.0f;
                        t01 = powf(t01, softness_inv);
                        frac = rad * t01;
                    }
                    frac *= alpha;
                    if (boost_on) {
                        /* Q2PRO-X 1.4 — local darkness boost.
                         * `bl` holds the static lightmap + already-applied
                         * styles + already-applied earlier dlights (in
                         * units of 0..255 per channel).  Estimate the
                         * receiver's perceived darkness BEFORE this
                         * dlight's contribution, fold in the celestial
                         * world multiplier (so AVFX night also makes the
                         * boost rise), then scale `frac` so projectile /
                         * explosion light reads stronger on locally
                         * dark surfaces.  Stacking is self-limiting:
                         * later dlights see a brighter `bl` and get
                         * less extra boost. */
                        float base_luma = 0.2126f * bl[0] + 0.7152f * bl[1] + 0.0722f * bl[2];
                        float base_luma_norm = base_luma * (1.0f / 255.0f);
                        if (base_luma_norm < 0.0f) base_luma_norm = 0.0f;
                        if (base_luma_norm > 1.0f) base_luma_norm = 1.0f;
                        float perceived = base_luma_norm * celestial_world_luma;
                        if (perceived > 1.0f) perceived = 1.0f;
                        float dark_t = 1.0f - perceived;
                        float boost = 1.0f + dark_t * boost_cvar;
                        if (boost < 1.0f) boost = 1.0f;
                        if (boost > 20.0f) boost = 20.0f;
                        VectorMA(bl, frac * boost, light->color, bl);
                    } else {
                        VectorMA(bl, frac, light->color, bl);
                    }
                }
                bl += 3;
            }
        }
    }
}

static void add_light_styles(mface_t *surf)
{
    const lightstyle_t *style;
    const byte *src;
    float *bl;
    int i, j, size = surf->lm_width * surf->lm_height;

    if (!surf->numstyles) {
        // should this ever happen?
        memset(blocklights, 0, sizeof(blocklights[0]) * size * 3);
        return;
    }

    // init primary lightmap
    style = LIGHT_STYLE(surf->styles[0]);

    src = surf->lightmap;
    bl = blocklights;
    if (style->white == 1) {
        for (j = 0; j < size; j++, bl += 3, src += 3)
            VectorCopy(src, bl);
    } else {
        for (j = 0; j < size; j++, bl += 3, src += 3)
            VectorScale(src, style->white, bl);
    }

    surf->stylecache[0] = style->white;

    // add remaining lightmaps
    for (i = 1; i < surf->numstyles; i++) {
        style = LIGHT_STYLE(surf->styles[i]);

        bl = blocklights;
        for (j = 0; j < size; j++, bl += 3, src += 3)
            VectorMA(bl, style->white, src, bl);

        surf->stylecache[i] = style->white;
    }
}

static void update_dynamic_lightmap(mface_t *surf)
{
    int s0, t0, s1, t1;

    // add all the lightmaps
    add_light_styles(surf);

    // add all the dynamic lights
    if (surf->dlightframe == glr.dlightframe)
        add_dynamic_lights(surf);
    else
        surf->dlightframe = 0;

    // put into texture format
    put_blocklights(surf);

    // add to dirty region
    s0 = surf->light_s;
    t0 = surf->light_t;

    s1 = s0 + surf->lm_width;
    t1 = t0 + surf->lm_height;

    lightmap_t *m = surf->light_m;

    m->mins[0] = min(m->mins[0], s0);
    m->mins[1] = min(m->mins[1], t0);

    m->maxs[0] = max(m->maxs[0], s1);
    m->maxs[1] = max(m->maxs[1], t1);
}

// updates lightmaps in RAM
void GL_PushLights(mface_t *surf)
{
    const lightstyle_t *style;
    int i;

    if (!surf->light_m)
        return;

    // dynamic this frame or dynamic previously
    if (surf->dlightframe) {
        update_dynamic_lightmap(surf);
        return;
    }

    // check for light style updates
    for (i = 0; i < surf->numstyles; i++) {
        style = LIGHT_STYLE(surf->styles[i]);
        if (style->white != surf->stylecache[i]) {
            update_dynamic_lightmap(surf);
            return;
        }
    }
}

static void clear_dirty_region(lightmap_t *m)
{
    m->mins[0] = lm.block_size;
    m->mins[1] = lm.block_size;
    m->maxs[0] = 0;
    m->maxs[1] = 0;
}

// uploads dirty lightmap regions to GL
void GL_UploadLightmaps(void)
{
    lightmap_t *m;
    bool set = false;
    int i;

    for (i = 0, m = lm.lightmaps; i < lm.nummaps; i++, m++) {
        int x, y, w, h;

        if (m->mins[0] >= m->maxs[0] || m->mins[1] >= m->maxs[1])
            continue;

        x = m->mins[0];
        y = m->mins[1];
        w = m->maxs[0] - x;
        h = m->maxs[1] - y;

        if (!(gl_config.caps & QGL_CAP_UNPACK_SUBIMAGE)) {
            x = 0;
            w = lm.block_size;
        } else if (!set) {
            qglPixelStorei(GL_UNPACK_ROW_LENGTH, lm.block_size);
            set = true;
        }

        // upload lightmap subimage
        GL_ForceTexture(TMU_LIGHTMAP, lm.texnums[i]);
        qglTexSubImage2D(GL_TEXTURE_2D, 0, x, y, w, h,
                         GL_RGBA, GL_UNSIGNED_BYTE, LM_PIXELS(m, x, y));
        clear_dirty_region(m);
        c.texUploads++;
        c.lightTexels += w * h;
    }

    if (set)
        qglPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
}

/*
=============================================================================

LIGHTMAPS BUILDING

=============================================================================
*/

#define LM_AllocBlock(w, h, s, t) \
    GL_AllocBlock(lm.block_size, lm.block_size, lm.inuse, w, h, s, t)

static void LM_InitBlock(void)
{
    memset(lm.inuse, 0, sizeof(lm.inuse));
    memset(lm.lightmaps[lm.nummaps].buffer, 0, lm.block_bytes);
}

static void LM_UploadBlock(void)
{
    if (!lm.dirty)
        return;

    Q_assert(lm.nummaps < lm.maxmaps);

    lightmap_t *m = &lm.lightmaps[lm.nummaps];
    clear_dirty_region(m);

    GL_ForceTexture(TMU_LIGHTMAP, lm.texnums[lm.nummaps]);
    qglTexImage2D(GL_TEXTURE_2D, 0, lm.comp,
                  lm.block_size, lm.block_size, 0,
                  GL_RGBA, GL_UNSIGNED_BYTE, m->buffer);
    qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);

    lm.nummaps++;
    lm.dirty = false;
}

static void build_style_map(int dynamic)
{
    int i;

    if (!dynamic) {
        // make all styles fullbright
        memset(gl_static.lightstylemap, 0, sizeof(gl_static.lightstylemap));
        return;
    }

    for (i = 0; i < MAX_LIGHTSTYLES; i++)
        gl_static.lightstylemap[i] = i;

    if (dynamic != 1) {
        // make dynamic styles fullbright
        for (i = 1; i < 32; i++)
            gl_static.lightstylemap[i] = 0;
    }
}

static bool no_lightmaps(void)
{
    return gl_fullbright->integer || gl_vertexlight->integer;
}

static void LM_BeginBuilding(void)
{
    GL_InvalidateWorldLights();
    const bsp_t *bsp = gl_static.world.cache;
    int size_shift, bits;

    // start up with fullbright styles
    build_style_map(0);

    // lightmap textures are not deleted from memory when changing maps,
    // they are merely reused
    lm.nummaps = lm.maxmaps = 0;
    lm.dirty = false;

    if (no_lightmaps())
        return;

    // use larger lightmaps for DECOUPLED_LM maps
    if (gl_lightmap_bits->integer)
        bits = Cvar_ClampInteger(gl_lightmap_bits, 7, 10);
    else
        bits = 8 + bsp->lm_decoupled * 2;

    // clamp to maximum texture size
    bits = min(bits, gl_config.max_texture_size_log2);

    lm.block_size = 1 << bits;
    lm.block_shift = bits + 2;

    size_shift = bits * 2 + 2;
    lm.block_bytes = 1 << size_shift;
    lm.maxmaps = min(sizeof(lm_buffer) >> size_shift, LM_MAX_LIGHTMAPS);

    for (int i = 0; i < lm.maxmaps; i++)
        lm.lightmaps[i].buffer = lm_buffer + (i << size_shift);

    Com_DPrintf("%s: %d lightmaps max, %d block size\n", __func__, lm.maxmaps, lm.block_size);

    LM_InitBlock();
}

static void LM_EndBuilding(void)
{
    // vertex lighting implies fullbright styles
    if (no_lightmaps())
        return;

    // upload the last lightmap
    LM_UploadBlock();

    // now build the real lightstyle map
    build_style_map(R_EffectiveDynamic());

    Com_DPrintf("%s: %d lightmaps built\n", __func__, lm.nummaps);
}

static void build_primary_lightmap(mface_t *surf)
{
    // add all the lightmaps
    add_light_styles(surf);

    surf->dlightframe = 0;

    // put into texture format
    put_blocklights(surf);
}

static void LM_BuildSurface(mface_t *surf)
{
    int smax, tmax, s, t;

    if (lm.nummaps >= lm.maxmaps)
        return;     // can't have any more

    smax = surf->lm_width;
    tmax = surf->lm_height;

    if (!LM_AllocBlock(smax, tmax, &s, &t)) {
        LM_UploadBlock();
        if (lm.nummaps >= lm.maxmaps) {
            Com_EPrintf("%s: too many lightmaps\n", __func__);
            return;
        }
        LM_InitBlock();
        if (!LM_AllocBlock(smax, tmax, &s, &t)) {
            Com_EPrintf("%s: LM_AllocBlock(%d, %d) failed\n",
                        __func__, smax, tmax);
            return;
        }
    }

    lm.dirty = true;

    // store the surface lightmap parameters
    surf->light_s = s;
    surf->light_t = t;
    surf->light_m = &lm.lightmaps[lm.nummaps];

    // build the primary lightmap
    build_primary_lightmap(surf);
}

static void LM_RebuildSurfaces(void)
{
    GL_InvalidateWorldLights();
    const bsp_t *bsp = gl_static.world.cache;
    mface_t *surf;
    lightmap_t *m;
    int i;

    build_style_map(R_EffectiveDynamic());

    if (!lm.nummaps)
        return;

    for (i = 0, surf = bsp->faces; i < bsp->numfaces; i++, surf++)
        if (surf->light_m)
            build_primary_lightmap(surf);

    // upload all lightmaps
    for (i = 0, m = lm.lightmaps; i < lm.nummaps; i++, m++) {
        GL_ForceTexture(TMU_LIGHTMAP, lm.texnums[i]);
        qglTexImage2D(GL_TEXTURE_2D, 0, lm.comp,
                      lm.block_size, lm.block_size, 0,
                      GL_RGBA, GL_UNSIGNED_BYTE, m->buffer);
        clear_dirty_region(m);
        c.texUploads++;
    }
}

/*
=============================================================================

POLYGONS BUILDING

=============================================================================
*/

#define DotProductDouble(x,y) \
    ((double)(x)[0]*(y)[0]+\
     (double)(x)[1]*(y)[1]+\
     (double)(x)[2]*(y)[2])

/* ------------------------------------------------------------------ */
/* Q2PRO-X Phase 2b2-B — enhanced water surface classifier              */
/* ------------------------------------------------------------------ */

/* Q2 names liquid brushes with conventional substrings — `*water`,
 * `e1u1/water1_2`, `*lava`, `e1u3/lava1`, `*slime`.  Anything with
 * SURF_WARP that is not lava / slime / acid / toxic / nukage is
 * treated as water for the AVFX shader path (matches TZ §7 — "do
 * not apply this to lava/slime", water is the default for
 * everything else liquid).
 *
 * Phase 2 review-tail R10 — the classifier is now case-insensitive
 * and rejects a wider non-water family (lava/slime/acid/toxic/
 * nukage) so custom packs that ship `LAVA*`, `Slime*` or
 * `acid_pool*` warp textures don't get treated as water.  Counters
 * are exposed via the renderer and consumed by cl_avfx_info under
 * cl_avfx_world_debug 1.
 *
 * Phase 2b2-B note: the tint maths moved into the warp fragment
 * shader (mix() with u_avfx_water_tint).  This module only
 * classifies the surface so statebits_for_surface() can flag it
 * with GLS_AVFX_WATER. */
unsigned int avfx_classifier_water_accept;   /* R10 diag */
unsigned int avfx_classifier_water_reject;   /* R10 diag */

static bool avfx_name_contains_ci(const char *haystack, const char *needle)
{
    if (!haystack || !needle) return false;
    size_t nl = strlen(needle);
    if (!nl) return false;
    for (const char *p = haystack; *p; p++) {
        size_t i = 0;
        while (i < nl && p[i]
            && tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i]))
            i++;
        if (i == nl) return true;
    }
    return false;
}

static const char *avfx_name_basename_(const char *name)
{
    const char *base = name;
    if (!name) return "";
    for (const char *p = name; *p; p++)
        if (*p == '/' || *p == '\\')
            base = p + 1;
    return base;
}

static bool avfx_name_basename_eq_ci(const char *name, const char *needle)
{
    const char *base = avfx_name_basename_(name);
    return base && needle && !Q_stricmp(base, needle);
}

bool R_Q2ProX_IsWaterSurface(const mface_t *surf)
{
    if (!surf || !surf->texinfo) return false;
    if (!(surf->drawflags & SURF_WARP)) return false;

    const char *name = surf->texinfo->name;
    if (!name || !*name) return false;

    /* Reject the wider non-water warp family.  Case-insensitive
     * substring match catches uppercase / mixed-case variants in
     * custom map packs.  Bugs/80: some maps (cor_ffa_d) use transparent
     * WARP sky/portal materials; they looked liquid-like enough to trip the
     * old "anything non-lava is water" rule and entered the realistic-water
     * shader even though they are not water. */
    static const char *non_water[] = {
        "lava", "slime", "acid", "toxic", "nukage",
        "sky", "portal", "teleport", NULL
    };
    for (int i = 0; non_water[i]; i++) {
        if (avfx_name_contains_ci(name, non_water[i])) {
            avfx_classifier_water_reject++;
            return false;
        }
    }
    static const char *non_water_base[] = {
        "por", NULL
    };
    for (int i = 0; non_water_base[i]; i++) {
        if (avfx_name_basename_eq_ci(name, non_water_base[i])) {
            avfx_classifier_water_reject++;
            return false;
        }
    }
    avfx_classifier_water_accept++;
    return true;
}

/* P3 2026-06-08 — SP liquid swap companion classifier.  A warp surface whose
 * texture name contains "lava" is a real-lava surface.  Used only to route a
 * real-lava surface through the enhanced-water shader when an eligible
 * lava->water swap is active (see statebits_for_surface).  Case-insensitive to
 * match custom packs (LAVA* / Lava*). */
bool R_Q2ProX_IsLavaSurface(const mface_t *surf)
{
    if (!surf || !surf->texinfo) return false;
    if (!(surf->drawflags & SURF_WARP)) return false;
    const char *name = surf->texinfo->name;
    if (!name || !*name) return false;
    return avfx_name_contains_ci(name, "lava");
}

/* P3-tex 2026-06-08 — SP liquid swap REAL-TEXTURE source (PO Bugs/67: the
 * procedural shader lava read as abstract checkerboard; PO wants the actual
 * lava material on the water).  Returns a real lava (or water) image to draw
 * the swapped surface with.  Sourced first from the MAP's own lava/water warp
 * surface (matches the map's art), else a force-loaded canonical Q2 texture.
 * Cached per-map; cache invalidated when the world BSP changes. */
static bool liqswap_name_is_water_(const char *nm)
{
    return nm && *nm
        && !avfx_name_contains_ci(nm, "lava")
        && !avfx_name_contains_ci(nm, "slime")
        && !avfx_name_contains_ci(nm, "acid")
        && !avfx_name_contains_ci(nm, "nukage")
        && !avfx_name_contains_ci(nm, "toxic");
}

/* Per-map cache for the resolved lava/water swap images.  File-scope so it can
 * be HARD-RESET on every world load (R_Q2ProX_LiquidSwapResetCache, called from
 * GL_LoadWorld).  A bsp-pointer compare was NOT enough (PO Bugs/67): a reload
 * that reuses the just-freed bsp allocation — e.g. after a deathmatch latch
 * change + map reload — left the compare equal and returned a DANGLING image
 * pointer into freed image memory, producing garbage textures. */
static image_t *s_liqswap_lava_img, *s_liqswap_water_img;
static int      s_liqswap_last_sig = -1;

static void R_Q2ProX_LiquidSwapResetCache(void)
{
    s_liqswap_lava_img = s_liqswap_water_img = NULL;
    /* Force a statebit recheck on the first frame after load, once the latched
     * deathmatch has actually applied (PO Bugs/67 dm1->dm0 reload race). */
    s_liqswap_last_sig = -1;
}

static bool liqswap_image_current_(const image_t *im)
{
    return im && im != R_NOTEXTURE
        && im->name[0]
        && im->texnum
        && im->registration_sequence == r_registration_sequence;
}

/* Per-frame (GL_DrawWorld): when the SP liquid-swap eligibility changes — the
 * latched deathmatch finally applying after a reload, or a live cvar toggle —
 * recompute world surface statebits so (e.g.) lava->water lava surfaces gain or
 * lose GLS_AVFX_WATER with the CORRECT frame-time deathmatch.  Statebits only;
 * the per-map image cache is untouched (the swap image does not depend on the
 * gate, and resetting it would force a lazy first-draw reload).  No MP leak:
 * the recompute reads the real eligibility, so deathmatch keeps the swap off. */
void R_Q2ProX_LiquidSwapFrameCheck(void)
{
    int sig = (CL_Q2ProX_WaterShouldRenderAsLava() ? 1 : 0)
            | (CL_Q2ProX_LavaShouldRenderAsWater() ? 2 : 0);
    if (sig == s_liqswap_last_sig)
        return;
    s_liqswap_last_sig = sig;
    R_RecomputeWorldSurfaceStatebits();
}


static image_t *liqswap_get_image_(bool want_lava)
{
    const bsp_t *bsp = gl_static.world.cache;
    image_t **slot = want_lava ? &s_liqswap_lava_img : &s_liqswap_water_img;
    if (liqswap_image_current_(*slot))
        return *slot;
    *slot = NULL;

    /* 1. Prefer the map's OWN lava/water warp texture. */
    if (bsp && bsp->faces) {
        for (int i = 0; i < bsp->numfaces; i++) {
            const mface_t *f = &bsp->faces[i];
            if (!f->texinfo || !f->texinfo->image) continue;
            if (!liqswap_image_current_(f->texinfo->image)) continue;
            /* texinfo->c.flags (not surf->drawflags) — the latter isn't
             * populated until after texinfo registration, and this getter can
             * run eagerly at map load before that. */
            if (!(f->texinfo->c.flags & SURF_WARP)) continue;
            const char *nm = f->texinfo->name;
            bool fl = nm && avfx_name_contains_ci(nm, "lava");
            bool fw = liqswap_name_is_water_(nm);
            if (want_lava ? fl : fw) {
                *slot = f->texinfo->image;
                Com_DPrintf("[liqswap] %s image from map texture '%s'\n",
                            want_lava ? "lava" : "water", nm ? nm : "?");
                return *slot;
            }
        }
    }

    /* 2. Fallback: force-load a canonical texture.  The last entries are
     * extracted files known to exist in this baseq2 (corrupted/, q3t2/), so
     * the lava source is robust even on a water-only map with no lava. */
    static const char *lava_try[] = {
        "textures/e1u1/lava1.wal", "textures/e1u3/lava1.wal",
        "textures/corrupted/lava2.wal", "textures/q3t2/brlava.wal", NULL
    };
    static const char *water_try[] = {
        "textures/e1u1/water1_2.wal", "textures/e1u1/water4.wal",
        "textures/stark/water01.wal", "textures/corrupted/water2.wal", NULL
    };
    const char **names = want_lava ? lava_try : water_try;
    for (int i = 0; names[i]; i++) {
        image_t *im = IMG_Find(names[i], IT_WALL, IF_TURBULENT);
        if (im && im != R_NOTEXTURE) {
            *slot = im;
            Com_DPrintf("[liqswap] %s image force-loaded '%s'\n",
                        want_lava ? "lava" : "water", names[i]);
            return *slot;
        }
    }
    Com_WPrintf("[liqswap] no %s image found (swap surface will look wrong)\n",
                want_lava ? "lava" : "water");
    return NULL;
}

static void R_Q2ProX_LiquidSwapPreloadArmedImages(void)
{
    static cvar_t *pl_w2l, *pl_l2w, *pl_vis;

    if (!pl_w2l) pl_w2l = Cvar_FindVar("cl_sp_mutate_water_to_lava");
    if (!pl_l2w) pl_l2w = Cvar_FindVar("cl_sp_mutate_lava_to_water");
    if (!pl_vis) pl_vis = Cvar_FindVar("cl_sp_mutate_liquid_swap_visuals");

    bool pl_vis_on = !pl_vis || pl_vis->integer;
    if (pl_vis_on && pl_w2l && pl_w2l->integer)
        (void)liqswap_get_image_(true);
    if (pl_vis_on && pl_l2w && pl_l2w->integer)
        (void)liqswap_get_image_(false);
}

/* Returns the real swap image for a warp face under an active SP liquid swap,
 * or NULL.  *out_to_lava = true when a former-water face should draw as lava
 * (so the caller renders it like real lava: drop the enhanced-water bit, add
 * intensity).  Called per drawn face from GL_DrawFace. */
image_t *R_Q2ProX_LiquidSwapFaceImage(const mface_t *surf, bool *out_to_lava)
{
    if (out_to_lava) *out_to_lava = false;
    if (!surf || !surf->texinfo) return NULL;
    if (!(surf->drawflags & SURF_WARP)) return NULL;
    const char *nm = surf->texinfo->name;
    if (!nm || !*nm) return NULL;

    if (avfx_name_contains_ci(nm, "lava")) {
        if (CL_Q2ProX_LavaShouldRenderAsWater()) {
            image_t *im = liqswap_get_image_(false);    /* former lava -> water */
            if (im) return im;
        }
        return NULL;
    }
    if (liqswap_name_is_water_(nm) && CL_Q2ProX_WaterShouldRenderAsLava()) {
        image_t *im = liqswap_get_image_(true);         /* former water -> lava */
        if (im) {
            if (out_to_lava) *out_to_lava = true;
            return im;
        }
    }
    return NULL;
}

static uint32_t color_for_surface(const mface_t *surf)
{
    if (surf->drawflags & SURF_TRANS33)
        return gl_static.inverse_intensity_33;

    if (surf->drawflags & SURF_TRANS66)
        return gl_static.inverse_intensity_66;

    if (surf->drawflags & SURF_WARP)
        return gl_static.inverse_intensity_100;

    return U32_WHITE;
}

static bool enable_intensity_for_surface(const mface_t *surf)
{
    // enable for any surface with a lightmap in BSPX maps
    if (surf->lightmap && gl_static.world.cache->has_bspx)
        return true;

    // enable for non-transparent, non-warped surfaces
    if (!(surf->drawflags & SURF_COLOR_MASK))
        return true;

    // enable for non-transparent lava (hack)
    if (!(surf->drawflags & SURF_TRANS_MASK) && strstr(surf->texinfo->name, "lava"))
        return true;

    return false;
}

/* Codex Option E (2026-05-28) — true off-state purity for `cl_avfx 0`.
 * Previously `GLS_AVFX_SKY` / `GLS_AVFX_WATER` were set unconditionally
 * on sky / water BSP surfaces so cvar toggles worked live without
 * `vid_restart`.  Side effect: the shader cache key for sky / water
 * included the AVFX bit even when AVFX was off, and the first draw of
 * each surface lazy-compiled the AVFX permutation, producing the 1-2 s
 * stalls PO reported (q2dm1 basement→arena, falling into water).
 *
 * Codex's chosen solution: gate the bits on `cl_avfx` master.  Off-state
 * sky / water now draw with stock keys (no AVFX permutation compile).
 * Live toggle is preserved via the cvar `changed` hook which marks
 * renderer warmup dirty and triggers a surface-statebit recompute at
 * the next safe frame — see `R_AvfxRenderWarmup_*` family. */
static bool R_AvfxSkyShaderPathNeeded(void)
{
    return CL_AVFX_MasterEnabled();
}

static bool R_AvfxWaterShaderPathNeeded(void)
{
    /* One authority for both the BSP permutation and all water UBO feeders.
     * A configured child style must never keep GLS_AVFX_WATER alive while the
     * enhanced-water master is off. */
    return CL_AVFX_WaterEnabled();
}

/* TZ 2026-06-19 — optional realistic-water variant.  Only set the dedicated
 * GLS_AVFX_WATER_REALISTIC bit where the full opt-in gate (master + world +
 * water + cl_avfx_water_realistic) is on, so the accepted baseline water variant
 * stays byte-identical when realistic is off and no redundant variant is built. */
static bool R_AvfxWaterRealisticPathNeeded(void)
{
    extern bool CL_AVFX_WaterRealisticWanted(void);
    return CL_AVFX_WaterRealisticWanted();
}

/* TZ 2026-06-19 water perf acceptance: depth coloration / shore foam only work
 * on transparent water in 1.4.  Opaque BSP water (q2dm1 class) must not keep the
 * scene depth-MRT/copy path alive because the shader will not use shore foam
 * there and PO observed runtime lag after the realistic-water work. */
bool R_AvfxWorldHasTransparentRealisticWater(void)
{
    const bsp_t *bsp = gl_static.world.cache;
    if (!bsp || !bsp->faces)
        return false;
    for (int i = 0; i < bsp->numfaces; i++) {
        const mface_t *surf = &bsp->faces[i];
        if (!surf->texinfo)
            continue;
        if (!(surf->drawflags & SURF_TRANS_MASK))
            continue;
        if ((surf->statebits & (GLS_AVFX_WATER | GLS_AVFX_WATER_REALISTIC))
            == (GLS_AVFX_WATER | GLS_AVFX_WATER_REALISTIC))
            return true;
    }
    return false;
}
static glStateBits_t statebits_for_surface(const mface_t *surf);

/* Codex Option E P5 (2026-05-28) — recompute every cached BSP face's
 * `statebits` so that a `cl_avfx` (or related feature) cvar flip takes
 * effect immediately at the next render without `vid_restart`.  Cheap:
 * walks `gl_static.world.cache->faces[]` once and writes the per-face
 * statebits field.  Called from the cvar `changed` hook via
 * `R_MarkAvfxRenderWarmupDirty()`. */
void R_RecomputeWorldSurfaceStatebits(void)
{
    const bsp_t *bsp = gl_static.world.cache;
    if (!bsp || !bsp->faces)
        return;
    for (int i = 0; i < bsp->numfaces; i++) {
        mface_t *surf = &bsp->faces[i];
        if (!surf->texinfo)
            continue;
        glStateBits_t fresh = statebits_for_surface(surf);
        /* Preserve any post-load mutations done in subdivide / lit-tinted
         * paths (e.g. `GLS_SHADE_SMOOTH`, `GLS_TEXTURE_REPLACE` clears
         * applied elsewhere in surf.c).  Only swap the AVFX bits that
         * the cvar toggle controls.  Everything else stays as-is. */
        glStateBits_t avfx_mask = GLS_AVFX_SKY | GLS_AVFX_WATER | GLS_AVFX_WATER_REALISTIC
                                | GLS_AVFX_SURFACE_MATERIALS;
        surf->statebits = (surf->statebits & ~avfx_mask) | (fresh & avfx_mask);
    }
}

static glStateBits_t statebits_for_surface(const mface_t *surf)
{
    glStateBits_t statebits = GLS_DEFAULT;

    if (surf->drawflags & SURF_SKY) {
        glStateBits_t sky_bits;
        if (surf->texinfo->image->flags & IF_CLASSIC_SKY)
            sky_bits = GLS_TEXTURE_REPLACE | GLS_CLASSIC_SKY;
        else
            sky_bits = GLS_TEXTURE_REPLACE | GLS_DEFAULT_SKY;
        if (R_AvfxSkyShaderPathNeeded())
            sky_bits |= GLS_AVFX_SKY;
        return sky_bits;
    }

    if (gl_static.use_shaders) {
        // no inverse intensity
        if (!(surf->drawflags & SURF_TRANS_MASK))
            statebits |= GLS_TEXTURE_REPLACE;
        if (enable_intensity_for_surface(surf))
            statebits |= GLS_INTENSITY_ENABLE;
    } else {
        if (!(surf->drawflags & SURF_COLOR_MASK))
            statebits |= GLS_TEXTURE_REPLACE;
    }

    if (surf->drawflags & SURF_WARP) {
        statebits |= GLS_WARP_ENABLE;
        /* P3 — SP liquid swap routing.  Real-water warp surfaces use the
         * enhanced-water shader only while they remain water.  When water is
         * swapped to lava, GL_DrawFace binds the real lava image and drops the
         * water shader per-face.  Real-lava surfaces use GLS_AVFX_WATER only
         * for lava->water.  This keeps simultaneous swaps independent by the
         * original BSP class instead of chaining through the effective result. */
        if (R_AvfxWaterShaderPathNeeded()) {
            bool real_water = R_Q2ProX_IsWaterSurface(surf);
            bool real_lava = R_Q2ProX_IsLavaSurface(surf);
            if ((real_water && !CL_Q2ProX_WaterShouldRenderAsLava())
             || (real_lava && CL_Q2ProX_LavaShouldRenderAsWater())) {
                statebits |= GLS_AVFX_WATER;
                /* TZ 2026-06-19 — layer the optional realistic variant on top,
                 * only where the water bit is set and realistic is opted in. */
                if (R_AvfxWaterRealisticPathNeeded())
                    statebits |= GLS_AVFX_WATER_REALISTIC;
            }
        }
    }

    if (surf->drawflags & SURF_TRANS_MASK)
        statebits |= GLS_BLEND_BLEND | GLS_DEPTHMASK_FALSE;
    else if (surf->drawflags & SURF_ALPHATEST)
        statebits |= GLS_ALPHATEST_ENABLE;

    if (surf->drawflags & SURF_FLOWING) {
        statebits |= GLS_SCROLL_ENABLE;
        if (surf->drawflags & SURF_WARP)
            statebits |= GLS_SCROLL_SLOW;
    }

    if (surf->drawflags & SURF_N64_SCROLL_X)
        statebits |= GLS_SCROLL_ENABLE | GLS_SCROLL_X;

    if (surf->drawflags & SURF_N64_SCROLL_Y)
        statebits |= GLS_SCROLL_ENABLE | GLS_SCROLL_Y;

    if (surf->drawflags & SURF_N64_SCROLL_FLIP)
        statebits |= GLS_SCROLL_FLIP;

    /* Q2PRO-X 1.5 AVFX Surface Materials — mark eligible opaque static-world
     * walls/floors so the material FS key + sidecar/metadata bind apply. Inert
     * until GLS_AVFX_SURFACE_MATERIALS enters GLS_SHADER_MASK with the evaluator. */
    { extern bool R_AvfxSurfaceMaterials_WantsFace(const mface_t *surf);
      if (R_AvfxSurfaceMaterials_WantsFace(surf))
          statebits |= GLS_AVFX_SURFACE_MATERIALS; }

    return statebits;
}

static bool create_surface_vbo(size_t size);
static void calc_surface_hash(mface_t *surf);
static void upload_surface_vbo(int lastvert);

#define Q2PX_GEO_SUBDIV_TARGET_WU 64.0f
#define Q2PX_GEO_SUBDIV_MAX_STEPS 12
#define Q2PX_GEO_ROUND_CAP_MIN_NZ 0.995f

static const mvertex_t *surface_vertex_for_edge(const bsp_t *bsp,
                                                const msurfedge_t *se)
{
    const medge_t *edge = bsp->edges + se->edge;
    return bsp->vertices + edge->v[se->vert];
}

static int surface_triangle_subdiv_steps(const vec3_t a,
                                         const vec3_t b,
                                         const vec3_t c)
{
    vec3_t d;
    float max_len;

    VectorSubtract(a, b, d);
    max_len = VectorLength(d);
    VectorSubtract(b, c, d);
    max_len = max(max_len, VectorLength(d));
    VectorSubtract(c, a, d);
    max_len = max(max_len, VectorLength(d));

    int steps = (int)ceilf(max_len / Q2PX_GEO_SUBDIV_TARGET_WU);
    if (steps < 1)
        steps = 1;
    if (steps > Q2PX_GEO_SUBDIV_MAX_STEPS)
        steps = Q2PX_GEO_SUBDIV_MAX_STEPS;
    return steps;
}

static int surface_geo_subdiv_numverts(const mface_t *surf)
{
    const bsp_t *bsp = gl_static.world.cache;
    const mvertex_t *v0, *v1, *v2;
    int total = 0;

    if (!bsp || !surf || surf->numsurfedges < 3)
        return surf ? surf->numsurfedges : 0;
    if (surf->drawflags & (SURF_WARP | SURF_SKY | SURF_NODRAW))
        return surf->numsurfedges;

    v0 = surface_vertex_for_edge(bsp, &surf->firstsurfedge[0]);

    for (int i = 1; i < surf->numsurfedges - 1; i++) {
        v1 = surface_vertex_for_edge(bsp, &surf->firstsurfedge[i]);
        v2 = surface_vertex_for_edge(bsp, &surf->firstsurfedge[i + 1]);
        int steps = surface_triangle_subdiv_steps(v0->point, v1->point,
                                                  v2->point);
        total += 3 * steps * steps;
    }

    if (total < surf->numsurfedges || total > TESS_MAX_VERTICES)
        total = surf->numsurfedges;
    return total;
}

static bool surface_geo_subdiv_enabled(void)
{
    return q2px_geo_deform_build_active
        && Q2PX_SpGeoDeform_MaySubdivideWorld();
}

typedef struct {
    mface_t *a;
    mface_t *b;
    mface_t *top_cap_da;
    mface_t *top_cap_db;
    mface_t *bottom_cap_da;
    mface_t *bottom_cap_db;
    uint32_t edge;
    vec3_t p0;
    vec3_t p1;
    int round_mode;
    bool a_clip_safe;
    bool b_clip_safe;
    bool replace_safe;
    bool a_clipped;
    bool b_clipped;
} q2px_geo_round_edge_t;

enum {
    Q2PX_GEO_ROUND_NONE = 0,
    Q2PX_GEO_ROUND_CONVEX,
    Q2PX_GEO_ROUND_CONCAVE
};

typedef struct {
    uint32_t edge;
    int q[2];
    mface_t *face;
    vec3_t p0;
    vec3_t p1;
    float zmin;
    float zmax;
} q2px_geo_round_entry_t;

static q2px_geo_round_edge_t *geo_round_edges;
static int geo_round_edge_count;
static mface_t *geo_round_faces;
static int geo_round_face_count;
static int geo_round_face_capacity;
static int geo_round_total_verts;
static int geo_round_clip_attempts;
static int geo_round_clip_success;
static int geo_round_clip_fail;
static int geo_round_basic_fail;
static int geo_round_lm_fail;

static void geo_round_clear(void)
{
    Z_Free(geo_round_edges);
    Z_Free(geo_round_faces);
    geo_round_edges = NULL;
    geo_round_faces = NULL;
    geo_round_edge_count = 0;
    geo_round_face_count = 0;
    geo_round_face_capacity = 0;
    geo_round_total_verts = 0;
    geo_round_clip_attempts = 0;
    geo_round_clip_success = 0;
    geo_round_clip_fail = 0;
    geo_round_basic_fail = 0;
    geo_round_lm_fail = 0;
    Q2PX_SpGeoRound_NotePrepare(0, 0, 0, 0, 0, 0, 0);
    Q2PX_SpGeoRound_NoteClip(0, 0, 0, 0, 0);
    Q2PX_SpGeoRound_NoteBuild(0, 0);
}

static void geo_round_face_normal(const mface_t *f, vec3_t n);

static bool geo_round_face_is_submodel(const bsp_t *bsp, const mface_t *f)
{
    if (!bsp || !f || !bsp->models || bsp->nummodels <= 1)
        return false;
    if (f < bsp->faces || f >= bsp->faces + bsp->numfaces)
        return false;

    const int face_index = (int)(f - bsp->faces);

    /* BSP face arrays contain worldspawn plus inline brush models
     * (doors, lifts, plats).  P2G-B rebuilds static world surface
     * vertices only, so submodel faces must be excluded or a moving
     * brush would keep a stale load-time rounded corner in the static
     * world pass. */
    for (int m = 1; m < bsp->nummodels; m++) {
        const mmodel_t *mod = &bsp->models[m];
        if (!mod->firstface || mod->numfaces <= 0)
            continue;
        int first = (int)(mod->firstface - bsp->faces);
        int last = first + mod->numfaces - 1;
        if (face_index >= first && face_index <= last)
            return true;
    }

    return false;
}

static bool geo_round_face_candidate(const bsp_t *bsp, const mface_t *f)
{
    if (!f || !f->plane || !f->texinfo || f->numsurfedges < 3)
        return false;
    if (geo_round_face_is_submodel(bsp, f))
        return false;
    if (f->drawflags & (SURF_WARP | SURF_SKY | SURF_NODRAW | SURF_TRANS_MASK))
        return false;
    if (f->texinfo->c.flags & (SURF_WARP | SURF_SKY | SURF_NODRAW | SURF_TRANS_MASK))
        return false;

    /* P2G-B candidate safety: keep the first product path limited to
     * vertical wall/corner pairs.  Floor-wall, ceiling-wall, ledge,
     * stair and water-adjacent horizontal edges are intentionally left
     * untouched because they need a broader topology-aware floor/ceiling
     * pass, not vertical-corner clipping. */
    vec3_t n;
    geo_round_face_normal(f, n);
    if (fabsf(n[2]) > 0.35f)
        return false;

    return true;
}

static bool geo_round_cap_face_candidate(const bsp_t *bsp, const mface_t *f)
{
    if (!f || !f->plane || !f->texinfo || f->numsurfedges < 3)
        return false;
    if (geo_round_face_is_submodel(bsp, f))
        return false;
    if (f->drawflags & (SURF_WARP | SURF_SKY | SURF_NODRAW | SURF_TRANS_MASK))
        return false;
    if (f->texinfo->c.flags & (SURF_WARP | SURF_SKY | SURF_NODRAW | SURF_TRANS_MASK))
        return false;

    vec3_t n;
    geo_round_face_normal(f, n);
    return fabsf(n[2]) >= Q2PX_GEO_ROUND_CAP_MIN_NZ;
}

static void geo_round_face_normal(const mface_t *f, vec3_t n)
{
    VectorCopy(f->plane->normal, n);
    if (f->drawflags & DSURF_PLANEBACK)
        VectorNegate(n, n);
}

static void geo_round_face_center(const bsp_t *bsp, const mface_t *f, vec3_t out)
{
    VectorClear(out);
    for (int i = 0; i < f->numsurfedges; i++) {
        const mvertex_t *v = surface_vertex_for_edge(bsp, &f->firstsurfedge[i]);
        VectorAdd(out, v->point, out);
    }
    VectorScale(out, 1.0f / (float)f->numsurfedges, out);
}

static bool geo_round_edge_valid(const bsp_t *bsp,
                                 const q2px_geo_round_edge_t *re,
                                 float radius, float angle_cos)
{
    if (!bsp || !re || !geo_round_face_candidate(bsp, re->a)
        || !geo_round_face_candidate(bsp, re->b))
        return false;

    vec3_t na, nb;
    geo_round_face_normal(re->a, na);
    geo_round_face_normal(re->b, nb);

    float dot = DotProduct(na, nb);
    if (dot > angle_cos)
        return false;

    vec3_t d;
    VectorSubtract(re->p1, re->p0, d);
    float len = VectorLength(d);
    if (len > 0.0f)
        VectorScale(d, 1.0f / len, d);
    if (fabsf(d[2]) < 0.65f)
        return false;

    /* Radius is clamped later per edge length and per adjacent wall
     * width.  Do not reject BSP-split vertical runs just because the
     * user requested a large radius for taller corners. */
    return len >= 8.0f;
}

static float geo_round_point_distance_to_edge(const vec3_t p,
                                              const vec3_t edge_origin,
                                              const vec3_t edge_dir)
{
    vec3_t d, proj;

    VectorSubtract(p, edge_origin, d);
    float along = DotProduct(d, edge_dir);
    VectorMA(edge_origin, along, edge_dir, proj);
    VectorSubtract(p, proj, d);
    return VectorLength(d);
}

static bool geo_round_compute_edge_dirs(const bsp_t *bsp,
                                        const q2px_geo_round_edge_t *re,
                                        vec3_t out_da, vec3_t out_db,
                                        float *out_radius)
{
    vec3_t p0, p1, edge_dir, na, nb, ca, cb, mid, da, db;
    float radius = Q2PX_SpGeoRound_Radius() * Q2PX_SpGeoRound_Amount01();

    if (!bsp || !re || !out_radius)
        return false;

    VectorCopy(re->p0, p0);
    VectorCopy(re->p1, p1);
    VectorSubtract(p1, p0, edge_dir);
    float edge_len = VectorNormalize(edge_dir);
    radius = min(radius, edge_len * 0.35f);

    geo_round_face_normal(re->a, na);
    geo_round_face_normal(re->b, nb);
    geo_round_face_center(bsp, re->a, ca);
    geo_round_face_center(bsp, re->b, cb);
    VectorAdd(p0, p1, mid);
    VectorScale(mid, 0.5f, mid);

    CrossProduct(edge_dir, na, da);
    if (VectorNormalize(da) <= 0.001f)
        return false;
    vec3_t to_center;
    VectorSubtract(ca, mid, to_center);
    if (DotProduct(da, to_center) < 0.0f)
        VectorNegate(da, da);

    CrossProduct(edge_dir, nb, db);
    if (VectorNormalize(db) <= 0.001f)
        return false;
    VectorSubtract(cb, mid, to_center);
    if (DotProduct(db, to_center) < 0.0f)
        VectorNegate(db, db);

    if (DotProduct(da, db) < -0.15f)
        return false;

    float wa = geo_round_point_distance_to_edge(ca, mid, edge_dir);
    float wb = geo_round_point_distance_to_edge(cb, mid, edge_dir);
    radius = min(radius, max(0.0f, min(wa, wb) * 0.75f));
    if (radius < 0.5f)
        return false;

    VectorCopy(da, out_da);
    VectorCopy(db, out_db);
    *out_radius = radius;
    return true;
}

static bool geo_round_open_leaf_at(const bsp_t *bsp, const vec3_t p)
{
    if (!bsp || !bsp->nodes)
        return false;

    const mleaf_t *leaf = BSP_PointLeaf(bsp->nodes, p);
    if (!leaf)
        return false;

    return (leaf->contents[0] & CONTENTS_SOLID) == 0;
}

static float geo_round_dist_to_range(float v, float lo, float hi)
{
    if (v < lo)
        return lo - v;
    if (v > hi)
        return v - hi;
    return 0.0f;
}

static bool geo_round_face_xy_bounds(const bsp_t *bsp, const mface_t *f,
                                     vec2_t mins, vec2_t maxs,
                                     float *zavg)
{
    if (!bsp || !f || f->numsurfedges < 3)
        return false;

    mins[0] = mins[1] =  999999.0f;
    maxs[0] = maxs[1] = -999999.0f;
    float zsum = 0.0f;

    for (int i = 0; i < f->numsurfedges; i++) {
        const mvertex_t *v =
            surface_vertex_for_edge(bsp, &f->firstsurfedge[i]);
        if (!v)
            return false;
        mins[0] = min(mins[0], v->point[0]);
        mins[1] = min(mins[1], v->point[1]);
        maxs[0] = max(maxs[0], v->point[0]);
        maxs[1] = max(maxs[1], v->point[1]);
        zsum += v->point[2];
    }

    if (zavg)
        *zavg = zsum / (float)f->numsurfedges;
    return mins[0] <= maxs[0] && mins[1] <= maxs[1];
}

static bool geo_round_point_in_face_xy(const bsp_t *bsp, const mface_t *f,
                                       float x, float y)
{
    if (!bsp || !f || f->numsurfedges < 3)
        return false;

    bool inside = false;
    int n = f->numsurfedges;
    for (int i = 0, j = n - 1; i < n; j = i++) {
        const mvertex_t *vi =
            surface_vertex_for_edge(bsp, &f->firstsurfedge[i]);
        const mvertex_t *vj =
            surface_vertex_for_edge(bsp, &f->firstsurfedge[j]);
        if (!vi || !vj)
            continue;

        float xi = vi->point[0], yi = vi->point[1];
        float xj = vj->point[0], yj = vj->point[1];
        if (((yi > y) != (yj > y))
            && (x < (xj - xi) * (y - yi) / ((yj - yi) + 1.0e-6f) + xi))
            inside = !inside;
    }

    return inside;
}

static float geo_round_cap_face_sample_score(const bsp_t *bsp,
                                             const mface_t *f,
                                             const vec2_t mins,
                                             const vec2_t maxs,
                                             const vec3_t p,
                                             float margin)
{
    if (geo_round_point_in_face_xy(bsp, f, p[0], p[1]))
        return 0.0f;

    float dx = geo_round_dist_to_range(p[0], mins[0] - margin,
                                       maxs[0] + margin);
    float dy = geo_round_dist_to_range(p[1], mins[1] - margin,
                                       maxs[1] + margin);
    return sqrtf(dx * dx + dy * dy);
}

static mface_t *geo_round_find_cap_face(const bsp_t *bsp,
                                        const q2px_geo_round_edge_t *re,
                                        const vec3_t dir,
                                        float radius, bool top)
{
    vec3_t anchor, sample;
    float best_score = 999999.0f;
    mface_t *best = NULL;

    if (!bsp || !re)
        return NULL;

    VectorCopy(top ? re->p1 : re->p0, anchor);
    VectorMA(anchor, radius * 0.55f, dir, sample);

    for (int i = 0; i < bsp->numfaces; i++) {
        mface_t *f = &bsp->faces[i];
        vec2_t mins, maxs;
        vec3_t n;
        float zavg;

        if (!geo_round_cap_face_candidate(bsp, f))
            continue;
        if (!geo_round_face_xy_bounds(bsp, f, mins, maxs, &zavg))
            continue;

        float dz = fabsf(zavg - anchor[2]);
        float max_z = max(10.0f, radius * 0.85f);
        if (dz > max_z)
            continue;

        float margin = max(8.0f, radius * 1.25f);
        float dxy = geo_round_cap_face_sample_score(bsp, f, mins, maxs,
                                                    sample, margin);
        if (dxy > margin)
            continue;

        geo_round_face_normal(f, n);
        if (top && n[2] < Q2PX_GEO_ROUND_CAP_MIN_NZ)
            continue;
        if (!top && n[2] > -Q2PX_GEO_ROUND_CAP_MIN_NZ)
            continue;

        float score = dz * 4.0f + dxy;
        if (score < best_score) {
            best_score = score;
            best = f;
        }
    }

    return best;
}

static int geo_round_classify_edge_mode(const bsp_t *bsp,
                                        const q2px_geo_round_edge_t *re,
                                        const vec3_t da, const vec3_t db,
                                        float radius)
{
    vec3_t mid, side, p_same, p_opposite;
    float probe = Q_clipf(radius * 0.6f, 4.0f, 18.0f);

    if (!bsp || !re)
        return Q2PX_GEO_ROUND_NONE;

    VectorAdd(re->p0, re->p1, mid);
    VectorScale(mid, 0.5f, mid);

    VectorAdd(da, db, side);
    if (VectorNormalize(side) <= 0.001f)
        return Q2PX_GEO_ROUND_NONE;

    VectorMA(mid, probe, side, p_same);
    VectorMA(mid, -probe, side, p_opposite);

    bool same_open = geo_round_open_leaf_at(bsp, p_same);
    bool opposite_open = geo_round_open_leaf_at(bsp, p_opposite);

    /* Same-side open = an inside/recessed corner.  It needs a concave
     * fillet tucked into the wall turn, not a convex tube centered on
     * the old edge.  Opposite-side open = outside/protruding corner, so
     * the bevel must be emitted on the opposite side.  If both probes
     * are open, this is usually trim/thin/non-manifold BSP and is too
     * ambiguous for the safe product path. */
    if (same_open && !opposite_open)
        return Q2PX_GEO_ROUND_CONCAVE;
    if (opposite_open && !same_open)
        return Q2PX_GEO_ROUND_CONVEX;

    return Q2PX_GEO_ROUND_NONE;
}

static int geo_round_quantize_coord(float v)
{
    float scaled = v * 4.0f;
    return (int)(scaled >= 0.0f ? scaled + 0.5f : scaled - 0.5f);
}

static int geo_round_entry_cmp(const void *pa, const void *pb)
{
    const q2px_geo_round_entry_t *a = pa;
    const q2px_geo_round_entry_t *b = pb;

    if (a->edge < b->edge)
        return -1;
    if (a->edge > b->edge)
        return 1;
    if (a->zmin < b->zmin)
        return -1;
    if (a->zmin > b->zmin)
        return 1;
    if (a->zmax < b->zmax)
        return -1;
    if (a->zmax > b->zmax)
        return 1;
    return 0;
}

static bool geo_round_make_entry(q2px_geo_round_entry_t *out, mface_t *face,
                                 const msurfedge_t *se,
                                 const mvertex_t *v0, const mvertex_t *v1)
{
    vec3_t d;

    if (!se)
        return false;

    VectorSubtract(v1->point, v0->point, d);
    float len = VectorLength(d);
    if (len < 1.0f)
        return false;

    /* P2G-B Hotfix 21: group only by the real BSP edge id.
     * The previous XY-line grouping could pair unrelated BSP splits
     * through map space and draw foreign wall strips.  Exact BSP-edge
     * grouping is intentionally conservative: fewer visible soft edges,
     * but no projected-line cross-map pairing. */
    if (fabsf(d[2]) / len < 0.85f)
        return false;
    if (fabsf(d[0]) > 1.0f || fabsf(d[1]) > 1.0f)
        return false;

    out->edge = se->edge;
    out->q[0] = geo_round_quantize_coord((v0->point[0] + v1->point[0]) * 0.5f);
    out->q[1] = geo_round_quantize_coord((v0->point[1] + v1->point[1]) * 0.5f);
    out->face = face;

    if (v0->point[2] <= v1->point[2]) {
        VectorCopy(v0->point, out->p0);
        VectorCopy(v1->point, out->p1);
        out->zmin = v0->point[2];
        out->zmax = v1->point[2];
    } else {
        VectorCopy(v1->point, out->p0);
        VectorCopy(v0->point, out->p1);
        out->zmin = v1->point[2];
        out->zmax = v0->point[2];
    }

    return true;
}

static bool geo_round_same_line(const q2px_geo_round_entry_t *a,
                                const q2px_geo_round_entry_t *b)
{
    return a->edge == b->edge;
}

static bool geo_round_make_overlap_edge(const q2px_geo_round_entry_t *a,
                                        const q2px_geo_round_entry_t *b,
                                        q2px_geo_round_edge_t *out)
{
    if (!a || !b || !out || a->face == b->face)
        return false;
    if (a->edge != b->edge)
        return false;

    float z0 = max(a->zmin, b->zmin);
    float z1 = min(a->zmax, b->zmax);
    float overlap = z1 - z0;
    float alen = a->zmax - a->zmin;
    float blen = b->zmax - b->zmin;

    if (overlap < 8.0f || alen <= 0.0f || blen <= 0.0f)
        return false;

    /* Quake BSP frequently splits one side of a visual corner into
     * smaller vertical runs.  Accept those runs when the overlap covers
     * the shorter side well, but reject tiny ledge/touch fragments that
     * would clip a long wall for a barely-contacting neighbor. */
    float shorter = min(alen, blen);
    float longer = max(alen, blen);
    if (overlap < shorter * 0.85f)
        return false;
    if (overlap < longer * 0.20f)
        return false;

    memset(out, 0, sizeof(*out));
    out->a = a->face;
    out->b = b->face;
    out->edge = a->edge;
    out->p0[0] = (a->p0[0] + a->p1[0] + b->p0[0] + b->p1[0]) * 0.25f;
    out->p0[1] = (a->p0[1] + a->p1[1] + b->p0[1] + b->p1[1]) * 0.25f;
    out->p0[2] = z0;
    VectorCopy(out->p0, out->p1);
    out->p1[2] = z1;
    return true;
}

#define Q2PX_GEO_ROUND_MAX_POLY_VERTS 128

static bool geo_round_clip_poly(vec3_t *poly, int *count,
                                const vec3_t dir, float plane_dist)
{
    vec3_t out[Q2PX_GEO_ROUND_MAX_POLY_VERTS];
    int out_count = 0;
    int in_count = *count;

    if (in_count < 3 || in_count > Q2PX_GEO_ROUND_MAX_POLY_VERTS)
        return false;

    for (int i = 0; i < in_count; i++) {
        const vec_t *a = poly[(i + in_count - 1) % in_count];
        const vec_t *b = poly[i];
        float da = DotProduct(a, dir) - plane_dist;
        float db = DotProduct(b, dir) - plane_dist;
        bool a_in = da >= -0.01f;
        bool b_in = db >= -0.01f;

        if (a_in != b_in) {
            float denom = da - db;
            if (fabsf(denom) > 0.0001f) {
                float t = da / denom;
                t = Q_clipf(t, 0.0f, 1.0f);
                if (out_count >= Q2PX_GEO_ROUND_MAX_POLY_VERTS)
                    return false;
                for (int k = 0; k < 3; k++)
                    out[out_count][k] = a[k] + (b[k] - a[k]) * t;
                out_count++;
            }
        }

        if (b_in) {
            if (out_count >= Q2PX_GEO_ROUND_MAX_POLY_VERTS)
                return false;
            VectorCopy(b, out[out_count]);
            out_count++;
        }
    }

    if (out_count < 3)
        return false;

    memcpy(poly, out, sizeof(out[0]) * out_count);
    *count = out_count;
    return true;
}

static bool geo_round_surface_original_lm_bounds(const mface_t *surf,
                                                 int bmins[2], int bmaxs[2])
{
    const bsp_t *bsp = gl_static.world.cache;
    const mtexinfo_t *texinfo;
    vec2_t mins, maxs;

    if (!bsp || !surf || !surf->texinfo || surf->numsurfedges < 3)
        return false;

    texinfo = surf->texinfo;
    mins[0] = mins[1] = 99999;
    maxs[0] = maxs[1] = -99999;

    for (int i = 0; i < surf->numsurfedges; i++) {
        const mvertex_t *v =
            surface_vertex_for_edge(bsp, &surf->firstsurfedge[i]);
        vec2_t tc;

        tc[0] = DotProductDouble(v->point, texinfo->axis[0])
              + texinfo->offset[0];
        tc[1] = DotProductDouble(v->point, texinfo->axis[1])
              + texinfo->offset[1];
        if (!isfinite(tc[0]) || !isfinite(tc[1]))
            return false;

        if (mins[0] > tc[0]) mins[0] = tc[0];
        if (maxs[0] < tc[0]) maxs[0] = tc[0];
        if (mins[1] > tc[1]) mins[1] = tc[1];
        if (maxs[1] < tc[1]) maxs[1] = tc[1];
    }

    bmins[0] = floor(mins[0] / 16);
    bmins[1] = floor(mins[1] / 16);
    bmaxs[0] = ceil(maxs[0] / 16);
    bmaxs[1] = ceil(maxs[1] / 16);

    int width = bmaxs[0] - bmins[0] + 1;
    int height = bmaxs[1] - bmins[1] + 1;
    return width >= 1 && height >= 1
        && width <= MAX_LIGHTMAP_EXTENTS
        && height <= MAX_LIGHTMAP_EXTENTS;
}

static bool geo_round_project_poly_to_surface_plane(const mface_t *surf,
                                                    vec3_t *poly, int count)
{
    if (!surf || !surf->plane || !poly || count < 3)
        return false;

    for (int i = 0; i < count; i++) {
        if (!isfinite(poly[i][0]) || !isfinite(poly[i][1])
            || !isfinite(poly[i][2]))
            return false;

        /* Clip intersections are supposed to stay on the source face
         * plane, but BSP-split vertical corners and floating-point
         * accumulation can put the result slightly off-plane.  For
         * render-only rebuilt wall corners, project the clipped polygon
         * back onto the original BSP plane instead of dropping the
         * whole face.  Collision/cmodel geometry is untouched. */
        float d = PlaneDiffFast(poly[i], surf->plane);
        VectorMA(poly[i], -d, surf->plane->normal, poly[i]);

        if (!isfinite(poly[i][0]) || !isfinite(poly[i][1])
            || !isfinite(poly[i][2]))
            return false;
    }

    return true;
}

static float geo_round_poly_area(const vec3_t *poly, int count)
{
    float area = 0.0f;

    if (!poly || count < 3)
        return 0.0f;

    for (int i = 1; i < count - 1; i++) {
        vec3_t a, b, cross;

        VectorSubtract(poly[i], poly[0], a);
        VectorSubtract(poly[i + 1], poly[0], b);
        CrossProduct(a, b, cross);
        area += 0.5f * VectorLength(cross);
    }

    return area;
}

static bool geo_round_poly_area_safe(float original_area,
                                     const vec3_t *poly, int count,
                                     float min_retention)
{
    float clipped_area;

    if (original_area < 1.0f || !isfinite(original_area))
        return false;

    clipped_area = geo_round_poly_area(poly, count);
    if (clipped_area < 1.0f || !isfinite(clipped_area))
        return false;

    /* Edge rounding is allowed to shave corner strips only.  If a clip
     * removes a large part of the BSP face, it becomes a visible hole in
     * the wall when the paired corner side or fill face cannot follow.
     * Keep this intentionally conservative: bad rounding is worse than
     * no rounding. */
    min_retention = Q_clipf(min_retention, 0.05f, 0.95f);
    if (clipped_area < original_area * min_retention)
        return false;
    if (clipped_area > original_area * 1.05f)
        return false;

    return true;
}

static bool geo_round_poly_basic_safe(const mface_t *surf,
                                      const vec3_t *poly, int count)
{
    if (!surf || !surf->plane || !poly || count < 3)
        return false;

    for (int i = 0; i < count; i++) {
        if (!isfinite(poly[i][0]) || !isfinite(poly[i][1])
            || !isfinite(poly[i][2]))
            return false;
        if (fabsf(PlaneDiffFast(poly[i], surf->plane)) > 0.25f)
            return false;
    }

    return true;
}

static bool geo_round_clip_surface_edge_poly(const mface_t *surf,
                                             const q2px_geo_round_edge_t *re,
                                             vec3_t *poly, int *count)
{
    const bsp_t *bsp = gl_static.world.cache;
    vec3_t da, db, dir;
    float radius;

    if (!bsp || !surf || !re || !poly || !count)
        return false;
    if (surf != re->a && surf != re->b)
        return false;
    if (!geo_round_compute_edge_dirs(bsp, re, da, db, &radius))
        return false;

    VectorCopy(surf == re->a ? da : db, dir);
    float plane_dist = DotProduct(re->p0, dir) + radius;
    return geo_round_clip_poly(poly, count, dir, plane_dist);
}

static bool geo_round_clip_surface_poly(const mface_t *surf,
                                        vec3_t *poly, int *count,
                                        int *edge_indices_out,
                                        int edge_indices_max,
                                        int *edge_indices_count_out)
{
    if (!surf || !geo_round_edges || geo_round_edge_count <= 0)
        return false;

    if (edge_indices_count_out)
        *edge_indices_count_out = 0;

    bool clipped_any = false;
    for (int i = 0; i < geo_round_edge_count; i++) {
        const q2px_geo_round_edge_t *re = &geo_round_edges[i];
        vec3_t tmp[Q2PX_GEO_ROUND_MAX_POLY_VERTS];
        int tmp_count;

        if (surf != re->a && surf != re->b)
            continue;
        if (!re->replace_safe)
            continue;

        tmp_count = *count;
        if (tmp_count < 3 || tmp_count > Q2PX_GEO_ROUND_MAX_POLY_VERTS)
            continue;
        memcpy(tmp, poly, sizeof(tmp[0]) * tmp_count);

        if (!geo_round_clip_surface_edge_poly(surf, re, tmp, &tmp_count))
            continue;
        if (tmp_count < 3 || tmp_count > Q2PX_GEO_ROUND_MAX_POLY_VERTS)
            continue;

        memcpy(poly, tmp, sizeof(tmp[0]) * tmp_count);
        *count = tmp_count;
        clipped_any = true;

        if (edge_indices_out && edge_indices_count_out
            && *edge_indices_count_out < edge_indices_max)
            edge_indices_out[(*edge_indices_count_out)++] = i;
    }

    return clipped_any;
}

static int geo_round_validate_edges(const bsp_t *bsp)
{
    int safe_edges = 0;

    if (!bsp || !geo_round_edges || geo_round_edge_count <= 0)
        return 0;

    for (int i = 0; i < geo_round_edge_count; i++) {
        q2px_geo_round_edge_t *re = &geo_round_edges[i];
        vec3_t da, db;
        float radius;

        /* Hotfix 21 keeps P2G-B non-destructive and conservative:
         * actual shared BSP-edge pairs may emit only surface-bound soft
         * shading on the two original wall planes.  No source-face clipping
         * and no rounded fill/replacement are generated in this path. */
        re->a_clip_safe = false;
        re->b_clip_safe = false;
        re->replace_safe = false;
        re->round_mode = Q2PX_GEO_ROUND_NONE;
        if (geo_round_compute_edge_dirs(bsp, re, da, db, &radius)) {
            re->round_mode =
                geo_round_classify_edge_mode(bsp, re, da, db, radius);
            if (re->round_mode == Q2PX_GEO_ROUND_NONE)
                continue;
            if (re->round_mode == Q2PX_GEO_ROUND_CONVEX)
                continue;
            re->top_cap_da = geo_round_find_cap_face(bsp, re, da,
                                                     radius, true);
            re->top_cap_db = geo_round_find_cap_face(bsp, re, db,
                                                     radius, true);
            re->bottom_cap_da = geo_round_find_cap_face(bsp, re, da,
                                                        radius, false);
            re->bottom_cap_db = geo_round_find_cap_face(bsp, re, db,
                                                        radius, false);
            re->a_clip_safe = true;
            re->b_clip_safe = true;
            re->replace_safe = false;
            safe_edges++;
        }
    }

    Q2PX_SpGeoRound_NotePrevalidate(safe_edges);
    return safe_edges;
}

static void geo_round_mark_surface_edge_clipped(const mface_t *surf,
                                                int edge_index)
{
    if (!surf || !geo_round_edges || geo_round_edge_count <= 0)
        return;
    if (edge_index < 0 || edge_index >= geo_round_edge_count)
        return;

    q2px_geo_round_edge_t *re = &geo_round_edges[edge_index];
    if (!re->a_clip_safe || !re->b_clip_safe)
        return;
    if (surf == re->a)
        re->a_clipped = true;
    if (surf == re->b)
        re->b_clipped = true;
}

static int geo_round_surface_extra_for_face(const mface_t *surf)
{
    (void)surf;
    return 0;
}

static int geo_round_prepare(const bsp_t *bsp)
{
    geo_round_clear();

    if (!bsp || !Q2PX_SpGeoRound_BuildActive())
        return 0;

    const float amount = Q2PX_SpGeoRound_Amount01();
    const float radius = Q2PX_SpGeoRound_Radius() * amount;
    if (amount <= 0.0f || radius <= 0.0f)
        return 0;

    int candidate_faces = 0;
    int max_entries = 0;
    for (int i = 0; i < bsp->numfaces; i++) {
        mface_t *f = &bsp->faces[i];
        if (!geo_round_face_candidate(bsp, f))
            continue;
        candidate_faces++;
        max_entries += f->numsurfedges;
    }

    if (max_entries <= 0)
        return 0;

    q2px_geo_round_entry_t *entries =
        R_Mallocz(sizeof(*entries) * max_entries);
    if (!entries)
        return 0;

    int entry_count = 0;
    for (int i = 0; i < bsp->numfaces; i++) {
        mface_t *f = &bsp->faces[i];
        if (!geo_round_face_candidate(bsp, f))
            continue;
        for (int e = 0; e < f->numsurfedges; e++) {
            const mvertex_t *v0 = surface_vertex_for_edge(bsp, &f->firstsurfedge[e]);
            const mvertex_t *v1 = surface_vertex_for_edge(bsp,
                &f->firstsurfedge[(e + 1) % f->numsurfedges]);
            if (!v0 || !v1)
                continue;
            if (geo_round_make_entry(&entries[entry_count], f,
                                     &f->firstsurfedge[e], v0, v1))
                entry_count++;
        }
    }

    qsort(entries, entry_count, sizeof(*entries), geo_round_entry_cmp);

    int max_edges = 0;
    int line_groups = 0;
    int raw_pairs = 0;
    int overlap_pairs = 0;
    int valid_edges = 0;
    const float angle_cos = Q2PX_SpGeoRound_AngleThresholdCos();
    for (int i = 0; i < entry_count;) {
        int j = i + 1;
        while (j < entry_count && geo_round_same_line(&entries[i], &entries[j]))
            j++;

        if (j - i > 1)
            line_groups++;

        for (int a = i; a < j; a++) {
            for (int b = a + 1; b < j; b++) {
                q2px_geo_round_edge_t tmp;
                raw_pairs++;
                if (!geo_round_make_overlap_edge(&entries[a], &entries[b], &tmp))
                    continue;
                overlap_pairs++;
                if (geo_round_edge_valid(bsp, &tmp, radius, angle_cos)) {
                    valid_edges++;
                    max_edges++;
                }
            }
        }

        i = j;
    }

    if (max_edges <= 0) {
        Q2PX_SpGeoRound_NotePrepare(candidate_faces, entry_count, line_groups,
                                    raw_pairs, overlap_pairs, valid_edges, 0);
        Z_Free(entries);
        return 0;
    }

    geo_round_edges = R_Mallocz(sizeof(*geo_round_edges) * max_edges);
    geo_round_face_capacity = max_edges * 6;
    geo_round_faces = R_Mallocz(sizeof(*geo_round_faces)
                                * geo_round_face_capacity);
    if (!geo_round_edges || !geo_round_faces) {
        geo_round_clear();
        Z_Free(entries);
        return 0;
    }

    for (int i = 0; i < entry_count;) {
        int j = i + 1;
        while (j < entry_count && geo_round_same_line(&entries[i], &entries[j]))
            j++;

        for (int a = i; a < j; a++) {
            for (int b = a + 1; b < j; b++) {
                q2px_geo_round_edge_t tmp;
                if (geo_round_make_overlap_edge(&entries[a], &entries[b], &tmp)
                    && geo_round_edge_valid(bsp, &tmp, radius, angle_cos)
                    && geo_round_edge_count < max_edges)
                    geo_round_edges[geo_round_edge_count++] = tmp;
            }
        }

        i = j;
    }

    Z_Free(entries);

    const int safe_edges = geo_round_validate_edges(bsp);

    geo_round_face_count = safe_edges * 6;
    geo_round_total_verts = safe_edges * Q2PX_SpGeoRound_Segments() * 12;
    Q2PX_SpGeoRound_NotePrepare(candidate_faces, entry_count, line_groups,
                                raw_pairs, overlap_pairs, valid_edges,
                                safe_edges);
    return geo_round_total_verts;
}

static void geo_round_build_vertex_ex(const mface_t *src, vec_t *vbo,
                                      const vec3_t src_pos, uint32_t color,
                                      bool clamp_lightmap)
{
    const mtexinfo_t *texinfo = src->texinfo;
    vec2_t tc;

    VectorCopy(src_pos, vbo);
    WN32(vbo + 3, color);

    tc[0] = DotProductDouble(src_pos, texinfo->axis[0]) + texinfo->offset[0];
    tc[1] = DotProductDouble(src_pos, texinfo->axis[1]) + texinfo->offset[1];

    vbo[4] = tc[0] / texinfo->image->width;
    vbo[5] = tc[1] / texinfo->image->height;

    if (src->light_m) {
        vbo[6] = DotProduct(src_pos, src->lm_axis[0]) + src->lm_offset[0];
        vbo[7] = DotProduct(src_pos, src->lm_axis[1]) + src->lm_offset[1];
        if (clamp_lightmap) {
            vbo[6] = Q_clipf(vbo[6], 0.0f,
                             max(0.0f, (float)src->lm_width - 1.0f));
            vbo[7] = Q_clipf(vbo[7], 0.0f,
                             max(0.0f, (float)src->lm_height - 1.0f));
        }
        vbo[6] = (vbo[6] + src->light_s + 0.5f) * (1.0f / lm.block_size);
        vbo[7] = (vbo[7] + src->light_t + 0.5f) * (1.0f / lm.block_size);
    } else {
        vbo[6] = vbo[7] = 0.0f;
    }

    if (q2px_geo_deform_build_active)
        Q2PX_SpGeoDeform_DeformVertex(src, vbo);
}

static void geo_round_setup_bevel_face(const mface_t *src, mface_t *fake,
                                       int firstvert, int faceverts)
{
    memset(fake, 0, sizeof(*fake));
    fake->texinfo = src->texinfo;
    fake->drawflags = src->drawflags & ~(SURF_TRANS_MASK | SURF_WARP | SURF_SKY);
    fake->statebits = (src->statebits
                    & ~(GLS_BLEND_MASK | GLS_DEPTHMASK_FALSE
                        | GLS_WARP_ENABLE | GLS_AVFX_WATER
                        | GLS_TEXTURE_REPLACE))
                    | GLS_CULL_DISABLE;
    fake->firstvert = firstvert;
    fake->numverts = (uint16_t)faceverts;
    fake->drawmode = SURF_DRAWMODE_TRIANGLES;
    fake->light_m = src->light_m;
    fake->light_s = src->light_s;
    fake->light_t = src->light_t;
    fake->lm_width = src->lm_width;
    fake->lm_height = src->lm_height;
    fake->lm_scale[0] = src->lm_scale[0];
    fake->lm_scale[1] = src->lm_scale[1];
    VectorCopy(src->lm_axis[0], fake->lm_axis[0]);
    VectorCopy(src->lm_axis[1], fake->lm_axis[1]);
    fake->lm_offset[0] = src->lm_offset[0];
    fake->lm_offset[1] = src->lm_offset[1];
    memcpy(fake->styles, src->styles, sizeof(fake->styles));
    fake->numstyles = src->numstyles;

    calc_surface_hash(fake);
}

static void geo_round_slerp_dir(const vec3_t a, const vec3_t b,
                                float t, vec3_t out)
{
    float dot = Q_clipf(DotProduct(a, b), -0.95f, 0.95f);
    float theta = acosf(dot);
    float s = sinf(theta);

    if (s < 0.001f) {
        LerpVector(a, b, t, out);
        if (VectorNormalize(out) <= 0.001f)
            VectorCopy(a, out);
        return;
    }

    float wa = sinf((1.0f - t) * theta) / s;
    float wb = sinf(t * theta) / s;
    out[0] = a[0] * wa + b[0] * wb;
    out[1] = a[1] * wa + b[1] * wb;
    out[2] = a[2] * wa + b[2] * wb;
    if (VectorNormalize(out) <= 0.001f)
        VectorCopy(a, out);
}

static vec_t *geo_round_emit_bevel_range(const mface_t *src, mface_t *fake,
                                         const q2px_geo_round_edge_t *re,
                                         const vec3_t da, const vec3_t db,
                                         float radius, int seg_first,
                                         int seg_last,
                                         vec_t *vbo, int firstvert)
{
    const int segs = Q2PX_SpGeoRound_Segments();
    const int faceverts = (seg_last - seg_first) * 6;
    const uint32_t color = MakeColor(255, 255, 255, 255);

    if (!src || seg_first < 0 || seg_last > segs || seg_first >= seg_last)
        return vbo;

    geo_round_setup_bevel_face(src, fake, firstvert, faceverts);

    for (int s = seg_first; s < seg_last; s++) {
        const float f0 = (float)s / (float)segs;
        const float f1 = (float)(s + 1) / (float)segs;
        vec3_t d0, d1;
        vec3_t p00, p10, p01, p11;

        if (re->round_mode == Q2PX_GEO_ROUND_CONCAVE) {
            vec3_t sum, c0, c1, start_dir, end_dir;

            VectorAdd(da, db, sum);
            VectorMA(re->p0, radius, sum, c0);
            VectorMA(re->p1, radius, sum, c1);

            VectorNegate(db, start_dir);
            VectorNegate(da, end_dir);
            geo_round_slerp_dir(start_dir, end_dir, f0, d0);
            geo_round_slerp_dir(start_dir, end_dir, f1, d1);

            VectorMA(c0, radius, d0, p00);
            VectorMA(c1, radius, d0, p10);
            VectorMA(c0, radius, d1, p01);
            VectorMA(c1, radius, d1, p11);
        } else {
            geo_round_slerp_dir(da, db, f0, d0);
            geo_round_slerp_dir(da, db, f1, d1);

            VectorMA(re->p0, radius, d0, p00);
            VectorMA(re->p1, radius, d0, p10);
            VectorMA(re->p0, radius, d1, p01);
            VectorMA(re->p1, radius, d1, p11);
        }

        geo_round_build_vertex_ex(src, vbo, p00, color, true); vbo += VERTEX_SIZE;
        geo_round_build_vertex_ex(src, vbo, p10, color, true); vbo += VERTEX_SIZE;
        geo_round_build_vertex_ex(src, vbo, p11, color, true); vbo += VERTEX_SIZE;
        geo_round_build_vertex_ex(src, vbo, p00, color, true); vbo += VERTEX_SIZE;
        geo_round_build_vertex_ex(src, vbo, p11, color, true); vbo += VERTEX_SIZE;
        geo_round_build_vertex_ex(src, vbo, p01, color, true); vbo += VERTEX_SIZE;
    }

    return vbo;
}

static vec_t *geo_round_emit_cap_range(const mface_t *src, mface_t *fake,
                                       const q2px_geo_round_edge_t *re,
                                       const vec3_t da, const vec3_t db,
                                       float radius, bool top,
                                       int seg_first, int seg_last,
                                       vec_t *vbo, int firstvert)
{
    const int segs = Q2PX_SpGeoRound_Segments();
    const int faceverts = (seg_last - seg_first) * 3;
    const uint32_t color = MakeColor(255, 255, 255, 255);
    vec3_t sum, arc_center, anchor, start_dir, end_dir;

    if (!src || seg_first < 0 || seg_last > segs || seg_first >= seg_last)
        return vbo;

    geo_round_setup_bevel_face(src, fake, firstvert, faceverts);

    VectorAdd(da, db, sum);
    VectorCopy(top ? re->p1 : re->p0, anchor);
    VectorMA(anchor, radius, sum, arc_center);
    VectorNegate(db, start_dir);
    VectorNegate(da, end_dir);

    for (int s = seg_first; s < seg_last; s++) {
        const float f0 = (float)s / (float)segs;
        const float f1 = (float)(s + 1) / (float)segs;
        vec3_t d0, d1, p0, p1;

        geo_round_slerp_dir(start_dir, end_dir, f0, d0);
        geo_round_slerp_dir(start_dir, end_dir, f1, d1);
        VectorMA(arc_center, radius, d0, p0);
        VectorMA(arc_center, radius, d1, p1);

        if (top) {
            geo_round_build_vertex_ex(src, vbo, anchor, color, true); vbo += VERTEX_SIZE;
            geo_round_build_vertex_ex(src, vbo, p0, color, true);     vbo += VERTEX_SIZE;
            geo_round_build_vertex_ex(src, vbo, p1, color, true);     vbo += VERTEX_SIZE;
        } else {
            geo_round_build_vertex_ex(src, vbo, anchor, color, true); vbo += VERTEX_SIZE;
            geo_round_build_vertex_ex(src, vbo, p1, color, true);     vbo += VERTEX_SIZE;
            geo_round_build_vertex_ex(src, vbo, p0, color, true);     vbo += VERTEX_SIZE;
        }
    }

    return vbo;
}

static vec_t *geo_round_reserve_emit_verts(int faceverts, int *currvert,
                                           int *lastvert, size_t *remaining)
{
    if (*remaining < (size_t)faceverts * VERTEX_SIZE * sizeof(vec_t))
        return NULL;

    if (gl_static.world.vertices)
        return gl_static.world.vertices + (*currvert) * VERTEX_SIZE;

    if (tess.numverts + faceverts > TESS_MAX_VERTICES) {
        upload_surface_vbo(*lastvert);
        *lastvert = *currvert;
    }

    vec_t *vbo = tess.vertices + tess.numverts * VERTEX_SIZE;
    tess.numverts += faceverts;
    return vbo;
}

static bool geo_round_emit_cap_piece(const mface_t *src, mface_t *fake,
                                     const q2px_geo_round_edge_t *re,
                                     const vec3_t da, const vec3_t db,
                                     float radius, bool top,
                                     int seg_first, int seg_last,
                                     int *currvert, int *lastvert,
                                     size_t *remaining, int *emitted_verts)
{
    const int faceverts = (seg_last - seg_first) * 3;
    if (!src || faceverts <= 0)
        return false;

    vec_t *vbo = geo_round_reserve_emit_verts(faceverts, currvert,
                                              lastvert, remaining);
    if (!vbo)
        return false;

    vec_t *next = geo_round_emit_cap_range(src, fake, re, da, db, radius,
                                           top, seg_first, seg_last, vbo,
                                           *currvert);
    int actual = (int)((next - vbo) / VERTEX_SIZE);
    if (actual != faceverts)
        return false;

    *currvert += actual;
    *remaining -= (size_t)actual * VERTEX_SIZE * sizeof(vec_t);
    *emitted_verts += actual;
    return true;
}

static bool geo_round_emit_bevel_piece(const mface_t *src, mface_t *fake,
                                       const q2px_geo_round_edge_t *re,
                                       const vec3_t da, const vec3_t db,
                                       float radius, int seg_first,
                                       int seg_last, int *currvert,
                                       int *lastvert, size_t *remaining,
                                       int *emitted_verts)
{
    const int faceverts = (seg_last - seg_first) * 6;
    if (!src || faceverts <= 0)
        return false;

    vec_t *vbo = geo_round_reserve_emit_verts(faceverts, currvert,
                                              lastvert, remaining);
    if (!vbo)
        return false;

    vec_t *next = geo_round_emit_bevel_range(src, fake, re, da, db, radius,
                                             seg_first, seg_last, vbo,
                                             *currvert);
    int actual = (int)((next - vbo) / VERTEX_SIZE);
    if (actual != faceverts)
        return false;

    *currvert += actual;
    *remaining -= (size_t)actual * VERTEX_SIZE * sizeof(vec_t);
    *emitted_verts += actual;
    return true;
}

static void geo_round_emit(const bsp_t *bsp, int *currvert, int *lastvert,
                           size_t *remaining)
{
    if (geo_round_edge_count <= 0)
        return;

    int emitted_edges = 0;
    int emitted_faces = 0;
    int emitted_verts = 0;
    const int segs = Q2PX_SpGeoRound_Segments();
    vec3_t da, db;
    float radius;

    for (int i = 0; i < geo_round_edge_count; i++) {
        q2px_geo_round_edge_t *re = &geo_round_edges[i];
        if (!re->a_clip_safe || !re->b_clip_safe)
            continue;
        if (!geo_round_compute_edge_dirs(bsp, re, da, db, &radius))
            continue;
        if (re->round_mode != Q2PX_GEO_ROUND_CONCAVE) {
            continue;
        }

        if (emitted_faces >= geo_round_face_capacity)
            break;

        int split = max(1, segs / 2);
        bool side_emitted = false;
        if (geo_round_emit_bevel_piece(re->a,
                                       &geo_round_faces[emitted_faces],
                                       re, da, db, radius, 0, split,
                                       currvert, lastvert, remaining,
                                       &emitted_verts)) {
            emitted_faces++;
            side_emitted = true;
        }
        if (split < segs && emitted_faces < geo_round_face_capacity) {
            if (geo_round_emit_bevel_piece(re->b,
                                           &geo_round_faces[emitted_faces],
                                           re, da, db, radius, split, segs,
                                           currvert, lastvert, remaining,
                                           &emitted_verts)) {
                emitted_faces++;
                side_emitted = true;
            }
        }
        if (!side_emitted)
            break;
        emitted_edges++;
        mface_t *top_da = re->top_cap_da ? re->top_cap_da : re->top_cap_db;
        mface_t *top_db = re->top_cap_db ? re->top_cap_db : re->top_cap_da;
        mface_t *bottom_da = re->bottom_cap_da ? re->bottom_cap_da : re->bottom_cap_db;
        mface_t *bottom_db = re->bottom_cap_db ? re->bottom_cap_db : re->bottom_cap_da;

        if (top_da && emitted_faces < geo_round_face_capacity) {
            if (geo_round_emit_cap_piece(top_da,
                                         &geo_round_faces[emitted_faces],
                                         re, da, db, radius, true, 0, split,
                                         currvert, lastvert, remaining,
                                         &emitted_verts))
                emitted_faces++;
        }
        if (top_db && split < segs && emitted_faces < geo_round_face_capacity) {
            if (geo_round_emit_cap_piece(top_db,
                                         &geo_round_faces[emitted_faces],
                                         re, da, db, radius, true, split, segs,
                                         currvert, lastvert, remaining,
                                         &emitted_verts))
                emitted_faces++;
        }

        if (bottom_da && emitted_faces < geo_round_face_capacity) {
            if (geo_round_emit_cap_piece(bottom_da,
                                         &geo_round_faces[emitted_faces],
                                         re, da, db, radius, false, 0, split,
                                         currvert, lastvert, remaining,
                                         &emitted_verts))
                emitted_faces++;
        }
        if (bottom_db && split < segs && emitted_faces < geo_round_face_capacity) {
            if (geo_round_emit_cap_piece(bottom_db,
                                         &geo_round_faces[emitted_faces],
                                         re, da, db, radius, false, split, segs,
                                         currvert, lastvert, remaining,
                                         &emitted_verts))
                emitted_faces++;
        }
    }

    geo_round_face_count = emitted_faces;
    geo_round_total_verts = emitted_verts;
    Q2PX_SpGeoRound_NoteClip(geo_round_clip_attempts,
                             geo_round_clip_success,
                             geo_round_clip_fail,
                             geo_round_basic_fail,
                             geo_round_lm_fail);
    Q2PX_SpGeoRound_NoteBuild(emitted_edges, emitted_verts);
}

static size_t world_surface_buffer_size(const bsp_t *bsp, bool subdivide)
{
    size_t size = 0;

    if (!bsp)
        return 0;

    for (int i = 0; i < bsp->numfaces; i++) {
        const mface_t *surf = &bsp->faces[i];
        if (surf->drawflags & SURF_NODRAW)
            continue;
        int verts = subdivide ? surface_geo_subdiv_numverts(surf)
                              : surf->numsurfedges;
        if (!subdivide)
            verts += geo_round_surface_extra_for_face(surf);
        size += verts * VERTEX_SIZE * sizeof(vec_t);
    }
    return size;
}

static void free_surface_buffer_only(void)
{
    Z_Free(gl_static.world.vertices);
    gl_static.world.vertices = NULL;
    GL_DeleteBuffers(1, &gl_static.world.buffer);
    gl_static.world.buffer = 0;
    gl_static.world.numverts = 0;

    if (gls.currentva == VA_3D)
        gls.currentva = VA_NONE;
}

static void ensure_world_surface_buffer(size_t needed)
{
    if (needed <= gl_static.world.buffer_size)
        return;

    free_surface_buffer_only();

    if (create_surface_vbo(needed)) {
        Com_DPrintf("%s: resized world vertex data to %zu bytes as VBO\n",
                    __func__, needed);
    } else {
        gl_static.world.vertices = R_Malloc(needed);
        Com_DPrintf("%s: resized world vertex data to %zu bytes on heap\n",
                    __func__, needed);
    }
    gl_static.world.buffer_size = needed;
}

static void build_surface_vertex(mface_t *surf, vec_t *vbo,
                                 const vec3_t src_pos,
                                 uint32_t color, const vec2_t scale,
                                 vec2_t mins, vec2_t maxs)
{
    const bsp_t *bsp = gl_static.world.cache;
    const mtexinfo_t *texinfo = surf->texinfo;
    vec2_t tc;

    VectorCopy(src_pos, vbo);

    WN32(vbo + 3, color);

    tc[0] = DotProductDouble(src_pos, texinfo->axis[0])
          + texinfo->offset[0];
    tc[1] = DotProductDouble(src_pos, texinfo->axis[1])
          + texinfo->offset[1];

    vbo[4] = tc[0] * scale[0];
    vbo[5] = tc[1] * scale[1];

    if (bsp->lm_decoupled) {
        vbo[6] = DotProduct(src_pos, surf->lm_axis[0])
               + surf->lm_offset[0];
        vbo[7] = DotProduct(src_pos, surf->lm_axis[1])
               + surf->lm_offset[1];
    } else {
        if (mins[0] > tc[0]) mins[0] = tc[0];
        if (maxs[0] < tc[0]) maxs[0] = tc[0];

        if (mins[1] > tc[1]) mins[1] = tc[1];
        if (maxs[1] < tc[1]) maxs[1] = tc[1];

        vbo[6] = tc[0] / 16;
        vbo[7] = tc[1] / 16;
    }

    if (q2px_geo_deform_build_active)
        Q2PX_SpGeoDeform_DeformVertex(surf, vbo);
}

static void barycentric_point(vec3_t out, const vec3_t a, const vec3_t b,
                              const vec3_t c, float u, float v)
{
    float w = 1.0f - u - v;
    out[0] = a[0] * w + b[0] * u + c[0] * v;
    out[1] = a[1] * w + b[1] * u + c[1] * v;
    out[2] = a[2] * w + b[2] * u + c[2] * v;
}

static vec_t *emit_subdivided_triangle(mface_t *surf, vec_t *vbo,
                                       const vec3_t a, const vec3_t b,
                                       const vec3_t c, int steps,
                                       uint32_t color, const vec2_t scale,
                                       vec2_t mins, vec2_t maxs)
{
    for (int i = 0; i < steps; i++) {
        for (int j = 0; j < steps - i; j++) {
            const float inv = 1.0f / (float)steps;
            vec3_t p0, p1, p2, p3;

            float u0 = (float)i * inv;
            float v0 = (float)j * inv;
            float u1 = (float)(i + 1) * inv;
            float v1 = (float)j * inv;
            float u2 = (float)i * inv;
            float v2 = (float)(j + 1) * inv;

            barycentric_point(p0, a, b, c, u0, v0);
            barycentric_point(p1, a, b, c, u1, v1);
            barycentric_point(p2, a, b, c, u2, v2);

            build_surface_vertex(surf, vbo, p0, color, scale, mins, maxs);
            vbo += VERTEX_SIZE;
            build_surface_vertex(surf, vbo, p1, color, scale, mins, maxs);
            vbo += VERTEX_SIZE;
            build_surface_vertex(surf, vbo, p2, color, scale, mins, maxs);
            vbo += VERTEX_SIZE;

            if (i + j < steps - 1) {
                float u3 = (float)(i + 1) * inv;
                float v3 = (float)(j + 1) * inv;

                barycentric_point(p3, a, b, c, u3, v3);

                build_surface_vertex(surf, vbo, p1, color, scale, mins, maxs);
                vbo += VERTEX_SIZE;
                build_surface_vertex(surf, vbo, p3, color, scale, mins, maxs);
                vbo += VERTEX_SIZE;
                build_surface_vertex(surf, vbo, p2, color, scale, mins, maxs);
                vbo += VERTEX_SIZE;
            }
        }
    }
    return vbo;
}

static void build_surface_poly(mface_t *surf, vec_t *vbo)
{
    const bsp_t *bsp = gl_static.world.cache;
    const msurfedge_t *src_surfedge;
    const mvertex_t *src_vert;
    const medge_t *src_edge;
    const mtexinfo_t *texinfo = surf->texinfo;

    const uint32_t color = color_for_surface(surf);
    vec2_t scale, mins, maxs;
    int i, bmins[2], bmaxs[2];
    int round_bmins[2] = { 0, 0 }, round_bmaxs[2] = { 0, 0 };
    bool round_force_original_lm_bounds = false;
    const bool subdivide = surface_geo_subdiv_enabled()
        && !(surf->drawflags & (SURF_WARP | SURF_SKY | SURF_NODRAW))
        && surface_geo_subdiv_numverts(surf) != surf->numsurfedges;

    /* Q2PRO-X P2G-A S1 — note that this face is being baked.  Counter
     * stays at zero in the vanilla / disabled path because the inner
     * function early-returns. */
    if (q2px_geo_deform_build_active)
        Q2PX_SpGeoDeform_NoteFaceBake(surf);

    // convert surface flags to state bits
    surf->statebits = statebits_for_surface(surf);

    // normalize texture coordinates
    scale[0] = 1.0f / texinfo->image->width;
    scale[1] = 1.0f / texinfo->image->height;

    if (surf->drawflags & SURF_N64_UV) {
        scale[0] *= 0.5f;
        scale[1] *= 0.5f;
    }

    mins[0] = mins[1] = 99999;
    maxs[0] = maxs[1] = -99999;

    surf->drawmode = SURF_DRAWMODE_FAN;
    surf->numverts = surf->numsurfedges;

    if (subdivide) {
        const mvertex_t *v0 =
            surface_vertex_for_edge(bsp, &surf->firstsurfedge[0]);
        vec_t *start_vbo = vbo;

        surf->drawmode = SURF_DRAWMODE_TRIANGLES;
        surf->numverts = 0;

        for (i = 1; i < surf->numsurfedges - 1; i++) {
            const mvertex_t *v1 =
                surface_vertex_for_edge(bsp, &surf->firstsurfedge[i]);
            const mvertex_t *v2 =
                surface_vertex_for_edge(bsp, &surf->firstsurfedge[i + 1]);
            int steps = surface_triangle_subdiv_steps(v0->point, v1->point,
                                                      v2->point);
            vec_t *next = emit_subdivided_triangle(surf, vbo, v0->point,
                                                   v1->point, v2->point,
                                                   steps, color, scale,
                                                   mins, maxs);
            surf->numverts += (uint16_t)((next - vbo) / VERTEX_SIZE);
            vbo = next;
        }

        if (surf->numverts < 3 || surf->numverts > TESS_MAX_VERTICES) {
            surf->drawmode = SURF_DRAWMODE_FAN;
            surf->numverts = surf->numsurfedges;
            vbo = start_vbo;
        } else {
            goto finish_lm_extents;
        }
    }

    src_surfedge = surf->firstsurfedge;
    vec3_t round_poly[Q2PX_GEO_ROUND_MAX_POLY_VERTS];
    int round_count = 0;
    int round_edge_indices[Q2PX_GEO_ROUND_MAX_POLY_VERTS];
    int round_edge_indices_count = 0;

    bool round_affects_surface = geo_round_surface_extra_for_face(surf) > 0;

    if (round_affects_surface
        && surf->numsurfedges <= Q2PX_GEO_ROUND_MAX_POLY_VERTS
        && geo_round_face_candidate(bsp, surf)) {
        geo_round_clip_attempts++;

        for (i = 0; i < surf->numsurfedges
             && i < Q2PX_GEO_ROUND_MAX_POLY_VERTS; i++) {
            src_edge = bsp->edges + src_surfedge[i].edge;
            src_vert = bsp->vertices + src_edge->v[src_surfedge[i].vert];
            VectorCopy(src_vert->point, round_poly[round_count++]);
        }

        bool round_lm_bounds_ok = bsp->lm_decoupled
            || !surf->lightmap
            || geo_round_surface_original_lm_bounds(surf, round_bmins,
                                                    round_bmaxs);

        float round_original_area = geo_round_poly_area(round_poly,
                                                        round_count);
        bool round_clipped = round_count >= 3 && round_lm_bounds_ok
            && geo_round_clip_surface_poly(surf, round_poly, &round_count,
                                           round_edge_indices,
                                           q_countof(round_edge_indices),
                                           &round_edge_indices_count);
        bool round_project_ok = round_clipped
            && geo_round_project_poly_to_surface_plane(surf, round_poly,
                                                       round_count);
        bool round_basic_ok = round_clipped
            && round_project_ok
            && geo_round_poly_basic_safe(surf, round_poly, round_count);
        bool round_area_ok = round_basic_ok
            && geo_round_poly_area_safe(round_original_area, round_poly,
                                        round_count, 0.25f);
        bool round_lm_ok = round_area_ok;

        if (round_lm_ok) {
            geo_round_clip_success++;
            round_force_original_lm_bounds = !bsp->lm_decoupled
                && !!surf->lightmap;
            for (i = 0; i < round_edge_indices_count; i++)
                geo_round_mark_surface_edge_clipped(surf,
                                                    round_edge_indices[i]);
            surf->numverts = round_count;
            for (i = 0; i < round_count; i++) {
                build_surface_vertex(surf, vbo, round_poly[i], color, scale,
                                     mins, maxs);
                vbo += VERTEX_SIZE;
            }
            goto finish_lm_extents;
        }

        if (!round_clipped)
            geo_round_clip_fail++;
        else if (!round_project_ok || !round_basic_ok || !round_area_ok)
            geo_round_basic_fail++;
        else
            geo_round_lm_fail++;
    }

    for (i = 0; i < surf->numsurfedges; i++) {
        src_edge = bsp->edges + src_surfedge->edge;
        src_vert = bsp->vertices + src_edge->v[src_surfedge->vert];
        src_surfedge++;

        build_surface_vertex(surf, vbo, src_vert->point, color, scale,
                             mins, maxs);

        vbo += VERTEX_SIZE;
    }

finish_lm_extents:
    if (bsp->lm_decoupled) {
        surf->lm_scale[0] = 1.0f / VectorLength(surf->lm_axis[0]);
        surf->lm_scale[1] = 1.0f / VectorLength(surf->lm_axis[1]);
        return;
    }

    // calculate surface extents
    if (round_force_original_lm_bounds) {
        bmins[0] = round_bmins[0];
        bmins[1] = round_bmins[1];
        bmaxs[0] = round_bmaxs[0];
        bmaxs[1] = round_bmaxs[1];
    } else {
        bmins[0] = floor(mins[0] / 16);
        bmins[1] = floor(mins[1] / 16);
        bmaxs[0] = ceil(maxs[0] / 16);
        bmaxs[1] = ceil(maxs[1] / 16);
    }

    VectorScale(texinfo->axis[0], 1.0f / 16, surf->lm_axis[0]);
    VectorScale(texinfo->axis[1], 1.0f / 16, surf->lm_axis[1]);
    surf->lm_offset[0] = texinfo->offset[0] / 16 - bmins[0];
    surf->lm_offset[1] = texinfo->offset[1] / 16 - bmins[1];
    surf->lm_width  = bmaxs[0] - bmins[0] + 1;
    surf->lm_height = bmaxs[1] - bmins[1] + 1;
    surf->lm_scale[0] = 16;
    surf->lm_scale[1] = 16;

    for (i = 0; i < GL_FaceNumVerts(surf); i++) {
        vbo -= VERTEX_SIZE;
        vbo[6] -= bmins[0];
        vbo[7] -= bmins[1];
    }
}

// vertex lighting approximation
static void sample_surface_verts(mface_t *surf, vec_t *vbo)
{
    int     i;
    vec3_t  color;
    byte    *dst;

    if (surf->drawflags & SURF_COLOR_MASK)
        return;

    glr.lightpoint.surf = surf;

    for (i = 0; i < GL_FaceNumVerts(surf); i++) {
        glr.lightpoint.s = (int)vbo[6];
        glr.lightpoint.t = (int)vbo[7];

        GL_SampleLightPoint(color);
        adjust_color_f(color, color, lm.add, lm.modulate, lm.scale);

        dst = (byte *)(vbo + 3);
        dst[0] = (byte)color[0];
        dst[1] = (byte)color[1];
        dst[2] = (byte)color[2];
        dst[3] = 255;

        vbo += VERTEX_SIZE;
    }

    surf->statebits &= ~GLS_TEXTURE_REPLACE;
    surf->statebits |= GLS_SHADE_SMOOTH;
}

// normalizes and stores lightmap texture coordinates in vertices
static void normalize_surface_lmtc(const mface_t *surf, vec_t *vbo)
{
    float s, t, scale = 1.0f / lm.block_size;
    int i;

    s = surf->light_s + 0.5f;
    t = surf->light_t + 0.5f;

    for (i = 0; i < GL_FaceNumVerts(surf); i++) {
        vbo[6] += s;
        vbo[7] += t;
        vbo[6] *= scale;
        vbo[7] *= scale;

        vbo += VERTEX_SIZE;
    }
}

// validates and processes surface lightmap
static void build_surface_light(mface_t *surf, vec_t *vbo)
{
    const bsp_t *bsp = gl_static.world.cache;
    int smax, tmax, size, ofs;

    if (gl_fullbright->integer)
        return;

    if (!surf->lightmap)
        return;

    if (surf->drawflags & gl_static.nolm_mask)
        return;

    smax = surf->lm_width;
    tmax = surf->lm_height;

    // validate lightmap extents
    if (smax < 1 || tmax < 1 || smax > MAX_LIGHTMAP_EXTENTS || tmax > MAX_LIGHTMAP_EXTENTS) {
        Com_WPrintf("Bad lightmap extents: %d x %d\n", smax, tmax);
        surf->lightmap = NULL;  // don't use this lightmap
        return;
    }

    // validate lightmap bounds
    size = smax * tmax;
    ofs = surf->lightmap - bsp->lightmap;
    if (surf->numstyles * size * 3 > bsp->numlightmapbytes - ofs) {
        Com_WPrintf("Bad surface lightmap\n");
        surf->lightmap = NULL;  // don't use this lightmap
        return;
    }

    if (gl_vertexlight->integer) {
        sample_surface_verts(surf, vbo);
    } else {
        LM_BuildSurface(surf);
        normalize_surface_lmtc(surf, vbo);
    }
}

static void calc_surface_hash(mface_t *surf)
{
    uint32_t args[] = {
        surf->texinfo->image - r_images,
        surf->light_m ? surf->light_m - lm.lightmaps : 0,
        surf->statebits
    };
    struct mdfour md;
    uint8_t out[16];

    mdfour_begin(&md);
    mdfour_update(&md, (uint8_t *)args, sizeof(args));
    mdfour_result(&md, out);

    surf->hash = 0;
    for (int i = 0; i < 16; i++)
        surf->hash ^= out[i];
}

static bool create_surface_vbo(size_t size)
{
    GLuint buf = 0;

    if (!qglGenBuffers)
        return false;

#if USE_GLES
    if (size > 65536 * VERTEX_SIZE * sizeof(vec_t))
        return false;
#endif

#if USE_DEBUG
    if (gl_novbo->integer)
        return false;
#endif

    GL_ClearErrors();

    qglGenBuffers(1, &buf);
    GL_BindBuffer(GL_ARRAY_BUFFER, buf);
    qglBufferData(GL_ARRAY_BUFFER, size, NULL, GL_STATIC_DRAW);

    if (GL_ShowErrors("Failed to create world model VBO")) {
        GL_BindBuffer(GL_ARRAY_BUFFER, 0);
        qglDeleteBuffers(1, &buf);
        return false;
    }

    gl_static.world.vertices = NULL;
    gl_static.world.buffer = buf;
    return true;
}

static void upload_surface_vbo(int lastvert)
{
    size_t offset = lastvert * VERTEX_SIZE * sizeof(vec_t);
    size_t size = tess.numverts * VERTEX_SIZE * sizeof(vec_t);

    Com_DDDPrintf("%s: %zu bytes at %zu\n", __func__, size, offset);

    qglBufferSubData(GL_ARRAY_BUFFER, offset, size, tess.vertices);
    tess.numverts = 0;
}

static void check_multitexture(void)
{
    if (gl_vertexlight->integer)
        return;
    if (qglActiveTexture && (qglClientActiveTexture || gl_static.use_shaders))
        return;
    Com_WPrintf("OpenGL doesn't support multitexturing, forcing vertex lighting.\n");
    Cvar_Set("gl_vertexlight", "1");
}

static void upload_world_surfaces(void)
{
    const bsp_t *bsp = gl_static.world.cache;
    size_t size = gl_static.world.buffer_size;
    vec_t *vbo;
    mface_t *surf;
    int i, currvert, lastvert;

    // force vertex lighting if multitexture is not supported
    check_multitexture();

    /* Q2PRO-X P2G-A S1 — open the SP geo-deform build window before
     * any face is baked.  Snapshots cvar values + gate state; sets the
     * hot bool flag iff this build should produce deformed geometry.
     * Map name is taken from the BSP_Load'd cache (e.g. "maps/q2dm1.bsp")
     * — stable across reloads for the same map, suitable for seed
     * hashing. */
    Q2PX_SpGeoDeform_BeginBuild(bsp ? bsp->name : "");

    const bool subdivide_world = surface_geo_subdiv_enabled();
    const int geo_round_verts = geo_round_prepare(bsp);
    ensure_world_surface_buffer(world_surface_buffer_size(
        bsp, subdivide_world)
        + (size_t)geo_round_verts * VERTEX_SIZE * sizeof(vec_t));
    size = gl_static.world.buffer_size;

    // begin building lightmaps
    LM_BeginBuilding();

    if (!gl_static.world.vertices)
        GL_BindBuffer(GL_ARRAY_BUFFER, gl_static.world.buffer);

    /* Phase 2 review-tail R10 — reset water-classifier counters at
     * the start of each BSP build so cl_avfx_info reports per-map
     * stats, not cumulative across map loads. */
    avfx_classifier_water_accept = 0;
    avfx_classifier_water_reject = 0;

    currvert = 0;
    lastvert = 0;
    for (i = 0, surf = bsp->faces; i < bsp->numfaces; i++, surf++) {
        if (surf->drawflags & SURF_NODRAW)
            continue;

        int faceverts = subdivide_world
            ? surface_geo_subdiv_numverts(surf)
            : surf->numsurfedges;
        if (!subdivide_world)
            faceverts += geo_round_surface_extra_for_face(surf);
        Q_assert(surf->numsurfedges >= 3 && faceverts <= TESS_MAX_VERTICES);
        Q_assert(size >= faceverts * VERTEX_SIZE * sizeof(vbo[0]));

        if (gl_static.world.vertices) {
            vbo = gl_static.world.vertices + currvert * VERTEX_SIZE;
        } else {
            // upload VBO chunk if needed
            if (tess.numverts + faceverts > TESS_MAX_VERTICES) {
                upload_surface_vbo(lastvert);
                lastvert = currvert;
            }

            vbo = tess.vertices + tess.numverts * VERTEX_SIZE;
        }

        surf->light_m = NULL;   // start with no lightmap
        surf->firstvert = currvert;
        build_surface_poly(surf, vbo);
        build_surface_light(surf, vbo);

        calc_surface_hash(surf);

        int actual_faceverts = GL_FaceNumVerts(surf);
        Q_assert(actual_faceverts >= 3 && actual_faceverts <= faceverts);
        if (!gl_static.world.vertices)
            tess.numverts += actual_faceverts;
        size -= actual_faceverts * VERTEX_SIZE * sizeof(vbo[0]);
        currvert += actual_faceverts;
    }

    geo_round_emit(bsp, &currvert, &lastvert, &size);
    gl_static.world.numverts = currvert;

    // upload the last VBO chunk
    if (!gl_static.world.vertices)
        upload_surface_vbo(lastvert);

    /* Q2PRO-X 1.5 AVFX Surface Materials — rebuild the face-id sidecar aligned to
     * the final world vertex count. Fires here (not only GL_RebuildWorldSurfaces)
     * so the direct GL_RebuildLighting re-upload stays in sync. Zero work off. */
    { extern void R_AvfxSurfaceMaterials_WorldUploaded(void);
      R_AvfxSurfaceMaterials_WorldUploaded(); }

    // end building lightmaps
    LM_EndBuilding();

    gl_fullbright->modified = false;
    gl_vertexlight->modified = false;
    gl_lightmap_bits->modified = false;

    /* Q2PRO-X P2G-A S1 — close the geo-deform build window.  Resets
     * the hot bool flag so later draw-time work doesn't attempt to
     * call into the per-build snapshot. */
    Q2PX_SpGeoDeform_EndBuild();
}

/* Q2PRO-X P2G-A S1 — public wrapper around upload_world_surfaces() for
 * external rebuild triggers (currently: sp_geo_deform_apply, master /
 * preset cvar changed callbacks, GL_LoadWorld cache-hit shortcut).
 * Mirrors the lightweight rebuild precedent in GL_RebuildLighting().
 *
 * S1.2 hotfix 2026-05-19: `upload_world_surfaces()` →
 * `build_surface_light()` may dereference `glr.fd.lightstyles[...]`
 * via the `LIGHT_STYLE()` macro.  In the GL_LoadWorld non-cache-hit
 * path, line 1332 installs a single-element sentinel before the
 * bake and clears it after.  In `R_BeginRegistration` cache-hit
 * flow, `memset(&glr, 0, ...)` has just nulled this pointer, so a
 * direct call crashes (PO smoke `Bugs/58/2026-05-19 15_28_52`).
 *
 * Bracket the call with save / sentinel / restore so every caller
 * is safe regardless of frame-state initialization order. */
void GL_RebuildWorldSurfaces(void)
{
    if (!gl_static.world.cache)
        return;

    lightstyle_t *saved_lightstyles = glr.fd.lightstyles;
    lightstyle_t sentinel = { .white = 1 };
    glr.fd.lightstyles = &sentinel;

    upload_world_surfaces();

    glr.fd.lightstyles = saved_lightstyles;

    /* World render VBO was re-baked — WGL SP-Geo patch resources are stale. */
    Q2PX_BspTess_WorldChanged();
    /* The Black Hole staging holds the PREVIOUS map's sky; re-arm it so a map
     * change cannot survive as one frame of stale deep background. */
    R_AvfxBlackHole_WorldChanged();
}

void GL_AddGeoRoundFaces(void)
{
    if (!geo_round_faces || geo_round_face_count <= 0)
        return;

    for (int i = 0; i < geo_round_face_count; i++) {
        if (geo_round_faces[i].statebits & (GLS_BLEND_MASK | GLS_DEPTHMASK_FALSE))
            GL_AddAlphaFace(&geo_round_faces[i]);
        else
            GL_AddSolidFace(&geo_round_faces[i]);
    }
}

/* World appearance treats these geometry-rounding faces as architecture: they
 * are built from BSP faces and drawn through the same face path. */
bool GL_IsGeoRoundFace(const mface_t *face)
{
    return geo_round_faces && face >= geo_round_faces
        && face < geo_round_faces + geo_round_face_count;
}

static void set_world_size(const mnode_t *node)
{
    vec_t size;
    int i;

    for (i = 0, size = 0; i < 3; i++)
        size = max(size, node->maxs[i] - node->mins[i]);

    if (size > 4096)
        gl_static.world.size = 8192;
    else if (size > 2048)
        gl_static.world.size = 4096;
    else
        gl_static.world.size = 2048;
}

// called from the main loop whenever lighting parameters change
void GL_RebuildLighting(void)
{
    if (!gl_static.world.cache)
        return;

    // rebuild all surfaces if toggling lightmaps off/on
    if (gl_fullbright->modified || gl_vertexlight->modified) {
        /* Patch control points contain baked colours and lightmap UVs too.
         * The ordinary VBO may keep its size while every colour/UV changes. */
        Q2PX_BspTess_WorldChanged();
        upload_world_surfaces();
        return;
    }

    if (gl_fullbright->integer)
        return;

    // rebuild all surfaces if doing vertex lighting (and not fullbright)
    if (gl_vertexlight->integer || gl_lightmap_bits->modified) {
        Q2PX_BspTess_WorldChanged();
        upload_world_surfaces();
        return;
    }

    // rebuild all lightmaps
    LM_RebuildSurfaces();
}

void GL_FreeWorld(void)
{
    GL_InvalidateWorldLights();
    if (!gl_static.world.cache)
        return;

    /* Drop WGL SP-Geo patch resources before the world VBO they mirror dies. */
    Q2PX_BspTess_WorldChanged();
    /* The Black Hole staging holds the PREVIOUS map's sky; re-arm it so a map
     * change cannot survive as one frame of stale deep background. */
    R_AvfxBlackHole_WorldChanged();

    geo_round_clear();
    /* Q2PRO-X 1.5 AVFX Surface Materials — drop the map-keyed sidecar/metadata
     * before the world buffer + BSP they align to go away. */
    { extern void R_AvfxSurfaceMaterials_FreeWorldResources(void);
      R_AvfxSurfaceMaterials_FreeWorldResources(); }
    /* Q2PRO-X 1.5 AVFX Surface Volumes — the candidate lobes and their record
     * texture are keyed to THIS world; drop them with it so a later enable
     * rebuilds instead of drawing against a dead generation. */
    { extern void R_AvfxSurfaceVolumes_FreeWorldResources(void);
      R_AvfxSurfaceVolumes_FreeWorldResources(); }
    BSP_Free(gl_static.world.cache);
    Z_Free(gl_static.world.vertices);
    GL_DeleteBuffers(1, &gl_static.world.buffer);

    if (gls.currentva == VA_3D)
        gls.currentva = VA_NONE;

    memset(&gl_static.world, 0, sizeof(gl_static.world));
}

static const mnode_t *find_face_node(const bsp_t *bsp, const mface_t *face)
{
    const mnode_t *node;
    int i, left, right;

    left = 0;
    right = bsp->numnodes - 1;
    while (left <= right) {
        i = (left + right) / 2;
        node = &bsp->nodes[i];
        if (node->firstface + node->numfaces <= face)
            left = i + 1;
        else if (node->firstface > face)
            right = i - 1;
        else
            return node;
    }

    return NULL;
}

static bool is_removable_sky(const mface_t *face)
{
    return face->drawflags & SURF_SKY &&
        face->texinfo->c.flags & (SURF_LIGHT | SURF_NODRAW);
}

static void remove_fake_sky_faces(const bsp_t *bsp)
{
    const mleaf_t *leaf;
    const mnode_t *node;
    int i, j, k, count = 0;
    mface_t *face;

    // find CONTENTS_MIST leafs
    for (i = 1, leaf = bsp->leafs + i; i < bsp->numleafs; i++, leaf++) {
        if (!(leaf->contents[0] & CONTENTS_MIST))
            continue;

        // remove sky faces in this leaf
        for (j = 0; j < leaf->numleaffaces; j++) {
            face = leaf->firstleafface[j];
            if (!is_removable_sky(face))
                continue;

            face->drawflags = SURF_NODRAW;
            count++;

            // find node this face is on
            node = find_face_node(bsp, face);
            if (!node) {
                Com_DPrintf("Sky face node not found\n");
                continue;
            }

            // remove other sky faces on this node
            for (k = 0, face = node->firstface; k < node->numfaces; k++, face++) {
                if (is_removable_sky(face)) {
                    face->drawflags = SURF_NODRAW;
                    count++;
                }
            }
        }
    }

    if (count)
        Com_DPrintf("Removed %d fake sky faces\n", count);
}

void GL_LoadWorld(const char *name)
{
    char buffer[MAX_QPATH];
    size_t size;
    bsp_t *bsp;
    mtexinfo_t *info;
    mface_t *surf;
    int i, n64surfs, ret;

    if (!name || !*name)
        return;

    Q_concat(buffer, sizeof(buffer), "maps/", name, ".bsp");
    ret = BSP_Load(buffer, &bsp);
    if (!bsp)
        Com_Error(ERR_DROP, "%s: couldn't load %s: %s",
                  __func__, buffer, BSP_ErrorString(ret));

    // check if the required world model was already loaded
    if (gl_static.world.cache == bsp) {
        for (i = 0; i < bsp->numtexinfo; i++)
            bsp->texinfo[i].image->registration_sequence = r_registration_sequence;

        /* P3-tex reload fix 2026-06-08 — cached BSP reuse still starts a new
         * image registration sequence.  The world texinfo images above are
         * touched manually, but the liquid-swap forced fallback image (q2dm1:
         * no native lava texture, water->lava uses a canonical lava .wal) is
         * not part of texinfo and would be freed by R_EndRegistration while
         * s_liqswap_lava_img kept the old r_images slot.  Reset + eager touch
         * it on cache hits too, not just on full GL_LoadWorld reloads. */
        R_Q2ProX_LiquidSwapResetCache();
        R_Q2ProX_LiquidSwapPreloadArmedImages();

        for (i = 0; i < bsp->numnodes; i++)
            bsp->nodes[i].visframe = 0;

        for (i = 0; i < bsp->numleafs; i++)
            bsp->leafs[i].visframe = 0;

        Com_DPrintf("%s: reused old world model\n", __func__);
        bsp->refcount--;

        /* Q2PRO-X P2G-A S1.1 hotfix 2026-05-19 — when the cached BSP
         * is reused (e.g. `deathmatch 1; map q2dm1` after just having
         * been in SP on the same map), the world VBO from the last
         * bake still holds the deformed positions.  Re-run the
         * surface bake so the geo-deform gate is re-evaluated against
         * the current client state and the VBO returns to vanilla
         * (or stays vanilla) in MP / coop / demo.  Costs ~few ms per
         * cached map load; safe because gl_static.world.vertices /
         * .buffer are still allocated on the cache-hit path.
         *
         * S1.3 fix 2026-05-19: route through GL_RebuildWorldSurfaces()
         * — NOT direct upload_world_surfaces() — so the per-caller
         * lightstyles sentinel guard kicks in.  `R_BeginRegistration`
         * has just done `memset(&glr, 0, ...)` so `glr.fd.lightstyles
         * == NULL`; build_surface_light's `LIGHT_STYLE(i)` macro would
         * otherwise NULL-deref.  Caught by PO smoke
         * `Bugs/58/Q2PRO-X_CrashReport00.txt` after the S1.2 fix that
         * only protected the wrapper, not this direct call site. */
        GL_RebuildWorldSurfaces();
        return;
    }

    // free previous model, if any
    GL_FreeWorld();

    // delete occlusion queries
    GL_DeleteQueries();
    GL_InitQueries();

    gl_static.world.cache = bsp;

    /* P3-tex — drop any cached liquid-swap images from the previous map; the
     * old images are freed with the old world and a reused bsp allocation would
     * otherwise leave a dangling pointer (PO Bugs/67 deathmatch-reload). */
    R_Q2ProX_LiquidSwapResetCache();

    // calculate world size for far clip plane and sky box
    set_world_size(bsp->nodes);

    // register all texinfo
    for (i = 0, info = bsp->texinfo; i < bsp->numtexinfo; i++, info++) {
        if (info->c.flags & SURF_SKY) {
            if (!gl_static.use_cubemaps) {
                info->image = R_NOTEXTURE;
            } else if (Q_stristr(info->name, "env/sky")) {
                Q_concat(buffer, sizeof(buffer), "textures/", info->name, ".tga");
                info->image = IMG_Find(buffer, IT_SKY, IF_REPEAT | IF_CLASSIC_SKY);
            } else if (Q_stricmpn(info->name, CONST_STR_LEN("sky/")) == 0) {
                Q_concat(buffer, sizeof(buffer), info->name, ".tga");
                info->image = IMG_Find(buffer, IT_SKY, IF_CUBEMAP);
            } else {
                info->image = R_SKYTEXTURE;
            }
        } else if (info->c.flags & SURF_NODRAW && bsp->has_bspx) {
            info->image = R_NOTEXTURE;
        } else {
            imageflags_t flags = (info->c.flags & SURF_WARP) ? IF_TURBULENT : IF_NONE;
            Q_concat(buffer, sizeof(buffer), "textures/", info->name, ".wal");
            info->image = IMG_Find(buffer, IT_WALL, flags);
        }
    }

    /* P3-tex — SP liquid swap: eagerly resolve the lava/water swap image during
     * the registration phase when a swap is armed, so there is no first-draw
     * hitch and the resolved source is logged (developer) for diagnostics. */
    /* Preload on the raw TOGGLE, NOT the deathmatch/coop-gated helper:
     * `deathmatch` is LATCHED and its new value has not applied yet when
     * GL_LoadWorld runs on a reload, so gating the preload on it skips it
     * (PO Bugs/67: dm1->dm0 reload left the image to lazy-load at draw with a
     * wrong result).  The per-draw path keeps the full eligibility gate. */
    R_Q2ProX_LiquidSwapPreloadArmedImages();

    // setup drawflags, etc
    for (i = n64surfs = 0, surf = bsp->faces; i < bsp->numfaces; i++, surf++) {
        // hack surface flags into drawflags for faster access
        surf->drawflags |= surf->texinfo->c.flags & ~DSURF_PLANEBACK;

        // clear statebits from previous load
        surf->statebits = GLS_DEFAULT;

        // don't count sky surfaces unless using cubemaps
        if (surf->drawflags & SURF_SKY) {
            if (!gl_static.use_cubemaps) {
                surf->drawflags |= SURF_NODRAW; // simplify other code
                continue;
            }
            surf->drawflags &= ~SURF_NODRAW;
        }

        // ignore NODRAW bit in vanilla maps for compatibility
        if (surf->drawflags & SURF_NODRAW) {
            if (bsp->has_bspx)
                continue;
            surf->drawflags &= ~SURF_NODRAW;
        }

        if (surf->drawflags & (SURF_N64_UV | SURF_N64_SCROLL_X | SURF_N64_SCROLL_Y))
            n64surfs++;
    }

    // remove fake sky faces in vanilla maps
    if (!bsp->has_bspx && gl_static.use_cubemaps)
        remove_fake_sky_faces(bsp);

    // calculate vertex buffer size in bytes
    size = world_surface_buffer_size(bsp, Q2PX_SpGeoDeform_MaySubdivideWorld());

    // try VBO first, then allocate on heap
    if (create_surface_vbo(size)) {
        Com_DPrintf("%s: %zu bytes of vertex data as VBO\n", __func__, size);
    } else {
        gl_static.world.vertices = R_Malloc(size);
        Com_DPrintf("%s: %zu bytes of vertex data on heap\n", __func__, size);
    }
    gl_static.world.buffer_size = size;

    gl_static.nolm_mask = SURF_NOLM_MASK_DEFAULT;
    gl_static.use_bmodel_skies = gl_static.use_cubemaps && bsp->has_bspx;

    // only supported in BSPX and N64 maps because vanilla maps have broken
    // lightofs for liquids/alphas. legacy renderer doesn't support lightmapped
    // liquids too.
    if ((bsp->has_bspx || n64surfs > 100) && gl_static.use_shaders)
        gl_static.nolm_mask = SURF_NOLM_MASK_REMASTER;

    glr.fd.lightstyles = &(lightstyle_t){ 1 };

    // post process all surfaces
    upload_world_surfaces();

    glr.fd.lightstyles = NULL;

    /* PO Bugs/2 2026-08-07 — the Black Hole caps probe ran only from
     * GL_FreeWorld / GL_RebuildWorldSurfaces, and GL_FreeWorld early-returns
     * when there is NO previous world.  So on the FIRST map load of a session
     * with the black hole OFF, caps stayed UNPROBED (the prewarm path is
     * gated on the master), and enabling the black hole at runtime was
     * refused every frame with `caps_unprobed` until a map reload finally
     * went through GL_FreeWorld.  Every world LOAD is a load-time boundary,
     * so probe here as well — after the new world exists. */
    R_AvfxBlackHole_WorldChanged();

    GL_ShowErrors(__func__);
}
