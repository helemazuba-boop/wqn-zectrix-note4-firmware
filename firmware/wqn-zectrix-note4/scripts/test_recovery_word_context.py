#!/usr/bin/env python3
"""Read-only Word pause/generation context against actual SDK NVS and CRC. NOT HIL."""
import argparse
import csv
import hashlib
import json
import os
from pathlib import Path
import re
import struct
import subprocess
import tempfile

from nvs_sdk_fixture import build as build_sdk, sdk_sources, CPP
from test_nvs_storage_core import IDF, IDF_PYTHON
from test_outbox_forensics import function
from test_recovery_candidate import SHA

ROOT = Path(__file__).resolve().parents[1]
SID = '11111111-1111-1111-1111-111111111111'
STALE = '22222222-2222-2222-2222-222222222222'
KEYS = ['cur_seq','cur_rnd','cur_dic','cur_rev','cur_int','cur_shf','cur_mis']
STEMS = ['wsq','wsr','wsd','wsv','wsi','wsh','wsm']
MUTATIONS = {
    'ignore-scope': ('runtime', 'output->nvs.committed_scope_generation != retained_binding.scope_generation', 'false'),
    'ignore-marker': ('runtime', '|| output->nvs.pending_marker_found)', '|| false)'),
    'stale-fallback': ('runtime', 'if (output->nvs.cursors[mode].found) {',
                       'if (output->nvs.cursors[mode].found && selected.session_id == retained_binding.session_id) {'),
    'ignore-mount': ('runtime', '!esp_spiffs_mounted("storage")', 'false'),
    'borrow-binding': ('runtime', 'const RecoveryWordContextBinding retained_binding = binding;',
                       'const RecoveryWordContextBinding& retained_binding = binding;'),
    'borrow-budget': ('runtime', 'const RecoveryWordContextBudget retained_budget = budget;',
                      'const RecoveryWordContextBudget& retained_budget = budget;'),
    'skip-legacy-eof': ('runtime', 'got != raw.size() || trailing != EOF', 'got != raw.size() || (false && trailing != EOF)'),
    'ignore-cursor-crc': ('cursor', 'record.crc != Crc32(&record, sizeof(record)-sizeof(record.crc))',
                          '(Crc32(&record, sizeof(record)-sizeof(record.crc)), false)'),
    'readwrite-open': ('inspect', 'nvs_open(WQN_NVS_NAMESPACE, NVS_READONLY,', 'nvs_open(WQN_NVS_NAMESPACE, NVS_READWRITE,'),
}


def crc(raw):
    import outbox_forensics
    return outbox_forensics.journal_crc(raw)


def cursor(paused=True, sid=SID):
    raw = struct.pack('<IHH37s3s', 0x57435552, 1, int(paused), sid.encode(), b'\0'*3)
    return raw+struct.pack('<I',crc(raw))


def error_code(name):
    if name == 'ESP_OK': return 0
    if name == 'ESP_FAIL': return -1
    raw = (IDF/'components/esp_common/include/esp_err.h').read_text() + (IDF/'components/nvs_flash/include/nvs.h').read_text()
    text = re.search(r'^#define\s+'+name+r'\s+(.+?)\s*(?://|/\*|$)',raw,re.M)[1].strip()
    if re.fullmatch(r'\(?0x[0-9a-fA-F]+\)?',text): return int(text.strip('()'),16)
    match=re.fullmatch(r'\((ESP_ERR_NVS_BASE)\s*\+\s*(0x[0-9a-fA-F]+)\)',text)
    if match:return error_code(match[1])+int(match[2],16)
    raise RuntimeError('unsupported SDK error definition '+name)


def cases():
    result=[]
    def add(name, error='ESP_OK', **changes):
        spec=dict(name=name,mode=0,error=error,scope=17,marker=None,namespace=True,
                  values={key:('hex2bin',cursor()) for key in KEYS},legacy=None,source=1,overlay=True,paused=True)
        spec.update(changes); result.append(spec);return spec
    for mode in range(7):
        add('nvs-mode-'+str(mode),mode=mode)
        spec=add('unpaused-mode-'+str(mode),mode=mode,paused=False);spec['values'][KEYS[mode]]=('hex2bin',cursor(False))
        spec=add('legacy-mode-'+str(mode),mode=mode,legacy=cursor(False),source=3,paused=False);spec['values'][KEYS[mode]]=None
    add('legacy-sdk-v1',version=1)
    add('zero-generation',scope=0)
    add('max-generation',scope=0xffffffff)
    add('generation-mismatch','ESP_ERR_INVALID_STATE',scope=18)
    add('generation-high-bits','ESP_ERR_INVALID_STATE',scope=(1<<32)+17)
    add('generation-absent','ESP_ERR_INVALID_STATE',scope=None)
    add('generation-type','ESP_ERR_NVS_TYPE_MISMATCH',scope=('u32','17'))
    for name,value in [('present',('string','18|'+SID)),('empty',('string','')),('type',('u32','1'))]:
        add('marker-'+name,'ESP_ERR_NVS_TYPE_MISMATCH' if name=='type' else 'ESP_ERR_INVALID_STATE',marker=value)
    add('namespace-absent','ESP_ERR_INVALID_STATE',namespace=False)
    add('absent-cursors',values={key:None for key in KEYS},source=0,overlay=False,paused=False)
    spec=add('stale-nvs',source=2,overlay=False,paused=False,legacy=b'bad legacy');spec['values'][KEYS[0]]=('hex2bin',cursor(sid=STALE))
    add('nvs-over-legacy',legacy=b'bad legacy')
    spec=add('stale-legacy',source=4,overlay=False,paused=False,legacy=cursor(sid=STALE));spec['values'][KEYS[0]]=None
    for name,error,legacy in [('legacy-short','ESP_ERR_INVALID_SIZE',b'R'*51),('legacy-long','ESP_ERR_INVALID_SIZE',b'R'*53),
        ('legacy-directory','ESP_ERR_INVALID_SIZE','directory'),('legacy-fifo','ESP_ERR_INVALID_SIZE','fifo'),
        ('read-short','ESP_ERR_INVALID_SIZE',cursor()),('read-error','ESP_FAIL',cursor()),('close-error','ESP_FAIL',cursor()),
        ('stat-error','ESP_FAIL',cursor()),('disappeared-file','ESP_FAIL',cursor()),
        ('open-oom','ESP_ERR_NO_MEM',cursor()),
        ('grew-after-stat','ESP_ERR_INVALID_SIZE',cursor()+b'!'),('deadline-in-read','ESP_ERR_TIMEOUT',cursor()),
        ('cancel-in-read','ESP_ERR_INVALID_STATE',cursor()),('legacy-crc','ESP_ERR_INVALID_CRC',cursor()[:-1]+bytes([cursor()[-1]^1]))]:
        spec=add(name,error,legacy=legacy);spec['values'][KEYS[0]]=None
    for name,error in [('normal','ESP_ERR_INVALID_STATE'),('non-owner','ESP_ERR_INVALID_STATE'),
        ('preservation','ESP_ERR_INVALID_STATE'),('future-schema','ESP_ERR_INVALID_STATE'),('unmounted','ESP_ERR_INVALID_STATE'),
        ('temp-lease','ESP_ERR_INVALID_STATE'),('pack-lease','ESP_ERR_INVALID_STATE'),('expired','ESP_ERR_TIMEOUT'),
        ('cancelled','ESP_ERR_INVALID_STATE'),('invalid-id','ESP_ERR_INVALID_ARG'),('no-deadline','ESP_ERR_INVALID_ARG'),
        ('read-nvs-error','ESP_FAIL'),('lookup-nvs-error','ESP_FAIL'),('disappeared-nvs','ESP_ERR_NVS_NOT_FOUND'),
        ('cache-drift','ESP_ERR_INVALID_STATE'),('cancel-after-nvs','ESP_ERR_INVALID_STATE'),('deadline-after-nvs','ESP_ERR_TIMEOUT'),
        ('deadline-in-sha','ESP_ERR_TIMEOUT'),('cancel-in-sha','ESP_ERR_INVALID_STATE')]:add(name,error)
    add('invalid-mode','ESP_ERR_INVALID_ARG',mode=7)
    add('mutate-request');add('reentry');add('reentry-after-sha');add('sha-faults')
    for name,size in [('zero',0),('short',51),('long',53),('oversize',65)]:
        spec=add('nvs-size-'+name,'ESP_ERR_INVALID_SIZE');spec['values'][KEYS[0]]=('hex2bin',b'R'*size)
    spec=add('nvs-type','ESP_ERR_NVS_TYPE_MISMATCH');spec['values'][KEYS[0]]=('string','opaque')
    for name,offset in [('magic',0),('version',4),('paused',6),('embedded-nul',8),('uuid',9),('reserved',45),('crc',48),('unselected-crc',48)]:
        value=bytearray(cursor());value[offset]^=1
        if name=='paused':value[6]=2
        if name=='embedded-nul':value[8]=0
        if name=='uuid':value[9]=ord('g')
        if name!='crc' and name!='unselected-crc':struct.pack_into('<I',value,48,crc(value[:48]))
        spec=add('nvs-'+name,'ESP_ERR_INVALID_RESPONSE' if name in ('embedded-nul','uuid','reserved') else 'ESP_ERR_INVALID_CRC')
        spec['values'][KEYS[6 if name=='unselected-crc' else 0]]=('hex2bin',bytes(value))
    return result


def expected_fingerprint(spec):
    mode=spec['mode'];scope=0 if spec['name']=='zero-generation' else 0xffffffff if spec['name']=='max-generation' else 17
    raw=bytearray(b'WQN-R08-WORD-CONTEXT-1')
    def number(n):raw.extend(struct.pack('<Q',n))
    number(mode);raw.extend(SID.encode()+b'\0');number(scope)
    for n in [1,1,spec['scope'],0,0,0,0]:number(n)
    for key in KEYS:
        value=spec['values'][key];data=value[1] if value is not None else b''
        for n in [value is not None,len(data),len(data)]:number(n)
        raw.extend(data.ljust(64,b'\0'))
    checked=spec['values'][KEYS[mode]] is None
    found=checked and isinstance(spec['legacy'],bytes)
    number(checked);number(found);raw.extend(spec['legacy'] if found else b'\0'*52)
    return hashlib.sha256(raw).hexdigest()


def build(directory, mutation):
    sdk=directory/'sdk';build_sdk(IDF,sdk)
    headers=directory/'headers';(headers/'services').mkdir(parents=True);(headers/'mbedtls').mkdir()
    (headers/'services/storage_service.h').write_text('#pragma once\nnamespace wqn::services {bool IsStorageServiceTask();}\n')
    (headers/'esp_timer.h').write_text('#pragma once\n#include <cstdint>\nint64_t esp_timer_get_time();\n')
    (headers/'esp_spiffs.h').write_text('#pragma once\nbool esp_spiffs_mounted(const char*);\n')
    (headers/'esp_heap_caps.h').write_text('#pragma once\n#include <cstdlib>\nconstexpr unsigned MALLOC_CAP_SPIRAM=1;\ninline void* heap_caps_malloc(size_t n,unsigned){return std::malloc(n);}\ninline void heap_caps_free(void* p){std::free(p);}\n')
    (headers/'mbedtls/sha256.h').write_text(SHA)
    source=(ROOT/'main/storage.cpp').read_text();word=(ROOT/'main/word_study_store.cpp').read_text()
    inspect=function(source,'esp_err_t InspectWordRecoveryNvsOnStorageOwner(')
    cursor_functions='\n'.join(function(word,sig) for sig in ['bool IsRetainedWordSessionId(','esp_err_t DecodeRetainedWordCursor('])
    runtime=(ROOT/'main/runtime/recovery_word_context.cpp').read_text()
    parts={'inspect':inspect,'cursor':cursor_functions,'runtime':runtime}
    if mutation:
        part,old,new=MUTATIONS[mutation]
        if parts[part].count(old)!=1:raise RuntimeError('Word context mutation boundary drift')
        parts[part]=parts[part].replace(old,new)
    bridge=(ROOT/'scripts/testdata/nvs_storage_core.cpp').read_text().split('\nnamespace business {',1)[0]
    bridge=bridge.replace('@@TYPED_HEADER@@','#include "runtime/nvs_typed_value.h"').replace('typed-nvs:','word-context:')
    bridge=bridge.replace('unsigned next_handle=1,','unsigned readwrite_opens=0;\nunsigned next_handle=1,')
    if bridge.count('++opens;uint8_t ns=0;')!=1:raise RuntimeError('SDK dispatch boundary drift')
    bridge=bridge.replace('++opens;uint8_t ns=0;','++opens;if(mode!=NVS_READONLY)++readwrite_opens;uint8_t ns=0;')
    fixture=(ROOT/'scripts/testdata/recovery_word_context.cpp').read_text()
    for marker,value in {'@@BRIDGE@@':bridge,'@@HANDLE@@':function(source,'struct NvsHandle {')+';',
        '@@INSPECT@@':parts['inspect'],'@@CRC@@':function(word,'uint32_t Crc32('),
        '@@CURSOR_RECORD@@':function(word,'struct SessionCursorRecord {')+';',
        '@@CURSOR_CONSTANTS@@':'\n'.join(re.search(r'constexpr [^\n]+\b'+name+r' = [^\n]+;',word)[0] for name in ['kSessionCursorMagic','kSessionCursorVersion']),
        '@@CURSOR_FUNCTIONS@@':parts['cursor']}.items():
        if fixture.count(marker)!=1:raise RuntimeError('Word context fixture boundary drift '+marker)
        fixture=fixture.replace(marker,value)
    unit=directory/'fixture.cpp';unit.write_text(fixture);consumer=directory/'context.cpp';consumer.write_text(parts['runtime']);binary=directory/'native'
    flags=['-std=c++17','-O1','-g','-Wall','-Wextra','-Werror','-fno-pie','-fsanitize=address,undefined',
           '-fno-sanitize-recover=all','-fno-omit-frame-pointer','-ffunction-sections','-fdata-sections',
           '-DWQN_WORD_STUDY_SCHEMA_SHA256="host"','-DWQN_DEVICE_CONTROL_SCHEMA_SHA256="host"',
           '-I'+str(headers),'-I'+str(sdk),'-I'+str(ROOT/'main'),'-I'+str(ROOT/'components/device_protocol/include'),
           *['-I'+str(IDF/p) for p in ['components/nvs_flash/src','components/nvs_flash/include',
                                      'components/nvs_flash/private_include','components/esp_common/include','components/esp_rom/include']]]
    subprocess.run(['g++',*flags,str(unit),str(consumer),str(ROOT/'main/runtime/storage_evidence_mode.cpp'),str(sdk/'crc.o'),
                    *[str(sdk/(name+'.o')) for name in CPP],'-no-pie','-Wl,--gc-sections',
                    *['-Wl,--wrap='+name for name in ['stat','fopen','fread','__fread_chk','fgetc','ferror','fclose']],'-lcrypto','-o',str(binary)],check=True,timeout=60)
    return binary


def main():
    parser=argparse.ArgumentParser(description=__doc__);parser.add_argument('--mutation',choices=MUTATIONS)
    parser.add_argument('--evidence-dir',type=Path);args=parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='wqn-word-recovery-context-') as temp:
        directory=Path(temp);binary=build(directory,args.mutation);results=[];total=0;failed=0
        for spec in cases():
            path=directory/spec['name'];path.mkdir();legacy=path/'legacy';legacy.mkdir()
            value=spec['legacy'];target=legacy/(STEMS[min(spec['mode'],6)]+'.cur')
            if isinstance(value,bytes):target.write_bytes(value)
            elif value=='directory':target.mkdir()
            elif value=='fifo':os.mkfifo(target)
            rows=[('key','type','encoding','value'),('wqn' if spec['namespace'] else 'other','namespace','','')]
            if spec['namespace']:
                if spec['scope'] is not None:rows.append(('word_deck_gen','data',*(spec['scope'] if isinstance(spec['scope'],tuple) else ('u64',str(spec['scope'])))))
                if spec['marker'] is not None:rows.append(('word_deck_chg','data',*spec['marker']))
                for key,value in spec['values'].items():
                    if value is not None:rows.append((key,'data',value[0],value[1].hex() if isinstance(value[1],bytes) else value[1]))
            csvpath=path/'source.csv';image=path/'nvs.bin'
            with csvpath.open('w') as output:csv.writer(output).writerows(rows)
            subprocess.run([IDF_PYTHON,str(IDF/'components/nvs_flash/nvs_partition_generator/nvs_partition_gen.py'),
                            'generate',str(csvpath),str(image),'0x4000','--version',str(spec.get('version',2))],check=True,timeout=30,stdout=subprocess.DEVNULL)
            before=hashlib.sha256(image.read_bytes()).hexdigest()
            files_before={p.name:p.read_bytes() for p in legacy.iterdir() if p.is_file()}
            done=subprocess.run([str(binary),spec['name'],str(image),str(legacy),str(spec['mode']),str(error_code(spec['error'])),
                                 str(spec['source']),str(int(spec['overlay'])),str(int(spec['paused']))],capture_output=True,text=True,timeout=30,
                                env={**os.environ,'ASAN_OPTIONS':'detect_leaks=1:halt_on_error=1','UBSAN_OPTIONS':'halt_on_error=1'})
            if done.stderr or done.returncode not in (0,1):raise RuntimeError('SDK context fixture infrastructure failure: '+done.stderr[:4000])
            print(done.stdout,end='',flush=True)
            match=re.search(r'Recovery Word context: (\d+) checks, (\d+) failures',done.stdout)
            if not match:raise RuntimeError('Word context fixture incomplete')
            checks,failures=map(int,match.groups());total+=checks;failed+=failures
            if before!=hashlib.sha256(image.read_bytes()).hexdigest() or files_before!={p.name:p.read_bytes() for p in legacy.iterdir() if p.is_file()}:
                raise RuntimeError('original source files changed')
            if not args.mutation and spec['error']=='ESP_OK':
                digest=re.search(r'context_fingerprint=([0-9a-f]{64})',done.stdout)
                if not digest or digest[1]!=expected_fingerprint(spec):raise RuntimeError('canonical fingerprint differs from independent Python encoding')
            results.append(dict(name=spec['name'],checks=checks,failures=failures,source_unchanged=True))
        if args.evidence_dir:
            args.evidence_dir.mkdir(mode=0o700,parents=True,exist_ok=True)
            (args.evidence_dir/'results.json').write_text(json.dumps(results,indent=2)+'\n')
            (args.evidence_dir/'sdk-source-pins.json').write_text(json.dumps(sdk_sources(IDF),indent=2)+'\n')
        print(f'Recovery Word context total: {len(results)} cases, {total} checks, {failed} failures; production/SDK; NOT HIL',flush=True)
        return 1 if failed else 0


if __name__=='__main__':raise SystemExit(main())
