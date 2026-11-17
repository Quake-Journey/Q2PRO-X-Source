/* Exercise the production pose registry (src/client/model_group_registry.h)
 * behind gl_modulate_group_*: player and monster death frames, the frames
 * right next to every death move, static dead bodies and model matching.
 * With --dump it prints the table as JSON for tools/check_model_group.py. */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "../src/client/model_group_registry.h"

static int actor(const char *path)
{
    int a = MG_ActorFromPath(path);
    assert(a);
    return a;
}

static bool covered(const mg_actor_t *a, int frame)
{
    for (int i = 0; i < a->num_deaths; i++)
        if (frame >= a->deaths[i].first && frame <= a->deaths[i].last)
            return true;
    return false;
}

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "--dump")) {
        printf("{\"player\": [%d, %d], \"actors\": [", MG_PLAYER_DEATH_FIRST, MG_PLAYER_DEATH_LAST);
        for (int i = 0; i < MG_NUM_ACTORS; i++) {
            printf("%s{\"path\": \"%s\", \"dead_prop\": %s, \"deaths\": [", i ? ", " : "",
                   mg_actors[i].path, mg_actors[i].dead_prop ? "true" : "false");
            for (int k = 0; k < mg_actors[i].num_deaths; k++)
                printf("%s[%d, %d]", k ? ", " : "", mg_actors[i].deaths[k].first, mg_actors[i].deaths[k].last);
            printf("]}");
        }
        printf("]}\n");
        return 0;
    }

    /* Player: crouched death 173..177, standing 178..197; the last crouch
     * pain frame (172) and every live frame before it stay alive. */
    for (int f = 0; f <= 172; f++)
        assert(!MG_PlayerFrameDead(f));
    for (int f = 173; f <= 197; f++)
        assert(MG_PlayerFrameDead(f));
    assert(!MG_PlayerFrameDead(198));

    /* Insane: two separate death moves; the crawl frames between them and
     * the stand frames 55..116 (an older inventory listed those) are live. */
    int insane = actor("models/monsters/insane/tris.md2");
    assert(!MG_ActorFrameDead(insane, 209));
    for (int f = 210; f <= 226; f++)
        assert(MG_ActorFrameDead(insane, f));
    for (int f = 227; f <= 244; f++)
        assert(!MG_ActorFrameDead(insane, f));
    for (int f = 245; f <= 251; f++)
        assert(MG_ActorFrameDead(insane, f));
    assert(!MG_ActorFrameDead(insane, 252));
    for (int f = 55; f <= 116; f++)
        assert(!MG_ActorFrameDead(insane, f));

    /* Every interval: dead inside, alive right outside unless the next move
     * continues it (e.g. the six soldier deaths are back to back). */
    for (int i = 0; i < MG_NUM_ACTORS; i++) {
        const mg_actor_t *a = &mg_actors[i];
        if (a->dead_prop) {
            for (int f = 0; f < 512; f += 7)
                assert(MG_ActorFrameDead(i + 1, f));
            continue;
        }
        for (int k = 0; k < a->num_deaths; k++) {
            assert(a->deaths[k].first <= a->deaths[k].last);
            assert(MG_ActorFrameDead(i + 1, a->deaths[k].first));
            assert(MG_ActorFrameDead(i + 1, a->deaths[k].last));
            assert(MG_ActorFrameDead(i + 1, a->deaths[k].first - 1) == covered(a, a->deaths[k].first - 1));
            assert(MG_ActorFrameDead(i + 1, a->deaths[k].last + 1) == covered(a, a->deaths[k].last + 1));
        }
        assert(!MG_ActorFrameDead(i + 1, 0) || covered(a, 0));
    }

    /* A flyer explodes: no body, never a corpse. */
    int flyer = actor("models/monsters/flyer/tris.md2");
    for (int f = 0; f < 160; f++)
        assert(!MG_ActorFrameDead(flyer, f));

    /* Static bodies, case-insensitive configstrings, unknown/custom models and
     * the player model under an ordinary index (misc_actor) are not actors. */
    assert(MG_ActorFrameDead(actor("models/deadbods/dude/tris.md2"), 3));
    assert(MG_ActorFrameDead(actor("models/monsters/commandr/tris.md2"), 0));
    assert(MG_ActorFromPath("Models/Monsters/Soldier/TRIS.md2") == actor("models/monsters/soldier/tris.md2"));
    assert(!MG_ActorFromPath("models/monsters/soldier/tris.md3"));
    assert(!MG_ActorFromPath("models/monsters/soldier/tris.md2x"));
    assert(!MG_ActorFromPath("models/monsters/custom/tris.md2"));
    assert(!MG_ActorFromPath("players/male/tris.md2"));
    assert(!MG_ActorFromPath(""));
    assert(!MG_ActorFromPath(NULL));
    assert(!MG_ActorFrameDead(0, 200) && !MG_ActorFrameDead(MG_NUM_ACTORS + 1, 200));

    puts("Model group registry: PASS (player 173..197 incl. crouched, insane 210..226 + 245..251 with live "
         "227..244 and 55..116, every interval edge, flyer, static bodies, path matching)");
    return 0;
}
