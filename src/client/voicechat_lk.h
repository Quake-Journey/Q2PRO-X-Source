/*
 * Q2PRO-X Voice: LiveKit integration adapter — C interface.
 *
 * This header is pure C so it can be included from voicechat.c.
 * The implementation (voicechat_lk.cpp) is the only C++ unit in the tree.
 * All LiveKit C++ SDK calls are isolated behind this interface.
 *
 * Control/media networking runs off-thread; vc_lk_frame delivers callbacks
 * on the engine thread. Disconnect schedules confirmed leave without waiting.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

typedef struct {
    void (*on_connected)(const char *room_name);
    void (*on_disconnected)(const char *reason);
    void (*on_participant_join)(const char *identity, const char *display);
    void (*on_participant_leave)(const char *identity);
    void (*on_speaking_changed)(const char *identity, bool speaking);
    /* pcm: interleaved float samples, mono, frames = sample count */
    void (*on_audio_frame)(const char *identity, const float *pcm, int frames);
} vc_lk_callbacks_t;

#ifdef __cplusplus
extern "C" {
#endif

bool vc_lk_init(const vc_lk_callbacks_t *cb);
bool vc_lk_connect(const char *relay_url, const char *room, const char *token);
void vc_lk_disconnect(void);
void vc_lk_frame(void);
void vc_lk_publish_audio(const int16_t *pcm, int frames, int sample_rate);
void vc_lk_set_mic_muted(bool muted);
/* Runtime proof of per-attempt connect ownership (no network involved);
 * appends its log to `log` and returns true on PASS. */
bool vc_lk_lifecycle_selftest(char *log, size_t log_size);
void vc_lk_shutdown(void);
bool vc_lk_exit_handlers_unsafe(void);

#ifdef __cplusplus
}
#endif
