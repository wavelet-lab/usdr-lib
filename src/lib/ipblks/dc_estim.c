// Copyright (c) 2026 Wavelet Lab
// SPDX-License-Identifier: MIT

#include "dc_estim.h"
#include <math.h>

enum {
    ADDR_DC_EST_RESET = 0,
    ADDR_DC_EST_ACCM = 1,
};

// TODO: fix wr bit to 1 for usdr!
static int _phy_rx_reg(lldev_t d, uint32_t llreg, bool wr, uint8_t bank, uint8_t addr, uint16_t val)
{
    uint32_t reg = (!wr ? 0x80000000 : 0) | (((uint32_t)bank & 0x7f) << 24) | ((uint32_t)addr << 16) | val;
    return lowlevel_reg_wr32(d, 0, llreg, reg);
}


int phy_dc_estim_start(lldev_t d, uint32_t llreg, bool start)
{
    return _phy_rx_reg(d, llreg, true, PHY_REG_RXBANK_DC_EST, ADDR_DC_EST_RESET, start ? 0 : 1);
}

int phy_dc_estim_accum(lldev_t d, uint32_t llreg, unsigned accum)
{
    return _phy_rx_reg(d, llreg, true, PHY_REG_RXBANK_DC_EST, ADDR_DC_EST_ACCM, accum);
}

int phy_dc_estim_get(lldev_t d, uint32_t llreg, enum dc_estimations v, int32_t* odata)
{
    int res = 0;
    res = res ? res : _phy_rx_reg(d, llreg, false, PHY_REG_RXBANK_DC_EST, v, 0);
    res = res ? res : lowlevel_reg_rd32(d, 0, llreg, (uint32_t*)odata);
    return res;
}


// The mean of the samples of channel chan_no over the accumulation after prev_gen, in LSB of the samples;
// -EAGAIN if it has not ended yet
int phy_rfe_mean_get(lldev_t d, uint32_t llreg, unsigned acc_norm, int prev_gen, unsigned chan_no,
                     double* oi, double* oq)
{
    int32_t val[2];
    int gen, gen_n;
    int res = 0;

    do {
        res = res ? res : phy_dc_estim_get(d, llreg, DC_ESTIM_GEN, &gen);
        if (res)
            return res;

        if (prev_gen == gen)
            return -EAGAIN;

        res = res ? res : phy_dc_estim_get(d, llreg, chan_no ? DC_ESTIM_BI : DC_ESTIM_AI, &val[0]);
        res = res ? res : phy_dc_estim_get(d, llreg, chan_no ? DC_ESTIM_BQ : DC_ESTIM_AQ, &val[1]);
        res = res ? res : phy_dc_estim_get(d, llreg, DC_ESTIM_GEN, &gen_n);
        if (res)
            return res;
    } while (gen != gen_n);

    *oi = (double)val[0] / acc_norm / 65536;
    *oq = (double)val[1] / acc_norm / 65536;

    USDR_LL_LOG(d, "XDEV", USDR_LOG_INFO, "%d->%d %d %d => %.3f %.3f\n",
                prev_gen, gen, val[0], val[1], *oi, *oq);
    return 0;
}

// Calculate power in dbfs
int phy_rfe_pwrdc_get(lldev_t d, uint32_t llreg, unsigned acc_norm, int prev_gen, unsigned chan_no,
                      unsigned range, int *meas1000db)
{
    double i, q;
    int res = phy_rfe_mean_get(d, llreg, acc_norm, prev_gen, chan_no, &i, &q);
    if (res)
        return res;

    *meas1000db = phy_dc_estim_dbfs(i, q, range);
    return 0;
}

int phy_dc_estim_dbfs(double i, double q, unsigned range)
{
    double pwr_d = (i * i + q * q) / ((double)range * range);
    if (pwr_d <= 1e-18)
        pwr_d = 1e-18;

    return (1000 * 10 * log10(pwr_d));
}

int phy_do_meas_nco_mean(lldev_t d, uint32_t llreg, int channel, unsigned acc_idx, double* oi, double* oq)
{
    int res = 0;
    int gen = 0;

    res = res ? res : phy_dc_estim_accum(d, llreg, acc_idx);
    res = res ? res : phy_dc_estim_start(d, llreg, false);
    res = res ? res : usleep(1);
    res = res ? res : phy_dc_estim_start(d, llreg, true);
    res = res ? res : phy_dc_estim_get(d, llreg, DC_ESTIM_GEN, &gen);
    if (res)
        return res;

    for (unsigned k = 0; k < 8000; k++) {
        res = phy_rfe_mean_get(d, llreg, acc_idx, gen, channel, oi, oq);
        if (res != -EAGAIN)
            return res;

        usleep(1000);
    }
    return -ETIMEDOUT;
}

int phy_do_meas_nco_avg(lldev_t d, uint32_t llreg, unsigned range, int channel, unsigned acc_idx, int* oaccum)
{
    double i = 0, q = 0;
    int res = phy_do_meas_nco_mean(d, llreg, channel, acc_idx, &i, &q);

    *oaccum = phy_dc_estim_dbfs(i, q, range);
    USDR_LL_LOG(d, "XDEV", USDR_LOG_INFO, "MEAS[%d] = %.3f\n", channel, *oaccum / 1e3);
    return res;
}
