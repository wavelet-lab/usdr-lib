// Copyright (c) 2026 Wavelet Lab
// SPDX-License-Identifier: MIT
#include "fat12.h"

#include <errno.h>
#include <string.h>

enum {
    FAT12_BOOT_SECTOR_SIZE = 512,
    FAT12_BOOT_SIGNATURE_LOW_OFFSET = 510,
    FAT12_BOOT_SIGNATURE_HIGH_OFFSET = 511,
    FAT12_BOOT_SIGNATURE_LOW = 0x55,
    FAT12_BOOT_SIGNATURE_HIGH = 0xaa,
    FAT12_BPB_BYTES_PER_SECTOR_OFFSET = 11,
    FAT12_BPB_SECTORS_PER_CLUSTER_OFFSET = 13,
    FAT12_BPB_RESERVED_SECTORS_OFFSET = 14,
    FAT12_BPB_FAT_COUNT_OFFSET = 16,
    FAT12_BPB_ROOT_ENTRY_COUNT_OFFSET = 17,
    FAT12_BPB_TOTAL_SECTORS_16_OFFSET = 19,
    FAT12_BPB_FAT_SECTORS_OFFSET = 22,
    FAT12_BPB_TOTAL_SECTORS_32_OFFSET = 32,
    FAT12_DIR_ENTRY_SIZE = 32,
    FAT12_DIR_ATTRIBUTES_OFFSET = 11,
    FAT12_DIR_FIRST_CLUSTER_OFFSET = 26,
    FAT12_DIR_FILE_SIZE_OFFSET = 28,
    FAT12_DIR_END_MARKER = 0x00,
    FAT12_DIR_DELETED_MARKER = 0xe5,
    FAT12_DIR_VOLUME_LABEL = 0x08,
    FAT12_DIR_SUBDIRECTORY = 0x10,
    FAT12_FIRST_DATA_CLUSTER = 2,
    FAT12_MAX_DATA_CLUSTERS = 4084,
    FAT12_ENTRY_MASK = 0x0fff,
    FAT12_END_OF_CHAIN = 0x0ff8,
    FAT12_ODD_ENTRY_SHIFT = 4,
    FAT12_ENTRY_BITS = 12,
    FAT12_BYTE_BITS = 8,
};

static uint16_t le16(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << FAT12_BYTE_BITS);
}

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)le16(p) | ((uint32_t)le16(p + sizeof(uint16_t)) <<
                              (sizeof(uint16_t) * FAT12_BYTE_BITS));
}

int fat12_read_root_file(const uint8_t *v, size_t size, const char name[FAT12_DIR_NAME_SIZE],
                         uint8_t *scratch, size_t scratch_size,
                         const uint8_t **data, size_t *data_size)
{
    if (!v || !name || !scratch || !data || !data_size || size < FAT12_BOOT_SECTOR_SIZE)
        return -EINVAL;
    *data = NULL;
    *data_size = 0;

    unsigned bps = le16(v + FAT12_BPB_BYTES_PER_SECTOR_OFFSET);
    unsigned spc = v[FAT12_BPB_SECTORS_PER_CLUSTER_OFFSET];
    unsigned reserved = le16(v + FAT12_BPB_RESERVED_SECTORS_OFFSET);
    unsigned fats = v[FAT12_BPB_FAT_COUNT_OFFSET];
    unsigned entries = le16(v + FAT12_BPB_ROOT_ENTRY_COUNT_OFFSET);
    unsigned sectors = le16(v + FAT12_BPB_TOTAL_SECTORS_16_OFFSET);
    if (!sectors) sectors = le32(v + FAT12_BPB_TOTAL_SECTORS_32_OFFSET);
    unsigned fat_sectors = le16(v + FAT12_BPB_FAT_SECTORS_OFFSET);
    if (v[FAT12_BOOT_SIGNATURE_LOW_OFFSET] != FAT12_BOOT_SIGNATURE_LOW ||
        v[FAT12_BOOT_SIGNATURE_HIGH_OFFSET] != FAT12_BOOT_SIGNATURE_HIGH ||
        bps < FAT12_BOOT_SECTOR_SIZE || (bps & (bps - 1)) ||
        !spc || (spc & (spc - 1)) || !reserved || !fats || !entries ||
        !fat_sectors || !sectors || (uint64_t)sectors * bps > size)
        return -EINVAL;

    size_t fat_off = (size_t)reserved * bps;
    size_t root_off = (size_t)(reserved + fats * fat_sectors) * bps;
    size_t root_bytes = (size_t)entries * FAT12_DIR_ENTRY_SIZE;
    size_t root_sectors = (root_bytes + bps - 1) / bps;
    size_t data_off = root_off + root_sectors * bps;
    size_t volume_bytes = (size_t)sectors * bps;
    if (fat_off + (size_t)fat_sectors * bps > volume_bytes ||
        root_off + root_bytes > volume_bytes || data_off > volume_bytes)
        return -EINVAL;
    size_t cluster_size = (size_t)spc * bps;
    size_t clusters = (volume_bytes - data_off) / cluster_size;
    if (!clusters || clusters > FAT12_MAX_DATA_CLUSTERS)
        return -EINVAL;

    const uint8_t *entry = NULL;
    for (unsigned i = 0; i < entries; ++i) {
        const uint8_t *e = v + root_off + (size_t)i * FAT12_DIR_ENTRY_SIZE;
        if (e[0] == FAT12_DIR_END_MARKER) break;
        if (e[0] != FAT12_DIR_DELETED_MARKER &&
            !(e[FAT12_DIR_ATTRIBUTES_OFFSET] & (FAT12_DIR_VOLUME_LABEL | FAT12_DIR_SUBDIRECTORY)) &&
            !memcmp(e, name, FAT12_DIR_NAME_SIZE)) {
            entry = e;
            break;
        }
    }
    if (!entry) return -ENOENT;
    size_t length = le32(entry + FAT12_DIR_FILE_SIZE_OFFSET);
    if (length > scratch_size || length > volume_bytes)
        return -EFBIG;
    if (!length) {
        *data = scratch;
        return 0;
    }
    unsigned cluster = le16(entry + FAT12_DIR_FIRST_CLUSTER_OFFSET);
    size_t copied = 0;
    size_t hops = 0;
    while (copied < length) {
        if (cluster < FAT12_FIRST_DATA_CLUSTER ||
            cluster >= clusters + FAT12_FIRST_DATA_CLUSTER || ++hops > clusters)
            return -EINVAL;
        size_t offset = data_off + (size_t)(cluster - FAT12_FIRST_DATA_CLUSTER) * cluster_size;
        size_t count = length - copied < cluster_size ? length - copied : cluster_size;
        memcpy(scratch + copied, v + offset, count);
        copied += count;
        if (copied == length) break;
        size_t fat_index = (size_t)cluster * FAT12_ENTRY_BITS / FAT12_BYTE_BITS;
        if (fat_index + 1 >= (size_t)fat_sectors * bps)
            return -EINVAL;
        unsigned next = le16(v + fat_off + fat_index);
        cluster = cluster & 1 ? next >> FAT12_ODD_ENTRY_SHIFT : next & FAT12_ENTRY_MASK;
        if (cluster >= FAT12_END_OF_CHAIN) return -EINVAL;
    }
    *data = scratch;
    *data_size = length;
    return 0;
}
