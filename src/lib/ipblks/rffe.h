// Copyright (c) 2023-2026 Wavelet Lab
//
// This work is dual-licensed under MIT and GPL 2.0.
// You can choose between one of them if you use this work.
//
// SPDX-License-Identifier: MIT OR GPL-2.0

#ifndef RFFE_H
#define RFFE_H

// MIPI RFFE master, axis_rffe_wrapper (usdr-fpga, lib/rffe): one command
// register, a readback register at the same address and one event per read
// sequence. Shared by the host library and the PCIe kernel driver.

#if defined(__EMSCRIPTEN__) || defined(_WIN32) || defined(__APPLE__)
#include <stdint.h>
#include <errno.h>
#else
#include <linux/types.h>
#include <linux/errno.h>
#endif

// Address of a USDR_LSOP_RFFE operation:
// [8 bit instance_no][4 bit bus_no][4 bit slave address (USID)][16 bit register address]
#define MAKE_LSOP_RFFE_ADDR(i, b, sa, a)  (\
    (((i) & 0xffU) << 24) | \
    (((b) & 0xfU) << 20) | \
    (((sa) & 0xfU) << 16) | \
    (((a) & 0xffffU) << 0))

#define LSOP_RFFE_INSTANCE(ls)       (((ls) >> 24) & 0xff)
#define LSOP_RFFE_BUSNO(ls)          (((ls) >> 20) & 0xf)
#define LSOP_RFFE_SA(ls)             (((ls) >> 16) & 0xf)
#define LSOP_RFFE_ADDR(ls)           (((ls) >> 0)  & 0xffff)

// Command register: the command bits of the command frame and up to two
// frames that follow it
#define MAKE_RFFE_CMD(BUSNO, SA, CMD, BYTE0, BYTE1)  (\
    (((BUSNO) & 0xfU) << 28) | \
    (((SA) & 0xfU) << 24) | \
    (((CMD) & 0xffU) << 16) | \
    (((BYTE0) & 0xffU) << 8) | \
    (((BYTE1) & 0xffU) << 0))

// Command bits of the command sequences; BC is the byte count minus one
#define RFFE_CMD_REG0_WR(DATA)       (0x80U | ((DATA) & 0x7fU))
#define RFFE_CMD_REG_WR(ADDR)        (0x40U | ((ADDR) & 0x1fU))
#define RFFE_CMD_REG_RD(ADDR)        (0x60U | ((ADDR) & 0x1fU))
#define RFFE_CMD_EXT_REG_WR(BC)      (0x00U | ((BC) & 0xfU))
#define RFFE_CMD_EXT_REG_RD(BC)      (0x20U | ((BC) & 0xfU))

#define MAKE_RFFE_REG0_WR(BUSNO, SA, DATA) \
    MAKE_RFFE_CMD(BUSNO, SA, RFFE_CMD_REG0_WR(DATA), 0, 0)
#define MAKE_RFFE_REG_WR(BUSNO, SA, ADDR, DATA) \
    MAKE_RFFE_CMD(BUSNO, SA, RFFE_CMD_REG_WR(ADDR), DATA, 0)
#define MAKE_RFFE_REG_RD(BUSNO, SA, ADDR) \
    MAKE_RFFE_CMD(BUSNO, SA, RFFE_CMD_REG_RD(ADDR), 0, 0)
#define MAKE_RFFE_EXT_REG_WR(BUSNO, SA, ADDR, DATA) \
    MAKE_RFFE_CMD(BUSNO, SA, RFFE_CMD_EXT_REG_WR(0), ADDR, DATA)
#define MAKE_RFFE_EXT_REG_RD(BUSNO, SA, ADDR) \
    MAKE_RFFE_CMD(BUSNO, SA, RFFE_CMD_EXT_REG_RD(0), ADDR, 0)

// Last register of the Register Write / Read sequences and of the Extended ones
#define RFFE_REG_ADDR_MAX            0x1fU
#define RFFE_EXT_REG_ADDR_MAX        0xffU

// Readback register after a read of one byte: the byte in [7:0], [15:8] is
// zero. The core returns 0xbaad when the frame read had wrong parity, as on
// a bus without a slave.
#define RFFE_RB_DATA(RB)             ((RB) & 0xffU)
#define RFFE_RB_IS_ERROR(RB)         (((RB) & 0xff00U) != 0)

// Command register value of a USDR_LSOP_RFFE operation: a write of one byte
// (memoutsz == 1, meminsz == 0) or a read of one byte (memoutsz == 0,
// meminsz == 1). The instance part of the address is not used here.
int rffe_make_ctrl_reg(unsigned lsopaddr,
        const unsigned char* dd,
        unsigned memoutsz,
        unsigned meminsz,
        unsigned* ctrl_w);

// Byte read from the readback register, -EIO when the core reports an error
int rffe_parse_rb_reg(unsigned rb,
        unsigned char* di);

#endif
