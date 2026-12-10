/*
Copyright (C) 2026 Q2PRO-X

online_music_stream.c - Q2PRO-X online music decode core.

Stable 1.4 path: a libcurl worker thread downloads the resolved MP3 into RAM,
then the sound thread decodes it from a complete in-memory buffer.  The game
thread never waits for audio network I/O, and seek stays exact/stable because
FFmpeg can seek inside the complete custom AVIO buffer.

The PROMODJ provider resolves track pages to the faster /download/<id>/ MP3 URL
before this layer starts, so this is still quick in practice while avoiding the
broken progressive-ring underruns seen in the first streaming attempt.
*/

#include "sound.h"
#include "../health_ambient.h"
#include "../online_music.h"

extern cvar_t *cl_music_online_console_status;

#define OM_CONSOLE (cl_music_online_console_status && cl_music_online_console_status->integer)

#if USE_AVCODEC

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libswresample/swresample.h>

#include <pthread.h>
#include <stdatomic.h>

extern cvar_t *cl_music_online_connect_timeout_sec;
extern cvar_t *cl_music_online_network_timeout_sec;
extern cvar_t *cl_music_online_debug;

extern bool OnlineMusic_HostIsPromodj(const char *url);

#define OM_DBG(level) (OM_CONSOLE && cl_music_online_debug && cl_music_online_debug->integer >= (level))

#define OMS_FETCH_CAP_BYTES     (96u * 1024u * 1024u)
#define OMS_AVIO_BUFSZ          32768

typedef enum {
    OMS_STOPPED = 0,
    OMS_LOADING,
    OMS_PLAYING,
    OMS_PAUSED,
    OMS_ENDED,
    OMS_ERROR,
} oms_state_t;

static atomic_int       oms_state = OMS_STOPPED;
static pthread_t        oms_worker;
static bool             oms_worker_running;
static atomic_bool      oms_cancel;
static atomic_bool      oms_fetch_done;
static atomic_bool      oms_fetch_ok;
static atomic_size_t    oms_fetch_size;
static unsigned char   *oms_buf;
static size_t           oms_cap;
static char             oms_url[1024];

static AVFormatContext   *oms_fmt;
static AVCodecContext    *oms_dec;
static AVIOContext       *oms_avio;
static int                oms_stream_index;
static int64_t            oms_read_pos;
static AVPacket          *oms_pkt;
static AVFrame           *oms_in;
static AVFrame           *oms_out;
static struct SwrContext *oms_swr;
static bool               oms_swr_draining;
static bool               oms_waiting_for_output;
static bool               oms_decode_open;
static bool               oms_paused;
static bool               oms_inited;
static int                oms_pos_ms;
static int                oms_dur_ms;
/* HF1 round 5 (Defect 1): the backend the resampler output was chosen for,
 * and the batches the backend refused (shown by music_online_info). */
static unsigned           oms_backend_gen;
static unsigned           oms_refused;

static size_t oms_curl_write(char *ptr, size_t sz, size_t nm, void *ud)
{
    (void)ud;
    if (atomic_load(&oms_cancel))
        return 0;

    size_t add = sz * nm;
    size_t have = atomic_load(&oms_fetch_size);
    if (have + add > oms_cap) {
        if (have + add > OMS_FETCH_CAP_BYTES)
            return 0;
        size_t newcap = oms_cap ? oms_cap * 2 : (1u << 20);
        while (newcap < have + add)
            newcap *= 2;
        if (newcap > OMS_FETCH_CAP_BYTES)
            newcap = OMS_FETCH_CAP_BYTES;
        unsigned char *nb = av_realloc(oms_buf, newcap);
        if (!nb)
            return 0;
        oms_buf = nb;
        oms_cap = newcap;
    }
    memcpy(oms_buf + have, ptr, add);
    atomic_store(&oms_fetch_size, have + add);
    return add;
}

#if USE_CURL
#include <curl/curl.h>
static int oms_curl_progress(void *u, curl_off_t dt, curl_off_t dn, curl_off_t ut, curl_off_t un)
{
    (void)u; (void)dt; (void)dn; (void)ut; (void)un;
    return atomic_load(&oms_cancel) ? 1 : 0;
}
#endif

static void *oms_worker_func(void *arg)
{
    (void)arg;
#if USE_CURL
    CURL *curl = curl_easy_init();
    if (curl) {
        long connect_to = cl_music_online_connect_timeout_sec ? cl_music_online_connect_timeout_sec->integer : 5;
        long low_speed_time = cl_music_online_network_timeout_sec ? cl_music_online_network_timeout_sec->integer : 10;

        curl_easy_setopt(curl, CURLOPT_URL, oms_url);
        curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
        curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 5L);
        curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "http,https");
        curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS_STR, "http,https");
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, connect_to);
        curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1024L);
        curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, low_speed_time);
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, oms_curl_progress);
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, oms_curl_write);
        curl_easy_setopt(curl, CURLOPT_USERAGENT, com_version->string);
        curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);
        CURLcode ret = curl_easy_perform(curl);
        curl_easy_cleanup(curl);
        atomic_store(&oms_fetch_ok,
                     ret == CURLE_OK && !atomic_load(&oms_cancel) &&
                     atomic_load(&oms_fetch_size) > 0);
        if (ret != CURLE_OK && !atomic_load(&oms_cancel) && OM_DBG(OM_DBG_LIFECYCLE))
            Com_Printf("[online_music] download failed: %s\n", curl_easy_strerror(ret));
    } else {
        atomic_store(&oms_fetch_ok, false);
    }
#else
    atomic_store(&oms_fetch_ok, false);
#endif
    atomic_store(&oms_fetch_done, true);
    return NULL;
}

static void oms_join_worker(void)
{
    if (oms_worker_running) {
        atomic_store(&oms_cancel, true);
        pthread_join(oms_worker, NULL);
        oms_worker_running = false;
    }
}

static int oms_avio_read(void *opaque, uint8_t *buf, int size)
{
    (void)opaque;
    size_t avail = atomic_load(&oms_fetch_size);
    if ((size_t)oms_read_pos >= avail)
        return AVERROR_EOF;
    size_t n = avail - (size_t)oms_read_pos;
    if (n > (size_t)size)
        n = (size_t)size;
    memcpy(buf, oms_buf + oms_read_pos, n);
    oms_read_pos += (int64_t)n;
    return (int)n;
}

static int64_t oms_avio_seek(void *opaque, int64_t off, int whence)
{
    (void)opaque;
    size_t avail = atomic_load(&oms_fetch_size);
    int64_t np;
    if (whence == AVSEEK_SIZE)
        return (int64_t)avail;
    if (whence == SEEK_CUR)
        np = oms_read_pos + off;
    else if (whence == SEEK_END)
        np = (int64_t)avail + off;
    else
        np = off;
    if (np < 0)
        np = 0;
    if (np > (int64_t)avail)
        np = (int64_t)avail;
    oms_read_pos = np;
    return np;
}

static void oms_decode_close(void)
{
    if (oms_swr)
        swr_close(oms_swr);
    avcodec_free_context(&oms_dec);
    if (oms_fmt)
        avformat_close_input(&oms_fmt);
    if (oms_avio) {
        av_freep(&oms_avio->buffer);
        avio_context_free(&oms_avio);
    }
    oms_stream_index = -1;
    oms_read_pos = 0;
    oms_waiting_for_output = false;
    oms_swr_draining = false;
    oms_decode_open = false;
    oms_pos_ms = 0;
    oms_dur_ms = 0;
}

static bool oms_decode_open_complete(void)
{
    unsigned char *avio_buf = av_malloc(OMS_AVIO_BUFSZ);
    if (!avio_buf)
        return false;
    oms_read_pos = 0;
    oms_avio = avio_alloc_context(avio_buf, OMS_AVIO_BUFSZ, 0, NULL,
                                  oms_avio_read, NULL, oms_avio_seek);
    if (!oms_avio) {
        av_free(avio_buf);
        return false;
    }
    oms_fmt = avformat_alloc_context();
    if (!oms_fmt) {
        av_freep(&oms_avio->buffer);
        avio_context_free(&oms_avio);
        return false;
    }
    oms_fmt->pb = oms_avio;
    oms_fmt->flags |= AVFMT_FLAG_CUSTOM_IO;

    int ret = avformat_open_input(&oms_fmt, NULL, NULL, NULL);
    if (ret < 0) {
        Com_DPrintf("[online_music] open_input failed: %s\n", av_err2str(ret));
        if (oms_avio) {
            av_freep(&oms_avio->buffer);
            avio_context_free(&oms_avio);
        }
        return false;
    }
    if ((ret = avformat_find_stream_info(oms_fmt, NULL)) < 0)
        goto fail;
    ret = av_find_best_stream(oms_fmt, AVMEDIA_TYPE_AUDIO, -1, -1, NULL, 0);
    if (ret < 0)
        goto fail;
    oms_stream_index = ret;

    const AVCodec *dec = avcodec_find_decoder(oms_fmt->streams[oms_stream_index]->codecpar->codec_id);
    if (!dec)
        goto fail;
    oms_dec = avcodec_alloc_context3(dec);
    if (!oms_dec)
        goto fail;
    if ((ret = avcodec_parameters_to_context(oms_dec, oms_fmt->streams[oms_stream_index]->codecpar)) < 0)
        goto fail;
    oms_dec->pkt_timebase = oms_fmt->streams[oms_stream_index]->time_base;
    if ((ret = avcodec_open2(oms_dec, dec, NULL)) < 0)
        goto fail;

    oms_swr_draining = false;
    oms_pos_ms = 0;
    oms_dur_ms = (oms_fmt->duration > 0) ? (int)(oms_fmt->duration / (AV_TIME_BASE / 1000)) : 0;
    oms_decode_open = true;
    if (OM_DBG(OM_DBG_LIFECYCLE))
        Com_Printf("[online_music] decode opened (%u bytes RAM)\n",
                   (unsigned)atomic_load(&oms_fetch_size));
    return true;

fail:
    Com_DPrintf("[online_music] decode setup failed: %s\n", av_err2str(ret));
    oms_decode_close();
    return false;
}

static int oms_read_packet(AVPacket *pkt)
{
    while (1) {
        int ret = av_read_frame(oms_fmt, pkt);
        if (ret < 0)
            return ret;
        if (pkt->stream_index == oms_stream_index)
            return ret;
        av_packet_unref(pkt);
    }
}

static int oms_decode_frame(void)
{
    while (1) {
        int ret = avcodec_receive_frame(oms_dec, oms_in);
        if (ret != AVERROR(EAGAIN))
            return ret;
        ret = oms_read_packet(oms_pkt);
        if (ret == AVERROR_EOF) {
            ret = avcodec_send_packet(oms_dec, NULL);
        } else if (ret >= 0) {
            ret = avcodec_send_packet(oms_dec, oms_pkt);
            av_packet_unref(oms_pkt);
        }
        if (ret < 0)
            return ret;
    }
}

static int oms_reconfigure_swr(void)
{
    AVFrame *in = oms_in;
    AVFrame *out = oms_out;
    int sample_rate = S_GetSampleRate();
    if (!sample_rate)
        sample_rate = in->sample_rate;

    swr_close(oms_swr);
    av_frame_unref(out);
    out->ch_layout = (AVChannelLayout)AV_CHANNEL_LAYOUT_STEREO;
    out->format = s_supports_float ? AV_SAMPLE_FMT_FLT : AV_SAMPLE_FMT_S16;
    out->sample_rate = sample_rate;
    out->nb_samples = MAX_RAW_SAMPLES;

    int ret = swr_config_frame(oms_swr, out, in);
    if (ret < 0)
        return ret;
    if ((ret = swr_init(oms_swr)) < 0)
        return ret;
    oms_backend_gen = S_BackendGeneration();
    if ((ret = av_frame_get_buffer(out, 0)) < 0)
        return ret;
    return 0;
}

static void oms_flush_samples(const AVFrame *out)
{
    float vol = OnlineMusic_EffectiveVolume();
    /* A map load ramps this down instead of cutting it.  Multiplier
     * only - cl_music_online_volume keeps its value. */
    /* The map-load ramp belongs to the stream, not to this batch; the
     * backend keeps it separately and multiplies it in. */
    /* Unconditional: the ramp only starts moving once audio is delivered, so
     * gating this on the gain already being below 1 could never start it. */
    S_Q2PX_MapLoadFadeAdvance(out->nb_samples, out->sample_rate);
    if (!HA_MusicRaw(HA_BUS_ONLINE, out->nb_samples, out->sample_rate,
                            av_get_bytes_per_sample(out->format),
                            out->ch_layout.nb_channels,
                            out->data[0], vol)) {
        /* HF1 round 5: refused audio was not heard - the position the player
         * sees does not move for it. */
        HA_MusicDrop(HA_BUS_ONLINE);
        oms_refused++;
        return;
    }
    if (out->sample_rate > 0)
        oms_pos_ms += (int)((int64_t)out->nb_samples * 1000 / out->sample_rate);
}

typedef enum { OMS_PUMP_OK, OMS_PUMP_ENDED, OMS_PUMP_ERROR } oms_pump_result_t;

static int oms_convert_frame(AVFrame *out, AVFrame *in)
{
    int ret = swr_convert_frame(oms_swr, out, in);
    if (ret < 0)
        return ret;
    in->nb_samples = 0;
    return 0;
}

static oms_pump_result_t oms_pump_once(void)
{
    AVFrame *in = oms_in;
    AVFrame *out = oms_out;
    int ret = 0, need, have = 0;

    /* HF1 round 5 (Defect 1): the output (rate, float or 16-bit) was chosen
     * for the backend of the moment.  After a driver switch, a restart with
     * another rate or format, the 32-bit helper failing or a device follow,
     * the new backend may accept neither - every batch was refused and the
     * track ran silently to its end.  Re-choose for the backend now running;
     * the decoder keeps its place, so the same track goes on from there. */
    if (swr_is_initialized(oms_swr) && oms_backend_gen != S_BackendGeneration()) {
        swr_close(oms_swr);
        oms_swr_draining = false;
    }

    need = HA_MusicNeed(HA_BUS_ONLINE);
    if (need <= 0)
        return OMS_PUMP_OK;
    if (need > MAX_RAW_SAMPLES)
        need = MAX_RAW_SAMPLES;
    out->nb_samples = need;

drain:
    if (oms_swr_draining) {
        ret = swr_convert_frame(oms_swr, out, NULL);
        if (ret < 0)
            return OMS_PUMP_ERROR;
        if (out->nb_samples) {
            oms_flush_samples(out);
            return OMS_PUMP_OK;
        }
        oms_swr_draining = false;
        return OMS_PUMP_ENDED;
    }

    if (swr_is_initialized(oms_swr)) {
        have = swr_get_out_samples(oms_swr, 0);
        if (have < 0)
            return OMS_PUMP_ERROR;
    }

    while (have < need) {
        ret = oms_decode_frame();
        if (ret < 0) {
            if (!swr_is_initialized(oms_swr))
                return OMS_PUMP_ENDED;
            oms_swr_draining = true;
            goto drain;
        }
        if (in->ch_layout.order == AV_CHANNEL_ORDER_UNSPEC)
            av_channel_layout_default(&in->ch_layout, in->ch_layout.nb_channels);
        if (!swr_is_initialized(oms_swr)) {
            if (oms_reconfigure_swr() < 0)
                return OMS_PUMP_ERROR;
        }
        have = swr_get_out_samples(oms_swr, in->nb_samples);
        if (have < 0)
            return OMS_PUMP_ERROR;
        if (have < need) {
            ret = oms_convert_frame(NULL, in);
            if (ret < 0)
                break;
        }
    }

    if (ret >= 0)
        ret = oms_convert_frame(out, in);
    if (ret == AVERROR_INPUT_CHANGED) {
        oms_swr_draining = true;
        goto drain;
    }
    if (ret < 0)
        return OMS_PUMP_ERROR;
    if (out->nb_samples)
        oms_flush_samples(out);
    return OMS_PUMP_OK;
}

static void oms_av_log_cb(void *avcl, int level, const char *fmt, va_list vl)
{
    (void)avcl;
    (void)level;
    if (!OM_DBG(OM_DBG_STREAM))
        return;
    char line[1024];
    vsnprintf(line, sizeof(line), fmt, vl);
    Com_DPrintf("[ffmpeg] %s", line);
}

static void oms_lazy_init(void)
{
    if (oms_inited)
        return;
    av_log_set_callback(oms_av_log_cb);
    oms_pkt = av_packet_alloc();
    oms_in = av_frame_alloc();
    oms_out = av_frame_alloc();
    oms_swr = swr_alloc();
    oms_stream_index = -1;
    oms_inited = (oms_pkt && oms_in && oms_out && oms_swr);
}

/* Q2PRO-X 1.6 Final HF1 round 5 - qualification fixture (G2).  With
 * `+set snd_qualification 1 +set snd_hf1_online_file <path>` on the command
 * line, a track the online player starts is read from that local file instead
 * of the network, and then goes through exactly the same decode, resample,
 * position and music-bus code as a downloaded track.  Without both switches the
 * fixture does not exist; nothing after start-up can set them. */
static cvar_t *oms_fixture_file;

const char *OnlineMusic_FixtureFile(void)
{
    if (!S_QualificationFixtures())
        return NULL;
    if (!oms_fixture_file)
        oms_fixture_file = Cvar_GetCommandLineOnly("snd_hf1_online_file", "", CVAR_SESSION_ONLY);
    return oms_fixture_file->string[0] ? oms_fixture_file->string : NULL;
}

static bool oms_fixture_load(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return false;
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    bool ok = len > 0 && len < (1L << 28);
    if (ok && (size_t)len > oms_cap) {
        unsigned char *nb = av_realloc(oms_buf, (size_t)len);
        ok = nb != NULL;
        if (ok) {
            oms_buf = nb;
            oms_cap = (size_t)len;
        }
    }
    ok = ok && fread(oms_buf, 1, (size_t)len, f) == (size_t)len;
    fclose(f);
    atomic_store(&oms_fetch_size, ok ? (size_t)len : 0);
    atomic_store(&oms_fetch_ok, ok);
    atomic_store(&oms_fetch_done, true);
    return ok;
}

bool OnlineMusic_StreamStart(const char *stream_url)
{
    const char *fixture = OnlineMusic_FixtureFile();
    if (fixture) {
        oms_lazy_init();
        if (!oms_inited)
            return false;
        OnlineMusic_StreamStop();
        OGG_Stop();
        Q_strlcpy(oms_url, fixture, sizeof(oms_url));
        atomic_store(&oms_cancel, false);
        oms_paused = false;
        if (!oms_fixture_load(fixture)) {
            Com_WPrintf("[online_music] fixture file unreadable: %s\n", fixture);
            atomic_store(&oms_state, OMS_ERROR);
            return false;
        }
        OGG_StartupIntroPreemptPending();
        Com_Printf("[online_music] HF1 fixture: playing the local file %s\n", fixture);
        atomic_store(&oms_state, OMS_LOADING);
        return true;
    }
    if (!stream_url || !*stream_url || !OnlineMusic_HostIsPromodj(stream_url)) {
        if (OM_CONSOLE)
            Com_Printf("[online_music] start rejected (url/host): %s\n", stream_url ? stream_url : "(null)");
        return false;
    }
    oms_lazy_init();
    if (!oms_inited) {
        if (OM_CONSOLE)
            Com_Printf("[online_music] start failed: libav alloc\n");
        return false;
    }

    OnlineMusic_StreamStop();
    OGG_Stop();
    /* HF1 round 5: a track started now replaces an Intro that is still waiting
     * for the 32-bit helper, exactly as OGG_Stop() replaces a playing one -
     * otherwise the Intro would start over this track a moment later. */
    OGG_StartupIntroPreemptPending();

    Q_strlcpy(oms_url, stream_url, sizeof(oms_url));
    atomic_store(&oms_cancel, false);
    atomic_store(&oms_fetch_done, false);
    atomic_store(&oms_fetch_ok, false);
    atomic_store(&oms_fetch_size, 0);
    oms_paused = false;

    if (pthread_create(&oms_worker, NULL, oms_worker_func, NULL)) {
        if (OM_CONSOLE)
            Com_Printf("[online_music] start failed: pthread_create\n");
        atomic_store(&oms_state, OMS_ERROR);
        return false;
    }
    oms_worker_running = true;
    atomic_store(&oms_state, OMS_LOADING);
    if (OM_DBG(OM_DBG_LIFECYCLE))
        Com_Printf("[online_music] downloading %s\n", stream_url);
    return true;
}

void OnlineMusic_StreamStop(void)
{
    oms_join_worker();
    if (oms_decode_open)
        oms_decode_close();
    if (s_api)
        HA_MusicDrop(HA_BUS_ONLINE);
    oms_paused = false;
    atomic_store(&oms_state, OMS_STOPPED);
}

void OnlineMusic_StreamPause(bool paused)
{
    if (atomic_load(&oms_state) == OMS_STOPPED)
        return;
    oms_paused = paused;
    atomic_store(&oms_state, paused ? OMS_PAUSED : OMS_PLAYING);
    if (paused && s_api)
        HA_MusicDrop(HA_BUS_ONLINE);
}

int OnlineMusic_StreamState(void)
{
    return atomic_load(&oms_state);
}

int OnlineMusic_StreamPositionMs(void)
{
    return oms_pos_ms;
}

unsigned OnlineMusic_StreamRefusedBatches(void)
{
    return oms_refused;
}

int OnlineMusic_StreamDurationMs(void)
{
    return oms_dur_ms;
}

void OnlineMusic_StreamSeekMs(int ms)
{
    if (!oms_decode_open || ms < 0)
        return;
    int64_t ts = (int64_t)ms * (AV_TIME_BASE / 1000);
    if (av_seek_frame(oms_fmt, -1, ts, AVSEEK_FLAG_BACKWARD) < 0)
        return;
    avcodec_flush_buffers(oms_dec);
    if (oms_swr)
        swr_close(oms_swr);
    oms_swr_draining = false;
    oms_waiting_for_output = false;
    oms_pos_ms = ms;
    if (s_api)
        HA_MusicDrop(HA_BUS_ONLINE);
}

void OnlineMusic_StreamTogglePause(void)
{
    int st = atomic_load(&oms_state);
    if (st == OMS_PLAYING)
        OnlineMusic_StreamPause(true);
    else if (st == OMS_PAUSED)
        OnlineMusic_StreamPause(false);
}

void OnlineMusic_StreamPump(void)
{
    int st = atomic_load(&oms_state);
    if (st == OMS_STOPPED || st == OMS_ERROR || st == OMS_ENDED)
        return;

    if (st == OMS_LOADING) {
        if (!atomic_load(&oms_fetch_done))
            return;
        oms_join_worker();
        if (!atomic_load(&oms_fetch_ok) || !oms_decode_open_complete()) {
            atomic_store(&oms_state, OMS_ERROR);
            if (OM_DBG(OM_DBG_LIFECYCLE))
                Com_Printf("[online_music] load/decode failed\n");
            return;
        }
        atomic_store(&oms_state, OMS_PLAYING);
        st = OMS_PLAYING;
    }

    if (st != OMS_PLAYING || oms_paused || !oms_decode_open)
        return;

    oms_pump_result_t pr = oms_waiting_for_output ? OMS_PUMP_ENDED : oms_pump_once();
    if (pr == OMS_PUMP_ENDED && HA_MusicHave(HA_BUS_ONLINE) > 0) {
        oms_waiting_for_output = true;
        return;
    }
    if (pr != OMS_PUMP_OK) {
        oms_decode_close();
        if (pr == OMS_PUMP_ERROR && s_api)
            HA_MusicDrop(HA_BUS_ONLINE);
        atomic_store(&oms_state, pr == OMS_PUMP_ERROR ? OMS_ERROR : OMS_ENDED);
        if (OM_DBG(OM_DBG_LIFECYCLE))
            Com_Printf("[online_music] track %s\n", pr == OMS_PUMP_ERROR ? "error" : "ended");
    }
}

void OnlineMusic_StreamShutdown(void)
{
    OnlineMusic_StreamStop();
    if (oms_inited) {
        av_packet_free(&oms_pkt);
        av_frame_free(&oms_in);
        av_frame_free(&oms_out);
        swr_free(&oms_swr);
        oms_inited = false;
    }
    if (oms_buf) {
        av_free(oms_buf);
        oms_buf = NULL;
        oms_cap = 0;
    }
}

#else

const char *OnlineMusic_FixtureFile(void) { return NULL; }

bool OnlineMusic_StreamStart(const char *stream_url)
{
    (void)stream_url;
    if (OM_CONSOLE)
        Com_Printf("online music playback needs FFmpeg (not compiled in)\n");
    return false;
}
void OnlineMusic_StreamStop(void) {}
void OnlineMusic_StreamPause(bool paused) { (void)paused; }
void OnlineMusic_StreamTogglePause(void) {}
int  OnlineMusic_StreamState(void) { return 0; }
int  OnlineMusic_StreamPositionMs(void) { return 0; }
unsigned OnlineMusic_StreamRefusedBatches(void) { return 0; }
int  OnlineMusic_StreamDurationMs(void) { return 0; }
void OnlineMusic_StreamSeekMs(int ms) { (void)ms; }
void OnlineMusic_StreamPump(void) {}
void OnlineMusic_StreamShutdown(void) {}

#endif
