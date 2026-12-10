// Geometry shared by the HUD, menu previews and 2D renderer.
#pragma once

enum { ARMS_CROSS, ARMS_T, ARMS_HORIZONTAL, ARMS_CORNERS, ARMS_NONE };

typedef struct {
    int arms, length, gap;
    float thickness;
    int dot, ring, outline;
} crosshair_design_t;

static inline int CH_DesignReach(const crosshair_design_t *d)
{
    int arms = d->arms == ARMS_NONE || !d->length ? 0 : max(d->gap + d->length, (int)ceilf(d->thickness * .5f));
    return max(arms, max(d->ring, (d->dot + 1) / 2)) + d->outline;
}

void R_DrawCrosshairDesign(const crosshair_design_t *design, int x, int y, float scale, uint32_t color);

#define CH_WEIGHT_GRID 9
typedef struct {
    int width, height;         // sample grid spanning the physical rectangle
    float left, top, w, h;    // content-local display coordinates
    byte *enemy;
    float *depth;             // camera-forward distance to the nearest model
} crosshair_mask_t;

void R_CrosshairWeights(const crosshair_design_t *design, qhandle_t pic, byte weights[CH_WEIGHT_GRID * CH_WEIGHT_GRID]);
void R_SetCrosshairMask(const crosshair_mask_t *mask);
void R_SetCrosshairMotion(float x, float y);

typedef struct crosshair_raster_s {
    crosshair_mask_t mask;
    vec3_t eye, axis[3];
    float cx, cy, fx, fy;
} crosshair_raster_t;
