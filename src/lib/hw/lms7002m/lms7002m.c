// Copyright (c) 2023-2024 Wavelet Lab
// SPDX-License-Identifier: MIT

#include "lms7002m.h"
#include "def_lms7002m.h"

#include <usdr_logging.h>

#include <string.h>
#include <math.h>


#define CLAMP(x, mi, ma) ((x) < (mi) ? (mi) : (x) > (ma) ? (ma) : (x))

#define STATIC_ASSERT(COND, MSG) typedef char static_assertion_##MSG[(COND)?1:-1]

// Sanity checks
// STATIC_ASSERT(RFE_LNAH == 0, RFE_LNAH_RIGHT);

enum sxx_vco_params {
    SXX_VCOL_MIN = 1900000000U,
    SXX_VCOL_MAX = 2611000000U,

    SXX_VCOM_MIN = 2481000000U,
    SXX_VCOM_MAX = 3377000000U,

    SXX_VCOH_MIN = 3153000000U,
    SXX_VCOH_MAX = 3999000000U,
};

enum cgen_vco_params {
    CGEN_VCO_MIN = 2000000000U,
    CGEN_VCO_MAX = 2700000000U,
    CGEN_VCO_MID = CGEN_VCO_MIN / 2 + CGEN_VCO_MAX / 2,

    CGEN_OUT_DIV_MIN = 2,
    CGEN_OUT_DIV_MAX = 512,
};

typedef int (*lms7002m_trim_vco_func_t)(lms7002m_state_t*, int);

struct pll_cfg {
    unsigned nint;
    unsigned frac;
};


static int lms7002m_spi_post(lms7002m_state_t* obj, uint32_t* regs, unsigned count)
{
    int res;
    for (unsigned i = 0; i < count; i++) {
        res = lowlevel_spi_tr32(obj->dev, obj->subdev, obj->lsaddr, regs[i], NULL);
        if (res)
            return res;

        USDR_LOG("7002", USDR_LOG_NOTE, "%d/%d reg wr [mac:%d] %08x\n", i, count,
                 GET_LMS7002M_LML_0X0020_MAC(obj->reg_amac),
                 regs[i]);

        if (((regs[i] >> 16) & 0x7fff) == LML_0x0020) {
            obj->reg_amac = regs[i];
        }
    }

    return 0;
}

static int lms7002m_spi_rd(lms7002m_state_t* obj, uint16_t addr, uint16_t* data)
{
    uint32_t rd;
    int res = lowlevel_spi_tr32(obj->dev, obj->subdev, obj->lsaddr, ((unsigned)addr << 16), &rd);
    if (res)
        return res;

    USDR_LOG("7002", USDR_LOG_NOTE, "reg rd %04x => %04x\n", addr, rd & 0xffff);
    *data = (uint16_t)rd;
    return 0;
}

// Reset values of the TIA feedback and compensation, and of its feedback resistor trim, which is left alone
#define LMS7002M_RFB_TIA_RESET 13
static const struct lms7002m_tia_comp s_tia_comp_reset = LMS7002M_TIA_COMP_RESET;

int lms7002m_create(lldev_t dev, unsigned subdev, unsigned lsaddr,
                    uint32_t lms_ldo_mask,
                    bool txrx_clk,
                    lms7002m_state_t* out)
{
    int res;
    uint16_t ver;
    out->dev = dev;
    out->subdev = subdev;
    out->lsaddr = lsaddr;

    uint32_t reset_regs[] = {
        MAKE_LMS7002M_LML_0x0020(0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, LMS7_CH_AB),
        MAKE_LMS7002M_LML_0x0020(1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, LMS7_CH_AB),

        MAKE_LMS7002M_LML_0x002E(0), //Enable MIMO, this bit only hardwires MAC[1]
        MAKE_LMS7002M_REG_WR(LDO_0x0092, lms_ldo_mask >> 0),
        MAKE_LMS7002M_REG_WR(LDO_0x0093, lms_ldo_mask >> 16),
        MAKE_LMS7002M_LDO_0x0095( 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 ),
        MAKE_LMS7002M_LDO_0x0096( 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 ),
        MAKE_LMS7002M_LDO_0x00A6( 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1),
//        MAKE_LMS7002M_XBUF_0x0085( 1, 1, 0, 0, 1, 1, 0, 0, 1 ),
        MAKE_LMS7002M_XBUF_0x0085( 1, 1, 0, 0, txrx_clk ? 1 : 0, txrx_clk ? 1 : 0, 0, 0, 1 ),

        // Disable RF
        MAKE_LMS7002M_AFE_0x0082(0, AFE_0X0082_MODE_INTERLEAVE_AFE_2ADCS, AFE_0X0082_MUX_AFE_1_MUXOFF, AFE_0X0082_MUX_AFE_2_MUXOFF,
                                 1, 1, 1, 1, 1, 0),
    };

    res = lms7002m_spi_post(out, reset_regs, SIZEOF_ARRAY(reset_regs));
    if (res)
        return res;

    res = lms7002m_spi_rd(out, LML_0x002F, &ver);
    if (res)
        return res;

    USDR_LOG("7002", USDR_LOG_INFO, "LMS7002M VER:%d REV:%d MASK:%d",
             GET_LMS7002M_LML_0X002F_VER(ver),
             GET_LMS7002M_LML_0X002F_REV(ver),
             GET_LMS7002M_LML_0X002F_MASK(ver));

    if (GET_LMS7002M_LML_0X002F_VER(ver) != 7)
        return -ENODEV;
    if (GET_LMS7002M_LML_0X002F_REV(ver) != 1)
        return -ENODEV;


    out->reg_mac = reset_regs[1];
    out->chip_mask = (uint8_t)GET_LMS7002M_LML_0X002F_MASK(ver);
    out->rp_calib = LMS7002M_RP_CALIB_RESET;

    memset(out->rfe, 0, sizeof(out->rfe));
    memset(out->rbb, 0, sizeof(out->rbb));
    memset(out->tbb, 0, sizeof(out->tbb));
    memset(out->trf, 0, sizeof(out->trf));
    out->tx_analog_off[0] = out->tx_analog_off[1] = false;
    out->rxen[0] = out->rxen[1] = false;
    out->txen[0] = out->txen[1] = false;
    // The TBB the chip has after reset: on, the high band filter powered
    out->tbb[0].path = out->tbb[1].path = TBB_HBF;
    out->tbb[0].mode = out->tbb[1].mode = TBB_MODE_NORMAL;
    out->tbb[0].ccal = out->tbb[1].ccal = LMS7002M_TBB_CCAL_RESET;

    out->reg_en_dir[0] = out->reg_en_dir[1] = 0;
    out->reg_rxtsp_dscpcfg[0] = out->reg_rxtsp_dscpcfg[1] = 0;
    out->reg_rxtsp_dscmode[0] = out->reg_rxtsp_dscmode[1] = 0;
    out->reg_rxtsp_hbdo_iq[0] = out->reg_rxtsp_hbdo_iq[1] = 0;
    out->reg_txtsp_dscpcfg[0] = out->reg_txtsp_dscpcfg[1] = 0;
    out->reg_txtsp_dscmode[0] = out->reg_txtsp_dscmode[1] = 0;
    out->reg_txtsp_hbdo_iq[0] = out->reg_txtsp_hbdo_iq[1] = 0;

    // The gains the chip has after reset: G_LNA_RFE 15 and G_TIA_RFE 3 (both 0 dB), G_RXLOOPB_RFE 0, G_PGA_RBB 11
    out->rfe[0].tia = out->rfe[1].tia = 3;
    out->rfe[0].lna = out->rfe[1].lna = 15;
    out->rbb[0].pga = out->rbb[1].pga = 11;
    for (unsigned i = 0; i < 2; i++) {
        for (unsigned g = 0; g < 4; g++) {
            out->tia_comp[i][g] = s_tia_comp_reset;
        }
        out->tia_ict[i] = LMS7002M_ICT_TIAMAIN_RESET;
    }

    out->reg_tbb_gc_corr[0] = 0;
    out->reg_tbb_gc_corr[1] = 0;
    out->reg_tbb_gc[0] = 12;
    out->reg_tbb_gc[1] = 12;
    return 0;
}

int lms7002m_destroy(lms7002m_state_t *m)
{
    m->reg_en_dir[0] = 0;
    m->reg_en_dir[1] = 0;
    m->rxen[0] = m->rxen[1] = false;
    m->txen[0] = m->txen[1] = false;

    uint32_t regs[2 * 2 + 1], j = 0;
    for (unsigned i = 0; i < 2; i++) {
        uint16_t mac = m->reg_mac;
        SET_LMS7002M_LML_0X0020_MAC(mac, i + 1);

        regs[j++] = MAKE_LMS7002M_REG_WR(LML_0x0020, mac);
        regs[j++] = MAKE_LMS7002M_REG_WR(SXX_0x0124, m->reg_en_dir[i]);
    };
    regs[j++] = MAKE_LMS7002M_AFE_0x0082(4,
                                         AFE_0X0082_MODE_INTERLEAVE_AFE_2ADCS,
                                         AFE_0X0082_MUX_AFE_1_MUXOFF,
                                         AFE_0X0082_MUX_AFE_2_MUXOFF,
                                         1,
                                         1,
                                         1,
                                         1,
                                         1,
                                         0);

    return lms7002m_spi_post(m, regs, j);
}


static struct pll_cfg _pll_calc(unsigned fref, unsigned vco)
{
    struct pll_cfg res;
    res.nint = vco / fref;
    res.frac = (vco - res.nint * fref) * ((uint64_t)1 << 20) / fref;
    return res;
}


int lms7002m_cgen_trim_vco(lms7002m_state_t* m, int vco_cap)
{
    uint16_t reg;
    uint32_t cgen_regs[] = { MAKE_LMS7002M_CGEN_0x008B(15, (unsigned)vco_cap, 0) };
    int res = lms7002m_spi_post(m, cgen_regs, SIZEOF_ARRAY(cgen_regs));
    if (res)
        return res;

    res = lms7002m_spi_rd(m, CGEN_0x008C, &reg);
    if (res)
        return res;

    return (int)((GET_LMS7002M_CGEN_0X008C_VCO_CMPHO(reg) << 1) |
                  GET_LMS7002M_CGEN_0X008C_VCO_CMPLO(reg));
}

int lms7002m_cgen_trim_vco_slow(lms7002m_state_t* m, int vco_cap)
{
    uint16_t reg;
    uint32_t cgen_regs[] = { MAKE_LMS7002M_CGEN_0x008B(15, (unsigned)vco_cap, 0) };
    int res = lms7002m_spi_post(m, cgen_regs, SIZEOF_ARRAY(cgen_regs));
    if (res)
        return res;

    res = lms7002m_spi_rd(m, CGEN_0x008C, &reg);
    if (res)
        return res;

    usleep(1000);

    return (int)((GET_LMS7002M_CGEN_0X008C_VCO_CMPHO(reg) << 1) |
                  GET_LMS7002M_CGEN_0X008C_VCO_CMPLO(reg));
}


int lms7002m_sxx_trim_vco(lms7002m_state_t* m, int vco_cap)
{
    uint16_t reg;
    uint32_t cgen_regs[] = { MAKE_LMS7002M_SXX_0x0121(16, (unsigned)vco_cap, m->temp, 0) };
    int res = lms7002m_spi_post(m, cgen_regs, SIZEOF_ARRAY(cgen_regs));
    if (res)
        return res;

    res = lms7002m_spi_rd(m, SXX_0x0123, &reg);
    if (res)
        return res;

    return (int)((GET_LMS7002M_SXX_0X0123_VCO_CMPHO(reg) << 1) |
                  GET_LMS7002M_SXX_0X0123_VCO_CMPLO(reg));
}

int lms7002m_sxx_trim_vco_slow(lms7002m_state_t* m, int vco_cap)
{
    uint16_t reg;
    uint32_t cgen_regs[] = { MAKE_LMS7002M_SXX_0x0121(16, (unsigned)vco_cap, m->temp, 0) };
    int res = lms7002m_spi_post(m, cgen_regs, SIZEOF_ARRAY(cgen_regs));
    if (res)
        return res;

    usleep(1000);

    res = lms7002m_spi_rd(m, SXX_0x0123, &reg);
    if (res)
        return res;

    return (int)((GET_LMS7002M_SXX_0X0123_VCO_CMPHO(reg) << 1) |
                  GET_LMS7002M_SXX_0X0123_VCO_CMPLO(reg));
}

static int _lms7002m_vco_range(lms7002m_state_t* m, lms7002m_trim_vco_func_t f,
                               unsigned start, uint8_t* phi, uint8_t* plo,
                               const char *name, unsigned extend_range)
{
    int i;
    int lo = 0, hi = -1;
    int res;

    // Using binary search to find lowest range
    if (start > 255) {
        i = 128;
        for (int j = 6; j >= 0; j--) {
            switch ((res = f(m, i))) {
            case LMS7002M_VCO_OK:
            case LMS7002M_VCO_HIGH:
                i -= (1 << j);
                break;
            case LMS7002M_VCO_LOW:
                i += (1 << j);
                break;
            case LMS7002M_VCO_FAIL:
                return -EIO;
            default:
                return res;
            }
        }

        // Backup by one just to be sure we don't miss it
        lo = i;
        if (lo > 255)
            lo = 255;
        i = i - 1 - extend_range;
        if (i < 0)
            i = 0;
    } else {
        i = (int)start;
    }

    unsigned log_s = i;
    unsigned log_b = lo;
    unsigned hi_cnt = 0;
    unsigned r = 0;

    struct vco_ranges {
        uint8_t lo;
        uint8_t hi;
    } ranges[4] = {{ 255, 0}, { 255, 0}, { 255, 0}, { 255, 0}};

    for (; i < 256 && r < 4; i++) {
        res = f(m, i);
        if (res != LMS7002M_VCO_HIGH) {
            hi_cnt = 0;
        }

        switch (res) {
        case LMS7002M_VCO_OK:
            if (ranges[r].lo > i)
                ranges[r].lo = i;
            ranges[r].hi = i;
            break;
        case LMS7002M_VCO_HIGH:
            if (ranges[r].lo <= ranges[r].hi) {
                r++;
            }
            if (hi_cnt > extend_range) {
                goto find_high;
            }
            hi_cnt++;
            break;
        case LMS7002M_VCO_LOW:
            if (ranges[r].lo <= ranges[r].hi) {
                r++;
            }
            break;
        case LMS7002M_VCO_FAIL:
            return -EIO;
        default:
            return res;
        }
    }

find_high:;
    int ldelta = -1;
    int idx = -1;
    for (unsigned p = 0; p < r; p++) {
        int delta = ranges[p].hi - ranges[p].lo;
        if (delta > ldelta) {
            idx = p;
            ldelta = delta;
        }
    }

    USDR_LOG("7002", USDR_LOG_INFO, "%s binary result: %d; Probed range [%d .. %d] => Good ranges %d: [%d; %d] / [%d; %d] / [%d; %d] / [%d; %d] took %d\n",
             name, log_b, log_s, i, r, ranges[0].lo, ranges[0].hi, ranges[1].lo, ranges[1].hi, ranges[2].lo, ranges[2].hi, ranges[3].lo, ranges[3].hi, idx);


    hi = (idx == -1) ? 0   : ranges[idx].hi;
    lo = (idx == -1) ? 255 : ranges[idx].lo;

    *phi = (uint8_t)hi;
    *plo = (uint8_t)lo;
    return 0;
}


int lms7002m_mac_set(lms7002m_state_t* m, unsigned mac)
{
    if (GET_LMS7002M_LML_0X0020_MAC(m->reg_mac) == mac) {
        return 0;
    }

    SET_LMS7002M_LML_0X0020_MAC(m->reg_mac, mac);
    uint32_t regs[] = {
        MAKE_LMS7002M_REG_WR(LML_0x0020, m->reg_mac),
    };
    return lms7002m_spi_post(m, regs, SIZEOF_ARRAY(regs));
}

unsigned lms7002m_mac_get(const lms7002m_state_t* m)
{
    return GET_LMS7002M_LML_0X0020_MAC(m->reg_mac);
}

static bool _lms7002m_check_chan(lms7002m_state_t* m, unsigned idx)
{
    return (GET_LMS7002M_LML_0X0020_MAC(m->reg_mac) & (idx + 1)) ? true : false;
}

static bool _lms7002m_is_none(lms7002m_state_t* m)
{
    return (GET_LMS7002M_LML_0X0020_MAC(m->reg_mac) == LMS7_CH_NONE);
}

// NOTE: the reset bits of 0x0020 are active low, so the two functions below write the value
// that is there already and reset nothing. Real pulses (with TSP configuration put back after
// MRST) were tried on xSDR and changed neither TX alignment nor RX, see
// lms7002m_limelight_l_reset() for the one reset that is needed
int lms7002m_limelight_reset(lms7002m_state_t* m)
{
    uint16_t reg_mac_rst = m->reg_mac;
    SET_LMS7002M_LML_0X0020_LRST_TX_B(reg_mac_rst, 1);
    SET_LMS7002M_LML_0X0020_MRST_TX_B(reg_mac_rst, 1);
    SET_LMS7002M_LML_0X0020_LRST_TX_A(reg_mac_rst, 1);
    SET_LMS7002M_LML_0X0020_MRST_TX_A(reg_mac_rst, 1);
    SET_LMS7002M_LML_0X0020_LRST_RX_B(reg_mac_rst, 1);
    SET_LMS7002M_LML_0X0020_MRST_RX_B(reg_mac_rst, 1);
    SET_LMS7002M_LML_0X0020_LRST_RX_A(reg_mac_rst, 1);
    SET_LMS7002M_LML_0X0020_MRST_RX_A(reg_mac_rst, 1);
    SET_LMS7002M_LML_0X0020_SRST_RXFIFO(reg_mac_rst, 1);
    SET_LMS7002M_LML_0X0020_SRST_TXFIFO(reg_mac_rst, 1);

    uint32_t regs[] = {
        // Reset LML FIFO
        MAKE_LMS7002M_REG_WR(LML_0x0020, reg_mac_rst),
        MAKE_LMS7002M_REG_WR(LML_0x0020, m->reg_mac),
    };

    return lms7002m_spi_post(m, regs, SIZEOF_ARRAY(regs));
}

int lms7002m_limelight_fifo_reset(lms7002m_state_t* m, bool rx, bool tx)
{
    uint16_t reg_mac_rst = m->reg_mac;
    if (rx)
        SET_LMS7002M_LML_0X0020_SRST_RXFIFO(reg_mac_rst, 1);
    if (tx)
        SET_LMS7002M_LML_0X0020_SRST_TXFIFO(reg_mac_rst, 1);

    uint32_t regs[] = {
        // Reset LML FIFO
        MAKE_LMS7002M_REG_WR(LML_0x0020, reg_mac_rst),
        MAKE_LMS7002M_REG_WR(LML_0x0020, m->reg_mac),
    };

    return lms7002m_spi_post(m, regs, SIZEOF_ARRAY(regs));
}

int lms7002m_limelight_l_reset(lms7002m_state_t* m, bool rx, bool tx)
{
    // LRST_xx are active low: they reset the logic of the channel datapath and
    // leave its configuration registers alone (those are under MRST_xx)
    uint16_t reg_mac_rst = m->reg_mac;
    if (rx) {
        SET_LMS7002M_LML_0X0020_LRST_RX_B(reg_mac_rst, 0);
        SET_LMS7002M_LML_0X0020_LRST_RX_A(reg_mac_rst, 0);
    }
    if (tx) {
        SET_LMS7002M_LML_0X0020_LRST_TX_B(reg_mac_rst, 0);
        SET_LMS7002M_LML_0X0020_LRST_TX_A(reg_mac_rst, 0);
    }

    uint32_t regs[] = {
        MAKE_LMS7002M_REG_WR(LML_0x0020, reg_mac_rst),
        MAKE_LMS7002M_REG_WR(LML_0x0020, m->reg_mac),
    };

    return lms7002m_spi_post(m, regs, SIZEOF_ARRAY(regs));
}

int lms7002m_limelight_toggle_ntx(lms7002m_state_t* m, const lms7002m_limelight_conf_t* params)
{
    // The second write used to leave TXTSP clock of both channels non-inverted for the rest
    // of the session, which breaks channel A; restore the configured inversion instead
    uint32_t regs[] = {
        MAKE_LMS7002M_CDS_0x00AD(0, 0, 0, 0, 0, 1, 1, 0, 0, 1, 1, 1, 1),
        MAKE_LMS7002M_CDS_0x00AD(0, 0, 0, params->ntxbtsp, params->ntxatsp, 1, 1, 1, 1, 1, 1, 1, 1),
    };

    return lms7002m_spi_post(m, regs, SIZEOF_ARRAY(regs));
}

int lms7002m_limelight_switch_rx_mode(lms7002m_state_t* m, lms7002m_limelight_conf_t params)
{
    unsigned rxmux = params.rx_lfsr ? LML_0X002A_RX_MUX_LFSR :
                         params.rx_tx_dig_loopback ? LML_0X002A_RX_MUX_TXFIFO : LML_0X002A_RX_MUX_RXTSP;
    unsigned rdclk = (params.rx_ext_rd_fclk /* || params.rx_tx_dig_loopback */ ) ?
                         ((params.rx_port) ? LML_0X002A_RXRDCLK_MUX_FCLK1 : LML_0X002A_RXRDCLK_MUX_FCLK2) :
                         ((params.rx_port) ? LML_0X002A_RXRDCLK_MUX_MCLK1 : LML_0X002A_RXRDCLK_MUX_MCLK2);
    uint32_t regs[] = {
        MAKE_LMS7002M_LML_0x002A(rxmux,
                                 params.rx_port ? LML_0X002A_TX_MUX_PORT2 : LML_0X002A_TX_MUX_PORT1,
                                 LML_0X002A_TXRDCLK_MUX_TXTSPCLK,
                                 params.rx_port ? LML_0X002A_TXWRCLK_MUX_FCLK2 : LML_0X002A_TXWRCLK_MUX_FCLK1,
                                 rdclk,
                                 LML_0X002A_RXWRCLK_MUX_RXTSPCLK ),
    };
    return lms7002m_spi_post(m, regs, SIZEOF_ARRAY(regs));
}

int lms7002m_limelight_toggle_tsp_clk(lms7002m_state_t* m, lms7002m_limelight_conf_t params, uint8_t set)
{
    uint32_t regs[] = {
        MAKE_LMS7002M_CDS_0x00AD(0, 0, 0, set, set, 1, 1, 1, params.txsisoddr && params.txdiv == 1 ? 0 : 1, 1, params.rxsisoddr && params.rxdiv == 1 ? 0 : 1, 1, 1),
    };
    return lms7002m_spi_post(m, regs, SIZEOF_ARRAY(regs));
}

int lms7002m_limelight_upd_delay(lms7002m_state_t* m, lms7002m_limelight_conf_t params)
{
    uint32_t regs[] = {
        MAKE_LMS7002M_CDS_0x00AD(0, 0, 0, params.ntxbtsp, params.ntxatsp, 1, 1, 1, params.txsisoddr && params.txdiv == 1 ? 0 : 1, 1, params.rxsisoddr && params.rxdiv == 1 ? 0 : 1, 1, 1),
        MAKE_LMS7002M_CDS_0x00AE(params.txbtspdelay, params.txatspdelay, 0, 0, params.txlmldelay, params.txlmldelay, 0, 0),
    };
    return lms7002m_spi_post(m, regs, SIZEOF_ARRAY(regs));
}


int lms7002m_limelight_configure(lms7002m_state_t* m, lms7002m_limelight_conf_t params)
{
    unsigned txmclk = (params.txdiv <= 1) ? LML_0X002B_MCLK1SRC_TXTSPCLKA : LML_0X002B_MCLK1SRC_TXTSPCLKA_DIV;
    unsigned rxmclk = (params.rxdiv <= 1) ? LML_0X002B_MCLK1SRC_RXTSPCLKA : LML_0X002B_MCLK1SRC_RXTSPCLKA_DIV;

    unsigned rxmux = params.rx_lfsr ? LML_0X002A_RX_MUX_LFSR :
                         params.rx_tx_dig_loopback ? LML_0X002A_RX_MUX_TXFIFO : LML_0X002A_RX_MUX_RXTSP;

    unsigned rdclk = (params.rx_ext_rd_fclk /* || params.rx_tx_dig_loopback */ ) ?
                         ((params.rx_port) ? LML_0X002A_RXRDCLK_MUX_FCLK1 : LML_0X002A_RXRDCLK_MUX_FCLK2) :
                         ((params.rx_port) ? LML_0X002A_RXRDCLK_MUX_MCLK1 : LML_0X002A_RXRDCLK_MUX_MCLK2);
    uint16_t reg_mac = m->reg_mac;
    SET_LMS7002M_LML_0X0020_SRST_RXFIFO(reg_mac, 1);
    SET_LMS7002M_LML_0X0020_SRST_TXFIFO(reg_mac, 1);

    uint32_t regs[] = {
        MAKE_LMS7002M_LML_0x0022(0,
                                 params.rx_port ? params.txsisoddr : params.rxsisoddr,
                                 0,
                                 params.rx_port ? params.rxsisoddr : params.txsisoddr,
                                 params.ds_high, //DIQ2_DS,
                                 0, //DIQ2_PE,
                                 0, //IQ_SET_EN_2_PE,
                                 0, //TXNRX2_PE,
                                 0, //FCLK2_PE,
                                 0, //MCLK2_PE,
                                 params.ds_high, //DIQ1_DS,
                                 0, //DIQ1_PE,
                                 0, //IQ_SET_EN_1_PE,
                                 0, //TXNRX1_PE,
                                 0, //FCLK1_PE,
                                 0),
        MAKE_LMS7002M_LML_0x0023(0, LML_0X0023_DIQDIR2_INPUT, 0, LML_0X0023_ENABLEDIR2_INPUT,
                                 0, LML_0X0023_DIQDIR1_INPUT, 0, LML_0X0023_ENABLEDIR1_INPUT,
                                 1, //Enable LML
                                 0,
                                 !params.rx_port,
                                 LML_0X0023_LML2_MODE_TRXIQ,
                                 0,
                                 params.rx_port,
                                 LML_0X0023_LML1_MODE_TRXIQ ),
        MAKE_LMS7002M_LML_0x002A(rxmux,
                                 params.rx_port ? LML_0X002A_TX_MUX_PORT2 : LML_0X002A_TX_MUX_PORT1,
                                 LML_0X002A_TXRDCLK_MUX_TXTSPCLK,
                                 params.rx_port ? LML_0X002A_TXWRCLK_MUX_FCLK2 : LML_0X002A_TXWRCLK_MUX_FCLK1,
                                 rdclk,
                                 LML_0X002A_RXWRCLK_MUX_RXTSPCLK ),
        MAKE_LMS7002M_LML_0x002B(0, 1, 0, 0,
                                 params.rx_port ? txmclk : rxmclk,
                                 params.rx_port ? rxmclk : txmclk,
                                 (params.txdiv > 1) ? 1u : 0,
                                 (params.rxdiv > 1) ? 1u : 0),
        MAKE_LMS7002M_LML_0x002C( params.txdiv / 2u - 1u, params.rxdiv / 2u - 1u ),
        MAKE_LMS7002M_CDS_0x00AD(0, 0, 0, params.ntxbtsp, params.ntxatsp, 1, 1, 1, params.txsisoddr && params.txdiv == 1 ? 0 : 1, 1, params.rxsisoddr && params.rxdiv == 1 ? 0 : 1, 1, 1),
        MAKE_LMS7002M_CDS_0x00AE(params.txbtspdelay, params.txatspdelay, 0, 0, params.txlmldelay, params.txlmldelay, 0, 0),
        MAKE_LMS7002M_REG_WR(LML_0x0020, reg_mac),
        MAKE_LMS7002M_REG_WR(LML_0x0020, m->reg_mac)
    };

    return lms7002m_spi_post(m, regs, SIZEOF_ARRAY(regs));
}



int _lms7002m_fill_pos(lms7002m_lml_map_t l, bool siso, lms7002m_lml_map_t* o)
{
    lms7002m_lml_map_t p = {{0, 0, 0, 0}};
    if (siso) {
        for (unsigned i = 0; i < 2; i++) {
            switch (l.m[i]) {
            case LML_0X0024_LML1_S0S_AI:
            case LML_0X0024_LML1_S0S_BI:
                p.m[LML_AI] = i;
                p.m[LML_BI] = i;
                break;
            case LML_0X0024_LML1_S0S_AQ:
            case LML_0X0024_LML1_S0S_BQ:
                p.m[LML_AQ] = i;
                p.m[LML_BQ] = i;
                break;
            default:
                return -EINVAL;
            }
        }
    } else {
        for (unsigned i = 0; i < 4; i++) {
            switch (l.m[i]) {
            case LML_0X0024_LML1_S0S_AI: p.m[LML_AI] = i; break;
            case LML_0X0024_LML1_S0S_AQ: p.m[LML_AQ] = i; break;
            case LML_0X0024_LML1_S0S_BI: p.m[LML_BI] = i; break;
            case LML_0X0024_LML1_S0S_BQ: p.m[LML_BQ] = i; break;
            default:
                return -EINVAL;
            }
        }
    }
    *o = p;
    return 0;
}


int lms7002m_limelight_map(lms7002m_state_t* m, bool sisol1m, bool sisol2m, lms7002m_lml_map_t l1m, lms7002m_lml_map_t l2m)
{
    lms7002m_lml_map_t l1p, l2p;
    int res = 0;
    res = res ? res : _lms7002m_fill_pos(l1m, sisol1m, &l1p);
    res = res ? res : _lms7002m_fill_pos(l2m, sisol2m, &l2p);
    if (res)
        return res;

    uint32_t lml_regs[] = {
        MAKE_LMS7002M_LML_0x0024(l1m.m[3], l1m.m[2], l1m.m[1], l1m.m[0],
                                 l1p.m[LML_BQ], l1p.m[LML_BI], l1p.m[LML_AQ], l1p.m[LML_AI]),
        MAKE_LMS7002M_LML_0x0027(l2m.m[3], l2m.m[2], l2m.m[1], l2m.m[0],
                                 l2p.m[LML_BQ], l2p.m[LML_BI], l2p.m[LML_AQ], l2p.m[LML_AI]),
    };

    return lms7002m_spi_post(m, lml_regs, SIZEOF_ARRAY(lml_regs));
}


int lms7002m_cgen_disable(lms7002m_state_t* m)
{
    uint32_t reg_cgen_en = MAKE_LMS7002M_CGEN_ENABLE(0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 1, 0);
    return lms7002m_spi_post(m, &reg_cgen_en, 1);
}


int lms7002m_cgen_tune(lms7002m_state_t* m, unsigned fref, unsigned outfreq, unsigned txdiv_ord)
{
    // VCO div selection
    unsigned div2 = (CGEN_VCO_MID / outfreq + 1) / 2;
    if (div2 < CGEN_OUT_DIV_MIN / 2)
        div2 = CGEN_OUT_DIV_MIN / 2;
    else if (div2 > CGEN_OUT_DIV_MAX / 2)
        div2 = CGEN_OUT_DIV_MAX / 2;

    unsigned vco = div2 * outfreq * 2;
    struct pll_cfg vc = _pll_calc(fref, vco);

    if ((vco < CGEN_VCO_MIN) || (vco > CGEN_VCO_MAX)) {
        // Out of range
        USDR_LOG("7002", USDR_LOG_WARNING, "CGEN: VCO=%u is out of range, VCO may not lock!", vco);
    }

    USDR_LOG("7002", USDR_LOG_NOTE, "CGEN: VCO=%u DIV/2=%u N=%u frac=%u",
             vco, div2, vc.nint, vc.frac);

    uint32_t cgen_regs[] = {
        MAKE_LMS7002M_CGEN_ENABLE(0, 1, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 1),
        MAKE_LMS7002M_CGEN_0x0087(vc.frac),
        MAKE_LMS7002M_CGEN_0x0088(vc.nint - 1, vc.frac >> 16),
        MAKE_LMS7002M_CGEN_0x0089(0, 0, 0, txdiv_ord, div2 - 1, 0),
    };

    int res = lms7002m_spi_post(m, cgen_regs, SIZEOF_ARRAY(cgen_regs));
    if (res)
        return res;

    usleep(20);

    uint8_t hi = 255, lo = 0;
    for (unsigned a = 0; a < 2; a++) {
        res = _lms7002m_vco_range(m, a == 0 ? &lms7002m_cgen_trim_vco : &lms7002m_cgen_trim_vco_slow, (unsigned)-1, &hi, &lo, "CGEN", 0);
        if (res < 0)
            return res;

        if (hi >= lo)
            break;
    }

    if (hi < lo) {
        USDR_LOG("7002", USDR_LOG_WARNING, "CGEN: Can't find sutable VCO cap!");
        goto tune_failed;
    }

    res = lms7002m_cgen_trim_vco(m, (hi + lo) / 2u);
    if (res < 0)
        return res;
    if (res != LMS7002M_VCO_OK) {
        USDR_LOG("7002", USDR_LOG_WARNING, "CGEN: Tuning is out of range %d => %d!\n",
                 (hi + lo) / 2u, res);
        return -ERANGE;
    }

    //TODO: Disable COMPARATOR power
    return 0;

tune_failed:
    lms7002m_cgen_disable(m);
    return -ERANGE;
}


int lms7002m_sxx_disable(lms7002m_state_t* m, lms7002m_sxx_path_t path)
{
    // SXR[0] / SXT[1]
    uint16_t mac = m->reg_mac;
    unsigned dir_idx = path == SXX_RX ? 0 : 1;

    SET_LMS7002M_LML_0X0020_MAC(mac, path == SXX_RX ? LMS7_CH_A : LMS7_CH_B);
    SET_LMS7002M_SXX_0X0124_EN_DIR_SXX(m->reg_en_dir[dir_idx], 0);

    uint32_t sxx_regs[] = {
        MAKE_LMS7002M_REG_WR(LML_0x0020, mac),
        MAKE_LMS7002M_REG_WR(SXX_0x0124, m->reg_en_dir[dir_idx]),
        MAKE_LMS7002M_REG_WR(LML_0x0020, m->reg_mac),
    };
    return lms7002m_spi_post(m, sxx_regs, SIZEOF_ARRAY(sxx_regs));
}

static int _lms7002m_sxx_pll_vco_set(lms7002m_state_t* m,
                                     unsigned fref, unsigned vco)
{
    struct pll_cfg pll = _pll_calc(fref, vco);
    uint32_t pll_regs[] = {
        MAKE_LMS7002M_SXX_0x011D(pll.frac),
        MAKE_LMS7002M_SXX_0x011E(pll.nint - 4, pll.frac >> 16),
    };
    return lms7002m_spi_post(m, pll_regs, SIZEOF_ARRAY(pll_regs));
}

int lms7002m_sxx_tune(lms7002m_state_t* m, lms7002m_sxx_path_t path, unsigned fref, unsigned lofreq, bool lochen)
{
    // SXR[0] / SXT[1]
    uint16_t mac = m->reg_mac;
    unsigned dir_idx = path == SXX_RX ? 0 : 1;
    unsigned div = 0;
    unsigned vco = lofreq;
    const char* sxxn = path == SXX_RX ? "SXR" : "SXT";
    int res;

    if (vco > SXX_VCOH_MAX) {
        USDR_LOG("7002", USDR_LOG_WARNING, "%s: VCO=%u is out of range\n", sxxn, lofreq);
        return -ERANGE;
    }
    while (vco < SXX_VCOL_MIN) {
        if (div > 5) {
            // Unable to deliver frequency
            USDR_LOG("7002", USDR_LOG_WARNING, "%s: LO=%u is out of range\n", sxxn, vco);
            return -ERANGE;
        }
        div++;
        vco <<= 1;
    }

    SET_LMS7002M_LML_0X0020_MAC(mac, path == SXX_RX ? LMS7_CH_A : LMS7_CH_B);
    bool pwr = GET_LMS7002M_SXX_0X0124_EN_DIR_SXX(m->reg_en_dir[dir_idx]);
    SET_LMS7002M_SXX_0X0124_EN_DIR_SXX(m->reg_en_dir[dir_idx], 1);
    uint32_t sxx_regs[] = {
        MAKE_LMS7002M_REG_WR(LML_0x0020, mac),
        MAKE_LMS7002M_REG_WR(SXX_0x0124, m->reg_en_dir[dir_idx]),
        MAKE_LMS7002M_SXX_0x0120(204, 192),
        MAKE_LMS7002M_SXX_0x0122(0, 20, 20) | (1u<<13),
        MAKE_LMS7002M_SXX_0x011C(1, //RESET_N
                                 0, //SPDUP_VCO
                                 0, //BYPLDO_VCO
                                 0, //EN_COARSEPLL
                                 1, //CURLIM_VCO
                                 1u, //EN_DIV2_DIVPROG
                                 0, //EN_INTONLY_SDM
                                 1, //EN_SDM_CLK
                                 0, //PD_FBDIV
                                 (lochen) ? 0 : 1u, //PD_LOCH_T2RBUF
                                 0, //PD_CP
                                 0, //PD_FDIV
                                 0, //PD_SDM
                                 0, //PD_VCO_COMP
                                 0, //PD_VCO
                                 1),
        MAKE_LMS7002M_SXX_0x011F(3, 3, 6, 0, 0, 0, 0),
    };

    // From here on the chip has the MAC of this PLL, while reg_mac keeps the
    // selection the caller made: every exit below goes through mac_restore

     //Select only MAC if VCO was powered before
    res = lms7002m_spi_post(m, sxx_regs, pwr ? 1 : SIZEOF_ARRAY(sxx_regs));
    if (res)
        goto mac_restore;

    if (!pwr) {
        // Wait for 1st start to settle LDOs & PLL
        usleep(10000);
    }

    bool vcoit[4] = {
        (SXX_VCOL_MIN < vco) && (vco < SXX_VCOL_MAX),
        (SXX_VCOM_MIN < vco) && (vco < SXX_VCOM_MAX),
        (SXX_VCOH_MIN < vco) && (vco < SXX_VCOH_MAX),
        (SXX_VCOH_MIN/2 < vco) && (vco < SXX_VCOH_MAX/2) && (div < 6),
    };

    USDR_LOG("7002", USDR_LOG_INFO, "%s: initial VCO=%u DIV=%u VCOs:%d%d%d%d",
             sxxn, vco, 1 << div,
             vcoit[0], vcoit[1], vcoit[2], vcoit[3]);

    static const unsigned vcono[4] = { 0, 1, 2, 2 };
    unsigned pvco_idx;
    int pcap;

    for (unsigned t = 0; t < 8; t++) {
        unsigned vrange[4] = { 0, 0, 0, 0 };
        unsigned vmid[4] = { 0, 0, 0, 0 };
        unsigned lidx = 0;

        pcap = -1;
        pvco_idx = 0;
        uint8_t plo = 0, phi = 0;
        for (unsigned i = 0; i < 4; i++) {
            if (!vcoit[i])
                continue;

            lidx = i;
            res = _lms7002m_sxx_pll_vco_set(m, i == 3 ? fref / 2 : fref, vco);
            if (res)
                goto mac_restore;

            m->temp = vcono[i];
            res = _lms7002m_vco_range(m, t > 1 ? &lms7002m_sxx_trim_vco_slow : &lms7002m_sxx_trim_vco, (unsigned)-1, &phi, &plo, sxxn, 2 * t);
            if (res != 0)
                goto mac_restore;

            if (phi < plo)
                continue;

            int mid = ((int)plo + phi) / 2;
            if (phi >= plo) {
                vrange[i] = phi - plo + 1;
                vmid[i] = mid;
            }
        }

        unsigned best_idx = 0;
        unsigned best_val = 0;
        for (unsigned d = 0; d < 4; d++) {
            if (best_val < vrange[d]) {
                best_val = vrange[d];
                best_idx = d;
            }
        }

        USDR_LOG("7002", USDR_LOG_INFO, "%s: calibration => [ %d, %d, %d, %d ] => [ %d, %d, %d, %d ] best = %d last = %d\n", sxxn,
                 vrange[0], vrange[1], vrange[2], vrange[3],
                 vmid[0], vmid[1], vmid[2], vmid[3], best_idx, lidx);

        if (best_val > 0) {
            if (best_idx != lidx) {
                //Restore previous PLL settings
                res = _lms7002m_sxx_pll_vco_set(m, best_idx == 3 ? fref / 2 : fref, vco);
                if (res) {
                    goto mac_restore;
                }
            }
            pcap = vmid[best_idx];
            pvco_idx = best_idx;
            break;
        }

        usleep(1000);
    }


    if (pcap == -1) {
        USDR_LOG("7002", USDR_LOG_INFO, "%s: Unable to tune to VCO=%u", sxxn, vco);
        res = -ERANGE;
        goto mac_restore;
    }

    if (pvco_idx == 3) {
        div++;
    }

    // TODO disable comparators
    uint32_t sxx_fin_regs[] = {
        MAKE_LMS7002M_SXX_0x011F(3, 3, div, 0, 0, 0, 0),
        MAKE_LMS7002M_SXX_0x0121(16, (unsigned)pcap, vcono[pvco_idx], 0),
        MAKE_LMS7002M_REG_WR(LML_0x0020, m->reg_mac),
    };
    res = lms7002m_spi_post(m, sxx_fin_regs, SIZEOF_ARRAY(sxx_fin_regs));
    if (res)
        goto mac_restore;

    return 0;

mac_restore:
    // Put the chip back to the MAC in reg_mac. Left as it is, the next
    // lms7002m_mac_set() to that selection would be skipped as already done,
    // and the registers written after it would go to this PLL's channel.
    // The error of the tune is what the caller gets
    {
        uint32_t mac_regs[] = {
            MAKE_LMS7002M_REG_WR(LML_0x0020, m->reg_mac),
        };
        lms7002m_spi_post(m, mac_regs, SIZEOF_ARRAY(mac_regs));
    }
    return res;
}


// BIAS_0x0084 isn't read back: its write word is made from the state. mux is MUX_BIAS_OUT, 0 outside the calibration
static uint32_t _lms7002m_bias_reg(const lms7002m_state_t* m, unsigned mux)
{
    return MAKE_LMS7002M_BIAS_0x0084(mux, m->rp_calib, 0, 0, 0, 0, 0);
}

int lms7002m_bias_rp_set(lms7002m_state_t* m, unsigned code)
{
    if (code > 31)
        return -EINVAL;

    m->rp_calib = (uint8_t)code;
    uint32_t reg = _lms7002m_bias_reg(m, 0);
    return lms7002m_spi_post(m, &reg, 1);
}

enum {
    // After a step of the DAC, and after a step of the trim (the bias currents move)
    MADC_DAC_SETTLE_US = 1000,
    MADC_TRIM_SETTLE_US = 3000,
    // The reference is put at this DAC value by the reference bias of the ADC, to the step of that bias
    MADC_REF_DAC = 170,
    MADC_REF_MIN = 130,
    MADC_REF_MAX = 200,
};

// The measurement ADC is used by hand (RSSIMODE 1: the DAC is set, the comparators are read): its own measurement
// loop has no clock yet when the chip has just been powered. The input behind the comparator(s) in msk as the
// smallest DAC value the comparator reads 1 at (256: at none). Measured on xSDR against the loop: 2 .. 3 lower for
// both inputs, the same value every time
static int _lms7002m_madc_convert(lms7002m_state_t* m, uint16_t msk, unsigned *val)
{
    unsigned lo = 0, hi = 256;
    int res = 0;
    while (lo < hi && !res) {
        const unsigned mid = (lo + hi) / 2;
        uint32_t reg = MAKE_LMS7002M_MADC_DAC(mid);
        uint16_t st = 0;
        res = lms7002m_spi_post(m, &reg, 1);
        usleep(MADC_DAC_SETTLE_US);
        res = res ? res : lms7002m_spi_rd(m, MADC_CMPSTATUS, &st);
        if (st & msk)
            hi = mid;
        else
            lo = mid + 1;
    }
    *val = lo;
    return res;
}

static int _lms7002m_bias_rp_trim(lms7002m_state_t* m, unsigned code)
{
    m->rp_calib = (uint8_t)code;
    uint32_t reg = _lms7002m_bias_reg(m, 1);
    int res = lms7002m_spi_post(m, &reg, 1);
    usleep(MADC_TRIM_SETTLE_US);
    return res;
}

int lms7002m_bias_rp_calibrate(lms7002m_state_t* m, struct lms7002m_bias_rp_cal *out)
{
    if (m->chip_mask == 0)
        return -ENOTSUP;

    const uint8_t was = m->rp_calib;
    unsigned adc_bias, code = was, ref = 0, rp = 0, rp_was = 0;
    uint16_t st = 0;
    int res;

    // The reference and the resistor to the ADC. Its own reference first: the DAC held at MADC_REF_DAC, the bias
    // raised until the comparator of the reference input trips
    uint32_t regs_on[] = {
        _lms7002m_bias_reg(m, 1),
        MAKE_LMS7002M_MADC_CTRL(15, 1, 0),
        MAKE_LMS7002M_MADC_DAC(MADC_REF_DAC),
    };
    res = lms7002m_spi_post(m, regs_on, SIZEOF_ARRAY(regs_on));
    for (adc_bias = 8; adc_bias < 32 && !res; adc_bias++) {
        uint32_t reg = MAKE_LMS7002M_MADC_CMPCFG(adc_bias, 0, 0, 0, 0, 0, 0, 0);
        res = lms7002m_spi_post(m, &reg, 1);
        usleep(MADC_TRIM_SETTLE_US);
        res = res ? res : lms7002m_spi_rd(m, MADC_CMPSTATUS, &st);
        if (!res && (st & MADC_CMPSTATUS_TEMPREF_MSK))
            break;
    }
    if (!res && adc_bias == 32)
        res = -EIO;

    res = res ? res : _lms7002m_madc_convert(m, MADC_CMPSTATUS_TEMPREF_MSK, &ref);
    res = res ? res : _lms7002m_madc_convert(m, MADC_CMPSTATUS_TEMPVPTAT_MSK, &rp_was);
    if (!res && (ref < MADC_REF_MIN || ref > MADC_REF_MAX))
        res = -EIO;

    if (!res) {
        // The voltage over the resistor falls with the code. With the DAC at the reference: the first code the
        // comparator of the resistor reads 1 at (resistor not above the reference)
        uint32_t reg = MAKE_LMS7002M_MADC_DAC(ref);
        unsigned lo = 0, hi = 32;
        res = lms7002m_spi_post(m, &reg, 1);
        while (lo < hi && !res) {
            const unsigned mid = (lo + hi) / 2;
            res = _lms7002m_bias_rp_trim(m, mid);
            res = res ? res : lms7002m_spi_rd(m, MADC_CMPSTATUS, &st);
            if (st & MADC_CMPSTATUS_TEMPVPTAT_MSK)
                hi = mid;
            else
                lo = mid + 1;
        }
        code = (lo > 31) ? 31 : lo;

        // That one or the one before it, whichever is nearer (the one before if they are as near)
        unsigned rp_b = 0;
        res = res ? res : _lms7002m_bias_rp_trim(m, code);
        res = res ? res : _lms7002m_madc_convert(m, MADC_CMPSTATUS_TEMPVPTAT_MSK, &rp);
        if (!res && code > 0 && rp <= ref) {
            res = _lms7002m_bias_rp_trim(m, code - 1);
            res = res ? res : _lms7002m_madc_convert(m, MADC_CMPSTATUS_TEMPVPTAT_MSK, &rp_b);
            if (!res && abs((int)rp_b - (int)ref) <= abs((int)ref - (int)rp)) {
                code--;
                rp = rp_b;
            }
        }
    }

    // The code found or the one from before; the ADC off, as it is after reset
    m->rp_calib = (uint8_t)(res ? was : code);
    uint32_t regs_off[] = {
        _lms7002m_bias_reg(m, 0),
        MAKE_LMS7002M_MADC_CTRL(15, 0, 1),
        MAKE_LMS7002M_MADC_CMPCFG(16, 0, 0, 0, 0, 0, 0, 0),
        MAKE_LMS7002M_MADC_DAC(0),
    };
    int res2 = lms7002m_spi_post(m, regs_off, SIZEOF_ARRAY(regs_off));

    if (out) {
        out->code = m->rp_calib;
        out->code_was = was;
        out->adc_bias = (uint8_t)(adc_bias > 31 ? 31 : adc_bias);
        out->ref = (uint8_t)(ref > 255 ? 255 : ref);
        out->res = (uint8_t)(rp > 255 ? 255 : rp);
        out->res_was = (uint8_t)(rp_was > 255 ? 255 : rp_was);
    }
    return res ? res : res2;
}

// AFE_0x0082 isn't read back: its write word is made from the state, the same in every function that writes it
static uint32_t _lms7002m_afe_reg(const lms7002m_state_t* m)
{
    return MAKE_LMS7002M_AFE_0x0082(4,
                                    AFE_0X0082_MODE_INTERLEAVE_AFE_2ADCS,
                                    AFE_0X0082_MUX_AFE_1_MUXOFF,
                                    AFE_0X0082_MUX_AFE_2_MUXOFF,
                                    0, //PD_AFE,
                                    m->rxen[0] ? 0 : 1u, //PD_RX_AFE1
                                    m->rxen[1] ? 0 : 1u, //PD_RX_AFE2
                                    m->txen[0] ? 0 : 1u, //PD_TX_AFE1
                                    m->txen[1] ? 0 : 1u, //PD_TX_AFE2
                                    m->rxen[0] || m->rxen[1] || m->txen[0] || m->txen[1] ? 1u : 0);
}

int lms7002m_afe_enable(lms7002m_state_t* m, bool rxa, bool rxb, bool txa, bool txb)
{
    m->rxen[0] = rxa;
    m->rxen[1] = rxb;
    m->txen[0] = txa;
    m->txen[1] = txb;

    uint32_t reg = _lms7002m_afe_reg(m);
    return lms7002m_spi_post(m, &reg, 1);
}

int lms7002m_afe_rx_restart(lms7002m_state_t* m, bool rxa, bool rxb)
{
    // The ADCs as lms7002m_afe_enable() set them: one that is off there stays off
    uint32_t reg_on = _lms7002m_afe_reg(m);
    uint32_t reg_off = reg_on | (rxa ? AFE_0X0082_PD_RX_AFE1_MSK : 0) | (rxb ? AFE_0X0082_PD_RX_AFE2_MSK : 0);

    int res = lms7002m_spi_post(m, &reg_off, 1);
    usleep(1000);
    // The second write goes out whatever the first one returned, not to leave the ADC off
    int res2 = lms7002m_spi_post(m, &reg_on, 1);
    return res ? res : res2;
}

// Writes a register that every channel has its own copy of in the selected channel(s): wr[0] to channel A,
// wr[1] to channel B, as SPI write words
static int _lms7002m_chan_reg_wr(lms7002m_state_t* m, uint32_t wr_a, uint32_t wr_b)
{
    if (_lms7002m_is_none(m))
        return -EINVAL;

    const uint32_t wr[2] = { wr_a, wr_b };
    uint32_t regs[2 * 2 + 1], j = 0;
    for (unsigned i = 0; i < 2; i++) {
        if (!_lms7002m_check_chan(m, i))
            continue;

        uint16_t mac = m->reg_mac;
        SET_LMS7002M_LML_0X0020_MAC(mac, i + 1);
        regs[j++] = MAKE_LMS7002M_REG_WR(LML_0x0020, mac);
        regs[j++] = wr[i];
    }
    regs[j++] = MAKE_LMS7002M_REG_WR(LML_0x0020, m->reg_mac);

    return lms7002m_spi_post(m, regs, j);
}

// The registers below aren't read back: the write word of channel i is made from the state, the same in every
// function that writes the register

// RFE_0x010C: power downs and enable of the RFE blocks
static uint32_t _lms7002m_rfe_pd_reg(const lms7002m_state_t* m, unsigned i)
{
    return MAKE_LMS7002M_RFE_0x010C(8, 8,
                                    m->rfe[i].en && (m->rfe[i].lb ? 1 : 0),
                                    m->rfe[i].en && m->rfe[i].lb && (m->rfe[i].path == RFE_LNAW || m->rfe[i].path == RFE_LNAH ? 0 : 1),
                                    m->rfe[i].en && m->rfe[i].lb && (m->rfe[i].path == RFE_LNAL ? 0 : 1),
                                    !m->rfe[i].en,
                                    !m->rfe[i].en,
                                    1,
                                    !m->rfe[i].en,
                                    m->rfe[i].en);
}

// RFE_0x010F: bias currents of the loopback amplifier and the TIA
static uint32_t _lms7002m_rfe_ict_reg(const lms7002m_state_t* m, unsigned i)
{
    return MAKE_LMS7002M_RFE_0x010F(m->rfe[i].lbiso ? 12 : m->rfe[i].lb ? 3 : 0, m->tia_ict[i], 2);
}

// TRF_0x0100: power downs and enable of the TRF blocks. Channel A stays on for channel B, which takes its LO
// through it
static uint32_t _lms7002m_trf_en_reg(const lms7002m_state_t* m, unsigned i)
{
    const unsigned next = (i == 0 && m->trf[1].en) ? 1 : 0;
    return MAKE_LMS7002M_TRF_0x0100(
        0,
        next,
        2, //3, //EN_AMPHF_PDET_TRF,
        1,
        1,
        0,
        0,
        (next || m->trf[i].en) && !m->tx_analog_off[i]);
}

// TBB_0x0105: loopback, power downs and enable of the TBB blocks
static uint32_t _lms7002m_tbb_en_reg(const lms7002m_state_t* m, unsigned i)
{
    const unsigned mode = m->tbb[i].mode;
    const unsigned path = m->tbb[i].path;
    return MAKE_LMS7002M_TBB_0x0105(
        0, //STATPULSE_TBB,
        mode == TBB_MODE_LOOPBACK_SWAPIQ ? 1 : 0,
        mode == TBB_MODE_NORMAL ? TBB_0X0105_LOOPB_NORMAL : mode == TBB_MODE_LOOPBACK_DAC ? TBB_0X0105_LOOPB_LB_DAC : TBB_0X0105_LOOPB_LB_TBB_OUT,
        (path == TBB_HBF) ? 0 : 1u, //PD_LPFH_TBB,
        0, //PD_LPFIAMP_TBB,
        (path == TBB_LAD) ? 0 : 1u, //PD_LPFLAD_TBB,
        (path == TBB_HBF) ? 1u : 0, //PD_LPFS5_TBB: the bypass goes through it too
        mode != TBB_MODE_DISABLE && !m->tx_analog_off[i]);
}

// TBB_0x010A: the ladder bypass, the capacitors of the TBB filters and the resistor of the real pole stage (0 when its
// capacitors are bypassed)
static uint32_t _lms7002m_tbb_lpf_reg(const lms7002m_state_t* m, unsigned i)
{
    return MAKE_LMS7002M_TBB_0x010A(TBB_0X010A_TSTIN_TBB_DISABLED, (m->tbb[i].path == TBB_BYP) ? 1 : 0, m->tbb[i].ccal,
                                    m->tbb[i].s5 ? m->tbb[i].s5 - 1 : 0);
}

// TBB_LPFS5: the capacitors of the real pole stage bypassed or on
static uint32_t _lms7002m_tbb_s5_reg(const lms7002m_state_t* m, unsigned i)
{
    return MAKE_LMS7002M_TBB_LPFS5(m->tbb[i].s5 ? 0 : 1);
}

int lms7002m_dc_corr_en(lms7002m_state_t* m, bool rxaen, bool rxben, bool txaen, bool txben)
{
    // The sense of the TX comparators depends on the TBB filter in use. With the wrong
    // DCCAL_CMPCFG the search goes the wrong way and the DC DACs end up at the rails (LO as
    // strong as the signal). Measured on xSDR: the ladder path (up to 20 MHz) needs 1,
    // the high band path needs 0
    unsigned cmpcfg_tx[2] = { 1, 1 };
    for (unsigned ch = 0; ch < 2; ch++) {
        if (ch == 0 ? txaen : txben)
            cmpcfg_tx[ch] = (m->tbb[ch].path == TBB_HBF) ? 0 : 1;
    }

    uint32_t regs[] = {
        MAKE_LMS7002M_DC_PD((rxaen || rxben || txaen || txben) ? 1u : 0, // DCMODE,
                            rxben ? 0 : 1u, //PD_DCDAC_RXB,
                            rxaen ? 0 : 1u, //PD_DCDAC_RXA,
                            txben ? 0 : 1u, //PD_DCDAC_TXB,
                            txaen ? 0 : 1u, //PD_DCDAC_TXA,
                            rxben ? 0 : 1u, //PD_DCCMP_RXB,
                            rxaen ? 0 : 1u, //PD_DCCMP_RXA,
                            txben ? 0 : 1u, //PD_DCCMP_TXB,
                            txaen ? 0 : 1u //PD_DCCMP_TXA)
                            ),
        MAKE_LMS7002M_DC_0x05C2(1, 1, 1, 1, cmpcfg_tx[1], cmpcfg_tx[1], cmpcfg_tx[0], cmpcfg_tx[0],
                                0, 0, 0, 0, 0, 0, 0, 0),
        MAKE_LMS7002M_DC_0x05CB(255, 255),

        MAKE_LMS7002M_DC_0x05C2(1, 1, 1, 1, cmpcfg_tx[1], cmpcfg_tx[1], cmpcfg_tx[0], cmpcfg_tx[0],
                                rxben, rxben, rxaen, rxaen, txben, txben, txaen, txaen),
    };

    return lms7002m_spi_post(m, regs, SIZEOF_ARRAY(regs));
}


int lms7002m_dc_corr(lms7002m_state_t* m, unsigned p, int16_t v)
{
    if (p > 7)
        return -EINVAL;

    uint32_t regs[] = {
        MAKE_LMS7002M_REG_WR(DC_0x05C3 + p, v & 0x7ff),
        MAKE_LMS7002M_REG_WR(DC_0x05C3 + p, (v & 0x7ff) | 0x8000),
    };
    return lms7002m_spi_post(m, regs, SIZEOF_ARRAY(regs));
}


int lms7002m_dc_corr_rx(lms7002m_state_t* m, bool rxa, bool rxb)
{
    uint16_t pd = 0, cfg = 0, st = 0;
    int res = 0;
    if (!rxa && !rxb)
        return 0;

    res = res ? res : lms7002m_spi_rd(m, DC_PD, &pd);
    res = res ? res : lms7002m_spi_rd(m, DC_0x05C2, &cfg);
    if (res)
        return res;

    uint16_t start = 0;
    SET_LMS7002M_DC_PD_MODE(pd, 1);
    if (rxa) {
        SET_LMS7002M_DC_PD_DCDAC_RXA(pd, 0);
        SET_LMS7002M_DC_PD_DCCMP_RXA(pd, 0);
        start |= DC_0X05C2_DCCAL_START_RXAI_MSK | DC_0X05C2_DCCAL_START_RXAQ_MSK;
    }
    if (rxb) {
        SET_LMS7002M_DC_PD_DCDAC_RXB(pd, 0);
        SET_LMS7002M_DC_PD_DCCMP_RXB(pd, 0);
        start |= DC_0X05C2_DCCAL_START_RXBI_MSK | DC_0X05C2_DCCAL_START_RXBQ_MSK;
    }
    // RX comparator sense as lms7002m_dc_corr_en() sets it
    cfg |= DC_0X05C2_DCCAL_CMPCFG_RXAI_MSK | DC_0X05C2_DCCAL_CMPCFG_RXAQ_MSK | DC_0X05C2_DCCAL_CMPCFG_RXBI_MSK | DC_0X05C2_DCCAL_CMPCFG_RXBQ_MSK;

    uint32_t regs[] = {
        MAKE_LMS7002M_REG_WR(DC_PD, pd),
        MAKE_LMS7002M_DC_0x05CB(255, 255),
        MAKE_LMS7002M_REG_WR(DC_0x05C2, cfg & ~start),
        MAKE_LMS7002M_REG_WR(DC_0x05C2, cfg | start),
    };
    res = lms7002m_spi_post(m, regs, SIZEOF_ARRAY(regs));

    // DCCAL_CAL_RXxx are up while a channel is being calibrated
    for (unsigned i = 0; !res && i < 40; i++) {
        usleep(500);
        res = lms7002m_spi_rd(m, DC_STATUS, &st);
        if (!(st & (start << 8)))
            break;
    }
    if (!res && (st & (start << 8))) {
        USDR_LOG("7002", USDR_LOG_WARNING, "RX DC calibration didn't finish: status %04x\n", st);
        return -ETIMEDOUT;
    }
    return res;
}

int lms7002m_dc_corr_get(lms7002m_state_t* m, unsigned p, int* v)
{
    uint16_t val = 0;
    if (p > 7)
        return -EINVAL;

    // DCRD_xx latches the DAC value into the register
    uint32_t regs[] = {
        MAKE_LMS7002M_REG_WR(DC_0x05C3 + p, DC_0X05C3_DCRD_TXAI_MSK),
        MAKE_LMS7002M_REG_WR(DC_0x05C3 + p, 0),
    };
    int res = lms7002m_spi_post(m, regs, SIZEOF_ARRAY(regs));
    res = res ? res : lms7002m_spi_rd(m, DC_0x05C3 + p, &val);
    if (res)
        return res;

    // Sign and magnitude: 10 bits of magnitude in the TX DACs, 6 in the RX ones
    const unsigned sign = (p >= P_RXA_I) ? 0x40 : 0x400;
    *v = (val & sign) ? -(int)(val & (sign - 1)) : (int)(val & (sign - 1));
    return 0;
}

int lms7002m_xxtsp_bst(lms7002m_state_t* m, lms7002m_xxtsp_t tsp)
{
    uint32_t reg_rxmod = MAKE_LMS7002M_RXTSP_0x0400(0,
                                                    RXTSP_0X0400_CAPSEL_RSSI, //CAPSEL
                                                    RXTSP_0X0400_CAPSEL_ADC_RXTSP_INPUT, //CAPSEL_ADC
                                                    RXTSP_0X0400_TSGFC_NEG6DB, //TSGFC,
                                                    RXTSP_0X0400_TSGFCW_DIV8, //TSGFCW,
                                                    0, //TSGDCLDQ
                                                    0, //TSGDCLDI
                                                    0, //TSGSWAPIQ,
                                                    RXTSP_0X0400_TSGMODE_DC, //TSGMODE,
                                                    RXTSP_0X0400_INSEL_LML, //INSEL,
                                                    0, //BSTART,
                                                    1);
    uint32_t reg_rxmod_s = reg_rxmod;
    SET_LMS7002M_RXTSP_0X0400_BSTART(reg_rxmod_s, 1);

    uint32_t reg_txmod = MAKE_LMS7002M_TXTSP_0x0200(TXTSP_0X0200_TSGFC_NEG6DB, //TSGFC,
                                                    TXTSP_0X0200_TSGFCW_DIV8, //TSGFCW,
                                                    0, //TSGDCLDQ
                                                    0, //TSGDCLDI
                                                    0, //TSGSWAPIQ,
                                                    TXTSP_0X0200_TSGMODE_DC, //TSGMODE,
                                                    TXTSP_0X0200_INSEL_LML, //INSEL,
                                                    0, //BSTART,
                                                    1u);
    uint32_t reg_txmod_s = reg_txmod;
    SET_LMS7002M_TXTSP_0X0200_BSTART(reg_txmod_s, 1);

    uint32_t xxtsp_regs[] = {
        (tsp == LMS_RXTSP) ? reg_rxmod : reg_txmod,
        (tsp == LMS_RXTSP) ? reg_rxmod_s : reg_txmod_s,
    };
    return lms7002m_spi_post(m, xxtsp_regs, SIZEOF_ARRAY(xxtsp_regs));
}

int lms7002m_xxtsp_bst_isdone(lms7002m_state_t* m, lms7002m_xxtsp_t tsp, bool* done)
{
    int res = 0;
    uint16_t data = 0;
    if (tsp == LMS_RXTSP) {
        uint32_t reg_rxmod = MAKE_LMS7002M_RXTSP_0x0400(0,
                                                        RXTSP_0X0400_CAPSEL_BSIGI_BSTATE,    //CAPSEL
                                                        RXTSP_0X0400_CAPSEL_ADC_RXTSP_INPUT, //CAPSEL_ADC
                                                        RXTSP_0X0400_TSGFC_NEG6DB, //TSGFC,
                                                        RXTSP_0X0400_TSGFCW_DIV8, //TSGFCW,
                                                        0, //TSGDCLDQ
                                                        0, //TSGDCLDI
                                                        0, //TSGSWAPIQ,
                                                        RXTSP_0X0400_TSGMODE_DC, //TSGMODE,
                                                        RXTSP_0X0400_INSEL_LML, //INSEL,
                                                        0, //BSTART,
                                                        1);
        uint32_t regs[] = {
            reg_rxmod,
            reg_rxmod | (1 << RXTSP_0X0400_CAPTURE_OFF),
        };
        res = res ? res : lms7002m_spi_post(m, regs, SIZEOF_ARRAY(regs));
    }

    res = res ? res : lms7002m_spi_rd(m, (tsp == LMS_TXTSP) ? 0x0209 : 0x040E, &data);
    *done = (data & 1) ? false : true;

    return res;
}

int lms7002m_xxtsp_reset(lms7002m_state_t* m, lms7002m_xxtsp_t tsp)
{
    uint32_t reg_rxmod = MAKE_LMS7002M_RXTSP_0x0400(0,
                                                    RXTSP_0X0400_CAPSEL_RSSI, //CAPSEL
                                                    RXTSP_0X0400_CAPSEL_ADC_RXTSP_INPUT, //CAPSEL_ADC
                                                    RXTSP_0X0400_TSGFC_NEG6DB, //TSGFC,
                                                    RXTSP_0X0400_TSGFCW_DIV8, //TSGFCW,
                                                    0, //TSGDCLDQ
                                                    0, //TSGDCLDI
                                                    0, //TSGSWAPIQ,
                                                    RXTSP_0X0400_TSGMODE_DC, //TSGMODE,
                                                    RXTSP_0X0400_INSEL_LML, //INSEL,
                                                    0, //BSTART,
                                                    0);
    uint32_t reg_txmod = MAKE_LMS7002M_TXTSP_0x0200(TXTSP_0X0200_TSGFC_NEG6DB, //TSGFC,
                                                    TXTSP_0X0200_TSGFCW_DIV8, //TSGFCW,
                                                    0, //TSGDCLDQ
                                                    0, //TSGDCLDI
                                                    0, //TSGSWAPIQ,
                                                    TXTSP_0X0200_TSGMODE_DC, //TSGMODE,
                                                    TXTSP_0X0200_INSEL_LML, //INSEL,
                                                    0, //BSTART,
                                                    0);
    uint32_t regs[] = {
        (tsp == LMS_RXTSP) ? reg_rxmod : reg_txmod,
        (tsp == LMS_RXTSP) ? reg_rxmod | 1 : reg_txmod | 1,
    };
    return lms7002m_spi_post(m, regs, SIZEOF_ARRAY(regs));
}

// xxTSP
int lms7002m_xxtsp_enable(lms7002m_state_t* m, lms7002m_xxtsp_t tsp, bool enable)
{
    uint32_t reg_rxdsp = MAKE_LMS7002M_RXTSP_0x040C(0, 0, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1);
    uint32_t reg_rxmod = MAKE_LMS7002M_RXTSP_0x0400(0,
                                                    RXTSP_0X0400_CAPSEL_RSSI, //CAPSEL
                                                    RXTSP_0X0400_CAPSEL_ADC_RXTSP_INPUT, //CAPSEL_ADC
                                                    RXTSP_0X0400_TSGFC_NEG6DB, //TSGFC,
                                                    RXTSP_0X0400_TSGFCW_DIV8, //TSGFCW,
                                                    0, //TSGDCLDQ
                                                    0, //TSGDCLDI
                                                    0, //TSGSWAPIQ,
                                                    RXTSP_0X0400_TSGMODE_DC, //TSGMODE,
                                                    RXTSP_0X0400_INSEL_LML, //INSEL,
                                                    0, //BSTART,
                                                    enable ? 1u : 0);
    uint32_t reg_txdsp = MAKE_LMS7002M_TXTSP_0x0208(0, 0, 0, 1, 1, 1, 1, 0, 1, 1);
    uint32_t reg_txmod = MAKE_LMS7002M_TXTSP_0x0200(TXTSP_0X0200_TSGFC_NEG6DB, //TSGFC,
                                                    TXTSP_0X0200_TSGFCW_DIV8, //TSGFCW,
                                                    0, //TSGDCLDQ
                                                    0, //TSGDCLDI
                                                    0, //TSGSWAPIQ,
                                                    TXTSP_0X0200_TSGMODE_DC, //TSGMODE,
                                                    TXTSP_0X0200_INSEL_LML, //INSEL,
                                                    0, //BSTART,
                                                    enable ? 1u : 0);
    uint32_t xxtsp_regs[] = {
        (tsp == LMS_RXTSP) ? reg_rxdsp : reg_txdsp,
        (tsp == LMS_RXTSP) ? reg_rxmod : reg_txmod,
    };
    uint16_t *cfgregs = (tsp == LMS_RXTSP) ? m->reg_rxtsp_dscpcfg : m->reg_txtsp_dscpcfg;
    uint16_t *modregs = (tsp == LMS_RXTSP) ? m->reg_rxtsp_dscmode : m->reg_txtsp_dscmode;
    unsigned mac = GET_LMS7002M_LML_0X0020_MAC(m->reg_mac);
    if (mac & LMS7_CH_A) {
        cfgregs[0] = xxtsp_regs[0];
        modregs[0] = xxtsp_regs[1];
    }
    if (mac & LMS7_CH_B) {
        cfgregs[1] = xxtsp_regs[0];
        modregs[1] = xxtsp_regs[1];
    }
    return lms7002m_spi_post(m, xxtsp_regs, SIZEOF_ARRAY(xxtsp_regs));
}

int lms7002m_xxtsp_int_dec(lms7002m_state_t* m, lms7002m_xxtsp_t tsp, unsigned intdec_ord)
{
    unsigned mac = GET_LMS7002M_LML_0X0020_MAC(m->reg_mac);
    if (mac == LMS7_CH_NONE)
        return -EINVAL;

    if (tsp == LMS_RXTSP) {
        SET_LMS7002M_RXTSP_0X0403_HBD_OVR(m->reg_rxtsp_hbdo_iq[0], intdec_ord - 1u);
        SET_LMS7002M_RXTSP_0X0403_HBD_OVR(m->reg_rxtsp_hbdo_iq[1], intdec_ord - 1u);
    } else {
        SET_LMS7002M_TXTSP_0X0203_HBI_OVR(m->reg_txtsp_hbdo_iq[0], intdec_ord - 1u);
        SET_LMS7002M_TXTSP_0X0203_HBI_OVR(m->reg_txtsp_hbdo_iq[1], intdec_ord - 1u);
    }

    uint16_t* hbd = (tsp == LMS_RXTSP) ? m->reg_rxtsp_hbdo_iq : m->reg_txtsp_hbdo_iq;
    uint16_t maca = m->reg_mac, macb = m->reg_mac;
    SET_LMS7002M_LML_0X0020_MAC(maca, LMS7_CH_A);
    SET_LMS7002M_LML_0X0020_MAC(macb, LMS7_CH_B);

    uint32_t regs[] = {
        MAKE_LMS7002M_REG_WR(LML_0x0020, maca),
        MAKE_LMS7002M_REG_WR((tsp == LMS_RXTSP) ? RXTSP_0x0403 : TXTSP_0x0203, hbd[0]),
        MAKE_LMS7002M_REG_WR(LML_0x0020, macb),
        MAKE_LMS7002M_REG_WR((tsp == LMS_RXTSP) ? RXTSP_0x0403 : TXTSP_0x0203, hbd[1]),
        MAKE_LMS7002M_REG_WR(LML_0x0020, m->reg_mac),
    };
    return lms7002m_spi_post(m, regs, SIZEOF_ARRAY(regs));
}

static int _lms7002m_xxtsp_wregwith_dspcfg(lms7002m_state_t* m, lms7002m_xxtsp_t tsp, uint32_t* regs, const unsigned reg_count)
{
    unsigned mac = GET_LMS7002M_LML_0X0020_MAC(m->reg_mac);
    if (mac == LMS7_CH_NONE)
        return -EINVAL;

    uint16_t* dscpcfg = (tsp == LMS_RXTSP) ? m->reg_rxtsp_dscpcfg : m->reg_txtsp_dscpcfg;
    uint16_t maca = m->reg_mac, macb = m->reg_mac;
    SET_LMS7002M_LML_0X0020_MAC(maca, LMS7_CH_A);
    SET_LMS7002M_LML_0X0020_MAC(macb, LMS7_CH_B);

    uint32_t regs_ab[] = {
        MAKE_LMS7002M_REG_WR(LML_0x0020, maca),
        MAKE_LMS7002M_REG_WR((tsp == LMS_RXTSP) ? RXTSP_0x040C : TXTSP_0x0208, dscpcfg[0]),
        MAKE_LMS7002M_REG_WR(LML_0x0020, macb),
        MAKE_LMS7002M_REG_WR((tsp == LMS_RXTSP) ? RXTSP_0x040C : TXTSP_0x0208, dscpcfg[1]),
        MAKE_LMS7002M_REG_WR(LML_0x0020, m->reg_mac),
    };

    uint32_t *pregs = (mac == LMS7_CH_AB) ? regs_ab : (mac == LMS7_CH_A) ? &regs_ab[1] : &regs_ab[3];
    const unsigned pregs_cnt = (mac == LMS7_CH_AB) ? SIZEOF_ARRAY(regs_ab) : 1;
    const unsigned all_regs_count = pregs_cnt + reg_count;
    uint32_t regs_all[all_regs_count];
    memcpy(regs_all, regs, reg_count * sizeof(uint32_t));
    memcpy(regs_all + reg_count, pregs, pregs_cnt * sizeof(uint32_t));

    return lms7002m_spi_post(m, regs_all, all_regs_count);
}

static void _lms7002m_mask_field_set(lms7002m_state_t* m, uint16_t reg[2], unsigned offset, unsigned mask, unsigned val)
{
    for (unsigned i = 0; i < 2; i++) {
        if (!_lms7002m_check_chan(m, i))
            continue;

        reg[i] = (reg[i] & ~mask) | ((val << offset) & mask);
    }
}

int lms7002m_rxtsp_dc_corr(lms7002m_state_t* m, bool byp, unsigned wnd)
{
    _lms7002m_mask_field_set(m, m->reg_rxtsp_dscpcfg, RXTSP_0X040C_DC_BYP_OFF, RXTSP_0X040C_DC_BYP_MSK, byp ? 1 : 0);
    uint32_t regs[] = {
        MAKE_LMS7002M_RXTSP_0x0404(0, wnd),
    };
    return _lms7002m_xxtsp_wregwith_dspcfg(m, LMS_RXTSP, regs, SIZEOF_ARRAY(regs));
}

int lms7002m_xxtsp_bypass(lms7002m_state_t* m, lms7002m_xxtsp_t tsp, bool bypass)
{
    const uint16_t rx_all = RXTSP_0X040C_CMIX_BYP_MSK | RXTSP_0X040C_AGC_BYP_MSK | RXTSP_0X040C_GFIR3_BYP_MSK |
                            RXTSP_0X040C_GFIR2_BYP_MSK | RXTSP_0X040C_GFIR1_BYP_MSK | RXTSP_0X040C_DC_BYP_MSK |
                            RXTSP_0X040C_GC_BYP_MSK | RXTSP_0X040C_PH_BYP_MSK;
    const uint16_t tx_all = TXTSP_0X0208_CMIX_BYP_MSK | TXTSP_0X0208_ISINC_BYP_MSK | TXTSP_0X0208_GFIR3_BYP_MSK |
                            TXTSP_0X0208_GFIR2_BYP_MSK | TXTSP_0X0208_GFIR1_BYP_MSK | TXTSP_0X0208_DC_BYP_MSK |
                            TXTSP_0X0208_GC_BYP_MSK | TXTSP_0X0208_PH_BYP_MSK;
    const uint16_t all = !bypass ? 0 : (tsp == LMS_RXTSP) ? rx_all : tx_all;
    const uint16_t* dscpcfg = (tsp == LMS_RXTSP) ? m->reg_rxtsp_dscpcfg : m->reg_txtsp_dscpcfg;

    if (_lms7002m_is_none(m))
        return -EINVAL;

    // The state keeps what is configured, the bypasses are added on the way to the chip only
    uint32_t regs[2 * 2 + 1], j = 0;
    for (unsigned i = 0; i < 2; i++) {
        if (!_lms7002m_check_chan(m, i))
            continue;

        uint16_t mac = m->reg_mac;
        SET_LMS7002M_LML_0X0020_MAC(mac, i + 1);
        regs[j++] = MAKE_LMS7002M_REG_WR(LML_0x0020, mac);
        regs[j++] = MAKE_LMS7002M_REG_WR((tsp == LMS_RXTSP) ? RXTSP_0x040C : TXTSP_0x0208, dscpcfg[i] | all);
    }
    regs[j++] = MAKE_LMS7002M_REG_WR(LML_0x0020, m->reg_mac);

    return lms7002m_spi_post(m, regs, j);
}

int lms7002m_xxtsp_test_shift(lms7002m_state_t* m, lms7002m_xxtsp_t tsp, int32_t fcw)
{
    if (_lms7002m_is_none(m))
        return -EINVAL;

    // The mixer stays in the path at fcw 0 as well, so that every reading goes the same way
    const uint16_t byp = (tsp == LMS_RXTSP) ?
        (RXTSP_0X040C_AGC_BYP_MSK | RXTSP_0X040C_GFIR3_BYP_MSK | RXTSP_0X040C_GFIR2_BYP_MSK | RXTSP_0X040C_GFIR1_BYP_MSK |
         RXTSP_0X040C_DC_BYP_MSK | RXTSP_0X040C_GC_BYP_MSK | RXTSP_0X040C_PH_BYP_MSK | ((fcw < 0) ? RXTSP_0X040C_CMIX_SC_MSK : 0)) :
        (TXTSP_0X0208_ISINC_BYP_MSK | TXTSP_0X0208_GFIR3_BYP_MSK | TXTSP_0X0208_GFIR2_BYP_MSK | TXTSP_0X0208_GFIR1_BYP_MSK |
         TXTSP_0X0208_DC_BYP_MSK | TXTSP_0X0208_GC_BYP_MSK | TXTSP_0X0208_PH_BYP_MSK | ((fcw < 0) ? TXTSP_0X0208_CMIX_SC_MSK : 0));
    const uint32_t afcw = (fcw < 0) ? (uint32_t)(-(int64_t)fcw) : (uint32_t)fcw;
    uint32_t regs[] = {
        (tsp == LMS_RXTSP) ? MAKE_LMS7002M_RXNCO_0x0442(afcw >> 16) : MAKE_LMS7002M_TXNCO_0x0242(afcw >> 16),
        (tsp == LMS_RXTSP) ? MAKE_LMS7002M_RXNCO_0x0443(afcw) : MAKE_LMS7002M_TXNCO_0x0243(afcw),
        (tsp == LMS_RXTSP) ? MAKE_LMS7002M_RXNCO_0x0440(1, 0, RXNCO_0X0440_MODE_FCW) : MAKE_LMS7002M_TXNCO_0x0240(1, 0, TXNCO_0X0240_MODE_FCW),
        MAKE_LMS7002M_REG_WR((tsp == LMS_RXTSP) ? RXTSP_0x040C : TXTSP_0x0208, byp),
    };
    return lms7002m_spi_post(m, regs, SIZEOF_ARRAY(regs));
}

int lms7002m_xxtsp_gen(lms7002m_state_t* m, lms7002m_xxtsp_t tsp, lms7002m_xxtsp_gen_t gen,
                       int16_t dci, int16_t dcq)
{
    uint16_t reg_cfg;
    reg_cfg = (uint16_t)MAKE_LMS7002M_RXTSP_0x0400(
        0,
        RXTSP_0X0400_CAPSEL_RSSI,
        RXTSP_0X0400_CAPSEL_ADC_RXTSP_INPUT,
        dci == 0 ? RXTSP_0X0400_TSGFC_FS : RXTSP_0X0400_TSGFC_NEG6DB,
        dcq == 0 ? RXTSP_0X0400_TSGFCW_DIV4 : RXTSP_0X0400_TSGFCW_DIV8,
        0,
        0,
        0,
        gen == XXTSP_DC ? RXTSP_0X0400_TSGMODE_DC : RXTSP_0X0400_TSGMODE_NCO,
        gen == XXTSP_NORMAL ? RXTSP_0X0400_INSEL_LML : RXTSP_0X0400_INSEL_TEST,
        0,
        1);

    uint32_t gen_regs[] = {
        MAKE_LMS7002M_REG_WR(tsp == LMS_RXTSP ? RXTSP_0x0400 : TXTSP_0x0200, reg_cfg),
        MAKE_LMS7002M_REG_WR(tsp == LMS_RXTSP ? RXTSP_0x040B : TXTSP_0x020C, dci),
        MAKE_LMS7002M_REG_WR(tsp == LMS_RXTSP ? RXTSP_0x0400 : TXTSP_0x0200, reg_cfg | RXTSP_0X0400_TSGDCLDI_MSK),
        MAKE_LMS7002M_REG_WR(tsp == LMS_RXTSP ? RXTSP_0x040B : TXTSP_0x020C, dcq),
        MAKE_LMS7002M_REG_WR(tsp == LMS_RXTSP ? RXTSP_0x0400 : TXTSP_0x0200, reg_cfg | RXTSP_0X0400_TSGDCLDQ_MSK),
    };

    return lms7002m_spi_post(m, gen_regs, gen == XXTSP_DC ? SIZEOF_ARRAY(gen_regs) : 1);
}

int lms7002m_xxtsp_cmix(lms7002m_state_t* m, lms7002m_xxtsp_t tsp, int32_t freq)
{
    // The two registers are laid out differently: CMIX_BYP is bit 7 in RXTSP 0x040C and bit 8 in TXTSP 0x0208,
    // where bit 7 is ISINC_BYP
    if (tsp == LMS_RXTSP) {
        _lms7002m_mask_field_set(m, m->reg_rxtsp_dscpcfg, RXTSP_0X040C_CMIX_BYP_OFF, RXTSP_0X040C_CMIX_BYP_MSK, freq == 0 ? 1 : 0);
        _lms7002m_mask_field_set(m, m->reg_rxtsp_dscpcfg, RXTSP_0X040C_CMIX_SC_OFF, RXTSP_0X040C_CMIX_SC_MSK, freq < 0 ? 1 : 0);
    } else {
        _lms7002m_mask_field_set(m, m->reg_txtsp_dscpcfg, TXTSP_0X0208_CMIX_BYP_OFF, TXTSP_0X0208_CMIX_BYP_MSK, freq == 0 ? 1 : 0);
        _lms7002m_mask_field_set(m, m->reg_txtsp_dscpcfg, TXTSP_0X0208_CMIX_SC_OFF, TXTSP_0X0208_CMIX_SC_MSK, freq < 0 ? 1 : 0);
    }

    if (freq < 0) {
        freq = -freq;
    }

    uint32_t regs[] = {
        (tsp == LMS_RXTSP) ? MAKE_LMS7002M_RXNCO_0x0442((uint32_t)freq >> 16) : MAKE_LMS7002M_TXNCO_0x0242((uint32_t)freq >> 16),
        (tsp == LMS_RXTSP) ? MAKE_LMS7002M_RXNCO_0x0443((uint32_t)freq) : MAKE_LMS7002M_TXNCO_0x0243((uint32_t)freq),
        (tsp == LMS_RXTSP) ? MAKE_LMS7002M_RXNCO_0x0440(1, 0, RXNCO_0X0440_MODE_FCW) : MAKE_LMS7002M_TXNCO_0x0240(1, 0, TXNCO_0X0240_MODE_FCW),
    };

    return _lms7002m_xxtsp_wregwith_dspcfg(m, tsp, regs, SIZEOF_ARRAY(regs));
}

int lms7002m_xxtsp_iq_gcorr(lms7002m_state_t* m, lms7002m_xxtsp_t tsp, unsigned ig, unsigned qg)
{
    uint16_t *dscpcfg = (tsp == LMS_RXTSP) ? m->reg_rxtsp_dscpcfg : m->reg_txtsp_dscpcfg;
    _lms7002m_mask_field_set(m, dscpcfg, RXTSP_0X040C_GC_BYP_OFF, RXTSP_0X040C_GC_BYP_MSK, (ig == 0 && qg == 0) ? 1 : 0);

    uint32_t regs[] = {
        (tsp == LMS_RXTSP) ? MAKE_LMS7002M_RXTSP_0x0401(qg) : MAKE_LMS7002M_TXTSP_0x0201(qg),
        (tsp == LMS_RXTSP) ? MAKE_LMS7002M_RXTSP_0x0402(ig) : MAKE_LMS7002M_TXTSP_0x0202(ig),
    };

    return _lms7002m_xxtsp_wregwith_dspcfg(m, tsp, regs, SIZEOF_ARRAY(regs));
}

int lms7002m_xxtsp_iq_phcorr(lms7002m_state_t* m, lms7002m_xxtsp_t tsp, int acorr)
{
    uint16_t *dscpcfg = (tsp == LMS_RXTSP) ? m->reg_rxtsp_dscpcfg : m->reg_txtsp_dscpcfg;
    _lms7002m_mask_field_set(m, dscpcfg, RXTSP_0X040C_PH_BYP_OFF, RXTSP_0X040C_PH_BYP_MSK, (acorr == 0) ? 1 : 0);

    if (tsp == LMS_RXTSP) {
        if (m->reg_mac & LMS7_CH_A) {
            SET_LMS7002M_RXTSP_0X0403_IQCORR(m->reg_rxtsp_hbdo_iq[0], acorr);
        }
        if (m->reg_mac & LMS7_CH_B) {
            SET_LMS7002M_RXTSP_0X0403_IQCORR(m->reg_rxtsp_hbdo_iq[1], acorr);
        }
    } else {
        if (m->reg_mac & LMS7_CH_A) {
            SET_LMS7002M_TXTSP_0X0203_IQCORR(m->reg_txtsp_hbdo_iq[0], acorr);
        }
        if (m->reg_mac & LMS7_CH_B) {
            SET_LMS7002M_TXTSP_0X0203_IQCORR(m->reg_txtsp_hbdo_iq[1], acorr);
        }
    }

    // hbbovr should be the same for both channels, no need to set individual values for A & B
    uint16_t* hbd = (tsp == LMS_RXTSP) ? m->reg_rxtsp_hbdo_iq : m->reg_txtsp_hbdo_iq;
    uint32_t regs[] = {
        MAKE_LMS7002M_REG_WR((tsp == LMS_RXTSP) ? RXTSP_0x0403 : TXTSP_0x0203, hbd[ m->reg_mac & LMS7_CH_A ? 0 : 1 ]),
    };
    return lms7002m_spi_post(m, regs, SIZEOF_ARRAY(regs));
}


int lms7002m_rfe_path(lms7002m_state_t* m, lms7002m_rfe_path_t p, lms7002m_rfe_mode_t mode)
{
    if (_lms7002m_is_none(m))
        return -EINVAL;

    for (unsigned i = 0; i < 2; i++) {
        if (!_lms7002m_check_chan(m, i))
            continue;

        m->rfe[i].en = mode != RFE_MODE_DISABLE;
        m->rfe[i].lb = mode == RFE_MODE_LOOPBACKRF || mode == RFE_MODE_LOOPBACKRF_ISOLATED;
        m->rfe[i].lbiso = mode == RFE_MODE_LOOPBACKRF_ISOLATED;
        m->rfe[i].path = p;
    }

    SET_LMS7002M_SXX_0X0124_EN_DIR_RFE(m->reg_en_dir[0], m->rfe[0].en || m->rfe[1].en);
    SET_LMS7002M_SXX_0X0124_EN_DIR_RFE(m->reg_en_dir[1], m->rfe[1].en);

    uint32_t regs[2 * 5 + 1], j = 0;
    for (unsigned i = 0; i < 2; i++) {
        uint16_t mac = m->reg_mac;
        SET_LMS7002M_LML_0X0020_MAC(mac, i + 1);
        regs[j++] = MAKE_LMS7002M_REG_WR(LML_0x0020, mac);
        regs[j++] = MAKE_LMS7002M_REG_WR(SXX_0x0124, m->reg_en_dir[i]);
        regs[j++] = _lms7002m_rfe_pd_reg(m, i);
        regs[j++] = MAKE_LMS7002M_RFE_0x010D(m->rfe[i].path,
                                             1,
                                             !m->rfe[i].en || (m->rfe[i].lb && (m->rfe[i].path == RFE_LNAW || m->rfe[i].path == RFE_LNAH ? 0 : 1)),
                                             !m->rfe[i].en || (m->rfe[i].lb && (m->rfe[i].path == RFE_LNAL ? 0 : 1)),
                                             !m->rfe[i].en || m->rfe[i].lbiso || (!m->rfe[i].lb && (m->rfe[i].path == RFE_LNAL ? 0 : 1)),
                                             !m->rfe[i].en || m->rfe[i].lbiso || (!m->rfe[i].lb && (m->rfe[i].path == RFE_LNAW ? 0 : 1)),
                                             (i == 0) && m->rfe[i + 1].en);
        regs[j++] = _lms7002m_rfe_ict_reg(m, i);
    };
    regs[j++] = MAKE_LMS7002M_REG_WR(LML_0x0020, m->reg_mac);

    return lms7002m_spi_post(m, regs, j);
}

int lms7002m_rfe_qgen_restart(lms7002m_state_t* m)
{
    const unsigned mac = GET_LMS7002M_LML_0X0020_MAC(m->reg_mac);
    int res = 0, res2;

    if (mac == LMS7_CH_NONE)
        return -EINVAL;

    // RFE_0x010C of the channels as lms7002m_rfe_path() writes it: with the generator on
    const uint32_t rfe[2] = { _lms7002m_rfe_pd_reg(m, 0), _lms7002m_rfe_pd_reg(m, 1) };

    if (mac != LMS7_CH_AB) {
        // The chip is at the channel already
        const unsigned i = (mac == LMS7_CH_A) ? 0 : 1;
        uint32_t regs[] = {
            rfe[i] | RFE_0X010C_PD_QGEN_RFE_MSK,
            rfe[i],
        };
        return lms7002m_spi_post(m, regs, SIZEOF_ARRAY(regs));
    }

    uint16_t sxr = 0;
    res = res ? res : lms7002m_mac_set(m, LMS7_CH_A);
    res = res ? res : lms7002m_spi_rd(m, SXX_0x011C, &sxr);

    if (!res) {
        uint16_t mac_a = m->reg_mac, mac_b = m->reg_mac, mac_ab = m->reg_mac;
        SET_LMS7002M_LML_0X0020_MAC(mac_a, LMS7_CH_A);
        SET_LMS7002M_LML_0X0020_MAC(mac_b, LMS7_CH_B);
        SET_LMS7002M_LML_0X0020_MAC(mac_ab, LMS7_CH_AB);

        // SXR is at MAC A, where the chip is now
        uint32_t regs[8], j = 0;
        regs[j++] = MAKE_LMS7002M_REG_WR(SXX_0x011C, sxr | SXX_0X011C_PD_FDIV_MSK);
        if (rfe[0] == rfe[1]) {
            regs[j++] = MAKE_LMS7002M_REG_WR(LML_0x0020, mac_ab);
            regs[j++] = rfe[0] | RFE_0X010C_PD_QGEN_RFE_MSK;
            regs[j++] = rfe[0];
        } else {
            regs[j++] = rfe[0] | RFE_0X010C_PD_QGEN_RFE_MSK;
            regs[j++] = MAKE_LMS7002M_REG_WR(LML_0x0020, mac_b);
            regs[j++] = rfe[1] | RFE_0X010C_PD_QGEN_RFE_MSK;
            regs[j++] = MAKE_LMS7002M_REG_WR(LML_0x0020, mac_a);
            regs[j++] = rfe[0];
            regs[j++] = MAKE_LMS7002M_REG_WR(LML_0x0020, mac_b);
            regs[j++] = rfe[1];
        }
        res = lms7002m_spi_post(m, regs, j);

        // The LO back on, whatever the writes above returned
        uint32_t regs_lo[] = {
            MAKE_LMS7002M_REG_WR(LML_0x0020, mac_a),
            MAKE_LMS7002M_REG_WR(SXX_0x011C, sxr),
        };
        res2 = lms7002m_spi_post(m, regs_lo, SIZEOF_ARRAY(regs_lo));
        res = res ? res : res2;
    }

    res2 = lms7002m_mac_set(m, mac);
    return res ? res : res2;
}

static int _lms7002m_rfe_update_gains(lms7002m_state_t* m)
{
    uint32_t regs[2 * 4 + 1], j = 0;
    for (unsigned i = 0; i < 2; i++) {
        // The TIA pole moves with its gain step: the feedback and compensation of the step go with it
        const struct lms7002m_tia_comp *tc = &m->tia_comp[i][m->rfe[i].tia];
        uint16_t mac = m->reg_mac;
        SET_LMS7002M_LML_0X0020_MAC(mac, i + 1);
        regs[j++] = MAKE_LMS7002M_REG_WR(LML_0x0020, mac);
        regs[j++] = MAKE_LMS7002M_RFE_0x0112(tc->ccomp, tc->cfb);
        regs[j++] = MAKE_LMS7002M_RFE_0x0114(tc->rcomp, LMS7002M_RFB_TIA_RESET);
        regs[j++] = MAKE_LMS7002M_RFE_0x0113(
            m->rfe[i].lb ? 1 : m->rfe[i].lna,
            m->rfe[i].lb ? m->rfe[i].lbg : 0,
            m->rfe[i].tia);
    };

    regs[j++] = MAKE_LMS7002M_REG_WR(LML_0x0020, m->reg_mac);
    return lms7002m_spi_post(m, regs, j);
}

enum {
    IGNORE_IDX = 100000, // Not allowed tap
};

// Attenuation in dB * 10 against the register code
static const int s_lna_attens[] = {
    IGNORE_IDX, 300, 270, 240, 210, 180, 150, 120, 90, 60, 50, 40, 30, 20, 10, 0
};
static const int s_tia_attens[] = {
    IGNORE_IDX, 120, 30, 0
};
static const int s_lb_attens[] = {
    400, 240, 170, 140, 110, 90, 75, 62, 50, 40, 30, 24, 16, 10, 5, 0
};

// The first step that attenuates no more than asked: a value from the list gives its own step, a value between two
// steps gives the one with more gain
static unsigned _find_idx(int value, const int* list, unsigned count)
{
    unsigned i;
    for (i = 0; i < count; i++) {
        if (list[i] == IGNORE_IDX)
            continue;

        if (list[i] <= value)
            break;
    }
    return i;
}

int lms7002m_rfe_gain_get(lms7002m_state_t* m, lms7002m_rfe_gain_t gain, int *goutx10)
{
    if (_lms7002m_is_none(m))
        return -EINVAL;

    const unsigned i = _lms7002m_check_chan(m, 0) ? 0 : 1;
    switch (gain) {
    case RFE_GAIN_LNA: *goutx10 = -s_lna_attens[m->rfe[i].lna]; break;
    case RFE_GAIN_TIA: *goutx10 = -s_tia_attens[m->rfe[i].tia]; break;
    case RFE_GAIN_RFB: *goutx10 = -s_lb_attens[m->rfe[i].lbg]; break;
    default: return -EINVAL;
    }
    return 0;
}

int lms7002m_rfe_tia_comp(lms7002m_state_t* m, int tia_gainx10, struct lms7002m_tia_comp comp)
{
    if (_lms7002m_is_none(m))
        return -EINVAL;

    const unsigned idx = _find_idx(-tia_gainx10, s_tia_attens, SIZEOF_ARRAY(s_tia_attens) - 1);
    for (unsigned i = 0; i < 2; i++) {
        if (_lms7002m_check_chan(m, i))
            m->tia_comp[i][idx] = comp;
    }
    return _lms7002m_rfe_update_gains(m);
}

int lms7002m_rfe_tia_bias(lms7002m_state_t* m, unsigned ict_main)
{
    if (_lms7002m_is_none(m) || ict_main > 31)
        return -EINVAL;

    for (unsigned i = 0; i < 2; i++) {
        if (_lms7002m_check_chan(m, i))
            m->tia_ict[i] = (uint8_t)ict_main;
    }
    return _lms7002m_chan_reg_wr(m, _lms7002m_rfe_ict_reg(m, 0), _lms7002m_rfe_ict_reg(m, 1));
}

int lms7002m_rfe_tia_comp_get(lms7002m_state_t* m, int tia_gainx10, struct lms7002m_tia_comp *comp)
{
    if (_lms7002m_is_none(m))
        return -EINVAL;

    const unsigned idx = _find_idx(-tia_gainx10, s_tia_attens, SIZEOF_ARRAY(s_tia_attens) - 1);
    *comp = m->tia_comp[_lms7002m_check_chan(m, 0) ? 0 : 1][idx];
    return 0;
}

void lms7002m_rfe_tia_comp_def(unsigned pole_hz, int tia_gainx10, struct lms7002m_tia_comp *comp)
{
    if (pole_hz == 0) {
        comp->cfb = 1;
        comp->ccomp = 0;
        comp->rcomp = 15;
        return;
    }

    // G_TIA_RFE 1 (-12 dB) has a lower feedback resistance than 2 and 3
    const bool low = (_find_idx(-tia_gainx10, s_tia_attens, SIZEOF_ARRAY(s_tia_attens) - 1) == 1);
    int cfb = (int)((low ? 5400e6 : 1680e6) / pole_hz) - (low ? 15 : 10);
    cfb = CLAMP(cfb, 1, 4095);
    comp->cfb = (uint16_t)cfb;
    comp->ccomp = (uint8_t)CLAMP(cfb / 100 + (low ? 1 : 0), 0, 15);
    comp->rcomp = (uint8_t)CLAMP(15 - cfb / 100, 0, 15);
}

int lms7002m_rfe_gain(lms7002m_state_t* m, lms7002m_rfe_gain_t gain, int gainx10, int *goutx10)
{
    unsigned idx;

    switch (gain) {
    case RFE_GAIN_LNA:
        idx = _find_idx(-gainx10, s_lna_attens, SIZEOF_ARRAY(s_lna_attens) - 1);
        if (goutx10)
            *goutx10 = -s_lna_attens[idx];
        goto update_vals;
    case RFE_GAIN_TIA:
        idx = _find_idx(-gainx10, s_tia_attens, SIZEOF_ARRAY(s_tia_attens) - 1);
        if (goutx10)
            *goutx10 = -s_tia_attens[idx];
        goto update_vals;
    case RFE_GAIN_RFB:
        idx = _find_idx(-gainx10, s_lb_attens, SIZEOF_ARRAY(s_lb_attens) - 1);
        if (goutx10)
            *goutx10 = -s_lb_attens[idx];
        goto update_vals;
    update_vals:
        for (unsigned i = 0; i < 2; i++) {
            if (!_lms7002m_check_chan(m, i))
                continue;

            switch (gain) {
            case RFE_GAIN_LNA: m->rfe[i].lna = idx; break;
            case RFE_GAIN_TIA: m->rfe[i].tia = idx; break;
            case RFE_GAIN_RFB: m->rfe[i].lbg = idx; break;
            default: break;
            }
        }
    default: break;
    }

    return _lms7002m_rfe_update_gains(m);
}


// TRF
int lms7002m_trf_path(lms7002m_state_t* m,lms7002m_trf_path_t path, lms7002m_trf_mode_t mode)
{
    if (_lms7002m_is_none(m))
        return -EINVAL;

    for (unsigned i = 0; i < 2; i++) {
        if (!_lms7002m_check_chan(m, i))
            continue;

        m->trf[i].en = mode != TRF_MODE_DISABLE;
        m->trf[i].lb = mode == TRF_MODE_LOOPBACK;
        m->trf[i].path = path;
    }

    SET_LMS7002M_SXX_0X0124_EN_DIR_TRF(m->reg_en_dir[0], m->trf[0].en || m->trf[1].en);
    SET_LMS7002M_SXX_0X0124_EN_DIR_TRF(m->reg_en_dir[1], m->trf[1].en);

    uint32_t regs[2 * 4 + 2], j = 0;
    for (unsigned i = 0; i < 2; i++) {
        uint16_t mac = m->reg_mac;
        SET_LMS7002M_LML_0X0020_MAC(mac, i + 1);
        regs[j++] = MAKE_LMS7002M_REG_WR(LML_0x0020, mac);
        regs[j++] = MAKE_LMS7002M_REG_WR(SXX_0x0124, m->reg_en_dir[i]);
        regs[j++] = _lms7002m_trf_en_reg(m, i);
        regs[j++] = MAKE_LMS7002M_TRF_0x0101(
            3,     //F_TXPAD_TRF,
            m->trf[i].lb ? m->trf[i].lbloss : LB_LOSS_24,  //L_LOOPB_TXPAD_TRF,
            m->trf[i].gain,    //LOSS_LIN_TXPAD_TRF,
            m->trf[i].gain,    //LOSS_MAIN_TXPAD_TRF,
            m->trf[i].lb);     //EN_LOOPB_TXPAD_TRF
    };
    regs[j++] = MAKE_LMS7002M_REG_WR(LML_0x0020, m->reg_mac);
    regs[j++] = MAKE_LMS7002M_TRF_0x0103(
        (path == TRF_B1) ? 1u : 0,
        (path == TRF_B2) ? 1u : 0,
        16, 18);

    return lms7002m_spi_post(m, regs, j);
}

int lms7002m_trf_gain(lms7002m_state_t* m, lms7002m_trf_gain_t gt, int gainx10, int *goutx10)
{
    if (_lms7002m_is_none(m))
        return -EINVAL;

    int atten = -gainx10 / 10;
    if (gt == TRF_GAIN_PAD) {
        if (atten > 52) {
            atten = 31;
            if (goutx10)
                *goutx10 = -520;
        } else if (atten > 10) {
            atten = (atten + 10) / 2;
            if (goutx10)
                *goutx10 = -10 * (atten * 2 - 10);
        } else {
            if (goutx10)
                *goutx10 = -10 * atten;
        }
    } else {
        if (atten > 24)
            atten = LB_LOSS_24;
        else if (atten > 20)
            atten = LB_LOSS_21;
        else if (atten > 13)
            atten = LB_LOSS_14;
        else
            atten = LB_LOSS_0;
    }


    for (unsigned i = 0; i < 2; i++) {
        if (!_lms7002m_check_chan(m, i))
            continue;

        if (gt == TRF_GAIN_PAD)
            m->trf[i].gain = atten;
        else
            m->trf[i].lbloss = atten;
    }


    uint32_t regs[2 * 3 + 2], j = 0;
    for (unsigned i = 0; i < 2; i++) {
        uint16_t mac = m->reg_mac;
        unsigned lb_loss = m->trf[i].lb ? m->trf[i].lbloss : LB_LOSS_24;
        unsigned main_gain = m->trf[i].gain;
        SET_LMS7002M_LML_0X0020_MAC(mac, i + 1);
        regs[j++] = MAKE_LMS7002M_REG_WR(LML_0x0020, mac);
        regs[j++] = MAKE_LMS7002M_TRF_0x0101(
            3,              // F_TXPAD_TRF,
            lb_loss,        // L_LOOPB_TXPAD_TRF,
            main_gain,      // LOSS_LIN_TXPAD_TRF,
            main_gain,      // LOSS_MAIN_TXPAD_TRF,
            m->trf[i].lb);  // EN_LOOPB_TXPAD_TRF

        USDR_LOG("7002", USDR_LOG_INFO, "trf_gain[%d] lb_loss=%d loss=%d en_lb=%d\n",
                 i,  lb_loss, main_gain, m->trf[i].lb);
    };
    regs[j++] = MAKE_LMS7002M_REG_WR(LML_0x0020, m->reg_mac);

    return lms7002m_spi_post(m, regs, j);
}

int lms7002m_trf_gain_lb_off(lms7002m_state_t* m)
{
    if (_lms7002m_is_none(m))
        return -EINVAL;

    uint32_t regs[2 * 3 + 2], j = 0;
    for (unsigned i = 0; i < 2; i++) {
        uint16_t mac = m->reg_mac;
        SET_LMS7002M_LML_0X0020_MAC(mac, i + 1);
        regs[j++] = MAKE_LMS7002M_REG_WR(LML_0x0020, mac);
        regs[j++] = MAKE_LMS7002M_TRF_0x0101(
            3,     //F_TXPAD_TRF,
            LB_LOSS_24,        //L_LOOPB_TXPAD_TRF,
            m->trf[i].gain,    //LOSS_LIN_TXPAD_TRF,
            m->trf[i].gain,    //LOSS_MAIN_TXPAD_TRF,
            m->trf[i].lb);     //EN_LOOPB_TXPAD_TRF

        USDR_LOG("7002", USDR_LOG_INFO, "trf_gain[%d] lb_loss=%d loss=%d en_lb=%d\n",
                 i,  LB_LOSS_24, m->trf[i].gain, m->trf[i].lb);
    };
    regs[j++] = MAKE_LMS7002M_REG_WR(LML_0x0020, m->reg_mac);

    return lms7002m_spi_post(m, regs, j);
}

int lms7002m_trf_pad_raw(lms7002m_state_t* m, unsigned lb_loss, unsigned loss_lin, unsigned loss_main)
{
    if (_lms7002m_is_none(m))
        return -EINVAL;
    if (lb_loss > 3 || loss_lin > 31 || loss_main > 31)
        return -EINVAL;

    uint32_t regs[2 * 2 + 1], j = 0;
    for (unsigned i = 0; i < 2; i++) {
        if (!_lms7002m_check_chan(m, i))
            continue;

        uint16_t mac = m->reg_mac;
        SET_LMS7002M_LML_0X0020_MAC(mac, i + 1);
        regs[j++] = MAKE_LMS7002M_REG_WR(LML_0x0020, mac);
        regs[j++] = MAKE_LMS7002M_TRF_0x0101(
            3,              // F_TXPAD_TRF,
            lb_loss,        // L_LOOPB_TXPAD_TRF,
            loss_lin,       // LOSS_LIN_TXPAD_TRF,
            loss_main,      // LOSS_MAIN_TXPAD_TRF,
            m->trf[i].lb);  // EN_LOOPB_TXPAD_TRF
    }
    regs[j++] = MAKE_LMS7002M_REG_WR(LML_0x0020, m->reg_mac);

    return lms7002m_spi_post(m, regs, j);
}

int lms7002m_trf_lobuf_restart(lms7002m_state_t* m)
{
    // TRF_0x0100 of the channels as it is now: with the buffer on
    const uint32_t trf[2] = { _lms7002m_trf_en_reg(m, 0), _lms7002m_trf_en_reg(m, 1) };
    int res = 0;
    res = res ? res : _lms7002m_chan_reg_wr(m, trf[0] | TRF_0X0100_PD_TLOBUF_TRF_MSK, trf[1] | TRF_0X0100_PD_TLOBUF_TRF_MSK);
    res = res ? res : _lms7002m_chan_reg_wr(m, trf[0], trf[1]);
    return res;
}

int lms7002m_tx_analog_en(lms7002m_state_t* m, bool en)
{
    int res = 0;
    if (_lms7002m_is_none(m))
        return -EINVAL;

    for (unsigned i = 0; i < 2; i++) {
        if (!_lms7002m_check_chan(m, i))
            continue;

        m->tx_analog_off[i] = !en;
    }
    res = res ? res : _lms7002m_chan_reg_wr(m, _lms7002m_tbb_en_reg(m, 0), _lms7002m_tbb_en_reg(m, 1));
    res = res ? res : _lms7002m_chan_reg_wr(m, _lms7002m_trf_en_reg(m, 0), _lms7002m_trf_en_reg(m, 1));
    return res;
}

// RBB
int lms7002m_rbb_path(lms7002m_state_t* m, lms7002m_rbb_path_t path, lms7002m_rbb_mode_t mode)
{
    bool en = mode != RBB_MODE_DISABLE;
    _lms7002m_mask_field_set(m, m->reg_en_dir, SXX_0X0124_EN_DIR_RBB_OFF, SXX_0X0124_EN_DIR_RBB_MSK, en);

    uint32_t rbb_regs[] = {
        MAKE_LMS7002M_RBB_0x0115(
            (mode == RBB_MODE_LOOPBACK && path == RBB_HBF) ? 1u : 0,
            (mode == RBB_MODE_LOOPBACK && path == RBB_LBF) ? 1u : 0,
            (path == RBB_HBF) ? 0 : 1u,
            (path == RBB_LBF) ? 0 : 1u,
            0,
            en),

        MAKE_LMS7002M_RBB_0x0118(
            (path == RBB_LBF) ? RBB_0X0118_INPUT_CTL_PGA_RBB_LPFL :
            (path == RBB_HBF) ? RBB_0X0118_INPUT_CTL_PGA_RBB_LPFH :
            (mode == RBB_MODE_LOOPBACK && path == RBB_BYP) ? RBB_0X0118_INPUT_CTL_PGA_RBB_TBB : RBB_0X0118_INPUT_CTL_PGA_RBB_BYPASS,
            24,
            24),
    };

    return lms7002m_spi_post(m, rbb_regs, SIZEOF_ARRAY(rbb_regs));
}


int lms7002m_rbb_pga(lms7002m_state_t* m, int gainx10)
{
    static const uint8_t rcc_corr[] = { 31, 30, 29, 29, 28, 27, 26, 26, 25, 24, 24, 23, 23, 22, 22, 21,
                                        21, 20, 20, 19, 19, 19, 18, 18, 18, 17, 17, 17, 16, 16, 16, 16 };
    if (gainx10 < 0)
        gainx10 = 0;
    else if (gainx10 > 310)
        gainx10 = 310;

    unsigned gain = gainx10 / 10;
    unsigned rcc_ctl = rcc_corr[gain];
    unsigned c_ctl = (gain < 8) ? 3u : (gain < 13) ? 2u : (gain < 21) ? 1u : 0;

    for (unsigned i = 0; i < 2; i++) {
        if (_lms7002m_check_chan(m, i))
            m->rbb[i].pga = gain;
    }

    uint32_t regs[] = {
        MAKE_LMS7002M_RBB_0x0119(0, 20, 20, gain),
        MAKE_LMS7002M_RBB_0x011A(rcc_ctl, c_ctl)
    };
    return lms7002m_spi_post(m, regs, SIZEOF_ARRAY(regs));
}

int lms7002m_rbb_lpf_raw(lms7002m_state_t* m, lms7002m_lpf_params_t params)
{
    uint32_t regs[] = {
        MAKE_LMS7002M_RBB_0x0116(params.r, params.rcc, params.c),
        MAKE_LMS7002M_RBB_0x0117(params.rcc, params.c),
    };
    return lms7002m_spi_post(m, regs, SIZEOF_ARRAY(regs));
}

int lms7002m_rbb_lpf_def(unsigned bw, bool lpf_l, lms7002m_lpf_params_t *params)
{
    if (lpf_l) {
        int rcc_ctl_lpfl_rbb = 0;
        int c_ctl_lpfl_rbb = (int)(2160000000U/bw - 103);

        c_ctl_lpfl_rbb = CLAMP(c_ctl_lpfl_rbb, 0, 2047);

        if (bw > 15000000)
            rcc_ctl_lpfl_rbb = 5;
        else if (bw > 10000000)
            rcc_ctl_lpfl_rbb = 4;
        else if (bw > 5000000)
            rcc_ctl_lpfl_rbb = 3;
        else if (bw > 3000000)
            rcc_ctl_lpfl_rbb = 2;
        else if (bw > 1400000)
            rcc_ctl_lpfl_rbb = 1;
        else
            rcc_ctl_lpfl_rbb = 0;

        params->rcc = rcc_ctl_lpfl_rbb;
        params->c = c_ctl_lpfl_rbb;
        params->r = 16;
    } else {
        int c_ctl_lpfh_rbb = (int)(6000.0e6/bw - 50);
        int rcc_ctl_lpfh_rbb = (int)(bw/10e6 - 3);

        c_ctl_lpfh_rbb = CLAMP(c_ctl_lpfh_rbb, 0, 255);
        rcc_ctl_lpfh_rbb = CLAMP(rcc_ctl_lpfh_rbb, 0, 7);

        params->rcc = rcc_ctl_lpfh_rbb;
        params->c = c_ctl_lpfh_rbb;
        params->r = 16;
    }

    return 0;
}

int lms7002m_rbb_lpfh_flat_def(unsigned bw, lms7002m_lpf_params_t *params)
{
    // Measured on xSDR with C_CTL 0 .. 50: with RCC_CTL at 0 the ladder is 6 % wider than at 7 (124 against 117 MHz
    // at C_CTL 0) and peaks by 3.0 dB under its corner in place of 3.3 .. 4.1 dB; 2 and 4 are in between. Its corner
    // is at 7500 MHz / (C_CTL + 60) within 1 %, which meets lms7002m_rbb_lpf_def() at 100 MHz
    int c_ctl_lpfh_rbb = (int)(7500.0e6/bw - 60);
    params->rcc = 0;
    params->c = CLAMP(c_ctl_lpfh_rbb, 0, 255);
    params->r = 16;
    return 0;
}

int lms7002m_tbb_path(lms7002m_state_t* m, lms7002m_tbb_path_t path, lms7002m_tbb_mode_t mode)
{
    bool en = mode != TBB_MODE_DISABLE;
    _lms7002m_mask_field_set(m, m->reg_en_dir, SXX_0X0124_EN_DIR_TBB_OFF, SXX_0X0124_EN_DIR_TBB_MSK, en);

    if (mode == TBB_MODE_LOOPBACK_DAC)
        path = TBB_BYP;

    for (unsigned i = 0; i < 2; i++) {
        if (!_lms7002m_check_chan(m, i))
            continue;

        m->tbb[i].path = path;
        m->tbb[i].mode = mode;
    }

    // By channel: one of them may be held off by lms7002m_tx_analog_en(), and the capacitors can differ
    int res = _lms7002m_chan_reg_wr(m, _lms7002m_tbb_en_reg(m, 0), _lms7002m_tbb_en_reg(m, 1));
    res = res ? res : _lms7002m_chan_reg_wr(m, _lms7002m_tbb_lpf_reg(m, 0), _lms7002m_tbb_lpf_reg(m, 1));
    res = res ? res : _lms7002m_chan_reg_wr(m, _lms7002m_tbb_s5_reg(m, 0), _lms7002m_tbb_s5_reg(m, 1));
    return res;
}

// The resistors and the current amplifier gain of the TX filter as they were set before the corners were measured
// (the fits of the Lime MCU taken at bw itself, the ladder up to 20 MHz), kept for the gain they give
static void _lms7002m_tbb_lpf_lime(unsigned bw, bool lpf_l, int *r, int *cg)
{
    const double f = bw / 1e6;
    if (lpf_l) {
        *r = (int)(f*f*f*f*1.29858903647958E-16 - f*f*f*0.000110746929967704 + f*f*0.00277593485991029 + f*21.0384293169607 - 48.4092606238297);
        *cg = (int)((bw + 1000000) / 2000000);
    } else {
        *r = (int)(f*f*f*f*1.10383261611112E-06 - f*f*f*0.000210800032517545 + f*f*0.0190494874803309 + f*1.43317445923528 - 47.6950779298333);
        *cg = (int)((bw + 500000) / 1000000);
    }
    *r = CLAMP(*r, 0, 255);
    *cg = CLAMP(*cg, 1, 63);
}

// The TX baseband (current amplifier, filter, real pole stage), measured on xSDR at CCAL 16 through the baseband
// loopback and on the RF output, which agree within 2 % on the ladder and read the biquad 4 .. 6 % lower on RF:
//  - 3 dB down at a + b * RCAL + c * RCAL^2: the ladder from 3.3 MHz (RCAL 0) to 22.3 MHz (255) within 2 %, the biquad
//    from 32 MHz (0) to 56 MHz (45) within 1.5 %; above that the biquad flattens out at about 80 MHz, and below
//    26 MHz it doesn't go at all (RCAL 0, CCAL 31)
//  - the ladder peaks under its corner: 0.5 dB at RCAL 90, 1.1 at 170, 2.2 at 255; the biquad doesn't
//  - the capacitors go as CCAL + 54 (CCAL 0 / 31: the corner 1.3 / 0.82 times the one at 16) and don't move the gain
//  - the passband gain goes as CG_IAMP * g / (RCAL + r0): it is 9.5 dB higher in the ladder than in the biquad at
//    RCAL 0 and the same CG_IAMP
struct tbb_fit { double a, b, c, g, r0; };
static const struct tbb_fit s_tbb_lad = { 3.298e6, 0.06730e6, 2.80e-5 * 1e6, 34.65, 45 };
static const struct tbb_fit s_tbb_hbf = { 32.27e6, 0.5370e6, 0, 15.49, 60 };
#define TBB_CCAL_C0  54.0

static double _tbb_corner(const struct tbb_fit *t, double r)
{
    return t->a + t->b * r + t->c * r * r;
}

int lms7002m_tbb_lpf_def(unsigned bw, bool lpf_l, lms7002m_lpf_params_t *params)
{
    const struct tbb_fit *t = lpf_l ? &s_tbb_lad : &s_tbb_hbf;
    bw = lpf_l ? CLAMP(bw, 1000000u, LMS7002M_TBB_LAD_MAX) : CLAMP(bw, LMS7002M_TBB_LAD_MAX, 80000000u);

    // 3 dB down at the corner, LMS7002M_LPF_CORNER(bw); past the ends of RCAL the capacitors take it on
    const double fc = LMS7002M_LPF_CORNER(bw);
    double r = (t->c != 0) ? (-t->b + sqrt(t->b * t->b - 4 * t->c * (t->a - fc))) / (2 * t->c) : (fc - t->a) / t->b;
    double c = LMS7002M_TBB_CCAL_RESET;
    if (r < 0 || r > 255) {
        r = (r < 0) ? 0 : 255;
        c = (LMS7002M_TBB_CCAL_RESET + TBB_CCAL_C0) * _tbb_corner(t, r) / fc - TBB_CCAL_C0;
    }
    params->r = (unsigned)CLAMP(lround(r), 0, 255);
    params->c = (unsigned)CLAMP(lround(c), 0, 31);
    params->s5 = 0;

    // The gain the bandwidth had before: the current amplifier makes up for the resistors (and for the filter
    // between 20 and 32 MHz, which was the biquad)
    int r_lime, cg_lime;
    const bool lime_l = bw <= 20000000u;
    const struct tbb_fit *tl = lime_l ? &s_tbb_lad : &s_tbb_hbf;
    _lms7002m_tbb_lpf_lime(lime_l ? bw : CLAMP(bw, 20000000u, 80000000u), lime_l, &r_lime, &cg_lime);
    const double gain = cg_lime * tl->g / (r_lime + tl->r0);
    params->rcc = (unsigned)CLAMP(lround(gain * (params->r + t->r0) / t->g), 1, 63);
    return 0;
}

// The real pole stage with its capacitors on, measured on xSDR through the baseband loopback with the ladder at RCAL 0:
// the baseband is 3 dB down at 0.0111 MHz * (RCAL_LPFS5 + 55) at CCAL 16 (0.8 .. 2.4 MHz for 17 .. 162), the pole
// scaling with the capacitors as the ladder does, from 0.9 MHz (CCAL 31, RCAL_LPFS5 0) to 4.3 MHz (CCAL 0, 255). After
// the ladder RCAL_LPFS5 doesn't move the gain (0.3 dB over the range). With CCAL 31 the ladder adds 3 .. 6 dB of
// rejection at twice the corner
#define TBB_S5_K    0.0111e6
#define TBB_S5_R0   55.0

int lms7002m_tbb_lpf_pole_def(unsigned bw, lms7002m_lpf_params_t *params)
{
    if (bw >= LMS7002M_TBB_POLE_MAX)
        return -EINVAL;

    lms7002m_tbb_lpf_def(bw, true, params);
    const double fc = LMS7002M_LPF_CORNER(bw);
    params->r = 0;
    params->c = (fc <= 2.2e6) ? 31 : LMS7002M_TBB_CCAL_RESET;
    const double code = fc / (TBB_S5_K * (LMS7002M_TBB_CCAL_RESET + TBB_CCAL_C0) / (params->c + TBB_CCAL_C0)) - TBB_S5_R0;
    params->s5 = (unsigned)CLAMP(lround(code), 0, 255) + 1;
    return 0;
}

// The current amplifier gain of the selected channel(s): what the filter asks for plus the correction of the channel,
// after the filter resistors when lpf is given
static int _lms7002m_tbb_iamp_wr(lms7002m_state_t* m, const lms7002m_lpf_params_t* lpf)
{
    if (_lms7002m_is_none(m))
        return -EINVAL;

    uint32_t regs[2 * 5 + 1], j = 0;
    for (unsigned i = 0; i < 2; i++) {
        if (!_lms7002m_check_chan(m, i))
            continue;

        uint16_t mac = m->reg_mac;
        int gc = CLAMP((int)m->reg_tbb_gc_corr[i] + (int)m->reg_tbb_gc[i], 1, 63);
        SET_LMS7002M_LML_0X0020_MAC(mac, i + 1);
        regs[j++] = MAKE_LMS7002M_REG_WR(LML_0x0020, mac);
        if (lpf) {
            regs[j++] = MAKE_LMS7002M_TBB_0x0109(lpf->r, lpf->r);
            regs[j++] = _lms7002m_tbb_lpf_reg(m, i);
            regs[j++] = _lms7002m_tbb_s5_reg(m, i);
        }
        regs[j++] = MAKE_LMS7002M_TBB_0x0108((unsigned)gc, 12, 12);
    }
    regs[j++] = MAKE_LMS7002M_REG_WR(LML_0x0020, m->reg_mac);

    return lms7002m_spi_post(m, regs, j);
}

int lms7002m_tbb_lpf_raw(lms7002m_state_t* m, lms7002m_lpf_params_t params)
{
    for (unsigned i = 0; i < 2; i++) {
        if (!_lms7002m_check_chan(m, i))
            continue;
        m->reg_tbb_gc[i] = params.rcc;
        m->tbb[i].ccal = (uint8_t)CLAMP(params.c, 0, 31);
        m->tbb[i].s5 = (uint16_t)CLAMP(params.s5, 0, 256);
    }
    return _lms7002m_tbb_iamp_wr(m, &params);
}

int lms7002m_tbb_gain(lms7002m_state_t* m, int8_t gain)
{
    for (unsigned i = 0; i < 2; i++) {
        if (_lms7002m_check_chan(m, i))
            m->reg_tbb_gc_corr[i] = gain;
    }
    return _lms7002m_tbb_iamp_wr(m, NULL);
}

lms7002m_trf_path_t lms7002m_trf_from_rfe_path(lms7002m_rfe_path_t rfe_path)
{
    switch (rfe_path) {
    case RFE_LNAL: return TRF_B2;
    case RFE_LNAW: return TRF_B1;
    case RFE_LNAH: return TRF_B1;
    default: return TRF_MUTE;
    }
}
