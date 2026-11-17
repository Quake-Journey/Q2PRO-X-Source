/*
 * avfx_contact.h -- Q2PRO-X 1.6 AVFX Player Contact Effects client Adapter.
 *
 * The Adapter owns the engine side of the layer: the per-server-message
 * transaction boundary, the accepted-resolver evidence sample, the visible
 * actor snapshot, the persistent record pools and the once-per-frame
 * submission to the refresh Module.  Every DECISION belongs to the pure core
 * (avfx_contact_core.h); every preset/cvar value belongs to the preset Module
 * (avfx_contact_preset.h).
 *
 * `parse.c`, `tent.c`, `entities.c` and the existing impact resolvers are
 * Adapters onto this Interface: they submit facts, never policy.  No entry
 * point below consumes one byte of the network stream.
 */

#ifndef Q2PROX_AVFX_CONTACT_H
#define Q2PROX_AVFX_CONTACT_H

#include "avfx_contact_core.h"

/* True only when cl_avfx AND cl_avfx_contact are on.  Every other entry point
 * is a no-op when this is false — the strict zero-work contract. */
bool CL_AVFX_Contact_Enabled(void);
void CL_AVFX_Contact_ObserveMuzzleFlash(int entity, int weapon);
void CL_AVFX_Contact_ObserveMonsterFire(int flash_kind,
                                      const vec3_t start, const vec3_t forward);
void CL_AVFX_Contact_NoteServerWorldImpact(int wsg, const vec3_t pos,
                                          const vec3_t dir);

/* Performance & Budget HUD source for the Player Contact group.  It
 * reports OBSERVED work - how many contact records are live right now -
 * so the row can never claim activity from a cvar position alone.
 * `capacity` is the real record pool, never a made-up denominator. */
void CL_AVFX_Contact_HudFamily(bool *requested, bool *effective,
                               int *records, int *capacity);

/* ---- transaction (parse.c) ---- */

void CL_AVFX_Contact_BeginServerMessage(void);
void CL_AVFX_Contact_QueueTempEntity(const q2px_contact_te_t *te);
void CL_AVFX_Contact_NoteDamageDealt(int amount);
void CL_AVFX_Contact_EndServerMessage(void);

/* ---- prediction (ghost.c) ---- */

void CL_AVFX_Contact_NotePredicted(const q2px_predicted_contact_t *event);
void CL_AVFX_Contact_NotePredictionResolution(
    const q2px_predicted_contact_key_t *key,
    q2px_prediction_resolution_t resolution,
    const q2px_contact_confirmation_t *confirmation);

/* ---- lifecycle ---- */

void CL_AVFX_Contact_Init(void);
void CL_AVFX_Contact_Shutdown(void);
void CL_AVFX_Contact_Frame(void);
void CL_AVFX_Contact_Reset(q2px_contact_reset_reason_t reason);

/* An entity slot was reset/reused, changed to an incompatible model identity
 * or crossed a teleport discontinuity.  Called from entities.c. */
void CL_AVFX_Contact_InvalidateEntity(int entity_number,
                                      uint32_t old_generation);

/* One entity update from the received frame.  Maintains the client-side
 * identity generation using EXACTLY the discontinuity tests the engine itself
 * already applies (model change, teleport event, >512 wu jump, absence from
 * the previous received frame); it invents no new heuristic.  `state_ptr` is a
 * `const centity_state_t *`, kept opaque so this header stays independent of
 * client.h. */
void CL_AVFX_Contact_NoteEntityUpdate(int entnum, const void *state_ptr,
                                      bool is_new);
uint32_t CL_AVFX_Contact_EntityGeneration(int entnum);

/* Present one committed corpse release produced by the core's death evidence. */
void CL_AVFX_Contact_PresentRelease(const q2px_contact_corpse_release_t *rel);

/* Read-only observation of the accepted network layers.  Network God's
 * immutable snapshot when it is active, else `cls.measure.ping`, else 0.  The
 * effective value ALREADY contains any Ping Adaptation delay, so nothing adds
 * it a second time (TZ 5.5.3). */
void CL_AVFX_Contact_ReadNetworkTiming(int *effective_rtt_ms,
                                       int *jitter_presentation_ms);

/* The current connection generation.  A new netchan starts from nothing. */
uint32_t CL_AVFX_Contact_ConnectionGeneration(void);

/* Register the technical fixture command (TZ 8.5).  Session-only. */
void CL_AVFX_Contact_RegisterFixture(void);

/* Fixture accessors.  Never used by production presentation code. */
q2px_contact_core_t *CL_AVFX_Contact_CoreForFixture(void);
const q2px_contact_config_t *CL_AVFX_Contact_ConfigForFixture(void);
void CL_AVFX_Contact_FlushSprayForFixture(void);
int  CL_Contact_WoundOwnerForBaseDraw(int entnum);   /* 0 = not an owner */
void CL_AVFX_Contact_PoolCountsForFixture(int *droplets, int *stains,
                                          int *decals, int *wounds,
                                          int *vapor);
int CL_AVFX_Contact_DebrisCountForFixture(void);
/* The effective distance budget, so a fixture can tell "the binding is
 * broken" apart from "this record is legitimately outside the budget". */
float CL_AVFX_Contact_MaxDistanceForFixture(void);
/* The newest live mark: its style, the size it was asked for and the radius it
 * will actually be DRAWN at.  A mark fitted to a probe smaller than itself is
 * drawn at the probe's size, which is how every explosion once came out the
 * size of a bullet hole. */
bool CL_AVFX_Contact_NewestDecalForFixture(int *style, float *size,
                                           float *drawn_radius);

typedef struct {
    int kind;
    bool water_conform;
    vec3_t pos;
} q2px_contact_decal_receiver_fixture_t;

/* The actual receiver stored by the production impact path.  This exposes no
 * policy: the water-bed fixture uses it to distinguish a rigid decal attached
 * to the solid bottom from one incorrectly attached to the liquid surface. */
bool CL_AVFX_Contact_NewestDecalReceiverForFixture(
    q2px_contact_decal_receiver_fixture_t *out);

typedef struct {
    int total;
    int main_count;
    int puncture_count;
    float main_size;
    float min_extent;
    float max_extent;
    float mean_extent;
} q2px_contact_decal_summary_fixture_t;

/* Exact persistent-decal contents after a production impact.  The largest
 * requested style is the principal crater; punctures expose the former
 * decorative "spall" holes which could survive without that crater. */
bool CL_AVFX_Contact_DecalSummaryForFixture(
    int main_style, q2px_contact_decal_summary_fixture_t *out);

typedef struct {
    int checked_rays;
    int escaped_rays;
    float largest_input_extent;
    float largest_stored_extent;
} q2px_contact_edge_clip_fixture_t;

/* Feed grenade, rocket and BFG through the production decal spawner with a
 * deliberately edge-clipped solid receiver.  No stored ray may grow past the
 * receiver's topology boundary: doing so draws the fan in empty space. */
bool CL_AVFX_Contact_ExplosiveEdgeClipForFixture(
    q2px_contact_edge_clip_fixture_t *out);

typedef struct {
    int stain_limit;
    int decal_limit;
    bool stain_slot_allocated;
    bool stain_landmark_survived;
    bool stain_trivial_evicted;
    bool decal_slot_allocated;
    bool decal_landmark_survived;
    bool decal_trivial_evicted;
} q2px_contact_pool_retention_fixture_t;

/* Exact pool-pressure regression seam.  It fills each production pool with
 * one old meaningful landmark and many newer disposable records, then asks
 * the real allocator for one more slot.  No renderer or proxy counter is
 * involved: the result says which production record was actually evicted. */
bool CL_AVFX_Contact_PoolRetentionForFixture(
    q2px_contact_pool_retention_fixture_t *out);

/* ---- tent.c convenience ---- */

/* Queue one candidate flesh temp entity from the current `te` globals.
 * Returns true when the Adapter took ownership and the caller must NOT draw
 * the stock effect now: the transaction replays it at end of message if the
 * event turns out to be unattributed.  Returns false when the layer is off,
 * in which case the caller keeps its ordinary path. */
bool CL_AVFX_Contact_QueueFleshTE(q2px_contact_te_kind_t kind,
                                  const vec3_t pos, const vec3_t dir);

/* One accepted LOCAL world impact (not flesh): the caller has already proven
 * ownership through the accepted impact resolvers, and passes the weapon sound
 * group it resolved.  This is the server-confirmed twin of the provisional
 * mark `CL_AVFX_Contact_NotePredicted` leaves: with weapon prediction off, or
 * for a shot the predictor never owned, this is the ONLY path that can produce
 * a weapon- and material-specific mark, so the family cannot depend on
 * prediction being enabled.  When both paths fire for the same shot the second
 * mark merges into the first instead of doubling it.
 *
 * `wsg` is a weapon_sound_group_t; it is taken as int so this Interface does
 * not drag the sound enum into every translation unit that includes it. */
void CL_AVFX_Contact_NoteWorldImpact(int wsg, const vec3_t pos,
                                     const vec3_t dir);

/* Session-only: an impact the call site could NOT prove is ours.  It
 * changes nothing; it is the difference between "the mark path is
 * broken" and "the shot was never attributed to this player". */
void CL_AVFX_Contact_NoteUnownedImpact(void);

/* One local world impact whose OWNER is not yet known.  Attribution is decided
 * at end of message, because the stock game writes a weapon's temp entities
 * before the muzzle flash that identifies it. */
void CL_AVFX_Contact_NoteUnresolvedImpact(const vec3_t pos, const vec3_t dir);

#endif /* Q2PROX_AVFX_CONTACT_H */
