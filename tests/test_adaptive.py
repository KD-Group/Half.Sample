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
