/*
Copyright (C) 2026 Q2PRO-X

AVFX Far-Sky Visibility — shared GLSL source (Codex Package 2 Blocker H).

Celestial-body matter (Moon dust, Earth atmosphere/water/rock, future Sun plasma)
is FAR-SKY matter: it lives at sky infinity, behind the nearer atmospheric cloud
layer.  Every foreground cloud it passes behind must attenuate it, in the main
view, mirror captures, puddles and BSP water alike.

This header is the ONE shared transmittance source (Codex "refactor the shared GLSL
density source once; do not copy a second approximation").  It is included verbatim
into every consumer program (the consumption grain shader and the planet-reflection
composite), so all bodies and all receivers share one identity.

Interfaces (body-generic, no per-body state):

    float AvfxFarSkyTransmittance(vec3 world_dir)   // 1 = clear, ->0 through opaque cloud
    float AvfxFarSkyWorldRayTransmittance(vec3 ray_origin, vec3 world_dir)

`world_dir` is the unit world-space direction of the far-sky matter (the grain
direction in the main/mirror draw, the final distorted reflected ray R in a wet
receiver).  The legacy procedural sky-cloud amount is purely direction-based, so
the same call is correct from any origin (main camera, reflected mirror camera,
puddle/water fragment) without knowing which.

Cloud-off (intensity 0) returns exact identity T=1 and adds no work.

Uniforms the consumer program must declare and feed from `gls.u_block.avfx_sky_clouds`
and the shader clock:

    uniform float u_time;
    uniform vec4  u_farsky_sky_clouds;   // .x intensity(0=off) .y drift speed .z density bias

The first function is the origin-independent legacy layer.  The second is the
volumetric world-ray adapter used when no matching screen-space cloud buffer exists
(reflected mirror camera, puddles and BSP water).  Its density helpers are also
injected into shader.c, so the visible sky and every reflected consumer evaluate
one production density source rather than copied approximations.
*/
#ifndef AVFX_FARSKY_GLSL_H
#define AVFX_FARSKY_GLSL_H

/* Verbatim copy of shader.c q2prox_avfx_sky_cloud_amount() (u_avfx_sky_clouds ->
 * u_farsky_sky_clouds for the standalone programs) plus the transmittance wrapper.
 * Keep bit-identical to the sky shader's legacy cloud amount. */
/* The consumer program must declare `uniform float u_time;` itself (the planet
 * composite already has one); this macro adds only the cloud params + functions. */
#define AVFX_FARSKY_TRANSMITTANCE_GLSL \
    "uniform vec4  u_farsky_sky_clouds;\n" \
    "float q2prox_avfx_sky_cloud_amount(vec3 d) {\n" \
    "    float t = u_time * 0.020 * u_farsky_sky_clouds.y;\n" \
    "    vec3 swirl = vec3(sin(d.x*1.3+t*0.7), sin(d.y*1.7+t*0.5), sin(d.z*0.9+t*0.6));\n" \
    "    vec3 dn = d + swirl * 0.40;\n" \
    "    float n1 = sin(dn.x*4.0+dn.y*3.0+t)*sin(dn.z*5.0+t*0.8)*0.5+0.5;\n" \
    "    float n2 = sin(dn.x*8.5+dn.y*7.0-t*1.3)*sin(dn.z*6.5-t*0.6)*0.5+0.5;\n" \
    "    float n3 = sin(dn.x*13.0+dn.y*11.0+t*0.9)*sin(dn.z*9.5+t*1.1)*0.5+0.5;\n" \
    "    float n  = n1*0.55 + n2*0.30 + n3*0.15;\n" \
    "    return smoothstep(0.40 - u_farsky_sky_clouds.z, 0.78 - u_farsky_sky_clouds.z, n);\n" \
    "}\n" \
    "float AvfxFarSkyTransmittance(vec3 world_dir) {\n" \
    "    float amt = clamp(q2prox_avfx_sky_cloud_amount(world_dir), 0.0, 1.0);\n" \
    "    return clamp(1.0 - amt * clamp(u_farsky_sky_clouds.x, 0.0, 1.0), 0.0, 1.0);\n" \
    "}\n"

/* Production volumetric density module.  The surrounding shader owns the listed
 * uniforms/samplers; both the normal sky raymarch and the far-sky world-ray adapter
 * call these exact functions. */
#define AVFX_VOLCLOUDS_PROCEDURAL_COMMON_GLSL \
    "float q2prox_volclouds_hash_shared(vec3 p) {\n" \
    "    vec3 p3=fract(p*vec3(0.1031,0.1030,0.0973)); p3+=dot(p3,p3.yxz+33.33); return fract((p3.x+p3.y)*p3.z);\n" \
    "}\n" \
    "float q2prox_volclouds_value_noise_shared(vec3 p) {\n" \
    "    vec3 i=floor(p), f=fract(p); f=f*f*(3.0-2.0*f);\n" \
    "    float c000=q2prox_volclouds_hash_shared(i), c100=q2prox_volclouds_hash_shared(i+vec3(1,0,0));\n" \
    "    float c010=q2prox_volclouds_hash_shared(i+vec3(0,1,0)), c110=q2prox_volclouds_hash_shared(i+vec3(1,1,0));\n" \
    "    float c001=q2prox_volclouds_hash_shared(i+vec3(0,0,1)), c101=q2prox_volclouds_hash_shared(i+vec3(1,0,1));\n" \
    "    float c011=q2prox_volclouds_hash_shared(i+vec3(0,1,1)), c111=q2prox_volclouds_hash_shared(i+vec3(1,1,1));\n" \
    "    return mix(mix(mix(c000,c100,f.x),mix(c010,c110,f.x),f.y),mix(mix(c001,c101,f.x),mix(c011,c111,f.x),f.y),f.z);\n" \
    "}\n" \
    "float q2prox_volclouds_fbm_shared(vec3 p) { return q2prox_volclouds_value_noise_shared(p)*0.625+q2prox_volclouds_value_noise_shared(p*2.05)*0.250+q2prox_volclouds_value_noise_shared(p*4.13)*0.125; }\n" \
    "float q2prox_volclouds_cloud_fbm_shared(vec3 p) {\n" \
    "    float v0=q2prox_volclouds_value_noise_shared(p),v1=q2prox_volclouds_value_noise_shared(p*2.05),v2=q2prox_volclouds_value_noise_shared(p*4.13);\n" \
    "    float sm=v0*0.625+v1*0.250+v2*0.125; float bi=(1.0-abs(v0*2.0-1.0))*0.625+(1.0-abs(v1*2.0-1.0))*0.250+(1.0-abs(v2*2.0-1.0))*0.125; return mix(sm,bi,0.42);\n" \
    "}\n"

#define AVFX_VOLCLOUDS_RICH_COMMON_GLSL \
    "float q2prox_volclouds_remap_shared(float v,float ol,float oh,float nl,float nh) { return nl+clamp((v-ol)/(oh-ol),0.0,1.0)*(nh-nl); }\n" \
    "float q2prox_volclouds_density_shared(vec3 shapePos,vec3 detailPos,float ht,float cov,float eros,float cloudType) {\n" \
    "    vec4 sh=texture(u_avfx_cloud_shape,shapePos); float base=sh.r*(0.62+0.60*sh.b); float covL=clamp(cov*(0.55+0.95*sh.a),0.0,1.0);\n" \
    "    float botEnd=mix(0.05,0.14,cloudType),topStart=mix(0.30,0.55,cloudType); base*=clamp(ht/max(botEnd,0.001),0.0,1.0)*clamp((1.0-ht)/max(1.0-topStart,0.001),0.0,1.0);\n" \
    "    base=q2prox_volclouds_remap_shared(base,1.0-covL,1.0,0.0,1.0); if(base<=0.001)return 0.0;\n" \
    "    vec3 dt=texture(u_avfx_cloud_detail,detailPos).rgb; float df=dt.r*0.625+dt.g*0.25+dt.b*0.125; return clamp(q2prox_volclouds_remap_shared(base,df*eros,1.0,0.0,1.0),0.0,1.0);\n" \
    "}\n"

#define AVFX_VOLCLOUDS_LAYER_PREFIX_GLSL \
    "float q2prox_volclouds_layer_density_shared(vec3 pos,vec2 bmac,vec2 bdet,float belev,vec4 La,vec4 Lb,vec4 Lc,float detailLod,float cloudType) {\n" \
    "    if(La.w<=0.0001)return 0.0; float ht=(pos.z-La.x)/max(La.y,1.0); if(ht<=0.0||ht>=1.0)return 0.0;\n" \
    "    float op=clamp(Lb.x,0.0,2.0),ss=max(Lb.y,0.001),ds=max(Lb.z,0.001),er=Lb.w; vec2 wind=Lc.xy*(Lc.z*u_avfx_volclouds_p7.w*15.0);\n" \
    "    vec3 mp=vec3((pos.xy+wind+bmac)*(ss*(1.0/(2048.0*max(u_avfx_volclouds_p2.z,0.05)))),u_avfx_volclouds_p7.y*0.0001+belev*2.25);\n" \
    "    vec3 dp=(pos+vec3(wind+bdet,0.0))*(ds*(1.0/256.0)); dp.z+=Lc.w*0.02+u_avfx_volclouds_p7.y*0.001+belev*5.0;\n"

#define AVFX_VOLCLOUDS_LAYER_PROCEDURAL_BODY_GLSL \
    "    float cov=clamp(La.z,0.0,1.0),m=q2prox_volclouds_cloud_fbm_shared(mp); m=smoothstep(mix(0.66,0.34,cov),mix(0.66,0.34,cov)+mix(0.08,0.18,cov),m);\n" \
    "    m=max(m-q2prox_volclouds_fbm_shared(dp)*er*detailLod*(1.0-m*0.55),0.0);\n" \
    "    if(u_avfx_volclouds_p2.w>0.001)m*=mix(1.0,mix(0.82,1.18,q2prox_volclouds_value_noise_shared((pos+vec3(wind,0.0))*(1.0/512.0))),u_avfx_volclouds_p2.w*0.65*clamp(detailLod*2.0,0.0,1.0));\n" \
    "    if(u_avfx_volclouds_p3.w>0.001)m*=mix(1.0,mix(0.92,1.08,q2prox_volclouds_value_noise_shared((pos+vec3(wind,0.0))*(1.0/256.0))),u_avfx_volclouds_p3.w*0.50*clamp(detailLod*2.0,0.0,1.0));\n" \
    "    return m*smoothstep(0.04,0.16,ht)*(1.0-smoothstep(0.82,1.0,ht))*La.w*op;\n"

#define AVFX_VOLCLOUDS_LAYER_RICH_GLSL \
    AVFX_VOLCLOUDS_LAYER_PREFIX_GLSL \
    "    return q2prox_volclouds_density_shared(mp*0.25,dp*0.125,ht,clamp(La.z,0.0,1.0),er,cloudType)*La.w*op;\n" \
    "}\n"

#define AVFX_VOLCLOUDS_LAYER_PROCEDURAL_GLSL \
    AVFX_VOLCLOUDS_LAYER_PREFIX_GLSL \
    AVFX_VOLCLOUDS_LAYER_PROCEDURAL_BODY_GLSL \
    "}\n"

#define AVFX_VOLCLOUDS_LAYER_DYNAMIC_GLSL \
    AVFX_VOLCLOUDS_LAYER_PREFIX_GLSL \
    "    if(u_avfx_volclouds_temporal.z>0.5)return q2prox_volclouds_density_shared(mp*0.25,dp*0.125,ht,clamp(La.z,0.0,1.0),er,cloudType)*La.w*op;\n" \
    AVFX_VOLCLOUDS_LAYER_PROCEDURAL_BODY_GLSL \
    "}\n"

#define AVFX_VOLCLOUDS_SINGLE_PREFIX_GLSL \
    "float q2prox_volclouds_single_density_shared(vec3 pos,vec2 bside,float belev,float bband,float detailLod) {\n" \
    "    float size=max(u_avfx_volclouds_p2.z,0.05),ss=max(u_avfx_volclouds_p3.x,0.001),ds=max(u_avfx_volclouds_p3.y,0.001); vec2 wind=u_avfx_volclouds_p4.xy*(u_avfx_volclouds_p4.w*u_avfx_volclouds_p7.w*15.0);\n" \
    "    vec3 mp=vec3((pos.xy+wind+bside*(belev*bband*1536.0))*(ss*(1.0/(2048.0*size))),u_avfx_volclouds_p7.y*0.0001+belev*bband*2.25);\n" \
    "    vec3 dp=(pos+vec3(wind+bside*(belev*bband*384.0),0.0))*(ds*(1.0/256.0)); dp.z+=u_avfx_volclouds_p4.z*0.02+u_avfx_volclouds_p7.y*0.001+belev*bband*5.0;\n" \
    "    float ht=clamp((pos.z-u_avfx_volclouds_p1.x)/max(u_avfx_volclouds_p1.y,1.0),0.0,1.0);\n"

#define AVFX_VOLCLOUDS_SINGLE_PROCEDURAL_BODY_GLSL \
    "    float thr=1.0-clamp(u_avfx_volclouds_p2.x,0.0,1.0); float m=max(smoothstep(thr,1.0,q2prox_volclouds_cloud_fbm_shared(mp))-q2prox_volclouds_fbm_shared(dp)*u_avfx_volclouds_p3.z*detailLod,0.0);\n" \
    "      if(u_avfx_volclouds_p2.w>0.001)m*=mix(1.0,mix(0.82,1.18,q2prox_volclouds_value_noise_shared((pos+vec3(wind,0.0))*(1.0/512.0))),u_avfx_volclouds_p2.w*0.65);\n" \
    "      if(u_avfx_volclouds_p3.w>0.001)m*=mix(1.0,mix(0.92,1.08,q2prox_volclouds_value_noise_shared((pos+vec3(wind,0.0))*(1.0/256.0))),u_avfx_volclouds_p3.w*0.50); m*=4.0*ht*(1.0-ht);\n" \
    "    return m*u_avfx_volclouds_p0.y;\n"

#define AVFX_VOLCLOUDS_SINGLE_RICH_GLSL \
    AVFX_VOLCLOUDS_SINGLE_PREFIX_GLSL \
    "    float m=q2prox_volclouds_density_shared(mp*0.25,dp*0.125,ht,u_avfx_volclouds_p2.x,u_avfx_volclouds_p3.z,0.7);\n" \
    "    return m*u_avfx_volclouds_p0.y;\n" \
    "}\n"

#define AVFX_VOLCLOUDS_SINGLE_PROCEDURAL_GLSL \
    AVFX_VOLCLOUDS_SINGLE_PREFIX_GLSL \
    AVFX_VOLCLOUDS_SINGLE_PROCEDURAL_BODY_GLSL \
    "}\n"

#define AVFX_VOLCLOUDS_SINGLE_DYNAMIC_GLSL \
    AVFX_VOLCLOUDS_SINGLE_PREFIX_GLSL \
    "    if(u_avfx_volclouds_temporal.z>0.5) { float m=q2prox_volclouds_density_shared(mp*0.25,dp*0.125,ht,u_avfx_volclouds_p2.x,u_avfx_volclouds_p3.z,0.7); return m*u_avfx_volclouds_p0.y; }\n" \
    AVFX_VOLCLOUDS_SINGLE_PROCEDURAL_BODY_GLSL \
    "}\n"

#define AVFX_VOLCLOUDS_SHARED_DENSITY_GLSL \
    AVFX_VOLCLOUDS_PROCEDURAL_COMMON_GLSL \
    AVFX_VOLCLOUDS_RICH_COMMON_GLSL \
    AVFX_VOLCLOUDS_LAYER_DYNAMIC_GLSL \
    AVFX_VOLCLOUDS_SINGLE_DYNAMIC_GLSL

#define AVFX_VOLCLOUDS_STANDALONE_UNIFORMS_GLSL \
    "uniform vec4 u_avfx_volclouds_p0,u_avfx_volclouds_p1,u_avfx_volclouds_p2,u_avfx_volclouds_p3,u_avfx_volclouds_p4,u_avfx_volclouds_p7;\n" \
    "uniform vec4 u_avfx_volclouds_temporal,u_avfx_volclouds_layer_ctrl,u_avfx_volclouds_layers[9],u_avfx_volclouds_perf;\n" \
    "uniform highp sampler3D u_avfx_cloud_shape; uniform highp sampler3D u_avfx_cloud_detail;\n"

#define AVFX_VOLCLOUDS_WORLD_RAY_GLSL \
    AVFX_VOLCLOUDS_STANDALONE_UNIFORMS_GLSL \
    AVFX_VOLCLOUDS_SHARED_DENSITY_GLSL \
    "float AvfxFarSkyWorldRayTransmittance(vec3 ray_origin, vec3 world_dir) {\n" \
    "    if(u_avfx_volclouds_p0.x<=0.001)return 1.0; vec3 raw=normalize(world_dir); bool layers=u_avfx_volclouds_layer_ctrl.x>0.5;\n" \
    "    float base=u_avfx_volclouds_p1.x,thick=max(u_avfx_volclouds_p1.y,1.0); if(layers){base=u_avfx_volclouds_layer_ctrl.z;thick=max(u_avfx_volclouds_layer_ctrl.w-base,1.0);}\n" \
    "    float az=abs(raw.z),guardz=clamp(max(0.008,u_avfx_volclouds_p1.z*0.02),0.008,0.020); vec3 ray; float band,belev; vec2 bside;\n" \
    "    if(layers){ray=normalize(vec3(raw.xy,max(raw.z,guardz)));band=0.0;belev=0.0;bside=vec2(1,0);}else{ray=normalize(vec3(raw.xy,max(az,guardz)));band=1.0-smoothstep(guardz*0.25,guardz,az);belev=clamp(raw.z/max(guardz,0.001),-1.0,1.0);bside=normalize(vec2(-raw.y,raw.x)+vec2(0.0001,0));}\n" \
    "    float tb=(base-ray_origin.z)/ray.z,tt=(base+thick-ray_origin.z)/ray.z,en=min(tb,tt),ex=max(tb,tt); if(ex<=0.0)return 1.0; en=max(en,0.0); if(ex<=en+1.0)return 1.0;\n" \
    "    float horiz=layers?smoothstep(0.0,max(u_avfx_volclouds_p1.z,0.05),clamp(raw.z,0.0,1.0)):max(clamp((az+u_avfx_volclouds_p1.z)/max(u_avfx_volclouds_p1.z+0.001,0.001),0.0,1.0),0.40); if(horiz<=0.001)return 1.0;\n" \
    "    int steps=clamp(int(u_avfx_volclouds_p1.w),8,128); float dt=(ex-en)/float(steps),detailLod=clamp(128.0/(max(u_avfx_volclouds_p3.y,0.05)*dt),0.0,1.0);\n" \
    "    float trans=1.0,t=en+0.5*dt,coarse=max(u_avfx_volclouds_perf.x,1.0),cutoff=clamp(u_avfx_volclouds_perf.y,0.005,0.20);\n" \
    "    for(int i=0;i<128;i++){if(i>=steps||t>=ex||trans<cutoff)break; vec3 pos=ray_origin+ray*t; float d;\n" \
    "      if(layers)d=q2prox_volclouds_layer_density_shared(pos,bside*(belev*band*1536.0),bside*(belev*band*384.0),belev*band,u_avfx_volclouds_layers[0],u_avfx_volclouds_layers[1],u_avfx_volclouds_layers[2],detailLod,1.0)+q2prox_volclouds_layer_density_shared(pos,vec2(0),vec2(0),0.0,u_avfx_volclouds_layers[3],u_avfx_volclouds_layers[4],u_avfx_volclouds_layers[5],detailLod,0.55)+q2prox_volclouds_layer_density_shared(pos,vec2(0),vec2(0),0.0,u_avfx_volclouds_layers[6],u_avfx_volclouds_layers[7],u_avfx_volclouds_layers[8],detailLod,0.18);\n" \
    "      else d=q2prox_volclouds_single_density_shared(pos,bside,belev,band,detailLod); if(d<0.0005){t+=dt*coarse;continue;} trans*=exp(-d*dt*0.001); t+=dt;}\n" \
    "    float visible=clamp(1.0-clamp(u_avfx_volclouds_p0.z,0.0,2.0)*horiz*(1.0-trans),0.0,1.0); return visible*visible*visible;\n" \
    "}\n"

/* C-side half of the same deep module.  Each custom program caches these once;
 * bind uploads the already-resolved common cloud state and binds the shared 3-D
 * noise volumes. */
typedef struct avfx_farsky_volcloud_locs_s {
    GLint p0, p1, p2, p3, p4, p7;
    GLint temporal, layer_ctrl, layers, perf;
    GLint cloud_shape, cloud_detail;
} avfx_farsky_volcloud_locs_t;

void R_AvfxFarSkyVolcloudInitLocations(GLuint program,
                                       avfx_farsky_volcloud_locs_t *locs);
void R_AvfxFarSkyVolcloudBind(const avfx_farsky_volcloud_locs_t *locs);

#endif /* AVFX_FARSKY_GLSL_H */
