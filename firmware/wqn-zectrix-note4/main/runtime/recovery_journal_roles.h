#pragma once
#include <cstddef>
#include <cstdint>

namespace wqn::runtime {
enum class RecoveryJournalDomain : uint8_t { kWord = 1, kNote = 2 };
// Native selection order, followed by the unpublished staging slot.
enum class RecoveryJournalCopyRole : uint8_t { kPrimary, kInterrupted, kBackup, kTemporary, kCount };
enum class RecoveryJournalCopyState : uint8_t {
    kUnchecked, kAbsent, kReadable, kDamaged, kUnsupported, kIoUncertain, kLimit, kUnpublished
};
constexpr size_t kRecoveryJournalCopies = static_cast<size_t>(RecoveryJournalCopyRole::kCount);
constexpr uint8_t kWordJournalBootHold = 1, kNoteJournalBootHold = 2;
inline constexpr bool IsPublishedRecoveryJournalCopy(RecoveryJournalCopyRole role) {
    return role < RecoveryJournalCopyRole::kTemporary;
}
inline constexpr RecoveryJournalDomain kJournalDomains[]{RecoveryJournalDomain::kWord, RecoveryJournalDomain::kNote};
inline const char* RecoveryJournalCopyPath(RecoveryJournalDomain domain, RecoveryJournalCopyRole role) {
    constexpr const char* paths[][kRecoveryJournalCopies] = {
        {"/storage/wout.v1", "/storage/wout.rec", "/storage/wout.bak", "/storage/wout.tmp"},
        {"/storage/nout.v1", "/storage/nout.rec", "/storage/nout.bak", "/storage/nout.tmp"}
    };
    const auto d=static_cast<size_t>(domain);
    const auto r=static_cast<size_t>(role);
    return d>=1 && d<=2 && r<kRecoveryJournalCopies ? paths[d-1][r] : nullptr;
}
} // namespace wqn::runtime
