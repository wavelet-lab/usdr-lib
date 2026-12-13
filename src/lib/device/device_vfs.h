// Copyright (c) 2023-2024 Wavelet Lab
// SPDX-License-Identifier: MIT

#ifndef DEVICE_VFS_H
#define DEVICE_VFS_H

/**
 * @file device_vfs.h
 * @brief Parameter tree of a device ("VFS", library internal).
 *
 * Every device owns one flat table of nodes (device::rootfs).  A node has a
 * full path such as @c "/dm/sdr/0/rx/gain", a type and a set of accessor
 * functions.  Despite the name there is no hierarchy: "folders" are only a
 * naming convention and lookups are a linear scan of the table with
 * @c fnmatch(), so a lookup path may contain wildcards and the first match in
 * registration order wins.
 *
 * Node kinds:
 * - constants (vfs_add_const_i64_vec(), vfs_add_const_str_vec()): read-only
 *   values describing the hardware, typically under @c /ll/;
 * - objects (vfs_add_obj_i64()): values backed by getter/setter callbacks of
 *   the board driver, typically under @c /dm/ and @c /debug/;
 * - links (vfs_add_obj_link()): aliases that copy the accessors of an existing
 *   node at the time the link is created.
 *
 * @warning The table is a single array that is reallocated as it grows.
 *          Pointers to nodes (and to their @c full_path) are invalidated
 *          whenever a node is added, so they must not be cached across calls
 *          that may register parameters.
 *
 * @warning Only the 64-bit integer accessors are reachable from the public
 *          API.  Nodes that need a string or an array receive a pointer cast
 *          to @c uint64_t through the integer setter; the tree has no way to
 *          check that the caller passed the right kind of value.
 */
#include <stdint.h>

/** Node types (vfs_object::type). */
enum vfs_type {
    VFST_FOLDER = 'f',  /**< The root table itself. */

    VFST_I64 = 'i',     /**< 64-bit integer value. */
    VFST_STR = 's',     /**< String value (not produced by current code). */
    VFST_ARR_I64 = 'a', /**< Array of 64-bit integers (not produced by current code). */
};

enum vfs_constants {
    VFS_MAX_PATH = 128, /**< Size of vfs_object::full_path including the NUL;
                             longer paths are silently truncated. */
};

union vfs_variant {
    int64_t i64;
    char* str;
    void* obj;
};

struct vfs_object;
typedef struct vfs_object vfs_object_t;


typedef int (*vfs_set_i64_func_t)(vfs_object_t* obj, uint64_t value);
typedef int (*vfs_get_i64_func_t)(vfs_object_t* obj, uint64_t* ovalue);

typedef int (*vfs_set_str_func_t)(vfs_object_t* obj, const char* str);
typedef int (*vfs_get_str_func_t)(vfs_object_t* obj, unsigned max_str, char* stor);

typedef int (*vfs_set_ai64_func_t)(vfs_object_t* obj, unsigned count, const uint64_t* value);
typedef int (*vfs_get_ai64_func_t)(vfs_object_t* obj, unsigned maxcnt, uint64_t* ovalue);

struct vfs_ops {
    vfs_set_i64_func_t si64;
    vfs_get_i64_func_t gi64;
    vfs_set_str_func_t sstr;
    vfs_get_str_func_t gstr;
    vfs_set_ai64_func_t sai64;
    vfs_get_ai64_func_t gai64;
};

enum vfs_flags {
    VFS_FLAG_LINK = 1,
    VFS_FLAG_HIDDEN = 2, /* skip when iterating */
};

/** One node of the parameter tree. */
struct vfs_object {
    uint8_t type;       ///< One of ::vfs_type
    uint8_t flags;      ///< Combination of ::vfs_flags
    uint16_t eparam[3]; ///< Type specific; for the root: [0] nodes used, [1] nodes allocated
    void* object;       ///< Owner context handed to the accessors (the device or a sub-driver)

    struct vfs_ops ops;      ///< Accessors; a NULL entry means "not supported"
    union vfs_variant data;  ///< Constant value, or for the root the node array

    char full_path[VFS_MAX_PATH]; ///< NUL terminated full path
};
typedef struct vfs_object vfs_object_t;

/** @brief Initialise @p o as an empty root table.  @return 0 or -ENOMEM. */
int vfs_folder_init(vfs_object_t* o, const char* path, void* user);

/**
 * @brief Find the first node whose path matches @p path (an @c fnmatch()
 *        pattern).
 * @param[out] obj  Receives a pointer into the node table; see the file
 *                  warning about its lifetime.
 * @return 0 or -ENOENT.
 */
int vfs_get_by_path(vfs_object_t* o, const char* path, vfs_object_t** obj);

/** @brief Free the node table of a root.  Does not free anything the nodes
 *  point to. */
void vfs_folder_destroy(vfs_object_t* o);

struct vfs_constant_i64 {
    const char* fullpath;
    uint64_t value;
};
typedef struct vfs_constant_i64 vfs_constant_i64_t;

/** @brief Register @p count read-only integer nodes.  Writing them returns
 *  -EPERM.  The path strings are copied. */
int vfs_add_const_i64_vec(vfs_object_t* root, const vfs_constant_i64_t* params, unsigned count);

static inline int vfs_add_const_i64(vfs_object_t* root, vfs_constant_i64_t* params) {
    return vfs_add_const_i64_vec(root, params, 1);
}

struct vfs_constant_str {
    const char* fullpath;
    const char* value;
};
typedef struct vfs_constant_str vfs_constant_str_t;

/** @brief Register @p count read-only string nodes.  The value strings are
 *  @b not copied and must outlive the device.  The integer getter returns the
 *  string pointer as a number (this is what usdr_dme_get_string() relies on). */
int vfs_add_const_str_vec(vfs_object_t* root, const vfs_constant_str_t* params, unsigned count);

static inline int vfs_add_const_str(vfs_object_t* root, vfs_constant_str_t* params) {
    return vfs_add_const_str_vec(root, params, 1);
}

/**
 * @brief Register a node backed by accessor callbacks.
 * @param obj     Context stored in vfs_object::object for the callbacks.
 * @param defval  Initial value of vfs_object::data.
 * @param fs      Setter, or @c NULL for a read-only node (writes then fail
 *                with -ENOENT).
 * @param fg      Getter, or @c NULL for a write-only node.
 */
int vfs_add_obj_i64(vfs_object_t* root, const char* fullpath, void* obj, uint64_t defval, vfs_set_i64_func_t fs, vfs_get_i64_func_t fg);

/**
 * @brief Register @p fullpath as an alias of the existing node @p link.
 *
 * The accessors and data of the target are copied at this moment; the alias
 * gets its own context @p obj.  @return -ENOENT if the target does not exist.
 */
int vfs_add_obj_link(vfs_object_t* root, const char* fullpath, void* obj, const char* link);

#endif
