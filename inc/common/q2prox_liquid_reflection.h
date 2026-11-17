#ifndef Q2PROX_LIQUID_REFLECTION_H
#define Q2PROX_LIQUID_REFLECTION_H

#include <stdbool.h>

/*
 * One immutable receiver rule for rain puddles and Contact blood films.
 *
 * A steep/vertical planar reflection is not merely unattractive in multiplayer:
 * it can expose actors or items outside the player's legitimate line of sight.
 * Keep this a strict, non-cvar gate and reject the receiver before SSR/stencil
 * work.  Blood may still render as a matte stain on an ineligible surface.
 */
#define Q2PX_PUDDLE_REFLECTION_MIN_NORMAL_Z 0.70f

/* Generated GLSL must consume the exact C predicate token, not a copied
 * decimal that can drift independently.  The f suffix is valid in the
 * supported GLSL 330 core and ES 300 profiles. */
#define Q2PX_LIQUID_REFLECTION_STRINGIFY_INNER_(value) #value
#define Q2PX_LIQUID_REFLECTION_STRINGIFY_(value) \
    Q2PX_LIQUID_REFLECTION_STRINGIFY_INNER_(value)
#define Q2PX_PUDDLE_REFLECTION_MIN_NORMAL_Z_GLSL \
    Q2PX_LIQUID_REFLECTION_STRINGIFY_(Q2PX_PUDDLE_REFLECTION_MIN_NORMAL_Z)

static inline bool Q2PX_PuddleReflectionReceiverEligible(const float normal[3])
{
    return normal && normal[2] > Q2PX_PUDDLE_REFLECTION_MIN_NORMAL_Z;
}

#endif /* Q2PROX_LIQUID_REFLECTION_H */
