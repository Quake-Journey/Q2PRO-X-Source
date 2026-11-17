/*
Copyright (C) 2022 Andrey Nazarov

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License along
with this program; if not, write to the Free Software Foundation, Inc.,
51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.
*/

#include "sound.h"
#include "../health_ambient.h"
#include "startup_intro_pack.h"
#include "common/hash_map.h"

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libswresample/swresample.h>

typedef struct {
    AVFormatContext     *fmt_ctx;
    AVCodecContext      *dec_ctx;
    AVIOContext         *custom_io;
    q2prox_startup_intro_source_t intro_source;
    int                 stream_index;
    char                autotrack[MAX_QPATH];
} ogg_state_t;

static ogg_state_t          ogg;

static AVPacket             *ogg_pkt;
static AVFrame              *ogg_frame_in;
static AVFrame              *ogg_frame_out;
static struct SwrContext    *ogg_swr_ctx;
static bool                 ogg_swr_draining;
static bool                 ogg_manual_play;
static bool                 ogg_paused;

/* Q2PRO-X startup intro is a process-lifetime event, not a menu track.  The
 * state intentionally survives sound-device restarts and client subsystem
 * reinitialization; only a new OS process begins at PENDING again. */
typedef enum {
    STARTUP_INTRO_PENDING,
    STARTUP_INTRO_ACTIVE,
    STARTUP_INTRO_FADING,
    STARTUP_INTRO_CONSUMED
} startup_intro_state_t;

/* The final five audio seconds stop new travelling objects while fireworks
 * reach their climax.  Old logo lighting fades from EOF-10 s to EOF-5 s, then
 * a lightning-free finale rises to its peak exactly at EOF, holds for three
 * seconds and fades for five before returning to ordinary UI. */
#define STARTUP_INTRO_PREFADE_MS 5000
#define STARTUP_INTRO_LOGO_FADE_LEAD_MS 10000
#define STARTUP_INTRO_FINALE_RISE_MS 5000
#define STARTUP_INTRO_FINALE_HOLD_MS 3000
#define STARTUP_INTRO_FINALE_FADE_MS 5000
#define STARTUP_INTRO_VISUAL_TAIL_MS \
    (STARTUP_INTRO_FINALE_HOLD_MS + STARTUP_INTRO_FINALE_FADE_MS)

/* Q2PRO-X 2026-08-09 — wall-clock safety bound.
 *
 * The visual clock above is driven by the AUDIO path and stops advancing when
 * the sound device pauses, restarts or fails.  The state machine had no other
 * way out of ACTIVE, so a device problem could keep the Intro presenting
 * forever and the ordinary menu could never take over.  Real elapsed time is
 * therefore tracked separately and terminalizes the presentation.
 *
 * The margin is generous on purpose: it must never cut a healthy Intro short,
 * only rescue a stuck one.  When the decoder could not report a duration the
 * absolute cap applies instead. */
#define STARTUP_INTRO_WALL_MARGIN_MS    15000
#define STARTUP_INTRO_WALL_CAP_MS       180000

static startup_intro_state_t startup_intro_state;
/* Process-lifetime diagnostic: unlike the shared renderer compositor counter,
 * this moves only when the Intro decoder really starts. */
static unsigned startup_intro_start_count;
static int      startup_intro_selected = -1;
static int      startup_intro_pool_selected = -1;
static bool     startup_intro_russian;
static uint64_t startup_intro_seed;
static unsigned startup_intro_visual_ms;
static unsigned startup_intro_clock_ms;
static unsigned startup_intro_wall_start_ms;   /* real time the Intro went ACTIVE */
static bool     startup_intro_wall_expired;    /* terminalized by the deadline */
static unsigned startup_intro_duration_ms;
static unsigned startup_intro_tail_ms;
static bool     startup_intro_decoder_eof;
static bool     startup_intro_resume_music;
static bool     startup_intro_pak_valid;
static bool     startup_intro_silent;
static unsigned startup_intro_pool_count;
static int64_t  startup_intro_pak_length;
static bool     startup_intro_custom_io_open;
static bool     startup_intro_custom_io_used;
/* True only while CL_RestartSound_f is replacing the output backend.  The
 * selected Intro source + decoder stay process-owned; only device-owned queued
 * raw samples and the output resampler are discarded. */
static bool     ogg_sound_restart_pending;
static char     startup_intro_terminal_reason[128] = "pending";
static char     startup_intro_open_reason[128] = "not attempted";

static cvar_t   *ogg_enable;
static cvar_t   *ogg_volume;
static cvar_t   *ogg_shuffle;
static cvar_t   *ogg_menu_track;
static cvar_t   *ogg_remap_tracks;
static cvar_t   *cl_q2prox_startup_intro;

static hash_map_t   *trackmap;
static const char   **tracklist;
static int          trackcount;
static int          trackindex;

static char     extensions[MAX_QPATH];

static void startup_intro_sync_clock_(void);

/* A map load asked the Intro to go quiet; it stops for real when the ramp
 * reaches zero. */
static bool startup_intro_fade_out_pending;
/* A map load asked for a new track while the previous one was still fading. */
static bool ogg_mapload_switch_pending;

static bool startup_intro_is_presenting_(void)
{
    return startup_intro_state == STARTUP_INTRO_ACTIVE ||
           startup_intro_state == STARTUP_INTRO_FADING;
}

/* Intro is the only disconnected-menu presentation that needs high-refresh
 * pacing.  Keep the scheduler transition tied to the audio event lifetime so
 * natural EOF, map cutoff and a user stop all return to the ordinary cheap
 * menu cadence immediately. */
static void startup_intro_refresh_pacing_(void)
{
    CL_UpdateFrameTimes();
}

static const avformat_t formats[] = {
    { ".flac", "flac", AV_CODEC_ID_FLAC },
    { ".opus", "ogg", AV_CODEC_ID_OPUS },
    { ".ogg", "ogg", AV_CODEC_ID_VORBIS },
    { ".mp3", "mp3", AV_CODEC_ID_MP3 },
    { ".wav", "wav", AV_CODEC_ID_NONE }
};

static void init_formats(void)
{
    for (int i = 0; i < q_countof(formats); i++) {
        const avformat_t *f = &formats[i];
        if (!av_find_input_format(f->fmt))
            continue;
        if (f->codec_id != AV_CODEC_ID_NONE &&
            !avcodec_find_decoder(f->codec_id))
            continue;
        if (*extensions)
            Q_strlcat(extensions, ";", sizeof(extensions));
        Q_strlcat(extensions, f->ext, sizeof(extensions));
    }

    Com_DPrintf("Supported music formats: %s\n", extensions);
}

static const avformat_t *find_format(const char *ext)
{
    for (int i = 0; i < q_countof(formats); i++)
        if (!Q_stricmp(ext, formats[i].ext))
            return &formats[i];
    return NULL;
}

static void ogg_close(void)
{
    avcodec_free_context(&ogg.dec_ctx);
    avformat_close_input(&ogg.fmt_ctx);

    if (ogg.custom_io) {
        av_freep(&ogg.custom_io->buffer);
        avio_context_free(&ogg.custom_io);
    }
    Q2PROX_StartupIntroSourceClose(&ogg.intro_source);
    startup_intro_custom_io_open = false;

    memset(&ogg, 0, sizeof(ogg));
}

static bool ogg_finish_open_(const char *label)
{
    const AVStream *st;
    const AVCodec *dec;
    int ret = avformat_find_stream_info(ogg.fmt_ctx, NULL);
    if (ret < 0) {
        Com_EPrintf("Couldn't find stream info: %s\n", av_err2str(ret));
        goto fail;
    }

#if USE_DEBUG
    if (developer->integer)
        av_dump_format(ogg.fmt_ctx, 0, label, 0);
#endif

    ret = av_find_best_stream(ogg.fmt_ctx, AVMEDIA_TYPE_AUDIO, -1, -1, NULL, 0);
    if (ret < 0) {
        Com_EPrintf("Couldn't find audio stream\n");
        goto fail;
    }
    ogg.stream_index = ret;
    st = ogg.fmt_ctx->streams[ogg.stream_index];
    dec = avcodec_find_decoder(st->codecpar->codec_id);
    if (!dec) {
        Com_EPrintf("Failed to find audio codec %s\n",
                    avcodec_get_name(st->codecpar->codec_id));
        goto fail;
    }
    ogg.dec_ctx = avcodec_alloc_context3(dec);
    if (!ogg.dec_ctx) {
        Com_EPrintf("Failed to allocate audio codec context\n");
        goto fail;
    }
    ret = avcodec_parameters_to_context(ogg.dec_ctx, st->codecpar);
    if (ret < 0) {
        Com_EPrintf("Failed to copy audio codec parameters to decoder context\n");
        goto fail;
    }
    ret = avcodec_open2(ogg.dec_ctx, dec, NULL);
    if (ret < 0) {
        Com_EPrintf("Failed to open audio codec\n");
        goto fail;
    }
    ogg.dec_ctx->pkt_timebase = st->time_base;
    Com_DPrintf("Playing %s\n", label);
    return true;

fail:
    ogg_close();
    return false;
}

// open from filesystem only. since packfiles are downloadable, music from
// packfiles can pose security risk due to huge lavf/lavc attack surface.
static bool ogg_play(const char *path)
{
    const avformat_t    *avf;
    const AVInputFormat *fmt;
    int                 ret;

    Q_assert(!ogg.fmt_ctx);
    Q_assert(!ogg.dec_ctx);

    avf = find_format(COM_FileExtension(path));
    if (!avf) {
        Com_EPrintf("Bad filename: %s\n", path);
        return false;
    }

    fmt = av_find_input_format(avf->fmt);
    if (!fmt) {
        Com_EPrintf("Failed to find input format %s\n", avf->fmt);
        return false;
    }

    ret = avformat_open_input(&ogg.fmt_ctx, path, fmt, NULL);
    if (ret < 0) {
        Com_EPrintf("Couldn't open %s: %s\n", path, av_err2str(ret));
        ogg_close();
        return false;
    }
    return ogg_finish_open_(path);
}

static int startup_intro_read_(void *opaque, uint8_t *buffer, int size)
{
    q2prox_startup_intro_source_t *source = opaque;
    const int got = Q2PROX_StartupIntroSourceRead(source, buffer, size);
    if (got < 0)
        return AVERROR(EIO);
    return got ? got : AVERROR_EOF;
}

static int64_t startup_intro_seek_(void *opaque, int64_t offset, int whence)
{
    q2prox_startup_intro_source_t *source = opaque;
    const int clean_whence = whence & ~AVSEEK_FORCE;
    if (clean_whence == AVSEEK_SIZE)
        return source->entry_length;

    const int64_t pos = Q2PROX_StartupIntroSourceSeek(source, offset,
                                                      clean_whence);
    return pos < 0 ? AVERROR(EINVAL) : pos;
}

/* The startup event is the sole exception to ordinary music's real-file-only
 * rule.  It never exposes a general pack lookup to libavformat: the product
 * reader validates the actual optional PAK directory and entry bounds, then
 * AVIO is bounded to the selected user-replaceable FLAC entry. */
static bool ogg_play_startup_intro_(void)
{
    const AVInputFormat *fmt;
    uint8_t *avio_buffer = NULL;
    int ret;

    Q_assert(!ogg.fmt_ctx);
    Q_assert(!ogg.dec_ctx);

    const bool russian = CL_MenuRussianDisplayEnabled();
    if (!Q2PROX_StartupIntroSourceOpen(&ogg.intro_source, russian)) {
        startup_intro_selected = ogg.intro_source.track_index != UINT32_MAX
                               ? (int)ogg.intro_source.track_index : -1;
        startup_intro_seed = ogg.intro_source.session_seed;
        startup_intro_pool_selected = ogg.intro_source.pool_index != UINT32_MAX
                                    ? (int)ogg.intro_source.pool_index : -1;
        startup_intro_russian = russian;
        startup_intro_pak_valid = ogg.intro_source.directory_valid;
        startup_intro_pak_length = ogg.intro_source.pak_length;
        startup_intro_pool_count = ogg.intro_source.pool_count;
        Q_strlcpy(startup_intro_open_reason, ogg.intro_source.reason,
                  sizeof(startup_intro_open_reason));
        return false;
    }

    startup_intro_selected = (int)ogg.intro_source.track_index;
    startup_intro_pool_selected = (int)ogg.intro_source.pool_index;
    startup_intro_russian = ogg.intro_source.russian;
    startup_intro_seed = ogg.intro_source.session_seed;
    startup_intro_pak_valid = ogg.intro_source.directory_valid;
    startup_intro_pak_length = ogg.intro_source.pak_length;
    startup_intro_pool_count = ogg.intro_source.pool_count;

    fmt = av_find_input_format("flac");
    if (!fmt) {
        Q_strlcpy(startup_intro_open_reason, "FLAC demuxer unavailable",
                  sizeof(startup_intro_open_reason));
        goto fail;
    }
    ogg.fmt_ctx = avformat_alloc_context();
    if (!ogg.fmt_ctx) {
        Q_strlcpy(startup_intro_open_reason, "format context allocation failed",
                  sizeof(startup_intro_open_reason));
        goto fail;
    }
    avio_buffer = av_malloc(32 * 1024);
    if (!avio_buffer) {
        Q_strlcpy(startup_intro_open_reason, "AVIO buffer allocation failed",
                  sizeof(startup_intro_open_reason));
        goto fail;
    }
    ogg.custom_io = avio_alloc_context(avio_buffer, 32 * 1024, 0,
        &ogg.intro_source, startup_intro_read_, NULL, startup_intro_seek_);
    if (!ogg.custom_io) {
        av_free(avio_buffer);
        avio_buffer = NULL;
        Q_strlcpy(startup_intro_open_reason, "AVIO context allocation failed",
                  sizeof(startup_intro_open_reason));
        goto fail;
    }
    avio_buffer = NULL; /* owned by ogg.custom_io from here */
    ogg.custom_io->seekable = AVIO_SEEKABLE_NORMAL;
    ogg.fmt_ctx->pb = ogg.custom_io;
    ogg.fmt_ctx->flags |= AVFMT_FLAG_CUSTOM_IO;
    startup_intro_custom_io_open = true;
    startup_intro_custom_io_used = true;

    ret = avformat_open_input(&ogg.fmt_ctx, NULL, fmt, NULL);
    if (ret < 0) {
        Q_snprintf(startup_intro_open_reason, sizeof(startup_intro_open_reason),
                   "FLAC demux open failed: %s", av_err2str(ret));
        goto fail;
    }
    Q_strlcpy(startup_intro_open_reason, "decoder ready",
              sizeof(startup_intro_open_reason));
    if (!ogg_finish_open_(va("%s:%s", Q2PROX_STARTUP_INTRO_PAK_REL,
                             ogg.intro_source.track_name))) {
        Q_strlcpy(startup_intro_open_reason, "decoder initialization failed",
                  sizeof(startup_intro_open_reason));
        return false; /* ogg_finish_open_ already closed ownership */
    }
    return true;

fail:
    av_free(avio_buffer);
    ogg_close();
    return false;
}

static void shuffle(void)
{
    for (int i = trackcount - 1; i > 0; i--) {
        int j = Q_rand_uniform(i + 1);
        SWAP(const char *, tracklist[i], tracklist[j]);
    }
}

static int remap_track(int track)
{
    if (ogg_remap_tracks->integer && track >= 2 && track <= 11) {
        if (!Q_stricmp(cl.gamedir, "rogue"))
            return track + 10;

        if (!Q_stricmp(cl.gamedir, "xatrix")) {
            static const byte remap[10] = { 9, 13, 14, 7, 16, 2, 15, 3, 4, 18 };
            return remap[track - 2];
        }
    }

    return track;
}

static const char *lookup_track(const char *name)
{
    const char **path = HashMap_Lookup(const char *, trackmap, &name);
    return path ? *path : NULL;
}

static const char *lookup_track_path(const char *name)
{
    if (!trackcount)
        return NULL;

    if (COM_IsUint(name)) {
        int track = remap_track(Q_atoi(name));
        if (track <= 0)
            return NULL;
        const char *path = lookup_track(va("track%02d", track));
        if (!path)
            path = lookup_track(va("%02d", track));
        return path;
    } else {
        char normalized[MAX_OSPATH];
        if (FS_NormalizePathBuffer(normalized, name, sizeof(normalized)) >= sizeof(normalized))
            return NULL;
        // strip extension and lookup first possible format
        char *ext = COM_FileExtension(normalized);
        if (find_format(ext))
            *ext = 0;
        return lookup_track(normalized);
    }
}

static void consume_startup_intro(const char *reason)
{
    if (startup_intro_state == STARTUP_INTRO_CONSUMED)
        return;
    const bool was_presenting = startup_intro_is_presenting_();
    startup_intro_sync_clock_();
    Q_strlcpy(startup_intro_terminal_reason, reason ? reason : "unknown",
              sizeof(startup_intro_terminal_reason));
    startup_intro_state = STARTUP_INTRO_CONSUMED;
    startup_intro_decoder_eof = false;
    startup_intro_resume_music = false;
    if (was_presenting)
        startup_intro_refresh_pacing_();
    Com_DPrintf("Q2PRO-X startup intro consumed: %s\n", reason);
}

static void begin_startup_intro_fade_(const char *reason)
{
    if (startup_intro_state != STARTUP_INTRO_ACTIVE)
        return;

    startup_intro_sync_clock_();
    Q_strlcpy(startup_intro_terminal_reason, reason ? reason : "natural EOF",
              sizeof(startup_intro_terminal_reason));
    startup_intro_tail_ms = 0;
    startup_intro_decoder_eof = false;
    startup_intro_clock_ms = Sys_Milliseconds();
    startup_intro_state = STARTUP_INTRO_FADING;
    startup_intro_resume_music = true;
    Com_DPrintf("Q2PRO-X startup intro visual fade: %s\n", reason);
}

/* Real elapsed time since the Intro became ACTIVE, regardless of the audio
 * clock.  Returns 0 before the transition. */
static unsigned startup_intro_wall_elapsed_(unsigned now)
{
    if (!startup_intro_wall_start_ms)
        return 0;
    return now - startup_intro_wall_start_ms;
}

/* The bound: the track's own length plus a margin, or an absolute cap when the
 * decoder never reported a duration. */
static unsigned startup_intro_wall_deadline_(void)
{
    if (startup_intro_duration_ms) {
        const uint64_t own = (uint64_t)startup_intro_duration_ms +
                             STARTUP_INTRO_VISUAL_TAIL_MS +
                             STARTUP_INTRO_WALL_MARGIN_MS;
        return (unsigned)min(own, (uint64_t)UINT_MAX);
    }
    return STARTUP_INTRO_WALL_CAP_MS;
}

static void startup_intro_sync_clock_(void)
{
    const unsigned now = Sys_Milliseconds();

    /* Wall-clock rescue FIRST: an audio device that paused, restarted or died
     * freezes the visual clock below while the state stays ACTIVE.  Without
     * this the Intro could present forever and the ordinary menu would never
     * appear - exactly the tester's black startup. */
    if (!startup_intro_wall_expired &&
        startup_intro_state != STARTUP_INTRO_CONSUMED &&
        startup_intro_wall_start_ms &&
        startup_intro_wall_elapsed_(now) > startup_intro_wall_deadline_()) {
        startup_intro_wall_expired = true;
        Com_WPrintf("Q2PRO-X startup intro: exceeded its %u ms wall-clock "
                    "deadline (audio clock stalled); revealing the ordinary "
                    "menu\n", startup_intro_wall_deadline_());
        startup_intro_clock_ms = now;
        consume_startup_intro("wall-clock deadline");
        return;
    }

    if (startup_intro_state == STARTUP_INTRO_ACTIVE && !ogg_paused &&
        (startup_intro_silent || s_started))
        startup_intro_visual_ms += now - startup_intro_clock_ms;
    else if (startup_intro_state == STARTUP_INTRO_FADING) {
        const unsigned delta = now - startup_intro_clock_ms;
        startup_intro_visual_ms += delta;
        startup_intro_tail_ms += delta;
        if (startup_intro_tail_ms >= STARTUP_INTRO_VISUAL_TAIL_MS) {
            startup_intro_tail_ms = STARTUP_INTRO_VISUAL_TAIL_MS;
            startup_intro_state = STARTUP_INTRO_CONSUMED;
            startup_intro_refresh_pacing_();
        }
    }
    startup_intro_clock_ms = now;
}

bool CL_StartupIntro_GetPresentation(startup_intro_presentation_t *out)
{
    if (!out)
        return false;
    startup_intro_sync_clock_();
    memset(out, 0, sizeof(*out));
    out->active = startup_intro_is_presenting_();
    out->paused = ogg_paused;
    out->track_index = startup_intro_selected >= 0
                     ? (uint32_t)startup_intro_selected : UINT32_MAX;
    out->session_seed = startup_intro_seed;
    out->visual_seconds = startup_intro_visual_ms * 0.001;
    out->duration_seconds = startup_intro_duration_ms * 0.001;
    out->presentation_gain = 1.0f;
    out->tail_seconds = -1.0;

    if (startup_intro_state == STARTUP_INTRO_FADING) {
        /* Already-launched fireworks and travellers finish by their own
         * bounded ages.  Keep their compositor alive for the full logo hold
         * and fade instead of multiplying the new finale envelope twice. */
        out->presentation_gain = 1.0f;
        out->tail_seconds = startup_intro_tail_ms * 0.001;
    }
    return out->active;
}

bool CL_StartupIntro_IsActive(void)
{
    return startup_intro_is_presenting_();
}

/* HF1 round 5 (Defect 2): with the 32-bit helper the first S_Init only starts
 * the helper and leaves the Intro PENDING; the Intro starts a few frames
 * later, from the restart that brings the backend up.  Automatic online music
 * looked only at a presenting Intro, took its one shot in those frames, and its
 * track then played instead of (or over) the Intro.  While the Intro is
 * enabled and only the backend is missing, it holds the music too.  It never
 * holds for an Intro that will not come: switched off, not a cold start (both
 * consume it at once), sound off or the helper failing without fallback (the
 * failed S_Init consumes it). */
bool CL_StartupIntro_HoldsMusic(void)
{
    if (startup_intro_is_presenting_())
        return true;
    return startup_intro_state == STARTUP_INTRO_PENDING && S_BackendPending() &&
           cl_q2prox_startup_intro && cl_q2prox_startup_intro->integer;
}

/* HF1 round 5: explicit music (the player's Play, a musical preset) started
 * while the Intro waits for the backend replaces it, as OGG_Stop() replaces a
 * playing Intro.  An Intro the player switched off was never going to play:
 * it ends with that reason, as try_startup_intro() would have ended it. */
void OGG_StartupIntroPreemptPending(void)
{
    if (startup_intro_state != STARTUP_INTRO_PENDING || !S_BackendPending())
        return;
    if (!cl_q2prox_startup_intro || !cl_q2prox_startup_intro->integer)
        consume_startup_intro("disabled by cl_q2prox_startup_intro");
    else
        consume_startup_intro("preempted while sound was starting");
}

unsigned CL_StartupIntro_GetStartCount(void)
{
    return startup_intro_start_count;
}

/* Called only from the normal automatic-music entry point, after the first
 * sound backend is live.  Failure is terminal for this process and falls
 * through to ordinary menu/server music without retry spam. */
static bool try_startup_intro(void)
{
    if (startup_intro_state != STARTUP_INTRO_PENDING)
        return startup_intro_is_presenting_();

    if (!cl_q2prox_startup_intro || !cl_q2prox_startup_intro->integer) {
        consume_startup_intro("disabled by cl_q2prox_startup_intro");
        return false;
    }
    /* Compile/load the sole Intro compositor while the renderer is already
     * live but before opening the FLAC.  Later timeline phases only change
     * uniforms; they never introduce a first-use shader hitch. */
    if (!R_PrewarmStartupIntroMenuEffect()) {
        Q_strlcpy(startup_intro_open_reason, "menu compositor unavailable",
                  sizeof(startup_intro_open_reason));
        consume_startup_intro("menu compositor prewarm failed");
        return false;
    }
    startup_intro_silent = !ogg_play_startup_intro_();
    if (startup_intro_silent) {
        /* Music is an optional asset. Keep the presentation and its normal
         * dismissal path even if the user removes the PAK. */
        Com_NPrintf("Q2PRO-X startup intro: visual only (%s)\n",
                    startup_intro_open_reason);
    }

    Q_strlcpy(ogg.autotrack, "q2prox_startup_intro", sizeof(ogg.autotrack));
    startup_intro_visual_ms = 0;
    startup_intro_clock_ms = Sys_Milliseconds();
    startup_intro_duration_ms = startup_intro_silent ? 60000 : 0;
    startup_intro_tail_ms = 0;
    startup_intro_decoder_eof = false;
    startup_intro_resume_music = false;
    if (ogg.fmt_ctx && ogg.fmt_ctx->duration > 0) {
        int64_t duration_ms = av_rescale(ogg.fmt_ctx->duration, 1000,
                                         AV_TIME_BASE);
        if (duration_ms > 0 && duration_ms <= UINT_MAX)
            startup_intro_duration_ms = (unsigned)duration_ms;
    }
    startup_intro_state = STARTUP_INTRO_ACTIVE;
    startup_intro_start_count++;
    /* Arm the wall-clock deadline at the one real transition. */
    startup_intro_wall_start_ms = Sys_Milliseconds();
    if (!startup_intro_wall_start_ms)
        startup_intro_wall_start_ms = 1;       /* 0 means "not armed" */
    startup_intro_wall_expired = false;
    startup_intro_refresh_pacing_();
    /* Release-visible one-line evidence that the trusted file was opened by
     * the real decoder.  This is intentionally emitted only on the single
     * PENDING -> ACTIVE transition, never per frame or on suppressed starts. */
    if (!startup_intro_silent)
        Com_NPrintf("Q2PRO-X startup intro: locale=%s intro %d/%u, %s, duration %.3fs\n",
                startup_intro_russian ? "ru" : "en",
                startup_intro_pool_selected + 1,
                startup_intro_pool_count, ogg.intro_source.track_name,
                startup_intro_duration_ms * 0.001);
    return true;
}

void OGG_Play(void)
{
    const char *s, *path;

    if (!s_started || cls.state == ca_cinematic || ogg_manual_play)
        return;

    /* The startup event owns the sole raw-music stream until EOF or an
     * explicit preemption/map cutoff.  In particular, connecting from the
     * cold menu does not let a configstring switch tracks during handshake. */
    if (startup_intro_is_presenting_())
        return;
    if (startup_intro_state == STARTUP_INTRO_PENDING && try_startup_intro())
        return;

    if (cls.state >= ca_connected)
        s = cl.configstrings[CS_CDTRACK];
    else
        s = ogg_menu_track->string;

    // don't restart the same track
    if (*s && strcmp(s, "0") && !Q_stricmp(ogg.autotrack, s))
        return;

    /* A map load is taking this track down; let the ramp finish rather than
     * cut into it.  OGG_Stop() ends in drop_raw_samples(), which throws the
     * whole queued stream away between two frames - six seconds of it here -
     * and that is the cut he kept reporting.  OGG_Update() comes back for the
     * switch once the ramp has reached silence. */
    if (ogg.fmt_ctx && S_Q2PX_MapLoadFadeGain() > 0.0f && !S_Q2PX_MapLoadFadeDone()) {
        ogg_mapload_switch_pending = true;
        return;
    }

    if (!*s || !strcmp(s, "0")) {
        OGG_Stop();
        return;
    }

    // drop samples if server is changing tracks
    if (ogg.fmt_ctx)
        OGG_Stop();

    // don't start new track if auto playback disabled
    if (!ogg_enable->integer)
        return;

    Q_strlcpy(ogg.autotrack, s, sizeof(ogg.autotrack));

    if (ogg_shuffle->integer && trackcount) {
        for (int i = 0; i < trackcount; i++) {
            if (trackindex == 0)
                shuffle();
            path = tracklist[trackindex];
            trackindex = (trackindex + 1) % trackcount;
            if (ogg_play(path))
                break;
        }
    } else {
        path = lookup_track_path(s);
        if (path)
            ogg_play(path);
        else
            Com_DPrintf("No such track: %s\n", s);
    }
}

/* Is ordinary music actually on the stream right now?  The map-load fade
 * needs to know, because music the load is about to replace deserves the
 * same ramp the intro gets. */
bool OGG_IsPlaying(void)
{
    return ogg.fmt_ctx != NULL && !ogg_paused;
}

void OGG_Stop(void)
{
    ogg_mapload_switch_pending = false;
    if (Cvar_VariableInteger("s_q2px_fade_trace") &&
        S_Q2PX_MapLoadFadeActive())
        Com_Printf("[FADE] OGG_Stop during the ramp - the queued stream is thrown away here\n");
    if (startup_intro_is_presenting_())
        consume_startup_intro("preempted or stopped");

    Com_DPrintf("Stopping music playback\n");
    ogg_close();

    av_frame_unref(ogg_frame_in);
    av_frame_unref(ogg_frame_out);
    if (ogg_swr_ctx)
        swr_close(ogg_swr_ctx);

    ogg_swr_draining = false;
    ogg_manual_play = false;
    ogg_paused = false;
    HA_MusicPause(HA_BUS_OGG, false);

    if (s_api)
        HA_MusicDrop(HA_BUS_OGG);
}

void OGG_SoundRestartBegan(void)
{
    if (ogg_sound_restart_pending)
        return;

    /* A real sound disable is terminal, not a device migration. */
    cvar_t *enable = Cvar_FindVar("s_enable");
    if (!enable || enable->integer <= SS_NOT)
        return;
    if (startup_intro_state != STARTUP_INTRO_ACTIVE || !ogg.dec_ctx)
        return;

    startup_intro_sync_clock_();
    ogg_paused = true;
    startup_intro_clock_ms = Sys_Milliseconds();
    ogg_sound_restart_pending = true;
}

void OGG_SoundBackendShutdown(void)
{
    if (!ogg_sound_restart_pending || startup_intro_state != STARTUP_INTRO_ACTIVE
        || !ogg.dec_ctx) {
        OGG_Stop();
        return;
    }

    /* The old backend owns every queued raw buffer.  The FFmpeg demuxer and
     * decoder remain at their current one-shot position; reset only the output
     * conversion state so the replacement backend may choose a different rate
     * or sample format. */
    if (s_api)
        HA_MusicDrop(HA_BUS_OGG);
    if (ogg_pkt)
        av_packet_unref(ogg_pkt);
    if (ogg_frame_in)
        av_frame_unref(ogg_frame_in);
    if (ogg_frame_out)
        av_frame_unref(ogg_frame_out);
    if (ogg_swr_ctx)
        swr_close(ogg_swr_ctx);
    ogg_swr_draining = false;
}

void OGG_SoundRestartFinished(void)
{
    if (!ogg_sound_restart_pending)
        return;

    if (s_started == SS_NOT) {
        /* HF1: the 32-bit helper is starting; QALB_Service queues the restart
         * that resumes the preserved Intro (or abandons it on failure). */
        if (S_BackendPending())
            return;
        bool device_follow_retry = false;
        S_GetDeviceFollowRetry(&device_follow_retry, NULL);
        /* The Windows default-device watcher owns a bounded retry sequence.
         * A failed manual/cvar restart has no recovery owner, so terminate the
         * preserved Intro instead of leaving it paused forever. */
        if (!device_follow_retry)
            OGG_SoundRestartAbandoned();
        return;
    }

    ogg_sound_restart_pending = false;
    ogg_paused = false;
    startup_intro_clock_ms = Sys_Milliseconds();
    Com_DPrintf("Q2PRO-X startup intro moved to restarted sound backend\n");
}

void OGG_SoundRestartAbandoned(void)
{
    if (!ogg_sound_restart_pending)
        return;

    ogg_sound_restart_pending = false;
    ogg_paused = false;
    consume_startup_intro("sound-device restart retries exhausted");
    ogg_close();
    if (ogg_pkt)
        av_packet_unref(ogg_pkt);
    if (ogg_frame_in)
        av_frame_unref(ogg_frame_in);
    if (ogg_frame_out)
        av_frame_unref(ogg_frame_out);
    if (ogg_swr_ctx)
        swr_close(ogg_swr_ctx);
    ogg_swr_draining = false;
}

static int read_packet(AVPacket *pkt)
{
    while (1) {
        int ret = av_read_frame(ogg.fmt_ctx, pkt);
        if (ret < 0)
            return ret;
        if (pkt->stream_index == ogg.stream_index)
            return ret;
        av_packet_unref(pkt);
    }
}

static int decode_frame(void)
{
    AVCodecContext *dec = ogg.dec_ctx;
    AVPacket *pkt = ogg_pkt;

    while (1) {
        int ret = avcodec_receive_frame(dec, ogg_frame_in);
        if (ret != AVERROR(EAGAIN))
            return ret;

        ret = read_packet(pkt);
        if (ret == AVERROR_EOF) {
            ret = avcodec_send_packet(dec, NULL);
        } else if (ret >= 0) {
            ret = avcodec_send_packet(dec, pkt);
            av_packet_unref(pkt);
        }
        if (ret < 0)
            return ret;
    }
}

static bool ogg_rewind(void)
{
    if (startup_intro_state == STARTUP_INTRO_ACTIVE || ogg_manual_play ||
        !ogg_enable->integer || ogg_shuffle->integer)
        return false;

    int ret = av_seek_frame(ogg.fmt_ctx, ogg.stream_index, 0, AVSEEK_FLAG_BACKWARD);
    if (ret < 0)
        return false;

    avcodec_flush_buffers(ogg.dec_ctx);
    ret = decode_frame();
    if (ret < 0)
        return false;

    Com_DPrintf("Rewind successful\n");
    return true;
}

static bool decode_next_frame(void)
{
    if (!ogg.dec_ctx)
        return false;

    int ret = decode_frame();
    if (ret >= 0)
        return true;

    if (ret == AVERROR_EOF)
        Com_DPrintf("%s decoding audio\n", av_err2str(ret));
    else
        Com_EPrintf("Error decoding audio: %s\n", av_err2str(ret));

    // try to rewind if possible
    if (ogg_rewind())
        return true;

    // Startup intro is strictly one-shot.  Decoder EOF is earlier than the
    // audible end because converted/raw samples are still queued.  Close the
    // decoder now, but do not start the peak hold until that queue is empty.
    if (startup_intro_state == STARTUP_INTRO_ACTIVE) {
        startup_intro_decoder_eof = true;
        ogg_close();
        return false;
    }

    // play next file
    ogg_close();
    OGG_Play();

    return ogg.dec_ctx && decode_frame() >= 0;
}

static int reconfigure_swr(void)
{
    AVFrame *in = ogg_frame_in;
    AVFrame *out = ogg_frame_out;
    int sample_rate = S_GetSampleRate();
    int ret;

    if (!sample_rate)
        sample_rate = out->sample_rate;
    if (!sample_rate)
        sample_rate = in->sample_rate;

    swr_close(ogg_swr_ctx);
    av_frame_unref(out);

    out->ch_layout = (AVChannelLayout)AV_CHANNEL_LAYOUT_STEREO;
    out->format = s_supports_float ? AV_SAMPLE_FMT_FLT : AV_SAMPLE_FMT_S16;
    out->sample_rate = sample_rate;
    out->nb_samples = MAX_RAW_SAMPLES;

    char buf[MAX_QPATH];
    av_channel_layout_describe(&in->ch_layout, buf, sizeof(buf));

    Com_DDPrintf("Initializing SWR\n"
                 "Input : %d Hz, %s, %s\n"
                 "Output: %d Hz, stereo, %s\n",
                 in->sample_rate, buf,
                 av_get_sample_fmt_name(in->format),
                 out->sample_rate,
                 av_get_sample_fmt_name(out->format));

    ret = swr_config_frame(ogg_swr_ctx, out, in);
    if (ret < 0)
        return ret;

    ret = swr_init(ogg_swr_ctx);
    if (ret < 0)
        return ret;

    ret = av_frame_get_buffer(out, 0);
    if (ret < 0)
        return ret;

    return 0;
}

static void flush_samples(const AVFrame *out)
{
    Com_DDDPrintf("%d raw samples\n", out->nb_samples);

    /* The Q2PRO-X startup intro is a separate startup event, not ordinary
     * OGG/menu/server music.  It uses full source gain under the normal master
     * sound/backend gain and is deliberately independent of ogg_volume. */
    float gain = startup_intro_state == STARTUP_INTRO_ACTIVE
               ? 1.0f : ogg_volume->value;
    /* The map-load ramp is NOT applied here.  It belongs to the stream, not
     * to a batch: the backend keeps it separately and multiplies it in, so a
     * submission during a fade cannot reset the stream to full volume, and the
     * software mixer does not end up applying the curve twice. */
    /* Unconditional: the ramp only starts moving once audio is delivered, so
     * gating this on the gain already being below 1 could never start it. */
    S_Q2PX_MapLoadFadeAdvance(out->nb_samples, out->sample_rate);
    if (Cvar_VariableInteger("s_q2px_fade_trace") > 1 &&
        S_Q2PX_MapLoadFadeActive()) {
        /* Peak of the block as submitted.  A ramp that works shows this
         * falling smoothly; a stream that was cut shows nothing at all. */
        float peak = 0;
        int n = out->nb_samples * out->ch_layout.nb_channels;
        if (out->format == AV_SAMPLE_FMT_S16) {
            const int16_t *s = (const int16_t *)out->data[0];
            for (int i = 0; i < n; i++) {
                float v = fabsf(s[i] / 32768.0f);
                if (v > peak) peak = v;
            }
        } else if (out->format == AV_SAMPLE_FMT_FLT) {
            const float *s = (const float *)out->data[0];
            for (int i = 0; i < n; i++) {
                float v = fabsf(s[i]);
                if (v > peak) peak = v;
            }
        }
        Com_Printf("[FADE] ogg block: intro_state %d fmt %d gain %.3f peak %.4f\n",
                   startup_intro_state, (int)out->format, gain, peak * gain);
    }
    if (!HA_MusicRaw(HA_BUS_OGG, out->nb_samples, out->sample_rate,
                            av_get_bytes_per_sample(out->format),
                            out->ch_layout.nb_channels, out->data[0], gain))
        HA_MusicDrop(HA_BUS_OGG);
}

static int convert_frame(AVFrame *out, AVFrame *in)
{
    int ret = swr_convert_frame(ogg_swr_ctx, out, in);
    if (ret < 0)
        return ret;
    in->nb_samples = 0; // don't convert again
    return 0;
}

static int convert_audio(void)
{
    AVFrame *in = ogg_frame_in;
    AVFrame *out = ogg_frame_out;
    int ret = 0, need, have = 0;

    if (ogg_paused)
        return 0;

    // get available free space
    need = HA_MusicNeed(HA_BUS_OGG);
    if (need <= 0)
        return 0;

    Q_assert(need <= MAX_RAW_SAMPLES);
    out->nb_samples = need;

drain:
    if (ogg_swr_draining) {
        ret = swr_convert_frame(ogg_swr_ctx, out, NULL);
        if (ret < 0)
            return ret;
        if (out->nb_samples) {
            flush_samples(out);
            return 0;
        }

        Com_DDPrintf("Draining done\n");
        ogg_swr_draining = false;

        if (!ogg.dec_ctx) {
            // playback just stopped
            swr_close(ogg_swr_ctx);
            av_frame_unref(in);
            av_frame_unref(out);
            return 0;
        }

        ret = reconfigure_swr();
        if (ret < 0)
            return ret;
        ret = convert_frame(NULL, in);
        if (ret < 0)
            return ret;
    }

    // see how much we buffered
    if (swr_is_initialized(ogg_swr_ctx)) {
        have = swr_get_out_samples(ogg_swr_ctx, 0);
        if (have < 0)
            return have;
    }

    // buffer more frames to fill available space
    while (have < need) {
        if (!decode_next_frame()) {
            if (!swr_is_initialized(ogg_swr_ctx))
                return 0;
            Com_DDPrintf("No next frame, draining\n");
            ogg_swr_draining = true;
            goto drain;
        }

        // work around swr channel layout bug
        if (in->ch_layout.order == AV_CHANNEL_ORDER_UNSPEC)
            av_channel_layout_default(&in->ch_layout, in->ch_layout.nb_channels);

        // now that we have a frame, configure swr
        if (!swr_is_initialized(ogg_swr_ctx)) {
            ret = reconfigure_swr();
            if (ret < 0)
                return ret;
        }

        have = swr_get_out_samples(ogg_swr_ctx, in->nb_samples);
        if (have < 0)
            return have;
        if (have < need) {
            ret = convert_frame(NULL, in);
            if (ret < 0)
                break;
        }
    }

    // now output what we have
    if (ret >= 0)
        ret = convert_frame(out, in);

    if (ret == AVERROR_INPUT_CHANGED) {
        // wait for swr buffer to drain, then reconfigure
        Com_DDPrintf("Input changed, draining\n");
        ogg_swr_draining = true;
        goto drain;
    }

    if (ret < 0)
        return ret;

    if (out->nb_samples)
        flush_samples(out);

    return 0;
}

static void startup_intro_finish_map_load_fade_(void);

void OGG_Update(void)
{
    startup_intro_sync_clock_();
    /* A map load started a ramp; end the Intro for real once it is silent. */
    startup_intro_finish_map_load_fade_();

    /* Ordinary music has its own version of the same thing: the switch the map
     * load asked for was held back so the old track could fade out. */
    if (ogg_mapload_switch_pending && S_Q2PX_MapLoadFadeDone()) {
        ogg_mapload_switch_pending = false;
        S_Q2PX_MapLoadFadeReset();
        OGG_Play();
    }

    if (startup_intro_state == STARTUP_INTRO_ACTIVE && startup_intro_silent &&
        startup_intro_visual_ms >= startup_intro_duration_ms)
        begin_startup_intro_fade_("silent presentation complete");

    if (startup_intro_state == STARTUP_INTRO_ACTIVE &&
        startup_intro_decoder_eof && !ogg_swr_draining &&
        !HA_MusicHave(HA_BUS_OGG))
        begin_startup_intro_fade_("audible EOF");

    if (startup_intro_resume_music &&
        startup_intro_state == STARTUP_INTRO_CONSUMED) {
        startup_intro_resume_music = false;
        OGG_Play();
    }

    /* Loss of focus is mute, not pause; keep EOF and map-load fades moving.
     * The explicit ogg/demo pause gates still own their decoder/bus state. */
    if (!s_started)
        return;

    if (!ogg.dec_ctx && !ogg_swr_draining) {
        // resume auto playback if manual playback just stopped
        if (ogg_manual_play && !HA_MusicHave(HA_BUS_OGG)) {
            ogg_manual_play = false;
            OGG_Play();
        }
        if (!ogg.dec_ctx)
            return;
    }

    int ret = convert_audio();
    if (ret < 0) {
        Com_EPrintf("Error converting audio: %s\n", av_err2str(ret));
        OGG_Stop();
    }
}

static void add_music_dir(const char *path, unsigned flags)
{
    char fullpath[MAX_OSPATH];
    size_t len;

    len = Q_snprintf(fullpath, sizeof(fullpath), "%s/music", path);
    if (len >= sizeof(fullpath))
        return;

    listfiles_t list = { .filter = extensions, .flags = flags };
    Sys_ListFiles_r(&list, fullpath, 0);
    FS_FinalizeList(&list);

    if (HashMap_Size(trackmap) > MAX_LISTED_FILES - list.count) {
        FS_FreeList(list.files);
        return;
    }

    for (int i = 0; i < list.count; i++) {
        char *val = list.files[i];
        char base[MAX_OSPATH];

        COM_StripExtension(base, val + len + 1, sizeof(base));
        if (!lookup_track(base)) {
            char *key = Z_CopyString(base);
            HashMap_Insert(trackmap, &key, &val);
            Com_DDPrintf("Adding %s\n", val);
        } else {
            Z_Free(val);
        }
    }

    Z_Free(list.files);
}

static void free_track_list(void)
{
    if (trackmap) {
        for (int i = 0; i < trackcount; i++) {
            Z_Free(*HashMap_GetKey  (char *, trackmap, i));
            Z_Free(*HashMap_GetValue(char *, trackmap, i));
        }

        HashMap_Destroy(trackmap);
        trackmap = NULL;
    }

    Z_Free(tracklist);
    tracklist  = NULL;
    trackcount = trackindex = 0;
}

void OGG_LoadTrackList(void)
{
    if (!*extensions)
        return;

    free_track_list();

    trackmap = HashMap_Create(char *, char *, HashCaseStr, HashCaseStrCmp);

    const char *path = NULL;
    while ((path = FS_NextPath(path)))
        add_music_dir(path, FS_SEARCH_RECURSIVE);

    // GOG hacks. not recursing here to avoid security issues.
    if (sys_homedir->string[0])
        add_music_dir(sys_homedir->string, 0);

    add_music_dir(sys_basedir->string, 0);

    // prepare tracklist for shuffling
    trackcount = HashMap_Size(trackmap);
    tracklist  = Z_Malloc(trackcount * sizeof(tracklist[0]));

    for (int i = 0; i < trackcount; i++)
        tracklist[i] = *HashMap_GetValue(const char *, trackmap, i);

    Com_DPrintf("Found %d music tracks.\n", trackcount);
}

static void OGG_Play_f(void)
{
    if (Cmd_Argc() < 3) {
        Com_Printf("Usage: %s %s <track>\n", Cmd_Argv(0), Cmd_Argv(1));
        return;
    }

    if (!s_started) {
        Com_Printf("Sound system not started.\n");
        return;
    }

    if (cls.state == ca_cinematic) {
        Com_Printf("Can't play music in cinematic mode.\n");
        return;
    }

    const char *path = lookup_track_path(Cmd_Argv(2));
    if (!path) {
        Com_Printf("No such track: %s\n", Cmd_Argv(2));
        return;
    }

    if (!strcmp(Cmd_Argv(3), "soft"))
        ogg_close();
    else
        OGG_Stop();

    if (ogg_play(path))
        ogg_manual_play = true;
}

static void OGG_Info_f(void)
{
    if (ogg.fmt_ctx)
        av_dump_format(ogg.fmt_ctx, 0, ogg.fmt_ctx->url, 0);
    else
        Com_Printf("Playback stopped.\n");
}

static void OGG_Cmd_c(genctx_t *ctx, int argnum)
{
    if (argnum == 1) {
        Prompt_AddMatch(ctx, "info");
        Prompt_AddMatch(ctx, "play");
        Prompt_AddMatch(ctx, "stop");
        Prompt_AddMatch(ctx, "next");
        Prompt_AddMatch(ctx, "pause");
        return;
    }

    if (argnum == 2 && !strcmp(Cmd_Argv(1), "play")) {
        ctx->ignorecase = true;
        for (int i = 0; i < trackcount; i++)
            Prompt_AddMatch(ctx, *HashMap_GetKey(const char *, trackmap, i));
    }
}

static void OGG_Next_f(void)
{
    if (!s_started) {
        Com_Printf("Sound system not started.\n");
        return;
    }

    if (cls.state == ca_cinematic) {
        Com_Printf("Can't play music in cinematic mode.\n");
        return;
    }

    ogg_manual_play = false;
    ogg.autotrack[0] = 0;

    OGG_Play();
}

static void OGG_Pause_f(void)
{
    if (!ogg.dec_ctx) {
        Com_Printf("Playback stopped.\n");
        return;
    }

    startup_intro_sync_clock_();
    if (Cmd_Argc() > 2)
        ogg_paused = Q_atoi(Cmd_Argv(2));
    else
        ogg_paused ^= true;
    startup_intro_clock_ms = Sys_Milliseconds();

    HA_MusicPause(HA_BUS_OGG, ogg_paused);
}

static void OGG_Cmd_f(void)
{
    const char *cmd = Cmd_Argv(1);

    if (!strcmp(cmd, "info"))
        OGG_Info_f();
    else if (!strcmp(cmd, "play"))
        OGG_Play_f();
    else if (!strcmp(cmd, "stop"))
        OGG_Stop();
    else if (!strcmp(cmd, "next"))
        OGG_Next_f();
    else if (!strcmp(cmd, "pause") || !strcmp(cmd, "toggle"))
        OGG_Pause_f();
    else
        Com_Printf("Usage: %s <info|play|stop|next|pause>\n", Cmd_Argv(0));
}

static void ogg_enable_changed(cvar_t *self)
{
    if (cls.state == ca_cinematic || ogg_manual_play)
        return;

    /* ogg_enable owns ordinary menu/server music only.  The independently
     * authorized startup intro must not pause, resume or stop when players
     * keep normal music disabled. */
    if (startup_intro_is_presenting_())
        return;

    // pause/resume if already playing
    if (ogg.dec_ctx) {
        ogg_paused = !self->integer;
        HA_MusicPause(HA_BUS_OGG, ogg_paused);
        return;
    }

    if (self->integer)
        OGG_Play();
    else
        OGG_Stop();
}

static void ogg_volume_changed(cvar_t *self)
{
    Cvar_ClampValue(self, 0, 1);
}

static void ogg_menu_track_changed(cvar_t *self)
{
    if (cls.state < ca_connected)
        OGG_Play();
}

static void ogg_remap_tracks_changed(cvar_t *self)
{
    if (cls.state >= ca_connected)
        OGG_Play();
}

static void q2prox_startup_intro_changed(cvar_t *self)
{
    Cvar_ClampValue(self, 0, 1);

    /* Enabling arms the next eligible process only.  Disabling the currently
     * active event is immediate, drops its queued raw samples, and then lets
     * ordinary context music resume if one is configured. */
    if (!self->integer && startup_intro_is_presenting_()) {
        if (startup_intro_state == STARTUP_INTRO_ACTIVE)
            OGG_Stop();
        else
            consume_startup_intro("disabled by cl_q2prox_startup_intro");
        OGG_Play();
    }
}

void OGG_StartupIntroMapLoadBegan(void)
{
    if (startup_intro_state == STARTUP_INTRO_PENDING) {
        consume_startup_intro("map load began before playback");
        return;
    }
    if (!startup_intro_is_presenting_())
        return;

    /* Let it fade instead of stopping dead.  The decoder keeps running and its
     * gain keeps falling; OGG_Update() finishes the job when the ramp reaches
     * zero.  Everything else about the transition is unchanged. */
    S_Q2PX_MapLoadFadeBegin();
    startup_intro_fade_out_pending = true;
}

/* Q2PRO-X 1.5 — the player dismissed the Intro from the menu button.
 *
 * Exactly the same transition a map load performs, for exactly the same reason:
 * he asked for it to end, not to be cut off.  The ramp runs, the decoder keeps
 * feeding it, and OGG_Update() consumes the presentation once there is nothing
 * left to hear.  Nothing about the shape of the ending differs from the one he
 * already accepted; only the trigger does. */
bool OGG_StartupIntroUserDismiss(void)
{
    if (startup_intro_state == STARTUP_INTRO_PENDING) {
        consume_startup_intro("dismissed from the menu before playback");
        return true;
    }
    if (!startup_intro_is_presenting_())
        return false;
    if (startup_intro_fade_out_pending)
        return false;               /* already on its way out */

    S_Q2PX_MapLoadFadeBegin();
    startup_intro_fade_out_pending = true;
    return true;
}

/* Called from the ordinary music pump.  Finishes what the map-load fade - or
 * the menu dismiss button - started, once there is nothing left to hear. */
static void startup_intro_finish_map_load_fade_(void)
{
    if (!startup_intro_fade_out_pending || !S_Q2PX_MapLoadFadeDone())
        return;
    startup_intro_fade_out_pending = false;
    consume_startup_intro("map load began");
    if (ogg.dec_ctx)
        OGG_Stop();
    S_Q2PX_MapLoadFadeReset();
}

void OGG_StartupIntroSoundUnavailable(void)
{
    /* A default-device transition can briefly fail to open while Windows is
     * still moving the endpoint.  The bounded sound retry owns recovery; keep
     * the decoder and paused presentation alive until it succeeds or explicitly
     * calls OGG_SoundRestartAbandoned(). */
    if (ogg_sound_restart_pending || startup_intro_silent)
        return;
    if (startup_intro_is_presenting_()) {
        if (ogg.dec_ctx)
            OGG_Stop();
        else
            consume_startup_intro("sound unavailable");
    }
    else if (startup_intro_state == STARTUP_INTRO_PENDING)
        consume_startup_intro("initial sound startup unavailable");
}

static const char *startup_intro_state_name_(void)
{
    switch (startup_intro_state) {
    case STARTUP_INTRO_PENDING:  return "pending";
    case STARTUP_INTRO_ACTIVE:   return "active";
    case STARTUP_INTRO_FADING:   return "fading";
    case STARTUP_INTRO_CONSUMED: return "consumed";
    default:                     return "invalid";
    }
}

static void StartupIntro_Info_f(void)
{
    startup_intro_sync_clock_();
    bool compositor_ready = false, compositor_failed = false;
    unsigned compositor_draws = 0;
    R_GetStartupIntroMenuDiagnostics(&compositor_ready, &compositor_failed,
                                     &compositor_draws);
    Com_Printf(
        "Q2PRO-X startup intro\n"
        " state              : %s\n"
        " cold-start eligible: %s\n"
        " master             : %d\n"
        " terminal reason    : %s\n"
        " selected           : locale=%s pool=%s directory entry=%s\n"
        " optional PAK       : %s (%" PRId64 " bytes)\n"
        " directory          : %s\n"
        " intro music        : %s\n"
        " custom AVIO        : %s%s\n"
        " decoder            : %s\n"
        " menu compositor    : %s, %u draw calls (last main-menu frame)\n"
        " paused / time      : %s / %.3f s\n",
        startup_intro_state_name_(),
        Com_IsColdIdleStartup() ? "yes" : "no",
        cl_q2prox_startup_intro ? cl_q2prox_startup_intro->integer : 0,
        startup_intro_terminal_reason,
        startup_intro_russian ? "ru" : "en",
        startup_intro_pool_selected >= 0
            ? va("%d/%u", startup_intro_pool_selected + 1,
                 startup_intro_pool_count) : "none",
        startup_intro_selected >= 0
            ? va("%d", startup_intro_selected + 1) : "none",
        Q2PROX_STARTUP_INTRO_PAK_REL,
        startup_intro_pak_length,
        startup_intro_pak_valid ? "valid" : "not validated",
        startup_intro_silent ? "off (visual only)" : "decoded from PAK",
        startup_intro_custom_io_open ? "open" : "closed",
        startup_intro_custom_io_used ? " (used this process)" : "",
        startup_intro_open_reason,
        compositor_failed ? "failed" : (compositor_ready ? "ready" : "not built"),
        compositor_draws,
        ogg_paused ? "yes" : "no", startup_intro_visual_ms * 0.001);
}

static const cmdreg_t c_ogg[] = {
    { "ogg", OGG_Cmd_f, OGG_Cmd_c },
    { "startup_intro_info", StartupIntro_Info_f },
    { NULL }
};

void OGG_Init(void)
{
    ogg_enable = Cvar_Get("ogg_enable", "1", 0);
    ogg_enable->changed = ogg_enable_changed;
    ogg_volume = Cvar_Get("ogg_volume", "1", 0);
    ogg_volume->changed = ogg_volume_changed;
    ogg_shuffle = Cvar_Get("ogg_shuffle", "0", 0);
    ogg_menu_track = Cvar_Get("ogg_menu_track", "0", 0);
    ogg_menu_track->changed = ogg_menu_track_changed;
    ogg_remap_tracks = Cvar_Get("ogg_remap_tracks", "1", 0);
    ogg_remap_tracks->changed = ogg_remap_tracks_changed;
    cl_q2prox_startup_intro = Cvar_Get("cl_q2prox_startup_intro", "1",
        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_q2prox_startup_intro->changed = q2prox_startup_intro_changed;

    /* Com_IsColdIdleStartup consumes the already-tokenized argv authority.
     * +set triples have been removed; any remaining explicit startup action
     * (map/connect/demo/cinematic/alias/URL) suppresses decoder work entirely. */
    if (startup_intro_state == STARTUP_INTRO_PENDING && !Com_IsColdIdleStartup())
        consume_startup_intro("explicit command-line startup action");

    Cmd_Register(c_ogg);

    init_formats();

    OGG_LoadTrackList();

    Q_assert(ogg_pkt = av_packet_alloc());
    Q_assert(ogg_frame_in = av_frame_alloc());
    Q_assert(ogg_frame_out = av_frame_alloc());
    Q_assert(ogg_swr_ctx = swr_alloc());
}

void OGG_Shutdown(void)
{
    /* Client/sound reinitialization in the same process must never replay the
     * startup event. */
    if (startup_intro_state != STARTUP_INTRO_CONSUMED)
        consume_startup_intro("music subsystem shutdown");

    ogg_close();

    av_packet_free(&ogg_pkt);
    av_frame_free(&ogg_frame_in);
    av_frame_free(&ogg_frame_out);
    swr_free(&ogg_swr_ctx);

    ogg_swr_draining = false;
    ogg_sound_restart_pending = false;
    ogg_manual_play = false;
    ogg_paused = false;

    free_track_list();
}
