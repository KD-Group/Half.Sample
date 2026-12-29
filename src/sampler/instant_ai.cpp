#include "instant_ai.hpp"

#include "../constant.hpp"
#include "../processor/confirmed_range.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>

namespace Sampler {
namespace InstantAi {

int phase_bin(double seconds, double emitting_frequency, int target_points) {
    double cycles = seconds * emitting_frequency;
    double phase = cycles - std::floor(cycles);
    int bin = static_cast<int>(phase * target_points);
    return std::max(0, std::min(target_points - 1, bin));
}

Schedule build_schedule(double emitting_frequency, int target_points, double minimum_interval_seconds) {
    if (emitting_frequency <= 0 || target_points <= 0 || minimum_interval_seconds <= 0) {
        throw std::invalid_argument("invalid Instant AI schedule");
    }
    Schedule result;
    std::vector<bool> covered(static_cast<std::size_t>(target_points), false);
    const double period = 1.0 / emitting_frequency;
    while (result.planned_seconds.size() < static_cast<std::size_t>(target_points)) {
        const double earliest =
            result.planned_seconds.empty() ? 0.0 : result.planned_seconds.back() + minimum_interval_seconds;
        double best = std::numeric_limits<double>::infinity();
        int best_bin = -1;
        for (int bin = 0; bin < target_points; ++bin) {
            if (covered[static_cast<std::size_t>(bin)]) {
                continue;
            }
            const double center = (bin + 0.5) * period / target_points;
            const double cycles = std::max(0.0, std::ceil((earliest - center) / period - 1e-12));
            const double candidate = center + cycles * period;
            if (candidate < best) {
                best = candidate;
                best_bin = bin;
            }
        }
        result.planned_seconds.push_back(best);
        covered[static_cast<std::size_t>(best_bin)] = true;
    }
    const double duration = result.planned_seconds.back();
    result.deadline_seconds = duration + std::max(1.0, duration * 0.1);
    return result;
}

ContinuousSchedule build_continuous_schedule(double emitting_frequency, int requested_waveforms, int target_points,
                                             double max_polling_frequency_hz) {
    if (!std::isfinite(emitting_frequency) || emitting_frequency <= 0.0 || requested_waveforms <= 0 ||
        target_points < 20 || !std::isfinite(max_polling_frequency_hz) || max_polling_frequency_hz <= 0.0) {
        throw std::invalid_argument("invalid Instant AI continuous schedule");
    }
    ContinuousSchedule result;
    result.polling_frequency_hz =
        std::min(emitting_frequency * static_cast<double>(target_points), max_polling_frequency_hz);
    result.duration_seconds = (requested_waveforms + 1.0) / emitting_frequency;
    const long long point_count =
        static_cast<long long>(std::llround(result.duration_seconds * result.polling_frequency_hz)) + 1;
    if (point_count < 2) {
        throw std::invalid_argument("invalid Instant AI continuous schedule point count");
    }
    result.planned_seconds.reserve(static_cast<std::size_t>(point_count));
    for (long long i = 0; i < point_count; ++i) {
        result.planned_seconds.push_back(i / result.polling_frequency_hz);
    }
    result.planned_seconds.back() = result.duration_seconds;
    return result;
}

ReadTiming evaluate_read_timing(double planned_seconds, double started_seconds, double completed_seconds,
                               double previous_planned_seconds, double deadline_seconds) {
    ReadTiming result;
    result.actual_seconds = started_seconds;
    result.completed_seconds = completed_seconds;
    const double gap = planned_seconds - previous_planned_seconds;
    result.late = started_seconds - planned_seconds > std::max(0.020, gap * 0.5);
    result.timed_out = completed_seconds > deadline_seconds;
    return result;
}

namespace {
bool fill_bins(const TimedWaveform& readings, double frequency, int target_points, std::vector<double>& bins,
               int& interpolated, int& late_reads) {
    std::vector<double> sums(static_cast<std::size_t>(target_points), 0.0);
    std::vector<int> counts(static_cast<std::size_t>(target_points), 0);
    for (std::size_t i = 0; i < readings.size(); ++i) {
        const TimedReading& reading = readings[i];
        const int bin = phase_bin(reading.actual_seconds, frequency, target_points);
        sums[static_cast<std::size_t>(bin)] += reading.voltage;
        counts[static_cast<std::size_t>(bin)]++;
        const double gap = i ? reading.planned_seconds - readings[i - 1].planned_seconds : 0.1;
        if (reading.actual_seconds - reading.planned_seconds > std::max(0.020, gap * 0.5)) {
            late_reads++;
        }
    }
    bins.assign(static_cast<std::size_t>(target_points), 0.0);
    for (int i = 0; i < target_points; ++i) {
        if (counts[static_cast<std::size_t>(i)]) {
            bins[static_cast<std::size_t>(i)] = sums[static_cast<std::size_t>(i)] / counts[static_cast<std::size_t>(i)];
        }
    }
    int prefix = 0;
    while (prefix < target_points && !counts[static_cast<std::size_t>(prefix)]) {
        ++prefix;
    }
    int suffix = 0;
    while (suffix < target_points - prefix && !counts[static_cast<std::size_t>(target_points - 1 - suffix)]) {
        ++suffix;
    }
    const int boundary_missing = prefix + suffix;
    if (boundary_missing > 2 || prefix == target_points) {
        return false;
    }
    if (boundary_missing) {
        const double left = bins[static_cast<std::size_t>(target_points - 1 - suffix)];
        const double right = bins[static_cast<std::size_t>(prefix)];
        for (int i = 0; i < boundary_missing; ++i) {
            const int index = i < suffix ? target_points - suffix + i : i - suffix;
            bins[static_cast<std::size_t>(index)] =
                left + (right - left) * (i + 1) / static_cast<double>(boundary_missing + 1);
            interpolated++;
        }
    }
    for (int start = prefix; start < target_points - suffix;) {
        if (counts[static_cast<std::size_t>(start)]) {
            ++start;
            continue;
        }
        int end = start;
        while (end < target_points && !counts[static_cast<std::size_t>(end)]) {
            ++end;
        }
        const int missing = end - start;
        if (missing > 2) {
            return false;
        }
        const double left = bins[static_cast<std::size_t>(start - 1)];
        const double right = bins[static_cast<std::size_t>(end)];
        for (int j = 0; j < missing; ++j) {
            bins[static_cast<std::size_t>(start + j)] =
                left + (right - left) * (j + 1) / static_cast<double>(missing + 1);
            interpolated++;
        }
        start = end;
    }
    return true;
}

bool align_wave(std::vector<double>& wave) {
    const auto limits = std::minmax_element(wave.begin(), wave.end());
    const double span = *limits.second - *limits.first;
    if (span < Constant::MinVoltageAmplitude) {
        return false;
    }
    const double lower = *limits.first + span * Constant::LowerBound;
    const double upper = *limits.first + span * Constant::UpperBound;
    bool under = false;
    int edge = -1;
    for (int k = 0; k < static_cast<int>(wave.size()) * 2; ++k) {
        const int i = k % static_cast<int>(wave.size());
        if (wave[static_cast<std::size_t>(i)] <= lower) {
            under = true;
        } else if (under && wave[static_cast<std::size_t>(i)] >= upper) {
            edge = i;
            break;
        }
    }
    if (edge < 0) {
        return false;
    }
    std::rotate(wave.begin(), wave.begin() + edge, wave.end());
    return true;
}


bool fill_continuous_cycle(const TimedReadings& readings, double start, double end, int target_points,
                           std::vector<double>& bins, int& interpolated) {
    std::vector<double> sums(static_cast<std::size_t>(target_points), 0.0);
    std::vector<int> counts(static_cast<std::size_t>(target_points), 0);
    const double duration = end - start;
    for (const TimedReading& reading : readings) {
        if (reading.actual_seconds < start || reading.actual_seconds >= end) {
            continue;
        }
        double phase = (reading.actual_seconds - start) / duration;
        int bin = static_cast<int>(phase * target_points + 1e-7);
        bin = std::max(0, std::min(target_points - 1, bin));
        sums[static_cast<std::size_t>(bin)] += reading.voltage;
        counts[static_cast<std::size_t>(bin)]++;
    }
    bins.assign(static_cast<std::size_t>(target_points), 0.0);
    int first_present = -1;
    for (int i = 0; i < target_points; ++i) {
        if (counts[static_cast<std::size_t>(i)] > 0) {
            bins[static_cast<std::size_t>(i)] =
                sums[static_cast<std::size_t>(i)] / counts[static_cast<std::size_t>(i)];
            if (first_present < 0) {
                first_present = i;
            }
        }
    }
    if (first_present < 0) {
        return false;
    }

    int position = first_present;
    do {
        const int next = (position + 1) % target_points;
        if (counts[static_cast<std::size_t>(next)] > 0) {
            position = next;
            continue;
        }
        int missing = 0;
        int cursor = next;
        while (counts[static_cast<std::size_t>(cursor)] == 0 && cursor != position) {
            ++missing;
            cursor = (cursor + 1) % target_points;
        }
        if (missing > 2 || cursor == position) {
            return false;
        }
        const double left = bins[static_cast<std::size_t>(position)];
        const double right = bins[static_cast<std::size_t>(cursor)];
        for (int offset = 1; offset <= missing; ++offset) {
            const int index = (position + offset) % target_points;
            bins[static_cast<std::size_t>(index)] =
                left + (right - left) * offset / static_cast<double>(missing + 1);
            ++interpolated;
        }
        position = cursor;
    } while (position != first_present);
    return true;
}
} // namespace

ReconstructionResult reconstruct_continuous(const TimedReadings& input, int requested_waveforms,
                                            double emitting_frequency, int target_points, bool timed_fit) {
    ReconstructionResult result;
    if (requested_waveforms <= 0 || target_points < 20 || !std::isfinite(emitting_frequency) ||
        emitting_frequency <= 0.0) {
        return result;
    }

    TimedReadings readings;
    readings.reserve(input.size());
    for (std::size_t i = 0; i < input.size(); ++i) {
        const TimedReading& reading = input[i];
        if (std::isfinite(reading.planned_seconds) && std::isfinite(reading.actual_seconds)) {
            const double gap = i && std::isfinite(input[i - 1].planned_seconds)
                                   ? reading.planned_seconds - input[i - 1].planned_seconds
                                   : 0.1;
            if (reading.actual_seconds - reading.planned_seconds > std::max(0.020, gap * 0.5)) {
                ++result.late_reads;
            }
        }
        if (reading.read_success && std::isfinite(reading.planned_seconds) &&
            std::isfinite(reading.actual_seconds) && std::isfinite(reading.voltage)) {
            readings.push_back(reading);
        }
    }
    if (readings.empty()) {
        return result;
    }
    std::stable_sort(readings.begin(), readings.end(), [](const TimedReading& left, const TimedReading& right) {
        return left.actual_seconds < right.actual_seconds;
    });

    double minimum = readings.front().voltage;
    double maximum = readings.front().voltage;
    ConfirmedRange levels;
    for (std::size_t i = 0; i < readings.size(); ++i) {
        if (timed_fit) levels.observe(readings[i].voltage);
        minimum = std::min(minimum, readings[i].voltage);
        maximum = std::max(maximum, readings[i].voltage);
    }
    if (timed_fit) {
        minimum = levels.low;
        maximum = levels.high;
    }
    const double span = maximum - minimum;
    if (!std::isfinite(span) || span <= 0 || (!timed_fit && span < Constant::MinVoltageAmplitude)) {
        return result;
    }

    const double lower = minimum + span * Constant::LowerBound;
    const double upper = minimum + span * Constant::UpperBound;
    std::vector<double> edges;
    std::vector<double> falls;
    bool high_seen = false;
    bool armed = false;
    for (std::size_t i = 0; i < readings.size(); ++i) {
        const auto& reading = readings[i];
        if (reading.voltage <= lower) {
            if (timed_fit && i && i + 1 < readings.size() &&
                readings[i - 1].voltage >= upper && readings[i + 1].voltage >= upper) continue;
            if (timed_fit && high_seen) falls.push_back(reading.actual_seconds);
            high_seen = false;
            armed = true;
        } else if (reading.voltage >= upper) {
            if (timed_fit && i + 1 < readings.size() && readings[i + 1].voltage <= lower && armed)
                continue;
            if (armed) edges.push_back(reading.actual_seconds);
            armed = false;
            high_seen = true;
        }
    }
    if (edges.empty()) {
        return result;
    }

    const std::size_t required_edge_count = static_cast<std::size_t>(requested_waveforms) + std::size_t(1);
    // Starting mid-charge can hide the first low-to-high crossing. Use only
    // measured fall-to-fall cycles, with exactly one confirmed rise in each.
    // Keep the normal period and coverage checks; never synthesize an edge.
    std::vector<double> interior_rises;
    if (timed_fit && edges.size() + 1 == required_edge_count && falls.size() == required_edge_count) {
        for (std::size_t i = 0; i < edges.size(); ++i) {
            if (!(falls[i] < edges[i] && edges[i] < falls[i + 1])) {
                result.status = ReconstructionStatus::WaveformCountInsufficient;
                return result;
            }
        }
        interior_rises.swap(edges);
        edges.swap(falls);
    }
    if (edges.size() < required_edge_count) {
        result.status = ReconstructionStatus::WaveformCountInsufficient;
        return result;
    }
    const double theoretical_period = 1.0 / emitting_frequency;
    const std::size_t edge_count = edges.size();
    const double infinity = std::numeric_limits<double>::infinity();
    std::vector<std::vector<double>> chain_cost(
        static_cast<std::size_t>(requested_waveforms + 1), std::vector<double>(edge_count, infinity));
    std::vector<std::vector<int>> successor(
        static_cast<std::size_t>(requested_waveforms + 1), std::vector<int>(edge_count, -1));
    for (std::size_t edge = 0; edge < edge_count; ++edge) {
        chain_cost[0][edge] = 0.0;
    }
    for (int remaining = 1; remaining <= requested_waveforms; ++remaining) {
        for (std::size_t edge = 0; edge < edge_count; ++edge) {
            for (std::size_t next = edge + 1; next < edge_count; ++next) {
                const double period = edges[next] - edges[edge];
                if (period < theoretical_period * 0.8) {
                    continue;
                }
                if (period > theoretical_period * 1.2) {
                    break;
                }
                if (!std::isfinite(chain_cost[static_cast<std::size_t>(remaining - 1)][next])) {
                    continue;
                }
                const double cost = std::fabs(period - theoretical_period) +
                                    chain_cost[static_cast<std::size_t>(remaining - 1)][next];
                if (cost < chain_cost[static_cast<std::size_t>(remaining)][edge]) {
                    chain_cost[static_cast<std::size_t>(remaining)][edge] = cost;
                    successor[static_cast<std::size_t>(remaining)][edge] = static_cast<int>(next);
                }
            }
        }
    }
    int chain_start = -1;
    double best_cost = infinity;
    for (std::size_t edge = 0; edge < edge_count; ++edge) {
        const double cost = chain_cost[static_cast<std::size_t>(requested_waveforms)][edge];
        if (cost < best_cost) {
            best_cost = cost;
            chain_start = static_cast<int>(edge);
        }
    }
    if (chain_start < 0) {
        result.status = ReconstructionStatus::WaveformCountInsufficient;
        return result;
    }

    std::vector<int> selected_edges;
    selected_edges.push_back(chain_start);
    for (int remaining = requested_waveforms; remaining > 0; --remaining) {
        const int next = successor[static_cast<std::size_t>(remaining)]
                                  [static_cast<std::size_t>(selected_edges.back())];
        selected_edges.push_back(next);
    }
    result.averaged_half_wave.assign(static_cast<std::size_t>(target_points / 2), 0.0);
    for (int cycle = 0; cycle < requested_waveforms; ++cycle) {
        std::vector<double> bins;
        if (!fill_continuous_cycle(readings, edges[static_cast<std::size_t>(selected_edges[cycle])],
                                   edges[static_cast<std::size_t>(selected_edges[cycle + 1])], target_points, bins,
                                   result.interpolated_bins)) {
            result.status = ReconstructionStatus::CoverageInsufficient;
            result.averaged_half_wave.clear();
            return result;
        }
        // Keep actual samples separate from phase bins. A delayed next rise
        // must never move a discharge reading into the fit.
        const double start = edges[static_cast<std::size_t>(selected_edges[cycle])];
        const double next = edges[static_cast<std::size_t>(selected_edges[cycle + 1])];
        const double rise = interior_rises.empty() ? start : interior_rises[cycle];
        if (!interior_rises.empty()) {
            const int bin = std::min(target_points - 1, static_cast<int>(
                (rise - start) / (next - start) * target_points + 1e-7));
            std::rotate(bins.begin(), bins.begin() + bin, bins.end());
        }
        auto first = std::lower_bound(readings.begin(), readings.end(), rise,
            [](const TimedReading& r, double t) { return r.actual_seconds < t; });
        const int baseline_points = std::min(10, std::max(5, target_points / 10));
        double pre = 0;
        Vector baseline_samples;
        int used = 0;
        for (auto it = first; it != readings.begin() && used < baseline_points;) {
            --it;
            if (rise - it->actual_seconds > theoretical_period * 0.25) break;
            // Apply the low band on both sides of the confirmed minimum.
            // Do not let an isolated excursion bias the baseline and V_inf,
            // or enter the baseline resamples used for uncertainty.
            if (timed_fit && it->voltage < minimum - (lower - minimum)) continue;
            if (it->voltage >= upper) {
                if (timed_fit && it != readings.begin() && (it - 1)->voltage <= lower &&
                    (it + 1)->voltage <= lower) continue;
                break;
            }
            if (it->voltage > lower) continue;  // between thresholds: not the low level
            baseline_samples.push_back(it->voltage);
            pre += it->voltage;
            ++used;
        }
        ChargeTrace trace;
        if (used) {
            trace.baseline.swap(baseline_samples);
            pre /= used;
            // A crossing confirms a cycle, but can occur well into a slow
            // charge. Recover the contiguous transition after the last low
            // reading, limited to the same pre-edge window as the baseline.
            // Keep the measured time axis; do not invent the switch time.
            auto confirmed = first;
            if (timed_fit) {
                while (first != readings.begin() && (first - 1)->voltage > lower &&
                       (first - 1)->voltage < upper &&
                       rise - (first - 1)->actual_seconds <= theoretical_period * .25) --first;
            }
            std::size_t duplicates = 0;
            auto next_high = confirmed;
            for (auto it = first; it != readings.end() && it->actual_seconds < next; ++it) {
                if (it->voltage < upper) {
                    if (!timed_fit || it->voltage <= lower) {
                        auto after = it + 1;
                        if (after != readings.end() && after->actual_seconds < next && after->voltage >= upper)
                            continue; // isolated dip: exclude it, do not interpolate
                        break;
                    }
                    // Between the two thresholds a slow rising signal can
                    // recross the upper level several times. Keep the actual
                    // samples only when high is regained before a low level.
                    if (it >= next_high) {
                        next_high = it + 1;
                        while (next_high != readings.end() && next_high->actual_seconds < next &&
                               next_high->voltage > lower && next_high->voltage < upper) ++next_high;
                        if (next_high == readings.end() || next_high->actual_seconds >= next ||
                            next_high->voltage < upper) break;
                    }
                }
                const double t = (it->actual_seconds - first->actual_seconds) * 1e6;
                if (!trace.time_us.empty() && t == trace.time_us.back()) {
                    trace.voltage.back() += (it->voltage - pre - trace.voltage.back()) / ++duplicates;
                    continue;
                }
                duplicates = 1;
                trace.time_us.push_back(t);
                trace.voltage.push_back(it->voltage - pre);
            }
        }
        result.charges.push_back(std::move(trace));
        double baseline = 0.0;
        for (int i = 0; i < baseline_points; ++i) {
            baseline += bins[static_cast<std::size_t>(target_points - 1 - i)];
        }
        baseline /= baseline_points;
        for (int i = 0; i < target_points / 2; ++i) {
            result.averaged_half_wave[static_cast<std::size_t>(i)] +=
                (bins[static_cast<std::size_t>(i)] - baseline) / requested_waveforms;
        }
    }
    result.status = ReconstructionStatus::Success;
    result.success = true;
    result.complete_waveforms = requested_waveforms;
    return result;
}

ReconstructionResult reconstruct_legacy_waveforms(const std::vector<TimedWaveform>& waveforms,
                                                  int requested_waveforms, double emitting_frequency,
                                                  int target_points) {
    ReconstructionResult result;
    if (requested_waveforms <= 0 || target_points < 20 ||
        waveforms.size() != static_cast<std::size_t>(requested_waveforms)) {
        result.status = ReconstructionStatus::WaveformCountInsufficient;
        return result;
    }
    result.averaged_half_wave.assign(static_cast<std::size_t>(target_points / 2), 0.0);
    for (const auto& readings : waveforms) {
        std::vector<double> wave;
        if (!fill_bins(readings, emitting_frequency, target_points, wave, result.interpolated_bins,
                       result.late_reads)) {
            result.status = ReconstructionStatus::CoverageInsufficient;
            result.averaged_half_wave.clear();
            return result;
        }
        if (!align_wave(wave)) {
            result.status = ReconstructionStatus::AlignmentFailed;
            result.averaged_half_wave.clear();
            return result;
        }
        const int baseline_points = std::min(10, std::max(5, target_points / 10));
        double baseline = 0.0;
        for (int i = 0; i < baseline_points; ++i) {
            baseline += wave[wave.size() - 1 - static_cast<std::size_t>(i)];
        }
        baseline /= baseline_points;
        for (int i = 0; i < target_points / 2; ++i) {
            result.averaged_half_wave[static_cast<std::size_t>(i)] +=
                (wave[static_cast<std::size_t>(i)] - baseline) / requested_waveforms;
        }
    }
    result.success = true;
    result.status = ReconstructionStatus::Success;
    result.complete_waveforms = requested_waveforms;
    return result;
}

ReconstructionResult reconstruct(const std::vector<TimedWaveform>& waveforms, int requested_waveforms,
                                 double emitting_frequency, int target_points) {
    return reconstruct_legacy_waveforms(waveforms, requested_waveforms, emitting_frequency, target_points);
}

} // namespace InstantAi
} // namespace Sampler
