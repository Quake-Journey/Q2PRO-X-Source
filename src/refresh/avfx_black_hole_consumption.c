/*
Copyright (C) 2026 Q2PRO-X

AVFX Black Hole Package 2 — Phase 1 (Moon dust) refresh Module.

Draws bounded independent pale-gray dust grains from the Moon limb into the
accepted Package 1 black hole.  Consumes the immutable client descriptor and the
shared Package 1 core authority; never rereads a raw cvar, never rebuilds the
Package 1 field.  Main view, mirror capture and wet receivers share one finished
camera-independent particle stream.

A private, self-contained module in the exact discipline of avfx_black_hole.c:
one named Family-B program, a private VAO/VBO, and — mandatory on native WGL —
a physical engine vertex-array rebind plus R_AvfxBindSceneColorDrawBuffer_ on
every exit, or the next indexed world draw sources a dangling buffer / volfog
corrupts.  (memory/reference_avfx_celestial_alias_draw_needs_vao_rebind,
memory/q2prox-wgl-volfog-mrt-drawbuffer.)
*/
#include "gl.h"
#include "../client/avfx.h"                         /* reflection receiver bits */
#include "../client/avfx_black_hole_consumption.h"  /* client descriptor */
#include "avfx_black_hole.h"                         /* R_AvfxBlackHole_GetPatch */
#include "avfx_black_hole_consumption.h"             /* this module's refresh API */
#include "avfx_farsky_glsl.h"                        /* shared far-sky cloud transmittance */

#include <math.h>

/* Independent base grains per trajectory.  Density scales these bases over its
 * complete 0.10..2 range.  At Ultra/density 2 the bounded peak is exactly
 * 40*130*2 = 10400 grains: ten times the PO-reviewed 1040-grain build.  Lower
 * quality levels remain progressively cheaper.  Nothing here creates connected
 * geometry: each grain owns one static instance and the GPU expands it through a
 * shared indexed camera-facing quad. */
static const int avfx_bhc_r_particles_per_stream[4] = { 16, 24, 48, 130 };

#define AVFX_BHC_R_FLOATS_PER_INSTANCE 15 /* src3 + ctrl3 + motion4 + appearance4 + seed */
#define AVFX_BHC_REFLECTION_MAP_SIZE 2048

/* Accepted visual boundary: grains stay opaque through the event-horizon edge,
 * then dissolve over a long interval almost to the core centre.  Stringified
 * below so the GPU animation has one reviewable authority for both draw paths. */
#define AVFX_BHC_SINK_FADE_OUTER 0.96
#define AVFX_BHC_SINK_FADE_INNER 0.12

static struct {
    GLuint prog;
    GLint  loc_view_rot;   /* mat3: view rotation (sky at infinity) */
    GLint  loc_proj;       /* mat4: projection */
    GLint  loc_viewport;   /* vec2: output size for pixel-space grain quads */
    GLint  loc_color;      /* vec3: dust base colour * factor */
    GLint  loc_strength;   /* receiver strength; 1 in the main view */
    GLint  loc_time;       /* float: shader clock for far-sky cloud drift */
    GLint  loc_sky_clouds; /* vec4: u_farsky_sky_clouds (.x intensity .y speed .z density) */
    GLint  loc_farsky_apply;/* float: 1 main/mirror draw, 0 raw map bake */
    GLint  loc_volclouds_pass;       /* sampler: half-res volcloud FBO (.a transmittance) */
    GLint  loc_celestial_viewport;   /* vec4: fragcoord->UV mapping */
    GLint  loc_volclouds_active;     /* vec4: .x = volcloud pass active */
    GLint  loc_farsky_volview;       /* float: 1 forward main view only, 0 mirror/map */
    GLint  loc_farsky_ray_origin;    /* vec3: current forward/reflected camera */
    GLint  loc_farsky_debug;         /* float: cl_avfx_blackhole_debug cloud-occlusion viz */
    GLint  loc_anim_phase, loc_sink_dir, loc_core_gap;
    GLint  loc_bloom_mode;      /* 0 = scene colour -> COLOR0; 1 = Sun bloom source -> COLOR1 */
    GLint  loc_bloom_intensity; /* bounded emissive scale for the Sun bloom pass */
    avfx_farsky_volcloud_locs_t volcloud_locs;
    GLuint vao, vbo, quad_vbo, ebo;
    int    vbo_floats;     /* current dynamic VBO capacity, floats */
    bool   init_failed;
    int    warm_drawn;
    GLfloat *cpu;
    int    cpu_cap;
    int    cached_drawframe;
    unsigned cached_generation;
    float  cached_anim_phase;
    float  cached_core_gap;
    int    cached_instances;      /* total: Moon + Earth + Sun grains */
    int    cached_moon_instances; /* split: Moon grains are [0,moon), Earth [moon,earth) */
    int    cached_earth_instances;/* split: Earth grains end here; Sun grains are [earth,total) */
    float  cached_max_base_alpha;
    bool   geometry_valid;
    avfx_bh_consumption_desc_t cached_desc;

    /* One packed direction-space atlas for all puddle/BSP-water receivers.  Each
     * active ingestion body owns one AVFX_BHC_REFLECTION_MAP_SIZE^2 tile stacked
     * along V; the wet composite samples the single atlas on TMU_AVFX_BH_CONSUMPTION
     * and gates each body by its own source BSP line-of-sight.  Active-only: a
     * Moon-only scene packs one tile, keeping exactly one body's storage cost. */
    GLuint map_prog, map_atlas_fbo, map_atlas_tex;
    GLint  map_loc_center, map_loc_axis_u, map_loc_axis_v;
    GLint  map_loc_half_angle, map_loc_size, map_loc_color, map_loc_strength;
    GLint  map_loc_farsky_apply;   /* pinned 0: maps stay raw/unoccluded (Codex 9.5) */
    GLint  map_loc_volclouds_pass;
    GLint  map_loc_anim_phase, map_loc_sink_dir, map_loc_core_gap;
    avfx_farsky_volcloud_locs_t map_volcloud_locs;
    bool   map_init_failed;
    int    map_drawframe;
    unsigned map_generation;
    float  map_anim_phase;
    int    map_atlas_tiles;        /* tile rows currently allocated in the atlas texture */
    int    map_active_tiles;       /* tiles packed this frame */
    int    map_reflection_mask;
    int    map_body_tile[AVFX_BHC_BODY_COUNT];    /* atlas tile per body, -1 if inactive */
    int    map_body_first[AVFX_BHC_BODY_COUNT];   /* instance sub-range base per body */
    int    map_body_count[AVFX_BHC_BODY_COUNT];   /* instance sub-range size per body */
    float  map_center_b[AVFX_BHC_BODY_COUNT][3];
    float  map_axis_u_b[AVFX_BHC_BODY_COUNT][3];
    float  map_axis_v_b[AVFX_BHC_BODY_COUNT][3];
    float  map_half_angle_b[AVFX_BHC_BODY_COUNT];
    bool   map_valid_b[AVFX_BHC_BODY_COUNT];
    /* Diagnostics: why the last main-view pass drew or did not.  Read by
     * cl_avfx_info; zero cost otherwise. */
    const char *last_reason;
    int    last_nverts;
    float  last_max_alpha;
    int    last_sky_stencil;   /* glr.avfx_sky_stencil_alive at last draw (GPU-visibility gate) */
    int    last_lane_grains[7];/* emitted grains per material 0=Moon 1=atmos 2=water 3=rock 4=filament 5=knot 6=wisp */
    int    last_sun_bloom;     /* direct-view Sun bloom Pass-B draws */
    int    last_sun_bloom_mirror_capture; /* mirror-capture Sun Pass-B draws */
    int    last_sun_bloom_mirror_receiver;/* mirror receiver COLOR1 routes */
    int    last_sun_bloom_wet;            /* puddle/water COLOR1 routes */
    float  last_vc_active;     /* gls.u_block.avfx_volclouds_pass_active.x at last main draw */
    float  last_vc_vp[4];      /* gls.u_block.avfx_celestial_viewport at last main draw */
} s_bhc_r;

/* True when the pass will emit draws this frame (descriptor present).  Read by the
 * sky-stencil keep-alive so SURF_SKY is marked with AVFX_STENCIL_BIT_SKY even when
 * stars/meteors/comets are all off; otherwise the dust's GL_EQUAL stencil test
 * throws every fragment away and the bridge is invisible. */
bool R_AvfxBlackHoleConsumption_WillMarkSky(void)
{
    avfx_bh_consumption_desc_t d;
    return CL_AVFX_GetBlackHoleConsumption(&d) && d.present;
}

/* True when Sun plasma is present + interacting this frame (cached descriptor read,
 * so it is cheap).  The renderer ORs this into the bloom-attachment keepalive so the
 * scene FBO + bloom MRT + composite stay alive even at gl_bloom 0 for the Sun bloom
 * pass; gl_bloom itself is never mutated. */
bool R_AvfxBlackHoleConsumption_SunBloomWanted(void)
{
    avfx_bh_consumption_desc_t d;
    return CL_AVFX_GetBlackHoleConsumption(&d) && d.present
        && d.sun_present && d.sun_factor > 0.001f && d.sun_stream_count > 0;
}

void R_AvfxBlackHoleConsumption_RecordMirrorBloom(int draws)
{
    if (draws > 0)
        s_bhc_r.last_sun_bloom_mirror_receiver += draws;
}

void R_AvfxBlackHoleConsumption_RecordWetBloom(int draws)
{
    if (draws > 0)
        s_bhc_r.last_sun_bloom_wet += draws;
}

void R_AvfxBlackHoleConsumption_DebugInfo(char *out, size_t out_size)
{
    if (!out || out_size == 0)
        return;
    Q_snprintf(out, out_size,
               "moon_dust_draw: reason=%s nverts=%d max_alpha=%.3f sky_stencil=%d "
               "prog=%u cache_frame=%d map=%d emap=%d smap=%d mask=%d atlas_tex=%u atlas_tiles=%d map_frame=%d "
               "grains(moon=%d atmos=%d water=%d rock=%d fila=%d knot=%d wisp=%d) "
               "sun_post=%d sun_bloom(direct=%d mirror_cap=%d mirror_recv=%d wet=%d) "
               "vc_active=%.1f vc_vp=[%.1f,%.1f,%.4f,%.4f]",
               s_bhc_r.last_reason ? s_bhc_r.last_reason : "never",
               s_bhc_r.last_nverts, s_bhc_r.last_max_alpha,
               s_bhc_r.last_sky_stencil, (unsigned)s_bhc_r.prog,
               s_bhc_r.cached_drawframe, s_bhc_r.map_valid_b[AVFX_BHC_BODY_MOON] ? 1 : 0,
               s_bhc_r.map_valid_b[AVFX_BHC_BODY_EARTH] ? 1 : 0,
               s_bhc_r.map_valid_b[AVFX_BHC_BODY_SUN] ? 1 : 0,
               s_bhc_r.map_reflection_mask, (unsigned)s_bhc_r.map_atlas_tex,
               s_bhc_r.map_active_tiles, s_bhc_r.map_drawframe,
               s_bhc_r.last_lane_grains[0], s_bhc_r.last_lane_grains[1],
               s_bhc_r.last_lane_grains[2], s_bhc_r.last_lane_grains[3],
               s_bhc_r.last_lane_grains[4], s_bhc_r.last_lane_grains[5],
               s_bhc_r.last_lane_grains[6],
               glr.avfx_bhc_sun_post_alive ? 1 : 0, s_bhc_r.last_sun_bloom,
               s_bhc_r.last_sun_bloom_mirror_capture,
               s_bhc_r.last_sun_bloom_mirror_receiver,
               s_bhc_r.last_sun_bloom_wet,
               s_bhc_r.last_vc_active, s_bhc_r.last_vc_vp[0], s_bhc_r.last_vc_vp[1],
               s_bhc_r.last_vc_vp[2], s_bhc_r.last_vc_vp[3]);
}

/* ---- program ------------------------------------------------------------- */

/* Static per-grain instance -> animated direction/alpha/radius.  This is the
 * performance boundary: 20,800 Ultra grains no longer run spherical motion,
 * scatter, fades and six-vertex expansion on the CPU every render frame.  Both
 * the visible and direction-map vertex programs consume this exact helper. */
#define AVFX_BHC_R_ANIMATION_GLSL \
    "layout(location = 0) in vec2 a_corner;\n" \
    "layout(location = 1) in vec3 a_src;\n" \
    "layout(location = 2) in vec3 a_ctrl;\n" \
    "layout(location = 3) in vec4 a_motion;\n" /* base_phase, speed, scatter_angle, scatter_scale */ \
    "layout(location = 4) in vec4 a_appearance;\n" /* base_alpha, base_radius, source_start, inv_source_span */ \
    "layout(location = 5) in float a_seed;\n" \
    "uniform float u_anim_phase; uniform vec3 u_sink_dir; uniform float u_core_gap;\n" \
    "vec3 bhc_slerp3(vec3 a,vec3 b,vec3 c,float t){ vec3 ab=normalize(mix(a,b,t)); vec3 bc=normalize(mix(b,c,t)); return normalize(mix(ab,bc,t)); }\n" \
    "void bhc_animate(out vec3 p,out float alpha,out float radius){\n" \
    "  float t=fract(a_motion.x+u_anim_phase*a_motion.y),ct=t*t; p=bhc_slerp3(a_src,a_ctrl,u_sink_dir,ct);\n" \
    "  vec3 ref=abs(p.z)<=0.90?vec3(0,0,1):vec3(1,0,0); vec3 tu=normalize(ref-p*dot(ref,p)),tv=cross(p,tu);\n" \
    "  float env=sin(ct*3.14159265); p=normalize(p+a_motion.w*env*(cos(a_motion.z)*tu+sin(a_motion.z)*tv));\n" \
    "  float sf=clamp((t-a_appearance.z)*a_appearance.w,0.0,1.0); float srcf=sf*sf*(3.0-2.0*sf);\n" \
    "  float cd=acos(clamp(dot(p,u_sink_dir),-1.0,1.0)); float den=max(u_core_gap*(" \
        STRINGIFY(AVFX_BHC_SINK_FADE_OUTER) "-" STRINGIFY(AVFX_BHC_SINK_FADE_INNER) "),1.0e-6);\n" \
    "  float st=clamp((cd-u_core_gap*" STRINGIFY(AVFX_BHC_SINK_FADE_INNER) ")/den,0.0,1.0); float sinkf=st*st*(3.0-2.0*st);\n" \
    "  alpha=clamp(a_appearance.x*srcf*sinkf,0.0,1.0); radius=a_appearance.y*(1.0-0.52*ct);\n" \
    "}\n"

static const char avfx_bhc_r_vs[] =
    AVFX_BHC_R_ANIMATION_GLSL
    "uniform mat3 u_view_rot;\n"
    "uniform mat4 u_proj;\n"
    "uniform vec2 u_viewport_size;\n"
    "out float v_alpha;\n"
    "out vec2 v_local;\n"
    "out float v_seed;\n"
    "out vec3 v_world_dir;\n"
    "void main() {\n"
    "    vec3 dir; float alpha,radius_px; bhc_animate(dir,alpha,radius_px);\n"
    "    v_alpha = alpha;\n"
    "    v_local = a_corner;\n"
    "    v_seed = a_seed;\n"
    "    v_world_dir = dir;\n"   /* world-space far-sky direction for cloud transmittance */
    "    vec3 vd = u_view_rot * dir;\n"   /* rotate the sky direction into view */
    "    vec4 clip = u_proj * vec4(vd, 1.0);\n"
    /* Unit sky directions lie in front of the world camera's z-near plane
     * (normally 2 units), so raw projected z is clipped before rasterization.
     * Pin the grains to the same far-sky depth used by the working stars.
     * Depth testing is disabled; this assignment is solely the clip-volume
     * contract for direction-at-infinity geometry. */
    "    float spin = a_seed * 6.2831853;\n"
    "    float aspect = mix(0.72, 1.38, fract(a_seed * 17.371));\n"
    "    vec2 shaped = vec2(a_corner.x * aspect, a_corner.y / aspect);\n"
    "    vec2 rotated = vec2(cos(spin) * shaped.x - sin(spin) * shaped.y,\n"
    "                        sin(spin) * shaped.x + cos(spin) * shaped.y);\n"
    "    vec2 off_ndc = rotated * radius_px / max(u_viewport_size, vec2(1.0)) * 2.0;\n"
    "    clip.xy += off_ndc * clip.w;\n"
    "    clip.z = 0.9999 * clip.w;\n"
    "    gl_Position = clip;\n"
    "}\n";

/* v_seed carries the material lane packed into its integer part: 0 = Moon dust
 * (accepted, unchanged), 1 = Earth atmosphere, 2 = Earth water, 3 = Earth
 * soil/rock.  The fractional part is the original [0,1) grain seed.  The Moon
 * branch reproduces the accepted fragment exactly (u_color pale-gray, same rim/
 * edge/grit); the Earth lanes differ in shape, edge softness, grit and colour. */
static const char avfx_bhc_r_fs[] =
    "in float v_alpha;\n"
    "in vec2 v_local;\n"
    "in float v_seed;\n"
    "uniform vec3 u_color;\n"   /* pale-gray lunar material */
    "uniform float u_strength;\n"
    "uniform vec2 u_viewport_size;\n"   /* shared with the VS; FS uses it for the volcloud UV */
    "in vec3 v_world_dir;\n"
    "uniform float u_farsky_apply;\n"   /* 1 = main/mirror draw (attenuate by cloud); 0 = raw map bake */
    /* Volumetric-cloud current-view adapter: sample the half-res volcloud FBO
     * (its .a is transmittance) at the fragment's celestial-viewport UV.  Only on
     * the true forward main view (u_farsky_volview=1).  A mirror must NOT sample
     * that forward texture; it uses the shared volumetric world-ray adapter. */
    "uniform sampler2D u_volclouds_pass;\n"
    "uniform vec4 u_celestial_viewport;\n"
    "uniform vec4 u_volclouds_active;\n"
    "uniform float u_farsky_volview;\n"
    "uniform vec3 u_farsky_ray_origin;\n"
    "uniform float u_farsky_debug;\n"   /* cl_avfx_blackhole_debug: visualise cloud occlusion */
    "uniform float u_bloom_mode;\n"       /* 1 = write the Sun-plasma bloom source (hot lanes) */
    "uniform float u_bloom_intensity;\n"  /* bounded emissive scale for the bloom pass */
    "out vec4 o_frag;\n"
    "void main() {\n"
    "    float mat = floor(v_seed);\n"        /* 0=Moon 1=atmos 2=water 3=rock 4=filament 5=knot 6=wisp */
    "    float seed = v_seed - mat;\n"          /* original [0,1) grain seed */
    "    float radial = length(v_local);\n"
    "    float angle = atan(v_local.y, v_local.x);\n"
    /* Far-sky matter is behind the nearer cloud layer: attenuate by the cloud it
     * passes through.  Applied only on the visible main/mirror draw; the reflection
     * direction maps stay raw (the wet composite applies its own T on R). */
    "    float farT = 1.0;\n"
    "    if (u_farsky_apply > 0.5) {\n"
    "        farT = AvfxFarSkyTransmittance(normalize(v_world_dir));\n"   /* legacy sky clouds */
        "        if (u_farsky_volview > 0.5 && u_volclouds_active.x > 0.5) {\n"   /* volumetric, forward view */
        "            vec2 vcuv = (gl_FragCoord.xy - u_celestial_viewport.xy) * u_celestial_viewport.zw;\n"
    "            float vct = clamp(texture(u_volclouds_pass, vcuv).a, 0.0, 1.0);\n"   /* .a = transmittance */
    /* Cubic: a moderate cloud (transmittance ~0.5) strongly occludes far-sky matter
     * so it clearly recedes BEHIND the cloud; clear sky (1.0) stays untouched. */
        "            farT *= vct * vct * vct;\n"
        "        } else if (u_avfx_volclouds_p0.x > 0.001) {\n"
        "            farT *= AvfxFarSkyWorldRayTransmittance(u_farsky_ray_origin, normalize(v_world_dir));\n"
        "        }\n"
    "    }\n"
    /* Bloom source pass: when u_bloom_mode=1 the draw has bound COLOR1 (o_frag ->
     * bloom attachment), so emit a bounded HDR emissive ONLY for hot Sun plasma
     * lanes (filament/knot bright, wisp faint, Moon/Earth never).  Multiplied by the
     * SAME farT + source/sink fade (v_alpha) + coverage so the glow recedes behind
     * clouds and dissolves through the core exactly like the scene colour. */
    "    if (u_bloom_mode > 0.5) {\n"
    "        if (mat < 3.5) discard;\n"          /* only Sun lanes bloom */
    "        vec3 bcol; float brim; float besoft; float bhot;\n"
    "        if (mat < 4.5) {\n"                  /* filament */
    "            float spin=seed*6.2831853; float dirdot=cos(angle-spin);\n"
    "            bcol = mix(vec3(1.00,0.93,0.66), vec3(1.00,0.55,0.20), fract(seed*7.7));\n"
    "            brim = mix(0.42,1.02,0.5+0.5*dirdot)+0.05*sin(angle*3.0+seed*23.0);\n"
    "            besoft = max(brim-0.55,0.16); bhot = 0.70;\n"
    "        } else if (mat < 5.5) {\n"           /* hot knot — hottest core */
    "            bcol = mix(vec3(1.00,0.97,0.80), vec3(1.00,0.72,0.34), fract(seed*13.3));\n"
    "            brim = 0.70+0.06*sin(angle*4.0+seed*37.0);\n"
    "            besoft = max(brim-0.44,0.30); bhot = 1.30;\n"
    "        } else {\n"                          /* coronal wisp — soft, minimal bloom */
    "            bcol = mix(vec3(0.95,0.62,0.30), vec3(0.98,0.78,0.42), fract(seed*9.1));\n"
    "            brim = 0.98+0.03*sin(angle*2.0+seed*15.0);\n"
    "            besoft = max(brim-0.66,0.10); bhot = 0.12;\n"
    "        }\n"
    "        if (radial > brim) discard;\n"
    "        float bedge = 1.0 - smoothstep(besoft, brim, radial);\n"
    "        float ba = clamp(v_alpha * bedge * u_strength, 0.0, 1.0) * farT;\n"
    "        float bw = ba * bhot * u_bloom_intensity;\n"
    "        if (bw <= 0.003) discard;\n"
    "        o_frag = vec4(bcol * bw, bw);\n"      /* premultiplied bloom source */
    "        return;\n"
    "    }\n"
    /* Debug: paint the whole grain quad by cloud occlusion — RED where a cloud is
     * in front (farT low), GREEN where clear.  Lets the PO confirm in one toggle
     * whether the cloud sample reaches the particles. */
    "    if (u_farsky_debug > 0.5) {\n"
    "        o_frag = vec4((1.0 - farT), farT * 0.4, 0.0, 0.9);\n"
    "        return;\n"
    "    }\n"
    "    if (mat < 0.5) {\n"                       /* MOON dust — accepted, unchanged */
    "        float rim = 0.82 + 0.10 * sin(angle * 5.0 + seed * 31.0)\n"
    "                         + 0.05 * sin(angle * 9.0 - seed * 47.0);\n"
    "        if (radial > rim) discard;\n"
    "        float edge = 1.0 - smoothstep(max(rim - 0.24, 0.35), rim, radial);\n"
    "        float grit = 0.72 + 0.30 * fract(sin(seed * 91.17) * 43758.5453);\n"
    "        float a = clamp(v_alpha * edge * u_strength, 0.0, 1.0) * farT;\n"
    "        if (a <= 0.002) discard;\n"
    "        o_frag = vec4(u_color * grit * a, a);\n"
    "        return;\n"
    "    }\n"
    "    vec3 mcol; float rim; float esoft; float glo; float ghi;\n"
    "    if (mat < 1.5) {\n"                        /* ATMOSPHERE — broad soft blue-white wisp */
    "        mcol = mix(vec3(0.66,0.77,0.93), vec3(0.80,0.86,0.98), fract(seed*7.3));\n"
    "        rim = 0.96 + 0.03 * sin(angle * 3.0 + seed * 17.0);\n"
    "        esoft = max(rim - 0.60, 0.12); glo = 0.82; ghi = 0.18;\n"
    "    } else if (mat < 2.5) {\n"                 /* WATER — compact blue/cyan droplet+mist */
    "        mcol = mix(vec3(0.24,0.52,0.86), vec3(0.40,0.72,0.92), fract(seed*11.7));\n"
    "        rim = 0.82 + 0.08 * sin(angle * 6.0 + seed * 41.0);\n"
    "        esoft = max(rim - 0.30, 0.26); glo = 0.66; ghi = 0.34;\n"
    "    } else if (mat < 3.5) {\n"                 /* SOIL/ROCK — jagged brown/ochre/gray */
    "        mcol = mix(vec3(0.47,0.36,0.27), vec3(0.44,0.43,0.45), fract(seed*5.1));\n"
    "        mcol = mix(mcol, vec3(0.55,0.44,0.30), fract(seed*19.0)*0.5);\n"
    "        rim = 0.72 + 0.17 * sin(angle * 7.0 + seed * 53.0)\n"
    "                   + 0.09 * sin(angle * 13.0 - seed * 29.0);\n"
    "        esoft = max(rim - 0.14, 0.42); glo = 0.52; ghi = 0.48;\n"
    /* Sun plasma (mat 4..6) — luminous, materially distinct from dust: hot
     * white-yellow cores cooling to orange/red, elongated curled filaments, tight
     * bright knots and broad soft translucent coronal wisps.  esn = per-lane
     * emissive weight so hot cores drive bloom (Pass B in S3) while wisps stay soft. */
    "    } else if (mat < 4.5) {\n"                 /* SUN FILAMENT — elongated hot tongue */
    "        float spin = seed * 6.2831853;\n"
    "        float dirdot = cos(angle - spin);\n"
    "        mcol = mix(vec3(1.00,0.93,0.66), vec3(1.00,0.55,0.20), fract(seed*7.7));\n"
    "        rim = mix(0.42, 1.02, 0.5 + 0.5*dirdot) + 0.05*sin(angle*3.0 + seed*23.0);\n"
    "        esoft = max(rim - 0.55, 0.16); glo = 0.95; ghi = 0.25;\n"
    "    } else if (mat < 5.5) {\n"                 /* SUN HOT KNOT — compact very bright bead */
    "        mcol = mix(vec3(1.00,0.97,0.80), vec3(1.00,0.72,0.34), fract(seed*13.3));\n"
    "        rim = 0.70 + 0.06*sin(angle*4.0 + seed*37.0);\n"
    "        esoft = max(rim - 0.44, 0.30); glo = 1.15; ghi = 0.30;\n"
    "    } else {\n"                                /* SUN CORONAL WISP — soft translucent orange gas */
    "        mcol = mix(vec3(0.95,0.62,0.30), vec3(0.98,0.78,0.42), fract(seed*9.1));\n"
    "        rim = 0.98 + 0.03*sin(angle*2.0 + seed*15.0);\n"
    "        esoft = max(rim - 0.66, 0.10); glo = 0.55; ghi = 0.18;\n"
    "    }\n"
    "    if (radial > rim) discard;\n"
    "    float edge = 1.0 - smoothstep(esoft, rim, radial);\n"
    "    float grit = glo + ghi * fract(sin(seed * 91.17) * 43758.5453);\n"
    "    float a = clamp(v_alpha * edge * u_strength, 0.0, 1.0) * farT;\n"
    "    if (a <= 0.002) discard;\n"
    "    o_frag = vec4(mcol * grit * a, a);\n"   /* premultiplied over */
    "}\n";

static GLuint avfx_bhc_r_compile_(GLenum stage, const char *const *parts, int n)
{
    GLuint s = qglCreateShader(stage);
    if (!s)
        return 0;
    qglShaderSource(s, n, parts, NULL);
    qglCompileShader(s);
    GLint ok = 0;
    qglGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024];
        qglGetShaderInfoLog(s, sizeof(log), NULL, log);
        Com_EPrintf("AVFX moon dust: %s shader compile failed: %s\n",
                    stage == GL_VERTEX_SHADER ? "vertex" : "fragment", log);
        qglDeleteShader(s);
        return 0;
    }
    return s;
}

static bool avfx_bhc_r_build_prog_(void)
{
    if (s_bhc_r.prog)
        return true;
    if (s_bhc_r.init_failed)
        return false;
    if (!qglCreateProgram || !qglGenVertexArrays || !qglVertexAttribDivisor ||
        !qglDrawElementsInstanced) {
        s_bhc_r.init_failed = true;
        return false;
    }

    const char *ver = gl_config.ver_es ? "#version 300 es\n" : "#version 330 core\n";
    const char *vs_parts[2] = { ver, avfx_bhc_r_vs };
    /* FS: version, precision, the shared far-sky cloud-transmittance source, then
     * the grain body (so AvfxFarSkyTransmittance is declared before main). */
    const char *fs_parts[5] = { ver, "precision highp float;\nuniform float u_time;\n",
                                AVFX_FARSKY_TRANSMITTANCE_GLSL,
                                AVFX_VOLCLOUDS_WORLD_RAY_GLSL, avfx_bhc_r_fs };

    const char *id = "avfx_moon_dust_inst_vcworld3";
    char vs_full[8192], fs_full[32768];
    Q_snprintf(vs_full, sizeof(vs_full), "%s%s", vs_parts[0], vs_parts[1]);
    Q_snprintf(fs_full, sizeof(fs_full), "%s%s%s%s%s",
               fs_parts[0], fs_parts[1], fs_parts[2], fs_parts[3], fs_parts[4]);

    GLuint p = GL_ShaderBinaryTryLoadNamed(id, vs_full, fs_full);
    if (!p) {
        GLuint v = avfx_bhc_r_compile_(GL_VERTEX_SHADER, vs_parts, 2);
        GLuint f = v ? avfx_bhc_r_compile_(GL_FRAGMENT_SHADER, fs_parts, 5) : 0;
        if (!v || !f) {
            if (v) qglDeleteShader(v);
            if (f) qglDeleteShader(f);
            s_bhc_r.init_failed = true;
            return false;
        }
        p = qglCreateProgram();
        qglAttachShader(p, v);
        qglAttachShader(p, f);
        qglBindAttribLocation(p, 0, "a_corner");
        qglBindAttribLocation(p, 1, "a_src");
        qglBindAttribLocation(p, 2, "a_ctrl");
        qglBindAttribLocation(p, 3, "a_motion");
        qglBindAttribLocation(p, 4, "a_appearance");
        qglBindAttribLocation(p, 5, "a_seed");
        GL_ShaderBinaryRetrievableHint(p);
        qglLinkProgram(p);
        GLint ok = 0;
        qglGetProgramiv(p, GL_LINK_STATUS, &ok);
        qglDeleteShader(v);
        qglDeleteShader(f);
        if (!ok) {
            char log[1024];
            qglGetProgramInfoLog(p, sizeof(log), NULL, log);
            Com_EPrintf("AVFX moon dust: link failed: %s\n", log);
            qglDeleteProgram(p);
            s_bhc_r.init_failed = true;
            return false;
        }
        GL_ShaderBinarySaveNamed(id, p, vs_full, fs_full);
    }

    s_bhc_r.prog = p;
    s_bhc_r.loc_view_rot = qglGetUniformLocation(p, "u_view_rot");
    s_bhc_r.loc_proj     = qglGetUniformLocation(p, "u_proj");
    s_bhc_r.loc_viewport = qglGetUniformLocation(p, "u_viewport_size");
    s_bhc_r.loc_color    = qglGetUniformLocation(p, "u_color");
    s_bhc_r.loc_strength = qglGetUniformLocation(p, "u_strength");
    s_bhc_r.loc_time        = qglGetUniformLocation(p, "u_time");
    s_bhc_r.loc_sky_clouds  = qglGetUniformLocation(p, "u_farsky_sky_clouds");
    s_bhc_r.loc_farsky_apply= qglGetUniformLocation(p, "u_farsky_apply");
    s_bhc_r.loc_volclouds_pass     = qglGetUniformLocation(p, "u_volclouds_pass");
    s_bhc_r.loc_celestial_viewport = qglGetUniformLocation(p, "u_celestial_viewport");
    s_bhc_r.loc_volclouds_active   = qglGetUniformLocation(p, "u_volclouds_active");
    s_bhc_r.loc_farsky_volview     = qglGetUniformLocation(p, "u_farsky_volview");
    s_bhc_r.loc_farsky_ray_origin  = qglGetUniformLocation(p, "u_farsky_ray_origin");
    s_bhc_r.loc_farsky_debug       = qglGetUniformLocation(p, "u_farsky_debug");
    s_bhc_r.loc_anim_phase         = qglGetUniformLocation(p, "u_anim_phase");
    s_bhc_r.loc_sink_dir           = qglGetUniformLocation(p, "u_sink_dir");
    s_bhc_r.loc_core_gap           = qglGetUniformLocation(p, "u_core_gap");
    s_bhc_r.loc_bloom_mode         = qglGetUniformLocation(p, "u_bloom_mode");
    s_bhc_r.loc_bloom_intensity    = qglGetUniformLocation(p, "u_bloom_intensity");
    R_AvfxFarSkyVolcloudInitLocations(p, &s_bhc_r.volcloud_locs);
    return true;
}

/* ---- private VAO/VBO ----------------------------------------------------- */

static void avfx_bhc_r_set_instance_base_(int first_instance)
{
    const GLsizei stride = AVFX_BHC_R_FLOATS_PER_INSTANCE * sizeof(GLfloat);
    const size_t base = (size_t)first_instance * (size_t)stride;
    static const GLint widths[5] = { 3, 3, 4, 4, 1 };
    static const size_t offsets[5] = { 0, 3, 6, 10, 14 };

    qglBindBuffer(GL_ARRAY_BUFFER, s_bhc_r.vbo);
    for (GLuint slot = 1; slot <= 5; slot++) {
        qglEnableVertexAttribArray(slot);
        qglVertexAttribPointer(slot, widths[slot - 1], GL_FLOAT, GL_FALSE, stride,
                               (void *)(base + offsets[slot - 1] * sizeof(GLfloat)));
        qglVertexAttribDivisor(slot, 1);
    }
}

static bool avfx_bhc_r_ensure_vao_(int need_floats)
{
    if (!s_bhc_r.vao) {
        qglGenVertexArrays(1, &s_bhc_r.vao);
        qglGenBuffers(1, &s_bhc_r.vbo);
        qglGenBuffers(1, &s_bhc_r.quad_vbo);
        qglGenBuffers(1, &s_bhc_r.ebo);
        s_bhc_r.vbo_floats = 0;
    }
    if (!s_bhc_r.vao || !s_bhc_r.vbo || !s_bhc_r.quad_vbo || !s_bhc_r.ebo)
        return false;
    qglBindVertexArray(s_bhc_r.vao);

    /* Four immutable corners + six immutable indices are shared by every grain. */
    if (s_bhc_r.vbo_floats == 0) {
        static const GLfloat corners[8] = {
            -1.0f, -1.0f,  1.0f, -1.0f,  1.0f, 1.0f,  -1.0f, 1.0f
        };
        static const GLushort indices[6] = { 0, 1, 2, 0, 2, 3 };
        qglBindBuffer(GL_ARRAY_BUFFER, s_bhc_r.quad_vbo);
        qglBufferData(GL_ARRAY_BUFFER, sizeof(corners), corners, GL_STATIC_DRAW);
        qglEnableVertexAttribArray(0);
        qglVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 2 * sizeof(GLfloat), (void *)0);
        qglVertexAttribDivisor(0, 0);
        qglBindBuffer(GL_ELEMENT_ARRAY_BUFFER, s_bhc_r.ebo);
        qglBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(indices), indices, GL_STATIC_DRAW);
    }

    qglBindBuffer(GL_ARRAY_BUFFER, s_bhc_r.vbo);
    if (need_floats > s_bhc_r.vbo_floats) {
        qglBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)need_floats * sizeof(GLfloat),
                      NULL, GL_DYNAMIC_DRAW);
        s_bhc_r.vbo_floats = need_floats;
    }
    avfx_bhc_r_set_instance_base_(0);
    return true;
}

/* ---- independent grain geometry (CPU, camera-independent) ---------------- */

static void avfx_bhc_r_norm(float v[3])
{
    float l = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (l > 1.0e-8f) { v[0] /= l; v[1] /= l; v[2] /= l; }
}

static float avfx_bhc_r_hash1(float x)
{
    float h = sinf(x * 12.9898f + 37.719f) * 43758.5453f;
    return h - floorf(h);
}

static void avfx_bhc_r_basis(const float n[3], float u[3], float v[3])
{
    float ref[3] = { 0.0f, 0.0f, 1.0f };
    if (fabsf(n[2]) > 0.90f) { ref[0] = 1.0f; ref[2] = 0.0f; }
    float dot = ref[0]*n[0] + ref[1]*n[1] + ref[2]*n[2];
    u[0] = ref[0] - n[0]*dot;
    u[1] = ref[1] - n[1]*dot;
    u[2] = ref[2] - n[2]*dot;
    avfx_bhc_r_norm(u);
    v[0] = n[1]*u[2] - n[2]*u[1];
    v[1] = n[2]*u[0] - n[0]*u[2];
    v[2] = n[0]*u[1] - n[1]*u[0];
}

static int avfx_bhc_r_particle_count(const avfx_bh_consumption_desc_t *d)
{
    int q = d->quality < 0 ? 0 : (d->quality > 3 ? 3 : d->quality);
    float density = fmaxf(0.10f, fminf(2.0f, d->stream_density));
    int count = (int)((float)avfx_bhc_r_particles_per_stream[q] * density + 0.5f);
    return count < 1 ? 1 : count;
}

/* Build immutable per-grain instances.  Animation is intentionally absent: the
 * vertex shader evaluates travel/scatter/fades from u_anim_phase, so this CPU
 * loop runs only when resolved stream geometry or settings really change. */
/* Per-material behaviour multipliers indexed by the canonical packed lane:
 * 0 = Moon (identity, so the accepted Moon grains are byte-identical); 1..3 = Earth
 * (atmosphere large/soft/slow and billowing, water compact/quicker with strong
 * breakup, soil-rock dense/hard-edged and more ballistic); 4..6 = Sun plasma
 * (filament medium/curled/quick tongue, hot-knot compact/fast/very bright bead,
 * coronal-wisp broad/soft/slow translucent gas).  The Moon loop never reads them. */
static const float avfx_bhc_r_mat_size[7]    = { 1.0f, 1.90f, 0.72f, 0.95f, 1.15f, 0.60f, 2.10f };
static const float avfx_bhc_r_mat_opacity[7] = { 1.0f, 0.50f, 0.92f, 1.10f, 0.85f, 1.15f, 0.42f };
static const float avfx_bhc_r_mat_scatter[7] = { 1.0f, 1.90f, 1.30f, 0.72f, 1.60f, 1.10f, 2.10f };
static const float avfx_bhc_r_mat_speed[7]   = { 1.0f, 0.78f, 1.38f, 1.06f, 1.15f, 1.45f, 0.72f };

static int avfx_bhc_r_build_instances(const avfx_bh_consumption_desc_t *d,
                                      GLfloat *buf, int max_floats,
                                      int *out_moon_instances,
                                      int *out_earth_instances)
{
    int particles_per_stream = avfx_bhc_r_particle_count(d);
    int fl = 0;
    s_bhc_r.cached_max_base_alpha = 0.0f;
    for (int k = 0; k < 7; k++) s_bhc_r.last_lane_grains[k] = 0;
#define BHC_EMIT_INSTANCE(ST, BASE_PHASE, SPEED, SCATTER_ANGLE, SCATTER_SCALE, \
                          BASE_ALPHA, BASE_RADIUS, SOURCE_START, INV_SOURCE_SPAN, SEED) do { \
        buf[fl++] = (ST)->src[0];  buf[fl++] = (ST)->src[1];  buf[fl++] = (ST)->src[2]; \
        buf[fl++] = (ST)->ctrl[0]; buf[fl++] = (ST)->ctrl[1]; buf[fl++] = (ST)->ctrl[2]; \
        buf[fl++] = (BASE_PHASE);  buf[fl++] = (SPEED);       buf[fl++] = (SCATTER_ANGLE); \
        buf[fl++] = (SCATTER_SCALE); buf[fl++] = (BASE_ALPHA); buf[fl++] = (BASE_RADIUS); \
        buf[fl++] = (SOURCE_START); buf[fl++] = (INV_SOURCE_SPAN); buf[fl++] = (SEED); \
    } while (0)

    for (int s = 0; s < d->stream_count; s++) {
        const avfx_bh_dust_stream_t *st = &d->streams[s];
        for (int j = 0; j < particles_per_stream; j++) {
            float seed = avfx_bhc_r_hash1(st->seed * 113.0f + (float)j * 17.17f
                                          + (float)s * 0.731f);
            float speed_var = 0.045f + 0.025f
                            * avfx_bhc_r_hash1(seed * 53.0f + st->seed * 7.0f);
            float base_phase = ((float)j + seed * 0.65f) / (float)particles_per_stream
                             + st->seed * 0.17f;
            float scatter_seed = avfx_bhc_r_hash1(seed * 79.0f + (float)j * 3.11f);
            float scatter_angle = scatter_seed * 6.2831853f;
            float scatter_scale = 0.0042f * d->stream_width
                                * (0.22f + 0.78f * avfx_bhc_r_hash1(seed * 131.0f));
            float source_start = st->source_depth > 0.0f ? 0.002f : 0.015f;
            float source_span = st->source_depth > 0.0f
                              ? (0.020f + 0.025f * (1.0f - st->source_depth))
                              : 0.10f;
            float individuality = 0.28f + 0.58f
                                * avfx_bhc_r_hash1(seed * 211.0f + 0.37f);
            float path_weight = 0.42f + 0.58f * st->bias;
            float base_alpha = d->factor * individuality * path_weight;
            float size_rand = avfx_bhc_r_hash1(seed * 307.0f + 1.17f);
            float base_radius = (0.85f + 2.35f * size_rand * size_rand)
                              * sqrtf(d->stream_width);
            if (fl + AVFX_BHC_R_FLOATS_PER_INSTANCE > max_floats) {
                if (out_moon_instances) *out_moon_instances = fl / AVFX_BHC_R_FLOATS_PER_INSTANCE;
                if (out_earth_instances) *out_earth_instances = fl / AVFX_BHC_R_FLOATS_PER_INSTANCE;
                return fl / AVFX_BHC_R_FLOATS_PER_INSTANCE;
            }
            BHC_EMIT_INSTANCE(st, base_phase, speed_var, scatter_angle, scatter_scale,
                              base_alpha, base_radius, source_start, 1.0f / source_span, seed);
            if (base_alpha > s_bhc_r.cached_max_base_alpha)
                s_bhc_r.cached_max_base_alpha = base_alpha;
            s_bhc_r.last_lane_grains[0]++;   /* Moon dust lane */
        }
    }
    if (out_moon_instances) *out_moon_instances = fl / AVFX_BHC_R_FLOATS_PER_INSTANCE;

    /* ---- Earth grains: three material lanes packed into v_seed's integer part.
     * Same spherical trajectory/curl/sink authority as the Moon, but the material
     * multipliers give each lane distinct size, opacity, breakup and speed. */
    for (int s = 0; s < d->earth_stream_count; s++) {
        const avfx_bh_earth_stream_t *st = &d->earth_streams[s];
        /* Canonical domain: st->material is already 1..3 (atmosphere/water/rock);
         * this is a defensive clamp, NOT a 0->1 shift. */
        int material = st->material;
        if (material < AVFX_BH_EARTH_MAT_FIRST) material = AVFX_BH_EARTH_MAT_FIRST;
        if (material > AVFX_BH_EARTH_MAT_ROCK)  material = AVFX_BH_EARTH_MAT_ROCK;
        const float m_size    = avfx_bhc_r_mat_size[material];
        const float m_opacity = avfx_bhc_r_mat_opacity[material];
        const float m_scatter = avfx_bhc_r_mat_scatter[material];
        const float m_speed   = avfx_bhc_r_mat_speed[material];
        const float mat_pack  = (float)material;   /* canonical 1..3 -> v_seed integer part */
        for (int j = 0; j < particles_per_stream; j++) {
            float seed = avfx_bhc_r_hash1(st->seed * 113.0f + (float)j * 17.17f
                                          + (float)(d->stream_count + s) * 0.731f);
            float speed_var = (0.045f + 0.025f
                            * avfx_bhc_r_hash1(seed * 53.0f + st->seed * 7.0f)) * m_speed;
            float base_phase = ((float)j + seed * 0.65f) / (float)particles_per_stream
                             + st->seed * 0.17f;
            float scatter_seed = avfx_bhc_r_hash1(seed * 79.0f + (float)j * 3.11f);
            float scatter_angle = scatter_seed * 6.2831853f;
            float scatter_scale = 0.0042f * d->stream_width
                                * (0.22f + 0.78f * avfx_bhc_r_hash1(seed * 131.0f)) * m_scatter;
            float source_start = st->source_depth > 0.0f ? 0.002f : 0.015f;
            float source_span = st->source_depth > 0.0f
                              ? (0.020f + 0.025f * (1.0f - st->source_depth))
                              : 0.10f;
            float individuality = 0.28f + 0.58f
                                * avfx_bhc_r_hash1(seed * 211.0f + 0.37f);
            float path_weight = 0.42f + 0.58f * st->bias;
            float base_alpha = d->earth_factor * individuality * path_weight * m_opacity;
            float size_rand = avfx_bhc_r_hash1(seed * 307.0f + 1.17f);
            float base_radius = (0.85f + 2.35f * size_rand * size_rand)
                              * sqrtf(d->stream_width) * m_size;
            if (fl + AVFX_BHC_R_FLOATS_PER_INSTANCE > max_floats) {
                if (out_earth_instances) *out_earth_instances = fl / AVFX_BHC_R_FLOATS_PER_INSTANCE;
                return fl / AVFX_BHC_R_FLOATS_PER_INSTANCE;
            }
            BHC_EMIT_INSTANCE(st, base_phase, speed_var, scatter_angle, scatter_scale,
                              base_alpha, base_radius, source_start, 1.0f / source_span,
                              seed + mat_pack);
            if (base_alpha > s_bhc_r.cached_max_base_alpha)
                s_bhc_r.cached_max_base_alpha = base_alpha;
            s_bhc_r.last_lane_grains[material]++;   /* Earth lane 1=atmos 2=water 3=rock */
        }
    }
    if (out_earth_instances) *out_earth_instances = fl / AVFX_BHC_R_FLOATS_PER_INSTANCE;

    /* ---- Sun grains: three plasma lanes (filament/knot/wisp) packed into v_seed's
     * integer part (4..6).  Same spherical trajectory/curl/sink authority as Moon
     * and Earth; the material multipliers give each lane distinct size, opacity,
     * breakup and speed, and the fragment shader gives them hot plasma shape/colour. */
    for (int s = 0; s < d->sun_stream_count; s++) {
        const avfx_bh_sun_stream_t *st = &d->sun_streams[s];
        int material = st->material;
        if (material < AVFX_BH_SUN_MAT_FIRST) material = AVFX_BH_SUN_MAT_FIRST;
        if (material > AVFX_BH_SUN_MAT_WISP)  material = AVFX_BH_SUN_MAT_WISP;
        const float m_size    = avfx_bhc_r_mat_size[material];
        const float m_opacity = avfx_bhc_r_mat_opacity[material];
        const float m_scatter = avfx_bhc_r_mat_scatter[material];
        const float m_speed   = avfx_bhc_r_mat_speed[material];
        const float mat_pack  = (float)material;   /* canonical 4..6 -> v_seed integer part */
        for (int j = 0; j < particles_per_stream; j++) {
            float seed = avfx_bhc_r_hash1(st->seed * 113.0f + (float)j * 17.17f
                                          + (float)(d->stream_count + d->earth_stream_count + s) * 0.731f);
            float speed_var = (0.045f + 0.025f
                            * avfx_bhc_r_hash1(seed * 53.0f + st->seed * 7.0f)) * m_speed;
            float base_phase = ((float)j + seed * 0.65f) / (float)particles_per_stream
                             + st->seed * 0.17f;
            float scatter_seed = avfx_bhc_r_hash1(seed * 79.0f + (float)j * 3.11f);
            float scatter_angle = scatter_seed * 6.2831853f;
            float scatter_scale = 0.0042f * d->stream_width
                                * (0.22f + 0.78f * avfx_bhc_r_hash1(seed * 131.0f)) * m_scatter;
            float source_start = st->source_depth > 0.0f ? 0.002f : 0.015f;
            float source_span = st->source_depth > 0.0f
                              ? (0.020f + 0.025f * (1.0f - st->source_depth))
                              : 0.10f;
            float individuality = 0.28f + 0.58f
                                * avfx_bhc_r_hash1(seed * 211.0f + 0.37f);
            float path_weight = 0.42f + 0.58f * st->bias;
            float base_alpha = d->sun_factor * individuality * path_weight * m_opacity;
            float size_rand = avfx_bhc_r_hash1(seed * 307.0f + 1.17f);
            float base_radius = (0.85f + 2.35f * size_rand * size_rand)
                              * sqrtf(d->stream_width) * m_size;
            if (fl + AVFX_BHC_R_FLOATS_PER_INSTANCE > max_floats)
                return fl / AVFX_BHC_R_FLOATS_PER_INSTANCE;
            BHC_EMIT_INSTANCE(st, base_phase, speed_var, scatter_angle, scatter_scale,
                              base_alpha, base_radius, source_start, 1.0f / source_span,
                              seed + mat_pack);
            if (base_alpha > s_bhc_r.cached_max_base_alpha)
                s_bhc_r.cached_max_base_alpha = base_alpha;
            s_bhc_r.last_lane_grains[material]++;   /* Sun lane 4=filament 5=knot 6=wisp */
        }
    }
#undef BHC_EMIT_INSTANCE
    return fl / AVFX_BHC_R_FLOATS_PER_INSTANCE;
}

/* ---- shared geometry ----------------------------------------------------- */

static bool avfx_bhc_r_prepare_geometry_(void)
{
    avfx_bh_consumption_desc_t d;
    if (!CL_AVFX_GetBlackHoleConsumption(&d) || !d.present)
        return false;

    avfx_bh_patch_t patch;
    if (!R_AvfxBlackHole_GetPatch(&patch))
        return false;

    /* Animation is a uniform, never geometry identity.  Mirrors may increment the
     * renderer drawframe, but every consumer shares these immutable instances. */
    s_bhc_r.cached_anim_phase = d.anim_phase;
    s_bhc_r.cached_core_gap = patch.theta_s;
    s_bhc_r.cached_desc = d;
    if (s_bhc_r.geometry_valid && s_bhc_r.cached_generation == d.generation)
        return s_bhc_r.cached_instances > 0;

    const int particles_per_stream = avfx_bhc_r_particle_count(&d);
    const int need = (d.stream_count + d.earth_stream_count + d.sun_stream_count)
                   * particles_per_stream * AVFX_BHC_R_FLOATS_PER_INSTANCE;
    if (s_bhc_r.cpu_cap < need) {
        s_bhc_r.cpu = Z_Realloc(s_bhc_r.cpu, (size_t)need * sizeof(GLfloat));
        s_bhc_r.cpu_cap = need;
    }

    int moon_instances = 0, earth_instances = 0;
    const int instances = avfx_bhc_r_build_instances(&d, s_bhc_r.cpu,
                                                      s_bhc_r.cpu_cap, &moon_instances,
                                                      &earth_instances);
    if (instances < 1 ||
        !avfx_bhc_r_ensure_vao_(instances * AVFX_BHC_R_FLOATS_PER_INSTANCE)) {
        s_bhc_r.geometry_valid = false;
        return false;
    }
    s_bhc_r.cached_moon_instances = moon_instances;
    s_bhc_r.cached_earth_instances = earth_instances;
    qglBufferSubData(GL_ARRAY_BUFFER, 0,
                     (GLsizeiptr)instances * AVFX_BHC_R_FLOATS_PER_INSTANCE * sizeof(GLfloat),
                     s_bhc_r.cpu);

    s_bhc_r.cached_drawframe = glr.drawframe;
    s_bhc_r.cached_generation = d.generation;
    s_bhc_r.cached_instances = instances;
    s_bhc_r.geometry_valid = true;
    return true;
}

/* Draw the cached camera-independent VBO with the CURRENT view/projection.  The
 * caller chooses whether COLOR0 belongs to the main scene or to a mirror capture. */
static bool avfx_bhc_r_bind_sun_bloom_target_(bool bind_scene_color)
{
    if (!glr.framebuffer_bound || !glr.framebuffer_bloom_on)
        return false;
    if (bind_scene_color)
        return R_AvfxBindSceneBloomDrawBuffer_();
    if (gls.framebuffer != FBO_MODEL_MIRROR)
        return false;

    /* Keep mirror capture ownership local.  The shared authority selects scene
     * bloom (att1) or the independent model bloom layer (att3) according to the
     * capture scope, without rebinding FBO_SCENE. */
    return R_AvfxBindSceneBloomDrawBuffer_();
}

static void avfx_bhc_r_draw_cached_(float strength, bool bind_scene_color)
{
    if (!s_bhc_r.geometry_valid || s_bhc_r.cached_instances < 1 ||
        !avfx_bhc_r_build_prog_())
        return;

    if (bind_scene_color)
        R_AvfxBindSceneColorDrawBuffer_();
    GL_StateBits(GLS_DEFAULT | GLS_DEPTHTEST_DISABLE | GLS_DEPTHMASK_FALSE
                 | GLS_CULL_DISABLE | GLS_BLEND_PREMULT_OVER);
    qglEnable(GL_STENCIL_TEST);
    qglStencilFunc(GL_EQUAL, AVFX_STENCIL_BIT_SKY, AVFX_STENCIL_BIT_SKY);
    qglStencilMask(0x00);
    qglStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);

    qglUseProgram(s_bhc_r.prog);
    const GLfloat vr[9] = {
        glr.viewmatrix[0], glr.viewmatrix[1], glr.viewmatrix[2],
        glr.viewmatrix[4], glr.viewmatrix[5], glr.viewmatrix[6],
        glr.viewmatrix[8], glr.viewmatrix[9], glr.viewmatrix[10],
    };
    if (s_bhc_r.loc_view_rot >= 0) qglUniformMatrix3fv(s_bhc_r.loc_view_rot, 1, GL_FALSE, vr);
    if (s_bhc_r.loc_proj >= 0) qglUniformMatrix4fv(s_bhc_r.loc_proj, 1, GL_FALSE, gls.proj_matrix);
    if (s_bhc_r.loc_viewport >= 0) {
        const GLfloat vp[2] = { (GLfloat)gls.viewport[2], (GLfloat)gls.viewport[3] };
        qglUniform2fv(s_bhc_r.loc_viewport, 1, vp);
    }
    if (s_bhc_r.loc_color >= 0) {
        const GLfloat col[3] = { 0.58f, 0.59f, 0.61f };
        qglUniform3fv(s_bhc_r.loc_color, 1, col);
    }
    if (s_bhc_r.loc_strength >= 0)
        qglUniform1f(s_bhc_r.loc_strength, Q_clipf(strength, 0.0f, 1.0f));
    if (s_bhc_r.loc_anim_phase >= 0) qglUniform1f(s_bhc_r.loc_anim_phase, s_bhc_r.cached_anim_phase);
    if (s_bhc_r.loc_sink_dir >= 0) qglUniform3fv(s_bhc_r.loc_sink_dir, 1, s_bhc_r.cached_desc.bh_dir);
    if (s_bhc_r.loc_core_gap >= 0) qglUniform1f(s_bhc_r.loc_core_gap, s_bhc_r.cached_core_gap);
    /* Far-sky cloud transmittance (Blocker H): the visible main/mirror draw
     * attenuates matter by the nearer legacy sky-cloud layer it passes behind. */
    if (s_bhc_r.loc_time >= 0)        qglUniform1f(s_bhc_r.loc_time, glr.fd.time);
    if (s_bhc_r.loc_sky_clouds >= 0)  qglUniform4fv(s_bhc_r.loc_sky_clouds, 1, gls.u_block.avfx_sky_clouds);
    if (s_bhc_r.loc_farsky_apply >= 0) qglUniform1f(s_bhc_r.loc_farsky_apply, 1.0f);
    /* Volumetric-cloud adapters: the true forward main draw samples the accepted
     * half-res FBO; a mirror must not read that texture and therefore evaluates
     * the accepted world-space cloud ray with the reflected glr.fd.vieworg. */
    GL_ForceTexture(TMU_AVFX_VOLCLOUDS, TEXNUM_PP_VOLCLOUDS);
    if (s_bhc_r.loc_volclouds_pass >= 0)     qglUniform1i(s_bhc_r.loc_volclouds_pass, TMU_AVFX_VOLCLOUDS);
    if (s_bhc_r.loc_celestial_viewport >= 0) qglUniform4fv(s_bhc_r.loc_celestial_viewport, 1, gls.u_block.avfx_celestial_viewport);
    if (s_bhc_r.loc_volclouds_active >= 0)   qglUniform4fv(s_bhc_r.loc_volclouds_active, 1, gls.u_block.avfx_volclouds_pass_active);
    if (s_bhc_r.loc_farsky_volview >= 0)     qglUniform1f(s_bhc_r.loc_farsky_volview, bind_scene_color ? 1.0f : 0.0f);
    if (s_bhc_r.loc_farsky_ray_origin >= 0)  qglUniform3fv(s_bhc_r.loc_farsky_ray_origin, 1, glr.fd.vieworg);
    R_AvfxFarSkyVolcloudBind(&s_bhc_r.volcloud_locs);
    if (bind_scene_color) {
        s_bhc_r.last_vc_active = gls.u_block.avfx_volclouds_pass_active[0];
        for (int vi = 0; vi < 4; vi++) s_bhc_r.last_vc_vp[vi] = gls.u_block.avfx_celestial_viewport[vi];
    }
    if (s_bhc_r.loc_farsky_debug >= 0) {
        cvar_t *dbg = Cvar_FindVar("cl_avfx_blackhole_debug");
        qglUniform1f(s_bhc_r.loc_farsky_debug, (dbg && dbg->integer) ? 1.0f : 0.0f);
    }
    if (s_bhc_r.loc_bloom_mode >= 0)      qglUniform1f(s_bhc_r.loc_bloom_mode, 0.0f);
    if (s_bhc_r.loc_bloom_intensity >= 0) qglUniform1f(s_bhc_r.loc_bloom_intensity, 1.0f);

    qglBindVertexArray(s_bhc_r.vao);
    avfx_bhc_r_set_instance_base_(0);
    qglDrawElementsInstanced(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, NULL,
                             s_bhc_r.cached_instances);

    /* Sun-plasma bloom source: after COLOR0, re-draw ONLY the Sun sub-range into
     * COLOR1.  The target-aware binder keeps the main scene and mirror capture
     * on their own FBOs.  Raw direction-map bake never calls this function and
     * remains COLOR0-only. */
    if (glr.avfx_bhc_sun_post_alive && R_BloomCategoryGain(BLOOM_SUN) > 0.0f
        && glr.framebuffer_bound && glr.framebuffer_bloom_on
        && s_bhc_r.cached_instances - s_bhc_r.cached_earth_instances > 0
        && s_bhc_r.loc_bloom_mode >= 0
        && avfx_bhc_r_bind_sun_bloom_target_(bind_scene_color)) {
        const int sun_first = s_bhc_r.cached_earth_instances;
        const int sun_count = s_bhc_r.cached_instances - s_bhc_r.cached_earth_instances;
        if (s_bhc_r.loc_bloom_intensity >= 0) qglUniform1f(s_bhc_r.loc_bloom_intensity, R_BloomCategoryGain(BLOOM_SUN));
        qglUniform1f(s_bhc_r.loc_bloom_mode, 1.0f);
        avfx_bhc_r_set_instance_base_(sun_first);
        qglDrawElementsInstanced(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, NULL, sun_count);
        avfx_bhc_r_set_instance_base_(0);
        qglUniform1f(s_bhc_r.loc_bloom_mode, 0.0f);
        R_AvfxBindSceneColorDrawBuffer_();   /* restore current FBO COLOR0 */
        if (bind_scene_color)
            s_bhc_r.last_sun_bloom++;
        else
            s_bhc_r.last_sun_bloom_mirror_capture++;
    }

    qglDisable(GL_STENCIL_TEST);
    if (bind_scene_color)
        R_AvfxBindSceneColorDrawBuffer_();
    qglUseProgram(0);
    qglBindVertexArray(0);
    GL_RestoreEngineVertexArrays();
    GL_InvalidateStateBits();
}

/* ---- camera-independent reflection map --------------------------------- */

static const char avfx_bhc_r_map_vs[] =
    AVFX_BHC_R_ANIMATION_GLSL
    "uniform vec3 u_center; uniform vec3 u_axis_u; uniform vec3 u_axis_v;\n"
    "uniform float u_half_angle; uniform vec2 u_map_size;\n"
    "out float v_alpha; out vec2 v_local; out float v_seed; out vec3 v_world_dir;\n"
    "void main(){\n"
    "  vec3 dir; float alpha,radius_px; bhc_animate(dir,alpha,radius_px);\n"
    "  v_alpha=alpha; v_local=a_corner; v_seed=a_seed; v_world_dir=dir;\n"
    "  vec2 s=vec2(dot(dir,u_axis_u),dot(dir,u_axis_v));\n"
    "  float sl=length(s); float th=atan(sl,dot(dir,u_center));\n"
    "  vec2 q=(sl>1.0e-7?s/sl:vec2(0.0))*th/max(u_half_angle,0.001);\n"
    "  float spin=a_seed*6.2831853; float aspect=mix(0.72,1.38,fract(a_seed*17.371));\n"
    "  vec2 sh=vec2(a_corner.x*aspect,a_corner.y/aspect);\n"
    "  vec2 ro=vec2(cos(spin)*sh.x-sin(spin)*sh.y,sin(spin)*sh.x+cos(spin)*sh.y);\n"
    "  q += ro*radius_px/max(u_map_size,vec2(1.0))*2.0;\n"
    "  gl_Position=vec4(q,0.0,1.0);\n"
    "}\n";

static bool avfx_bhc_r_build_map_prog_(void)
{
    if (s_bhc_r.map_prog) return true;
    if (s_bhc_r.map_init_failed) return false;
    const char *ver = gl_config.ver_es ? "#version 300 es\n" : "#version 330 core\n";
    const char *vp[2] = { ver, avfx_bhc_r_map_vs };
    const char *fp[5] = { ver, "precision highp float;\nuniform float u_time;\n",
                          AVFX_FARSKY_TRANSMITTANCE_GLSL,
                          AVFX_VOLCLOUDS_WORLD_RAY_GLSL, avfx_bhc_r_fs };
    char vs_full[8192], fs_full[32768];
    Q_snprintf(vs_full, sizeof(vs_full), "%s%s", ver, avfx_bhc_r_map_vs);
    Q_snprintf(fs_full, sizeof(fs_full), "%s%s%s%s%s", fp[0], fp[1], fp[2], fp[3], fp[4]);
    GLuint p = GL_ShaderBinaryTryLoadNamed("avfx_moon_dust_reflection_map_inst_vcworld3",
                                           vs_full, fs_full);
    if (!p) {
        GLuint v = avfx_bhc_r_compile_(GL_VERTEX_SHADER, vp, 2);
        GLuint f = v ? avfx_bhc_r_compile_(GL_FRAGMENT_SHADER, fp, 5) : 0;
        if (!v || !f) {
            if (v) qglDeleteShader(v);
            if (f) qglDeleteShader(f);
            s_bhc_r.map_init_failed = true; return false;
        }
        p = qglCreateProgram();
        qglAttachShader(p, v); qglAttachShader(p, f);
        qglBindAttribLocation(p, 0, "a_corner");
        qglBindAttribLocation(p, 1, "a_src");
        qglBindAttribLocation(p, 2, "a_ctrl");
        qglBindAttribLocation(p, 3, "a_motion");
        qglBindAttribLocation(p, 4, "a_appearance");
        qglBindAttribLocation(p, 5, "a_seed");
        GL_ShaderBinaryRetrievableHint(p);
        qglLinkProgram(p);
        GLint ok = 0; qglGetProgramiv(p, GL_LINK_STATUS, &ok);
        qglDeleteShader(v); qglDeleteShader(f);
        if (!ok) {
            char log[1024]; qglGetProgramInfoLog(p, sizeof(log), NULL, log);
            Com_EPrintf("AVFX moon dust reflection map link failed: %s\n", log);
            qglDeleteProgram(p); s_bhc_r.map_init_failed = true; return false;
        }
        GL_ShaderBinarySaveNamed("avfx_moon_dust_reflection_map_inst_vcworld3", p,
                                 vs_full, fs_full);
    }
    s_bhc_r.map_prog = p;
    s_bhc_r.map_loc_center = qglGetUniformLocation(p, "u_center");
    s_bhc_r.map_loc_axis_u = qglGetUniformLocation(p, "u_axis_u");
    s_bhc_r.map_loc_axis_v = qglGetUniformLocation(p, "u_axis_v");
    s_bhc_r.map_loc_half_angle = qglGetUniformLocation(p, "u_half_angle");
    s_bhc_r.map_loc_size = qglGetUniformLocation(p, "u_map_size");
    s_bhc_r.map_loc_color = qglGetUniformLocation(p, "u_color");
    s_bhc_r.map_loc_strength = qglGetUniformLocation(p, "u_strength");
    s_bhc_r.map_loc_farsky_apply = qglGetUniformLocation(p, "u_farsky_apply");
    s_bhc_r.map_loc_volclouds_pass = qglGetUniformLocation(p, "u_volclouds_pass");
    s_bhc_r.map_loc_anim_phase = qglGetUniformLocation(p, "u_anim_phase");
    s_bhc_r.map_loc_sink_dir = qglGetUniformLocation(p, "u_sink_dir");
    s_bhc_r.map_loc_core_gap = qglGetUniformLocation(p, "u_core_gap");
    R_AvfxFarSkyVolcloudInitLocations(p, &s_bhc_r.map_volcloud_locs);
    return true;
}

static void avfx_bhc_r_bind_atlas_tex_(void)
{
    GL_ActiveTexture(TMU_AVFX_BH_CONSUMPTION);
    qglBindTexture(GL_TEXTURE_2D, s_bhc_r.map_atlas_tex);
    gls.texnums[TMU_AVFX_BH_CONSUMPTION] = s_bhc_r.map_atlas_tex;
}

/* Allocate (or resize) the packed atlas to `tiles` AVFX_BHC_REFLECTION_MAP_SIZE^2
 * rows stacked along V.  Reallocated only when the active-body count changes, so a
 * live body toggle reconfigures once (never per frame) and a Moon-only scene holds
 * exactly one tile (one body's storage). */
static bool avfx_bhc_r_ensure_atlas_(int tiles)
{
    if (tiles < 1) tiles = 1;
    if (s_bhc_r.map_init_failed) return false;
    if (s_bhc_r.map_atlas_fbo && s_bhc_r.map_atlas_tex && s_bhc_r.map_atlas_tiles == tiles)
        return true;
    if (!qglGenFramebuffers) return false;
    const GLuint saved_fbo = gls.framebuffer;
    const GLint saved_vp[4] = { gls.viewport[0], gls.viewport[1],
                                gls.viewport[2], gls.viewport[3] };
    if (!s_bhc_r.map_atlas_tex) qglGenTextures(1, &s_bhc_r.map_atlas_tex);
    avfx_bhc_r_bind_atlas_tex_();
    qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    qglTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8,
                  AVFX_BHC_REFLECTION_MAP_SIZE, AVFX_BHC_REFLECTION_MAP_SIZE * tiles,
                  0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    if (!s_bhc_r.map_atlas_fbo) qglGenFramebuffers(1, &s_bhc_r.map_atlas_fbo);
    GL_BindFramebufferTracked(GL_FRAMEBUFFER, s_bhc_r.map_atlas_fbo);
    qglFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                            GL_TEXTURE_2D, s_bhc_r.map_atlas_tex, 0);
    { const GLenum b = GL_COLOR_ATTACHMENT0; qglDrawBuffers(1, &b); }
    const bool ok = qglCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    s_bhc_r.map_atlas_tiles = ok ? tiles : 0;
    GL_BindFramebufferTracked(GL_FRAMEBUFFER, saved_fbo);
    GL_ViewportTracked(saved_vp[0], saved_vp[1], saved_vp[2], saved_vp[3]);
    R_AvfxBindSceneColorDrawBuffer_();
    if (!ok) {
        Com_EPrintf("AVFX ingestion: reflection atlas FBO incomplete\n");
        s_bhc_r.map_init_failed = true;
    }
    return ok;
}

static float avfx_bhc_r_angle_(const float a[3], const float b[3])
{
    return acosf(fmaxf(-1.0f, fminf(1.0f,
        a[0]*b[0] + a[1]*b[1] + a[2]*b[2])));
}

/* Direction-space basis for one body, centred on the body<->Black-Hole midpoint and
 * sized to cover the body + its stream anchors.  `streams` is an array whose entries
 * lead with `float src[3]; float ctrl[3];` — both avfx_bh_dust_stream_t and
 * avfx_bh_earth_stream_t/avfx_bh_sun_stream_t satisfy this — addressed by `stride`. */
static void avfx_bhc_r_resolve_body_basis_(int body, const float body_dir[3],
                                           const void *streams, size_t stride,
                                           int stream_count)
{
    const avfx_bh_consumption_desc_t *d = &s_bhc_r.cached_desc;
    float *center = s_bhc_r.map_center_b[body];
    center[0] = body_dir[0] + d->bh_dir[0];
    center[1] = body_dir[1] + d->bh_dir[1];
    center[2] = body_dir[2] + d->bh_dir[2];
    if (fabsf(center[0]) + fabsf(center[1]) + fabsf(center[2]) < 1.0e-5f)
        VectorCopy(body_dir, center);
    avfx_bhc_r_norm(center);
    avfx_bhc_r_basis(center, s_bhc_r.map_axis_u_b[body], s_bhc_r.map_axis_v_b[body]);

    float half = fmaxf(avfx_bhc_r_angle_(center, body_dir),
                       avfx_bhc_r_angle_(center, d->bh_dir));
    const char *p = (const char *)streams;
    for (int i = 0; i < stream_count; i++) {
        const float *src = (const float *)(p + (size_t)i * stride);
        const float *ctrl = src + 3;
        half = fmaxf(half, avfx_bhc_r_angle_(center, src));
        half = fmaxf(half, avfx_bhc_r_angle_(center, ctrl));
    }
    s_bhc_r.map_half_angle_b[body] = fmaxf(0.12f, fminf(1.52f, half + 0.08f));
}

/* Render every active body's instance sub-range into its atlas tile.  The whole
 * atlas is cleared once, then each tile is rasterised inside its own sub-viewport
 * so tiles never bleed into one another.  Maps stay RAW (u_farsky_apply 0); the wet
 * composite applies cloud T on the final reflected ray R (Codex 9.5). */
static void avfx_bhc_r_render_atlas_(void)
{
    const int tiles = s_bhc_r.map_active_tiles;
    if (tiles < 1) return;
    const GLuint saved_fbo = gls.framebuffer;
    const GLint saved_vp[4] = { gls.viewport[0], gls.viewport[1],
                                gls.viewport[2], gls.viewport[3] };
    GL_BindFramebufferTracked(GL_FRAMEBUFFER, s_bhc_r.map_atlas_fbo);
    { const GLenum b = GL_COLOR_ATTACHMENT0; qglDrawBuffers(1, &b); }
    GL_ViewportTracked(0, 0, AVFX_BHC_REFLECTION_MAP_SIZE,
                       AVFX_BHC_REFLECTION_MAP_SIZE * tiles);
    qglClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    qglClear(GL_COLOR_BUFFER_BIT);
    GL_StateBits(GLS_DEFAULT | GLS_DEPTHTEST_DISABLE | GLS_DEPTHMASK_FALSE
                 | GLS_CULL_DISABLE | GLS_BLEND_PREMULT_OVER);
    qglDisable(GL_DEPTH_TEST); qglDepthMask(GL_FALSE); qglDisable(GL_STENCIL_TEST);
    qglUseProgram(s_bhc_r.map_prog);
    /* The raw atlas branch pins u_farsky_apply to zero, but both sampler2D and
     * sampler3D uniforms remain active in the linked GLES program.  GLES rejects
     * a draw when different sampler types alias the default texture unit zero.
     * Give this program the same explicit sampler contract as the visible pass;
     * the zero branch still performs no cloud sampling and stays visually raw. */
    GL_ForceTexture(TMU_AVFX_VOLCLOUDS, TEXNUM_PP_VOLCLOUDS);
    if (s_bhc_r.map_loc_volclouds_pass >= 0)
        qglUniform1i(s_bhc_r.map_loc_volclouds_pass, TMU_AVFX_VOLCLOUDS);
    R_AvfxFarSkyVolcloudBind(&s_bhc_r.map_volcloud_locs);
    if (s_bhc_r.map_loc_size >= 0) {
        const GLfloat sz[2] = { AVFX_BHC_REFLECTION_MAP_SIZE, AVFX_BHC_REFLECTION_MAP_SIZE };
        qglUniform2fv(s_bhc_r.map_loc_size, 1, sz);
    }
    if (s_bhc_r.map_loc_color >= 0) {
        const GLfloat col[3] = { 0.58f, 0.59f, 0.61f };   /* Moon tint; Earth/Sun lanes self-colour in FS */
        qglUniform3fv(s_bhc_r.map_loc_color, 1, col);
    }
    if (s_bhc_r.map_loc_strength >= 0) qglUniform1f(s_bhc_r.map_loc_strength, 1.0f);
    if (s_bhc_r.map_loc_anim_phase >= 0) qglUniform1f(s_bhc_r.map_loc_anim_phase, s_bhc_r.cached_anim_phase);
    if (s_bhc_r.map_loc_sink_dir >= 0) qglUniform3fv(s_bhc_r.map_loc_sink_dir, 1, s_bhc_r.cached_desc.bh_dir);
    if (s_bhc_r.map_loc_core_gap >= 0) qglUniform1f(s_bhc_r.map_loc_core_gap, s_bhc_r.cached_core_gap);
    if (s_bhc_r.map_loc_farsky_apply >= 0) qglUniform1f(s_bhc_r.map_loc_farsky_apply, 0.0f);
    qglBindVertexArray(s_bhc_r.vao);
    for (int b = 0; b < AVFX_BHC_BODY_COUNT; b++) {
        if (!s_bhc_r.map_valid_b[b] || s_bhc_r.map_body_count[b] < 1)
            continue;
        const int tile = s_bhc_r.map_body_tile[b];
        GL_ViewportTracked(0, tile * AVFX_BHC_REFLECTION_MAP_SIZE,
                           AVFX_BHC_REFLECTION_MAP_SIZE, AVFX_BHC_REFLECTION_MAP_SIZE);
        if (s_bhc_r.map_loc_center >= 0) qglUniform3fv(s_bhc_r.map_loc_center, 1, s_bhc_r.map_center_b[b]);
        if (s_bhc_r.map_loc_axis_u >= 0) qglUniform3fv(s_bhc_r.map_loc_axis_u, 1, s_bhc_r.map_axis_u_b[b]);
        if (s_bhc_r.map_loc_axis_v >= 0) qglUniform3fv(s_bhc_r.map_loc_axis_v, 1, s_bhc_r.map_axis_v_b[b]);
        if (s_bhc_r.map_loc_half_angle >= 0) qglUniform1f(s_bhc_r.map_loc_half_angle, s_bhc_r.map_half_angle_b[b]);
        avfx_bhc_r_set_instance_base_(s_bhc_r.map_body_first[b]);
        qglDrawElementsInstanced(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, NULL, s_bhc_r.map_body_count[b]);
    }
    avfx_bhc_r_set_instance_base_(0);
    qglUseProgram(0);

    GL_BindFramebufferTracked(GL_FRAMEBUFFER, saved_fbo);
    GL_ViewportTracked(saved_vp[0], saved_vp[1], saved_vp[2], saved_vp[3]);
    R_AvfxBindSceneColorDrawBuffer_();
    qglDepthMask(GL_TRUE); qglEnable(GL_DEPTH_TEST);
    qglBindVertexArray(0); GL_RestoreEngineVertexArrays();
    GL_InvalidateStateBits();
}

void R_AvfxBlackHoleConsumption_PrepareReflectionMap(void)
{
    const int mask = CL_AVFX_BlackHoleConsumptionReflectionMask();
    s_bhc_r.map_reflection_mask = mask;
    for (int b = 0; b < AVFX_BHC_BODY_COUNT; b++) {
        s_bhc_r.map_valid_b[b] = false;
        s_bhc_r.map_body_tile[b] = -1;
        s_bhc_r.map_body_first[b] = 0;
        s_bhc_r.map_body_count[b] = 0;
    }
    s_bhc_r.map_active_tiles = 0;
    if (!(mask & (AVFX_PLANET_REFLECT_PUDDLES | AVFX_PLANET_REFLECT_WATER)))
        return;
    if (!avfx_bhc_r_prepare_geometry_() || !avfx_bhc_r_build_map_prog_())
        return;

    /* Per-body instance sub-ranges over the shared static VBO.  Moon grains are
     * [0,moon); Earth grains [moon,earth); Sun grains [earth,total). */
    const int moon_count = s_bhc_r.cached_moon_instances;
    const int earth_first = s_bhc_r.cached_moon_instances;
    const int earth_count = s_bhc_r.cached_earth_instances - s_bhc_r.cached_moon_instances;
    const int sun_first = s_bhc_r.cached_earth_instances;
    const int sun_count = s_bhc_r.cached_instances - s_bhc_r.cached_earth_instances;
    s_bhc_r.map_body_first[AVFX_BHC_BODY_MOON] = 0;
    s_bhc_r.map_body_count[AVFX_BHC_BODY_MOON] = moon_count;
    s_bhc_r.map_body_first[AVFX_BHC_BODY_EARTH] = earth_first;
    s_bhc_r.map_body_count[AVFX_BHC_BODY_EARTH] = earth_count;
    s_bhc_r.map_body_first[AVFX_BHC_BODY_SUN] = sun_first;
    s_bhc_r.map_body_count[AVFX_BHC_BODY_SUN] = sun_count;

    /* Assign dense atlas tiles in body order and resolve each active body's basis. */
    const avfx_bh_consumption_desc_t *d = &s_bhc_r.cached_desc;
    int active = 0;
    if (moon_count >= 1) {
        avfx_bhc_r_resolve_body_basis_(AVFX_BHC_BODY_MOON, d->moon_dir,
                                       d->streams, sizeof(d->streams[0]), d->stream_count);
        s_bhc_r.map_body_tile[AVFX_BHC_BODY_MOON] = active++;
        s_bhc_r.map_valid_b[AVFX_BHC_BODY_MOON] = true;
    }
    if (earth_count >= 1) {
        avfx_bhc_r_resolve_body_basis_(AVFX_BHC_BODY_EARTH, d->earth_dir,
                                       d->earth_streams, sizeof(d->earth_streams[0]),
                                       d->earth_stream_count);
        s_bhc_r.map_body_tile[AVFX_BHC_BODY_EARTH] = active++;
        s_bhc_r.map_valid_b[AVFX_BHC_BODY_EARTH] = true;
    }
    if (sun_count >= 1) {
        avfx_bhc_r_resolve_body_basis_(AVFX_BHC_BODY_SUN, d->sun_dir,
                                       d->sun_streams, sizeof(d->sun_streams[0]),
                                       d->sun_stream_count);
        s_bhc_r.map_body_tile[AVFX_BHC_BODY_SUN] = active++;
        s_bhc_r.map_valid_b[AVFX_BHC_BODY_SUN] = true;
    }
    s_bhc_r.map_active_tiles = active;
    if (active < 1)
        return;
    if (!avfx_bhc_r_ensure_atlas_(active)) {
        for (int b = 0; b < AVFX_BHC_BODY_COUNT; b++) s_bhc_r.map_valid_b[b] = false;
        s_bhc_r.map_active_tiles = 0;
        return;
    }

    const bool cached = (s_bhc_r.map_generation == s_bhc_r.cached_generation &&
                         s_bhc_r.map_anim_phase == s_bhc_r.cached_anim_phase &&
                         s_bhc_r.map_atlas_tiles == active);
    if (!cached) {
        avfx_bhc_r_render_atlas_();
        s_bhc_r.map_drawframe = glr.drawframe;
        s_bhc_r.map_generation = s_bhc_r.cached_generation;
        s_bhc_r.map_anim_phase = s_bhc_r.cached_anim_phase;
    }
}

bool R_AvfxBlackHoleConsumption_GetBodyReflectionMap(int body, avfx_bhc_reflection_map_t *out)
{
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    if (body < 0 || body >= AVFX_BHC_BODY_COUNT) return false;
    if (!s_bhc_r.map_valid_b[body] || !s_bhc_r.map_atlas_tex || s_bhc_r.map_active_tiles < 1)
        return false;
    out->texture = s_bhc_r.map_atlas_tex;
    VectorCopy(s_bhc_r.map_center_b[body], out->center);
    VectorCopy(s_bhc_r.map_axis_u_b[body], out->axis_u);
    VectorCopy(s_bhc_r.map_axis_v_b[body], out->axis_v);
    out->half_angle = s_bhc_r.map_half_angle_b[body];
    out->reflection_mask = s_bhc_r.map_reflection_mask;
    out->tile = s_bhc_r.map_body_tile[body];
    out->active_tiles = s_bhc_r.map_active_tiles;
    out->tile_inset = (s_bhc_r.map_active_tiles > 1)
                    ? (0.5f / (float)AVFX_BHC_REFLECTION_MAP_SIZE) : 0.0f;
    return true;
}

void R_AvfxBlackHoleConsumption_BindReflectionAtlas(void)
{
    if (s_bhc_r.map_atlas_tex && s_bhc_r.map_active_tiles >= 1)
        avfx_bhc_r_bind_atlas_tex_();
}

/* ---- draw ---------------------------------------------------------------- */

void R_DrawAvfxBlackHoleConsumptionPass(void)
{
    s_bhc_r.last_nverts = 0;
    s_bhc_r.last_max_alpha = 0.0f;
    s_bhc_r.last_sun_bloom = 0;
    s_bhc_r.last_sun_bloom_mirror_capture = 0;
    s_bhc_r.last_sun_bloom_mirror_receiver = 0;
    s_bhc_r.last_sun_bloom_wet = 0;
    s_bhc_r.last_sky_stencil = glr.avfx_sky_stencil_alive ? 1 : 0;
    if (!R_AvfxSkyStencil_DrawTargetAvailable())
        { s_bhc_r.last_reason = "no_sky_stencil"; return; }
    if (!avfx_bhc_r_prepare_geometry_())
        { s_bhc_r.last_reason = "not_present"; return; }
    /* Diagnostic upper bound was recorded while static instances were built;
     * never rescan the entire particle buffer on the render thread. */
    s_bhc_r.last_max_alpha = Q_clipf(s_bhc_r.cached_max_base_alpha, 0.0f, 1.0f);
    s_bhc_r.last_nverts = s_bhc_r.cached_instances * 6;
    s_bhc_r.last_reason = "drawn";
    avfx_bhc_r_draw_cached_(1.0f, true);
}

void R_DrawAvfxBlackHoleConsumptionMirrorCapture(float receiver_strength)
{
    if (!(CL_AVFX_BlackHoleConsumptionReflectionMask() & AVFX_PLANET_REFLECT_MIRRORS))
        return;
    if (!avfx_bhc_r_prepare_geometry_())
        return;
    /* Current FBO, viewport, reflected view/projection and reflected SKY stencil
     * belong to ms_capture_plane_; this call changes none of that ownership. */
    avfx_bhc_r_draw_cached_(receiver_strength, false);
}

/* ---- prewarm ------------------------------------------------------------- */

bool R_AvfxBlackHoleConsumption_Prewarm(void)
{
    if (!avfx_bhc_r_build_prog_())
        return true;   /* caps missing: not an error, just no dust */
    extern cvar_t *gl_shader_variant_warmup;
    if (gl_shader_variant_warmup && !gl_shader_variant_warmup->integer)
        return true;

    /* Real instanced draw warm.  Zero base alpha guarantees discard while the
     * exact indexed/instanced layout and pixel executable are materialised. */
    const GLfloat dummy[AVFX_BHC_R_FLOATS_PER_INSTANCE] = {
        0.0f, 0.0f, 1.0f,  0.0f, 0.0f, 1.0f,
        0.0f, 0.0f, 0.0f, 0.0f,
        0.0f, 0.0f, 0.0f, 1.0f,
        0.0f
    };
    if (!avfx_bhc_r_ensure_vao_(AVFX_BHC_R_FLOATS_PER_INSTANCE))
        return true;
    qglBufferSubData(GL_ARRAY_BUFFER, 0, sizeof(dummy), dummy);

    GL_StateBits(GLS_DEFAULT | GLS_DEPTHTEST_DISABLE | GLS_DEPTHMASK_FALSE
                 | GLS_CULL_DISABLE | GLS_BLEND_PREMULT_OVER);
    R_AvfxBindSceneColorDrawBuffer_();
    qglUseProgram(s_bhc_r.prog);
    GLfloat ident3[9] = { 1,0,0, 0,1,0, 0,0,1 };
    if (s_bhc_r.loc_view_rot >= 0) qglUniformMatrix3fv(s_bhc_r.loc_view_rot, 1, GL_FALSE, ident3);
    if (s_bhc_r.loc_proj >= 0)     qglUniformMatrix4fv(s_bhc_r.loc_proj, 1, GL_FALSE, gls.proj_matrix);
    if (s_bhc_r.loc_viewport >= 0) { GLfloat vp[2] = { 1.0f, 1.0f }; qglUniform2fv(s_bhc_r.loc_viewport, 1, vp); }
    if (s_bhc_r.loc_color >= 0) { GLfloat c[3] = { 0.0f, 0.0f, 0.0f }; qglUniform3fv(s_bhc_r.loc_color, 1, c); }
    if (s_bhc_r.loc_strength >= 0) qglUniform1f(s_bhc_r.loc_strength, 0.0f);
    if (s_bhc_r.loc_anim_phase >= 0) qglUniform1f(s_bhc_r.loc_anim_phase, 0.0f);
    if (s_bhc_r.loc_sink_dir >= 0) { GLfloat d[3] = {0,0,1}; qglUniform3fv(s_bhc_r.loc_sink_dir, 1, d); }
    if (s_bhc_r.loc_core_gap >= 0) qglUniform1f(s_bhc_r.loc_core_gap, 0.1f);
    if (s_bhc_r.loc_time >= 0) qglUniform1f(s_bhc_r.loc_time, 0.0f);
    if (s_bhc_r.loc_sky_clouds >= 0) { GLfloat z4[4] = {0,0,0,0}; qglUniform4fv(s_bhc_r.loc_sky_clouds, 1, z4); }
    if (s_bhc_r.loc_farsky_apply >= 0) qglUniform1f(s_bhc_r.loc_farsky_apply, 1.0f);
    GL_ForceTexture(TMU_AVFX_VOLCLOUDS, TEXNUM_PP_VOLCLOUDS);
    if (s_bhc_r.loc_volclouds_pass >= 0) qglUniform1i(s_bhc_r.loc_volclouds_pass, TMU_AVFX_VOLCLOUDS);
    if (s_bhc_r.loc_celestial_viewport >= 0) { GLfloat vp4[4] = {0,0,1,1}; qglUniform4fv(s_bhc_r.loc_celestial_viewport, 1, vp4); }
    if (s_bhc_r.loc_volclouds_active >= 0) { GLfloat z4[4] = {0,0,0,0}; qglUniform4fv(s_bhc_r.loc_volclouds_active, 1, z4); }
    if (s_bhc_r.loc_farsky_volview >= 0) qglUniform1f(s_bhc_r.loc_farsky_volview, 1.0f);
    if (s_bhc_r.loc_farsky_ray_origin >= 0) { GLfloat o[3] = {0,0,0}; qglUniform3fv(s_bhc_r.loc_farsky_ray_origin, 1, o); }
    R_AvfxFarSkyVolcloudBind(&s_bhc_r.volcloud_locs);
    qglBindVertexArray(s_bhc_r.vao);
    avfx_bhc_r_set_instance_base_(0);
    qglDrawElementsInstanced(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, NULL, 1);
    s_bhc_r.warm_drawn = 1;

    R_AvfxBindSceneColorDrawBuffer_();
    qglUseProgram(0);
    qglBindVertexArray(0);
    GL_RestoreEngineVertexArrays();
    GL_InvalidateStateBits();

    /* The direction-map program is a distinct output-layout variant.  Preserve
     * default-off zero work, but real-draw warm it when a wet receiver is
     * configured so the first reflected frame cannot lazy-compile. */
    const int reflect_mask = CL_AVFX_BlackHoleConsumptionReflectionMask();
    if ((reflect_mask & (AVFX_PLANET_REFLECT_PUDDLES | AVFX_PLANET_REFLECT_WATER)) &&
        avfx_bhc_r_build_map_prog_() && avfx_bhc_r_ensure_atlas_(1)) {
        /* Warm the map program's output-layout variant against a single-tile atlas.
         * The atlas grows to the real active-body count lazily in
         * PrepareReflectionMap, so a Moon-only scene never pays for extra tiles
         * (Codex Blocker E preserved by the active-only allocation). */
        const GLuint saved_fbo = gls.framebuffer;
        const GLint saved_vp[4] = { gls.viewport[0], gls.viewport[1],
                                    gls.viewport[2], gls.viewport[3] };
        GL_BindFramebufferTracked(GL_FRAMEBUFFER, s_bhc_r.map_atlas_fbo);
        { const GLenum b = GL_COLOR_ATTACHMENT0; qglDrawBuffers(1, &b); }
        GL_ViewportTracked(0, 0, 1, 1);
        qglUseProgram(s_bhc_r.map_prog);
        GL_ForceTexture(TMU_AVFX_VOLCLOUDS, TEXNUM_PP_VOLCLOUDS);
        if (s_bhc_r.map_loc_volclouds_pass >= 0)
            qglUniform1i(s_bhc_r.map_loc_volclouds_pass, TMU_AVFX_VOLCLOUDS);
        R_AvfxFarSkyVolcloudBind(&s_bhc_r.map_volcloud_locs);
        const GLfloat c3[3] = { 0.0f, 0.0f, 1.0f };
        const GLfloat u3[3] = { 1.0f, 0.0f, 0.0f };
        const GLfloat v3[3] = { 0.0f, 1.0f, 0.0f };
        const GLfloat sz[2] = { 1.0f, 1.0f };
        if (s_bhc_r.map_loc_center >= 0) qglUniform3fv(s_bhc_r.map_loc_center, 1, c3);
        if (s_bhc_r.map_loc_axis_u >= 0) qglUniform3fv(s_bhc_r.map_loc_axis_u, 1, u3);
        if (s_bhc_r.map_loc_axis_v >= 0) qglUniform3fv(s_bhc_r.map_loc_axis_v, 1, v3);
        if (s_bhc_r.map_loc_half_angle >= 0) qglUniform1f(s_bhc_r.map_loc_half_angle, 1.0f);
        if (s_bhc_r.map_loc_size >= 0) qglUniform2fv(s_bhc_r.map_loc_size, 1, sz);
        if (s_bhc_r.map_loc_color >= 0) qglUniform3fv(s_bhc_r.map_loc_color, 1, c3);
        if (s_bhc_r.map_loc_strength >= 0) qglUniform1f(s_bhc_r.map_loc_strength, 0.0f);
        if (s_bhc_r.map_loc_anim_phase >= 0) qglUniform1f(s_bhc_r.map_loc_anim_phase, 0.0f);
        if (s_bhc_r.map_loc_sink_dir >= 0) qglUniform3fv(s_bhc_r.map_loc_sink_dir, 1, c3);
        if (s_bhc_r.map_loc_core_gap >= 0) qglUniform1f(s_bhc_r.map_loc_core_gap, 0.1f);
        qglBindVertexArray(s_bhc_r.vao);
        avfx_bhc_r_set_instance_base_(0);
        qglDrawElementsInstanced(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, NULL, 1);
        GL_BindFramebufferTracked(GL_FRAMEBUFFER, saved_fbo);
        GL_ViewportTracked(saved_vp[0], saved_vp[1], saved_vp[2], saved_vp[3]);
        R_AvfxBindSceneColorDrawBuffer_();
        qglUseProgram(0);
        qglBindVertexArray(0);
        GL_RestoreEngineVertexArrays();
        GL_InvalidateStateBits();
    }
    return true;
}

/* ---- shutdown ------------------------------------------------------------ */

void R_AvfxBlackHoleConsumption_Shutdown(void)
{
    if (qglDeleteProgram && s_bhc_r.prog)
        qglDeleteProgram(s_bhc_r.prog);
    if (qglDeleteProgram && s_bhc_r.map_prog)
        qglDeleteProgram(s_bhc_r.map_prog);
    if (qglDeleteVertexArrays && s_bhc_r.vao)
        qglDeleteVertexArrays(1, &s_bhc_r.vao);
    if (qglDeleteBuffers && s_bhc_r.vbo)
        qglDeleteBuffers(1, &s_bhc_r.vbo);
    if (qglDeleteBuffers && s_bhc_r.quad_vbo)
        qglDeleteBuffers(1, &s_bhc_r.quad_vbo);
    if (qglDeleteBuffers && s_bhc_r.ebo)
        qglDeleteBuffers(1, &s_bhc_r.ebo);
    if (qglDeleteFramebuffers && s_bhc_r.map_atlas_fbo)
        qglDeleteFramebuffers(1, &s_bhc_r.map_atlas_fbo);
    if (qglDeleteTextures && s_bhc_r.map_atlas_tex)
        qglDeleteTextures(1, &s_bhc_r.map_atlas_tex);
    if (s_bhc_r.cpu)
        Z_Free(s_bhc_r.cpu);
    memset(&s_bhc_r, 0, sizeof(s_bhc_r));
}
