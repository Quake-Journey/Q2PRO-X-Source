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

#include "gl.h"
#include "world_style.h"
#include "avfx_grass.h"
#include "avfx_surface_materials.h"
#include "common/prompt.h"
#include "../client/avfx.h"

static int gl_filter_min;
static int gl_filter_max;
static float gl_filter_anisotropy;

static bool GL_PixelatedSceneResolve(void);
static GLint GL_SceneResolveFilter(void);
static int gl_tex_alpha_format;
static int gl_tex_solid_format;

static int upload_width;
static int upload_height;
static bool upload_alpha;
static GLenum upload_target;

static cvar_t *gl_noscrap;
static cvar_t *gl_round_down;
static cvar_t *gl_picmip;
static cvar_t *gl_downsample_skins;
static cvar_t *gl_gamma_scale_pics;
static cvar_t *gl_bilerp_chars;
static cvar_t *gl_bilerp_pics;
static cvar_t *gl_bilerp_skies;
static cvar_t *gl_upscale_pcx;
static cvar_t *gl_texturemode;
static cvar_t *gl_texturebits;
static cvar_t *gl_anisotropy;
static cvar_t *gl_saturation;
static cvar_t *gl_gamma;
static cvar_t *gl_display_gamma;
static cvar_t *gl_invert;
static cvar_t *gl_partshape;
static cvar_t *gl_cubemaps;

cvar_t *gl_intensity;

static int GL_UpscaleLevel(int width, int height, imagetype_t type, imageflags_t flags);
static void GL_Upload32(byte *data, int width, int height, int baselevel, imagetype_t type, imageflags_t flags);
static void GL_Upscale32(byte *data, int width, int height, int maxlevel, imagetype_t type, imageflags_t flags);
static void GL_SetFilterAndRepeat(imagetype_t type, imageflags_t flags);
static void GL_SetCubemapFilterAndRepeat(void);
static void GL_InitRawTexture(void);

typedef struct {
    const char *name;
    int minimize, maximize;
} glmode_t;

static const glmode_t filterModes[] = {
    { "GL_NEAREST", GL_NEAREST, GL_NEAREST },
    { "GL_LINEAR", GL_LINEAR, GL_LINEAR },
    { "GL_NEAREST_MIPMAP_NEAREST", GL_NEAREST_MIPMAP_NEAREST, GL_NEAREST },
    { "GL_LINEAR_MIPMAP_NEAREST", GL_LINEAR_MIPMAP_NEAREST, GL_LINEAR },
    { "GL_NEAREST_MIPMAP_LINEAR", GL_NEAREST_MIPMAP_LINEAR, GL_NEAREST },
    { "GL_LINEAR_MIPMAP_LINEAR", GL_LINEAR_MIPMAP_LINEAR, GL_LINEAR },
    { "MAG_NEAREST", GL_LINEAR_MIPMAP_LINEAR, GL_NEAREST },
};

static const int numFilterModes = q_countof(filterModes);

static void update_image_params(unsigned mask)
{
    int             i;
    const image_t   *image;

    for (i = 0, image = r_images; i < r_numImages; i++, image++) {
        if (!image->name[0])
            continue;
        if (!(mask & BIT(image->type)))
            continue;
        if (!image->texnum)
            continue;

        if (image->flags & IF_CUBEMAP) {
            GL_ForceCubemap(image->texnum);
            GL_SetCubemapFilterAndRepeat();
        } else {
            GL_ForceTexture(TMU_TEXTURE, image->texnum);
            GL_SetFilterAndRepeat(image->type, image->flags);

            if (image->texnum2) {
                GL_ForceTexture(TMU_TEXTURE, image->texnum2);
                GL_SetFilterAndRepeat(image->type, image->flags);
            }
        }
    }
}

static void gl_texturemode_changed(cvar_t *self)
{
    int i;

    for (i = 0; i < numFilterModes; i++)
        if (!Q_stricmp(filterModes[i].name, self->string))
            break;

    if (i == numFilterModes) {
        Com_WPrintf("Bad texture mode: %s\n", self->string);
        Cvar_Reset(self);
        gl_filter_min = GL_LINEAR_MIPMAP_LINEAR;
        gl_filter_max = GL_LINEAR;
    } else {
        gl_filter_min = filterModes[i].minimize;
        gl_filter_max = filterModes[i].maximize;
    }

    // change all the existing mipmap texture objects
    update_image_params(BIT(IT_WALL) | BIT(IT_SKIN));

    /* Q2PRO-X 2026-05-02 — switch the post-process scene FBO texture
     * filter to match the new pixel-mode preference live, so toggling
     * gl_texturemode between GL_NEAREST and GL_LINEAR_* doesn't
     * require vid_restart for the resolve to follow.  Bloom / blur
     * intermediates intentionally stay GL_LINEAR (soft anyway).
     * Guarded on FBO_SCENE being non-zero — set by GL_InitFramebuffers
     * after renderer init.  Calling glTexParameteri on a never-created
     * texture object on some backends is a silent no-op, but the
     * guard avoids needless GL calls before init. */
    if (FBO_SCENE) {
        GLint filt = GL_SceneResolveFilter();
        GL_ForceTexture(TMU_TEXTURE, TEXNUM_PP_SCENE);
        qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filt);
        qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filt);
    }
}

static void gl_texturemode_g(genctx_t *ctx)
{
    int i;

    ctx->ignorecase = true;
    for (i = 0; i < numFilterModes; i++)
        Prompt_AddMatch(ctx, filterModes[i].name);
}

static void gl_anisotropy_changed(cvar_t *self)
{
    GLfloat value = 1;

    if (!(gl_config.caps & QGL_CAP_TEXTURE_ANISOTROPY))
        return;

    qglGetFloatv(GL_MAX_TEXTURE_MAX_ANISOTROPY, &value);
    gl_filter_anisotropy = Cvar_ClampValue(self, 1, value);

    // change all the existing mipmap texture objects
    update_image_params(BIT(IT_WALL) | BIT(IT_SKIN));
    R_AvfxSurfaceMaterials_UpdateTextureFiltering();
}

float GL_SurfaceMaterialArrayAnisotropy(void)
{
    if (!(gl_config.caps & QGL_CAP_TEXTURE_ANISOTROPY))
        return 1.0f;
    return max(gl_filter_anisotropy, 1.0f);
}

static void gl_bilerp_chars_changed(cvar_t *self)
{
    // change all the existing charset texture objects
    update_image_params(BIT(IT_FONT));
}

static void gl_bilerp_pics_changed(cvar_t *self)
{
    // change all the existing pic texture objects
    update_image_params(BIT(IT_PIC));
    if (r_numImages)
        GL_InitRawTexture();
}

static void gl_bilerp_skies_changed(cvar_t *self)
{
    // change all the existing sky texture objects
    update_image_params(BIT(IT_SKY));
}

static void gl_texturebits_changed(cvar_t *self)
{
    if (!(gl_config.caps & QGL_CAP_TEXTURE_BITS)) {
        gl_tex_alpha_format = GL_RGBA;
        gl_tex_solid_format = GL_RGBA;
    } else if (self->integer > 16) {
        gl_tex_alpha_format = GL_RGBA8;
        gl_tex_solid_format = GL_RGB8;
    } else if (self->integer > 8)  {
        gl_tex_alpha_format = GL_RGBA4;
        gl_tex_solid_format = GL_RGB5;
    } else if (self->integer > 0)  {
        gl_tex_alpha_format = GL_RGBA2;
        gl_tex_solid_format = GL_R3_G3_B2;
    } else {
        gl_tex_alpha_format = GL_RGBA;
        gl_tex_solid_format = GL_RGB;
    }
}

/*
=========================================================

IMAGE PROCESSING

=========================================================
*/

static void IMG_ResampleTexture(const byte *in, int inwidth, int inheight,
                                byte *out, int outwidth, int outheight)
{
    int         i, j;
    const byte  *inrow1, *inrow2;
    unsigned    frac, fracstep;
    unsigned    *p1, *p2;
    const byte  *pix1, *pix2, *pix3, *pix4;
    float       heightScale;

    Q_assert(outwidth <= MAX_TEXTURE_SIZE);
    /* Heap, not stack: with MAX_TEXTURE_SIZE raised to 16384 these would be
     * 2x64KB stack arrays and IMG_ResampleTexture can run on prewarm/worker
     * threads with smaller stacks. Sized to outwidth (the only part used). */
    p1 = R_Malloc(outwidth * sizeof(*p1));
    p2 = R_Malloc(outwidth * sizeof(*p2));
    fracstep = inwidth * 0x10000 / outwidth;

    frac = fracstep >> 2;
    for (i = 0; i < outwidth; i++) {
        p1[i] = 4 * (frac >> 16);
        frac += fracstep;
    }
    frac = 3 * (fracstep >> 2);
    for (i = 0; i < outwidth; i++) {
        p2[i] = 4 * (frac >> 16);
        frac += fracstep;
    }

    heightScale = (float)inheight / outheight;
    inwidth <<= 2;
    for (i = 0; i < outheight; i++) {
        inrow1 = in + inwidth * (int)((i + 0.25f) * heightScale);
        inrow2 = in + inwidth * (int)((i + 0.75f) * heightScale);
        for (j = 0; j < outwidth; j++) {
            pix1 = inrow1 + p1[j];
            pix2 = inrow1 + p2[j];
            pix3 = inrow2 + p1[j];
            pix4 = inrow2 + p2[j];
            out[0] = (pix1[0] + pix2[0] + pix3[0] + pix4[0]) >> 2;
            out[1] = (pix1[1] + pix2[1] + pix3[1] + pix4[1]) >> 2;
            out[2] = (pix1[2] + pix2[2] + pix3[2] + pix4[2]) >> 2;
            out[3] = (pix1[3] + pix2[3] + pix3[3] + pix4[3]) >> 2;
            out += 4;
        }
    }
    Z_Free(p1);
    Z_Free(p2);
}

static void IMG_MipMap(byte *out, const byte *in, int width, int height)
{
    int     i, j;

    width <<= 2;
    height >>= 1;
    for (i = 0; i < height; i++, in += width) {
        for (j = 0; j < width; j += 8, out += 4, in += 8) {
            out[0] = (in[0] + in[4] + in[width + 0] + in[width + 4]) >> 2;
            out[1] = (in[1] + in[5] + in[width + 1] + in[width + 5]) >> 2;
            out[2] = (in[2] + in[6] + in[width + 2] + in[width + 6]) >> 2;
            out[3] = (in[3] + in[7] + in[width + 3] + in[width + 7]) >> 2;
        }
    }
}

/*
=============================================================================

  SCRAP ALLOCATION

  Allocate all the little status bar objects into a single texture
  to crutch up inefficient hardware / drivers

=============================================================================
*/

#define SCRAP_BLOCK_WIDTH       256
#define SCRAP_BLOCK_HEIGHT      256

static uint16_t scrap_inuse[SCRAP_BLOCK_WIDTH];
static byte scrap_data[SCRAP_BLOCK_WIDTH * SCRAP_BLOCK_HEIGHT * 4];
static bool scrap_dirty;

#define Scrap_AllocBlock(w, h, s, t) \
    GL_AllocBlock(SCRAP_BLOCK_WIDTH, SCRAP_BLOCK_HEIGHT, scrap_inuse, w, h, s, t)

static void Scrap_Init(void)
{
    // make scrap texture initially transparent
    memset(scrap_inuse, 0, sizeof(scrap_inuse));
    memset(scrap_data, 0, sizeof(scrap_data));
    scrap_dirty = false;
}

void Scrap_Upload(void)
{
    byte *data;
    int maxlevel;

    if (!scrap_dirty)
        return;

    GL_ForceTexture(TMU_TEXTURE, TEXNUM_SCRAP);

    // make a copy so that effects like gamma scaling don't accumulate
    data = FS_AllocTempMem(sizeof(scrap_data));
    memcpy(data, scrap_data, sizeof(scrap_data));

    maxlevel = GL_UpscaleLevel(SCRAP_BLOCK_WIDTH, SCRAP_BLOCK_HEIGHT, IT_PIC, IF_SCRAP);
    if (maxlevel) {
        GL_Upscale32(data, SCRAP_BLOCK_WIDTH, SCRAP_BLOCK_HEIGHT, maxlevel, IT_PIC, IF_SCRAP);
        GL_SetFilterAndRepeat(IT_PIC, IF_SCRAP | IF_UPSCALED);
    } else {
        GL_Upload32(data, SCRAP_BLOCK_WIDTH, SCRAP_BLOCK_HEIGHT, maxlevel, IT_PIC, IF_SCRAP);
        GL_SetFilterAndRepeat(IT_PIC, IF_SCRAP);
    }

    FS_FreeTempMem(data);

    scrap_dirty = false;
}

//=======================================================

static byte gammatable[256];
static byte intensitytable[256];
static byte gammaintensitytable[256];
static float colorscale;
static bool lightscale;

/*
================
GL_GrayScaleTexture

Transform to grayscale by replacing color components with
overall pixel luminance computed from weighted color sum
================
*/
static int GL_GrayScaleTexture(byte *in, int inwidth, int inheight, imagetype_t type, imageflags_t flags)
{
    int     i, c;
    byte    *p;
    float   r, g, b, y;

    if (type != IT_WALL)
        return gl_tex_solid_format; // only grayscale world textures
    if (flags & IF_TURBULENT)
        return gl_tex_solid_format; // don't grayscale turbulent surfaces
    if (colorscale == 1)
        return gl_tex_solid_format;

    p = in;
    c = inwidth * inheight;

    for (i = 0; i < c; i++, p += 4) {
        r = p[0];
        g = p[1];
        b = p[2];
        y = LUMINANCE(r, g, b);
        p[0] = y + (r - y) * colorscale;
        p[1] = y + (g - y) * colorscale;
        p[2] = y + (b - y) * colorscale;
    }

    if (colorscale == 0 && (gl_config.caps & QGL_CAP_TEXTURE_BITS))
        return GL_LUMINANCE;

    return gl_tex_solid_format;
}

/*
================
GL_LightScaleTexture

Scale up the pixel values in a texture to increase the
lighting range
================
*/
static void GL_LightScaleTexture(byte *in, int inwidth, int inheight, imagetype_t type, imageflags_t flags)
{
    int     i, c;
    byte    *p;

    if (r_config.flags & QVF_GAMMARAMP)
        return;
    if (!lightscale)
        return;

    p = in;
    c = inwidth * inheight;

    if (type == IT_WALL || type == IT_SKIN) {
        for (i = 0; i < c; i++, p += 4) {
            p[0] = gammaintensitytable[p[0]];
            p[1] = gammaintensitytable[p[1]];
            p[2] = gammaintensitytable[p[2]];
        }
    } else if (gl_gamma_scale_pics->integer) {
        for (i = 0; i < c; i++, p += 4) {
            p[0] = gammatable[p[0]];
            p[1] = gammatable[p[1]];
            p[2] = gammatable[p[2]];
        }
    }
}

static void GL_ColorInvertTexture(byte *in, int inwidth, int inheight, imagetype_t type, imageflags_t flags)
{
    int     i, c;
    byte    *p;

    if (type != IT_WALL)
        return; // only invert world textures
    if (flags & IF_TURBULENT)
        return; // don't invert turbulent surfaces
    if (!gl_invert->integer)
        return;

    p = in;
    c = inwidth * inheight;

    for (i = 0; i < c; i++, p += 4) {
        p[0] = 255 - p[0];
        p[1] = 255 - p[1];
        p[2] = 255 - p[2];
    }
}

static bool GL_TextureHasAlpha(const byte *data, int width, int height)
{
    int     i, c;

    c = width * height;
    for (i = 0, data += 3; i < c; i++, data += 4)
        if (*data != 255)
            return true;

    return false;
}

static bool GL_MakePowerOfTwo(int *width, int *height)
{
    if (!(*width & (*width - 1)) && !(*height & (*height - 1)))
        return true;    // already power of two

    if (gl_config.caps & QGL_CAP_TEXTURE_NON_POWER_OF_TWO)
        return false;   // assume full NPOT texture support

    *width = Q_npot32(*width);
    *height = Q_npot32(*height);
    return false;
}

static void GL_ClampTextureSize(int *width, int *height)
{
    while (*width > gl_config.max_texture_size ||
           *height > gl_config.max_texture_size) {
        *width >>= 1;
        *height >>= 1;
    }

    if (*width < 1)
        *width = 1;
    if (*height < 1)
        *height = 1;
}

/*
===============
GL_Upload32
===============
*/
static void GL_Upload32(byte *data, int width, int height, int baselevel, imagetype_t type, imageflags_t flags)
{
    byte        *scaled;
    int         scaled_width, scaled_height, comp;
    bool        power_of_two;

    scaled_width = width;
    scaled_height = height;
    power_of_two = GL_MakePowerOfTwo(&scaled_width, &scaled_height);

    if (type == IT_WALL || (type == IT_SKIN && gl_downsample_skins->integer)) {
        // round world textures down, if requested
        if (gl_round_down->integer) {
            if (scaled_width > width)
                scaled_width >>= 1;
            if (scaled_height > height)
                scaled_height >>= 1;
        }

        // let people sample down the world textures for speed
        int shift = Cvar_ClampInteger(gl_picmip, 0, 31);
        scaled_width >>= shift;
        scaled_height >>= shift;
    }

    // don't ever bother with >256 textures
    GL_ClampTextureSize(&scaled_width, &scaled_height);
    upload_width = scaled_width;
    upload_height = scaled_height;

    // set colorscale and lightscale before mipmap
    comp = GL_GrayScaleTexture(data, width, height, type, flags);
    GL_LightScaleTexture(data, width, height, type, flags);
    GL_ColorInvertTexture(data, width, height, type, flags);

    if (scaled_width == width && scaled_height == height) {
        // optimized case, do nothing
        scaled = data;
    } else if (power_of_two) {
        // optimized case, use faster mipmap operation
        scaled = data;
        while (width > scaled_width || height > scaled_height) {
            IMG_MipMap(scaled, scaled, width, height);
            width >>= 1;
            height >>= 1;
        }
    } else {
        scaled = FS_AllocTempMem(scaled_width * scaled_height * 4);
        IMG_ResampleTexture(data, width, height, scaled,
                            scaled_width, scaled_height);
    }

    if (flags & IF_TRANSPARENT) {
        upload_alpha = true;
    } else if (flags & IF_OPAQUE) {
        upload_alpha = false;
    } else {
        // scan the texture for any non-255 alpha
        upload_alpha = GL_TextureHasAlpha(scaled, scaled_width, scaled_height);
    }

    if (upload_alpha)
        comp = gl_tex_alpha_format;

    if (flags & IF_CUBEMAP)
        qglTexImage2D(upload_target, baselevel, GL_RGBA, scaled_width,
                      scaled_height, 0, GL_RGBA, GL_UNSIGNED_BYTE, scaled);
    else
        qglTexImage2D(GL_TEXTURE_2D, baselevel, comp, scaled_width,
                      scaled_height, 0, GL_RGBA, GL_UNSIGNED_BYTE, scaled);

    c.texUploads++;

    if (type == IT_WALL || type == IT_SKIN || (flags & IF_MIPMAP)) {
        /* IF_TILE_MIPS: a tile atlas needs a chain whose every level-k texel
         * is the box of an aligned 2^k block of level 0 - exactly what
         * IMG_MipMap produces and what a driver kernel does not promise. */
        if (qglGenerateMipmap && !(flags & IF_TILE_MIPS)) {
            qglGenerateMipmap(GL_TEXTURE_2D);
        } else {
            int miplevel = 0;

            while (scaled_width > 1 || scaled_height > 1) {
                IMG_MipMap(scaled, scaled, scaled_width, scaled_height);
                scaled_width >>= 1;
                scaled_height >>= 1;
                if (scaled_width < 1)
                    scaled_width = 1;
                if (scaled_height < 1)
                    scaled_height = 1;
                miplevel++;
                qglTexImage2D(GL_TEXTURE_2D, miplevel, comp, scaled_width,
                              scaled_height, 0, GL_RGBA, GL_UNSIGNED_BYTE, scaled);
            }
        }
    }

    if (scaled != data)
        FS_FreeTempMem(scaled);
}

static int GL_UpscaleLevel(int width, int height, imagetype_t type, imageflags_t flags)
{
    int maxlevel;

    // only upscale pics, fonts and sprites
    if (type != IT_PIC && type != IT_FONT && type != IT_SPRITE)
        return 0;

    // only upscale 8-bit and small 32-bit pics
    if (!(flags & (IF_PALETTED | IF_SCRAP)))
        return 0;

    GL_MakePowerOfTwo(&width, &height);

    maxlevel = Cvar_ClampInteger(gl_upscale_pcx, 0, 2);
    while (maxlevel) {
        int maxsize = gl_config.max_texture_size >> maxlevel;

        // don't bother upscaling larger than max texture size
        if (width <= maxsize && height <= maxsize)
            break;

        maxlevel--;
    }

    return maxlevel;
}

static void GL_Upscale32(byte *data, int width, int height, int maxlevel, imagetype_t type, imageflags_t flags)
{
    byte    *buffer;

    buffer = FS_AllocTempMem((width * height) << ((maxlevel + 1) * 2));

    if (maxlevel >= 2) {
        HQ4x_Render((uint32_t *)buffer, (uint32_t *)data, width, height);
        GL_Upload32(buffer, width * 4, height * 4, maxlevel - 2, type, flags);
    }

    if (maxlevel >= 1) {
        HQ2x_Render((uint32_t *)buffer, (uint32_t *)data, width, height);
        GL_Upload32(buffer, width * 2, height * 2, maxlevel - 1, type, flags);
    }

    FS_FreeTempMem(buffer);

    GL_Upload32(data, width, height, maxlevel, type, flags);

    if (gl_config.caps & QGL_CAP_TEXTURE_MAX_LEVEL)
        qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, maxlevel);

    // adjust LOD for resampled textures
    if (upload_width != width || upload_height != height) {
        float du    = upload_width / (float)width;
        float dv    = upload_height / (float)height;
        float bias  = -log2f(max(du, dv));

        if (gl_config.caps & QGL_CAP_TEXTURE_LOD_BIAS)
            qglTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_LOD_BIAS, bias);
    }
}

/* TZ 2026-07-06 — live per-body smoothing override for the AVFX Moon/Earth
 * disks. Both textures are registered with IF_MIPMAP so the full mip chain
 * always exists; this flips MIN/MAG filter + anisotropy on the *currently
 * bound* texture object without re-registering the (up to 49 MB) image.
 * smooth=true reproduces the accepted IF_MIPMAP look (trilinear + user
 * anisotropy, honouring the pixel-mode aniso guard); smooth=false samples at
 * plain GL_LINEAR with no mip / no anisotropy, so a non-rotating body stays
 * crisp (fixes the "замыливание без вращения" blur complaint). The caller must
 * have the target texture bound on the active TMU — GL_ForceTexture(tmu,texnum)
 * guarantees this (it always GL_ActiveTexture(tmu)s, even when already bound). */
void GL_SetTextureSmoothing(bool smooth)
{
    if (smooth) {
        qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, gl_filter_min);
        qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, gl_filter_max);
    } else {
        qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    }

    if (gl_config.caps & QGL_CAP_TEXTURE_ANISOTROPY) {
        float aniso = 1.0f;
        if (smooth && !GL_PixelatedSceneResolve())
            aniso = gl_filter_anisotropy;
        qglTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MAX_ANISOTROPY, aniso);
    }
}

static void GL_SetFilterAndRepeat(imagetype_t type, imageflags_t flags)
{
    if (flags & IF_MENU_SCENERY) {
        qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
        qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    } else if (type == IT_WALL || type == IT_SKIN || (flags & IF_MIPMAP)) {
        qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, gl_filter_min);
        qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, gl_filter_max);
    } else {
        bool    nearest;

        if (flags & IF_CROSSHAIR) {
            nearest = false;
        } else if (flags & IF_NEAREST) {
            nearest = true;
        } else if (type == IT_FONT) {
            nearest = (gl_bilerp_chars->integer == 0);
        } else if (type == IT_PIC) {
            if (flags & IF_SCRAP)
                nearest = (gl_bilerp_pics->integer == 0 || gl_bilerp_pics->integer == 1);
            else
                nearest = (gl_bilerp_pics->integer == 0);
        } else if (type == IT_SKY) {
            nearest = (gl_bilerp_skies->integer == 0);
        } else {
            nearest = false;
        }

        if ((flags & IF_UPSCALED) && (gl_config.caps & QGL_CAP_TEXTURE_MAX_LEVEL)) {
            if (nearest) {
                qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
                qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            } else {
                qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_NEAREST);
                qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            }
        } else {
            if (nearest) {
                qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            } else {
                qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            }
        }
    }

    if (gl_config.caps & QGL_CAP_TEXTURE_ANISOTROPY) {
        if (type == IT_WALL || type == IT_SKIN || (flags & IF_MIPMAP)) {
            /* Q2PRO-X 2026-05-02 — when the user picked any "nearest
             * magnification" texture mode (`GL_NEAREST`,
             * `GL_NEAREST_MIPMAP_NEAREST`, `GL_NEAREST_MIPMAP_LINEAR`,
             * `MAG_NEAREST`), anisotropic filtering still being >1
             * defeats the purpose: oblique wall samples come back
             * smoothed even though point magnification was requested.
             * Force effective anisotropy = 1 for the texture object
             * in pixel mode without touching the user's cvar.
             *
             * Reuse `GL_PixelatedSceneResolve()` (which already keys
             * on `gl_filter_max == GL_NEAREST`) so the FBO scene
             * texture filter and the WALL/SKIN anisotropy predicate
             * stay aligned — any pixel-magnification mode triggers
             * the same set of guards. Initial RPG repro (2026-05-02
             * 21:45) was on plain `GL_NEAREST`; widening covers
             * users who pick `_MIPMAP_*` variants for nearest
             * magnification + filtered minification. */
            float aniso = GL_PixelatedSceneResolve()
                        ? 1.0f
                        : gl_filter_anisotropy;
            qglTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MAX_ANISOTROPY, aniso);
        } else {
            qglTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MAX_ANISOTROPY, 1);
        }
    }

    if (type == IT_WALL || type == IT_SKIN || (flags & IF_REPEAT)) {
        qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
        qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
    } else if (gl_config.caps & QGL_CAP_TEXTURE_CLAMP_TO_EDGE) {
        qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    } else {
        qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP);
        qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP);
    }
}

static const char gl_env_suf[6][2] = {
    "rt", "lf", "up", "dn", "bk", "ft"
};

// format: 2 byte aspect ratio, then 6 pairs of (s, t) offsets
static const byte gl_env_ofs[6][14] = {
    { 4, 3, 2, 1, 0, 1, 1, 0, 1, 2, 1, 1, 3, 1 },   // horizontal cross
    { 3, 4, 2, 1, 0, 1, 1, 0, 1, 2, 1, 1, 1, 3 },   // vertical cross
    { 6, 1, 0, 0, 1, 0, 2, 0, 3, 0, 4, 0, 5, 0 },   // single row
    { 1, 6, 0, 0, 0, 1, 0, 2, 0, 3, 0, 4, 0, 5 },   // single column
    { 3, 2, 0, 0, 0, 1, 1, 0, 1, 1, 2, 0, 2, 1 },   // double row
    { 2, 3, 0, 0, 1, 0, 0, 1, 1, 1, 0, 2, 1, 2 },   // double column
};

static void GL_SetCubemapFilterAndRepeat(void)
{
    GLenum filter = gl_bilerp_skies->integer ? GL_LINEAR : GL_NEAREST;

    qglTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, filter);
    qglTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, filter);

    qglTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    qglTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    qglTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_R, GL_CLAMP_TO_EDGE);
}

#define PIX(x, y)   pic[(y) * n + (x)]

static void GL_RotateImageCW(uint32_t *pic, int n)
{
    for (int i = 0; i < n / 2; i++) {
        for (int j = i; j < n - i - 1; j++) {
            uint32_t temp             = PIX(i, j);
            PIX(i, j)                 = PIX(n - j - 1, i);
            PIX(n - j - 1, i)         = PIX(n - i - 1, n - j - 1);
            PIX(n - i - 1, n - j - 1) = PIX(j, n - i - 1);
            PIX(j, n - i - 1)         = temp;
        }
    }
}

static void GL_RotateImageCCW(uint32_t *pic, int n)
{
    for (int i = 0; i < n / 2; i++) {
        for (int j = i; j < n - i - 1; j++) {
            uint32_t temp             = PIX(i, j);
            PIX(i, j)                 = PIX(j, n - i - 1);
            PIX(j, n - i - 1)         = PIX(n - i - 1, n - j - 1);
            PIX(n - i - 1, n - j - 1) = PIX(n - j - 1, i);
            PIX(n - j - 1, i)         = temp;
        }
    }
}

#undef PIX

// upload one side of legacy skybox
static bool GL_UploadSkyboxSide(image_t *image, byte *pic)
{
    int width = image->upload_width;
    int height = image->upload_height;
    int i;

    // it should be safe to assume non-cube skyboxes don't exist,
    // so don't bother with resampling.
    if (width != height)
        return false;

    Q_assert(image->baselen >= 2);
    const char *s = image->name + image->baselen - 2;

    for (i = 0; i < 6; i++)
        if (!memcmp(s, gl_env_suf[i], 2))
            break;
    Q_assert(i < 6);
    upload_target = GL_TEXTURE_CUBE_MAP_POSITIVE_X + i;

    if (i == 2)
        GL_RotateImageCW((uint32_t *)pic, width);
    else if (i == 3)
        GL_RotateImageCCW((uint32_t *)pic, width);

    GL_ForceCubemap(TEXNUM_CUBEMAP_DEFAULT);
    GL_Upload32(pic, width, height, 0, image->type, image->flags);

    image->upload_width = upload_width;
    image->upload_height = upload_height;
    return true;
}

static bool GL_UploadCubemap(image_t *image, byte *pic)
{
    int width = image->upload_width;
    int height = image->upload_height;
    const byte *ofs, *src;
    byte *buffer, *dst;
    int i, s, t, size;

    if (image->flags & IF_TURBULENT)
        return GL_UploadSkyboxSide(image, pic);

    // figure out layout from aspect ratio
    for (i = 0; i < q_countof(gl_env_ofs); i++) {
        ofs = gl_env_ofs[i];
        if (width * ofs[1] == height * ofs[0])
            break;
    }
    if (i == q_countof(gl_env_ofs))
        return false;

    qglGenTextures(1, &image->texnum);
    GL_ForceCubemap(image->texnum);
    GL_SetCubemapFilterAndRepeat();

    // need to make a copy here because of resampling
    size = width / ofs[0];
    buffer = FS_AllocTempMem(size * size * 4);

    ofs += 2;
    for (i = 0; i < 6; i++, ofs += 2) {
        s = ofs[0] * size;
        t = ofs[1] * size;
        src = pic + ((t * width) + s) * 4;
        dst = buffer;
        for (int j = 0; j < size; j++) {
            memcpy(dst, src, size * 4);
            src += width * 4;
            dst += size  * 4;
        }
        upload_target = GL_TEXTURE_CUBE_MAP_POSITIVE_X + i;
        GL_Upload32(buffer, size, size, 0, image->type, image->flags);
    }

    FS_FreeTempMem(buffer);
    return true;
}

// Build the smooth version once per registered pickup, without changing
// other sprites or the source picture. HQ4x reconstructs small pixel art.
// Integrate fractional coverage at its new edge, keeping RGB in straight
// alpha so even fogged sprites can blend without a rectangular fringe.
static void GL_IconCoverage(byte *rgba, int width, int height)
{
    size_t bytes = (size_t)width * height * 4;
    byte *src = Z_Malloc(bytes);
    memcpy(src, rgba, bytes);
    for (int y = 0; y < height; y++) {
        for (int x = 0; x < width; x++) {
            byte *dst = rgba + 4*(y*width + x);
            int coverage = 0, rgb[3] = { 0 };
            for (int dy = -1; dy <= 1; dy++) {
                int row = Q_clip(y + dy, 0, height - 1) * width;
                for (int dx = -1; dx <= 1; dx++) {
                    const byte *p = src + 4*(row + Q_clip(x + dx, 0, width - 1));
                    int w = p[3] * (dx ? 1 : 2) * (dy ? 1 : 2);
                    coverage += w;
                    for (int k = 0; k < 3; k++)
                        rgb[k] += p[k] * w;
                }
            }
            if (coverage && coverage < 255 * 16) {
                for (int k = 0; k < 3; k++)
                    dst[k] = (rgb[k] + coverage/2) / coverage;
                dst[3] = (coverage + 8) / 16;
            }
        }
    }
    Z_Free(src);
}

static void GL_UploadSmoothIcon(image_t *image, const byte *pic, int width, int height)
{
    // Bound the extra texture pair even for a very large replacement pack.
    const int limit = Q_clip(gl_config.max_texture_size, 1, 1024);
    int w = width, h = height;
    if (max(w, h) <= min(128, limit / 4)) {
        w *= 4;
        h *= 4;
    }
    while (max(w, h) > limit) {
        w = max(1, w / 2);
        h = max(1, h / 2);
    }
    size_t bytes = (size_t)w * h * 4;
    byte *rgba = Z_Malloc(bytes);
    if (w > width) {
        HQ4x_Render((uint32_t *)rgba, (const uint32_t *)pic, width, height);
        GL_IconCoverage(rgba, w, h);
    } else if (w != width || h != height) {
        IMG_ResampleTexture(pic, width, height, rgba, w, h);
    } else {
        memcpy(rgba, pic, bytes);
    }
    byte *mask = Z_Malloc(bytes);
    memset(mask, 255, bytes);
    for (size_t i = 3; i < bytes; i += 4)
        mask[i] = rgba[i];

    qglGenTextures(2, image->icon_smooth);
    for (int i = 0; i < 2; i++) {
        GL_ForceTexture(TMU_TEXTURE, image->icon_smooth[i]);
        // The legacy software mip builder assumes even, two-dimensional
        // levels. A wide icon can have a one-pixel side before its last level.
        GL_Upload32(i ? mask : rgba, w, h, 0, IT_SPRITE,
                    IF_TRANSPARENT | (qglGenerateMipmap ? IF_MIPMAP : 0));
        GL_SetFilterAndRepeat(IT_SPRITE, IF_TRANSPARENT);
        // Keep interpolation even with pixelated walls.
        if (qglGenerateMipmap)
            qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    }
    Z_Free(mask);
    Z_Free(rgba);
}

/*
================
IMG_Load
================
*/
void IMG_Load(image_t *image, byte *pic)
{
    byte    *src, *dst;
    int     i, s, t, maxlevel;
    int     width, height;

    if (image->flags & IF_CUBEMAP) {
        if (GL_UploadCubemap(image, pic))
            return;
        Com_WPrintf("%s has bad aspect ratio for cubemap\n", image->name);
        image->flags &= ~IF_CUBEMAP;
    }

    width = image->upload_width;
    height = image->upload_height;

    // Pickup sprites use their second texture slot for an uncoloured copy
    // of the alpha silhouette. Upload before GL_Upload32 modifies the source.
    // IMG_Unload owns both texture names, including on a renderer restart.
    if (image->type == IT_SPRITE &&
        (!Q_strncasecmp(image->name, "pics/", 5) || !strncmp(image->name, "*icon/", 6))) {
        GL_UploadSmoothIcon(image, pic, width, height);
        size_t bytes = (size_t)width * height * 4;
        byte *mask = Z_Malloc(bytes);
        memset(mask, 255, bytes);
        // Measure the solid silhouette once, alongside the existing mask.
        // Exclude faint alpha fringes and use the same size with AA on or off.
        int left = width, top = height, right = -1, bottom = -1;
        size_t alpha = 3;
        for (int y = 0; y < height; y++) {
            for (int x = 0; x < width; x++, alpha += 4) {
                mask[alpha] = pic[alpha];
                if (pic[alpha] < 128)
                    continue;
                left = min(left, x);
                right = max(right, x);
                top = min(top, y);
                bottom = max(bottom, y);
            }
        }
        image->icon_span = 1;
        if (right >= left && image->width && image->height) {
            float w = image->width * ((right - left + 1) / (float)width);
            float h = image->height * ((bottom - top + 1) / (float)height);
            image->icon_span = max(w, h) / max(image->width, image->height);
        }
        qglGenTextures(1, &image->texnum2);
        GL_ForceTexture(TMU_TEXTURE, image->texnum2);
        GL_Upload32(mask, width, height, 0, IT_SPRITE, image->flags | IF_TRANSPARENT);
        GL_SetFilterAndRepeat(IT_SPRITE, image->flags);
        Z_Free(mask);
    }

    if (image->flags & IF_CROSSHAIR) {
        image->crosshair = Z_Malloc(sizeof(*image->crosshair));
        qglGenTextures(1, &image->crosshair->inverse);
        GL_UploadInverseReticle(image->crosshair->inverse, pic, width, height, image->crosshair->weights, true);
    }

    // load small pics onto the scrap
    if (image->type == IT_PIC && !(image->flags & IF_CROSSHAIR) && width < 64 && height < 64 &&
        gl_noscrap->integer == 0 && Scrap_AllocBlock(width, height, &s, &t)) {
        src = pic;
        dst = &scrap_data[(t * SCRAP_BLOCK_WIDTH + s) * 4];
        for (i = 0; i < height; i++) {
            memcpy(dst, src, width * 4);
            src += width * 4;
            dst += SCRAP_BLOCK_WIDTH * 4;
        }

        image->texnum = TEXNUM_SCRAP;
        image->flags |= IF_SCRAP | IF_TRANSPARENT;
        image->sl = (s + 0.01f) / SCRAP_BLOCK_WIDTH;
        image->sh = (s + width - 0.01f) / SCRAP_BLOCK_WIDTH;
        image->tl = (t + 0.01f) / SCRAP_BLOCK_HEIGHT;
        image->th = (t + height - 0.01f) / SCRAP_BLOCK_HEIGHT;

        maxlevel = GL_UpscaleLevel(SCRAP_BLOCK_WIDTH, SCRAP_BLOCK_HEIGHT, IT_PIC, IF_SCRAP);
        if (maxlevel)
            image->flags |= IF_UPSCALED;

        scrap_dirty = true;
    } else {
        qglGenTextures(1, &image->texnum);
        GL_ForceTexture(TMU_TEXTURE, image->texnum);

        maxlevel = GL_UpscaleLevel(width, height, image->type, image->flags);
        if (maxlevel) {
            GL_Upscale32(pic, width, height, maxlevel, image->type, image->flags);
            image->flags |= IF_UPSCALED;
        } else {
            GL_Upload32(pic, width, height, maxlevel, image->type, image->flags);
        }

        GL_SetFilterAndRepeat(image->type, image->flags);

        if (upload_alpha)
            image->flags |= IF_TRANSPARENT;
        image->upload_width = upload_width << maxlevel;     // after power of 2 and scales
        image->upload_height = upload_height << maxlevel;
        image->sl = 0;
        image->sh = 1;
        image->tl = 0;
        image->th = 1;
    }
}

void IMG_ReloadFont(image_t *image, byte *pic)
{
    GL_Flush2D();
    IMG_Unload(image);
    IMG_Load(image, pic);
}

void IMG_Unload(image_t *image)
{
    if (image->crosshair) {
        GLuint texture = image->crosshair->inverse;
        for (int i = 0; i < MAX_TMUS; i++)
            if (gls.texnums[i] == texture) gls.texnums[i] = 0;
        qglDeleteTextures(1, &texture);
        Z_Free(image->crosshair);
        image->crosshair = NULL;
    }
    if (image->texnum && !(image->flags & IF_SCRAP)) {
        GLuint tex[] = { image->texnum, image->texnum2, image->icon_smooth[0], image->icon_smooth[1] };

        // invalidate bindings
        for (int i = 0; i < MAX_TMUS; i++)
            if (gls.texnums[i] == tex[0] || gls.texnums[i] == tex[1] ||
                gls.texnums[i] == tex[2] || gls.texnums[i] == tex[3])
                gls.texnums[i] = 0;

        if (gls.texnumcube == tex[0])
            gls.texnumcube = 0;

        qglDeleteTextures(tex[2] ? 4 : tex[1] ? 2 : 1, tex);
        image->icon_smooth[0] = image->icon_smooth[1] = 0;
        image->texnum = image->texnum2 = 0;
    }
}

/* Q2PRO-X 1.4 HDR-6C — true-HDR screenshot support (Codex JXR binding).
 * Accessor lives here because gl_static is renderer-private and images.c
 * stays renderer-agnostic. */
bool IMG_TrueHDRActive(void)
{
    return gl_static.true_hdr_surface;
}

float IMG_TrueHDRJXRPresentationScale(void)
{
    if (!gl_static.true_hdr_surface)
        return 1.0f;
    if (gl_static.true_hdr_jxr_present_scale > 0.0f)
        return gl_static.true_hdr_jxr_present_scale;
    return 1.0f;
}

/* Raw float readback of the FINAL display-output buffer (FP16 scRGB
 * backbuffer): exactly what the HDR monitor receives, paper-white scale and
 * output-mode ceiling already applied.  Tight RGBA rows (w*16 bytes is
 * always a PACK_ALIGNMENT multiple), bottom-up GL order; alpha is forced
 * to 1.0 here (backbuffer alpha is unspecified).  Caller frees *pixels. */
int IMG_ReadPixelsHDR(float **pixels, int *width, int *height)
{
    if (!gl_static.true_hdr_surface)
        return Q_ERR(EINVAL);

    if (r_config.width < 1 || r_config.height < 1)
        return Q_ERR(EINVAL);

    if (r_config.width > INT_MAX / 16 / r_config.height)
        return Q_ERR(EOVERFLOW);

    size_t fcount = (size_t)r_config.width * r_config.height * 4;
    /* A screenshot can outlive the renderer while the encoder runs. */
    float *fbuf = Z_Malloc(fcount * sizeof(float));

    GL_ClearErrors();
    qglReadPixels(0, 0, r_config.width, r_config.height,
                  GL_RGBA, GL_FLOAT, fbuf);
    if (GL_ShowErrors("Failed to read pixels")) {
        Z_Free(fbuf);
        return Q_ERR_FAILURE;
    }

    for (size_t i = 3; i < fcount; i += 4)
        fbuf[i] = 1.0f;

    *pixels = fbuf;
    *width = r_config.width;
    *height = r_config.height;
    return Q_ERR_SUCCESS;
}

// for screenshots
int IMG_ReadPixels(screenshot_t *s)
{
    int format = gl_config.ver_es ? GL_RGBA : GL_RGB;
    int align = 4, bpp = format == GL_RGBA ? 4 : 3;

    if (r_config.width < 1 || r_config.height < 1)
        return Q_ERR(EINVAL);

    qglGetIntegerv(GL_PACK_ALIGNMENT, &align);

    if (r_config.width > (INT_MAX - align + 1) / bpp)
        return Q_ERR(EOVERFLOW);

    int rowbytes = Q_ALIGN(r_config.width * bpp, align);

    if (r_config.height > INT_MAX / rowbytes)
        return Q_ERR(EOVERFLOW);

    int buf_size = rowbytes * r_config.height;

    s->bpp = bpp;
    s->rowbytes = rowbytes;
    s->pixels = R_Malloc(buf_size);
    s->width = r_config.width;
    s->height = r_config.height;

    GL_ClearErrors();

    /* Q2PRO-X 1.4 HDR-6B — FP16 (true-HDR scRGB) backbuffer: GLES guarantees
     * the RGBA/UNSIGNED_BYTE readback combo only for fixed-point buffers; on
     * a float color buffer it throws GL_INVALID_OPERATION (PO condump 4.txt:
     * "Failed to read pixels" on screenshotjpg).  Read RGBA/FLOAT and convert
     * the linear-scRGB values back to display-referred 8-bit: the inverse of
     * the output encode — / (paper_white/80), then gamma 1/2.2; above-paper
     * highlights clamp to white.  This yields an SDR-referred screenshot of
     * the paper-anchored image; true-HDR capture is screenshotjxr (HDR-6C),
     * which uses the raw IMG_ReadPixelsHDR path above instead.  Covers
     * screenshot / screenshotjpg / screenshotpng / screenshottga (they all
     * come through this reader). */
    if (gl_static.true_hdr_surface) {
        float *fbuf;
        int fw, fh, fret;

        /* shared raw reader (also feeds screenshotjxr); alpha pre-forced
         * to 1.0 there is harmless — we overwrite alpha below anyway */
        fret = IMG_ReadPixelsHDR(&fbuf, &fw, &fh);
        if (fret < 0)
            return fret;

        /* s->pixels/rowbytes were sized from r_config above — the loop
         * below indexes both buffers with r_config dims, so the reader
         * must agree */
        Q_assert(fw == r_config.width && fh == r_config.height);

        float ps = gls.u_block.hdr_output[1];
        if (ps < 0.0125f) ps = 1.0f;          /* defensive: never div-blow-up */
        const float inv_ps = 1.0f / ps;

        for (int y = 0; y < r_config.height; y++) {
            const float *src = fbuf + (size_t)y * r_config.width * 4;
            byte *dst = s->pixels + (size_t)y * rowbytes;
            for (int x = 0; x < r_config.width; x++) {
                for (int c = 0; c < 3; c++) {
                    float v = src[x * 4 + c] * inv_ps;
                    v = Q_clipf(v, 0.0f, 1.0f);
                    dst[x * bpp + c] = (byte)(powf(v, 1.0f / 2.2f) * 255.0f + 0.5f);
                }
                if (bpp == 4)
                    dst[x * 4 + 3] = 255;
            }
        }
        Z_Free(fbuf);
        return Q_ERR_SUCCESS;
    }

    if (qglReadnPixels)
        qglReadnPixels(0, 0, r_config.width, r_config.height,
                       format, GL_UNSIGNED_BYTE, buf_size, s->pixels);
    else
        qglReadPixels(0, 0, r_config.width, r_config.height,
                      format, GL_UNSIGNED_BYTE, s->pixels);

    if (GL_ShowErrors("Failed to read pixels"))
        return Q_ERR_FAILURE;

    return Q_ERR_SUCCESS;
}

static void GL_BuildIntensityTable(void)
{
    int i, j;
    float f = Cvar_ClampValue(gl_intensity, 1, 5);

    if (gl_static.use_shaders || f == 1.0f) {
        for (i = 0; i < 256; i++)
            intensitytable[i] = i;
        j = 255;
    } else {
        for (i = 0; i < 256; i++)
            intensitytable[i] = min(i * f, 255);
        j = 255.0f / f;
    }

    gl_static.inverse_intensity_33 = MakeColor(j, j, j, 85);
    gl_static.inverse_intensity_66 = MakeColor(j, j, j, 170);
    gl_static.inverse_intensity_100 = MakeColor(j, j, j, 255);
}

static void GL_BuildGammaTables(void)
{
    int i;
    float inf, g = gl_gamma->value;

    if (g == 1.0f) {
        for (i = 0; i < 256; i++) {
            gammatable[i] = i;
            gammaintensitytable[i] = intensitytable[i];
        }
    } else {
        for (i = 0; i < 256; i++) {
            inf = 255 * pow((i + 0.5) / 255.5, g) + 0.5;
            gammatable[i] = min(inf, 255);
            gammaintensitytable[i] = intensitytable[gammatable[i]];
        }
    }
}

static void gl_gamma_changed(cvar_t *self)
{
    GL_BuildGammaTables();
    if (vid && vid->update_gamma)
        vid->update_gamma(gammatable);
}

bool GL_DisplayGammaActive(void)
{
    return gl_static.use_shaders
        && gl_display_gamma
        && fabsf(gl_display_gamma->value - 1.0f) > 0.0001f;
}

float GL_DisplayGammaValue(void)
{
    return GL_DisplayGammaActive()
        ? Q_clipf(gl_display_gamma->value, 0.3f, 3.0f) : 1.0f;
}

static const byte dottexture[8][8] = {
    {0, 0, 0, 0, 0, 0, 0, 0},
    {0, 0, 1, 1, 0, 0, 0, 0},
    {0, 1, 1, 1, 1, 0, 0, 0},
    {0, 1, 1, 1, 1, 0, 0, 0},
    {0, 0, 1, 1, 0, 0, 0, 0},
    {0, 0, 0, 0, 0, 0, 0, 0},
    {0, 0, 0, 0, 0, 0, 0, 0},
    {0, 0, 0, 0, 0, 0, 0, 0},
};

static void GL_InitDefaultTexture(void)
{
    int i, j;
    byte pixels[8 * 8 * 4];
    byte *dst;
    image_t *ntx;

    dst = pixels;
    for (i = 0; i < 8; i++) {
        for (j = 0; j < 8; j++) {
            dst[0] = dottexture[i & 3][j & 3] * 255;
            dst[1] = 0;
            dst[2] = 0;
            dst[3] = 255;
            dst += 4;
        }
    }

    GL_ForceTexture(TMU_TEXTURE, TEXNUM_DEFAULT);
    GL_Upload32(pixels, 8, 8, 0, IT_WALL, IF_TURBULENT);
    GL_SetFilterAndRepeat(IT_WALL, IF_TURBULENT);

    // fill in notexture image
    ntx = R_NOTEXTURE;
    strcpy(ntx->name, "NOTEXTURE");
    ntx->width = ntx->upload_width = 8;
    ntx->height = ntx->upload_height = 8;
    ntx->type = IT_WALL;
    ntx->flags = 0;
    ntx->texnum = TEXNUM_DEFAULT;
    ntx->sl = 0;
    ntx->sh = 1;
    ntx->tl = 0;
    ntx->th = 1;
}

static void GL_InitParticleTexture(void)
{
    byte pixels[16 * 16 * 4];
    byte *dst;
    float x, y, f;
    int i, j;
    int shape = Cvar_ClampInteger(gl_partshape, 0, 2);
    int flags = IF_TRANSPARENT;

    if (shape == 0 || shape == 2) {
        dst = pixels;
        for (i = 0; i < 16; i++) {
            for (j = 0; j < 16; j++) {
                x = j - 16 / 2 + 0.5f;
                y = i - 16 / 2 + 0.5f;
                f = sqrtf(x * x + y * y);
                f = 1.0f - f / ((16 - shape) / 2 - 0.5f);
                f *= 1 << shape;
                dst[0] = 255;
                dst[1] = 255;
                dst[2] = 255;
                dst[3] = 255 * Q_clipf(f, 0, 1 - shape * 0.2f);
                dst += 4;
            }
        }
    } else {
        flags |= IF_NEAREST;
        memset(pixels, 0, sizeof(pixels));
        for (i = 3; i <= 12; i++) {
            for (j = 3; j <= 12; j++) {
                dst = pixels + (i * 16 + j) * 4;
                dst[0] = 255;
                dst[1] = 255;
                dst[2] = 255;
                dst[3] = 255 * 0.6f;
            }
        }
    }

    GL_ForceTexture(TMU_TEXTURE, TEXNUM_PARTICLE);
    GL_Upload32(pixels, 16, 16, 0, IT_SPRITE, flags);
    GL_SetFilterAndRepeat(IT_SPRITE, flags);
}

/* ====================================================================
 * TZ 2026-06-20 — SnowGlobe-style fractal 3D snowflake atlas.
 *
 * A runtime-generated RGBA8 tile grid of 6-fold-symmetric snowflake alpha
 * masks.  This is a CPU branch/dendrite generator (NOT a port of SnowGlobe's
 * FBO ping-pong IFS texture-feedback runtime, which is far too heavy for a
 * game) — only the visual idea (real 6-armed fractal snowflakes with soft
 * alpha + the n*=n sharpening) is adapted from the SnowGlobe-style reference.
 * Built once at init / cvar-change, never per frame.  When it can't be built
 * the caller falls back to the round TEXNUM_PARTICLE without crashing.
 * ==================================================================== */
static bool avfx_snowflake_atlas_ready;
static bool avfx_snowflake_atlas_failed;
static int  avfx_snowflake_atlas_forms;
static int  avfx_snowflake_atlas_grid;
static int  avfx_snowflake_atlas_tile;

static float avfx_snow_ss_(float e0, float e1, float x)
{
    if (e1 <= e0) return x >= e1 ? 1.0f : 0.0f;
    float t = (x - e0) / (e1 - e0);
    t = t < 0.0f ? 0.0f : (t > 1.0f ? 1.0f : t);
    return t * t * (3.0f - 2.0f * t);
}

/* distance from point p to segment a-b (all in normalized arm space) */
static float avfx_snow_segdist_(float px, float py, float ax, float ay, float bx, float by)
{
    float dx = bx - ax, dy = by - ay;
    float len2 = dx * dx + dy * dy;
    float t = (len2 > 1e-6f) ? ((px - ax) * dx + (py - ay) * dy) / len2 : 0.0f;
    t = t < 0.0f ? 0.0f : (t > 1.0f ? 1.0f : t);
    float cx = ax + t * dx, cy = ay + t * dy;
    float ex = px - cx, ey = py - cy;
    return sqrtf(ex * ex + ey * ey);
}

/* Generate one 6-fold-symmetric snowflake alpha mask into `rgba` (tile×tile). */
static void avfx_snow_gen_tile_(byte *rgba, int tile, uint32_t seed)
{
    uint32_t s = seed ? seed : 1u;
#define SNOW_RND() (s = s * 1664525u + 1013904223u, (float)((s >> 8) & 0xFFFFFFu) / (float)0x1000000)

    /* one arm = a tapered central spine + a handful of side branches; the 6-fold
     * dihedral fold below mirrors a single arm into the full snowflake. */
    float spine_w = 0.040f + 0.030f * SNOW_RND();
    float tip     = 0.86f + 0.10f * SNOW_RND();
    int   nbr     = 2 + (int)(SNOW_RND() * 4.0f);   /* 2..5 branches */
    if (nbr > 6) nbr = 6;
    float br_r[6], br_len[6], br_ang[6], br_w[6];
    for (int i = 0; i < nbr; i++) {
        float frac = (float)(i + 0.5f) / (float)nbr;
        br_r[i]   = 0.16f + (tip - 0.18f) * frac + 0.04f * (SNOW_RND() - 0.5f);
        br_len[i] = (0.26f - 0.16f * frac) * (0.7f + 0.6f * SNOW_RND()); /* shorter toward the tip */
        br_ang[i] = 0.52f + 0.40f * SNOW_RND();                         /* ~30..53 deg from the arm */
        br_w[i]   = 0.026f + 0.020f * SNOW_RND();
    }
    float hub = 0.06f + 0.05f * SNOW_RND();   /* central hexagonal-ish hub radius */

    const float cx = tile * 0.5f, cy = tile * 0.5f;
    const float R  = tile * 0.47f;
    const float PI3 = 1.04719755f;            /* 60 deg */
    const float PI6 = 0.52359878f;            /* 30 deg */

    for (int py = 0; py < tile; py++) {
        for (int px = 0; px < tile; px++) {
            float x = ((float)px + 0.5f - cx) / R;
            float y = ((float)py + 0.5f - cy) / R;
            float r = sqrtf(x * x + y * y);
            float a = 0.0f;
            if (r <= 1.06f) {
                /* fold the angle into [0,30deg] about the nearest of the 6 arm
                 * axes (0,60,120,...), giving the 6-fold mirror symmetry. */
                float th = atan2f(y, x);
                th = fmodf(th + PI6, PI3);
                if (th < 0.0f) th += PI3;
                th -= PI6;
                th = fabsf(th);
                float ax = r * cosf(th);
                float ay = r * sinf(th);

                /* main spine 0..tip, tapering out near the tip */
                float ds = avfx_snow_segdist_(ax, ay, 0.0f, 0.0f, tip, 0.0f);
                float sp = 1.0f - avfx_snow_ss_(spine_w * 0.55f, spine_w, ds);
                sp *= 1.0f - avfx_snow_ss_(tip * 0.72f, tip * 1.06f, ax);
                a = sp;

                for (int i = 0; i < nbr; i++) {
                    float ex = br_r[i] + br_len[i] * cosf(br_ang[i]);
                    float ey = br_len[i] * sinf(br_ang[i]);
                    float db = avfx_snow_segdist_(ax, ay, br_r[i], 0.0f, ex, ey);
                    float bv = 1.0f - avfx_snow_ss_(br_w[i] * 0.55f, br_w[i], db);
                    if (bv > a) a = bv;
                }

                float hb = 1.0f - avfx_snow_ss_(hub * 0.7f, hub, r);
                if (hb > a) a = hb;

                a *= 1.0f - avfx_snow_ss_(0.96f, 1.06f, r);   /* circular edge falloff */
            }
            a = a < 0.0f ? 0.0f : (a > 1.0f ? 1.0f : a);
            a = a * a;   /* SnowGlobe-style crisper alpha (single sharpen keeps softness) */
            byte av = (byte)(a * 255.0f + 0.5f);
            int o = (py * tile + px) * 4;
            rgba[o + 0] = 255; rgba[o + 1] = 255; rgba[o + 2] = 255; rgba[o + 3] = av;
        }
    }
#undef SNOW_RND
}

/* (Re)build the snowflake atlas for `forms` shapes at `tile_px` tile resolution.
 * Idempotent — does nothing if the current atlas already matches.  Sets the
 * `failed` latch (caller falls back to TEXNUM_PARTICLE) if allocation fails. */
void R_AvfxBuildSnowflakeAtlas(int forms, int tile_px)
{
    if (forms < 4)  forms = 4;
    if (forms > 64) forms = 64;
    if (tile_px != 64 && tile_px != 128 && tile_px != 256) tile_px = 128;

    /* grid = ceil(sqrt(forms)) rounded UP to a power of two so the atlas is
     * always POT (clean mipmaps, no NPOT rescale).  MUST match the grid the
     * client feeder CL_AVFX_GetSnowFractal puts in u_avfx_snow_fractal.x. */
    int grid = 1;
    while (grid * grid < forms) grid++;
    { int g2 = 1; while (g2 < grid) g2 <<= 1; grid = g2; }
    /* cap the atlas to 1024 px so a large forms/tile combo can't blow memory */
    while (grid * tile_px > 1024 && tile_px > 64) tile_px >>= 1;
    int atlas = grid * tile_px;

    if (!TEXNUM_AVFX_SNOWFLAKE_ATLAS) {
        qglGenTextures(1, &TEXNUM_AVFX_SNOWFLAKE_ATLAS);
        if (!TEXNUM_AVFX_SNOWFLAKE_ATLAS) {
            avfx_snowflake_atlas_failed = true;
            avfx_snowflake_atlas_ready = false;
            return;
        }
    }

    if (avfx_snowflake_atlas_ready
        && avfx_snowflake_atlas_forms == forms
        && avfx_snowflake_atlas_tile == tile_px)
        return;   /* already current */

    byte *buf  = malloc((size_t)atlas * atlas * 4);
    byte *tilb = malloc((size_t)tile_px * tile_px * 4);
    if (!buf || !tilb) {
        free(buf); free(tilb);
        avfx_snowflake_atlas_failed = true;
        avfx_snowflake_atlas_ready  = false;
        return;
    }
    memset(buf, 0, (size_t)atlas * atlas * 4);

    for (int f = 0; f < forms; f++) {
        avfx_snow_gen_tile_(tilb, tile_px, (uint32_t)f * 2654435761u + 12345u);
        int tx = (f % grid) * tile_px;
        int ty = (f / grid) * tile_px;
        for (int row = 0; row < tile_px; row++)
            memcpy(buf + (((size_t)(ty + row) * atlas + tx) * 4),
                   tilb + (size_t)row * tile_px * 4, (size_t)tile_px * 4);
    }
    free(tilb);

    GL_ForceTexture(TMU_TEXTURE, TEXNUM_AVFX_SNOWFLAKE_ATLAS);
    GL_Upload32(buf, atlas, atlas, 0, IT_SPRITE, IF_TRANSPARENT);
    GL_SetFilterAndRepeat(IT_SPRITE, IF_TRANSPARENT);
    free(buf);

    avfx_snowflake_atlas_forms  = forms;
    avfx_snowflake_atlas_grid   = grid;
    avfx_snowflake_atlas_tile   = tile_px;
    avfx_snowflake_atlas_ready  = true;
    avfx_snowflake_atlas_failed = false;
}

bool R_AvfxSnowflakeAtlasInfo(int *out_forms, int *out_grid, int *out_tile)
{
    if (out_forms) *out_forms = avfx_snowflake_atlas_forms;
    if (out_grid)  *out_grid  = avfx_snowflake_atlas_grid;
    if (out_tile)  *out_tile  = avfx_snowflake_atlas_tile;
    return avfx_snowflake_atlas_ready && !avfx_snowflake_atlas_failed;
}

void R_AvfxReleaseSnowflakeAtlas(void)
{
    const GLuint texture = TEXNUM_AVFX_SNOWFLAKE_ATLAS;

    if (texture) {
        for (int i = 0; i < MAX_TMUS; i++) {
            if (gls.texnums[i] == texture)
                gls.texnums[i] = 0;
        }
        qglDeleteTextures(1, &texture);
        TEXNUM_AVFX_SNOWFLAKE_ATLAS = 0;
    }

    avfx_snowflake_atlas_ready = false;
    avfx_snowflake_atlas_failed = false;
    avfx_snowflake_atlas_forms = 0;
    avfx_snowflake_atlas_grid = 0;
    avfx_snowflake_atlas_tile = 0;
}

static void GL_InitWhiteImage(void)
{
    uint32_t pixel;

    pixel = U32_WHITE;
    GL_ForceTexture(TMU_TEXTURE, TEXNUM_WHITE);
    GL_Upload32((byte *)&pixel, 1, 1, 0, IT_SPRITE, IF_REPEAT | IF_NEAREST);
    GL_SetFilterAndRepeat(IT_SPRITE, IF_REPEAT | IF_NEAREST);

    pixel = U32_BLACK;
    GL_ForceTexture(TMU_TEXTURE, TEXNUM_BLACK);
    GL_Upload32((byte *)&pixel, 1, 1, 0, IT_SPRITE, IF_REPEAT | IF_NEAREST);
    GL_SetFilterAndRepeat(IT_SPRITE, IF_REPEAT | IF_NEAREST);

    // init shell texture (don't set name to keep it immutable)
    R_SHELLTEXTURE->texnum = TEXNUM_WHITE;
}

// Generated once per GL context, on demand. All trail materials share
// one white alpha atlas and the existing unlit, depth-tested effect pass.
static bool trail_ready;
void GL_TrailTexture(void)
{
    if (trail_ready) return;
    enum { S=128, W=4*S, H=2*S };
    byte *pixels=Z_Malloc(W*H*4);
    for (int j=0;j<H;j++) {
        for (int i=0;i<W;i++) {
            float x=2*((i%S+.5f)/S)-1, y=2*((j%S+.5f)/S)-1;
            float r=sqrtf(x*x+y*y), t=max(0.f,1.f-r*r), a=0;
            switch ((j/S)*4+i/S) {
            case TRAIL_LINE: a=(1-fabsf(x))*2.4f; break;
            case TRAIL_HALO: a=expf(-6*x*x)*(1-x*x); break;
            case TRAIL_DOT: a=t*t*(1+3*t*t); break;
            case TRAIL_RING: a=expf(-600*(r-.76f)*(r-.76f))+.38f*expf(-52*(r-.76f)*(r-.76f)); break;
            case TRAIL_CLOUD: {
                // Irregular billows with a soft silhouette. Rotating this
                // material gives independent wisps without animated noise.
                float billow=0;
                for (int k=0;k<11;k++) {
                    float d=.18f+.36f*(k%4)/3;
                    float dx=x-d*cosf(2.4f*k), dy=y-d*sinf(2.4f*k);
                    billow+=expf(-(dx*dx+dy*dy)*(10+6*(k%3)));
                }
                a=t*(.22f+.48f*billow+.065f*sinf(21*x+4*cosf(9*y))*sinf(17*y));
                break;
            }
            case TRAIL_FLAME: {
                float v=(y+1)*.5f;
                float u=(x+.09f*sinf(10*v)*v)/(.45f+.35f*sinf(v*4));
                a=expf(-3*u*u)*min(1.f,(1+y)*7)*(1-v*v);
                break;
            }
            case TRAIL_BUBBLE:
                a=.7f*expf(-180*(r-.78f)*(r-.78f))+t*.14f+
                  expf(-35*((x+.38f)*(x+.38f)+(y+.45f)*(y+.45f))); break;
            case TRAIL_FLASH: a=t*t*(expf(-48*x*x)+expf(-48*y*y)+.45f); break;
            }
            byte *p=pixels+4*(j*W+i);
            p[0]=p[1]=p[2]=255;
            p[3]=Q_rint(255*Q_clipf(a,0,1));
        }
    }
    GL_ForceTexture(TMU_TEXTURE,TEXNUM_TRAIL);
    qglTexImage2D(GL_TEXTURE_2D,0,GL_RGBA,W,H,0,GL_RGBA,GL_UNSIGNED_BYTE,pixels);
    qglTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_LINEAR);
    qglTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_LINEAR);
    Z_Free(pixels);
    trail_ready=true;
}

static void GL_InitBeamTexture(void)
{
    trail_ready=false;
    byte pixels[16 * 16 * 4];
    byte *dst;
    float f;
    int i, j;

    dst = pixels;
    for (i = 0; i < 16; i++) {
        for (j = 0; j < 16; j++) {
            f = abs(j - 16 / 2) - 0.5f;
            f = 1.0f - f / (16 / 2 - 2.5f);
            dst[0] = 255;
            dst[1] = 255;
            dst[2] = 255;
            dst[3] = 255 * Q_clipf(f, 0, 1);
            dst += 4;
        }
    }

    GL_ForceTexture(TMU_TEXTURE, TEXNUM_BEAM);
    GL_Upload32(pixels, 16, 16, 0, IT_SPRITE, IF_NONE);
    GL_SetFilterAndRepeat(IT_SPRITE, IF_NONE);
}

static void GL_InitRawTexture(void)
{
    GL_ForceTexture(TMU_TEXTURE, TEXNUM_RAW);
    GL_SetFilterAndRepeat(IT_PIC, IF_NONE);
}

static void GL_InitCubemaps(void)
{
    gl_static.use_cubemaps = gl_static.use_shaders && gl_cubemaps->integer;
    if (!gl_static.use_cubemaps)
        return;

    // default cubemap for legacy skybox
    GL_ForceCubemap(TEXNUM_CUBEMAP_DEFAULT);
    GL_SetCubemapFilterAndRepeat();

    // intentionally incomplete cubemap that will always return black
    GL_ForceCubemap(TEXNUM_CUBEMAP_BLACK);
    GL_SetCubemapFilterAndRepeat();

    // init default sky texture
    image_t *sky = R_SKYTEXTURE;
    strcpy(sky->name, "SKYTEXTURE");
    sky->type = IT_SKY;
    sky->flags = IF_CUBEMAP;
    sky->texnum = TEXNUM_CUBEMAP_DEFAULT;
}

/* Q2PRO-X 2026-05-02 — when the user picked GL_NEAREST pixel-mode
 * texturing, the post-process scene FBO sampler should match so the
 * final composite preserves the pixelated look instead of smudging
 * the rendered scene through GL_LINEAR.  Bloom / blur intermediates
 * are inherently soft so they keep GL_LINEAR regardless. */
static bool GL_PixelatedSceneResolve(void)
{
    return gl_filter_max == GL_NEAREST;
}

/* Q2PRO-X 1.4 HDR-1 — filter for the post-process scene texture resolve.
 * NEAREST when the user picked pixelated textures, OR when the HDR scene is
 * RGBA16F on a backend that cannot LINEAR-filter half-float (LINEAR sampling
 * would return black there).  Otherwise LINEAR. */
static GLint GL_SceneResolveFilter(void)
{
    if (GL_PixelatedSceneResolve())
        return GL_NEAREST;
    if (GL_HDRSceneActive() && !gl_config.hdr_half_float_linear)
        return GL_NEAREST;
    return GL_LINEAR;
}

static bool GL_PostProcFloatActive(void)
{
    return GL_HDRSceneActive() || (!gl_config.hdr_scene_incomplete
        && gl_config.hdr_rgba16f_renderable && gl_config.hdr_half_float_linear);
}

static void GL_InitPostProcTexture(int w, int h, bool hdr)
{
    /* Bloom carries equal-luminance coloured highlights above 1.0 even in
     * SDR. Keep that energy through capture/downsample/blur; RGBA8 would clip
     * saturated blue/red before blur and make them weaker than white again.
     * The scene/output format and tone mapping are unchanged. A backend must
     * have passed both float renderability and filtering probes to opt in. */
    bool hdr_fmt = hdr && GL_PostProcFloatActive();
    if (hdr_fmt)
        qglTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16F, w, h, 0, GL_RGBA, GL_HALF_FLOAT, NULL);
    else
        qglTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    GLint filt = (hdr_fmt && !gl_config.hdr_half_float_linear) ? GL_NEAREST : GL_LINEAR;
    qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filt);
    qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filt);
    qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
}

static void GL_InitPostProcSceneTexture(int w, int h)
{
    /* Q2PRO-X 1.4 HDR-1 — allocate the scene color target as RGBA16F when the
     * HDR path is active (probe-gated, so this only runs on backends that
     * reported RGBA16F color-renderable).  Keeps the alpha channel that the
     * sky/god-ray markers rely on.  Otherwise the accepted RGBA8 LDR buffer. */
    if (GL_HDRSceneActive())
        qglTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16F, w, h, 0, GL_RGBA, GL_HALF_FLOAT, NULL);
    else
        qglTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    GLint filt = GL_SceneResolveFilter();
    qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filt);
    qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filt);
    qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
}

/* P1j-D1 2026-05-25 hotfix #2 — packed-RGBA8 scene-data color
 * texture for AVFX depth consumers.  ANGLE GL ES 3.0
 * (PO's video driver — `Using video driver: win32egl`, condumps/2.txt)
 * does NOT return correct values when sampling depth textures via
 * `sampler2D` (existing comment on `avfx_exposure_depth_rb` in
 * `glRefdef_t` documents the GL_DEPTH_COMPONENT24 bug;
 * GL_DEPTH24_STENCIL8 has the same symptom).  Codex Q-A2 binding
 * listed this exact fallback: "RGBA8 packed-depth color
 * copy/attachment, mirroring the existing conservative AVFX
 * exposure/shadow thinking around ANGLE/depth-texture quirks".
 *
 * Implementation: scene FBO depth stays a renderbuffer
 * (`gl_static.renderbuffer`, depth/stencil testing unchanged).  An
 * additional RGBA8 color texture is attached at COLOR_ATTACHMENT2;
 * every scene fragment shader packs `gl_FragCoord.z` into RGB24 via
 * an `o_packed_depth` MRT output.  Alpha stores an immutable class
 * for the original BSP receiver (floor/slope or wall/other), used by
 * tessellated puddles without classifying displaced micro-triangles.
 * GL_NEAREST filtering preserves exact per-pixel values. */
static void GL_InitPostProcDepthPackedTexture(int w, int h)
{
    qglTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0,
                  GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
}

static bool GL_CheckFramebufferStatus(bool check, const char *name)
{
    GL_ShowErrors(__func__);

    if (!check)
        return true;

    GLenum status = qglCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (status == GL_FRAMEBUFFER_COMPLETE)
        return true;

    GL_BindFramebufferTracked(GL_FRAMEBUFFER, 0);
    if (gl_showerrors->integer)
        Com_EPrintf("%s framebuffer status %#x\n", name, status);

    return false;
}

#define CHECK_FB(check, name) \
    if (!GL_CheckFramebufferStatus(check, name)) return false

bool GL_InitFramebuffers(void)
{
    int scene_w = 0, scene_h = 0, bloom_w = 0, bloom_h = 0;

    /* P1i-F1 2026-05-22 — AVFX force-post keep-alive participates in
     * the bloom MRT lifecycle.  When `gl_bloom 0` but AVFX wants
     * keep-alive, both the scene FBO AND the bloom attachment must
     * be allocated so RF_AVFX_FORCE_BLOOM beam batches can write to
     * TEXNUM_PP_BLOOM and the composite pass can sample it.
     * Codex Q3 binding: keep-alive is per cvar state, not per strike. */
    const bool avfx_force_post = glr.avfx_lightning_force_post_alive;
    /* P1j-C 2026-05-23 — god rays piggyback on the same scene + blur
     * ping-pong texture pool, so participate in the alloc decision
     * (Codex Q-G2 binding).  Independent flag from the lightning one. */
    const bool avfx_godrays_post = glr.avfx_godrays_post_alive;
    /* Dedicated AVFX sky emitters can request the bloom MRT even when global
     * gl_bloom is off.  Keep texture allocation in lockstep with
     * main.c's PP_BLOOM / framebuffer_bloom_on gates. */
    const bool avfx_stars_post = glr.avfx_stars_post_alive;
    const bool avfx_meteors_post = glr.avfx_meteors_post_alive;
    const bool avfx_meteor_impacts_post = glr.avfx_meteor_impacts_post_alive;
    const bool avfx_bhc_sun_post = glr.avfx_bhc_sun_post_alive;
    /* P1j-D1 2026-05-25 hotfix #6 (Codex review-followup Fix 1) — volumetric
     * fog needs the scene FBO + scene color (TEXNUM_PP_SCENE) and the packed
     * depth color attachment (TEXNUM_PP_DEPTH).  Without this in `need_scene`
     * a fresh run with `gl_bloom 0` + no other postprocess consumer would
     * not allocate the scene FBO, and the volfog raymarch in
     * GLS_BLOOM_OUTPUT would sample uninitialized textures.  Smoke success
     * before this fix relied on other consumers (gl_bloom, godrays, render
     * scale, grading) already forcing the scene alive. */
    const bool avfx_volfog_post = glr.avfx_volfog_post_alive || R_WorldStyle_NeedDepth();
    /* TZ 2026-06-19 P1b — realistic-water depth features need the scene FBO +
     * packed-depth attachment alive (same requirement as volfog) so opaque
     * geometry can write the packed depth that the pre-water snapshot copies. */
    const bool avfx_water_depth = glr.avfx_water_depth_capture_alive;
    const bool avfx_scene_reflect = glr.avfx_scene_reflect_alive;   /* TZ 2026-06-24 SSR */
    const bool avfx_puddle_screen_body = glr.avfx_puddle_screen_body_alive;
    const bool avfx_stars_overlay = glr.avfx_stars_overlay_alive;
    const bool avfx_stars_rays = glr.avfx_stars_rays_alive;

    // Use scaled scene dimensions when render scale is active.
    bool need_scene = R_EffectiveWaterwarp() || R_EffectiveBloom() ||
                      avfx_force_post || avfx_godrays_post ||
                      avfx_stars_post || avfx_meteors_post ||
                      avfx_meteor_impacts_post || avfx_volfog_post ||
                      avfx_bhc_sun_post ||
                      avfx_water_depth || avfx_scene_reflect || avfx_puddle_screen_body ||
                      avfx_stars_overlay || avfx_stars_rays ||
                      R_AvfxGrass_SSAAWanted() ||
                      /* Keep allocation identical to the composite decision:
                       * display gamma, standalone postfx and true-HDR output
                       * also consume this texture without bloom or grading. */
                      GL_NeedPostProcess() ||
                      (gl_render_scale && R_EffectiveRenderScale() > 100);

    if (need_scene) {
        scene_w = glr.scene_width > 0 ? glr.scene_width : glr.fd.width;
        scene_h = glr.scene_height > 0 ? glr.scene_height : glr.fd.height;
    }

    if (R_EffectiveBloom() || avfx_force_post || avfx_godrays_post
     || avfx_stars_post || avfx_meteors_post || avfx_meteor_impacts_post
     || avfx_bhc_sun_post) {
        bloom_w = scene_w;
        bloom_h = scene_h;
    }

    GL_ClearErrors();

    GL_ForceTexture(TMU_TEXTURE, TEXNUM_PP_SCENE);
    GL_InitPostProcSceneTexture(scene_w, scene_h);

    GL_ForceTexture(TMU_TEXTURE, TEXNUM_PP_BLOOM);
    GL_InitPostProcTexture(bloom_w, bloom_h, true);

    GL_ForceTexture(TMU_TEXTURE, TEXNUM_PP_BLUR_0);
    GL_InitPostProcTexture(bloom_w / 4, bloom_h / 4, true);

    GL_ForceTexture(TMU_TEXTURE, TEXNUM_PP_BLUR_1);
    GL_InitPostProcTexture(bloom_w / 4, bloom_h / 4, true);

    /* P1j-D1 2026-05-25 hotfix #2 — allocate the packed-RGBA8
     * scene-depth color texture.  ANGLE-portable depth source (Codex
     * Q-A2 fallback path).  Allocated unconditionally so attachment 2
     * has valid storage; cost is one extra RGBA8 buffer at scene
     * resolution (~33 MB at 4K).  Bind to TMU_AVFX_VOLFOG_DEPTH in
     * the postprocess path when volfog is active. */
    GL_ForceTexture(TMU_TEXTURE, TEXNUM_PP_DEPTH);
    GL_InitPostProcDepthPackedTexture(scene_w ? scene_w : 1, scene_w ? scene_h : 1);

    int stars_w = 0, stars_h = 0;
    GL_ForceTexture(TMU_TEXTURE, TEXNUM_PP_STARS);
    if (avfx_stars_overlay && scene_w > 0 && scene_h > 0) {
        stars_w = scene_w;
        stars_h = scene_h;
        GL_InitPostProcTexture(stars_w, stars_h, true);
    } else {
        GL_InitPostProcTexture(1, 1, true);
    }

    int star_rays_w = 0, star_rays_h = 0;
    GL_ForceTexture(TMU_TEXTURE, TEXNUM_PP_STAR_RAYS);
    if (avfx_stars_rays && scene_w > 0 && scene_h > 0) {
        star_rays_w = scene_w;
        star_rays_h = scene_h;
        GL_InitPostProcTexture(star_rays_w, star_rays_h, true);
    } else {
        GL_InitPostProcTexture(1, 1, true);
    }

    GL_BindFramebufferTracked(GL_FRAMEBUFFER, FBO_SCENE);
    qglFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, scene_w ? TEXNUM_PP_SCENE : GL_NONE, 0);
    qglFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D, bloom_w ? TEXNUM_PP_BLOOM : GL_NONE, 0);

    /* P1j-D1 2026-05-25 hotfix #2 — attach packed-RGBA8 scene data at
     * COLOR_ATTACHMENT2.  Every scene fragment shader writes RGB24
     * depth plus source-BSP receiver class in alpha via
     * `o_packed_depth`. Volfog and water consume RGB depth; the
     * tessellated-puddle resolve also consumes the class. Attachment is
     * silently unused when `glDrawBuffers` doesn't enable slot 2,
     * so non-volfog frames pay only the texture-alloc cost (no
     * shader-write cost — shaders still write, but writes go
     * nowhere when no attachment is enabled by glDrawBuffers). */
    qglFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT2, GL_TEXTURE_2D, scene_w ? TEXNUM_PP_DEPTH : GL_NONE, 0);

    /* Depth/stencil stays a renderbuffer (status quo before hotfix #2). */
    qglBindRenderbuffer(GL_RENDERBUFFER, gl_static.renderbuffer);
    qglRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, scene_w, scene_h);
    qglBindRenderbuffer(GL_RENDERBUFFER, 0);
    qglFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, scene_w ? gl_static.renderbuffer : GL_NONE);

    /* Q2PRO-X 1.4 HDR-1 — the real scene FBO is a mixed-format MRT; a single-
     * attachment RGBA16F probe passing does NOT guarantee this MRT is complete
     * on every GLES/ANGLE backend (it may report GL_FRAMEBUFFER_UNSUPPORTED).
     * HDR-4a makes the bloom attachment (COLOR_ATTACHMENT1) RGBA16F too, so the
     * MRT is now RGBA16F scene + RGBA16F bloom + RGBA8 packed-depth +
     * DEPTH24_STENCIL8 under HDR (RGBA8 scene + RGBA8 bloom in LDR) — a second
     * float attachment can newly fail completeness even when the scene-only
     * RGBA16F MRT passed, so this combined check is the gate.  If it fails while
     * HDR was requested, latch HDR off so the next rebuild reallocates the RGBA8
     * LDR scene + bloom and postprocess recovers, instead of disabling all
     * postprocess forever.  (The single-attachment RGBA16F blur FBOs below are
     * covered by the same renderability the probe verified.) */
    if (scene_w && !GL_CheckFramebufferStatus(true, "FBO_SCENE")) {
        if (GL_PostProcFloatActive()) {
            gl_config.hdr_scene_incomplete = true;
            Com_WPrintf("Scene FBO with float bloom incomplete; falling back to RGBA8 buffers.\n");
        }
        return false;
    }

    /* GLES positional draw-buffer view: output location 0 writes the existing
     * scene bloom texture through COLOR_ATTACHMENT0. The shared depth/stencil
     * keeps sky-stencil and depth tests identical to FBO_SCENE. Desktop keeps
     * using FBO_SCENE attachment 1 directly. */
    GL_BindFramebufferTracked(GL_FRAMEBUFFER, FBO_SCENE_BLOOM_VIEW);
    qglFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                            bloom_w ? TEXNUM_PP_BLOOM : GL_NONE, 0);
    qglFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT,
                               GL_RENDERBUFFER,
                               bloom_w ? gl_static.renderbuffer : GL_NONE);
    CHECK_FB(bloom_w, "FBO_SCENE_BLOOM_VIEW");

    /* TZ 2026-06-20 — star overlay target.  It shares the scene depth/stencil
     * renderbuffer so the dedicated star pass can reuse the exact sky stencil
     * mask, but keeps its color separate from TEXNUM_PP_SCENE so God Rays sample
     * a star-free source for classes with streaks disabled. */
    GL_BindFramebufferTracked(GL_FRAMEBUFFER, FBO_STARS);
    qglFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                            stars_w ? TEXNUM_PP_STARS : GL_NONE, 0);
    GLuint stars_depth_rb = (glr.render_scale_path == RS_PATH_BLIT)
                          ? glr.scale_depth_rb : gl_static.renderbuffer;
    qglFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT,
                               GL_RENDERBUFFER,
                               stars_w ? stars_depth_rb : GL_NONE);
    CHECK_FB(stars_w, "FBO_STARS");

    GL_BindFramebufferTracked(GL_FRAMEBUFFER, FBO_STAR_RAYS);
    qglFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                            star_rays_w ? TEXNUM_PP_STAR_RAYS : GL_NONE, 0);
    qglFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT,
                               GL_RENDERBUFFER,
                               star_rays_w ? stars_depth_rb : GL_NONE);
    CHECK_FB(star_rays_w, "FBO_STAR_RAYS");

    GL_BindFramebufferTracked(GL_FRAMEBUFFER, FBO_BLUR_0);
    qglFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, bloom_w ? TEXNUM_PP_BLUR_0 : GL_NONE, 0);

    CHECK_FB(bloom_w, "FBO_BLUR_0");

    GL_BindFramebufferTracked(GL_FRAMEBUFFER, FBO_BLUR_1);
    qglFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, bloom_w ? TEXNUM_PP_BLUR_1 : GL_NONE, 0);

    CHECK_FB(bloom_w, "FBO_BLUR_1");

    /* P1j-D2 F3 2026-05-26 — half-res volcloud color attachment.
     * Sized at scene × render_scale (lower bound 0.25, upper 1.0).  When
     * `glr.avfx_volclouds_post_alive` is false the texture is
     * deallocated (passed GL_NONE) and the FBO has no attachment —
     * disabled path pays nothing. */
    int vc_w = 0, vc_h = 0;
    if (glr.avfx_volclouds_post_alive && scene_w > 0 && scene_h > 0) {
        cvar_t *vc_rs = Cvar_FindVar("cl_avfx_volclouds_render_scale");
        float rs = vc_rs ? vc_rs->value : 0.5f;
        if (rs < 0.25f) rs = 0.25f;
        if (rs > 1.0f)  rs = 1.0f;
        vc_w = (int)((float)scene_w * rs + 0.5f);
        vc_h = (int)((float)scene_h * rs + 0.5f);
        if (vc_w < 1) vc_w = 1;
        if (vc_h < 1) vc_h = 1;
        GL_ForceTexture(TMU_TEXTURE, TEXNUM_PP_VOLCLOUDS);
        GL_InitPostProcTexture(vc_w, vc_h, false);
    } else {
        /* Free the texture storage when disabled so VRAM goes back. */
        GL_ForceTexture(TMU_TEXTURE, TEXNUM_PP_VOLCLOUDS);
        GL_InitPostProcTexture(0, 0, false);
    }

    GL_BindFramebufferTracked(GL_FRAMEBUFFER, FBO_VOLCLOUDS);
    qglFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, vc_w ? TEXNUM_PP_VOLCLOUDS : GL_NONE, 0);

    CHECK_FB(vc_w, "FBO_VOLCLOUDS");

    /* TZ 2026-06-19 P1b — pre-water opaque depth snapshot target.  Same RGBA8
     * scene-size storage as the packed-depth texture.  Allocated only when the
     * realistic-water depth features want it; freed (GL_NONE) otherwise so the
     * disabled path pays nothing beyond a 1x1 placeholder. */
    int wd_w = 0, wd_h = 0;
    GL_ForceTexture(TMU_TEXTURE, TEXNUM_PP_WATER_DEPTH);
    if (avfx_water_depth && scene_w > 0 && scene_h > 0) {
        wd_w = scene_w;
        wd_h = scene_h;
        GL_InitPostProcDepthPackedTexture(wd_w, wd_h);
    } else {
        GL_InitPostProcDepthPackedTexture(1, 1);
    }
    GL_BindFramebufferTracked(GL_FRAMEBUFFER, FBO_WATER_DEPTH_COPY);
    qglFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                            wd_w ? TEXNUM_PP_WATER_DEPTH : GL_NONE, 0);
    CHECK_FB(wd_w, "FBO_WATER_DEPTH_COPY");

    /* TZ 2026-06-24 (Codex architecture) — scene-color reflection snapshot (SSR),
     * world/BSP only.  HDR-format-matched to the scene so the blit from
     * TEXNUM_PP_SCENE is valid.  Allocated only when a scene-reflection cvar is on. */
    int rc_w = 0, rc_h = 0;
    GL_ForceTexture(TMU_TEXTURE, TEXNUM_PP_REFLECT_COLOR);
    if (avfx_scene_reflect && scene_w > 0 && scene_h > 0) {
        rc_w = scene_w;
        rc_h = scene_h;
        GL_InitPostProcTexture(rc_w, rc_h, GL_HDRSceneActive());
    } else {
        GL_InitPostProcTexture(1, 1, GL_HDRSceneActive());
    }
    GL_BindFramebufferTracked(GL_FRAMEBUFFER, FBO_REFLECT_COLOR);
    qglFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                            rc_w ? TEXNUM_PP_REFLECT_COLOR : GL_NONE, 0);
    CHECK_FB(rc_w, "FBO_REFLECT_COLOR");

    /* TZ 2026-06-24 (Codex architecture) — DEDICATED reflection packed-depth
     * snapshot, captured at the world/BSP boundary (no alias models).  Separate
     * from TEXNUM_PP_WATER_DEPTH so the accepted water-depth timing is untouched. */
    int rd_w = 0, rd_h = 0;
    GL_ForceTexture(TMU_TEXTURE, TEXNUM_PP_REFLECT_DEPTH);
    if ((avfx_scene_reflect || avfx_puddle_screen_body) && scene_w > 0 && scene_h > 0) {
        rd_w = scene_w;
        rd_h = scene_h;
        GL_InitPostProcDepthPackedTexture(rd_w, rd_h);
    } else {
        GL_InitPostProcDepthPackedTexture(1, 1);
    }
    GL_BindFramebufferTracked(GL_FRAMEBUFFER, FBO_REFLECT_DEPTH);
    qglFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                            rd_w ? TEXNUM_PP_REFLECT_DEPTH : GL_NONE, 0);
    CHECK_FB(rd_w, "FBO_REFLECT_DEPTH");

    /* TZ 2026-06-24 — read-only view of the LIVE packed depth at attachment 0 so
     * the reflection depth snapshot is a plain (non-disruptive) blit.  Same
     * TEXNUM_PP_DEPTH that FBO_SCENE holds at attachment 2; attaching it here too
     * is allowed and used only as a blit READ source (never drawn into). */
    GL_BindFramebufferTracked(GL_FRAMEBUFFER, FBO_DEPTH_READ);
    qglFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                            rd_w ? TEXNUM_PP_DEPTH : GL_NONE, 0);
    CHECK_FB(rd_w, "FBO_DEPTH_READ");

    /* Mirror Surfaces planar target.  Static scene and dynamic/model content are
     * deliberately separate so their user strengths cannot mute one another:
     *   att0 scene colour, att1 scene bloom,
     *   att2 model colour, att3 model bloom.
     * One shared depth/stencil renderbuffer preserves real world occlusion for
     * the model layer without a second world draw. */
    int mm_w = 0, mm_h = 0;
    const bool mm_on = glr.avfx_mirror_capture_alive;
    if (mm_on) { mm_w = scene_w; mm_h = scene_h; }
    GL_ForceTexture(TMU_TEXTURE, TEXNUM_PP_MODEL_MIRROR);
    GL_InitPostProcTexture(mm_w ? mm_w : 1, mm_h ? mm_h : 1, GL_HDRSceneActive());
    GL_ForceTexture(TMU_TEXTURE, TEXNUM_PP_MIRROR_BLOOM);
    GL_InitPostProcTexture(mm_w ? mm_w : 1, mm_h ? mm_h : 1, GL_HDRSceneActive());
    GL_ForceTexture(TMU_TEXTURE, TEXNUM_PP_MIRROR_MODEL);
    GL_InitPostProcTexture(mm_w ? mm_w : 1, mm_h ? mm_h : 1, GL_HDRSceneActive());
    GL_ForceTexture(TMU_TEXTURE, TEXNUM_PP_MIRROR_MODEL_BLOOM);
    GL_InitPostProcTexture(mm_w ? mm_w : 1, mm_h ? mm_h : 1, GL_HDRSceneActive());
    if (!gl_static.mirror_renderbuffer)
        qglGenRenderbuffers(1, &gl_static.mirror_renderbuffer);
    qglBindRenderbuffer(GL_RENDERBUFFER, gl_static.mirror_renderbuffer);
    qglRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8,
                           mm_w ? mm_w : 1, mm_h ? mm_h : 1);
    qglBindRenderbuffer(GL_RENDERBUFFER, 0);
    GL_BindFramebufferTracked(GL_FRAMEBUFFER, FBO_MODEL_MIRROR);
    qglFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                            mm_w ? TEXNUM_PP_MODEL_MIRROR : GL_NONE, 0);
    qglFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D,
                            mm_w ? TEXNUM_PP_MIRROR_BLOOM : GL_NONE, 0);
    qglFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT2, GL_TEXTURE_2D,
                            mm_w ? TEXNUM_PP_MIRROR_MODEL : GL_NONE, 0);
    qglFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT3, GL_TEXTURE_2D,
                            mm_w ? TEXNUM_PP_MIRROR_MODEL_BLOOM : GL_NONE, 0);
    qglFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER,
                               mm_w ? gl_static.mirror_renderbuffer : GL_NONE);
    CHECK_FB(mm_w, "FBO_MODEL_MIRROR");

    /* GLES-compatible view of the independent model layer.  Both FBOs share
     * one depth/stencil renderbuffer, so models retain the world occlusion
     * captured above; only their colour-output attachment indices differ. */
    GL_BindFramebufferTracked(GL_FRAMEBUFFER, FBO_MODEL_MIRROR_MODELS);
    qglFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                            mm_w ? TEXNUM_PP_MIRROR_MODEL : GL_NONE, 0);
    qglFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D,
                            mm_w ? TEXNUM_PP_MIRROR_MODEL_BLOOM : GL_NONE, 0);
    qglFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER,
                               mm_w ? gl_static.mirror_renderbuffer : GL_NONE);
    CHECK_FB(mm_w, "FBO_MODEL_MIRROR_MODELS");

    /* Same attachment-0 bloom view for the GLES mirror model layer. It shares
     * both the bloom texture and the reflected world's depth/stencil data. */
    GL_BindFramebufferTracked(GL_FRAMEBUFFER, FBO_MODEL_MIRROR_MODELS_BLOOM);
    qglFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                            mm_w ? TEXNUM_PP_MIRROR_MODEL_BLOOM : GL_NONE, 0);
    qglFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER,
                               mm_w ? gl_static.mirror_renderbuffer : GL_NONE);
    CHECK_FB(mm_w, "FBO_MODEL_MIRROR_MODELS_BLOOM");

    GL_BindFramebufferTracked(GL_FRAMEBUFFER, 0);

    return true;
}

static void gl_partshape_changed(cvar_t *self)
{
    GL_InitParticleTexture();
}

/*
===============
GL_InitImages
===============
*/
void GL_InitImages(void)
{
    gl_bilerp_chars = Cvar_Get("gl_bilerp_chars", "0", 0);
    gl_bilerp_chars->changed = gl_bilerp_chars_changed;
    gl_bilerp_pics = Cvar_Get("gl_bilerp_pics", "1", 0);
    gl_bilerp_pics->changed = gl_bilerp_pics_changed;
    gl_bilerp_skies = Cvar_Get("gl_bilerp_skies", "1", 0);
    gl_bilerp_skies->changed = gl_bilerp_skies_changed;
    gl_texturemode = Cvar_Get("gl_texturemode", "GL_LINEAR_MIPMAP_LINEAR", CVAR_ARCHIVE);
    gl_texturemode->changed = gl_texturemode_changed;
    gl_texturemode->generator = gl_texturemode_g;
    gl_texturebits = Cvar_Get("gl_texturebits", "0", CVAR_FILES);
    gl_anisotropy = Cvar_Get("gl_anisotropy", "1", 0);
    gl_anisotropy->changed = gl_anisotropy_changed;
    gl_noscrap = Cvar_Get("gl_noscrap", "0", CVAR_FILES);
    gl_round_down = Cvar_Get("gl_round_down", "0", CVAR_FILES);
    gl_picmip = Cvar_Get("gl_picmip", "0", CVAR_FILES);
    gl_downsample_skins = Cvar_Get("gl_downsample_skins", "1", CVAR_FILES);
    gl_gamma_scale_pics = Cvar_Get("gl_gamma_scale_pics", "0", CVAR_FILES);
    gl_upscale_pcx = Cvar_Get("gl_upscale_pcx", "0", CVAR_FILES);
    gl_saturation = Cvar_Get("gl_saturation", "1", CVAR_FILES);
    gl_intensity = Cvar_Get("intensity", "2", 0);
    gl_invert = Cvar_Get("gl_invert", "0", CVAR_FILES);
    gl_gamma = Cvar_Get("vid_gamma", "1", CVAR_ARCHIVE);
    /* Explicit, neutral-by-default whole-frame curve.  Do not inherit the
     * legacy vid_gamma value: existing configs own texture-domain semantics. */
    gl_display_gamma = Cvar_Get("vid_display_gamma", "1", CVAR_ARCHIVE);
    gl_partshape = Cvar_Get("gl_partshape", "0", 0);
    gl_partshape->changed = gl_partshape_changed;
    gl_cubemaps = Cvar_Get("gl_cubemaps", "0", CVAR_FILES);

    if (r_config.flags & QVF_GAMMARAMP) {
        gl_gamma->changed = gl_gamma_changed;
        gl_gamma->flags &= ~CVAR_FILES;
    } else {
        gl_gamma->flags |= CVAR_FILES;
    }

    if (gl_static.use_shaders)
        gl_intensity->flags &= ~CVAR_FILES;
    else
        gl_intensity->flags |= CVAR_FILES;

    gl_texturemode_changed(gl_texturemode);
    gl_texturebits_changed(gl_texturebits);
    gl_anisotropy_changed(gl_anisotropy);

    IMG_Init();

    IMG_GetPalette();

    // Small pickup icons also use the edge-aware scaler independently of
    // the global setting for HUD pictures.
    HQ2x_Init();

    GL_BuildIntensityTable();

    if (r_config.flags & QVF_GAMMARAMP)
        gl_gamma_changed(gl_gamma);
    else
        GL_BuildGammaTables();

    // FIXME: the name 'saturation' is misleading in this context
    colorscale = Cvar_ClampValue(gl_saturation, 0, 1);
    lightscale = !(gl_gamma->value == 1.0f && (gl_static.use_shaders || gl_intensity->value == 1.0f));

    qglGenTextures(NUM_AUTO_TEXTURES, gl_static.texnums);
    gl_static.zoom_blur_width = gl_static.zoom_blur_height = 0;
    GL_ResetCrosshairCache();
    qglGenTextures(LM_MAX_LIGHTMAPS, lm.texnums);

    if (gl_static.use_shaders) {
        qglGenRenderbuffers(1, &gl_static.renderbuffer);
        qglGenFramebuffers(FBO_COUNT, gl_static.framebuffers);
    }

    Scrap_Init();

    GL_InitDefaultTexture();
    GL_InitParticleTexture();
    GL_InitWhiteImage();
    GL_InitBeamTexture();
    GL_InitRawTexture();
    GL_InitCubemaps();

#if USE_DEBUG
    r_charset = R_RegisterFont("conchars");
#endif

    GL_ShowErrors(__func__);
}

/*
===============
GL_ShutdownImages
===============
*/
void GL_ShutdownImages(void)
{
    gl_bilerp_chars->changed = NULL;
    gl_bilerp_pics->changed = NULL;
    gl_bilerp_skies->changed = NULL;
    gl_texturemode->changed = NULL;
    gl_texturemode->generator = NULL;
    gl_anisotropy->changed = NULL;
    gl_gamma->changed = NULL;
    gl_partshape->changed = NULL;

    // delete auto textures
    qglDeleteTextures(NUM_AUTO_TEXTURES, gl_static.texnums);
    qglDeleteTextures(LM_MAX_LIGHTMAPS, lm.texnums);

    memset(gl_static.texnums, 0, sizeof(gl_static.texnums));
    memset(lm.texnums, 0, sizeof(lm.texnums));

    /* SnowGlobe atlas lives in an AUTO_TEX slot; after vid_restart/shutdown the
     * GL texture name is gone, so force a rebuild on the next fractal draw. */
    avfx_snowflake_atlas_ready = false;
    avfx_snowflake_atlas_failed = false;
    avfx_snowflake_atlas_forms = 0;
    avfx_snowflake_atlas_grid = 0;
    avfx_snowflake_atlas_tile = 0;

    // delete framebuffers
    if (gl_static.use_shaders) {
        qglDeleteFramebuffers(FBO_COUNT, gl_static.framebuffers);
        memset(gl_static.framebuffers, 0, sizeof(gl_static.framebuffers));

        qglDeleteRenderbuffers(1, &gl_static.renderbuffer);
        gl_static.renderbuffer = 0;
    }

#if USE_DEBUG
    r_charset = 0;
#endif

    scrap_dirty = false;

    IMG_FreeAll();
    IMG_Shutdown();
}
