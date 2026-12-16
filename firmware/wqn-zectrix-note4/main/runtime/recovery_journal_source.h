#pragma once
#include "runtime/recovery_damaged_selection.h"
#include "runtime/recovery_journal.h"
#include "runtime/recovery_session_source.h"

namespace wqn::runtime {
struct RecoveryJournalSourceRequest {
    RecoveryJournalDomain domain=RecoveryJournalDomain::kWord;
    RecoveryJournalCopyRole role=RecoveryJournalCopyRole::kPrimary;
    uint32_t expected_bytes=0;
    std::array<uint8_t,32> expected_sha256{};
};
struct RecoveryJournalSourceProof {
    esp_err_t error=ESP_FAIL;
    bool source_bytes_decoded=false;
    RecoveryJournalCopyRole role=RecoveryJournalCopyRole::kPrimary;
    RecoverySessionSourceObservation primary,interrupted,selected;
};
struct RecoveryJournalFrameScan {
    std::array<uint8_t,32> observations_sha256{};
    uint32_t observations=0;
    uint32_t markers=0;
    uint32_t damaged=0;
    uint32_t unsupported=0;
    uint16_t tail_bytes=0;
    bool complete=false;
};
struct RecoveryJournalCopies {
    std::array<RecoverySessionSourceObservation,kRecoveryJournalCopies> files;
    std::array<RecoveryJournalCopyState,kRecoveryJournalCopies> states{};
    std::array<RecoveryJournalFrameScan,kRecoveryJournalCopies> scans;
};
// Caller must independently verify the complete logical export before and
// after networking. Output contains selected observation frames only for
// content/receipt validation. It cannot stand in for a native replay source.
esp_err_t ReadRecoveryDamagedJournalOnOwner(RecoveryJournalDomain,
    const std::array<char,37>& session_id,const RecoveryDamagedObservationPin*,size_t count,
    const RecoverySessionSourceBudget&,RecoveryJournal*,std::array<uint8_t,32>*);
// After ordinary mount but before business tasks. Only a complete, proved
// CRC failure with no readable or inconclusive fallback can request recovery.
// Timeout and newer formats keep the ordinary boot and its existing guards.
uint8_t ProbeRecoveryJournalBootHoldOnOwner(const RecoverySessionSourceBudget&);
// Full SHA/codec per source, serialized and bounded. The .tmp slot is hashed
// for preservation and remains unpublished. Published roles also report the
// SHA-256 of (LE32 byte offset, raw observation) pairs in physical order.
// This summary counts repeated frames and carries no replay authority.
// Outputs commit only on completion.
esp_err_t InspectRecoveryJournalCopiesOnOwner(RecoveryJournalDomain,
    const RecoverySessionSourceBudget&, RecoveryJournalCopies*);
// Recovery boot/current schema/mounted storage/no leases/sole storage owner.
// Fixed original paths only; no cache/backup promotion, repair or writes. Copies
// request/budget and streams through internal scratch: one checked PSRAM journal
// workspace, not a second whole-file buffer. Even malformed complete files are
// fully read/hashed/closed before they can justify a later published copy.
// A valid or inconclusive higher-priority copy blocks lower-priority selection.
// A corrupt earlier copy may still contain facts missing from the selected one. This proof is
// only selected-source decoding, NOT a disposition proof for other originals or
// permission to install. Keep/reconcile every original in the eventual plan.
// Cooperative deadline/cancel; recheck sources after networking. Prior output
// stays intact on failure; recursive admission leaves proof untouched too.
esp_err_t ReadRecoveryJournalOnOwner(const RecoveryJournalSourceRequest&,
    const RecoverySessionSourceBudget&,RecoveryJournal*,RecoveryJournalSourceProof*);
} // namespace wqn::runtime
