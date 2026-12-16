// Copyright (c) 2026 Wavelet Lab
// SPDX-License-Identifier: MIT

#ifndef FAT12_H
#define FAT12_H

#include <stddef.h>
#include <stdint.h>

enum { FAT12_DIR_NAME_SIZE = 11 };

// Read a root-directory file from a complete FAT12 volume in memory.
// The returned data points into the volume when contiguous, otherwise into scratch.
int fat12_read_root_file(const uint8_t *volume, size_t volume_size,
                         const char name[FAT12_DIR_NAME_SIZE], uint8_t *scratch, size_t scratch_size,
                         const uint8_t **data, size_t *data_size);

#endif // FAT12_H
