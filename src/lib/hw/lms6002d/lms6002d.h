// Copyright (c) 2023-2024 Wavelet Lab
// SPDX-License-Identifier: MIT

#ifndef LMS6002D_H
#define LMS6002D_H

#include <usdr_lowlevel.h>

#define LPF_BANDS 16

struct lms6002d_state {
    lldev_t dev;
    unsigned subdev;
    unsigned lsaddr;

    unsigned fref; //PLL reference frequency

    // uint8_t rxpll_0x25;
    // uint8_t rxfe_0x71;
    // uint8_t rxfe_0x72;
    // uint8_t rxfe_0x75;

    // uint8_t topclk_0x09; // TOP_ENREG - DSM clock & cal clocks
    // uint8_t topclk_0x05; // TOP_ENCFG - TX/RX power down

    uint8_t rclpfcal[LPF_BANDS]; //Calibrated values for LPF

    uint8_t top_encfg;
    uint8_t top_enreg;
    uint8_t rxpll_vco_div_bufsel;
    uint8_t rfe_in1sel_dci;
    uint8_t rfe_gain_lna_sel;
    uint8_t rfe_lomix_glna3;
    uint8_t trf_pa_ctrl;

    uint8_t trf_vga1_gain;
};
typedef struct lms6002d_state lms6002d_state_t;


int lms6002d_create(lldev_t dev, unsigned subdev, unsigned lsaddr, lms6002d_state_t* out);

// Internal VCO+PLL state for fast LO settelment without calibration
typedef struct lms6002_pll_stat {
    uint8_t vco_cap_min;
    uint8_t vco_cap_max;
    uint8_t vco_num;
    uint8_t vco_div;
} lms6002_pll_stat_t;

int lms6002d_tune_pll_stat(lms6002d_state_t* obj, bool tx, unsigned freq, bool mkstat, lms6002_pll_stat_t* pstat);
int lms6002d_tune_pll(lms6002d_state_t* obj, bool tx, unsigned freq);
int lms6002d_disable_pll(lms6002d_state_t* obj, bool tx);

//int lms6002d_rf_enable(lms6002d_state_t* obj, bool tx, bool en);

int lms6002d_trf_enable(lms6002d_state_t* obj, bool en);
int lms6002d_rfe_enable(lms6002d_state_t* obj, bool en);

int lms6002d_rxvga2_enable(lms6002d_state_t* obj, bool en);

int lms6002d_set_bandwidth(lms6002d_state_t* obj, bool tx, unsigned freq);

enum lms6002d_rx_lna_gains {
    RXLNAGAIN_MAX = 3,
    RXLNAGAIN_MID = 2,
    RXLNAGAIN_BYPASS = 1, // For LNA1 & LNA2
    RXLNAGAIN_MAX_LNA3 = 0,
};

int lms6002d_set_rxlna_gain(lms6002d_state_t* obj, unsigned lnag);

int lms6002d_set_rxvga1_gain(lms6002d_state_t* obj, unsigned vga);

// Combined stage1 & stage 2
int lms6002d_set_rxvga2_gain(lms6002d_state_t* obj, unsigned vga);
// Individual satge1 & stage2  lsb = 3dB)
int lms6002d_set_rxvga2ab_gain(lms6002d_state_t* obj, unsigned vga2a, unsigned vga2b);

int lms6002d_set_txvga1_gain(lms6002d_state_t* obj, unsigned vga);
int lms6002d_set_txvga2_gain(lms6002d_state_t* obj, unsigned vga);

int lms6002d_set_rx_extterm(lms6002d_state_t* obj, bool extterm);

enum lms6002d_rx_lna_load {
    RX_LNA_RDLINT_DEFAULT = 0x37, // internal load of LNA1 and LNA2 at power-up (FAQ v1.0r12, 5.27)
    RX_MIX_LOBN_DEFAULT = 3,      // LO bias of the RX mixer at reset
};

// Internal load resistor of LNA1 / LNA2 (RDLINT_LNA, 6 bits) and LO bias of the RX mixer (LOBN_MIX, 4 bits)
int lms6002d_set_rx_lna_load(lms6002d_state_t* obj, unsigned rdlint, unsigned lobn);

enum lms6002d_rx_path {
    RXPATH_OFF = 0,
    RXPATH_LNA1 = 1,
    RXPATH_LNA2 = 2,
    RXPATH_LNA3 = 3,
};

int lms6002d_set_rx_path(lms6002d_state_t* obj, unsigned path);

enum lms6002d_tx_path {
    TXPATH_OFF = 0,
    TXPATH_PA1 = 1,
    TXPATH_PA2 = 2,
    TXPATH_AUX = 3,
};
typedef enum lms6002d_tx_path lms6002d_tx_path_t;

int lms6002d_set_tx_path(lms6002d_state_t* obj, unsigned path);

int lms6002d_set_rxfedc(lms6002d_state_t* obj, int8_t dci, int8_t dcq);
int lms6002d_set_rxfe_ip2corr(lms6002d_state_t* obj, int8_t i, int8_t q);
int lms6002d_set_txvga1_dc(lms6002d_state_t* obj, uint8_t dci, uint8_t dcq);

int lms6002d_cal_lpf(lms6002d_state_t* obj);
int lms6002d_cal_txrxlpfdc(lms6002d_state_t* obj, bool tx);
int lms6002d_cal_vga2(lms6002d_state_t* obj);
int lms6002d_cal_lpf_bandwidth(lms6002d_state_t* obj, unsigned bcode, bool do_tune);


// For TIA calibration
int lms6002d_set_tia_cfb(lms6002d_state_t* obj, uint8_t value);
int lms6002d_set_tia_rfb(lms6002d_state_t* obj, uint8_t value);

int lms6002d_rf_loopback_en(lms6002d_state_t* obj);
int lms6002d_rf_loopback_dis(lms6002d_state_t* obj);

#endif
