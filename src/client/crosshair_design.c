// Optional HUD reticles. Classic picture selection remains owned by screen.c.
#include "client.h"

static const crosshair_design_t presets[] = {
    // arms, length, gap, thickness, dot diameter, ring radius, outline
    { ARMS_CROSS,       5, 2, 1, 0, 0, 1 },
    { ARMS_NONE,        0, 0, 1, 3, 0, 1 },
    { ARMS_T,           7, 3, 2, 0, 0, 1 },
    { ARMS_NONE,        0, 0, 1, 1, 6, 1 },
    { ARMS_CORNERS,     4, 4, 1, 0, 0, 1 },
    { ARMS_HORIZONTAL,  8, 3, 1, 1, 0, 1 },
};
enum { CUSTOM = q_countof(presets) + 1 };

typedef struct {
    cvar_t *mode, *arms, *length, *gap, *thickness, *dot, *ring, *outline, *color;
} design_vars_t;
static design_vars_t settings[2];

void CH_InitDesigns(void)
{
    const int flags = CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL;
    settings[0].mode = Cvar_Get("ch_design", "0", flags);
    settings[0].arms = Cvar_Get("ch_design_arms", "0", flags);
    settings[0].length = Cvar_Get("ch_design_length", "6", flags);
    settings[0].gap = Cvar_Get("ch_design_gap", "3", flags);
    settings[0].thickness = Cvar_Get("ch_design_thickness", "1", flags);
    settings[0].dot = Cvar_Get("ch_design_dot", "2", flags);
    settings[0].ring = Cvar_Get("ch_design_ring", "0", flags);
    settings[0].outline = Cvar_Get("ch_design_outline", "1", flags);
    settings[0].color = Cvar_Get("ch_design_color", "0", flags);

    settings[1].mode = Cvar_Get("cl_zoom_ch_design", "0", flags);
    settings[1].arms = Cvar_Get("cl_zoom_ch_design_arms", "0", flags);
    settings[1].length = Cvar_Get("cl_zoom_ch_design_length", "6", flags);
    settings[1].gap = Cvar_Get("cl_zoom_ch_design_gap", "3", flags);
    settings[1].thickness = Cvar_Get("cl_zoom_ch_design_thickness", "1", flags);
    settings[1].dot = Cvar_Get("cl_zoom_ch_design_dot", "2", flags);
    settings[1].ring = Cvar_Get("cl_zoom_ch_design_ring", "0", flags);
    settings[1].outline = Cvar_Get("cl_zoom_ch_design_outline", "1", flags);
    settings[1].color = Cvar_Get("cl_zoom_ch_design_color", "0", flags);
}

bool CH_DesignEnabled(bool zoom)
{
    int mode = settings[zoom].mode->integer;
    return mode > 0 && mode <= CUSTOM;
}

void CH_SetDesignSample(bool zoom, float scale, crosshair_sample_t *sample)
{
    const design_vars_t *v = &settings[zoom];
    int mode = v->mode->integer;
    if (mode <= 0 || mode > CUSTOM)
        return;

    sample->design = mode == CUSTOM ? (crosshair_design_t){
        Q_clip(v->arms->integer, ARMS_CROSS, ARMS_NONE),
        Q_clip(v->length->integer, 0, 16), Q_clip(v->gap->integer, 0, 12),
        Q_clipf(v->thickness->value, .1f, 5.f), Q_clip(v->dot->integer, 0, 9),
        Q_clip(v->ring->integer, 0, 16), Q_clip(v->outline->integer, 0, 2)
    } : presets[mode - 1];
    static const byte colors[][3] = {
        {255,255,255}, {60,255,95}, {80,230,255}, {255,231,55},
        {255,86,216}, {255,76,76}, {255,154,58}
    };
    int color = v->color->integer;
    if (color > 0 && color <= q_countof(colors)) {
        const byte *rgb = colors[color - 1];
        color_t original = { .u32 = sample->color };
        sample->color = MakeColor(rgb[0], rgb[1], rgb[2], original.u8[3]);
    }
    sample->design_scale = Q_clipf(scale, 0.1f, 10.0f);
    sample->width = sample->height = Q_rint((CH_DesignReach(&sample->design) * 2 + 1) * sample->design_scale);
    sample->style = mode;
}

void CH_DrawDesign(const crosshair_sample_t *sample, int x, int y, float scale)
{
    R_DrawCrosshairDesign(&sample->design, x, y, sample->design_scale * scale, sample->color);
}
