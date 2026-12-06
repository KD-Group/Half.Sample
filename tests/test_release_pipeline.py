import hashlib
from urllib.error import HTTPError

import pytest

from scripts import check_packages, publish_release


def test_release_version_requires_matching_package_versions_and_v_tag():
    assert check_packages.check_versions("0.1.28", "0.1.28", None) == "0.1.28"
    assert check_packages.check_versions("0.1.28", "0.1.28", "v0.1.28") == "0.1.28"
    for rust, tag in (("0.1.27", None), ("0.1.28", "v0.1.27"), ("0.1.28", "0.1.28"), ("0.1.28", "")):
        with pytest.raises(ValueError):
            check_packages.check_versions("0.1.28", rust, tag)


def test_deployment_ignores_non_tag_and_pr_before_accessing_files_or_credentials():
    for env in ({}, {"APPVEYOR_REPO_TAG": "false"}, {"APPVEYOR": "True", "APPVEYOR_REPO_TAG": "true",
                                                     "APPVEYOR_PULL_REQUEST_NUMBER": "12"}):
        assert publish_release.deploy(env) is None


def test_partial_release_only_uploads_missing_bytes_and_rejects_mismatches(tmp_path):
    first, second = (tmp_path / "first", tmp_path / "second")
    first.write_bytes(b"original")
    second.write_bytes(b"second")
    remote = {"first": hashlib.sha256(b"original").hexdigest()}
    assert publish_release.missing_files([first, second], remote) == [second]
    first.write_bytes(b"changed")
    with pytest.raises(ValueError, match="first"):
        publish_release.missing_files([second, first], remote)


def test_partial_deployment_uploads_only_missing_sdist_then_runs_registry_consumer(tmp_path, monkeypatch):
    files = [tmp_path / name for name in ("runtime.zip", "runtime.sha256", "pkg.whl", "pkg.tar.gz", "pkg.crate")]
    for file in files:
        file.write_bytes(file.name.encode())
    assets, python_files, crate = files[:2], files[2:4], files[4]
    digest = check_packages.sha256
    pypi = {python_files[0].name: digest(python_files[0])}
    monkeypatch.setattr(check_packages, "release_version", lambda tag: "1.0.0")
    monkeypatch.setattr(check_packages, "inspect", lambda version: None)
    monkeypatch.setattr(check_packages, "runtime_assets", lambda version: assets)
    monkeypatch.setattr(check_packages, "python_packages", lambda version: python_files)
    monkeypatch.setattr(check_packages, "crate_path", lambda version: crate)
    monkeypatch.setattr(publish_release, "pypi_files", lambda version: pypi)
    monkeypatch.setattr(publish_release, "crate_files", lambda version: {crate.name: digest(crate)})
    requests = []

    def github(url, token, optional=False):
        assert url.endswith("/releases/tags/v1.0.0")
        return {"assets": [{"name": p.name, "digest": "sha256:" + digest(p)} for p in assets]}

    def upload(command, env):
        assert command[2:4] == ["twine", "upload"]
        assert command[-1] == str(python_files[1])
        assert str(python_files[0]) not in command
        pypi[python_files[1].name] = digest(python_files[1])
        requests.append("twine")

    monkeypatch.setattr(publish_release, "api", github)
    monkeypatch.setattr(publish_release.subprocess, "check_call", upload)
    monkeypatch.setattr(check_packages, "rust_smoke", lambda version, registry: requests.append((version, registry)))
    env = dict(APPVEYOR="True", APPVEYOR_REPO_TAG="true", APPVEYOR_REPO_TAG_NAME="v1.0.0", APPVEYOR_REPO_NAME="a/b",
               GITHUB_TOKEN="test", PYPIPASSWORD="test", CARGO_REGISTRY_TOKEN="test")
    publish_release.deploy(env)
    publish_release.deploy(env)
    assert requests == ["twine", ("1.0.0", True), ("1.0.0", True)]


def test_missing_checksum_is_not_a_missing_file(tmp_path):
    asset = tmp_path / "file"
    asset.write_bytes(b"file")
    with pytest.raises(ValueError, match="file"):
        publish_release.missing_files([asset], {"file": None})


def test_only_explicit_not_found_can_mean_unpublished(monkeypatch):
    def fail(request, timeout):
        raise HTTPError(request.full_url, code, "test", {}, None)

    monkeypatch.setattr(publish_release, "urlopen", fail)
    code = 404
    assert publish_release.api("https://example.invalid/", optional=True) is None
    for code in (401, 403, 429, 500):
        with pytest.raises(HTTPError):
            publish_release.api("https://example.invalid/", optional=True)


@pytest.mark.parametrize("location", [
    "sample/sample.exe",
    "half_sample-1.2.3.data/purelib/sample/sample.exe",
])
def test_package_archive_must_contain_single_matching_executable(tmp_path, location):
    import zipfile

    archive = tmp_path / "half_sample-1.2.3-py3-none-win_amd64.whl"
    with zipfile.ZipFile(str(archive), "w") as wheel:
        wheel.writestr(location, b"release")
    expected = hashlib.sha256(b"release").hexdigest()
    check_packages.check_runtime(archive, expected)
    with pytest.raises(ValueError, match=archive.name):
        check_packages.check_runtime(archive, "wrong")
    with zipfile.ZipFile(str(archive), "a") as wheel:
        wheel.writestr("other/sample.exe", b"release")
    with pytest.raises(ValueError, match=archive.name):
        check_packages.check_runtime(archive, expected)


@pytest.mark.parametrize("location", [
    "sample/bin/sample.exe", "half_sample-1.2.3.data/scripts/sample/sample.exe",
    "other-1.2.3.data/purelib/sample/sample.exe",
])
def test_wheel_rejects_executable_outside_installed_package(tmp_path, location):
    import zipfile

    archive = tmp_path / "half_sample-1.2.3-py3-none-win_amd64.whl"
    with zipfile.ZipFile(str(archive), "w") as wheel:
        wheel.writestr(location, b"release")
    with pytest.raises(ValueError, match=archive.name):
        check_packages.check_runtime(archive, hashlib.sha256(b"release").hexdigest())
