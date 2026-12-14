// Copyright (c) 2023-2026 Wavelet Lab
// SPDX-License-Identifier: MIT

#include "sky13638.h"

#include <usdr_logging.h>

enum {
    // MAN_USID
    SKY13638_MAN_ID_HI_OFF = 4,
    SKY13638_MAN_ID_HI_MSK = 0x3,

    // MODE_CTRL states above this one are not in the truth table
    SKY13638_ANT_MAX = SKY13638_ANT_TRX9_TRX10,
};

int sky13638_reg_set(lldev_t dev, subdev_t subdev, lsopaddr_t ls_op_addr,
                     uint8_t reg, uint8_t value)
{
    return lowlevel_ls_op(dev, subdev,
                          USDR_LSOP_RFFE, ls_op_addr | reg,
                          0, NULL, 1, &value);
}

int sky13638_reg_get(lldev_t dev, subdev_t subdev, lsopaddr_t ls_op_addr,
                     uint8_t reg, uint8_t* oval)
{
    return lowlevel_ls_op(dev, subdev,
                          USDR_LSOP_RFFE, ls_op_addr | reg,
                          1, oval, 0, NULL);
}

int sky13638_check(lldev_t dev, subdev_t subdev, lsopaddr_t ls_op_addr)
{
    uint8_t prod_id = 0, man_id = 0, man_usid = 0;
    unsigned manufacturer;
    int res = 0;

    res = res ? res : sky13638_reg_get(dev, subdev, ls_op_addr, SKY13638_PRODUCT_ID_REG, &prod_id);
    res = res ? res : sky13638_reg_get(dev, subdev, ls_op_addr, SKY13638_MANUFACTURER_ID_REG, &man_id);
    res = res ? res : sky13638_reg_get(dev, subdev, ls_op_addr, SKY13638_MAN_USID, &man_usid);
    if (res == -EIO) {
        // Nothing drives the bus in the read frame
        USDR_LOG("SKY1", USDR_LOG_WARNING, "SKY13638 isn't found on the RFFE bus (%08x)\n", ls_op_addr);
        return -ENODEV;
    } else if (res) {
        return res;
    }

    manufacturer = (((man_usid >> SKY13638_MAN_ID_HI_OFF) & SKY13638_MAN_ID_HI_MSK) << 8) | man_id;
    if (prod_id != SKY13638_PRODUCT_ID || manufacturer != SKY13638_MANUFACTURER_ID) {
        USDR_LOG("SKY1", USDR_LOG_WARNING, "SKY13638 isn't found: PRODUCT_ID %02x (%02x expected), MANUFACTURER_ID %03x (%03x expected)\n",
                 prod_id, SKY13638_PRODUCT_ID, manufacturer, SKY13638_MANUFACTURER_ID);
        return -ENODEV;
    }

    USDR_LOG("SKY1", USDR_LOG_INFO, "SKY13638 PRODUCT_ID %02x MANUFACTURER_ID %03x USID %x\n",
             prod_id, manufacturer, man_usid & 0xf);
    return 0;
}

int sky13638_antenna_set(lldev_t dev, subdev_t subdev, lsopaddr_t ls_op_addr,
                         unsigned antenna)
{
    if (antenna > SKY13638_ANT_MAX)
        return -EINVAL;

    // Bit 7 is clear, so this goes out as a Register 0 Write sequence
    return sky13638_reg_set(dev, subdev, ls_op_addr, SKY13638_MODE_CTRL, antenna);
}

int sky13638_antenna_get(lldev_t dev, subdev_t subdev, lsopaddr_t ls_op_addr,
                         unsigned* antenna)
{
    uint8_t mode = 0;
    int res = sky13638_reg_get(dev, subdev, ls_op_addr, SKY13638_MODE_CTRL, &mode);
    if (res)
        return res;

    *antenna = mode & 0x7f;
    return 0;
}
