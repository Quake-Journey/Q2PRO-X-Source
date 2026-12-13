/*
 * World appearance ("Упрощение архитектуры") — see world_style.h.
 *
 * Shader contract (shader.c owns the integration points, this file owns the
 * helpers): the base colour of an eligible BSP draw is restyled right after
 * its texture sample, before Surface Materials compose on it; the existing
 * lighting product is evaluated once on a unit albedo and then applied as
 * mix(L, styled(L), strength).  Alpha, discard, depth and geometry are never
 * touched.  Values live in a private uniform block declared only by
 * GLS_WORLD_STYLE programs, so every other program keeps its exact source.
 */

#include "gl.h"
#include "avfx_surface_materials.h"
#include "world_style.h"

enum { WS_A, WS_B, WS_FLOOR, WS_WALL, WS_CEILING, WS_NUM_COLORS };

static const struct {
    const char *palette;    /* named-colour selector: a view, never saved */
    const char *rgb[3];     /* the stored colour */
    const char *def[3];
} ws_color_def[WS_NUM_COLORS] = {
    { "gl_world_style_color_a",
      { "gl_world_style_color_a_r", "gl_world_style_color_a_g", "gl_world_style_color_a_b" },
      { "96", "96", "96" } },
    { "gl_world_style_color_b",
      { "gl_world_style_color_b_r", "gl_world_style_color_b_g", "gl_world_style_color_b_b" },
      { "128", "128", "128" } },
    { "gl_world_style_floor",
      { "gl_world_style_floor_r", "gl_world_style_floor_g", "gl_world_style_floor_b" },
      { "96", "96", "96" } },
    { "gl_world_style_wall",
      { "gl_world_style_wall_r", "gl_world_style_wall_g", "gl_world_style_wall_b" },
      { "128", "128", "128" } },
    { "gl_world_style_ceiling",
      { "gl_world_style_ceiling_r", "gl_world_style_ceiling_g", "gl_world_style_ceiling_b" },
      { "160", "160", "160" } },
};

/* The menu's named palette: the same values, in order, as the `pairs` rows of
 * q2prox_world_style_colors/_surfaces (a subset of the shared named palette
 * plus this feature's three neutral defaults).  "custom" stands for any other
 * RGB. */
static const char *const ws_palette_values[] = {
#define NAMED_COLOR(en, ru, value) value,
#include "shared/named_colors.inc"
#undef NAMED_COLOR
};

static const char *const ws_mode_names[] = {
    "Plain", "Checker", "Grid", "Monochrome", "Lighting steps", "Floor/wall/ceiling",
    "Pencil", "Facets", "Blueprint", "Comic", "Contours", "Plaster",
    "Engraving", "Glass", "Ink wash", "Ledges"
};

static cvar_t *ws_enable, *ws_mode, *ws_strength;
static cvar_t *ws_scale, *ws_grid_width;
static cvar_t *ws_modulation, *ws_contrast, *ws_light_color, *ws_levels;
static cvar_t *ws_rgb[WS_NUM_COLORS][3];
static cvar_t *ws_palette[WS_NUM_COLORS];

static bool ws_registered;
static bool ws_syncing;
static bool ws_requested_last;

static GLuint ws_ubo;
static vec4_t ws_uploaded[WORLD_STYLE_VEC4S];

typedef struct {
    unsigned faces;             /* face draws that carried the bit */
    unsigned batches;           /* GL_Flush3D batches that carried it */
    unsigned batches_tess;      /* ... of them WGL patch batches */
    unsigned batches_material;  /* ... of them Surface Materials programs */
    unsigned batches_brush;     /* ... of them brush entities (doors, lifts, movers) */
    unsigned long long indices;
    unsigned replay_kept;       /* eligible faces left original in an overlay replay */
    unsigned state_applies;     /* program state applications with the bit */
    unsigned state_violations;  /* ... combined with a non-architecture bit (must stay 0) */
} ws_counts_t;

static ws_counts_t ws_cur, ws_last;
static unsigned ws_frame;

/* Distinct styled program keys seen this session (evidence dump only). */
#define WS_MAX_KEYS 16
static glStateBits_t ws_keys[WS_MAX_KEYS];
static int ws_num_keys;

static cvar_t *ws_ssao, *ws_contact, *ws_radius, *ws_angle, *ws_mix, *ws_seed;
static bool ws_compare;
static void ws_original(void) { ws_compare = true; }
static void ws_back(void) { ws_compare = false; }

static bool ws_styling(void)
{
    return !ws_compare && ws_enable->integer && ws_strength->value > 0;
}

static bool ws_ao(void)
{
    return cl_esports_mode == ESPORTS_OFF && ws_ssao->integer && ws_contact->value > 0;
}

bool R_WorldStyle_Active(void)
{
    return ws_registered && gl_static.use_shaders && cl_esports_mode != ESPORTS_MAXIMUM
        && (ws_styling() || ws_ao());
}

static int ws_edge_mode(void)
{
    if (!ws_styling()) return 0;
    switch (ws_mode->integer) {
    case 6: case 8: case 9: case 12: case 14: case 15: return ws_mode->integer;
    default: return 0;
    }
}

bool R_WorldStyle_NeedDepth(void)
{
    return R_WorldStyle_Active() && (ws_ao() || ws_edge_mode());
}

static const unsigned art_colors[][2] = {
    {0xead8b9,0x362a26}, {0xabc4d8,0x455975}, {0x123061,0x8de4ff},
    {0xffcc66,0x15213c}, {0x437761,0xa7ffc3}, {0xeedfcc,0x887c77},
    {0x172239,0xffedc4}, {0xd59b63,0x336986}, {0xe8e5d6,0x405e6b},
    {0x68707a,0xffce65}
};

/* A/B are optional tints. Selecting a style never rewrites another style. */
static void ws_art_colors(vec3_t a, vec3_t b, int mode)
{
    if (mode < 6 || mode >= (int)q_countof(ws_mode_names)) return;
    float t = Q_clipf(ws_mix->value, 0, 1);
    for (int c = 0; c < 2; ++c) {
        float *rgb = c ? b : a;
        for (int k = 0; k < 3; k++) {
            float v = ((art_colors[mode-6][c] >> (16-8*k)) & 255) / 255.0f;
            rgb[k] = v + t * (rgb[k] - v);
        }
    }
}

void R_WorldStyle_Composite(GLuint p)
{
    bool depth = R_WorldStyle_NeedDepth();
    int edge = depth ? ws_edge_mode() : 0;
    vec4_t fx = { R_BindAdaptation() ? 1 : 0,
        depth && ws_ao() ? Q_clipf(ws_contact->value,0,1) : 0,
        edge, depth ? Q_clipf(ws_radius->value, 2, 24) : 0 };
    qglUniform4fv(qglGetUniformLocation(p, "u_scene_detail"), 1, fx);
    if (!depth) return;
    GL_ForceTexture(TMU_AVFX_VOLFOG_DEPTH, TEXNUM_PP_DEPTH);
    if (edge) {
        vec3_t a = {0};
        vec4_t b;
        for (int k = 0; k < 3; k++) b[k] = ws_rgb[1][k]->value / 255.0f;
        ws_art_colors(a,b,edge);
        b[3] = Q_clipf(ws_strength->value,0,1);
        qglUniform4fv(qglGetUniformLocation(p, "u_scene_ink"), 1, b);
    }
}

static void ws_warm(cvar_t *v)
{
    (void)v;
    R_MarkAvfxRenderWarmupDirty();
}

static void ws_requested_changed(void)
{
    bool requested = ws_enable->integer && ws_strength->value > 0.0f;
    if (requested == ws_requested_last)
        return;
    ws_requested_last = requested;
    if (requested && gl_backend && !gl_static.use_shaders)
        Com_Printf("Visual simplification needs the GLSL renderer (gl_shaders 1); "
                   "the setting is kept.\n");
    /* The set of reachable programs changed in either direction. */
    R_MarkAvfxRenderWarmupDirty();
}

static bool ws_bad_number(const cvar_t *var)
{
    return !(var->value == var->value) || var->value > 1e30f || var->value < -1e30f;
}

static void ws_float_changed(cvar_t *self, float lo, float hi)
{
    if (ws_bad_number(self)) {
        Cvar_Reset(self);
        return;
    }
    Cvar_ClampValue(self, lo, hi);
}

static void ws_enable_changed(cvar_t *self)
{
    Cvar_ClampInteger(self, 0, 1);
    ws_requested_changed();
}

static void ws_strength_changed(cvar_t *self)
{
    ws_float_changed(self, 0.0f, 1.0f);
    ws_requested_changed();
}

static void ws_mode_changed(cvar_t *self)
{
    Cvar_ClampInteger(self, 0, (int)q_countof(ws_mode_names) - 1);
    if (ws_registered && ws_styling()) ws_warm(self);
}

static void ws_scale_changed(cvar_t *self)      { ws_float_changed(self, 8.0f, 256.0f); }
static void ws_grid_changed(cvar_t *self)       { ws_float_changed(self, 0.01f, 0.20f); }
static void ws_modulation_changed(cvar_t *self) { ws_float_changed(self, 0.0f, 2.0f); }
static void ws_contrast_changed(cvar_t *self)   { ws_float_changed(self, 0.0f, 2.0f); }
static void ws_light_color_changed(cvar_t *self){ ws_float_changed(self, 0.0f, 1.0f); }

static void ws_levels_changed(cvar_t *self)
{
    Cvar_ClampInteger(self, 2, 8);
}

static bool ws_in_palette(const char *hex)
{
    for (size_t i = 0; i < q_countof(ws_palette_values); i++)
        if (!Q_stricmp(ws_palette_values[i], hex))
            return true;
    return false;
}

/* Show the stored colour in its selector: the matching palette entry, or
 * "custom".  An explicit "custom" pick stays (it only opens RGB editing). */
static void ws_sync_palette(int c)
{
    char hex[8];
    const char *want;

    if (!ws_palette[c])
        return;
    Q_snprintf(hex, sizeof(hex), "#%02x%02x%02x", ws_rgb[c][0]->integer,
               ws_rgb[c][1]->integer, ws_rgb[c][2]->integer);
    want = ws_in_palette(hex) ? hex : "custom";
    if (!Q_stricmp(ws_palette[c]->string, want))
        return;
    ws_syncing = true;
    Cvar_SetByVar(ws_palette[c], want, FROM_CODE);
    ws_syncing = false;
}

static void ws_channel_changed(cvar_t *self)
{
    Cvar_ClampInteger(self, 0, 255);
    if (ws_syncing)
        return;
    for (int c = 0; c < WS_NUM_COLORS; c++)
        for (int k = 0; k < 3; k++)
            if (ws_rgb[c][k] == self)
                ws_sync_palette(c);
}

static void ws_palette_changed(cvar_t *self)
{
    unsigned rgb[3];
    int c;

    if (ws_syncing)
        return;
    for (c = 0; c < WS_NUM_COLORS; c++)
        if (ws_palette[c] == self)
            break;
    if (c == WS_NUM_COLORS)
        return;
    if (!Q_stricmp(self->string, "custom"))
        return;
    /* A pick is the user's edit of the stored RGB: write it with a user origin
     * so the callbacks run and the global config saves it.  The selector itself
     * is never saved (CVAR_NOARCHIVE). */
    if (strlen(self->string) == 7
        && sscanf(self->string, "#%02x%02x%02x", &rgb[0], &rgb[1], &rgb[2]) == 3) {
        ws_syncing = true;
        for (int k = 0; k < 3; k++)
            Cvar_SetInteger(ws_rgb[c][k], (int)rgb[k], FROM_CONSOLE);
        ws_syncing = false;
    }
    ws_sync_palette(c);
}

static void ws_reset_f(void)
{
    cvar_t *const values[] = {
        ws_mode, ws_strength, ws_scale, ws_grid_width, ws_angle, ws_mix, ws_seed,
        ws_modulation, ws_contrast, ws_light_color, ws_levels,
    };

    /* A user command: user origin, so callbacks run and the global config
     * saves the defaults. */
    for (size_t i = 0; i < q_countof(values); i++)
        Cvar_SetByVar(values[i], values[i]->default_string, FROM_CONSOLE);
    for (int c = 0; c < WS_NUM_COLORS; c++)
        for (int k = 0; k < 3; k++)
            Cvar_SetByVar(ws_rgb[c][k], ws_rgb[c][k]->default_string, FROM_CONSOLE);
    Com_Printf("Visual simplification reset to defaults; Enable is unchanged.\n");
}

static void ws_dump_glsl_f(void)
{
    char msg[MAX_OSPATH];

    if (!ws_num_keys) {
        Com_Printf("gl_world_style_dump_glsl: no styled program has been used yet\n");
        return;
    }
    for (int i = 0; i < ws_num_keys; i++) {
        bool ok = GL_DumpWorldStylePair(ws_keys[i], msg, sizeof(msg));
        Com_Printf("gl_world_style_dump_glsl: 0x%016llx %s %s\n",
                   (unsigned long long)ws_keys[i], ok ? "wrote" : "not written:", msg);
    }
}

static void ws_status_f(void)
{
    const int mode = Q_clip(ws_mode->integer, 0, (int)q_countof(ws_mode_names) - 1);

    Com_Printf("Visual simplification (gl_world_style_*)\n");
    Com_Printf("  renderer: %s\n", gl_static.use_shaders
               ? "GLSL - available" : "legacy - unavailable (needs gl_shaders 1)");
    Com_Printf("  enable %d, strength %.2f -> %s\n", ws_enable->integer,
               ws_strength->value, R_WorldStyle_Active() ? "active" : "original renderer path");
    Com_Printf("  style %d %s, cell %.0f, line %.2f, modulation %.2f, contrast %.2f, "
               "light colour %.2f, levels %d\n", mode, ws_mode_names[mode],
               ws_scale->value, ws_grid_width->value, ws_modulation->value,
               ws_contrast->value, ws_light_color->value, ws_levels->integer);
    for (int c = 0; c < WS_NUM_COLORS; c++)
        Com_Printf("  %-24s %3d %3d %3d (%s)\n", ws_color_def[c].palette,
                   ws_rgb[c][0]->integer, ws_rgb[c][1]->integer,
                   ws_rgb[c][2]->integer, ws_palette[c]->string);
    /* What the styled programs read now (last upload), not the cvars. */
    Com_Printf("  in the shader: strength %.2f, style %.0f, main %.0f %.0f %.0f, "
               "second %.0f %.0f %.0f, floor %.0f %.0f %.0f, wall %.0f %.0f %.0f, "
               "ceiling %.0f %.0f %.0f\n", ws_uploaded[0][0], ws_uploaded[0][1],
               ws_uploaded[2][0] * 255.0f, ws_uploaded[2][1] * 255.0f, ws_uploaded[2][2] * 255.0f,
               ws_uploaded[3][0] * 255.0f, ws_uploaded[3][1] * 255.0f, ws_uploaded[3][2] * 255.0f,
               ws_uploaded[4][0] * 255.0f, ws_uploaded[4][1] * 255.0f, ws_uploaded[4][2] * 255.0f,
               ws_uploaded[5][0] * 255.0f, ws_uploaded[5][1] * 255.0f, ws_uploaded[5][2] * 255.0f,
               ws_uploaded[6][0] * 255.0f, ws_uploaded[6][1] * 255.0f, ws_uploaded[6][2] * 255.0f);
    Com_Printf("  last frame: styled face draws %u, batches %u (patch %u, material %u, "
               "brush entity %u), indices %llu\n", ws_last.faces, ws_last.batches,
               ws_last.batches_tess, ws_last.batches_material, ws_last.batches_brush,
               ws_last.indices);
    Com_Printf("  overlay-replay faces kept original %u, program states with the bit %u, "
               "of them with a non-architecture bit %u\n", ws_last.replay_kept,
               ws_last.state_applies, ws_last.state_violations);
}

void R_WorldStyle_Register(void)
{
    const int flags = CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL;

    ws_ssao = Cvar_Get("gl_world_ssao", "0", flags);
    ws_contact = Cvar_Get("gl_world_ssao_strength", "0.55", flags);
    ws_radius = Cvar_Get("gl_world_ssao_radius", "10", flags);
    ws_ssao->changed = ws_contact->changed = ws_warm;
    ws_angle = Cvar_Get("gl_world_style_angle", "32", flags);
    ws_mix = Cvar_Get("gl_world_style_tint", "0", flags);
    ws_seed = Cvar_Get("gl_world_style_seed", "0", flags);
    ws_compare = false;
    Cmd_AddCommand("+world_original", ws_original);
    Cmd_AddCommand("-world_original", ws_back);
    ws_enable      = Cvar_Get("gl_world_style_enable", "0", flags);
    ws_mode        = Cvar_Get("gl_world_style_mode", "0", flags);
    ws_strength    = Cvar_Get("gl_world_style_strength", "1", flags);
    ws_scale       = Cvar_Get("gl_world_style_scale", "64", flags);
    ws_grid_width  = Cvar_Get("gl_world_style_grid_width", "0.03", flags);
    ws_modulation  = Cvar_Get("gl_world_style_modulation", "1", flags);
    ws_contrast    = Cvar_Get("gl_world_style_contrast", "1", flags);
    ws_light_color = Cvar_Get("gl_world_style_light_color", "1", flags);
    ws_levels      = Cvar_Get("gl_world_style_levels", "4", flags);
    for (int c = 0; c < WS_NUM_COLORS; c++) {
        for (int k = 0; k < 3; k++) {
            ws_rgb[c][k] = Cvar_Get(ws_color_def[c].rgb[k], ws_color_def[c].def[k], flags);
            ws_rgb[c][k]->changed = ws_channel_changed;
            ws_channel_changed(ws_rgb[c][k]);
        }
    }
    for (int c = 0; c < WS_NUM_COLORS; c++) {
        char hex[8];
        Q_snprintf(hex, sizeof(hex), "#%02x%02x%02x", atoi(ws_color_def[c].def[0]),
                   atoi(ws_color_def[c].def[1]), atoi(ws_color_def[c].def[2]));
        ws_palette[c] = Cvar_Get(ws_color_def[c].palette, hex, CVAR_NOARCHIVE);
        ws_palette[c]->changed = ws_palette_changed;
        ws_sync_palette(c);
    }

    ws_enable->changed      = ws_enable_changed;
    ws_mode->changed        = ws_mode_changed;
    ws_strength->changed    = ws_strength_changed;
    ws_scale->changed       = ws_scale_changed;
    ws_grid_width->changed  = ws_grid_changed;
    ws_modulation->changed  = ws_modulation_changed;
    ws_contrast->changed    = ws_contrast_changed;
    ws_light_color->changed = ws_light_color_changed;
    ws_levels->changed      = ws_levels_changed;

    /* Saved values loaded before registration go through the same clamps as
     * console and menu input. */
    ws_registered = true;
    ws_enable_changed(ws_enable);
    ws_mode_changed(ws_mode);
    ws_strength_changed(ws_strength);
    ws_scale_changed(ws_scale);
    ws_grid_changed(ws_grid_width);
    ws_modulation_changed(ws_modulation);
    ws_contrast_changed(ws_contrast);
    ws_light_color_changed(ws_light_color);
    ws_levels_changed(ws_levels);
    ws_requested_last = ws_enable->integer && ws_strength->value > 0.0f;

    Cmd_AddCommand("gl_world_style_reset", ws_reset_f);
    Cmd_AddCommand("gl_world_style_status", ws_status_f);
    Cmd_AddCommand("gl_world_style_dump_glsl", ws_dump_glsl_f);
}

void R_WorldStyle_Unregister(void)
{
    cvar_t *const all[] = {
        ws_enable, ws_mode, ws_strength, ws_scale, ws_grid_width, ws_angle, ws_mix, ws_seed,
        ws_modulation, ws_contrast, ws_light_color, ws_levels,
    };

    if (!ws_registered)
        return;
    for (size_t i = 0; i < q_countof(all); i++)
        all[i]->changed = NULL;
    for (int c = 0; c < WS_NUM_COLORS; c++) {
        ws_palette[c]->changed = NULL;
        for (int k = 0; k < 3; k++)
            ws_rgb[c][k]->changed = NULL;
    }
    Cmd_RemoveCommand("+world_original");
    Cmd_RemoveCommand("-world_original");
    ws_ssao->changed = ws_contact->changed = NULL;
    Cmd_RemoveCommand("gl_world_style_reset");
    Cmd_RemoveCommand("gl_world_style_status");
    Cmd_RemoveCommand("gl_world_style_dump_glsl");
    ws_registered = false;
}

void R_WorldStyle_InitGL(void)
{
    qglGenBuffers(1, &ws_ubo);
    GL_BindBufferBase(GL_UNIFORM_BUFFER, UBO_WORLD_STYLE, ws_ubo);
    qglBufferData(GL_UNIFORM_BUFFER, sizeof(ws_uploaded), NULL, GL_DYNAMIC_DRAW);
    /* New storage is undefined: forget what the old buffer held. */
    memset(ws_uploaded, 0, sizeof(ws_uploaded));
}

void R_WorldStyle_ShutdownGL(void)
{
    if (ws_ubo) {
        qglDeleteBuffers(1, &ws_ubo);
        ws_ubo = 0;
    }
}

static void ws_pack(vec4_t b[WORLD_STYLE_VEC4S])
{
    const float scale = Q_clipf(ws_scale->value, 8.0f, 256.0f);

    b[0][0] = ws_styling() ? Q_clipf(ws_strength->value, 0.0f, 1.0f) : 0;
    b[0][1] = (float)Q_clip(ws_mode->integer, 0, (int)q_countof(ws_mode_names) - 1);
    b[0][2] = 1.0f / scale;
    b[0][3] = Q_clipf(ws_grid_width->value, 0.01f, 0.20f);
    b[1][0] = Q_clipf(ws_modulation->value, 0.0f, 2.0f);
    b[1][1] = Q_clipf(ws_contrast->value, 0.0f, 2.0f);
    b[1][2] = Q_clipf(ws_light_color->value, 0.0f, 1.0f);
    b[1][3] = (float)(Q_clip(ws_levels->integer, 2, 8) - 1);   /* intervals */
    for (int c = 0; c < WS_NUM_COLORS; c++) {
        for (int k = 0; k < 3; k++)
            b[2 + c][k] = (float)Q_clip(ws_rgb[c][k]->integer, 0, 255) / 255.0f;
        b[2 + c][3] = 0.0f;
    }
    if (!ws_styling()) b[0][1] = 0;
    ws_art_colors(b[2], b[3], (int)b[0][1]);
    b[2][3] = Q_clipf(ws_angle->value, 0, 180) * 0.017453293f;
    b[3][3] = Q_clipf(ws_seed->value, 0, 99);
}

void R_WorldStyle_SetupFrame(void)
{
    if (ws_frame != glr.drawframe) {
        ws_frame = glr.drawframe;
        ws_last = ws_cur;
        memset(&ws_cur, 0, sizeof(ws_cur));
    }
    if (!ws_registered || !ws_ubo || !R_WorldStyle_Active())
        return;
    /* Compare by value every 3D setup (7 vec4): a palette pick, the reset
     * command or a cfg writes cvars without passing through a callback, and
     * the picture must follow them at once. */
    vec4_t b[WORLD_STYLE_VEC4S];
    ws_pack(b);
    if (memcmp(b, ws_uploaded, sizeof(b))) {
        memcpy(ws_uploaded, b, sizeof(b));
        GL_BindBuffer(GL_UNIFORM_BUFFER, ws_ubo);
        qglBufferSubData(GL_UNIFORM_BUFFER, 0, sizeof(ws_uploaded), ws_uploaded);
    }
}

/* Draw states that are never architecture colour: sky, liquids, AVFX overlays
 * and receivers, meshes, post-process and UI encodes. */
#define WS_EXCLUDED_STATE \
    (GLS_SKY_MASK | GLS_WARP_ENABLE | GLS_DEFAULT_FLARE | GLS_MESH_MASK | \
     GLS_BLUR_MASK | GLS_BLOOM_OUTPUT | GLS_BLOOM_SHELL | GLS_AVFX_WATER | \
     GLS_AVFX_WATER_REALISTIC | GLS_AVFX_SKY | GLS_AVFX_PUDDLE | \
     GLS_AVFX_PUDDLE_SCREEN | GLS_AVFX_PUDDLE_MASK | GLS_AVFX_SNOW | \
     GLS_AVFX_SNOW_INSTANCED | GLS_AVFX_FOAM_ANIM | GLS_AVFX_DUST_ANIM | \
     GLS_AVFX_PARTICLE_SHAPES | GLS_AVFX_PARTICLE_LIT | GLS_AVFX_MIRROR | \
     GLS_AVFX_MODEL_MIRROR | GLS_AVFX_WATER_RING_INSTANCED | \
     GLS_AVFX_VOLCLOUDS_PASS | GLS_AVFX_FLASHLIGHT_SHADOW_CASTER | \
     GLS_HDR_LIGHTNING_PEAK | GLS_SCRGB_ENCODE)

static bool ws_face_owned(const mface_t *surf)
{
    const bsp_t *bsp = gl_static.world.cache;

    if (bsp && bsp->faces && bsp->numfaces > 0) {
        uintptr_t p = (uintptr_t)surf;
        uintptr_t first = (uintptr_t)bsp->faces;
        uintptr_t last = first + (size_t)bsp->numfaces * sizeof(*bsp->faces);
        if (p >= first && p < last && (p - first) % sizeof(*bsp->faces) == 0)
            return true;
    }
    return GL_IsGeoRoundFace(surf);
}

bool R_WorldStyle_FaceEligible(const mface_t *surf, glStateBits_t state)
{
    if (!surf || !surf->texinfo)
        return false;
    if (surf->drawflags & (SURF_SKY | SURF_WARP | SURF_NODRAW))
        return false;
    if (state & WS_EXCLUDED_STATE)
        return false;
    return ws_face_owned(surf);
}

glStateBits_t R_WorldStyle_FaceBits(const mface_t *surf, glStateBits_t state)
{
    if (!R_WorldStyle_Active() || !R_WorldStyle_FaceEligible(surf, state))
        return 0;
    /* Coverings, Post, Crawlers and snow-top replays are later AVFX layers
     * drawn over the already styled base. */
    if (R_AvfxSurfaceMaterials_OverlayReplayActive()) {
        ws_cur.replay_kept++;
        return 0;
    }
    ws_cur.faces++;
    return GLS_WORLD_STYLE;
}

void R_WorldStyle_NoteBatch(glStateBits_t state, unsigned indices)
{
    if (!(state & GLS_WORLD_STYLE))
        return;
    ws_cur.batches++;
    if (state & GLS_BSP_TESS)
        ws_cur.batches_tess++;
    if (state & GLS_AVFX_SURFACE_MATERIALS)
        ws_cur.batches_material++;
    if (glr.ent && glr.ent != &gl_world)
        ws_cur.batches_brush++;
    ws_cur.indices += indices;
}

void R_WorldStyle_NoteState(glStateBits_t bits)
{
    if (!(bits & GLS_WORLD_STYLE))
        return;
    const glStateBits_t key = GL_ShaderCacheKey(bits);
    int i;
    for (i = 0; i < ws_num_keys && ws_keys[i] != key; i++)
        ;
    if (i == ws_num_keys && ws_num_keys < WS_MAX_KEYS)
        ws_keys[ws_num_keys++] = key;
    ws_cur.state_applies++;
    /* Any sky, liquid, AVFX overlay/particle/receiver, mesh or post bit next
     * to the style bit means a non-architecture draw got it. */
    if (bits & WS_EXCLUDED_STATE)
        ws_cur.state_violations++;
}

#define WS_GLSL(...) #__VA_ARGS__ "\n"

static const char ws_glsl[] =
    "layout(std140) uniform WorldStyle {\n"
    "    vec4 u_world_style[7];\n"
    "};\n"
    /* Box-filtered checker: 0/1 cells, converging to 0.5 as the footprint grows. */
    WS_GLSL(
        float q2px_ws_checker(vec2 p, vec2 w) {
            w = max(w, vec2(0.0001));
            vec2 i = 2.0 * (abs(fract((p - 0.5 * w) * 0.5) - 0.5)
                          - abs(fract((p + 0.5 * w) * 0.5) - 0.5)) / w;
            return 0.5 - 0.5 * i.x * i.y;
        }
    )
    /* Box-filtered grid: 1 inside a cell, 0 on a line of width lw (cell units). */
    WS_GLSL(
        float q2px_ws_grid(vec2 p, vec2 w, float lw) {
            w = max(w, vec2(0.0001));
            float n = 1.0 / max(lw, 0.001);
            vec2 a = p + 0.5 * w;
            vec2 b = p - 0.5 * w;
            vec2 i = (floor(a) + min(fract(a) * n, vec2(1.0))
                    - floor(b) - min(fract(b) * n, vec2(1.0))) / (n * w);
            return (1.0 - i.x) * (1.0 - i.y);
        }
    )
    /* Face normal from the derivatives of the eye-relative position, turned
     * toward the eye (culled BSP faces face the eye). */
    WS_GLSL(
        vec3 q2px_ws_face_normal(vec3 dx, vec3 dy, vec3 rel) {
            vec3 n = cross(dx, dy);
            float len2 = dot(n, n);
            if (len2 < 1e-24)
                return vec3(0.0, 0.0, 1.0);
            n *= inversesqrt(len2);
            return dot(n, rel) > 0.0 ? -n : n;
        }
    )
    WS_GLSL(
        float ws_hash(vec2 v) {
            vec3 t = fract(vec3(v.xyx) * vec3(0.1031,0.1030,0.0973));
            t += dot(t,t.yzx + 33.33);
            return fract((t.x+t.y)*t.z);
        }
        float ws_noise(vec2 p) {
            vec2 i=floor(p), f=fract(p);
            f=f*f*(3.0-2.0*f);
            return mix(mix(ws_hash(i),ws_hash(i+vec2(1,0)),f.x),
                       mix(ws_hash(i+vec2(0,1)),ws_hash(i+1.0),f.x),f.y);
        }
        float ws_line(float x, float r, float footprint) {
            float a = max(footprint*0.55,0.001);
            float d = abs(fract(x+0.5)-0.5);
            return (1.0-smoothstep(r-a,r+a,d))*(1.0-smoothstep(0.35,1.0,footprint));
        }
    )
    WS_GLSL(
        vec3 ws_paint(int mode, vec2 p, vec2 w, vec3 q, float dz, vec3 n, float light) {
            vec3 a=u_world_style[2].rgb,b=u_world_style[3].rgb;
            float width=u_world_style[0].w;
            float pitch=max(w.x,w.y);
            float angle=u_world_style[2].a;
            float seed=u_world_style[3].a;
            vec2 dir=vec2(cos(angle),sin(angle));
            float shade=1.0-smoothstep(0.04,0.92,light/(light+0.9));
            float side=dot(n,vec3(0.17,0.23,0.45));
            if (mode==11) return mix(a,b,clamp(0.17-side*0.32+0.14*shade,0.0,0.55));
            if (mode==15) return a*(0.78+side*0.4);
            if (mode==8) return a*(0.96+side*0.4);
            if (mode==10) {
                float h=q.z*4.0;
                float stripe=0.36*ws_line(h,width,dz*4.0)+0.48*ws_line(h/5.0,width*0.4,dz*0.8);
                return mix(a,b,abs(n.z)>0.997 ? 0.18*max(n.z,0.0) : stripe);
            }
            p += vec2(seed,seed*0.75);
            if (mode==7) {
                vec2 cell=floor(p);
                vec2 f=fract(p);
                float flip=step(0.5,ws_hash(cell));
                float split=mix(f.x,1.0-f.x,flip)-f.y;
                float aa=max(0.001,pitch);
                float t=mix(ws_hash(cell+8.1),ws_hash(cell+2.7),smoothstep(-aa,aa,split));
                return mix(a,b,mix(0.36,t*0.72,1.0-smoothstep(0.14,0.8,pitch)));
            }
            if (mode==13) {
                float first=9.0, second=9.0, hue=0.5;
                vec2 cell=floor(p);
                for (int j=-1;j<=1;j++) for(int i=-1;i<=1;i++) {
                    vec2 c=cell+vec2(float(i),float(j));
                    vec2 d=c+0.18+0.64*vec2(ws_hash(c),ws_hash(c+9.7))-p;
                    float r=dot(d,d);
                    if (r<first) { second=first;first=r;hue=ws_hash(c+1.9); }
                    else second=min(second,r);
                }
                float aa=max(0.001,pitch);
                float lead=smoothstep(width-aa,width+aa,second-first);
                vec3 glass=mix(a,b,hue)*(0.8+0.2*ws_hash(vec2(hue)));
                return mix(glass*(0.25+lead*0.75),mix(a,b,0.5),smoothstep(0.08,0.5,pitch));
            }
            float grain=ws_noise(p*3.1)-0.5;
            if (mode==14) {
                float band=shade*3.0+grain*0.48+0.22*ws_noise(p);
                float ink=0.12*floor(band)+0.1*smoothstep(0.2,0.8,fract(band));
                return mix(a,b,ink+0.15*ws_line(band,width*1.6,pitch*5.0));
            }
            vec2 pen=mat2(dir.x,-dir.y,dir.y,dir.x)*p;
            if (mode==9) {
                float aa=clamp(pitch*6.0,0.01,0.35);
                float r=0.10+width*0.8+0.19*shade;
                float dots=1.0-smoothstep(r-aa,r+aa,length(fract(pen*8.0)-0.5));
                return mix(a,b,0.16*floor(shade*3.0)+0.42*shade*mix(dots,0.18,smoothstep(0.025,0.1,pitch)));
            }
            float t=ws_line(pen.x*9.0+grain*0.36,width*2.7+shade*0.09,pitch*9.0);
            if (mode==12)
                return mix(a,b,t*(1.0-shade*0.76)+0.07);
            float crosshatch=ws_line(pen.y*10.0+grain*0.25,width*2.2,pitch*10.0);
            return mix(a,b,clamp(0.10+grain*0.09+t*(0.15+0.47*shade)
                        +0.46*crosshatch*smoothstep(0.32,0.83,shade),0.0,0.90));
        }
    )
    /* The styled base colour.  Patterns use model-local world units projected
     * on the face's dominant plane, so cells keep their size on every texture
     * and move with doors and lifts. */
    WS_GLSL(
        vec3 q2px_ws_albedo(vec3 a0, vec3 pos, vec3 dx, vec3 dy, vec3 n, vec3 light) {
            int mode = int(u_world_style[0].y + 0.5);
            if (mode == 3)
                return vec3(dot(a0, vec3(0.2126, 0.7152, 0.0722)));
            /* Walkable slopes are floor; 0.69 keeps a 45-degree ramp (0.707)
             * clear of the threshold. */
            if (mode == 5)
                return n.z >= 0.69 ? u_world_style[4].rgb
                     : (n.z <= -0.69 ? u_world_style[6].rgb : u_world_style[5].rgb);
            if (mode < 6 && mode != 1 && mode != 2)
                return u_world_style[2].rgb;
            vec3 an = abs(n);
            vec3 q = pos * u_world_style[0].z;
            vec3 qx = dx * u_world_style[0].z;
            vec3 qy = dy * u_world_style[0].z;
            /* The projection plane must not flip inside one face.  Faces at 45
             * degrees (diagonal walls, ramps) are exact ties, so a fixed margin
             * decides them the same way on every pixel: floor plane first,
             * then the x-facing wall plane. */
            vec2 p = q.xy;
            vec2 w = abs(qx.xy) + abs(qy.xy);
            if (max(an.x, an.y) > an.z + 0.02) {
                if (an.x + 0.02 >= an.y) {
                    p = q.yz;
                    w = abs(qx.yz) + abs(qy.yz);
                } else {
                    p = q.xz;
                    w = abs(qx.xz) + abs(qy.xz);
                }
            }
            if (mode >= 6)
                return ws_paint(mode,p,w,q,abs(qx.z)+abs(qy.z),n,
                    dot(light,vec3(0.2126,0.7152,0.0722)));
            if (mode == 1)
                return mix(u_world_style[2].rgb, u_world_style[3].rgb,
                           q2px_ws_checker(p, w));
            float lw = u_world_style[0].w;
            return mix(u_world_style[3].rgb, u_world_style[2].rgb,
                       q2px_ws_grid(p + 0.5 * lw, w, lw));
        }
    )
    /* The styled light: the architectural lighting adjustment of the one
     * evaluated light factor l (colour retention, contrast, steps, modulation). */
    WS_GLSL(
        vec3 q2px_ws_light(vec3 l) {
            int mode = int(u_world_style[0].y + 0.5);
            float lum = max(dot(l, vec3(0.2126, 0.7152, 0.0722)), 0.00001);
            float keep = mode == 3 ? 0.0 : u_world_style[1].z;
            vec3 c = mix(vec3(lum), l, keep);
            float lc = lum;
            if (abs(u_world_style[1].y - 1.0) > 0.0001)
                lc = 0.5 * pow(lum * 2.0, u_world_style[1].y);
            if (mode >= 6) {
                /* Paper and plaster are much brighter than the source
                 * textures. Roll off overbright lightmaps before tinting
                 * so strokes and palette differences remain visible. */
                lc = 0.12 + 0.88 * lc / (0.65 + lc);
                c = mix(vec3(lum), c, 0.20);
            }
            if (mode == 4 || mode == 9)
                lc = floor(lc * u_world_style[1].w + 0.5) / u_world_style[1].w;
            c *= (lc / lum) * u_world_style[1].x;
            return c;
        }
    );

const char *R_WorldStyle_GlslHelpers(void)
{
    return ws_glsl;
}
