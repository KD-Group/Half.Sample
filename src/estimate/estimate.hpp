#ifndef ESTIMATE_HPP
#define ESTIMATE_HPP

#include "../types.hpp"
#include <string>

namespace Estimate {

struct Quality {
    std::string fit_quality = "invalid";
    bool needs_longer_window = false;
    bool window_bias = false;
    double tau_low = -1, tau_high = -1;
    double fit_v_inf_low = -1, fit_v_inf_high = -1;
    double tau_uncertainty = -1, v_inf_uncertainty = -1;
    double fit_start_us = 0, fit_end_us = 0;
    int fit_cycles = 0;
};

struct EstimatedResult {
    Quality quality;
    double tau{};
    double w{}, b{};
    double loss{};
    double interval{};
    VectorPtr y;
    Vector time_us;

    EstimatedResult() = default;

    EstimatedResult(const Waveform& wave, double tau);

    void calculate_para();

    void calculate_loss();

    double margin();
};

EstimatedResult one_third_search(const Waveform& wave);

bool evaluate_charge(const std::vector<ChargeTrace>& traces, double tau, EstimatedResult& fit,
                     bool check_direction = false, Vector* offsets = nullptr, Vector* slopes = nullptr,
                     double* inverse = nullptr);

bool fit_adaptive(const std::vector<ChargeTrace>& traces, EstimatedResult& result);

bool has_curvature(const std::vector<ChargeTrace>& traces, double exponential_loss);

bool fit_charge(const std::vector<ChargeTrace>& traces, EstimatedResult& result);

EstimatedResult one_third_search_inner(const Waveform& wave);

EstimatedResult eigen_fit_exponential(const Waveform& wave);

bool is_wave_going_down(const Waveform& wave);

} // namespace Estimate

#endif
