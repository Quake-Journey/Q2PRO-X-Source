/*
 * Q2PRO-X 1.5 — "match echo" text effect primitive.
 *
 * ONE bounded interface for a cinematic single-fact echo: a large headline
 * (a number or a name) with a quiet caption under it, arriving out of depth
 * and a directional blur, holding one readable instant while it keeps
 * breathing, and then spreading past the viewer and melting into the air — as
 * if the camera flew forward through the words.
 *
 * Deliberate structure:
 *
 *   - the ENVELOPE is pure arithmetic over a bounded scene clock.  It takes no
 *     renderer, allocates nothing and can be sampled by a fixture at any rate;
 *   - the GEOMETRY is derived from the same envelope plus the real menu-font
 *     layout, so what a test measures is what the frame draws;
 *   - the DRAW path adds exactly one additive light pass (shared with the
 *     accepted startup-logo compositor) plus ordinary batched text.  It never
 *     paints a panel, fill, rectangle, border or table row, and never creates
 *     a shader, program, FBO or texture.
 *
 * Callers own WHICH fact is shown and WHERE; this module owns HOW it lives and
 * dies.  That split is what keeps the Intro director free of draw calls.
 */
#ifndef Q2PROX_TEXT_ECHO_H
#define Q2PROX_TEXT_ECHO_H

#define Q2PX_ECHO_MAX_GHOSTS    5

/* The scene clock is independent of music length.  These are not suggestions
 * for a scheduler to compress: they are the minimum cinematic gesture. */
#define ECHO_PACE_MATERIALIZE       2.40f
#define ECHO_PACE_HOLD              2.60f
#define ECHO_PACE_DISSOLVE          3.40f

#define ECHO_PACE_MIN_MATERIALIZE   2.40f
#define ECHO_PACE_MIN_HOLD          0.45f
#define ECHO_PACE_MIN_DISSOLVE      3.40f

/* Envelope shape, in seconds.  Bounded by Q2PX_TextEcho_ClampTiming(). */
typedef struct {
    float materialize;      /* 2.40 .. 2.80 */
    float hold;             /* 0.45 .. 3.50 — the one readable instant */
    float dissolve;         /* 3.40 .. 4.50 — flies through the viewer */
} q2px_echo_timing_t;

typedef struct {
    bool  alive;            /* anything at all to draw this sample */
    bool  readable;         /* still a sharp fact rather than a passing wash */
    float alpha;            /* sharp-text alpha, 0..1 */
    float scale;            /* ~0.54 in, 1.0 held, 29..37 through screen */
    float spread;           /* blur-like motion spread, 0 at the readable hold */
    float glow;             /* soft rim gain, 0..1 */
    float spark;            /* spark scatter gain, 0..1 */
    float crawl;            /* electric crawl gain, 0..1 */
    float trail;            /* fading letter-trail alpha, 0..1 */
    float burn;             /* occasional ember/burn phase, 0..1 */
    float dx, dy;           /* directional fly-in offset, logical pixels */
    int   ghosts;           /* low-alpha motion ghosts behind the sharp text */
    int   arrival_variant;  /* stable per-seed entrance choreography */
    int   exit_variant;     /* stable per-seed finale choreography */
    int   effect_variant;   /* stable per-seed surrounding-light family */
    float screen_light;     /* whole-frame illumination, 0..1 */
} q2px_echo_env_t;

/* One scene the caller wants drawn.  `seconds` is time since this echo began. */
typedef struct {
    const char         *headline;   /* the number or name — the visual focus */
    const char         *caption;    /* its quiet meaning */
    q2px_echo_timing_t  timing;
    float               seconds;
    float               dir_x, dir_y;   /* fly-in direction, normalized */
    int                 anchor_x;       /* logical px; meaning follows `align` */
    int                 anchor_y;       /* logical px, TOP of the headline row */
    int                 align;          /* UI_LEFT / UI_CENTER / UI_RIGHT */
    float               headline_scale; /* base multiplier for the big text */
    float               presentation_gain;
    unsigned            seed;
    unsigned            headline_rgb; /* 0xRRGGBB, supplied by the moment */
    unsigned            caption_rgb;  /* 0xRRGGBB, supplied by the moment */
} q2px_echo_scene_t;

/* Screen area an echo occupies while it is protected/readable, including its
 * fly-in travel.  The later dissolving fly-through intentionally grows far
 * beyond this bound and through the viewport. */
typedef struct {
    float x, y, w, h;
} q2px_echo_bound_t;

void Q2PX_TextEcho_ClampTiming(q2px_echo_timing_t *t);
float Q2PX_TextEcho_Duration(const q2px_echo_timing_t *t);

/* Pure: no renderer, no globals, no allocation.  Returns false when the echo
 * contributes nothing at this instant (before it starts, after it has died). */
bool Q2PX_TextEcho_Envelope(const q2px_echo_timing_t *timing, float seconds,
                            unsigned seed, q2px_echo_env_t *out);

/* The exact continuously animated colours used by both the readable UI text
 * and the GPU light pass. */
bool Q2PX_TextEcho_AnimatedColors(const q2px_echo_scene_t *scene,
                                  unsigned *headline_rgb,
                                  unsigned *caption_rgb);

/* Worst-case protected/readable bound, so a caller can validate the part that
 * may compete with the composition once instead of praying frame by frame. */
bool Q2PX_TextEcho_MaxBound(const q2px_echo_scene_t *scene,
                            q2px_echo_bound_t *out);

/* Screen bound at this instant. */
bool Q2PX_TextEcho_BoundAt(const q2px_echo_scene_t *scene,
                           const q2px_echo_env_t *env,
                           q2px_echo_bound_t *out);

void Q2PX_TextEcho_Draw(const q2px_echo_scene_t *scene);

#endif /* Q2PROX_TEXT_ECHO_H */
