use half_sample::{
    Sampler, SamplerConfig, SamplerMode, SamplingError, SamplingParams, SamplingPhase, WaveformMode,
};
use std::{
    fs,
    path::{Path, PathBuf},
    process::Command,
    sync::{
        OnceLock,
        atomic::{AtomicBool, AtomicU32, Ordering},
    },
    time::{Duration, Instant},
};

static FIXTURE: OnceLock<PathBuf> = OnceLock::new();
static NEXT: AtomicU32 = AtomicU32::new(0);

fn executable() -> &'static Path {
    FIXTURE.get_or_init(|| {
        let directory = Path::new(env!("CARGO_MANIFEST_DIR")).join("target");
        fs::create_dir_all(&directory).unwrap();
        let exe = directory.join(format!(
            "sampling-fixture-{}{}",
            std::process::id(),
            std::env::consts::EXE_SUFFIX
        ));
        let status = Command::new("rustc")
            .arg(Path::new(env!("CARGO_MANIFEST_DIR")).join("tests/support/fixture.rs"))
            .arg("--edition=2021")
            .arg("-o")
            .arg(&exe)
            .status()
            .unwrap();
        assert!(status.success());
        exe
    })
}

struct TestSampler {
    sampler: Sampler,
    directory: PathBuf,
}

impl TestSampler {
    fn new(scenario: &str) -> Self {
        Self::configured(scenario, |_| {})
    }

    fn configured(scenario: &str, configure: impl FnOnce(&mut SamplerConfig)) -> Self {
        let executable = executable();
        let directory = executable.parent().unwrap().join(format!(
            "sampling test {} {}",
            std::process::id(),
            NEXT.fetch_add(1, Ordering::Relaxed)
        ));
        fs::create_dir(&directory).unwrap();
        let mut config = SamplerConfig::new(executable, &directory);
        config.args.push(scenario.into());
        config.response_timeout = Duration::from_millis(750);
        config.poll_interval = Duration::from_millis(10);
        config.cancellation_timeout = Duration::from_millis(100);
        configure(&mut config);
        Self {
            sampler: Sampler::new(config),
            directory,
        }
    }

    fn commands(&self) -> String {
        fs::read_to_string(self.directory.join("commands.txt")).unwrap()
    }
}

impl Drop for TestSampler {
    fn drop(&mut self) {
        self.sampler.close().unwrap();
        fs::remove_dir_all(&self.directory).unwrap();
    }
}

#[test]
fn selects_and_configures_mock_on_every_new_process() {
    let mut test =
        TestSampler::configured("normal", |config| config.sampler_mode = SamplerMode::Mock);
    for _ in 0..2 {
        test.sampler.ensure_ready().unwrap();
        let result = test
            .sampler
            .measure(&SamplingParams::new(0.05, 1), |_| {}, || false)
            .unwrap();
        assert!(!result.waveform_v.is_empty());
        test.sampler.close().unwrap();
    }
    let commands = test.commands();
    assert_eq!(
        commands
            .matches("set_sampler mock_sampler\nget_sampler\nset_sampler_value mock_noise 0.1\n")
            .count(),
        2
    );
    assert!(!commands.contains("real_sampler"));
}

#[test]
fn refuses_acquisition_when_mock_selection_or_noise_readback_disagrees() {
    for (scenario, field) in [
        ("mock-readback-real", "mock_sampler"),
        ("wrong-noise", "mock_noise"),
    ] {
        let mut test =
            TestSampler::configured(scenario, |config| config.sampler_mode = SamplerMode::Mock);
        for _ in 0..2 {
            let error = test
                .sampler
                .measure(&SamplingParams::new(0.05, 1), |_| {}, || false)
                .unwrap_err();
            assert!(matches!(error, SamplingError::Protocol(message) if message.contains(field)));
        }
        let commands = test.commands();
        assert_eq!(commands.matches("set_sampler mock_sampler").count(), 2);
        assert!(!commands.contains("to_measure"));
        assert!(!commands.contains("real_sampler"));
    }
}

#[test]
fn reads_measured_wave_and_fit_from_one_persistent_real_session() {
    let mut test = TestSampler::new("normal");
    test.sampler.ensure_ready().unwrap();
    let mut params = SamplingParams::new(0.05, 1);
    params.waveform_mode = WaveformMode::IndependentCycle;
    let mut progress = Vec::new();
    for _ in 0..2 {
        let measured = test
            .sampler
            .measure(&params, |p| progress.push(p), || false)
            .unwrap();
        assert_eq!(measured.waveform_v, [0.4, 0.7, 1.0, 1.0]);
        assert_eq!(measured.wave_interval_us, 50_000.0);
        assert_eq!(
            (measured.tau_us, measured.w, measured.b, measured.loss),
            (800.0, -0.8, 1.2, 0.001)
        );
        assert!(measured.raw.is_none());
    }
    assert!(
        progress.iter().any(|p| p.phase == SamplingPhase::Acquiring
            && p.planned_seconds == 40.0
            && p.measuring)
    );
    let commands = test.commands();
    assert_eq!(commands.matches("set_sampler real_sampler").count(), 1);
    assert!(!commands.contains("mock_noise"));
    assert_eq!(commands.matches("get_sampler").count(), 1);
    assert_eq!(
        commands
            .matches("to_measure 1 0.05 False 0.125 100 10 independent_cycle")
            .count(),
        2
    );
}

#[test]
fn raw_dump_has_a_file_processing_budget_before_replay() {
    let mut test = TestSampler::configured("buffered", |config| {
        config.acquisition_margin = Duration::from_millis(75);
        config.poll_interval = Duration::from_millis(200);
        config.processing_timeout = Duration::from_secs(2);
    });
    let mut params = SamplingParams::new(10.0, 8);
    let error = test.sampler.measure(&params, |_| {}, || false).unwrap_err();
    assert!(matches!(error, SamplingError::Timeout(_)));

    params.save_raw = true;
    let measured = test.sampler.measure(&params, |_| {}, || false).unwrap();
    assert!(measured.raw.unwrap().path().is_file());
    assert!(test.commands().contains("to_process "));
}

#[test]
fn replays_raw_file_after_acquisition_and_keeps_it_until_owner_drops() {
    let mut test = TestSampler::new("raw");
    let mut params = SamplingParams::new(0.05, 1);
    params.save_raw = true;
    let measured = test.sampler.measure(&params, |_| {}, || false).unwrap();
    let raw = measured.raw.unwrap();
    assert_eq!(fs::read_to_string(raw.path()).unwrap(), "raw acquisition");
    let path = raw.path().to_owned();
    assert!(path.starts_with(&test.directory));
    let commands = test.commands();
    let dump = commands
        .lines()
        .find_map(|line| line.strip_prefix("to_dump "))
        .unwrap();
    let relative = dump.split_whitespace().next().unwrap();
    assert!(Path::new(relative).is_relative());
    assert!(commands.contains(&format!("to_process {relative} threshold_accumulation")));
    assert_eq!(commands.matches("to_query").count(), 2);
    drop(raw);
    assert!(!path.exists());
}

#[test]
fn rejects_partial_raw_after_failed_acquisition_with_terminal_retry_flag() {
    let mut test = TestSampler::new("failed-acquisition");
    let mut params = SamplingParams::new(0.05, 1);
    params.save_raw = true;
    let error = test.sampler.measure(&params, |_| {}, || false).unwrap_err();
    assert!(error.retryable());
    let commands = test.commands();
    assert!(!commands.contains("to_process"));
    assert!(
        fs::read_dir(&test.directory)
            .unwrap()
            .all(|entry| !entry.unwrap().path().is_dir())
    );
}

#[test]
fn stops_and_waits_for_idle_before_releasing_canceled_acquisition() {
    let mut test = TestSampler::new("cancel");
    let cancel = AtomicBool::new(false);
    let error = test
        .sampler
        .measure(
            &SamplingParams::new(0.05, 1),
            |p| {
                if p.measuring {
                    cancel.store(true, Ordering::Relaxed);
                }
            },
            || cancel.load(Ordering::Relaxed),
        )
        .unwrap_err();
    assert!(error.canceled());
    assert!(!error.retryable());
    let commands = test.commands();
    assert!(commands.contains("to_cancel_sampling\nis_measuring\n"));
    test.sampler.ensure_ready().unwrap();
    assert_eq!(
        test.commands().matches("set_sampler real_sampler").count(),
        1
    );
}

#[test]
fn times_out_unknown_start_without_retry_and_reopens_with_real_mode() {
    let mut test = TestSampler::new("hang-once");
    let start = Instant::now();
    let error = test
        .sampler
        .measure(&SamplingParams::new(0.05, 1), |_| {}, || false)
        .unwrap_err();
    assert_eq!(error, SamplingError::Timeout("to_measure"));
    assert!(!error.retryable());
    assert!(start.elapsed() < Duration::from_secs(3));
    let commands = test.commands();
    assert_eq!(commands.matches("to_measure ").count(), 1);
    let measured = test
        .sampler
        .measure(&SamplingParams::new(0.05, 1), |_| {}, || false)
        .unwrap();
    assert_eq!(measured.tau_us, 800.0);
    assert_eq!(
        test.commands().matches("set_sampler real_sampler").count(),
        2
    );
}

#[test]
fn rejects_terminal_mismatch_and_nonfinite_waveform() {
    for (scenario, field) in [
        ("wrong-mode", "waveform_processing_mode"),
        ("nonfinite", "wave"),
    ] {
        let mut test = TestSampler::new(scenario);
        let error = test
            .sampler
            .measure(&SamplingParams::new(0.05, 1), |_| {}, || false)
            .unwrap_err();
        assert!(matches!(&error, SamplingError::Protocol(message) if message.contains(field)));
        assert!(!error.retryable());
    }
}
