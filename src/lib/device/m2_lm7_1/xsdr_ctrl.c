// Copyright (c) 2023-2024 Wavelet Lab
// SPDX-License-Identifier: MIT

#include <usdr_port.h>
#include "xsdr_ctrl.h"

#include "../hw/lp8758/lp8758.h"
#include "../hw/tmp114/tmp114.h"
#include "../hw/tmp108/tmp108.h"
#include "../hw/dac80501/dac80501.h"
#include "../hw/at24/at24.h"

#include <usdr_logging.h>
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <limits.h>

#include "../cal/cal_lo_iqimb.h"
#include "../cal/cal_filt.h"
#include "../ipblks/streams/sfe_rx_4.h"
#include "../ipblks/xlnx_mmcm.h"
#include "../ipblks/fgearbox.h"

#ifndef MAX
#define MAX(x,y) (((x) > (y)) ? (x) : (y))
#endif

enum {
    DRP_MMCM_PORT_RX = 0,
    DRP_MMCM_PORT_TX = 1,
};

// SSDR RF routing infortmation
// ------------------------------
// LMS8_CHA <= TXOUT_A_2 <= BAND2
// LMS8_CHB <= TXOUT_B_2 <= BAND2
// LMS8_CHC => RXIN_A_2  => LNA_H
// LMS8_CHD => RXIN_B_2  => LNA_H
// ------------------------------
//                       <= BAND1
//                       <= BAND1
//                       => LNA_W
//                       => LNA_W
// ------------------------------
// loopback configuration:
//   Band2 -- LNA_L
//   Band1 -- LNA_W / LNA_H

// SSDRrev2.5
// rxsw[1]: 0 -- RF1 --  LNA1 (W)
// rxsw[1]: 1 -- RF2 --  LNA3 (L)

enum {
    XSDR_INT_REFCLK = 26000000,
    // Two-channel LML works up to here with the LMS 1.25V rail at 1360 mV (12 of 12 opens on xSDR at
    // 72..80 MSPS, 6 of 12 at 82); above it the link goes single-channel double pump. It was 72 MSPS
    XSDR_SISO_RATE = 80000000,
};

// 1001011 - PDAC80501MDQFT
// 1100010 - MCP4725A1T
enum BUSIDX_mp_lm7_1_rev000 {
    I2C_BUS_LP8758_FPGA    = MAKE_LSOP_I2C_ADDR(0, 0, I2C_DEV_PMIC_FPGA),
    I2C_BUS_LP8758_LMSINIT = MAKE_LSOP_I2C_ADDR(0, 1, I2C_DEV_PMIC_FPGA),

    I2C_BUS_TMP_108        = MAKE_LSOP_I2C_ADDR(0, 0, I2C_DEV_TMP108A_A0_SDA),
    I2C_BUS_TMP_114        = MAKE_LSOP_I2C_ADDR(0, 0, I2C_DEV_TMP114NB),

    I2C_BUS_DAC_MCP4725    = MAKE_LSOP_I2C_ADDR(0, 0, 0x62),
    I2C_BUS_DAC80501       = MAKE_LSOP_I2C_ADDR(0, 0, I2C_DEV_DAC80501M_A0_SCL),

    I2C_BUS_FRONTEND       = MAKE_LSOP_I2C_ADDR(0, 1, 0),
};

static int _dac_mcp4725_set_vout(lldev_t dev, subdev_t subdev, unsigned val)
{
    uint8_t data[2] = { ((val >> 12) & 0x0f), ((val >> 4) & 0xff) };
    return lowlevel_get_ops(dev)->ls_op(dev, subdev,
                                        USDR_LSOP_I2C_DEV, I2C_BUS_DAC_MCP4725,
                                        0, NULL, 2, data);
}

static int _dac_mcp4725_get_vout(lldev_t dev, subdev_t subdev, uint32_t *val)
{
    return lowlevel_get_ops(dev)->ls_op(dev, subdev,
                                        USDR_LSOP_I2C_DEV, I2C_BUS_DAC_MCP4725,
                                        4, val, 0, NULL);
}


enum dac_x0501_regs {
    NOOP = 0,    //No operation NOOP Register
    DEVID = 1,   //Device identification DEVID Register
    SYNC = 2,    //Synchronization SYNC Register
    CONFIG = 3,  //Configuration CONFIG Register
    GAIN = 4,    //Gain GAIN Register
    TRIGGER = 5, //Trigger TRIGGER Register
    STATUS = 7,  //Status STATUS Register
    DAC = 8,     //Digital-to-analog converter
};

static int _dac_x0501_set_reg(lldev_t dev, subdev_t subdev, uint8_t reg, uint16_t val)
{
    uint8_t data[3] = { reg, (val >> 8), (val) };
    return lowlevel_get_ops(dev)->ls_op(dev, subdev,
                                        USDR_LSOP_I2C_DEV, I2C_BUS_DAC80501,
                                        0, NULL, 3, data);
}

static int _dac_x0501_get_reg(lldev_t dev, subdev_t subdev, uint8_t reg, uint16_t* oval)
{
    return lowlevel_get_ops(dev)->ls_op(dev, subdev,
                                        USDR_LSOP_I2C_DEV, I2C_BUS_DAC80501,
                                        2, oval, 1, &reg);
}

static int dev_gpo_set(lldev_t dev, unsigned bank, unsigned data)
{
    return lowlevel_reg_wr32(dev, 0, 0, ((bank & 0x7f) << 24) | (data & 0xff));
}

static int dev_gpi_get32(lldev_t dev, unsigned bank, unsigned* data)
{
    return lowlevel_reg_rd32(dev, 0, 16 + (bank / 4), data);
}

static int _xsdr_init_revx(xsdr_dev_t *d, unsigned hwid);
static int _xsdr_init_revo(xsdr_dev_t *d);

static int _xsdr_checkpwr(xsdr_dev_t *d)
{
    USDR_LL_LOG(d->base.lmsstate.dev, "XDEV", USDR_LOG_ERROR, "checkpwr: %d\n", d->pwr_en);
    if (!d->pwr_en) {
       return xsdr_pwren(d, true);
    }
    return 0;
}

int xsdr_config_rcvdly(xsdr_dev_t *d, unsigned type, unsigned val)
{
    lldev_t dev = d->base.lmsstate.dev;
    unsigned subdev = d->base.lmsstate.subdev;

    uint32_t cmd = (1u << 31) | (((type + 14) & 0x7f) << 24) | (val & 0xffff);

    return lowlevel_reg_wr32(dev, subdev, REG_CFG_PHY_0, cmd);
}

int xsdr_set_samplerate(xsdr_dev_t *d,
                        unsigned rxrate, unsigned txrate,
                        unsigned adcclk, unsigned dacclk)
{
    return xsdr_set_samplerate_ex(d, rxrate, txrate, adcclk, dacclk, 0);
}


enum {
    PHY_REG_PORT_CTRL    = 0,
    PHY_REG_MMCM_DRP     = 1,
    PHY_REG_MMCM_CTRL    = 2,
    PHY_REG_MMCM_PSINC   = 3,
    PHY_REG_DLY_VALUE    = 4,
    PHY_REG_PORT_IQSEL   = 5,
    PHY_REG_LFSR_GEN     = 6,
    PHY_REG_IQAB_GEN     = 7,
    PHY_REG_IQAB_PSHA    = 8,
    PHY_REG_IQAB_PSHB    = 9,
};

enum {
    PHY_REG_RXBANK_CTRL = 0,    // Control registers
    PHY_REG_RXBANK_MMCM = 1,    // MMCM registers
    PHY_REG_RXBANK_CLKMEAS = 2,
    PHY_REG_RXBANK_LFSRCHK = 3, // LFSR control
    PHY_REG_RXBANK_IQABCHK = 4, // IQAB control
    PHY_REG_RXBANK_CAPTURE = 5, // IQ capture
    PHY_REG_RXBANK_DC_EST  = 6, // DC estimator

    PHY_REG_RXBANK_CLKDLY = 14, // Clock delay
    PHY_REG_RXBANK_FRMDLY = 15, // Frame delay
};

// PHY_REG_RXBANK_CTRL registers
enum {
    ADDR_CTRL_DESER = 0,
    ADDR_CTRL_MMCM = 1,
    ADDR_CTRL_MAN = 2,
};

// PHY_REG_RXBANK_DC_EST
enum {
    ADDR_DC_EST_RESET = 0,
    ADDR_DC_EST_ACCM = 1,
};


int xsdr_phy_rx_reg(xsdr_dev_t *d, bool wr, uint8_t bank, uint8_t addr, uint16_t val)
{
    uint32_t reg = (wr ? 0x80000000 : 0) | (((uint32_t)bank & 0x7f) << 24) | ((uint32_t)(addr & 0xff) << 16) | val;
    return lowlevel_reg_wr32(d->base.lmsstate.dev, d->base.lmsstate.subdev, REG_CFG_PHY_0, reg);
}

int xsdr_phy_en_lfsr_checker_mimo(xsdr_dev_t *d, bool en)
{
    int res = 0;
    if (!en) {
        res = res ? res : xsdr_phy_rx_reg(d, true, PHY_REG_RXBANK_IQABCHK, 0, 0);
        res = res ? res : xsdr_phy_rx_reg(d, true, PHY_REG_RXBANK_LFSRCHK, 0, 0x0f);
        return res;
    }

    res = res ? res : xsdr_phy_rx_reg(d, true, PHY_REG_RXBANK_IQABCHK, 0, 0);
    res = res ? res : xsdr_phy_rx_reg(d, true, PHY_REG_RXBANK_LFSRCHK, 0, 0x0f);
    res = res ? res : xsdr_phy_rx_reg(d, true, PHY_REG_RXBANK_LFSRCHK, 0, 0xf0);
    return res;
}

int xsdr_phy_en_iqab_checker_mimo(xsdr_dev_t *d, bool en)
{
    int res = 0;
    res = res ? res : xsdr_phy_rx_reg(d, true, PHY_REG_RXBANK_LFSRCHK, 0, 0x0f);
    res = res ? res : xsdr_phy_rx_reg(d, true, PHY_REG_RXBANK_IQABCHK, 0, 0);
    usleep(1);
    res = res ? res : xsdr_phy_rx_reg(d, true, PHY_REG_RXBANK_IQABCHK, 0, en ? 1 : 0);
    return res;
}

int xsdr_phy_lfsr_mimo_state_s(xsdr_dev_t *d, int ridx, uint32_t* v)
{
    int res = 0;
    res = res ? res : xsdr_phy_rx_reg(d, false, PHY_REG_RXBANK_LFSRCHK, ridx, 0);
    res = res ? res : usleep(1);
    res = res ? res : lowlevel_reg_rd32(d->base.lmsstate.dev, 0, REG_CFG_PHY_0, v);
    return res;
}

int xsdr_phy_capture_start(xsdr_dev_t *d, bool start)
{
    return xsdr_phy_rx_reg(d, true, PHY_REG_RXBANK_CAPTURE, 0, start ? 1 : 0);
}

int xsdr_phy_capture_get_item(xsdr_dev_t *d, bool chb, unsigned idx, uint32_t* v)
{
    int res = 0;
    res = res ? res : xsdr_phy_rx_reg(d, false, PHY_REG_RXBANK_CAPTURE, (chb ? 0x80 : 0x00) | (idx & 0x7f), 0);
    res = res ? res : lowlevel_reg_rd32(d->base.lmsstate.dev, 0, REG_CFG_PHY_0, v);
    return res;
}

int xsdr_phy_capture_get(xsdr_dev_t *d, bool chb, unsigned count, uint32_t* odata)
{
    int res = 0;
    for (unsigned i = 0; i < count; i++) {
        do {
            res = res ? res : xsdr_phy_capture_get_item(d, chb, i, &odata[i]);
        } while (!res && odata[i] >> 24);
    }
    return res;
}

enum dc_estimations {
    DC_ESTIM_GEN = 0,
    DC_ESTIM_AI = 4,
    DC_ESTIM_AQ = 5,
    DC_ESTIM_BI = 6,
    DC_ESTIM_BQ = 7,
};

int xsdr_phy_dc_estim_start(xsdr_dev_t *d, bool start)
{
    return xsdr_phy_rx_reg(d, true, PHY_REG_RXBANK_DC_EST, ADDR_DC_EST_RESET, start ? 0 : 1);
}

int xsdr_phy_dc_estim_accum(xsdr_dev_t *d, unsigned accum)
{
    return xsdr_phy_rx_reg(d, true, PHY_REG_RXBANK_DC_EST, ADDR_DC_EST_ACCM, accum);
}

int xsdr_phy_dc_estim_get(xsdr_dev_t *d, enum dc_estimations v, int32_t* odata)
{
    int res = 0;
    res = res ? res : xsdr_phy_rx_reg(d, false, PHY_REG_RXBANK_DC_EST, v, 0);
    res = res ? res : lowlevel_reg_rd32(d->base.lmsstate.dev, 0, REG_CFG_PHY_0, (uint32_t*)odata);
    return res;
}

int xsdr_phy_lfsr_mimo_state(xsdr_dev_t *d, int type, uint32_t v[4])
{
    int res = 0;
    // Get BER statistics
    for (unsigned h = 0; h < 4; h++) {
        unsigned p = ((type & 0x3) << 2) | (h);
        res = res ? res : xsdr_phy_rx_reg(d, false, PHY_REG_RXBANK_LFSRCHK, p, 0);
        res = res ? res : usleep(1);
        res = res ? res : lowlevel_reg_rd32(d->base.lmsstate.dev, 0, REG_CFG_PHY_0, &v[h]);
    }

    return res;
}

int xsdr_phy_tx_reg(xsdr_dev_t *d, uint8_t addr, uint32_t val)
{
    return lowlevel_reg_wr32(d->base.lmsstate.dev, d->base.lmsstate.subdev, REG_CFG_PHY_1, (((uint32_t)addr) << 24) | (val & 0xffffff));
}

int xsdr_phy_en_lfsr_generator_mimo(xsdr_dev_t *d, bool en, bool lfsr)
{
    int res = 0;
    res = res ? res : xsdr_phy_tx_reg(d, PHY_REG_LFSR_GEN, 0);
    res = res ? res : usleep(1);
    res = res ? res : xsdr_phy_tx_reg(d, PHY_REG_IQAB_GEN, lfsr ? 0 : 1);
    res = res ? res : xsdr_phy_tx_reg(d, PHY_REG_LFSR_GEN, en ? 1 : 0);

    return res;
}

int xsdr_phy_load_iqab_check(xsdr_dev_t *d)
{
    int res = 0;
    for (unsigned u = 0; u < 32; u++) {
        res = res ? res : xsdr_phy_tx_reg(d, PHY_REG_IQAB_PSHA, 0xBBE441);
        res = res ? res : xsdr_phy_tx_reg(d, PHY_REG_IQAB_PSHB, 0x5A5969);
        res = res ? res : xsdr_phy_tx_reg(d, PHY_REG_IQAB_PSHA, 0xC42676);
        res = res ? res : xsdr_phy_tx_reg(d, PHY_REG_IQAB_PSHB, 0xF0F356);
    }
    return res;
}

// Fills the 64 entries pattern generator with a tone of `cycles` per 64 samples (negative: the other way), amp_a in
// channel A and amp_b in channel B (0: nothing there)
static int _xsdr_phy_load_tone(xsdr_dev_t *d, int32_t amp_a, int32_t amp_b, int cycles)
{
    int res = 0;
    const unsigned P = 64;
    for (unsigned u = 0; u < P; u++) {
        float s, c;
        float phase = 2 * M_PI * cycles * (float)u / P;
        sincosf(phase, &s, &c);

        // Chane I and Q since we load in reverse order
        const uint32_t data_a = (((int32_t)(amp_a * s) & 0xfff) << 12) | ((int32_t)(amp_a * c) & 0xfff);
        const uint32_t data_b = (((int32_t)(amp_b * s) & 0xfff) << 12) | ((int32_t)(amp_b * c) & 0xfff);

        res = res ? res : xsdr_phy_tx_reg(d, PHY_REG_IQAB_PSHA, data_a);
        res = res ? res : xsdr_phy_tx_reg(d, PHY_REG_IQAB_PSHB, data_b);
    }
    return res;
}

// The same tone in both channels, period must divide 64
static int _xsdr_phy_load_sincos(xsdr_dev_t *d, uint32_t amp, unsigned period)
{
    return _xsdr_phy_load_tone(d, (int32_t)amp, (int32_t)amp, 64 / period);
}

int xsdr_phy_load_sincos_64(xsdr_dev_t *d, uint32_t amp)
{
    return _xsdr_phy_load_sincos(d, amp, 64);
}

static int _xsdr_rxserdes_reset(xsdr_dev_t *d) {
    int res = 0;
    unsigned sisosdrflag = d->dpump ? 16 : d->base.lml_mode.rxsisoddr ? 8 : 0;
    //res = res ? res : lowlevel_reg_wr32(d->base.lmsstate.dev, d->base.lmsstate.subdev, REG_CFG_PHY_0, 0x80000007 | sisosdrflag);
    //res = res ? res : usleep(10);
    //res = res ? res : lowlevel_reg_wr32(d->base.lmsstate.dev, d->base.lmsstate.subdev, REG_CFG_PHY_0, 0x80000000 | sisosdrflag);
    res = res ? res : xsdr_phy_rx_reg(d, true, PHY_REG_RXBANK_CTRL, ADDR_CTRL_DESER, 0x80000007 | sisosdrflag);
    res = res ? res : usleep(10);
    res = res ? res : xsdr_phy_rx_reg(d, true, PHY_REG_RXBANK_CTRL, ADDR_CTRL_DESER, 0x80000000 | sisosdrflag);
    return res;
}

static int _xsdr_txserdes_reset(xsdr_dev_t *d) {
    int res = 0;
    unsigned sisosdrflag = d->dpump ? 16 : d->base.lml_mode.txsisoddr ? 16 : 0;

    // Reset OSERDESE2
    res = res ? res : xsdr_phy_tx_reg(d, PHY_REG_PORT_CTRL, 0 | sisosdrflag);
    res = res ? res : usleep(1);
    res = res ? res : xsdr_phy_tx_reg(d, PHY_REG_PORT_CTRL, 1 | sisosdrflag);
    return res;
}

int xsdr_override_drp(xsdr_dev_t *d, lsopaddr_t ls_op_addr,
                      size_t meminsz, void* pin, size_t memoutsz,
                      const void* pout)
{
    int res = 0;
    lldev_t dev = d->base.lmsstate.dev;
    unsigned subdev = d->base.lmsstate.subdev;
    unsigned port = (ls_op_addr >> 16) & 0xff;
    if (port != DRP_MMCM_PORT_TX)
        return -ENOENT;

    uint32_t drp_cmd = (ls_op_addr & 0x7f) << 16;
    if (meminsz == 2 && memoutsz == 0) {
    } else if (meminsz == 0 && memoutsz == 2) {
        drp_cmd |= (1 << 23) | (*((uint16_t*)pout));
    } else {
        return -EINVAL;
    }

    res = res ? res : xsdr_phy_tx_reg(d, PHY_REG_MMCM_DRP, drp_cmd);

    // Wait for transaction to process
    uint32_t rb;
    for (unsigned i = 0; i < 1000; i++) {
        res = res ? res : lowlevel_reg_rd32(dev, subdev, REG_CFG_PHY_1, &rb);
        if (res || (!(rb & (1 << 9))))
            break;

        usleep(10);
    }

    if (res)
        return res;

    USDR_LL_LOG(dev, "XDEV", USDR_LOG_DEBUG, "MMCM DRP_TX CMD=%08x RB=%08x\n", drp_cmd, rb);

    if (meminsz) {
        *((uint16_t*)pin) = rb >> 16;
    }
    return 0;
}

static struct mmcm_config_raw g_tx_cfg_raw;


int xsdr_phy_tx_iqsel(xsdr_dev_t *d, uint8_t iqsel)
{
    return xsdr_phy_tx_reg(d, PHY_REG_PORT_IQSEL, iqsel);
}

static int _xsdr_mmcm_pd(xsdr_dev_t *d)
{
    return xsdr_phy_tx_reg(d, PHY_REG_MMCM_CTRL, 2);
}

// sep_clkdiv -- experimental mode with dual MMCM path to CLK/CLKDIV
static int g_clk_reduce = 0;
int xsdr_configure_lml_mmcm_tx(xsdr_dev_t *d, bool rx_master, unsigned rxphase, unsigned txphase, unsigned txphase_off)
{
    const unsigned VCO_MIN = d->xilinx_usp ? MMCM_VCO_MIN_USP : MMCM_VCO_MIN;
    const unsigned VCO_MAX = d->xilinx_usp ? MMCM_VCO_MAX_USP : MMCM_VCO_MAX;

    bool nomul = d->dpump ? false :
        (rx_master) ? d->base.lml_mode.rxsisoddr || (d->base.rxtsp_div > 1) :
                      d->base.lml_mode.txsisoddr || (d->base.txtsp_div > 1);

    unsigned mmcm_ctrl_sel = (rx_master) ? 0 : 4;
    unsigned tx_mclk = d->base.cgen_clk / d->base.txcgen_div / d->base.lml_mode.txdiv;
    unsigned rx_mclk = d->base.cgen_clk / d->base.rxcgen_div / d->base.lml_mode.rxdiv;
    unsigned io_mclk = (rx_master) ? rx_mclk : tx_mclk;
    unsigned io_clk  = (nomul) ? io_mclk : io_mclk * 2;
    unsigned vco_div_io = (VCO_MAX  + io_clk - 1) / io_clk;
    bool sep_clkdiv = d->sep_clkdiv;

    // No MMCM in RX chain
    if (!d->mmcm_single && !d->mmcm_rx && rx_master)
        return 0;

    vco_div_io += g_clk_reduce;

    vco_div_io += (txphase_off > 2) ? 2 : txphase_off;

    if (vco_div_io > 63) {
        vco_div_io = 63;
    }

    int res = 0;
    struct mmcm_config_raw cfg_raw;
    memset(&cfg_raw, 0, sizeof(cfg_raw));
    cfg_raw.type = (d->xilinx_usp) ? MT_USP_MMCM : MT_7SERIES_MMCM;

    if (vco_div_io * io_clk < VCO_MIN) {
        if (nomul && !sep_clkdiv) {
            vco_div_io = (VCO_MAX  + io_clk - 1) / io_clk;
            if (vco_div_io % 2)
                vco_div_io++;

            if (vco_div_io > 126)
                vco_div_io = 126;
        }

        if (vco_div_io < 63) {
            if ((vco_div_io + 2) * io_clk > VCO_MAX) {
                vco_div_io += 1;
            } else {
                vco_div_io += 2;
            }
        }
    }

    // res = res ? res : xsdr_phy_tx_reg(d, PHY_REG_MMCM_CTRL, mmcm_ctrl_sel | 0);
    // res = res ? res : xsdr_phy_tx_reg(d, PHY_REG_PORT_IQSEL, d->base.lml_mode.txsisoddr ? 0b1010 : 0b1100);

    // 0 - n/a or    IO_TX_DIV ( was IO_TX_IQSEL -- individual phase delay )
    // 1 - IO_TX
    // 2 - IO_RX
    // 3 - n/a                 ( was LOGIC_TX )
    // 4 - n/a
    // 5 - FCLK_RX
    // 6 - FCLK_TX

    if (!sep_clkdiv) {
        cfg_raw.ports[CLKOUT_PORT_0].period_l = (vco_div_io + 1) / 2;       // unused
        cfg_raw.ports[CLKOUT_PORT_0].period_h = vco_div_io / 2;             // unused
    } else {
        cfg_raw.ports[CLKOUT_PORT_0].period_l = vco_div_io;       // IO_TX dedicated CLKDIV
        cfg_raw.ports[CLKOUT_PORT_0].period_h = vco_div_io;       // IO_TX dedicated CLKDIV
    }
    cfg_raw.ports[CLKOUT_PORT_1].period_l = (vco_div_io + 1) / 2; // IO_TX
    cfg_raw.ports[CLKOUT_PORT_1].period_h = vco_div_io / 2;       // IO_TX

    cfg_raw.ports[CLKOUT_PORT_2].period_l = (vco_div_io + 1) / 2; // IO_RX
    cfg_raw.ports[CLKOUT_PORT_2].period_h = vco_div_io / 2;       // IO_RX

    cfg_raw.ports[CLKOUT_PORT_3].period_l = (vco_div_io + 1) / 2;           // not used
    cfg_raw.ports[CLKOUT_PORT_3].period_h = vco_div_io / 2;                 // not used

    cfg_raw.ports[CLKOUT_PORT_4].period_l = (vco_div_io + 1) / 2;           // not used
    cfg_raw.ports[CLKOUT_PORT_4].period_h = vco_div_io / 2;                 // not used

    cfg_raw.ports[CLKOUT_PORT_5].period_l = (vco_div_io + 1) / 2; // FCLK_RX
    cfg_raw.ports[CLKOUT_PORT_5].period_h = vco_div_io / 2;       // FCLK_RX
    cfg_raw.ports[CLKOUT_PORT_6].period_l = (vco_div_io + 1) / 2; // FCLK_TX
    cfg_raw.ports[CLKOUT_PORT_6].period_h = vco_div_io / 2;       // FCLK_TX

    if (d->dpump) {
        cfg_raw.ports[CLKOUT_PORT_5].period_l = vco_div_io;
        cfg_raw.ports[CLKOUT_PORT_5].period_h = vco_div_io;
        cfg_raw.ports[CLKOUT_PORT_6].period_l = vco_div_io;
        cfg_raw.ports[CLKOUT_PORT_6].period_h = vco_div_io;
    }

    unsigned total_budget = 8 * vco_div_io;
    unsigned phase = total_budget / 2;
    // Default 90deg F_CLK related to clocks
    cfg_raw.ports[CLKOUT_PORT_6].phase = phase % 8;
    cfg_raw.ports[CLKOUT_PORT_6].delay = phase / 8;

    // Old logic calibration (doesn't really work)
    if (sep_clkdiv) {
        unsigned phase_iq = 0;
        cfg_raw.ports[CLKOUT_PORT_0].phase = phase_iq % 8;
        cfg_raw.ports[CLKOUT_PORT_0].delay = phase_iq / 8;

        if (d->tx_override_phase_iq || txphase || txphase_off) {
            unsigned raw = (txphase != 0) ? txphase_off : d->tx_override_phase_iq - 1;
            cfg_raw.ports[CLKOUT_PORT_0].phase = raw % 8;
            cfg_raw.ports[CLKOUT_PORT_0].delay = raw / 8;
        }
    }

    if (d->tx_override_phase || txphase) {
        unsigned raw = (txphase != 0) ? (txphase - 1) : d->tx_override_phase - 1;
        cfg_raw.ports[CLKOUT_PORT_6].phase = raw % 8;
        cfg_raw.ports[CLKOUT_PORT_6].delay = raw / 8;
    }

    if (d->rx_override_phase || rxphase) {
        unsigned raw = (rxphase != 0) ? rxphase - 1 : d->rx_override_phase - 1;
       cfg_raw.ports[CLKOUT_PORT_2].phase = raw % 8;
       cfg_raw.ports[CLKOUT_PORT_2].delay = raw / 8;
    }

    if (nomul) {
        cfg_raw.ports[CLKOUT_PORT_FB].period_l =(vco_div_io + 1) / 2;
        cfg_raw.ports[CLKOUT_PORT_FB].period_h = vco_div_io / 2;
    } else {
        cfg_raw.ports[CLKOUT_PORT_FB].period_l = vco_div_io;
        cfg_raw.ports[CLKOUT_PORT_FB].period_h = vco_div_io;
    }
    USDR_LL_LOG(d->base.lmsstate.dev, "XDEV", USDR_LOG_INFO, "MMCM_TX set to MCLK = %.3f IOCLK = %.3f Mhz IODIV = %d FWDCLK_DELAY%s = %d (VCO %d) SISO_DDR=%d VCO=%.3f MHZ OFF=%d REF=%s\n",
             tx_mclk / (1.0e6), io_clk / (1.0e6), vco_div_io,
             (d->tx_override_phase) ? "_OVR" : "",
             cfg_raw.ports[CLKOUT_PORT_0].delay, cfg_raw.ports[CLKOUT_PORT_0].phase,
             d->base.lml_mode.txsisoddr,
             tx_mclk * (cfg_raw.ports[CLKOUT_PORT_FB].period_l + cfg_raw.ports[CLKOUT_PORT_FB].period_h) / 1.0e6,
             txphase_off, rx_master ? "RX" : "TX");


    res = res ? res : xsdr_phy_tx_reg(d, PHY_REG_MMCM_CTRL, mmcm_ctrl_sel | 1);
    res = res ? res : usleep(10);
    res = res ? res : mmcm_init_raw(d->base.lmsstate.dev, d->base.lmsstate.subdev, DRP_MMCM_PORT_TX, &cfg_raw);

    // Set IQSEL vector
    res = res ? res : xsdr_phy_tx_reg(d, PHY_REG_PORT_IQSEL, (!d->dpump && d->base.lml_mode.txsisoddr) ? 0b1010 : 0b1100);

    // Reset MMCM
    // res = res ? res : xsdr_phy_tx_reg(d, PHY_REG_MMCM_CTRL, mmcm_ctrl_sel | 1);
    res = res ? res : usleep(10);
    res = res ? res : xsdr_phy_tx_reg(d, PHY_REG_MMCM_CTRL, mmcm_ctrl_sel | 0);
    if (res)
        return res;

    for (unsigned k = 0; k < 100; k++) {
        uint32_t rb;

        // Wait for lock
        res = res ? res : lowlevel_reg_rd32(d->base.lmsstate.dev, d->base.lmsstate.subdev,
                                            REG_CFG_PHY_1, &rb);
        if (res)
            break;

        if (rb & 0xc00) {
            USDR_LL_LOG(d->base.lmsstate.dev, "XDEV", USDR_LOG_ERROR, "MMCM NO CLOCK: %08x\n", rb);
            return -EIO;
        }

        USDR_LL_LOG(d->base.lmsstate.dev, "XDEV", USDR_LOG_DEBUG, "MMCM FLAGS:%08x\n", rb);
        if (rb & (1 << 8)) {
            g_tx_cfg_raw = cfg_raw;
            return 0;
        }

        usleep(10);
    }

    USDR_LL_LOG(d->base.lmsstate.dev, "XDEV", USDR_LOG_ERROR, "MMCM Ready flag timed out!\n");
    return -EIO;
}

int xsdr_phy_tune_rx(xsdr_dev_t *d, unsigned val)
{
    int res = mmcm_set_phdigdelay_raw(d->base.lmsstate.dev, d->base.lmsstate.subdev, DRP_MMCM_PORT_RX, CLKOUT_PORT_0, val);
    return res;
}

int xsdr_hwchans_cnt(xsdr_dev_t *d, bool rx, unsigned chans)
{
    unsigned old_chans_rx = d->hwchans_rx;
    unsigned old_chans_tx = d->hwchans_tx;

    if (rx) {
        d->hwchans_rx = chans;
    } else {
        d->hwchans_tx = chans;
    }

    if ((old_chans_rx != d->hwchans_rx) || (old_chans_tx != d->hwchans_tx)) {
        return xsdr_rfic_streaming_xflags(d, 0, 0);
    }
    return 0;
}

enum HWID_MSKS {
    PHY_CFG_SEP_CLKDIV_MSK = 0x80,
    PHY_CFG_LML2_IS_RX = 0x40,
    PHY_CFG_TX_MMCM = 0x20,
    PHY_CFG_RX_MMCM = 0x10,

    PHY_EXTENDED_TXFE = 0x08,
    PHY_CFG_HAS_DUC_DDC = 0x04,
    // PHY_CFG_SEP_CLKDIV_MSK duplicates to 0x02
    PHY_CFG_SINGLE_MMCM = 0x01,
};

static bool noerrors_v4(unsigned errs[4], uint64_t* badness)
{
    if (badness) {
        *badness = (errs[0]*errs[0]) + (errs[1]*errs[1]) + (errs[2]*errs[2])  + (errs[3]*errs[3]);
    }
    return errs[0] == 0 && errs[1] == 0 && errs[2] == 0 && errs[3] == 0;
}

static bool noerrors_v2(unsigned errs[4], uint64_t* badness)
{
    if (badness) {
        *badness = (errs[0]*errs[0]) + (errs[1]*errs[1]);
    }
    return errs[0] == 0 && errs[1] == 0;
}

int xsdr_txphase_ovr(xsdr_dev_t *d, unsigned v)
{
    int res = 0;
    d->tx_override_phase_iq = v;
    d->tx_override_phase = v;

    res = res ? res : xsdr_configure_lml_mmcm_tx(d, false, d->lmlcal_rx_phase, 0, 0);
    res = res ? res : _xsdr_txserdes_reset(d);

    return res;
}

// In some sessions a lane of the LFSR checker comes up with a few errors already counted
// (1..3 seen, the same at every phase, on lane 2) and stays there. Looking for exactly zero
// then fails at every phase and the calibration goes through its passes for nothing, up to
// 44 s. Take the counts right after the start as a baseline and judge what adds up after it
enum {
    LFSR_STARTUP_ERRS_MAX = 8,  // More than this at the start isn't a start-up offset
};

static int _xsdr_lfsr_checker_start(xsdr_dev_t *d)
{
    int res = 0;
    res = res ? res : xsdr_phy_en_lfsr_checker_mimo(d, true);
    res = res ? res : usleep(100);
    res = res ? res : xsdr_phy_lfsr_mimo_state(d, LFSR_CNTR_BER, d->lfsr_base);
    for (unsigned i = 0; i < 4; i++) {
        if (res || d->lfsr_base[i] > LFSR_STARTUP_ERRS_MAX)
            d->lfsr_base[i] = 0;
    }
    return res;
}

static int _xsdr_lfsr_errs(xsdr_dev_t *d, unsigned errs[4])
{
    int res = xsdr_phy_lfsr_mimo_state(d, LFSR_CNTR_BER, errs);
    for (unsigned i = 0; !res && i < 4; i++) {
        errs[i] = (errs[i] >= d->lfsr_base[i]) ? errs[i] - d->lfsr_base[i] : errs[i];
    }
    return res;
}

static int _xsdr_calibrate_txlfsr_check(xsdr_dev_t *d, unsigned check_to,
                                        unsigned errs[4], unsigned *piqserrs,
                                        uint64_t *pbadness, unsigned *cycles)
{
    int res = 0;
    unsigned w;

    // Reset OSERDESE2
    res = res ? res : _xsdr_txserdes_reset(d);
    res = res ? res : usleep(1);
    res = res ? res : lms7002m_limelight_fifo_reset(&d->base.lmsstate, true, true);
    res = res ? res : _xsdr_rxserdes_reset(d); // In case of RX-TX in the same MMCM
    res = res ? res : usleep(20);
    res = res ? res : _xsdr_lfsr_checker_start(d);
    //res = res ? res : xsdr_phy_en_iqab_checker_mimo(d, true);

    for (w = 0; w < check_to; w++) {
        res = res ? res : usleep(100);
        res = res ? res : _xsdr_lfsr_errs(d, errs);
        if (res || (d->dpump ? !noerrors_v2(errs, pbadness) : !noerrors_v4(errs, pbadness)) /*|| *piqserrs*/) {
            break;
        }
    }

    res = res ? res : xsdr_phy_lfsr_mimo_state_s(d, LFSR_CNTR_IQS << 2, piqserrs);

    *pbadness *= 1.0 * check_to / (w + 1); // Rescale
    if (cycles)
        *cycles = w;
    return res;
}

int xsdr_bb_loopback(xsdr_dev_t *d)
{
    int res = 0;
    res = res ? res : lms7002m_mac_set(&d->base.lmsstate, LMS7_CH_AB);
    res = res ? res : lms7002m_tbb_path(&d->base.lmsstate, TBB_LAD, TBB_MODE_LOOPBACK);
    res = res ? res : lms7002m_rbb_path(&d->base.lmsstate, RBB_BYP, RBB_MODE_LOOPBACK);
    return res;
}

static int _xsdr_txtsp_realign(xsdr_dev_t *d);

// LML phase search, in MMCM phase steps (1/8 of VCO period, 82..99 ps). The clean window of RX
// is the LML slot less about 2.5 ns: 250 steps at 10 MSPS on LML, 12 at 72 MSPS; the one of TX
// is about 30 steps at best. Both phases are put in the middle of their window, the search
// stops when the window is known to be wider than the cap. Measured on xSDR: TX aligned at
// every offset of 0..28 steps from the first clean phase (LML 20, 40, 60 MSPS), not past it
enum {
    LML_RX_WIN_CAP = 32,
    LML_TX_WIN_CAP = 28,
    LML_TX_LOOK_STEP = 2,
    // Sum of squared lane errors of the TX LFSR check that still passes for a link
    // (above it the calibration is reported as failed, see the end of _xsdr_calibrate_lml)
    LML_TX_BADNESS_TOL = 100,
};

// Skew of the LML RX pins of xSDR against the latest one (D1), in ps; applied with the input delay of each
// pin (IDELAYE2 in ddr_reciver.v), the frame goes to the middle of the range it tolerates with this table.
// Measured at 80 MSPS in two-channel mode with the LFSR checker, one pin delayed against the others.
// Zero-error RX window with / without: 80 MSPS 990 / 840 ps, 72 MSPS 1440 / 1200 ps, 60 MSPS 2135 / 2000 ps.
// What is left at 80 MSPS is one pin: the rising edge of D0 (D3 next) into the BI slot comes out of
// the LMS7002M about 0.9 ns late, a delay can't help that.
static const uint16_t s_xsdr_rx_skew_ps[12] = { 260, 0, 390, 260, 260, 260, 390, 390, 390, 520, 390, 520 };
enum {
    XSDR_RX_FRAME_DLY_PS = 650,
    RCVDLY_FRAME = 1, // xsdr_config_rcvdly() type: 0 - clock, 1 - frame, 2 + i - data bit i
    RCVDLY_D0 = 2,
    RCVDLY_TAPS = 32,
};

static int _xsdr_rx_deskew(xsdr_dev_t *d)
{
    // Per pin delays are in the 7 series receiver only; the table is for the xSDR board
    if (!d->new_rev || d->ssdr || d->xilinx_usp || getenv("XSDR_NO_RX_DESKEW"))
        return 0;

    // IDELAYCTRL reference is 120 MHz on USB and 200 MHz on PCIe, a tap is 1 / (64 * fref)
    const bool usb = strstr(lowlevel_get_devname(d->base.lmsstate.dev), "usb") != 0;
    const unsigned tap_fs = usb ? 130208 : 78125;
    int res = 0;

    for (unsigned i = 0; i <= 12; i++) {
        unsigned ps = (i == 12) ? XSDR_RX_FRAME_DLY_PS : s_xsdr_rx_skew_ps[i];
        unsigned taps = (ps * 1000 + tap_fs / 2) / tap_fs;
        if (taps > RCVDLY_TAPS - 1)
            taps = RCVDLY_TAPS - 1;

        res = res ? res : xsdr_config_rcvdly(d, (i == 12) ? RCVDLY_FRAME : RCVDLY_D0 + i, taps);
    }
    return res;
}

// RX phase from one-slot pulses.
// The LFSR pattern has every Q word inverted against its I word, so a pin is never low for two slots
// and then high for one. That is the case the LMS7002M pads handle worst: the rising edge into the third
// LML slot (BI with the default mapping) is late, on D0 by about 1 ns, and a pin that has to be high for
// that slot only may never get there. On xSDR at 80 MSPS the phases that read such pulses right are 5..10
// steps out of the 13 the LFSR check accepts, in the lower part of that window; at 82 MSPS 0..5, above
// that none. So for fast two-channel rates the phase the LFSR scan picked is checked, and moved, with
// constants from the RXTSP test generator: zeros in three slots, a value in BI.
enum {
    RXPAT_MIN_RATE = 60000000, // below it the two windows are the same (measured 40..78 MSPS)
    RXPAT_SPAN = 7,            // phases looked at on each side of the LFSR choice
    RXPAT_WORDS = 32,          // captured words per pattern and phase
    RXPAT_VALUES = 4,
    RXPAT_DC_BYP_MSK = 0x4,    // DC_BYP of RXTSP 0x040C in the cached register
};

static int _xsdr_rxpat_capture(xsdr_dev_t *d, uint32_t *ca, uint32_t *cb)
{
    int res = 0;
    res = res ? res : xsdr_phy_capture_start(d, 1);
    res = res ? res : usleep(10);
    res = res ? res : xsdr_phy_capture_start(d, 0);
    res = res ? res : xsdr_phy_capture_get(d, 0, RXPAT_WORDS, ca);
    res = res ? res : xsdr_phy_capture_get(d, 1, RXPAT_WORDS, cb);
    return res;
}

static int _xsdr_rxpat_set(xsdr_dev_t *d, int16_t ai, int16_t aq, int16_t bi, int16_t bq)
{
    int res = 0;
    res = res ? res : lms7002m_mac_set(&d->base.lmsstate, LMS7_CH_A);
    res = res ? res : lms7002m_xxtsp_gen(&d->base.lmsstate, LMS_RXTSP, XXTSP_DC, ai, aq);
    res = res ? res : lms7002m_mac_set(&d->base.lmsstate, LMS7_CH_B);
    res = res ? res : lms7002m_xxtsp_gen(&d->base.lmsstate, LMS_RXTSP, XXTSP_DC, bi, bq);
    return res;
}

static int _xsdr_rx_pattern_refine(xsdr_dev_t *d, bool rx_master)
{
    lldev_t dev = d->base.lmsstate.dev;
    // 16 bit TSP words, the upper 12 bits go out. What comes out is not exactly what goes in (the TSP
    // rounds), so every value is read back first with the same value in all four slots, where nothing
    // moves and any phase reads it right. 1 and 2 are there for D0, the pin that fails first.
    static const int16_t vals[RXPAT_VALUES] = { 0x0010, 0x0020, 0x7fe0, 0x5550 };
    uint32_t ca[RXPAT_WORDS], cb[RXPAT_WORDS];
    uint32_t ref[RXPAT_VALUES], ref0 = 0;
    bool use[RXPAT_VALUES];
    bool bad[2 * RXPAT_SPAN + 1];
    const int p0 = d->lmlcal_rx_phase;
    int res = 0;

    if (!d->new_rev || d->ssdr || d->xilinx_usp || d->dpump || d->siso_sdr_active_rx || d->rx_override_phase ||
        d->s_rxrate < RXPAT_MIN_RATE || !d->base.rx_run[0] || !d->base.rx_run[1] || getenv("XSDR_NO_RX_PATTERN"))
        return 0;

    const bool dc_byp = (d->base.lmsstate.reg_rxtsp_dscpcfg[0] & RXPAT_DC_BYP_MSK) != 0;
    // The LFSR scan leaves the LML on the LFSR source
    res = res ? res : lms7002m_set_lmlrx_mode(&d->base, XSDR_LMLRX_NORMAL);
    res = res ? res : lms7002m_mac_set(&d->base.lmsstate, LMS7_CH_AB);
    res = res ? res : lms7002m_rxtsp_dc_corr(&d->base.lmsstate, true, 7);

    // Reference readings
    for (int v = -1; !res && v < RXPAT_VALUES; v++) {
        int16_t x = (v < 0) ? 0 : vals[v];
        res = res ? res : _xsdr_rxpat_set(d, x, x, x, x);
        res = res ? res : usleep(100);
        res = res ? res : _xsdr_rxpat_capture(d, ca, cb);
        if (res)
            break;

        uint32_t r = ca[0] & 0xfff;
        bool stable = true;
        for (unsigned i = 0; i < RXPAT_WORDS; i++) {
            if ((ca[i] & 0xffffff) != (r | (r << 12)) || (cb[i] & 0xffffff) != (r | (r << 12)))
                stable = false;
        }
        if (v < 0) {
            ref0 = r;
            if (!stable) {
                // Not even a constant comes through: leave it to the LFSR result
                USDR_LL_LOG(dev, "XDEV", USDR_LOG_WARNING, "RX pattern check: constant zero doesn't read back, skipped\n");
                goto restore;
            }
        } else {
            ref[v] = r;
            use[v] = stable && (r != ref0);
        }
    }

    if (!res) {
        bool any = false;
        for (unsigned v = 0; v < RXPAT_VALUES; v++)
            any = any || use[v];
        if (!any) {
            USDR_LL_LOG(dev, "XDEV", USDR_LOG_WARNING, "RX pattern check: no test value reads back, skipped\n");
            goto restore;
        }
    }

    for (int off = -RXPAT_SPAN; !res && off <= RXPAT_SPAN; off++) {
        int ph = p0 + off;
        bad[off + RXPAT_SPAN] = true;
        if (ph < 1 || ph > 4*63)
            continue;

        res = res ? res : xsdr_configure_lml_mmcm_tx(d, rx_master, ph, 0, 0);
        res = res ? res : _xsdr_rxserdes_reset(d);
        res = res ? res : usleep(100);

        bool b = false;
        for (unsigned v = 0; !res && !b && v < RXPAT_VALUES; v++) {
            if (!use[v])
                continue;

            res = res ? res : _xsdr_rxpat_set(d, 0, 0, vals[v], 0);
            res = res ? res : _xsdr_rxpat_capture(d, ca, cb);
            for (unsigned i = 0; !res && i < RXPAT_WORDS; i++) {
                if ((ca[i] & 0xffffff) != (ref0 | (ref0 << 12)) || (cb[i] & 0xffffff) != (ref[v] | (ref0 << 12)))
                    b = true;
            }
        }
        bad[off + RXPAT_SPAN] = b;
    }

    if (!res) {
        // Longest clean run; of equal ones the one nearer to the LFSR choice
        int best_lo = 0, best_len = 0, run = 0;
        for (int i = 0; i <= 2 * RXPAT_SPAN + 1; i++) {
            if (i <= 2 * RXPAT_SPAN && !bad[i]) {
                run++;
                continue;
            }
            if (run > best_len || (run == best_len && run > 0 &&
                                   abs(2 * (i - run) + run - 1 - 2 * RXPAT_SPAN) < abs(2 * best_lo + best_len - 1 - 2 * RXPAT_SPAN))) {
                best_len = run;
                best_lo = i - run;
            }
            run = 0;
        }

        if (best_len == 0) {
            USDR_LL_LOG(dev, "XDEV", USDR_LOG_WARNING, "RX LML: one-slot pulses don't read right at any phase %d..%d, the LFSR one (%d) is kept; RX data will have bit errors in the third slot\n",
                        p0 - RXPAT_SPAN - 1, p0 + RXPAT_SPAN - 1, p0 - 1);
        } else {
            int np = p0 - RXPAT_SPAN + best_lo + (best_len - 1) / 2;
            USDR_LL_LOG(dev, "XDEV", (best_len < 4) ? USDR_LOG_WARNING : USDR_LOG_INFO, "RX LML: one-slot pulses read right at phases %d..%d (%d), PHASE_RX %d -> %d\n",
                        p0 - RXPAT_SPAN + best_lo - 1, p0 - RXPAT_SPAN + best_lo + best_len - 2, best_len, p0 - 1, np - 1);
            d->lmlcal_rx_phase = np;
        }
    }

restore:
    res = res ? res : xsdr_configure_lml_mmcm_tx(d, rx_master, d->lmlcal_rx_phase, 0, 0);
    res = res ? res : _xsdr_rxserdes_reset(d);
    res = res ? res : lms7002m_mac_set(&d->base.lmsstate, LMS7_CH_AB);
    res = res ? res : lms7002m_xxtsp_gen(&d->base.lmsstate, LMS_RXTSP, XXTSP_NORMAL, 0, 0);
    res = res ? res : lms7002m_rxtsp_dc_corr(&d->base.lmsstate, dc_byp, 7);
    return res;
}

static int _xsdr_calibrate_lml(xsdr_dev_t *d)
{
    lldev_t dev = d->base.lmsstate.dev;
    int res = 0;
    bool mmcm_rx_only_path = (!d->base.tx_run[0] && !d->base.tx_run[1]);
    bool old_rx_run[2] = { d->base.rx_run[0], d->base.rx_run[1] };

    uint64_t rx_badness = UINT64_MAX;
    uint64_t tx_badness = UINT64_MAX;
    unsigned tx_iqerrs = UINT_MAX;
    unsigned iqserrs2 = -1;
    const unsigned MAX_RTY = 5;

    g_clk_reduce = 0;

    if (d->mmcm_tx) {
        if (!d->ssdr_pro) {
            // Boost IO voltage for stable high speed link
            if (!d->siso_sdr_active_rx && d->new_rev && d->ssdr && (d->s_rxrate > 85e6 || d->s_txrate > 85e6)) {
                res = res ? res : xsdr_set_vio(d, 1910);
            } else if (!d->siso_sdr_active_rx && d->new_rev && !d->ssdr && (d->s_rxrate > 70e6 || d->s_txrate > 70e6)) {
                // It's the LMS 1.25V rail that widens the LML window here, VIO of 1800..1980 mV makes
                // no difference. Measured on xSDR in two-channel mode, RX window at 72 / 80 MSPS:
                // 1240 mV: 980 ps / no link; 1280: 1150 / 200; 1320: 1190 / 670; 1360: 1230 / 875
                // That is the LFSR window. A pin high for the third slot only (see _xsdr_rx_pattern_refine)
                // has a narrower one, at 80 MSPS on a warm board, in 85 ps steps: 1280 mV: none; 1380: 1..9; 1420: 6..10
                res = res ? res : xsdr_set_vio(d, 1940);
                res = res ? res : xsdr_set_lms125vdd(d, 1420);
            } else if (!d->siso_sdr_active_rx && !d->new_rev && (d->s_rxrate > 50e6 || d->s_txrate > 50e6)) {
                res = res ? res : xsdr_set_vio(d, ((d->s_rxrate > 60e6 || d->s_txrate > 60e6)) ? 2150 : 1960);
            }

            // Fixup for 53-58 MSPS range, but still 58 to 60 might be unoperable on some chips, and 60+ works fine again
            if (!mmcm_rx_only_path && d->new_rev && !d->ssdr && (d->s_txrate >= 53e6 && d->s_txrate <= 60e6)) {
                res = res ? res : xsdr_set_lms125vdd(d, 1360);
            }
        } else {
            // TODO: optimize the values
            bool boost_vio = (!d->siso_sdr_active_rx) && (d->s_rxrate > 84e6 || d->s_txrate > 84e6);
            if (boost_vio) {
                res = res ? res : xsdr_set_lms125vdd(d, 1330);
                res = res ? res : xsdr_set_vio(d, 1910);
            }
        }

        if (!(d->base.rx_run[0] || d->base.rx_run[1])) {
            res = res ? res : dev_gpo_set(d->base.lmsstate.dev, IGPO_LMS_PWR, IGPO_LMS_PWR_LDOEN | IGPO_LMS_PWR_NRESET | IGPO_LMS_PWR_RXEN  | IGPO_LMS_PWR_TXEN);
            res = res ? res : usleep(1000);
            res = res ? res : lms7002m_streaming_up(&d->base, RFIC_LMS7_RX, LMS7_CH_AB, 0, LMS7_CH_NONE, 0);
        }

        res = res ? res : _xsdr_rx_deskew(d);
        res = res ? res : xsdr_configure_lml_mmcm_tx(d, mmcm_rx_only_path, 0, 0, 0);
        res = res ? res : lms7002m_limelight_reset(&d->base.lmsstate);
        res = res ? res : _xsdr_rxserdes_reset(d);

        if (res)
            return res;

        unsigned recal_rx = 0;
recalibrate_rx:

        // Autocallibration if RX phase wasn't set
        if (d->rx_override_phase == 0) {
            const unsigned check_to = 10;
            unsigned phase_m;
            int ph_ty_m = 0;
            unsigned iqserrs;
            unsigned errs[4] = { UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX };
            bool last_noerrs = false;

            for (unsigned rxrty = 0; rxrty < MAX_RTY; rxrty++) {
                uint64_t badness_m = UINT64_MAX;

                phase_m = 0;
                res = res ? res : lms7002m_set_lmlrx_mode(&d->base, XSDR_LMLRX_LFSR);

                int phase_min;
                int phase_max;
                int phase_last = -1;
                // Clean run the scan started in: the tail of a window whose middle is before the first phase
                int lead_min = 0;
                int lead_max = -1;

                phase_min = 4*63 + 1;
                phase_max = 0;

                badness_m = UINT64_MAX;

                for (unsigned ph = 1; ph < 4*63 + 1; ph++) {
                    unsigned w;
                    uint64_t badness = UINT64_MAX;

                    res = res ? res : usleep(10);
                    res = res ? res : xsdr_configure_lml_mmcm_tx(d, mmcm_rx_only_path, ph, 0, 0);
                    res = res ? res : lms7002m_limelight_fifo_reset(&d->base.lmsstate, true, true);
                    res = res ? res : _xsdr_rxserdes_reset(d);
                    res = res ? res : usleep(10);
                    res = res ? res : _xsdr_lfsr_checker_start(d);

                    for (w = 0; w < check_to; w++) {
                        res = res ? res : usleep(100);
                        res = res ? res : _xsdr_lfsr_errs(d, errs);
                        if (res || (d->dpump ? !noerrors_v2(errs, &badness) : !noerrors_v4(errs, &badness))) {
                            break;
                        }
                    }

                    badness *= 1.0 * check_to / (w + 1); // Rescale
                    phase_last = ph;
                    last_noerrs = false;
                    USDR_LL_LOG(dev, "XDEV", USDR_LOG_INFO, "PHASE_RX/%d=%2d I=%2d [%6d/%6d/%6d/%6d] BD=%lld\n", rxrty, ph - 1, w,
                                errs[0], errs[1], errs[2], errs[3], (long long)badness);
                    if (res) {
                        break;
                    } else if ((last_noerrs = (d->dpump ? noerrors_v2(errs, &badness) : noerrors_v4(errs, &badness)))) {
                        phase_m = ph;
                        if (ph < phase_min)
                            phase_min = ph;
                        if (ph > phase_max)
                            phase_max = ph;

                        // The window is wide enough to stand in its middle with a margin; skip searching
                        unsigned sphase = (rxrty == 0) ? LML_RX_WIN_CAP : (rxrty == 1) ? 8 : (rxrty == 2) ? 4 : (rxrty == 3) ? 1 : 0;
                        if (phase_max - phase_min >= sphase)
                            break;
                    } else if (phase_max >= phase_min) {
                        if (phase_min == 1 && lead_max < 0 && ph < 4*63 - LML_RX_WIN_CAP) {
                            // Only the tail of a window so far: taking it puts RX on the edge of the
                            // error band. Keep it as a fallback and look for the next whole window
                            lead_min = phase_min;
                            lead_max = phase_max;
                            phase_min = 4*63 + 1;
                            phase_max = 0;
                            continue;
                        }
                        break;
                    }

                    if (badness_m > badness) {
                        badness_m = badness;
                        phase_m = ph;
                    }
                }

                if (lead_max >= lead_min && (phase_max < phase_min || (lead_max - lead_min) > (phase_max - phase_min))) {
                    // No whole window, or one shorter than the tail (not to be trusted then): stay as far
                    // from the end of the tail as it gets. A whole window of at least the tail's length
                    // is the same window one bit period later, and its middle is known
                    phase_m = lead_min;
                } else if (phase_max >= phase_min) {
                    // Rounded up: the lower edge has a low rate error tail this short scan doesn't see
                    // (about 1 step at 80 MSPS), the upper edge is abrupt
                    phase_m = (phase_max + phase_min + 1) / 2;
                }

                if (phase_last == phase_m && last_noerrs) {
                    USDR_LL_LOG(dev, "XDEV", USDR_LOG_INFO, "Took PHASE_RX=%2d [%6d/%6d/%6d/%6d] BD=0\n", phase_m - 1,
                               errs[0], errs[1], errs[2], errs[3]);
                    rx_badness = 0;
                    break;
                }

                // Try our best at least
                res = res ? res : xsdr_configure_lml_mmcm_tx(d, mmcm_rx_only_path, phase_m, 0, 0);
                res = res ? res : lms7002m_limelight_fifo_reset(&d->base.lmsstate, true, true);
                res = res ? res : _xsdr_rxserdes_reset(d);
                res = res ? res : usleep(10);
                res = res ? res : _xsdr_lfsr_checker_start(d);

                uint64_t badness = UINT64_MAX;
                unsigned w;
                for (w = 0; w < check_to; w++) {
                    res = res ? res : usleep(100);
                    res = res ? res : _xsdr_lfsr_errs(d, errs);
                    if (res || (d->dpump ? !noerrors_v2(errs, &badness) : !noerrors_v4(errs, &badness))) {
                        break;
                    }
                }

                badness *= 1.0 * check_to / (w + 1); // Rescale
                rx_badness = badness;

                bool warn_badness = (rxrty == MAX_RTY - 1);
                USDR_LL_LOG(dev, "XDEV", warn_badness ? USDR_LOG_WARNING : USDR_LOG_INFO, "RePHASE_RX=%2d I=%2d [%6d/%6d/%6d/%6d] BD=%lld\n", phase_m - 1, w,
                            errs[0], errs[1], errs[2], errs[3], (long long)badness);

                if (badness == 0)
                    break;

                if (g_clk_reduce < 2)
                    g_clk_reduce++;
            }

            d->lmlcal_rx_phase = phase_m;

            // Before the TX phase is looked for: the MMCM is set up again for every phase tried here
            if (rx_badness == 0)
                res = res ? res : _xsdr_rx_pattern_refine(d, mmcm_rx_only_path);

            if (mmcm_rx_only_path)
                goto no_tx;

            res = res ? res : xsdr_phy_load_iqab_check(d);

            res = res ? res : lms7002m_set_lmlrx_mode(&d->base, XSDR_LMLRX_DIGLOOPBACK);
            res = res ? res : xsdr_phy_en_lfsr_generator_mimo(d, true, true);
            res = res ? res : xsdr_phy_en_lfsr_checker_mimo(d, true);
            //res = res ? res : xsdr_phy_en_iqab_checker_mimo(d, true);

            bool mmcx_rx_path = false;
            bool check_rx = false;
            uint64_t tx_tol = 0;        // Badness a TX phase is accepted with, once no clean one was found
            bool tx_centered = false;   // The middle of the first clean run was looked for
            bool tx_at_mid = false;     // ... and is being tried now
            unsigned tx_first = 0;
            uint64_t badness_m = UINT64_MAX;
            unsigned failed_rxcnt = 0;
            phase_m = 0;
            for (unsigned rty = 0; rty < 8; rty++) {
                const unsigned iq_phases[8] = { 0, 1, 2, 62, 63, 2, 1, 0};
                unsigned iq_ph = iq_phases[rty];
                int good_start = -1;
                const unsigned check_txto = 35;
                // Once we change VCO frequency RX calibration becomes invalid and we need to adjust it

                for (unsigned ph = 1; ph < 4*63 + 1; ph++) {
                    unsigned w = 0;
                    uint64_t badness = UINT64_MAX;
                    res = res ? res : xsdr_configure_lml_mmcm_tx(d, mmcx_rx_path, d->lmlcal_rx_phase, ph, 0 /*iq_ph*/);
                    if (check_rx) {
                        res = res ? res : lms7002m_set_lmlrx_mode(&d->base, XSDR_LMLRX_LFSR);
                        res = res ? res : lms7002m_limelight_fifo_reset(&d->base.lmsstate, true, true);
                        res = res ? res : _xsdr_rxserdes_reset(d);
                        res = res ? res : usleep(10);
                        res = res ? res : _xsdr_lfsr_checker_start(d);
                        for (w = 0; w < check_to; w++) {
                            res = res ? res : usleep(100);
                            res = res ? res : _xsdr_lfsr_errs(d, errs);
                            if (res || (d->dpump ? !noerrors_v2(errs, &badness) : !noerrors_v4(errs, &badness))) {
                                break;
                            }
                        }
                        badness *= 1.0 * check_to / (w + 1); // Rescale

                        if (res || (d->dpump ? !noerrors_v2(errs, &badness) : !noerrors_v4(errs, &badness))) {
                            USDR_LL_LOG(dev, "XDEV", USDR_LOG_WARNING, "FAIL_PHASE_RX=%2d PH=%2d [%6d/%6d/%6d/%6d] BD=%lld\n", d->lmlcal_rx_phase, ph - 1,
                                     errs[0], errs[1], errs[2], errs[3], (long long)badness);
                            if (badness > 20) {
                                failed_rxcnt++;
                                if (failed_rxcnt < 6) {
                                    ph--;
                                    continue;
                                }
                                if (failed_rxcnt > 30) {
                                    if (recal_rx < 3) {
                                        recal_rx++;
                                        USDR_LL_LOG(dev, "XDEV", USDR_LOG_ERROR, "GLOBAL_RESYNC\n");
                                        goto recalibrate_rx;
                                    }
                                }
                            }
                        }
                        res = res ? res : lms7002m_set_lmlrx_mode(&d->base, XSDR_LMLRX_DIGLOOPBACK);
                        failed_rxcnt = 0;
                    }
                    res = res ? res : _xsdr_calibrate_txlfsr_check(d, check_txto, errs, &iqserrs, &badness, &w);

                    USDR_LL_LOG(dev, "XDEV", USDR_LOG_INFO, "PHASE_TX=%2d  [%6d/%6d/%6d/%6d - %6d] BD=%.3e CNT=%d\n", ph - 1,
                             errs[0], errs[1], errs[2], errs[3], iqserrs, (double)badness, w);
                    if (res || (d->dpump ? noerrors_v2(errs, &badness) : noerrors_v4(errs, &badness) /* && (iqserrs == 0)*/) || (rty > 1 && badness < 20) ||
                        (tx_tol && badness <= tx_tol)) {
                        phase_m = ph;

                        if (good_start < 0) {
                            good_start = ph - 1;
                        }

                        bool abiq_gaveup = false;

                        // ph is the first clean phase, the left edge of the window. Follow the clean run
                        // it starts and try the middle of it; every phase is set up afresh, the same
                        // way as this one. Only this run is used: clean runs further on are patchy and
                        // TX may come up with I/Q skew there
                        if (!res && !tx_centered) {
                            unsigned run_e = ph;
                            unsigned lerrs[4];
                            unsigned liqs;
                            uint64_t lbad;

                            tx_centered = true;
                            tx_first = ph;
                            for (unsigned q = ph + LML_TX_LOOK_STEP; !res && q < 4*63 + 1 && q - ph <= LML_TX_WIN_CAP; q += LML_TX_LOOK_STEP) {
                                res = res ? res : xsdr_configure_lml_mmcm_tx(d, mmcx_rx_path, d->lmlcal_rx_phase, q, 0);
                                res = res ? res : _xsdr_calibrate_txlfsr_check(d, check_txto, lerrs, &liqs, &lbad, NULL);
                                if (res || !(d->dpump ? noerrors_v2(lerrs, &lbad) : noerrors_v4(lerrs, &lbad)))
                                    break;

                                run_e = q;
                            }
                            if (res)
                                return res;

                            unsigned mid = (ph + run_e) / 2;
                            if (mid != ph) {
                                res = res ? res : xsdr_configure_lml_mmcm_tx(d, mmcx_rx_path, d->lmlcal_rx_phase, mid, 0);
                                res = res ? res : _xsdr_calibrate_txlfsr_check(d, check_txto, errs, &iqserrs, &badness, &w);
                                if (res)
                                    return res;

                                tx_at_mid = d->dpump ? noerrors_v2(errs, &badness) : noerrors_v4(errs, &badness);
                                USDR_LL_LOG(dev, "XDEV", USDR_LOG_INFO, "PHASE_TX=%2d  [%6d/%6d/%6d/%6d - %6d] BD=%.3e CNT=%d window %d..%d\n", mid - 1,
                                            errs[0], errs[1], errs[2], errs[3], iqserrs, (double)badness, w, ph - 1, run_e - 1);
                            }
                            if (!tx_at_mid) {
                                // Nothing to move to: set the first phase up again
                                ph = tx_first - 1;
                                continue;
                            }

                            ph = mid;
                            phase_m = ph;
                        }

                        for (int g = 0; g < 24; g++) {
                            // Check A/B & I/Q aligment is ok
                            res = res ? res : xsdr_phy_en_lfsr_generator_mimo(d, true, false);
                            res = res ? res : usleep(10);
                            res = res ? res : xsdr_phy_en_iqab_checker_mimo(d, true);
                            res = res ? res : usleep(1000);
                            res = res ? res : xsdr_phy_lfsr_mimo_state_s(d, LFSR_CNTR_IQS << 2, &iqserrs);
                            if (res)
                                return res;

                            if ((rty == 0 && iqserrs != 0) || iqserrs > 40) {
                                USDR_LL_LOG(dev, "XDEV", USDR_LOG_INFO, "PHASE_TX[%d]=%2d ABIQ=%d\n", g, ph - 1, iqserrs);
                                unsigned msk[4] = { 0b1100, 0b0110, 0b0011, 0b1001 };
                                res = res ? res : xsdr_phy_tx_reg(d, PHY_REG_PORT_IQSEL, (!d->dpump && d->base.lml_mode.txsisoddr) ? 0b1010 : msk[(g + 1) % 4]);
                                //res = res ? res : _xsdr_txserdes_reset(d);
                                res = res ? res : usleep(10);
                                res = res ? res : lms7002m_limelight_reset(&d->base.lmsstate);
                                res = res ? res : usleep(10);

                                // REMOVE ME: fixup for now
                                // On spectrum analyzer signal looks intact but we get phase off in digital loopback
                                // looks like known LML 1-cycle off problem on LMS7002 chip, need to add
                                // reclocking, but leave it as is for now
                                if (g == 20) {
                                    iqserrs = 0;
                                    abiq_gaveup = true;
                                    break;
                                }

                            } else if (g > 0) {
                                // sometimes IQ err reports 0 while it's out of sync, check if LFSR still intact

                                res = res ? res : xsdr_phy_en_lfsr_generator_mimo(d, true, true);
                                res = res ? res : usleep(10);
                                res = res ? res : _xsdr_lfsr_checker_start(d);
                                res = res ? res : usleep(100);
                                res = res ? res : _xsdr_lfsr_errs(d, errs);

                                USDR_LL_LOG(dev, "XDEV", USDR_LOG_INFO, "PHASE_TX=%2d ABIQ=%d [%6d/%6d/%6d/%6d] \n", ph - 1, iqserrs,
                                            errs[0], errs[1], errs[2], errs[3]);

                                if ((d->dpump ? !noerrors_v2(errs, &badness) : !noerrors_v4(errs, &badness)) && badness > tx_tol) {
                                    iqserrs = 500;
                                } else {
                                    break;
                                }

                                // REMOVE ME: fixup for now
                                if ((g > 18) && (badness < 100) && (d->s_txrate > 80e6))
                                    break;
                            }
                        }

                        if ((rty == 0 && iqserrs != 0) || iqserrs > 40) {
                            USDR_LL_LOG(dev, "XDEV", USDR_LOG_INFO, "PHASE_TX=%2d ABIQ=%d\n", ph - 1, iqserrs);
                            res = res ? res : xsdr_phy_en_lfsr_generator_mimo(d, true, true);
                            if (tx_at_mid) {
                                // The middle of the run doesn't pass the slot check: back to the first phase
                                tx_at_mid = false;
                                ph = tx_first - 1;
                            }
                            continue;
                        }

                        if (tx_at_mid && (abiq_gaveup || badness != 0)) {
                            // The middle of the run doesn't pass the slot check: back to the first phase
                            USDR_LL_LOG(dev, "XDEV", USDR_LOG_INFO, "PHASE_TX=%2d failed slot check, back to %d\n", ph - 1, tx_first - 1);
                            tx_at_mid = false;
                            res = res ? res : xsdr_phy_en_lfsr_generator_mimo(d, true, true);
                            ph = tx_first - 1;
                            continue;
                        }

                        tx_badness = badness;
                        tx_iqerrs = iqserrs;
                        goto phase_tx_calibrated;
                    }

                    if (badness_m > badness) {
                        badness_m = badness;
                        phase_m = ph;
                        ph_ty_m = rty;
                    }
                }
                if (!res && rty == 0 && tx_tol == 0 && badness_m <= LML_TX_BADNESS_TOL) {
                    // No phase is clean but the best has only a handful of errors: one lane errs
                    // at a low rate at every phase in this session. Toggling clocks and checking
                    // RX again at each phase doesn't cure that and takes up to 44 s (the toggle may
                    // also move the RX window off the calibrated phase). Go again and take the
                    // first phase that is this good
                    USDR_LL_LOG(dev, "XDEV", USDR_LOG_INFO, "PHASE_TX: no clean phase, best badness %" PRId64 " at %d, going tolerant\n",
                                badness_m, phase_m - 1);
                    tx_tol = LML_TX_BADNESS_TOL;
                    continue;
                }

                // Try to toggle clock inversion
                res = res ? res : lms7002m_limelight_toggle_ntx(&d->base.lmsstate, &d->base.lml_mode);
                check_rx = true;
            }
            USDR_LL_LOG(dev, "XDEV", USDR_LOG_WARNING, "Restoring TX phase to %d (bandness=%" PRId64 ")\n",
                     phase_m, badness_m);

            // Try our best at least
            res = res ? res : xsdr_configure_lml_mmcm_tx(d, mmcx_rx_path, d->lmlcal_rx_phase, phase_m, ph_ty_m);

            // Make sure it's a good value
            res = res ? res : _xsdr_calibrate_txlfsr_check(d, check_to, errs, &iqserrs, &badness_m, NULL);

            // Check A/B & I/Q aligment is ok
            res = res ? res : xsdr_phy_en_lfsr_generator_mimo(d, true, false);
            res = res ? res : usleep(10);
            res = res ? res : xsdr_phy_en_iqab_checker_mimo(d, true);
            res = res ? res : usleep(1000);
            res = res ? res : xsdr_phy_lfsr_mimo_state_s(d, LFSR_CNTR_IQS << 2, &iqserrs2);
            if (res)
                return res;

            tx_badness = badness_m;
            tx_iqerrs = iqserrs2;

            USDR_LL_LOG(dev, "XDEV", USDR_LOG_INFO, "RESTORE PHASE_TX=%2d  [%6d/%6d/%6d/%6d - %6d - %6d] BD=%.3e\n", phase_m - 1,
                     errs[0], errs[1], errs[2], errs[3], iqserrs, iqserrs2, (double)badness_m);

        phase_tx_calibrated:
            d->lmlcal_tx_phase = phase_m;
            res = res ? res : xsdr_phy_en_lfsr_generator_mimo(d, false, false);
            res = res ? res : xsdr_phy_en_lfsr_checker_mimo(d, false);
            res = res ? res : lms7002m_set_lmlrx_mode(&d->base, XSDR_LMLRX_NORMAL);

            res = res ? res : lms7002m_mac_set(&d->base.lmsstate, LMS7_CH_AB);
            // Reset TXP block since we may had clock discontinuity
            res = res ? res : _xsdr_txtsp_realign(d);
            res = res ? res : lms7002m_xxtsp_reset(&d->base.lmsstate, LMS_RXTSP);

            // Sometimes TxTSP can get off by 1TSP clock, we need to preventevly reset the path
            res = res ? res : lms7002m_xxtsp_bst(&d->base.lmsstate, LMS_TXTSP);
            res = res ? res : lms7002m_xxtsp_bst(&d->base.lmsstate, LMS_RXTSP);
        }
    } else {

        unsigned dly = (d->tx_override_phase) ? (d->tx_override_phase - 1) : 3;
        res = res ? res : xsdr_phy_tx_reg(d, PHY_REG_DLY_VALUE, dly);
    }

no_tx:
    if (!old_rx_run[0] && !old_rx_run[1]) {
        // No RX, disable it
        // res = res ? res : lms7002m_streaming_down(&d->base, RFIC_LMS7_RX);
    } else {
        res = res ? res : lms7002m_set_lmlrx_mode(&d->base, XSDR_LMLRX_NORMAL);
    }

    if (rx_badness || (!mmcm_rx_only_path && (tx_badness || tx_iqerrs))) {
        bool severe = (rx_badness > 100) || (!mmcm_rx_only_path && (tx_badness > 100 || tx_iqerrs > 10));
        USDR_LL_LOG(dev, "XDEV", severe ? USDR_LOG_ERROR : USDR_LOG_WARNING, "LML Calibration failed: RX_BADNESS=%" PRId64 " TX_BADNESS=%" PRId64 " TX_IQERRS=%d\n",
                 rx_badness, mmcm_rx_only_path ? 0 : tx_badness, mmcm_rx_only_path ? 0 : tx_iqerrs);

        if (res == 0 && severe)
            res = -ERANGE;
    }
    return res;
}

#define CAPTURE_SIZE 128
static int _xsdr_capture_rxiq(xsdr_dev_t* d, unsigned acc, uint32_t *cha, uint32_t *chb)
{
    uint32_t tmp_a[CAPTURE_SIZE];
    uint32_t tmp_b[CAPTURE_SIZE];
    unsigned w, q;

    int i_a[CAPTURE_SIZE];
    int q_a[CAPTURE_SIZE];
    int i_b[CAPTURE_SIZE];
    int q_b[CAPTURE_SIZE];
    memset(i_a, 0, sizeof(i_a));
    memset(q_a, 0, sizeof(q_a));
    memset(i_b, 0, sizeof(i_b));
    memset(q_b, 0, sizeof(q_b));

    for (w = 0; w < (1 << acc); w++) {
        // 64 points @40msps -- 1
        xsdr_phy_capture_start(d, 1);
        usleep(10);
        xsdr_phy_capture_start(d, 0);
        xsdr_phy_capture_get(d, 0, CAPTURE_SIZE, tmp_a);
        xsdr_phy_capture_get(d, 1, CAPTURE_SIZE, tmp_b);

        for (q = 0; q < CAPTURE_SIZE; q++) {
            int16_t a_ii = (uint16_t)((tmp_a[q] & 0xfff) << 4);
            int16_t a_iq = (uint16_t)(((tmp_a[q] >> 12) & 0xfff) << 4);

            int16_t b_ii = (uint16_t)((tmp_b[q] & 0xfff) << 4);
            int16_t b_iq = (uint16_t)(((tmp_b[q] >> 12) & 0xfff) << 4);

            i_a[q] += a_ii;
            q_a[q] += a_iq;

            i_b[q] += b_ii;
            q_b[q] += b_iq;
        }
    }

    const unsigned shift = 4 + acc;
    for (q = 0; q < CAPTURE_SIZE; q++) {
        cha[q] = ((i_a[q] >> shift) & 0xfff) | (((q_a[q] >> shift) & 0xfff) << 12);
        chb[q] = ((i_b[q] >> shift) & 0xfff) | (((q_b[q] >> shift) & 0xfff) << 12);
    }

    if (!d->dump_cal_data)
        return 0;

    for (unsigned j = 0; j < CAPTURE_SIZE; j++) {
        USDR_LL_LOG(d->base.lmsstate.dev, "XDEV", USDR_LOG_ERROR, "%d: %08x %08x\n", j, cha[j], chb[j]);
    }
    return 0;
}

int xsdr_capture_rxiq(xsdr_dev_t* d, uint32_t *cha, uint32_t *chb)
{
    return _xsdr_capture_rxiq(d, 8, cha, chb);
}

struct txq_meas {
    float amp;    // Tone amplitude
    float div;    // Amplitude deviation
    float mse;    // Error of the best tone fit
    float d_i;    // Maximum error to the fit
    float avg_i;  // DC
    float avg_q;
    float norm;   // Resulting score, the lower the better
};

static int _xsdr_tx_quality_calc(const uint32_t* raw, unsigned period, struct txq_meas* m)
{
    cfolat64_t fch[CAPTURE_SIZE];
    float phase;
    int res;

    convert_dump12_to_cfloat(raw, fch, CAPTURE_SIZE);
    cal_remove_dc(fch, CAPTURE_SIZE, &m->avg_i, &m->avg_q);
    calculate_mean_s_std(fch, CAPTURE_SIZE, &m->amp, &m->div);

    res = cal_find_best_fit(fch, CAPTURE_SIZE, m->amp, period, &m->mse, &phase);
    if (res)
        return res;

    m->d_i = cal_max_amp_error(fch, CAPTURE_SIZE, m->amp, period, phase);

    float r_amp = m->div / m->amp;
    float r_di = m->d_i / m->amp;
    float r_mse = m->mse / CAPTURE_SIZE / m->amp;
    m->norm = sqrt(r_amp * r_amp + r_di * r_di + r_mse * r_mse);
    return 0;
}

// Captures aren't aligned to the tone phase, so they can't be averaged: judge each one
// on its own and report the worst
#define TXQ_CAPTURES 4

// score[0] is for channel A, score[1] for B; the lower the better
int xsdr_check_tx_quality(xsdr_dev_t* d, unsigned period, float score[2])
{
    uint32_t cha[CAPTURE_SIZE], chb[CAPTURE_SIZE];
    int res = 0;
    lldev_t dev = d->base.lmsstate.dev;
    const float scale = 2048;
    struct txq_meas a, b, wa, wb;

    for (unsigned i = 0; i < TXQ_CAPTURES; i++) {
        res = res ? res : _xsdr_capture_rxiq(d, 0, cha, chb);
        res = res ? res : _xsdr_tx_quality_calc(cha, period, &a);
        res = res ? res : _xsdr_tx_quality_calc(chb, period, &b);
        if (res)
            return res;

        // A NaN (no signal at all) counts as the worst
        if (i == 0 || !(a.norm <= wa.norm))
            wa = a;
        if (i == 0 || !(b.norm <= wb.norm))
            wb = b;
    }

    USDR_LL_LOG(dev, "XDEV", USDR_LOG_INFO, "CHA: { A=%.1f D=%.3f MSE=%.3f I=%.3f [%.1f %.1f] => %.4f}  CHB: { A=%.1f D=%.3f MSE=%.3f  I=%.3f [%.1f %.1f] => %.4f}\n",
                wa.amp * scale, wa.div * scale, wa.mse, wa.d_i * scale, wa.avg_i * scale, wa.avg_q * scale, wa.norm,
                wb.amp * scale, wb.div * scale, wb.mse, wb.d_i * scale, wb.avg_i * scale, wb.avg_q * scale, wb.norm);

    score[0] = wa.norm;
    score[1] = wb.norm;
    return res;
}


int xsdr_reset_extfe(xsdr_dev_t *d)
{
    lldev_t dev = d->base.lmsstate.dev;
    int res = 0;
    res = res ? res : dev_gpo_set(dev, IGPO_DSPCHAIN_TX_RST, 0x4);
    res = res ? res : dev_gpo_set(dev, IGPO_DSPCHAIN_TX_RST, 0x0);
    return res;
}

int xsdr_tsp_bist_wait(xsdr_dev_t *d)
{
    lldev_t dev = d->base.lmsstate.dev;
    int res = 0;
    bool done = false;

    // Both channels at once: the RXTSP status read writes the TSP mode register, and written one channel at a time
    // (with the generator setting changed, as it was) the test generators came out several samples apart
    res = res ? res : lms7002m_mac_set(&d->base.lmsstate, LMS7_CH_AB);
    for (unsigned i = 0; !res && !done && i < 100; i++) {
        bool done_tx = false, done_rx = false;
        res = res ? res : lms7002m_xxtsp_bst_isdone(&d->base.lmsstate, LMS_TXTSP, &done_tx);
        res = res ? res : lms7002m_xxtsp_bst_isdone(&d->base.lmsstate, LMS_RXTSP, &done_rx);
        done = done_tx && done_rx;
        if (!done)
            res = res ? res : usleep(5000);
    }

    if (!res && !done) {
        USDR_LL_LOG(dev, "XDEV", USDR_LOG_WARNING, "TSP BIST is still running!\n");
    }

    res = res ? res : lms7002m_mac_set(&d->base.lmsstate, LMS7_CH_AB);
    return res;
}

// TXTSP takes samples from LML on a clock derived from the DAC clock. After a clock change
// or a TXTSP reset either channel may come up misaligned to it (the port carries a bare
// carrier, a raised noise floor or copies of the signal) or with I and Q skewed against each
// other (image at -10 dBc). Reset of the LML logic following TXTSP reset brings both channels
// to the good state, provided TSP clock delay is right for the clock plan
static int _xsdr_txtsp_realign(xsdr_dev_t *d)
{
    int res = 0;
    res = res ? res : lms7002m_mac_set(&d->base.lmsstate, LMS7_CH_AB);
    res = res ? res : lms7002m_xxtsp_reset(&d->base.lmsstate, LMS_TXTSP);
    res = res ? res : lms7002m_limelight_l_reset(&d->base.lmsstate, false, true);
    res = res ? res : usleep(100);
    return res;
}

enum {
    // Test tone period in LML samples; a short one makes I/Q skew stand out
    TXQ_PERIOD = 16,
    // Baseband filters for the test; the wide ones overload RX in loopback
    TXQ_BB_BW = 10000000,
    // Realign attempts with the configured TSP clock setting, and with each of the other
    // seven (inversion x delay) for the channel that fails
    TXQ_TRIES_CFG = 4,
    TXQ_TRIES_ALT = 2,
    TXQ_TRIES_MAX = TXQ_TRIES_CFG + 7 * TXQ_TRIES_ALT,
};
// Measured on xSDR with TXQ_PERIOD tone: an aligned channel scores 0.017 .. 0.045,
// one with I/Q skew 0.12 .. 0.32, a misaligned one 0.4 and more
#define TXQ_SCORE_GOOD      0.08f
// An aligned channel that scores above this sits on a TSP clock delay next to its dead band
// (0.05 .. 0.10 there). Where that delay is depends on CGEN, LML rate and the 1.25V rail, e.g.
// channel A at 82 MSPS: delay 2 at 1360 mV, delay 3 at 1420 mV
#define TXQ_SCORE_CLEAN     0.05f

// Try the other TSP clock delays for a channel that is aligned but not clean, keep the best
static int _xsdr_txtsp_refine(xsdr_dev_t *d, unsigned period, unsigned chmsk, float score[2])
{
    lldev_t dev = d->base.lmsstate.dev;
    lms7002m_limelight_conf_t* lml = &d->base.lml_mode;
    int res = 0;

    for (unsigned ch = 0; !res && ch < 2; ch++) {
        if (!(chmsk & (1u << ch)) || !(score[ch] >= TXQ_SCORE_CLEAN))
            continue;

        const uint8_t start = (ch == 0) ? lml->txatspdelay : lml->txbtspdelay;
        uint8_t best = start;
        float best_score = score[ch];
        float s[2];

        // The delay two steps away is the farthest from this one: take it when it's clean,
        // otherwise the best of all
        static const uint8_t order[3] = { 2, 1, 3 };
        for (unsigned k = 0; !res && k < 3; k++) {
            uint8_t dly = (start + order[k]) & 3;
            if (ch == 0)
                lml->txatspdelay = dly;
            else
                lml->txbtspdelay = dly;

            res = res ? res : lms7002m_limelight_upd_delay(&d->base.lmsstate, *lml);
            res = res ? res : _xsdr_txtsp_realign(d);
            res = res ? res : xsdr_check_tx_quality(d, period, s);
            if (!res && s[ch] < best_score) {
                best_score = s[ch];
                best = dly;
            }
            if (!res && k == 0 && s[ch] < TXQ_SCORE_CLEAN && s[ch ^ 1] < TXQ_SCORE_GOOD) {
                score[0] = s[0];
                score[1] = s[1];
                break;
            }
        }

        if (best != ((ch == 0) ? lml->txatspdelay : lml->txbtspdelay)) {
            if (ch == 0)
                lml->txatspdelay = best;
            else
                lml->txbtspdelay = best;
            res = res ? res : lms7002m_limelight_upd_delay(&d->base.lmsstate, *lml);
            res = res ? res : _xsdr_txtsp_realign(d);
            res = res ? res : xsdr_check_tx_quality(d, period, score);
        }

        USDR_LL_LOG(dev, "XDEV", USDR_LOG_WARNING, "TXTSP clock delay of channel %c: %d -> %d, score %.3f\n",
                    ch == 0 ? 'A' : 'B', start, best, score[ch]);
    }
    return res;
}

int xsdr_check_rxtx_quality(xsdr_dev_t *d, int fix)
{
    lldev_t dev = d->base.lmsstate.dev;
    lms7002m_limelight_conf_t* lml = &d->base.lml_mode;
    float score[2] = { 1e6, 1e6 };
    const unsigned period = TXQ_PERIOD;
    unsigned chmsk = (d->base.tx_run[0] ? 1 : 0) | (d->base.tx_run[1] ? 2 : 0);
    bool bad_a = true, bad_b = true;
    int res = 0;
    unsigned i;

    if (chmsk == 0) {
        // Nothing we can fix without TX, report only
        chmsk = 3;
        fix = 0;
    }

    // BIST drives its own pattern through TXTSP and RXTSP, and RX one takes longer
    res = res ? res : xsdr_tsp_bist_wait(d);

    // Play a tone through the baseband loopback
    for (unsigned ch = 0; ch < 2; ch++) {
        res = res ? res : lms7002m_mac_set(&d->base.lmsstate, ch == 0 ? LMS7_CH_A : LMS7_CH_B);
        res = res ? res : lms7002m_tbb_bandwidth(&d->base, TXQ_BB_BW, true);
        res = res ? res : lms7002m_rbb_bandwidth(&d->base, TXQ_BB_BW, true);
    }
    res = res ? res : _xsdr_phy_load_sincos(d, 2000, period);
    res = res ? res : xsdr_phy_en_lfsr_generator_mimo(d, true, false);
    res = res ? res : xsdr_bb_loopback(d);

    for (i = 0; ; i++) {
        res = res ? res : xsdr_check_tx_quality(d, period, score);
        // NaN (no signal at all) is bad too
        bad_a = (chmsk & 1) && !(score[0] < TXQ_SCORE_GOOD);
        bad_b = (chmsk & 2) && !(score[1] < TXQ_SCORE_GOOD);
        if (res || !(bad_a || bad_b) || !fix || i == TXQ_TRIES_MAX)
            break;

        // With a right TSP clock setting almost every realign succeeds, with a wrong one
        // almost none: after several misses move the failing channel to the next setting
        if (i >= TXQ_TRIES_CFG && ((i - TXQ_TRIES_CFG) % TXQ_TRIES_ALT) == 0) {
            if (bad_a) {
                lml->txatspdelay = (lml->txatspdelay + 1) & 3;
                if (lml->txatspdelay == 0)
                    lml->ntxatsp = !lml->ntxatsp;
            }
            if (bad_b) {
                lml->txbtspdelay = (lml->txbtspdelay + 1) & 3;
                if (lml->txbtspdelay == 0)
                    lml->ntxbtsp = !lml->ntxbtsp;
            }
            res = res ? res : lms7002m_limelight_upd_delay(&d->base.lmsstate, *lml);
        }

        res = res ? res : _xsdr_txtsp_realign(d);
    }

    if (!res && fix && !(bad_a || bad_b) && (score[0] >= TXQ_SCORE_CLEAN || score[1] >= TXQ_SCORE_CLEAN)) {
        res = res ? res : _xsdr_txtsp_refine(d, period, chmsk, score);
        // The realigns on the way may have left a channel misaligned
        for (unsigned k = 0; !res && k < TXQ_TRIES_CFG; k++) {
            bad_a = (chmsk & 1) && !(score[0] < TXQ_SCORE_GOOD);
            bad_b = (chmsk & 2) && !(score[1] < TXQ_SCORE_GOOD);
            if (!(bad_a || bad_b))
                break;
            res = res ? res : _xsdr_txtsp_realign(d);
            res = res ? res : xsdr_check_tx_quality(d, period, score);
        }
        bad_a = (chmsk & 1) && !(score[0] < TXQ_SCORE_GOOD);
        bad_b = (chmsk & 2) && !(score[1] < TXQ_SCORE_GOOD);
    }

    if (!res && fix && (bad_a || bad_b)) {
        USDR_LL_LOG(dev, "XDEV", USDR_LOG_ERROR, "TXTSP alignment failed after %d resets: score A %.3f B %.3f, TX signal is distorted!\n",
                    i, score[0], score[1]);
    } else if (!res && i > 0) {
        USDR_LL_LOG(dev, "XDEV", USDR_LOG_WARNING, "TXTSP aligned after %d resets, TSP clock A: %s delay %d, B: %s delay %d\n",
                    i, lml->ntxatsp ? "inv" : "norm", lml->txatspdelay, lml->ntxbtsp ? "inv" : "norm", lml->txbtspdelay);
    }

    res = res ? res : xsdr_phy_en_lfsr_generator_mimo(d, false, false);
    res = res ? res : lms7002m_update_bandwidth(&d->base, true, d->s_txrate / d->s_tx_int, true);
    res = res ? res : lms7002m_update_bandwidth(&d->base, false, d->s_rxrate / d->s_rx_dec, true);
    return res;
}

static int _xsdr_update_fe_dsp(xsdr_dev_t *d)
{
    int res = 0;
    lldev_t dev = d->base.lmsstate.dev;

    if (d->has_duc_ddc && d->s_rxrate && d->s_rx_dec != d->base.rx_dsp_decim) {
        // Optional RX DSP reset
        dev_gpo_set(dev, IGPO_DSPCHAIN_RX_RST, 0xf);
        usleep(10);
        dev_gpo_set(dev, IGPO_DSPCHAIN_RX_RST, 0x2);
        usleep(10);
        res = (res) ? res : fgearbox_load_fir_ex(dev, 0, IGPO_DSPCHAIN_RX_PRG << 24, (fgearbox_firs_t)d->base.rx_dsp_decim, d->ssdr_pro ? DSP_USSERIES : DSP_7SERIES, 1);
        usleep(10);
        dev_gpo_set(dev, IGPO_DSPCHAIN_RX_RST, 0x0);

        d->s_rx_dec = d->base.rx_dsp_decim;
        USDR_LL_LOG(dev, "XDEV", USDR_LOG_WARNING, "Updated RX FE DSP to %d decimation\n", d->s_rx_dec);
    } else if (d->has_duc_ddc && d->s_rxrate) {
        dev_gpo_set(dev, IGPO_DSPCHAIN_RX_RST, 0x2);
        usleep(10);
        dev_gpo_set(dev, IGPO_DSPCHAIN_RX_RST, 0x0);
    }

    if (d->has_duc_ddc && d->s_txrate && d->s_tx_int != d->base.tx_dsp_inter) {
        // Optional TX DSP reset
        usleep(10);
        dev_gpo_set(dev, IGPO_DSPCHAIN_TX_RST, 0x3);
        usleep(10);
        dev_gpo_set(dev, IGPO_DSPCHAIN_TX_RST, 0x2);
        usleep(10);
        res = (res) ? res : fgearbox_load_fir_i_ex(dev, 0, IGPO_DSPCHAIN_TX_PRG << 24, (fgearbox_firs_t)d->base.tx_dsp_inter, d->ssdr_pro ? DSP_USSERIES : DSP_7SERIES, 1);
        usleep(10);
        dev_gpo_set(dev, IGPO_DSPCHAIN_TX_RST, 0x0);

        d->s_tx_int = d->base.tx_dsp_inter;
        USDR_LL_LOG(dev, "XDEV", USDR_LOG_WARNING, "Updated TE FE DSP to %d interpolation\n", d->s_tx_int);
    } else if (d->has_duc_ddc && d->s_txrate) {
        dev_gpo_set(dev, IGPO_DSPCHAIN_TX_RST, 0x2);
        usleep(10);
        dev_gpo_set(dev, IGPO_DSPCHAIN_TX_RST, 0x0);
    }
    return res;
}

int xsdr_set_samplerate_ex(xsdr_dev_t *d,
                           unsigned rxrate, unsigned txrate,
                           unsigned adcclk, unsigned dacclk,
                           unsigned flags)
{
    lldev_t dev = d->base.lmsstate.dev;
    // subdev_t subdev = d->base.lmsstate.subdev;

    int res;

    //if (!(((d->hwid) & 0xff) & PHY_CFG_VALID_MSK)) {
    //    USDR_LL_LOG(dev, "XDEV", USDR_LOG_ERROR, "Incompatible firmware, please update to 20250501 at least!\n");
    //    return -ENOTSUP;
    //}

    res = _xsdr_checkpwr(d);
    if (res)
        return res;

    if (rxrate == 0 && txrate == 0) {
        rxrate = 1e6;
    }

    unsigned rx_dec = 1;
    unsigned tx_inr = 1;
    if (d->has_duc_ddc) {
        // On UltraScale+ minimum MMCM frequency is 600/128 = 6.25 Mhz or 3.125MSPS
        // With divider this extends to 98Khz
        // Do x2 datarate for 30.72MSPS to use extended decimation / interpolation
        const unsigned RATE_MIN = 32e6;
        unsigned p = 0;
        unsigned fpga_dxc[] = { 1, 2, 4, 8, 16, 32 };
        for (; p < SIZEOF_ARRAY(fpga_dxc) - 1; p++) {
            if (rxrate && (rxrate * fpga_dxc[p] >= RATE_MIN))
                break;
            if (txrate && (txrate * fpga_dxc[p] >= RATE_MIN))
                break;
        }

        rx_dec = tx_inr = fpga_dxc[p];
        rxrate *= rx_dec;
        txrate *= tx_inr;
    }

    if (d->afe_active == false) {
        // Need AFE for reference cloking
        lms7002m_afe_enable(&d->base.lmsstate, true, true, true, true); // TODO: Check if rx & tx, a & b is required!

        // wait for clock to stabilize
        usleep(10000);

        // We need RxTSP & TxTSP configured for proper LML - TSP alignment before LFSR training
        d->afe_active = true;

        if ((rxrate > XSDR_SISO_RATE || txrate > XSDR_SISO_RATE) && !d->dpump) {
            d->dpump = true;
            USDR_LL_LOG(dev, "XDEV", USDR_LOG_WARNING, "High samplerate set, activating double pump mode: only SISO mode is allowed!\n");
        }
    }

    // flags |= XSDR_LML_EXT_FIFOCLK_RX | XSDR_LML_EXT_FIFOCLK_TX;
    unsigned m_flags = flags | (((d->siso_sdr_active_rx && d->hwchans_rx == 1) || d->dpump) ? XSDR_LML_SISO_DDR_RX : 0)
                       | (((d->siso_sdr_active_tx && d->hwchans_tx == 1) || d->dpump) ? XSDR_LML_SISO_DDR_TX : 0);

    res = lms7002m_samplerate(&d->base, rxrate, txrate, adcclk, dacclk, m_flags, d->rx_port_is_1, rx_dec, tx_inr);
    if (res)
        return res;

    d->s_rxrate = rxrate;
    d->s_txrate = txrate;
    d->s_adcclk = adcclk;
    d->s_dacclk = dacclk;
    d->s_flags = m_flags;
    d->cfg_srate_siso_rx = (m_flags & XSDR_LML_SISO_DDR_RX) ? 1 : 0;
    d->cfg_srate_siso_tx = (m_flags & XSDR_LML_SISO_DDR_TX) ? 1 : 0;

    res = res ? res : _xsdr_calibrate_lml(d);
    res = res ? res : _xsdr_update_fe_dsp(d);
    res = res ? res : lms7002m_mac_set(&d->base.lmsstate, LMS7_CH_AB);


    bool bist_done_rx = false, bist_done_tx = false;
    do {
        res = res ? res : usleep(25000);
        res = res ? res : lms7002m_xxtsp_bst_isdone(&d->base.lmsstate, LMS_RXTSP, &bist_done_rx);
        res = res ? res : lms7002m_xxtsp_bst_isdone(&d->base.lmsstate, LMS_TXTSP, &bist_done_tx);
        USDR_LL_LOG(dev, "XDEV", USDR_LOG_WARNING, "BIST TX_DONE=%d RX_DONE=%d\n", bist_done_tx, bist_done_rx);
    } while (!res && (!bist_done_rx || !bist_done_tx));
    // Wait for DC autocal

    if (d->base.tx_run[0] || d->base.tx_run[1]) {
        // LML was recalibrated with TX running and TXTSP was reset on the way
        res = res ? res : usleep(50000);
        res = res ? res : xsdr_check_rxtx_quality(d, 1);
    }
    return res;
}



int xsdr_clk_debug_info(xsdr_dev_t *d)
{
    lldev_t dev = d->base.lmsstate.dev;
    // subdev_t subdev = d->base.lmsstate.subdev;
    unsigned crx, ctx, caux;
    int res = 0;

    uint32_t dump[13];

    res = res ? res : dev_gpi_get32(dev, IGPI_MEAS_RXCLK, &crx);
    res = res ? res : dev_gpi_get32(dev, IGPI_MEAS_TXCLK, &ctx);
    res = res ? res : dev_gpi_get32(dev, IGPI_CLK1PPS, &caux);
    if (res)
        return res;

    if (!d->ssdr_pro) {
        for (unsigned h = 0; h < 13; h++) {
            unsigned p = ((h & 0x3) << 2) | (h >> 2);
            res = res ? res : xsdr_phy_rx_reg(d, false, PHY_REG_RXBANK_LFSRCHK, p, 0);
            res = res ? res : xsdr_phy_rx_reg(d, false, PHY_REG_RXBANK_LFSRCHK, p, 0);
            res = res ? res : xsdr_phy_rx_reg(d, false, PHY_REG_RXBANK_LFSRCHK, p, 0);
            res = res ? res : xsdr_phy_rx_reg(d, false, PHY_REG_RXBANK_LFSRCHK, p, 0);

            res = res ? res : lowlevel_reg_rd32(dev, 0, REG_CFG_PHY_0, &dump[h]);
        }
    } else {
        memset(dump, 0, sizeof(dump));
    }


    USDR_LL_LOG(dev, "XDEV", USDR_LOG_WARNING, "PHY - RX %08x (%d) / TX %08x (%d) / AUX %08x (%d) %d/%d/%d/%d  %d/%d/%d/%d  %d/%d/%d/%d -- %d \n",
             crx, crx & 0xfffffff,
             ctx, ctx & 0xfffffff,
             caux, caux & 0xfffffff,
             dump[0], dump[1], dump[2], dump[3],  dump[4], dump[5], dump[6], dump[7],   dump[8], dump[9], dump[10], dump[11], dump[12]
             );
    return res;
}

int xsdr_set_rx_port_switch(xsdr_dev_t *d, unsigned path)
{
    USDR_LL_LOG(d->base.lmsstate.dev, "XDEV", USDR_LOG_INFO, "RXSW:%d\n", path);
    return dev_gpo_set(d->base.lmsstate.dev, IGPO_RXSW, path);
}

int xsdr_set_tx_port_switch(xsdr_dev_t *d, unsigned path)
{
    USDR_LL_LOG(d->base.lmsstate.dev, "XDEV", USDR_LOG_INFO, "TXSW:%d\n", path);
    return dev_gpo_set(d->base.lmsstate.dev, IGPO_TXSW, path);
}

static
int _xsdr_antenna_port_switch(lms7002_dev_t *d, int dir, unsigned path)
{
    xsdr_dev_t *dev = container_of(d, xsdr_dev_t, base);

    if (dir == RFIC_LMS7_TX) {
        return xsdr_set_tx_port_switch(dev, path);
    } else if (dir == RFIC_LMS7_RX) {
        return xsdr_set_rx_port_switch(dev, path);
    }

    return -EINVAL;
}

static bool _xsdr_run_params_stream_is_swap(unsigned chs, unsigned flags)
{
    return (chs == LMS7_CH_AB && (flags & RFIC_SWAP_AB)) ||
            chs == LMS7_CH_B;
}

static
const lms7002m_lml_map_t lms7nfe_get_lml_portcfg(bool rx, unsigned chs, unsigned flags)
{
    static const lms7002m_lml_map_t diqarray[] = {
        {{ LML_AI, LML_AQ, LML_BI, LML_BQ }},
        {{ LML_AQ, LML_AI, LML_BQ, LML_BI }},
        {{ LML_BI, LML_BQ, LML_AI, LML_AQ }},
        {{ LML_BQ, LML_BI, LML_AQ, LML_AI }},
    };

    unsigned diqidx = 0;
    if (flags & RFIC_SWAP_IQ)
        diqidx |= 1;

    if (_xsdr_run_params_stream_is_swap(chs, flags))
        diqidx |= 2;

    USDR_LOG("XDEV", USDR_LOG_WARNING, "%s_diqidx=%d\n", rx ? "rx" : "tx", diqidx);
    return diqarray[diqidx];
}

int xsdr_rfic_streaming_xflags(xsdr_dev_t *d,
                               unsigned xor_rx_flags,
                               unsigned xor_tx_flags)
{
    d->base.rx_siso = (d->hwchans_rx == 1 || d->dpump);
    d->base.tx_siso = (d->hwchans_tx == 1 || d->dpump);
    d->dsp_rxcfg = xor_rx_flags;
    d->base.map_rx = lms7nfe_get_lml_portcfg(true, d->base.lml_rx_chs, (d->base.lml_rx_flags ^ d->dsp_rxcfg));
    d->base.map_tx = lms7nfe_get_lml_portcfg(false, d->base.lml_tx_chs, (d->base.lml_tx_flags ^ xor_tx_flags));
    return lms7002m_limelight_map(&d->base.lmsstate,
                                  d->base.lml_mode.rx_port == 1 ? d->base.rx_siso : d->base.tx_siso,
                                  d->base.lml_mode.rx_port == 1 ? d->base.tx_siso : d->base.rx_siso,
                                  d->base.lml_mode.rx_port == 1 ? d->base.map_rx : d->base.map_tx,
                                  d->base.lml_mode.rx_port == 1 ? d->base.map_tx : d->base.map_rx);
}

int xsdr_rfic_streaming_up(xsdr_dev_t *d, unsigned dir,
                           unsigned rx_chs, unsigned rx_flags,
                           unsigned tx_chs, unsigned tx_flags)
{
    int res = lms7002m_streaming_up(&d->base, dir, (lms7002m_mac_mode_t)rx_chs, rx_flags, (lms7002m_mac_mode_t)tx_chs, tx_flags);
    if (res)
        return res;

    d->afe_active = true;
    return 0;
}


int xsdr_rfic_streaming_down(xsdr_dev_t *d, unsigned dir)
{
    d->afe_active = false;

    return lms7002m_streaming_down(&d->base, dir);
}

int xsdr_rfic_bb_set_freq(xsdr_dev_t *d,
                        unsigned channel,
                        bool dir_tx,
                        int64_t freq)
{
   return lms7002m_bb_set_freq(&d->base, channel, dir_tx, freq);
}

int xsdr_rfic_bb_set_badwidth(xsdr_dev_t *d,
                           unsigned channel,
                           bool dir_tx,
                           unsigned bw,
                           unsigned* actualbw)
{
    return lms7002m_bb_set_badwidth(&d->base, channel, dir_tx, bw, actualbw);
}

int xsdr_rfic_set_gain(xsdr_dev_t *d,
                     unsigned channel,
                     unsigned gain_type,
                     int gain,
                     double *actualgain)
{
    return lms7002m_set_gain(&d->base, channel, gain_type, gain, actualgain);
}


enum {
    LMS8_TXA_CHIDX = 0,
    LMS8_TXB_CHIDX = 1,
    LMS8_RXA_CHIDX = 2,
    LMS8_RXB_CHIDX = 3,
};

int xsdr_rfic_fe_set_freq(xsdr_dev_t *d,
                       unsigned channel,
                       unsigned type,
                       double freq,
                       double *actualfreq)
{
    int res = 0;
    double original = freq;
    double actual_lms7;
    double actual_lms8 = 0;
    int64_t lms8_freq = 0;
    uint64_t other_freq = (type == RFIC_LMS7_TUNE_RX_FDD) ? d->freq_txlo : d->freq_rxlo;
    bool current_changed = false;
    bool other_active = (other_freq >= d->lms8_switchover_freq) && ((type == RFIC_LMS7_TUNE_RX_FDD) ?
                                                                       (d->base.tx_run[0] || d->base.tx_run[1]) :
                                                                       (d->base.rx_run[0] || d->base.rx_run[1]));
    if (d->ssdr && freq >= d->lms8_switchover_freq) {
        float bwef = d->lms8st_bwef_1000 / 1000.0;
        unsigned lob = (d->lms7_lob == 0) ? 2.01e9 : d->lms7_lob;
        unsigned pwr_msk =
            (d->base.tx_run[0] ? 1 << LMS8_TXA_CHIDX : 0) |
            (d->base.tx_run[1] ? 1 << LMS8_TXB_CHIDX : 0) |
            (d->base.rx_run[0] ? 1 << LMS8_RXA_CHIDX : 0) |
            (d->base.rx_run[1] ? 1 << LMS8_RXB_CHIDX : 0);

        if (other_active) {
            double delta = fabs(original - other_freq);
            if (delta > 1.5e9) {
                USDR_LL_LOG(d->base.lmsstate.dev, "XDEV", USDR_LOG_ERROR, "Both TX & RX path use high band, however RX and TX freqs are %.3f Mhz apart! sSDR use shared LO for both RX & TX: either reduce delta or use different bands\n",
                            delta / 1e6);
                return -EINVAL;
            }
        }

        if (d->lms8_int_mode) {
            if (other_active) {
                lms8_freq = (((freq + other_freq) / 2) - lob + d->base.fref / 2) / d->base.fref;
            } else {
                lms8_freq = (freq - lob + d->base.fref / 2) / d->base.fref;
            }
            lms8_freq *= d->base.fref;
        } else {
            if (other_active) {
                lms8_freq = ((freq + other_freq) / 2) - lob;
            } else {
                lms8_freq = freq - lob;
            }
        }

        lob = freq - lms8_freq;
        if (d->lms8_lo_freq != lms8_freq) {
            res = res ? res : dev_gpo_set(d->base.lmsstate.dev, IGPO_LMS8_CTRL, 0x81);

            if (d->lms8_mode_b) {
                res = res ? res : lms8001b_hlmix_loss_set(&d->lms8, LMS8_TXA_CHIDX, d->base.tx_run[0] ? 0 : 0xf);
                res = res ? res : lms8001b_hlmix_loss_set(&d->lms8, LMS8_TXB_CHIDX, d->base.tx_run[1] ? 0 : 0xf);
                res = res ? res : lms8001b_hlmix_loss_set(&d->lms8, LMS8_RXA_CHIDX, d->base.rx_run[0] ? 0 : 0xf);
                res = res ? res : lms8001b_hlmix_loss_set(&d->lms8, LMS8_RXB_CHIDX, d->base.rx_run[1] ? 0 : 0xf);
            } else {
                res = res ? res : lms8001a_ch_lna_pa_set(&d->lms8, LMS8_TXA_CHIDX, d->base.tx_run[0] ? 0 : ~0, d->base.tx_run[0] ? 0 : ~0);
                res = res ? res : lms8001a_ch_lna_pa_set(&d->lms8, LMS8_TXB_CHIDX, d->base.tx_run[1] ? 0 : ~0, d->base.tx_run[1] ? 0 : ~0);
                res = res ? res : lms8001a_ch_lna_pa_set(&d->lms8, LMS8_RXA_CHIDX, d->base.rx_run[0] ? 0 : ~0, d->base.rx_run[0] ? 0 : ~0);
                res = res ? res : lms8001a_ch_lna_pa_set(&d->lms8, LMS8_RXB_CHIDX, d->base.rx_run[1] ? 0 : ~0, d->base.rx_run[1] ? 0 : ~0);
            }

            if (!d->ssdr_pro) {
                res = res ? res : lms8001_core_enable(&d->lms8, 1, 1, 1);
            } else {
                res = res ? res : lms8001_core_enable(&d->lms8, 0, 0, 0);
            }
            res = res ? res : lms8001_ch_enable(&d->lms8, pwr_msk);

            res = res ? res : lms8001_smart_tune(&d->lms8, 0, freq - lob, d->base.fref,
                                                 d->lms8st_loopbw, d->lms8st_phasemargin, bwef, d->lms8st_flock_n);

            res = res ? res : dev_gpo_set(d->base.lmsstate.dev, IGPO_LMS8_CTRL, 0x80);
            if (res)
                return res;

            d->lms8_lo_freq = freq - lob;
        }

        USDR_LL_LOG(d->base.lmsstate.dev, "XDEV", USDR_LOG_INFO, "Setting FREQ  %.3f Mhz, LNB %.3f Mhz\n", freq / 1.0e6, lob / 1.0e6);
        freq = lob;
        actual_lms8 = d->lms8_lo_freq;
        current_changed = true;
    }

    bool tune_rx = (type == RFIC_LMS7_TUNE_RX_FDD || type == RFIC_LMS7_TX_AND_RX_TDD);
    bool tune_tx = (type == RFIC_LMS7_TUNE_TX_FDD || type == RFIC_LMS7_TX_AND_RX_TDD);
    bool lms7_same =
        (type == RFIC_LMS7_TUNE_RX_FDD && d->lms7_rxlo_last == freq) ||
        (type == RFIC_LMS7_TUNE_TX_FDD && d->lms7_txlo_last == freq);

    // Always record RF frequency: auto band selection (xsdr_on_change_signal) depends on it
    if (tune_rx)
        d->freq_rxlo = original;
    if (tune_tx)
        d->freq_txlo = original;

    if (lms7_same) {
        // LMS7 LO unchanged, but RF band (direct vs LMS8 path) may have changed
        actual_lms7 = freq;
        if (type == RFIC_LMS7_TUNE_RX_FDD && (d->base.rx_run[0] || d->base.rx_run[1]))
            res = lms7002m_signal_event(&d->base, XSDR_RX_LNA_CHANGED);
        else if (type == RFIC_LMS7_TUNE_TX_FDD && (d->base.tx_run[0] || d->base.tx_run[1]))
            res = lms7002m_signal_event(&d->base, XSDR_TX_LNA_CHANGED);
    } else {
        res = lms7002m_fe_set_freq(&d->base, channel, type, freq, &actual_lms7);
        if (type == RFIC_LMS7_TUNE_RX_FDD) {
            d->lms7_rxlo_last = (res == 0) ? freq : 0;
        } else if (type == RFIC_LMS7_TUNE_TX_FDD) {
            d->lms7_txlo_last = (res == 0) ? freq : 0;
        } else {
            // TDD: SXR is disabled and SXT drives both, so FDD caches are no longer valid
            d->lms7_rxlo_last = 0;
            d->lms7_txlo_last = 0;
        }
    }

    if (res == 0 && other_active && current_changed) {
        unsigned ntype = (type == RFIC_LMS7_TUNE_RX_FDD) ? RFIC_LMS7_TUNE_TX_FDD : RFIC_LMS7_TUNE_RX_FDD;
        double nfreq = other_freq - lms8_freq;
        res = lms7002m_fe_set_freq(&d->base, channel, ntype, nfreq, NULL);

        USDR_LL_LOG(d->base.lmsstate.dev, "XDEV", USDR_LOG_INFO, "Freq configuration updated: RX_LO=%.3f TX_LO=%.3f LMS8_LO=%.3f\n",
                    d->base.rx_lo / 1e6, d->base.tx_lo / 1e6, lms8_freq / 1e6);
    }

    if (res == 0 && actualfreq) {
        *actualfreq = actual_lms8 + actual_lms7;
    }

    // LO correction
    // res = res ? res : lms7002m_dc_corr_en(&d->base.lmsstate, d->base.rx_run[0], d->base.rx_run[1], d->base.tx_run[0], d->base.tx_run[1]);
    return res;
}

int xsdr_on_change_signal(lms7002_dev_t *dev, enum sigtype t)
{
    xsdr_dev_t *d = (xsdr_dev_t *)(dev);
    switch (t) {
    case XSDR_RX_LO_CHANGED:
    case XSDR_RX_LNA_CHANGED:
        return get_antenna_cfg_by_freq(d->freq_rxlo, d->base.cfg_auto_rx, MAX_RX_BANDS);
        //return (d->freq_rxlo > d->lms8_switchover_freq) ? 1 : 0;
    case XSDR_TX_LO_CHANGED:
    case XSDR_TX_LNA_CHANGED:
        return get_antenna_cfg_by_freq(d->freq_txlo, d->base.cfg_auto_tx, MAX_TX_BANDS);
        //return (d->freq_txlo > d->lms8_switchover_freq) ? 1 : 0;
    };
    return 0;
}

int xsdr_rfic_rfe_set_path(xsdr_dev_t *d,
                           unsigned path)
{
    return lms7002m_rfe_set_path(&d->base, (rfic_lms7_rf_path_t)path);
}

int xsdr_rfic_tfe_set_path(xsdr_dev_t *d,
                           unsigned path)
{
    return lms7002m_tfe_set_path(&d->base, (rfic_lms7_rf_path_t)path);
}

int xsdr_rfic_fe_set_lna(xsdr_dev_t *d,
                         unsigned channel,
                         unsigned lna)
{
    return lms7002m_fe_set_lna(&d->base, channel, lna);
}

int xsdr_tx_antennat_port_cfg(xsdr_dev_t *d, unsigned mask)
{
    int res = 0;
    d->dsp_txcfg = mask;

    // 2 - mute_a
    // 1 - mute_b

    if (mask & 2) {
        res = res ? res : lms7002m_mac_set(&d->base.lmsstate, LMS7_CH_A);
        res = res ? res : lms7002m_trf_path(&d->base.lmsstate, TRF_MUTE, TRF_MODE_NORMAL);
    }

    if (mask & 1) {
        res = res ? res : lms7002m_mac_set(&d->base.lmsstate, LMS7_CH_B);
        res = res ? res : lms7002m_trf_path(&d->base.lmsstate, TRF_MUTE, TRF_MODE_NORMAL);
    }
    return res;
}


int xsdr_ctor(lldev_t dev, xsdr_dev_t *d)
{
    memset(d, 0, sizeof(xsdr_dev_t));
    d->base.lmsstate.dev = dev;

    d->base.on_ant_port_sw = &_xsdr_antenna_port_switch;
    d->base.on_get_lml_portcfg = &lms7nfe_get_lml_portcfg;

    // TX filter gain of the ladder at RCAL 0 and CG_IAMP 2, at every TX bandwidth. Measured on TX A at 920 MHz, two-tone,
    // TX filter 2.5 .. 40 MHz: the TX is linear to +1 .. +3 dBm a tone (IM3 -45 dBc) whatever filter and CG_IAMP get it
    // there, and at this gain full scale is that point (+2.5 dBm a tone, IM3 -45 dBc at 2.5 MHz). The passband gain goes
    // as CG_IAMP / (RCAL + r0) within 0.6 dB at all of them, so CG_IAMP 5 at 10 MHz, 10 at 20 MHz, 6 at 40 MHz (the old
    // fit gave 1, 3, 7 and 27: -2 dBm a tone up to 20 MHz, IM3 -12 dBc at 40 MHz). Over CG_IAMP 22 .. 32 the TX DC
    // offset is more than the calibration can take
    d->base.tx_tbb_cg0 = 2;

    d->lms8_rx_f_switchover = 3.5e9;
    d->lms8_tx_f_switchover = 3.5e9;

    d->lms8st_loopbw = 300000;
    d->lms8st_phasemargin = 50;
    d->lms8st_bwef_1000 = 2000;
    d->lms8st_flock_n = 100;
    d->lms8st_iq_gen = 0;
    d->lms8st_int_mod = 0;
    d->lms8st_enabled = 1;

    // Use integer mode for LMS8001 by default
    d->lms8_int_mode = true;
    d->lms8_switchover_freq = 3e9;
    return 0;
}

int _xsdr_init_revx(xsdr_dev_t *d, unsigned hwid)
{
    lldev_t dev = d->base.lmsstate.dev;
    unsigned hwid_rev = (d->hwid >> 8) & 0xff;
    unsigned subdev = 0;
    int res = 0;
    bool pg = false;

    enum tx_switch_cfg {
        TX_SW_NORMAL = 0,
        TX_SW_HARD_W = 1,
        TX_SW_HARD_H = 2,
    };
    enum tx_switch_cfg txcfg =
            getenv("USDR_TX_W") ? TX_SW_HARD_W :
            getenv("USDR_TX_H") ? TX_SW_HARD_H : TX_SW_NORMAL;

    // TODO Read configuration from FLASH

    // Antenna band switch configuration
    d->base.cfg_auto_rx[0].stop_freq = 2200e6;
    d->base.cfg_auto_rx[0].band = RFE_LNAW;
    d->base.cfg_auto_rx[0].sw = 0;
    d->base.cfg_auto_rx[0].swlb = 1;
    strncpy(d->base.cfg_auto_rx[0].name0, "LNAW", sizeof(d->base.cfg_auto_rx[0].name0));
    strncpy(d->base.cfg_auto_rx[0].name1, "W", sizeof(d->base.cfg_auto_rx[0].name1));
    d->base.cfg_auto_rx[1].stop_freq = 4000e6;
    d->base.cfg_auto_rx[1].band = RFE_LNAH;
    d->base.cfg_auto_rx[1].sw = 1;
    d->base.cfg_auto_rx[1].swlb = 0;
    strncpy(d->base.cfg_auto_rx[1].name0, "LNAH", sizeof(d->base.cfg_auto_rx[1].name0));
    strncpy(d->base.cfg_auto_rx[1].name1, "H", sizeof(d->base.cfg_auto_rx[1].name1));
    d->base.cfg_auto_rx[2].stop_freq = 4000e6;
    d->base.cfg_auto_rx[2].band = RFE_LNAL;
    d->base.cfg_auto_rx[2].sw = 1;
    d->base.cfg_auto_rx[2].swlb = 0;
    strncpy(d->base.cfg_auto_rx[2].name0, "LNAL", sizeof(d->base.cfg_auto_rx[2].name0));
    strncpy(d->base.cfg_auto_rx[2].name1, "EXT", sizeof(d->base.cfg_auto_rx[2].name1));

    d->base.cfg_auto_tx[0].stop_freq = (txcfg == TX_SW_HARD_H) ? 0 :
                                  (txcfg == TX_SW_HARD_W) ? 4000e6 : 2200e6;
    d->base.cfg_auto_tx[0].band = 1;
    d->base.cfg_auto_tx[0].sw = 1;
    d->base.cfg_auto_tx[0].swlb = 0;
    strncpy(d->base.cfg_auto_tx[0].name0, "W", sizeof(d->base.cfg_auto_tx[0].name0));
    strncpy(d->base.cfg_auto_tx[0].name1, "B1", sizeof(d->base.cfg_auto_tx[0].name1));
    d->base.cfg_auto_tx[1].stop_freq = 4000e6;
    d->base.cfg_auto_tx[1].band = 2;
    d->base.cfg_auto_tx[1].sw = 0;
    d->base.cfg_auto_tx[1].swlb = 1;
    strncpy(d->base.cfg_auto_tx[1].name0, "H", sizeof(d->base.cfg_auto_tx[1].name0));
    strncpy(d->base.cfg_auto_tx[1].name1, "B2", sizeof(d->base.cfg_auto_tx[1].name1));

    if (d->ssdr_ext_lna) {
        d->lms8_switchover_freq = 3.25e9;
        d->base.cfg_auto_tx[0].stop_freq = d->lms8_switchover_freq;
        d->base.cfg_auto_tx[1].stop_freq = 12500e6;

        // QPC8019Q rxsw[0] 0: RFC1 -- HF; 1: RFC2 -- selector 1
        // QPC8019Q rxsw[1] 0: RFC1 -- W;  1: RFC2 -- L

        d->base.cfg_auto_rx[0].stop_freq = 1800e6;
        d->base.cfg_auto_rx[0].band = RFE_LNAL;
        d->base.cfg_auto_rx[0].sw = 3;
        d->base.cfg_auto_rx[0].swlb = 0;
        strncpy(d->base.cfg_auto_rx[0].name0, "LNAL", sizeof(d->base.cfg_auto_rx[0].name0));
        strncpy(d->base.cfg_auto_rx[0].name1, "L", sizeof(d->base.cfg_auto_rx[0].name1));
        d->base.cfg_auto_rx[1].stop_freq = d->lms8_switchover_freq;
        d->base.cfg_auto_rx[1].band = RFE_LNAW;
        d->base.cfg_auto_rx[1].sw = 1;
        d->base.cfg_auto_rx[1].swlb = 0;
        strncpy(d->base.cfg_auto_rx[1].name0, "LNAW", sizeof(d->base.cfg_auto_rx[1].name0));
        strncpy(d->base.cfg_auto_rx[1].name1, "W", sizeof(d->base.cfg_auto_rx[1].name1));
        d->base.cfg_auto_rx[2].stop_freq = 12500e6;
        d->base.cfg_auto_rx[2].band = RFE_LNAH;
        d->base.cfg_auto_rx[2].sw = 0;
        d->base.cfg_auto_rx[2].swlb = 1;
        strncpy(d->base.cfg_auto_rx[2].name0, "LNAH", sizeof(d->base.cfg_auto_rx[2].name0));
        strncpy(d->base.cfg_auto_rx[2].name1, "H", sizeof(d->base.cfg_auto_rx[2].name1));

    } else if (hwid == SSDR_DEV || hwid == SSDRPRO_DEV) {
        // QPC8019Q   0: RFC1 -- HF; 1: RFC2 -- LF

        d->base.cfg_auto_rx[0].stop_freq = d->lms8_switchover_freq;
        d->base.cfg_auto_tx[0].stop_freq = d->lms8_switchover_freq;
        d->base.cfg_auto_rx[1].stop_freq = 12500e6;
        d->base.cfg_auto_tx[1].stop_freq = 12500e6;

        d->base.cfg_auto_rx[0].sw = 1;
        d->base.cfg_auto_rx[0].swlb = 0;

        d->base.cfg_auto_rx[1].sw = 0;
        d->base.cfg_auto_rx[1].swlb = 1;
    }

    res = res ? res : dev_gpo_set(dev, IGPO_LMS_PWR, 0x80);
    res = res ? res : dev_gpo_set(dev, IGPO_LMS_PWR, 0x00);
    if (res)
        return res;

    if (getenv("USDR_BARE_DEV")) {
        return 0;
    }

    uint16_t rev = 0xffff;
    res = lp8758_get_rev(dev, subdev, I2C_BUS_LP8758_FPGA, &rev);
    if (res)
        return res;

    bool good_pmic = (hwid == SSDRPRO_DEV) ? (rev == 0xe302) :  (rev == 0xe001);
    if (good_pmic) {
        d->pmic_ch145_valid = true;
    }

    USDR_LL_LOG(dev, "XDEV", (good_pmic) ? USDR_LOG_INFO : USDR_LOG_ERROR, "PMIC_RFIC ver %04x (%d)\n",
             rev, d->pmic_ch145_valid);

    if (hwid == SSDRPRO_DEV) {
        res = lp8758_vout_set(dev, subdev, I2C_BUS_LP8758_FPGA, 3, 2040);
    } else if (hwid == SSDR_DEV) {
        res = lp8758_vout_set(dev, subdev, I2C_BUS_LP8758_FPGA, 1, 2040);
    } else {
        // TODO check if we need this rail
        res = lp8758_vout_set(dev, subdev, I2C_BUS_LP8758_FPGA, 1, 1480);
    }

    if (hwid == SSDRPRO_DEV) {
        // TODO adjust VCORE to 0.88V
        // res = res ? res : lp8758_vout_set(dev, subdev, I2C_BUS_LP8758_FPGA, 0, 880);
        res = res ? res : lp8758_vout_set(dev, subdev, I2C_BUS_LP8758_FPGA, 1, 1280);
        res = res ? res : lp8758_vout_set(dev, subdev, I2C_BUS_LP8758_FPGA, 2, 1850);
    } else {
        // LMS Vcore boost to 1.25V
        res = res ? res : lp8758_vout_set(dev, subdev, I2C_BUS_LP8758_FPGA, 2, 1280);
        res = res ? res : lp8758_vout_set(dev, subdev, I2C_BUS_LP8758_FPGA, 3, 1850);
    }

    res = res ? res : lp8758_vout_ctrl(dev, subdev, I2C_BUS_LP8758_FPGA, 0, 1, 1); //1v0 | 0v9 -- less affected
    res = res ? res : lp8758_vout_ctrl(dev, subdev, I2C_BUS_LP8758_FPGA, 1, 1, 1); //2v5 | 1v2 -- less affected
    res = res ? res : lp8758_vout_ctrl(dev, subdev, I2C_BUS_LP8758_FPGA, 2, 1, 1); //1v2 | 1v8
    res = res ? res : lp8758_vout_ctrl(dev, subdev, I2C_BUS_LP8758_FPGA, 3, 1, 1); //1v8 | 2v7

    // Wait for power to settle
    for (unsigned i = 0; !res && !pg && (i < 100); i++) {
        usleep(1000);
        res = res ? res : lp8758_check_pg(dev, subdev, I2C_BUS_LP8758_FPGA, 0xf, &pg);
    }

    if (!pg) {
        USDR_LL_LOG(dev, "XDEV", USDR_LOG_INFO, "Couldn't set PMIC voltages!\n");
        return -EIO;
    }

    d->lms8_alive = false;
    // Enable internal clocking by default
    res = res ? res : dev_gpo_set(d->base.lmsstate.dev, IGPO_CLK_CFG, 1);
    if (hwid == SSDR_DEV || hwid == SSDRPRO_DEV) {
        uint32_t chipver = ~0;
        unsigned lms8_step = LMS8_MPW2024;
        unsigned ssdr_rev;

        if (hwid == SSDR_DEV && hwid_rev == 0xff) {
            lms8_step = LMS8_MPW2015;
            d->lms8_mode_b = true;
            ssdr_rev = 0;
        } else if (hwid == SSDR_DEV && hwid_rev == 0x00) {
            // This revision can be with A and B chips, need to set SSDR_LMS8B enviroment for B variant
            ssdr_rev = 2; // Technically it's 1 but we use 2 in all documentation
        } else {
            ssdr_rev = 3;
        }

        USDR_LL_LOG(dev, "XDEV", USDR_LOG_INFO, "sSDR Rev%d\n", ssdr_rev);

        // Override chip settings if LMS8 was reworked to non-stadard
        if (getenv("LMS8_MPW2015")) {
            lms8_step = LMS8_MPW2015;
        }
        if (getenv("SSDR_LMS8B")) {
            d->lms8_mode_b = true;
        }

        // Check LMS8 presence
        res = res ? res : dev_gpo_set(dev, IGPO_LMS8_CTRL, 0x00);
        res = res ? res : dev_gpo_set(dev, IGPO_LDOLMS_EN, 1); // Enable LDOs
        res = res ? res : dev_gpo_set(dev, IGPO_LMS_PWR, 9);   // LMS
        usleep(100000);

        res = res ? res : lowlevel_spi_tr32(dev, d->base.lmsstate.subdev, 0, 0x002F0000, &chipver);
        USDR_LL_LOG(dev, "XDEV", USDR_LOG_INFO, "LMS7002 version %08x\n", chipver);

        for (unsigned j = 0; j < 5; j++) {
            res = res ? res : dev_gpo_set(dev, IGPO_LMS8_CTRL, 0x81);
            usleep(100000);

            res = res ? res : lowlevel_spi_tr32(dev, d->base.lmsstate.subdev, 0, 0x800000ff, &chipver);
            res = res ? res : lowlevel_spi_tr32(dev, d->base.lmsstate.subdev, 0, 0x000f0000, &chipver);
            USDR_LL_LOG(dev, "XDEV", USDR_LOG_INFO, "LMS8001 version %08x, assume chip is LMS8001%c-MPW%d\n",
                        chipver, d->lms8_mode_b ? 'B' : 'A', lms8_step == LMS8_MPW2015 ? 2015 : 2024);

            res = res ? res : lms8001_create(dev, d->base.lmsstate.subdev, 0, lms8_step, &d->lms8);
            res = res ? res : dev_gpo_set(dev, IGPO_LMS8_CTRL, 0x80);

            if (chipver != 0x00004040) {
                usleep(100000);
            } else {
                d->lms8_alive = true;
                break;
            }
        }

        if (!getenv("USDR_BARE_DEV") && (!d->lms8_alive)) {
            USDR_LL_LOG(dev, "XDEV", USDR_LOG_ERROR, "LMS8001 not detected, check the board!\n");
            return -EFAULT;
        }

        if (hwid == SSDRPRO_DEV) {
            uint8_t s[16] = { 0, };
            res = res ? res : at24_saddr_mem_get(dev, d->base.lmsstate.subdev, I2C_DEV_AT24_SEC, AT24_SECURE_SERIAL_OFF, 16, s);

            USDR_LL_LOG(dev, "XDEV", USDR_LOG_ERROR, "AT24_SERIAL: %02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x\n",
                        s[0], s[1], s[2], s[3], s[4], s[5], s[6], s[7], s[8], s[9], s[10], s[11], s[12], s[13], s[14], s[15]);
        }
    }
    return res;
}

int xsdr_trspi_lms8(xsdr_dev_t *d, uint32_t out, uint32_t* in)
{
    int res = 0;
    lldev_t dev = d->base.lmsstate.dev;

    if (!d->ssdr)
        return -EINVAL;

    res = res ? res : dev_gpo_set(dev, IGPO_LMS8_CTRL, 0x81);
    usleep(100);
    res = res ? res : lowlevel_spi_tr32(dev, d->base.lmsstate.subdev, 0, out, in);
    usleep(100);
    res = res ? res : dev_gpo_set(dev, IGPO_LMS8_CTRL, 0x80);

    return res;
}

int _xsdr_init_revo(xsdr_dev_t *d)
{
    lldev_t dev = d->base.lmsstate.dev;
    unsigned subdev = 0;
    int res = 0;
    int mid_range;
    uint16_t rev;
    bool bpg;
    uint32_t cfg;

    // Antenna band switch configuration
    d->base.cfg_auto_rx[0].stop_freq = 1100e6;
    d->base.cfg_auto_rx[0].band = RFE_LNAL;
    d->base.cfg_auto_rx[0].sw = 1;
    d->base.cfg_auto_rx[0].swlb = 3;
    strncpy(d->base.cfg_auto_rx[0].name0, "LNAL", sizeof(d->base.cfg_auto_rx[0].name0));
    strncpy(d->base.cfg_auto_rx[0].name1, "L", sizeof(d->base.cfg_auto_rx[0].name1));
    d->base.cfg_auto_rx[1].stop_freq = 2700e6;
    d->base.cfg_auto_rx[1].band = RFE_LNAW;
    d->base.cfg_auto_rx[1].sw = 0;
    d->base.cfg_auto_rx[1].swlb = 3;
    strncpy(d->base.cfg_auto_rx[1].name0, "LNAW", sizeof(d->base.cfg_auto_rx[1].name0));
    strncpy(d->base.cfg_auto_rx[1].name1, "W", sizeof(d->base.cfg_auto_rx[1].name1));
    d->base.cfg_auto_rx[2].stop_freq = 4000e6;
    d->base.cfg_auto_rx[2].band = RFE_LNAH;
    d->base.cfg_auto_rx[2].sw = 2;
    d->base.cfg_auto_rx[2].swlb = 3;
    strncpy(d->base.cfg_auto_rx[2].name0, "LNAH", sizeof(d->base.cfg_auto_rx[2].name0));
    strncpy(d->base.cfg_auto_rx[2].name1, "H", sizeof(d->base.cfg_auto_rx[2].name1));


    d->base.cfg_auto_tx[0].stop_freq = 2200e6;
    d->base.cfg_auto_tx[0].band = 2;
    d->base.cfg_auto_tx[0].sw = 0;
    d->base.cfg_auto_tx[0].swlb = 1;
    strncpy(d->base.cfg_auto_tx[0].name0, "W", sizeof(d->base.cfg_auto_tx[0].name0));
    strncpy(d->base.cfg_auto_tx[0].name1, "B2", sizeof(d->base.cfg_auto_tx[0].name1));
    d->base.cfg_auto_tx[1].stop_freq = 4000e6;
    d->base.cfg_auto_tx[1].band = 1;
    d->base.cfg_auto_tx[1].sw = 1;
    d->base.cfg_auto_tx[1].swlb = 0;
    strncpy(d->base.cfg_auto_tx[1].name0, "H", sizeof(d->base.cfg_auto_tx[1].name0));
    strncpy(d->base.cfg_auto_tx[1].name1, "B1", sizeof(d->base.cfg_auto_tx[1].name1));


    // Reset
    res = res ? res : dev_gpo_set(dev, IGPO_LMS_PWR, 0x80);

    // Set external GPIOs to 3.3V
    res = res ? res : dev_gpo_set(dev, IGPO_IOVCCSEL, 1);
    // Take control of second I2C bus
    res = res ? res : dev_gpo_set(dev, IGPO_LMS_PWR, 1 << 4);

    rev = 0xffff;
    res = res ? res : lp8758_get_rev(dev, subdev, I2C_BUS_LP8758_LMSINIT, &rev);
    if (res)
        return res;

    USDR_LL_LOG(dev, "XDEV", USDR_LOG_INFO, "PMIC_LMS7 ver %04x\n", rev);
    if (rev != 0xe001) {
        return -EIO;
    }

    // Set LMS7 voltages
    res = res ? res : lp8758_vout_set(dev, subdev, I2C_BUS_LP8758_LMSINIT, 0, 2060);
    res = res ? res : lp8758_vout_set(dev, subdev, I2C_BUS_LP8758_LMSINIT, 1, 3360);
    res = res ? res : lp8758_vout_set(dev, subdev, I2C_BUS_LP8758_LMSINIT, 2, 1760);
    res = res ? res : lp8758_vout_set(dev, subdev, I2C_BUS_LP8758_LMSINIT, 3, 1500);
    // Force-PWM mode for all LMS7 & clock
    res = res ? res : lp8758_vout_ctrl(dev, subdev, I2C_BUS_LP8758_LMSINIT, 0, 1, 1);
    res = res ? res : lp8758_vout_ctrl(dev, subdev, I2C_BUS_LP8758_LMSINIT, 1, 1, 1);
    res = res ? res : lp8758_vout_ctrl(dev, subdev, I2C_BUS_LP8758_LMSINIT, 2, 1, 1);
    res = res ? res : lp8758_vout_ctrl(dev, subdev, I2C_BUS_LP8758_LMSINIT, 3, 1, 1);

    // wait for power good on all rails
    for (unsigned i = 0; i < 100; i++) {
        bpg = false;
        res = res ? res : lp8758_check_pg(dev, subdev, I2C_BUS_LP8758_LMSINIT, 0xf, &bpg);
        if (res)
            return res;

        if (bpg)
            break;

        usleep(1000);
    }
    if (!bpg) {
        USDR_LL_LOG(dev, "XDEV", USDR_LOG_ERROR, "PMIC_LMS7: couldn't set LMS7 volatges, giving up!\n");
        return -EIO;
    }

    // Switch second I2C to gpio control
    res = res ? res : dev_gpo_set(dev, IGPO_LMS_PWR, 0);

    rev = 0xffff;
    res = res ? res : lp8758_get_rev(dev, subdev, I2C_BUS_LP8758_FPGA, &rev);
    if (res)
        return res;

    USDR_LL_LOG(dev, "XDEV", USDR_LOG_INFO, "PMIC_RFIC ver %04x\n", rev);
    if (rev != 0xe001) {
        return -EIO;
    }

    res = res ? res : lp8758_vout_set(dev, subdev, I2C_BUS_LP8758_FPGA, 1, 3000);

    // Improve spour performance
    res = res ? res : lp8758_vout_ctrl(dev, subdev, I2C_BUS_LP8758_FPGA, 0, 1, 1); //1v0
    res = res ? res : lp8758_vout_ctrl(dev, subdev, I2C_BUS_LP8758_FPGA, 1, 1, 1); //vio
    res = res ? res : lp8758_vout_ctrl(dev, subdev, I2C_BUS_LP8758_FPGA, 2, 1, 1); //1v2
    res = res ? res : lp8758_vout_ctrl(dev, subdev, I2C_BUS_LP8758_FPGA, 3, 1, 1); //1v8

    uint16_t devid;
    res = res ? res : _dac_x0501_get_reg(dev, subdev, DEVID, &devid);
    if (res)
        return res;

    USDR_LL_LOG(dev, "XDEV", USDR_LOG_INFO, "DAC_ID=%x\n", devid);
    switch (devid) {
    case 0x0194:
    case 0x0195:
    case 0x2195:
        break;
    case 0xbeef:
    case 0xffff:
        goto rev4_check;
    default:
        return -EIO;
    }

    // TODO TCXO internal / external
    res = _dac_x0501_set_reg(dev, subdev, GAIN, 0x0101);
    if (res)
        return res;

    mid_range = (((3.0f / 2) * 1.1f) * 65535) / 2.5f;
    res = _dac_x0501_set_reg(dev, subdev, DAC, mid_range);
    if (res)
        return res;

    d->dac_old_r5 = true;
    USDR_LL_LOG(dev, "XDEV", USDR_LOG_INFO, "Detected r5\n");
    return 0;

rev4_check:
    res = _dac_mcp4725_set_vout(dev, subdev, (1.099f / 2) * 65535);
    if (res)
        return res;

    res = _dac_mcp4725_get_vout(dev, subdev, &cfg);
    if (res)
        return res;

    if (cfg == 0xdeadbeef) {
        USDR_LL_LOG(dev, "XDEV", USDR_LOG_ERROR, "MCP Config = %08x\n", cfg);
    }

    // unsigned q, r;
    // for (q = 0; q < 64; q++) {
    //     lowlevel_reg_rd32(dev, d->base.lmsstate.subdev, q, &r);
    // }

    // for (q = 1; q < 64; q++) {
    //     if (q == 15 || q == 7 || q == 8 || q == 9)
    //         continue;

    //     // if (q == 12)
    //     //     continue;

    //     lowlevel_reg_wr32(dev, d->base.lmsstate.subdev, q, 0);
    //     lowlevel_reg_rd32(dev, d->base.lmsstate.subdev, 0, &r);
    // }

    d->dac_old_r5 = false;
    USDR_LL_LOG(dev, "XDEV", USDR_LOG_INFO, "Detected r4\n");
    return 0;
}

static
int _xsdr_pwren_revx(xsdr_dev_t *d, bool on)
{
    int res;
    lldev_t dev = d->base.lmsstate.dev;

    USDR_LL_LOG(dev, "XDEV", (on && !d->pmic_ch145_valid) ? USDR_LOG_ERROR : USDR_LOG_INFO,
             "RFIC PWR:%d CH145:%d\n", on, d->pmic_ch145_valid);
    if (on && !d->pmic_ch145_valid) {
        // 1V45 is cricial for Rev0 XSDR and can be ignored in Rev2
        int id = -1;
        res = xsdr_gettemp_id(d, &id);
        if (res == 0) {
            USDR_LL_LOG(dev, "XDEV", USDR_LOG_WARNING, "TEMP ID: %04x\n", id);
        }

        return -EIO;
    }

    res = dev_gpo_set(dev, IGPO_LDOLMS_EN, on ? 1 : 0); // Enable LDOs
    if (res)
        return res;

    if (d->ssdr) {
        // Heavy load on 1.8VA
        usleep(100000);
    }
    usleep(1000);
    return 0;
}

static
int _xsdr_pwren_revo(xsdr_dev_t *d, bool on)
{
    return 0;
}

int xsdr_set_lms125vdd(xsdr_dev_t *d, unsigned vdd_mv)
{
    if (d->new_rev /* && !d->ssdr */) {
        return lp8758_vout_set(d->base.lmsstate.dev, d->base.lmsstate.subdev, I2C_BUS_LP8758_FPGA,
                               d->ssdr_pro ? 1 : 2, vdd_mv);
    }

    return -EINVAL;
}

int xsdr_set_vio(xsdr_dev_t *d, unsigned vio_mv)
{

    if (!d->new_rev) {
        if (vio_mv > 3300)
            vio_mv = 3300;
        else if (vio_mv < 1600)
            vio_mv = 1600;

        USDR_LL_LOG(d->base.lmsstate.dev, "XDEV", USDR_LOG_WARNING, "VIO set to %d mV\n", vio_mv);
        return lp8758_vout_set(d->base.lmsstate.dev, d->base.lmsstate.subdev, I2C_BUS_LP8758_FPGA, 1, vio_mv);
    }

    if (vio_mv > 2100)
        vio_mv = 2100;
    else if (vio_mv < 1600)
        vio_mv = 1600;

    USDR_LL_LOG(d->base.lmsstate.dev, "XDEV", USDR_LOG_WARNING, "VIO set to %d mV\n", vio_mv);
    return lp8758_vout_set(d->base.lmsstate.dev, d->base.lmsstate.subdev, I2C_BUS_LP8758_FPGA,
                           d->ssdr_pro ? 2 : 1, vio_mv);
}

int xsdr_pwren(xsdr_dev_t *d, bool on)
{
    int res;
    lldev_t dev = d->base.lmsstate.dev;

    res = dev_gpo_set(dev, IGPO_LMS_PWR, 0); //Disable, put into reset
    if (res)
        return res;
    usleep(5000);

    res = (d->new_rev) ?
                _xsdr_pwren_revx(d, on) :
                _xsdr_pwren_revo(d, on);
    if (res)
        return res;
    usleep(5000);

    res = dev_gpo_set(dev, IGPO_LMS_PWR, 1); //Enable LDO, put into reset
    if (res)
        return res;
    usleep(1000);

    res = dev_gpo_set(dev, IGPO_LMS_PWR, 9); //Enable LDO, reset release
    if (res)
        return res;
    usleep(2500);


    res = lms7002m_create(d->base.lmsstate.dev, d->base.lmsstate.subdev, SPI_LMS7,
                          (d->new_rev) ? 0 : 0x01B10D15, 1, &d->base.lmsstate);
    if (res)
        return res;

    if (on) {
        // The trim of the bias resistor, before anything that depends on the bias currents is set, tuned or
        // calibrated. Without it the chip works as before, at the code it has after reset
        struct lms7002m_bias_rp_cal rp;
        int rpres = lms7002m_bias_rp_calibrate(&d->base.lmsstate, &rp);
        if (rpres) {
            USDR_LL_LOG(dev, "XDEV", USDR_LOG_WARNING, "LMS7002M bias resistor calibration failed: %d (ADC bias %d, reference %d); trim left at %d\n",
                        rpres, rp.adc_bias, rp.ref, rp.code);
        } else {
            USDR_LL_LOG(dev, "XDEV", USDR_LOG_INFO, "LMS7002M bias resistor trim %d -> %d: resistor %d -> %d against reference %d (ADC bias %d)\n",
                        rp.code_was, rp.code, rp.res_was, rp.res, rp.ref, rp.adc_bias);
        }
    }

    d->pwr_en = on;
    return res;
}

int xsdr_usbclk(xsdr_dev_t *d, bool uclk)
{
    // Override for testing purposes
    return dev_gpo_set(d->base.lmsstate.dev, IGPO_USB_CLK_EN, uclk ? 1 : 0);
}

int xsdr_init(xsdr_dev_t *d)
{
    uint32_t hwid, hwcfg_devid;
    lldev_t dev = d->base.lmsstate.dev;
    int res;

    res = dev_gpi_get32(dev, IGPI_HWID, &hwid);
    if (res)
        return res;

    hwcfg_devid = (hwid >> 16) & 0xff;
    USDR_LL_LOG(dev, "XDEV", USDR_LOG_ERROR, "HWID %08x\n", hwid);

    const uint8_t phycfg_id = hwid & 0xff;
    const bool rx_port_is_1 = ((phycfg_id & PHY_CFG_LML2_IS_RX) != PHY_CFG_LML2_IS_RX);
    const bool tx_mmcm = ((phycfg_id & PHY_CFG_TX_MMCM) == PHY_CFG_TX_MMCM);
    const bool rx_mmcm = ((phycfg_id & PHY_CFG_RX_MMCM) == PHY_CFG_RX_MMCM);
    const bool mmcm_single = ((phycfg_id & PHY_CFG_SINGLE_MMCM) == PHY_CFG_SINGLE_MMCM);
    const bool sep_clkdiv = ((phycfg_id & PHY_CFG_SEP_CLKDIV_MSK) == PHY_CFG_SEP_CLKDIV_MSK);
    const bool has_duc_ddc = ((phycfg_id & PHY_CFG_HAS_DUC_DDC) == PHY_CFG_HAS_DUC_DDC);
    const bool exttx = ((phycfg_id & PHY_EXTENDED_TXFE) == PHY_EXTENDED_TXFE);

    d->hwid = hwid;
    d->hwchans_rx = 2; // Defaults to MIMO;
    d->hwchans_tx = 2; // Defaults to MIMO;
    d->siso_sdr_active_rx = false;
    d->siso_sdr_active_tx = false;
    d->rx_port_is_1 = rx_port_is_1;
    d->mmcm_rx = rx_mmcm;
    d->mmcm_tx = tx_mmcm;
    d->mmcm_single = mmcm_single;
    d->sep_clkdiv = sep_clkdiv;
    d->cfg_srate_siso_rx = 0;
    d->cfg_srate_siso_tx = 0;
    d->dpump = false;
    d->ssdr_pro = false;
    d->xilinx_usp = false;
    d->lms8_mode_b = false;
    d->has_duc_ddc = has_duc_ddc;
    d->exttx = exttx;
    d->ssdr_ext_lna = false;

    res = lms7002m_init(&d->base, dev, 0, XSDR_INT_REFCLK);
    if (res) {
        return res;
    }

    switch (hwcfg_devid) {
    case XSDR_DEV: d->new_rev = true; d->ssdr = false; break;
    case XTRX_DEV: d->new_rev = false; d->ssdr = false; break;
    case SSDR_DEV:
        if (((hwid >> 27) & 0x7) == 0x01) {
            d->ssdr_ext_lna = true;
        }
        d->new_rev = true;
        d->ssdr = true;
        break;
    case SSDRPRO_DEV: d->new_rev = true; d->ssdr = true; d->ssdr_pro = true; d->xilinx_usp = true; break;
    default:
        USDR_LL_LOG(dev, "XDEV", USDR_LOG_ERROR, "unsupported hwcfg_devid=%02x\n", hwcfg_devid);

        if (getenv("XSDR_FORCE")) {
            d->new_rev = true;
        } else {
            return -EINVAL;
        }
    }

    if (d->ssdr) {
        d->base.on_custom_signal = &xsdr_on_change_signal;
    }

    res = (d->new_rev) ? _xsdr_init_revx(d, hwcfg_devid) : _xsdr_init_revo(d);
    if (res)
        return res;

    return 0;
}

int xsdr_set_extref(xsdr_dev_t *d, bool ext, uint32_t freq)
{
    bool usb = strstr(lowlevel_get_devname(d->base.lmsstate.dev), "usb") != 0;
    uint8_t clk_cfg = (usb ? 1 : 0) | (ext ? 2 : 0);

    d->base.fref = (ext) ? freq : XSDR_INT_REFCLK;

    // TODO retrigger samplerate / TX / RX

    return dev_gpo_set(d->base.lmsstate.dev, IGPO_CLK_CFG, clk_cfg);
}

int xsdr_dtor(xsdr_dev_t *d)
{
    lldev_t dev = d->base.lmsstate.dev;
    int res = 0;

    if (d->base.lmsstate.dev) {
        res = (res) ? res : xsdr_rfic_streaming_down(d, RFIC_LMS7_RX | RFIC_LMS7_TX);
        res = (res) ? res : lms7002m_destroy(&d->base.lmsstate);
    }

    if (d->ssdr && d->lms8.dev) {
        // Turn off LMS8
        res = res ? res : dev_gpo_set(d->base.lmsstate.dev, IGPO_LMS8_CTRL, 0x81);
        res = res ? res : lms8001_core_enable(&d->lms8, 0, 0, 0);
        res = res ? res : lms8001_ch_enable(&d->lms8, 0);
        res = res ? res : dev_gpo_set(d->base.lmsstate.dev, IGPO_LMS8_CTRL, 0x80);
    }

    res = (res) ? res : dev_gpo_set(dev, IGPO_LMS_PWR, 0);
    res = (res) ? res : dev_gpo_set(dev, IGPO_LDOLMS_EN, 0);
    res = (res) ? res : dev_gpo_set(dev, IGPO_LED, 0);

    res = (res) ? res : _xsdr_mmcm_pd(d);

    // Set LMS8 power to 0.9V
    if (d->ssdr_pro) {
        res = res ? res : lp8758_vout_set(dev, d->base.lmsstate.subdev, I2C_BUS_LP8758_FPGA, 3, 900);
        res = res ? res : lp8758_vout_ctrl(dev, d->base.lmsstate.subdev, I2C_BUS_LP8758_FPGA, 3, 0, 1);
    } else if (d->ssdr) {
        res = res ? res : lp8758_vout_set(dev, d->base.lmsstate.subdev, I2C_BUS_LP8758_FPGA, 1, 900);
        res = res ? res : lp8758_vout_ctrl(dev, d->base.lmsstate.subdev, I2C_BUS_LP8758_FPGA, 1, 0, 1);
    }

    USDR_LL_LOG(dev, "XDEV", USDR_LOG_INFO, "destroyed\n");
    return res;
}

int xsdr_prepare(xsdr_dev_t *d, bool rxen, bool txen)
{
    lldev_t dev = d->base.lmsstate.dev;
    int res = 0;

    if (d->base.cgen_clk == 0) {
        const unsigned default_rate = 1000000;

        USDR_LL_LOG(dev, "XDEV", USDR_LOG_WARNING, "clock rate isn't set, defaulting to %d!\n", default_rate);
        res = xsdr_set_samplerate_ex(d,
                                     rxen ? default_rate : 0,
                                     txen ? default_rate : 0,
                                     0, 0, XSDR_SR_MAXCONVRATE | XSDR_SR_EXTENDED_CGEN);
    }

    res = (res) ? res : dev_gpo_set(dev, IGPO_LMS_PWR, IGPO_LMS_PWR_LDOEN | IGPO_LMS_PWR_NRESET |
                                    (rxen ? IGPO_LMS_PWR_RXEN : 0) |
                                    (txen ? IGPO_LMS_PWR_TXEN : 0));
    res = (res) ? res : dev_gpo_set(dev, IGPO_LED, 1);
    if (res) {
        return res;
    }

    // TODO: Properly set mask for A/B channels
    d->base.rx_run[0] = rxen;
    d->base.rx_run[1] = rxen;
    d->base.tx_run[0] = txen;
    d->base.tx_run[1] = txen;

    res = xsdr_rfic_streaming_up(d,
                                 (rxen ? RFIC_LMS7_RX : 0) | (txen ? RFIC_LMS7_TX : 0),
                                 LMS7_CH_AB, 0,
                                 LMS7_CH_AB, 0);


    res = res ? res : _xsdr_calibrate_lml(d);
    return res;
}


// Calculate power in dbfs
int xsdr_rfe_pwrdc_get(xsdr_dev_t *d, unsigned acc_norm, int prev_gen, unsigned chan_no, float corr, int *meas1000db)
{
    int32_t val[2];
    int gen, gen_n;
    int res = 0;

    do {
        res = res ? res : xsdr_phy_dc_estim_get(d, DC_ESTIM_GEN, &gen);
        if (res)
            return res;

        // USDR_LL_LOG(d->base.lmsstate.dev, "XDEV", USDR_LOG_INFO, "[]%d->%d %d %d\n", prev_gen, gen, val[0], val[1]);
        if (prev_gen == gen)
            return -EAGAIN;

        res = res ? res : xsdr_phy_dc_estim_get(d, chan_no ? DC_ESTIM_BI : DC_ESTIM_AI, &val[0]);
        res = res ? res : xsdr_phy_dc_estim_get(d, chan_no ? DC_ESTIM_BQ : DC_ESTIM_AQ, &val[1]);
        res = res ? res : xsdr_phy_dc_estim_get(d, DC_ESTIM_GEN, &gen_n);
        if (res)
            return res;


    } while (gen != gen_n);

    double fs_i = val[0];
    double fs_q = val[1];
    double i = (corr + (fs_i / acc_norm / 65536)) / 2048; // Static correction by +0.5 bits in FPGA
    double q = (corr + (fs_q / acc_norm / 65536)) / 2048; // Static correction by +0.5 bits in FPGA
    double pwr_d = i * i + q * q;

    USDR_LL_LOG(d->base.lmsstate.dev, "XDEV", USDR_LOG_INFO, "%d->%d %d %d => %.3f %.3f\n",
                prev_gen, gen, val[0], val[1], i * 2048, q * 2048);

    if (pwr_d <= 1e-18)
        pwr_d = 1e-18;

    *meas1000db = (1000 * 10 * log10(pwr_d));
    return 0;
}


// Calibration

int xsdrcal_set_nco_offset(void* param, int channel, int32_t freqoffset)
{
    xsdr_dev_t *d = (xsdr_dev_t *)param;
    int32_t dsp_reg;
    int res = 0;
    res = res ? res : lms7002m_mac_set(&d->base.lmsstate, channel == 0 ? LMS7_CH_A : LMS7_CH_B);
    res = res ? res : lms7002m_bb_translate(&d->base, false, freqoffset, &dsp_reg);
    res = res ? res : lms7002m_xxtsp_cmix(&d->base.lmsstate, LMS_RXTSP, dsp_reg);
    return res;
}

int xsdr_rxdccorr(xsdr_dev_t *d, uint64_t *ov)
{
    int out = 0, out2 = 0;
    int res = xsdrcal_do_meas_nco_avg(d, 0, 0, &out);
    res = xsdrcal_do_meas_nco_avg(d, 1, 0, &out2);

    *ov = out;
    return res;
}

int xsdrcal_do_meas_nco_avg(void* param, int channel, unsigned logduration, int* func)
{
    xsdr_dev_t *d = (xsdr_dev_t *)param;
    int res = 0;
    int meas1000db = 0;
    int accum = -180000, gen = 0;
    unsigned acc_idx = logduration + 1;
    if (acc_idx > 255)
        acc_idx = 255;
    float corr = 0.5;

    if (!func)
        return 0;

    // TODO: Fixups
    if (d->s_rx_dec == 8)
        corr = 0.5;

    res = res ? res : xsdr_phy_dc_estim_accum(d, acc_idx);

    for (unsigned c = 0; c <= d->meas_cnt; c++) {
        res = res ? res : xsdr_phy_dc_estim_start(d, false);
        res = res ? res : usleep(1);
        res = res ? res : xsdr_phy_dc_estim_start(d, true);
        res = res ? res : xsdr_phy_dc_estim_get(d, DC_ESTIM_GEN, &gen);
        if (res)
            return res;

        for (unsigned k = 0; k < 8000; k++) {
            res = xsdr_rfe_pwrdc_get(d, acc_idx, gen, channel, corr, &meas1000db);
            if (res != -EAGAIN) {
                accum = MAX(accum, meas1000db);
                break;
            }
            usleep(500);
        }
        USDR_LL_LOG(d->base.lmsstate.dev, "XDEV", USDR_LOG_INFO, "MEAS[%d]x%d = %.3f DEC=%d CORR=%.f\n", channel, acc_idx, meas1000db/1e3, d->s_rx_dec, corr);
    }

    *func = accum;
    return res;
}

int xsdrcal_set_tx_testsig(void* param, int channel, int32_t freqoffset, unsigned pwr)
{
    xsdr_dev_t *d = (xsdr_dev_t *)param;
    return lms7002m_set_tx_testsig(&d->base, channel, freqoffset, pwr);
}

int xsdrcal_set_corr_param(void* param, int channel, int corr_type, int value)
{
    xsdr_dev_t *d = (xsdr_dev_t *)param;
    return lms7002m_set_corr_param(&d->base, channel, corr_type, value);
}

// RX PGA gain, dB, for the RX IQ imbalance calibration. At 0 dB the loopback reading has something else than the RX
// image in it: the search ends on the same wrong correction every time and the image stays as it was (-35 dBc at
// 920 MHz on xSDR, read with an outside source). At 3, 6 and 12 dB it finds about the same correction, which takes
// the image to -44 dBc at 0 dB of PGA gain and -50 .. -56 dBc from 6 dB up (it moves a little with the PGA gain)
#define XSDR_RXIQIMB_PGA 6

static
int xsdrcal_init_calibrate(xsdr_dev_t *d, struct calibrate_ops* ops, unsigned channel)
{
    ops->adcrate = d->base.cgen_clk / d->base.rxcgen_div;
    ops->dacrate = d->base.cgen_clk / d->base.txcgen_div;
    ops->rxsamplerate = ops->adcrate / d->base.rxtsp_div / d->base.rx_dsp_decim;
    ops->txsamplerate = ops->dacrate / d->base.txtsp_div / d->base.tx_dsp_inter;

    ops->rxfrequency = d->base.rx_lo;
    ops->txfrequency = d->base.tx_lo;
    ops->channel = channel;
    ops->deflogdur = ops->rxsamplerate / 20e6;
    ops->defstop = -140000;
    ops->param = d;

    // Make very odd fraction not to fall harmonics into the same bins after nyquist
    ops->rxtxlo_frac = ((uint64_t)INT_MAX + 1) / 23.0187; //((uint64_t)INT_MAX + 1) / 9.0187;
    ops->rxiqimb_frac = ((uint64_t)INT_MAX + 1) / 5.1031;
    ops->txiqimb_frac = ((uint64_t)INT_MAX + 1) / 11.1076;
    ops->rxiqtmb_tx_off = -ops->rxsamplerate / 7;

    ops->coarse_mode = 0;

    ops->rxbw_factor = 2.33;
    ops->txbw_factor = 2.33;

    ops->txlo_iq_corr.max = 1023;
    ops->txlo_iq_corr.min = -1023;

    ops->tximb_iq_corr.max = 2047;
    ops->tximb_iq_corr.min = -2047;

    ops->tximb_ang_corr.max = 768; // 2047;
    ops->tximb_ang_corr.min = -768; // -2047;

    ops->rxlo_iq_corr.max = 63;
    ops->rxlo_iq_corr.min = -63;

    ops->rximb_iq_corr.max = 1023;//2047;
    ops->rximb_iq_corr.min = -1024; //-2047;

    ops->rximb_ang_corr.max = 127; //2047;
    ops->rximb_ang_corr.min = -128; //-2047;

    ops->set_nco_rx_offset = &xsdrcal_set_nco_offset;
    ops->set_corr_param = &xsdrcal_set_corr_param;
    ops->do_meas_nco_avg = &xsdrcal_do_meas_nco_avg;
    ops->set_tx_testsig = &xsdrcal_set_tx_testsig;

    return 0;
}


// What affect callibrated values
//                | RX_LO |
// LNA gain       |   x   |
// TIA gain       |   x   |
// PGA gain       |   x   |
// BBF filter     |   x   |
// DAC/ADC sampl  |   x   |

//                | TX_LO |
// TBB filter     |   x   |


static int _xsdr_path_lb(xsdr_dev_t *d, unsigned rx_rfic_lna, unsigned tx_rfic_band,
                        unsigned channel, bool to_rx)
{
    int res = 0;
    unsigned path;
    unsigned lb_loss = 0;

    if (to_rx) {
        switch (rx_rfic_lna) {
        case RFE_LNAL: path = XSDR_RX_L_TX_B2_LB; break;
        case RFE_LNAW: path = XSDR_RX_W_TX_B1_LB; break;
        case RFE_LNAH: path = XSDR_RX_H_TX_B1_LB; break;
        default: return -EINVAL;
        }
    } else {
        switch (tx_rfic_band) {
        case TRF_B2: path = XSDR_RX_L_TX_B2_LB; break;
        case TRF_B1: path = XSDR_RX_W_TX_B1_LB; break;
        default: return -EINVAL;
        }
    }

    res = res ? res : xsdr_rfic_fe_set_lna(d, channel == 0 ? LMS7_CH_A : LMS7_CH_B, path);
    res = res ? res : lms7002m_rfe_gain(&d->base.lmsstate, RFE_GAIN_RFB, lb_loss, NULL);

    return res;
}

// ---------------------------------------------------------------------------------------------------------------------
// RX A / B alignment
//
// After the chip is set up three things between the two RX channels are left to chance:
//  1. the two RXTSP come out of their logic reset in different clock cycles: whole ADC clock periods, seen on the
//     RXTSP test tone, no RF needed; put right by resetting both in one SPI write until their test tones are equal;
//  2. ADC B samples 0..3 CGEN periods away from ADC A, and each RXTSP picks the ADC data up in one of two TSP clock
//     cycles: seen only with a signal that is in both channels, re-rolled by an ADC power cycle / the logic reset;
//  3. each RX quadrature generator divides the LO by two and starts in either state: B - A is 0 or 180 degrees,
//     re-rolled by a power cycle of the generators. Nothing in the RXTSP changes or shows this one.
// The common signal for (2) and (3) is the chip's own: the TX send their DC test signal into the internal RF
// loopbacks. For the time both TX send; they share the LO, so the two RX get the same thing but for the state of
// the TX quadrature generators, which are like the RX ones. For the quadrature state TX A sends alone and RX B takes
// what leaks from the loopback of A into its own loopback input (about 20 dB less at 900 MHz, inside the chip: it
// is gone when the loopback amplifier of B is off), the only path from one TX to both RX. See _xsdr_rxal_measure().
// Everything is measured on raw LML captures in the FPGA. TX is powered for the time of the procedure with the main
// TX pad at its highest loss.
//
// Has to be done after everything that sets the streams up (sample rate, stream start, RX path) and is lost with
// the next such change. An RX LO retune keeps the time part; the quadrature state should be checked again.
enum {
    RXAL_WORDS = 64,
    RXAL_TSP_TRIES = 32,
    RXAL_TSP_PERIOD = 8,     // samples: the RXTSP test tone, clk / 8
    RXAL_TRIES = 48,
    RXAL_TXB_TRIES = 10,
    RXAL_DC = 0x5a00,        // I and Q of the TX test signal
    RXAL_AMP_TARGET = 700,   // 12 bit LSB
    RXAL_AMP_MIN = 25,
    RXAL_LEAK_MIN = 2,       // for the leakage tone, which gives a phase only
    RXAL_LEAK_SNR_MIN = 14,
    RXAL_SNR_MIN = 20,       // dB in the tone bin
    RXAL_TBB_BW = 80000000,  // TX filter for the test, as lms7002m_tbb_bandwidth() takes it
    RXAL_TIA_GAIN = -30,     // dB * 10 as lms7002m_rfe_gain() takes it (G_TIA_RFE 2)
    RXAL_PGA_START = 4,      // dB
};

// What _xsdr_rxal_measure() gives for the time when both ADC sample at the same moment, ns; the states are a CGEN
// period apart (1.56 ns at 80 MSPS). Measured on one xSDR at 80 MSPS against a tone split into both RX inputs:
// +0.25 +- 0.2 ns from 300 to 1700 MHz in the state in which that tone has the two channels nearest to each other.
// The two TX don't get the LO at the same time (it goes through TX A to TX B), which reads as time here
#define RXAL_TIME_TARGET_NS   (0.2)
// B - A of the leakage tone in the quadrature state that is called aligned, degrees; the other state is 180 away.
// Which of the two has the LO of both mixers in phase isn't known, and doesn't have to be the same at every
// frequency: the point is to end in the same state every time
#define RXAL_QUAD_REF_DEG     (0.0)

// Steps of the loopback amplifier gain, dB * 10 as lms7002m_rfe_gain() takes them (G_RXLOOPB_RFE 15, 8, 4 and 1)
static const int16_t s_rxal_loopb[] = { 0, -50, -110, -240 };

// What the test mode changes in a channel, as the calls that set it take it
struct rxal_saved {
    struct lms7002m_rfe_cfg rfe;
    struct lms7002m_trf_cfg trf;
    int tia;             // dB * 10
    int loopb;           // dB * 10
    unsigned pga;        // dB
    int8_t tbb_gain;
};

struct rxal_ctx {
    struct rxal_saved saved[2];
    lms7002m_rfe_path_t path;  // RX input of channel A
    bool tx_was_on;
    double rxrate;       // LML sample rate
    unsigned loopb;      // step in s_rxal_loopb, the same in both RX
    unsigned pga;        // PGA gain in dB, the same in both RX
    double leak_db;      // B to A level with TX A alone, dB
    bool two_states;     // both states of the TX B generator were seen in the last measurement
    bool dc_stale;       // lms7002_dev.rx_dc_stale before the test
};

struct rxal_tone {
    double ph;           // B against A, degrees
    double re, im;       // B over A
    double amp[2];       // LSB
    double snr;          // of the weaker channel, dB in the tone bin
    int peak;            // largest sample
    int sign;            // which of +num / -num the tone was found at
};

// s[0..3] = AI, AQ, BI, BQ in time order
static int _xsdr_rxal_capture(xsdr_dev_t *d, unsigned words, int16_t s[4][RXAL_WORDS])
{
    uint32_t ca[RXAL_WORDS], cb[RXAL_WORDS];
    int res = 0;
    res = res ? res : xsdr_phy_capture_start(d, 1);
    res = res ? res : usleep(10);
    res = res ? res : xsdr_phy_capture_start(d, 0);
    res = res ? res : xsdr_phy_capture_get(d, 0, words, ca);
    res = res ? res : xsdr_phy_capture_get(d, 1, words, cb);
    if (res)
        return res;

    // The buffer is read newest first
    for (unsigned i = 0; i < words; i++) {
        unsigned j = words - 1 - i;
        s[0][i] = (int16_t)((ca[j] & 0xfff) << 4) >> 4;
        s[1][i] = (int16_t)(((ca[j] >> 12) & 0xfff) << 4) >> 4;
        s[2][i] = (int16_t)((cb[j] & 0xfff) << 4) >> 4;
        s[3][i] = (int16_t)(((cb[j] >> 12) & 0xfff) << 4) >> 4;
    }
    return 0;
}

// Tone at +num / den or -num / den cycles per sample, whichever is there; den divides RXAL_WORDS
static int _xsdr_rxal_tone(xsdr_dev_t *d, unsigned num, unsigned den, unsigned ncap, struct rxal_tone *t)
{
    int16_t s[4][RXAL_WORDS];
    double x[2][2] = {{0, 0}, {0, 0}}, pw[2][2] = {{0, 0}, {0, 0}}, nz[2][2] = {{0, 0}, {0, 0}};
    const unsigned words = RXAL_WORDS;
    int res;

    t->peak = 0;
    for (unsigned c = 0; c < ncap; c++) {
        res = _xsdr_rxal_capture(d, words, s);
        if (res)
            return res;

        for (unsigned sg = 0; sg < 2; sg++) {
            double cr[2], ci[2];
            for (unsigned ch = 0; ch < 2; ch++) {
                double ar = 0, ai = 0, dr = 0, di = 0, p = 0;
                for (unsigned n = 0; n < words; n++) {
                    double ang = (sg ? 2 : -2) * M_PI * num * n / den;
                    double vi = s[2 * ch][n], vq = s[2 * ch + 1][n];
                    ar += vi * cos(ang) - vq * sin(ang);
                    ai += vi * sin(ang) + vq * cos(ang);
                    dr += vi;
                    di += vq;
                    p += vi * vi + vq * vq;
                    if (abs(s[2 * ch][n]) > t->peak)
                        t->peak = abs(s[2 * ch][n]);
                    if (abs(s[2 * ch + 1][n]) > t->peak)
                        t->peak = abs(s[2 * ch + 1][n]);
                }
                cr[ch] = ar / words;
                ci[ch] = ai / words;
                double tone = cr[ch] * cr[ch] + ci[ch] * ci[ch];
                double rest = p / words - tone - (dr * dr + di * di) / words / words;
                pw[sg][ch] += tone;
                nz[sg][ch] += (rest > 1e-3) ? rest : 1e-3;
            }
            x[sg][0] += cr[1] * cr[0] + ci[1] * ci[0];
            x[sg][1] += ci[1] * cr[0] - cr[1] * ci[0];
        }
    }

    unsigned sg = (pw[1][0] > pw[0][0]) ? 1 : 0;
    double snr_a = pw[sg][0] / nz[sg][0] * words, snr_b = pw[sg][1] / nz[sg][1] * words;
    t->sign = sg ? -1 : 1;
    t->ph = atan2(x[sg][1], x[sg][0]) * 180 / M_PI;
    t->re = x[sg][0] / ((pw[sg][0] > 1e-9) ? pw[sg][0] : 1e-9);
    t->im = x[sg][1] / ((pw[sg][0] > 1e-9) ? pw[sg][0] : 1e-9);
    t->amp[0] = sqrt(pw[sg][0] / ncap);
    t->amp[1] = sqrt(pw[sg][1] / ncap);
    t->snr = 10 * log10((snr_a < snr_b) ? snr_a : snr_b);
    return 0;
}

static double _rxal_wrap(double deg)
{
    deg = fmod(deg + 180, 360);
    return (deg < 0) ? deg + 180 : deg - 180;
}

// Both RXTSP on their NCO test tone: the two channels must give the same samples; with reset = true the logic of both
// RXTSP is reset (in one SPI write) until they do. *alive is false when there's no test tone to compare: it is at
// the ADC rate / 8, which the RXTSP filters cut at decimations above 2
static int _xsdr_rxal_tsp(xsdr_dev_t *d, bool reset, unsigned *tries, bool *equal, bool *alive)
{
    lms7002m_state_t *m = &d->base.lmsstate;
    int16_t s[4][RXAL_WORDS];
    int res = 0;
    const unsigned words = 32;

    *equal = false;
    *alive = false;
    *tries = 0;
    res = res ? res : lms7002m_mac_set(m, LMS7_CH_AB);
    // Everything in the RXTSP bypassed: the DC, gain and phase correctors have their own state or settings in each
    // channel and make the outputs differ for the same input
    res = res ? res : lms7002m_xxtsp_bypass(m, LMS_RXTSP, true);
    // The test tone at clk / 8, -6 dB, in both RXTSP with the same SPI write
    res = res ? res : lms7002m_xxtsp_gen(m, LMS_RXTSP, XXTSP_TONE, 1, 1);

    for (unsigned n = 0; !res && n < RXAL_TSP_TRIES && !*equal; n++) {
        if (reset) {
            // Logic reset of both RXTSP, also in one write
            res = res ? res : lms7002m_limelight_l_reset(m, true, false);
            *tries = n + 1;
        }
        res = res ? res : usleep(1000);
        res = res ? res : _xsdr_rxal_capture(d, words, s);
        if (res)
            break;

        // Without the reset the generators aren't comparable in time: every start of the pair, even by one write
        // for both, lands them about a sample apart at random, more so the longer they were stopped (the write
        // crosses into the two TSP clocks). The RXTSP data path doesn't move with it (the RX time offset reading
        // tells a slip of the pair). So a check takes B equal to A at any shift within the tone period
        bool same = false;
        *alive = false;
        for (unsigned i = 0; i < words; i++)
            *alive = *alive || (abs(s[0][i] - s[0][0]) > 16);
        for (unsigned k = 0; k < (reset ? 1 : RXAL_TSP_PERIOD) && !same; k++) {
            same = true;
            for (unsigned i = 0; i + k < words; i++)
                same = same && (s[0][i + k] == s[2][i]) && (s[1][i + k] == s[3][i]);
        }
        *equal = same && *alive;
        if (!reset || !*alive)
            break;
    }

    // Back to the ADC in one write for both: the test generators stop when they aren't selected, and keep what they
    // have. Stopped one after the other they'd differ the next time, with nothing wrong in the RXTSP
    res = res ? res : lms7002m_xxtsp_gen(m, LMS_RXTSP, XXTSP_NORMAL, 0, 0);
    res = res ? res : lms7002m_xxtsp_bypass(m, LMS_RXTSP, false);
    return res;
}

static int _xsdr_rxal_save(xsdr_dev_t *d, struct rxal_ctx *c)
{
    lms7002m_state_t *m = &d->base.lmsstate;
    int res = 0;

    for (unsigned ch = 0; ch < 2; ch++) {
        struct rxal_saved *sv = &c->saved[ch];
        res = res ? res : lms7002m_mac_set(m, ch == 0 ? LMS7_CH_A : LMS7_CH_B);
        res = res ? res : lms7002m_rfe_gain_get(m, RFE_GAIN_TIA, &sv->tia);
        res = res ? res : lms7002m_rfe_gain_get(m, RFE_GAIN_RFB, &sv->loopb);
        sv->rfe = m->rfe[ch];
        sv->trf = m->trf[ch];
        sv->pga = m->rbb[ch].pga;
        sv->tbb_gain = m->reg_tbb_gc_corr[ch];
    }
    c->dc_stale = d->base.rx_dc_stale;
    return res;
}

// Everything _xsdr_rxal_loopback() and the measurement set goes back with the calls the driver sets it with.
// TX comes back taking its samples from LML: a TX test signal that was on has to be turned on again
static int _xsdr_rxal_restore(xsdr_dev_t *d, struct rxal_ctx *c)
{
    lms7002m_state_t *m = &d->base.lmsstate;
    int res = 0;

    res = res ? res : lms7002m_mac_set(m, LMS7_CH_AB);
    // A TX that the test turned off (and a failure left off) stays off until it is turned on
    res = res ? res : lms7002m_tx_analog_en(m, true);
    res = res ? res : lms7002m_xxtsp_gen(m, LMS_TXTSP, XXTSP_NORMAL, 0, 0);
    res = res ? res : lms7002m_xxtsp_bypass(m, LMS_TXTSP, false);
    res = res ? res : lms7002m_xxtsp_bypass(m, LMS_RXTSP, false);

    for (unsigned ch = 0; ch < 2; ch++) {
        const struct rxal_saved *sv = &c->saved[ch];
        res = res ? res : lms7002m_mac_set(m, ch == 0 ? LMS7_CH_A : LMS7_CH_B);

        res = res ? res : lms7002m_tbb_gain(m, sv->tbb_gain);
        // Writes the pad losses from the state, which the test left alone
        res = res ? res : lms7002m_trf_path(m, (lms7002m_trf_path_t)sv->trf.path,
                                            !sv->trf.en ? TRF_MODE_DISABLE : sv->trf.lb ? TRF_MODE_LOOPBACK : TRF_MODE_NORMAL);

        res = res ? res : lms7002m_rfe_path(m, (lms7002m_rfe_path_t)sv->rfe.path,
                                            !sv->rfe.en ? RFE_MODE_DISABLE : sv->rfe.lbiso ? RFE_MODE_LOOPBACKRF_ISOLATED :
                                            sv->rfe.lb ? RFE_MODE_LOOPBACKRF : RFE_MODE_NORMAL);
        res = res ? res : lms7002m_rfe_gain(m, RFE_GAIN_TIA, sv->tia, NULL);
        res = res ? res : lms7002m_rfe_gain(m, RFE_GAIN_RFB, sv->loopb, NULL);
        res = res ? res : lms7002m_rbb_pga(m, 10 * (int)sv->pga);
    }

    // The filters of both sides, and the RX PGA input with them
    res = res ? res : lms7002m_update_bandwidth(&d->base, true, d->s_tx_int ? d->s_txrate / d->s_tx_int : 0, true);
    res = res ? res : lms7002m_update_bandwidth(&d->base, false, d->s_rx_dec ? d->s_rxrate / d->s_rx_dec : 0, true);
    res = res ? res : lms7002m_mac_set(m, LMS7_CH_AB);
    // The TIA bias is back where the RX DC calibration found it
    d->base.rx_dc_stale = c->dc_stale;
    return res;
}

// loopb is a step of s_rxal_loopb, pga is in dB
static int _xsdr_rxal_gain(xsdr_dev_t *d, struct rxal_ctx *c, unsigned loopb, unsigned pga)
{
    lms7002m_state_t *m = &d->base.lmsstate;
    int res = 0;
    c->loopb = loopb;
    c->pga = pga;
    res = res ? res : lms7002m_mac_set(m, LMS7_CH_AB);
    res = res ? res : lms7002m_rfe_gain(m, RFE_GAIN_RFB, s_rxal_loopb[loopb], NULL);
    res = res ? res : lms7002m_rbb_pga(m, 10 * (int)pga);
    return res;
}

// TX B sending or off; TX A sends all the time
static int _xsdr_rxal_txb(xsdr_dev_t *d, bool on)
{
    lms7002m_state_t *m = &d->base.lmsstate;
    int res = 0;
    res = res ? res : lms7002m_mac_set(m, LMS7_CH_B);
    res = res ? res : lms7002m_tx_analog_en(m, on);
    res = res ? res : usleep(2000);
    return res;
}

// Both TX send the DC test signal into their RF loopbacks, both RX take their loopback input, the same gains in both
static int _xsdr_rxal_loopback(xsdr_dev_t *d, struct rxal_ctx *c)
{
    lms7002m_state_t *m = &d->base.lmsstate;
    int res = 0;

    res = res ? res : lms7002m_mac_set(m, LMS7_CH_AB);
    // TRF: the band of the RX input, loopback output on; then the loopback output and the main stage of the pad at
    // their highest loss, the linearising stage at none. The LO of TX B comes through TX A.
    // This comes before the test signal: that goes out of the TX port as well, and shouldn't at the gain that is set.
    // The pad losses are written past the state (the one kept there is what lms7002m_trf_path() puts back)
    res = res ? res : lms7002m_trf_path(m, lms7002m_trf_from_rfe_path(c->path), TRF_MODE_LOOPBACK);
    res = res ? res : lms7002m_trf_pad_raw(m, 3, 0, 31);
    // TXTSP: everything bypassed, DC test signal loaded into I and Q
    res = res ? res : lms7002m_xxtsp_bypass(m, LMS_TXTSP, true);
    res = res ? res : lms7002m_xxtsp_gen(m, LMS_TXTSP, XXTSP_DC, RXAL_DC, RXAL_DC);
    // TBB: the high band filter at its widest and no gain correction, so that the result doesn't depend on the
    // bandwidth and the gain that are set (the tones are at fs / 16 and the filters of the channels differ)
    res = res ? res : lms7002m_tbb_gain(m, 0);
    res = res ? res : lms7002m_tbb_bandwidth(&d->base, RXAL_TBB_BW, false);

    // RFE: LNA off and its inputs shorted, loopback amplifier on at its default bias (without the bias, as it is
    // outside the loopback modes, a few LSB get through); RBB: PGA straight from the TIA
    res = res ? res : lms7002m_rfe_path(m, c->path, RFE_MODE_LOOPBACKRF_ISOLATED);
    // The TIA with the feedback the chip has after reset, whatever the RX filter of the channels is set to: the
    // time target above was found with that one (the filter setting comes back with the bandwidth at the end)
    const struct lms7002m_tia_comp tia_reset = LMS7002M_TIA_COMP_RESET;
    res = res ? res : lms7002m_rfe_tia_comp(m, RXAL_TIA_GAIN, tia_reset);
    res = res ? res : lms7002m_rfe_tia_bias(m, LMS7002M_ICT_TIAMAIN_RESET);
    res = res ? res : lms7002m_rfe_gain(m, RFE_GAIN_TIA, RXAL_TIA_GAIN, NULL);
    res = res ? res : lms7002m_rbb_path(m, RBB_BYP, RBB_MODE_NORMAL);
    // RXTSP: everything bypassed
    res = res ? res : lms7002m_xxtsp_bypass(m, LMS_RXTSP, true);
    // The gain is taken in the loopback amplifier (before the mixer) and the PGA kept low, where it is wide
    res = res ? res : _xsdr_rxal_gain(d, c, 0, RXAL_PGA_START);
    return res;
}

// Gain for a level away from the noise and from the ADC limits, both TX sending
static int _xsdr_rxal_level(xsdr_dev_t *d, struct rxal_ctx *c, struct rxal_tone *t)
{
    int res = 0;
    for (unsigned it = 0; it < 8; it++) {
        res = res ? res : usleep(2000);
        res = res ? res : _xsdr_rxal_tone(d, 1, 16, 1, t);
        if (res)
            return res;

        const double a = (t->amp[0] > t->amp[1]) ? t->amp[0] : t->amp[1];
        const int delta = (t->peak >= 2000) ? -8 : (int)lround(20 * log10(RXAL_AMP_TARGET / ((a > 1) ? a : 1)));
        int pga = (int)c->pga + delta;
        unsigned loopb = c->loopb;
        if (pga < 0 && loopb + 1 < SIZEOF_ARRAY(s_rxal_loopb)) {
            loopb++;
            pga = 6;
        } else {
            pga = (pga < 0) ? 0 : (pga > 31) ? 31 : pga;
            if (abs(delta) <= 2 || pga == (int)c->pga)
                break;
        }
        res = res ? res : _xsdr_rxal_gain(d, c, loopb, pga);
    }
    return res;
}

// B over A at one TX LO frequency: with TX A alone (the leakage into RX B), and with both TX sending, the leakage
// taken out, in both states of the TX B quadrature generator against the TX A one.
// dir[] is the mean direction of the two states (one of them turned by 180 degrees), not normalised
static int _xsdr_rxal_point(xsdr_dev_t *d, struct rxal_ctx *c, unsigned den, struct rxal_tone *both, struct rxal_tone *leak,
                            double dir[2], bool *two_states)
{
    struct rxal_tone t2;
    double d1[2], d2[2];
    int res = 0;

    res = res ? res : _xsdr_rxal_txb(d, false);
    res = res ? res : _xsdr_rxal_tone(d, 1, den, 3, leak);
    res = res ? res : _xsdr_rxal_txb(d, true);
    res = res ? res : _xsdr_rxal_tone(d, 1, den, 1, both);
    if (res)
        return res;

    d1[0] = both->re - leak->re;
    d1[1] = both->im - leak->im;
    const double n1 = sqrt(d1[0] * d1[0] + d1[1] * d1[1]) + 1e-12;
    dir[0] = d1[0] / n1;
    dir[1] = d1[1] / n1;
    *two_states = false;

    for (unsigned n = 0; n < RXAL_TXB_TRIES; n++) {
        // The quadrature generator of TX B comes back in either state
        res = res ? res : lms7002m_mac_set(&d->base.lmsstate, LMS7_CH_B);
        res = res ? res : lms7002m_trf_lobuf_restart(&d->base.lmsstate);
        res = res ? res : usleep(2000);
        res = res ? res : _xsdr_rxal_tone(d, 1, den, 1, &t2);
        if (res)
            return res;

        d2[0] = t2.re - leak->re;
        d2[1] = t2.im - leak->im;
        if (t2.sign == both->sign && d1[0] * d2[0] + d1[1] * d2[1] < 0) {
            const double n2 = sqrt(d2[0] * d2[0] + d2[1] * d2[1]) + 1e-12;
            dir[0] -= d2[0] / n2;
            dir[1] -= d2[1] / n2;
            *two_states = true;
            break;
        }
    }
    return 0;
}

// B over A is taken with the TX LO at fs/16 above and at fs/16 below the RX LO.
//
// With TX A alone RX B has only what leaks from the loopback of A. That is the one signal that is the same in both RX
// whatever the TX quadrature generators do, so the mean of its two phases tells the RX quadrature state. It is no good
// for the time: the leakage isn't a plain delay, its phase goes up and down with the frequency, worth a few ns.
//
// With both TX sending each RX has its own loopback, and the two differ only by what is to be measured, but for:
//  - the leakage, which is in RX B as well, 20..30 dB down: known from the reading with TX A alone and taken out;
//  - the TX B quadrature generator, which is in either state against the TX A one, like the RX ones. That is 0 or
//    180 degrees, free to change when the SXT is tuned: the phases are compared modulo 180, good for +-2 samples.
//    The state also moves the time reading by +-0.25 ns (seen at 920 MHz; TX A gets into TX B, it seems), the two
//    states to opposite sides: TX B is taken in both and the mean is used.
static int _xsdr_rxal_measure(xsdr_dev_t *d, struct rxal_ctx *c, double *tau_ns, double *quad_deg, bool *quad_valid,
                              struct rxal_tone *t)
{
    struct rxal_tone both[2], leak[2];
    double dir[2][2];
    bool two[2];
    int res = 0;
    const unsigned den = 16;
    const unsigned df = (unsigned)lround(c->rxrate / den);

    res = res ? res : lms7002m_sxx_tune(&d->base.lmsstate, SXX_TX, d->base.fref, d->base.rx_lo + df, false);
    res = res ? res : _xsdr_rxal_point(d, c, den, &both[0], &leak[0], dir[0], &two[0]);
    res = res ? res : lms7002m_sxx_tune(&d->base.lmsstate, SXX_TX, d->base.fref, d->base.rx_lo - df, false);
    res = res ? res : _xsdr_rxal_point(d, c, den, &both[1], &leak[1], dir[1], &two[1]);
    if (res)
        return res;

    *t = (both[0].snr < both[1].snr) ? both[0] : both[1];
    *tau_ns = 0;
    *quad_deg = 0;
    *quad_valid = false;
    c->two_states = two[0] && two[1];
    if (both[0].sign == both[1].sign || leak[0].sign != both[0].sign || leak[1].sign != both[1].sign) {
        // The tone didn't follow the TX LO: it isn't the test signal
        t->snr = -100;
        return 0;
    }

    const unsigned up = (both[0].sign > 0) ? 0 : 1, down = 1 - up;
    const double ph_up = atan2(dir[up][1], dir[up][0]) * 180 / M_PI;
    const double ph_down = atan2(dir[down][1], dir[down][0]) * 180 / M_PI;
    *tau_ns = _rxal_wrap(2 * (ph_up - ph_down)) / 2 / 360 / (2.0 * df) * 1e9;

    const double lk = (leak[0].amp[1] < leak[1].amp[1]) ? leak[0].amp[1] : leak[1].amp[1];
    c->leak_db = 20 * log10(((lk > 0.01) ? lk : 0.01) / ((leak[0].amp[0] > 1) ? leak[0].amp[0] : 1));
    *quad_valid = (lk >= RXAL_LEAK_MIN) && (leak[0].snr >= RXAL_LEAK_SNR_MIN) && (leak[1].snr >= RXAL_LEAK_SNR_MIN);
    *quad_deg = _rxal_wrap(leak[down].ph + _rxal_wrap(leak[up].ph - leak[down].ph) / 2);
    return 0;
}

// Both generators in one SPI write with the LO held meanwhile, or the one of B alone: either ends in either state
static int _xsdr_rxal_qgen_reset(xsdr_dev_t *d, bool only_b)
{
    lms7002m_state_t *m = &d->base.lmsstate;
    int res = 0;

    res = res ? res : lms7002m_mac_set(m, only_b ? LMS7_CH_B : LMS7_CH_AB);
    res = res ? res : lms7002m_rfe_qgen_restart(m);
    res = res ? res : usleep(2000);
    return res;
}

int xsdr_rx_align(xsdr_dev_t *d, unsigned param)
{
    lldev_t dev = d->base.lmsstate.dev;
    lms7002m_state_t *lms = &d->base.lmsstate;
    struct rxal_ctx c;
    struct rxal_tone t;
    const bool check_only = (param & XSDR_RXALIGN_CHECK) == XSDR_RXALIGN_CHECK;
    const bool do_tsp = !(param & XSDR_RXALIGN_NO_TSP), do_time = !(param & XSDR_RXALIGN_NO_TIME), do_quad = !(param & XSDR_RXALIGN_NO_QUAD);
    unsigned tsp_tries = 0, tsp_total = 0, meas = 0, adc_cycles = 0, qgen_resets = 0;
    bool tsp_equal = false, tsp_alive = false, time_ok = false, quad_ok = false, quad_valid = false;
    double tau = 0, quad = 0, tau_first = 0, quad_first = 0;
    int res = 0, res2;

    if (!d->base.rx_run[0] || !d->base.rx_run[1] || d->siso_sdr_active_rx || d->base.rx_lo == 0 || d->base.cgen_clk == 0 ||
        d->base.rxcgen_div == 0 || d->base.rxtsp_div == 0) {
        USDR_LL_LOG(dev, "XDEV", USDR_LOG_WARNING, "RX A/B alignment needs both RX channels running and the RX LO set\n");
        return -EINVAL;
    }

    // The RX input both channels are on: there's no internal loopback into the LNAH input
    c.path = (lms7002m_rfe_path_t)lms->rfe[0].path;
    const bool lb_path = (c.path == RFE_LNAL || c.path == RFE_LNAW) && (lms->rfe[1].path == lms->rfe[0].path);
    if ((do_time || do_quad) && !lb_path) {
        if (c.path == RFE_LNAH && lms->rfe[1].path == RFE_LNAH) {
            USDR_LL_LOG(dev, "XDEV", USDR_LOG_WARNING, "RX A/B alignment: the RX path is LNAH, which has no internal loopback; only the RXTSP pair is aligned. Use the LNAW path\n");
        } else {
            USDR_LL_LOG(dev, "XDEV", USDR_LOG_WARNING, "RX A/B alignment: RX A and RX B aren't on the same input (%d and %d); only the RXTSP pair is aligned\n",
                        lms->rfe[0].path, lms->rfe[1].path);
        }
    }

    c.tx_was_on = d->base.tx_run[0] || d->base.tx_run[1];
    // TX gives the test signal. Turning it on sets RX up again as well, which moves the RXTSP pair: not for a check
    const bool rf = (do_time || do_quad) && lb_path && (c.tx_was_on || !check_only);
    const bool tx_temp = rf && !c.tx_was_on;
    if (tx_temp) {
        res = res ? res : xsdr_prepare(d, true, true);
        res = res ? res : usleep(75000);
        if (res) {
            USDR_LL_LOG(dev, "XDEV", USDR_LOG_WARNING, "RX A/B alignment: TX can't be turned on for the test signal (%d)\n", res);
            return res;
        }
    } else if ((do_time || do_quad) && !rf && lb_path) {
        USDR_LL_LOG(dev, "XDEV", USDR_LOG_WARNING, "RX A/B alignment: TX isn't running, only the RXTSP pair is checked\n");
    }

    // The LML calibration ends with a TSP self test, which is what the RXTSP sends until it is over
    res = xsdr_tsp_bist_wait(d);
    if (res)
        return res;

    c.rxrate = (double)d->base.cgen_clk / d->base.rxcgen_div / d->base.rxtsp_div;
    const double tcg = 1e9 / d->base.cgen_clk;

    // What the test mode changes in the chip, to put it back at the end
    res = _xsdr_rxal_save(d, &c);
    if (res)
        return res;

    c.leak_db = 0;
    c.two_states = false;

    if (do_tsp) {
        res = res ? res : _xsdr_rxal_tsp(d, !check_only, &tsp_tries, &tsp_equal, &tsp_alive);
        tsp_total = tsp_tries;
    }

    if (rf) {
        res = res ? res : lms7002m_sxx_tune(&d->base.lmsstate, SXX_TX, d->base.fref, d->base.rx_lo + (unsigned)lround(c.rxrate / 16), false);
        res = res ? res : _xsdr_rxal_loopback(d, &c);
        res = res ? res : _xsdr_rxal_level(d, &c, &t);

        for (unsigned n = 0; !res && n < RXAL_TRIES; n++) {
            bool qv;
            res = _xsdr_rxal_measure(d, &c, &tau, &quad, &qv, &t);
            if (res)
                break;
            if (t.snr < RXAL_SNR_MIN || t.amp[0] < RXAL_AMP_MIN || t.amp[1] < RXAL_AMP_MIN) {
                USDR_LL_LOG(dev, "XDEV", USDR_LOG_WARNING, "RX A/B alignment: no test tone through the loopback (A %.0f, B %.0f LSB, SNR %.0f dB)\n",
                            t.amp[0], t.amp[1], t.snr);
                break;
            }

            const long m = lround((tau - RXAL_TIME_TARGET_NS) / tcg);
            if (meas == 0) {
                tau_first = tau;
                quad_first = quad;
            }
            meas = n + 1;
            quad_valid = qv;
            time_ok = (m == 0);
            quad_ok = qv && fabs(_rxal_wrap(quad - RXAL_QUAD_REF_DEG)) <= 90;
            USDR_LL_LOG(dev, "XDEV", USDR_LOG_DEBUG, "RX A/B alignment: time %+.2f ns%s, %+ld CGEN periods off; leakage B-A %+.1f deg at %.0f dB (A %.0f, B %.0f LSB, SNR %.0f dB, loopback gain step %u, PGA %u dB)\n",
                        tau, c.two_states ? "" : " (one TX B state only)", m, quad, c.leak_db, t.amp[0], t.amp[1], t.snr, c.loopb, c.pga);
            if (check_only || ((time_ok || !do_time) && (quad_ok || !do_quad || !qv)))
                break;

            if (do_time && !time_ok) {
                if (m % (long)d->base.rxcgen_div) {
                    // ADC B off and on: its clock comes up in another of the CGEN periods
                    res = res ? res : lms7002m_afe_rx_restart(lms, false, true);
                    res = res ? res : usleep(5000);
                    adc_cycles++;
                }
                // Another TSP clock cycle for the ADC data, with the RXTSP pair kept equal
                res = res ? res : _xsdr_rxal_tsp(d, true, &tsp_tries, &tsp_equal, &tsp_alive);
                tsp_total += tsp_tries;
            }
            if (do_quad && qv && !quad_ok) {
                res = res ? res : _xsdr_rxal_qgen_reset(d, (qgen_resets & 1) != 0);
                qgen_resets++;
            }
        }

        res2 = _xsdr_rxal_restore(d, &c);
        res = res ? res : res2;
        if (c.tx_was_on && d->base.tx_lo) {
            res2 = lms7002m_sxx_tune(&d->base.lmsstate, SXX_TX, d->base.fref, d->base.tx_lo, false);
        } else {
            res2 = lms7002m_sxx_disable(&d->base.lmsstate, SXX_TX);
        }
        res = res ? res : res2;
    }

    if (tx_temp) {
        // TX off again: its RF part and its supply only. The DAC stays on, the FPGA takes its LML clock from the TX
        // side since TX was set up and loses it with the DAC. Setting RX up alone again isn't a way out: that resets
        // the RXTSP pair, and the LML calibration can leave channel B a whole sample away from A in the FPGA
        res2 = lms7002m_mac_set(&d->base.lmsstate, LMS7_CH_AB);
        res2 = res2 ? res2 : lms7002m_trf_path(&d->base.lmsstate, TRF_MUTE, TRF_MODE_DISABLE);
        res2 = res2 ? res2 : dev_gpo_set(dev, IGPO_LMS_PWR, IGPO_LMS_PWR_LDOEN | IGPO_LMS_PWR_NRESET | IGPO_LMS_PWR_RXEN);
        d->base.tx_run[0] = false;
        d->base.tx_run[1] = false;
        res = res ? res : res2;
    }
    res2 = lms7002m_mac_set(&d->base.lmsstate, LMS7_CH_AB);
    res = res ? res : res2;
    if (res) {
        USDR_LL_LOG(dev, "XDEV", USDR_LOG_WARNING, "RX A/B alignment failed: %d\n", res);
        return res;
    }

    d->rxal_tsp_equal = tsp_equal;
    d->rxal_meas = (meas > 0);
    d->rxal_time_ok = time_ok;
    d->rxal_quad_ok = quad_ok;
    d->rxal_quad_valid = quad_valid;
    d->rxal_tau_ps = (int)lround(tau * 1000);
    d->rxal_quad_deg = (int)lround(quad);

    if (do_tsp && !tsp_alive) {
        USDR_LL_LOG(dev, "XDEV", USDR_LOG_WARNING, "RX A/B alignment: no RXTSP test tone at decimation %u, the RXTSP pair isn't checked\n", d->base.rxtsp_div);
    }
    if (meas) {
        const double margin = 90 - fabs(_rxal_wrap(quad - RXAL_QUAD_REF_DEG));
        USDR_LL_LOG(dev, "XDEV", USDR_LOG_INFO, "RX A/B alignment%s: RXTSP pair %s; time offset %+.2f ns %s (was %+.2f); quadrature B-A %+.0f deg %s (was %+.0f), leakage %.0f dB; %u measurements, %u RXTSP resets, %u ADC power cycles, %u generator resets\n",
                    check_only ? " check" : "",
                    !do_tsp || !tsp_alive ? "not checked" : !tsp_equal ? "NOT EQUAL" : check_only ? "same tone" : "equal",
                    tau, time_ok ? "ok" : "NOT ALIGNED", tau_first,
                    quad, !quad_valid ? "NOT TOLD" : quad_ok ? "ok" : "NOT ALIGNED", quad_first, c.leak_db,
                    meas, tsp_total, adc_cycles, qgen_resets);
        if (!c.two_states) {
            USDR_LL_LOG(dev, "XDEV", USDR_LOG_NOTE, "RX A/B alignment: one state of the TX B quadrature generator only was seen, the time reading can be 0.25 ns off\n");
        }
        if (!quad_valid) {
            USDR_LL_LOG(dev, "XDEV", USDR_LOG_WARNING, "RX A/B alignment: too little of TX A leaks into RX B at this frequency (%.0f dB) to tell the quadrature state\n", c.leak_db);
        } else if (quad_ok && margin < 20) {
            USDR_LL_LOG(dev, "XDEV", USDR_LOG_WARNING, "RX A/B alignment: the quadrature state is told apart with %.0f deg of margin only, the other state can be picked next time\n", margin);
        }
    } else {
        USDR_LL_LOG(dev, "XDEV", USDR_LOG_INFO, "RX A/B alignment%s: RXTSP pair %s (%u resets); time offset and quadrature not measured\n",
                    check_only ? " check" : "", !do_tsp || !tsp_alive ? "not checked" : !tsp_equal ? "NOT EQUAL" : check_only ? "same tone" : "equal", tsp_total);
    }

    if (check_only)
        return 0;
    return ((do_tsp && tsp_alive && !tsp_equal) || (rf && !meas) || (meas && do_time && !time_ok) || (meas && do_quad && !quad_ok)) ? -EIO : 0;
}

// ---------------------------------------------------------------------------------------------------------------------
// TX A / B alignment
//
// Measured on xSDR with TX A and TX B into one RX input through a splitter (one RX for both, 80 MSPS): between the two
// TX at random are
//  - the quadrature generator of TX B against the one of TX A: 0 or 180 degrees, new at every open, TX retune and
//    restart of the TX LO buffer of B (lms7002m_trf_lobuf_restart());
//  - the time, in CGEN periods (1.56 ns at 80 MSPS): new at every open, now and then a whole TXTSP sample off (25 ns
//    at 40 MS/s). A TXTSP reset of both (_xsdr_txtsp_realign()) gives one of two neighbouring periods only, the same
//    two whatever the TSP clock delays are, and at 920 MHz not the one nearest to zero; a power cycle of DAC B gives
//    one within about a TXTSP sample either way of where TX B is, that is what is used here, with the TX sample check
//    after it. When TX B is more than 3/4 of a sample off, the TXTSP reset of both brings it back first.
// It is read through the RF loopbacks, TX A into RX A and TX B into RX B, with the RX A / B alignment done before:
// what RX and the loopbacks add is then the same every time. The tone comes from the FPGA pattern generator, the same
// samples into both TX. One capture with TX A alone, one with TX B alone and one with both take out what leaks from
// one loopback into the other RX: with R = RX B over RX A with both sending, LA = RX B over RX A with A alone and
// LB = RX A over RX B with B alone, TX B over TX A is x = (R - LA) / (1 - R * LB). The tone is at +-c / 64 of LML, one
// at a time (its own TX image falls on the other): the time from how x turns between the two, the phase where the
// line through them crosses 0 Hz.
// LA also tells the state of the RX quadrature generators where the test is taken: it is the leakage reading of the RX
// A / B alignment, whatever TX B does. The TX quadrature reading is taken against it.
// Every TX retune draws the quadrature state of TX B again (holding the SXT output while both TX LO buffers restart
// doesn't help either), so the TX LO stays where it is. When it is within TXAL_INBAND_BINS capture bins of the RX LO
// (any offset, not a whole number of bins) the tones are taken where they fall and nothing is retuned: the RX
// quadrature state at the RX LO is put right in the same go, as LA shows it. Further away the RX LO goes TXAL_LO_BINS
// below the TX LO for the test and back: the RX time alignment stays, but from 1.5 GHz the RX B quadrature state is
// drawn again at every few RX retunes, and that can't be checked without retuning the TX.
// It has to be run again after a TX retune. Run it after the RX A / B alignment (xsdr_rx_align), with RX on the input
// whose internal loopback the TX band feeds (LNAW for band 1, LNAL for band 2)
enum {
    TXAL_CYCLES = 4,           // in the 64 entries of the pattern generator: the tone at LML rate / 16
    TXAL_LO_BINS = 6,          // TX LO above the RX LO for the test when it is out of band: tones at 10 and 2 bins
    TXAL_INBAND_BINS = 8,      // TX LO this near the RX LO (capture bins): the test is taken without an RX retune
    TXAL_BAND_BINS = 16,       // the tones within this of the RX LO
    TXAL_DC_BINS = 3,          // and at least this far from it (RX DC)
    TXAL_AMP = 1400,           // 12 bit
    TXAL_CAPS = 16,
    TXAL_CAPS_QUICK = 4,       // for the search of the time, while it is two CGEN periods off or more
    TXAL_TRIES = 64,
    TXAL_AMP_TARGET = 600,     // LSB in the capture
    TXAL_AMP_MIN = 25,
    TXAL_AVG = 4,              // readings near the edge of the window: up to this many, averaged
};
// What _xsdr_txal_measure() gives when the TX are aligned: TX B against TX A within the CGEN period around the time
// target, quadrature generators in the state taken as the aligned one. The readings fall on a grid of CGEN periods
// whose place depends on the LO, and the in-band test reads about 0.4 ns less than the one at the test LO. Measured
// against the truth (combiner bench, both TX cablings, CGEN 640 MHz): the grid point the target picks is the one
// nearest to the true zero at 500 / 920 / 1500 / 2000 MHz, which is still -0.45 .. -0.6 ns off (one CGEN period is
// what the knobs have); in-band it reads -0.32 .. +0.45 ns over these LOs, at the test LO +0.29 .. +0.62, the targets
// are in the middle of that. A reading is about 0.25 ns rms where the loopbacks are weak (from 1.8 GHz): within
// TXAL_TIME_EDGE_NS of the edge of the window it is read again
#define TXAL_TIME_TARGET_NS        (0.05)  // in-band
#define TXAL_TIME_TARGET_OFFSET_NS (0.45)  // at the test LO
#define TXAL_TIME_EDGE_NS     (0.35)
#define TXAL_QUAD_REF_DEG     (0.0)

struct txal_meas {
    double tau_ns, ph_deg;     // TX B against TX A
    double amp[2];             // RX A and RX B with both sending, LSB
    double image_db[2];        // the mixer image of each TX against its tone, dBc
    double rxq_deg;            // RX B against RX A from TX A alone: the RX quadrature state where the test is taken
    bool rxq_valid;            // enough of TX A in RX B for it
    double leak[2][2];         // that ratio at the + and the - tone
    double leak_amp[2];        // RX B with TX A alone at the + and the - tone, LSB
};

// The other RX over RX `ref` at `bin` (cycles in RXAL_WORDS, need not be whole: Hann window, so that RX DC a few bins
// away stays out): the pattern runs on between captures, so only what is in one capture compares; summed over `caps`
// captures against the power of `ref` (a mean of per capture ratios goes wild when `ref` is the weak one). amp: RX A
// and RX B
static int _xsdr_txal_ratio(xsdr_dev_t *d, unsigned caps, unsigned ref, double bin, double image_bin, double r[2], double amp[2], double image[2])
{
    int16_t s[4][RXAL_WORDS];
    double acc[2] = { 0, 0 }, pwr = 1e-9, wc[RXAL_WORDS][2], wi[RXAL_WORDS][2], wsum = 0;
    for (unsigned n = 0; n < RXAL_WORDS; n++) {
        const double w = 0.5 - 0.5 * cos(2 * M_PI * n / RXAL_WORDS);
        const double ang = -2 * M_PI * bin * n / RXAL_WORDS, ang_i = -2 * M_PI * image_bin * n / RXAL_WORDS;
        wc[n][0] = w * cos(ang);
        wc[n][1] = w * sin(ang);
        wi[n][0] = w * cos(ang_i);
        wi[n][1] = w * sin(ang_i);
        wsum += w;
    }
    amp[0] = amp[1] = image[0] = image[1] = 0;
    for (unsigned k = 0; k < caps; k++) {
        double z[2][2] = { { 0, 0 }, { 0, 0 } }, v[2][2] = { { 0, 0 }, { 0, 0 } };
        int res = _xsdr_rxal_capture(d, RXAL_WORDS, s);
        if (res)
            return res;
        for (unsigned ch = 0; ch < 2; ch++) {
            for (unsigned n = 0; n < RXAL_WORDS; n++) {
                const double vi = s[2 * ch][n], vq = s[2 * ch + 1][n];
                z[ch][0] += vi * wc[n][0] - vq * wc[n][1];
                z[ch][1] += vi * wc[n][1] + vq * wc[n][0];
                v[ch][0] += vi * wi[n][0] - vq * wi[n][1];
                v[ch][1] += vi * wi[n][1] + vq * wi[n][0];
            }
            amp[ch] += sqrt(z[ch][0] * z[ch][0] + z[ch][1] * z[ch][1]) / wsum / caps;
            image[ch] += sqrt(v[ch][0] * v[ch][0] + v[ch][1] * v[ch][1]) / wsum / caps;
        }
        const double *a = z[ref], *b = z[ref ^ 1];
        acc[0] += b[0] * a[0] + b[1] * a[1];
        acc[1] += b[1] * a[0] - b[0] * a[1];
        pwr += a[0] * a[0] + a[1] * a[1];
    }
    r[0] = acc[0] / pwr;
    r[1] = acc[1] / pwr;
    return 0;
}

struct txal_ctx {
    struct rxal_ctx al;
    bool inband;               // the test is taken at the RX LO
    unsigned rx_lo;            // RX LO of the test, Hz
    int cycles;                // of the tone in the 64 entries of the pattern generator
    unsigned caps;             // captures a reading is summed over
    double bin[2];             // RX capture bins of the + and - tone
    double f_tone;             // Hz in TX baseband
};

// TX B over TX A at one of the two tones (sign: t = 0 for +, 1 for -), x[2]
static int _xsdr_txal_point(xsdr_dev_t *d, struct txal_ctx *c, unsigned t, double x[2], struct txal_meas *m)
{
    double R[2], LA[2], lb[2], amp[2], img[2], amp_a[2], amp_b[2];
    const int cyc = t ? -c->cycles : c->cycles;
    const double bin = c->bin[t], image_bin = c->bin[t ^ 1];
    int res = 0;
    res = res ? res : _xsdr_phy_load_tone(d, TXAL_AMP, 0, cyc);
    res = res ? res : _xsdr_txal_ratio(d, c->caps, 0, bin, image_bin, LA, amp_a, img);
    if (!res) {
        m->image_db[0] = 20 * log10((img[0] + 0.01) / (amp_a[0] + 0.01));
        m->leak[t][0] = LA[0];
        m->leak[t][1] = LA[1];
        m->leak_amp[t] = amp_a[1];
    }
    res = res ? res : _xsdr_phy_load_tone(d, 0, TXAL_AMP, cyc);
    res = res ? res : _xsdr_txal_ratio(d, c->caps, 1, bin, image_bin, lb, amp_b, img);
    if (!res)
        m->image_db[1] = 20 * log10((img[1] + 0.01) / (amp_b[1] + 0.01));
    res = res ? res : _xsdr_phy_load_tone(d, TXAL_AMP, TXAL_AMP, cyc);
    res = res ? res : _xsdr_txal_ratio(d, c->caps, 0, bin, image_bin, R, amp, img);
    if (res)
        return res;

    const double num[2] = { R[0] - LA[0], R[1] - LA[1] };
    const double rl[2] = { R[0] * lb[0] - R[1] * lb[1], R[0] * lb[1] + R[1] * lb[0] };
    const double dn[2] = { 1 - rl[0], -rl[1] };
    const double dd = dn[0] * dn[0] + dn[1] * dn[1] + 1e-12;
    x[0] = (num[0] * dn[0] + num[1] * dn[1]) / dd;
    x[1] = (num[1] * dn[0] - num[0] * dn[1]) / dd;
    m->amp[0] = amp[0];
    m->amp[1] = amp[1];
    return 0;
}

static int _xsdr_txal_measure(xsdr_dev_t *d, struct txal_ctx *c, struct txal_meas *m)
{
    double xp[2], xm[2];
    int res = 0;
    res = res ? res : _xsdr_txal_point(d, c, 0, xp, m);
    res = res ? res : _xsdr_txal_point(d, c, 1, xm, m);
    if (res)
        return res;
    const double pp = atan2(xp[1], xp[0]), pm = atan2(xm[1], xm[0]);
    const double dph = _rxal_wrap((pp - pm) * 180 / M_PI);
    m->tau_ns = dph / 360 / (2 * c->f_tone) * 1e9;
    m->ph_deg = _rxal_wrap(pm * 180 / M_PI + dph / 2);
    // RX B against RX A of what leaks from TX A alone, whatever TX B does: in the other RX quadrature state the TX
    // reading is 180 off
    const double lp = atan2(m->leak[0][1], m->leak[0][0]) * 180 / M_PI, lm = atan2(m->leak[1][1], m->leak[1][0]) * 180 / M_PI;
    m->rxq_deg = _rxal_wrap(lm + _rxal_wrap(lp - lm) / 2);
    m->rxq_valid = (m->leak_amp[0] >= RXAL_LEAK_MIN) && (m->leak_amp[1] >= RXAL_LEAK_MIN);
    if (fabs(_rxal_wrap(m->rxq_deg - RXAL_QUAD_REF_DEG)) > 90)
        m->ph_deg = _rxal_wrap(m->ph_deg + 180);
    return 0;
}

// The tone: TXAL_CYCLES, or the nearest number of cycles that keeps both tones away from RX DC and in the band, with
// the TX LO `lo` capture bins from the RX LO. Returns 0 when there's none
static int _xsdr_txal_cycles(double lo)
{
    static const int order[] = { TXAL_CYCLES, TXAL_CYCLES + 1, TXAL_CYCLES + 2, TXAL_CYCLES - 1, TXAL_CYCLES + 3, TXAL_CYCLES + 4, TXAL_CYCLES - 2 };
    for (unsigned k = 0; k < SIZEOF_ARRAY(order); k++) {
        const int cyc = order[k];
        if (fabs(lo + cyc) >= TXAL_DC_BINS && fabs(lo - cyc) >= TXAL_DC_BINS && fabs(lo) + cyc <= TXAL_BAND_BINS)
            return cyc;
    }
    return 0;
}

// The bins of the two tones: of the four places a tone `cycles` bins either way from a carrier `lo` bins away can
// be, the strongest in RX A with TX A sending
static int _xsdr_txal_bins(xsdr_dev_t *d, struct txal_ctx *c, double lo)
{
    const double cand[4] = { lo + c->cycles, lo - c->cycles, -(lo + c->cycles), -(lo - c->cycles) };
    int res = 0;
    for (unsigned t = 0; t < 2 && !res; t++) {
        double best = -1, r[2], amp[2], img[2];
        res = _xsdr_phy_load_tone(d, TXAL_AMP, TXAL_AMP, t ? -c->cycles : c->cycles);
        for (unsigned k = 0; k < 4 && !res; k++) {
            res = _xsdr_txal_ratio(d, TXAL_CAPS, 0, cand[k], 0, r, amp, img);
            if (!res && amp[0] > best) {
                best = amp[0];
                c->bin[t] = cand[k];
            }
        }
    }
    return res;
}

// RX gains for the tone at TXAL_AMP_TARGET with both sending
static int _xsdr_txal_level(xsdr_dev_t *d, struct txal_ctx *c, double amp[2])
{
    int res = 0;
    for (unsigned it = 0; it < 8 && !res; it++) {
        double r[2], img[2];
        res = _xsdr_phy_load_tone(d, TXAL_AMP, TXAL_AMP, c->cycles);
        res = res ? res : _xsdr_txal_ratio(d, TXAL_CAPS, 0, c->bin[0], c->bin[1], r, amp, img);
        if (res)
            break;
        const double a = (amp[0] > amp[1]) ? amp[0] : amp[1];
        const int delta = (int)lround(20 * log10(TXAL_AMP_TARGET / ((a > 1) ? a : 1)));
        int pga = (int)c->al.pga + delta;
        unsigned loopb = c->al.loopb;
        if (pga < 0 && loopb + 1 < SIZEOF_ARRAY(s_rxal_loopb)) {
            loopb++;
            pga = 6;
        } else {
            pga = (pga < 0) ? 0 : (pga > 31) ? 31 : pga;
            if (abs(delta) <= 2 || pga == (int)c->al.pga)
                break;
        }
        res = _xsdr_rxal_gain(d, &c->al, loopb, (unsigned)pga);
        res = res ? res : usleep(2000);
    }
    return res;
}

// The RF loopbacks with the TX taking the pattern generator
static int _xsdr_txal_setup(xsdr_dev_t *d, struct txal_ctx *c)
{
    lms7002m_state_t *m = &d->base.lmsstate;
    int res = 0;
    res = res ? res : _xsdr_rxal_loopback(d, &c->al);
    // TXTSP bypassed, taking LML
    res = res ? res : lms7002m_mac_set(m, LMS7_CH_AB);
    res = res ? res : lms7002m_xxtsp_gen(m, LMS_TXTSP, XXTSP_NORMAL, 0, 0);
    res = res ? res : _xsdr_phy_load_tone(d, TXAL_AMP, TXAL_AMP, c->cycles);
    res = res ? res : xsdr_phy_en_lfsr_generator_mimo(d, true, false);
    res = res ? res : usleep(2000);
    return res;
}

int xsdr_tx_align(xsdr_dev_t *d, unsigned param)
{
    lldev_t dev = d->base.lmsstate.dev;
    lms7002m_state_t *lms = &d->base.lmsstate;
    struct txal_ctx c;
    struct txal_meas m, first;
    const bool check_only = (param & XSDR_RXALIGN_CHECK) == XSDR_RXALIGN_CHECK;
    unsigned meas = 0, dac_cycles = 0, lobuf = 0, rxq_resets = 0, txtsp_resets = 0;
    bool time_ok = false, quad_ok = false, rxq_ok = false;
    int res = 0, res2;

    memset(&c, 0, sizeof(c));
    memset(&m, 0, sizeof(m));
    memset(&first, 0, sizeof(first));
    c.al.path = (lms7002m_rfe_path_t)lms->rfe[0].path;
    if (!d->base.tx_run[0] || !d->base.tx_run[1] || !d->base.rx_run[0] || !d->base.rx_run[1] || d->siso_sdr_active_rx ||
        d->siso_sdr_active_tx || d->dpump || d->base.rx_lo == 0 || d->base.tx_lo == 0 || d->base.cgen_clk == 0 ||
        d->base.rxcgen_div == 0 || d->base.rxtsp_div == 0) {
        USDR_LL_LOG(dev, "XDEV", USDR_LOG_WARNING, "TX A/B alignment needs both TX and both RX running in two-channel mode and both LO set\n");
        return -EINVAL;
    }
    // The loopback of the TX band in use, without changing the band (that would draw the quadrature state again)
    if (!(c.al.path == RFE_LNAL || c.al.path == RFE_LNAW) || lms->rfe[1].path != lms->rfe[0].path ||
        lms->trf[0].path != lms7002m_trf_from_rfe_path(c.al.path) || lms->trf[1].path != lms->trf[0].path) {
        USDR_LL_LOG(dev, "XDEV", USDR_LOG_WARNING, "TX A/B alignment: both RX have to be on the input the TX band loops back into (LNAW for TX band 1, LNAL for band 2)\n");
        return -EINVAL;
    }

    c.al.tx_was_on = true;
    c.al.rxrate = (double)d->base.cgen_clk / d->base.rxcgen_div / d->base.rxtsp_div;
    const double tcg = 1e9 / d->base.cgen_clk;
    const double bin_hz = c.al.rxrate / RXAL_WORDS;

    // In band: the TX LO where it is against the RX LO, in capture bins
    double lo = ((double)d->base.tx_lo - (double)d->base.rx_lo) / bin_hz;
    c.cycles = (fabs(lo) <= TXAL_INBAND_BINS) ? _xsdr_txal_cycles(lo) : 0;
    c.inband = (c.cycles != 0);
    if (c.inband) {
        c.rx_lo = d->base.rx_lo;
    } else {
        c.rx_lo = d->base.tx_lo - (unsigned)lround(bin_hz * TXAL_LO_BINS);
        c.cycles = TXAL_CYCLES;
        lo = TXAL_LO_BINS;
    }
    c.f_tone = bin_hz * c.cycles;

    res = res ? res : xsdr_tsp_bist_wait(d);
    res = res ? res : _xsdr_rxal_save(d, &c.al);
    if (res)
        return res;

    if (!c.inband)
        res = res ? res : lms7002m_sxx_tune(lms, SXX_RX, d->base.fref, c.rx_lo, false);
    res = res ? res : _xsdr_txal_setup(d, &c);
    res = res ? res : _xsdr_txal_bins(d, &c, lo);
    res = res ? res : _xsdr_txal_level(d, &c, m.amp);

    bool dirty = false;        // DAC B was cycled after the last check of the TX samples
    // DAC B cycles scatter the time over about a TXTSP sample either way of where TX B is. An open can leave it a
    // whole sample off (seen: -26.7 ns = 17 CGEN periods with 16 a sample), where zero is at the edge of their reach:
    // past 3/4 of a sample the TXTSP reset of both, which puts the pair back next to zero
    const long far_k = (long)d->base.txcgen_div * d->base.txtsp_div * 3 / 4;
    const double t_target = c.inband ? TXAL_TIME_TARGET_NS : TXAL_TIME_TARGET_OFFSET_NS;
    for (unsigned n = 0; !res && n < TXAL_TRIES; n++) {
        if (n > 0 && !check_only) {
            // A quick reading tells whether the time is far off: then another DAC B cycle straight away
            c.caps = TXAL_CAPS_QUICK;
            res = _xsdr_txal_measure(d, &c, &m);
            if (res)
                break;
            meas++;
            const long kq = labs(lround((m.tau_ns - t_target) / tcg));
            if (kq >= 2 && m.amp[0] >= TXAL_AMP_MIN && m.amp[1] >= TXAL_AMP_MIN) {
                USDR_LL_LOG(dev, "XDEV", USDR_LOG_DEBUG, "TX A/B alignment: time %+.2f ns (quick)\n", m.tau_ns);
                if (kq > far_k) {
                    res = _xsdr_txtsp_realign(d);
                    txtsp_resets++;
                } else {
                    res = lms7002m_afe_tx_restart(lms, false, true);
                    res = res ? res : usleep(2000);
                    dac_cycles++;
                }
                dirty = true;
                continue;
            }
        }
        c.caps = TXAL_CAPS;
        res = _xsdr_txal_measure(d, &c, &m);
        if (res)
            break;
        if (m.amp[0] < TXAL_AMP_MIN || m.amp[1] < TXAL_AMP_MIN) {
            USDR_LL_LOG(dev, "XDEV", USDR_LOG_WARNING, "TX A/B alignment: no test tone through the loopbacks (A %.0f, B %.0f LSB)\n", m.amp[0], m.amp[1]);
            break;
        }
        meas++;
        for (unsigned a = 1; !res && a < TXAL_AVG && fabs(fabs(m.tau_ns - t_target) - tcg / 2) < TXAL_TIME_EDGE_NS; a++) {
            struct txal_meas e;
            res = _xsdr_txal_measure(d, &c, &e);
            m.tau_ns += (e.tau_ns - m.tau_ns) / (a + 1);
            m.ph_deg = _rxal_wrap(m.ph_deg + _rxal_wrap(e.ph_deg - m.ph_deg) / (a + 1));
            meas++;
        }
        if (res)
            break;
        if (n == 0)
            first = m;
        // The CGEN period nearest to the target
        const long k = lround((m.tau_ns - t_target) / tcg);
        time_ok = (k == 0);
        quad_ok = fabs(_rxal_wrap(m.ph_deg - TXAL_QUAD_REF_DEG)) <= 90;
        rxq_ok = m.rxq_valid && fabs(_rxal_wrap(m.rxq_deg - RXAL_QUAD_REF_DEG)) <= 90;
        USDR_LL_LOG(dev, "XDEV", USDR_LOG_DEBUG, "TX A/B alignment: time %+.2f ns, %+ld CGEN periods off; quadrature B-A %+.1f deg; RX %.0f / %.0f LSB, TX images %.0f / %.0f dBc (bins %+.2f / %+.2f); RX B-A leakage %+.1f deg (%.1f / %.1f LSB)\n",
                    m.tau_ns, k, m.ph_deg, m.amp[0], m.amp[1], m.image_db[0], m.image_db[1], c.bin[0], c.bin[1], m.rxq_deg, m.leak_amp[0], m.leak_amp[1]);
        const bool all_ok = time_ok && quad_ok && (rxq_ok || !c.inband || !m.rxq_valid);
        if (check_only || (all_ok && !dirty))
            break;
        if (all_ok) {
            // The DAC B cycles done: the per channel check of the TX samples, which realigns a TXTSP that came up bad
            // (it leaves the TX in its baseband loopback and its own pattern), the loopbacks here again and a reading
            res = res ? res : xsdr_check_rxtx_quality(d, 1);
            res = res ? res : _xsdr_txal_setup(d, &c);
            res = res ? res : _xsdr_txal_level(d, &c, m.amp);
            dirty = false;
            continue;
        }

        if (c.inband && m.rxq_valid && !rxq_ok) {
            // The RX B quadrature generator at the RX LO, as the RX A / B alignment puts it right; the TX reading is
            // taken against it, so the TX side goes on in the same round
            res = res ? res : _xsdr_rxal_qgen_reset(d, true);
            rxq_resets++;
        }
        if (!quad_ok) {
            // First the quadrature state: it moves the time reading by about 0.25 ns
            res = res ? res : lms7002m_mac_set(lms, LMS7_CH_B);
            res = res ? res : lms7002m_trf_lobuf_restart(lms);
            res = res ? res : usleep(2000);
            lobuf++;
        } else if (!time_ok && labs(k) > far_k) {
            res = res ? res : _xsdr_txtsp_realign(d);
            txtsp_resets++;
            dirty = true;
        } else if (!time_ok) {
            // DAC B off and on: its clock, and the TXTSP B data with it, comes back in another CGEN period
            res = res ? res : lms7002m_afe_tx_restart(lms, false, true);
            res = res ? res : usleep(2000);
            dac_cycles++;
            dirty = true;
        }
    }

    if (!res && dirty) {
        // Out of tries with DAC B cycled: the TX samples are checked all the same
        res = xsdr_check_rxtx_quality(d, 1);
        time_ok = false;
    }
    res2 = xsdr_phy_en_lfsr_generator_mimo(d, false, false);
    res = res ? res : res2;
    res2 = _xsdr_rxal_restore(d, &c.al);
    res = res ? res : res2;
    if (!c.inband) {
        res2 = lms7002m_sxx_tune(lms, SXX_RX, d->base.fref, d->base.rx_lo, false);
        res = res ? res : res2;
    }
    res2 = lms7002m_mac_set(lms, LMS7_CH_AB);
    res = res ? res : res2;
    if (res) {
        USDR_LL_LOG(dev, "XDEV", USDR_LOG_WARNING, "TX A/B alignment failed: %d\n", res);
        return res;
    }

    if (c.inband && meas && m.rxq_valid) {
        d->rxal_quad_ok = rxq_ok;
        d->rxal_quad_valid = true;
        d->rxal_quad_deg = (int)lround(m.rxq_deg);
    }

    USDR_LL_LOG(dev, "XDEV", USDR_LOG_INFO, "TX A/B alignment%s: time offset %+.2f ns %s (was %+.2f); quadrature B-A %+.1f deg %s (was %+.1f); TX images %.0f / %.0f dBc; %s %+.0f deg%s; %u measurements, %u DAC B power cycles, %u TXTSP resets, %u LO buffer restarts, %u RX generator resets\n",
                check_only ? " check" : "", m.tau_ns, time_ok ? "ok" : "NOT ALIGNED", first.tau_ns, m.ph_deg, quad_ok ? "ok" : "NOT ALIGNED", first.ph_deg,
                m.image_db[0], m.image_db[1], c.inband ? "RX quadrature at the RX LO" : "RX leakage at the test LO", m.rxq_deg,
                !c.inband ? "" : !m.rxq_valid ? " NOT TOLD" : rxq_ok ? " ok" : " NOT ALIGNED", meas, dac_cycles, txtsp_resets, lobuf, rxq_resets);
    if (meas && !m.rxq_valid) {
        USDR_LL_LOG(dev, "XDEV", USDR_LOG_WARNING, "TX A/B alignment: too little of TX A leaks into RX B (%.1f / %.1f LSB) to tell the RX quadrature state: the TX quadrature can be 180 deg off\n",
                    m.leak_amp[0], m.leak_amp[1]);
    }
    if (!c.inband) {
        USDR_LL_LOG(dev, "XDEV", USDR_LOG_NOTE, "TX A/B alignment: TX LO %.2f MHz from the RX LO, the test moved the RX LO; the RX B quadrature state can have changed with it. With the TX LO within %.1f MHz of the RX LO both are kept\n",
                    ((double)d->base.tx_lo - (double)d->base.rx_lo) / 1e6, bin_hz * TXAL_INBAND_BINS / 1e6);
    }
    if (check_only)
        return 0;
    return (meas && time_ok && quad_ok && m.rxq_valid && (rxq_ok || !c.inband)) ? 0 : -EIO;
}

// ---------------------------------------------------------------------------------------------------------------------
// RX filter calibration
//
// The RX filter is one of two ladders (low band up to 20 MHz, high band above) and the TIA, a single pole that moves
// with the TIA gain step. See lms7002_rx_lpf: the ladder alone is brought to 3 dB down at the bandwidth that is set,
// then the TIA pole of every gain step to where the whole chain is 3 dB down at 0.8 of the bandwidth, which is what makes
// the passband flat.
// The test signal is the one of the RX A / B alignment: the TX DC test signal through the internal RF loopback, so a
// carrier at the TX LO. The carrier stays where it is and the RX LO is stepped away from it:
// the TX output and the loopback are far from flat (4 dB between 45 MHz above and below at 920 MHz, both lower
// than in the middle), and that way they are always used at the same frequency. With the RX LO stepped, the two
// sides agree within 0.4 dB at 45 MHz, and their mean is what is used.
// It is measured on the FPGA capture of raw LML words, 128 of the channel, not with the RSSI of the chip:
//  - the RXTSP mixer, which works at the ADC rate before the decimation, brings every tone to the same place in the
//    capture, so the digital filters do the same to all of them. A tone above half the ADC rate is taken as its alias:
//    the analog filter is before the ADC;
//  - every test frequency is a whole number of capture bins (LML rate / 128) from the RX LO. The tone, the DC of
//    the ADC and the image then fall on bins of their own, and a plain DFT of the 128 samples has none of one in
//    another;
//  - the ladder alone is read against the same frequencies with the ladder bypassed: the rest of the chain rolls off
//    by itself above 30 MHz (3 dB at about 57 MHz with the TIA at its widest);
//  - a corner comes from two readings either side of it, and the next setting from how the corner scales with the
//    capacitor code, then from the last two readings, not from a search by halves: 2 .. 3 rounds;
//  - at the reference frequency, where the mixer isn't needed, the harmonics of the tone have bins of their own too:
//    the test level is taken down until the third one is under LPF_HD3_MAX.
// One channel at a time, with its own TX alone feeding the loopback: the other TX leaks into it (20 dB down at
// 900 MHz) in either of two phases, and with both on single readings moved by up to 1 dB.
// The PGA gain moves the response by 0.3 dB at most at 50 MHz, so one result holds for every PGA gain.
// The RX LO is put back at the end; the RX A / B alignment (xsdr_rx_align) has to be done after this, not before.
enum {
    LPF_WORDS = 128,
    LPF_BIN = 8,             // where the mixer puts the tone in the capture: LML rate / 16
    LPF_AMP_TARGET = 400,    // 12 bit LSB at the reference frequency; the ladders peak by 3 dB over it
    LPF_AMP_MIN = 60,
    LPF_PEAK_MAX = 1800,
    LPF_SINAD_MIN = 20,      // dB
    LPF_HD3_MAX = -40,       // dBc
    LPF_PGA = 12,            // dB; more only where the loopback gives too little (the PGA is as wide at any gain)
    LPF_PGA_MAX = 30,
    LPF_DC_MAX = 0x6000,     // I and Q of the TX test signal
    LPF_DC_MIN = 0x0300,
    LPF_ROUNDS = 6,
    RXLPF_TEMP_LO = 1000000000, // RX LO for the test when the one that is set has no loopback
};
#define LPF_CLOCK_HZ 1e6    // clock_get_time()
#define LPF_LOG_STEP USDR_LOG_DEBUG

struct lpf_tone {
    double amp;                // LSB
    double sinad;              // tone against everything but the DC of the ADC, dB
    double hd2, hd3;           // dBc; only with the mixer at 0
    int peak;
};

struct lpf_ctx {
    struct rxal_ctx al;        // the loopback test mode and what it changed
    bool tx;                   // the TX filter: the tone is moved by the TXTSP mixer, through the baseband loopback
    unsigned ch;               // the channel that is measured
    unsigned lo;               // RX: where the test tone (the TX LO) is; the RX LO is stepped around it
    double fs_dac;             // TX: DAC rate, Hz
    unsigned bins_adc;         // capture bins in the ADC rate: LPF_WORDS * decimation
    double bin;                // Hz
    int sgn_cap;               // sign of the capture bin of a tone above the RX LO
    int sgn_nco;               // which way a positive fcw moves a tone
    unsigned dc;               // TX test signal
    unsigned meas;             // captures so far
    bool both_sides;           // readings below the RX LO are possible
};

// What was found for a channel
struct rxlpf_res {
    struct lms7002_rx_lpf set, was;
    bool ok;                   // the searches ended where they should
    bool widest[3];            // TIA gain steps at which the chain is 3 dB down at the corner without the TIA pole
    double widest_at[3];       // what it is there with the TIA at its widest, dB
    double shape[4];           // dB at 1/4, 1/2, 3/4 of the corner and at the corner
    double before;             // dB at the corner before anything was changed
    double lad_at;             // the ladder alone at the bandwidth, dB
    bool lad_end;              // the ladder is at the end of its range and still away from 3 dB down there
    double hd2, hd3;           // of the test tone, dBc
    double lin, lin_step;      // change of the corner reading for a test tone lin_step dB lower
};

// s[0], s[1]: I and Q of channel ch in time order
static int _xsdr_lpf_capture(xsdr_dev_t *d, unsigned ch, int16_t s[2][LPF_WORDS])
{
    uint32_t cw[LPF_WORDS];
    int res = 0;
    res = res ? res : xsdr_phy_capture_start(d, 1);
    res = res ? res : usleep(10);
    res = res ? res : xsdr_phy_capture_start(d, 0);
    res = res ? res : xsdr_phy_capture_get(d, ch != 0, LPF_WORDS, cw);
    if (res)
        return res;

    // The buffer is read newest first
    for (unsigned i = 0; i < LPF_WORDS; i++) {
        unsigned j = LPF_WORDS - 1 - i;
        s[0][i] = (int16_t)((cw[j] & 0xfff) << 4) >> 4;
        s[1][i] = (int16_t)(((cw[j] >> 12) & 0xfff) << 4) >> 4;
    }
    return 0;
}

// Power in bin k (any sign)
static double _lpf_bin(int16_t s[2][LPF_WORDS], int k)
{
    double re = 0, im = 0;
    for (unsigned n = 0; n < LPF_WORDS; n++) {
        const double ang = -2 * M_PI * (double)k * n / LPF_WORDS;
        const double vi = s[0][n], vq = s[1][n];
        re += vi * cos(ang) - vq * sin(ang);
        im += vi * sin(ang) + vq * cos(ang);
    }
    re /= LPF_WORDS;
    im /= LPF_WORDS;
    return re * re + im * im;
}

// m (bins from the RX LO, either sign) as the ADC gives it: -bins_adc / 2 .. bins_adc / 2
static int _lpf_alias(const struct lpf_ctx *c, int m)
{
    const int n = (int)c->bins_adc;
    int a = m % n;
    if (a < -n / 2)
        a += n;
    else if (a >= n / 2)
        a -= n;
    return a;
}

// A frequency that can be read: its alias away from the DC of the ADC and from half the ADC rate
static bool _lpf_usable(const struct lpf_ctx *c, int m)
{
    const int a = abs(_lpf_alias(c, m));
    return (m != 0) && (a >= 2 || (a == 1 && abs(m) == 1)) && (a <= (int)(c->bins_adc * 7 / 16));
}

// The test tone m bins from the LO (above for m > 0): RX - the RX LO moved, TX - the TXTSP mixer of the channel
static int _xsdr_lpf_place(xsdr_dev_t *d, struct lpf_ctx *c, int m)
{
    lms7002m_state_t *lms = &d->base.lmsstate;
    if (!c->tx)
        return lms7002m_sxx_tune(lms, SXX_RX, d->base.fref, (unsigned)lround(c->lo - m * c->bin), false);

    int res = lms7002m_mac_set(lms, c->ch + 1);
    return res ? res : lms7002m_xxtsp_test_shift(lms, LMS_TXTSP, (int32_t)llround(m * c->bin / c->fs_dac * 4294967296.0));
}

// The tone of the channel m bins from the LO (above for m > 0), brought to LPF_BIN by the mixer (shift = true) or left
// where it is, which has to be inside the capture then
static int _xsdr_lpf_tone(xsdr_dev_t *d, struct lpf_ctx *c, int m, bool shift, struct lpf_tone *t)
{
    lms7002m_state_t *lms = &d->base.lmsstate;
    int16_t s[2][LPF_WORDS];
    const int a = _lpf_alias(c, m);
    const int to = shift ? LPF_BIN : a;
    const int64_t fcw = (int64_t)c->sgn_nco * (to - a) * (int64_t)(4294967296.0 / c->bins_adc);
    double tot = 0;
    int res = 0;

    res = res ? res : _xsdr_lpf_place(d, c, m);
    res = res ? res : lms7002m_mac_set(lms, c->ch + 1);
    res = res ? res : lms7002m_xxtsp_test_shift(lms, LMS_RXTSP, (int32_t)fcw);
    res = res ? res : usleep(1500);
    res = res ? res : _xsdr_lpf_capture(d, c->ch, s);
    if (res)
        return res;

    c->meas++;
    t->peak = 0;
    for (unsigned n = 0; n < LPF_WORDS; n++) {
        const int vi = s[0][n], vq = s[1][n];
        tot += (double)vi * vi + (double)vq * vq;
        if (abs(vi) > t->peak)
            t->peak = abs(vi);
        if (abs(vq) > t->peak)
            t->peak = abs(vq);
    }
    tot /= LPF_WORDS;

    const double tone = _lpf_bin(s, c->sgn_cap * to);
    const double dc = _lpf_bin(s, c->sgn_cap * (to - a));
    const double rest = tot - tone - dc;
    t->amp = sqrt(tone);
    t->sinad = 10 * log10(((tone > 1e-6) ? tone : 1e-6) / ((rest > 1e-3) ? rest : 1e-3));
    t->hd2 = 0;
    t->hd3 = 0;
    if (!shift && tone > 1) {
        const double h2a = _lpf_bin(s, c->sgn_cap * 2 * to), h2b = _lpf_bin(s, -c->sgn_cap * 2 * to);
        const double h3a = _lpf_bin(s, c->sgn_cap * 3 * to), h3b = _lpf_bin(s, -c->sgn_cap * 3 * to);
        t->hd2 = 10 * log10(((h2a > h2b ? h2a : h2b) + 1e-3) / tone);
        t->hd3 = 10 * log10(((h3a > h3b ? h3a : h3b) + 1e-3) / tone);
    }
    USDR_LL_LOG(d->base.lmsstate.dev, "XDEV", LPF_LOG_STEP, "%s filter %c: %+d bins (%+.3f MHz): %.1f LSB, SINAD %.0f dB, peak %d\n",
                c->tx ? "TX" : "RX", 'A' + c->ch, m, m * c->bin / 1e6, t->amp, t->sinad, t->peak);
    return 0;
}

// Which way the capture and the RX mixer count: the tone 2 bins above the LO as it comes, then moved 2 bins by the mixer
static int _xsdr_lpf_signs(xsdr_dev_t *d, struct lpf_ctx *c)
{
    lms7002m_state_t *lms = &d->base.lmsstate;
    int16_t s[2][LPF_WORDS];
    int res = 0;
    res = res ? res : _xsdr_lpf_place(d, c, 2);
    res = res ? res : lms7002m_mac_set(lms, c->ch + 1);
    res = res ? res : lms7002m_xxtsp_test_shift(lms, LMS_RXTSP, 0);
    res = res ? res : usleep(1500);
    res = res ? res : _xsdr_lpf_capture(d, c->ch, s);
    const double up = res ? 0 : _lpf_bin(s, 2), down = res ? 0 : _lpf_bin(s, -2);
    c->sgn_cap = (up >= down) ? 1 : -1;
    res = res ? res : lms7002m_xxtsp_test_shift(lms, LMS_RXTSP, (int32_t)(2 * (int64_t)(4294967296.0 / c->bins_adc)));
    res = res ? res : usleep(1500);
    res = res ? res : _xsdr_lpf_capture(d, c->ch, s);
    const double p4 = res ? 0 : _lpf_bin(s, c->sgn_cap * 4), p0 = res ? 0 : _lpf_bin(s, 0);
    c->sgn_nco = (p4 >= p0) ? 1 : -1;
    c->meas += 2;
    USDR_LL_LOG(d->base.lmsstate.dev, "XDEV", LPF_LOG_STEP, "%s filter: a tone above the LO is at %s bins (%.0f / %.0f), the mixer moves it %s (%.0f / %.0f)\n",
                c->tx ? "TX" : "RX", c->sgn_cap > 0 ? "positive" : "negative", sqrt(up), sqrt(down), c->sgn_nco > 0 ? "up" : "down", sqrt(p4), sqrt(p0));
    if (!res && (up + down < 9 || p4 + p0 < 9))
        res = -ENOLINK;
    return res;
}

// Level at +m (db[0]) and -m (db[1]) bins against ref (LSB), dB; NAN for a side that can't be read
static int _xsdr_lpf_pair(xsdr_dev_t *d, struct lpf_ctx *c, int m, double ref, double db[2])
{
    bool any = false;
    for (unsigned side = 0; side < 2; side++) {
        const int ms = side ? -m : m;
        struct lpf_tone t;
        db[side] = NAN;
        if (!_lpf_usable(c, ms) || (side && !c->both_sides))
            continue;

        int res = _xsdr_lpf_tone(d, c, ms, true, &t);
        if (res)
            return res;
        if (t.amp < 3 || t.sinad < LPF_SINAD_MIN - 12 || t.peak > 2040)
            return -ERANGE;

        db[side] = 20 * log10(t.amp / ((ref > 1) ? ref : 1));
        any = true;
    }
    return any ? 0 : -EINVAL;
}

// Mean of the two sides of the RX LO (what can be read of them), each against base when that is given
static double _lpf_sides(const double db[2], const double base[2])
{
    double sum = 0;
    unsigned n = 0;
    for (unsigned side = 0; side < 2; side++) {
        if (isnan(db[side]) || (base && isnan(base[side])))
            continue;
        sum += db[side] - (base ? base[side] : 0);
        n++;
    }
    return n ? sum / n : NAN;
}

// The two frequencies (bins) either side of f_hz that readings are taken at
static void _lpf_around(const struct lpf_ctx *c, double f_hz, int m[2])
{
    const double x = f_hz / c->bin;
    int span = (int)lround(0.05 * x);
    if (span < 1)
        span = 1;

    m[0] = (int)floor(x) - span + 1;
    m[1] = (int)ceil(x) + span - 1;
    if (m[1] <= m[0])
        m[1] = m[0] + 1;
    if (m[0] < 1) {
        m[0] = 1;
        m[1] = (m[1] > 2) ? m[1] : 2;
    }
    while (m[0] > 1 && !(_lpf_usable(c, m[0]) || (c->both_sides && _lpf_usable(c, -m[0]))))
        m[0]--;
    while (!(_lpf_usable(c, m[1]) || (c->both_sides && _lpf_usable(c, -m[1]))))
        m[1]++;
}

// Response at f_hz (dB against ref, and against base[point][side] when given) and where it crosses `level` dB,
// from the readings either side of f_hz; raw gets those readings
static int _xsdr_lpf_corner(xsdr_dev_t *d, struct lpf_ctx *c, double f_hz, double ref, double level,
                              double base[2][2], double raw[2][2], double *at, double *cross_hz)
{
    double db[2][2], v[2];
    int m[2];
    int res = 0;

    _lpf_around(c, f_hz, m);
    res = res ? res : _xsdr_lpf_pair(d, c, m[0], ref, db[0]);
    res = res ? res : _xsdr_lpf_pair(d, c, m[1], ref, db[1]);
    if (res)
        return res;

    for (unsigned p = 0; p < 2; p++) {
        v[p] = _lpf_sides(db[p], base ? base[p] : NULL);
        if (isnan(v[p]))
            return -EINVAL;
        if (raw) {
            raw[p][0] = db[p][0];
            raw[p][1] = db[p][1];
        }
    }

    // Straight line in dB against log frequency; a ladder falls by 12 dB and more per octave near its corner
    const double span = log((double)m[1] / m[0]);
    double slope = (v[1] - v[0]) / span;
    *at = v[0] + slope * log(f_hz / (m[0] * c->bin));
    if (slope > -3)
        slope = -3;
    double x = (level - v[0]) / slope;
    x = (x < -0.7) ? -0.7 : (x > 0.7 + span) ? 0.7 + span : x;
    if (cross_hz)
        *cross_hz = m[0] * c->bin * exp(x);
    return 0;
}

static int _xsdr_lpf_dc(xsdr_dev_t *d, struct lpf_ctx *c, unsigned dc)
{
    lms7002m_state_t *lms = &d->base.lmsstate;
    int res = 0;
    c->dc = (dc > LPF_DC_MAX) ? LPF_DC_MAX : (dc < LPF_DC_MIN) ? LPF_DC_MIN : dc;
    res = res ? res : lms7002m_mac_set(lms, c->ch + 1);
    res = res ? res : lms7002m_xxtsp_gen(lms, LMS_TXTSP, XXTSP_DC, (int16_t)c->dc, (int16_t)c->dc);
    return res;
}

// The TX of channel ch alone feeds the loopback
static int _xsdr_rxlpf_source(xsdr_dev_t *d, struct lpf_ctx *c, unsigned ch)
{
    lms7002m_state_t *lms = &d->base.lmsstate;
    int res = 0;

    c->ch = ch;
    res = res ? res : lms7002m_mac_set(lms, LMS7_CH_AB);
    res = res ? res : lms7002m_tx_analog_en(lms, true);
    if (ch == 0) {
        // The loopback output of TX A open (it is closed while B is measured), TX B off
        res = res ? res : lms7002m_mac_set(lms, LMS7_CH_A);
        res = res ? res : lms7002m_trf_path(lms, lms7002m_trf_from_rfe_path(c->al.path), TRF_MODE_LOOPBACK);
        res = res ? res : lms7002m_mac_set(lms, LMS7_CH_AB);
        res = res ? res : lms7002m_trf_pad_raw(lms, 3, 0, 31);
        res = res ? res : lms7002m_mac_set(lms, LMS7_CH_B);
        res = res ? res : lms7002m_tx_analog_en(lms, false);
    } else {
        // TX B takes its LO through TX A, which stays on with nothing to send and its loopback output closed
        res = res ? res : lms7002m_mac_set(lms, LMS7_CH_A);
        res = res ? res : lms7002m_trf_path(lms, lms7002m_trf_from_rfe_path(c->al.path), TRF_MODE_NORMAL);
        res = res ? res : lms7002m_xxtsp_gen(lms, LMS_TXTSP, XXTSP_DC, 0, 0);
        res = res ? res : lms7002m_mac_set(lms, LMS7_CH_B);
        res = res ? res : lms7002m_trf_path(lms, lms7002m_trf_from_rfe_path(c->al.path), TRF_MODE_LOOPBACK);
        // lms7002m_trf_path() writes the pad losses of both channels from the state
        res = res ? res : lms7002m_mac_set(lms, LMS7_CH_AB);
        res = res ? res : lms7002m_trf_pad_raw(lms, 3, 0, 31);
    }
    res = res ? res : _xsdr_rxal_gain(d, &c->al, 1, LPF_PGA);
    res = res ? res : _xsdr_lpf_dc(d, c, 0x2000);
    res = res ? res : usleep(5000);
    return res;
}

// The reference: the tone at m_ref with the mixer at 0, at a level away from the noise, the ADC limits and where
// the chain bends. Gives the tone as it is when it returns
static int _xsdr_lpf_level(xsdr_dev_t *d, struct lpf_ctx *c, int m_ref, struct lpf_tone *t)
{
    double target = LPF_AMP_TARGET, dc_prev = 0, a_prev = 0, hd3_prev = 0;
    int res = 0;

    for (unsigned it = 0; it < 10; it++) {
        res = _xsdr_lpf_tone(d, c, m_ref, false, t);
        if (res)
            return res;

        const double a = t->amp;
        const bool clip = (t->peak > LPF_PEAK_MAX);
        if (!clip && fabs(20 * log10(target / ((a > 1) ? a : 1))) <= 1.0) {
            // Where the chain bends the third harmonic shows before the level does: 6 dB down and again. A third
            // harmonic that doesn't go down with the level isn't from the chain (at a low LO it is the third
            // harmonics of the two LO meeting in the mixer), and the level stays
            if (t->hd3 <= LPF_HD3_MAX || target <= 2 * LPF_AMP_MIN || (hd3_prev < 0 && t->hd3 > hd3_prev - 6))
                return 0;
            hd3_prev = t->hd3;
            target /= 2;
        }

        // The DC of the test signal for the fine part. The TX has a DC of its own, so the level isn't proportional
        // to the code: the slope comes from the last two readings
        double k = a / c->dc;
        if (!clip && dc_prev > 0 && fabs(c->dc - dc_prev) >= 16 && (a - a_prev) / (c->dc - dc_prev) > 0.2 * k)
            k = (a - a_prev) / (c->dc - dc_prev);
        double dc = clip ? 0.4 * c->dc : c->dc + (target - a) / ((k > 1e-6) ? k : 1e-6);
        dc_prev = clip ? 0 : c->dc;
        a_prev = a;

        // The loopback amplifier for what the code can't do (RX: the TX filter is read without it)
        const unsigned nloopb = c->tx ? 1 : SIZEOF_ARRAY(s_rxal_loopb);
        unsigned loopb = c->al.loopb;
        if (dc > LPF_DC_MAX && loopb > 0) {
            loopb--;
            dc = c->dc * target / ((a > 1) ? a : 1) * pow(10, (s_rxal_loopb[loopb + 1] - s_rxal_loopb[loopb]) / 200.0);
            dc_prev = 0;
        } else if (dc < LPF_DC_MIN && loopb + 1 < nloopb) {
            loopb++;
            dc = c->dc * target / ((a > 1) ? a : 1) * pow(10, (s_rxal_loopb[loopb - 1] - s_rxal_loopb[loopb]) / 200.0);
            dc_prev = 0;
        }
        // And the PGA when the loopback gives too little at its highest (it depends on the LO frequency), or too
        // much at its lowest
        unsigned pga = c->al.pga;
        if (dc > LPF_DC_MAX && loopb == 0 && c->al.loopb == 0 && c->dc >= LPF_DC_MAX && pga < LPF_PGA_MAX && !clip) {
            const long up = lround(20 * log10(target / ((a > 0.5) ? a : 0.5)));
            pga = (pga + up > LPF_PGA_MAX) ? LPF_PGA_MAX : pga + (unsigned)((up < 1) ? 1 : up);
            dc = LPF_DC_MAX;
            dc_prev = 0;
        } else if (dc < LPF_DC_MIN && loopb == c->al.loopb && c->dc <= LPF_DC_MIN && pga > 0) {
            pga = (pga > 6) ? pga - 6 : 0;
            dc_prev = 0;
        }
        dc = (dc > LPF_DC_MAX) ? LPF_DC_MAX : (dc < LPF_DC_MIN) ? LPF_DC_MIN : dc;
        if (loopb == c->al.loopb && pga == c->al.pga && (unsigned)lround(dc) == c->dc)
            return (a >= LPF_AMP_MIN && !clip) ? 0 : clip ? -ERANGE : -ENOLINK;   // all there is

        res = res ? res : _xsdr_rxal_gain(d, &c->al, loopb, pga);
        res = res ? res : _xsdr_lpf_dc(d, c, (unsigned)lround(dc));
        res = res ? res : usleep(2000);
        if (res)
            return res;
    }
    return _xsdr_lpf_tone(d, c, m_ref, false, t);
}

// The reference again after a change that moves the level by little: the full search only when it is needed
static int _xsdr_lpf_ref(xsdr_dev_t *d, struct lpf_ctx *c, int m_ref, struct lpf_tone *t)
{
    int res = _xsdr_lpf_tone(d, c, m_ref, false, t);
    if (res)
        return res;
    if (t->amp >= LPF_AMP_TARGET / 2 && t->amp <= LPF_AMP_TARGET * 3 / 2 && t->peak <= LPF_PEAK_MAX && t->hd3 <= LPF_HD3_MAX)
        return 0;
    return _xsdr_lpf_level(d, c, m_ref, t);
}

// TIA gain step of the channel with the feedback given
static int _xsdr_rxlpf_tia(xsdr_dev_t *d, struct lpf_ctx *c, int gainx10, struct lms7002m_tia_comp comp)
{
    lms7002m_state_t *lms = &d->base.lmsstate;
    int res = 0;
    res = res ? res : lms7002m_mac_set(lms, c->ch + 1);
    res = res ? res : lms7002m_rfe_tia_comp(lms, gainx10, comp);
    res = res ? res : lms7002m_rfe_gain(lms, RFE_GAIN_TIA, gainx10, NULL);
    return res;
}

static const char* _rxlpf_path_name(unsigned path)
{
    return (path == RBB_LBF) ? "low band ladder" : (path == RBB_HBF) ? "high band ladder" : "no ladder";
}

// The rounds of one setting (a capacitor code) towards 3 dB down: what was tried, and the best of it
struct lpf_try {
    long code[LPF_ROUNDS];
    double at[LPF_ROUNDS];
    unsigned n;
    long best;
    double best_at;
    int dir;                   // +1: a higher code is a higher corner (a resistor), -1: a lower one (a capacitor)
};

static void _lpf_try_init(struct lpf_try *tr)
{
    tr->n = 0;
    tr->best = 0;
    tr->best_at = 100;
    tr->dir = -1;
}

static bool _lpf_try_seen(const struct lpf_try *tr, long code)
{
    for (unsigned i = 0; i < tr->n; i++) {
        if (tr->code[i] == code)
            return true;
    }
    return false;
}

// Notes the reading `at` (dB) for `code`; gives the code to try next: by_model the first time, then where the line
// through the last two readings crosses -3 dB
static long _lpf_try_next(struct lpf_try *tr, long code, double at, long by_model)
{
    long next = by_model;
    if (tr->n > 0 && tr->code[tr->n - 1] != code && fabs(at - tr->at[tr->n - 1]) > 0.02) {
        const double slope = (at - tr->at[tr->n - 1]) / (double)(code - tr->code[tr->n - 1]);
        // More capacitance is a lower corner: a slope the other way is noise
        if (slope * tr->dir > 0)
            next = code + lround((-3 - at) / slope);
    }
    if (tr->n < LPF_ROUNDS) {
        tr->code[tr->n] = code;
        tr->at[tr->n] = at;
        tr->n++;
    }
    if (fabs(at + 3) < fabs(tr->best_at + 3)) {
        tr->best = code;
        tr->best_at = at;
    }
    return next;
}

// What is in test under the corner fc and at it against the reference tone t: dB at 1/4, 1/2, 3/4 of fc and at fc
// (shape[]). Then the corner once more with the test signal lower: what the level does to the result
static int _xsdr_lpf_check(xsdr_dev_t *d, struct lpf_ctx *c, int m_ref, double fc, const struct lpf_tone *t,
                           double shape[4], double *lin, double *lin_step)
{
    struct lpf_tone tl;
    double at = 0;
    int res = 0;
    for (unsigned i = 0; i < 3 && !res; i++) {
        double db[2];
        int m = (int)lround(fc * (i + 1) / 4 / c->bin);
        m = (m < 1) ? 1 : m;
        while (!(_lpf_usable(c, m) || (c->both_sides && _lpf_usable(c, -m))))
            m++;
        res = _xsdr_lpf_pair(d, c, m, t->amp, db);
        shape[i] = _lpf_sides(db, NULL);
    }
    res = res ? res : _xsdr_lpf_corner(d, c, fc, t->amp, -3, NULL, NULL, &shape[3], NULL);

    const unsigned dc = c->dc;
    res = res ? res : _xsdr_lpf_dc(d, c, dc / 2);
    res = res ? res : usleep(2000);
    res = res ? res : _xsdr_lpf_tone(d, c, m_ref, false, &tl);
    res = res ? res : _xsdr_lpf_corner(d, c, fc, tl.amp, -3, NULL, NULL, &at, NULL);
    *lin = at - shape[3];
    *lin_step = 20 * log10(((t->amp > 1) ? t->amp : 1) / ((tl.amp > 1) ? tl.amp : 1));
    return res;
}

// The filter in test of the channel (RX: its ladder, TX: its TBB filter) with p
static int _xsdr_lpf_write(xsdr_dev_t *d, struct lpf_ctx *c, const lms7002m_lpf_params_t *p)
{
    lms7002m_state_t *lms = &d->base.lmsstate;
    int res = lms7002m_mac_set(lms, c->ch + 1);
    return res ? res : c->tx ? lms7002m_tbb_lpf_raw(lms, *p) : lms7002m_rbb_lpf_raw(lms, *p);
}

// A code of a filter in p that its corner goes with: as (code + k0) ^ dir
struct lpf_knob {
    unsigned *code;
    unsigned min, max;
    double k0;
    int dir;
};

// The knob towards 3 dB down at f_hz (readings against base, ref the level at the reference frequency): from how the
// corner goes with it, then from the last two readings. What it can't reach is left to the resistor code p->r,
// stepped by rstep (0 .. rmax) the way that is needed, which starts the rounds again; with rstep 0 there is none.
// *at: where it ended, dB; *at_end: nothing left to turn and still away from 3 dB down; *ok goes false when it ended
// more than 0.35 dB away
static int _xsdr_lpf_search(xsdr_dev_t *d, struct lpf_ctx *c, lms7002m_lpf_params_t *p, const struct lpf_knob *k,
                            unsigned rstep, unsigned rmax, double f_hz, double ref, double base[2][2],
                            double *at, bool *at_end, bool *ok)
{
    struct lpf_try tr;
    double cross = 0;
    bool read = false;
    int res = 0;
    unsigned *code = k->code;

    _lpf_try_init(&tr);
    tr.dir = k->dir;
    // A step of the resistors starts the rounds again: there are 16 of them at most
    for (unsigned it = 0; it < LPF_ROUNDS && !res; it++) {
        res = _xsdr_lpf_corner(d, c, f_hz, ref, -3, base, NULL, at, &cross);
        if (res)
            break;

        const double ratio = (k->dir < 0) ? cross / f_hz : f_hz / cross;
        const long cnew = lround(((double)*code + k->k0) * ratio - k->k0);
        const long cnext = _lpf_try_next(&tr, (long)*code, *at, cnew);
        USDR_LL_LOG(d->base.lmsstate.dev, "XDEV", LPF_LOG_STEP, "%s filter %c: R %u C %u S5 %u: %.2f dB at %.3f MHz, 3 dB down at %.3f MHz, next %ld\n",
                    c->tx ? "TX" : "RX", 'A' + c->ch, p->r, p->c, p->s5, *at, f_hz / 1e6, cross / 1e6, cnext);
        read = true;
        if (fabs(*at + 3) <= 0.15)
            break;
        if (cnext < (long)k->min || cnext > (long)k->max) {
            // Past the end that widens: the resistors (a higher R_CTL is a wider ladder)
            const bool low = cnext < (long)k->min, wider = (low == (k->dir < 0));
            const bool k_end = (*code == (low ? k->min : k->max));
            const int rr = (int)p->r + (wider ? (int)rstep : -(int)rstep);
            if (k_end && (rstep == 0 || rr < 0 || rr > (int)rmax)) {
                *at_end = true;         // nothing left to turn
                break;
            }
            if (k_end) {
                p->r = (unsigned)rr;
                _lpf_try_init(&tr);
                tr.dir = k->dir;
                read = false;
                it = 0;
            }
            *code = low ? k->min : k->max;
        } else if (_lpf_try_seen(&tr, cnext)) {
            break;          // between two codes: the better one stays
        } else {
            *code = (unsigned)cnext;
        }
        res = _xsdr_lpf_write(d, c, p);
    }
    if (!res && read && !*at_end) {
        if ((long)*code != tr.best) {
            *code = (unsigned)tr.best;
            res = _xsdr_lpf_write(d, c, p);
        }
        *at = tr.best_at;
    } else if (!res && !read) {
        // The rounds ended on a step of the resistors: what that one gives
        res = _xsdr_lpf_corner(d, c, f_hz, ref, -3, base, NULL, at, NULL);
    }
    if (!res && !*at_end && fabs(*at + 3) > 0.35)
        *ok = false;
    return res;
}

// The filter of channel c->ch, which is in the loopback mode with its TX feeding it. With tune: the level at the
// corner as the filter is set, and unless check_only the search, which leaves its result in r->set. Without: what
// the chain does with r->set. like: a set whose TIA compensation is taken (the other channel's), or NULL
static int _xsdr_rxlpf_channel(xsdr_dev_t *d, struct lpf_ctx *c, int tia_use, bool tune, bool check_only, struct rxlpf_res *r,
                               const struct lms7002_rx_lpf *like)
{
    lldev_t dev = d->base.lmsstate.dev;
    lms7002m_state_t *lms = &d->base.lmsstate;
    struct lms7002m_tia_comp wide;
    struct lpf_tone t;
    const char chn = 'A' + c->ch;
    const unsigned bw = r->set.bw, path = r->set.path;
    const double fc = LMS7002_RX_LPF_CORNER(bw);
    double at = 0;
    int res = 0;

    // The reference frequency: low against the corner, and a bin or more from the DC of the ADC
    int m_ref = (int)floor(fc / 16 / c->bin);
    if (m_ref < 1)
        m_ref = 1;

    // The filter of r->set, at the TIA gain in use
    res = res ? res : lms7002m_mac_set(lms, c->ch + 1);
    res = res ? res : lms7002m_rx_lpf_write(&d->base, &r->set, false);
    res = res ? res : lms7002m_rfe_gain(lms, RFE_GAIN_TIA, tia_use, NULL);
    res = res ? res : _xsdr_lpf_level(d, c, m_ref, &t);
    if (tune) {
        res = res ? res : _xsdr_lpf_corner(d, c, fc, t.amp, -3, NULL, NULL, &r->before, NULL);
    }

    if (!res && tune && !check_only) {
        // 1. The ladder alone: against the same frequencies with no ladder, the TIA at its widest in both
        // The constants of lms7002m_rbb_lpf_def() and lms7002m_rbb_lpfh_flat_def()
        const unsigned c0 = (path == RBB_LBF) ? 103 : (bw >= LMS7002M_RBB_LPFH_WIDE && r->set.lad.rcc == 0) ? 60 : 50;
        const unsigned cmax = (path == RBB_LBF) ? 2047 : 255, rstep = (path == RBB_LBF) ? 2 : 1;
        double base[2][2];

        lms7002m_rfe_tia_comp_def(0, tia_use, &wide);
        res = res ? res : _xsdr_rxlpf_tia(d, c, tia_use, wide);
        res = res ? res : lms7002m_rbb_path(lms, RBB_BYP, RBB_MODE_NORMAL);
        res = res ? res : _xsdr_lpf_ref(d, c, m_ref, &t);
        res = res ? res : _xsdr_lpf_corner(d, c, bw, t.amp, -3, NULL, base, &at, NULL);
        res = res ? res : lms7002m_rbb_path(lms, (lms7002m_rbb_path_t)path, RBB_MODE_NORMAL);
        res = res ? res : _xsdr_lpf_ref(d, c, m_ref, &t);

        const struct lpf_knob knob = { &r->set.lad.c, 0, cmax, c0, -1 };
        res = res ? res : _xsdr_lpf_search(d, c, &r->set.lad, &knob, rstep, 31, bw, t.amp, base, &r->lad_at, &r->lad_end, &r->ok);

        // 2. The TIA pole of every gain step: the whole chain 3 dB down at the corner. The step in use comes last
        struct lpf_try tr;
        for (unsigned gi = 0; gi < 3 && !res; gi++) {
            unsigned g = gi;
            for (unsigned k = 0; k < 3; k++) {
                if (lms7002_rx_lpf_tia_gains[k] == tia_use)
                    g = (gi == 2) ? k : (gi >= k) ? gi + 1 : gi;
            }
            const int gain = lms7002_rx_lpf_tia_gains[g];
            const unsigned t0 = (gain == -120) ? 15 : 10;
            double lad = 0, want = 0;

            // What the chain does at the corner with the TIA at its widest, and the pole that adds up to 3 dB with it
            lms7002m_rfe_tia_comp_def(0, gain, &wide);
            res = res ? res : _xsdr_rxlpf_tia(d, c, gain, wide);
            res = res ? res : _xsdr_lpf_level(d, c, m_ref, &t);
            res = res ? res : _xsdr_lpf_corner(d, c, fc, t.amp, -3, NULL, NULL, &lad, NULL);
            if (res)
                break;
            if (lad + 3 < 0.2) {
                // 3 dB down without the TIA already: it stays at its widest
                r->set.tia[g] = wide;
                r->widest[g] = true;
                r->widest_at[g] = lad;
                USDR_LL_LOG(dev, "XDEV", LPF_LOG_STEP, "RX filter %c: TIA %d dB: %.2f dB at the corner with the TIA at its widest\n", chn, gain / 10, lad);
                continue;
            }
            want = sqrt(pow(10, (lad + 3) / 10) - 1);     // corner / pole
            // The compensation goes with the feedback in steps of 100 codes in the formulas, and a step moves the
            // corner by up to 1 dB (2 GHz, TIA 0 dB): it is set here once, from where the search starts, and kept.
            // The second channel takes the one of the first
            lms7002m_rfe_tia_comp_def((unsigned)(fc / want), gain, &r->set.tia[g]);
            if (like && like->tia[g].cfb > 1) {
                r->set.tia[g].ccomp = like->tia[g].ccomp;
                r->set.tia[g].rcomp = like->tia[g].rcomp;
            }
            res = _xsdr_rxlpf_tia(d, c, gain, r->set.tia[g]);

            _lpf_try_init(&tr);
            for (unsigned it = 0; it < LPF_ROUNDS && !res; it++) {
                res = res ? res : usleep(1000);
                res = res ? res : _xsdr_lpf_tone(d, c, m_ref, false, &t);
                res = res ? res : _xsdr_lpf_corner(d, c, fc, t.amp, -3, NULL, NULL, &at, NULL);
                if (res)
                    break;

                // The pole goes as 1 / (CFB + t0)
                const double a = lad - at;
                const double have = sqrt(pow(10, ((a > 0.05) ? a : 0.05) / 10) - 1);
                long cfb = lround(((double)r->set.tia[g].cfb + t0) * want / have - t0);
                cfb = _lpf_try_next(&tr, (long)r->set.tia[g].cfb, at, cfb);
                cfb = (cfb < 1) ? 1 : (cfb > 4095) ? 4095 : cfb;
                USDR_LL_LOG(dev, "XDEV", LPF_LOG_STEP, "RX filter %c: TIA %d dB CFB %u: %.2f dB at the corner (%.2f with the TIA at its widest), next CFB %ld\n",
                            chn, gain / 10, r->set.tia[g].cfb, at, lad, cfb);
                if (fabs(at + 3) <= 0.1 || _lpf_try_seen(&tr, cfb))
                    break;
                r->set.tia[g].cfb = (uint16_t)cfb;
                res = _xsdr_rxlpf_tia(d, c, gain, r->set.tia[g]);
            }
            if (!res && tr.n > 0) {
                if ((long)r->set.tia[g].cfb != tr.best) {
                    r->set.tia[g].cfb = (uint16_t)tr.best;
                    res = _xsdr_rxlpf_tia(d, c, gain, r->set.tia[g]);
                }
                if (fabs(tr.best_at + 3) > 0.3)
                    r->ok = false;
            }
        }
    }

    // What the chain does now, at the TIA gain in use: under the corner and at it
    if (!res && !tune) {
        r->hd2 = t.hd2;
        r->hd3 = t.hd3;
        res = _xsdr_lpf_check(d, c, m_ref, fc, &t, r->shape, &r->lin, &r->lin_step);
    }
    return res;
}

int xsdr_rx_lpf_calibrate(xsdr_dev_t *d, unsigned chmask, bool check_only)
{
    lldev_t dev = d->base.lmsstate.dev;
    lms7002m_state_t *lms = &d->base.lmsstate;
    struct lpf_ctx c;
    struct rxlpf_res r[2];
    int res = 0, res2;
    const uint64_t ts0 = clock_get_time();

    chmask &= (d->base.rx_run[0] ? 1u : 0) | (d->base.rx_run[1] ? 2u : 0);
    if (chmask == 0 || d->siso_sdr_active_rx || d->base.rx_lo == 0 || d->base.cgen_clk == 0 || d->base.rxcgen_div == 0 ||
        d->base.rxtsp_div == 0) {
        USDR_LL_LOG(dev, "XDEV", USDR_LOG_WARNING, "RX filter calibration needs the RX channel running and the RX LO set\n");
        return -EINVAL;
    }

    const double fs_adc = (double)d->base.cgen_clk / d->base.rxcgen_div;
    const unsigned first = (chmask & 1) ? 0 : 1;
    memset(&c, 0, sizeof(c));
    memset(r, 0, sizeof(r));
    c.bins_adc = LPF_WORDS * d->base.rxtsp_div;
    c.bin = fs_adc / c.bins_adc;
    c.sgn_cap = 1;
    c.sgn_nco = 1;
    c.al.rxrate = fs_adc / d->base.rxtsp_div;

    unsigned bw_max = 0;
    for (unsigned ch = 0; ch < 2; ch++) {
        r[ch].set = d->base.rx_lpf[ch];
        r[ch].was = d->base.rx_lpf[ch];
        r[ch].ok = true;
        if (!(chmask & (1u << ch)))
            continue;

        const unsigned bw = r[ch].set.bw;
        if (bw == 0 || r[ch].set.path == RBB_BYP) {
            USDR_LL_LOG(dev, "XDEV", USDR_LOG_WARNING, "RX filter calibration %c: no ladder is in use at a bandwidth of %.1f MHz\n", 'A' + ch, bw / 1e6);
            return -EINVAL;
        }
        // The reference has to be low against the corner, and the corner within what the aliases cover
        if (c.bin > LMS7002_RX_LPF_CORNER(bw) / 4 || bw * 1.2 > fs_adc * 6) {
            USDR_LL_LOG(dev, "XDEV", USDR_LOG_WARNING, "RX filter calibration %c: a bandwidth of %.2f MHz can't be measured at an LML rate of %.2f MHz and an ADC rate of %.2f MHz\n",
                        'A' + ch, bw / 1e6, c.al.rxrate / 1e6, fs_adc / 1e6);
            return -EINVAL;
        }
        bw_max = (bw > bw_max) ? bw : bw_max;
    }

    // Where the test tone is: at the RX LO that is set when the loopback of its input works there and either side
    c.al.path = (lms7002m_rfe_path_t)lms->rfe[first].path;
    c.lo = d->base.rx_lo;
    c.both_sides = true;
    const double reach = 1.25 * bw_max + 2 * c.bin;
    const bool in_place = (c.al.path == RFE_LNAL || c.al.path == RFE_LNAW) && (chmask != 3 || lms->rfe[1].path == lms->rfe[0].path) &&
                          d->base.rx_lo >= 100e6 + reach && d->base.rx_lo <= 2100e6 - reach;
    if (!in_place) {
        c.al.path = RFE_LNAW;
        c.lo = RXLPF_TEMP_LO;
    }

    c.al.tx_was_on = d->base.tx_run[0] || d->base.tx_run[1];
    const bool tx_temp = !c.al.tx_was_on;
    if (tx_temp) {
        res = res ? res : xsdr_prepare(d, true, true);
        res = res ? res : usleep(75000);
        if (res) {
            USDR_LL_LOG(dev, "XDEV", USDR_LOG_WARNING, "RX filter calibration: TX can't be turned on for the test signal (%d)\n", res);
            return res;
        }
    }
    res = xsdr_tsp_bist_wait(d);
    if (res)
        return res;

    res = _xsdr_rxal_save(d, &c.al);
    if (res)
        return res;

    // The TIA gain step the channels are used at: the ladder is tuned and the result is shown at that one
    int tia_use[2] = { 0, 0 };
    for (unsigned ch = 0; ch < 2; ch++) {
        res = res ? res : lms7002m_mac_set(lms, ch + 1);
        res = res ? res : lms7002m_rfe_gain_get(lms, RFE_GAIN_TIA, &tia_use[ch]);
    }

    res = res ? res : lms7002m_sxx_tune(lms, SXX_TX, d->base.fref, c.lo, false);
    res = res ? res : _xsdr_rxal_loopback(d, &c.al);

    for (unsigned ch = 0; ch < 2 && !res; ch++) {
        if (!(chmask & (1u << ch)))
            continue;

        res = res ? res : lms7002m_mac_set(lms, ch + 1);
        res = res ? res : lms7002m_rx_lpf_write(&d->base, &r[ch].set, false);
        res = res ? res : lms7002m_rfe_gain(lms, RFE_GAIN_TIA, tia_use[ch], NULL);
        res = res ? res : _xsdr_rxlpf_source(d, &c, ch);

        if (!res && ch == first)
            res = _xsdr_lpf_signs(d, &c);

        // The second channel of a pair takes the TIA compensation of the first
        const bool pair = (chmask == 3 && ch == 1 && r[0].set.bw == r[1].set.bw && r[0].set.path == r[1].set.path);
        res = res ? res : _xsdr_rxlpf_channel(d, &c, tia_use[ch], true, check_only, &r[ch], pair ? &r[0].set : NULL);
    }

    // The two channels of the chip are alike: the same codes give the same poles (the time between the channels
    // doesn't move with them), and what the searches of the two give differs by what a reading is good to in the
    // ladder and by 3 .. 13 % in the TIA, where it follows 0.2 dB that channel B is lower at the corner by something
    // else. TIA codes that differ by that put 1 ns between the channels at 20 MHz of bandwidth. So with both done at
    // the same bandwidth both get the mean, which leaves each within 0.15 dB of 3 dB down at the corner
    if (!res && !check_only && chmask == 3 && r[0].set.bw == r[1].set.bw && r[0].set.path == r[1].set.path) {
        if (r[0].set.lad.r == r[1].set.lad.r) {
            r[0].set.lad.c = r[1].set.lad.c = (r[0].set.lad.c + r[1].set.lad.c + 1) / 2;
        }
        for (unsigned g = 0; g < 3; g++) {
            // A is the one with a search behind its compensation when B ended at its widest
            const unsigned from = (r[0].set.tia[g].cfb > 1 || r[1].set.tia[g].cfb <= 1) ? 0 : 1;
            r[from].set.tia[g].cfb = (uint16_t)(((long)r[0].set.tia[g].cfb + r[1].set.tia[g].cfb + 1) / 2);
            r[1 - from].set.tia[g] = r[from].set.tia[g];
        }
    }
    for (unsigned ch = 0; ch < 2 && !res; ch++) {
        if (!(chmask & (1u << ch)))
            continue;

        res = res ? res : _xsdr_rxlpf_source(d, &c, ch);
        res = res ? res : _xsdr_rxlpf_channel(d, &c, tia_use[ch], false, check_only, &r[ch], NULL);
    }

    // Back to the mode the channels were in, the TX that was off for the other channel on again
    res2 = _xsdr_rxal_restore(d, &c.al);
    res = res ? res : res2;
    for (unsigned ch = 0; ch < 2; ch++) {
        if (!res && !check_only && (chmask & (1u << ch))) {
            r[ch].set.lo = d->base.rx_lo;
            res2 = lms7002m_rx_lpf_cal_put(&d->base, ch, &r[ch].set);
            res = res ? res : res2;
        }
        // The filter of the bandwidth that was set: the new set, or the one from before a check or a failure
        res2 = lms7002m_mac_set(lms, ch + 1);
        res2 = res2 ? res2 : (d->base.rx_run[ch] ? lms7002m_rbb_bandwidth(&d->base, r[ch].was.bw, false) : 0);
        res2 = res2 ? res2 : lms7002m_xxtsp_cmix(lms, LMS_RXTSP, d->base.rx_dsp[ch].set ? (int32_t)d->base.rx_dsp[ch].value : 0);
        res = res ? res : res2;
    }
    res2 = lms7002m_mac_set(lms, LMS7_CH_AB);
    res2 = res2 ? res2 : lms7002m_xxtsp_bypass(lms, LMS_RXTSP, false);
    res = res ? res : res2;
    if (c.al.tx_was_on && d->base.tx_lo) {
        res2 = lms7002m_sxx_tune(lms, SXX_TX, d->base.fref, d->base.tx_lo, false);
    } else {
        res2 = lms7002m_sxx_disable(lms, SXX_TX);
    }
    res = res ? res : res2;
    res2 = lms7002m_sxx_tune(lms, SXX_RX, d->base.fref, d->base.rx_lo, false);
    res = res ? res : res2;
    if (tx_temp) {
        // As in xsdr_rx_align(): the RF part of TX and its supply only
        res2 = lms7002m_mac_set(lms, LMS7_CH_AB);
        res2 = res2 ? res2 : lms7002m_trf_path(lms, TRF_MUTE, TRF_MODE_DISABLE);
        res2 = res2 ? res2 : dev_gpo_set(dev, IGPO_LMS_PWR, IGPO_LMS_PWR_LDOEN | IGPO_LMS_PWR_NRESET | IGPO_LMS_PWR_RXEN);
        d->base.tx_run[0] = false;
        d->base.tx_run[1] = false;
        res = res ? res : res2;
    }
    res2 = lms7002m_mac_set(lms, LMS7_CH_AB);
    res = res ? res : res2;
    // The DC of the RX goes with the filter and the TIA settings
    res2 = lms7002m_rx_dc_calibrate(&d->base);
    res = res ? res : res2;

    const double secs = (double)(clock_get_time() - ts0) / LPF_CLOCK_HZ;
    if (res) {
        USDR_LL_LOG(dev, "XDEV", USDR_LOG_WARNING, "RX filter calibration failed: %d%s (%u captures, %.1f s)\n", res,
                    res == -ENOLINK ? ": no test tone through the loopback" : res == -ERANGE ? ": a reading out of the range of the ADC or lost in the noise" : "",
                    c.meas, secs);
        return res;
    }

    bool all_ok = true;
    for (unsigned ch = 0; ch < 2; ch++) {
        if (!(chmask & (1u << ch)))
            continue;

        const struct rxlpf_res *q = &r[ch];
        USDR_LL_LOG(dev, "XDEV", USDR_LOG_INFO, "RX filter %s %c: bandwidth %.2f MHz (%s), corner %.2f MHz, TIA %d dB: %.1f / %.1f / %.1f dB at 1/4, 1/2 and 3/4 of the corner, %.1f dB at the corner (was %.1f)\n",
                    check_only ? "check" : "calibration", 'A' + ch, q->set.bw / 1e6, _rxlpf_path_name(q->set.path), LMS7002_RX_LPF_CORNER(q->set.bw) / 1e6,
                    tia_use[ch] / 10, q->shape[0], q->shape[1], q->shape[2], q->shape[3], q->before);
        if (!check_only) {
            USDR_LL_LOG(dev, "XDEV", USDR_LOG_INFO, "RX filter calibration %c: ladder R %u -> %u, C %u -> %u (alone %.1f dB at the bandwidth); TIA CFB at 0 / -3 / -12 dB %u -> %u, %u -> %u, %u -> %u\n",
                        'A' + ch, q->was.lad.r, q->set.lad.r, q->was.lad.c, q->set.lad.c, q->lad_at,
                        q->was.tia[0].cfb, q->set.tia[0].cfb, q->was.tia[1].cfb, q->set.tia[1].cfb, q->was.tia[2].cfb, q->set.tia[2].cfb);
        }
        USDR_LL_LOG(dev, "XDEV", USDR_LOG_INFO, "RX filter %s %c: test tone HD2 %.0f dBc, HD3 %.0f dBc; the corner reading moves by %.2f dB with the tone %.0f dB lower\n",
                    check_only ? "check" : "calibration", 'A' + ch, q->hd2, q->hd3, q->lin, q->lin_step);
        if (!check_only && q->lad_end) {
            USDR_LL_LOG(dev, "XDEV", USDR_LOG_WARNING, "RX filter calibration %c: the ladder is at the end of its range (R %u, C %u) and %.1f dB down at %.1f MHz: its corner doesn't go that far\n",
                        'A' + ch, q->set.lad.r, q->set.lad.c, -q->lad_at, q->set.bw / 1e6);
        }
        for (unsigned g = 0; g < 3 && !check_only; g++) {
            if (q->widest[g]) {
                USDR_LL_LOG(dev, "XDEV", USDR_LOG_WARNING, "RX filter calibration %c: at TIA %d dB the chain is %.1f dB down at the corner with the TIA at its widest: %.1f MHz is more than it does at that gain\n",
                            'A' + ch, lms7002_rx_lpf_tia_gains[g] / 10, -q->widest_at[g], q->set.bw / 1e6);
            }
        }
        if (!check_only && !q->ok) {
            USDR_LL_LOG(dev, "XDEV", USDR_LOG_WARNING, "RX filter calibration %c: a search ended away from 3 dB down; the nearest setting is kept\n", 'A' + ch);
            all_ok = false;
        }
    }
    USDR_LL_LOG(dev, "XDEV", USDR_LOG_INFO, "RX filter %s: %u captures, %.1f s%s\n", check_only ? "check" : "calibration", c.meas, secs,
                in_place ? "" : "; done around 1000 MHz on the LNAW input");
    USDR_LL_LOG(dev, "XDEV", USDR_LOG_NOTE, "RX filter calibration: the RX LO was stepped for the test; the RX A / B alignment has to be done again\n");
    return (check_only || all_ok) ? 0 : -ERANGE;
}

// ---------------------------------------------------------------------------------------------------------------------
// TX filter calibration
//
// The TX filter is the ladder up to 32 MHz of bandwidth, the high band biquad above (lms7002_tx_lpf). The TX baseband
// (current amplifier, filter, real pole stage) is brought to 3 dB down at the same corner as the RX chain,
// 0.8 of the bandwidth, with the capacitors of the TBB (CCAL_LPFLAD_TBB, about 1.5 % a step) and nothing else: they don't
// move the gain or the DC, the resistors do.
// It is read with the tools of the RX filter calibration through the baseband loopback of the channel: the TX DC test
// signal moved to the test frequency by the TXTSP mixer (at the DAC rate, before the filter), the TBB output into the
// PGA of the same RX channel (the RX filters out of it), the RXTSP mixer and the FPGA capture as for RX. On xSDR that
// reads the corners of the ladder as the RF output does within 2 %, and the ones of the biquad 4 .. 6 % higher than
// the RF output, which rolls off by itself from about 40 MHz. No LO is used, the RF part stays as it is with the pad at
// its highest loss.
enum {
    TXLPF_C0 = 54,             // the capacitors go as CCAL + 54 (see lms7002m_tbb_lpf_def())
    TXLPF_S5_K0 = 54,          // the corner with the real pole on as RCAL_LPFS5 + 55, the code here being RCAL_LPFS5 + 1
};

struct txlpf_res {
    struct lms7002_tx_lpf set, was;
    bool ok;                   // the search ended where it should
    bool at_end;               // the capacitors are at the end of their range and still away from 3 dB down
    double before, at;         // dB at the corner before anything was changed, and where the search ended
    double shape[4];           // dB at 1/4, 1/2, 3/4 of the corner and at the corner
    double hd2, hd3;           // of the test tone, dBc
    double lin, lin_step;      // change of the corner reading for a test tone lin_step dB lower
};

static const char* _txlpf_path_name(unsigned path)
{
    return (path == TBB_LAD) ? "ladder" : (path == TBB_HBF) ? "high band biquad" : "no filter";
}

// The TX of channel ch alone sends the test signal into its own RX through the baseband loopback
static int _xsdr_txlpf_source(xsdr_dev_t *d, struct lpf_ctx *c, unsigned ch)
{
    lms7002m_state_t *lms = &d->base.lmsstate;
    int res = 0;

    c->ch = ch;
    res = res ? res : lms7002m_mac_set(lms, (ch == 0) ? LMS7_CH_B : LMS7_CH_A);
    res = res ? res : lms7002m_xxtsp_gen(lms, LMS_TXTSP, XXTSP_DC, 0, 0);
    res = res ? res : lms7002m_mac_set(lms, ch + 1);
    res = res ? res : lms7002m_rbb_path(lms, RBB_BYP, RBB_MODE_LOOPBACK);
    res = res ? res : _xsdr_rxal_gain(d, &c->al, 0, LPF_PGA);
    res = res ? res : _xsdr_lpf_dc(d, c, 0x2000);
    res = res ? res : usleep(5000);
    return res;
}

// The TX baseband of channel c->ch. With tune: where it is at the corner, and unless check_only the capacitors for
// 3 dB down there. Without: what it does under the corner
static int _xsdr_txlpf_channel(xsdr_dev_t *d, struct lpf_ctx *c, bool tune, bool check_only, struct txlpf_res *r)
{
    lms7002m_state_t *lms = &d->base.lmsstate;
    struct lpf_tone t;
    const double fc = LMS7002_RX_LPF_CORNER(r->set.bw);
    int res = 0;

    int m_ref = (int)floor(fc / 16 / c->bin);
    if (m_ref < 1)
        m_ref = 1;

    res = res ? res : lms7002m_mac_set(lms, c->ch + 1);
    res = res ? res : lms7002m_tx_lpf_write(&d->base, &r->set, true);
    res = res ? res : _xsdr_lpf_level(d, c, m_ref, &t);
    if (tune) {
        res = res ? res : _xsdr_lpf_corner(d, c, fc, t.amp, -3, NULL, NULL, &r->before, NULL);
        r->at = r->before;
        if (!check_only) {
            // The capacitors, or the resistor of the real pole stage when it is on
            const struct lpf_knob caps = { &r->set.lpf.c, 0, 31, TXLPF_C0, -1 };
            const struct lpf_knob pole = { &r->set.lpf.s5, 1, 256, TXLPF_S5_K0, +1 };
            res = res ? res : _xsdr_lpf_search(d, c, &r->set.lpf, r->set.lpf.s5 ? &pole : &caps, 0, 0, fc, t.amp, NULL, &r->at, &r->at_end, &r->ok);
        }
    } else if (!res) {
        r->hd2 = t.hd2;
        r->hd3 = t.hd3;
        res = _xsdr_lpf_check(d, c, m_ref, fc, &t, r->shape, &r->lin, &r->lin_step);
    }
    return res;
}

int xsdr_tx_lpf_calibrate(xsdr_dev_t *d, unsigned chmask, bool check_only, bool pole)
{
    lldev_t dev = d->base.lmsstate.dev;
    lms7002m_state_t *lms = &d->base.lmsstate;
    struct lpf_ctx c;
    struct txlpf_res r[2];
    int res = 0, res2;
    const uint64_t ts0 = clock_get_time();

    // Read through the RX of the same channel
    chmask &= (d->base.tx_run[0] && d->base.rx_run[0] ? 1u : 0) | (d->base.tx_run[1] && d->base.rx_run[1] ? 2u : 0);
    if (chmask == 0 || d->siso_sdr_active_rx || d->base.cgen_clk == 0 || d->base.rxcgen_div == 0 || d->base.txcgen_div == 0 ||
        d->base.rxtsp_div == 0) {
        USDR_LL_LOG(dev, "XDEV", USDR_LOG_WARNING, "TX filter calibration needs the TX and the RX of the channel running\n");
        return -EINVAL;
    }

    const double fs_adc = (double)d->base.cgen_clk / d->base.rxcgen_div;
    memset(&c, 0, sizeof(c));
    memset(r, 0, sizeof(r));
    c.tx = true;
    c.fs_dac = (double)d->base.cgen_clk / d->base.txcgen_div;
    c.bins_adc = LPF_WORDS * d->base.rxtsp_div;
    c.bin = fs_adc / c.bins_adc;
    c.sgn_cap = 1;
    c.sgn_nco = 1;
    c.both_sides = true;
    c.al.rxrate = fs_adc / d->base.rxtsp_div;

    for (unsigned ch = 0; ch < 2; ch++) {
        r[ch].set = d->base.tx_lpf[ch];
        r[ch].was = d->base.tx_lpf[ch];
        r[ch].ok = true;
        if (!(chmask & (1u << ch)))
            continue;

        const unsigned bw = r[ch].set.bw;
        if (bw == 0 || r[ch].set.path == TBB_BYP) {
            USDR_LL_LOG(dev, "XDEV", USDR_LOG_WARNING, "TX filter calibration %c: no filter is in use at a bandwidth of %.1f MHz\n", 'A' + ch, bw / 1e6);
            return -EINVAL;
        }
        // The real pole stage on below what the ladder reaches, or off again
        if (!check_only && (pole || r[ch].set.lpf.s5)) {
            if (!pole || lms7002m_tbb_lpf_pole_def(bw, &r[ch].set.lpf) != 0) {
                if (pole) {
                    USDR_LL_LOG(dev, "XDEV", USDR_LOG_WARNING, "TX filter calibration %c: the real pole is for bandwidths under %.1f MHz; %.2f MHz takes the ladder alone\n",
                                'A' + ch, LMS7002M_TBB_POLE_MAX / 1e6, bw / 1e6);
                }
                lms7002m_tx_lpf_def(bw, &r[ch].set);
            }
        }
        // The reference low against the corner, the corner within what the aliases cover and away from the DAC rate
        if (c.bin > LMS7002_RX_LPF_CORNER(bw) / 4 || bw * 1.2 > fs_adc * 6 || bw * 1.2 > c.fs_dac / 3) {
            USDR_LL_LOG(dev, "XDEV", USDR_LOG_WARNING, "TX filter calibration %c: a bandwidth of %.2f MHz can't be measured at an LML rate of %.2f MHz, ADC %.2f MHz, DAC %.2f MHz\n",
                        'A' + ch, bw / 1e6, c.al.rxrate / 1e6, fs_adc / 1e6, c.fs_dac / 1e6);
            return -EINVAL;
        }
    }

    res = xsdr_tsp_bist_wait(d);
    res = res ? res : _xsdr_rxal_save(d, &c.al);
    if (res)
        return res;

    // Both TSP bypassed, the RF output of TX down as far as the pad goes
    res = res ? res : lms7002m_mac_set(lms, LMS7_CH_AB);
    res = res ? res : lms7002m_xxtsp_bypass(lms, LMS_TXTSP, true);
    res = res ? res : lms7002m_xxtsp_bypass(lms, LMS_RXTSP, true);
    res = res ? res : lms7002m_trf_pad_raw(lms, 3, 31, 31);

    for (unsigned ch = 0; ch < 2 && !res; ch++) {
        if (!(chmask & (1u << ch)))
            continue;

        res = res ? res : _xsdr_txlpf_source(d, &c, ch);
        res = res ? res : lms7002m_mac_set(lms, ch + 1);
        res = res ? res : lms7002m_tx_lpf_write(&d->base, &r[ch].set, true);
        if (!res && c.meas == 0)
            res = _xsdr_lpf_signs(d, &c);
        res = res ? res : _xsdr_txlpf_channel(d, &c, true, check_only, &r[ch]);
    }

    // As for the RX filter: the two channels are alike, and the mean keeps them together
    if (!res && !check_only && chmask == 3 && r[0].set.bw == r[1].set.bw && (r[0].set.lpf.s5 != 0) == (r[1].set.lpf.s5 != 0)) {
        r[0].set.lpf.c = r[1].set.lpf.c = (r[0].set.lpf.c + r[1].set.lpf.c + 1) / 2;
        r[0].set.lpf.s5 = r[1].set.lpf.s5 = (r[0].set.lpf.s5 + r[1].set.lpf.s5 + 1) / 2;
    }
    for (unsigned ch = 0; ch < 2 && !res; ch++) {
        if (!(chmask & (1u << ch)))
            continue;

        res = res ? res : _xsdr_txlpf_source(d, &c, ch);
        res = res ? res : _xsdr_txlpf_channel(d, &c, false, check_only, &r[ch]);
    }

    // Back to the mode the channels were in, with the new filter
    res2 = _xsdr_rxal_restore(d, &c.al);
    res = res ? res : res2;
    for (unsigned ch = 0; ch < 2; ch++) {
        if (!res && !check_only && (chmask & (1u << ch))) {
            res2 = lms7002m_tx_lpf_cal_put(&d->base, ch, &r[ch].set);
            res = res ? res : res2;
        }
        res2 = lms7002m_mac_set(lms, ch + 1);
        res2 = res2 ? res2 : (d->base.tx_run[ch] ? lms7002m_tbb_bandwidth(&d->base, r[ch].was.bw, false) : 0);
        res2 = res2 ? res2 : lms7002m_xxtsp_cmix(lms, LMS_TXTSP, d->base.tx_dsp[ch].set ? (int32_t)d->base.tx_dsp[ch].value : 0);
        res2 = res2 ? res2 : lms7002m_xxtsp_cmix(lms, LMS_RXTSP, d->base.rx_dsp[ch].set ? (int32_t)d->base.rx_dsp[ch].value : 0);
        res = res ? res : res2;
    }
    res2 = lms7002m_mac_set(lms, LMS7_CH_AB);
    res2 = res2 ? res2 : lms7002m_xxtsp_bypass(lms, LMS_TXTSP, false);
    res2 = res2 ? res2 : lms7002m_xxtsp_bypass(lms, LMS_RXTSP, false);
    res = res ? res : res2;

    const double secs = (double)(clock_get_time() - ts0) / LPF_CLOCK_HZ;
    if (res) {
        USDR_LL_LOG(dev, "XDEV", USDR_LOG_WARNING, "TX filter calibration failed: %d%s (%u captures, %.1f s)\n", res,
                    res == -ENOLINK ? ": no test tone through the loopback" : res == -ERANGE ? ": a reading out of the range of the ADC or lost in the noise" : "",
                    c.meas, secs);
        return res;
    }

    bool all_ok = true;
    for (unsigned ch = 0; ch < 2; ch++) {
        if (!(chmask & (1u << ch)))
            continue;

        const struct txlpf_res *q = &r[ch];
        USDR_LL_LOG(dev, "XDEV", USDR_LOG_INFO, "TX filter %s %c: bandwidth %.2f MHz (%s%s), corner %.2f MHz: %.1f / %.1f / %.1f dB at 1/4, 1/2 and 3/4 of the corner, %.1f dB at the corner (was %.1f); C %u -> %u, R %u, real pole %d -> %d\n",
                    check_only ? "check" : "calibration", 'A' + ch, q->set.bw / 1e6, _txlpf_path_name(q->set.path), q->set.lpf.s5 ? " and real pole" : "",
                    LMS7002_RX_LPF_CORNER(q->set.bw) / 1e6, q->shape[0], q->shape[1], q->shape[2], q->shape[3], q->before, q->was.lpf.c, q->set.lpf.c, q->set.lpf.r,
                    (int)q->was.lpf.s5 - 1, (int)q->set.lpf.s5 - 1);
        USDR_LL_LOG(dev, "XDEV", USDR_LOG_INFO, "TX filter %s %c: test tone HD2 %.0f dBc, HD3 %.0f dBc; the corner reading moves by %.2f dB with the tone %.0f dB lower\n",
                    check_only ? "check" : "calibration", 'A' + ch, q->hd2, q->hd3, q->lin, q->lin_step);
        if (!check_only && q->at_end) {
            // As far as the filter goes: kept, not a failure
            USDR_LL_LOG(dev, "XDEV", USDR_LOG_WARNING, "TX filter calibration %c: %s at the end of the range (C %u, R %u, real pole %d) and %.1f dB down at the corner%s\n",
                        'A' + ch, q->set.lpf.s5 ? "the real pole is" : "the capacitors are", q->set.lpf.c, q->set.lpf.r, (int)q->set.lpf.s5 - 1, -q->at,
                        (!q->set.lpf.s5 && q->set.bw < LMS7002M_TBB_POLE_MAX) ? "; the ladder doesn't go lower, \"txlpfpole\" takes the real pole for it" : "");
        } else if (!check_only && !q->ok) {
            USDR_LL_LOG(dev, "XDEV", USDR_LOG_WARNING, "TX filter calibration %c: the search ended away from 3 dB down; the nearest setting is kept\n", 'A' + ch);
            all_ok = false;
        }
    }
    USDR_LL_LOG(dev, "XDEV", USDR_LOG_INFO, "TX filter %s: %u captures, %.1f s\n", check_only ? "check" : "calibration", c.meas, secs);
    return (check_only || all_ok) ? 0 : -ERANGE;
}

// Modification tables
//       | RXLO | TXLO | Feedback band from | RXnco | TXgen/nco |
// RXLO  |  -   |  -   |          -         |   -   |     -     |
// RXIMB |  -   |  X   |    TX band to RX   |   X   |     X     |
// TXLO  |  X   |  -   |    RX band to TX   |   X   |     X     |
// TXIMB |  X   |  -   |    RX band to TX   |   X   |     X     |


int xsdr_calibrate(xsdr_dev_t *d, unsigned channel, unsigned param, int* sarray)
{
    int res = 0;
    struct calibrate_ops cops;
    bool norestore = (param & XSDR_DONT_SETBACK) == XSDR_DONT_SETBACK;
    bool externallb = (param & XSDR_CAL_EXT_FB) == XSDR_CAL_EXT_FB;
    uint8_t old_dsp_rxcfg = d->dsp_rxcfg;
    uint8_t old_dsp_txcfg = d->dsp_txcfg;
    uint8_t old_rx_lna = d->base.rx_rfic_path;
    uint8_t old_tx_lna = d->base.tx_rfic_path;
    uint8_t tx_loss[2] = { d->base.tx_loss[0] , d->base.tx_loss[1] };
    uint8_t gc_corr[2] = { d->base.lmsstate.reg_tbb_gc_corr[0], d->base.lmsstate.reg_tbb_gc_corr[1] };
    lldev_t dev = d->base.lmsstate.dev;
    if (channel > 1) {
        return -EINVAL;
    }

    unsigned tx_lo = d->base.tx_lo;
    unsigned rx_lo = d->base.rx_lo;
    unsigned rx_rfic_lna = d->base.lmsstate.rfe[channel].path;
    unsigned tx_rfic_band = d->base.lmsstate.trf[channel].path;
    bool tx_run = d->base.tx_run[0] || d->base.tx_run[1];

    d->meas_cnt = 1; //One extra measurement for stability

    if (sarray) {
        memset(sarray, 0, sizeof(int) * 8);
    }

    res = (res) ? res : xsdrcal_init_calibrate(d, &cops, channel);
    res = (res) ? res : lms7002m_mac_set(&d->base.lmsstate, channel == 0 ? LMS7_CH_A : LMS7_CH_B);
    if (res)
        return res;

    if (param & (XSDR_CAL_TXLPF | XSDR_CAL_TXLPF_CHECK)) {
        res = xsdr_tx_lpf_calibrate(d, (param & XSDR_CAL_ALLCH) ? 3 : (1u << channel), (param & XSDR_CAL_TXLPF) == 0,
                                    (param & XSDR_CAL_TXLPF_POLE) != 0);
        if (res || (param & (XSDR_CAL_RXLPF | XSDR_CAL_RXLPF_CHECK | XSDR_CAL_RXLO | XSDR_CAL_TXLO | XSDR_CAL_RXIQIMB | XSDR_CAL_TXIQIMB)) == 0)
            return res;
    }
    if (param & (XSDR_CAL_RXLPF | XSDR_CAL_RXLPF_CHECK)) {
        // First: the corrections below are for the filter that is there when they are found
        res = xsdr_rx_lpf_calibrate(d, (param & XSDR_CAL_ALLCH) ? 3 : (1u << channel), (param & XSDR_CAL_RXLPF) == 0);
        if (res || (param & (XSDR_CAL_RXLO | XSDR_CAL_TXLO | XSDR_CAL_RXIQIMB | XSDR_CAL_TXIQIMB)) == 0)
            return res;
        res = lms7002m_mac_set(&d->base.lmsstate, channel == 0 ? LMS7_CH_A : LMS7_CH_B);
        if (res)
            return res;
    }

    if ((param & XSDR_CAL_RXLO) && (rx_lo > 0)) {
        USDR_LL_LOG(dev, "LMS7", USDR_LOG_INFO, "------------------ Calibration RXLO(%c) ------------------\n", 'A' + channel);

        // Do not touch anything since it may affect optimal I/Q correction values
        // Turn OFF digital RX LO cancellation in RSP
        res = (res) ? res : xsdrcal_set_nco_offset(d, channel, 0);
        res = (res) ? res : lms7002m_rxtsp_dc_corr(&d->base.lmsstate, true, 0);
        res = (res) ? res : calibrate_rxlo(&cops);

        if (!norestore) {
            res = (res) ? res : lms7002m_rxtsp_dc_corr(&d->base.lmsstate, false, 7);
        }

        if (res)
            return res;

        if (sarray) {
            sarray[ 2 * 0 + 0] = cops.i;
            sarray[ 2 * 0 + 1] = cops.q;
        }
    }

    if ((param & (XSDR_CAL_TXLO | XSDR_CAL_RXIQIMB | XSDR_CAL_TXIQIMB)) == 0) {
        if (norestore)
            return 0;

        //goto restore_rxcfg;
    }

    res = xsdr_tx_antennat_port_cfg(d, channel == 0 ? 1 : 2);
    res = (res) ? res : lms7002m_mac_set(&d->base.lmsstate, channel == 0 ? LMS7_CH_A : LMS7_CH_B);
    if (res)
        return res;

    if ((param & XSDR_CAL_RXIQIMB) && (rx_lo > 0)) {
        // TODO if TX was disabled enable TX
        USDR_LL_LOG(dev, "LMS7", USDR_LOG_INFO, "------------------ Calibration RXIQIMB(%c) ------------------\n", 'A' + channel);
        if (!tx_run) {
            res = res ? res : xsdr_prepare(d, true, true);
            res = res ? res : lms7002m_tbb_bandwidth(&d->base, cops.rxsamplerate, false);
            res = res ? res : usleep(75000);
        }
        if (!externallb) {
            res = (res) ? res : _xsdr_path_lb(d, rx_rfic_lna, tx_rfic_band, channel, true);
        }
        // At the PGA gain of XSDR_RXIQIMB_PGA, the user's gain back after it whatever happened
        const int user_pga = d->base.lmsstate.rbb[channel].pga;
        res = res ? res : lms7002m_mac_set(&d->base.lmsstate, channel == 0 ? LMS7_CH_A : LMS7_CH_B);
        res = res ? res : lms7002m_rbb_pga(&d->base.lmsstate, 10 * XSDR_RXIQIMB_PGA);
        res = res ? res : usleep(1000);
        res = (res) ? res : calibrate_rxiqimb(&cops);
        int res_pga = lms7002m_mac_set(&d->base.lmsstate, channel == 0 ? LMS7_CH_A : LMS7_CH_B);
        res_pga = res_pga ? res_pga : lms7002m_rbb_pga(&d->base.lmsstate, 10 * user_pga);
        res = res ? res : res_pga;

        if (tx_lo) {
            res = (res) ? res : lms7002m_sxx_tune(&d->base.lmsstate, SXX_TX, d->base.fref, tx_lo, false);
        } else {
            // Looks like TX was off, turn it off
            res = (res) ? res : lms7002m_sxx_disable(&d->base.lmsstate, SXX_TX);
        }
        if (!tx_run) {
            res = xsdr_prepare(d, true, false);
        }
        if (res) {
            USDR_LL_LOG(dev, "LMS7", USDR_LOG_WARNING, " RXIQIMB failed: res=%d\n", res);
            return res;
        }
        if (sarray) {
            sarray[ 2 * 2 + 0] = cops.i;
            sarray[ 2 * 2 + 1] = cops.q;
        }
    }

    if ((param & (XSDR_CAL_TXLO | XSDR_CAL_TXIQIMB)) && (tx_lo > 0)) {
        if (!externallb) {
            res = (res) ? res :  _xsdr_path_lb(d, rx_rfic_lna, tx_rfic_band, channel, false);
        }
        if (rx_lo == 0) {
            // No RBB[0] was set; defaulting to current rx samplerate 1000000
            ///////////////////////////////////////////////////////////////////////////////// HACK!!!!!!!!!!!!!!!!!
            res = (res) ? res : lms7002m_rbb_bandwidth(&d->base, 1000000, false);
            res = res ? res : usleep(750000); // Since RX wasn't active we need time to bring power
        }
        if (res)
            return res;

        if (param & XSDR_CAL_TXLO) {
            USDR_LL_LOG(dev, "LMS7", USDR_LOG_INFO, "------------------ Calibration TXLO(%c) ------------------\n", 'A' + channel);
            res = (res) ? res : calibrate_txlo(&cops);
            if (res) {
                USDR_LL_LOG(dev, "LMS7", USDR_LOG_WARNING, " TXLO failed: res=%d\n", res);
                return res;
            }
            if (sarray) {
                sarray[ 2 * 1 + 0] = cops.i;
                sarray[ 2 * 1 + 1] = cops.q;
            }
        }

        if (param & XSDR_CAL_TXIQIMB) {
            USDR_LL_LOG(dev, "LMS7", USDR_LOG_INFO, "------------------ Calibration TXIQIMB(%c) ------------------\n", 'A' + channel);
            res = (res) ? res : calibrate_txiqimb(&cops);
            if (res) {
                if (res == -ENAVAIL) {
                    cops.i = 0;
                    cops.q = 0;
                    res = 0;
                } else {
                    USDR_LL_LOG(dev, "LMS7", USDR_LOG_WARNING, " TXIQIMB failed: res=%d\n", res);
                    return res;
                }
            }
            if (sarray) {
                sarray[ 2 * 3 + 0] = cops.i;
                sarray[ 2 * 3 + 1] = cops.q;
            }
        }

        if (!norestore) {
            if (rx_lo > 0) {
                res = (res) ? res : lms7002m_sxx_tune(&d->base.lmsstate, SXX_RX, d->base.fref, rx_lo, false);
            } else {
                res = (res) ? res : lms7002m_sxx_disable(&d->base.lmsstate, SXX_RX);
            }
            if (res) {
                USDR_LL_LOG(dev, "LMS7", USDR_LOG_WARNING, "restore configuration failed: res=%d\n", res);
                return res;
            }
        }
    }
    if (norestore)
        goto restore_rxcfg;

    USDR_LL_LOG(dev, "LMS7", USDR_LOG_INFO, "Calibration: restoring RXPATH=%d TXPATH=%d TXCFG=%d RXCFG=%d\n",
             old_rx_lna, old_tx_lna, old_dsp_txcfg, old_dsp_rxcfg);

    // Restore individual PAD attenuation
    if ((old_dsp_txcfg & 0x1) == 0) {
        res = res ? res : lms7002m_mac_set(&d->base.lmsstate, LMS7_CH_A);
        res = res ? res : lms7002m_trf_gain(&d->base.lmsstate, TRF_GAIN_PAD, -10 * tx_loss[0], NULL);
        res = res ? res : lms7002m_xxtsp_cmix(&d->base.lmsstate, LMS_TXTSP, d->base.tx_dsp[0].set ? d->base.tx_dsp[0].value : 0);
        res = res ? res : lms7002m_xxtsp_cmix(&d->base.lmsstate, LMS_RXTSP, d->base.rx_dsp[0].set ? d->base.rx_dsp[0].value : 0);
    }
    if ((old_dsp_txcfg & 0x2) == 0) {
        res = res ? res : lms7002m_mac_set(&d->base.lmsstate, LMS7_CH_B);
        res = res ? res : lms7002m_trf_gain(&d->base.lmsstate, TRF_GAIN_PAD, -10 * tx_loss[1], NULL);
        res = res ? res : lms7002m_xxtsp_cmix(&d->base.lmsstate, LMS_TXTSP, d->base.tx_dsp[1].set ? d->base.tx_dsp[1].value : 0);
        res = res ? res : lms7002m_xxtsp_cmix(&d->base.lmsstate, LMS_RXTSP, d->base.rx_dsp[1].set ? d->base.rx_dsp[1].value : 0);
    }
    res = (res) ? res : lms7002m_mac_set(&d->base.lmsstate, LMS7_CH_AB);
    res = (res) ? res : xsdr_rfic_rfe_set_path(d, old_rx_lna);
    res = (res) ? res : xsdr_rfic_tfe_set_path(d, old_tx_lna);
    res = (res) ? res : xsdr_tx_antennat_port_cfg(d, old_dsp_txcfg);
    res = (res) ? res : lms7002m_mac_set(&d->base.lmsstate, channel == 0 ? LMS7_CH_A : LMS7_CH_B);
    if (gc_corr[channel] != d->base.lmsstate.reg_tbb_gc_corr[channel]) {
        res = (res) ? res : lms7002m_tbb_gain(&d->base.lmsstate, gc_corr[channel]);
    }
    res = (res) ? res : lms7002m_update_bandwidth(&d->base, true, d->s_txrate / d->s_tx_int, true);
    res = (res) ? res : lms7002m_update_bandwidth(&d->base, false, d->s_rxrate / d->s_rx_dec, true);

restore_rxcfg:
    res = (res) ? res : xsdrcal_set_tx_testsig(d, channel, 0, UINT_MAX);

    return res;
}

int xsdr_gettemp(xsdr_dev_t *d, int* temp256)
{
    if (d->new_rev) {
        return tmp114_temp_get(d->base.lmsstate.dev, 0, I2C_BUS_TMP_114, temp256);
    } else {
        return tmp108_temp_get(d->base.lmsstate.dev, 0, I2C_BUS_TMP_108, temp256);
    }
}

int xsdr_gettemp_id(xsdr_dev_t *d, int* id)
{
    if (d->new_rev) {
        return tmp114_devid_get(d->base.lmsstate.dev, 0, I2C_BUS_TMP_114, id);
    } else {
        return tmp108_temp_get(d->base.lmsstate.dev, 0, I2C_BUS_TMP_108, id);
    }
}

int xsdr_trim_dac_vctcxo(xsdr_dev_t *d, uint16_t val)
{
    if (d->new_rev) {
        return -ENOTSUP;
    } else if (d->dac_old_r5) {
        return _dac_x0501_set_reg(d->base.lmsstate.dev, 0, DAC, val);
    } else {
        return _dac_mcp4725_set_vout(d->base.lmsstate.dev, 0, val);
    }
}



