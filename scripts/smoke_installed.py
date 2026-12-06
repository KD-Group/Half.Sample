"""Run with an isolated interpreter from an empty directory after installing the release."""
import math
import os
from pathlib import Path
import sys
import time

import sample


def main():
    os.environ['PATH'] = ''
    sampler = sample.Sampler()
    driver = Path(sampler.execution_path)
    expected = Path(sample.__file__).resolve().with_name('sample.exe')
    if driver != expected or Path(sys.prefix).resolve() not in driver.parents:
        raise RuntimeError('Expected installed sample.exe in {}, got {}'.format(sys.prefix, driver))
    try:
        sampler.set_sampler('mock_sampler')
        if sampler.get_sampler().sampler_name != 'mock_sampler':
            raise RuntimeError('Mock sampler readback failed')
        sampler.set_sampler_value('mock_noise', 0)
        sampler.measure(1, 10.0)
        deadline = time.monotonic() + 20
        while sampler.is_measuring:
            if time.monotonic() >= deadline:
                raise RuntimeError('Mock acquisition timed out')
            time.sleep(0.02)
        result = sampler.query()
        if not result.success or not result.wave or len(result.wave) != len(result.estimate):
            raise RuntimeError('Missing measured or fitted waveform: {}'.format(result.message))
        if not all(math.isfinite(point) for wave in (result.wave, result.estimate) for point in wave):
            raise RuntimeError('Non-finite waveform value')
        print('Python {}: {} measured and fitted points using {}'.format(
            sys.version.split()[0], len(result.wave), driver))
    finally:
        if hasattr(sampler, 'p_'):
            sampler.p_.terminate()


if __name__ == '__main__':
    main()
