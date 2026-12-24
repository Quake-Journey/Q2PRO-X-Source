#pragma once

// Observed inventory only. Kept in memory, never added to MVD or network packets.
enum { LO_SHELLS, LO_BULLETS, LO_GRENADES, LO_ROCKETS, LO_CELLS, LO_SLUGS, LO_POOLS };
enum { LO_SSG = 2, LO_CHAINGUN = 4, LO_HAND = 5, LO_BFG = 10, LO_COUNT = 11 };
typedef struct {
    int frame, player, chase, current, picked, picked_icon, bucket;
    bool valid, dead, inventory, warmup, owned[LO_COUNT];
    unsigned acquired[LO_COUNT], sequence;
    int ammo[LO_POOLS];
    byte capacity;
} arena_loadout_t;

#if USE_CLIENT && USE_MVD_CLIENT
void AH_RecordDemoFrame(arena_loadout_t *k, const player_state_t *ps,
                        const cs_remap_t *csr, const configstring_t *cs,
                        int slot, bool tdm, int boxes);
bool MVD_DemoView(int *slot, bool *follow, arena_loadout_t *out);
#endif
