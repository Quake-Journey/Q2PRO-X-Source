/*
 * Q2PRO-X 1.5 — "match echo" text effect primitive.  See q2prox_text_echo.h
 * for the contract; this file is the whole implementation.
 */

#include "client.h"
#include "ui/ui.h"
#include "q2prox_text_echo.h"

/* A line must have time to arrive, be read without hurry, and fly completely
 * through the camera.  Music length never changes this local clock. */
#define ECHO_MATERIALIZE_MIN    ECHO_PACE_MIN_MATERIALIZE
#define ECHO_MATERIALIZE_MAX    2.80f
#define ECHO_HOLD_MIN           ECHO_PACE_MIN_HOLD
#define ECHO_HOLD_MAX           3.50f
#define ECHO_DISSOLVE_MIN       ECHO_PACE_MIN_DISSOLVE
#define ECHO_DISSOLVE_MAX       4.50f

#define ECHO_FLY_MIN_PX         10.0f
#define ECHO_FLY_MAX_PX         26.0f
/* The line arrives from depth: small and soft, growing into place. */
#define ECHO_BREATH_AMPLITUDE   0.014f   /* never freezes at the hold */
/* ...and it does NOT fade where it stands.  It keeps coming, spreading past
 * the viewer and melting into the air, which is what makes the sequence read
 * as flying forward through the words rather than as labels switching. */
#define ECHO_CAPTION_GAP        3        /* logical px under the headline */
#define ECHO_READABLE_SPREAD    0.16f    /* above this it is light, not a fact */

static float echo_smooth(float x)
{
    x = Q_clipf(x, 0.0f, 1.0f);
    return x * x * (3.0f - 2.0f * x);
}

/* Zero velocity and acceleration at both ends, without the compressed visible
 * middle created by applying smoothstep twice. */
static float echo_smoother(float x)
{
    x = Q_clipf(x, 0.0f, 1.0f);
    return x * x * x * (x * (x * 6.0f - 15.0f) + 10.0f);
}

void Q2PX_TextEcho_ClampTiming(q2px_echo_timing_t *t)
{
    if (!t)
        return;
    t->materialize = Q_clipf(t->materialize, ECHO_MATERIALIZE_MIN,
                             ECHO_MATERIALIZE_MAX);
    t->hold        = Q_clipf(t->hold, ECHO_HOLD_MIN, ECHO_HOLD_MAX);
    t->dissolve    = Q_clipf(t->dissolve, ECHO_DISSOLVE_MIN, ECHO_DISSOLVE_MAX);
}

float Q2PX_TextEcho_Duration(const q2px_echo_timing_t *t)
{
    if (!t)
        return 0.0f;
    q2px_echo_timing_t c = *t;
    Q2PX_TextEcho_ClampTiming(&c);
    return c.materialize + c.hold + c.dissolve;
}

bool Q2PX_TextEcho_Envelope(const q2px_echo_timing_t *timing, float seconds,
                            unsigned seed, q2px_echo_env_t *out)
{
    if (!out)
        return false;
    memset(out, 0, sizeof(*out));
    out->scale = 1.0f;
    if (!timing)
        return false;

    q2px_echo_timing_t t = *timing;
    Q2PX_TextEcho_ClampTiming(&t);
    const float total = t.materialize + t.hold + t.dissolve;
    if (seconds < 0.0f || seconds >= total)
        return false;

    /* Two independent progress values instead of one global phase: the entrance
     * and the death are different gestures and must be tunable apart. */
    const float raw_m = Q_clipf(seconds / t.materialize, 0.0f, 1.0f);
    const float m = echo_smooth(raw_m);
    const float raw_d = Q_clipf((seconds - t.materialize - t.hold) /
                                t.dissolve, 0.0f, 1.0f);
    const float d = echo_smooth(raw_d);

    out->arrival_variant = (int)((seed >> 13) % 3u);
    out->exit_variant = (int)((seed >> 19) % 3u);
    out->effect_variant = (int)((seed >> 7) % 4u);

    /* The whole long entrance remains visible instead of racing through its
     * middle; seeded variants still own motion and sharpening, not opacity. */
    const float reveal = echo_smoother(raw_m);
    float motion_m = m;
    float sharpen_m = m;
    if (out->arrival_variant == 1) {
        motion_m = echo_smooth(m);
        sharpen_m = m * m;
    } else if (out->arrival_variant == 2) {
        motion_m = m * m * (2.0f - m);
        sharpen_m = echo_smooth(m * m * (2.0f - m));
    }

    /* Motion spread is 1 at both ends and 0 through the hold.  Everything
     * optical hangs off this single value, which is what makes "sharpens into
     * one readable instant" a property of the maths rather than a hope. */
    const float spread = Q_clipf(max(1.0f - sharpen_m, d), 0.0f, 1.0f);

    out->alive    = true;
    out->spread   = spread;
    out->readable = spread <= ECHO_READABLE_SPREAD;

    /* The solid letter surface melts faster than its emitted light.  This
     * prevents a screen-sized glyph from looking like a sheet of tinted
     * plastic while its luminous wake can still wash over the Intro/menu. */
    const float luminous_presence = reveal * (1.0f - d);
    const float text_fade = (1.0f - d) * (1.0f - 0.62f * d);
    out->alpha = Q_clipf(reveal * text_fade, 0.0f, 1.0f);

    /* Dynamic scale: arrives out of depth, keeps a very slow breath so the
     * held frame is never a frozen label, then accelerates PAST the viewer.
     * Cubic perspective growth is continuous and accelerates naturally.  The
     * much larger final scale carries the glyphs beyond the viewport while the
     * independent gradual alpha still leaves the whole flight visible. */
    const float phase = (float)(seed & 1023u) * (6.2831853f / 1024.0f);
    const float breath = 1.0f + ECHO_BREATH_AMPLITUDE *
                         sinf(phase + seconds * 0.85f);
    static const float scale_in[3] = { 0.54f, 0.63f, 0.71f };
    static const float finale[3] = { 28.0f, 32.0f, 36.0f };
    out->scale = (scale_in[out->arrival_variant] +
                  (1.0f - scale_in[out->arrival_variant]) * motion_m) * breath +
                 finale[out->exit_variant] * d * d * d;

    /* A real trailing afterimage, strongest in the middle of the departure
     * and mathematically zero at both ends.  One in five seeded echoes also
     * warms into an ember-like burn; this is stable for the whole scene. */
    const float trail_curve = 4.0f * d * (1.0f - d);
    out->trail = Q_clipf(trail_curve *
                         (0.085f + 0.012f * (float)out->exit_variant),
                         0.0f, 1.0f);
    if (((seed >> 25) % 5u) == 0u)
        out->burn = Q_clipf(trail_curve, 0.0f, 1.0f);

    /* Light layers swell at both ends and retreat to a thin rim at the hold,
     * so the readable instant is text, not fireworks. */
    out->glow  = Q_clipf(0.22f + 0.78f * spread, 0.0f, 1.0f) *
                 luminous_presence;
    out->spark = Q_clipf(spread * spread * 1.15f, 0.0f, 1.0f) *
                 luminous_presence;
    out->crawl = Q_clipf(spread * 1.05f, 0.0f, 1.0f) *
                 luminous_presence;
    /* Unlike the local halo, this drives a cheap fullscreen wash behind the
     * menu.  It never disappears during the readable hold, where the user
     * must be able to notice the letters lighting the scene. */
    out->screen_light = Q_clipf((0.42f + 0.38f * spread) *
                                luminous_presence, 0.0f, 1.0f);

    /* A restrained directional entrance; the dissolve drifts only a hair
     * further so the death reads as evaporation, not as an exit. */
    const float fly = ECHO_FLY_MIN_PX +
        (float)((seed >> 10) & 63u) * (1.0f / 63.0f) *
        (ECHO_FLY_MAX_PX - ECHO_FLY_MIN_PX);
    out->dx = 0.0f;
    out->dy = 0.0f;
    out->ghosts = out->trail > 0.004f ? Q2PX_ECHO_MAX_GHOSTS
                                      : (spread > 0.04f ? 3 : 0);
    out->dx = (1.0f - motion_m) * fly;
    out->dy = (1.0f - motion_m) * fly;
    out->dx += d * fly * 0.18f;
    out->dy += d * fly * 0.18f;
    return true;
}

static float echo_trail_step(const q2px_echo_env_t *env)
{
    return 3.0f + 7.0f * env->spread + 10.0f * env->spread * env->spread;
}

static float echo_trail_scale(const q2px_echo_env_t *env, int ghost)
{
    return env->scale * max(0.72f, 1.0f - 0.045f * (float)ghost);
}

/* Logical-pixel size of a laid-out echo at a given scale. */
static void echo_text_size(const q2px_echo_scene_t *s, float scale,
                           int *head_w, int *head_h, int *cap_w, int *cap_h)
{
    const int row = UI_MenuRowHeight();
    const float hs = max(s->headline_scale, 0.1f) * max(scale, 0.01f);
    *head_w = UI_MenuFont_TextWidthScale(s->headline, hs);
    *head_h = (int)((float)row * hs + 0.5f);
    if (s->caption && s->caption[0]) {
        const float cs = max(scale, 0.01f);
        *cap_w = UI_MenuFont_TextWidthScale(s->caption, cs);
        *cap_h = (int)((float)row * cs + 0.5f);
    } else {
        *cap_w = 0;
        *cap_h = 0;
    }
}

static void echo_bound_for(const q2px_echo_scene_t *s, float scale,
                           float dx, float dy, q2px_echo_bound_t *out)
{
    int hw, hh, cw, ch;
    echo_text_size(s, scale, &hw, &hh, &cw, &ch);
    const int w = max(hw, cw);
    const int caption_gap = (int)((float)ECHO_CAPTION_GAP *
                                  max(scale, 0.01f) + 0.5f);
    const int h = hh + (ch ? caption_gap + ch : 0);

    float x = (float)s->anchor_x;
    if ((s->align & UI_CENTER) == UI_CENTER)
        x -= (float)w * 0.5f;
    else if (s->align & UI_RIGHT)
        x -= (float)w;

    out->x = x - dx;
    out->y = (float)s->anchor_y - dy;
    out->w = (float)w;
    out->h = (float)h;
}

bool Q2PX_TextEcho_MaxBound(const q2px_echo_scene_t *scene,
                            q2px_echo_bound_t *out)
{
    if (!scene || !out || !scene->headline || !scene->headline[0])
        return false;

    /* Peak scale and peak travel, taken from the envelope's own constants
     * rather than guessed, so an anchor validated once stays valid for the
     * whole life of the echo.
     *
     * The fly-through is deliberately NOT included: the envelope guarantees
     * that the enlarged tail has already become a faint wash.  This bound is
     * the protected/readable portion of the scene, not the whole lifetime. */
    const float peak_scale = 1.0f + ECHO_BREATH_AMPLITUDE;
    const float travel = ECHO_FLY_MAX_PX;

    q2px_echo_bound_t big;
    echo_bound_for(scene, peak_scale, 0.0f, 0.0f, &big);

    /* The entrance offset moves the whole block along +dir; account for both
     * signs so a caller need not know which way this seed will fly. */
    out->x = big.x - travel;
    out->y = big.y - travel;
    out->w = big.w + travel * 2.0f;
    out->h = big.h + travel * 2.0f;
    return out->w > 0.0f && out->h > 0.0f;
}

bool Q2PX_TextEcho_BoundAt(const q2px_echo_scene_t *scene,
                           const q2px_echo_env_t *env,
                           q2px_echo_bound_t *out)
{
    if (!scene || !env || !out || !env->alive ||
        !scene->headline || !scene->headline[0])
        return false;
    echo_bound_for(scene, env->scale,
                   env->dx * scene->dir_x, env->dy * scene->dir_y, out);
    if (env->trail > 0.004f) {
        const float step = echo_trail_step(env);
        for (int g = 1; g <= env->ghosts; g++) {
            q2px_echo_bound_t ghost;
            echo_bound_for(scene, echo_trail_scale(env, g),
                           env->dx * scene->dir_x -
                               scene->dir_x * step * (float)g,
                           env->dy * scene->dir_y -
                               scene->dir_y * step * (float)g,
                           &ghost);
            const float x2 = max(out->x + out->w, ghost.x + ghost.w);
            const float y2 = max(out->y + out->h, ghost.y + ghost.h);
            out->x = min(out->x, ghost.x);
            out->y = min(out->y, ghost.y);
            out->w = x2 - out->x;
            out->h = y2 - out->y;
        }
    }
    return out->w > 0.0f && out->h > 0.0f;
}

static int echo_rgb(unsigned rgb, int shift, int fallback)
{
    int v = (int)((rgb >> shift) & 255u);
    return rgb ? v : fallback;
}

static int echo_mix_channel(int from, int to, float amount)
{
    return Q_clip((int)((float)from + (float)(to - from) * amount + 0.5f),
                  0, 255);
}

static unsigned echo_pack_rgb(int r, int g, int b)
{
    return ((unsigned)Q_clip(r, 0, 255) << 16) |
           ((unsigned)Q_clip(g, 0, 255) << 8) |
            (unsigned)Q_clip(b, 0, 255);
}

bool Q2PX_TextEcho_AnimatedColors(const q2px_echo_scene_t *scene,
                                  unsigned *headline_rgb,
                                  unsigned *caption_rgb)
{
    if (!scene || !scene->headline || !scene->headline[0])
        return false;

    const float seed_phase = (float)(scene->seed & 2047u) *
                             (6.2831853f / 2048.0f);
    const float phase = seed_phase + scene->seconds * 0.92f;
    /* Three out-of-phase waves form a continuous saturated travelling
     * palette.  The authored fact tint remains present, but cannot freeze the
     * word into one colour for the duration of the scene. */
    const int pr = (int)((0.52f + 0.48f * sinf(phase)) * 255.0f + 0.5f);
    const int pg = (int)((0.52f + 0.48f * sinf(phase + 2.0943951f)) *
                         255.0f + 0.5f);
    const int pb = (int)((0.52f + 0.48f * sinf(phase + 4.1887902f)) *
                         255.0f + 0.5f);
    const int br = echo_rgb(scene->headline_rgb, 16, 238);
    const int bg = echo_rgb(scene->headline_rgb, 8, 248);
    const int bb = echo_rgb(scene->headline_rgb, 0, 255);
    const float shimmer = 0.58f + 0.12f * sinf(phase * 2.13f + 0.7f);
    const int hr = echo_mix_channel(br, pr, shimmer);
    const int hg = echo_mix_channel(bg, pg, shimmer);
    const int hb = echo_mix_channel(bb, pb, shimmer);
    if (headline_rgb)
        *headline_rgb = echo_pack_rgb(hr, hg, hb);

    const int cr = echo_rgb(scene->caption_rgb, 16, 150);
    const int cg = echo_rgb(scene->caption_rgb, 8, 178);
    const int cb = echo_rgb(scene->caption_rgb, 0, 205);
    if (caption_rgb)
        *caption_rgb = echo_pack_rgb(echo_mix_channel(cr, pg, 0.34f),
                                     echo_mix_channel(cg, pb, 0.34f),
                                     echo_mix_channel(cb, pr, 0.34f));
    return true;
}

void Q2PX_TextEcho_Draw(const q2px_echo_scene_t *scene)
{
    if (!scene || !scene->headline || !scene->headline[0])
        return;

    q2px_echo_env_t env;
    if (!Q2PX_TextEcho_Envelope(&scene->timing, scene->seconds,
                                scene->seed, &env))
        return;

    const float gain = Q_clipf(scene->presentation_gain, 0.0f, 1.0f);
    if (gain <= 0.01f || (env.alpha <= 0.004f && env.glow <= 0.004f))
        return;

    q2px_echo_bound_t b;
    echo_bound_for(scene, env.scale,
                   env.dx * scene->dir_x, env.dy * scene->dir_y, &b);

    const float hs = max(scene->headline_scale, 0.1f) * env.scale;
    int hw, hh, cw, ch;
    echo_text_size(scene, env.scale, &hw, &hh, &cw, &ch);

    /* Headline and caption share ONE centre line — the block's, not their own
     * — so a long caption under a short number stays a composition instead of
     * two independently floating strings. */
    const int head_x = (int)(b.x + (float)max(hw, cw) * 0.5f + 0.5f);
    const int head_y = (int)(b.y + 0.5f);

    /* ---- light layer -------------------------------------------------
     * Real laid-out glyph rectangles, so the rim, sparks and crawls hug the
     * letters that are actually on screen.  When the modern font is off there
     * is no atlas geometry, and rather than invent a box we simply skip the
     * light and let the plain text carry the moment. */
    menu_font_layout_glyph_t glyphs[R_TEXT_ECHO_MAX_GLYPHS];
    menu_font_layout_bound_t gb;
    int nglyphs = UI_MenuFont_LayoutScale(head_x, head_y, UI_CENTER,
                                          scene->headline, hs,
                                          glyphs, q_countof(glyphs), &gb);
    unsigned animated_head = scene->headline_rgb;
    unsigned animated_caption = scene->caption_rgb;
    Q2PX_TextEcho_AnimatedColors(scene, &animated_head, &animated_caption);

    if (nglyphs > 0 && (env.glow > 0.004f || env.spark > 0.004f ||
                        env.crawl > 0.004f || env.screen_light > 0.004f)) {
        r_text_echo_glyph_t rg[R_TEXT_ECHO_MAX_GLYPHS];
        for (int i = 0; i < nglyphs; i++) {
            rg[i].x = glyphs[i].x;
            rg[i].y = glyphs[i].y;
            rg[i].w = glyphs[i].w;
            rg[i].h = glyphs[i].h;
            rg[i].s1 = glyphs[i].s1;
            rg[i].t1 = glyphs[i].t1;
            rg[i].s2 = glyphs[i].s2;
            rg[i].t2 = glyphs[i].t2;
        }
        /* Pad the quad by the widest light radius the shader can reach, so a
         * halo is never clipped into a straight edge — a straight edge is
         * exactly the rectangle silhouette this effect must not have. */
        const float pad = (float)hh * 3.5f + 12.0f;
        r_text_echo_scene_t rs = {
            .logical_w = uis.width,
            .logical_h = uis.height,
            .bound_x = gb.x - pad,
            .bound_y = gb.y - pad,
            .bound_w = gb.w + pad * 2.0f,
            .bound_h = gb.h + pad * 2.0f,
            .glyphs = rg,
            .glyph_atlas = UI_MenuFont_Atlas(),
            .num_glyphs = nglyphs,
            .glyph_scale = env.scale,
            .scene_seconds = scene->seconds,
            .alpha_gain = env.glow,
            .spread = env.spread,
            .spark_gain = env.spark,
            .crawl_gain = env.crawl,
            .screen_light = env.screen_light,
            .tint_rgb = animated_head,
            .effect_variant = env.effect_variant,
            .presentation_gain = gain,
            .seed = scene->seed,
        };
        R_DrawStartupIntroTextEcho(&rs);
    }

    /* ---- motion ghosts -----------------------------------------------
     * Cheap, honest blur: the same text a few pixels back along the direction
     * of travel at a fraction of the alpha.  Their contribution is exactly
     * zero once `spread` reaches zero, and again once the echo has died. */
    const int base_r = echo_rgb(animated_head, 16, 238);
    const int base_g = echo_rgb(animated_head, 8, 248);
    const int base_b = echo_rgb(animated_head, 0, 255);
    const float ghost_step = env.trail > 0.004f ? echo_trail_step(&env)
        : 2.0f + 6.0f * env.spread + 14.0f * env.spread * env.spread;
    for (int g = env.ghosts; g > 0; g--) {
        float k = (float)g / (float)Q2PX_ECHO_MAX_GHOSTS;
        float ghost_alpha = env.trail > 0.004f
            ? env.trail * (1.0f - k * 0.66f)
            : env.alpha * env.spread * 0.275f * (1.0f - k * 0.6f);
        int a = (int)(ghost_alpha * gain * 255.0f);
        if (a < 3)
            continue;
        int gx = head_x + (int)(scene->dir_x * ghost_step * (float)g);
        int gy = head_y + (int)(scene->dir_y * ghost_step * (float)g);
        float warm = env.burn * (1.0f - 0.35f * k);
        R_SetColor(MakeColor(echo_mix_channel(base_r, 255, warm),
                             echo_mix_channel(base_g, 112, warm),
                             echo_mix_channel(base_b, 24, warm),
                             min(a, 255)));
        float ghost_hs = max(scene->headline_scale, 0.1f) *
                         echo_trail_scale(&env, g);
        UI_DrawMenuTextScale(gx, gy, UI_CENTER, scene->headline, ghost_hs);
    }

    /* ---- the fact itself ---------------------------------------------- */
    int head_a = (int)(env.alpha * gain * 255.0f);
    const float warm = env.burn * 0.92f;
    R_SetColor(MakeColor(echo_mix_channel(base_r, 255, warm),
                         echo_mix_channel(base_g, 126, warm),
                         echo_mix_channel(base_b, 28, warm),
                         Q_clip(head_a, 0, 255)));
    UI_DrawMenuTextScale(head_x, head_y, UI_CENTER, scene->headline, hs);

    if (env.burn > 0.02f) {
        int ember_a = (int)(env.trail * env.burn * gain * 118.0f);
        R_SetColor(MakeColor(255, 82, 12, Q_clip(ember_a, 0, 255)));
        UI_DrawMenuTextScale(head_x + (int)(scene->dir_y * 2.0f),
                             head_y - (int)(scene->dir_x * 2.0f),
                             UI_CENTER, scene->headline, hs * 1.012f);
    }

    if (ch) {
        /* The meaning is deliberately quieter and smaller than the number, so
         * the composition has a subject instead of two competing sentences. */
        int cap_a = (int)(env.alpha * gain * 165.0f);
        int cap_r = echo_rgb(animated_caption, 16, 150);
        int cap_g = echo_rgb(animated_caption, 8, 178);
        int cap_b = echo_rgb(animated_caption, 0, 205);
        R_SetColor(MakeColor(echo_mix_channel(cap_r, 235, warm * 0.55f),
                             echo_mix_channel(cap_g, 112, warm * 0.55f),
                             echo_mix_channel(cap_b, 30, warm * 0.55f),
                             Q_clip(cap_a, 0, 255)));
        const int caption_gap = (int)((float)ECHO_CAPTION_GAP *
                                      max(env.scale, 0.01f) + 0.5f);
        UI_DrawMenuTextScale(head_x, head_y + hh + caption_gap,
                             UI_CENTER, scene->caption, env.scale);
    }
    R_ClearColor();
}
