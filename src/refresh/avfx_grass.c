/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

/*
 * Q2PRO-X 1.5 Surface Objects / GRASS 2026-07-11 — refresh-side (OpenGL)
 * instanced blade-cluster renderer.
 *
 * Faithful peer of the AVFX stars pass (raw named program, dedicated VAO,
 * manual state restore, Family-B binary cache) and the AVFX snow-instanced
 * path (per-frame orphan + subdata dynamic instance VBO, per-instance vertex
 * attribute divisors set once).
 *
 * Data contract (implemented by the client, DO NOT change it): each frame the
 * client fills glr.fd.avfx_grass / num_avfx_grass with r_avfx_grass_t records
 * (inc/refresh/refresh.h).  The record field order IS the GL per-instance
 * attribute layout: five 16-byte vec4 lanes at byte offsets 0/16/32/48/64
 * (80 bytes).  axis_v is derived in the VS as normalize(cross(normal, axis_u)).
 *
 * The instance array is uploaded STRAIGHT from glr.fd.avfx_grass into the
 * dynamic instance VBO (no host repack), and every blade cluster in the frame
 * is drawn with ONE glDrawElementsInstanced call.
 */

#include "gl.h"
#include "avfx_object_shadows.h"
#include "avfx_grass.h"
#include "../client/avfx.h"   /* CL_AVFX_GrassPrewarmWanted (mirrors main.c:25) */

/* Per-vertex mesh attribute location (dedicated VAO, isolated from engine VA).
 * The five per-instance vec4 lanes use VERT_ATTR_INST_GRASS_L0..L4 (= 9..13),
 * defined in gl.h.  Divisor=1 is set once when the VAO is configured. */
#define GRASS_ATTR_BLADE   0

/* One-shot post-draw program-binary persistence threshold (microseconds),
 * inherited from the snow-material S-MAT-A reference (avfx_snow_material_c4,
 * gated on _mp_loop_us > 150000): if the FIRST real production draw stalls this
 * long the ANGLE-D3D11 pixel-executable variant for this FBO output layout was
 * just compiled during the draw, so persist the binary once to warm the next
 * launch.  Never fires on a warm-cache (from_binary) launch. */
#define GRASS_VARIANT_SAVE_US   150000u

/* Initial dynamic instance VBO capacity, in records (grows by doubling). */
#define GRASS_INST_INITIAL_RECORDS   8192

/* ===================================================================== */
/* GLSL — inline named program source (Family-B cache id "avfx_grass_pass"). */
/* The compile helper prepends the version + ES precision header, so the bodies
 * carry no #version / precision lines (mirrors shader.c's uber-shader header;
 * ES gets `precision highp float; precision highp int;`, desktop gets 330 core).
 * There are NO int/uint uniforms shared across stages, so the ANGLE highp-int
 * link hazard does not apply; the ES header still declares highp int for safety. */

static const char grass_pass_vs[] = OBJECT_SHADOW_VS
    "in vec4 a_blade;\n"   /* side_norm, height_t, blade_rot, cluster radial */
    "in vec4 a_l0;\n"      /* origin.xyz, height */
    "in vec4 a_l1;\n"      /* normal.xyz, width */
    "in vec4 a_l2;\n"      /* axis_u.xyz, wind_phase */
    "in vec4 a_l3;\n"      /* light_rgb.xyz, safe cluster radius */
    "in vec4 a_l4;\n"      /* interact_dir.xy, interact_amount, lod */
    "uniform mat4  u_proj;\n"
    "uniform mat4  u_view;\n"
    "uniform float u_time;\n"
    "uniform vec4  u_wind;\n"   /* angle_rad, strength, speed, turbulence */
    "uniform float u_lift;\n"   /* tiny normal lift (world units, anti z-fight) */
    "uniform float u_bend;\n"   /* global bend scale */
    "uniform vec2  u_viewport;\n"/* scene pixels for projected-width AA */
    "uniform vec2  u_jitter_px;\n"/* fixed sub-pixel SSAA sample offset */
    "uniform vec2  u_width_floor;\n"/* min half-width in px, max world-width scale */
    "uniform vec3  u_cam_pos;\n"
    "uniform vec2  u_cover_range;\n"/* world distance: begin/end far coverage */
    "uniform float u_pass_mode;\n"  /* 0 coverage, 1 opaque core, 2 AA fringe */
    "uniform float u_aa_level;\n"   /* 0 off, 1=2x ... 7=8x analytic filter */
    "uniform float u_color_var;\n"
    "uniform vec4  u_grass_celestial;\n"
    "uniform vec4  u_grass_light_p0;\n"/* master, static strength, minimum, local lift */
    "uniform vec4  u_grass_light_p1;\n"/* flashlight, lightning, dlight, dlight color */
    "uniform vec4  u_grass_light_p2;\n"/* emissive, emissive color, reserved */
    "uniform vec4  u_ll_origins[8];\n"
    "uniform vec4  u_ll_strength[8];\n"
    "uniform vec4  u_ll_meta;\n"
    "uniform vec4  u_dl_origins[16];\n"
    "uniform vec4  u_dl_colors[16];\n"
    "uniform vec4  u_dl_meta;\n"
    "uniform vec4  u_fl_origin_range;\n"
    "uniform vec4  u_fl_dir_cone;\n"
    "uniform vec4  u_fl_color_intensity;\n"
    "uniform vec4  u_fl_softness;\n"
    "uniform vec4  u_em_map_origins[32];\n"
    "uniform vec4  u_em_map_colors[32];\n"
    "uniform vec4  u_em_map_meta;\n"
    "uniform vec4  u_em_spawn_origins[16];\n"
    "uniform vec4  u_em_spawn_colors[16];\n"
    "uniform vec4  u_em_spawn_meta;\n"
    "out vec3  v_light;\n"
    "out float v_height_t;\n"
    "out float v_jitter;\n"
    "out float v_lod;\n"
    "out float v_edge;\n"
    "out float v_rep_alpha;\n"
    "out float v_cover;\n"
    "out vec3  v_world_pos;\n"
    "void main() {\n"
    "    vec3  origin = a_l0.xyz;\n"
    "    float height = a_l0.w;\n"
    "    vec3  n      = normalize(a_l1.xyz);\n"
    "    float width  = a_l1.w;\n"
    "    vec3  uaxis  = normalize(a_l2.xyz);\n"
    "    float wphase = a_l2.w;\n"
    "    vec3  vaxis  = normalize(cross(n, uaxis));\n"   /* derived tangent */
    "    bool  cover  = a_blade.z < -9.0;\n"
    "    float side_n = a_blade.x;\n"
    "    float ht     = cover ? 0.0 : a_blade.y;\n"
    "    float brot   = cover ? 0.0 : a_blade.z;\n"
    /* per-instance LOD tier (0..3) drives a subtle height/colour fade only. */
    "    float lodf   = clamp(floor(a_l4.w + 0.001), 0.0, 3.0) / 3.0;\n"
    "    float blade_rand = fract((brot + 1.2345) * 0.7548777 + wphase * 0.1591549);\n"
    "    float eff_h  = height * mix(0.90, 1.0, lodf) * mix(0.86, 1.10, blade_rand);\n"
    /* Spread cards inside the CPU-proven safe radius.  Rotation by the stable
     * per-instance phase prevents a repeated compass-grid silhouette. */
    "    float offang = brot * 1.618034 + wphase;\n"
    "    vec3 offdir = uaxis * cos(offang) + vaxis * sin(offang);\n"
    "    if (!cover) origin += offdir * (a_blade.w * abs(a_l3.w));\n"
    /* this blade's width axis within the cluster (rotate u->v by brot around n). */
    "    vec3 wdir = uaxis * cos(brot) + vaxis * sin(brot);\n"
    /* Measure the authored blade width before wind or AA enlargement. */
    "    vec3 sample_center = origin + n * (u_lift + eff_h * 0.5);\n"
    "    vec4 sc = u_proj * (u_view * vec4(sample_center, 1.0));\n"
    "    vec4 seu = u_proj * (u_view * vec4(sample_center + uaxis * (width * 0.5), 1.0));\n"
    "    vec4 sev = u_proj * (u_view * vec4(sample_center + vaxis * (width * 0.5), 1.0));\n"
    "    vec2 sndc = sc.xy / max(abs(sc.w), 0.0001);\n"
    "    vec2 du = (seu.xy / max(abs(seu.w), 0.0001) - sndc) * (0.5 * u_viewport);\n"
    "    vec2 dv = (sev.xy / max(abs(sev.w), 0.0001) - sndc) * (0.5 * u_viewport);\n"
    "    float authored_half_px = sqrt(0.5 * (dot(du, du) + dot(dv, dv)));\n"
    "    float card_rep = smoothstep(0.45, 1.35, authored_half_px);\n"
    "    float far_gate = smoothstep(u_cover_range.x, u_cover_range.y,\n"
    "                                length(sample_center - u_cam_pos));\n"
    "    float cover_weight = far_gate * (1.0 - card_rep);\n"
    /* vertical rise along the surface normal. */
    "    vec3 up = n * (ht * eff_h);\n"
    /* wind sway: leans downwind + oscillates; per-instance wind_phase decorrelates. */
    "    vec3 wind_world = vec3(cos(u_wind.x), sin(u_wind.x), 0.0);\n"
    "    float sway = u_wind.y * (0.55 + 0.45 * sin(u_time * u_wind.z + wphase));\n"
    "    sway += u_wind.y * u_wind.w * 0.35 * sin(u_time * u_wind.z * 2.7 + wphase * 3.1 + 1.3);\n"
    "    vec3 bend_world = wind_world * sway;\n"
    /* interaction: client packs the resolved world-xy bend direction + amount. */
    "    bend_world += vec3(a_l4.xy, 0.0) * a_l4.z;\n"
    /* keep the combined bend in the surface tangent plane so the blade never
     * flips below the surface; height-weight (ht*ht) so the root stays planted. */
    "    bend_world -= n * dot(bend_world, n);\n"
    "    vec3 bend = bend_world * (ht * ht) * eff_h * u_bend;\n"
    "    vec3 center = origin + n * u_lift + up + bend;\n"
    "    if (cover) {\n"
    "        float extent = max(abs(a_l3.w) * 1.22, width * 0.5);\n"
    "        vec3 world = origin + n * (u_lift * 0.35)\n"
    "                   + uaxis * (a_blade.x * extent)\n"
    "                   + vaxis * (a_blade.y * extent);\n"
    "        gl_Position = u_proj * (u_view * vec4(world, 1.0));\n"
    "        gl_Position.xy += (2.0 * u_jitter_px / u_viewport) * gl_Position.w;\n"
    "        v_light = a_l3.xyz;\n"
    "        v_height_t = 0.45;\n"
    "        v_jitter = (blade_rand * 2.0 - 1.0) * u_color_var;\n"
    "        v_lod = lodf;\n"
    "        v_edge = 0.0;\n"
    "        v_rep_alpha = a_l3.w > 0.05 ? cover_weight * 0.92 : 0.0;\n"
    "        v_cover = 1.0;\n"
    "        v_world_pos = world;\n"
    "        return;\n"
    "    }\n"
    /* Replace the old camera-distance multiplier with a projected-pixel floor.
     * It changes width only while the authored blade is sub-pixel, so moving
     * the camera cannot make thin cards repeatedly vanish and reappear. */
    "    vec4 cc = u_proj * (u_view * vec4(center, 1.0));\n"
    "    vec4 ec = u_proj * (u_view * vec4(center + wdir * (width * 0.5), 1.0));\n"
    "    vec2 cndc = cc.xy / max(abs(cc.w), 0.0001);\n"
    "    vec2 endc = ec.xy / max(abs(ec.w), 0.0001);\n"
    "    float half_px = length((endc - cndc) * (0.5 * u_viewport));\n"
    "    float width_scale = clamp(u_width_floor.x / max(half_px, 0.01), 1.0, u_width_floor.y);\n"
    "    float fringe_scale = 1.0;\n"
    "    if (u_pass_mode > 1.5) {\n"
    "        float rendered_half_px = max(half_px * width_scale, 0.01);\n"
    "        float fringe_px = 1.5;\n"
    "        fringe_scale += fringe_px / rendered_half_px;\n"
    "    }\n"
    "    float profile = mix(0.50, 0.22, ht);\n"
    "    vec3 lateral = wdir * (side_n * profile * width * width_scale * fringe_scale);\n"
    "    vec3 world = center + lateral;\n"
    "    if(u_object_shadow>0.0) world=object_shadow_project(world,origin,n);\n"
    "    gl_Position = u_proj * (u_view * vec4(world, 1.0));\n"
    "    if(u_object_shadow>0.0) v_object_shadow_clip=gl_Position.zw;\n"
    "    gl_Position.xy += (2.0 * u_jitter_px / u_viewport) * gl_Position.w;\n"
    "    v_light    = a_l3.xyz;\n"
    "    v_height_t = ht;\n"
    "    v_jitter   = (blade_rand * 2.0 - 1.0) * u_color_var;\n"
    "    v_lod      = lodf;\n"
    "    v_edge     = side_n * fringe_scale;\n"
    /* Coverage is an anti-moire underlay, never a replacement.  Real Ultra
     * cards remain fully present so projection/FOV cannot create bald cells. */
    "    v_rep_alpha = 1.0;\n"
    "    v_cover     = 0.0;\n"
    "    v_world_pos = world;\n"
    "    if(u_object_flashlight>0.0) gl_Position=u_object_flash_vp*vec4(world,1);\n"
    "}\n";

static const char grass_pass_fs[] = OBJECT_SHADOW_FS
    "in vec3  v_light;\n"
    "in float v_height_t;\n"
    "in float v_jitter;\n"
    "in float v_lod;\n"
    "in float v_edge;\n"
    "in float v_rep_alpha;\n"
    "in float v_cover;\n"
    "in vec3  v_world_pos;\n"
    "uniform vec4  u_base_color;\n"   /* grass albedo rgb (w unused) */
    "uniform vec4  u_fog_color;\n"    /* fog rgb + density in .a (engine u_fog_color) */
    "uniform float u_fog_on;\n"       /* 1 = apply GLS_FOG_GLOBAL-style fog */
    "uniform float u_pass_mode;\n"    /* 0 coverage, 1 opaque core, 2 AA fringe */
    "uniform float u_aa_level;\n"     /* 0 off, 1=2x ... 7=8x analytic filter */
    "uniform vec4  u_grass_celestial;\n"
    "uniform vec4  u_grass_light_p0;\n"
    "uniform vec4  u_grass_light_p1;\n"
    "uniform vec4  u_grass_light_p2;\n"
    "uniform vec4  u_ll_origins[8];\n"
    "uniform vec4  u_ll_strength[8];\n"
    "uniform vec4  u_ll_meta;\n"
    "uniform vec4  u_dl_origins[16];\n"
    "uniform vec4  u_dl_colors[16];\n"
    "uniform vec4  u_dl_meta;\n"
    "uniform vec4  u_fl_origin_range;\n"
    "uniform vec4  u_fl_dir_cone;\n"
    "uniform vec4  u_fl_color_intensity;\n"
    "uniform vec4  u_fl_softness;\n"
    "uniform vec4  u_em_map_origins[32];\n"
    "uniform vec4  u_em_map_colors[32];\n"
    "uniform vec4  u_em_map_meta;\n"
    "uniform vec4  u_em_spawn_origins[16];\n"
    "uniform vec4  u_em_spawn_colors[16];\n"
    "uniform vec4  u_em_spawn_meta;\n"
    "layout(location = 0) out vec4 o_color;\n"
    "float light_fade(vec3 p, vec4 origin_radius, float softness) {\n"
    "    float radius = max(origin_radius.w, 1.0);\n"
    "    float dist = distance(p, origin_radius.xyz);\n"
    "    if (dist >= radius) return 0.0;\n"
    "    float t = clamp(1.0 - dist / radius, 0.0, 1.0);\n"
    "    float shaped = pow(t, 1.0 / max(softness, 0.001));\n"
    "    return shaped * shaped * (3.0 - 2.0 * shaped);\n"
    "}\n"
    "float lightning_boost(vec3 p) {\n"
    "    int count = int(u_ll_meta.x + 0.5);\n"
    "    float best = 0.0;\n"
    "    for (int i = 0; i < 8; ++i) {\n"
    "        if (i >= count) break;\n"
    "        if (u_ll_strength[i].y < 0.5) continue;\n"
    "        float f = light_fade(p, u_ll_origins[i], 1.0 / max(u_ll_meta.y, 0.001));\n"
    "        best = max(best, f * u_ll_strength[i].x);\n"
    "    }\n"
    "    return clamp(best, 0.0, 1.0);\n"
    "}\n"
    "float flashlight_boost(vec3 p) {\n"
    "    float intensity = u_fl_color_intensity.a;\n"
    "    if (intensity <= 0.001) return 0.0;\n"
    "    vec3 delta = p - u_fl_origin_range.xyz;\n"
    "    float dist = length(delta);\n"
    "    float range = max(u_fl_origin_range.w, 1.0);\n"
    "    if (dist >= range || dist < 0.001) return 0.0;\n"
    "    float d = dot(delta / dist, u_fl_dir_cone.xyz);\n"
    "    float outer = u_fl_dir_cone.w;\n"
    "    if (d <= outer) return 0.0;\n"
    "    float softness = clamp(u_fl_softness.x, 0.0, 1.0);\n"
    "    float inner = outer + (1.0 - outer) * (1.0 - softness);\n"
    "    float angular = d >= inner ? 1.0 : smoothstep(outer, inner, d);\n"
    "    float radial = 1.0 - dist / range;\n"
    "    return clamp(intensity * angular * radial * radial, 0.0, 1.0);\n"
    "}\n"
    "vec4 dlight_sample(vec3 p) {\n"
    "    int count = int(u_dl_meta.x + 0.5);\n"
    "    float strength = clamp(u_dl_meta.z, 0.0, 2.0);\n"
    "    vec3 tint = vec3(0.0); float best = 0.0;\n"
    "    for (int i = 0; i < 16; ++i) {\n"
    "        if (i >= count) break;\n"
    "        if (u_dl_colors[i].a <= 0.001) continue;\n"
    "        float f = light_fade(p, u_dl_origins[i], u_dl_meta.y) * strength;\n"
    "        best = max(best, f); tint += u_dl_colors[i].rgb * f;\n"
    "    }\n"
    "    return vec4(tint, clamp(best, 0.0, 1.0));\n"
    "}\n"
    "vec4 emissive_sample(vec3 p) {\n"
    "    vec3 tint = vec3(0.0); float best = 0.0;\n"
    "    int mc = min(int(u_em_map_meta.x + 0.5), 32);\n"
    "    for (int i = 0; i < 32; ++i) {\n"
    "        if (i >= mc) break; if (u_em_map_colors[i].a <= 0.001) continue;\n"
    "        float f = light_fade(p, u_em_map_origins[i], u_em_map_meta.y) * u_em_map_meta.z;\n"
    "        best = max(best, f); tint += u_em_map_colors[i].rgb * f;\n"
    "    }\n"
    "    int sc = min(int(u_em_spawn_meta.x + 0.5), 16);\n"
    "    for (int i = 0; i < 16; ++i) {\n"
    "        if (i >= sc) break; if (u_em_spawn_colors[i].a <= 0.001) continue;\n"
    "        float f = light_fade(p, u_em_spawn_origins[i], u_em_spawn_meta.y) * u_em_spawn_meta.z;\n"
    "        best = max(best, f); tint += u_em_spawn_colors[i].rgb * f;\n"
    "    }\n"
    "    return vec4(tint, clamp(best, 0.0, 1.0));\n"
    "}\n"
    "void main() {\n"
    "    if(u_object_flashlight>0.0) {\n"
    "        if(v_cover>0.5) discard;\n"
    "        o_color=object_flashlight_depth(v_world_pos);return;\n"
    "    }\n"
    "    if(u_object_shadow>0.0) {\n"
    "        if(v_cover>0.5 || !object_shadow_receiver()) discard;\n"
    "        float fog=u_fog_on>0.5?u_fog_color.a*gl_FragCoord.z/gl_FragCoord.w:0.0;\n"
    "        o_color=vec4(0,0,0,u_object_shadow*exp(-fog*fog)); return;\n"
    "    }\n"
    /* bottom-to-top green gradient: darker at the root, brighter at the tip. */
    "    float grad = v_cover > 0.5 ? 0.72 : mix(0.45, 1.0, v_height_t);\n"
    "    vec3  albedo = u_base_color.rgb;\n"
    /* per-instance colour_jitter: subtle brightness + warm/cool tint spread. */
    "    float j = clamp(v_jitter, -1.0, 1.0);\n"
    "    albedo *= (1.0 + 0.18 * j);\n"
    "    albedo.r *= (1.0 + 0.10 * j);\n"
    "    albedo.b *= (1.0 - 0.06 * j);\n"
    "    vec3 col = albedo * grad;\n"
    /* Lighting master OFF preserves the accepted legacy/static look.  ON uses
     * the snow-surface source families but grass-specific response controls. */
    "    if (u_grass_light_p0.x < 0.5) {\n"
    "        float old_peak = max(v_light.r, max(v_light.g, v_light.b));\n"
    "        col *= v_light + vec3(max(0.0, 0.10 - old_peak));\n"
    "    } else {\n"
    "        vec3 static_light = max(v_light * u_grass_light_p0.y,\n"
    "                                vec3(u_grass_light_p0.z));\n"
    "        vec3 daylight_col = col * max(static_light, vec3(0.42));\n"
    "        col *= static_light * u_grass_celestial.rgb;\n"
    "        float fl = flashlight_boost(v_world_pos) * u_grass_light_p1.x;\n"
    "        float ll = lightning_boost(v_world_pos) * u_grass_light_p1.y;\n"
    "        vec4 dl = dlight_sample(v_world_pos);\n"
    "        dl.a *= u_grass_light_p1.z;\n"
    "        dl.rgb *= u_grass_light_p1.z * u_grass_light_p1.w;\n"
    "        vec4 em = emissive_sample(v_world_pos);\n"
    "        em.a *= u_grass_light_p2.x;\n"
    "        em.rgb *= u_grass_light_p2.x * u_grass_light_p2.y;\n"
    "        float local = clamp(max(max(fl, ll), max(dl.a, em.a))\n"
    "                            * u_grass_light_p0.w, 0.0, 1.0);\n"
    "        vec3 local_tint = u_fl_color_intensity.rgb * fl + dl.rgb + em.rgb;\n"
    "        vec3 local_target = daylight_col * (vec3(1.0) + clamp(local_tint, vec3(0.0), vec3(2.0)));\n"
    "        col = mix(col, local_target, local);\n"
    "    }\n"
    /* subtle LOD fade (visual only, never load-bearing). */
    "    col *= mix(0.9, 1.0, v_lod);\n"
    /* regular scene fog — mirrors the engine world shader's GLS_FOG_GLOBAL. */
    "    if (u_fog_on > 0.5) {\n"
    "        float frag_depth = gl_FragCoord.z / gl_FragCoord.w;\n"
    "        float d = u_fog_color.a * frag_depth;\n"
    "        float fog = 1.0 - exp(-(d * d));\n"
    "        col = mix(col, u_fog_color.rgb, fog);\n"
    "    }\n"
    /* Non-emissive LINEAR scene colour to COLOR0 only.  The draw binds a single
     * colour attachment (R_AvfxBindSceneColorDrawBuffer_), so no bloom/MRT
     * attachment is written — grass never glows. */
    /* Analytic coverage is backend-independent and still works when HDR/post
     * routes the scene through a non-MSAA FBO.  The optional fringe pass uses
     * a wider symmetric filter; the depth-writing core keeps this base mask. */
    "    float edge_w = max(fwidth(v_edge) * 1.20, 0.015);\n"
    "    float side_cov = 1.0 - smoothstep(1.0 - edge_w, 1.0, abs(v_edge));\n"
    /* Do not fade the authored top edge: the opaque core used to cut the tip
     * while AA restored it, making grass visibly grow between 0 and 2x. */
    "    float geom_cov = v_cover > 0.5 ? 1.0 : side_cov;\n"
    "    float alpha = clamp(geom_cov * v_rep_alpha, 0.0, 1.0);\n"
    /* Cards are depth-writing cutouts, not translucent layers.  A blended
     * edge that writes depth can be almost invisible yet reject every blade
     * and pickup behind it; that is the camera/FOV-dependent bald-field bug.
     * Coverage remains the only translucent representation and is drawn with
     * depth writes disabled below. */
    "    if (u_pass_mode > 1.5) {\n"
    "        float aa_factor = 1.15 + 0.05 * u_aa_level;\n"
    "        float aa_edge_w = edge_w * aa_factor;\n"
    "        float aa_side_cov = 1.0 - smoothstep(1.0 - aa_edge_w * 0.5,\n"
    "                                                1.0 + aa_edge_w * 0.5, abs(v_edge));\n"
    "        float aa_geom_cov = aa_side_cov;\n"
    "        float aa_alpha = clamp(aa_geom_cov * v_rep_alpha, 0.0, 1.0);\n"
    "        if (v_cover > 0.5 || aa_alpha <= 0.01) discard;\n"
    "        if (alpha >= 0.35) discard;\n"
    "        alpha = aa_alpha;\n"
    "    } else {\n"
    "        if (v_cover < 0.5 && alpha < 0.35) discard;\n"
    "        if (v_cover < 0.5) alpha = 1.0;\n"
    "        if (alpha <= 0.01) discard;\n"
    "    }\n"
    "    o_color = vec4(col, alpha);\n"
    "}\n";

/* Fixed-pattern accumulation performs real 2..8-sample geometry AA inside one
 * frame.  Unlike the rejected flat coverage replacement, every sample is the
 * original vertical blade geometry; only sub-pixel raster coverage is averaged. */
static const char grass_ssaa_vs[] =
    "out vec2 v_uv;\n"
    "void main() {\n"
    "    vec2 p = vec2(gl_VertexID == 1 ? 3.0 : -1.0,\n"
    "                  gl_VertexID == 2 ? 3.0 : -1.0);\n"
    "    v_uv = p * 0.5 + 0.5;\n"
    "    gl_Position = vec4(p, 0.0, 1.0);\n"
    "}\n";

static const char grass_ssaa_fs[] =
    "in vec2 v_uv;\n"
    "uniform sampler2D u_source;\n"
    "uniform float u_scale;\n"
    "layout(location = 0) out vec4 o_color;\n"
    "void main() { o_color = texture(u_source, v_uv) * u_scale; }\n";

typedef struct grass_ssaa_s {
    GLuint sample_tex, accum_tex;
    GLuint sample_fbo, accum_fbo, depth_rb;
    GLuint program;
    GLint  loc_source, loc_scale;
    int width, height;
    bool hdr, failed;
} grass_ssaa_t;

static grass_ssaa_t s_grass_ssaa;

/* ===================================================================== */
/* One generated cluster mesh.  The draw selects the first 1..12 cards according
 * to quality+density and has one additional world-space coverage quad used only
 * while the authored cards are sub-pixel. */

#define G_A90   1.5707963f   /* PI/2  */
#define G_A60   1.0471976f   /* PI/3  */
#define G_A120  2.0943951f   /* 2PI/3 */
#define G_A45   0.7853982f   /* PI/4  */
#define G_A135  2.3561945f   /* 3PI/4 */

#define GRASS_MAX_CARDS       12
#define GRASS_CARD_VERTS      4
#define GRASS_CARD_INDICES    6
#define GRASS_COVER_VERTS     4
#define GRASS_COVER_INDICES   6

/* ===================================================================== */
/* Cvar handles resolved lazily (self-healing if grass cvars register late). */
static cvar_t *s_cv_wind;
static cvar_t *s_cv_wind_angle;
static cvar_t *s_cv_wind_strength;
static cvar_t *s_cv_wind_speed;
static cvar_t *s_cv_wind_turb;
static cvar_t *s_cv_lod;
static cvar_t *s_cv_color_r;
static cvar_t *s_cv_color_g;
static cvar_t *s_cv_color_b;
static cvar_t *s_cv_color_var;
static cvar_t *s_cv_antialiasing;
static cvar_t *s_cv_lighting;
static cvar_t *s_cv_light_static_strength;
static cvar_t *s_cv_light_min_brightness;
static cvar_t *s_cv_light_local_lift;
static cvar_t *s_cv_light_flashlight;
static cvar_t *s_cv_light_flashlight_strength;
static cvar_t *s_cv_light_lightning;
static cvar_t *s_cv_light_lightning_strength;
static cvar_t *s_cv_light_dynamic;
static cvar_t *s_cv_light_dynamic_strength;
static cvar_t *s_cv_light_dynamic_color;
static cvar_t *s_cv_light_emissive;
static cvar_t *s_cv_light_emissive_strength;
static cvar_t *s_cv_light_emissive_color;

static GLint s_loc_grass_celestial, s_loc_grass_light_p0;
static GLint s_loc_grass_light_p1, s_loc_grass_light_p2;
static GLint s_loc_ll_origins, s_loc_ll_strength, s_loc_ll_meta;
static GLint s_loc_dl_origins, s_loc_dl_colors, s_loc_dl_meta;
static GLint s_loc_fl_origin_range, s_loc_fl_dir_cone;
static GLint s_loc_fl_color_intensity, s_loc_fl_softness;
static GLint s_loc_em_map_origins, s_loc_em_map_colors, s_loc_em_map_meta;
static GLint s_loc_em_spawn_origins, s_loc_em_spawn_colors, s_loc_em_spawn_meta;

static float grass_cvar_value_(cvar_t **slot, const char *name, float def)
{
    if (!*slot)
        *slot = Cvar_FindVar(name);
    return *slot ? (*slot)->value : def;
}

static int grass_cvar_integer_(cvar_t **slot, const char *name, int def)
{
    if (!*slot)
        *slot = Cvar_FindVar(name);
    return *slot ? (*slot)->integer : def;
}

bool R_AvfxGrass_SSAAWanted(void)
{
    if (glr.fd.rdflags & RDF_NOWORLDMODEL)
        return false;
    if (!glr.fd.num_avfx_grass || !glr.fd.avfx_grass)
        return false;
    return grass_cvar_integer_(&s_cv_antialiasing,
        "cl_avfx_surface_grass_antialiasing", 3) > 0;
}

/* ===================================================================== */
/* Local shader compile helper — mirrors R_AvfxStarsPass_CompileShader_, but the
 * header carries the ES precision qualifiers directly (shader.c uber-shader
 * style) so the GLSL bodies stay header-free. */
static GLuint grass_compile_shader_(GLenum stage, const char *body)
{
    const char *hdr = gl_config.ver_es
        ? "#version 300 es\nprecision highp float;\nprecision highp int;\n"
        : "#version 330 core\n";
    /* Comfortable headroom: a truncated body compiles as a confusing
     * "undeclared identifier" rather than a size error (see the stars helper). */
    char src[65536];
    int src_len = Q_snprintf(src, sizeof(src), "%s%s", hdr, body);
    if (src_len < 0 || (size_t)src_len >= sizeof(src)) {
        Com_EPrintf("AVFX grass shader source truncated (%d/%u bytes)\n",
                    src_len, (unsigned)sizeof(src));
        return 0;
    }

    GLuint sh = qglCreateShader(stage);
    if (!sh)
        return 0;
    const char *srcs[] = { src };
    qglShaderSource(sh, 1, srcs, NULL);
    qglCompileShader(sh);

    GLint status = 0;
    qglGetShaderiv(sh, GL_COMPILE_STATUS, &status);
    if (!status) {
        char log[1024] = { 0 };
        qglGetShaderInfoLog(sh, sizeof(log), NULL, log);
        Com_EPrintf("AVFX grass pass %s compile failed: %s\n",
                    stage == GL_VERTEX_SHADER ? "VS" : "FS", log);
        qglDeleteShader(sh);
        return 0;
    }
    return sh;
}

static bool grass_ssaa_build_program_(void)
{
    if (s_grass_ssaa.program)
        return true;

    GLuint p = GL_ShaderBinaryTryLoadNamed("avfx_grass_ssaa",
                                            grass_ssaa_vs, grass_ssaa_fs);
    if (!p) {
        GLuint v = grass_compile_shader_(GL_VERTEX_SHADER, grass_ssaa_vs);
        GLuint f = grass_compile_shader_(GL_FRAGMENT_SHADER, grass_ssaa_fs);
        if (!v || !f) {
            if (v) qglDeleteShader(v);
            if (f) qglDeleteShader(f);
            return false;
        }
        p = qglCreateProgram();
        if (!p) {
            qglDeleteShader(v);
            qglDeleteShader(f);
            return false;
        }
        qglAttachShader(p, v);
        qglAttachShader(p, f);
        GL_ShaderBinaryRetrievableHint(p);
        qglLinkProgram(p);
        GLint linked = 0;
        qglGetProgramiv(p, GL_LINK_STATUS, &linked);
        qglDeleteShader(v);
        qglDeleteShader(f);
        if (!linked) {
            char log[1024] = { 0 };
            qglGetProgramInfoLog(p, sizeof(log), NULL, log);
            Com_EPrintf("AVFX grass SSAA link failed: %s\n", log);
            qglDeleteProgram(p);
            return false;
        }
        GL_ShaderBinarySaveNamed("avfx_grass_ssaa", p,
                                 grass_ssaa_vs, grass_ssaa_fs);
    }

    s_grass_ssaa.program = p;
    s_grass_ssaa.loc_source = qglGetUniformLocation(p, "u_source");
    s_grass_ssaa.loc_scale = qglGetUniformLocation(p, "u_scale");
    return true;
}

static void grass_ssaa_drop_targets_(void)
{
    if (s_grass_ssaa.sample_tex)
        qglDeleteTextures(1, &s_grass_ssaa.sample_tex);
    if (s_grass_ssaa.accum_tex)
        qglDeleteTextures(1, &s_grass_ssaa.accum_tex);
    if (s_grass_ssaa.sample_fbo)
        qglDeleteFramebuffers(1, &s_grass_ssaa.sample_fbo);
    if (s_grass_ssaa.accum_fbo)
        qglDeleteFramebuffers(1, &s_grass_ssaa.accum_fbo);
    if (s_grass_ssaa.depth_rb)
        qglDeleteRenderbuffers(1, &s_grass_ssaa.depth_rb);
    s_grass_ssaa.sample_tex = s_grass_ssaa.accum_tex = 0;
    s_grass_ssaa.sample_fbo = s_grass_ssaa.accum_fbo = 0;
    s_grass_ssaa.depth_rb = 0;
    s_grass_ssaa.width = s_grass_ssaa.height = 0;
}

static void grass_ssaa_init_texture_(GLuint tex, int w, int h, bool hdr)
{
    qglBindTexture(GL_TEXTURE_2D, tex);
    if (hdr)
        qglTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16F, w, h, 0,
                      GL_RGBA, GL_HALF_FLOAT, NULL);
    else
        qglTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0,
                      GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
}

static bool grass_ssaa_ensure_targets_(int w, int h, GLuint restore_fbo)
{
    bool hdr = GL_HDRSceneActive();
    if (s_grass_ssaa.failed)
        return false;
    if (!grass_ssaa_build_program_()) {
        s_grass_ssaa.failed = true;
        return false;
    }
    if (s_grass_ssaa.sample_fbo && s_grass_ssaa.width == w
     && s_grass_ssaa.height == h && s_grass_ssaa.hdr == hdr)
        return true;

    grass_ssaa_drop_targets_();
    qglGenTextures(1, &s_grass_ssaa.sample_tex);
    qglGenTextures(1, &s_grass_ssaa.accum_tex);
    qglGenFramebuffers(1, &s_grass_ssaa.sample_fbo);
    qglGenFramebuffers(1, &s_grass_ssaa.accum_fbo);
    qglGenRenderbuffers(1, &s_grass_ssaa.depth_rb);
    if (!s_grass_ssaa.sample_tex || !s_grass_ssaa.accum_tex
     || !s_grass_ssaa.sample_fbo || !s_grass_ssaa.accum_fbo
     || !s_grass_ssaa.depth_rb)
        goto fail;

    grass_ssaa_init_texture_(s_grass_ssaa.sample_tex, w, h, hdr);
    grass_ssaa_init_texture_(s_grass_ssaa.accum_tex, w, h, hdr);

    qglBindRenderbuffer(GL_RENDERBUFFER, s_grass_ssaa.depth_rb);
    /* Match the engine scene target exactly.  GL depth/stencil blits require
     * compatible formats on strict native GL drivers. */
    qglRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, w, h);
    qglBindRenderbuffer(GL_RENDERBUFFER, 0);

    GL_BindFramebufferTracked(GL_FRAMEBUFFER, s_grass_ssaa.sample_fbo);
    qglFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                            GL_TEXTURE_2D, s_grass_ssaa.sample_tex, 0);
    qglFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT,
                               GL_RENDERBUFFER, s_grass_ssaa.depth_rb);
    if (qglCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        goto fail;

    GL_BindFramebufferTracked(GL_FRAMEBUFFER, s_grass_ssaa.accum_fbo);
    qglFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                            GL_TEXTURE_2D, s_grass_ssaa.accum_tex, 0);
    if (qglCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        goto fail;

    s_grass_ssaa.width = w;
    s_grass_ssaa.height = h;
    s_grass_ssaa.hdr = hdr;
    GL_BindFramebufferTracked(GL_FRAMEBUFFER, restore_fbo);
    return true;

fail:
    Com_WPrintf("AVFX grass: SSAA framebuffer unavailable, using analytic AA fallback\n");
    grass_ssaa_drop_targets_();
    s_grass_ssaa.failed = true;
    GL_BindFramebufferTracked(GL_FRAMEBUFFER, restore_fbo);
    return false;
}

static void grass_bind_attribs_(GLuint p)
{
    qglBindAttribLocation(p, GRASS_ATTR_BLADE,        "a_blade");
    qglBindAttribLocation(p, VERT_ATTR_INST_GRASS_L0, "a_l0");
    qglBindAttribLocation(p, VERT_ATTR_INST_GRASS_L1, "a_l1");
    qglBindAttribLocation(p, VERT_ATTR_INST_GRASS_L2, "a_l2");
    qglBindAttribLocation(p, VERT_ATTR_INST_GRASS_L3, "a_l3");
    qglBindAttribLocation(p, VERT_ATTR_INST_GRASS_L4, "a_l4");
}

static void grass_cache_uniform_locations_(GLuint p)
{
    gl_static.avfx_grass_pass_loc_u_proj       = qglGetUniformLocation(p, "u_proj");
    gl_static.avfx_grass_pass_loc_u_view       = qglGetUniformLocation(p, "u_view");
    gl_static.avfx_grass_pass_loc_u_time       = qglGetUniformLocation(p, "u_time");
    gl_static.avfx_grass_pass_loc_u_wind       = qglGetUniformLocation(p, "u_wind");
    gl_static.avfx_grass_pass_loc_u_lift       = qglGetUniformLocation(p, "u_lift");
    gl_static.avfx_grass_pass_loc_u_bend       = qglGetUniformLocation(p, "u_bend");
    gl_static.avfx_grass_pass_loc_u_viewport   = qglGetUniformLocation(p, "u_viewport");
    gl_static.avfx_grass_pass_loc_u_jitter_px  = qglGetUniformLocation(p, "u_jitter_px");
    gl_static.avfx_grass_pass_loc_u_width_floor = qglGetUniformLocation(p, "u_width_floor");
    gl_static.avfx_grass_pass_loc_u_cam_pos    = qglGetUniformLocation(p, "u_cam_pos");
    gl_static.avfx_grass_pass_loc_u_cover_range = qglGetUniformLocation(p, "u_cover_range");
    gl_static.avfx_grass_pass_loc_u_color_var  = qglGetUniformLocation(p, "u_color_var");
    gl_static.avfx_grass_pass_loc_u_base_color = qglGetUniformLocation(p, "u_base_color");
    gl_static.avfx_grass_pass_loc_u_fog_color  = qglGetUniformLocation(p, "u_fog_color");
    gl_static.avfx_grass_pass_loc_u_fog_on     = qglGetUniformLocation(p, "u_fog_on");
    gl_static.avfx_grass_pass_loc_u_pass_mode  = qglGetUniformLocation(p, "u_pass_mode");
    gl_static.avfx_grass_pass_loc_u_aa_level   = qglGetUniformLocation(p, "u_aa_level");
    s_loc_grass_celestial = qglGetUniformLocation(p, "u_grass_celestial");
    s_loc_grass_light_p0 = qglGetUniformLocation(p, "u_grass_light_p0");
    s_loc_grass_light_p1 = qglGetUniformLocation(p, "u_grass_light_p1");
    s_loc_grass_light_p2 = qglGetUniformLocation(p, "u_grass_light_p2");
    s_loc_ll_origins = qglGetUniformLocation(p, "u_ll_origins");
    s_loc_ll_strength = qglGetUniformLocation(p, "u_ll_strength");
    s_loc_ll_meta = qglGetUniformLocation(p, "u_ll_meta");
    s_loc_dl_origins = qglGetUniformLocation(p, "u_dl_origins");
    s_loc_dl_colors = qglGetUniformLocation(p, "u_dl_colors");
    s_loc_dl_meta = qglGetUniformLocation(p, "u_dl_meta");
    s_loc_fl_origin_range = qglGetUniformLocation(p, "u_fl_origin_range");
    s_loc_fl_dir_cone = qglGetUniformLocation(p, "u_fl_dir_cone");
    s_loc_fl_color_intensity = qglGetUniformLocation(p, "u_fl_color_intensity");
    s_loc_fl_softness = qglGetUniformLocation(p, "u_fl_softness");
    s_loc_em_map_origins = qglGetUniformLocation(p, "u_em_map_origins");
    s_loc_em_map_colors = qglGetUniformLocation(p, "u_em_map_colors");
    s_loc_em_map_meta = qglGetUniformLocation(p, "u_em_map_meta");
    s_loc_em_spawn_origins = qglGetUniformLocation(p, "u_em_spawn_origins");
    s_loc_em_spawn_colors = qglGetUniformLocation(p, "u_em_spawn_colors");
    s_loc_em_spawn_meta = qglGetUniformLocation(p, "u_em_spawn_meta");
}

/* Build the dedicated VAO: per-vertex a_blade from the static mesh VBO (divisor
 * 0), five per-instance vec4 lanes from the dynamic instance VBO (divisor 1,
 * offsets 0/16/32/48/64), and the static EBO captured into the VAO. */
static bool grass_build_geometry_(void)
{
    GLfloat verts[(GRASS_MAX_CARDS * GRASS_CARD_VERTS + GRASS_COVER_VERTS) * 4];
    GLushort indices[GRASS_MAX_CARDS * GRASS_CARD_INDICES + GRASS_COVER_INDICES];
    static const float angles[GRASS_MAX_CARDS] = {
        0.0f, G_A90, G_A45, G_A135,
        0.3926991f, 1.9634954f, G_A60, G_A120,
        0.2617994f, 0.5235988f, 1.3089969f, 2.8797933f
    };
    static const float radial[GRASS_MAX_CARDS] = {
        0.0f, 0.42f, 0.42f, 0.68f, 0.68f, 0.82f, 1.0f, 1.0f,
        0.30f, 0.56f, 0.76f, 0.92f
    };

    for (int b = 0; b < GRASS_MAX_CARDS; b++) {
        int vo = b * GRASS_CARD_VERTS * 4;
        float a = angles[b], r = radial[b];
        const float card[GRASS_CARD_VERTS][4] = {
            { -1.0f, 0.0f, a, r }, { 1.0f, 0.0f, a, r },
            {  1.0f, 1.0f, a, r }, {-1.0f, 1.0f, a, r }
        };
        memcpy(&verts[vo], card, sizeof(card));

        int vbase = b * GRASS_CARD_VERTS;
        int io = b * GRASS_CARD_INDICES;
        indices[io + 0] = vbase + 0; indices[io + 1] = vbase + 1;
        indices[io + 2] = vbase + 2; indices[io + 3] = vbase + 0;
        indices[io + 4] = vbase + 2; indices[io + 5] = vbase + 3;
    }

    {
        const int vo = GRASS_MAX_CARDS * GRASS_CARD_VERTS * 4;
        const int vbase = GRASS_MAX_CARDS * GRASS_CARD_VERTS;
        const int io = GRASS_MAX_CARDS * GRASS_CARD_INDICES;
        const float cover[GRASS_COVER_VERTS][4] = {
            { -1.0f, -1.0f, -10.0f, 0.0f }, { 1.0f, -1.0f, -10.0f, 0.0f },
            {  1.0f,  1.0f, -10.0f, 0.0f }, {-1.0f,  1.0f, -10.0f, 0.0f }
        };
        memcpy(&verts[vo], cover, sizeof(cover));
        indices[io + 0] = vbase + 0; indices[io + 1] = vbase + 1;
        indices[io + 2] = vbase + 2; indices[io + 3] = vbase + 0;
        indices[io + 4] = vbase + 2; indices[io + 5] = vbase + 3;
    }

    qglGenBuffers(1, &gl_static.avfx_grass_pass_mesh_vbo);
    qglGenBuffers(1, &gl_static.avfx_grass_pass_ebo);
    qglGenBuffers(1, &gl_static.avfx_grass_pass_inst_vbo);
    qglGenVertexArrays(1, &gl_static.avfx_grass_pass_vao);

    if (!gl_static.avfx_grass_pass_mesh_vbo || !gl_static.avfx_grass_pass_ebo
     || !gl_static.avfx_grass_pass_inst_vbo || !gl_static.avfx_grass_pass_vao)
        return false;

    /* Static mesh vertices. */
    qglBindBuffer(GL_ARRAY_BUFFER, gl_static.avfx_grass_pass_mesh_vbo);
    qglBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);

    qglBindVertexArray(gl_static.avfx_grass_pass_vao);

    /* Per-vertex a_blade (vec4), divisor 0. */
    qglBindBuffer(GL_ARRAY_BUFFER, gl_static.avfx_grass_pass_mesh_vbo);
    qglEnableVertexAttribArray(GRASS_ATTR_BLADE);
    qglVertexAttribPointer(GRASS_ATTR_BLADE, 4, GL_FLOAT, GL_FALSE,
                           sizeof(GLfloat) * 4, NULL);
    qglVertexAttribDivisor(GRASS_ATTR_BLADE, 0);

    /* Per-instance lanes from the dynamic instance VBO, divisor 1. */
    qglBindBuffer(GL_ARRAY_BUFFER, gl_static.avfx_grass_pass_inst_vbo);
    GLsizeiptr cap_bytes = (GLsizeiptr)GRASS_INST_INITIAL_RECORDS * (GLsizeiptr)sizeof(r_avfx_grass_t);
    qglBufferData(GL_ARRAY_BUFFER, cap_bytes, NULL, GL_DYNAMIC_DRAW);
    gl_static.avfx_grass_pass_inst_capacity = GRASS_INST_INITIAL_RECORDS;

    const GLsizei stride = (GLsizei)sizeof(r_avfx_grass_t);
    for (int lane = 0; lane < 5; lane++) {
        int slot = VERT_ATTR_INST_GRASS_L0 + lane;
        qglEnableVertexAttribArray(slot);
        qglVertexAttribPointer(slot, 4, GL_FLOAT, GL_FALSE, stride,
                               VBO_OFS((size_t)lane * 16));
        qglVertexAttribDivisor(slot, 1);
    }

    /* Static EBO — bound while the VAO is bound, so it is captured into it. */
    qglBindBuffer(GL_ELEMENT_ARRAY_BUFFER, gl_static.avfx_grass_pass_ebo);
    qglBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(indices), indices, GL_STATIC_DRAW);

    qglBindVertexArray(0);
    qglBindBuffer(GL_ARRAY_BUFFER, 0);
    qglBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
    return true;
}

/* ===================================================================== */
bool R_AvfxGrass_BindIfNeeded(void)
{
    if (gl_static.avfx_grass_pass_failed)
        return false;
    if (gl_static.avfx_grass_pass_program)
        return true;
    if (!qglCreateProgram || !qglGenVertexArrays || !qglVertexAttribDivisor
     || !qglDrawElementsInstanced)
        return false;
    if (!(gl_config.caps & QGL_CAP_INSTANCING))
        return false;

    /* Try the warm binary cache first (Family B, id "avfx_grass_pass"). */
    GLuint p = GL_ShaderBinaryTryLoadNamed("avfx_grass_pass", grass_pass_vs, grass_pass_fs);
    if (p) {
        gl_static.avfx_grass_pass_from_binary = 1;
    } else {
        gl_static.avfx_grass_pass_from_binary = 0;
        GLuint v = grass_compile_shader_(GL_VERTEX_SHADER,   grass_pass_vs);
        if (!v) { gl_static.avfx_grass_pass_failed = 1; return false; }
        GLuint f = grass_compile_shader_(GL_FRAGMENT_SHADER, grass_pass_fs);
        if (!f) { qglDeleteShader(v); gl_static.avfx_grass_pass_failed = 1; return false; }

        p = qglCreateProgram();
        if (!p) {
            qglDeleteShader(v); qglDeleteShader(f);
            gl_static.avfx_grass_pass_failed = 1;
            return false;
        }
        qglAttachShader(p, v);
        qglAttachShader(p, f);
        grass_bind_attribs_(p);
        GL_ShaderBinaryRetrievableHint(p);   /* before link — needed for GetProgramBinary */
        qglLinkProgram(p);
        GLint linked = 0;
        qglGetProgramiv(p, GL_LINK_STATUS, &linked);
        qglDeleteShader(v);
        qglDeleteShader(f);
        if (!linked) {
            char log[1024] = { 0 };
            qglGetProgramInfoLog(p, sizeof(log), NULL, log);
            Com_EPrintf("AVFX grass pass link failed: %s\n", log);
            qglDeleteProgram(p);
            gl_static.avfx_grass_pass_failed = 1;
            return false;
        }
        GL_ShaderBinarySaveNamed("avfx_grass_pass", p, grass_pass_vs, grass_pass_fs);
    }

    if (!grass_build_geometry_()) {
        qglDeleteProgram(p);
        R_AvfxGrass_Shutdown();   /* release any partial geometry + reset latches */
        gl_static.avfx_grass_pass_failed = 1;
        return false;
    }

    gl_static.avfx_grass_pass_program = p;
    grass_cache_uniform_locations_(p);

    /* Compile/cache the fullscreen accumulation shader in the same prewarm
     * phase as the grass program.  It must not first compile on the opening
     * gameplay frame, especially on win32egl/ANGLE. */
    if (!grass_ssaa_build_program_()) {
        Com_WPrintf("AVFX grass: SSAA shader unavailable, analytic AA fallback only\n");
        s_grass_ssaa.failed = true;
    }

    Com_DPrintf("AVFX grass pass program ready (prog=%u, from_binary=%d, caps_inst=%d)\n",
                p, gl_static.avfx_grass_pass_from_binary,
                (gl_config.caps & QGL_CAP_INSTANCING) ? 1 : 0);
    return true;
}

/* ===================================================================== */
static unsigned grass_upload_frame;
static const r_avfx_grass_t *grass_upload_records;
static int grass_upload_count;
static GLuint grass_upload_buffer;

void R_AvfxGrass_Init(void)
{
    /* gl_static is memset to 0 by the prior total shutdown, so the handles /
     * latches are already clear here; reset defensively and resolve caps.  GL
     * objects + program build stay lazy (BindIfNeeded), warmed by prewarm
     * case 13 or the first real draw. */
    gl_static.avfx_grass_pass_failed      = 0;
    gl_static.avfx_grass_pass_from_binary = 0;
    gl_static.avfx_grass_pass_inst_capacity = 0;
    memset(&s_grass_ssaa, 0, sizeof(s_grass_ssaa));

    gl_static.avfx_grass_pass_supported =
        (gl_config.caps & QGL_CAP_INSTANCING)
        && qglCreateProgram && qglGenVertexArrays
        && qglVertexAttribDivisor && qglDrawElementsInstanced
        ? 1 : 0;
}

void R_AvfxGrass_Shutdown(void)
{
    grass_upload_buffer=0;grass_upload_records=NULL;grass_upload_count=0;
    grass_ssaa_drop_targets_();
    if (s_grass_ssaa.program)
        qglDeleteProgram(s_grass_ssaa.program);
    memset(&s_grass_ssaa, 0, sizeof(s_grass_ssaa));
    if (gl_static.avfx_grass_pass_program)
        qglDeleteProgram(gl_static.avfx_grass_pass_program);
    if (gl_static.avfx_grass_pass_vao)
        qglDeleteVertexArrays(1, &gl_static.avfx_grass_pass_vao);
    if (gl_static.avfx_grass_pass_mesh_vbo)
        qglDeleteBuffers(1, &gl_static.avfx_grass_pass_mesh_vbo);
    if (gl_static.avfx_grass_pass_ebo)
        qglDeleteBuffers(1, &gl_static.avfx_grass_pass_ebo);
    if (gl_static.avfx_grass_pass_inst_vbo)
        qglDeleteBuffers(1, &gl_static.avfx_grass_pass_inst_vbo);

    gl_static.avfx_grass_pass_program       = 0;
    gl_static.avfx_grass_pass_vao           = 0;
    gl_static.avfx_grass_pass_mesh_vbo      = 0;
    gl_static.avfx_grass_pass_ebo           = 0;
    gl_static.avfx_grass_pass_inst_vbo      = 0;
    gl_static.avfx_grass_pass_inst_capacity = 0;
    gl_static.avfx_grass_pass_failed        = 0;
    gl_static.avfx_grass_pass_from_binary   = 0;
    gl_static.avfx_grass_pass_supported     = 0;
}

/* ===================================================================== */
static void grass_draw_sample_(int cards, int num, bool fringe,
                               float jitter_x, float jitter_y)
{
    qglUseProgram(gl_static.avfx_grass_pass_program);
    qglBindVertexArray(gl_static.avfx_grass_pass_vao);
    const float jitter[2] = { jitter_x, jitter_y };
    qglUniform2fv(gl_static.avfx_grass_pass_loc_u_jitter_px, 1, jitter);
    qglEnable(GL_DEPTH_TEST);
    qglDepthFunc(GL_LEQUAL);
    qglDepthMask(GL_TRUE);
    qglDisable(GL_CULL_FACE);
    qglDisable(GL_STENCIL_TEST);
    qglDisable(GL_POLYGON_OFFSET_FILL);
    qglColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    qglBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

    /* Stable aggregate underlay is retained only as the old anti-hole floor;
     * it never replaces cards. */
    qglUniform1f(gl_static.avfx_grass_pass_loc_u_pass_mode, 0.0f);
    qglDepthMask(GL_FALSE);
    qglEnable(GL_BLEND);
    qglDrawElementsInstanced(GL_TRIANGLES, GRASS_COVER_INDICES,
                             GL_UNSIGNED_SHORT,
                             VBO_OFS((size_t)GRASS_MAX_CARDS
                                   * GRASS_CARD_INDICES * sizeof(GLushort)), num);
    GL_GpuTimerMarkWork(1);

    qglDepthMask(GL_TRUE);
    qglDisable(GL_BLEND);
    qglUniform1f(gl_static.avfx_grass_pass_loc_u_pass_mode, 1.0f);
    qglDrawElementsInstanced(GL_TRIANGLES, cards * GRASS_CARD_INDICES,
                             GL_UNSIGNED_SHORT, NULL, num);
    GL_GpuTimerMarkWork(1);

    if (fringe) {
        qglUniform1f(gl_static.avfx_grass_pass_loc_u_pass_mode, 2.0f);
        qglDepthMask(GL_FALSE);
        qglEnable(GL_BLEND);
        qglDrawElementsInstanced(GL_TRIANGLES, cards * GRASS_CARD_INDICES,
                                 GL_UNSIGNED_SHORT, NULL, num);
        GL_GpuTimerMarkWork(1);
        qglDisable(GL_BLEND);
        qglDepthMask(GL_TRUE);
    }
}

static void grass_ssaa_fullscreen_(GLuint source, float scale,
                                   bool additive)
{
    qglUseProgram(s_grass_ssaa.program);
    qglBindVertexArray(gl_static.avfx_grass_pass_vao);
    qglDisable(GL_DEPTH_TEST);
    qglDepthMask(GL_FALSE);
    qglDisable(GL_CULL_FACE);
    qglDisable(GL_STENCIL_TEST);
    qglActiveTexture(GL_TEXTURE0);
    qglBindTexture(GL_TEXTURE_2D, source);
    qglUniform1i(s_grass_ssaa.loc_source, 0);
    qglUniform1f(s_grass_ssaa.loc_scale, scale);
    qglEnable(GL_BLEND);
    if (additive)
        qglBlendFunc(GL_ONE, GL_ONE);
    else
        qglBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    qglDrawArrays(GL_TRIANGLES, 0, 3);
    GL_GpuTimerMarkWork(1);
    qglDisable(GL_BLEND);
    qglDepthMask(GL_TRUE);
}

static bool grass_draw_ssaa_(int cards, int num, int samples,
                             int w, int h, GLuint scene_fbo,
                             const GLint scene_viewport[4])
{
    static const float pattern[8][2] = {
        { -0.375f,  0.125f }, {  0.125f, -0.375f },
        {  0.375f,  0.375f }, { -0.125f, -0.125f },
        { -0.4375f,-0.3125f }, { 0.3125f,-0.0625f },
        { -0.0625f, 0.4375f }, { 0.4375f, 0.0625f }
    };
    static const vec4_t clear = { 0, 0, 0, 0 };
    static const GLenum color0[1] = { GL_COLOR_ATTACHMENT0 };

    if (!grass_ssaa_ensure_targets_(w, h, scene_fbo))
        return false;

    GL_BindFramebufferTracked(GL_FRAMEBUFFER, s_grass_ssaa.accum_fbo);
    GL_ViewportTracked(0, 0, w, h);
    qglDrawBuffers(1, color0);
    qglClearBufferfv(GL_COLOR, 0, clear);

    float mean_x = 0.0f, mean_y = 0.0f;
    for (int i = 0; i < samples; i++) {
        mean_x += pattern[i][0];
        mean_y += pattern[i][1];
    }
    mean_x /= (float)samples;
    mean_y /= (float)samples;

    for (int i = 0; i < samples; i++) {
        /* Recenter every prefix so switching 2x..8x cannot translate the
         * apparent field. */
        float jx = pattern[i][0] - mean_x;
        float jy = pattern[i][1] - mean_y;

        /* Restore the exact BSP/mover depth before every independent sample;
         * samples may not occlude each other across iterations. */
        qglBindFramebuffer(GL_READ_FRAMEBUFFER, scene_fbo);
        qglBindFramebuffer(GL_DRAW_FRAMEBUFFER, s_grass_ssaa.sample_fbo);
        int sx0 = scene_fbo ? 0 : scene_viewport[0];
        int sy0 = scene_fbo ? 0 : scene_viewport[1];
        int sx1 = scene_fbo ? w : scene_viewport[0] + scene_viewport[2];
        int sy1 = scene_fbo ? h : scene_viewport[1] + scene_viewport[3];
        qglBlitFramebuffer(sx0, sy0, sx1, sy1, 0, 0, w, h,
                           GL_DEPTH_BUFFER_BIT, GL_NEAREST);

        GL_BindFramebufferTracked(GL_FRAMEBUFFER, s_grass_ssaa.sample_fbo);
        GL_ViewportTracked(0, 0, w, h);
        qglDrawBuffers(1, color0);
        qglClearBufferfv(GL_COLOR, 0, clear);
        grass_draw_sample_(cards, num, true, jx, jy);

        GL_BindFramebufferTracked(GL_FRAMEBUFFER, s_grass_ssaa.accum_fbo);
        GL_ViewportTracked(0, 0, w, h);
        qglDrawBuffers(1, color0);
        grass_ssaa_fullscreen_(s_grass_ssaa.sample_tex,
                               1.0f / (float)samples, true);
    }

    /* Rebuild one unjittered depth-only sample.  Colour uses the centered
     * multi-sample pattern above; later entities must see canonical grass depth,
     * not whichever sub-pixel colour sample happened to run last. */
    qglBindFramebuffer(GL_READ_FRAMEBUFFER, scene_fbo);
    qglBindFramebuffer(GL_DRAW_FRAMEBUFFER, s_grass_ssaa.sample_fbo);
    int sx0 = scene_fbo ? 0 : scene_viewport[0];
    int sy0 = scene_fbo ? 0 : scene_viewport[1];
    int sx1 = scene_fbo ? w : scene_viewport[0] + scene_viewport[2];
    int sy1 = scene_fbo ? h : scene_viewport[1] + scene_viewport[3];
    qglBlitFramebuffer(sx0, sy0, sx1, sy1, 0, 0, w, h,
                       GL_DEPTH_BUFFER_BIT, GL_NEAREST);
    GL_BindFramebufferTracked(GL_FRAMEBUFFER, s_grass_ssaa.sample_fbo);
    GL_ViewportTracked(0, 0, w, h);
    qglUseProgram(gl_static.avfx_grass_pass_program);
    qglBindVertexArray(gl_static.avfx_grass_pass_vao);
    const float center_jitter[2] = { 0.0f, 0.0f };
    qglUniform2fv(gl_static.avfx_grass_pass_loc_u_jitter_px, 1, center_jitter);
    qglUniform1f(gl_static.avfx_grass_pass_loc_u_pass_mode, 1.0f);
    qglEnable(GL_DEPTH_TEST);
    qglDepthFunc(GL_LEQUAL);
    qglDepthMask(GL_TRUE);
    qglDisable(GL_BLEND);
    qglDisable(GL_CULL_FACE);
    qglColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
    qglDrawElementsInstanced(GL_TRIANGLES, cards * GRASS_CARD_INDICES,
                             GL_UNSIGNED_SHORT, NULL, num);
    GL_GpuTimerMarkWork(1);
    qglColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);

    /* Publish canonical grass depth, then composite the averaged premultiplied
     * colour over the untouched scene. */
    qglBindFramebuffer(GL_READ_FRAMEBUFFER, s_grass_ssaa.sample_fbo);
    qglBindFramebuffer(GL_DRAW_FRAMEBUFFER, scene_fbo);
    int dx0 = scene_fbo ? 0 : scene_viewport[0];
    int dy0 = scene_fbo ? 0 : scene_viewport[1];
    int dx1 = scene_fbo ? w : scene_viewport[0] + scene_viewport[2];
    int dy1 = scene_fbo ? h : scene_viewport[1] + scene_viewport[3];
    qglBlitFramebuffer(0, 0, w, h, dx0, dy0, dx1, dy1,
                       GL_DEPTH_BUFFER_BIT, GL_NEAREST);

    GL_BindFramebufferTracked(GL_FRAMEBUFFER, scene_fbo);
    GL_ViewportTracked(scene_viewport[0], scene_viewport[1],
                       scene_viewport[2], scene_viewport[3]);
    if (scene_fbo)
        qglDrawBuffers(1, color0);
    grass_ssaa_fullscreen_(s_grass_ssaa.accum_tex, 1.0f, false);
    return true;
}

/* ===================================================================== */
/* Reuse the same per-view upload for the light-space caster and visible draw.
 * A nested view/frame or different refdef must upload its own packed records. */
static void grass_upload_instances(int num)
{
    if(grass_upload_buffer==gl_static.avfx_grass_pass_inst_vbo && grass_upload_buffer
       && grass_upload_frame==glr.drawframe && grass_upload_records==glr.fd.avfx_grass
       && grass_upload_count==num)return;
    /* ---- upload the instance array straight from the client (orphan + subdata) ---- */
    GLsizeiptr need = (GLsizeiptr)num * (GLsizeiptr)sizeof(r_avfx_grass_t);
    qglBindBuffer(GL_ARRAY_BUFFER, gl_static.avfx_grass_pass_inst_vbo);
    GLsizeiptr cap_bytes =
        (GLsizeiptr)gl_static.avfx_grass_pass_inst_capacity * (GLsizeiptr)sizeof(r_avfx_grass_t);
    if (need > cap_bytes) {
        int cap = gl_static.avfx_grass_pass_inst_capacity;
        if (cap < GRASS_INST_INITIAL_RECORDS)
            cap = GRASS_INST_INITIAL_RECORDS;
        while ((GLsizeiptr)cap * (GLsizeiptr)sizeof(r_avfx_grass_t) < need)
            cap *= 2;
        cap_bytes = (GLsizeiptr)cap * (GLsizeiptr)sizeof(r_avfx_grass_t);
        qglBufferData(GL_ARRAY_BUFFER, cap_bytes, NULL, GL_DYNAMIC_DRAW);
        gl_static.avfx_grass_pass_inst_capacity = cap;
    } else {
        /* orphan the current store to decouple this frame's upload from prior reads */
        qglBufferData(GL_ARRAY_BUFFER, cap_bytes, NULL, GL_DYNAMIC_DRAW);
    }
    qglBufferSubData(GL_ARRAY_BUFFER, 0, need, glr.fd.avfx_grass);
    qglBindBuffer(GL_ARRAY_BUFFER, 0);

    grass_upload_frame=glr.drawframe;grass_upload_records=glr.fd.avfx_grass;
    grass_upload_count=num;grass_upload_buffer=gl_static.avfx_grass_pass_inst_vbo;
}

void R_AvfxGrass_DrawFlashlight(const mat4_t vp)
{
    float amount=Cvar_VariableValue("cl_avfx_surface_grass_shadow_strength");
    if(!isfinite(amount) || amount<=0 || !glr.fd.num_avfx_grass || !glr.fd.avfx_grass
       || !gl_static.avfx_grass_pass_supported || !R_AvfxGrass_BindIfNeeded())return;
    int num=glr.fd.num_avfx_grass;
    grass_upload_instances(num);
    float wind_on   = grass_cvar_integer_(&s_cv_wind, "cl_avfx_surface_grass_wind", 1) ? 1.0f : 0.0f;
    float wind_ang  = grass_cvar_value_(&s_cv_wind_angle,    "cl_avfx_surface_grass_wind_angle",     0.0f);
    float wind_str  = grass_cvar_value_(&s_cv_wind_strength, "cl_avfx_surface_grass_wind_strength",  0.55f);
    float wind_spd  = grass_cvar_value_(&s_cv_wind_speed,    "cl_avfx_surface_grass_wind_speed",     1.0f);
    float wind_turb = grass_cvar_value_(&s_cv_wind_turb,     "cl_avfx_surface_grass_wind_turbulence",0.35f);
    float wind[4] = {
        wind_ang * (M_PIf / 180.0f),   /* deg -> rad */
        wind_on * wind_str,
        wind_spd,
        wind_turb,
    };
    GLuint p=gl_static.avfx_grass_pass_program;
    if(!R_AvfxObjectShadows_FlashlightBegin(amount,p,vp))return;
    qglBindVertexArray(gl_static.avfx_grass_pass_vao);
    qglUniformMatrix4fv(gl_static.avfx_grass_pass_loc_u_proj,1,GL_FALSE,gls.proj_matrix);
    qglUniformMatrix4fv(gl_static.avfx_grass_pass_loc_u_view,1,GL_FALSE,glr.viewmatrix);
    qglUniform1f(gl_static.avfx_grass_pass_loc_u_time,glr.fd.time);
    qglUniform4fv(gl_static.avfx_grass_pass_loc_u_wind,1,wind);
    qglUniform1f(gl_static.avfx_grass_pass_loc_u_lift,0.3f);
    qglUniform1f(gl_static.avfx_grass_pass_loc_u_bend,0.3f);
    const GLfloat viewport[2]={max(glr.scene_width,glr.fd.width),max(glr.scene_height,glr.fd.height)};
    bool lod=grass_cvar_integer_(&s_cv_lod,"cl_avfx_surface_grass_lod",1)!=0;
    const GLfloat floor_width[2]={lod?0.8f:1.35f,lod?4.0f:64.0f},jitter[2]={0,0};
    qglUniform2fv(gl_static.avfx_grass_pass_loc_u_viewport,1,viewport);
    qglUniform2fv(gl_static.avfx_grass_pass_loc_u_width_floor,1,floor_width);
    qglUniform2fv(gl_static.avfx_grass_pass_loc_u_jitter_px,1,jitter);
    qglUniform1f(gl_static.avfx_grass_pass_loc_u_pass_mode,1);
    qglUniform3fv(gl_static.avfx_grass_pass_loc_u_cam_pos,1,glr.fd.vieworg);
    int cards=Q_clip((int)(fmodf(glr.fd.avfx_grass[0].lod,1)*100+0.5f),1,GRASS_MAX_CARDS);
    qglDrawElementsInstanced(GL_TRIANGLES,cards*GRASS_CARD_INDICES,GL_UNSIGNED_SHORT,NULL,num);
    R_AvfxObjectShadows_FlashlightRecord(0);
    GL_GpuTimerMarkWork(1);c.batchesDrawn++;c.trisDrawn+=cards*2*num;
    qglUniform1f(qglGetUniformLocation(p,"u_object_flashlight"),0);
}

void R_AvfxGrass_Draw(void)
{
    if (!gl_static.avfx_grass_pass_supported)
        return;
    /* World geometry only — never for a worldless sub-refdef (menu 3D previews). */
    if (glr.fd.rdflags & RDF_NOWORLDMODEL)
        return;
    if (!glr.fd.num_avfx_grass || !glr.fd.avfx_grass)
        return;
    if (!R_AvfxGrass_BindIfNeeded())
        return;

    /* TZ 2026-07-30 (Performance & Budget HUD) - grass owns a dedicated
     * instanced draw, so its cost can be attributed honestly instead of being
     * folded into "shared with world".  This TIMES the existing pass; it adds
     * no pass and changes no draw.  Both gates cost one branch when nobody is
     * measuring. */
    const bool perf_timing = R_PerfTelemetry_CpuTimingWanted();
    const uint64_t perf_t0 = perf_timing ? Sys_Microseconds() : 0;
    const bool perf_gpu = GL_GpuTimerBeginScoped(GPUT_AVFX_GRASS);

    int num = glr.fd.num_avfx_grass;

    /* Quality+density choose how many cards each safe cluster contains. */
    float packed_lod = glr.fd.avfx_grass[0].lod;
    int tier = (int)floorf(packed_lod + 0.001f);
    if (tier < 0) tier = 0;
    if (tier > 3) tier = 3;
    int cards = (int)(fmodf(packed_lod, 1.0f) * 100.0f + 0.5f);
    if (cards < 1) cards = 1;
    if (cards > GRASS_MAX_CARDS) cards = GRASS_MAX_CARDS;

    grass_upload_instances(num);

    /* ---- resolve per-frame wind + albedo (live cvars; self-healing lookups) ---- */
    float wind_on   = grass_cvar_integer_(&s_cv_wind, "cl_avfx_surface_grass_wind", 1) ? 1.0f : 0.0f;
    float wind_ang  = grass_cvar_value_(&s_cv_wind_angle,    "cl_avfx_surface_grass_wind_angle",     0.0f);
    float wind_str  = grass_cvar_value_(&s_cv_wind_strength, "cl_avfx_surface_grass_wind_strength",  0.55f);
    float wind_spd  = grass_cvar_value_(&s_cv_wind_speed,    "cl_avfx_surface_grass_wind_speed",     1.0f);
    float wind_turb = grass_cvar_value_(&s_cv_wind_turb,     "cl_avfx_surface_grass_wind_turbulence",0.35f);
    float wind[4] = {
        wind_ang * (M_PIf / 180.0f),   /* deg -> rad */
        wind_on * wind_str,
        wind_spd,
        wind_turb,
    };
    float base_color[4] = {
        grass_cvar_value_(&s_cv_color_r, "cl_avfx_surface_grass_color_r", 0.30f),
        grass_cvar_value_(&s_cv_color_g, "cl_avfx_surface_grass_color_g", 0.55f),
        grass_cvar_value_(&s_cv_color_b, "cl_avfx_surface_grass_color_b", 0.18f),
        1.0f,
    };
    float color_var = grass_cvar_value_(&s_cv_color_var,
        "cl_avfx_surface_grass_color_variation", 0.35f);
    if (color_var < 0.0f) color_var = 0.0f;
    if (color_var > 1.0f) color_var = 1.0f;
    float viewport[2] = {
        (float)(glr.scene_width > 0 ? glr.scene_width : glr.fd.width),
        (float)(glr.scene_height > 0 ? glr.scene_height : glr.fd.height)
    };
    if (viewport[0] < 1.0f) viewport[0] = 1.0f;
    if (viewport[1] < 1.0f) viewport[1] = 1.0f;
    bool lod_enabled = grass_cvar_integer_(&s_cv_lod,
        "cl_avfx_surface_grass_lod", 1) != 0;
    int aa_level = grass_cvar_integer_(&s_cv_antialiasing,
        "cl_avfx_surface_grass_antialiasing", 3);
    if (aa_level < 0) aa_level = 0;
    if (aa_level > 7) aa_level = 7;
    bool antialiasing = aa_level > 0;
    float width_floor[2] = {
        lod_enabled ? 0.80f : 1.35f,
        lod_enabled ? 4.0f : 64.0f
    };
    const float cover_range[2] = { 768.0f, 1152.0f };

    /* ---- program + VAO ---- */
    qglUseProgram(gl_static.avfx_grass_pass_program);
    qglBindVertexArray(gl_static.avfx_grass_pass_vao);

    qglUniformMatrix4fv(gl_static.avfx_grass_pass_loc_u_proj, 1, GL_FALSE, gls.proj_matrix);
    qglUniformMatrix4fv(gl_static.avfx_grass_pass_loc_u_view, 1, GL_FALSE, glr.viewmatrix);
    qglUniform1f(gl_static.avfx_grass_pass_loc_u_time, glr.fd.time);
    qglUniform4fv(gl_static.avfx_grass_pass_loc_u_wind, 1, wind);
    qglUniform1f(gl_static.avfx_grass_pass_loc_u_lift, 0.30f);   /* wu along surface normal */
    qglUniform1f(gl_static.avfx_grass_pass_loc_u_bend, 0.30f);
    qglUniform2fv(gl_static.avfx_grass_pass_loc_u_viewport, 1, viewport);
    qglUniform2fv(gl_static.avfx_grass_pass_loc_u_width_floor, 1, width_floor);
    qglUniform3fv(gl_static.avfx_grass_pass_loc_u_cam_pos, 1, glr.fd.vieworg);
    qglUniform2fv(gl_static.avfx_grass_pass_loc_u_cover_range, 1, cover_range);
    qglUniform1f(gl_static.avfx_grass_pass_loc_u_color_var, color_var);
    qglUniform4fv(gl_static.avfx_grass_pass_loc_u_base_color, 1, base_color);
    qglUniform4fv(gl_static.avfx_grass_pass_loc_u_fog_color, 1, gls.u_block.fog_color);
    qglUniform1f(gl_static.avfx_grass_pass_loc_u_fog_on,
                 (glr.fog_bits & GLS_FOG_GLOBAL) ? 1.0f : 0.0f);
    qglUniform1f(gl_static.avfx_grass_pass_loc_u_aa_level, (float)aa_level);

    float grass_celestial[4];
    CL_AVFX_GetGrassCelestialLighting(grass_celestial);
    float light_p0[4] = {
        grass_cvar_integer_(&s_cv_lighting, "cl_avfx_surface_grass_lighting", 1) ? 1.0f : 0.0f,
        Q_clipf(grass_cvar_value_(&s_cv_light_static_strength,
            "cl_avfx_surface_grass_light_static_strength", 1.0f), 0.0f, 2.0f),
        Q_clipf(grass_cvar_value_(&s_cv_light_min_brightness,
            "cl_avfx_surface_grass_light_min_brightness", 0.02f), 0.0f, 1.0f),
        Q_clipf(grass_cvar_value_(&s_cv_light_local_lift,
            "cl_avfx_surface_grass_light_local_lift", 1.0f), 0.0f, 2.0f),
    };
    float light_p1[4] = {
        grass_cvar_integer_(&s_cv_light_flashlight,
            "cl_avfx_surface_grass_light_flashlight", 1)
            ? Q_clipf(grass_cvar_value_(&s_cv_light_flashlight_strength,
                "cl_avfx_surface_grass_light_flashlight_strength", 1.0f), 0.0f, 2.0f) : 0.0f,
        grass_cvar_integer_(&s_cv_light_lightning,
            "cl_avfx_surface_grass_light_lightning", 1)
            ? Q_clipf(grass_cvar_value_(&s_cv_light_lightning_strength,
                "cl_avfx_surface_grass_light_lightning_strength", 1.0f), 0.0f, 2.0f) : 0.0f,
        grass_cvar_integer_(&s_cv_light_dynamic,
            "cl_avfx_surface_grass_light_dynamic", 1)
            ? Q_clipf(grass_cvar_value_(&s_cv_light_dynamic_strength,
                "cl_avfx_surface_grass_light_dynamic_strength", 1.0f), 0.0f, 2.0f) : 0.0f,
        Q_clipf(grass_cvar_value_(&s_cv_light_dynamic_color,
            "cl_avfx_surface_grass_light_dynamic_color", 1.0f), 0.0f, 2.0f),
    };
    float light_p2[4] = {
        grass_cvar_integer_(&s_cv_light_emissive,
            "cl_avfx_surface_grass_light_emissive", 1)
            ? Q_clipf(grass_cvar_value_(&s_cv_light_emissive_strength,
                "cl_avfx_surface_grass_light_emissive_strength", 1.0f), 0.0f, 2.0f) : 0.0f,
        Q_clipf(grass_cvar_value_(&s_cv_light_emissive_color,
            "cl_avfx_surface_grass_light_emissive_color", 1.0f), 0.0f, 2.0f),
        0.0f, 0.0f,
    };
    if (s_loc_grass_celestial >= 0) qglUniform4fv(s_loc_grass_celestial, 1, grass_celestial);
    if (s_loc_grass_light_p0 >= 0) qglUniform4fv(s_loc_grass_light_p0, 1, light_p0);
    if (s_loc_grass_light_p1 >= 0) qglUniform4fv(s_loc_grass_light_p1, 1, light_p1);
    if (s_loc_grass_light_p2 >= 0) qglUniform4fv(s_loc_grass_light_p2, 1, light_p2);
    if (s_loc_ll_origins >= 0) qglUniform4fv(s_loc_ll_origins, 8,
        (const GLfloat *)gls.u_block.avfx_lightning_local_origins);
    if (s_loc_ll_strength >= 0) qglUniform4fv(s_loc_ll_strength, 8,
        (const GLfloat *)gls.u_block.avfx_lightning_local_strength);
    if (s_loc_ll_meta >= 0) qglUniform4fv(s_loc_ll_meta, 1,
        gls.u_block.avfx_lightning_local_meta);
    if (s_loc_dl_origins >= 0) qglUniform4fv(s_loc_dl_origins, 16,
        (const GLfloat *)gls.u_block.gl_dynamic_local_origins);
    if (s_loc_dl_colors >= 0) qglUniform4fv(s_loc_dl_colors, 16,
        (const GLfloat *)gls.u_block.gl_dynamic_local_colors);
    if (s_loc_dl_meta >= 0) qglUniform4fv(s_loc_dl_meta, 1,
        gls.u_block.gl_dynamic_local_meta);
    if (s_loc_fl_origin_range >= 0) qglUniform4fv(s_loc_fl_origin_range, 1,
        gls.u_block.avfx_flashlight_origin_range);
    if (s_loc_fl_dir_cone >= 0) qglUniform4fv(s_loc_fl_dir_cone, 1,
        gls.u_block.avfx_flashlight_dir_cone);
    if (s_loc_fl_color_intensity >= 0) qglUniform4fv(s_loc_fl_color_intensity, 1,
        gls.u_block.avfx_flashlight_color_intensity);
    if (s_loc_fl_softness >= 0) qglUniform4fv(s_loc_fl_softness, 1,
        gls.u_block.avfx_flashlight_softness_extras);
    if (s_loc_em_map_origins >= 0) qglUniform4fv(s_loc_em_map_origins, 32,
        (const GLfloat *)gls.u_block.avfx_emissive_map_origins);
    if (s_loc_em_map_colors >= 0) qglUniform4fv(s_loc_em_map_colors, 32,
        (const GLfloat *)gls.u_block.avfx_emissive_map_colors);
    if (s_loc_em_map_meta >= 0) qglUniform4fv(s_loc_em_map_meta, 1,
        gls.u_block.avfx_emissive_map_meta);
    if (s_loc_em_spawn_origins >= 0) qglUniform4fv(s_loc_em_spawn_origins, 16,
        (const GLfloat *)gls.u_block.avfx_emissive_spawn_origins);
    if (s_loc_em_spawn_colors >= 0) qglUniform4fv(s_loc_em_spawn_colors, 16,
        (const GLfloat *)gls.u_block.avfx_emissive_spawn_colors);
    if (s_loc_em_spawn_meta >= 0) qglUniform4fv(s_loc_em_spawn_meta, 1,
        gls.u_block.avfx_emissive_spawn_meta);

    /* Analytic edge coverage uses ordinary alpha blend even when the active
     * HDR/postprocess scene FBO is single-sampled.  Interior pixels remain
     * alpha=1; depth writes keep the nearest tuft authoritative. */
    qglEnable(GL_DEPTH_TEST);
    qglDepthFunc(GL_LEQUAL);
    qglDepthMask(GL_TRUE);
    GL_DepthRange(0.0f, 1.0f);
    qglEnable(GL_BLEND);
    qglBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    qglDisable(GL_CULL_FACE);
    qglDisable(GL_STENCIL_TEST);
    qglDisable(GL_POLYGON_OFFSET_FILL);
    qglColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);

    /* Raw pass bypasses GL_StateBits: route back to COLOR0 only so a live volfog
     * MRT draw-buffer list (native win32wgl, sticky per-FBO) can't corrupt the
     * grass output / volfog packed depth. */
    R_AvfxBindSceneColorDrawBuffer_();

    float shadow_strength=Cvar_VariableValue("cl_avfx_surface_grass_shadow_strength");
    if(shadow_strength>0 && R_AvfxObjectShadows_Begin(shadow_strength,gl_static.avfx_grass_pass_program)){
        const GLfloat jitter[2]={0,0};
        qglUniform2fv(gl_static.avfx_grass_pass_loc_u_jitter_px,1,jitter);
        qglUniform1f(gl_static.avfx_grass_pass_loc_u_pass_mode,1);
        qglDrawElementsInstanced(GL_TRIANGLES,cards*GRASS_CARD_INDICES,GL_UNSIGNED_SHORT,NULL,num);
        R_AvfxObjectShadows_RecordDraw(0);
        GL_GpuTimerMarkWork(1);c.batchesDrawn++;c.trisDrawn+=cards*2*num;
        R_AvfxObjectShadows_End();
    }
    qglUniform1f(qglGetUniformLocation(gl_static.avfx_grass_pass_program,"u_object_shadow"),0);
    uint64_t draw_t0 = Sys_Microseconds();
    int actual_samples = 1;
    bool drew_ssaa = false;
    if (antialiasing && qglBlitFramebuffer) {
        GLint saved_vp[4] = {
            gls.viewport[0], gls.viewport[1], gls.viewport[2], gls.viewport[3]
        };
        GLuint saved_fbo = gls.framebuffer;
        actual_samples = aa_level + 1; /* menu: 2x..8x */
        int ssaa_w = glr.scene_width > 0 ? glr.scene_width : glr.fd.width;
        int ssaa_h = glr.scene_height > 0 ? glr.scene_height : glr.fd.height;
        drew_ssaa = grass_draw_ssaa_(cards, num, actual_samples,
                                     ssaa_w, ssaa_h, saved_fbo, saved_vp);
    }
    if (!drew_ssaa) {
        actual_samples = 1;
        R_AvfxBindSceneColorDrawBuffer_();
        grass_draw_sample_(cards, num, antialiasing, 0.0f, 0.0f);
    }
    unsigned draw_us = (unsigned)(Sys_Microseconds() - draw_t0);

    c.trisDrawn += (cards * 2 + 2 + (antialiasing ? cards * 2 : 0))
                 * num * actual_samples;
    if (drew_ssaa)
        c.trisDrawn += cards * 2 * num; /* canonical depth-only sample */

    /* One-shot post-draw program-binary persistence (S-MAT-A pattern): if the
     * FIRST real production draw stalled long enough to be a lazy ANGLE-D3D11
     * pixel-executable variant compile, capture it once so the next launch is
     * warm.  Never fires on a warm-cache (from_binary) launch, and the static
     * guard makes it once-per-process (a failed/no-op save never retries). */
    {
        static bool s_variant_saved = false;
        if (!s_variant_saved && num > 0 && draw_us > GRASS_VARIANT_SAVE_US
         && !gl_static.avfx_grass_pass_from_binary && gl_static.avfx_grass_pass_program) {
            s_variant_saved = true;
            GL_ShaderBinarySaveNamed("avfx_grass_pass", gl_static.avfx_grass_pass_program,
                                     grass_pass_vs, grass_pass_fs);
            Com_Printf("AVFX grass: post-draw program binary saved after %u us first-draw stall\n",
                       draw_us);
        }
    }

    /* ---- restore renderer defaults after the raw pass (mirror the stars pass) ----
     * Not an exact previous-state restore: qglGet* would resurrect the ANGLE
     * sky-freeze class.  Return to the sane baseline, then dirty the engine's
     * cached GL state so the next normal draw re-emits its own bits. */
    qglUseProgram(0);
    qglBindVertexArray(0);
    qglBindBuffer(GL_ARRAY_BUFFER, 0);
    qglBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);

    qglDepthMask(GL_TRUE);
    qglDepthFunc(GL_LEQUAL);
    GL_DepthRange(0.0f, 1.0f);
    qglEnable(GL_DEPTH_TEST);

    qglDisable(GL_BLEND);
    if (qglBlendEquation)
        qglBlendEquation(GL_FUNC_ADD);
    qglBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    qglFrontFace(GL_CW);
    qglCullFace(GL_BACK);
    qglEnable(GL_CULL_FACE);
    qglDisable(GL_POLYGON_OFFSET_FILL);
    qglPolygonOffset(0.0f, 0.0f);
    qglColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    qglActiveTexture(GL_TEXTURE0);

    /* Engine's cached GL state is stale after the raw pass; force a clean
     * re-emit by the next normal draw path. */
    gls.currentva = VA_NONE;
    gls.array_bits = 0;
    GL_InvalidateStateBits();
    for (int b = 0; b < GLB_COUNT; b++)
        gls.currentbuffer[b] = 0;
    gls.u_block_dirty = true;
    gls.server_tmu = TMU_TEXTURE;
    for (int tmu = 0; tmu < MAX_TMUS; tmu++)
        gls.texnums[tmu] = 0;
    GL_StateBits(GLS_DEFAULT);
    GL_ArrayBits(GLA_NONE);

    GL_GpuTimerEndScoped(perf_gpu);
    if (perf_timing)
        R_PerfTelemetry_PublishProducer(Q2PX_PERF_PROD_GRASS,
                                        Sys_Microseconds() - perf_t0,
                                        glr.fd.num_avfx_grass);
}
