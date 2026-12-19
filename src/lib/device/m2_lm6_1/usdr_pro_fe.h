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
// Rev 0 of the front end has SCLK and SDATA crossed at the SKY13638 on RFFE
// bus 2. While rffe_bus2_crossed is set the FPGA swaps the two pins for every
// access to that bus (IGPO_RFFE_CTRL) and puts them back once the access is
// over; a write is followed by a dummy read for that, as only a read waits for
// the bus.
//
// TX level: the level of a CW tone at the antenna port is known from a
// calibration (usdr_pro_fe_txcal.h) for both outputs of the RFIC, with and
// without the second PA, at every TX gain of the RFIC. The usdr_pro_fe_tx_*()
// functions below pick the second PA and the RFIC gain for a wanted level or
// gain, at the lowest supply power.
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

// TX gain of the RFIC (TX VGA2 of the LMS6002), dB
enum {
    USDR_PRO_FE_RFIC_TX_GAIN_NORM = 22, // The supply power grows fast above it: 500 mW at 22, 800 mW at 25
    USDR_PRO_FE_RFIC_TX_GAIN_MAX = 25,
};

// A setting of the TX chain for a wanted level
struct usdr_pro_fe_tx_plan {
    bool pa2;           // The second PA is in the path
    uint8_t rfic_gain;  // TX gain for the RFIC, dB
    int16_t level;      // Level of a CW tone expected at the antenna port, 0.1 dBm
    int16_t level_min;  // The same at RFIC gain 0 without the second PA
    uint16_t extra_mw;  // Supply power over RFIC gain 0 without the second PA, mW
};
typedef struct usdr_pro_fe_tx_plan usdr_pro_fe_tx_plan_t;

// RX inputs the auto gain takes
enum usdr_pro_fe_rx_gain_in {
    USDR_PRO_FE_RX_GAIN_ATT = 0, // The attenuator to the filter bank
    USDR_PRO_FE_RX_GAIN_LNA = 1, // The LNA to the filter bank
    USDR_PRO_FE_RX_GAIN_LF = 2,  // The attenuator to the up-converter
};

// A setting of the receiver for an RX auto gain
struct usdr_pro_fe_rx_gain_plan {
    uint8_t in;         // One of enum usdr_pro_fe_rx_gain_in
    uint8_t attn;       // Step attenuator, 6 dB each
    uint8_t rfic_gain;  // GAIN_RX_AUTO of the RFIC for the rest
    uint8_t rfic_hold;  // dB of VGA1 the RFIC auto gain keeps before each of its LNA steps
    int16_t fe_gain;    // Gain of this front end setting over the attenuator at 18 dB, 0.1 dB
    uint8_t gain;       // The gain planned, after the clamp to gain_max
    uint8_t gain_max;   // The top of the scale at the frequency
};
typedef struct usdr_pro_fe_rx_gain_plan usdr_pro_fe_rx_gain_plan_t;

// Called when another RX path is selected in the user friendly registers: the
// device has to choose the RFIC input again, see usdr_pro_fe_rfic_rx_needed()
typedef int (*usdr_pro_fe_rx_changed_t)(void* param);

struct usdr_pro_fe {
    lldev_t dev;
    subdev_t subdev;
    lsopaddr_t i2c_exp;

    bool rffe;                         // The RFFE core answers
    bool rffe_bus2_crossed;            // Rev 0 fault: SCLK and SDATA are crossed at the SKY13638 on RFFE bus 2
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

    // Set by the RX auto gain, for an AUTO input: one of enum usdr_pro_fe_rx_gain_in and the attenuator
    bool rx_gain_active;
    uint8_t rx_gain_in;
    uint8_t rx_gain_attn;
    // In use
    uint8_t rx_act_in;
    uint8_t rx_act_attn;
    uint8_t rx_act_filter;
    uint8_t tx_act_filter;
    bool rx_mismatch;                  // The RX path does not end at rfic_rx
    bool tx_act_pa1;
    bool tx_act_pa2;

    uint8_t rfic_rx;                   // Input the RFIC receives on
    uint8_t rfic_tx;                   // Output the RFIC transmits on

    uint64_t rx_freq;                  // RX and TX frequency, Hz, for the filters selected as AUTO; 0 while not set
    uint64_t tx_freq;
    bool rx_band3_bypass;              // BAND3 does not work (rev 0 before its rework): an AUTO RX filter is BYPASS_LOW from 570 to 800 MHz

    usdr_pro_fe_rx_changed_t rx_changed;
    void* rx_changed_param;

    uint32_t debug_exp_reg_last;
    uint32_t debug_usr_reg_last;

    // RX path selected before usdr_pro_fe_cal_txlb_set() took the TX loopback over; cal_txlb while it holds it
    bool cal_txlb;
    uint8_t cal_saved_rx_in;
    uint8_t cal_saved_rx_filter;
    uint8_t cal_saved_rfic_rx;
};
typedef struct usdr_pro_fe usdr_pro_fe_t;

// i2c_exp is the USDR_LSOP_I2C_DEV address of the PCAL6408A.
//
// params is the value of the `usdrprofe` device parameter or NULL. It selects
// the paths the front end comes up with:
//   rx_NAME:rxfilter_NAME:attn_DB:txfilter_NAME:pa2_NAME:band3_NAME
// where NAME is a name of RX_PATH.IN, RX_PATH.FILTER, TX_PATH.FILTER and
// TX_PATH.PA2 of usdr_pro_fe_usr.yaml in any case, and a TX filter is also
// known by its part before the first `_` (b1, b3, b5). DB is the RX step
// attenuator in dB: 0, 6, 12 or 18. Any of them may be left out. What is not
// set is AUTO for the receiver and for the TX filter, 0 dB, and BYPASS for the
// second PA. An AUTO input follows the input the RFIC receives on, an AUTO
// filter the frequency (usdr_pro_fe_rx_freq_set(), usdr_pro_fe_tx_freq_set()).
// band3_bypass is for a rev 0 front end with BAND3 of the RX filter bank not
// reworked: an AUTO filter then is BYPASS_LOW from 570 to 800 MHz, with BAND2
// below and BAND5 above; band3_on is what it is without the option.
// -EINVAL for what is not understood
int usdr_pro_fe_create(lldev_t dev, subdev_t subdev, lsopaddr_t i2c_exp, const char* params,
                       usdr_pro_fe_rx_changed_t rx_changed, void* rx_changed_param, usdr_pro_fe_t* fe);
int usdr_pro_fe_destroy(usdr_pro_fe_t* fe);

// The receiver is tuned to freq (Hz): the RX frequency itself, not the LO of the
// RFIC behind the up-converter. An RX filter selected as AUTO becomes the one
// for it and the switches are set. As this may be a filter to another RFIC
// input, the device asks usdr_pro_fe_rfic_rx_needed() afterwards
int usdr_pro_fe_rx_freq_set(usdr_pro_fe_t* fe, uint64_t freq);

// The transmitter is tuned to freq (Hz). A TX filter selected as AUTO becomes
// the one for it and the switches are set. Call it before a level or a gain is
// planned at the new frequency: the plan counts the loss of the filter in use
int usdr_pro_fe_tx_freq_set(usdr_pro_fe_t* fe, uint64_t freq);

// RFIC input the selected RX path ends at, one of enum usdr_pro_fe_rfic_rx:
// the one of the filter that is selected, or of the filter AUTO takes for the
// RX frequency. NONE when the device is free to choose: no frequency is set
// yet, or input and filter are both AUTO below the range of the filter bank,
// where the device takes the up-converter
unsigned usdr_pro_fe_rfic_rx_needed(const usdr_pro_fe_t* fe);

// The RFIC receives on another input, one of enum usdr_pro_fe_rfic_rx. A path
// selected as AUTO follows it
int usdr_pro_fe_rfic_rx_set(usdr_pro_fe_t* fe, unsigned rfic_rx);

// The RFIC transmits on another output, one of enum usdr_pro_fe_rfic_tx. The
// band switch follows it and the first PA is on with the high band
int usdr_pro_fe_rfic_tx_set(usdr_pro_fe_t* fe, unsigned rfic_tx);

// The setting for a CW tone of level (0.1 dBm) at freq (Hz) on the RFIC output
// and through the TX filter in use: the one closest to the level and, of those
// within 0.5 dB of it, the one with the lowest supply power. So the second PA
// is on only for what the RFIC gain cannot reach without it. No gain is planned
// above rfic_gain_max (USDR_PRO_FE_RFIC_TX_GAIN_NORM or _MAX) or above the gain
// where the PA in the path is 1 dB into compression. A level out of reach gives
// the nearest one. Nothing is written to the front end
int usdr_pro_fe_tx_power_plan(const usdr_pro_fe_t* fe, uint64_t freq, int level, unsigned rfic_gain_max,
                              usdr_pro_fe_tx_plan_t* plan);

// The same for a gain in dB over the lowest level at freq, which is RFIC gain 0
// without the second PA: the level grows with gain, 1 dB for 1 dB
int usdr_pro_fe_tx_gain_plan(const usdr_pro_fe_t* fe, uint64_t freq, unsigned gain, unsigned rfic_gain_max,
                             usdr_pro_fe_tx_plan_t* plan);

// Plan a CW tone of level (0.1 dBm) at freq, switch the second PA as planned
// and tell the gain the device has to set in the RFIC. actual_level is the level
// expected, 0.1 dBm. This and usdr_pro_fe_tx_gain_set() take the second PA over
// from TX_PATH.PA2.
//
// When the call turns the second PA on, the device sets the RFIC gain of
// usdr_pro_fe_tx_power_plan() before it, so that the level never passes the
// wanted one in between
int usdr_pro_fe_tx_power_set(usdr_pro_fe_t* fe, uint64_t freq, int level, unsigned rfic_gain_max,
                             unsigned* rfic_gain, int* actual_level);

// The same for a gain in dB over the lowest level at freq, see
// usdr_pro_fe_tx_gain_plan(). actual_gain is the gain expected, dB
int usdr_pro_fe_tx_gain_set(usdr_pro_fe_t* fe, uint64_t freq, unsigned gain, unsigned rfic_gain_max,
                            unsigned* rfic_gain, unsigned* actual_gain);

// RX auto gain: one scale, dB, over the front end and the RFIC. 0 is the step
// attenuator at 18 dB and the RFIC auto gain at 0. Each front end setting has a
// gain over that and an entry, the least RFIC gain it is used with, both per
// frequency out of measurements (usdr_pro_fe_rx_data/gen_rxgain_tab.py). For a
// gain the plan takes the front end setting with the most gain whose rest for
// the RFIC is at its entry or over, and the RFIC takes the rest. In that order
// the attenuator comes out first, 18, 12, 6, 0 dB, then the LNA, each from
// where it is at most 1 dB into compression at -6 dBFS; below 230 MHz, on the
// up-converter, only the attenuator, as the up-converter's mixer saturates at
// low RFIC gain whatever the attenuator. The top of the scale is where the
// receiver's own noise reaches -30 dBFS, or what the RFIC reaches.
//
// rfic_rx is the RFIC input in use, one of enum usdr_pro_fe_rfic_rx: the
// up-converter's settings for L and the filter bank's otherwise. Nothing is
// written to the front end
int usdr_pro_fe_rx_gain_plan(const usdr_pro_fe_t* fe, uint64_t freq, unsigned rfic_rx, unsigned gain,
                             usdr_pro_fe_rx_gain_plan_t* plan);

// TX loopback for a calibration of the transmitter. On: the receiver takes the
// transmitter, behind its PAs, through the loopback attenuator (RX input TXLB);
// the TX filter bank is closed to the antenna. The RX filter is the one for freq
// (Hz), the TX frequency, and rfic_rx tells the RFIC input it ends at (W or H),
// which the device has to receive on. Off: the RX input, the RX filter and the
// RFIC input selected before are back; rfic_rx may be NULL. -EBUSY to turn it
// on twice, -EINVAL to turn it off while it is not on
int usdr_pro_fe_cal_txlb_set(usdr_pro_fe_t* fe, bool on, uint64_t freq, unsigned* rfic_rx);

// Whether the RX auto gain sets the input and the attenuator: RX_PATH.IN is AUTO
bool usdr_pro_fe_rx_gain_owned(const usdr_pro_fe_t* fe);

// Set the input and the attenuator of a plan. They stay until the next plan is
// set, also when the device goes on with a gain of its own
int usdr_pro_fe_rx_gain_set(usdr_pro_fe_t* fe, const usdr_pro_fe_rx_gain_plan_t* plan);

#endif
