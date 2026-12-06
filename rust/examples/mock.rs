use half_sample::{Sampler, SamplerConfig, SamplerMode, SamplingParams};

fn main() -> Result<(), Box<dyn std::error::Error>> {
    let config = SamplerConfig::bundled(std::env::current_dir()?, SamplerMode::Mock);
    let mut sampler = Sampler::new(config);
    let result = sampler.measure(&SamplingParams::new(10.0, 1), |_| {}, || false)?;
    let fitted = result.fitted_v();
    assert!(!result.waveform_v.is_empty());
    assert_eq!(result.waveform_v.len(), fitted.len());
    assert!(
        result
            .waveform_v
            .iter()
            .chain(&fitted)
            .all(|v| v.is_finite())
    );
    println!(
        "Measured {} points, fitted {} points, tau = {:.3} µs",
        result.waveform_v.len(),
        fitted.len(),
        result.tau_us
    );
    sampler.close()?;
    Ok(())
}
