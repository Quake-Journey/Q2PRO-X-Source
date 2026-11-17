/*
 * avfx_contact.h -- Q2PRO-X 1.6 AVFX Player Contact Effects, refresh side.
 *
 * Draw entry points and the prewarm/shutdown hooks.  The public submission
 * Interface (records, `R_AvfxContact_Publish`, the mesh-anchor query and the
 * style tables) lives in inc/refresh/refresh.h because the client consumes it.
 */

#ifndef Q2PROX_REFRESH_AVFX_CONTACT_H
#define Q2PROX_REFRESH_AVFX_CONTACT_H

#include <stdbool.h>

/* World-surface pass: blood stains, pools, wall drips and weapon impact
 * marks.  Drawn after the flat AVFX overlays and before the billboard
 * families, so a mark layers over a puddle and under airborne spray. */
/* before_water selects ONLY submerged rigid decals; false keeps blood films
 * and all other marks in their accepted late-overlay position. */
void R_DrawAvfxContactSurfacePass(bool before_water);

/* Billboard pass: airborne droplet clusters, vapor residue and smoke. */
void R_DrawAvfxContactParticlePass(void);

/* Model pass: one entity's animated wound fragments, drawn from inside the
 * owning alias-mesh context so the marks follow the interpolated pose. */
void R_DrawAvfxContactWoundsPass(void);   /* one batched pass per view */

/* True when this entity has at least one submitted wound this frame.  Lets the
 * alias path skip every wound-related state change for ordinary models. */
bool R_AvfxContact_EntityHasWounds(int entity_number);

/* Named-family prewarm: link every program and permutation the current
 * configuration can emit, and allocate the buffers, before the first real
 * draw.  Returns false only when the backend cannot support the family at all
 * (a clean, permanent no-op). */
bool R_AvfxContact_Prewarm(void);

/* Persist the ANGLE draw-time pixel variants after the first real production
 * draw (Hard Rule #20).  One shot per program per cache generation. */
void R_AvfxContact_PersistDrawVariants(void);

void R_AvfxContact_Shutdown(void);

/* True while at least one record was submitted this frame.  Everything in the
 * family is a hard no-op when this is false. */
bool R_AvfxContact_Active(void);

/* Reflection adapter: exposes only live horizontal blood sheets as the
 * renderer's established wet-receiver shape.  Geometry/receiver ownership
 * remains in this module; mesh.c never peers into the contact frame. */
int  R_AvfxContact_ReflectiveStainCount(void);
bool R_AvfxContact_ReflectiveStainOverlay(int ordinal,
                                          r_avfx_overlay_t *out);

/* Reflected-model receiver mask stamped through the blood fans and the blood
 * atlas alpha (coverage >= CC_MASK_ALPHA_CUT), colour writes off.  `clear`
 * un-stamps the same pixels (GL_ZERO).  `centre`/`radius` bound the stains
 * considered (NULL/0 = all).  Returns the number of fans drawn. */
int  R_AvfxContact_StampReceiverMask(bool clear, unsigned stencil_mask,
                                     unsigned stencil_ref, const vec3_t centre,
                                     float radius);
/* Profile attribution of one Contact model-reflection replay (mesh.c). */
void R_AvfxContact_NoteReflectionReplay(unsigned us, int entities);

#endif /* Q2PROX_REFRESH_AVFX_CONTACT_H */
