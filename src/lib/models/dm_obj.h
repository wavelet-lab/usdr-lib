// Copyright (c) 2023-2024 Wavelet Lab
// SPDX-License-Identifier: MIT

#ifndef DM_OBJ_H
#define DM_OBJ_H

/**
 * @file dm_obj.h
 * @brief Intrusive list of objects owned by a device (library internal).
 *
 * An object embeds a ::usdr_dm_obj as its first member and is linked into the
 * circular list anchored at @c dm_dev::obj_head.  usdr_dmd_close() destroys
 * whatever is still on the list.  Nothing in the library registers objects at
 * the moment (streams are owned by the board drivers instead).
 */

struct usdr_dm_obj;
typedef struct usdr_dm_obj usdr_dm_obj_t;

struct usdr_dm_obj_ops {
    void (*release)(usdr_dm_obj_t* obj);
};
typedef struct usdr_dm_obj_ops usdr_dm_obj_ops_t;

struct usdr_dm_obj {
    const struct usdr_dm_obj_ops* ops;
    usdr_dm_obj_t* next;
    usdr_dm_obj_t* prev;
};

/** Initialise @p obj as a single-element list (also used for a list head,
 *  with @p ops = @c NULL). */
void usdr_dmo_init(usdr_dm_obj_t* obj, const usdr_dm_obj_ops_t* ops);
/** Unlink @p obj and call its @c release operation.  Must not be called on a
 *  list head (its @c ops is @c NULL). */
void usdr_dmo_destroy(usdr_dm_obj_t* obj);

/** Link @p o at the tail of the list anchored at @p head. */
void usdr_dmo_append(usdr_dm_obj_t* head, usdr_dm_obj_t* o);
/** Unlink @p obj from its list without releasing it. */
void usdr_dmo_unbind(usdr_dm_obj_t* obj);

#endif
