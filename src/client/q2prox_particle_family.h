/*
 * Q2PRO-X 1.6 — Particle Family Policy Module (SPRGB-1).
 *
 * One deep module owns the semantic identity of every standard client particle
 * emission: which user-facing family it belongs to, whether that family is
 * still emitting, and what colour it resolves to.  Producers state their family
 * ONCE per semantic emission; nothing downstream of the producer ever has to
 * guess an effect from a palette byte, a sprite id or a render pass.
 *
 * The seam is producer/spawn time.  The renderer is untouched: it still
 * receives either the original palette index or a direct RGBA exactly as it
 * always did.
 *
 * Contract
 * --------
 *   *  Defaults reproduce stock emission and stock colour byte for byte.
 *   *  A family switched Off suppresses only FUTURE particles of that exact
 *      family.  Particles already alive are never scanned, mutated or purged,
 *      the live pool loses no capacity to the disabled family, and nothing is
 *      submitted to the renderer for it.
 *   *  Suppression runs a Dry Emission Pass rather than an early return: the
 *      producer body executes with allocation redirected to one static scratch
 *      particle that never enters the active list.  That keeps the shared
 *      Q_rand stream bit-identical for every OTHER family and for the client's
 *      ricochet/spark sound choices, and it keeps the post-loop trail
 *      bookkeeping (ent->lerp_origin, ent->trailcount) correct so re-enabling a
 *      trail can never replay the path accumulated while it was off.
 *   *  Standard families are global Q2PRO-X settings; AVFX families are
 *      ordinary-AVFX-preset settings.  Player Contact keeps its own accepted
 *      domain and is never routed through here.
 *
 * The family catalog is generated from tools/q2prox_particle_family_catalog.py
 * into q2prox_particle_families.inc; see
 * doc/manifests/Q2PROX_PARTICLE_COVERAGE_MANIFEST.md.
 */

#pragma once

typedef enum {
    PFAM_OWNER_STANDARD,          /* global Q2PRO-X standard-particle settings */
    PFAM_OWNER_AVFX,              /* ordinary AVFX, preset-owned              */
    PFAM_OWNER_AVFX_CONTACT,      /* accepted Player Contact domain           */
    PFAM_OWNER_EXCLUDED,          /* classified, deliberately no user control */
} particle_color_owner_t;

typedef enum {
#define PFAM(e, key, owner, page, cv_en, cv_cu, cv_r, cv_g, cv_b, dr, dg, db, \
             name_en, name_ru) e,
#include "q2prox_particle_families.inc"
#undef PFAM
    PFAM_CATALOG_COUNT,

    /* Classified but deliberately without a user control.  Listed in the
     * Coverage Manifest exclusion table. */
    PFAM_EXCLUDED_DEBUG_TRAIL = PFAM_CATALOG_COUNT,

    PFAM_COUNT
} particle_color_family_t;

typedef struct {
    bool    emit;           /* this family may allocate/submit new particles */
    bool    custom;         /* use reference[] instead of the stock colour   */
    float   reference[3];   /* normalised 0..1 reference colour              */
} particle_family_policy_t;

/* Registration + reset command.  Called once from CL_InitEffects(), i.e. before
 * any preset schema enumeration, so every family cvar is eagerly registered. */
void CL_ParticleFamily_Init(void);

/* Resolve the immutable policy of one family (one bounded read of the cached
 * cvar pointers; no lookup, no parsing, no allocation). */
particle_family_policy_t CL_ParticleFamily_Resolve(particle_color_family_t fam);

/* --- emission scope -------------------------------------------------------
 * A producer opens exactly one scope per semantic emission.  BeginPair
 * pre-resolves two sibling families of one composite producer so a per-particle
 * Use() is a pointer swap, never a policy re-resolve. */
void CL_ParticleFamily_Begin(particle_color_family_t fam);
void CL_ParticleFamily_BeginPair(particle_color_family_t a,
                                 particle_color_family_t b);
void CL_ParticleFamily_Use(int slot);       /* 0 or 1 */
void CL_ParticleFamily_End(void);

/* True when the open scope's active family may really allocate.  Consulted by
 * CL_AllocParticle(); false selects the Dry Emission Pass. */
bool CL_ParticleFamily_ScopeEmits(void);

/* The Dry Emission Pass allocator: returns the scratch particle while the
 * emission would still have had a free slot, then NULL, so the producer's own
 * exhaustion branch behaves exactly as it does for a live emission. */
struct cparticle_s *CL_ParticleFamily_DryAlloc(void);

/* Colour seam.  Every gated producer assigns particle colour through these
 * instead of writing p->color / p->rgba directly. */
void CL_ParticleFamily_SetColor(struct cparticle_s *p, int palette);
void CL_ParticleFamily_SetColorRGBA(struct cparticle_s *p, color_t rgba);

/* Diagnostics/tests: catalog introspection (no runtime cost when unused). */
int         CL_ParticleFamily_Count(void);
const char *CL_ParticleFamily_Key(particle_color_family_t fam);
particle_color_owner_t CL_ParticleFamily_Owner(particle_color_family_t fam);
const uint8_t *CL_ParticleFamily_ShadeTable(void);
void CL_ParticleFixture_Init(void);

/* Rail compatibility bridge: the modern rail spiral colour is one value with
 * two views (the legacy cl_railspiral_color list and this family's sliders).
 * tent.c installs the legacy side; the module owns the slider side. */
void CL_ParticleFamily_RailSpiralLegacyChanged(const color_t *parsed);
