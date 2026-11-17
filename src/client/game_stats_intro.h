/*
 * Q2PRO-X 1.5 — bounded read-only Game Statistics consumer inside the Intro.
 *
 * Presents a short sequence of cinematic "match echoes": one personal fact at
 * a time, materializing beside the composition, holding a single readable
 * instant, then widening and dissolving.  It owns WHICH fact and WHERE; the
 * HOW belongs to q2prox_text_echo.
 *
 * Entry points are main-thread and allocation-free:
 *
 *   GSIntro_DrawEchoes()   ordinary UI drawing in the ordinary UI phase, after
 *                          the accepted compositor pass has completed and
 *                          restored its state.  Receives the panel and logo
 *                          rects so echoes can never cover them.
 *   GSIntro_Reset()        drops the cached projection so a cancel, a map load
 *                          or a replayed Intro can never show stale facts.
 *   GSIntro_SampleTimeline() fixture seam: resolves the same timeline for an
 *                          arbitrary layout, projection, seed and instant
 *                          WITHOUT touching the renderer.
 */
#ifndef Q2PROX_GAME_STATS_INTRO_H
#define Q2PROX_GAME_STATS_INTRO_H

#include "client/demo_library.h"

/* Everything the director is allowed to know about the frame.  Anchors are
 * derived from the panel and the logo — never from raw screen edges. */
typedef struct {
    int width, height;              /* logical menu canvas */
    int panel_x, panel_y, panel_w, panel_h;
    int logo_x, logo_y, logo_w, logo_h;
    int status_y;                   /* top of the status band; <=0 = none */
} gsi_layout_t;

typedef struct {
    int   moment;                   /* GSI_MOMENT_* ; -1 = nothing */
    int   anchor;                   /* index into the validated anchor set */
    bool  readable;                 /* a fact a person can read right now */
    float x, y, w, h;               /* logical-pixel bound at this instant */
    float alpha, scale, spread;
    float glow, spark, crawl;
    float trail, burn;
    float screen_light;
    int   arrival_variant, exit_variant, effect_variant;
    unsigned tint_rgb;
    char  headline[64];
    char  caption[192];
} gsi_echo_sample_t;

enum {
    /* The opening two are fixed and always first: the sequence introduces
     * itself to the person watching it before it starts quoting numbers at
     * them.  Everything after is shuffled from the session seed. */
    GSI_MOMENT_GREETING = 0,
    GSI_MOMENT_LAST_GAME,
    GSI_MOMENT_FIRST_SHUFFLED,
    GSI_MOMENT_MATCHES = GSI_MOMENT_FIRST_SHUFFLED,
    GSI_MOMENT_RESULTS,
    GSI_MOMENT_COMBAT,
    GSI_MOMENT_KILL_WEAPON,
    GSI_MOMENT_DEATH_WEAPON,
    GSI_MOMENT_PICKUPS,
    GSI_MOMENT_MAP,
    GSI_MOMENT_MOD,
    GSI_MOMENT_OPPONENT,
    GSI_MOMENT_COUNT
};

/* Every ordinary moment plus one complete line for every strategic pickup.
 * The sequence never rotates or drops pickup types between launches. */
#define GSI_MAX_ECHOES  (GSI_MOMENT_COUNT - 1 + DLI_INTRO_MAX_PICKUPS)

void GSIntro_DrawEchoes(const gsi_layout_t *layout);
void GSIntro_Reset(void);

/* Why nothing was drawn, in the order the director gives up.  A diagnostic
 * that only says "0 echoes" cannot distinguish "no data" from "no room". */
typedef enum {
    GSI_WHY_DREW = 0,
    GSI_WHY_DISABLED,
    GSI_WHY_NO_INTRO,
    GSI_WHY_NO_PROJECTION,
    GSI_WHY_NO_GAIN,
    GSI_WHY_EMPTY_SCHEDULE,
    GSI_WHY_BETWEEN_ECHOES,
    GSI_WHY_NO_VALID_ANCHOR,
    GSI_WHY_COUNT
} gsi_why_t;

/* The last real frame the director saw: the layout the MENU handed it, what
 * it scheduled, and why it did or did not draw. */
typedef struct {
    bool         seen;
    int          menu_frames;       /* modern menu frames observed */
    int          main_frames;       /* of those, on the `main` menu */
    int          panel_frames;      /* of those, with a resolvable panel */
    gsi_layout_t layout;
    float        visual_seconds, duration_seconds, tail_seconds;
    int          matches;
    int          scheduled;
    int          drew;              /* echoes drawn since the last report */
    gsi_why_t    why;
    int          anchor_rejects;    /* candidates refused in the last attempt */
} gsi_diag_t;

void GSIntro_GetDiagnostics(gsi_diag_t *out);

/* Called by the modern menu on EVERY frame it draws, before it decides whether
 * the director is eligible.  Without this, "the director never ran" cannot be
 * told apart from "the menu never drew". */
void GSIntro_NoteMenuFrame(bool is_main, bool have_panel);

/* Returns the number of LIVE echoes at `t` (0 or 1 by construction) and fills
 * `out`.  `total`/`tail` are the Intro presentation clock in seconds. */
int  GSIntro_SampleTimeline(const gsi_layout_t *layout,
                            const dli_intro_projection_t *proj,
                            unsigned session_seed, float total, float tail,
                            float t, gsi_echo_sample_t *out, int max_out);

/* Number of echoes the director scheduled for this projection/seed/clock, and
 * the [start, end) window of echo `i`.  Used to prove delay, bounded duration
 * and non-zero gaps without rasterizing anything. */
int  GSIntro_ScheduleCount(const dli_intro_projection_t *proj,
                           unsigned session_seed, float total, float tail);
bool GSIntro_ScheduleWindow(const dli_intro_projection_t *proj,
                            unsigned session_seed, float total, float tail,
                            int index, float *start, float *end, int *moment);

#endif /* Q2PROX_GAME_STATS_INTRO_H */
