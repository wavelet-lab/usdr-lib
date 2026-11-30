// Copyright (c) 2023-2024 Wavelet Lab
// SPDX-License-Identifier: MIT

#ifndef ESPI_FLASH_H
#define ESPI_FLASH_H

#include <usdr_port.h>
#include <usdr_lowlevel.h>

enum espi_write_flags {
    ESPI_FLASH_DONT_WRITE_HEADER = 1,
    ESPI_FLASH_DONT_ERASE = 2,
};

int espi_flash_get_id(lldev_t dev, subdev_t subdev, unsigned cfg_base,
                      uint32_t *flash_id, char *outid, size_t maxstr);

int espi_flash_get_capacity(uint32_t flash_id, uint64_t *capacity);

enum espi_flash_qe_state {
    ESPI_FLASH_QE_DISABLED = 0,
    ESPI_FLASH_QE_ENABLED = 1,
    ESPI_FLASH_QE_NOT_REQUIRED = 2, // Quad I/O works without a QE bit (e.g. Micron MT25Q)
};

struct espi_flash_qe_status {
    enum espi_flash_qe_state state;
    const char* reg_name; // Register holding the QE bit (or the config register)
    uint8_t reg_cmd;      // JEDEC command used to read the register
    uint8_t reg_bit;      // QE bit position within the register
    uint32_t reg_value;   // Raw register value
};
typedef struct espi_flash_qe_status espi_flash_qe_status_t;

// Returns -ENOTSUP if the QE bit location for this flash is unknown
int espi_flash_get_qe_status(lldev_t dev, subdev_t subdev, unsigned cfg_base,
                             uint32_t flash_id, espi_flash_qe_status_t *status);

// Set or clear the QE bit (non-volatile). Other status bits are preserved.
// Returns 0 without writing if QE already matches, -ENOTSUP if the flash
// doesn't use the SR1+SR2 two-byte WRSR layout, -EIO if readback mismatches.
int espi_flash_set_qe(lldev_t dev, subdev_t subdev, unsigned cfg_base,
                      uint32_t flash_id, bool enable);

int espi_flash_read(lldev_t dev, subdev_t subdev, unsigned cfg_base, unsigned cfg_mmap_base,
                    uint32_t flash_off, uint32_t size, uint8_t* out);

int espi_flash_write(lldev_t dev, subdev_t subdev, unsigned cfg_base, unsigned cfg_mmap_base,
                     const uint8_t *in, uint32_t size, uint32_t flash_off, unsigned flags);

int espi_flash_erase(lldev_t dev, subdev_t subdev, unsigned cfg_base,
                     uint32_t size, uint32_t flash_off);

#endif
