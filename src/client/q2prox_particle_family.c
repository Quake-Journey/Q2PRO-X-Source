/*
 * Q2PRO-X 1.6 — Particle Family Policy Module (SPRGB-1).
 *
 * See q2prox_particle_family.h for the contract and
 * doc/manifests/Q2PROX_PARTICLE_COVERAGE_MANIFEST.md for the catalog.
 */

#include "client.h"
#include "q2prox_particle_family.h"

/* max(r,g,b) of every entry of the canonical stock palette. */
#include "q2prox_particle_shade.inc"

/* ------------------------------------------------------------------------ */
/* Catalog                                                                   */
/* ------------------------------------------------------------------------ */

typedef struct {
    const char             *key;
    particle_color_owner_t  owner;
    const char             *page;
    const char             *cv_enable;
    const char             *cv_custom;
    const char             *cv_r;
    const char             *cv_g;
    const char             *cv_b;
    float                   def[3];
    const char             *name_en;
    const char             *name_ru;
} pfam_desc_t;

static const pfam_desc_t pfam_desc[PFAM_CATALOG_COUNT] = {
#define PFAM(e, key, owner, page, cv_en, cv_cu, cv_r, cv_g, cv_b, dr, dg, db, \
             name_en, name_ru)                                                \
    [e] = { key, owner, page, cv_en, cv_cu, cv_r, cv_g, cv_b,                 \
            { dr, dg, db }, name_en, name_ru },
#include "q2prox_particle_families.inc"
#undef PFAM
};

typedef struct {
    cvar_t *enable;
    cvar_t *custom;
    cvar_t *r;
    cvar_t *g;
    cvar_t *b;
    bool    warned;         /* one warning per family, never per frame */
} pfam_cvars_t;

static pfam_cvars_t  pfam_cv[PFAM_CATALOG_COUNT];
static cvar_t       *pfam_rgb_master;       /* cl_particle_rgb_enable */
static bool          pfam_initialized;

/* ------------------------------------------------------------------------ */
/* Policy resolution                                                         */
/* ------------------------------------------------------------------------ */

/* A configured channel that is not a finite number in [0,1] falls back to the
 * family's stock reference and warns ONCE for that family. */
static float pfam_channel(particle_color_family_t fam, const cvar_t *cv,
                          float fallback)
{
    float v = cv ? cv->value : fallback;

    if (!isfinite(v) || v < 0.0f || v > 1.0f) {
        if (!pfam_cv[fam].warned) {
            pfam_cv[fam].warned = true;
            Com_WPrintf("Q2PRO-X particles: \"%s\" is not a number in "
                        "0.00..1.00; using the stock value %.2f for the \"%s\" "
                        "family.\n",
                        cv ? cv->name : "(unregistered)", fallback,
                        pfam_desc[fam].key);
        }
        if (!isfinite(v))
            return fallback;
        return Q_clipf(v, 0.0f, 1.0f);
    }
    return v;
}

particle_family_policy_t CL_ParticleFamily_Resolve(particle_color_family_t fam)
{
    particle_family_policy_t out;

    /* A family outside the catalog is classified but has no user control: it
     * always emits its stock colour.  PFAM_EXCLUDED_DEBUG_TRAIL lands here. */
    if ((unsigned)fam >= PFAM_CATALOG_COUNT) {
        out.emit = true;
        out.custom = false;
        out.reference[0] = out.reference[1] = out.reference[2] = 1.0f;
        return out;
    }

    const pfam_desc_t *d = &pfam_desc[fam];
    const pfam_cvars_t *c = &pfam_cv[fam];

    out.emit = c->enable ? (c->enable->integer != 0) : true;

    /* `cl_particle_rgb_enable` is the STANDARD colour master and nothing else.
     * Letting it reach an ordinary-AVFX family would make a global standard
     * setting - and `q2prox_particle_reset all`, which resets it - change AVFX
     * rendering, which is exactly the ownership boundary this task exists to
     * draw.  An AVFX family's custom colour depends only on its own local
     * Custom control; there is deliberately no AVFX master. */
    bool master_ok = (d->owner != PFAM_OWNER_STANDARD)
                  || (pfam_rgb_master && pfam_rgb_master->integer);
    out.custom = out.emit && master_ok
              && c->custom && c->custom->integer;
    out.reference[0] = pfam_channel(fam, c->r, d->def[0]);
    out.reference[1] = pfam_channel(fam, c->g, d->def[1]);
    out.reference[2] = pfam_channel(fam, c->b, d->def[2]);
    return out;
}

/* ------------------------------------------------------------------------ */
/* Emission scope                                                            */
/* ------------------------------------------------------------------------ */

static particle_family_policy_t pfam_slot[2];
static int                      pfam_slot_used;      /* how many are resolved */
static int                      pfam_active;         /* 0 or 1                */
static bool                     pfam_scope_open;
static int                      pfam_dry_taken;      /* dry allocs this scope */
static cparticle_t              pfam_dry_particle;
static bool                     pfam_scope_warned;

void CL_ParticleFamily_Begin(particle_color_family_t fam)
{
    pfam_slot[0] = CL_ParticleFamily_Resolve(fam);
    pfam_slot_used = 1;
    pfam_active = 0;
    pfam_scope_open = true;
    pfam_dry_taken = 0;
}

void CL_ParticleFamily_BeginPair(particle_color_family_t a,
                                 particle_color_family_t b)
{
    pfam_slot[0] = CL_ParticleFamily_Resolve(a);
    pfam_slot[1] = CL_ParticleFamily_Resolve(b);
    pfam_slot_used = 2;
    pfam_active = 0;
    pfam_scope_open = true;
    pfam_dry_taken = 0;
}

void CL_ParticleFamily_Use(int slot)
{
    if (slot >= 0 && slot < pfam_slot_used)
        pfam_active = slot;
}

void CL_ParticleFamily_End(void)
{
    pfam_scope_open = false;
    pfam_slot_used = 0;
    pfam_active = 0;
    pfam_dry_taken = 0;
}

bool CL_ParticleFamily_ScopeEmits(void)
{
    if (!pfam_scope_open) {
        /* Every stock allocation site is inside a producer that opens a scope.
         * If this ever fires, a callsite escaped classification: report it once
         * and behave exactly like the engine without SPRGB-1. */
        if (!pfam_scope_warned) {
            pfam_scope_warned = true;
            Com_WPrintf("Q2PRO-X particles: a particle was allocated outside "
                        "any family scope; it keeps its stock colour.\n");
        }
        return true;
    }
    return pfam_slot[pfam_active].emit;
}

cparticle_t *CL_ParticleFamily_DryAlloc(void)
{
    /* Succeed exactly while a live emission would still have had a free slot:
     * the real allocator has already decremented the free count for every
     * particle an ENABLED sibling family took in this same composite emission,
     * and pfam_dry_taken accounts for the ones this family would have taken. */
    if (CL_Particles_FreeCount() <= pfam_dry_taken)
        return NULL;
    pfam_dry_taken++;

    memset(&pfam_dry_particle, 0, sizeof(pfam_dry_particle));
    pfam_dry_particle.scale = 1.0f;
    return &pfam_dry_particle;
}

/* ------------------------------------------------------------------------ */
/* Colour seam                                                               */
/* ------------------------------------------------------------------------ */

static void pfam_apply_custom(cparticle_t *p, float shade, uint8_t alpha)
{
    const particle_family_policy_t *pol = &pfam_slot[pfam_active];

    p->color = -1;
    for (int i = 0; i < 3; i++) {
        float v = pol->reference[i] * shade * 255.0f + 0.5f;
        p->rgba.u8[i] = (uint8_t)Q_clipf(v, 0.0f, 255.0f);
    }
    p->rgba.u8[3] = alpha;
}

void CL_ParticleFamily_SetColor(cparticle_t *p, int palette)
{
    if (pfam_scope_open && pfam_slot[pfam_active].custom) {
        int index = palette & 0xff;
        /* Palette entry 255 is the only transparent one; keep that. */
        pfam_apply_custom(p,
                          q2prox_particle_stock_shade[index] * (1.0f / 255.0f),
                          index == 255 ? 0 : 255);
        return;
    }
    p->color = palette;
}

void CL_ParticleFamily_SetColorRGBA(cparticle_t *p, color_t rgba)
{
    if (pfam_scope_open && pfam_slot[pfam_active].custom) {
        uint8_t m = rgba.u8[0];
        if (rgba.u8[1] > m) m = rgba.u8[1];
        if (rgba.u8[2] > m) m = rgba.u8[2];
        pfam_apply_custom(p, m * (1.0f / 255.0f), rgba.u8[3]);
        return;
    }
    p->color = -1;
    p->rgba = rgba;
}

/* ------------------------------------------------------------------------ */
/* Introspection                                                             */
/* ------------------------------------------------------------------------ */

int CL_ParticleFamily_Count(void)
{
    return PFAM_CATALOG_COUNT;
}

/* Fixture-only: the same brightness table the colour seam uses, so a test can
 * predict the exact custom RGBA instead of re-deriving it from a copy. */
const uint8_t *CL_ParticleFamily_ShadeTable(void)
{
    return q2prox_particle_stock_shade;
}

const char *CL_ParticleFamily_Key(particle_color_family_t fam)
{
    if ((unsigned)fam >= PFAM_CATALOG_COUNT)
        return "excluded";
    return pfam_desc[fam].key;
}

particle_color_owner_t CL_ParticleFamily_Owner(particle_color_family_t fam)
{
    if ((unsigned)fam >= PFAM_CATALOG_COUNT)
        return PFAM_OWNER_EXCLUDED;
    return pfam_desc[fam].owner;
}

/* ------------------------------------------------------------------------ */
/* Modern rail spiral colour bridge                                          */
/*                                                                           */
/* `cl_railspiral_color` stays the ONE authoritative stored value.  The three  */
/* family sliders are a second VIEW of it: a change on either side is mirrored */
/* to the other, so there are never two competing colours.                     */
/* ------------------------------------------------------------------------ */

static cvar_t *pfam_rail_legacy;
static bool    pfam_rail_bridging;

static void pfam_rail_push_to_legacy(void)
{
    const pfam_cvars_t *c = &pfam_cv[PFAM_RAIL_MODERN_SPIRAL];
    char buf[16];

    if (!pfam_rail_legacy)
        pfam_rail_legacy = Cvar_FindVar("cl_railspiral_color");
    if (!pfam_rail_legacy || !c->r || !c->g || !c->b)
        return;
    if (pfam_rail_bridging)
        return;

    pfam_rail_bridging = true;
    Q_snprintf(buf, sizeof(buf), "#%02x%02x%02x",
               (unsigned)Q_clip((int)(Q_clipf(c->r->value, 0.0f, 1.0f) * 255.0f + 0.5f), 0, 255),
               (unsigned)Q_clip((int)(Q_clipf(c->g->value, 0.0f, 1.0f) * 255.0f + 0.5f), 0, 255),
               (unsigned)Q_clip((int)(Q_clipf(c->b->value, 0.0f, 1.0f) * 255.0f + 0.5f), 0, 255));
    /* FROM_CONSOLE so the legacy cvar is marked modified and archived, and so
     * its own changed callback re-parses the beam colour immediately. */
    Cvar_SetByVar(pfam_rail_legacy, buf, FROM_CONSOLE);
    pfam_rail_bridging = false;
}

static void pfam_rail_slider_changed(cvar_t *self)
{
    (void)self;
    pfam_rail_push_to_legacy();
}

void CL_ParticleFamily_RailSpiralLegacyChanged(const color_t *parsed)
{
    const pfam_cvars_t *c = &pfam_cv[PFAM_RAIL_MODERN_SPIRAL];
    char buf[16];

    if (!parsed || !c->r || !c->g || !c->b)
        return;
    if (pfam_rail_bridging)
        return;

    pfam_rail_bridging = true;
    for (int i = 0; i < 3; i++) {
        cvar_t *cv = (i == 0) ? c->r : (i == 1) ? c->g : c->b;
        Q_snprintf(buf, sizeof(buf), "%.2f", parsed->u8[i] * (1.0f / 255.0f));
        /* FROM_CODE: mirroring the authoritative value must not re-enter the
         * slider callbacks and must not mark the view as a user edit. */
        Cvar_SetByVar(cv, buf, FROM_CODE);
    }
    pfam_rail_bridging = false;
}

/* ------------------------------------------------------------------------ */
/* Reset command                                                             */
/* ------------------------------------------------------------------------ */

static void pfam_reset_one(particle_color_family_t fam, bool colour_only)
{
    const pfam_cvars_t *c = &pfam_cv[fam];

    if (!colour_only && c->enable)
        Cvar_SetByVar(c->enable, c->enable->default_string, FROM_CODE);
    if (c->custom)
        Cvar_SetByVar(c->custom, c->custom->default_string, FROM_CODE);
    if (c->r)
        Cvar_SetByVar(c->r, c->r->default_string, FROM_CODE);
    if (c->g)
        Cvar_SetByVar(c->g, c->g->default_string, FROM_CODE);
    if (c->b)
        Cvar_SetByVar(c->b, c->b->default_string, FROM_CODE);

    /* The modern rail spiral colour is one value with two views; a reset of the
     * view must move the authoritative value with it. */
    if (fam == PFAM_RAIL_MODERN_SPIRAL)
        pfam_rail_push_to_legacy();
}

static int pfam_find(const char *key)
{
    for (int i = 0; i < PFAM_CATALOG_COUNT; i++)
        if (!Q_stricmp(pfam_desc[i].key, key))
            return i;
    return -1;
}

static void pfam_reset_usage(void)
{
    Com_Printf("Usage:\n"
               "  q2prox_particle_reset all\n"
               "  q2prox_particle_reset page <page>\n"
               "  q2prox_particle_reset family <family>\n"
               "  q2prox_particle_reset avfx <family>\n"
               "  q2prox_particle_reset color family <family>\n"
               "  q2prox_particle_reset color avfx <family>\n");
}

static void pfam_reset_f(void)
{
    const char *what = Cmd_Argc() > 1 ? Cmd_Argv(1) : "";
    int n = 0;

    if (!Q_stricmp(what, "all")) {
        CL_Q2ProxCfgArmTrustedReset();
        if (pfam_rgb_master)
            Cvar_SetByVar(pfam_rgb_master, pfam_rgb_master->default_string,
                          FROM_CODE);
        for (int i = 0; i < PFAM_CATALOG_COUNT; i++) {
            if (pfam_desc[i].owner != PFAM_OWNER_STANDARD)
                continue;
            pfam_reset_one(i, false);
            n++;
        }
        Com_Printf("Q2PRO-X particles: %d standard families reset.\n", n);
        return;
    }

    if (!Q_stricmp(what, "page")) {
        const char *page = Cmd_Argv(2);
        if (!*page) { pfam_reset_usage(); return; }
        CL_Q2ProxCfgArmTrustedReset();
        for (int i = 0; i < PFAM_CATALOG_COUNT; i++) {
            if (pfam_desc[i].owner != PFAM_OWNER_STANDARD)
                continue;
            if (Q_stricmp(pfam_desc[i].page, page))
                continue;
            pfam_reset_one(i, false);
            n++;
        }
        if (!n)
            Com_Printf("Q2PRO-X particles: no such page \"%s\".\n", page);
        else
            Com_Printf("Q2PRO-X particles: %d families on page \"%s\" reset.\n",
                       n, page);
        return;
    }

    bool colour_only = !Q_stricmp(what, "color") || !Q_stricmp(what, "colour");
    const char *scope = colour_only ? Cmd_Argv(2) : what;
    const char *key = colour_only ? Cmd_Argv(3) : Cmd_Argv(2);

    if ((Q_stricmp(scope, "family") && Q_stricmp(scope, "avfx")) || !*key) {
        pfam_reset_usage();
        return;
    }

    int fam = pfam_find(key);
    if (fam < 0) {
        Com_Printf("Q2PRO-X particles: no such family \"%s\".\n", key);
        return;
    }

    particle_color_owner_t want = !Q_stricmp(scope, "avfx")
                                ? PFAM_OWNER_AVFX : PFAM_OWNER_STANDARD;
    if (pfam_desc[fam].owner != want) {
        Com_Printf("Q2PRO-X particles: family \"%s\" is not in the \"%s\" "
                   "domain.\n", key, scope);
        return;
    }

    pfam_reset_one(fam, colour_only);
    Com_Printf("Q2PRO-X particles: family \"%s\" %s reset.\n",
               key, colour_only ? "colour" : "settings");
}

/* ------------------------------------------------------------------------ */
/* Init                                                                      */
/* ------------------------------------------------------------------------ */

#define PFAM_STANDARD_FLAGS  (CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL)
#define PFAM_AVFX_FLAGS      (CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL)

void CL_ParticleFamily_Init(void)
{
    char buf[16];

    if (pfam_initialized)
        return;
    pfam_initialized = true;

    pfam_rgb_master = Cvar_Get("cl_particle_rgb_enable", "1",
                               PFAM_STANDARD_FLAGS);

    for (int i = 0; i < PFAM_CATALOG_COUNT; i++) {
        const pfam_desc_t *d = &pfam_desc[i];
        int flags = (d->owner == PFAM_OWNER_AVFX) ? PFAM_AVFX_FLAGS
                                                  : PFAM_STANDARD_FLAGS;
        pfam_cvars_t *c = &pfam_cv[i];

        c->enable = Cvar_Get(d->cv_enable, "1", flags);
        c->custom = Cvar_Get(d->cv_custom, "0", flags);
        Q_snprintf(buf, sizeof(buf), "%.2f", d->def[0]);
        c->r = Cvar_Get(d->cv_r, buf, flags);
        Q_snprintf(buf, sizeof(buf), "%.2f", d->def[1]);
        c->g = Cvar_Get(d->cv_g, buf, flags);
        Q_snprintf(buf, sizeof(buf), "%.2f", d->def[2]);
        c->b = Cvar_Get(d->cv_b, buf, flags);
    }

    Cmd_AddCommand("q2prox_particle_reset", pfam_reset_f);
    CL_ParticleFixture_Init();

    /* Rail bridge.  `cl_railspiral_color` is the ONE authoritative stored
     * value; the three sliders are a second view of it and the two are kept
     * equal after every change on either side.  tent.c registers the legacy
     * cvar right after this function and calls its changed handler once, which
     * adopts the stored colour into the sliders; if it somehow already exists
     * (an early `+set`), adopt it here instead so startup is deterministic. */
    pfam_cv[PFAM_RAIL_MODERN_SPIRAL].r->changed = pfam_rail_slider_changed;
    pfam_cv[PFAM_RAIL_MODERN_SPIRAL].g->changed = pfam_rail_slider_changed;
    pfam_cv[PFAM_RAIL_MODERN_SPIRAL].b->changed = pfam_rail_slider_changed;

    pfam_rail_legacy = Cvar_FindVar("cl_railspiral_color");
    if (pfam_rail_legacy) {
        color_t parsed;
        if (SCR_ParseColor(pfam_rail_legacy->string, &parsed))
            CL_ParticleFamily_RailSpiralLegacyChanged(&parsed);
    }
}
