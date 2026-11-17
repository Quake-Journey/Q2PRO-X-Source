/*
 * Item animation (cl_item_jelly_*, «Анимация предметов»): the client side.
 *
 * Owner of the settings (global, clamped), the 22 pickup categories, the
 * eligibility of a received primary pickup and its hop cycle on the
 * presentation clock.  The refresh owns measurement, the hard bounds, the
 * visibility guard and the one pose every pass draws (refresh item_pose.c).
 * While the master is off or every category amount is 0 no candidate is
 * attached and the refresh resolver stays idle.
 */
#pragma once

#include "client.h"
#include "vis_items.h"

void IJ_Init(void);
void IJ_Shutdown(void);

/* Once per client frame, from V_ClearScene, before the entities are added. */
void IJ_FrameBegin(void);

/* Called by CL_AddPacketEntities for every packet entity that reaches its
 * base V_AddEntity (one line there; the OpenTDM prediction gate allows exactly
 * that seam).  Clears `ent`'s candidate, then attaches the pose candidate of a
 * received PRIMARY pickup to its final presented entity; the colour shell and
 * highlight copies made from it carry the same candidate. */
void IJ_Attach(entity_t *ent, const centity_t *cent, const centity_state_t *s1,
               vis_item_class_t cls);

/* V_AddEntity: keep a candidate only on records of the pickup it was attached
 * to this frame, with that pickup's own model — never on a linked or held
 * model, a power screen, a flare or a beam that reuses the same entity_t. */
void IJ_FilterAdded(entity_t *added);

/* Pickups that received a candidate this frame (refdef.num_item_poses). */
int  IJ_FrameCandidates(void);
