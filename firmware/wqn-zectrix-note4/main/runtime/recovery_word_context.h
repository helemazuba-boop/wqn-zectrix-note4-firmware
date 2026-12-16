#pragma once
#include <array>
#include "storage.h"
#include "word_study_store.h"

namespace wqn::runtime {
struct RecoveryWordContextBinding {
    protocol::word_study_v1::Mode mode = protocol::word_study_v1::Mode::kSequential;
    std::array<char, 37> session_id{};
    uint32_t scope_generation = 0;
};
struct RecoveryWordContextBudget {
    int64_t deadline_us = 0;
    bool (*cancelled)(void*) = nullptr;
    void* context = nullptr;
};
enum class RecoveryWordPauseSource : uint8_t { kSnapshot, kNvs, kStaleNvs, kLegacy, kStaleLegacy };
struct RecoveryWordContext {
    esp_err_t error = ESP_FAIL;
    bool pause_and_generation_complete = false;
    WordRecoveryNvsSnapshot nvs;
    bool legacy_checked = false, legacy_found = false;
    std::array<uint8_t, 52> legacy_bytes{};
    bool overlay_present = false, paused = false; // Only consume paused with overlay_present.
    RecoveryWordPauseSource pause_source = RecoveryWordPauseSource::kSnapshot;
    std::array<char, 37> observed_cursor_session_id{};
    std::array<uint8_t, 32> fingerprint{};
};

// Boot recovery, current schema, mounted storage/no active leases, sole owner,
// caller's whole
// transaction. Fixed payload buffers, no writes, cursor migration or cache
// mutation. SDK/stdio may allocate handles. NVS wins even for a stale SID; only proven absence permits reading
// the per-mode primary .cur, never .ctp/.cbk. Corrupt/unknown data stays held.
// Checks all seven observed NVS cursors and the actual committed generation;
// rejects pending deck-switch markers. Scope 0 is valid when really stored.
// Binding must ultimately come from independently checked original session
// bytes. This API does NOT establish that binding, default deck/pack validity,
// native replay, online receipts, atomic snapshot or installation permission.
// Fingerprint covers this binding, observed NVS fields and selected legacy
// bytes; compare after networking too. It is no MAC/ELF/authentication proof.
// Cooperative cancellation/deadline around calls, no preemption of NVS/VFS/SHA.
// Recursive admission leaves the active output untouched and returns an error;
// always require ESP_OK as well as pause_and_generation_complete before use.
esp_err_t InspectRecoveryWordContextOnOwner(const RecoveryWordContextBinding& binding,
    const RecoveryWordContextBudget& budget, RecoveryWordContext* output);
} // namespace wqn::runtime
