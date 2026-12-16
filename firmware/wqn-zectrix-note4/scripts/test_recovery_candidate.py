#!/usr/bin/env python3
"""Production candidate stream decoder, host framing and native-byte parity. NOT HIL."""
import argparse
import copy
import hashlib
import io
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from contextlib import redirect_stdout
from unittest.mock import patch

import recovery_candidate_bundle as host

ROOT = Path(__file__).resolve().parents[1]
PINS = ('11'*16, '22'*6, '33'*32)
SHA = r'''#pragma once
#include <cstddef>
#include <openssl/evp.h>
bool HashFault();
struct mbedtls_sha256_context {EVP_MD_CTX* p=nullptr;};
inline void mbedtls_sha256_init(mbedtls_sha256_context* c){c->p=EVP_MD_CTX_new();}
inline void mbedtls_sha256_free(mbedtls_sha256_context* c){EVP_MD_CTX_free(c->p);}
inline int mbedtls_sha256_starts(mbedtls_sha256_context* c,int){return !HashFault()&&c->p&&EVP_DigestInit_ex(c->p,EVP_sha256(),nullptr)==1?0:-1;}
inline int mbedtls_sha256_update(mbedtls_sha256_context* c,const unsigned char* p,size_t n){return !HashFault()&&EVP_DigestUpdate(c->p,p,n)==1?0:-1;}
inline int mbedtls_sha256_finish(mbedtls_sha256_context* c,unsigned char* p){unsigned n=0;return !HashFault()&&EVP_DigestFinal_ex(c->p,p,&n)==1&&n==32?0:-1;}
'''
MUTATIONS = {
    'ignore-nonce': ('std::memcmp(p+4, expected_.nonce.data(), 16) != 0', 'false'),
    'skip-file-hash': ('if (hash != file_.sha256)', 'if (false && hash != file_.sha256)'),
    'skip-transcript': ('std::memcmp(scratch_.data()+4, digest.data(), 32) != 0', 'false'),
    'seal-early': ('if (phase_ != Phase::kReceived)', 'if (phase_ == Phase::kIdle)'),
    'allow-extra': ('if (phase_ == Phase::kReceived) return Fail(ESP_ERR_INVALID_SIZE);',
                    'if (phase_ == Phase::kReceived) { size=0; break; }'),
}


def build(directory, mutation=None):
    sdk = Path(os.environ.get('IDF_PATH', '/home/unknow/esp/esp-idf-v5.5'))
    headers = {
        'sdkconfig.h': '#pragma once\n',
        'esp_timer.h': '#pragma once\n#include <cstdint>\nint64_t esp_timer_get_time();\n',
        'mbedtls/sha256.h': SHA,
    }
    for name, text in headers.items():
        p = directory/name; p.parent.mkdir(parents=True, exist_ok=True); p.write_text(text)
    source = (ROOT/'main/runtime/recovery_candidate.cpp').read_text()
    if mutation:
        old, new = MUTATIONS[mutation]
        if source.count(old) != 1:
            raise RuntimeError('candidate receiver mutation boundary drift')
        source = source.replace(old, new)
    (directory/'receiver.cpp').write_text(source)
    binary = directory/'native'
    subprocess.run(['g++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-fno-omit-frame-pointer',
                    '-fno-pie', '-no-pie', '-I'+str(directory), '-I'+str(ROOT/'main'),
                    '-I'+str(sdk/'components/esp_common/include'),
                    str(directory/'receiver.cpp'), str(ROOT/'scripts/testdata/recovery_candidate.cpp'),
                    '-lcrypto', '-o', str(binary)], check=True, timeout=60)
    return binary


class HostTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(); self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name); self.candidate = self.root/'candidate'; self.candidate.mkdir()
        self.output = self.root/'stream.wqc'
        self.files = {'proof.json': b'{"untrusted":true}', 'journal.v1': b'journal-raw-bytes', 'checkpoint-00.v1': b'checkpoint-raw-bytes'}
        for name, data in self.files.items(): (self.candidate/name).write_bytes(data)
        self.manifest = {'format': 'wqn-outbox-native-candidate-v2', 'domain': 'word',
                         'files': {n: {'bytes': len(b), 'sha256': hashlib.sha256(b).hexdigest()} for n, b in self.files.items()},
                         'installation_ready': False, 'repair_authorized': False, 'source_bytes_retained': True}
        self.save()

    def save(self, raw=None):
        value = raw if raw is not None else json.dumps(self.manifest).encode()
        (self.candidate/'manifest.json').write_bytes(value); self.pin = hashlib.sha256(value).hexdigest()

    def make(self, **changes):
        args = dict(candidate=self.candidate, manifest_sha256=self.pin, nonce=PINS[0], mac=PINS[1],
                    firmware_elf_sha256=PINS[2], domain='word', output=self.output)
        args.update(changes); return host.bundle(**args)

    def test_exact_order_bytes_and_digest_no_install_authority(self):
        result = self.make(); raw = self.output.read_bytes()
        self.assertFalse(result['installation_ready']); self.assertFalse(result['repair_authorized'])
        self.assertEqual(self.output.stat().st_mode & 0o777, 0o600)
        self.assertFalse(self.output.with_name(self.output.name+'.incomplete').exists())
        fields = host.HEADER.unpack(raw[:host.HEADER.size]); self.assertEqual(fields[:4], (b'WQC1', *map(bytes.fromhex, PINS)))
        self.assertEqual(fields[4], 1); self.assertEqual(fields[5], 4)
        offset = host.HEADER.size
        for i, name in enumerate(('manifest.json', 'proof.json', 'journal.v1', 'checkpoint-00.v1')):
            magic, index, role, slot, size, sha = host.FILE.unpack(raw[offset:offset+host.FILE.size]); offset += host.FILE.size
            self.assertEqual((magic, index, role, slot), (b'WQCF', i, min(i+1, 4), 0))
            self.assertEqual(raw[offset:offset+size], (self.candidate/name).read_bytes())
            self.assertEqual(hashlib.sha256(raw[offset:offset+size]).digest(), sha); offset += size
        self.assertEqual(raw[offset:], b'WQCE'+hashlib.sha256(raw[:offset]).digest())
        with self.assertRaisesRegex(ValueError, 'OUTPUT_EXISTS'): self.make()

    def test_pins_before_output(self):
        for field, value in [('manifest_sha256', '00'*32), ('manifest_sha256', '44'*32), ('nonce', '00'*16),
                             ('nonce', 'A'*32), ('mac', '01'*6), ('firmware_elf_sha256', 'x'), ('domain', 'problem')]:
            with self.subTest(field=field, value=value), self.assertRaises(ValueError): self.make(**{field: value})
        self.assertFalse(self.output.exists())

    def test_incomplete_extra_missing_symlink_and_non_regular(self):
        for name in ('.incomplete', '../escape', 'extra-file'):
            if name.startswith('../'): continue
            path = self.candidate/name; path.write_bytes(b'!')
            with self.assertRaisesRegex(ValueError, 'FILE_INVENTORY'): self.make()
            path.unlink()
        path = self.candidate/'journal.v1'; path.unlink()
        with self.assertRaisesRegex(ValueError, 'FILE_INVENTORY'): self.make()
        outside = self.root/'outside'; outside.write_bytes(b'journal-raw-bytes'); path.symlink_to(outside)
        with self.assertRaises(OSError): self.make()
        path.unlink(); os.mkfifo(path)
        with self.assertRaisesRegex(ValueError, 'INPUT_TYPE_OR_SIZE'): self.make()
        path.unlink(); path.write_bytes(self.files['journal.v1'])
        link = self.root/'link'; link.symlink_to(self.candidate, target_is_directory=True)
        with self.assertRaises(OSError): self.make(candidate=link)

    def test_bad_file_table_and_changed_bytes(self):
        original = copy.deepcopy(self.manifest)
        mutations = [lambda m: m['files']['journal.v1'].update(bytes=True),
                     lambda m: m['files']['journal.v1'].update(sha256='44'*32),
                     lambda m: m['files'].update({'../escape': m['files'].pop('journal.v1')}),
                     lambda m: m['files'].update({'checkpoint-02.v1': m['files'].pop('checkpoint-00.v1')}),
                     lambda m: m['files']['proof.json'].update(extra=0),
                     lambda m: m.update(installation_ready=True), lambda m: m.update(repair_authorized=0),
                     lambda m: m.update(source_bytes_retained=False), lambda m: m.update(domain='note')]
        for change in mutations:
            self.manifest = copy.deepcopy(original); change(self.manifest); self.save()
            with self.assertRaises(ValueError): self.make()
        self.manifest = original; self.save()
        (self.candidate/'proof.json').write_bytes(b'drift')
        with self.assertRaisesRegex(ValueError, 'FILE_PIN_MISMATCH'): self.make()

    def test_duplicate_keys_and_non_json_numbers(self):
        for tail in (b',"domain":"word"', b',"unused":NaN'):
            self.save(json.dumps(self.manifest).encode()[:-1]+tail+b'}')
            with self.assertRaises(ValueError): self.make()

    def test_no_clobber_or_write_into_candidate(self):
        with self.assertRaisesRegex(ValueError, 'OUTPUT_INSIDE_CANDIDATE'): self.make(output=self.candidate/'stream')
        target = self.root/'target'; target.write_bytes(b'keep'); self.output.symlink_to(target)
        with self.assertRaisesRegex(ValueError, 'OUTPUT_EXISTS'): self.make()
        self.assertEqual(target.read_bytes(), b'keep'); self.output.unlink()
        partial = self.output.with_name(self.output.name+'.incomplete'); partial.write_bytes(b'old')
        with self.assertRaises(FileExistsError): self.make()
        self.assertEqual(partial.read_bytes(), b'old'); self.assertFalse(self.output.exists())

    def test_drift_after_framing_retains_incomplete_only(self):
        original = host.inventory; calls = 0
        def inventory(*args):
            nonlocal calls
            calls += 1
            if calls == 2: (self.candidate/'proof.json').write_bytes(b'changed during framing')
            return original(*args)
        with patch.object(host, 'inventory', inventory), self.assertRaises(ValueError): self.make()
        self.assertFalse(self.output.exists()); self.assertTrue(self.output.with_name(self.output.name+'.incomplete').exists())

    def test_note_and_numeric_checkpoint_order(self):
        for slot in range(1, 104):
            name = f'checkpoint-{slot:02d}.v1'; value = bytes([slot])*20
            (self.candidate/name).write_bytes(value)
            self.manifest['files'][name] = {'bytes': len(value), 'sha256': hashlib.sha256(value).hexdigest()}
        self.manifest['domain'] = 'note'; self.save()
        self.assertEqual(self.make(domain='note')['files'], 107)

    def test_late_publish_collision_retains_other_output(self):
        original = host.os.link
        def link(source, destination, **kwargs):
            Path(destination).write_bytes(b'other process')
            return original(source, destination, **kwargs)
        with patch.object(host.os, 'link', link), self.assertRaises(FileExistsError): self.make()
        self.assertEqual(self.output.read_bytes(), b'other process')

    def test_cli_and_invalid_pin_create_no_success(self):
        command = [sys.executable, str(ROOT/'scripts/recovery_candidate_bundle.py'),
                   '--candidate', str(self.candidate), '--manifest-sha256', self.pin,
                   '--nonce', PINS[0], '--mac', PINS[1], '--firmware-elf-sha256', PINS[2],
                   '--domain', 'word', '--output', str(self.output)]
        done = subprocess.run(command, capture_output=True, text=True, timeout=15)
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertEqual(json.loads(done.stdout)['status'], 'untrusted_candidate_stream_framed')
        self.output.unlink(); command[command.index('--manifest-sha256')+1] = '44'*32
        done = subprocess.run(command, capture_output=True, text=True, timeout=15)
        self.assertEqual(done.returncode, 1); self.assertFalse(self.output.exists())

    def test_per_role_size_limits_before_framing(self):
        for name, size in [('proof.json', host.MAX_FILE+1), ('journal.v1', 4*1024*1024+1),
                           ('checkpoint-00.v1', 96*1024+17), ('manifest.json', host.MAX_FILE+1)]:
            path = self.candidate/name; old = path.read_bytes()
            with path.open('wb') as stream: stream.truncate(size)
            with self.assertRaisesRegex(ValueError, 'INPUT_TYPE_OR_SIZE'): self.make()
            self.assertFalse(self.output.exists()); path.write_bytes(old)

    def test_replaced_candidate_directory_not_published(self):
        original = host.inventory; calls = 0
        def inventory(*args):
            nonlocal calls
            calls += 1
            result = original(*args)
            if calls == 2:
                self.candidate.rename(self.root/'retained')
                self.candidate.mkdir()
            return result
        with patch.object(host, 'inventory', inventory), self.assertRaises(ValueError): self.make()
        self.assertFalse(self.output.exists()); self.assertTrue(self.output.with_name(self.output.name+'.incomplete').exists())

    def test_published_output_directory_sync_failure_is_uncertain(self):
        original = host.os.fsync; calls = 0
        def fsync(fd):
            nonlocal calls
            calls += 1
            if calls == 2: raise OSError('synthetic directory persistence error')
            return original(fd)
        args = ['recovery_candidate_bundle.py', '--candidate', str(self.candidate), '--manifest-sha256', self.pin,
                '--nonce', PINS[0], '--mac', PINS[1], '--firmware-elf-sha256', PINS[2],
                '--domain', 'word', '--output', str(self.output)]
        output = io.StringIO()
        with patch.object(host.os, 'fsync', fsync), patch.object(sys, 'argv', args), redirect_stdout(output):
            code = host.main()
        self.assertEqual(code, 2); self.assertEqual(json.loads(output.getvalue())['status'], 'uncertain')
        self.assertTrue(self.output.exists()); self.assertTrue(self.output.with_name(self.output.name+'.incomplete').exists())
        raw = self.output.read_bytes(); self.assertEqual(raw[-36:], b'WQCE'+hashlib.sha256(raw[:-36]).digest())


def native_candidate_interop(binary):
    # Produce real production codec/scanner/replay candidates using the existing
    # synthetic source and local HTTP receipt fixture. No provider or device.
    import test_outbox_candidate as fixtures
    fixtures.CandidateTests.setUpClass()
    try:
        for domain in ('word', 'note'):
            case = fixtures.CandidateTests()
            try:
                case.context(domain); case.generate()
                source_before = {p.name: p.read_bytes() for p in case.case.bundle.iterdir()}
                candidate_before = {p.name: p.read_bytes() for p in case.output.iterdir()}
                output = case.case.root/'candidate.wqc'
                host.bundle(case.output, case.pin, *PINS, domain, output)
                subprocess.run([str(binary), str(output), case.pin, domain, 'accept', str(case.output)], check=True, timeout=30)
                raw = bytearray(output.read_bytes()); raw[4] ^= 1; output.write_bytes(raw)
                subprocess.run([str(binary), str(output), case.pin, domain, 'reject', str(case.output)], check=True, timeout=30)
                if source_before != {p.name: p.read_bytes() for p in case.case.bundle.iterdir()} or \
                        candidate_before != {p.name: p.read_bytes() for p in case.output.iterdir()}:
                    raise AssertionError('framing or receiving changed original source/candidate')
            finally:
                case.doCleanups()
    finally:
        fixtures.CandidateTests.tearDownClass()
    print('Candidate native-byte parity: 2 domains, valid and stale-session streams; source unchanged; NOT device verification', flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__); parser.add_argument('--mutation', choices=MUTATIONS)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='wqn-candidate-receive-') as temp:
        binary = build(Path(temp), args.mutation)
        result = subprocess.run([str(binary)], timeout=60)
        if args.mutation or result.returncode != 0: return result.returncode
        tests = unittest.TextTestRunner(verbosity=2).run(unittest.defaultTestLoader.loadTestsFromTestCase(HostTests))
        if not tests.wasSuccessful(): return 1
        native_candidate_interop(binary)
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
