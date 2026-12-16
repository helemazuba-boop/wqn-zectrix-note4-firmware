#!/usr/bin/env python3
"""Actual native Word/Note codecs + recovery source reader with POSIX faults. NOT HIL."""
import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile
import time
from test_outbox_forensics import function, section
from test_recovery_candidate import SHA

ROOT=Path(__file__).resolve().parents[1]
MUTATIONS={
 'ignore-hash':('runtime','proof->selected.sha256 != retained.expected_sha256','false'),
 'ignore-size':('runtime','proof->selected.size != retained.expected_bytes','false'),
 'allow-stale-backup':('runtime','if (!Corrupt(proof->primary))','if (false && !Corrupt(proof->primary))'),
 'ignore-close':('runtime','if (!file.Close())','if ((file.Close(), false))'),
 'io-as-corrupt':('runtime','if (primary.read_error != ESP_OK || !primary.bytes_read) return false;',
                  'if (primary.read_error != ESP_OK || !primary.bytes_read) return true;'),
 'borrow-request':('runtime','const RecoverySessionSourceRequest retained = request;',
                  'const RecoverySessionSourceRequest& retained = request;'),
 'borrow-budget':('runtime','const RecoverySessionSourceBudget retained_budget = budget;',
                 'const RecoverySessionSourceBudget& retained_budget = budget;'),
 'allow-future':('header','if (header.version > kSessionSchemaVersion || header.reserved != 0) return ESP_ERR_INVALID_STATE;',
                'if (header.reserved != 0) return ESP_ERR_INVALID_STATE;'),
 'ignore-canonical':('bounded','!canonical.matches()','false'),
 'allocate-in-decoder':('bounded','new (output) Bounded','std::string unintended(512, char(120)); volatile char observed = unintended[0]; (void)observed;\n    new (output) Bounded'),
}


def session_codecs(directory,mutation=None,source_transform=None):
 codecs=[]
 for stem,domain in [('word_study_store','Word'),('note_store','Note')]:
  word=domain=='Word';source=(ROOT/'main'/(stem+'.cpp')).read_text()
  if source_transform:source=source_transform(stem,source)
  names=['kSessionMagic','kSessionSchemaVersion','kMaxSessionPayloadBytes','kMaxSessionCursorBytes']
  if word:names+=['kLocalDescriptorMagic','kLocalDescriptorVersion','kLocalDescriptorMaxFileBytes','kLocalDescriptorHeaderBytes','kLocalDescriptorCrcOffset']
  if not word:names+=['kMaxSnapshot','kMaxSessionItems','kSessionPath','kSessionBackupPath']
  constants='\n'.join(re.search(r'^constexpr [^\n]+\b'+n+r'(?:\[\])? = [^\n]+;',source,re.M)[0] for n in names)
  parts=[function(source,'uint32_t Crc32('),
    section(source,'template <typename T>\nvoid AppendScalar(','\nesp_err_t AtomicWrite(')]
  if word:parts.extend([function(source,'struct SessionPaths {')+';',function(source,'bool GetSessionPaths('),
    function(source,'uint64_t ReadLe('),'template<class Descriptor>\n'+function(source,'bool LocalDescriptorSemanticsValid(')])
  # Include the ordinary production file reader as an independent parity check.
  parts.append(function(source,'esp_err_t LoadSessionFile('))
  exports='\n'.join(function(source,n) for n in [f'esp_err_t DecodeRetained{domain}SessionBytes(',
    f'size_t Retained{domain}SessionMaxBytes(',f'const char* Retained{domain}SessionPath('])
  header=function(source,'static esp_err_t ReadBoundedSessionPayload(')
  bounded=function(source,f'esp_err_t DecodeBoundedRetained{domain}SessionBytes(')
  if mutation and MUTATIONS[mutation][0] in ('header','bounded'):
   target,old,new=MUTATIONS[mutation]
   section_to_modify=header if target=='header' else bounded
   if section_to_modify.count(old)!=1:raise RuntimeError('bounded mutation boundary drift')
   if target=='header':header=header.replace(old,new)
   else:bounded=bounded.replace(old,new)
  exports+='\n'+header+'\n'+bounded+'\n'+function(source,f'esp_err_t MatchBoundedRetained{domain}SessionBytes(')
  if word:exports+='\n'+'\n'.join(function(source,n) for n in ['esp_err_t DecodeBoundedWordDescriptorBytes(','esp_err_t ValidateBoundedWordDescriptor(','size_t RetainedWordDescriptorMaxBytes('])
  codec='''#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>
#include <vector>
#include "'''+stem+'''.h"
#include "esp_rom_crc.h"
#include "runtime/bounded_session.h"
#include "runtime/bounded_word_descriptor.h"
#include "device_protocol/receipt_values.h"
namespace wqn {bool IsWordDeckScopeReady(){return true;} uint32_t GetDeckScopeGeneration(){return 7;}}
#define ESP_LOGW(...) do {} while(false)
namespace {
'''+constants+'\n'+function(source,'struct SessionHeader {')+';\n'+'\n'.join(parts)+'\n}\nnamespace wqn {\n'+exports+f'''
std::vector<uint8_t> Encode{domain}ForTest(const Persisted{domain}Session& s){{
 std::vector<uint8_t> payload;if(!EncodeSession(s,&payload))std::abort();
 SessionHeader h{{}};h.magic=kSessionMagic;h.version=kSessionSchemaVersion;h.payload_size=payload.size();h.payload_crc=Crc32(payload.data(),payload.size());
 std::vector<uint8_t> bytes(sizeof(h)+payload.size());std::memcpy(bytes.data(),&h,sizeof(h));std::memcpy(bytes.data()+sizeof(h),payload.data(),payload.size());return bytes;
}}
esp_err_t Ordinary{domain}ForTest(const char* path,Persisted{domain}Session* s){{return LoadSessionFile(path,s{', false' if word else ''});}}
}}\n'''
  # Unrelated outbox action helper in Note's contiguous codec section.
  if not word:codec=codec.replace(function(source,'bool ValidAction('),'')
  # Scope ports belong only to Word's translation unit.
  if not word:codec=codec.replace('namespace wqn {bool IsWordDeckScopeReady(){return true;} uint32_t GetDeckScopeGeneration(){return 7;}}','')
  if mutation and MUTATIONS[mutation][0]=='codecs':
   _,old,new=MUTATIONS[mutation]
   if codec.count(old)!=1:raise RuntimeError('codec mutation boundary drift')
   codec=codec.replace(old,new)
  f=directory/(domain+'.cpp');f.write_text(codec);codecs.append(str(f))
 return codecs


def compile_cached(directory, flags, sources, linker_flags):
    """Cache individual objects, then link the exact objects for this variant."""
    deadline = time.monotonic() + 90
    prefix_map = f'-ffile-prefix-map={directory}=.'
    flags = ['-I.' if flag == '-I'+str(directory) else flag for flag in flags]
    objects = []
    for index, source in enumerate(map(Path, sources)):
        name = str(source.relative_to(directory) if source.is_relative_to(directory) else source)
        if source.suffix in ('.o', '.a'):
            objects.append(name)
            continue
        output = f'unit-{index}.o'
        subprocess.run(
            ['ccache', 'g++', *flags, prefix_map, '-c', name, '-o', output],
            cwd=directory, check=True, timeout=max(0, deadline - time.monotonic()),
        )
        objects.append(output)
    subprocess.run(
        ['g++', *objects, *linker_flags], cwd=directory,
        check=True, timeout=max(0, deadline - time.monotonic()),
    )


def build(directory,mutation,fixture=None,extra_sources=(),extra_wraps=(),source_transform=None):
 sdk=Path(os.environ.get('IDF_PATH','/home/unknow/esp/esp-idf-v5.5'))
 headers={'sdkconfig.h':'#pragma once\n','esp_timer.h':'#pragma once\n#include <cstdint>\nint64_t esp_timer_get_time();\n',
  'esp_spiffs.h':'#pragma once\nbool esp_spiffs_mounted(const char*);\n',
  'services/storage_service.h':'#pragma once\nnamespace wqn::services {bool IsStorageServiceTask();}\n',
  'esp_heap_caps.h':'#pragma once\n#include <cstdlib>\nconstexpr unsigned MALLOC_CAP_SPIRAM=1, MALLOC_CAP_8BIT=2;\nvoid* heap_caps_malloc(size_t,unsigned);\nvoid heap_caps_free(void*);\n',
  'mbedtls/sha256.h':SHA}
 for name,text in headers.items():
  p=directory/name;p.parent.mkdir(parents=True,exist_ok=True);p.write_text(text)
 codecs=session_codecs(directory,mutation,source_transform)
 runtime=(ROOT/'main/runtime/recovery_session_source.cpp').read_text()
 if source_transform:runtime=source_transform('recovery_session_source',runtime)
 if mutation and MUTATIONS[mutation][0]=='runtime':
  _,old,new=MUTATIONS[mutation]
  if runtime.count(old)!=1:raise RuntimeError('runtime mutation boundary drift')
  runtime=runtime.replace(old,new)
 (directory/'runtime.cpp').write_text(runtime)
 eligibility=(ROOT/'main/runtime/bounded_word_eligibility.cpp').read_text()
 if source_transform:eligibility=source_transform('bounded_word_eligibility',eligibility)
 (directory/'eligibility.cpp').write_text(eligibility)
 flags=['-O1','-g','-Wall','-Wextra','-Werror','-fsanitize=address,undefined','-fno-sanitize-recover=all','-fno-omit-frame-pointer','-fno-pie']
 subprocess.run(['gcc',*flags,'-I'+str(sdk/'components/esp_rom/include'),'-c',str(sdk/'components/esp_rom/linux/esp_rom_crc.c'),'-o',str(directory/'crc.o')],check=True,timeout=30)
 binary=directory/'native'
 compile_flags=[
     '-std=c++17', *flags,
     '-DWQN_WORD_STUDY_SCHEMA_SHA256="host"', '-DWQN_NOTE_STUDY_SCHEMA_SHA256="host"',
     '-DWQN_DEVICE_CONTROL_SCHEMA_SHA256="host"', '-DWQN_PROBLEM_STUDY_SCHEMA_SHA256="host"',
     '-I'+str(directory), '-I'+str(ROOT/'main'), '-I'+str(ROOT/'components/device_protocol/include'),
     '-I'+str(sdk/'components/esp_common/include'), '-I'+str(sdk/'components/esp_rom/include'),
 ]
 sources=[
     *codecs, directory/'runtime.cpp', directory/'eligibility.cpp',
     fixture or ROOT/'scripts/testdata/recovery_session_source.cpp', *extra_sources,
     ROOT/'scripts/testdata/session_allocation_monitor.cpp', directory/'crc.o',
 ]
 linker_flags=[
     '-lcrypto', '-o', str(binary),
     *['-Wl,--wrap='+name for name in ['open','read','__read_chk','fstat','stat','close',*extra_wraps]],
 ]
 if os.environ.get('WQN_HOST_CCACHE') == '1':
     compile_cached(directory, compile_flags, sources, [*flags, '-no-pie', *linker_flags])
 else:
     subprocess.run(
         ['g++', *compile_flags, '-no-pie', *map(str, sources), *linker_flags],
         check=True, timeout=90,
     )
 return binary


def main():
 parser=argparse.ArgumentParser(description=__doc__);parser.add_argument('--mutation',choices=MUTATIONS);args=parser.parse_args()
 with tempfile.TemporaryDirectory(prefix='wqn-recovery-source-') as temp:
  directory=Path(temp);binary=build(directory,args.mutation);storage=directory/'storage';storage.mkdir()
  done=subprocess.run([str(binary),str(storage)],capture_output=True,text=True,timeout=45,
    env={**os.environ,'ASAN_OPTIONS':'detect_leaks=1:halt_on_error=1','UBSAN_OPTIONS':'halt_on_error=1'})
  print(done.stdout,end='',flush=True)
  if done.stderr or done.returncode not in (0,1):raise RuntimeError('source fixture infrastructure failure: '+done.stderr[:4000])
  if not re.search(r'Recovery session source: \d+ cases, \d+ checks, \d+ failures; production/SDK; NOT HIL',done.stdout):raise RuntimeError('source assertions incomplete')
  return done.returncode

if __name__=='__main__':raise SystemExit(main())
