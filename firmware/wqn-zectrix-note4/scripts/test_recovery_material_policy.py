#!/usr/bin/env python3
"""Actual bounded material policy, frozen native producers, SDK CRC; NOT HIL."""
import argparse,os,re,subprocess,tempfile
from pathlib import Path
from test_recovery_native_state import ROOT,build_joint
MUTATIONS={
 'skip-source-policy':('error=Session(source,budget);','error=(false?Session(source,budget):ESP_OK);',1),
 'allow-unsafe-counter':('r.next_sequence<=kSafe && r.progress_revision<=kSafe','r.next_sequence<=UINT64_MAX && r.progress_revision<=UINT64_MAX',1),
 'allow-duplicate-items':('if(value::SameUuid(View(item.item_id),View(r.items[j].item_id)))return ESP_ERR_INVALID_RESPONSE;','if(false && value::SameUuid(View(item.item_id),View(r.items[j].item_id)))return ESP_ERR_INVALID_RESPONSE;',2),
 'skip-time':('!value::Timestamp(Field(row.occurred_at(domain),33))','false',1),
 'skip-request-conflict':('if(std::memcmp(old.raw.data(),row.raw.data(),journal.record_bytes())!=0)','if(kind!=0 && std::memcmp(old.raw.data(),row.raw.data(),journal.record_bytes())!=0)',1),
 'skip-sequence-conflict':('for(unsigned kind=0;kind<2;++kind)','for(unsigned kind=0;kind<1;++kind)',1),
 'only-current-partitions':('const size_t total=journal.source_observation_count();','const size_t total=proof->partition_observations;',1),
 'skip-membership':('if(!member)return fail(ESP_ERR_INVALID_STATE,Failure::kWindow);','if(false && !member)return fail(ESP_ERR_INVALID_STATE,Failure::kWindow);',1),
 'skip-checkpoint':('if(!checkpoint)return fail(ESP_ERR_INVALID_STATE,Failure::kCheckpoint);','if(false && !checkpoint)return fail(ESP_ERR_INVALID_STATE,Failure::kCheckpoint);',1),
 'allow-case-alias':('if(value::SameUuid(sid,View(r.session_id)) && !Equal(sid,View(r.session_id)))','if(false && value::SameUuid(sid,View(r.session_id)) && !Equal(sid,View(r.session_id)))',1),
 'borrow-budget':('RecoveryJournalReplayBudget value;','const RecoveryJournalReplayBudget& value;',1),
 'ignore-deadline':('return esp_timer_get_time()>=value.deadline_us?ESP_ERR_TIMEOUT:ESP_OK;','return ESP_OK;',1),
 'allocate-in-policy':('proof->session_policy_complete=true;','std::string unintended(512,char(120));volatile char observed=unintended[0];(void)observed;proof->session_policy_complete=true;',1),
}
def transform(mutation,name,text):
 if name!='recovery_material_policy' or not mutation:return text
 old,new,count=MUTATIONS[mutation]
 if text.count(old)!=count:raise RuntimeError('material policy mutation boundary drift')
 return text.replace(old,new)
def main():
 p=argparse.ArgumentParser(description=__doc__);p.add_argument('--mutation',choices=MUTATIONS);args=p.parse_args()
 with tempfile.TemporaryDirectory(prefix='wqn-material-policy-') as temporary:
  folder=Path(temporary)
  fixture=(ROOT/'scripts/testdata/recovery_material_policy.cpp').read_text().replace('@@NATIVE_FIXTURE@@',str(ROOT/'scripts/testdata/recovery_native_state.cpp'))
  binary=build_joint(folder,fixture_source=fixture,transforms=lambda name,text:transform(args.mutation,name,text))
  command=[str(binary)]+(['--quick'] if args.mutation else [])
  done=subprocess.run(command,capture_output=True,text=True,timeout=60,env={**os.environ,'ASAN_OPTIONS':'detect_leaks=1:halt_on_error=1','UBSAN_OPTIONS':'halt_on_error=1'})
  print(done.stdout,end='',flush=True)
  if done.stderr or done.returncode not in (0,1):raise RuntimeError('material policy infrastructure: '+done.stderr[:3500])
  if not re.search(r'Recovery material policy: \d+ cases, \d+ checks, \d+ failures; actual policy/native producers/SDK CRC; NOT HIL',done.stdout):raise RuntimeError('policy assertions incomplete')
  return done.returncode
if __name__=='__main__':raise SystemExit(main())
