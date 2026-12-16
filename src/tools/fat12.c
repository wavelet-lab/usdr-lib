// Copyright (c) 2026 Wavelet Lab
// SPDX-License-Identifier: MIT
#include "fat12.h"

#include <errno.h>
#include <string.h>

static uint16_t le16(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)le16(p) | ((uint32_t)le16(p + 2) << 16);
}

int fat12_read_root_file(const uint8_t *v, size_t size, const char name[11],
                         uint8_t *scratch, size_t scratch_size,
                         const uint8_t **data, size_t *data_size)
{
    if (!v || !name || !scratch || !data || !data_size || size < 512)
        return -EINVAL;
    *data = NULL;
    *data_size = 0;

    unsigned bps = le16(v + 11), spc = v[13], reserved = le16(v + 14);
    unsigned fats = v[16], entries = le16(v + 17);
    unsigned sectors = le16(v + 19);
    if (!sectors) sectors = le32(v + 32);
    unsigned fat_sectors = le16(v + 22);
    if (v[510] != 0x55 || v[511] != 0xaa || bps < 512 || (bps & (bps - 1)) ||
        !spc || (spc & (spc - 1)) || !reserved || !fats || !entries ||
        !fat_sectors || !sectors || (uint64_t)sectors * bps > size)
        return -EINVAL;

    size_t fat_off = (size_t)reserved * bps;
    size_t root_off = (size_t)(reserved + fats * fat_sectors) * bps;
    size_t root_bytes = (size_t)entries * 32;
    size_t root_sectors = (root_bytes + bps - 1) / bps;
    size_t data_off = root_off + root_sectors * bps;
    size_t volume_bytes = (size_t)sectors * bps;
    if (fat_off + (size_t)fat_sectors * bps > volume_bytes ||
        root_off + root_bytes > volume_bytes || data_off > volume_bytes)
        return -EINVAL;
    size_t cluster_size = (size_t)spc * bps;
    size_t clusters = (volume_bytes - data_off) / cluster_size;
    if (!clusters || clusters >= 4085)
        return -EINVAL;

    const uint8_t *entry = NULL;
    for (unsigned i = 0; i < entries; ++i) {
        const uint8_t *e = v + root_off + (size_t)i * 32;
        if (e[0] == 0x00) break;
        if (e[0] != 0xe5 && !(e[11] & 0x18) && !memcmp(e, name, 11)) {
            entry = e;
            break;
        }
    }
    if (!entry) return -ENOENT;
    size_t length = le32(entry + 28);
    if (length > scratch_size || length > volume_bytes)
        return -EFBIG;
    if (!length) {
        *data = scratch;
        return 0;
    }
    unsigned cluster = le16(entry + 26);
    size_t copied = 0;
    size_t hops = 0;
    while (copied < length) {
        if (cluster < 2 || cluster >= clusters + 2 || ++hops > clusters)
            return -EINVAL;
        size_t offset = data_off + (size_t)(cluster - 2) * cluster_size;
        size_t count = length - copied < cluster_size ? length - copied : cluster_size;
        memcpy(scratch + copied, v + offset, count);
        copied += count;
        if (copied == length) break;
        size_t fat_index = cluster + cluster / 2;
        if (fat_index + 1 >= (size_t)fat_sectors * bps)
            return -EINVAL;
        unsigned next = le16(v + fat_off + fat_index);
        cluster = cluster & 1 ? next >> 4 : next & 0x0fff;
        if (cluster >= 0x0ff8) return -EINVAL;
    }
    *data = scratch;
    *data_size = length;
    return 0;
}
