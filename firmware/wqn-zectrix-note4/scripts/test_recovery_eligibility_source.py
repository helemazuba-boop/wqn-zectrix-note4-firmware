#!/usr/bin/env python3
"""Actual immutable WQEL bytes, bounded decoder/source and independent producer; NOT HIL."""
import argparse,hashlib,json,os,re,subprocess,tempfile
from pathlib import Path
from test_recovery_session_source import ROOT,build

MUTATIONS={
 'ignore-round':('recovery_session_source','if(storage_codec::View(candidate->round_id)!=round)','if(false && storage_codec::View(candidate->round_id)!=round)'),
 'allow-future':('bounded_word_eligibility','Le(bytes+4,2)!=1','false'),
 'skip-crc':('bounded_word_eligibility','(esp_rom_crc32_le(UINT32_MAX,payload,count)^UINT32_MAX)!=Le(bytes+12,4)','false'),
 'skip-canonical':('bounded_word_eligibility','Canonical(payload,count,*out)','true'),
 'unsupported-as-corrupt':('bounded_word_eligibility','reader.Done()&&Canonical(payload,count,*out)?ESP_OK:ESP_ERR_INVALID_STATE','reader.Done()&&Canonical(payload,count,*out)?ESP_OK:ESP_ERR_INVALID_CRC'),
 'allow-pin-alias':('bounded_word_eligibility','values::SameUuid(View(pin.deck_id),View(e.snapshot[j].deck_id))','View(pin.deck_id)==View(e.snapshot[j].deck_id)'),
 'borrow-round-request':('recovery_session_source','const RecoveryEligibilitySourceRequest frozen=request;','const RecoveryEligibilitySourceRequest& frozen=request;'),
 'allocate-in-decoder':('bounded_word_eligibility','new(out) BoundedWordEligibility{};','std::string unintended(512,char(120));volatile char observed=unintended[0];(void)observed;new(out) BoundedWordEligibility{};'),
}

def oracle():
 data=ROOT/'scripts/testdata';p=data/'eligibility_native_baseline.cpp';meta=json.loads((data/'eligibility_native_baseline.json').read_text())
 if meta['commit']!='c52967581530f570982ae18262907cb42d297b41' or hashlib.sha256(p.read_bytes()).hexdigest()!=meta['fixture_sha256']:raise RuntimeError('frozen native eligibility producer changed')
 for name,pin in meta['dependencies'].items():
  if hashlib.sha256((ROOT/name).read_bytes()).hexdigest()!=pin:raise RuntimeError('native eligibility dependency changed: '+name)
 sdk=Path(os.environ.get('IDF_PATH','/home/unknow/esp/esp-idf-v5.5'))
 for name,pin in meta['SDK_dependencies'].items():
  if hashlib.sha256((sdk/name).read_bytes()).hexdigest()!=pin:raise RuntimeError('native eligibility SDK changed: '+name)
 return p

def main():
 p=argparse.ArgumentParser(description=__doc__);p.add_argument('--mutation',choices=MUTATIONS);a=p.parse_args()
 def transform(name,text):
  if a.mutation and name==MUTATIONS[a.mutation][0]:
   _,old,new=MUTATIONS[a.mutation]
   if text.count(old)!=1:raise RuntimeError('eligibility mutation boundary drift')
   text=text.replace(old,new)
   if a.mutation=='skip-canonical':text=text.replace('bool Canonical(', '[[maybe_unused]] bool Canonical(')
  return text
 with tempfile.TemporaryDirectory(prefix='wqn-eligibility-source-') as temporary:
  folder=Path(temporary);fixture=folder/'fixture.cpp'
  fixture.write_text((ROOT/'scripts/testdata/recovery_eligibility_source.cpp').read_text().replace('@@SOURCE_PORTS@@',str(ROOT/'scripts/testdata/recovery_session_source.cpp')))
  binary=build(folder,None,fixture,[oracle()],source_transform=transform)
  done=subprocess.run([str(binary),*(['--quick'] if a.mutation else [])],capture_output=True,text=True,timeout=60,env={**os.environ,'ASAN_OPTIONS':'detect_leaks=1:halt_on_error=1','UBSAN_OPTIONS':'halt_on_error=1'})
  print(done.stdout,end='',flush=True)
  if done.stderr or done.returncode not in (0,1):raise RuntimeError('eligibility infrastructure: '+done.stderr[:4000])
  if not re.search(r'Recovery eligibility source: \d+ cases, \d+ checks, \d+ failures; frozen WQEL producer/SDK CRC, explicit VFS ports; NOT HIL',done.stdout):raise RuntimeError('eligibility assertions incomplete')
  return done.returncode
if __name__=='__main__':raise SystemExit(main())
