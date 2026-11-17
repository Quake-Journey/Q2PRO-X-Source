/*
Copyright (C) 2026 Q2PRO-X

One generated-GLSL source of truth for rain-puddle and Contact-blood scene SSR.

The two callers retain their own material colour, Fresnel, strength, quality
controls and blend policy.  This literal owns only receiver eligibility,
snapshot projection, packed-depth tracing/refinement, strict miss behaviour,
screen-edge confidence, LOD and optical sample distortion.
*/

#pragma once

#include "common/q2prox_liquid_reflection.h"

/* Hard anti-wallhack invariant: a Contact stain may remain visible on any
 * receiver, but only the documented rain-puddle floor class owns scene SSR. */
#define Q2PX_AVFX_PUDDLE_SSR_GLSL                                      \
    "vec4 q2px_avfx_puddle_ssr(\n"                                    \
    "    sampler2D color_tex, sampler2D depth_tex,\n"                \
    "    mat4 snapshot_vp, vec3 world_pos, vec3 reflected_dir,\n"     \
    "    vec3 receiver_normal, vec3 view_origin,\n"                  \
    "    float z_near, float z_far, int quality,\n"                  \
    "    float lod_world_units, float march_quality,\n"               \
    "    vec2 distort_uv_scale, float distort_speed,\n"                \
    "    float time_seconds) {\n"                                      \
    "  if (receiver_normal.z <= "                                     \
        Q2PX_PUDDLE_REFLECTION_MIN_NORMAL_Z_GLSL                       \
        ") return vec4(0.0);\n"                                        \
    "  if (reflected_dir.z <= 0.02) return vec4(0.0);\n"              \
    "  int q = clamp(quality, 0, 3);\n"                                 \
    "  float zn = max(z_near, 0.5);\n"                                 \
    "  float zf = max(z_far, zn + 1.0);\n"                              \
    "  float mq = march_quality > 0.0 ? march_quality : 1.0;\n"       \
    "  int max_steps = max(12, int(float(18 + q * 24) * mq));\n"           \
    "  float step_world = 11.0 - float(q) * 2.0;\n"                        \
    "  float thickness = 46.0 - float(q) * 9.0;\n"                         \
    "  int refine_steps = 4 + q * 2;\n"                                     \
    "  float lod_factor = 1.0;\n"                                        \
    "  if (lod_world_units > 0.0) {\n"                                  \
    "    float lod_distance = distance(world_pos, view_origin);\n"         \
    "    float lod_start = lod_world_units * 0.70;\n"                    \
    "    lod_factor = lod_distance <= lod_start ? 1.0\n"                  \
    "      : (lod_distance >= lod_world_units ? 0.0\n"                    \
    "      : 1.0 - (lod_distance - lod_start)\n"                          \
    "      / max(lod_world_units - lod_start, 0.0001));\n"                \
    "  }\n"                                                               \
    "  if (lod_factor <= 0.001) return vec4(0.0);\n"                    \
    "  float found = 0.0;\n"                                             \
    "  vec2 hit_uv = vec2(0.5);\n"                                        \
    "  float previous_t = 0.0;\n"                                        \
    "  for (int si = 1; si <= 90; ++si) {\n"                              \
    "    if (si > max_steps) break;\n"                                  \
    "    float march_t = float(si) * step_world;\n"                        \
    "    vec3 sample_world = world_pos + reflected_dir * march_t;\n"      \
    "    vec4 projected = snapshot_vp * vec4(sample_world, 1.0);\n"       \
    "    if (projected.w <= 0.0001) break;\n"                            \
    "    vec3 ndc = projected.xyz / projected.w;\n"                       \
    "    vec2 uv = ndc.xy * 0.5 + 0.5;\n"                                \
    "    if (any(lessThan(uv, vec2(0.0)))\n"                            \
    "        || any(greaterThan(uv, vec2(1.0)))) break;\n"                \
    "    float ray_win = ndc.z * 0.5 + 0.5;\n"                         \
    "    float scene_win = dot(texture(depth_tex, uv).rgb,\n"               \
    "        vec3(1.0, 1.0/255.0, 1.0/65025.0));\n"                     \
    "    if (scene_win >= 0.99995) { previous_t = march_t; continue; }\n" \
    "    float ray_linear = (2.0 * zn * zf)\n"                            \
    "      / (zf + zn - (ray_win * 2.0 - 1.0) * (zf - zn));\n"          \
    "    float scene_linear = (2.0 * zn * zf)\n"                          \
    "      / (zf + zn - (scene_win * 2.0 - 1.0) * (zf - zn));\n"        \
    "    float delta = ray_linear - scene_linear;\n"                      \
    "    if (delta > 0.0 && delta < thickness) {\n"                       \
    "      float lo = previous_t;\n"                                      \
    "      float hi = march_t;\n"                                         \
    "      hit_uv = uv;\n"                                                  \
    "      for (int sb = 0; sb < 10; ++sb) {\n"                           \
    "        if (sb >= refine_steps) break;\n"                             \
    "        float midpoint_t = 0.5 * (lo + hi);\n"                       \
    "        vec4 midpoint_projected = snapshot_vp * vec4(\n"               \
    "            world_pos + reflected_dir * midpoint_t, 1.0);\n"           \
    "        vec3 midpoint_ndc = midpoint_projected.xyz\n"                  \
    "            / max(midpoint_projected.w, 0.0001);\n"                   \
    "        vec2 midpoint_uv = midpoint_ndc.xy * 0.5 + 0.5;\n"             \
    "        float midpoint_win = midpoint_ndc.z * 0.5 + 0.5;\n"            \
    "        float midpoint_scene_win = dot(\n"                            \
    "            texture(depth_tex, midpoint_uv).rgb,\n"                      \
    "            vec3(1.0, 1.0/255.0, 1.0/65025.0));\n"                 \
    "        float midpoint_linear = (2.0 * zn * zf)\n"                    \
    "          / (zf + zn - (midpoint_win * 2.0 - 1.0) * (zf - zn));\n"  \
    "        float midpoint_scene_linear = (2.0 * zn * zf)\n"              \
    "          / (zf + zn - (midpoint_scene_win * 2.0 - 1.0)\n"        \
    "             * (zf - zn));\n"                                          \
    "        if (midpoint_linear - midpoint_scene_linear > 0.0) {\n"      \
    "          hi = midpoint_t;\n"                                         \
    "          hit_uv = midpoint_uv;\n"                                    \
    "        } else {\n"                                                   \
    "          lo = midpoint_t;\n"                                         \
    "        }\n"                                                          \
    "      }\n"                                                            \
    "      found = 1.0;\n"                                                \
    "      break;\n"                                                      \
    "    }\n"                                                              \
    "    previous_t = march_t;\n"                                        \
    "  }\n"                                                                \
    "  if (found < 0.5) return vec4(0.0);\n"                             \
    "  vec2 sample_uv = hit_uv;\n"                                        \
    "  if (any(greaterThan(abs(distort_uv_scale), vec2(0.0000001)))) {\n"  \
    "    float phase = time_seconds * clamp(distort_speed, 0.0, 10.0);\n" \
    "    vec2 warp_pos = world_pos.xy;\n"                                 \
    "    vec2 warp = vec2(\n"                                             \
    "      sin(warp_pos.x*0.045 + warp_pos.y*0.030 + phase*0.9)\n"       \
    "        + sin(warp_pos.y*0.038 - warp_pos.x*0.026 + phase*0.7),\n"   \
    "      cos(warp_pos.y*0.045 - warp_pos.x*0.030 + phase*0.8)\n"       \
    "        + cos(warp_pos.x*0.038 + warp_pos.y*0.026 + phase*0.6));\n"  \
    "    sample_uv = clamp(hit_uv + distort_uv_scale * warp,\n"             \
    "                      vec2(0.0), vec2(1.0));\n"                       \
    "  }\n"                                                                \
    "  vec3 hit_color = texture(color_tex, sample_uv).rgb;\n"             \
    "  vec2 edge_coord = abs(hit_uv - 0.5) * 2.0;\n"                     \
    "  float edge = 1.0 - smoothstep(0.82, 1.0,\n"                       \
    "      max(edge_coord.x, edge_coord.y));\n"                          \
    "  return vec4(hit_color, found * edge * lod_factor);\n"              \
    "}\n"
