//! Owns a Half.Sample command-line process and its active acquisition.
//! A bundled Windows x64 runtime is available through [`SamplerConfig::bundled`].

mod preflight;
mod process;
mod protocol;
mod runtime;

pub use preflight::validate_instant_settings;

use process::Process;
use protocol::Frame;
use std::{
    ffi::OsString,
    fmt, fs,
    path::{Path, PathBuf},
    sync::atomic::{AtomicU64, Ordering},
    thread,
    time::{Duration, Instant, SystemTime, UNIX_EPOCH},
};

#[derive(Clone, Debug)]
pub struct SamplerConfig {
    /// An absolute runtime override. `None` selects the bundled Windows x64 runtime.
    pub executable: Option<PathBuf>,
    /// Existing writable directory for the runtime's logs and raw capture files.
    pub working_dir: PathBuf,
    pub sampler_mode: SamplerMode,
    pub args: Vec<OsString>,
    pub response_timeout: Duration,
    pub poll_interval: Duration,
    pub acquisition_margin: Duration,
    pub cancellation_timeout: Duration,
    /// Time allowed for each raw file operation (writing the dump, then replaying it).
    pub processing_timeout: Duration,
}

impl SamplerConfig {
    /// Uses the acquisition program distributed with this crate.
    pub fn bundled(working_dir: impl Into<PathBuf>, mode: SamplerMode) -> Self {
        Self {
            executable: None,
            working_dir: working_dir.into(),
            sampler_mode: mode,
            args: vec![],
            response_timeout: Duration::from_secs(5),
            poll_interval: Duration::from_millis(100),
            acquisition_margin: Duration::from_secs(15),
            cancellation_timeout: Duration::from_secs(3),
            processing_timeout: Duration::from_secs(60),
        }
    }

    /// Uses an explicitly installed runtime. Selects real hardware unless changed by the caller.
    pub fn new(executable: impl Into<PathBuf>, working_dir: impl Into<PathBuf>) -> Self {
        Self {
            executable: Some(executable.into()),
            ..Self::bundled(working_dir, SamplerMode::Real)
        }
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum SamplerMode {
    Real,
    Mock,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum WaveformMode {
    ThresholdAccumulation,
    IndependentCycle,
}

impl WaveformMode {
    pub fn as_str(self) -> &'static str {
        match self {
            Self::ThresholdAccumulation => "threshold_accumulation",
            Self::IndependentCycle => "independent_cycle",
        }
    }
}

#[derive(Clone, Debug)]
pub struct SamplingParams {
    pub frequency_hz: f64,
    pub averages: u32,
    pub waveform_mode: WaveformMode,
    pub save_raw: bool,
    pub instant_threshold_hz: f64,
    pub instant_target_points: u32,
    pub instant_max_poll_hz: f64,
}

impl SamplingParams {
    pub fn new(frequency_hz: f64, averages: u32) -> Self {
        Self {
            frequency_hz,
            averages,
            waveform_mode: WaveformMode::ThresholdAccumulation,
            save_raw: false,
            instant_threshold_hz: 0.1,
            instant_target_points: 100,
            instant_max_poll_hz: 10.0,
        }
    }

    fn instant(&self) -> bool {
        self.instant_threshold_hz > 0.0 && self.frequency_hz <= self.instant_threshold_hz
    }

    fn instant_duration_seconds(&self) -> f64 {
        (f64::from(self.averages) + 1.0) / self.frequency_hz
    }

    fn duration(seconds: f64) -> Result<Duration, SamplingError> {
        Duration::try_from_secs_f64(seconds).map_err(|_| {
            SamplingError::Configuration("预计采集时长超出范围，请检查测量频率和平均次数".into())
        })
    }

    fn command(&self, operation: &str, raw: Option<&RawSamplingFile>) -> String {
        let destination = raw.map_or_else(String::new, |file| format!("{} ", file.relative));
        format!(
            "{operation} {destination}{} {} False {} {} {} {}",
            self.averages,
            self.frequency_hz,
            self.instant_threshold_hz,
            self.instant_target_points,
            self.instant_max_poll_hz,
            self.waveform_mode.as_str()
        )
    }

    fn acquisition_window(&self, response: &Frame) -> Result<Duration, SamplingError> {
        let seconds = if self.instant() {
            self.instant_duration_seconds()
        } else {
            let interval_us = response.positive("sampling_interval")?;
            let points = response.count("sampling_length_per_sample")?;
            let batches = response.count("sampling_time")?;
            if points == 0 || batches == 0 {
                return Err(SamplingError::Protocol(
                    "zero sampling_length_per_sample or sampling_time".into(),
                ));
            }
            // Half.Sample can repeat the entire buffered independent-cycle acquisition twice.
            let attempts = if self.waveform_mode == WaveformMode::IndependentCycle {
                3.0
            } else {
                1.0
            };
            (interval_us / 1e6) * f64::from(points) * f64::from(batches) * attempts
        };
        Self::duration(seconds)
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum SamplingPhase {
    Acquiring,
    Processing,
}

#[derive(Clone, Debug)]
pub struct SamplingProgress {
    pub phase: SamplingPhase,
    pub planned_seconds: f64,
    pub elapsed_seconds: f64,
    pub completed_cycles: u32,
    pub target_cycles: u32,
    pub successful_reads: u32,
    pub late_reads: u32,
    pub measuring: bool,
}

#[derive(Debug)]
pub struct SamplingResult {
    pub waveform_v: Vec<f64>,
    pub wave_interval_us: f64,
    pub tau_us: f64,
    pub w: f64,
    pub b: f64,
    pub loss: f64,
    pub sampling_interval_us: f64,
    pub waveform_mode: WaveformMode,
    pub raw: Option<RawSamplingFile>,
}

impl SamplingResult {
    pub fn time_us(&self) -> Vec<f64> {
        (0..self.waveform_v.len())
            .map(|index| self.wave_interval_us * index as f64)
            .collect()
    }

    pub fn fitted_v(&self) -> Vec<f64> {
        self.time_us()
            .into_iter()
            .map(|time| self.w * (-time / self.tau_us).exp() + self.b)
            .collect()
    }
}

/// A complete Half.Sample capture. Dropping it removes its staging directory.
#[derive(Debug)]
pub struct RawSamplingFile {
    directory: PathBuf,
    full_path: PathBuf,
    relative: String,
}

impl RawSamplingFile {
    fn create(working_dir: &Path) -> Result<Self, SamplingError> {
        static NEXT: AtomicU64 = AtomicU64::new(0);
        let working_dir = std::path::absolute(working_dir)
            .map_err(|error| SamplingError::RawFile(error.to_string()))?;
        let timestamp = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .map_err(|error| SamplingError::RawFile(error.to_string()))?
            .as_nanos();
        for _ in 0..8 {
            let name = format!(
                "half-sample-raw-{}-{timestamp}-{}",
                std::process::id(),
                NEXT.fetch_add(1, Ordering::Relaxed)
            );
            let directory = working_dir.join(&name);
            match fs::create_dir(&directory) {
                Ok(()) => {
                    return Ok(Self {
                        full_path: directory.join("capture.txt"),
                        directory,
                        relative: format!("{name}/capture.txt"),
                    });
                }
                Err(error) if error.kind() == std::io::ErrorKind::AlreadyExists => continue,
                Err(error) => return Err(SamplingError::RawFile(error.to_string())),
            }
        }
        Err(SamplingError::RawFile(
            "could not allocate a unique raw capture directory".into(),
        ))
    }

    pub fn path(&self) -> &Path {
        &self.full_path
    }

    fn validate(&self) -> Result<(), SamplingError> {
        let metadata = fs::symlink_metadata(&self.full_path)
            .map_err(|error| SamplingError::RawFile(error.to_string()))?;
        if !metadata.is_file() || metadata.len() == 0 {
            return Err(SamplingError::RawFile(
                "Half.Sample did not write a complete raw capture".into(),
            ));
        }
        Ok(())
    }
}

impl Drop for RawSamplingFile {
    fn drop(&mut self) {
        let _ = fs::remove_dir_all(&self.directory);
    }
}

#[derive(Debug, PartialEq, Eq)]
pub enum SamplingError {
    Configuration(String),
    Transport {
        operation: &'static str,
        detail: String,
    },
    Protocol(String),
    Rejected(String),
    Device {
        message: String,
        category: String,
        retryable: bool,
    },
    Timeout(&'static str),
    RawFile(String),
    Cleanup(String),
    Canceled,
    #[doc(hidden)]
    Interrupted,
}

impl SamplingError {
    pub fn retryable(&self) -> bool {
        matches!(self, Self::Device { category, retryable: true, .. }
            if !matches!(category.as_str(), "config" | "coverage" | "cancelled" | "file" | "command"))
    }

    pub fn canceled(&self) -> bool {
        matches!(self, Self::Canceled)
    }

    fn transport(operation: &'static str, error: impl fmt::Display) -> Self {
        Self::Transport {
            operation,
            detail: error.to_string(),
        }
    }

    fn requires_reset(&self) -> bool {
        matches!(
            self,
            Self::Transport { .. } | Self::Protocol(_) | Self::Timeout(_) | Self::Interrupted
        ) || matches!(self, Self::Rejected(message) if message == "now_in_measuring")
    }
}

impl fmt::Display for SamplingError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::Configuration(detail) => f.write_str(detail),
            Self::Transport { operation, detail } => write!(f, "Half.Sample {operation}: {detail}"),
            Self::Protocol(detail) => write!(f, "Half.Sample protocol error: {detail}"),
            Self::Rejected(message) => write!(f, "Half.Sample rejected the command: {message}"),
            Self::Device {
                message, category, ..
            } => write!(f, "Half.Sample {category} error: {message}"),
            Self::Timeout(operation) => write!(f, "Half.Sample timed out during {operation}"),
            Self::RawFile(detail) => write!(f, "Half.Sample raw capture error: {detail}"),
            Self::Cleanup(detail) => write!(f, "Half.Sample cleanup failed: {detail}"),
            Self::Canceled | Self::Interrupted => write!(f, "Half.Sample acquisition canceled"),
        }
    }
}

impl std::error::Error for SamplingError {}

pub struct Sampler {
    config: SamplerConfig,
    process: Option<Process>,
    ready: bool,
}

impl Sampler {
    pub fn new(config: SamplerConfig) -> Self {
        Self {
            config,
            process: None,
            ready: false,
        }
    }

    pub fn ensure_ready(&mut self) -> Result<(), SamplingError> {
        for duration in [
            self.config.response_timeout,
            self.config.poll_interval,
            self.config.acquisition_margin,
            self.config.cancellation_timeout,
            self.config.processing_timeout,
        ] {
            if duration.is_zero() || Instant::now().checked_add(duration).is_none() {
                return Err(SamplingError::Configuration(
                    "sampler timeouts and intervals must be positive and within range".into(),
                ));
            }
        }
        if self.ready {
            match self.process.as_mut().expect("ready process").running() {
                Ok(true) => return Ok(()),
                Ok(false) => {}
                Err(error) => return Err(self.reset(error, false)),
            }
        }
        self.close()?;
        let executable = runtime::resolve(self.config.executable.as_deref())?;
        self.process = Some(Process::spawn(&self.config, &executable)?);
        self.initialize_process(&executable)
            .map_err(|error| self.reset(error, false))?;
        self.ready = true;
        Ok(())
    }

    fn initialize_process(&self, executable: &Path) -> Result<(), SamplingError> {
        let handshake = self
            .standard_request("simple_test")
            .and_then(|frame| frame.boolean("success"))
            .map_err(|error| {
                SamplingError::transport(
                    "simple_test",
                    format!("{}: {error}", executable.display()),
                )
            })?;
        if !handshake {
            return Err(SamplingError::Protocol(format!(
                "{}: simple_test did not succeed",
                executable.display()
            )));
        }
        let requested = match self.config.sampler_mode {
            SamplerMode::Real => "real_sampler",
            SamplerMode::Mock => "mock_sampler",
        };
        let timeout = self.config.response_timeout;
        let selecting = self.request(
            "set_sampler",
            format!("set_sampler {requested}"),
            timeout,
            || false,
        )?;
        if selecting.string("sampler_name")? != requested
            || self
                .standard_request("get_sampler")?
                .string("sampler_name")?
                != requested
        {
            return Err(SamplingError::Protocol(format!(
                "{requested} selection or readback failed"
            )));
        }
        if self.config.sampler_mode == SamplerMode::Mock {
            const MOCK_NOISE_V: f64 = 0.1;
            let response = self.request(
                "set_sampler_value",
                format!("set_sampler_value mock_noise {MOCK_NOISE_V}"),
                timeout,
                || false,
            )?;
            if response.number("mock_noise")? != MOCK_NOISE_V {
                return Err(SamplingError::Protocol(
                    "mock_noise differs from the requested value".into(),
                ));
            }
        }
        Ok(())
    }

    pub fn measure(
        &mut self,
        params: &SamplingParams,
        mut progress: impl FnMut(SamplingProgress),
        canceled: impl Fn() -> bool,
    ) -> Result<SamplingResult, SamplingError> {
        params.validate()?;
        if canceled() {
            return Err(SamplingError::Canceled);
        }
        self.ensure_ready()?;
        if canceled() {
            return Err(SamplingError::Canceled);
        }
        let raw = params
            .save_raw
            .then(|| RawSamplingFile::create(&self.config.working_dir))
            .transpose()?;
        let result = self.acquire(params, raw.as_ref(), &mut progress, &canceled);
        match result {
            Ok(mut result) => {
                result.raw = raw;
                Ok(result)
            }
            Err(error) if error.requires_reset() => Err(self.reset(error, canceled())),
            Err(error) => Err(error),
        }
    }

    fn acquire(
        &self,
        params: &SamplingParams,
        raw: Option<&RawSamplingFile>,
        progress: &mut impl FnMut(SamplingProgress),
        canceled: &impl Fn() -> bool,
    ) -> Result<SamplingResult, SamplingError> {
        let operation = if raw.is_some() {
            "to_dump"
        } else {
            "to_measure"
        };
        let start = Instant::now();
        let response = self.request(
            operation,
            params.command(operation, raw),
            self.config.response_timeout,
            || false,
        )?;
        if !response.boolean("measuring")? {
            return Err(SamplingError::Protocol(format!(
                "{operation} did not acknowledge acquisition"
            )));
        }
        let planned = params
            .acquisition_window(&response)
            .map_err(|error| SamplingError::Protocol(error.to_string()))?;
        // to_dump stays busy until it finishes serializing the ADC readings.
        let dump_budget = if raw.is_some() {
            self.config.processing_timeout
        } else {
            Duration::ZERO
        };
        let deadline = planned
            .checked_add(self.config.acquisition_margin)
            .and_then(|duration| duration.checked_add(dump_budget))
            .and_then(|duration| start.checked_add(duration))
            .ok_or_else(|| {
                SamplingError::Protocol("acquisition deadline is out of range".into())
            })?;
        loop {
            if canceled() {
                self.cancel_active()?;
                return Err(SamplingError::Canceled);
            }
            let request_timeout = self
                .config
                .response_timeout
                .min(deadline.saturating_duration_since(Instant::now()));
            if request_timeout.is_zero() {
                return Err(SamplingError::Timeout("acquisition"));
            }
            let status = self.request(
                "to_sampling_progress",
                "to_sampling_progress".into(),
                request_timeout,
                || false,
            )?;
            let planned_seconds = status.nonnegative("planned_seconds")?;
            let reported_elapsed = status.nonnegative("elapsed_seconds")?;
            let measuring = status.boolean("measuring")?;
            progress(SamplingProgress {
                phase: SamplingPhase::Acquiring,
                planned_seconds: if planned_seconds > 0.0 {
                    planned_seconds
                } else {
                    planned.as_secs_f64()
                },
                elapsed_seconds: if planned_seconds > 0.0 {
                    reported_elapsed
                } else {
                    start.elapsed().as_secs_f64()
                },
                completed_cycles: status.count("completed_cycles")?,
                target_cycles: status.count("target_cycles")?,
                successful_reads: status.count("successful_reads")?,
                late_reads: status.count("late_reads")?,
                measuring,
            });
            if !measuring {
                break;
            }
            if !canceled() {
                thread::sleep(
                    self.config
                        .poll_interval
                        .min(deadline.saturating_duration_since(Instant::now())),
                );
            }
        }
        if canceled() {
            return Err(SamplingError::Canceled);
        }
        progress(SamplingProgress {
            phase: SamplingPhase::Processing,
            planned_seconds: 0.0,
            elapsed_seconds: 0.0,
            completed_cycles: 0,
            target_cycles: 0,
            successful_reads: 0,
            late_reads: 0,
            measuring: false,
        });
        let mut query = self.query(params, operation, canceled)?;
        if let Some(file) = raw {
            let acquired = query.boolean("diagnostic_sampling_success")?;
            let error = terminal_error(&query)?;
            if let Some(error) = error {
                if !acquired
                    || !matches!(&error, SamplingError::Device { category, .. }
                    if matches!(category.as_str(), "alignment" | "fit" | "waveform_count" | "state"))
                {
                    return Err(error);
                }
            } else if !acquired {
                return Err(SamplingError::Protocol(
                    "to_dump reported success without a completed acquisition".into(),
                ));
            }
            file.validate()?;
            self.request(
                "to_process",
                format!(
                    "to_process {} {}",
                    file.relative,
                    params.waveform_mode.as_str()
                ),
                self.config.processing_timeout,
                canceled,
            )?;
            query = self.query(params, operation, canceled)?;
        }
        if let Some(error) = terminal_error(&query)? {
            return Err(error);
        }
        if !query.boolean("diagnostic_sampling_success")? {
            return Err(SamplingError::Protocol(
                "measurement reported success without a completed acquisition".into(),
            ));
        }
        if canceled() {
            return Err(SamplingError::Canceled);
        }
        let result = SamplingResult {
            waveform_v: query.waveform()?,
            wave_interval_us: query.positive("wave_interval")?,
            tau_us: query.positive("tau")?,
            w: query.number("w")?,
            b: query.number("b")?,
            loss: query.nonnegative("loss")?,
            sampling_interval_us: query.positive("sampling_interval")?,
            waveform_mode: params.waveform_mode,
            raw: None,
        };
        let last_time = (result.waveform_v.len() - 1) as f64 * result.wave_interval_us;
        if !last_time.is_finite() || !(result.w + result.b).is_finite() {
            return Err(SamplingError::Protocol(
                "nonfinite reconstructed fit or waveform time axis".into(),
            ));
        }
        Ok(result)
    }

    fn query(
        &self,
        params: &SamplingParams,
        operation: &str,
        canceled: &impl Fn() -> bool,
    ) -> Result<Frame, SamplingError> {
        let query = self.request(
            "to_query",
            "to_query".into(),
            self.config.response_timeout,
            canceled,
        )?;
        if query.boolean("measuring")? {
            return Err(SamplingError::Protocol(
                "to_query reported acquisition active after idle progress".into(),
            ));
        }
        if query.string("waveform_processing_mode")? != params.waveform_mode.as_str() {
            return Err(SamplingError::Protocol(
                "waveform_processing_mode differs from the requested mode".into(),
            ));
        }
        let acquisition_mode = if params.instant() {
            "instant_ai"
        } else {
            "buffered_ai"
        };
        if query.string("acquisition_mode")? != acquisition_mode {
            return Err(SamplingError::Protocol(
                "acquisition_mode differs from the requested mode".into(),
            ));
        }
        if query.string("diagnostic_operation")? != operation {
            return Err(SamplingError::Protocol(
                "diagnostic_operation differs from the acknowledged operation".into(),
            ));
        }
        Ok(query)
    }

    fn standard_request(&self, operation: &'static str) -> Result<Frame, SamplingError> {
        self.request(
            operation,
            operation.into(),
            self.config.response_timeout,
            || false,
        )
    }

    fn request(
        &self,
        operation: &'static str,
        command: String,
        timeout: Duration,
        canceled: impl Fn() -> bool,
    ) -> Result<Frame, SamplingError> {
        self.process
            .as_ref()
            .expect("process established before request")
            .request(operation, command, Instant::now() + timeout, canceled)
    }

    fn cancel_active(&self) -> Result<(), SamplingError> {
        let deadline = Instant::now() + self.config.cancellation_timeout;
        let remaining = || {
            self.config
                .response_timeout
                .min(deadline.saturating_duration_since(Instant::now()))
        };
        self.request(
            "to_cancel_sampling",
            "to_cancel_sampling".into(),
            remaining(),
            || false,
        )?;
        while !remaining().is_zero() {
            if !self
                .request("is_measuring", "is_measuring".into(), remaining(), || false)?
                .boolean("measuring")?
            {
                return Ok(());
            }
            thread::sleep(self.config.poll_interval.min(remaining()));
        }
        Err(SamplingError::Timeout("cancel acquisition"))
    }

    fn reset(&mut self, error: SamplingError, canceled: bool) -> SamplingError {
        match self.close() {
            Ok(()) if canceled || matches!(error, SamplingError::Interrupted) => {
                SamplingError::Canceled
            }
            Ok(()) => error,
            Err(cleanup) => SamplingError::Cleanup(format!("{error}; {cleanup}")),
        }
    }

    pub fn close(&mut self) -> Result<(), SamplingError> {
        self.ready = false;
        if let Some(process) = &mut self.process {
            process.stop(self.config.cancellation_timeout)?;
        }
        self.process = None;
        Ok(())
    }
}

impl Drop for Sampler {
    fn drop(&mut self) {
        let _ = self.close();
    }
}

fn terminal_error(query: &Frame) -> Result<Option<SamplingError>, SamplingError> {
    let category = query.string("error_category")?;
    let retryable = query.boolean("retryable")?;
    if query.boolean("cancelled")? || category == "cancelled" {
        return Ok(Some(SamplingError::Canceled));
    }
    if query.boolean("success")? {
        if !category.is_empty() || retryable {
            return Err(SamplingError::Protocol(
                "successful result has error flags".into(),
            ));
        }
        return Ok(None);
    }
    let message = query.string("message")?;
    if category.is_empty() || message.is_empty() {
        return Err(SamplingError::Protocol(
            "failed result is missing its error category or message".into(),
        ));
    }
    Ok(Some(SamplingError::Device {
        message,
        category,
        retryable,
    }))
}
