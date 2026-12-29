import time

import pytest

from test_low_frequency import client, instant_file


def finish(client):
    deadline = time.monotonic() + 15
    while client.is_measuring:
        assert time.monotonic() < deadline
        time.sleep(.01)
    return client.query()


def test_adaptive_protocol(client):
    assert client.supports_adaptive_fit
    client.communicate = lambda command: command
    assert client.measure(1, .5, extra_seconds=0) == (
        "to_measure 1 0.5 False 0 100 10 threshold_accumulation adaptive 0")
    from pathlib import Path
    assert client.dump(Path("wave.txt"), 1, .5) == "to_dump wave.txt 1 0.5 False"
    for value in (-1, 1.5, True, 3601):
        with pytest.raises(ValueError):
            client.measure(1, .5, extra_seconds=value)
    with pytest.raises(ValueError):
        client.dump("a", 1, .5, motion_risk=True, extra_seconds=10)


@pytest.mark.parametrize("tau", [0, .5])
def test_profiled_window(client, tmp_path, tau):
    path = instant_file(tmp_path / "replay.txt", tau, shift=.031)
    client.communicate("to_config 1 0.1 False 0.1 100 10 independent_cycle adaptive 0")
    client.process(str(path), "independent_cycle")
    r = client.query()
    if tau:
        assert r.success and r.fit_quality == "ok"
        assert r.tau == pytest.approx(500000, rel=.001)
        assert r.fit_start_us == 0 and r.fit_end_us > 4800000
        assert r.fit_v_inf_low <= .146484 <= r.fit_v_inf_high
        assert r.tau_low <= 500000 <= r.tau_high
        client.process(str(tmp_path / "absent.txt"), "independent_cycle")
        failed = client.query()
        assert not failed.success and not failed.wave and failed.fit_quality == "invalid"
        assert failed.fit_cycles == 0 and not failed.estimate
    else:
        assert not r.success and r.fit_quality == "invalid"
        assert not r.estimate and r.wave


@pytest.mark.parametrize("budget,extra", [(0, 0), (9, 0), (10, 1)])
def test_extra_instant_budget_and_replay(client, tmp_path, budget, extra):
    path = str(tmp_path / "extra.txt")
    client.set_sampler_value("mock_tau", 500000)
    client.set_sampler_value("mock_noise", .03)
    client.set_sampler_value("mock_phase_offset", .23)
    client.dump(path, 1, .1, False, .1, 100, 10, "independent_cycle", extra_seconds=budget)
    r = finish(client)
    assert r.success and r.fit_quality == "limited"
    assert r.extra_cycles == extra and r.extra_seconds_used == extra * 10
    assert r.fit_cycles == 1 + extra and r.v_inf_uncertainty > .003
    assert r.tau == pytest.approx(500000, rel=.05)
    client.measure(1, .1, False, .1)
    finish(client)
    client.process(path, "independent_cycle")
    replay = client.query()
    assert replay.fit_quality == r.fit_quality and replay.fit_cycles == r.fit_cycles
    assert replay.tau == pytest.approx(r.tau, rel=1e-5)
    assert replay.fit_v_inf == pytest.approx(r.fit_v_inf, abs=.00001)
    for key in ('stop_reason', 'fit_start_us', 'fit_end_us', 'tau_low', 'tau_high',
                'fit_v_inf_low', 'fit_v_inf_high', 'tau_uncertainty', 'v_inf_uncertainty'):
        assert getattr(r, key) == getattr(replay, key)
    assert replay.instant_ai_planned_duration_seconds == r.instant_ai_planned_duration_seconds


@pytest.mark.parametrize("mode", ["independent_cycle", "threshold_accumulation"])
def test_buffered_supplement_is_a_separate_batch(client, tmp_path, mode):
    client.set_sampler_value("mock_tau", 500000)
    client.set_sampler_value("mock_noise", .25)
    client.set_sampler_value("mock_phase_offset", .75)
    path = str(tmp_path / "buffered.txt")
    client.dump(path, 1, 2, waveform_processing_mode=mode, extra_seconds=1)
    r = finish(client)
    assert r.success, r.message
    assert r.extra_seconds_used == 1 and r.fit_cycles == 2 and r.extra_cycles == 1
    assert r.tau == pytest.approx(500000, rel=.05)
    client.process(path, mode)
    replay = client.query()
    assert replay.success and r.tau == replay.tau and replay.fit_cycles == 2
    assert replay.extra_seconds_used == 1 and replay.extra_cycles == 1


def test_accurate_fit_needs_no_extra_cycles(client):
    client.set_sampler_value("mock_tau", 500000)
    client.set_sampler_value("mock_noise", 0)
    client.measure(1, .1, False, .1, 100, 10, "independent_cycle", extra_seconds=100)
    r = finish(client)
    assert r.success and r.fit_quality == "ok"
    assert r.extra_cycles == 0 and r.stop_reason == "precision"
    assert r.tau == pytest.approx(500000, rel=.001)


@pytest.mark.parametrize("outlier", [False, True])
def test_almost_discrete_step_cannot_create_tau(client, tmp_path, outlier):
    path = instant_file(tmp_path / "step.txt", 0)
    lines = path.read_text().splitlines()
    for index in range(201):
        phase = (index - 25) % 100
        if phase < 50:
            row = lines[8 + index].split(',')
            row[2] = str(.2 + 1e-6 * phase if phase < 2 else .3)
            if outlier and phase == 31:
                row[2] = '.32'
            lines[8 + index] = ','.join(row)
    path.write_text('\n'.join(lines) + '\n')
    client.communicate("to_config 1 0.1 False 0.1 100 10 independent_cycle adaptive 0")
    client.process(str(path), "independent_cycle")
    r = client.query()
    assert not r.success and r.fit_quality == "invalid" and not r.needs_longer_window


def test_resolved_fast_curve_has_intermediate_points(client, tmp_path):
    path = instant_file(tmp_path / "fast.txt", .04)
    client.communicate("to_config 1 0.1 False 0.1 100 10 independent_cycle adaptive 0")
    client.process(str(path), "independent_cycle")
    r = client.query()
    assert r.success and r.tau == pytest.approx(40000, rel=.001)


def test_unresolvable_step_does_not_spend_all_cycles(client):
    client.set_sampler_value("mock_tau", 100)
    client.set_sampler_value("mock_noise", 0)
    client.measure(1, .1, False, .1, 100, 10, "independent_cycle", extra_seconds=100)
    r = finish(client)
    assert not r.success and r.extra_cycles == 0 and r.stop_reason == "no_transition"


def test_threshold_uses_the_supplement_and_not_a_spare_initial_charge(client, tmp_path):
    import math
    period = 200000
    high = ','.join('%.9f' % (.2 - .05 * math.exp(-i / 50000.)) for i in range(period // 2))
    high2 = ','.join('%.9f' % (.24 - .05 * math.exp(-i / 50000.)) for i in range(period // 2))
    batches = ['0,' * 50000 + y + ',0' * 50000 for y in (high, high, high2, high2)]
    path = tmp_path / "supplement.txt"
    path.write_text('#HALF_SAMPLE_ADAPTIVE_V1\nbuffered 1 5 threshold_accumulation 1 0.4 budget\n' +
                    ','.join(batches))
    client.process(str(path))
    r = client.query()
    assert r.success and r.fit_v_inf == pytest.approx(.22, abs=.0001)
    path.write_text('#HALF_SAMPLE_ADAPTIVE_V1\nbuffered 1 5 threshold_accumulation 1 0.4 extra_rejected\n' +
                    ','.join(batches[:2]) + ',0' * (period * 2))
    client.process(str(path))
    kept = client.query()
    assert kept.success and kept.fit_cycles == 1 and kept.fit_v_inf == pytest.approx(.2, abs=.0001)
    assert kept.extra_seconds_used == .4 and kept.extra_cycles == 1 and kept.stop_reason == "extra_rejected"
