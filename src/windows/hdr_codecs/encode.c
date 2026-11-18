/* Screenshot-only encoder, with scRGB and PQ handling based on the paths
 * in JXRConverter v0.4.3 (still_jxl.cpp, still_avif.cpp, hdr_encode.h).
 * https://github.com/zmz125000/JXRConverter/tree/v0.4.3 */
#include "encode.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <avif/avif.h>
#include <jxl/encode.h>
#include <jxl/thread_parallel_runner.h>
#include <ultrahdr_api.h>

typedef struct {
    const float *pixels;
    unsigned width, height;
    q2px_hdr_write_t write;
    void *context;
    char *error;
    size_t error_size;
} image_t;

static int failed(const image_t *image, const char *message)
{
    snprintf(image->error, image->error_size, "%s", message);
    return 0;
}

static const float *row(const image_t *image, unsigned y)
{
    return image->pixels + (size_t)(image->height - 1 - y) * image->width * 4;
}

static int write_bytes(const image_t *image, const void *bytes, size_t length)
{
    return !length || image->write(image->context, bytes, length) ||
           failed(image, "Could not write screenshot data");
}

static int encode_jxl(const image_t *image, int lossless)
{
    const size_t size = (size_t)image->width * image->height * 3 * sizeof(float);
    float *rgb = malloc(size);
    JxlEncoder *encoder = JxlEncoderCreate(NULL);
    void *runner = JxlThreadParallelRunnerCreate(NULL, 3);
    int ok = 0;

    if (!rgb || !encoder || !runner) {
        failed(image, "Could not allocate JPEG XL encoder");
        goto out;
    }
    for (unsigned y = 0; y < image->height; y++) {
        const float *src = row(image, y);
        float *dst = rgb + (size_t)y * image->width * 3;
        for (unsigned x = 0; x < image->width; x++, src += 4, dst += 3)
            memcpy(dst, src, 3 * sizeof(float));
    }

    JxlBasicInfo info;
    JxlEncoderInitBasicInfo(&info);
    info.xsize = image->width;
    info.ysize = image->height;
    info.bits_per_sample = 32;
    info.exponent_bits_per_sample = 8;
    info.intensity_target = 80.0f;
    info.uses_original_profile = lossless;
    JxlColorEncoding color;
    JxlColorEncodingSetToLinearSRGB(&color, JXL_FALSE);
    const JxlPixelFormat format = { 3, JXL_TYPE_FLOAT, JXL_NATIVE_ENDIAN, 0 };

    if (JxlEncoderSetParallelRunner(encoder, JxlThreadParallelRunner, runner) != JXL_ENC_SUCCESS ||
        JxlEncoderSetCodestreamLevel(encoder, 10) != JXL_ENC_SUCCESS ||
        JxlEncoderSetBasicInfo(encoder, &info) != JXL_ENC_SUCCESS ||
        JxlEncoderSetColorEncoding(encoder, &color) != JXL_ENC_SUCCESS) {
        failed(image, "JPEG XL rejected the scRGB profile");
        goto out;
    }
    JxlEncoderFrameSettings *settings = JxlEncoderFrameSettingsCreate(encoder, NULL);
    if (!settings ||
        JxlEncoderSetFrameLossless(settings, lossless) != JXL_ENC_SUCCESS ||
        (!lossless && JxlEncoderSetFrameDistance(settings, 0.5f) != JXL_ENC_SUCCESS) ||
        JxlEncoderFrameSettingsSetOption(settings, JXL_ENC_FRAME_SETTING_EFFORT, lossless ? 4 : 5) != JXL_ENC_SUCCESS ||
        (lossless && (JxlEncoderFrameSettingsSetOption(settings, JXL_ENC_FRAME_SETTING_MODULAR_PREDICTOR, 0) != JXL_ENC_SUCCESS ||
                      JxlEncoderFrameSettingsSetFloatOption(settings, JXL_ENC_FRAME_SETTING_MODULAR_MA_TREE_LEARNING_PERCENT, 0.0f) != JXL_ENC_SUCCESS)) ||
        JxlEncoderAddImageFrame(settings, &format, rgb, size) != JXL_ENC_SUCCESS) {
        failed(image, "JPEG XL could not prepare the image");
        goto out;
    }
    free(rgb);
    rgb = NULL;
    JxlEncoderCloseInput(encoder);
    for (;;) {
        uint8_t buffer[64 * 1024], *next = buffer;
        size_t remaining = sizeof(buffer);
        JxlEncoderStatus status = JxlEncoderProcessOutput(encoder, &next, &remaining);
        if (status != JXL_ENC_SUCCESS && status != JXL_ENC_NEED_MORE_OUTPUT) {
            failed(image, "JPEG XL encoding failed");
            break;
        }
        if (!write_bytes(image, buffer, sizeof(buffer) - remaining))
            break;
        if (status == JXL_ENC_SUCCESS) {
            ok = 1;
            break;
        }
    }
out:
    if (encoder)
        JxlEncoderDestroy(encoder);
    if (runner)
        JxlThreadParallelRunnerDestroy(runner);
    free(rgb);
    return ok;
}

/* Transform before clipping so negative scRGB channels that express a wider
 * gamut have a chance to become representable in BT.2020. */
static void bt2020(const float *src, float *dst)
{
    dst[0] = 0.627404f * src[0] + 0.329283f * src[1] + 0.043313f * src[2];
    dst[1] = 0.069097f * src[0] + 0.919540f * src[1] + 0.011362f * src[2];
    dst[2] = 0.016391f * src[0] + 0.088013f * src[1] + 0.895595f * src[2];
}

static double pq(double scrgb)
{
    const double linear = fmin(fmax(scrgb * (80.0 / 10000.0), 0.0), 1.0);
    const double power = pow(linear, 2610.0 / 16384.0);
    return pow((3424.0 / 4096.0 + (2413.0 / 128.0) * power) /
               (1.0 + (2392.0 / 128.0) * power), 2523.0 / 32.0);
}

static int encode_avif(const image_t *image, unsigned depth)
{
    avifImage *output = avifImageCreate(image->width, image->height, depth, AVIF_PIXEL_FORMAT_YUV444);
    avifEncoder *encoder = avifEncoderCreate();
    avifRGBImage rgb = { 0 };
    avifRWData bytes = AVIF_DATA_EMPTY;
    avifResult status;
    int ok = 0;
    if (!output || !encoder) {
        failed(image, "Could not allocate AVIF encoder");
        goto out;
    }
    output->colorPrimaries = AVIF_COLOR_PRIMARIES_BT2020;
    output->transferCharacteristics = AVIF_TRANSFER_CHARACTERISTICS_SMPTE2084;
    output->matrixCoefficients = AVIF_MATRIX_COEFFICIENTS_BT2020_NCL;
    output->yuvRange = AVIF_RANGE_FULL;
    avifRGBImageSetDefaults(&rgb, output);
    rgb.format = AVIF_RGB_FORMAT_RGB;
    rgb.depth = 16; /* Retain precision up to RGB → YUV quantization. */
    status = avifRGBImageAllocatePixels(&rgb);
    if (status != AVIF_RESULT_OK)
        goto codec_error;
    double max_nits = 0.0, total_nits = 0.0;
    for (unsigned y = 0; y < image->height; y++) {
        const float *src = row(image, y);
        uint16_t *dst = (uint16_t *)(rgb.pixels + (size_t)y * rgb.rowBytes);
        for (unsigned x = 0; x < image->width; x++, src += 4, dst += 3) {
            float gamut[3];
            bt2020(src, gamut);
            const double nits = fmin(fmax(fmaxf(gamut[0], fmaxf(gamut[1], gamut[2])) * 80.0, 0.0), 10000.0);
            max_nits = fmax(max_nits, nits);
            total_nits += nits;
            for (unsigned c = 0; c < 3; c++)
                dst[c] = (uint16_t)lround(pq(gamut[c]) * 65535.0);
        }
    }
    status = avifImageRGBToYUV(output, &rgb);
    if (status != AVIF_RESULT_OK)
        goto codec_error;
    avifRGBImageFreePixels(&rgb);
    output->clli.maxCLL = (uint16_t)lround(max_nits);
    output->clli.maxPALL = (uint16_t)lround(total_nits / ((double)image->width * image->height));
    encoder->codecChoice = AVIF_CODEC_CHOICE_AOM;
    encoder->maxThreads = 4;
    encoder->quality = 90;
    encoder->speed = 6;
    status = avifEncoderWrite(encoder, output, &bytes);
    if (status != AVIF_RESULT_OK)
        goto codec_error;
    ok = write_bytes(image, bytes.data, bytes.size);
    goto out;
codec_error:
    failed(image, avifResultToString(status));
out:
    avifRGBImageFreePixels(&rgb);
    avifRWDataFree(&bytes);
    if (encoder)
        avifEncoderDestroy(encoder);
    if (output)
        avifImageDestroy(output);
    return ok;
}

static int encode_ultra_hdr(const image_t *image)
{
    /* The codec's linear float input is relative to 203 nits. Preserve
     * absolute light from the capture's 80-nit scRGB reference. */
    _Float16 *rgba = malloc((size_t)image->width * image->height * 4 * sizeof(*rgba));
    uhdr_codec_private_t *encoder = uhdr_create_encoder();
    int ok = 0;
    if (!rgba || !encoder) {
        failed(image, "Could not allocate Ultra HDR encoder");
        goto out;
    }
    float peak = 0.0f;
    for (unsigned y = 0; y < image->height; y++) {
        const float *src = row(image, y);
        _Float16 *dst = rgba + (size_t)y * image->width * 4;
        for (unsigned x = 0; x < image->width; x++, src += 4, dst += 4) {
            float gamut[3];
            bt2020(src, gamut);
            peak = fmaxf(peak, fmaxf(gamut[0], fmaxf(gamut[1], gamut[2])));
            for (unsigned c = 0; c < 3; c++)
                dst[c] = (_Float16)fminf(fmaxf(gamut[c] * (80.0f / 203.0f), 0.0f), 10000.0f / 203.0f);
            dst[3] = 1.0f;
        }
    }
    uhdr_raw_image_t raw = {
        .fmt = UHDR_IMG_FMT_64bppRGBAHalfFloat, .cg = UHDR_CG_BT_2100,
        .ct = UHDR_CT_LINEAR, .range = UHDR_CR_FULL_RANGE,
        .w = image->width, .h = image->height,
        .planes = { rgba }, .stride = { image->width }
    };
    uhdr_error_info_t status = uhdr_enc_set_raw_image(encoder, &raw, UHDR_HDR_IMG);
    if (status.error_code == UHDR_CODEC_OK)
        status = uhdr_enc_set_quality(encoder, 95, UHDR_BASE_IMG);
    if (status.error_code == UHDR_CODEC_OK)
        status = uhdr_enc_set_quality(encoder, 90, UHDR_GAIN_MAP_IMG);
    if (status.error_code == UHDR_CODEC_OK)
        status = uhdr_enc_set_using_multi_channel_gainmap(encoder, 1);
    if (status.error_code == UHDR_CODEC_OK)
        status = uhdr_enc_set_preset(encoder, UHDR_USAGE_BEST_QUALITY);
    if (status.error_code == UHDR_CODEC_OK)
        status = uhdr_enc_set_target_display_peak_brightness(encoder, fminf(fmaxf(peak * 80.0f, 204.0f), 10000.0f));
    if (status.error_code == UHDR_CODEC_OK)
        status = uhdr_encode(encoder);
    if (status.error_code != UHDR_CODEC_OK) {
        failed(image, status.has_detail ? status.detail : "Ultra HDR encoding failed");
        goto out;
    }
    const uhdr_compressed_image_t *bytes = uhdr_get_encoded_stream(encoder);
    ok = bytes && bytes->data_sz ? write_bytes(image, bytes->data, bytes->data_sz) :
                                   failed(image, "Ultra HDR returned no image");
out:
    if (encoder)
        uhdr_release_encoder(encoder);
    free(rgba);
    return ok;
}

__declspec(dllexport) int Q2PX_EncodeHDR_v1(int format, const float *pixels, int width, int height,
                                          q2px_hdr_write_t write, void *context,
                                          char *error, size_t error_size)
{
    if (!error || !error_size)
        return 0;
    *error = '\0';
    const image_t image = { pixels, (unsigned)width, (unsigned)height, write, context, error, error_size };
    if (!pixels || !write || width < 1 || height < 1 || (uint64_t)width * height > 32u * 1024 * 1024)
        return failed(&image, "Invalid HDR image dimensions (maximum 32 megapixels)");
    switch (format) {
    case Q2PX_HDR_JXL_LOSSLESS: return encode_jxl(&image, 1);
    case Q2PX_HDR_JXL:          return encode_jxl(&image, 0);
    case Q2PX_HDR_AVIF10:       return encode_avif(&image, 10);
    case Q2PX_HDR_AVIF12:       return encode_avif(&image, 12);
    case Q2PX_HDR_ULTRA_HDR:    return encode_ultra_hdr(&image);
    default:                   return failed(&image, "Unknown HDR screenshot format");
    }
}
