#include "client.h"
#include "music_visualizer.h"
#include "online_music.h"
#include "menu_colors.h"
#include "sound/sound.h"
#if USE_AVCODEC
#include <libavutil/tx.h>
#endif

/* Bounded, music-only analysis. No graphics resource or shader is created.
 * The ring covers the maximum OpenAL streaming queue and an FFT window. */
#define MV_RING (1 << 19)
#define MV_FFT 2048
#define MV_BANDS 64
#define MV_HISTORY 48
static cvar_t *mode, *opacity;
#if USE_AVCODEC
#define MV_QUADS 32768
#define MV_FLAKES 2048
#define MV_FADE_IN_MS 2000u
#define MV_FADE_OUT_MS 3200u
typedef struct { int x, y, w, h; uint32_t color; } mv_quad_t;
typedef struct { float x, y, speed, phase; uint32_t color; } mv_flake_t;
static struct {
    mv_quad_t current[MV_QUADS], ending[MV_QUADS];
    mv_flake_t flakes[MV_FLAKES];
    int count, ending_count, flake_count, width, height, ending_width, ending_height;
    int style, ending_style;
    unsigned last_draw, live_start, fall_start;
    float live_gain, fall_gain;
    bool live, falling;
} *presentation;
static struct {
    float ring[MV_RING], window[MV_FFT], input[MV_FFT];
    AVComplexFloat fft[MV_FFT / 2 + 1];
    float bands[MV_BANDS], history[MV_HISTORY][MV_BANDS], wave[256];
    AVTXContext *tx;
    av_tx_fn transform;
    int rate, history_head;
    int64_t written, analyzed;
} *mv;
#endif

bool MusicViz_Enabled(void) { return mode && mode->integer > 0; }
static void opacity_changed(cvar_t *var)
{
    /* The short-lived inverse 0..100 setting may still be in a user cfg.
     * Such values use the newly requested default, not an opaque clamp to 1. */
    if (!isfinite(var->value) || var->value > 1)
        Cvar_SetByVar(var, "0.10", FROM_CODE);
    else if (var->value < 0)
        Cvar_SetByVar(var, "0", FROM_CODE);
}
void MusicViz_Init(void)
{
    mode = Cvar_Get("cl_music_online_menu_visualization", "0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    opacity = Cvar_Get("cl_music_online_menu_transparency", "0.10", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    opacity->changed = opacity_changed;
    opacity_changed(opacity);
}
static void free_analysis(void)
{
#if USE_AVCODEC
    if (mv) { av_tx_uninit(&mv->tx); Z_Free(mv); mv = NULL; }
#endif
}
void MusicViz_Shutdown(void)
{
    free_analysis();
#if USE_AVCODEC
    Z_Free(presentation); presentation = NULL;
#endif
}
void MusicViz_Reset(void)
{
#if USE_AVCODEC
    if (!mv) return;
    mv->written = mv->analyzed = 0;
    mv->history_head = 0;
    memset(mv->bands, 0, sizeof(mv->bands));
    memset(mv->history, 0, sizeof(mv->history));
    memset(mv->wave, 0, sizeof(mv->wave));
#endif
}
void MusicViz_Submit(int count, int rate, int width, int channels, const void *pcm, float gain)
{
#if USE_AVCODEC
    if (!MusicViz_Enabled()) { free_analysis(); return; }
    if (rate <= 0 || count <= 0 || !pcm || (channels != 1 && channels != 2) || (width != 2 && width != 4)) return;
    if (!mv) {
        mv = Z_Mallocz(sizeof(*mv));
        float scale = 1;
        if (av_tx_init(&mv->tx, &mv->transform, AV_TX_FLOAT_RDFT, 0, MV_FFT, &scale, AV_TX_UNALIGNED) < 0) {
            MusicViz_Shutdown(); return;
        }
        for (int i = 0; i < MV_FFT; i++) mv->window[i] = .5f - .5f * cosf(2 * M_PI * i / (MV_FFT - 1));
    }
    if (mv->rate != rate) { MusicViz_Reset(); mv->rate = rate; }
    for (int i = 0; i < count; i++) {
        float v = 0;
        for (int c = 0; c < channels; c++) {
            int k = i * channels + c;
            v += width == 4 ? ((const float *)pcm)[k] : ((const int16_t *)pcm)[k] / 32768.f;
        }
        v *= gain / channels;
        mv->ring[mv->written++ & (MV_RING - 1)] = isfinite(v) ? Q_clipf(v, -1, 1) : 0;
    }
#endif
}

#if USE_AVCODEC
static bool analyze(void)
{
    if (!mv || !s_api || !s_active || s_volume->value <= 0 || OnlineMusic_StreamState() != 2 ||
        Q2PX_MusicButtons_MuteGain() <= 0 || OnlineMusic_EffectiveVolume() <= 0) return false;
    int delay = s_api->raw_playback_delay ? s_api->raw_playback_delay() : s_api->have_raw_samples();
    int64_t audible = mv->written - max(delay, 0);
    if (audible < MV_FFT || mv->written - audible > MV_RING - MV_FFT) return false;
    /* At most 30 FFTs/second, referenced to samples being heard, not decoded. */
    if (audible - mv->analyzed < mv->rate / 30) return true;
    mv->analyzed = audible;
    for (int i = 0; i < MV_FFT; i++) {
        float sample = mv->ring[(audible - MV_FFT + i) & (MV_RING - 1)];
        mv->input[i] = sample * mv->window[i];
        if (!(i & 7)) mv->wave[i / 8] = sample;
    }
    mv->transform(mv->tx, mv->fft, mv->input, sizeof(float));
    float high = min(18000.f, mv->rate * .48f);
    for (int b = 0; b < MV_BANDS; b++) {
        int lo = max(1, (int)(35 * powf(high / 35, (float)b / MV_BANDS) * MV_FFT / mv->rate));
        int hi = min(MV_FFT / 2, max(lo + 1, (int)(35 * powf(high / 35, (float)(b + 1) / MV_BANDS) * MV_FFT / mv->rate)));
        float power = 0;
        for (int k = lo; k < hi; k++) power = max(power, mv->fft[k].re * mv->fft[k].re + mv->fft[k].im * mv->fft[k].im);
        float db = 10 * log10f(max(power * 16 / (MV_FFT * MV_FFT), 1e-12f));
        float level = Q_clipf((db + 66) / 66, 0, 1);
        mv->bands[b] += (level - mv->bands[b]) * (level > mv->bands[b] ? .85f : .25f);
        mv->history[mv->history_head][b] = level;
    }
    mv->history_head = (mv->history_head + 1) % MV_HISTORY;
    return true;
}

static uint32_t color(int band, float energy, int alpha)
{
    float t = (float)band / MV_BANDS;
    return MakeColor(50 + 160 * t, 180 - 75 * t + 50 * energy, 240, alpha);
}
static float smooth(float t)
{
    t = Q_clipf(t, 0, 1);
    return t * t * (3 - 2 * t);
}
static uint32_t faded(uint32_t col, float gain, int style)
{
    menu_color_role_t role = style == 1 ? MENU_COLOR_MUSIC_SPECTRUM
                           : style == 2 ? MENU_COLOR_MUSIC_WAVE : MENU_COLOR_MUSIC_RADIAL;
    color_t c = {.u32 = style >= 1 && style <= 3 ? MenuColors_Get(role, col) : col};
    c.u8[3] = Q_rint(c.u8[3] * Q_clipf(opacity->value, 0, 1) * gain);
    return c.u32;
}
static void emit(int x, int y, int w, int h, uint32_t col)
{
    if (w <= 0 || h <= 0) return;
    if (presentation->count < MV_QUADS)
        presentation->current[presentation->count++] = (mv_quad_t){x,y,w,h,col};
    uint32_t visible = faded(col, presentation->live_gain, presentation->style);
    if (visible >> 24) R_DrawFill32(x, y, w, h, visible);
}
static void begin_fall(unsigned now)
{
    presentation->ending_style = presentation->style;
    presentation->ending_count = presentation->count;
    memcpy(presentation->ending, presentation->current, presentation->count * sizeof(mv_quad_t));
    presentation->ending_width = presentation->width;
    presentation->ending_height = presentation->height;
    presentation->fall_start = now;
    presentation->fall_gain = presentation->live_gain;
    presentation->falling = presentation->count && presentation->live_gain > 0;
    presentation->flake_count = 0;
    /* Equal-area samples retain the colors/positions of the actual drawing.
     * Work and storage are bounded even for full-screen spectrogram cells. */
    double total = 0;
    for (int i = 0; i < presentation->count; i++)
        total += (double)presentation->current[i].w * presentation->current[i].h;
    if (total <= 0) return;
    int q = 0; double sum = 0;
    for (int i = 0; i < MV_FLAKES; i++) {
        double target = total * (i + .5) / MV_FLAKES;
        while (q + 1 < presentation->count && sum + (double)presentation->current[q].w * presentation->current[q].h < target) {
            sum += (double)presentation->current[q].w * presentation->current[q].h; q++;
        }
        const mv_quad_t *r = &presentation->current[q];
        float u = fmodf((i + 1) * .618034f, 1), v = fmodf((i + 1) * .754878f, 1);
        presentation->flakes[i] = (mv_flake_t){
            (r->x + u * r->w) / presentation->width,
            (r->y + v * r->h) / presentation->height, .035f + .055f * u, v * 2 * M_PI, r->color};
    }
    presentation->flake_count = MV_FLAKES;
}
static void draw_fall(unsigned now, int width, int height)
{
    if (!presentation->falling) return;
    float age = (now - presentation->fall_start) * .001f;
    float dissolve = 1 - smooth(age * 1000 / MV_FADE_OUT_MS);
    if (dissolve <= 0) { presentation->falling = false; return; }
    float breakup = smooth(age / .9f);
    float gain = presentation->fall_gain * dissolve;
    float sx = (float)width / presentation->ending_width, sy = (float)height / presentation->ending_height;
    for (int i = 0; i < presentation->ending_count && breakup < 1; i++) {
        const mv_quad_t *q = &presentation->ending[i];
        uint32_t col = faded(q->color, gain * (1 - breakup), presentation->ending_style);
        if (col >> 24) R_DrawFill32(q->x * sx, q->y * sy + age * age * height * .018f,
                                  max(1, q->w * sx), max(1, q->h * sy), col);
    }
    int size = Q_clip(Q_rint(height / 260.f), 2, 6);
    for (int i = 0; i < presentation->flake_count; i++) {
        const mv_flake_t *f = &presentation->flakes[i];
        float y = f->y + f->speed * age + .055f * age * age;
        float x = f->x + (sinf(f->phase + age * 1.7f) - sinf(f->phase)) * .012f * age;
        uint32_t col = faded(f->color, gain * breakup, presentation->ending_style);
        if (x >= 0 && x < 1 && y >= 0 && y < 1 && (col >> 24))
            R_DrawFill32(x * width, y * height, size, size, col);
    }
}
static void segment(float x0, float y0, float x1, float y1, uint32_t col)
{
    /* Long rays on ultrawide screens must remain continuous, not 64 dots. */
    int steps = Q_clip((int)ceilf(max(fabsf(x1 - x0), fabsf(y1 - y0)) / 2), 1, 2048);
    for (int s = 0; s <= steps; s++) {
        float t = (float)s / steps;
        emit(x0 + (x1 - x0) * t, y0 + (y1 - y0) * t, 3, 3, col);
    }
}
#endif
void MusicViz_Draw(int width, int height)
{
#if USE_AVCODEC
    if (width < 1 || height < 1) return;
    bool playing = MusicViz_Enabled() && analyze();
    if (!playing && !presentation) return;
    if (!presentation) presentation = Z_Mallocz(sizeof(*presentation));
    unsigned now = Sys_Milliseconds();
    /* Reopening menus cannot resurrect an ending captured minutes ago. */
    if (presentation->last_draw && now - presentation->last_draw > 1000) {
        presentation->live = presentation->falling = false;
        presentation->live_gain = 0; presentation->count = 0;
    }
    presentation->last_draw = now;
    if (playing && !presentation->live) {
        presentation->live = true; presentation->live_start = now;
    } else if (!playing && presentation->live) {
        begin_fall(now); presentation->live = false;
    }
    draw_fall(now, width, height);
    if (!playing) {
        if (!presentation->falling && !MusicViz_Enabled()) MusicViz_Shutdown();
        return;
    }
    presentation->live_gain = smooth((float)(now - presentation->live_start) / MV_FADE_IN_MS);
    presentation->count = 0; presentation->width = width; presentation->height = height;
    int style = Q_clip(mode->integer, 1, 5);
    if (style == 5) style = 1 + (mv->analyzed / (mv->rate * 18)) % 4;
    presentation->style = style;
    if (style == 1) {
        float step = (float)width / MV_BANDS;
        for (int b = 0; b < MV_BANDS; b++) {
            float level = mv->bands[b]; int h = level * height * .8f;
            if (!h) continue;
            emit(b * step, height - h, max(1, step - 2), h, color(b, level, 100));
            emit(b * step, height - h, max(1, step - 2), 2, color(b, level, 210));
        }
    } else if (style == 2) {
        for (int i = 1; i < 256; i++)
            segment((i - 1) * width / 255.f, height * (.5f + .4f * mv->wave[i - 1]),
                    i * width / 255.f, height * (.5f + .4f * mv->wave[i]), color(i / 4, 1, 160));
    } else if (style == 3) {
        /* Fit both screen dimensions: an ultrawide display must not leave
         * most of its width unused by a circle sized only from its height. */
        float rx = width * .47f, ry = height * .47f;
        for (int b = 0; b < MV_BANDS; b++) {
            float a = b * (2 * M_PI / MV_BANDS), c = cosf(a), s = sinf(a);
            float outer = .55f + .45f * mv->bands[b];
            segment(width * .5f + c * rx * .55f, height * .5f + s * ry * .55f,
                    width * .5f + c * rx * outer, height * .5f + s * ry * outer, color(b, mv->bands[b], 170));
        }
    } else {
        for (int row = 0; row < MV_HISTORY; row++) for (int b = 0; b < MV_BANDS; b++) {
            float v = mv->history[(mv->history_head + row) % MV_HISTORY][b];
            if (v < .02f) continue;
            int x = b * width / MV_BANDS, y = row * height / MV_HISTORY;
            emit(x, y, (b + 1) * width / MV_BANDS - x, (row + 1) * height / MV_HISTORY - y,
                         color(b, v, v * 155));
        }
    }
#endif
}
