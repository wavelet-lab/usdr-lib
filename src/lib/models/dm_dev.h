// Copyright (c) 2023-2024 Wavelet Lab
// SPDX-License-Identifier: MIT

#ifndef DM_DEV_H
#define DM_DEV_H

/**
 * @file dm_dev.h
 * @brief Device object: discovery, open/close and the parameter tree.
 *
 * This is the entry point of the public API.  A device is opened from a
 * @e connection @e string, configured through a tree of named parameters
 * (a small virtual file system, e.g. @c /dm/rate/master or
 * @c /dm/sdr/0/rx/frequency) and then used to create sample streams, see
 * dm_stream.h.
 *
 * @par Conventions
 * - Every function returns 0 on success or a @b negative @c errno value
 *   (@c -ENODEV, @c -EINVAL, @c -ENOENT, ...) unless stated otherwise.
 * - Handles are opaque.  None of the functions accept a @c NULL handle.
 * - A device handle is @b not thread safe: calls on the same device must be
 *   serialised by the caller.  The only supported concurrency is one thread in
 *   usdr_dms_recv() and one in usdr_dms_send() on different streams, with
 *   parameter access from the same or a third thread at the caller's risk.
 *
 * @par Connection string
 * A comma separated list of @c key=value pairs and bare @c key flags;
 * whitespace around keys and values is ignored, at most 64 entries and 2047
 * characters are used.  An empty string or @c NULL opens the first device
 * found.  Keys handled by the library itself:
 * - @c bus=NAME        select the transport and, optionally, the device:
 *                      @c usb or @c usb@BUS/PORT/ADDR for USB,
 *                      @c pci, @c pci/usdr0 or @c /dev/usdr0 for PCIe.
 *                      Several names separated by @c ':' (at most 32) open
 *                      the devices as one synchronised multi-device.  All of
 *                      them must be boards of the same type, otherwise the
 *                      open fails with @c -EINVAL; on Windows a multi-device
 *                      is refused with @c -ENOTSUP.
 * - @c device=NAME     PCIe device node name, e.g. @c usdr0.
 * - @c loglevel=N      set the global log level, see usdr_logging.h.
 * - @c cpulimit=N      restrict the SIMD instruction set used by the sample
 *                      converters (diagnostics only).
 *
 * The keys may come in any order.
 *
 * Every key is also handed to the transport and to the board driver, which
 * pick up their own: @c mmapio=0|1 (PCIe), @c timescale=N (USB: multiplies
 * the bus timeouts, for a device that runs in a simulator), @c fe=...,
 * @c extclk=..., @c extref=... and flags such as @c nodec.  A string that
 * consists only of a device node, @c "/dev/usdr0", selects that node for the
 * PCIe transport; unlike @c bus=/dev/usdr0 it does not keep the USB
 * transports, which are probed first, from opening a USB board.
 *
 * A key that needs a value must have one.  @c bus, @c loglevel and
 * @c cpulimit given bare or with nothing after the @c '=' make the call fail
 * with @c -EINVAL before any device is looked for.  @c mmapio and the board
 * keys that read a value (@c extclk, @c extref, @c lmk, @c decim) are refused
 * with @c -EINVAL by the transport or board that reads them, which the caller
 * sees only if no other transport is probed afterwards, see
 * usdr_dmd_create_string().
 */

#ifdef __cplusplus
extern "C" {
#endif

#include <usdr_port.h>

struct dm_dev;
typedef struct dm_dev dm_dev_t;
/** Opaque device handle, created by usdr_dmd_create_string(). */
typedef dm_dev_t* pdm_dev_t;

/** @name Device life cycle
 *  @{ */

/**
 * @brief Open a device.
 *
 * Probes the transports in turn (USB, FT601, then PCIe on Linux) with the
 * given parameters, opens the first device that matches, identifies the board
 * and initialises it.
 *
 * @param connection_string  See "Connection string" in the file description;
 *                           may be @c NULL.
 * @param[out] odev          Receives the new handle on success; left untouched
 *                           on failure.
 * @return 0 on success; @c -EINVAL when @c bus, @c loglevel or @c cpulimit
 *         has no value or the boards of a multi-device differ.  Otherwise the
 *         error of the @b last transport probed, which hides what an earlier
 *         one reported.  On Linux that is the PCIe transport (the Verilator
 *         bridge in builds that enable it), so a failed open returns
 *         @c -ENODEV when @c bus names another transport and the @c errno of
 *         opening the device node otherwise (@c -ENOENT without a PCIe board
 *         or its driver, @c -EACCES), also when a USB board was found but
 *         failed to initialise.
 *
 * @note When the environment variable @c USDR_DEBUG is set the library also
 *       starts a debug service that gives any local process full read/write
 *       access to the parameter tree, see dm_debug.h.  Never set it in
 *       production.  If the service cannot be started the open fails with
 *       the error that stopped it.
 */
int usdr_dmd_create_string(const char* connection_string, pdm_dev_t* odev);

/**
 * @brief Close a device and release everything it owns.
 *
 * Destroy all streams of the device with usdr_dms_destroy() first.  Board
 * drivers free whatever streams are left when the device is closed, so a
 * stream handle must never be used (or destroyed) after this call.
 *
 * @param dev  Device handle; must not be @c NULL.
 * @return Always 0.
 */
int usdr_dmd_close(pdm_dev_t dev);

/**
 * @brief Enumerate attached devices.
 *
 * The result is a text list with one device per line, each line terminated
 * by a newline character.  A line is itself a valid connection string for
 * usdr_dmd_create_string(), for example @c "bus=usb@1/2/3" or
 * @c "bus=pci,device=usdr0".
 *
 * @param filer_string  Filter in connection-string syntax, or @c NULL / "" to
 *                      list everything.
 * @param max_buf       Size of @p devlist in bytes.
 * @param[out] devlist  Receives the list.
 * @return Number of devices found (> 0); @c -ENODEV when there are none;
 *         @c -EINVAL when the filter has a @c bus key without a value.  In
 *         both error cases @p devlist is set to an empty string.
 *
 * @warning The list is @b not NUL terminated when it does not fit in
 *          @p max_buf bytes.  Use a buffer of at least 4096 bytes (the
 *          library's own internal limit) and terminate it yourself:
 *          @code
 *          char list[4096 + 1];
 *          int n = usdr_dmd_discovery(NULL, sizeof(list) - 1, list);
 *          list[sizeof(list) - 1] = 0;
 *          @endcode
 */
int usdr_dmd_discovery(const char* filer_string, unsigned max_buf, char* devlist);

/**
 * @brief Open a device through an externally provided WebUSB transport.
 *
 * Used by the WebAssembly build, where USB access is implemented by the
 * embedding JavaScript code.  Not for use by native applications.
 *
 * @param vidpid     USB identifier as @c (VID << 16) | PID.
 * @param webops     Transport callbacks (@c struct webusb_ops, see
 *                   lib/webusb).
 * @param param      Opaque value handed back to the callbacks.
 * @param[out] odev  Receives the new handle.
 */
int usdr_dmd_create_webusb(unsigned vidpid, void* webops, uintptr_t param, pdm_dev_t* odev);

/** @} */

/** @name Parameter tree
 *
 * Every tunable of a board is a node in a tree of slash separated paths.  By
 * convention:
 * - @c /dm/...   device-model level controls meant for applications
 *                (@c /dm/rate/master, @c /dm/sdr/0/rx/frequency,
 *                @c /dm/sdr/0/rx/gain, @c /dm/sdr/refclk/path,
 *                @c /dm/sensor/temp, ...);
 * - @c /ll/...   low-level description of the hardware: stream endpoints
 *                (@c /ll/srx/0, @c /ll/stx/0), bus cores, constants such as
 *                @c /ll/sdr/max_hw_rx_chans;
 * - @c /debug/... raw register access to the on-board chips, used by the
 *                register monitor.
 *
 * The set of nodes depends on the board; use usdr_dme_filter() to list them.
 *
 * @p path arguments are matched with shell wildcards (@c fnmatch()), so
 * @c *, @c ? and @c [ are meta characters; if several nodes match the first
 * one is used.  Paths are limited to 127 characters.  Frequencies are in Hz, sample
 * rates in samples per second, gains in dB unless the board documentation says
 * otherwise.
 *  @{ */

/** One entry of a usdr_dme_filter() listing. */
struct dme_param {
    const char* fullpath; /**< Full path of the node.  Points into storage
                               owned by the device: copy the string if it is
                               kept beyond the next call on the device. */
};
typedef struct dme_param dme_param_t;

/**
 * @brief List the parameters whose path matches a wildcard pattern.
 *
 * @param dev        Device handle.
 * @param pattern    @c fnmatch() pattern; a single asterisk lists everything,
 *                   <tt>"/dm/sdr/0/rx/"</tt> followed by an asterisk lists
 *                   the RX controls.
 * @param count      Capacity of @p objs.  Must be > 0; keep it modest (the
 *                   implementation allocates a temporary array of this many
 *                   entries on the stack).
 * @param[out] objs  Receives up to @p count entries.
 * @return Number of entries stored (possibly 0).  The listing is silently
 *         truncated at @p count.
 */
int usdr_dme_filter(pdm_dev_t dev, const char* pattern, unsigned count, dme_param_t* objs);

/**
 * @brief Read an integer parameter, truncated to 32 bit.
 *
 * Same as usdr_dme_get_uint() but only the low 32 bits of the value are
 * returned; there is no overflow check.
 */
int usdr_dme_get_u32(pdm_dev_t dev, const char* path, uint32_t *oval);

/**
 * @brief Read an integer parameter.
 *
 * @param dev        Device handle.
 * @param path       Parameter path (wildcards allowed, first match wins).
 * @param[out] oval  Receives the value; signed quantities (e.g. a temperature
 *                   or a baseband frequency offset) are returned as the two's
 *                   complement bit pattern of an @c int64_t.
 * @return 0 on success, @c -ENOENT if no node matches or the node cannot be
 *         read, otherwise the error of the hardware access.
 *
 * @warning A few diagnostic nodes store more than one 64-bit word through
 *          @p oval (for example @c /dm/debug/all on xSDR writes two).  Read
 *          those only with a sufficiently large array, and never through
 *          usdr_dme_get_u32().
 */
int usdr_dme_get_uint(pdm_dev_t dev, const char* path, uint64_t *oval);

/**
 * @brief Read a string parameter.
 *
 * @param[out] oval  Receives a pointer to a string owned by the device; do not
 *                   free it, and do not use it after usdr_dmd_close().
 *
 * @warning The parameter tree carries no type information on this path: the
 *          64-bit value of the node is simply reinterpreted as a
 *          <tt>const char*</tt>.  Calling this on a node that is not a string
 *          yields a wild pointer.  Only use it on nodes documented as strings.
 */
int usdr_dme_get_string(pdm_dev_t dev, const char* path, const char** oval);

/**
 * @brief Write an integer parameter.
 *
 * The call returns after the hardware has been reprogrammed, which may take
 * from microseconds (a gain) to hundreds of milliseconds (a sample rate change
 * with PLL relock and calibration).
 *
 * @param dev   Device handle.
 * @param path  Parameter path (wildcards allowed, first match wins).
 * @param val   New value; pass signed quantities cast from @c int64_t.
 * @return 0 on success, @c -ENOENT if no node matches or the node cannot be
 *         written, @c -EPERM for a constant, @c -EINVAL / @c -ERANGE if the
 *         board rejects the value, otherwise the error of the hardware
 *         access.
 *
 * @warning A few nodes expect a @b pointer in @p val rather than a number:
 *          array nodes such as @c /dm/rate/rxtxadcdac (a <tt>uint32_t[4]</tt>
 *          of RX/TX/ADC/DAC rates) and name nodes such as
 *          @c /dm/sdr/refclk/path or the RF path selectors, which accept
 *          either a small index or a string pointer and tell them apart by
 *          magnitude only (on xSDR anything above 4096 is treated as a
 *          pointer).  A wrong integer written to such a node is
 *          dereferenced by the library.  Never forward unvalidated external
 *          input (network, scripts) to this function.
 */
int usdr_dme_set_uint(pdm_dev_t dev, const char* path, uint64_t val);

/**
 * @brief Write a string parameter.
 *
 * @param val  NUL terminated string.  It only has to stay valid for the
 *             duration of the call.
 *
 * @warning Same type caveat as usdr_dme_get_string(): the pointer is passed
 *          as the 64-bit value of the node, so calling this on an integer node
 *          programs the pointer value into the hardware.
 */
int usdr_dme_set_string(pdm_dev_t dev, const char* path, const char* val);


/** One assignment for usdr_dme_findsetv_uint(). */
struct dme_findsetv_data {
    const char* name;  /**< Path relative to the @p directory argument. */
    uint64_t value;    /**< Value to write. */
    bool ignore;       /**< Skip this entry. */
    bool stopOnFail;   /**< Abort the whole batch if this entry fails; when
                            false a failure is only logged. */
};

/**
 * @brief Write a batch of integer parameters.
 *
 * Entries are applied in array order, which matters for the hardware (set the
 * LO before calibration, the path before the gain, ...).
 *
 * @param dev        Device handle.
 * @param directory  Prefix prepended to every @c name, including the trailing
 *                   slash (e.g. @c "/dm/sdr/0/"), or @c NULL for none.
 * @param count      Number of entries in @p pdata.
 * @param pdata      Assignments.
 * @return 0 if every entry marked @c stopOnFail succeeded, otherwise the error
 *         of the first such entry that failed; entries after it are not
 *         applied and earlier ones are not rolled back.
 */
int usdr_dme_findsetv_uint(pdm_dev_t dev, const char* directory, unsigned count,
                           const struct dme_findsetv_data* pdata);

/** @} */

/* Unimplemented draft of a change-notification API, kept for reference. */
#if 0
typedef int (*entity_cb_filer_t)(pdm_dev_t, const dm_dev_entity_t*, void*, uint64_t, uint64_t*);
/* modify value before the call */
int usdr_dme_filter(pdm_dev_t dev, dm_dev_entity_t entity, entity_cb_filer_t fn, void* param);

typedef void (*entity_cb_notify_t)(pdm_dev_t, const dm_dev_entity_t*, void*, uint64_t);
/* notify if the value of the paramter was changed */
int usdr_dme_notify(pdm_dev_t dev, dm_dev_entity_t entity, entity_cb_notify_t fn, void* param);

/* free complex entity, or do nothing in simple case */
void usdr_dme_release(pdm_dev_t dev, dm_dev_entity_t entity);
#endif

#ifdef __cplusplus
}
#endif


#endif
