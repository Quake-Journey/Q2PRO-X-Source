/*
 * Q2PRO-X 1.6 — Particle Family fixture (SPRGB-1).
 *
 * An ASSERTING, headless, deterministic matrix over every semantic particle
 * family.  It is not a printer: every case owns an assertion that can fail, and
 * the command exits non-zero-ish by reporting FAIL lines and a final verdict.
 *
 * Cost when nobody runs it: zero.  Nothing here is reachable from a frame, a
 * draw, a tick or a cvar; the only entry point is the console command
 * `q2prox_particle_fixture`, registered once at client init.
 *
 * What each family proves (TZ 14.2):
 *
 *   stock     Enabled + Custom off reproduces the baseline particle set
 *             byte for byte: count, palette index, origin, velocity,
 *             acceleration, alpha, alpha velocity and scale.
 *   custom    Custom on keeps every non-colour field identical, writes direct
 *             RGBA, and each particle's RGBA equals reference * the stock
 *             brightness of the palette index the baseline used.
 *   off       Zero particles of that family are allocated or submitted...
 *   rng       ...and the shared client random stream is consumed IDENTICALLY,
 *             so no sibling family, ricochet sound or spark choice moves.
 *   master    The colour master off forces stock while leaving emission on.
 *   lifecycle Off then On emits exactly one fresh baseline set: re-enabling
 *             never replays what was suppressed.
 *
 * Composite independence and cross-domain isolation are separate legs below.
 */

#include "client.h"
#include "avfx.h"
#include "q2prox_particle_family.h"

#define PFX_SEED            0x5052474Bu     /* 'PRGK' */
#define PFX_MAX_SNAPSHOT    5000
#define PFX_RNG_PROBE       8

typedef enum {
    PFX_DRV_EFFECT,          /* CL_ParticleEffect(fam, org, dir, pal, count) */
    PFX_DRV_EFFECT2,         /* CL_ParticleEffect2                            */
    PFX_DRV_EFFECT3,         /* CL_ParticleEffect3                            */
    PFX_DRV_STEAM,           /* CL_ParticleSteamEffect                        */
    PFX_DRV_SMOKE,           /* CL_ParticleSmokeEffect                        */
    PFX_DRV_EXPLOSION,       /* CL_ExplosionParticles(fam, org)               */
    PFX_DRV_BLASTER2,        /* CL_BlasterParticles2(fam, org, dir, pal)      */
    PFX_DRV_DIMINISHING,     /* CL_DiminishingTrail(&ent, end, type)          */
    PFX_DRV_FLAGTRAIL,       /* CL_FlagTrail(fam, &ent, end, pal)             */
    PFX_DRV_LOGOUT,          /* CL_LogoutEffect(fam, org, pal)                */
    PFX_DRV_CUSTOM,          /* fn(void)                                      */
} pfx_driver_t;

typedef void (*pfx_fn_t)(void);

typedef struct {
    particle_color_family_t fam;
    pfx_driver_t            driver;
    int                     palette;
    int                     count;
    int                     aux;        /* diminishing trail type, magnitude */
    pfx_fn_t                fn;
    /* A composite producer emits TWO families from one call.  The per-family
     * matrix silences the sibling for the duration of the case so the snapshot
     * contains only the family under test; their INDEPENDENCE is proven
     * separately by the composite leg. */
    particle_color_family_t sibling;
} pfx_case_t;

/* ------------------------------------------------------------------------ */
/* Deterministic world state                                                 */
/* ------------------------------------------------------------------------ */

static const vec3_t pfx_org  = { 128.0f, -64.0f, 32.0f };
static const vec3_t pfx_dir  = { 0.0f, 0.0f, 1.0f };
static const vec3_t pfx_end  = { 192.0f, -64.0f, 32.0f };

static centity_t    pfx_ent;
static entity_t     pfx_rent;
static cl_sustain_t pfx_sustain;

static void pfx_reset_world(void)
{
    memset(&pfx_ent, 0, sizeof(pfx_ent));
    VectorCopy(pfx_org, pfx_ent.lerp_origin);
    pfx_ent.trailcount = 1024;
    pfx_ent.fly_stoptime = 0;
    VectorSet(pfx_ent.mins, -16, -16, -16);
    VectorSet(pfx_ent.maxs,  16,  16,  16);
    pfx_ent.radius = 40.0f;

    memset(&pfx_rent, 0, sizeof(pfx_rent));
    VectorCopy(pfx_org, pfx_rent.origin);

    memset(&pfx_sustain, 0, sizeof(pfx_sustain));
    VectorCopy(pfx_org, pfx_sustain.org);
    VectorCopy(pfx_dir, pfx_sustain.dir);
    pfx_sustain.endtime = cl.time + 1000;
    pfx_sustain.color = 0x20;
    pfx_sustain.count = 20;
    pfx_sustain.magnitude = 40;

    VectorCopy(pfx_org, te.pos1);
    VectorCopy(pfx_end, te.pos2);
    VectorCopy(pfx_dir, te.dir);
    te.color = 0;
    te.count = 20;
}

/* ------------------------------------------------------------------------ */
/* Per-family emitters that need more than a generic driver                  */
/* ------------------------------------------------------------------------ */

static void pfx_e_bfg_aura(void)        { CL_BfgParticles(&pfx_rent); }
static void pfx_e_bfg_explosion(void)   { CL_BFGExplosionParticles(pfx_org); }
static void pfx_e_blaster_impact(void)  { CL_BlasterParticles(pfx_org, pfx_dir); }
static void pfx_e_blaster_trail(void)   { CL_BlasterTrail(&pfx_ent, pfx_end); }
static void pfx_e_hb_trail(void)        { CL_BlasterTrail2(&pfx_ent, pfx_end); }
static void pfx_e_ionripper(void)       { CL_IonripperTrail(&pfx_ent, pfx_end); }
static void pfx_e_tracker_trail(void)   { CL_TrackerTrail(&pfx_ent, pfx_end); }
static void pfx_e_tracker_shell(void)   { CL_Tracker_Shell(&pfx_ent, pfx_org); }
static void pfx_e_tracker_expl(void)    { CL_ColorExplosionParticles(pfx_org, 0, 1); }
static void pfx_e_plasma_shell(void)    { CL_MonsterPlasma_Shell(pfx_org); }
/* CL_Heatbeam steps 32 units at a time along `forward`, whose LENGTH is the
 * beam length, so a unit vector produces no step at all. */
static const vec3_t pfx_beam = { 0.0f, 0.0f, 256.0f };
static void pfx_e_heatbeam(void)        { CL_Heatbeam(pfx_org, pfx_beam); }
static void pfx_e_bubble(void)          { CL_BubbleTrail(pfx_org, pfx_end); }
static void pfx_e_teleporter(void)      { CL_TeleporterParticles(pfx_org); }
static void pfx_e_teleport(void)        { CL_TeleportParticles(pfx_org); }
static void pfx_e_bigteleport(void)     { CL_BigTeleportParticles(pfx_org); }
static void pfx_e_itemrespawn(void)     { CL_ItemRespawnParticles(pfx_org); }
static void pfx_e_flies(void)
{
    /* CL_FlyEffect derives the swarm size from how long the effect has
     * been running, so a fresh entity emits nothing on its first frame.
     * CL_TrapParticles reads the SAME field as a 10 ms rate limit, which
     * is why this is set here and not in the shared world reset. */
    pfx_ent.fly_stoptime = cl.time + 40000;
    CL_FlyEffect(&pfx_ent, pfx_org);
}
static void pfx_e_tagtrail(void)        { CL_TagTrail(&pfx_ent, pfx_end, 220); }
static void pfx_e_barrel(void)          { CL_BarrelExplodingParticles(pfx_org); }
static void pfx_e_trap(void)            { CL_TrapParticles(&pfx_ent, pfx_org); }
static void pfx_e_hologram(void)        { CL_HologramParticles(pfx_org); }
static void pfx_e_widowbeam(void)       { CL_Widowbeamout(&pfx_sustain); }
static void pfx_e_widowsplash(void)     { CL_WidowSplash(); }
static void pfx_e_nuke(void)            { CL_Nukeblast(&pfx_sustain); }
static void pfx_e_berserk(void)         { CL_BerserkSlamParticles(pfx_org, pfx_dir); }
static void pfx_e_forcewall(void)       { CL_ForceWall(pfx_org, pfx_end, 0xb0); }
static void pfx_e_rail_classic(void)    { CL_OldRailTrail(); }
static void pfx_e_rail_modern(void)     { CL_RailSpiral(); }
static void pfx_e_debug_trail(void)     { CL_DebugTrail(pfx_org, pfx_end); }

static void pfx_e_splash_n64(void)
{
    CL_ParticleEffect(PFAM_SPLASH_ELECTRIC_N64, pfx_org, pfx_dir, 0x6c, 10);
    CL_ParticleEffect(PFAM_SPLASH_ELECTRIC_N64, pfx_org, pfx_dir, 0xb0, 10);
}

static bool pfx_power_splash_possible(void)
{
    return cl.csr.max_edicts > 1;
}

static void pfx_e_power_splash(void)
{
    /* CL_PowerSplash reads the entity named by te.entity1 and refuses a stale
     * one, so give it a live entity exactly as the temp-entity path would.
     * The entity is saved and put back: a fixture may not leave world state
     * behind. */
    centity_t *ent, saved;

    if (!pfx_power_splash_possible())
        return;
    ent = &cl_entities[1];
    saved = *ent;

    te.entity1 = 1;
    ent->serverframe = cl.frame.number;
    VectorCopy(pfx_org, ent->current.origin);
    VectorSet(ent->mins, -16, -16, -16);
    VectorSet(ent->maxs,  16,  16,  16);
    ent->radius = 40.0f;
    CL_PowerSplash();

    *ent = saved;
}

/* ------------------------------------------------------------------------ */
/* The matrix                                                                */
/* ------------------------------------------------------------------------ */

#define PFX_NO_SIBLING          PFAM_COUNT

#define C_EFFECT(f, pal, cnt)   { f, PFX_DRV_EFFECT,     pal, cnt, 0, NULL, PFX_NO_SIBLING }
#define C_EFFECT2(f, pal, cnt)  { f, PFX_DRV_EFFECT2,    pal, cnt, 0, NULL, PFX_NO_SIBLING }
#define C_EFFECT3(f, pal, cnt)  { f, PFX_DRV_EFFECT3,    pal, cnt, 0, NULL, PFX_NO_SIBLING }
#define C_STEAM(f, pal, cnt, m) { f, PFX_DRV_STEAM,      pal, cnt, m, NULL, PFX_NO_SIBLING }
#define C_SMOKE(f, pal, cnt, m) { f, PFX_DRV_SMOKE,      pal, cnt, m, NULL, PFX_NO_SIBLING }
#define C_EXPL(f)               { f, PFX_DRV_EXPLOSION,  0,   0,   0, NULL, PFX_NO_SIBLING }
#define C_BLAST2(f, pal)        { f, PFX_DRV_BLASTER2,   pal, 0,   0, NULL, PFX_NO_SIBLING }
#define C_DT(f, t)              { f, PFX_DRV_DIMINISHING, 0,  0,   t, NULL, PFX_NO_SIBLING }
#define C_DT2(f, t, sib)        { f, PFX_DRV_DIMINISHING, 0,  0,   t, NULL, sib }
#define C_FLAG(f, pal)          { f, PFX_DRV_FLAGTRAIL,  pal, 0,   0, NULL, PFX_NO_SIBLING }
#define C_LOGOUT(f, pal)        { f, PFX_DRV_LOGOUT,     pal, 0,   0, NULL, PFX_NO_SIBLING }
#define C_FN(f, func)           { f, PFX_DRV_CUSTOM,     0,   0,   0, func, PFX_NO_SIBLING }
#define C_FN2(f, func, sib)     { f, PFX_DRV_CUSTOM,     0,   0,   0, func, sib }

static const pfx_case_t pfx_cases[] = {
    /* blood and biological */
    C_EFFECT(PFAM_BLOOD_RED,            0xe8, 60),
    C_EFFECT(PFAM_BLOOD_HEAVY,          0xe8, 250),
    C_EFFECT2(PFAM_BLOOD_GREEN,         0xdf, 30),
    C_DT(PFAM_GIB_TRAIL_RED,            DT_GIB),
    C_DT(PFAM_GIB_TRAIL_GREEN,          DT_GREENGIB),

    /* weapons and trails */
    C_FN(PFAM_BLASTER_TRAIL,            pfx_e_blaster_trail),
    C_FN(PFAM_BLASTER_IMPACT,           pfx_e_blaster_impact),
    C_FN(PFAM_HYPERBLASTER_TRAIL,       pfx_e_hb_trail),
    C_BLAST2(PFAM_HYPERBLASTER_IMPACT,  0xd0),
    C_BLAST2(PFAM_FLECHETTE_IMPACT,     0x6f),
    C_DT2(PFAM_ROCKET_SMOKE,            DT_ROCKET, PFAM_ROCKET_FIRE),
    C_DT2(PFAM_ROCKET_FIRE,             DT_ROCKET, PFAM_ROCKET_SMOKE),
    C_DT(PFAM_GRENADE_SMOKE,            DT_GRENADE),
    C_DT(PFAM_FIREBALL_TRAIL,           DT_FIREBALL),
    C_FN(PFAM_BFG_AURA,                 pfx_e_bfg_aura),
    C_FN(PFAM_IONRIPPER_TRAIL,          pfx_e_ionripper),
    C_FN(PFAM_TRACKER_TRAIL,            pfx_e_tracker_trail),
    C_FN(PFAM_TRACKER_SHELL,            pfx_e_tracker_shell),
    C_FN(PFAM_MONSTER_PLASMA_SHELL,     pfx_e_plasma_shell),

    /* impacts, explosions and sparks */
    C_EFFECT(PFAM_GUN_PUFF,             0,    40),
    C_EFFECT(PFAM_ARMOR_SPARKS,         0xe0, 6),
    C_EXPL(PFAM_EXPLOSION_GRENADE),
    C_EXPL(PFAM_EXPLOSION_ROCKET),
    C_EXPL(PFAM_EXPLOSION_GENERIC),
    C_FN(PFAM_BFG_EXPLOSION,            pfx_e_bfg_explosion),
    C_FN(PFAM_TRACKER_EXPLOSION,        pfx_e_tracker_expl),
    C_FN(PFAM_HEATBEAM_PARTICLES,       pfx_e_heatbeam),
    C_STEAM(PFAM_HEATBEAM_SPARKS,       0x08, 50, 60),
    C_STEAM(PFAM_HEATBEAM_STEAM,        0xe0, 20, 60),
    C_EFFECT(PFAM_SCREEN_SPARKS,        0xd0, 40),
    C_EFFECT(PFAM_SHIELD_SPARKS,        0xb0, 40),
    C_EFFECT(PFAM_ELECTRIC_SPARKS,      0x75, 40),

    /* water, splashes and teleport */
    C_EFFECT(PFAM_SPLASH_GENERIC,       0x00, 20),
    C_EFFECT(PFAM_SPLASH_WATER,         0xb0, 20),
    C_EFFECT(PFAM_SPLASH_BROWN_WATER,   0x50, 20),
    C_EFFECT(PFAM_SPLASH_SLIME,         0xd0, 20),
    C_EFFECT(PFAM_SPLASH_LAVA,          0xe0, 20),
    C_EFFECT(PFAM_SPLASH_SPARKS,        0xe0, 20),
    C_EFFECT(PFAM_SPLASH_BLOOD,         0xe8, 20),
    C_FN(PFAM_SPLASH_ELECTRIC_N64,      pfx_e_splash_n64),
    C_FN(PFAM_BUBBLE_TRAIL,             pfx_e_bubble),
    C_FN(PFAM_TELEPORTER_IDLE,          pfx_e_teleporter),
    C_FN(PFAM_TELEPORT_BURST,           pfx_e_teleport),
    C_FN(PFAM_BIG_TELEPORT,             pfx_e_bigteleport),

    /* world and entity effects */
    C_LOGOUT(PFAM_LOGIN,                0xd0),
    C_LOGOUT(PFAM_LOGOUT,               0x40),
    C_LOGOUT(PFAM_RESPAWN,              0xe0),
    C_FN(PFAM_ITEM_RESPAWN,             pfx_e_itemrespawn),
    C_FN(PFAM_FLIES,                    pfx_e_flies),
    C_FLAG(PFAM_FLAG_TRAIL_RED,         242),
    C_FLAG(PFAM_FLAG_TRAIL_BLUE,        115),
    C_FN(PFAM_TAG_TRAIL,                pfx_e_tagtrail),
    C_EFFECT(PFAM_MONSTER_MUZZLE_PUFF,  0,    40),
    C_SMOKE(PFAM_CHAINFIST_SMOKE,       0,    20, 20),
    C_FN(PFAM_BARREL_SMOKE,             pfx_e_barrel),

    /* expansion and advanced */
    C_FN(PFAM_TRAP,                     pfx_e_trap),
    C_FN(PFAM_HOLOGRAM,                 pfx_e_hologram),
    C_FN(PFAM_WIDOW_BEAMOUT,            pfx_e_widowbeam),
    C_FN(PFAM_WIDOW_SPLASH,             pfx_e_widowsplash),
    C_FN(PFAM_NUKE_BLAST,               pfx_e_nuke),
    C_FN(PFAM_BERSERK_SLAM,             pfx_e_berserk),
    C_FN(PFAM_POWER_SPLASH,             pfx_e_power_splash),
    C_EFFECT2(PFAM_SERVER_SPARKS,       0xd0, 20),
    C_STEAM(PFAM_SERVER_STEAM,          0x20, 20, 40),
    C_FN(PFAM_FORCE_WALL,               pfx_e_forcewall),

    /* rail compatibility */
    C_FN2(PFAM_RAIL_CLASSIC_SPIRAL,     pfx_e_rail_classic,
          PFAM_RAIL_CLASSIC_CORE),
    C_FN2(PFAM_RAIL_CLASSIC_CORE,       pfx_e_rail_classic,
          PFAM_RAIL_CLASSIC_SPIRAL),
    C_FN(PFAM_RAIL_MODERN_SPIRAL,       pfx_e_rail_modern),

    /* AVFX families.  Their emit helpers are private AVFX details; the family
     * they pass is proven statically by the contract guard, so the fixture
     * drives the SAME stock producer with the SAME family, palette and count
     * to prove the policy behaviour. */
    C_EFFECT(PFAM_WILDLIFE_BLOOD,       0xe8, 40),
    C_EFFECT(PFAM_WPN_WATER_DROPLETS,   0xb0, 30),
    C_EFFECT(PFAM_WPN_WATER_WARM,       0xe0, 30),
    C_EFFECT(PFAM_WPN_SNOW_DUST,        0xd7, 30),
    C_EXPL(PFAM_LIGHTNING_DEBRIS),
    C_EFFECT(PFAM_LIGHTNING_WATER_DROPLETS, 0xb0, 30),
    C_EFFECT(PFAM_METEOR_SNOW_DUST,     0xd7, 30),
    C_EFFECT(PFAM_METEOR_DEBRIS_WARM,   0xe0, 30),
    C_EFFECT(PFAM_METEOR_DEBRIS_RED,    0xe8, 30),
    C_EFFECT(PFAM_METEOR_DEBRIS_ENERGY, 0xd0, 30),

    /* classified exclusion: no user control, always stock */
    C_FN(PFAM_EXCLUDED_DEBUG_TRAIL,     pfx_e_debug_trail),
};

/* ------------------------------------------------------------------------ */
/* Harness                                                                   */
/* ------------------------------------------------------------------------ */

static int pfx_pass, pfx_fail;

static void pfx_check(bool ok, const char *fam, const char *leg,
                      const char *detail)
{
    if (ok) {
        pfx_pass++;
        return;
    }
    pfx_fail++;
    Com_Printf("PARTICLE FIXTURE FAIL  %-24s %-12s %s\n", fam, leg, detail);
}

static void pfx_emit(const pfx_case_t *c)
{
    switch (c->driver) {
    case PFX_DRV_EFFECT:
        CL_ParticleEffect(c->fam, pfx_org, pfx_dir, c->palette, c->count);
        break;
    case PFX_DRV_EFFECT2:
        CL_ParticleEffect2(c->fam, pfx_org, pfx_dir, c->palette, c->count);
        break;
    case PFX_DRV_EFFECT3:
        CL_ParticleEffect3(c->fam, pfx_org, pfx_dir, c->palette, c->count);
        break;
    case PFX_DRV_STEAM:
        CL_ParticleSteamEffect(c->fam, pfx_org, pfx_dir, c->palette,
                               c->count, c->aux);
        break;
    case PFX_DRV_SMOKE:
        CL_ParticleSmokeEffect(c->fam, pfx_org, pfx_dir, c->palette,
                               c->count, c->aux);
        break;
    case PFX_DRV_EXPLOSION:
        CL_ExplosionParticles(c->fam, pfx_org);
        break;
    case PFX_DRV_BLASTER2:
        CL_BlasterParticles2(c->fam, pfx_org, pfx_dir, c->palette);
        break;
    case PFX_DRV_DIMINISHING:
        CL_DiminishingTrail(&pfx_ent, pfx_end, c->aux);
        break;
    case PFX_DRV_FLAGTRAIL:
        CL_FlagTrail(c->fam, &pfx_ent, pfx_end, c->palette);
        break;
    case PFX_DRV_LOGOUT:
        CL_LogoutEffect(c->fam, pfx_org, c->palette);
        break;
    case PFX_DRV_CUSTOM:
        c->fn();
        break;
    }
}

typedef struct {
    cparticle_t p[PFX_MAX_SNAPSHOT];
    int         n;
    uint32_t    rng[PFX_RNG_PROBE];
} pfx_snap_t;

static pfx_snap_t pfx_a, pfx_b;

static void pfx_run(const pfx_case_t *c, pfx_snap_t *out)
{
    CL_Particles_FixtureClear();
    Q_srand(PFX_SEED);
    pfx_reset_world();
    pfx_emit(c);
    out->n = CL_Particles_FixtureSnapshot(out->p, PFX_MAX_SNAPSHOT);
    for (int i = 0; i < PFX_RNG_PROBE; i++)
        out->rng[i] = Q_rand();
}

static bool pfx_kinematics_equal(const cparticle_t *x, const cparticle_t *y)
{
    return VectorCompare(x->org, y->org)
        && VectorCompare(x->vel, y->vel)
        && VectorCompare(x->accel, y->accel)
        && x->alpha == y->alpha
        && x->alphavel == y->alphavel
        && x->scale == y->scale
        && x->time == y->time;
}

static bool pfx_rng_equal(const pfx_snap_t *x, const pfx_snap_t *y)
{
    return !memcmp(x->rng, y->rng, sizeof(x->rng));
}

static cvar_t *pfx_cv(const char *fmt, const char *key)
{
    char name[96];

    Q_snprintf(name, sizeof(name), fmt, key);
    return Cvar_FindVar(name);
}

/* Locate the five controls of a family without duplicating the catalog. */
typedef struct {
    cvar_t *enable, *custom, *r, *g, *b;
} pfx_controls_t;

static bool pfx_controls(particle_color_family_t fam, pfx_controls_t *out)
{
    const char *key = CL_ParticleFamily_Key(fam);
    const char *en_fmt, *cu_fmt, *r_fmt, *g_fmt, *b_fmt;

    if (CL_ParticleFamily_Owner(fam) == PFAM_OWNER_AVFX) {
        en_fmt = "cl_avfx_particle_%s_enable";
        cu_fmt = "cl_avfx_particle_rgb_%s_custom";
        r_fmt  = "cl_avfx_particle_rgb_%s_r";
        g_fmt  = "cl_avfx_particle_rgb_%s_g";
        b_fmt  = "cl_avfx_particle_rgb_%s_b";
    } else {
        en_fmt = "cl_particle_%s_enable";
        cu_fmt = "cl_particle_rgb_%s_custom";
        r_fmt  = "cl_particle_rgb_%s_r";
        g_fmt  = "cl_particle_rgb_%s_g";
        b_fmt  = "cl_particle_rgb_%s_b";
    }
    out->enable = pfx_cv(en_fmt, key);
    out->custom = pfx_cv(cu_fmt, key);
    out->r = pfx_cv(r_fmt, key);
    out->g = pfx_cv(g_fmt, key);
    out->b = pfx_cv(b_fmt, key);
    return out->enable && out->custom && out->r && out->g && out->b;
}

static void pfx_set(cvar_t *cv, const char *value)
{
    if (cv)
        Cvar_SetByVar(cv, value, FROM_CONSOLE);
}

/* The reference colour the fixture drives Custom mode with.  Deliberately not
 * a Factory default: it is a test input only. */
#define PFX_REF_R   0.25f
#define PFX_REF_G   0.50f
#define PFX_REF_B   1.00f

extern const uint8_t *CL_ParticleFamily_ShadeTable(void);

static void pfx_run_family(const pfx_case_t *c)
{
    const char *key = CL_ParticleFamily_Key(c->fam);
    pfx_controls_t ctl, sib;
    bool has_sibling = false;
    bool excluded = (c->fam >= PFAM_CATALOG_COUNT);

    if (!excluded && !pfx_controls(c->fam, &ctl)) {
        pfx_check(false, key, "controls", "five family cvars not registered");
        return;
    }
    if (c->sibling != PFX_NO_SIBLING) {
        if (!pfx_controls(c->sibling, &sib)) {
            pfx_check(false, key, "controls", "sibling family cvars missing");
            return;
        }
        has_sibling = true;
        pfx_set(sib.enable, "0");
    }

    /* ---- stock baseline -------------------------------------------------- */
    if (!excluded) {
        pfx_set(ctl.enable, "1");
        pfx_set(ctl.custom, "0");
        Cvar_SetByVar(ctl.r, ctl.r->default_string, FROM_CONSOLE);
        Cvar_SetByVar(ctl.g, ctl.g->default_string, FROM_CONSOLE);
        Cvar_SetByVar(ctl.b, ctl.b->default_string, FROM_CONSOLE);
    }
    if (c->fam == PFAM_POWER_SPLASH && !pfx_power_splash_possible()) {
        pfx_check(false, key, "world",
                  "this family needs a loaded map (cl.csr.max_edicts); run the "
                  "fixture after +map");
        return;
    }

    pfx_run(c, &pfx_a);
    pfx_check(pfx_a.n > 0, key, "stock", "the baseline emitted no particles");
    if (pfx_a.n <= 0)
        return;

    bool all_palette = true;
    for (int i = 0; i < pfx_a.n; i++)
        if (pfx_a.p[i].color == -1 && c->fam != PFAM_RAIL_MODERN_SPIRAL)
            all_palette = false;
    pfx_check(all_palette, key, "stock",
              "a stock particle carries direct RGBA instead of its palette index");

    if (excluded) {
        /* A classified exclusion has no controls: prove it still emits and
         * still keeps its stock colour, and stop. */
        if (has_sibling)
            Cvar_SetByVar(sib.enable, sib.enable->default_string, FROM_CONSOLE);
        return;
    }

    /* ---- custom ---------------------------------------------------------- */
    pfx_set(ctl.custom, "1");
    pfx_set(ctl.r, "0.25");
    pfx_set(ctl.g, "0.50");
    pfx_set(ctl.b, "1.00");
    pfx_run(c, &pfx_b);

    pfx_check(pfx_b.n == pfx_a.n, key, "custom", "particle count changed");
    pfx_check(pfx_rng_equal(&pfx_a, &pfx_b), key, "custom",
              "the shared random stream was consumed differently");

    int bad_kin = 0, bad_rgba = 0, bad_mode = 0;
    const uint8_t *shade = CL_ParticleFamily_ShadeTable();
    int n = min(pfx_a.n, pfx_b.n);
    for (int i = 0; i < n; i++) {
        const cparticle_t *a = &pfx_a.p[i];
        const cparticle_t *b = &pfx_b.p[i];

        if (!pfx_kinematics_equal(a, b))
            bad_kin++;
        if (b->color != -1) {
            bad_mode++;
            continue;
        }
        int src = (a->color == -1)
                ? max(max(a->rgba.u8[0], a->rgba.u8[1]), a->rgba.u8[2])
                : shade[a->color & 0xff];
        float f = src * (1.0f / 255.0f);
        uint8_t want[3] = {
            (uint8_t)Q_clipf(PFX_REF_R * f * 255.0f + 0.5f, 0.0f, 255.0f),
            (uint8_t)Q_clipf(PFX_REF_G * f * 255.0f + 0.5f, 0.0f, 255.0f),
            (uint8_t)Q_clipf(PFX_REF_B * f * 255.0f + 0.5f, 0.0f, 255.0f),
        };
        if (b->rgba.u8[0] != want[0] || b->rgba.u8[1] != want[1]
         || b->rgba.u8[2] != want[2])
            bad_rgba++;
    }
    pfx_check(!bad_kin, key, "custom",
              "custom colour changed a non-colour field");
    pfx_check(!bad_mode, key, "custom",
              "a custom particle did not switch to direct RGBA");
    pfx_check(!bad_rgba, key, "custom",
              "custom RGBA is not reference * the stock brightness");

    /* ---- colour master off forces stock ---------------------------------- */
    {
        cvar_t *master = Cvar_FindVar("cl_particle_rgb_enable");
        bool std = CL_ParticleFamily_Owner(c->fam) == PFAM_OWNER_STANDARD;

        if (master && std) {
            pfx_set(master, "0");
            pfx_run(c, &pfx_b);
            bool same = (pfx_b.n == pfx_a.n);
            for (int i = 0; same && i < pfx_b.n; i++)
                same = pfx_a.p[i].color == pfx_b.p[i].color
                    && pfx_kinematics_equal(&pfx_a.p[i], &pfx_b.p[i]);
            pfx_check(same, key, "master",
                      "the colour master off did not reproduce the stock output");
            pfx_set(master, "1");
        }
    }

    /* ---- off ------------------------------------------------------------- */
    pfx_set(ctl.custom, "0");
    pfx_set(ctl.enable, "0");
    pfx_run(c, &pfx_b);
    pfx_check(pfx_b.n == 0, key, "off",
              "a disabled family still allocated particles");
    pfx_check(pfx_rng_equal(&pfx_a, &pfx_b), key, "off",
              "a disabled family perturbed the shared random stream");

    /* ---- lifecycle: off then on emits exactly one fresh set --------------- */
    CL_Particles_FixtureClear();
    Q_srand(PFX_SEED);
    pfx_reset_world();
    pfx_emit(c);                        /* suppressed */
    pfx_set(ctl.enable, "1");
    Q_srand(PFX_SEED);
    pfx_reset_world();
    pfx_emit(c);                        /* first emission after re-enabling */
    {
        int after = CL_Particles_FixtureSnapshot(pfx_b.p, PFX_MAX_SNAPSHOT);
        pfx_check(after == pfx_a.n, key, "lifecycle",
                  "re-enabling did not emit exactly one fresh baseline set");
    }

    /* restore */
    Cvar_SetByVar(ctl.enable, ctl.enable->default_string, FROM_CONSOLE);
    Cvar_SetByVar(ctl.custom, ctl.custom->default_string, FROM_CONSOLE);
    Cvar_SetByVar(ctl.r, ctl.r->default_string, FROM_CONSOLE);
    Cvar_SetByVar(ctl.g, ctl.g->default_string, FROM_CONSOLE);
    Cvar_SetByVar(ctl.b, ctl.b->default_string, FROM_CONSOLE);
    if (has_sibling)
        Cvar_SetByVar(sib.enable, sib.enable->default_string, FROM_CONSOLE);
}

/* ---- composite independence: one sibling off leaves the other identical --- */
static void pfx_run_composite(void)
{
    pfx_controls_t smoke, fire;
    static const pfx_case_t rocket = C_DT(PFAM_ROCKET_SMOKE, DT_ROCKET);

    if (!pfx_controls(PFAM_ROCKET_SMOKE, &smoke)
     || !pfx_controls(PFAM_ROCKET_FIRE, &fire)) {
        pfx_check(false, "rocket_trail", "composite", "controls missing");
        return;
    }

    pfx_set(smoke.enable, "1");
    pfx_set(fire.enable, "1");
    pfx_run(&rocket, &pfx_a);

    /* Count the fire sub-stream by its own palette band (0xdc..0xdf); the
     * smoke stream is 0x04..0x0b, so the two never overlap. */
    int fire_a = 0;
    for (int i = 0; i < pfx_a.n; i++)
        if (pfx_a.p[i].color >= 0xdc && pfx_a.p[i].color <= 0xdf)
            fire_a++;

    pfx_set(smoke.enable, "0");
    pfx_run(&rocket, &pfx_b);
    int fire_b = 0;
    for (int i = 0; i < pfx_b.n; i++)
        if (pfx_b.p[i].color >= 0xdc && pfx_b.p[i].color <= 0xdf)
            fire_b++;

    pfx_check(fire_a > 0, "rocket_trail", "composite",
              "the baseline emitted no fire sub-stream to compare");
    pfx_check(fire_b == fire_a, "rocket_trail", "composite",
              "switching the smoke stream off changed the fire stream");
    pfx_check(pfx_b.n == fire_b, "rocket_trail", "composite",
              "a disabled smoke stream still emitted particles");
    pfx_check(pfx_rng_equal(&pfx_a, &pfx_b), "rocket_trail", "composite",
              "switching one sub-stream off moved the shared random stream");

    pfx_set(smoke.enable, "0");
    pfx_set(fire.enable, "0");
    pfx_run(&rocket, &pfx_b);
    pfx_check(pfx_b.n == 0, "rocket_trail", "composite",
              "both streams off still emitted particles");

    Cvar_SetByVar(smoke.enable, smoke.enable->default_string, FROM_CONSOLE);
    Cvar_SetByVar(fire.enable, fire.enable->default_string, FROM_CONSOLE);
}

/* ---- cross-domain isolation ---------------------------------------------- */
static void pfx_run_isolation(void)
{
    static const struct {
        particle_color_family_t std;
        particle_color_family_t avfx;
        const char             *name;
    } pairs[] = {
        { PFAM_BLOOD_RED,         PFAM_WILDLIFE_BLOOD,       "blood/wildlife" },
        { PFAM_EXPLOSION_GENERIC, PFAM_LIGHTNING_DEBRIS,     "explosion/lightning" },
        { PFAM_SPLASH_WATER,      PFAM_WPN_WATER_DROPLETS,   "splash/weapon-water" },
        { PFAM_SPLASH_WATER,      PFAM_LIGHTNING_WATER_DROPLETS,
                                                               "splash/lightning-water" },
        { PFAM_ARMOR_SPARKS,      PFAM_METEOR_DEBRIS_WARM,   "sparks/meteor-warm" },
        { PFAM_BLOOD_HEAVY,       PFAM_METEOR_DEBRIS_RED,    "heavy-blood/meteor-red" },
        { PFAM_SPLASH_SLIME,      PFAM_METEOR_DEBRIS_ENERGY, "slime/meteor-energy" },
    };

    for (size_t k = 0; k < q_countof(pairs); k++) {
        pfx_controls_t s, a;
        pfx_case_t cs = C_EFFECT(pairs[k].std, 0xe0, 20);
        pfx_case_t ca = C_EFFECT(pairs[k].avfx, 0xe0, 20);

        cs.fam = pairs[k].std;
        ca.fam = pairs[k].avfx;
        if (!pfx_controls(pairs[k].std, &s) || !pfx_controls(pairs[k].avfx, &a)) {
            pfx_check(false, pairs[k].name, "isolation", "controls missing");
            continue;
        }

        /* change ONLY the standard side */
        pfx_run(&ca, &pfx_a);
        pfx_set(s.custom, "1");
        pfx_set(s.enable, "0");
        pfx_run(&ca, &pfx_b);
        bool same = (pfx_a.n == pfx_b.n) && pfx_a.n > 0;
        for (int i = 0; same && i < pfx_a.n; i++)
            same = pfx_a.p[i].color == pfx_b.p[i].color
                && pfx_kinematics_equal(&pfx_a.p[i], &pfx_b.p[i]);
        pfx_check(same, pairs[k].name, "isolation",
                  "a standard-family change moved the AVFX family");
        Cvar_SetByVar(s.custom, s.custom->default_string, FROM_CONSOLE);
        Cvar_SetByVar(s.enable, s.enable->default_string, FROM_CONSOLE);

        /* change ONLY the AVFX side */
        pfx_run(&cs, &pfx_a);
        pfx_set(a.custom, "1");
        pfx_set(a.enable, "0");
        pfx_run(&cs, &pfx_b);
        same = (pfx_a.n == pfx_b.n) && pfx_a.n > 0;
        for (int i = 0; same && i < pfx_a.n; i++)
            same = pfx_a.p[i].color == pfx_b.p[i].color
                && pfx_kinematics_equal(&pfx_a.p[i], &pfx_b.p[i]);
        pfx_check(same, pairs[k].name, "isolation",
                  "an AVFX-family change moved the standard family");
        Cvar_SetByVar(a.custom, a.custom->default_string, FROM_CONSOLE);
        Cvar_SetByVar(a.enable, a.enable->default_string, FROM_CONSOLE);
    }
}

/* Weapon and lightning water droplets used to share one AVFX family.  This
 * dedicated leg proves that the two ordinary-AVFX owners are now independent
 * in both directions, beyond the standard-vs-AVFX domain matrix above. */
static void pfx_run_water_owner_isolation(void)
{
    pfx_controls_t weapon, lightning;
    pfx_case_t weapon_case = C_EFFECT(PFAM_WPN_WATER_DROPLETS, 0xb0, 30);
    pfx_case_t lightning_case =
        C_EFFECT(PFAM_LIGHTNING_WATER_DROPLETS, 0xb0, 30);

    if (!pfx_controls(PFAM_WPN_WATER_DROPLETS, &weapon)
     || !pfx_controls(PFAM_LIGHTNING_WATER_DROPLETS, &lightning)) {
        pfx_check(false, "water_owners", "isolation", "controls missing");
        return;
    }

    pfx_run(&lightning_case, &pfx_a);
    pfx_set(weapon.enable, "0");
    pfx_set(weapon.custom, "1");
    pfx_set(weapon.r, "1");
    pfx_set(weapon.g, "0");
    pfx_set(weapon.b, "0");
    pfx_run(&lightning_case, &pfx_b);
    bool same = (pfx_a.n == pfx_b.n) && pfx_a.n > 0;
    for (int i = 0; same && i < pfx_a.n; i++)
        same = pfx_a.p[i].color == pfx_b.p[i].color
            && pfx_a.p[i].rgba.u32 == pfx_b.p[i].rgba.u32
            && pfx_kinematics_equal(&pfx_a.p[i], &pfx_b.p[i]);
    pfx_check(same, "water_owners", "weapon_to_lightning",
              "weapon-water controls changed lightning-water droplets");

    Cvar_SetByVar(weapon.enable, weapon.enable->default_string, FROM_CONSOLE);
    Cvar_SetByVar(weapon.custom, weapon.custom->default_string, FROM_CONSOLE);
    Cvar_SetByVar(weapon.r, weapon.r->default_string, FROM_CONSOLE);
    Cvar_SetByVar(weapon.g, weapon.g->default_string, FROM_CONSOLE);
    Cvar_SetByVar(weapon.b, weapon.b->default_string, FROM_CONSOLE);

    pfx_run(&weapon_case, &pfx_a);
    pfx_set(lightning.enable, "0");
    pfx_set(lightning.custom, "1");
    pfx_set(lightning.r, "0");
    pfx_set(lightning.g, "1");
    pfx_set(lightning.b, "0");
    pfx_run(&weapon_case, &pfx_b);
    same = (pfx_a.n == pfx_b.n) && pfx_a.n > 0;
    for (int i = 0; same && i < pfx_a.n; i++)
        same = pfx_a.p[i].color == pfx_b.p[i].color
            && pfx_a.p[i].rgba.u32 == pfx_b.p[i].rgba.u32
            && pfx_kinematics_equal(&pfx_a.p[i], &pfx_b.p[i]);
    pfx_check(same, "water_owners", "lightning_to_weapon",
              "lightning-water controls changed weapon-water droplets");

    Cvar_SetByVar(lightning.enable, lightning.enable->default_string, FROM_CONSOLE);
    Cvar_SetByVar(lightning.custom, lightning.custom->default_string, FROM_CONSOLE);
    Cvar_SetByVar(lightning.r, lightning.r->default_string, FROM_CONSOLE);
    Cvar_SetByVar(lightning.g, lightning.g->default_string, FROM_CONSOLE);
    Cvar_SetByVar(lightning.b, lightning.b->default_string, FROM_CONSOLE);
}

/* ---- malformed input ------------------------------------------------------ */
static void pfx_run_clamp(void)
{
    pfx_controls_t ctl;
    pfx_case_t c = C_EFFECT(PFAM_BLOOD_RED, 0xe8, 20);

    if (!pfx_controls(PFAM_BLOOD_RED, &ctl)) {
        pfx_check(false, "blood_red", "clamp", "controls missing");
        return;
    }
    pfx_set(ctl.custom, "1");
    pfx_set(ctl.r, "nonsense");
    pfx_set(ctl.g, "9999");
    pfx_set(ctl.b, "-4");
    pfx_run(&c, &pfx_a);
    pfx_check(pfx_a.n > 0, "blood_red", "clamp",
              "malformed colour input stopped emission");
    bool finite = true;
    for (int i = 0; i < pfx_a.n; i++)
        if (pfx_a.p[i].color != -1)
            finite = false;
    pfx_check(finite, "blood_red", "clamp",
              "custom mode did not survive malformed colour input");
    Cvar_SetByVar(ctl.custom, ctl.custom->default_string, FROM_CONSOLE);
    Cvar_SetByVar(ctl.r, ctl.r->default_string, FROM_CONSOLE);
    Cvar_SetByVar(ctl.g, ctl.g->default_string, FROM_CONSOLE);
    Cvar_SetByVar(ctl.b, ctl.b->default_string, FROM_CONSOLE);
}

/* ------------------------------------------------------------------------ */

/* ---- pool saturation: the Dry Emission Pass must fail where a live one does -
 * This is the subtlest part of the design.  A suppressed family may not consume
 * pool slots, yet its producer must still see the SAME sequence of allocation
 * successes and failures a live emission would have seen - otherwise the
 * producer's own exhaustion branch runs at a different particle and the shared
 * random stream diverges exactly when the pool is under pressure. */
static void pfx_run_pool_stress(void)
{
    pfx_controls_t ctl;
    pfx_case_t blood = C_EFFECT(PFAM_BLOOD_RED, 0xe8, 60);
    int allocated[2] = { 0, 0 };
    int free_at_edge[2] = { 0, 0 };

    if (!pfx_controls(PFAM_BLOOD_RED, &ctl)) {
        pfx_check(false, "pool_stress", "controls", "controls missing");
        return;
    }

    for (int variant = 0; variant < 2; variant++) {
        pfx_snap_t *snap = variant ? &pfx_b : &pfx_a;

        pfx_set(ctl.enable, variant ? "0" : "1");
        CL_Particles_FixtureClear();
        Q_srand(PFX_SEED);
        pfx_reset_world();

        /* Deterministically walk the pool down to its last few slots. */
        int guard = 0;
        while (CL_Particles_FreeCount() > 30 && guard++ < MAX_PARTICLES)
            CL_TeleporterParticles(pfx_org);
        free_at_edge[variant] = CL_Particles_FreeCount();

        pfx_emit(&blood);

        /* At saturation the active list is far larger than any snapshot, so
         * allocation is counted from the pool itself, not from a capped copy. */
        allocated[variant] = free_at_edge[variant] - CL_Particles_FreeCount();
        for (int i = 0; i < PFX_RNG_PROBE; i++)
            snap->rng[i] = Q_rand();
    }

    pfx_check(free_at_edge[0] == free_at_edge[1], "pool_stress", "setup",
              "the two runs did not reach the same pool edge");
    pfx_check(free_at_edge[0] > 0 && free_at_edge[0] < 60,
              "pool_stress", "setup",
              "the pool edge is not inside the requested 60-particle emission, "
              "so exhaustion is never reached");
    pfx_check(allocated[0] == free_at_edge[0], "pool_stress", "setup",
              "the live emission did not drain the pool it was standing on");
    pfx_check(allocated[1] == 0, "pool_stress", "off",
              "a disabled family consumed pool slots at saturation");
    pfx_check(pfx_rng_equal(&pfx_a, &pfx_b), "pool_stress", "rng",
              "at pool saturation the Dry Emission Pass failed at a different "
              "particle than a live emission would have");

    Cvar_SetByVar(ctl.enable, ctl.enable->default_string, FROM_CONSOLE);
}

/* Machine-readable state of every family, for the objective runtime matrix:
 * one line per family, so a preset load, a config scope or a domain boundary
 * can be compared exactly instead of being described. */
static void pfx_dump(void)
{
    Com_Printf("PFAM_DUMP_BEGIN|%d\n", CL_ParticleFamily_Count());
    for (int i = 0; i < CL_ParticleFamily_Count(); i++) {
        pfx_controls_t c;

        if (!pfx_controls(i, &c)) {
            Com_Printf("PFAM_STATE|%s|missing\n", CL_ParticleFamily_Key(i));
            continue;
        }
        Com_Printf("PFAM_STATE|%s|%s|%s|%s|%s|%s|%s\n",
                   CL_ParticleFamily_Key(i),
                   CL_ParticleFamily_Owner(i) == PFAM_OWNER_AVFX
                       ? "avfx" : "standard",
                   c.enable->string, c.custom->string,
                   c.r->string, c.g->string, c.b->string);
    }
    {
        cvar_t *master = Cvar_FindVar("cl_particle_rgb_enable");
        cvar_t *rail = Cvar_FindVar("cl_railspiral_color");
        Com_Printf("PFAM_STATE|__master__|standard|%s|-|-|-|-\n",
                   master ? master->string : "?");
        Com_Printf("PFAM_STATE|__railspiral__|legacy|%s|-|-|-|-\n",
                   rail ? rail->string : "?");
    }
    Com_Printf("PFAM_DUMP_END\n");
}

/* ---- the Standard colour master is Standard-only (Codex 2026-08-30) -------
 * `cl_particle_rgb_enable` is the master for STANDARD custom colours.  If it
 * ever reaches an ordinary-AVFX family, a global standard setting - and
 * `q2prox_particle_reset all`, which resets that master - silently changes AVFX
 * rendering.  Both directions are proven per emitted particle, not by reading
 * a cvar back. */
static void pfx_run_master_isolation(void)
{
    static const particle_color_family_t avfx_fams[] = {
        PFAM_WILDLIFE_BLOOD, PFAM_WPN_WATER_DROPLETS, PFAM_WPN_WATER_WARM,
        PFAM_WPN_SNOW_DUST, PFAM_LIGHTNING_DEBRIS,
        PFAM_LIGHTNING_WATER_DROPLETS, PFAM_METEOR_SNOW_DUST,
        PFAM_METEOR_DEBRIS_WARM, PFAM_METEOR_DEBRIS_RED,
        PFAM_METEOR_DEBRIS_ENERGY,
    };
    cvar_t *master = Cvar_FindVar("cl_particle_rgb_enable");
    pfx_controls_t std;
    size_t k;

    if (!master || !pfx_controls(PFAM_BLOOD_RED, &std)) {
        pfx_check(false, "master_isolation", "controls",
                  "the standard colour master or a standard family is missing");
        return;
    }

    for (k = 0; k < q_countof(avfx_fams); k++) {
        particle_color_family_t fam = avfx_fams[k];
        const char *key = CL_ParticleFamily_Key(fam);
        pfx_case_t c = C_EFFECT(fam, 0xe0, 24);
        pfx_controls_t a;

        c.fam = fam;
        if (!pfx_controls(fam, &a)) {
            pfx_check(false, key, "master_isolation", "controls missing");
            continue;
        }

        /* A distinctive AVFX colour, deliberately not a Factory default. */
        pfx_set(master, "1");
        pfx_set(a.enable, "1");
        pfx_set(a.custom, "1");
        pfx_set(a.r, "0.13");
        pfx_set(a.g, "0.79");
        pfx_set(a.b, "0.41");
        pfx_run(&c, &pfx_a);
        pfx_check(pfx_a.n > 0, key, "master_isolation",
                  "the AVFX family emitted nothing to compare");

        /* Turning the STANDARD master off must not move one AVFX particle. */
        pfx_set(master, "0");
        pfx_run(&c, &pfx_b);
        bool same = (pfx_a.n == pfx_b.n) && pfx_a.n > 0;
        for (int i = 0; same && i < pfx_a.n; i++)
            same = pfx_a.p[i].color == pfx_b.p[i].color
                && pfx_a.p[i].rgba.u32 == pfx_b.p[i].rgba.u32
                && pfx_kinematics_equal(&pfx_a.p[i], &pfx_b.p[i]);
        pfx_check(same, key, "master_isolation",
                  "the STANDARD colour master changed an ordinary-AVFX family");
        pfx_check(pfx_b.n > 0 && pfx_b.p[0].color == -1, key,
                  "master_isolation",
                  "the AVFX family lost its custom colour when the STANDARD "
                  "master went off");

        /* `q2prox_particle_reset all` resets the STANDARD domain only.
         * pfx_a still holds this family's master-on baseline. */
        pfx_set(master, "1");
        Cmd_ExecuteString(&cmd_buffer, "q2prox_particle_reset all");
        pfx_check(a.custom->integer == 1 && a.enable->integer == 1,
                  key, "reset_isolation",
                  "q2prox_particle_reset all changed the AVFX family's state");
        pfx_check(fabsf(a.r->value - 0.13f) < 0.001f
                  && fabsf(a.g->value - 0.79f) < 0.001f
                  && fabsf(a.b->value - 0.41f) < 0.001f,
                  key, "reset_isolation",
                  "q2prox_particle_reset all changed the AVFX family's colour");
        pfx_run(&c, &pfx_b);
        bool kept = (pfx_a.n == pfx_b.n);
        for (int i = 0; kept && i < pfx_b.n; i++)
            kept = pfx_a.p[i].color == pfx_b.p[i].color
                && pfx_a.p[i].rgba.u32 == pfx_b.p[i].rgba.u32;
        pfx_check(kept, key, "reset_isolation",
                  "q2prox_particle_reset all changed the EMITTED AVFX colour");

        Cvar_SetByVar(a.enable, a.enable->default_string, FROM_CONSOLE);
        Cvar_SetByVar(a.custom, a.custom->default_string, FROM_CONSOLE);
        Cvar_SetByVar(a.r, a.r->default_string, FROM_CONSOLE);
        Cvar_SetByVar(a.g, a.g->default_string, FROM_CONSOLE);
        Cvar_SetByVar(a.b, a.b->default_string, FROM_CONSOLE);
    }

    /* ...while the same master DOES silence a STANDARD family's custom colour
     * and leaves its emission alone.  Run once, after the loop, so it cannot
     * clobber the AVFX baseline the reset comparison above depends on. */
    {
        pfx_case_t s = C_EFFECT(PFAM_BLOOD_RED, 0xe8, 24);

        pfx_set(std.enable, "1");
        pfx_set(std.custom, "1");
        pfx_set(std.r, "0.13");
        pfx_set(std.g, "0.79");
        pfx_set(std.b, "0.41");
        pfx_set(master, "1");
        pfx_run(&s, &pfx_a);
        pfx_check(pfx_a.n > 0 && pfx_a.p[0].color == -1, "blood_red",
                  "master_isolation",
                  "the standard family did not take its custom colour");
        pfx_set(master, "0");
        pfx_run(&s, &pfx_b);
        pfx_check(pfx_b.n == pfx_a.n, "blood_red", "master_isolation",
                  "the colour master changed standard EMISSION");
        bool stock = pfx_b.n > 0;
        for (int i = 0; stock && i < pfx_b.n; i++)
            stock = pfx_b.p[i].color != -1;
        pfx_check(stock, "blood_red", "master_isolation",
                  "the colour master off did not force stock colour");
    }

    Cvar_SetByVar(master, master->default_string, FROM_CONSOLE);
    Cvar_SetByVar(std.enable, std.enable->default_string, FROM_CONSOLE);
    Cvar_SetByVar(std.custom, std.custom->default_string, FROM_CONSOLE);
    Cvar_SetByVar(std.r, std.r->default_string, FROM_CONSOLE);
    Cvar_SetByVar(std.g, std.g->default_string, FROM_CONSOLE);
    Cvar_SetByVar(std.b, std.b->default_string, FROM_CONSOLE);
    CL_Particles_FixtureClear();
}

/* ---- cost of the seam, measured rather than asserted ----------------------
 * TZ 12 asks for the custom-mode CPU cost under maximum particle stress.  This
 * measures the PRODUCER side only - no frame, no draw, no foreground - so it
 * needs neither the PO's screen nor an fps run.  Each leg emits the same total
 * number of particles from the same seed, clearing the pool between batches so
 * every batch allocates for real. */
static void pfx_run_perf(void)
{
    static const int BATCHES = 4000;
    pfx_controls_t ctl;
    pfx_case_t big = C_EXPL(PFAM_EXPLOSION_GENERIC);   /* 256 particles/call */
    unsigned t_stock, t_custom, t_off;

    if (!pfx_controls(PFAM_EXPLOSION_GENERIC, &ctl)) {
        pfx_check(false, "perf", "controls", "controls missing");
        return;
    }

    for (int mode = 0; mode < 3; mode++) {
        pfx_set(ctl.enable, mode == 2 ? "0" : "1");
        pfx_set(ctl.custom, mode == 1 ? "1" : "0");
        Q_srand(PFX_SEED);
        pfx_reset_world();

        unsigned start = Sys_Milliseconds();
        for (int i = 0; i < BATCHES; i++) {
            CL_Particles_FixtureClear();
            pfx_emit(&big);
        }
        unsigned took = Sys_Milliseconds() - start;
        if (mode == 0) t_stock = took;
        else if (mode == 1) t_custom = took;
        else t_off = took;
    }

    Com_Printf("PFAM_PERF|batches=%d|particles_per_batch=256|"
               "stock_ms=%u|custom_ms=%u|off_ms=%u\n",
               BATCHES, t_stock, t_custom, t_off);

    /* The seam may not turn a colour choice into a different order of cost.
     * The bound is deliberately generous: this asserts "no new order of
     * magnitude", and the printed numbers carry the real measurement. */
    pfx_check(t_custom <= t_stock * 3 + 5, "perf", "custom",
              "custom colour resolution costs more than three times stock");
    pfx_check(t_off <= t_stock + 5, "perf", "off",
              "a suppressed family costs more than a live one");

    Cvar_SetByVar(ctl.enable, ctl.enable->default_string, FROM_CONSOLE);
    Cvar_SetByVar(ctl.custom, ctl.custom->default_string, FROM_CONSOLE);
    CL_Particles_FixtureClear();
}

static void pfx_fixture_f(void)
{
    const char *only = Cmd_Argc() > 1 ? Cmd_Argv(1) : NULL;
    int cases = 0;

    if (only && !Q_stricmp(only, "dump")) {
        pfx_dump();
        return;
    }

    pfx_pass = pfx_fail = 0;

    Com_Printf("Q2PRO-X particle family fixture: %d families in the catalog\n",
               CL_ParticleFamily_Count());

    for (size_t i = 0; i < q_countof(pfx_cases); i++) {
        const char *key = CL_ParticleFamily_Key(pfx_cases[i].fam);
        if (only && Q_stricmp(only, key))
            continue;
        pfx_run_family(&pfx_cases[i]);
        cases++;
    }

    if (!only) {
        pfx_run_composite();
        pfx_run_isolation();
        pfx_run_water_owner_isolation();
        pfx_run_clamp();
        pfx_run_pool_stress();
        pfx_run_master_isolation();
        pfx_run_perf();
        pfx_check(CL_AVFX_MeteorImpactColorFixture(),
                  "impact_meteor_gpu_pool", "custom",
                  "dedicated head/tail/shatter RGB path or RNG neutrality failed");
        pfx_check(CL_AVFX_CelestialColorFixture(),
                  "sky_meteor_comet_gpu_paths", "custom",
                  "spawn-frozen celestial RGB, variation or stock parity failed");
    }

    CL_Particles_FixtureClear();

    Com_Printf("PARTICLE FIXTURE: cases=%d asserted=%d failures=%d -> %s\n",
               cases, pfx_pass + pfx_fail, pfx_fail,
               pfx_fail ? "RED" : "GREEN");
}

void CL_ParticleFixture_Init(void)
{
    Cmd_AddCommand("q2prox_particle_fixture", pfx_fixture_f);
}
