// Copyright (c) 2023-2024 Wavelet Lab
// SPDX-License-Identifier: MIT

#include "usdr_ctrl.h"
#include <usdr_logging.h>

#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <limits.h>

#include "../cal/cal_lo_iqimb.h"
#include "../ipblks/streams/sfe_rx_4.h"

#include "../hw/lp8758/lp8758.h"
#include "../hw/tmp114/tmp114.h"
#include "../hw/si5332/si5332.h"
#include "../hw/tps6381x/tps6381x.h"
#include "../hw/pcal6408a/pcal6408a.h"
#include "../ipblks/xlnx_bitstream.h"

#include "../generic_usdr/generic_regs.h"

#include "../ipblks/fgearbox.h"
#include "../ipblks/dc_estim.h"

// Clock configuration
//          rev4/rev3      rev2         rev1
//  port0 - LMS_PLLCLK | RXCLK       | RXCLK
//  port1 - RXCLK      | LMS_PLLCLK  | LMS_PLLCLK
//  port2 - TXCLK      | TXCLK       | TXCLK
//  port3 - MIXER_LO   | MIXER_LO    | MIXER_LO
//  port4 - MGT        | MGT         |  N/A
//  port5 - FPGA_REF   | USB_CLK     |  N/A
//
// RXFE for all revs
//  LNA | range     | balun                | switch pos
//  1   | 0.3 - 2.8 | B0322J5050AHF        | RF1 - 0
//  2   | 1.5 - 3.8 | 3600BL14M050         | RF2 - 1
//  3   | 0.3 - 3.8 | external M.2 port / local mixer
// TXFE for all revs
//  PA  | range     | balun                | switch pos
//  1   |           | B0322J5050AHF        | RF2 - 1
//  2   |           | 3600BL14M050         | RF1 - 0
//
//

enum {
    USDR_INT_REFCLK = 26000000,
    USDR_LO_LOW_RANGE = 250000000,
};

enum usdr_rev000 {
    I2C_BUS_LP8758   = MAKE_LSOP_I2C_ADDR(0, 0, I2C_DEV_PMIC_FPGA),
    I2C_BUS_SI5332A  = MAKE_LSOP_I2C_ADDR(0, 0, I2C_DEV_CLKGEN),
    I2C_BUS_TPS63811 = MAKE_LSOP_I2C_ADDR(0, 0, I2C_DEV_DCDCBOOST),
    I2C_BUS_TEMP     = MAKE_LSOP_I2C_ADDR(0, 0, I2C_DEV_TMP114NB),
    I2C_BUS_GPIO_EXP = MAKE_LSOP_I2C_ADDR(0, 0, I2C_DEV_PCAL6408A_ADDR_VDD),

    I2C_BUS_FRONTEND = MAKE_LSOP_I2C_ADDR(0, 1, 0),

    SPI_LMS6 = 0,
};

enum lms6_vios {
    LMS6_VIO_NORM = 1800,
    LMS6_VIO_BOOST = 1925,
};

enum fpga_phy_regs {
    CFG_REG_RESET = 0,
    CFG_REG_DCCTRL = 1,
    CFG_REG_IQIMB_0 = 2,
    CFG_REG_IQIMB_1 = 3,
    CFG_REG_IQIMB_2 = 4,
    CFG_REG_IQIMB_3 = 5,
    CFG_REG_DC_EST = 6,
    CFG_REG_DC_GEN = 7,
    CFG_REG_NCO0_L = 8,
    CFG_REG_NCO0_H = 9,
    CFG_REG_NCO1_L = 10,
    CFG_REG_NCO1_H = 11,
    CFG_REG_DSP_LD = 64,
};

#define MAKE_PHY_WR_REG(a, w) ((((a) & 0x7f) << 24) | ((w) & 0xffffff))
#define MAKE_PHY_WR_SUB_REG(a, b, w) MAKE_PHY_WR_REG(a, (((b) & 0xff) << 16) | ((w) & 0xffff))
#define MAKE_PHY_RD_REG(a, i) ((((a) & 0x7f) << 24) | ((i) & 0xffffff) | 0x80000000)

// RX chain
// LNA_GAIN -> mixer -> VGA1_GAIN -> lpf -> VGA2_GAIN[a,b] -> adc

// RX gain
enum rxvgas {
    GAIN_TX_VGA2_MIN = 0,
    GAIN_TX_VGA2_MAX = 25,

    GAIN_TX_VGA1_MIN = -35,
    GAIN_TX_VGA1_MAX = -4,

    GAIN_RX_VGA2_MIN = 0,
    GAIN_RX_VGA2_MAX = 30,

    GAIN_RX_VGA1_MIN = 5,
    GAIN_RX_VGA1_MAX = 31,

    GAIN_RX_LNA_MAX = 6,
    GAIN_RX_LNA_MID = 3,
    GAIN_RX_LNA_MIN = 0,


    GAIN_RX_AUTO_MIN = 0,
    GAIN_RX_AUTO_MAX = 85,
};

enum pllfreq {
    PLL_MIN = 23,
    PLL_MAX = 41,
};

enum {
    USDR_ENABLE_EXT_MIXER = 2,
};

enum sigtype {
    USDR_TX_LO_CHANGED,
    USDR_RX_LO_CHANGED,
    USDR_TX_LNA_CHANGED,
    USDR_RX_LNA_CHANGED,
    USDR_SAMPLERATE_CHANGED,
};

// Gain steps of the RX LNA codes GAIN_RX_AUTO takes in turn, in 0.1 dB, against the RX frequency in MHz (at the antenna port):
// step1_10db from the first code to the second, step2_10db from the second to the third. One table per RFIC input, since
// LNA1, LNA2 and LNA3 differ, and LNA1 with each of its loads (see _usdr_rx_lna_load_update())
struct gain_interpolator_lut {
    uint16_t freqmhz;
    uint8_t step1_10db;
    uint8_t step2_10db;
};

// W and H: G_LNA bypass -> mid -> max, measured on a uSDR rev3 without the Pro front end with a -65 dBm tone on the RF port
// (usdr_pro_fe_rx_data/lnasteps.py and lnasteptab.py)
// LNA1 (W), the chip's LNA load (RDLINT_LNA 0x37, LOBN_MIX 3): bypass -> mid, mid -> max
static const struct gain_interpolator_lut s_lna_gains_w[] = {
    { 230, 179, 54 },
    { 250, 177, 74 },
    { 275, 176, 92 },
    { 300, 179, 82 },
    { 325, 176, 84 },
    { 350, 171, 79 },
    { 375, 168, 79 },
    { 400, 168, 77 },
    { 425, 168, 76 },
    { 450, 170, 74 },
    { 475, 181, 76 },
    { 500, 183, 73 },
    { 600, 184, 59 },
    { 700, 165, 60 },
    { 800, 142, 62 },
    { 900, 132, 62 },
    { 1000, 140, 57 },
    { 1100, 152, 50 },
    { 1200, 143, 51 },
    { 1300, 120, 54 },
    { 1400, 108, 54 },
    { 1500, 100, 53 },
    { 1600, 94, 52 },
    { 1700, 109, 47 },
    { 1800, 111, 47 },
    { 1900, 86, 51 },
    { 2000, 62, 51 },
    { 2100, 68, 48 },
    { 2200, 95, 44 },
    { 2300, 99, 43 },
    { 2400, 86, 46 },
    { 2500, 73, 48 },
    { 2600, 62, 49 },
    { 2700, 50, 47 },
    { 2800, 63, 45 },
    { 2900, 62, 47 },
    { 3000, 47, 48 },
    { 3100, 31, 49 },
    { 3200, 24, 48 },
    { 3300, 22, 45 },
    { 3400, 39, 46 },
    { 3500, 39, 47 },
    { 3600, 31, 48 },
    { 3700, 16, 49 },
    { 3800, 7, 47 },
    { 3850, 6, 47 },
};

// LNA1 (W), the tuned load (RDLINT_LNA 0x2C, LOBN_MIX 15): bypass -> mid, mid -> max
static const struct gain_interpolator_lut s_lna_gains_w_tuned[] = {
    { 230, 113, 52 },
    { 250, 111, 52 },
    { 275, 112, 62 },
    { 300, 111, 65 },
    { 325, 103, 71 },
    { 350, 102, 69 },
    { 375, 101, 70 },
    { 400, 101, 69 },
    { 425, 103, 67 },
    { 450, 107, 67 },
    { 475, 119, 72 },
    { 500, 122, 68 },
    { 600, 124, 59 },
    { 700, 110, 58 },
    { 800, 93, 62 },
    { 900, 87, 62 },
    { 1000, 99, 59 },
    { 1100, 119, 53 },
    { 1200, 106, 53 },
    { 1300, 87, 57 },
    { 1400, 72, 57 },
    { 1500, 67, 56 },
    { 1600, 66, 55 },
    { 1700, 79, 51 },
    { 1800, 84, 50 },
    { 1900, 63, 54 },
    { 2000, 40, 56 },
    { 2100, 49, 52 },
    { 2200, 72, 47 },
    { 2300, 80, 47 },
    { 2400, 71, 50 },
    { 2500, 58, 51 },
    { 2600, 44, 52 },
    { 2700, 35, 51 },
    { 2800, 48, 49 },
    { 2900, 51, 51 },
    { 3000, 36, 53 },
    { 3100, 21, 51 },
    { 3200, 15, 51 },
    { 3300, 11, 51 },
    { 3400, 27, 50 },
    { 3500, 30, 50 },
    { 3600, 18, 52 },
    { 3700, 4, 53 },
    { 3800, 0, 51 },
    { 3850, 0, 51 },
};

// LNA2 (H), the chip's LNA load: bypass -> mid, mid -> max
static const struct gain_interpolator_lut s_lna_gains_h[] = {
    { 230, 179, 86 },
    { 250, 173, 85 },
    { 275, 175, 77 },
    { 300, 175, 82 },
    { 325, 174, 90 },
    { 350, 173, 80 },
    { 375, 167, 78 },
    { 400, 172, 78 },
    { 425, 172, 75 },
    { 450, 168, 82 },
    { 475, 169, 76 },
    { 500, 163, 77 },
    { 600, 158, 75 },
    { 700, 154, 73 },
    { 800, 147, 71 },
    { 900, 146, 70 },
    { 1000, 144, 68 },
    { 1100, 148, 65 },
    { 1200, 157, 59 },
    { 1300, 162, 54 },
    { 1400, 162, 50 },
    { 1500, 167, 46 },
    { 1600, 168, 42 },
    { 1700, 165, 42 },
    { 1800, 154, 45 },
    { 1900, 139, 48 },
    { 2000, 118, 52 },
    { 2100, 111, 50 },
    { 2200, 122, 47 },
    { 2300, 115, 50 },
    { 2400, 103, 52 },
    { 2500, 93, 53 },
    { 2600, 83, 54 },
    { 2700, 68, 54 },
    { 2800, 66, 50 },
    { 2900, 82, 48 },
    { 3000, 80, 51 },
    { 3100, 66, 53 },
    { 3200, 49, 53 },
    { 3300, 38, 51 },
    { 3400, 48, 47 },
    { 3500, 65, 46 },
    { 3600, 68, 48 },
    { 3700, 58, 51 },
    { 3800, 45, 51 },
    { 3850, 43, 50 },
};

// L: LNA3 has no bypass (G_LNA 00, 01 and 11 all give its full gain, within 0.2 dB), so its codes are mid -> max and there is
// no second step. Measured through the LF port of a uSDR rev3 without the Pro front end at the input frequency in MHz, VGA1 5 dB,
// a -35 dBm tone (usdr_pro_fe_rx_data/lms_lnasteps_l.jsonl). With VGA1 30 dB the step reads 1..2 dB less below 30 MHz, where
// the board's own lines at 1.5..3.5 MHz already compress the chain at that gain
static const struct gain_interpolator_lut s_lna_gains_l[] = {
    { 2, 51, 0 },
    { 5, 53, 0 },
    { 10, 54, 0 },
    { 20, 56, 0 },
    { 30, 60, 0 },
    { 40, 63, 0 },
    { 50, 61, 0 },
    { 60, 60, 0 },
    { 70, 60, 0 },
    { 80, 61, 0 },
    { 90, 57, 0 },
    { 100, 56, 0 },
    { 110, 55, 0 },
    { 120, 54, 0 },
    { 130, 54, 0 },
    { 140, 55, 0 },
    { 150, 57, 0 },
    { 160, 57, 0 },
    { 170, 58, 0 },
    { 180, 58, 0 },
    { 190, 58, 0 },
    { 200, 58, 0 },
    { 210, 57, 0 },
    { 220, 57, 0 },
    { 230, 57, 0 },
};

// The hold of GAIN_RX_AUTO's LNA steps on LNA1 and LNA2 (_usdr_rx_auto_rfic()): the dB of VGA1 after each LNA step with which the
// chain is at most 1 dB into compression when the ADC reads -6 dBFS, against the RX frequency in MHz. The RFIC's own: measured
// on a uSDR Pro with its front end on the attenuator input at 0 dB, where the front end is passive and the RFIC sees the RX port
// (usdr_pro_fe_rx_data/rx_ladder_an.json, gen_rxgain_tab.py), with the chip's LNA1 load; the tuned load of the uSDR (from 700 MHz)
// has less LNA gain and compresses later, so it holds more than it needs. RF_H from 2565 MHz, RF_W below. LNA3 has a single
// step and no hold. With the Pro front end planning the gain the hold is that of the plan (usdr_pro_fe_rx_gain_plan())
struct rx_lna_hold {
    uint16_t freqmhz;
    uint8_t hold;
};

// generated by usdr_pro_fe_rx_data/gen_rxgain_tab.py
static const struct rx_lna_hold s_rx_lna_hold[] = {
    {  230,  9 }, {  250,  8 }, {  375,  4 }, {  500,  2 }, {  625,  2 }, {  750,  3 }, {  875,  3 }, { 1000,  2 },
    { 1125,  1 }, { 1250,  2 }, { 1377,  0 }, { 1500,  0 }, { 1625,  0 }, { 1750,  1 }, { 1875,  2 }, { 2000,  1 },
    { 2125,  0 }, { 2250,  1 }, { 2375,  0 }, { 2500,  0 }, { 2625,  1 }, { 2750,  2 }, { 2875,  2 }, { 3000,  2 },
    { 3125,  3 }, { 3250,  3 }, { 3375,  3 }, { 3500,  3 }, { 3625,  4 }, { 3750,  5 }, { 3850,  5 },
};

static void _interpolate_lna_gains(const struct gain_interpolator_lut *lut, unsigned cnt, unsigned freq,
                                   unsigned *step1, unsigned *step2)
{
    if (freq < lut[0].freqmhz)
        freq = lut[0].freqmhz;
    else if (freq > lut[cnt - 1].freqmhz)
        freq = lut[cnt - 1].freqmhz;

    unsigned i;
    for (i = 1; i < cnt - 1; i++) {
        if (lut[i].freqmhz >= freq)
            break;
    }

    int imhz = (freq - lut[i - 1].freqmhz);
    int dmhz = (lut[i].freqmhz - lut[i - 1].freqmhz);
    *step1 = (int)(lut[i].step1_10db - lut[i - 1].step1_10db) * imhz / dmhz + lut[i - 1].step1_10db;
    *step2 = (int)(lut[i].step2_10db - lut[i - 1].step2_10db) * imhz / dmhz + lut[i - 1].step2_10db;
}

// LNA1 of a uSDR without the Pro front end, from 700 MHz up: a lower internal LNA load (RDLINT_LNA) and a higher LO bias of the
// mixer (LOBN_MIX) take the noise figure down by 6..9 dB at 2..2.9 GHz, 1..2 dB at 1.1..1.75 GHz and 2..4 dB at 0.75..1 GHz
// for 1..2, 2..3.5 and 4..8 dB less LNA gain (usdr_pro_fe_rx_data/lnacombo2.py, 50 ohm source). Below 700 MHz the chip's
// load does as well or better. LNA1 behind the Pro front end was not measured with it and keeps the chip's load
enum {
    USDR_RX_LNA1_TUNED_MIN_HZ = 700000000,
    USDR_RX_LNA1_TUNED_RDLINT = 0x2C,
    USDR_RX_LNA1_TUNED_LOBN = 15,
};

static int _usdr_rx_lna_load_update(usdr_dev_t *d)
{
    bool tuned = !d->has_pro_fe && d->rx_rfic_lna == RXPATH_LNA1 && d->rx_lo >= USDR_RX_LNA1_TUNED_MIN_HZ;
    if (tuned == d->rx_lna_tuned)
        return 0;

    int res = lms6002d_set_rx_lna_load(&d->lms,
                                       tuned ? USDR_RX_LNA1_TUNED_RDLINT : RX_LNA_RDLINT_DEFAULT,
                                       tuned ? USDR_RX_LNA1_TUNED_LOBN : RX_MIX_LOBN_DEFAULT);
    if (res)
        return res;

    d->rx_lna_tuned = tuned;
    USDR_LOG("UDEV", USDR_LOG_INFO, "%s: RX LNA load %s\n", lowlevel_get_devname(d->base.dev), tuned ? "tuned" : "default");
    return 0;
}

// LNA gain steps of the RFIC input in use at the RX frequency
static void _usdr_rx_lna_steps(const usdr_dev_t *d, unsigned *step1, unsigned *step2)
{
    unsigned fmhz = d->rx_lo / 1000000;

    switch (d->rx_rfic_lna) {
    case RXPATH_LNA2:
        _interpolate_lna_gains(s_lna_gains_h, SIZEOF_ARRAY(s_lna_gains_h), fmhz, step1, step2);
        break;
    case RXPATH_LNA3:
        _interpolate_lna_gains(s_lna_gains_l, SIZEOF_ARRAY(s_lna_gains_l), fmhz, step1, step2);
        break;
    default:
        if (d->rx_lna_tuned) {
            _interpolate_lna_gains(s_lna_gains_w_tuned, SIZEOF_ARRAY(s_lna_gains_w_tuned), fmhz, step1, step2);
        } else {
            _interpolate_lna_gains(s_lna_gains_w, SIZEOF_ARRAY(s_lna_gains_w), fmhz, step1, step2);
        }
        break;
    }
}

// Hold of GAIN_RX_AUTO's LNA steps on the RFIC input in use at the RX frequency: between two points the larger of the two, outside
// them the nearest; none on LNA3 and before the RX frequency is set
static unsigned _usdr_rx_lna_hold(const usdr_dev_t *d)
{
    const unsigned cnt = SIZEOF_ARRAY(s_rx_lna_hold);
    unsigned fmhz = d->rx_lo / 1000000;
    unsigned i;

    if (d->rx_rfic_lna == RXPATH_LNA3 || d->rx_lo == 0)
        return 0;
    if (fmhz <= s_rx_lna_hold[0].freqmhz)
        return s_rx_lna_hold[0].hold;
    for (i = 1; i < cnt; i++) {
        if (fmhz <= s_rx_lna_hold[i].freqmhz) {
            unsigned a = s_rx_lna_hold[i - 1].hold, b = s_rx_lna_hold[i].hold;
            return (fmhz == s_rx_lna_hold[i].freqmhz || b > a) ? b : a;
        }
    }
    return s_rx_lna_hold[cnt - 1].hold;
}

// G_LNA code for the LNA index 0, 1, 2 of GAIN_RX_AUTO. LNA3 has no bypass: G_LNA 01 is the bypass of LNA1 and LNA2 and gives
// LNA3 its full gain, so LNA3 goes mid, then max
static unsigned _usdr_rx_lna_code(const usdr_dev_t *d, unsigned idx)
{
    if (d->rx_rfic_lna == RXPATH_LNA3)
        return (idx == 0) ? RXLNAGAIN_MID : RXLNAGAIN_MAX;

    return (idx == 0) ? RXLNAGAIN_BYPASS : (idx == 1) ? RXLNAGAIN_MID : RXLNAGAIN_MAX;
}

static int8_t _lms6002d_rxvga1_db_to_int(double db)
{
    if (db < 5)
        db = 5;
    else if (db > 30)
        db = 30.17;

    return (int8_t)(127.5 - 127 / pow(10, (db - 5) / 20));
}

static int get_antenna_cfg_by_name(const char* name, const freq_auto_band_map_t* maps, unsigned max)
{
    for (unsigned i = 0; i < max; i++) {
        if (strcasecmp(name, maps[i].name0) == 0)
            return i;
        if (strcasecmp(name, maps[i].name1) == 0)
            return i;
    }

    return -1;
}

static int get_antenna_cfg_by_freq(unsigned freq, const freq_auto_band_map_t* maps, unsigned max)
{
    unsigned i;
    for (i = 0; i < max - 1; i++) {
        if (freq < maps[i].stop_freq)
            return i;
    }

    return i;
}

#if 0   //unused, DO NOT DELETE
static int get_antenna_cfg_by_band(unsigned band, const freq_auto_band_map_t* maps, unsigned max)
{
    for (unsigned i = 0; i < max; i++) {
        if (maps[i].band == band)
            return i;
    }

    return -1;
}
#endif

static int dev_gpo_set(lldev_t dev, unsigned bank, unsigned data)
{
    return lowlevel_reg_wr32(dev, 0, 0, ((bank & 0x7f) << 24) | (data & 0xff));
}

// Enable of the external RX mixer. It is active low on the board with the
// uSDR Pro front end and active high on the others
static int _usdr_rx_mixer_en(usdr_dev_t *d, bool en)
{
    return dev_gpo_set(d->base.dev, IGPO_RXMIX_EN, (en != d->has_pro_fe) ? 1 : 0);
}

static int dev_gpi_get32(lldev_t dev, unsigned bank, unsigned* data)
{
    return lowlevel_reg_rd32(dev, 0, 16 + (bank / 4), data);
}

static int _usdr_set_lna_rx(usdr_dev_t *d, unsigned cfg_idx)
{
    const freq_auto_band_map_t* cfg = &d->cfg_auto_rx[cfg_idx];
    unsigned band = cfg->band;
    unsigned txlbband = 0;
    int res;

    d->rx_cfg_path = cfg_idx;

    USDR_LOG("UDEV", USDR_LOG_INFO, "%s: Set RX band to %d (%s/%s) %s [TXLB:%d => ATEEN=%d,%d]\n",
             lowlevel_get_devname(d->base.dev), band,
             cfg->name0, cfg->name1,
             /* d->rx_lna_lb_active ? "loopback enabled" : */ "",
             txlbband, 0, 0 /* d->trf_lb_atten, d->trf_lb_loss */ );

    res = lms6002d_set_rx_path(&d->lms, ((d->rx_rfic_lna = band)));
    if (res)
        return res;

    if (d->has_pro_fe) {
        // RF_W is LNA1 and RF_H is LNA2; LNA3 is behind the up-converter mixer
        res = usdr_pro_fe_rfic_rx_set(&d->pro_fe,
                                      band == RXPATH_LNA1 ? USDR_PRO_FE_RFIC_RX_W :
                                      band == RXPATH_LNA2 ? USDR_PRO_FE_RFIC_RX_H : USDR_PRO_FE_RFIC_RX_L);
        if (res)
            return res;
    }

    res = _usdr_rx_lna_load_update(d);
    if (res)
        return res;

    return usdr_set_rx_port_switch(d, /*d->rx_lna_lb_active ? cfg->swlb :*/ cfg->sw);
}

static int _usdr_set_nco(usdr_dev_t *d, bool rx, unsigned nco_num, double freq)
{
    unsigned raw_rate = (rx) ? d->adc_clk : d->dac_clk;
    double rel_f = freq / raw_rate; // [-1 .. 1]
    if ((rel_f > 1) || (rel_f < -1)) {
        USDR_LOG("UDEV", USDR_LOG_WARNING, "NCO_%s_%d: Frequency %.0f is out of ADC/DAC range %u!\n",
                 rx ? "RX" : "TX", nco_num, freq, raw_rate);

        rel_f = -1;
    }
    int32_t nco_freq = rel_f * INT_MAX;
    nco_freq <<= 1;
    unsigned reg = rx ? REG_CFG_PHY_0 : REG_CFG_PHY_1;
    unsigned off = 8 + 2 * nco_num;
    int res = 0;

    res = res ? res : lowlevel_reg_wr32(d->base.dev, 0, reg, ((off + 0) << 24) | (nco_freq & 0xffff));
    res = res ? res : lowlevel_reg_wr32(d->base.dev, 0, reg, ((off + 1) << 24) | ((nco_freq >> 16) & 0xffff));

    // Reset NCOs
    res = res ? res : lowlevel_reg_wr32(d->base.dev, 0, reg, (0 << 24) | (1 << 8));
    res = res ? res : lowlevel_reg_wr32(d->base.dev, 0, reg, (0 << 24) | (0 << 8));

    USDR_LOG("UDEV", USDR_LOG_WARNING, "NCO_%s_%d: Set to %.3f KHz -- %0.3f %08x -- rate: %.3f MSPS\n",
             rx ? "RX" : "TX", nco_num, rel_f * raw_rate / 1.0e3, rel_f, nco_freq, raw_rate / 1e6);
    return res;
}

enum {
    CFG_REG_DC_GEN_CTRL = 0,
    CFG_REG_DC_GEN_AI = 4,
    CFG_REG_DC_GEN_AQ = 5,
    CFG_REG_DC_GEN_BI = 6,
    CFG_REG_DC_GEN_BQ = 7,
};

int usdr_tx_gen_set(usdr_dev_t *d, bool enable, unsigned chanmsk, int16_t i, int16_t q)
{
    int res = 0;
    res = res ? res : lowlevel_reg_wr32(d->base.dev, 0, REG_CFG_PHY_1, MAKE_PHY_WR_SUB_REG(CFG_REG_DC_GEN, CFG_REG_DC_GEN_CTRL, enable ? 1 : 0));
    if (!enable)
        return res;

    if (chanmsk & 1) {
        res = res ? res : lowlevel_reg_wr32(d->base.dev, 0, REG_CFG_PHY_1, MAKE_PHY_WR_SUB_REG(CFG_REG_DC_GEN, CFG_REG_DC_GEN_AI, i));
        res = res ? res : lowlevel_reg_wr32(d->base.dev, 0, REG_CFG_PHY_1, MAKE_PHY_WR_SUB_REG(CFG_REG_DC_GEN, CFG_REG_DC_GEN_AQ, q));
    }
    if (chanmsk & 2) {
        res = res ? res : lowlevel_reg_wr32(d->base.dev, 0, REG_CFG_PHY_1, MAKE_PHY_WR_SUB_REG(CFG_REG_DC_GEN, CFG_REG_DC_GEN_BI, i));
        res = res ? res : lowlevel_reg_wr32(d->base.dev, 0, REG_CFG_PHY_1, MAKE_PHY_WR_SUB_REG(CFG_REG_DC_GEN, CFG_REG_DC_GEN_BQ, q));
    }
    return res;
}

static int _usdr_tx_level_apply(usdr_dev_t *d);
static int _usdr_rx_gain_apply(usdr_dev_t *d);

static int _usdr_set_lna_tx(usdr_dev_t *d, unsigned cfg_idx)
{
    const freq_auto_band_map_t* cfg = &d->cfg_auto_tx[cfg_idx];
    unsigned band = cfg->band;
    int res;
    d->tx_cfg_path = cfg_idx;

    USDR_LOG("XDEV", USDR_LOG_INFO, "%s: Set TX band to %d (%s/%s)\n",
             lowlevel_get_devname(d->base.dev), band, cfg->name0, cfg->name1);

    res = lms6002d_set_tx_path(&d->lms, ((d->tx_rfic_band = band)));
    if (res)
        return res;

    if (d->has_pro_fe) {
        // PA2 of the LMS6002 (tx path H) is the high band output the front end has its first PA on
        res = usdr_pro_fe_rfic_tx_set(&d->pro_fe, band == TXPATH_PA2 ? USDR_PRO_FE_RFIC_TX_HIGH : USDR_PRO_FE_RFIC_TX_LOW);
        if (res)
            return res;
    }

    res = usdr_set_tx_port_switch(d, /* d->rx_lna_lb_active ? cfg->swlb :*/ cfg->sw);

    // Another RFIC output has another level: plan the TX gain or level asked for again
    return res ? res : _usdr_tx_level_apply(d);
}

static int _usdr_pwr_state(usdr_dev_t *d, bool tx, bool enable)
{
    int res = 0;

    if ((tx) && (d->tx_pwren != enable)) {
        res = lms6002d_trf_enable(&d->lms, enable);
        d->tx_pwren = enable;
        USDR_LOG("UDEV", USDR_LOG_INFO, "TX POWER %d\n", d->tx_pwren);
        usleep(25000);

    } else if ((!tx) && (d->rx_pwren != enable)) {
        res = lms6002d_rfe_enable(&d->lms, enable);
        d->rx_pwren = enable;
        USDR_LOG("UDEV", USDR_LOG_INFO, "RX POWER %d\n", d->rx_pwren);

        res = res ? res : lms6002d_rxvga2_enable(&d->lms, enable);
        usleep(25000);
    }

    return res;
}

static int _usdr_signal_event(usdr_dev_t *d, enum sigtype t)
{
    int res = 0;
    int cfgidx;

    switch (t) {
    case USDR_RX_LO_CHANGED:
        _usdr_pwr_state(d, false, true);
        if (d->has_pro_fe) {
            // The front end takes its filter for the new frequency. It may end at another RFIC input, asked for below
            res = usdr_pro_fe_rx_freq_set(&d->pro_fe, d->rx_lo);
        }
        // fallthrough
    case USDR_RX_LNA_CHANGED:
        if (d->rx_rfic_path == USDR_RX_AUTO) {
            cfgidx = get_antenna_cfg_by_freq(d->rx_lo, d->cfg_auto_rx, USDR_MAX_RX_BANDS);
            if (d->has_pro_fe) {
                // The filter of the Pro front end, selected or taken for the frequency, ends at one RFIC input
                unsigned fe_rx = usdr_pro_fe_rfic_rx_needed(&d->pro_fe);
                unsigned fe_band = (fe_rx == USDR_PRO_FE_RFIC_RX_W) ? RXPATH_LNA1 :
                                   (fe_rx == USDR_PRO_FE_RFIC_RX_H) ? RXPATH_LNA2 : RXPATH_LNA3;
                for (unsigned i = 0; fe_rx != USDR_PRO_FE_RFIC_RX_NONE && i < USDR_MAX_RX_BANDS; i++) {
                    if (d->cfg_auto_rx[i].band == fe_band) {
                        cfgidx = i;
                        break;
                    }
                }
            }
            USDR_LOG("UDEV", USDR_LOG_INFO, "%s: Auto RX band selection: %s\n",
                        lowlevel_get_devname(d->base.dev), d->cfg_auto_rx[cfgidx].name0);

            res = (res) ? res : _usdr_set_lna_rx(d, cfgidx);
        }
        // A fixed RX input keeps its band, but the load of LNA1 follows the frequency
        res = (res) ? res : _usdr_rx_lna_load_update(d);
        // The RX auto gain for the new frequency or input
        res = (res) ? res : _usdr_rx_gain_apply(d);
        return res;
    case USDR_TX_LO_CHANGED:
        _usdr_pwr_state(d, true, true);
        if (d->has_pro_fe) {
            // The TX filter for the new frequency, before the level is planned there
            res = usdr_pro_fe_tx_freq_set(&d->pro_fe, d->tx_lo);
        }
        // fallthrough
    case USDR_TX_LNA_CHANGED:
        if (d->tx_rfic_path == USDR_TX_AUTO) {
            cfgidx = get_antenna_cfg_by_freq(d->tx_lo, d->cfg_auto_tx, USDR_MAX_TX_BANDS);
            USDR_LOG("UDEV", USDR_LOG_INFO, "%s: Auto TX band selection: %s\n",
                        lowlevel_get_devname(d->base.dev), d->cfg_auto_tx[cfgidx].name0);

            res = (res) ? res : _usdr_set_lna_tx(d, cfgidx);
        } else if (t == USDR_TX_LO_CHANGED) {
            // The RFIC output stays, the level of the front end at the new frequency does not
            res = (res) ? res : _usdr_tx_level_apply(d);
        }
        return res;

    case USDR_SAMPLERATE_CHANGED:
        if (d->mexir_en && (d->cfg_auto_rx[d->rx_cfg_path].band == RXPATH_LNA3)) {
            d->rfic_rx_lo = d->mixer_lo + d->rx_lo;
            USDR_LOG("UDEV", USDR_LOG_ERROR, "%s: RX LO corrected to %.3f -> %.3f Mhz (LNB = %.3f)\n",
                     lowlevel_get_devname(d->base.dev), d->rx_lo / 1.0e6, d->rfic_rx_lo / 1.0e6, d->mixer_lo / 1.0e6);

            return lms6002d_tune_pll(&d->lms, false, d->rfic_rx_lo);
        }
    }

    return 0;
}

int usdr_set_lob_freq(struct usdr_dev *d, unsigned freqlob)
{
    if (d->si_vco_freq == 0 || d->rawsamplerate == 0)
        return -EINVAL;
    if (freqlob == 0)
        return -EINVAL;

    float ceff = d->si_vco_freq / freqlob;
    if (ceff < 8)
        ceff = 8;

    unsigned div = (unsigned)(ceff + 0.5);
    if (div == d->si_vco_div) {
        return 0;
    }

    d->si_vco_div = div;
    return usdr_set_samplerate_ex(d, d->rawsamplerate, d->rawsamplerate, 0, 0, 0);
}

#define TARGET_RATE 30720000
#define SAFE_RATE   60000000

int usdr_set_rxdccorr(usdr_dev_t *d, bool enable)
{
    return lowlevel_reg_wr32(d->base.dev, 0, REG_CFG_PHY_0, MAKE_PHY_WR_REG(CFG_REG_DCCTRL, enable));
}

int usdr_reset_txfex(struct usdr_dev *d)
{
    int res = 0;
    res = res ? res : lowlevel_reg_wr32(d->base.dev, 0, REG_CFG_PHY_1, 8);
    res = res ? res : lowlevel_reg_wr32(d->base.dev, 0, REG_CFG_PHY_1, 0);
    return res;
}

int usdr_reset_txnco(struct usdr_dev *d)
{
    int res = 0;
    res = res ? res : lowlevel_reg_wr32(d->base.dev, 0, REG_CFG_PHY_1, 256);
    res = res ? res : lowlevel_reg_wr32(d->base.dev, 0, REG_CFG_PHY_1, 0);
    return res;
}

static void usdr_calc_iqimb(struct imb_data *d, int32_t imbd_data[4])
{
    // CFG_AMP_I
    // CFG_AMP_Q
    // CFG_TAN_I
    // CFG_TAN_Q

    // I = CFG_AMP_I * i + CFG_TAN_Q * q
    // Q = CFG_AMP_Q * q + CFG_TAN_I * i
    // Symmetric correction to I/Q:
    // c = math.cos(phi / 2.0)
    // s = math.sin(phi / 2.0)
    // I = (c / alpha) * Id + (s / beta) * Qd
    // Q = (c / beta)  * Qd -(s / alpha) * Id

    float c = cos(M_PI_4 * d->pahse / IMB_PHASE_MAX);
    float s = sin(M_PI_4 * d->pahse / IMB_PHASE_MAX);

    float alpha = (d->ampl > 0) ? 1.0 - (((double)d->ampl) / IMB_AMPL_MAX) : 1.0;
    float beta = (d->ampl < 0) ? 1.0 + (((double)d->ampl) / IMB_AMPL_MAX) : 1.0;

    // 18 bits -> 16 bits
    // probably we need extra headroom for DC and IQimb correction, but leave as an extra option
    //
    // AMP_COMP_2CH_3DB: 17bit * SQRT(2)  | MAX * 0.35355
    // AMP_COMP_2CH_0DB: 17bit            | MAX * 0.5
    // AMP_COMP_1CH_3DB: 16bit * SQRT(2)  | MAX * 0.7071
    // AMP_COMP_1CH_0DB: 16bit            | MAX
    float scale =
        (d->amp_corr == AMP_COMP_1CH_0DB) ? 1.0 :
            (d->amp_corr == AMP_COMP_1CH_3DB) ? 0.7071 :
            (d->amp_corr == AMP_COMP_2CH_0DB) ? 0.5 : 0.35355;

    float fcfg_amp_i = scale * c * alpha;
    float fcfg_amp_q = scale * c * beta;
    float fcfg_tan_q = scale * s * beta;
    float fcfg_tan_i = - scale * s * alpha;

    int32_t dsp_amp_max = 8388607;
    imbd_data[0] = dsp_amp_max * fcfg_amp_i;
    imbd_data[1] = dsp_amp_max * fcfg_amp_q;
    imbd_data[2] = dsp_amp_max * fcfg_tan_i;
    imbd_data[3] = dsp_amp_max * fcfg_tan_q;
}

int usdr_update_cal(struct usdr_dev *d, bool rx)
{
    return rx ? usdr_rxupdate_cal(d) : usdr_txupdate_cal(d);
}

int usdr_update_clock(struct usdr_dev *d)
{
    return si5332_set_port3_en(d->base.dev, 0, I2C_BUS_SI5332A, d->mexir_en, d->tx_run);
}

int usdr_rxupdate_cal(struct usdr_dev *d)
{
    int32_t imbd_data[4];
    int res = 0;

    usdr_calc_iqimb(&d->rx_corr, imbd_data);

    res = res ? res : lowlevel_reg_wr32(d->base.dev, 0, REG_CFG_PHY_0, MAKE_PHY_WR_REG(CFG_REG_IQIMB_0, imbd_data[0]));
    res = res ? res : lowlevel_reg_wr32(d->base.dev, 0, REG_CFG_PHY_0, MAKE_PHY_WR_REG(CFG_REG_IQIMB_1, imbd_data[1]));
    res = res ? res : lowlevel_reg_wr32(d->base.dev, 0, REG_CFG_PHY_0, MAKE_PHY_WR_REG(CFG_REG_IQIMB_2, imbd_data[2]));
    res = res ? res : lowlevel_reg_wr32(d->base.dev, 0, REG_CFG_PHY_0, MAKE_PHY_WR_REG(CFG_REG_IQIMB_3, imbd_data[3]));
    return res;
}

int usdr_txupdate_cal(struct usdr_dev *d)
{
    int32_t imbd_data[4];
    int res = 0;

    usdr_calc_iqimb(&d->tx_corr, imbd_data);

    res = res ? res : lowlevel_reg_wr32(d->base.dev, 0, REG_CFG_PHY_1, MAKE_PHY_WR_REG(CFG_REG_IQIMB_0, imbd_data[0]));
    res = res ? res : lowlevel_reg_wr32(d->base.dev, 0, REG_CFG_PHY_1, MAKE_PHY_WR_REG(CFG_REG_IQIMB_1, imbd_data[1]));
    res = res ? res : lowlevel_reg_wr32(d->base.dev, 0, REG_CFG_PHY_1, MAKE_PHY_WR_REG(CFG_REG_IQIMB_2, imbd_data[2]));
    res = res ? res : lowlevel_reg_wr32(d->base.dev, 0, REG_CFG_PHY_1, MAKE_PHY_WR_REG(CFG_REG_IQIMB_3, imbd_data[3]));
    return res;
#if 0
    // CFG_AMP_I
    // CFG_AMP_Q
    // CFG_TAN_I
    // CFG_TAN_Q

    // I = CFG_AMP_I * i + CFG_TAN_Q * q
    // Q = CFG_AMP_Q * q + CFG_TAN_I * i
    // Symmetric correction to I/Q:
    // c = math.cos(phi / 2.0)
    // s = math.sin(phi / 2.0)
    // I = (c / alpha) * Id + (s / beta) * Qd
    // Q = (c / beta)  * Qd -(s / alpha) * Id

    float c = cos(M_PI_4 * d->tx_corr.pahse / IMB_PHASE_MAX);
    float s = sin(M_PI_4 * d->tx_corr.pahse / IMB_PHASE_MAX);

    float alpha = (d->tx_corr.ampl > 0) ? 1.0 - (((double)d->tx_corr.ampl) / IMB_AMPL_MAX) : 1.0;
    float beta = (d->tx_corr.ampl < 0) ? 1.0 + (((double)d->tx_corr.ampl) / IMB_AMPL_MAX) : 1.0;

    // 18 bits -> 16 bits
    // probably we need extra headroom for DC and IQimb correction, but leave as an extra option
    //
    // AMP_COMP_2CH_3DB: 17bit * SQRT(2)  | MAX * 0.35355
    // AMP_COMP_2CH_0DB: 17bit            | MAX * 0.5
    // AMP_COMP_1CH_3DB: 16bit * SQRT(2)  | MAX * 0.7071
    // AMP_COMP_1CH_0DB: 16bit            | MAX
    float scale =
        (d->tx_corr.amp_corr == AMP_COMP_1CH_0DB) ? 1.0 :
        (d->tx_corr.amp_corr == AMP_COMP_1CH_3DB) ? 0.7071 :
        (d->tx_corr.amp_corr == AMP_COMP_2CH_0DB) ? 0.5 : 0.35355;

    float fcfg_amp_i = scale * c * alpha;
    float fcfg_amp_q = scale * c * beta;
    float fcfg_tan_q = scale * s * beta;
    float fcfg_tan_i = - scale * s * alpha;

    int32_t dsp_amp_max = 8388607;
    int32_t cfg_amp_i = dsp_amp_max * fcfg_amp_i;
    int32_t cfg_amp_q = dsp_amp_max * fcfg_amp_q;
    int32_t cfg_tan_i = dsp_amp_max * fcfg_tan_i;
    int32_t cfg_tan_q = dsp_amp_max * fcfg_tan_q;

    USDR_LOG("UDEV", USDR_LOG_WARNING, "TX CORRECTION: CFG_AMP_I=%d CFG_AMP_Q=%d CFG_TAN_I=%d CFG_TAN_Q=%d\n",
             cfg_amp_i, cfg_amp_q, cfg_tan_i, cfg_tan_q);

    int res = 0;
    //res = res ? res : lowlevel_reg_wr32(d->base.dev, 0, REG_CFG_PHY_1, (CFG_REG_IQIMB_0 << 24) | (cfg_amp_i & 0xffffff));
    //res = res ? res : lowlevel_reg_wr32(d->base.dev, 0, REG_CFG_PHY_1, (CFG_REG_IQIMB_1 << 24) | (cfg_amp_q & 0xffffff));
    //res = res ? res : lowlevel_reg_wr32(d->base.dev, 0, REG_CFG_PHY_1, (CFG_REG_IQIMB_2 << 24) | (cfg_tan_i & 0xffffff));
    //res = res ? res : lowlevel_reg_wr32(d->base.dev, 0, REG_CFG_PHY_1, (CFG_REG_IQIMB_3 << 24) | (cfg_tan_q & 0xffffff));
    res = res ? res : lowlevel_reg_wr32(d->base.dev, 0, REG_CFG_PHY_1, MAKE_PHY_WR_REG(CFG_REG_IQIMB_0, cfg_amp_i));
    res = res ? res : lowlevel_reg_wr32(d->base.dev, 0, REG_CFG_PHY_1, MAKE_PHY_WR_REG(CFG_REG_IQIMB_1, cfg_amp_q));
    res = res ? res : lowlevel_reg_wr32(d->base.dev, 0, REG_CFG_PHY_1, MAKE_PHY_WR_REG(CFG_REG_IQIMB_2, cfg_tan_i));
    res = res ? res : lowlevel_reg_wr32(d->base.dev, 0, REG_CFG_PHY_1, MAKE_PHY_WR_REG(CFG_REG_IQIMB_3, cfg_tan_q));
    return res;
#endif
}

static int usdr_restore_nco(struct usdr_dev *d, bool istx)
{
    int res = 0;
    freq_data_t* freqd = (istx) ? &d->tx_raw : &d->rx_raw;
    int ext_lo_offset = (istx) ? d->tx_exten_lo : d->rx_exten_lo;

    for (unsigned i = 0; i < MAX_NCO_STREAMS; i++) {
        if (freqd->bb[i].set) {
            res = res ? res : _usdr_set_nco(d, !istx, i, (int32_t)freqd->bb[i].value + ext_lo_offset);
        } else {
            res = res ? res : _usdr_set_nco(d, !istx, i, ext_lo_offset);
        }
    }
    return res;
}

static int _usdr_update_bandwidth(struct usdr_dev *d, bool istx)
{
    unsigned rate = istx ? (d->dac_clk / d->txbb_intr) : (d->adc_clk / d->rxbb_decim);
    int ext_lo_offset = (istx) ? d->tx_exten_lo : d->rx_exten_lo;
    unsigned bw = 2 * (istx ? d->tx_nco_distance : d->rx_nco_distance) + rate + ABS(2 * ext_lo_offset);

    USDR_LOG("UDEV", USDR_LOG_WARNING, "%s: Updating %s bandwidth to %.3f Mhz\n",
             lowlevel_get_devname(d->base.dev), istx ? "TX" : "RX", bw / 1e6);
    return lms6002d_set_bandwidth(&d->lms, istx, bw);
}

int usdr_set_samplerate_ex(struct usdr_dev *d,
                           unsigned rxrate, unsigned txrate,
                           unsigned adcclk, unsigned dacclk,
                           unsigned flags)
{
    lldev_t dev = d->base.dev;
    unsigned rate = (rxrate == 0) ? txrate : rxrate;
    struct si5332_layout_info nfo = { d->fref, rate << 1 }; //Link speed x2 sample rate
    int res = 0;
    unsigned ind = 0;
    unsigned int_dec_x[] = { 1, 2, 4, 8, 16, 32 /*, 64, 128, 256 */ };

    // Use 50MSPS as safe range
    if (d->has_rxchain && d->has_txchain) {
        for (; ind < SIZEOF_ARRAY(int_dec_x); ind++) {
            if (rate * int_dec_x[ind] >= TARGET_RATE) {
                if ((rate * int_dec_x[ind] > SAFE_RATE) && (ind > 0))
                    ind--;

                break;
            }
        }
        if (ind >= SIZEOF_ARRAY(int_dec_x))
            ind = SIZEOF_ARRAY(int_dec_x) - 1;

        // A converter rate that is asked for takes the decimation it needs, when the DSP has that one
        unsigned convclk = adcclk ? adcclk : dacclk;
        if (convclk) {
            unsigned i;
            for (i = 0; i < SIZEOF_ARRAY(int_dec_x); i++) {
                if (rate * int_dec_x[i] == convclk)
                    break;
            }
            if (i < SIZEOF_ARRAY(int_dec_x)) {
                ind = i;
            } else {
                USDR_LOG("UDEV", USDR_LOG_WARNING, "%s: converter rate %u is not the sample rate %u times 1, 2, 4, 8, 16 or 32; %u is used\n",
                         lowlevel_get_devname(dev), convclk, rate, rate * int_dec_x[ind]);
            }
        }

        rate *= int_dec_x[ind];
        nfo.out = rate << 1;
    }

    if (rate >= 62e6 && !d->vio_boost) {
        USDR_LOG("UDEV", USDR_LOG_WARNING, "Boosting Vio to get stable samplerates over 60Msps\n");

        res = res ? res : lp8758_vout_set(dev, d->subdev, I2C_BUS_LP8758, 3, LMS6_VIO_BOOST);
        d->vio_boost = true;
    } else if (rate < 62e6 && d->vio_boost) {
        res = res ? res : lp8758_vout_set(dev, d->subdev, I2C_BUS_LP8758, 3, LMS6_VIO_NORM);
        d->vio_boost = false;
    }

    res = res ? res : _usdr_pwr_state(d, false, true);
    res = res ? res : si5332_set_layout(dev, 0, I2C_BUS_SI5332A, &nfo, d->hw_board_rev == USDR_REV_3 ? false : true, d->si_vco_div, &d->si_vco_freq);

    // TODO: Add ability to alter it
    d->mixer_lo = d->si_vco_freq / d->si_vco_div;
    d->rawsamplerate = nfo.out;

    if (d->has_rxchain && rxrate && d->rxbb_decim != int_dec_x[ind]) {
        d->rxbb_decim = int_dec_x[ind];
        res = res ? res : lowlevel_reg_wr32(dev, 0, REG_CFG_PHY_0, 15);
        res = res ? res : usleep(1);
        res = res ? res : lowlevel_reg_wr32(dev, 0, REG_CFG_PHY_0, 1 | (1<<3));

        res = (res) ? res : fgearbox_load_fir_ex(d->base.dev, REG_CFG_PHY_0, CFG_REG_DSP_LD << 24, (fgearbox_firs_t)d->rxbb_decim, DSP_7SERIES, 1);
    }
    if (d->has_txchain && txrate && d->txbb_intr != int_dec_x[ind]) {
        d->txbb_intr = int_dec_x[ind];
        res = res ? res : lowlevel_reg_wr32(dev, 0, REG_CFG_PHY_1, 7);
        res = res ? res : usleep(1);
        res = res ? res : lowlevel_reg_wr32(dev, 0, REG_CFG_PHY_1, 0);

        res = (res) ? res : fgearbox_load_fir_i_ex(d->base.dev, REG_CFG_PHY_1, CFG_REG_DSP_LD << 24, (fgearbox_firs_t)d->txbb_intr, DSP_7SERIES, 10);
    }

    d->dac_clk = rate;
    d->adc_clk = rate;

    // Update FE
    res = res ? res : lowlevel_reg_wr32(dev, 0, REG_CFG_PHY_0, 1);
    res = res ? res : lowlevel_reg_wr32(dev, 0, REG_CFG_PHY_1, 7);
    res = res ? res : usleep(10);
    res = res ? res : lowlevel_reg_wr32(dev, 0, REG_CFG_PHY_0, 0);
    res = res ? res : lowlevel_reg_wr32(dev, 0, REG_CFG_PHY_1, 0);

    // DC control
    res = res ? res : lowlevel_reg_wr32(dev, 0, REG_CFG_PHY_0, (1 << 24) | 1);
    // res = res ? res : lowlevel_reg_wr32(dev, 0, REG_CFG_PHY_1, (1 << 24) | 0);

    // Update NCOs
    for (unsigned rxgrp = 0; rxgrp < 2; rxgrp++) {
        res = res ? res : usdr_restore_nco(d, (rxgrp == 1));
    }

    //uint32_t v = 0;
    //res = res ? res : lowlevel_reg_rd32(dev, 0, REG_CFG_PHY_0, &v);
    //USDR_LOG("UDEV", USDR_LOG_WARNING, "V=%08x\n", v);

    d->rxbb_decim = int_dec_x[ind];
    d->txbb_intr = int_dec_x[ind];

    // Apply automatic RF Freq correction if external mixer is active
    if (d->mexir_en) {
        res = res ? res : _usdr_signal_event(d, USDR_SAMPLERATE_CHANGED);
    }

    // If user didn't set BW filter set it to samplerate
    if (!d->rx_bw.set && rxrate > 1) {
        //res = res ? res : lms6002d_set_bandwidth(&d->lms, false, 2 * d->rx_nco_distance + rxrate);
        res = res ? res : _usdr_update_bandwidth(d, false);
    }
    if (!d->tx_bw.set && txrate > 1) {
        //res = res ? res : lms6002d_set_bandwidth(&d->lms, true, 2 * d->tx_nco_distance + txrate);
        res = res ? res : _usdr_update_bandwidth(d, true);
    }

    USDR_LOG("UDEV", USDR_LOG_INFO, "INTR %d RX_RATE %.3f TX_RATE %.3f MXLO %.3f\n", int_dec_x[ind], rxrate / 1.0e6, txrate / 1.0e6, d->mixer_lo / 1.0e6);
    return res;
}


int usdr_rfic_streaming_up(struct usdr_dev *d, unsigned dir)
{
    int res = 0;
    bool wakeup_delay = false;

    if (dir & RFIC_LMS6_TX) {
        wakeup_delay |= !d->tx_run;
        d->tx_run = true;
        res = (res) ? res : _usdr_pwr_state(d, true, true);
    }

    if (dir & RFIC_LMS6_RX) {
        wakeup_delay |= !d->rx_run;
        d->rx_run = true;
        res = (res) ? res : _usdr_pwr_state(d, false, true);
    }

    if (wakeup_delay) {
        usleep(1000);
    }

    // TODO enable clock
    // return lms6002d_rf_enable(&d->lms, d->tx_run, d->rx_run);
    return res;
}

int usdr_rfic_streaming_down(struct usdr_dev *d, unsigned dir)
{
    int res = 0;

    if (dir & RFIC_LMS6_TX) {
        d->tx_run = false;
        res = (res) ? res : _usdr_pwr_state(d, true, false);
    }

    if (dir & RFIC_LMS6_RX) {
        d->rx_run = false;
        res = (res) ? res : _usdr_pwr_state(d, false, false);
    }

    // TODO disable clock
    //return lms6002d_rf_enable(&d->lms, d->tx_run, d->rx_run);
    return res;
}


int usdr_ctor(lldev_t dev, subdev_t sub, struct usdr_dev *d)
{
    memset(d, 0, sizeof(struct usdr_dev));
    d->base.dev = dev;
    d->subdev = sub;

    d->rx_cfg_path = 255;
    d->tx_cfg_path = 255;

    d->rx_rfic_path = USDR_RX_AUTO;
    d->tx_rfic_path = USDR_TX_AUTO;

    d->rx_corr.amp_corr = AMP_COMP_2CH_0DB; //AMP_COMP_1CH_0DB;

    d->tx_gain_max = USDR_TX_GAIN_NORM;
    d->tx_level_mode = USDR_TX_LEVEL_MANUAL;

    return 0;
}

int usdr_set_extref(usdr_dev_t *d, bool ext, uint32_t freq)
{
    d->fref = d->lms.fref = (ext) ? freq : USDR_INT_REFCLK;

    // TODO retrigger samplerate / TX / RX

    return si5532_set_ext_clock_sw(d->base.dev, 0, I2C_BUS_SI5332A, ext);
}

int usdr_tx_dccorr(usdr_dev_t *d, int16_t i, int16_t q)
{
    uint32_t val = ((((uint16_t)q) & 0xfff) << 12) | (((uint16_t)i) & 0xfff);
    return lowlevel_reg_wr32(d->lms.dev, 0, REG_CFG_PHY_1, (1 << 24) | val);
}

int usdr_tx_vga1_dccorr(usdr_dev_t *d, int8_t i, int8_t q)
{
    int8_t ci = 0x80 + i;
    int8_t cq = 0x80 + q;
    return lms6002d_set_txvga1_dc(&d->lms, (uint8_t)ci, (uint8_t)cq);
}

// Another RX path is selected in the Pro front end
static int _usdr_pro_fe_rx_changed(void* param)
{
    return _usdr_signal_event((struct usdr_dev *)param, USDR_RX_LNA_CHANGED);
}

// Report whether the PCAL6408A GPIO expander is on the board. Only the uSDR Pro has it
static int _usdr_pcal6408a_probe(struct usdr_dev *d, bool *found)
{
    lldev_t dev = d->base.dev;
    int res = pcal6408a_check(dev, d->subdev, I2C_BUS_GPIO_EXP);

    *found = (res == 0);
    if (res == 0) {
        USDR_LOG("UDEV", USDR_LOG_INFO, "GPIO expander PCAL6408A found\n");
    } else if (res == -ENODEV) {
        USDR_LOG("UDEV", USDR_LOG_INFO, "GPIO expander PCAL6408A not found\n");
        res = 0;
    }

    return res;
}

int usdr_init(struct usdr_dev *d, int ext_clk, unsigned ext_fref, const char* pro_fe_params)
{
    lldev_t dev = d->base.dev;
    int res;
    uint16_t rev = 0xffff;
    uint32_t did;
    uint32_t uaccess;

    if (ext_clk && ext_fref) {
        if ((ext_fref < 23e6) || (ext_fref > 41e6)) {
            USDR_LOG("UDEV", USDR_LOG_WARNING, "Optimal LMS6002D reference clock is in 23..41 Mhz\n");
        }
    }

    d->refclkpath = ext_clk;
    d->fref = (ext_clk && ext_fref) ? ext_fref : USDR_INT_REFCLK;

    // Antenna band switch configuration
    d->cfg_auto_rx[0].stop_freq = 230e6;
    d->cfg_auto_rx[0].band = RXPATH_LNA3;
    d->cfg_auto_rx[0].sw = 1;
    d->cfg_auto_rx[0].swlb = 1;
    strncpy(d->cfg_auto_rx[0].name0, "LNAL", sizeof(d->cfg_auto_rx[0].name0));
    strncpy(d->cfg_auto_rx[0].name1, "EXT", sizeof(d->cfg_auto_rx[0].name0));

    d->cfg_auto_rx[1].stop_freq = 2800e6;
    d->cfg_auto_rx[1].band = RXPATH_LNA1;
    d->cfg_auto_rx[1].sw = 0;
    d->cfg_auto_rx[1].swlb = 0;
    strncpy(d->cfg_auto_rx[1].name0, "LNAW", sizeof(d->cfg_auto_rx[1].name0));
    strncpy(d->cfg_auto_rx[1].name1, "W", sizeof(d->cfg_auto_rx[1].name0));

    d->cfg_auto_rx[2].stop_freq = 4000e6;
    d->cfg_auto_rx[2].band = RXPATH_LNA2;
    d->cfg_auto_rx[2].sw = 1;
    d->cfg_auto_rx[2].swlb = 1;
    strncpy(d->cfg_auto_rx[2].name0, "LNAH", sizeof(d->cfg_auto_rx[2].name0));
    strncpy(d->cfg_auto_rx[2].name1, "H", sizeof(d->cfg_auto_rx[2].name0));

    // TX configuration
    d->cfg_auto_tx[0].stop_freq = 2800e6;
    d->cfg_auto_tx[0].band = TXPATH_PA1;
    d->cfg_auto_tx[0].sw = 1;
    d->cfg_auto_tx[0].swlb = 1;
    strncpy(d->cfg_auto_tx[0].name0, "W", sizeof(d->cfg_auto_tx[0].name0));
    strncpy(d->cfg_auto_tx[0].name1, "B1", sizeof(d->cfg_auto_tx[0].name0));

    d->cfg_auto_tx[1].stop_freq = 4000e6;
    d->cfg_auto_tx[1].band = TXPATH_PA2;
    d->cfg_auto_tx[1].sw = 0;
    d->cfg_auto_tx[1].swlb = 0;
    strncpy(d->cfg_auto_tx[1].name0, "H", sizeof(d->cfg_auto_tx[0].name0));
    strncpy(d->cfg_auto_tx[1].name1, "B2", sizeof(d->cfg_auto_tx[0].name0));

    // Get HWID
    res = dev_gpi_get32(dev, IGPI_USR_ACCESS2, &uaccess);
    if (res)
        return res;

    res = dev_gpi_get32(dev, IGPI_HWID, &d->hwid);
    if (res)
        return res;

    d->si_vco_div = 8;
    d->hw_board_hasmixer = false;
    d->hw_board_rev = (d->hwid >> 8) & 0xff;

    d->has_rxchain = ((d->hwid >> 24) & 2) ? true : false;
    d->has_txchain = ((d->hwid >> 24) & 1) ? true : false;

    USDR_LOG("XDEV", USDR_LOG_WARNING, "HWID %08x USDR Board rev.%d Device `%s` FirmwareID %08x (%lld)\n",
             d->hwid, d->hw_board_rev, lowlevel_get_devname(dev), uaccess, (long long)get_xilinx_rev_h(uaccess));

    switch (d->hw_board_rev) {
    case USDR_REV_1:
    case USDR_REV_2:
    case USDR_REV_3:
        d->hw_board_hasmixer = true;
        break;
    default:
        USDR_LOG("XDEV", USDR_LOG_ERROR, "This hardware board revision isn't supported by host support libraries; please update the software\n");
        if (getenv("USDR_BARE_DEV")) {
            d->hw_board_rev = USDR_REV_UNKNOWN;
        } else {
            return -ENOTSUP;
        }
    }

    if (d->hw_board_hasmixer) {
        d->cfg_auto_rx[0].sw |= USDR_ENABLE_EXT_MIXER;
    }

    // Reset LMS
    res = dev_gpo_set(dev, IGPO_LMS_RST, 0);
    if (res)
        return res;

    if (getenv("USDR_BARE_DEV")) {
        dev_gpo_set(dev, IGPO_LED, 1);
        USDR_LOG("UDEV", USDR_LOG_WARNING, "USDR_BARE_DEV is set, skiping initalization!\n");
        return 0;
    }

    if (d->hw_board_rev == USDR_REV_3) {
        int devid = ~0u;

        // Check TMP114
        res = tmp114_devid_get(dev, d->subdev, I2C_BUS_TEMP, &devid);
        if (res)
            return res;

        if (devid != TMP114_DEVICE_ID) {
            USDR_LOG("UDEV", USDR_LOG_ERROR, "TMP114 DEVID=%x\n", devid);
            if (!getenv("USDR_IGNORE_TMP")) {
                return -EIO;
            }
        }
    }

    res = lp8758_get_rev(dev, d->subdev, I2C_BUS_LP8758, &rev);
    if (res)
        return res;

    if (rev != 0xe001) {
        USDR_LOG("UDEV", USDR_LOG_ERROR, "PMIC ID is incorrect: %04x\n", rev);
        return -EFAULT;
    }

    res = res ? res : lp8758_ss(dev, d->subdev, I2C_BUS_LP8758, 0);

    // Enable SS, tshutoff = 125C
    // res = lp8758_reg_set(dev, 0, I2C_BUS_LP8758, 0x17, 0x07);
    //if (res)
    //   return res;

    // Set Vgpio to 1.8V (but for REV1 set to 3.3 to feed LMS
    //res = lp8758_vout_set(dev, d->subdev, I2C_BUS_LP8758, 1,
    //                      d->hw_board_rev == USDR_REV_1 ? 3360 : 1800);

    // Set GPIO bank voltage to 1.8V to be compatible with xSDR
    res = res ? res : lp8758_vout_set(dev, d->subdev, I2C_BUS_LP8758, 1, 1800);

    // Reset 1.8V rail default VIO
    res = res ? res : lp8758_vout_set(dev, d->subdev, I2C_BUS_LP8758, 3, LMS6_VIO_NORM);

    res = res ? res : lp8758_vout_ctrl(dev, d->subdev, I2C_BUS_LP8758, 0, 1, 1); //1v0 -- less affected
    res = res ? res : lp8758_vout_ctrl(dev, d->subdev, I2C_BUS_LP8758, 1, 1, 1); //2v5 -- less affected
    res = res ? res : lp8758_vout_ctrl(dev, d->subdev, I2C_BUS_LP8758, 2, 1, 1); //1v2
    res = res ? res : lp8758_vout_ctrl(dev, d->subdev, I2C_BUS_LP8758, 3, 1, 1); //1v8

    if (res)
        return res;

    // Turn on force PWM
    res = tps6381x_init(dev, d->subdev, I2C_BUS_TPS63811, true, true, 3450);
    if (res) {
        return res;
    }

    usleep(10000);

    // Turn on clock buffers
    res = si5332_init(dev, 0, I2C_BUS_SI5332A, 1,
                      ext_clk == -1 ? (d->hw_board_rev == USDR_REV_3 ? false : true) : ext_clk,
                      d->hw_board_rev == USDR_REV_3 ? true : false);

    if (d->hw_board_rev == USDR_REV_3) {
        res = dev_gpo_set(dev, IGPO_ENABLE_OSC, ext_clk == 1 ? 0 : 1);
        usleep(1000);

        // GPIO expander PCAL6408A: with it the board is a uSDR Pro and has the Pro front end.
        // The GPIO bank is at 1.8V by now, what the RFFE buses of the front end need
        bool has_gpio_exp = false;
        res = res ? res : _usdr_pcal6408a_probe(d, &has_gpio_exp);
        if (res == 0 && has_gpio_exp) {
            res = usdr_pro_fe_create(dev, d->subdev, I2C_BUS_GPIO_EXP, pro_fe_params,
                                     &_usdr_pro_fe_rx_changed, d, &d->pro_fe);
            d->has_pro_fe = (res == 0);

            if (d->has_pro_fe) {
                // USDR PRO switchover is better at 2100
                d->cfg_auto_tx[0].stop_freq = 2100e6;

                // USDR PRO switchover is better at 2570 between Band7 and Band8
                d->cfg_auto_rx[1].stop_freq = 2570e6;
            }
        }
    }

    if (res == 0 && pro_fe_params && !d->has_pro_fe) {
        USDR_LOG("UDEV", USDR_LOG_WARNING, "Parameter `usdrprofe` is ignored: the board has no uSDR Pro front end\n");
    }

    // Wait for clock to settle
    usleep(10000);

    res = res ? res : dev_gpo_set(dev, IGPO_BOOSTER, 1);
    res = res ? res : dev_gpo_set(dev, IGPO_LED, 1);
    res = res ? res : dev_gpo_set(dev, IGPO_LMS_RST, 1);
    if (res)
        goto fail;

    // Read rfic id
    res = lowlevel_spi_tr32(dev, d->subdev, SPI_LMS6, 0x0400, &did);
    if (res)
        goto fail;

    USDR_LOG("UDEV", USDR_LOG_INFO, "M2_LM6_1: RFIC %04x\n", did);
    usleep(1000);

    res = lms6002d_create(dev, 0, SPI_LMS6, &d->lms);
    if (res)
        goto fail;
    // lms6002d_create() leaves the chip's LNA load and mixer LO bias
    d->rx_lna_tuned = false;

    // TODO: Apply si div
    d->lms.fref = d->fref;

    res = res ? res : lms6002d_trf_enable(&d->lms, false);
    res = res ? res : lms6002d_rfe_enable(&d->lms, false);

    res = res ? res : _usdr_rx_mixer_en(d, false);

    res = res ? res : usdr_set_rx_port_switch(d, d->cfg_auto_rx[1].sw);
    res = res ? res : usdr_set_tx_port_switch(d, d->cfg_auto_tx[0].sw);
    res = res ? res : lms6002d_set_rx_path(&d->lms, d->cfg_auto_rx[1].band);
    res = res ? res : lms6002d_set_tx_path(&d->lms, d->cfg_auto_tx[0].band);

    res = res ? res : dev_gpo_set(dev, IGPO_DCCORR, 1);
    return res;

fail:
    dev_gpo_set(dev, IGPO_LED, 0);
    dev_gpo_set(dev, IGPO_LMS_RST, 0);
    dev_gpo_set(dev, IGPO_BOOSTER, 0);
    return res;
}

int usdr_dtor(struct usdr_dev *d)
{
    lldev_t dev = d->base.dev;

    // External RX mixer off. Its polarity depends on the front end, so before the front end is gone
    _usdr_rx_mixer_en(d, false);

    if (d->has_pro_fe) {
        usdr_pro_fe_destroy(&d->pro_fe);
        d->has_pro_fe = false;
    }

    dev_gpo_set(dev, IGPO_LMS_RST, 0);
    dev_gpo_set(dev, IGPO_LED, 0);
    dev_gpo_set(dev, IGPO_BOOSTER, 0);

    USDR_LOG("UDEV", USDR_LOG_INFO, "turnoff\n");
    return 0;
}

static int _usdr_lms6002_dc_calib_rx(struct usdr_dev *d)
{
    int res = 0;

    res = res ? res : lms6002d_cal_lpf(&d->lms);

    for (unsigned i = 0; i < 16; i++) {
        res = res ? res : lms6002d_cal_lpf_bandwidth(&d->lms, i, i == 0);
    }

    res = res ? res : lms6002d_cal_txrxlpfdc(&d->lms, true);
    res = res ? res : lms6002d_set_rx_extterm(&d->lms, true);

    //TODO Set path to 1

    res = res ? res : lms6002d_cal_txrxlpfdc(&d->lms, false);
    res = res ? res : lms6002d_cal_vga2(&d->lms);

    // Whatever happened above, put the mixer input back to the LNA and restore initial VGA2 gain values;
    // a calibration that failed must not leave the receiver cut off
    int res_restore = lms6002d_set_rx_extterm(&d->lms, false);
    res_restore = res_restore ? res_restore : lms6002d_set_rxvga2ab_gain(&d->lms, d->rx_vga2a, d->rx_vga2b);

    res = res ? res : res_restore;
    return res;
}

// The TX side of the calibration on its own, for the transmitter running without the receiver
static int _usdr_lms6002_dc_calib_tx(struct usdr_dev *d)
{
    int res;

    // The calibration modules run only with a PLL running, and with the transmitter alone none may be
    // tuned yet. The TX one goes where LPF bandwidth tuning needs it; soon after power up it may not
    // lock at the first try
    res = lms6002d_tune_pll(&d->lms, true, 320000000);
    if (res == -ENOLCK) {
        usleep(5000);
        res = lms6002d_tune_pll(&d->lms, true, 320000000);
    }

    res = res ? res : lms6002d_cal_lpf(&d->lms);

    for (unsigned i = 0; i < 16; i++) {
        res = res ? res : lms6002d_cal_lpf_bandwidth(&d->lms, i, false);
    }

    res = res ? res : lms6002d_cal_txrxlpfdc(&d->lms, true);

    // Whatever happened above, the TX PLL goes back to the LO that was set. That one may be an LO it
    // never locked to, which is not for the calibration to report
    if (d->tx_lo) {
        unsigned rfic_tx_lo = d->tx_lo - d->tx_exten_lo;
        int res_lo = lms6002d_tune_pll(&d->lms, true, rfic_tx_lo);
        if (res_lo) {
            USDR_LOG("UDEV", USDR_LOG_WARNING, "%s: Unable to restore TX_LO=%u after calibration: %d\n",
                     lowlevel_get_devname(d->base.dev), rfic_tx_lo, res_lo);
        }
    }

    return res;
}

int usdr_rfic_fe_set_freq(struct usdr_dev *d,
                          enum fe_freq_type type,
                          unsigned chmask,
                          double freq,
                          double *actualfreq)
{
    int res;
    if (actualfreq) *actualfreq = freq;
    bool first_tx = (d->tx_lo == 0);
    bool istx = (type == FE_FREQ_LO_TX) || (type == FE_FREQ_BB_TX);
    bool islo = (type == FE_FREQ_LO_TX) || (type == FE_FREQ_LO_RX);
    freq_data_t* freqd = (istx) ? &d->tx_raw : &d->rx_raw;

    for (unsigned i = 0; i < MAX_NCO_STREAMS; i++) {
        if (chmask & (1 << i)) {
            switch (type) {
            case FE_FREQ_LO_RX: opt_u32_set_val(&d->rx_raw.lo[i], freq); break;
            case FE_FREQ_LO_TX: opt_u32_set_val(&d->tx_raw.lo[i], freq); break;
            case FE_FREQ_BB_RX: opt_u32_set_val(&d->rx_raw.bb[i], freq); break;
            case FE_FREQ_BB_TX: opt_u32_set_val(&d->tx_raw.bb[i], freq); break;
            default:
                return -EINVAL;
            }
        }
    }

    if (islo) {
        double avg = 0;
        unsigned cnt = 0;
        for (unsigned i = 0; i < MAX_NCO_STREAMS; i++) {
            if (freqd->lo[i].set) {
                avg += freqd->lo[i].value;
                cnt++;
            }
        }
        avg /= cnt;

        if (!istx) {
            d->rx_lo = avg;
        } else {
            d->tx_lo = avg;
        }

        for (unsigned i = 0; i < MAX_NCO_STREAMS; i++) {
            if (freqd->lo[i].set /* && freqd->bb[i].set */) {
                double diff = (double)freqd->lo[i].value - avg;
                opt_u32_set_val(&freqd->bb[i], (uint32_t)(int32_t)diff);
            }
        }
    } else {
        // Update based on
    }

    unsigned nco_distance = 0;

    for (unsigned i = 0; i < MAX_NCO_STREAMS; i++) {
        if (freqd->bb[i].set) {
            nco_distance = MAX(nco_distance, ABS((int)freqd->bb[i].value));
        }
    }
    if (nco_distance > 20e6) {
        USDR_LOG("UDEV", USDR_LOG_WARNING, "%s: NCO_DISTANCE=%u Hz is more than BB IF LPF filter limit\n",
                 lowlevel_get_devname(d->base.dev), 2 * nco_distance);
    }

    // Apply automatic switch, turn on pwr for RX or TX
    _usdr_signal_event(d, istx ? USDR_TX_LO_CHANGED : USDR_RX_LO_CHANGED);

    if (!istx) {
        freq = d->rx_lo;
        d->rx_nco_distance = nco_distance;
        d->rx_exten_lo = 0;
        if (d->mexir_en) {
            // upconverter mixer
            freq += d->mixer_lo;
        }
        d->rfic_rx_lo = freq;

        USDR_LOG("UDEV", USDR_LOG_INFO, "%s: RX_LO=%u RFIC=%u\n",
                 lowlevel_get_devname(d->base.dev), d->rx_lo, d->rfic_rx_lo);
    } else {
        freq = d->tx_lo;
        d->tx_nco_distance = nco_distance;
        d->tx_exten_lo = 0;
    }

    res = lms6002d_tune_pll(&d->lms, istx, freq);
    if (res == -ENOLCK) {
        // For unrecognized reason some LMS6002 chips fail to lock TX pll before RX initialization
        // so we try to lock TX in standalone mode first and if fails try to initialize RX pll
        // and tune TX again
        if (istx && first_tx && d->rx_lo == 0) {
            // Do not use the same freq since it may cause injection locking
            double rx_freq = freq + 100e6;
            if (rx_freq > 3800e6)
                rx_freq = freq - 100e6;
            res = lms6002d_tune_pll(&d->lms, false, rx_freq);
            if (res) {
                USDR_LOG("UDEV", USDR_LOG_ERROR, "%s: Unable to set RX while setting TX: %d\n",
                         lowlevel_get_devname(d->base.dev), res);
                return res;
            }
        }
        // LDO may not be ready, check again
        usleep(5000);
        res = lms6002d_tune_pll(&d->lms, istx, freq);
    }
    if (res == -ENOLCK) {
        if (freq < USDR_LO_LOW_RANGE && (istx ? d->tx_minimal_lo == 0 : d->rx_minimal_lo == 0)) {
            // Try to get low range in order to apply NCO correction to extend range
            unsigned sweep_lo = freq;
            lms6002_pll_stat_t stat;
            for (; sweep_lo < USDR_LO_LOW_RANGE; sweep_lo += 1e6) {
                res = lms6002d_tune_pll_stat(&d->lms, istx, sweep_lo, true, &stat);
                if (res == -ENOLCK)
                    continue;
                if (res)
                    return res;

                if (stat.vco_cap_max >= 2)
                    break;
            }
            if (res)
                return res;

            USDR_LL_LOG(d->base.dev, "UDEV", USDR_LOG_WARNING, "Probed minimal %cX_LO is %d\n", istx ? 'T' : 'R', sweep_lo);
            if (istx) {
                d->tx_minimal_lo = sweep_lo;
            } else {
                d->rx_minimal_lo = sweep_lo;
            }
        } else if (freq < USDR_LO_LOW_RANGE) {
            res = lms6002d_tune_pll_stat(&d->lms, istx, (istx ? d->tx_minimal_lo : d->rx_minimal_lo), true, NULL);
        }

        if (res == -ENOLCK) {
            USDR_LOG("UDEV", USDR_LOG_ERROR, "%s: %s_LO=%u unable to lock (pwr: %d)!\n",
                     lowlevel_get_devname(d->base.dev), istx ? "TX" : "RX",
                     istx ? d->tx_lo : d->rx_lo,
                     istx ? d->tx_pwren : d->rx_pwren);
        }
        if (res)
            return res;

        int64_t minimal_lo = (int64_t)(istx ? d->tx_minimal_lo : d->rx_minimal_lo);
        int64_t offset = (int64_t)freq - minimal_lo;
        unsigned dig_rate = istx ? d->dac_clk : d->adc_clk;
        unsigned bb_rate = istx ? (d->dac_clk / d->txbb_intr) : (d->adc_clk / d->rxbb_decim);
        unsigned rate_min = bb_rate + ABS(offset);
        // Check if we can extend analog BW to support this offset, we need rate/2 + offset, assume 90% of usable digital BB rate
        if (dig_rate * 0.45 < rate_min) {
            USDR_LL_LOG(d->base.dev, "UDEV", USDR_LOG_ERROR, "%cX_LO can't be sastisfied with extended NCO: required digital rate: %.3f (of %.3f NCO shift), increase samplerate in order to set that frequency!\n",
                        istx ? 'T' : 'R', rate_min / 1.0e6, offset / 1.0e6);
            return -ENOLCK;
        }

        if (istx) {
            d->tx_exten_lo = offset;
        } else {
            d->rx_exten_lo = offset;
        }

        USDR_LL_LOG(d->base.dev, "UDEV", USDR_LOG_INFO, "%cX_LO set to %.3f with extention %.3f\n", istx ? 'T' : 'R', minimal_lo / 1.0e6, offset / 1.0e6);
    }

    // Update NCOs
    res = res ? res : usdr_restore_nco(d, istx);

    // Update BW
    if ((istx && !d->tx_bw.set) || (!istx && !d->rx_bw.set)) {
        res = res ? res : _usdr_update_bandwidth(d, istx);
    }

    return res;
}


int usdr_rfic_bb_set_badwidth(struct usdr_dev *d,
                              bool dir_tx,
                              unsigned bw,
                              unsigned* actualbw)
{
    if (actualbw) *actualbw = bw;

    if (!dir_tx) {
        if (bw == 0) {
            opt_u32_set_null(&d->rx_bw);
        } else {
            opt_u32_set_val(&d->rx_bw, bw);
        }
    } else {
        if (bw == 0) {
            opt_u32_set_null(&d->tx_bw);
        } else {
            opt_u32_set_val(&d->tx_bw, bw);
        }
    }

    return lms6002d_set_bandwidth(&d->lms, dir_tx, bw);
}

static
int _usdr_gain_clamp(int gain, int gain_min, int gain_max)
{
    if (gain < gain_min) gain = gain_min;
    else if (gain > gain_max) gain = gain_max;
    return gain;
}

// TX VGA2 within what the device allows
static int _usdr_tx_vga2_set(usdr_dev_t *d, int gain, int* actual)
{
    int ngain = _usdr_gain_clamp(gain, GAIN_TX_VGA2_MIN, d->tx_gain_max);
    if (gain > ngain && d->tx_gain_max < GAIN_TX_VGA2_MAX) {
        USDR_LOG("UDEV", USDR_LOG_WARNING, "%s: TX gain %d is limited to %d; the device parameter `txhighgain` allows up to %d at a much higher supply power\n",
                 lowlevel_get_devname(d->base.dev), gain, ngain, GAIN_TX_VGA2_MAX);
    }

    if (actual) {
        *actual = ngain;
    }
    return lms6002d_set_txvga2_gain(&d->lms, ngain);
}

// Set what the uSDR Pro front end plans for the TX gain or level asked for, at the TX frequency
// and on the RFIC output in use. Nothing to do in the manual mode and before the TX frequency is set
static int _usdr_tx_level_apply(usdr_dev_t *d)
{
    usdr_pro_fe_tx_plan_t plan;
    unsigned rfic_gain = 0;
    unsigned actual_gain = 0;
    int actual_level = 0;
    bool power = (d->tx_level_mode == USDR_TX_LEVEL_POWER);
    bool rfic_first;
    int res;

    if (!d->has_pro_fe || d->tx_level_mode == USDR_TX_LEVEL_MANUAL || d->tx_lo == 0)
        return 0;

    res = power ? usdr_pro_fe_tx_power_plan(&d->pro_fe, d->tx_lo, 10 * d->tx_level_req, d->tx_gain_max, &plan) :
                  usdr_pro_fe_tx_gain_plan(&d->pro_fe, d->tx_lo, d->tx_level_req, d->tx_gain_max, &plan);
    if (res)
        return res;

    // With the second PA about to come on the RFIC gain goes first, and after the front end
    // otherwise: the level stays at or below the wanted one in between
    rfic_first = plan.pa2 && !d->pro_fe.tx_act_pa2;
    if (rfic_first) {
        res = lms6002d_set_txvga2_gain(&d->lms, plan.rfic_gain);
    }

    res = res ? res :
          power ? usdr_pro_fe_tx_power_set(&d->pro_fe, d->tx_lo, 10 * d->tx_level_req, d->tx_gain_max, &rfic_gain, &actual_level) :
                  usdr_pro_fe_tx_gain_set(&d->pro_fe, d->tx_lo, d->tx_level_req, d->tx_gain_max, &rfic_gain, &actual_gain);

    if (!rfic_first) {
        res = res ? res : lms6002d_set_txvga2_gain(&d->lms, rfic_gain);
    }

    d->tx_level_actual = power ? (actual_level + (actual_level >= 0 ? 5 : -5)) / 10 : (int)actual_gain;
    return res;
}

int usdr_rfic_set_tx_power(struct usdr_dev *d, int level_dbm, int* actual_dbm)
{
    int res;

    if (!d->has_pro_fe)
        return -ENODEV;

    d->tx_level_mode = USDR_TX_LEVEL_POWER;
    d->tx_level_req = _usdr_gain_clamp(level_dbm, -200, 100);
    d->tx_level_actual = d->tx_level_req;

    // Before the TX frequency is set the level is kept and planned with the frequency
    res = _usdr_tx_level_apply(d);
    if (actual_dbm) {
        *actual_dbm = d->tx_level_actual;
    }
    return res;
}

// GAIN_RX_AUTO of the RFIC: its LNA steps, then VGA1, then VGA2A. hold is the dB of VGA1 kept before each LNA
// step: after a step VGA1 is at hold or over, so that the LNA does not compress before the ADC is at -6 dBFS
static int _usdr_rx_auto_rfic(usdr_dev_t *d, int gain, unsigned hold, int* actualgain)
{
    unsigned dlna1, dlna2, step1, step12;
    int ngain, actual;
    int8_t val;
    int res;

    _usdr_rx_lna_steps(d, &dlna1, &dlna2);
    step1 = (dlna1 + 5) / 10;
    step12 = (dlna1 + dlna2 + 5) / 10;
    ngain = _usdr_gain_clamp(gain, GAIN_RX_AUTO_MIN, GAIN_RX_AUTO_MAX);

    if (ngain >= (int)(step12 + hold)) {
        d->rx_lna = 2;
        ngain -= step12;
        actual = step12;
    } else if (ngain >= (int)(step1 + hold)) {
        d->rx_lna = 1;
        ngain -= step1;
        actual = step1;
    } else {
        d->rx_lna = 0;
        actual = 0;
    }

    // VGA1 to its top first (25 dB over its 5 dB minimum), then VGA2A in its 3 dB codes
    if (ngain > 25) {
        d->rx_vga2a = (ngain - 25 + 2) / 3;
        if (d->rx_vga2a > GAIN_RX_VGA2_MAX / 3)
            d->rx_vga2a = GAIN_RX_VGA2_MAX / 3;
        d->rx_vga1 = ngain - 3 * d->rx_vga2a;
        if (d->rx_vga1 > 25)
            d->rx_vga1 = 25;
    } else {
        d->rx_vga2a = 0;
        d->rx_vga1 = ngain;
    }

    actual += d->rx_vga1 + 3 * d->rx_vga2a;
    d->rx_vga2b = 0;

    res = lms6002d_set_rxlna_gain(&d->lms, _usdr_rx_lna_code(d, d->rx_lna));
    val = _lms6002d_rxvga1_db_to_int(GAIN_RX_VGA1_MIN + d->rx_vga1);
    res = res ? res : lms6002d_set_rxvga1_gain(&d->lms, val);
    res = res ? res : lms6002d_set_rxvga2ab_gain(&d->lms, d->rx_vga2a, d->rx_vga2b);

    USDR_LOG("UDEV", USDR_LOG_INFO, "RX_GAIN: LNA=%d VGA1=%d VGA2A=%d  [%d / %d hold %d] ACTUAL=%d\n",
             d->rx_lna, d->rx_vga1, d->rx_vga2a, dlna1, dlna2, hold, actual);
    *actualgain = actual;
    return res;
}

// Set the RX auto gain asked for at the RX frequency and on the RFIC input in use, again whenever they change.
// Without the Pro front end, with a fixed front end input (RX_PATH.IN not AUTO) and before the RX frequency is set
// the RFIC alone takes it, with the hold of its LNA steps for that frequency (_usdr_rx_lna_hold()). Otherwise
// planned with the Pro front end: the front end takes the input and the attenuator, the RFIC the rest with the
// hold of the plan. When the front end setting has more gain than the one in use the RFIC goes first, and after
// it otherwise, so that the gain does not pass the wanted one in between
static int _usdr_rx_gain_apply(usdr_dev_t *d)
{
    usdr_pro_fe_rx_gain_plan_t plan;
    unsigned rfic_rx;
    int rfic_actual = 0;
    bool rfic_first;
    int res;

    if (!d->rx_gain_auto)
        return 0;

    if (!d->has_pro_fe || !usdr_pro_fe_rx_gain_owned(&d->pro_fe) || d->rx_lo == 0) {
        res = _usdr_rx_auto_rfic(d, d->rx_gain_req, _usdr_rx_lna_hold(d), &rfic_actual);
        d->rx_gain_actual = rfic_actual;
        return res;
    }

    rfic_rx = (d->rx_rfic_lna == RXPATH_LNA3) ? USDR_PRO_FE_RFIC_RX_L :
              (d->rx_rfic_lna == RXPATH_LNA2) ? USDR_PRO_FE_RFIC_RX_H : USDR_PRO_FE_RFIC_RX_W;
    res = usdr_pro_fe_rx_gain_plan(&d->pro_fe, d->rx_lo, rfic_rx, d->rx_gain_req, &plan);
    if (res)
        return res;

    rfic_first = plan.fe_gain > d->rx_fe_gain;
    if (rfic_first) {
        res = _usdr_rx_auto_rfic(d, plan.rfic_gain, plan.rfic_hold, &rfic_actual);
    }
    res = res ? res : usdr_pro_fe_rx_gain_set(&d->pro_fe, &plan);
    if (!rfic_first) {
        res = res ? res : _usdr_rx_auto_rfic(d, plan.rfic_gain, plan.rfic_hold, &rfic_actual);
    }
    if (res)
        return res;

    d->rx_fe_gain = plan.fe_gain;
    d->rx_gain_actual = (plan.fe_gain + 10 * rfic_actual + 5) / 10;
    return 0;
}

int usdr_rfic_set_gain(struct usdr_dev *d,
                       unsigned gain_type,
                       int gain,
                       int *actualgain)
{
    int res;
    int ngain;
    int8_t val;

    switch (gain_type) {
    case GAIN_RX_LNA:
    case GAIN_RX_VGA1:
    case GAIN_RX_VGA2:
    case GAIN_RX_VGA2A:
    case GAIN_RX_VGA2B:
        // A gain of its own for one RFIC stage: the RX auto gain is not planned again with the frequency.
        // The front end keeps the input and attenuator it has
        d->rx_gain_auto = false;
        break;
    }

    switch (gain_type) {
    case GAIN_RX_AUTO:
        // Set again with the RX frequency and input (_usdr_rx_gain_apply()). With the uSDR Pro front end one
        // scale over the front end and the RFIC, from the attenuator at 18 dB with the RFIC at 0
        // (usdr_pro_fe_rx_gain_plan()); without it the RFIC's
        d->rx_gain_auto = true;
        d->rx_gain_req = _usdr_gain_clamp(gain, 0, 255);
        res = _usdr_rx_gain_apply(d);
        ngain = d->rx_gain_actual;
        break;

    case GAIN_RX_LNA:
        if (gain >= GAIN_RX_LNA_MAX) {
            ngain = GAIN_RX_LNA_MAX;
            val = RXLNAGAIN_MAX;
        } else if (gain >=  GAIN_RX_LNA_MID) {
            ngain = GAIN_RX_LNA_MID;
            val = RXLNAGAIN_MID;
        } else if (d->rx_rfic_lna == RXPATH_LNA3) {
            // LNA3 has no bypass: G_LNA 01 would give it its full gain, mid is its lowest
            ngain = GAIN_RX_LNA_MID;
            val = RXLNAGAIN_MID;
        } else {
            ngain = GAIN_RX_LNA_MIN;
            val = RXLNAGAIN_BYPASS;
        }
        res = lms6002d_set_rxlna_gain(&d->lms, val);
        break;

    case GAIN_RX_VGA1:
        ngain = _usdr_gain_clamp(gain, GAIN_RX_VGA1_MIN, GAIN_RX_VGA1_MAX);
        val = _lms6002d_rxvga1_db_to_int(ngain);
        res = lms6002d_set_rxvga1_gain(&d->lms, val);
        d->rx_vga1 = ngain - GAIN_RX_VGA1_MIN;
        break;

    case GAIN_RX_VGA2:
        ngain = _usdr_gain_clamp(gain, GAIN_RX_VGA2_MIN, GAIN_RX_VGA2_MAX);
        //res = lms6002d_set_rxvga2_gain(&d->lms, ngain/3);
        d->rx_vga2a = ngain / 3;
        d->rx_vga2b = 0;
        res = lms6002d_set_rxvga2ab_gain(&d->lms, d->rx_vga2a, d->rx_vga2b);
        break;

    case GAIN_RX_VGA2A:
        ngain = _usdr_gain_clamp(gain, GAIN_RX_VGA2_MIN, GAIN_RX_VGA2_MAX);
        d->rx_vga2a = ngain / 3;
        res = lms6002d_set_rxvga2ab_gain(&d->lms, d->rx_vga2a, d->rx_vga2b);
        break;

    case GAIN_RX_VGA2B:
        ngain = _usdr_gain_clamp(gain, GAIN_RX_VGA2_MIN, GAIN_RX_VGA2_MAX);
        d->rx_vga2b = ngain / 3;
        res = lms6002d_set_rxvga2ab_gain(&d->lms, d->rx_vga2a, d->rx_vga2b);
        break;

    case GAIN_TX_VGA1:
        ngain = _usdr_gain_clamp(gain, GAIN_TX_VGA1_MIN, GAIN_TX_VGA1_MAX);
        res = lms6002d_set_txvga1_gain(&d->lms, ngain - GAIN_TX_VGA1_MIN);
        break;

    case GAIN_TX_AUTO:
        if (d->has_pro_fe) {
            // With the uSDR Pro front end it is a gain over the lowest level at the TX frequency:
            // the front end takes the second PA and leaves the rest to TX VGA2
            d->tx_level_mode = USDR_TX_LEVEL_GAIN;
            d->tx_level_req = _usdr_gain_clamp(gain, 0, 200);

            if (d->tx_lo == 0) {
                // No TX frequency to plan at yet, it is planned with the frequency
                res = _usdr_tx_vga2_set(d, d->tx_level_req, &ngain);
            } else {
                res = _usdr_tx_level_apply(d);
                ngain = d->tx_level_actual;
            }
            break;
        }
        // fallthrough
    case GAIN_TX_VGA2:
        d->tx_level_mode = USDR_TX_LEVEL_MANUAL;
        res = _usdr_tx_vga2_set(d, gain, &ngain);
        break;

    default:
        return -EINVAL;
    }

    if (actualgain) *actualgain = ngain;
    return res;
}


int usdr_rfic_switch_loopback(struct usdr_dev *d, bool lb)
{
    int res = 0;
    if (!lb) {
        if (d->rf_loopback_active) {
            USDR_LOG("UDEV", USDR_LOG_WARNING, "Disable RF LOOPBACK\n");
            res = res ? res : lms6002d_rf_loopback_dis(&d->lms);
            d->rf_loopback_active = false;
        }
    } else {
        if (!d->rf_loopback_active) {
            USDR_LOG("UDEV", USDR_LOG_WARNING, "Enabling RF LOOPBACK\n");
            res = res ? res : lms6002d_rf_loopback_en(&d->lms);
            d->rf_loopback_active = true;
        }
    }
    return res;
}

int usdr_rfic_fe_set_rxlna(struct usdr_dev *d,
                           const char *lna, bool lb)
{
    int res = get_antenna_cfg_by_name(lna, d->cfg_auto_rx, SIZEOF_ARRAY(d->cfg_auto_rx));
    USDR_LOG("UDEV", USDR_LOG_INFO, "RX_PATH set to %s from `%s`\n", (res < 0) ? "AUTO" : d->cfg_auto_rx[res].name0, lna);

    if (res == -1) {
        d->rx_rfic_path = USDR_RX_AUTO;
        res = _usdr_signal_event(d, USDR_RX_LNA_CHANGED);
        res = res ? res : usdr_rfic_switch_loopback(d, lb);
        return res;
    }

    d->rx_rfic_path = res;
    res = _usdr_set_lna_rx(d, d->rx_rfic_path);
    res = res ? res : usdr_rfic_switch_loopback(d, lb);
    return res;
}

int usdr_rfic_fe_set_txlna(struct usdr_dev *d,
                           const char *lna)
{
    int res = get_antenna_cfg_by_name(lna, d->cfg_auto_tx, SIZEOF_ARRAY(d->cfg_auto_tx));
    USDR_LOG("UDEV", USDR_LOG_INFO, "TX_PATH set to %s from `%s`\n", (res < 0) ? "AUTO" : d->cfg_auto_tx[res].name0, lna);

    if (res == -1) {
        d->tx_rfic_path = USDR_TX_AUTO;
        return _usdr_signal_event(d, USDR_TX_LNA_CHANGED);
    }

    d->tx_rfic_path = res;
    return _usdr_set_lna_tx(d, d->tx_rfic_path);
}


int usdr_set_rx_port_switch(struct usdr_dev *d, unsigned path)
{
    USDR_LOG("UDEV", USDR_LOG_INFO, "RXSW:%d EXT_MIXER_EN:%d\n", path & 1, path >> 1);
    int res = 0;
    bool mixer_en = (path >> 1) ? true : false;
    res = (res) ? res : dev_gpo_set(d->base.dev, IGPO_RXSW, path & 1);
    res = (res) ? res : _usdr_rx_mixer_en(d, mixer_en);

    if (mixer_en != d->mexir_en) {
        d->mexir_en = mixer_en;
        res = (res) ? res : si5332_set_port3_en(d->base.dev, 0, I2C_BUS_SI5332A, d->mexir_en, d->tx_run);
    }
    return res;
}

int usdr_set_tx_port_switch(struct usdr_dev *d, unsigned path)
{
    USDR_LOG("UDEV", USDR_LOG_INFO, "TXSW:%d\n", path);
    return dev_gpo_set(d->base.dev, IGPO_TXSW, path);
}

int usdr_calib_dc(struct usdr_dev *d, bool rx)
{
    int res;
    res = rx ? _usdr_lms6002_dc_calib_rx(d) : _usdr_lms6002_dc_calib_tx(d);

    USDR_LOG("UDEV", USDR_LOG_INFO, "DC %s - Calibration done\n", rx ? "RX" : "TX");
    return res;
}


int usdr_gettemp(struct usdr_dev *d, int* temp256)
{
    return tmp114_temp_get(d->base.dev, 0, I2C_BUS_TEMP, temp256);
}


// Calibration
int usdr_tx_iqimb_set(usdr_dev_t* d, int iq_amp_imb, int phase_imb)
{
    d->tx_corr.ampl = (int64_t)iq_amp_imb * IMB_AMPL_MAX / INT16_MAX;
    d->tx_corr.pahse = phase_imb;

    return usdr_txupdate_cal(d);
}

int usdr_rx_iqimb_set(usdr_dev_t* d, int iq_amp_imb, int phase_imb)
{
    d->rx_corr.ampl = (int64_t)iq_amp_imb * IMB_AMPL_MAX / INT16_MAX;
    d->rx_corr.pahse = phase_imb;

    return usdr_rxupdate_cal(d);
}

int usdr_rxdccorr(struct usdr_dev *d, uint64_t *ov)
{
    int out;
    int res = phy_do_meas_nco_avg(d->lms.dev, REG_CFG_PHY_0, 32767, 0, 1, &out);

    *ov = out;
    return res;
}

static
int usdr_set_corr_param(usdr_dev_t* d, int channel, int corr_type, int value)
{
    unsigned type = (corr_type & 0xff);
    bool rx = (corr_type >> CORR_DIR_OFF) == CORR_DIR_RX;
    struct imb_data* imb_corr = rx ? &d->rx_corr : &d->tx_corr;

    switch (type) {
    case CORR_PARAM_I:
    case CORR_PARAM_Q:
        USDR_LL_LOG(d->base.dev, "LMS6", USDR_LOG_INFO, "Set %s%s%s to %d\n",
                    rx ? "RX" : "TX",
                    (channel == 0) ? "A" : "B",
                    type == CORR_PARAM_I ? "I" : "Q",
                    value);
        if (type == CORR_PARAM_Q) {
            imb_corr->dc_i = value;
        } else {
            imb_corr->dc_q = value;
        }

        if (rx) {
            return -EINVAL;
        } else {
            return d->cal_txlo_dig ?
                usdr_tx_dccorr(d, imb_corr->dc_i, imb_corr->dc_q) :
                usdr_tx_vga1_dccorr(d, imb_corr->dc_i, imb_corr->dc_q);
        }

    case CORR_PARAM_A:
        USDR_LL_LOG(d->base.dev, "LMS6", USDR_LOG_INFO, "Set %sA to %d\n", rx ? "RX" : "TX", value);
        imb_corr->pahse = value;
        return usdr_update_cal(d, rx);

    case CORR_PARAM_GIQ:
        USDR_LL_LOG(d->base.dev, "LMS6", USDR_LOG_INFO, "Adjust %sGIQ to %d\n",
                    rx ? "RX" : "TX", value);
        imb_corr->ampl = value;
        return usdr_update_cal(d, rx);

    case CORR_OP_SET_FREQ:
        return lms6002d_tune_pll(&d->lms, !rx, value);

    case CORR_OP_SET_BW:
        return lms6002d_set_bandwidth(&d->lms, !rx, value);

    case CORR_OP_SET_GAIN:
        if (rx) {
            unsigned ngain = d->rx_vga1 + value + GAIN_RX_VGA1_MIN;
            if (ngain > GAIN_RX_VGA1_MAX)
                return -E2BIG;

            return lms6002d_set_rxvga1_gain(&d->lms, _lms6002d_rxvga1_db_to_int(ngain));
        } else {
            if (value > 21)
                return -E2BIG;

            return lms6002d_set_txvga1_gain(&d->lms, 10 + (unsigned)value);
        }

    default:
        return -EINVAL;
    }

    return 0;
}

// Codes of the digital TX DC correction (usdr_tx_dccorr()) for one LSB of the DAC: the FPGA adds the
// correction 3 bits below the LSB of the 12 bit DAC sample and truncates the sum, so with the TX idle the DC
// changes every 8 codes only
#define USDR_TX_DCCORR_STEP 8

static
int usdrcal_set_corr_param(void* param, int channel, int corr_type, int value)
{
    usdr_dev_t *d = (usdr_dev_t *)param;
    return usdr_set_corr_param(d, channel, corr_type, value);
}

static
int usdrcal_do_meas_nco_avg(void* param, int channel, unsigned logduration, int* func)
{
    usdr_dev_t *d = (usdr_dev_t *)param;
    // 65536 samples for every unit; the 32 bit sums of the estimator take 15 units of full scale samples at most
    unsigned acc_idx = 1u << ((logduration > 3) ? 3 : logduration);
    double i, q;
    int res = phy_do_meas_nco_mean(d->lms.dev, REG_CFG_PHY_0, channel, acc_idx, &i, &q);
    if (res)
        return res;

    *func = phy_dc_estim_dbfs(i - d->cal_meas_offset[0], q - d->cal_meas_offset[1], 32767);
    USDR_LL_LOG(d->lms.dev, "LMS6", USDR_LOG_INFO, "MEAS[%d] = %.3f\n", channel, *func / 1e3);
    return 0;
}

// The DC estimator reads its samples after rounding, which leaves an offset at 0 Hz, where the NCO puts what is
// measured: (-0.5, -0.5) LSB, -93 dBFS, on the FPGA of 2026-12. Through the TX loopback of the uSDR Pro front end
// the TX LO leakage of one LSB of the DAC is -80 to -100 dBFS, so the offset is taken off. It is read with the
// TX idle and the RX tuned as calibrate_txlo_grid() tunes it, with the NCO at a frequency with no signal at it:
// not the leakage at +off, its image at -off, nor the RX DC
static int _usdr_cal_meas_offset(usdr_dev_t *d, const struct calibrate_ops* cops)
{
    int32_t freqoff = (((int64_t)cops->rxsamplerate * cops->rxtxlo_frac) >> 31);
    double i, q;
    int res = 0;

    d->cal_meas_offset[0] = d->cal_meas_offset[1] = 0;
    res = res ? res : usdr_tx_gen_set(d, true, 0x3, 0, 0);
    res = res ? res : lms6002d_tune_pll(&d->lms, false, (unsigned)cops->txfrequency - freqoff);
    res = res ? res : _usdr_set_nco(d, true, cops->channel, 1.5 * freqoff);
    res = res ? res : phy_do_meas_nco_mean(d->lms.dev, REG_CFG_PHY_0, cops->channel, 8, &i, &q);
    if (res)
        return res;

    d->cal_meas_offset[0] = i;
    d->cal_meas_offset[1] = q;
    USDR_LL_LOG(d->lms.dev, "LMS6", USDR_LOG_WARNING, "CAL: DC estimator offset I=%.3f Q=%.3f LSB (%.1f dBFS)\n",
                i, q, phy_dc_estim_dbfs(i, q, 32767) / 1e3);
    return 0;
}

static
int usdrcal_set_tx_testsig(void* param, int channel, int32_t freqoffset, unsigned pwr)
{
    usdr_dev_t *d = (usdr_dev_t *)param;
    int res = 0;
    int clamp_pwr = (pwr > 30000) ? 30000 : pwr;
    // pwr 0 is the TX idle: the generator on, sending zeros
    res = res ? res : usdr_tx_gen_set(d, true, 0x3, clamp_pwr, 0);
    res = res ? res : _usdr_set_nco(d, false, 0, freqoffset);
    res = res ? res : _usdr_set_nco(d, false, 1, freqoffset);
    return res;
}

static
int usdrcal_set_nco_offset(void* param, int channel, int32_t freqoffset)
{
    usdr_dev_t *d = (usdr_dev_t *)param;
    return _usdr_set_nco(d, true, channel, freqoffset);
}

static
int usdrcal_init_calibrate(usdr_dev_t *d, struct calibrate_ops* ops, unsigned channel, unsigned rxlo, unsigned txlo)
{
    ops->adcrate = d->adc_clk;
    ops->dacrate = d->dac_clk;
    ops->rxsamplerate = ops->adcrate / d->rxbb_decim;
    ops->txsamplerate = ops->dacrate / d->txbb_intr;

    ops->rxfrequency = rxlo;
    ops->txfrequency = txlo;
    ops->channel = channel;
    ops->deflogdur = ops->rxsamplerate / 20e6;
    ops->defstop = -120000;
    ops->param = d;

    // Make very odd fraction not to fall harmonics into the same bins after nyquist
    ops->rxtxlo_frac = ((uint64_t)INT_MAX + 1) / 9.0187;
    ops->rxiqimb_frac = ((uint64_t)INT_MAX + 1) / 5.1031;
    ops->txiqimb_frac = ((uint64_t)INT_MAX + 1) / 11.1076;
    ops->rxiqtmb_tx_off = 0;

    ops->coarse_mode = 0;

    ops->rxbw_factor = 2.45;
    ops->txbw_factor = 2.45;

    ops->txlo_iq_corr.max = 2047;
    ops->txlo_iq_corr.min = -2047;

    ops->tximb_iq_corr.max = IMB_AMPL_MAX;
    ops->tximb_iq_corr.min = -IMB_AMPL_MAX;

    ops->tximb_ang_corr.max = IMB_PHASE_MAX;
    ops->tximb_ang_corr.min = -IMB_PHASE_MAX;

    ops->rxlo_iq_corr.max = 63;
    ops->rxlo_iq_corr.min = -63;

    ops->rximb_iq_corr.max = IMB_AMPL_MAX;
    ops->rximb_iq_corr.min = -IMB_AMPL_MAX;

    ops->rximb_ang_corr.max = IMB_PHASE_MAX;
    ops->rximb_ang_corr.min = -IMB_PHASE_MAX;

    ops->set_nco_rx_offset = &usdrcal_set_nco_offset; // RX NCO offset
    ops->set_corr_param = &usdrcal_set_corr_param;
    ops->do_meas_nco_avg = &usdrcal_do_meas_nco_avg;
    ops->set_tx_testsig = &usdrcal_set_tx_testsig;

    return 0;
}

// The TX loopback of the Pro front end off, the RX path selected before back, also after a failure
static int _usdr_cal_fe_txlb_off(usdr_dev_t *d, unsigned rfe_gain_lna_sel)
{
    int res = usdr_pro_fe_cal_txlb_set(&d->pro_fe, false, 0, NULL);
    int res_path = lms6002d_set_rx_path(&d->lms, rfe_gain_lna_sel);
    if (res == -EINVAL) {
        res = 0; // It was not on
    }
    return res ? res : res_path;
}

int usdr_calibrate(usdr_dev_t *d, unsigned channel, unsigned param, int* sarray)
{
    int res = 0;
    struct calibrate_ops cops;
    lldev_t dev = d->lms.dev;
    bool externallb = ((param & USDR_CAL_EXT_FB) == USDR_CAL_EXT_FB);
    // The TX calibration of a uSDR Pro takes the loopback of its front end, behind the PAs, unless the RFIC
    // loopback is asked for (USDR_CAL_INT_FB). That of the RFIC is ahead of the PAs, with its own PA off.
    // Measured on one board (2026-12-19), TX idle, 250..3800 MHz: the front end loopback leaves the TX LO
    // leakage at -59 dBc (median), within 3 dB of the best correction code at 24 of 37 frequencies; the RFIC
    // one at -53 dBc, -36 dBc at 3.7 GHz. At some frequencies (300, 800, 1600 MHz) the front end loopback sees
    // TX LO by another path too, and its null is 2..3 DAC LSB off that at the antenna
    bool fe_lb = d->has_pro_fe && !externallb && ((param & USDR_CAL_INT_FB) != USDR_CAL_INT_FB);
    bool norestore = false;
    bool usedualtx = ((param & USDR_CAL_DUAL_RXLO) == USDR_CAL_DUAL_RXLO);

    unsigned coarse = (((param & USDR_CAL_COARSE_1) == USDR_CAL_COARSE_1) ? 1 : 0) |
                      (((param & USDR_CAL_COARSE_2) == USDR_CAL_COARSE_2) ? 2 : 0);
    unsigned tx_lo = d->tx_lo;
    unsigned rx_lo = d->rfic_rx_lo;
    unsigned rfe_gain_lna_sel = (d->lms.rfe_gain_lna_sel & 0x30) >> 4; // Fixme!
    cops.coarse_mode = coarse;

    if (tx_lo) {
        tx_lo -= d->tx_exten_lo;
    }
    if (rx_lo) {
        rx_lo -= d->rx_exten_lo;
    }
    res = res ? res : usdrcal_init_calibrate(d, &cops, channel, rx_lo, tx_lo);

    if (d->tx_exten_lo) {
        // Extend meas to fit RX
        cops.txfrequency += 0.2 * cops.txsamplerate;
    }

    if ((param & USDR_CAL_RXLO) && (rx_lo > 0)) {
        USDR_LL_LOG(dev, "LMS6", USDR_LOG_INFO, "------------------ Calibration RXLO(%c) ------------------\n", 'A' + channel);
    }

    if ((param & USDR_CAL_RXIQIMB) && (rx_lo > 0)) {
        USDR_LL_LOG(dev, "LMS6", USDR_LOG_INFO, "------------------ Calibration RXIQIMB(%c) ------------------\n", 'A' + channel);
        if (tx_lo == 0 || !d->tx_pwren) {
            USDR_LL_LOG(dev, "LMS6", USDR_LOG_WARNING, "TX frontend was down, powering up\n");
            res = res ? res : _usdr_pwr_state(d, true, true);
            res = res ? res : usleep(500000);
            res = res ? res : usdr_txupdate_cal(d);
        }
        if (!externallb) {
            res = res ? res : lms6002d_rf_loopback_en(&d->lms);
        }
        res = (res) ? res : calibrate_rxiqimb(&cops);
        if (res == -ENAVAIL) {
            USDR_LL_LOG(dev, "LMS6", USDR_LOG_WARNING, " RXIQIMB failed!\n");
            res = 0;
            cops.i = cops.q = 0;
        } else if (res) {
            return res;
        }
        if (tx_lo) {
            res = res ? res : lms6002d_tune_pll(&d->lms, true, tx_lo);
            if (res == -ERANGE) {
                USDR_LL_LOG(dev, "LMS6", USDR_LOG_ERROR, "Unable to restore TX_LO=%.3f: out of range\n", tx_lo / 1e6);
                res = lms6002d_disable_pll(&d->lms, true);
            } else if (res == -ENOLCK) {
                USDR_LL_LOG(dev, "LMS6", USDR_LOG_ERROR, "Unable to restore TX_LO=%.3f: unable to lock PLL\n", tx_lo / 1e6);
                res = 0;
            }
        } else {
            res = res ? res : lms6002d_disable_pll(&d->lms, true);
        }
        if (!externallb) {
            res = res ? res : lms6002d_rf_loopback_dis(&d->lms);
        }
        if (res) {
            USDR_LL_LOG(dev, "LMS6", USDR_LOG_WARNING, " RXIQIMB failed: res=%d\n", res);
            return res;
        }
        if (sarray) {
            sarray[ 2 * 2 + 0] = cops.i;
            sarray[ 2 * 2 + 1] = cops.q;
        }
    }

    if ((param & (USDR_CAL_TXLO | USDR_CAL_TXIQIMB)) && (tx_lo > 0)) {
        bool tx_set = true;
        if (rx_lo == 0 || !d->rx_pwren) {
            USDR_LL_LOG(dev, "LMS6", USDR_LOG_WARNING, "RX frontend was down, powering up and performing DC alignment\n");
            res = res ? res : _usdr_pwr_state(d, false, true);
            res = res ? res : usleep(500000);
            res = res ? res : lms6002d_tune_pll(&d->lms, false, 320e6);
            res = res ? res : usdr_calib_dc(d, true);
            res = res ? res : usdr_rxupdate_cal(d);
            tx_set = false;
        }
        if (tx_set || d->tx_exten_lo) {
            res = res ? res : lms6002d_tune_pll(&d->lms, true, cops.txfrequency);
        }

        if (fe_lb) {
            // The loopback of the Pro front end: the TX output behind the PAs, through the RX filter
            // for the TX frequency, to the RFIC input that filter ends at
            unsigned fe_rx = USDR_PRO_FE_RFIC_RX_W;
            // txfrequency is an int, over 2^31 Hz it is negative: unsigned, not sign extended
            res = res ? res : usdr_pro_fe_cal_txlb_set(&d->pro_fe, true, (unsigned)cops.txfrequency, &fe_rx);
            res = res ? res : lms6002d_set_rx_path(&d->lms, fe_rx == USDR_PRO_FE_RFIC_RX_H ? RXPATH_LNA2 : RXPATH_LNA1);
            if (res) {
                _usdr_cal_fe_txlb_off(d, rfe_gain_lna_sel);
                return res;
            }
        } else if (!externallb) {
            unsigned lb_path = 1; // TODO select RX path for LB
            res = res ? res : lms6002d_set_rx_path(&d->lms, lb_path);
            res = res ? res : lms6002d_rf_loopback_en(&d->lms);
        }
        if (res)
            return res;

        if (param & USDR_CAL_TXLO) {
            USDR_LL_LOG(dev, "LMS6", USDR_LOG_INFO, "------------------ Calibration TXLO(%c) ------------------\n", 'A' + channel);
            int8_t fst_i, fst_q;
            if (usedualtx) {
                d->cal_txlo_dig = false;
                cops.txlo_iq_corr.max = 127;
                cops.txlo_iq_corr.min = -128;
                res = (res) ? res : calibrate_txlo(&cops);
                if (res) {
                    USDR_LL_LOG(dev, "LMS6", USDR_LOG_WARNING, " TXLO first stage failed: res=%d\n", res);
                    if (fe_lb) {
                        _usdr_cal_fe_txlb_off(d, rfe_gain_lna_sel);
                    }
                    return res;
                }
                fst_i = cops.i;
                fst_q = cops.q;
            }
            d->cal_txlo_dig = true;
            res = (res) ? res : _usdr_cal_meas_offset(d, &cops);
            res = (res) ? res : calibrate_txlo_grid(&cops, USDR_TX_DCCORR_STEP);
            d->cal_meas_offset[0] = d->cal_meas_offset[1] = 0;
            if (res) {
                USDR_LL_LOG(dev, "LMS6", USDR_LOG_WARNING, " TXLO failed: res=%d\n", res);
                if (fe_lb) {
                    _usdr_cal_fe_txlb_off(d, rfe_gain_lna_sel);
                }
                return res;
            }
            if (usedualtx) {
                USDR_LL_LOG(dev, "LMS6", USDR_LOG_WARNING, " TXLO Dual stage result: Fist={I=%d Q=%d} Second={I=%d Q=%d}\n", fst_i, fst_q, cops.i, cops.q);
            }
            if (sarray) {
                sarray[ 2 * 1 + 0] = cops.i;
                sarray[ 2 * 1 + 1] = cops.q;
            }
        }

        if (param & USDR_CAL_TXIQIMB) {
            uint8_t old_txvga1 = d->lms.trf_vga1_gain;
            USDR_LL_LOG(dev, "LMS6", USDR_LOG_INFO, "------------------ Calibration TXIQIMB(%c) ------------------\n", 'A' + channel);
            res = res ? res : lms6002d_set_txvga1_gain(&d->lms, 28);
            res = res ? res : calibrate_txiqimb(&cops);
            if (res == -ENAVAIL) {
                USDR_LL_LOG(dev, "LMS6", USDR_LOG_WARNING, " TXIQIMB failed!\n");
                res = 0;
                cops.i = cops.q = 0;
            }
            res = res ? res : lms6002d_set_txvga1_gain(&d->lms, old_txvga1);
            if (res) {
                USDR_LL_LOG(dev, "LMS6", USDR_LOG_WARNING, " TXIQIMB failed: res=%d\n", res);
                if (fe_lb) {
                    _usdr_cal_fe_txlb_off(d, rfe_gain_lna_sel);
                }
                return res;
            }
            if (sarray) {
                sarray[ 2 * 3 + 0] = cops.i;
                sarray[ 2 * 3 + 1] = cops.q;
            }
        }

        if (!norestore) {
            if (d->tx_exten_lo) {
                res = res ? res : lms6002d_tune_pll(&d->lms, true, tx_lo);
            }
            if (rx_lo > 0) {
                res = res ? res : lms6002d_tune_pll(&d->lms, false, rx_lo);
                if (res == -ERANGE) {
                    USDR_LL_LOG(dev, "LMS6", USDR_LOG_ERROR, "Unable to restore RX_LO=%.3f: out of range\n", rx_lo / 1e6);
                    res = lms6002d_disable_pll(&d->lms, false);
                } else if (res == -ENOLCK) {
                    USDR_LL_LOG(dev, "LMS6", USDR_LOG_ERROR, "Unable to restore RX_LO=%.3f: unable to lock PLL\n", rx_lo / 1e6);
                    res = 0;
                }
            } else {
                res = res ? res : lms6002d_disable_pll(&d->lms, false);
            }
            if (fe_lb) {
                int res_lb = _usdr_cal_fe_txlb_off(d, rfe_gain_lna_sel);
                res = res ? res : res_lb;
            } else if (!externallb) {
                res = res ? res : lms6002d_set_rx_path(&d->lms, rfe_gain_lna_sel);
                res = res ? res : lms6002d_rf_loopback_dis(&d->lms);
            }
            res = res ? res : lms6002d_set_rxvga1_gain(&d->lms, _lms6002d_rxvga1_db_to_int(d->rx_vga1 + GAIN_RX_VGA1_MIN));
            if (res) {
                USDR_LL_LOG(dev, "LMS6", USDR_LOG_WARNING, "restore configuration failed: res=%d\n", res);
                return res;
            }
        }

    }

    if (norestore)
        return res;

    res = res ? res : usdr_tx_gen_set(d, false, 0, 0, 0); // Restore TX BB
    res = res ? res : usdr_restore_nco(d, true);          // RXNCO
    res = res ? res : usdr_restore_nco(d, false);         // TXNCO

    if (!d->rx_bw.set) {
        res = res ? res : _usdr_update_bandwidth(d, false);
    } else {
        res = res ? res : lms6002d_set_bandwidth(&d->lms, false, d->rx_bw.value);
    }

    if (!d->tx_bw.set) {
        res = res ? res : _usdr_update_bandwidth(d, true);
    } else {
        res = res ? res : lms6002d_set_bandwidth(&d->lms, true, d->tx_bw.value);
    }

    if (rx_lo == 0) {
        _usdr_pwr_state(d, false, false);
    }
    if (tx_lo == 0) {
        _usdr_pwr_state(d, true, false);
    }
    return res;
}
