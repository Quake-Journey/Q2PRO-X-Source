/*
 * Shared VWEP (visible-weapon) model resolvers.
 *
 * Historically ghost.c and opentdm_team_hud.c each carried a
 * byte-identical copy of:
 *
 *   1. walking the '#'-prefixed configstring range to translate a
 *      VWEP slot index into a canonical model filename
 *      ("w_rocketlauncher.md2", "weapon.md2", ...)
 *   2. reading `centity_t.current.modelindex2 / skinnum` for a
 *      given player slot and computing that slot's held-weapon
 *      model name
 *
 * The MVD POV gun entity-fallback branch (2026-04-22) needs the
 * same lookup for a third consumer, and the TZ explicitly forbids
 * introducing a third diverging implementation — so the two
 * internal helpers below are the single source of truth for both
 * operations. `ghost.c` and `opentdm_team_hud.c` now route their
 * static adapters through these; the MVD fallback path calls them
 * directly.
 *
 * Classification (mapping a model filename to a weapon-class enum)
 * is deliberately kept out of this file. The two existing callers
 * use different enums (`ghost_weapon_class_t` vs `oth_weapon_t`)
 * and replicating a shared enum + conversion shims would be more
 * churn than it's worth for a name → substring match.
 */

#include "client.h"

/*
 * Walk the '#'-prefixed entries of `cl.configstrings[cl.csr.models + i]`
 * (i >= 2) in protocol order, returning the entry that corresponds to
 * the given VWEP slot.
 *
 * Slot 0 is the baseline "weapon.md2" — no entity carries an
 * explicit '#' prefix for it; callers rely on the same convention.
 *
 * Returns NULL if the requested slot has no matching '#' entry.
 * Returned string is a pointer into cl.configstrings; its lifetime
 * matches the current connection.
 */
const char *CL_LookupVwepName(int weapon_index)
{
    if (weapon_index <= 0)
        return "weapon.md2";

    int found = 0;
    for (int i = 2; i < cl.csr.max_models; i++) {
        const char *name = cl.configstrings[cl.csr.models + i];
        if (!name[0] && i != MODELINDEX_PLAYER)
            break;
        if (name[0] != '#')
            continue;
        found++;
        if (found == weapon_index)
            return name + 1;
    }
    return NULL;
}

/*
 * Resolve the canonical held-weapon model filename for the player at
 * entity slot `slot` (0-based — the caller adds 1 internally to
 * index `cl_entities[]`). Writes the name into `out_name/out_size`
 * and returns true on success.
 *
 * Mirrors the renderer logic:
 *   modelindex2 == MODELINDEX_PLAYER → custom player weapon
 *     attachment (vwep), weapon_index = skinnum >> 8 (masked to
 *     low 8 bits on extended protocol)
 *   otherwise → direct-model attachment, name is
 *     cl.configstrings[cl.csr.models + modelindex2]
 *
 * Deliberately independent of `cl_vwep` so the decoded identity
 * stays stable whether the renderer is currently drawing
 * attachments or not.
 */
bool CL_ResolveVwepNameForSlot(int slot, char *out_name, size_t out_size)
{
    if (out_name && out_size)
        out_name[0] = '\0';

    int entnum = slot + 1;
    if (entnum < 1 || entnum >= MAX_EDICTS)
        return false;

    const centity_t *ent = &cl_entities[entnum];
    int mi2 = ent->current.modelindex2;
    if (mi2 <= 0)
        return false;

    const char *name = NULL;
    if (mi2 == MODELINDEX_PLAYER) {
        int weapon_index = ent->current.skinnum >> 8;
        if (cl.csr.extended)
            weapon_index &= 0xff;
        if (weapon_index < 0)
            weapon_index = 0;
        name = CL_LookupVwepName(weapon_index);
        if (!name || !name[0])
            name = CL_LookupVwepName(0);
    } else {
        name = cl.configstrings[cl.csr.models + mi2];
    }

    if (!name || !name[0])
        return false;

    if (out_name && out_size)
        Q_strlcpy(out_name, name, out_size);
    return true;
}

/*
 * Q2 weapon-class identity used by the MVD POV gun entity-fallback
 * path. Ghost prediction and OpenTDM team HUD maintain their own
 * enums (ghost_weapon_class_t / oth_weapon_t); the substring
 * patterns below mirror ghost.c byte-for-byte so all three
 * consumers classify the same input strings the same way — which
 * is exactly what the "avoid a third diverging implementation"
 * rule from the TZ demands. The only difference is the label the
 * class carries into each consumer's enum. */
cl_weapon_class_t CL_ClassifyWeaponName(const char *name)
{
    if (!name || !name[0])
        return CL_WC_UNKNOWN;

    /* Order matters: longer / more-specific substrings first. */
    if (strstr(name, "shotg2")  || strstr(name, "sshotg") || strstr(name, "sshotgun")
        || strstr(name, "w_sshotgun"))
        return CL_WC_SSHOTGUN;
    if (strstr(name, "shotg")   || strstr(name, "shotgun") || strstr(name, "w_shotgun"))
        return CL_WC_SHOTGUN;
    if (strstr(name, "v_machn") || strstr(name, "w_machinegun"))
        return CL_WC_MACHINEGUN;
    if (strstr(name, "v_chain") || strstr(name, "w_chaingun"))
        return CL_WC_CHAINGUN;
    if (strstr(name, "hyperb")  || strstr(name, "v_hblast") || strstr(name, "w_hyperblaster"))
        return CL_WC_HYPERBLASTER;
    if (strstr(name, "v_handgr") || strstr(name, "handgrenade") || strstr(name, "a_grenades"))
        return CL_WC_GRENADES;
    if (strstr(name, "v_launch") || strstr(name, "v_grenl") || strstr(name, "w_glauncher"))
        return CL_WC_GRENADE_LAUNCHER;
    if (strstr(name, "v_rocket") || strstr(name, "w_rl") || strstr(name, "w_rlauncher"))
        return CL_WC_ROCKET_LAUNCHER;
    if (strstr(name, "v_rail")   || strstr(name, "w_railgun"))
        return CL_WC_RAILGUN;
    if (strstr(name, "v_bfg")    || strstr(name, "w_bfg"))
        return CL_WC_BFG;
    if (strstr(name, "v_blast")  || strstr(name, "w_blaster"))
        return CL_WC_BLASTER;
    return CL_WC_UNKNOWN;
}

/*
 * Scan the model configstring range for the v_*.md2 entry that
 * classifies into `target`, and return the configstring index
 * suitable for indexing `cl.model_draw[]`.
 *
 * Scoped to the v_ prefix on purpose — the VWEP attachment names
 * (w_*.md2) are player-entity third-person models; for first-
 * person fallback rendering we want the view variant.
 *
 * Returns 0 (no match) when:
 *   - the stream never precached a v_*.md2 for this class
 *   - `cl.model_draw[i]` for the matching slot hasn't loaded yet
 *
 * 0 is safe because `cl.model_draw[0] == NULL` and callers already
 * guard with `if (!gun.model) return;`.
 */
int CL_FindPOVModelIndexForClass(cl_weapon_class_t target)
{
    if (target == CL_WC_UNKNOWN)
        return 0;

    for (int i = 1; i < cl.csr.max_models; i++) {
        const char *name = cl.configstrings[cl.csr.models + i];
        if (!name[0])
            continue;
        /* Only view-gun models, and only names the renderer has
         * loaded — otherwise cl.model_draw[i] would be NULL and we
         * would hand CL_AddViewWeapon a dangling index. */
        if (!strstr(name, "v_"))
            continue;
        if (!cl.model_draw[i])
            continue;
        if (CL_ClassifyWeaponName(name) == target)
            return i;
    }
    return 0;
}

/*
 * Resolve a POV model index for the MVD-chased player in `slot`
 * (0-based). Combines the shared VWEP name resolver and the POV
 * model finder.
 *
 * Returns 0 when no fallback model is available — either the
 * held-weapon identity could not be decoded from entity state or
 * no matching v_*.md2 is loaded on the client side.
 */
int CL_ResolvePOVModelIndexForSlot(int slot)
{
    char name_buf[MAX_QPATH];
    if (!CL_ResolveVwepNameForSlot(slot, name_buf, sizeof(name_buf)))
        return 0;
    cl_weapon_class_t wc = CL_ClassifyWeaponName(name_buf);
    return CL_FindPOVModelIndexForClass(wc);
}

/*
 * Vanilla Q2 weapon animation metadata, transcribed from
 * `Weapon_Generic()` parameter lists + `fire_frames[]` arrays in
 * `src/game/p_weapon.c`.
 *
 * Layout of the v_*.md2 frame range for a Weapon_Generic-driven
 * weapon:
 *
 *   0 .. activate_last              "activate" ramp (weapon rising
 *                                    into view — frame 0 is
 *                                    entirely offscreen on every
 *                                    vanilla v_*.md2)
 *   fire_first .. fire_last         fire animation
 *   idle_first .. idle_last         idle loop (cycled at 10 Hz by
 *                                    the server when READY)
 *   deactivate_first .. _last       "deactivate" lowering ramp
 *
 * Invariants: fire_first = activate_last+1,
 *             idle_first = fire_last+1,
 *             deactivate_first = idle_last+1.
 *
 * `continuous` is true for weapons whose fire state persists while
 * +ATTACK is held (MG / CG / HB). The MVD POV fallback uses this
 * to decide whether repeated muzzle-flash edges should bump the
 * weapon back to fire_first or keep it cycling inside the fire
 * range.
 *
 * Hand grenades deliberately use a single-frame "ready" pose —
 * their v_*.md2 is short and Weapon_Grenade doesn't follow the
 * generic layout.
 */
typedef struct {
    short fire_first;
    short fire_last;
    short idle_first;
    short idle_last;
    bool  continuous;
} cl_weapon_anim_info_t;

static const cl_weapon_anim_info_t cl_weapon_anim_table[] = {
    [CL_WC_UNKNOWN]          = { 0,  0,  0,  0, false },
    [CL_WC_BLASTER]          = { 5,  8,  9, 52, false },
    [CL_WC_SHOTGUN]          = { 8, 18, 19, 36, false },
    [CL_WC_SSHOTGUN]         = { 7, 17, 18, 57, false },
    [CL_WC_MACHINEGUN]       = { 4,  5,  6, 45, true  },
    [CL_WC_CHAINGUN]         = { 5, 31, 32, 61, true  },
    [CL_WC_GRENADES]         = { 0,  0,  0,  0, false },
    [CL_WC_GRENADE_LAUNCHER] = { 6, 16, 17, 59, false },
    [CL_WC_ROCKET_LAUNCHER]  = { 5, 12, 13, 50, false },
    [CL_WC_HYPERBLASTER]     = { 6, 20, 21, 49, true  },
    [CL_WC_RAILGUN]          = { 4, 18, 19, 56, false },
    [CL_WC_BFG]              = { 9, 32, 33, 55, false },
};

static const cl_weapon_anim_info_t *cl_weapon_anim_info(cl_weapon_class_t wc)
{
    if (wc < 0 || wc >= (int)(sizeof(cl_weapon_anim_table) / sizeof(cl_weapon_anim_table[0])))
        return &cl_weapon_anim_table[CL_WC_UNKNOWN];
    return &cl_weapon_anim_table[wc];
}

/*
 * Return a sensible "weapon ready" frame for a given class — the
 * first frame of the idle loop (= fire_last + 1), which is where
 * the vanilla server parks gunframe after activation completes.
 *
 * Frame 0 is deliberately avoided: it's the *first* frame of the
 * activation animation, where every vanilla v_*.md2 has the
 * weapon entirely below/offscreen. An MVD POV fallback draw at
 * frame 0 produces an invisible result even though the render
 * pipeline is perfectly happy — that was the original bug before
 * this fix landed.
 */
int CL_GetWeaponReadyFrame(cl_weapon_class_t wc)
{
    const cl_weapon_anim_info_t *info = cl_weapon_anim_info(wc);
    /* For GRENADES / UNKNOWN the whole range is 0 and idle_first
     * is a legitimate "hold at frame 0" single-frame pose. */
    return info->idle_first;
}

/*
 * One-shot helper for MVD POV fallback: resolves both the model
 * index AND a sensible ready-frame for the chased player's held
 * weapon. Avoids forcing the caller to round-trip through the
 * classifier twice. The ready frame is the seed used by the
 * first draw / on weapon-class snap; the animation state machine
 * below owns subsequent frames.
 */
int CL_ResolveMVDFallbackPOV(int slot, int *out_ready_frame)
{
    if (out_ready_frame)
        *out_ready_frame = 0;

    char name_buf[MAX_QPATH];
    if (!CL_ResolveVwepNameForSlot(slot, name_buf, sizeof(name_buf)))
        return 0;
    cl_weapon_class_t wc = CL_ClassifyWeaponName(name_buf);
    int mi = CL_FindPOVModelIndexForClass(wc);
    if (mi > 0 && out_ready_frame)
        *out_ready_frame = CL_GetWeaponReadyFrame(wc);
    return mi;
}

/* =========================================================
 * MVD POV fallback animation state machine.
 *
 * Runs only when the entity-fallback path in CL_AddViewWeapon
 * is active (exact playerstate-gun data missing; weapon
 * identity decoded from chased player's VWEP attachment).
 *
 * Inputs available to this layer:
 *   - current fallback weapon class, every frame
 *   - `cl.weapon.muzzle.time` — updated by effects.c when the
 *     chased player fires (server-authoritative muzzle-flash
 *     timing; survives sv_mvd_nogun 1 because only playerstate
 *     gun fields get stripped, not muzzle-flash events)
 *   - `cl.servertime` — demo-speed-aware time base, so an
 *     accelerated or paused demo animates the fallback at the
 *     matching rate
 *
 * Inputs deliberately NOT used:
 *   - `ps->gunframe`   (stripped — that's why we're here)
 *   - reload / deactivate / activate server events
 *   - weapon-switch animation choreography
 *
 * The state machine only ever exists in two phases:
 *   PHASE_READY — idle loop frames cycled at 100 ms
 *   PHASE_FIRE  — playing through the fire range; continuous
 *                 weapons stay looping while muzzle edges
 *                 arrive, single-shot weapons play once then
 *                 fall back to PHASE_READY
 * ========================================================= */

#define DP_FALLBACK_FRAME_MS    100

typedef enum {
    DP_ANIM_PHASE_READY = 0,
    DP_ANIM_PHASE_FIRE,
} dp_fallback_anim_phase_t;

static struct {
    cl_weapon_class_t        class;
    dp_fallback_anim_phase_t phase;
    int                      frame;         /* current "new" frame */
    int                      prev_frame;    /* frame we advanced from — used
                                             * as `oldframe` for the renderer
                                             * so frame-to-frame motion is
                                             * lerped smoothly at render FPS
                                             * instead of stepping at 10 Hz */
    unsigned                 last_advance_ms;
    unsigned                 last_muzzle_time;
    bool                     seeded;
} dp_fallback_anim;

/*
 * Reset the fallback animation state. Called by the demo player
 * overlay on demo end / mode leaving MVD, and implicitly on
 * weapon-class change via the "snap" branch inside
 * CL_MVDFallbackAnim_Frame().
 */
void CL_MVDFallbackAnim_Reset(void)
{
    memset(&dp_fallback_anim, 0, sizeof(dp_fallback_anim));
}

/* Internal helper: transition to a new current frame without a
 * lerp history (used for snaps — class change, fire-entry from
 * idle, etc). Collapses prev_frame onto the new frame so the
 * renderer shows it sharply rather than blending in whatever we
 * were showing before the snap. */
static void dp_fallback_anim_snap(int new_frame)
{
    dp_fallback_anim.frame      = new_frame;
    dp_fallback_anim.prev_frame = new_frame;
}

/* Internal helper: step one frame forward. Records the outgoing
 * frame as prev_frame so the renderer can lerp from it to the
 * newly-advanced frame at render FPS. This is what makes 100 ms
 * gunframe cadence look smooth instead of slow-motion. */
static void dp_fallback_anim_step(int new_frame)
{
    dp_fallback_anim.prev_frame = dp_fallback_anim.frame;
    dp_fallback_anim.frame      = new_frame;
}

/*
 * Advance state and return the frame triple (current frame,
 * previous frame, backlerp) to draw for the current fallback.
 * Call once per CL_AddViewWeapon invocation while the fallback
 * path is active.
 *
 * Edge handling:
 *   - class change     → snap to idle_first, PHASE_READY
 *   - muzzle edge in READY         → PHASE_FIRE, snap fire_first
 *   - muzzle edge in FIRE/continuous → keep cycling if still in
 *     range, else wrap to fire_first
 *   - muzzle edge in FIRE/single-shot → restart at fire_first
 *
 * 100 ms gunframe cadence matches vanilla Q2's 10 Hz server-side
 * gunframe tick, BUT the actual visible motion is rendered at
 * the client's full FPS by letting the renderer lerp between
 * `frame` and `prev_frame` using `backlerp` — which is exactly
 * what the exact playerstate-gun path does with
 * `1.0 - CL_KEYLERPFRAC`. Without this, 10 Hz frame-stepping
 * looks like slow-motion; with it, 10 Hz feels fluid because
 * every render frame between two gunframe updates interpolates
 * the pose.
 *
 * `backlerp`: 1.0 means "fully prev_frame" (just advanced, start
 * of the 100 ms window), 0.0 means "fully frame" (about to
 * advance again, end of the window).
 */
void CL_MVDFallbackAnim_Frame(cl_weapon_class_t wc, int *out_frame, int *out_oldframe, float *out_backlerp)
{
    const cl_weapon_anim_info_t *info = cl_weapon_anim_info(wc);

    /* Weapons with a zero-width range (UNKNOWN, GRENADES) just
     * sit at frame 0 — nothing to animate. */
    if (info->idle_last <= info->idle_first && info->fire_last <= info->fire_first) {
        if (out_frame)    *out_frame    = info->idle_first;
        if (out_oldframe) *out_oldframe = info->idle_first;
        if (out_backlerp) *out_backlerp = 0.0f;
        return;
    }

    /* First observation OR weapon-class change → snap to the
     * new weapon's ready pose. TZ decision: no fake
     * deactivate/activate choreography. */
    if (!dp_fallback_anim.seeded || dp_fallback_anim.class != wc) {
        dp_fallback_anim.seeded           = true;
        dp_fallback_anim.class            = wc;
        dp_fallback_anim.phase            = DP_ANIM_PHASE_READY;
        dp_fallback_anim.last_advance_ms  = cl.servertime;
        /* Swallow any stale muzzle edge from the previous
         * weapon so the new ready pose doesn't instantly fire. */
        dp_fallback_anim.last_muzzle_time = cl.weapon.muzzle.time;
        dp_fallback_anim_snap(info->idle_first);
        goto emit;
    }

    /* Muzzle-flash edge: cl.weapon.muzzle.time updates every
     * time the chased player's muzzle fires (effects.c gates
     * storage on mz.entity == cl.frame.clientNum + 1). */
    bool fire_edge = false;
    if (cl.weapon.muzzle.time != dp_fallback_anim.last_muzzle_time) {
        dp_fallback_anim.last_muzzle_time = cl.weapon.muzzle.time;
        fire_edge = true;
    }

    if (fire_edge) {
        if (dp_fallback_anim.phase == DP_ANIM_PHASE_READY) {
            /* Enter fire from idle. Snap: the first fire frame
             * is visually distinct from whatever idle pose we
             * happened to be on, so lerping between them looks
             * wrong. */
            dp_fallback_anim.phase           = DP_ANIM_PHASE_FIRE;
            dp_fallback_anim.last_advance_ms = cl.servertime;
            dp_fallback_anim_snap(info->fire_first);
        } else {
            /* Already firing. For continuous weapons, keep
             * cycling within the fire range without resetting —
             * restarting at fire_first on every edge would look
             * choppier than letting the loop run. For single-
             * shot, restart the fire animation so repeated fire
             * clicks visibly re-punch the model. */
            if (!info->continuous) {
                dp_fallback_anim.last_advance_ms = cl.servertime;
                dp_fallback_anim_snap(info->fire_first);
            } else if (dp_fallback_anim.frame > info->fire_last ||
                       dp_fallback_anim.frame < info->fire_first) {
                /* Continuous weapon but we drifted out of the
                 * fire range (e.g. we were on the exit path to
                 * idle). Wrap back with a snap. */
                dp_fallback_anim_snap(info->fire_first);
            }
        }
    }

    /* Advance one frame per 100 ms of server time. servertime is
     * monotonic within a session and demo-speed aware. */
    while ((unsigned)(cl.servertime - dp_fallback_anim.last_advance_ms) >= DP_FALLBACK_FRAME_MS) {
        dp_fallback_anim.last_advance_ms += DP_FALLBACK_FRAME_MS;

        if (dp_fallback_anim.phase == DP_ANIM_PHASE_FIRE) {
            int next = dp_fallback_anim.frame + 1;
            if (next > info->fire_last) {
                /* Fire animation completed. Continuous weapons
                 * and single-shot both drop back to idle; a new
                 * muzzle edge re-enters fire via the edge
                 * branch above. */
                dp_fallback_anim.phase = DP_ANIM_PHASE_READY;
                dp_fallback_anim_snap(info->idle_first);
            } else {
                dp_fallback_anim_step(next);
            }
        } else {
            int next = dp_fallback_anim.frame + 1;
            if (next > info->idle_last) {
                /* Idle wraps with a snap — the last→first idle
                 * frame jump isn't a real motion step. */
                dp_fallback_anim_snap(info->idle_first);
            } else {
                dp_fallback_anim_step(next);
            }
        }
    }

emit:
    if (out_frame)    *out_frame    = dp_fallback_anim.frame;
    if (out_oldframe) *out_oldframe = dp_fallback_anim.prev_frame;
    if (out_backlerp) {
        /* Reuse the engine's own per-render-tick lerp fraction
         * instead of computing our own from servertime. servertime
         * advances in discrete steps (once per server frame), so a
         * self-rolled `elapsed/100ms` value only changes on server
         * ticks — and shows static between them. `cl.lerpfrac`
         * advances smoothly every render tick, so using it gives
         * the same silky fluid feel the exact playerstate-gun path
         * produces via `1.0 - CL_KEYLERPFRAC`. This is the
         * difference between a 10 Hz slideshow and a 10 Hz
         * animation that feels like 60+ FPS. */
        *out_backlerp = 1.0f - cl.lerpfrac;
    }
}
