/* Pure policy math; damage rounding remains server authority. */
#pragma once
#include <math.h>
static inline double HA_Protection(double h, double a, double p, int power, double cells)
{
    if (h <= 0) return 0;
    double e = h + fmin(fmax(a, 0), h * p / (1 - p));
    if (power == 2) e += fmin(2 * cells, 2 * e);
    else if (power == 1) e += .35 * fmin(cells, e / 2);
    return e;
}
static inline int HA_Band(double score, const int *limits)
{
    int band = 0;
    while (band < 8 && floor(score) >= limits[band]) band++;
    return band;
}
static inline int HA_ValidLimits(const int *limits)
{
    for (int i = 0; i < 8; i++)
        if (limits[i] < 1 || limits[i] > 10000 || (i && limits[i] <= limits[i-1])) return 0;
    return 1;
}
