// Copyright (c) 2023-2024 Wavelet Lab
// SPDX-License-Identifier: MIT

#ifndef DEVICE_H
#define DEVICE_H

#include <usdr_port.h>
#include <usdr_lowlevel.h>

#include "device_vfs.h"

/**
 * @file device.h
 * @brief Board driver object and registry (library internal).
 *
 * A board driver is an implementation of ::device for one hardware design
 * (uSDR = m2_lm6_1, xSDR = m2_lm7_1, dSDR = m2_dsdr, ...).  Each driver
 * registers a factory under the 16-byte board identifier the FPGA reports
 * (usdr_device_register(), called from usdr_device_init() at library load).
 * When a transport opens a device it reads the identifier and calls
 * usdr_device_create(), which runs the matching factory; the factory
 * allocates the driver structure (with ::device as its first member), fills
 * the function pointers and the parameter tree and attaches itself to the
 * transport (@c lldev->pdev).
 *
 * The public API in models/ only ever talks to a board through the function
 * pointers of ::device and through its parameter tree.
 */

/** 16-byte board identifier (a UUID) reported by the hardware. */
struct device_id {
    uint8_t d[16];
};
typedef struct device_id device_id_t;

struct device;
typedef struct device device_t;

typedef uint64_t stream_id_t;

struct stream_handle;
typedef struct stream_handle stream_handle_t;

typedef vfs_object_t *pusdr_vfs_obj_t;

struct vfs_filter_obj {
    const char* fullpath;
};
typedef struct vfs_filter_obj vfs_filter_obj_t;

struct usdr_channel_info;
typedef struct usdr_channel_info usdr_channel_info_t;

/**
 * @brief Base of every board driver.
 *
 * usdr_device_base_create() sets the VFS callbacks to the generic
 * implementation and all other pointers to @c NULL; the driver must fill in
 * at least @c initialize, @c destroy, @c create_stream, @c unregister_stream
 * and @c timer_op, since the public API calls them without a NULL check.
 */
struct device {
    lldev_t dev;              ///< Underlying lowlevel device

    vfs_object_t rootfs;      ///< Parameter tree of the board, see device_vfs.h

    /** Bring the board up.  Called by the transport once after creation with
     *  the parsed connection string (values may be NULL for bare keys). */
    int (*initialize)(device_t *udev, unsigned pcount, const char** devparam, const char** devval);
    /** Power the board down and free the driver structure. */
    void (*destroy)(device_t *udev);

    // Highlevel stream operations
    /** Create a stream, see usdr_dms_create_ex2() for the arguments.  @p sid
     *  is the endpoint path ("/ll/srx/0", "/ll/stx/0"); on success the handle
     *  is stored in @p out_handle and stays owned by the driver. */
    int (*create_stream)(device_t* dev, const char* sid, const char* dformat,
                         const usdr_channel_info_t* channels, unsigned pktsyms,
                         unsigned flags, const char* parameters, stream_handle_t** out_handle);
    /** Destroy a stream created by create_stream (calls its ops->destroy). */
    int (*unregister_stream)(device_t* dev, stream_handle_t* stream);


    // Sync / HW timer operation
    /** Arm the sample timer, see usdr_dms_sync() for the modes. */
    int (*timer_op)(device_t* dev,
                    stream_handle_t** pstreams,
                    unsigned stream_count,
                    const char* sync_op);

    // VFS filter operation
    /** Look up one parameter node by path (wildcards allowed). */
    int (*vfs_get_single_object)(device_t* dev, const char* fullpath, pusdr_vfs_obj_t* obj);
    /** List up to @p max_objects nodes matching @p filter; returns the count. */
    int (*vfs_filter)(device_t* dev, const char* filter, unsigned max_objects, vfs_filter_obj_t* objs);
};

typedef struct device device_t;
typedef device_t* pdevice_t;

/** @brief Format a board identifier as a UUID string.  Returns a pointer to
 *  a thread-local buffer that is overwritten by the next call. */
const char* usdr_device_id_to_str(device_id_t devid);

/** Factory of a board driver.  @c create must allocate the driver, attach it
 *  to @p dev (@c dev->pdev) and return 0, or return a negative errno leaving
 *  nothing attached. */
struct device_factory_ops {
    int (*create)(lldev_t dev, device_id_t devid);
};

/** @brief Initialise the common part of a driver structure and its (empty)
 *  parameter tree. */
int usdr_device_base_create(pdevice_t dev, lldev_t lldev);
/** @brief Free the parameter tree of a driver structure. */
int usdr_device_base_destroy(pdevice_t dev);


/** @brief Instantiate the board driver registered for @p devid on @p dev.
 *  @return 0, -ENOENT if no driver knows the identifier, or the factory's
 *  error. */
int usdr_device_create(lldev_t dev, device_id_t devid);
/** @brief Destroy a board driver through its @c destroy callback. */
int usdr_device_destroy(pdevice_t udev);

/** @brief Add a driver factory to the registry (at most 32 entries; not
 *  thread safe, meant to be called at load time). */
int usdr_device_register(device_id_t devid, const struct device_factory_ops* ops);

/** @brief (Re)build the registry of built-in board drivers.  Runs
 *  automatically from a constructor when the library is loaded. */
int usdr_device_init();


// VFS operation (deprecated)
typedef struct vfs_constant_i64 usdr_dev_param_constant_t;

int usdr_device_vfs_filter(pdevice_t dev, const char* filter, unsigned max_objects, vfs_filter_obj_t* objs);

int usdr_device_vfs_obj_val_get_u64(pdevice_t dev, const char* fullpath, uint64_t *ovalue);
int usdr_device_vfs_obj_val_set_by_path(pdevice_t dev, const char* fullpath, uint64_t ovalue);

struct usdr_core_info {
    const char* path;
    unsigned busno;
    unsigned core;
    unsigned base;
    int irq;
};
typedef struct usdr_core_info usdr_core_info_t;

int usdr_device_vfs_link_get_corenfo(pdevice_t dev, const char* fullpath, const char *linkpath, usdr_core_info_t *nfo);

static inline int usdr_device_vfs_obj_val_get_u32(pdevice_t dev, const char* fullpath, uint32_t *ovalue)
{
    uint64_t v;
    int res = usdr_device_vfs_obj_val_get_u64(dev, fullpath, &v);
    if (res)
        return res;

    *ovalue = v;
    return 0;
}

static inline int usdr_device_vfs_obj_val_set(pdevice_t ud, pusdr_vfs_obj_t obj, uint64_t value)
{
    return obj->ops.si64 ? obj->ops.si64(obj, value) : -ENOENT;
}

static inline int usdr_device_vfs_obj_val_get(pdevice_t ud, pusdr_vfs_obj_t obj, uint64_t *ovalue)
{
    return obj->ops.gi64 ? obj->ops.gi64(obj, ovalue) : -ENOENT;
}


// Old API
typedef int (*usdr_vfs_set_func_t)(pdevice_t ud, pusdr_vfs_obj_t obj, uint64_t value);
typedef int (*usdr_vfs_get_func_t)(pdevice_t ud, pusdr_vfs_obj_t obj, uint64_t* ovalue);

struct usdr_vfs_obj_ops {
    usdr_vfs_set_func_t val_set;
    usdr_vfs_get_func_t val_get;
};
typedef struct usdr_vfs_obj_ops usdr_vfs_obj_ops_t;

struct usdr_dev_param_func {
    const char* fullpath;
    usdr_vfs_obj_ops_t ops;
};
typedef struct usdr_dev_param_func usdr_dev_param_func_t;

int usdr_vfs_obj_param_init_array_param(pdevice_t dev,
                                        void *param,
                                        const usdr_dev_param_func_t* params,
                                        unsigned count);

static inline int usdr_vfs_obj_param_init_array(pdevice_t dev,
                                                const usdr_dev_param_func_t* params,
                                                unsigned count) {
    return usdr_vfs_obj_param_init_array_param(dev, NULL, params, count);
}

struct usdr_dev_link {
    const char* fullpath;
    const char* linkpath;
};
typedef struct usdr_dev_link usdr_dev_link_t;

int usdr_vfs_obj_link_init_array_param(pdevice_t dev,
                                       void *param,
                                       const usdr_dev_link_t* links,
                                       unsigned count);

static inline int usdr_vfs_obj_link_init_array(pdevice_t dev,
                                               const usdr_dev_link_t* links,
                                               unsigned count) {
    return usdr_vfs_obj_link_init_array_param(dev, NULL, links, count);
}

#endif
