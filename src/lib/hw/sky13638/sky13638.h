// Copyright (c) 2023-2026 Wavelet Lab
// SPDX-License-Identifier: MIT

#ifndef SKY13638_H
#define SKY13638_H

#include <usdr_lowlevel.h>

// SKY13638-700LF: 0.4 to 3.8 GHz SP10T antenna switch controlled over MIPI RFFE.
//
// ls_op_addr of every function is the USDR_LSOP_RFFE address of the chip with
// the register part left zero, e.g.
//   MAKE_LSOP_RFFE_ADDR(instance, bus, SKY13638_USID_DEFAULT, 0)

enum {
    SKY13638_USID_DEFAULT    = 0xA,
    SKY13638_PRODUCT_ID      = 0x0A,
    SKY13638_MANUFACTURER_ID = 0x1A5,
};

enum sky13638_regs {
    SKY13638_MODE_CTRL       = 0x00, // R/W 00h Switch state, enum sky13638_antenna
    SKY13638_PM_TRIGGER      = 0x1C, // R/W 00h Power mode and triggers
    SKY13638_PRODUCT_ID_REG  = 0x1D, // R   0Ah Product identification
    SKY13638_MANUFACTURER_ID_REG = 0x1E, // R   A5h Manufacturer identification [7:0]
    SKY13638_MAN_USID        = 0x1F, // R/W 1Ah Manufacturer identification [9:8] in [5:4], USID in [3:0]
    SKY13638_EXT_PROD_ID     = 0x20, // R   03h Extended product identification
    SKY13638_REV_ID          = 0x21, // R   00h Revision
    SKY13638_GROUP_SID       = 0x22, // R/W 00h Group slave ID in [7:4]
    SKY13638_SOFTWARE_RESET  = 0x23, // R/W 00h UDR_RST in [7]
    SKY13638_ERR_SUM         = 0x24, // R   00h Bus error flags, cleared by the read
    SKY13638_BUS_LD          = 0x2B, // R/W 00h SDATA drive strength in [1:0]
    SKY13638_TEST_PATT       = 0x2C, // R   D2h Test pattern
};

// Antenna settings: values of MODE_CTRL (Register_0 truth table). All of them
// fit the 7 bits of a Register 0 Write sequence.
enum sky13638_antenna {
    SKY13638_ANT_ISOLATION  = 0x00, // All ports isolated (default)
    SKY13638_ANT_TRX1       = 0x02,
    SKY13638_ANT_TRX2       = 0x0a,
    SKY13638_ANT_TRX3       = 0x0e,
    SKY13638_ANT_TRX4       = 0x0b,
    SKY13638_ANT_TRX5       = 0x01,
    SKY13638_ANT_TRX6       = 0x09,
    SKY13638_ANT_TRX7       = 0x06,
    SKY13638_ANT_TRX8       = 0x04,
    SKY13638_ANT_TRX9       = 0x0c,
    SKY13638_ANT_TRX10      = 0x08,

    // Two ports closed at the same time (carrier aggregation)
    SKY13638_ANT_TRX1_TRX2  = 0x10,
    SKY13638_ANT_TRX1_TRX3  = 0x11,
    SKY13638_ANT_TRX1_TRX4  = 0x12,
    SKY13638_ANT_TRX1_TRX5  = 0x13,
    SKY13638_ANT_TRX1_TRX6  = 0x14,
    SKY13638_ANT_TRX1_TRX7  = 0x15,
    SKY13638_ANT_TRX1_TRX8  = 0x16,
    SKY13638_ANT_TRX1_TRX9  = 0x17,
    SKY13638_ANT_TRX1_TRX10 = 0x18,
    SKY13638_ANT_TRX2_TRX3  = 0x19,
    SKY13638_ANT_TRX2_TRX4  = 0x1a,
    SKY13638_ANT_TRX2_TRX5  = 0x1b,
    SKY13638_ANT_TRX2_TRX6  = 0x1c,
    SKY13638_ANT_TRX2_TRX7  = 0x1d,
    SKY13638_ANT_TRX2_TRX8  = 0x1e,
    SKY13638_ANT_TRX2_TRX9  = 0x1f,
    SKY13638_ANT_TRX2_TRX10 = 0x20,
    SKY13638_ANT_TRX3_TRX4  = 0x21,
    SKY13638_ANT_TRX3_TRX5  = 0x22,
    SKY13638_ANT_TRX3_TRX6  = 0x23,
    SKY13638_ANT_TRX3_TRX7  = 0x24,
    SKY13638_ANT_TRX3_TRX8  = 0x25,
    SKY13638_ANT_TRX3_TRX9  = 0x26,
    SKY13638_ANT_TRX3_TRX10 = 0x27,
    SKY13638_ANT_TRX4_TRX5  = 0x28,
    SKY13638_ANT_TRX4_TRX6  = 0x29,
    SKY13638_ANT_TRX4_TRX7  = 0x2a,
    SKY13638_ANT_TRX4_TRX8  = 0x2b,
    SKY13638_ANT_TRX4_TRX9  = 0x2c,
    SKY13638_ANT_TRX4_TRX10 = 0x2d,
    SKY13638_ANT_TRX5_TRX6  = 0x2e,
    SKY13638_ANT_TRX5_TRX7  = 0x2f,
    SKY13638_ANT_TRX5_TRX8  = 0x30,
    SKY13638_ANT_TRX5_TRX9  = 0x31,
    SKY13638_ANT_TRX5_TRX10 = 0x32,
    SKY13638_ANT_TRX6_TRX7  = 0x33,
    SKY13638_ANT_TRX6_TRX8  = 0x34,
    SKY13638_ANT_TRX6_TRX9  = 0x35,
    SKY13638_ANT_TRX6_TRX10 = 0x36,
    SKY13638_ANT_TRX7_TRX8  = 0x37,
    SKY13638_ANT_TRX7_TRX9  = 0x38,
    SKY13638_ANT_TRX7_TRX10 = 0x39,
    SKY13638_ANT_TRX8_TRX9  = 0x3a,
    SKY13638_ANT_TRX8_TRX10 = 0x3b,
    SKY13638_ANT_TRX9_TRX10 = 0x3c,
};

// PM_TRIGGER, PWR_MODE in [7:6]
enum sky13638_pwr_mode {
    SKY13638_PWR_ACTIVE      = 0x00,
    SKY13638_PWR_STARTUP     = 0x40, // Powered reset: all registers return to defaults
    SKY13638_PWR_LOW_POWER   = 0x80,
};

int sky13638_reg_set(lldev_t dev, subdev_t subdev, lsopaddr_t ls_op_addr,
                     uint8_t reg, uint8_t value);
int sky13638_reg_get(lldev_t dev, subdev_t subdev, lsopaddr_t ls_op_addr,
                     uint8_t reg, uint8_t* oval);

// Check that the chip answers on the bus with its PRODUCT_ID and
// MANUFACTURER_ID; -ENODEV when something else or nothing does
int sky13638_check(lldev_t dev, subdev_t subdev, lsopaddr_t ls_op_addr);

// Switch state, one of enum sky13638_antenna
int sky13638_antenna_set(lldev_t dev, subdev_t subdev, lsopaddr_t ls_op_addr,
                         unsigned antenna);
int sky13638_antenna_get(lldev_t dev, subdev_t subdev, lsopaddr_t ls_op_addr,
                         unsigned* antenna);

#endif
