#pragma once
#include "runtime/recovery_journal.h"
#include "runtime/recovery_session_source.h"

namespace wqn::runtime {
struct RecoveryJournalSourceRequest {
    RecoveryJournalDomain domain=RecoveryJournalDomain::kWord;
    bool backup=false;
    uint32_t expected_bytes=0;
    std::array<uint8_t,32> expected_sha256{};
};
struct RecoveryJournalSourceProof {
    esp_err_t error=ESP_FAIL;
    bool source_bytes_decoded=false,backup=false;
    RecoverySessionSourceObservation primary,selected;
};
// Recovery boot/current schema/mounted storage/no leases/sole storage owner.
// Fixed original paths only; no cache/backup promotion, repair or writes. Copies
// request/budget and streams through internal scratch: one checked PSRAM journal
// workspace, not a second whole-file buffer. Even malformed complete files are
// fully read/hashed/closed before they can justify probing an explicit backup.
// Valid, future/noncanonical, oversized or I/O-ambiguous primary blocks backup.
// A corrupt primary may still contain facts missing from backup: this proof is
// only selected-source decoding, NOT a disposition proof for other originals or
// permission to install. Keep/reconcile every original in the eventual plan.
// Cooperative deadline/cancel; recheck sources after networking. Prior output
// stays intact on failure; recursive admission leaves proof untouched too.
esp_err_t ReadRecoveryJournalOnOwner(const RecoveryJournalSourceRequest&,
    const RecoverySessionSourceBudget&,RecoveryJournal*,RecoveryJournalSourceProof*);
} // namespace wqn::runtime
