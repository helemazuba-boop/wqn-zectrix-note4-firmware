#!/usr/bin/env python3
"""Bounded journal scanner/replay against frozen b3ce42a native code; NOT HIL."""
from pathlib import Path
import argparse,hashlib,json,os,re,subprocess,tempfile
from test_recovery_session_source import ROOT,build
MUTATIONS={
 'reject-native-ack-metadata':('journal','if(ack && i<request) continue;',
                               'if(ack && i<request && p[i]==0) continue;',1),
 'allocate-in-scanner':('journal','const auto* p=r.raw.data(); const size_t size=Size(d);', 'std::string unintended(512,char(120));volatile char observed=unintended[0];(void)observed;\n    const auto* p=r.raw.data(); const size_t size=Size(d);',1),
 'ignore-crc':('journal','Number(p+size-4,4)!=crc','(crc==UINT32_MAX && false)',1),
 'keep-ack-pending':('journal','--summary_.pending;','/* wrong: pending retained after ACK/suspend */',1),
 'lose-suspend-reason':('journal','reasons_[count]=row.reason(domain_)','reasons_[count]=0',1),
 'ignore-word-coverage':('journal','return fail(ESP_ERR_INVALID_STATE);\n    }\n    stop=Check(retained_budget);','break;\n    }\n    stop=Check(retained_budget);',1),
 'ignore-note-pins':('journal','if(latest && std::strcmp(item.last_opened_at,latest->occurred_at(journal.domain()))!=0)','if(false && latest && std::strcmp(item.last_opened_at,latest->occurred_at(journal.domain()))!=0)',1),
 'normalize-hidden-bytes':('journal','return end && std::all_of(end,text+capacity,[](char c){return c==0;});','return end != nullptr;',1),
 'ignore-replay-deadline':('journal','return esp_timer_get_time()>=budget.deadline_us?ESP_ERR_TIMEOUT:ESP_OK;','return ESP_OK;',1),
 'borrow-replay-budget':('journal','const auto retained_budget=budget;','const auto& retained_budget=budget;',2),
 'ignore-source-pin':('source','proof->selected.size!=retained.expected_bytes||proof->selected.sha256!=retained.expected_sha256','false',1),
 'allow-io-backup':('source','if(p.absent&&p.read_error==ESP_ERR_NOT_FOUND)return true;','if(p.read_error==ESP_FAIL)return true;\n    if(p.absent&&p.read_error==ESP_ERR_NOT_FOUND)return true;',1),
 'borrow-source-request':('source','const auto retained=request;','const auto& retained=request;',1),
 'borrow-source-budget':('source','const auto retained_budget=budget;','const auto& retained_budget=budget;',1),
 'ignore-close':('source','if(!file.Close())return fail(ESP_FAIL);','(void)file.Close();',1),
 'allow-future-backup':('journal','if(Number(p+4,2)>1)return ESP_ERR_INVALID_STATE;','/* wrong: a future format can masquerade as corrupt */',1),
 'ignore-owner':('source','if(!services::IsStorageServiceTask())return fail(ESP_ERR_INVALID_STATE);','if(false&&!services::IsStorageServiceTask())return fail(ESP_ERR_INVALID_STATE);',1),
 'allow-source-reentry':('source',
     'if(g_reading.test_and_set(std::memory_order_acquire))return ESP_ERR_INVALID_STATE;\n'
     '    Release release;const auto retained=request;',
     'if(false&&g_reading.test_and_set(std::memory_order_acquire))return ESP_ERR_INVALID_STATE;\n'
     '    Release release;const auto retained=request;',1),
 'allow-capacity-backup':('source','if(decode==ESP_ERR_INVALID_SIZE&&summary.pending+summary.suspended>live_capacity)','if(false&&decode==ESP_ERR_INVALID_SIZE&&summary.pending+summary.suspended>live_capacity)',1),
 'ignore-suspended-capacity':('source','summary.pending+summary.suspended>live_capacity','summary.pending>live_capacity',1),
 'skip-interrupted':('source','if(!Corrupt(observed))return fail(e==ESP_OK?ESP_ERR_INVALID_STATE:e);',
                     'if(role!=RecoveryJournalCopyRole::kInterrupted && !Corrupt(observed))return fail(e==ESP_OK?ESP_ERR_INVALID_STATE:e);',1),
 'ignore-captured-sha':('source','pin.bytes==file.size&&pin.sha256==file.sha256;',
                       'pin.bytes==file.size;',1),
 'use-temporary-at-boot':('source','i<static_cast<size_t>(RecoveryJournalCopyRole::kTemporary);++i)',
                         'i<kRecoveryJournalCopies;++i)',1),
 'scan-only-before-first-fault':('source','if(inspect_frames){\n                    const auto shape=',
                                'if(inspect_frames&&decode==ESP_OK){\n                    const auto shape=',1),
 'ignore-damaged-observation-sha':('source','if(digest!=pin.sha256)return ESP_ERR_INVALID_CRC;',
                                    'if(digest!=pin.sha256&&false)return ESP_ERR_INVALID_CRC;',1),
}
def main():
 p=argparse.ArgumentParser(description=__doc__);p.add_argument('--mutation',choices=MUTATIONS);p.add_argument('--source',action='store_true');args=p.parse_args()
 data=ROOT/'scripts/testdata';meta=json.loads((data/'journal_native_baseline.json').read_text())
 assert meta['commit']=='b3ce42a7e9f4601675ff6d4a640bd3ec78687530'
 for name,pin in meta['dependencies'].items():
  if hashlib.sha256((ROOT/name).read_bytes()).hexdigest()!=pin:raise RuntimeError('native oracle dependency changed: '+name)
 sdk=Path(os.environ.get('IDF_PATH','/home/unknow/esp/esp-idf-v5.5'))
 for name,pin in meta['SDK_dependencies'].items():
  if hashlib.sha256((sdk/name).read_bytes()).hexdigest()!=pin:raise RuntimeError('native oracle SDK changed: '+name)
 sources=[]
 for name,info in meta['files'].items():
  path=data/name
  if hashlib.sha256(path.read_bytes()).hexdigest()!=info['fixture_sha256']:raise RuntimeError('frozen native journal oracle changed')
  sources.append(path)
 if args.mutation and MUTATIONS[args.mutation][0]=='source' and not args.source:raise RuntimeError('source mutation needs --source')
 with tempfile.TemporaryDirectory(prefix='wqn-bounded-journal-') as temporary:
  folder=Path(temporary);storage=folder/'storage';storage.mkdir()
  for target in ['journal','source'] if args.source else ['journal']:
   name='recovery_journal'+('_source' if target=='source' else '')+'.cpp'
   runtime=(ROOT/'main/runtime'/name).read_text()
   if args.mutation and MUTATIONS[args.mutation][0]==target:
    _,old,new,count=MUTATIONS[args.mutation]
    if runtime.count(old)!=count:raise RuntimeError('mutation boundary drift: '+args.mutation)
    runtime=runtime.replace(old,new)
   unit=folder/name;unit.write_text(runtime);sources.append(unit)
  binary=build(folder,None,data/('recovery_journal_source.cpp' if args.source else 'recovery_journal.cpp'),sources)
  done=subprocess.run([str(binary),str(storage)],capture_output=True,text=True,timeout=60,env={**os.environ,'ASAN_OPTIONS':'detect_leaks=1:halt_on_error=1','UBSAN_OPTIONS':'halt_on_error=1'})
  print(done.stdout,end='',flush=True)
  if done.stderr or done.returncode not in (0,1):raise RuntimeError('journal fixture infrastructure failure: '+done.stderr[:4000])
  pattern=r'Recovery journal source: \d+ cases, \d+ checks, \d+ failures; production reader/SDK; NOT HIL' if args.source else r'Recovery bounded journal: \d+ cases, \d+ checks, \d+ failures; frozen native oracle/SDK; NOT HIL'
  if not re.search(pattern,done.stdout):raise RuntimeError('bounded journal assertions incomplete')
  return done.returncode
if __name__=='__main__':raise SystemExit(main())
