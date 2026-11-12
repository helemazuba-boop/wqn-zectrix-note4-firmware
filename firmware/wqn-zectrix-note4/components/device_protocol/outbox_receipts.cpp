#include "device_protocol/outbox_receipts.h"

#include <cmath>
#include <cstring>
#include <initializer_list>
#include <memory>
#include "cJSON.h"
#include "device_protocol/json_build_helpers.h"
#include "device_protocol/json_depth_guard.h"
#include "device_protocol/json_syntax_probe.h"
#include "device_protocol/v3.h"

namespace wqn::protocol::outbox {
namespace {
using JsonOwner = std::unique_ptr<cJSON, decltype(&cJSON_Delete)>;
bool UrlId(std::string_view value)
{
    if (value.size() < 16 || value.size() > 64) return false;
    for (char c : value) if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
        (c >= '0' && c <= '9') || c == '_' || c == '-')) return false;
    return true;
}
bool Uuid(std::string_view value)
{
    if (value.size() != 36) return false;
    for (size_t i = 0; i < value.size(); ++i) {
        const char c = value[i];
        if (i == 8 || i == 13 || i == 18 || i == 23) { if (c != '-') return false; }
        else if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) return false;
    }
    return true;
}
bool SameUuid(std::string_view a, std::string_view b)
{
    if (!Uuid(a) || !Uuid(b)) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        const auto lower = [](char c) { return c >= 'A' && c <= 'F' ? c + ('a' - 'A') : c; };
        if (lower(a[i]) != lower(b[i])) return false;
    }
    return true;
}
bool OneOf(std::string_view value, std::initializer_list<std::string_view> choices)
{
    for (auto choice : choices) if (value == choice) return true;
    return false;
}
bool Mode(std::string_view domain, std::string_view mode)
{
    return domain == "word"
        ? OneOf(mode, {"sequential", "random", "dictionary", "review", "intake", "shuffle", "mistakes"})
        : domain == "note" && OneOf(mode, {"sequential", "recent"});
}
bool Keys(cJSON* object, std::initializer_list<const char*> names)
{
    if (!cJSON_IsObject(object) || static_cast<size_t>(cJSON_GetArraySize(object)) != names.size()) return false;
    for (const char* name : names) if (cJSON_GetObjectItemCaseSensitive(object, name) == nullptr) return false;
    return true; // Exact count + each required name also rejects duplicate names.
}
cJSON* Field(cJSON* object, const char* name) { return cJSON_GetObjectItemCaseSensitive(object, name); }
std::string_view Text(cJSON* object, const char* name)
{
    cJSON* field = Field(object, name);
    return cJSON_IsString(field) && field->valuestring != nullptr ? std::string_view(field->valuestring) : std::string_view{};
}
bool Counter(cJSON* object, const char* name)
{
    cJSON* value = Field(object, name);
    return cJSON_IsNumber(value) && std::isfinite(value->valuedouble) && value->valuedouble >= 0 &&
        value->valuedouble <= static_cast<double>(v3::kMaxSafeJsonInteger) &&
        std::floor(value->valuedouble) == value->valuedouble;
}
// Match the authoritative Zod ISO datetime profile: Gregorian date, seconds,
// optional fraction, and Z or +/-HH:MM. Preserve original bytes.
bool Timestamp(std::string_view t)
{
    if (t.size() < 20) return false;
    const auto number = [&](size_t i, size_t n) {
        if (i > t.size() || n > t.size() - i) return -1;
        int value = 0;
        for (size_t j = 0; j < n; ++j) { char c = t[i+j]; if (c < '0' || c > '9') return -1; value = value*10+c-'0'; }
        return value;
    };
    int year = number(0, 4), month = number(5, 2), day = number(8, 2);
    int hour = number(11, 2), minute = number(14, 2);
    if (year < 0 || month < 1 || month > 12 || t[4] != '-' || t[7] != '-' || t[10] != 'T' ||
        t[13] != ':' || hour < 0 || hour > 23 || minute < 0 || minute > 59) return false;
    const int days[] = {31,28,31,30,31,30,31,31,30,31,30,31};
    int maximum = days[month-1] + (month == 2 && year%4 == 0 && (year%100 != 0 || year%400 == 0) ? 1 : 0);
    if (day < 1 || day > maximum) return false;
    size_t i = 16;
    if (t[i] == ':') {
        int seconds = number(i+1, 2);
        if (seconds < 0 || seconds > 59) return false;
        i += 3;
        if (i < t.size() && t[i] == '.') {
            size_t start = ++i;
            while (i < t.size() && t[i] >= '0' && t[i] <= '9') ++i;
            if (i == start) return false;
        }
    } else return false;
    if (i >= t.size()) return false;
    if (t[i] == 'Z') return i+1 == t.size();
    return (t[i] == '+' || t[i] == '-') && t.size()-i == 6 &&
        number(i+1,2) >= 0 && number(i+1,2) <= 23 && t[i+3] == ':' &&
        number(i+4,2) >= 0 && number(i+4,2) <= 59;
}
bool AddText(cJSON* root, const char* name, std::string_view text)
{
    // Every caller has validated a bounded string. Make a NUL-terminated
    // stack copy instead of depending on the caller's view termination.
    if (text.size() > 64) return false;
    char buffer[65] = {};
    std::memcpy(buffer, text.data(), text.size());
    return cJSON_AddStringToObject(root, name, buffer) != nullptr;
}
// cJSON intentionally accepts several non-JSON lexical forms. Network
// evidence uses strict JSON; durable historical decoders keep their existing
// permissive/OOM preservation policy. The parser still checks all structure.
bool StrictWireLexemes(std::string_view text)
{
    const auto digit = [](char c) { return c >= '0' && c <= '9'; };
    const auto whitespace = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
    const auto delimiter = [&](size_t at) {
        return at == text.size() || whitespace(text[at]) || text[at] == ',' || text[at] == ']' || text[at] == '}';
    };
    size_t i = 0;
    while (i < text.size()) {
        char c = text[i];
        if (whitespace(c) || c == '{' || c == '}' || c == '[' || c == ']' || c == ',' || c == ':') { ++i; continue; }
        if (c == '"') {
            bool closed = false;
            for (++i; i < text.size(); ++i) {
                c = text[i];
                if (static_cast<unsigned char>(c) < 32) return false;
                if (c == '"') { ++i; closed = true; break; }
                if (c != '\\') continue;
                if (++i == text.size()) return false;
                c = text[i];
                if (c == 'u') {
                    if (text.size()-i < 5) return false;
                    for (size_t j = 1; j <= 4; ++j) {
                        char h = text[i+j];
                        if (!digit(h) && !(h >= 'a' && h <= 'f') && !(h >= 'A' && h <= 'F')) return false;
                    }
                    i += 4;
                } else if (c != '"' && c != '\\' && c != '/' && c != 'b' && c != 'f' && c != 'n' && c != 'r' && c != 't')
                    return false;
            }
            if (!closed) return false;
            continue;
        }
        if (c == '-' || digit(c)) {
            if (c == '-' && ++i == text.size()) return false;
            if (!digit(text[i])) return false;
            if (text[i] == '0') ++i;
            else while (i < text.size() && digit(text[i])) ++i;
            if (i < text.size() && text[i] == '.') {
                size_t start = ++i;
                while (i < text.size() && digit(text[i])) ++i;
                if (i == start) return false;
            }
            if (i < text.size() && (text[i] == 'e' || text[i] == 'E')) {
                ++i;
                if (i < text.size() && (text[i] == '+' || text[i] == '-')) ++i;
                size_t start = i;
                while (i < text.size() && digit(text[i])) ++i;
                if (i == start) return false;
            }
            if (!delimiter(i)) return false;
            continue;
        }
        size_t length = text.substr(i,4) == "null" || text.substr(i,4) == "true" ? 4 :
            text.substr(i,5) == "false" ? 5 : 0;
        if (length == 0) return false;
        i += length;
        if (!delimiter(i)) return false;
    }
    return true;
}
}

esp_err_t ValidateReceiptQuery(const ReceiptQuery& q)
{
    if (!Uuid(q.user_id) || !Uuid(q.device_id) || !Uuid(q.session_id) ||
        !Mode(q.domain, q.mode) || q.count == 0 || q.count > kMaxReceiptIds) return ESP_ERR_INVALID_ARG;
    for (size_t i = 0; i < q.count; ++i) {
        if (!UrlId(q.request_ids[i])) return ESP_ERR_INVALID_ARG;
        for (size_t j = 0; j < i; ++j) if (q.request_ids[i] == q.request_ids[j]) return ESP_ERR_INVALID_ARG;
    }
    return ESP_OK;
}

esp_err_t BuildReceiptRequest(const ReceiptQuery& q, const ReceiptMetadata& meta, char** body, size_t* bytes)
{
    if (body == nullptr || bytes == nullptr) return ESP_ERR_INVALID_ARG;
    *body = nullptr; *bytes = 0;
    if (ValidateReceiptQuery(q) != ESP_OK || !UrlId(meta.request_id) || !UrlId(meta.boot_id) ||
        meta.firmware_version.empty() || meta.firmware_version.size() > 64 ||
        meta.firmware_version.find('\0') != std::string_view::npos) return ESP_ERR_INVALID_ARG;
    JsonOwner root(cJSON_CreateObject(), cJSON_Delete);
    if (!root || !AddText(root.get(), "request_id", meta.request_id) ||
        !AddText(root.get(), "boot_id", meta.boot_id) || !AddText(root.get(), "firmware_version", meta.firmware_version) ||
        !AddText(root.get(), "contract", kReceiptContract) || !AddText(root.get(), "domain", q.domain) ||
        !AddText(root.get(), "session_id", q.session_id)) return ESP_ERR_NO_MEM;
    cJSON* caps = cJSON_AddArrayToObject(root.get(), "capabilities");
    cJSON* ids = cJSON_AddArrayToObject(root.get(), "request_ids");
    if (caps == nullptr || ids == nullptr || !AppendJsonString(caps, "outbox.receipts.v1")) return ESP_ERR_NO_MEM;
    for (size_t i = 0; i < q.count; ++i) {
        char id[65] = {};
        std::memcpy(id, q.request_ids[i].data(), q.request_ids[i].size());
        if (!AppendJsonString(ids, id)) return ESP_ERR_NO_MEM;
    }
    char* printed = cJSON_PrintUnformatted(root.get());
    if (printed == nullptr) return ESP_ERR_NO_MEM;
    size_t length = std::strlen(printed);
    if (length > kMaxReceiptRequestBytes) { cJSON_free(printed); return ESP_ERR_INVALID_SIZE; }
    *body = printed; *bytes = length;
    return ESP_OK;
}

esp_err_t ValidateReceiptResponse(const ReceiptQuery& q, std::string_view expected, const char* body, size_t bytes)
{
    if (ValidateReceiptQuery(q) != ESP_OK || !UrlId(expected)) return ESP_ERR_INVALID_ARG;
    if (body == nullptr || bytes == 0 || bytes > kMaxReceiptResponseBytes) return ESP_ERR_INVALID_SIZE;
    if (!JsonInputWithinLimits(body, bytes, 8) || !StrictWireLexemes(std::string_view(body,bytes))) return ESP_ERR_INVALID_RESPONSE;
    const char* end = nullptr;
    JsonOwner root(cJSON_ParseWithLengthOpts(body, bytes, &end, false), cJSON_Delete);
    if (!root) return JsonSyntaxProbe(std::string_view(body, bytes)).Complete() ? ESP_ERR_NO_MEM : ESP_ERR_INVALID_RESPONSE;
    while (end < body+bytes && (*end == ' ' || *end == '\t' || *end == '\r' || *end == '\n')) ++end;
    if (end != body+bytes || !Keys(root.get(), {"ok","request_id","server_time_ms","data"}) ||
        !cJSON_IsTrue(Field(root.get(), "ok")) || Text(root.get(), "request_id") != expected ||
        !Counter(root.get(), "server_time_ms")) return ESP_ERR_INVALID_RESPONSE;
    cJSON* data = Field(root.get(), "data");
    if (!Keys(data, {"contract","read_at","actor","session","receipts","repair_authorized"}) ||
        Text(data,"contract") != kReceiptContract || !Timestamp(Text(data,"read_at")) ||
        !cJSON_IsFalse(Field(data,"repair_authorized"))) return ESP_ERR_INVALID_RESPONSE;
    cJSON* actor = Field(data,"actor");
    cJSON* session = Field(data,"session");
    if (!Keys(actor,{"user_id","device_id"}) || !SameUuid(Text(actor,"user_id"),q.user_id) ||
        !SameUuid(Text(actor,"device_id"),q.device_id) ||
        !Keys(session,{"session_id","domain","mode","status","next_sequence","expires_at"}) ||
        !SameUuid(Text(session,"session_id"),q.session_id) || Text(session,"domain") != q.domain ||
        Text(session,"mode") != q.mode || !OneOf(Text(session,"status"),{"active","paused","completed","abandoned"}) ||
        !Counter(session,"next_sequence") || !Timestamp(Text(session,"expires_at"))) return ESP_ERR_INVALID_RESPONSE;
    cJSON* receipts = Field(data,"receipts");
    if (!cJSON_IsArray(receipts) || static_cast<size_t>(cJSON_GetArraySize(receipts)) != q.count) return ESP_ERR_INVALID_RESPONSE;
    for (size_t i = 0; i < q.count; ++i) {
        cJSON* receipt = cJSON_GetArrayItem(receipts, static_cast<int>(i));
        if (!Keys(receipt,{"request_id","state","observation"}) || Text(receipt,"request_id") != q.request_ids[i])
            return ESP_ERR_INVALID_RESPONSE;
        const auto state = Text(receipt,"state");
        cJSON* obs = Field(receipt,"observation");
        if (state == "not_found" || state == "conflict") {
            if (!cJSON_IsNull(obs)) return ESP_ERR_INVALID_RESPONSE;
            continue;
        }
        if (state != "found" ||
            !Keys(obs,{"observation_id","request_id","session_id","sequence","item_id","action","mode","occurred_at","created_at"}) ||
            !Uuid(Text(obs,"observation_id")) || !Uuid(Text(obs,"item_id")) ||
            Text(obs,"request_id") != q.request_ids[i] || !SameUuid(Text(obs,"session_id"),q.session_id) ||
            Text(obs,"mode") != q.mode || !Counter(obs,"sequence") ||
            !Timestamp(Text(obs,"occurred_at")) || !Timestamp(Text(obs,"created_at"))) return ESP_ERR_INVALID_RESPONSE;
        const auto action = Text(obs,"action");
        if (!(q.domain == "word" ? OneOf(action,{"shown","revealed","known","unknown","skipped","looked_up"}) :
                OneOf(action,{"opened","read_completed","skipped","session_paused"}))) return ESP_ERR_INVALID_RESPONSE;
    }
    return ESP_OK;
}
}  // namespace wqn::protocol::outbox
