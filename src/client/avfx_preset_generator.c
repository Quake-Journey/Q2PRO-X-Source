/*
 * Q2PRO-X 1.5 — AVFX Preset Generator (engine adapter).
 *
 * See avfx_preset_generator.h for the contract and
 * avfx_preset_generator_core.c for the pure planner.
 *
 * Ownership seam (TZ §5): the generator enumerates preset-owned cvars through
 * the SAME collector the custom-preset writer uses
 * (CL_AVFX_PresetOwnedCollect -> avfx_preset_collect_cvars_ in avfx.c).  It
 * never carries its own name list; the only generator-side addition is the
 * §6 exclusion predicate (APG_GeneratorExcludedName), which both this
 * adapter and the catalog build apply.
 *
 * Transaction (§5/§11): everything is validated BEFORE the first write; the
 * apply loop is one synchronous pass inside the command handler, so rendering
 * can never observe a half-applied plan.  Post-apply the adapter verifies
 * every planned value read back exactly; an unexpected mismatch restores the
 * captured pre-apply values and reports failure.
 */

#include "client.h"
#include "avfx.h"
#include "avfx_preset_generator.h"
#include "avfx_preset_generator_core.h"
#include "online_music.h"
#include "common/q2prox_session_only.h"

/* --------------------------------------------------------------- state -- */

static cvar_t *cl_avfxgen_quality;   /* 0..5, default 2 = Balanced (§3.1) */
static cvar_t *cl_avfxgen_profile;   /* 0=Random 1=Off 2..6 (§3.2) */
static cvar_t *cl_avfxgen_air;       /* 0=Random 1=Off 2..4 (§3.3) */
/* Full Chaos and broad-family preferences default to their first state;
 * coverage and the two final surface policies declare their own defaults. */
static cvar_t *cl_avfxgen_chaos;     /* 0=Full (default) 1=Reasonable */
static cvar_t *cl_avfxgen_coverage;  /* 0=Random 1=Full coverage (default) */
static cvar_t *cl_avfxgen_sky;       /* 0=Random .. 8=Mystic */
static cvar_t *cl_avfxgen_celestial; /* sparse: bodies only, old IDs retained */
static cvar_t *cl_avfxgen_traffic;   /* meteors and ships; 0=Random */
static cvar_t *cl_avfxgen_atmosphere;/* 0=Random .. 6=All compatible */
static cvar_t *cl_avfxgen_objects;
static cvar_t *cl_avfxgen_surfaces;  /* 0=Random .. 6=All compatible */
static cvar_t *cl_avfxgen_water;     /* 0=Random .. 4=Water and puddles */
static cvar_t *cl_avfxgen_materials; /* 0=Random 1=Always(default) 2=Off */
static cvar_t *cl_avfxgen_wildlife;  /* 0=Random 1=Always(default) 2=Off */

static int apg_pref(const cvar_t *cv, int count)
{
    int v = cv ? cv->integer : 0;
    return (v < 0 || v >= count) ? 0 : v;
}

static int apg_celestial_pref(const cvar_t *cv)
{
    int v = cv ? cv->integer : APG_CEL_RANDOM;
    switch (v) {
    case APG_CEL_RANDOM: case APG_CEL_OFF: case APG_CEL_SUN:
    case APG_CEL_PLANETS: case APG_CEL_BLACKHOLE:
    case APG_CEL_ALL:
        return v;
    default:
        return APG_CEL_RANDOM;
    }
}

static bool     apg_have_last;
static uint64_t apg_last_seed;
static uint64_t apg_last_hash;
static unsigned apg_seed_counter;

/* Transaction counters: the in-binary fixture asserts exactly-once
 * semantics per successful generation (arm / reset / music stop). */
static int apg_stat_arms;
static int apg_stat_resets;
static int apg_stat_music_stops;

/* ------------------------------------------------------------- helpers -- */

static const char *apg_tier_name_en(int t)
{
    static const char *const n[APG_TIER_COUNT] = {
        "Ultra Performance", "Performance", "Balanced",
        "Quality", "Ultra Quality", "Extra Quality"
    };
    return (t >= 0 && t < APG_TIER_COUNT) ? n[t] : "?";
}

static const char *apg_tier_name_ru(int t)
{
    static const char *const n[APG_TIER_COUNT] = {
        "Ультра-производительность", "Производительность", "Сбалансированное",
        "Качество", "Ультра-качество", "Экстра-качество"
    };
    return (t >= 0 && t < APG_TIER_COUNT) ? n[t] : "?";
}

static const char *apg_weather_name_en(const apg_plan_t *p)
{
    switch (p->profile) {
    case APG_ID_RAIN: return p->storm ? "Rain + Storm" : "Rain";
    case APG_ID_SNOW: return "Snow";
    case APG_ID_ASH:  return "Ash";
    case APG_ID_DUST: return "Dust";
    case APG_ID_MIST: return "Mist";
    default:          return "Off";
    }
}

static const char *apg_weather_name_ru(const apg_plan_t *p)
{
    switch (p->profile) {
    case APG_ID_RAIN: return p->storm ? "Дождь + гроза" : "Дождь";
    case APG_ID_SNOW: return "Снег";
    case APG_ID_ASH:  return "Пепел";
    case APG_ID_DUST: return "Пыль";
    case APG_ID_MIST: return "Дымка";
    default:          return "Выкл.";
    }
}

static const char *apg_air_name_en(int air)
{
    switch (air) {
    case 1: return "Ash"; case 2: return "Dust"; case 3: return "Mist";
    default: return "Off";
    }
}

static const char *apg_air_name_ru(int air)
{
    switch (air) {
    case 1: return "Пепел"; case 2: return "Пыль"; case 3: return "Дымка";
    default: return "Выкл.";
    }
}

/* Engine-COMPUTED time-ramped outputs inside the preset schema: the renderer
 * rewrites them every frame (avfx.c "hidden time-ramped" trio), so they can
 * never byte-stabilize across frames.  They stay preset-owned and reset
 * normally; they are only excluded from the effective-state HASH. */
static bool apg_engine_computed_name(const char *name)
{
    return !strcmp(name, "cl_avfx_snow_gpu_material_min_fill_effective")
        || !strcmp(name, "cl_avfx_snow_gpu_pom_grow_effective")
        || !strcmp(name, "cl_avfx_snow_wall_fill_eff")
        /* frame-time sun-control arbitration marker: the engine rewrites it
         * from the sun_time/azimuth/elevation ->modified flags every frame
         * (avfx.c ~48580), so its byte value depends on which frame observes
         * which combination — engine-managed state, not a setting. */
        || !strcmp(name, "cl_avfx_sun_manual_hour_control");
}

/* Effective-state hash over every generator-owned cvar's CURRENT value —
 * the round-trip acceptance signal (§10): generate -> save custom slot ->
 * change AVFX -> load slot must reproduce this exact hash. */
static uint64_t apg_effective_hash(void)
{
    cvar_t **vars = NULL;
    int count = CL_AVFX_PresetOwnedCollect(&vars);
    uint64_t h = 1469598103934665603ULL;
    int i;
    const unsigned char *p;

    for (i = 0; i < count; i++) {
        if (APG_GeneratorExcludedName(vars[i]->name)
            && !APG_TopTierVolumeLodOff(APG_TIER_EXTRA, vars[i]->name, "0"))
            continue;
        if (apg_engine_computed_name(vars[i]->name))
            continue;
        for (p = (const unsigned char *)vars[i]->name; ; p++) {
            h ^= *p; h *= 1099511628211ULL;
            if (!*p) break;
        }
        for (p = (const unsigned char *)vars[i]->string; ; p++) {
            h ^= *p; h *= 1099511628211ULL;
            if (!*p) break;
        }
    }
    if (vars)
        Z_Free(vars);
    return h;
}

/* --------------------------------------------------------- transaction -- */

typedef struct {
    int      count;
    cvar_t **vars;          /* collector output (owned set, sorted) */
    char   **saved;         /* pre-apply values (Z_Malloc'd copies) */
} apg_snapshot_t;

static bool apg_snapshot_take(apg_snapshot_t *snap)
{
    int i;
    snap->vars = NULL;
    snap->count = CL_AVFX_PresetOwnedCollect(&snap->vars);
    snap->saved = NULL;
    if (snap->count <= 0)
        return false;
    snap->saved = Z_Malloc(sizeof(char *) * snap->count);
    for (i = 0; i < snap->count; i++)
        snap->saved[i] = Z_CopyString(snap->vars[i]->string);
    return true;
}

static void apg_snapshot_free(apg_snapshot_t *snap)
{
    int i;
    if (snap->saved) {
        for (i = 0; i < snap->count; i++)
            Z_Free(snap->saved[i]);
        Z_Free(snap->saved);
    }
    if (snap->vars)
        Z_Free(snap->vars);
    snap->vars = NULL;
    snap->saved = NULL;
    snap->count = 0;
}

static void apg_snapshot_restore(const apg_snapshot_t *snap)
{
    int i;
    for (i = 0; i < snap->count; i++)
        if (strcmp(snap->vars[i]->string, snap->saved[i]))
            Cvar_UserSet(snap->vars[i]->name, snap->saved[i]);
}

/* Apply one validated plan.  Returns false (with full restore) only on an
 * unexpected engine-level failure. */
static bool apg_apply_plan(const apg_plan_t *plan)
{
    apg_snapshot_t snap;
    int i, j, changed = 0;
    bool ok = true;

    /* Engine-level validation before ANY write: every planned name must
     * resolve to a live registration that the shared writer collector owns
     * and the generator does not exclude. */
    if (!apg_snapshot_take(&snap)) {
        Com_Printf("AVFX generator: owned-cvar collector returned nothing.\n");
        return false;
    }
    for (i = 0; i < plan->assign_count; i++) {
        cvar_t *found = NULL;
        for (j = 0; j < snap.count; j++)
            if (!strcmp(snap.vars[j]->name, plan->names[i])) {
                found = snap.vars[j];
                break;
            }
        if (!found || (APG_GeneratorExcludedName(plan->names[i])
                      && !APG_TopTierVolumeLodOff(plan->tier, plan->names[i], plan->values[i]))
            || Q2PROX_SessionOnly_IsName(plan->names[i])) {
            Com_Printf("AVFX generator: plan name '%s' is not an owned, "
                       "assignable cvar — nothing was changed.\n",
                       plan->names[i]);
            apg_snapshot_free(&snap);
            return false;
        }
    }

    /* One trusted mass-change window for the whole transaction (§5). */
    CL_Q2ProxCfgArmTrustedReset();
    apg_stat_arms++;

    /* Stop a previously loaded musical preset's track exactly once, same as
     * every ordinary non-musical AVFX preset does (§6). */
    OnlineMusic_StopAll();
    apg_stat_music_stops++;

    /* Complete state (§5): every owned, non-excluded cvar becomes either its
     * plan value or its registration default — no leakage from whatever
     * preset was active before. */
    for (i = 0; i < snap.count; i++) {
        cvar_t *var = snap.vars[i];
        const char *want = var->default_string;
        for (j = 0; j < plan->assign_count; j++)
            if (!strcmp(plan->names[j], var->name)) {
                want = plan->values[j];
                break;
            }
        if (APG_GeneratorExcludedName(var->name)
            && !(j < plan->assign_count && APG_TopTierVolumeLodOff(plan->tier, var->name, want)))
            continue;
        if (strcmp(var->name, "cl_avfx") == 0)
            want = "1";   /* every preset application enables the master */
        if (strcmp(var->string, want)) {
            Cvar_UserSet(var->name, want);
            changed++;
        }
    }

    /* Preset policy (§9): keep dynamic lighting available, exactly like
     * every shipped/custom AVFX preset cfg. */
    Cvar_UserSet("gl_dynamic", "1");
    Cvar_UserSet("cl_lights", "1");

    /* Read-back verification: an engine seam that silently refused a value
     * would leave a half-applied scene; restore everything in that case. */
    for (i = 0; i < plan->assign_count && ok; i++) {
        cvar_t *var = Cvar_FindVar(plan->names[i]);
        if (!var || strcmp(var->string, plan->values[i]))
            ok = false;
    }
    if (!ok) {
        apg_snapshot_restore(&snap);
        apg_snapshot_free(&snap);
        Com_Printf("AVFX generator: apply verification failed — previous "
                   "values were restored.\n");
        return false;
    }

    /* One runtime reset after one complete apply (§11.7). */
    CL_AVFX_RuntimeResetForGenerator();
    apg_stat_resets++;

    Com_DPrintf("AVFX generator: %d cvars changed\n", changed);
    apg_snapshot_free(&snap);
    return true;
}

/* ------------------------------------------------------------ generate -- */

static bool apg_generate(uint64_t seed, bool explicit_seed)
{
    apg_request_t req;
    apg_plan_t plan;
    apg_result_t r;
    int i;

    memset(&req, 0, sizeof(req));
    req.tier = cl_avfxgen_quality ? cl_avfxgen_quality->integer : APG_TIER_BALANCED;
    if (req.tier < 0) req.tier = 0;
    if (req.tier >= APG_TIER_COUNT) req.tier = APG_TIER_COUNT - 1;
    req.chaos = apg_pref(cl_avfxgen_chaos, APG_CHAOS_COUNT);
    req.profile_sel = apg_pref(cl_avfxgen_profile, APG_PROFILE_SEL_COUNT);
    req.air_sel = apg_pref(cl_avfxgen_air, APG_AIR_SEL_COUNT);
    req.sky_sel = apg_pref(cl_avfxgen_sky, APG_SKY_SEL_COUNT);
    req.celestial_sel = apg_celestial_pref(cl_avfxgen_celestial);
    req.traffic_sel = apg_pref(cl_avfxgen_traffic, APG_TRAFFIC_SEL_COUNT);
    req.atmosphere_sel = apg_pref(cl_avfxgen_atmosphere, APG_ATMO_SEL_COUNT);
    req.objects_sel = apg_pref(cl_avfxgen_objects, APG_OBJECTS_SEL_COUNT);
    req.surfaces_sel = apg_pref(cl_avfxgen_surfaces, APG_SURF_SEL_COUNT);
    /* Old saved Grass choice now belongs to the independent Objects menu. */
    if (req.surfaces_sel == APG_SURF_GRASS) req.surfaces_sel = APG_SURF_OFF;
    req.water_sel = apg_pref(cl_avfxgen_water, APG_WATER_SEL_COUNT);
    req.materials_sel = apg_pref(cl_avfxgen_materials, APG_PRESENCE_SEL_COUNT);
    req.wildlife_sel = apg_pref(cl_avfxgen_wildlife, APG_PRESENCE_SEL_COUNT);
    req.coverage_sel = apg_pref(cl_avfxgen_coverage, APG_COVERAGE_SEL_COUNT);
    req.seed = seed;

    r = APG_BuildPlan(&req, &plan);
    if (r == APG_ERR_IMPOSSIBLE_PAIR) {
        Com_Printf("AVFX generator: impossible fixed combination — the engine "
                   "never mixes this air impurity with that main profile. "
                   "Nothing was changed.\n"
                   "Генератор AVFX: невозможная фиксированная комбинация — "
                   "движок не смешивает эту примесь с этим основным профилем. "
                   "Ничего не изменено.\n");
        return false;
    }
    if (r == APG_ERR_IMPOSSIBLE_COMBO) {
        Com_Printf("AVFX generator: impossible fixed combination (%s). "
                   "Nothing was changed.\n"
                   "Генератор AVFX: невозможная фиксированная комбинация — "
                   "молнии и лужи требуют основной атмосферы «Дождь». "
                   "Ничего не изменено.\n", plan.err);
        return false;
    }
    if (r == APG_ERR_TIER_UNAVAILABLE) {
        Com_Printf("AVFX generator: the fixed family is not available at this "
                   "quality tier (%s). Nothing was changed.\n"
                   "Генератор AVFX: выбранное семейство недоступно на этом "
                   "уровне качества — подними уровень качества. "
                   "Ничего не изменено.\n", plan.err);
        return false;
    }
    if (r != APG_OK) {
        Com_Printf("AVFX generator: plan rejected (%s); nothing was changed.\n",
                   plan.err);
        return false;
    }

    if (!apg_apply_plan(&plan))
        return false;

    apg_have_last = true;
    apg_last_seed = plan.seed;
    apg_last_hash = plan.hash;

    Com_Printf("AVFX generator: %s | %s | weather %s | air %s | cost %d/%d\n",
               apg_tier_name_en(plan.tier),
               plan.chaos == APG_CHAOS_FULL ? "Full chaos" : "Reasonable",
               apg_weather_name_en(&plan),
               apg_air_name_en(plan.air), plan.cost_total, plan.cost_budget);
    Com_Printf("Генератор AVFX: %s | %s | погода %s | примесь %s\n",
               apg_tier_name_ru(plan.tier),
               plan.chaos == APG_CHAOS_FULL ? "Полный хаос" : "Разумный",
               apg_weather_name_ru(&plan),
               apg_air_name_ru(plan.air));
    {
        static const char *const bodyn[APG_BODYF_COUNT] = {
            "stars", "sun", "moon", "planets", "blackhole"
        };
        static const char *const trafficn[APG_TRAFFICF_COUNT] = {
            "impact meteors", "sky meteors", "comets", "ships"
        };
        static const char *const skyn[APG_SKY_SEL_COUNT] = {
            "(legacy)", "map", "weather", "blue", "stars", "space",
            "nebula", "sunny", "mystic"
        };
        int i2;
        Com_Printf("  sky %s | bodies [", skyn[plan.sky_identity]);
        for (i2 = 0; i2 < APG_BODYF_COUNT; i2++)
            if (plan.celestial & (1u << i2))
                Com_Printf(" %s", bodyn[i2]);
        Com_Printf(" ] | traffic [");
        for (i2 = 0; i2 < APG_TRAFFICF_COUNT; i2++)
            if (plan.traffic & (1u << i2))
                Com_Printf(" %s", trafficn[i2]);
        Com_Printf(" ] | fx [%s%s%s ] | surf [%s%s%s%s ] | water [%s%s ]%s%s%s%s\n",
                   plan.lightning ? " lightning" : "",
                   plan.volfog ? " fog" : "",
                   plan.clouds ? " clouds" : "",
                   plan.surf_materials ? " materials" : "",
                   plan.surf_coverings ? " coverings" : "",
                   plan.surf_grass ? " grass" : "",
                   plan.surf_wildlife ? " wildlife" : "",
                   plan.water_on ? " water" : "",
                   plan.puddles_on ? " puddles" : "",
                   plan.refl_ordinary ? " | model reflections" : "",
                   plan.refl_ssr ? " | SSR" : "",
                   plan.refl_mirror ? " | MIRRORS" : "",
                   plan.coverage_full ? " | full coverage" : "");
        if (plan.surf_materials) {
            static const char *const matn[APG_MATV_COUNT] = {
                "mold", "brick", "cracks", "greenery", "wall-water"
            };
            Com_Printf("  materials [");
            for (i2 = 0; i2 < APG_MATV_COUNT; i2++)
                if (plan.mat_variants & (1u << i2))
                    Com_Printf(" %s", matn[i2]);
            Com_Printf(" ]\n");
        }
        if (plan.chaos == APG_CHAOS_FULL)
            Com_Printf("  chaos overlays: %d varied appearance values\n",
                       plan.chaos_assigns);
    }
    if (plan.pick_count) {
        Com_Printf("  themes:");
        for (i = 0; i < plan.pick_count; i++)
            Com_Printf(" %s", plan.pick_ids[i]);
        Com_Printf("\n");
    }
    Com_Printf("  seed %llu  plan %016llx  (%d assignments)%s\n",
               (unsigned long long)plan.seed,
               (unsigned long long)plan.hash, plan.assign_count,
               explicit_seed ? "  [explicit seed]" : "");
    return true;
}

static uint64_t apg_fresh_seed(void)
{
    /* Wall-clock milliseconds + a per-session counter.  Never pointers,
     * ASLR, rand() or renderer frame timing (§4). */
    return ((uint64_t)Sys_Milliseconds() << 16) ^ (uint64_t)(++apg_seed_counter);
}

static void apg_generate_f(void)
{
    uint64_t seed;
    bool explicit_seed = false;

    if (Cmd_Argc() > 1) {
        seed = (uint64_t)strtoull(Cmd_Argv(1), NULL, 0);
        explicit_seed = true;
    } else {
        seed = apg_fresh_seed();
    }
    apg_generate(seed, explicit_seed);
}

/* -------------------------------------------------------------- fixture -- */

/* In-binary asserting fixture (diagnostic entry point; excluded from the
 * user command catalog by the *_fixture policy).  Prints [APGFIX] lines and
 * one RESULT line; every case ASSERTS. */

static int apgfix_ran, apgfix_fail;

static void apgfix_check(bool ok, const char *what)
{
    apgfix_ran++;
    if (!ok) apgfix_fail++;
    Com_Printf("[APGFIX] %-4s %s\n", ok ? "PASS" : "FAIL", what);
}

static void apg_fixture_f(void)
{
    int saved_q = cl_avfxgen_quality->integer;
    int saved_p = cl_avfxgen_profile->integer;
    int saved_a = cl_avfxgen_air->integer;
    int saved_c = cl_avfxgen_chaos->integer;
    int saved_sky = cl_avfxgen_sky->integer;
    int saved_cel = cl_avfxgen_celestial->integer;
    int saved_traffic = cl_avfxgen_traffic->integer;
    int saved_atm = cl_avfxgen_atmosphere->integer;
    int saved_obj = cl_avfxgen_objects->integer;
    int saved_srf = cl_avfxgen_surfaces->integer;
    int saved_wat = cl_avfxgen_water->integer;
    int saved_mat = cl_avfxgen_materials->integer;
    int saved_wild = cl_avfxgen_wildlife->integer;
    int saved_cov = cl_avfxgen_coverage->integer;
    apgfix_ran = apgfix_fail = 0;

    /* deterministic fixture baseline: Full chaos, everything Random */
    Cvar_Set("cl_avfxgen_chaos", "0");
    Cvar_Set("cl_avfxgen_sky", "0");
    Cvar_Set("cl_avfxgen_celestial", "0");
    Cvar_Set("cl_avfxgen_traffic", "0");
    Cvar_Set("cl_avfxgen_atmosphere", "0");
    Cvar_Set("cl_avfxgen_objects", "0");
    Cvar_Set("cl_avfxgen_surfaces", "0");
    Cvar_Set("cl_avfxgen_water", "0");
    Cvar_Set("cl_avfxgen_materials", "0");
    Cvar_Set("cl_avfxgen_wildlife", "0");
    Cvar_Set("cl_avfxgen_coverage", "0");

    /* 1. planning determinism through the full engine entry (both modes). */
    {
        apg_request_t req;
        apg_plan_t a, b;
        memset(&req, 0, sizeof(req));
        req.tier = APG_TIER_BALANCED;
        req.chaos = APG_CHAOS_REASONABLE;
        req.seed = 987654321;
        apgfix_check(APG_BuildPlan(&req, &a) == APG_OK
                     && APG_BuildPlan(&req, &b) == APG_OK
                     && a.hash == b.hash && a.assign_count == b.assign_count,
                     "same seed builds identical plan (Reasonable)");
        req.chaos = APG_CHAOS_FULL;
        apgfix_check(APG_BuildPlan(&req, &a) == APG_OK
                     && APG_BuildPlan(&req, &b) == APG_OK
                     && a.hash == b.hash && a.assign_count == b.assign_count
                     && a.chaos_assigns == b.chaos_assigns,
                     "same seed builds identical plan (Full)");
    }

    /* 2. a refused impossible pair changes zero cvars. */
    {
        apg_snapshot_t snap;
        bool identical = true;
        int i;
        Cvar_Set("cl_avfxgen_profile", "1");   /* fixed Off */
        Cvar_Set("cl_avfxgen_air", "4");       /* fixed Mist */
        apgfix_check(apg_snapshot_take(&snap), "snapshot before refusal");
        {
            int arms_before = apg_stat_arms;
            apgfix_check(!apg_generate(1234, true), "impossible pair refused");
            apgfix_check(apg_stat_arms == arms_before,
                         "no trusted-change arm on refusal");
        }
        for (i = 0; i < snap.count; i++)
            if (strcmp(snap.vars[i]->string, snap.saved[i]))
                identical = false;
        apgfix_check(identical, "refusal changed zero owned cvars");
        apg_snapshot_free(&snap);
    }

    /* 3. one real generation: exactly-once transaction semantics and
     * byte-identity of every excluded cvar. */
    {
        apg_snapshot_t snap;
        int i, arms0, resets0, stops0;
        bool excluded_ok = true;
        Cvar_Set("cl_avfxgen_profile", "0");
        Cvar_Set("cl_avfxgen_air", "0");
        apgfix_check(apg_snapshot_take(&snap), "snapshot before generation");
        arms0 = apg_stat_arms; resets0 = apg_stat_resets; stops0 = apg_stat_music_stops;
        apgfix_check(apg_generate(424242, true), "generation succeeds");
        apgfix_check(apg_stat_arms == arms0 + 1, "exactly one trusted arm");
        apgfix_check(apg_stat_resets == resets0 + 1, "exactly one avfx reset");
        apgfix_check(apg_stat_music_stops == stops0 + 1, "exactly one music stop");
        for (i = 0; i < snap.count; i++) {
            if (!APG_GeneratorExcludedName(snap.vars[i]->name)
                || APG_TopTierVolumeLodOff(cl_avfxgen_quality->integer,
                                        snap.vars[i]->name, snap.vars[i]->string))
                continue;
            if (strcmp(snap.vars[i]->string, snap.saved[i])) {
                excluded_ok = false;
                Com_Printf("[APGFIX]      excluded %s changed: '%s' -> '%s'\n",
                           snap.vars[i]->name, snap.saved[i],
                           snap.vars[i]->string);
            }
        }
        apgfix_check(excluded_ok, "excluded families byte-identical");
        apg_snapshot_free(&snap);
    }

    /* 4. same seed from a DIFFERENT dirty prior state converges to the same
     * effective hash (no leakage, §5). */
    {
        uint64_t h1, h2;
        apgfix_check(apg_generate(424242, true), "generation A");
        h1 = apg_effective_hash();
        Cvar_UserSet("cl_avfx_density", "0.11");
        Cvar_UserSet("cl_avfx_moon_size", "7.77");
        Cvar_UserSet("cl_avfx_stars", "0");
        apgfix_check(apg_generate(424242, true), "generation B after dirt");
        h2 = apg_effective_hash();
        apgfix_check(h1 == h2, "same seed converges from dirty state");
    }

    /* 5. generator preference cvars are NOT captured by the writer seam. */
    {
        cvar_t **vars = NULL;
        int count = CL_AVFX_PresetOwnedCollect(&vars);
        bool leaked = false;
        int i;
        for (i = 0; i < count; i++)
            if (!strncmp(vars[i]->name, "cl_avfxgen_", 11))
                leaked = true;
        if (vars)
            Z_Free(vars);
        apgfix_check(!leaked, "cl_avfxgen_* outside the writer collector");
    }

    Cvar_Set("cl_avfxgen_quality", va("%d", saved_q));
    Cvar_Set("cl_avfxgen_profile", va("%d", saved_p));
    Cvar_Set("cl_avfxgen_air", va("%d", saved_a));
    Cvar_Set("cl_avfxgen_chaos", va("%d", saved_c));
    Cvar_Set("cl_avfxgen_sky", va("%d", saved_sky));
    Cvar_Set("cl_avfxgen_celestial", va("%d", saved_cel));
    Cvar_Set("cl_avfxgen_traffic", va("%d", saved_traffic));
    Cvar_Set("cl_avfxgen_atmosphere", va("%d", saved_atm));
    Cvar_Set("cl_avfxgen_objects", va("%d", saved_obj));
    Cvar_Set("cl_avfxgen_surfaces", va("%d", saved_srf));
    Cvar_Set("cl_avfxgen_water", va("%d", saved_wat));
    Cvar_Set("cl_avfxgen_materials", va("%d", saved_mat));
    Cvar_Set("cl_avfxgen_wildlife", va("%d", saved_wild));
    Cvar_Set("cl_avfxgen_coverage", va("%d", saved_cov));

    Com_Printf("[APGFIX] RESULT %s (%d checks, %d failed)\n",
               apgfix_fail ? "FAIL" : "PASS", apgfix_ran, apgfix_fail);
}

static void apg_hash_f(void)
{
    Com_Printf("[APGHASH] effective %016llx\n",
               (unsigned long long)apg_effective_hash());
}

/* ---------------------------------------------------- round-trip fixture -- */

/* Save/load round trip (TZ §10) under the ALWAYS-ON q2prox_config_readonly
 * barrier: the REAL writer renders the custom-slot snapshot (shared seam,
 * forced-off policy, preset wrapper) into a fixture-owned NON-config file;
 * the text is then executed through the same CONFIG-origin path a custom
 * preset load uses.  Two commands because Cmd_ExecuteFile inserts into the
 * command buffer: `..._begin [seed]` generates, hashes, renders, perturbs
 * the live state and queues the file; `..._end` re-hashes and asserts.
 * `..._begin current` exercises the same writer on deliberately tuned values
 * without first replacing them with a generated preset's defaults.
 * The only neutralized line is the slot-name metadata command, so the
 * fixture never renames a user slot. */

#define APG_RT_PATH "q2pro-x/avfxgenfx_roundtrip.gen"

static uint64_t       apg_rt_h0;
static bool           apg_rt_armed;
static apg_snapshot_t apg_rt_snap;   /* state at h0, for mismatch reporting */
static bool           apg_rt_have_snap;

static void apg_roundtrip_begin_f(void)
{
    uint64_t seed = Cmd_Argc() > 1
                  ? (uint64_t)strtoull(Cmd_Argv(1), NULL, 0) : 424242;
    qhandle_t f = 0;
    void *raw = NULL;
    int len, ret;
    char *text, *line;

    apg_rt_armed = false;
    if (apg_rt_have_snap) {
        apg_snapshot_free(&apg_rt_snap);
        apg_rt_have_snap = false;
    }
    bool current = Cmd_Argc() > 1 && !strcmp(Cmd_Argv(1), "current");
    if (!current && !apg_generate(seed, true)) {
        Com_Printf("[APGRT] FAIL generation refused\n");
        return;
    }
    apg_rt_h0 = apg_effective_hash();
    apg_rt_have_snap = apg_snapshot_take(&apg_rt_snap);

    FS_OpenFile(APG_RT_PATH, &f, FS_MODE_WRITE | FS_FLAG_TEXT);
    if (!f) {
        Com_Printf("[APGRT] FAIL fixture file open\n");
        return;
    }
    CL_AVFX_PresetRenderSnapshotForFixture(f);
    FS_CloseFile(f);

    len = FS_LoadFileEx(APG_RT_PATH, &raw, FS_TYPE_REAL | FS_PATH_GAME,
                        TAG_FILESYSTEM);
    if (len <= 0 || !raw) {
        Com_Printf("[APGRT] FAIL fixture file readback\n");
        return;
    }
    text = (char *)raw;
    if (strstr(text, "cl_avfxgen_")) {
        Com_Printf("[APGRT] FAIL generator preferences leaked into the "
                   "writer snapshot\n");
        FS_FreeFile(raw);
        return;
    }
    /* neutralize the slot-name metadata command (fixture must not rename a
     * user slot); everything else executes verbatim. */
    for (line = text; (line = strstr(line, "cl_avfx_preset_set_custom_name")) != NULL; )
        line[0] = '/', line[1] = '/';
    f = 0;
    FS_OpenFile(APG_RT_PATH, &f, FS_MODE_WRITE | FS_FLAG_TEXT);
    if (!f) {
        Com_Printf("[APGRT] FAIL fixture file rewrite\n");
        FS_FreeFile(raw);
        return;
    }
    FS_Write(text, strlen(text), f);
    FS_CloseFile(f);
    FS_FreeFile(raw);

    /* dirty the live state so the executed text has real work to undo */
    Cvar_UserSet("cl_avfx_density", "0.07");
    Cvar_UserSet("cl_avfx_moon_size", "6.50");
    Cvar_UserSet("cl_avfx_stars", "0");
    Cvar_UserSet("cl_avfx_preset", "0");
    Cvar_UserSet("cl_avfx_surface_materials_floor_surfaces_material", "1");
    Cvar_UserSet("cl_avfx_surface_materials_wall_surfaces_material", "1");

    ret = Cmd_ExecuteFile(APG_RT_PATH, FS_TYPE_REAL | FS_PATH_GAME);
    if (ret) {
        Com_Printf("[APGRT] FAIL fixture exec (%s)\n", Q_ErrorString(ret));
        return;
    }
    apg_rt_armed = true;
    Com_Printf("[APGRT] armed seed %llu h0 %016llx\n",
               (unsigned long long)seed, (unsigned long long)apg_rt_h0);
}

static void apg_roundtrip_end_f(void)
{
    uint64_t h1 = apg_effective_hash();
    if (!apg_rt_armed) {
        Com_Printf("[APGRT] RESULT FAIL (begin did not arm)\n");
        return;
    }
    apg_rt_armed = false;
    if (apg_rt_h0 != h1 && apg_rt_have_snap) {
        int i, shown = 0;
        for (i = 0; i < apg_rt_snap.count && shown < 12; i++) {
            cvar_t *var = apg_rt_snap.vars[i];
            if ((APG_GeneratorExcludedName(var->name)
                 && !APG_TopTierVolumeLodOff(APG_TIER_EXTRA, var->name, "0"))
                || apg_engine_computed_name(var->name))
                continue;
            if (strcmp(var->string, apg_rt_snap.saved[i])) {
                Com_Printf("[APGRT]   diff %s: '%s' -> '%s'\n",
                           var->name, apg_rt_snap.saved[i], var->string);
                shown++;
            }
        }
    }
    if (apg_rt_have_snap) {
        apg_snapshot_free(&apg_rt_snap);
        apg_rt_have_snap = false;
    }
    Com_Printf("[APGRT] RESULT %s h0 %016llx h1 %016llx\n",
               (apg_rt_h0 == h1) ? "PASS" : "FAIL",
               (unsigned long long)apg_rt_h0, (unsigned long long)h1);
}

/* ----------------------------------------------------------------- init -- */

bool CL_AVFXPresetGenerator_LastResult(uint64_t *seed, uint64_t *plan_hash)
{
    if (!apg_have_last)
        return false;
    if (seed) *seed = apg_last_seed;
    if (plan_hash) *plan_hash = apg_last_hash;
    return true;
}

void CL_AVFXPresetGenerator_Init(void)
{
    /* UI preferences (§10): archived GLOBAL, deliberately OUTSIDE the
     * cl_avfx_ prefix so the preset writer never captures them; declared in
     * the GLOBAL ownership manifest (q2prox_config_ownership.c). */
    cl_avfxgen_quality = Cvar_Get("cl_avfxgen_quality", "2",
                                  CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_avfxgen_profile = Cvar_Get("cl_avfxgen_profile", "0",
                                  CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_avfxgen_air     = Cvar_Get("cl_avfxgen_air", "0",
                                  CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    /* Full Chaos (TZ 2026-08-22 §3): Full is the default chaos level; broad
     * family selectors default to Random. */
    cl_avfxgen_chaos      = Cvar_Get("cl_avfxgen_chaos", "0",
                                     CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_avfxgen_sky        = Cvar_Get("cl_avfxgen_sky", "0",
                                     CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_avfxgen_celestial  = Cvar_Get("cl_avfxgen_celestial", "0",
                                     CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    /* Removed pre-split states (Stars/Moon/Meteors/Comets/Ships) have no
     * meaning in the sparse Bodies selector.  Normalize them once to Random
     * so the pairs widget never opens on an unmapped legacy value. */
    if (apg_celestial_pref(cl_avfxgen_celestial)
        != cl_avfxgen_celestial->integer)
        Cvar_Set("cl_avfxgen_celestial", "0");
    cl_avfxgen_traffic    = Cvar_Get("cl_avfxgen_traffic", "0",
                                     CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_avfxgen_atmosphere = Cvar_Get("cl_avfxgen_atmosphere", "0",
                                     CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_avfxgen_objects = Cvar_Get("cl_avfxgen_objects", "0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_avfxgen_surfaces   = Cvar_Get("cl_avfxgen_surfaces", "0",
                                     CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_avfxgen_water      = Cvar_Get("cl_avfxgen_water", "0",
                                     CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    /* Final, independent surface policies (PO 2026-08-25). */
    cl_avfxgen_materials  = Cvar_Get("cl_avfxgen_materials", "1",
                                     CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_avfxgen_wildlife   = Cvar_Get("cl_avfxgen_wildlife", "1",
                                     CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    /* Surface coverage zone (PO 2026-08-23). */
    cl_avfxgen_coverage   = Cvar_Get("cl_avfxgen_coverage", "1",
                                     CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);

    Cmd_AddCommand("cl_avfx_preset_generate", apg_generate_f);
    Cmd_AddCommand("avfx_preset_generator_fixture", apg_fixture_f);
    Cmd_AddCommand("avfx_preset_generator_hash", apg_hash_f);
    Cmd_AddCommand("avfx_preset_generator_roundtrip_begin", apg_roundtrip_begin_f);
    Cmd_AddCommand("avfx_preset_generator_roundtrip_end", apg_roundtrip_end_f);
}
