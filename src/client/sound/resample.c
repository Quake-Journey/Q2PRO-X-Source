/*
 * Pure-C sound resampling helpers for the DMA backend.
 */

#include "shared/shared.h"
#include "resample.h"

src_mode_t SRC_ParseMode(const char *name, bool *valid)
{
    if (valid) *valid = true;
    if (!name || !name[0] || !Q_stricmp(name, "legacy"))
        return SRC_LEGACY;
    if (!Q_stricmp(name, "linear"))
        return SRC_LINEAR;
    if (!Q_stricmp(name, "cubic"))
        return SRC_CUBIC;
    if (valid) *valid = false;
    return SRC_LEGACY;
}

// Read one sample as float, handling 8/16/32 bit formats.
static inline float src_read(const void *data, int index, int width)
{
    switch (width) {
    case 1: return (float)((const uint8_t *)data)[index] - 128.0f;
    case 2: return (float)((const int16_t *)data)[index];
    case 4: return ((const float *)data)[index];
    default: return 0.0f;
    }
}

// Write one sample from float, handling 8/16/32 bit formats.
static inline void src_write(void *data, int index, int width, float val)
{
    switch (width) {
    case 1: ((uint8_t *)data)[index] = (uint8_t)Q_clipf(val + 128.0f, 0.0f, 255.0f); break;
    case 2: ((int16_t *)data)[index] = (int16_t)Q_clipf(val, -32768.0f, 32767.0f); break;
    case 4: ((float *)data)[index] = val; break;
    }
}

// Clamped read: frame index is clamped to [0, frame_count-1], then channel offset applied.
static inline float src_read_frame(const void *data, int frame, int frame_count, int ch, int channels, int width)
{
    return src_read(data, Q_clip(frame, 0, frame_count - 1) * channels + ch, width);
}


void SRC_Resample(const void *src_data, int src_count, int src_rate,
                  void *dst_data, int dst_count, int dst_rate,
                  int width, int channels, src_mode_t mode)
{
    if (dst_count <= 0 || src_count <= 0)
        return;

    // Fast path: equal rate.
    if (src_rate == dst_rate && src_count == dst_count) {
        memcpy(dst_data, src_data, dst_count * width * channels);
        return;
    }

    double step = (double)src_count / (double)dst_count;

    for (int i = 0; i < dst_count; i++) {
        double src_pos = i * step;
        int idx = (int)src_pos;
        float frac = (float)(src_pos - idx);

        for (int ch = 0; ch < channels; ch++) {
            float val;

            switch (mode) {
            case SRC_LINEAR: {
                float s0 = src_read_frame(src_data, idx,     src_count, ch, channels, width);
                float s1 = src_read_frame(src_data, idx + 1, src_count, ch, channels, width);
                val = s0 + (s1 - s0) * frac;
                break;
            }
            case SRC_CUBIC: {
                float s0 = src_read_frame(src_data, idx - 1, src_count, ch, channels, width);
                float s1 = src_read_frame(src_data, idx,     src_count, ch, channels, width);
                float s2 = src_read_frame(src_data, idx + 1, src_count, ch, channels, width);
                float s3 = src_read_frame(src_data, idx + 2, src_count, ch, channels, width);
                val = cubic_interp(s0, s1, s2, s3, frac);
                break;
            }
            default: // SRC_LEGACY — nearest
                val = src_read(src_data, idx * channels + ch, width);
                break;
            }

            src_write(dst_data, i * channels + ch, width, val);
        }
    }
}
