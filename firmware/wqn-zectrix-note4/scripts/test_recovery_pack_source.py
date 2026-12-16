#!/usr/bin/env python3
"""Real read-only POSIX pack files, production reader/boot mode, SDK cJSON; NOT HIL."""
import argparse,hashlib,json,os,re,subprocess,tempfile
from pathlib import Path
from test_recovery_candidate import SHA
ROOT=Path(__file__).resolve().parents[1];IDF=Path(os.environ.get('IDF_PATH','/home/unknow/esp/esp-idf-v5.5'))
SCOPE='11111111-1111-1111-1111-111111111111';ITEM='abcdefab-abcd-abcd-abcd-abcdefabcdef'
MUTATIONS={
 'prefix-shadows-valid':('if(digest!=retained.sha256)continue;','if(false && digest!=retained.sha256)continue;'),
 'skip-final-hash':('if(digest!=retained.sha256||size!=proof->bytes)','if(false && (digest!=retained.sha256||size!=proof->bytes))'),
 'ignore-close':('if(!file.Close())return ESP_FAIL;','if((file.Close(),false))return ESP_FAIL;'),
 'skip-count':('rows==index.entry_count','true'),
 'skip-lexemes':('!protocol::StrictJsonLexemes(text)','false'),
 'skip-utf8':('!Utf8(text)','(false && !Utf8(text))'),
 'skip-duplicate-ids':('if(protocol::outbox::values::SameUuid(index.entries[old-1].id.data(),chosen))','if(false && protocol::outbox::values::SameUuid(index.entries[old-1].id.data(),chosen))'),
 'borrow-request':('const auto retained=request;','const auto& retained=request;'),
 'borrow-budget':('const auto retained_budget=budget;','const auto& retained_budget=budget;'),
 'allow-reentry':('if(g_reading.test_and_set(std::memory_order_acquire))return ESP_ERR_INVALID_STATE;','if(false && g_reading.test_and_set(std::memory_order_acquire))return ESP_ERR_INVALID_STATE;'),
 'readwrite':('open(path,O_RDONLY)','open(path,O_RDWR)'),
 'ignore-pack-lease':('||HasActivePackStreamPath())','||false)'),
 'allocate-in-reader':('proof->full_sha_verified=true;','std::string unintended(512,char(120));volatile char observed=unintended[0];(void)observed;proof->full_sha_verified=true;'),
}
def pack(word,entries=1,**changes):
 header=dict(deck_id=SCOPE,revision=7,schema_version=2,entry_count=entries,format='jsonl',compression='none',lexicon_type='english_word') if word else dict(v=1,notebook_id=SCOPE,content_revision=7,count=entries)
 rows=[]
 for i in range(entries):
  id=ITEM if i==0 else f'abcdefab-abcd-abcd-abcd-{i:012x}'
  row=dict(id=id,deck_id=SCOPE,word='apple',normalized_word='apple',meaning='中文',sort_index=i-2,revision=1) if word else dict(note_id=id,notebook_id=SCOPE,title='标题',content='body',sort_index=i-2,revision=1)
  rows.append(row)
 if 'header' in changes:header.update(changes['header'])
 if 'entry' in changes:rows[0].update(changes['entry'])
 if changes.get('duplicate'):rows.append(rows[0].copy());header['entry_count' if word else 'count']=len(rows)
 if changes.get('alias'):rows.append({**rows[0],('id' if word else 'note_id'):ITEM.upper()});header['entry_count' if word else 'count']=len(rows)
 text=('WQN_WORD_PACK_V2\n' if word else '')+'\n'.join(json.dumps(x,ensure_ascii=False,separators=(',',':')) for x in [header,*rows])+'\n'
 return text.encode()
def cases(word):
 result=[]
 def add(name='valid',raw=None,error='ESP_OK',**kw):result.append(dict(name=('word-' if word else 'note-')+name,scenario=name,raw=pack(word) if raw is None else raw,error=error,**kw))
 add();add('empty',pack(word,0));add('crlf',pack(word).replace(b'\n',b'\r\n'))
 add('eof',pack(word).rstrip(b'\n'),error='ESP_ERR_INVALID_SIZE' if word else 'ESP_OK')
 add('prefix-candidates');add('reverse-candidates');add('identical-aliases');add('reverse-aliases')
 add('no-file',error='ESP_ERR_NOT_FOUND');add('only-wrong-hash',error='ESP_ERR_NOT_FOUND')
 for name in ['long-stem','uppercase-stem','temporary-only','wrong-extension']:add(name,error='ESP_ERR_NOT_FOUND')
 add('directory-cap',error='ESP_ERR_INVALID_SIZE')
 for name,update in [('scope',{'deck_id' if word else 'notebook_id':'99999999-9999-9999-9999-999999999999'}),('revision',{'revision' if word else 'content_revision':8}),('future-schema',{'schema_version' if word else 'v':9}),('fractional-count',{'entry_count' if word else 'count':1.5}),('negative-count',{'entry_count' if word else 'count':-1})]:add('header-'+name,pack(word,header=update),error='ESP_ERR_INVALID_RESPONSE')
 for name,update in [('id',{('id' if word else 'note_id'):'bad'}),('scope',{('deck_id' if word else 'notebook_id'):'99999999-9999-9999-9999-999999999999'}),('revision',{'revision':0}),('wide-revision',{'revision':2147483648}),('sort',{'sort_index':1.5})]:add('entry-'+name,pack(word,entry=update),error='ESP_ERR_INVALID_RESPONSE')
 add('duplicate-ids',pack(word,duplicate=True),error='ESP_ERR_INVALID_STATE');add('case-alias',pack(word,alias=True),error='ESP_ERR_INVALID_STATE')
 count_key=b'"entry_count":1' if word else b'"count":1'
 add('short-count',pack(word).replace(count_key,count_key[:-1]+b'2',1),error='ESP_ERR_INVALID_SIZE')
 add('long-count',pack(word).replace(count_key,count_key[:-1]+b'0',1),error='ESP_ERR_INVALID_SIZE')
 add('duplicate-key',pack(word).replace(b'"sort_index":-2',b'"sort_index":-2,"sort_index":-2',1),error='ESP_ERR_INVALID_RESPONSE')
 add('leading-zero',pack(word).replace(b'"revision":1',b'"revision":01',1),error='ESP_ERR_INVALID_RESPONSE')
 add('raw-nul',pack(word).replace(b'body' if not word else b'apple',b'x\0y',1),error='ESP_ERR_INVALID_RESPONSE')
 add('escaped-nul',pack(word).replace(b'body' if not word else b'apple',b'x\\u0000y',1),error='ESP_ERR_INVALID_RESPONSE')
 add('invalid-utf8',pack(word).replace(b'body' if not word else b'apple',b'\xc0\xaf',1),error='ESP_ERR_INVALID_RESPONSE')
 for name,raw in [('utf8-surrogate',b'\xed\xa0\x80'),('utf8-out-of-range',b'\xf4\x90\x80\x80'),('utf8-truncated',b'\xe4\xb8')]:add(name,pack(word).replace(b'body' if not word else b'apple',raw,1),error='ESP_ERR_INVALID_RESPONSE')
 add('escaped-duplicate-key',pack(word).replace(b'"sort_index":-2',b'"sort_index":-2,"sort_\\u0069ndex":-2',1),error='ESP_ERR_INVALID_RESPONSE')
 add('key-nul-alias',pack(word).replace(b'"sort_index":',b'"sort_index\\u0000hidden":',1),error='ESP_ERR_INVALID_RESPONSE')
 add('deep-json',pack(word,entry={'opaque':[[[[[[[[[0]]]]]]]]]}),error='ESP_ERR_INVALID_RESPONSE')
 raw=pack(word,entry={'opaque':'x'})
 base_line=raw.splitlines()[-1]
 cap=8191 if word else 65535
 exact=raw.replace(b'"opaque":"x"',b'"opaque":"'+b'x'*(1+cap-len(base_line))+b'"')
 add('line-exact',exact);add('line-wide',exact.replace(b'"opaque":"x',b'"opaque":"xx',1),error='ESP_ERR_INVALID_SIZE')
 if word:
  add('word-too-long',pack(word,entry={'word':'x'*81}),error='ESP_ERR_INVALID_RESPONSE')
  raw=pack(word).replace(b'"id":',b'"word_id":',1);add('legacy-word-id',raw)
  add('conflicting-id-alias',pack(word,entry={'word_id':'99999999-9999-9999-9999-999999999999'}),error='ESP_ERR_INVALID_RESPONSE')
  add('metadata-format',pack(word,header={'compression':'gzip'}),error='ESP_ERR_INVALID_RESPONSE')
 else:
  for name,update in [('body-too-long',{'content':'x'*16385}),('empty-body',{'content':''}),('empty-title',{'title':''}),('image-id',{'image_ids':['g'*64]}),('gray-count',{'image_ids':['a'*64],'gray4_image_ids':[]})]:add(name,pack(word,entry=update),error='ESP_ERR_INVALID_RESPONSE')
  add('images',pack(word,entry={'image_ids':['a'*64,'b'*64],'gray4_image_ids':[None,'c'*64]}))
 for name,error in [('normal','ESP_ERR_INVALID_STATE'),('owner','ESP_ERR_INVALID_STATE'),('preservation','ESP_ERR_INVALID_STATE'),('schema','ESP_ERR_INVALID_STATE'),('unmounted','ESP_ERR_INVALID_STATE'),('temp-lease','ESP_ERR_INVALID_STATE'),('pack-lease','ESP_ERR_INVALID_STATE'),('expired','ESP_ERR_TIMEOUT'),('cancelled','ESP_ERR_INVALID_STATE'),('opendir-error','ESP_FAIL'),('opendir-oom','ESP_ERR_NO_MEM'),('readdir-error','ESP_FAIL'),('closedir-error','ESP_FAIL'),('stat-error','ESP_FAIL'),('directory','ESP_ERR_INVALID_SIZE'),('oversize','ESP_ERR_INVALID_SIZE'),('open-error','ESP_FAIL'),('open-oom','ESP_ERR_NO_MEM'),('fstat-error','ESP_FAIL'),('fd-drift','ESP_FAIL'),('named-drift','ESP_FAIL'),('read-error','ESP_FAIL'),('early-zero','ESP_FAIL'),('extra-byte','ESP_FAIL'),('close-error','ESP_FAIL'),('drift-content','ESP_ERR_INVALID_CRC'),('endless-eintr','ESP_ERR_TIMEOUT'),('deadline-read','ESP_ERR_TIMEOUT'),('cancel-read','ESP_ERR_INVALID_STATE')]:add(name,error=error)
 for name in ['partial','eintr-once','mutate-request','mutate-budget','reentry']:add(name)
 return result
def build(folder,mutation):
 headers={'sdkconfig.h':'#pragma once\n','esp_timer.h':'#pragma once\n#include <cstdint>\nint64_t esp_timer_get_time();\n','esp_spiffs.h':'#pragma once\nbool esp_spiffs_mounted(const char*);\n','services/storage_service.h':'#pragma once\nnamespace wqn::services {bool IsStorageServiceTask();}\n','esp_heap_caps.h':'#pragma once\n#include <cstddef>\nconstexpr unsigned MALLOC_CAP_SPIRAM=1,MALLOC_CAP_8BIT=2;\nvoid* heap_caps_malloc(size_t,unsigned);\nvoid heap_caps_free(void*);\n','mbedtls/sha256.h':SHA}
 for name,value in headers.items():p=folder/name;p.parent.mkdir(parents=True,exist_ok=True);p.write_text(value)
 source=(ROOT/'main/runtime/recovery_pack_source.cpp').read_text()
 if mutation:
  old,new=MUTATIONS[mutation]
  if source.count(old)!=1:raise RuntimeError('pack mutation boundary drift')
  source=source.replace(old,new)
  if mutation=='allocate-in-reader':source='#include <string>\n'+source
 (folder/'reader.cpp').write_text(source)
 flags=['-O1','-g','-Wall','-Wextra','-Werror','-fsanitize=address,undefined','-fno-sanitize-recover=all','-fno-omit-frame-pointer','-fno-pie','-I'+str(folder),'-I'+str(IDF/'components/json/cJSON'),'-I'+str(IDF/'components/esp_common/include'),'-I'+str(ROOT/'main'),'-I'+str(ROOT/'components/device_protocol/include'),'-DWQN_WORD_STUDY_SCHEMA_SHA256="host"','-DWQN_NOTE_STUDY_SCHEMA_SHA256="host"','-DWQN_DEVICE_CONTROL_SCHEMA_SHA256="host"']
 subprocess.run(['gcc','-std=c11',*flags,'-c',str(IDF/'components/json/cJSON/cJSON.c'),'-o',str(folder/'json.o')],check=True,timeout=30)
 binary=folder/'native'
 wraps=['opendir','readdir','closedir','open','read','__read_chk','stat','fstat','close']
 subprocess.run(['g++','-std=c++17',*flags,'-no-pie',str(folder/'reader.cpp'),str(ROOT/'main/runtime/storage_evidence_mode.cpp'),str(ROOT/'scripts/testdata/recovery_pack_source.cpp'),str(ROOT/'scripts/testdata/session_allocation_monitor.cpp'),str(folder/'json.o'),'-lcrypto',*['-Wl,--wrap='+name for name in wraps],'-o',str(binary)],check=True,timeout=60)
 return binary
def main():
 p=argparse.ArgumentParser(description=__doc__);p.add_argument('--mutation',choices=MUTATIONS);args=p.parse_args();checks=failed=total=0
 from test_recovery_word_context import error_code
 with tempfile.TemporaryDirectory(prefix='wqn-pack-source-') as temporary:
  folder=Path(temporary);binary=build(folder,args.mutation)
  for word in [True,False]:
   specs=cases(word)
   if not args.mutation:specs.append(dict(name=('word-' if word else 'note-')+'maximum-entries',scenario='maximum-entries',raw=pack(word,10000 if word else 5000),error='ESP_OK'))
   for spec in specs:
    target=folder/spec['name'];target.mkdir();digest=hashlib.sha256(spec['raw']).hexdigest();suffix='.wqwp' if word else '.wqnp';prefix='wp_' if word else 'np_';basename=prefix+'target_'+digest[:12]+suffix
    if spec['scenario'] not in ['no-file','only-wrong-hash']:(target/basename).write_bytes(spec['raw'])
    if spec['scenario'] in ['prefix-candidates','reverse-candidates','only-wrong-hash']:(target/(prefix+'aaaaaa_'+digest[:12]+suffix)).write_bytes(pack(word,entry={'revision':2}))
    if spec['scenario'] in ['identical-aliases','reverse-aliases']:(target/(prefix+'a_'+digest[:12]+suffix)).write_bytes(spec['raw'])
    if spec['scenario'] in ['long-stem','uppercase-stem','temporary-only','wrong-extension']:
     name={'long-stem':prefix+'toolong_'+digest[:12]+suffix,'uppercase-stem':prefix+'TARGET_'+digest[:12]+suffix,'temporary-only':prefix+'target_'+digest[:12]+'.tmp','wrong-extension':prefix+'target_'+digest[:12]+('.wqnp' if word else '.wqwp')}[spec['scenario']]
     (target/basename).rename(target/name)
    before={p.name:hashlib.sha256(p.read_bytes()).hexdigest() for p in target.iterdir()}
    done=subprocess.run([str(binary),str(target),str(int(word)),spec['scenario'],digest,str(error_code(spec['error']))],text=True,capture_output=True,timeout=30,env={**os.environ,'ASAN_OPTIONS':'detect_leaks=1:halt_on_error=1','UBSAN_OPTIONS':'halt_on_error=1'})
    print('CASE',spec['name'],flush=True);print(done.stdout,end='',flush=True)
    if done.stderr or done.returncode not in (0,1):raise RuntimeError('pack source infrastructure: '+done.stderr[:2500])
    match=re.search(r'Recovery pack source: (\d+) checks, (\d+) failures;',done.stdout)
    if not match:raise RuntimeError('pack assertions incomplete')
    checks+=int(match[1]);failed+=int(match[2]);total+=1
    assert before=={p.name:hashlib.sha256(p.read_bytes()).hexdigest() for p in target.iterdir()}
    if spec['scenario']=='valid' and not args.mutation:
     boundary=re.search(r'Allocation boundaries: heap=(\d+) json=(\d+) hash=(\d+);',done.stdout)
     if not boundary:raise RuntimeError('missing production allocation/hash boundaries')
     for kind,count in zip(['heap','json','hash'],map(int,boundary.groups())):
      for index in range(1,count+1):specs.append(dict(name=('word-' if word else 'note-')+f'{kind}-failure-{index}',scenario=f'{kind}-failure-{index}',raw=pack(word),error='ESP_FAIL' if kind=='hash' else 'ESP_ERR_NO_MEM'))
 print(f'Recovery pack source total: {total} cases, {checks} checks, {failed} failures; real POSIX/production reader/SDK cJSON; NOT HIL')
 return 1 if failed else 0
if __name__=='__main__':raise SystemExit(main())
