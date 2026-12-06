"""Stage the single release build in both packages and archive it for download."""
import hashlib
from pathlib import Path
import struct
import subprocess
import sys
import zipfile


ROOT = Path(__file__).resolve().parents[1]


def require_x64_executable(data):
    if len(data) >= 64 and data[:2] == b'MZ':
        pe = struct.unpack_from('<I', data, 60)[0]
        if 64 <= pe <= len(data) - 26 and data[pe:pe + 4] == b'PE\0\0':
            machine, sections, _, _, _, header_size, flags, magic = struct.unpack_from('<HHIIIHHH', data, pe + 4)
            if (machine == 0x8664 and sections and header_size >= 2 and pe + 24 + header_size <= len(data)
                    and flags & 0x0002 and not flags & 0x2000 and magic == 0x20b):
                return
    raise ValueError('Expected a Windows x64 PE32+ executable at cpp_build/sample.exe')


def main():
    binary = (ROOT / 'cpp_build/sample.exe').read_bytes()
    require_x64_executable(binary)
    digest = hashlib.sha256(binary).hexdigest()
    version = subprocess.check_output([sys.executable, 'setup.py', '--version'], cwd=str(ROOT)).decode().strip()
    for directory in ('sample', 'rust/runtime/windows-x86_64'):
        target = ROOT / directory / 'sample.exe'
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(binary)
        if hashlib.sha256(target.read_bytes()).hexdigest() != digest:
            raise OSError('Staged runtime failed SHA-256 validation: {}'.format(target))

    artifacts = ROOT / 'artifacts'
    artifacts.mkdir(exist_ok=True)
    attachment = artifacts / 'half-sample-{}-windows-x86_64.zip'.format(version)
    with zipfile.ZipFile(str(attachment), 'w') as archive:
        # Explicit member timestamp also makes the release attachment reproducible.
        member = zipfile.ZipInfo('sample.exe', date_time=(1980, 1, 1, 0, 0, 0))
        archive.writestr(member, binary, compress_type=zipfile.ZIP_DEFLATED)
    with zipfile.ZipFile(str(attachment)) as archive:
        if hashlib.sha256(archive.read('sample.exe')).hexdigest() != digest:
            raise OSError('Archived runtime failed SHA-256 validation')
    archive_digest = hashlib.sha256(attachment.read_bytes()).hexdigest()
    checksums = '{}  {}\n{}  sample.exe\n'.format(archive_digest, attachment.name, digest)
    Path(str(attachment) + '.sha256').write_bytes(checksums.encode('ascii'))
    print(checksums, end='')


if __name__ == '__main__':
    main()
