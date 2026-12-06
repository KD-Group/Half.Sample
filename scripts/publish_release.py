"""Publish verified packages from an AppVeyor tag job and check the public Cargo consumer."""
import json
import os
import subprocess
import sys
import time
from urllib.error import HTTPError
from urllib.parse import urlencode
from urllib.request import Request, urlopen

from scripts import check_packages as packages


def api(url, token=None, data=None, media_type="application/json", optional=False):
    headers = {"User-Agent": "Half.Sample release CI", "Accept": "application/json"}
    if token:
        headers["Authorization"] = "Bearer " + token
    if data is not None:
        headers["Content-Type"] = media_type
    request = Request(url, headers=headers, data=data)
    try:
        with urlopen(request, timeout=60) as response:
            return json.load(response)
    except HTTPError as error:
        if optional and error.code == 404:
            return None
        raise


def missing_files(files, remote):
    missing = []
    for path in files:
        if path.name not in remote:
            missing.append(path)
        elif packages.sha256(path) != remote[path.name]:
            raise ValueError("Remote checksum differs for {}; inspect the partial release".format(path.name))
        else:
            print("Confirmed identical published file: {}".format(path.name))
    return missing


def pypi_files(version):
    release = api("https://pypi.org/pypi/half-sample/{}/json".format(version), optional=True)
    if release is None:
        return {}
    return {item["filename"]: item["digests"]["sha256"] for item in release["urls"]}


def crate_files(version):
    release = api("https://crates.io/api/v1/crates/half-sample/{}".format(version), optional=True)
    if release is None:
        return {}
    return {packages.crate_path(version).name: release["version"]["checksum"]}


def github_files(release):
    if release is None:
        return {}
    # An unknown/null digest remains a conflict, never a reason to overwrite a release asset.
    return {a["name"]: (a.get("digest") or "").partition("sha256:")[2] for a in release["assets"]}


def wait_for_files(files, read_remote):
    for attempt in range(12):
        if not missing_files(files, read_remote()):
            return
        if attempt < 11:
            time.sleep(10)
    raise RuntimeError("Published files did not appear: {}".format(", ".join(p.name for p in files)))


def deploy(env):
    if (env.get("APPVEYOR", "").lower() != "true" or env.get("APPVEYOR_REPO_TAG") != "true"
            or env.get("APPVEYOR_PULL_REQUEST_NUMBER")):
        print("Skipping deployment outside an AppVeyor tag job")
        return
    tag = env["APPVEYOR_REPO_TAG_NAME"]
    version = packages.release_version(tag)
    packages.inspect(version)
    token = env["GITHUB_TOKEN"]
    pypi_token = env["PYPIPASSWORD"]
    if not all([token, pypi_token, env.get("CARGO_REGISTRY_TOKEN")]):
        raise RuntimeError("Configure GITHUB_TOKEN, PYPIPASSWORD and CARGO_REGISTRY_TOKEN in AppVeyor")
    releases = "https://api.github.com/repos/{}/releases".format(env["APPVEYOR_REPO_NAME"])
    by_tag = releases + "/tags/" + tag
    release = api(by_tag, token, optional=True)
    assets = packages.runtime_assets(version)
    distributions = packages.python_packages(version)
    crate = [packages.crate_path(version)]

    # Detect immutable conflicts on every channel before publishing any missing file.
    missing_assets = missing_files(assets, github_files(release))
    missing_python = missing_files(distributions, pypi_files(version))
    missing_crate = missing_files(crate, crate_files(version))

    if release is None:
        release = api(releases, token, data=json.dumps({"tag_name": tag, "name": tag}).encode())
    for asset in missing_assets:
        query = urlencode({"name": asset.name})
        upload = release["upload_url"].split("{")[0] + "?" + query
        api(upload, token, asset.read_bytes(), media_type="application/octet-stream")
    wait_for_files(assets, lambda: github_files(api(by_tag, token)))

    if missing_python:
        twine_env = dict(env, TWINE_USERNAME="__token__", TWINE_PASSWORD=pypi_token)
        subprocess.check_call([sys.executable, "-m", "twine", "upload", "--non-interactive",
                               "--repository-url", "https://upload.pypi.org/legacy/"] + list(map(str, missing_python)),
                              env=twine_env)
    wait_for_files(distributions, lambda: pypi_files(version))

    if missing_crate:
        subprocess.check_call(["cargo", "publish", "--locked", "--allow-dirty", "--registry", "crates-io"],
                              cwd=packages.RUST)
    wait_for_files(crate, lambda: crate_files(version))
    packages.rust_smoke(version, registry=True)


if __name__ == "__main__":
    deploy(os.environ)
