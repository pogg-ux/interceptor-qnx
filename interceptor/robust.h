/*
 * Robust average for Teach Mode: drop readings far from the middle of the
 * pack (median +/- 3.5 robust spreads), then average what's left. One fluke
 * reading can't move the median, so it can't hide itself.
 */
#ifndef ROBUST_H
#define ROBUST_H
#include <math.h>
#include <stdlib.h>
#include <string.h>

static int robust_cmp(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}

static double robust_median(double *v, int n)   /* sorts v */
{
    qsort(v, (size_t)n, sizeof *v, robust_cmp);
    return n % 2 ? v[n / 2] : 0.5 * (v[n / 2 - 1] + v[n / 2]);
}

/* x: n readings. floor_abs / floor_pct: the keep-band is never narrower than
 * these (so steady readings with tiny jitter aren't thrown out).
 * Returns how many readings were kept; mean/sd are of the kept ones. */
static int robust_stats(const double *x, int n, double floor_abs, double floor_pct, double *mean, double *sd)
{
    if (n <= 0) return 0;
    double a[128], d[128];
    if (n > 128) n = 128;
    memcpy(a, x, (size_t)n * sizeof *a);
    double med = robust_median(a, n);
    for (int i = 0; i < n; i++) d[i] = fabs(x[i] - med);
    double mad = robust_median(d, n) * 1.4826;          /* ~ standard deviation for normal data */
    double band = 3.5 * mad;
    if (band < floor_abs) band = floor_abs;
    if (band < floor_pct * fabs(med)) band = floor_pct * fabs(med);
    double s = 0, s2 = 0;
    int k = 0;
    for (int i = 0; i < n; i++)
        if (fabs(x[i] - med) <= band) { s += x[i]; s2 += x[i] * x[i]; k++; }
    if (k == 0) { *mean = med; *sd = 0; return 0; }
    *mean = s / k;
    double var = k > 1 ? (s2 - s * s / k) / (k - 1) : 0;
    *sd = var > 0 ? sqrt(var) : 0;
    return k;
}
#endif
