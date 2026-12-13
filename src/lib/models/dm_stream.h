// Copyright (c) 2023-2024 Wavelet Lab
// SPDX-License-Identifier: MIT

#ifndef DM_STREAM_H
#define DM_STREAM_H

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file dm_stream.h
 * @brief Sample streams: creation, start/stop, receive and transmit.
 *
 * A stream moves fixed-size packets of samples between host buffers and the
 * device.  Current boards offer at most one RX and one TX stream at a time;
 * a second usdr_dms_create() for the same direction fails with @c -EBUSY
 * until the first one is destroyed.
 *
 * @par Life cycle
 * @code
 * usdr_dmr_rate_set(dev, NULL, rate);                       // 1. sample rate first
 * usdr_dms_create(dev, "/ll/srx/0", "ci16", 0x1, 4096, &rx);// 2. create streams
 * usdr_dms_info(rx, &nfo);                                  //    learn buffer sizes
 * usdr_dms_sync(dev, "off", 1, &rx);                        // 3. hold the timer
 * usdr_dms_op(rx, USDR_DMS_START, 0);                       // 4. arm the streams
 * usdr_dms_sync(dev, "none", 1, &rx);                       // 5. release the timer
 * for (;;) usdr_dms_recv(rx, bufs, 250, &rnfo);             // 6. move samples
 * usdr_dms_op(rx, USDR_DMS_STOP, 0);                        // 7. stop
 * usdr_dms_destroy(rx);                                     // 8. destroy before
 * usdr_dmd_close(dev);                                      //    closing the device
 * @endcode
 * RF parameters (frequency, gain, bandwidth) may be set before or after the
 * streams are created; the sample rate must be set before.
 *
 * @par Sample formats
 * A format string is @c "HOST" or @c "HOST@WIRE".  @c HOST is the layout of
 * the caller's buffers, @c WIRE the layout on the bus; when they differ the
 * library converts in recv/send.  If @c WIRE is omitted the host format is
 * used on the wire when the FPGA core supports it, otherwise 16-bit integers.
 * - @c ci16  complex, interleaved I/Q, @c int16_t each (4 bytes per sample);
 * - @c cf32  complex, interleaved I/Q, @c float each (8 bytes per sample),
 *            full scale is +-1.0;
 * - @c ci12  complex, 12-bit packed I/Q (3 bytes per sample), wire only in
 *            practice: @c "cf32@ci12", @c "ci16@ci12";
 * - @c i16, @c i12, @c f32  the real-valued counterparts.
 *
 * Which combinations exist depends on the board and firmware; an unsupported
 * one makes usdr_dms_create() fail with @c -EINVAL.
 *
 * @par Time
 * Stream time (@ref dm_time_t) counts samples at the stream's sample rate from
 * the moment the streams were released by usdr_dms_sync().
 *
 * @par Threading
 * A stream handle is not thread safe.  One thread may call usdr_dms_recv() on
 * the RX stream while another calls usdr_dms_send() on the TX stream; do not
 * call create/destroy/op/sync concurrently with either.
 */
#include <usdr_port.h>
#include "dm_time.h"

struct usdr_dms;
typedef struct usdr_dms usdr_dms_t;
/** Opaque stream handle, created by usdr_dms_create(). */
typedef usdr_dms_t* pusdr_dms_t;

/** Stream direction as reported in usdr_dms_nfo::type. */
enum usdr_dms_dir {
    USDR_DMS_TX, /**< Host to device. */
    USDR_DMS_RX, /**< Device to host. */
};

/** Negotiated stream geometry, see usdr_dms_info(). */
struct usdr_dms_nfo {
    unsigned type;        /**< Direction, one of @ref usdr_dms_dir. */
    unsigned channels;    /**< Number of host buffers per recv/send call
                               (one per logical channel). */
    unsigned pktbszie;    /**< Size in bytes of @b one channel's host buffer
                               for a full packet (name is a historic typo of
                               "pktbsize"). */
    unsigned pktsyms;     /**< Samples per channel in a full packet. */
    unsigned totsamptick; /**< Reserved.  Not filled in by the current stream
                               implementations; zero the structure before
                               usdr_dms_info() if you read it. */
    unsigned burst_count; /**< Number of hardware bursts a packet is split
                               into; informational. */
};
typedef struct usdr_dms_nfo usdr_dms_nfo_t;

/** Stream counters.  Reserved: no public function returns it yet. */
struct usdr_dms_stat {
    uint64_t wire_bytes;
    uint64_t host_bytes;
    uint64_t total_symbols;
    uint64_t symbols_lost;  // Underrun overrun
    uint64_t spurios_op;
};

/**
 * @brief Channel selection for usdr_dms_create_ex2().
 *
 * Lists which physical channels of the board make up the stream and in which
 * order they map to the host buffers.  Use @b either names or numbers:
 * - both @c phys_names and @c phys_nums @c NULL: the first @c count physical
 *   channels in natural order;
 * - @c phys_names set: board specific channel names (e.g. @c "a", @c "b" on
 *   xSDR), compared without regard to case;
 * - @c phys_nums set (and @c phys_names @c NULL): zero based physical channel
 *   numbers.
 */
struct usdr_channel_info {
    unsigned count;          /**< Number of logical channels (and of entries in
                                  the array in use).  Must be 1..64 and no
                                  more than the board provides. */
    unsigned flags;          /**< Reserved, set to 0. */

    const char** phys_names; /**< @c count channel names, or @c NULL. */
    unsigned* phys_nums;     /**< @c count channel numbers, or @c NULL. */
};
typedef struct usdr_channel_info usdr_channel_info_t;

/** Bit mask of physical channels: bit @e n selects channel @e n.  The host
 *  buffers are ordered by ascending channel number. */
typedef uint64_t logical_ch_msk_t;

/** @name Creation and destruction
 *  @{ */

/**
 * @brief Create a stream (channel mask variant).
 *
 * Equivalent to usdr_dms_create_ex() with @p flags = 0.
 */
int usdr_dms_create(pdm_dev_t device,
                    const char* sobj,
                    const char* dformat,
                    logical_ch_msk_t channels,
                    unsigned pktsyms,
                    pusdr_dms_t* outu);

/** Flags for usdr_dms_create_ex() / usdr_dms_create_ex2(). */
enum {
    DMS_FLAG_NEED_FD = 1, /**< The stream must provide a pollable file
                               descriptor, see usdr_dms_get_fd(). */
};

/**
 * @brief Create a stream (channel mask variant with flags).
 *
 * @param device     Device handle.
 * @param sobj       Stream endpoint: @c "/ll/srx/0" for receive,
 *                   @c "/ll/stx/0" for transmit.
 * @param dformat    Sample format, see "Sample formats" in the file
 *                   description.
 * @param channels   Mask of physical channels; must not be 0.
 * @param pktsyms    Requested packet size in samples per channel.  The upper
 *                   limit depends on the board, the transport and the wire
 *                   format (4096 is what the tools use); a value the
 *                   hardware cannot do is rejected.  0 selects the largest
 *                   packet the transport supports on TX streams only; do not
 *                   pass 0 for RX.  Read the effective geometry back with
 *                   usdr_dms_info().
 * @param flags      0 or @ref DMS_FLAG_NEED_FD.
 * @param[out] outu  Receives the stream handle.
 * @return 0 on success; @c -EINVAL for an empty channel mask or an
 *         unsupported format / channel / packet size combination; @c -EBUSY if
 *         a stream of this direction already exists.
 *
 * @warning Always initialise @p *outu to @c NULL and check both the return
 *          value and the handle: some board drivers return 0 without creating
 *          anything when @p sobj names neither an RX nor a TX endpoint.
 */
int usdr_dms_create_ex(pdm_dev_t device,
                       const char* sobj,
                       const char* dformat,
                       logical_ch_msk_t channels,
                       unsigned pktsyms,
                       unsigned flags,
                       pusdr_dms_t* outu);


/**
 * @brief Create a stream with an explicit channel list.
 *
 * Like usdr_dms_create_ex(), but the channels are given as an ordered list of
 * names or numbers, which allows reordering (e.g. swapping A and B).
 *
 * @param channels    Channel list, see @ref usdr_channel_info; must not be
 *                    @c NULL.
 * @param parameters  Reserved for stream specific options; pass @c NULL.
 */
int usdr_dms_create_ex2(pdm_dev_t device,
                        const char* sobj,
                        const char* dformat,
                        const usdr_channel_info_t* channels,
                        unsigned pktsyms,
                        unsigned flags,
                        const char* parameters,
                        pusdr_dms_t* outu);

/**
 * @brief Destroy a stream and power down the corresponding RF path.
 *
 * Stop the stream with usdr_dms_op() first and make sure no thread is inside
 * usdr_dms_recv() / usdr_dms_send().  The handle is invalid afterwards.
 * Must be called before usdr_dmd_close(); closing the device frees leftover
 * streams, so destroying a stream after its device is a use after free.
 */
int usdr_dms_destroy(pusdr_dms_t stream);

/**
 * @brief Query the negotiated packet geometry.
 *
 * Call it once after creation to size the host buffers:
 * usdr_dms_nfo::channels buffers of usdr_dms_nfo::pktbszie bytes each.
 */
int usdr_dms_info(pusdr_dms_t stream, usdr_dms_nfo_t* nfo);

/** @} */

/** Reserved for multi-part receive; not used by current implementations. */
struct usdr_dms_frame_nfo {
    dm_time_t time;
    unsigned samples;
};

/** Per-packet receive information returned by usdr_dms_recv(). */
struct usdr_dms_recv_nfo {
    dm_time_t fsymtime; /**< Stream time (sample index) of the first sample in
                             the buffers.  Jumps forward by the amount of data
                             lost when the device overruns. */
    unsigned totsyms;   /**< Valid samples per channel in the buffers; always a
                             full packet (usdr_dms_nfo::pktsyms). */
    unsigned totlost;   /**< @b Cumulative number of packets dropped by the
                             device since the stream was created (not samples,
                             and not per call).  Compare with the previous
                             value to detect an overrun. */
    unsigned max_parts; /**< Reserved, ignored. */
    uint64_t extra;     /**< Raw hardware status word, for diagnostics. */
    struct usdr_dms_frame_nfo parts[0]; /**< Reserved, never written. */
};
typedef struct usdr_dms_recv_nfo usdr_dms_recv_nfo_t;

/** Transmit path status returned by usdr_dms_send_stat().  The structure is
 *  only written when the transport reports status for the packet; zero it
 *  before the call. */
struct usdr_dms_send_stat {
    dm_time_t lhwtime;  /**< Low 32 bits of the hardware stream time at the
                             moment the buffer was queued. */
    dm_time_t opkttime; /**< Reserved, always 0. */
    unsigned ktime;     /**< Raw hardware status word, for diagnostics. */
    unsigned underruns; /**< Cumulative count of bursts dropped because they
                             arrived late or the device FIFO ran dry. */

    uint8_t fifo_used; // 0 -- EMPTY; 255 -- FULL
    uint8_t reserved[3];

};
typedef struct usdr_dms_send_stat usdr_dms_send_stat_t;

/** @name Data transfer
 *  @{ */

/**
 * @brief Receive one packet.
 *
 * Blocks until a full packet is available, converts it to the host format and
 * de-interleaves it into the caller's buffers.
 *
 * @param stream        RX stream.
 * @param stream_buffs  Array of usdr_dms_nfo::channels pointers, each to a
 *                      buffer of at least usdr_dms_nfo::pktbszie bytes
 *                      (this can be slightly more than
 *                      <tt>pktsyms * sample size</tt> because of hardware
 *                      word padding, so always size from @c pktbszie).
 *                      The buffers must be 64-byte aligned, see the warning
 *                      below.
 * @param timeout_ms    Maximum time to wait, in milliseconds.
 * @param[out] nfo      Receives timing and loss information; may be @c NULL.
 * @return 0 when a packet was delivered; @c -ETIMEDOUT if none arrived in
 *         time (the buffers are untouched, call again); @c -EAGAIN on a
 *         stream created with @ref DMS_FLAG_NEED_FD when no packet is ready
 *         (see usdr_dms_get_fd()); @c -ENOTSUP on a TX stream; another
 *         negative errno on a transport failure, after which the stream
 *         should be destroyed.
 *
 * @warning Several AVX2 / AVX-512 sample converters use aligned loads and
 *          stores on the caller's buffers.  Allocate every stream buffer with
 *          64-byte alignment (@c posix_memalign(), @c aligned_alloc()); a
 *          plain @c malloc() or @c std::vector buffer crashes with SIGSEGV on
 *          such CPUs for the affected format combinations (for example
 *          @c "cf32@ci12").  The same applies to usdr_dms_send().
 */
int usdr_dms_recv(pusdr_dms_t stream,
                  void **stream_buffs,
                  unsigned timeout_ms,
                  usdr_dms_recv_nfo_t *nfo);

/**
 * @brief Transmit samples.
 *
 * Converts the samples to the wire format and queues them in the device.
 * Blocks while the device queue is full.
 *
 * @param stream        TX stream.
 * @param stream_buffs  Array of usdr_dms_nfo::channels pointers, each to
 *                      @p samples samples in the host format, 64-byte
 *                      aligned (see the warning at usdr_dms_recv()).
 * @param samples       Samples per channel to send; not 0.  Up to
 *                      usdr_dms_nfo::pktsyms samples go out as one
 *                      transfer.  A longer block, or one that is not a
 *                      whole number of the stream's hardware bursts, is
 *                      split by the library into several transfers that
 *                      follow each other in stream time; the call returns
 *                      when the last one is queued.  The LimeSDR stream
 *                      does not split: it returns @c -EINVAL for more than
 *                      @c pktsyms.
 * @param timestamp     Stream time at which the first sample is to be
 *                      transmitted.  Bursts that arrive at the device too
 *                      late are dropped and counted as underruns.  Pass
 *                      @c UINT64_MAX (any value with the top bit set) to send
 *                      as soon as possible, without timing.
 * @param timeout       Maximum time to wait for queue space, in milliseconds
 *                      (per internal burst).
 * @return 0 on success; @c -ETIMEDOUT if the device did not free queue space
 *         in time (typically the stream is not started or the timestamp is far
 *         in the future; transfers of a split block queued before that stay
 *         queued); @c -ENOTSUP on an RX stream; @c -EINVAL if @p samples
 *         does not fit the stream (LimeSDR, see above).
 */
int usdr_dms_send(pusdr_dms_t stream,
                  const void **stream_buffs,
                  unsigned samples,
                  dm_time_t timestamp,
                  unsigned timeout);

/**
 * @brief Transmit samples and report transmit path status.
 *
 * Same as usdr_dms_send(); additionally fills @p stat (may be @c NULL) with
 * the status the device reported for this buffer.
 */
int usdr_dms_send_stat(pusdr_dms_t stream,
                       const void **stream_buffs,
                       unsigned samples,
                       dm_time_t timestamp,
                       unsigned timeout,
                       usdr_dms_send_stat_t* stat);

/**
 * @brief Get a file descriptor for poll()/select()/epoll.
 *
 * Only available if the stream was created with @ref DMS_FLAG_NEED_FD and the
 * transport supports it.  The descriptor signals that the stream has work
 * pending, so that usdr_dms_recv() can be driven from an event loop.  It
 * belongs to the stream: do not close it.
 *
 * @par Contract of a stream created with DMS_FLAG_NEED_FD
 * The application keeps the descriptor in its own poll()/select()/epoll loop
 * and calls usdr_dms_recv() once the descriptor has fired.  A call must not
 * stall that loop, so on the USB transports it does not wait in this mode:
 * with no packet ready it returns @c -EAGAIN at once and the timeout is
 * ignored.  Do not use such a stream with a plain blocking receive loop.
 *
 * @return The descriptor (>= 0), or a negative value if the stream has none
 *         (note: this is -1 rather than a meaningful errno when the stream
 *         was created without @ref DMS_FLAG_NEED_FD).
 */
int usdr_dms_get_fd(pusdr_dms_t stream);

/**
 * @brief Tell the device that the host is ready to receive.
 *
 * Arms the RX buffer notification of the device.  usdr_dms_recv() does this
 * implicitly on its first call, so the function is only needed in poll()
 * driven operation, before waiting on the descriptor from usdr_dms_get_fd()
 * for the first time.  Returns @c -ENOTSUP on TX streams.
 */
int usdr_dms_set_ready(pusdr_dms_t stream);

/** @} */

/** @name Start, stop and synchronisation
 *  @{ */

/**
 * @brief Select what starts the device's sample timer.
 *
 * RX and TX share one timer; this call arms it so that both directions start
 * on the same sample and stream time 0 is well defined.  The usual sequence is
 * <tt>usdr_dms_sync(dev, "off", ...)</tt>, usdr_dms_op(USDR_DMS_START) on every
 * stream, then usdr_dms_sync() with the wanted mode.
 *
 * @param device    Device handle.
 * @param synctype  One of:
 *                  - @c "off"        stop the timer (hold everything);
 *                  - @c "none" or @c NULL  free running, start immediately;
 *                  - @c "all"        start when every stream listed in
 *                                    @p pstream is running (RX and TX aligned);
 *                  - @c "rx"         start with the RX stream;
 *                  - @c "tx"         start with the TX stream;
 *                  - @c "any"        start with whichever stream runs first;
 *                  - @c "1pps" / @c "sysref"  start on the next external
 *                                    1PPS / SYSREF edge;
 *                  - @c "sysref+gen" as above and generate SYSREF.
 * @param scount    Number of entries in @p pstream (1 or 2 for @c "all").
 * @param pstream   The streams to synchronise; entries may be @c NULL.
 * @return 0 on success, @c -EINVAL for an unknown mode or a bad @p scount.
 */
int usdr_dms_sync(pdm_dev_t device,
                  const char* synctype,
                  unsigned scount,
                  pusdr_dms_t *pstream);

/** Commands for usdr_dms_op(). */
enum usdr_dms_op_types {
    USDR_DMS_START,    /**< Start streaming. */
    USDR_DMS_STOP,     /**< Stop streaming. */
    USDR_DMS_START_AT, /**< Reserved: currently behaves as USDR_DMS_START,
                            the time argument is ignored. */
    USDR_DMS_STOP_AT,  /**< Reserved: currently behaves as USDR_DMS_STOP,
                            the time argument is ignored. */
};

/**
 * @brief Start or stop a stream.
 *
 * @param stream   Stream handle.
 * @param command  One of @ref usdr_dms_op_types.
 * @param tm       Reserved for timed start/stop; pass 0.
 */
int usdr_dms_op(pusdr_dms_t stream,
                unsigned command,
                dm_time_t tm);

/** @} */


#ifdef __cplusplus
}
#endif

#endif
