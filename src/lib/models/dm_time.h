// Copyright (c) 2023-2024 Wavelet Lab
// SPDX-License-Identifier: MIT

#ifndef DM_TIME_H
#define DM_TIME_H

/**
 * @file dm_time.h
 * @brief Device time.
 *
 * Only the @ref dm_time_t type is in use today, by the stream functions in
 * dm_stream.h.
 *
 * @warning The @c usdr_dmt_* functions declared below are a design draft:
 *          they are @b not implemented in the library (dm_time.c is empty)
 *          and using them results in a link error.  Stream start/stop
 *          synchronisation is done with usdr_dms_sync() instead.
 */
#include <usdr_port.h>
#include "dm_dev.h"

/** Time bases (draft, see the file warning). */
enum dm_time_types {
    DMT_GLOBAL = 0, ///< Device hw global timer (internal ticks)
    DMT_REALTIME = 1, ///< Realtime timer with nanoseconds precision
};

/**
 * Stream time: a sample counter at the stream's sample rate, starting at 0
 * when the streams are released by usdr_dms_sync().  In transmit calls a
 * value with the most significant bit set (e.g. @c UINT64_MAX) means
 * "no timestamp, send as soon as possible".
 */
typedef uint64_t dm_time_t;

/* --- Unimplemented draft API ------------------------------------------- */

int usdr_dmt_get_id(pdm_dev_t dev, const char *timer, unsigned* time_type);

int usdr_dmt_is_supported(pdm_dev_t dev, unsigned time_type);

int usdr_dmt_reset(pdm_dev_t dev, unsigned time_type);

int usdr_dmt_get(pdm_dev_t dev, unsigned time_type, dm_time_t* ot);
int usdr_dmt_set(pdm_dev_t dev, unsigned time_type, dm_time_t it);

int usdr_dmt_sync(pdm_dev_t dev, unsigned time_type, unsigned sync_event);

/// Issue timed operation
int usdr_dmt_op(pdm_dev_t dev, unsigned time_type, dm_time_t time, ...);

#endif
