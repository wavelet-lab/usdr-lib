// Copyright (c) 2023-2026 Wavelet Lab
//
// This work is dual-licensed under MIT and GPL 2.0.
// You can choose between one of them if you use this work.
//
// SPDX-License-Identifier: MIT OR GPL-2.0

#include "rffe.h"

int rffe_make_ctrl_reg(unsigned lsopaddr,
        const unsigned char *dd,
        unsigned memoutsz,
        unsigned meminsz,
        unsigned* ctrl_w)
{
    unsigned busno = LSOP_RFFE_BUSNO(lsopaddr);
    unsigned sa = LSOP_RFFE_SA(lsopaddr);
    unsigned addr = LSOP_RFFE_ADDR(lsopaddr);

    // Extended Register Write Long / Read Long are not in the core
    if (addr > RFFE_EXT_REG_ADDR_MAX)
        return -EINVAL;

    if (memoutsz == 1 && meminsz == 0) {
        if (addr == 0 && !(dd[0] & 0x80)) {
            // Register 0 Write carries 7 bits
            *ctrl_w = MAKE_RFFE_REG0_WR(busno, sa, dd[0]);
        } else if (addr <= RFFE_REG_ADDR_MAX) {
            *ctrl_w = MAKE_RFFE_REG_WR(busno, sa, addr, dd[0]);
        } else {
            *ctrl_w = MAKE_RFFE_EXT_REG_WR(busno, sa, addr, dd[0]);
        }
    } else if (memoutsz == 0 && meminsz == 1) {
        if (addr <= RFFE_REG_ADDR_MAX) {
            *ctrl_w = MAKE_RFFE_REG_RD(busno, sa, addr);
        } else {
            *ctrl_w = MAKE_RFFE_EXT_REG_RD(busno, sa, addr);
        }
    } else {
        return -EINVAL;
    }

    return 0;
}

int rffe_parse_rb_reg(unsigned rb,
        unsigned char* di)
{
    if (RFFE_RB_IS_ERROR(rb))
        return -EIO;

    *di = RFFE_RB_DATA(rb);
    return 0;
}
