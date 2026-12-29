use crate::{SamplingError, SamplingParams, WaveformMode};

// Mirror SamplingConfig::update and constant.hpp, including the two-period margin.
const MAX_SAMPLING_POINTS: u64 = 16_000_000;
const MAX_BUFFERED_POINTS: u64 = 40_000_000;
const MAX_RECONSTRUCTION_CELLS: u64 = 4_000_000;

/// Checks the shared engineering settings before any particular acquisition is requested.
pub fn validate_instant_settings(
    threshold_hz: f64,
    target_points: u32,
    max_poll_hz: f64,
) -> Result<(), SamplingError> {
    if !threshold_hz.is_finite()
        || threshold_hz < 0.0
        || !max_poll_hz.is_finite()
        || max_poll_hz <= 0.0
        || target_points > i32::MAX as u32
        || (threshold_hz > 0.0
            && (target_points < 20 || threshold_hz * 20.0 > max_poll_hz + 1e-12))
    {
        return Err(SamplingError::Configuration(
            "请检查工程设置中的即时采集阈值、每周期目标点数和最大轮询频率".into(),
        ));
    }
    Ok(())
}

impl SamplingParams {
    pub(crate) fn instant(&self) -> bool {
        self.instant_threshold_hz > 0.0
            && (self.frequency_hz <= self.instant_threshold_hz.max(0.125)
                || (self.frequency_hz < 10.0 && self.validate_buffered_capacity().is_err()))
    }

    pub fn validate(&self) -> Result<(), SamplingError> {
        if !self.frequency_hz.is_finite() || self.frequency_hz <= 0.0 {
            return Err(SamplingError::Configuration(
                "测量频率必须为有限正数".into(),
            ));
        }
        if self.averages == 0 || self.averages >= i32::MAX as u32 {
            return Err(SamplingError::Configuration(
                "波形平均次数超出采集范围".into(),
            ));
        }
        validate_instant_settings(
            self.instant_threshold_hz,
            self.instant_target_points,
            self.instant_max_poll_hz,
        )?;
        if self.instant() {
            self.validate_instant_capacity()
        } else {
            self.validate_buffered_capacity()
        }
    }

    fn validate_instant_capacity(&self) -> Result<(), SamplingError> {
        let seconds = self.instant_duration_seconds();
        Self::duration(seconds)?;
        let points = ((self.instant_max_poll_hz + 1e-12) / self.frequency_hz)
            .floor()
            .min(f64::from(self.instant_target_points));
        if points < 20.0 {
            return Err(SamplingError::Configuration(
                "缓冲容量不足且当前轮询上限无法保证每周期 20 点".into(),
            ));
        }
        let poll_hz = (self.frequency_hz * points).min(self.instant_max_poll_hz);
        let readings = (seconds * poll_hz).round() + 1.0;
        if !(1e6 / poll_hz).is_finite() || !(1.0..=MAX_SAMPLING_POINTS as f64).contains(&readings) {
            return Err(SamplingError::Configuration(
                "即时采集的轮询间隔或点数超出范围，请检查测量频率、平均次数和每周期目标点数".into(),
            ));
        }
        let rows = u64::from(self.averages) + 1;
        if rows * readings as u64 > MAX_RECONSTRUCTION_CELLS {
            return Err(SamplingError::Configuration(
                "即时采集超出波形重建容量，请减少平均次数或每周期目标点数".into(),
            ));
        }
        Ok(())
    }

    fn validate_buffered_capacity(&self) -> Result<(), SamplingError> {
        let sampling_hz = if self.frequency_hz >= 10.0 { 20e6 } else { 1e6 };
        let period_points = sampling_hz / self.frequency_hz;
        if !(1.0..=f64::from(i32::MAX)).contains(&period_points) {
            return Err(SamplingError::Configuration(
                "当前测量频率超出缓冲采集可用范围，请调整频率".into(),
            ));
        }
        let period_points = period_points as u64;
        let averages = u64::from(self.averages);
        let batch_points = (period_points * (averages + 1)).min(MAX_SAMPLING_POINTS);
        // One period per batch is reserved for phase alignment.
        let usable_periods = (batch_points / period_points).saturating_sub(1);
        if usable_periods == 0 && self.waveform_mode == WaveformMode::IndependentCycle {
            return Err(SamplingError::Configuration(
                "当前频率下单批缓冲区无法容纳独立周期采集所需的两个周期，请调整频率或波形处理模式"
                    .into(),
            ));
        }
        let batches = averages.div_ceil(usable_periods.max(1));
        if batch_points * batches > MAX_BUFFERED_POINTS {
            return Err(SamplingError::Configuration(format!(
                "{} Hz 下平均 {} 次超出采集缓冲区容量，请减少波形平均次数",
                self.frequency_hz, self.averages
            )));
        }
        Ok(())
    }
}
