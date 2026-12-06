"""Inspect the release payloads and run consumers in fresh directories outside the checkout."""
import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
import time
import zipfile
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
RUST = ROOT / "rust"
ARTIFACTS = ROOT / "artifacts"


def check_versions(python, rust, tag):
    if not re.fullmatch(r"[0-9]+\.[0-9]+\.[0-9]+", python) or rust != python:
        raise ValueError("Python {} and Rust {} must share one release version".format(python, rust))
    if tag is not None and tag != "v" + python:
        raise ValueError("Expected tag v{}, got {!r}".format(python, tag))
    return python


def release_version(tag):
    python = subprocess.check_output([sys.executable, "setup.py", "--version"], cwd=ROOT,
                                     universal_newlines=True).strip()
    metadata = json.loads(subprocess.check_output(
        ["cargo", "metadata", "--no-deps", "--format-version", "1", "--locked"], cwd=RUST))
    rust, = (p["version"] for p in metadata["packages"] if p["name"] == "half-sample")
    return check_versions(python, rust, tag)


def sha256(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def python_packages(version):
    dist = ROOT / "dist"
    wheel = dist / ("half_sample-{}-py3-none-win_amd64.whl".format(version))
    sdist, = [p for p in dist.glob("*.tar.gz") if p.name.replace("-", "_") == "half_sample_{}.tar.gz".format(version)]
    return [wheel, sdist]


def runtime_assets(version):
    archive = ARTIFACTS / "half-sample-{}-windows-x86_64.zip".format(version)
    return [archive, archive.with_suffix(".zip.sha256")]


def crate_path(version):
    # Keep the tested archive independent of Cargo's repackaging during dry-run/publish.
    return ARTIFACTS / "half-sample-{}.crate".format(version)


def wheel_runtime_member(wheel, archive):
    # pip installs both layouts next to sample/__init__.py on Windows.
    dist_version = "-".join(wheel.name.split("-")[:2])
    valid = {"sample/sample.exe", dist_version + ".data/purelib/sample/sample.exe"}
    entries = [name for name in archive.namelist() if Path(name).name.lower() == "sample.exe"]
    if len(entries) != 1 or entries[0] not in valid:
        raise ValueError("{} must install exactly one executable at sample/sample.exe: {}".format(wheel, entries))
    return entries[0]


def check_runtime(path, expected):
    if path.suffix == ".whl":
        with zipfile.ZipFile(str(path)) as archive:
            payload = archive.read(wheel_runtime_member(path, archive))
    elif zipfile.is_zipfile(str(path)):
        with zipfile.ZipFile(str(path)) as archive:
            entries = [n for n in archive.namelist() if Path(n).name == "sample.exe"]
            payload = archive.read(entries[0]) if len(entries) == 1 else None
    else:
        with tarfile.open(str(path)) as archive:
            entries = [m for m in archive if m.isfile() and Path(m.name).name == "sample.exe"]
            payload = archive.extractfile(entries[0]).read() if len(entries) == 1 else None
    if payload is None or hashlib.sha256(payload).hexdigest() != expected:
        raise ValueError("{} must include exactly one copy of the built sample.exe".format(path))


def inspect(version):
    binary = ROOT / "cpp_build" / "sample.exe"
    digest = sha256(binary)
    archive, checksum = runtime_assets(version)
    for path in python_packages(version) + [crate_path(version), archive]:
        check_runtime(path, digest)
    records = dict(line.split(maxsplit=1)[::-1] for line in checksum.read_text(encoding="ascii").splitlines())
    if records != {archive.name: sha256(archive), binary.name: digest}:
        raise ValueError("Invalid runtime checksum manifest: {}".format(checksum))
    print("Verified sample.exe SHA-256 {} across the Python, Rust and ZIP packages".format(digest))


def python_smoke(version, interpreter, python_version):
    probe = ("import struct, sys; assert sys.version_info[:2] == {} and struct.calcsize('P') == 8, sys.version"
             .format(tuple(map(int, python_version.split(".")))))
    subprocess.check_call([interpreter, "-I", "-c", probe])
    for package in python_packages(version):
        with tempfile.TemporaryDirectory(prefix="half-sample-py-") as temp:
            venv = Path(temp) / "venv"
            subprocess.check_call([interpreter, "-I", "-m", "venv", str(venv)], cwd=temp)
            python = str(venv / "Scripts" / "python.exe")
            pip = [python, "-I", "-m", "pip", "--disable-pip-version-check"]
            if package.name.endswith(".tar.gz"):
                # Legacy venvs need a compatible wheel command to install from an sdist.
                subprocess.check_call(pip + ["install", "--upgrade", "pip", "wheel", "setuptools"], cwd=temp)
            subprocess.check_call(pip + ["install", "--no-deps", "--no-cache-dir", "--no-build-isolation",
                                         str(package)], cwd=temp)
            subprocess.check_call([python, "-I", str(ROOT / "scripts" / "smoke_installed.py")], cwd=temp, timeout=120)


def rust_smoke(version, registry=False):
    with tempfile.TemporaryDirectory(prefix="half-sample-rs-") as temp:
        sandbox = Path(temp)
        # Keep cargo new from registering the consumer in any surrounding workspace.
        (sandbox / "Cargo.toml").write_text('[workspace]\nmembers = ["consumer"]\nresolver = "3"\n', encoding="utf-8")
        packaged = sandbox / "half-sample-{}".format(version)
        with tarfile.open(str(crate_path(version))) as archive:
            archive.extractall(path=temp, filter="data")
        consumer = sandbox / "consumer"
        subprocess.check_call(["cargo", "new", "--bin", "--vcs", "none", str(consumer)], cwd=temp)
        shutil.copyfile(str(packaged / "examples" / "mock.rs"), str(consumer / "src" / "main.rs"))
        # Building this .crate already cached its locked dependencies. Exercise offline consumption.
        dependency = ["--offline", "--path", str(packaged)]
        if registry:
            dependency = ["--registry", "crates-io", "half-sample@={}".format(version)]
        for attempt in range(12 if registry else 1):
            try:
                subprocess.check_call(["cargo", "add"] + dependency, cwd=consumer)
                break
            except subprocess.CalledProcessError:
                if not registry or attempt == 11:
                    raise
                time.sleep(10)
        command = ["cargo", "run", "--locked"]
        if not registry:
            command.append("--offline")
        # A fresh user cache proves the default resolver really materializes this package's binary.
        cache = sandbox / "local-app-data"
        cache.mkdir()
        subprocess.check_call(command, cwd=consumer, env=dict(os.environ, LOCALAPPDATA=str(cache)), timeout=300)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=["version", "inspect", "python", "rust"])
    parser.add_argument("--interpreter", type=Path)
    parser.add_argument("--python-version", choices=["3.6", "3.11", "3.12"])
    args = parser.parse_args()
    tag = os.environ.get("APPVEYOR_REPO_TAG_NAME", "") if os.environ.get("APPVEYOR_REPO_TAG") == "true" else None
    version = release_version(tag)
    if args.action == "version":
        print(version)
    elif args.action == "inspect":
        inspect(version)
    elif args.action == "rust":
        rust_smoke(version)
    elif args.interpreter and args.python_version:
        python_smoke(version, str(args.interpreter), args.python_version)
    else:
        parser.error("python requires --interpreter and --python-version")


if __name__ == "__main__":
    main()
