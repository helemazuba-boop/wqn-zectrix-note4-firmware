// Production client + production codec. Network/service/time/allocator ports,
// synthetic credentials only. No socket, device, Flash or real provider.
#include "ports.h"
#include <fstream>
#include <iterator>
#include <map>
#include <set>
#include <vector>
#include "cJSON.h"
#include "storage.h"
#include "runtime/wall_clock.h"
#include "services/storage_recovery_receipts.h"
#include "services/storage_recovery_history.h"
#include "services/storage_service.h"
using namespace wqn::protocol::outbox;
using namespace wqn::services;
std::string scenario,golden,post,returned,mutable_id="receipt_word_original_01";
std::map<std::string,std::string> sent_headers;
int64_t now_us=1000000;
int checks=0,failures=0,caps_calls=0,caps_live=0,client_live=0,initializations=0,closes=0,cleanups=0;
int demands=0,acquires=0,releases=0,owner_calls=0,configure_calls=0,header_calls=0,read_calls=0,zeroizations=0;
bool storage_owner=false,online=true,cancelled=false;
uint8_t random_byte=0;
bool history=false;
unsigned nonce_serial=0;
ReceiptQuery* active_query=nullptr;
bool reentry_attempted=false;
struct FakeClient {esp_http_client_config_t config{};size_t at=0;int status=0;} fake;
void Check(bool good,const char* label){++checks;if(!good){++failures;std::printf("FAIL recovery-%s: %s\n",history?"history":"receipt",label);}}
int64_t esp_timer_get_time(){return now_us;}
void vTaskDelay(uint32_t ticks){now_us+=static_cast<int64_t>(ticks)*1000;}
void* heap_caps_malloc(size_t n,int){
    ++caps_calls;
    if(((scenario=="query-allocation"||scenario=="history-allocation")&&caps_calls==1)||(scenario=="body-allocation"&&caps_calls==2))return nullptr;
    void* p=std::malloc(n);if(p)++caps_live;return p;
}
void heap_caps_free(void* p){if(p){--caps_live;std::free(p);}}
void mbedtls_platform_zeroize(void* p,size_t n){++zeroizations;volatile unsigned char* out=static_cast<volatile unsigned char*>(p);while(n--)*out++=0;}
void esp_fill_random(void* p,size_t n){
    auto* out=static_cast<uint8_t*>(p);
    for(size_t i=0;i<n;++i)out[i]=random_byte++;
    if(history&&n)out[0]=++nonce_serial;
}
int mbedtls_sha256(const uint8_t* input,size_t n,uint8_t* out,int is224){
    Check(storage_owner&&n==64&&is224==0,"credential digest uses all token bytes on the owner");
    if(scenario=="history-hash-error")return -1;
    // Deterministic pairing port. The target uses the SDK hash.
    std::memset(out,input[0],32);
    return 0;
}
esp_err_t esp_read_mac(uint8_t* out,int){
    uint8_t mac[]={0xb8,static_cast<uint8_t>(history?0x15:0x06),0,0,0,1};std::memcpy(out,mac,6);
    if(scenario=="mac-error")return ESP_FAIL;
    if(scenario=="zero-mac")std::memset(out,0,6);
    if(scenario=="multicast-mac")out[0]|=1;
    return ESP_OK;
}
esp_app_desc_t app{{'0','.','1','.','0','-','t','e','s','t',0}};
const esp_app_desc_t* esp_app_get_description(){return scenario=="app-missing"?nullptr:&app;}
esp_err_t esp_crt_bundle_attach(void*){return ESP_OK;}
namespace wqn {
esp_err_t LoadStorageRecoveryNetworkCredentialsOnOwner(StorageRecoveryNetworkCredentials* out){
    Check(storage_owner,"credentials read on sole owner");
    if(scenario=="credential-error")return ESP_ERR_NVS_TYPE_MISMATCH;
    *out={};out->wifi.version=1;out->wifi.count=1;
    std::strcpy(out->wifi.slots[0].ssid,"Synthetic");std::strcpy(out->wifi.slots[0].password,"synthetic");
    if((scenario=="wifi-source-change"||scenario=="history-wifi-change")&&owner_calls>1)std::strcpy(out->wifi.slots[0].ssid,"Changed");
    std::memset(out->access_token,scenario=="history-pairing-change"&&owner_calls>1?'b':'a',64);return ESP_OK;
}
}
namespace wqn::runtime {
bool IsStorageEvidenceBootModeActive(){return scenario!="normal-mode"&&scenario!="history-normal-boot";}
WallClockSnapshot GetWallClockSnapshot(){return {scenario=="clock-timeout"?WallClockSource::kUnknown:WallClockSource::kSntp,0,false};}
}
namespace wqn::services {
bool IsStorageServiceTask(){return storage_owner||scenario=="storage-caller"||scenario=="history-storage-owner";}
esp_err_t ExecuteStorageTransactionNamed(StorageTransaction fn,void* p,const char*){
    ++owner_calls;
    if(scenario=="storage-delivery")return ESP_FAIL;
    storage_owner=true;auto error=fn(p);storage_owner=false;
    if(scenario=="storage-over-budget")now_us+=61000000;
    return error;
}
esp_err_t ConfigureStorageRecoveryConnectivityOnOwner(){
    ++configure_calls;Check(storage_owner,"network policy configured on owner");return scenario=="configure-error"?ESP_FAIL:ESP_OK;
}
ConnectivityDemand AcquireConnectivityDemand(ConnectivityDemandReason reason,const char*,const char*,int){
    Check(reason==ConnectivityDemandReason::kCloudInteractive,"explicit maintenance demand");
    if(scenario=="demand-rejected")return ConnectivityDemand(false);
    ++demands;++acquires;return ConnectivityDemand(true);
}
ConnectivityDemand::~ConnectivityDemand(){if(held){--demands;++releases;}}
bool IsConnectivityOnline(){return online;}
ConnectivityWaitResult WaitForConnectivity(const ConnectivityDemand&,uint32_t ticks){
    vTaskDelay(ticks);
    if(scenario=="wifi-terminal")return ConnectivityWaitResult::kAuthFailed;
    if(scenario=="wifi-timeout")return ConnectivityWaitResult::kTimedOut;
    online=true;return ConnectivityWaitResult::kOnline;
}
esp_err_t ConnectivityWaitResultToEspErr(ConnectivityWaitResult){return ESP_FAIL;}
}
esp_http_client_handle_t esp_http_client_init(const esp_http_client_config_t* config){
    ++initializations;
    Check(config->method==HTTP_METHOD_POST&&config->transport_type==HTTP_TRANSPORT_OVER_SSL,"POST uses TLS transport");
    Check(config->crt_bundle_attach==esp_crt_bundle_attach&&!config->skip_cert_common_name_check,"root and hostname verification enabled");
    Check(config->disable_auto_redirect,"automatic redirects disabled");
    const auto path=history?"https://synthetic.invalid/api/esp32/v3/study/recovery/context":
        "https://synthetic.invalid/api/esp32/v3/study/observations/receipts";
    Check(std::string(config->url)==path,"fixed maintenance endpoint");
    Check(config->timeout_ms>0&&config->timeout_ms<=5000,"initial connect budget bounded");
    if(scenario=="client-allocation")return nullptr;
    fake={};fake.config=*config;post.clear();returned.clear();sent_headers.clear();++client_live;return &fake;
}
esp_err_t esp_http_client_set_header(esp_http_client_handle_t,const char* k,const char* v){
    if(scenario=="set-header-error")return ESP_FAIL;
    sent_headers[k]=v;return ESP_OK;
}
esp_err_t esp_http_client_set_timeout_ms(esp_http_client_handle_t,int value){
    Check(value>0&&value<=5000,"SDK timeout retains remaining budget");
    return scenario=="set-timeout-error"?ESP_FAIL:ESP_OK;
}
esp_err_t esp_http_client_open(esp_http_client_handle_t,int){
    Check(sent_headers["Authorization"]=="Bearer "+std::string(64,'a'),"device auth copied before local zeroization");
    Check(sent_headers["X-WQN-Source-Mac"]==(history?"b81500000001":"b80600000001")&&
        sent_headers["X-WQN-Protocol"]=="3","actual device MAC opts into bound profile");
    Check(sent_headers["Accept-Encoding"]=="identity"&&sent_headers["Connection"]=="close","no compression or persistent transport");
    if(scenario=="input-mutated")mutable_id[0]='x';
    if(scenario=="reentry"&&!reentry_attempted){
        reentry_attempted=true;RecoveryReceiptSnapshot nested;
        RecoveryReceiptBudget budget{now_us+60000000,nullptr,nullptr};
        auto error=FetchStorageRecoveryReceipts(*active_query,budget,&nested);
        Check(error==ESP_ERR_INVALID_STATE&&!nested.complete&&!nested.body&&initializations==1,"single client rejects reentry before another transport");
    }
    if(scenario=="open-over-budget")now_us+=61000000;
    return scenario=="open-error"?ESP_FAIL:ESP_OK;
}
int esp_http_client_write(esp_http_client_handle_t,const char* p,int n){
    if(scenario=="write-zero")return 0;
    if(scenario=="write-error")return -1;
    int count=scenario=="partial-write"?std::min(n,7):n;
    post.append(p,count);return count;
}
void Event(esp_http_client_event_id_t id,const char* key=nullptr,const char* value=nullptr){
    esp_http_client_event_t event{id,&fake,nullptr,0,fake.config.user_data,const_cast<char*>(key),const_cast<char*>(value)};
    (void)fake.config.event_handler(&event); // SDK callback return is not authority.
}
void Header(const char* k,const std::string& v){Event(HTTP_EVENT_ON_HEADER,k,v.c_str());}
cJSON* Field(const cJSON* o,const char* k){return cJSON_GetObjectItemCaseSensitive(o,k);}
cJSON* history_pages=nullptr;
std::string challenge, history_digest, history_boot;
std::set<std::string> history_requests;

int64_t FetchHistoryFixture(cJSON* request)
{
    const std::string domain=Field(request,"domain")->valuestring;
    const std::string part=Field(request,"part")->valuestring;
    const int offset=Field(request,"offset")->valueint;
    const std::string id=Field(request,"request_id")->valuestring;
    const std::string nonce=Field(request,"nonce")->valuestring;
    const std::string boot=Field(request,"boot_id")->valuestring;
    Check(history_requests.insert(id).second&&id!=nonce,"fresh request ID separate from round nonce");
    Check(Field(request,"manifest_sha256")->valuestring==std::string(64,'b')&&
        Field(request,"elf_sha256")->valuestring==std::string(64,'c'),"frozen manifest and running ELF");
    if(initializations==1){
        challenge=nonce;
        history_boot=boot;
        Check(cJSON_IsNull(Field(request,"expected_context_sha256"))&&part=="session","session before dependent pages");
    }else{
        Check(nonce==challenge&&boot==history_boot&&history_digest==Field(request,"expected_context_sha256")->valuestring,
            "fixed challenge and digest across pages");
    }
    const cJSON* source=nullptr;
    for(const cJSON* page=history_pages->child;page;page=page->next) {
        if(domain==Field(page,"domain")->valuestring&&part==Field(page,"part")->valuestring&&
            offset==Field(page,"offset")->valueint){source=page;break;}
    }
    Check(source&&std::string(Field(source,"session_id")->valuestring)==Field(request,"session_id")->valuestring,
        "request maps to the SQL-origin session and page");
    if(!source)return -1;
    if(offset==8&&part=="pins"&&scenario=="history-extra-page")source=source->prev;
    cJSON* data=cJSON_Duplicate(source,true);
    history_digest=Field(data,"context_sha256")->valuestring;
    const bool second=initializations==2;
    cJSON_SetValuestring(Field(Field(data,"binding"),"nonce"),scenario=="history-nonce-mismatch"&&second?
        "ffffffffffffffffffffffffffffffff":nonce.c_str());
    if(second&&scenario=="history-digest-drift")cJSON_SetValuestring(Field(data,"context_sha256"),std::string(64,'d').c_str());
    if(part=="receipts"&&scenario=="history-second-batch"){
        const auto* ids=Field(request,"request_ids");
        const int count=cJSON_GetArraySize(ids);
        cJSON* receipts=cJSON_CreateArray();
        for(const cJSON* row=ids->child;row;row=row->next){
            auto* missing=cJSON_CreateObject();
            cJSON_AddStringToObject(missing,"state","not_found");
            cJSON_AddStringToObject(missing,"request_id",row->valuestring);
            cJSON_AddNullToObject(missing,"observation");
            cJSON_AddItemToArray(receipts,missing);
        }
        cJSON_ReplaceItemInObject(data,"receipts",receipts);
        cJSON_SetNumberValue(Field(data,"total_count"),count);
        cJSON_SetNumberValue(Field(data,"next_offset"),count);
    }
    cJSON* envelope=cJSON_CreateObject();
    cJSON_AddBoolToObject(envelope,"ok",true);
    cJSON_AddStringToObject(envelope,"request_id",id.c_str());
    cJSON_AddNumberToObject(envelope,"server_time_ms",1795082399999.0);
    cJSON_AddItemToObject(envelope,"data",data);
    char* printed=cJSON_PrintUnformatted(envelope);
    returned=printed;
    cJSON_free(printed);
    cJSON_Delete(envelope);
    if(second&&(scenario=="history-pin-over-limit"||scenario=="history-chunk-over-limit"))
        returned.resize(kRecoveryContextResponseLimit+1,' ');
    if(second&&scenario=="history-client-bounds")returned.resize(kRecoveryContextResponseLimit,' ');
    if(second&&scenario=="history-truncated")returned.resize(returned.size()/2);
    fake.status=-1;
    Header(second&&scenario=="history-old-source"?"X-WQN-Receipt-Source-Mac":"X-WQN-Context-Source-Mac",
        second&&scenario=="history-wrong-source"?"b81500000002":"b81500000001");
    if(second&&scenario=="history-duplicate-source")Header("x-wqn-context-source-mac","b81500000001");
    Header("Cache-Control","no-store");
    Header("Content-Type","application/json");
    const bool chunked=second&&(scenario=="history-body-idle"||scenario=="history-unfinished-chunk"||
        scenario=="history-chunk-over-limit");
    if(chunked)Header("Transfer-Encoding","chunked");
    else Header("Content-Length",std::to_string(returned.size()));
    fake.status=second&&scenario.rfind("history-http-",0)==0?std::stoi(scenario.substr(13)):200;
    return chunked?0:static_cast<int64_t>(returned.size());
}
int64_t esp_http_client_fetch_headers(esp_http_client_handle_t){
    ++header_calls;
    if(scenario=="header-error")return -1;
    if(scenario=="header-timeout"){now_us+=250000;return -ESP_ERR_HTTP_EAGAIN;}
    if(scenario=="header-resume"&&header_calls<3){now_us+=250000;return -ESP_ERR_HTTP_EAGAIN;}
    cJSON* request=cJSON_Parse(post.c_str());
    Check(request!=nullptr,"complete POST before reading response");
    std::string id=Field(request,"request_id")->valuestring;
    Check(id==sent_headers["X-WQN-Request-Id"]&&id.size()==32,"header/body share a fresh nonce");
    Check(std::string(Field(request,"boot_id")->valuestring).size()==32,"boot nonce is URL-safe metadata");
    if(history){
        const auto length=FetchHistoryFixture(request);
        cJSON_Delete(request);
        return length;
    }
    cJSON_Delete(request);
    cJSON* body=cJSON_Parse(golden.c_str());
    cJSON_SetValuestring(Field(body,"request_id"),id.c_str());
    if(scenario=="body-correlation")cJSON_SetValuestring(Field(body,"request_id"),"stale_receipt_query_0001");
    if(scenario=="body-authority")cJSON_ReplaceItemInObject(Field(body,"data"),"repair_authorized",cJSON_CreateTrue());
    char* printed=cJSON_PrintUnformatted(body);returned=printed;cJSON_free(printed);cJSON_Delete(body);
    if(scenario=="exact-cap")returned.append(65536-returned.size(),' ');
    if(scenario=="oversize-chunked")returned.append(65537-returned.size(),' ');
    if(scenario=="truncated-json")returned.resize(returned.size()/2);
    // Installed SDK fetch_headers uses -1 until headers_complete publishes
    // the actual status, after dispatching the last header event.
    fake.status=-1;
    if(scenario!="missing-source")Header("X-WQN-Receipt-Source-Mac",scenario=="wrong-source"?"b80600000009":scenario=="uppercase-source"?"B80600000001":"b80600000001");
    if(scenario=="duplicate-source")Header("x-wqn-receipt-source-mac","b80600000001");
    if(scenario!="missing-type")Header("Content-Type",scenario=="wrong-type"?"text/html":"application/json; charset=utf-8");
    if(scenario=="duplicate-type")Header("Content-Type","application/json");
    if(scenario!="missing-cache")Header("Cache-Control",scenario=="wrong-cache"?"public, max-age=60":"no-store");
    if(scenario=="gzip")Header("Content-Encoding","gzip");
    if(scenario=="duplicate-encoding"){Header("Content-Encoding","identity");Header("Content-Encoding","identity");}
    bool chunked=scenario=="chunked"||scenario=="oversize-chunked"||scenario=="cl-and-te";
    if(chunked)Header("Transfer-Encoding","chunked");
    if(!chunked||scenario=="cl-and-te")Header("Content-Length",scenario=="oversize-length"?"65537":std::to_string(returned.size()));
    if(scenario=="duplicate-length")Header("Content-Length",std::to_string(returned.size()));
    if(scenario=="redirect-event")Event(HTTP_EVENT_REDIRECT);
    fake.status=scenario.substr(0,7)=="status-"?std::stoi(scenario.substr(7)):200;
    return chunked?0:static_cast<int64_t>(returned.size());
}
int esp_http_client_get_status_code(esp_http_client_handle_t){return fake.status;}
bool esp_http_client_is_complete_data_received(esp_http_client_handle_t){
    // A parser-complete response may still have unread prefetched body bytes.
    return scenario=="prefetched"||scenario=="history-prefetched"||
        ((fake.at==returned.size())&&scenario!="incomplete-message"&&!(scenario=="history-unfinished-chunk"&&initializations==2));
}
int esp_http_client_read(esp_http_client_handle_t,char* out,int n){
    ++read_calls;
    if(scenario=="history-body-idle"&&initializations==2&&fake.at==0){
        static bool gap=false;
        if(!gap){gap=true;now_us+=250000;return -ESP_ERR_HTTP_EAGAIN;}
    }
    if(scenario=="history-idle-timeout"&&initializations==2){now_us+=250000;return -ESP_ERR_HTTP_EAGAIN;}
    if(scenario=="history-deadline"&&initializations==3)now_us+=61000000;
    if(scenario=="read-error")return -1;
    if(scenario=="zero-incomplete")return 0;
    if(scenario=="read-over-budget")now_us+=61000000;
    if(scenario=="cancel-reading")cancelled=true;
    size_t count=std::min<size_t>(n,returned.size()-fake.at);
    std::memcpy(out,returned.data()+fake.at,count);fake.at+=count;
    if(count)Event(HTTP_EVENT_ON_DATA);
    return static_cast<int>(count);
}
esp_err_t esp_http_client_close(esp_http_client_handle_t){++closes;return ESP_OK;}
esp_err_t esp_http_client_cleanup(esp_http_client_handle_t){--client_live;++cleanups;return ESP_OK;}
bool Cancel(void*){return cancelled;}

struct HistoryTest {
    RecoveryHistoryQuery query;
    RecoveryHistorySink sink;
    RecoveryReceiptBudget budget{now_us+60000000,Cancel,nullptr};
    RecoveryHistoryProof proof;
    size_t pages=0,pins=0,candidates=0,receipts=0;
};

esp_err_t ReceiptId(size_t at, ContextText<64>* id, void*)
{
    if(scenario=="history-receipt-error"&&at==1)return ESP_ERR_NOT_FOUND;
    if(scenario=="history-second-batch")std::snprintf(id->data(),id->size(),"history_additional_%06zu",at);
    else {
        const char* ids[]={"history_accepted_000001","history_missing_000001","history_conflict_000001"};
        if(scenario=="history-duplicate-ids")at=0;
        std::strcpy(id->data(),ids[at]);
    }
    return ESP_OK;
}

esp_err_t StageHistory(const RecoveryContextPage& page, void* p)
{
    auto& state=*static_cast<HistoryTest*>(p);
    ++state.pages;
    const size_t rows=page.next_offset-page.offset;
    Check(page.complete&&!state.proof.complete&&!storage_owner&&client_live==0,
        "stage receives a validated provisional page outside the owner and TLS client lifetime");
    Check(page.context_sha256.data()==history_digest,"only the verified context reaches staging");
    switch(page.part){
    case ContextPart::kSession:
        Check(state.pages==1,"session first");
        if(scenario=="history-cancel-stage")cancelled=true;
        if(scenario=="history-stage-error")return ESP_ERR_NOT_SUPPORTED;
        if(scenario=="history-copy-admission"){
            state.query.session_id={};state.query.receipt_count=0;
            state.query.pairing_binding={};state.budget.deadline_us=0;state.sink.stage=nullptr;
        }
        if(scenario=="history-reentry"){
            const int http=state.proof.http_status;
            auto error=FetchStorageRecoveryHistory(state.query,state.budget,state.sink,&state.proof);
            Check(error==ESP_ERR_INVALID_STATE&&initializations==1&&state.proof.http_status==http,
                "reentry sharing the active proof is rejected without clobbering it");
        }
        break;
    case ContextPart::kPins:
        Check(page.offset==state.pins,"pins staged once in order");
        state.pins+=rows;
        break;
    case ContextPart::kCandidates:
        Check(page.offset==state.candidates,"candidates staged once in order");
        state.candidates+=rows;
        break;
    case ContextPart::kReceipts:
        if(scenario=="history-second-batch"){
            Check(page.offset==0&&rows==(state.receipts==0?16:3),"receipt batches use the contract's independent paging");
        }else{
            Check(rows==3&&page.receipts[0].state==ReceiptState::kFound&&page.receipts[1].state==ReceiptState::kMissing&&
                page.receipts[2].state==ReceiptState::kConflict,"all three canonical receipt dispositions survive");
        }
        state.receipts+=rows;
        break;
    }
    return ESP_OK;
}

int RunHistory()
{
    history_pages=cJSON_Parse(golden.c_str());
    if(!cJSON_IsArray(history_pages))return 2;
    HistoryTest state;
    const bool note=scenario=="history-note";
    auto& q=state.query;
    q.domain=note?RecoveryHistoryDomain::kNote:RecoveryHistoryDomain::kWord;
    std::strcpy(q.user_id.data(),"b8150000-0000-4000-8000-000000000001");
    std::strcpy(q.device_id.data(),"b8150000-0000-4000-8000-000000000010");
    std::strcpy(q.session_id.data(),note?"b8150000-0000-4000-8000-000000000021":"b8150000-0000-4000-8000-000000000020");
    q.source_mac={0xb8,0x15,0,0,0,1};
    q.manifest_sha256.fill(0xbb);
    q.elf_sha256.fill(0xcc);
    q.pairing_binding.fill(scenario=="history-pairing-mismatch"?'b':'a');
    const bool second_batch=scenario=="history-second-batch";
    q.receipt_count=note?0:second_batch?19:3;
    if(scenario=="history-elf-mismatch")q.elf_sha256[0]=0xdd;
    if(scenario=="history-mac-mismatch")q.source_mac[5]=2;
    std::memset(app.app_elf_sha256,0xcc,sizeof(app.app_elf_sha256));
    state.sink={ReceiptId,StageHistory,&state};
    auto error=FetchStorageRecoveryHistory(q,state.budget,state.sink,&state.proof);
    const bool success=note||second_batch||scenario=="history-word"||scenario=="history-body-idle"||
        scenario=="history-prefetched"||scenario=="history-client-bounds"||scenario=="history-reentry"||
        scenario=="history-copy-admission";
    Check((error==ESP_OK)==success&&error==state.proof.error&&state.proof.complete==success,"complete proof only for intended terminal success");
    if(success){
        Check(initializations==(note?3:second_batch?23:22)&&state.pages==size_t(initializations),
            "all database-origin pages read exactly once");
        Check(state.pins==(note?2:32)&&state.candidates==(note?1:500)&&state.receipts==(note?0:second_batch?19:3),
            "full domain counts and all requested receipts reached staging");
        Check(state.proof.pins==state.pins&&state.proof.candidates==state.candidates&&state.proof.receipts==state.receipts&&
            state.proof.context_sha256.data()==history_digest&&owner_calls==2,"counts publish only after second owner pairing read");
    }else{
        Check(state.proof.pins==0&&state.proof.candidates==0&&state.proof.receipts==0&&state.proof.context_sha256.front()==0,
            "failure never publishes accepted-prefix evidence");
        const bool pre_network=scenario=="history-pairing-mismatch"||scenario=="history-elf-mismatch"||scenario=="history-mac-mismatch"||
            scenario=="history-hash-error"||scenario=="history-allocation"||scenario=="history-storage-owner"||scenario=="history-normal-boot";
        size_t pages=1;
        int requests=2;
        if(pre_network){pages=0;requests=0;}
        else if(scenario=="history-receipt-error"||scenario=="history-duplicate-ids"){pages=21;requests=21;}
        else if(scenario=="history-pairing-change"||scenario=="history-wifi-change"){pages=22;requests=22;}
        else if(scenario=="history-cancel-stage"||scenario=="history-stage-error"){requests=1;}
        else if(scenario=="history-extra-page"||scenario=="history-deadline"){pages=2;requests=3;}
        Check(state.pages==pages&&initializations==requests,"failure stops at the intended page without retry or fallback");
        if(scenario=="history-deadline"||scenario=="history-idle-timeout")
            Check(error==ESP_ERR_TIMEOUT,"later page uses the original deadline");
        if(scenario.rfind("history-http-",0)==0)
            Check(state.proof.http_status==std::stoi(scenario.substr(13)),"failed HTTP status available to coordinator");
    }
    Check(acquires==(initializations!=0)&&demands==0&&acquires==releases,"one demand for the entire network round");
    Check(client_live==0&&closes==cleanups&&caps_live==0,"clients and scratch released on every exit");
    cJSON_Delete(history_pages);
    std::printf("Recovery history client: %d checks, %d failures (production client/codec; virtual HTTP/service/clock ports; NOT HIL)\n",checks,failures);
    return failures?1:0;
}

int main(int argc,char** argv){
    if(argc!=3)return 2;
    scenario=argv[1];
    std::ifstream in(argv[2]);golden.assign(std::istreambuf_iterator<char>(in),{});
    history=scenario.rfind("history-",0)==0;
    if(history)return RunHistory();
    ReceiptQuery q;q.user_id="b8060000-0000-4000-8000-000000000001";q.device_id="b8060000-0000-4000-8000-000000000010";
    q.session_id="b8060000-0000-4000-8000-000000000020";q.domain="word";q.mode="sequential";q.count=3;
    q.request_ids[0]=mutable_id;q.request_ids[1]="receipt_missing_00001";q.request_ids[2]="receipt_other_session_01";
    active_query=&q;
    RecoveryReceiptBudget budget{now_us+60000000,Cancel,nullptr};
    if(scenario=="invalid-query")q.count=0;
    if(scenario=="expired")budget.deadline_us=now_us;
    if(scenario=="wide-budget")budget.deadline_us=now_us+91000000;
    if(scenario=="cancel-admission")cancelled=true;
    if(scenario.substr(0,5)=="wifi-")online=false;
    RecoveryReceiptSnapshot result;
    esp_err_t error=FetchStorageRecoveryReceipts(q,budget,&result);
    bool success=scenario=="success"||scenario=="partial-write"||scenario=="header-resume"||
        scenario=="prefetched"||scenario=="chunked"||scenario=="exact-cap"||scenario=="input-mutated"||scenario=="wifi-ready"||
        scenario=="reentry"||scenario=="wifi-source-change";
    Check((error==ESP_OK)==success,"scenario reaches the intended evidence outcome");
    Check(result.error==error,"result and return error agree");
    if(success) {
        Check(result.complete&&result.body&&result.bytes==returned.size(),"entire original response retained");
        Check(std::string(result.body.get(),result.bytes)==returned,"no field or timestamp normalization");
        Check(read_calls>0&&fake.at==returned.size(),"drain SDK prefetch before accepting message");
        Check(result.source_mac[0]==0xb8&&result.source_mac[5]==1,"source identity returned without credentials");
    } else Check(!result.complete&&!result.body&&result.bytes==0,"failure returns no usable partial evidence");
    if(scenario=="wifi-source-change"){
        RecoveryReceiptSnapshot next;
        auto next_error=FetchStorageRecoveryReceipts(q,budget,&next);
        Check(next_error==ESP_ERR_INVALID_STATE&&!next.complete&&!next.body&&initializations==1&&acquires==1,
            "changed WiFi source cannot silently reuse the old boot network policy");
    }
    result.body.reset();
    Check(demands==0&&acquires==releases,"every demand released");
    Check(client_live==0&&closes==cleanups,"every initialized SDK client closed and cleaned");
    Check(caps_live==0,"all bounded buffers freed");
    if(scenario=="normal-mode"||scenario=="storage-caller"||scenario=="invalid-query"||scenario=="expired"||
        scenario=="wide-budget"||scenario=="cancel-admission")Check(owner_calls==0&&initializations==0,"admission failure performs no owner or network work");
    if(owner_calls&&caps_calls>0)Check(zeroizations>0||scenario=="storage-delivery","local credential payload zeroized");
    std::printf("Recovery receipt client: %d checks, %d failures (production client/codec; virtual HTTP/service/clock ports; NOT HIL)\n",checks,failures);
    return failures?1:0;
}
