import gzip
import os
from pathlib import Path
import tarfile

from setuptools import Distribution, setup
from setuptools.command.build_py import build_py
from setuptools.command.sdist import sdist

try:
    from setuptools.command.bdist_wheel import bdist_wheel
except ImportError:  # setuptools versions supporting Python 3.6
    from wheel.bdist_wheel import bdist_wheel


def require_runtime():
    if not Path('sample/sample.exe').is_file():
        raise SystemExit('Missing sample/sample.exe. Run scripts/prepare_runtime.py after the release build.')


class BuildPython(build_py):
    def run(self):
        require_runtime()
        # Legacy wheel reuses build/lib; timestamps there may belong to an earlier release.
        self.force = True
        super().run()


class SourceDistribution(sdist):
    def run(self):
        require_runtime()
        super().run()

    def make_archive(self, base_name, format, root_dir=None, base_dir=None, **kwargs):
        # Retried builds of the same tag must match already published artifacts.
        if format != 'gztar' or 'SOURCE_DATE_EPOCH' not in os.environ:
            return super().make_archive(base_name, format, root_dir, base_dir, **kwargs)
        timestamp = int(os.environ['SOURCE_DATE_EPOCH'])
        output = Path(base_name + '.tar.gz')
        output.parent.mkdir(parents=True, exist_ok=True)

        def set_metadata(info):
            info.mtime = timestamp
            info.uid = info.gid = 0
            info.uname = info.gname = ''
            return info

        with output.open('wb') as stream:
            with gzip.GzipFile(filename='', mode='wb', fileobj=stream, mtime=timestamp) as compressed:
                with tarfile.open(fileobj=compressed, mode='w', format=tarfile.GNU_FORMAT) as archive:
                    archive.add(str(Path(root_dir or '.') / base_dir), arcname=base_dir, filter=set_metadata)
        return str(output)


class WindowsDistribution(Distribution):
    def has_ext_modules(self):
        # Place the installed package in platlib along with its x64 subprocess.
        return True


class WindowsWheel(bdist_wheel):
    def get_tag(self):
        # The subprocess has no Python ABI dependency.
        return 'py3', 'none', 'win_amd64'


setup(
    name='half_sample',
    version='0.1.29',
    author='kunde',
    author_email='gzkunde@163.com',
    description='sample data and analysis',
    url='https://github.com/KD-Group/Half.Sample',
    packages=['sample'],
    classifiers=[
        'Programming Language :: Python :: 3',
        'License :: OSI Approved :: MIT License',
        'Operating System :: Microsoft :: Windows',
    ],
    python_requires='>=3.6',
    package_data={'sample': ['sample.exe']},
    distclass=WindowsDistribution,
    cmdclass={'build_py': BuildPython, 'sdist': SourceDistribution, 'bdist_wheel': WindowsWheel},
    zip_safe=False,
)
