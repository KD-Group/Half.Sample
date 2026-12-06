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

from scripts.check_packages import wheel_runtime_member

ROOT = Path(__file__).resolve().parents[1]


def pe_image(machine):
    image = bytearray(512)
    image[:2] = b'MZ'
    struct.pack_into('<I', image, 60, 128)
    struct.pack_into('<4sHHIIIHHH', image, 128, b'PE\0\0', machine, 1, 0, 0, 0, 240, 2, 0x20b)
    return bytes(image)


def prepare_checkout(root, machine):
    for name in ('setup.py', 'pyproject.toml', 'MANIFEST.in', 'scripts/prepare_runtime.py'):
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
    # 0.1.27 kept the executable as a data_file and used the pure-Python build directory.
    old_metadata = tmp_path / 'half_sample.egg-info'
    old_metadata.mkdir()
    (old_metadata / 'SOURCES.txt').write_text('setup.py\ncpp_build/sample.exe\nsample/__init__.py\n')
    old_build = tmp_path / 'build/lib/sample'
    old_build.mkdir(parents=True)
    (old_build / '__init__.py').write_bytes(b'# old build')
    (old_build / 'sample.exe').write_bytes(b'old executable')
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
        runtime = wheel_runtime_member(wheel, archive)
        assert archive.read(runtime) == binary
        assert archive.read(runtime.rsplit('/', 1)[0] + '/__init__.py') == (ROOT / 'sample/__init__.py').read_bytes()
        metadata, = (name for name in archive.namelist() if name.endswith('.dist-info/WHEEL'))
        assert b'Root-Is-Purelib: false' in archive.read(metadata)
    installed = tmp_path / 'installed'
    result = run(tmp_path, '-m', 'pip', 'install', '--no-index', '--no-deps', '--target', str(installed), str(wheel))
    assert result.returncode == 0, result.stdout
    assert (installed / 'sample/__init__.py').read_bytes() == (ROOT / 'sample/__init__.py').read_bytes()
    assert (installed / 'sample/sample.exe').read_bytes() == binary
    sdist, = (tmp_path / 'dist').glob('*.tar.gz')
    with tarfile.open(str(sdist)) as archive:
        executables = [member for member in archive if Path(member.name).name == 'sample.exe']
        assert len(executables) == 1, [member.name for member in executables]
        member, = executables
        assert member.name.endswith('/sample/sample.exe')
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
