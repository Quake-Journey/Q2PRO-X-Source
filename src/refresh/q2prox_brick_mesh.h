/* Copyright (C) 2026 Q2PRO-X. GPL-2.0-or-later.
 * Rectangular masonry topology, clipped to the original BSP triangle.
 * No renderer state, allocation, camera or quality dependency. */
#pragma once
#include <math.h>
#include <stdint.h>
#include <limits.h>

typedef struct { double uv[2], bc[3], height; } q2px_brick_vertex_t;
typedef void (*q2px_brick_emit_t)(void *, const q2px_brick_vertex_t[3]);
typedef struct { double course, length, joint, bevel, irregularity; uint32_t seed; } q2px_brick_grid_t;

/* The low 16 bits convert exactly on CPU and GPU. No sin()/float hash drift. */
static double q2px_brick_row_shift(int row, const q2px_brick_grid_t *g)
{
    uint32_t h = (uint32_t)row * 1664525u + g->seed * 1013904223u;
    h ^= h >> 16; h *= 2246822519u; h ^= h >> 13;
    return 0.5 * (row - 2.0 * floor(row * 0.5))
         + g->irregularity * ((h & 65535u) / 65535.0 - 0.5) * 0.45;
}

static int q2px_brick_clip(q2px_brick_vertex_t *out,
                           const q2px_brick_vertex_t *in, int count, int axis)
{
    int n = 0;
    for (int i = 0; i < count; i++) {
        const q2px_brick_vertex_t *a = &in[i], *b = &in[(i + 1) % count];
        const double da = a->bc[axis], db = b->bc[axis];
        if (da >= 0.0) out[n++] = *a;
        if ((da < 0.0) != (db < 0.0)) {
            const double t = da / (da - db);
            q2px_brick_vertex_t *v = &out[n++];
            for (int k = 0; k < 2; k++) v->uv[k] = a->uv[k] + t * (b->uv[k] - a->uv[k]);
            for (int k = 0; k < 3; k++) v->bc[k] = a->bc[k] + t * (b->bc[k] - a->bc[k]);
            v->bc[axis] = 0.0;
            v->height = a->height + t * (b->height - a->height);
        }
    }
    return n;
}

static int q2px_brick_facet(const double source[3][2], double det,
                            const double corners[3][3], q2px_brick_emit_t emit, void *opaque)
{
    q2px_brick_vertex_t p[2][12];
    for (int i = 0; i < 3; i++) {
        q2px_brick_vertex_t *v = &p[0][i];
        v->uv[0] = corners[i][0]; v->uv[1] = corners[i][1]; v->height = corners[i][2];
        double x = v->uv[0] - source[0][0], y = v->uv[1] - source[0][1];
        v->bc[1] = (x * (source[2][1] - source[0][1]) - y * (source[2][0] - source[0][0])) / det;
        v->bc[2] = ((source[1][0] - source[0][0]) * y - (source[1][1] - source[0][1]) * x) / det;
        v->bc[0] = 1.0 - v->bc[1] - v->bc[2];
    }
    int n = 3, buf = 0;
    for (int axis = 0; axis < 3 && n; axis++) {
        n = q2px_brick_clip(p[1 - buf], p[buf], n, axis); buf = 1 - buf;
    }
    int result = 0;
    for (int i = 1; i + 1 < n; i++) {
        q2px_brick_vertex_t tri[3] = {p[buf][0], p[buf][i], p[buf][i + 1]};
        double area = (tri[1].uv[0] - tri[0].uv[0]) * (tri[2].uv[1] - tri[0].uv[1])
                    - (tri[1].uv[1] - tri[0].uv[1]) * (tri[2].uv[0] - tri[0].uv[0]);
        if (fabs(area) < 1e-10) continue;
        if (area * det < 0.0) { q2px_brick_vertex_t tmp = tri[1]; tri[1] = tri[2]; tri[2] = tmp; }
        if (emit) emit(opaque, tri);
        result++;
    }
    return result;
}

/* Eighteen planar facets per complete brick: mortar ring, bevel ring, top.
 * Their edges follow both height-field breakpoints, so extra tessellation
 * cannot change the rectangle into a sampled sawtooth. */
static int q2px_brick_mesh(const double source[3][2], const q2px_brick_grid_t *g,
                           q2px_brick_emit_t emit, void *opaque)
{
    const double det = (source[1][0]-source[0][0])*(source[2][1]-source[0][1])
                     -(source[1][1]-source[0][1])*(source[2][0]-source[0][0]);
    if (fabs(det) < 1e-10) return 0;
    double ymin = source[0][1], ymax = ymin;
    for (int i=1;i<3;i++) { ymin=fmin(ymin,source[i][1]); ymax=fmax(ymax,source[i][1]); }
    int total = 0;
    for (int row=(int)floor(ymin/g->course); row<=(int)floor(ymax/g->course); row++) {
        double y0=row*g->course, y1=y0+g->course;
        /* Intersect the triangle with this course before enumerating columns.
         * Thin diagonal BSP faces must not pay for their entire bounding box. */
        double xmin=HUGE_VAL,xmax=-HUGE_VAL;
        for (int i=0;i<3;i++) {
            const double *a=source[i], *b=source[(i+1)%3];
            if (a[1]>=y0 && a[1]<=y1) { xmin=fmin(xmin,a[0]); xmax=fmax(xmax,a[0]); }
            for(int side=0;side<2;side++) {
                double y=side?y1:y0;
                if ((a[1]<y)!=(b[1]<y)) {
                    double x=a[0]+(y-a[1])*(b[0]-a[0])/(b[1]-a[1]);
                    xmin=fmin(xmin,x); xmax=fmax(xmax,x);
                }
            }
        }
        if (xmin>xmax) continue;
        double bond=q2px_brick_row_shift(row,g);
        for(int col=(int)floor(xmin/g->length+bond);col<=(int)floor(xmax/g->length+bond);col++) {
            double x0=(col-bond)*g->length, x1=x0+g->length;
            double rings[3][4][3];
            for(int r=0;r<3;r++) {
                double inset=r==0?0.0:r==1?g->joint:g->joint+g->bevel;
                double xy[4][2]={{x0+inset,y0+inset},{x1-inset,y0+inset},
                                 {x1-inset,y1-inset},{x0+inset,y1-inset}};
                for(int k=0;k<4;k++) { rings[r][k][0]=xy[k][0]; rings[r][k][1]=xy[k][1]; rings[r][k][2]=r==2?1.0:0.0; }
            }
            for(int r=0;r<2;r++) for(int side=0;side<4;side++) {
                int next=(side+1)%4;
                for(int t=0;t<2;t++) {
                    double tri[3][3];
                    const double *a=rings[r][side], *b=t?rings[r+1][next]:rings[r][next];
                    const double *c=t?rings[r+1][side]:rings[r+1][next];
                    for(int k=0;k<3;k++) {tri[0][k]=a[k];tri[1][k]=b[k];tri[2][k]=c[k];}
                    total+=q2px_brick_facet(source,det,tri,emit,opaque);
                }
            }
            for(int t=0;t<2;t++) {
                double tri[3][3];
                for(int k=0;k<3;k++) {tri[0][k]=rings[2][0][k];tri[1][k]=rings[2][t+1][k];tri[2][k]=rings[2][t+2][k];}
                total+=q2px_brick_facet(source,det,tri,emit,opaque);
            }
            if(total>INT_MAX/3-128) return -1;
        }
    }
    return total;
}
