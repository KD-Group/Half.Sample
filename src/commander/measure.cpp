#include "measure.hpp"
#include "../sampler/adaptive_capture.hpp"
#include "base.hpp"
#include "../global/global.hpp"
#include "../processor/processor.hpp"
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <iomanip>
#include <sstream>
#include <utility>

#ifdef _WIN32

#include "Windows.h"

#else
#include <thread>
#include <chrono>
#endif

namespace {

// A diagnostic query must describe the failed file, but the next untagged
// input must still use the last accepted configuration.
Config::SamplingConfig failed_file_config;
bool has_failed_file_config = false;

struct InstantOptions {
    int extra_seconds = -1;
    bool motion_risk = false;
    double threshold = 0.0;
    int target_points = 100;
    double max_reliable_polling_hz = 10.0;
    std::string waveform_processing_mode = "threshold_accumulation";
};

bool parse_instant_options(const std::string& line_tail, InstantOptions& instant_options) {
    std::istringstream options(line_tail);
    options >> std::ws;
    if (options.eof()) {
        return true;
    }
    if (!(options >> instant_options.threshold)) {
        return false;
    }
    options >> std::ws;
    if (options.eof()) {
        return true;
    }
    if (!(options >> instant_options.target_points)) {
        return false;
    }
    options >> std::ws;
    if (options.eof()) {
        return true;
    }
    if (!(options >> instant_options.max_reliable_polling_hz)) {
        return false;
    }
    options >> std::ws;
    if (options.eof()) {
        return true;
    }
    if (!(options >> instant_options.waveform_processing_mode)) {
        return false;
    }
    std::string purpose;
    if (options >> purpose) {
        if (purpose == "motion_risk") instant_options.motion_risk = true;
        else if (purpose != "adaptive" || !(options >> instant_options.extra_seconds) ||
                 instant_options.extra_seconds < 0 || instant_options.extra_seconds > 3600) return false;
    }
    options >> std::ws;
    return options.eof();
}

void publish_process_result(Result::SamplingResult& destination, Result::SamplingResult& source) {
    destination.totalSamplingBuffer = std::move(source.totalSamplingBuffer);
    destination.resultWave = std::move(source.resultWave);
    destination.charges = std::move(source.charges);
    destination.instant_ai_waveforms = std::move(source.instant_ai_waveforms);
    destination.instant_ai_readings = std::move(source.instant_ai_readings);
    destination.instant_ai_format_version = source.instant_ai_format_version;
    destination.instant_ai_complete_waveforms = source.instant_ai_complete_waveforms;
    destination.instant_ai_actual_duration_seconds = source.instant_ai_actual_duration_seconds;
    destination.instant_ai_late_reads = source.instant_ai_late_reads;
    destination.instant_ai_interpolated_bins = source.instant_ai_interpolated_bins;
    destination.requested_waveforms = source.requested_waveforms;
    destination.complete_waveforms = source.complete_waveforms;
    destination.discarded_waveforms = source.discarded_waveforms;
    destination.independent_batches = source.independent_batches;
    destination.independent_retries = source.independent_retries;
    destination.rejected_threshold_candidates = source.rejected_threshold_candidates;
    destination.rejected_short_periods = source.rejected_short_periods;
    destination.rejected_long_periods = source.rejected_long_periods;
    destination.rejected_amplitude_cycles = source.rejected_amplitude_cycles;
    destination.rejected_baseline_cycles = source.rejected_baseline_cycles;
    destination.rejected_shape_cycles = source.rejected_shape_cycles;
    destination.independent_cycle_accumulator = std::move(source.independent_cycle_accumulator);
    destination.independent_cycle_maximum_accumulator =
        std::move(source.independent_cycle_maximum_accumulator);
    destination.independent_cycle_minimum_accumulator =
        std::move(source.independent_cycle_minimum_accumulator);
    destination.independent_cycle_vmax_accumulator =
        std::move(source.independent_cycle_vmax_accumulator);
    destination.independent_cycle_vmin_accumulator =
        std::move(source.independent_cycle_vmin_accumulator);
    destination.independent_cycle_vpp_accumulator =
        std::move(source.independent_cycle_vpp_accumulator);
    destination.independent_cycle_voltage_amplitude_accumulator =
        std::move(source.independent_cycle_voltage_amplitude_accumulator);
    destination.cancelled = source.cancelled;
    destination.maximum = source.maximum;
    destination.minimum = source.minimum;
    destination.cycle_vmax = source.cycle_vmax;
    destination.cycle_vmin = source.cycle_vmin;
    destination.cycle_vpp = source.cycle_vpp;
    destination.cycle_vtop = source.cycle_vtop;
    destination.cycle_vbase = source.cycle_vbase;
    destination.cycle_maximum = source.cycle_maximum;
    destination.cycle_minimum = source.cycle_minimum;
    destination.v_inf = source.v_inf;
    destination.v_inf_valid = source.v_inf_valid;
    destination.extra_cycles = source.extra_cycles;
    destination.extra_seconds_used = source.extra_seconds_used;
    destination.stop_reason = source.stop_reason;
    destination.estimate = std::move(source.estimate);
    destination.success = source.success;
    destination.error_code = source.error_code;
    destination.progress.planned_milliseconds.store(source.progress.planned_milliseconds.load());
    destination.progress.elapsed_milliseconds.store(source.progress.elapsed_milliseconds.load());
    destination.progress.completed_cycles.store(source.progress.completed_cycles.load());
    destination.progress.target_cycles.store(source.progress.target_cycles.load());
    destination.progress.successful_reads.store(source.progress.successful_reads.load());
    destination.progress.late_reads.store(source.progress.late_reads.load());
    destination.progress.cancel_requested.store(source.progress.cancel_requested.load());
}

void publish_process_failure(Error::Code error_code,
                             const Result::SamplingResult* partial_result = nullptr) {
    Result::SamplingResult& result = Global::result;
    if (partial_result) {
        result.instant_ai_complete_waveforms = partial_result->instant_ai_complete_waveforms;
        result.instant_ai_actual_duration_seconds = partial_result->instant_ai_actual_duration_seconds;
        result.instant_ai_late_reads = partial_result->instant_ai_late_reads;
        result.instant_ai_interpolated_bins = partial_result->instant_ai_interpolated_bins;
        result.maximum = partial_result->maximum;
        result.minimum = partial_result->minimum;
        result.cycle_vmax = partial_result->cycle_vmax;
        result.cycle_vmin = partial_result->cycle_vmin;
        result.cycle_vpp = partial_result->cycle_vpp;
        result.cycle_vtop = partial_result->cycle_vtop;
        result.cycle_vbase = partial_result->cycle_vbase;
        result.cycle_maximum = partial_result->cycle_maximum;
        result.cycle_minimum = partial_result->cycle_minimum;
        result.v_inf = partial_result->v_inf;
        result.v_inf_valid = partial_result->v_inf_valid;
    }
    result.cancelled = false;
    result.estimate.quality = Estimate::Quality();
    result.extra_cycles = 0;
    result.extra_seconds_used = 0;
    result.stop_reason.clear();
    result.success = false;
    result.error_code = error_code;
}

} // namespace

namespace Commander {
namespace {

double diagnostic_request_generation = 0.0;
std::string diagnostic_operation;
std::string diagnostic_previous_operation;
double diagnostic_sample_attempts = 0.0;
bool diagnostic_sampling_success = false;
std::string diagnostic_terminal_stage;
std::string diagnostic_buffer_hash;
std::string diagnostic_previous_buffer_hash;
std::string diagnostic_last_dump_buffer_hash;
double diagnostic_buffer_size = 0.0;
double diagnostic_previous_buffer_size = 0.0;
double diagnostic_last_dump_buffer_size = 0.0;
bool diagnostic_matches_previous_buffer = false;
bool diagnostic_matches_last_dump_buffer = false;
double diagnostic_raw_minimum = 0.0;
double diagnostic_raw_maximum = 0.0;
double diagnostic_raw_span = 0.0;

std::string buffer_hash(const std::vector<double>& values) {
    std::uint64_t hash = 1469598103934665603ULL;
    for (double value : values) {
        std::uint64_t bits = 0;
        std::memcpy(&bits, &value, sizeof(bits));
        for (int byte = 0; byte < 8; ++byte) {
            hash ^= static_cast<unsigned char>(bits >> (byte * 8));
            hash *= 1099511628211ULL;
        }
    }
    std::ostringstream text;
    text << std::hex << std::setw(16) << std::setfill('0') << hash;
    return text.str();
}

void begin_acquisition_diagnostic(const std::string& dump_file_path) {
    diagnostic_request_generation += 1.0;
    diagnostic_previous_operation = diagnostic_operation;
    diagnostic_operation = dump_file_path.empty() ? "to_measure" : "to_dump";
    diagnostic_previous_buffer_hash = diagnostic_buffer_hash;
    diagnostic_previous_buffer_size = diagnostic_buffer_size;
    diagnostic_sample_attempts = 0.0;
    diagnostic_sampling_success = false;
    diagnostic_terminal_stage = "accepted";
    diagnostic_buffer_hash.clear();
    diagnostic_buffer_size = 0.0;
    diagnostic_matches_previous_buffer = false;
    diagnostic_matches_last_dump_buffer = false;
    diagnostic_raw_minimum = 0.0;
    diagnostic_raw_maximum = 0.0;
    diagnostic_raw_span = 0.0;
}

void capture_acquisition_diagnostic(bool sampling_success) {
    diagnostic_sample_attempts += 1.0;
    diagnostic_sampling_success = sampling_success;
    const auto& buffer = Global::result.totalSamplingBuffer;
    diagnostic_buffer_size = static_cast<double>(buffer.size());
    diagnostic_buffer_hash = buffer_hash(buffer);
    if (!buffer.empty()) {
        const auto limits = std::minmax_element(buffer.begin(), buffer.end());
        diagnostic_raw_minimum = *limits.first;
        diagnostic_raw_maximum = *limits.second;
        diagnostic_raw_span = diagnostic_raw_maximum - diagnostic_raw_minimum;
    }
    diagnostic_matches_previous_buffer =
        !diagnostic_previous_buffer_hash.empty() &&
        diagnostic_buffer_hash == diagnostic_previous_buffer_hash &&
        diagnostic_buffer_size == diagnostic_previous_buffer_size;
    diagnostic_matches_last_dump_buffer =
        !diagnostic_last_dump_buffer_hash.empty() &&
        diagnostic_buffer_hash == diagnostic_last_dump_buffer_hash &&
        diagnostic_buffer_size == diagnostic_last_dump_buffer_size;
    if (diagnostic_operation == "to_dump" && sampling_success) {
        diagnostic_last_dump_buffer_hash = diagnostic_buffer_hash;
        diagnostic_last_dump_buffer_size = diagnostic_buffer_size;
    }
}

void emit_query_result(const Config::SamplingConfig& config,
                       const Result::SamplingResult& result,
                       bool measuring) {
    bool success = measuring ? false : result.success;
    Base::variable(success);
    Base::variable(measuring);
    std::string acquisition_mode = config.is_instant() ? "instant_ai" : "buffered_ai";
    Base::variable(acquisition_mode);
    std::string waveform_processing_mode = config.waveform_processing_mode;
    Base::variable(waveform_processing_mode);
    if (measuring) {
        return;
    }
    Base::variable(diagnostic_request_generation);
    Base::variable(diagnostic_operation);
    Base::variable(diagnostic_previous_operation);
    Base::variable(diagnostic_sample_attempts);
    Base::variable(diagnostic_sampling_success);
    Base::variable(diagnostic_terminal_stage);
    Base::variable(diagnostic_buffer_hash);
    Base::variable(diagnostic_previous_buffer_hash);
    Base::variable(diagnostic_last_dump_buffer_hash);
    Base::variable(diagnostic_buffer_size);
    Base::variable(diagnostic_previous_buffer_size);
    Base::variable(diagnostic_last_dump_buffer_size);
    Base::variable(diagnostic_matches_previous_buffer);
    Base::variable(diagnostic_matches_last_dump_buffer);
    Base::variable(diagnostic_raw_minimum);
    Base::variable(diagnostic_raw_maximum);
    Base::variable(diagnostic_raw_span);
    std::string error_category = Error::category(result.error_code);
    bool retryable = Error::retryable(result.error_code);
    bool cancelled = result.cancelled || result.error_code == Error::USER_CANCELLED;
    int instant_ai_complete_waveforms = result.instant_ai_complete_waveforms;
    double instant_ai_planned_duration_seconds = config.instant_ai_planned_duration_seconds;
    if (config.adaptive() && config.is_instant())
        instant_ai_planned_duration_seconds = result.progress.planned_milliseconds.load() / 1000.;
    double instant_ai_actual_duration_seconds = result.instant_ai_actual_duration_seconds;
    Base::variable(error_category);
    Base::variable(retryable);
    Base::variable(cancelled);
    Base::variable(instant_ai_complete_waveforms);
    Base::variable(instant_ai_planned_duration_seconds);
    Base::variable(instant_ai_actual_duration_seconds);
    int instant_ai_late_reads = result.instant_ai_late_reads;
    int instant_ai_interpolated_bins = result.instant_ai_interpolated_bins;
    Base::variable(instant_ai_late_reads);
    Base::variable(instant_ai_interpolated_bins);
    int complete_waveforms = result.complete_waveforms;
    int discarded_waveforms = result.discarded_waveforms;
    int independent_batches = result.independent_batches;
    int independent_retries = result.independent_retries;
    int rejected_threshold_candidates = result.rejected_threshold_candidates;
    int rejected_short_periods = result.rejected_short_periods;
    int rejected_long_periods = result.rejected_long_periods;
    int rejected_amplitude_cycles = result.rejected_amplitude_cycles;
    int rejected_baseline_cycles = result.rejected_baseline_cycles;
    int rejected_shape_cycles = result.rejected_shape_cycles;
    Base::variable(complete_waveforms);
    Base::variable(discarded_waveforms);
    Base::variable(independent_batches);
    Base::variable(independent_retries);
    Base::variable(rejected_threshold_candidates);
    Base::variable(rejected_short_periods);
    Base::variable(rejected_long_periods);
    Base::variable(rejected_amplitude_cycles);
    Base::variable(rejected_baseline_cycles);
    Base::variable(rejected_shape_cycles);

    double v_inf = result.v_inf;
    Base::variable(v_inf);
    bool v_inf_valid = result.v_inf_valid;
    Base::variable(v_inf_valid);
    double cycle_vmax = result.cycle_vmax;
    double cycle_vmin = result.cycle_vmin;
    double cycle_vpp = result.cycle_vpp;
    double cycle_vtop = result.cycle_vtop;
    double cycle_vbase = result.cycle_vbase;
    Base::variable(cycle_vmax);
    Base::variable(cycle_vmin);
    Base::variable(cycle_vpp);
    Base::variable(cycle_vtop);
    Base::variable(cycle_vbase);
    if (config.adaptive()) {
        const auto& quality = result.estimate.quality;
        Base::line("fit_quality", quality.fit_quality);
        Base::line("needs_longer_window", quality.needs_longer_window);
        Base::line("tau_low", quality.tau_low);
        Base::line("tau_high", quality.tau_high);
        Base::line("fit_v_inf_low", quality.fit_v_inf_low);
        Base::line("fit_v_inf_high", quality.fit_v_inf_high);
        Base::line("tau_uncertainty", quality.tau_uncertainty);
        Base::line("v_inf_uncertainty", quality.v_inf_uncertainty);
        Base::line("fit_start_us", quality.fit_start_us);
        Base::line("fit_end_us", quality.fit_end_us);
        Base::line("fit_cycles", quality.fit_cycles);
        Base::line("extra_cycles", result.extra_cycles);
        Base::line("extra_seconds_used", result.extra_seconds_used);
        Base::line("stop_reason", result.stop_reason.empty() ? std::string("offline") : result.stop_reason);
    }
    const bool has_charge = (success || result.error_code == Error::FIT_NOT_IDENTIFIABLE ||
                             (config.adaptive() && !cancelled && result.stop_reason == "read_failed")) &&
        result.estimate.y && !result.estimate.time_us.empty();
    if (has_charge) {
        printf("wave_time_us = [");
        for (double t : result.estimate.time_us) printf("%.9f,", t);
        printf("]\n");
        if (success) {
            const double fit_v_inf = result.estimate.b;
            Base::variable(fit_v_inf);
        }
    }

    if (success) {
        double maximum = result.maximum;
        double minimum = result.minimum;
        double cycle_maximum = result.cycle_maximum;
        double cycle_minimum = result.cycle_minimum;
        Base::variable(maximum);
        Base::variable(minimum);
        Base::variable(cycle_maximum);
        Base::variable(cycle_minimum);

        const double sampling_interval = config.sampling_interval;
        Base::variable(sampling_interval);
        const double wave_interval = result.estimate.interval;
        Base::variable(wave_interval);

        const double tau = result.estimate.tau;
        Base::variable(tau);
        const double w = result.estimate.w;
        Base::variable(w);
        const double b = result.estimate.b;
        Base::variable(b);
        const double loss = result.estimate.loss;
        Base::variable(loss);
    } else {
        std::string message = Error::to_string(result.error_code);
        Base::variable(message);
        const double wave_interval = has_charge ? result.estimate.interval : 0.0;
        Base::variable(wave_interval);
    }

    printf("wave = [");
    if ((success || has_charge) && result.estimate.y) {
        const auto& values = *result.estimate.y;
        for (double value : values) {
            printf(has_charge ? "%.9f," : "%.3f,", value);
        }
    }
    printf("]\n");
}

} // namespace

void measure() {
    Config::SamplingConfig acquired = Global::config;
    bool success = false;
    const bool independent_mode = acquired.waveform_processing_mode == "independent_cycle" &&
                                  !acquired.is_instant();
    int attempts = 0;

    while (true) {
        ++attempts;
        Global::result.v_inf = 0.0;
        Global::result.v_inf_valid = false;
        if (acquired.adaptive()) {
            Sampler::AdaptiveCapture capture;
            success = capture.collect(*Global::sampler, acquired, Global::result);
        } else success = Global::sampler->sample(acquired, Global::result);
        capture_acquisition_diagnostic(success);
        diagnostic_terminal_stage = success ? "sample_complete" : "sample_failed";
        if (success) {
            success = Processor::align(acquired, Global::result);
            diagnostic_terminal_stage = success ? "align_complete" : "align_failed";
        }
        if (success) {
            success = Processor::summation(acquired, Global::result);
            diagnostic_terminal_stage = success ? "summation_complete" : "summation_failed";
        }
        if (success) {
            success = Processor::estimate(acquired, Global::result);
            diagnostic_terminal_stage = success ? "estimate_complete" : "estimate_failed";
        }
        if (success) {
            Global::result.success = true;
            success = Processor::validate_finite_result(acquired, Global::result);
            diagnostic_terminal_stage = success ? "success" : "validation_failed";
        }
        if (acquired.adaptive() && Global::result.progress.cancel_requested.load()) {
            Global::result.error_code = Error::USER_CANCELLED;
            Global::result.cancelled = true;
            success = false;
        }
        if (success || acquired.adaptive() || !independent_mode || attempts >= 3 ||
            Global::result.error_code != Error::INSTANT_AI_WAVEFORM_COUNT_INSUFFICIENT)
            break;
    }

    if (independent_mode) Global::result.independent_retries = attempts > 1 ? attempts - 1 : 0;

    Global::result.success = success;
    Global::result.measuring.store(false, std::memory_order_release);
}

#ifdef _WIN32

DWORD WINAPI measure(void*) {
    measure();
    return 0;
}

#endif

void async_measure(const std::string& dump_file_path) {
    int number_of_waveforms;
    double emitting_frequency;
    std::string mode;
    std::cin >> number_of_waveforms;
    std::cin >> emitting_frequency;
    std::cin >> mode;
    std::string line_tail;
    std::getline(std::cin, line_tail);
    InstantOptions instant_options;
    if (!parse_instant_options(line_tail, instant_options)) {
        Base::error(Error::INVALID_INSTANT_AI_CONFIG);
        return;
    }

    Config::SamplingConfig requested_config = Global::config;
    requested_config.auto_mode = (mode == "True");
    requested_config.motion_risk = instant_options.motion_risk;
    requested_config.extra_seconds = instant_options.extra_seconds;
    requested_config.supplemental_batches = 0;
    requested_config.dump_file_path = dump_file_path;
    if (!requested_config.update(number_of_waveforms, emitting_frequency, instant_options.threshold,
                                 instant_options.target_points, instant_options.max_reliable_polling_hz,
                                 instant_options.waveform_processing_mode)) {
        Base::error(Error::INVALID_INSTANT_AI_CONFIG);
        return;
    }
    bool expected = false;
    if (!Global::result.measuring.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        Base::error(Error::NOW_IN_MEASURING);
        return;
    }
    begin_acquisition_diagnostic(dump_file_path);
    Global::config = requested_config;
    clear_measure_data();

    bool measuring = true;
    Base::variable(measuring);

#ifdef _WIN32
    HANDLE thread = CreateThread(NULL, 0, measure, NULL, 0, NULL);
    if (!thread) {
        Global::result.error_code = Error::ErrorHandleNotValid;
        Global::result.measuring.store(false, std::memory_order_release);
        Base::error(Error::ErrorHandleNotValid);
        return;
    }
    CloseHandle(thread);
#else
    // start a thread to do measure
    try {
        std::thread(measure).detach();
    } catch (...) {
        Global::result.error_code = Error::ErrorHandleNotValid;
        Global::result.measuring.store(false, std::memory_order_release);
        Base::error(Error::ErrorHandleNotValid);
    }
#endif
}

void to_query() {
    bool measuring = Global::result.measuring.load(std::memory_order_acquire);
    emit_query_result(has_failed_file_config ? failed_file_config : Global::config, Global::result, measuring);
}

void to_measure() {
    async_measure("");
}

void is_measuring() {
    bool measuring = Global::result.measuring.load(std::memory_order_acquire);
    Base::variable(measuring);
    const bool supports_motion_risk = true;
    Base::variable(supports_motion_risk);
    Base::line("supports_adaptive_fit", true);
}

void to_config() {
    int number_of_waveforms;
    double emitting_frequency;
    std::string mode;
    std::cin >> number_of_waveforms;
    std::cin >> emitting_frequency;
    std::cin >> mode;
    std::string line_tail;
    std::getline(std::cin, line_tail);
    InstantOptions instant_options;
    if (!parse_instant_options(line_tail, instant_options)) {
        Base::error(Error::INVALID_INSTANT_AI_CONFIG);
        return;
    }

    if (Global::result.measuring.load(std::memory_order_acquire)) {
        Base::error(Error::NOW_IN_MEASURING);
        return;
    }

    Config::SamplingConfig requested_config = Global::config;
    requested_config.auto_mode = (mode == "True");
    requested_config.motion_risk = instant_options.motion_risk;
    requested_config.extra_seconds = instant_options.extra_seconds;
    requested_config.supplemental_batches = 0;
    if (!requested_config.update(number_of_waveforms, emitting_frequency, instant_options.threshold,
                                 instant_options.target_points, instant_options.max_reliable_polling_hz,
                                 instant_options.waveform_processing_mode)) {
        Base::error(Error::INVALID_INSTANT_AI_CONFIG);
        return;
    }
    Global::config = requested_config;
}

void to_sampling_progress() {
    const long long planned_ms = Global::result.progress.planned_milliseconds.load();
    const long long elapsed_ms = Global::result.progress.elapsed_milliseconds.load();
    double planned_seconds = planned_ms / 1000.0;
    double elapsed_seconds = elapsed_ms / 1000.0;
    int completed_cycles = Global::result.progress.completed_cycles.load();
    int target_cycles = Global::result.progress.target_cycles.load();
    int successful_reads = Global::result.progress.successful_reads.load();
    int late_reads = Global::result.progress.late_reads.load();
    bool measuring = Global::result.measuring.load(std::memory_order_acquire);
    Base::variable(planned_seconds);
    Base::variable(elapsed_seconds);
    Base::variable(completed_cycles);
    Base::variable(target_cycles);
    Base::variable(successful_reads);
    Base::variable(late_reads);
    Base::variable(measuring);
}

void to_cancel_sampling() {
    Global::result.progress.request_cancel();
}

void to_dump() {
    std::string dump_file_path;
    std::cin >> dump_file_path;
    async_measure(dump_file_path);
}

void to_process() {
    std::string dump_file_path;
    std::cin >> dump_file_path;
    std::string processing_mode;
    std::getline(std::cin, processing_mode);
    std::istringstream mode_options(processing_mode);
    processing_mode = "threshold_accumulation";
    std::string requested_mode;
    if (mode_options >> requested_mode) {
        processing_mode = requested_mode;
    }
    if (processing_mode != "threshold_accumulation" && processing_mode != "independent_cycle") {
        Base::error(Error::INVALID_INSTANT_AI_CONFIG);
        return;
    }
    if (Global::result.measuring.load(std::memory_order_acquire)) {
        Base::error(Error::NOW_IN_MEASURING);
        return;
    }
    Config::SamplingConfig pending_config = Global::config;
    pending_config.dump_file_path = dump_file_path;
    pending_config.waveform_processing_mode = processing_mode;
    std::string purpose, extra;
    pending_config.motion_risk = false;
    if (mode_options >> purpose) {
        if (purpose != "motion_risk" || mode_options >> extra) {
            Base::error(Error::INVALID_INSTANT_AI_CONFIG);
            return;
        }
        pending_config.motion_risk = true;
    }
    Result::SamplingResult pending_result(false);
    bool success = Sampler::Sampler::load_origin_data(pending_config, pending_result);
    do {
        if (!success)
            break;

        success = Processor::align(pending_config, pending_result);
        if (!success)
            break;

        success = Processor::summation(pending_config, pending_result);
        if (!success)
            break;

        success = Processor::estimate(pending_config, pending_result);
        if (!success)
            break;

        pending_result.success = true;
        success = Processor::validate_finite_result(pending_config, pending_result);
        if (!success)
            break;

    } while (false);

    pending_result.success = success;
    has_failed_file_config = false;
    if (success) {
        Global::config = pending_config;
        publish_process_result(Global::result, pending_result);
    } else if (pending_result.error_code == Error::FIT_NOT_IDENTIFIABLE &&
               !pending_result.estimate.time_us.empty()) {
        failed_file_config = pending_config;
        has_failed_file_config = true;
        publish_process_result(Global::result, pending_result);
    } else {
        Global::result.estimate.time_us.clear();
        publish_process_failure(pending_result.error_code, &pending_result);
    }
}

void clear_measure_data() {
    has_failed_file_config = false;
    Global::result.extra_cycles = 0;
    Global::result.extra_seconds_used = 0;
    Global::result.stop_reason.clear();
    Global::result.charges.clear();
    Global::result.success = false;
    Global::result.instant_ai_waveforms.clear();
    Global::result.instant_ai_readings.clear();
    Global::result.instant_ai_format_version = 0;
    Global::result.instant_ai_complete_waveforms = 0;
    Global::result.instant_ai_actual_duration_seconds = 0.0;
    Global::result.instant_ai_late_reads = 0;
    Global::result.instant_ai_interpolated_bins = 0;
    Global::result.requested_waveforms = 0;
    Global::result.complete_waveforms = 0;
    Global::result.discarded_waveforms = 0;
    Global::result.independent_batches = 0;
    Global::result.independent_retries = 0;
    Global::result.rejected_threshold_candidates = 0;
    Global::result.rejected_short_periods = 0;
    Global::result.rejected_long_periods = 0;
    Global::result.rejected_amplitude_cycles = 0;
    Global::result.rejected_baseline_cycles = 0;
    Global::result.rejected_shape_cycles = 0;
    Global::result.independent_cycle_accumulator.clear();
    Global::result.independent_cycle_maximum_accumulator.clear();
    Global::result.independent_cycle_minimum_accumulator.clear();
    Global::result.independent_cycle_vmax_accumulator.clear();
    Global::result.independent_cycle_vmin_accumulator.clear();
    Global::result.independent_cycle_vpp_accumulator.clear();
    Global::result.independent_cycle_voltage_amplitude_accumulator.clear();
    Global::result.cancelled = false;
    Global::result.progress.reset(Global::config.is_instant()
                                      ? Global::config.instant_ai_planned_duration_seconds
                                      : 0.0,
                                  Global::config.is_instant() ? Global::config.number_of_waveforms + 1 : 0);
    Global::result.error_code = Error::SUCCESS;
    Global::result.maximum = 0.0;
    Global::result.minimum = 0.0;
    Global::result.cycle_vmax = 0.0;
    Global::result.cycle_vmin = 0.0;
    Global::result.cycle_vpp = 0.0;
    Global::result.cycle_vtop = 0.0;
    Global::result.cycle_vbase = 0.0;
    Global::result.cycle_maximum = 0.0;
    Global::result.cycle_minimum = 0.0;
    Global::result.v_inf = 0.0;
    Global::result.v_inf_valid = false;
    Global::result.estimate = Estimate::EstimatedResult();
    if (Global::config.is_instant()) {
        Global::result.totalSamplingBuffer =
            std::vector<double>(static_cast<std::size_t>(Global::config.sampling_length_per_sample), 0.0);
        Global::result.resultWave = std::vector<double>(static_cast<std::size_t>(Global::config.valid_length), 0.0);
    } else {
        Global::result.totalSamplingBuffer = std::vector<double>(
            static_cast<std::size_t>(Global::config.sampling_length_per_sample) *
                static_cast<std::size_t>(Global::config.sampling_time),
            0.0);
        Global::result.resultWave = std::vector<double>(static_cast<std::size_t>(Global::config.valid_length), 0.0);
    }
}

} // namespace Commander
