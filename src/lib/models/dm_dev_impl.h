// Copyright (c) 2023-2024 Wavelet Lab
// SPDX-License-Identifier: MIT

#ifndef DM_DEV_IMPL_H
#define DM_DEV_IMPL_H

/**
 * @file dm_dev_impl.h
 * @brief Definition of the device handle (library internal).
 *
 * Not part of the public API: applications treat ::pdm_dev_t as opaque.
 */

#include "dm_obj.h"
#include "dm_dev.h"

#include <usdr_port.h>
#include <usdr_logging.h>
#include <usdr_lowlevel.h>

#include "dm_debug.h"

struct dm_dev {
    lldev_t lldev;                    /**< Transport; owns the board driver
                                           (@c lldev->pdev). */
    struct usdr_debug_ctx *debug_obj; /**< Debug service or @c NULL. */

    usdr_dm_obj_t obj_head;           /**< Head of the owned-object list. */
};



#endif
