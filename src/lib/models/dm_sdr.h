// Copyright (c) 2023-2024 Wavelet Lab
// SPDX-License-Identifier: MIT

#ifndef DM_SDR_H
#define DM_SDR_H

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file dm_sdr.h
 * @brief Convenience setters for the RF front end.
 *
 * Every function here is a typed wrapper around usdr_dme_set_uint(): the
 * @p entity argument is the full parameter path of the thing to control (for
 * example @c "/dm/sdr/0/rx/frequency"), and the return value is that of the
 * parameter write.  Which entities exist depends on the board; list them with
 * usdr_dme_filter().
 */
#include "dm_dev.h"


/** Frequency in Hz. */
typedef uint64_t usdr_frequency_t;

/**
 * @brief Set an analog or digital filter bandwidth (external SAW, IF filter,
 *        zero-IF low-pass, ...).
 *
 * @param entity  Parameter path, e.g. @c "/dm/sdr/0/rx/bandwidth".
 * @param start   Lower band edge in Hz.  Pass 0 for a baseband low-pass.
 * @param stop    Upper band edge in Hz (the low-pass bandwidth when
 *                @p start is 0).
 *
 * @warning The two edges are packed into one 64-bit value as
 *          <tt>(start << 32) | stop</tt>, so each is limited to 32 bits
 *          (about 4.29 GHz) and is not range checked.  The bandwidth nodes of
 *          the current boards interpret the whole 64-bit value as a low-pass
 *          bandwidth in Hz, so @p start must be 0 for them.
 */
int usdr_dmsdr_set_bandwidth(pdm_dev_t dev,
                             const char *entity,
                             usdr_frequency_t start,
                             usdr_frequency_t stop);

/**
 * @brief Set a frequency: RFIC LO, external LO, DDC/DUC (NCO) offset.
 *
 * @param entity  Parameter path, e.g. @c "/dm/sdr/0/rx/frequency",
 *                @c "/dm/sdr/0/tx/frequency" or the baseband offsets
 *                @c ".../frequency/bb".
 * @param freq    Frequency in Hz.  Signed baseband offsets are passed as the
 *                two's complement of an @c int64_t.
 */
int usdr_dmsdr_set_frequency(pdm_dev_t dev,
                             const char *entity,
                             usdr_frequency_t freq);

/**
 * @brief Set a gain stage (LNA, PGA, VGA, overall gain).
 *
 * @param entity  Parameter path, e.g. @c "/dm/sdr/0/rx/gain/lna".
 * @param gain    Gain in the unit of the stage (dB for the common nodes).
 *                Out-of-range values are clamped or rejected by the board
 *                driver.
 */
int usdr_dmsdr_set_gain(pdm_dev_t dev,
                        const char *entity,
                        unsigned gain);


/**
 * @brief Select an RF path (antenna port / band) by number.
 *
 * @param entity  Parameter path, e.g. @c "/dm/sdr/0/rx/path".
 * @param path    Board specific path index.
 */
int usdr_dmsdr_set_path(pdm_dev_t dev,
                        const char *entity,
                        unsigned path);

/**
 * @brief Select an RF path by name.
 *
 * @param entity  Parameter path of a node that accepts a string.
 * @param p       Board specific path name; only has to stay valid during the
 *                call.
 *
 * @warning The string pointer is passed as the integer value of the node, see
 *          usdr_dme_set_string().  Use it only on nodes documented to take a
 *          name; on a numeric node use usdr_dmsdr_set_path().
 */
int usdr_dmsdr_set_path_str(pdm_dev_t dev,
                        const char *entity,
                        const char *p);

#ifdef __cplusplus
}
#endif

#endif
