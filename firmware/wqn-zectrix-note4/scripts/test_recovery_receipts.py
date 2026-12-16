#!/usr/bin/env python3
"""Production maintenance receipt client with bounded synthetic HTTP/service ports."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile
from test_outbox_receipt_codec import IDF

PORTS=r'''
#pragma once
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>
#include "esp_err.h"
#include "nvs.h"
using TickType_t=uint32_t;
#define pdMS_TO_TICKS(x) (x)
constexpr int MALLOC_CAP_INTERNAL=1,MALLOC_CAP_8BIT=2,MALLOC_CAP_SPIRAM=4,ESP_MAC_WIFI_STA=1;
int64_t esp_timer_get_time();void vTaskDelay(uint32_t);
void* heap_caps_malloc(size_t,int);void heap_caps_free(void*);
void mbedtls_platform_zeroize(void*,size_t);void esp_fill_random(void*,size_t);
int mbedtls_sha256(const uint8_t*,size_t,uint8_t*,int);
esp_err_t esp_read_mac(uint8_t*,int);
struct esp_app_desc_t{char version[32];uint8_t app_elf_sha256[32]{};};const esp_app_desc_t* esp_app_get_description();
esp_err_t esp_crt_bundle_attach(void*);
enum esp_http_client_event_id_t{HTTP_EVENT_ON_HEADER,HTTP_EVENT_ON_DATA,HTTP_EVENT_REDIRECT};
struct FakeClient;using esp_http_client_handle_t=FakeClient*;
struct esp_http_client_event_t{esp_http_client_event_id_t event_id;esp_http_client_handle_t client;void* data;int data_len;void* user_data;char* header_key;char* header_value;};
constexpr int HTTP_METHOD_POST=1,HTTP_TRANSPORT_OVER_SSL=2;
#define ESP_ERR_HTTP_EAGAIN (0x7007)
struct esp_http_client_config_t{
 const char* url=nullptr;int method=0,transport_type=0;
 esp_err_t(*crt_bundle_attach)(void*)=nullptr;bool disable_auto_redirect=false,skip_cert_common_name_check=false;
 esp_err_t(*event_handler)(esp_http_client_event_t*)=nullptr;void* user_data=nullptr;
 int timeout_ms=0,buffer_size=0,buffer_size_tx=0;
};
esp_http_client_handle_t esp_http_client_init(const esp_http_client_config_t*);
esp_err_t esp_http_client_set_header(esp_http_client_handle_t,const char*,const char*);
esp_err_t esp_http_client_set_timeout_ms(esp_http_client_handle_t,int);
esp_err_t esp_http_client_open(esp_http_client_handle_t,int);
int esp_http_client_write(esp_http_client_handle_t,const char*,int);
int64_t esp_http_client_fetch_headers(esp_http_client_handle_t);
int esp_http_client_get_status_code(esp_http_client_handle_t);
bool esp_http_client_is_complete_data_received(esp_http_client_handle_t);
int esp_http_client_read(esp_http_client_handle_t,char*,int);
esp_err_t esp_http_client_close(esp_http_client_handle_t);esp_err_t esp_http_client_cleanup(esp_http_client_handle_t);
namespace wqn::services{
enum class ConnectivityDemandReason{kCloudInteractive};
enum class ConnectivityWaitResult{kOnline,kTimedOut,kAuthFailed};
struct ConnectivityDemand{
 bool held;explicit ConnectivityDemand(bool value):held(value){}
 ConnectivityDemand(const ConnectivityDemand&)=delete;
 ConnectivityDemand(ConnectivityDemand&& value):held(std::exchange(value.held,false)){}
 ~ConnectivityDemand();explicit operator bool()const{return held;}
};
ConnectivityDemand AcquireConnectivityDemand(ConnectivityDemandReason,const char*,const char*,int);
ConnectivityWaitResult WaitForConnectivity(const ConnectivityDemand&,uint32_t);
esp_err_t ConnectivityWaitResultToEspErr(ConnectivityWaitResult);bool IsConnectivityOnline();
esp_err_t ConfigureStorageRecoveryConnectivityOnOwner();
}
'''


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--evidence-dir',type=Path)
    parser.add_argument('--history',action='store_true',help='exercise the bounded history collection over the shared transport')
    parser.add_argument('--mutation',choices=['skip-source','allow-redirects','skip-completion','skip-drain','skip-tls-time',
        'history-skip-recheck','history-skip-candidates'])
    args=parser.parse_args();root=Path(__file__).resolve().parents[1]
    if args.mutation and args.history!=args.mutation.startswith('history-'):
        parser.error('history and receipt mutations are separate suites')
    code=(root/'main/services/storage_recovery_receipts.cpp').read_text()
    if args.mutation:
        old,new={
            'skip-source':('!context.source_ok','false'),
            'allow-redirects':('config.disable_auto_redirect=true','config.disable_auto_redirect=false'),
            'skip-completion':('if (!esp_http_client_is_complete_data_received(client.value)) return ESP_ERR_INVALID_RESPONSE;','if (false) return ESP_ERR_INVALID_RESPONSE;'),
            'skip-drain':('while (true) {\n        if ((error=ApplyTimeout(context,client.value,250))!=ESP_OK) return error;\n        int wanted=', 'while (!esp_http_client_is_complete_data_received(client.value)) {\n        if ((error=ApplyTimeout(context,client.value,250))!=ESP_OK) return error;\n        int wanted='),
            'skip-tls-time':('while (!runtime::IsCalibratedLearningTime(runtime::GetWallClockSnapshot(),std::time(nullptr)))','while (false)'),
            'history-skip-recheck':('error = ExecuteStorageTransactionNamed(ReadCredentials, &credentials, "recovery-history-pairing-recheck");',
                'error = ESP_OK;'),
            'history-skip-candidates':('fetch_parts(ContextPart::kCandidates, candidates, kRecoveryContextCandidatePage)',
                'fetch_parts(ContextPart::kCandidates, 0, kRecoveryContextCandidatePage)'),
        }[args.mutation]
        assert code.count(old)==1,old
        code=code.replace(old,new)
    scenarios=['success','partial-write','header-resume','prefetched','chunked','exact-cap','input-mutated','wifi-ready','reentry','wifi-source-change',
        'normal-mode','storage-caller','invalid-query','expired','wide-budget','cancel-admission',
        'query-allocation','body-allocation','credential-error','storage-delivery','storage-over-budget','configure-error',
        'mac-error','zero-mac','multicast-mac','app-missing','demand-rejected','wifi-terminal','wifi-timeout','clock-timeout',
        'client-allocation','set-header-error','set-timeout-error','open-error','open-over-budget','write-zero','write-error',
        'header-error','header-timeout','missing-source','wrong-source','uppercase-source','duplicate-source','missing-type',
        'wrong-type','duplicate-type','missing-cache','wrong-cache','gzip','duplicate-encoding','cl-and-te','oversize-length',
        'duplicate-length','redirect-event','read-error','zero-incomplete','read-over-budget','cancel-reading',
        'body-correlation','body-authority','oversize-chunked','incomplete-message','truncated-json']
    scenarios += ['status-'+str(n) for n in [301,302,307,308,401,403,404,408,429,500,502,503]]
    suite='receipt'
    fixture='outbox-reconciliation-v1/fixtures/valid/word-response.json'
    if args.history:
        suite='history'
        fixture='outbox-recovery-context-v1/pages.json'
        path=root/'contracts'/fixture
        assert hashlib.sha256(path.read_bytes()).hexdigest()==(path.parent/'pages.sha256').read_text().strip()
        scenarios=['history-'+case for case in (
            'word','note','body-idle','idle-timeout','prefetched','client-bounds','pin-over-limit','chunk-over-limit',
            'wrong-source','old-source','duplicate-source',
            'nonce-mismatch','extra-page','truncated','unfinished-chunk','http-404','http-409','http-429',
            'deadline','cancel-stage','stage-error','receipt-error','second-batch','duplicate-ids','digest-drift',
            'pairing-mismatch','pairing-change','wifi-change','elf-mismatch','mac-mismatch','hash-error','allocation',
            'reentry','copy-admission','storage-owner','normal-boot')]
    with tempfile.TemporaryDirectory(prefix='wqn-recovery-receipts-') as temp:
        p=Path(temp);(p/'client.cpp').write_text(code);(p/'ports.h').write_text(PORTS);(p/'sdkconfig.h').write_text('#pragma once\n')
        (p/'config.h').write_text('#pragma once\n#define WQN_API_BASE "https://synthetic.invalid/api/esp32"\n')
        for name in ['esp_app_desc.h','esp_crt_bundle.h','esp_heap_caps.h','esp_http_client.h','esp_mac.h','esp_random.h','esp_timer.h',
                     'freertos/FreeRTOS.h','freertos/task.h','mbedtls/platform_util.h','mbedtls/sha256.h','services/connectivity_service.h']:
            path=p/name;path.parent.mkdir(parents=True,exist_ok=True);path.write_text('#pragma once\n#include "ports.h"\n')
        flags=['-O1','-g','-Wall','-Wextra','-Werror','-Wno-unused-variable','-fsanitize=address,undefined','-fno-sanitize-recover=all',
            '-fno-omit-frame-pointer','-fno-pie','-I'+str(p),'-I'+str(root/'main'),'-I'+str(root/'components/device_protocol/include'),
            '-I'+str(IDF/'components/json/cJSON'),'-I'+str(IDF/'components/esp_common/include'),'-I'+str(IDF/'components/nvs_flash/include'),
            '-DWQN_DEVICE_CONTROL_SCHEMA_SHA256="fixture"',
            '-DWQN_OUTBOX_RECEIPTS_SCHEMA_SHA256="8d8f8f8ed86f94eb8cca0999be0a0e97b2ea727f72c496f61e6a5bf3bbe83d69"']
        for domain in ('word','note'):
            contract=f'{domain}-study-v1'
            schema=root/'contracts'/contract/f'{contract}.schema.json'
            digest=hashlib.sha256(schema.read_bytes()).hexdigest()
            assert digest==json.loads((schema.parent/'manifest.json').read_text())['schema_sha256'],contract
            flags.append(f'-DWQN_{domain.upper()}_STUDY_SCHEMA_SHA256="{digest}"')
        subprocess.run(['gcc','-std=c11',*flags,'-c',str(IDF/'components/json/cJSON/cJSON.c'),'-o',str(p/'json.o')],check=True,timeout=45)
        subprocess.run(['g++','-std=c++17',*flags,str(p/'client.cpp'),str(root/'components/device_protocol/outbox_receipts.cpp'),
            str(root/'components/device_protocol/outbox_recovery_context.cpp'),
            str(root/'scripts/testdata/recovery_receipts.cpp'),str(p/'json.o'),'-no-pie','-o',str(p/'test')],check=True,timeout=60)
        results=[]
        if args.evidence_dir:args.evidence_dir.mkdir(mode=0o700,parents=True,exist_ok=True)
        for scenario in scenarios:
            done=subprocess.run([str(p/'test'),scenario,str(root/'contracts'/fixture)],
                text=True,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,timeout=15,
                env={**os.environ,'ASAN_OPTIONS':'detect_leaks=1:halt_on_error=1','UBSAN_OPTIONS':'halt_on_error=1'})
            print('case='+scenario+'\n'+done.stdout,end='',flush=True)
            match=re.search(rf'Recovery {suite} client: (\d+) checks, (\d+) failures',done.stdout)
            if match is None or done.returncode not in (0,1) or re.search(r'AddressSanitizer|LeakSanitizer|runtime error:|\bERROR:',done.stdout):
                raise RuntimeError('client fixture infrastructure failure')
            results.append(dict(case=scenario,checks=int(match[1]),failures=int(match[2]),exit=done.returncode))
            if args.evidence_dir:(args.evidence_dir/(scenario+'.log')).write_text(done.stdout)
        failed=sum(r['failures'] for r in results)
        print(f"Recovery {suite} client total: {len(results)} scenarios, {sum(r['checks'] for r in results)} checks, {failed} failures (virtual ports; NOT HIL)")
        if args.evidence_dir:
            (args.evidence_dir/'results.json').write_text(json.dumps(results,indent=2)+'\n')
            pins={name:hashlib.sha256((root/name).read_bytes()).hexdigest() for name in ['main/services/storage_recovery_receipts.cpp',
                'main/services/storage_recovery_receipts.h','main/services/storage_recovery_history.h',
                'components/device_protocol/outbox_receipts.cpp','components/device_protocol/outbox_recovery_context.cpp',
                'scripts/testdata/recovery_receipts.cpp','scripts/test_recovery_receipts.py']}
            (args.evidence_dir/'source.json').write_text(json.dumps(dict(files=pins,mutation=args.mutation),indent=2)+'\n')
        return bool(failed)


if __name__=='__main__':raise SystemExit(main())
