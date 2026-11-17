/*
Q2PRO-X 2026-05-02 — client-side pickup identity icon override.

Background: 2026-05-01 server-side @Bi_oKey work was reverted (see
MD/CHANGES.md "REVERT — pickup identity icons"); Q2PRO-X is a CLIENT mod
and game-DLL changes don't help when the user connects to remote MP
servers (whose own DLL drives `STAT_PICKUP_*`).  This module reproduces
the @Bi_oKey HUD goals as a render-time decoration.

Design: ChatGPT TZ at `O:\Claude2\q2pro\doc\archive\specifications\
tz_2026-05-02_biokey_clientside_pickup_icons_ru.md`.

  - Helpers consume a ring buffer of recent pickup-sound events
    (`s_health.wav` / `n_health.wav` / `l_health.wav` / `m_health.wav`)
    keyed by entity == local player.  When server sends a generic
    "Health" pickup notify, the most recent unconsumed local pickup
    sound determines which subtype we display.
  - Server-supplied text / icon takes precedence (rerelease / custom
    mods that already differentiate).  STAT_HEALTH delta is the last-
    resort fallback.
  - All overrides are guarded by `cl_pickup_icon_override` (default 1)
    and the optional asset being registered (handle != 0). */

#include "client.h"
#include "q2prox_pickup_icons.h"

cvar_t *cl_pickup_icon_override;
cvar_t *cl_pickup_icon_debug;

typedef enum {
    PI_NONE = 0,
    PI_HEALTH_SMALL,
    PI_HEALTH_NORMAL,
    PI_HEALTH_LARGE,
    PI_HEALTH_MEGA,
    PI_ARMOR_SHARD,
} pickup_identity_t;

#define PI_SOUND_RING   16
#define PI_SOUND_TTL_MS 600     /* ring entries discarded past this age */

typedef struct {
    unsigned          time_ms;
    int               entity;
    pickup_identity_t id;
    bool              consumed;
} pi_sound_ev_t;

static struct {
    /* Optional pic handles — 0 if asset missing.  Handle == 0 means
     * "do not apply override for this slot, fall back to server". */
    qhandle_t pic_armor_shard;
    qhandle_t pic_health_small;
    qhandle_t pic_health_normal;
    qhandle_t pic_health_large;
    qhandle_t pic_health_mega;
    qhandle_t pic_w_grenades;

    /* Sound ring of local-player pickup-like events. */
    pi_sound_ev_t snd_ring[PI_SOUND_RING];
    int           snd_ring_head;     /* next write slot, mod ring */
    /* Q2PRO-X 2026-05-02 — bumped per Note Sound, observed by the
     * cache to detect "new pickup happened, even though server is
     * reusing the same STAT_PICKUP_ICON / _STRING bytes" (vanilla
     * baseq2 sends i_health / "Health" for every health subtype, so
     * subsequent stat values are bit-identical and the cache's
     * icon+string equality check would otherwise keep stale identity
     * from the previous pickup). */
    unsigned      snd_event_seq;

    /* Cached pickup-notify context. */
    int               ctx_icon;      /* last seen STAT_PICKUP_ICON value */
    int               ctx_string;    /* last seen STAT_PICKUP_STRING value */
    int               ctx_frame;     /* frame number when classified */
    unsigned          ctx_snd_event_seq;  /* snd_event_seq at classify time */
    pickup_identity_t ctx_id;        /* derived identity for current notify */
    int               ctx_last_health;
    bool              ctx_valid;
} s_pi;

static const char *pi_id_name(pickup_identity_t id)
{
    switch (id) {
    case PI_HEALTH_SMALL:  return "Stimpack";
    case PI_HEALTH_NORMAL: return "Health +10";
    case PI_HEALTH_LARGE:  return "Health +25";
    case PI_HEALTH_MEGA:   return "Mega Health";
    case PI_ARMOR_SHARD:   return "Armor Shard";
    default:               return NULL;
    }
}

static const char *pi_basename_after_slash(const char *path)
{
    const char *slash = strrchr(path, '/');
    if (slash)
        return slash + 1;
    /* Defensive — Q2 paths use forward slash, but some mods or demo
     * recorders emit backslashes on Windows.  Strip those too. */
    const char *backslash = strrchr(path, '\\');
    return backslash ? backslash + 1 : path;
}

/* Q2PRO-X 2026-05-03 — case-insensitive image-stem match.
 *
 * Accepts any of `target`, `target.pcx`, `target.png`, `target.tga`,
 * `pics/target`, `pics/target.pcx`, etc., and reports whether the
 * basename without extension equals `target` ignoring case.  Used for
 * the selected-weapon HUD override which must match `a_grenades`
 * regardless of how the server / mod / demo recorder formatted the
 * `STAT_SELECTED_ICON` configstring entry — vanilla baseq2 sends bare
 * `a_grenades`, but some mods include the full path or extension. */
static bool pi_image_stem_equals(const char *name, const char *target)
{
    if (!name || !*name || !target || !*target)
        return false;

    const char *base = pi_basename_after_slash(name);

    /* Find the last '.' in the basename — strip an image-format
     * extension when it matches a known one.  We don't strip arbitrary
     * extensions, so a hypothetical cvar / configstring naming a file
     * `a_grenades.cool.pcx` matches via the trailing `.pcx` strip but
     * `a_grenades.cool` (no known extension) compares stem-as-is. */
    const char *dot = strrchr(base, '.');
    size_t stem_len = dot ? (size_t)(dot - base) : strlen(base);
    if (dot) {
        if (Q_stricmp(dot, ".pcx") != 0
         && Q_stricmp(dot, ".png") != 0
         && Q_stricmp(dot, ".tga") != 0
         && Q_stricmp(dot, ".jpg") != 0)
            stem_len = strlen(base);  /* unknown extension — keep it */
    }

    size_t target_len = strlen(target);
    if (stem_len != target_len)
        return false;
    return Q_strncasecmp(base, target, target_len) == 0;
}

/* Match WAV name to a health subtype.  Accepts canonical "items/X" and
 * also bare "X" because some configstrings store the latter. */
static pickup_identity_t pi_classify_sound_name(const char *name)
{
    if (!name || !name[0])
        return PI_NONE;

    const char *base = pi_basename_after_slash(name);

    /* Accept ".wav" and bare names; case-insensitive. */
    if (Q_stricmp(base, "s_health.wav") == 0
     || Q_stricmp(base, "s_health")     == 0)
        return PI_HEALTH_SMALL;
    if (Q_stricmp(base, "n_health.wav") == 0
     || Q_stricmp(base, "n_health")     == 0)
        return PI_HEALTH_NORMAL;
    if (Q_stricmp(base, "l_health.wav") == 0
     || Q_stricmp(base, "l_health")     == 0)
        return PI_HEALTH_LARGE;
    if (Q_stricmp(base, "m_health.wav") == 0
     || Q_stricmp(base, "m_health")     == 0)
        return PI_HEALTH_MEGA;
    return PI_NONE;
}

static void pi_clear_ctx(void)
{
    s_pi.ctx_icon       = -1;
    s_pi.ctx_string     = -1;
    s_pi.ctx_frame      = 0;
    s_pi.ctx_id         = PI_NONE;
    s_pi.ctx_valid      = false;
    /* keep ctx_last_health — it's a frame-to-frame baseline that
     * survives notify clears so delta detection still works on the
     * next pickup */
}

void Q2PROX_PickupIcons_Init(void)
{
    cl_pickup_icon_override = Cvar_Get("cl_pickup_icon_override", "1",
                                       CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    cl_pickup_icon_debug    = Cvar_Get("cl_pickup_icon_debug",    "0", 0);

    memset(&s_pi, 0, sizeof(s_pi));
    pi_clear_ctx();
    s_pi.ctx_last_health = -1;
}

void Q2PROX_PickupIcons_RegisterMedia(void)
{
    /* IF_OPTIONAL suppresses the "couldn't load image" warning when
     * the PNG / PCX / TGA isn't shipped.  R_RegisterImage returns 0
     * for missing optional assets; we use 0 as the "do not override"
     * sentinel everywhere. */
    s_pi.pic_armor_shard   = R_RegisterImage("i_armorshard",
                                             IT_PIC, IF_PERMANENT | IF_OPTIONAL);
    s_pi.pic_health_small  = R_RegisterImage("i_smallhealth",
                                             IT_PIC, IF_PERMANENT | IF_OPTIONAL);
    /* `i_mediumhealth` is the per-subtype icon for the canonical +10
     * health.  Distinct from `i_health` so the latter can stay as a
     * generic / fallback icon when subtype identification fails. */
    s_pi.pic_health_normal = R_RegisterImage("i_mediumhealth",
                                             IT_PIC, IF_PERMANENT | IF_OPTIONAL);
    /* Q2PRO-X 2026-05-03 — beta-user resilience: a typo'd
     * `i_meduimhealth.png` (notice the swapped `du`) shipped briefly
     * inside an early beta asset drop while the canonical name was
     * already `i_mediumhealth`.  Some users still have the typo'd
     * file in their `baseq2/pics/`.  When the canonical lookup
     * misses, fall back to the typo'd name so their installed asset
     * keeps working until they refresh.  Future asset packs MUST use
     * the canonical `i_mediumhealth` only — the typo is here purely
     * for transition compatibility. */
    if (!s_pi.pic_health_normal) {
        s_pi.pic_health_normal = R_RegisterImage("i_meduimhealth",
                                                 IT_PIC, IF_PERMANENT | IF_OPTIONAL);
    }
    s_pi.pic_health_large  = R_RegisterImage("i_largehealth",
                                             IT_PIC, IF_PERMANENT | IF_OPTIONAL);
    s_pi.pic_health_mega   = R_RegisterImage("i_megahealth",
                                             IT_PIC, IF_PERMANENT | IF_OPTIONAL);
    s_pi.pic_w_grenades    = R_RegisterImage("w_grenades",
                                             IT_PIC, IF_PERMANENT | IF_OPTIONAL);

    /* Q2PRO-X 2026-05-03 — register media line is ALWAYS logged via
     * Com_DPrintf (i.e. visible under `developer 1`).  Was previously
     * gated on `cl_pickup_icon_debug` which had the catch-22: if the
     * user enables debug AFTER the map already loaded, RegisterMedia
     * has already run and they never see whether `w_grenades` etc.
     * were actually loaded.  Once-per-map cost is negligible and the
     * info answers the most common diagnostic question. */
    Com_DPrintf("Q2PROX_PickupIcons_RegisterMedia: "
                "shard=%d small=%d med=%d large=%d mega=%d wgren=%d\n",
                (int)s_pi.pic_armor_shard,
                (int)s_pi.pic_health_small,
                (int)s_pi.pic_health_normal,
                (int)s_pi.pic_health_large,
                (int)s_pi.pic_health_mega,
                (int)s_pi.pic_w_grenades);
}

void Q2PROX_PickupIcons_Reset(void)
{
    memset(s_pi.snd_ring, 0, sizeof(s_pi.snd_ring));
    s_pi.snd_ring_head   = 0;
    s_pi.snd_event_seq   = 0;
    pi_clear_ctx();
    s_pi.ctx_last_health = -1;
    /* Pic handles persist across CL_ClearState — they're owned by the
     * renderer's R_BeginRegistration cycle.  CL_PrepRefresh will call
     * RegisterMedia again on next map. */
}

void Q2PROX_PickupIcons_NoteSound(int sound_index, int entity, int channel)
{
    (void)channel;

    if (!cl_pickup_icon_override || !cl_pickup_icon_override->integer)
        return;
    if (sound_index <= 0 || sound_index >= cl.csr.max_sounds)
        return;

    /* Only track local-player pickup sounds.  Q2 protocol: entity 0
     * is "world / no source", listener_entnum entity = clientNum + 1. */
    int local_ent = cl.frame.clientNum + 1;
    if (entity != local_ent)
        return;

    const char *name = cl.configstrings[cl.csr.sounds + sound_index];
    pickup_identity_t id = pi_classify_sound_name(name);
    if (id == PI_NONE)
        return;

    /* Append to ring.  Old entries get overwritten naturally; we don't
     * need explicit GC because PI_SOUND_TTL_MS gating handles staleness
     * at consumption time. */
    pi_sound_ev_t *ev = &s_pi.snd_ring[s_pi.snd_ring_head];
    ev->time_ms  = cls.realtime;
    ev->entity   = entity;
    ev->id       = id;
    ev->consumed = false;
    s_pi.snd_ring_head = (s_pi.snd_ring_head + 1) % PI_SOUND_RING;
    /* Bump the sequence counter so pi_update_context can detect that a
     * new pickup happened on this frame even when the server is
     * reusing the same STAT_PICKUP_ICON / _STRING bytes for a different
     * subtype (vanilla baseq2 case). */
    s_pi.snd_event_seq++;

    if (cl_pickup_icon_debug && cl_pickup_icon_debug->integer) {
        Com_Printf("[pickup_icons] sound %s -> %s @ %u ms\n",
                   name, pi_id_name(id), cls.realtime);
    }
}

/* Pick the most recent unconsumed local pickup sound within TTL window. */
static pickup_identity_t pi_consume_recent_sound(void)
{
    pi_sound_ev_t *best = NULL;
    unsigned       best_time = 0;

    for (int i = 0; i < PI_SOUND_RING; i++) {
        pi_sound_ev_t *ev = &s_pi.snd_ring[i];
        if (ev->id == PI_NONE || ev->consumed)
            continue;
        if (cls.realtime - ev->time_ms > PI_SOUND_TTL_MS)
            continue;
        /* Most recent wins. */
        if (!best || ev->time_ms >= best_time) {
            best      = ev;
            best_time = ev->time_ms;
        }
    }

    if (!best)
        return PI_NONE;

    best->consumed = true;
    return best->id;
}

/* Match server-supplied pickup name (configstring text) to a known
 * subtype.  Returns PI_NONE for "Health" generic and unknown text. */
static pickup_identity_t pi_classify_pickup_text(const char *text)
{
    if (!text || !text[0])
        return PI_NONE;

    /* Order matters: "Mega Health" must match before generic
     * stricmp("Health"). */
    if (Q_stristr(text, "Mega Health"))
        return PI_HEALTH_MEGA;
    if (Q_stristr(text, "Stimpack"))
        return PI_HEALTH_SMALL;
    if (Q_stristr(text, "Health +25"))
        return PI_HEALTH_LARGE;
    if (Q_stristr(text, "Health +10"))
        return PI_HEALTH_NORMAL;
    if (Q_stristr(text, "Armor Shard") || Q_stristr(text, "Shard"))
        return PI_ARMOR_SHARD;
    return PI_NONE;
}

/* Match server-supplied icon name to a known subtype. */
static pickup_identity_t pi_classify_pickup_icon_name(const char *name)
{
    if (!name || !name[0])
        return PI_NONE;

    if (Q_stricmp(name, "i_smallhealth") == 0)
        return PI_HEALTH_SMALL;
    /* Q2PRO-X 2026-05-02 review tail R1 — `i_mediumhealth` is the
     * per-subtype icon name reserved by the @Bi_oKey follow-up for
     * Health +10.  Recognise it whenever a server / demo / future
     * mod actually sends it as the pickup-notify icon, so the
     * client doesn't second-guess into a different subtype.
     * `i_health10` is a legacy/earlier alias considered during the
     * design pass — accepted defensively so demos recorded against
     * mods that picked that name still resolve cleanly. */
    if (Q_stricmp(name, "i_mediumhealth") == 0
     || Q_stricmp(name, "i_health10") == 0)
        return PI_HEALTH_NORMAL;
    if (Q_stricmp(name, "i_largehealth") == 0)
        return PI_HEALTH_LARGE;
    if (Q_stricmp(name, "i_megahealth") == 0)
        return PI_HEALTH_MEGA;
    if (Q_stricmp(name, "i_armorshard") == 0)
        return PI_ARMOR_SHARD;
    return PI_NONE;
}

static pickup_identity_t pi_classify_health_delta(int health_now, int last_health)
{
    if (last_health < 0)
        return PI_NONE;
    int delta = health_now - last_health;
    if (delta == 2)   return PI_HEALTH_SMALL;
    if (delta == 10)  return PI_HEALTH_NORMAL;
    if (delta == 25)  return PI_HEALTH_LARGE;
    if (delta >= 50)  return PI_HEALTH_MEGA;
    return PI_NONE;
}

/* Refresh `ctx_id` if the active pickup notify changed.  Called lazily
 * from any override entry point so we don't have to add a per-frame
 * tick anywhere. */
static void pi_update_context(void)
{
    if (!cl_pickup_icon_override || !cl_pickup_icon_override->integer)
        return;

    int icon_stat = cl.frame.ps.stats[STAT_PICKUP_ICON];
    int str_stat  = cl.frame.ps.stats[STAT_PICKUP_STRING];
    int health    = cl.frame.ps.stats[STAT_HEALTH];

    /* No active pickup notify → clear cached context. */
    if (icon_stat <= 0 || str_stat <= 0) {
        if (s_pi.ctx_valid)
            pi_clear_ctx();
        s_pi.ctx_last_health = health;
        return;
    }

    /* Same notify AND no new pickup-sound event since classification →
     * keep cached identity.  The icon+string equality alone is NOT
     * enough: vanilla baseq2 reuses i_health / "Health" for every
     * health subtype, so back-to-back picks of mega → stim look
     * identical at the stat level even though they're different items.
     * The sound-event sequence counter increments per
     * `Q2PROX_PickupIcons_NoteSound`, so a fresh pickup-sound forces
     * a re-classify even when the displayed stats are unchanged. */
    if (s_pi.ctx_valid
     && s_pi.ctx_icon          == icon_stat
     && s_pi.ctx_string        == str_stat
     && s_pi.ctx_snd_event_seq == s_pi.snd_event_seq) {
        return;
    }

    /* New / changed notify → reclassify. */
    const char *icon_name = NULL;
    if (icon_stat > 0 && icon_stat < cl.csr.max_images)
        icon_name = cl.configstrings[cl.csr.images + icon_stat];

    const char *pickup_text = NULL;
    if (str_stat > 0 && str_stat < cl.csr.end)
        pickup_text = cl.configstrings[str_stat];

    pickup_identity_t id = PI_NONE;

    /* Step 1: trust server text first (rerelease/custom mods send
     * subtype-specific names directly). */
    id = pi_classify_pickup_text(pickup_text);

    /* Step 2: trust server icon (some mods send the new icon names
     * without the matching text). */
    if (id == PI_NONE)
        id = pi_classify_pickup_icon_name(icon_name);

    /* Step 3: generic "Health" + i_health → look at recent local
     * pickup sound. */
    bool generic_health = !id
                       && pickup_text
                       && Q_stricmp(pickup_text, "Health") == 0;
    if (generic_health) {
        id = pi_consume_recent_sound();
    }

    /* Step 4: still nothing → STAT_HEALTH delta (only valid on actual
     * notify transition).  We require last_health to be a real value
     * not the initial -1 sentinel. */
    if (generic_health && id == PI_NONE) {
        id = pi_classify_health_delta(health, s_pi.ctx_last_health);
    }

    s_pi.ctx_icon          = icon_stat;
    s_pi.ctx_string        = str_stat;
    s_pi.ctx_frame         = cl.frame.number;
    s_pi.ctx_snd_event_seq = s_pi.snd_event_seq;
    s_pi.ctx_id            = id;
    s_pi.ctx_valid         = true;
    s_pi.ctx_last_health   = health;

    if (cl_pickup_icon_debug && cl_pickup_icon_debug->integer) {
        Com_Printf("[pickup_icons] notify icon='%s' text='%s' -> %s\n",
                   icon_name ? icon_name : "(none)",
                   pickup_text ? pickup_text : "(none)",
                   pi_id_name(id) ? pi_id_name(id) : "(no override)");
    }
}

qhandle_t Q2PROX_PickupIcons_OverrideStatPic(int stat_id,
                                             int image_index,
                                             const char *image_name,
                                             qhandle_t fallback_pic)
{
    /* Q2PRO-X 2026-05-03 — top-level entry diagnostic.  Per-stat cache
     * so busy HUDs (which draw stat=0 / stat=6 / stat=11 every frame
     * via SCR_ExecuteLayoutString) only print on transition for each
     * stat slot, not every frame.  Single-int caches were broken —
     * adjacent calls had different stat IDs so the "last value"
     * flipped every call, producing 60+ lines per second of spam.
     * MAX_STATS_NEW = 64 covers extended-protocol stat range. */
    if (cl_pickup_icon_debug && cl_pickup_icon_debug->integer
     && stat_id >= 0 && stat_id < 64) {
        static int dbg_last_image[64] = {
            [0 ... 63] = -2  /* sentinel; -1 is a legal "no image" value */
        };
        if (dbg_last_image[stat_id] != image_index) {
            Com_Printf("[pickup_icons] hook: stat=%d image_index=%d "
                       "image_name='%s' fallback=%d override=%d\n",
                       stat_id, image_index,
                       image_name ? image_name : "(null)",
                       (int)fallback_pic,
                       cl_pickup_icon_override
                           ? cl_pickup_icon_override->integer : -1);
            dbg_last_image[stat_id] = image_index;
        }
    }

    if (!cl_pickup_icon_override || !cl_pickup_icon_override->integer)
        return fallback_pic;

    /* STAT_PICKUP_ICON — health subtype + armor shard. */
    if (stat_id == STAT_PICKUP_ICON) {
        pi_update_context();
        switch (s_pi.ctx_id) {
        case PI_HEALTH_SMALL:
            if (s_pi.pic_health_small)  return s_pi.pic_health_small;
            break;
        case PI_HEALTH_NORMAL:
            /* Medium +10 — render `i_mediumhealth` when the asset is
             * shipped, leaving `i_health` free to act as a generic /
             * fallback icon for unidentified pickups.  When the asset
             * is missing, fall through to server `i_health`. */
            if (s_pi.pic_health_normal) return s_pi.pic_health_normal;
            break;
        case PI_HEALTH_LARGE:
            if (s_pi.pic_health_large)  return s_pi.pic_health_large;
            break;
        case PI_HEALTH_MEGA:
            if (s_pi.pic_health_mega)   return s_pi.pic_health_mega;
            break;
        case PI_ARMOR_SHARD:
            if (s_pi.pic_armor_shard)   return s_pi.pic_armor_shard;
            break;
        case PI_NONE:
        default:
            break;
        }
        return fallback_pic;
    }

    /* Hand grenades override.  Fires for the SELECTED-weapon HUD slot.
     * Two stat IDs are accepted because Q2 mods don't agree on which
     * one carries the active weapon icon:
     *   - STAT_SELECTED_ICON (6) — vanilla baseq2 / rerelease / most
     *     gitem-derived game DLLs.  `pic 6` in the canonical
     *     `single_statusbar` / `dm_statusbar` layout.
     *   - STAT_HELPICON (11) — OpenTDM-style mods repurpose the
     *     "help icon" slot for the active weapon visual.  Confirmed
     *     by PO test on an OpenTDM MP server: selecting hand grenades
     *     surfaced `stat=11 image_name='a_grenades'`.
     * Image-name match guarantees we only override when the slot is
     * actually showing grenades — STAT_HELPICON in vanilla shows
     * level / key / context icons that pass through unchanged.
     * Ammo HUD goes through STAT_AMMO_ICON which is intentionally NOT
     * touched (ammo slot keeps `a_grenades`, selected slot becomes
     * `w_grenades`).  Image name is normalised through
     * `pi_image_stem_equals` so path / extension variants
     * (`pics/a_grenades.pcx`, `a_grenades.png` etc.) all match. */
    if (stat_id == STAT_SELECTED_ICON || stat_id == STAT_HELPICON) {
        bool matches_grenades = pi_image_stem_equals(image_name,
                                                     "a_grenades");
        bool have_w = (s_pi.pic_w_grenades != 0);
        qhandle_t result = (matches_grenades && have_w)
                         ? s_pi.pic_w_grenades
                         : fallback_pic;

        /* Q2PRO-X 2026-05-03 — diagnostic for the selected weapon
         * HUD slot specifically.  Cached on (image_name, fallback,
         * w_grenades, result) so we don't spam every frame; logs
         * only when the tuple changes (typical: once per weapon
         * switch, once per map load).  Guarded on
         * `cl_pickup_icon_debug` so normal sessions stay quiet. */
        if (cl_pickup_icon_debug && cl_pickup_icon_debug->integer) {
            static int       dbg_last_image_index = -1;
            static qhandle_t dbg_last_fallback    = -1;
            static qhandle_t dbg_last_w           = -1;
            static qhandle_t dbg_last_result      = -1;
            if (dbg_last_image_index != image_index
             || dbg_last_fallback    != fallback_pic
             || dbg_last_w           != s_pi.pic_w_grenades
             || dbg_last_result      != result) {
                const char *outcome;
                if (result == s_pi.pic_w_grenades && have_w) {
                    outcome = "-> w_grenades";
                } else if (matches_grenades && !have_w) {
                    outcome = "-> fallback (w_grenades asset missing)";
                } else if (image_name) {
                    outcome = "-> fallback (name mismatch)";
                } else {
                    outcome = "-> fallback (no image_name)";
                }
                Com_Printf("[pickup_icons] selected stat icon='%s' "
                           "fallback=%d wgren=%d %s\n",
                           image_name ? image_name : "(null)",
                           (int)fallback_pic,
                           (int)s_pi.pic_w_grenades,
                           outcome);
                dbg_last_image_index = image_index;
                dbg_last_fallback    = fallback_pic;
                dbg_last_w           = s_pi.pic_w_grenades;
                dbg_last_result      = result;
            }
        }

        return result;
    }

    return fallback_pic;
}

const char *Q2PROX_PickupIcons_OverrideStatString(int stat_id,
                                                  int string_index,
                                                  const char *fallback_text)
{
    (void)string_index;

    if (!cl_pickup_icon_override || !cl_pickup_icon_override->integer)
        return fallback_text;

    if (stat_id != STAT_PICKUP_STRING)
        return fallback_text;

    pi_update_context();

    /* Only override when the server text is generic "Health".  If the
     * server already differentiates ("Stimpack" / "Health +25" / "Mega
     * Health" / "Armor Shard"), pass through unchanged. */
    if (!fallback_text
     || Q_stricmp(fallback_text, "Health") != 0)
        return fallback_text;

    const char *replacement = pi_id_name(s_pi.ctx_id);
    if (replacement)
        return replacement;
    return fallback_text;
}
