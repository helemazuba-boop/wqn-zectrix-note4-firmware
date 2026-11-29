#!/usr/bin/env python3
"""Actual SDK NVS domain/default/pairing context, NOT HIL or server actor auth."""
from pathlib import Path
import argparse,csv,hashlib,os,re,subprocess,tempfile
from nvs_sdk_fixture import build as build_sdk,CPP
from test_nvs_storage_core import IDF,IDF_PYTHON
from test_outbox_forensics import function
from test_recovery_word_context import error_code
ROOT=Path(__file__).resolve().parents[1]
TOKEN='aB12'*16;DECK='11111111-1111-1111-1111-111111111111'
MUTATIONS={
 'readwrite':('nvs_open(WQN_NVS_NAMESPACE,NVS_READONLY,','nvs_open(WQN_NVS_NAMESPACE,NVS_READWRITE,'),
 'prefix-only':("||std::memchr(raw,0,measured-1)!=nullptr",''),
 'erase-secret-wipe':('for(size_t i=0;i<bytes.size();++i)p[i]=0;','for(size_t i=0;i<bytes.size();++i)(void)p[i];'),
 'ignore-pack-lease':('runtime::HasActivePackStreamPath())','false)'),
 'token-error-as-absence':('result=text(WQN_NVS_ACCESS_TOKEN_KEY,token.bytes.data(),token.bytes.size(),&found);\n    if(result!=ESP_OK)return fail(result);','result=text(WQN_NVS_ACCESS_TOKEN_KEY,token.bytes.data(),token.bytes.size(),&found);\n    if(result!=ESP_OK)found=false;'),
 'truncate-generation':('output->scope_generation=generation;','output->scope_generation=static_cast<uint32_t>(generation);'),
 'allocate-in-reader':('output->namespace_found=true;','std::string unintended(512,char(120));volatile char observed=unintended[0];(void)observed;\n    output->namespace_found=true;'),
 'allocate-nothrow-in-reader':('output->namespace_found=true;','void* unintended=::operator new(512,std::nothrow);::operator delete(unintended,std::nothrow);\n    output->namespace_found=true;'),
}
def cases():
 rows=[]
 def add(name='positive',error='ESP_OK',word=True,token=('string',TOKEN),deck=('string',DECK),scope=('u64','17'),marker=None,namespace=True,**kw):
  d=dict(name=name,error=error,word=word,token=token,deck=deck,scope=scope,marker=marker,namespace=namespace);d.update(kw);rows.append(d)
 add();add('note',word=False);add('legacy-sdk-v1',version=1)
 add('all-missing',deck=None);add('all-empty',deck=('string',''));add('namespace-absent',namespace=False)
 add('token-absent',token=None);add('token-empty','ESP_ERR_INVALID_RESPONSE',token=('string',''))
 for name,value,error in [('short','a'*63,'ESP_ERR_INVALID_RESPONSE'),('long','a'*65,'ESP_ERR_INVALID_SIZE'),('zero','a'*30+'\0'+'a'*33,'ESP_ERR_INVALID_SIZE'),('bad-hex','g'*64,'ESP_ERR_INVALID_RESPONSE'),('space',' '+'a'*63,'ESP_ERR_INVALID_RESPONSE')]:add('token-'+name,error,token=('string',value))
 add('token-u32','ESP_ERR_NVS_TYPE_MISMATCH',token=('u32','0'))
 for name,value,error in [('short','x','ESP_ERR_INVALID_RESPONSE'),('long','x'*37,'ESP_ERR_INVALID_SIZE'),('bad-uuid','g'*36,'ESP_ERR_INVALID_RESPONSE'),('zero','1'*10+'\0'+'1'*25,'ESP_ERR_INVALID_SIZE')]:add('deck-'+name,error,deck=('string',value))
 add('deck-u32','ESP_ERR_NVS_TYPE_MISMATCH',deck=('u32','0'))
 add('deck-hidden-suffix','ESP_ERR_INVALID_SIZE',deck=('string','\0'+DECK[:32]))
 add('note-ignores-word-types',word=False,deck=('u32','3'),scope=('string','broken'),marker=('u32','5'))
 for name,value in [('zero','0'),('max','4294967295'),('wide','4294967296'),('full','18446744073709551615')]:add('generation-'+name,scope=('u64',value))
 add('generation-missing',scope=None);add('generation-type','ESP_ERR_NVS_TYPE_MISMATCH',scope=('u32','0'))
 add('marker-present',marker=('string','18|'+DECK));add('marker-empty',marker=('string',''));add('marker-type','ESP_ERR_NVS_TYPE_MISMATCH',marker=('u32','1'))
 for name,error in [('normal','ESP_ERR_INVALID_STATE'),('non-owner','ESP_ERR_INVALID_STATE'),('preservation','ESP_ERR_INVALID_STATE'),('future-schema','ESP_ERR_INVALID_STATE'),('unmounted','ESP_ERR_INVALID_STATE'),('temp-lease','ESP_ERR_INVALID_STATE'),('pack-lease','ESP_ERR_INVALID_STATE'),('lookup-default','ESP_FAIL'),('read-default','ESP_FAIL'),('gone-default','ESP_ERR_NVS_NOT_FOUND'),('lookup-token','ESP_FAIL'),('read-token','ESP_FAIL'),('gone-token','ESP_ERR_NVS_NOT_FOUND'),('sha-error','ESP_FAIL'),('token-size-drift','ESP_ERR_INVALID_SIZE'),('token-unterminated','ESP_ERR_INVALID_SIZE')]:add(name,error)
 add('unrelated-wifi')
 return rows

def build(folder,mutation=None):
 sdk=folder/'sdk';build_sdk(IDF,sdk)
 headers=folder/'headers';(headers/'services').mkdir(parents=True);(headers/'mbedtls').mkdir()
 (headers/'services/storage_service.h').write_text('#pragma once\nnamespace wqn::services {bool IsStorageServiceTask();}\n')
 (headers/'mbedtls/sha256.h').write_text('''#pragma once
#include <cstddef>
#include <openssl/evp.h>
bool HashFault();
inline int mbedtls_sha256(const unsigned char* bytes,size_t size,unsigned char* output,int){unsigned n=0;return !HashFault()&&EVP_Digest(bytes,size,output,&n,EVP_sha256(),nullptr)==1&&n==32?0:-1;}
''')
 source=(ROOT/'main/storage.cpp').read_text();body=function(source,'esp_err_t InspectStorageRecoveryDomainContextOnOwner(')
 if mutation:
  old,new=MUTATIONS[mutation]
  if body.count(old)!=1:raise RuntimeError('context mutation boundary drift')
  body=body.replace(old,new)
 wipe='for(size_t i=0;i<bytes.size();++i)'+('(void)p[i];' if mutation=='erase-secret-wipe' else 'p[i]=0;')
 assert body.count(wipe)==1
 body=body.replace(wipe,wipe+'ObserveWiped(bytes.data(),bytes.size());')
 bridge=(ROOT/'scripts/testdata/nvs_storage_core.cpp').read_text().split('\nnamespace business {',1)[0]
 bridge=bridge.replace('@@TYPED_HEADER@@','#include "runtime/nvs_typed_value.h"')
 # Only SDK/handle-dispatch allocations are excluded, never application calls.
 bridge=bridge.replace('namespace {\nstd::array', 'extern bool measuring;\nstruct PortAllocations;\nvoid CheckDestination(const void*,size_t);\nextern std::string scenario;\nextern unsigned nonzero_secret_reads;\nstruct PortAllocations {bool saved=measuring;PortAllocations(){measuring=false;}~PortAllocations(){measuring=saved;}};\nnamespace {\nstd::array',1)
 bridge=bridge.replace('unsigned next_handle=1,','unsigned readwrite_opens=0;\nunsigned next_handle=1,')
 bridge=bridge.replace('++opens;uint8_t ns=0;','PortAllocations allocations;\n    ++opens;if(mode!=NVS_READONLY)++readwrite_opens;uint8_t ns=0;')
 bridge=bridge.replace('void nvs_close(nvs_handle_t handle) {','void nvs_close(nvs_handle_t handle) {PortAllocations allocations;')
 bridge=bridge.replace('++finds;if(lookup_fault','PortAllocations allocations;\n    ++finds;if(lookup_fault')
 bridge=bridge.replace('const auto err=read_error(key);if(err!=ESP_OK)return err;','PortAllocations allocations;CheckDestination(out,out?sizeof(T):0);\n    const auto err=read_error(key);if(err!=ESP_OK)return err;',1)
 marker='esp_err_t variable(nvs_handle_t handle,const char* key,void* out,size_t* size,nvs::ItemType type) {'
 bridge=bridge.replace(marker,marker+'\n    PortAllocations allocations;CheckDestination(out,out?*size:0);')
 bridge=bridge.replace('if(result==ESP_OK)*size=required;','''if(result==ESP_OK){*size=required;
        if(std::strcmp(key,"access_token")==0){
            ++nonzero_secret_reads;
            if(scenario=="token-size-drift")--*size;
            if(scenario=="token-unterminated"&&required)static_cast<char*>(out)[required-1]='x';
        }
    }''')
 bridge=bridge.replace('std::printf("%s typed-nvs: %s\\n",good?"PASS":"FAIL",label);','if(!good)std::printf("FAIL domain-context: %s\\n",label);')
 fixture=(ROOT/'scripts/testdata/recovery_domain_context.cpp').read_text()
 fixture=fixture.replace('struct PortAllocations {bool saved=measuring;PortAllocations(){measuring=false;}~PortAllocations(){measuring=saved;}};','')
 for mark,value in {'@@BRIDGE@@':bridge,'@@HANDLE@@':function(source,'struct NvsHandle {')+';','@@DECK_VALIDATOR@@':function(source,'bool IsDeckScopeId('),'@@INSPECT@@':body}.items():
  assert fixture.count(mark)==1;fixture=fixture.replace(mark,value)
 unit=folder/'context.cpp';unit.write_text(fixture);binary=folder/'native'
 flags=['-std=c++17','-O1','-g','-Wall','-Wextra','-Werror','-fno-pie','-fsanitize=address,undefined','-fno-sanitize-recover=all','-fno-omit-frame-pointer','-ffunction-sections','-fdata-sections','-DWQN_WORD_STUDY_SCHEMA_SHA256="host"','-DWQN_DEVICE_CONTROL_SCHEMA_SHA256="host"','-I'+str(headers),'-I'+str(sdk),'-I'+str(ROOT/'main'),'-I'+str(ROOT/'components/device_protocol/include'),*['-I'+str(IDF/p) for p in ['components/nvs_flash/src','components/nvs_flash/include','components/nvs_flash/private_include','components/esp_common/include','components/esp_rom/include']]]
 subprocess.run(['g++',*flags,str(unit),str(ROOT/'main/runtime/storage_evidence_mode.cpp'),str(ROOT/'scripts/testdata/session_allocation_monitor.cpp'),str(sdk/'crc.o'),*[str(sdk/(name+'.o')) for name in CPP],'-no-pie','-Wl,--gc-sections','-lcrypto','-o',str(binary)],check=True,timeout=60)
 return binary

def main():
 parser=argparse.ArgumentParser(description=__doc__);parser.add_argument('--mutation',choices=MUTATIONS);args=parser.parse_args();total=failed=0
 with tempfile.TemporaryDirectory(prefix='wqn-domain-context-') as temporary:
  folder=Path(temporary);binary=build(folder,args.mutation)
  for spec in cases():
   path=folder/spec['name'];path.mkdir();csvfile=path/'source.csv';image=path/'nvs.bin'
   rows=[('key','type','encoding','value'),('wqn' if spec['namespace'] else 'other','namespace','','')]
   if spec['namespace']:
    for key,field in [('access_token','token'),('word_deck','deck'),('word_deck_gen','scope'),('word_deck_chg','marker')]:
     if spec[field] is not None:rows.append((key,'data',*spec[field]))
   with csvfile.open('w') as output:csv.writer(output).writerows(rows)
   subprocess.run([IDF_PYTHON,str(IDF/'components/nvs_flash/nvs_partition_generator/nvs_partition_gen.py'),'generate',str(csvfile),str(image),'0x4000','--version',str(spec.get('version',2))],check=True,timeout=30,stdout=subprocess.DEVNULL)
   before=hashlib.sha256(image.read_bytes()).hexdigest();token=spec['token'][1] if spec['token'] and spec['namespace'] else ''
   pairing=spec['namespace'] and spec['token'] is not None;deck=spec['namespace'] and spec['word'] and spec['deck'] is not None
   scope=spec['namespace'] and spec['word'] and spec['scope'] is not None
   marker=spec['namespace'] and spec['word'] and spec['marker'] is not None
   # These independent expectations check the observed values, not just their
   # printed presence. Error cases deliberately carry no consumable values.
   complete=spec['error']=='ESP_OK'
   done=subprocess.run([str(binary),spec['name'],str(image),str(int(spec['word'])),str(error_code(spec['error'])),str(int(pairing)),str(int(deck)),hashlib.sha256(token.encode()).hexdigest(),str(int(spec['namespace'])),spec['deck'][1] if deck and complete else '',str(int(scope)),spec['scope'][1] if scope and complete else '0',str(int(marker)),str(len(spec['marker'][1].encode())+1) if marker and complete else '0'],text=True,capture_output=True,timeout=20,env={**os.environ,'ASAN_OPTIONS':'detect_leaks=1:halt_on_error=1','UBSAN_OPTIONS':'halt_on_error=1'})
   print('CASE',spec['name'],flush=True)
   print(done.stdout,end='',flush=True)
   if done.stderr or done.returncode not in (0,1):raise RuntimeError('domain context infrastructure: '+done.stderr[:2000])
   match=re.search(r'Recovery domain context: (\d+) checks, (\d+) failures;',done.stdout)
   if not match:raise RuntimeError('context assertions incomplete')
   total+=int(match[1]);failed+=int(match[2]);assert hashlib.sha256(image.read_bytes()).hexdigest()==before
 print(f'Recovery domain context total: {len(cases())} cases, {total} checks, {failed} failures; actual SDK NVS/read-only/token wipe; NOT HIL')
 return 1 if failed else 0
if __name__=='__main__':raise SystemExit(main())
