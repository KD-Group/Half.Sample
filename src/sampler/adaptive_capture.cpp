#include "adaptive_capture.hpp"
#include "../processor/processor.hpp"
#include <algorithm>
#include <cmath>

namespace Sampler {
namespace {
Config::SamplingConfig expanded(const Config::SamplingConfig& base, int extra) {
    auto c = base;
    c.number_of_waveforms += extra;
    if (c.is_instant()) {
        c.instant_ai_planned_duration_seconds = (c.number_of_waveforms + 1.) / c.emitting_frequency;
    } else {
        c.supplemental_batches = extra;
    }
    return c;
}
}

bool AdaptiveCapture::more(const Config::SamplingConfig& base, Result::SamplingResult& result, double cost) {
    if (!base.adaptive()) return false;
    auto stop = [&](const char* reason) { result.stop_reason = reason; return false; };
    if (result.progress.cancel_requested.load()) return stop("cancelled");
    const auto c = expanded(base, result.extra_cycles);
    if (base.extra_seconds == 0) return stop("disabled");
    // Process a snapshot. Move large raw vectors temporarily instead of
    // duplicating them; never expose provisional fits to the caller.
    Result::SamplingResult preview(false);
    preview.instant_ai_format_version = result.instant_ai_format_version;
    preview.resultWave.assign(c.valid_length, 0.);
    preview.instant_ai_readings.swap(result.instant_ai_readings);
    preview.totalSamplingBuffer.swap(result.totalSamplingBuffer);
    const bool ready = Commander::Processor::align(c, preview) && Commander::Processor::summation(c, preview);
    preview.instant_ai_readings.swap(result.instant_ai_readings);
    preview.totalSamplingBuffer.swap(result.totalSamplingBuffer);
    if (!ready) return stop("alignment");
    const auto& q = preview.estimate.quality;
    Commander::Processor::estimate(c, preview, true);
    if (q.fit_quality == "ok") return stop("precision");
    biased = q.window_bias ? biased + 1 : 0;
    if (biased >= 2) return stop("window_bias");
    double uncertainty = q.tau_uncertainty < 0 || q.v_inf_uncertainty < 0 ? -1 :
        std::max(q.tau_uncertainty / .10, q.v_inf_uncertainty / .003);
    stalled = previous > 0 && uncertainty >= previous * .95 ? stalled + 1 : 0;
    previous = uncertainty;
    if (c.number_of_waveforms >= 4 && stalled >= 2) return stop("low_gain");
    if (result.extra_cycles >= 7) return stop("cycle_limit");
    if (result.extra_seconds_used + cost > base.extra_seconds + 1e-9) return stop("budget");
    if (result.progress.cancel_requested.load()) return stop("cancelled");
    return true;
}

// One continuous acquisition. Keep the boundary sample once, and skip a
// poll to rotate phase without exceeding the configured polling frequency.
bool AdaptiveCapture::extend(const Config::SamplingConfig& base, Result::SamplingResult& result,
                             InstantAi::ContinuousSchedule& schedule) {
    const double period = 1. / base.emitting_frequency;
    if (!more(base, result, period)) return false;
    const int points = base.instant_ai_target_points_per_waveform;
    const auto next = expanded(base, result.extra_cycles + 1);
    const auto rows = static_cast<std::size_t>(next.number_of_waveforms) + 1;
    if (rows > Constant::MaxInstantAiReconstructionCells / (rows * points + 1)) {
        result.stop_reason = "capacity";
        return false;
    }
    const double offsets[] = {.5, .25, .75, .125, .625, .375, .875};
    const double phase = offsets[result.extra_cycles++];
    result.extra_seconds_used += period;
    for (int i = 1; i < points - 1; ++i)
        schedule.planned_seconds.push_back(schedule.duration_seconds + (i + phase) / schedule.polling_frequency_hz);
    schedule.duration_seconds = next.instant_ai_planned_duration_seconds;
    schedule.planned_seconds.push_back(schedule.duration_seconds);
    result.progress.target_cycles.store(next.number_of_waveforms + 1);
    result.progress.planned_milliseconds.store(Result::SamplingProgress::to_milliseconds(schedule.duration_seconds));
    return true;
}

bool AdaptiveCapture::collect(Sampler& device, Config::SamplingConfig& config, Result::SamplingResult& result) {
    auto base = config;
    base.dump_file_path.clear();
    if (!device.sample(base, result)) return false;
    if (!base.is_instant()) {
        const double cost = 2. * base.waveform_length / base.sampling_frequency;
        while (more(base, result, cost)) {
            const auto next = expanded(base, result.extra_cycles + 1);
            if (2LL * base.waveform_length > Constant::MaxSamplingPoints ||
                next.buffered_count() > Constant::MaxBufferSize) {
                result.stop_reason = "capacity";
                break;
            }
            auto batch = base;
            batch.sampling_time = 1;
            batch.number_of_waveforms = 1;
            batch.sampling_length_per_sample = 2 * batch.waveform_length;
            Result::SamplingResult extra(false);
            extra.totalSamplingBuffer.resize(batch.sampling_length_per_sample);
            result.extra_seconds_used += cost;
            if (!device.sample(batch, extra)) {
                result.error_code = extra.error_code;
                return false;
            }
            result.totalSamplingBuffer.insert(result.totalSamplingBuffer.end(),
                extra.totalSamplingBuffer.begin(), extra.totalSamplingBuffer.end());
            ++result.extra_cycles;
        }
    }
    if (result.progress.cancel_requested.load()) {
        result.cancelled = true;
        result.error_code = Error::USER_CANCELLED;
        return false;
    }
    config = expanded(config, result.extra_cycles);
    return Sampler::dump_origin_data(config, result);
}
} // namespace Sampler
