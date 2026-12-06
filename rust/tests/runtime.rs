use half_sample::{Sampler, SamplerConfig};
use std::{
    fs,
    path::{Path, PathBuf},
    sync::atomic::{AtomicU32, Ordering},
};

struct Scratch(PathBuf);
impl Scratch {
    fn new() -> Self {
        static NEXT: AtomicU32 = AtomicU32::new(0);
        let dir = std::env::temp_dir().join(format!(
            "half-sample-test-{}-{}",
            std::process::id(),
            NEXT.fetch_add(1, Ordering::Relaxed)
        ));
        fs::create_dir(&dir).unwrap();
        Self(dir)
    }
}
impl Drop for Scratch {
    fn drop(&mut self) {
        fs::remove_dir_all(&self.0).unwrap();
    }
}

#[test]
fn invalid_override_reports_path_and_cause() {
    let scratch = Scratch::new();
    let bad = scratch.0.join("broken.exe");
    fs::write(&bad, b"invalid executable").unwrap();
    for path in [
        Path::new("relative.exe"),
        Path::new(""),
        &scratch.0.join("missing.exe"),
        &scratch.0,
        &bad,
    ] {
        let config = SamplerConfig::new(path, &scratch.0);
        let message = Sampler::new(config).ensure_ready().unwrap_err().to_string();
        assert!(
            message.contains(&*path.display().to_string()),
            "missing path: {message}"
        );
        if !path.is_absolute() {
            assert!(message.contains("absolute"), "{message}");
        }
    }
}

#[test]
fn incompatible_override_identifies_the_program_that_failed_its_handshake() {
    let scratch = Scratch::new();
    let path = std::env::current_exe().unwrap();
    let mut config = SamplerConfig::new(&path, &scratch.0);
    // The test runner exits after listing tests and cannot respond to simple_test.
    config.args.push("--list".into());
    let message = Sampler::new(config).ensure_ready().unwrap_err().to_string();
    assert!(message.contains(&*path.display().to_string()), "{message}");
    assert!(message.contains("simple_test"), "{message}");
}

#[cfg(all(windows, target_arch = "x86_64"))]
mod windows {
    use super::*;
    use half_sample::{SamplerMode, SamplingParams};
    use sha2::{Digest, Sha256};
    use std::{
        env,
        process::{Child, Command},
        thread,
        time::{Duration, Instant},
    };

    const IMAGE: &[u8] = include_bytes!("../runtime/windows-x86_64/sample.exe");

    fn runtime_path(root: &Path) -> PathBuf {
        let digest: String = Sha256::digest(IMAGE)
            .iter()
            .map(|b| format!("{b:02x}"))
            .collect();
        root.join("Half.Sample/runtime")
            .join(env!("CARGO_PKG_VERSION"))
            .join(digest)
            .join("sample.exe")
    }

    fn start_worker(root: &Path, id: usize) -> Child {
        let work_dir = root.join(format!("run-{id}"));
        fs::create_dir(&work_dir).unwrap();
        Command::new(env::current_exe().unwrap())
            .args(["--exact", "windows::worker", "--nocapture"])
            .env("LOCALAPPDATA", root)
            .env("HALF_SAMPLE_TEST_WORK", &work_dir)
            .current_dir(work_dir)
            .spawn()
            .unwrap()
    }

    #[test]
    fn worker() {
        let Some(work_dir) = env::var_os("HALF_SAMPLE_TEST_WORK").map(PathBuf::from) else {
            return;
        };
        let root = work_dir.parent().unwrap();
        fs::write(work_dir.join("ready"), b"").unwrap();
        let limit = Instant::now() + Duration::from_secs(30);
        while !root.join("start").is_file() {
            assert!(Instant::now() < limit, "parent did not release workers");
            thread::sleep(Duration::from_millis(5));
        }
        let mut sampler = Sampler::new(SamplerConfig::bundled(&work_dir, SamplerMode::Mock));
        let result = sampler
            .measure(&SamplingParams::new(10.0, 1), |_| {}, || false)
            .unwrap();
        let fitted = result.fitted_v();
        assert!(!result.waveform_v.is_empty());
        assert_eq!(result.waveform_v.len(), fitted.len());
        assert!(
            fitted
                .iter()
                .chain(&result.waveform_v)
                .all(|v| v.is_finite())
        );
        sampler.close().unwrap();
    }

    #[test]
    fn concurrent_processes_install_one_verified_image_and_reuse_it() {
        let root = Scratch::new();
        let mut first = start_worker(&root.0, 1);
        let mut second = start_worker(&root.0, 2);
        let deadline = Instant::now() + Duration::from_secs(30);
        while !root.0.join("run-1/ready").exists() || !root.0.join("run-2/ready").exists() {
            assert!(Instant::now() < deadline);
            thread::sleep(Duration::from_millis(5));
        }
        fs::write(root.0.join("start"), b"").unwrap();
        let statuses = [first.wait().unwrap(), second.wait().unwrap()];
        assert!(statuses.iter().all(|status| status.success()));
        let exe = runtime_path(&root.0);
        assert_eq!(fs::read(&exe).unwrap().as_slice(), IMAGE);
        let original = exe.metadata().unwrap().modified().unwrap();
        assert!(start_worker(&root.0, 3).wait().unwrap().success());
        assert_eq!(original, exe.metadata().unwrap().modified().unwrap());
    }

    #[test]
    fn repairs_same_length_corrupt_image_before_launch() {
        let root = Scratch::new();
        let exe = runtime_path(&root.0);
        fs::create_dir_all(exe.parent().unwrap()).unwrap();
        fs::write(&exe, vec![0; IMAGE.len()]).unwrap();
        fs::write(root.0.join("start"), b"").unwrap();
        assert!(start_worker(&root.0, 1).wait().unwrap().success());
        assert_eq!(fs::read(exe).unwrap().as_slice(), IMAGE);
    }
}
