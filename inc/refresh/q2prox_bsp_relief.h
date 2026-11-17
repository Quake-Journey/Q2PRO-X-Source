/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

/*
 * q2prox_bsp_relief.h - the single canonical solid-relief displacement contract
 * shared by the ordinary world tessellation-evaluation shader (GLSL TES in
 * shader.c `write_bsp_tess_eval`) and the CPU conformance evaluator used by AVFX
 * snow to sit on the exact same displaced surface (q2prox_bsp_tess.c
 * `Q2PX_BspTess_SampleSolidFace` / `Q2PX_BspTess_EmitConformMesh`).
 *
 * The numeric constants and the value-noise / relief / perimeter equations here
 * are the exact literal mirror of the GLSL in shader.c.  A static guard
 * (tools/check_avfx_tessellated_snow_conformance.py) parses the literals out of
 * both this header and shader.c and fails on any drift, so the CPU snow surface
 * can never silently diverge from the GPU world surface.
 *
 * All math is single-precision to mirror the GLSL `float` pipeline: `fract`,
 * `floor`, `mix` and `smoothstep` are reproduced exactly (mix(a,b,t)=a+(b-a)*t,
 * smoothstep = clamp((x-e0)/(e1-e0))^2*(3-2t)).
 */

#pragma once

#include <math.h>

/* --- GLSL-mirror scalar helpers (float only) --- */

static inline float q2px_relief_fract(float x)
{
    return x - floorf(x);
}

static inline float q2px_relief_mix(float a, float b, float t)
{
    return a + (b - a) * t;
}

static inline float q2px_relief_smoothstep(float e0, float e1, float x)
{
    float d = e1 - e0;
    float t = (d != 0.0f) ? (x - e0) / d : 0.0f;
    if (t < 0.0f) t = 0.0f;
    else if (t > 1.0f) t = 1.0f;
    return t * t * (3.0f - 2.0f * t);
}

/* Mirror of GLSL q2px_hash31(vec3). */
static inline float q2px_relief_hash31(float px, float py, float pz)
{
    float p0 = q2px_relief_fract(px * 0.1031f);
    float p1 = q2px_relief_fract(py * 0.1031f);
    float p2 = q2px_relief_fract(pz * 0.1031f);
    /* p += dot(p, p.yzx + 33.33) */
    float d = p0 * (p1 + 33.33f) + p1 * (p2 + 33.33f) + p2 * (p0 + 33.33f);
    p0 += d; p1 += d; p2 += d;
    return q2px_relief_fract((p0 + p1) * p2);
}

/* Mirror of GLSL q2px_value_noise(vec3) — trilinear value noise. */
static inline float q2px_relief_value_noise(float px, float py, float pz)
{
    float ix = floorf(px), iy = floorf(py), iz = floorf(pz);
    float fx = px - ix, fy = py - iy, fz = pz - iz;
    fx = fx * fx * (3.0f - 2.0f * fx);
    fy = fy * fy * (3.0f - 2.0f * fy);
    fz = fz * fz * (3.0f - 2.0f * fz);
    float n000 = q2px_relief_hash31(ix + 0.0f, iy + 0.0f, iz + 0.0f);
    float n100 = q2px_relief_hash31(ix + 1.0f, iy + 0.0f, iz + 0.0f);
    float n010 = q2px_relief_hash31(ix + 0.0f, iy + 1.0f, iz + 0.0f);
    float n110 = q2px_relief_hash31(ix + 1.0f, iy + 1.0f, iz + 0.0f);
    float n001 = q2px_relief_hash31(ix + 0.0f, iy + 0.0f, iz + 1.0f);
    float n101 = q2px_relief_hash31(ix + 1.0f, iy + 0.0f, iz + 1.0f);
    float n011 = q2px_relief_hash31(ix + 0.0f, iy + 1.0f, iz + 1.0f);
    float n111 = q2px_relief_hash31(ix + 1.0f, iy + 1.0f, iz + 1.0f);
    float nx00 = q2px_relief_mix(n000, n100, fx);
    float nx10 = q2px_relief_mix(n010, n110, fx);
    float nx01 = q2px_relief_mix(n001, n101, fx);
    float nx11 = q2px_relief_mix(n011, n111, fx);
    return q2px_relief_mix(q2px_relief_mix(nx00, nx10, fy),
                           q2px_relief_mix(nx01, nx11, fy), fz);
}

/*
 * Mirror of GLSL q2px_detail_height(vec3) with the shape params passed in.
 *   smoothing    = u_bsp_tess_shape_params.x (0..1, Q2PX_BspTess_Smoothing)
 *   radius       = u_bsp_tess_shape_params.y (world units, Q2PX_BspTess_Radius)
 *   detail_scale = u_bsp_tess_shape_params.z (Q2PX_BspTess_DetailScale)
 * Returns the outward detail height in world units BEFORE the perimeter weight.
 */
static inline float q2px_relief_detail_height(const float p[3],
                                              float smoothing, float radius,
                                              float detail_scale)
{
    float scale = (detail_scale > 8.0f) ? detail_scale : 8.0f;
    float n0 = q2px_relief_value_noise(p[0] / scale, p[1] / scale, p[2] / scale);
    float s1 = scale * 0.43f;
    float n1 = q2px_relief_value_noise(p[0] / s1 + 17.1f,
                                       p[1] / s1 + 9.2f,
                                       p[2] / s1 + 3.7f);
    float s2 = scale * 0.19f;
    float n2 = q2px_relief_value_noise(p[0] / s2 + 4.3f,
                                       p[1] / s2 + 21.7f,
                                       p[2] / s2 + 11.4f);
    float relief = q2px_relief_smoothstep(0.20f, 0.82f,
                                          n0 * 0.58f + n1 * 0.29f + n2 * 0.13f);
    float sm = (smoothing < 0.0f) ? 0.0f : (smoothing > 1.0f ? 1.0f : smoothing);
    float r  = (radius > 0.0f) ? radius : 0.0f;
    return relief * sm * r;
}

/* Projection differential shared by the current-view CPU conformance and TES.
 * Matrix is column-major, viewport stores inverse width/height. */
static inline float q2px_relief_pixel_density(const float p[3],
                                               const float m[16],
                                               const float inv_viewport[2])
{
    float c[4];
    for (int r = 0; r < 4; r++)
        c[r] = m[r] * p[0] + m[4+r] * p[1] + m[8+r] * p[2] + m[12+r];
    if (c[3] <= 0.001f) return 65536.0f;
    const float px = 0.5f / fmaxf(inv_viewport[0], 1.0f / 16384.0f);
    const float py = 0.5f / fmaxf(inv_viewport[1], 1.0f / 16384.0f);
    float density = 0.0f;
    for (int k = 0; k < 3; k++) {
        float x = (m[k*4] * c[3] - c[0] * m[k*4+3]) / (c[3]*c[3]) * px;
        float y = (m[k*4+1] * c[3] - c[1] * m[k*4+3]) / (c[3]*c[3]) * py;
        density = fmaxf(density, sqrtf(x*x + y*y));
    }
    return density;
}

static inline float q2px_relief_detail_height_filtered(const float p[3],
    float smoothing, float radius, float detail_scale, float pixels_per_wu)
{
    float scale = fmaxf(detail_scale, 8.0f);
    if (scale * 0.19f * pixels_per_wu >= 6.0f)
        return q2px_relief_detail_height(p, smoothing, radius, detail_scale);
    float w0 = q2px_relief_smoothstep(2.0f, 6.0f, scale * pixels_per_wu);
    float w1 = q2px_relief_smoothstep(2.0f, 6.0f, scale * 0.43f * pixels_per_wu);
    float w2 = q2px_relief_smoothstep(2.0f, 6.0f, scale * 0.19f * pixels_per_wu);
    float n0 = 0.5f, n1 = 0.5f, n2 = 0.5f;
    if (w0 > 0.0f)
        n0 = q2px_relief_mix(0.5f, q2px_relief_value_noise(
            p[0]/scale, p[1]/scale, p[2]/scale), w0);
    float s1 = scale * 0.43f, s2 = scale * 0.19f;
    if (w1 > 0.0f)
        n1 = q2px_relief_mix(0.5f, q2px_relief_value_noise(
            p[0]/s1+17.1f, p[1]/s1+9.2f, p[2]/s1+3.7f), w1);
    if (w2 > 0.0f)
        n2 = q2px_relief_mix(0.5f, q2px_relief_value_noise(
            p[0]/s2+4.3f, p[1]/s2+21.7f, p[2]/s2+11.4f), w2);
    return q2px_relief_smoothstep(0.20f, 0.82f,
        n0*0.58f+n1*0.29f+n2*0.13f)
        * fminf(fmaxf(smoothing, 0.0f), 1.0f) * fmaxf(radius, 0.0f);
}

/*
 * Mirror of GLSL q2px_perimeter_weight(vec3 bc, p0, p1, p2, fixed_edges,
 * guard_width).  bc are the barycentric coords of the sample; fixed_edges[i] is
 * 1 when the triangle edge opposite CP i is an original BSP perimeter edge whose
 * displacement must fade to zero over the world-unit edge guard.
 */
static inline float q2px_relief_perimeter_weight(const float bc[3],
                                                 const float p0[3],
                                                 const float p1[3],
                                                 const float p2[3],
                                                 const float fixed_edges[3],
                                                 float guard_width)
{
    float e1[3] = { p1[0] - p0[0], p1[1] - p0[1], p1[2] - p0[2] };
    float e2[3] = { p2[0] - p0[0], p2[1] - p0[1], p2[2] - p0[2] };
    float cx = e1[1] * e2[2] - e1[2] * e2[1];
    float cy = e1[2] * e2[0] - e1[0] * e2[2];
    float cz = e1[0] * e2[1] - e1[1] * e2[0];
    float area2 = sqrtf(cx * cx + cy * cy + cz * cz);

    float d0x = p2[0] - p1[0], d0y = p2[1] - p1[1], d0z = p2[2] - p1[2];
    float d1x = p0[0] - p2[0], d1y = p0[1] - p2[1], d1z = p0[2] - p2[2];
    float d2x = p1[0] - p0[0], d2y = p1[1] - p0[1], d2z = p1[2] - p0[2];
    float l0 = sqrtf(d0x * d0x + d0y * d0y + d0z * d0z);
    float l1 = sqrtf(d1x * d1x + d1y * d1y + d1z * d1z);
    float l2 = sqrtf(d2x * d2x + d2y * d2y + d2z * d2z);
    if (l0 < 1e-5f) l0 = 1e-5f;
    if (l1 < 1e-5f) l1 = 1e-5f;
    if (l2 < 1e-5f) l2 = 1e-5f;

    float gw = (guard_width > 0.5f) ? guard_width : 0.5f;
    float f0 = q2px_relief_smoothstep(0.0f, gw, bc[0] * (area2 / l0));
    float f1 = q2px_relief_smoothstep(0.0f, gw, bc[1] * (area2 / l1));
    float f2 = q2px_relief_smoothstep(0.0f, gw, bc[2] * (area2 / l2));
    return q2px_relief_mix(1.0f, f0, fixed_edges[0])
         * q2px_relief_mix(1.0f, f1, fixed_edges[1])
         * q2px_relief_mix(1.0f, f2, fixed_edges[2]);
}

/* Union-aware successor used by current BSP tessellation.  boundary_distance
 * is baked from the complete coplanar face union at map load, so internal face
 * splits and T junctions cannot become independent displacement ramps. */
static inline float q2px_relief_boundary_weight(float boundary_distance,
                                                float guard_width)
{
    if (!isfinite(boundary_distance) || boundary_distance >= 1.0e20f)
        return 1.0f;
    return q2px_relief_smoothstep(0.0f,
                                  guard_width > 0.5f ? guard_width : 0.5f,
                                  boundary_distance > 0.0f
                                      ? boundary_distance : 0.0f);
}

/* CPU twin of the TES attachment envelope.  Snow/conformance consumers must
 * follow the final visible BSP relief, including the flat outer attachment
 * strip which prevents the first noisy triangle row becoming an edge-on flap. */
static inline float q2px_relief_generic_envelope(float height,
                                                 float boundary_distance,
                                                 float guard_width,
                                                 float sample_wu,
                                                 float max_height)
{
    float weighted = height * q2px_relief_boundary_weight(
        boundary_distance, guard_width);
    if (!isfinite(boundary_distance) || boundary_distance >= 1.0e20f)
        return weighted;
    float settle = fmaxf(sample_wu * 2.0f,
                         fminf(max_height * 0.25f, 8.0f));
    float feather = fmaxf(sample_wu * 2.0f, 1.0f);
    return weighted * q2px_relief_smoothstep(
        settle, settle + feather,
        boundary_distance > 0.0f ? boundary_distance : 0.0f);
}
