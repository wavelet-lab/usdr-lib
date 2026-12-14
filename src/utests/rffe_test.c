// Copyright (c) 2023-2026 Wavelet Lab
// SPDX-License-Identifier: MIT

#include <check.h>
#include <stdlib.h>
#include <stdint.h>

#include "../lib/ipblks/rffe.h"

// Command register of axis_rffe_wrapper:
// [31:28] bus, [27:24] slave address, [23:16] command, [15:8] byte0, [7:0] byte1

START_TEST(test_rffe_lsop_addr) {
    unsigned addr = MAKE_LSOP_RFFE_ADDR(0x12, 0x3, 0xa, 0x1c);

    ck_assert_uint_eq(addr, 0x123a001c);
    ck_assert_uint_eq(LSOP_RFFE_INSTANCE(addr), 0x12);
    ck_assert_uint_eq(LSOP_RFFE_BUSNO(addr), 0x3);
    ck_assert_uint_eq(LSOP_RFFE_SA(addr), 0xa);
    ck_assert_uint_eq(LSOP_RFFE_ADDR(addr), 0x1c);
}
END_TEST

START_TEST(test_rffe_write) {
    unsigned cmd = 0;
    uint8_t d;

    // Register 0, bit 7 clear: Register 0 Write, 1DDDDDDD
    d = 0x3c;
    ck_assert_int_eq(rffe_make_ctrl_reg(MAKE_LSOP_RFFE_ADDR(0, 2, 0xa, 0x00), &d, 1, 0, &cmd), 0);
    ck_assert_uint_eq(cmd, 0x2abc0000);

    d = 0x00;
    ck_assert_int_eq(rffe_make_ctrl_reg(MAKE_LSOP_RFFE_ADDR(0, 0, 0xa, 0x00), &d, 1, 0, &cmd), 0);
    ck_assert_uint_eq(cmd, 0x0a800000);

    // Register 0, bit 7 set: Register Write, 010AAAAA + data
    d = 0x81;
    ck_assert_int_eq(rffe_make_ctrl_reg(MAKE_LSOP_RFFE_ADDR(0, 0, 0xa, 0x00), &d, 1, 0, &cmd), 0);
    ck_assert_uint_eq(cmd, 0x0a408100);

    d = 0x55;
    ck_assert_int_eq(rffe_make_ctrl_reg(MAKE_LSOP_RFFE_ADDR(0, 1, 0x5, 0x1f), &d, 1, 0, &cmd), 0);
    ck_assert_uint_eq(cmd, 0x155f5500);

    // Above 0x1f: Extended Register Write of one byte, 00000000 + address + data
    d = 0xa7;
    ck_assert_int_eq(rffe_make_ctrl_reg(MAKE_LSOP_RFFE_ADDR(0, 15, 0xf, 0x20), &d, 1, 0, &cmd), 0);
    ck_assert_uint_eq(cmd, 0xff0020a7);

    ck_assert_int_eq(rffe_make_ctrl_reg(MAKE_LSOP_RFFE_ADDR(0, 0, 0xa, 0xff), &d, 1, 0, &cmd), 0);
    ck_assert_uint_eq(cmd, 0x0a00ffa7);
}
END_TEST

START_TEST(test_rffe_read) {
    unsigned cmd = 0;

    // Register Read, 011AAAAA
    ck_assert_int_eq(rffe_make_ctrl_reg(MAKE_LSOP_RFFE_ADDR(0, 0, 0xa, 0x00), NULL, 0, 1, &cmd), 0);
    ck_assert_uint_eq(cmd, 0x0a600000);

    ck_assert_int_eq(rffe_make_ctrl_reg(MAKE_LSOP_RFFE_ADDR(0, 3, 0xa, 0x1d), NULL, 0, 1, &cmd), 0);
    ck_assert_uint_eq(cmd, 0x3a7d0000);

    // Extended Register Read of one byte, 00100000 + address
    ck_assert_int_eq(rffe_make_ctrl_reg(MAKE_LSOP_RFFE_ADDR(0, 0, 0xa, 0x2c), NULL, 0, 1, &cmd), 0);
    ck_assert_uint_eq(cmd, 0x0a202c00);
}
END_TEST

START_TEST(test_rffe_invalid) {
    unsigned cmd = 0;
    uint8_t d[2] = { 0, 0 };

    ck_assert_int_eq(rffe_make_ctrl_reg(MAKE_LSOP_RFFE_ADDR(0, 0, 0xa, 0x01), d, 2, 0, &cmd), -EINVAL);
    ck_assert_int_eq(rffe_make_ctrl_reg(MAKE_LSOP_RFFE_ADDR(0, 0, 0xa, 0x01), NULL, 0, 2, &cmd), -EINVAL);
    ck_assert_int_eq(rffe_make_ctrl_reg(MAKE_LSOP_RFFE_ADDR(0, 0, 0xa, 0x01), d, 1, 1, &cmd), -EINVAL);
    ck_assert_int_eq(rffe_make_ctrl_reg(MAKE_LSOP_RFFE_ADDR(0, 0, 0xa, 0x01), NULL, 0, 0, &cmd), -EINVAL);

    // Extended Register Write Long / Read Long
    ck_assert_int_eq(rffe_make_ctrl_reg(MAKE_LSOP_RFFE_ADDR(0, 0, 0xa, 0x100), d, 1, 0, &cmd), -EINVAL);
    ck_assert_int_eq(rffe_make_ctrl_reg(MAKE_LSOP_RFFE_ADDR(0, 0, 0xa, 0x100), NULL, 0, 1, &cmd), -EINVAL);
}
END_TEST

START_TEST(test_rffe_readback) {
    unsigned char v = 0;

    ck_assert_int_eq(rffe_parse_rb_reg(0x000000a5, &v), 0);
    ck_assert_uint_eq(v, 0xa5);

    ck_assert_int_eq(rffe_parse_rb_reg(0x00000000, &v), 0);
    ck_assert_uint_eq(v, 0x00);

    // Error value of the core: no slave or a parity error
    ck_assert_int_eq(rffe_parse_rb_reg(0x0000baad, &v), -EIO);
}
END_TEST

Suite * rffe_suite(void)
{
    Suite *s;
    TCase *tc_core;

    s = suite_create("Rffe");
    tc_core = tcase_create("Core");

    tcase_add_test(tc_core, test_rffe_lsop_addr);
    tcase_add_test(tc_core, test_rffe_write);
    tcase_add_test(tc_core, test_rffe_read);
    tcase_add_test(tc_core, test_rffe_invalid);
    tcase_add_test(tc_core, test_rffe_readback);
    suite_add_tcase(s, tc_core);
    return s;
}
