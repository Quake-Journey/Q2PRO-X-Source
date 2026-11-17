/* Bounded presentation history. No prediction, collision or wire state. */
#ifndef CLIENT_REMOTE_PLAYER_LERP_H
#define CLIENT_REMOTE_PLAYER_LERP_H
#include <stdbool.h>

#define RPL_HISTORY 32
typedef struct {
    int time, frame;
    float origin[3], angles[3];
} rpl_sample_t;
typedef struct {
    rpl_sample_t poses[RPL_HISTORY], positions[RPL_HISTORY];
    int poses_count, positions_count;
    int intervals[16], intervals_count, interval_next;
    float period, nominal, render_time;
    unsigned render_realtime;
    bool rendered;
} rpl_history_t;
typedef struct {
    float origin[3], angles[3], backlerp;
    int frame, oldframe;
} rpl_result_t;

void RPL_Reset(rpl_history_t *, const rpl_sample_t *, float nominal_ms);
void RPL_Push(rpl_history_t *, const rpl_sample_t *);
void RPL_Render(rpl_history_t *, int client_time, unsigned realtime,
                float extra_delay_ms, bool paused, rpl_result_t *);
#endif
