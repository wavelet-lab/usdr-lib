// Copyright (c) 2023-2024 Wavelet Lab
// SPDX-License-Identifier: MIT

#ifndef LMS7002M_CTRL_H
#define LMS7002M_CTRL_H

#include <stdint.h>
#include <usdr_port.h>
#include <usdr_lowlevel.h>

#include "../dev_param.h"
#include "../hw/lms7002m/lms7002m.h"

#define RFIC_CHANS 2

enum {
    MAX_TX_BANDS = 2,
    MAX_RX_BANDS = 3,
};

enum rfic_lms7_rf_path {
    XSDR_RX_L,
    XSDR_RX_H,
    XSDR_RX_W,

    XSDR_RX_L_TX_B2_LB,  // Loopback activates both RX and TX path in B2 => L configuration
    XSDR_RX_W_TX_B1_LB,
    XSDR_RX_H_TX_B1_LB,

    XSDR_TX_B1,
    XSDR_TX_B2,
    XSDR_TX_W,
    XSDR_TX_H,

    XSDR_RX_AUTO,
    XSDR_TX_AUTO,

    XSDR_RX_ADC_EXT,
};
typedef enum rfic_lms7_rf_path rfic_lms7_rf_path_t;

enum rfic_lms7_gain_types {
    RFIC_LMS7_RX_AUTO_GAIN,
    RFIC_LMS7_RX_LNA_GAIN,
    RFIC_LMS7_RX_TIA_GAIN,
    RFIC_LMS7_RX_PGA_GAIN,
    RFIC_LMS7_RX_LB_GAIN,
    RFIC_LMS7_TX_AUTO_GAIN,
    RFIC_LMS7_TX_PAD_GAIN,
    RFIC_LMS7_TX_LB_GAIN,
    RFIC_LMS7_TX_PGA_GAIN,
};

enum rfic_lms7_tune_types {
    RFIC_LMS7_TUNE_RX_FDD,
    RFIC_LMS7_TUNE_TX_FDD,
    RFIC_LMS7_TX_AND_RX_TDD,
};

enum {
    RFIC_LMS7_TX = BIT(0),
    RFIC_LMS7_RX = BIT(1),
};

struct lms7002_dev;
typedef struct lms7002_dev lms7002_dev_t;

enum sigtype {
    XSDR_TX_LO_CHANGED,
    XSDR_RX_LO_CHANGED,
    XSDR_TX_LNA_CHANGED,
    XSDR_RX_LNA_CHANGED,
};

typedef int (*on_change_signal_t)(lms7002_dev_t *d, enum sigtype t);
typedef int (*on_change_antenna_port_sw_t)(lms7002_dev_t* dev, int direction, unsigned sw);
typedef const lms7002m_lml_map_t (*on_get_lml_portcfg_t)(bool rx, unsigned chs, unsigned flags);

// The RX filter of a channel: one of the two ladders and the pole of the TIA, which moves with the TIA gain step.
// The ladders peak by 2 .. 3 dB under their corner and the TIA pole is what takes that down, so the two are set
// together: the ladder alone is 3 dB down at bw, and the TIA pole is where it makes the whole chain 3 dB down at
// LMS7002_RX_LPF_CORNER(bw), 0.8 of bw. Up to about 0.6 of that corner the chain is then flat
struct lms7002_rx_lpf {
    unsigned bw;                       // as lms7002m_rbb_bandwidth() takes it; 0: never set
    uint8_t path;                      // lms7002m_rbb_path_t
    bool calibrated;                   // measured on this chip, not from the formulas
    unsigned lo;                       // the RX LO it was measured for: the TIA pole moves with the LO frequency
    uint8_t tia_ict;                   // TIA main bias current (ICT_TIAMAIN_RFE), by bandwidth, LO and RX input
    uint8_t rfe;                       // the RX input it is for (lms7002m_rfe_path_t): what hangs on the mixer loads the TIA
    lms7002m_lpf_params_t lad;
    struct lms7002m_tia_comp tia[3];   // for the TIA gain steps 0, -3 and -12 dB
};
enum { LMS7002_RX_LPF_SLOTS = 4 };
// A calibrated set is used within this part of the LO it was found at. The same codes give a corner that is 1.6 dB
// lower at 2 GHz than at 150 MHz (20 MHz of bandwidth, TIA 0 dB): what loads the TIA input through the mixer goes
// with the LO frequency
#define LMS7002_RX_LPF_LO_NEAR(lo, cal_lo)  ((cal_lo) != 0 && (double)(lo) >= 0.9 * (cal_lo) && (double)(lo) <= 1.1 * (cal_lo))
#define LMS7002_RX_LPF_CORNER(bw)   LMS7002M_LPF_CORNER(bw)
// TIA gain steps in the order of lms7002_rx_lpf.tia[], as lms7002m_rfe_gain() takes them
extern const int16_t lms7002_rx_lpf_tia_gains[3];

// The TX filter of a channel: the ladder up to 32 MHz, the high band biquad above; the TX baseband is 3 dB down at
// the same corner as the RX chain, LMS7002_RX_LPF_CORNER(bw). The capacitors (lpf.c) are what a calibration moves: the gain
// stays as it is
struct lms7002_tx_lpf {
    unsigned bw;                       // as lms7002m_tbb_bandwidth() takes it; 0: never set
    uint8_t path;                      // lms7002m_tbb_path_t
    bool calibrated;                   // measured on this chip, not from the formulas
    lms7002m_lpf_params_t lpf;         // as lms7002m_tbb_lpf_raw() takes it
};

struct lms7002_dev
{
    lms7002m_state_t lmsstate;

    // Callbacks
    on_change_antenna_port_sw_t on_ant_port_sw;
    on_get_lml_portcfg_t on_get_lml_portcfg;
    on_change_signal_t on_custom_signal;

    // RFIC state
    uint8_t rx_cfg_path;  // Configuration index in cfg_auto_rx
    uint8_t tx_cfg_path;  // Configuration index in cfg_auto_tx
    uint8_t trf_lb_loss  : 2;
    uint8_t trf_lb_atten : 6;
    //uint8_t rfe_lb_atten;
    uint8_t tx_loss[2]; // TX loss setiing for A & B
    uint8_t rx_gain_auto[2]; // RX auto gain value of A & B plus 1; 0 when the RX gains were set one by one
    // The TX filter (ladder or high band biquad) gets the passband gain the ladder has at RCAL 0 and CG_IAMP tx_tbb_cg0,
    // whatever the bandwidth, CG_IAMP to the nearest code (0: CG_IAMP as lms7002m_tbb_lpf_def() gives it). Set by the
    // board
    uint8_t tx_tbb_cg0;

    struct lms7002_rx_lpf rx_lpf[RFIC_CHANS];   // what is in the chip
    struct lms7002_rx_lpf rx_lpf_cal[RFIC_CHANS][LMS7002_RX_LPF_SLOTS]; // calibrated sets, used again for their bandwidth
    uint8_t rx_lpf_cal_next[RFIC_CHANS];
    struct lms7002_tx_lpf tx_lpf[RFIC_CHANS];   // what is in the chip
    struct lms7002_tx_lpf tx_lpf_cal[RFIC_CHANS][LMS7002_RX_LPF_SLOTS];
    uint8_t tx_lpf_cal_next[RFIC_CHANS];
    bool rx_dc_stale;                  // the TIA bias was changed since the RX DC calibration

    // Stream params
    uint8_t rxcgen_div;
    uint8_t txcgen_div;
    uint8_t rxtsp_div;
    uint8_t txtsp_div;

    uint8_t rx_siso;
    uint8_t tx_siso;

    uint16_t tx_dsp_inter;
    uint16_t rx_dsp_decim;

    rfic_lms7_rf_path_t rx_rfic_path;
    rfic_lms7_rf_path_t tx_rfic_path;

    bool rx_run[RFIC_CHANS];
    bool tx_run[RFIC_CHANS];

    opt_u32_t tx_bw[RFIC_CHANS];
    opt_u32_t rx_bw[RFIC_CHANS];

    opt_u32_t tx_dsp[RFIC_CHANS];
    opt_u32_t rx_dsp[RFIC_CHANS];

    unsigned fref; // Reference clock
    unsigned cgen_clk; // LMS7002 CGEN frequency
    unsigned rx_lo;
    unsigned tx_lo;
    unsigned rx_nco_distance; // Maximum distance from LO to the farest NCO
    unsigned tx_nco_distance;

    lms7002m_limelight_conf_t lml_mode;

    lms7002m_lml_map_t map_rx;
    lms7002m_lml_map_t map_tx;

    unsigned lml_rx_chs;
    unsigned lml_rx_flags;
    unsigned lml_tx_chs;
    unsigned lml_tx_flags;

    freq_auto_band_map_t cfg_auto_rx[MAX_RX_BANDS];
    freq_auto_band_map_t cfg_auto_tx[MAX_TX_BANDS];

    bool rx_lna_lb_active;
};

// Sets the RX filter of the selected channel(s): a calibrated set when there is one for bw, for the RX input in use and
// near the RX LO that is set, the formulas otherwise
int lms7002m_rbb_bandwidth(lms7002_dev_t *d, unsigned bw, bool loopback);
// The formulas; lo is the RX LO (0 when it isn't set yet), rfe the RX input (lms7002m_rfe_path_t)
void lms7002m_rx_lpf_def(unsigned bw, unsigned lo, unsigned rfe, struct lms7002_rx_lpf *f);
// Writes a set into the chip for the selected channel(s) without keeping it
int lms7002m_rx_lpf_write(lms7002_dev_t *d, const struct lms7002_rx_lpf *f, bool loopback);
// Keeps a calibrated set for channel ch (0, 1): lms7002m_rbb_bandwidth() takes it from then on for f->bw near f->lo
int lms7002m_rx_lpf_cal_put(lms7002_dev_t *d, unsigned ch, const struct lms7002_rx_lpf *f);
// Sets the TX filter of the selected channel(s): a calibrated set when there is one for bw, the formulas otherwise
int lms7002m_tbb_bandwidth(lms7002_dev_t *d, unsigned bw, bool loopback);
void lms7002m_tx_lpf_def(unsigned bw, struct lms7002_tx_lpf *f);
int lms7002m_tx_lpf_write(lms7002_dev_t *d, const struct lms7002_tx_lpf *f, bool loopback);
int lms7002m_tx_lpf_cal_put(lms7002_dev_t *d, unsigned ch, const struct lms7002_tx_lpf *f);

int lms7002m_init(lms7002_dev_t* d, lldev_t dev, unsigned subdev, unsigned refclk);



int lms7002m_set_gain(lms7002_dev_t *d,
                     unsigned channel,
                     unsigned gain_type,
                     int gain,
                     double *actualgain);

int lms7002m_fe_set_freq(lms7002_dev_t *d,
                       unsigned channel,
                       unsigned type,
                       double freq,
                       double *actualfreq);

int lms7002m_rfe_set_path(lms7002_dev_t *d,
                          rfic_lms7_rf_path_t path);

int lms7002m_tfe_set_path(lms7002_dev_t *d,
                          rfic_lms7_rf_path_t path);

int lms7002m_fe_set_lna(lms7002_dev_t *d,
                         unsigned channel,
                         unsigned lna);


int lms7002m_bb_set_badwidth(lms7002_dev_t *d,
                             unsigned channel,
                             bool dir_tx,
                             unsigned bw,
                             unsigned* actualbw);

int lms7002m_bb_translate(lms7002_dev_t *d, bool dir_tx, int freq, int32_t* lms_dsp_val);
int lms7002m_bb_set_freq(lms7002_dev_t *d,
                        unsigned channel,
                        bool dir_tx,
                        int64_t freq);

int lms7002m_streaming_down(lms7002_dev_t *d, unsigned dir);

enum rfic_chan_flags {
    RFIC_SWAP_AB = BIT(0),
    RFIC_SWAP_IQ = BIT(1),

    RFIC_LFSR = BIT(12),
    RFIC_DIGITAL_LB = BIT(11),

    // Algo
    RFIC_NO_DC_COMP = BIT(23),
};

int lms7002m_streaming_up(lms7002_dev_t *d, unsigned dir,
                          lms7002m_mac_mode_t rx_chs, unsigned rx_flags,
                          lms7002m_mac_mode_t tx_chs, unsigned tx_flags);


enum {
    XSDR_SR_MAXCONVRATE = 1,
    XSDR_SR_EXTENDED_CGEN = 2,
    XSDR_LML_SISO_DDR_RX = 4,
    XSDR_LML_EXT_FIFOCLK_RX = 8,
    XSDR_LML_EXT_FIFOCLK_TX = 16,
    XSDR_LML_SISO_DDR_TX = 32,
};

int lms7002m_samplerate(lms7002_dev_t *d,
                        unsigned rxrate, unsigned txrate,
                        unsigned adcclk, unsigned dacclk,
                        unsigned flags, const bool rx_port_1,
                        unsigned rx_dec, unsigned tx_int);


enum {
    XSDR_LMLRX_NORMAL = 0,
    XSDR_LMLRX_DIGLOOPBACK = 1,
    XSDR_LMLRX_LFSR = 2,
};

int lms7002m_set_lmlrx_mode(lms7002_dev_t *d, unsigned mode);


// Calibration
int lms7002m_update_bandwidth(lms7002_dev_t *d, bool istx, unsigned bb_rate, bool force_upd);

int lms7002m_set_corr_param(lms7002_dev_t* d, int channel, int corr_type, int value);
int lms7002m_set_tx_testsig(lms7002_dev_t* d, int channel, int32_t freqoffset, unsigned pwr);

// Takes the analog DC offset of the running RX channels out with the chip's calibration; to be repeated after what moves
// the offset (RX LO, RX path). The RX gains are changed for a few ms meanwhile
int lms7002m_rx_dc_calibrate(lms7002_dev_t *d);

// Re-run auto band selection etc. without retuning
int lms7002m_signal_event(lms7002_dev_t *d, enum sigtype t);


int get_antenna_cfg_by_name(const char* name, const freq_auto_band_map_t* maps, unsigned max);
int get_antenna_cfg_by_freq(uint64_t freq, const freq_auto_band_map_t* maps, unsigned max);
int get_antenna_cfg_by_band(unsigned band, const freq_auto_band_map_t* maps, unsigned max);

#endif
