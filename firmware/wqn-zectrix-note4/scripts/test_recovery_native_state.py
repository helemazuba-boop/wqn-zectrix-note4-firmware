#!/usr/bin/env python3
"""Joint native recovery source/context/replay; explicit NVS/VFS ports, NOT HIL."""
from pathlib import Path
import argparse,hashlib,json,os,re,subprocess,tempfile
from test_recovery_session_source import ROOT,build
from test_outbox_forensics import function
MUTATIONS={
 'skip-overlay':('if(s.word_context.overlay_present)replayed->paused=s.word_context.paused;','/* wrong: discard authoritative pause */'),
 'skip-recheck':('if(before!=after)return fail(ESP_ERR_INVALID_STATE);','if(false && before!=after)return fail(ESP_ERR_INVALID_STATE);'),
 'omit-primary-fingerprint':('source(state.session_source.primary);','/* wrong: omit original primary */'),
 'borrow-request':('const auto retained=request;','const auto& retained=request;'),
 'borrow-budget':('const auto retained_budget=budget;','const auto& retained_budget=budget;'),
 'allow-reentry':('if(g_reading.test_and_set(std::memory_order_acquire))return ESP_ERR_INVALID_STATE;','if(false && g_reading.test_and_set(std::memory_order_acquire))return ESP_ERR_INVALID_STATE;'),
 'ignore-pairing':('!context->pairing_binding_found','false'),
 'ignore-context-complete':('!context->read_complete','false'),
 'allocate-in-state':('s.domain=retained.domain;','s.domain=retained.domain;std::string unintended(512,char(120));volatile char observed=unintended[0];(void)observed;'),
 'skip-material-policy':('error=word?(verify_descriptor?ValidateRecoveryLocalWordMaterial(*s.word,s.journal,replay_budget,&s.material_policy):\n        ValidateRecoveryWordMaterial(*s.word,s.journal,replay_budget,&s.material_policy)):\n        ValidateRecoveryNoteMaterial(*s.note,s.journal,replay_budget,&s.material_policy);\n    if(error!=ESP_OK)return fail(error);\n    if(!s.material_policy.session_policy_complete || !s.material_policy.observation_policy_complete)return fail(ESP_ERR_INVALID_STATE);','s.material_policy.session_policy_complete=s.material_policy.observation_policy_complete=true;'),
}

def build_joint(folder,mutation=None,fixture_source=None,transforms=None,port_transform=None,extra_wraps=(),extra_sources=()):
 data=ROOT/'scripts/testdata';meta=json.loads((data/'journal_native_baseline.json').read_text());oracle=[]
 assert meta['commit']=='b3ce42a7e9f4601675ff6d4a640bd3ec78687530'
 for name,pin in meta['dependencies'].items():
  if hashlib.sha256((ROOT/name).read_bytes()).hexdigest()!=pin:raise RuntimeError('record producer dependency changed: '+name)
 sdk=Path(os.environ.get('IDF_PATH','/home/unknow/esp/esp-idf-v5.5'))
 for name,pin in meta['SDK_dependencies'].items():
  if hashlib.sha256((sdk/name).read_bytes()).hexdigest()!=pin:raise RuntimeError('record producer SDK changed: '+name)
 # The frozen producers are independent of the new state assembler.
 for name,info in meta['files'].items():
  path=data/name
  if hashlib.sha256(path.read_bytes()).hexdigest()!=info['fixture_sha256']:raise RuntimeError('frozen record producer changed')
  oracle.append(path)
 sources=[]
 (folder/'journal_native_oracle.h').write_text((data/'journal_native_oracle.h').read_text())
 for name in ['recovery_native_state','recovery_journal','recovery_journal_source','recovery_word_context','recovery_material_policy','recovery_pack_source','recovery_content_binding','recovery_descriptor_binding','recovery_word_traversal','recovery_candidate','recovery_candidate_checkpoint','recovery_reconstructed_candidate']:
  text=(ROOT/'main/runtime'/(name+'.cpp')).read_text()
  if transforms:text=transforms(name,text)
  if name=='recovery_native_state' and mutation:
   old,new=MUTATIONS[mutation]
   if text.count(old)!=1:raise RuntimeError('native state mutation boundary drift')
   text=text.replace(old,new)
  path=folder/(name+'.cpp');path.write_text(text);sources.append(path)
 source=(ROOT/'main/word_study_store.cpp').read_text()
 cursor='''#include <algorithm>
#include <cstring>
#include "word_study_store.h"
#include "esp_rom_crc.h"
namespace {
'''+function(source,'uint32_t Crc32(')+'\n'+function(source,'struct SessionCursorRecord {')+';\n'+'\n'.join(re.search(r'constexpr [^\n]+\b'+n+r' = [^\n]+;',source)[0] for n in ['kSessionCursorMagic','kSessionCursorVersion'])+'\n}\nnamespace wqn {\n'+function(source,'bool IsRetainedWordSessionId(')+'\n'+function(source,'esp_err_t DecodeRetainedWordCursor(')+'\n}\n'
 path=folder/'cursor.cpp';path.write_text(cursor);sources.append(path)
 # Target injected faults at a selected source in the joint operation.
 fixture=(data/'recovery_session_source.cpp').read_text()
 fixture=fixture.replace('bool Inject(const std::string& path){return path==(target=="B"?backup:primary);}', 'extern std::string fault_path;\nbool Inject(const std::string& path){return path==(fault_path.empty()?(target=="B"?backup:primary):fault_path);}')
 (folder/'source_ports.cpp').write_text(port_transform(fixture) if port_transform else fixture)
 fixture=folder/'fixture.cpp';fixture.write_text(fixture_source or (data/'recovery_native_state.cpp').read_text())
 # Stage/repair integration is exercised in test_recovery_candidate_stage.py.
 (folder/'stage_link.cpp').write_text('#include "runtime/recovery_candidate_stage.h"\n'
   'namespace wqn::runtime { esp_err_t RecheckRecoveryCandidateStageOnOwner(const RecoveryCandidateStage&,'
   'const RecoveryCandidateBudget&,const RecoveryCandidateSink*) { return ESP_ERR_INVALID_STATE; } }\n')
 sources.append(folder/'stage_link.cpp')
 # Content binding uses the actual SDK DOM parser even when a particular
 # fixture exercises only the existing material/native-only entry.
 cjson=sdk/'components/json/cJSON';(folder/'cJSON.h').write_bytes((cjson/'cJSON.h').read_bytes())
 subprocess.run(['gcc','-std=c11','-O1','-g','-fsanitize=address,undefined','-fno-sanitize-recover=all','-fno-pie','-c',str(cjson/'cJSON.c'),'-o',str(folder/'json.o')],check=True,timeout=30)
 return build(folder,None,fixture,[*sources,*oracle,folder/'json.o',*extra_sources],extra_wraps=extra_wraps)

def main():
 p=argparse.ArgumentParser(description=__doc__);p.add_argument('--mutation',choices=MUTATIONS);args=p.parse_args()
 with tempfile.TemporaryDirectory(prefix='wqn-native-state-') as temporary:
  folder=Path(temporary);binary=build_joint(folder,args.mutation);storage=folder/'storage';storage.mkdir()
  done=subprocess.run([str(binary),str(storage)],capture_output=True,text=True,timeout=45,env={**os.environ,'ASAN_OPTIONS':'detect_leaks=1:halt_on_error=1','UBSAN_OPTIONS':'halt_on_error=1'})
  print(done.stdout,end='',flush=True)
  if done.stderr or done.returncode not in (0,1):raise RuntimeError('joint state infrastructure: '+done.stderr[:3500])
  if not re.search(r'Recovery native state: \d+ cases, \d+ checks, \d+ failures; production source/context/replay, NVS/VFS ports; NOT HIL',done.stdout):raise RuntimeError('native state assertions incomplete')
  return done.returncode
if __name__=='__main__':raise SystemExit(main())
