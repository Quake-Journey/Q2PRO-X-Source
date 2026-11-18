/* Private C interface between Q2PRO-X and its optional Win64 encoder DLL. */
#ifndef Q2PROX_HDR_CODECS_H
#define Q2PROX_HDR_CODECS_H

#include <stddef.h>

typedef enum {
    Q2PX_HDR_JXR,
    Q2PX_HDR_JXL_LOSSLESS,
    Q2PX_HDR_JXL,
    Q2PX_HDR_AVIF10,
    Q2PX_HDR_AVIF12,
    Q2PX_HDR_ULTRA_HDR,
    Q2PX_HDR_FORMAT_COUNT
} q2px_hdr_format_t;

/* Bottom-up, tightly packed float RGBA, linear scRGB (1.0 = 80 nits).
 * The encoder borrows the input and calls write only during this call.
 * No allocations, FILE pointers or library objects cross the DLL boundary. */
typedef int (*q2px_hdr_write_t)(void *context, const void *data, size_t size);
typedef int (*q2px_hdr_encode_t)(int format, const float *pixels, int width, int height,
                                 q2px_hdr_write_t write, void *context,
                                 char *error, size_t error_size);

#define Q2PX_HDR_ENCODER_DLL L"q2prox-hdr-codecs.dll"
#define Q2PX_HDR_ENCODER_SYMBOL "Q2PX_EncodeHDR_v1"
#endif
