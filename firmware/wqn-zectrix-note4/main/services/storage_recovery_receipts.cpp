#include "services/storage_recovery_receipts.h"
#include "services/storage_recovery_history.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <new>
#include <string_view>
#include <type_traits>
#include "cJSON.h"
#include "config.h"
#include "device_protocol/receipt_values.h"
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
#include "mbedtls/sha256.h"
#include "runtime/recovery_journal.h"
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
    const std::array<uint8_t,32>* required_pairing = nullptr;
    ~Credentials() { mbedtls_platform_zeroize(&value, sizeof(value)); }
};
esp_err_t ReadCredentials(void* context)
{
    auto* credentials = static_cast<Credentials*>(context);
    // NVS and SHA inputs stay on the storage owner's internal stack. Publish
    // the credential copy only after the requested pairing and Wi-Fi checks.
    Credentials loaded;
    esp_err_t error = LoadStorageRecoveryNetworkCredentialsOnOwner(&loaded.value);
    if (error != ESP_OK) return error;
    if (credentials->required_pairing) {
        const auto& token = loaded.value.access_token;
        const size_t length = strnlen(token, sizeof(token));
        if (length != sizeof(token)-1) return ESP_ERR_INVALID_RESPONSE;
        std::array<uint8_t,32> digest{};
        if (mbedtls_sha256(reinterpret_cast<const uint8_t*>(token), length, digest.data(), 0) != 0)
            return ESP_FAIL;
        if (digest != *credentials->required_pairing) return ESP_ERR_INVALID_STATE;
    }
    if (g_network_configured.load(std::memory_order_acquire)) {
        // The connectivity owner's boot policy cannot silently change under a
        // later source snapshot. Original bytes/credentials stay untouched.
        if (std::memcmp(&g_initial_wifi, &loaded.value.wifi, sizeof(g_initial_wifi)) != 0)
            return ESP_ERR_INVALID_STATE;
    } else {
        error = ConfigureStorageRecoveryConnectivityOnOwner();
        if (error != ESP_OK) return error;
        g_initial_wifi = loaded.value.wifi;
        g_network_configured.store(true, std::memory_order_release);
    }
    credentials->value = loaded.value;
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
    const char* source_response_header = kReceiptSourceResponseHeader;
    size_t response_limit = kMaxReceiptResponseBytes;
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
    if (SameAscii(key,c.source_response_header)) {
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
            if (ch<'0'||ch>'9'||length>c.response_limit/10) { c.error=ESP_ERR_INVALID_SIZE; break; }
            length=length*10+static_cast<unsigned>(ch-'0');
            if (length>c.response_limit) c.error=ESP_ERR_INVALID_SIZE;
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
void Hex(const uint8_t* bytes, size_t count, char* out)
{
    constexpr char hex[]="0123456789abcdef";
    for (size_t i=0;i<count;++i) {out[i*2]=hex[bytes[i]>>4];out[i*2+1]=hex[bytes[i]&15];}
    out[count*2]='\0';
}
void Nonce(char* out)
{
    uint8_t random[16]; esp_fill_random(random,sizeof(random));
    Hex(random, sizeof(random), out);
}
esp_err_t WaitForRecoveryNetwork(const ConnectivityDemand& demand, const RecoveryReceiptBudget& budget)
{
    esp_err_t error = ESP_OK;
    while (!IsConnectivityOnline()) {
        if ((error=BudgetError(budget))!=ESP_OK) return error;
        auto ready=WaitForConnectivity(demand,pdMS_TO_TICKS(250));
        if (ready!=ConnectivityWaitResult::kOnline&&ready!=ConnectivityWaitResult::kTimedOut)
            return ConnectivityWaitResultToEspErr(ready);
    }
    while (!runtime::IsCalibratedLearningTime(runtime::GetWallClockSnapshot(),std::time(nullptr))) {
        if ((error=BudgetError(budget))!=ESP_OK) return error;
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    if ((error=BudgetError(budget))!=ESP_OK) return error;
    return ESP_OK;
}

struct RecoveryBody {
    std::unique_ptr<char,RecoveryReceiptBufferDeleter> bytes;
    size_t size = 0;
};
struct HistoryScratch {
    RecoveryContextPage page;
    std::array<ContextText<64>,kRecoveryContextReceiptPage> receipt_ids{};
};
esp_err_t PostRecoveryRead(const char* path, const StorageRecoveryNetworkCredentials& credentials,
    const char* request_id, const char* request, size_t request_bytes, HttpContext& context,
    int* http_status, RecoveryBody* output)
{
    esp_err_t error = BudgetError(context.budget);
    if (error != ESP_OK) return error;
    char url[256]={};
    int url_size=std::snprintf(url,sizeof(url),"%s%s",WQN_API_BASE,path);
    if (url_size<0||static_cast<size_t>(url_size)>=sizeof(url)) return ESP_ERR_INVALID_SIZE;
    esp_http_client_config_t config={};
    config.url=url;config.method=HTTP_METHOD_POST;config.transport_type=HTTP_TRANSPORT_OVER_SSL;
    config.crt_bundle_attach=esp_crt_bundle_attach;config.disable_auto_redirect=true;
    config.skip_cert_common_name_check=false;config.event_handler=HttpEvent;config.user_data=&context;
    config.timeout_ms=static_cast<int>(std::max<int64_t>(1,std::min<int64_t>(5000,(context.budget.deadline_us-esp_timer_get_time()+999)/1000)));
    config.buffer_size=1024;config.buffer_size_tx=1024;
    ClientOwner client;client.value=esp_http_client_init(&config);
    if (client.value==nullptr) return ESP_ERR_NO_MEM;
    char authorization[72]={};
    std::snprintf(authorization,sizeof(authorization),"Bearer %s",credentials.access_token);
    const std::pair<const char*,const char*> headers[]={
        {"Accept","application/json"},{"Content-Type","application/json"},{"Accept-Encoding","identity"},
        {"Authorization",authorization},{"X-WQN-Protocol","3"},
        {"X-WQN-Request-Id",request_id},{kReceiptSourceRequestHeader,context.mac},{"Connection","close"}};
    for (const auto& header:headers) {
        error=esp_http_client_set_header(client.value,header.first,header.second);
        if (error!=ESP_OK) break;
    }
    mbedtls_platform_zeroize(authorization,sizeof(authorization));
    if (error!=ESP_OK) return error;
    if ((error=ApplyTimeout(context,client.value,5000))!=ESP_OK) return error;
    error=esp_http_client_open(client.value,static_cast<int>(request_bytes));
    if (error!=ESP_OK) return error;
    size_t sent=0;
    while (sent<request_bytes) {
        if ((error=ApplyTimeout(context,client.value,250))!=ESP_OK) return error;
        int count=esp_http_client_write(client.value,request+sent,static_cast<int>(request_bytes-sent));
        if (count<=0||static_cast<size_t>(count)>request_bytes-sent) return ESP_FAIL;
        sent+=static_cast<size_t>(count);
    }
    int64_t length=-1;
    while (true) {
        if ((error=ApplyTimeout(context,client.value,250))!=ESP_OK) return error;
        length=esp_http_client_fetch_headers(client.value);
        if ((error=ApplyTimeout(context,client.value,250))!=ESP_OK) return error;
        if (length!=-ESP_ERR_HTTP_EAGAIN) break;
        vTaskDelay(1);
    }
    *http_status=esp_http_client_get_status_code(client.value);
    if (length<0||*http_status!=200||!context.source_ok||!context.type_ok||!context.cache_ok||
        context.source_headers!=1||context.type_headers!=1||context.cache_headers!=1||
        (context.length_headers&&context.transfer_headers)) return ESP_ERR_INVALID_RESPONSE;
    if (length>static_cast<int64_t>(context.response_limit)) return ESP_ERR_INVALID_SIZE;
    if (context.length_headers&&length!=context.content_length) return ESP_ERR_INVALID_RESPONSE;
    std::unique_ptr<char,RecoveryReceiptBufferDeleter> body(
        static_cast<char*>(heap_caps_malloc(context.response_limit+1,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT)));
    if (!body) return ESP_ERR_NO_MEM;
    size_t received=0;
    // A complete SDK parser may still own unread prefetched bytes. Drain its
    // buffer until read returns zero, then separately require message completion.
    while (true) {
        if ((error=ApplyTimeout(context,client.value,250))!=ESP_OK) return error;
        int wanted=static_cast<int>(std::min<size_t>(256,context.response_limit+1-received));
        int count=esp_http_client_read(client.value,body.get()+received,wanted);
        if ((error=ApplyTimeout(context,client.value,250))!=ESP_OK) return error;
        if (count==-ESP_ERR_HTTP_EAGAIN) {
            // The SDK retains its parser and buffered bytes. Poll the same
            // response under the original deadline and cancellation budget.
            vTaskDelay(1);
            continue;
        }
        if (count<0) return ESP_FAIL;
        if (count==0) {
            if (!esp_http_client_is_complete_data_received(client.value)) return ESP_ERR_INVALID_RESPONSE;
            break;
        }
        if (count>wanted) return ESP_ERR_INVALID_SIZE;
        received+=static_cast<size_t>(count);
        if (received>context.response_limit) return ESP_ERR_INVALID_SIZE;
    }
    if (received==0||(context.length_headers&&received!=static_cast<size_t>(context.content_length))) return ESP_ERR_INVALID_RESPONSE;
    body.get()[received]='\0';
    output->bytes=std::move(body);
    output->size=received;
    return ESP_OK;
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
    Hex(result->source_mac.data(),result->source_mac.size(),context.mac);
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
    if ((error=WaitForRecoveryNetwork(demand,budget))!=ESP_OK) return fail(error);
    RecoveryBody body;
    error=PostRecoveryRead("/v3/study/observations/receipts", credentials.value,
        result->request_id, request, request_bytes, context, &result->http_status, &body);
    if (error!=ESP_OK) return fail(error);
    error=ValidateReceiptResponse(query.value->view,result->request_id,body.bytes.get(),body.size);
    if (error!=ESP_OK) return fail(error);
    if ((error=BudgetError(budget))!=ESP_OK) return fail(error);
    result->body=std::move(body.bytes);result->bytes=body.size;result->complete=true;result->error=ESP_OK;
    return ESP_OK;
}

esp_err_t FetchStorageRecoveryHistory(const RecoveryHistoryQuery& input, const RecoveryReceiptBudget& deadline,
    const RecoveryHistorySink& callbacks, RecoveryHistoryProof* result)
{
    if (!result) return ESP_ERR_INVALID_ARG;
    BusyOwner busy;
    if (!busy.held) return ESP_ERR_INVALID_STATE;
    *result = {};
    const auto fail = [&](esp_err_t error) { return result->error = error; };
    if (IsStorageServiceTask() || !runtime::IsStorageEvidenceBootModeActive()) return fail(ESP_ERR_INVALID_STATE);

    const auto query = input;
    const auto budget = deadline;
    const auto sink = callbacks;
    const auto text = [](const auto& value) {
        return std::string_view(value.data(), strnlen(value.data(), value.size()));
    };
    ContextExpectation expected;
    expected.user_id = text(query.user_id);
    expected.device_id = text(query.device_id);
    expected.session_id = text(query.session_id);
    switch (query.domain) {
    case RecoveryHistoryDomain::kWord: expected.domain = "word"; break;
    case RecoveryHistoryDomain::kNote: expected.domain = "note"; break;
    default: return fail(ESP_ERR_INVALID_ARG);
    }
    const auto any_byte = [](const auto& bytes) {
        return std::any_of(bytes.begin(), bytes.end(), [](uint8_t byte) { return byte != 0; });
    };
    static_assert(runtime::kRecoveryJournalMaxRecords <= UINT16_MAX);
    if (!sink.stage || (query.receipt_count && !sink.receipt_id) ||
        query.receipt_count > runtime::kRecoveryJournalMaxRecords ||
        !values::Uuid(expected.user_id) || !values::Uuid(expected.device_id) ||
        !values::Uuid(expected.session_id) || !any_byte(query.manifest_sha256) ||
        !any_byte(query.elf_sha256) || !any_byte(query.pairing_binding) ||
        !SecureBase(WQN_API_BASE)) return fail(ESP_ERR_INVALID_ARG);

    const int64_t now = esp_timer_get_time();
    if (budget.deadline_us <= now) return fail(ESP_ERR_TIMEOUT);
    if (budget.deadline_us - now > kMaximumBudgetUs) return fail(ESP_ERR_INVALID_ARG);
    esp_err_t error = BudgetError(budget);
    if (error != ESP_OK) return fail(error);

    std::array<uint8_t,6> mac{};
    error = esp_read_mac(mac.data(), ESP_MAC_WIFI_STA);
    if (error != ESP_OK) return fail(error);
    if ((mac[0]&1) != 0 || !any_byte(mac) || mac != query.source_mac) return fail(ESP_ERR_INVALID_STATE);
    const esp_app_desc_t* app = esp_app_get_description();
    if (!app) return fail(ESP_FAIL);
    static_assert(sizeof(app->app_elf_sha256) == sizeof(query.elf_sha256));
    if (std::memcmp(app->app_elf_sha256, query.elf_sha256.data(), query.elf_sha256.size()) != 0)
        return fail(ESP_ERR_INVALID_STATE);
    const size_t version_size = strnlen(app->version, sizeof(app->version));
    if (version_size == 0 || version_size == sizeof(app->version)) return fail(ESP_ERR_INVALID_SIZE);

    void* storage = heap_caps_malloc(sizeof(HistoryScratch), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!storage) return fail(ESP_ERR_NO_MEM);
    static_assert(std::is_trivially_destructible_v<HistoryScratch>);
    std::unique_ptr<HistoryScratch,decltype(&heap_caps_free)> scratch(new(storage) HistoryScratch{}, heap_caps_free);
    Credentials credentials;
    credentials.required_pairing = &query.pairing_binding;
    error = ExecuteStorageTransactionNamed(ReadCredentials, &credentials, "recovery-history-credentials");
    if (error != ESP_OK) return fail(error);
    if ((error = BudgetError(budget)) != ESP_OK) return fail(error);
    auto demand = AcquireConnectivityDemand(ConnectivityDemandReason::kCloudInteractive,
        "recovery-history", __FILE__, __LINE__);
    if (!demand) return fail(ESP_ERR_INVALID_STATE);
    if ((error = WaitForRecoveryNetwork(demand, budget)) != ESP_OK) return fail(error);

    char source_mac[13], nonce[33], manifest_sha256[65], elf_sha256[65], request_id[33];
    Hex(mac.data(), mac.size(), source_mac);
    Hex(query.manifest_sha256.data(), query.manifest_sha256.size(), manifest_sha256);
    Hex(query.elf_sha256.data(), query.elf_sha256.size(), elf_sha256);
    Nonce(nonce);
    if (g_recovery_boot_id[0] == '\0') Nonce(g_recovery_boot_id);
    expected.source_mac = source_mac;
    expected.nonce = nonce;
    expected.manifest_sha256 = manifest_sha256;
    expected.elf_sha256 = elf_sha256;
    expected.request_id = std::string_view(request_id, 32);
    const auto fetch = [&]() -> esp_err_t {
        esp_err_t status = WaitForRecoveryNetwork(demand, budget);
        if (status != ESP_OK) return status;
        Nonce(request_id);
        char* request = nullptr;
        size_t bytes = 0;
        status = BuildRecoveryContextRequest(expected, g_recovery_boot_id,
            std::string_view(app->version, version_size), &request, &bytes);
        std::unique_ptr<char,JsonTextDeleter> request_owner(request);
        if (status != ESP_OK) return status;
        HttpContext http;
        http.budget = budget;
        http.source_response_header = kRecoveryContextSourceResponseHeader;
        http.response_limit = kRecoveryContextResponseLimit;
        std::memcpy(http.mac, source_mac, sizeof(http.mac));
        RecoveryBody response;
        result->http_status = 0;
        status = PostRecoveryRead("/v3/study/recovery/context", credentials.value, request_id,
            request, bytes, http, &result->http_status, &response);
        if (status != ESP_OK) return status;
        if ((status = BudgetError(budget)) != ESP_OK) return status;
        status = DecodeRecoveryContextPage(expected, http.mac,
            std::string_view(response.bytes.get(), response.size), &scratch->page);
        if (status != ESP_OK) return status;
        if ((status = BudgetError(budget)) != ESP_OK) return status;
        status = sink.stage(scratch->page, sink.context);
        return status == ESP_OK ? BudgetError(budget) : status;
    };
    if ((error = fetch()) != ESP_OK) return fail(error);
    const auto digest = scratch->page.context_sha256;
    const auto mode = scratch->page.session.mode;
    const uint16_t pins = scratch->page.session.snapshot_count;
    const uint16_t candidates = scratch->page.session.candidate_count;
    expected.context_sha256 = text(digest);
    expected.receipt_mode = text(mode);

    const auto fetch_parts = [&](ContextPart part, size_t total, size_t stride) -> esp_err_t {
        expected.part = part;
        expected.total = total;
        for (size_t offset = 0; offset < total; offset += stride) {
            expected.offset = offset;
            const esp_err_t status = fetch();
            if (status != ESP_OK) return status;
        }
        return ESP_OK;
    };
    if ((error = fetch_parts(ContextPart::kPins, pins, kRecoveryContextPinPage)) != ESP_OK ||
        (error = fetch_parts(ContextPart::kCandidates, candidates, kRecoveryContextCandidatePage)) != ESP_OK)
        return fail(error);

    expected.part = ContextPart::kReceipts;
    expected.offset = 0;
    for (size_t at = 0; at < query.receipt_count; at += kRecoveryContextReceiptPage) {
        expected.total = std::min(kRecoveryContextReceiptPage, query.receipt_count-at);
        for (size_t i = 0; i < expected.total; ++i) {
            if ((error = BudgetError(budget)) != ESP_OK) return fail(error);
            auto& id = scratch->receipt_ids[i];
            id = {};
            if ((error = sink.receipt_id(at+i, &id, sink.context)) != ESP_OK) return fail(error);
            if (id.back() != '\0') return fail(ESP_ERR_INVALID_ARG);
            expected.receipt_ids[i] = text(id);
        }
        if ((error = fetch()) != ESP_OK) return fail(error);
    }
    error = ExecuteStorageTransactionNamed(ReadCredentials, &credentials, "recovery-history-pairing-recheck");
    if (error != ESP_OK) return fail(error);
    if ((error = BudgetError(budget)) != ESP_OK) return fail(error);
    result->context_sha256 = digest;
    result->pins = pins;
    result->candidates = candidates;
    result->receipts = static_cast<uint16_t>(query.receipt_count);
    result->complete = true;
    return result->error = ESP_OK;
}
}  // namespace wqn::services
