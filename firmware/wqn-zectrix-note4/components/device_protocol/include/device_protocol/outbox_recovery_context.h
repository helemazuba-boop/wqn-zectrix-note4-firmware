#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

#include "esp_err.h"

namespace wqn::protocol::outbox {

constexpr size_t kRecoveryContextRequestLimit = 4 * 1024;
constexpr char kRecoveryContextSourceRequestHeader[] = "X-WQN-Source-Mac";
constexpr char kRecoveryContextSourceResponseHeader[] = "X-WQN-Context-Source-Mac";
constexpr size_t kRecoveryContextResponseLimit = 12 * 1024;
constexpr size_t kRecoveryContextPinPage = 8;
constexpr size_t kRecoveryContextCandidatePage = 32;
constexpr size_t kRecoveryContextReceiptPage = 16;

enum class ContextPart : uint8_t { kSession, kPins, kCandidates, kReceipts };
enum class RegistryState : uint8_t { kMissing, kReady, kStale, kFailed, kArtifact };
enum class ReceiptState : uint8_t { kMissing, kConflict, kFound };

template <size_t N>
using ContextText = std::array<char, N + 1>;

struct ContextExpectation {
    std::string_view request_id, user_id, device_id, session_id, domain;
    std::string_view source_mac, nonce, manifest_sha256, elf_sha256;
    std::string_view context_sha256; // Empty only for the first session page.
    ContextPart part = ContextPart::kSession;
    size_t offset = 0;
    size_t total = 1; // For later pages, use counts from the verified session or request.
    std::string_view receipt_mode; // From the verified session.
    std::array<std::string_view, kRecoveryContextReceiptPage> receipt_ids{};
};

struct ContextSession {
    ContextText<20> mode, purpose;
    ContextText<32> ordering;
    ContextText<64> seed, create_request_id, create_fingerprint, local_fingerprint;
    ContextText<64> started_at, ended_at, expires_at;
    ContextText<256> cursor;
    ContextText<12> status;
    std::array<ContextText<36>, 32> scope{};
    uint64_t progress_revision = 0, next_sequence = 0;
    uint32_t local_start_index = 0;
    uint16_t candidate_count = 0, optional_count = 0;
    uint8_t scope_count = 0, snapshot_count = 0;
    bool scope_option = false, local_session = false, has_more = false;
    bool has_cursor = false, has_ended_at = false;
};

struct ContextPin {
    ContextText<36> scope_id, registry_id;
    ContextText<64> sha256, registry_created_at;
    uint64_t pack_revision = 0, content_revision = 0, registry_revision = 0;
    uint32_t registry_bytes = 0, registry_entries = 0;
    RegistryState state = RegistryState::kMissing;
};

struct ContextCandidate {
    ContextText<36> item_id, scope_id;
    ContextText<64> last_opened_at;
    uint64_t ordinal = 0;
    bool has_last_opened_at = false;
};

struct ContextReceipt {
    ContextText<64> request_id, occurred_at, created_at;
    ContextText<36> observation_id, item_id;
    ContextText<24> action;
    uint64_t sequence = 0;
    ReceiptState state = ReceiptState::kMissing;
};

struct RecoveryContextPage {
    ContextText<64> context_sha256;
    ContextPart part = ContextPart::kSession;
    uint16_t offset = 0, next_offset = 0, total = 0;
    bool has_more = false, complete = false;
    ContextSession session;
    std::array<ContextPin, kRecoveryContextPinPage> pins{};
    std::array<ContextCandidate, kRecoveryContextCandidatePage> candidates{};
    std::array<ContextReceipt, kRecoveryContextReceiptPage> receipts{};
};

// Caller releases successful output with cJSON_free. All views remain valid
// throughout the call. Identity values used only for response validation are
// never sent in the request body.
esp_err_t BuildRecoveryContextRequest(const ContextExpectation& expected,
    std::string_view boot_id, std::string_view firmware_version, char** body, size_t* bytes);

// Parse one complete HTTPS response into caller-owned, discardable PSRAM
// scratch. The transport must already authenticate TLS and collect exactly
// one source acknowledgement header. The parser checks its exact value and
// the body challenge, actor, domain, session and page identity. Failure clears
// the completion bit. Callers retain previous evidence separately and must
// finish all pages and source rechecks before using this evidence for repair.
esp_err_t DecodeRecoveryContextPage(const ContextExpectation& expected,
    std::string_view source_ack, std::string_view body, RecoveryContextPage* scratch);

}  // namespace wqn::protocol::outbox
