// Copyright (c) 2023-2024 Wavelet Lab
// SPDX-License-Identifier: MIT

#ifndef DM_DEBUG_H
#define DM_DEBUG_H

/**
 * @file dm_debug.h
 * @brief Debug service: remote access to the parameter tree over a socket.
 *
 * Internal to the library.  usdr_dmd_create_string() starts the service when
 * the environment variable @c USDR_DEBUG is set; applications do not call
 * these functions.
 *
 * The service listens on the UNIX stream socket @c "usdr_debug_pipe" in the
 * current working directory of the process and serves one client at a time
 * (the register monitor in dmonitor/).  Starting the service removes an
 * existing @c usdr_debug_pipe, so a second device or process in the same
 * directory takes the name over from the first.
 *
 * The protocol is ASCII: one command per line, terminated by a newline,
 * fields separated by commas (so a path cannot contain one):
 *
 * | Request                      | Reply                                     |
 * |------------------------------|-------------------------------------------|
 * | <tt>GETU64,PATH</tt>         | <tt>OK,HEX16</tt> or <tt>FAIL,ERRNO</tt>  |
 * | <tt>SETU64,PATH,HEXVALUE</tt>| <tt>OK,0000000000000000</tt> or FAIL      |
 * | <tt>LS[,PATTERN]</tt>        | <tt>OK,COUNT,PATH,PATH,...</tt>           |
 *
 * - @c ERRNO is the negative decimal error of the parameter access.  An
 *   empty line, an unknown command or a wrong number of fields is answered
 *   with <tt>FAIL,-22</tt>.
 * - Every complete line received is answered in order, also when one write
 *   carries several commands or a command arrives in pieces.  A command
 *   longer than 4095 bytes makes the service drop the connection.
 * - The @c GETU64 / @c SETU64 replies end with a newline, the @c LS reply
 *   does @b not.  @c LS reports at most 1024 nodes and its reply is cut at
 *   64 KiB, in which case fewer paths than @c COUNT follow.
 *
 * @warning There is no authentication and no validation.  Whoever can connect
 *          to the socket can write any parameter, including the raw register
 *          access nodes and the nodes that interpret their value as a pointer
 *          (see usdr_dme_set_uint()), i.e. can crash or take over the process
 *          and misconfigure the radio.  Use it on development machines only.
 */
#include <stdint.h>
#include "dm_dev.h"


/** State of the debug service of one device. */
struct usdr_debug_ctx
{
    pdm_dev_t dev;           /**< Device served. */
    pthread_t debug_thread;  /**< Service thread. */
    int fd;                  /**< Listening socket. */
    int clifd;               /**< Connected client, or -1. */
};

/**
 * @brief Start the debug service for a device.
 *
 * Creates the socket, binds it and starts listening in the calling thread,
 * then starts the service thread, so a socket error is returned to the
 * caller.
 *
 * @param params     Unused, pass @c NULL.
 * @param dev        Device to expose.
 * @param[out] octx  Receives the service context; left untouched on failure.
 * @return 0 on success or a negative errno value.
 */
int usdr_dif_init(const char *params,
                  pdm_dev_t dev,
                  struct usdr_debug_ctx** octx);

/**
 * @brief Stop the debug service and free its context.
 *
 * Cancels the service thread (it can be cancelled only while it waits for a
 * connection or in a socket read or write, never inside a command), joins it
 * and closes both sockets.  The socket file is left in the directory.
 */
int usdr_dif_free(struct usdr_debug_ctx* ctx);

#endif
