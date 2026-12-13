// Copyright (c) 2023-2024 Wavelet Lab
// SPDX-License-Identifier: MIT

#ifndef USDR_LOWLEVEL_H
#define USDR_LOWLEVEL_H

/**
 * @file usdr_lowlevel.h
 * @brief Transport abstraction ("low-level device", library internal).
 *
 * A low-level device (::lldev_t) is one board reached over one transport
 * (USB bulk/control, PCIe kernel driver, FT601, Verilator bridge, WebUSB).
 * It offers two services to the layers above through ::lowlevel_ops:
 * - @b low-speed operations (lowlevel_ops::ls_op): synchronous register,
 *   SPI, I2C, DRP, GPIO and RFFE transactions used for configuration;
 * - @b streams: high-rate sample transfer, either zero-copy through
 *   transport owned DMA buffers (recv_dma_* / send_dma_*) or through caller
 *   buffers (recv_buf / send_buf).
 *
 * Transports are compiled in as plugins (::lowlevel_plugin) and registered in
 * usdr_lowlevel.c.  lowlevel_create() asks each plugin in turn to open a device
 * matching the connection parameters; the plugin then identifies the board
 * and attaches the matching board driver (::device_t, see device/device.h),
 * which is reachable through lowlevel_get_device().
 *
 * Layering, top to bottom:
 * @verbatim
 *   models/      dm_dev, dm_stream     public API
 *   device/      device_t + VFS        board drivers, parameter tree
 *   ipblks/ hw/                        FPGA core and chip drivers
 *   lowlevel/    lldev_t               transports (this file)
 * @endverbatim
 *
 * All functions return 0 or a negative errno.
 */
#include <usdr_port.h>
#include <usdr_logging.h>


#define USBG_LOG_TAG "USBG"

/** Kinds of low-speed operation, the @p ls_op argument of lowlevel_ops::ls_op. */
enum lowlevel_ls_ops {
    USDR_LSOP_HWREG = 0, // Write followed by read
    USDR_LSOP_SPI = 1,
    USDR_LSOP_I2C_DEV = 2, // Address format [8 bit instance_no][8 bit bus_no][16 bit i2c_address]
    USDR_LSOP_URAM = 3,  // Read followed by write
    USDR_LSOP_DRP = 4, // Xilinx DRP port

    USDR_LSOP_GPI = 5, //Internal GPI port / Read Only
    USDR_LSOP_GPO = 6, //Internal GPO port / Write Only

    USDR_LSOP_RFFE = 7, // MIPI RFFE register read or write of one byte.
                        // Address format [8 bit instance_no][4 bit bus_no][4 bit slave address][16 bit register],
                        // see MAKE_LSOP_RFFE_ADDR() in ipblks/rffe.h

    USDR_LSOP_CUSTOM_CMD = 65536, //Custom commands
};

/** Compose the address of a ::USDR_LSOP_I2C_DEV operation from instance,
 *  bus number and I2C device address.
 *  @note The expansion is not parenthesised as a whole: wrap the macro call in
 *        parentheses when it is used inside a larger expression. */
#define MAKE_LSOP_I2C_ADDR(i, b, a)  (((i) & 0xff) << 24) | (((b) & 0xff) << 16) | (((a) & 0xffff) << 0)
#define LSOP_I2C_INSTANCE(ls)        (((ls) >> 24) & 0xff)
#define LSOP_I2C_BUSNO(ls)           (((ls) >> 16) & 0xff)
#define LSOP_I2C_ADDR(ls)            (((ls) >> 0)  & 0xffff)

enum sdr_type {
    SDR_NONE = 0,
    SDR_USDR = 1,
    SDR_XSDR = 2,
    SDR_LIME = 3,
};
typedef enum sdr_type sdr_type_t;

// Types of operations
// - High speed stream operations
// - Low speed paramter rw
// - Generic/Dictionary request
// - Async interface

struct device;
struct lowlevel_ops;
struct lowlevel_dev;

typedef uint64_t subdev_t;           /**< Sub-device selector; 0 on every current board. */
typedef struct lowlevel_dev* lldev_t; /**< Low-level device handle. */
typedef unsigned lsopaddr_t;         /**< Address of a low-speed operation; layout depends on the operation. */
typedef unsigned stream_t;           /**< Transport stream number returned by stream_initialize. */

typedef struct device device_t;

/** Queries for lowlevel_ops::generic_get. */
enum lowlevel_generic_ops {
    LLGO_DEVICE_NAME,     /**< Human readable device name (C string). */
    LLGO_DEVICE_UUID,     /**< 16-byte board identifier (not a C string). */
    LLGO_DEVICE_SDR_TYPE, /**< An ::sdr_type value cast to a pointer. */
};

enum llstream_flags {
    LLSF_EXACT_VALUES = 1, //Fail if requested values can't be satisfied; otherwise use closest
    /// The stream must report a descriptor in lowlevel_stream_params::underlying_fd
    /// that the application waits on in its own poll()/select()/epoll loop. It
    /// calls recv_dma_wait / send_dma_get once the descriptor has fired, and
    /// these must not stall the loop: the USB transports return -EAGAIN at
    /// once when nothing is ready and ignore the timeout.
    LLSF_NEED_FDPOLL = 2,
};

/** Callback a transport without hardware TX descriptors invokes from
 *  send_dma_commit to post a buffer to the FPGA core. */
typedef int (*soft_tx_commit_fn_t)(void *param, unsigned sz, const void* oob_ptr, unsigned oob_size);
typedef int (*soft_rx_release_fn_t)(void *param);

/** Parameters of lowlevel_ops::stream_initialize.  Fields marked [out] are
 *  filled in by the transport. */
struct lowlevel_stream_params {
    unsigned flags;        ///< Combination of ::llstream_flags
    unsigned streamno;     ///< Stream index within the device
    unsigned block_size;   ///< Size of one transfer block in bytes
    unsigned buffer_count; ///< Number of blocks in the ring
    // Aux information of wire format

    /// Number of harware of channels streaming. For virtual streams ==0
    unsigned channels;

    /// Bits per sample in case of complex samples it's doubled (e.g. for ci16 == 32).
    /// It corresponds number of bits for all channels (might be useful for compressed format)
    unsigned bits_per_sym;
    int underlying_fd; ///< FD used for select/poll/epoll calls to get rid of blocking dma_wait/dma_get operations. Multiple streams may share same fd

    size_t out_mtu_size;     ///< Maximum transfer size for single transfer (burst)
    unsigned out_max_bursts; ///< Maximum number of bursts in a transaction

    unsigned dma_core_id;
    void* param;
    soft_tx_commit_fn_t soft_tx_commit;
};
typedef struct lowlevel_stream_params lowlevel_stream_params_t;

/**
 * @brief Operations of a transport.
 *
 * Every transport provides one instance.  Unless noted, calls on one device
 * are not serialised by the transport: the control path (ls_op) is expected
 * to be used from one thread at a time, the data path of each stream from one
 * thread per stream.
 */
struct lowlevel_ops {
    /** Query a device property, see ::lowlevel_generic_ops.  The returned
     *  pointer is owned by the device. */
    int (*generic_get)(lldev_t dev, int generic_op, const char** pout);

    /**
     * Low-speed transaction.
     *
     * @param ls_op       One of ::lowlevel_ls_ops.
     * @param ls_op_addr  Register address, SPI/I2C bus address, ...
     * @param meminsz     Number of bytes to @b read from the device into
     *                    @p pin (0 for none).
     * @param pin         Destination of the data read ("in" = into the host).
     * @param memoutsz    Number of bytes to @b write to the device from
     *                    @p pout (0 for none).
     * @param pout        Data to write ("out" = out of the host).
     *
     * For ::USDR_LSOP_HWREG the sizes are multiples of 4 and the data are
     * host-endian 32-bit words.  Use the lowlevel_reg_* / lowlevel_spi_*
     * inline wrappers below rather than calling this directly.
     */
    int (*ls_op)(lldev_t dev, subdev_t subdev,
                 unsigned ls_op, lsopaddr_t ls_op_addr,
                 size_t meminsz, void* pin, size_t memoutsz,
                 const void* pout);

    // Stream functions
    int (*stream_initialize)(lldev_t dev, subdev_t subdev, lowlevel_stream_params_t* params, stream_t* channel);
    int (*stream_deinitialize)(lldev_t dev, subdev_t subdev, stream_t channel);

    // Zero-copy Ring DMA functions
    //
    // RX: recv_dma_wait() blocks up to `timeout` ms for the next filled block
    //     and returns a pointer into the transport's ring; the caller must
    //     hand every block back, in order, with recv_dma_release().
    // TX: send_dma_get() blocks for a free block, the caller fills it and
    //     queues it with send_dma_commit().
    // oob_ptr/oob_size carry per-block out-of-band data (time stamps, status);
    // on input *oob_size is the capacity of oob_ptr, on output the bytes used.
    // The timeout functions return -ETIMEDOUT when nothing became available
    // (-EAGAIN, without waiting, on a ::LLSF_NEED_FDPOLL stream over USB).
    int (*recv_dma_wait)(lldev_t dev, subdev_t subdev, stream_t channel, void** buffer, void* oob_ptr, unsigned *oob_size, unsigned timeout);
    int (*recv_dma_release)(lldev_t dev, subdev_t subdev, stream_t channel, void* buffer);

    int (*send_dma_get)(lldev_t dev, subdev_t subdev, stream_t channel, void** buffer, void* oob_ptr, unsigned *oob_size, unsigned timeout);
    int (*send_dma_commit)(lldev_t dev, subdev_t subdev, stream_t channel, void* buffer, unsigned sz, const void* oob_ptr, unsigned oob_size);

    // Normal functions (copy)
    int (*recv_buf)(lldev_t dev, subdev_t subdev, stream_t channel, void** buffer, unsigned *expected_sz, void* oob_ptr, unsigned *oob_size, unsigned timeout);
    int (*send_buf)(lldev_t dev, subdev_t subdev, stream_t channel, void* buffer, unsigned sz, const void* oob_ptr, unsigned oob_size, unsigned timeout);

    // TODO Async operations
    int (*await)(lldev_t dev, subdev_t subdev, unsigned await_id, unsigned op, void** await_inout_aux_data, unsigned timeout);

    /** Close the transport and free the device, including the attached
     *  board driver.  @p dev is invalid afterwards. */
    int (*destroy)(lldev_t dev);
};
typedef struct lowlevel_ops lowlevel_ops_t;

/** @brief Operations table of a device. */
lowlevel_ops_t* lowlevel_get_ops(lldev_t dev);
/** @brief Device name for log messages; never @c NULL. */
const char* lowlevel_get_devname(lldev_t dev);
/** @brief 16-byte board identifier, or @c NULL if the transport has none. */
const uint8_t* lowlevel_get_uuid(lldev_t dev);

/** @name Register, SPI, DRP, GPIO and RFFE helpers
 *  Thin typed wrappers around lowlevel_ops::ls_op.
 *  @{ */

static inline int lowlevel_ls_op(lldev_t dev, subdev_t subdev,
                                 unsigned ls_op, lsopaddr_t ls_op_addr,
                                 size_t meminsz, void* pin, size_t memoutsz,
                                 const void* pout) {
    return lowlevel_get_ops(dev)->ls_op(dev, subdev, ls_op, ls_op_addr,
                                        meminsz, pin, memoutsz, pout);
}

static inline int lowlevel_reg_wr16(lldev_t dev, subdev_t subdev,
                                    lsopaddr_t ls_op_addr, uint16_t out) {
    return lowlevel_get_ops(dev)->ls_op(dev, subdev, USDR_LSOP_HWREG, ls_op_addr,
                                        0, NULL, 2, &out);
}

static inline int lowlevel_reg_wr32(lldev_t dev, subdev_t subdev,
                                    lsopaddr_t ls_op_addr, uint32_t out) {
    return lowlevel_get_ops(dev)->ls_op(dev, subdev, USDR_LSOP_HWREG, ls_op_addr,
                                        0, NULL, 4, &out);
}

static inline int lowlevel_reg_wrndw(lldev_t dev, subdev_t subdev,
                                    lsopaddr_t ls_op_addr, const uint32_t* out, unsigned ndw) {
    return lowlevel_get_ops(dev)->ls_op(dev, subdev, USDR_LSOP_HWREG, ls_op_addr,
                                        0, NULL, 4 * ndw, out);
}

static inline int lowlevel_reg_rd32(lldev_t dev, subdev_t subdev,
                                    lsopaddr_t ls_op_addr, uint32_t *pout) {
    return lowlevel_get_ops(dev)->ls_op(dev, subdev, USDR_LSOP_HWREG, ls_op_addr,
                                        4, pout, 0, NULL);
}

static inline int lowlevel_reg_rd16(lldev_t dev, subdev_t subdev,
                                    lsopaddr_t ls_op_addr, uint16_t *pout) {
    return lowlevel_get_ops(dev)->ls_op(dev, subdev, USDR_LSOP_HWREG, ls_op_addr,
                                        2, pout, 0, NULL);
}

static inline int lowlevel_reg_rdndw(lldev_t dev, subdev_t subdev,
                                    lsopaddr_t ls_op_addr, uint32_t *pout, unsigned ndw) {
    return lowlevel_get_ops(dev)->ls_op(dev, subdev, USDR_LSOP_HWREG, ls_op_addr,
                                        4 * ndw, pout, 0, NULL);
}

static inline int lowlevel_spi_tr32(lldev_t dev, subdev_t subdev,
                                    lsopaddr_t ls_op_addr, uint32_t tout, uint32_t* tin) {
    return lowlevel_get_ops(dev)->ls_op(dev, subdev, USDR_LSOP_SPI, ls_op_addr,
                                        (tin) ? 4 : 0, tin, 4, &tout);
}

static inline int lowlevel_drp_wr16(lldev_t dev, subdev_t subdev, unsigned port,
                                    uint16_t regaddr, uint16_t out) {
    return lowlevel_get_ops(dev)->ls_op(dev, subdev, USDR_LSOP_DRP, (port << 16) | regaddr,
                                        0, NULL, 2, &out);
}

static inline int lowlevel_drp_rd16(lldev_t dev, subdev_t subdev, unsigned port,
                                    uint16_t regaddr, uint16_t *pout) {
    return lowlevel_get_ops(dev)->ls_op(dev, subdev, USDR_LSOP_DRP, (port << 16) | regaddr,
                                        2, pout, 0, NULL);
}

static inline int lowlevel_gpo_wr8(lldev_t dev, subdev_t subdev, unsigned addr, uint8_t out) {
    return lowlevel_get_ops(dev)->ls_op(dev, subdev, USDR_LSOP_GPO, addr, 0, NULL, 1, &out);
}

static inline int lowlevel_gpi_rd32(lldev_t dev, subdev_t subdev, unsigned addr, uint32_t *pout) {
    return lowlevel_get_ops(dev)->ls_op(dev, subdev, USDR_LSOP_GPI, addr, 4, pout, 0, NULL);
}

static inline int lowlevel_rffe_wr8(lldev_t dev, subdev_t subdev,
                                    lsopaddr_t ls_op_addr, uint8_t out) {
    return lowlevel_get_ops(dev)->ls_op(dev, subdev, USDR_LSOP_RFFE, ls_op_addr,
                                        0, NULL, 1, &out);
}

static inline int lowlevel_rffe_rd8(lldev_t dev, subdev_t subdev,
                                    lsopaddr_t ls_op_addr, uint8_t *pout) {
    return lowlevel_get_ops(dev)->ls_op(dev, subdev, USDR_LSOP_RFFE, ls_op_addr,
                                        1, pout, 0, NULL);
}

/** @} */

/** @brief Destroy a low-level device, see lowlevel_ops::destroy. */
static inline int lowlevel_destroy(lldev_t dev) {
    return lowlevel_get_ops(dev)->destroy(dev);
}

enum lowlevel_plugin_info {
    LLPI_NAME_STR,
    LLPI_DESCRIPTION_STR,
    LLPI_VERSION_STR,
};

// Standard llparameters name
#define LL_DEVICE_PARAM  "device"
#define LL_DEVICE_SERIAL "serial"


/**
 * @brief A transport plugin.
 *
 * In all three callbacks the parameters are the parsed connection string:
 * @p pcount keys with their values; a value pointer is @c NULL for a key given
 * without @c =value, so implementations must check before dereferencing.
 */
struct lowlevel_plugin {
    /** Static description string, see ::lowlevel_plugin_info. */
    const char* (*info_str)(unsigned iparam);
    /** Write one line per matching device (a connection string terminated by
     *  a newline) to @p outbuf of @p maxbuf bytes.  Returns the number of
     *  devices, or a negative errno (-ENODEV when the filter addresses another
     *  transport, -EINVAL when a key the plugin reads, such as @c bus, has
     *  no value). */
    int (*discovery)(unsigned pcount, const char** filterparams, const char** filtervals, unsigned maxbuf, char* outbuf);
    /** Open the first device matching the parameters and attach its board
     *  driver.  Returns -ENODEV when @c bus addresses another transport or,
     *  in the USB plugins, when no device matches (the PCIe plugin returns
     *  the errno of opening the device node instead); -EINVAL when a key the
     *  plugin reads (@c bus, @c mmapio) has no value; otherwise the error of
     *  the open or of the board initialisation. */
    int (*create)(unsigned pcount, const char** devparam, const char** devval, lldev_t* odev, unsigned vidpid, void* webops, uintptr_t param);
};

//int lowlevel_info(const char* driver, unsigned iparam, size_t osz, char* obuffer);

/**
 * @brief Enumerate devices over all transports.
 *
 * Concatenates the output of every plugin's discovery callback in @p buf (one
 * newline terminated connection string per device).
 *
 * @return Total number of devices found; 0 if none (never negative: a plugin
 *         that fails, also with -EINVAL, counts as having found nothing).
 */
int lowlevel_discovery(unsigned pcount, const char** devparam, const char **devval,
                       unsigned maxbuf, char* buf);
/**
 * @brief Open a device: tries every transport plugin in registration order
 *        and returns the first success.
 * @return 0, or the error of the last plugin tried.  An error of an earlier
 *         plugin, including -EINVAL for a key without a value, is not kept.
 */
int lowlevel_create(unsigned pcount, const char** devparam, const char **devval, lldev_t* odev, unsigned vidpid, void* webops, uintptr_t param);

/** @brief Board driver attached to a low-level device. */
device_t* lowlevel_get_device(lldev_t obj);

/**
 * @brief Common header of every transport's device structure.
 *
 * Transports embed it as the first member of their private structure and
 * cast ::lldev_t to it.
 */
struct lowlevel_dev {
    lowlevel_ops_t* ops; /**< Transport operations (may be replaced, see
                              lowlevel_ops_set_custom()). */
    device_t* pdev;      /**< Board driver; owned by the transport. */
};
typedef struct lowlevel_dev lowlevel_dev_t;

/** @brief Replace the operations table of a device, e.g. to interpose on
 *  ls_op for a board with non-standard bus mapping.  @p newops must outlive
 *  the device. */
void lowlevel_ops_set_custom(lldev_t obj, lowlevel_ops_t* newops);


/** @brief Prefix messages logged through USDR_LL_LOG() with the device name;
 *  useful with several devices open.  Global setting, off by default. */
void usdrlog_ll_devname_en(bool show_devname);

void usdrlog_ll_out(lldev_t dev,
                    unsigned loglevel,
                    const char* subsystem,
                    const char* function,
                    const char* file,
                    int line,
                    const char* fmt, ...)  __attribute__ ((format (printf, 7, 8)));

void usdrlog_ll_vout(lldev_t dev,
                     unsigned loglevel,
                     const char* subsystem,
                     const char* function,
                     const char* file,
                     int line,
                     const char* fmt,
                     va_list list)  __attribute__ ((format (printf, 7, 0)));

/** @brief Like USDR_LOG(), for messages that concern one device. */
#define USDR_LL_LOG(dev, system, level, ...) \
do { \
        usdrlog_ll_out(dev, (level), (system), __FUNCTION__, __FILE__, __LINE__, __VA_ARGS__); \
} while (0)

#endif
