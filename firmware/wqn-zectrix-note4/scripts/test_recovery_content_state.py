#!/usr/bin/env python3
"""Joint original native source/journal/content/replay; NVS/VFS ports, NOT HIL."""
import argparse,os,re,subprocess,tempfile
from pathlib import Path
from test_recovery_native_state import ROOT,build_joint
MUTATIONS={
 'skip-content-binding':('recovery_native_state','error=word?BindRecoveryWordContentOnOwner(*s.word,s.journal,retained_budget,&s.content_binding):\n            BindRecoveryNoteContentOnOwner(*s.note,s.journal,retained_budget,&s.content_binding);','error=ESP_OK;s.content_binding.content_complete=true;'),
 'omit-content-name':('recovery_native_state','bytes(pack.source.selected_basename.data(),pack.source.selected_basename.size());','/* wrong: selected actual source name omitted */'),
 'omit-candidates':('recovery_content_binding','const size_t candidate_count=r.items.size(),history_count=journal.source_observation_count();','const size_t candidate_count=0,history_count=journal.source_observation_count();'),
 'only-current-partitions':('recovery_content_binding','history_count=journal.source_observation_count()','history_count=journal.summary().pending+journal.summary().acknowledged+journal.summary().suspended'),
 'skip-covered-facts':('recovery_content_binding','id=Field(row->item_id(domain),37);','if(row->sequence(domain)<r.next_sequence){matches.get()[reference]=1;continue;}id=Field(row->item_id(domain),37);'),
 'allow-uuid-alias':('recovery_content_binding','if(id!=member->id.data())','if(false && id!=member->id.data())'),
 'ignore-candidate-scope':('recovery_content_binding','if(reference<candidate_count&&Scope(r.items[reference])!=scope)','if(false && reference<candidate_count&&Scope(r.items[reference])!=scope)'),
 'allow-cross-pack-duplicates':('recovery_content_binding','if(++matches.get()[reference]!=1)','if(++matches.get()[reference]==0)'),
 'ignore-missing-reference':('recovery_content_binding','if(matches.get()[reference]==0)','if(false && matches.get()[reference]==0)'),
 'borrow-request':('recovery_native_state','const auto retained=request;','const auto& retained=request;'),
 'borrow-budget':('recovery_native_state','const auto retained_budget=budget;','const auto& retained_budget=budget;'),
 'allow-reentry':('recovery_native_state','if(g_reading.test_and_set(std::memory_order_acquire))return ESP_ERR_INVALID_STATE;','if(false && g_reading.test_and_set(std::memory_order_acquire))return ESP_ERR_INVALID_STATE;'),
 'allocate-in-binding':('recovery_content_binding','proof->candidates=candidate_count;','std::string unintended(512,char(120));volatile char observed=unintended[0];(void)observed;proof->candidates=candidate_count;'),
 'binding-borrow-budget':('recovery_content_binding','const auto budget=input;','const auto& budget=input;'),
 'binding-allow-reentry':('recovery_content_binding','if(g_binding.test_and_set(std::memory_order_acquire))return ESP_ERR_INVALID_STATE;','if(false && g_binding.test_and_set(std::memory_order_acquire))return ESP_ERR_INVALID_STATE;'),
}
def transform(mutation,name,text):
 if mutation and name==MUTATIONS[mutation][0]:
  _,old,new=MUTATIONS[mutation]
  if mutation=='omit-content-name':
   from test_outbox_forensics import function
   block=function(text,'if(state.content_binding.content_complete){')
   if block.count(old)!=1:raise RuntimeError('content-only fingerprint mutation boundary drift')
   return text.replace(block,block.replace(old,new))
  if text.count(old)!=1:raise RuntimeError('content state mutation boundary drift')
  return text.replace(old,new)
 return text
def ports(text):
 old='||std::strcmp(path,"/storage/nout.bak")==0'
 assert text.count(old)==1
 text=text.replace(old,old+'||std::strncmp(path,"/storage/wp_",12)==0||std::strncmp(path,"/storage/np_",12)==0')
 anchor='extern "C" int __wrap_stat('
 text=text.replace(anchor,'void ContentOpened(const char*);\nvoid ContentReadFault(const std::string&,size_t,uint8_t*,size_t);\n'+anchor,1)
 old='const int fd=100+opens;handles.emplace(fd,Handle{path});'
 assert text.count(old)==1;text=text.replace(old,'ContentOpened(path);'+old)
 old='if(got!=0)std::memcpy(out,bytes.data()+h.offset,got);'
 assert text.count(old)==1;text=text.replace(old,old+'\n ContentReadFault(h.path,h.offset,static_cast<uint8_t*>(out),got);')
 return text
def main():
 p=argparse.ArgumentParser(description=__doc__);p.add_argument('--mutation',choices=MUTATIONS);args=p.parse_args()
 with tempfile.TemporaryDirectory(prefix='wqn-content-state-') as temporary:
  folder=Path(temporary)
  fixture=(ROOT/'scripts/testdata/recovery_content_state.cpp').read_text().replace('@@NATIVE_FIXTURE@@',str(ROOT/'scripts/testdata/recovery_native_state.cpp'))
  binary=build_joint(folder,fixture_source=fixture,transforms=lambda name,text:transform(args.mutation,name,text),port_transform=ports,extra_wraps=('opendir','readdir','closedir'))
  done=subprocess.run([str(binary),*(['--quick'] if args.mutation else [])],capture_output=True,text=True,timeout=60,env={**os.environ,'ASAN_OPTIONS':'detect_leaks=1:halt_on_error=1','UBSAN_OPTIONS':'halt_on_error=1'})
  print(done.stdout,end='',flush=True)
  if done.stderr or done.returncode not in (0,1):raise RuntimeError('content state infrastructure: '+done.stderr[:3500])
  if not re.search(r'Recovery content state: \d+ cases, \d+ checks, \d+ failures; production source/policy/pack/replay, NVS/VFS ports; NOT HIL',done.stdout):raise RuntimeError('content state assertions incomplete')
  return done.returncode
if __name__=='__main__':raise SystemExit(main())
