/*
Copyright (C) 1997-2001 Id Software, Inc.
Copyright (C) 2003-2006 Andrey Nazarov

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

#pragma once

//
// images.h -- common image manager
//

#include "shared/list.h"
#include "common/files.h"
#include "common/zone.h"
#include "common/error.h"
#include "refresh/refresh.h"

#define IMG_AllocPixels(x)  FS_AllocTempMem(x)
#define IMG_FreePixels(x)   FS_FreeTempMem(x)

#define LUMINANCE(r, g, b) ((r) * 0.2126f + (g) * 0.7152f + (b) * 0.0722f)

#define U32_ALPHA   MakeColor(  0,   0,   0, 255)
#define U32_RGB     MakeColor(255, 255, 255,   0)

// absolute limit for OpenGL renderer
// TZ 2026-07-06 — raised 8192 -> 16384 so the AVFX Earth 16K albedo can upload at
// true 16K on native GL backends (win32wgl reports GL_MAX_TEXTURE_SIZE 32768).
// gl_config.max_texture_size stays min(GL_MAX_TEXTURE_SIZE, this), so ANGLE (8192)
// stays capped at 8K and the Earth cache falls 16K->8K->4K. IMG_ResampleTexture's
// scratch arrays were moved off the stack to match this larger bound.
#define MAX_TEXTURE_SIZE    16384

typedef enum {
    IM_PCX,
    IM_WAL,
#if USE_TGA
    IM_TGA,
#endif
#if USE_JPG
    IM_JPG,
#endif
#if USE_PNG
    IM_PNG,
#endif
    IM_MAX
} imageformat_t;

typedef struct image_s {
    list_t          entry;
    char            name[MAX_QPATH]; // game path
    uint8_t         baselen; // without extension
    uint8_t         type;
    uint32_t        flags;
    uint16_t        width, height; // source image
    uint16_t        upload_width, upload_height; // after power of two and picmip
    unsigned        registration_sequence;
    unsigned        texnum, texnum2; // gl texture binding
    unsigned        icon_smooth[2]; // filtered pickup colour and matching alpha mask
    float           icon_span; // fraction of the longest side occupied by the pickup
    struct crosshair_image_s *crosshair;
    float           sl, sh, tl, th;
    float           aspect;
} image_t;

#define MAX_RIMAGES     8192

extern image_t  r_images[MAX_RIMAGES];
extern int      r_numImages;

extern unsigned r_registration_sequence;

#define R_NUM_AUTO_IMG  3
#define R_NOTEXTURE     (&r_images[0])
#define R_SHELLTEXTURE  (&r_images[1])
#define R_SKYTEXTURE    (&r_images[2])

extern uint32_t d_8to24table[256];

image_t *IMG_Find(const char *name, imagetype_t type, imageflags_t flags);
byte *IMG_ReadSkinRGBA(const image_t *skin, int *w, int *h);
qhandle_t IMG_FindPickupIcon(const char *model);
qhandle_t IMG_CreatePickupIcon(const char *model, byte *rgba, int width, int height);
void IMG_FreeUnused(void);
void IMG_FreeMapScoped(void);
void IMG_FreeMenuScenery(qhandle_t handle);
void IMG_FreeAll(void);
void IMG_Init(void);
void IMG_Shutdown(void);
void IMG_GetPalette(void);

image_t *IMG_ForHandle(qhandle_t h);

void IMG_Unload(image_t *image);
void IMG_Load(image_t *image, byte *pic);
void IMG_ReloadFont(image_t *image, byte *pic);

typedef struct screenshot_s screenshot_t;

typedef int (*save_cb_t)(const screenshot_t *);

struct screenshot_s {
    save_cb_t save_cb;
    byte *pixels;
    FILE *fp;
    char *filename;
    int width, height, rowbytes, bpp, status, param;
    bool async;
};

int IMG_ReadPixels(screenshot_t *s);

/* Take the screenshot a command parked earlier, if any.  Called from R_EndFrame
 * after the frame is drawn and before the swap: capturing from the command
 * buffer reads an undefined post-swap back buffer. */
void IMG_ScreenShotPending(void);

/* Q2PRO-X 1.4 HDR-6C — true-HDR (JXR) screenshot support.  IMG_TrueHDRActive
 * reports whether the window surface is the FP16 scRGB one (gl_static flag,
 * renderer-private); IMG_ReadPixelsHDR reads the FINAL display-output buffer
 * as raw linear-scRGB floats (tight RGBA rows, bottom-up GL order, alpha
 * forced to 1.0).  Caller owns *pixels (Z_Free). */
bool IMG_TrueHDRActive(void);
float IMG_TrueHDRJXRPresentationScale(void);
int IMG_ReadPixelsHDR(float **pixels, int *width, int *height);
#if defined(_WIN32) && (USE_TGA || USE_JPG || USE_PNG)
void IMG_TakeJXRNow(void);   /* at-swap diagnostic capture (refresh/main.c) */
#endif
