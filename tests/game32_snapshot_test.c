/* Standalone regression test for sparse ClientThink edict synchronization. */

#include "shared/shared.h"
#include "shared/game.h"
#include "game32_bridge_proto.h"
#include "game32_snapshot.h"

#include <stdio.h>
#include <string.h>

static int failures;

#define CHECK(cond, message) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL: %s\n", message); \
        failures++; \
    } \
} while (0)

static void init_records(q2x_g32_edict_pub_t *records, int count)
{
    memset(records, 0, (size_t)count * sizeof(*records));
    for (int i = 0; i < count; i++)
        records[i].ent_index = i;
}

int main(void)
{
    q2x_g32_edict_pub_t current[5];
    q2x_g32_edict_pub_t baseline[5];
    q2x_g32_edict_pub_t dirty[5];

    init_records(current, 5);
    init_records(baseline, 5);

    baseline[1].has_client = current[1].has_client = 1;
    baseline[1].ps.stats[STAT_HEALTH] = 100;
    current[1].ps.stats[STAT_HEALTH] = 200;

    baseline[2].inuse = current[2].inuse = 1;
    baseline[2].solid = SOLID_TRIGGER;
    current[2].solid = SOLID_NOT;
    current[2].svflags = SVF_NOCLIENT;

    int count = Q2X_G32_CollectDirty(current, 4, baseline, 4, dirty);
    CHECK(count == 2, "player and Mega edicts are both published");
    CHECK(dirty[0].ent_index == 1, "player index is preserved");
    CHECK(dirty[1].ent_index == 2, "non-contiguous item index is preserved");
    CHECK(dirty[1].solid == SOLID_NOT, "hidden item state reaches the proxy");

    count = Q2X_G32_CollectDirty(current, 4, baseline, 4, dirty);
    CHECK(count == 0, "unchanged ClientThink does not resend edicts");

    current[4].inuse = 1;
    count = Q2X_G32_CollectDirty(current, 5, baseline, 4, dirty);
    CHECK(count == 1, "newly allocated edict is published");
    CHECK(dirty[0].ent_index == 4, "new edict carries its real index");

    if (failures)
        return 1;
    puts("PASS: game32 sparse snapshot regression");
    return 0;
}
