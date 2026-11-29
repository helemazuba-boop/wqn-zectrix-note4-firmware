#include "device_protocol/outbox_recovery_context.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <initializer_list>
#include <memory>
#include <new>

#include "cJSON.h"
#include "device_protocol/json_build_helpers.h"
#include "device_protocol/json_depth_guard.h"
#include "device_protocol/json_syntax_probe.h"
#include "device_protocol/json_wire_lexemes.h"
#include "device_protocol/receipt_values.h"
#include "device_protocol/v3.h"

namespace wqn::protocol::outbox {
namespace {
using values::RequestId;
using values::SameUuid;
using values::Uuid;
using values::Timestamp;

const cJSON* Field(const cJSON* object, const char* key)
{
    return cJSON_GetObjectItemCaseSensitive(object, key);
}

std::string_view Text(const cJSON* object, const char* key)
{
    const auto* node = Field(object, key);
    return cJSON_IsString(node) && node->valuestring ? node->valuestring : "";
}

bool Keys(const cJSON* object, std::initializer_list<const char*> names)
{
    if (!cJSON_IsObject(object) || size_t(cJSON_GetArraySize(object)) != names.size()) return false;
    for (const auto* name : names) if (!Field(object, name)) return false;
    return true;
}

bool OneOf(std::string_view value, std::initializer_list<std::string_view> choices)
{
    return std::find(choices.begin(), choices.end(), value) != choices.end();
}

bool Hex(std::string_view s, size_t size)
{
    return s.size() == size && std::all_of(s.begin(), s.end(), [](char c) {
        return (c >= 'a' && c <= 'f') || (c >= '0' && c <= '9');
    });
}

bool Date(std::string_view s)
{
    return s.size() <= 64 && Timestamp(s);
}

bool Number(const cJSON* object, const char* key, uint64_t limit, uint64_t* out)
{
    const auto* node = Field(object, key);
    if (!cJSON_IsNumber(node)) return false;
    const double n = node->valuedouble;
    if (!std::isfinite(n) || n < 0 || n > static_cast<double>(limit) || std::floor(n) != n) return false;
    *out = static_cast<uint64_t>(n);
    return true;
}

bool Number(const cJSON* object, const char* key, uint64_t limit)
{
    uint64_t n = 0;
    return Number(object, key, limit, &n);
}

bool Boolean(const cJSON* object, const char* key, bool* out)
{
    const auto* node = Field(object, key);
    if (!cJSON_IsBool(node)) return false;
    *out = cJSON_IsTrue(node);
    return true;
}

template <size_t N> bool Copy(std::array<char, N>& out, std::string_view s)
{
    if (s.size() >= N) return false;
    if (!s.empty()) std::memcpy(out.data(), s.data(), s.size());
    out[s.size()] = 0;
    return true;
}

bool Mode(std::string_view domain, std::string_view mode)
{
    return domain == "word"
        ? OneOf(mode, {"sequential", "random", "dictionary", "review", "intake", "shuffle", "mistakes"})
        : domain == "note" && OneOf(mode, {"sequential", "recent"});
}

bool SessionMode(std::string_view domain, std::string_view mode,
    std::string_view purpose, std::string_view order)
{
    if (!Mode(domain, mode)) return false;
    if (domain == "note") return purpose == "browse" &&
        order == (mode == "sequential" ? "sequential_note_v1" : "least_recently_viewed_v1");
    if (mode == "dictionary") return purpose == "lookup" && order == "lexicographic";
    if (purpose != "study") return false;
    if (mode == "sequential") return order == "sequential";
    if (mode == "random") return order == "guided_random_v1";
    if (mode == "review") return order == "due_queue_v1";
    if (mode == "intake") return order == "new_intake_v1";
    if (mode == "shuffle") return order == "pure_random_v1";
    return order == "mistake_words_v1";
}

// For syntactically valid JSON, each non-root DOM node starts after a
// container opener or a comma. Cap that sum before allocating a DOM.
bool WithinNodeBudget(std::string_view body)
{
    bool quoted = false;
    bool escaped = false;
    size_t count = 1;
    for (char c : body) {
        if (quoted) {
            if (escaped) escaped = false;
            else if (c == '\\') escaped = true;
            else if (c == '"') quoted = false;
        } else if (c == '"') {
            quoted = true;
        } else if ((c == '{' || c == '[' || c == ',') && ++count > 512) {
            return false;
        }
    }
    return true;
}

bool Session(const cJSON* node, const ContextExpectation& e, ContextSession& s)
{
    if (!Keys(node, {"session_id", "domain", "mode", "purpose", "ordering", "scope", "optional_count",
            "seed", "progress_revision", "next_sequence", "candidate_count", "snapshot_count", "cursor",
            "has_more", "status", "started_at", "ended_at", "expires_at", "create_request_id",
            "create_fingerprint", "local_session", "local_start_index", "local_fingerprint"}) ||
        !SameUuid(Text(node, "session_id"), e.session_id) || Text(node, "domain") != e.domain)
        return false;
    const auto mode = Text(node, "mode"), purpose = Text(node, "purpose"), order = Text(node, "ordering");
    const auto seed = Text(node, "seed"), status = Text(node, "status");
    const auto started = Text(node, "started_at"), ended = Text(node, "ended_at"), expires = Text(node, "expires_at");
    const auto create_id = Text(node, "create_request_id"), create_sha = Text(node, "create_fingerprint");
    if (!SessionMode(e.domain, mode, purpose, order) ||
        seed.empty() || seed.size() > 64 || !std::all_of(seed.begin(), seed.end(), [](char c) {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
        }) ||
        !OneOf(status, {"active", "paused", "completed", "abandoned"}) ||
        !Date(started) || !Date(expires) || !RequestId(create_id) || !Hex(create_sha, 64) ||
        !Boolean(node, "local_session", &s.local_session) || !Boolean(node, "has_more", &s.has_more))
        return false;
    uint64_t candidate_count = 0, snapshot_count = 0, optional_count = 0, start = 0;
    if (!Number(node, "progress_revision", v3::kMaxSafeJsonInteger, &s.progress_revision) ||
        !Number(node, "next_sequence", v3::kMaxSafeJsonInteger, &s.next_sequence) ||
        !Number(node, "candidate_count", 500, &candidate_count) || !Number(node, "snapshot_count", 32, &snapshot_count) ||
        (!cJSON_IsNull(Field(node, "optional_count")) &&
            (!Number(node, "optional_count", 500, &optional_count) || optional_count == 0)))
        return false;
    const auto local_sha = Text(node, "local_fingerprint");
    if (s.local_session) {
        if (e.domain != "word" || !OneOf(mode, {"sequential", "shuffle"}) ||
            !Number(node, "local_start_index", 10000, &start) || !Hex(local_sha, 64)) return false;
    } else if (!cJSON_IsNull(Field(node, "local_start_index")) || !cJSON_IsNull(Field(node, "local_fingerprint"))) {
        return false;
    }
    s.has_cursor = !cJSON_IsNull(Field(node, "cursor"));
    s.has_ended_at = !cJSON_IsNull(Field(node, "ended_at"));
    if ((s.has_cursor && !cJSON_IsString(Field(node, "cursor"))) || (s.has_ended_at && !Date(ended))) return false;
    const auto* scope = Field(node, "scope");
    const char* scope_key = e.domain == "word" ? "deck_ids" : "notebook_ids";
    const char* option = e.domain == "word" ? "include_mastered" : "include_archived";
    const auto* scopes = Field(scope, scope_key);
    if (!Keys(scope, {scope_key, option}) || !Boolean(scope, option, &s.scope_option) ||
        !cJSON_IsArray(scopes) || size_t(cJSON_GetArraySize(scopes)) > s.scope.size()) return false;
    for (const auto* row = scopes->child; row; row = row->next) {
        if (!cJSON_IsString(row) || !row->valuestring || !Uuid(row->valuestring)) return false;
        for (size_t i = 0; i < s.scope_count; ++i) if (SameUuid(row->valuestring, s.scope[i].data())) return false;
        Copy(s.scope[s.scope_count++], row->valuestring);
    }
    s.candidate_count = candidate_count;
    s.snapshot_count = snapshot_count;
    s.optional_count = optional_count;
    s.local_start_index = start;
    return Copy(s.mode, mode) && Copy(s.purpose, purpose) && Copy(s.ordering, order) &&
        Copy(s.seed, seed) && Copy(s.status, status) && Copy(s.started_at, started) &&
        Copy(s.ended_at, ended) && Copy(s.expires_at, expires) && Copy(s.create_request_id, create_id) &&
        Copy(s.create_fingerprint, create_sha) && Copy(s.local_fingerprint, local_sha) &&
        Copy(s.cursor, Text(node, "cursor"));
}

bool Index(const cJSON* row, size_t expected)
{
    uint64_t index = 0;
    return Number(row, "index", 499, &index) && index == expected;
}

bool Pin(const cJSON* row, const ContextExpectation& e, size_t index, ContextPin& out)
{
    const auto* pin = Field(row, "pin");
    const auto* registry = Field(row, "registry");
    const bool word = e.domain == "word";
    const char* scope_key = word ? "deck_id" : "notebook_id";
    const auto scope = Text(pin, scope_key), sha = Text(pin, "sha256");
    if (!Keys(row, {"index", "pin", "registry"}) || !Index(row, index) ||
        !Keys(pin, {scope_key, "content_revision", "pack_revision", "sha256"}) || !Uuid(scope) || !Hex(sha, 64) ||
        !Number(pin, "content_revision", v3::kMaxSafeJsonInteger, &out.content_revision) ||
        !Number(pin, "pack_revision", v3::kMaxSafeJsonInteger, &out.pack_revision) || (word && out.pack_revision == 0) ||
        !Keys(registry, {"kind", "state", "record"}) ||
        Text(registry, "kind") != (word ? "word_ready_registry" : "note_artifact_registry"))
        return false;
    Copy(out.scope_id, scope);
    Copy(out.sha256, sha);
    const auto state = Text(registry, "state");
    const auto* record = Field(registry, "record");
    if (state == "missing") return cJSON_IsNull(record);
    uint64_t bytes = 0, entries = 0;
    const auto created = Text(record, "created_at");
    if (Text(record, "sha256") != sha || !Date(created) || !Number(record, "byte_size", 4 * 1024 * 1024, &bytes))
        return false;
    out.registry_bytes = bytes;
    Copy(out.registry_created_at, created);
    if (word) {
        uint64_t schema = 0;
        const auto id = Text(record, "pack_id");
        if (!Keys(record, {"pack_id", "pack_revision", "sha256", "schema_version", "format", "compression",
                "entry_count", "byte_size", "created_at"}) ||
            !Uuid(id) || !Number(record, "pack_revision", v3::kMaxSafeJsonInteger, &out.registry_revision) ||
            out.registry_revision != out.pack_revision || !Number(record, "schema_version", 2, &schema) || schema != 2 ||
            Text(record, "format") != "jsonl" || Text(record, "compression") != "none" ||
            !Number(record, "entry_count", 10000, &entries)) return false;
        if (state == "ready") out.state = RegistryState::kReady;
        else if (state == "stale") out.state = RegistryState::kStale;
        else if (state == "failed") out.state = RegistryState::kFailed;
        else return false;
        out.registry_entries = entries;
        return Copy(out.registry_id, id);
    }
    const auto id = Text(record, "logical_id");
    if (state != "found" || !Keys(record, {"logical_id", "revision", "sha256", "byte_size", "created_at"}) ||
        !SameUuid(id, scope) || !Number(record, "revision", v3::kMaxSafeJsonInteger, &out.registry_revision)) return false;
    out.state = RegistryState::kArtifact;
    return Copy(out.registry_id, id);
}

bool Candidate(const cJSON* row, const ContextExpectation& e, size_t index, ContextCandidate& out)
{
    const auto* item = Field(row, "item");
    const bool word = e.domain == "word";
    const char* scope_key = word ? "deck_id" : "notebook_id";
    const auto id = Text(item, "item_id"), scope = Text(item, scope_key);
    const auto* opened = Field(item, "last_opened_at");
    const bool keys = !word && opened
        ? Keys(item, {"item_id", scope_key, "ordinal", "last_opened_at"})
        : Keys(item, {"item_id", scope_key, "ordinal"});
    if (!Keys(row, {"index", "item"}) || !Index(row, index) || !keys ||
        !Uuid(id) || !Uuid(scope) || !Number(item, "ordinal", v3::kMaxSafeJsonInteger, &out.ordinal))
        return false;
    out.has_last_opened_at = opened && !cJSON_IsNull(opened);
    const auto date = Text(item, "last_opened_at");
    if (out.has_last_opened_at && !Date(date)) return false;
    return Copy(out.item_id, id) && Copy(out.scope_id, scope) && Copy(out.last_opened_at, date);
}

bool Receipt(const cJSON* row, const ContextExpectation& e, size_t index, ContextReceipt& out)
{
    const auto request = Text(row, "request_id"), state = Text(row, "state");
    if (!Keys(row, {"request_id", "state", "observation"}) || request != e.receipt_ids[index]) return false;
    const auto* obs = Field(row, "observation");
    Copy(out.request_id, request);
    if (state == "conflict" || state == "not_found") {
        out.state = state == "conflict" ? ReceiptState::kConflict : ReceiptState::kMissing;
        return cJSON_IsNull(obs);
    }
    const auto id = Text(obs, "observation_id"), item = Text(obs, "item_id"), action = Text(obs, "action");
    const auto occurred = Text(obs, "occurred_at"), created = Text(obs, "created_at");
    const bool action_valid = e.domain == "word"
        ? OneOf(action, {"shown", "revealed", "known", "unknown", "skipped", "looked_up"})
        : OneOf(action, {"opened", "read_completed", "skipped", "session_paused"});
    if (state != "found" || !Keys(obs, {"observation_id", "request_id", "session_id", "sequence",
            "item_id", "action", "mode", "occurred_at", "created_at"}) ||
        !Uuid(id) || !Uuid(item) || !action_valid || !Date(occurred) || !Date(created) ||
        Text(obs, "request_id") != request || !SameUuid(Text(obs, "session_id"), e.session_id) ||
        Text(obs, "mode") != e.receipt_mode || !Number(obs, "sequence", v3::kMaxSafeJsonInteger, &out.sequence))
        return false;
    out.state = ReceiptState::kFound;
    return Copy(out.item_id, item) && Copy(out.observation_id, id) && Copy(out.action, action) &&
        Copy(out.occurred_at, occurred) && Copy(out.created_at, created);
}

const char* Part(ContextPart part)
{
    switch (part) {
        case ContextPart::kSession: return "session";
        case ContextPart::kPins: return "pins";
        case ContextPart::kCandidates: return "candidates";
        case ContextPart::kReceipts: return "receipts";
    }
    return nullptr;
}

bool Expected(const ContextExpectation& e)
{
    if (!Part(e.part) || !RequestId(e.request_id) || !Uuid(e.user_id) || !Uuid(e.device_id) ||
        !Uuid(e.session_id) || !OneOf(e.domain, {"word", "note"}) || !Hex(e.source_mac, 12) ||
        !Hex(e.nonce, 32) || !Hex(e.manifest_sha256, 64) || !Hex(e.elf_sha256, 64) ||
        e.offset > e.total || !(Hex(e.context_sha256, 64) || (e.context_sha256.empty() && e.part == ContextPart::kSession))) return false;
    if (e.part == ContextPart::kSession) return e.offset == 0 && e.total == 1;
    if (e.part == ContextPart::kPins) return e.total <= 32;
    if (e.part == ContextPart::kCandidates) return e.total <= 500;
    if (e.offset != 0 || e.total == 0 || e.total > e.receipt_ids.size() || !Mode(e.domain, e.receipt_mode)) return false;
    for (size_t i = 0; i < e.total; ++i) {
        if (!RequestId(e.receipt_ids[i])) return false;
        for (size_t j = 0; j < i; ++j) if (e.receipt_ids[i] == e.receipt_ids[j]) return false;
    }
    return true;
}
}  // namespace

esp_err_t BuildRecoveryContextRequest(const ContextExpectation& e,
    std::string_view boot_id, std::string_view firmware_version, char** body, size_t* bytes)
{
    if (!body || !bytes) return ESP_ERR_INVALID_ARG;
    *body = nullptr;
    *bytes = 0;
    if (!Expected(e) || !RequestId(boot_id) || firmware_version.empty() || firmware_version.size() > 64 ||
        firmware_version.find(char(0)) != std::string_view::npos) return ESP_ERR_INVALID_ARG;
    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(cJSON_CreateObject(), cJSON_Delete);
    const auto add = [&](const char* name, std::string_view value) {
        ContextText<64> text{};
        return Copy(text, value) && cJSON_AddStringToObject(root.get(), name, text.data());
    };
    if (!root || !add("request_id", e.request_id) || !add("boot_id", boot_id) ||
        !add("firmware_version", firmware_version) || !add("contract", "outbox-recovery-context-v1") ||
        !add("domain", e.domain) || !add("session_id", e.session_id) || !add("nonce", e.nonce) ||
        !add("manifest_sha256", e.manifest_sha256) || !add("elf_sha256", e.elf_sha256) ||
        !add("part", Part(e.part)) || !cJSON_AddNumberToObject(root.get(), "offset", e.offset))
        return ESP_ERR_NO_MEM;
    if (e.context_sha256.empty()) {
        if (!cJSON_AddNullToObject(root.get(), "expected_context_sha256")) return ESP_ERR_NO_MEM;
    } else if (!add("expected_context_sha256", e.context_sha256)) return ESP_ERR_NO_MEM;
    auto* capabilities = cJSON_AddArrayToObject(root.get(), "capabilities");
    if (!capabilities || !AppendJsonString(capabilities, "outbox.recovery.context.v1")) return ESP_ERR_NO_MEM;
    if (e.part == ContextPart::kReceipts) {
        auto* ids = cJSON_AddArrayToObject(root.get(), "request_ids");
        if (!ids) return ESP_ERR_NO_MEM;
        for (size_t i = 0; i < e.total; ++i) {
            ContextText<64> id{};
            if (!Copy(id, e.receipt_ids[i]) || !AppendJsonString(ids, id.data())) return ESP_ERR_NO_MEM;
        }
    }
    char* output = cJSON_PrintUnformatted(root.get());
    if (!output) return ESP_ERR_NO_MEM;
    const size_t size = std::strlen(output);
    if (size > kRecoveryContextRequestLimit) {
        cJSON_free(output);
        return ESP_ERR_INVALID_SIZE;
    }
    *body = output;
    *bytes = size;
    return ESP_OK;
}

esp_err_t DecodeRecoveryContextPage(const ContextExpectation& e,
    std::string_view source_ack, std::string_view body, RecoveryContextPage* scratch)
{
    if (!scratch) return ESP_ERR_INVALID_ARG;
    scratch->complete = false;
    if (!Expected(e)) return ESP_ERR_INVALID_ARG;
    if (body.empty() || body.size() > kRecoveryContextResponseLimit) return ESP_ERR_INVALID_SIZE;
    if (source_ack != e.source_mac || !JsonInputWithinLimits(body.data(), body.size(), 8) ||
        !StrictJsonLexemes(body) || !WithinNodeBudget(body) || !JsonSyntaxProbe(body).Complete())
        return ESP_ERR_INVALID_RESPONSE;
    const char* end = nullptr;
    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(
        cJSON_ParseWithLengthOpts(body.data(), body.size(), &end, false), cJSON_Delete);
    if (!root) return ESP_ERR_NO_MEM;
    const auto* data = Field(root.get(), "data");
    const char* part = Part(e.part);
    const bool receipt = e.part == ContextPart::kReceipts;
    const bool keys = receipt
        ? Keys(data, {"contract", "read_at", "context_sha256", "actor", "binding", "session_id", "domain",
            "part", "offset", "total_count", "next_offset", "has_more", "repair_authorized", part, "mode"})
        : Keys(data, {"contract", "read_at", "context_sha256", "actor", "binding", "session_id", "domain",
            "part", "offset", "total_count", "next_offset", "has_more", "repair_authorized", part});
    const auto* actor = Field(data, "actor");
    const auto* binding = Field(data, "binding");
    const auto context = Text(data, "context_sha256");
    uint64_t offset = 0, total = 0, next = 0;
    bool more = false;
    if (!Keys(root.get(), {"ok", "request_id", "server_time_ms", "data"}) || !cJSON_IsTrue(Field(root.get(), "ok")) ||
        Text(root.get(), "request_id") != e.request_id || !Number(root.get(), "server_time_ms", v3::kMaxSafeJsonInteger) ||
        !keys || !cJSON_IsFalse(Field(data, "repair_authorized")) || !Date(Text(data, "read_at")) ||
        Text(data, "contract") != "outbox-recovery-context-v1" || Text(data, "domain") != e.domain ||
        Text(data, "part") != part || !SameUuid(Text(data, "session_id"), e.session_id) || !Hex(context, 64) ||
        (!e.context_sha256.empty() && context != e.context_sha256) ||
        !Keys(actor, {"user_id", "device_id"}) || !SameUuid(Text(actor, "user_id"), e.user_id) ||
        !SameUuid(Text(actor, "device_id"), e.device_id) ||
        !Keys(binding, {"source_mac", "nonce", "manifest_sha256", "elf_sha256"}) ||
        Text(binding, "source_mac") != e.source_mac || Text(binding, "nonce") != e.nonce ||
        Text(binding, "manifest_sha256") != e.manifest_sha256 || Text(binding, "elf_sha256") != e.elf_sha256 ||
        !Number(data, "offset", 500, &offset) || offset != e.offset || !Number(data, "total_count", 500, &total) ||
        total != e.total || !Number(data, "next_offset", 500, &next) || !Boolean(data, "has_more", &more))
        return ESP_ERR_INVALID_RESPONSE;
    const size_t max = e.part == ContextPart::kSession ? 1 :
        e.part == ContextPart::kPins ? kRecoveryContextPinPage :
        e.part == ContextPart::kCandidates ? kRecoveryContextCandidatePage : kRecoveryContextReceiptPage;
    const size_t count = std::min(max, e.total - e.offset);
    if (next != offset + count || more != (next < total) ||
        (receipt && Text(data, "mode") != e.receipt_mode)) return ESP_ERR_INVALID_RESPONSE;

    // Placement initialization avoids a full page temporary on the task stack.
    auto& page = *new(scratch) RecoveryContextPage{};
    const auto* values = Field(data, part);
    if (e.part == ContextPart::kSession) {
        if (!Session(values, e, page.session)) return ESP_ERR_INVALID_RESPONSE;
    } else {
        if (!cJSON_IsArray(values) || size_t(cJSON_GetArraySize(values)) != count) return ESP_ERR_INVALID_RESPONSE;
        auto* row = values->child;
        for (size_t i = 0; i < count; ++i, row = row->next) {
            const bool ok = receipt ? Receipt(row, e, i, page.receipts[i]) :
                e.part == ContextPart::kPins ? Pin(row, e, offset + i, page.pins[i]) :
                Candidate(row, e, offset + i, page.candidates[i]);
            if (!ok) return ESP_ERR_INVALID_RESPONSE;
        }
    }
    Copy(page.context_sha256, context);
    page.part = e.part;
    page.offset = offset;
    page.total = total;
    page.next_offset = next;
    page.has_more = more;
    page.complete = true;
    return ESP_OK;
}

}  // namespace wqn::protocol::outbox
