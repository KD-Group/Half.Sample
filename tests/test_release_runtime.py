"""Exercise packaging in a disposable checkout, independently of the native compiler."""
import hashlib
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tarfile
import zipfile

ROOT = Path(__file__).resolve().parents[1]


def pe_image(machine):
    image = bytearray(512)
    image[:2] = b'MZ'
    struct.pack_into('<I', image, 60, 128)
    struct.pack_into('<4sHHIIIHHH', image, 128, b'PE\0\0', machine, 1, 0, 0, 0, 240, 2, 0x20b)
    return bytes(image)


def prepare_checkout(root, machine):
    for name in ('setup.py', 'pyproject.toml', 'scripts/prepare_runtime.py'):
        (root / name).parent.mkdir(exist_ok=True)
        shutil.copyfile(str(ROOT / name), str(root / name))
    shutil.copytree(str(ROOT / 'sample'), str(root / 'sample'), ignore=shutil.ignore_patterns('*.exe', '__pycache__'))
    (root / 'cpp_build').mkdir()
    binary = pe_image(machine)
    (root / 'cpp_build' / 'sample.exe').write_bytes(binary)
    return binary


def run(root, *args):
    env = dict(os.environ, SOURCE_DATE_EPOCH='1609459200')
    return subprocess.run([sys.executable] + list(args), cwd=str(root), env=env,
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT, universal_newlines=True)


def test_runtime_packages_share_x64_executable(tmp_path):
    binary = prepare_checkout(tmp_path, 0x8664)
    prepared = run(tmp_path, 'scripts/prepare_runtime.py')
    assert prepared.returncode == 0, prepared.stdout
    assert (tmp_path / 'rust/runtime/windows-x86_64/sample.exe').read_bytes() == binary
    attachment, = (tmp_path / 'artifacts').glob('*-windows-x86_64.zip')
    with zipfile.ZipFile(str(attachment)) as archive:
        assert archive.read('sample.exe') == binary
    checksums = Path(str(attachment) + '.sha256').read_text().splitlines()
    assert hashlib.sha256(binary).hexdigest() + '  sample.exe' in checksums
    assert hashlib.sha256(attachment.read_bytes()).hexdigest() + '  ' + attachment.name in checksums

    built = run(tmp_path, 'setup.py', 'sdist', '--formats=gztar', 'bdist_wheel')
    assert built.returncode == 0, built.stdout
    wheel, = (tmp_path / 'dist').glob('*-py3-none-win_amd64.whl')
    with zipfile.ZipFile(str(wheel)) as archive:
        assert archive.read('sample/sample.exe') == binary
        metadata, = (name for name in archive.namelist() if name.endswith('.dist-info/WHEEL'))
        assert b'Root-Is-Purelib: false' in archive.read(metadata)
    sdist, = (tmp_path / 'dist').glob('*.tar.gz')
    with tarfile.open(str(sdist)) as archive:
        member, = (member for member in archive if member.name.endswith('/sample/sample.exe'))
        assert archive.extractfile(member).read() == binary
        assert member.mtime == 1609459200


def test_prepare_rejects_x86_without_staging(tmp_path):
    prepare_checkout(tmp_path, 0x14c)
    prepared = run(tmp_path, 'scripts/prepare_runtime.py')
    assert prepared.returncode != 0
    assert 'x64' in prepared.stdout
    assert not (tmp_path / 'sample/sample.exe').exists()


def test_distribution_requires_prepared_native_runtime(tmp_path):
    prepare_checkout(tmp_path, 0x8664)
    built = run(tmp_path, 'setup.py', 'bdist_wheel')
    assert built.returncode != 0
    assert 'prepare_runtime.py' in built.stdout
