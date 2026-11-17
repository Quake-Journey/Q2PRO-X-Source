/*
 * avfx_contact_material.h -- Q2PRO-X 1.6 AVFX Player Contact Effects actor
 * material / biology registry (PO dispatch 2026-08-28, section E).
 *
 * ONE client-local, exact-model response registry consulted by every Contact
 * producer: actor admission, predicted and confirmed hit handling, wounds,
 * droplets, stains, reservoirs, death inference and corpse release.  No other
 * file may run its own model-name check.
 *
 * Engine-free by construction (no client.h, no cvars, no filesystem): the
 * standalone core test compiles this exact translation unit and the static
 * registry checker (tools/check_avfx_contact_material_registry.py) parses the
 * table below against the refresh death-frame table and the game sources.
 *
 * Classification key: the NORMALIZED exact model path from the configstring
 * (lower case, forward slashes, no leading "./" or "/").  There is no
 * "models/monsters prefix means organic" heuristic anywhere in this module.
 */

#ifndef Q2PROX_AVFX_CONTACT_MATERIAL_H
#define Q2PROX_AVFX_CONTACT_MATERIAL_H

#include "avfx_contact_core.h"

/* Longest normalized model path the registry will ever compare. */
#define Q2PX_CONTACT_MATERIAL_PATH_MAX   96

/* Per-entity classification cache size (entity slots).  Mirrors the engine's
 * MAX_EDICTS ceiling without including an engine header; an entity number at
 * or beyond this is classified uncached. */
#define Q2PX_CONTACT_MATERIAL_CACHE_SLOTS 8192

typedef struct {
    const char *path;       /* normalized exact model path (the key)     */
    const char *evidence;   /* one-line game-source evidence for the class */
    q2px_contact_material_policy_t policy;
} q2px_contact_material_entry_t;

/* Normalize a configstring model path into `out` (lower case, forward
 * slashes, no leading "./" or "/").  Returns the normalized length, or 0 when
 * the input is empty or does not fit: an unrepresentable path is never a
 * partial key. */
size_t q2px_contact_material_normalize(const char *model_path, char *out,
                                       size_t out_size);

/* Exact-path registry lookup on an already normalized OR raw path (the path
 * is normalized internally).  NULL when the model is not classified. */
const q2px_contact_material_entry_t *
q2px_contact_material_lookup(const char *model_path);

/* The policy for a player entity (the existing player identity path, entity
 * numbers 1..maxclients): biological, full response. */
q2px_contact_material_policy_t q2px_contact_material_player(void);

/* The UNKNOWN fallback policy (transient response, never a persistent corpse
 * reservoir or release).  Identical to the core's effective fallback. */
q2px_contact_material_policy_t q2px_contact_material_unknown(void);

/* Resolve the EFFECTIVE policy for one visible actor, cached by stable model
 * identity + entity generation + epoch (map/connection).  `model_path` is the
 * configstring text for `model_id`; `is_player` routes through the player
 * identity path without a registry lookup.  Returns true when the answer came
 * from the cache (the fixture proves invalidation with this), false when it
 * was resolved now.  `out` is always written. */
bool q2px_contact_material_classify(int entity_number, uint32_t model_id,
                                    uint32_t generation, uint32_t epoch,
                                    const char *model_path, bool is_player,
                                    q2px_contact_material_policy_t *out);

/* Drop every cached classification. */
void q2px_contact_material_cache_reset(void);

/* Table access for the table-driven fixture and the core test. */
int q2px_contact_material_entry_count(void);
const q2px_contact_material_entry_t *q2px_contact_material_entry(int index);

/* Diagnostic name of a class. */
const char *q2px_contact_material_class_name(q2px_contact_material_class_t cls);

#endif /* Q2PROX_AVFX_CONTACT_MATERIAL_H */
