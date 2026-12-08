#!/usr/bin/env python3
"""Strict read-only receipt codecs, pinned fixtures and allocation faults; NOT HIL."""
import argparse
from copy import deepcopy
import hashlib
import json
import os
from pathlib import Path
import subprocess
import tempfile

IDF=Path(os.environ.get('IDF_PATH','/home/unknow/esp/esp-idf-v5.5'))


def fixture_cases(root):
    folder=root/'contracts/outbox-reconciliation-v1'
    manifest=json.loads((folder/'manifest.json').read_text())
    assert hashlib.sha256((folder/manifest['schema']).read_bytes()).hexdigest()==manifest['schema_sha256']
    cases=[]
    for domain in ['word','note']:
        req=json.loads((folder/f'fixtures/valid/{domain}-request.json').read_text())
        resp=json.loads((folder/f'fixtures/valid/{domain}-response.json').read_text())
        query={**resp['data']['actor'],'session_id':req['session_id'],'domain':domain,
               'mode':resp['data']['session']['mode'],'request_ids':req['request_ids']}
        def add(name,body=resp,expected=True,q=query,**extra):
            cases.append(dict(name=domain+'-'+name,query=deepcopy(q),request_id=req['request_id'],
                              body=body if isinstance(body,str) else json.dumps(body,separators=(',',':')),
                              expected=expected,query_valid=True,**extra))
        add('golden')
        modes=['sequential','random','dictionary','review','intake','shuffle','mistakes'] if domain=='word' else ['sequential','recent']
        actions=['shown','revealed','known','unknown','skipped','looked_up'] if domain=='word' else ['opened','read_completed','skipped','session_paused']
        for mode in modes:
            r=deepcopy(resp);q=deepcopy(query);q['mode']=mode;r['data']['session']['mode']=mode
            for row in r['data']['receipts']:
                if row['observation']:row['observation']['mode']=mode
            add('mode-'+mode,r,q=q)
        for action in actions:
            r=deepcopy(resp);r['data']['receipts'][0]['observation']['action']=action;add('action-'+action,r)
        for timestamp,valid in [('2024-02-29T23:59:59.123456+23:59',True),('0000-01-01T00:00:00Z',True),
            ('2026-01-01T00:00:00.'+'0'*100+'Z',True),('2026-02-29T00:00:00Z',False),
            ('2026-01-01T00:00Z',False),('2026-01-01T00:00:60Z',False),('2026-01-01T00:00:00+0000',False),
            ('2026-01-01T00:00:00+24:00',False),('2026-01-01T00:00:00+00:60',False)]:
            r=deepcopy(resp);r['data']['read_at']=timestamp;add('timestamp-'+str(len(cases)),r,valid)
        for target,key in [('root','server_time_ms'),('session','next_sequence'),('observation','sequence')]:
            for value in [-1,1.5,9007199254740992,'7',None]:
                r=deepcopy(resp);obj=r if target=='root' else r['data']['session'] if target=='session' else r['data']['receipts'][0]['observation']
                obj[key]=value;add('counter-'+target+'-'+str(value),r,False)
        for label,path,value in [
            ('correlation',['request_id'],'other_query_00000001'),('authority',['data','repair_authorized'],True),
            ('user',['data','actor','user_id'],'b8060000-0000-4000-8000-000000000099'),
            ('device',['data','actor','device_id'],'b8060000-0000-4000-8000-000000000099'),
            ('session',['data','session','session_id'],'b8060000-0000-4000-8000-000000000099'),
            ('domain',['data','session','domain'],'problem'),('mode',['data','session','mode'],'unrecognized'),
            ('status',['data','session','status'],'deleted'),('order',['data','receipts',0,'request_id'],'wrong_original_00001'),
            ('observation-request',['data','receipts',0,'observation','request_id'],'wrong_original_00001'),
            ('observation-session',['data','receipts',0,'observation','session_id'],'b8060000-0000-4000-8000-000000000099'),
            ('observation-mode',['data','receipts',0,'observation','mode'],'unrecognized'),
            ('observation-action',['data','receipts',0,'observation','action'],'opened' if domain=='word' else 'known'),
            ('observation-uuid',['data','receipts',0,'observation','item_id'],'bad'),
            ('observation-time',['data','receipts',0,'observation','occurred_at'],'yesterday'),
            ('bad-expiry',['data','session','expires_at'],'yesterday')]:
            r=deepcopy(resp);obj=r
            for part in path[:-1]:obj=obj[part]
            obj[path[-1]]=value;add(label,r,False)
        for state in ['not_found','conflict']:
            r=deepcopy(resp);r['data']['receipts'][0]['state']=state;r['data']['receipts'][0]['observation']=None;add(state,r)
            r['data']['receipts'][0]['observation']={};add(state+'-payload',r,False)
        for target in ['root','data','actor','session','receipt','observation']:
            r=deepcopy(resp)
            obj={'root':r,'data':r['data'],'actor':r['data']['actor'],'session':r['data']['session'],
                 'receipt':r['data']['receipts'][0],'observation':r['data']['receipts'][0]['observation']}[target]
            obj['extra']=True;add('extra-'+target,r,False)
        raw=json.dumps(resp,separators=(',',':'))
        add('duplicate-key',raw.replace('"ok":true','"ok":true,"ok":true',1),False)
        add('duplicate-observation-key',raw.replace('"sequence":7','"sequence":7,"sequence":7',1),False)
        add('nul-alias',raw.replace('"repair_authorized"','"repair_authorized\\u0000x"',1),False)
        add('nonhex-unicode',raw.replace('"repair_authorized"','"repair_authorized\\uQQQQ"',1),False)
        add('leading-control','\x01'+raw,False)
        add('interior-control',raw.replace(',"data"',',\x01"data"',1),False)
        add('leading-zero',raw.replace('"sequence":7','"sequence":07',1),False)
        add('incomplete-number',raw.replace('"sequence":7','"sequence":7.',1),False)
        add('trailing',raw+' true',False)
        add('raw-nul',raw,False,raw_nul=True)
        add('exact-size',raw+' '*(65536-len(raw)))
        add('oversize',raw+' '*(65537-len(raw)),False)
        for key in ['user_id','device_id','session_id','domain','mode']:
            q=deepcopy(query);q[key]='bad';add('query-'+key,expected=False,q=q);cases[-1]['query_valid']=False
        for ids in [[],['same_original_0001']*2,['short'],['a'*65],['a'*16]*65]:
            q=deepcopy(query);q['request_ids']=ids;add('query-ids-'+str(len(cases)),expected=False,q=q);cases[-1]['query_valid']=False
        q=deepcopy(query);q['request_ids']=[f'original_request_{i:04d}' for i in range(64)]
        r=deepcopy(resp);template=deepcopy(r['data']['receipts'][0]);r['data']['receipts']=[]
        for rid in q['request_ids']:
            row=deepcopy(template);row['request_id']=rid;row['observation']['request_id']=rid;r['data']['receipts'].append(row)
        add('64-receipts',r,q=q)
    return cases


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--evidence-dir',type=Path)
    parser.add_argument('--mutation',choices=['ignore-correlation','ignore-actor','ignore-order','allow-authority','allow-loose-json'])
    args=parser.parse_args();root=Path(__file__).resolve().parents[1];cases=fixture_cases(root)
    source=(root/'components/device_protocol/outbox_receipts.cpp').read_text()
    if args.mutation:
        old,new={
            'ignore-correlation':('Text(root.get(), "request_id") != expected','false'),
            'ignore-actor':('!SameUuid(Text(actor,"user_id"),q.user_id)','false'),
            'ignore-order':('Text(receipt,"request_id") != q.request_ids[i]','false'),
            'allow-authority':('!cJSON_IsFalse(Field(data,"repair_authorized"))','false'),
            'allow-loose-json':('!StrictWireLexemes(std::string_view(body,bytes))','(!StrictWireLexemes(std::string_view(body,bytes)) && false)'),
        }[args.mutation]
        assert source.count(old)==1,old
        source=source.replace(old,new)
    with tempfile.TemporaryDirectory(prefix='wqn-receipt-codec-') as temp:
        p=Path(temp);(p/'codec.cpp').write_text(source);(p/'cases.json').write_text(json.dumps(cases))
        (p/'sdkconfig.h').write_text('#pragma once\n')
        flags=['-O1','-g','-Wall','-Wextra','-Werror','-fsanitize=address,undefined','-fno-sanitize-recover=all',
            '-fno-omit-frame-pointer','-fno-pie','-I'+str(p),'-I'+str(IDF/'components/json/cJSON'),
            '-I'+str(IDF/'components/esp_common/include'),'-I'+str(root/'components/device_protocol/include'),
            '-DWQN_DEVICE_CONTROL_SCHEMA_SHA256="fixture"',
            '-DWQN_OUTBOX_RECEIPTS_SCHEMA_SHA256="8d8f8f8ed86f94eb8cca0999be0a0e97b2ea727f72c496f61e6a5bf3bbe83d69"']
        subprocess.run(['gcc','-std=c11',*flags,'-c',str(IDF/'components/json/cJSON/cJSON.c'),'-o',str(p/'json.o')],check=True,timeout=45)
        subprocess.run(['g++','-std=c++17',*flags,str(p/'codec.cpp'),str(root/'scripts/testdata/outbox_receipt_codec.cpp'),
            str(p/'json.o'),'-no-pie','-o',str(p/'test')],check=True,timeout=45)
        done=subprocess.run([str(p/'test'),str(p/'cases.json')],text=True,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,timeout=60,
            env={**os.environ,'ASAN_OPTIONS':'detect_leaks=1:halt_on_error=1','UBSAN_OPTIONS':'halt_on_error=1'})
        print(done.stdout,end='')
        if args.evidence_dir:
            args.evidence_dir.mkdir(parents=True,mode=0o700,exist_ok=True)
            (args.evidence_dir/'cases.json').write_text(json.dumps(cases,indent=2)+'\n')
            (args.evidence_dir/'native.log').write_text(done.stdout)
            (args.evidence_dir/'source.json').write_text(json.dumps({
                'codec_sha256':hashlib.sha256((root/'components/device_protocol/outbox_receipts.cpp').read_bytes()).hexdigest(),
                'fixture_sha256':hashlib.sha256((root/'scripts/testdata/outbox_receipt_codec.cpp').read_bytes()).hexdigest(),
                'sdk_cjson_sha256':hashlib.sha256((IDF/'components/json/cJSON/cJSON.c').read_bytes()).hexdigest(),
                'cases':len(cases),'mutation':args.mutation,'exit':done.returncode},indent=2)+'\n')
        return done.returncode


if __name__=='__main__':raise SystemExit(main())
