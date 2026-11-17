/* Conservative screen footprint of a displaced mirror receiver. */
#ifndef GL_MIRROR_SAMPLE_BOUNDS_H
#define GL_MIRROR_SAMPLE_BOUNDS_H

#include <stdbool.h>
#include <math.h>
#include <float.h>

/* Clip the box edges at positive homogeneous W before projecting. A floor
 * straddling the eye plane still occupies only the lower part of the image;
 * treating every such box as full-screen wastes most reflected-world work.
 * The extrema of the clipped convex box occur at its surviving vertices and
 * edge intersections. Invalid data requests the full-target fallback. */
static inline bool mirror_sample_bounds_add_clipped(float ndc[4], const float m[16],
                                                    const float mins[3], const float maxs[3])
{
    double p[8][3]; /* homogeneous X, Y, W */
    const double near_w = 0.001;
    for (int i = 0; i < 8; i++) {
        double v[3];
        for (int a = 0; a < 3; a++) {
            if (!isfinite(mins[a]) || !isfinite(maxs[a]) || mins[a] > maxs[a])
                return false;
            v[a] = (i & (1 << a)) ? maxs[a] : mins[a];
        }
        for (int a = 0; a < 3; a++) {
            int row = a == 2 ? 3 : a;
            p[i][a] = m[row]*v[0] + m[4+row]*v[1] + m[8+row]*v[2] + m[12+row];
            if (!isfinite(p[i][a])) return false;
        }
    }
    for (int i = 0; i < 8; i++) {
        for (int edge = -1; edge < 3; edge++) {
            double q[3];
            if (edge < 0) {
                if (p[i][2] < near_w) continue;
                for (int a = 0; a < 3; a++) q[a] = p[i][a];
            } else {
                if (i & (1 << edge)) continue;
                int j = i | (1 << edge);
                if ((p[i][2] < near_w) == (p[j][2] < near_w)) continue;
                double t = (near_w-p[i][2])/(p[j][2]-p[i][2]);
                for (int a = 0; a < 2; a++) q[a] = p[i][a]+t*(p[j][a]-p[i][a]);
                q[2] = near_w;
            }
            const float x = (float)fmax(-1.0, fmin(1.0, q[0]/q[2]));
            const float y = (float)fmax(-1.0, fmin(1.0, q[1]/q[2]));
            ndc[0]=fminf(ndc[0],x); ndc[1]=fminf(ndc[1],y);
            ndc[2]=fmaxf(ndc[2],x); ndc[3]=fmaxf(ndc[3],y);
        }
    }
    return true;
}

/* Positive homogeneous W makes each projected coordinate a linear-fractional
 * function whose extrema over a box occur at corners. Any uncertain/eye-plane
 * crossing box requests a full-target fallback instead of guessing a rectangle.
 * Expand in WORLD space before projection: a fixed screen pad cannot cover a
 * displaced brick viewed near its silhouette. */
static inline bool mirror_sample_bounds_add(float ndc[4], const float m[16],
                                            const float mins[3],
                                            const float maxs[3], float expand)
{
    if (!isfinite(expand) || expand < 0.0f)
        return false;
    for (int corner = 0; corner < 8; corner++) {
        double p[3];
        for (int a = 0; a < 3; a++)
            p[a] = (corner & (1 << a)) ? (double)maxs[a] + expand
                                      : (double)mins[a] - expand;
        const double w = m[3]*p[0] + m[7]*p[1] + m[11]*p[2] + m[15];
        if (!isfinite(w) || w <= 0.001)
            return false;
        const double x = (m[0]*p[0] + m[4]*p[1] + m[8]*p[2] + m[12]) / w;
        const double y = (m[1]*p[0] + m[5]*p[1] + m[9]*p[2] + m[13]) / w;
        if (!isfinite(x) || !isfinite(y))
            return false;
        /* Values outside the target cannot be sampled; clamp before conversion
         * to float so extreme custom-map coordinates cannot overflow an int. */
        const float cx = (float)fmax(-1.0, fmin(1.0, x));
        const float cy = (float)fmax(-1.0, fmin(1.0, y));
        ndc[0] = fminf(ndc[0], cx); ndc[1] = fminf(ndc[1], cy);
        ndc[2] = fmaxf(ndc[2], cx); ndc[3] = fmaxf(ndc[3], cy);
    }
    return true;
}

static inline bool mirror_sample_bounds_rect(const float ndc[4], int sw, int sh,
                                             int rect[4])
{
    if (sw <= 0 || sh <= 0 || !isfinite(ndc[0]) || !isfinite(ndc[1])
        || !isfinite(ndc[2]) || !isfinite(ndc[3])
        || ndc[0] > ndc[2] || ndc[1] > ndc[3])
        return false;
    /* Mirror roughness takes taps at at most 8 texels. Sixteen also covers
     * bilinear support, raster rounding and fragment derivative helper quads.
     * This is a sample-support margin, NOT the geometry-displacement bound. */
    const int pad = 16;
    const int x0 = (int)fmax(0.0, floor((ndc[0]*0.5 + 0.5)*sw) - pad);
    const int y0 = (int)fmax(0.0, floor((ndc[1]*0.5 + 0.5)*sh) - pad);
    const int x1 = (int)fmin((double)sw, ceil((ndc[2]*0.5 + 0.5)*sw) + pad);
    const int y1 = (int)fmin((double)sh, ceil((ndc[3]*0.5 + 0.5)*sh) + pad);
    if (x1 <= x0 || y1 <= y0)
        return false;
    rect[0] = x0; rect[1] = y0; rect[2] = x1-x0; rect[3] = y1-y0;
    return true;
}

/* Pull the sampled pixel rectangle back into world-space side planes. This
 * rejects geometry before tessellation; scissoring alone only saves fragments.
 * Keep the real projection/viewport and clip each displaced BSP node with the
 * ordinary clipper. max_abs bounds the complete displaced world, allowing the
 * float plane conversion and float dot-product error to be biased OUTWARD. */
static inline bool mirror_sample_frustum(float planes[4][4], const float m[16],
                                        const int rect[4], int sw, int sh,
                                        const float max_abs[3])
{
    if (sw <= 0 || sh <= 0 || rect[0] < 0 || rect[1] < 0
        || rect[2] <= 0 || rect[3] <= 0
        || rect[0] > sw - rect[2] || rect[1] > sh - rect[3])
        return false;
    for (int a = 0; a < 3; a++)
        if (!isfinite(max_abs[a]) || max_abs[a] < 0.0f)
            return false;
    for (int i = 0; i < 16; i++)
        if (!isfinite(m[i]))
            return false;

    /* Additional helper-quad/raster margin. The sample rectangle already
     * contains the full geometry-displacement and roughness-filter support. */
    const double edge[4] = {
        2.0 * (rect[0] - 2.0) / sw - 1.0,
        2.0 * ((double)rect[0] + rect[2] + 2.0) / sw - 1.0,
        2.0 * (rect[1] - 2.0) / sh - 1.0,
        2.0 * ((double)rect[1] + rect[3] + 2.0) / sh - 1.0
    };
    for (int i = 0; i < 4; i++) {
        double q[4];
        const int row = i / 2;
        const double sign = (i & 1) ? -1.0 : 1.0;
        for (int a = 0; a < 4; a++)
            q[a] = sign * (m[a * 4 + row] - edge[i] * m[a * 4 + 3]);
        const double length = sqrt(q[0]*q[0] + q[1]*q[1] + q[2]*q[2]);
        if (!isfinite(length) || length < 1.0e-12)
            return false;
        const double dist = -q[3] / length;
        if (!isfinite(dist) || fabs(dist) > FLT_MAX * 0.25)
            return false;
        double error = 0.001 + fabs((double)(float)dist - dist);
        double magnitude = fabs(dist);
        for (int a = 0; a < 3; a++) {
            planes[i][a] = (float)(q[a] / length);
            error += fabs((double)planes[i][a] - q[a] / length) * max_abs[a];
            magnitude += fabs((double)planes[i][a]) * max_abs[a];
        }
        error += 8.0 * FLT_EPSILON * magnitude;
        planes[i][3] = nextafterf((float)(dist - error), -INFINITY);
    }
    return true;
}
#endif
