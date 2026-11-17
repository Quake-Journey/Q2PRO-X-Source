/*
 * Q2PRO-X 1.5 — AVFX generator Surface Materials / Wildlife tri-state
 * contract.  Standalone: the planner core has no engine dependency.
 *
 *   gcc -std=c11 -Wall -Werror -I src/client \
 *       tools/test_avfx_generator_surface_presence.c \
 *       src/client/avfx_preset_generator_core.c -o apg_surface_presence
 */

#include "avfx_preset_generator_core.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int checks, failures;

#define CHECK(cond, ...) do {                                   \
        checks++;                                               \
        if (!(cond)) {                                          \
            failures++;                                         \
            printf("[APGPRES] FAIL ");                         \
            printf(__VA_ARGS__);                                \
            printf("\n");                                      \
        }                                                       \
    } while (0)

static const char *value(const apg_plan_t *plan, const char *name)
{
    int i;
    for (i = 0; i < plan->assign_count; i++)
        if (!strcmp(plan->names[i], name))
            return plan->values[i];
    return NULL;
}

static int is_value(const apg_plan_t *plan, const char *name,
                    const char *want)
{
    const char *got = value(plan, name);
    return got && !strcmp(got, want);
}

static int popcount_(unsigned mask)
{
    int n = 0;
    while (mask) {
        n += (int)(mask & 1u);
        mask >>= 1;
    }
    return n;
}

static int same_optional(const char *a, const char *b)
{
    return (!a && !b) || (a && b && !strcmp(a, b));
}

static int carries_drawing(const apg_plan_t *plan)
{
    int i;
    for (i = 0; i < plan->assign_count; i++)
        if (!strncmp(plan->names[i], "cl_avfx_surface_materials_drawing", 35))
            return 1;
    return 0;
}

static void check_material_alphas(const apg_plan_t *plan, int tier, int chaos,
                                  int material_policy, unsigned long long seed)
{
    static const char *const alpha[APG_MATV_COUNT] = {
        "cl_avfx_surface_materials_mold_alpha",
        "cl_avfx_surface_materials_brick_alpha",
        "cl_avfx_surface_materials_cracks_alpha",
        "cl_avfx_surface_materials_greenery_alpha",
        "cl_avfx_surface_materials_wall_water_alpha",
    };
    int i;
    if (material_policy != APG_PRESENCE_ALWAYS)
        return;
    for (i = 0; i < APG_MATV_COUNT; i++)
        if (plan->mat_variants & (1u << i))
            CHECK(is_value(plan, alpha[i], "1"),
                  "active material alpha not 1 t%d c%d bit%d seed%llu",
                  tier, chaos, i, seed);
    if (plan->surf_coverings) {
        CHECK(is_value(plan,
                    "cl_avfx_surface_materials_floor_surfaces_alpha", "1"),
              "floor covering alpha not 1 t%d c%d seed%llu",
              tier, chaos, seed);
        CHECK(is_value(plan,
                    "cl_avfx_surface_materials_wall_surfaces_alpha", "1"),
              "wall covering alpha not 1 t%d c%d seed%llu",
              tier, chaos, seed);
    }
}

static void sweep_specific_policies(void)
{
    static const char *const material_masters[] = {
        "cl_avfx_surface_materials_mold",
        "cl_avfx_surface_materials_brick",
        "cl_avfx_surface_materials_cracks",
        "cl_avfx_surface_materials_greenery",
        "cl_avfx_surface_materials_wall_water",
        "cl_avfx_surface_materials_floor_surfaces",
        "cl_avfx_surface_materials_wall_surfaces",
    };
    apg_plan_t *plan = malloc(sizeof(*plan));
    int tier, chaos, mat, wild, s, i;

    for (chaos = 0; chaos < APG_CHAOS_COUNT; chaos++)
    for (tier = 0; tier < APG_TIER_COUNT; tier++)
    for (mat = 0; mat < APG_PRESENCE_SEL_COUNT; mat++)
    for (wild = 0; wild < APG_PRESENCE_SEL_COUNT; wild++)
    for (s = 1; s <= 32; s++) {
        apg_request_t req;
        apg_result_t result;
        unsigned long long seed = (unsigned long long)s * 1000003u
                                + (unsigned)tier * 1009u
                                + (unsigned)chaos * 101u
                                + (unsigned)mat * 17u + (unsigned)wild;
        memset(&req, 0, sizeof(req));
        req.tier = tier;
        req.chaos = chaos;
        req.surfaces_sel = APG_SURF_RANDOM;
        req.materials_sel = mat;
        req.wildlife_sel = wild;
        req.seed = seed;
        result = APG_BuildPlan(&req, plan);
        CHECK(result == APG_OK,
              "policy build failed t%d c%d m%d w%d seed%llu: %s",
              tier, chaos, mat, wild, seed, plan->err);
        if (result != APG_OK)
            continue;

        CHECK(plan->cost_budget == APG_TierBudget(tier)
              + (mat == APG_PRESENCE_ALWAYS ? 20 : 0)
              + (wild == APG_PRESENCE_ALWAYS ? 30 : 0),
              "explicit Always budget not isolated t%d m%d w%d", tier, mat,
              wild);
        CHECK(!carries_drawing(plan), "Surface Drawing entered a plan");

        if (mat == APG_PRESENCE_ALWAYS) {
            CHECK(plan->surf_materials,
                  "Materials Always inactive t%d c%d seed%llu", tier, chaos,
                  seed);
            CHECK(popcount_(plan->mat_variants) >= 2,
                  "Materials Always has fewer than two variants: mask=%u",
                  plan->mat_variants);
        } else if (mat == APG_PRESENCE_OFF) {
            CHECK(!plan->surf_materials && !plan->surf_coverings
                  && plan->mat_variants == 0,
                  "Materials Off leaked a family t%d c%d seed%llu", tier,
                  chaos, seed);
            for (i = 0; i < 7; i++)
                CHECK(is_value(plan, material_masters[i], "0"),
                      "Materials Off leaked master %s", material_masters[i]);
        }
        check_material_alphas(plan, tier, chaos, mat, seed);

        if (wild == APG_PRESENCE_ALWAYS) {
            CHECK(plan->surf_wildlife
                  && is_value(plan, "cl_avfx_surface_materials", "1")
                  && is_value(plan, "cl_avfx_surface_materials_crawlers", "1")
                  && is_value(plan,
                         "cl_avfx_surface_materials_crawlers_alpha", "1")
                  && is_value(plan,
                         "cl_avfx_surface_materials_crawlers_variant", "1"),
                  "Wildlife Always contract lost t%d c%d seed%llu", tier,
                  chaos, seed);
        } else if (wild == APG_PRESENCE_OFF) {
            CHECK(!plan->surf_wildlife
                  && is_value(plan, "cl_avfx_surface_materials_crawlers", "0"),
                  "Wildlife Off leaked t%d c%d seed%llu", tier, chaos, seed);
        }
    }
    free(plan);
}

static void check_precedence_and_coverage(void)
{
    apg_plan_t a, b;
    apg_request_t req;
    apg_result_t result;

    memset(&req, 0, sizeof(req));
    req.tier = APG_TIER_EXTRA;
    req.chaos = APG_CHAOS_FULL;
    req.surfaces_sel = APG_SURF_ALL;
    req.materials_sel = APG_PRESENCE_OFF;
    req.wildlife_sel = APG_PRESENCE_ALWAYS;
    req.seed = 99173;
    result = APG_BuildPlan(&req, &a);
    CHECK(result == APG_OK && !a.surf_materials && !a.surf_coverings
          && a.surf_wildlife,
          "specific Off/Always did not override Surfaces=All");

    req.surfaces_sel = APG_SURF_OFF;
    req.materials_sel = APG_PRESENCE_ALWAYS;
    req.wildlife_sel = APG_PRESENCE_ALWAYS;
    result = APG_BuildPlan(&req, &a);
    CHECK(result == APG_OK && a.surf_materials && a.surf_wildlife
          && popcount_(a.mat_variants) >= 2,
          "specific Always did not override Surfaces=Off");

    req.surfaces_sel = APG_SURF_RANDOM;
    req.coverage_sel = APG_COVERAGE_RANDOM;
    result = APG_BuildPlan(&req, &a);
    req.coverage_sel = APG_COVERAGE_FULL;
    CHECK(result == APG_OK && APG_BuildPlan(&req, &b) == APG_OK,
          "coverage comparison plans failed");
    CHECK(is_value(&a, "cl_avfx_surface_materials_crawlers_alpha", "1")
          && is_value(&b, "cl_avfx_surface_materials_crawlers_alpha", "1"),
          "coverage changed Wildlife Always opacity");
    CHECK(same_optional(value(&a,
                    "cl_avfx_surface_materials_crawlers_density"),
                        value(&b,
                    "cl_avfx_surface_materials_crawlers_density")),
          "coverage changed wildlife density");
    CHECK(same_optional(value(&a,
                    "cl_avfx_surface_materials_wall_water_coverage"),
                        value(&b,
                    "cl_avfx_surface_materials_wall_water_coverage")),
          "coverage changed wall-runoff coverage");
}

int main(void)
{
    sweep_specific_policies();
    check_precedence_and_coverage();
    printf("[APGPRES] RESULT %s (%d checks, %d failures)\n",
           failures ? "FAIL" : "PASS", checks, failures);
    return failures ? 1 : 0;
}
