#!/usr/bin/env python3
"""Recovery network admission and bounded reads with real SDK NVS; NOT HIL."""
import argparse
import csv
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile

from nvs_sdk_fixture import build as build_sdk, sdk_sources, CPP
from test_nvs_storage_core import IDF, IDF_PYTHON
from test_outbox_forensics import function


def run():
    root = Path(__file__).resolve().parents[1]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--evidence-dir', type=Path)
    parser.add_argument('--mutation', choices=('readwrite-open', 'ignore-invalid-blob', 'ignore-boot-policy', 'drop-token-validation'))
    args = parser.parse_args()
    source = (root/'main/storage.cpp').read_text()
    signatures = ['void CopyWifiCredentialField(', 'wqn::WifiCredentialStore EmptyWifiCredentialStore()',
                  'bool ValidateWifiCredentialStore(', 'bool IsValidAccessToken(',
                  'esp_err_t LoadStorageRecoveryNetworkCredentialsOnOwner(']
    bodies = '\n'.join(function(source, signature) for signature in signatures)
    if args.mutation:
        old, new = {
            'readwrite-open': ('nvs_open(WQN_NVS_NAMESPACE, NVS_READONLY,', 'nvs_open(WQN_NVS_NAMESPACE, NVS_READWRITE,'),
            'ignore-invalid-blob': ('if (blob_present) {', 'if (false) {'),
            'ignore-boot-policy': ('boot.preservation_only || boot.observed_generation != runtime::kStorageSchemaGeneration', 'false'),
            'drop-token-validation': ('if (!IsValidAccessToken(candidate.access_token))', 'if (false)'),
        }[args.mutation]
        if bodies.count(old) != 1: raise RuntimeError('mutation boundary drift')
        bodies = bodies.replace(old, new)
    bridge = (root/'scripts/testdata/nvs_storage_core.cpp').read_text().split('\nnamespace business {', 1)[0]
    bridge = bridge.replace('@@TYPED_HEADER@@', '#include "runtime/nvs_typed_value.h"')
    bridge = bridge.replace('unsigned next_handle=1,', 'unsigned readwrite_opens=0;\nunsigned next_handle=1,')
    old = '++opens;uint8_t ns=0;'
    if bridge.count(old) != 1: raise RuntimeError('SDK handle dispatch boundary drift')
    bridge = bridge.replace(old, '++opens;if(mode!=NVS_READONLY)++readwrite_opens;uint8_t ns=0;')
    bridge += '\n#include <cstdlib>\n'
    # Use the production RAII handle unchanged as well.
    fixture = (root/'scripts/testdata/recovery_network_credentials.cpp').read_text()
    fixture = fixture.replace('@@BRIDGE@@', bridge).replace('@@FUNCTIONS@@', bodies)
    config = (root/'main/config.h').read_text()
    constants = [re.search(r'^#define '+name+r' .+$', config, re.M)[0]
                 for name in ('WQN_NVS_NAMESPACE', 'WQN_NVS_ACCESS_TOKEN_KEY')]
    constants += [re.search(r'^constexpr [^\n]+\b'+name+r'(?:\[\])? = [^\n]+;$', source, re.M)[0]
                  for name in ('kWifiCredsBlobKey', 'kWifiSsidKey', 'kWifiPasswordKey', 'kWifiCredentialStoreVersion', 'kAccessTokenLength')]
    fixture = fixture.replace('@@HANDLE@@', function(source, 'struct NvsHandle {')+';').replace('@@CONSTANTS@@', '\n'.join(constants))
    cases = []
    def add(name, error=0, *, blob='valid', token=('string', 'a'*64), ssid=('string', 'Legacy'), password=('string', 'synthetic')):
        cases.append(dict(name=name, error=error, blob=blob, token=token, ssid=ssid, password=password))
    # esp_err.h numeric values are read from the actual SDK, not duplicated.
    errors = (IDF/'components/esp_common/include/esp_err.h').read_text()
    nvs_errors = (IDF/'components/nvs_flash/include/nvs.h').read_text()
    def err(name):
        text = errors + nvs_errors
        value = re.search(r'^#define\s+'+name+r'\s+(.+?)\s*(?://|/\*|$)', text, re.M)[1].strip()
        if re.fullmatch(r'\(?0x[0-9a-fA-F]+\)?', value): return int(value.strip('()'), 16)
        if value == '-1': return -1
        match = re.fullmatch(r'\((ESP_ERR_NVS_BASE)\s*\+\s*(0x[0-9a-fA-F]+)\)', value)
        if match: return err(match[1]) + int(match[2], 16)
        raise RuntimeError('SDK error constant format changed: '+name+' '+value)
    invalid = err('ESP_ERR_INVALID_RESPONSE'); size = err('ESP_ERR_INVALID_SIZE')
    missing = err('ESP_ERR_NOT_FOUND'); typed = err('ESP_ERR_NVS_TYPE_MISMATCH')
    state = err('ESP_ERR_INVALID_STATE')
    for name in ('valid', 'version-zero'): add(name)
    add('legacy', blob=None); add('legacy-open', blob=None, password=None)
    for name in ('normal', 'non-owner', 'preservation', 'future-schema'): add(name, state)
    add('read-error', err('ESP_FAIL')); add('lookup-error', err('ESP_FAIL'))
    add('disappeared-blob', err('ESP_ERR_NVS_NOT_FOUND'))
    add('token-missing', missing, token=None)
    add('token-type', typed, token=('u32', '5'))
    add('token-short', invalid, token=('string', 'a'*63))
    add('token-long', size, token=('string', 'a'*65))
    add('token-nonhex', invalid, token=('string', 'z'*64))
    add('token-embedded-nul', size, token=('string', 'a'*32+'\0'+'b'*31))
    add('blob-type', typed, blob='type')
    for name in ('blob-short', 'blob-long', 'blob-empty'): add(name, size, blob=name)
    for name in ('unknown-version', 'bad-count', 'bad-role', 'bad-preferred', 'empty-slot', 'duplicate-slot', 'ssid-unterminated', 'password-unterminated'):
        add(name, invalid, blob=name)
    add('empty-store', missing, blob='empty-store')
    add('legacy-missing', missing, blob=None, ssid=None)
    add('legacy-type', typed, blob=None, ssid=('u32', '5'))
    add('legacy-long', size, blob=None, ssid=('string', 's'*33))
    add('legacy-password-type', typed, blob=None, password=('u32', '5'))
    add('legacy-password-long', size, blob=None, password=('string', 'p'*65))
    def blob_bytes(kind):
        data = bytearray(bytes([0 if kind == 'version-zero' else 1, 1, 2]) +
            b'Primary'.ljust(33, b'\0') + b'synthetic'.ljust(65, b'\0') +
            b'Backup'.ljust(33, b'\0') + b'synthetic'.ljust(65, b'\0'))
        if kind == 'blob-short': return b'\x01\x00\x01'
        if kind == 'blob-long': return bytes(data) + b'\0'
        if kind == 'blob-empty': return b''
        if kind == 'unknown-version': data[0] = 9
        if kind == 'bad-count': data[2] = 3
        if kind == 'bad-role': data[1] = 2
        if kind == 'bad-preferred': data[2] = 1
        if kind == 'empty-slot': data[3:36] = b'\0'*33
        if kind == 'duplicate-slot': data[101:134] = data[3:36]
        if kind == 'ssid-unterminated': data[3:36] = b's'*33
        if kind == 'password-unterminated': data[36:101] = b'p'*65
        if kind == 'empty-store': data = bytearray(bytes([1, 0, 0])+b'\0'*196)
        return bytes(data)
    if args.evidence_dir:
        args.evidence_dir.mkdir(mode=0o700, parents=True, exist_ok=True)
        pins = {str(p.relative_to(root)): hashlib.sha256(p.read_bytes()).hexdigest() for p in [
            root/'main/storage.cpp', root/'main/storage.h', root/'main/config.h', root/'main/runtime/storage_evidence_mode.cpp',
            root/'main/runtime/storage_evidence.h', root/'main/runtime/nvs_typed_value.h',
            Path(__file__), root/'scripts/testdata/recovery_network_credentials.cpp', root/'scripts/testdata/nvs_storage_core.cpp']}
        (args.evidence_dir/'source.json').write_text(json.dumps(dict(files=pins, sdk=sdk_sources(IDF), mutation=args.mutation), indent=2)+'\n')
    with tempfile.TemporaryDirectory(prefix='wqn-recovery-network-') as temp:
        path = Path(temp); sdk = path/'sdk'; build_sdk(IDF, sdk)
        headers = path/'headers/services'; headers.mkdir(parents=True)
        (headers/'storage_service.h').write_text('#pragma once\nnamespace wqn::services {bool IsStorageServiceTask();}\n')
        unit = path/'fixture.cpp'; unit.write_text(fixture); binary = path/'test'
        flags = ['-std=c++17', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-Wno-unused-variable',
            '-fno-pie', '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-fno-omit-frame-pointer',
            '-ffunction-sections', '-fdata-sections', '-I'+str(sdk), '-I'+str(path/'headers'), '-I'+str(root/'main'),
            *['-I'+str(IDF/p) for p in ['components/nvs_flash/src', 'components/nvs_flash/include',
                'components/nvs_flash/private_include', 'components/esp_common/include', 'components/esp_rom/include']]]
        subprocess.run(['g++', *flags, str(unit), str(root/'main/runtime/storage_evidence_mode.cpp'),
            str(sdk/'crc.o'), *[str(sdk/(name+'.o')) for name in CPP], '-no-pie', '-Wl,--gc-sections', '-o', str(binary)], check=True, timeout=45)
        results = []
        for case in cases:
            rows = [('key', 'type', 'encoding', 'value'), ('wqn', 'namespace', '', '')]
            for key, value in [('access_token', case['token']), ('wifi_ssid', case['ssid']), ('wifi_pass', case['password'])]:
                if value is not None: rows.append((key, 'data', *value))
            if case['blob'] is not None:
                rows.append(('wifi_creds', 'data', 'u32', '7') if case['blob'] == 'type' else
                    ('wifi_creds', 'data', 'hex2bin', blob_bytes(case['name'] if case['name'] == 'version-zero' else case['blob']).hex()))
            csvfile = path/(case['name']+'.csv'); image = path/(case['name']+'.bin')
            with csvfile.open('w') as stream: csv.writer(stream).writerows(rows)
            subprocess.run([IDF_PYTHON, str(IDF/'components/nvs_flash/nvs_partition_generator/nvs_partition_gen.py'),
                'generate', str(csvfile), str(image), '0x4000', '--version', '2'], check=True, timeout=30, stdout=subprocess.DEVNULL)
            before = hashlib.sha256(image.read_bytes()).hexdigest()
            done = subprocess.run([str(binary), case['name'], str(image), str(case['error']), 'legacy' if case['blob'] is None else 'blob'],
                text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=30,
                env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=1:halt_on_error=1', 'UBSAN_OPTIONS': 'halt_on_error=1'})
            print('case='+case['name']+'\n'+done.stdout, end='', flush=True)
            match = re.search(r'Recovery network credentials: (\d+) checks, (\d+) failures', done.stdout)
            if done.returncode not in (0, 1) or match is None or (done.returncode == 0) != (int(match[2]) == 0) or re.search(r'AddressSanitizer|LeakSanitizer|runtime error:|\bERROR:', done.stdout, re.I):
                raise RuntimeError('recovery network SDK fixture infrastructure failure')
            if before != hashlib.sha256(image.read_bytes()).hexdigest(): raise RuntimeError('source image changed')
            results.append(dict(case=case['name'], checks=int(match[1]), failures=int(match[2]), returncode=done.returncode))
            if args.evidence_dir: (args.evidence_dir/(case['name']+'.log')).write_text(done.stdout)
        if args.evidence_dir: (args.evidence_dir/'results.json').write_text(json.dumps(results, indent=2)+'\n')
        failures = sum(r['failures'] for r in results)
        print(f"Recovery network credentials total: {len(results)} cases, {sum(r['checks'] for r in results)} checks, {failures} failures; NOT HIL")
        return bool(failures)


if __name__ == '__main__': raise SystemExit(run())
