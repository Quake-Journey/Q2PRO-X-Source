/*
 * Item animation (cl_item_jelly_*) — see item_jelly.h.
 *
 * Time: the presentation clock cl.time (per level, frozen by pause and demo
 * pause, scaled by timescale, continuous across demo seeks), plus a fixed
 * phase per pickup derived from the map, entity number, model and resting
 * position — never from rand(), the camera or the frame count.  The pose is a
 * pure function of those inputs (refresh/item_pose_math.c).
 */

#include "client/esports.h"
#include "item_jelly.h"
#include "refresh/item_pose_math.h"

enum { IJ_GROUP_HEALTH, IJ_GROUP_ARMOR, IJ_GROUP_WEAPONS, IJ_GROUP_OTHER };

typedef struct {
    vis_item_class_t    cls;
    const char          *suffix;
    int                 group;
} ij_category_t;

/* The existing semantic pickup classes (vis_items.c), one category each. */
static const ij_category_t ij_categories[] = {
    { VI_HEALTH_SMALL,        "health_small",     IJ_GROUP_HEALTH },
    { VI_HEALTH_MEDIUM,       "health_medium",    IJ_GROUP_HEALTH },
    { VI_HEALTH_LARGE,        "health_large",     IJ_GROUP_HEALTH },
    { VI_HEALTH_MEGA,         "health_mega",      IJ_GROUP_HEALTH },
    { VI_ARMOR_SHARD,         "armor_shard",      IJ_GROUP_ARMOR },
    { VI_ARMOR_JACKET,        "armor_jacket",     IJ_GROUP_ARMOR },
    { VI_ARMOR_COMBAT,        "armor_combat",     IJ_GROUP_ARMOR },
    { VI_ARMOR_BODY,          "armor_body",       IJ_GROUP_ARMOR },
    { VI_ARMOR_SCREEN,        "armor_screen",     IJ_GROUP_ARMOR },
    { VI_ARMOR_SHIELD,        "armor_shield",     IJ_GROUP_ARMOR },
    { VI_WEAPON_SHOTGUN,      "shotgun",          IJ_GROUP_WEAPONS },
    { VI_WEAPON_SSHOTGUN,     "sshotgun",         IJ_GROUP_WEAPONS },
    { VI_WEAPON_MACHINEGUN,   "machinegun",       IJ_GROUP_WEAPONS },
    { VI_WEAPON_CHAINGUN,     "chaingun",         IJ_GROUP_WEAPONS },
    { VI_WEAPON_GRENADE,      "grenade_launcher", IJ_GROUP_WEAPONS },
    { VI_WEAPON_ROCKET,       "rocket_launcher",  IJ_GROUP_WEAPONS },
    { VI_WEAPON_HYPERBLASTER, "hyperblaster",     IJ_GROUP_WEAPONS },
    { VI_WEAPON_RAILGUN,      "railgun",          IJ_GROUP_WEAPONS },
    { VI_WEAPON_BFG,          "bfg",              IJ_GROUP_WEAPONS },
    { VI_AMMO,                "ammo",             IJ_GROUP_OTHER },
    { VI_POWERUP,             "powerup",          IJ_GROUP_OTHER },
    { VI_KEY,                 "key",              IJ_GROUP_OTHER },
};

#define IJ_NUM_CATEGORIES   q_countof(ij_categories)

enum {
    IJ_AMOUNT, IJ_HEIGHT, IJ_RISE, IJ_APEX, IJ_FALL, IJ_SETTLE, IJ_REST,
    IJ_RISE_SQUASH, IJ_FALL_STRETCH, IJ_LAND_SQUASH, IJ_WOBBLE, IJ_WOBBLE_HZ,
    IJ_DAMPING, IJ_NUM_SETTINGS
};

static const struct {
    const char  *suffix;
    const char  *def;
    float       lo, hi;
} ij_settings[IJ_NUM_SETTINGS] = {
    [IJ_AMOUNT]       = { "amount",       "0",    0,     1 },
    [IJ_HEIGHT]       = { "height",       "1",    0,     ITEM_POSE_MAX_LIFT },
    [IJ_RISE]         = { "rise",         "0.25", 0.10f, 1.0f },
    [IJ_APEX]         = { "apex",         "0.08", 0,     0.5f },
    [IJ_FALL]         = { "fall",         "0.20", 0.10f, 1.0f },
    [IJ_SETTLE]       = { "settle",       "0.50", 0.15f, 2.0f },
    [IJ_REST]         = { "rest",         "2",    0.25f, 10 },
    [IJ_RISE_SQUASH]  = { "rise_squash",  "0.06", 0,     0.15f },
    [IJ_FALL_STRETCH] = { "fall_stretch", "0.08", 0,     0.15f },
    [IJ_LAND_SQUASH]  = { "land_squash",  "0.12", 0,     0.20f },
    [IJ_WOBBLE]       = { "wobble",       "0.03", 0,     0.08f },
    [IJ_WOBBLE_HZ]    = { "wobble_hz",    "3",    1,     6 },
    [IJ_DAMPING]      = { "damping",      "6",    2,     12 },
};

static cvar_t   *cl_item_jelly;
static cvar_t   *cl_item_jelly_phase_spread;
static cvar_t   *ij_cv[IJ_NUM_CATEGORIES][IJ_NUM_SETTINGS];
static int      ij_class_category[VI_COUNT];    /* -1 = none */

static bool     ij_active;                      /* this frame: master and a category on */
static int      ij_candidates, ij_symbols;
static uint32_t ij_frame_seq;                   /* client frames, for the attach stamps */
static uint32_t ij_attached_seq[MAX_EDICTS];
static qhandle_t ij_attached_model[MAX_EDICTS];
static unsigned ij_attached_total, ij_skipped_moving_total;
static unsigned ij_attached_by_category[IJ_NUM_CATEGORIES];

/* ---------------------------------------------------------------- settings */

static bool ij_bad_number(const cvar_t *var)
{
    return !COM_IsFloat(var->string) || !(var->value == var->value)
        || var->value > 1e30f || var->value < -1e30f;
}

static void ij_setting_changed(cvar_t *self)
{
    for (unsigned c = 0; c < IJ_NUM_CATEGORIES; c++) {
        for (int s = 0; s < IJ_NUM_SETTINGS; s++) {
            if (ij_cv[c][s] != self)
                continue;
            if (ij_bad_number(self))
                Cvar_Reset(self);
            else
                Cvar_ClampValue(self, ij_settings[s].lo, ij_settings[s].hi);
            return;
        }
    }
}

static void ij_master_changed(cvar_t *self)
{
    Cvar_ClampInteger(self, 0, 1);
}

static void ij_spread_changed(cvar_t *self)
{
    if (ij_bad_number(self))
        Cvar_Reset(self);
    else
        Cvar_ClampValue(self, 0, 1);
}

static int ij_category_by_suffix(const char *suffix)
{
    for (unsigned c = 0; c < IJ_NUM_CATEGORIES; c++)
        if (!Q_stricmp(ij_categories[c].suffix, suffix))
            return (int)c;
    return -1;
}

static void ij_reset_category(int c)
{
    for (int s = 0; s < IJ_NUM_SETTINGS; s++)
        Cvar_SetByVar(ij_cv[c][s], ij_cv[c][s]->default_string, FROM_CONSOLE);
}

/* Every setting of this feature back to its default; the master switch is
 * kept, like the other reset commands.  Visibility, bloom, model scale and
 * lighting are not touched. */
static void IJ_Reset_f(void)
{
    Cvar_SetByVar(cl_item_jelly_phase_spread, cl_item_jelly_phase_spread->default_string,
                  FROM_CONSOLE);
    for (unsigned c = 0; c < IJ_NUM_CATEGORIES; c++)
        ij_reset_category((int)c);
    Com_Printf("Item animation reset to defaults (every category off); the master switch is unchanged.\n");
}

static void IJ_ResetCategory_f(void)
{
    int c;

    if (Cmd_Argc() != 2) {
        Com_Printf("Usage: %s <category>\nCategories:", Cmd_Argv(0));
        for (unsigned i = 0; i < IJ_NUM_CATEGORIES; i++)
            Com_Printf(" %s", ij_categories[i].suffix);
        Com_Printf("\n");
        return;
    }
    c = ij_category_by_suffix(Cmd_Argv(1));
    if (c < 0) {
        Com_Printf("Unknown item animation category \"%s\"\n", Cmd_Argv(1));
        return;
    }
    ij_reset_category(c);
    Com_Printf("Item animation: %s reset to defaults (off).\n", ij_categories[c].suffix);
}

static void IJ_Status_f(void)
{
    static const char *const reasons[R_ITEM_POSE_NUM_RESULTS] = {
        [R_ITEM_POSE_PERMITTED]     = "animated",
        [R_ITEM_POSE_V_AMOUNT]      = "bounds left no motion",
        [R_ITEM_POSE_V_MODEL]       = "model not measurable",
        [R_ITEM_POSE_V_TILT]        = "model not upright",
        [R_ITEM_POSE_V_HIDDEN]      = "the map hides it from here",
        [R_ITEM_POSE_V_TABLE]       = "over the per-frame table",
    };
    r_item_pose_stats_t last, total;
    int on = 0;

    if (Cmd_Argc() > 1 && !strcmp(Cmd_Argv(1), "reset")) {
        R_ItemPose_ResetStats();
        ij_attached_total = ij_skipped_moving_total = 0;
        memset(ij_attached_by_category, 0, sizeof(ij_attached_by_category));
        Com_Printf("Item animation counters reset.\n");
        return;
    }
    if (Cmd_Argc() > 1 && !strcmp(Cmd_Argv(1), "list")) {
        r_item_pose_item_t items[128];
        int n = R_ItemPose_GetLastItems(items, q_countof(items));

        Com_Printf("Item animation, last frame: %d pickups\n", n);
        for (int i = 0; i < n; i++) {
            const int num = (int)items[i].id - 1;
            const centity_t *cent = num >= 0 && num < MAX_EDICTS ? &cl_entities[num] : NULL;
            vis_item_class_t cls = cent ? VI_Classify(cent->current.modelindex) : VI_NONE;
            int c = cls > VI_NONE && cls < VI_COUNT ? ij_class_category[cls] : -1;

            Com_Printf("  ent %4d %-16s %-36s scale %.3f shift %+.2f dist %.0f size r%.1f h%.1f%s%s"
                       " top %.2f room %.2f allowed %.2f growth %.2f\n",
                       num, c >= 0 ? ij_categories[c].suffix : "?", reasons[items[i].result],
                       items[i].vscale, items[i].dz, items[i].dist, items[i].radius, items[i].height,
                       items[i].rotating ? " spin" : "", items[i].ceiling ? " ceiling" : "",
                       items[i].top, items[i].room, items[i].allowed, items[i].growth);
        }
        return;
    }
    R_ItemPose_GetStats(&last, &total);
    Com_Printf("Item animation (cl_item_jelly_*)\n");
    Com_Printf("  master %d, phase spread %.2f\n", cl_item_jelly->integer,
               cl_item_jelly_phase_spread->value);
    Com_Printf("  categories on:");
    for (unsigned c = 0; c < IJ_NUM_CATEGORIES; c++) {
        if (ij_cv[c][IJ_AMOUNT]->value > 0) {
            Com_Printf(" %s=%.2f", ij_categories[c].suffix, ij_cv[c][IJ_AMOUNT]->value);
            on++;
        }
    }
    Com_Printf("%s\n", on ? "" : " none");
    Com_Printf("  client: candidates last frame %d, attached total %u, waiting to settle %u\n",
               ij_candidates, ij_attached_total, ij_skipped_moving_total);
    Com_Printf("  attached by category:");
    on = 0;
    for (unsigned c = 0; c < IJ_NUM_CATEGORIES; c++) {
        if (ij_attached_by_category[c]) {
            Com_Printf(" %s=%u", ij_categories[c].suffix, ij_attached_by_category[c]);
            on++;
        }
    }
    Com_Printf("%s\n", on ? "" : " none");
    Com_Printf("  last frame: records %u, pickups %u, ceiling sweeps %u, %u us\n",
               last.records, last.ids, last.room_traces, last.resolve_us);
    Com_Printf("  total: frames %u, pickups %u, ceiling sweeps %u, %u us (slowest frame %u us)\n",
               total.frames, total.ids, total.room_traces, total.resolve_us, total.resolve_us_max);
    Com_Printf("  rise limited by the ceiling above: last %u, total %u\n",
               last.ceiling_limited, total.ceiling_limited);
    Com_Printf("  door/lift ceiling sweeps: last %u, total %u\n", last.brush_traces, total.brush_traces);
    for (int i = 0; i < R_ITEM_POSE_NUM_RESULTS; i++)
        Com_Printf("    %-36s last %4u  total %u\n", reasons[i], last.result[i], total.result[i]);
    Com_Printf("  checks (gl_item_pose_debug 1): envelope breaches %u, pose mismatches %u\n",
               total.bound_violations, total.pose_mismatches);
}

void IJ_Init(void)
{
    const int flags = CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL;
    char name[MAX_QPATH];

    for (int i = 0; i < VI_COUNT; i++)
        ij_class_category[i] = -1;
    for (unsigned c = 0; c < IJ_NUM_CATEGORIES; c++)
        ij_class_category[ij_categories[c].cls] = (int)c;

    cl_item_jelly = Cvar_Get("cl_item_jelly", "0", flags);
    cl_item_jelly_phase_spread = Cvar_Get("cl_item_jelly_phase_spread", "1", flags);
    cl_item_jelly->changed = ij_master_changed;
    cl_item_jelly_phase_spread->changed = ij_spread_changed;
    for (unsigned c = 0; c < IJ_NUM_CATEGORIES; c++) {
        for (int s = 0; s < IJ_NUM_SETTINGS; s++) {
            Q_snprintf(name, sizeof(name), "cl_item_jelly_%s_%s",
                       ij_categories[c].suffix, ij_settings[s].suffix);
            ij_cv[c][s] = Cvar_Get(name, ij_settings[s].def, flags);
            ij_cv[c][s]->changed = ij_setting_changed;
        }
    }
    /* Saved values loaded before registration go through the same clamps as
     * console and menu input. */
    ij_master_changed(cl_item_jelly);
    ij_spread_changed(cl_item_jelly_phase_spread);
    for (unsigned c = 0; c < IJ_NUM_CATEGORIES; c++)
        for (int s = 0; s < IJ_NUM_SETTINGS; s++)
            ij_setting_changed(ij_cv[c][s]);

    Cmd_AddCommand("cl_item_jelly_reset", IJ_Reset_f);
    Cmd_AddCommand("cl_item_jelly_reset_category", IJ_ResetCategory_f);
    Cmd_AddCommand("cl_item_jelly_status", IJ_Status_f);
}

void IJ_Shutdown(void)
{
    Cmd_RemoveCommand("cl_item_jelly_reset");
    Cmd_RemoveCommand("cl_item_jelly_reset_category");
    Cmd_RemoveCommand("cl_item_jelly_status");
}

/* ---------------------------------------------------------------- per frame */

void IJ_FrameBegin(void)
{
    ij_candidates = ij_symbols = 0;
    ij_active = false;
    if (++ij_frame_seq == 0)
        ij_frame_seq = 1;
    if (cl_esports_mode == ESPORTS_MAXIMUM || !cl_item_jelly->integer)
        return;
    for (unsigned c = 0; c < IJ_NUM_CATEGORIES; c++) {
        if (ij_cv[c][IJ_AMOUNT]->value > 0) {
            ij_active = true;
            return;
        }
    }
}

int IJ_FrameCandidates(void)
{
    return ij_candidates + ij_symbols;
}

static uint32_t ij_fnv(uint32_t h, const void *data, size_t len)
{
    const uint8_t *p = data;
    while (len--) {
        h ^= *p++;
        h *= 16777619u;
    }
    return h;
}

/* A fixed 0..1 phase per pickup: map, entity number, model and resting spot. */
static float ij_phase(const centity_state_t *s1)
{
    int32_t spot[3];
    uint32_t h = 2166136261u;

    for (int i = 0; i < 3; i++)
        spot[i] = (int32_t)floorf(s1->origin[i] * 0.25f);
    h = ij_fnv(h, cl.mapname, strlen(cl.mapname));
    h = ij_fnv(h, &s1->number, sizeof(s1->number));
    h = ij_fnv(h, &s1->modelindex, sizeof(s1->modelindex));
    h = ij_fnv(h, spot, sizeof(spot));
    return (h >> 8) * (1.0f / 16777216.0f);
}

void IJ_Attach(entity_t *ent, const centity_t *cent, const centity_state_t *s1,
               vis_item_class_t cls)
{
    item_pose_params_t p;
    item_pose_shape_t shape;
    r_item_pose_t *c = &ent->item_pose;
    cvar_t *const *cv;
    float bob = 0, bob_amp = 0;
    double t;
    int cat;

    memset(c, 0, sizeof(*c));
    ent->item_symbol_visible = false;
    if (ent->item_symbol)
        ij_symbols++;
    if (!ij_active || cls <= VI_NONE || cls >= VI_COUNT)
        return;
    cat = ij_class_category[cls];
    if (cat < 0)
        return;
    cv = ij_cv[cat];
    if (!(cv[IJ_AMOUNT]->value > 0))
        return;
    /* A received primary world pickup only: never the local player, a player
     * or linked/held model, a beam, a view model or a trail-carrying entity. */
    if (s1->number == cl.frame.clientNum + 1 || s1->modelindex == MODELINDEX_PLAYER
        || (ent->flags & (RF_BEAM | RF_WEAPONMODEL | RF_VIEWERMODEL))
        || (s1->effects & (EF_GIB | EF_GREENGIB | EF_ROCKET | EF_BLASTER | EF_HYPERBLASTER
                           | EF_GRENADE | EF_BFG)))
        return;
    /* Settled: a flying or sliding drop, or a pickup on a moving lift, keeps
     * its ordinary pose until two snapshots agree on where it rests. */
    if (cent->serverframe != cl.frame.number || !VectorCompare(cent->prev.origin, cent->current.origin)) {
        ij_skipped_moving_total++;
        return;
    }
    if (s1->number < 0 || s1->number >= MAX_EDICTS)
        return;
    /* The cosmetic EF_BOB CL_AddPacketEntities put into the origin (same
     * formula, same frame time); the hop replaces it rather than stacking. */
    if ((s1->effects & EF_BOB) && !cl_nobob->integer) {
        bob = 5 * sinf(cl.time / 400.0f);
        bob_amp = 5;
    }

    p.amount       = cv[IJ_AMOUNT]->value;
    p.height       = cv[IJ_HEIGHT]->value;
    p.rise         = cv[IJ_RISE]->value;
    p.apex         = cv[IJ_APEX]->value;
    p.fall         = cv[IJ_FALL]->value;
    p.settle       = cv[IJ_SETTLE]->value;
    p.rest         = cv[IJ_REST]->value;
    p.rise_squash  = cv[IJ_RISE_SQUASH]->value;
    p.fall_stretch = cv[IJ_FALL_STRETCH]->value;
    p.land_squash  = cv[IJ_LAND_SQUASH]->value;
    p.wobble       = cv[IJ_WOBBLE]->value;
    p.wobble_hz    = cv[IJ_WOBBLE_HZ]->value;
    p.damping      = cv[IJ_DAMPING]->value;
    ItemPose_ClampParams(&p);
    if (!(p.amount > 0))
        return;

    t = cl.time * 0.001 + cl_item_jelly_phase_spread->value * ij_phase(s1) * ItemPose_Period(&p);
    ItemPose_Shape(&p, t, &shape);
    ItemPose_DeformRange(&p, &c->stretch, &c->squash);

    c->id = (uint32_t)s1->number + 1;
    c->amount = p.amount;
    c->height = p.height;
    c->lift01 = shape.lift01;
    c->deform = shape.deform;
    c->bob = bob;
    c->bob_amp = bob_amp;
    c->rotating = (s1->effects & EF_ROTATE) != 0;
    c->oz = ent->origin[2];
    c->ooz = ent->oldorigin[2];
    ij_attached_seq[s1->number] = ij_frame_seq;
    ij_attached_model[s1->number] = ent->model;
    ij_candidates++;
    if (ent->item_symbol)
        ij_symbols--;  // counted by the pose candidate
    ij_attached_total++;
    ij_attached_by_category[cat]++;
}

void IJ_FilterAdded(entity_t *added)
{
    const uint32_t id = added->item_pose.id;

    if (!id)
        return;
    if (id > MAX_EDICTS || ij_attached_seq[id - 1] != ij_frame_seq
        || added->model != ij_attached_model[id - 1] || (added->flags & (RF_BEAM | RF_FLARE)))
        memset(&added->item_pose, 0, sizeof(added->item_pose));
}
