// Copyright (c) 2023-2024 Wavelet Lab
// SPDX-License-Identifier: MIT

#ifndef XSDR_CTRL_H
#define XSDR_CTRL_H

#include <stdint.h>
#include <usdr_port.h>
#include <usdr_lowlevel.h>

#include "../dev_param.h"
#include "../generic_usdr/generic_regs.h"
#include "lms7002m_ctrl.h"
#include "../hw/lms8001/lms8001.h"

#define RFIC_CHANS 2

enum xsdr_devices {
    SSDRPRO_DEV = 0x33,
    //SSDR2_DEV = 0x32,
    SSDR_DEV  = 0x31,
    XSDR_DEV  = 0x30,
    XTRX_DEV  = 0x2e,
};

enum xsdr_lml_phy_modes {
    MODE_INVALID = 0,
    MODE_SHARED_MMCM_RX_TX = 1, // Single MMCM for RX / TX
    MODE_MMCM_TX_ONLY = 2,
    MODE_DUAL_MMCM_RX_TX = 3,
};
typedef enum xsdr_lml_phy_modes xsdr_lml_phy_modes_t;

// ===================================================================
// Frequency       LMS7 DAC/ADC     LML interface        Baseband
// FREF -> CGEN --> /rxcgen_div ---> /rxtsp_div  ---> /rx_host_decim
//          +-----> /txcgen_div ---> /txtsp_div  ---> /tx_host_inter
//
//                   rfic_*            dspfe_*        (user functions)
struct xsdr_dev
{
    lms7002_dev_t base;
    lms8001_state_t lms8;

    uint32_t hwid; // Standard harware feature bits

    uint8_t dsp_rxcfg  : 4;
    uint8_t dsp_txcfg  : 4;

    uint8_t hwchans_rx;
    uint8_t hwchans_tx;

    unsigned s_rx_dec;
    unsigned s_tx_int;
    unsigned s_rxrate;
    unsigned s_txrate;
    unsigned s_adcclk;
    unsigned s_dacclk;
    unsigned s_flags;

    unsigned lms7_lob; // Preferred LMS7 lo if set
    unsigned lms7_rxlo_last;
    unsigned lms7_txlo_last;
    unsigned lms8_switchover_freq;

    uint64_t freq_rxlo; // LMS7 + LMS8
    uint64_t freq_txlo; // LMS7 + LMS8
    int64_t lms8_lo_freq;

    int tx_override_phase;
    int tx_override_phase_iq;
    int rx_override_phase;

    int lmlcal_tx_phase;
    int lmlcal_rx_phase;
    // Counts the LFSR checker shows right after its start, see _xsdr_lfsr_checker_start()
    uint32_t lfsr_base[4];

    bool afe_active;
    bool cfg_srate_siso_rx;
    bool cfg_srate_siso_tx;
    bool siso_sdr_active_rx;

    // Result of the last xsdr_rx_align()
    bool rxal_tsp_equal;
    bool rxal_meas;
    bool rxal_time_ok;
    bool rxal_quad_ok;
    bool rxal_quad_valid;
    int rxal_tau_ps;
    int rxal_quad_deg;
    bool siso_sdr_active_tx;
    bool rx_port_is_1;
    bool mmcm_tx;
    bool mmcm_rx;
    bool mmcm_single;
    bool sep_clkdiv;
    bool pwr_en;
    bool new_rev;
    bool ssdr;
    bool ssdr_pro;
    bool lms8_alive;
    bool lms8_int_mode;
    bool lms8_mode_b;
    bool xilinx_usp;
    bool has_duc_ddc;
    bool exttx;
    bool ssdr_ext_lna;
    bool dump_cal_data;
    bool dpump; //Dual pump data
    union {
        bool pmic_ch145_valid;
        bool dac_old_r5;
    };

    // LMS8001 parameter
    bool lms8_rx_path_active;
    bool lms8_tx_path_active;

    uint32_t lms8_rx_f_switchover;
    uint32_t lms8_tx_f_switchover;
    uint32_t lms8st_loopbw;
    uint32_t lms8st_phasemargin;
    uint32_t lms8st_bwef_1000;
    uint32_t lms8st_flock_n;
    uint32_t lms8st_iq_gen;
    uint32_t lms8st_int_mod;
    uint32_t lms8st_enabled;

    uint8_t meas_cnt;
    // Statistics
    double actual_rx_freq;
    double actual_tx_freq;
};

typedef struct xsdr_dev xsdr_dev_t;

// API
int xsdr_set_samplerate(xsdr_dev_t *d,
                        unsigned rxrate, unsigned txrate,
                        unsigned adcclk, unsigned dacclk);


int xsdr_set_samplerate_ex(xsdr_dev_t *d,
                           unsigned rxrate, unsigned txrate,
                           unsigned adcclk, unsigned dacclk,
                           unsigned flags);

int xsdr_set_rx_port_switch(xsdr_dev_t *d, unsigned path);
int xsdr_set_tx_port_switch(xsdr_dev_t *d, unsigned path);

int xsdr_rfic_streaming_up(xsdr_dev_t *d, unsigned dir,
                           unsigned rx_chs, unsigned rx_flags,
                           unsigned tx_chs, unsigned tx_flags);

int xsdr_rfic_streaming_down(xsdr_dev_t *d, unsigned dir);

int xsdr_rfic_bb_set_freq(xsdr_dev_t *d,
                          unsigned channel,
                          bool dir_tx,
                          int64_t freq);

int xsdr_rfic_bb_set_badwidth(xsdr_dev_t *d,
                              unsigned channel,
                              bool dir_tx,
                              unsigned bw,
                              unsigned* actualbw);

int xsdr_rfic_set_gain(xsdr_dev_t *d,
                       unsigned channel,
                       unsigned gain_type,
                       int gain,
                       double *actualgain);

int xsdr_rfic_fe_set_freq(xsdr_dev_t *d,
                          unsigned channel,
                          unsigned type,
                          double freq,
                          double *actualfreq);

int xsdr_rfic_fe_set_lna(xsdr_dev_t *d,
                         unsigned channel,
                         unsigned lna);

int xsdr_rfic_rfe_set_path(xsdr_dev_t *d,
                           unsigned path);
int xsdr_rfic_tfe_set_path(xsdr_dev_t *d,
                           unsigned path);

int xsdr_rfic_streaming_xflags(xsdr_dev_t *d,
                               unsigned xor_rx_flags,
                               unsigned xor_tx_flags);

// TODO add subdev for chaining
int xsdr_ctor(lldev_t dev, xsdr_dev_t *d);
int xsdr_init(xsdr_dev_t *d);

int xsdr_dtor(xsdr_dev_t *d);

int xsdr_set_extref(xsdr_dev_t *d, bool ext, uint32_t freq);

int xsdr_set_vio(xsdr_dev_t *d, unsigned vio_mv);
int xsdr_set_lms125vdd(xsdr_dev_t *d, unsigned vdd_mv);

// Enable RFIC, no streaming
int xsdr_pwren(xsdr_dev_t *d, bool on);

int xsdr_prepare(xsdr_dev_t *d, bool rxen, bool txen);

int xsdr_gettemp(xsdr_dev_t *d, int* temp256);
int xsdr_gettemp_id(xsdr_dev_t *d, int* id);

enum xsdr_tx_port_cfg_flags {
    MUTE_B = 0,
    MUTE_A = 1,
    SWAP_AB = 2,
};
int xsdr_tx_antennat_port_cfg(xsdr_dev_t *d, unsigned mask);

int xsdr_trim_dac_vctcxo(xsdr_dev_t *d, uint16_t val);

// Calibration helpers
int xsdrcal_set_nco_offset(void* param, int channel, int32_t freqoffset);
int xsdrcal_set_corr_param(void* param, int channel, int corr_type, int value);
int xsdrcal_do_meas_nco_avg(void* param, int channel, unsigned logduration, int *func);
//int (*set_tx_testsig_fs8)(void* param, int channel);

int xsdr_phy_tx_iqsel(xsdr_dev_t *d, uint8_t iqsel);

int xsdr_phy_en_lfsr_generator_mimo(xsdr_dev_t *d, bool en, bool lfsr);
int xsdr_phy_en_lfsr_checker_mimo(xsdr_dev_t *d, bool en);
int xsdr_phy_en_iqab_checker_mimo(xsdr_dev_t *d, bool en);
enum lfsr_cntr_types {
    LFSR_CNTR_SYNC = 0,
    LFSR_CNTR_LOST = 1,
    LFSR_CNTR_BER = 2,
    LFSR_CNTR_IQS = 3,
};

int xsdr_phy_lfsr_mimo_state(xsdr_dev_t *d, int type, uint32_t v[4]);
int xsdr_phy_tune_rx(xsdr_dev_t *d, unsigned val);
int xsdr_clk_debug_info(xsdr_dev_t *d);

int xsdr_hwchans_cnt(xsdr_dev_t *d, bool rx, unsigned chans);

int xsdr_override_drp(xsdr_dev_t *d, lsopaddr_t ls_op_addr,
                      size_t meminsz, void* pin, size_t memoutsz,
                      const void* pout);

int xsdr_config_rcvdly(xsdr_dev_t *d, unsigned type, unsigned val);

int xsdr_bb_loopback(xsdr_dev_t *d);

enum {
    XSDR_CAL_RXLO = 1,
    XSDR_CAL_TXLO = 2,
    XSDR_CAL_RXIQIMB = 4,
    XSDR_CAL_TXIQIMB = 8,

    /* RX A / B alignment: RXTSP pair, ADC clocks, quadrature generators */
    XSDR_CAL_RXALIGN = 16,

    /* RX filter: the ladder and the TIA pole of every TIA gain step for the bandwidth that is set */
    XSDR_CAL_RXLPF = 32,
    /* RX filter: measure and report what is set, change nothing */
    XSDR_CAL_RXLPF_CHECK = 64,
    /* TX filter: the capacitors for the bandwidth that is set, and its check */
    XSDR_CAL_TXLPF = 128,
    XSDR_CAL_TXLPF_CHECK = 1024,
    /* TX filter: with XSDR_CAL_TXLPF, the real pole stage on for bandwidths the ladder doesn't reach (under 3.4 MHz),
       a passband that falls by 1 dB at half the corner; plain XSDR_CAL_TXLPF puts it off again */
    XSDR_CAL_TXLPF_POLE = 2048,

    /* TX is externally feed to TX */
    XSDR_CAL_EXT_FB = 256,

    /* Both channels in one pass, for what can do that (the RX and TX filters) */
    XSDR_CAL_ALLCH = 512,

    XSDR_DONT_SETBACK = 65536,
};

int xsdr_rxdccorr(xsdr_dev_t *d, uint64_t *ov);

int xsdr_usbclk(xsdr_dev_t *d, bool uclk);

int xsdr_calibrate(xsdr_dev_t *d, unsigned channel, unsigned param, int* sarray);

enum {
    XSDR_RXALIGN_CHECK   = 1,   // measure and report, reset nothing
    XSDR_RXALIGN_NO_TSP  = 2,
    XSDR_RXALIGN_NO_TIME = 4,
    XSDR_RXALIGN_NO_QUAD = 8,
};
// Brings the two RX channels to the same sampling time and LO phase state, see xsdr_ctrl.c
int xsdr_rx_align(xsdr_dev_t *d, unsigned param);
// TX A / B alignment (TXTSP pair in time, quadrature generator of TX B) through the RF loopbacks; after the RX one.
// param: XSDR_RXALIGN_CHECK to measure only
int xsdr_tx_align(xsdr_dev_t *d, unsigned param);

// Tunes the RX filter of the channels in chmask (bit 0 A, bit 1 B) for the bandwidth that is set, or with check_only
// measures it; see xsdr_ctrl.c. The result is kept and used whenever that bandwidth is set again
int xsdr_rx_lpf_calibrate(xsdr_dev_t *d, unsigned chmask, bool check_only);
// The TX filter of the channels in chmask, through the baseband loopback: needs TX and RX of a channel running
int xsdr_tx_lpf_calibrate(xsdr_dev_t *d, unsigned chmask, bool check_only, bool pole);

int xsdr_trspi_lms8(xsdr_dev_t *d, uint32_t out, uint32_t* in);

int xsdr_reset_extfe(xsdr_dev_t *d);

// Wait for TXTSP and RXTSP BIST to finish on both channels; leaves MAC at AB
int xsdr_tsp_bist_wait(xsdr_dev_t *d);

// Check TXTSP alignment of running TX channels; fix != 0 resets TXTSP until they're good
int xsdr_check_rxtx_quality(xsdr_dev_t *d, int fix);

#ifndef NO_IGPO

enum {
    IGPO_LMS_PWR_LDOEN = BIT(0),
    IGPO_LMS_PWR_RXEN = BIT(1),
    IGPO_LMS_PWR_TXEN = BIT(2),
    IGPO_LMS_PWR_NRESET = BIT(3),
};

enum {
    IGPO_LMS_PWR    = 0,
    IGPO_CLK_CFG    = 1,
    IGPO_TXSW       = 2,
    IGPO_RXSW       = 3,

    IGPO_CLKMEAS    = 5,
    IGPO_USB2_CFG   = 6,
    IGPO_GPS        = 7,
    IGPO_IOVCCSEL   = 8,
    IGPO_SMSIGIO    = 9,
    IGPO_DSP_RST    = 14,
    IGPO_LMS8_CTRL  = 15,

    IGPO_USB_CLK_EN = 16,
    IGPO_LDOLMS_EN  = 17,
    IGPO_LED        = 18,
    IGPO_PHYCAL     = 19,

    IGPO_DSPCHAIN_RX_PRG = 20,
    IGPO_DSPCHAIN_RX_RST = 21,
    IGPO_DSPCHAIN_TX_PRG = 22,
    IGPO_DSPCHAIN_TX_RST = 23,

};

enum {
    // 0 through 15 are generic
    IGPI_MEAS_RXCLK  = 16,
    IGPI_MEAS_TXCLK  = 20,
    IGPI_CLK1PPS     = 24,
};

#endif

enum {
    SPI_LMS7 = 0,
};


int xsdr_txphase_ovr(xsdr_dev_t *d, unsigned v);
int xsdr_capture_rxiq(xsdr_dev_t* d, uint32_t *cha, uint32_t *chb);


#endif
