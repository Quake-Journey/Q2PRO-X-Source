/*
Q2PRO-X - stencil bit ownership table (engine-free).

The scene depth/stencil buffer is GL_DEPTH24_STENCIL8: eight bits, every one
of them owned.  A bit may have ONE live owner per frame phase; two owners of
one bit are legal only when their phases are disjoint AND the later owner
clears the bit (mask-scoped glClear) before its first use and returns it to
zero before leaving (Codex review 2026-08-29 section 4.2).

Consumers include this header and use the AVFX_STENCIL_OWNER_* names; the
freeze/triangle contract checks every `STENCIL_BIT` define in the refresh
against this table and the phase rule.
*/
#ifndef AVFX_STENCIL_OWNERS_H
#define AVFX_STENCIL_OWNERS_H

#include <stdint.h>

typedef enum {
    STENCIL_PHASE_SKY = 0,       /* celestial sky passes, before the world     */
    STENCIL_PHASE_OBJECT_SHADOW, /* scoped contact shadows before alias CEL */
    STENCIL_PHASE_WORLD,         /* world / entity / reflection replay         */
    STENCIL_PHASE_OVERLAY,       /* AVFX overlays after the alias models       */
    STENCIL_PHASE_COUNT
} avfx_stencil_phase_t;

typedef struct {
    uint8_t     bit;
    const char *owner;           /* the define name in the owning module       */
    int         phase;
    int         scoped_clear;    /* 1 = owner clears the bit before use and    *
                                  * returns it to zero before leaving           */
    int         alias;           /* 1 = another define name of the SAME owner  */
} avfx_stencil_owner_t;

#define AVFX_STENCIL_OWNER_LIQUID_SAMPLE 0x20 /* private reflection target, scoped world sample mask */
#define AVFX_STENCIL_OWNER_SKY            0x01  /* sky.c AVFX_STENCIL_BIT_SKY (SKY phase)          */
#define AVFX_STENCIL_OWNER_PUDDLE_REFLECT 0x02  /* mesh.c Q2PROX_STENCIL_BIT_PUDDLE_REFLECT (WORLD) */
#define AVFX_STENCIL_OWNER_PUDDLE_FACE    0x04  /* mesh.c Q2PROX_STENCIL_BIT_PUDDLE_REFLECT_FACE    */
#define AVFX_STENCIL_OWNER_OBJECT_SHADOW 0x08 /* scoped, returned to zero before CEL */
#define AVFX_STENCIL_OWNER_CEL            0x08  /* mesh.c CEL_STENCIL_BIT (WORLD)                   */
#define AVFX_STENCIL_OWNER_SHIP           0x10  /* main.c AVFX_STENCIL_BIT_SHIP (SKY phase)         */
#define AVFX_STENCIL_OWNER_BLOOD_LIFT     0x10  /* avfx_contact.c CC_STENCIL_BIT_BLOOD_LIFT         *
                                                 * (OVERLAY phase, scoped clear) - shares the SHIP  *
                                                 * bit across disjoint phases                        */

static const avfx_stencil_owner_t avfx_stencil_owners[] = {
    { AVFX_STENCIL_OWNER_LIQUID_SAMPLE, "LIQUID_SAMPLE_STENCIL_BIT", STENCIL_PHASE_WORLD, 1, 0 },
    { AVFX_STENCIL_OWNER_OBJECT_SHADOW, "OBJECT_SHADOW_STENCIL_BIT", STENCIL_PHASE_OBJECT_SHADOW, 1, 0 },
    { AVFX_STENCIL_OWNER_SKY,            "AVFX_STENCIL_BIT_SKY",                  STENCIL_PHASE_SKY,     0, 0 },
    { AVFX_STENCIL_OWNER_PUDDLE_REFLECT, "Q2PROX_STENCIL_BIT_PUDDLE_REFLECT",     STENCIL_PHASE_WORLD,   0, 0 },
    { AVFX_STENCIL_OWNER_PUDDLE_REFLECT, "AVFX_STENCIL_BIT_REFLECT_RECV",         STENCIL_PHASE_WORLD,   0, 1 },
    { AVFX_STENCIL_OWNER_PUDDLE_FACE,    "Q2PROX_STENCIL_BIT_PUDDLE_REFLECT_FACE", STENCIL_PHASE_WORLD,  0, 0 },
    { AVFX_STENCIL_OWNER_CEL,            "CEL_STENCIL_BIT",                       STENCIL_PHASE_WORLD,   0, 0 },
    { AVFX_STENCIL_OWNER_SHIP,           "AVFX_STENCIL_BIT_SHIP",                 STENCIL_PHASE_SKY,     0, 0 },
    { AVFX_STENCIL_OWNER_BLOOD_LIFT,     "CC_STENCIL_BIT_BLOOD_LIFT",             STENCIL_PHASE_OVERLAY, 1, 0 },
};

/* Two owners of one bit must sit in different phases, and the later one must
 * be scoped (clear-before-use, zero-after).  Returns the number of violations. */
static inline int avfx_stencil_owners_violations(void)
{
    const int n = (int)(sizeof(avfx_stencil_owners) / sizeof(avfx_stencil_owners[0]));
    int bad = 0;
    for (int i = 0; i < n; i++)
        for (int j = i + 1; j < n; j++) {
            if (avfx_stencil_owners[i].bit != avfx_stencil_owners[j].bit)
                continue;
            if (avfx_stencil_owners[i].alias || avfx_stencil_owners[j].alias)
                continue;       /* the same owner under a mirror name */
            if (avfx_stencil_owners[i].phase == avfx_stencil_owners[j].phase)
                bad++;
            else if (!avfx_stencil_owners[i].scoped_clear
                     && !avfx_stencil_owners[j].scoped_clear)
                bad++;
        }
    return bad;
}

#endif /* AVFX_STENCIL_OWNERS_H */
