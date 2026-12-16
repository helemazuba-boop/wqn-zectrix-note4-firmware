#!/usr/bin/env python3
"""Packaging must reject stale sources and unverified binaries before writing."""
import hashlib
import importlib.util
import json
from pathlib import Path
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools/release'))
spec = importlib.util.spec_from_file_location('release_package', ROOT / 'tools/release/release.py')
release = importlib.util.module_from_spec(spec)
spec.loader.exec_module(release)


class PackageIdentityTest(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix='wqn-package-identity-')
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.build = self.root / 'build-test'
        self.build.mkdir()
        self.version = '20261012.4'
        self.record = self.root / 'dist' / self.version
        self.record.mkdir(parents=True)
        (self.build / 'app.bin').write_bytes(b'recorded firmware')
        (self.build / 'CMakeCache.txt').write_text('PROJECT_VER:STRING=' + self.version + '\n')
        (self.build / 'flasher_args.json').write_text(json.dumps({
            'app': {'offset': '0x20000', 'file': 'app.bin'}}))
        self.manifest = {'main/main.cpp': 'source-hash'}
        self.identity = {
            'version': self.version, 'profile': 'test', 'idf': '5.5.4',
            'fingerprint': release.V.fingerprint(self.manifest, 'test', '5.5.4'),
            'app': {'sha256': hashlib.sha256(b'recorded firmware').hexdigest()},
        }
        self.identity_path = self.record / 'identity.json'
        self.identity_path.write_text(json.dumps(self.identity))
        self.cli = SimpleNamespace(build_dir='build-test')
        for module, name, value in (
            (release, 'resolve_build_dir', lambda unused: self.build),
            (release, 'release_dir', lambda version: self.root / 'dist' / version),
            (release.V, 'source_manifest', lambda: self.manifest),
            # Packaging a recorded image needs no current IDF environment.
            (release.V, 'idf_version', lambda: 'unknown'),
        ):
            seam = patch.object(module, name, value)
            seam.start()
            self.addCleanup(seam.stop)
        self.collect_identity = release.collect_identity
        self.effects = {}
        for name in ('collect_identity', 'write_record', 'ensure_esptool', 'run'):
            seam = patch.object(release, name)
            self.effects[name] = seam.start()
            self.addCleanup(seam.stop)
        self.effects['write_record'].return_value = self.record
        seam = patch.object(release.V, 'write_source_snapshot')
        self.effects['snapshot'] = seam.start()
        self.addCleanup(seam.stop)
        self.zip = self.record / ('WQN-Note4-Flasher-' + self.version + '.zip')
        self.zip.write_bytes(b'packaged fixture')

    def assert_rejected_before_side_effects(self):
        before = self.identity_path.read_bytes() if self.identity_path.exists() else None
        with self.assertRaises(SystemExit):
            release.cmd_package(self.cli)
        for effect in self.effects.values():
            effect.assert_not_called()
        self.assertEqual(self.identity_path.read_bytes() if self.identity_path.exists() else None,
                         before)

    def test_changed_sources_cannot_relabel_old_image(self):
        self.manifest['main/main.cpp'] = 'new-source-hash'
        self.assert_rejected_before_side_effects()

    def test_changed_dependency_lock_is_rejected(self):
        self.manifest['dependencies.lock'] = 'new-component-versions'
        self.assert_rejected_before_side_effects()

    def test_changed_binary_is_rejected(self):
        (self.build / 'app.bin').write_bytes(b'unrecorded rebuilt firmware')
        self.assert_rejected_before_side_effects()

    def test_missing_record_is_rejected(self):
        self.identity_path.unlink()
        self.assert_rejected_before_side_effects()

    def test_different_profile_is_rejected(self):
        self.cli.build_dir = 'build-other-profile'
        self.assert_rejected_before_side_effects()

    def test_matching_image_keeps_baked_version(self):
        self.assertEqual(release.cmd_package(self.cli), 0)
        self.effects['collect_identity'].assert_not_called()
        info = self.effects['write_record'].call_args.args[0]
        self.assertEqual(info['version'], self.version)
        self.assertEqual(info['fingerprint'], self.identity['fingerprint'])
        self.assertEqual(info['kind'], 'release')
        command = self.effects['run'].call_args.args[0]
        self.assertEqual(command[command.index('--release-version') + 1], self.version)


    def test_formal_version_uses_clean_sources_and_skips_daily_index(self):
        self.manifest['sdkconfig'] = 'release-config-hash'
        with patch.object(release.V, 'is_dirty', return_value=False), \
             patch.object(release.V, 'base_commit', return_value='f' * 40), \
             patch.object(release.V, 'assign_version') as daily:
            with patch.object(release, 'collect_identity', new=self.collect_identity):
                info = release.collect_identity('build-ai-local', 'release', formal_version='1.0.0')
                self.assertEqual(info['version'], '1.0.0')
                self.assertTrue(info['formal'])
                (self.record.parent / '1.0.0').mkdir()
                with self.assertRaisesRegex(SystemExit, 'already has a local record'):
                    release.collect_identity('build-ai-local', 'release', formal_version='1.0.0')
                with self.assertRaisesRegex(SystemExit, 'MAJOR.MINOR.PATCH'):
                    release.collect_identity('build-ai-local', 'release', formal_version='../out')
            daily.assert_not_called()

    def test_formal_package_keeps_record_and_refuses_replacement(self):
        self.identity['formal'] = True
        self.identity_path.write_text(json.dumps(self.identity))
        before = self.identity_path.read_bytes()

        def make_zip(command):
            output = Path(command[command.index('--output-dir') + 1])
            output.mkdir()
            (output / self.zip.name).write_bytes(b'first formal package')

        self.effects['run'].side_effect = make_zip
        self.assertEqual(release.cmd_package(self.cli), 0)
        packaged = self.record / 'package' / self.zip.name
        self.assertEqual(packaged.read_bytes(), b'first formal package')
        with self.assertRaisesRegex(SystemExit, 'already exists'):
            release.cmd_package(self.cli)
        self.assertEqual(self.identity_path.read_bytes(), before)
        self.effects['write_record'].assert_not_called()
        self.effects['run'].assert_called_once()

    def test_formal_package_is_refused_by_daily_publish(self):
        self.identity['formal'] = True
        self.identity_path.write_text(json.dumps(self.identity))
        with self.assertRaisesRegex(SystemExit, 'separate release channel'):
            release.cmd_publish(self.cli)
        self.effects['run'].assert_not_called()


if __name__ == '__main__':
    unittest.main()
