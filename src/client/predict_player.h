/*
 * predict_player.h — client-side prediction of player-generated sounds
 *
 * Detects jump and landing events in the local movement prediction loop
 * and plays the corresponding sounds immediately, without waiting for the
 * server round-trip.  Suppresses the server-confirmed duplicates.
 *
 * Controlled by: cl_predict_player (0=off, 1=on)
 */
#pragma once

#include "client.h"

/* Call once at startup */
void PredictPlayer_Init(void);

/* Call on disconnect / map change */
void PredictPlayer_Clear(void);

/* Register sound handles — call from CL_RegisterTEntModels() */
void PredictPlayer_RegisterSounds(void);

/*
 * Neutral step-level API for player sound prediction.
 * Works with both modern (PmoveNew) and legacy (PmoveOld) backends.
 */
typedef struct {
    bool    now_on_ground;
    bool    now_jump_held;
    int     waterlevel;
    bool    pre_on_ground;
    bool    pre_jump_held;
    int     pre_vz;         // fixed-point 8x
    unsigned cmdnum;
} predict_step_t;

void PredictPlayer_CheckStep(const predict_step_t *step);

/* Legacy compat wrapper (calls CheckStep internally) */
void PredictPlayer_CheckEvents(const pmove_t *pm, bool pre_on_ground,
                                bool pre_jump_held, int pre_vz,
                                unsigned cmdnum);

/*
 * Returns true if the server entity event `event` for entity `number`
 * should be suppressed because the ghost already played it.
 * Only suppresses EV_FALLSHORT, EV_FALL, EV_FALLFAR for the local player.
 * Call from parse_entity_event() before playing each fall/land sound.
 */
bool PredictPlayer_SuppressEntityEvent(int number, int event);

/*
 * Returns true if an incoming svc_sound for entity `number` on channel
 * `channel` with configstring index `sound_index` should be suppressed
 * because the ghost already played the jump sound.
 * Only suppresses the specific jump sound on CHAN_VOICE for the local player.
 * Call from parse.c before S_ParseStartSound().
 */
bool PredictPlayer_SuppressSound(int number, int channel, int sound_index);
