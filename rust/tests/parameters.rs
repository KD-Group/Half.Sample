use half_sample::{SamplingError, SamplingParams, WaveformMode};

fn rejection(params: SamplingParams) -> String {
    match params.validate() {
        Err(SamplingError::Configuration(message)) => message,
        other => panic!("expected configuration rejection for {params:?}, got {other:?}"),
    }
}

#[test]
fn instant_grid_respects_rate_and_capacity_even_with_old_threshold() {
    for threshold in [0.1, 0.125] {
        let mut params = SamplingParams::new(0.125, 32);
        params.instant_threshold_hz = threshold;
        params.waveform_mode = WaveformMode::IndependentCycle;
        assert!(params.validate().is_ok());
        params.frequency_hz = 0.5;
        assert!(params.validate().is_ok());
        params.instant_max_poll_hz = 9.9;
        assert!(rejection(params.clone()).contains("轮询"));
        params.averages = 1;
        assert!(params.validate().is_ok());
    }
}

#[test]
fn buffered_limits_use_the_speed_threshold_and_complete_batches() {
    for mode in [
        WaveformMode::ThresholdAccumulation,
        WaveformMode::IndependentCycle,
    ] {
        let mut params = SamplingParams::new(10.0, 32);
        params.waveform_mode = mode;
        assert!(rejection(params.clone()).contains("平均次数"));
        params.averages = 14;
        assert!(params.validate().is_ok());
        params.averages = 15;
        assert!(rejection(params.clone()).contains("平均次数"));
        params.frequency_hz = 9.99;
        params.averages = 32;
        assert!(params.validate().is_ok());
    }
}

#[test]
fn independent_cycles_require_room_for_two_periods_in_a_buffered_batch() {
    let mut params = SamplingParams::new(0.05, 1);
    params.instant_threshold_hz = 0.0;
    assert!(params.validate().is_ok());
    params.waveform_mode = WaveformMode::IndependentCycle;
    assert!(rejection(params.clone()).contains("独立周期"));
    params.frequency_hz = 0.125;
    assert!(params.validate().is_ok());
}

#[test]
fn buffered_period_must_fit_the_samplers_integer_range() {
    let mut params = SamplingParams::new(20_000_000.0, 1);
    assert!(params.validate().is_ok());
    params.frequency_hz += 1.0;
    assert!(rejection(params.clone()).contains("频率"));
    params.frequency_hz = f64::MIN_POSITIVE;
    params.instant_threshold_hz = 0.0;
    assert!(rejection(params).contains("频率"));
}

#[test]
fn instant_preflight_counts_the_extra_reading_and_reconstruction_row() {
    let mut params = SamplingParams::new(0.1, 198);
    assert!(params.validate().is_ok());
    params.averages = 199;
    assert!(rejection(params.clone()).contains("重建"));
    params.averages = 1;
    params.instant_target_points = 8_000_000;
    params.instant_max_poll_hz = 800_000.0;
    assert!(rejection(params).contains("点数"));
}

#[test]
fn invalid_preflight_identifies_the_measurement_or_engineering_parameter() {
    let mut params = SamplingParams::new(1.0, 0);
    assert!(rejection(params.clone()).contains("平均次数"));
    params.averages = 1;
    params.instant_max_poll_hz = 1.0;
    assert!(rejection(params.clone()).contains("轮询"));
    params.instant_max_poll_hz = 10.0;
    params.frequency_hz = f64::MIN_POSITIVE;
    assert!(rejection(params).contains("频率"));
}

#[test]
fn valid_engineering_settings_can_still_exceed_capacity_for_a_specific_acquisition() {
    let mut params = SamplingParams::new(1.0, 1);
    params.instant_threshold_hz = 1.0;
    params.instant_target_points = 2_000_000;
    params.instant_max_poll_hz = 2_000_000.0;
    assert!(half_sample::validate_instant_settings(1.0, 2_000_000, 2_000_000.0).is_ok());
    assert!(rejection(params.clone()).contains("重建"));
    params.frequency_hz = 10.0;
    assert!(params.validate().is_ok());
    assert!(half_sample::validate_instant_settings(1.0, 2_000_000, 1.0).is_err());
}
