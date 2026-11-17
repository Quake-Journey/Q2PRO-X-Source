/*
Copyright (C) 2026 Q2PRO-X

online_music.h — Q2PRO-X online music overlay/player.

Phase M0 (this landing): provider diagnostics only — cvars, PROMODJ HTML
parser, probe commands.  NO streaming/playback/overlay/menu yet (M1..M4 per
TZ 2026-06-12 §13).  Feature is OFF by default; disabled state must do zero
network/decode work.

First provider: PROMODJ (https://promodj.com/music).  The provider boundary is
kept explicit so a second provider can be added later without touching the
(future) audio/overlay core.
*/

#pragma once

#define ONLINE_MUSIC_PROVIDER_ID        "promodj"
#define ONLINE_MUSIC_PROVIDER_NAME      "PROMODJ"
#define ONLINE_MUSIC_DEFAULT_BASE       "https://promodj.com/music"

#define ONLINE_MUSIC_MAX_GENRES         320
#define ONLINE_MUSIC_MAX_TRACKS         128
#define ONLINE_MUSIC_MAX_HTML_BYTES     (2 * 1024 * 1024)
#define ONLINE_MUSIC_MAX_M3U_BYTES      (32 * 1024)

// cl_music_online_genre_mode
typedef enum {
    OM_GENRE_ALL = 0,       // all/current listing
    OM_GENRE_SELECTED = 1,  // selected preferred genres
    OM_GENRE_RANDOM = 2,    // random preferred genre per refresh
} online_music_genre_mode_t;

// cl_music_online_queue_mode
typedef enum {
    OM_QUEUE_SEQUENTIAL = 0,
    OM_QUEUE_ROULETTE = 1,
} online_music_queue_mode_t;

// cl_music_online_end_mode
typedef enum {
    OM_END_STOP = 0,
    OM_END_REPEAT_ALL = 1,
    OM_END_REPEAT_ONE = 2,
} online_music_end_mode_t;

// cl_music_online_lucky_scope
typedef enum {
    OM_LUCKY_SELECTED = 0,  // selected/current genre
    OM_LUCKY_RANDOM_GENRE = 1,
    OM_LUCKY_ALL = 2,
} online_music_lucky_scope_t;

// cl_music_online_debug
typedef enum {
    OM_DBG_QUIET = 0,
    OM_DBG_LIFECYCLE = 1,
    OM_DBG_PROVIDER = 2,
    OM_DBG_STREAM = 3,
} online_music_debug_t;

typedef struct {
    char    provider[32];       // "promodj"
    char    track_id[32];       // "7925721"
    char    page_url[512];      // canonical track page
    char    stream_url[1024];   // resolved prelisten/CDN stream URL (RAM only, M1+)
    char    title[256];         // composition title
    char    artist[256];        // author/artist (best-effort split)
    char    styles[256];        // "Pop, Russian Pop"
    char    format[32];         // mp3/m4a/ogg/wav if known
    int     bitrate_kbps;       // if known
    int     duration_ms;        // from listing/page/decoder (M1)
    int64_t content_length;     // if known from HTTP/Range
} online_music_track_t;

typedef struct {
    char    slug[64];           // stable PROMODJ slug, e.g. "deep_house"
    char    name[96];           // friendly display name
} online_music_genre_t;

typedef struct {
    online_music_genre_t    items[ONLINE_MUSIC_MAX_GENRES];
    int                     count;
} online_music_genres_t;

typedef struct {
    online_music_track_t    tracks[ONLINE_MUSIC_MAX_TRACKS];
    int                     count;
} online_music_list_t;

// ---- shared HTTP/URL helpers (online_music.c) ----------------------------

// Blocking GET of a small text resource (HTML/M3U) for diagnostics/metadata.
// Returns a Z_Malloc'd NUL-terminated buffer (free with OnlineMusic_FreeText)
// or NULL on failure.  Caps body size.  M0/metadata use only — NOT for audio.
char *OnlineMusic_HttpGetText(const char *url, size_t max_bytes, int *out_len);
void  OnlineMusic_FreeText(char *text);

// Tiny ranged probe (Range: bytes=0-127) used by music_online_probe_track to
// confirm byte-range streaming support without downloading the file.
bool  OnlineMusic_HttpProbeRange(const char *url, int *out_status,
                                 char *out_range, size_t range_sz,
                                 char *out_ctype, size_t ctype_sz);

// URL safety: http/https only, reject file/ftp/data/overlong, PROMODJ host gate
// (promodj.com / *.promodj.com plus official pdj.cc shortlinks).
bool  OnlineMusic_UrlAllowed(const char *url);
bool  OnlineMusic_HostIsPromodj(const char *url);

// ---- PROMODJ provider (online_music_promodj.c) ---------------------------

bool  OnlineMusic_PromodjFetchGenres(const char *base_url, online_music_genres_t *out);
bool  OnlineMusic_PromodjFetchListing(const char *base_url, const char *genre_slug, online_music_list_t *out);
bool  OnlineMusic_PromodjSearch(const char *base_url, const char *query, online_music_list_t *out);
bool  OnlineMusic_PromodjResolveTrack(const char *page_url, online_music_track_t *out);

// ---- lifecycle (online_music.c) ------------------------------------------

void  OnlineMusic_Init(void);
void  OnlineMusic_Shutdown(void);

// ---- effective profile (online_music.c) ----------------------------------
// The demo-player has a SEPARATE online-music profile (cl_demoplayer_music_online_*).
// It is active during demo playback (.dm2 or MVD) when its master is on. These
// accessors return the cvar that the streaming/overlay must read so the right
// profile applies. NOTE: these select between the two ONLINE-MUSIC profiles only —
// never cl_demoplayer_volume (that is the unrelated demo playback audio volume).
bool     OnlineMusic_DemoPlaying(void);          // .dm2 (cls.demo.playback) OR MVD
bool     OnlineMusic_DemoProfileActive(void);    // demo playing AND demo master on
bool     OnlineMusic_DemoPaused(void);           // demo paused (sv_paused / MVD pause)
float    OnlineMusic_EffectiveVolume(void);      // online-music volume for the active profile
cvar_t  *OnlineMusic_EffVolume(void);
cvar_t  *OnlineMusic_EffBaseUrl(void);
cvar_t  *OnlineMusic_EffPreferredGenres(void);
cvar_t  *OnlineMusic_EffGenreMode(void);
cvar_t  *OnlineMusic_EffRandom(void);
cvar_t  *OnlineMusic_EffAutoplayResults(void);
cvar_t  *OnlineMusic_EffQueueMode(void);
cvar_t  *OnlineMusic_EffEndMode(void);
cvar_t  *OnlineMusic_EffLuckyScope(void);
cvar_t  *OnlineMusic_EffLuckyContinuous(void);

// ---- streaming player (online_music_stream.c, M1) ------------------------
// Worker-thread HTTP download of a resolved MP3 + FFmpeg decode from RAM.
// The game thread never blocks on network I/O; seek uses the complete buffer.

bool  OnlineMusic_StreamStart(const char *stream_url);
/* HF1 round 5 qualification fixture (G2): the local file the online player
 * plays instead of the network, or NULL (only with +set snd_qualification 1). */
const char *OnlineMusic_FixtureFile(void);
void  OnlineMusic_StreamStop(void);
void  OnlineMusic_StreamPause(bool paused);
void  OnlineMusic_StreamTogglePause(void);
int   OnlineMusic_StreamState(void);    // 0 stopped,1 loading,2 playing,3 paused,4 ended,5 error
int   OnlineMusic_StreamPositionMs(void);
/* HF1 round 5: batches the sound backend refused (not heard). */
unsigned OnlineMusic_StreamRefusedBatches(void);
int   OnlineMusic_StreamDurationMs(void);
void  OnlineMusic_StreamSeekMs(int ms);
void  OnlineMusic_StreamPump(void);     // call from S_Update (sound thread)
void  OnlineMusic_StreamShutdown(void);

// ---- current track (online_music.c) --------------------------------------
// The track most recently asked to play (metadata for the overlay). NULL/empty
// provider if nothing has played this session.
const online_music_track_t *OnlineMusic_CurrentTrack(void);
// Set the current track and start playback (call on the main/sound-update
// thread — used by the overlay after an async resolve completes).
void  OnlineMusic_PlayTrack(const online_music_track_t *t);

// ---- overlay (online_music_overlay.c, M2) --------------------------------
// demo_browser-style draggable/resizable window: now-playing + (M2b) search +
// results.  Hooks wired into main.c / screen.c / keys.c / input.c.
void  OnlineMusic_OverlayInit(void);
void  OnlineMusic_OverlayShutdown(void);
bool  OnlineMusic_OverlayIsActive(void);
void  OnlineMusic_OverlayDraw(int hud_w, int hud_h, int font_pic);
bool  OnlineMusic_OverlayKeyEvent(int key, bool down);
bool  OnlineMusic_OverlayCharEvent(int ch);
void  OnlineMusic_OverlayTextEvent(const char *utf8);   // RU/EN UTF-8 search input
void  OnlineMusic_OverlayMouseEvent(int x, int y);
void  OnlineMusic_OverlayFrame(void);   // per-frame, main thread (CL_Frame)
bool  OnlineMusic_PlayUrlAsync(const char *page_url);   // resolve+play without blocking the game thread
/* Stop is a full lifecycle barrier: the decoder, playlist/lucky/autoplay
 * intents and every older asynchronous result are all made unable to start a
 * later track.  A following explicit Play may queue behind a stale worker. */
void  OnlineMusic_StopAll(void);
// Explicit URL/preset playback overrides automatic pause/start policies until Stop.
bool  OnlineMusic_ExplicitPlaybackActive(void);

/* Independent async PROMODJ validation used by the AVFX musical-preset
 * editor.  It never starts playback and never blocks the UI/main thread.
 * Start returns a non-zero ticket; Poll returns 0 while pending, 1 for a
 * real resolvable track, -1 for invalid/failed/stale. */
unsigned OnlineMusic_ValidateTrackUrlAsync(const char *page_url);
int      OnlineMusic_PollTrackUrlValidation(unsigned ticket);

/* Explicit transport action, including resuming an automatically selected track. */
void OnlineMusic_ClaimExplicitPlayback(void);

void OnlineMusic_ReleaseExplicitPlayback(void);
