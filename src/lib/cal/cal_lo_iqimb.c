// Copyright (c) 2023-2024 Wavelet Lab
// SPDX-License-Identifier: MIT

#include "cal_lo_iqimb.h"
#include <usdr_port.h>
#include <usdr_logging.h>
#include <limits.h>

static int _evaluate_rxtxlo(void* obj, int param, int val, int* func, bool rx, int mulf)
{
    struct calibrate_ops* ops = (struct calibrate_ops*)obj;
    unsigned cp = (rx) ? CORR_DIR_RX : CORR_DIR_TX;
    int res;

    switch (param) {
    case 0: cp |= CORR_PARAM_I; break;
    case 1: cp |= CORR_PARAM_Q; break;
    case 2: cp |= CORR_PARAM_A; break;
    case 3: cp |= CORR_PARAM_GIQ; break;
    default:
        return -EINVAL;
    }

    res = ops->set_corr_param(ops->param, ops->channel, cp, val);
    if (res)
        return res;

    // just set, don't measure
    if (func == NULL)
        return 0;

    res = ops->do_meas_nco_avg(ops->param, ops->channel, ops->deflogdur * mulf, func);
    if (res)
        return res;

    return 0;
}

static int _evaluate_rxlo(void* obj, int param, int val, int* func)
{
    return _evaluate_rxtxlo(obj, param, val, func, true, 1);
}

static int _evaluate_txlo(void* obj, int param, int val, int* func)
{
    return _evaluate_rxtxlo(obj, param, val, func, false, 1);
}

static int _evaluate_txlo_precise(void* obj, int param, int val, int* func)
{
    return _evaluate_rxtxlo(obj, param, val, func, false, 4);
}

static int _evaluate_rxaiq(void* obj, int param, int val, int* func)
{
    return _evaluate_rxtxlo(obj, 2 + param, val, func, true, 1);
}

static int _evaluate_txaiq(void* obj, int param, int val, int* func)
{
    return _evaluate_rxtxlo(obj, 2 + param, val, func, false, 1);
}

int calibrate_rxlo(struct calibrate_ops* ops)
{
    int res;
    struct opt_iteration2d o;
    o.limit[0] = ops->rxlo_iq_corr;
    o.limit[1] = ops->rxlo_iq_corr;
    o.func = _evaluate_rxlo;
    o.sf = &find_golden_min;
    o.exparam = 0;

    res = find_best_2d(&o, 1, ops, ops->defstop, &ops->i, &ops->q, &ops->bestmeas);
    if (res)
        return res;

    return 0;
}

int calibrate_txlo(struct calibrate_ops* ops)
{
    int res = 0;
    struct opt_iteration2d o[4];
    unsigned coarse = ops->coarse_mode;
    if (coarse >= SIZEOF_ARRAY(o)) {
        coarse = SIZEOF_ARRAY(o) - 1;
    }

    o[0].limit[0] = ops->txlo_iq_corr;
    o[0].limit[1] = ops->txlo_iq_corr;
    o[0].func = _evaluate_txlo;
    o[0].sf = &find_golden_min;
    o[0].exparam = 0;
    o[1].limit[0].max = ops->txlo_iq_corr.max / 8;
    o[1].limit[0].min = ops->txlo_iq_corr.min / 8;
    o[1].limit[1].max = ops->txlo_iq_corr.max / 8;
    o[1].limit[1].min = ops->txlo_iq_corr.min / 8;
    o[1].func = _evaluate_txlo;
    o[1].sf = &find_golden_min;
    o[1].exparam = 0;
    o[2].limit[0].max = 80;
    o[2].limit[0].min = -80;
    o[2].limit[1].max = 80;
    o[2].limit[1].min = -80;
    o[2].func = _evaluate_txlo;
    o[2].sf = &find_iterate_min;
    o[2].exparam = 4;
    o[3].limit[0].max = 8;
    o[3].limit[0].min = -8;
    o[3].limit[1].max = 8;
    o[3].limit[1].min = -8;
    o[3].func = _evaluate_txlo_precise;
    o[3].sf = &find_iterate_min;
    o[3].exparam = 0;

    // Set TX modulation to zero to not overload RX bypass

    res = ops->set_tx_testsig(ops->param, ops->channel, 347.123e5, 32);
    //res = ops->set_tx_testsig(ops->param, ops->channel, 0, 0);
    if (res)
        return res;

    // Set RX to be TXLO - sampl
    int32_t freqoff = (((int64_t)ops->rxsamplerate * ops->rxtxlo_frac) >> 31);

    USDR_LOG("UDEV", USDR_LOG_WARNING, "CAL_TXLO: Set RX measeure freq %d - %d (from %.3f)\n",
             ops->txfrequency, freqoff, ops->rxtxlo_frac / (float)INT_MAX);

    res = res ? res : ops->set_corr_param(ops->param, ops->channel, CORR_DIR_RX | CORR_OP_SET_FREQ,
                                          ops->txfrequency - freqoff);
    res = res ? res : ops->set_corr_param(ops->param, ops->channel, CORR_DIR_RX | CORR_OP_SET_BW,
                                          ABS(freqoff) * ops->rxbw_factor);
    //res = res ? res : ops->set_corr_param(ops->param, ops->channel, CORR_DIR_TX | CORR_OP_SET_BW,
    //                                      1e6);
    res = res ? res : ops->set_nco_rx_offset(ops->param, ops->channel, -freqoff);
    res = res ? res : find_best_2d(&o[0], SIZEOF_ARRAY(o) - coarse, ops, ops->defstop, &ops->i, &ops->q, &ops->bestmeas);

    return res;
}

// Steps from 0 within which a TX LO null may have a false one across 0, see calibrate_txlo_grid()
#define TXLO_GRID_SIGN_REACH 20

struct _txlo_grid
{
    struct calibrate_ops* ops;
    int step;
    int offset;
    int set[2]; // codes set last, INT_MIN if not known
};

static int _txlo_grid_code(const struct _txlo_grid* g, int k)
{
    return k * g->step + g->offset;
}

// Codes of the steps x and y set, unless set already
static int _txlo_grid_set(struct _txlo_grid* g, int x, int y)
{
    struct calibrate_ops* ops = g->ops;
    const int code[2] = { _txlo_grid_code(g, x), _txlo_grid_code(g, y) };
    int res;

    for (unsigned p = 0; p < 2; p++) {
        if (g->set[p] == code[p])
            continue;
        res = ops->set_corr_param(ops->param, ops->channel, CORR_DIR_TX | (p ? CORR_PARAM_Q : CORR_PARAM_I), code[p]);
        if (res)
            return res;
        g->set[p] = code[p];
    }
    return 0;
}

static int _evaluate_txlo_grid(void* obj, int x, int y, unsigned logdur, int* func)
{
    struct _txlo_grid* g = (struct _txlo_grid*)obj;
    int res = _txlo_grid_set(g, x, y);
    return res ? res : g->ops->do_meas_nco_avg(g->ops->param, g->ops->channel, logdur, func);
}

int calibrate_txlo_grid(struct calibrate_ops* ops, int step)
{
    static const int radius[] = { 16, 4, 2 };
    struct _txlo_grid g;
    struct opt_quad2d o;
    int res = 0;
    int x = 0, y = 0;

    if (step < 1)
        return -EINVAL;

    g.ops = ops;
    g.step = step;
    g.offset = step / 2;
    g.set[0] = g.set[1] = INT_MIN;

    // Steps of the grid within the range of the codes
    for (unsigned p = 0; p < 2; p++) {
        o.limit[p].min = -((g.offset - ops->txlo_iq_corr.min) / step);
        o.limit[p].max = (ops->txlo_iq_corr.max - g.offset) / step;
    }
    o.radius = radius;
    o.nradius = SIZEOF_ARRAY(radius);
    o.logdur_fit = ops->deflogdur;
    o.logdur_local = ops->deflogdur + 2;
    o.max_moves = 4;

    // No TX signal: the leakage with the TX idle is calibrated, and nothing else is in the RX band
    res = ops->set_tx_testsig(ops->param, ops->channel, 0, 0);
    if (res)
        return res;

    int32_t freqoff = (((int64_t)ops->rxsamplerate * ops->rxtxlo_frac) >> 31);

    USDR_LOG("UDEV", USDR_LOG_WARNING, "CAL_TXLO: Set RX measeure freq %u - %d (from %.3f), grid of %d codes\n",
             (unsigned)ops->txfrequency, freqoff, ops->rxtxlo_frac / (float)INT_MAX, step);

    res = res ? res : ops->set_corr_param(ops->param, ops->channel, CORR_DIR_RX | CORR_OP_SET_FREQ,
                                          ops->txfrequency - freqoff);
    res = res ? res : ops->set_corr_param(ops->param, ops->channel, CORR_DIR_RX | CORR_OP_SET_BW,
                                          ABS(freqoff) * ops->rxbw_factor);
    res = res ? res : ops->set_nco_rx_offset(ops->param, ops->channel, -freqoff);
    res = res ? res : find_quad_min_2d(&o, &g, _evaluate_txlo_grid, &x, &y, &ops->bestmeas);
    if (res)
        return res;

    // The DAC output steps where it crosses 0 (the LMS6002D, by some 12..15 LSB on either axis): the leakage
    // is a quadratic form on either side of 0 on its own, and a null near 0 may have a false one on the other
    // side, or the edge of that side may be a local minimum. A step near 0 on an axis is searched again on
    // the other side of 0 on that axis, and the lower of the two taken
    for (unsigned p = 0; p < 2; p++) {
        const int k = p ? y : x;
        if (k > TXLO_GRID_SIGN_REACH || k < -TXLO_GRID_SIGN_REACH)
            continue;

        struct opt_quad2d os = o;
        int sx = x, sy = y, sf, f_best, f_other;
        if (k >= 0) {
            os.limit[p].max = -1;
        } else {
            os.limit[p].min = 0;
        }
        if (os.limit[p].min > os.limit[p].max)
            continue;
        if (p) {
            sy = (k >= 0) ? -1 : 0;
        } else {
            sx = (k >= 0) ? -1 : 0;
        }
        res = find_quad_min_2d(&os, &g, _evaluate_txlo_grid, &sx, &sy, &sf);
        res = res ? res : _evaluate_txlo_grid(&g, x, y, o.logdur_local + 1, &f_best);
        res = res ? res : _evaluate_txlo_grid(&g, sx, sy, o.logdur_local + 1, &f_other);
        if (res)
            return res;

        USDR_LOG("UDEV", USDR_LOG_INFO, "CAL_TXLO: axis %u across 0: (%d, %d) %.1f dB vs (%d, %d) %.1f dB\n",
                 p, x, y, f_best / 1000.0, sx, sy, f_other / 1000.0);
        if (f_other < f_best) {
            x = sx;
            y = sy;
            ops->bestmeas = f_other;
        } else {
            ops->bestmeas = f_best;
        }
    }

    ops->i = _txlo_grid_code(&g, x);
    ops->q = _txlo_grid_code(&g, y);

    // The best one is left set
    return _txlo_grid_set(&g, x, y);
}

static int _calibrate_txpwr(struct calibrate_ops* ops, int32_t freqoffset, bool txcal, int* opwr)
{
    int ampl = 128;
    int pwr_r = -120000;
    int pwr_p = -120000;
    int res;

    for (; ampl <= 32768; ampl <<= 1) {
        res = ops->set_tx_testsig(ops->param, ops->channel, freqoffset, ampl - 1);
        if (res)
            return res;

        res = ops->do_meas_nco_avg(ops->param, ops->channel, ops->deflogdur, &pwr_r);
        if (res)
            return res;

        USDR_LOG("UDEV", USDR_LOG_WARNING, "CAL_IQIMB: Amp %d => %d pwr\n", ampl, pwr_r);

        // Twice the test signal gives 6 dB more while the loop is linear. Under 3 dB more the loop (the RX first)
        // clips and its images are no longer the IQ imbalance: back to the last amplitude
        if (ampl > 128 && pwr_r - pwr_p < 3000) {
            ampl >>= 1;
            res = ops->set_tx_testsig(ops->param, ops->channel, freqoffset, ampl - 1);
            res = res ? res : ops->do_meas_nco_avg(ops->param, ops->channel, ops->deflogdur, &pwr_r);
            if (res)
                return res;

            USDR_LOG("UDEV", USDR_LOG_WARNING, "CAL_IQIMB: Loop compressed, back to Amp %d => %d pwr\n", ampl, pwr_r);
            break;
        }
        if (pwr_r > -7000)
            break;
        pwr_p = pwr_r;
    }

    if (pwr_r < -10000) {
        for (unsigned gc = 0; gc < 32; gc++) {
            res = ops->set_corr_param(ops->param, ops->channel,
                                      CORR_OP_SET_GAIN | (txcal ? CORR_DIR_RX : CORR_DIR_TX), gc);
            if (res == -E2BIG) {
                break; // Reached maximum
            } else if (res) {
                return res;
            }

            res = ops->do_meas_nco_avg(ops->param, ops->channel, ops->deflogdur, &pwr_r);
            if (res)
                return res;

            USDR_LOG("UDEV", USDR_LOG_WARNING, "CAL_IQIMB: Extra gain %d => %d pwr\n", gc, pwr_r);
            if (pwr_r > -10000)
                break;
        }
    }

    *opwr = pwr_r;
    if (pwr_r < -70000) {
        USDR_LOG("UDEV", USDR_LOG_WARNING, "CAL_IQIMB: Signal is too low to perform calibration, giving up!\n");
        return -ENAVAIL; // Signal is too low to perform calibation
    }

    return 0;
}

int _calibrate_iqimb_generic(struct calibrate_ops* ops,
                             bool txcal,
                             int32_t freqoffset,
                             int32_t rximoff,
                             int32_t rxreoff,
                             evaluate_fnN_t func)
{
    int res = 0;
    int pwr_r;
    int pwr_i;
    int a, giq, b;
    struct opt_iteration2d o[3];
    unsigned coarse = ops->coarse_mode;
    if (coarse >= SIZEOF_ARRAY(o)) {
        coarse = SIZEOF_ARRAY(o) - 1;
    }

    int required_bw = MAX(ABS(rxreoff), ABS(rximoff));

    res = res ? res : ops->set_corr_param(ops->param, ops->channel, CORR_DIR_RX | CORR_OP_SET_BW,
                                          required_bw * ops->rxbw_factor);
    res = res ? res : ops->set_corr_param(ops->param, ops->channel, CORR_DIR_TX | CORR_OP_SET_BW,
                                          ABS(freqoffset) * ops->txbw_factor);
    res = res ? res : ops->set_nco_rx_offset(ops->param, ops->channel, rxreoff);
    res = res ? res : _calibrate_txpwr(ops, freqoffset, txcal, &pwr_r);

    if (res)
        return res;

    res = res ? res : ops->set_nco_rx_offset(ops->param, ops->channel, rximoff);
    res = res ? res : ops->do_meas_nco_avg(ops->param, ops->channel, ops->deflogdur, &pwr_i);
    if (res)
        return res;

    USDR_LOG("UDEV", USDR_LOG_WARNING, "CAL_IQIMB: Imbalance %d pwr (%d) BW=%.3f coarse=%d\n", pwr_i, pwr_r - pwr_i,
             required_bw / 1e6, coarse);
    // Probe AI and AQ, choice what path to go

    o[0].limit[0] = ops->rximb_ang_corr;
    o[0].limit[1] = ops->rximb_iq_corr;
    o[0].func = func;
    o[0].sf = &find_golden_min;
    o[0].exparam = 0;
    o[1].limit[0] = ops->rximb_ang_corr;
    o[1].limit[1] = ops->rximb_iq_corr;
    o[1].func = func;
    o[1].sf = &find_golden_min;
    o[1].exparam = 0;
    o[2].limit[0].max = 8;
    o[2].limit[0].min = -8;
    o[2].limit[1].max = 8;
    o[2].limit[1].min = -8;
    o[2].func = func;
    o[2].sf = &find_iterate_min;
    o[2].exparam = 0;

    res = find_best_2d(&o[0], SIZEOF_ARRAY(o) - coarse, ops, ops->defstop, &a, &giq, &b);
    if (res)
        return res;

    USDR_LOG("UDEV", USDR_LOG_WARNING, "CAL_IQIMB: Imbalance %d pwr (%d) improvement %d [PHA=%d IQ=%d]\n", b, pwr_r - b, pwr_i - b, a, giq);
    return 0;
}

int calibrate_rxiqimb(struct calibrate_ops* ops)
{
    int res;

    // Set RX to be TXLO - sampl
    int32_t freqoff = (((int64_t)ops->rxsamplerate * ops->rxiqimb_frac) >> 31);

    USDR_LOG("UDEV", USDR_LOG_WARNING, "CAL_RXIQIMB: Set RX measeure freq %u - %d = %.3f Mhz (from %.3f)\n",
             ops->rxfrequency, freqoff,
             ((unsigned)ops->rxfrequency + freqoff - ops->rxiqtmb_tx_off) / 1e6,
             ops->rxiqimb_frac / (float)INT_MAX);

    res = ops->set_corr_param(ops->param, ops->channel, CORR_DIR_TX | CORR_OP_SET_FREQ,
                              ops->rxfrequency + freqoff - ops->rxiqtmb_tx_off);
    if (res)
        return res;

    return _calibrate_iqimb_generic(ops, false,
                                    ops->rxiqtmb_tx_off,
                                    freqoff,
                                    -freqoff, _evaluate_rxaiq);
}


int calibrate_txiqimb(struct calibrate_ops* ops)
{
    int res;
    // Set RX to be TXLO - sampl
    int32_t freqoff = (((int64_t)ops->rxsamplerate * ops->txiqimb_frac) >> 31);
    int32_t rxiqimboff = (((int64_t)ops->rxsamplerate * ops->rxiqimb_frac) >> 31);

    int64_t freq = ops->txfrequency - freqoff;


    USDR_LOG("UDEV", USDR_LOG_WARNING, "CAL_TXIQIMB: Set RX measeure freq %.3f with expects peak at [%.3f %.3f] (from %.3f)\n",
             freq / 1e6,
             (-freqoff + rxiqimboff) / 1e6,
             (-freqoff - rxiqimboff) / 1e6,
             ops->txiqimb_frac / (float)INT_MAX);

    res = ops->set_corr_param(ops->param, ops->channel, CORR_DIR_RX | CORR_OP_SET_FREQ, freq);
    if (res)
        return res;

    return _calibrate_iqimb_generic(ops,
                                    true,
                                    rxiqimboff,
                                    -freqoff + rxiqimboff,
                                    -freqoff - rxiqimboff,
                                    _evaluate_txaiq);
}
