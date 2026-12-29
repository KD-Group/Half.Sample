#ifndef sampling_config_HPP
#define sampling_config_HPP

#include <cstddef>
#include <string>

namespace Config {

enum class AcquisitionMode {
    Buffered,
    Instant,
};

struct SamplingConfig {
    AcquisitionMode acquisition_mode = AcquisitionMode::Buffered;
    double instant_ai_frequency_threshold = 0.0;
    int instant_ai_target_points_per_waveform = 100;
    double instant_ai_max_reliable_polling_hz = 10.0;
    double instant_ai_polling_frequency = 0.0;
    double instant_ai_planned_duration_seconds = 0.0;
    std::size_t instant_ai_planned_readings = 0;
    double instant_ai_min_read_interval_seconds = 0.1;

    double sampling_frequency; // Hz
    double emitting_frequency = 0.0; // Hz
    double sampling_interval;  // us

    double waveforms_per_sample; // 采集卡每次采样时能得到的最大波形数量，可能采集到部分波形，因此为double类型，例如0.5
    int sampling_time; // 采样次数,当要求的波形数量大于采集卡单次最大采样点数的时，进行多次采样直到能采集到要求的波形
    int sampling_length_per_sample; // 采集卡单次采样点数
    int waveform_length;            // 一个完整波形的点数(包括上升沿和下降沿)
    int valid_length;               // 有效的波形点数(仅包含上升沿部分)
    int number_of_waveforms;        // 波形平均次数

    bool auto_mode = false;
    bool motion_risk = false;
    int extra_seconds = -1; // -1: legacy, 0: adaptive fit without extending acquisition
    int supplemental_batches = 0; // each additional buffered acquisition holds two periods
    std::size_t buffered_count() const {
        return static_cast<std::size_t>(sampling_time) * sampling_length_per_sample +
               static_cast<std::size_t>(supplemental_batches) * 2 * waveform_length;
    }
    bool adaptive() const;
    bool timed_measurement() const;

    std::string waveform_processing_mode = "threshold_accumulation";

    std::string dump_file_path;

    bool update(int waveforms, double frequency, double instant_threshold = 0.0, int instant_target_points = 100,
                double instant_max_reliable_polling_hz = 10.0,
                const std::string& processing_mode = "threshold_accumulation");

    bool is_instant() const { return acquisition_mode == AcquisitionMode::Instant; }
};

} // namespace Config

#endif
