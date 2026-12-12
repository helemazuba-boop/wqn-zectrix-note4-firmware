"""Regression tests for CI routing, asset validation and shard receipts."""
import copy
import hashlib
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest.mock import patch

from PIL import Image

from check_docs import check_paths
import firmware_ci as ci


class DocumentationTests(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)

    def write(self, relative, text):
        path = self.root / relative
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding='utf-8')
        return path

    def svg(self, inner):
        return self.write('assets/readme/demo.svg', f'<svg xmlns="http://www.w3.org/2000/svg">{inner}</svg>')

    def test_documentation_allowlist(self):
        for path in ('README.md', 'README.en.md', 'README.zh-CN.md', 'docs/power.md',
                     'firmware/wqn-zectrix-note4/docs/ui/motion.md',
                     'firmware/wqn-zectrix-note4/README.zh-CN.md', 'assets/readme/cover.webp',
                     'assets/readme/theme/cover.png', 'assets/readme/cover.svg', 'assets/readme/provenance.json'):
            self.assertTrue(ci.docs_path(path), path)
        for path in ('scripts/testdata/README.md', 'docs/input.json', 'assets/readme/nested/provenance.json',
                     'assets/readme/theme/cover.svg.py', '.github/workflows/firmware-ci.yml'):
            self.assertFalse(ci.docs_path(path), path)

    def test_git_diff_checks_both_sides_of_a_rename(self):
        def git(*args):
            return subprocess.check_output(['git', *args], cwd=self.root).decode().strip()

        git('init', '-q')
        self.write('README.md', '# Readme')
        self.write('test-fixture.md', '# Fixture')
        git('add', '.')
        git('-c', 'user.name=CI', '-c', 'user.email=ci@example.invalid', 'commit', '-qm', 'base')
        base = git('rev-parse', 'HEAD')
        self.write('README.md', '# Changed')
        git('add', '.')
        git('-c', 'user.name=CI', '-c', 'user.email=ci@example.invalid', 'commit', '-qm', 'docs')
        with patch.object(ci, 'ROOT', self.root):
            self.assertEqual(ci.changed_paths(base, git('rev-parse', 'HEAD')), ['README.md'])
            self.assertEqual(ci.changed_paths('a' * 40, git('rev-parse', 'HEAD')), [])
            previous = git('rev-parse', 'HEAD')
            (self.root / 'docs').mkdir()
            git('mv', 'test-fixture.md', 'docs/readme.md')
            git('-c', 'user.name=CI', '-c', 'user.email=ci@example.invalid', 'commit', '-qm', 'rename')
            paths = ci.changed_paths(previous, git('rev-parse', 'HEAD'))
        self.assertEqual(paths, ['docs/readme.md', 'test-fixture.md'])
        self.assertFalse(all(map(ci.docs_path, paths)))

    def test_docs_with_valid_assets_and_anchor(self):
        artwork = self.svg('<defs><linearGradient id="g"/></defs><path fill="url(#g)"/>')
        raster = self.root / 'assets/readme/preview.webp'
        Image.new('RGB', (2, 3)).save(raster)
        provenance = 'assets/readme/provenance.json'
        digest = hashlib.sha256(artwork.read_bytes()).hexdigest()
        ci.write_json(self.root / provenance, {'assets': [{'path': 'assets/readme/demo.svg', 'sha256': digest}]})
        self.write('README.en.md', '# Quick start\n[Back](#quick-start)\n'
                   '![Demo](assets/readme/demo.svg)<img src="assets/readme/preview.webp">\n')
        paths = ['README.en.md', 'assets/readme/demo.svg', 'assets/readme/preview.webp', provenance]
        self.assertEqual(check_paths(self.root, paths), [])
        raster.write_bytes(b'not an image')
        self.svg('<path/>')
        self.assertEqual(len(check_paths(self.root, paths)), 2)

    def test_active_or_external_svg_is_rejected(self):
        for inner in ('<script/>', '<path onload=""/>', '<foreignObject/>',
                      '<image href="https://example.invalid/resource"/>', '<image href="other.svg#id"/>',
                      '<image href="data:image/png;base64,"/>', '<style>@import "stylesheet.css";</style>',
                      '<path style="filter:url(external.svg#id)"/>', '<?xml-stylesheet href="style.css"?>'):
            with self.subTest(inner=inner):
                self.svg(inner)
                self.assertTrue(check_paths(self.root, ['assets/readme/demo.svg']))
        self.write('assets/readme/demo.svg', '<!DOCTYPE svg><svg xmlns="http://www.w3.org/2000/svg"/>')
        self.assertTrue(check_paths(self.root, ['assets/readme/demo.svg']))

    def test_unknown_anchor_or_unsafe_file_mode_fails(self):
        readme = self.write('README.md', '# Hello\n[Broken](#missing)\n')
        self.assertTrue(check_paths(self.root, ['README.md']))
        (self.root / 'README.en.md').symlink_to(readme)
        self.assertTrue(check_paths(self.root, ['README.en.md']))


class GateTests(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        self.plan = {'sha': 'a' * 40, 'shards': [['first', 'second'], ['added']]}
        self.expected = {'first', 'second', 'added'}

    def receipt(self, index, names, *, sha=None):
        folder = self.root / f'firmware-shard-{index}'
        folder.mkdir(exist_ok=True)
        ci.write_json(folder / 'receipt.json', {
            'sha': sha or self.plan['sha'], 'shard': index,
            'cases': [{'name': name, 'passed': passed} for name, passed in names],
        })

    def test_gate_requires_current_exact_inventory_and_passing_results(self):
        self.receipt(0, [('first', True), ('second', True)])
        with self.assertRaises(ValueError):
            ci.verify_receipts(self.plan, self.root, self.expected)
        self.receipt(1, [('added', True)])
        ci.verify_receipts(self.plan, self.root, self.expected)
        with self.assertRaises(ValueError):
            ci.verify_receipts(self.plan, self.root, self.expected | {'unplanned'})
        for names, sha in (([('added', False)], None), ([('second', True)], None),
                           ([('added', True), ('added', True)], None), ([('added', True)], 'b' * 40)):
            self.receipt(1, names, sha=sha)
            with self.assertRaises(ValueError):
                ci.verify_receipts(self.plan, self.root, self.expected)

    def test_both_routes_require_the_selected_jobs(self):
        docs = {job: {'result': 'skipped'} for job in ci.FULL_JOBS}
        docs.update({'prepare': {'result': 'success'}, 'docs': {'result': 'success'}})
        ci.verify_jobs('docs', docs)
        full = {job: {'result': 'success'} for job in ci.FULL_JOBS}
        full.update({'prepare': {'result': 'success'}, 'docs': {'result': 'skipped'}})
        ci.verify_jobs('full', full)
        for state in ('failure', 'cancelled', 'skipped'):
            broken = copy.deepcopy(full)
            broken['robustness']['result'] = state
            with self.assertRaises(ValueError):
                ci.verify_jobs('full', broken)
        docs['docs']['result'] = 'skipped'
        with self.assertRaises(ValueError):
            ci.verify_jobs('docs', docs)

    def test_weighted_split_uses_arbitrary_current_case_ids(self):
        cases = [{'name': name, 'command': ['test.py']} for name in ('old', 'added', 'other')]
        shards = ci.distribute(cases, 2, {'cases': {'added': 10}, 'scripts': {'test.py': 2}})
        self.assertEqual(shards, [['added'], ['old', 'other']])


if __name__ == '__main__':
    unittest.main()
