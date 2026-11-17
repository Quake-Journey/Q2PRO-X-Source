/*
 * Q2PRO-X 1.5 — Full Chaos TZ §6.1: golden-vector dumper.
 *
 * Compiled against the ACCEPTED Reasonable planner core BEFORE any Full-chaos
 * edit, this emits a deterministic corpus of complete plans (request, hash,
 * every assignment, every pick) to stdout.  The captured file is committed as
 * tools/data/avfx_generator_golden_reasonable.txt; the expanded planner must
 * reproduce every vector byte-identically when Chaos=Reasonable and all new
 * family selectors are Random.
 *
 *   gcc -std=c11 -Wall -Werror -I src/client \
 *       tools/gen_avfx_generator_golden_vectors.c \
 *       src/client/avfx_preset_generator_core.c -o golden && golden > file
 */

#include "avfx_preset_generator_core.h"

#include <stdio.h>
#include <string.h>

static const uint64_t seeds[] = {
    0, 1, 42, 424242, 987654321, 2654435761u, 2654440646u, 3908,
    7777, 87596384021ull
};

int main(void)
{
    apg_request_t req;
    apg_plan_t plan;
    int tier, psel, asel, s, i;

    printf("# golden Reasonable vectors — accepted core at branch tip\n");
    printf("# fields: tier psel asel seed -> result hash cost assigns picks\n");
    for (tier = 0; tier < APG_TIER_COUNT; tier++)
    for (psel = 0; psel < APG_PROFILE_SEL_COUNT; psel++)
    for (asel = 0; asel < APG_AIR_SEL_COUNT; asel++)
    for (s = 0; s < (int)(sizeof(seeds) / sizeof(seeds[0])); s++) {
        /* Mirror the checker's replay request EXACTLY: Reasonable chaos with
         * every family selector Random is the dispatch that reaches the frozen
         * legacy path.  (Before 2026-08-23 this tool predated the 9-selector
         * request and left the new fields uninitialised.) */
        memset(&req, 0, sizeof(req));
        req.tier = tier;
        req.chaos = APG_CHAOS_REASONABLE;
        req.profile_sel = psel;
        req.air_sel = asel;
        req.sky_sel = APG_SKY_RANDOM;
        req.celestial_sel = APG_CEL_RANDOM;
        req.atmosphere_sel = APG_ATMO_RANDOM;
        req.surfaces_sel = APG_SURF_RANDOM;
        req.water_sel = APG_WATER_RANDOM;
        req.seed = seeds[s];
        apg_result_t r = APG_BuildPlan(&req, &plan);
        printf("V %d %d %d %llu R%d %016llx %d %d %d\n",
               tier, psel, asel, (unsigned long long)req.seed, (int)r,
               (unsigned long long)plan.hash, plan.cost_total,
               plan.assign_count, plan.pick_count);
        if (r != APG_OK)
            continue;
        for (i = 0; i < plan.pick_count; i++)
            printf("P %s\n", plan.pick_ids[i]);
        for (i = 0; i < plan.assign_count; i++)
            printf("A %s=%s\n", plan.names[i], plan.values[i]);
    }
    return 0;
}
