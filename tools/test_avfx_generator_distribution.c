/* AVFX Preset Generator — deterministic visual-diversity distribution gates.
 *
 * Codex corrective review 2026-08-22 (visual diversity): reachability alone
 * proved nothing about perceptible frequency.  This harness measures the
 * REAL planner output over pinned seed sweeps and enforces quantitative
 * gates (C4):
 *
 *   1. Extra/Full/All: Materials/Coverings/Grass always active, every
 *      material variant master (mold/brick/cracks/greenery/wall_water)
 *      always "1"; floor and wall covering RGB variation nonzero and high.
 *   2. Every active family changes at least one signature appearance axis
 *      away from its registration default (checked strictly at Extra).
 *   3. Random-mode inclusion rates are printed and bounded.
 *   4. Primary palettes hold >= 6 materially distinct tuples.
 *   5. Low tiers stay inside their bin caps (no higher-tier values).
 *
 * Usage: test_avfx_generator_distribution <path-to-avfx_preset_schema.txt>
 */
#include "avfx_preset_generator_core.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SWEEP 10000
#define MAX_SCHEMA 4096

static char  schema_buf[512 * 1024];
static const char *schema_name[MAX_SCHEMA];
static const char *schema_def[MAX_SCHEMA];
static int   schema_count;

static int checks, failures;

static void gate(int ok, const char *fmt, double a, double b)
{
    checks++;
    if (!ok) {
        failures++;
        printf("[DIST] FAIL: ");
        printf(fmt, a, b);
        printf("\n");
    }
}

static int cmp_name(const void *a, const void *b)
{
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static const char *schema_default(const char *name)
{
    int lo = 0, hi = schema_count - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        int c = strcmp(schema_name[mid], name);
        if (c == 0)
            return schema_def[mid];
        if (c < 0) lo = mid + 1; else hi = mid - 1;
    }
    return NULL;
}

static void load_schema(const char *path)
{
    FILE *f = fopen(path, "rb");
    size_t got;
    char *p;
    if (!f) { fprintf(stderr, "cannot open %s\n", path); exit(2); }
    got = fread(schema_buf, 1, sizeof(schema_buf) - 1, f);
    fclose(f);
    schema_buf[got] = 0;
    p = schema_buf;
    while (*p) {
        char *nl = strchr(p, '\n');
        char *tab;
        if (nl) *nl = 0;
        if (nl > p && nl[-1] == '\r') nl[-1] = 0;
        if (*p && *p != '#' && (tab = strchr(p, '\t')) != NULL) {
            *tab = 0;
            if (schema_count < MAX_SCHEMA) {
                schema_name[schema_count] = p;
                schema_def[schema_count] = tab + 1;
                schema_count++;
            }
        }
        if (!nl) break;
        p = nl + 1;
    }
    /* sort both arrays together (index sort) */
    {
        int i, j;
        for (i = 1; i < schema_count; i++) {
            const char *n = schema_name[i], *d = schema_def[i];
            for (j = i - 1; j >= 0 && strcmp(schema_name[j], n) > 0; j--) {
                schema_name[j + 1] = schema_name[j];
                schema_def[j + 1] = schema_def[j];
            }
            schema_name[j + 1] = n;
            schema_def[j + 1] = d;
        }
    }
    (void)cmp_name;
}

/* numeric-tolerant value equality (mirrors the generator's norm()) */
static int val_eq(const char *a, const char *b)
{
    char *ea, *eb;
    double fa, fb;
    if (!a || !b)
        return 0;
    if (!strcmp(a, b))
        return 1;
    fa = strtod(a, &ea);
    fb = strtod(b, &eb);
    if (ea == a || eb == b || *ea || *eb)
        return 0;
    return fa == fb;
}

static const char *plan_value(const apg_plan_t *p, const char *name)
{
    int i;
    for (i = 0; i < p->assign_count; i++)
        if (!strcmp(p->names[i], name))
            return p->values[i];
    return NULL;
}

/* nonzero when the plan assigns NAME a value differing from its default */
static int plan_changed(const apg_plan_t *p, const char *name)
{
    const char *v = plan_value(p, name);
    const char *d;
    if (!v)
        return 0;
    d = schema_default(name);
    return d ? !val_eq(v, d) : 1;
}

static int rgb_changed(const apg_plan_t *p, const char *base)
{
    char n[128];
    static const char comp[3] = { 'r', 'g', 'b' };
    int i;
    for (i = 0; i < 3; i++) {
        snprintf(n, sizeof(n), "%s%c", base, comp[i]);
        if (plan_changed(p, n))
            return 1;
    }
    return 0;
}

/* family activity from the resolved plan (mirrors apg2_family_active) */
static int fam_active(const apg_plan_t *p, const char *fam)
{
    if (!strcmp(fam, "rain"))      return p->profile == APG_ID_RAIN;
    if (!strcmp(fam, "snow"))      return p->profile == APG_ID_SNOW;
    if (!strcmp(fam, "adm"))       return p->profile >= APG_ID_ASH || p->air != 0;
    if (!strcmp(fam, "sky"))       return p->sky_identity != APG_SKY_MAP;
    if (!strcmp(fam, "stars"))     return (p->celestial >> APG_BODYF_STARS) & 1;
    if (!strcmp(fam, "sun"))       return (p->celestial >> APG_BODYF_SUN) & 1;
    if (!strcmp(fam, "moon"))      return (p->celestial >> APG_BODYF_MOON) & 1;
    if (!strcmp(fam, "planets"))   return (p->celestial >> APG_BODYF_PLANETS) & 1;
    /* The generated catalog's two signature axes under "meteors" belong to
     * sky meteors.  Impact meteors have no signature-domain requirement. */
    if (!strcmp(fam, "meteors"))   return (p->traffic >> APG_TRAFFICF_METEORS) & 1;
    if (!strcmp(fam, "comets"))    return (p->traffic >> APG_TRAFFICF_COMETS) & 1;
    if (!strcmp(fam, "ships"))     return (p->traffic >> APG_TRAFFICF_SHIPS) & 1;
    if (!strcmp(fam, "blackhole")) return (p->celestial >> APG_BODYF_BLACKHOLE) & 1;
    if (!strcmp(fam, "lightning")) return p->lightning;
    if (!strcmp(fam, "volfog"))    return p->volfog;
    if (!strcmp(fam, "volclouds")) return p->volclouds_on;
    if (!strcmp(fam, "grass"))     return p->surf_grass;
    if (!strcmp(fam, "mold"))      return (p->mat_variants >> APG_MATV_MOLD) & 1;
    if (!strcmp(fam, "brick"))     return (p->mat_variants >> APG_MATV_BRICK) & 1;
    if (!strcmp(fam, "cracks"))    return (p->mat_variants >> APG_MATV_CRACKS) & 1;
    if (!strcmp(fam, "greenery"))  return (p->mat_variants >> APG_MATV_GREENERY) & 1;
    if (!strcmp(fam, "wallwater")) return (p->mat_variants >> APG_MATV_WALLWATER) & 1;
    if (!strcmp(fam, "floorcov"))  return p->surf_coverings;
    if (!strcmp(fam, "wallcov"))   return p->surf_coverings;
    if (!strcmp(fam, "surfall"))
        return p->surf_materials || p->surf_coverings || p->surf_wildlife;
    if (!strcmp(fam, "wildlife"))  return p->surf_wildlife;
    if (!strcmp(fam, "water"))     return p->water_on;
    if (!strcmp(fam, "puddles"))   return p->puddles_on;
    if (!strcmp(fam, "materials")) return p->surf_materials;
    return 0;
}

/* every active family with signature axes must move >= 1 signature axis
 * away from its registration default (strict at Extra: full caps) */
static int sig_violation(const apg_plan_t *p, char *out_fam)
{
    int i;
    /* collect distinct families over domains+palettes */
    static char fams[64][24];
    static int nfams = -1;
    if (nfams < 0) {
        nfams = 0;
        for (i = 0; i < APG_DomainCount(); i++) {
            const char *f = APG_DomainFamily(i);
            int k, found = 0;
            if (!APG_DomainSig(i)) continue;
            for (k = 0; k < nfams; k++)
                if (!strcmp(fams[k], f)) { found = 1; break; }
            if (!found && nfams < 64)
                snprintf(fams[nfams++], sizeof(fams[0]), "%s", f);
        }
        for (i = 0; i < APG_PaletteCount(); i++) {
            const char *f = APG_PaletteFamily(i);
            int k, found = 0;
            if (!APG_PaletteSig(i)) continue;
            for (k = 0; k < nfams; k++)
                if (!strcmp(fams[k], f)) { found = 1; break; }
            if (!found && nfams < 64)
                snprintf(fams[nfams++], sizeof(fams[0]), "%s", f);
        }
    }
    for (i = 0; i < nfams; i++) {
        int j, moved = 0, have_axis = 0;
        if (!fam_active(p, fams[i]))
            continue;
        for (j = 0; j < APG_DomainCount(); j++) {
            if (!APG_DomainSig(j) || strcmp(APG_DomainFamily(j), fams[i]))
                continue;
            have_axis = 1;
            if (plan_changed(p, APG_DomainName(j)))
                moved = 1;
        }
        for (j = 0; j < APG_PaletteCount(); j++) {
            char base[128];
            size_t bl;
            if (!APG_PaletteSig(j) || strcmp(APG_PaletteFamily(j), fams[i]))
                continue;
            have_axis = 1;
            bl = strlen(APG_PaletteNameR(j));
            if (bl >= sizeof(base))
                continue;
            memcpy(base, APG_PaletteNameR(j), bl + 1);
            base[bl - 1] = 0;             /* strip trailing 'r' -> base_ */
            if (rgb_changed(p, base))
                moved = 1;
        }
        if (have_axis && !moved) {
            snprintf(out_fam, 24, "%s", fams[i]);
            return 1;
        }
    }
    return 0;
}

typedef struct {
    int ok;
    int mat, cov, grass, wild;
    int mold_on, brick_on, cracks_on, greenery_on, wallwater_on;
    int grass_rgb, mold_rgb, wall_rgb, floor_rgb, greenery_rgb;
    int sig_viol;
    /* PO 2026-08-23: "трава почти всегда зеленая" — in FULL chaos every RGB
     * channel is rolled independently over the control's whole guided range,
     * so the dominant channel of a grass colour must be spread across red,
     * green and blue instead of parking on green. */
    int grass_hue, grass_r_dom, grass_g_dom, grass_b_dom;
} sweep_stats_t;

/* Which channel dominates the triple, or -1 when it is (near) neutral. */
static int rgb_dominant(const apg_plan_t *p, const char *base)
{
    char n[128];
    const char *vr, *vg, *vb;
    double r, g, b;
    size_t len = strlen(base);
    if (len + 2 >= sizeof(n))
        return -2;
    memcpy(n, base, len + 1);
    n[len] = 'r'; n[len + 1] = 0; vr = plan_value(p, n);
    n[len] = 'g'; vg = plan_value(p, n);
    n[len] = 'b'; vb = plan_value(p, n);
    if (!vr || !vg || !vb)
        return -2;                       /* not assigned in this plan */
    r = atof(vr); g = atof(vg); b = atof(vb);
    if (r > g && r > b) return 0;
    if (g > r && g > b) return 1;
    if (b > r && b > g) return 2;
    return -1;                           /* neutral / tie */
}

static void run_sweep(int tier, int surfaces_sel, sweep_stats_t *st,
                      const char *label)
{
    apg_request_t req;
    apg_plan_t *plan = malloc(sizeof(*plan));
    unsigned long long s;
    char fam[24];
    memset(st, 0, sizeof(*st));
    for (s = 1; s <= SWEEP; s++) {
        apg_result_t r;
        memset(&req, 0, sizeof(req));
        req.tier = tier;
        req.chaos = APG_CHAOS_FULL;
        req.surfaces_sel = surfaces_sel;
        req.seed = s;
        r = APG_BuildPlan(&req, plan);
        if (r != APG_OK)
            continue;
        st->ok++;
        st->mat       += plan->surf_materials;
        st->cov       += plan->surf_coverings;
        st->grass     += plan->surf_grass;
        st->wild      += plan->surf_wildlife;
        st->mold_on   += val_eq(plan_value(plan, "cl_avfx_surface_materials_mold"), "1");
        st->brick_on  += val_eq(plan_value(plan, "cl_avfx_surface_materials_brick"), "1");
        st->cracks_on += val_eq(plan_value(plan, "cl_avfx_surface_materials_cracks"), "1");
        st->greenery_on  += val_eq(plan_value(plan, "cl_avfx_surface_materials_greenery"), "1");
        st->wallwater_on += val_eq(plan_value(plan, "cl_avfx_surface_materials_wall_water"), "1");
        st->grass_rgb += rgb_changed(plan, "cl_avfx_surface_grass_color_");
        st->mold_rgb  += rgb_changed(plan, "cl_avfx_surface_materials_mold_tint_");
        st->wall_rgb  += rgb_changed(plan, "cl_avfx_surface_materials_wall_surfaces_tint_");
        st->floor_rgb += rgb_changed(plan, "cl_avfx_surface_materials_floor_surfaces_tint_");
        st->greenery_rgb += rgb_changed(plan, "cl_avfx_surface_materials_greenery_tint_");
        {
            int dom = rgb_dominant(plan, "cl_avfx_surface_grass_color_");
            if (dom != -2) {
                st->grass_hue++;
                if (dom == 0) st->grass_r_dom++;
                else if (dom == 1) st->grass_g_dom++;
                else if (dom == 2) st->grass_b_dom++;
            }
        }
        if (tier == APG_TIER_EXTRA && sig_violation(plan, fam)) {
            if (st->sig_viol < 3)
                printf("[DIST] sig violation: family %s seed %llu\n", fam, s);
            st->sig_viol++;
        }
    }
    printf("[DIST] %s ok=%d mat=%.2f%% cov=%.2f%% grass=%.2f%% "
           "cracks_on=%.2f%% mold_on=%.2f%% brick_on=%.2f%% green_on=%.2f%% "
           "wwater_on=%.2f%%\n",
           label, st->ok,
           100.0 * st->mat / st->ok, 100.0 * st->cov / st->ok,
           100.0 * st->grass / st->ok, 100.0 * st->cracks_on / st->ok,
           100.0 * st->mold_on / st->ok, 100.0 * st->brick_on / st->ok,
           100.0 * st->greenery_on / st->ok, 100.0 * st->wallwater_on / st->ok);
    printf("[DIST] %s grass_rgb=%.2f%% mold_rgb=%.2f%% wall_rgb=%.2f%% "
           "floor_rgb=%.2f%% greenery_rgb=%.2f%% sig_viol=%d\n",
           label,
           100.0 * st->grass_rgb / st->ok, 100.0 * st->mold_rgb / st->ok,
           100.0 * st->wall_rgb / st->ok, 100.0 * st->floor_rgb / st->ok,
           100.0 * st->greenery_rgb / st->ok, st->sig_viol);
    if (st->grass_hue)
        printf("[DIST] %s grass hue: red=%.2f%% green=%.2f%% blue=%.2f%% "
               "neutral=%.2f%% (of %d assigned triples)\n", label,
               100.0 * st->grass_r_dom / st->grass_hue,
               100.0 * st->grass_g_dom / st->grass_hue,
               100.0 * st->grass_b_dom / st->grass_hue,
               100.0 * (st->grass_hue - st->grass_r_dom - st->grass_g_dom
                        - st->grass_b_dom) / st->grass_hue,
               st->grass_hue);
    free(plan);
}

static double pct(int num, int den) { return den ? 100.0 * num / den : 0.0; }

int main(int argc, char **argv)
{
    sweep_stats_t all, rnd;
    if (argc < 2) {
        fprintf(stderr, "usage: %s <avfx_preset_schema.txt>\n", argv[0]);
        return 2;
    }
    load_schema(argv[1]);
    gate(schema_count > 1000, "schema too small: %.0f", (double)schema_count, 0);

    /* ---- gate 4: primary palettes materially diverse -------------------- */
    {
        static const struct { const char *base; int min; } prim[] = {
            { "cl_avfx_surface_grass_color_r", 6 },
            { "cl_avfx_surface_materials_mold_tint_r", 6 },
            { "cl_avfx_surface_materials_wall_surfaces_tint_r", 6 },
            { "cl_avfx_surface_materials_floor_surfaces_tint_r", 6 },
        };
        int i, k;
        for (k = 0; k < 4; k++) {
            int found = 0;
            for (i = 0; i < APG_PaletteCount(); i++)
                if (!strcmp(APG_PaletteNameR(i), prim[k].base)) {
                    found = APG_PaletteTupleCount(i);
                    break;
                }
            gate(found >= prim[k].min,
                 "primary palette tuples %.0f < %.0f", found, prim[k].min);
        }
    }

    /* ---- Extra / Full / All (Codex reference sweep) --------------------- */
    run_sweep(APG_TIER_EXTRA, APG_SURF_ALL, &all, "EXTRA_FULL_ALL");
    gate(all.ok > 9000, "too few OK plans: %.0f", (double)all.ok, 0);
    gate(all.mat == all.ok,   "All: materials %.2f%% != 100%%", pct(all.mat, all.ok), 0);
    gate(all.cov == all.ok,   "All: coverings %.2f%% != 100%%", pct(all.cov, all.ok), 0);
    gate(all.grass == all.ok, "All: grass %.2f%% != 100%%", pct(all.grass, all.ok), 0);
    gate(all.mold_on == all.ok,   "All: mold master %.2f%%", pct(all.mold_on, all.ok), 0);
    gate(all.brick_on == all.ok,  "All: brick master %.2f%%", pct(all.brick_on, all.ok), 0);
    gate(all.cracks_on == all.ok, "All: cracks master %.2f%%", pct(all.cracks_on, all.ok), 0);
    gate(all.greenery_on == all.ok, "All: greenery master %.2f%%", pct(all.greenery_on, all.ok), 0);
    gate(all.wallwater_on == all.ok, "All: wall_water master %.2f%%", pct(all.wallwater_on, all.ok), 0);
    gate(pct(all.floor_rgb, all.ok) >= 50.0, "All: floor_rgb %.2f%% < 50%%",
         pct(all.floor_rgb, all.ok), 0);
    gate(pct(all.wall_rgb, all.ok) >= 50.0, "All: wall_rgb %.2f%% < 50%%",
         pct(all.wall_rgb, all.ok), 0);
    gate(pct(all.grass_rgb, all.ok) >= 50.0, "All: grass_rgb %.2f%% < 50%%",
         pct(all.grass_rgb, all.ok), 0);
    gate(pct(all.mold_rgb, all.ok) >= 50.0, "All: mold_rgb %.2f%% < 50%%",
         pct(all.mold_rgb, all.ok), 0);
    gate(all.sig_viol == 0, "All: %.0f signature violations", (double)all.sig_viol, 0);

    /* PO 2026-08-23 — full colour chaos.  Grass may not park on green: with
     * every channel rolled independently over the whole guided range, no
     * single dominant channel may own more than half the generations, and all
     * three must actually occur.  This is the gate that would have caught the
     * "трава почти всегда зеленая" report. */
    gate(all.grass_hue > 0, "All: grass colour never assigned", 0.0, 0);
    gate(pct(all.grass_g_dom, all.grass_hue) <= 50.0,
         "All: grass is green-dominant in %.2f%% of generations (> 50%%)",
         pct(all.grass_g_dom, all.grass_hue), 0);
    gate(pct(all.grass_r_dom, all.grass_hue) >= 10.0,
         "All: grass red-dominant only %.2f%% (< 10%%)",
         pct(all.grass_r_dom, all.grass_hue), 0);
    gate(pct(all.grass_b_dom, all.grass_hue) >= 10.0,
         "All: grass blue-dominant only %.2f%% (< 10%%)",
         pct(all.grass_b_dom, all.grass_hue), 0);

    /* ---- Extra / Full / Random: rates printed and bounded --------------- */
    run_sweep(APG_TIER_EXTRA, APG_SURF_RANDOM, &rnd, "EXTRA_FULL_RANDOM");
    gate(pct(rnd.mat, rnd.ok) >= 45 && pct(rnd.mat, rnd.ok) <= 75,
         "Random: materials rate %.2f%% outside [45,75]", pct(rnd.mat, rnd.ok), 0);
    gate(pct(rnd.grass, rnd.ok) >= 45 && pct(rnd.grass, rnd.ok) <= 75,
         "Random: grass rate %.2f%% outside [45,75]", pct(rnd.grass, rnd.ok), 0);
    gate(pct(rnd.cov, rnd.ok) >= 35 && pct(rnd.cov, rnd.ok) <= 70,
         "Random: coverings rate %.2f%% outside [35,70]", pct(rnd.cov, rnd.ok), 0);
    gate(pct(rnd.cracks_on, rnd.ok) >= 30 && pct(rnd.cracks_on, rnd.ok) <= 65,
         "Random: cracks rate %.2f%% outside [30,65]", pct(rnd.cracks_on, rnd.ok), 0);
    gate(pct(rnd.mold_on, rnd.ok) >= 30 && pct(rnd.mold_on, rnd.ok) <= 65,
         "Random: mold rate %.2f%% outside [30,65]", pct(rnd.mold_on, rnd.ok), 0);
    gate(pct(rnd.brick_on, rnd.ok) >= 30 && pct(rnd.brick_on, rnd.ok) <= 65,
         "Random: brick rate %.2f%% outside [30,65]", pct(rnd.brick_on, rnd.ok), 0);
    gate(rnd.sig_viol == 0, "Random: %.0f signature violations",
         (double)rnd.sig_viol, 0);

    /* ---- Random: a materials plan always enables >= 1 variant ---------- */
    {
        apg_request_t req;
        apg_plan_t *plan = malloc(sizeof(*plan));
        unsigned long long s;
        int bad = 0, allmask = 0;
        for (s = 1; s <= 4000; s++) {
            memset(&req, 0, sizeof(req));
            req.tier = APG_TIER_EXTRA;
            req.chaos = APG_CHAOS_FULL;
            req.seed = s;
            if (APG_BuildPlan(&req, plan) != APG_OK)
                continue;
            if (plan->surf_materials && plan->mat_variants == 0)
                bad++;
            if (!plan->surf_materials && plan->mat_variants != 0)
                bad++;
            allmask |= (int)plan->mat_variants;
            memset(&req, 0, sizeof(req));
            req.tier = APG_TIER_EXTRA;
            req.chaos = APG_CHAOS_FULL;
            req.surfaces_sel = APG_SURF_ALL;
            req.seed = s;
            if (APG_BuildPlan(&req, plan) == APG_OK
                && plan->mat_variants != (1u << APG_MATV_COUNT) - 1)
                bad++;
        }
        gate(bad == 0, "variant mask inconsistencies: %.0f", (double)bad, 0);
        gate(allmask == (1u << APG_MATV_COUNT) - 1,
             "not all variants reachable under Random: mask %.0f",
             (double)allmask, 0);
        free(plan);
    }

    /* ---- gate 5: low tiers stay inside their bin caps -------------------
     * Checked on curated-only axes: no shipped preset ever sets them, so
     * every assignment is overlay-chosen (recipe/slice values are accepted
     * preset values and legitimately exceed chaos caps at their own tier). */
    {
        static const int cap_pct[6] = { 40, 60, 80, 100, 100, 100 };
        static const char *const pure_axes[] = {
            "cl_avfx_surface_materials_floor_surfaces_scale",
            "cl_avfx_surface_materials_floor_surfaces_rotation",
            "cl_avfx_surface_materials_floor_surfaces_motion_speed",
            "cl_avfx_surface_materials_wall_surfaces_stretch",
            "cl_avfx_surface_materials_cracks_wall_height",
            "cl_avfx_lightning_branch_decay",
            "cl_avfx_lightning_sky_flash_coverage",
            "cl_avfx_moon_rotation_yaw",
            "cl_avfx_planet_jupiter_lon",
            "cl_avfx_volfog_noise_scale",
            "cl_avfx_volclouds_l2_scale",
            "cl_avfx_spaceships_scale",
        };
        apg_request_t req;
        apg_plan_t *plan = malloc(sizeof(*plan));
        unsigned long long s;
        int tier, viol = 0;
        for (tier = 0; tier <= 2; tier++) {
            for (s = 1; s <= 2000; s++) {
                int k;
                memset(&req, 0, sizeof(req));
                req.tier = tier;
                req.chaos = APG_CHAOS_FULL;
                req.seed = s;
                if (APG_BuildPlan(&req, plan) != APG_OK)
                    continue;
                for (k = 0; k < (int)(sizeof(pure_axes) / sizeof(pure_axes[0])); k++) {
                    const char *v = plan_value(plan, pure_axes[k]);
                    int i, di = -1, count, cap, b, idx = -1;
                    if (!v)
                        continue;
                    for (i = 0; i < APG_DomainCount(); i++)
                        if (!strcmp(APG_DomainName(i), pure_axes[k])) {
                            di = i;
                            break;
                        }
                    if (di < 0) { viol++; continue; }
                    count = APG_DomainBinCount(di);
                    for (b = 0; b < count; b++)
                        if (val_eq(v, APG_DomainBin(di, b))) { idx = b; break; }
                    cap = (count * cap_pct[tier] + 99) / 100;
                    if ((idx < 0 || idx >= cap) && viol++ < 5)
                        printf("[DIST] cap violation t%d %s idx=%d cap=%d\n",
                               tier, pure_axes[k], idx, cap);
                }
            }
        }
        gate(viol == 0, "low-tier bin-cap violations: %.0f", (double)viol, 0);
        free(plan);
    }

    printf("[DIST] RESULT %s (%d checks, %d failures)\n",
           failures ? "FAIL" : "PASS", checks, failures);
    return failures ? 1 : 0;
}
