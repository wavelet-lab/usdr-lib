// Copyright (c) 2023-2024 Wavelet Lab
// SPDX-License-Identifier: MIT

#include <check.h>
#include <stdio.h>
#include <string.h>
#include <inttypes.h>
#include <stdlib.h>
#include "xdsp_utest_common.h"
#include "filter.h"
#include "conv_filter.h"

// FIR filters of filter.c, run through filter_data_alloc() / filter_data_process()
// block by block and compared with a plain implementation of the same filter
// over the whole stream. Every kernel the CPU can run is checked: the level is
// limited with cpu_vcap_obtain(), which is what filter_data_alloc() looks at.

static void setup() {}
static void teardown() {}

// Own generator: the same data on every run and on every platform
static unsigned s_seed;
static unsigned prng(void)
{
    s_seed = s_seed * 1664525u + 1013904223u;
    return s_seed >> 8;
}

// The stream `s` starts with the zero history the filter is created with.
// Decimation: param is log2 of the factor. Interpolation: param is the factor.
static void reference(const int16_t* s, unsigned total, const int16_t* taps, unsigned ntaps,
                      unsigned param, unsigned flags, int16_t* out)
{
    const unsigned il = (flags & FDAF_INTERLEAVE) ? 2 : 1;
    const unsigned frames = total / il;

    if (!(flags & FDAF_INTERPOLATE)) {
        const unsigned dec = 1u << param;
        for (unsigned m = 0; m * dec < frames; m++) {
            for (unsigned c = 0; c < il; c++) {
                int32_t acc = 0;
                for (unsigned i = 0; i < ntaps; i++)
                    acc += (int32_t)s[(m * dec + i) * il + c] * taps[i];
                out[m * il + c] = (int16_t)(acc >> 15);
            }
        }
    } else {
        // Poly-phase: phase z of output sample n uses taps I*i + I-1-z; taps
        // past the end of the filter are zero. The gain of I is taken back.
        const unsigned I = param;
        const unsigned ptaps = (ntaps + I - 1) / I;
        const unsigned shift = (I == 1) ? 15 : (I == 2) ? 14 : (I == 4) ? 13 : (I == 8) ? 12 : (I == 16) ? 11 : 10;
        for (unsigned n = 0; n < frames; n++) {
            for (unsigned z = 0; z < I; z++) {
                for (unsigned c = 0; c < il; c++) {
                    int32_t acc = 0;
                    for (unsigned i = 0; i < ptaps; i++) {
                        unsigned t = I * i + I - 1 - z;
                        acc += (int32_t)s[(n + i) * il + c] * ((t < ntaps) ? taps[t] : 0);
                    }
                    out[(I * n + z) * il + c] = (int16_t)(acc >> shift);
                }
            }
        }
    }
}

// Number of output values that differ from the reference, -1 if the filter could not be made
static long check_filter(unsigned flags, unsigned blocksz, unsigned ntaps, unsigned param, unsigned nblocks)
{
    const unsigned il = (flags & FDAF_INTERLEAVE) ? 2 : 1;
    const unsigned hist = ntaps * il;
    const unsigned total = blocksz * nblocks;
    const unsigned outblk = (flags & FDAF_INTERPOLATE) ? blocksz * param : blocksz >> param;
    long bad = 0;

    int16_t* taps = (int16_t*)malloc(sizeof(int16_t) * ntaps);
    // zero history in front, room for the window of the last sample behind
    int16_t* s = (int16_t*)calloc(hist + total + hist + 2, sizeof(int16_t));
    int16_t* o = (int16_t*)calloc(outblk * nblocks + 1, sizeof(int16_t));
    int16_t* r = (int16_t*)calloc(outblk * nblocks + 1, sizeof(int16_t));
    ck_assert(taps && s && o && r);

    for (unsigned i = 0; i < ntaps; i++)
        taps[i] = (int16_t)((int)(prng() % 4001) - 2000);
    for (unsigned i = 0; i < total; i++)
        s[hist + i] = (int16_t)((int)(prng() % 60001) - 30000);

    filter_data_t* f = filter_data_alloc(blocksz, taps, ntaps, param, flags);
    if (f) {
        for (unsigned b = 0; b < nblocks; b++) {
            memcpy(filter_data_ptr(f), s + hist + b * blocksz, blocksz * sizeof(int16_t));
            filter_data_process(f, o + b * outblk);
        }
        filter_data_free(f);

        reference(s, total, taps, ntaps, param, flags, r);
        for (unsigned i = 0; i < outblk * nblocks; i++)
            bad += (o[i] != r[i]);
    } else {
        bad = -1;
    }

    free(taps);
    free(s);
    free(o);
    free(r);
    return bad;
}

struct filter_case {
    unsigned flags;
    unsigned blocksz;
    unsigned ntaps;
    unsigned param;
    unsigned nblocks;
};

static const struct filter_case s_cases[] = {
    // decimating, real
    { 0, 1024,  64, 2, 4 },
    { 0, 1024, 150, 3, 4 },
    { 0,  256,  33, 0, 4 },
    // decimating, complex: taps that are and are not whole SIMD blocks
    { FDAF_INTERLEAVE, 2048,  64, 2, 4 },
    { FDAF_INTERLEAVE, 2048, 150, 3, 4 },
    { FDAF_INTERLEAVE,  512,  33, 0, 4 },
    { FDAF_INTERLEAVE,  512,  16, 1, 4 },
    { FDAF_INTERLEAVE,  512,   1, 0, 4 },
    // blocks shorter than the history: the history move overlaps
    { 0,                 32, 150, 0, 12 },
    { FDAF_INTERLEAVE,   64, 150, 0, 12 },
    { FDAF_INTERLEAVE,   32, 150, 1, 30 },
    // interpolating; 150 and 32 taps are not a multiple of the factor
    { FDAF_INTERPOLATE,                   256,  64,  4, 4 },
    { FDAF_INTERPOLATE,                   256, 150,  8, 4 },
    { FDAF_INTERPOLATE,                   256,  32,  5, 2 },
    { FDAF_INTERPOLATE,                    64, 150,  8, 6 },
    { FDAF_INTERPOLATE | FDAF_INTERLEAVE, 512,  64,  4, 4 },
    { FDAF_INTERPOLATE | FDAF_INTERLEAVE, 512, 150,  8, 4 },
    { FDAF_INTERPOLATE | FDAF_INTERLEAVE,  64, 150,  8, 6 },
    { FDAF_INTERPOLATE | FDAF_INTERLEAVE, 256,   7, 16, 2 },
};

// CPU levels that select a different set of filter kernels
static const generic_opts_t s_levels[] = { OPT_GENERIC, OPT_SSSE3, OPT_AVX2, OPT_AVX512BW, OPT_AVX512VBMI };

#define RANDOM_SHAPES 300

START_TEST(filter_check)
{
    generic_opts_t prev = (generic_opts_t)-1;
    long failures = 0;

    fprintf(stderr, "\n**** Check FIR filters against the reference ***\n");

    for (unsigned l = 0; l < sizeof(s_levels) / sizeof(s_levels[0]); l++)
    {
        char name[32] = {0};
        const generic_opts_t cap = cpu_vcap_obtain(CVF_LIMIT_VCPU | s_levels[l]);
        if (cap == prev)
            continue; // the CPU (or the platform) has nothing above the previous level
        prev = cap;
        cpu_vcap_str(name, sizeof(name) - 1, cap);

        long lfail = 0;
        unsigned count = 0;

        s_seed = 20240607;
        for (unsigned k = 0; k < sizeof(s_cases) / sizeof(s_cases[0]); k++, count++)
        {
            const struct filter_case* c = &s_cases[k];
            long bad = check_filter(c->flags, c->blocksz, c->ntaps, c->param, c->nblocks);
            if (bad) {
                fprintf(stderr, "%-12s\tFAILED: flags=%u block=%u taps=%u param=%u blocks=%u: %ld wrong\n",
                        name, c->flags, c->blocksz, c->ntaps, c->param, c->nblocks, bad);
                lfail++;
            }
        }

        // random shapes
        for (unsigned k = 0; k < RANDOM_SHAPES; k++, count++)
        {
            const unsigned flags = ((prng() & 1) ? FDAF_INTERLEAVE : 0) | ((prng() % 4 == 0) ? FDAF_INTERPOLATE : 0);
            const unsigned il = (flags & FDAF_INTERLEAVE) ? 2 : 1;
            const unsigned ntaps = 1 + prng() % 200;
            const unsigned param = (flags & FDAF_INTERPOLATE) ? 1 + prng() % 16 : prng() % 4;
            // a whole number of decimation steps, so that the blocks join up
            const unsigned step = (flags & FDAF_INTERPOLATE) ? il : il << param;
            const unsigned blocksz = step * (1 + prng() % 96);
            const unsigned nblocks = 1 + prng() % 6;

            long bad = check_filter(flags, blocksz, ntaps, param, nblocks);
            if (bad) {
                fprintf(stderr, "%-12s\tFAILED: flags=%u block=%u taps=%u param=%u blocks=%u: %ld wrong\n",
                        name, flags, blocksz, ntaps, param, nblocks, bad);
                lfail++;
            }
        }

        if (!lfail)
            fprintf(stderr, "%-12s\t%u filters OK!\n", name, count);
        failures += lfail;
    }

    // The level is global: give it back before anything can leave this function
    cpu_vcap_obtain(0);
    ck_assert_int_eq( failures, 0 );
}
END_TEST

// What filter_data_alloc() takes and what it refuses
START_TEST(filter_check_alloc)
{
    static const struct { unsigned flags, blocksz, param; int ok; } shapes[] = {
        // decimating, real: a whole number of steps of 2^param
        { 0, 1024, 0, 1 }, { 0, 1024, 2, 1 }, { 0, 1021, 0, 1 }, { 0, 8, 3, 1 },
        { 0, 1022, 2, 0 }, { 0, 1021, 1, 0 }, { 0, 4, 3, 0 },
        // decimating, complex: whole I/Q pairs, a step is 2 * 2^param values
        { FDAF_INTERLEAVE, 1024, 0, 1 }, { FDAF_INTERLEAVE, 1024, 3, 1 }, { FDAF_INTERLEAVE, 16, 3, 1 },
        { FDAF_INTERLEAVE, 1023, 0, 0 }, { FDAF_INTERLEAVE, 1016, 3, 0 }, { FDAF_INTERLEAVE, 8, 3, 0 },
        // a shift the kernels cannot step by
        { 0, 0, 29, 1 }, { 0, 0, 30, 0 }, { 0, 0, 32, 0 }, { FDAF_INTERLEAVE, 0, 40, 0 },
        // interpolating: any block, whole I/Q pairs if complex, a factor of 1 or more
        { FDAF_INTERPOLATE, 255, 8, 1 }, { FDAF_INTERPOLATE, 255, 3, 1 }, { FDAF_INTERPOLATE, 256, 0, 0 },
        { FDAF_INTERPOLATE | FDAF_INTERLEAVE, 510, 8, 1 }, { FDAF_INTERPOLATE | FDAF_INTERLEAVE, 511, 8, 0 },
        { FDAF_INTERPOLATE | FDAF_INTERLEAVE, 510, 0, 0 },
        // not supported
        { FDAF_SEPARATED, 1024, 0, 0 },
    };
    static const int16_t taps[33] = { 1, 2, 3 };
    unsigned failures = 0;

    fprintf(stderr, "\n**** Check what filter_data_alloc() refuses ***\n");

    for (unsigned k = 0; k < sizeof(shapes) / sizeof(shapes[0]); k++)
    {
        filter_data_t* f = filter_data_alloc(shapes[k].blocksz, taps, 33, shapes[k].param, shapes[k].flags);
        if ((f != NULL) != (shapes[k].ok != 0)) {
            fprintf(stderr, "\tFAILED: flags=%u block=%u param=%u was %s\n",
                    shapes[k].flags, shapes[k].blocksz, shapes[k].param, f ? "accepted" : "refused");
            failures++;
        }
        if (f)
            filter_data_free(f);
    }
    if (!failures)
        fprintf(stderr, "\tOK!\n");
    ck_assert_int_eq( failures, 0 );
}
END_TEST

Suite * filter_suite(void)
{
    Suite* s = suite_create("filter");

    ADD_REGRESS_TEST(s, filter_check);
    ADD_REGRESS_TEST(s, filter_check_alloc);

    return s;
}
