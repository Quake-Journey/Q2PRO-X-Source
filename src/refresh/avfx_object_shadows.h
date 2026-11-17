/* Surface Objects contour-contact shadows. GPL-2.0-or-later. */
#pragma once

/* One immutable receiver-depth snapshot per actual view, before any plants.
 * All disabled: no allocation, copy, shader setup or draw. */
void R_AvfxObjectShadows_PrepareView(void);
bool R_AvfxObjectShadows_SunActive(void);
bool R_AvfxObjectShadows_Begin(float strength, GLuint program);
void R_AvfxObjectShadows_End(void);
void R_AvfxObjectShadows_Shutdown(void);
void R_AvfxObjectShadows_RecordDraw(int category);
void R_AvfxObjectShadows_Info(void);
bool R_AvfxObjectShadows_FlashlightWanted(void);
bool R_AvfxObjectShadows_FlashlightBegin(float amount, GLuint program, const mat4_t vp);
void R_AvfxObjectShadows_FlashlightRecord(int category);
void R_AvfxObjectShadows_FlashlightReset(void);
void R_AvfxObjectShadows_FlashlightMeta(vec4_t meta);
void R_AvfxGrass_DrawFlashlight(const mat4_t vp);
void R_AvfxFoliage_DrawFlashlight(const mat4_t vp);

/* Shared by the production grass and foliage shaders. Projection is a local
 * contact silhouette, not a replacement for source-specific shadow maps.
 * Its world-anchored basis never depends on the eye or instance randomness. */
#define OBJECT_SHADOW_VS \
    "uniform float u_object_shadow;\n" \
    "uniform vec4 u_object_shadow_sun;\n" \
    "uniform float u_object_flashlight;\n" \
    "uniform mat4 u_object_flash_vp;\n" \
    "out vec2 v_object_shadow_clip;\n" \
    "vec3 object_shadow_project(vec3 p, vec3 root, vec3 n) {\n" \
    "  vec3 axis=abs(n.z)<0.9?vec3(0,0,1):vec3(1,0,0);\n" \
    "  vec3 u=normalize(axis-n*dot(axis,n)), v=cross(n,u);\n" \
    "  vec3 tilt=u*0.35+v*0.2;\n" \
    "  float facing=dot(u_object_shadow_sun.xyz,n);\n" \
    "  if(n.z>=0.5 && u_object_shadow_sun.w>0.0 && facing>0.0) {\n" \
    "    vec3 tangent=(u_object_shadow_sun.xyz-n*facing)/max(facing,0.0001);\n" \
    "    tangent*=min(1.0,3.0*inversesqrt(max(dot(tangent,tangent),0.0001)));\n" \
    "    tilt=mix(tilt,tangent,u_object_shadow_sun.w);\n" \
    "  }\n" \
    "  return p-(n+tilt)*dot(p-root,n);\n" \
    "}\n"

/* Keep receiver depth independent of polygon offset. gl_FragCoord.z already
 * contains the raster bias, so comparing it with the captured world makes
 * steep/camera-moving contours disappear. Perspective interpolation of clip
 * z,w and their ratio recovers the unbiased window depth on GL and GLES.
 * No gl_FragDepth writes: ordinary plant shading retains early depth tests. */
#define OBJECT_SHADOW_FS \
    "uniform float u_object_shadow;\n" \
    "uniform float u_object_flashlight;\n" \
    "uniform vec4 u_object_flash_origin, u_object_flash_dir;\n" \
    "vec4 object_flashlight_depth(vec3 world) {\n" \
    "  vec3 ray=world-u_object_flash_origin.xyz;\n" \
    "  float distance=length(ray);\n" \
    "  if(distance<=0.0001 || distance>=u_object_flash_origin.w ||\n" \
    "     dot(ray/distance,u_object_flash_dir.xyz)<u_object_flash_dir.w) discard;\n" \
    "  vec3 enc=fract(min(gl_FragCoord.z,0.9999999)*vec3(1,255,65025));\n" \
    "  enc.xy-=enc.yz/255.0;\n" \
    "  return vec4(enc,u_object_flashlight);\n" \
    "}\n" \
    "uniform sampler2D u_object_shadow_depth;\n" \
    "in vec2 v_object_shadow_clip;\n" \
    "bool object_shadow_receiver() {\n" \
    "  float d=texelFetch(u_object_shadow_depth,ivec2(gl_FragCoord.xy),0).r;\n" \
    "  float z=0.5*(v_object_shadow_clip.x/v_object_shadow_clip.y)+0.5;\n" \
    "  float tolerance=2.0/16777215.0+1.25*max(abs(dFdx(z)),abs(dFdy(z)));\n" \
    "  return d<1.0 && abs(d-z)<=tolerance;\n" \
    "}\n"
