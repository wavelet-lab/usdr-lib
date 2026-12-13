// Copyright (c) 2023-2024 Wavelet Lab
// SPDX-License-Identifier: MIT

#ifndef FILTER_H
#define FILTER_H

#include <stdint.h>

struct filter_data;
typedef struct filter_data filter_data_t;


// Real taps only

/* Make a FIR filter that works on blocks of origblksz values.
 *
 * origblksz    number of int16 values in a block; for complex data (FDAF_INTERLEAVE) that
 *              counts I and Q, so it is twice the number of samples
 * pfilter      filer_taps taps; they are copied
 * decim_inter  without FDAF_INTERPOLATE: log2 of the decimation, 0 for none; the block has
 *              to be a whole number of steps of 2^decim_inter samples
 *              with FDAF_INTERPOLATE: the interpolation factor, 1 or more
 * flags        filter_data_alloc_flags of conv_filter.h
 *
 * A block gives origblksz >> decim_inter values, or origblksz * decim_inter when interpolating.
 * The kernel is chosen for the CPU level of cpu_vcap_get() at the time of the call.
 *
 * Returns NULL if the block is not a whole number of steps (or of I/Q pairs), for a decimation
 * above 2^29, for an interpolation factor of 0, for FDAF_SEPARATED, and when out of memory.
 */
filter_data_t* filter_data_alloc(unsigned origblksz,
                                const int16_t* pfilter,
                                unsigned filer_taps,
                                unsigned decim_inter,
                                unsigned flags);
void filter_data_free(filter_data_t* o);

/* get pointer to store input data */
int16_t* filter_data_ptr(filter_data_t* o);

/* process filtration using stored data and save history for next step */
void filter_data_process(filter_data_t* o, int16_t* out);

/* processing block size in samples, for complex the total number of real and complex vals */
unsigned filter_block_size(filter_data_t* o);
#endif
