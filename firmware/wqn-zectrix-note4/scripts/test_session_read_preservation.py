#!/usr/bin/env python3
"""Production session readers/recovery/AtomicWrite with libc faults and SDK CRC. NOT HIL."""
import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile

from test_outbox_forensics import function, section

ROOT=Path(__file__).resolve().parents[1]


def build(root,directory,domain,mutation=None):
    word=domain=='word'
    source=(root/'main'/('word_study_store.cpp' if word else 'note_store.cpp')).read_text()
    parts={name:function(source,name) for name in ['esp_err_t LoadSessionFile(',
        'esp_err_t LoadSessionSlotRaw(' if word else 'esp_err_t LoadSessionRaw(']}
    if mutation:
        choices={
            'allow-io-fallback':('outer','if (!recoverable(result)) return result;','if (false) return result;'),
            'ignore-read-error':('reader','std::ferror(file) != 0','false'),
            'ignore-close-error':('reader','const bool closed = std::fclose(file) == 0;','const bool closed = (std::fclose(file), true);'),
            'ignore-unknown-short':('reader','(!header_ok && !std::feof(file))','false'),
            'drop-backup-error':('outer','if (result == ESP_ERR_NOT_FOUND) return backup_result;',
                                 'if (result == ESP_ERR_NOT_FOUND) return result;'),
        }
        part,old,new=choices[mutation];signature='esp_err_t LoadSessionFile(' if part=='reader' else ('esp_err_t LoadSessionSlotRaw(' if word else 'esp_err_t LoadSessionRaw(')
        if parts[signature].count(old)<1:raise RuntimeError('session mutation boundary drift '+mutation)
        parts[signature]=parts[signature].replace(old,new)
    names=['kSessionMagic','kSessionSchemaVersion','kMaxSessionPayloadBytes','kMaxSessionCursorBytes','kRuntimeCompactAckThreshold']
    if not word:names+=['kMaxSnapshot','kMaxSessionItems','kSessionPath','kSessionTempPath','kSessionBackupPath']
    constants='\n'.join(re.search(r'^constexpr [^\n]+\b'+name+r'(?:\[\])? = [^\n]+;',source,re.M)[0] for name in names)
    if word:constants+='\n'+re.search(r'constexpr [^\n]+ kPersistedSessionModes\[\] = \{.*?\};',source,re.S)[0]
    codec='\n'.join(function(source,name) for name in ['uint32_t Crc32(','bool CopyFixedText(','bool FileExists('])
    codec+='\n'+section(source,'template <typename T>\nvoid AppendScalar(','\nesp_err_t AtomicWrite(')
    paths=''
    if word:paths=function(source,'struct SessionPaths {')+';\n'+function(source,'bool GetSessionPaths(')+'\nuint64_t g_session_mutation_generation=0;\n'
    functions='\n'.join([function(source,'esp_err_t AtomicWrite('),function(source,'esp_err_t SaveSessionRaw('),*parts.values()])
    if word:functions+='\n'+function(source,'esp_err_t LoadSessionRaw(')
    reconcile=['bool SetSessionCursorOrdinal(','void ReconcileSession(','bool SessionCoversRecords('] if word else ['void ReconcileSession(','void ReconcileSessionFromOutbox(']
    reconcile+=['esp_err_t CheckpointSessionFromOutbox(']
    if word:reconcile+=['esp_err_t CheckpointSessionsFromOutbox(']
    reconcile+=['esp_err_t MaybeCompactCachedOutbox(']
    fixture=(ROOT/'scripts/testdata/session_read_preservation.cpp').read_text()
    replacements={'@@HEADER@@':'#include "'+('word_study_store.h' if word else 'note_store.h')+'"',
        '@@DOMAIN@@':'Word' if word else 'Note','@@CONSTANTS@@':constants,
        '@@RECORDS@@':section(source,'#pragma pack(push, 1)\nstruct SessionHeader {','\n// Every public operation below' if word else '\n// Parsed journal cached'),
        '@@CODECS@@':codec,'@@PATHS@@':paths,'@@READWRITE@@':functions,'@@CHECKPOINT@@':'\n'.join(function(source,name) for name in reconcile),
        '@@ITEM_SCOPE@@':'std::snprintf(item.'+('deck_id' if word else 'notebook_id')+',sizeof(item.'+('deck_id' if word else 'notebook_id')+'),"33333333-3333-3333-3333-333333333333");',
        '@@OUTER_CALL@@':'error=LoadSessionSlotRaw(static_cast<wqn::protocol::word_study_v1::Mode>(mode),&output);' if word else 'error=LoadSessionRaw(&output);',
        '@@SET_PATHS@@':'SessionPaths paths;GetSessionPaths(static_cast<wqn::protocol::word_study_v1::Mode>(mode),&paths);primary=Map(paths.primary);backup=Map(paths.backup);temporary=Map(paths.temporary);' if word else
                         'primary=Map(kSessionPath);backup=Map(kSessionBackupPath);temporary=Map(kSessionTempPath);'}
    for marker,value in replacements.items():
        if fixture.count(marker)!=(2 if marker=='@@DOMAIN@@' else 1):raise RuntimeError('session fixture boundary drift '+marker)
        fixture=fixture.replace(marker,value)
    (directory/'unit.cpp').write_text(fixture)
    (directory/'sdkconfig.h').write_text('#pragma once\n')
    (directory/'esp_heap_caps.h').write_text('#pragma once\n#include <cstdlib>\nconstexpr unsigned MALLOC_CAP_SPIRAM=1;\ninline void* heap_caps_malloc(size_t n,unsigned){return std::malloc(n);}\ninline void heap_caps_free(void* p){std::free(p);}\n')
    sdk=Path(os.environ.get('IDF_PATH','/home/unknow/esp/esp-idf-v5.5'))
    flags=['-O1','-g','-Wall','-Wextra','-Werror','-fsanitize=address,undefined','-fno-sanitize-recover=all','-fno-omit-frame-pointer','-fno-pie']
    subprocess.run(['gcc',*flags,'-I'+str(sdk/'components/esp_rom/include'),'-c',str(sdk/'components/esp_rom/linux/esp_rom_crc.c'),'-o',str(directory/'crc.o')],check=True,timeout=30)
    binary=directory/'native'
    subprocess.run(['g++','-std=c++17',*flags,'-no-pie','-DWORD='+str(int(word)),
        '-DWQN_WORD_STUDY_SCHEMA_SHA256="host"','-DWQN_NOTE_STUDY_SCHEMA_SHA256="host"','-DWQN_DEVICE_CONTROL_SCHEMA_SHA256="host"',
        '-I'+str(directory),'-I'+str(root/'main'),'-I'+str(root/'components/device_protocol/include'),
        '-I'+str(sdk/'components/esp_common/include'),'-I'+str(sdk/'components/esp_rom/include'),
        str(directory/'unit.cpp'),str(directory/'crc.o'),'-o',str(binary),
        *['-Wl,--wrap='+name for name in ['fopen','fread','__fread_chk','fclose','fgetc','ferror','feof','stat','rename','remove']]],check=True,timeout=60)
    return binary


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--root',type=Path,default=ROOT)
    parser.add_argument('--mutation',choices=['allow-io-fallback','ignore-read-error','ignore-close-error','ignore-unknown-short','drop-backup-error'])
    args=parser.parse_args();failed=0;scenarios=checks=0
    for domain in ['word','note']:
        with tempfile.TemporaryDirectory(prefix='wqn-session-io-'+domain+'-') as temp:
            directory=Path(temp);binary=build(args.root,directory,domain,args.mutation)
            target=directory/'storage';target.mkdir()
            done=subprocess.run([str(binary),str(target)],capture_output=True,text=True,timeout=45,
                 env={**os.environ,'ASAN_OPTIONS':'detect_leaks=1:halt_on_error=1','UBSAN_OPTIONS':'halt_on_error=1'})
            print(done.stdout,end='',flush=True)
            if done.stderr or done.returncode not in (0,1):raise RuntimeError('session fixture infrastructure failure: '+done.stderr[:4000])
            match=re.search(r'Session read preservation: (\d+) scenarios, (\d+) checks, (\d+) failures',done.stdout)
            if not match:raise RuntimeError('session fixture assertions incomplete')
            count,n,errors=map(int,match.groups());scenarios+=count;checks+=n;failed+=errors
    print(f'Session read preservation total: {scenarios} scenarios, {checks} checks, {failed} failures; production/SDK; NOT HIL',flush=True)
    return 1 if failed else 0


if __name__=='__main__':raise SystemExit(main())
