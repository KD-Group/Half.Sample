#ifndef INDEPENDENT_CYCLE_HPP
#define INDEPENDENT_CYCLE_HPP

#include <cstddef>
#include <vector>
#include "../types.hpp"

namespace Commander {
namespace Processor {

struct IndependentCycleResult {
    bool success = false;
    int candidate_waveforms = 0;
    int accepted_waveforms = 0;
    int discarded_waveforms = 0;
    int rejected_threshold_candidates = 0;
    int rejected_short_periods = 0;
    int rejected_long_periods = 0;
    int rejected_amplitude_cycles = 0;
    int rejected_baseline_cycles = 0;
    int rejected_shape_cycles = 0;
    std::vector<std::vector<double>> cycles;
    std::vector<ChargeTrace> charges;
    std::vector<double> cycle_vmaxs;
    std::vector<double> cycle_vmins;
    std::vector<double> cycle_vpps;
    std::vector<double> cycle_maximums;
    std::vector<double> cycle_minimums;
    std::vector<double> voltage_amplitudes;
};

ChargeTrace buffered_charge(const std::vector<double>& samples, std::size_t begin,
                            std::size_t end, double interval_us, std::size_t block_begin, std::size_t rise,
                            double lower_bound);

IndependentCycleResult extract_independent_cycles(const std::vector<double>& samples,
                                                  int sampling_frequency,
                                                  double emitting_frequency,
                                                  int requested_waveforms);

IndependentCycleResult extract_independent_cycles(const std::vector<double>& samples,
                                                  std::size_t begin,
                                                  std::size_t end,
                                                  int sampling_frequency,
                                                  double emitting_frequency,
                                                  int requested_waveforms,
                                                  bool timed_fit = false);

} // namespace Processor
} // namespace Commander

#endif
