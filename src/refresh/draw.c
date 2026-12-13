/*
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
#include "refresh/crosshair.h"
#include <float.h>

drawStatic_t draw;

// Record only the quads inside the outgoing leaf. Text uses the exact atlas
// and UVs already chosen by the menu (including custom Windows fonts).
// No framebuffer readback, GL extension, or allocation in the frame loop.
typedef struct {
    float u0,v0,u1,v1, s0,t0,s1,t1;
    uint32_t color;
    int texture, flags;
} leaf_quad_t;

#define LEAF_QUADS 8192
typedef struct {
    leaf_quad_t quad[LEAF_QUADS];
    int count;
    bool overflow;
    vrect_t rect;
    float scale;
} leaf_frame_t;

static leaf_frame_t leaves[2];
static int leaf_write;
static bool leaf_capture;
static clipRect_t leaf_clip;
static float leaf_clip_scale;

void R_BookReset(void)
{
    leaf_capture = false;
    leaves[0].count = leaves[1].count = 0;
}

void R_BookCapture(const vrect_t *page)
{
    leaf_frame_t *f = &leaves[leaf_write];
    f->count = 0;
    f->overflow = false;
    f->rect = *page;
    f->scale = draw.scale;
    leaf_capture = page->width > 0 && page->height > 0 && draw.scale > 0;
}
void R_BookEndCapture(void) { leaf_capture = false; }
void R_BookFreeze(void)
{
    leaf_capture = false;
    if (!leaves[leaf_write].count) return;
    leaf_write ^= 1;
    leaves[leaf_write].count = 0;
}

static void Leaf_Record(float x,float y,float w,float h,float s0,float t0,float s1,float t1,
                        uint32_t color,int texture,int flags)
{
    leaf_frame_t *f = &leaves[leaf_write];
    if (w <= 0 || h <= 0 || draw.scale <= 0) return;
    if (f->count == LEAF_QUADS) { f->overflow = true; return; }
    // Font code can change the logical scale, as can R_SetClipRect.
    float scale = f->scale / draw.scale;
    x *= scale; y *= scale; w *= scale; h *= scale;
    float x0 = max(x,f->rect.x), x1 = min(x+w,f->rect.x+f->rect.width);
    float y0 = max(y,f->rect.y), y1 = min(y+h,f->rect.y+f->rect.height);
    if (draw.scissor && leaf_clip_scale > 0) {
        float sc = f->scale / leaf_clip_scale;
        x0 = max(x0,leaf_clip.left*sc); x1 = min(x1,leaf_clip.right*sc);
        y0 = max(y0,leaf_clip.top*sc); y1 = min(y1,leaf_clip.bottom*sc);
    }
    if (x1 <= x0 || y1 <= y0) return;
    f->quad[f->count++] = (leaf_quad_t){
        (x0-f->rect.x)/f->rect.width, (y0-f->rect.y)/f->rect.height,
        (x1-f->rect.x)/f->rect.width, (y1-f->rect.y)/f->rect.height,
        s0+(s1-s0)*(x0-x)/w, t0+(t1-t0)*(y0-y)/h,
        s0+(s1-s0)*(x1-x)/w, t0+(t1-t0)*(y1-y)/h, color, texture, flags};
}

static inline void GL_StretchPic_(
    float x, float y, float w, float h,
    float s1, float t1, float s2, float t2,
    uint32_t color, int texnum, int flags)
{
    if (leaf_capture)
        Leaf_Record(x,y,w,h,s1,t1,s2,t2,color,texnum,flags);
    vec_t *dst_vert;
    glIndex_t *dst_indices;

    if (tess.numverts + 4 > TESS_MAX_VERTICES ||
        tess.numindices + 6 > TESS_MAX_INDICES ||
        (tess.numverts && tess.texnum[TMU_TEXTURE] != texnum))
        GL_Flush2D();

    tess.texnum[TMU_TEXTURE] = texnum;

    dst_vert = tess.vertices + tess.numverts * 5;
    Vector4Set(dst_vert,      x,     y,     s1, t1);
    Vector4Set(dst_vert +  5, x + w, y,     s2, t1);
    Vector4Set(dst_vert + 10, x + w, y + h, s2, t2);
    Vector4Set(dst_vert + 15, x,     y + h, s1, t2);

    WN32(dst_vert +  4, color);
    WN32(dst_vert +  9, color);
    WN32(dst_vert + 14, color);
    WN32(dst_vert + 19, color);

    dst_indices = tess.indices + tess.numindices;
    dst_indices[0] = tess.numverts + 0;
    dst_indices[1] = tess.numverts + 2;
    dst_indices[2] = tess.numverts + 3;
    dst_indices[3] = tess.numverts + 0;
    dst_indices[4] = tess.numverts + 1;
    dst_indices[5] = tess.numverts + 2;

    if (flags & IF_TRANSPARENT) {
        if ((flags & IF_PALETTED) && !(flags & IF_CROSSHAIR) && draw.scale == 1)
            tess.flags |= GLS_ALPHATEST_ENABLE;
        else
            tess.flags |= GLS_BLEND_BLEND;
    }

    if ((color & U32_ALPHA) != U32_ALPHA)
        tess.flags |= GLS_BLEND_BLEND;

    tess.numverts += 4;
    tess.numindices += 6;
}

// The preview camera looks down +X. Use the same materials, geometry
// and vertex alpha as the world pass, without starting a second 3D frame.
void R_DrawTrailPreview(const trail_quad_t *quads,int count,float cx,float cy,float scale)
{
    if (count<=0) return;
    // The book records axis-aligned pictures for a later page turn. The
    // animated quads belong on the live page only. Never record the 1x1
    // placeholders used to reserve vertices, or skip drawing the live page.
    bool capture=leaf_capture;
    leaf_capture=false;
    GL_TrailTexture();
    for (int i=0;i<count;i++) {
        const trail_quad_t *q=quads+i;
        float uv[4];
        GL_TrailUV(q->tile,uv);
        GL_StretchPic_(0,0,1,1,uv[0],uv[1],uv[2],uv[3],q->color.u32,TEXNUM_TRAIL,IF_TRANSPARENT);
        float *v=tess.vertices+(tess.numverts-4)*5;
        for (int j=0;j<4;j++,v+=5) {
            float k=scale*300.f/max(60.f,q->pos[j][0]);
            v[0]=cx-k*q->pos[j][1];
            v[1]=cy-k*q->pos[j][2];
        }
    }
    leaf_capture=capture;
}

// Project a piecewise curved sheet. Each strip has two 3D edge points;
// perspective changes the glyph height across a turn. The fold uses a
// central crease and two rigid faces lit at different angles.
#define LEAF_STRIPS 32
typedef struct { float along, distance, light; } leaf_edge_t;

static void Leaf_Paint(const leaf_quad_t *q, const leaf_edge_t *edge,
                       const vrect_t *r, bool horizontal_axis, bool flip, float opacity)
{
    float a = horizontal_axis ? q->v0 : q->u0, b = horizontal_axis ? q->v1 : q->u1;
    for (int i = (int)(a * LEAF_STRIPS); i < LEAF_STRIPS && i < b * LEAF_STRIPS; i++) {
        float lo = max(a, i/(float)LEAF_STRIPS), hi = min(b,(i+1)/(float)LEAF_STRIPS);
        if (hi <= lo) continue;
        float sl=q->s0, sr=q->s1, tt=q->t0, tb=q->t1;
        if (horizontal_axis) { tt += (q->t1-q->t0)*(lo-a)/(b-a); tb=q->t0+(q->t1-q->t0)*(hi-a)/(b-a); }
        else { sl += (q->s1-q->s0)*(lo-a)/(b-a); sr=q->s0+(q->s1-q->s0)*(hi-a)/(b-a); }
        color_t col = {.u32=q->color};
        col.u8[3] = Q_rint(col.u8[3]*opacity);
        GL_StretchPic_(0,0,1,1,sl,tt,sr,tb,col.u32,q->texture,q->flags);
        float *v = tess.vertices + (tess.numverts-4)*5;
        for (int j=0;j<4;j++,v+=5) {
            bool high = horizontal_axis ? j>=2 : j==1 || j==2;
            float f = (high ? hi : lo)*LEAF_STRIPS-i;
            const leaf_edge_t *e=&edge[flip ? LEAF_STRIPS-i : i];
            const leaf_edge_t *n=e+(flip ? -1 : 1);
            float distance=e->distance+(n->distance-e->distance)*f;
            float along=(e->along+(n->along-e->along)*f)*distance;
            float across = horizontal_axis ? (j==1 || j==2 ? q->u1 : q->u0) : (j>=2 ? q->v1 : q->v0);
            across=.5f+(across-.5f)*distance;
            if (flip) along=1-along;
            v[0]=r->x+r->width*(horizontal_axis ? across : along);
            v[1]=r->y+r->height*(horizontal_axis ? along : across);
            color_t shaded=col;
            float light=e->light+(n->light-e->light)*f;
            for (int c=0;c<3;c++) shaded.u8[c]=min(255,Q_rint(col.u8[c]*light));
            WN32(v+4,shaded.u32);
        }
    }
}

void R_BookTurn(const vrect_t *page,float t,int side,bool back,bool fold,uint32_t paper)
{
    const leaf_frame_t *f=&leaves[leaf_write ^ 1];
    if (!f->count || f->overflow) return;
    bool horizontal_axis=side>=3, flip=(side==2 || side==4) != back;
    leaf_edge_t edges[LEAF_STRIPS+1];
    float bend=sinf(t*(float)M_PI), along=0, z=0;
    for (int i=0;i<=LEAF_STRIPS;i++) {
        float u=(i-.5f)/LEAF_STRIPS;
        float angle=fold ? (u<.5f ? 1.f : -1.f)*t*1.565f :
                          t*1.75f + bend*(u-.25f)*1.36f;
        if (i) { along+=cosf(angle)/LEAF_STRIPS; z+=sinf(angle)/LEAF_STRIPS; }
        edges[i]=(leaf_edge_t){along,1.f/(1.f-z*.29f),
                    Q_clipf(.68f+.32f*cosf(angle)+.25f*sinf(2*angle),.44f,1.18f)};
    }
    float ratio=draw.scale/f->scale;
    vrect_t r={Q_rint(f->rect.x*ratio*(1-t)+page->x*t),Q_rint(f->rect.y*ratio*(1-t)+page->y*t),
               max(1,Q_rint(f->rect.width*ratio*(1-t)+page->width*t)),
               max(1,Q_rint(f->rect.height*ratio*(1-t)+page->height*t))};
    float opacity=min(1.f,(1-t)*5.f);
    leaf_quad_t surface={0,0,1,1,0,0,1,1,paper,TEXNUM_WHITE,0};
    vrect_t shadow=r;
    shadow.x+=Q_rint(10*bend); shadow.y+=Q_rint(14*bend);
    surface.color=MakeColor(0,0,0,Q_rint(105*bend));
    Leaf_Paint(&surface,edges,&shadow,horizontal_axis,flip,opacity);
    surface.color=paper;
    Leaf_Paint(&surface,edges,&r,horizontal_axis,flip,opacity);
    for (int i=0;i<f->count;i++) Leaf_Paint(&f->quad[i],edges,&r,horizontal_axis,flip,opacity);
}

#define GL_StretchPic(x,y,w,h,s1,t1,s2,t2,color,image) \
    GL_StretchPic_(x,y,w,h,s1,t1,s2,t2,color,(image)->texnum,(image)->flags)

static void GL_DrawVignette(float frac, color_t outer, color_t inner)
{
    static const byte indices[24] = {
        0, 5, 4, 0, 1, 5, 1, 6, 5, 1, 2, 6, 6, 2, 3, 6, 3, 7, 0, 7, 3, 0, 4, 7
    };
    vec_t *dst_vert;
    glIndex_t *dst_indices;

    if (tess.numverts + 8 > TESS_MAX_VERTICES ||
        tess.numindices + 24 > TESS_MAX_INDICES ||
        (tess.numverts && tess.texnum[TMU_TEXTURE] != TEXNUM_WHITE))
        GL_Flush2D();

    tess.texnum[TMU_TEXTURE] = TEXNUM_WHITE;

    int x = 0, y = 0;
    int w = glr.fd.width, h = glr.fd.height;
    int distance = min(w, h) * frac;

    // outer vertices
    dst_vert = tess.vertices + tess.numverts * 5;
    Vector4Set(dst_vert,      x,     y,     0, 0);
    Vector4Set(dst_vert +  5, x + w, y,     0, 0);
    Vector4Set(dst_vert + 10, x + w, y + h, 0, 0);
    Vector4Set(dst_vert + 15, x,     y + h, 0, 0);

    WN32(dst_vert +  4, outer.u32);
    WN32(dst_vert +  9, outer.u32);
    WN32(dst_vert + 14, outer.u32);
    WN32(dst_vert + 19, outer.u32);

    // inner vertices
    x += distance;
    y += distance;
    w -= distance * 2;
    h -= distance * 2;

    dst_vert += 20;
    Vector4Set(dst_vert,      x,     y,     0, 0);
    Vector4Set(dst_vert +  5, x + w, y,     0, 0);
    Vector4Set(dst_vert + 10, x + w, y + h, 0, 0);
    Vector4Set(dst_vert + 15, x,     y + h, 0, 0);

    WN32(dst_vert +  4, inner.u32);
    WN32(dst_vert +  9, inner.u32);
    WN32(dst_vert + 14, inner.u32);
    WN32(dst_vert + 19, inner.u32);

    /*
    0             1
        4     5

        7     6
    3             2
    */

    dst_indices = tess.indices + tess.numindices;
    for (int i = 0; i < 24; i++)
        dst_indices[i] = tess.numverts + indices[i];

    tess.flags |= GLS_BLEND_BLEND | GLS_SHADE_SMOOTH;

    tess.numverts += 8;
    tess.numindices += 24;
}

void GL_Blend(void)
{
    if (glr.fd.screen_blend[3]) {
        color_t color;

        color.u8[0] = glr.fd.screen_blend[0] * 255;
        color.u8[1] = glr.fd.screen_blend[1] * 255;
        color.u8[2] = glr.fd.screen_blend[2] * 255;
        color.u8[3] = glr.fd.screen_blend[3] * 255;

        GL_StretchPic_(glr.fd.x, glr.fd.y, glr.fd.width, glr.fd.height, 0, 0, 1, 1,
                       color.u32, TEXNUM_WHITE, 0);
    }

    if (glr.fd.damage_blend[3]) {
        color_t outer, inner;

        outer.u8[0] = glr.fd.damage_blend[0] * 255;
        outer.u8[1] = glr.fd.damage_blend[1] * 255;
        outer.u8[2] = glr.fd.damage_blend[2] * 255;
        outer.u8[3] = glr.fd.damage_blend[3] * 255;

        inner.u32 = outer.u32 & U32_RGB;

        if (gl_damageblend_frac->value > 0)
            GL_DrawVignette(Cvar_ClampValue(gl_damageblend_frac, 0, 0.5f), outer, inner);
        else
            GL_StretchPic_(glr.fd.x, glr.fd.y, glr.fd.width, glr.fd.height, 0, 0, 1, 1,
                           outer.u32, TEXNUM_WHITE, 0);
    }
}

void R_ClearColor(void)
{
    draw.colors[0].u32 = U32_WHITE;
    draw.colors[1].u32 = U32_WHITE;
}

void R_SetAlpha(float alpha)
{
    draw.colors[0].u8[3] =
    draw.colors[1].u8[3] = alpha * 255;
}

void R_SetColor(uint32_t color)
{
    draw.colors[0].u32 = color;
    draw.colors[1].u8[3] = draw.colors[0].u8[3];
}

uint32_t R_GetColor(void)
{
    return draw.colors[0].u32;
}

void R_SetClipRect(const clipRect_t *clip)
{
    clipRect_t rc;
    if (clip) { leaf_clip = *clip; leaf_clip_scale = draw.scale; }
    else leaf_clip_scale = 0;
    float scale;
    int px, py, pr, pb;

    GL_Flush2D();

    if (!clip) {
clear:
        if (draw.scissor) {
            qglDisable(GL_SCISSOR_TEST);
            draw.scissor = false;
        }
        return;
    }

    scale = 1 / draw.scale;

    // Q2PRO-X: clip rect is in logical (presentation-local) coordinates.
    // Translate to physical pixels by adding the presentation origin and
    // clamp against the presentation rect rather than the full window.
    if (draw.present_active) {
        px = draw.present_x;
        py = draw.present_y;
        pr = draw.present_x + draw.present_w;
        pb = draw.present_y + draw.present_h;
    } else {
        px = 0;
        py = 0;
        pr = r_config.width;
        pb = r_config.height;
    }

    rc.left   = px + clip->left   * scale;
    rc.top    = py + clip->top    * scale;
    rc.right  = px + clip->right  * scale;
    rc.bottom = py + clip->bottom * scale;

    if (rc.left < px)
        rc.left = px;
    if (rc.top < py)
        rc.top = py;
    if (rc.right > pr)
        rc.right = pr;
    if (rc.bottom > pb)
        rc.bottom = pb;
    if (rc.right < rc.left)
        goto clear;
    if (rc.bottom < rc.top)
        goto clear;

    qglEnable(GL_SCISSOR_TEST);
    qglScissor(rc.left, r_config.height - rc.bottom,
               rc.right - rc.left, rc.bottom - rc.top);
    draw.scissor = true;
}

static int get_auto_scale(void)
{
    int scale = 1;

    if (r_config.height < r_config.width) {
        if (r_config.height >= 2160)
            scale = 4;
        else if (r_config.height >= 1080)
            scale = 2;
    } else {
        if (r_config.width >= 3840)
            scale = 4;
        else if (r_config.width >= 1920)
            scale = 2;
    }

    if (vid && vid->get_dpi_scale) {
        int min_scale = vid->get_dpi_scale();
        return max(scale, min_scale);
    }

    return scale;
}

float R_ClampScale(cvar_t *var)
{
    if (!var)
        return 1.0f;

    if (var->value)
        return 1.0f / Cvar_ClampValue(var, 1.0f, 10.0f);

    return 1.0f / get_auto_scale();
}

void R_SetScale(float scale)
{
    if (draw.scale == scale)
        return;

    GL_Flush2D();

    // Q2PRO-X: ortho extents follow the active presentation rect when one
    // is set, so logical (0,0) maps to physical (present_x, present_y).
    int w = draw.present_active ? draw.present_w : r_config.width;
    int h = draw.present_active ? draw.present_h : r_config.height;

    GL_Ortho(0, Q_rint(w * scale), Q_rint(h * scale), 0, -1, 1);

    draw.scale = scale;
}

void R_SetPresentationRect(int x, int y, int w, int h)
{
    bool want_active = (w > 0 && h > 0);

    // Skip if state is unchanged.
    if (!want_active && !draw.present_active)
        return;
    if (want_active && draw.present_active &&
        draw.present_x == x && draw.present_y == y &&
        draw.present_w == w && draw.present_h == h)
        return;

    GL_Flush2D();

    if (!want_active) {
        draw.present_active = false;
        draw.present_x = 0;
        draw.present_y = 0;
        draw.present_w = r_config.width;
        draw.present_h = r_config.height;
    } else {
        draw.present_active = true;
        draw.present_x = x;
        draw.present_y = y;
        draw.present_w = w;
        draw.present_h = h;
    }

    // Re-apply current 2D viewport+ortho through the new presentation rect.
    // Drop any cached scale so R_SetScale recomputes.
    float prev = draw.scale > 0 ? draw.scale : 1.0f;
    draw.scale = 0;
    GL_Setup2D();
    R_SetScale(prev);
}

void R_GetPresentationRect(int *x, int *y, int *w, int *h)
{
    if (x) *x = draw.present_active ? draw.present_x : 0;
    if (y) *y = draw.present_active ? draw.present_y : 0;
    if (w) *w = draw.present_active ? draw.present_w : r_config.width;
    if (h) *h = draw.present_active ? draw.present_h : r_config.height;
}

static const crosshair_mask_t *active_crosshair_mask;
static float crosshair_dx, crosshair_dy;
void R_SetCrosshairMotion(float x, float y)
{
    crosshair_dx=x; crosshair_dy=y;
}
static void draw_masked_crosshair(float x, float y, float w, float h, GLuint normal, GLuint inverse, uint32_t color);

void R_SetCrosshairMask(const crosshair_mask_t *mask)
{
    static crosshair_mask_t saved;
    if (mask) saved=*mask;
    active_crosshair_mask = mask ? &saved : NULL;
}

void R_DrawStretchPic(int x, int y, int w, int h, qhandle_t pic)
{
    const image_t *image = IMG_ForHandle(pic);

    if (active_crosshair_mask && image->crosshair) {
        draw_masked_crosshair(x+crosshair_dx, y+crosshair_dy, w, h, image->texnum, image->crosshair->inverse, draw.colors[0].u32);
        return;
    }
    GL_StretchPic(x+crosshair_dx, y+crosshair_dy, w, h, image->sl, image->tl, image->sh, image->th,
                  draw.colors[0].u32, image);
}

/* Q2PRO-X 2026-04-26: arbitrary atlas sub-rect draw for the menu Jost
 * font renderer.  s1/t1/s2/t2 are normalized UVs into the atlas; the
 * caller computes them from the glyph metrics table.  Tint comes from
 * `draw.colors[0]` (i.e. the active R_SetColor) so caller-side color
 * (UI_ALTCOLOR-equivalent, disabled gray, etc.) routes through the
 * existing 2D batch state without per-glyph state churn.
 *
 * Float x/y/w/h: per-glyph independent rounding to integer logical
 * pixels was visibly desynchronizing baselines (e.g. "TD" in
 * "OpenTDM" sat one logical pixel higher than the surrounding
 * lowercase).  GL_StretchPic_ takes floats internally so we just
 * forward them — caller is responsible for any baseline-snapping. */
void R_DrawStretchPicUV(float x, float y, float w, float h,
                        float s1, float t1, float s2, float t2,
                        qhandle_t pic)
{
    const image_t *image = IMG_ForHandle(pic);

    GL_StretchPic(x, y, w, h, s1, t1, s2, t2, draw.colors[0].u32, image);
}

// Bold, tabular HUD numerals. Coordinates are fractions of the cap height.
// Bake the distance contours once, then use the same filtered path for the
// digits, the two status marks and the pickup illustrations.
static float arena_box(float x, float y, float l, float t, float r, float b, float radius)
{
    float dx = fabsf(x - (l+r)*.5f) - .5f*(r-l) + radius;
    float dy = fabsf(y - (t+b)*.5f) - .5f*(b-t) + radius;
    return hypotf(max(dx,0), max(dy,0)) + min(max(dx,dy),0) - radius;
}

static float arena_digit(int g, float x, float y)
{
    float outer = arena_box(x,y,0,0,1,1,.28f);
    float upper = arena_box(x,y,.23f,.18f,.77f,.41f,.085f);
    float lower = arena_box(x,y,.23f,.59f,.77f,.82f,.085f);
    float d, a, b;
    switch (g) {
    case 0: return max(outer,-arena_box(x,y,.24f,.20f,.76f,.80f,.12f));
    case 1:
        return min(arena_box(x,y,.42f,0,.68f,1,.025f),
                   max(arena_box(x,y,.12f,0,.47f,.36f,.023f),fabsf(y+.52f*x-.32f)-.104f));
    case 2:
    case 3:
    case 5:
        if (g==5) y=1-y;
        // Open bowls with square terminals, joined along the centre bar.
        a = max(arena_box(x,y,0,0,1,.595f,.236f), -arena_box(x,y,.23f,.18f,.77f,.41f,.085f));
        a = max(a,-arena_box(x,y,-.1f,.30f,.50f,.49f,0));
        if (g==3) {
            b = max(arena_box(x,y,0,.41f,1,1,.236f),-lower);
            b = max(b,-arena_box(x,y,-.1f,.50f,.5f,.70f,0));
            return max(min(a,b), -arena_box(x,y,-.1f,.28f,.27f,.72f,0));
        }
        b = max(arena_box(x,y,0,.41f,1,1,.21f),
                -arena_box(x,y,.236f,.596f,1.15f,.84f,.06f));
        b = max(b,x-.75f);
        return min(min(a,b),arena_box(x,y,0,.806f,1,1,.018f));
    case 4:
        d = max(arena_box(x,y,0,0,.65f,.7f,0),fabsf(.91f*x+.67f*y-.50f)-.116f);
        return min(d,min(arena_box(x,y,0,.57f,1,.77f,.02f),arena_box(x,y,.61f,0,.854f,1,.018f)));
    case 6: case 9:
        if (g==9) { x=1-x; y=1-y; }
        d = max(outer, -arena_box(x,y,.24f,.19f,1.16f,.405f,.068f));
        d = min(d,arena_box(x,y,.63f,.12f,.963f,.266f,.065f));
        return max(d,-arena_box(x,y,.235f,.585f,.765f,.81f,.08f));
    case 7:
        d = max(arena_box(x,y,.1f,.12f,1,1,.01f),fabsf(x+.61f*y-.964f)-.138f);
        return min(d,arena_box(x,y,0,0,1,.201f,.018f));
    case 8:
        d = min(arena_box(x,y,.035f,0,.965f,.59f,.245f),arena_box(x,y,0,.406f,1,1,.244f));
        return max(d,-min(upper,lower));
    case 10: return arena_box(x,y,.12f,.405f,.88f,.595f,.04f);
    case 11: // infinite ammunition
        x = fabsf(x-.5f);
        return fabsf(hypotf(x-.234f, (y-.5f)*.86f)-.181f)-.066f;
    case 12: // health
        return min(arena_box(x,y,0,.324f,1,.676f,.042f),arena_box(x,y,.324f,0,.676f,1,.042f));
    case 13: // armour
        x = fabsf(x-.5f);
        d = max(max(x-.46f, .29f*x-y), y+.85f*x-1);
        return max(d, -max(max(x-.298f, .29f*x+.19f-y), y+.85f*x-.777f));
    case 15: // hand grenade
        a = fabsf(hypotf(x-.60f,y-.149f)-.104f)-.04f;
        b = arena_box(x,y,.324f,.155f,.568f,.35f,.036f);
        d = arena_box(x,y,.149f,.273f,.851f,.994f,.249f);
        d = max(d, -arena_box(x,y,.16f,.46f,.84f,.53f,.028f));
        d = max(d, -arena_box(x,y,.16f,.70f,.84f,.77f,.028f));
        return min(min(a,b),d);
    default: // starting energy weapon
        a = max(max(y-.57f,.07f-y),max(.04f-x-.93f*(y-.57f),x+.62f*y-.8f));
        b = max(max(.43f-y,y-.95f),max(.44f-x+.62f*(.43f-y),x+.93f*y-1.32f));
        return min(a,b);
    }
}

qhandle_t R_ArenaMarks(void)
{
    const char *name = "hud/arena-marks";
    qhandle_t cached = IMG_FindPickupIcon(name);
    if (cached) return cached;
    enum { CELL = 96, WIDTH = 8*CELL, HEIGHT = 2*CELL };
    byte *data = Z_Mallocz(WIDTH * HEIGHT * 4);
    for (int g = 0; g < 16; g++) {
        for (int j = 0; j < CELL; j++) for (int i = 0; i < CELL; i++) {
            byte *p = data + 4*((j + g/8*CELL)*WIDTH + i + g%8*CELL);
            float d = arena_digit(g,(i-7.5f)/80,(j-7.5f)/80);
            p[0] = p[1] = p[2] = 255;
            p[3] = Q_rint(Q_clipf(.5f - d*80,0,1)*255);
        }
    }
    GL_Flush2D();
    cached = IMG_CreatePickupIcon(name,data,WIDTH,HEIGHT);
    Z_Free(data);
    return cached;
}

void R_DrawArenaIcon(qhandle_t pic, int glyph, float x, float y, float w, float h)
{
    if (!pic || w <= 0 || h <= 0) return;
    const image_t *image = IMG_ForHandle(pic);
    float s=0, t=0, u=1, v=1;
    if (glyph >= 0) {
        s = (glyph%8 + 0.5f/96)/8;
        t = (glyph/8 + 0.5f/96)/2;
        u = s + 95.f/768;
        v = t + 95.f/192;
    }
    GL_StretchPic_(x,y,w,h,s,t,u,v,draw.colors[0].u32,
                   image->icon_smooth[glyph == -2] ? image->icon_smooth[glyph == -2] : image->texnum,
                   IF_TRANSPARENT);
}

void R_DrawKeepAspectPic(int x, int y, int w, int h, qhandle_t pic)
{
    const image_t *image = IMG_ForHandle(pic);

    if (image->flags & IF_SCRAP) {
        R_DrawStretchPic(x, y, w, h, pic);
        return;
    }

    float scale_w = w;
    float scale_h = h * image->aspect;
    float scale = max(scale_w, scale_h);

    float s = (1.0f - scale_w / scale) * 0.5f;
    float t = (1.0f - scale_h / scale) * 0.5f;

    GL_StretchPic(x, y, w, h, s, t, 1.0f - s, 1.0f - t, draw.colors[0].u32, image);
}

void R_DrawPic(int x, int y, qhandle_t pic)
{
    const image_t *image = IMG_ForHandle(pic);

    GL_StretchPic(x, y, image->width, image->height,
                  image->sl, image->tl, image->sh, image->th, draw.colors[0].u32, image);
}

void R_DrawStretchRaw(int x, int y, int w, int h)
{
    GL_StretchPic_(x, y, w, h, 0, 0, 1, 1, U32_WHITE, TEXNUM_RAW, 0);
}

void R_UpdateRawPic(int pic_w, int pic_h, const uint32_t *pic)
{
    GL_ForceTexture(TMU_TEXTURE, TEXNUM_RAW);
    qglTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, pic_w, pic_h, 0, GL_RGBA, GL_UNSIGNED_BYTE, pic);
}

#define DIV64 (1.0f / 64.0f)

void R_TileClear(int x, int y, int w, int h, qhandle_t pic)
{
    GL_StretchPic(x, y, w, h, x * DIV64, y * DIV64,
                  (x + w) * DIV64, (y + h) * DIV64, U32_WHITE, IMG_ForHandle(pic));
}

void R_DrawFill8(int x, int y, int w, int h, int c)
{
    if (!w || !h)
        return;
    GL_StretchPic_(x, y, w, h, 0, 0, 1, 1, d_8to24table[c & 0xff], TEXNUM_WHITE, 0);
}

void R_DrawFill32(int x, int y, int w, int h, uint32_t color)
{
    if (!w || !h)
        return;
    GL_StretchPic_(x, y, w, h, 0, 0, 1, 1, color, TEXNUM_WHITE, 0);
}

// Signed distances to the visible strokes, in unscaled design coordinates.
// The same contour supplies both the ink and its outward black outline.
static float reticle_box(float x, float y, float half_w, float half_h)
{
    x = fabsf(x) - half_w;
    y = fabsf(y) - half_h;
    return min(x,y) > 0 ? sqrtf(x*x + y*y) : max(x,y);
}

static float reticle_stroke_distance(const crosshair_design_t *d, float x, float y, float radius)
{
    float dist = FLT_MAX;
    if (d->ring) {
        float outer = d->ring + .5f, inner = outer - d->thickness;
        dist = radius - outer;
        if (inner > 0) dist = max(dist, inner - radius);
    }
    if (d->arms == ARMS_NONE || !d->length) return dist;
    float len = d->length * .5f, width = d->thickness * .5f;
    float mid = d->gap + .5f + len;
    float ax = fabsf(x), ay = fabsf(y);
    if (d->arms == ARMS_CORNERS) {
        width = min(width, len);
        float edge = mid + len - width;
        dist = min(dist, reticle_box(ax - mid, ay - edge, len, width));
        return min(dist, reticle_box(ax - edge, ay - mid, width, len));
    }
    dist = min(dist, reticle_box(ax - mid, y, len, width));
    if (d->arms != ARMS_HORIZONTAL)
        dist = min(dist, reticle_box(x, (d->arms == ARMS_T ? y : ay) - mid, width, len));
    return dist;
}

typedef struct {
    crosshair_design_t design;
    int pixels;
    bool has_inverse;
} reticle_cache_t;
static reticle_cache_t reticles[CROSSHAIR_TEXTURES];
static unsigned next_reticle;

void GL_ResetCrosshairCache(void)
{
    memset(reticles, 0, sizeof(reticles));
    next_reticle = 0;
}

static void upload_reticle(int slot, const crosshair_design_t *d, int pixels, int extent)
{
    // Power-of-two textures also work on the legacy GL path. Coverage is measured
    // across a screen pixel, independently of the texture's power-of-two padding.
    int size = min((int)Q_npot32(max(4, pixels)), gl_config.max_texture_size);
    float step = (float)extent / size;
    float density = (float)pixels / extent;
    // Both edges of a hairline can cross the same screen pixel.
    float stroke_limit = d->thickness < 1.f ? min(1.f, d->thickness * density) : 1.f;
    uint32_t *rgba = Z_Malloc(size * size * sizeof(*rgba));
    for (int j = 0; j < size; j++) {
        float y = (j + .5f - size * .5f) * step;
        for (int i = 0; i < size; i++) {
            float x = (i + .5f - size * .5f) * step;
            float radius = d->ring || d->dot ? sqrtf(x*x + y*y) : 0.f;
            float distance = reticle_stroke_distance(d, x, y, radius);
            float ink = Q_clipf(.5f - distance * density, 0, stroke_limit);
            if (d->dot) {
                float dot_distance = radius - d->dot * .5f;
                distance = min(distance, dot_distance);
                ink = max(ink, Q_clipf(.5f - dot_distance * density, 0, 1));
            }
            float cover = d->outline ? Q_clipf(.5f + (d->outline - distance) * density, 0, 1) : ink;
            // Straight alpha: tint the white ink while keeping the outline black.
            int shade = cover > 0 ? Q_rint(255 * ink / cover) : (d->outline ? 0 : 255);
            rgba[j*size+i] = MakeColor(shade, shade, shade, Q_rint(255 * cover));
        }
    }
    GL_Flush2D();
    if (active_crosshair_mask)
        GL_UploadInverseReticle(TEXNUM_CROSSHAIR_INVERT(slot), (byte *)rgba, size, size, NULL, false);
    GL_ForceTexture(TMU_TEXTURE, TEXNUM_CROSSHAIR(slot));
    qglTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, size, size, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    Z_Free(rgba);
    qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    if (gl_config.caps & QGL_CAP_TEXTURE_CLAMP_TO_EDGE) {
        qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }
}

void R_DrawCrosshairDesign(const crosshair_design_t *d, int x, int y, float scale, uint32_t color)
{
    if (!(draw.scale > 0 && scale > 0) || !(color & U32_ALPHA) ||
        (!d->dot && !d->ring && (d->arms == ARMS_NONE || !d->length))) return;
    int extent = 2 * CH_DesignReach(d) + 3;
    float width = extent * scale;
    int pixels = Q_clip(Q_rint(width / draw.scale), 1, min(1024, gl_config.max_texture_size));
    int slot;
    for (slot = 0; slot < CROSSHAIR_TEXTURES; slot++)
        if (reticles[slot].pixels == pixels && !memcmp(&reticles[slot].design, d, sizeof(*d))) break;
    if (slot == CROSSHAIR_TEXTURES || (active_crosshair_mask && !reticles[slot].has_inverse)) {
        if (slot == CROSSHAIR_TEXTURES)
            slot = next_reticle++ % CROSSHAIR_TEXTURES;
        upload_reticle(slot, d, pixels, extent);
        reticles[slot] = (reticle_cache_t){ *d, pixels, active_crosshair_mask != NULL };
    }
    // Keep a fine dot centered on a physical pixel even at fractional HUD scales.
    float cx = (floorf(x / draw.scale) + .5f) * draw.scale;
    float cy = (floorf(y / draw.scale) + .5f) * draw.scale;
    cx+=crosshair_dx; cy+=crosshair_dy;
    if (active_crosshair_mask) {
        draw_masked_crosshair(cx-width*.5f, cy-width*.5f, width, width, TEXNUM_CROSSHAIR(slot), TEXNUM_CROSSHAIR_INVERT(slot), color);
        return;
    }
    GL_StretchPic_(cx-width*.5f, cy-width*.5f, width, width, 0, 0, 1, 1,
                   color, TEXNUM_CROSSHAIR(slot), IF_TRANSPARENT);
}

#include "crosshair_target_draw.inc"

void R_DrawCheckMark(float x, float y, float size, uint32_t color)
{
    if (!(size > 0) || !(draw.scale > 0))
        return;

    // Match R_SetScale's rounded ortho extents, including a presentation rect.
    // Drawing logical-pixel stair steps and then scaling them magnifies aliasing.
    int width = draw.present_active ? draw.present_w : r_config.width;
    int height = draw.present_active ? draw.present_h : r_config.height;
    int logical_w = Q_rint(width * draw.scale);
    int logical_h = Q_rint(height * draw.scale);
    if (logical_w <= 0 || logical_h <= 0)
        return;
    float sx = (float)width / logical_w, sy = (float)height / logical_h;
    float p[3][2] = {
        {(x + size * .24f) * sx, (y + size * .51f) * sy},
        {(x + size * .43f) * sx, (y + size * .70f) * sy},
        {(x + size * .78f) * sx, (y + size * .28f) * sy}
    };
    float dx[2], dy[2], inv_length[2];
    for (int i = 0; i < 2; i++) {
        dx[i] = p[i + 1][0] - p[i][0];
        dy[i] = p[i + 1][1] - p[i][1];
        inv_length[i] = 1.0f / (dx[i] * dx[i] + dy[i] * dy[i]);
    }
    float radius = max(.65f, size * .055f * min(sx, sy));
    int left = max(0, (int)floorf(p[0][0] - radius - 1));
    int right = min(width, (int)ceilf(p[2][0] + radius + 1));
    int top = max(0, (int)floorf(p[2][1] - radius - 1));
    int bottom = min(height, (int)ceilf(p[1][1] + radius + 1));
    color_t tint = {.u32 = color};
    int alpha = tint.u8[3];
    if (!alpha)
        return;

    // Union of two round-ended strokes, with a one-screen-pixel coverage edge.
    // Emit each pixel once so the join never darkens under translucent UI.
    for (int py = top; py < bottom; py++) {
        for (int px = left; px < right; px++) {
            float distance2 = FLT_MAX;
            for (int i = 0; i < 2; i++) {
                float vx = px + .5f - p[i][0], vy = py + .5f - p[i][1];
                float t = Q_clipf((vx * dx[i] + vy * dy[i]) * inv_length[i], 0, 1);
                vx -= t * dx[i];
                vy -= t * dy[i];
                distance2 = min(distance2, vx * vx + vy * vy);
            }
            float coverage = Q_clipf(radius + .5f - sqrtf(distance2), 0, 1);
            tint.u8[3] = (int)(alpha * coverage + .5f);
            if (!tint.u8[3])
                continue;
            GL_StretchPic_(px / sx, py / sy, 1 / sx, 1 / sy,
                           0, 0, 1, 1, tint.u32, TEXNUM_WHITE, 0);
        }
    }
}

void R_ClearFramebufferBlack(void)
{
    // Flush any pending 2D batch so previous draws do not bleed past the
    // clear. They are immediately wiped anyway — that is the whole
    // point — but leaving the batch in-flight would confuse state
    // tracking for the next draw.
    GL_Flush2D();

    // The clear must hit the entire framebuffer, not just a scissor
    // sub-rect. GL_Setup2D() disables scissor when it (re)applies the
    // 2D viewport, but we defensively clear it here too — if a future
    // caller ever invokes this helper without having routed through
    // GL_Setup2D() first, the clear still zeros the whole framebuffer.
    if (draw.scissor) {
        qglDisable(GL_SCISSOR_TEST);
        draw.scissor = false;
    }

    // Temporarily force the GL clear color to literal zero, issue the
    // clear, then restore the engine's normal clear color state
    // (`gl_static.clearcolor`, maintained by `gl_clearcolor_changed`
    // in main.c — same canonical value used everywhere else in the
    // refresh that touches `qglClearColor`). Per ChatGPT Round 4
    // review: the original Round 4c implementation left the clear
    // color in a forced-black state after this helper returned,
    // which leaked the override into any later `glClear` path that
    // inherits the current GL clear color. This helper is now
    // side-effect free as far as clear-color state is concerned.
    qglClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    qglClear(GL_COLOR_BUFFER_BIT);
    qglClearColor(Vector4Unpack(gl_static.clearcolor));
}

static inline void draw_char(int x, int y, int flags, int c, const image_t *image)
{
    float s, t;

    if ((c & 127) == 32)
        return;

    if (flags & UI_ALTCOLOR)
        c |= 0x80;

    if (flags & UI_XORCOLOR)
        c ^= 0x80;

    s = (c & 15) * 0.0625f;
    t = (c >> 4) * 0.0625f;

    if (flags & UI_DROPSHADOW && c != 0x83) {
        uint32_t black = draw.colors[0].u32 & U32_ALPHA;

        GL_StretchPic(x + 1, y + 1, CONCHAR_WIDTH, CONCHAR_HEIGHT, s, t,
                      s + 0.0625f, t + 0.0625f, black, image);

        if (gl_fontshadow->integer > 1)
            GL_StretchPic(x + 2, y + 2, CONCHAR_WIDTH, CONCHAR_HEIGHT, s, t,
                          s + 0.0625f, t + 0.0625f, black, image);
    }

    /* Explicit tint also applies to the upper atlas half (Cyrillic).
     * Keep the glyph index and shadows; only ignore its legacy color bank. */
    GL_StretchPic(x, y, CONCHAR_WIDTH, CONCHAR_HEIGHT, s, t,
                  s + 0.0625f, t + 0.0625f,
                  draw.colors[(flags & UI_IGNORECOLOR) ? 0 : c >> 7].u32, image);
}

void R_DrawChar(int x, int y, int flags, int c, qhandle_t font)
{
    if (gl_fontshadow->integer > 0)
        flags |= UI_DROPSHADOW;

    draw_char(x, y, flags, c & 255, IMG_ForHandle(font));
}

// Q2PRO-X cvar browser: render one glyph cell from a 16x16 atlas at arbitrary
// output w/h. No dropshadow, no alt/xor-color flags — browser owns its own
// visual language and drives colors via the base palette index.
void R_DrawCharStretch(int x, int y, int w, int h, int flags, int c, qhandle_t font)
{
    const image_t *image = IMG_ForHandle(font);
    float s, t;

    c &= 255;
    if ((c & 127) == 32)
        return;

    s = (c & 15) * 0.0625f;
    t = (c >> 4) * 0.0625f;

    GL_StretchPic(x, y, w, h, s, t,
                  s + 0.0625f, t + 0.0625f, draw.colors[c >> 7].u32, image);
}

int R_DrawString(int x, int y, int flags, size_t maxlen, const char *s, qhandle_t font)
{
    const image_t *image = IMG_ForHandle(font);

    if (gl_fontshadow->integer > 0)
        flags |= UI_DROPSHADOW;

    while (maxlen-- && *s) {
        byte c = *s++;
        draw_char(x, y, flags, c, image);
        x += CONCHAR_WIDTH;
    }

    return x;
}

/* ------------------------------------------------------------------------- */
/* Q2PRO-X 1.5 startup-intro modern-main-menu compositor.                    */

typedef struct {
    GLuint program;
    GLuint vao;
    GLint loc_logo_tex;
    GLint loc_viewport;
    GLint loc_logo_rect;
    GLint loc_logo_uv;
    GLint loc_meta;
    GLint loc_output;
    GLint loc_control;
    GLint loc_logo_color, loc_bloom_color, loc_lightning_color;
    GLint loc_echo_bound;
    GLint loc_echo_scene;
    GLint loc_echo_meta;
    GLint loc_echo_tint;
    GLint loc_echo_glyphs;
    GLint loc_echo_uvs;
    bool failed;
    unsigned draw_calls_last;
    unsigned echo_draw_calls_last;
} startup_intro_menu_gl_t;

static startup_intro_menu_gl_t s_startup_intro_menu;

static const char startup_intro_menu_vs_[] =
    "out vec2 v_uv;\n"
    "uniform vec4 u_meta;\n"
    "uniform vec4 u_echo_bound;\n"
    "void main() {\n"
    "  vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));\n"
    "  v_uv = p;\n"
    "  gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);\n"
    "}\n";

static const char startup_intro_menu_fs_[] =
    "precision highp float;\n"
    "precision highp int;\n"
    "in vec2 v_uv;\n"
    "layout(location=0) out vec4 o_color;\n"
    "uniform sampler2D u_logo_tex;\n"
    "uniform vec4 u_viewport;\n"   /* x/y are logical aspect hints, z/w physical viewport */
    "uniform vec4 u_logo_rect;\n"  /* normalized top-left x/y/w/h */
    "uniform vec4 u_logo_uv;\n"    /* image atlas sl/tl/sh/th */
    "uniform vec4 u_meta;\n"       /* time, seed, stage, tail seconds (-1 while audio plays) */
    "uniform vec4 u_output;\n"     /* paper-white, true-HDR, presentation gain, track duration */
    "uniform vec4 u_control;\n"    /* real Intro scene, persistent light, persistent lightning */
    "uniform vec4 u_logo_color;\n" /* alpha enables the custom palette */
    "uniform vec3 u_bloom_color;\n"
    "uniform vec3 u_lightning_color;\n"
    "vec3 menu_tint_(vec3 original, vec3 chosen) {\n"
    "  return u_logo_color.a > 0.5 ? chosen * max(original.r,max(original.g,original.b)) : original;\n"
    "}\n"
    /* Text-echo stage (4).  bound = the normalized quad this pass may paint
     * in, scene = alpha gain / blur-like spread / spark gain / crawl gain,
     * echo_meta = glyph count, echo seconds, echo seed, glyph height. */
    "uniform vec4 u_echo_bound;\n"
    "uniform vec4 u_echo_scene;\n"
    "uniform vec4 u_echo_meta;\n"
    "uniform vec4 u_echo_tint;\n" /* animated RGB, whole-frame light */
    "#define Q2PX_ECHO_MAX_GLYPHS 24\n"
    "uniform vec4 u_echo_glyphs[Q2PX_ECHO_MAX_GLYPHS];\n"
    "uniform vec4 u_echo_uvs[Q2PX_ECHO_MAX_GLYPHS];\n"
    "const float PI = 3.14159265358979323846;\n"
    "float hash11(float x) { return fract(sin(x * 91.3458 + 17.123) * 47453.5453); }\n"
    "vec3 palette(float h) {\n"
    "  return 0.56 + 0.44 * cos(6.2831853 * (vec3(0.02,0.35,0.68) + h));\n"
    "}\n"
    "vec4 finish_color(vec3 rgb, float a) {\n"
    "  if (u_meta.z != 4.0 && u_control.w > 0.5) {\n"
    "    float bottom=u_logo_rect.y+u_logo_rect.w+4.0/max(u_viewport.y,1.0);\n"
    "    a*=1.0-smoothstep(bottom-8.0/max(u_viewport.y,1.0),bottom,1.0-v_uv.y);\n"
    "  }\n"
    "  rgb = clamp(rgb, vec3(0.0), vec3(1.0));\n"
    "  if (u_output.y > 0.5) rgb = pow(rgb, vec3(2.2)) * u_output.x;\n"
    "  return vec4(rgb, clamp(a, 0.0, 1.0));\n"
    "}\n"
    "float logo_mask(vec2 q) {\n"
    "  if (q.x < 0.0 || q.y < 0.0 || q.x > 1.0 || q.y > 1.0) return 0.0;\n"
    "  vec2 tc = mix(u_logo_uv.xy, u_logo_uv.zw, q);\n"
    "  vec4 s = texture(u_logo_tex, tc);\n"
    "  float lum = dot(s.rgb, vec3(0.2126,0.7152,0.0722));\n"
    "  return s.a * (0.30 + 0.70*lum);\n"
    "}\n"
    "float logo_letter_mask(vec2 q) {\n"
    "  if (q.x < 0.0 || q.y < 0.0 || q.x > 1.0 || q.y > 1.0) return 0.0;\n"
    "  vec2 tc=mix(u_logo_uv.xy,u_logo_uv.zw,q); vec4 s=texture(u_logo_tex,tc);\n"
    "  float lum=dot(s.rgb,vec3(0.2126,0.7152,0.0722));\n"
    "  return s.a*smoothstep(0.48,0.25,lum);\n"
    "}\n"
    "float intro_logo_pulse_(float t, float seed) {\n"
    "  float slow = 0.5 + 0.5*sin(t*1.54 + 0.30*sin(t*0.39 + seed*PI));\n"
    "  float shimmer = 0.5 + 0.5*sin(t*3.07 + seed*7.0);\n"
    "  return smoothstep(0.0,1.0,clamp(slow*0.84 + shimmer*0.16,0.0,1.0));\n"
    "}\n"
    "float intro_logo_lightfield_(vec2 p, vec2 lc, float aspect, float pulse) {\n"
    "  vec2 d = p-lc; d.x *= aspect;\n"
    "  float radius = mix(0.16,0.34,pulse);\n"
    "  float radial = exp(-dot(d,d)/max(radius*radius,0.0001));\n"
    "  float down = exp(-abs(d.x)/mix(0.15,0.30,pulse))\n"
    "             * exp(-max(d.y,0.0)/mix(0.42,0.76,pulse))\n"
    "             * smoothstep(-0.10,0.10,d.y);\n"
    "  return clamp(radial + down*0.62,0.0,1.45);\n"
    "}\n"
    "float intro_menu_cast_shadow_(vec2 p, vec2 lc, float aspect, float t) {\n"
    "  vec2 d = p-lc; d.x *= aspect;\n"
    "  float ang = atan(d.x,max(d.y,0.025));\n"
    "  float bands = 0.5 + 0.5*sin(ang*11.0 + t*0.46 + sin(t*0.21)*1.7);\n"
    "  float cast_mask = smoothstep(0.02,0.20,d.y) * exp(-abs(d.x)*2.8)\n"
    "             * exp(-max(d.y,0.0)*1.25);\n"
    "  return cast_mask * smoothstep(0.68,0.94,bands) * 0.24;\n"
    "}\n"
    "float intro_firework_continuous_(vec2 d, float age, float h, float t) {\n"
    "  float r = length(d);\n"
    "  float radius = age*(0.12 + 0.07*hash11(h*19.0+3.0));\n"
    "  float aa = max(fwidth(r),0.00055);\n"
    "  float width = 0.0028 + age*0.0062 + aa*1.35;\n"
    "  float ring = exp(-pow((r-radius)/width,2.0));\n"
    "  float ang = atan(d.y,d.x);\n"
    "  float rays = 11.0 + floor(hash11(h*8.3+5.0)*7.0);\n"
    "  float spokes = pow(0.5+0.5*cos(ang*rays+h*12.0),7.0);\n"
    "  float fade = smoothstep(0.0,0.045,age)*(1.0-smoothstep(0.86,1.0,age));\n"
    "  float twinkle = 0.86 + 0.14*sin(t*5.2 + ang*rays*0.43 + h*9.0);\n"
    "  return ring*(0.26+0.74*spokes)*fade*twinkle;\n"
    "}\n"
    "float intro_smooth_integral_(float u) {\n"
    "  u=clamp(u,0.0,1.0);\n"
    "  return u*u*u*(1.0-0.5*u);\n"
    "}\n"
    "float intro_firework_clock_(float t,float duration) {\n"
    "  float peak=max(5.001,min(duration*0.72,duration-9.0));\n"
    "  float taper_start=max(peak,duration-9.0);\n"
    "  float stop_t=max(taper_start+0.001,duration-3.0);\n"
    "  float clock=0.10*min(t,5.0);\n"
    "  float ramp_span=max(peak-5.0,0.001);\n"
    "  float ramp_t=clamp(t-5.0,0.0,ramp_span);\n"
    "  clock+=0.10*ramp_t+0.25*ramp_span\n"
    "         *intro_smooth_integral_(ramp_t/ramp_span);\n"
    "  float plateau_t=clamp(t-peak,0.0,max(taper_start-peak,0.0));\n"
    "  clock+=0.35*plateau_t;\n"
    "  float taper_span=max(stop_t-taper_start,0.001);\n"
    "  float taper_t=clamp(t-taper_start,0.0,taper_span);\n"
    "  clock+=0.35*taper_t-0.21*taper_span\n"
    "         *intro_smooth_integral_(taper_t/taper_span);\n"
    "  return clock;\n"
    "}\n"
    "float intro_firework_event_phase_(float clock,float phase,float stop_age) {\n"
    "  return fract(clock+phase)+stop_age*0.14;\n"
    "}\n"
    "float intro_firework_lane_center_(float lane,float jitter,float aspect) {\n"
    "  float margin=0.035+0.19/max(aspect,0.25);\n"
    "  float lane_width=(1.0-2.0*margin)/24.0;\n"
    "  float x=lane+jitter*lane_width*0.34;\n"
    "  return mix(margin,1.0-margin,clamp(x,0.0,1.0));\n"
    "}\n"
    "float intro_fireworks_gain_(float t,float duration) {\n"
    "  float peak=max(5.001,min(duration*0.72,duration-9.0));\n"
    "  return step(5.0,t)*smoothstep(5.0,peak,min(t,peak));\n"
    "}\n"
    "float intro_fireworks_end_gain_(float t,float duration) {\n"
    "  return 1.0-smoothstep(duration-9.0,duration-3.0,t);\n"
    "}\n"
    "float intro_lightning_gain_(float t,float duration) {\n"
    "  float climax=max(6.0,duration*0.5);\n"
    "  return step(5.0,t)*smoothstep(5.0,climax,t);\n"
    "}\n"
    "float intro_logo_main_gain_(float t,float duration,float tail_age) {\n"
    "  if (tail_age >= 0.0) return 0.0;\n"
    "  return 1.0-smoothstep(duration-10.0,duration-5.0,t);\n"
    "}\n"
    "float intro_finale_gain_(float t,float duration,float tail_age) {\n"
    "  if (tail_age < 0.0) return smoothstep(duration-5.0,duration,t);\n"
    "  if (tail_age <= 3.0) return 1.0;\n"
    "  return 1.0-smoothstep(3.0,8.0,tail_age);\n"
    "}\n"
    "float intro_timed_event_age_(float t,float start_t,float stop_t,\n"
    "                             float period,float phase,float life) {\n"
    "  if (t < start_t || stop_t < start_t) return -1.0;\n"
    "  float first=start_t+phase*period;\n"
    "  float spawn_clock=min(t,stop_t);\n"
    "  if (spawn_clock < first) return -1.0;\n"
    "  float born=first+floor((spawn_clock-first)/period)*period;\n"
    "  float age=t-born;\n"
    "  return age >= 0.0 && age <= life ? age/life : -1.0;\n"
    "}\n"
    "float intro_ship_(vec2 p,vec2 c,float aspect,float scale,float flip) {\n"
    "  vec2 d=p-c; d.x*=aspect*flip; d/=max(scale,0.0001);\n"
    "  float hull=exp(-pow(d.x/1.10,6.0)-pow(d.y/0.24,4.0));\n"
    "  float nose=exp(-pow((d.x-0.78)/0.58,4.0)-pow(d.y/0.17,4.0));\n"
    "  float wings=exp(-pow((d.x+0.10)/0.62,4.0)-pow(d.y/0.76,6.0));\n"
    "  float cockpit=exp(-pow((d.x-0.22)/0.25,4.0)-pow((d.y+0.02)/0.15,4.0));\n"
    "  return clamp(hull*0.72+nose*0.62+wings*0.42+cockpit*0.92,0.0,1.0);\n"
    "}\n"
    "float intro_meteor_(vec2 p,vec2 c,vec2 dir,float aspect,float scale) {\n"
    "  vec2 d=p-c; d.x*=aspect; vec2 side=vec2(-dir.y,dir.x);\n"
    "  float along=dot(d,dir); float across=dot(d,side);\n"
    "  float head=exp(-(along*along+across*across)/max(scale*scale,0.000001));\n"
    "  float trail=exp(-pow(across/max(scale*0.72,0.0001),2.0))\n"
    "             *smoothstep(-scale*0.2,scale*0.8,-along)\n"
    "             *(1.0-smoothstep(scale,scale*9.0,-along));\n"
    "  return head*1.35+trail*0.72;\n"
    "}\n"
    "vec2 intro_comet_(vec2 p,vec2 c,vec2 dir,float aspect,float scale) {\n"
    "  vec2 d=p-c; d.x*=aspect; vec2 side=vec2(-dir.y,dir.x);\n"
    "  float along=dot(d,dir); float across=dot(d,side);\n"
    "  float head=exp(-(along*along+across*across)/max(scale*scale,0.000001));\n"
    "  float tail1=exp(-pow(across/max(scale*1.15,0.0001),2.0))\n"
    "              *smoothstep(0.0,scale,-along)\n"
    "              *(1.0-smoothstep(scale*2.0,scale*18.0,-along));\n"
    "  float bend=across+0.18*along*along/max(scale,0.0001);\n"
    "  float tail2=exp(-pow(bend/max(scale*1.9,0.0001),2.0))\n"
    "              *smoothstep(scale*0.4,scale*2.0,-along)\n"
    "              *(1.0-smoothstep(scale*3.0,scale*24.0,-along));\n"
    "  return vec2(head,tail1+tail2*0.55);\n"
    "}\n"
    "vec2 intro_logo_letter_electric_(vec2 q, float t, float seed) {\n"
    "  if (q.x < -0.08 || q.y < -0.18 || q.x > 1.08 || q.y > 1.18) return vec2(0.0);\n"
    "  float glyph=logo_letter_mask(q);\n"
    "  float near1=max(max(logo_letter_mask(q+vec2(0.012,0.0)),logo_letter_mask(q-vec2(0.012,0.0))),\n"
    "                  max(logo_letter_mask(q+vec2(0.0,0.040)),logo_letter_mask(q-vec2(0.0,0.040))));\n"
    "  float near2=max(max(logo_letter_mask(q+vec2(0.026,0.0)),logo_letter_mask(q-vec2(0.026,0.0))),\n"
    "                  max(logo_letter_mask(q+vec2(0.0,0.085)),logo_letter_mask(q-vec2(0.0,0.085))));\n"
    "  float edge=smoothstep(0.08,0.62,max(glyph,near1))*(1.0-smoothstep(0.42,0.88,glyph));\n"
    "  float aura=smoothstep(0.05,0.55,max(near1,near2));\n"
    "  float path=fract(q.x+q.y*0.16);\n"
    "  float head1=fract(t*0.31+seed*1.73);\n"
    "  float head2=fract(1.0-t*0.23+seed*2.91);\n"
    "  float dx1=abs(fract(path-head1+0.5)-0.5);\n"
    "  float dx2=abs(fract(path-head2+0.5)-0.5);\n"
    "  float travel=exp(-pow(dx1/0.145,2.0))+0.88*exp(-pow(dx2/0.125,2.0));\n"
    "  float jag=pow(0.5+0.5*sin(q.x*83.0+q.y*37.0-t*18.0+\n"
    "             2.7*sin(q.y*29.0+t*7.0+seed*11.0)),6.0);\n"
    "  float flicker=0.72+0.28*sin(t*31.0+q.x*57.0-q.y*23.0);\n"
    "  float stroke=smoothstep(0.20,0.72,glyph);\n"
    "  float stroke_tracer=stroke*travel*(0.34+0.66*jag);\n"
    "  float edge_charge=edge*(0.24+0.13*sin(t*17.0+path*71.0));\n"
    "  float outer=smoothstep(0.06,0.54,near2)*(1.0-smoothstep(0.12,0.68,near1));\n"
    "  float outer_branch=outer*travel*pow(0.5+0.5*sin(q.x*109.0-q.y*47.0+t*22.0),10.0);\n"
    "  float core=(edge_charge+edge*travel*(0.76+1.34*jag)+\n"
    "              stroke_tracer*0.92+outer_branch*1.35)*flicker;\n"
    "  float glow=aura*travel*(0.44+0.96*jag)+stroke_tracer*0.52+\n"
    "             edge_charge*0.42+outer_branch*0.72;\n"
    "  return vec2(core,glow);\n"
    "}\n"
    "vec2 intro_logo_electric_(vec2 q, float t, float seed) {\n"
    "  return intro_logo_letter_electric_(q,t,seed);\n"
    "}\n"
    "float intro_lightning_noise_(float x,float salt) {\n"
    "  float ix=floor(x);\n"
    "  return mix(hash11(ix+salt),hash11(ix+1.0+salt),fract(x));\n"
    "}\n"
    "vec3 intro_logo_external_lightning_(vec2 p,vec2 lc,vec2 logo_half,\n"
    "                                      float aspect,float t,float seed,\n"
    "                                      float density) {\n"
    "  vec2 d=p-lc; d.x*=aspect;\n"
    "  float r=length(d);\n"
    "  if (r > 0.68 || density <= 0.001) return vec3(0.0);\n"
    "  /* The PNG draw quad contains generous transparent padding.  Anchor the\n"
    "   * discharge ellipse to the visible Q2PRO-X letters, not that quad. */\n"
    "  float rx=max(logo_half.x*aspect*0.46,0.045);\n"
    "  float ry=max(logo_half.y*0.52,0.020);\n"
    "  float core=0.0; float glow=0.0; float local_light=0.0;\n"
    "  float active_bolts=mix(1.0,9.0,density);\n"
    "  for (int bolt=0;bolt<9;++bolt) {\n"
    "    float fb=float(bolt);\n"
    "    float bolt_rank=mod(fb*4.0,9.0);\n"
    "    float bolt_gate=1.0-smoothstep(active_bolts-1.0,active_bolts,bolt_rank);\n"
    "    if (bolt_gate <= 0.001) continue;\n"
    "    float h=hash11(seed*41.7+fb*13.31);\n"
    "    float base=mix(-0.16,PI+0.16,(fb+0.5)/9.0)+(h-0.5)*0.12;\n"
    "    vec2 dir=vec2(cos(base),sin(base));\n"
    "    vec2 side=vec2(-dir.y,dir.x);\n"
    "    float edge=inversesqrt(dir.x*dir.x/(rx*rx)+dir.y*dir.y/(ry*ry));\n"
    "    float reach=0.17+0.16*hash11(seed*17.0+fb*9.73);\n"
    "    float cadence=mix(0.75,2.10,density);\n"
    "    float life=0.5+0.5*sin(t*(cadence+0.23*h)+fb*2.37+seed*11.0);\n"
    "    float duty=mix(0.94,0.22,density);\n"
    "    float alive=smoothstep(duty,1.0,life)*bolt_gate*density;\n"
    "    float head=edge+reach*(0.72+0.28*smoothstep(0.0,1.0,life));\n"
    "    float along=dot(d,dir);\n"
    "    float across=dot(d,side);\n"
    "    float body=smoothstep(edge-0.006,edge+0.004,along)\n"
    "              *(1.0-smoothstep(head,head+0.014,along))*alive;\n"
    "    float attach=smoothstep(edge,edge+0.045,along);\n"
    "    float jag=(intro_lightning_noise_(along*42.0+t*2.7,h*71.0)-0.5)*0.026;\n"
    "    jag+=(intro_lightning_noise_(along*91.0-t*1.9,h*131.0)-0.5)*0.010;\n"
    "    jag*=attach;\n"
    "    float dist=abs(across-jag);\n"
    "    float flicker=0.82+0.18*sin(t*29.0+fb*11.0+along*149.0);\n"
    "    float main_core=exp(-pow(dist/0.00155,2.0))*body*flicker;\n"
    "    float main_glow=exp(-pow(dist/0.0105,2.0))*body;\n"
    "    float fork=edge+reach*(0.34+0.18*hash11(h*23.0));\n"
    "    float fork_span=max(head-fork,0.025);\n"
    "    float branch_progress=clamp((along-fork)/fork_span,0.0,1.0);\n"
    "    float branch_sign=mod(fb,2.0)<1.0 ? -1.0 : 1.0;\n"
    "    float branch_offset=jag+branch_sign*branch_progress*fork_span\n"
    "                        *(0.28+0.22*hash11(h*31.0));\n"
    "    branch_offset+=(intro_lightning_noise_(along*67.0+t*2.1,h*193.0)-0.5)*0.014;\n"
    "    float branch_dist=abs(across-branch_offset);\n"
    "    float branch_body=smoothstep(fork-0.004,fork+0.009,along)\n"
    "                     *(1.0-smoothstep(head-0.025,head+0.004,along))*alive;\n"
    "    float branch_core=exp(-pow(branch_dist/0.00125,2.0))*branch_body;\n"
    "    float branch_glow=exp(-pow(branch_dist/0.0085,2.0))*branch_body;\n"
    "    float fork2=edge+reach*(0.54+0.10*hash11(h*47.0));\n"
    "    float branch2_span=max(head-fork2,0.025);\n"
    "    float branch2_progress=clamp((along-fork2)/branch2_span,0.0,1.0);\n"
    "    float branch2_offset=jag-branch_sign*branch2_progress*branch2_span\n"
    "                         *(0.22+0.18*hash11(h*59.0));\n"
    "    branch2_offset+=(intro_lightning_noise_(along*91.0-t*1.6,h*227.0)-0.5)*0.011;\n"
    "    float branch2_dist=abs(across-branch2_offset);\n"
    "    float branch2_body=smoothstep(fork2-0.004,fork2+0.009,along)\n"
    "                      *(1.0-smoothstep(head-0.045,head,along))*alive;\n"
    "    float branch2_core=exp(-pow(branch2_dist/0.00105,2.0))*branch2_body;\n"
    "    float branch2_glow=exp(-pow(branch2_dist/0.0075,2.0))*branch2_body;\n"
    "    float head_flash=exp(-pow((along-head)/0.016,2.0))\n"
    "                    *exp(-pow(dist/0.010,2.0))*alive;\n"
    "    core+=main_core+branch_core*0.94+branch2_core*0.78+head_flash*1.20;\n"
    "    glow+=main_glow*0.86+branch_glow*0.72+branch2_glow*0.55+head_flash*0.46;\n"
    "    local_light+=exp(-pow(dist/0.032,2.0))*body*0.42\n"
    "                +exp(-pow(branch_dist/0.025,2.0))*branch_body*0.25\n"
    "                +exp(-pow(branch2_dist/0.022,2.0))*branch2_body*0.18;\n"
    "  }\n"
    "  return vec3(core,glow,local_light);\n"
    "}\n"
    /* ---- text echo (stage 4) -------------------------------------------
     * Signed distance from p to ONE laid-out glyph box, in aspect-corrected
     * normalized units. */
    "float echo_glyph_dist_(vec2 p, vec4 g, float aspect) {\n"
    "  vec2 c = g.xy + 0.5*g.zw;\n"
    "  vec2 d = vec2(abs(p.x-c.x)*aspect, abs(p.y-c.y))\n"
    "         - vec2(0.5*g.z*aspect, 0.5*g.w);\n"
    "  return length(max(d,vec2(0.0))) + min(max(d.x,d.y),0.0);\n"
    "}\n"
    /* Distance to the NEAREST letter.  Every echo layer is a function of this
     * single value, which is exactly what keeps the light hugging individual
     * letters with real gaps between them instead of fencing the word inside a
     * rectangle. */
    "float echo_field_(vec2 p, float aspect, int n) {\n"
    "  float best = 1e6;\n"
    "  for (int i=0;i<Q2PX_ECHO_MAX_GLYPHS;++i) {\n"
    "    if (i >= n) break;\n"
    "    best = min(best, echo_glyph_dist_(p, u_echo_glyphs[i], aspect));\n"
    "  }\n"
    "  return best;\n"
    "}\n"
    /* The light field may stay cheap and conservative outside the glyphs, but
     * the approaching surface itself is clipped by the REAL Jost atlas mask.
     * Only a fragment inside a glyph rectangle samples the atlas. */
    "float echo_font_mask_(vec2 p, int n, out vec2 glyph_q,\n"
    "                      out vec2 glyph_uv, out float glyph_id) {\n"
    "  float best=0.0; glyph_q=vec2(0.0); glyph_uv=vec2(0.0); glyph_id=0.0;\n"
    "  for (int i=0;i<Q2PX_ECHO_MAX_GLYPHS;++i) {\n"
    "    if (i >= n) break;\n"
    "    vec4 g=u_echo_glyphs[i];\n"
    "    vec2 q=(p-g.xy)/max(g.zw,vec2(1e-7));\n"
    "    if (q.x<0.0 || q.y<0.0 || q.x>1.0 || q.y>1.0) continue;\n"
    "    vec2 tc=mix(u_echo_uvs[i].xy,u_echo_uvs[i].zw,q);\n"
    "    float m=texture(u_logo_tex,tc).a;\n"
    "    if (m>best) { best=m; glyph_q=q; glyph_uv=tc; glyph_id=float(i); }\n"
    "  }\n"
    "  return best;\n"
    "}\n"
    "float echo_noise2_(vec2 p) {\n"
    "  vec2 i=floor(p), f=fract(p); f=f*f*(3.0-2.0*f);\n"
    "  float a=hash11(dot(i,vec2(127.1,311.7)));\n"
    "  float b=hash11(dot(i+vec2(1.0,0.0),vec2(127.1,311.7)));\n"
    "  float c=hash11(dot(i+vec2(0.0,1.0),vec2(127.1,311.7)));\n"
    "  float d=hash11(dot(i+vec2(1.0),vec2(127.1,311.7)));\n"
    "  return mix(mix(a,b,f.x),mix(c,d,f.x),f.y);\n"
    "}\n"
    "float echo_fbm_(vec2 p) {\n"
    "  float v=0.0; v+=0.57*echo_noise2_(p); p=p*2.07+vec2(7.1,3.7);\n"
    "  v+=0.28*echo_noise2_(p); p=p*2.11+vec2(2.6,9.2);\n"
    "  v+=0.15*echo_noise2_(p); return v;\n"
    "}\n"
    "void main() {\n"
    "  vec2 p = vec2(v_uv.x, 1.0 - v_uv.y);\n"
    "  float aspect = max(u_viewport.z / max(u_viewport.w, 1.0), 0.25);\n"
    "  float t = u_meta.x;\n"
    "  float seed = u_meta.y;\n"
    "  int stage = int(u_meta.z + 0.5);\n"
    "  float tail_age = u_meta.w;\n"
    "  float presentation_gain = u_output.z;\n"
    "  if (stage == 5) {\n"
    "    vec2 q=(p-u_logo_rect.xy)/u_logo_rect.zw;\n"
    "    if (any(lessThan(q,vec2(0.0))) || any(greaterThan(q,vec2(1.0)))) { o_color=vec4(0.0); return; }\n"
    "    vec4 texel=texture(u_logo_tex,mix(u_logo_uv.xy,u_logo_uv.zw,q));\n"
    "    float shade=max(texel.r,max(texel.g,texel.b));\n"
    "    o_color=finish_color(u_logo_color.rgb*shade,texel.a*presentation_gain); return;\n"
    "  }\n"
    "  if (stage == 4) {\n"
    "    int n = int(u_echo_meta.x + 0.5);\n"
    "    float et = u_echo_meta.y;\n"
    "    float eseed = u_echo_meta.z;\n"
    "    float gh = max(u_echo_meta.w, 0.0005);\n"
    "    float gain = u_echo_scene.x;\n"
    "    float spread = u_echo_scene.y;\n"
    "    float spark_gain = u_echo_scene.z;\n"
    "    float crawl_gain = u_echo_scene.w;\n"
    "    float glyph_scale=max(u_control.x,0.01);\n"
    "    int effect_variant=int(u_control.y+0.5);\n"
    "    if (n <= 0 || gain <= 0.0) { o_color = vec4(0.0); return; }\n"
    /* Whole-frame illumination is evaluated before the glyph field.  Outside
     * the bounded letter region the shader returns here, so the visible menu
     * wash costs no 24-glyph distance loop, atlas samples or material work. */
    "    vec2 ec=u_echo_bound.xy+0.5*u_echo_bound.zw;\n"
    "    vec2 ed=(p-ec)*vec2(aspect,1.0);\n"
    "    float epulse=intro_logo_pulse_(et,eseed);\n"
    "    float screen_light=u_echo_tint.a;\n"
    "    float wide_r=0.42+0.16*spread;\n"
    "    float wide=exp(-dot(ed,ed)/(wide_r*wide_r));\n"
    "    float ambient=screen_light*(0.105+0.065*epulse);\n"
    "    vec3 moving=mix(u_echo_tint.rgb,palette(fract(et*0.16+eseed)),0.48);\n"
    "    vec3 col=moving*(ambient+screen_light*wide*(0.24+0.22*epulse));\n"
    "    float a=clamp(screen_light*(0.58+0.18*epulse)\n"
    "                  +screen_light*wide*0.12,0.0,0.78);\n"
    "    vec2 b0=u_echo_bound.xy, b1=b0+u_echo_bound.zw;\n"
    "    bool local=all(greaterThanEqual(p,b0))&&all(lessThanEqual(p,b1));\n"
    "    if (!local) { o_color=finish_color(col*gain,a*gain*presentation_gain); return; }\n"
    "    float d = echo_field_(p, aspect, n);\n"
    "    float dpos = max(d, 0.0);\n"
    /* Soft light swells while the echo materializes and again while it
     * dissolves.  Through the readable hold it is only a thin rim, so the
     * sharp text drawn over it stays the subject. */
    "    float core_r = gh*(0.06 + 0.30*spread);\n"
    "    float halo_r = gh*(0.28 + 1.60*spread);\n"
    "    float core = exp(-dpos/max(core_r,1e-5));\n"
    "    float halo = exp(-dpos/max(halo_r,1e-5));\n"
    "    vec3 local_col=mix(u_echo_tint.rgb,palette(fract(et*0.13+eseed)),0.52);\n"
    "    col+=local_col*(halo*(0.20+0.48*spread)+core*0.40);\n"
    "    a=max(a,clamp(halo*(0.12+0.32*spread)+core*0.29,0.0,0.76));\n"
    /* A wide, pulsing wash makes the letters illuminate the existing Intro
     * and menu behind them like the logo.  It deliberately reuses the logo's
     * accepted pulse rather than inventing another flicker clock. */
    "    float er=max(gh*(2.8+3.2*spread),0.012);\n"
    "    float spill=exp(-dot(ed,ed)/(er*er))*(0.32+0.68*epulse)\n"
    "                *(0.28+0.72*spread);\n"
    "    col+=mix(u_echo_tint.rgb*0.18,moving,epulse)\n"
    "         *spill*0.82;\n"
    "    a=max(a,clamp(spill*0.20,0.0,0.32));\n"
    /* At close range the atlas supplies the exact silhouette and bevel.  A
     * bounded three-octave procedural material then reveals grain, pits and
     * emissive veins with scale, so magnification gains detail instead of
     * merely stretching a 64-point bitmap. */
    "    vec2 gq,guv; float gid;\n"
    "    float raw_mask=echo_font_mask_(p,n,gq,guv,gid);\n"
    "    if (raw_mask>0.0) {\n"
    "      vec2 texel=max(u_control.zw,vec2(1e-7));\n"
    "      float ml=texture(u_logo_tex,guv-vec2(texel.x,0.0)).a;\n"
    "      float mr=texture(u_logo_tex,guv+vec2(texel.x,0.0)).a;\n"
    "      float mt=texture(u_logo_tex,guv-vec2(0.0,texel.y)).a;\n"
    "      float mb=texture(u_logo_tex,guv+vec2(0.0,texel.y)).a;\n"
    "      float aa=max(fwidth(raw_mask),0.012);\n"
    "      float mask=smoothstep(0.42-aa,0.58+aa,raw_mask);\n"
    /* The readable surface itself carries a spatial colour wave at every
     * scale.  Close-up material detail is additive to this, not the only time
     * the glyph may shimmer. */
    "      float run_phase=fract(et*0.18+eseed+gq.x*0.72+gq.y*0.16+gid*0.037);\n"
    "      vec3 run_col=palette(run_phase);\n"
    "      float run_band=pow(0.5+0.5*sin((gq.x-gq.y)*8.0-et*2.7+gid),3.0);\n"
    "      vec3 surface_col=mix(u_echo_tint.rgb,run_col,0.68);\n"
    "      col+=surface_col*mask*(0.24+0.36*run_band)*(0.72+0.28*epulse);\n"
    "      a=max(a,clamp(mask*(0.10+0.10*run_band),0.0,0.28));\n"
    "      vec2 grad=vec2(mr-ml,mb-mt);\n"
    "      vec3 normal=normalize(vec3(-grad*3.8,0.42));\n"
    "      float bevel=max(dot(normal,normalize(vec3(-0.38,-0.52,0.76))),0.0);\n"
    "      float rim=clamp(length(grad)*2.2,0.0,1.0)*mask;\n"
    "      float detail=smoothstep(2.2,8.0,glyph_scale);\n"
    "      vec2 mp=gq*vec2(92.0,68.0)+vec2(gid*7.13,eseed*19.0);\n"
    "      float stone=echo_fbm_(mp*0.115);\n"
    "      float grain=echo_fbm_(mp*0.78);\n"
    "      float pits=smoothstep(0.76,0.93,echo_noise2_(mp*2.35));\n"
    "      float vein_phase=gq.x*38.0+gq.y*17.0+stone*8.0+gid*1.7;\n"
    "      float veins=pow(1.0-abs(sin(vein_phase)),18.0);\n"
    "      float sweep=0.5+0.5*sin(et*1.9+gq.x*8.0-gq.y*5.0+gid);\n"
    "      vec3 metal=mix(vec3(0.055,0.10,0.17),vec3(0.34,0.57,0.78),stone);\n"
    "      metal*=0.70+0.34*grain-0.42*pits;\n"
    "      vec3 material=metal*(0.34+0.66*bevel)+\n"
    "                    vec3(0.12,0.68,1.0)*veins*(0.55+0.75*sweep)+\n"
    "                    vec3(0.58,0.86,1.0)*rim*(0.42+0.58*epulse);\n"
    "      col+=material*mask*detail*1.18;\n"
    "      a=max(a,clamp(mask*detail*(0.16+0.18*bevel+0.20*veins),0.0,0.58));\n"
    "    }\n"
    /* Two short crawls travel along the word and light only where letters
     * actually are.  They ride the letter distance field, so they break at
     * every gap between glyphs and can never close into an outline. */
    "    for (int k=0;k<2;++k) {\n"
    "      float fk=float(k);\n"
    "      float h=hash11(eseed*29.0+fk*13.7);\n"
    "      float ph=fract(et*(0.42+0.30*h) + h + fk*0.5);\n"
    "      float span=0.22;\n"
    "      float cx=u_echo_bound.x + (ph*(1.0+span)-span*0.5)*u_echo_bound.z;\n"
    "      float along=(p.x-cx)*aspect;\n"
    "      float half_w=max(span*u_echo_bound.z*aspect*0.5, 1e-5);\n"
    "      float win=exp(-pow(along/half_w,2.0));\n"
    "      if (win <= 0.002) continue;\n"
    "      float ride=gh*(0.05+0.05*h);\n"
    "      float jag=(intro_lightning_noise_(p.x*260.0+et*3.1,h*71.0)-0.5)*gh*0.16;\n"
    "      float dist=abs(dpos-ride+jag);\n"
    "      float thin=gh*0.030;\n"
    "      float bolt=exp(-pow(dist/thin,2.0))*win;\n"
    "      float glow=exp(-pow(dist/(thin*5.0),2.0))*win;\n"
    "      float flick=0.72+0.28*sin(et*31.0+fk*7.0+p.x*190.0);\n"
    "      float amp=crawl_gain*(0.5+0.5*h)*flick;\n"
    "      col += vec3(0.96,0.995,1.0)*bolt*1.35*amp;\n"
    "      col += vec3(0.08,0.58,1.0)*glow*0.55*amp;\n"
    "      a = max(a, clamp((bolt*0.95+glow*0.32)*amp, 0.0, 0.92));\n"
    "    }\n"
    /* A sparse deterministic scatter of tiny sparks sitting on letter edges. */
    "    for (int i=0;i<10;++i) {\n"
    "      float fi=float(i);\n"
    "      float h=hash11(eseed*53.0+fi*17.3);\n"
    "      float h2=hash11(eseed*97.0+fi*29.1);\n"
    "      float life=0.32+0.26*h;\n"
    "      float fade=sin(fract(et/life+h2)*PI);\n"
    "      if (fade <= 0.02) continue;\n"
    "      int gi=int(min(floor(h*float(n)), float(n-1)));\n"
    "      vec4 g=u_echo_glyphs[gi];\n"
    "      vec2 sp=vec2(g.x+g.z*fract(h2*7.3), g.y+g.w*fract(h*11.7));\n"
    "      sp += vec2((h2-0.5)*gh*0.30/aspect, (h-0.5)*gh*0.30);\n"
    "      vec2 dd=(p-sp)*vec2(aspect,1.0);\n"
    "      float r=gh*0.045;\n"
    "      float spark=exp(-dot(dd,dd)/max(r*r,1e-9));\n"
    "      float amp=spark_gain*fade*(0.55+0.45*h);\n"
    "      col += vec3(0.93,0.99,1.0)*spark*1.15*amp;\n"
    "      a = max(a, clamp(spark*0.85*amp,0.0,0.88));\n"
    "    }\n"
    /* Four deterministic surrounding-light families.  They share this one
     * program/pass and use bounded arithmetic only: no shader variant, FBO,
     * resource or lazy compilation. */
    "    float fxamp=max(crawl_gain,screen_light*0.46);\n"
    "    float rr=length(ed);\n"
    "    if (effect_variant==1) {\n"
    "      float ring_r=gh*(2.2+0.55*sin(et*0.9+eseed*9.0));\n"
    "      float ring=exp(-pow((rr-ring_r)/max(gh*0.18,1e-5),2.0));\n"
    "      vec3 rc=palette(fract(et*0.21+rr*7.0+eseed));\n"
    "      col+=rc*ring*0.82*fxamp; a=max(a,ring*0.36*fxamp);\n"
    "    } else if (effect_variant==2) {\n"
    "      float ang=atan(ed.y,ed.x);\n"
    "      float spokes=pow(abs(cos(ang*7.0-et*0.85+eseed*13.0)),24.0);\n"
    "      float rays=spokes*exp(-rr/max(gh*5.8,0.02))\n"
    "                *smoothstep(gh*0.30,gh*0.80,rr);\n"
    "      col+=palette(fract(ang/6.2831853+et*0.12))*rays*0.95*fxamp;\n"
    "      a=max(a,rays*0.31*fxamp);\n"
    "    } else if (effect_variant==3) {\n"
    "      float fog=echo_fbm_(ed*vec2(38.0,24.0)+vec2(et*0.72,-et*0.31));\n"
    "      float ribbon=exp(-pow((abs(ed.y)-gh*(1.2+fog*2.1))/max(gh*0.38,1e-5),2.0));\n"
    "      ribbon*=exp(-abs(ed.x)/max(gh*8.0,0.04));\n"
    "      col+=mix(u_echo_tint.rgb,palette(fog+et*0.08),0.62)\n"
    "           *ribbon*0.60*fxamp;\n"
    "      a=max(a,ribbon*0.24*fxamp);\n"
    "    }\n"
    "    o_color = finish_color(col*gain, a*gain*presentation_gain);\n"
    "    return;\n"
    "  }\n"
    "  float duration=max(u_output.w,10.0);\n"
    "  float pulse = intro_logo_pulse_(t,seed);\n"
    "  float intro_scene = u_control.x;\n"
    "  float persistent_light = u_control.y;\n"
    "  float persistent_lightning = u_control.z;\n"
    "  float intro_main_gain = intro_scene > 0.5\n"
    "      ? intro_logo_main_gain_(t,duration,tail_age) : 0.0;\n"
    "  float finale_gain = intro_scene > 0.5\n"
    "      ? intro_finale_gain_(t,duration,tail_age) : 0.0;\n"
    "  float persistent_takeover = intro_scene > 0.5\n"
    "      ? (tail_age < 0.0 ? 0.0 : smoothstep(3.0,8.0,tail_age)) : 1.0;\n"
    "  float main_logo_gain=max(intro_main_gain,\n"
    "      persistent_light*persistent_takeover);\n"
    "  float lightning_density=max(intro_scene > 0.5\n"
    "      ? intro_lightning_gain_(t,duration) : 0.0,\n"
    "      persistent_lightning*persistent_takeover);\n"
    "  float lightning_output_gain=max(intro_main_gain,\n"
    "      persistent_lightning*persistent_takeover);\n"
    "  vec2 lc = u_logo_rect.xy + 0.5 * u_logo_rect.zw;\n"
    "  if (stage == 0) {\n"
    "    vec3 col = vec3(0.0); float alpha = 0.0;\n"
    "    if (main_logo_gain > 0.0) {\n"
    "      float field=intro_logo_lightfield_(p,lc,aspect,pulse);\n"
    "      float shadow_mask=intro_menu_cast_shadow_(p,lc,aspect,t);\n"
    "      float aura=field*(0.085+0.16*pulse)*(1.0-shadow_mask);\n"
    "      vec3 logo_col=mix(vec3(0.08,0.35,0.75),\n"
    "                        vec3(0.62,0.24,0.78),pulse)*aura;\n"
    "      logo_col=menu_tint_(logo_col,u_bloom_color);\n"
    "      float logo_alpha=aura*0.78;\n"
    "      col+=logo_col*main_logo_gain;\n"
    "      alpha=max(alpha,logo_alpha*main_logo_gain);\n"
    "    }\n"
    "    if (lightning_density > 0.0) {\n"
    "      vec3 scene_lightning=intro_logo_external_lightning_(\n"
    "          p,lc,0.5*u_logo_rect.zw,aspect,t,seed,lightning_density);\n"
    "      col+=menu_tint_(vec3(0.04,0.42,1.0),u_lightning_color)\n"
    "               *(scene_lightning.y*0.24+scene_lightning.z*0.12)\n"
    "               *lightning_output_gain;\n"
    "      alpha=max(alpha,clamp(scene_lightning.y*0.16\n"
    "                     +scene_lightning.z*0.08,0.0,0.24)\n"
    "                     *lightning_output_gain);\n"
    "    }\n"
    "    if (intro_scene > 0.5) {\n"
    "    float fireworks_gain=intro_fireworks_gain_(t,duration);\n"
    "    float fireworks_end_gain=intro_fireworks_end_gain_(t,duration);\n"
    "    float fireworks_started=smoothstep(5.0,6.5,t);\n"
    "    float firework_density=fireworks_gain*fireworks_end_gain;\n"
    "    float active_lanes=mix(4.0,24.0,firework_density);\n"
    "    float firework_stop=max(6.0,duration-3.0);\n"
    "    float firework_clock=intro_firework_clock_(t,duration);\n"
    "    float stop_age=max(t-firework_stop,0.0);\n"
    "    for (int i = 0; i < 24; ++i) {\n"
    "      float fi = float(i);\n"
    "      float lane_rank=mod(fi*7.0,24.0);\n"
    "      float lane_gain=(1.0-smoothstep(active_lanes-1.0,active_lanes,lane_rank))\n"
    "                      *fireworks_started;\n"
    "      if (lane_gain <= 0.001) continue;\n"
    "      float h0 = hash11(seed * 13.17 + fi * 7.91);\n"
    "      float region_phase=mod(fi,4.0)/4.0+floor(fi/4.0)*0.035;\n"
    "      float event_phase=intro_firework_event_phase_(firework_clock,\n"
    "                                      region_phase+seed*0.31,stop_age);\n"
    "      float rocket_phase=clamp(event_phase/0.28,0.0,1.0);\n"
    "      float burst_age=max((event_phase-0.28)/0.72,0.0);\n"
    "      float lane=(fi+0.5)/24.0;\n"
    "      float lane_jitter=hash11(seed*7.0+fi*17.3)-0.5;\n"
    "      vec2 c=vec2(intro_firework_lane_center_(lane,lane_jitter,aspect),\n"
    "                  0.23+0.42*hash11(seed*2.7+fi*31.73));\n"
    "      float rocket_y=mix(1.035,c.y,smoothstep(0.0,1.0,rocket_phase));\n"
    "      float rocket_x=mix(c.x+0.018*sin(fi*4.7+seed*9.0),c.x,rocket_phase);\n"
    "      vec2 rd=vec2((p.x-rocket_x)*aspect,p.y-rocket_y);\n"
    "      float head=exp(-dot(rd,rd)/0.000052);\n"
    "      float tail_y=p.y-rocket_y;\n"
    "      float tail=exp(-pow(rd.x/0.0042,2.0))*smoothstep(0.0,0.014,tail_y)\n"
    "                *(1.0-smoothstep(0.025,0.18,tail_y));\n"
    "      float rocket_active=(1.0-smoothstep(0.265,0.28,event_phase));\n"
    "      float launch=lane_gain;\n"
    "      float rocket_intensity=(head+tail*0.52)*rocket_active*launch;\n"
    "      vec3 fc=palette(h0+0.11*sin(t*0.37+fi));\n"
    "      col+=fc*rocket_intensity;\n"
    "      alpha=max(alpha,(head*0.88+tail*0.38)*rocket_active*launch);\n"
    "      vec2 d = p - c; d.x *= aspect;\n"
    "      float r=length(d);\n"
    "      float embers=intro_firework_continuous_(d,burst_age,h0,t)*launch;\n"
    "      col += mix(fc,vec3(1.0),0.18) * embers * 1.28;\n"
    "      alpha = max(alpha, embers * 0.90);\n"
    "      float core = exp(-r*r/0.00012) * (1.0-smoothstep(0.0,0.10,burst_age))\n"
    "                   *step(0.28,event_phase)*launch;\n"
    "      col += fc * core; alpha = max(alpha, core * 0.75);\n"
    "      float burst_radius=burst_age*(0.12+0.07*hash11(h0*19.0+3.0));\n"
    "      float burst_light_radius=0.040+burst_radius*1.35;\n"
    "      float burst_light=exp(-r*r/max(burst_light_radius*burst_light_radius,0.0001))\n"
    "          *smoothstep(0.0,0.07,burst_age)\n"
    "          *(1.0-smoothstep(0.82,1.0,burst_age))\n"
    "          *step(0.28,event_phase)*launch;\n"
    "      col+=mix(fc,vec3(1.0),0.34)*burst_light*0.72;\n"
    "      alpha=max(alpha,burst_light*0.32);\n"
    "    }\n"
    "    float ship_start=duration*0.5;\n"
    "    float traveller_stop=max(ship_start,duration-5.0);\n"
    "    float celestial_start=ship_start+clamp(duration*0.10,3.0,6.0);\n"
    "    for (int i=0;i<5;++i) {\n"
    "      float fi=float(i); float h=hash11(seed*73.0+fi*19.7);\n"
    "      float life=5.6+1.8*hash11(h*41.0+fi);\n"
    "      float age=intro_timed_event_age_(t,ship_start,traveller_stop,\n"
    "                                        3.7+0.55*h,fract(h*7.3+fi*0.21),life);\n"
    "      if (age >= 0.0) {\n"
    "        float right=step(0.5,hash11(h*29.0));\n"
    "        float x=mix(-0.13,1.13,smoothstep(0.0,1.0,age));\n"
    "        x=mix(x,1.0-x,right);\n"
    "        float y=0.22+0.56*hash11(h*53.0)+0.035*sin(age*PI*2.0+h*17.0);\n"
    "        float scale=0.011+0.007*hash11(h*67.0);\n"
    "        float ship=intro_ship_(p,vec2(x,y),aspect,scale,mix(1.0,-1.0,right));\n"
    "        float edge_fade=smoothstep(0.0,0.10,age)*(1.0-smoothstep(0.88,1.0,age));\n"
    "        vec2 ed=p-vec2(x+(right<0.5?-1.0:1.0)*scale/aspect,y);\n"
    "        float engine=exp(-dot(ed*vec2(aspect,1.0),ed*vec2(aspect,1.0))\n"
    "                         /max(scale*scale*0.55,0.000001));\n"
    "        col+=mix(vec3(0.28,0.46,0.72),vec3(0.82,0.90,1.0),ship)*ship*edge_fade;\n"
    "        col+=vec3(0.10,0.58,1.0)*engine*edge_fade*0.85;\n"
    "        alpha=max(alpha,(ship*0.78+engine*0.42)*edge_fade);\n"
    "      }\n"
    "    }\n"
    "    for (int i=0;i<6;++i) {\n"
    "      float fi=float(i); float h=hash11(seed*97.0+fi*23.9);\n"
    "      float life=2.0+0.9*h;\n"
    "      float age=intro_timed_event_age_(t,celestial_start,traveller_stop,\n"
    "                                        2.35+0.55*h,fract(h*9.1+fi*0.17),life);\n"
    "      if (age >= 0.0) {\n"
    "        vec2 from=vec2(-0.15+1.30*hash11(h*37.0),-0.10);\n"
    "        vec2 to=from+vec2(mix(-0.42,0.42,hash11(h*61.0)),1.22);\n"
    "        vec2 c=mix(from,to,smoothstep(0.0,1.0,age));\n"
    "        vec2 dir=normalize(vec2((to.x-from.x)*aspect,to.y-from.y));\n"
    "        float m=intro_meteor_(p,c,dir,aspect,0.0045+0.0025*h);\n"
    "        float f=smoothstep(0.0,0.08,age)*(1.0-smoothstep(0.88,1.0,age));\n"
    "        col+=mix(vec3(1.0,0.28,0.06),vec3(1.0,0.88,0.48),h)*m*f;\n"
    "        alpha=max(alpha,clamp(m*f*0.72,0.0,0.86));\n"
    "      }\n"
    "    }\n"
    "    for (int i=0;i<3;++i) {\n"
    "      float fi=float(i); float h=hash11(seed*113.0+fi*31.3);\n"
    "      float life=5.2+1.5*h;\n"
    "      float age=intro_timed_event_age_(t,celestial_start+1.2,traveller_stop,\n"
    "                                        5.8+0.8*h,fract(h*11.7+fi*0.29),life);\n"
    "      if (age >= 0.0) {\n"
    "        float right=step(0.5,hash11(h*43.0));\n"
    "        vec2 from=vec2(mix(-0.18,1.18,right),0.18+0.60*hash11(h*71.0));\n"
    "        vec2 to=vec2(1.0-from.x,clamp(from.y+mix(-0.22,0.22,h),0.08,0.90));\n"
    "        vec2 c=mix(from,to,smoothstep(0.0,1.0,age));\n"
    "        vec2 dir=normalize(vec2((to.x-from.x)*aspect,to.y-from.y));\n"
    "        vec2 comet=intro_comet_(p,c,dir,aspect,0.007+0.003*h);\n"
    "        float f=smoothstep(0.0,0.09,age)*(1.0-smoothstep(0.86,1.0,age));\n"
    "        col+=vec3(0.70,0.91,1.0)*comet.x*f*1.25;\n"
    "        col+=mix(vec3(0.12,0.48,1.0),vec3(0.45,0.86,1.0),h)*comet.y*f*0.72;\n"
    "        alpha=max(alpha,clamp((comet.x+comet.y*0.42)*f,0.0,0.82));\n"
    "      }\n"
    "    }\n"
    "    }\n"
    "    if (finale_gain > 0.0) {\n"
    "      float shadow=intro_menu_cast_shadow_(p,lc,aspect,t);\n"
    "      float field=intro_logo_lightfield_(p,lc,aspect,1.0)*(1.0-shadow);\n"
    "      col+=menu_tint_(vec3(0.52,0.82,1.0),u_bloom_color)*field*0.52*finale_gain;\n"
    "      alpha=max(alpha,field*finale_gain*0.34);\n"
    "    }\n"
    "    o_color = finish_color(col,alpha*0.76*presentation_gain); return;\n"
    "  }\n"
    "  if (stage == 1) {\n"
    "    if (finale_gain > 0.0 && persistent_light < 0.5) {\n"
    "      float field=intro_logo_lightfield_(p,lc,aspect,1.0);\n"
    "      o_color=finish_color(menu_tint_(vec3(0.48,0.78,1.0),u_bloom_color),\n"
    "                           clamp(field*finale_gain*0.24,0.0,0.58)); return;\n"
    "    }\n"
    "    float field=intro_logo_lightfield_(p,lc,aspect,pulse);\n"
    "    float shadow_mask=intro_menu_cast_shadow_(p,lc,aspect,t);\n"
    "    float a=field*(0.055+0.13*pulse)*(1.0-shadow_mask);\n"
    "    vec3 c = mix(vec3(0.10,0.44,1.0), vec3(0.90,0.26,0.56), 0.5+0.5*sin(t*0.43));\n"
    "    float regular_alpha=a*main_logo_gain;\n"
    "    if (finale_gain > 0.0) {\n"
    "      float finale_field=intro_logo_lightfield_(p,lc,aspect,1.0);\n"
    "      regular_alpha=max(regular_alpha,finale_field*finale_gain*0.24);\n"
    "      c=mix(c,vec3(0.48,0.78,1.0),finale_gain);\n"
    "    }\n"
    "    o_color = finish_color(menu_tint_(c,u_bloom_color),clamp(regular_alpha,0.0,0.58)); return;\n"
    "  }\n"
    "  vec2 q = (p - u_logo_rect.xy) / u_logo_rect.zw;\n"
    "  if (stage == 2) {\n"
    "    if (finale_gain > 0.0 && persistent_light < 0.5) {\n"
    "      float b=logo_mask(q)*0.34;\n"
    "      for (int i=0;i<12;++i) {\n"
    "        float a=(float(i)+0.5)*(2.0*PI/12.0);\n"
    "        vec2 dir=vec2(cos(a),sin(a));\n"
    "        b+=logo_mask(q+dir*0.115)*0.070;\n"
    "        b+=logo_mask(q+dir*0.052)*0.052;\n"
    "      }\n"
    "      float field=intro_logo_lightfield_(p,lc,aspect,1.0);\n"
    "      float strength=(b+field*0.18)*finale_gain;\n"
    "      o_color=finish_color(menu_tint_(vec3(0.72,0.91,1.0),u_bloom_color),\n"
    "                           clamp(strength,0.0,0.94)); return;\n"
    "    }\n"
    "    float blur_radius=mix(0.025,0.145,pulse);\n"
    "    float b=logo_mask(q)*0.18;\n"
    "    for (int i=0;i<12;++i) {\n"
    "      float a=(float(i)+0.5)*(2.0*PI/12.0); vec2 dir=vec2(cos(a),sin(a));\n"
    "      b+=logo_mask(q+dir*blur_radius)*0.052;\n"
    "      b+=logo_mask(q+dir*blur_radius*0.48)*0.040;\n"
    "    }\n"
    "    float field=intro_logo_lightfield_(p,lc,aspect,pulse);\n"
    "    float halo=exp(-dot((p-lc)*vec2(aspect,1.0),(p-lc)*vec2(aspect,1.0))/mix(0.012,0.075,pulse));\n"
    "    float strength=b*(0.46+0.86*pulse)+halo*(0.055+0.26*pulse)+field*(0.025+0.14*pulse);\n"
    "    vec3 c = mix(vec3(0.12,0.56,1.0),vec3(0.92,0.30,0.66),0.5+0.5*sin(t*0.51+seed));\n"
    "    float regular_strength=strength*main_logo_gain;\n"
    "    if (finale_gain > 0.0) {\n"
    "      float finale_b=logo_mask(q)*0.34;\n"
    "      for (int i=0;i<12;++i) {\n"
    "        float fa=(float(i)+0.5)*(2.0*PI/12.0); vec2 fd=vec2(cos(fa),sin(fa));\n"
    "        finale_b+=logo_mask(q+fd*0.115)*0.070;\n"
    "        finale_b+=logo_mask(q+fd*0.052)*0.052;\n"
    "      }\n"
    "      float finale_field=intro_logo_lightfield_(p,lc,aspect,1.0);\n"
    "      regular_strength=max(regular_strength,\n"
    "          (finale_b+finale_field*0.18)*finale_gain);\n"
    "      c=mix(c,vec3(0.72,0.91,1.0),finale_gain);\n"
    "    }\n"
    "    o_color = finish_color(menu_tint_(c,u_bloom_color),clamp(regular_strength,0.0,0.94)); return;\n"
    "  }\n"
    "  // Lightning-free final wordmark branch.\n"
    "  if (finale_gain > 0.0 && persistent_light < 0.5\n"
    "      && persistent_lightning < 0.5) {\n"
    "    float finale_mask=logo_mask(q);\n"
    "    float finale_alpha=finale_mask*finale_gain*1.42;\n"
    "    o_color=finish_color(menu_tint_(vec3(0.96,0.995,1.0),u_lightning_color),\n"
    "                         clamp(finale_alpha,0.0,0.98)); return;\n"
    "  }\n"
    "  // Main electric wordmark branch.\n"
    "  float m = logo_mask(q);\n"
    "  float sweep_x = fract(t*0.145 + seed*0.37)*1.55 - 0.28;\n"
    "  float stripe = exp(-pow((q.x + q.y*0.16 - sweep_x)/0.045,2.0));\n"
    "  float fine=0.5+0.5*sin((q.x*15.0-q.y*5.0+t*1.65)*PI);\n"
    "  vec2 electric=intro_logo_electric_(q,t,seed)*lightning_density;\n"
    "  vec3 external_lightning=intro_logo_external_lightning_(p,lc,0.5*u_logo_rect.zw,\n"
    "                                                aspect,t,seed,lightning_density);\n"
    "  float lightning_local_light=external_lightning.z;\n"
    "  float base_a=m*(0.14+0.92*pulse+stripe*(0.54+0.18*fine))\n"
    "               *main_logo_gain;\n"
    "  float electric_a=(electric.y*1.75+electric.x*4.10\n"
    "          +external_lightning.y*0.72+external_lightning.x*1.85\n"
    "          +lightning_local_light*0.18)*lightning_output_gain;\n"
    "  float a=base_a+electric_a;\n"
    "  vec3 c=mix(vec3(0.28,0.68,1.0),vec3(1.0,0.90,0.62),stripe);\n"
    "  c=mix(c,vec3(0.72,0.92,1.0),0.20+0.32*pulse);\n"
    "  c=mix(c,vec3(0.93,0.99,1.0),clamp(electric.x*2.30+electric.y*0.90,0.0,1.0));\n"
    "  c=mix(c,vec3(0.08,0.58,1.0),clamp(external_lightning.y*0.72+lightning_local_light*0.20,0.0,0.78));\n"
    "  c=mix(c,vec3(0.96,0.995,1.0),clamp(external_lightning.x*2.2,0.0,1.0));\n"
    "  if (finale_gain > 0.0) {\n"
    "    float finale_alpha=logo_mask(q)*finale_gain*1.42;\n"
    "    a=max(a,finale_alpha);\n"
    "    c=mix(c,vec3(0.96,0.995,1.0),finale_gain);\n"
    "  }\n"
    "  if (u_logo_color.a > 0.5) {\n"
    "    float bolt_mix=clamp(electric.x*2.30+electric.y*0.90+external_lightning.x*2.2+external_lightning.y*0.72,0.0,1.0);\n"
    "    c=menu_tint_(c,mix(u_logo_color.rgb,u_lightning_color,bolt_mix));\n"
    "  }\n"
    "  o_color = finish_color(c,clamp(a,0.0,0.98));\n"
    "}\n";

static GLuint startup_intro_menu_compile_(GLenum type, const char *body)
{
    const char *header = gl_config.ver_es
        ? "#version 300 es\n"
        : "#version 330 core\n";
    const char *sources[] = { header, body };
    GLuint shader = qglCreateShader(type);
    if (!shader)
        return 0;
    qglShaderSource(shader, q_countof(sources), sources, NULL);
    qglCompileShader(shader);
    GLint ok = 0;
    qglGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[2048] = { 0 };
        qglGetShaderInfoLog(shader, sizeof(log), NULL, log);
        Com_EPrintf("Q2PRO-X startup intro menu %s compile failed: %s\n",
                    type == GL_VERTEX_SHADER ? "VS" : "FS", log);
        qglDeleteShader(shader);
        return 0;
    }
    return shader;
}

static bool startup_intro_menu_build_(void)
{
    startup_intro_menu_gl_t *s = &s_startup_intro_menu;
    if (s->program)
        return true;
    if (s->failed || !qglCreateProgram || !qglGenVertexArrays)
        return false;

    GLuint program = GL_ShaderBinaryTryLoadNamed("q2prox_startup_intro_menu_v9",
                                                  startup_intro_menu_vs_,
                                                  startup_intro_menu_fs_);
    if (!program) {
        GLuint vs = startup_intro_menu_compile_(GL_VERTEX_SHADER,
                                                startup_intro_menu_vs_);
        GLuint fs = startup_intro_menu_compile_(GL_FRAGMENT_SHADER,
                                                startup_intro_menu_fs_);
        if (!vs || !fs) {
            if (vs) qglDeleteShader(vs);
            if (fs) qglDeleteShader(fs);
            s->failed = true;
            return false;
        }
        program = qglCreateProgram();
        qglAttachShader(program, vs);
        qglAttachShader(program, fs);
        GL_ShaderBinaryRetrievableHint(program);
        qglLinkProgram(program);
        GLint linked = 0;
        qglGetProgramiv(program, GL_LINK_STATUS, &linked);
        qglDeleteShader(vs);
        qglDeleteShader(fs);
        if (!linked) {
            char log[2048] = { 0 };
            qglGetProgramInfoLog(program, sizeof(log), NULL, log);
            Com_EPrintf("Q2PRO-X startup intro menu link failed: %s\n", log);
            qglDeleteProgram(program);
            s->failed = true;
            return false;
        }
        GL_ShaderBinarySaveNamed("q2prox_startup_intro_menu_v9", program,
                                 startup_intro_menu_vs_, startup_intro_menu_fs_);
    }

    s->program = program;
    s->loc_logo_tex = qglGetUniformLocation(program, "u_logo_tex");
    s->loc_viewport = qglGetUniformLocation(program, "u_viewport");
    s->loc_logo_rect = qglGetUniformLocation(program, "u_logo_rect");
    s->loc_logo_uv = qglGetUniformLocation(program, "u_logo_uv");
    s->loc_meta = qglGetUniformLocation(program, "u_meta");
    s->loc_output = qglGetUniformLocation(program, "u_output");
    s->loc_control = qglGetUniformLocation(program, "u_control");
    s->loc_logo_color = qglGetUniformLocation(program, "u_logo_color");
    s->loc_bloom_color = qglGetUniformLocation(program, "u_bloom_color");
    s->loc_lightning_color = qglGetUniformLocation(program, "u_lightning_color");
    s->loc_echo_bound = qglGetUniformLocation(program, "u_echo_bound");
    s->loc_echo_scene = qglGetUniformLocation(program, "u_echo_scene");
    s->loc_echo_meta = qglGetUniformLocation(program, "u_echo_meta");
    s->loc_echo_tint = qglGetUniformLocation(program, "u_echo_tint");
    s->loc_echo_glyphs = qglGetUniformLocation(program, "u_echo_glyphs");
    if (s->loc_echo_glyphs < 0)
        s->loc_echo_glyphs = qglGetUniformLocation(program, "u_echo_glyphs[0]");
    s->loc_echo_uvs = qglGetUniformLocation(program, "u_echo_uvs");
    if (s->loc_echo_uvs < 0)
        s->loc_echo_uvs = qglGetUniformLocation(program, "u_echo_uvs[0]");
    qglGenVertexArrays(1, &s->vao);
    if (!s->vao) {
        qglDeleteProgram(s->program);
        memset(s, 0, sizeof(*s));
        s->failed = true;
        return false;
    }
    /* SCR_RegisterMedia also prewarms this compositor for explicit +demo /
     * +connect starts, where no Intro pass will run and repair GL state.
     * Returning on program 0 desynchronizes the engine's shader-state cache:
     * an ordinary first 2D batch has the same shader key (GLS_DEFAULT), so it
     * skips binding the engine program. On compatibility WGL this becomes
     * untextured geometry with an identity projection (white screen quadrant).
     * Uniform initialization must preserve the caller's program, on both the
     * source-build and binary-cache paths. This query runs once per build. */
    GLint previous_program = 0;
    qglGetIntegerv(GL_CURRENT_PROGRAM, &previous_program);
    qglUseProgram(program);
    if (s->loc_logo_tex >= 0)
        qglUniform1i(s->loc_logo_tex, TMU_TEXTURE);
    qglUseProgram((GLuint)previous_program);
    return true;
}

/*
 * Shared GL discipline for every private-compositor pass.
 *
 * The save/flush/bind/restore sequence below is not boilerplate — each line
 * fixes a specific WGL-garbage / EGL-black-frame defect found the hard way.
 * A second entry point (the text echo) must therefore go through exactly this
 * code and not a well-meaning copy of it.
 */
typedef struct {
    float   scale;
    color_t color0;
    color_t color1;
    bool    scissor;
    GLint   scissor_box[4];
} startup_intro_menu_saved_t;

static struct {
    GLuint program, vao;
    GLint params, view, mode, textures[4];
    bool failed;
} menu_weather_gl;

static bool menu_weather_build(void);

static bool startup_intro_menu_enter_(startup_intro_menu_saved_t *sv, bool scenery)
{
    sv->scale = draw.scale;
    sv->color0 = draw.colors[0];
    sv->color1 = draw.colors[1];

    /* The menu renderer is a batcher. Flush queued engine geometry before
     * constructing or entering the private compositor. Construction preserves
     * the current program; the pass below owns its explicit bind/restore. */
    GL_Flush2D();
    if (scenery ? !menu_weather_build() : !startup_intro_menu_build_())
        return false;

    /* UI_Draw deliberately leaves its clip active until the next UI batch.
     * The foreground bloom/glint calls happen after UI_Draw and must cover the
     * physical viewport, so treating draw.scissor as an eligibility failure
     * silently deleted those stages.  Preserve the exact driver box, suspend
     * clipping only for this pass, then put it back verbatim. */
    sv->scissor = draw.scissor;
    sv->scissor_box[0] = sv->scissor_box[1] = 0;
    sv->scissor_box[2] = sv->scissor_box[3] = 0;
    if (sv->scissor) {
        qglGetIntegerv(GL_SCISSOR_BOX, sv->scissor_box);
        qglDisable(GL_SCISSOR_TEST);
    }
    return true;
}

static void startup_intro_menu_bind_(bool over, bool scenery)
{
    /* Programmable GL_StateBits selects/binds an engine shader permutation.
     * Establish blend/depth/cull FIRST, then bind the private compositor as
     * the final program operation.  Reversing this order made the engine
     * overwrite our program and draw the fullscreen triangle through an
     * incompatible 2D VAO contract (WGL garbage / EGL black frame).
     *
     * Private compositor draws bypass the engine state cache. Force the real
     * common state here even
     * when its logical bit pattern happens to equal the preceding UI batch. */
    GL_InvalidateStateBits();
    GL_StateBits(GLS_DEPTHTEST_DISABLE | GLS_DEPTHMASK_FALSE | GLS_CULL_DISABLE |
                 (over ? GLS_BLEND_BLEND : GLS_BLEND_ADD));
    if (scenery) {
        qglUseProgram(menu_weather_gl.program);
        qglBindVertexArray(menu_weather_gl.vao);
    } else {
        qglUseProgram(s_startup_intro_menu.program);
        qglBindVertexArray(s_startup_intro_menu.vao);
    }
}

static void startup_intro_menu_leave_(const startup_intro_menu_saved_t *sv)
{
    qglUseProgram(0);
    GL_RestoreEngineVertexArrays();
    /* GL_RestoreEngineVertexArrays() has physically disabled the engine
     * attributes and deliberately leaves currentva=VA_NONE / array_bits at
     * GLA_NONE.  Do not replace that truthful cache with ~0: GL_ArrayBits on
     * the following UI batch would then skip re-enabling position/UV/colour,
     * reducing the whole menu to constant attributes (black startup frame). */
    qglActiveTexture(GL_TEXTURE0);
    for (int tmu = 0; tmu < MAX_TMUS; tmu++)
        gls.texnums[tmu] = ~(GLuint)0;
    gls.texnumcube = ~(GLuint)0;
    gls.server_tmu = MAX_TMUS;
    gls.client_tmu = MAX_TMUS;
    for (int buffer = 0; buffer < GLB_COUNT; buffer++)
        gls.currentbuffer[buffer] = ~(GLuint)0;
    gls.u_block_dirty = true;
    GL_InvalidateStateBits();
    GL_Setup2D();
    R_SetScale(sv->scale);
    draw.colors[0] = sv->color0;
    draw.colors[1] = sv->color1;

    /* Do not return with GL_CURRENT_PROGRAM == 0.  UI batching may observe the
     * same logical state bits as the previous batch and is allowed to skip a
     * redundant transition; bind a canonical engine 2D permutation now so
     * panel, logo, menu text and input feedback remain visible immediately. */
    GL_InvalidateStateBits();
    GL_StateBits(GLS_DEPTHTEST_DISABLE | GLS_DEPTHMASK_FALSE | GLS_CULL_DISABLE |
                 (gl_static.true_hdr_surface ? GLS_SCRGB_ENCODE : 0));
    if (sv->scissor) {
        qglEnable(GL_SCISSOR_TEST);
        qglScissor(sv->scissor_box[0], sv->scissor_box[1],
                   sv->scissor_box[2], sv->scissor_box[3]);
    }
}

static const char menu_weather_fs[] =
#include "menu_weather_shader.inc"
;

static bool menu_weather_build(void)
{
    if (menu_weather_gl.program) return true;
    if (menu_weather_gl.failed || !qglCreateProgram || !qglGenVertexArrays) return false;
    const char *key = "q2prox_menu_weather";
    GLuint program = GL_ShaderBinaryTryLoadNamed(key, startup_intro_menu_vs_, menu_weather_fs);
    if (!program) {
        GLuint vs = startup_intro_menu_compile_(GL_VERTEX_SHADER, startup_intro_menu_vs_);
        GLuint fs = startup_intro_menu_compile_(GL_FRAGMENT_SHADER, menu_weather_fs);
        if (vs && fs) {
            program = qglCreateProgram();
            qglAttachShader(program, vs);
            qglAttachShader(program, fs);
            GL_ShaderBinaryRetrievableHint(program);
            qglLinkProgram(program);
            GLint linked;
            qglGetProgramiv(program, GL_LINK_STATUS, &linked);
            if (linked) GL_ShaderBinarySaveNamed(key, program, startup_intro_menu_vs_, menu_weather_fs);
            else {
                char log[1024] = {0};
                qglGetProgramInfoLog(program, sizeof(log), NULL, log);
                Com_EPrintf("Menu weather link failed: %s\n", log);
                qglDeleteProgram(program);
                program = 0;
            }
        }
        if (vs) qglDeleteShader(vs);
        if (fs) qglDeleteShader(fs);
    }
    if (program) qglGenVertexArrays(1, &menu_weather_gl.vao);
    if (!program || !menu_weather_gl.vao) {
        if (program) qglDeleteProgram(program);
        menu_weather_gl.failed = true;
        return false;
    }
    menu_weather_gl.program = program;
    menu_weather_gl.params = qglGetUniformLocation(program, "params");
    menu_weather_gl.view = qglGetUniformLocation(program, "view");
    menu_weather_gl.mode = qglGetUniformLocation(program, "scene");
    const char *names[] = {"plate", "matte", "flow", "detail"};
    for (int i=0; i<4; i++) menu_weather_gl.textures[i] = qglGetUniformLocation(program,names[i]);
    return true;
}

void R_FreeMenuWeatherScenery(qhandle_t plate, qhandle_t mask, qhandle_t globe)
{
    GL_Flush2D();
    IMG_FreeMenuScenery(plate);
    IMG_FreeMenuScenery(mask);
    IMG_FreeMenuScenery(globe);
}

bool R_DrawMenuWeather(menu_weather_t scene, float seconds, float background, float effects,
                       float flash, qhandle_t plate, qhandle_t mask, qhandle_t flow, qhandle_t detail)
{
    if (!plate || !mask || !flow || (!background && !effects)) return false;
    startup_intro_menu_saved_t saved;
    if (!startup_intro_menu_enter_(&saved, true)) return false;
    startup_intro_menu_bind_(true, true);
    const qhandle_t handles[] = {plate,mask,flow,detail ? detail : flow};
    for (int i=0; i<4; i++) {
        GL_ForceTexture(i, IMG_ForHandle(handles[i])->texnum);
        qglUniform1i(menu_weather_gl.textures[i],i);
    }
    qglUniform1i(menu_weather_gl.mode,scene);
    const GLfloat params[] = {seconds,background,effects,flash};
    const GLfloat view[] = {(float)r_config.width,(float)r_config.height,
                            gl_static.true_hdr_surface ? gls.u_block.hdr_output[1] : 0, detail != 0};
    qglUniform4fv(menu_weather_gl.params,1,params);
    qglUniform4fv(menu_weather_gl.view,1,view);
    qglDrawArrays(GL_TRIANGLES,0,3);
    c.batchesDrawn2D++;
    startup_intro_menu_leave_(&saved);
    return true;
}

bool R_PrewarmStartupIntroMenuEffect(void)
{
    /* Called by the cold-start music owner after refresh init and before the
     * selected FLAC is opened.  Every timed phase lives in this one program,
     * so reaching ships/meteors/comets later cannot compile anything. */
    GL_Flush2D();
    return startup_intro_menu_build_();
}

void R_DrawStartupIntroMenuEffect(r_startup_intro_menu_stage_t stage,
                                  qhandle_t logo, int logical_w, int logical_h,
                                  int logo_x, int logo_y, int logo_w, int logo_h,
                                  double visual_seconds, uint64_t session_seed,
                                  double duration_seconds,
                                  float presentation_gain,
                                  double tail_seconds,
                                  unsigned effect_flags,
                                  const r_menu_logo_colors_t *colors)
{
    if (!logo || logical_w <= 0 || logical_h <= 0 || logo_w <= 0 || logo_h <= 0 ||
        stage < R_STARTUP_INTRO_BEHIND_PANEL || stage > R_STARTUP_MENU_LOGO_TINT || stage == 4 ||
        (stage != R_STARTUP_MENU_LOGO_TINT && !(effect_flags & (R_STARTUP_MENU_EFFECT_INTRO_SCENE |
                          R_STARTUP_MENU_EFFECT_LOGO_LIGHT |
                          R_STARTUP_MENU_EFFECT_LOGO_LIGHTNING))))
        return;

    startup_intro_menu_saved_t sv;
    if (!startup_intro_menu_enter_(&sv, false))
        return;

    const image_t *image = IMG_ForHandle(logo);
    const uint32_t folded_seed = (uint32_t)session_seed ^ (uint32_t)(session_seed >> 32);
    const float seed = (folded_seed & 0x00ffffffu) * (1.0f / 16777216.0f);
    const float time = (float)fmod(visual_seconds, 4096.0);
    const GLfloat viewport[4] = {
        (GLfloat)logical_w, (GLfloat)logical_h,
        (GLfloat)r_config.width, (GLfloat)r_config.height
    };
    const GLfloat logo_rect[4] = {
        (GLfloat)logo_x / logical_w, (GLfloat)logo_y / logical_h,
        (GLfloat)logo_w / logical_w, (GLfloat)logo_h / logical_h
    };
    const GLfloat logo_uv[4] = { image->sl, image->tl, image->sh, image->th };
    const GLfloat meta[4] = {
        time, seed, (GLfloat)stage, (GLfloat)tail_seconds
    };
    const GLfloat output[4] = {
        gl_static.true_hdr_surface ? gls.u_block.hdr_output[1] : 1.0f,
        gl_static.true_hdr_surface ? 1.0f : 0.0f,
        Q_clipf(presentation_gain, 0.0f, 1.0f),
        (GLfloat)max(duration_seconds, 10.0)
    };
    const GLfloat control[4] = {
        (effect_flags & R_STARTUP_MENU_EFFECT_INTRO_SCENE) ? 1.0f : 0.0f,
        (effect_flags & R_STARTUP_MENU_EFFECT_LOGO_LIGHT) ? 1.0f : 0.0f,
        (effect_flags & R_STARTUP_MENU_EFFECT_LOGO_LIGHTNING) ? 1.0f : 0.0f,
        (effect_flags & R_STARTUP_MENU_EFFECT_PREVIEW) ? 1.0f : 0.0f
    };

    R_StartupIntroTrace_Stage(0);           /* before any raw compositor GL */

    startup_intro_menu_bind_(stage == R_STARTUP_INTRO_BEHIND_PANEL ||
                             stage == R_STARTUP_MENU_LOGO_TINT, false);
    GL_ForceTexture(TMU_TEXTURE, image->texnum);
    if (s_startup_intro_menu.loc_viewport >= 0)
        qglUniform4fv(s_startup_intro_menu.loc_viewport, 1, viewport);
    if (s_startup_intro_menu.loc_logo_rect >= 0)
        qglUniform4fv(s_startup_intro_menu.loc_logo_rect, 1, logo_rect);
    if (s_startup_intro_menu.loc_logo_uv >= 0)
        qglUniform4fv(s_startup_intro_menu.loc_logo_uv, 1, logo_uv);
    if (s_startup_intro_menu.loc_meta >= 0)
        qglUniform4fv(s_startup_intro_menu.loc_meta, 1, meta);
    if (s_startup_intro_menu.loc_output >= 0)
        qglUniform4fv(s_startup_intro_menu.loc_output, 1, output);
    if (s_startup_intro_menu.loc_control >= 0)
        qglUniform4fv(s_startup_intro_menu.loc_control, 1, control);
    const GLfloat logo_color[4] = {
        colors ? colors->logo[0] : 1, colors ? colors->logo[1] : 1,
        colors ? colors->logo[2] : 1, colors && colors->custom ? 1 : 0
    };
    const GLfloat white[3] = {1,1,1};
    if (s_startup_intro_menu.loc_logo_color >= 0)
        qglUniform4fv(s_startup_intro_menu.loc_logo_color, 1, logo_color);
    if (s_startup_intro_menu.loc_bloom_color >= 0)
        qglUniform3fv(s_startup_intro_menu.loc_bloom_color, 1, colors ? colors->bloom : white);
    if (s_startup_intro_menu.loc_lightning_color >= 0)
        qglUniform3fv(s_startup_intro_menu.loc_lightning_color, 1, colors ? colors->lightning : white);


    qglDrawArrays(GL_TRIANGLES, 0, 3);
    c.batchesDrawn2D++;
    if (stage == R_STARTUP_INTRO_BEHIND_PANEL)
        s_startup_intro_menu.draw_calls_last = 0;
    s_startup_intro_menu.draw_calls_last++;

    R_StartupIntroTrace_Stage(1);           /* after the composite draw */

    if (R_StartupIntroTrace_SkipRestore()) {
        /* Controlled RED (session-only cvar, default 0): leave the private
         * program, VAO and poisoned caches in place.  The following UI batches
         * then draw through a state the engine cache does not describe, which
         * is exactly the failure mode under investigation, and the present
         * trace must catch it. */
        R_StartupIntroTrace_Stage(2);
        R_StartupIntroTrace_VerifyState();
        return;
    }

    startup_intro_menu_leave_(&sv);

    R_StartupIntroTrace_Stage(2);           /* after the full restore */
    R_StartupIntroTrace_VerifyState();      /* does the engine cache still tell the truth? */
}

/*
 * Q2PRO-X 1.5 — bounded text-echo pass (stage 4).
 *
 * ONE additive pass over ONE small quad beside the composition, driven by the
 * caller's scene clock and by real laid-out glyph rectangles.  It draws light
 * only: soft rim, two short crawls that ride the letter distance field, and a
 * sparse spark scatter.  The readable text itself stays with the ordinary 2D
 * batcher, so this pass can never become the thing the user reads.
 *
 * There is no second program and no second resource: this shares the already
 * prewarmed q2prox_startup_intro_menu_v6, so it cannot introduce a lazy
 * compile or a new preparation stall.
 */
void R_DrawStartupIntroTextEcho(const r_text_echo_scene_t *scene)
{
    if (!scene || scene->logical_w <= 0 || scene->logical_h <= 0 ||
        scene->num_glyphs <= 0 || !scene->glyphs || scene->glyph_atlas <= 0 ||
        scene->bound_w <= 0.0f || scene->bound_h <= 0.0f ||
        scene->alpha_gain <= 0.0f)
        return;

    startup_intro_menu_saved_t sv;
    if (!startup_intro_menu_enter_(&sv, false))
        return;

    const float inv_w = 1.0f / (float)scene->logical_w;
    const float inv_h = 1.0f / (float)scene->logical_h;

    const image_t *atlas = IMG_ForHandle(scene->glyph_atlas);
    GLfloat glyphs[R_TEXT_ECHO_MAX_GLYPHS * 4];
    GLfloat uvs[R_TEXT_ECHO_MAX_GLYPHS * 4];
    int n = min(scene->num_glyphs, R_TEXT_ECHO_MAX_GLYPHS);
    float glyph_h = 0.0f;
    for (int i = 0; i < n; i++) {
        glyphs[i * 4 + 0] = scene->glyphs[i].x * inv_w;
        glyphs[i * 4 + 1] = scene->glyphs[i].y * inv_h;
        glyphs[i * 4 + 2] = scene->glyphs[i].w * inv_w;
        glyphs[i * 4 + 3] = scene->glyphs[i].h * inv_h;
        uvs[i * 4 + 0] = scene->glyphs[i].s1;
        uvs[i * 4 + 1] = scene->glyphs[i].t1;
        uvs[i * 4 + 2] = scene->glyphs[i].s2;
        uvs[i * 4 + 3] = scene->glyphs[i].t2;
        glyph_h = max(glyph_h, glyphs[i * 4 + 3]);
    }
    if (glyph_h <= 0.0f) {
        startup_intro_menu_leave_(&sv);
        return;
    }

    const GLfloat viewport[4] = {
        (GLfloat)scene->logical_w, (GLfloat)scene->logical_h,
        (GLfloat)r_config.width, (GLfloat)r_config.height
    };
    const GLfloat meta[4] = { 0.0f, 0.0f, 4.0f, 0.0f };
    const GLfloat output[4] = {
        gl_static.true_hdr_surface ? gls.u_block.hdr_output[1] : 1.0f,
        gl_static.true_hdr_surface ? 1.0f : 0.0f,
        Q_clipf(scene->presentation_gain, 0.0f, 1.0f),
        10.0f
    };
    const GLfloat bound[4] = {
        scene->bound_x * inv_w, scene->bound_y * inv_h,
        scene->bound_w * inv_w, scene->bound_h * inv_h
    };
    const GLfloat scene_v[4] = {
        Q_clipf(scene->alpha_gain, 0.0f, 1.0f),
        Q_clipf(scene->spread, 0.0f, 1.0f),
        Q_clipf(scene->spark_gain, 0.0f, 1.0f),
        Q_clipf(scene->crawl_gain, 0.0f, 1.0f)
    };
    const GLfloat echo_meta[4] = {
        (GLfloat)n,
        (GLfloat)fmod((double)scene->scene_seconds, 4096.0),
        (GLfloat)((scene->seed & 0x00ffffffu) * (1.0f / 16777216.0f)),
        glyph_h
    };
    const GLfloat echo_tint[4] = {
        (GLfloat)((scene->tint_rgb >> 16) & 255u) * (1.0f / 255.0f),
        (GLfloat)((scene->tint_rgb >> 8) & 255u) * (1.0f / 255.0f),
        (GLfloat)(scene->tint_rgb & 255u) * (1.0f / 255.0f),
        Q_clipf(scene->screen_light, 0.0f, 1.0f)
    };
    const GLfloat control[4] = {
        max(scene->glyph_scale, 0.01f),
        (GLfloat)Q_clip(scene->effect_variant, 0, 3),
        1.0f / max((float)atlas->upload_width, 1.0f),
        1.0f / max((float)atlas->upload_height, 1.0f)
    };

    R_StartupIntroTrace_Stage(0);           /* before any raw compositor GL */

    startup_intro_menu_bind_(false, false);        /* additive light, never a fill */
    GL_ForceTexture(TMU_TEXTURE, atlas->texnum);
    if (s_startup_intro_menu.loc_viewport >= 0)
        qglUniform4fv(s_startup_intro_menu.loc_viewport, 1, viewport);
    if (s_startup_intro_menu.loc_meta >= 0)
        qglUniform4fv(s_startup_intro_menu.loc_meta, 1, meta);
    if (s_startup_intro_menu.loc_output >= 0)
        qglUniform4fv(s_startup_intro_menu.loc_output, 1, output);
    if (s_startup_intro_menu.loc_control >= 0)
        qglUniform4fv(s_startup_intro_menu.loc_control, 1, control);
    if (s_startup_intro_menu.loc_echo_bound >= 0)
        qglUniform4fv(s_startup_intro_menu.loc_echo_bound, 1, bound);
    if (s_startup_intro_menu.loc_echo_scene >= 0)
        qglUniform4fv(s_startup_intro_menu.loc_echo_scene, 1, scene_v);
    if (s_startup_intro_menu.loc_echo_meta >= 0)
        qglUniform4fv(s_startup_intro_menu.loc_echo_meta, 1, echo_meta);
    if (s_startup_intro_menu.loc_echo_tint >= 0)
        qglUniform4fv(s_startup_intro_menu.loc_echo_tint, 1, echo_tint);
    if (s_startup_intro_menu.loc_echo_glyphs >= 0)
        qglUniform4fv(s_startup_intro_menu.loc_echo_glyphs, n, glyphs);
    if (s_startup_intro_menu.loc_echo_uvs >= 0)
        qglUniform4fv(s_startup_intro_menu.loc_echo_uvs, n, uvs);

    qglDrawArrays(GL_TRIANGLES, 0, 3);
    c.batchesDrawn2D++;
    s_startup_intro_menu.echo_draw_calls_last++;

    R_StartupIntroTrace_Stage(1);           /* after the composite draw */

    if (R_StartupIntroTrace_SkipRestore()) {
        R_StartupIntroTrace_Stage(2);
        R_StartupIntroTrace_VerifyState();
        return;
    }

    startup_intro_menu_leave_(&sv);

    R_StartupIntroTrace_Stage(2);           /* after the full restore */
    R_StartupIntroTrace_VerifyState();      /* does the engine cache still tell the truth? */
}

void R_GetStartupIntroTextEchoDiagnostics(bool *ready, unsigned *draw_calls_last)
{
    if (ready) *ready = s_startup_intro_menu.program != 0;
    if (draw_calls_last) *draw_calls_last = s_startup_intro_menu.echo_draw_calls_last;
    s_startup_intro_menu.echo_draw_calls_last = 0;
}

void R_GetStartupIntroMenuDiagnostics(bool *ready, bool *failed,
                                      unsigned *draw_calls_last)
{
    if (ready) *ready = s_startup_intro_menu.program != 0;
    if (failed) *failed = s_startup_intro_menu.failed;
    if (draw_calls_last) *draw_calls_last = s_startup_intro_menu.draw_calls_last;
}

void GL_StartupIntroMenuShutdown(void)
{
    if (menu_weather_gl.program) qglDeleteProgram(menu_weather_gl.program);
    if (menu_weather_gl.vao) qglDeleteVertexArrays(1, &menu_weather_gl.vao);
    memset(&menu_weather_gl, 0, sizeof(menu_weather_gl));
    if (s_startup_intro_menu.program)
        qglDeleteProgram(s_startup_intro_menu.program);
    if (s_startup_intro_menu.vao)
        qglDeleteVertexArrays(1, &s_startup_intro_menu.vao);
    memset(&s_startup_intro_menu, 0, sizeof(s_startup_intro_menu));
}

#if USE_DEBUG

qhandle_t r_charset;

static void Draw_Stringf(int x, int y, const char *fmt, ...)
{
    va_list argptr;
    char buffer[MAX_STRING_CHARS];

    va_start(argptr, fmt);
    Q_vsnprintf(buffer, sizeof(buffer), fmt, argptr);
    va_end(argptr);

    R_DrawString(x, y, 0, -1, buffer, r_charset);
}

void Draw_Stats(void)
{
    int x = 10, y = 10;

    R_SetScale(1.0f / get_auto_scale());
    R_DrawFill8(8, 8, 25*8, 24*10+2, 4);

    Draw_Stringf(x, y, "Nodes visible  : %i", glr.nodes_visible); y += 10;
    Draw_Stringf(x, y, "Nodes culled   : %i", c.nodesCulled); y += 10;
    Draw_Stringf(x, y, "Nodes drawn    : %i", c.nodesDrawn); y += 10;
    Draw_Stringf(x, y, "Leaves drawn   : %i", c.leavesDrawn); y += 10;
    Draw_Stringf(x, y, "Faces drawn    : %i", c.facesDrawn); y += 10;
    Draw_Stringf(x, y, "Faces culled   : %i", c.facesCulled); y += 10;
    Draw_Stringf(x, y, "Boxes culled   : %i", c.boxesCulled); y += 10;
    Draw_Stringf(x, y, "Spheres culled : %i", c.spheresCulled); y += 10;
    Draw_Stringf(x, y, "RtBoxes culled : %i", c.rotatedBoxesCulled); y += 10;
    Draw_Stringf(x, y, "Shadows culled : %i", c.shadowsCulled); y += 10;
    Draw_Stringf(x, y, "Tris drawn     : %i", c.trisDrawn); y += 10;
    Draw_Stringf(x, y, "Tex switches   : %i", c.texSwitches); y += 10;
    Draw_Stringf(x, y, "Tex uploads    : %i", c.texUploads); y += 10;
    Draw_Stringf(x, y, "LM texels      : %i", c.lightTexels); y += 10;
    Draw_Stringf(x, y, "Batches drawn  : %i", c.batchesDrawn); y += 10;
    Draw_Stringf(x, y, "Faces / batch  : %.1f", c.batchesDrawn ? (float)c.facesDrawn / c.batchesDrawn : 0.0f); y += 10;
    Draw_Stringf(x, y, "Tris / batch   : %.1f", c.batchesDrawn ? (float)c.facesTris / c.batchesDrawn : 0.0f); y += 10;
    Draw_Stringf(x, y, "2D batches     : %i", c.batchesDrawn2D); y += 10;
    Draw_Stringf(x, y, "Total entities : %i", glr.fd.num_entities); y += 10;
    Draw_Stringf(x, y, "Total dlights  : %i", glr.fd.num_dlights); y += 10;
    Draw_Stringf(x, y, "Total particles: %i", glr.fd.num_particles); y += 10;
    Draw_Stringf(x, y, "Uniform uploads: %i", c.uniformUploads); y += 10;
    Draw_Stringf(x, y, "Array binds    : %i", c.vertexArrayBinds); y += 10;
    Draw_Stringf(x, y, "Occl. queries  : %i", c.occlusionQueries); y += 10;

    R_SetScale(1.0f);
}

void Draw_Lightmaps(void)
{
    int block = lm.block_size;
    int rows = 0, cols = 0;

    while (block) {
        rows = max(r_config.height / block, 1);
        cols = max(lm.nummaps / rows, 1);
        if (cols * block <= r_config.width)
            break;
        block >>= 1;
    }

    for (int i = 0; i < cols; i++) {
        for (int j = 0; j < rows; j++) {
            int k = j * cols + i;
            if (k < lm.nummaps)
                GL_StretchPic_(block * i, block * j, block, block,
                               0, 0, 1, 1, U32_WHITE, lm.texnums[k], 0);
        }
    }
}

void Draw_Scrap(void)
{
    GL_StretchPic_(0, 0, 256, 256,
                   0, 0, 1, 1, U32_WHITE, TEXNUM_SCRAP, IF_PALETTED | IF_TRANSPARENT);
}

#endif
