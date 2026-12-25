// Copyright (c) 2023-2024 Wavelet Lab
// SPDX-License-Identifier: MIT

#ifndef LMS7002M_H
#define LMS7002M_H

// LMS7002M control logic mostly for block specific perfective
#include <stdint.h>
#include <usdr_lowlevel.h>

// RFE path configuration for a single channel
struct lms7002m_rfe_cfg {
    uint16_t path : 2; // lms7002m_rfe_path_t
    uint16_t lb : 1; // Loopback activated
    uint16_t en : 1;

    uint16_t lna : 4; // LNA gain
    uint16_t lbg : 4; // Loopback gain
    uint16_t tia : 2; // Tia gain
    uint16_t lbiso : 1; // Loopback with the LNA inputs shorted (RFE_MODE_LOOPBACKRF_ISOLATED)
};

// Feedback and compensation of the TIA for one of its gain steps: they set its pole, which is a part of the RX filter
struct lms7002m_tia_comp {
    uint16_t cfb;    // CFB_TIA_RFE, 0..4095: more is a lower pole
    uint8_t ccomp;   // CCOMP_TIA_RFE, 0..15
    uint8_t rcomp;   // RCOMP_TIA_RFE, 0..15
};
// What the chip has after reset, for every gain step
#define LMS7002M_TIA_COMP_RESET { 230, 12, 4 }
// RP_CALIB_BIAS after reset
#define LMS7002M_RP_CALIB_RESET 16
// ICT_TIAMAIN_RFE after reset
#define LMS7002M_ICT_TIAMAIN_RESET 2

struct lms7002m_trf_cfg {
    uint16_t lb : 1; // Loopback activated
    uint16_t en : 1;
    uint16_t path : 2; // lms7002m_trf_path_t

    uint16_t gain : 5;
    uint16_t lbloss : 3;
};

struct lms7002m_tbb_cfg {
    uint8_t path : 2; // lms7002m_tbb_path_t
    uint8_t mode : 3; // lms7002m_tbb_mode_t
    uint8_t ccal;     // CCAL_LPFLAD_TBB: the capacitors of all TBB filters, 0 .. 31 (16 after reset, about 1.5 % a step)
    uint16_t s5;      // the real pole stage as lms7002m_lpf_params.s5 has it
};

// RXTSP_0x0400 / TXTSP_0x0200 of a channel: the test signal generator and the enable. Kept so that every write of the
// register (BIST start and status, reset) carries them unchanged: a write that changes the generator setting of one
// channel moves its NCO against the other channel's
struct lms7002m_tsg_cfg {
    uint8_t mode : 1;  // TSGMODE: NCO or DC
    uint8_t insel : 1; // INSEL: LML or the test generator
    uint8_t fc : 1;    // TSGFC: -6 dB or full scale
    uint8_t fcw : 2;   // TSGFCW: clk / 8 or clk / 4
    uint8_t en : 1;    // EN of the TSP
};

struct lms7002m_rbb_cfg {
    uint8_t lb : 1;      // Activate LB from TX
    uint8_t lpf_byp : 1; //Bypass LPF
    uint8_t lpf_lnh : 1; // 0 - HBF, 1 - LBF
    uint8_t ext_ad : 1;
    //uint8_t blocker : 1;
    uint8_t pga;         // PGA gain, dB
};

struct lms7002m_state {
    lldev_t dev;
    unsigned subdev;
    unsigned lsaddr;

    // Configurations
    struct lms7002m_rfe_cfg rfe[2];
    struct lms7002m_rbb_cfg rbb[2];
    struct lms7002m_trf_cfg trf[2];
    struct lms7002m_tbb_cfg tbb[2];
    uint8_t chip_mask;                       // MASK of the chip: from 1 on it has the measurement ADC (0x0600)
    uint8_t rp_calib;                        // RP_CALIB_BIAS, the trim of the bias resistor
    bool rxen[2], txen[2];                   // AFE: ADC / DAC of the channel on, lms7002m_afe_enable()
    bool tx_analog_off[2];                   // lms7002m_tx_analog_en(false): EN_G_TBB and EN_G_TRF of the channel held off
    struct lms7002m_tia_comp tia_comp[2][4]; // by channel and G_TIA_RFE code (1..3); goes into the chip with the gain
    uint8_t tia_ict[2];                      // ICT_TIAMAIN_RFE by channel
    struct lms7002m_tsg_cfg tsg[2][2];       // by lms7002m_xxtsp_t and channel

    //Temp value for callbacks and inter proc calls
    uint16_t temp;

    // Cached values for
    uint16_t reg_mac;  // MAC state before API call
    uint16_t reg_amac; // Active MAC for proper logging

    uint16_t reg_en_dir[2]; //Enable control for SXX / RXX / RFE / TBB / TRF
    uint16_t reg_rxtsp_dscpcfg[2];
    uint16_t reg_rxtsp_hbdo_iq[2];
    uint16_t reg_txtsp_dscpcfg[2];
    uint16_t reg_txtsp_hbdo_iq[2];
    int8_t   reg_tbb_gc_corr[2];
    uint8_t  reg_tbb_gc[2];
};
typedef struct lms7002m_state lms7002m_state_t;

struct lms7002m_lpf_params
{
    unsigned rcc;
    unsigned r;
    unsigned c;
    unsigned s5;    // TBB only: 0 - the real pole stage with its capacitors bypassed, 1 .. 256 - on, RCAL_LPFS5 + 1
};
typedef struct lms7002m_lpf_params lms7002m_lpf_params_t;


int lms7002m_create(lldev_t dev, unsigned subdev, unsigned lsaddr, uint32_t lms_ldo_mask, bool txrx_clk, lms7002m_state_t *out);
int lms7002m_destroy(lms7002m_state_t* m);

// Helpers
enum lms7002m_mac_mode {
    LMS7_CH_NONE = 0,
    LMS7_CH_A = 1,
    LMS7_CH_B = 2,
    LMS7_CH_AB = LMS7_CH_A | LMS7_CH_B,
};
typedef enum lms7002m_mac_mode lms7002m_mac_mode_t;
int lms7002m_mac_set(lms7002m_state_t* m, unsigned mac);
// The channel(s) selected now (lms7002m_mac_mode_t)
unsigned lms7002m_mac_get(const lms7002m_state_t* m);

// LimeLight
enum lms7002m_lml_map_options {
    LML_AI = 0,
    LML_AQ = 1,
    LML_BI = 2,
    LML_BQ = 3,
};
struct lms7002m_lml_map {
    uint8_t m[4];
};
typedef struct lms7002m_lml_map lms7002m_lml_map_t;

struct lms7002m_limelight_conf;
int lms7002m_limelight_toggle_ntx(lms7002m_state_t* m, const struct lms7002m_limelight_conf* params);
int lms7002m_limelight_reset(lms7002m_state_t* m);
int lms7002m_limelight_fifo_reset(lms7002m_state_t* m, bool rx, bool tx);
int lms7002m_limelight_l_reset(lms7002m_state_t* m, bool rx, bool tx);

struct lms7002m_limelight_conf {
    uint8_t rxsisoddr : 1;
    uint8_t txsisoddr : 1;
    uint8_t ds_high : 1;
    uint8_t rx_ext_rd_fclk : 1;
    uint8_t rx_lfsr : 1;
    uint8_t rx_tx_dig_loopback : 1;
    uint8_t rx_port : 1; // 0 -- RXPORT=2 & TXPORT=1; 1 -- RXPORT=1 & TXPORT=2

    uint8_t rxdiv;
    uint8_t txdiv;

    // TXTSP clock inversion (CDSN_TXxTSP) and delay (CDS_TXxTSP), set for each channel on
    // its own: the settings that work for A and for B are different
    uint8_t ntxatsp : 1;
    uint8_t ntxbtsp : 1;
    uint8_t txatspdelay;
    uint8_t txbtspdelay;
    uint8_t txlmldelay;
};
typedef struct lms7002m_limelight_conf lms7002m_limelight_conf_t;

int lms7002m_limelight_configure(lms7002m_state_t* m, lms7002m_limelight_conf_t params);
int lms7002m_limelight_map(lms7002m_state_t* m, bool sisol1m, bool sisol2m, lms7002m_lml_map_t l1m, lms7002m_lml_map_t l2m);
int lms7002m_limelight_switch_rx_mode(lms7002m_state_t* m, lms7002m_limelight_conf_t params);
int lms7002m_limelight_toggle_tsp_clk(lms7002m_state_t* m, lms7002m_limelight_conf_t params, uint8_t set);
// Updates TXTSP clock inversion and delay of both channels
int lms7002m_limelight_upd_delay(lms7002m_state_t* m, lms7002m_limelight_conf_t params);

// CGEN
int lms7002m_cgen_disable(lms7002m_state_t* m);
int lms7002m_cgen_tune(lms7002m_state_t* m, unsigned fref, unsigned outfreq, unsigned txdiv_ord);

// SXX
enum lms7002m_sxx_path {
    SXX_RX = 0,
    SXX_TX,
};
typedef enum lms7002m_sxx_path lms7002m_sxx_path_t;

// NOTE: These functios preserve mac
int lms7002m_sxx_disable(lms7002m_state_t* m, lms7002m_sxx_path_t rx);
int lms7002m_sxx_tune(lms7002m_state_t* m, lms7002m_sxx_path_t rx, unsigned fref, unsigned lofreq, bool lochen);

// BIAS
// The bias currents of the chip are set by an on-chip resistor that comes out of the process a few percent off;
// RP_CALIB_BIAS (0 .. 31, 16 after reset, about 1 % a step) trims it
struct lms7002m_bias_rp_cal {
    uint8_t code;      // the code found, and set
    uint8_t code_was;  // the code before
    uint8_t adc_bias;  // reference bias the measurement ADC needed
    uint8_t ref;       // reading of the reference (DAC value)
    uint8_t res;       // reading of the resistor at the code found
    uint8_t res_was;   // reading of the resistor at the code before
};
// Finds the trim with the chip's own measurement ADC: the voltage over the resistor against the 600 mV reference,
// for the code where they are nearest. About 70 ms; needs nothing but the chip powered, no clock.
// -ENOTSUP for a chip without the ADC (MASK 0), -EIO if the ADC gives nothing usable; the code stays as it was then
int lms7002m_bias_rp_calibrate(lms7002m_state_t* m, struct lms7002m_bias_rp_cal *out);
int lms7002m_bias_rp_set(lms7002m_state_t* m, unsigned code);

// XBUF, AFE, LDO
int lms7002m_afe_enable(lms7002m_state_t* m, bool rxa, bool rxb, bool txa, bool txb);
// Powers the RX ADC of the given channel(s) off and on, the rest of the AFE stays as lms7002m_afe_enable() set it
// (an ADC that is off there stays off). The clock of an ADC
// comes back in any of the CGEN periods that make one ADC clock period, so its sampling moment moves against the
// other ADC
int lms7002m_afe_rx_restart(lms7002m_state_t* m, bool rxa, bool rxb);
// The same for the TX DAC(s): the DAC clock and the TXTSP data with it come back in any of the CGEN periods that make
// one sample, which moves that TX against the other one
int lms7002m_afe_tx_restart(lms7002m_state_t* m, bool txa, bool txb);

// DCCAL
int lms7002m_dc_corr_en(lms7002m_state_t* m, bool rxa, bool rxb, bool txa, bool txb);
enum dc_param {
    DC_PARAM_FLAG_Q = 1,
    DC_PARAM_FLAG_B = 2,
    DC_PARAM_FLAG_RX = 4,

    P_TXA_I = 0,
    P_TXA_Q = 1,
    P_TXB_I = 2,
    P_TXB_Q = 3,
    P_RXA_I = 4,
    P_RXA_Q = 5,
    P_RXB_I = 6,
    P_RXB_Q = 7,
};
int lms7002m_dc_corr(lms7002m_state_t* m, unsigned p, int16_t v);

// Runs the chip's DC calibration for the RX channels given and waits for it to end (about 1 ms). The TX half of the
// calibrator is left as it is, so this can be repeated while TX runs. The offset it takes out is the one at the
// moment: LO frequency and RX path decide most of it, it scales with TIA and PGA gain
int lms7002m_dc_corr_rx(lms7002m_state_t* m, bool rxa, bool rxb);
// Value of a calibration DAC (P_TXA_I .. P_RXB_Q); the RX ones go to +-63 and stop there when the offset is larger
int lms7002m_dc_corr_get(lms7002m_state_t* m, unsigned p, int* v);

// CDS
// int lms7002m_cds_set(lms7002m_state_t* m, bool rxalml, bool rxblml);

// This functions is sensible to A/B channel selection
enum lms7002m_xxtsp {
    LMS_TXTSP,
    LMS_RXTSP,
};
typedef enum lms7002m_xxtsp lms7002m_xxtsp_t;

// TSTPs
int lms7002m_rxtsp_dc_corr(lms7002m_state_t* m, bool byp, unsigned wnd);
int lms7002m_xxtsp_bst(lms7002m_state_t* m, lms7002m_xxtsp_t tsp);
int lms7002m_xxtsp_bst_isdone(lms7002m_state_t* m, lms7002m_xxtsp_t tsp, bool* done);
int lms7002m_xxtsp_enable(lms7002m_state_t* m, lms7002m_xxtsp_t tsp, bool enable);
int lms7002m_xxtsp_int_dec(lms7002m_state_t* m, lms7002m_xxtsp_t tsp, unsigned intdec_ord);

// XTSP data generator
enum lms7002m_xxtsp_gen {
    XXTSP_NORMAL,
    XXTSP_DC,
    XXTSP_TONE, // DCI - 0 -- FS, 1 -- -6dbFS; DCQ - 0 -- F/4; 1 -- F/8
};
typedef enum lms7002m_xxtsp_gen lms7002m_xxtsp_gen_t;

int lms7002m_xxtsp_reset(lms7002m_state_t* m, lms7002m_xxtsp_t tsp);
int lms7002m_xxtsp_gen(lms7002m_state_t* m, lms7002m_xxtsp_t tsp, lms7002m_xxtsp_gen_t gen,
                       int16_t dci, int16_t dcq);

int lms7002m_xxtsp_cmix(lms7002m_state_t* m, lms7002m_xxtsp_t tsp, int32_t freq);

// Bypasses every stage of the TSP (mixer, filters, correctors, AGC) in the selected channel(s), or puts back the
// bypasses the configuration asks for. What is configured (lms7002m_xxtsp_cmix() etc.) isn't changed
int lms7002m_xxtsp_bypass(lms7002m_state_t* m, lms7002m_xxtsp_t tsp, bool bypass);

// TSP of the selected channel(s) for a measurement on raw samples: everything bypassed but the mixer, which adds
// fcw / 2^32 of the converter rate to every frequency (in RXTSP before the decimation, in TXTSP after the
// interpolation). Nothing of it goes into the state: lms7002m_xxtsp_cmix() and lms7002m_xxtsp_bypass(false) put back
// what is configured
int lms7002m_xxtsp_test_shift(lms7002m_state_t* m, lms7002m_xxtsp_t tsp, int32_t fcw);

int lms7002m_xxtsp_iq_gcorr(lms7002m_state_t* m, lms7002m_xxtsp_t tsp, unsigned ig, unsigned qg);
int lms7002m_xxtsp_iq_phcorr(lms7002m_state_t* m, lms7002m_xxtsp_t tsp, int acorr);

// RFE
enum lms7002m_rfe_path {
    RFE_NONE = 0,
    RFE_LNAH,
    RFE_LNAL,
    RFE_LNAW,
};
typedef enum lms7002m_rfe_path lms7002m_rfe_path_t;

enum lms7002m_rfe_mode {
    RFE_MODE_DISABLE,
    RFE_MODE_NORMAL,
    RFE_MODE_LOOPBACKRF,
    // RF loopback for measurements between the two channels: as RFE_MODE_LOOPBACKRF, with the inputs of LNAL and
    // LNAW shorted and the loopback amplifier at its default bias (ICT_LOOPB_RFE 12, not 3)
    RFE_MODE_LOOPBACKRF_ISOLATED,
};
typedef enum lms7002m_rfe_mode lms7002m_rfe_mode_t;

int lms7002m_rfe_path(lms7002m_state_t* m, lms7002m_rfe_path_t p, lms7002m_rfe_mode_t mode);

// Powers the RX quadrature generator (the LO divider by two) of the selected channel(s) off and on. It comes back
// in either of its two states: the signal of the channel keeps its phase or turns by 180 degrees. With both
// channels selected the LO is held at the output divider of the SXR meanwhile and both generators are switched in
// the same SPI write. The rest of RFE_0x010C is written as lms7002m_rfe_path() writes it, from the state
int lms7002m_rfe_qgen_restart(lms7002m_state_t* m);

enum lms7002m_rfe_gain {
    RFE_GAIN_LNA,
    RFE_GAIN_TIA,
    RFE_GAIN_RFB,
    RFE_GAIN_NONE, // Do not update gain values, just restore the gains
};
typedef enum lms7002m_rfe_gain lms7002m_rfe_gain_t;

// Attenuation in dB * 10, e.g. for 3dB 30 should be given
int lms7002m_rfe_gain(lms7002m_state_t* m, lms7002m_rfe_gain_t gain, int gainx10, int *goutx10);
// The gain that is set in the selected channel (A when both are), as lms7002m_rfe_gain() takes it: setting what this
// returns gives the same step
int lms7002m_rfe_gain_get(lms7002m_state_t* m, lms7002m_rfe_gain_t gain, int *goutx10);

// TIA feedback and compensation of the selected channel(s) for the TIA gain step tia_gainx10 (0, -30 or -120, as
// lms7002m_rfe_gain() takes it). Kept per step and written with the step that is set, now and whenever the TIA gain
// changes. Until this is called every step has the reset values (CFB 230, CCOMP 12, RCOMP 4)
int lms7002m_rfe_tia_comp(lms7002m_state_t* m, int tia_gainx10, struct lms7002m_tia_comp comp);
int lms7002m_rfe_tia_comp_get(lms7002m_state_t* m, int tia_gainx10, struct lms7002m_tia_comp *comp);
// Main bias current of the TIA of the selected channel(s), ICT_TIAMAIN_RFE 0..31 (2 after reset). More of it makes the
// TIA wider where it is at its limit (high TIA gain, high LO); kept, and written again with the RX path
int lms7002m_rfe_tia_bias(lms7002m_state_t* m, unsigned ict_main);
// The values for a TIA pole at pole_hz before calibration (formulas), and the widest the TIA gets for 0
void lms7002m_rfe_tia_comp_def(unsigned pole_hz, int tia_gainx10, struct lms7002m_tia_comp *comp);

// TRF
enum lms7002m_trf_path {
    TRF_MUTE,
    TRF_B1,
    TRF_B2,
};
typedef enum lms7002m_trf_path lms7002m_trf_path_t;

enum lms7002m_trf_mode {
    TRF_MODE_DISABLE,
    TRF_MODE_NORMAL,
    TRF_MODE_LOOPBACK,
};
typedef enum lms7002m_trf_mode lms7002m_trf_mode_t;

int lms7002m_trf_path(lms7002m_state_t* m,lms7002m_trf_path_t path, lms7002m_trf_mode_t mode);

enum lms7002m_trf_gain {
    TRF_GAIN_PAD,
    TRF_GAIN_LB,
};
typedef enum lms7002m_trf_gain lms7002m_trf_gain_t;

enum lms7002m_lb_loss {
    LB_LOSS_0 = 0,
    LB_LOSS_14 = 14,
    LB_LOSS_21 = 21,
    LB_LOSS_24 = 24,
};

int lms7002m_trf_gain(lms7002m_state_t* m, lms7002m_trf_gain_t gt, int gainx10, int *goutx10);
int lms7002m_trf_gain_lb_off(lms7002m_state_t* m);

// Losses of the TX pad of the selected channel(s) as register codes: the loopback output (L_LOOPB_TXPAD_TRF, 0..3,
// 3 is the highest loss), the linearising and the main stage (LOSS_LIN_TXPAD_TRF and LOSS_MAIN_TXPAD_TRF, 0..31).
// They aren't kept in the state: the next lms7002m_trf_path() or lms7002m_trf_gain() writes its own
int lms7002m_trf_pad_raw(lms7002m_state_t* m, unsigned lb_loss, unsigned loss_lin, unsigned loss_main);

// Powers the LO buffer of the TX mixer of the selected channel(s) off and on: the TX quadrature generator of the
// channel comes back in either of its two states, like the RX one. The rest of TRF_0x0100 is written from the state
int lms7002m_trf_lobuf_restart(lms7002m_state_t* m);

// RBB
enum lms7002m_rbb_path {
    RBB_LBF,
    RBB_HBF,
    RBB_BYP,
    RBB_PDET,
};
typedef enum lms7002m_rbb_path lms7002m_rbb_path_t;
enum lms7002m_rbb_mode {
    RBB_MODE_DISABLE,
    RBB_MODE_NORMAL,
    RBB_MODE_LOOPBACK,
    RBB_MODE_LOOPBACK_ADC,
    // RBB_MODE_EXT_ADC,  TODO
};
typedef enum lms7002m_rbb_mode lms7002m_rbb_mode_t;

int lms7002m_rbb_path(lms7002m_state_t* m, lms7002m_rbb_path_t path, lms7002m_rbb_mode_t mode);

// The gain of the selected channel(s) is kept in rbb[].pga
int lms7002m_rbb_pga(lms7002m_state_t* m, int gainx10);

// R_CTL_LPF_RBB, and RCC_CTL and C_CTL of both ladders (c is cut to 8 bits for the high band one)
int lms7002m_rbb_lpf_raw(lms7002m_state_t* m, lms7002m_lpf_params_t params);

// Calculate default lpf filter parameters before calibration
int lms7002m_rbb_lpf_def(unsigned bw, bool lpf_l, lms7002m_lpf_params_t *params);
// The high band ladder with RCC_CTL at 0, for bandwidths from LMS7002M_RBB_LPFH_WIDE up, where the formula above has it
// at 7: a wider ladder with less of a peak
int lms7002m_rbb_lpfh_flat_def(unsigned bw, lms7002m_lpf_params_t *params);
#define LMS7002M_RBB_LPFH_WIDE 100000000u


// TBB
enum lms7002m_tbb_path {
    TBB_BYP,
    TBB_LAD,
    TBB_HBF,
};
typedef enum lms7002m_tbb_path lms7002m_tbb_path_t;
enum lms7002m_tbb_mode {
    TBB_MODE_DISABLE,
    TBB_MODE_NORMAL,
    TBB_MODE_LOOPBACK,
    TBB_MODE_LOOPBACK_SWAPIQ,
    TBB_MODE_LOOPBACK_DAC,
};
typedef enum lms7002m_tbb_mode lms7002m_tbb_mode_t;

// TBB_BYP: the current amplifier straight into the real pole stage with its capacitors bypassed (BYPLADDER_TBB), no
// filter at all
int lms7002m_tbb_path(lms7002m_state_t* m, lms7002m_tbb_path_t path, lms7002m_tbb_mode_t mode);

// The TX filter for a bandwidth: r is RCAL of the ladder or the high band biquad, c the capacitors (CCAL_LPFLAD_TBB),
// rcc the current amplifier gain (CG_IAMP_TBB)
int lms7002m_tbb_lpf_def(unsigned bw, bool lpf_l, lms7002m_lpf_params_t *params);
// The ladder at its narrowest and the real pole stage on, which takes the corner under what the ladder reaches: for
// bw under LMS7002M_TBB_POLE_MAX. The passband is the pole's: 1 dB down at half the corner, 2 dB at 3/4 of it
int lms7002m_tbb_lpf_pole_def(unsigned bw, lms7002m_lpf_params_t *params);
#define LMS7002M_TBB_POLE_MAX 3400000u
int lms7002m_tbb_lpf_raw(lms7002m_state_t* m, lms7002m_lpf_params_t params);
#define LMS7002M_TBB_CCAL_RESET 16
// Where the analog filters of a bandwidth bw (the sample rate when none is set) are 3 dB down, RX chain and TX
// baseband alike: 0.8 of it, what the digital decimation and interpolation filters pass
#define LMS7002M_LPF_CORNER(bw)   ((unsigned)((bw) / 1.25))
// The ladder is the TX filter up to here, the high band biquad above (it doesn't go under a corner of 26 MHz)
#define LMS7002M_TBB_LAD_MAX 32000000u

// The TX filter with the passband gain the ladder has at RCAL 0 and CG_IAMP cg0, whatever the bandwidth: the current
// amplifier gain for RCAL r of the ladder (lpf_l) or of the high band biquad, the nearest code (1 .. 63)
unsigned lms7002m_tbb_rcc(bool lpf_l, unsigned r, unsigned cg0);

// Correction to the gain the filter asks for, kept for each of the selected channel(s)
int lms7002m_tbb_gain(lms7002m_state_t* m, int8_t gain);

// Turns the TBB and the TRF of the selected channel(s) off or on by their EN_G alone. Paths, filters, gains and the
// LO feed from channel A to channel B (EN_NEXTTX_TRF) stay as they are, and so does the state kept for them. Off
// holds until this is called with true, through lms7002m_trf_path() and lms7002m_tbb_path() as well: they change
// what the channel comes back with. On is what they set: a block that is disabled there stays off
int lms7002m_tx_analog_en(lms7002m_state_t* m, bool en);

// Calibration functions
enum lms7002m_vco_comparator {
    LMS7002M_VCO_LOW = 0,
    LMS7002M_VCO_FAIL = 1,
    LMS7002M_VCO_OK = 2,
    LMS7002M_VCO_HIGH = 3,
};

// RFE - TRF loopback control
lms7002m_trf_path_t lms7002m_trf_from_rfe_path(lms7002m_rfe_path_t rfe_path);

#endif
