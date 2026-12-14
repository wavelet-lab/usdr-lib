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

    res = sky13638_antenna_set(fe->dev, fe->subdev, _fe_sw_addr(bus), value);
    if (res)
        return res;

    fe->sw[bus] = value;
    return 0;
}

unsigned usdr_pro_fe_rfic_rx_needed(const usdr_pro_fe_t* fe)
{
    switch (fe->rx_in) {
    case RX_IN_OPTS_LF: return USDR_PRO_FE_RFIC_RX_L;
    case RX_IN_OPTS_DISABLE: return USDR_PRO_FE_RFIC_RX_NONE;
    }

    return (fe->rx_filter == RX_FILTER_OPTS_AUTO) ? USDR_PRO_FE_RFIC_RX_NONE : s_rx_filter[fe->rx_filter].rfic_rx;
}

// The paths in use out of what is selected and of the input the RFIC receives on
static void _fe_resolve(usdr_pro_fe_t* fe)
{
    // The selections and the paths in use have the same numbers
    CHECK_CONSTANT_EQ(RX_IN_OPTS_LNA, RX_ACT_IN_OPTS_LNA);
    CHECK_CONSTANT_EQ(RX_IN_OPTS_DISABLE, RX_ACT_IN_OPTS_DISABLE);
    CHECK_CONSTANT_EQ(TX_FILTER_OPTS_BYPASS, TX_ACT_FILTER_OPTS_BYPASS);
    CHECK_CONSTANT_EQ(TX_FILTER_OPTS_DISABLE, TX_ACT_FILTER_OPTS_DISABLE);
    CHECK_CONSTANT_EQ(RFIC_RX_OPTS_W, USDR_PRO_FE_RFIC_RX_W);
    CHECK_CONSTANT_EQ(RFIC_RX_OPTS_H, USDR_PRO_FE_RFIC_RX_H);
    CHECK_CONSTANT_EQ(RFIC_RX_OPTS_L, USDR_PRO_FE_RFIC_RX_L);
    CHECK_CONSTANT_EQ(RFIC_TX_OPTS_LOW, USDR_PRO_FE_RFIC_TX_LOW);
    CHECK_CONSTANT_EQ(RFIC_TX_OPTS_HIGH, USDR_PRO_FE_RFIC_TX_HIGH);

    unsigned in = fe->rx_in;
    unsigned filter = fe->rx_filter;
    unsigned ends;

    if (in == RX_IN_OPTS_AUTO) {
        in = (fe->rfic_rx == USDR_PRO_FE_RFIC_RX_L) ? RX_ACT_IN_OPTS_LF : RX_ACT_IN_OPTS_LNA;
    }

    if (!s_rx_in[in].filter) {
        filter = RX_FILTER_NONE;
    } else if (filter == RX_FILTER_OPTS_AUTO) {
        filter = (fe->rfic_rx == USDR_PRO_FE_RFIC_RX_H) ? RX_FILTER_OPTS_BYPASS_HI : RX_FILTER_OPTS_BYPASS_LOW;
    }

    ends = (in == RX_ACT_IN_OPTS_LF) ? USDR_PRO_FE_RFIC_RX_L : s_rx_filter[filter].rfic_rx;

    fe->rx_act_in = in;
    fe->rx_act_filter = filter;
    fe->rx_mismatch = (ends != USDR_PRO_FE_RFIC_RX_NONE) && (ends != fe->rfic_rx);
    fe->tx_act_filter = (in == RX_ACT_IN_OPTS_TXLB) ? TX_ACT_FILTER_OPTS_LOOPBACK : fe->tx_filter;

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
    SET_USDR_PRO_FE_EXP_RX_ATTN_C1(rx_attn, (fe->rx_attn_sel >> 0) & 1);
    SET_USDR_PRO_FE_EXP_RX_ATTN_C2(rx_attn, (fe->rx_attn_sel >> 1) & 1);
    if (attn_in_path) {
        snprintf(attn, sizeof(attn), " %d dB", 6 * fe->rx_attn_sel);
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

    res = sky13638_antenna_get(fe->dev, fe->subdev, _fe_sw_addr(bus), &out);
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
        if (filter > TX_FILTER_OPTS_DISABLE || (data & ~(TX_PATH_FILTER_MSK | TX_PATH_PA2_MSK)))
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
        res = sky13638_check(fe->dev, fe->subdev, _fe_sw_addr(bus));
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
        res = sky13638_reg_set(fe->dev, fe->subdev, _fe_sw_addr(bus), SKY13638_PM_TRIGGER, SKY13638_PM_NO_TRIGGERS);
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
};

static const char* s_fe_params[] = {
    [P_RX]       = "rx_",
    [P_RXFILTER] = "rxfilter_",
    [P_ATTN]     = "attn_",
    [P_TXFILTER] = "txfilter_",
    [P_PA2]      = "pa2_",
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
        USDR_LOG("PRFE", USDR_LOG_ERROR, "Unrecognized uSDR Pro front end option: `%s`; the options are %sNAME, %sNAME, %sDB, %sNAME and %sNAME\n",
                 fault, s_fe_params[P_RX], s_fe_params[P_RXFILTER], s_fe_params[P_ATTN], s_fe_params[P_TXFILTER], s_fe_params[P_PA2]);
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

    for (unsigned i = TX_FILTER_OPTS_BYPASS; i <= TX_FILTER_OPTS_DISABLE; i++) {
        names[i] = s_tx_filter[i].name;
    }
    res = _fe_param_opt(&pd[P_TXFILTER], "TX filter", names, TX_FILTER_OPTS_DISABLE + 1, true, &fe->tx_filter);
    if (res)
        return res;

    names[TX_PA2_OPTS_BYPASS] = "BYPASS";
    names[TX_PA2_OPTS_ON] = "ON";
    return _fe_param_opt(&pd[P_PA2], "second PA", names, TX_PA2_OPTS_ON + 1, false, &fe->tx_pa2);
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
    fe->tx_filter = TX_FILTER_OPTS_BYPASS;
    fe->tx_pa2 = TX_PA2_OPTS_BYPASS;
    fe->rfic_rx = USDR_PRO_FE_RFIC_RX_W;
    fe->rfic_tx = USDR_PRO_FE_RFIC_TX_LOW;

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
