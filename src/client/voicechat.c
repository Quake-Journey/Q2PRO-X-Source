/*
 * Q2PRO-X Voice: client-side voice chat subsystem.
 *
 * State machine: DISABLED → IDLE → PREPARING → CONNECTING → CONNECTED → ERROR
 * Control-plane: HTTP POST /voice/prepare (blocking, background thread)
 * Media-plane:   LiveKit SDK via voicechat_lk.cpp
 * Capture:       OpenAL Soft ALC_EXT_CAPTURE (requires s_started == SS_OAL)
 */

#define CURL_DISABLE_DEPRECATION

#include "client.h"
#include "voicechat.h"
#include "voicechat_lk.h"
#include "sound/sound.h"
#include "sound/qal.h"
#include "system/pthread.h"
#include <stdatomic.h>
#include <curl/curl.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>

/* -------------------------------------------------------------------------
   Constants
   ---------------------------------------------------------------------- */

#define VC_MAX_PARTICIPANTS     32
#define VC_CAPTURE_RATE         48000
#define VC_CAPTURE_FORMAT       AL_FORMAT_MONO16
#define VC_CAPTURE_BUF_FRAMES   4096    // ring buffer size in frames
#define VC_FRAME_SAMPLES        480     // 10 ms at 48 kHz (Opus frame)
#define VC_PREPARE_TIMEOUT_SEC  10L

/* -------------------------------------------------------------------------
   State machine
   ---------------------------------------------------------------------- */

typedef enum {
    VC_DISABLED = 0,
    VC_IDLE,
    VC_PREPARING,
    VC_CONNECTING,
    VC_CONNECTED,
    VC_ERROR,
} vc_state_t;

/* -------------------------------------------------------------------------
   Participant
   ---------------------------------------------------------------------- */

typedef struct {
    char    identity[64];
    char    display[64];
    bool    speaking;
    bool    muted_local;
    bool    rx_logged;
    ALuint  al_source;
} vc_participant_t;

/* -------------------------------------------------------------------------
   Module-level state
   ---------------------------------------------------------------------- */

static vc_state_t       s_state = VC_DISABLED;
static char             s_status_extra[256];    // appended to status string on error
static char             s_room_name[128];       // current connected room
static char             s_room_game_server[128];// canonical game_server the room was derived from
static bool             s_ptt_active;
static unsigned         s_error_time_ms;        // com_localTime when state entered VC_ERROR
static unsigned         s_error_retry_count;    // count of retries attempted since last successful connect

// OpenAL capture
static ALCdevice       *s_cap_device;
static bool             s_mic_open;

// Participants
static vc_participant_t s_participants[VC_MAX_PARTICIPANTS];
static int              s_num_participants;

// Cvars
static cvar_t *vc_enable;
static cvar_t *vc_server;
static cvar_t *vc_relay;
static cvar_t *vc_room_mode;
static cvar_t *vc_room_name;
static cvar_t *vc_autojoin;
static cvar_t *vc_mic_enable;
static cvar_t *vc_ptt_mode;
static cvar_t *vc_vad_threshold;
static cvar_t *vc_input_gain;
static cvar_t *vc_receive_volume;
static cvar_t *vc_deafen;
static cvar_t *vc_display_name;
static cvar_t *vc_mic_device;
static cvar_t *vc_mic_device_list;  // CVAR_ROM, populated at init

// info_name is extern in client.h — no local declaration needed

/* -------------------------------------------------------------------------
   Forward declarations
   ---------------------------------------------------------------------- */

static void vc_start_join(void);
static void vc_do_leave(void);
static void vc_open_capture(void);
/* HF1 round 4 gate: how often a join worker, a capture device and an unmute
 * were really reached (printed by voice_status with +set snd_qualification 1). */
static unsigned vc_hf1_join_starts, vc_hf1_capture_opens, vc_hf1_unmutes;
static void vc_close_capture(void);
static void vc_set_state(vc_state_t next, const char *extra);
static void vc_destroy_participant_audio(vc_participant_t *p);

/* -------------------------------------------------------------------------
   Helpers
   ---------------------------------------------------------------------- */

static const char *vc_state_name(vc_state_t st)
{
    switch (st) {
    case VC_DISABLED:   return "DISABLED";
    case VC_IDLE:       return "IDLE";
    case VC_PREPARING:  return "PREPARING";
    case VC_CONNECTING: return "CONNECTING";
    case VC_CONNECTED:  return "CONNECTED";
    case VC_ERROR:      return "ERROR";
    default:            return "?";
    }
}

/*
 * Canonicalize a raw game-server address string (cls.servername or similar)
 * into a deterministic form suitable for room-identity derivation.
 *
 * Rules (Phase 1 universal-room):
 *   - empty / NULL                  -> "unknown:27910"
 *   - strip leading/trailing spaces
 *   - lowercase ASCII (host names are case-insensitive, game Q2 servers
 *     do not use case as a discriminator)
 *   - if no explicit ':' port separator in the host portion, append :27910
 *     (Quake II default port) so "example.com" and "example.com:27910"
 *     always map to the same voice room
 *   - IPv6 bracketed forms like "[::1]:27910" are preserved: the check for
 *     ':' is restricted to the part after the closing ']' if present
 *
 * The output is written into dst (dst_size bytes). Returns dst for
 * convenience.
 *
 * This is intentionally simple: we do NOT do DNS resolution, alias mapping,
 * or trailing-slash stripping. Two spellings that reach the same server
 * without going through the same string are allowed to land in different
 * voice rooms — that matches the user expectation that the room key is
 * "whatever the client is connected to". But obvious cosmetic drift
 * (case, missing default port, whitespace) is eliminated here.
 */
static char *vc_canon_game_server(char *dst, size_t dst_size, const char *raw)
{
    if (!dst || dst_size < 2)
        return dst;

    if (!raw || !*raw) {
        Q_strlcpy(dst, "unknown:27910", dst_size);
        return dst;
    }

    // Strip leading whitespace.
    while (*raw == ' ' || *raw == '\t')
        raw++;

    // Copy into dst, lowercase ASCII.
    size_t i = 0;
    while (*raw && i + 1 < dst_size) {
        unsigned char c = (unsigned char)*raw++;
        if (c >= 'A' && c <= 'Z')
            c = (unsigned char)(c - 'A' + 'a');
        dst[i++] = (char)c;
    }
    dst[i] = '\0';

    // Strip trailing whitespace.
    while (i > 0 && (dst[i - 1] == ' ' || dst[i - 1] == '\t'))
        dst[--i] = '\0';

    if (i == 0) {
        Q_strlcpy(dst, "unknown:27910", dst_size);
        return dst;
    }

    // Find the tail where a :port separator may appear.
    // For "[::1]:27910" we look for ':' only after ']'.
    // For "host" or "host:port" we scan the whole string.
    const char *port_scan = dst;
    char *bracket_close = strrchr(dst, ']');
    if (bracket_close && bracket_close[1])
        port_scan = bracket_close + 1;
    else if (bracket_close)
        port_scan = bracket_close;  // bare "[::1]" with no port
    if (!strchr(port_scan, ':')) {
        Q_strlcat(dst, ":27910", dst_size);
    }

    return dst;
}

static void vc_set_state(vc_state_t next, const char *extra)
{
    Com_DPrintf("VC: %s -> %s%s%s\n", vc_state_name(s_state), vc_state_name(next),
                extra ? ": " : "", extra ? extra : "");
    s_state = next;
    s_status_extra[0] = '\0';
    if (extra)
        Q_strlcpy(s_status_extra, extra, sizeof(s_status_extra));
    if (next == VC_ERROR)
        s_error_time_ms = com_localTime;
    else if (next == VC_CONNECTED)
        s_error_retry_count = 0;  // healthy state resets the retry counter
}

/* -------------------------------------------------------------------------
   LiveKit callbacks (called by voicechat_lk.cpp)
   ---------------------------------------------------------------------- */

static void lk_on_connected(const char *room)
{
    Q_strlcpy(s_room_name, room, sizeof(s_room_name));
    vc_set_state(VC_CONNECTED, NULL);
    Com_SubsystemPrintf(PRINT_ALL, PRINT_SUBSYSTEM_VOICE, "connected to room \"%s\"\n", room);
    vc_open_capture();
}

static void lk_on_disconnected(const char *reason)
{
    vc_close_capture();
    if (s_state == VC_CONNECTED) {
        // relay drop — auto-reconnect via next VC_Frame tick
        vc_set_state(VC_IDLE, NULL);
        if (vc_enable->integer && vc_autojoin->integer)
            vc_start_join();
    } else {
        vc_set_state(VC_ERROR, reason);
    }
}

static vc_participant_t *vc_find_participant(const char *identity)
{
    for (int i = 0; i < s_num_participants; i++)
        if (!strcmp(s_participants[i].identity, identity))
            return &s_participants[i];
    return NULL;
}

/* Receive playback source of one participant.  Also called by
 * VC_SoundBackendUp when a restarted OpenAL backend needs new sources. */
static void vc_create_participant_audio(vc_participant_t *p)
{
    if (p->al_source || s_started != SS_OAL)
        return;
    qalGetError();
    qalGenSources(1, &p->al_source);
    /* HF1 round 5 (Defect 5): a source the driver refused plays nothing;
     * say so instead of staying silent. */
    if (qalGetError() != AL_NO_ERROR)
        p->al_source = 0;
    if (!p->al_source)
        Com_SubsystemPrintf(PRINT_WARNING, PRINT_SUBSYSTEM_VOICE,
                            "cannot play %s: the sound driver has no free source left "
                            "(lower \"Sound channels\" and restart sound)\n",
                            p->display[0] ? p->display : p->identity);
    if (p->al_source) {
        // Head-relative playback: voice sits "in the listener's head"
        // regardless of in-game camera position/rotation. Without this,
        // the source defaults to world origin and pans as the player
        // moves or turns.
        qalSourcei (p->al_source, AL_SOURCE_RELATIVE, AL_TRUE);
        qalSource3f(p->al_source, AL_POSITION, 0.0f, 0.0f, 0.0f);
        qalSource3f(p->al_source, AL_VELOCITY, 0.0f, 0.0f, 0.0f);
        qalSourcef (p->al_source, AL_ROLLOFF_FACTOR, 0.0f);
        qalSourcef (p->al_source, AL_GAIN, vc_receive_volume->value);
    }
}

static void lk_on_participant_join(const char *identity, const char *display)
{
    /* Idempotent by exact LiveKit identity: the initial room snapshot and a
     * future participant-connected callback may both announce the same
     * participant — that must never create a duplicate entry or leak a
     * second AL source. */
    vc_participant_t *existing = vc_find_participant(identity);
    if (existing) {
        if (display && display[0])
            Q_strlcpy(existing->display, display, sizeof(existing->display));
        return;
    }
    if (s_num_participants >= VC_MAX_PARTICIPANTS) {
        Com_DPrintf("VC: participant limit reached\n");
        return;
    }
    vc_participant_t *p = &s_participants[s_num_participants++];
    memset(p, 0, sizeof(*p));
    Q_strlcpy(p->identity, identity, sizeof(p->identity));
    Q_strlcpy(p->display, display, sizeof(p->display));

    // Phase 1 receive/playback also depends on OpenAL.
    vc_create_participant_audio(p);
    Com_SubsystemPrintf(PRINT_ALL, PRINT_SUBSYSTEM_VOICE, "participant joined: %s (%s)\n", display, identity);
}

static void lk_on_participant_leave(const char *identity)
{
    for (int i = 0; i < s_num_participants; i++) {
        if (!strcmp(s_participants[i].identity, identity)) {
            vc_destroy_participant_audio(&s_participants[i]);
            s_participants[i] = s_participants[--s_num_participants];
            Com_SubsystemPrintf(PRINT_ALL, PRINT_SUBSYSTEM_VOICE, "participant left: %s\n", identity);
            return;
        }
    }
}

static void lk_on_speaking_changed(const char *identity, bool speaking)
{
    vc_participant_t *p = vc_find_participant(identity);
    if (p)
        p->speaking = speaking;
}

static void lk_on_audio_frame(const char *identity, const float *pcm, int frames)
{
    vc_participant_t *p = vc_find_participant(identity);
    if (!p || !pcm || frames <= 0)
        return;
    if (!p->al_source || s_started != SS_OAL) {
        static int warn_nosrc = 0;
        if (warn_nosrc < 3) {
            Com_Printf("VC: participant '%s' has no AL source (dropped)\n", identity);
            warn_nosrc++;
        }
        return;
    }
    if (vc_deafen->integer || p->muted_local)
        return;

    // One-time log per participant: first frame received means the receive
    // path end-to-end is live.
    if (!p->rx_logged) {
        Com_SubsystemPrintf(PRINT_ALL, PRINT_SUBSYSTEM_VOICE, "receiving audio from %s (first frame: %d samples)\n",
                   p->display, frames);
        p->rx_logged = true;
    }

    // Convert float to int16 and queue onto the AL source
    int16_t tmp[960];   // max 20 ms at 48 kHz
    if (frames > (int)(sizeof(tmp) / sizeof(tmp[0])))
        frames = sizeof(tmp) / sizeof(tmp[0]);

    for (int i = 0; i < frames; i++) {
        float s = pcm[i] * vc_receive_volume->value;
        if (s >  1.0f) s =  1.0f;
        if (s < -1.0f) s = -1.0f;
        tmp[i] = (int16_t)(s * 32767.0f);
    }

    // A stalled output device must not accumulate old speech. Each buffer
    // contains at most 20 ms. Resume with fresh audio after an overrun.
    ALint queued = 0, processed = 0;
    qalGetSourcei(p->al_source, AL_BUFFERS_QUEUED, &queued);
    qalGetSourcei(p->al_source, AL_BUFFERS_PROCESSED, &processed);
    if (queued - processed >= 10) {
        qalSourceStop(p->al_source);
        qalGetSourcei(p->al_source, AL_BUFFERS_PROCESSED, &processed);
    }
    while (processed-- > 0) {
        ALuint old = 0;
        qalSourceUnqueueBuffers(p->al_source, 1, &old);
        if (!old)
            return;
        qalDeleteBuffers(1, &old);
        queued--;
    }
    if (queued >= 10)
        return;

    ALuint buf = 0;
    qalGetError();
    qalGenBuffers(1, &buf);
    if (!buf)
        return;
    qalBufferData(buf, AL_FORMAT_MONO16, tmp, frames * sizeof(tmp[0]), VC_CAPTURE_RATE);
    if (qalGetError() == AL_NO_ERROR) {
        qalSourceQueueBuffers(p->al_source, 1, &buf);
        if (qalGetError() == AL_NO_ERROR)
            buf = 0; // the source now owns this buffer
    }
    if (buf) {
        qalDeleteBuffers(1, &buf);
        return;
    }

    ALint state;
    qalGetSourcei(p->al_source, AL_SOURCE_STATE, &state);
    if (state != AL_PLAYING)
        qalSourcePlay(p->al_source);


}

static void vc_destroy_participant_audio(vc_participant_t *p)
{
    if (!p || !p->al_source || s_started != SS_OAL)
        return;

    qalSourceStop(p->al_source);

    ALint queued = 0;
    qalGetSourcei(p->al_source, AL_BUFFERS_QUEUED, &queued);
    while (queued-- > 0) {
        ALuint old = 0;
        qalSourceUnqueueBuffers(p->al_source, 1, &old);
        if (old)
            qalDeleteBuffers(1, &old);
    }

    qalDeleteSources(1, &p->al_source);
    p->al_source = 0;
}

/* -------------------------------------------------------------------------
   OpenAL capture
   ---------------------------------------------------------------------- */

static void vc_open_capture(void)
{
    if (!vc_mic_enable->integer)
        return;
    if (s_started != SS_OAL || !qal_capture_available) {
        Com_SubsystemPrintf(PRINT_ALL, PRINT_SUBSYSTEM_VOICE, "mic unavailable: requires OpenAL\n");
        return;
    }
    if (s_mic_open)
        return;

    // Resolve desired capture device. "(default)" or empty = NULL (system default).
    const char *dev_name = NULL;
    if (vc_mic_device && vc_mic_device->string[0] &&
        strcmp(vc_mic_device->string, "(default)") != 0) {
        dev_name = vc_mic_device->string;
    }

    s_cap_device = qalcCaptureOpenDevice(dev_name, VC_CAPTURE_RATE,
                                          VC_CAPTURE_FORMAT, VC_CAPTURE_BUF_FRAMES);
    if (!s_cap_device) {
        Com_SubsystemPrintf(PRINT_ALL, PRINT_SUBSYSTEM_VOICE, "mic unavailable: no capture device%s%s\n",
                   dev_name ? " (tried: " : "",
                   dev_name ? dev_name : "");
        return;
    }
    qalcCaptureStart(s_cap_device);
    s_mic_open = true;
    vc_hf1_capture_opens++;
    Com_SubsystemPrintf(PRINT_ALL, PRINT_SUBSYSTEM_VOICE, "capture opened: %s (%d Hz)\n",
               dev_name ? dev_name : "(system default)", VC_CAPTURE_RATE);
}

static void vc_close_capture(void)
{
    if (!s_mic_open)
        return;
    qalcCaptureStop(s_cap_device);
    qalcCaptureCloseDevice(s_cap_device);
    s_cap_device = NULL;
    s_mic_open = false;
}

static bool vc_mic_available(void)
{
    return (s_started == SS_OAL && qal_capture_available);
}

/* -------------------------------------------------------------------------
   HTTP control-plane: /voice/prepare
   ---------------------------------------------------------------------- */

typedef struct {
    char *data;
    size_t len;
} vc_buf_t;

static size_t vc_curl_write(void *ptr, size_t size, size_t nmemb, void *ud)
{
    vc_buf_t *b = (vc_buf_t *)ud;
    if (size && nmemb > 65536 / size)
        return 0;
    size_t n = size * nmemb;
    if (n > 65536 - b->len)
        return 0;
    char *tmp = realloc(b->data, b->len + n + 1);
    if (!tmp)
        return 0;
    b->data = tmp;
    memcpy(b->data + b->len, ptr, n);
    b->len += n;
    b->data[b->len] = '\0';
    return n;
}

// Minimal JSON field extractor — finds "key":"value" or "key":value in src.
// Writes into out[outsz]. Returns true on success.
static bool json_get_str(const char *src, const char *key, char *out, size_t outsz)
{
    char needle[64];
    snprintf(needle, sizeof(needle), "\"%s\":", key);
    const char *p = strstr(src, needle);
    if (!p)
        return false;
    p += strlen(needle);
    while (*p == ' ' || *p == '\t') p++;
    if (*p == '"') {
        p++;
        size_t i = 0;
        while (*p && *p != '"' && i + 1 < outsz)
            out[i++] = *p++;
        out[i] = '\0';
        return true;
    }
    // bare value (number / true / false)
    size_t i = 0;
    while (*p && *p != ',' && *p != '}' && *p != ' ' && i + 1 < outsz)
        out[i++] = *p++;
    out[i] = '\0';
    return i > 0;
}

static int vc_prepare_progress(void *arg, curl_off_t a, curl_off_t b,
                               curl_off_t c, curl_off_t d)
{
    (void)a; (void)b; (void)c; (void)d;
    return atomic_load((atomic_bool *)arg) ? 1 : 0;
}

// Synchronous POST — called from a background thread started in vc_start_join.
// Writes result tokens to out_* buffers (caller-provided, 256 bytes each).
// Returns true on success, false on error (fills out_error).
//
// Request body (api_version=1):
//   api_version     : 1
//   game_server     : canonicalized host:port (server mode)
//   player_name     : stable identity base (typically info_name)
//   display_name    : visible room name (vc_display_name or info_name)
//   client_version  : BRAND_VERSION
//   room_mode       : "server" | "manual"
//   manual_room     : required when room_mode="manual"
static bool vc_http_prepare(const char *api_url, atomic_bool *cancelled,
                             const char *game_server, const char *player_name,
                             const char *display_name,
                             const char *room_mode, const char *manual_room,
                             char *out_relay, char *out_room, char *out_token,
                             char *out_error, size_t esz)
{
    CURL *curl = curl_easy_init();
    if (!curl) {
        Q_strlcpy(out_error, "curl_easy_init failed", esz);
        return false;
    }

    char post[768];
    if (manual_room && manual_room[0])
        snprintf(post, sizeof(post),
                 "{\"api_version\":1,"
                 "\"game_server\":\"%s\",\"player_name\":\"%s\","
                 "\"display_name\":\"%s\","
                 "\"client_version\":\"" BRAND_VERSION "\","
                 "\"room_mode\":\"%s\",\"manual_room\":\"%s\"}",
                 game_server, player_name, display_name, room_mode, manual_room);
    else
        snprintf(post, sizeof(post),
                 "{\"api_version\":1,"
                 "\"game_server\":\"%s\",\"player_name\":\"%s\","
                 "\"display_name\":\"%s\","
                 "\"client_version\":\"" BRAND_VERSION "\","
                 "\"room_mode\":\"%s\"}",
                 game_server, player_name, display_name, room_mode);

    char url[512];
    snprintf(url, sizeof(url), "%s/voice/prepare", api_url);

    vc_buf_t body = {0};

    struct curl_slist *headers = NULL;
    headers = curl_slist_append(headers, "Content-Type: application/json");

    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, post);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, vc_curl_write);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, VC_PREPARE_TIMEOUT_SEC);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, VC_PREPARE_TIMEOUT_SEC);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, vc_prepare_progress);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, cancelled);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);

    CURLcode res = curl_easy_perform(curl);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);

    if (res != CURLE_OK) {
        snprintf(out_error, esz, "HTTP error: %s", curl_easy_strerror(res));
        free(body.data);
        return false;
    }

    if (!body.data) {
        Q_strlcpy(out_error, "empty response", esz);
        return false;
    }

    // Check for {"error":...}
    char err_field[256];
    if (json_get_str(body.data, "error", err_field, sizeof(err_field))) {
        snprintf(out_error, esz, "server: %s", err_field);
        free(body.data);
        return false;
    }

    bool ok = json_get_str(body.data, "relay_url", out_relay, 256) &&
              json_get_str(body.data, "room_name",  out_room,  256) &&
              json_get_str(body.data, "token",      out_token, 512);

    if (!ok)
        Q_strlcpy(out_error, "malformed response from /voice/prepare", esz);

    free(body.data);
    return ok;
}

/* -------------------------------------------------------------------------
   Background prepare thread
   ---------------------------------------------------------------------- */

/* An HTTP attempt owns all inputs/results and its curl reference. Cancellation
 * just drops the main-thread owner; no join, shared result slot or live cvar read.
 * Late replies cannot complete a successor. Four OS requests maximum. */
typedef struct {
    char api_url[512], game_server[256], player_name[64], display_name[64];
    char room_mode[16], manual_room[64], relay_override[256];
    char relay[256], room[256], token[512], error[256];
    bool ok;
    atomic_bool done, cancelled;
    atomic_uint refs;
} vc_prepare_args_t;

static vc_prepare_args_t *s_prepare;
static atomic_uint s_prepare_workers;

static void vc_prepare_release(vc_prepare_args_t *a)
{
    if (atomic_fetch_sub(&a->refs, 1) == 1)
        free(a);
}

static void vc_cancel_prepare(void)
{
    vc_prepare_args_t *a = s_prepare;
    s_prepare = NULL;
    if (a) {
        atomic_store(&a->cancelled, true);
        vc_prepare_release(a);
    }
}

static void vc_prepare_work(vc_prepare_args_t *a)
{
    if (!atomic_load(&a->cancelled)) {
        a->ok = vc_http_prepare(a->api_url, &a->cancelled,
                              a->game_server, a->player_name, a->display_name,
                              a->room_mode, a->manual_room,
                              a->relay, a->room, a->token, a->error, sizeof(a->error));
        if (a->ok && a->relay_override[0])
            Q_strlcpy(a->relay, a->relay_override, sizeof(a->relay));
    }
    /* Paired with the reference obtained on the main thread before launch.
     * Global HTTP shutdown cannot dispose curl underneath this request. */
    curl_global_cleanup();
    atomic_store(&a->done, true);
    atomic_fetch_sub(&s_prepare_workers, 1);
    vc_prepare_release(a);
}

#ifdef _WIN32
static unsigned __stdcall vc_prepare_thread(void *arg)
{
    vc_prepare_work(arg);
    return 0;
}
#else
static void *vc_prepare_thread(void *arg)
{
    vc_prepare_work(arg);
    return NULL;
}
#endif

static bool vc_prepare_launch(vc_prepare_args_t *a)
{
    if (atomic_fetch_add(&s_prepare_workers, 1) >= 4) {
        atomic_fetch_sub(&s_prepare_workers, 1);
        return false;
    }
    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) {
        atomic_fetch_sub(&s_prepare_workers, 1);
        return false;
    }
    atomic_init(&a->refs, 2);
    atomic_init(&a->done, false);
    atomic_init(&a->cancelled, false);
#ifdef _WIN32
    uintptr_t thread = _beginthreadex(NULL, 0, vc_prepare_thread, a, 0, NULL);
    if (thread) {
        CloseHandle((HANDLE)thread);
        return true;
    }
#else
    pthread_t thread;
    pthread_attr_t attr;
    if (!pthread_attr_init(&attr)) {
        int rc = pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        if (!rc) rc = pthread_create(&thread, &attr, vc_prepare_thread, a);
        pthread_attr_destroy(&attr);
        if (!rc) return true;
    }
#endif
    curl_global_cleanup();
    atomic_fetch_sub(&s_prepare_workers, 1);
    return false;
}

/* -------------------------------------------------------------------------
   Join / leave
   ---------------------------------------------------------------------- */

static void vc_start_join(void)
{
    if (s_state != VC_IDLE && s_state != VC_ERROR)
        return;

    // Validate room mode
    bool is_manual = !strcmp(vc_room_mode->string, "manual");
    if (!is_manual && cls.state < ca_connected) {
        Com_SubsystemPrintf(PRINT_ALL, PRINT_SUBSYSTEM_VOICE, "not connected to a game server (set vc_room_mode manual or connect first)\n");
        vc_set_state(VC_ERROR, "not connected to game server");
        return;
    }
    if (is_manual && !vc_room_name->string[0]) {
        Com_SubsystemPrintf(PRINT_ALL, PRINT_SUBSYSTEM_VOICE, "vc_room_mode is manual but vc_room_name is empty\n");
        vc_set_state(VC_ERROR, "vc_room_name empty");
        return;
    }

    vc_prepare_args_t *a = calloc(1, sizeof(*a));
    if (!a) {
        vc_set_state(VC_ERROR, "out of memory");
        return;
    }

    // Deterministic room identity: canonicalize the game_server string
    // (lowercase, default port :27910, whitespace trimmed) so that
    // cosmetic spellings don't split a single logical server into
    // multiple voice rooms.
    vc_canon_game_server(a->game_server, sizeof(a->game_server),
                         cls.servername[0] ? cls.servername : NULL);

    // Remember the canonical server this join is tied to so VC_OnServerActive
    // can detect a real server change and bounce cleanly.
    Q_strlcpy(s_room_game_server, a->game_server, sizeof(s_room_game_server));

    // Contract split: player_name = stable identity base, display_name =
    // visible room name. Both fall back to info_name when appropriate.
    const char *info = (info_name && info_name->string && info_name->string[0])
                     ? info_name->string : "unnamed";
    Q_strlcpy(a->player_name, info, sizeof(a->player_name));
    const char *disp =
        (vc_display_name && vc_display_name->string && vc_display_name->string[0])
        ? vc_display_name->string : info;
    Q_strlcpy(a->display_name, disp, sizeof(a->display_name));
    Q_strlcpy(a->room_mode, vc_room_mode->string, sizeof(a->room_mode));
    if (is_manual)
        Q_strlcpy(a->manual_room, vc_room_name->string, sizeof(a->manual_room));
    if (vc_relay->string[0])
        Q_strlcpy(a->relay_override, vc_relay->string, sizeof(a->relay_override));

    Q_strlcpy(a->api_url, vc_server->string, sizeof(a->api_url));
    vc_cancel_prepare();
    vc_hf1_join_starts++;
    if (!vc_prepare_launch(a)) {
        free(a);
        vc_set_state(VC_ERROR, "voice preparation busy or unavailable");
        return;
    }
    s_prepare = a;
    vc_set_state(VC_PREPARING, NULL);
}

static void vc_do_leave(void)
{
    vc_cancel_prepare();
    vc_close_capture();
    vc_lk_disconnect();
    for (int i = 0; i < s_num_participants; i++)
        vc_destroy_participant_audio(&s_participants[i]);
    s_room_name[0] = '\0';
    s_num_participants = 0;
    vc_set_state(VC_IDLE, NULL);
}

/* -------------------------------------------------------------------------
   Commands
   ---------------------------------------------------------------------- */

static void vc_join_f(void)
{
    /* HF1 round 4: "Servers cannot control sound" covers voice chat and the
     * microphone - a server (directly or through text it stored) is refused. */
    if (S_ServerControlCommandRefused())
        return;
    if (!vc_enable->integer) {
        Com_SubsystemPrintf(PRINT_ALL, PRINT_SUBSYSTEM_VOICE, "disabled (set vc_enable 1 first)\n");
        return;
    }
    vc_start_join();
}

static void vc_leave_f(void)
{
    /* HF1 round 4: "Servers cannot control sound" covers voice chat and the
     * microphone - a server (directly or through text it stored) is refused. */
    if (S_ServerControlCommandRefused())
        return;
    if (s_state == VC_IDLE || s_state == VC_DISABLED)
        return;
    vc_do_leave();
}

static void vc_toggle_f(void)
{
    /* HF1 round 4: "Servers cannot control sound" covers voice chat and the
     * microphone - a server (directly or through text it stored) is refused. */
    if (S_ServerControlCommandRefused())
        return;
    if (s_state == VC_CONNECTED || s_state == VC_PREPARING || s_state == VC_CONNECTING)
        vc_leave_f();
    else
        vc_join_f();
}

static void vc_reconnect_f(void)
{
    /* HF1 round 4: "Servers cannot control sound" covers voice chat and the
     * microphone - a server (directly or through text it stored) is refused. */
    if (S_ServerControlCommandRefused())
        return;
    if (!vc_enable->integer) {
        Com_SubsystemPrintf(PRINT_ALL, PRINT_SUBSYSTEM_VOICE, "disabled (set vc_enable 1 first)\n");
        return;
    }
    // Tear down any existing session and start a fresh join. Useful after
    // relay/token-service restarts, server change not detected automatically,
    // or when a user wants a clean slate without toggling vc_enable.
    if (s_state == VC_CONNECTED || s_state == VC_CONNECTING ||
        s_state == VC_PREPARING)
        vc_do_leave();
    s_error_retry_count = 0;
    vc_start_join();
}

static void vc_ptt_down_f(void)
{
    /* HF1 round 4: "Servers cannot control sound" covers voice chat and the
     * microphone - a server (directly or through text it stored) is refused. */
    if (S_ServerControlCommandRefused())
        return;
    if (s_state != VC_CONNECTED)
        return;
    s_ptt_active = true;
    vc_hf1_unmutes++;
    vc_lk_set_mic_muted(false);
}

static void vc_ptt_up_f(void)
{
    /* HF1 round 4: "Servers cannot control sound" covers voice chat and the
     * microphone - a server (directly or through text it stored) is refused. */
    if (S_ServerControlCommandRefused())
        return;
    s_ptt_active = false;
    vc_lk_set_mic_muted(true);
}

static void vc_deafen_toggle_f(void)
{
    /* HF1 round 4: "Servers cannot control sound" covers voice chat and the
     * microphone - a server (directly or through text it stored) is refused. */
    if (S_ServerControlCommandRefused())
        return;
    Cvar_SetInteger(vc_deafen, !vc_deafen->integer, FROM_CONSOLE);
    Com_SubsystemPrintf(PRINT_ALL, PRINT_SUBSYSTEM_VOICE, "deafen %s\n", vc_deafen->integer ? "ON" : "OFF");
}

static void vc_mic_toggle_f(void)
{
    /* HF1 round 4: "Servers cannot control sound" covers voice chat and the
     * microphone - a server (directly or through text it stored) is refused. */
    if (S_ServerControlCommandRefused())
        return;
    Cvar_SetInteger(vc_mic_enable, !vc_mic_enable->integer, FROM_CONSOLE);
    Com_SubsystemPrintf(PRINT_ALL, PRINT_SUBSYSTEM_VOICE, "mic %s\n", vc_mic_enable->integer ? "enabled" : "disabled");
    if (s_state == VC_CONNECTED) {
        if (vc_mic_enable->integer)
            vc_open_capture();
        else
            vc_close_capture();
    }
}

static void vc_mic_list_f(void)
{
    const ALCchar *cur = vc_mic_device ? vc_mic_device->string : "";
    const ALCchar *def = QAL_GetDefaultCaptureDevice();

    Com_SubsystemPrintf(PRINT_ALL, PRINT_SUBSYSTEM_VOICE, "current vc_mic_device = \"%s\"\n",
               cur[0] ? cur : "(empty)");
    Com_SubsystemPrintf(PRINT_ALL, PRINT_SUBSYSTEM_VOICE, "Windows default capture = %s\n",
               (def && *def) ? def : "(unknown)");
    Com_SubsystemPrintf(PRINT_ALL, PRINT_SUBSYSTEM_VOICE, "available capture devices:\n");
    Com_Printf("  [0] (default) -- follows Windows sound settings%s%s%s\n",
               (def && *def) ? " [" : "",
               (def && *def) ? def : "",
               (def && *def) ? "]" : "");

    const ALCchar *list = QAL_EnumerateCaptureDevices();
    if (!list || !*list) {
        Com_Printf("  (no other devices enumerated; ALC_EXT_CAPTURE unavailable)\n");
        return;
    }
    int i = 1;
    int cur_index = -1;
    while (*list) {
        bool is_cur = cur[0] && !strcmp(cur, list);
        if (is_cur) cur_index = i;
        Com_Printf("  [%d]%s %s\n", i, is_cur ? " *" : "  ", list);
        list += strlen(list) + 1;
        i++;
    }
    if (cur_index > 0)
        Com_SubsystemPrintf(PRINT_ALL, PRINT_SUBSYSTEM_VOICE, "* = currently selected (index %d)\n", cur_index);
    else if (!strcmp(cur, "(default)") || !cur[0])
        Com_SubsystemPrintf(PRINT_ALL, PRINT_SUBSYSTEM_VOICE, "currently using system default (index 0)\n");
    Com_Printf("Usage: voice_mic_pick <index>   (0 = system default, 1..%d = specific device)\n",
               i - 1);
}

static void vc_mic_pick_f(void)
{
    /* HF1 round 4: "Servers cannot control sound" covers voice chat and the
     * microphone - a server (directly or through text it stored) is refused. */
    if (S_ServerControlCommandRefused())
        return;
    if (Cmd_Argc() < 2) {
        // No argument: show current selection instead of usage.
        vc_mic_list_f();
        return;
    }
    int want = atoi(Cmd_Argv(1));
    if (want == 0) {
        Cvar_Set("vc_mic_device", "(default)");
        const ALCchar *def = QAL_GetDefaultCaptureDevice();
        Com_SubsystemPrintf(PRINT_ALL, PRINT_SUBSYSTEM_VOICE, "vc_mic_device = (default) -> %s\n",
                   (def && *def) ? def : "system default");
        return;
    }
    const ALCchar *list = QAL_EnumerateCaptureDevices();
    int i = 1;
    while (list && *list) {
        if (i == want) {
            Cvar_Set("vc_mic_device", list);
            Com_SubsystemPrintf(PRINT_ALL, PRINT_SUBSYSTEM_VOICE, "vc_mic_device = \"%s\"\n", list);
            return;
        }
        list += strlen(list) + 1;
        i++;
    }
    Com_SubsystemPrintf(PRINT_ALL, PRINT_SUBSYSTEM_VOICE, "index %d out of range (0..%d). Run voice_mic_list for names.\n",
               want, i - 1);
}

static void vc_rebuild_mic_list(void)
{
    if (!vc_mic_device_list)
        return;
    char buf[4096];
    size_t off = 0;
    off += Q_scnprintf(buf + off, sizeof(buf) - off, "\"(default)\"");

    int count = 0;
    const ALCchar *list = QAL_EnumerateCaptureDevices();
    if (!list)
        Com_SubsystemPrintf(PRINT_ALL, PRINT_SUBSYSTEM_VOICE, "mic enumeration unavailable (ALC_EXT_CAPTURE not loaded)\n");

    // Also track whether current vc_mic_device value matches any device
    bool current_matches = !vc_mic_device ||
                           !strcmp(vc_mic_device->string, "(default)") ||
                           vc_mic_device->string[0] == '\0';

    while (list && *list && off + 2 < sizeof(buf)) {
        Com_SubsystemPrintf(PRINT_ALL, PRINT_SUBSYSTEM_VOICE, "mic device [%d]: %s\n", count + 1, list);
        off += Q_scnprintf(buf + off, sizeof(buf) - off, " \"%s\"", list);
        if (vc_mic_device && !strcmp(vc_mic_device->string, list))
            current_matches = true;
        list += strlen(list) + 1;
        count++;
    }
    Cvar_SetByVar(vc_mic_device_list, buf, FROM_CODE);
    Com_SubsystemPrintf(PRINT_ALL, PRINT_SUBSYSTEM_VOICE, "mic list built (%d extra device%s + default); raw: %s\n",
               count, count == 1 ? "" : "s", buf);

    // If persisted value is not in current list (stale from old session /
    // different OS sound setup), snap back to "(default)" so the strings
    // widget can find a match on menu open.
    /* HF1: only a real device list can prove the saved microphone is gone.
     * While capture is unavailable (sound starting, software engine) the
     * saved choice is kept. */
    if (list && !current_matches && vc_mic_device) {
        Com_SubsystemPrintf(PRINT_ALL, PRINT_SUBSYSTEM_VOICE, "mic device \"%s\" not found in current list; resetting to (default)\n",
                   vc_mic_device->string);
        Cvar_SetByVar(vc_mic_device, "(default)", FROM_CODE);
    }
}

/* HF1 local qualification: a synthetic participant whose 440 Hz tone goes
 * through the real receive path (lk_on_participant_join/lk_on_audio_frame),
 * with no network, room or microphone.  `voice_rx_fixture <seconds>` starts
 * it, `voice_rx_fixture 0` removes the participant.  Session-only. */
#define VC_RX_FIXTURE_ID    "hf1-rx-fixture"
static struct {
    bool        active;
    unsigned    start_ms;
    unsigned    until_ms;
    uint64_t    fed;
    double      phase;
    unsigned    rejoin_at_ms;   // `rejoin`: leave + join + feed in one frame at half time
} s_rx_fixture;

static void vc_rx_fixture_tick(void)
{
    if (!s_rx_fixture.active)
        return;
    unsigned now = Sys_Milliseconds();
    if ((int)(now - s_rx_fixture.until_ms) >= 0) {
        lk_on_participant_leave(VC_RX_FIXTURE_ID);
        Com_Printf("VCRX: done, %llu frames fed\n", (unsigned long long)s_rx_fixture.fed);
        s_rx_fixture.active = false;
        return;
    }
    if (s_rx_fixture.rejoin_at_ms && (int)(now - s_rx_fixture.rejoin_at_ms) >= 0) {
        /* The playing participant drops and comes back within one frame: its
         * source is deleted and the next one created with the same name
         * (Fable review S1); feeding continues below in the same tick. */
        s_rx_fixture.rejoin_at_ms = 0;
        lk_on_participant_leave(VC_RX_FIXTURE_ID);
        lk_on_participant_join(VC_RX_FIXTURE_ID, "HF1 fixture");
        vc_participant_t *p = vc_find_participant(VC_RX_FIXTURE_ID);
        Com_Printf("VCRX: rejoined at %u ms, source %u\n", now - s_rx_fixture.start_ms, p ? p->al_source : 0);
    }
    uint64_t due = (uint64_t)(now - s_rx_fixture.start_ms) * (VC_CAPTURE_RATE / 1000);
    float pcm[VC_FRAME_SAMPLES];
    int batches = 0;
    while (s_rx_fixture.fed + VC_FRAME_SAMPLES <= due && batches++ < 20) {
        for (int i = 0; i < VC_FRAME_SAMPLES; i++) {
            pcm[i] = 0.25f * (float)sin(s_rx_fixture.phase);
            s_rx_fixture.phase += 2.0 * 3.14159265358979323846 * 440.0 / VC_CAPTURE_RATE;
        }
        s_rx_fixture.phase = fmod(s_rx_fixture.phase, 2.0 * 3.14159265358979323846);
        lk_on_audio_frame(VC_RX_FIXTURE_ID, pcm, VC_FRAME_SAMPLES);
        s_rx_fixture.fed += VC_FRAME_SAMPLES;
    }
}

static void vc_rx_fixture_f(void)
{
    /* HF1 round 4: "Servers cannot control sound" covers voice chat and the
     * microphone - a server (directly or through text it stored) is refused. */
    if (S_ServerControlCommandRefused())
        return;
    if (Cmd_FromConfigOrRemote()) {
        Com_WPrintf("voice_rx_fixture: qualification fixture, refused from a config file or a server\n");
        return;
    }
    float seconds = Cmd_Argc() > 1 ? atof(Cmd_Argv(1)) : 5.0f;
    /* HF1 round 5 (Defect 5 gate): `participants N` - N-1 silent participants
     * join first, the tone participant last, so the room is full and the last
     * one needs the last free source. */
    int participants = 1;
    for (int i = 2; i + 1 < Cmd_Argc(); i++)
        if (!strcmp(Cmd_Argv(i), "participants"))
            participants = Q_clip(atoi(Cmd_Argv(i + 1)), 1, VC_MAX_PARTICIPANTS);
    if (seconds <= 0) {
        if (s_rx_fixture.active)
            lk_on_participant_leave(VC_RX_FIXTURE_ID);
        for (int i = 1; i < VC_MAX_PARTICIPANTS; i++)
            if (vc_find_participant(va("hf1-fixture-extra-%d", i)))
                lk_on_participant_leave(va("hf1-fixture-extra-%d", i));
        s_rx_fixture.active = false;
        Com_Printf("VCRX: stopped, %llu frames fed\n", (unsigned long long)s_rx_fixture.fed);
        return;
    }
    if (!s_rx_fixture.active) {
        int with_source = 0;
        for (int i = 1; i < participants; i++) {
            const char *id = va("hf1-fixture-extra-%d", i);
            lk_on_participant_join(id, va("HF1 fixture %d", i));
            vc_participant_t *x = vc_find_participant(id);
            with_source += x && x->al_source;
        }
        if (participants > 1)
            Com_Printf("VCRX: %d silent participants joined, %d of them have a sound source\n",
                       participants - 1, with_source);
        lk_on_participant_join(VC_RX_FIXTURE_ID, "HF1 fixture");
    }
    vc_participant_t *p = vc_find_participant(VC_RX_FIXTURE_ID);
    s_rx_fixture.active = p != NULL;
    s_rx_fixture.start_ms = Sys_Milliseconds();
    s_rx_fixture.until_ms = s_rx_fixture.start_ms + (unsigned)(seconds * 1000.0f);
    s_rx_fixture.fed = 0;
    s_rx_fixture.rejoin_at_ms = (Cmd_Argc() > 2 && !strcmp(Cmd_Argv(2), "rejoin"))
                                ? s_rx_fixture.start_ms + (unsigned)(seconds * 500.0f) : 0;
    Com_Printf("VCRX: %s for %.1f s, source %u, backend %d\n",
               p ? "feeding" : "no participant slot", seconds,
               p ? p->al_source : 0, (int)s_started);
}

/* Codex B3 harness: per-attempt connect completion ownership, no network.
 * Refused while a real session is up so the attempt registry is free. */
static void vc_lifecycle_fixture_f(void)
{
    /* HF1 round 4: "Servers cannot control sound" covers voice chat and the
     * microphone - a server (directly or through text it stored) is refused. */
    if (S_ServerControlCommandRefused())
        return;
    if (s_state == VC_CONNECTED || s_state == VC_CONNECTING || s_state == VC_PREPARING) {
        Com_Printf("VCFIX: refuse - a live voice session owns the connect attempt\n");
        return;
    }
    char log[1024];
    bool ok = vc_lk_lifecycle_selftest(log, sizeof(log));
    Com_Printf("%s", log);
    Com_Printf("VCFIX RESULT: %s\n", ok ? "PASS" : "FAIL");
}

static void vc_status_f(void)
{
    Com_Printf("Voice status: %s\n", VC_GetStatusString());
    if (S_QualificationFixtures())
        Com_Printf("  HF1 counters: join starts %u, capture opens %u, unmutes %u\n",
                   vc_hf1_join_starts, vc_hf1_capture_opens, vc_hf1_unmutes);
    Com_Printf("  state:     %s\n", vc_state_name(s_state));
    Com_Printf("  room mode: %s\n", vc_room_mode->string);

    // Room-identity side: what we asked for and what the server gave us.
    const char *room = s_room_name[0] ? s_room_name : "(none)";
    const char *srv  = s_room_game_server[0] ? s_room_game_server : "(none)";
    Com_Printf("  game srv:  %s\n", srv);
    Com_Printf("  room:      %s\n", room);
    if (!strcmp(vc_room_mode->string, "manual"))
        Com_Printf("  manual:    \"%s\"\n",
                   vc_room_name->string[0] ? vc_room_name->string : "(empty)");
    Com_Printf("  backend:   %s\n", vc_server->string);

    // Mic / transmit side.
    Com_Printf("  mic enable: %s\n", vc_mic_enable->integer ? "yes" : "no");
    Com_Printf("  mic device: %s\n",
               vc_mic_device->string[0] ? vc_mic_device->string : "(default)");
    Com_Printf("  ptt mode:  %s%s\n",
               vc_ptt_mode->integer ? "push-to-talk" : "VAD",
               s_ptt_active && vc_mic_enable->integer ? "  [TX ACTIVE]" : "");

    // Participants.
    Com_Printf("  participants: %d\n", s_num_participants);
    for (int i = 0; i < s_num_participants; i++) {
        vc_participant_t *p = &s_participants[i];
        Com_Printf("    [%d] %s (%s)%s%s\n", i, p->display, p->identity,
                   p->speaking ? " [speaking]" : "",
                   p->muted_local ? " [muted]" : "");
    }

    if (s_state == VC_ERROR)
        Com_Printf("  last error: %s (retry %u/3)\n",
                   s_status_extra[0] ? s_status_extra : "(unknown)",
                   s_error_retry_count);
    if (s_state == VC_CONNECTED && s_started != SS_OAL)
        Com_Printf("  WARNING: voice tx/rx unavailable — Phase 1 requires OpenAL backend\n");
    else if (s_state == VC_CONNECTED && !vc_mic_available())
        Com_Printf("  WARNING: mic unavailable — requires OpenAL capture\n");
}

// voice_defaults: reset the user-facing voice cvars back to the current
// hosted Phase 1 baseline. Voice-only — does NOT touch any non-voice
// Q2PRO-X settings and does NOT touch vc_relay (advanced/debug override,
// intentionally left alone per product policy). FROM_CONSOLE is used so
// the scoped Q2PRO-X config autosave dirty-bit fires on the GLOBAL-scoped
// voice cvars; vc_enable going to 0 naturally tears down any active
// session on the next VC_Frame via the existing state machine.
static void vc_defaults_f(void)
{
    /* HF1 round 4: "Servers cannot control sound" covers voice chat and the
     * microphone - a server (directly or through text it stored) is refused. */
    if (S_ServerControlCommandRefused())
        return;
    Cvar_SetByVar(vc_enable,          "0",                             FROM_CONSOLE);
    Cvar_SetByVar(vc_autojoin,        "0",                             FROM_CONSOLE);
    Cvar_SetByVar(vc_server,          "https://voice-api.q2pro-x.com", FROM_CONSOLE);
    Cvar_SetByVar(vc_room_mode,       "server",                        FROM_CONSOLE);
    Cvar_SetByVar(vc_room_name,       "",                              FROM_CONSOLE);
    Cvar_SetByVar(vc_mic_enable,      "0",                             FROM_CONSOLE);
    Cvar_SetByVar(vc_ptt_mode,        "1",                             FROM_CONSOLE);
    Cvar_SetByVar(vc_vad_threshold,   "0.02",                          FROM_CONSOLE);
    Cvar_SetByVar(vc_input_gain,      "1.0",                           FROM_CONSOLE);
    Cvar_SetByVar(vc_receive_volume,  "1.0",                           FROM_CONSOLE);
    Cvar_SetByVar(vc_deafen,          "0",                             FROM_CONSOLE);
    Cvar_SetByVar(vc_display_name,    "",                              FROM_CONSOLE);
    Cvar_SetByVar(vc_mic_device,      "(default)",                     FROM_CONSOLE);

    Com_SubsystemPrintf(PRINT_ALL, PRINT_SUBSYSTEM_VOICE, "settings reset to hosted defaults (13 cvars). "
               "vc_relay left untouched (advanced/debug override).\n");
}

/* -------------------------------------------------------------------------
   Capture tick (called each frame while connected)
   ---------------------------------------------------------------------- */

static void vc_tick_capture(void)
{
    if (!s_mic_open)
        return;

    bool transmit;
    if (vc_ptt_mode->integer == 1) {
        transmit = s_ptt_active;
    } else {
        // VAD mode: always read, threshold applied in publish
        transmit = true;
    }

    if (s_started != SS_OAL || !qal_capture_available) {
        vc_close_capture();     // backend went away without telling us
        return;
    }

    ALCint available = QAL_GetCaptureSamples(s_cap_device);
    if (available < VC_FRAME_SAMPLES)
        return;

    int16_t pcm[VC_FRAME_SAMPLES];
    qalcCaptureSamples(s_cap_device, pcm, VC_FRAME_SAMPLES);

    if (!transmit)
        return;

    if (vc_ptt_mode->integer == 0) {
        // RMS VAD with hangover.
        // Without hangover, inter-syllable dips below the threshold would
        // drop frames mid-word, producing the classic "words getting cut"
        // symptom. We keep transmitting for VC_VAD_HANGOVER_FRAMES after
        // the last above-threshold frame — ~300 ms at 48 kHz / 10 ms frames.
        static int s_vad_hangover = 0;
        enum { VC_VAD_HANGOVER_FRAMES = 30 };

        float sum = 0.0f;
        for (int i = 0; i < VC_FRAME_SAMPLES; i++) {
            float s = pcm[i] / 32768.0f;
            sum += s * s;
        }
        float rms = sqrtf(sum / VC_FRAME_SAMPLES);

        if (rms >= vc_vad_threshold->value) {
            s_vad_hangover = VC_VAD_HANGOVER_FRAMES;
        } else if (s_vad_hangover > 0) {
            s_vad_hangover--;
        } else {
            return;
        }
    }

    // Apply gain
    if (vc_input_gain->value != 1.0f) {
        for (int i = 0; i < VC_FRAME_SAMPLES; i++) {
            float s = (pcm[i] / 32768.0f) * vc_input_gain->value;
            if (s >  1.0f) s =  1.0f;
            if (s < -1.0f) s = -1.0f;
            pcm[i] = (int16_t)(s * 32767.0f);
        }
    }

    vc_lk_publish_audio(pcm, VC_FRAME_SAMPLES, VC_CAPTURE_RATE);
}

/* -------------------------------------------------------------------------
   Public API
   ---------------------------------------------------------------------- */

void VC_Init(void)
{
    int global_flag = CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL;

    vc_enable          = Cvar_Get("vc_enable",         "0",                       global_flag);
    vc_autojoin        = Cvar_Get("vc_autojoin",        "0",                       global_flag);
    vc_server          = Cvar_Get("vc_server",          "https://voice-api.q2pro-x.com", global_flag);
    // vc_relay intentionally stays plain CVAR_ARCHIVE: it is an
    // advanced/debug relay override, not exposed in the voice menu, and
    // not part of the normal hosted user experience. It can still be set
    // from the console and will persist through the legacy archive path.
    vc_relay           = Cvar_Get("vc_relay",           "",                        CVAR_ARCHIVE);
    vc_room_mode       = Cvar_Get("vc_room_mode",       "server",                  global_flag);
    vc_room_name       = Cvar_Get("vc_room_name",       "",                        global_flag);
    vc_mic_enable      = Cvar_Get("vc_mic_enable",      "0",                       global_flag);
    vc_ptt_mode        = Cvar_Get("vc_ptt_mode",        "1",                       global_flag);
    vc_vad_threshold   = Cvar_Get("vc_vad_threshold",   "0.02",                    global_flag);
    vc_input_gain      = Cvar_Get("vc_input_gain",      "1.0",                     global_flag);
    vc_receive_volume  = Cvar_Get("vc_receive_volume",  "1.0",                     global_flag);
    vc_deafen         = Cvar_Get("vc_deafen",          "0",                       global_flag);
    vc_display_name    = Cvar_Get("vc_display_name",    "",                        global_flag);
    vc_mic_device      = Cvar_Get("vc_mic_device",      "(default)",               global_flag);
    vc_mic_device_list = Cvar_Get("vc_mic_device_list", "\"(default)\"",           CVAR_ROM);
    vc_rebuild_mic_list();

    Cmd_AddCommand("voice_join",          vc_join_f);
    Cmd_AddCommand("voice_leave",         vc_leave_f);
    Cmd_AddCommand("voice_toggle",        vc_toggle_f);
    Cmd_AddCommand("voice_reconnect",     vc_reconnect_f);
    Cmd_AddCommand("+voiceptt",           vc_ptt_down_f);
    Cmd_AddCommand("-voiceptt",           vc_ptt_up_f);
    Cmd_AddCommand("voice_deafen_toggle", vc_deafen_toggle_f);
    Cmd_AddCommand("voice_mic_toggle",    vc_mic_toggle_f);
    Cmd_AddCommand("voice_status",        vc_status_f);
    Cmd_AddCommand("voice_lifecycle_fixture", vc_lifecycle_fixture_f);
    /* HF1 (Fable review round 2, B1R): only in a process started with
     * `+set snd_qualification 1`. */
    if (S_QualificationFixtures())
        Cmd_AddCommand("voice_rx_fixture", vc_rx_fixture_f);
    Cmd_AddCommand("voice_mic_list",      vc_mic_list_f);
    Cmd_AddCommand("voice_mic_pick",      vc_mic_pick_f);
    Cmd_AddCommand("voice_defaults",      vc_defaults_f);

    static const vc_lk_callbacks_t cbs = {
        .on_connected        = lk_on_connected,
        .on_disconnected     = lk_on_disconnected,
        .on_participant_join = lk_on_participant_join,
        .on_participant_leave= lk_on_participant_leave,
        .on_speaking_changed = lk_on_speaking_changed,
        .on_audio_frame      = lk_on_audio_frame,
    };
    vc_lk_init(&cbs);

    s_state = vc_enable->integer ? VC_IDLE : VC_DISABLED;
    Com_DPrintf("VC_Init: state = %s\n", vc_state_name(s_state));
}

void VC_Shutdown(void)
{
    if (s_state == VC_CONNECTED || s_state == VC_CONNECTING || s_state == VC_PREPARING)
        vc_do_leave();

    vc_cancel_prepare();
    vc_lk_shutdown();

    Cmd_RemoveCommand("voice_join");
    Cmd_RemoveCommand("voice_leave");
    Cmd_RemoveCommand("voice_toggle");
    Cmd_RemoveCommand("voice_reconnect");
    Cmd_RemoveCommand("+voiceptt");
    Cmd_RemoveCommand("-voiceptt");
    Cmd_RemoveCommand("voice_deafen_toggle");
    Cmd_RemoveCommand("voice_mic_toggle");
    Cmd_RemoveCommand("voice_status");
    Cmd_RemoveCommand("voice_lifecycle_fixture");
    Cmd_RemoveCommand("voice_rx_fixture");
    Cmd_RemoveCommand("voice_mic_list");
    Cmd_RemoveCommand("voice_mic_pick");
    Cmd_RemoveCommand("voice_defaults");

    s_state = VC_DISABLED;
}

void VC_Frame(int msec)
{
    (void)msec;

    vc_rx_fixture_tick();   // HF1 qualification fixture; inert unless started

    // Master switch — transition DISABLED <-> IDLE on cvar change
    if (!vc_enable->integer) {
        if (s_state != VC_DISABLED) {
            if (s_state == VC_CONNECTED || s_state == VC_CONNECTING || s_state == VC_PREPARING)
                vc_do_leave();
            vc_set_state(VC_DISABLED, NULL);
        }
        return;
    }
    if (s_state == VC_DISABLED) {
        vc_set_state(VC_IDLE, NULL);
        /* HF1 round 6: switched on in this session - sound keeps sources
         * free for voices (restarts once if it started without them). */
        S_VoiceChatSwitchedOn();
    }

    /* All SDK callbacks are delivered here, on the engine thread. */
    vc_lk_frame();

    if (s_state == VC_PREPARING && s_prepare && atomic_load(&s_prepare->done)) {
        vc_prepare_args_t *a = s_prepare;
        s_prepare = NULL;
        if (a->ok) {
            vc_set_state(VC_CONNECTING, NULL);
            if (!vc_lk_connect(a->relay, a->room, a->token))
                vc_set_state(VC_ERROR, "LiveKit connect unavailable");
        } else {
            Com_SubsystemPrintf(PRINT_ALL, PRINT_SUBSYSTEM_VOICE, "prepare failed: %s\n", a->error);
            vc_set_state(VC_ERROR, a->error);
        }
        vc_prepare_release(a);
    }

    // Autojoin retry on error: when voice is enabled with autojoin and we
    // sit in VC_ERROR, try again after a backoff so a transient failure
    // (token service briefly down, relay restart) recovers by itself.
    // Capped so we don't hammer a broken backend.
    if (s_state == VC_ERROR && vc_autojoin->integer && vc_enable->integer) {
        enum { VC_ERROR_RETRY_MS = 5000, VC_ERROR_MAX_RETRIES = 3 };
        if (s_error_retry_count < VC_ERROR_MAX_RETRIES &&
            com_localTime - s_error_time_ms >= VC_ERROR_RETRY_MS) {
            // Only retry if the room derivation is still meaningful:
            // connected to a game server (or manual room mode).
            bool can_retry = !strcmp(vc_room_mode->string, "manual") ||
                             cls.state >= ca_connected;
            if (can_retry) {
                s_error_retry_count++;
                Com_SubsystemPrintf(PRINT_ALL, PRINT_SUBSYSTEM_VOICE, "retrying after error (%u/%d)\n",
                           s_error_retry_count, VC_ERROR_MAX_RETRIES);
                vc_set_state(VC_IDLE, NULL);
                vc_start_join();
            }
        }
    }

    // Tick capture / transmit
    if (s_state == VC_CONNECTED)
        vc_tick_capture();
}

void VC_OnServerActive(void)
{
    if (!vc_enable->integer)
        return;

    // Determine the canonical server we would join if we acted now.
    char desired[128];
    vc_canon_game_server(desired, sizeof(desired),
                         cls.servername[0] ? cls.servername : NULL);

    // Already connected to voice? Decide whether the game server changed
    // in a way that should trigger a voice-room bounce.
    if (s_state == VC_CONNECTED || s_state == VC_PREPARING ||
        s_state == VC_CONNECTING) {
        // Manual room mode pins the room regardless of game server —
        // never auto-bounce it.
        if (!strcmp(vc_room_mode->string, "manual"))
            return;
        // Same canonical server as the current voice room? Nothing to do.
        if (!strcmp(s_room_game_server, desired))
            return;

        Com_SubsystemPrintf(PRINT_ALL, PRINT_SUBSYSTEM_VOICE, "game server changed (%s -> %s), rejoining voice room\n",
                   s_room_game_server[0] ? s_room_game_server : "(none)", desired);
        vc_do_leave();
        // fall through to the autojoin logic below
    }

    if (vc_autojoin->integer && s_state == VC_IDLE)
        vc_start_join();
}

/* HF1 R8.  snd_restart (provider/device change, 32-bit helper start or
 * failure, default-device follow) destroys the OpenAL context that owns every
 * participant source and unloads the library behind the capture handle. */
void VC_SoundBackendDown(void)
{
    if (!vc_enable)
        return;     // VC_Init has not run yet
    vc_close_capture();
    for (int i = 0; i < s_num_participants; i++)
        vc_destroy_participant_audio(&s_participants[i]);
}

/* HF1 round 6: voice chat is switched on.  Read by the sound start, which
 * runs before VC_Init at game start: the saved setting is already loaded then
 * (all configs run before CL_Init), so the cvar is looked up by name. */
bool VC_WantsSoundSources(void)
{
    const cvar_t *v = vc_enable ? vc_enable : Cvar_FindVar("vc_enable");
    return v && v->integer;
}

void VC_SoundBackendUp(void)
{
    if (!vc_enable || s_started != SS_OAL)
        return;
    for (int i = 0; i < s_num_participants; i++)
        vc_create_participant_audio(&s_participants[i]);
    if (s_state == VC_CONNECTED)
        vc_open_capture();
    vc_rebuild_mic_list();
}

void VC_OnDisconnect(void)
{
    // Leaving the game server means the universal-room identity we derived
    // from it is no longer anchored. Tear down the voice session so the
    // next game-server connection can derive a fresh room cleanly.
    if (s_state == VC_CONNECTED || s_state == VC_CONNECTING || s_state == VC_PREPARING)
        vc_do_leave();
    s_room_game_server[0] = '\0';
    s_error_retry_count = 0;
}

bool VC_IsConnected(void)
{
    return s_state == VC_CONNECTED;
}

const char *VC_GetStatusString(void)
{
    static char buf[256];

    switch (s_state) {
    case VC_DISABLED:
        return "[VOICE: OFF]";
    case VC_IDLE:
        return "[VOICE: idle]";
    case VC_PREPARING:
        return "[VOICE: connecting\xe2\x80\xa6]"; // …
    case VC_CONNECTING:
        return "[VOICE: connecting\xe2\x80\xa6]";
    case VC_CONNECTED: {
        if (s_started != SS_OAL) {
            snprintf(buf, sizeof(buf), "[VOICE: %s | tx/rx unavailable: requires OpenAL]", s_room_name);
            return buf;
        }
        if (vc_mic_enable->integer && !vc_mic_available()) {
            snprintf(buf, sizeof(buf), "[VOICE: %s | mic unavailable: requires OpenAL capture]", s_room_name);
            return buf;
        }
        // Compact CONNECTED status: room | N peers | TX indicator when PTT
        // is held or VAD is actively transmitting.
        // Participant count excludes the local user (s_participants holds
        // remote peers only — see lk_on_participant_join).
        const char *tx =
            (s_state == VC_CONNECTED && s_ptt_active && vc_mic_enable->integer) ? " | TX" : "";
        if (s_num_participants > 0)
            snprintf(buf, sizeof(buf), "[VOICE: %s | %d peer%s%s]",
                     s_room_name, s_num_participants,
                     s_num_participants == 1 ? "" : "s", tx);
        else
            snprintf(buf, sizeof(buf), "[VOICE: %s | alone%s]", s_room_name, tx);
        return buf;
    }
    case VC_ERROR:
        if (s_error_retry_count > 0)
            snprintf(buf, sizeof(buf), "[VOICE: ERROR (retry %u/3): %s]",
                     s_error_retry_count, s_status_extra);
        else
            snprintf(buf, sizeof(buf), "[VOICE: ERROR: %s]", s_status_extra);
        return buf;
    default:
        return "[VOICE: ?]";
    }
}

bool VC_IsSpeaking(const char *identity)
{
    const vc_participant_t *p = vc_find_participant(identity);
    return p && p->speaking;
}
