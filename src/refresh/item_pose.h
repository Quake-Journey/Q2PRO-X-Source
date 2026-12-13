/*
 * Item animation (cl_item_jelly_*, «Анимация предметов»): the refresh side.
 *
 * Owner of the per-frame resolution of the pose candidates the client attaches
 * to pickup draws (r_item_pose_t): model measurement, hard bounds, the
 * visibility guard, the ease-in history and the transform the alias passes
 * apply.  It owns no settings, timing or classification (client item_jelly.c)
 * and no cycle math (item_pose_math.c).
 */
#ifndef REFRESH_ITEM_POSE_H
#define REFRESH_ITEM_POSE_H

void R_ItemPose_Register(void);
void R_ItemPose_Unregister(void);

/* Once per R_RenderFrame, after the view frustum and before any entity pass
 * (flashlight casters, reflections, main view).  Idle when no record carries a
 * candidate. */
void R_ItemPose_ResolveFrame(void);

// Interior points of actual triangles, including replacement models. The
// largest projected face is tried first, then the four silhouette limits.
typedef struct {
    vec3_t point[5];
    float score[5];
    vec3_t side;
} item_surface_t;

bool R_ItemBaseSurface(entity_t *base, item_surface_t *out);

/* GL_SetEntityAxis: apply the resolved vertical scale of glr.ent to
 * glr.entaxis and widen the scalar cull radii to match. */
void R_ItemPose_ApplyAxis(const entity_t *e);

/* Model-space normal correction for the alias shading and shell push-out:
 * xyz = inverse-transpose scale of the resolved pose, w = 1 when active.
 * (1, 1, 1, 0) for every draw without a resolved pose. */
void R_ItemPose_NormalScale(const entity_t *e, vec4_t out);

/* Shared between the world billboard and menu ray test. */
bool R_ItemSymbolRect(const entity_t *e, vec3_t center, float *half_w, float *half_h);

#endif
