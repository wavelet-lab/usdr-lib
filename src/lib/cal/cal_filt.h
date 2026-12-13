#ifndef CAL_FILT_H
#define CAL_FILT_H

#include <usdr_port.h>

struct cfolat64 {
    float i, q;
};
typedef struct cfolat64 cfolat64_t;

// None of these functions allocates a buffer of the caller's size.
// The sums are kept in float: above about a million samples the results lose accuracy.

void convert_dump12_to_cfloat(const uint32_t* in, cfolat64_t* o, unsigned size);

// Mean and standard deviation of the magnitude; both are 0 for size 0
void calculate_mean_s_std(const cfolat64_t* d, const unsigned size, float* m, float* di);

// Reference signal of the given amplitude, period (in samples) and phase.
// -EINVAL, with nothing written, if the period is 0 or NaN
int cal_generate_iq(cfolat64_t* d, const unsigned size, float amp, float period, float ph);

// Subtract the average from each component; the averages are 0 for size 0
void cal_remove_dc(cfolat64_t* d, const unsigned size, float* pavg_i, float* pavg_q);

// Fit the reference signal to the samples.
// -EINVAL, with the outputs not written, if size is 0 or the period is 0 or NaN
int cal_find_best_fit(const cfolat64_t* d, const unsigned size, float amp, float period, float* mse_min, float *phase);
int cal_find_best_fit_ph_per(const cfolat64_t* d, const unsigned size, float amp, float *period_opt, float* mse_min, float* phase_opt);

// Largest difference to the reference signal in either component; 0 for size 0,
// NaN if the period is 0 or NaN
float cal_max_amp_error(const cfolat64_t* d, const unsigned size, float amp, float period, float ph);


#endif
