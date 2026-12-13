// Copyright (c) 2023-2026 Wavelet Lab
// SPDX-License-Identifier: MIT

// MIPI RFFE low-speed operation check against a SKY13638-700LF antenna switch:
// presence, Register 0 Write, Register Write / Read and the extended sequences.

#include <usdr_lowlevel.h>
#include <usdr_logging.h>
#include <dm_dev.h>

#include <stdio.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>

#include "../lib/models/dm_dev_impl.h"
#include "../lib/device/device.h"
#include "../lib/ipblks/gpio.h"
#include "../lib/ipblks/rffe.h"
#include "../lib/hw/sky13638/sky13638.h"

// uSDR: RFFE takes the pins over when all three functions are selected
// (RFFE_SDATA1 on GPIO1 and RFFE_SDATA3 follow)
enum {
    GPIO_RFFE_SDATA2 = GPIO10,
    GPIO_RFFE_SCLK   = GPIO11,
    GPIO_RFFE_SDATA0 = GPIO12,
};

static unsigned s_failed = 0;

static void check(const char* what, bool ok, int res, unsigned value)
{
    if (!ok)
        s_failed++;

    fprintf(stderr, "%-44s %s (res %d, value 0x%02x)\n", what, ok ? "OK" : "FAILED", res, value);
}

static int rffe_pins_enable(lldev_t dev)
{
    uint64_t gpio_base;
    int res = usdr_device_vfs_obj_val_get_u64(dev->pdev, "/ll/gpio/0/base", &gpio_base);
    if (res)
        return res;

    res = (res) ? res : gpio_config(dev, 0, gpio_base, GPIO_RFFE_SDATA2, GPIO_CFG_ALT0);
    res = (res) ? res : gpio_config(dev, 0, gpio_base, GPIO_RFFE_SCLK, GPIO_CFG_ALT0);
    res = (res) ? res : gpio_config(dev, 0, gpio_base, GPIO_RFFE_SDATA0, GPIO_CFG_ALT0);
    return res;
}

static void usage(const char* name)
{
    fprintf(stderr, "Usage: %s [-D device] [-l loglevel] [-i instance] [-b bus] [-u usid] [-a antenna] [-G]\n"
                    "  -a antenna   set this MODE_CTRL value only (enum sky13638_antenna), no other tests\n"
                    "  -G           don't switch the uSDR GPIO pins to the RFFE function\n", name);
}

int main(int argc, char** argv)
{
    const char* device_name = NULL;
    unsigned loglevel = USDR_LOG_INFO;
    unsigned instance = 0;
    unsigned bus = 0;
    unsigned usid = SKY13638_USID_DEFAULT;
    int antenna = -1;
    bool cfg_pins = true;
    pdm_dev_t dev;
    lldev_t lldev;
    unsigned ant;
    uint8_t val;
    int res, opt;

    usdrlog_setlevel(NULL, USDR_LOG_INFO);
    usdrlog_enablecolorize(NULL);

    while ((opt = getopt(argc, argv, "D:l:i:b:u:a:G")) != -1) {
        switch (opt) {
        case 'D': device_name = optarg; break;
        case 'l': loglevel = atoi(optarg); break;
        case 'i': instance = atoi(optarg); break;
        case 'b': bus = atoi(optarg); break;
        case 'u': usid = strtoul(optarg, NULL, 0); break;
        case 'a': antenna = strtoul(optarg, NULL, 0); break;
        case 'G': cfg_pins = false; break;
        default:
            usage(argv[0]);
            return 1;
        }
    }

    usdrlog_setlevel(NULL, loglevel);

    res = usdr_dmd_create_string(device_name, &dev);
    if (res) {
        fprintf(stderr, "Unable to create device: errno %d\n", res);
        return 1;
    }
    lldev = dev->lldev;

    const lsopaddr_t addr = MAKE_LSOP_RFFE_ADDR(instance, bus, usid, 0);

    if (cfg_pins) {
        res = rffe_pins_enable(lldev);
        if (res) {
            fprintf(stderr, "Unable to switch GPIO to RFFE: errno %d\n", res);
            goto dev_close;
        }
    }

    res = sky13638_check(lldev, 0, addr);
    check("Presence (PRODUCT_ID / MANUFACTURER_ID)", res == 0, res, 0);
    if (res)
        goto dev_close;

    if (antenna >= 0) {
        res = sky13638_antenna_set(lldev, 0, addr, antenna);
        res = (res) ? res : sky13638_antenna_get(lldev, 0, addr, &ant);
        check("Antenna set", res == 0 && ant == (unsigned)antenna, res, ant);
        goto dev_close;
    }

    // Register 0 Write sequence
    static const uint8_t ants[] = {
        SKY13638_ANT_TRX1, SKY13638_ANT_TRX3, SKY13638_ANT_TRX10,
        SKY13638_ANT_TRX2_TRX7, SKY13638_ANT_TRX9_TRX10, SKY13638_ANT_ISOLATION,
    };
    for (unsigned i = 0; i < SIZEOF_ARRAY(ants); i++) {
        ant = ~0u;
        res = sky13638_antenna_set(lldev, 0, addr, ants[i]);
        res = (res) ? res : sky13638_antenna_get(lldev, 0, addr, &ant);
        check("Register 0 Write, antenna", res == 0 && ant == ants[i], res, ant);
    }

    res = sky13638_antenna_set(lldev, 0, addr, SKY13638_ANT_TRX9_TRX10 + 1);
    check("Antenna out of the table is rejected", res == -EINVAL, res, 0);

    // Bit 7 set: register 0 has to go out as a Register Write sequence
    val = 0;
    res = sky13638_reg_set(lldev, 0, addr, SKY13638_MODE_CTRL, 0x80 | SKY13638_ANT_TRX5);
    res = (res) ? res : sky13638_reg_get(lldev, 0, addr, SKY13638_MODE_CTRL, &val);
    check("Register Write to register 0", res == 0 && val == (0x80 | SKY13638_ANT_TRX5), res, val);

    // Register Write / Read
    val = 0;
    res = sky13638_reg_set(lldev, 0, addr, SKY13638_PM_TRIGGER, 0x38);
    res = (res) ? res : sky13638_reg_get(lldev, 0, addr, SKY13638_PM_TRIGGER, &val);
    check("Register Write / Read, PM_TRIGGER", res == 0 && val == 0x38, res, val);

    // Extended Register Read / Write
    val = 0;
    res = sky13638_reg_get(lldev, 0, addr, SKY13638_TEST_PATT, &val);
    check("Extended Register Read, TEST_PATT", res == 0 && val == 0xd2, res, val);

    val = 0;
    res = sky13638_reg_set(lldev, 0, addr, SKY13638_BUS_LD, 0x02);
    res = (res) ? res : sky13638_reg_get(lldev, 0, addr, SKY13638_BUS_LD, &val);
    check("Extended Register Write / Read, BUS_LD", res == 0 && val == 0x02, res, val);

    // Powered reset brings the defaults back
    ant = ~0u;
    res = sky13638_reg_set(lldev, 0, addr, SKY13638_PM_TRIGGER, SKY13638_PWR_STARTUP);
    res = (res) ? res : sky13638_antenna_get(lldev, 0, addr, &ant);
    check("Powered reset, isolation", res == 0 && ant == SKY13638_ANT_ISOLATION, res, ant);

    // Nobody answers: another slave address and another bus
    res = sky13638_check(lldev, 0, MAKE_LSOP_RFFE_ADDR(instance, bus, usid ^ 1, 0));
    check("No slave at another USID", res == -ENODEV, res, 0);

    res = sky13638_check(lldev, 0, MAKE_LSOP_RFFE_ADDR(instance, bus ^ 1, usid, 0));
    check("No slave on another bus", res == -ENODEV, res, 0);

    // Bad requests
    res = sky13638_check(lldev, 0, MAKE_LSOP_RFFE_ADDR(instance + 1, bus, usid, 0));
    check("Instance out of range is rejected", res == -EINVAL, res, 0);

    uint8_t two[2] = { 0, 0 };
    res = lowlevel_ls_op(lldev, 0, USDR_LSOP_RFFE, addr | SKY13638_PM_TRIGGER, 0, NULL, 2, two);
    check("Write of two bytes is rejected", res == -EINVAL, res, 0);

    res = lowlevel_ls_op(lldev, 0, USDR_LSOP_RFFE, addr | SKY13638_PM_TRIGGER, 2, two, 0, NULL);
    check("Read of two bytes is rejected", res == -EINVAL, res, 0);

    res = lowlevel_rffe_rd8(lldev, 0, addr | 0x100, &val);
    check("Register above 0xff is rejected", res == -EINVAL, res, 0);

    // The switch still answers after the failed requests
    res = sky13638_check(lldev, 0, addr);
    check("Presence again", res == 0, res, 0);

    fprintf(stderr, "%s: %d failed\n", s_failed ? "FAILED" : "PASSED", s_failed);

dev_close:
    usdr_dmd_close(dev);
    return (res || s_failed) ? 2 : 0;
}
