// Production client + production codec. Network/service/time/allocator ports,
// synthetic credentials only. No socket, device, Flash or real provider.
#include "ports.h"
#include <fstream>
#include <iterator>
#include <map>
#include <vector>
#include "cJSON.h"
#include "storage.h"
#include "runtime/wall_clock.h"
#include "services/storage_recovery_receipts.h"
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
ReceiptQuery* active_query=nullptr;
bool reentry_attempted=false;
struct FakeClient {esp_http_client_config_t config{};size_t at=0;int status=0;} fake;
void Check(bool good,const char* label){++checks;if(!good){++failures;std::printf("FAIL recovery-receipt: %s\n",label);}}
int64_t esp_timer_get_time(){return now_us;}
void vTaskDelay(uint32_t ticks){now_us+=static_cast<int64_t>(ticks)*1000;}
void* heap_caps_malloc(size_t n,int){
    ++caps_calls;
    if((scenario=="query-allocation"&&caps_calls==1)||(scenario=="body-allocation"&&caps_calls==2))return nullptr;
    void* p=std::malloc(n);if(p)++caps_live;return p;
}
void heap_caps_free(void* p){if(p){--caps_live;std::free(p);}}
void mbedtls_platform_zeroize(void* p,size_t n){++zeroizations;volatile unsigned char* out=static_cast<volatile unsigned char*>(p);while(n--)*out++=0;}
void esp_fill_random(void* p,size_t n){auto* out=static_cast<uint8_t*>(p);for(size_t i=0;i<n;++i)out[i]=random_byte++; }
esp_err_t esp_read_mac(uint8_t* out,int){
    uint8_t mac[]={0xb8,0x06,0,0,0,1};std::memcpy(out,mac,6);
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
    if(scenario=="wifi-source-change"&&owner_calls>1)std::strcpy(out->wifi.slots[0].ssid,"Changed");
    std::memset(out->access_token,'a',64);return ESP_OK;
}
}
namespace wqn::runtime {
bool IsStorageEvidenceBootModeActive(){return scenario!="normal-mode";}
WallClockSnapshot GetWallClockSnapshot(){return {scenario=="clock-timeout"?WallClockSource::kUnknown:WallClockSource::kSntp,0,false};}
}
namespace wqn::services {
bool IsStorageServiceTask(){return storage_owner||scenario=="storage-caller";}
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
    Check(std::string(config->url)=="https://synthetic.invalid/api/esp32/v3/study/observations/receipts","fixed maintenance endpoint");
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
    Check(sent_headers["X-WQN-Source-Mac"]=="b80600000001"&&sent_headers["X-WQN-Protocol"]=="3","actual device MAC opts into bound profile");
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
cJSON* Field(cJSON* o,const char* k){return cJSON_GetObjectItemCaseSensitive(o,k);}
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
    return scenario=="prefetched"||((fake.at==returned.size())&&scenario!="incomplete-message");
}
int esp_http_client_read(esp_http_client_handle_t,char* out,int n){
    ++read_calls;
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
int main(int argc,char** argv){
    if(argc!=3)return 2;
    scenario=argv[1];
    std::ifstream in(argv[2]);golden.assign(std::istreambuf_iterator<char>(in),{});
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
