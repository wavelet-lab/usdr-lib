// Copyright (c) 2023-2024 Wavelet Lab
// SPDX-License-Identifier: MIT

#ifndef USDR_CTRL_H
#define USDR_CTRL_H

#include <stdint.h>
#include <usdr_port.h>
#include <usdr_lowlevel.h>
#include <math.h>

#include "../dev_param.h"
#include "../hw/lms6002d/lms6002d.h"
#include "../generic_usdr/generic_regs.h"
#include "usdr_pro_fe.h"


enum {
    USDR_MAX_TX_BANDS = 2,
    USDR_MAX_RX_BANDS = 3,
};

#define USDR_RX_AUTO 255
#define USDR_TX_AUTO 255

enum {
    RFIC_LMS6_TX = BIT(0),
    RFIC_LMS6_RX = BIT(1),
};

enum usdrrevs {
    USDR_REV_UNKNOWN = 0,
    USDR_REV_1 = 1,
    USDR_REV_2 = 2,
    USDR_REV_3 = 3,
    USDR_REV_4 = 4,
};

enum usdrgains {
    GAIN_RX_LNA,
    GAIN_RX_VGA1,
    GAIN_RX_VGA2,
    GAIN_RX_VGA2A,
    GAIN_RX_VGA2B,
    GAIN_RX_AUTO,

    GAIN_TX_VGA1,
    GAIN_TX_VGA2,
    GAIN_TX_AUTO,
};

// TX VGA2 of the LMS6002, dB. Its supply power grows fast at the top (about
// 500 mW over gain 0 at 22 and 800 mW at 25), so no gain above USDR_TX_GAIN_NORM
// is set unless the device is created with the `txhighgain` parameter
enum {
    USDR_TX_GAIN_NORM = 22,
    USDR_TX_GAIN_FULL = 25,
};

// What the TX gain follows
enum usdr_tx_level_modes {
    USDR_TX_LEVEL_MANUAL = 0, // TX VGA2 as it was set
    USDR_TX_LEVEL_GAIN,       // A gain over the lowest level of the uSDR Pro front end
    USDR_TX_LEVEL_POWER,      // A CW level at the antenna port of the uSDR Pro front end
};

#define MAX_NCO_STREAMS 2

struct freq_data
{
    opt_u32_t lo[MAX_NCO_STREAMS];
    opt_u32_t bb[MAX_NCO_STREAMS];
};
typedef struct freq_data freq_data_t;


enum {
    AMP_COMP_2CH_3DB = 0,
    AMP_COMP_2CH_0DB = 1,
    AMP_COMP_1CH_3DB = 2,
    AMP_COMP_1CH_0DB = 3,
};


#define IMB_AMPL_MAX 262144
#define IMB_AMPL_MIN -262144

#define IMB_PHASE_MAX 45000
#define IMB_PHASE_MIN -45000

struct imb_data
{
    int32_t ampl;     // AMPL_IMB_MIN  .. AMPL_IMB_MAX
    int32_t pahse;    // IMB_PHASE_MIN .. IMB_PHASE_MAX
    int32_t amp_corr; // Amplitude correction
    int16_t dc_i;
    int16_t dc_q;
};

struct usdr_dev
{
    union {
        lldev_t dev;
    } base;

    subdev_t subdev;
    uint32_t hwid; // Standard harware feature bits
    unsigned hw_board_rev;
    unsigned hw_board_hasmixer;

    unsigned si_vco_div;
    unsigned si_vco_freq;

    lms6002d_state_t lms;
    unsigned refclkpath;
    unsigned fref;

    // Configured stream count
    uint8_t rx_lchans;
    uint8_t tx_lchans;

    uint8_t rx_cfg_path;
    uint8_t tx_cfg_path;

    uint8_t rx_rfic_path;
    uint8_t rx_rfic_lna;
    bool rx_lna_tuned;          // LNA1 on its tuned load (RDLINT_LNA, LOBN_MIX), see _usdr_rx_lna_load_update()
    uint8_t tx_rfic_path;
    uint8_t tx_rfic_band;

    // Gain settings
    uint8_t rx_lna;
    uint8_t rx_vga1;
    uint8_t rx_vga2a;
    uint8_t rx_vga2b;

    // RX auto gain: what was asked for, set again at every RX frequency and input (with the uSDR Pro front end
    // planned over it), until a gain of a single RFIC stage is set
    bool rx_gain_auto;
    unsigned rx_gain_req;
    int rx_gain_actual;
    int16_t rx_fe_gain;    // Gain of the front end setting in use over its attenuator at 18 dB, 0.1 dB

    bool rx_run;
    bool tx_run;
    bool rx_pwren;
    bool tx_pwren;

    bool mexir_en;
    bool vio_boost;
    bool has_rxchain;
    bool has_txchain;

    bool rf_loopback_active;
    bool cal_txlo_dig;
    // Mean of the samples the DC estimator reads with no signal, I and Q in LSB, taken off every cal reading
    double cal_meas_offset[2];

    unsigned rawsamplerate;
    unsigned rxbb_decim;
    unsigned txbb_intr;

    unsigned dac_clk; // Use for NCO offset calculation
    unsigned adc_clk; // Use for NCO offset calculation

    unsigned rx_lo;
    unsigned tx_lo;

    int rx_exten_lo; // Extention LO range by applying NCO-shift
    int tx_exten_lo; // Extention LO range by applying NCO-shift

    unsigned rx_nco_distance; // Maximum distance from LO to the farest NCO
    unsigned tx_nco_distance;
    unsigned rx_minimal_lo;   // Minimal LO to keep VCO lock, 0 -- not probed yet
    unsigned tx_minimal_lo;

    freq_data_t rx_raw;
    freq_data_t tx_raw;

    unsigned mixer_lo;
    unsigned rfic_rx_lo;

    opt_u32_t tx_bw;
    opt_u32_t rx_bw;

    struct imb_data tx_corr;
    struct imb_data rx_corr;

    freq_auto_band_map_t cfg_auto_rx[USDR_MAX_RX_BANDS];
    freq_auto_band_map_t cfg_auto_tx[USDR_MAX_TX_BANDS];

    // Front end of the uSDR Pro
    bool has_pro_fe;
    usdr_pro_fe_t pro_fe;

    uint8_t tx_gain_max;   // Highest TX VGA2 gain that is set, USDR_TX_GAIN_NORM or USDR_TX_GAIN_FULL
    uint8_t tx_level_mode; // One of enum usdr_tx_level_modes
    int tx_level_req;      // The gain (dB) or the level (dBm) asked for in tx_level_mode
    int tx_level_actual;   // What the front end expects to give for it, same unit
};
typedef struct usdr_dev usdr_dev_t;

enum {
    // Use maximum internal interpolation/decimation
    USDR_SR_MAXCONVRATE = 1,
};

int usdr_rfic_streaming_up(struct usdr_dev *d, unsigned dir);
int usdr_rfic_streaming_down(struct usdr_dev *d, unsigned dir);

int usdr_set_samplerate_ex(struct usdr_dev *d,
                           unsigned rxrate, unsigned txrate,
                           unsigned adcclk, unsigned dacclk,
                           unsigned flags);

int usdr_set_rx_port_switch(struct usdr_dev *d, unsigned path);
int usdr_set_tx_port_switch(struct usdr_dev *d, unsigned path);

int usdr_set_lob_freq(struct usdr_dev *d, unsigned freqlob);

int usdr_rfic_fe_set_rxlna(struct usdr_dev *d,
                           const char* lna, bool lb);
int usdr_rfic_fe_set_txlna(struct usdr_dev *d,
                           const char *lna);

enum fe_freq_type {
    FE_FREQ_LO_RX = 0,
    FE_FREQ_LO_TX = 1,
    FE_FREQ_BB_RX = 2,
    FE_FREQ_BB_TX = 3,
};

int usdr_rfic_fe_set_freq(struct usdr_dev *d,
                          enum fe_freq_type type,
                          unsigned chmask,
                          double freq,
                          double *actualfreq);

int usdr_rfic_bb_set_badwidth(struct usdr_dev *d,
                              bool dir_tx,
                              unsigned bw,
                              unsigned* actualbw);

int usdr_rfic_set_gain(struct usdr_dev *d,
                       unsigned gain_type,
                       int gain,
                       int *actualgain);

// Level of a CW tone at the TX antenna port, dBm. The uSDR Pro front end picks its second PA
// and the TX gain of the RFIC for it and keeps to it when the TX frequency or the RFIC output
// changes; -ENODEV on a board without that front end. actual_dbm is the level expected
int usdr_rfic_set_tx_power(struct usdr_dev *d, int level_dbm, int* actual_dbm);

int usdr_ctor(lldev_t dev, subdev_t sub, struct usdr_dev *d);
// pro_fe_params is the `usdrprofe` device parameter for the uSDR Pro front end, NULL for its defaults
int usdr_init(struct usdr_dev *d, int ext_clk, unsigned int ext_fref, const char* pro_fe_params);

int usdr_dtor(struct usdr_dev *d);

int usdr_calib_dc(struct usdr_dev *d, bool rx);

int usdr_gettemp(struct usdr_dev *d, int* temp256);

int usdr_reset_txfex(struct usdr_dev *d);

int usdr_rxdccorr(struct usdr_dev *d, uint64_t *ov);

int usdr_tx_gen_set(usdr_dev_t *d, bool enable, unsigned chanmsk, int16_t i, int16_t q);
int usdr_set_rxdccorr(usdr_dev_t *d, bool enable);

enum {
    USDR_CAL_RXLO = 1,
    USDR_CAL_TXLO = 2,
    USDR_CAL_RXIQIMB = 4,
    USDR_CAL_TXIQIMB = 8,

    USDR_CAL_DUAL_RXLO = 128,
    USDR_CAL_EXT_FB = 256,
    USDR_CAL_COARSE_1 = 512,
    USDR_CAL_COARSE_2 = 1024,
    USDR_CAL_INT_FB = 2048,     // The loopback of the RFIC for the TX calibration also with the uSDR Pro front end
};
int usdr_calibrate(usdr_dev_t *d, unsigned channel, unsigned param, int* sarray);

#ifndef NO_IGPO

enum {
    IGPO_LMS_PWR_LDOEN = BIT(0),
    IGPO_LMS_PWR_RXEN = BIT(1),
    IGPO_LMS_PWR_TXEN = BIT(2),
    IGPO_LMS_PWR_NRESET = BIT(3),
};

enum {
    IGPO_LMS_RST    = 0,
    IGPO_RXMIX_EN   = 1,
    IGPO_TXSW       = 2,
    IGPO_RXSW       = 3,
    IGPO_DSP_RX_CFG = 4,
    IGPO_DSP_TX_CFG = 5,
    IGPO_USB2_CFG   = 6,
    IGPO_BOOSTER    = 7,
    IGPO_LED        = 8,
    IGPO_DCCORR     = 9,

    // No longer used, replaced with direct PHY control
    // IGPO_DSP_RX_CTRL = 10,

    IGPO_FRONT      = 15,
    IGPO_CLKMEAS    = 16,
    IGPO_ENABLE_OSC = 17,

    IGPI_USBS        = 16,
    IGPI_USBS2       = 20,
    IGPI_USBC        = 24,
    IGPI_CLK1PPS     = 28,
    IGPI_TXCLK       = 32,
    IGPI_RXCLK       = 36,

};

int usdr_set_extref(usdr_dev_t *d, bool ext, uint32_t freq);

int usdr_tx_dccorr(usdr_dev_t *d, int16_t i, int16_t q);

// Realign NCO-A / NCO-B to be phase cocherent
int usdr_reset_txnco(struct usdr_dev *d);

int usdr_update_clock(struct usdr_dev *d);
int usdr_txupdate_cal(struct usdr_dev *d);
int usdr_rxupdate_cal(struct usdr_dev *d);
int usdr_update_cal(struct usdr_dev *d, bool rx);

int usdr_tx_iqimb_set(usdr_dev_t* d, int iq_amp_imb, int phase_imb);
int usdr_rx_iqimb_set(usdr_dev_t* d, int iq_amp_imb, int phase_imb);

#endif

#endif
