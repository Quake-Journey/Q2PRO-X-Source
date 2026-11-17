/*
Q2PRO-X - item highlight semantic intent (engine-free client seam).

This small client-side plan says WHAT is requested.  Renderer capability,
geometry, pose, fusion, batching, alpha ownership and completion are resolved
by VisHighlightComposer at the client/renderer seam.

Contract:
  - style 1 requests one outline operation;
  - style 2 requests one accepted textured/material fill operation;
  - style 3 requests the exact style-1 outline plus exact style-2 fill;
  - the client never suppresses fill based on an intended renderer fold.
*/
#ifndef VIS_ITEMS_PLAN_H
#define VIS_ITEMS_PLAN_H

#include <stdbool.h>

#define VI_PLAN_STYLE_SHELL       1
#define VI_PLAN_STYLE_TINT        2
#define VI_PLAN_STYLE_SHELL_TINT  3

typedef struct {
    bool  shell_companion;       /* one expanded-shell companion entity     */
    int   interior_draws;        /* semantic textured/material fill count   */
    float tint_alpha;            /* weight of the constant tint             */
    float shell_alpha;
} vi_highlight_plan_t;

static inline vi_highlight_plan_t vi_highlight_plan(int style, float brightness,
                                                    float alpha, float shell_alpha)
{
    vi_highlight_plan_t p;
    const float gain = brightness < 0.0f ? 0.0f : brightness;
    p.shell_companion = false;
    p.interior_draws = 0;
    p.tint_alpha = 0.0f;
    p.shell_alpha = 0.0f;
    if (gain <= 0.0f)
        return p;
    if (style == VI_PLAN_STYLE_SHELL || style == VI_PLAN_STYLE_SHELL_TINT) {
        p.shell_companion = true;
        p.shell_alpha = shell_alpha < 0.0f ? 0.0f : shell_alpha > 1.0f ? 1.0f : shell_alpha;
    }
    if (style == VI_PLAN_STYLE_TINT || style == VI_PLAN_STYLE_SHELL_TINT) {
        p.interior_draws = 1;
        p.tint_alpha = alpha < 0.0f ? 0.0f : alpha > 1.0f ? 1.0f : alpha;
    }
    return p;
}

#endif /* VIS_ITEMS_PLAN_H */
