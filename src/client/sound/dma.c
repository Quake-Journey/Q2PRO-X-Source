/*
Copyright (C) 1997-2001 Id Software, Inc.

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
// snd_dma.c -- main control for any streaming sound output device

#include "sound.h"
#include <stdatomic.h>
#include "resample.h"
#include "common/intreadwrite.h"

#define PAINTBUFFER_SIZE    2048

typedef struct {
    float   left;
    float   right;
} samplepair_t;

dma_t       dma;

cvar_t      *s_khz;

static cvar_t       *s_testsound;
static cvar_t       *s_swapstereo;
static cvar_t       *s_mixahead;
static cvar_t       *s_resampler;
static src_mode_t    s_src_mode;

static float    snd_vol;

static int          s_rawend;
/* Q2PRO-X: live gain over the whole queued stream, driven by the map-load
 * fade.  Applied where the ring is mixed out, so it reaches audio that was
 * already handed over - which is the only way a fade can work. */
static _Atomic float s_raw_gain = 1.0f;
static samplepair_t s_rawsamples[MAX_RAW_SAMPLES];

/*
===============================================================================

SOUND LOADING

===============================================================================
*/

static sfxcache_t *DMA_UploadSfx(sfx_t *sfx)
{
    float stepscale = (float)s_info.rate / dma.speed;

    int outcount = s_info.samples / stepscale;
    if (!outcount) {
        Com_SetLastError("Resampled to zero length");
        sfx->error = Q_ERR_INVALID_FORMAT;
        return NULL;
    }

    // Determine cache format: promote to float32 if requested.
    int cache_width = s_info.width;
    bool promote_float = (S_GetSampleFormat() == SFMT_FLOAT32 && cache_width <= 2);
    if (promote_float)
        cache_width = 4;

    int size = outcount * cache_width * s_info.channels;
    sfxcache_t *sc = sfx->cache = S_Malloc(sizeof(*sc) + size - 1);

    sc->length = outcount;
    sc->loopstart = s_info.loopstart == -1 ? -1 : s_info.loopstart / stepscale;
    sc->width = cache_width;
    sc->channels = s_info.channels;
    sc->size = size;

    Q_assert(stepscale == 1 || s_info.samples <= MAX_SFX_SAMPLES);

    if (promote_float) {
        // Resample at original width into temp buffer, then promote to float32.
        int tmp_size = outcount * s_info.width * s_info.channels;
        void *tmp = S_Malloc(tmp_size);
        SRC_Resample(s_info.data, s_info.samples, s_info.rate,
                     tmp, outcount, dma.speed,
                     s_info.width, s_info.channels, s_src_mode);
        // Convert to float32 in cache.
        int total = outcount * s_info.channels;
        float *dst = (float *)sc->data;
        if (s_info.width == 2) {
            const int16_t *src = (const int16_t *)tmp;
            for (int i = 0; i < total; i++)
                dst[i] = src[i] / 32768.0f;
        } else {
            const uint8_t *src = (const uint8_t *)tmp;
            for (int i = 0; i < total; i++)
                dst[i] = (src[i] - 128) / 128.0f;
        }
        Z_Free(tmp);
    } else {
        SRC_Resample(s_info.data, s_info.samples, s_info.rate,
                     sc->data, outcount, dma.speed,
                     s_info.width, s_info.channels, s_src_mode);
    }

    return sc;
}

static void DMA_PageInSfx(sfx_t *sfx)
{
    sfxcache_t *sc = sfx->cache;
    if (sc)
        Com_PageInMemory(sc->data, sc->size);
}

/*
===============================================================================

RAW SAMPLES

===============================================================================
*/

// Read one raw sample as float for the raw-samples path.
static inline float raw_read(const void *data, int index, int width)
{
    switch (width) {
    case 1: return (float)((const uint8_t *)data)[index] - 128.0f;
    case 2: return (float)((const int16_t *)data)[index];
    case 4: return ((const float *)data)[index] * 32768.0f;
    default: return 0.0f;
    }
}

// Clamped read: frame index clamped to [0, frame_count-1], then channel offset applied.
static inline float raw_read_frame(const void *data, int frame, int frame_count, int ch, int channels, int width)
{
    return raw_read(data, Q_clip(frame, 0, frame_count - 1) * channels + ch, width);
}

static bool DMA_RawSamples(int samples, int rate, int width, int channels, const void *data, float volume)
{
    double stepscale = (double)rate / dma.speed;
    int outcount = (int)(samples / stepscale);
    float vol = snd_vol * volume;

    if (s_rawend < s_paintedtime)
        s_rawend = s_paintedtime;

    if (width == 1)
        vol *= 256.0f;

    for (int i = 0; i < outcount; i++) {
        double src_pos = i * stepscale;
        int idx = (int)src_pos;
        float frac = (float)(src_pos - idx);
        int j = (s_rawend + i) & (MAX_RAW_SAMPLES - 1);
        float left, right;

        if (s_src_mode == SRC_CUBIC) {
            float s0 = raw_read_frame(data, idx - 1, samples, 0, channels, width);
            float s1 = raw_read_frame(data, idx,     samples, 0, channels, width);
            float s2 = raw_read_frame(data, idx + 1, samples, 0, channels, width);
            float s3 = raw_read_frame(data, idx + 2, samples, 0, channels, width);
            left = cubic_interp(s0, s1, s2, s3, frac) * vol;
            if (channels == 2) {
                s0 = raw_read_frame(data, idx - 1, samples, 1, channels, width);
                s1 = raw_read_frame(data, idx,     samples, 1, channels, width);
                s2 = raw_read_frame(data, idx + 1, samples, 1, channels, width);
                s3 = raw_read_frame(data, idx + 2, samples, 1, channels, width);
                right = cubic_interp(s0, s1, s2, s3, frac) * vol;
            } else {
                right = left;
            }
        } else if (s_src_mode == SRC_LINEAR) {
            float s0 = raw_read_frame(data, idx,     samples, 0, channels, width);
            float s1 = raw_read_frame(data, idx + 1, samples, 0, channels, width);
            left = (s0 + (s1 - s0) * frac) * vol;
            if (channels == 2) {
                s0 = raw_read_frame(data, idx,     samples, 1, channels, width);
                s1 = raw_read_frame(data, idx + 1, samples, 1, channels, width);
                right = (s0 + (s1 - s0) * frac) * vol;
            } else {
                right = left;
            }
        } else {
            // SRC_LEGACY — nearest
            left = raw_read(data, idx * channels, width) * vol;
            right = (channels == 2)
                ? raw_read(data, idx * channels + 1, width) * vol
                : left;
        }

        s_rawsamples[j].left  = left;
        s_rawsamples[j].right = right;
    }

    s_rawend += outcount;
    return true;
}

static int DMA_HaveRawSamples(void)
{
    return Q_clip(s_rawend - s_paintedtime, 0, MAX_RAW_SAMPLES);
}

static int DMA_NeedRawSamples(void)
{
    return MAX_RAW_SAMPLES - DMA_HaveRawSamples();
}

/* The ring is filled with the music volume already applied, so this is the
 * fade and nothing else - multiplying the ramp in twice was making the
 * software mixer fade roughly as the square of the intended curve. */
static void DMA_SetStreamGain(float gain)
{
    atomic_store(&s_raw_gain, gain);
}

static void DMA_DropRawSamples(void)
{
    memset(s_rawsamples, 0, sizeof(s_rawsamples));
    s_rawend = s_paintedtime;
}

/*
===============================================================================

PAINTBUFFER TRANSFER

===============================================================================
*/

static void TransferStereo16(const samplepair_t *samp, int endtime)
{
    int ltime = s_paintedtime;
    int size = dma.samples >> 1;

    while (ltime < endtime) {
        // handle recirculating buffer issues
        int lpos = ltime & (size - 1);
        int count = min(size - lpos, endtime - ltime);

        // write a linear blast of samples
        int16_t *out = (int16_t *)dma.buffer + (lpos << 1);
        for (int i = 0; i < count; i++, samp++, out += 2) {
            out[0] = Q_clip_int16(samp->left);
            out[1] = Q_clip_int16(samp->right);
        }

        ltime += count;
    }
}

static void TransferStereo(const samplepair_t *samp, int endtime)
{
    const float *p = (const float *)samp;
    int count = (endtime - s_paintedtime) * dma.channels;
    int out_mask = dma.samples - 1;
    int out_idx = s_paintedtime * dma.channels & out_mask;
    int step = 3 - dma.channels;
    int val;

    if (dma.samplebits == 16) {
        int16_t *out = (int16_t *)dma.buffer;
        while (count--) {
            val = *p;
            p += step;
            out[out_idx] = Q_clip_int16(val);
            out_idx = (out_idx + 1) & out_mask;
        }
    } else if (dma.samplebits == 8) {
        uint8_t *out = (uint8_t *)dma.buffer;
        while (count--) {
            val = *p;
            p += step;
            out[out_idx] = (Q_clip_int16(val) >> 8) + 128;
            out_idx = (out_idx + 1) & out_mask;
        }
    }
}

static void TransferPaintBuffer(samplepair_t *samp, int endtime)
{
    int i;

    if (s_testsound->integer) {
        // write a fixed sine wave
        for (i = 0; i < endtime - s_paintedtime; i++) {
            samp[i].left = samp[i].right = sinf((s_paintedtime + i) * 0.1f) * 20000;
        }
    }

    if (s_swapstereo->integer) {
        for (i = 0; i < endtime - s_paintedtime; i++) {
            SWAP(float, samp[i].left, samp[i].right);
        }
    }

    if (dma.samplebits == 32 && dma.channels == 2) {
        // float32 output (SDL float path)
        int ltime = s_paintedtime;
        int size = dma.samples >> 1;
        const samplepair_t *s = samp;
        while (ltime < endtime) {
            int lpos = ltime & (size - 1);
            int count = min(size - lpos, endtime - ltime);
            float *out = (float *)dma.buffer + (lpos << 1);
            for (int i = 0; i < count; i++, s++, out += 2) {
                out[0] = s->left / 32768.0f;
                out[1] = s->right / 32768.0f;
            }
            ltime += count;
        }
    } else if (dma.samplebits == 16 && dma.channels == 2) {
        // optimized case
        TransferStereo16(samp, endtime);
    } else {
        // general case
        TransferStereo(samp, endtime);
    }
}

/*
===============================================================================

UNDERWATER FILTER

===============================================================================
*/

typedef struct {
    float z1, z2;
} hist_t;

static hist_t hist[2];
static float a1, a2, b0, b1, b2;

// Implementation of "high shelf" biquad filter from OpenAL Soft.
static void s_underwater_gain_hf_changed(cvar_t *self)
{
    float gain = Cvar_ClampValue(self, 0.001f, 1);
    float f0norm = 5000.0f / dma.speed;
    float w0 = M_PIf * 2.0f * f0norm;
    float sin_w0 = sinf(w0);
    float cos_w0 = cosf(w0);
    float alpha = sin_w0 / 2.0f * M_SQRT2f;
    float sqrtgain_alpha_2 = 2.0f * sqrtf(gain) * alpha;
    float a0;

    b0 = gain * ((gain+1.0f) + (gain-1.0f) * cos_w0 + sqrtgain_alpha_2);
    b1 = gain * ((gain-1.0f) + (gain+1.0f) * cos_w0) * -2.0f;
    b2 = gain * ((gain+1.0f) + (gain-1.0f) * cos_w0 - sqrtgain_alpha_2);

    a0 =  (gain+1.0f) - (gain-1.0f) * cos_w0 + sqrtgain_alpha_2;
    a1 = ((gain-1.0f) - (gain+1.0f) * cos_w0) * 2.0f;
    a2 =  (gain+1.0f) - (gain-1.0f) * cos_w0 - sqrtgain_alpha_2;

    a1 /= a0, a2 /= a0, b0 /= a0, b1 /= a0, b2 /= a0;
}

static void filter_ch(hist_t *hist, float *samp, int count)
{
    float z1 = hist->z1;
    float z2 = hist->z2;

    for (int i = 0; i < count; i++, samp += 2) {
        float input = *samp;
        float output = input * b0 + z1;
        z1 = input * b1 - output * a1 + z2;
        z2 = input * b2 - output * a2;
        *samp = output;
    }

    hist->z1 = z1;
    hist->z2 = z2;
}

static void underwater_filter(samplepair_t *samp, int count)
{
    filter_ch(&hist[0], &samp->left, count);
    filter_ch(&hist[1], &samp->right, count);
}

/*
===============================================================================

CHANNEL MIXING

===============================================================================
*/

typedef void (*paintfunc_t)(const channel_t *, const sfxcache_t *, int, samplepair_t *);

#define PAINTFUNC(name) \
    static void name(const channel_t *ch, const sfxcache_t *sc, int count, samplepair_t *samp)

PAINTFUNC(PaintMono8)
{
    float leftvol = ch->leftvol * snd_vol * 256;
    float rightvol = ch->rightvol * snd_vol * 256;
    const uint8_t *sfx = sc->data + ch->pos;

    for (int i = 0; i < count; i++, samp++, sfx++) {
        samp->left += (*sfx - 128) * leftvol;
        samp->right += (*sfx - 128) * rightvol;
    }
}

PAINTFUNC(PaintStereoDmix8)
{
    float leftvol = ch->leftvol * snd_vol * (256 * M_SQRT1_2f);
    float rightvol = ch->rightvol * snd_vol * (256 * M_SQRT1_2f);
    const uint8_t *sfx = sc->data + ch->pos * 2;

    for (int i = 0; i < count; i++, samp++, sfx += 2) {
        int sum = (sfx[0] - 128) + (sfx[1] - 128);
        samp->left += sum * leftvol;
        samp->right += sum * rightvol;
    }
}

PAINTFUNC(PaintStereoFull8)
{
    float vol = ch->leftvol * snd_vol * 256;
    const uint8_t *sfx = sc->data + ch->pos * 2;

    for (int i = 0; i < count; i++, samp++, sfx += 2) {
        samp->left += (sfx[0] - 128) * vol;
        samp->right += (sfx[1] - 128) * vol;
    }
}

PAINTFUNC(PaintMono16)
{
    float leftvol = ch->leftvol * snd_vol;
    float rightvol = ch->rightvol * snd_vol;
    const int16_t *sfx = (const int16_t *)sc->data + ch->pos;

    for (int i = 0; i < count; i++, samp++, sfx++) {
        samp->left += *sfx * leftvol;
        samp->right += *sfx * rightvol;
    }
}

PAINTFUNC(PaintStereoDmix16)
{
    float leftvol = ch->leftvol * snd_vol * M_SQRT1_2f;
    float rightvol = ch->rightvol * snd_vol * M_SQRT1_2f;
    const int16_t *sfx = (const int16_t *)sc->data + ch->pos * 2;

    for (int i = 0; i < count; i++, samp++, sfx += 2) {
        int sum = sfx[0] + sfx[1];
        samp->left += sum * leftvol;
        samp->right += sum * rightvol;
    }
}

PAINTFUNC(PaintStereoFull16)
{
    float vol = ch->leftvol * snd_vol;
    const int16_t *sfx = (const int16_t *)sc->data + ch->pos * 2;

    for (int i = 0; i < count; i++, samp++, sfx += 2) {
        samp->left += sfx[0] * vol;
        samp->right += sfx[1] * vol;
    }
}

PAINTFUNC(PaintMono32f)
{
    float leftvol = ch->leftvol * snd_vol * 32768.0f;
    float rightvol = ch->rightvol * snd_vol * 32768.0f;
    const float *sfx = (const float *)sc->data + ch->pos;

    for (int i = 0; i < count; i++, samp++, sfx++) {
        samp->left += *sfx * leftvol;
        samp->right += *sfx * rightvol;
    }
}

PAINTFUNC(PaintStereoDmix32f)
{
    float leftvol = ch->leftvol * snd_vol * (32768.0f * M_SQRT1_2f);
    float rightvol = ch->rightvol * snd_vol * (32768.0f * M_SQRT1_2f);
    const float *sfx = (const float *)sc->data + ch->pos * 2;

    for (int i = 0; i < count; i++, samp++, sfx += 2) {
        float sum = sfx[0] + sfx[1];
        samp->left += sum * leftvol;
        samp->right += sum * rightvol;
    }
}

PAINTFUNC(PaintStereoFull32f)
{
    float vol = ch->leftvol * snd_vol * 32768.0f;
    const float *sfx = (const float *)sc->data + ch->pos * 2;

    for (int i = 0; i < count; i++, samp++, sfx += 2) {
        samp->left += sfx[0] * vol;
        samp->right += sfx[1] * vol;
    }
}

static const paintfunc_t paintfuncs[] = {
    PaintMono8,             // width=1, mono
    PaintStereoDmix8,       // width=1, stereo dmix
    PaintStereoFull8,       // width=1, stereo full
    PaintMono16,            // width=2, mono
    PaintStereoDmix16,      // width=2, stereo dmix
    PaintStereoFull16,      // width=2, stereo full
    NULL, NULL, NULL,       // width=3 (unused, 24-bit converted before cache)
    PaintMono32f,           // width=4, mono
    PaintStereoDmix32f,     // width=4, stereo dmix
    PaintStereoFull32f,     // width=4, stereo full
};

static void PaintChannels(int endtime)
{
    samplepair_t paintbuffer[PAINTBUFFER_SIZE];
    channel_t *ch;
    int i;
    bool underwater = S_IsUnderWater();

    while (s_paintedtime < endtime) {
        // if paintbuffer is smaller than DMA buffer
        int end = min(endtime, s_paintedtime + PAINTBUFFER_SIZE);

        // start any playsounds
        while (1) {
            playsound_t *ps = PS_FIRST(&s_pendingplays);
            if (PS_TERM(ps, &s_pendingplays))
                break;    // no more pending sounds
            if (ps->begin > s_paintedtime) {
                end = min(end, ps->begin);  // stop here
                break;
            }
            S_IssuePlaysound(ps);
        }

        // clear the paint buffer
        memset(paintbuffer, 0, (end - s_paintedtime) * sizeof(paintbuffer[0]));

        // paint in the channels.
        for (i = 0, ch = s_channels; i < s_numchannels; i++, ch++) {
            int ltime = s_paintedtime;

            while (ltime < end) {
                if (!ch->sfx || (!ch->leftvol && !ch->rightvol))
                    break;

                sfxcache_t *sc = S_LoadSound(ch->sfx);
                if (!sc)
                    break;

                // max painting is to the end of the buffer
                int count = min(end, ch->end) - ltime;

                if (count > 0) {
                    int func = (sc->width - 1) * 3 + (sc->channels - 1) * (S_IsFullVolume(ch) + 1);
                    Q_assert(func < q_countof(paintfuncs));
                    paintfuncs[func](ch, sc, count, &paintbuffer[ltime - s_paintedtime]);
                    ch->pos += count;
                    ltime += count;
                }

                // if at end of loop, restart
                if (ltime >= ch->end) {
                    if (ch->autosound || ch->ambient_layer == MENU_WEATHER_LAYER) {
                        // autolooping sounds always go back to start
                        ch->pos = 0;
                        ch->end = ltime + sc->length;
                    } else if (sc->loopstart >= 0) {
                        ch->pos = sc->loopstart;
                        ch->end = ltime + sc->length - ch->pos;
                    } else {
                        // channel just stopped
                        ch->sfx = NULL;
                    }
                }
            }
        }

        if (underwater)
            underwater_filter(paintbuffer, end - s_paintedtime);

        // add from the streaming sound source
        /* One read for the whole block: the map-load fade worker writes
         * this from another thread, and a block should be mixed at one
         * gain rather than at whatever it happened to be per sample. */
        float raw_gain = atomic_load(&s_raw_gain);
        int count = min(end, s_rawend) - s_paintedtime;

        for (i = 0; i < count; i++) {
            int s = (s_paintedtime + i) & (MAX_RAW_SAMPLES - 1);
            paintbuffer[i].left  += s_rawsamples[s].left  * raw_gain;
            paintbuffer[i].right += s_rawsamples[s].right * raw_gain;
        }

        // transfer out according to DMA format
        TransferPaintBuffer(paintbuffer, end);
        s_paintedtime = end;
    }
}

static void s_volume_changed(cvar_t *self)
{
    /* Q2PRO-X: runtime gain + demo-playback multiplier.  `s_volume`
     * is always the master; cl_demoplayer_volume only scales it while
     * a demo is playing, without rewriting the cvar. */
    float base = Cvar_ClampValue(self, 0, 1);
    if (s_volume_override >= 0.0f)
        base *= Q_clipf(s_volume_override, 0.0f, 1.0f);
    snd_vol = base * s_runtime_gain;
}

/*
===============================================================================

INIT / SHUTDOWN

===============================================================================
*/

#ifdef _WIN32
extern const snddma_driver_t    snddma_dsound;
extern const snddma_driver_t    snddma_wave;
#endif

#if USE_SDL
extern const snddma_driver_t    snddma_sdl;
#endif

static const snddma_driver_t *const s_drivers[] = {
#ifdef _WIN32
    &snddma_dsound,
    &snddma_wave,
#endif
#if USE_SDL
    &snddma_sdl,
#endif
    NULL
};

static const snddma_driver_t    *snddma;

static void DMA_SoundInfo(void)
{
    Com_Printf("%5d channels\n", dma.channels);
    Com_Printf("%5d samples\n", dma.samples);
    Com_Printf("%5d samplepos\n", dma.samplepos);
    Com_Printf("%5d samplebits\n", dma.samplebits);
    Com_Printf("%5d submission_chunk\n", dma.submission_chunk);
    Com_Printf("%5d speed (Hz)\n", dma.speed);
    Com_Printf("  requested rate: %d kHz\n", s_khz ? s_khz->integer : 0);
    Com_Printf("  actual rate: %d Hz\n", dma.speed);
    const char *fmt = s_sampleformat ? s_sampleformat->string : "auto";
    Com_Printf("  requested format: %s\n", fmt);
    Com_Printf("  actual output: %s\n", dma.samplebits == 32 ? "float32" : "s16");
    Com_Printf("  DMA resampler: %s\n", s_resampler ? s_resampler->string : "legacy");
    Com_Printf("%p dma buffer\n", dma.buffer);
}

static bool DMA_Init(void)
{
    sndinitstat_t ret = SIS_FAILURE;
    int i;

    s_khz = Cvar_Get("s_khz", "44", CVAR_ARCHIVE | CVAR_SOUND | CVAR_Q2PROXCFG_GLOBAL);
    s_mixahead = Cvar_Get("s_mixahead", "0.1", CVAR_ARCHIVE);
    s_testsound = Cvar_Get("s_testsound", "0", 0);
    s_swapstereo = Cvar_Get("s_swapstereo", "0", 0);
    s_resampler = Cvar_Get("s_resampler", "legacy", CVAR_ARCHIVE | CVAR_SOUND | CVAR_Q2PROXCFG_GLOBAL);
    bool src_valid;
    s_src_mode = SRC_ParseMode(s_resampler->string, &src_valid);
    if (!src_valid)
        Com_WPrintf("s_resampler: '%s' not recognized, using legacy.\n", s_resampler->string);
    cvar_t *s_driver = Cvar_Get("s_driver", "", CVAR_SOUND);

    for (i = 0; s_drivers[i]; i++) {
        if (!strcmp(s_drivers[i]->name, s_driver->string)) {
            snddma = s_drivers[i];
            ret = snddma->init();
            break;
        }
    }

    if (ret != SIS_SUCCESS) {
        int tried = i;
        for (i = 0; s_drivers[i]; i++) {
            if (i == tried)
                continue;
            snddma = s_drivers[i];
            if ((ret = snddma->init()) == SIS_SUCCESS)
                break;
        }
        Cvar_Reset(s_driver);
    }

    if (ret != SIS_SUCCESS)
        return false;

    s_underwater_gain_hf->changed = s_underwater_gain_hf_changed;
    s_underwater_gain_hf_changed(s_underwater_gain_hf);

    s_volume->changed = s_volume_changed;
    s_volume_changed(s_volume);

    /* Q2PRO-X 2026-05-22 — cap channel count by `s_maxchannels`
     * cvar (default 64; raise via menu / console up to MAX_CHANNELS).
     * DMA backend is a pure CPU mixer — no driver-side limit, so the
     * effective count matches the requested cvar exactly.  Remember
     * the requested count for `soundinfo` diagnostic. */
    int dma_req = s_maxchannels ? s_maxchannels->integer : MAX_CHANNELS;
    if (dma_req < 1) dma_req = 1;
    if (dma_req > MAX_CHANNELS) dma_req = MAX_CHANNELS;
    s_numchannels = dma_req;
    s_maxchannels_requested_last = dma_req;
    s_supports_float = true;

    Com_Printf("sound sampling rate: %i\n", dma.speed);
    Com_Printf("DMA channels: %d (requested %d, hard cap %d)\n",
               s_numchannels, dma_req, MAX_CHANNELS);

    return true;
}

static void DMA_Shutdown(void)
{
    snddma->shutdown();
    snddma = NULL;
    s_numchannels = 0;

    s_underwater_gain_hf->changed = NULL;
    s_volume->changed = NULL;
}

static void DMA_Activate(void)
{
    if (snddma->activate) {
        S_StopAllSounds();
        snddma->activate(s_active);
    }
}

/*
===============================================================================

FRAME UPDATES

===============================================================================
*/

static int DMA_DriftBeginofs(float timeofs)
{
    static int  s_beginofs;
    int         start;

    // drift s_beginofs
    start = cl.servertime * 0.001f * dma.speed + s_beginofs;
    if (start < s_paintedtime) {
        start = s_paintedtime;
        s_beginofs = start - (cl.servertime * 0.001f * dma.speed);
    } else if (start > s_paintedtime + 0.3f * dma.speed) {
        start = s_paintedtime + 0.1f * dma.speed;
        s_beginofs = start - (cl.servertime * 0.001f * dma.speed);
    } else {
        s_beginofs -= 10;
    }

    return timeofs ? start + timeofs * dma.speed : s_paintedtime;
}

static void DMA_ClearBuffer(void)
{
    snddma->begin_painting();
    if (dma.buffer)
        memset(dma.buffer, dma.samplebits == 8 ? 0x80 : 0, dma.samples * dma.samplebits / 8);
    snddma->submit();
}

/*
=================
DMA_Spatialize
=================
*/
static void DMA_Spatialize(channel_t *ch)
{
    vec3_t      origin;

    // anything coming from the view entity will always be full volume
    if (S_IsFullVolume(ch)) {
        ch->leftvol = ch->master_vol;
        ch->rightvol = ch->master_vol;
        return;
    }

    if (ch->fixed_origin) {
        VectorCopy(ch->origin, origin);
    } else {
        CL_GetEntitySoundOrigin(ch->entnum, origin);
    }

    S_SpatializeOrigin(origin, ch->master_vol, ch->dist_mult, &ch->leftvol, &ch->rightvol, dma.channels - 1);
}

#define GET_STEREO(ent) (S_GetEntityLoopStereoPan(ent) && dma.channels - 1)

/*
==================
AddLoopSounds

Entities with a ->sound field will generated looped sounds
that are automatically started, stopped, and merged together
as the entities are sent to the client
==================
*/
static void AddLoopSounds(void)
{
    int         i, j;
    int         sounds[MAX_EDICTS];
    float       left, right, left_total, right_total, vol, att;
    channel_t   *ch;
    sfx_t       *sfx;
    sfxcache_t  *sc;
    int         num;
    centity_state_t *ent;
    vec3_t      origin;

    if (!S_BuildSoundList(sounds))
        return;

    for (i = 0; i < cl.frame.numEntities; i++) {
        if (!sounds[i])
            continue;

        sfx = S_SfxForHandle(cl.sound_precache[sounds[i]]);
        if (!sfx)
            continue;       // bad sound effect
        sc = sfx->cache;
        if (!sc)
            continue;

        num = (cl.frame.firstEntity + i) & PARSE_ENTITIES_MASK;
        ent = &cl.entityStates[num];

        weapon_sound_group_t lwsg = S_ClassifyWeaponSound(sfx->name);
        if (lwsg == WSG_NONE) lwsg = WSG_AMBIENT;
        float wgain = S_GetWeaponGain(lwsg);
        vol = S_GetEntityLoopVolume(ent) * wgain;
        att = S_GetEntityLoopDistMult(ent);

        // find the total contribution of all sounds of this type
        CL_GetEntitySoundOrigin(ent->number, origin);
        S_SpatializeOrigin(origin, vol, att, &left_total,
                           &right_total, GET_STEREO(ent));
        for (j = i + 1; j < cl.frame.numEntities; j++) {
            if (sounds[j] != sounds[i])
                continue;
            sounds[j] = 0;  // don't check this again later

            num = (cl.frame.firstEntity + j) & PARSE_ENTITIES_MASK;
            ent = &cl.entityStates[num];

            CL_GetEntitySoundOrigin(ent->number, origin);
            S_SpatializeOrigin(origin,
                               S_GetEntityLoopVolume(ent) * wgain,
                               S_GetEntityLoopDistMult(ent),
                               &left, &right, GET_STEREO(ent));
            left_total += left;
            right_total += right;
        }

        if (left_total == 0 && right_total == 0)
            continue;       // not audible

        // allocate a channel
        ch = S_PickChannel(0, 0);
        if (!ch)
            return;

        ch->leftvol = min(left_total, 1.0f);
        ch->rightvol = min(right_total, 1.0f);
        ch->master_vol = vol;
        ch->dist_mult = att;    // for S_IsFullVolume()
        ch->autosound = true;   // remove next frame
        ch->sfx = sfx;
        ch->pos = s_paintedtime % sc->length;
        ch->end = s_paintedtime + sc->length - ch->pos;
    }
}

static int dma_audible_time;
static unsigned dma_audible_msec;
static int DMA_PlaybackDelay(void)
{
    int elapsed = (int)(Sys_Milliseconds() - dma_audible_msec);
    return max(0, s_rawend - dma_audible_time - Q_clip(elapsed, 0, 100) * dma.speed / 1000);
}

static int DMA_GetTime(void)
{
    static int      buffers;
    static int      oldsamplepos;
    int fullsamples = dma.samples >> (dma.channels - 1);

// it is possible to miscount buffers if it has wrapped twice between
// calls to S_Update.  Oh well.
    if (dma.samplepos < oldsamplepos) {
        buffers++;      // buffer wrapped
        if (s_paintedtime > 0x40000000) {
            // time to chop things off to avoid 32 bit limits
            buffers = 0;
            s_rawend = s_paintedtime = fullsamples;
            S_StopAllSounds();
        }
    }
    oldsamplepos = dma.samplepos;

    return buffers * fullsamples + (dma.samplepos >> (dma.channels - 1));
}

static void DMA_Update(void)
{
    int         i;
    channel_t   *ch;
    int         samples, soundtime, endtime;
    float       sec;

    // update spatialization for dynamic sounds
    for (i = 0, ch = s_channels; i < s_numchannels; i++, ch++) {
        if (!ch->sfx)
            continue;

        /* Q2PRO-X 2026-05-01 — reserved ambient channels are NOT
         * regenerated fresh each frame.  They persist across
         * frames so the mixer's pos walks forward naturally,
         * which is what makes the loop actually loop.  The old
         * code memset-ed all autosound channels here, which
         * combined with the per-frame `pos = paintedtime % len`
         * reset in the ambient pass below produced the "wind
         * only audible while paused" regression PO reported. */
        if (ch->ambient_reserved)
            continue;

        if (ch->autosound) {
            // autosounds are regenerated fresh each frame
            memset(ch, 0, sizeof(*ch));
            continue;
        }

        DMA_Spatialize(ch);     // respatialize channel
        if (!ch->leftvol && !ch->rightvol) {
            memset(ch, 0, sizeof(*ch));
            continue;
        }
    }

    // add loopsounds
    AddLoopSounds();

    // Q2PRO-X: client-driven ambient loops (AVFX environmental beds).
    // Listener-relative — equal left/right, no distance attenuation.
    //
    // Q2PRO-X 2026-05-01 — was a "rejected prototype" per ChatGPT
    // review: each frame called S_PickChannel(0, 0) like a normal
    // one-shot AND reset cha->pos to s_paintedtime % sc->length,
    // producing the "wind only audible while paused" regression
    // (fresh channel + fresh pos every frame → continuous tearing).
    //
    // Now: layer-tagged loops use S_PickAmbientChannel(layer)
    // which returns a STABLE reserved channel.  pos is set ONCE
    // when the channel is first allocated and then keeps walking
    // forward naturally; only the end-time and volume refresh
    // each frame.  Untagged legacy callers fall back to the old
    // behaviour for compatibility.
    /* Q2PRO-X 2026-05-23 — removed `if (s_num_ambient_loops > 0)`
     * wrapper here.  Same fix as al.c: it short-circuited the
     * function before the stale-cleanup pass below could run when
     * AVFX legitimately submitted zero loops.  With the wrapper
     * removed, the for-loop body iterates 0 times when 0 loops were
     * submitted and the cleanup pass at the bottom still fires
     * (gated by `s_avfx_audio_ran_this_frame`). */
    {
        for (int al_i = 0; al_i < s_num_ambient_loops; al_i++) {
            const ambient_loop_t *loop = &s_ambient_loops[al_i];
            sfx_t *sfx = loop->sfx;
            if (!sfx)
                continue;
            sfxcache_t *sc = sfx->cache;
            if (!sc)
                continue;

            int layer = loop->layer;
            float vol = loop->volume;
            weapon_sound_group_t wsg = layer == MENU_WEATHER_LAYER ? WSG_INTERFACE : S_ClassifyWeaponSound(sfx->name);
            if (wsg == WSG_NONE)
                wsg = WSG_AMBIENT;
            vol *= S_GetWeaponGain(wsg);
            if (vol <= 0.0f)
                continue;

            channel_t *cha = NULL;
            if (layer != AVFX_AMBIENT_NONE) {
                cha = S_PickAmbientChannel(layer);
                if (!cha)
                    continue;   /* not enough channels — silent OK */
            } else {
                cha = S_PickChannel(0, 0);
                if (!cha)
                    break;
            }

            bool is_continuation = (cha->sfx == sfx
                                  && cha->ambient_reserved
                                  && cha->ambient_layer == layer);

            cha->master_vol  = vol;
            cha->fixed_origin = loop->positional;
            cha->dist_mult   = loop->positional ? loop->attenuation * 0.0005f : 0.0f;
            if (loop->positional)
                VectorCopy(loop->origin, cha->origin);
            DMA_Spatialize(cha);
            /* `autosound = true` for legacy untagged loops (regen
             * each frame); reserved layers stay autosound=false so
             * the channel-update loop above doesn't memset them. */
            cha->autosound   = (layer == AVFX_AMBIENT_NONE);
            cha->sfx         = sfx;
            cha->entnum      = 0;
            cha->weapon_group = wsg;
            if (!is_continuation) {
                cha->pos     = s_paintedtime % sc->length;
            }
            cha->end         = s_paintedtime + sc->length - cha->pos;
            if (layer != AVFX_AMBIENT_NONE) {
                cha->ambient_reserved = true;
                cha->ambient_layer    = layer;
            }
        }
    }

    /* Q2PRO-X 2026-05-23 — same fix as al.c: gate stale ambient-
     * channel cleanup on `s_avfx_audio_ran_this_frame` (set by
     * CL_AVFX_UpdateAudio past its early-return guards) rather than
     * `s_num_ambient_loops > 0`.  Old gate broke when AVFX
     * legitimately submitted ZERO loops (no profile / no storm /
     * audio cvars off) — wind channel persisted forever. */
    if (s_avfx_audio_ran_this_frame) {
        for (int ch_i = 0; ch_i < s_numchannels; ch_i++) {
            channel_t *cha = &s_channels[ch_i];
            if (!cha->ambient_reserved)
                continue;
            bool seen = false;
            for (int al_i = 0; al_i < s_num_ambient_loops; al_i++) {
                if (s_ambient_loops[al_i].layer == cha->ambient_layer) {
                    seen = true;
                    break;
                }
            }
            if (!seen) {
                memset(cha, 0, sizeof(*cha));
            }
        }
    }

#if USE_DEBUG
    if (s_show->integer) {
        int total = 0;
        for (i = 0, ch = s_channels; i < s_numchannels; i++, ch++) {
            if (ch->sfx && (ch->leftvol || ch->rightvol)) {
                Com_Printf("%.3f %.3f %s\n", ch->leftvol, ch->rightvol, ch->sfx->name);
                total++;
            }
        }
        if (s_show->integer > 1 || total) {
            Com_Printf("----(%i)---- painted: %i\n", total, s_paintedtime);
        }
    }
#endif

    snddma->begin_painting();

    if (!dma.buffer)
        return;

    // update DMA time
    soundtime = DMA_GetTime();
    dma_audible_time = soundtime;
    dma_audible_msec = Sys_Milliseconds();

    // check to make sure that we haven't overshot
    if (s_paintedtime < soundtime) {
        Com_DPrintf("%s: overflow\n", __func__);
        s_paintedtime = soundtime;
    }

    // mix ahead of current position
    sec = Cvar_ClampValue(s_mixahead, 0, 1);
    if (!cls.active)
        sec = max(sec, 0.125f);
    endtime = soundtime + sec * dma.speed;

    // mix to an even submission block size
    endtime = Q_ALIGN(endtime, dma.submission_chunk);
    samples = dma.samples >> (dma.channels - 1);
    endtime = min(endtime, soundtime + samples);

    PaintChannels(endtime);

    snddma->submit();
}

static int DMA_GetSampleRate(void)
{
    return dma.speed;
}

const sndapi_t snd_dma = {
    .init = DMA_Init,
    .shutdown = DMA_Shutdown,
    .update = DMA_Update,
    .activate = DMA_Activate,
    .sound_info = DMA_SoundInfo,
    .upload_sfx = DMA_UploadSfx,
    .page_in_sfx = DMA_PageInSfx,
    .raw_samples = DMA_RawSamples,
    .need_raw_samples = DMA_NeedRawSamples,
    .have_raw_samples = DMA_HaveRawSamples,
    .raw_playback_delay = DMA_PlaybackDelay,
    .drop_raw_samples = DMA_DropRawSamples,
    .set_raw_gain = DMA_SetStreamGain,
    .get_begin_ofs = DMA_DriftBeginofs,
    .play_channel = DMA_Spatialize,
    .stop_all_sounds = DMA_ClearBuffer,
    .get_sample_rate = DMA_GetSampleRate,
};
