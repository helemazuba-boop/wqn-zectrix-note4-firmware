#pragma once
#include <array>
#include <memory>
#include <string_view>
#include "runtime/recovery_session_source.h"

namespace wqn::runtime {
enum class RecoveryPackDomain : uint8_t { kWord=1, kNote=2 };
struct RecoveryPackSourceRequest {
    RecoveryPackDomain domain=RecoveryPackDomain::kWord;
    std::array<char,37> scope_id{};
    uint64_t content_revision=0;
    std::array<uint8_t,32> sha256{};
};
struct RecoveryPackEntry {
    std::array<char,37> id{};
    std::array<char,81> word{}; // Native Word ordering uses word, not normalized_word.
    int32_t sort_index=0;
    uint32_t revision=0;
};
// Owned fixed-width entries in ORIGINAL file order. No legacy vector/string
// allocator, no copying/truncation of a Note body or title into this index.
// Only produced by the reader; public fields are trusted firmware data, not a
// deserialization or independent proof interface.
struct RecoveryPackIndex {
    RecoveryPackDomain domain=RecoveryPackDomain::kWord;
    std::array<char,37> scope_id{};
    uint64_t content_revision=0;
    size_t entry_count=0,hash_capacity=0;
    void* workspace=nullptr;
    RecoveryPackEntry* entries=nullptr;
    uint16_t* id_index=nullptr;
    const RecoveryPackEntry* Find(std::string_view id) const;
    // Logical UUID hit for detecting aliases, never permission to substitute
    // ID bytes. Membership callers must still require exact original bytes.
    const RecoveryPackEntry* FindUuid(std::string_view id) const;
};
struct RecoveryPackIndexDeleter {void operator()(RecoveryPackIndex*) const;};
using RecoveryPackIndexOwner=std::unique_ptr<RecoveryPackIndex,RecoveryPackIndexDeleter>;
struct RecoveryPackSourceProof {
    esp_err_t error=ESP_FAIL;
    bool payload_complete=false,full_sha_verified=false;
    uint32_t directory_entries=0,prefix_candidates=0,full_sha_matches=0;
    std::array<char,32> selected_basename{};
    uint32_t bytes=0;
    std::array<uint8_t,32> sha256{};
};
// Recovery/current schema, mounted, no active temp/pack-stream lease, sole
// StorageService owner in one transaction. Fixed /storage managed names only.
// Hash ALL matching-prefix candidates completely; an unreadable candidate is
// not absence. Full-hash mismatches cannot shadow the expected file. Identical
// payload aliases select the lexicographically smallest safe basename.
// Reopen selected file, hash the exact parsed bytes again, check EOF/metadata/
// close, strict bounded UTF-8/JSONL, header and all entry member/order fields.
// Word requires LF/CRLF as native code does; Note permits EOF termination.
// Actual I/O destinations remain internal 512-byte scratch. Checked PSRAM for
// bounded line and native entry/hash storage; cJSON allocation failure holds
// material. No ordinary C++ allocation, writes, cache repair or backup promotion.
// Copies request/budget; previous output unchanged on failure. Recursive calls
// leave active proof untouched. Require ESP_OK AND payload_complete. Cooperative
// deadline/cancel around SDK/VFS/JSON work, not hard call preemption.
// Validates local CONTENT, never pack_revision, historical READY registry,
// session/descriptor/eligibility/actor/receipt or repair authority. Recheck after
// networking. SDK SPIFFS has no inode freeze; this is no atomic snapshot or MAC.
esp_err_t ReadRecoveryPackOnOwner(const RecoveryPackSourceRequest&,
    const RecoverySessionSourceBudget&,RecoveryPackIndexOwner*,RecoveryPackSourceProof*);
// Repeat managed-name selection and rehash the selected bytes without
// allocating a pack index. Prior proof is an immutable result from the reader.
esp_err_t RecheckRecoveryPackOnOwner(const RecoveryPackSourceRequest&,
    const RecoveryPackSourceProof&,const RecoverySessionSourceBudget&);
} // namespace wqn::runtime
