import math
import random
import time

import pytest

from sample import Sampler


@pytest.fixture
def client():
    device = Sampler()
    device.set_sampler("mock_sampler")
    try:
        yield device
    finally:
        device.p.terminate()


def replay(client, path, frequency=0.1, mode="independent_cycle"):
    client.communicate("to_config 1 {} False 0.1 100 10 {}".format(frequency, mode))
    client.process(str(path), mode)
    return client.query()


def instant_file(path, tau, count=50, shift=0.0):
    rows = [
        "#HALF_SAMPLE_INSTANT_AI_V2", "emitting_frequency=0.1", "target_points=100",
        "number_of_waveforms=1", "max_reliable_polling_hz=10", "planned_duration_seconds=20",
        "actual_duration_seconds=20", "planned_seconds,actual_seconds,voltage,read_success,read_error_code",
    ]
    for i in range(201):
        planned = i / 10.0
        j = (i - 25) % 100
        delay = 0.001 if i == 125 else shift if j % 2 and j < count else 0.0
        high = 0.146484 - 0.026484 * math.exp(-(j / 10.0 + delay) / tau) if tau else 0.13
        rows.append("{},{},{},1,0".format(planned, planned + delay, high if j < count else 0))
    path.write_text("\n".join(rows) + "\n", encoding="ascii")
    return path


@pytest.mark.parametrize("mode", ["independent_cycle", "threshold_accumulation"])
@pytest.mark.parametrize("seconds", [0.25, 0.5])
def test_buffered_fits_known_charge_without_discharge(client, tmp_path, seconds, mode):
    # 1 MHz, 2 Hz, 40% duty. One accepted cycle, two complete periods in the dump.
    high = ",".join("%.10f" % (0.146484 - 0.026484 * math.exp(-i / 1e6 / seconds)) for i in range(200000))
    period = "0," * 100000 + high + ",0" * 200000
    path = tmp_path / "buffered.txt"
    path.write_text(period + "," + period, encoding="ascii")
    r = replay(client, path, 2, mode)
    assert r.success, r.message
    assert abs(r.tau / (seconds * 1e6) - 1) < .01
    assert abs(r.fit_v_inf - .146484) < .0002
    if mode == "independent_cycle":
        assert r.v_inf == pytest.approx(r.cycle_vtop - r.cycle_vbase, abs=2e-6)
    assert r.v_inf < r.fit_v_inf
    assert min(r.wave) >= .119


@pytest.mark.parametrize("mode", ["independent_cycle", "threshold_accumulation"])
@pytest.mark.parametrize("count", [35, 50, 65])
def test_instant_uses_measured_times_and_excludes_falling_sample(client, tmp_path, count, mode):
    r = replay(client, instant_file(tmp_path / "instant.txt", .5, count, .037), mode=mode)
    assert r.success, r.message
    assert r.tau == pytest.approx(500000, rel=.001)
    assert r.b == pytest.approx(.146484, abs=.00001)
    assert len(r.wave) == len(r.time_line) == count
    assert r.time_line[1] == pytest.approx(137000)
    assert r.time_line[2] == pytest.approx(200000)
    assert min(r.wave) >= .119


def test_flat_charge_keeps_diagnostic_wave_only_until_next_query_target(client, tmp_path):
    assert replay(client, instant_file(tmp_path / "first.txt", .1)).success
    flat = replay(client, instant_file(tmp_path / "flat.txt", 0))
    assert not flat.success and flat.message == "fit_not_identifiable"
    assert flat.tau == 0 and not flat.estimate
    assert flat.wave == pytest.approx([.13] * 50)
    assert flat.time_line[-1] == pytest.approx(4900000)
    missing = replay(client, tmp_path / "missing.txt")
    assert not missing.success and not missing.wave and not missing.time_line


def test_online_instant_estimates_slow_charge(client):
    client.set_sampler_value("mock_tau", 2000000)
    client.set_sampler_value("mock_phase_offset", .25)
    client.measure(1, .1, False, .1, 100, 10, "independent_cycle")
    deadline = time.monotonic() + 10.0
    while client.is_measuring:
        assert time.monotonic() < deadline
        time.sleep(.01)
    r = client.query()
    assert r.success and r.tau == pytest.approx(2000000, rel=.001)
    assert r.b == pytest.approx(5.0, abs=.001)


def test_motion_preserves_original_voltage_path_and_does_not_leak(client, tmp_path):
    path = instant_file(tmp_path / "motion.txt", .5)
    client.process(str(path), "independent_cycle", motion_risk=True)
    old = client.query()
    # The 1 ms delay at the next rise mixes a falling sample into bin 49
    # on the old path. Pin its observed voltage, not a presumed tau limit.
    assert old.success and old.v_inf == pytest.approx(.136320, abs=.000001)
    assert old.wave[-1] == pytest.approx(-.006)
    client.process(str(path), "independent_cycle")
    assert client.query().tau == pytest.approx(500000, abs=.1)


def test_raw_time_multicycle_uses_all_cycles(client):
    client.set_sampler_value("mock_tau", 1500000)
    client.set_sampler_value("mock_phase_offset", .23)
    client.measure(3, .05, False, .1, 100, 10, "independent_cycle")
    while client.is_measuring:
        time.sleep(.01)
    r = client.query()
    assert r.instant_ai_complete_waveforms == 3
    assert r.success and r.tau == pytest.approx(1500000, rel=.001)
    assert len(r.wave) == 50


@pytest.mark.parametrize("hz", [.125, .1])
@pytest.mark.parametrize("cycles", [1, 32])
@pytest.mark.parametrize("phase", [0, .005])
def test_charge_start_between_thresholds_uses_only_complete_cycles(client, tmp_path, hz, cycles, phase):
    for key, value in (("mock_phase_offset", phase), ("mock_noise", 0), ("mock_tau", 500000),
                       ("mock_v0", .02), ("mock_v_inf", .146484)):
        client.set_sampler_value(key, value)
    path = tmp_path / "slow_rise.txt"
    client.dump(str(path), cycles, hz, False, .1, 100, 10, "independent_cycle", extra_seconds=0)
    while client.is_measuring:
        time.sleep(.005)
    client.process(str(path), "independent_cycle")
    r = client.query()
    assert r.success, r.message
    assert r.instant_ai_complete_waveforms == r.fit_cycles == cycles
    assert r.tau == pytest.approx(500000, rel=.01)
    assert r.fit_v_inf == pytest.approx(.146484, abs=.001)
    rows = path.read_text(encoding="ascii").splitlines()
    cutoff = (cycles + .49) / hz
    short = [row for row in rows if not row[0].isdigit() or float(row.split(",")[0]) < cutoff]
    path.write_text("\n".join(short) + "\n", encoding="ascii")
    client.process(str(path), "independent_cycle")
    truncated = client.query()
    assert not truncated.success and truncated.message == "instant_ai_waveform_count_insufficient"
    assert not truncated.instant_ai_complete_waveforms


@pytest.mark.parametrize("hz,points", [(.125, 80), (.1, 100)])
@pytest.mark.parametrize("threshold,cycles", [(.1, 1), (.1, 32), (.125, 3), (.125, 64)])
def test_limited_grid_survives_dump_and_replay(client, tmp_path, hz, points, threshold, cycles):
    for key, value in (("mock_phase_offset", 0), ("mock_noise", 0), ("mock_tau", 500000),
                       ("mock_v0", .12), ("mock_v_inf", .146484)):
        client.set_sampler_value(key, value)
    path = tmp_path / "limited.txt"
    client.dump(str(path), cycles, hz, False, threshold, 100, 10, "independent_cycle", extra_seconds=30)
    deadline = time.monotonic() + 15
    while client.is_measuring:
        assert time.monotonic() < deadline
        time.sleep(.01)
    assert "target_points={}".format(points) in path.read_text(encoding="ascii").splitlines()
    client.process(str(path), "independent_cycle")
    r = client.query()
    assert r.success and r.acquisition_mode == "instant_ai", r.message
    assert r.instant_ai_complete_waveforms >= cycles
    assert r.tau == pytest.approx(500000, rel=.01)
    assert r.fit_v_inf == pytest.approx(.146484, abs=.001)


def test_one_jump_followed_by_a_plateau_is_not_a_tau(client):
    client.set_sampler_value("mock_tau", 100)
    client.measure(1, .05, False, .1, 100, 10)
    while client.is_measuring:
        time.sleep(.01)
    r = client.query()
    assert not r.success and r.message == "fit_not_identifiable"
    assert r.wave[:3] == [2.5, 5.0, 5.0]
    assert not r.estimate


def test_adaptive_cycle_limit_and_cancellation(client):
    client.set_sampler_value("mock_tau", 500000)
    client.set_sampler_value("mock_noise", .1)
    client.set_sampler_value("mock_phase_offset", .25)
    client.measure(1, .1, False, .1, 100, 10, "independent_cycle", extra_seconds=150)
    while client.is_measuring:
        time.sleep(.01)
    r = client.query()
    assert r.success and r.fit_quality == "limited" and r.extra_cycles == 7
    assert r.stop_reason == "cycle_limit" and r.extra_seconds_used == 70 and r.fit_cycles == 8
    client.set_sampler_value("mock_work_iterations", 100000000)
    client.measure(1, .1, False, .1, 100, 10, "independent_cycle", extra_seconds=150)
    client.cancel_sampling()
    while client.is_measuring:
        time.sleep(.01)
    cancelled = client.query()
    assert not cancelled.success and cancelled.cancelled and not cancelled.estimate and not cancelled.wave


def test_failing_v2_does_not_replace_buffered_config(client, tmp_path):
    client.communicate("to_config 1 2 False 0 100 10 independent_cycle")
    client.process(str(instant_file(tmp_path / "flat.txt", 0)), "independent_cycle")
    r = client.query()
    assert not r.success and r.wave and r.acquisition_mode == "instant_ai"
    path = tmp_path / "buffered.txt"
    period = "0," * 100000 + "0.12," * 249999 + "0.12" + ",0" * 150000
    path.write_text(period + "," + period, encoding="ascii")
    client.process(str(path), "independent_cycle")
    r = client.query()
    assert r.acquisition_mode == "buffered_ai" and r.message == "fit_not_identifiable" and r.wave


def test_motion_capability_depends_on_running_binary(client, monkeypatch):
    assert client.supports_motion_risk
    from sample import Result
    monkeypatch.setattr(client, "communicate", lambda command: Result())
    assert not client.supports_motion_risk


@pytest.mark.parametrize("times", [[0, 1], [0, 0, 1], [0, 2, 1], [0, float("nan"), 2]])
@pytest.mark.parametrize("success", [False, True])
def test_malformed_time_axis_does_not_reach_display(client, monkeypatch, times, success):
    from sample import Result
    r = Result()
    r.success, r.tau, r.wave, r.wave_time_us = success, 10., [.1, .11, .12], times
    monkeypatch.setattr(client, "communicate", lambda command: r)
    result = client.query()
    assert not result.success and not result.wave and not result.time_line


def test_reject_invalid_fit_voltage(client, monkeypatch):
    from sample import Result
    r = Result()
    r.success, r.tau, r.fit_v_inf = True, 10., float("nan")
    monkeypatch.setattr(client, "communicate", lambda command: r)
    assert not client.query().success


def finish_measurement(client):
    deadline = time.monotonic() + 15
    while client.is_measuring:
        assert time.monotonic() < deadline
        time.sleep(.005)
    return client.query()


@pytest.mark.parametrize("mode", ["independent_cycle", "threshold_accumulation"])
@pytest.mark.parametrize("hz,n,tau,plateau", [
    (.125, 1, 4., .146484), (.1, 4, 8., .146484),
    (.125, 32, .5, .06), (.1, 64, .5, .06),
])
def test_weak_instant_measure_dump_replay_and_motion(client, tmp_path, mode, hz, n, tau, plateau):
    for key, value in (("mock_phase_offset", 0), ("mock_noise", 0), ("mock_tau", tau * 1e6),
                       ("mock_v0", .02), ("mock_v_inf", plateau)):
        client.set_sampler_value(key, value)
    args = (n, hz, False, .1, 100, 10, mode)
    client.measure(*args, extra_seconds=30)
    direct = finish_measurement(client)
    assert direct.success, direct.message
    assert direct.v_inf < .1 and direct.instant_ai_complete_waveforms == n
    assert direct.wave[0] == pytest.approx(.02, abs=1e-6)
    assert direct.fit_cycles == n and direct.extra_cycles == 0
    assert direct.tau == pytest.approx(tau * 1e6, rel=.01)
    assert direct.fit_v_inf == pytest.approx(plateau, abs=.001)
    path = str(tmp_path / "weak.txt")
    client.dump(path, *args, extra_seconds=0)
    saved = finish_measurement(client)
    assert saved.success and saved.tau == pytest.approx(direct.tau)
    client.process(path, mode, motion_risk=True)
    protected = client.query()
    assert not protected.success and protected.message == "voltage_not_enough"
    assert protected.v_inf == pytest.approx(direct.v_inf, abs=.000001)
    client.process(path, mode)
    replayed = client.query()
    assert replayed.success and replayed.fit_cycles == n
    assert replayed.tau == pytest.approx(direct.tau, rel=1e-5)
    assert replayed.fit_v_inf == pytest.approx(direct.fit_v_inf, abs=.00001)


@pytest.mark.parametrize("n", [2, 64])
def test_weak_noisy_slow_rise_can_recross_upper_threshold(client, n):
    # At 0.1 Hz the second noisy cycle crosses 30.55 mV then dips
    # to 28.9 and 30.5 mV before rising through 33 mV. It is not over.
    for key, value in (("mock_phase_offset", 0), ("mock_noise", .00433),
                       ("mock_tau", 8e6), ("mock_v0", .02), ("mock_v_inf", .146484)):
        client.set_sampler_value(key, value)
    client.measure(n, .1, False, .1, 100, 10, "independent_cycle", extra_seconds=30)
    r = finish_measurement(client)
    assert len(r.wave) >= 35
    assert r.success and r.fit_cycles >= n, r.message
    assert r.tau == pytest.approx(8e6, rel=.15)
    assert r.fit_v_inf == pytest.approx(.146484, abs=.015)


@pytest.mark.parametrize("mode", ["independent_cycle", "threshold_accumulation"])
def test_weak_buffered_noisy_slow_rise_uses_low_baseline(client, mode):
    for key, value in (("mock_phase_offset", .75), ("mock_noise", .00433),
                       ("mock_tau", 50000), ("mock_v0", .01), ("mock_v_inf", .06)):
        client.set_sampler_value(key, value)
    for n in (1, 2, 4):
        client.measure(n, 5, False, .1, 100, 10, mode, extra_seconds=0)
        r = finish_measurement(client)
        assert r.success, r.message
        assert r.tau == pytest.approx(50000, rel=.01)
        assert r.fit_v_inf == pytest.approx(.06, abs=.001)


@pytest.mark.parametrize("mode", ["independent_cycle", "threshold_accumulation"])
def test_weak_buffered_charge_and_unchanged_motion(client, mode):
    for key, value in (("mock_phase_offset", .75), ("mock_noise", 0),
                       ("mock_tau", 50000), ("mock_v0", .03), ("mock_v_inf", .06)):
        client.set_sampler_value(key, value)
    args = (1, 5, False, .1, 100, 10, mode)
    client.measure(*args, extra_seconds=0)
    r = finish_measurement(client)
    assert r.success and r.acquisition_mode == "buffered_ai", r.message
    assert r.tau == pytest.approx(50000, rel=.01)
    assert r.fit_v_inf == pytest.approx(.06, abs=.001)
    client.measure(*args, motion_risk=True)
    protected = finish_measurement(client)
    assert not protected.success and protected.message == "voltage_not_enough"


@pytest.mark.parametrize("kind", ["charge", "noise", "drift", "spike", "square", "ramp", "sine", "partial"])
@pytest.mark.parametrize("scale", [1., 3.])
def test_weak_signal_quality_is_not_a_peak_cutoff(client, tmp_path, kind, scale):
    path = instant_file(tmp_path / "quality.txt", .5)
    rows = path.read_text(encoding="ascii").splitlines()
    rng = random.Random(123)
    for i in range(201):
        j = (i - 25) % 100
        signal = 0.
        if kind == "spike":
            signal = .07 if j == 0 else 0.
        elif kind == "drift":
            signal = i * .0003
        elif kind == "sine":
            signal = .025 * math.sin(2 * math.pi * j / 100)
        elif j < 50:
            if kind in ("charge", "partial"):
                signal = .06 - .04 * math.exp(-j / 5.)
            elif kind == "square":
                signal = .06
            elif kind == "ramp":
                signal = .02 + .0008 * j
        row = rows[i + 8].split(",")
        row[2] = str(-.31 + scale * (signal + rng.uniform(-.0005, .0005)))
        rows[i + 8] = ",".join(row)
    if kind == "partial":
        rows = rows[:108]
    path.write_text("\n".join(rows) + "\n", encoding="ascii")
    client.communicate("to_config 1 0.1 False 0.1 100 10 independent_cycle adaptive 0")
    client.process(str(path), "independent_cycle")
    r = client.query()
    if kind == "charge":
        assert r.success, r.message
        assert r.tau == pytest.approx(500000, rel=.05)
        assert r.fit_v_inf == pytest.approx(.06 * scale, abs=.001)
    else:
        assert not r.success and not r.estimate and r.tau == 0
        if kind == "ramp":
            assert r.needs_longer_window and r.wave


@pytest.mark.parametrize("options", ["", " adaptive 0"])
def test_weak_delayed_step_with_small_plateau_error(client, tmp_path, options):
    path = instant_file(tmp_path / "weak_step.txt", 0)
    lines = path.read_text().splitlines()
    for i in range(201):
        phase = (i - 25) % 100
        if phase < 50:
            row = lines[8 + i].split(",")
            row[2] = str(.02 if phase < 2 else .0598 if phase == 2 else .06)
            lines[8 + i] = ",".join(row)
    path.write_text("\n".join(lines) + "\n")
    client.communicate("to_config 1 0.1 False 0.1 100 10 independent_cycle" + options)
    client.process(str(path), "independent_cycle")
    r = client.query()
    assert not r.success and r.wave and not r.estimate


@pytest.mark.parametrize("mode", ["threshold_accumulation", "independent_cycle"])
@pytest.mark.parametrize("spike", [-.02, .5])
def test_weak_buffered_baseline_ignores_isolated_extreme(client, tmp_path, mode, spike):
    data = [0.] * 400000
    for start in (50000, 250000):
        for j in range(100000):
            data[start + j] = .146484 - .026484 * math.exp(-j / 50000.)
    data[20000] = spike
    path = tmp_path / "buffered_spike.txt"
    path.write_text(",".join(map(str, data)), encoding="ascii")
    client.communicate("to_config 1 5 False 0.1 100 10 " + mode + " adaptive 0")
    client.process(str(path), mode)
    r = client.query()
    assert r.success, r.message
    assert r.tau == pytest.approx(50000, rel=.01)
    assert r.fit_v_inf == pytest.approx(.146484, abs=.001)


@pytest.mark.parametrize("spike", [-.02, .5])
@pytest.mark.parametrize("position", [10, 20])
def test_weak_instant_baseline_ignores_isolated_extreme(client, tmp_path, spike, position):
    path = instant_file(tmp_path / "instant_spike.txt", .5)
    rows = path.read_text().splitlines()
    row = rows[8 + position].split(",")
    row[2] = str(spike)
    rows[8 + position] = ",".join(row)
    path.write_text("\n".join(rows) + "\n")
    r = replay(client, path)
    assert r.success and r.tau == pytest.approx(500000, rel=.01)
    assert r.fit_v_inf == pytest.approx(.146484, abs=.001)


def test_weak_old_command_still_uses_real_timestamps(client, tmp_path):
    path = instant_file(tmp_path / "old.txt", .5, shift=.037)
    lines = path.read_text(encoding="ascii").splitlines()
    for i in range(8, len(lines)):
        fields = lines[i].split(",")
        fields[2] = str(float(fields[2]) * .4)
        lines[i] = ",".join(fields)
    path.write_text("\n".join(lines) + "\n", encoding="ascii")
    result = replay(client, path)
    assert result.success and result.time_line[1] == pytest.approx(137000)
    assert result.tau == pytest.approx(500000, rel=.001)
    assert result.fit_v_inf == pytest.approx(.0585936, abs=.00001)


@pytest.mark.parametrize("case", ["delayed_step", "duplicate", "dip", "slow_fall", "slow_start"])
def test_real_samples_not_transitions(client, tmp_path, case):
    path = instant_file(tmp_path / "steps.txt", .5)
    rows = path.read_text().splitlines()
    for i in range(201):
        j = (i - 25) % 100
        fields = rows[8 + i].split(",")
        if case == "delayed_step" and j < 50:
            fields[2] = "0.12" if j < 2 else "0.146484"
        if case == "slow_start" and j < 50:
            fields[2] = str(.146484 * (1 - math.exp(-j / 5.)))
        if case == "dip" and j == 8:
            fields[2] = "0.0"
        if case == "slow_fall" and 50 <= j <= 52:
            fields[2] = str(.146484 - (j - 49) * .04)
        rows[8 + i] = ",".join(fields)
    if case == "duplicate":
        rows.insert(8 + 35, rows[8 + 35])
    path.write_text("\n".join(rows) + "\n", encoding="ascii")
    r = replay(client, path)
    if case == "delayed_step":
        assert not r.success and r.wave
    else:
        assert r.success and r.tau == pytest.approx(500000, rel=.001)
        assert r.b == pytest.approx(.146484, abs=.0001)
        assert len(r.wave) >= 45 and all(a < b for a, b in zip(r.time_line, r.time_line[1:]))
