"""Build a disposable formal version and verify the portable package contents."""
import hashlib
import json
from pathlib import Path
import re
import subprocess
import sys
import tempfile
from zipfile import ZipFile

RELEASE = 'tools/release/release.py'
BUILD = 'build-ai-local'


def verify_zip(archive, version):
    with ZipFile(archive) as package:
        if package.testzip() is not None:
            raise ValueError('formal package has an invalid ZIP member')
        manifests = [name for name in package.namelist() if name.endswith('/manifest.json')]
        if len(manifests) != 1:
            raise ValueError('expected one formal package manifest')
        manifest = json.loads(package.read(manifests[0]))
        root = str(Path(manifests[0]).parent)
        commit = subprocess.check_output(['git', 'rev-parse', '--short', 'HEAD'], text=True).strip()
        if (manifest['release_version'] != version or manifest['chip'] != 'esp32s3'
                or manifest['git_commit'] != commit or manifest['git_dirty'] is not False):
            raise ValueError('formal package manifest has the wrong source, version or target')
        app_name = 'firmware/' + manifest['app_only_update']['file']
        app = None
        for entry in manifest['artifacts']:
            data = package.read(f"{root}/{entry['file']}")
            if len(data) != entry['size'] or hashlib.sha256(data).hexdigest() != entry['sha256']:
                raise ValueError(f"formal package digest mismatch: {entry['file']}")
            if entry['file'] == app_name:
                app = data
        if app is None:
            raise ValueError('formal package is missing its recorded application image')
    with tempfile.TemporaryDirectory() as folder:
        image = Path(folder) / 'app.bin'
        image.write_bytes(app)
        decoded = subprocess.check_output(
            [sys.executable, '-m', 'esptool', '--chip', 'esp32s3', 'image_info', '--version', '2', str(image)],
            text=True,
        )
    if (not re.search(rf'^App version:\s+{re.escape(version)}\s*$', decoded, re.M)
            or not re.search(r'^Validation hash: [0-9a-f]+ \(valid\)$', decoded, re.M)):
        raise ValueError('packaged app version or image hash did not verify')


def main(version):
    subprocess.run(
        ['idf.py', '-B', BUILD, '-DIDF_TARGET=esp32s3', '-DWQN_BUILD_PROFILE=ai-local',
         '-DWQN_WORD_LANGUAGE=en', 'reconfigure'], check=True,
    )
    release = [sys.executable, RELEASE]
    subprocess.run([*release, 'build', '--build-dir', BUILD, '--kind', 'release', '--version', version, '--ccache'],
                   check=True)
    subprocess.run([*release, 'verify-build', '--build-dir', BUILD], check=True)
    subprocess.run([*release, 'package', '--build-dir', BUILD], check=True)
    archives = list((Path('dist') / version / 'package').glob('*.zip'))
    if len(archives) != 1:
        raise ValueError('expected exactly one formal package ZIP')
    verify_zip(archives[0], version)
    print(f'Formal ESP32-S3 package {version} has a verified embedded app version and artifact digests')


if __name__ == '__main__':
    main(sys.argv[1])
