# half-sample

Rust client for Half.Sample acquisition and exponential waveform fitting. The crate includes the Rust client and the matching Windows x64 acquisition program. Simulated acquisition runs on a machine with no board, vendor driver or Python installation. For hardware acquisition, install the PCI-1714 vendor driver separately.

## First waveform

On Windows x64 with Rust 1.89 or later, run `cargo new my-sampler`, enter the project directory and run `cargo add half-sample`. Put this code in `src/main.rs` and run `cargo run` from a writable directory.

```rust
use half_sample::{Sampler, SamplerConfig, SamplerMode, SamplingParams};

fn main() -> Result<(), Box<dyn std::error::Error>> {
    let config = SamplerConfig::bundled(std::env::current_dir()?, SamplerMode::Mock);
    let mut sampler = Sampler::new(config);
    let result = sampler.measure(&SamplingParams::new(10.0, 1), |_| {}, || false)?;
    let fitted = result.fitted_v();
    println!("Measured {} points, fitted {} points, tau = {:.3} µs",
             result.waveform_v.len(), fitted.len(), result.tau_us);
    sampler.close()?;
    Ok(())
}
```

This captures one averaged waveform at 10 Hz. `waveform_v` contains measured volts, `fitted_v()` returns fitted volts, and `time_us()` returns their time axis in microseconds. The two closures receive progress updates and signal cancellation. Use one sampler for sequential measurements and call `close()` to report shutdown errors.

## Deployment

- Bundled mode verifies the embedded runtime against the cached file at `%LOCALAPPDATA%\Half.Sample\runtime\<version>\<sha256>\sample.exe` before each process launch. It atomically installs or repairs that file when required. Runtime startup works offline.
- The working directory passed to the config must already exist and be writable. It holds `half-sample.stderr.log` and the optional raw capture. A returned `RawSamplingFile` owns its staged file until dropped. Copy it while the result is alive to keep it.
- Pass `SamplerMode::Real` to use the PCI-1714 with its matching driver installed. To use an explicitly installed compatible executable, call `SamplerConfig::new(absolute_executable, working_directory)`. This constructor selects real hardware by default. Set `config.sampler_mode = SamplerMode::Mock` for simulation. Invalid overrides return an error containing the path.
- From a Half.Sample source checkout, build the Windows x64 runtime and copy `cpp_build/sample.exe` to `rust/runtime/windows-x86_64/sample.exe` before running `cargo test --manifest-path rust/Cargo.toml --locked`. The published crate already includes this binary.
