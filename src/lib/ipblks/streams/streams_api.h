// Copyright (c) 2023-2024 Wavelet Lab
// SPDX-License-Identifier: MIT

#ifndef STREAMS_API_H
#define STREAMS_API_H

#include <stdint.h>
#include "streams.h"

#include "../../device/device.h"
#include "../../models/dm_stream.h"

/**
 * @file streams_api.h
 * @brief Interface between the public stream API and a stream implementation
 *        (library internal).
 *
 * A stream implementation (e.g. stream_sfetrx4_dma32.c for the SFE/EXFE FPGA
 * cores, stream_limesdr.c) defines a structure whose first member is a
 * ::stream_handle and provides a ::stream_ops table.  The functions in
 * models/dm_stream.c cast the opaque ::pusdr_dms_t to ::stream_handle and
 * dispatch through @c ops without further checks, so every entry must be
 * non-NULL.
 */

/** Operations of a stream implementation.  The semantics of each entry are
 *  those of the public function named in its comment. */
struct stream_ops {
    /** Release the stream; called by the board driver's unregister_stream. */
    int (*destroy)(stream_handle_t* stream_handle);

    /** usdr_dms_op(): @p command is one of ::usdr_dms_op_types. */
    int (*op)(stream_handle_t* stream, unsigned command, dm_time_t timestamp);

    /** usdr_dms_recv() */
    int (*recv)(stream_handle_t* stream,
                char **stream_buffs,
                unsigned timeout_ms,
                struct usdr_dms_recv_nfo* nfo);

    /** usdr_dms_send() / usdr_dms_send_stat(); @p stat may be NULL. */
    int (*send)(stream_handle_t* stream,
                const char **stream_buffs,
                unsigned samples,
                dm_time_t timestamp,
                unsigned timeout_ms,
                usdr_dms_send_stat_t* stat);

    /** usdr_dms_info(): despite the name this reports the stream geometry,
     *  not statistics. */
    int (*stat)(stream_handle_t*, usdr_dms_nfo_t* nfo);

    /**
     * Named options.  Known names: @c "fd" (get: pollable descriptor),
     * @c "ready" (set: arm RX notification), @c "throttle", @c "mute" and
     * @c "chmap" (set; the latter takes a <tt>const channel_info_t*</tt> cast
     * to @c int64_t).  Unknown names return -EINVAL.
     */
    int (*option_get)(stream_handle_t*, const char* name, int64_t* out_val);
    int (*option_set)(stream_handle_t*, const char* name, int64_t in_val);
};
typedef struct stream_ops stream_ops_t;

/** Common header of every stream object; must be its first member. */
struct stream_handle {
    device_t *dev;           /**< Board driver that owns the stream. */
    const stream_ops_t* ops; /**< Implementation. */
};
typedef struct stream_handle stream_handle_t;


/**
 * @brief Translate a user channel list into a hardware channel map.
 *
 * @param channels   User selection (names, numbers or neither, see
 *                   ::usdr_channel_info).
 * @param map        Name table of the board, terminated by an entry with a
 *                   @c NULL name.
 * @param max_chnum  Number of physical channels; numeric entries must be
 *                   below it.
 * @param[out] core_chans  Receives one hardware index per logical channel;
 *                   unused entries are set to ::CH_NULL.
 * @return 0, or -EINVAL for an unknown name or an out-of-range number.
 *
 * @warning @c channels->count is not checked against ::MAX_CHANNELS (64); the
 *          caller must make sure it fits.
 */
int usdr_channel_info_map_default(const usdr_channel_info_t* channels, const channel_map_info_t* map, unsigned int max_chnum, channel_info_t* core_chans);

/**
 * @brief Parse a channel list string such as @c "0:1" or @c "a:b".
 *
 * Tokens are separated by any of @c ":_-/" and must be either all numbers or
 * all names.  The string is modified in place and name entries of @p cinfo
 * point into it, so it must outlive @p cinfo.
 *
 * @param chanlist   String to parse (modified).
 * @param max_chans  Capacity of the arrays in @p cinfo.
 * @param[in,out] cinfo  On entry @c phys_names and/or @c phys_nums point to
 *                   caller arrays of @p max_chans entries; on return the array
 *                   that was not used is set to @c NULL and @c count is set.
 * @return 0 or -EINVAL.
 */
int usdr_channel_info_string_parse(char* chanlist, unsigned max_chans, usdr_channel_info_t* cinfo);


#endif
