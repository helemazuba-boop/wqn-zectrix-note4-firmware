#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

#include "esp_err.h"
#include "power/night_sleep.h"

namespace wqn {

enum class ImageRenderMode : uint8_t {
    kBlackWhite = 0,
    kGray16 = 1,
};

struct StorageCapacitySnapshot {
    bool spiffs_valid = false;
    size_t spiffs_total_bytes = 0;
    size_t spiffs_used_bytes = 0;
    bool nvs_valid = false;
    size_t nvs_used_entries = 0;
    size_t nvs_free_entries = 0;
    size_t nvs_total_entries = 0;
};

// [word-session-cursor-nvs] The 52 B pause/resume cursor, moved off SPIFFS
// (doc/1005-storage-rewrite-todo.md §五之十). It used to cost a 1,766 ms median
// AtomicWrite per answer, which is half of the "answering takes 4.3 s" symptom.
//
// The NVS primitives run inline because the caller is already the storage owner
// task; re-queuing through SaveBlobToNvs would nest a second writer inside a
// transaction (§7.4). `key` comes from the caller's per-mode table so this
// header keeps no dependency on the word protocol types.
esp_err_t SaveWordSessionCursorNvs(const char* key, const void* record, size_t size);
// `*found` stays false and the result stays ESP_OK when no cursor is stored --
// that is the "this mode is unused / not migrated yet" case, not an error. The
// caller then falls back to the legacy .cur file. found must not be null.
// A present value with the wrong size/type or an I/O failure is an error;
// it must not be used as permission to fall back to stale legacy state.
esp_err_t LoadWordSessionCursorNvs(const char* key, void* record, size_t size, bool* found);
// [word-session-cursor-nvs] Erase one mode's cursor. ClearSessionTransaction
// needs this because it used to unlink .cur/.ctp/.cbk, and once the value moved
// to NVS those file removals clear nothing and the erased session leaves an
// orphan blob behind (4 entries of the 504-entry budget, §五之十). NOT_FOUND is
// success: clearing a mode that never had a cursor is the normal case.
esp_err_t ClearWordSessionCursorNvs(const char* key);

// Fixed current Word modes: sequential/random/dictionary/review/intake/shuffle/mistakes.
// Read-only observations, not decoded pause values or a complete NVS backup.
struct WordRecoveryCursorBytes {
    esp_err_t error = ESP_FAIL;
    bool found = false;  // false proves absence only when error == ESP_OK.
    size_t stored_bytes = 0;
    size_t copied_bytes = 0;
    std::array<uint8_t, 64> bytes{};
};

struct WordRecoveryNvsSnapshot {
    esp_err_t error = ESP_FAIL;
    esp_err_t namespace_error = ESP_FAIL;
    bool namespace_found = false;
    bool read_complete = false;
    esp_err_t scope_error = ESP_FAIL;
    bool scope_found = false;
    uint64_t committed_scope_generation = 0;
    uint32_t cached_scope_generation_before = 0;
    uint32_t cached_scope_generation_after = 0;
    esp_err_t pending_marker_error = ESP_FAIL;
    bool pending_marker_found = false;
    size_t pending_marker_bytes = 0;  // Includes the string terminator.
    std::array<WordRecoveryCursorBytes, 7> cursors{};
};

// Must run on StorageService's internal-stack owner in the caller's transaction.
// Copies <=64 raw bytes per known key; larger/typed/I/O failures remain explicit.
// Does not initialize NVS, migrate cursors, read credentials, or establish a
// maintenance freeze, filesystem snapshot, device identity or repair permission.
esp_err_t InspectWordRecoveryNvsOnStorageOwner(WordRecoveryNvsSnapshot* snapshot);

// Fixed read-only recovery observations; the token itself never leaves the
// owner's internal stack. Hash is the existing local-eligibility actor binding,
// not a server actor identity or repair permission. Missing and present-empty
// default scopes stay distinguishable; both mean "all decks" to native code.
struct StorageRecoveryDomainContext {
    esp_err_t error=ESP_FAIL;
    bool read_complete=false,namespace_found=false,word_scope_requested=false;
    bool default_deck_found=false;
    std::array<char,37> default_deck{};
    bool scope_generation_found=false;
    uint64_t scope_generation=0;
    bool pending_marker_found=false;
    size_t pending_marker_bytes=0;
    bool pairing_binding_found=false;
    std::array<uint8_t,32> pairing_binding{};
};
// Recovery/current schema/mounted/no temp or pack-stream lease, storage owner,
// caller's transaction only. No NVS initialization, migration, cache changes,
// WiFi reads, writes or credential disclosure. Note callers pass false and do
// not depend on unrelated Word metadata. Requires ESP_OK AND read_complete.
esp_err_t InspectStorageRecoveryDomainContextOnOwner(bool include_word_scope,
    StorageRecoveryDomainContext* output);

struct DeviceControlState {
    uint64_t config_revision = 0;
    uint64_t sync_cursor = 0;
};

enum class SyncJournalPhase : uint8_t {
    kClean = 0,
    kPending = 1,
    kFetching = 2,
    kInstalling = 3,
    kBackoff = 4,
    kBlocked = 5,
};

struct SyncJournalContentState {
    uint64_t desired_revision = 0;
    uint64_t applied_revision = 0;
    SyncJournalPhase phase = SyncJournalPhase::kClean;
    uint8_t retry_attempt = 0;
    uint64_t retry_not_before_unix_seconds = 0;
    char desired_snapshot_id[65] = {};
    char active_snapshot_id[65] = {};
};

struct SyncJournalRetryState {
    uint64_t not_before_unix_seconds = 0;
    uint8_t attempt = 0;
};

struct SyncJournalOutboxRetryState {
    char request_id[65] = {};
    uint64_t not_before_unix_seconds = 0;
    uint8_t attempt = 0;
    uint8_t cause = 0;
};

struct SyncJournal {
    uint32_t schema_version = 2;
    uint64_t config_revision = 0;
    uint64_t sync_cursor = 0;
    SyncJournalRetryState full_sync_retry = {};
    SyncJournalContentState word_packs = {};
    SyncJournalContentState note_packs = {};
    SyncJournalContentState problem_packs = {};
    SyncJournalOutboxRetryState word_outbox = {};
    SyncJournalOutboxRetryState note_outbox = {};
    SyncJournalOutboxRetryState problem_outbox = {};
    char protocol_blocked_image_id[65] = {};
    bool word_packs_japanese = false;
};

esp_err_t InitStorage();
esp_err_t MountStorageForPendingRepairOnOwner();
bool ReadStorageCapacitySnapshot(StorageCapacitySnapshot* snapshot);
// Reclaims only disposable files (stale temps and the shared note/problem
// image cache), runs bounded SPIFFS GC, then requires `required_bytes` plus a
// fixed safety reserve. Referenced pack/manifests are never removed here.
esp_err_t EnsurePackDownloadCapacity(
    size_t required_bytes,
    size_t safety_reserve_bytes = 256U * 1024U);
esp_err_t LoadAccessToken(std::string* token);
// Audio workers may have PSRAM stacks. Dispatch NVS reads to the internal-stack
// storage owner; never call from the UI. Queued foreground work can time out,
// but a started transaction completes before the caller's context is released.
// Holds the storage sleep lease across the queued read and its completion.
esp_err_t LoadAccessTokenFromStorageService(std::string* token);
esp_err_t SaveAccessToken(const std::string& token);
esp_err_t ClearAccessToken();
bool IsValidAccessToken(const std::string& token);
std::string MaskTokenForLog(const std::string& token);
// The journal is the sole control/content checkpoint. Legacy v3 NVS scalar
// keys are not advanced or imported: they cannot represent an atomic pair.
// With no journal bootstrap starts at zero; valid v1/v2 journals stay readable.
// The temp/backup/rename recovery still requires physical power-cut HIL.
esp_err_t LoadSyncJournal(SyncJournal* journal);
// [storage-single-writer] Dispatches the commit to the StorageService task so
// the journal's rename sequence can never interleave with a pack or NVS write
// from another task. The kStorage lease is held by the caller across the queue
// wait, so the write is never refused by a quiesce it should have blocked.
// The raw entry point is file-local on purpose.
// Exact-byte deduplication is against the last successful commit only. Any
// failed filesystem commit invalidates that cache. reason is a static label,
// not a request identity or credential; it is used only for diagnostics.
esp_err_t SaveSyncJournalThroughStorageService(
    const SyncJournal& journal, const char* reason = "unspecified");

esp_err_t LoadAutoSyncIntervalMinutes(uint32_t* minutes);
esp_err_t LoadNightSleepSettings(NightSleepSettings* settings);
esp_err_t SaveNightSleepSettingsForeground(NightSleepSettings settings);
// [persist-worker] Worker-dedicated variant: routes the NVS commit through the
// FOREGROUND storage queue so the persist worker's wait behind background pack
// writes is bounded (once a transaction starts it may still wait without a
// fixed deadline). UI code must not call this synchronously.
esp_err_t SaveAutoSyncIntervalMinutesForeground(uint32_t minutes);
esp_err_t LoadBootFullSyncAttemptUnixSeconds(int64_t* seconds);
esp_err_t SaveBootFullSyncAttemptUnixSeconds(int64_t seconds);
std::string AutoSyncIntervalLabel(uint32_t minutes);
esp_err_t LoadImageRenderMode(ImageRenderMode* mode);
esp_err_t SaveImageRenderModeForeground(ImageRenderMode mode);
std::string ImageRenderModeLabel(ImageRenderMode mode);
// [ai-follow] 「AI 回复时翻页」: whether a reply drags the viewport to its newest
// line. A missing key reads as true (the product default). The AI session keeps
// the copy the follow step actually reads; boot seeds it from here.
esp_err_t LoadAiAutoFollow(bool* follow);
// [persist-worker] Worker-dedicated variant (see SaveAutoSyncIntervalMinutesForeground).
esp_err_t SaveAiAutoFollowForeground(bool follow);
// [detail] Agent-tier cloud detail tier (0 简要 / 1 标准 / 2 详细). A missing or
// out-of-range key reads as the full tier (kOpenCodeDetailDefault in
// opencode_model.h). The opencode session keeps the copy the request builders
// read; boot seeds it from here.
esp_err_t LoadAgentDetailLevel(uint8_t* level);
// [persist-worker] Worker-dedicated variant (see SaveAutoSyncIntervalMinutesForeground).
esp_err_t SaveAgentDetailLevelForeground(uint8_t level);
// [word-sequential-chain] How far the library walk (顺序过词库) has come:
// the index of the next word to study. Device-local and independent of any
// session record, so it survives a finished/cleared session. Reset to 0 when
// the deck scope changes (the index is relative to the scoped library).
esp_err_t LoadWordSequentialCursor(uint32_t* cursor);
// [storage-single-writer] Foreground storage write: a tiny NVS value that must
// not queue behind a multi-MB pack sync. It used to run the NVS primitives
// inline on the caller's task, which is the UI task for most callers.
esp_err_t SaveWordSequentialCursor(uint32_t cursor);

// Default word deck for the device (empty = all decks). The word page's
// study sessions scope to it; the other decks enter via the note screen's
// mixed [词] rows.
esp_err_t LoadDefaultWordDeckId(std::string* deck_id);
// [deck-scope] Recoverable default-deck change protocol (c5). A deck switch
// must clear both persisted word sessions (SPIFFS) and save the new deck +
// scope generation (NVS); there is no cross-NVS/SPIFFS atomicity, so a marker
// makes the sequence recoverable instead: write marker -> clear sessions ->
// save deck+generation -> clear marker. A power cut leaves the marker behind
// and boot replays the (idempotent) tail. Runs the whole sequence as ONE
// foreground storage transaction on the persist worker (never call from the
// UI task synchronously).
esp_err_t ChangeDefaultWordDeckForeground(const std::string& deck_id);
// Boot-time recovery + generation-cache seeding. Call once in InitStorage
// (after StartStorageService, before any word session loads). Idempotent.
esp_err_t RecoverDefaultDeckScopeChange();
// Current deck-scope generation (RAM cache of the NVS value, seeded at boot,
// bumped when a deck change commits). Sessions stamp it on save and are
// rejected on load when it no longer matches (second line of defense behind
// the marker protocol). Atomic; safe from any task.
uint32_t GetDeckScopeGeneration();
// False during an unresolved default-deck transaction or failed metadata read.
// Generation equality alone does not authorize session use while this is false.
bool IsWordDeckScopeReady();
// Narrow exception for session cleanup within a validated storage-owner tail.
bool IsDeckScopeCleanupOnStorageOwner();
// [word-scope-reset] Drops every word session after a word-page scope switch
// that does not change the default deck: commits a new scope generation first
// (making existing session files inert), then removes the four session files and
// the walk cursor. One foreground storage transaction; blocks its caller, which
// today is the UI task.
esp_err_t ResetWordSessionScope();
esp_err_t LoadVolumePercent(int* percent);
// [persist-worker] Worker-dedicated variant (see SaveAutoSyncIntervalMinutesForeground).
esp_err_t SaveVolumePercentForeground(int percent);
std::string VolumeLabel(int percent);
int GetPlaybackVolumePercent();  // cached level (0-100); applied to ES8311 DAC registers
// [persist-worker] Update the runtime playback cache without a durable write.
// The UI thread calls this right after a successful volume-save reserve/enqueue
// so playback uses the new level immediately (the durable NVS commit runs async
// on the persist worker). Atomic; safe from any task.
void SetPlaybackVolumeCache(int percent);
esp_err_t FactoryResetNvsAndRestart();

esp_err_t LoadWifiCredentials(std::string* ssid, std::string* password);

// [wifi-redundancy] Dual-slot WiFi credential store. The store is a versioned
// NVS blob holding up to two (ssid, password) slots plus a `preferred` index
// pointing at the configured primary network. Automatic failover never changes
// this identity. Existing blobs retain their current preferred slot as primary;
// the layout and version are unchanged. Persistence is a
// single atomic blob commit (the legacy per-key wifi_ssid/wifi_pass pair could
// tear across power loss). Load is a pure read; MigrateLegacyWifiCredentialsIfNeeded
// performs the legacy-key migration explicitly.
struct WifiCredentialSlot {
    char ssid[33];       // 32 + NUL
    char password[65];   // 64 + NUL
};
struct WifiCredentialStore {
    uint8_t version = 0;    // kWifiCredentialStoreVersion when valid
    uint8_t preferred = 0;  // index of the configured primary slot
    uint8_t count = 0;      // 0..2 occupied slots
    WifiCredentialSlot slots[2] = {};
};

struct StorageRecoveryNetworkCredentials {
    WifiCredentialStore wifi;
    char access_token[65] = {};
};

// Storage owner, known generation-3 recovery only. Bounded NVS_READONLY
// reads; legacy credentials may be used in RAM, never migrated or erased.
// A malformed present blob cannot fall back to legacy credentials.
esp_err_t LoadStorageRecoveryNetworkCredentialsOnOwner(
    StorageRecoveryNetworkCredentials* credentials);

// Stable roles exposed by the provisioning UI. `kPrimary` addresses the
// preferred slot; `kBackup` addresses the other slot without changing which
// network is preferred.
enum class WifiCredentialRole : uint8_t {
    kPrimary = 0,
    kBackup,
};

// Outcome of MigrateLegacyWifiCredentialsIfNeeded. kRetryLater means nothing
// durable changed and the caller is expected to try again later; kMigrated and
// kNothingToMigrate are both terminal (the store on flash is already correct),
// so callers normally only branch on kRetryLater.
enum class WifiLegacyMigrationResult : uint8_t {
    kNothingToMigrate,
    kMigrated,
    kRetryLater,
};

// Pure read of the store. Validates the blob; an absent, size-mismatched or
// invalid blob yields an empty versioned store (count == 0) and ESP_OK, because
// this runs on the UI task and must never write. A genuine NVS read failure is
// returned to the caller instead of being reported as an empty store, so an
// upsert cannot write over a store it failed to read.
esp_err_t LoadWifiCredentialStore(WifiCredentialStore* store);
// [wifi-redundancy] Migrates the legacy wifi_ssid/wifi_pass pair into the
// versioned blob, then erases whichever legacy keys were actually present (an
// empty-valued key is left behind rather than costing an extra NVS commit). Also
// clears orphan legacy keys when a valid blob already exists. Idempotent: the
// durable end state is the same however often it runs, and a device with nothing
// to migrate performs no write and takes no lease. It DOES block its caller on
// the storage queue while it writes, so only app_main / boot-time init and the
// connectivity and provisioning tasks may call it -- never the UI task.
WifiLegacyMigrationResult MigrateLegacyWifiCredentialsIfNeeded();
// Persists the whole store as one atomic NVS blob commit.
esp_err_t SaveWifiCredentialStore(const WifiCredentialStore& store);
// Insert or update a credential: same-SSID slots get their password refreshed,
// a free slot is appended when available, otherwise the non-preferred slot is
// replaced. The touched slot becomes preferred. No-op writes (identical
// ssid+password already preferred) skip the NVS commit.
esp_err_t UpsertWifiCredential(const std::string& ssid, const std::string& password);
// Updates one provisioning role explicitly. `keep_existing_password` is only
// accepted when the submitted SSID still matches the credential currently in
// that role. A backup cannot be created before a primary credential exists.
esp_err_t SetWifiCredentialForRole(
    WifiCredentialRole role,
    const std::string& ssid,
    const std::string& password,
    bool keep_existing_password);
// Explicitly makes `index` the configured primary slot. Writes only when the value
// actually changes, to bound NVS wear.
// PowerCoordinator boundary. Writes are serialized by StorageService and each
// accepted transaction holds kStorage, so Ready means every commit is durable.
// A preparation transaction owns its context/blocker beyond caller timeout;
// only the current quiesce generation can start it. Timeout is never Ready.
esp_err_t PrepareStorageForSleep(int64_t deadline_us, uint32_t generation);
void RollbackStorageAfterSleepAbort();

}  // namespace wqn
