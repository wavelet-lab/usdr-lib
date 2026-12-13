// Copyright (c) 2023-2024 Wavelet Lab
// SPDX-License-Identifier: MIT

#include "espi_flash.h"
#include <usdr_logging.h>
#include <stdio.h>
#include <string.h>

// Check data sanity before being written
#define DEBUG_CHECK_RAM

enum jedec_cmds {
    ESPI_CMD_QCFR_0 = 0x0B,
    ESPI_CMD_WREN = 0x06,

    ESPI_CMD_QCPP_0 = 0x02,
    ESPI_CMD_SSE = 0x20,
    ESPI_CMD_SE = 0xD8,
    ESPI_CMD_BE = 0xC7,
    ESPI_CMD_RDSR = 0x05,
    ESPI_CMD_WRSR = 0x01,
    ESPI_CMD_RDSR2 = 0x35,   // Status Register 2 / Configuration Register 1
    ESPI_CMD_RDNVCR = 0xB5,  // Micron Non-Volatile Configuration Register

    ESPI_CMD_RDID_0 = 0x9E,
    ESPI_CMD_RDID_1 = 0x9F,
};

#define MAKE_ESPI_CORE_CMD(cmd, sz, la16, lbe, ab, wb) \
    ((((uint32_t)cmd) << 24) | (((uint32_t)sz) << 16) | \
    (((la16) & 0xfff) << 4) | ((lbe & 1) << 3) | ((ab & 3) << 1) | ((wb & 1) << 0))

enum espi_core_regs {
    ESPI_STAT = 0,
    ESPI_DATA = 1,

    ESPI_CMD = 0,
    ESPI_FADDR = 1,
};

#define LOCAL_BLK_LEN 128
#define LOCAL_MEM_TOP 0
#define WATCHDOG_LIMIT 300000
#define RDSR_BUSY_BIT (1)


static int _espi_flash_wait_done(lldev_t dev, subdev_t subdev, unsigned cfg_base)
{
	unsigned limit = 0;
    uint32_t stat;
	do {
        int res = lowlevel_reg_rd32(dev, subdev, cfg_base + ESPI_STAT, &stat);
		if (res)
			return res;

		if (limit > 1000000)
			return -ETIMEDOUT;

		usleep(1);
		limit++;
    } while ((stat & 1) != 0);

	return 0;
}


static int _espi_flash_read_reg(lldev_t dev, subdev_t subdev, unsigned cfg_base,
                          uint8_t reg, uint8_t sz, uint32_t* out)
{
    int res;
    res = lowlevel_reg_wr32(dev, subdev, cfg_base + ESPI_CMD,
                            MAKE_ESPI_CORE_CMD(reg, sz, 0, 0, 0, 0));
    res = (res) ? res : _espi_flash_wait_done(dev, subdev, cfg_base);
    res = (res) ? res : lowlevel_reg_rd32(dev, subdev, cfg_base + ESPI_DATA, out);
    return res;
}


static int _espi_flash_cmd_rdsr(lldev_t dev, subdev_t subdev, unsigned cfg_base, uint8_t* out)
{
    uint32_t v;
    int res = _espi_flash_read_reg(dev, subdev, cfg_base, ESPI_CMD_RDSR, /*1*/ 4, &v);
    if (res)
        return res;

    *out = (uint8_t)v;
    return 0;
}

#define JEDEC_MACRONIX          0xC2
#define JEDEC_RENESAS           0x1F
#define JEDEC_MICRON            0x20
#define JEDEC_SPANSION          0x01
#define JEDEC_ISSI              0x9D
#define JEDEC_GIGADEVICE        0xC8
#define JEDEC_WINBOND           0xEF

#define MICRON_SERIAL_NOR       0xBA
#define MICRON_SERIAL_NOR_18    0xBB

#define ADESTO_SPI_QPI          0x42
#define RENESAS_AT25_0321C_TYPE 0x67
#define RENESAS_AT25_0641C_TYPE 0x68
#define RENESAS_AT25_1281C_TYPE 0x69
#define RENESAS_AT25_SL         0x01
#define RENESAS_AT25_QL         0x81

static int _espi_flash_is_renesas_at25(uint32_t flash_id)
{
    uint8_t type = (flash_id >> 8) & 0xff;
    uint8_t spi_type = (flash_id >> 16) & 0xff;

    return (flash_id & 0xff) == JEDEC_RENESAS &&
           type >= RENESAS_AT25_0321C_TYPE && type <= RENESAS_AT25_1281C_TYPE &&
           (spi_type == RENESAS_AT25_SL || spi_type == RENESAS_AT25_QL);
}

int espi_flash_get_capacity(uint32_t flash_id, uint64_t *capacity)
{
    uint8_t capacity_code = (flash_id >> 16) & 0xff;

    if (capacity == NULL)
        return -EINVAL;
    if (_espi_flash_is_renesas_at25(flash_id)) {
        uint8_t type = (flash_id >> 8) & 0xff;
        *capacity = (UINT64_C(4) * 1024 * 1024) << (type - RENESAS_AT25_0321C_TYPE);
        return 0;
    }
    if (capacity_code >= 64)
        return -ERANGE;

    *capacity = UINT64_C(1) << capacity_code;
    return 0;
}

static int _espi_flash_id_to_str(uint32_t flash_id,
                                 char* outid, size_t maxstr)
{
    uint8_t manufacture_id = flash_id & 0xff;
    uint8_t flash_type = ((flash_id >> 8) & 0xff);
    uint64_t capacity;
    int res = espi_flash_get_capacity(flash_id, &capacity);
    if (res) {
        snprintf(outid, maxstr, "Mfg 0x%02x Type 0x%02x invalid capacity code 0x%02x",
                 manufacture_id, flash_type, (flash_id >> 16) & 0xff);
        return res;
    }

    unsigned long long capacity_mbit =
        (unsigned long long)(capacity / 1024 / 1024 * 8);

    if (_espi_flash_is_renesas_at25(flash_id)) {
        snprintf(outid, maxstr, "Renesas AT25%cL%03llu1C %llu Mb",
                 ((flash_id >> 16) & 0xff) == RENESAS_AT25_QL ? 'Q' : 'S',
                 capacity_mbit, capacity_mbit);
    } else if ((manufacture_id == JEDEC_MICRON) && (flash_type == MICRON_SERIAL_NOR || flash_type == MICRON_SERIAL_NOR_18)) {
        snprintf(outid, maxstr, "Micron Serial NOR MT25Q %llu Mb (%s)",
                 capacity_mbit,
                 (flash_type == MICRON_SERIAL_NOR) ? "3.3V" : "1.8V");
    } else if (manufacture_id == JEDEC_MACRONIX) {
        snprintf(outid, maxstr, "Macronix MX%02x series %llu Mb",
                 flash_type, capacity_mbit);
    } else if (manufacture_id == JEDEC_RENESAS && flash_type == ADESTO_SPI_QPI) {
        snprintf(outid, maxstr, "Adesto SPI/QPI series %llu Mb", capacity_mbit);
    } else {
        snprintf(outid, maxstr, "Mfg 0x%02x Type 0x%02x %llu Mb",
                 manufacture_id, flash_type, capacity_mbit);
        return -ENODATA;
    }
    return 0;
}


// QE is bit 1 of Status Register 2 (CR1 on Spansion), read by 0x35 and
// written together with SR1 by a two-byte WRSR (0x01)
static bool _espi_flash_qe_in_sr2(uint32_t flash_id)
{
    uint8_t manufacture_id = flash_id & 0xff;
    uint8_t flash_type = ((flash_id >> 8) & 0xff);

    return manufacture_id == JEDEC_WINBOND ||
           manufacture_id == JEDEC_GIGADEVICE ||
           manufacture_id == JEDEC_SPANSION ||
           _espi_flash_is_renesas_at25(flash_id) ||
           (manufacture_id == JEDEC_RENESAS && flash_type == ADESTO_SPI_QPI);
}

#define SR2_QE_BIT 1

int espi_flash_get_qe_status(lldev_t dev, subdev_t subdev, unsigned cfg_base,
                             uint32_t flash_id, espi_flash_qe_status_t *status)
{
    uint8_t manufacture_id = flash_id & 0xff;
    uint8_t flash_type = ((flash_id >> 8) & 0xff);
    uint32_t v;
    int res;

    if (status == NULL)
        return -EINVAL;

    memset(status, 0, sizeof(*status));

    if (manufacture_id == JEDEC_MICRON &&
        (flash_type == MICRON_SERIAL_NOR || flash_type == MICRON_SERIAL_NOR_18)) {
        // MT25Q has no QE bit: quad output/IO commands are always available in
        // extended SPI mode. Report NVCR for reference (bit 3 = 0 -> QPI mode).
        res = _espi_flash_read_reg(dev, subdev, cfg_base, ESPI_CMD_RDNVCR, 4, &v);
        if (res)
            return res;

        status->state = ESPI_FLASH_QE_NOT_REQUIRED;
        status->reg_name = "NVCR";
        status->reg_cmd = ESPI_CMD_RDNVCR;
        status->reg_bit = 3;
        status->reg_value = v & 0xffff;
        return 0;
    }

    if (manufacture_id == JEDEC_MACRONIX || manufacture_id == JEDEC_ISSI) {
        // QE is bit 6 of the Status Register
        status->reg_name = "SR1";
        status->reg_cmd = ESPI_CMD_RDSR;
        status->reg_bit = 6;
    } else if (_espi_flash_qe_in_sr2(flash_id)) {
        status->reg_name = (manufacture_id == JEDEC_SPANSION) ? "CR1" : "SR2";
        status->reg_cmd = ESPI_CMD_RDSR2;
        status->reg_bit = SR2_QE_BIT;
    } else {
        return -ENOTSUP;
    }

    res = _espi_flash_read_reg(dev, subdev, cfg_base, status->reg_cmd, 4, &v);
    if (res)
        return res;

    status->reg_value = v & 0xff;
    status->state = ((status->reg_value >> status->reg_bit) & 1) ?
                        ESPI_FLASH_QE_ENABLED : ESPI_FLASH_QE_DISABLED;
    return 0;
}

int espi_flash_get_id(lldev_t dev, subdev_t subdev, unsigned cfg_base, uint32_t *flash_id, char* outid, size_t maxstr)
{
    if (flash_id == NULL || outid == NULL || maxstr == 0)
        return -EINVAL;

    outid[0] = 0;

    int res = _espi_flash_read_reg(dev, subdev, cfg_base, ESPI_CMD_RDID_1, 4, flash_id);
    if (res)
        return res;

    return _espi_flash_id_to_str(*flash_id, outid, maxstr);
}


static int _espi_flash_read_to_local(lldev_t dev, subdev_t subdev, unsigned cfg_base, uint8_t cmd, uint8_t sz, uint32_t flash_addr)
{
	int res;
    res = lowlevel_reg_wr32(dev, subdev, cfg_base + ESPI_FADDR, flash_addr);
	if (res)
		return res;

    res = lowlevel_reg_wr32(dev, subdev, cfg_base + ESPI_CMD,
                            MAKE_ESPI_CORE_CMD(cmd, sz, (LOCAL_MEM_TOP >> 4), 1, 2, 0));
	if (res)
		return res;

    res = _espi_flash_wait_done(dev, subdev, cfg_base);
	if (res)
		return res;
	return res;
}


int espi_flash_read(lldev_t dev, subdev_t subdev, unsigned cfg_base,
                    unsigned cfg_mmap_base, uint32_t flash_off, uint32_t size, uint8_t *out)
{
    int res = -EINVAL;
    uint32_t addr = flash_off;
    // The core's buffer is read in whole 32-bit words: go through a local
    // block, the caller's buffer may end before the last word does
    uint32_t blk[LOCAL_BLK_LEN / 4];
    while (size > 0) {
        uint32_t bsz = (size > LOCAL_BLK_LEN) ? LOCAL_BLK_LEN : size;
        uint32_t iosz = (((bsz + 3) / 4)) * 4;

        res = _espi_flash_read_to_local(dev, subdev, cfg_base, ESPI_CMD_QCFR_0, bsz, addr);
        USDR_LOG("FLSH", USDR_LOG_NOTE, "Flash read: addr=%u size=%d res=%d\n",
                 addr, bsz, res);
        if (res)
            return res;

        res = lowlevel_get_ops(dev)->ls_op(dev, subdev, USDR_LSOP_HWREG, cfg_mmap_base,
                                           iosz, blk, 0, NULL);
        if (res)
            return res;

        memcpy(out, blk, bsz);
        out += bsz;
        size -= bsz;
        addr += bsz;
    }

    return 0;
}


static int _espi_flash_cmd_wren(lldev_t dev, subdev_t subdev, unsigned cfg_base)
{
    return lowlevel_reg_wr32(dev, subdev, cfg_base + ESPI_CMD,
                             MAKE_ESPI_CORE_CMD(ESPI_CMD_WREN, 0, 0, 0, 0, 0));
}


static int _espi_flash_bulk_erase(lldev_t dev, subdev_t subdev, unsigned cfg_base)
{
    return lowlevel_reg_wr32(dev, subdev, cfg_base + ESPI_CMD,
                             MAKE_ESPI_CORE_CMD(ESPI_CMD_BE, 0, 0, 0, 0, 0));
}


static int _espi_flash_subsector_erase(lldev_t dev, subdev_t subdev, unsigned cfg_base, uint32_t addr)
{
    int res = lowlevel_reg_wr32(dev, subdev, cfg_base + ESPI_FADDR, addr);
    res = (res) ? res : lowlevel_reg_wr32(dev, subdev, cfg_base + ESPI_CMD,
                                          MAKE_ESPI_CORE_CMD(ESPI_CMD_SSE, 0, 0, 0, 2, 0));
    return res;
}


static int _espi_flash_sector_erase(lldev_t dev, subdev_t subdev, unsigned cfg_base, uint32_t addr)
{
    int res = lowlevel_reg_wr32(dev, subdev, cfg_base + ESPI_FADDR, addr);
    res = (res) ? res :  lowlevel_reg_wr32(dev, subdev, cfg_base + ESPI_CMD,
                                           MAKE_ESPI_CORE_CMD(ESPI_CMD_SE, 0, 0, 0, 2, 0));
    return res;
}


static int _espi_flash_wait_ready(lldev_t dev, subdev_t subdev, unsigned cfg_base)
{
	int res;
	uint8_t status;
	unsigned limit = 0;

	do {
        res = _espi_flash_cmd_rdsr(dev, subdev, cfg_base, &status);
		if (res)
			return res;

		if ((status & RDSR_BUSY_BIT) != RDSR_BUSY_BIT)
			break;

		usleep(1);
		limit++;
	} while (limit < WATCHDOG_LIMIT);

	if (limit == WATCHDOG_LIMIT)
		return -ETIMEDOUT;
	return 0;
}


static int _espi_flash_erase(lldev_t dev, subdev_t subdev, unsigned cfg_base, uint32_t addr, uint32_t size)
{
    const unsigned subsector_msk = 0x0fff; // 4KiB
    const unsigned sector_msk    = 0xffff; // 64KiB
	int res;

    if (size <= subsector_msk)
		return -EINVAL;

    // Nothing but whole subsectors can be erased: find that out before the
    // first one is gone, not at the tail
    bool full_erase = (addr == 0 && size == ~((uint32_t)0));
    if (!full_erase && (((addr & subsector_msk) != 0) || ((size & subsector_msk) != 0))) {
        return -EINVAL;
    }

	do {
		if (addr == 0 && size == ~((uint32_t)0)) {
            USDR_LOG("FLSH", USDR_LOG_NOTE, "Full flash erase!\n");
            res = _espi_flash_cmd_wren(dev, subdev, cfg_base);
			if (res)
				return res;

            res = _espi_flash_bulk_erase(dev, subdev, cfg_base);
			if (res)
				return res;

			size = 0;
        } else if (((addr & sector_msk) == 0) && (size > sector_msk)) {
            res = _espi_flash_cmd_wren(dev, subdev, cfg_base);
			if (res)
				return res;

			//Sector ERASE
            USDR_LOG("FLSH", USDR_LOG_NOTE, "Sector erase %02x\n", addr);
            res = _espi_flash_sector_erase(dev, subdev, cfg_base, addr);
			if (res)
				return res;

            addr += sector_msk + 1;
            size -= sector_msk + 1;

            usleep(10000);
        } else if (((addr & subsector_msk) == 0) && (size > subsector_msk)) {
            res = _espi_flash_cmd_wren(dev, subdev, cfg_base);
			if (res)
				return res;

			//Sub sector ERASE
            USDR_LOG("FLSH", USDR_LOG_NOTE, "SubSector erase %02x\n", addr);
            res = _espi_flash_subsector_erase(dev, subdev, cfg_base, addr);
			if (res)
				return res;

            addr += subsector_msk + 1;
            size -= subsector_msk + 1;

            usleep(1000);
		} else {
			// Granularity less than subsector
			return -EINVAL;
		}

        res = _espi_flash_wait_ready(dev, subdev, cfg_base);
		if (res)
			return res;

	} while (size != 0);

	return 0;
}


static int _espi_flash_write(lldev_t dev, subdev_t subdev, unsigned cfg_base, uint8_t cmd, uint8_t sz,
                       uint32_t flash_addr)
{
    int res = _espi_flash_cmd_wren(dev, subdev, cfg_base);
    res = (res) ? res : lowlevel_reg_wr32(dev, subdev, cfg_base + ESPI_FADDR, flash_addr);
    res = (res) ? res : lowlevel_reg_wr32(dev, subdev, cfg_base + ESPI_CMD,
                            MAKE_ESPI_CORE_CMD(cmd, sz, (LOCAL_MEM_TOP >> 4), 1, 2, 1));
	if (res)
		return res;
	usleep(1000);

    res = (res) ? res : _espi_flash_wait_done(dev, subdev, cfg_base);
    res = (res) ? res : _espi_flash_wait_ready(dev, subdev, cfg_base);
	return res;
}


int espi_flash_erase(lldev_t dev, subdev_t subdev, unsigned cfg_base,
                     uint32_t size, uint32_t flash_off)
{
   return _espi_flash_erase(dev, subdev, cfg_base, flash_off, size);
}


int espi_flash_write(lldev_t dev, subdev_t subdev, unsigned cfg_base, unsigned cfg_mmap_base,
                     const uint8_t* in, uint32_t size, uint32_t flash_off, unsigned flags)
{
    int res = -EINVAL;
    bool skip_header = (flags & ESPI_FLASH_DONT_WRITE_HEADER) == ESPI_FLASH_DONT_WRITE_HEADER;
    if (skip_header && size < 256)
        return -EINVAL;

    if ((flags & ESPI_FLASH_DONT_ERASE) != ESPI_FLASH_DONT_ERASE) {
        res = _espi_flash_erase(dev, subdev, cfg_base, flash_off, size);
        if (res)
            return res;
    }

    if (skip_header) {
        size -= 256;
        flash_off += 256;
        in += 256;
    }

    uint32_t addr = flash_off;
    // The core's buffer is written in whole 32-bit words: go through a local
    // block, the caller's data may end before the last word does
    uint32_t blk[LOCAL_BLK_LEN / 4];
    while (size > 0) {
        uint32_t bsz = (size > LOCAL_BLK_LEN) ? LOCAL_BLK_LEN : size;
        uint32_t iosz = (((bsz + 3) / 4)) * 4;

        memset(blk, 0xff, sizeof(blk));
        memcpy(blk, in, bsz);

        res = lowlevel_get_ops(dev)->ls_op(dev, subdev, USDR_LSOP_HWREG, cfg_mmap_base,
                                           0, NULL, iosz, blk);
        if (res)
            return res;
#ifdef DEBUG_CHECK_RAM
        uint32_t tmp[LOCAL_BLK_LEN / 4];
        res = lowlevel_get_ops(dev)->ls_op(dev, subdev, USDR_LSOP_HWREG, cfg_mmap_base,
                                           iosz, tmp, 0, NULL);
        if (res)
            return res;

        if (memcmp(tmp, blk, iosz) != 0) {
            // The page is not programmed with data that did not reach the core intact
            USDR_LOG("FLSH", USDR_LOG_ERROR, "Flash write: data read back from the core buffer differs, addr=%u size=%d; page not written\n",
                     addr, bsz);
            return -EIO;
        }
#endif

        res = _espi_flash_write(dev, subdev, cfg_base, ESPI_CMD_QCPP_0, bsz, addr);
        USDR_LOG("FLSH", USDR_LOG_NOTE, "Flash write: addr=%u sizez=%d res=%d\n",
                    addr, bsz, res);
		if (res)
			return res;

		in += bsz;
		size -= bsz;
		addr += bsz;
	}

	return res;
}


int espi_flash_set_qe(lldev_t dev, subdev_t subdev, unsigned cfg_base,
                      uint32_t flash_id, bool enable)
{
    uint32_t sr1, sr2, nsr1, nsr2;
    int res;

    // Only the two-byte WRSR (SR1, SR2) layout is supported: the eSPI core
    // sends extra command bytes from FADDR in pairs (ecmdsz=1 -> 2 bytes),
    // so a single-byte WRSR (Macronix/ISSI SR1 bit 6) can't be issued safely.
    if (!_espi_flash_qe_in_sr2(flash_id))
        return -ENOTSUP;

    res = _espi_flash_read_reg(dev, subdev, cfg_base, ESPI_CMD_RDSR, 4, &sr1);
    res = (res) ? res : _espi_flash_read_reg(dev, subdev, cfg_base, ESPI_CMD_RDSR2, 4, &sr2);
    if (res)
        return res;

    sr1 &= 0xff;
    sr2 &= 0xff;
    if ((((sr2 >> SR2_QE_BIT) & 1) != 0) == enable)
        return 0;

    nsr2 = enable ? (sr2 | (1u << SR2_QE_BIT)) : (sr2 & ~(1u << SR2_QE_BIT));
    USDR_LOG("FLSH", USDR_LOG_WARNING, "Writing status registers SR1=%02x SR2=%02x -> %02x\n",
             sr1, sr2, nsr2);

    // WREN makes the following WRSR non-volatile; SR1 is written back as-is
    res = _espi_flash_cmd_wren(dev, subdev, cfg_base);
    res = (res) ? res : _espi_flash_wait_done(dev, subdev, cfg_base);
    res = (res) ? res : lowlevel_reg_wr32(dev, subdev, cfg_base + ESPI_FADDR, (sr1 << 8) | nsr2);
    res = (res) ? res : lowlevel_reg_wr32(dev, subdev, cfg_base + ESPI_CMD,
                                          MAKE_ESPI_CORE_CMD(ESPI_CMD_WRSR, 0, 0, 0, 1, 1));
    res = (res) ? res : _espi_flash_wait_done(dev, subdev, cfg_base);
    res = (res) ? res : _espi_flash_wait_ready(dev, subdev, cfg_base);
    if (res)
        return res;

    res = _espi_flash_read_reg(dev, subdev, cfg_base, ESPI_CMD_RDSR, 4, &nsr1);
    res = (res) ? res : _espi_flash_read_reg(dev, subdev, cfg_base, ESPI_CMD_RDSR2, 4, &sr2);
    if (res)
        return res;

    // Write may be silently ignored, e.g. when SR1 SRP0 is set and WP# is low
    if ((sr2 & 0xff) != nsr2 || (nsr1 & 0xff) != sr1) {
        USDR_LOG("FLSH", USDR_LOG_ERROR, "Status register write not applied: SR1=%02x SR2=%02x (expected %02x %02x)\n",
                 nsr1 & 0xff, sr2 & 0xff, sr1, nsr2);
        return -EIO;
    }
    return 0;
}
