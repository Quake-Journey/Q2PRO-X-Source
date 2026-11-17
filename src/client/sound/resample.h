/*
 * Pure-C sound resampling helpers for the DMA backend.
 * Supports nearest (legacy), linear, and cubic (Catmull-Rom) interpolation.
 */

#pragma once

typedef enum {
    SRC_LEGACY,     // nearest-sample (original Q2 behavior)
    SRC_LINEAR,     // 2-point linear interpolation
    SRC_CUBIC,      // 4-point Catmull-Rom cubic interpolation
} src_mode_t;

// Parse s_resampler cvar string to mode enum. Returns SRC_LEGACY on unknown.
// If valid is non-NULL, sets *valid = false when the name is unrecognized.
src_mode_t SRC_ParseMode(const char *name, bool *valid);

// Catmull-Rom cubic interpolation (shared between resample.c and dma.c).
static inline float cubic_interp(float y0, float y1, float y2, float y3, float t)
{
    float a = -0.5f * y0 + 1.5f * y1 - 1.5f * y2 + 0.5f * y3;
    float b =  y0 - 2.5f * y1 + 2.0f * y2 - 0.5f * y3;
    float c = -0.5f * y0 + 0.5f * y2;
    float d =  y1;
    return ((a * t + b) * t + c) * t + d;
}

// Resample a block of mono or interleaved samples.
// src_data:    input buffer (8-bit unsigned, 16-bit signed, or 32-bit float)
// src_count:   number of samples per channel in input
// src_rate:    input sample rate
// dst_data:    output buffer (same width/channels as input, caller-allocated)
// dst_count:   number of samples per channel in output
// dst_rate:    output sample rate
// width:       bytes per sample (1, 2, or 4)
// channels:    1 (mono) or 2 (stereo)
// mode:        interpolation mode
void SRC_Resample(const void *src_data, int src_count, int src_rate,
                  void *dst_data, int dst_count, int dst_rate,
                  int width, int channels, src_mode_t mode);
