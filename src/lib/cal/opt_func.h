// Copyright (c) 2023-2024 Wavelet Lab
// SPDX-License-Identifier: MIT

/* Optimization function libraries */
/* minimal search using gloden ratio */


#ifndef OPT_FUNC_H
#define OPT_FUNC_H

#include "stdint.h"
#include "stdbool.h"
#include "time.h"

#define MAX(a, b) \
  ({ __typeof__ (a) _a = (a); \
     __typeof__ (b) _b = (b); \
     _a > _b ? _a : _b; })

#define MIN(a, b) \
  ({ __typeof__ (a) _a = (a); \
     __typeof__ (b) _b = (b); \
     _a < _b ? _a : _b; })

#define ABS(a) \
  ({ __typeof__ (a) _a = (a); \
     _a < 0 ? -_a : a; })

typedef int (*evaluate_fn_t)(void* param, int value, int* func);

/* find local minimum of fn() within [start; stop] range
 * px stored x
 * pfx stored fn(x)
 * The ends may be given in either order.
 */
int find_golden_min(int start, int stop, void* param, evaluate_fn_t fn, int* px, int* pfx, int exparam);

/* find the minimum of fn() by evaluating it at start, start +/- (exparam + 1), ... up to and
 * including stop, when the step lands on it. start may be above stop: the points are then taken
 * downwards. start is always evaluated, so a range of one point is valid.
 * Of several equal minima the first one met is returned.
 * exparam is the number of points skipped between two evaluations; a negative value is -EINVAL.
 */
int find_iterate_min(int start, int stop, void* param, evaluate_fn_t fn, int* px, int* pfx, int exparam);

typedef int (*search_function_t)(int start, int stop, void* param, evaluate_fn_t fn, int* px, int* pfx, int exparam);
typedef int (*evaluate_fnN_t)(void* param, int val_param, int val, int* func);

struct opt_par_limits
{
    int min;
    int max;
};
typedef struct opt_par_limits opt_par_limits_t;

enum search_function
{
    SF_ITERATE_MIN,
    SF_GOLDEN_MIN,
};

struct opt_iteration2d
{
    evaluate_fnN_t func;
    search_function_t sf;
    opt_par_limits_t limit[2]; // [0] for the first parameter (x), [1] for the second (y); see find_best_2d()
    int exparam; //Extra tune parameter for optimization function
};

/* Minimise func over two parameters, one at a time (x, then y), in max_count stages.
 *
 * The limits of the first stage, ops[0], are the range of each parameter: the search starts in
 * the middle of it and the first stage covers all of it. The range need not be centred on 0.
 * The limits of every later stage are offsets from the best point found so far, min <= 0 <= max
 * for a window around it. The window is cut to the range of the parameter.
 *
 * Stops after the stage that brings the result below stop_when.
 * -EINVAL if max_count is 0 or a stage has min > max.
 */
int find_best_2d(struct opt_iteration2d *ops, unsigned max_count, void* param, int stop_when,
                 int *px, int *py, int *pfxy);

/* Evaluate func at (x, y) measuring over 2^logdur base durations; func is a power in 1/1000 dB */
typedef int (*evaluate_xy_fn_t)(void* param, int x, int y, unsigned logdur, int* func);

struct opt_quad2d
{
    opt_par_limits_t limit[2]; // range of x and y
    const int* radius;         // half sizes of the 3x3 patterns, decreasing, in steps of x and y
    unsigned nradius;          // number of radii
    unsigned logdur_fit;       // measurement duration of the patterns
    unsigned logdur_local;     // measurement duration of the local search
    unsigned max_moves;        // moves of the local search at most
};

/* Minimise a power that is a positive definite quadratic form of (x, y) plus noise, given in 1/1000 dB,
 * such as the leakage of a carrier against the two codes of its linear correction.
 *
 * A pattern of 3x3 points radius[] apart is measured around the point found so far, and the quadratic form
 * is fitted, in linear power, to the readings within the radius: points away from the null read it well
 * above the noise, so the null is found without comparing noisy readings near it. The search moves to the
 * minimum of the fit, at most 2 radii, if it reads lower than every point of the pattern, else to the lowest
 * of them: far from the null the power may grow slower than the form, and the fit be wrong. Once a move is
 * within half the radius, the next radius is taken. Then the local search moves to the lowest of the 3x3
 * neighbours, read over logdur_local, until the point itself is the lowest, max_moves times at most.
 *
 * Starts at (*px, *py), returns the point and its reading in *px, *py, *pf.
 */
int find_quad_min_2d(const struct opt_quad2d* o, void* param, evaluate_xy_fn_t fn, int* px, int* py, int* pf);

uint64_t find_gcd(uint64_t a, uint64_t b);
void binary_print_u32(uint32_t x, char* s, bool reverse);

static inline uint64_t clock_get_time()
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (uint64_t)ts.tv_sec * 1000000LL + (uint64_t)ts.tv_nsec/1000LL;
}

#endif
