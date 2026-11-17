#ifndef Q2X_GAME32_SNAPSHOT_H
#define Q2X_GAME32_SNAPSHOT_H

#include <string.h>

/*
 * Collect arbitrary changed edicts while advancing the last-published baseline.
 * The caller owns all arrays and guarantees current_count records of capacity.
 */
static inline int Q2X_G32_CollectDirty(const q2x_g32_edict_pub_t *current,
                                      int current_count,
                                      q2x_g32_edict_pub_t *baseline,
                                      int baseline_count,
                                      q2x_g32_edict_pub_t *dirty)
{
    int dirty_count = 0;

    if (!current || !baseline || !dirty || current_count <= 0)
        return 0;

    if (baseline_count < 0)
        baseline_count = 0;

    for (int i = 0; i < current_count; i++) {
        if (i >= baseline_count || memcmp(&current[i], &baseline[i], sizeof(current[i])))
            dirty[dirty_count++] = current[i];
        baseline[i] = current[i];
    }

    return dirty_count;
}

#endif /* Q2X_GAME32_SNAPSHOT_H */
