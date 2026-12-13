// Copyright (c) 2023-2024 Wavelet Lab
// SPDX-License-Identifier: MIT

#ifndef DM_RATE_H
#define DM_RATE_H

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file dm_rate.h
 * @brief Sample rate control.
 */
#include "dm_dev.h"

/**
 * @brief Set a sample rate of the device.
 *
 * Reprograms the clock tree (PLL, ADC/DAC dividers, decimation and
 * interpolation), which takes tens to hundreds of milliseconds.  Set the rate
 * @b before creating streams; changing it while a stream exists is not
 * supported by every board.
 *
 * @param dev        Device handle.
 * @param rate_name  Parameter path of the rate to set, or @c NULL for the
 *                   common RX/TX rate @c "/dm/rate/master".
 * @param rate       Rate in samples per second.
 * @return 0 on success; @c -ERANGE / @c -EINVAL if the board cannot produce
 *         the rate; otherwise the error of the hardware access.
 *
 * @note This is a thin wrapper around usdr_dme_set_uint().  Independent RX,
 *       TX, ADC and DAC rates are set through the board's
 *       @c "/dm/rate/rxtxadcdac" node, which takes a pointer to
 *       <tt>uint32_t[4]</tt>, see the warning at usdr_dme_set_uint().
 */
int usdr_dmr_rate_set(pdm_dev_t dev,
                      const char* rate_name,
                      unsigned rate);

#ifdef __cplusplus
}
#endif


#endif
