#include "services/storage_recovery_receipts.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <new>
#include <string_view>
#include "cJSON.h"
#include "config.h"
#include "esp_app_desc.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_mac.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mbedtls/platform_util.h"
#include "runtime/storage_evidence.h"
#include "runtime/wall_clock.h"
#include "services/connectivity_service.h"
#include "services/storage_service.h"
#include "storage.h"

namespace wqn::services {
namespace {
using namespace protocol::outbox;
constexpr int64_t kMaximumBudgetUs = 90LL*1000000;
std::atomic_flag g_receipt_busy = ATOMIC_FLAG_INIT;
std::atomic<bool> g_network_configured{false};
WifiCredentialStore g_initial_wifi; // Immutable after release publication.
char g_recovery_boot_id[65] = {}; // Protected by g_receipt_busy across callers.
struct BusyOwner {
    bool held = !g_receipt_busy.test_and_set(std::memory_order_acquire);
    ~BusyOwner() { if (held) g_receipt_busy.clear(std::memory_order_release); }
};
struct Credentials {
    StorageRecoveryNetworkCredentials value;
    ~Credentials() { mbedtls_platform_zeroize(&value, sizeof(value)); }
};
esp_err_t ReadCredentials(void* context)
{
    auto* credentials = static_cast<Credentials*>(context);
    esp_err_t error = LoadStorageRecoveryNetworkCredentialsOnOwner(&credentials->value);
    if (error != ESP_OK) return error;
    if (g_network_configured.load(std::memory_order_acquire)) {
        // The connectivity owner's boot policy cannot silently change under a
        // later source snapshot. Original bytes/credentials stay untouched.
        return std::memcmp(&g_initial_wifi, &credentials->value.wifi, sizeof(g_initial_wifi)) == 0
            ? ESP_OK : ESP_ERR_INVALID_STATE;
    }
    error = ConfigureStorageRecoveryConnectivityOnOwner();
    if (error != ESP_OK) return error;
    g_initial_wifi = credentials->value.wifi;
    g_network_configured.store(true, std::memory_order_release);
    return ESP_OK;
}
struct OwnedQuery {
    ReceiptQuery view;
    std::array<std::array<char,37>,3> uuids{};
    std::array<std::array<char,65>,kMaxReceiptIds> ids{};
    char domain[5] = {}, mode[16] = {};
    explicit OwnedQuery(const ReceiptQuery& q)
    {
        const auto copy = [](char* out, std::string_view text) {
            std::memcpy(out,text.data(),text.size()); return std::string_view(out,text.size());
        };
        view.user_id = copy(uuids[0].data(),q.user_id);
        view.device_id = copy(uuids[1].data(),q.device_id);
        view.session_id = copy(uuids[2].data(),q.session_id);
        view.domain = copy(domain,q.domain); view.mode = copy(mode,q.mode);
        view.count = q.count;
        for (size_t i=0;i<q.count;++i) view.request_ids[i] = copy(ids[i].data(),q.request_ids[i]);
    }
};
struct QueryOwner {
    OwnedQuery* value = nullptr;
    ~QueryOwner() { if (value) { value->~OwnedQuery(); heap_caps_free(value); } }
};
struct JsonTextDeleter { void operator()(char* value) const { if (value) cJSON_free(value); } };
struct ClientOwner {
    esp_http_client_handle_t value = nullptr;
    ~ClientOwner() { if (value) { esp_http_client_close(value); esp_http_client_cleanup(value); } }
};
esp_err_t BudgetError(const RecoveryReceiptBudget& b)
{
    if (b.cancelled != nullptr && b.cancelled(b.context)) return ESP_ERR_INVALID_STATE;
    return esp_timer_get_time() >= b.deadline_us ? ESP_ERR_TIMEOUT : ESP_OK;
}
struct HttpContext {
    RecoveryReceiptBudget budget;
    esp_err_t error = ESP_OK;
    char mac[13] = {};
    size_t header_bytes = 0;
    unsigned headers = 0, source_headers = 0, type_headers = 0, cache_headers = 0, length_headers = 0, transfer_headers = 0, encoding_headers = 0;
    int64_t content_length = -1;
    bool source_ok = false, type_ok = false, cache_ok = false;
};
bool SameAscii(std::string_view a, std::string_view b)
{
    if (a.size()!=b.size()) return false;
    for (size_t i=0;i<a.size();++i) {
        const auto lower=[](char c){return c>='A'&&c<='Z' ? c+('a'-'A') : c;};
        if (lower(a[i])!=lower(b[i])) return false;
    }
    return true;
}
esp_err_t ApplyTimeout(HttpContext& context, esp_http_client_handle_t client, int maximum)
{
    if (context.error == ESP_OK) context.error = BudgetError(context.budget);
    if (context.error != ESP_OK) {
        (void)esp_http_client_set_timeout_ms(client,1);
        return context.error;
    }
    int64_t remaining = (context.budget.deadline_us-esp_timer_get_time()+999)/1000;
    int timeout = static_cast<int>(std::max<int64_t>(1,std::min<int64_t>(maximum,remaining)));
    esp_err_t error = esp_http_client_set_timeout_ms(client,timeout);
    if (error != ESP_OK) context.error = error;
    return context.error;
}
bool NoStore(std::string_view value)
{
    while (!value.empty()) {
        size_t comma=value.find(',');
        auto part=value.substr(0,comma);
        while (!part.empty()&&(part.front()==' '||part.front()=='\t')) part.remove_prefix(1);
        while (!part.empty()&&(part.back()==' '||part.back()=='\t')) part.remove_suffix(1);
        if (SameAscii(part,"no-store")) return true;
        if (comma==std::string_view::npos) break;
        value.remove_prefix(comma+1);
    }
    return false;
}
esp_err_t HttpEvent(esp_http_client_event_t* event)
{
    if (event == nullptr || event->user_data == nullptr) return ESP_ERR_INVALID_ARG;
    auto& c=*static_cast<HttpContext*>(event->user_data);
    if (event->event_id == HTTP_EVENT_ON_DATA) {
        // SDK fill-buffer loops can perform more than one socket read. Update
        // their timeout on each callback, not just before the outer read call.
        return ApplyTimeout(c,event->client,250);
    }
    if (event->event_id == HTTP_EVENT_REDIRECT) c.error=ESP_ERR_INVALID_RESPONSE;
    if (event->event_id != HTTP_EVENT_ON_HEADER) return c.error;
    if (event->header_key == nullptr || event->header_value == nullptr) return c.error=ESP_ERR_INVALID_RESPONSE;
    size_t key_size=strnlen(event->header_key,129),value_size=strnlen(event->header_value,2049);
    if (key_size==0||key_size>128||value_size>2048||++c.headers>64||
        c.header_bytes+key_size+value_size>8192) return c.error=ESP_ERR_INVALID_SIZE;
    c.header_bytes+=key_size+value_size;
    std::string_view key(event->header_key,key_size),value(event->header_value,value_size);
    // A prior non-final response observed by the SDK cannot supply authority
    // for the following response. No automatic auth/redirect follow-up exists.
    int previous=esp_http_client_get_status_code(event->client);
    if (previous > 0 && previous != 200) c.error=ESP_ERR_INVALID_RESPONSE;
    if (SameAscii(key,kReceiptSourceResponseHeader)) {
        if (++c.source_headers!=1) c.error=ESP_ERR_INVALID_RESPONSE;
        c.source_ok=value==c.mac;
    } else if (SameAscii(key,"Content-Type")) {
        if (++c.type_headers!=1) c.error=ESP_ERR_INVALID_RESPONSE;
        c.type_ok=SameAscii(value,"application/json")||SameAscii(value,"application/json; charset=utf-8");
    } else if (SameAscii(key,"Cache-Control")) {
        if (++c.cache_headers!=1) c.error=ESP_ERR_INVALID_RESPONSE;
        c.cache_ok=NoStore(value);
    } else if (SameAscii(key,"Content-Encoding")) {
        if (++c.encoding_headers!=1||!SameAscii(value,"identity")) c.error=ESP_ERR_INVALID_RESPONSE;
    } else if (SameAscii(key,"Content-Length")) {
        if (++c.length_headers!=1||value.empty()) c.error=ESP_ERR_INVALID_RESPONSE;
        uint64_t length=0;
        for (char ch:value) {
            if (ch<'0'||ch>'9'||length>kMaxReceiptResponseBytes/10) { c.error=ESP_ERR_INVALID_SIZE; break; }
            length=length*10+static_cast<unsigned>(ch-'0');
            if (length>kMaxReceiptResponseBytes) c.error=ESP_ERR_INVALID_SIZE;
        }
        c.content_length=static_cast<int64_t>(length);
    } else if (SameAscii(key,"Transfer-Encoding")) {
        if (++c.transfer_headers!=1||!SameAscii(value,"chunked")) c.error=ESP_ERR_INVALID_RESPONSE;
    }
    return c.error; // SDK may ignore callback return; caller checks sticky error.
}
bool SecureBase(std::string_view base)
{
    if (base.substr(0,8)!="https://"||base.size()<=8) return false;
    for (char c:base) if (static_cast<unsigned char>(c)<=32||c=='@'||c=='?'||c=='#'||c=='\\') return false;
    return base.back()!='/';
}
void Nonce(char* out)
{
    uint8_t random[16]; esp_fill_random(random,sizeof(random));
    constexpr char hex[]="0123456789abcdef";
    for (size_t i=0;i<sizeof(random);++i) {out[i*2]=hex[random[i]>>4];out[i*2+1]=hex[random[i]&15];}
    out[32]='\0';
}
}  // namespace

void RecoveryReceiptBufferDeleter::operator()(char* value) const { if (value) heap_caps_free(value); }

esp_err_t FetchStorageRecoveryReceipts(const ReceiptQuery& input, const RecoveryReceiptBudget& budget,
    RecoveryReceiptSnapshot* result)
{
    if (result==nullptr) return ESP_ERR_INVALID_ARG;
    *result={};
    const auto fail=[&](esp_err_t error){result->error=error;return error;};
    if (IsStorageServiceTask()||!runtime::IsStorageEvidenceBootModeActive()) return fail(ESP_ERR_INVALID_STATE);
    if (ValidateReceiptQuery(input)!=ESP_OK||!SecureBase(WQN_API_BASE)) return fail(ESP_ERR_INVALID_ARG);
    int64_t now=esp_timer_get_time();
    if (budget.deadline_us<=now) return fail(ESP_ERR_TIMEOUT);
    if (budget.deadline_us-now>kMaximumBudgetUs) return fail(ESP_ERR_INVALID_ARG);
    esp_err_t error=BudgetError(budget);
    if (error!=ESP_OK) return fail(error);
    BusyOwner busy;
    if (!busy.held) return fail(ESP_ERR_INVALID_STATE);
    QueryOwner query;
    void* storage=heap_caps_malloc(sizeof(OwnedQuery),MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT);
    if (storage==nullptr) return fail(ESP_ERR_NO_MEM);
    query.value=new(storage) OwnedQuery(input);
    Credentials credentials;
    error=ExecuteStorageTransactionNamed(ReadCredentials,&credentials,"recovery-receipt-credentials");
    if (error!=ESP_OK) return fail(error);
    if ((error=BudgetError(budget))!=ESP_OK) return fail(error);
    error=esp_read_mac(result->source_mac.data(),ESP_MAC_WIFI_STA);
    if (error!=ESP_OK) return fail(error);
    if ((result->source_mac[0]&1)!=0||
        std::all_of(result->source_mac.begin(),result->source_mac.end(),[](uint8_t c){return c==0;}))
        return fail(ESP_ERR_INVALID_RESPONSE);
    HttpContext context; context.budget=budget;
    for (size_t i=0;i<result->source_mac.size();++i)
        std::snprintf(context.mac+i*2,3,"%02x",result->source_mac[i]);
    Nonce(result->request_id);
    if (g_recovery_boot_id[0]=='\0') Nonce(g_recovery_boot_id);
    const esp_app_desc_t* app=esp_app_get_description();
    if (app==nullptr) return fail(ESP_FAIL);
    size_t version_size=strnlen(app->version,sizeof(app->version));
    if (version_size==0||version_size==sizeof(app->version)) return fail(ESP_ERR_INVALID_SIZE);
    ReceiptMetadata metadata{result->request_id,g_recovery_boot_id,std::string_view(app->version,version_size)};
    char* request=nullptr;size_t request_bytes=0;
    error=BuildReceiptRequest(query.value->view,metadata,&request,&request_bytes);
    std::unique_ptr<char,JsonTextDeleter> request_owner(request);
    if (error!=ESP_OK) return fail(error);
    auto demand=AcquireConnectivityDemand(ConnectivityDemandReason::kCloudInteractive,
        "recovery-receipts",__FILE__,__LINE__);
    if (!demand) return fail(ESP_ERR_INVALID_STATE);
    while (!IsConnectivityOnline()) {
        if ((error=BudgetError(budget))!=ESP_OK) return fail(error);
        auto ready=WaitForConnectivity(demand,pdMS_TO_TICKS(250));
        if (ready!=ConnectivityWaitResult::kOnline&&ready!=ConnectivityWaitResult::kTimedOut)
            return fail(ConnectivityWaitResultToEspErr(ready));
    }
    while (!runtime::IsCalibratedLearningTime(runtime::GetWallClockSnapshot(),std::time(nullptr))) {
        if ((error=BudgetError(budget))!=ESP_OK) return fail(error);
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    if ((error=BudgetError(budget))!=ESP_OK) return fail(error);
    char url[256]={};
    int url_size=std::snprintf(url,sizeof(url),"%s/v3/study/observations/receipts",WQN_API_BASE);
    if (url_size<0||static_cast<size_t>(url_size)>=sizeof(url)) return fail(ESP_ERR_INVALID_SIZE);
    esp_http_client_config_t config={};
    config.url=url;config.method=HTTP_METHOD_POST;config.transport_type=HTTP_TRANSPORT_OVER_SSL;
    config.crt_bundle_attach=esp_crt_bundle_attach;config.disable_auto_redirect=true;
    config.skip_cert_common_name_check=false;config.event_handler=HttpEvent;config.user_data=&context;
    config.timeout_ms=static_cast<int>(std::max<int64_t>(1,std::min<int64_t>(5000,(budget.deadline_us-esp_timer_get_time()+999)/1000)));
    config.buffer_size=1024;config.buffer_size_tx=1024;
    ClientOwner client;client.value=esp_http_client_init(&config);
    if (client.value==nullptr) return fail(ESP_ERR_NO_MEM);
    char authorization[72]={};
    std::snprintf(authorization,sizeof(authorization),"Bearer %s",credentials.value.access_token);
    const std::pair<const char*,const char*> headers[]={
        {"Accept","application/json"},{"Content-Type","application/json"},{"Accept-Encoding","identity"},
        {"Authorization",authorization},{"X-WQN-Protocol","3"},
        {"X-WQN-Request-Id",result->request_id},{kReceiptSourceRequestHeader,context.mac},{"Connection","close"}};
    for (const auto& header:headers) {
        error=esp_http_client_set_header(client.value,header.first,header.second);
        if (error!=ESP_OK) break;
    }
    mbedtls_platform_zeroize(authorization,sizeof(authorization));
    if (error!=ESP_OK) return fail(error);
    if ((error=ApplyTimeout(context,client.value,5000))!=ESP_OK) return fail(error);
    error=esp_http_client_open(client.value,static_cast<int>(request_bytes));
    if (error!=ESP_OK) return fail(error);
    size_t sent=0;
    while (sent<request_bytes) {
        if ((error=ApplyTimeout(context,client.value,250))!=ESP_OK) return fail(error);
        int count=esp_http_client_write(client.value,request+sent,static_cast<int>(request_bytes-sent));
        if (count<=0||static_cast<size_t>(count)>request_bytes-sent) return fail(ESP_FAIL);
        sent+=static_cast<size_t>(count);
    }
    int64_t length=-1;
    while (true) {
        if ((error=ApplyTimeout(context,client.value,250))!=ESP_OK) return fail(error);
        length=esp_http_client_fetch_headers(client.value);
        if ((error=ApplyTimeout(context,client.value,250))!=ESP_OK) return fail(error);
        if (length!=-ESP_ERR_HTTP_EAGAIN) break;
        vTaskDelay(1);
    }
    result->http_status=esp_http_client_get_status_code(client.value);
    if (length<0||result->http_status!=200||!context.source_ok||!context.type_ok||!context.cache_ok||
        context.source_headers!=1||context.type_headers!=1||context.cache_headers!=1||
        (context.length_headers&&context.transfer_headers)) return fail(ESP_ERR_INVALID_RESPONSE);
    if (length>static_cast<int64_t>(kMaxReceiptResponseBytes)) return fail(ESP_ERR_INVALID_SIZE);
    if (context.length_headers&&length!=context.content_length) return fail(ESP_ERR_INVALID_RESPONSE);
    std::unique_ptr<char,RecoveryReceiptBufferDeleter> body(
        static_cast<char*>(heap_caps_malloc(kMaxReceiptResponseBytes+1,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT)));
    if (!body) return fail(ESP_ERR_NO_MEM);
    size_t received=0;
    // A complete SDK parser may still own unread prefetched bytes. Drain its
    // buffer until read returns zero, then separately require message completion.
    while (true) {
        if ((error=ApplyTimeout(context,client.value,250))!=ESP_OK) return fail(error);
        int wanted=static_cast<int>(std::min<size_t>(256,kMaxReceiptResponseBytes+1-received));
        int count=esp_http_client_read(client.value,body.get()+received,wanted);
        if ((error=ApplyTimeout(context,client.value,250))!=ESP_OK) return fail(error);
        if (count==-ESP_ERR_HTTP_EAGAIN) {
            // The SDK retains its parser and buffered bytes. Poll the same
            // response under the original deadline and cancellation budget.
            vTaskDelay(1);
            continue;
        }
        if (count<0) return fail(ESP_FAIL);
        if (count==0) {
            if (!esp_http_client_is_complete_data_received(client.value)) return fail(ESP_ERR_INVALID_RESPONSE);
            break;
        }
        if (count>wanted) return fail(ESP_ERR_INVALID_SIZE);
        received+=static_cast<size_t>(count);
        if (received>kMaxReceiptResponseBytes) return fail(ESP_ERR_INVALID_SIZE);
    }
    if (received==0||(context.length_headers&&received!=static_cast<size_t>(context.content_length))) return fail(ESP_ERR_INVALID_RESPONSE);
    body.get()[received]='\0';
    error=ValidateReceiptResponse(query.value->view,result->request_id,body.get(),received);
    if (error!=ESP_OK) return fail(error);
    if ((error=BudgetError(budget))!=ESP_OK) return fail(error);
    result->body=std::move(body);result->bytes=received;result->complete=true;result->error=ESP_OK;
    return ESP_OK;
}
}  // namespace wqn::services
