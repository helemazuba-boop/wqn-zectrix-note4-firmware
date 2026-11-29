#include "device_protocol/outbox_recovery_context.h"

#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include "cJSON.h"

using namespace wqn::protocol::outbox;
namespace {
unsigned checks = 0, failures = 0;
size_t allocations = 0, fail_at = 0, live = 0;

void Expect(bool ok, const char* label)
{
    ++checks;
    if (!ok) {
        ++failures;
        std::cerr << "FAIL: " << label << '\n';
    }
}

void* Allocate(size_t size)
{
    if (++allocations == fail_at) return nullptr;
    auto* p = std::malloc(size);
    if (p) ++live;
    return p;
}

void Free(void* pointer)
{
    if (pointer) --live;
    std::free(pointer);
}

std::string_view Text(const cJSON* node, const char* key)
{
    const auto* item = cJSON_GetObjectItemCaseSensitive(node, key);
    return cJSON_IsString(item) ? item->valuestring : "";
}

std::string Envelope(const cJSON* page)
{
    char* raw = cJSON_PrintUnformatted(page);
    if (!raw) std::abort();
    const std::string result = R"({"ok":true,"request_id":"context_query_00000001","server_time_ms":1800000000000,"data":)" +
        std::string(raw) + "}";
    cJSON_free(raw);
    return result;
}

std::string Replace(std::string body, std::string_view needle, std::string_view replacement)
{
    const auto at = body.find(needle);
    if (at == body.npos) std::abort();
    body.replace(at, needle.size(), replacement);
    return body;
}
} // namespace

int main(int argc, char** argv)
{
    if (argc != 2) return 2;
    std::ifstream input(argv[1]);
    const std::string fixture((std::istreambuf_iterator<char>(input)), {});
    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> pages(cJSON_Parse(fixture.c_str()), cJSON_Delete);
    if (!pages || cJSON_GetArraySize(pages.get()) != 25) return 2;
    auto scratch = std::make_unique<RecoveryContextPage>();

    ContextExpectation expected;
    expected.request_id = "context_query_00000001";
    expected.user_id = "b8150000-0000-4000-8000-000000000001";
    expected.device_id = "b8150000-0000-4000-8000-000000000010";
    expected.source_mac = "b81500000001";
    const std::string nonce(32, 'a'), manifest(64, 'b'), elf(64, 'c');
    expected.nonce = nonce; expected.manifest_sha256 = manifest; expected.elf_sha256 = elf;
    std::string active_context, session_wire, candidate_wire, receipt_wire;
    ContextExpectation session_expected, candidate_expected, receipt_expected;
    std::string candidate_context, receipt_context;
    size_t next_pin = 0, next_candidate = 0, word_candidates = 0, word_pins = 0, note_candidates = 0, note_pins = 0;
    size_t pin_total = 0, candidate_total = 0;
    const char* emit = std::getenv("R08_NATIVE_REQUESTS");
    std::ofstream requests;
    if (emit) requests.open(emit);
    if (emit && !requests) return 2;

    for (const auto* row = pages->child; row; row = row->next) {
        const auto part = Text(row, "part");
        const auto domain = Text(row, "domain");
        expected.domain = domain == "word" ? "word" : "note";
        expected.session_id = domain == "word" ? "b8150000-0000-4000-8000-000000000020" :
            "b8150000-0000-4000-8000-000000000021";
        if (part == "session") {
            expected.part = ContextPart::kSession; expected.offset = 0; expected.total = 1;
            expected.context_sha256 = {};
        } else if (part == "pins") {
            expected.part = ContextPart::kPins; expected.offset = next_pin; expected.total = pin_total;
            expected.context_sha256 = active_context;
        } else if (part == "candidates") {
            expected.part = ContextPart::kCandidates; expected.offset = next_candidate; expected.total = candidate_total;
            expected.context_sha256 = active_context;
        } else if (part == "receipts") {
            expected.part = ContextPart::kReceipts; expected.offset = 0; expected.total = 3;
            expected.context_sha256 = active_context; expected.receipt_mode = "shuffle";
            expected.receipt_ids = {"history_accepted_000001", "history_missing_000001", "history_conflict_000001"};
        } else return 2;

        char* request = nullptr;
        size_t request_bytes = 0;
        if (BuildRecoveryContextRequest(expected, "context_boot_00000001", "0.1.0-test",
                &request, &request_bytes) != ESP_OK || !request) return 2;
        Expect(request_bytes == std::strlen(request) && request_bytes <= kRecoveryContextRequestLimit,
               "bounded native request built");
        if (emit) requests << request << '\n';
        cJSON_free(request);
        const auto wire = Envelope(row);
        const auto err = DecodeRecoveryContextPage(expected, expected.source_mac, wire, scratch.get());
        Expect(err == ESP_OK && scratch->complete, "actual SQL page parsed and bound");
        if (err != ESP_OK) return 1;
        if (part == "session") {
            active_context = scratch->context_sha256.data();
            next_pin = next_candidate = 0;
            pin_total = scratch->session.snapshot_count;
            candidate_total = scratch->session.candidate_count;
            if (domain == "word") {
                session_wire = wire; session_expected = expected;
                Expect(scratch->session.local_session && scratch->session.local_start_index == 500 &&
                       scratch->session.progress_revision == 17 && pin_total == 32 && candidate_total == 500 &&
                       std::string_view(scratch->session.scope[0].data()).ends_with("132"), "Word original session config retained");
            } else {
                Expect(!scratch->session.local_session && scratch->session.optional_count == 0 &&
                       pin_total == 2 && candidate_total == 1, "Note original session and absent optional_count retained");
            }
        } else if (part == "pins") {
            next_pin = scratch->next_offset;
            if (domain == "word") {
                word_pins = next_pin;
                if (expected.offset == 0) Expect(scratch->pins[0].state == RegistryState::kReady &&
                    scratch->pins[0].registry_revision == 7 && scratch->pins[0].content_revision == 42 &&
                    scratch->pins[1].state == RegistryState::kStale &&
                    scratch->pins[2].state == RegistryState::kMissing, "Word registry provenance and claim distinct");
            } else {
                note_pins = next_pin;
                Expect(scratch->pins[0].state == RegistryState::kArtifact &&
                       scratch->pins[1].state == RegistryState::kMissing, "Note own artifact and missing registry distinct");
            }
        } else if (part == "candidates") {
            next_candidate = scratch->next_offset;
            if (domain == "word") {
                word_candidates = next_candidate;
                for (size_t i = 0; i < next_candidate - expected.offset; ++i)
                    Expect(scratch->candidates[i].ordinal == i + expected.offset &&
                           std::string_view(scratch->candidates[i].item_id.data()).starts_with("AB150000"),
                           "all Word candidates retain original ordinal and UUID case");
                if (expected.offset == 0) {
                    candidate_wire = wire; candidate_expected = expected;
                    candidate_context = active_context; candidate_expected.context_sha256 = candidate_context;
                }
            } else {
                note_candidates = next_candidate;
                Expect(scratch->candidates[0].has_last_opened_at &&
                       std::string_view(scratch->candidates[0].last_opened_at.data()) == "2025-01-01T00:00:00Z",
                       "Note original read-state candidate timestamp retained");
            }
        } else {
            receipt_wire = wire; receipt_expected = expected;
            receipt_context = active_context; receipt_expected.context_sha256 = receipt_context;
            Expect(scratch->receipts[0].state == ReceiptState::kFound &&
                   scratch->receipts[1].state == ReceiptState::kMissing &&
                   scratch->receipts[2].state == ReceiptState::kConflict &&
                   std::string_view(scratch->receipts[0].action.data()) == "shown" &&
                   scratch->receipts[2].observation_id[0] == 0, "receipt outcomes retained without invented payloads");
        }
    }
    Expect(word_pins == 32 && word_candidates == 500 && note_pins == 2 && note_candidates == 1,
           "all expected native pages covered");

    const auto reject = [&](const ContextExpectation& e, const std::string& body,
                            std::string_view ack, const char* label, esp_err_t status = ESP_ERR_INVALID_RESPONSE) {
        scratch->complete = true;
        const auto error = DecodeRecoveryContextPage(e, ack, body, scratch.get());
        Expect(error == status && !scratch->complete, label);
    };
    reject(session_expected, session_wire, "", "missing source acknowledgement");
    reject(session_expected, session_wire, "b81500000002", "wrong source acknowledgement");
    reject(session_expected, session_wire.substr(0, session_wire.size()-1), expected.source_mac, "truncated response");
    reject(session_expected, session_wire + "{}", expected.source_mac, "concatenated response");
    reject(session_expected, Replace(session_wire, R"("ok":true)", R"("ok":true,"ok":true)"), expected.source_mac, "duplicate key");
    reject(session_expected, Replace(session_wire, "context_query_00000001", "context_query_00000002"), expected.source_mac, "wrong request");
    reject(session_expected, Replace(session_wire, nonce, std::string(32, 'd')), expected.source_mac, "wrong nonce");
    reject(session_expected, Replace(session_wire, manifest, std::string(64, 'd')), expected.source_mac, "wrong manifest");
    reject(session_expected, Replace(session_wire, elf, std::string(64, 'd')), expected.source_mac, "wrong ELF");
    reject(session_expected, Replace(session_wire, R"("repair_authorized":false)", R"("repair_authorized":true)"), expected.source_mac, "unexpected repair flag");
    reject(candidate_expected, Replace(candidate_wire, candidate_context, std::string(64, 'd')),
           expected.source_mac, "mixed context pages");
    reject(candidate_expected, Replace(candidate_wire, R"("index":0)", R"("index":1)"), expected.source_mac, "skipped candidate index");
    reject(receipt_expected, Replace(receipt_wire, "history_accepted_000001", "history_different_000001"),
           expected.source_mac, "different receipt request identity");
    reject(session_expected, std::string(kRecoveryContextResponseLimit + 1, ' '),
           expected.source_mac, "response limit", ESP_ERR_INVALID_SIZE);

    std::string wide = "[0";
    for (size_t i = 0; i < 512; ++i) wide += ",0";
    wide += "]";
    reject(session_expected, Replace(session_wire, R"("has_more":false)", "\"has_more\":" + wide),
           expected.source_mac, "sub-limit oversized JSON node count");
    auto wrong_total = candidate_expected;
    --wrong_total.total;
    reject(wrong_total, candidate_wire, expected.source_mac, "page total must match prior session");

    // Input remains owned outside the real cJSON allocator while faulting
    // every production DOM allocation.
    pages.reset();
    cJSON_Hooks hooks{Allocate, Free};
    cJSON_InitHooks(&hooks);
    allocations = 0;
    Expect(DecodeRecoveryContextPage(candidate_expected, expected.source_mac, candidate_wire, scratch.get()) == ESP_OK &&
           live == 0, "allocation counters exercise actual complete parser");
    const size_t count = allocations;
    for (size_t at = 1; at <= count; ++at) {
        allocations = 0;
        fail_at = at;
        reject(candidate_expected, candidate_wire, expected.source_mac, "DOM allocation failure", ESP_ERR_NO_MEM);
        Expect(live == 0, "every partial DOM released");
    }
    fail_at = 0;
    allocations = 0;
    char* request = nullptr;
    size_t request_size = 0;
    Expect(BuildRecoveryContextRequest(receipt_expected, "context_boot_00000001", "0.1.0-test",
               &request, &request_size) == ESP_OK && request && request_size > 0, "measured receipt request");
    cJSON_free(request);
    const size_t builder_count = allocations;
    for (size_t at = 1; at <= builder_count; ++at) {
        allocations = 0;
        fail_at = at;
        request = reinterpret_cast<char*>(1);
        request_size = 1;
        const auto error = BuildRecoveryContextRequest(
            receipt_expected, "context_boot_00000001", "0.1.0-test", &request, &request_size);
        Expect(error == ESP_ERR_NO_MEM && !request && request_size == 0, "request OOM has no partial output");
        Expect(live == 0, "request partial DOM released");
    }
    cJSON_InitHooks(nullptr);
    std::cout << "Recovery context wire: 25 pages, " << checks << " checks, " << failures
              << " failures, " << count << " parser and " << builder_count
              << " builder allocation fault points; SDK cJSON host, no HIL\n";
    return failures ? 1 : 0;
}
