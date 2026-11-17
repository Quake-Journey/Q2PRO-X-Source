/*
 * avfx_stain_receiver.h -- Q2PRO-X 1.6 shared AVFX world stain receiver.
 *
 * ONE receiver decision for every organic world stain: which surface actually
 * takes the mark, what its basis and clipped extents are, and whether it must
 * conform to an animated BSP water surface, an existing AVFX puddle fan or a
 * plain solid face.  It also owns the rejection set — sky, lava, slime,
 * warp-without-water, no-contact lethal void and unsupported receivers.
 *
 * This Module deepens the accepted snake-blood receiver (TZ 2026-08-25
 * section 4.2): the snake path and the Player Contact path now call the SAME
 * Interface, so the precedence (puddle -> real BSP water -> solid), the 32-ray
 * fan clipping and the water conformance flag can never drift apart.  The
 * accepted snake appearance is a non-regression baseline.
 *
 * The AVFX puddle pool and the BSP surface-edge probe stay owned by avfx.c and
 * are reached through the narrow provider Interface declared at the bottom of
 * this header; nothing here copies their private code.
 */

#ifndef Q2PROX_AVFX_STAIN_RECEIVER_H
#define Q2PROX_AVFX_STAIN_RECEIVER_H

#include "shared/shared.h"
#include "refresh/refresh.h"

typedef enum {
    Q2PX_STAIN_RECEIVER_NONE = 0,   /* rejected — see reason               */
    Q2PX_STAIN_RECEIVER_PUDDLE,     /* inside an existing AVFX puddle fan  */
    Q2PX_STAIN_RECEIVER_WATER,      /* real BSP water, animated conformance */
    Q2PX_STAIN_RECEIVER_SOLID       /* ordinary floor / wall / ceiling face */
} q2px_stain_receiver_kind_t;

typedef enum {
    Q2PX_STAIN_REJECT_NONE = 0,
    Q2PX_STAIN_REJECT_NO_WORLD,     /* no BSP loaded                       */
    Q2PX_STAIN_REJECT_SKY,
    Q2PX_STAIN_REJECT_LAVA,
    Q2PX_STAIN_REJECT_SLIME,
    Q2PX_STAIN_REJECT_VOID,         /* no-contact lethal void / open space  */
    Q2PX_STAIN_REJECT_TRANSPARENT,  /* warp without water, unsupported trans */
    Q2PX_STAIN_REJECT_COUNT
} q2px_stain_reject_t;

typedef enum {
    Q2PX_STAIN_FLAG_NONE = 0,
    /* Refuse a persistent organic sheet inside lava or slime (TZ 6.3).
     * The accepted snake-blood path deliberately does NOT pass this: its
     * pixels are a non-regression baseline and only the PO may change them
     * (Hard Rules #24 and #42).  Player Contact blood always passes it. */
    Q2PX_STAIN_FLAG_REJECT_LETHAL_LIQUID = 1u << 0,
    /* A weapon's persistent damage mark belongs to the rigid BSP surface its
     * shot actually hit.  Water and AVFX puddles may present their own
     * transient splash/ripple, but must never replace that solid receiver or
     * lift the mark to the animated liquid plane. */
    Q2PX_STAIN_FLAG_RIGID_SOLID = 1u << 1
} q2px_stain_flags_t;

typedef struct {
    q2px_stain_receiver_kind_t kind;
    q2px_stain_reject_t        reject;

    vec3_t   pos;                       /* final anchor, already lifted     */
    vec3_t   normal;
    vec3_t   axis_u;
    vec3_t   axis_v;
    float    extents[R_AVFX_FAN_N];     /* clipped 32-ray fan radii         */
    bool     water_conform;             /* animated BSP water surface       */
    int      solid_face;                 /* Surface Materials topology ref   */
    int      solid_group;
    uint32_t solid_gen;
    float    radius;                    /* the requested pre-clip radius    */
} q2px_stain_receiver_t;

/* Resolve the receiver for one organic stain of `radius` world units at
 * `pos` with surface normal `normal`.  `seed` drives the deterministic
 * irregularity of the fan.  Returns false (and fills `out->reject`) when no
 * persistent stain may be created there. */
bool CL_AVFX_StainReceiver_Resolve(const vec3_t pos, const vec3_t normal,
                                   float radius, uint32_t seed,
                                   unsigned flags,
                                   q2px_stain_receiver_t *out);

/* Trace from `from` along `dir` up to `max_dist` and resolve the receiver at
 * the impact.  Used by the contact droplet simulation so a collision always
 * produces a receiver-aware stain and never a mark hanging in the air. */
bool CL_AVFX_StainReceiver_Trace(const vec3_t from, const vec3_t dir,
                                 float max_dist, float radius, uint32_t seed,
                                 unsigned flags,
                                 q2px_stain_receiver_t *out);

/* Vertical window the receiver searches for the visible water surface. */
#define Q2PX_STAIN_WATER_UP      64.0f
#define Q2PX_STAIN_WATER_DOWN    96.0f

#define Q2PX_STAIN_DRIP_MAX_POINTS 8

/* Bounded gravity-following drip path down a wall receiver.  The path stays on
 * connected surface topology and stops at a real edge or a receiver change.
 * Returns the number of points written (0 when the receiver is not a wall). */
int CL_AVFX_StainReceiver_DripPath(const q2px_stain_receiver_t *rec,
                                   float max_length, uint32_t seed,
                                   vec3_t out_points[Q2PX_STAIN_DRIP_MAX_POINTS]);

/* True when the given world point sits inside real, non-lethal BSP water. */
bool CL_AVFX_StainReceiver_WaterHere(const vec3_t p);

/* The visible surface height of the water volume around `pos`, inside a
 * bounded vertical window.  False when there is no real water there. */
bool CL_AVFX_StainReceiver_WaterSurface(const vec3_t pos, float *out_z);

/* True when the SELECTED volume still exists at this XY at the chosen surface
 * height.  Exported so the accepted snake water fixture drives the SAME
 * production predicate the receiver uses, never a second copy of it. */
bool CL_AVFX_StainReceiver_WaterSample(float x, float y, float surface_z);

/* Clip the 32 fan rays to the last valid water sample.  Exported for the same
 * fixture reason as above. */
void CL_AVFX_StainReceiver_WaterExtents(const vec3_t pos, float surface_z,
                                        const vec3_t axis_u,
                                        const vec3_t axis_v,
                                        float max_radius,
                                        float out[R_AVFX_FAN_N]);

/* ------------------------------------------------------------------ */
/* Provider Interface — implemented by avfx.c, which owns the AVFX     */
/* puddle pool and the BSP surface-edge probe.                          */
/* ------------------------------------------------------------------ */

/* The AVFX puddle covering `pos`, or NULL.  Opaque handle. */
const void *CL_AVFX_StainPuddleAt(const vec3_t pos, const vec3_t normal);
/* That puddle's own basis. */
void CL_AVFX_StainPuddleBasis(const void *puddle, vec3_t out_normal,
                              vec3_t out_u, vec3_t out_v);
/* That puddle's visible boundary along the 32 fan directions. */
void CL_AVFX_StainPuddleBoundary(const void *puddle, const vec3_t pos,
                                 const vec3_t axis_u, const vec3_t axis_v,
                                 float max_radius, float out[R_AVFX_FAN_N]);
/* The solid-surface edge fan for an ordinary face. */
void CL_AVFX_StainSolidFanExtents(const vec3_t pos, const vec3_t normal,
                                  const vec3_t axis_u, const vec3_t axis_v,
                                  float max_radius, float out[R_AVFX_FAN_N]);
/* Exact solid-surface edge fan for rigid weapon damage.  Unlike the liquid
 * provider above, this never rounds, collapses or neighbour-smooths a traced
 * ray, because doing so can move a decal back across the BSP edge it hit. */
void CL_AVFX_StainSolidFanExtentsExact(
    const vec3_t pos, const vec3_t normal,
    const vec3_t axis_u, const vec3_t axis_v,
    float max_radius, float out[R_AVFX_FAN_N]);
/* The canonical tangent basis builder. */
void CL_AVFX_StainTangentBasis(const vec3_t normal, vec3_t out_u, vec3_t out_v);
/* The canonical deterministic 0..1 hash used by the accepted fan irregularity. */
float CL_AVFX_StainRand01(uint32_t identity, uint32_t salt);

/* Where liquid that runs off THIS surface in `dir` continues.
 *
 * A sheet fitted to one face stops dead at the face's edge, which is right for
 * the face but wrong for the liquid: real blood pours over the lip and carries
 * on down the next surface.  Returns false when the surface simply continues,
 * when the run-off falls into nothing, or when no landing surface was found.
 * Provided by the engine side; the receiver Module never traces the world
 * itself. */
bool CL_AVFX_StainEdgeWrap(const vec3_t pos, const vec3_t normal,
                           const vec3_t dir, float max_radius,
                           vec3_t out_pos, vec3_t out_normal);
/* True for CONTENTS_WATER-class contents, excluding lava and slime. */
bool CL_AVFX_StainContentsIsWater(int contents);

#endif /* Q2PROX_AVFX_STAIN_RECEIVER_H */
