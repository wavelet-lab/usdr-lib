// Copyright (c) 2023-2024 Wavelet Lab
// SPDX-License-Identifier: MIT

#include "opt_func.h"
#include <limits.h>
#include <errno.h>
#include <usdr_logging.h>
#include <stdio.h>
#include <math.h>
#include <stdlib.h>

int find_golden_min(int start, int stop, void* param, evaluate_fn_t fn, int* px, int* pv, int exparam)
{
    float gr = 0.61803398875f;
    // The search narrows [a; b] from both sides and needs a <= b; the order
    // the caller gave the ends in does not matter
    int a = (start <= stop) ? start : stop;
    int b = (start <= stop) ? stop : start;
    int d = (b - a) * gr;
    int x1 = a + d;
    int x2 = b - d;
    int res;
    int f1, f2;
    res = fn(param, x1, &f1);
    if (res)
        return res;

    res = fn(param, x2, &f2);
    if (res)
        return res;

    while (d > 0) {
        if (f1 < f2) {
            a = x2;
            x2 = x1;
            f2 = f1;
            d = (b - a) * gr;
            if (d == 0)
                break;
            x1 = a + d;

            res = fn(param, x1, &f1);
            if (res)
                return res;

        } else {
            b = x1;
            x1 = x2;
            f1 = f2;
            d = (b - a) * gr;
            if (d == 0)
                break;
            x2 = b - d;

            res = fn(param, x2, &f2);
            if (res)
                return res;
        }
    }

    *px = x1;
    *pv = f1;
    return 0;
}


int find_iterate_min(int start, int stop, void* param, evaluate_fn_t fn, int* px, int* pv, int exparam)
{
    // exparam is the number of points to skip between two evaluations
    if (exparam < 0)
        return -EINVAL;

    // In 64 bits, so that neither the step nor the last increment can overflow
    const int64_t step = (int64_t)exparam + 1;
    const int64_t delta = (start > stop) ? -step : step;
    int64_t i;
    int res;
    int ev;
    int best = INT_MAX;
    int best_i = start;

    // Both ends belong to the range and start is always evaluated, so there is
    // always a point to return
    for (i = start; (delta > 0) ? (i <= stop) : (i >= stop); i += delta) {
        res = fn(param, (int)i, &ev);
        if (res)
            return res;

        if (ev < best) {
            best = ev;
            best_i = (int)i;
        }
    }

    *px = best_i;
    *pv = best;
    return 0;
}


struct _helper_fn_data
{
    evaluate_fnN_t func;
    void* param;
    int idx;
   // int exparam; //Extra parameter
};

// A point moved by an offset and kept inside [min; max]; in 64 bits, the sum
// of two valid values may not fit into int
static int _offset_clamped(int v, int off, int min, int max)
{
    int64_t r = (int64_t)v + off;
    return (r < min) ? min : (r > max) ? max : (int)r;
}

static int _helper_find_best_eval(void* param, int value, int* func)
{
    struct _helper_fn_data *fd = (struct _helper_fn_data *)param;
    int res = fd->func(fd->param, fd->idx, value, func);
    USDR_LOG("OPTF", USDR_LOG_ERROR, " iteration idx=%d i=%d f=%d\n",
             fd->idx, value, *func);
    return res;
}

int find_best_2d(struct opt_iteration2d *ops, unsigned max_count, void* param, int stop_when,
                 int *px, int *py, int *pfxy)
{
    int fxy = INT_MAX;
    int res;
    unsigned iter;

    if (max_count == 0)
        return -EINVAL;
    for (iter = 0; iter < max_count; iter++) {
        if (ops[iter].limit[0].min > ops[iter].limit[0].max || ops[iter].limit[1].min > ops[iter].limit[1].max)
            return -EINVAL;
    }

    // The limits of the first stage are the range of each parameter
    int xmin = ops[0].limit[0].min;
    int xmax = ops[0].limit[0].max;
    int ymin = ops[0].limit[1].min;
    int ymax = ops[0].limit[1].max;
    int x = ((int64_t)xmin + xmax) / 2;
    int y = ((int64_t)ymin + ymax) / 2;
    struct _helper_fn_data fd;
    fd.param = param;
    int bx = x;
    int by = y;
    int bfxy;

    // Set initial Y as we're goint to iterate over X
    ops[0].func(fd.param, 1, y, NULL);
    bfxy = fxy;

    for (iter = 0; iter < max_count; iter++) {
        struct opt_iteration2d *c = &ops[iter];
        //fd.exparam = ops->exparam;
        fd.func = c->func;
        fd.idx = 0;
        // The first stage searches the whole range. The limits of a later
        // stage are offsets from the best point so far; the window is cut to
        // the range, down to its nearest end if it lies outside altogether
        const bool whole = (iter == 0);
        res = c->sf(whole ? xmin : _offset_clamped(x, c->limit[0].min, xmin, xmax),
                    whole ? xmax : _offset_clamped(x, c->limit[0].max, xmin, xmax),
                    (void*)&fd, _helper_find_best_eval, &x, &fxy, c->exparam);
        if (res)
            return res;

        if (fxy < bfxy) {
            bx = x;
            bfxy = fxy;
        }
        c->func(fd.param, 0, bx, NULL);

        fd.idx = 1;
        res = c->sf(whole ? ymin : _offset_clamped(y, c->limit[1].min, ymin, ymax),
                    whole ? ymax : _offset_clamped(y, c->limit[1].max, ymin, ymax),
                    (void*)&fd, _helper_find_best_eval, &y, &fxy, c->exparam);
        if (res)
            return res;

        if (fxy < bfxy) {
            by = y;
            bfxy = fxy;
        }
        USDR_LOG("OPTF", USDR_LOG_ERROR, "Best2D Iteration %d: best X=%d Y=%d F=%d\n",
                 iter, bx, by, bfxy);

        c->func(fd.param, 1, by, NULL);

        if (fxy < stop_when)
            break;

        // Start over with the best
        x = bx;
        y = by;
    }


    *px = bx;
    *py = by;
    *pfxy = bfxy;
    return 0;
}

#define QUAD_CACHE_SIZE 128
#define QUAD_MAX_PATTERNS 10

struct _quad_state
{
    void* param;
    evaluate_xy_fn_t fn;
    unsigned n;
    struct { int x, y, f; unsigned logdur; } c[QUAD_CACHE_SIZE];
};

static int _clamp_int(int64_t v, int min, int max)
{
    return (v < min) ? min : (v > max) ? max : (int)v;
}

// A reading of (x, y) over logdur, measured again only if not taken over that duration already
static int _quad_eval(struct _quad_state* s, int x, int y, unsigned logdur, int* f)
{
    unsigned i;
    int res;
    for (i = 0; i < s->n; i++) {
        if (s->c[i].x == x && s->c[i].y == y && s->c[i].logdur == logdur) {
            *f = s->c[i].f;
            return 0;
        }
    }
    res = s->fn(s->param, x, y, logdur, f);
    if (res)
        return res;

    USDR_LOG("OPTF", USDR_LOG_INFO, " quad x=%d y=%d d=%u f=%d\n", x, y, logdur, *f);
    if (s->n == QUAD_CACHE_SIZE)
        return 0; // Not kept, measured again if asked again
    i = s->n++;
    s->c[i].x = x;
    s->c[i].y = y;
    s->c[i].f = *f;
    s->c[i].logdur = logdur;
    return 0;
}

// Weighted least squares p = k0 x^2 + k1 y^2 + k2 x y + k3 x + k4 y + k5
static int _quad_fit(const double* x, const double* y, const double* p, const double* w, unsigned n, double k[6])
{
    double m[6][7] = {{0}};
    double wsum = 0;
    unsigned i, r, c;
    for (i = 0; i < n; i++) {
        const double v[6] = { x[i] * x[i], y[i] * y[i], x[i] * y[i], x[i], y[i], 1 };
        for (r = 0; r < 6; r++) {
            for (c = 0; c < 6; c++)
                m[r][c] += w[i] * v[r] * v[c];
            m[r][6] += w[i] * v[r] * p[i];
        }
        wsum += w[i];
    }
    // Gauss-Jordan with partial pivoting; x and y are within [-1; 1], so the pivots compare with the weights
    for (c = 0; c < 6; c++) {
        unsigned piv = c;
        for (r = c + 1; r < 6; r++) {
            if (fabs(m[r][c]) > fabs(m[piv][c]))
                piv = r;
        }
        if (fabs(m[piv][c]) < 1e-12 * wsum)
            return -EDOM;
        for (r = 0; r < 7; r++) {
            double t = m[c][r]; m[c][r] = m[piv][r]; m[piv][r] = t;
        }
        for (r = 0; r < 6; r++) {
            if (r == c)
                continue;
            double q = m[r][c] / m[c][c];
            for (unsigned j = c; j < 7; j++)
                m[r][j] -= q * m[c][j];
        }
    }
    for (c = 0; c < 6; c++)
        k[c] = m[c][6] / m[c][c];
    return 0;
}

// The quadratic form fitted to the readings within `reach` of (cx, cy), its minimum in (*vx, *vy) if it is
// positive definite. Readings farther away are left out: far from the null the leakage grows slower than linear
static int _quad_fit_near(const struct _quad_state* s, int cx, int cy, int reach, double* vx, double* vy)
{
    double xs[QUAD_CACHE_SIZE], ys[QUAD_CACHE_SIZE], ps[QUAD_CACHE_SIZE], ws[QUAD_CACHE_SIZE], k[6];
    double pmax = 0, pmin = HUGE_VAL;
    unsigned i, n = 0;

    for (i = 0; i < s->n; i++) {
        if (abs(s->c[i].x - cx) > reach || abs(s->c[i].y - cy) > reach)
            continue;
        xs[n] = (double)(s->c[i].x - cx) / reach;
        ys[n] = (double)(s->c[i].y - cy) / reach;
        ps[n] = pow(10, s->c[i].f / 10000.0);
        ws[n] = (double)(1u << s->c[i].logdur);
        pmax = fmax(pmax, ps[n]);
        pmin = fmin(pmin, ps[n]);
        n++;
    }
    // The noise of a reading of the power p of a carrier with noise grows with sqrt(p), its variance with p, and falls
    // with the duration; the lowest reading stands for the noise alone
    for (i = 0; i < n; i++) {
        ws[i] *= pmax / (ps[i] + pmin);
        ps[i] /= pmax;
    }
    if (n < 6 || _quad_fit(xs, ys, ps, ws, n, k))
        return -EDOM;

    double det = 4 * k[0] * k[1] - k[2] * k[2];
    if (!(k[0] > 0 && k[1] > 0 && det > 0))
        return -EDOM;

    *vx = cx + reach * (-2 * k[1] * k[3] + k[2] * k[4]) / det;
    *vy = cy + reach * (-2 * k[0] * k[4] + k[2] * k[3]) / det;
    USDR_LOG("OPTF", USDR_LOG_INFO, "Quad2D fit of %u readings: min (%.2f, %.2f), %.1f dB under the highest\n",
             n, *vx, *vy,
             10 * log10(fmax(1e-12, k[5] - (k[1] * k[3] * k[3] + k[0] * k[4] * k[4] - k[2] * k[3] * k[4]) / det)));
    return 0;
}

int find_quad_min_2d(const struct opt_quad2d* o, void* param, evaluate_xy_fn_t fn, int* px, int* py, int* pf)
{
    struct _quad_state s;
    int x, y, f;
    int res;
    unsigned st, it;

    if (o->limit[0].min > o->limit[0].max || o->limit[1].min > o->limit[1].max)
        return -EINVAL;

    s.param = param;
    s.fn = fn;
    s.n = 0;
    x = _clamp_int(*px, o->limit[0].min, o->limit[0].max);
    y = _clamp_int(*py, o->limit[1].min, o->limit[1].max);

    // Every pattern moves to the minimum of the form fitted around it, at most 2 radii, if it reads lower than
    // every point of the pattern, else to the lowest of them. The radius is cut once the move is within half of it
    for (st = 0, it = 0; st < o->nradius && it < QUAD_MAX_PATTERNS; it++) {
        const int r = o->radius[st];
        int nx, ny;
        double vx, vy;
        if (r <= 0)
            return -EINVAL;

        // The pattern is kept inside the range, as long as the range is wide enough for it
        int cx = (o->limit[0].max - o->limit[0].min >= 2 * r) ? _clamp_int(x, o->limit[0].min + r, o->limit[0].max - r) : x;
        int cy = (o->limit[1].max - o->limit[1].min >= 2 * r) ? _clamp_int(y, o->limit[1].min + r, o->limit[1].max - r) : y;
        int px_ = cx, py_ = cy, pf_ = INT_MAX;
        for (int j = -1; j <= 1; j++) {
            for (int i = -1; i <= 1; i++) {
                int ex = _clamp_int((int64_t)cx + i * r, o->limit[0].min, o->limit[0].max);
                int ey = _clamp_int((int64_t)cy + j * r, o->limit[1].min, o->limit[1].max);
                res = _quad_eval(&s, ex, ey, o->logdur_fit, &f);
                if (res)
                    return res;
                if (f < pf_) {
                    pf_ = f; px_ = ex; py_ = ey;
                }
            }
        }

        nx = px_;
        ny = py_;
        if (_quad_fit_near(&s, cx, cy, r, &vx, &vy) == 0) {
            int fx = _clamp_int(cx + _clamp_int(llround(vx - cx), -2 * r, 2 * r), o->limit[0].min, o->limit[0].max);
            int fy = _clamp_int(cy + _clamp_int(llround(vy - cy), -2 * r, 2 * r), o->limit[1].min, o->limit[1].max);
            res = _quad_eval(&s, fx, fy, o->logdur_fit, &f);
            if (res)
                return res;
            // Only if it reads lower: far from the null, the fit may be wrong
            if (f <= pf_) {
                nx = fx;
                ny = fy;
            }
        } else {
            USDR_LOG("OPTF", USDR_LOG_INFO, "Quad2D r=%d: no fit, lowest point (%d, %d)\n", r, nx, ny);
        }
        if (2 * abs(nx - cx) <= r && 2 * abs(ny - cy) <= r)
            st++;
        x = nx;
        y = ny;
    }

    // Local search
    res = _quad_eval(&s, x, y, o->logdur_local, &f);
    if (res)
        return res;
    for (unsigned mv = 0; mv < o->max_moves; mv++) {
        int nx = x, ny = y, nf = f;
        for (int j = -1; j <= 1; j++) {
            for (int i = -1; i <= 1; i++) {
                int ex = x + i, ey = y + j, ef;
                if ((i == 0 && j == 0) ||
                    ex < o->limit[0].min || ex > o->limit[0].max || ey < o->limit[1].min || ey > o->limit[1].max)
                    continue;
                res = _quad_eval(&s, ex, ey, o->logdur_local, &ef);
                if (res)
                    return res;
                if (ef < nf) {
                    nf = ef; nx = ex; ny = ey;
                }
            }
        }
        if (nx == x && ny == y)
            break;
        x = nx;
        y = ny;
        f = nf;
    }

    USDR_LOG("OPTF", USDR_LOG_INFO, "Quad2D: best (%d, %d) F=%d, %u readings\n", x, y, f, s.n);
    *px = x;
    *py = y;
    *pf = f;
    return 0;
}

// Function to implement Stein's Algorithm
// Borrowed from: https://www.geeksforgeeks.org/steins-algorithm-for-finding-gcd/ (C)
//
uint64_t find_gcd(uint64_t a, uint64_t b)
{
    if (a == b)
        return a;

    // GCD(0, b) == b; GCD(a, 0) == a,
    // GCD(0, 0) == 0
    if (a == 0)
        return b;
    if (b == 0)
        return a;

    // look for factors of 2
    if (~a & 1) // a is even
    {
        if (b & 1) // b is odd
            return find_gcd(a >> 1, b);
        else // both a and b are even
            return find_gcd(a >> 1, b >> 1) << 1;
    }

    if (~b & 1) // a is odd, b is even
        return find_gcd(a, b >> 1);

    // reduce larger number
    if (a > b)
        return find_gcd((a - b) >> 1, b);

    return find_gcd((b - a) >> 1, a);
}

void binary_print_u32(uint32_t x, char* s, bool reverse)
{
    unsigned len = 0;
    for(unsigned i = 0; i < sizeof(x) * 8; ++i)
    {
        len += sprintf(s + len, "%1u", reverse ? (x >> i) & 0x1 : (int32_t)(x << i) < 0);
    }
}
