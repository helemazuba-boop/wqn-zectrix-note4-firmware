#!/usr/bin/env python3
"""Full real pinned universe/immutable round/segment/replay vs frozen native producer; NOT HIL."""
import argparse,hashlib,json,os,re,subprocess,tempfile
from pathlib import Path
from test_outbox_forensics import function
from test_recovery_native_state import ROOT,build_joint
from test_recovery_local_state import local_ports
from test_recovery_descriptor_source import oracle as descriptor_oracle
from test_recovery_eligibility_source import oracle as eligibility_oracle
MUTATIONS={
 'skip-total':('recovery_word_traversal','kept!=descriptor.total_count','false'),
 'wrong-start':('recovery_word_traversal','order[descriptor.start_index+i]','order[i]'),
 'skip-item-order':('recovery_word_traversal','View(item.item_id)!=row.id.data()','false'),
 'skip-global-duplicates':('recovery_word_traversal','if(LogicalUuid(rows[order[i-1]].id.data(),rows[order[i]].id.data())==0)','if(false && LogicalUuid(rows[order[i-1]].id.data(),rows[order[i]].id.data())==0)'),
 'raw-word-case':('recovery_word_traversal','const auto u=std::tolower(x),v=std::tolower(y);','const auto u=x,v=y;'),
 'skip-sort-index':('recovery_word_traversal','if(x.sequence.sort_index!=y.sequence.sort_index)','if(false && x.sequence.sort_index!=y.sequence.sort_index)'),
 'skip-shuffle-rank':('recovery_word_traversal','if(u!=v)return u<v;','if(false && u!=v)return u<v;'),
 'skip-bitmap':('recovery_word_traversal',"row.eligible=eligibility->mastered_bitmap.data()[bit]=='0';",'row.eligible=true;'),
 'logical-itemset-order':('recovery_word_traversal','return std::strcmp(rows[a].id.data(),rows[b].id.data())<0;','return LogicalUuid(rows[a].id.data(),rows[b].id.data())<0;'),
 'skip-itemset-sha':('recovery_word_traversal','expected!=proof->item_set_sha256','false'),
 'skip-actor':('recovery_word_traversal','actor!=pairing','false'),
 'skip-round':('recovery_word_traversal','View(eligibility->round_id)!=View(d.seed)','false'),
 'skip-generation':('recovery_word_traversal','eligibility->deck_scope_generation!=descriptor.deck_scope_generation','false'),
 'skip-progress':('recovery_word_traversal','eligibility->progress_revision!=d.progress_revision','false'),
 'borrow-options':('recovery_native_state','const RecoveryWordTraversalOptions traversal_options=traversal?*traversal:RecoveryWordTraversalOptions{};','const RecoveryWordTraversalOptions* traversal_options=traversal;'),
 'omit-round-primary':('recovery_native_state','source(state.eligibility_source.primary);','/* wrong: omitted immutable round primary */'),
 'omit-universe-source-name':('recovery_native_state','bytes(pin.sha256.data(),pin.sha256.size());bytes(pack.source.selected_basename.data(),pack.source.selected_basename.size());','bytes(pin.sha256.data(),pin.sha256.size());/* wrong: omitted full universe source name */'),
 'borrow-binding-budget':('recovery_word_traversal','const auto budget=input;','const auto& budget=input;'),
 'allow-binding-reentry':('recovery_word_traversal','if(g_binding.test_and_set(std::memory_order_acquire))return ESP_ERR_INVALID_STATE;','if(false && g_binding.test_and_set(std::memory_order_acquire))return ESP_ERR_INVALID_STATE;'),
 'allocate-in-binding':('recovery_word_traversal','size_t total=0,selected_packs=0;','std::string unintended(512,char(120));volatile char observed=unintended[0];(void)observed;size_t total=0,selected_packs=0;'),
}
RECHECK_MUTATIONS={
 'skip-recheck-digest':('recovery_native_state','if(digest!=prior.sha256)return ESP_ERR_INVALID_CRC;',
                        'if(false && digest!=prior.sha256)return ESP_ERR_INVALID_CRC;'),
 'skip-recheck-primary':('recovery_native_state','if(source.backup){','if(false && source.backup){'),
 'skip-recheck-interrupted-primary':('recovery_native_state',
      'journal.role!=RecoveryJournalCopyRole::kPrimary && (error=recheck(journal.primary))!=ESP_OK',
      'journal.role==RecoveryJournalCopyRole::kBackup && (error=recheck(journal.primary))!=ESP_OK'),
 'skip-recheck-pack':('recovery_native_state','const auto status=RecheckRecoveryPackOnOwner(pack.requested_content,pack.source,budget);',
                      '(void)pack;const auto status=ESP_OK;'),
 'skip-recheck-pack-reopen':('recovery_pack_source','error=Read(path,retained_budget,&digest,&size);\n        if(error!=ESP_OK)return fail(error);\n        return digest==original.sha256',
                             'digest=original.sha256;size=original.bytes;\n        return digest==original.sha256'),
 'skip-recheck-nvs':('recovery_native_state','error=Fingerprint(state,context,word_context,&fingerprint);if(error!=ESP_OK)return fail(error);\n    if(fingerprint!=original.fingerprint)return fail(ESP_ERR_INVALID_STATE);',
                     '/* Wrong: skip comparing the live context to the original. */'),
}
def native_oracle():
 data=ROOT/'scripts/testdata';p=data/'traversal_native_baseline.cpp';meta=json.loads((data/'traversal_native_baseline.json').read_text())
 if meta['commit']!='3b86925b4811363706e1dae51909de6d9c7470ea' or hashlib.sha256(p.read_bytes()).hexdigest()!=meta['fixture_sha256']:raise RuntimeError('native traversal oracle changed')
 for name,pin in meta['dependencies'].items():
  if hashlib.sha256((ROOT/name).read_bytes()).hexdigest()!=pin:raise RuntimeError('native traversal dependency changed: '+name)
 return p
def transform(mutation,name,text):
 mutations={**MUTATIONS,**RECHECK_MUTATIONS}
 if mutation and name==mutations[mutation][0]:
  _,old,new=mutations[mutation]
  if text.count(old)!=1:raise RuntimeError('traversal mutation boundary drift')
  text=text.replace(old,new)
  if mutation=='borrow-options':text=text.replace('traversal_options.','traversal_options->')
  if mutation=='skip-actor':text=text.replace('const auto pairing=current_pairing;','[[maybe_unused]] const auto pairing=current_pairing;')
 return text
def traversal_ports(text):
 text=local_ports(text);old='||std::strncmp(path,"/storage/wl",11)==0';assert text.count(old)==1
 text=text.replace(old,old+'||std::strncmp(path,"/storage/we",11)==0')
 old='return std::malloc(size);';assert text.count(old)==1
 text=text.replace(old,'void* p=std::malloc(size);TrackHeap(p,size);return p;')
 old='void heap_caps_free(void* p){std::free(p);}';assert text.count(old)==1
 text=text.replace(old,'void heap_caps_free(void* p){TrackFree(p);std::free(p);}')
 anchor='void* heap_caps_malloc(size_t size,unsigned caps){';assert text.count(anchor)==1
 return text.replace(anchor,'void TrackHeap(void*,size_t);\nvoid TrackFree(void*);\n'+anchor)
def main():
 p=argparse.ArgumentParser(description=__doc__)
 p.add_argument('--mutation',choices=[*MUTATIONS,*RECHECK_MUTATIONS])
 p.add_argument('--source-recheck',action='store_true')
 a=p.parse_args();data=ROOT/'scripts/testdata'
 if a.mutation and a.source_recheck!=(a.mutation in RECHECK_MUTATIONS):
  p.error('mutation does not belong to the selected suite')
 with tempfile.TemporaryDirectory(prefix='wqn-traversal-state-') as temporary:
  folder=Path(temporary);content=folder/'content.cpp';content.write_text((data/'recovery_content_state.cpp').read_text().replace('@@NATIVE_FIXTURE@@',str(data/'recovery_native_state.cpp')))
  local=folder/'local.cpp';text=(data/'recovery_local_state.cpp').read_text().replace('@@CONTENT_FIXTURE@@',str(content));assert text.count('int main(')==1
  local.write_text(text.replace('int main(','int UnusedLocalMain('))
  fixture=(data/'recovery_word_traversal.cpp').read_text().replace('@@LOCAL_FIXTURE@@',str(local))
  # Preserve both frozen producer byte streams; isolate just the duplicate
  # UUID helper symbol in WQEL's original native module.
  ep=folder/'eligibility_oracle.cpp';ep.write_text('#define IsValidLocalSessionUuid NativeEligibilityIsValidLocalSessionUuid\n'+eligibility_oracle().read_text())
  policy=folder/'policy.cpp';policy.write_text('#include "device_protocol/word_study.h"\nnamespace wqn::protocol::word_study_v1 {\n'+function((ROOT/'components/device_protocol/word_study.cpp').read_text(),'const char* CandidatePolicyVersionName(')+'\n}\n')
  binary=build_joint(folder,fixture_source=fixture,transforms=lambda name,text:transform(a.mutation,name,text),port_transform=traversal_ports,extra_wraps=('opendir','readdir','closedir'),extra_sources=(descriptor_oracle(),ep,native_oracle(),policy))
  args=(['--source-recheck'] if a.source_recheck else [])+(['--quick'] if a.mutation else [])
  done=subprocess.run([str(binary),*args],capture_output=True,text=True,timeout=60,env={**os.environ,'ASAN_OPTIONS':'detect_leaks=1:halt_on_error=1','UBSAN_OPTIONS':'halt_on_error=1'})
  print(done.stdout,end='',flush=True)
  if done.stderr or done.returncode not in (0,1):raise RuntimeError('traversal infrastructure: '+done.stderr[:4000])
  pattern=(r'Recovery source recheck: \d+ cases, \d+ checks, \d+ failures; production Word/Note source, NVS/VFS ports; NOT HIL'
           if a.source_recheck else r'Recovery word traversal: \d+ cases, \d+ checks, \d+ failures; frozen native sequence/WQEL, real source/replay, NVS/VFS ports; NOT HIL')
  if not re.search(pattern,done.stdout):raise RuntimeError('traversal assertions incomplete')
  return done.returncode
if __name__=='__main__':raise SystemExit(main())
