import os
import math
import shutil
import sys
import threading
from pathlib import Path

from . import Process
from . import Result
from .protocol import parse_assignments, ProtocolError


_SOURCE_ROOT = Path(os.path.realpath(os.path.abspath(__file__))).parent.parent
_SOURCE_BUILD_LOCK = threading.Lock()


def _existing_file(*parts):
    try:
        candidate = Path(parts[0]).joinpath(*parts[1:])
    except (TypeError, ValueError):
        return None
    try:
        if candidate.is_file():
            return str(candidate.resolve())
    except OSError:
        return None
    return None


def _is_source_checkout():
    return all((
        _existing_file(_SOURCE_ROOT, 'SConstruct'),
        _existing_file(_SOURCE_ROOT, 'setup.py'),
        _existing_file(_SOURCE_ROOT, 'sample', 'sample.py'),
    ))


class Sampler:
    @property
    def supports_adaptive_fit(self):
        return getattr(self.communicate("is_measuring"), "supports_adaptive_fit", False) is True

    @property
    def supports_motion_risk(self):
        # The working directory can override the bundled executable.
        return getattr(self.communicate("is_measuring"), "supports_motion_risk", False) is True

    @property
    def execution_path(self) -> str:
        # keep the historical current-working-directory override first
        execution_path = _existing_file('sample.exe')
        if execution_path:
            return execution_path

        # try to use (or build) cpp_build/sample.exe in a source checkout
        if _is_source_checkout():
            execution_path = _existing_file(_SOURCE_ROOT, 'cpp_build', 'sample.exe')
            if execution_path:
                return execution_path
            with _SOURCE_BUILD_LOCK:
                execution_path = _existing_file(_SOURCE_ROOT, 'cpp_build', 'sample.exe')
                if not execution_path:
                    if os.system('cd {} && scons'.format(_SOURCE_ROOT)) != 0:
                        raise self.Error("Compile C++ Driver Error")
                    execution_path = _existing_file(_SOURCE_ROOT, 'cpp_build', 'sample.exe')
            if execution_path:
                return execution_path

        # Installed releases keep the matching runtime inside the Python package.
        execution_path = _existing_file(_SOURCE_ROOT, 'sample', 'sample.exe')
        if execution_path:
            return execution_path

        # try the Python/frozen executable directory
        try:
            executable_directory = Path(sys.executable).parent
        except (TypeError, ValueError):
            executable_directory = None
        execution_path = _existing_file(executable_directory, 'sample.exe')
        if execution_path:
            return execution_path

        # try the environment root used by venv/uv data-file installs
        execution_path = _existing_file(sys.prefix, 'sample.exe')
        if execution_path:
            return execution_path

        # try to find sample.exe in system path when release
        try:
            path_driver = shutil.which("sample.exe")
        except (OSError, ValueError):
            path_driver = None
        execution_path = _existing_file(path_driver)
        if execution_path:
            return execution_path

        raise self.Error('Sample Driver Not Found')

    @property
    def p(self) -> Process:
        p = getattr(self, 'p_', None)
        if p is not None:
            return p

        p = Process(self.execution_path)
        setattr(self, 'p_', p)
        return p

    def communicate(self, command: str, executor: Process = None) -> Result:
        result = Result()
        try:
            executor = executor or self.p
            executor.write_line(command)
            lines = executor.read_until('EOF')
            if lines:
                known_types = {
                    field: type(value) for field, value in result.__dict__.items() if not field.startswith("_")
                }
                assignments = parse_assignments(lines, known_types=known_types)
                for name in ("wave", "wave_time_us"):
                    for value in assignments.get(name, []):
                        if type(value) is not float:
                            raise ProtocolError("unexpected field type", lines, field_name=name)
                for field, value in assignments.items():
                    setattr(result, field, value)
                result._v_inf_reported = "v_inf" in assignments
        except ProtocolError as error:
            raise self.Error(str(error))
        except Exception as e:
            result.error = True
            result.message = str(e)
            raise self.Error("{}: {}".format(result.message, result.chinese_message))

        if result.error:
            raise self.Error("{}: {}".format(result.message, result.chinese_message))

        return result

    @property
    def is_measuring(self) -> bool:
        return self.communicate('is_measuring').measuring

    def measure(self, number_of_waveforms: int, emitting_frequency: float, auto_mode: bool = False,
                instant_ai_frequency_threshold: float = 0.0,
                instant_ai_target_points_per_waveform: int = 100,
                instant_ai_max_reliable_polling_hz: float = 10.0,
                waveform_processing_mode: str = "threshold_accumulation", motion_risk: bool = False,
                extra_seconds=None) -> Result:
        command = "to_measure {} {:.12g} {}".format(number_of_waveforms, emitting_frequency, auto_mode)
        if (extra_seconds is not None or motion_risk or instant_ai_frequency_threshold != 0.0 or
                instant_ai_target_points_per_waveform != 100 or
                instant_ai_max_reliable_polling_hz != 10.0 or waveform_processing_mode != "threshold_accumulation"):
            command += " {:.12g} {} {:.12g}".format(
                instant_ai_frequency_threshold, instant_ai_target_points_per_waveform,
                instant_ai_max_reliable_polling_hz)
            if extra_seconds is not None or motion_risk or waveform_processing_mode != "threshold_accumulation":
                command += " {}".format(waveform_processing_mode)
            if motion_risk:
                command += " motion_risk"
            if extra_seconds is not None:
                if motion_risk or auto_mode or type(extra_seconds) is not int or not 0 <= extra_seconds <= 3600:
                    raise ValueError("adaptive requires fixed sampling and a budget of 0..3600 seconds")
                command += " adaptive {}".format(extra_seconds)
        return self.communicate(command)

    def dump(self, filename: str, number_of_waveforms: int, emitting_frequency: float,
             auto_mode: bool = False, instant_ai_frequency_threshold: float = 0.0,
             instant_ai_target_points_per_waveform: int = 100,
             instant_ai_max_reliable_polling_hz: float = 10.0,
             waveform_processing_mode: str = "threshold_accumulation", motion_risk: bool = False,
             extra_seconds=None) -> Result:
        command = "to_dump {} {} {:.12g} {}".format(filename, number_of_waveforms, emitting_frequency, auto_mode)
        if (extra_seconds is not None or motion_risk or instant_ai_frequency_threshold != 0.0 or
                instant_ai_target_points_per_waveform != 100 or
                instant_ai_max_reliable_polling_hz != 10.0 or waveform_processing_mode != "threshold_accumulation"):
            command += " {:.12g} {} {:.12g}".format(
                instant_ai_frequency_threshold, instant_ai_target_points_per_waveform,
                instant_ai_max_reliable_polling_hz)
            if extra_seconds is not None or motion_risk or waveform_processing_mode != "threshold_accumulation":
                command += " {}".format(waveform_processing_mode)
            if motion_risk:
                command += " motion_risk"
            if extra_seconds is not None:
                if motion_risk or auto_mode or type(extra_seconds) is not int or not 0 <= extra_seconds <= 3600:
                    raise ValueError("adaptive requires fixed sampling and a budget of 0..3600 seconds")
                command += " adaptive {}".format(extra_seconds)
        return self.communicate(command)

    def process(self, filename: str, waveform_processing_mode: str = None, motion_risk: bool = False) -> Result:
        command = "to_process {}".format(filename)
        if waveform_processing_mode is not None or motion_risk:
            command += " {}".format(waveform_processing_mode or "threshold_accumulation")
        if motion_risk:
            command += " motion_risk"
        return self.communicate(command)

    def sampling_progress(self) -> Result:
        return self.communicate("to_sampling_progress")

    def cancel_sampling(self) -> Result:
        return self.communicate("to_cancel_sampling")

    def set_sampler(self, sampler_name: str) -> Result:
        return self.communicate("set_sampler {}".format(sampler_name))

    def get_sampler(self) -> Result:
        return self.communicate("get_sampler")

    def set_sampler_value(self, key: str, value: float) -> Result:
        return self.communicate("set_sampler_value {} {}".format(key, value))

    def get_sampler_value(self, key: str) -> Result:
        return self.communicate("get_sampler_value {}".format(key))

    def query(self) -> Result:
        result = self.communicate("to_query")
        if result.success or result.wave_time_us:
            invalid_field = self._first_non_finite_field(result)
            if invalid_field:
                result.success = False
                result.message = "sampling_result_not_finite"
                result.error_category = "state"
                result.retryable = True
                result.invalid_field = invalid_field
                result.wave = []
                result.wave_time_us = []
                result.time_line = []
                result.estimate = []
                result.v0 = 0.0
                result.v_inf = 0.0
                result.v_inf_valid = False
                return result
        result.process()
        if not result.success and result.message == "success":
            result.message = "error_undefined"
        return result

    @staticmethod
    def _first_non_finite_field(result: Result):
        if hasattr(result, "fit_v_inf"):
            v = result.fit_v_inf
            if type(v) is not float or not math.isfinite(v) or v <= 0:
                return "fit_v_inf"
        times = result.wave_time_us
        if times and (len(times) != len(result.wave) or times[0] != 0 or
                      any(not math.isfinite(b) or b <= a for a, b in zip(times, times[1:]))):
            return "wave_time_us"
        for field in ("maximum", "minimum", "sampling_interval", "wave_interval", "tau", "w", "b", "loss",
                      "v_inf", "cycle_maximum", "cycle_minimum", "cycle_vmax", "cycle_vmin", "cycle_vpp",
                      "cycle_vtop", "cycle_vbase"):
            if not math.isfinite(getattr(result, field)):
                return field
        for index, value in enumerate(result.wave):
            if not math.isfinite(value):
                return "wave[{}]".format(index)
        return ""

    class Error(RuntimeError):
        pass


sampler = Sampler()
