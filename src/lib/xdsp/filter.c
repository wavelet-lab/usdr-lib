// Copyright (c) 2023-2024 Wavelet Lab
// SPDX-License-Identifier: MIT

#include <stdint.h>
#include <string.h>
#include <assert.h>
#include "filter.h"
#include "conv_filter.h"

#define CACHE_LINE  64u

struct filter_data {
    const int16_t* filter_data;
    filter_function_t func;
    const int16_t* user_data;

    unsigned blocksz;
    unsigned decim_inter;
    unsigned ftaps;
    unsigned history_movebsz;

    char _align[CACHE_LINE - 4 * sizeof(unsigned) - 2 * sizeof(const int16_t*) - sizeof(void*)];

    // Cache aligned
    int16_t history_data[0];
};

static_assert((sizeof(struct filter_data) % CACHE_LINE) == 0, "filer_data_t should be cache aligned");


filter_data_t* filter_data_alloc(unsigned origblksz,
                                const int16_t* pfilter,
                                unsigned filer_taps,
                                unsigned decim_inter,
                                unsigned flags)
{
    filter_data_t* f;

    // Not supported yet
    if (flags & FDAF_SEPARATED)
        return NULL;

    // A block is processed on its own, from its first sample. It has to hold
    // whole I/Q pairs, and for a decimator a whole number of steps of
    // 2^decim_inter samples: otherwise the decimation phase would start again
    // at every block and the outputs of two blocks would not join up
    const unsigned frame = (flags & FDAF_INTERLEAVE) ? 2 : 1;
    if (flags & FDAF_INTERPOLATE) {
        if (decim_inter == 0 || (origblksz % frame) != 0)
            return NULL;
    } else {
        // The kernels compute the step as an int
        if (decim_inter > 29 || (origblksz % (frame << decim_inter)) != 0)
            return NULL;
    }

    // An interpolator keeps its taps as decim_inter phases of ftaps taps each;
    // that is more than filer_taps when filer_taps is not a multiple of it
    const unsigned phase_taps = (flags & FDAF_INTERPOLATE) ? (filer_taps + decim_inter - 1) / decim_inter : filer_taps;
    const unsigned stored_taps = (flags & FDAF_INTERPOLATE) ? phase_taps * decim_inter : filer_taps;

    unsigned tapssz = (stored_taps * sizeof(int16_t) + (CACHE_LINE-1)) & (~(CACHE_LINE-1));
    unsigned datasz = (origblksz * sizeof(int16_t) + (CACHE_LINE-1)) & (~(CACHE_LINE-1));

    int res = usdr_alignalloc((void**)&f, CACHE_LINE, sizeof(filter_data_t) +
                             3 * tapssz + datasz);
    if (res) {
        return NULL;
    }

    int16_t* tdata = (int16_t*)f + ((sizeof(filter_data_t) + 2 * tapssz + datasz) >> 1);
    f->filter_data = tdata;
    f->user_data = (int16_t*)f + (sizeof(filter_data_t) >> 1) + filer_taps;
    f->ftaps = filer_taps;
    f->blocksz = origblksz;
    f->decim_inter = decim_inter;
    f->history_movebsz = filer_taps * (unsigned)sizeof(int16_t);
    if (flags & FDAF_INTERLEAVE) {
        f->user_data += filer_taps;
        f->history_movebsz <<= 1;
    }
    if (flags & FDAF_INTERPOLATE) {
        f->ftaps = phase_taps;
    }

    memset(tdata, 0, tapssz);
    memset(f->history_data, 0, 2 * tapssz);
    memcpy(tdata, pfilter, filer_taps * sizeof(int16_t));

    // Every kernel takes the taps in their natural order; only the
    // interpolators want them split into phases
    if (flags & FDAF_INTERPOLATE) {
        // Reorganize to poly-phase filter array. The phases together may hold
        // a few taps more than the filter has: those are zero
        for (unsigned k = 0; k < decim_inter; k++) {
            for (unsigned i = 0; i < f->ftaps; i++) {
                unsigned src = decim_inter * i + decim_inter - k - 1;
                tdata[k * f->ftaps + i] = (src < filer_taps) ? pfilter[src] : 0;
            }
        }
    }

    // The kernel follows the CPU level of cpu_vcap_get()
    f->func = conv_filter(flags);

    return f;
}


void filter_data_free(filter_data_t* o)
{
    usdr_alignfree(o);
}

int16_t* filter_data_ptr(filter_data_t* o)
{
    return (int16_t*)o->user_data;
}

void filter_data_process(filter_data_t* o, int16_t* out)
{
    o->func(o->history_data, o->filter_data, out, o->blocksz,
            o->decim_inter, o->ftaps);
    // The end of the data becomes the history of the next block. The two
    // overlap when the block is shorter than the history
    memmove(o->history_data, o->history_data + o->blocksz,
            o->history_movebsz);
}

unsigned filter_block_size(filter_data_t* o)
{
    return o->blocksz;
}
