/*
 * Q2PRO-X mod-local player skin override — client-side visual +
 * local sexed-sound substitution.
 *
 * Per TZ tz_2026-05-13_mod_local_player_skin_override_openffa_dm_ru.md.
 *
 * Goal: let a player request "I want to appear as female/athena and
 * everyone else as male/grunt" on OpenFFA DM (and analogous mods),
 * stored at the mod / game-dir level so OpenFFA settings don't leak
 * into OpenTDM or vice versa.  Server userinfo and raw
 * `CS_PLAYERSKINS` are not modified — only the local render path
 * resolves a different `clientinfo_t`, and the local sexed-sound
 * resolver uses the matching model directory when the override is
 * active.
 *
 * Architecture:
 *
 * - Five cvars under CVAR_Q2PROXCFG_LOCAL so they persist to
 *   `<gamedir>/q2pro-x/q2pro-x.cfg`:
 *
 *     cl_mod_skin_override             0/1     master enable
 *     cl_mod_skin_override_self        ""      model/skin for local player
 *     cl_mod_skin_override_others      ""      model/skin for everyone else
 *     cl_mod_skin_override_apply_self  0/1     gate self override (default 1)
 *     cl_mod_skin_override_apply_others 0/1    gate others override (default 1)
 *
 * - Two cached `clientinfo_t` structs (`s_self_ci` / `s_others_ci`)
 *   populated by direct R_RegisterModel / R_RegisterSkin calls from
 *   the configured "model/skin" strings.  This intentionally bypasses
 *   the normal `CL_LoadClientinfo` path so explicit overrides are not
 *   rewritten by `cl_noskins`.  Rebuilt whenever a relevant cvar changes
 *   OR `CL_OnSkinPolicyChanged` fires (which already refreshes
 *   clientinfos on `cl_noskins` / vwep changes; we extend it for our
 *   override too).
 *
 * - Render-time helper `MSO_EffectiveClientinfo(s1)` is called from
 *   `entities.c::CL_AddPacketEntities` in place of the legacy
 *   `&cl.clientinfo[s1->skinnum & 0xff]` direct lookup.  Returns
 *   the override clientinfo when applicable, the real one
 *   otherwise.
 *
 * Non-goals (per TZ §"Non-goals for first pass"):
 *   - server-side enforcement;
 *   - changing what other players see;
 *   - replacing OpenTDM teamskin/eskin;
 * Named-player mappings added in Beta10 live in player_appearance.c and
 * take priority over this mod-local self/others fallback. Both reuse this
 * module's explicit asset loader and body/weapon/sexed-sound resolution.
 *   - protocol changes.
 */

#include "client.h"
#include "player_appearance.h"

/* Public entry points (called from main.c / entities.c / sound).
 * The render-side helper takes `centity_state_t *` — the engine's
 * union over `entity_state_t` + `entity_state_extension_t` —
 * because the call sites in entities.c walk that exact array
 * (cl.entityStates[]).
 *
 * `MSO_EffectiveModelName(slot)` returns the override model_name
 * (e.g. "female") for the given player slot (0-based) when the
 * override is active and the corresponding side cache is valid;
 * otherwise NULL.  Used by S_RegisterSexedSound to redirect
 * `*<base>` sexed-sound resolution into players/<override>/<base>
 * so jump / pain / death wavs match the visual override on the
 * local player and on other players. */
void                MSO_Init(void);
void                MSO_RefreshCaches(void);
const clientinfo_t *MSO_EffectiveClientinfo(const centity_state_t *s1);
const char         *MSO_EffectiveModelName(int slot);

static cvar_t *cl_mod_skin_override;
static cvar_t *cl_mod_skin_override_self;
static cvar_t *cl_mod_skin_override_others;
static cvar_t *cl_mod_skin_override_apply_self;
static cvar_t *cl_mod_skin_override_apply_others;

static clientinfo_t s_self_ci;     /* resolved model+skin for local player */
static clientinfo_t s_others_ci;   /* resolved model+skin for everyone else */

/* Each cache is "valid" iff its `model` handle is non-zero.  An
 * empty cvar string or an unresolved model leaves the cache invalid
 * → fallback to the real `cl.clientinfo[slot]`. */
static bool s_self_valid;
static bool s_others_valid;

/* Q2PRO-X 1.5 initially exposed male/death in the menu, but Quake II ships
 * male/deaddude.  Keep the mistaken value as a read-time compatibility alias
 * so existing mod configs become valid without migration rewriting them. */
static const char *mso_canonical_model_skin_(const char *model_skin)
{
    if (model_skin && !Q_stricmp(model_skin, "male/death"))
        return "male/deaddude";
    return model_skin;
}

/* Synthesise a clientinfo from a "model/skin" cvar string by
 * registering model+skin+icon+weapon handles DIRECTLY through
 * R_RegisterModel / R_RegisterSkin.  Intentionally bypasses
 * `CL_LoadClientinfo` / `CL_ParsePlayerSkin`:
 *
 *   1. `CL_ParsePlayerSkin` consults `CL_EffectiveNoskinsLevel()`
 *      and rewrites every override into male/grunt when
 *      `cl_noskins 1` — TZ §"Be careful with `cl_noskins`" requires
 *      explicit override to win because the user opted in.
 *   2. `CL_LoadClientinfo` zeros the entire clientinfo if either
 *      the model or the skin handle returns 0 (relaxed-after-MVD
 *      logic), which silently demotes a partial-resolve override
 *      to "no cache" instead of "model only".  For the override
 *      path we want explicit feedback so we can tell PO which
 *      asset is missing.
 *
 * Empty `model_skin` → mark invalid.  Malformed input (no `/` or
 * empty model or skin component) → mark invalid + warn. */
void MSO_BuildClientinfo(clientinfo_t *out, const char *model_skin,
                             bool *out_valid, const char *label)
{
    memset(out, 0, sizeof(*out));
    *out_valid = false;

    model_skin = mso_canonical_model_skin_(model_skin);

    if (!model_skin || !model_skin[0]) {
        Com_DPrintf("MSO[%s]: empty value, cache skipped\n", label);
        return;
    }

    /* Parse "model/skin" manually — no name prefix, no backslash
     * convention, no noskins filter. */
    const char *slash = strchr(model_skin, '/');
    if (!slash || slash == model_skin || !slash[1]) {
        Com_Printf("MSO[%s]: malformed value '%s' - expected 'model/skin' (e.g. female/athena)\n",
                   label, model_skin);
        return;
    }

    char model_name[MAX_QPATH];
    char skin_name[MAX_QPATH];
    size_t mlen = (size_t)(slash - model_skin);
    if (mlen >= sizeof(model_name)) {
        Com_Printf("MSO[%s]: model name too long in '%s'\n", label, model_skin);
        return;
    }
    memcpy(model_name, model_skin, mlen);
    model_name[mlen] = 0;
    Q_strlcpy(skin_name, slash + 1, sizeof(skin_name));

    char model_filename[MAX_QPATH];
    char skin_filename [MAX_QPATH];
    char icon_filename [MAX_QPATH];
    char weapon_filename[MAX_QPATH];

    Q_concat(model_filename, sizeof(model_filename),
             "players/", model_name, "/tris.md2");
    out->model = R_RegisterModel(model_filename);
    if (!out->model) {
        Com_Printf("MSO[%s]: R_RegisterModel failed for '%s' - override stays inactive for this side.\n",
                   label, model_filename);
        memset(out, 0, sizeof(*out));
        return;
    }

    Q_concat(skin_filename, sizeof(skin_filename),
             "players/", model_name, "/", skin_name, ".pcx");
    out->skin = R_RegisterSkin(skin_filename);
    if (!out->skin) {
        Com_Printf("MSO[%s]: R_RegisterSkin failed for '%s' - override stays inactive for this side.\n",
                   label, skin_filename);
        out->model = 0;
        return;
    }

    /* Icon — optional. */
    Q_concat(icon_filename, sizeof(icon_filename),
             "/players/", model_name, "/", skin_name, "_i.pcx");
    out->icon = R_RegisterTempPic(icon_filename);

    /* Weapon models — mirror `CL_LoadClientinfo`'s per-weapon loop.
     * Missing per-weapon entries are silent (the renderer already
     * falls back to baseclientinfo.weaponmodel[0] at draw time when
     * a slot is unresolved). */
    for (int i = 0; i < cl.numWeaponModels; i++) {
        Q_concat(weapon_filename, sizeof(weapon_filename),
                 "players/", model_name, "/", cl.weaponModels[i]);
        out->weaponmodel[i] = R_RegisterModel(weapon_filename);
        if (!out->weaponmodel[i] && !Q_stricmp(model_name, "cyborg")) {
            /* Same cyborg → male fallback `CL_LoadClientinfo` uses. */
            Q_concat(weapon_filename, sizeof(weapon_filename),
                     "players/male/", cl.weaponModels[i]);
            out->weaponmodel[i] = R_RegisterModel(weapon_filename);
        }
    }

    Q_strlcpy(out->model_name, model_name, sizeof(out->model_name));
    Q_strlcpy(out->skin_name,  skin_name,  sizeof(out->skin_name));
    Q_strlcpy(out->name,       "unnamed",  sizeof(out->name));

    *out_valid = true;
    Com_DPrintf("MSO[%s]: ok - model='%s' skin='%s' h.model=%d h.skin=%d\n",
                label, out->model_name, out->skin_name,
                out->model, out->skin);
}

/* Public: rebuild both caches.  Called on any relevant cvar change,
 * from `precache.c::CL_PrepRefresh` after baseclientinfo registration,
 * AND from `CL_OnSkinPolicyChanged` so map / mod reloads and
 * `cl_noskins` flips refresh the override too.
 *
 * Gate is intentionally loose — `cls.state >= ca_loading` is enough
 * because R_RegisterModel works once the renderer is up and the
 * filesystem search path is set (both true by `ca_loading`).  A
 * tighter gate (e.g. `>= ca_precached`) would block the precache-
 * time hook in `CL_PrepRefresh` because that path runs while
 * `cls.state == ca_loading` and only transitions to `ca_precached`
 * AFTER the function returns. */
void MSO_RefreshCaches(void)
{
    PA_RefreshAssets();
    /* An inactive master must not register, warn about, or retain stale skin
     * assets.  cl_noskins changes still call this function, so the early gate
     * is required even when only the stock skin policy changed. */
    memset(&s_self_ci, 0, sizeof(s_self_ci));
    memset(&s_others_ci, 0, sizeof(s_others_ci));
    s_self_valid = false;
    s_others_valid = false;

    if (!cl_mod_skin_override || !cl_mod_skin_override->integer)
        return;
    if (cls.state < ca_loading)
        return;

    const char *self_val   = cl_mod_skin_override_self
                           ? cl_mod_skin_override_self->string   : "";
    const char *others_val = cl_mod_skin_override_others
                           ? cl_mod_skin_override_others->string : "";

    if (!cl_mod_skin_override_apply_self
     || cl_mod_skin_override_apply_self->integer)
        MSO_BuildClientinfo(&s_self_ci, self_val, &s_self_valid, "self");
    if (!cl_mod_skin_override_apply_others
     || cl_mod_skin_override_apply_others->integer)
        MSO_BuildClientinfo(&s_others_ci, others_val, &s_others_valid, "others");
}

static void mso_cvar_changed_(cvar_t *self)
{
    (void)self;
    MSO_RefreshCaches();
}

/* Render-time helper.  Called from CL_AddPacketEntities for every
 * player entity.  Returns the cached override clientinfo when:
 *   - master `cl_mod_skin_override` is on;
 *   - the matching per-side apply gate is on;
 *   - the matching cache has a resolved model+skin;
 *   - and the entity matches the side (local vs other) the cache
 *     was built for.
 *
 * Otherwise returns the legacy `&cl.clientinfo[s1->skinnum & 0xff]`
 * the engine already uses. Named-player rules are checked first and are
 * independent of this legacy mod-local master. With no matching named rule
 * and the master off, the fallback remains identical to baseline. */
const clientinfo_t *MSO_EffectiveClientinfo(const centity_state_t *s1)
{
    const clientinfo_t *named = PA_Clientinfo(s1->skinnum & 0xff);
    if (named) return named;
    /* Default-safe: when cvars aren't registered yet (super-early
     * frames) we fall straight through. */
    if (!cl_mod_skin_override || !cl_mod_skin_override->integer)
        return &cl.clientinfo[s1->skinnum & 0xff];

    /* The entity belongs to the local player when its server-side
     * number matches `cl.frame.clientNum + 1`.  Third-person /
     * spectator-of-self views still pass through this test
     * correctly because the entity number reflects the slot, not
     * the camera. */
    bool is_local = (s1->number == cl.frame.clientNum + 1);

    if (is_local) {
        bool apply = !cl_mod_skin_override_apply_self
                  || cl_mod_skin_override_apply_self->integer;
        if (apply && s_self_valid)
            return &s_self_ci;
    } else {
        bool apply = !cl_mod_skin_override_apply_others
                  || cl_mod_skin_override_apply_others->integer;
        if (apply && s_others_valid)
            return &s_others_ci;
    }

    return &cl.clientinfo[s1->skinnum & 0xff];
}

/* Slot-keyed model_name lookup used by S_RegisterSexedSound to
 * pick the matching players/<model>/<sound>.wav directory for a
 * given player.  Mirrors the
 * gate logic in MSO_EffectiveClientinfo but takes a slot index
 * instead of an entity_state (the sound layer doesn't have the
 * full entity at hand). */
const char *MSO_EffectiveModelName(int slot)
{
    const clientinfo_t *named = PA_Clientinfo(slot);
    if (named) return named->model_name;
    if (!cl_mod_skin_override || !cl_mod_skin_override->integer)
        return NULL;
    if (slot < 0 || slot >= MAX_CLIENTS)
        return NULL;

    bool is_local = (slot == cl.frame.clientNum);

    if (is_local) {
        bool apply = !cl_mod_skin_override_apply_self
                  || cl_mod_skin_override_apply_self->integer;
        if (apply && s_self_valid && s_self_ci.model_name[0])
            return s_self_ci.model_name;
    } else {
        bool apply = !cl_mod_skin_override_apply_others
                  || cl_mod_skin_override_apply_others->integer;
        if (apply && s_others_valid && s_others_ci.model_name[0])
            return s_others_ci.model_name;
    }
    return NULL;
}

/* Console diagnostic — prints master/self/others cvar values, cache
 * validity, resolved model/skin names, the local clientNum, and a
 * summary that exactly mirrors the runtime branch the helper would
 * have taken for a hypothetical local + hypothetical other entity.
 * Lets PO see in one command whether the override is engaging at
 * all and which side is failing. */
static void mso_status_f(void)
{
    int  master = cl_mod_skin_override ? cl_mod_skin_override->integer : 0;
    int  app_s  = cl_mod_skin_override_apply_self
                ? cl_mod_skin_override_apply_self->integer : 1;
    int  app_o  = cl_mod_skin_override_apply_others
                ? cl_mod_skin_override_apply_others->integer : 1;
    const char *self_v   = cl_mod_skin_override_self
                         ? cl_mod_skin_override_self->string   : "";
    const char *others_v = cl_mod_skin_override_others
                         ? cl_mod_skin_override_others->string : "";

    Com_Printf("---- Q2PRO-X mod-local skin override ----\n");
    Com_Printf("cls.state                       : %d  (need >= ca_loading=%d)\n",
               cls.state, ca_loading);
    Com_Printf("cl.frame.clientNum              : %d  (local entity number = %d)\n",
               cl.frame.clientNum, cl.frame.clientNum + 1);
    Com_Printf("cl_mod_skin_override            : %d\n", master);
    Com_Printf("cl_mod_skin_override_self       : '%s'\n", self_v);
    Com_Printf("cl_mod_skin_override_others     : '%s'\n", others_v);
    Com_Printf("cl_mod_skin_override_apply_self : %d\n", app_s);
    Com_Printf("cl_mod_skin_override_apply_others: %d\n", app_o);
    Com_Printf("self cache valid                : %s  model='%s' skin='%s' h.model=%d h.skin=%d\n",
               s_self_valid ? "yes" : "NO",
               s_self_ci.model_name, s_self_ci.skin_name,
               s_self_ci.model,      s_self_ci.skin);
    Com_Printf("others cache valid              : %s  model='%s' skin='%s' h.model=%d h.skin=%d\n",
               s_others_valid ? "yes" : "NO",
               s_others_ci.model_name, s_others_ci.skin_name,
               s_others_ci.model,      s_others_ci.skin);

    /* On-disk asset probe — bypass R_RegisterModel/Skin and ask the
     * filesystem directly whether the bytes are reachable.  Tells PO
     * if cl_mod_skin_override_self / _others point at an asset path
     * that exists in baseq2 or openffa. */
    static const char *probes[] = {
        "players/female/tris.md2",
        "players/female/athena.pcx",
        "players/male/tris.md2",
        "players/male/grunt.pcx",
        "players/male/deaddude.pcx",
    };
    Com_Printf("FS probe (does the engine see the asset files?):\n");
    for (int i = 0; i < (int)(sizeof(probes) / sizeof(probes[0])); i++) {
        Com_Printf("  %s  %s\n",
                   FS_FileExists(probes[i]) ? "FOUND   " : "MISSING ",
                   probes[i]);
    }
    Com_Printf("\n");
    if (!master) {
        Com_Printf("Mod-local master OFF; named-player presets remain independent.\n");
    } else if (cls.state < ca_loading) {
        Com_Printf("VERDICT: renderer not ready - override deferred until loading begins.\n");
    } else {
        bool self_will_fire   = app_s && s_self_valid;
        bool others_will_fire = app_o && s_others_valid;
        Com_Printf("VERDICT for the LOCAL player (entity %d):  %s\n",
                   cl.frame.clientNum + 1,
                   self_will_fire ? "uses SELF override" : "falls through to REAL clientinfo");
        Com_Printf("VERDICT for any OTHER player:               %s\n",
                   others_will_fire ? "uses OTHERS override" : "falls through to REAL clientinfo");
    }
    Com_Printf("Named-player presets (higher priority; first matching enabled slot):\n");
    for (int slot = 0; slot < PA_SLOTS; slot++) {
        player_appearance_t rule;
        PA_Read(slot, &rule);
        if (!rule.names[0]) continue;
        Com_Printf("  %d: %s names='%s' model/skin='%s' colour='%s'\n", slot + 1,
                   rule.enabled ? "ON" : "OFF", rule.names,
                   rule.skin[0] ? rule.skin : "inherit",
                   rule.color[0] ? rule.color : "inherit");
    }
    Com_Printf("------------------------------------------\n");
}

void MSO_Init(void)
{
    PA_Init();
    /* CVAR_Q2PROXCFG_LOCAL puts these in `<gamedir>/q2pro-x/q2pro-x.cfg`
     * (or `baseq2/q2pro-x/q2pro-x.local.cfg` when fs_game is empty).
     * Per TZ §"Storage / config scope" — OpenFFA settings persist
     * separately from OpenTDM settings. */
    cl_mod_skin_override =
        Cvar_Get("cl_mod_skin_override", "0",
                 CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    cl_mod_skin_override_self =
        Cvar_Get("cl_mod_skin_override_self", "",
                 CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    cl_mod_skin_override_others =
        Cvar_Get("cl_mod_skin_override_others", "",
                 CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    cl_mod_skin_override_apply_self =
        Cvar_Get("cl_mod_skin_override_apply_self", "1",
                 CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    cl_mod_skin_override_apply_others =
        Cvar_Get("cl_mod_skin_override_apply_others", "1",
                 CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);

    cl_mod_skin_override->changed              = mso_cvar_changed_;
    cl_mod_skin_override_self->changed         = mso_cvar_changed_;
    cl_mod_skin_override_others->changed       = mso_cvar_changed_;
    cl_mod_skin_override_apply_self->changed   = mso_cvar_changed_;
    cl_mod_skin_override_apply_others->changed = mso_cvar_changed_;

    s_self_valid   = false;
    s_others_valid = false;

    Cmd_AddCommand("mso_status", mso_status_f);
}
