#include "cal_filt.h"
#include "opt_func.h"
#include "math.h"
#include <errno.h>
#include <limits.h>

void convert_dump12_to_cfloat(const uint32_t* in, cfolat64_t* o, unsigned size)
{
    for (unsigned i = 0; i < size; i++) {
        int16_t ii = (uint16_t)((in[i] & 0xfff) << 4);
        int16_t iq = (uint16_t)(((in[i] >> 12) & 0xfff) << 4);
        o[i].i = ii / 32768.0;
        o[i].q = iq / 32768.0;
    }
}

void cal_remove_dc(cfolat64_t* d, const unsigned size, float* pavg_i, float* pavg_q)
{
    float ai = 0, aq = 0;
    for (unsigned i = 0; i < size; i++) {
        ai += d[i].i;
        aq += d[i].q;
    }
    if (size > 0) {
        ai /= size;
        aq /= size;
    }

    for (unsigned i = 0; i < size; i++) {
        d[i].i -= ai;
        d[i].q -= aq;
    }

    if (pavg_i)
        *pavg_i = ai;
    if (pavg_q)
        *pavg_q = aq;
}


static inline float _cal_magnitude(const cfolat64_t* s)
{
    return sqrt(s->i * s->i + s->q * s->q);
}

void calculate_mean_s_std(const cfolat64_t* d, const unsigned size, float* m, float* di)
{
    float mean_s = 0;
    float std_s = 0;

    // The magnitude is computed twice, not kept: no buffer of the caller's size
    for (unsigned i = 0; i < size; i++) {
        mean_s += _cal_magnitude(&d[i]);
    }
    if (size > 0) {
        mean_s /= size;
    }

    for (unsigned i = 0; i < size; i++) {
        float v = _cal_magnitude(&d[i]);
        std_s += (v - mean_s) * (v - mean_s);
    }
    if (size > 0) {
        std_s /= size;
    }

    *m = mean_s;
    *di = sqrt(std_s);
}

// The phase is divided by the period
static inline bool _cal_period_valid(float period)
{
    return !isnan(period) && period != 0;
}

// Sample i of the reference signal
static inline cfolat64_t _cal_iq_sample(unsigned i, float amp, float period, float ph)
{
    cfolat64_t v;
    float s, c;
    float phase = ph + 2 * M_PI * i / period;
    sincosf(phase, &s, &c);

    v.i = s * amp;
    v.q = c * amp;
    return v;
}

int cal_generate_iq(cfolat64_t* d, const unsigned size, float amp, float period, float ph)
{
    if (!_cal_period_valid(period))
        return -EINVAL;

    for (unsigned i = 0; i < size; i++) {
        d[i] = _cal_iq_sample(i, amp, period, ph);
    }
    return 0;
}

// The reference is generated sample by sample: this runs once per optimiser
// step and must not put a buffer of the caller's size on the stack
static float _cal_mse_fit(const cfolat64_t* d, const unsigned size, float amp, float period, float ph)
{
    float err = 0;
    for (unsigned i = 0; i < size; i++) {
        cfolat64_t sig = _cal_iq_sample(i, amp, period, ph);
        err += sqrt((d[i].i - sig.i) * (d[i].i - sig.i) + (d[i].q - sig.q) * (d[i].q - sig.q));
    }
    return err;
}

// The optimiser works on int. A sum over many samples can exceed it, and NaN
// has no int value at all: both become the worst score
static int _cal_score(float v)
{
    if (!(v < (float)INT_MAX))
        return INT_MAX;
    if (v < (float)INT_MIN)
        return INT_MIN;
    return (int)v;
}

struct evaluate_mse_fit {
    const cfolat64_t* orig;
    unsigned size;
    float amp;
    float period;
    float phase;

    float scale_phase;
    float scale_period;
    float scale_result;
};
typedef struct evaluate_mse_fit evaluate_mse_fit_t;

static int _evaluate_mse_fit_fn(void* param, int value, int* func)
{
    evaluate_mse_fit_t* p = (evaluate_mse_fit_t*)param;
    float ph = value * p->scale_phase;
    float res = _cal_mse_fit(p->orig, p->size, p->amp, p->period, ph);
    *func = _cal_score(res * p->scale_result);
    return 0;
}

int cal_find_best_fit(const cfolat64_t* d, const unsigned size, float amp, float period, float* mse_min, float* phase_opt)
{
    const unsigned ph_steps = 1024;
    evaluate_mse_fit_t fd;
    int phase;
    int mse_val;
    int res;

    if (size == 0 || !_cal_period_valid(period))
        return -EINVAL;

    fd.orig = d;
    fd.size = size;
    fd.amp = amp;
    fd.period = period;

    fd.scale_phase = 2 * M_PI / ph_steps;
    fd.scale_result = 1000;

    res = find_golden_min(0, ph_steps - 1, &fd, &_evaluate_mse_fit_fn, &phase, &mse_val, 0);
    if (res)
        return res;

    *mse_min = mse_val / fd.scale_result;
    *phase_opt = phase * fd.scale_phase;
    return 0;
}


static int _evaluate_mse_fit_pp_fn(void* param, int val_param, int value, int* func)
{
    evaluate_mse_fit_t* p = (evaluate_mse_fit_t*)param;
    if (val_param == 0) {
        p->phase = value * p->scale_phase;
    } else {
        p->period = value / p->scale_period;
    }

    if (func == NULL)
        return 0;

    float res = _cal_mse_fit(p->orig, p->size, p->amp, p->period, p->phase);
    *func = _cal_score(res * p->scale_result);
    return 0;
}

int cal_find_best_fit_ph_per(const cfolat64_t* d, const unsigned size, float amp, float *period_opt, float* mse_min, float* phase_opt)
{
    const unsigned ph_steps = 1024;
    const unsigned STEPS = 2;
    evaluate_mse_fit_t fd;
    struct opt_iteration2d o[STEPS];

    int phase;
    int period;
    int mse_val;
    int res;

    if (size == 0)
        return -EINVAL;

    fd.orig = d;
    fd.size = size;
    fd.amp = amp;
    fd.period = 0;
    fd.phase = 0;

    fd.scale_phase = 2 * M_PI / ph_steps;
    fd.scale_result = 10000;
    fd.scale_period = 100;

    const int ph_max = ph_steps - 1;
    const int per_min = 8 * fd.scale_period;
    const int per_max = 384 * fd.scale_period;

    for (unsigned i = 0; i < STEPS; i++) {
        if (i == 0) {
            // The first stage gives the range of each parameter
            o[i].limit[0].min = 0;
            o[i].limit[0].max = ph_max;
            o[i].limit[1].min = per_min;
            o[i].limit[1].max = per_max;
        } else {
            // Later stages give offsets from the best point: wide enough to
            // reach the whole range again from wherever that point is
            o[i].limit[0].min = -ph_max;
            o[i].limit[0].max = ph_max;
            o[i].limit[1].min = -(per_max - per_min);
            o[i].limit[1].max = per_max - per_min;
        }
        o[i].func = _evaluate_mse_fit_pp_fn;
        o[i].sf = &find_golden_min;
        o[i].exparam = 0;
    }

    res = find_best_2d(&o[0], SIZEOF_ARRAY(o), &fd, 0, &phase, &period, &mse_val);
    if (res)
        return res;

    *mse_min = mse_val / fd.scale_result;
    *phase_opt = phase * fd.scale_phase;
    *period_opt = period / fd.scale_period;
    return 0;
}

float cal_max_amp_error(const cfolat64_t* d, const unsigned size, float amp, float period, float ph)
{
    if (!_cal_period_valid(period))
        return NAN;

    float err = 0;
    for (unsigned i = 0; i < size; i++) {
        cfolat64_t sig = _cal_iq_sample(i, amp, period, ph);
        float d_i = (d[i].i - sig.i);
        float d_q = (d[i].q - sig.q);

        if (d_i < 0)
            d_i = -d_i;
        if (d_q < 0)
            d_q = -d_q;

        if (err < d_i)
            err = d_i;
        if (err < d_q)
            err = d_q;
    }
    return err;
}

