#!/usr/bin/env python3
"""Exercise mirrored Note fixtures with the pinned schema and production codecs.

The legacy skip request has no current firmware builder. The invalid mastery
projection is schema-rejected but the native read-only projection ignores its
extra status field; that compatibility behavior is checked explicitly.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import tempfile

from jsonschema import Draft202012Validator, FormatChecker
from test_audio_runtime import function


DEFINITIONS = {
    'valid/session-request.json': 'createSessionRequest',
    'valid/session-response.json': 'sessionData',
    'valid/candidate-page-request.json': 'candidatePageRequest',
    'valid/candidate-page-response.json': 'candidatePageData',
    'valid/observation-request.json': 'observationRequest',
    'valid/observation-response.json': 'observationData',
    'valid/skip-request.json': 'skipObservationRequest',
    'valid/manifest-request.json': 'manifestRequest',
    'valid/manifest-response.json': 'manifestData',
    'invalid/unsafe-sequence.json': 'observationRequest',
    'invalid/mastery-projection.json': 'observationData',
}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--cloud-root', type=Path, help='verify every mirrored contracts JSON artifact')
    parser.add_argument('--mutation', choices=('allow-unsafe-sequence', 'drop-session-items', 'ignore-correlation'))
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    contract = root/'contracts/note-study-v1'
    schema_bytes = (contract/'note-study-v1.schema.json').read_bytes()
    schema = json.loads(schema_bytes)
    assert hashlib.sha256(schema_bytes).hexdigest() == json.loads((contract/'manifest.json').read_text())['schema_sha256']
    actual = {str(p.relative_to(contract/'fixtures')) for p in (contract/'fixtures').rglob('*.json')}
    assert actual == set(DEFINITIONS), 'Note fixture inventory drift: classify every new fixture'
    if args.cloud_root:
        def inventory(path):
            return {str(p.relative_to(path)): hashlib.sha256(p.read_bytes()).hexdigest()
                    for p in path.rglob('*.json')}
        firmware = inventory(root/'contracts')
        cloud = inventory(args.cloud_root/'web/contracts')
        assert firmware == cloud, 'Cross-repository contract JSON inventory/byte drift'
        print(f'All {len(firmware)} contract JSON artifacts are byte-identical across repositories', flush=True)
    for name, definition in DEFINITIONS.items():
        selected = dict(schema, **{'$ref': '#/$defs/'+definition})
        selected.pop('oneOf', None)
        selected.pop('anyOf', None)
        validator = Draft202012Validator(selected, format_checker=FormatChecker())
        value = json.loads((contract/'fixtures'/name).read_text())
        # Note's authoritative schema contains domain Data definitions, not
        # envelope definitions. The production codecs/cloud Zod check envelopes.
        if definition.endswith('Data'):
            value = value['data']
        assert validator.is_valid(value) == name.startswith('valid/'), name
    print('Note schema fixtures: 11 cases, 0 failures; legacy skip is schema/cloud-only', flush=True)
    code = (root/'components/device_protocol/note_study.cpp').read_text()
    if args.mutation:
        if args.mutation == 'drop-session-items':
            block = function(code, 'esp_err_t ParseSessionResponse(')
            needle = 'data->items.push_back(std::move(item));'
            assert block.count(needle) == 1, 'Note session mutation boundary drift'
            code = code.replace(block, block.replace(needle, '(void)item;'))
        else:
            needle, replacement = {
                'allow-unsafe-sequence': ('request.sequence > v3::kMaxSafeJsonInteger', '(request.sequence > v3::kMaxSafeJsonInteger && false)'),
                'ignore-correlation': ('StringField(root, "request_id") != expected_request_id', '(StringField(root, "request_id") != expected_request_id && false)'),
            }[args.mutation]
            assert code.count(needle) == 1, 'Note codec mutation boundary drift'
            code = code.replace(needle, replacement)
    cjson = Path(os.environ.get('IDF_PATH', '/home/unknow/esp/esp-idf-v5.5'))/'components/json/cJSON'
    flags = ['-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-fno-omit-frame-pointer']
    defines = [f'-DWQN_{domain}_SCHEMA_SHA256="{hashlib.sha256((root/f"contracts/{name}/{name}.schema.json").read_bytes()).hexdigest()}"'
               for domain, name in [('NOTE_STUDY', 'note-study-v1'), ('DEVICE_CONTROL', 'device-control-v3')]]
    with tempfile.TemporaryDirectory(prefix='wqn-note-fixtures-') as directory:
        temp = Path(directory)
        (temp/'esp_check.h').write_text('#pragma once\n#include "esp_err.h"\n#define ESP_RETURN_ON_ERROR(call,...) do { const esp_err_t r=(call); if(r!=ESP_OK) return r; } while(0)\n')
        (temp/'note_study.cpp').write_text(code)
        subprocess.run(['gcc', '-std=c99', '-Wall', '-Wextra', '-Werror', *flags,
                        '-I'+str(cjson), '-c', str(cjson/'cJSON.c'), '-o', str(temp/'cJSON.o')], check=True, timeout=30)
        binary = temp/'note-fixtures'
        subprocess.run(['g++', '-std=c++17', '-Wall', '-Wextra', '-Werror', *flags, *defines,
                        '-I'+str(temp), '-I'+str(cjson), '-I'+str(root/'scripts/testdata/sync_host'),
                        '-I'+str(root/'components/device_protocol/include'), str(temp/'note_study.cpp'),
                        str(root/'scripts/testdata/note_contract_fixtures.cpp'), str(temp/'cJSON.o'),
                        '-o', str(binary)], check=True, timeout=60)
        output = temp/'built'; output.mkdir()
        result = subprocess.run([str(binary), str(contract/'fixtures'), str(output)], timeout=30,
                                env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=1:halt_on_error=1', 'UBSAN_OPTIONS': 'halt_on_error=1'})
        if result.returncode != 0:
            return result.returncode
        names = ('session-request', 'candidate-page-request', 'manifest-request', 'observation-request')
        for name in names:
            built = json.loads((output/(name+'.json')).read_text())
            golden = json.loads((contract/'fixtures/valid'/(name+'.json')).read_text())
            selected = dict(schema, **{'$ref': '#/$defs/'+DEFINITIONS['valid/'+name+'.json']})
            assert Draft202012Validator(selected, format_checker=FormatChecker()).is_valid(built), name
            # A fixture advertises only note.study.v1; the actual producer also
            # advertises its other existing capabilities. All other fields match.
            capabilities = built.pop('capabilities')
            assert set(golden.pop('capabilities')) <= set(capabilities) and len(capabilities) == len(set(capabilities)), name
            assert built == golden, name
        print('Note native request fields: 4 cases, 0 failures; producer capability superset explicit', flush=True)
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
