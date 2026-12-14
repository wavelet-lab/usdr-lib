// Copyright (c) 2023-2026 Wavelet Lab
// SPDX-License-Identifier: MIT

#include "pcal6408a.h"
#include "def_pcal6408a.h"

#include <usdr_logging.h>

enum {
    // What the I2C core returns for a transfer nobody has acknowledged
    I2C_NO_ACK_VALUE = 0xbaadbeef,
};

int pcal6408a_reg8_set(lldev_t dev, subdev_t subdev, lsopaddr_t ls_op_addr,
                       uint8_t reg, uint8_t value)
{
    uint8_t data[2] = { reg, value };
    return lowlevel_ls_op(dev, subdev,
                          USDR_LSOP_I2C_DEV, ls_op_addr,
                          0, NULL, 2, data);
}

int pcal6408a_reg8_get(lldev_t dev, subdev_t subdev, lsopaddr_t ls_op_addr,
                       uint8_t reg, uint8_t* oval)
{
    return lowlevel_ls_op(dev, subdev,
                          USDR_LSOP_I2C_DEV, ls_op_addr,
                          1, oval, 1, &reg);
}

int pcal6408a_check(lldev_t dev, subdev_t subdev, lsopaddr_t ls_op_addr)
{
    // Bits 7..1 of the output port configuration are reserved zeros, so no
    // byte the chip sends from here can be taken for the no acknowledge value
    uint8_t reg = PCAL6408A_OUT_CFG;
    uint32_t val = 0;
    int res = lowlevel_ls_op(dev, subdev,
                             USDR_LSOP_I2C_DEV, ls_op_addr,
                             4, &val, 1, &reg);
    if (res)
        return res;

    if (val == I2C_NO_ACK_VALUE) {
        USDR_LOG("6408", USDR_LOG_NOTE, "PCAL6408A isn't found on the I2C bus (%08x)\n", ls_op_addr);
        return -ENODEV;
    }

    USDR_LOG("6408", USDR_LOG_NOTE, "PCAL6408A output port configuration %02x\n", val & 0xff);
    return 0;
}
