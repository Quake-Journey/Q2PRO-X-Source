/* Exact corner interning within one source BSP triangle. No quantization. */
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
typedef struct { uint32_t key[4], index_plus_one; } q2px_brick_index_slot_t;
static uint32_t q2px_brick_intern(q2px_brick_index_slot_t *slots, uint32_t mask,
                                  const float bc[3], float height,
                                  uint32_t next_index, bool *created)
{
    uint32_t key[4], hash = 2166136261u;
    memcpy(key, bc, 3 * sizeof(float));
    memcpy(key + 3, &height, sizeof(float));
    for (int i = 0; i < 4; i++) { hash ^= key[i]; hash *= 16777619u; hash ^= hash >> 16; }
    for (uint32_t probe = hash & mask;; probe = (probe + 1) & mask) {
        q2px_brick_index_slot_t *slot = &slots[probe];
        if (!slot->index_plus_one) {
            memcpy(slot->key, key, sizeof(key)); slot->index_plus_one = next_index + 1;
            *created = true; return next_index;
        }
        if (!memcmp(slot->key, key, sizeof(key))) {
            *created = false; return slot->index_plus_one - 1;
        }
    }
}
