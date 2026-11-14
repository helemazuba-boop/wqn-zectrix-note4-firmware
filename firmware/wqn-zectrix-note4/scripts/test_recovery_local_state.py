#!/usr/bin/env python3
"""Joint descriptor/window/facts/content/replay binding; explicit NVS/VFS, NOT HIL."""
import argparse,os,re,subprocess,tempfile
from pathlib import Path
from test_recovery_native_state import ROOT,build_joint
from test_recovery_content_state import ports
from test_recovery_descriptor_source import oracle
MUTATIONS={
 'skip-original-policy':('recovery_descriptor_binding','error=ValidateRecoveryWordSessionPolicy(source,budget);if(error!=ESP_OK)return fail(error);','/* wrong: laundering an invalid original model */'),
 'ignore-config':('recovery_descriptor_binding','if(source.deck_scope_generation!=descriptor.deck_scope_generation','if(false && (source.deck_scope_generation!=descriptor.deck_scope_generation'),
 'ignore-window':('recovery_descriptor_binding','if(a.ordinal!=b.ordinal||View(a.item_id)!=View(b.item_id)||View(a.deck_id)!=View(b.deck_id))','if(false && (a.ordinal!=b.ordinal||View(a.item_id)!=View(b.item_id)||View(a.deck_id)!=View(b.deck_id)))'),
 'ignore-cursor':('recovery_descriptor_binding','!Cursor(View(r.cursor),end)','false'),
 'ignore-has-more':('recovery_descriptor_binding','r.has_more!=(end<d.items.size())','false'),
 'relative-position':('recovery_descriptor_binding','candidate->position=first+source.position;','candidate->position=source.position;'),
 'double-start-index':('recovery_descriptor_binding','candidate->position=first+source.position;','candidate->position=source.start_index+first+source.position;'),
 'omit-descriptor-primary':('recovery_native_state','source(state.descriptor_source.primary);','/* wrong: primary identity omitted */'),
 'borrow-pin':('recovery_native_state','const RecoveryDescriptorPin descriptor_pin=descriptor?*descriptor:RecoveryDescriptorPin{};','const RecoveryDescriptorPin* descriptor_pin=descriptor;'),
 'skip-descriptor-binding':('recovery_native_state','error=BindRecoveryWordDescriptor(*s.word,*s.descriptor,binding_budget,&expanded,&s.descriptor_binding);','error=ESP_ERR_INVALID_STATE;'),
 'binding-borrow-budget':('recovery_descriptor_binding','const auto budget=input;','const auto& budget=input;'),
 'binding-allow-reentry':('recovery_descriptor_binding','if(g_binding.test_and_set(std::memory_order_acquire))return ESP_ERR_INVALID_STATE;','if(false && g_binding.test_and_set(std::memory_order_acquire))return ESP_ERR_INVALID_STATE;'),
 'allocate-in-binding':('recovery_descriptor_binding','candidate->remote.items=d.items;','std::string unintended(512,char(120));volatile char observed=unintended[0];(void)observed;candidate->remote.items=d.items;'),
 'skip-covered-membership':('recovery_material_policy','if(!full_segment)continue;','(void)full_segment;continue;'),
 'skip-pin-tail':('recovery_descriptor_binding','for(size_t i=0;i<d.deck_ids.size();++i)','for(size_t i=0;i<1;++i)'),
}
def transform(mutation,name,text):
 if mutation and name==MUTATIONS[mutation][0]:
  _,old,new=MUTATIONS[mutation]
  if text.count(old)!=1:raise RuntimeError('local state mutation boundary drift')
  text=text.replace(old,new)
  if mutation=='ignore-config':text=text.replace('r.snapshot.size()!=d.snapshot.size())','r.snapshot.size()!=d.snapshot.size()))')
  if mutation=='borrow-pin':text=text.replace('descriptor_request.pin=descriptor_pin;','descriptor_request.pin=*descriptor_pin;')
  if mutation=='ignore-cursor':text=text.replace('bool Cursor(', '[[maybe_unused]] bool Cursor(')
  if mutation=='skip-descriptor-binding':text=text.replace('const RecoveryJournalReplayBudget binding_budget{','[[maybe_unused]] const RecoveryJournalReplayBudget binding_budget{')
 return text

def local_ports(text):
 text=ports(text);old='||std::strcmp(path,"/storage/nout.bak")==0';assert text.count(old)==1
 return text.replace(old,old+'||std::strncmp(path,"/storage/wl",11)==0')
def main():
 p=argparse.ArgumentParser(description=__doc__);p.add_argument('--mutation',choices=MUTATIONS);a=p.parse_args()
 data=ROOT/'scripts/testdata'
 with tempfile.TemporaryDirectory(prefix='wqn-local-state-') as temp:
  folder=Path(temp);content=folder/'content_fixture.cpp'
  content.write_text((data/'recovery_content_state.cpp').read_text().replace('@@NATIVE_FIXTURE@@',str(data/'recovery_native_state.cpp')))
  fixture=(data/'recovery_local_state.cpp').read_text().replace('@@CONTENT_FIXTURE@@',str(content))
  # The same immutable descriptor oracle is also linked into this actual joint
  # chain. The extra source is appended without transforming frozen bytes.
  def production(name,text):return transform(a.mutation,name,text)
  binary=build_joint(folder,fixture_source=fixture,transforms=production,port_transform=local_ports,extra_wraps=('opendir','readdir','closedir'),extra_sources=(oracle(),))
  done=subprocess.run([str(binary),*(['--quick'] if a.mutation else [])],capture_output=True,text=True,timeout=60,env={**os.environ,'ASAN_OPTIONS':'detect_leaks=1:halt_on_error=1','UBSAN_OPTIONS':'halt_on_error=1'})
  print(done.stdout,end='',flush=True)
  if done.stderr or done.returncode not in (0,1):raise RuntimeError('local state infrastructure: '+done.stderr[:4000])
  if not re.search(r'Recovery local state: \d+ cases, \d+ checks, \d+ failures; production descriptor/source/content/replay, NVS/VFS ports; NOT HIL',done.stdout):raise RuntimeError('local state assertions incomplete')
  return done.returncode
if __name__=='__main__':raise SystemExit(main())
