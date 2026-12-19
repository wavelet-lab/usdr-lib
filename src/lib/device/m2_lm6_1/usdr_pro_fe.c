// Copyright (c) 2023-2026 Wavelet Lab
// SPDX-License-Identifier: MIT

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>

#include <usdr_port.h>
#include <usdr_lowlevel.h>
#include <usdr_logging.h>

#include "../hw/pcal6408a/pcal6408a.h"
#include "../hw/sky13638/sky13638.h"

#include "../ipblks/gpio.h"
#include "../ipblks/rffe.h"

#include "../common/parse_params.h"

#include "../device.h"
#include "../device_vfs.h"

#include "../generic_usdr/generic_regs.h"

#include "def_usdr_pro_fe_exp.h"
#include "def_usdr_pro_fe_usr.h"

#include "usdr_pro_fe.h"
#include "usdr_pro_fe_txcal.h"

// RFFE pins are alternative functions of the user GPIO. The buses are
// connected only while all three functions are selected; RFFE_SDATA1 (GPIO1)
// and RFFE_SDATA3 follow.
enum rffe_gpios {
    GPIO_RFFE_SDATA2 = GPIO10,
    GPIO_RFFE_SCLK   = GPIO11,
    GPIO_RFFE_SDATA0 = GPIO12,
};

enum {
    RFFE_INSTANCE = 0,
};

// Internal GPO of the FPGA that has the control lines of the RX step
// attenuator: its bit 7 gives the RXSW and TXSW pins to bits 0 and 1 of this
// register and takes them from IGPO_RXSW and IGPO_TXSW of the device. The pins
// are C1 (6 dB) and C2 (12 dB) of the QPC3223, high is the attenuation in
enum {
    IGPO_ATTN_CTRL = 11,
    IGPO_ATTN_CTRL_OVERRIDE = 0x80,
};

// Internal GPO of the FPGA that has the TX lines in front of the filter bank:
// its bit 7 takes three pins away from their GPIO and alternative functions
// and drives them from bits 2:0, bit 0 gpio[13] (TX_PA1_DIS), bit 1 gpio[4]
// (TX_BAND_SWITCH) and bit 2 gpled[1] (TX_SEL_PA2_DIS). The external front end
// I2C bus, which has gpled[1] as its SCL, is off meanwhile
enum {
    IGPO_TXPAFE_CTRL = 12,
    IGPO_TXPAFE_CTRL_OVERRIDE = 0x80,
};

// Internal GPO of the FPGA for a fault of the rev 0 front end, which has SCLK
// and SDATA crossed at the SKY13638 on RFFE bus 2: its bit 0 swaps the pins of
// RFFE_SCLK and RFFE_SDATA2. The other three buses have no clock meanwhile, so
// it is set only for the time of an access to that bus
enum {
    IGPO_RFFE_CTRL = 13,
    IGPO_RFFE_CTRL_SWAP_SDATA2 = 0x01,
};

// The two of these lines that are pins of the GPIO core can be read there
enum tx_gpios {
    GPIO_TX_BAND_SWITCH = GPIO4,
    GPIO_TX_PA1_DIS     = GPIO13,
};

// RFFE bus of each SKY13638
enum fe_switches {
    SW_TX_FB_OUT = 0,
    SW_TX_FB_IN  = 1,
    SW_RX_FB_OUT = 2,
    SW_RX_FB_IN  = 3,

    // The bus with SCLK and SDATA crossed on a rev 0 front end
    SW_RFFE_CROSSED = SW_RX_FB_OUT,
};

enum {
    // Pins of the expander with a switch on them. P1 and P7 stay inputs
    EXP_OUTPUTS = RX_GPIO_SEL_LNA_MSK | RX_GPIO_SEL_LF_MSK | RX_GPIO_SEL_HF_MSK | RX_GPIO_BAND2_MSK,

    // PM_TRIGGER: active mode with the three triggers disabled. A write to
    // MODE_CTRL moves the switch at once and does not wait for a trigger
    SKY13638_PM_NO_TRIGGERS = SKY13638_PWR_ACTIVE | 0x38,
};

// What an RX input sets, and whether the filter bank is in its path
struct rx_in_route {
    const char* name;
    uint8_t sel_lna;
    uint8_t sel_lf;
    uint8_t sel_hf;
    bool filter;
};
typedef struct rx_in_route rx_in_route_t;

static const rx_in_route_t s_rx_in[] = {
    [RX_ACT_IN_OPTS_LNA]     = { "LNA",     RX_GPIO_SEL_LNA_RF1_LNA, RX_GPIO_SEL_LF_RF1_HF, RX_GPIO_SEL_HF_RF3_LNA,   true },
    [RX_ACT_IN_OPTS_ATT]     = { "ATT",     RX_GPIO_SEL_LNA_RF2_ATT, RX_GPIO_SEL_LF_RF1_HF, RX_GPIO_SEL_HF_RF1_ATT,   true },
    [RX_ACT_IN_OPTS_LF]      = { "LF",      RX_GPIO_SEL_LNA_RF2_ATT, RX_GPIO_SEL_LF_RF2_LF, RX_GPIO_SEL_HF_ISOLATION, false },
    [RX_ACT_IN_OPTS_TXLB]    = { "TXLB",    RX_GPIO_SEL_LNA_RF2_ATT, RX_GPIO_SEL_LF_RF1_HF, RX_GPIO_SEL_HF_RF2_TXLB,  true },
    [RX_ACT_IN_OPTS_DISABLE] = { "DISABLE", RX_GPIO_SEL_LNA_RF2_ATT, RX_GPIO_SEL_LF_RF1_HF, RX_GPIO_SEL_HF_ISOLATION, false },
};

// Switches of an RX filter and the RFIC input it ends at
struct rx_filter_route {
    const char* name;
    uint8_t fb_in;
    uint8_t fb_out;
    uint8_t band2;
    uint8_t rfic_rx;
};
typedef struct rx_filter_route rx_filter_route_t;

// A filter in use is never AUTO: that number stands for no filter in the path
enum {
    RX_FILTER_NONE = RX_FILTER_OPTS_AUTO,
};

static const rx_filter_route_t s_rx_filter[] = {
    [RX_FILTER_NONE]            = { "NONE",       RX_FB_IN_SW_ISOLATION,         RX_FB_OUT_SW_ISOLATION,       RX_GPIO_BAND2_ISOLATION,     USDR_PRO_FE_RFIC_RX_NONE },
    [RX_FILTER_OPTS_BYPASS_LOW] = { "BYPASS_LOW", RX_FB_IN_SW_TRX2_BYPASS_LOW,   RX_FB_OUT_SW_TRX9_BYPASS_LOW, RX_GPIO_BAND2_ISOLATION,     USDR_PRO_FE_RFIC_RX_W },
    [RX_FILTER_OPTS_BYPASS_HI]  = { "BYPASS_HI",  RX_FB_IN_SW_TRX7_BYPASS_HI,    RX_FB_OUT_SW_ISOLATION,       RX_GPIO_BAND2_RF2_BYPASS_HI, USDR_PRO_FE_RFIC_RX_H },
    [RX_FILTER_OPTS_BAND1]      = { "BAND1",      RX_FB_IN_SW_TRX5_BAND1,        RX_FB_OUT_SW_TRX6_BAND1,      RX_GPIO_BAND2_ISOLATION,     USDR_PRO_FE_RFIC_RX_W },
    [RX_FILTER_OPTS_BAND2]      = { "BAND2",      RX_FB_IN_SW_TRX4_BAND2,        RX_FB_OUT_SW_TRX7_BAND2,      RX_GPIO_BAND2_ISOLATION,     USDR_PRO_FE_RFIC_RX_W },
    [RX_FILTER_OPTS_BAND3]      = { "BAND3",      RX_FB_IN_SW_TRX1_BAND3,        RX_FB_OUT_SW_TRX10_BAND3,     RX_GPIO_BAND2_ISOLATION,     USDR_PRO_FE_RFIC_RX_W },
    [RX_FILTER_OPTS_BAND4]      = { "BAND4",      RX_FB_IN_SW_TRX9_BAND4_BAND7,  RX_FB_OUT_SW_TRX3_BAND4,      RX_GPIO_BAND2_ISOLATION,     USDR_PRO_FE_RFIC_RX_W },
    [RX_FILTER_OPTS_BAND5]      = { "BAND5",      RX_FB_IN_SW_TRX3_BAND5,        RX_FB_OUT_SW_TRX8_BAND5,      RX_GPIO_BAND2_ISOLATION,     USDR_PRO_FE_RFIC_RX_W },
    [RX_FILTER_OPTS_BAND6]      = { "BAND6",      RX_FB_IN_SW_TRX10_BAND6_BAND8, RX_FB_OUT_SW_TRX1_BAND6,      RX_GPIO_BAND2_ISOLATION,     USDR_PRO_FE_RFIC_RX_W },
    [RX_FILTER_OPTS_BAND7]      = { "BAND7",      RX_FB_IN_SW_TRX9_BAND4_BAND7,  RX_FB_OUT_SW_TRX2_BAND7,      RX_GPIO_BAND2_ISOLATION,     USDR_PRO_FE_RFIC_RX_W },
    [RX_FILTER_OPTS_BAND8]      = { "BAND8",      RX_FB_IN_SW_TRX10_BAND6_BAND8, RX_FB_OUT_SW_ISOLATION,       RX_GPIO_BAND2_RF1_BAND8,     USDR_PRO_FE_RFIC_RX_H },
    [RX_FILTER_OPTS_BAND10]     = { "BAND10",     RX_FB_IN_SW_TRX6_BAND10,       RX_FB_OUT_SW_ISOLATION,       RX_GPIO_BAND2_RF3_BAND10,    USDR_PRO_FE_RFIC_RX_H },
};

struct tx_filter_route {
    const char* name;
    uint8_t fb_in;
    uint8_t fb_out;
};
typedef struct tx_filter_route tx_filter_route_t;

static const tx_filter_route_t s_tx_filter[] = {
    [TX_ACT_FILTER_OPTS_BYPASS]      = { "BYPASS",      TX_FB_IN_SW_TRX1_BYPASS,   TX_FB_OUT_SW_TRX10_BYPASS },
    [TX_ACT_FILTER_OPTS_B1_200_300]  = { "B1_200_300",  TX_FB_IN_SW_TRX7_B1,       TX_FB_OUT_SW_TRX5_B1 },
    [TX_ACT_FILTER_OPTS_B3_440_715]  = { "B3_440_715",  TX_FB_IN_SW_TRX9_B3,       TX_FB_OUT_SW_TRX2_B3 },
    [TX_ACT_FILTER_OPTS_B5_960_1428] = { "B5_960_1428", TX_FB_IN_SW_TRX8_B5,       TX_FB_OUT_SW_TRX3_B5 },
    [TX_ACT_FILTER_OPTS_Z1]          = { "Z1",          TX_FB_IN_SW_TRX3_Z1,       TX_FB_OUT_SW_TRX8_Z1 },
    [TX_ACT_FILTER_OPTS_Z2]          = { "Z2",          TX_FB_IN_SW_TRX6_Z2,       TX_FB_OUT_SW_TRX4_Z2 },
    [TX_ACT_FILTER_OPTS_Z3]          = { "Z3",          TX_FB_IN_SW_TRX2_Z3,       TX_FB_OUT_SW_TRX9_Z3 },
    [TX_ACT_FILTER_OPTS_Z4]          = { "Z4",          TX_FB_IN_SW_TRX4_Z4,       TX_FB_OUT_SW_TRX7_Z4 },
    [TX_ACT_FILTER_OPTS_Z6]          = { "Z6",          TX_FB_IN_SW_TRX10_Z6,      TX_FB_OUT_SW_TRX1_Z6 },
    [TX_ACT_FILTER_OPTS_DISABLE]     = { "DISABLE",     TX_FB_IN_SW_ISOLATION,     TX_FB_OUT_SW_ISOLATION },
    [TX_ACT_FILTER_OPTS_LOOPBACK]    = { "LOOPBACK",    TX_FB_IN_SW_TRX5_LOOPBACK, TX_FB_OUT_SW_ISOLATION },
};

static const char* s_rfic_tx_name[] = {
    [USDR_PRO_FE_RFIC_TX_LOW]  = "LOW",
    [USDR_PRO_FE_RFIC_TX_HIGH] = "HIGH",
};

static const char* s_rfic_rx_name[] = {
    [USDR_PRO_FE_RFIC_RX_W] = "W",
    [USDR_PRO_FE_RFIC_RX_H] = "H",
    [USDR_PRO_FE_RFIC_RX_L] = "L",
};

static int usdr_pro_fe_exp_reg_set(pdevice_t ud, pusdr_vfs_obj_t obj, uint64_t value);
static int usdr_pro_fe_exp_reg_get(pdevice_t ud, pusdr_vfs_obj_t obj, uint64_t* ovalue);
static int usdr_pro_fe_usr_reg_set(pdevice_t ud, pusdr_vfs_obj_t obj, uint64_t value);
static int usdr_pro_fe_usr_reg_get(pdevice_t ud, pusdr_vfs_obj_t obj, uint64_t* ovalue);

static const usdr_dev_param_func_t s_fe_parameters[] = {
    { "/debug/hw/usdr_pro_fe_exp/0/reg", { usdr_pro_fe_exp_reg_set, usdr_pro_fe_exp_reg_get }},
    { "/debug/hw/usdr_pro_fe_usr/0/reg", { usdr_pro_fe_usr_reg_set, usdr_pro_fe_usr_reg_get }},
};

static int dev_gpo_set(lldev_t dev, unsigned bank, unsigned data)
{
    return lowlevel_reg_wr32(dev, 0, 0, ((bank & 0x7f) << 24) | (data & 0xff));
}

static lsopaddr_t _fe_sw_addr(unsigned bus)
{
    return MAKE_LSOP_RFFE_ADDR(RFFE_INSTANCE, bus, SKY13638_USID_DEFAULT, 0);
}

static bool _fe_rffe_crossed(const usdr_pro_fe_t* fe, unsigned bus)
{
    return fe->rffe_bus2_crossed && bus == SW_RFFE_CROSSED;
}

// A write returns before its sequence is on the bus and a read does not, and the
// core runs them in order: after a read of anything every sequence before it is over.
// No answer to the read is as good
static int _fe_rffe_sync(usdr_pro_fe_t* fe, unsigned bus)
{
    uint8_t dummy = 0;
    int res = sky13638_reg_get(fe->dev, fe->subdev, _fe_sw_addr(bus), SKY13638_PRODUCT_ID_REG, &dummy);
    return (res == -EIO) ? 0 : res;
}

// Every access to a SKY13638 is between _fe_rffe_begin() and _fe_rffe_end(). They
// do something only for the crossed bus of a rev 0 front end: the pins are swapped
// for the time of the access. A write still on its way to another bus would lose
// its clock, so it is waited for first
static int _fe_rffe_begin(usdr_pro_fe_t* fe, unsigned bus)
{
    int res;
    if (!_fe_rffe_crossed(fe, bus))
        return 0;

    res = _fe_rffe_sync(fe, SW_TX_FB_OUT);
    return res ? res : dev_gpo_set(fe->dev, IGPO_RFFE_CTRL, IGPO_RFFE_CTRL_SWAP_SDATA2);
}

// res is the result of the access and of _fe_rffe_begin(), the first error is
// returned. After a write (wrote) the pins go back only when it is over
static int _fe_rffe_end(usdr_pro_fe_t* fe, unsigned bus, bool wrote, int res)
{
    int r;
    if (!_fe_rffe_crossed(fe, bus))
        return res;

    if (wrote) {
        r = _fe_rffe_sync(fe, bus);
        res = res ? res : r;
    }

    r = dev_gpo_set(fe->dev, IGPO_RFFE_CTRL, 0);
    return res ? res : r;
}

static int _fe_rffe_pins(usdr_pro_fe_t* fe, bool rffe)
{
    unsigned cfg = rffe ? GPIO_CFG_ALT0 : GPIO_CFG_IN;
    int res = 0;

    res = (res) ? res : gpio_config(fe->dev, fe->subdev, M2PCI_REG_GPIO_S, GPIO_RFFE_SDATA2, cfg);
    res = (res) ? res : gpio_config(fe->dev, fe->subdev, M2PCI_REG_GPIO_S, GPIO_RFFE_SDATA0, cfg);
    res = (res) ? res : gpio_config(fe->dev, fe->subdev, M2PCI_REG_GPIO_S, GPIO_RFFE_SCLK, cfg);
    return res;
}

static int _fe_gpio_set(usdr_pro_fe_t* fe, unsigned value)
{
    int res = pcal6408a_reg8_set(fe->dev, fe->subdev, fe->i2c_exp, PCAL6408A_OUT, value);
    if (res)
        return res;

    fe->gpio = value;
    return 0;
}

// Control lines of the RX step attenuator, value as in RX_ATTN
static int _fe_rx_attn_set(usdr_pro_fe_t* fe, unsigned value)
{
    int res = dev_gpo_set(fe->dev, IGPO_ATTN_CTRL, IGPO_ATTN_CTRL_OVERRIDE | value);
    if (res)
        return res;

    fe->rx_attn = value;
    return 0;
}

// TX lines of the FPGA, value as in TX_GPIO, which has the bits of IGPO_TXPAFE_CTRL
static int _fe_tx_gpio_set(usdr_pro_fe_t* fe, unsigned value)
{
    int res = dev_gpo_set(fe->dev, IGPO_TXPAFE_CTRL, IGPO_TXPAFE_CTRL_OVERRIDE | value);
    if (res)
        return res;

    fe->tx_gpio = value;
    return 0;
}

// The register is write only. The two lines on pins of the GPIO core are read from the pins
static int _fe_tx_gpio_get(usdr_pro_fe_t* fe, unsigned* value)
{
    unsigned pins = 0;
    unsigned out = fe->tx_gpio;
    int res = gpio_in(fe->dev, fe->subdev, M2PCI_REG_GPIO_S, &pins);
    if (res)
        return res;

    SET_USDR_PRO_FE_EXP_TX_GPIO_BAND_SWITCH(out, (pins >> GPIO_TX_BAND_SWITCH) & 1);
    SET_USDR_PRO_FE_EXP_TX_GPIO_PA1_DIS(out, (pins >> GPIO_TX_PA1_DIS) & 1);
    *value = out;
    return 0;
}

static int _fe_sw_set(usdr_pro_fe_t* fe, unsigned bus, unsigned value)
{
    int res;
    if (!fe->rffe)
        return -ENODEV;

    res = _fe_rffe_begin(fe, bus);
    res = res ? res : sky13638_antenna_set(fe->dev, fe->subdev, _fe_sw_addr(bus), value);
    res = _fe_rffe_end(fe, bus, true, res);
    if (res)
        return res;

    fe->sw[bus] = value;
    return 0;
}

// The filter an AUTO selection takes: the first entry with the frequency below its limit
struct fe_auto_filter {
    uint16_t below_mhz;
    uint8_t filter;
};
typedef struct fe_auto_filter fe_auto_filter_t;

// RX, as measured on one rev. 3 board, 230 to 3850 MHz: at every frequency the
// filter with the highest level, but for BAND5. That one is 2 to 4 dB under
// BAND3 and BAND6 over its pass band and is taken there for its rejection:
// 40 dB from 660 MHz down and from 1420 MHz up, where BAND3 has 20 dB at 400
// and at 1225 MHz. BAND4 is under BAND3 everywhere and is not in the table.
// BAND6 keeps 1490 to 1560 MHz, where BAND7 is 0.1 dB above it. Between 2240
// and 2720 MHz the filters lose 3 to 6 dB against the bypass, which is the one
// to select for sensitivity there
static const fe_auto_filter_t s_rx_filter_auto[] = {
    {    300, RX_FILTER_OPTS_BAND1 },
    {    535, RX_FILTER_OPTS_BAND2 },
    {    825, RX_FILTER_OPTS_BAND3 },
    {   1225, RX_FILTER_OPTS_BAND5 },
    {   1765, RX_FILTER_OPTS_BAND6 },
    {   2565, RX_FILTER_OPTS_BAND7 },
    {   3070, RX_FILTER_OPTS_BAND8 },
    { 0xffff, RX_FILTER_OPTS_BAND10 },
};

// TX: the filter that passes the frequency and takes the most of its 2nd and
// 3rd harmonic, as measured on the same board, 240 to 3800 MHz. B1_200_300 is
// not in it: its path passes nothing on that board. No filter takes the 2nd
// harmonic below 290 MHz.
// From 490 to 565 MHz Z1 and not B3_440_715: the harmonics measured at the TX
// port there (usdr_pro_fe_tx_data/harm_sweep.jsonl) are led by the 3rd, which
// Z1 takes below -85 dBc and B3 only to -54..-62 dBc; the 2nd, that Z1 passes,
// stays at -65 dBc. With PA2 on the 2nd leads, at -60 dBc with Z1 against
// -66 dBc with B3 at 455 and 630 MHz: Z1 has the better of the two worst
// cases, -60 against -54 dBc, for 0.7 dB less output than B3 at 505..530 MHz.
// Z1 loses 2.2 dB at 1130 MHz, B5_960_1428 0.6 dB and still takes 25 dB of the 2nd
static const fe_auto_filter_t s_tx_filter_auto[] = {
    {    490, TX_FILTER_OPTS_Z6 },
    {   1120, TX_FILTER_OPTS_Z1 },
    {   1440, TX_FILTER_OPTS_B5_960_1428 },
    {   2260, TX_FILTER_OPTS_Z2 },
    {   3610, TX_FILTER_OPTS_Z3 },
    { 0xffff, TX_FILTER_OPTS_Z4 },
};

enum {
    // Below it an AUTO input with an AUTO filter is left to the device, which takes the up-converter
    RX_AUTO_FILTER_FREQ_MIN = 230000000,

    // Where BAND3 is missed on a front end that has it not working: BAND2 has lost 3 dB at the first
    // of them and no other filter passes below the second, so the bypass is taken in between
    RX_BAND3_GAP_FIRST_MHZ = 570,
    RX_BAND3_GAP_END_MHZ   = 800,
};

static unsigned _fe_auto_filter(const fe_auto_filter_t* table, unsigned count, uint64_t freq)
{
    uint64_t mhz = freq / 1000000;
    for (unsigned i = 0; i + 1 < count; i++) {
        if (mhz < table[i].below_mhz)
            return table[i].filter;
    }
    return table[count - 1].filter;
}

// The RX filter AUTO takes for freq
static unsigned _fe_rx_filter_auto(const usdr_pro_fe_t* fe, uint64_t freq)
{
    uint64_t mhz = freq / 1000000;
    unsigned filter = _fe_auto_filter(s_rx_filter_auto, SIZEOF_ARRAY(s_rx_filter_auto), freq);

    if (fe->rx_band3_bypass && filter == RX_FILTER_OPTS_BAND3) {
        // Its neighbours in the table as far as they go, the bypass in between
        filter = (mhz < RX_BAND3_GAP_FIRST_MHZ) ? RX_FILTER_OPTS_BAND2 :
                 (mhz < RX_BAND3_GAP_END_MHZ) ? RX_FILTER_OPTS_BYPASS_LOW : RX_FILTER_OPTS_BAND5;
    }
    return filter;
}

unsigned usdr_pro_fe_rfic_rx_needed(const usdr_pro_fe_t* fe)
{
    switch (fe->rx_in) {
    case RX_IN_OPTS_LF: return USDR_PRO_FE_RFIC_RX_L;
    case RX_IN_OPTS_DISABLE: return USDR_PRO_FE_RFIC_RX_NONE;
    }

    if (fe->rx_filter != RX_FILTER_OPTS_AUTO)
        return s_rx_filter[fe->rx_filter].rfic_rx;
    if (fe->rx_freq == 0 || (fe->rx_in == RX_IN_OPTS_AUTO && fe->rx_freq < RX_AUTO_FILTER_FREQ_MIN))
        return USDR_PRO_FE_RFIC_RX_NONE;

    return s_rx_filter[_fe_rx_filter_auto(fe, fe->rx_freq)].rfic_rx;
}

// The paths in use out of what is selected and of the input the RFIC receives on
static void _fe_resolve(usdr_pro_fe_t* fe)
{
    // The selections and the paths in use have the same numbers
    CHECK_CONSTANT_EQ(RX_IN_OPTS_LNA, RX_ACT_IN_OPTS_LNA);
    CHECK_CONSTANT_EQ(RX_IN_OPTS_DISABLE, RX_ACT_IN_OPTS_DISABLE);
    CHECK_CONSTANT_EQ(TX_FILTER_OPTS_BYPASS, TX_ACT_FILTER_OPTS_BYPASS);
    CHECK_CONSTANT_EQ(TX_FILTER_OPTS_DISABLE, TX_ACT_FILTER_OPTS_DISABLE);
    CHECK_CONSTANT_EQ(TX_FILTER_OPTS_Z6, TX_ACT_FILTER_OPTS_Z6);
    CHECK_CONSTANT_EQ(RFIC_RX_OPTS_W, USDR_PRO_FE_RFIC_RX_W);
    CHECK_CONSTANT_EQ(RFIC_RX_OPTS_H, USDR_PRO_FE_RFIC_RX_H);
    CHECK_CONSTANT_EQ(RFIC_RX_OPTS_L, USDR_PRO_FE_RFIC_RX_L);
    CHECK_CONSTANT_EQ(RFIC_TX_OPTS_LOW, USDR_PRO_FE_RFIC_TX_LOW);
    CHECK_CONSTANT_EQ(RFIC_TX_OPTS_HIGH, USDR_PRO_FE_RFIC_TX_HIGH);

    unsigned in = fe->rx_in;
    unsigned filter = fe->rx_filter;
    unsigned tx_filter = fe->tx_filter;
    unsigned attn = fe->rx_attn_sel;
    unsigned ends;

    if (in == RX_IN_OPTS_AUTO) {
        // The up-converter for the RFIC's low band input; else the LNA, or what the RX auto gain takes
        bool gain_att = fe->rx_gain_active && fe->rx_gain_in == USDR_PRO_FE_RX_GAIN_ATT;
        in = (fe->rfic_rx == USDR_PRO_FE_RFIC_RX_L) ? RX_ACT_IN_OPTS_LF : gain_att ? RX_ACT_IN_OPTS_ATT : RX_ACT_IN_OPTS_LNA;
        if (fe->rx_gain_active) {
            attn = fe->rx_gain_attn;
        }
    }

    if (!s_rx_in[in].filter) {
        filter = RX_FILTER_NONE;
    } else if (filter == RX_FILTER_OPTS_AUTO) {
        // The filter for the frequency, when it ends at the RFIC input in use; the bypass that ends there otherwise
        unsigned byfreq = fe->rx_freq ? _fe_rx_filter_auto(fe, fe->rx_freq) : RX_FILTER_NONE;
        filter = (s_rx_filter[byfreq].rfic_rx == fe->rfic_rx) ? byfreq :
                 (fe->rfic_rx == USDR_PRO_FE_RFIC_RX_H) ? RX_FILTER_OPTS_BYPASS_HI : RX_FILTER_OPTS_BYPASS_LOW;
    }

    if (tx_filter == TX_FILTER_OPTS_AUTO) {
        tx_filter = fe->tx_freq ? _fe_auto_filter(s_tx_filter_auto, SIZEOF_ARRAY(s_tx_filter_auto), fe->tx_freq) : TX_FILTER_OPTS_BYPASS;
    }

    ends = (in == RX_ACT_IN_OPTS_LF) ? USDR_PRO_FE_RFIC_RX_L : s_rx_filter[filter].rfic_rx;

    fe->rx_act_in = in;
    fe->rx_act_attn = attn;
    fe->rx_act_filter = filter;
    fe->rx_mismatch = (ends != USDR_PRO_FE_RFIC_RX_NONE) && (ends != fe->rfic_rx);
    fe->tx_act_filter = (in == RX_ACT_IN_OPTS_TXLB) ? TX_ACT_FILTER_OPTS_LOOPBACK : tx_filter;

    // No PA works into a filter bank that is closed
    fe->tx_act_pa1 = (fe->tx_act_filter != TX_ACT_FILTER_OPTS_DISABLE) && (fe->rfic_tx == USDR_PRO_FE_RFIC_TX_HIGH);
    fe->tx_act_pa2 = (fe->tx_act_filter != TX_ACT_FILTER_OPTS_DISABLE) && (fe->tx_pa2 == TX_PA2_OPTS_ON);
}

// Set the switches of the paths in use. Only what differs from what the chips
// hold is written, everything with force
static int _fe_apply(usdr_pro_fe_t* fe, bool force)
{
    const rx_in_route_t* in = &s_rx_in[fe->rx_act_in];
    const rx_filter_route_t* rxf = &s_rx_filter[fe->rx_act_filter];
    const tx_filter_route_t* txf = &s_tx_filter[fe->tx_act_filter];
    unsigned gpio = 0;
    unsigned tx_gpio = 0;
    unsigned rx_attn = 0;
    uint8_t sw[USDR_PRO_FE_SWITCHES];
    bool attn_in_path = (fe->rx_act_in == RX_ACT_IN_OPTS_ATT || fe->rx_act_in == RX_ACT_IN_OPTS_LF);
    char attn[16] = "";
    int res = 0;

    SET_USDR_PRO_FE_EXP_RX_GPIO_SEL_LNA(gpio, in->sel_lna);
    SET_USDR_PRO_FE_EXP_RX_GPIO_SEL_LF(gpio, in->sel_lf);
    SET_USDR_PRO_FE_EXP_RX_GPIO_SEL_HF(gpio, in->sel_hf);
    SET_USDR_PRO_FE_EXP_RX_GPIO_BAND2(gpio, rxf->band2);

    // The attenuation is 6 dB times its number: bit 0 is C1 and bit 1 is C2
    SET_USDR_PRO_FE_EXP_RX_ATTN_C1(rx_attn, (fe->rx_act_attn >> 0) & 1);
    SET_USDR_PRO_FE_EXP_RX_ATTN_C2(rx_attn, (fe->rx_act_attn >> 1) & 1);
    if (attn_in_path) {
        snprintf(attn, sizeof(attn), " %d dB", 6 * fe->rx_act_attn);
    }

    sw[SW_RX_FB_IN] = rxf->fb_in;
    sw[SW_RX_FB_OUT] = rxf->fb_out;
    sw[SW_TX_FB_IN] = txf->fb_in;
    sw[SW_TX_FB_OUT] = txf->fb_out;

    // One of the two outputs of the band switch goes through PA2. The band in
    // use takes it when PA2 is in the path and the straight one otherwise
    SET_USDR_PRO_FE_EXP_TX_GPIO_BAND_SWITCH(tx_gpio, ((fe->rfic_tx == USDR_PRO_FE_RFIC_TX_HIGH) != fe->tx_act_pa2) ?
                                                     TX_GPIO_BAND_SWITCH_HIGH_DIRECT_LOW_PA2 : TX_GPIO_BAND_SWITCH_LOW_DIRECT_HIGH_PA2);
    SET_USDR_PRO_FE_EXP_TX_GPIO_PA1_DIS(tx_gpio, fe->tx_act_pa1 ? TX_GPIO_PA1_DIS_ENABLE : TX_GPIO_PA1_DIS_DISABLE);
    SET_USDR_PRO_FE_EXP_TX_GPIO_SEL_PA2_DIS(tx_gpio, fe->tx_act_pa2 ? TX_GPIO_SEL_PA2_DIS_PA2 : TX_GPIO_SEL_PA2_DIS_DIRECT);

    USDR_LOG("PRFE", USDR_LOG_INFO, "RX %s%s / %s to RFIC %s%s, TX from RFIC %s%s%s / %s\n",
             in->name, attn, rxf->name, s_rfic_rx_name[fe->rfic_rx],
             fe->rx_mismatch ? " (the path does not end there)" : "",
             s_rfic_tx_name[fe->rfic_tx], fe->tx_act_pa1 ? " + PA1" : "", fe->tx_act_pa2 ? " + PA2" : "", txf->name);

    if (force || gpio != fe->gpio) {
        res = res ? res : _fe_gpio_set(fe, gpio);
    }

    if (force || rx_attn != fe->rx_attn) {
        res = res ? res : _fe_rx_attn_set(fe, rx_attn);
    }

    if (force || tx_gpio != fe->tx_gpio) {
        res = res ? res : _fe_tx_gpio_set(fe, tx_gpio);
    }

    for (unsigned bus = 0; fe->rffe && bus < USDR_PRO_FE_SWITCHES; bus++) {
        if (force || sw[bus] != fe->sw[bus]) {
            res = res ? res : _fe_sw_set(fe, bus, sw[bus]);
        }
    }

    return res;
}

int usdr_pro_fe_rfic_rx_set(usdr_pro_fe_t* fe, unsigned rfic_rx)
{
    if (rfic_rx > USDR_PRO_FE_RFIC_RX_L)
        return -EINVAL;

    fe->rfic_rx = rfic_rx;
    _fe_resolve(fe);

    if (fe->rx_mismatch) {
        USDR_LOG("PRFE", USDR_LOG_WARNING, "RX path %s / %s does not end at the RFIC input %s\n",
                 s_rx_in[fe->rx_act_in].name, s_rx_filter[fe->rx_act_filter].name, s_rfic_rx_name[rfic_rx]);
    }

    return _fe_apply(fe, false);
}

int usdr_pro_fe_rfic_tx_set(usdr_pro_fe_t* fe, unsigned rfic_tx)
{
    if (rfic_tx > USDR_PRO_FE_RFIC_TX_HIGH)
        return -EINVAL;

    fe->rfic_tx = rfic_tx;
    _fe_resolve(fe);
    return _fe_apply(fe, false);
}

int usdr_pro_fe_rx_freq_set(usdr_pro_fe_t* fe, uint64_t freq)
{
    fe->rx_freq = freq;
    if (fe->rx_filter != RX_FILTER_OPTS_AUTO)
        return 0;

    _fe_resolve(fe);
    return _fe_apply(fe, false);
}

int usdr_pro_fe_cal_txlb_set(usdr_pro_fe_t* fe, bool on, uint64_t freq, unsigned* rfic_rx)
{
    if (on) {
        if (fe->cal_txlb)
            return -EBUSY;

        fe->cal_saved_rx_in = fe->rx_in;
        fe->cal_saved_rx_filter = fe->rx_filter;
        fe->cal_saved_rfic_rx = fe->rfic_rx;
        fe->cal_txlb = true;

        // An explicit filter: AUTO would follow the RX frequency, not the TX one
        fe->rx_in = RX_IN_OPTS_TXLB;
        fe->rx_filter = _fe_rx_filter_auto(fe, freq);
        fe->rfic_rx = s_rx_filter[fe->rx_filter].rfic_rx;
        if (rfic_rx) {
            *rfic_rx = fe->rfic_rx;
        }
    } else {
        if (!fe->cal_txlb)
            return -EINVAL;

        fe->rx_in = fe->cal_saved_rx_in;
        fe->rx_filter = fe->cal_saved_rx_filter;
        fe->rfic_rx = fe->cal_saved_rfic_rx;
        fe->cal_txlb = false;
        if (rfic_rx) {
            *rfic_rx = fe->rfic_rx;
        }
    }

    _fe_resolve(fe);
    return _fe_apply(fe, false);
}

int usdr_pro_fe_tx_freq_set(usdr_pro_fe_t* fe, uint64_t freq)
{
    fe->tx_freq = freq;
    if (fe->tx_filter != TX_FILTER_OPTS_AUTO)
        return 0;

    _fe_resolve(fe);
    return _fe_apply(fe, false);
}

// Supply power the TX gain of the RFIC takes over its gain 0, mW, linear in
// between; and what the second PA takes
static const struct {
    uint8_t gain;
    uint16_t mw;
} s_tx_gain_mw[] = {
    { 0, 0 }, { 5, 100 }, { 10, 100 }, { 15, 200 }, { 17, 300 }, { 20, 400 }, { 22, 500 }, { 25, 800 },
};

enum {
    TX_PA2_MW = 400,
    TX_LEVEL_TOLERANCE = 5, // 0.1 dB: a setting this close to the wanted level reaches it
};

static unsigned _fe_tx_gain_mw(unsigned gain)
{
    for (unsigned i = 1; i < SIZEOF_ARRAY(s_tx_gain_mw); i++) {
        if (gain <= s_tx_gain_mw[i].gain) {
            unsigned g0 = s_tx_gain_mw[i - 1].gain, g1 = s_tx_gain_mw[i].gain;
            unsigned m0 = s_tx_gain_mw[i - 1].mw, m1 = s_tx_gain_mw[i].mw;
            return m0 + (m1 - m0) * (gain - g0) / (g1 - g0);
        }
    }
    return s_tx_gain_mw[SIZEOF_ARRAY(s_tx_gain_mw) - 1].mw;
}

// Calibration point at or below freq and how far freq is on the way to the next one, of 256.
// Frequencies outside the calibration take its first and last point
static void _fe_txcal_pos(uint64_t freq, unsigned* idx, unsigned* frac)
{
    uint64_t khz = freq / 1000;

    if (khz <= TXCAL_FREQ_FIRST_KHZ) {
        *idx = 0;
        *frac = 0;
    } else if (khz < TXCAL_FREQ_GRID_KHZ) {
        *idx = 0;
        *frac = (khz - TXCAL_FREQ_FIRST_KHZ) * 256 / (TXCAL_FREQ_GRID_KHZ - TXCAL_FREQ_FIRST_KHZ);
    } else {
        uint64_t off = khz - TXCAL_FREQ_GRID_KHZ;
        uint64_t n = 1 + off / TXCAL_FREQ_STEP_KHZ;
        if (n >= TXCAL_POINTS - 1) {
            *idx = TXCAL_POINTS - 2;
            *frac = 256;
        } else {
            *idx = n;
            *frac = (off % TXCAL_FREQ_STEP_KHZ) * 256 / TXCAL_FREQ_STEP_KHZ;
        }
    }
}

static int _fe_txcal_lerp(int a, int b, unsigned frac)
{
    int v = a * (int)(256 - frac) + b * (int)frac;
    return (v >= 0 ? v + 128 : v - 128) / 256;
}

// The closest setting to level (0.1 dBm; over the lowest level when over_min) and the cheapest of the ones that reach it
static int _fe_tx_plan(const usdr_pro_fe_t* fe, uint64_t freq, int level, bool over_min, unsigned rfic_gain_max,
                       usdr_pro_fe_tx_plan_t* plan)
{
    CHECK_CONSTANT_EQ(TX_FILTER_OPTS_BYPASS, 0);
    CHECK_CONSTANT_EQ(TX_FILTER_OPTS_B3_440_715, 2);
    CHECK_CONSTANT_EQ(TX_FILTER_OPTS_Z6, TXCAL_FILTERS - 1);
    CHECK_CONSTANT_EQ(USDR_PRO_FE_RFIC_TX_GAIN_MAX, TXCAL_GAINS - 1);

    unsigned idx, frac;
    unsigned filter = fe->tx_act_filter;
    unsigned best_miss = 0, best_mw = 0;
    int loss = 0;

    if (fe->rfic_tx > USDR_PRO_FE_RFIC_TX_HIGH)
        return -EINVAL;
    if (rfic_gain_max > USDR_PRO_FE_RFIC_TX_GAIN_MAX) {
        rfic_gain_max = USDR_PRO_FE_RFIC_TX_GAIN_MAX;
    }

    _fe_txcal_pos(freq, &idx, &frac);

    // A filter with no data and a path that does not end at the antenna count as the bypass
    if (filter < TXCAL_FILTERS && s_txcal_filter[filter][idx] != TXCAL_FILTER_UNKNOWN) {
        loss = 5 * _fe_txcal_lerp(s_txcal_filter[filter][idx], s_txcal_filter[filter][idx + 1], frac);
    }

    for (unsigned pa2 = 0; pa2 < 2; pa2++) {
        const int16_t* l0s = s_txcal_l0[fe->rfic_tx][pa2];
        const uint8_t* gcomps = s_txcal_gcomp[fe->rfic_tx][pa2];
        int l0 = _fe_txcal_lerp(l0s[idx], l0s[idx + 1], frac) - loss;
        // Between two points the lower limit of the two holds
        unsigned glim = (frac == 0 || (frac != 256 && gcomps[idx] < gcomps[idx + 1])) ? gcomps[idx] : gcomps[idx + 1];
        unsigned gain = 0, miss, mw;
        int target;

        if (pa2 == 0) {
            plan->level_min = l0;
        }
        target = over_min ? plan->level_min + level : level;

        if (glim > rfic_gain_max) {
            glim = rfic_gain_max;
        }
        for (unsigned g = 1; g <= glim; g++) {
            if (abs(l0 + s_txcal_gain[g] - target) < abs(l0 + s_txcal_gain[gain] - target)) {
                gain = g;
            }
        }

        miss = abs(l0 + s_txcal_gain[gain] - target);
        if (miss <= TX_LEVEL_TOLERANCE) {
            miss = 0;
        }
        mw = _fe_tx_gain_mw(gain) + (pa2 ? TX_PA2_MW : 0);

        if (pa2 == 0 || miss < best_miss || (miss == best_miss && mw < best_mw)) {
            best_miss = miss;
            best_mw = mw;

            plan->pa2 = pa2;
            plan->rfic_gain = gain;
            plan->level = l0 + s_txcal_gain[gain];
            plan->extra_mw = mw;
        }
    }

    return 0;
}

int usdr_pro_fe_tx_power_plan(const usdr_pro_fe_t* fe, uint64_t freq, int level, unsigned rfic_gain_max,
                              usdr_pro_fe_tx_plan_t* plan)
{
    return _fe_tx_plan(fe, freq, level, false, rfic_gain_max, plan);
}

int usdr_pro_fe_tx_gain_plan(const usdr_pro_fe_t* fe, uint64_t freq, unsigned gain, unsigned rfic_gain_max,
                             usdr_pro_fe_tx_plan_t* plan)
{
    // More than any level the chain has over its lowest one
    if (gain > 200) {
        gain = 200;
    }
    return _fe_tx_plan(fe, freq, 10 * (int)gain, true, rfic_gain_max, plan);
}

static int _fe_tx_plan_apply(usdr_pro_fe_t* fe, uint64_t freq, const usdr_pro_fe_tx_plan_t* plan)
{
    USDR_LOG("PRFE", USDR_LOG_INFO, "TX level at %u MHz: RFIC gain %u%s, about %.1f dBm (%.1f dB over the lowest), +%u mW\n",
             (unsigned)(freq / 1000000), plan->rfic_gain, plan->pa2 ? " + PA2" : "", plan->level / 10.0,
             (plan->level - plan->level_min) / 10.0, plan->extra_mw);

    fe->tx_pa2 = plan->pa2 ? TX_PA2_OPTS_ON : TX_PA2_OPTS_BYPASS;
    _fe_resolve(fe);
    return _fe_apply(fe, false);
}

int usdr_pro_fe_tx_power_set(usdr_pro_fe_t* fe, uint64_t freq, int level, unsigned rfic_gain_max,
                             unsigned* rfic_gain, int* actual_level)
{
    usdr_pro_fe_tx_plan_t plan;
    int res = usdr_pro_fe_tx_power_plan(fe, freq, level, rfic_gain_max, &plan);
    if (res)
        return res;

    if (abs(plan.level - level) > TX_LEVEL_TOLERANCE) {
        USDR_LOG("PRFE", USDR_LOG_WARNING, "TX level %.1f dBm at %u MHz is out of reach, the nearest is %.1f dBm\n",
                 level / 10.0, (unsigned)(freq / 1000000), plan.level / 10.0);
    }

    *rfic_gain = plan.rfic_gain;
    if (actual_level) {
        *actual_level = plan.level;
    }
    return _fe_tx_plan_apply(fe, freq, &plan);
}

int usdr_pro_fe_tx_gain_set(usdr_pro_fe_t* fe, uint64_t freq, unsigned gain, unsigned rfic_gain_max,
                            unsigned* rfic_gain, unsigned* actual_gain)
{
    usdr_pro_fe_tx_plan_t plan;
    int res = usdr_pro_fe_tx_gain_plan(fe, freq, gain, rfic_gain_max, &plan);
    if (res)
        return res;

    *rfic_gain = plan.rfic_gain;
    if (actual_gain) {
        *actual_gain = (plan.level - plan.level_min + 5) / 10;
    }
    return _fe_tx_plan_apply(fe, freq, &plan);
}

// RX auto gain, see usdr_pro_fe_rx_gain_plan(). Measured on the board of usdr_pro_fe_rx_data/ through the
// RFIC auto gain: rxladder.py and rxladder_amp.py (the -6 dBFS input and the compression at every step, +19 to
// -76 dBm), noise_ladder.py (the noise with 50 ohm on the RX port); the tables are made by gen_rxgain_tab.py
enum {
    RX_GAIN_RFIC_MAX = 85,  // GAIN_RX_AUTO of the RFIC
    RX_GAIN_LF_POINTS = 7,  // The first points of s_rx_gain_points are the up-converter's
};

// Gain of the FE LNA over the attenuator at 0 dB, 0.1 dB, through the filter for the frequency: the shape of a
// 10 MHz sweep (fe_lna_tab.json) on the gain through the RFIC auto gain at the points of s_rx_gain_points,
// within 0.5 dB; linear in between
typedef struct fe_rx_lna_gain {
    uint16_t mhz;
    int16_t db10;
} fe_rx_lna_gain_t;

static const fe_rx_lna_gain_t s_rx_lna_gain[] = {
    {  230, 222 }, {  270, 255 }, {  290, 246 }, {  300, 258 }, {  320, 247 }, {  330, 250 },
    {  370, 286 }, {  380, 288 }, {  430, 249 }, {  450, 242 }, {  500, 257 }, {  560, 252 },
    {  630, 274 }, {  750, 241 }, {  820, 244 }, {  850, 252 }, {  950, 241 }, { 1030, 217 },
    { 1110, 241 }, { 1180, 215 }, { 1220, 215 }, { 1230, 201 }, { 1370, 218 }, { 1490, 204 },
    { 1680, 204 }, { 1760, 196 }, { 1770, 203 }, { 1820, 201 }, { 2010, 177 }, { 2170, 178 },
    { 2340, 192 }, { 2660, 158 }, { 3000, 155 }, { 3070, 146 }, { 3200, 161 }, { 3430, 133 },
    { 3740, 132 }, { 3850, 143 },
};

// Per frequency, MHz:
//   fe_db10: gain of the attenuator at 12, 6 and 0 dB over 18 dB, 0.1 dB (the LF input below 230 MHz: nominal,
//            the up-converter saturates at the RFIC gains the steps could be measured at)
//   entry:   least RFIC gain the attenuator at 12, 6 and 0 dB and the LNA are taken with. Above 230 MHz from where
//            they are at most 1 dB into compression at -6 dBFS: 230-250 MHz the RFIC compresses at its lowest gains
//            whatever the attenuator, 2.1-2.3 GHz the attenuator path at +8..+19 dBm. Below 230 MHz the RFIC gain
//            from which the up-converter's mixer stays linear to -6 dBFS
//   hold:    dB of VGA1 the RFIC keeps before each of its LNA steps: after a step with VGA1 at 0 its LNA is 1.5 to
//            30 dB into compression at -6 dBFS (230-250 MHz the most)
//   gain_max: top of the scale, where the receiver's noise over +-1.7 MHz reaches -30 dBFS, or what the RFIC reaches.
//            3.4-3.7 GHz has the ambient bursts of TDD cellular frames in its noise, not taken
typedef struct fe_rx_gain_point {
    uint16_t mhz;
    int16_t fe_db10[3];
    uint8_t entry[4];
    uint8_t hold;
    uint8_t gain_max;
} fe_rx_gain_point_t;

static const fe_rx_gain_point_t s_rx_gain_points[] = {
    // The up-converter (RX_GAIN_LF_POINTS)
    {    2, {  60, 120, 180 }, { 24, 24, 24,  0 },  0,  62 },
    {   10, {  60, 120, 180 }, { 23, 23, 23,  0 },  0,  60 },
    {   30, {  60, 120, 180 }, { 26, 26, 26,  0 },  0,  66 },
    {   60, {  60, 120, 180 }, { 26, 26, 26,  0 },  0,  63 },
    {  100, {  60, 120, 180 }, { 27, 27, 27,  0 },  0,  64 },
    {  150, {  60, 120, 180 }, { 22, 22, 22,  0 },  0,  69 },
    {  200, {  60, 120, 180 }, { 28, 28, 28,  0 },  0,  76 },
    // The filter bank
    {  230, {  59, 118, 176 }, {  3,  3,  5,  7 }, 13, 103 },
    {  250, {  59, 117, 175 }, {  3,  3,  3,  6 }, 11, 105 },
    {  375, {  59, 117, 175 }, {  0,  0,  0,  1 },  4, 101 },
    {  500, {  59, 118, 178 }, {  0,  0,  0,  0 },  2, 101 },
    {  625, {  59, 118, 178 }, {  0,  0,  0,  1 },  2, 101 },
    {  750, {  59, 118, 180 }, {  0,  0,  0,  2 },  3, 101 },
    {  875, {  58, 116, 173 }, {  0,  0,  0,  1 },  3, 104 },
    { 1000, {  58, 118, 176 }, {  0,  0,  0,  1 },  2, 106 },
    { 1125, {  59, 117, 175 }, {  0,  0,  0,  1 },  1, 110 },
    { 1250, {  59, 119, 180 }, {  0,  0,  0,  1 },  2, 105 },
    { 1377, {  58, 117, 178 }, {  0,  0,  0,  0 },  1, 103 },
    { 1500, {  59, 118, 180 }, {  0,  0,  0,  1 },  1, 103 },
    { 1625, {  58, 118, 179 }, {  0,  0,  0,  1 },  1, 104 },
    { 1750, {  58, 118, 178 }, {  0,  0,  0,  2 },  2, 107 },
    { 1875, {  58, 118, 179 }, {  0,  0,  0,  0 },  2, 104 },
    { 2000, {  58, 119, 182 }, {  0,  0,  0,  0 },  2, 102 },
    { 2125, {  58, 120, 186 }, {  5,  5,  0,  1 },  2, 104 },
    { 2250, {  58, 120, 182 }, {  5,  5,  0,  1 },  2, 106 },
    { 2375, {  58, 118, 175 }, {  0,  0,  0,  2 },  3, 104 },
    { 2500, {  57, 117, 175 }, {  0,  0,  0,  0 },  1, 102 },
    { 2625, {  57, 117, 178 }, {  0,  0,  0,  1 },  2, 102 },
    { 2750, {  57, 115, 174 }, {  0,  0,  0,  1 },  2, 100 },
    { 2875, {  56, 114, 174 }, {  0,  0,  0,  0 },  3, 101 },
    { 3000, {  56, 114, 177 }, {  0,  0,  0,  1 },  3, 101 },
    { 3125, {  56, 116, 182 }, {  0,  0,  0,  0 },  3, 100 },
    { 3250, {  54, 113, 170 }, {  0,  2,  0,  0 },  3,  98 },
    { 3375, {  54, 113, 175 }, {  0,  1,  0,  0 },  4,  95 },
    { 3500, {  53, 110, 169 }, {  0,  0,  0,  0 },  4,  96 },
    { 3625, {  56, 112, 173 }, {  0,  0,  0,  0 },  4,  96 },
    { 3750, {  55, 114, 180 }, {  0,  0,  0,  0 },  5,  96 },
    { 3850, {  53, 113, 176 }, {  0,  0,  0,  1 },  5,  96 },
};

static int _fe_rx_lna_gain(unsigned mhz)
{
    const fe_rx_lna_gain_t* t = s_rx_lna_gain;
    unsigned n = SIZEOF_ARRAY(s_rx_lna_gain);
    unsigned i;

    if (mhz <= t[0].mhz)
        return t[0].db10;
    for (i = 1; i < n - 1 && t[i].mhz < mhz; i++);
    if (mhz >= t[i].mhz)
        return t[i].db10;

    return t[i - 1].db10 + (t[i].db10 - t[i - 1].db10) * (int)(mhz - t[i - 1].mhz) / (int)(t[i].mhz - t[i - 1].mhz);
}

// The point at mhz out of count points: the gains linear in between; the entries and the hold the larger, the
// top of the scale the lower of the two points around it
static void _fe_rx_gain_point(const fe_rx_gain_point_t* t, unsigned count, unsigned mhz, fe_rx_gain_point_t* p)
{
    unsigned i;

    if (mhz <= t[0].mhz) {
        *p = t[0];
        return;
    }
    for (i = 1; i < count - 1 && t[i].mhz < mhz; i++);
    if (mhz >= t[i].mhz) {
        *p = t[i];
        return;
    }

    const fe_rx_gain_point_t* a = &t[i - 1];
    const fe_rx_gain_point_t* b = &t[i];
    int num = mhz - a->mhz;
    int den = b->mhz - a->mhz;

    p->mhz = mhz;
    for (unsigned k = 0; k < 3; k++) {
        p->fe_db10[k] = a->fe_db10[k] + (b->fe_db10[k] - a->fe_db10[k]) * num / den;
    }
    for (unsigned k = 0; k < 4; k++) {
        p->entry[k] = (a->entry[k] > b->entry[k]) ? a->entry[k] : b->entry[k];
    }
    p->hold = (a->hold > b->hold) ? a->hold : b->hold;
    p->gain_max = (a->gain_max < b->gain_max) ? a->gain_max : b->gain_max;
}

int usdr_pro_fe_rx_gain_plan(const usdr_pro_fe_t* fe, uint64_t freq, unsigned rfic_rx, unsigned gain,
                             usdr_pro_fe_rx_gain_plan_t* plan)
{
    bool lf = (rfic_rx == USDR_PRO_FE_RFIC_RX_L);
    unsigned mhz = freq / 1000000;
    unsigned states = lf ? 4 : 5;
    unsigned state = 0;
    fe_rx_gain_point_t pt;
    int fe_db10[5];
    int rest;

    (void)fe;
    if (lf) {
        _fe_rx_gain_point(s_rx_gain_points, RX_GAIN_LF_POINTS, mhz, &pt);
    } else {
        _fe_rx_gain_point(s_rx_gain_points + RX_GAIN_LF_POINTS, SIZEOF_ARRAY(s_rx_gain_points) - RX_GAIN_LF_POINTS, mhz, &pt);
    }

    // State 0 is the attenuator at 18 dB, 1 to 3 at 12, 6 and 0 dB, 4 the LNA
    fe_db10[0] = 0;
    fe_db10[1] = pt.fe_db10[0];
    fe_db10[2] = pt.fe_db10[1];
    fe_db10[3] = pt.fe_db10[2];
    fe_db10[4] = pt.fe_db10[2] + (lf ? 0 : _fe_rx_lna_gain(mhz));

    if (gain > pt.gain_max) {
        gain = pt.gain_max;
    }
    for (unsigned k = states; k-- > 1; ) {
        if (10 * (int)gain - fe_db10[k] >= 10 * (int)pt.entry[k - 1]) {
            state = k;
            break;
        }
    }

    rest = 10 * (int)gain - fe_db10[state];
    rest = (rest < 0) ? 0 : (rest + 5) / 10;

    plan->in = lf ? USDR_PRO_FE_RX_GAIN_LF : (state == 4) ? USDR_PRO_FE_RX_GAIN_LNA : USDR_PRO_FE_RX_GAIN_ATT;
    plan->attn = (state == 4) ? RX_ATTN_OPTS_0DB : (unsigned)(RX_ATTN_OPTS_18DB - state);
    plan->rfic_gain = (rest > RX_GAIN_RFIC_MAX) ? RX_GAIN_RFIC_MAX : rest;
    plan->rfic_hold = lf ? 0 : pt.hold;
    plan->fe_gain = fe_db10[state];
    plan->gain = gain;
    plan->gain_max = pt.gain_max;

    USDR_LOG("PRFE", USDR_LOG_INFO, "RX gain %u at %u MHz (top %u): %s%s %d dB, FE %.1f dB, RFIC %u hold %u\n",
             gain, mhz, pt.gain_max, lf ? "LF" : (state == 4) ? "LNA" : "ATT",
             (state == 4) ? "" : " attenuator", (state == 4) ? 0 : 6 * plan->attn,
             plan->fe_gain / 10.0, plan->rfic_gain, plan->rfic_hold);
    return 0;
}

bool usdr_pro_fe_rx_gain_owned(const usdr_pro_fe_t* fe)
{
    return fe->rx_in == RX_IN_OPTS_AUTO;
}

int usdr_pro_fe_rx_gain_set(usdr_pro_fe_t* fe, const usdr_pro_fe_rx_gain_plan_t* plan)
{
    if (plan->in > USDR_PRO_FE_RX_GAIN_LF || plan->attn > RX_ATTN_OPTS_18DB)
        return -EINVAL;

    fe->rx_gain_active = true;
    fe->rx_gain_in = plan->in;
    fe->rx_gain_attn = plan->attn;

    _fe_resolve(fe);
    return _fe_apply(fe, false);
}

int usdr_pro_fe_exp_reg_set(pdevice_t ud, pusdr_vfs_obj_t obj, uint64_t value)
{
    usdr_pro_fe_t* fe = (usdr_pro_fe_t*)obj->object;
    unsigned addr = (value >> 24) & 0x7f;
    unsigned data = value & 0xffffff;
    unsigned bus, out;
    uint8_t di8 = 0;
    int res;

    fe->debug_exp_reg_last = ~0u;

    switch (addr) {
    case RX_GPIO:
        if (value & 0x80000000) {
            USDR_LOG("PRFE", USDR_LOG_WARNING, "PRO_FE_EXP WR %02x => %02x\n", addr, data & 0xff);
            return _fe_gpio_set(fe, data & 0xff);
        }

        res = pcal6408a_reg8_get(fe->dev, fe->subdev, fe->i2c_exp, PCAL6408A_OUT, &di8);
        if (res)
            return res;

        fe->debug_exp_reg_last = di8;
        return 0;

    case RX_ATTN:
        if (value & 0x80000000) {
            USDR_LOG("PRFE", USDR_LOG_WARNING, "PRO_FE_EXP WR %02x => %02x\n", addr, data);
            if (data & ~(RX_ATTN_C1_MSK | RX_ATTN_C2_MSK))
                return -EINVAL;

            return _fe_rx_attn_set(fe, data);
        }

        fe->debug_exp_reg_last = fe->rx_attn;
        return 0;

    case TX_GPIO:
        if (value & 0x80000000) {
            USDR_LOG("PRFE", USDR_LOG_WARNING, "PRO_FE_EXP WR %02x => %02x\n", addr, data);
            if (data & ~(TX_GPIO_BAND_SWITCH_MSK | TX_GPIO_PA1_DIS_MSK | TX_GPIO_SEL_PA2_DIS_MSK))
                return -EINVAL;

            return _fe_tx_gpio_set(fe, data);
        }

        res = _fe_tx_gpio_get(fe, &out);
        if (res)
            return res;

        fe->debug_exp_reg_last = out;
        return 0;

    case RX_FB_IN:  bus = SW_RX_FB_IN; break;
    case RX_FB_OUT: bus = SW_RX_FB_OUT; break;
    case TX_FB_IN:  bus = SW_TX_FB_IN; break;
    case TX_FB_OUT: bus = SW_TX_FB_OUT; break;
    default:
        return -EINVAL;
    }

    if (value & 0x80000000) {
        USDR_LOG("PRFE", USDR_LOG_WARNING, "PRO_FE_EXP WR %02x => %02x\n", addr, data);
        if (data > GET_USDR_PRO_FE_EXP_RX_FB_IN_SW(~0u))
            return -EINVAL;

        return _fe_sw_set(fe, bus, data);
    }

    if (!fe->rffe)
        return -ENODEV;

    res = _fe_rffe_begin(fe, bus);
    res = res ? res : sky13638_antenna_get(fe->dev, fe->subdev, _fe_sw_addr(bus), &out);
    res = _fe_rffe_end(fe, bus, false, res);
    if (res)
        return res;

    fe->debug_exp_reg_last = out;
    return 0;
}

int usdr_pro_fe_exp_reg_get(pdevice_t ud, pusdr_vfs_obj_t obj, uint64_t* ovalue)
{
    usdr_pro_fe_t* fe = (usdr_pro_fe_t*)obj->object;
    *ovalue = fe->debug_exp_reg_last;
    return 0;
}

int usdr_pro_fe_usr_reg_set(pdevice_t ud, pusdr_vfs_obj_t obj, uint64_t value)
{
    usdr_pro_fe_t* fe = (usdr_pro_fe_t*)obj->object;
    unsigned addr = (value >> 24) & 0x7f;
    unsigned data = value & 0xffffff;
    unsigned in, filter, out = 0;
    int res;

    fe->debug_usr_reg_last = ~0u;

    if (!(value & 0x80000000)) {
        switch (addr) {
        case RX_PATH:
            SET_USDR_PRO_FE_USR_RX_PATH_IN(out, fe->rx_in);
            SET_USDR_PRO_FE_USR_RX_PATH_FILTER(out, fe->rx_filter);
            SET_USDR_PRO_FE_USR_RX_PATH_ATTN(out, fe->rx_attn_sel);
            break;
        case RX_STAT:
            SET_USDR_PRO_FE_USR_RX_STAT_IN(out, fe->rx_act_in);
            SET_USDR_PRO_FE_USR_RX_STAT_FILTER(out, fe->rx_act_filter);
            SET_USDR_PRO_FE_USR_RX_STAT_RFIC(out, fe->rfic_rx);
            SET_USDR_PRO_FE_USR_RX_STAT_MISMATCH(out, fe->rx_mismatch ? 1 : 0);
            SET_USDR_PRO_FE_USR_RX_STAT_ATTN(out, fe->rx_act_attn);
            break;
        case TX_PATH:
            SET_USDR_PRO_FE_USR_TX_PATH_FILTER(out, fe->tx_filter);
            SET_USDR_PRO_FE_USR_TX_PATH_PA2(out, fe->tx_pa2);
            break;
        case TX_STAT:
            SET_USDR_PRO_FE_USR_TX_STAT_FILTER(out, fe->tx_act_filter);
            SET_USDR_PRO_FE_USR_TX_STAT_RFIC(out, fe->rfic_tx);
            SET_USDR_PRO_FE_USR_TX_STAT_PA1(out, fe->tx_act_pa1 ? 1 : 0);
            SET_USDR_PRO_FE_USR_TX_STAT_PA2(out, fe->tx_act_pa2 ? 1 : 0);
            break;
        default:
            return -EINVAL;
        }

        fe->debug_usr_reg_last = out;
        return 0;
    }

    USDR_LOG("PRFE", USDR_LOG_WARNING, "PRO_FE_USR WR %02x => %06x\n", addr, data);

    switch (addr) {
    case RX_PATH:
        in = GET_USDR_PRO_FE_USR_RX_PATH_IN(data);
        filter = GET_USDR_PRO_FE_USR_RX_PATH_FILTER(data);
        if (in > RX_IN_OPTS_DISABLE || filter > RX_FILTER_OPTS_BAND10 ||
            (data & ~(RX_PATH_IN_MSK | RX_PATH_FILTER_MSK | RX_PATH_ATTN_MSK)))
            return -EINVAL;

        fe->rx_in = in;
        fe->rx_filter = filter;
        fe->rx_attn_sel = GET_USDR_PRO_FE_USR_RX_PATH_ATTN(data);
        break;
    case TX_PATH:
        filter = GET_USDR_PRO_FE_USR_TX_PATH_FILTER(data);
        if ((filter > TX_FILTER_OPTS_DISABLE && filter != TX_FILTER_OPTS_AUTO) || (data & ~(TX_PATH_FILTER_MSK | TX_PATH_PA2_MSK)))
            return -EINVAL;

        fe->tx_filter = filter;
        fe->tx_pa2 = GET_USDR_PRO_FE_USR_TX_PATH_PA2(data);
        break;
    default:
        return -EINVAL;
    }

    // The device chooses the RFIC input again, now that the RX path may need another one,
    // and comes back with usdr_pro_fe_rfic_rx_set() when it changes
    res = (addr == RX_PATH && fe->rx_changed) ? fe->rx_changed(fe->rx_changed_param) : 0;
    if (res)
        return res;

    _fe_resolve(fe);
    return _fe_apply(fe, false);
}

int usdr_pro_fe_usr_reg_get(pdevice_t ud, pusdr_vfs_obj_t obj, uint64_t* ovalue)
{
    usdr_pro_fe_t* fe = (usdr_pro_fe_t*)obj->object;
    *ovalue = fe->debug_usr_reg_last;
    return 0;
}

// Look for the SKY13638 on every RFFE bus and prepare the ones that answer
static int _fe_switches_init(usdr_pro_fe_t* fe)
{
    static const char* s_sw_name[] = {
        [SW_TX_FB_OUT] = "TX filter bank output",
        [SW_TX_FB_IN]  = "TX filter bank input",
        [SW_RX_FB_OUT] = "RX filter bank output",
        [SW_RX_FB_IN]  = "RX filter bank input",
    };
    int res;

    fe->rffe = true;
    fe->sw_found = 0;

    for (unsigned bus = 0; bus < USDR_PRO_FE_SWITCHES; bus++) {
        res = _fe_rffe_begin(fe, bus);
        res = res ? res : sky13638_check(fe->dev, fe->subdev, _fe_sw_addr(bus));
        res = _fe_rffe_end(fe, bus, false, res);
        if (res == 0) {
            fe->sw_found |= (1u << bus);
            USDR_LOG("PRFE", USDR_LOG_INFO, "RFFE bus %d: SKY13638 found, %s\n", bus, s_sw_name[bus]);
        } else if (res == -ENODEV) {
            USDR_LOG("PRFE", USDR_LOG_WARNING, "RFFE bus %d: SKY13638 not found, %s\n", bus, s_sw_name[bus]);
        } else {
            // No answer from the core itself, as with a gateware without RFFE
            USDR_LOG("PRFE", USDR_LOG_WARNING, "RFFE bus %d: unable to check for SKY13638, error %d; the filter banks are not controlled\n",
                     bus, res);
            fe->rffe = false;
            return 0;
        }
    }

    // A write is not acknowledged, so it goes to the buses with no answer as well
    for (unsigned bus = 0; bus < USDR_PRO_FE_SWITCHES; bus++) {
        res = _fe_rffe_begin(fe, bus);
        res = res ? res : sky13638_reg_set(fe->dev, fe->subdev, _fe_sw_addr(bus), SKY13638_PM_TRIGGER, SKY13638_PM_NO_TRIGGERS);
        res = _fe_rffe_end(fe, bus, true, res);
        if (res)
            return res;
    }

    return 0;
}

// Options of the `usdrprofe` device parameter, with `:` between them. Their
// values are the names of the user friendly registers, in any case
enum fe_params {
    P_RX,
    P_RXFILTER,
    P_ATTN,
    P_TXFILTER,
    P_PA2,
    P_BAND3,
};

static const char* s_fe_params[] = {
    [P_RX]       = "rx_",
    [P_RXFILTER] = "rxfilter_",
    [P_ATTN]     = "attn_",
    [P_TXFILTER] = "txfilter_",
    [P_PA2]      = "pa2_",
    [P_BAND3]    = "band3_",
    NULL,
};

enum {
    FE_PARAM_NAMES = 16,
};

// Number of the name an option is set to. With brief a name is also known by
// its part before the first `_`: B1 for B1_200_300
static int _fe_param_opt(const struct param_data* p, const char* option,
                         const char* const* names, unsigned count, bool brief, uint8_t* out)
{
    char known[256];
    size_t off = 0;

    // The option is not in the parameter
    if (p->item == NULL)
        return 0;

    for (unsigned i = 0; i < count; i++) {
        size_t len = strlen(names[i]);
        size_t blen = brief ? strcspn(names[i], "_") : len;

        if ((p->item_len == len || p->item_len == blen) && strncasecmp(p->item, names[i], p->item_len) == 0) {
            *out = i;
            return 0;
        }
    }

    for (unsigned i = 0; i < count; i++) {
        for (const char* c = names[i]; *c && off + 2 < sizeof(known); c++) {
            known[off++] = tolower((unsigned char)*c);
        }
        if (i + 1 < count && off + 1 < sizeof(known)) {
            known[off++] = ' ';
        }
    }
    known[off] = 0;

    USDR_LOG("PRFE", USDR_LOG_ERROR, "Unknown uSDR Pro front end %s `%.*s`, it is one of: %s\n",
             option, (int)p->item_len, p->item, known);
    return -EINVAL;
}

// Paths out of the `usdrprofe` device parameter. What it does not set stays as it is
static int _fe_params_parse(usdr_pro_fe_t* fe, const char* params)
{
    struct param_data pd[SIZEOF_ARRAY(s_fe_params)];
    const char* names[FE_PARAM_NAMES];
    const char* fault = NULL;
    int res;

    if (params == NULL || *params == 0)
        return 0;

    memset(pd, 0, sizeof(pd));
    parse_params(params, ':', s_fe_params, pd, &fault);
    if (fault) {
        USDR_LOG("PRFE", USDR_LOG_ERROR, "Unrecognized uSDR Pro front end option: `%s`; the options are %sNAME, %sNAME, %sDB, %sNAME, %sNAME and %sNAME\n",
                 fault, s_fe_params[P_RX], s_fe_params[P_RXFILTER], s_fe_params[P_ATTN], s_fe_params[P_TXFILTER], s_fe_params[P_PA2], s_fe_params[P_BAND3]);
        return -EINVAL;
    }

    CHECK_CONSTANT_EQ(RX_IN_OPTS_AUTO, 0);
    CHECK_CONSTANT_EQ(RX_FILTER_OPTS_AUTO, 0);

    names[RX_IN_OPTS_AUTO] = "AUTO";
    for (unsigned i = RX_IN_OPTS_LNA; i <= RX_IN_OPTS_DISABLE; i++) {
        names[i] = s_rx_in[i].name;
    }
    res = _fe_param_opt(&pd[P_RX], "RX input", names, RX_IN_OPTS_DISABLE + 1, false, &fe->rx_in);
    if (res)
        return res;

    names[RX_FILTER_OPTS_AUTO] = "AUTO";
    for (unsigned i = RX_FILTER_OPTS_BYPASS_LOW; i <= RX_FILTER_OPTS_BAND10; i++) {
        names[i] = s_rx_filter[i].name;
    }
    res = _fe_param_opt(&pd[P_RXFILTER], "RX filter", names, RX_FILTER_OPTS_BAND10 + 1, false, &fe->rx_filter);
    if (res)
        return res;

    // In dB, as the same option of the other front ends is
    names[RX_ATTN_OPTS_0DB] = "0";
    names[RX_ATTN_OPTS_6DB] = "6";
    names[RX_ATTN_OPTS_12DB] = "12";
    names[RX_ATTN_OPTS_18DB] = "18";
    res = _fe_param_opt(&pd[P_ATTN], "RX attenuation", names, RX_ATTN_OPTS_18DB + 1, false, &fe->rx_attn_sel);
    if (res)
        return res;

    // AUTO has its own number in TX_PATH.FILTER and goes after the last of the others here
    uint8_t tx_filter = (fe->tx_filter == TX_FILTER_OPTS_AUTO) ? TX_FILTER_OPTS_DISABLE + 1 : fe->tx_filter;
    for (unsigned i = TX_FILTER_OPTS_BYPASS; i <= TX_FILTER_OPTS_DISABLE; i++) {
        names[i] = s_tx_filter[i].name;
    }
    names[TX_FILTER_OPTS_DISABLE + 1] = "AUTO";
    res = _fe_param_opt(&pd[P_TXFILTER], "TX filter", names, TX_FILTER_OPTS_DISABLE + 2, true, &tx_filter);
    if (res)
        return res;
    fe->tx_filter = (tx_filter > TX_FILTER_OPTS_DISABLE) ? TX_FILTER_OPTS_AUTO : tx_filter;

    names[TX_PA2_OPTS_BYPASS] = "BYPASS";
    names[TX_PA2_OPTS_ON] = "ON";
    res = _fe_param_opt(&pd[P_PA2], "second PA", names, TX_PA2_OPTS_ON + 1, false, &fe->tx_pa2);
    if (res)
        return res;

    // BAND3 of the RX filter bank for an AUTO filter: in use, or the bypass in its place
    uint8_t band3_bypass = fe->rx_band3_bypass ? 1 : 0;
    names[0] = "ON";
    names[1] = "BYPASS";
    res = _fe_param_opt(&pd[P_BAND3], "BAND3", names, 2, false, &band3_bypass);
    fe->rx_band3_bypass = (band3_bypass != 0);
    return res;
}

int usdr_pro_fe_create(lldev_t dev, subdev_t subdev, lsopaddr_t i2c_exp, const char* params,
                       usdr_pro_fe_rx_changed_t rx_changed, void* rx_changed_param, usdr_pro_fe_t* fe)
{
    device_t* base = lowlevel_get_device(dev);
    int res = 0;

    memset(fe, 0, sizeof(*fe));
    fe->dev = dev;
    fe->subdev = subdev;
    fe->i2c_exp = i2c_exp;
    fe->rx_changed = rx_changed;
    fe->rx_changed_param = rx_changed_param;

    USDR_LOG("PRFE", USDR_LOG_INFO, "Initializing uSDR Pro front end...\n");

    fe->rx_in = RX_IN_OPTS_AUTO;
    fe->rx_filter = RX_FILTER_OPTS_AUTO;
    fe->rx_attn_sel = RX_ATTN_OPTS_0DB;
    fe->tx_filter = TX_FILTER_OPTS_AUTO;
    fe->tx_pa2 = TX_PA2_OPTS_BYPASS;
    fe->rfic_rx = USDR_PRO_FE_RFIC_RX_W;
    fe->rfic_tx = USDR_PRO_FE_RFIC_TX_LOW;

    // Every front end so far is rev 0. Clear it for a revision with the lines fixed
    fe->rffe_bus2_crossed = true;

    // BAND3 of the RX filter bank is taken as working. On a rev 0 front end it works only after a
    // rework, its footprint is wrong: `band3_bypass` in the parameter is for one without it
    fe->rx_band3_bypass = false;

    // Nothing is set on the board with a parameter that is not understood
    res = _fe_params_parse(fe, params);
    if (res)
        return res;

    res = res ? res : _fe_rffe_pins(fe, true);
    res = res ? res : _fe_switches_init(fe);
    if (res)
        goto failed;

    // The output register first: the pins start to drive when they become outputs
    _fe_resolve(fe);
    res = res ? res : _fe_apply(fe, true);
    res = res ? res : pcal6408a_reg8_set(dev, subdev, i2c_exp, PCAL6408A_CFG, ~EXP_OUTPUTS & 0xff);
    if (res)
        goto failed;

    res = usdr_vfs_obj_param_init_array_param(base, (void*)fe, s_fe_parameters, SIZEOF_ARRAY(s_fe_parameters));
    if (res)
        goto failed;

    USDR_LOG("PRFE", USDR_LOG_INFO, "uSDR Pro front end is ready!\n");
    return 0;

failed:
    USDR_LOG("PRFE", USDR_LOG_WARNING, "uSDR Pro front end initialization failed: %d\n", res);
    dev_gpo_set(dev, IGPO_ATTN_CTRL, 0);
    dev_gpo_set(dev, IGPO_TXPAFE_CTRL, IGPO_TXPAFE_CTRL_OVERRIDE | TX_GPIO_PA1_DIS_MSK | TX_GPIO_SEL_PA2_DIS_MSK);
    dev_gpo_set(dev, IGPO_RFFE_CTRL, 0);
    _fe_rffe_pins(fe, false);
    return res;
}

int usdr_pro_fe_destroy(usdr_pro_fe_t* fe)
{
    // Both chains off; the RFFE pins are inputs again, what they are after reset.
    // The TX lines stay driven and keep both PA off. The RXSW and TXSW pins go
    // back to the device
    fe->rx_in = RX_IN_OPTS_DISABLE;
    fe->tx_filter = TX_FILTER_OPTS_DISABLE;

    _fe_resolve(fe);
    _fe_apply(fe, false);
    dev_gpo_set(fe->dev, IGPO_ATTN_CTRL, 0);
    return _fe_rffe_pins(fe, false);
}
