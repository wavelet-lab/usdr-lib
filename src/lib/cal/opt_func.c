// Copyright (c) 2023-2024 Wavelet Lab
// SPDX-License-Identifier: MIT

#include "opt_func.h"
#include <limits.h>
#include <errno.h>
#include <usdr_logging.h>
#include <stdio.h>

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
