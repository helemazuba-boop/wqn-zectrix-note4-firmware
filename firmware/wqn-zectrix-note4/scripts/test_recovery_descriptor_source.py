#!/usr/bin/env python3
"""Actual bounded descriptor source vs frozen native producer/parser; NOT HIL."""
import argparse,hashlib,json,os,re,subprocess,tempfile
from pathlib import Path
from test_recovery_session_source import ROOT,build
MUTATIONS={
 'ignore-full-sid':('recovery_session_source','if(storage_codec::View(candidate->remote.session_id)!=sid)','if(false && storage_codec::View(candidate->remote.session_id)!=sid)'),
 'ignore-header-sid':('word_study_store','if(storage_codec::View(output->remote.session_id)!=std::string_view(sid,36))','if(false && storage_codec::View(output->remote.session_id)!=std::string_view(sid,36))'),
 'allow-future':('word_study_store','ReadLe(bytes+4,2)!=kLocalDescriptorVersion','false'),
 'payload-as-corrupt':('word_study_store','if(!DecodeSessionPayloadInto(payload,length,output))return ESP_ERR_INVALID_STATE;','if(!DecodeSessionPayloadInto(payload,length,output))return ESP_ERR_INVALID_RESPONSE;'),
 'ignore-semantics':('word_study_store','return LocalDescriptorSemanticsValid(View{descriptor,descriptor.total_count})?ESP_OK:ESP_ERR_INVALID_STATE;','(void)descriptor;(void)sizeof(View);return ESP_OK;'),
 'allow-unsupported-backup':('recovery_session_source','primary.decode_error == ESP_ERR_INVALID_VERSION ||','primary.decode_error == ESP_ERR_INVALID_STATE || primary.decode_error == ESP_ERR_INVALID_VERSION ||'),
 'ignore-hash':('recovery_session_source','proof->selected.sha256 != retained.expected_sha256','false'),
 'ignore-close':('recovery_session_source','if (!file.Close())','if ((file.Close(), false))'),
 'borrow-budget':('recovery_session_source','const RecoverySessionSourceBudget retained_budget = budget;','const RecoverySessionSourceBudget& retained_budget = budget;'),
 'borrow-descriptor-request':('recovery_session_source','const auto retained=request;','const auto& retained=request;'),
 'allocate-in-descriptor':('word_study_store','new(output) BoundedWordDescriptor{};','std::string unintended(512,char(120));volatile char observed=unintended[0];(void)observed;new(output) BoundedWordDescriptor{};'),
}
def oracle():
 data=ROOT/'scripts/testdata';p=data/'descriptor_native_baseline.cpp';meta=json.loads((data/'descriptor_native_baseline.json').read_text())
 if meta['commit']!='bc539aaf8b29802d580adaa4af7bafbb122336f3' or hashlib.sha256(p.read_bytes()).hexdigest()!=meta['fixture_sha256']:raise RuntimeError('frozen descriptor oracle changed')
 for name,pin in meta['dependencies'].items():
  if hashlib.sha256((ROOT/name).read_bytes()).hexdigest()!=pin:raise RuntimeError('descriptor oracle dependency changed: '+name)
 sdk=Path(os.environ.get('IDF_PATH','/home/unknow/esp/esp-idf-v5.5'))
 for name,pin in meta['SDK_dependencies'].items():
  if hashlib.sha256((sdk/name).read_bytes()).hexdigest()!=pin:raise RuntimeError('descriptor oracle SDK changed: '+name)
 return p

def transform(mutation,name,text):
 if mutation and name==MUTATIONS[mutation][0]:
  _,old,new=MUTATIONS[mutation]
  if text.count(old)!=1:raise RuntimeError('descriptor source mutation boundary drift')
  text=text.replace(old,new)
 return text

def main():
 p=argparse.ArgumentParser(description=__doc__);p.add_argument('--mutation',choices=MUTATIONS);a=p.parse_args()
 with tempfile.TemporaryDirectory(prefix='wqn-descriptor-source-') as temp:
  folder=Path(temp);fixture=folder/'fixture.cpp'
  fixture.write_text((ROOT/'scripts/testdata/recovery_descriptor_source.cpp').read_text().replace('@@SOURCE_PORTS@@',str(ROOT/'scripts/testdata/recovery_session_source.cpp')))
  binary=build(folder,None,fixture,[oracle()],source_transform=lambda name,text:transform(a.mutation,name,text))
  done=subprocess.run([str(binary)],capture_output=True,text=True,timeout=60,env={**os.environ,'ASAN_OPTIONS':'detect_leaks=1:halt_on_error=1','UBSAN_OPTIONS':'halt_on_error=1'})
  print(done.stdout,end='',flush=True)
  if done.stderr or done.returncode not in (0,1):raise RuntimeError('descriptor source infrastructure: '+done.stderr[:4000])
  if not re.search(r'Recovery descriptor source: \d+ cases, \d+ checks, \d+ failures; frozen native producer/SDK CRC, VFS ports; NOT HIL',done.stdout):raise RuntimeError('descriptor source assertions incomplete')
  return done.returncode
if __name__=='__main__':raise SystemExit(main())
