// Copyright (c) 2023-2026 Wavelet Lab
// SPDX-License-Identifier: MIT

#ifndef USDR_PRO_FE_H
#define USDR_PRO_FE_H

#include <stdint.h>
#include <stdbool.h>
#include <usdr_lowlevel.h>

// Front end of the uSDR Pro
//
// RX: antenna - SPDT (RX_SEL_LNA) - LNA or attenuator. The attenuator goes
// through a second SPDT (RX_SEL_LF) to the up-converter mixer or on. A SP3T
// (RX_SEL_HF) takes the attenuator, the LNA or the TX loopback into the RX
// filter bank. The attenuator is a QPC3223 with 6 dB steps, on the RXSW and
// TXSW pins of the FPGA. The filter bank is a SKY13638 on RFFE bus 3 at its input and
// two switches at its output: a SKY13638 on RFFE bus 2 to the RF_W input of
// the LMS6002 and a SP3T (RX_BAND2) to the RF_H input.
//
// TX: the high band output of the LMS6002 has the first PA on it
// (TX_PA1_DIS). A cross switch (TX_BAND_SWITCH) takes that and the low band
// output; one of the two goes straight to the final SPDT and the other through
// the second PA (TX_SEL_PA2_DIS, which also turns the final SPDT). Then a
// filter bank between two SKY13638, RFFE bus 1 at the input and bus 0 at the
// output. One port of the input switch goes through an attenuator to the
// receiver.
//
// The RX SPDT and SP3T switches are on a PCAL6408A GPIO expander. The RFFE
// pins are alternative functions of GPIO10, GPIO11 and GPIO12 and belong to
// the front end from usdr_pro_fe_create() to usdr_pro_fe_destroy(). The three
// TX lines (gpio[13], gpio[4] and gpled[1] of the FPGA) are driven from its
// IGPO_TXPAFE_CTRL register, whatever the functions of these pins are set to;
// they stay driven, with both PA off, after usdr_pro_fe_destroy().
//
// Two sets of virtual registers control it:
//   /debug/hw/usdr_pro_fe_usr/0/reg  paths (usdr_pro_fe_usr.yaml)
//   /debug/hw/usdr_pro_fe_exp/0/reg  every switch (usdr_pro_fe_exp.yaml)

// Inputs of the LMS6002 receiver, as the front end reaches them
enum usdr_pro_fe_rfic_rx {
    USDR_PRO_FE_RFIC_RX_W = 0, // RF_W, from the filter bank
    USDR_PRO_FE_RFIC_RX_H = 1, // RF_H, from the filter bank
    USDR_PRO_FE_RFIC_RX_L = 2, // From the up-converter mixer

    USDR_PRO_FE_RFIC_RX_NONE = 0xff,
};

// Outputs of the LMS6002 transmitter, as the front end takes them
enum usdr_pro_fe_rfic_tx {
    USDR_PRO_FE_RFIC_TX_LOW = 0,  // Low band, straight to the band switch
    USDR_PRO_FE_RFIC_TX_HIGH = 1, // High band, through the first PA
};

enum {
    USDR_PRO_FE_SWITCHES = 4, // SKY13638, one on each RFFE bus
};

// Called when another RX path is selected in the user friendly registers: the
// device has to choose the RFIC input again, see usdr_pro_fe_rfic_rx_needed()
typedef int (*usdr_pro_fe_rx_changed_t)(void* param);

struct usdr_pro_fe {
    lldev_t dev;
    subdev_t subdev;
    lsopaddr_t i2c_exp;

    bool rffe;                         // The RFFE core answers
    uint8_t sw_found;                  // SKY13638 found, a bit for each RFFE bus

    // What the chips hold
    uint8_t gpio;                      // Output port of the expander
    uint8_t sw[USDR_PRO_FE_SWITCHES];  // MODE_CTRL of the switch on each RFFE bus
    uint8_t tx_gpio;                   // TX lines of the FPGA, as in TX_GPIO
    uint8_t rx_attn;                   // Control lines of the RX step attenuator, as in RX_ATTN

    // Selected in the user friendly registers
    uint8_t rx_in;
    uint8_t rx_filter;
    uint8_t rx_attn_sel;
    uint8_t tx_filter;
    uint8_t tx_pa2;

    // In use
    uint8_t rx_act_in;
    uint8_t rx_act_filter;
    uint8_t tx_act_filter;
    bool rx_mismatch;                  // The RX path does not end at rfic_rx
    bool tx_act_pa1;
    bool tx_act_pa2;

    uint8_t rfic_rx;                   // Input the RFIC receives on
    uint8_t rfic_tx;                   // Output the RFIC transmits on

    usdr_pro_fe_rx_changed_t rx_changed;
    void* rx_changed_param;

    uint32_t debug_exp_reg_last;
    uint32_t debug_usr_reg_last;
};
typedef struct usdr_pro_fe usdr_pro_fe_t;

// i2c_exp is the USDR_LSOP_I2C_DEV address of the PCAL6408A.
//
// params is the value of the `usdrprofe` device parameter or NULL. It selects
// the paths the front end comes up with:
//   rx_NAME:rxfilter_NAME:attn_DB:txfilter_NAME:pa2_NAME
// where NAME is a name of RX_PATH.IN, RX_PATH.FILTER, TX_PATH.FILTER and
// TX_PATH.PA2 of usdr_pro_fe_usr.yaml in any case, and a TX filter is also
// known by its part before the first `_` (b1, b3, b5). DB is the RX step
// attenuator in dB: 0, 6, 12 or 18. Any of them may be left out. What is not
// set is AUTO for the receiver, which follows the input the RFIC receives on,
// 0 dB, and BYPASS for the TX filter and for the second PA. -EINVAL for what
// is not understood
int usdr_pro_fe_create(lldev_t dev, subdev_t subdev, lsopaddr_t i2c_exp, const char* params,
                       usdr_pro_fe_rx_changed_t rx_changed, void* rx_changed_param, usdr_pro_fe_t* fe);
int usdr_pro_fe_destroy(usdr_pro_fe_t* fe);

// RFIC input the selected RX path ends at, one of enum usdr_pro_fe_rfic_rx;
// NONE when nothing but AUTO is selected and the device is free to choose
unsigned usdr_pro_fe_rfic_rx_needed(const usdr_pro_fe_t* fe);

// The RFIC receives on another input, one of enum usdr_pro_fe_rfic_rx. A path
// selected as AUTO follows it
int usdr_pro_fe_rfic_rx_set(usdr_pro_fe_t* fe, unsigned rfic_rx);

// The RFIC transmits on another output, one of enum usdr_pro_fe_rfic_tx. The
// band switch follows it and the first PA is on with the high band
int usdr_pro_fe_rfic_tx_set(usdr_pro_fe_t* fe, unsigned rfic_tx);

#endif
