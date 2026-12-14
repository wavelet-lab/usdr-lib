// Copyright (c) 2023-2026 Wavelet Lab
// SPDX-License-Identifier: MIT

#ifndef PCAL6408A_H
#define PCAL6408A_H

#include <usdr_lowlevel.h>

// PCAL6408A: 8-bit I2C GPIO expander with level translation.
// I2C address 0x20 with the ADDR pin at ground, 0x21 with it at VDD(P).

enum pcal6408a_regs {
    PCAL6408A_IN       = 0x00,
    PCAL6408A_OUT      = 0x01,
    PCAL6408A_INV      = 0x02,
    PCAL6408A_CFG      = 0x03, // 0 - Output, 1 - Input/Hi-Z
    PCAL6408A_DRV0     = 0x40, // Output drive strength of P3..P0, 2 bits per pin
    PCAL6408A_DRV1     = 0x41, // Output drive strength of P7..P4, 2 bits per pin
    PCAL6408A_LATCH    = 0x42, // 1 - Input is latched until it is read
    PCAL6408A_PULL_EN  = 0x43, // 1 - Pull resistor is connected
    PCAL6408A_PULL_SEL = 0x44, // 0 - Pull-down, 1 - Pull-up
    PCAL6408A_INT_MASK = 0x45, // 1 - Interrupt is masked
    PCAL6408A_INT_STAT = 0x46,
    PCAL6408A_OUT_CFG  = 0x4F, // Bit 0: 0 - Push-pull, 1 - Open-drain
};

int pcal6408a_reg8_set(lldev_t dev, subdev_t subdev, lsopaddr_t ls_op_addr,
                       uint8_t reg, uint8_t value);
int pcal6408a_reg8_get(lldev_t dev, subdev_t subdev, lsopaddr_t ls_op_addr,
                       uint8_t reg, uint8_t* oval);

// Check that the chip answers at its address; -ENODEV when nothing does.
// The chip has no identification register.
int pcal6408a_check(lldev_t dev, subdev_t subdev, lsopaddr_t ls_op_addr);

#endif
