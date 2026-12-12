#!/usr/bin/env python3
"""Run actual fixed startup protocol fixtures, codecs and row parser on the host.

This exercises the schema-restart health check without UI, storage or network
ports returning a synthetic health result. SDK cJSON is compiled as C.
"""
import argparse
import hashlib
import os
from pathlib import Path
import re
import subprocess
import tempfile
from test_audio_runtime import function


def main():
    root = Path(__file__).resolve().parents[1]
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mutation',choices=('bad-bootstrap-device',))
    parser.add_argument('--language', choices=('en', 'ja'), default='en')
    args=parser.parse_args()
    source = (root/'main/contract_fixtures.cpp').read_text()
    pack = (root/'main/problem_pack.cpp').read_text()
    constants = source[source.index('constexpr char kTag[]'):source.index('class JsonDocument {')]
    if args.mutation:
        boundary=constants.index('const char kV3Sync[]')
        bootstrap=constants[:boundary]
        old='"device_id": "22222222-2222-4222-8222-222222222222"'
        assert bootstrap.count(old)==1
        constants=bootstrap.replace(old,'"device_id": false')+constants[boundary:]
    doc = function(source, 'class JsonDocument {')+';'
    checks = '\n'.join(function(source, 'bool '+name+'(') for name in (
        'Require', 'CheckV3ControlContract', 'CheckWordStudyV1Contract', 'CheckProblemStudyV1Contract'))
    pack_constants = '\n'.join(re.findall(r'^constexpr (?:char|size_t|uint64_t) .*?;', pack, re.M|re.S))
    pack_helpers = function(pack, 'class JsonDocument {')+';\n'+'\n'.join(function(pack, name) for name in (
        'std::string GetOptionalString(', 'bool GetExactUint64(', 'void CopyField(',
        'void CopyTitleUtf8Safe(', 'bool ParsePartChoices(', 'bool IsImageIdArrayValid('))
    program = r'''
#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>
#include <string_view>
#include <vector>
#include "cJSON.h"
#include "contract_fixtures.h"
#include "device_protocol/v3.h"
#include "device_protocol/word_study.h"
#include "device_protocol/word_edition.h"
#include "device_protocol/problem_study.h"
#include "device_protocol/json_depth_guard.h"
#include "services/server_error_codes.h"
#include "problem_pack.h"
void HostLog(const char*,const char* format,...) {
    va_list args;va_start(args,format);std::vfprintf(stderr,format,args);va_end(args);std::fputc('\n',stderr);
}
#define ESP_LOGE(...) HostLog(__VA_ARGS__)
namespace pack_fixture {
using namespace wqn;
@@PACK@@
}
namespace wqn {
using namespace pack_fixture;
@@ROW@@
}
namespace {
@@CONSTANTS@@
@@DOC@@
@@CHECKS@@
}
namespace wqn {
@@PROBE@@
}
int main() {
    int failures=0;
    for(bool ok:{CheckV3ControlContract(),CheckWordStudyV1Contract(),CheckProblemStudyV1Contract(),
                 wqn::RunStorageRestartContractSelfTest()}) failures+=!ok;
    std::printf("Storage restart codecs: 4 checks, %d failures (production fixtures/codecs/row parser; SDK cJSON; NOT HIL)\n",failures);
    return failures?1:0;
}
'''
    for marker, text in {
        '@@PACK@@': pack_constants+'\n'+pack_helpers,
        '@@ROW@@': function(pack, 'esp_err_t ParseProblemRecordLine('),
        '@@CONSTANTS@@': constants, '@@DOC@@': doc, '@@CHECKS@@': checks,
        '@@PROBE@@': function(source, 'bool RunStorageRestartContractSelfTest('),
    }.items():
        assert program.count(marker) == 1
        program = program.replace(marker, text)
    sdk = Path(os.environ.get('IDF_PATH', '/home/unknow/esp/esp-idf-v5.5'))
    cjson = sdk/'components/json/cJSON'
    flags = ['-DCONFIG_WQN_WORD_LANGUAGE_JAPANESE=1'] if args.language == 'ja' else []
    for name, macro in [('device-control-v3','DEVICE_CONTROL'),('word-study-v1','WORD_STUDY'),
                        ('note-study-v1','NOTE_STUDY'),('problem-study-v1','PROBLEM_STUDY')]:
        digest = hashlib.sha256((root/f'contracts/{name}/{name}.schema.json').read_bytes()).hexdigest()
        flags.append(f'-DWQN_{macro}_SCHEMA_SHA256="{digest}"')
    with tempfile.TemporaryDirectory(prefix='wqn-restart-codecs-') as name:
        directory = Path(name)
        (directory/'esp_heap_caps.h').write_text('#pragma once\n#include <cstdlib>\nconstexpr int MALLOC_CAP_SPIRAM=1;\ninline void* heap_caps_malloc(size_t n,int){return std::malloc(n);}\ninline void heap_caps_free(void* p){std::free(p);}\n')
        (directory/'esp_check.h').write_text('#pragma once\n#include "esp_err.h"\n'
            '#define ESP_RETURN_ON_ERROR(expr, ...) do { auto err=(expr);if(err!=ESP_OK)return err; } while(0)\n')
        unit = directory/'test.cpp'
        unit.write_text(program)
        includes = ['-I'+str(directory), '-I'+str(root/'scripts/testdata/sync_host'),
                    '-I'+str(root/'main'), '-I'+str(root/'components/device_protocol/include'), '-I'+str(cjson)]
        subprocess.run(['gcc','-std=c99','-Wall','-Wextra','-Werror',*includes,
                        '-c',str(cjson/'cJSON.c'),'-o',str(directory/'json.o')],check=True,timeout=30)
        binary = directory/'test'
        subprocess.run(['g++','-std=c++17','-Wall','-Wextra','-Werror','-Wno-unused-const-variable',
                        *includes,*flags,str(unit),*[str(root/f'components/device_protocol/{name}.cpp')
                        for name in ('v3','word_study','note_study','problem_study')],
                        str(directory/'json.o'),'-o',str(binary)],check=True,timeout=60)
        return subprocess.run([str(binary)],timeout=15).returncode


if __name__ == '__main__':
    raise SystemExit(main())
