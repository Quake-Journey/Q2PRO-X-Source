/*
Copyright (C) 2026 Q2PRO-X

AVFX Black Hole Package 2 — Phase 7 Surface Matter Lift, refresh-side instanced
pass.  Each lifted grain is ONE static instance; the GPU expands it to a
billboard and animates its whole trajectory analytically from the record + one
time uniform (the accepted static-instance/GPU-animation performance boundary).

The accepted MIST-billow sky-ceiling architecture is reused here: one immutable
world-space trajectory is drawn twice against the physical SURF_SKY stencil.
The world half keeps ordinary depth occlusion; the sky half disables depth only
where the sky stencil is present.  A grain therefore crosses a sky brush without
popping and can never paint through real walls.
*/
#include "gl.h"
#include "../client/avfx.h"                           /* shared receiver-mask bits */
#include "../client/avfx_black_hole_consumption.h"    /* resolved reflection mask */
#include "../client/avfx_black_hole_surface_lift.h"   /* client snapshot */
#include "avfx_black_hole_surface_lift.h"             /* this module's refresh API */

#include <math.h>

/* Instance = origin[3] up[3] motion[4] appearance[4] seed[1] sink[3]
 * source_st[2] anchor[3] = 23 floats, exactly
 * the avfx_sl_instance_t layout so the packed client array uploads verbatim. */
#define AVFX_SL_FLOATS_PER_INSTANCE 23
#define AVFX_SL_RENDER_MAX_INSTANCES 640
#define AVFX_SL_RENDER_MAX_BATCHES   128

typedef struct {
    GLuint  texnum;
    GLfloat inv_size[2];
    int     first;
    int     count;
} avfx_sl_batch_t;

static struct {
    GLuint prog, vao, inst_vbo, quad_vbo, ebo;
    int    inst_floats;     /* current instance VBO capacity, in floats */
    unsigned uploaded_generation;
    int    uploaded_count;
    avfx_sl_instance_t sorted[AVFX_SL_RENDER_MAX_INSTANCES];
    avfx_sl_batch_t batches[AVFX_SL_RENDER_MAX_BATCHES];
    int    num_batches;
    bool   init_failed;
    /* uniform locations */
    GLint  loc_view_rot, loc_proj, loc_view_origin;
    GLint  loc_bh_dir, loc_far_dist, loc_time, loc_turbulence;
    GLint  loc_source_tex, loc_source_inv_size;
    GLint  loc_receiver_strength, loc_reflect_distort;
    /* diagnostics */
    int    last_drawn;
    int    last_sky_drawn;
    int    last_world_drawn;
    int    last_nonempty_batches;
    int    last_upload_bytes;
    unsigned reflection_diag_drawframe;
    int    last_mirror_drawn;
    int    last_puddle_drawn;
    int    last_water_drawn;
} s_sl_r;

static const char avfx_sl_vs[] =
    "layout(location = 0) in vec2 a_corner;\n"
    "layout(location = 1) in vec3 a_origin;\n"
    "layout(location = 2) in vec3 a_up;\n"
    "layout(location = 3) in vec4 a_motion;\n"      /* start_sec, inv_dur, curl_angle, curl_scale */
    "layout(location = 4) in vec4 a_appearance;\n"  /* base_radius, base_alpha, material, reserved */
    "layout(location = 5) in float a_seed;\n"
    "layout(location = 6) in vec3 a_sink;\n"
    "layout(location = 7) in vec2 a_source_st;\n"
    "layout(location = 8) in vec3 a_anchor;\n"
    "uniform mat3 u_view_rot;\n"
    "uniform mat4 u_proj;\n"
    "uniform vec3 u_view_origin;\n"
    "uniform vec3 u_bh_dir;\n"
    "uniform float u_far_dist;\n"
    "uniform float u_time;\n"
    "uniform float u_turbulence;\n"
    "uniform vec2 u_reflect_distort;\n"              /* x=amount, y=speed; zero outside wet replay */
    "out float v_alpha;\n"
    "out vec2 v_local;\n"
    "out float v_mat;\n"
    "out float v_seed;\n"
    "out vec2 v_source_texel;\n"
    "float ss(float x){ x=clamp(x,0.0,1.0); return x*x*(3.0-2.0*x); }\n"
    "vec3 slerp_dir(vec3 a, vec3 b, float x){\n"
    "  float d=clamp(dot(a,b),-1.0,1.0);\n"
    "  if(d>0.9995) return normalize(mix(a,b,x));\n"
    "  if(d< -0.9995){ vec3 r=abs(a.z)<0.9?vec3(0,0,1):vec3(1,0,0);\n"
    "    vec3 p=normalize(cross(a,r)); float q=3.14159265*x;\n"
    "    return normalize(a*cos(q)+p*sin(q)); }\n"
    "  float q=acos(d), z=sin(q);\n"
    "  return normalize(a*(sin((1.0-x)*q)/z)+b*(sin(x*q)/z));\n"
    "}\n"
    "void main(){\n"
    "  float t = clamp((u_time - a_motion.x) * a_motion.y, 0.0, 1.0);\n"
    /* One continuous frozen world trajectory.  Visibility at a SURF_SKY boundary
     * is owned by the accepted dual-stencil draw, not by changing coordinate
     * systems mid-flight. */
    "  vec3 up = normalize(a_up);\n"
    "  float H = 1400.0;\n"                                 /* world rise to the handoff */
    /* Keep the visible ground tear near three seconds regardless of the much
     * longer 12..120 s astronomical descent. */
    "  float t_hand = clamp(3.0 * a_motion.y, 0.025, 0.25);\n"
    "  float farP = 0.0;\n"
    /* curl basis perpendicular to the hole direction (shared by both domains) */
    "  vec3 refv = abs(u_bh_dir.z) < 0.9 ? vec3(0,0,1) : vec3(1,0,0);\n"
    "  vec3 tu = normalize(refv - u_bh_dir*dot(refv,u_bh_dir));\n"
    "  vec3 tv = cross(u_bh_dir, tu);\n"
    "  float tumble = (a_appearance.z > 1.5) ? t*7.0 : 0.0;\n"
    "  float spin = a_seed*6.2831853 + tumble;\n"
    "  float cs = cos(spin), sn = sin(spin);\n"
    "  vec4 clip;\n"
    "  if (t < t_hand) {\n"
    /* ---- WORLD_LIFT: real world position rising off the surface (true depth) ---- */
    "    float aP = t / t_hand;\n"
    "    vec3 worldP = a_origin + up*(H*aP);\n"
    "    float ampA = a_motion.w * u_turbulence * 60.0 * sin(aP*3.14159265);\n"
    "    worldP += ampA*(cos(a_motion.z)*tu + sin(a_motion.z)*tv);\n"
    "    vec3 vp = u_view_rot * (worldP - u_view_origin);\n"
    "    float radw = a_appearance.x * 3.0;\n"              /* world-unit radius (perspective) */
    "    vec2 c = a_corner * radw;\n"
    "    vp.xy += vec2(cs*c.x - sn*c.y, sn*c.x + cs*c.y);\n"
    "    clip = u_proj * vec4(vp, 1.0);\n"
    "  } else {\n"
    /* ---- FAR_CAPTURE: frozen projective convergence to the visible core ---- */
    "    vec3 handP = a_origin + up*H;\n"
    "    float bP = (t - t_hand) / (1.0 - t_hand);\n"
    "    farP = bP;\n"
    /* Interpolate the sky DIRECTION, not a near point toward a million-unit
     * endpoint.  Linear bP gives steady apparent travel instead of the old
     * perspective hyperbola (fast jump followed by an apparent stall). */
    "    vec3 handRel = handP - a_anchor;\n"
    "    vec3 sinkRel = a_sink - a_anchor;\n"
    "    float handDist = max(length(handRel), 1.0);\n"
    "    float sinkDist = max(length(sinkRel), handDist + 1.0);\n"
    "    vec3 handDir = handRel / handDist;\n"
    "    vec3 sinkDir = sinkRel / sinkDist;\n"
    "    vec3 travelDir = slerp_dir(handDir, sinkDir, bP);\n"
    "    float ampB = a_motion.w * u_turbulence * 0.055 * sin(bP*3.14159265);\n"
    "    travelDir = normalize(travelDir + ampB*(cos(a_motion.z)*tu + sin(a_motion.z)*tv));\n"
    "    float travelDist = mix(handDist, sinkDist, bP);\n"
    "    vec3 worldP = a_anchor + travelDir * travelDist;\n"
    "    vec3 vp = u_view_rot * (worldP - u_view_origin);\n"
    /* Keep ONE perspective/world billboard on both sides of the sky boundary.
     * travelDist/handDist cancels only astronomical depth recession; u_proj
     * remains the sole FOV authority, so zoom magnifies the same stable rock. */
    "    float depth_scale = 1.0 - 0.94*ss(bP);\n"
    "    float handRadius = a_appearance.x * 3.0;\n"
    "    float radiusDepthComp = travelDist / handDist;\n"
    "    float radw = handRadius * depth_scale * radiusDepthComp;\n"
    "    vec2 c = a_corner * radw;\n"
    "    vp.xy += vec2(cs*c.x - sn*c.y, sn*c.x + cs*c.y);\n"
    "    clip = u_proj * vec4(vp, 1.0);\n"
    "    clip.z = 0.9999 * clip.w;\n"
    "  }\n"
    "  gl_Position = clip;\n"
    "  if (u_reflect_distort.x > 0.0001) {\n"
    "    float dph = u_time * clamp(u_reflect_distort.y, 0.0, 10.0);\n"
    "    vec2 dsc = clip.xy / max(abs(clip.w), 0.0001);\n"
    "    vec2 dw = vec2(sin(dsc.x*3.3 + dsc.y*2.6 + dph*0.9) + sin(dsc.y*2.9 - dsc.x*2.1 + dph*0.7),\n"
    "                   cos(dsc.y*3.3 - dsc.x*2.6 + dph*0.8) + cos(dsc.x*2.9 + dsc.y*2.1 + dph*0.6));\n"
    "    gl_Position.xy += u_reflect_distort.x * 0.016 * dw * clip.w;\n"
    "  }\n"
    /* Opacity is independent from depth recession.  It stays solid over the
     * entire disk and falls only in the last 1.5% at the frozen core centre. */
    "  float core_fade = 1.0 - ss((farP - 0.985) / 0.015);\n"
    "  v_alpha = a_appearance.y * core_fade;\n"
    "  v_local = a_corner;\n"
    "  v_mat = a_appearance.z;\n"
    "  v_seed = a_seed;\n"
    "  vec2 tc = vec2(cs*a_corner.x - sn*a_corner.y,\n"
    "                 sn*a_corner.x + cs*a_corner.y);\n"
    "  v_source_texel = a_source_st + tc*max(a_appearance.x*1.8, 2.0);\n"
    "}\n";

static const char avfx_sl_fs[] =
    "in float v_alpha;\n"
    "in vec2 v_local;\n"       /* [-1,1] quad coords */
    "in float v_mat;\n"
    "in float v_seed;\n"
    "in vec2 v_source_texel;\n"
    "uniform sampler2D u_source_tex;\n"
    "uniform vec2 u_source_inv_size;\n"
    "uniform float u_receiver_strength;\n"
    "out vec4 o_frag;\n"
    "float h21(vec2 p){ return fract(sin(dot(p, vec2(127.1,311.7)))*43758.5453); }\n"
    "float vn(vec2 p){ vec2 i=floor(p),f=fract(p); f=f*f*(3.0-2.0*f);\n"
    "  float a=h21(i),b=h21(i+vec2(1,0)),c=h21(i+vec2(0,1)),d=h21(i+vec2(1,1));\n"
    "  return mix(mix(a,b,f.x),mix(c,d,f.x),f.y); }\n"
    "void main(){\n"
    "  vec2 lp = v_local;\n"
    "  float r = length(lp);\n"
    "  float mat = floor(v_mat + 0.5);\n"
    "  float sd = v_seed;\n"
    "  vec3 source_col = texture(u_source_tex, v_source_texel*u_source_inv_size).rgb;\n"
    "  source_col = max(source_col, vec3(0.025));\n"
    "  vec3 col; float a;\n"
    "  if (mat < 0.5) {\n"                                  /* DUST: irregular grainy puff */
    "    float n = vn(lp*3.0 + sd*17.0)*0.6 + vn(lp*8.0 + sd*31.0)*0.4;\n"
    "    float edge = smoothstep(1.0, 0.15, r + (n-0.5)*0.7);\n"   /* ragged soft edge */
    "    float grain = 0.55 + 0.45*vn(lp*13.0 + sd*7.0);\n"
    "    col = source_col * (0.72 + 0.42*grain);\n"
    "    a = edge * v_alpha * 0.72;\n"
    "  } else if (mat < 1.5) {\n"                           /* CLUMP: lumpy soil chunk */
    "    float n = vn(lp*2.2 + sd*9.0);\n"
    "    float body = smoothstep(1.05, 0.1, r + (n-0.5)*0.95);\n"
    "    col = source_col * (0.82 + 0.28*n);\n"
    "    col *= 0.62 + 0.5*clamp(lp.y*0.55 + 0.55, 0.0, 1.0);\n"   /* top-lit */
    "    a = body * v_alpha;\n"
    "  } else {\n"                                          /* ROCK: angular faceted fragment */
    "    float ang = atan(lp.y, lp.x) + sd*6.2831853;\n"
    "    float sides = 5.0 + floor(sd*3.0);\n"              /* 5..7 facets */
    "    float step_ = 6.2831853 / sides;\n"
    "    float fr = cos(floor(ang/step_ + 0.5)*step_ - ang);\n"
    "    float rr = (0.58 + 0.24*vn(vec2(sd*13.0, floor(ang*1.5)))) / max(fr, 0.35);\n"
    "    if (r > rr) discard;\n"
    "    float shade = 0.5 + 0.5*clamp(lp.y*0.7 + 0.45, 0.0, 1.0);\n"   /* directional light */
    "    float fv = 0.82 + 0.36*vn(vec2(floor(ang/step_), sd*5.0));\n"  /* per-facet tone */
    "    col = source_col * shade * fv;\n"
    "    a = v_alpha;\n"
    "  }\n"
    "  a *= clamp(u_receiver_strength, 0.0, 1.0);\n"
    "  if (a <= 0.003) discard;\n"
    "  o_frag = vec4(col, a);\n"
    "}\n";

static GLuint avfx_sl_compile_(GLenum stage, const char *const *parts, int n)
{
    GLuint s = qglCreateShader(stage);
    if (!s) return 0;
    qglShaderSource(s, n, parts, NULL);
    qglCompileShader(s);
    GLint ok = 0;
    qglGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024];
        qglGetShaderInfoLog(s, sizeof(log), NULL, log);
        Com_EPrintf("AVFX surface lift: %s shader compile failed: %s\n",
                    stage == GL_VERTEX_SHADER ? "vertex" : "fragment", log);
        qglDeleteShader(s);
        return 0;
    }
    return s;
}

static bool avfx_sl_build_prog_(void)
{
    if (s_sl_r.prog) return true;
    if (s_sl_r.init_failed) return false;
    if (!qglCreateProgram || !qglGenVertexArrays || !qglVertexAttribDivisor ||
        !qglDrawElementsInstanced) {
        s_sl_r.init_failed = true;
        return false;
    }

    const char *ver = gl_config.ver_es ? "#version 300 es\n" : "#version 330 core\n";
    const char *vs_parts[2] = { ver, avfx_sl_vs };
    const char *fs_parts[3] = { ver, "precision highp float;\n", avfx_sl_fs };

    GLuint v = avfx_sl_compile_(GL_VERTEX_SHADER, vs_parts, 2);
    GLuint f = v ? avfx_sl_compile_(GL_FRAGMENT_SHADER, fs_parts, 3) : 0;
    if (!v || !f) {
        if (v) qglDeleteShader(v);
        if (f) qglDeleteShader(f);
        s_sl_r.init_failed = true;
        return false;
    }
    GLuint p = qglCreateProgram();
    qglAttachShader(p, v);
    qglAttachShader(p, f);
    qglBindAttribLocation(p, 0, "a_corner");
    qglBindAttribLocation(p, 1, "a_origin");
    qglBindAttribLocation(p, 2, "a_up");
    qglBindAttribLocation(p, 3, "a_motion");
    qglBindAttribLocation(p, 4, "a_appearance");
    qglBindAttribLocation(p, 5, "a_seed");
    qglBindAttribLocation(p, 6, "a_sink");
    qglBindAttribLocation(p, 7, "a_source_st");
    qglBindAttribLocation(p, 8, "a_anchor");
    qglLinkProgram(p);
    GLint ok = 0;
    qglGetProgramiv(p, GL_LINK_STATUS, &ok);
    qglDeleteShader(v);
    qglDeleteShader(f);
    if (!ok) {
        char log[1024];
        qglGetProgramInfoLog(p, sizeof(log), NULL, log);
        Com_EPrintf("AVFX surface lift: link failed: %s\n", log);
        qglDeleteProgram(p);
        s_sl_r.init_failed = true;
        return false;
    }
    s_sl_r.prog = p;
    s_sl_r.loc_view_rot    = qglGetUniformLocation(p, "u_view_rot");
    s_sl_r.loc_proj        = qglGetUniformLocation(p, "u_proj");
    s_sl_r.loc_view_origin = qglGetUniformLocation(p, "u_view_origin");
    s_sl_r.loc_bh_dir      = qglGetUniformLocation(p, "u_bh_dir");
    s_sl_r.loc_far_dist    = qglGetUniformLocation(p, "u_far_dist");
    s_sl_r.loc_time        = qglGetUniformLocation(p, "u_time");
    s_sl_r.loc_turbulence  = qglGetUniformLocation(p, "u_turbulence");
    s_sl_r.loc_source_tex  = qglGetUniformLocation(p, "u_source_tex");
    s_sl_r.loc_source_inv_size = qglGetUniformLocation(p, "u_source_inv_size");
    s_sl_r.loc_receiver_strength = qglGetUniformLocation(p, "u_receiver_strength");
    s_sl_r.loc_reflect_distort = qglGetUniformLocation(p, "u_reflect_distort");
    return true;
}

static void avfx_sl_instance_layout_(int first_instance)
{
    const GLsizei stride = AVFX_SL_FLOATS_PER_INSTANCE * sizeof(GLfloat);
    const size_t base = (size_t)first_instance * (size_t)stride;
    static const GLint widths[8] = { 3, 3, 4, 4, 1, 3, 2, 3 };
    static const size_t offs[8] = { 0, 3, 6, 10, 14, 15, 18, 20 };
    for (GLuint slot = 1; slot <= 8; slot++) {
        qglEnableVertexAttribArray(slot);
        qglVertexAttribPointer(slot, widths[slot - 1], GL_FLOAT, GL_FALSE, stride,
                               (void *)(base + offs[slot - 1] * sizeof(GLfloat)));
        qglVertexAttribDivisor(slot, 1);
    }
}

static bool avfx_sl_ensure_vao_(int need_floats)
{
    if (!s_sl_r.vao) {
        qglGenVertexArrays(1, &s_sl_r.vao);
        qglGenBuffers(1, &s_sl_r.inst_vbo);
        qglGenBuffers(1, &s_sl_r.quad_vbo);
        qglGenBuffers(1, &s_sl_r.ebo);
        s_sl_r.inst_floats = 0;
    }
    if (!s_sl_r.vao || !s_sl_r.inst_vbo || !s_sl_r.quad_vbo || !s_sl_r.ebo)
        return false;
    qglBindVertexArray(s_sl_r.vao);

    if (s_sl_r.inst_floats == 0) {
        static const GLfloat corners[8] = { -1,-1,  1,-1,  1,1,  -1,1 };
        static const GLushort indices[6] = { 0,1,2, 0,2,3 };
        qglBindBuffer(GL_ARRAY_BUFFER, s_sl_r.quad_vbo);
        qglBufferData(GL_ARRAY_BUFFER, sizeof(corners), corners, GL_STATIC_DRAW);
        qglEnableVertexAttribArray(0);
        qglVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 2*sizeof(GLfloat), (void *)0);
        qglVertexAttribDivisor(0, 0);
        qglBindBuffer(GL_ELEMENT_ARRAY_BUFFER, s_sl_r.ebo);
        qglBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(indices), indices, GL_STATIC_DRAW);
    }

    qglBindBuffer(GL_ARRAY_BUFFER, s_sl_r.inst_vbo);
    if (need_floats > s_sl_r.inst_floats) {
        qglBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)need_floats * sizeof(GLfloat),
                      NULL, GL_DYNAMIC_DRAW);
        s_sl_r.inst_floats = need_floats;
    }
    avfx_sl_instance_layout_(0);
    qglBindVertexArray(0);
    qglBindBuffer(GL_ARRAY_BUFFER, 0);
    qglBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
    return true;
}

static void avfx_sl_view_rot_(GLfloat m[9])
{
    m[0] = glr.viewmatrix[0]; m[1] = glr.viewmatrix[1]; m[2] = glr.viewmatrix[2];
    m[3] = glr.viewmatrix[4]; m[4] = glr.viewmatrix[5]; m[5] = glr.viewmatrix[6];
    m[6] = glr.viewmatrix[8]; m[7] = glr.viewmatrix[9]; m[8] = glr.viewmatrix[10];
}

static void avfx_sl_source_texture_(const avfx_sl_instance_t *in,
                                    GLuint *out_texnum, GLfloat out_inv_size[2])
{
    GLuint texnum = TEXNUM_DEFAULT;
    GLfloat iw = 1.0f, ih = 1.0f;
    const bsp_t *bsp = gl_static.world.cache;
    const int face_index = (int)floorf(in->appearance[3] + 0.5f);
    if (bsp && bsp->faces && face_index >= 0 && face_index < bsp->numfaces) {
        const mface_t *face = &bsp->faces[face_index];
        const image_t *image = face->texinfo ? face->texinfo->image : NULL;
        if (image && image->texnum && image->width > 0 && image->height > 0) {
            texnum = image->texnum;
            iw = 1.0f / (GLfloat)image->width;
            ih = 1.0f / (GLfloat)image->height;
        }
    }
    *out_texnum = texnum;
    out_inv_size[0] = iw;
    out_inv_size[1] = ih;
}

/* Group and upload only when the immutable owner generation changes.  A second
 * sky/world receiver pass, or any later reflection receiver, reuses the same
 * VBO and batch table without a CPU instance walk or another upload. */
static bool avfx_sl_upload_generation_(const avfx_sl_snapshot_t *s)
{
    if (s->count <= 0 || s->count > AVFX_SL_RENDER_MAX_INSTANCES)
        return false;
    if (s_sl_r.uploaded_generation == s->generation
        && s_sl_r.uploaded_count == s->count
        && s_sl_r.num_batches > 0)
        return true;

    int instance_batch[AVFX_SL_RENDER_MAX_INSTANCES];
    int counts[AVFX_SL_RENDER_MAX_BATCHES] = { 0 };
    /* Batch zero is the safe missing/overflow fallback.  Normal valid BSP
     * images receive their own groups from slot one onward. */
    s_sl_r.num_batches = 1;
    memset(&s_sl_r.batches[0], 0, sizeof(s_sl_r.batches[0]));
    s_sl_r.batches[0].texnum = TEXNUM_DEFAULT;
    s_sl_r.batches[0].inv_size[0] = 1.0f;
    s_sl_r.batches[0].inv_size[1] = 1.0f;

    for (int i = 0; i < s->count; i++) {
        GLuint texnum;
        GLfloat inv_size[2];
        avfx_sl_source_texture_(&s->instances[i], &texnum, inv_size);
        int b = 0;
        for (; b < s_sl_r.num_batches; b++)
            if (s_sl_r.batches[b].texnum == texnum)
                break;
        if (b == s_sl_r.num_batches) {
            if (s_sl_r.num_batches < AVFX_SL_RENDER_MAX_BATCHES) {
                avfx_sl_batch_t *batch = &s_sl_r.batches[s_sl_r.num_batches++];
                memset(batch, 0, sizeof(*batch));
                batch->texnum = texnum;
                batch->inv_size[0] = inv_size[0];
                batch->inv_size[1] = inv_size[1];
            } else {
                /* Bounded safety fallback for pathological maps with more than
                 * 127 simultaneously lifted textures.  Keep the grain alive in
                 * the reserved default-texture batch instead of overflowing. */
                b = 0;
            }
        }
        instance_batch[i] = b;
        counts[b]++;
    }

    int cursor[AVFX_SL_RENDER_MAX_BATCHES];
    int first = 0;
    for (int b = 0; b < s_sl_r.num_batches; b++) {
        s_sl_r.batches[b].first = first;
        s_sl_r.batches[b].count = counts[b];
        cursor[b] = first;
        first += counts[b];
    }
    for (int i = 0; i < s->count; i++) {
        const int b = instance_batch[i];
        s_sl_r.sorted[cursor[b]++] = s->instances[i];
    }

    const int need_floats = s->count * AVFX_SL_FLOATS_PER_INSTANCE;
    if (!avfx_sl_ensure_vao_(need_floats))
        return false;
    const GLsizeiptr bytes = (GLsizeiptr)need_floats * sizeof(GLfloat);
    qglBindBuffer(GL_ARRAY_BUFFER, s_sl_r.inst_vbo);
    qglBufferSubData(GL_ARRAY_BUFFER, 0, bytes, s_sl_r.sorted);
    qglBindBuffer(GL_ARRAY_BUFFER, 0);
    s_sl_r.last_upload_bytes = (int)bytes;
    s_sl_r.uploaded_generation = s->generation;
    s_sl_r.uploaded_count = s->count;
    return true;
}

typedef enum {
    AVFX_SL_DRAW_DIRECT_SKY,
    AVFX_SL_DRAW_DIRECT_WORLD,
    AVFX_SL_DRAW_MIRROR_SKY,
    AVFX_SL_DRAW_MIRROR_WORLD,
    AVFX_SL_DRAW_WET_RECEIVER
} avfx_sl_draw_mode_t;

static void avfx_sl_reflection_diag_begin_(void)
{
    if (s_sl_r.reflection_diag_drawframe == glr.drawframe)
        return;
    s_sl_r.reflection_diag_drawframe = glr.drawframe;
    s_sl_r.last_mirror_drawn = 0;
    s_sl_r.last_puddle_drawn = 0;
    s_sl_r.last_water_drawn = 0;
}

static int avfx_sl_draw_(avfx_sl_draw_mode_t mode, float receiver_strength,
                         float distort_amt, float distort_speed)
{
    const bool direct_sky = mode == AVFX_SL_DRAW_DIRECT_SKY;
    const bool direct_world = mode == AVFX_SL_DRAW_DIRECT_WORLD;
    const bool mirror_sky = mode == AVFX_SL_DRAW_MIRROR_SKY;
    const bool wet_receiver = mode == AVFX_SL_DRAW_WET_RECEIVER;
    const bool sky_pass = direct_sky || mirror_sky || wet_receiver;
    int drawn = 0;

    if (direct_sky) {
        s_sl_r.last_drawn = 0;
        s_sl_r.last_sky_drawn = 0;
        s_sl_r.last_world_drawn = 0;
        s_sl_r.last_nonempty_batches = 0;
        s_sl_r.last_upload_bytes = 0;
    } else if (direct_world) {
        s_sl_r.last_world_drawn = 0;
        s_sl_r.last_nonempty_batches = 0;
    }

    if (!avfx_sl_build_prog_())
        return 0;

    avfx_sl_snapshot_t s;
    if (!CL_AVFX_GetSurfaceLift(&s) || s.count <= 0)
        return 0;

    /* Direct and planar-mirror captures split the same immutable trajectory by
     * the physical SURF_SKY stencil.  Wet receivers already own a stamped 0x02
     * mask, so their reflected-camera replay is one depthless receiver pass. */
    const bool split = !wet_receiver
                    && R_AvfxSkyStencil_DrawTargetAvailable()
                    && glr.avfx_sky_stencil_alive;
    if ((direct_sky || mirror_sky) && !split)
        return 0;
    if (!avfx_sl_upload_generation_(&s))
        return 0;

    GLfloat view_rot[9];
    avfx_sl_view_rot_(view_rot);

    glStateBits_t state = GLS_DEPTHMASK_FALSE | GLS_CULL_DISABLE | GLS_BLEND_BLEND;
    if (sky_pass)
        state |= GLS_DEPTHTEST_DISABLE;
    GL_StateBits(state);
    /* Native WGL keeps glDrawBuffers sticky from earlier MRT passes; route the
     * scene colour attachment before drawing or this corrupts volfog on WGL. */
    R_AvfxBindSceneColorDrawBuffer_();

    qglUseProgram(s_sl_r.prog);
    qglBindVertexArray(s_sl_r.vao);
    qglUniformMatrix3fv(s_sl_r.loc_view_rot, 1, GL_FALSE, view_rot);
    qglUniformMatrix4fv(s_sl_r.loc_proj, 1, GL_FALSE, gls.proj_matrix);
    GLfloat vo[3] = { glr.fd.vieworg[0], glr.fd.vieworg[1], glr.fd.vieworg[2] };
    qglUniform3fv(s_sl_r.loc_view_origin, 1, vo);
    qglUniform3fv(s_sl_r.loc_bh_dir, 1, s.bh_dir);
    qglUniform1f(s_sl_r.loc_far_dist, s.far_dist);
    qglUniform1f(s_sl_r.loc_time, s.now_seconds);
    qglUniform1f(s_sl_r.loc_turbulence, s.turbulence);
    if (s_sl_r.loc_receiver_strength >= 0)
        qglUniform1f(s_sl_r.loc_receiver_strength,
                     Q_clipf(receiver_strength, 0.0f, 1.0f));
    if (s_sl_r.loc_reflect_distort >= 0) {
        const GLfloat reflect_distort[2] = {
            wet_receiver ? fmaxf(distort_amt, 0.0f) : 0.0f,
            wet_receiver ? fmaxf(distort_speed, 0.0f) : 0.0f
        };
        qglUniform2fv(s_sl_r.loc_reflect_distort, 1, reflect_distort);
    }
    if (s_sl_r.loc_source_tex >= 0)
        qglUniform1i(s_sl_r.loc_source_tex, TMU_TEXTURE);
    if (split || wet_receiver) {
        qglEnable(GL_STENCIL_TEST);
        qglStencilMask(0x00);
        qglStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
        if (wet_receiver)
            qglStencilFunc(GL_EQUAL, AVFX_STENCIL_BIT_REFLECT_RECV,
                           AVFX_STENCIL_BIT_REFLECT_RECV);
        else if (sky_pass)
            qglStencilFunc(GL_EQUAL, AVFX_STENCIL_BIT_SKY,
                           AVFX_STENCIL_BIT_SKY | AVFX_STENCIL_BIT_SHIP);
        else
            qglStencilFunc(GL_NOTEQUAL, AVFX_STENCIL_BIT_SKY, AVFX_STENCIL_BIT_SKY);
    }

    qglBindBuffer(GL_ARRAY_BUFFER, s_sl_r.inst_vbo);
    for (int b = 0; b < s_sl_r.num_batches; b++) {
        const avfx_sl_batch_t *batch = &s_sl_r.batches[b];
        if (batch->count <= 0)
            continue;
        avfx_sl_instance_layout_(batch->first);
        GL_BindTexture(TMU_TEXTURE, batch->texnum);
        if (s_sl_r.loc_source_inv_size >= 0)
            qglUniform2fv(s_sl_r.loc_source_inv_size, 1, batch->inv_size);
        qglDrawElementsInstanced(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, NULL, batch->count);
        drawn += batch->count;
        if (direct_sky || direct_world)
            s_sl_r.last_drawn += batch->count;
        if (direct_sky)
            s_sl_r.last_sky_drawn += batch->count;
        else if (direct_world) {
            s_sl_r.last_world_drawn += batch->count;
            s_sl_r.last_nonempty_batches++;
        }
    }
    qglBindBuffer(GL_ARRAY_BUFFER, 0);

    if (split || wet_receiver) {
        qglStencilMask(0xFF);
        qglDisable(GL_STENCIL_TEST);
    }

    qglBindVertexArray(0);
    qglUseProgram(0);
    GL_RestoreEngineVertexArrays();
    GL_InvalidateStateBits();
    return drawn;
}

void R_DrawAvfxBlackHoleSurfaceLiftSkyPass(void)
{
    avfx_sl_draw_(AVFX_SL_DRAW_DIRECT_SKY, 1.0f, 0.0f, 0.0f);
}

void R_DrawAvfxBlackHoleSurfaceLiftWorldPass(void)
{
    avfx_sl_draw_(AVFX_SL_DRAW_DIRECT_WORLD, 1.0f, 0.0f, 0.0f);
}

void R_DrawAvfxBlackHoleSurfaceLiftMirrorCapture(float receiver_strength)
{
    if (!(CL_AVFX_BlackHoleConsumptionReflectionMask() & AVFX_PLANET_REFLECT_MIRRORS))
        return;
    avfx_sl_reflection_diag_begin_();
    s_sl_r.last_mirror_drawn +=
        avfx_sl_draw_(AVFX_SL_DRAW_MIRROR_SKY, receiver_strength, 0.0f, 0.0f);
    s_sl_r.last_mirror_drawn +=
        avfx_sl_draw_(AVFX_SL_DRAW_MIRROR_WORLD, receiver_strength, 0.0f, 0.0f);
}

void R_DrawAvfxBlackHoleSurfaceLiftWetCapture(float receiver_strength,
                                               float distort_amt,
                                               float distort_speed,
                                               bool water_mode)
{
    const int receiver_bit = water_mode ? AVFX_PLANET_REFLECT_WATER
                                        : AVFX_PLANET_REFLECT_PUDDLES;
    if (!(CL_AVFX_BlackHoleConsumptionReflectionMask() & receiver_bit))
        return;
    avfx_sl_reflection_diag_begin_();
    const int drawn = avfx_sl_draw_(AVFX_SL_DRAW_WET_RECEIVER, receiver_strength,
                                    distort_amt, distort_speed);
    if (water_mode)
        s_sl_r.last_water_drawn += drawn;
    else
        s_sl_r.last_puddle_drawn += drawn;
}

bool R_AvfxBlackHoleSurfaceLift_WillMarkSky(void)
{
    avfx_sl_snapshot_t s;
    return CL_AVFX_GetSurfaceLift(&s) && s.count > 0;
}

void R_AvfxBlackHoleSurfaceLift_GetDiagnostics(int *sky_instances,
                                                int *world_instances,
                                                int *texture_batches,
                                                int *upload_bytes)
{
    if (sky_instances)   *sky_instances = s_sl_r.last_sky_drawn;
    if (world_instances) *world_instances = s_sl_r.last_world_drawn;
    if (texture_batches) *texture_batches = s_sl_r.last_nonempty_batches;
    if (upload_bytes)    *upload_bytes = s_sl_r.last_upload_bytes;
}

void R_AvfxBlackHoleSurfaceLift_GetReflectionDiagnostics(int *mirror_instances,
                                                          int *puddle_instances,
                                                          int *water_instances)
{
    if (mirror_instances) *mirror_instances = s_sl_r.last_mirror_drawn;
    if (puddle_instances) *puddle_instances = s_sl_r.last_puddle_drawn;
    if (water_instances)  *water_instances = s_sl_r.last_water_drawn;
}

bool R_AvfxBlackHoleSurfaceLift_Prewarm(void)
{
    if (!avfx_sl_build_prog_())
        return true;   /* caps missing: not an error, just no lift */
    avfx_sl_ensure_vao_(AVFX_SL_FLOATS_PER_INSTANCE);
    return true;
}

void R_AvfxBlackHoleSurfaceLift_Shutdown(void)
{
    if (s_sl_r.prog) { qglDeleteProgram(s_sl_r.prog); s_sl_r.prog = 0; }
    if (s_sl_r.vao)  { qglDeleteVertexArrays(1, &s_sl_r.vao); s_sl_r.vao = 0; }
    if (s_sl_r.inst_vbo) { qglDeleteBuffers(1, &s_sl_r.inst_vbo); s_sl_r.inst_vbo = 0; }
    if (s_sl_r.quad_vbo) { qglDeleteBuffers(1, &s_sl_r.quad_vbo); s_sl_r.quad_vbo = 0; }
    if (s_sl_r.ebo)  { qglDeleteBuffers(1, &s_sl_r.ebo); s_sl_r.ebo = 0; }
    s_sl_r.inst_floats = 0;
    s_sl_r.uploaded_generation = 0;
    s_sl_r.uploaded_count = 0;
    s_sl_r.num_batches = 0;
    s_sl_r.last_sky_drawn = 0;
    s_sl_r.last_world_drawn = 0;
    s_sl_r.last_nonempty_batches = 0;
    s_sl_r.reflection_diag_drawframe = 0;
    s_sl_r.last_mirror_drawn = 0;
    s_sl_r.last_puddle_drawn = 0;
    s_sl_r.last_water_drawn = 0;
    s_sl_r.init_failed = false;
}
