#include "storage.h"
#include "runtime/recovery_journal_source.h"
#include "runtime/wake_context.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <sys/stat.h>
#include <ctime>
#include <unistd.h>
#include <vector>

#include "cJSON.h"
#include "device_protocol/json_depth_guard.h"
#include "device_protocol/json_syntax_probe.h"
#include "device_protocol/word_edition.h"
#include "config.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_spiffs.h"
#include "mbedtls/sha256.h"
#include "runtime/pack_stream_path_lease.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "services/sync_service.h"
#include "runtime/sleep_coordinator.h"
#include "runtime/storage_schema.h"
#include "runtime/storage_evidence.h"
#include "runtime/nvs_typed_value.h"
#include "runtime/storage_temp_file_lease.h"
#include "services/storage_service.h"
#include "sdkconfig.h"
#include "word_study_store.h"

namespace {

constexpr char kTag[] = "wqn_storage";
constexpr size_t kAccessTokenLength = 64;
constexpr char kProblemsKey[] = "problems";
constexpr char kPendingReviewsKey[] = "pending_reviews";
constexpr char kAutoSyncIntervalMinKey[] = "sync_min";
constexpr char kNightSleepKey[] = "night_sleep";
constexpr char kBootFullSyncAttemptKey[] = "boot_sync_at";
constexpr char kImageRenderModeKey[] = "img_render";
// [ai-follow] 「AI 回复时翻页」 (1 = on). A missing key reads as on: the
// product default, and the behaviour the AI page shipped before the toggle
// became durable.
constexpr char kAiAutoFollowKey[] = "ai_follow";
// [detail] Agent-tier cloud detail tier (0 简要 / 1 标准 / 2 详细). A missing
// or out-of-range key reads as the full tier (see LoadAgentDetailLevel).
constexpr char kAgentDetailLevelKey[] = "agent_detail";
#if CONFIG_WQN_WORD_LANGUAGE_JAPANESE
constexpr char kDefaultWordDeckKey[] = "word_ja_deck";
constexpr char kWordSequentialCursorKey[] = "word_ja_seq";
#else
constexpr char kDefaultWordDeckKey[] = "word_deck";
constexpr char kWordSequentialCursorKey[] = "word_seq_idx";
#endif
constexpr char kWifiSsidKey[] = "wifi_ssid";
constexpr char kWifiPasswordKey[] = "wifi_pass";
// [wifi-redundancy] Versioned dual-slot credential blob (replaces the per-key
// wifi_ssid/wifi_pass pair with a single atomic commit).
constexpr char kWifiCredsBlobKey[] = "wifi_creds";
constexpr uint8_t kWifiCredentialStoreVersion = 1;
constexpr char kControlConfigRevisionKey[] = "v3_cfg_rev";
constexpr char kControlSyncCursorKey[] = "v3_cursor";
static_assert(sizeof(kAutoSyncIntervalMinKey) <= 16, "NVS key must fit ESP-IDF's 15-character limit");
static_assert(sizeof(kBootFullSyncAttemptKey) <= 16, "NVS key must fit ESP-IDF's 15-character limit");
static_assert(sizeof(kImageRenderModeKey) <= 16, "NVS key must fit ESP-IDF's 15-character limit");
static_assert(sizeof(kAiAutoFollowKey) <= 16, "NVS key must fit ESP-IDF's 15-character limit");
static_assert(sizeof(kAgentDetailLevelKey) <= 16, "NVS key must fit ESP-IDF's 15-character limit");
static_assert(sizeof(kWifiSsidKey) <= 16, "NVS key must fit ESP-IDF's 15-character limit");
static_assert(sizeof(kWifiPasswordKey) <= 16, "NVS key must fit ESP-IDF's 15-character limit");
static_assert(sizeof(kWifiCredsBlobKey) <= 16, "NVS key must fit ESP-IDF's 15-character limit");
static_assert(sizeof(kControlConfigRevisionKey) <= 16, "NVS key must fit ESP-IDF's 15-character limit");
static_assert(sizeof(kControlSyncCursorKey) <= 16, "NVS key must fit ESP-IDF's 15-character limit");
constexpr char kStoragePartitionLabel[] = "storage";
constexpr char kStorageBasePath[] = "/storage";
constexpr char kSyncJournalPath[] = "/storage/sync_journal.json";
constexpr char kSyncJournalTempPath[] = "/storage/sync_journal.tmp";
constexpr char kSyncJournalBackupPath[] = "/storage/sync_journal.bak";
constexpr size_t kSyncJournalMaxBytes = 8192;
constexpr size_t kPackGcAttemptBytes = 1024U * 1024U;
constexpr time_t kStaleTempAgeSeconds = 5 * 60;

struct PackCapacityRequest {
    size_t required_bytes = 0;
    size_t safety_reserve_bytes = 0;
};

bool HasSuffix(const std::string& value, const char* suffix)
{
    const size_t suffix_length = std::strlen(suffix);
    return value.size() >= suffix_length &&
        value.compare(value.size() - suffix_length, suffix_length, suffix) == 0;
}

esp_err_t EnsurePackDownloadCapacityTransaction(void* opaque)
{
    const auto* request = static_cast<const PackCapacityRequest*>(opaque);
    if (request == nullptr ||
        request->required_bytes > SIZE_MAX - request->safety_reserve_bytes) {
        return ESP_ERR_INVALID_ARG;
    }
    const size_t target =
        request->required_bytes + request->safety_reserve_bytes;
    size_t total = 0;
    size_t used = 0;
    ESP_RETURN_ON_ERROR(
        esp_spiffs_info(kStoragePartitionLabel, &total, &used),
        kTag,
        "read SPIFFS capacity before pack download");
    size_t available = total > used ? total - used : 0;
    if (available >= target) {
        return ESP_OK;
    }

    // [storage-capacity-fix] Serialization covers individual transactions,
    // but pack streams hold FILEs across them. Wall-clock age does not prove
    // abandonment (SNTP can jump forward). Skip generic temp reclamation while
    // a stream lease is active; image eviction and bounded GC remain available.
    DIR* directory = wqn::runtime::HasActiveStorageTempFileLease()
        ? nullptr : opendir(kStorageBasePath);
    if (directory != nullptr) {
        const time_t now = std::time(nullptr);
        while (dirent* entry = readdir(directory)) {
            const std::string name = entry->d_name;
            if (!HasSuffix(name, ".tmp")) {
                continue;
            }
            const std::string path = std::string(kStorageBasePath) + "/" + name;
            struct stat info = {};
            if (stat(path.c_str(), &info) != 0 || info.st_mtime <= 0 ||
                now <= info.st_mtime ||
                now - info.st_mtime < kStaleTempAgeSeconds) {
                // With no live stream lease, still retain fresh, unclocked or
                // future-dated remnants instead of guessing their age.
                continue;
            }
            if (unlink(path.c_str()) == 0) {
                ESP_LOGI(kTag, "removed stale storage temp: %s", name.c_str());
            }
        }
        closedir(directory);
    }

    struct ImageCandidate {
        std::string path;
        time_t mtime = 0;
    };
    std::vector<ImageCandidate> images;
    directory = opendir(kStorageBasePath);
    if (directory != nullptr) {
        while (dirent* entry = readdir(directory)) {
            const std::string name = entry->d_name;
            if (name.rfind("ni_", 0) != 0 || !HasSuffix(name, ".wqni")) {
                continue;
            }
            const std::string path = std::string(kStorageBasePath) + "/" + name;
            struct stat info = {};
            images.push_back({path, stat(path.c_str(), &info) == 0 ? info.st_mtime : 0});
        }
        closedir(directory);
    }
    std::sort(images.begin(), images.end(), [](const auto& left, const auto& right) {
        return left.mtime < right.mtime;
    });
    for (const ImageCandidate& image : images) {
        if (esp_spiffs_info(kStoragePartitionLabel, &total, &used) != ESP_OK) {
            return ESP_FAIL;
        }
        available = total > used ? total - used : 0;
        if (available >= target) {
            break;
        }
        if (unlink(image.path.c_str()) == 0) {
            ESP_LOGI(kTag, "evicted image cache for pack capacity: %s",
                     image.path.c_str());
        }
    }

    const size_t gc_target = std::min(target, kPackGcAttemptBytes);
    const esp_err_t gc_result = esp_spiffs_gc(kStoragePartitionLabel, gc_target);
    if (gc_result != ESP_OK && gc_result != ESP_ERR_NOT_FINISHED) {
        ESP_LOGW(kTag, "SPIFFS GC before pack download failed: %s",
                 esp_err_to_name(gc_result));
    }
    ESP_RETURN_ON_ERROR(
        esp_spiffs_info(kStoragePartitionLabel, &total, &used),
        kTag,
        "read SPIFFS capacity after reclaim");
    available = total > used ? total - used : 0;
    if (available < target) {
        ESP_LOGW(
            kTag,
            "pack capacity blocked: required=%u reserve=%u available=%u total=%u",
            static_cast<unsigned>(request->required_bytes),
            static_cast<unsigned>(request->safety_reserve_bytes),
            static_cast<unsigned>(available),
            static_cast<unsigned>(total));
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

struct NvsHandle {
    ~NvsHandle()
    {
        if (handle != 0) {
            nvs_close(handle);
        }
    }

    nvs_handle_t handle = 0;
};

class StorageWriteGuard {
public:
    StorageWriteGuard(const char* holder, const char* file, int line)
        : lease_(wqn::runtime::SleepLease::TryAcquire(
              wqn::runtime::SleepBlocker::kStorage, holder, file, line))
    {
        if (!lease_) {
            ESP_LOGW(kTag, "storage write rejected during sleep quiesce: holder=%s", holder);
        }
    }

    explicit operator bool() const { return static_cast<bool>(lease_); }

private:
    wqn::runtime::SleepLease lease_;
};

class JsonDocument {
public:
    explicit JsonDocument(cJSON* root) : root_(root) {}
    explicit JsonDocument(const std::string& payload)
        : root_(wqn::protocol::JsonNestingWithinLimit(
                    payload.data(), payload.size())
                    ? cJSON_Parse(payload.c_str())
                    : nullptr) {}
    ~JsonDocument() { cJSON_Delete(root_); }

    cJSON* root() const { return root_; }

    JsonDocument(const JsonDocument&) = delete;
    JsonDocument& operator=(const JsonDocument&) = delete;

private:
    cJSON* root_ = nullptr;
};

esp_err_t LoadStringFromNvs(const char* key, std::string* value)
{
    if (value == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }

    NvsHandle nvs;
    esp_err_t result = nvs_open(WQN_NVS_NAMESPACE, NVS_READONLY, &nvs.handle);
    if (result == ESP_ERR_NVS_NOT_FOUND) {
        value->clear();
        return ESP_OK;
    }
    ESP_RETURN_ON_ERROR(result, kTag, "open NVS namespace");

    bool present = false;
    ESP_RETURN_ON_ERROR(
        wqn::runtime::ReadNvsTypedPresence(nvs.handle, key, NVS_TYPE_STR, &present),
        kTag, "check NVS string type");
    if (!present) {
        value->clear();
        return ESP_OK;
    }
    size_t required_size = 0;
    result = nvs_get_str(nvs.handle, key, nullptr, &required_size);
    ESP_RETURN_ON_ERROR(result, kTag, "measure NVS string");
    if (required_size == 0) return ESP_ERR_INVALID_SIZE;

    std::vector<char> buffer(required_size);
    const size_t measured_size = required_size;
    ESP_RETURN_ON_ERROR(nvs_get_str(nvs.handle, key, buffer.data(), &required_size), kTag, "read NVS string");
    if (required_size != measured_size || buffer.back() != '\0' ||
        std::memchr(buffer.data(), '\0', measured_size - 1) != nullptr) return ESP_ERR_INVALID_SIZE;
    value->assign(buffer.data(), measured_size - 1);
    return ESP_OK;
}

esp_err_t SaveStringToNvsRaw(const char* key, const std::string& value)
{
    NvsHandle nvs;
    ESP_RETURN_ON_ERROR(nvs_open(WQN_NVS_NAMESPACE, NVS_READWRITE, &nvs.handle), kTag, "open NVS namespace");

    esp_err_t result = nvs_set_str(nvs.handle, key, value.c_str());
    if (result == ESP_OK) {
        result = nvs_commit(nvs.handle);
    }
    return result;
}

struct StringWriteContext {
    const char* key;
    const std::string* value;
};

esp_err_t SaveStringTransaction(void* opaque)
{
    const auto* context = static_cast<const StringWriteContext*>(opaque);
    return SaveStringToNvsRaw(context->key, *context->value);
}

esp_err_t SaveStringToNvs(const char* key, const std::string& value)
{
    StringWriteContext context = {key, &value};
    return wqn::services::ExecuteStorageTransactionNamed(SaveStringTransaction, &context, "save-string");
}

esp_err_t LoadU64FromNvs(const char* key, uint64_t* value, bool* found)
{
    if (value == nullptr || found == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }

    *value = 0;
    *found = false;
    NvsHandle nvs;
    esp_err_t result = nvs_open(WQN_NVS_NAMESPACE, NVS_READONLY, &nvs.handle);
    if (result == ESP_ERR_NVS_NOT_FOUND) {
        return ESP_OK;
    }
    ESP_RETURN_ON_ERROR(result, kTag, "open NVS namespace");

    bool present = false;
    ESP_RETURN_ON_ERROR(
        wqn::runtime::ReadNvsTypedPresence(nvs.handle, key, NVS_TYPE_U64, &present),
        kTag, "check NVS u64 type");
    if (!present) return ESP_OK;
    uint64_t internal = 0;
    result = nvs_get_u64(nvs.handle, key, &internal);
    ESP_RETURN_ON_ERROR(result, kTag, "read NVS u64");
    *value = internal;
    *found = true;
    return ESP_OK;
}

esp_err_t SaveU64ToNvsRaw(const char* key, uint64_t value)
{
    NvsHandle nvs;
    ESP_RETURN_ON_ERROR(nvs_open(WQN_NVS_NAMESPACE, NVS_READWRITE, &nvs.handle), kTag, "open NVS namespace");

    esp_err_t result = nvs_set_u64(nvs.handle, key, value);
    if (result == ESP_OK) {
        result = nvs_commit(nvs.handle);
    }
    return result;
}

struct U64WriteContext {
    const char* key;
    uint64_t value;
};

esp_err_t SaveU64Transaction(void* opaque)
{
    const auto* context = static_cast<const U64WriteContext*>(opaque);
    return SaveU64ToNvsRaw(context->key, context->value);
}

esp_err_t SaveU64ToNvs(const char* key, uint64_t value)
{
    U64WriteContext context = {key, value};
    return wqn::services::ExecuteStorageTransactionNamed(SaveU64Transaction, &context, "save-u64");
}

esp_err_t LoadBlobFromNvs(const char* key, std::string* value)
{
    if (value == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }

    NvsHandle nvs;
    esp_err_t result = nvs_open(WQN_NVS_NAMESPACE, NVS_READONLY, &nvs.handle);
    if (result == ESP_ERR_NVS_NOT_FOUND) {
        value->clear();
        return ESP_OK;
    }
    ESP_RETURN_ON_ERROR(result, kTag, "open NVS namespace");

    bool present = false;
    ESP_RETURN_ON_ERROR(
        wqn::runtime::ReadNvsTypedPresence(nvs.handle, key, NVS_TYPE_BLOB, &present),
        kTag, "check NVS blob type");
    if (!present) {
        value->clear();
        return ESP_OK;
    }
    size_t required_size = 0;
    result = nvs_get_blob(nvs.handle, key, nullptr, &required_size);
    ESP_RETURN_ON_ERROR(result, kTag, "measure NVS blob");

    std::vector<char> buffer(required_size);
    const size_t measured_size = required_size;
    char empty = 0;
    void* destination = buffer.empty() ? static_cast<void*>(&empty) : buffer.data();
    ESP_RETURN_ON_ERROR(nvs_get_blob(nvs.handle, key, destination, &required_size), kTag, "read NVS blob");
    if (required_size != measured_size) return ESP_ERR_INVALID_SIZE;
    if (buffer.empty()) value->clear();
    else value->assign(buffer.data(), required_size);
    return ESP_OK;
}

esp_err_t SaveBlobToNvsRaw(const char* key, const std::string& value)
{
    NvsHandle nvs;
    ESP_RETURN_ON_ERROR(nvs_open(WQN_NVS_NAMESPACE, NVS_READWRITE, &nvs.handle), kTag, "open NVS namespace");

    esp_err_t result = nvs_set_blob(nvs.handle, key, value.data(), value.size());
    if (result == ESP_OK) {
        result = nvs_commit(nvs.handle);
    }
    return result;
}

struct BlobWriteContext {
    const char* key;
    const std::string* value;
};

esp_err_t SaveBlobTransaction(void* opaque)
{
    const auto* context = static_cast<const BlobWriteContext*>(opaque);
    return SaveBlobToNvsRaw(context->key, *context->value);
}

esp_err_t SaveBlobToNvs(const char* key, const std::string& value)
{
    BlobWriteContext context = {key, &value};
    return wqn::services::ExecuteStorageTransactionNamed(SaveBlobTransaction, &context, "save-blob");
}

esp_err_t ClearNvsKeyRaw(const char* key)
{
    NvsHandle nvs;
    esp_err_t result = nvs_open(WQN_NVS_NAMESPACE, NVS_READWRITE, &nvs.handle);
    if (result == ESP_ERR_NVS_NOT_FOUND) {
        return ESP_OK;
    }
    ESP_RETURN_ON_ERROR(result, kTag, "open NVS namespace");

    result = nvs_erase_key(nvs.handle, key);
    if (result == ESP_ERR_NVS_NOT_FOUND) {
        result = ESP_OK;
    }
    if (result == ESP_OK) {
        result = nvs_commit(nvs.handle);
    }
    return result;
}

esp_err_t ClearNvsKeyTransaction(void* opaque)
{
    return ClearNvsKeyRaw(static_cast<const char*>(opaque));
}


esp_err_t ClearNvsKey(const char* key)
{
    return wqn::services::ExecuteStorageTransactionNamed(
        ClearNvsKeyTransaction,
        const_cast<char*>(key), "clear-nvs-key");
}

bool IsValidAutoSyncInterval(uint32_t minutes)
{
    return minutes == 0 || minutes == 15 || minutes == 30 || minutes == 60 || minutes == 240;
}

esp_err_t InitStoragePartition()
{
    esp_vfs_spiffs_conf_t config = {};
    config.base_path = kStorageBasePath;
    config.partition_label = kStoragePartitionLabel;
    config.max_files = 8;
    // M7 owns all destructive recovery in the pre-business schema gate. A
    // mount failure here must stop startup instead of silently replacing data
    // and then running with an uncommitted schema generation.
    // Deliberately false: silently reformatting this partition on any mount
    // failure would destroy un-uploaded study observations
    // (/storage/wout.v1, wrej.v1, nout.v1, nrej.v1, po_outbox.jsonl).
    config.format_if_mount_failed = false;

    esp_err_t result = esp_vfs_spiffs_register(&config);
    // IDF also returns INVALID_STATE for exhausted mount slots and unsupported
    // encrypted partitions. Only a mounted instance of OUR partition is an
    // idempotent success; otherwise preserve the error for boot recovery.
    if (result == ESP_ERR_INVALID_STATE &&
        esp_spiffs_mounted(kStoragePartitionLabel)) {
        return ESP_OK;
    }
    ESP_RETURN_ON_ERROR(result, kTag, "mount storage SPIFFS");

    size_t total = 0;
    size_t used = 0;
    result = esp_spiffs_info(kStoragePartitionLabel, &total, &used);
    if (result == ESP_OK) {
        // Page size is logged because it is the one build-time setting that
        // silently changes every storage number in the log without changing
        // any code, so a log read without it can be misattributed.
        ESP_LOGI(kTag,
                 "storage SPIFFS ready: total=%u used=%u page_size=%d",
                 static_cast<unsigned>(total),
                 static_cast<unsigned>(used),
                 CONFIG_SPIFFS_PAGE_SIZE);
    } else {
        ESP_LOGW(kTag, "storage SPIFFS info failed: %s", esp_err_to_name(result));
    }
    return ESP_OK;
}

esp_err_t ClearIdentityStateRaw()
{
    NvsHandle nvs;
    esp_err_t result = nvs_open(WQN_NVS_NAMESPACE, NVS_READWRITE, &nvs.handle);
    if (result == ESP_ERR_NVS_NOT_FOUND) {
        return ESP_OK;
    }
    ESP_RETURN_ON_ERROR(result, kTag, "open NVS namespace");

    const char* const keys[] = {
        WQN_NVS_ACCESS_TOKEN_KEY,
        kControlConfigRevisionKey,
        kControlSyncCursorKey,
    };
    for (const char* key : keys) {
        result = nvs_erase_key(nvs.handle, key);
        if (result != ESP_OK && result != ESP_ERR_NVS_NOT_FOUND) {
            return result;
        }
    }
    return nvs_commit(nvs.handle);
}

esp_err_t ClearIdentityStateTransaction(void*)
{
    return ClearIdentityStateRaw();
}

esp_err_t ClearAccessTokenKeys()
{
    return wqn::services::ExecuteStorageTransactionNamed(
        ClearIdentityStateTransaction,
        nullptr, "clear-identity-state");
}

esp_err_t JsonToString(cJSON* root, std::string* output)
{
    if (root == nullptr || output == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }

    char* rendered = cJSON_PrintUnformatted(root);
    if (rendered == nullptr) {
        return ESP_ERR_NO_MEM;
    }
    *output = rendered;
    cJSON_free(rendered);
    return ESP_OK;
}

esp_err_t ReadStorageTextFile(const char* path, std::string* output)
{
    if (path == nullptr || output == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    output->clear();
    FILE* file = std::fopen(path, "rb");
    if (file == nullptr) {
        return errno == ENOENT ? ESP_ERR_NOT_FOUND : ESP_FAIL;
    }
    if (std::fseek(file, 0, SEEK_END) != 0) {
        std::fclose(file);
        return ESP_FAIL;
    }
    const long length = std::ftell(file);
    if (length >= 0 && static_cast<size_t>(length) > kSyncJournalMaxBytes) {
        std::fclose(file);
        return ESP_ERR_INVALID_STATE;
    }
    if (length < 0 || std::fseek(file, 0, SEEK_SET) != 0) {
        std::fclose(file);
        return ESP_FAIL;
    }
    output->resize(static_cast<size_t>(length));
    if (!output->empty() &&
        std::fread(output->data(), 1, output->size(), file) != output->size()) {
        std::fclose(file);
        output->clear();
        return ESP_FAIL;
    }
    return std::fclose(file) == 0 ? ESP_OK : ESP_FAIL;
}

// Raw zero bytes retain the existing corrupt-frame policy. Active or malformed
// Unicode escapes that cJSON would collapse must preserve their durable source.
bool SyncJournalHasUnrepresentableStrings(const std::string& payload)
{
    return payload.find('\0') == std::string::npos &&
        !wqn::protocol::JsonStringsRepresentable(payload.data(), payload.size());
}

esp_err_t ParseSyncJournalPayload(const std::string& payload, wqn::SyncJournal* journal);

esp_err_t WriteSyncJournalFileAtomic(const std::string& payload)
{
    // Classify durable sources before creating/truncating a staging file.
    // Unsupported strings and decode OOM are not permission to remove a
    // checkpoint, fall back to an older identity, or overwrite its backup.
    std::string previous_payload;
    wqn::SyncJournal previous;
    const esp_err_t read_result = ReadStorageTextFile(kSyncJournalPath, &previous_payload);
    const esp_err_t parse_result = read_result == ESP_OK
        ? ParseSyncJournalPayload(previous_payload, &previous) : read_result;
    if (parse_result == ESP_ERR_NOT_SUPPORTED || parse_result == ESP_ERR_NO_MEM) return parse_result;
    if (read_result != ESP_OK && read_result != ESP_ERR_NOT_FOUND &&
        read_result != ESP_ERR_INVALID_STATE) return ESP_FAIL;
    const bool primary_valid = parse_result == ESP_OK;
    std::string backup_payload;
    const esp_err_t backup_read = ReadStorageTextFile(kSyncJournalBackupPath, &backup_payload);
    if (backup_read == ESP_OK && SyncJournalHasUnrepresentableStrings(backup_payload)) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (backup_read != ESP_OK && backup_read != ESP_ERR_NOT_FOUND &&
        backup_read != ESP_ERR_INVALID_STATE) return ESP_FAIL;

    FILE* file = std::fopen(kSyncJournalTempPath, "wb");
    if (file == nullptr) {
        return ESP_FAIL;
    }
    const bool complete = payload.empty() ||
        std::fwrite(payload.data(), 1, payload.size(), file) == payload.size();
    const bool flushed = complete && std::fflush(file) == 0 &&
        ::fsync(fileno(file)) == 0;
    const bool closed = std::fclose(file) == 0;
    if (!complete || !flushed || !closed) {
        std::remove(kSyncJournalTempPath);
        return ESP_FAIL;
    }
    if (primary_valid) {
        if ((std::remove(kSyncJournalBackupPath) != 0 && errno != ENOENT) ||
            std::rename(kSyncJournalPath, kSyncJournalBackupPath) != 0) {
            std::remove(kSyncJournalTempPath);
            return ESP_FAIL;
        }
    } else if (std::remove(kSyncJournalPath) != 0 && errno != ENOENT) {
        std::remove(kSyncJournalTempPath);
        return ESP_FAIL;
    }
    if (std::rename(kSyncJournalTempPath, kSyncJournalPath) != 0) {
        if (primary_valid) std::rename(kSyncJournalBackupPath, kSyncJournalPath);
        return ESP_FAIL;
    }
    return ESP_OK;
}

void AddJournalContentState(cJSON* parent, const char* key,
                            const wqn::SyncJournalContentState& state)
{
    cJSON* object = cJSON_CreateObject();
    if (object == nullptr) {
        return;
    }
    cJSON_AddNumberToObject(object, "desired_revision",
                            static_cast<double>(state.desired_revision));
    cJSON_AddNumberToObject(object, "applied_revision",
                            static_cast<double>(state.applied_revision));
    cJSON_AddNumberToObject(object, "phase",
                            static_cast<double>(static_cast<uint8_t>(state.phase)));
    cJSON_AddNumberToObject(object, "retry_attempt",
                            static_cast<double>(state.retry_attempt));
    cJSON_AddNumberToObject(
        object,
        "retry_not_before_unix_seconds",
        static_cast<double>(state.retry_not_before_unix_seconds));
    cJSON_AddStringToObject(object, "desired_snapshot_id", state.desired_snapshot_id);
    cJSON_AddStringToObject(object, "active_snapshot_id", state.active_snapshot_id);
    if (!cJSON_AddItemToObject(parent, key, object)) cJSON_Delete(object);
}

void AddJournalRetryState(cJSON* parent, const char* key,
                          const wqn::SyncJournalRetryState& state)
{
    cJSON* object = cJSON_CreateObject();
    if (object == nullptr) {
        return;
    }
    cJSON_AddNumberToObject(
        object,
        "not_before_unix_seconds",
        static_cast<double>(state.not_before_unix_seconds));
    cJSON_AddNumberToObject(object, "attempt", state.attempt);
    if (!cJSON_AddItemToObject(parent, key, object)) cJSON_Delete(object);
}

void AddJournalOutboxRetryState(
    cJSON* parent,
    const char* key,
    const wqn::SyncJournalOutboxRetryState& state)
{
    cJSON* object = cJSON_CreateObject();
    if (object == nullptr) {
        return;
    }
    cJSON_AddStringToObject(object, "request_id", state.request_id);
    cJSON_AddNumberToObject(
        object,
        "not_before_unix_seconds",
        static_cast<double>(state.not_before_unix_seconds));
    cJSON_AddNumberToObject(object, "attempt", state.attempt);
    cJSON_AddNumberToObject(object, "cause", state.cause);
    if (!cJSON_AddItemToObject(parent, key, object)) cJSON_Delete(object);
}

bool ReadJournalU64(cJSON* object, const char* key, uint64_t* value)
{
    if (object == nullptr || value == nullptr) {
        return false;
    }
    cJSON* item = cJSON_GetObjectItemCaseSensitive(object, key);
    if (!cJSON_IsNumber(item) || !std::isfinite(item->valuedouble) ||
        item->valuedouble < 0 ||
        item->valuedouble > 9007199254740991.0 ||
        std::floor(item->valuedouble) != item->valuedouble) {
        return false;
    }
    *value = static_cast<uint64_t>(item->valuedouble);
    return true;
}

std::string ReadJournalString(cJSON* object, const char* key)
{
    cJSON* item = cJSON_GetObjectItemCaseSensitive(object, key);
    return cJSON_IsString(item) && item->valuestring != nullptr
        ? item->valuestring
        : std::string();
}

bool ReadJournalContentState(cJSON* parent, const char* key,
                             uint64_t schema,
                             wqn::SyncJournalContentState* state)
{
    if (parent == nullptr || state == nullptr) {
        return false;
    }
    cJSON* object = cJSON_GetObjectItemCaseSensitive(parent, key);
    if (!cJSON_IsObject(object)) {
        return false;
    }
    uint64_t desired = 0;
    uint64_t applied = 0;
    uint64_t phase = 0;
    uint64_t retry = 0;
    uint64_t retry_not_before = 0;
    const auto valid_snapshot_id = [](const std::string& value) {
        return value.empty() ||
            (value.size() == 64 && std::all_of(
                value.begin(), value.end(), [](char ch) {
                    return (ch >= '0' && ch <= '9') ||
                        (ch >= 'a' && ch <= 'f');
                }));
    };
    if (!ReadJournalU64(object, "desired_revision", &desired) ||
        !ReadJournalU64(object, "applied_revision", &applied) ||
        !ReadJournalU64(object, "phase", &phase) ||
        !ReadJournalU64(object, "retry_attempt", &retry) ||
        phase > static_cast<uint64_t>(wqn::SyncJournalPhase::kBlocked) ||
        retry > UINT8_MAX || applied > desired ||
        (schema >= 2 && !ReadJournalU64(
             object,
             "retry_not_before_unix_seconds",
             &retry_not_before))) {
        return false;
    }
    const std::string desired_snapshot = ReadJournalString(object, "desired_snapshot_id");
    const std::string active_snapshot = ReadJournalString(object, "active_snapshot_id");
    if ((schema >= 2 &&
         (!cJSON_IsString(cJSON_GetObjectItemCaseSensitive(object, "desired_snapshot_id")) ||
          !cJSON_IsString(cJSON_GetObjectItemCaseSensitive(object, "active_snapshot_id")))) ||
        !valid_snapshot_id(desired_snapshot) ||
        !valid_snapshot_id(active_snapshot)) {
        return false;
    }
    state->desired_revision = desired;
    state->applied_revision = applied;
    state->phase = static_cast<wqn::SyncJournalPhase>(phase);
    state->retry_attempt = static_cast<uint8_t>(retry);
    state->retry_not_before_unix_seconds = retry_not_before;
    std::snprintf(state->desired_snapshot_id,
                  sizeof(state->desired_snapshot_id), "%s", desired_snapshot.c_str());
    std::snprintf(state->active_snapshot_id,
                  sizeof(state->active_snapshot_id), "%s", active_snapshot.c_str());
    return true;
}

bool ReadJournalRetryState(cJSON* parent, const char* key,
                           wqn::SyncJournalRetryState* state)
{
    if (parent == nullptr || state == nullptr) {
        return false;
    }
    cJSON* object = cJSON_GetObjectItemCaseSensitive(parent, key);
    uint64_t not_before = 0;
    uint64_t attempt = 0;
    if (!cJSON_IsObject(object) ||
        !ReadJournalU64(object, "not_before_unix_seconds", &not_before) ||
        !ReadJournalU64(object, "attempt", &attempt) || attempt > UINT8_MAX) {
        return false;
    }
    state->not_before_unix_seconds = not_before;
    state->attempt = static_cast<uint8_t>(attempt);
    return true;
}

bool ReadJournalOutboxRetryState(
    cJSON* parent,
    const char* key,
    wqn::SyncJournalOutboxRetryState* state)
{
    if (parent == nullptr || state == nullptr) {
        return false;
    }
    cJSON* object = cJSON_GetObjectItemCaseSensitive(parent, key);
    uint64_t not_before = 0;
    uint64_t attempt = 0;
    uint64_t cause = 0;
    const std::string request_id = ReadJournalString(object, "request_id");
    if (!cJSON_IsObject(object) ||
        !cJSON_IsString(cJSON_GetObjectItemCaseSensitive(object, "request_id")) ||
        request_id.size() > 64 ||
        !ReadJournalU64(object, "not_before_unix_seconds", &not_before) ||
        !ReadJournalU64(object, "attempt", &attempt) ||
        !ReadJournalU64(object, "cause", &cause) || attempt > UINT8_MAX ||
        cause > 3 || (request_id.empty() &&
                      (not_before != 0 || attempt != 0 || cause != 0))) {
        return false;
    }
    std::snprintf(
        state->request_id, sizeof(state->request_id), "%s", request_id.c_str());
    state->not_before_unix_seconds = not_before;
    state->attempt = static_cast<uint8_t>(attempt);
    state->cause = static_cast<uint8_t>(cause);
    return true;
}

esp_err_t ParseSyncJournalPayload(
    const std::string& payload,
    wqn::SyncJournal* journal)
{
    if (journal == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    *journal = {};
    if (payload.empty() || payload.find('\0') != std::string::npos) {
        return ESP_ERR_INVALID_STATE;
    }
    if (SyncJournalHasUnrepresentableStrings(payload)) return ESP_ERR_NOT_SUPPORTED;
    if (!wqn::protocol::JsonNestingWithinLimit(payload.data(), payload.size())) return ESP_ERR_INVALID_STATE;
    cJSON* root = cJSON_ParseWithOpts(payload.c_str(), nullptr, true);
    if (root == nullptr) {
        return wqn::protocol::JsonSyntaxProbe(payload).Complete()
            ? ESP_ERR_NO_MEM : ESP_ERR_INVALID_STATE;
    }
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return ESP_ERR_INVALID_STATE;
    }
    uint64_t schema = 0;
    uint64_t config_revision = 0;
    uint64_t sync_cursor = 0;
    const bool valid =
        ReadJournalU64(root, "schema_version", &schema) &&
        ReadJournalU64(root, "config_revision", &config_revision) &&
        ReadJournalU64(root, "sync_cursor", &sync_cursor) &&
        (schema == 1 || schema == 2) &&
        ReadJournalContentState(root, "word_packs", schema, &journal->word_packs) &&
        ReadJournalContentState(root, "note_packs", schema, &journal->note_packs) &&
        ReadJournalContentState(root, "problem_packs", schema, &journal->problem_packs) &&
        (schema == 1 ||
         (ReadJournalRetryState(
              root, "full_sync_retry", &journal->full_sync_retry) &&
          ReadJournalOutboxRetryState(
              root, "word_outbox", &journal->word_outbox) &&
          ReadJournalOutboxRetryState(
              root, "note_outbox", &journal->note_outbox) &&
          ReadJournalOutboxRetryState(
              root, "problem_outbox", &journal->problem_outbox)));
    const std::string blocked_image_id =
        ReadJournalString(root, "protocol_blocked_image_id");
    const bool blocked_image_id_valid = blocked_image_id.size() <= 64;
    const auto* word_edition = cJSON_GetObjectItemCaseSensitive(root, "word_packs_japanese");
    const bool word_edition_valid = word_edition == nullptr || cJSON_IsBool(word_edition);
    journal->word_packs_japanese = cJSON_IsTrue(word_edition);
    cJSON_Delete(root);
    if (!valid || !blocked_image_id_valid || !word_edition_valid) {
        *journal = {};
        return ESP_ERR_INVALID_STATE;
    }
    // In-memory state always uses the newest schema so the first subsequent
    // save atomically migrates a valid v1 journal.
    journal->schema_version = 2;
    journal->config_revision = config_revision;
    journal->sync_cursor = sync_cursor;
    std::snprintf(
        journal->protocol_blocked_image_id,
        sizeof(journal->protocol_blocked_image_id),
        "%s",
        blocked_image_id.c_str());
    return ESP_OK;
}

esp_err_t RemovePrototypeProblemFile(const char* path)
{
    if (std::remove(path) == 0 || errno == ENOENT) {
        return ESP_OK;
    }
    ESP_LOGW(kTag, "remove obsolete problem file failed: path=%s errno=%d", path, errno);
    return ESP_FAIL;
}

esp_err_t CleanupPrototypeProblemStorageTransaction(void*)
{
    constexpr const char* kObsoleteFiles[] = {
        "/storage/problems.v1",
        "/storage/problems.tmp",
        "/storage/problems.bak",
    };
    constexpr const char* kObsoleteKeys[] = {
        kProblemsKey,
        kPendingReviewsKey,
    };

    esp_err_t first_error = ESP_OK;
    for (const char* path : kObsoleteFiles) {
        const esp_err_t result = RemovePrototypeProblemFile(path);
        if (first_error == ESP_OK && result != ESP_OK) {
            first_error = result;
        }
    }
    NvsHandle nvs;
    esp_err_t result = nvs_open(WQN_NVS_NAMESPACE, NVS_READWRITE, &nvs.handle);
    if (result != ESP_OK && result != ESP_ERR_NVS_NOT_FOUND) {
        if (first_error == ESP_OK) {
            first_error = result;
        }
        ESP_LOGW(kTag, "open obsolete problem NVS cleanup failed: %s",
                 esp_err_to_name(result));
        return first_error;
    }
    if (result == ESP_OK) {
        for (const char* key : kObsoleteKeys) {
            result = nvs_erase_key(nvs.handle, key);
            if (result != ESP_OK && result != ESP_ERR_NVS_NOT_FOUND) {
                if (first_error == ESP_OK) {
                    first_error = result;
                }
                ESP_LOGW(kTag, "erase obsolete problem key failed: key=%s error=%s",
                         key, esp_err_to_name(result));
            }
        }
        result = nvs_commit(nvs.handle);
        if (first_error == ESP_OK && result != ESP_OK) {
            first_error = result;
        }
    }
    return first_error;
}

}  // namespace

namespace wqn {

bool IsValidAccessToken(const std::string& token)
{
    if (token.size() != kAccessTokenLength) {
        return false;
    }
    for (const char c : token) {
        const bool hex =
            (c >= '0' && c <= '9') ||
            (c >= 'a' && c <= 'f') ||
            (c >= 'A' && c <= 'F');
        if (!hex) {
            return false;
        }
    }
    return true;
}

esp_err_t MountStorageForPendingRepairOnOwner()
{
    runtime::StorageEvidenceBootContext boot;
    auto error=runtime::ReadStorageEvidenceBootContextOnOwner(&boot);
    if (error!=ESP_OK) return error;
    if (boot.preservation_only || boot.observed_generation!=runtime::kStorageSchemaGeneration)
        return ESP_ERR_INVALID_STATE;
    runtime::StorageRecoverySnapshot snapshot;
    error=runtime::InspectStorageRecovery(&snapshot);
    if (error!=ESP_OK) return error;
    if (snapshot.repair.phase==runtime::StorageRepairPhase::kNone ||
        snapshot.repair.phase==runtime::StorageRepairPhase::kUnreadable) return ESP_ERR_INVALID_STATE;
    return InitStoragePartition();
}

esp_err_t InitStorage()
{
    // EnsureStorageSchema() has already initialized and validated default NVS.
    // Re-initialization is harmless, but no erase is allowed after the marker
    // gate because it would let business services run without generation=3.
    ESP_RETURN_ON_ERROR(nvs_flash_init(), kTag, "init validated NVS");
#if CONFIG_NVS_ENCRYPTION
    ESP_LOGI(kTag, "NVS encryption is enabled by sdkconfig");
#else
    ESP_LOGW(kTag, "NVS encryption is disabled; device credentials are stored as plaintext NVS values");
#endif
    ESP_LOGI(kTag, "NVS ready");
    ESP_RETURN_ON_ERROR(InitStoragePartition(), kTag, "init storage partition");
    ESP_RETURN_ON_ERROR(services::StartStorageService(), kTag, "start storage service");
    // Determine definite, unrecoverable CRC damage before any ordinary
    // migration or session cleanup can change the sources for export.
    if (!runtime::GetWakeContext().deep_sleep_resume) {
        uint8_t journal_hold = 0;
        const auto outbox_probe = services::ExecuteStorageTransactionNamed(
            [](void* output) -> esp_err_t {
                *static_cast<uint8_t*>(output) = runtime::ProbeRecoveryJournalBootHoldOnOwner(
                    {esp_timer_get_time() + 1500000, nullptr, nullptr});
                return ESP_OK;
            }, &journal_hold, "boot-study-outbox-probe");
        if (outbox_probe == ESP_OK && journal_hold != 0) {
            ESP_LOGW(kTag, "study outbox has no usable copy: domains=%u", static_cast<unsigned>(journal_hold));
            return ESP_ERR_INVALID_CRC;
        }
    }
    // [deck-scope] Replay an interrupted default-deck change and seed the
    // scope-generation cache BEFORE any word session can be loaded. A failure
    // here MUST abort startup into the existing storage recovery mode: the
    // marker may still be set with the deck/sessions/generation half-applied,
    // and business services must not run against that state.
    ESP_RETURN_ON_ERROR(RecoverDefaultDeckScopeChange(), kTag,
                        "recover deck scope change");
    // [wifi-redundancy] Migrate the legacy wifi_ssid/wifi_pass pair into the
    // versioned blob once, here, before any consumer can read the credential
    // store. It used to run lazily inside LoadWifiCredentialStore, which made
    // the UI task's settings snapshot perform NVS writes (§4.1). A refused write
    // is deliberately non-fatal and logged, mirroring the cleanup step below:
    // the connectivity task retries it, so a brief NVS refusal cannot drop a
    // provisioned device into provisioning mode.
    const WifiLegacyMigrationResult wifi_migration =
        MigrateLegacyWifiCredentialsIfNeeded();
    if (wifi_migration == WifiLegacyMigrationResult::kRetryLater) {
        ESP_LOGW(kTag, "legacy wifi credential migration deferred to connectivity retry");
    }
    // The removed prototype used three compressed files and two NVS blobs. Reclaim
    // those exact artifacts on StorageService so cleanup is serialized with
    // all current pack/outbox writes. It is intentionally idempotent and does
    // not touch problem-study-v1 pp_* / po_* files.
    const esp_err_t cleanup_result = services::ExecuteStorageTransactionNamed(
        CleanupPrototypeProblemStorageTransaction,
        nullptr, "cleanup-proto-problem");
    if (cleanup_result != ESP_OK) {
        ESP_LOGW(
            kTag,
            "obsolete problem storage cleanup deferred: %s",
            esp_err_to_name(cleanup_result));
    }
    return ESP_OK;
}

bool ReadStorageCapacitySnapshot(StorageCapacitySnapshot* snapshot)
{
    if (snapshot == nullptr) {
        return false;
    }
    *snapshot = {};

    const int64_t query_start_us = esp_timer_get_time();
    const esp_err_t spiffs_result = esp_spiffs_info(
        kStoragePartitionLabel,
        &snapshot->spiffs_total_bytes,
        &snapshot->spiffs_used_bytes);
    const int64_t query_end_us = esp_timer_get_time();
    snapshot->spiffs_valid = spiffs_result == ESP_OK;
    // Reuse the existing settings query, never walk SPIFFS after every write.
    // This is one observation over this interval, not the occupancy of all
    // later transactions. Failed observations must remain visible as gaps.
    ESP_LOGI(kTag,
        "STORAGE:capacity query_start_us=%lld query_end_us=%lld total_bytes=%u used_bytes=%u result=%s",
        static_cast<long long>(query_start_us),
        static_cast<long long>(query_end_us),
        static_cast<unsigned>(snapshot->spiffs_total_bytes),
        static_cast<unsigned>(snapshot->spiffs_used_bytes),
        esp_err_to_name(spiffs_result));

    nvs_stats_t stats = {};
    snapshot->nvs_valid = nvs_get_stats(nullptr, &stats) == ESP_OK;
    if (snapshot->nvs_valid) {
        snapshot->nvs_used_entries = stats.used_entries;
        snapshot->nvs_free_entries = stats.free_entries;
        snapshot->nvs_total_entries = stats.total_entries;
    }
    return snapshot->spiffs_valid || snapshot->nvs_valid;
}

// [word-session-cursor-nvs] The 52 B pause/resume cursor used to be a 52 B
// AtomicWrite on SPIFFS, measured at a 1,766 ms median (n=7 late-boot,
// doc/1005-storage-rewrite-todo.md §五之八). That write is what made answering
// cost two AtomicWrites per answer. It is now one NVS blob.
//
// Callers pass the key from their own per-mode table so storage.h keeps no
// dependency on the word protocol types.
//
// The NVS primitives run inline rather than through SaveBlobToNvs on purpose:
// the only callers are SaveSessionTransaction and SaveCursorTransaction, which
// already execute on the storage owner task. Re-queueing them would nest a
// second write inside a transaction that is already the single writer (§7.4).
//
// Compare before committing so unchanged cursors avoid a write and preserve
// the existing error and retry behavior.
esp_err_t SaveWordSessionCursorNvs(const char* key, const void* record, size_t size)
{
    if (key == nullptr || record == nullptr || size == 0) return ESP_ERR_INVALID_ARG;
    NvsHandle nvs;
    ESP_RETURN_ON_ERROR(
        nvs_open(WQN_NVS_NAMESPACE, NVS_READWRITE, &nvs.handle), kTag, "open NVS namespace");

    bool present = false;
    ESP_RETURN_ON_ERROR(
        runtime::ReadNvsTypedPresence(nvs.handle, key, NVS_TYPE_BLOB, &present),
        kTag, "check existing word session cursor type");
    size_t existing_size = 0;
    esp_err_t result = ESP_OK;
    if (present) {
        result = nvs_get_blob(nvs.handle, key, nullptr, &existing_size);
        ESP_RETURN_ON_ERROR(result, kTag, "measure existing word session cursor");
        if (existing_size != size) return ESP_ERR_INVALID_SIZE;
    }

    bool changed = !present;
    if (!changed) {
        std::vector<uint8_t> existing(size);
        ESP_RETURN_ON_ERROR(
            nvs_get_blob(nvs.handle, key, existing.data(), &existing_size), kTag,
            "read existing word session cursor");
        if (existing_size != size) return ESP_ERR_INVALID_SIZE;
        changed = std::memcmp(existing.data(), record, size) != 0;
    }

    if (changed) {
        result = nvs_set_blob(nvs.handle, key, record, size);
        if (result == ESP_OK) {
            result = nvs_commit(nvs.handle);
        }
        if (result != ESP_OK) {
            return result;
        }
    }

    return ESP_OK;
}

// [word-session-cursor-nvs] Erase the cursor for one mode. ClearSessionTransaction
// used to unlink .cur/.ctp/.cbk; once the value moved to NVS, unlinking those
// files no longer clears anything and the erased session leaves an orphan blob
// behind. It is rejected on read by the session_id check, so this is an entry
// leak (4 entries per stale cursor: chunk header + 2 data + BLOB_IDX) and not
// a correctness bug -- but an entry
// leak is exactly what §五之十's 504-entry budget cannot afford to ignore.
// NOT_FOUND is success: clearing a mode that never had a cursor is normal.
esp_err_t ClearWordSessionCursorNvs(const char* key)
{
    if (key == nullptr) return ESP_ERR_INVALID_ARG;
    NvsHandle nvs;
    esp_err_t result = nvs_open(WQN_NVS_NAMESPACE, NVS_READWRITE, &nvs.handle);
    if (result == ESP_ERR_NVS_NOT_FOUND) {
        return ESP_OK;
    }
    ESP_RETURN_ON_ERROR(result, kTag, "open NVS namespace");

    bool present = false;
    ESP_RETURN_ON_ERROR(
        runtime::ReadNvsTypedPresence(nvs.handle, key, NVS_TYPE_BLOB, &present),
        kTag, "check word cursor type before clear");
    if (!present) return ESP_OK;
    result = nvs_erase_key(nvs.handle, key);
    if (result != ESP_OK) {
        return result;
    }
    result = nvs_commit(nvs.handle);
    return result;
}

esp_err_t LoadWordSessionCursorNvs(const char* key, void* record, size_t size, bool* found)
{
    if (found == nullptr || record == nullptr || key == nullptr || size == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    *found = false;
    NvsHandle nvs;
    esp_err_t result = nvs_open(WQN_NVS_NAMESPACE, NVS_READONLY, &nvs.handle);
    if (result == ESP_ERR_NVS_NOT_FOUND) {
        // A namespace that was never written has no cursor in it either.
        return ESP_OK;
    }
    ESP_RETURN_ON_ERROR(result, kTag, "open NVS namespace");

    bool present = false;
    ESP_RETURN_ON_ERROR(
        runtime::ReadNvsTypedPresence(nvs.handle, key, NVS_TYPE_BLOB, &present),
        kTag, "check word session cursor type");
    if (!present) return ESP_OK;
    size_t stored_size = 0;
    result = nvs_get_blob(nvs.handle, key, nullptr, &stored_size);
    ESP_RETURN_ON_ERROR(result, kTag, "measure word session cursor");
    if (stored_size != size) {
        // Present unknown bytes are not absence. A stale legacy cursor cannot
        // establish the disposition of a newer/corrupt NVS value.
        ESP_LOGW(kTag, "word session cursor size %u != %u, preserving", (unsigned)stored_size,
                 (unsigned)size);
        return ESP_ERR_INVALID_SIZE;
    }
    ESP_RETURN_ON_ERROR(
        nvs_get_blob(nvs.handle, key, record, &stored_size), kTag, "read word session cursor");
    if (stored_size != size) return ESP_ERR_INVALID_SIZE;
    *found = true;
    return ESP_OK;
}

esp_err_t EnsurePackDownloadCapacity(
    size_t required_bytes,
    size_t safety_reserve_bytes)
{
    if (required_bytes == 0) {
        return ESP_OK;
    }
    runtime::SleepLease storage_lease = runtime::SleepLease::TryAcquire(
        runtime::SleepBlocker::kStorage,
        "pack-capacity-reclaim",
        __FILE__,
        __LINE__);
    if (!storage_lease) {
        return ESP_ERR_INVALID_STATE;
    }
    PackCapacityRequest request = {
        required_bytes,
        safety_reserve_bytes,
    };
    return services::ExecuteStorageTransactionNamed(
        EnsurePackDownloadCapacityTransaction,
        &request, "ensure-pack-capacity");
}

esp_err_t LoadAccessToken(std::string* token)
{
    return LoadStringFromNvs(WQN_NVS_ACCESS_TOKEN_KEY, token);
}

esp_err_t LoadAccessTokenFromStorageService(std::string* token)
{
    if (token == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    token->clear();
    auto read = runtime::SleepLease::TryAcquire(
        runtime::SleepBlocker::kStorage, "load-access-token", __FILE__, __LINE__);
    if (!read) {
        return ESP_ERR_INVALID_STATE;
    }
    return services::ExecuteForegroundStorageTransaction(
        [](void* context) -> esp_err_t {
            return LoadAccessToken(static_cast<std::string*>(context));
        },
        token, "load-access-token");
}

esp_err_t SaveAccessToken(const std::string& token)
{
    StorageWriteGuard write("save-access-token", __FILE__, __LINE__);
    if (!write) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!IsValidAccessToken(token)) {
        return ESP_ERR_INVALID_ARG;
    }

    const esp_err_t result = SaveStringToNvs(WQN_NVS_ACCESS_TOKEN_KEY, token);
    if (result != ESP_OK) {
        ESP_LOGW(kTag, "access token save failed: %s", esp_err_to_name(result));
        return result;
    }

    // Credentials are an explicit full-sync reason. Publishing it here lets
    // the scheduler run the first authenticated round immediately after
    // pairing instead of waiting for the next periodic deadline.
    services::NotifySyncCredentialsChanged();
    return result;
}

esp_err_t ClearAccessToken()
{
    StorageWriteGuard write("clear-access-token", __FILE__, __LINE__);
    if (!write) {
        return ESP_ERR_INVALID_STATE;
    }
    // If clearing the token was triggered by 401, make the scheduler enter
    // the claim path immediately rather than wait on its prior deadline.
    const esp_err_t result = ClearAccessTokenKeys();
    wqn::services::NotifySyncCredentialsChanged();
    return result;
}

std::string MaskTokenForLog(const std::string& token)
{
    if (token.size() < 12) {
        return "<invalid-token>";
    }
    return token.substr(0, 4) + "..." + token.substr(token.size() - 4);
}

esp_err_t LoadSyncJournal(SyncJournal* journal)
{
    if (journal == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    std::string payload;
    esp_err_t primary_result = ReadStorageTextFile(kSyncJournalPath, &payload);
    if (primary_result == ESP_OK) {
        primary_result = ParseSyncJournalPayload(payload, journal);
        if (primary_result == ESP_OK) {
            return ESP_OK;
        }
        if (primary_result == ESP_ERR_NOT_SUPPORTED || primary_result == ESP_ERR_NO_MEM) {
            ESP_LOGW(kTag, "primary sync journal requires preservation: %s", esp_err_to_name(primary_result));
            return primary_result;
        }
        ESP_LOGW(kTag, "primary sync journal invalid; trying backup");
    } else if (primary_result != ESP_ERR_NOT_FOUND) {
        ESP_LOGW(kTag, "primary sync journal unreadable; trying backup");
    }

    payload.clear();
    esp_err_t backup_result = ReadStorageTextFile(kSyncJournalBackupPath, &payload);
    if (backup_result == ESP_OK) {
        backup_result = ParseSyncJournalPayload(payload, journal);
        if (backup_result == ESP_OK) {
            ESP_LOGW(kTag, "recovered sync journal from backup");
            return ESP_OK;
        }
    }
    *journal = {};
    if (primary_result == ESP_ERR_NOT_FOUND &&
        backup_result == ESP_ERR_NOT_FOUND) {
        return ESP_OK;
    }
    return backup_result != ESP_ERR_NOT_FOUND
        ? backup_result
        : primary_result;
}

namespace {
// StorageService owns these bytes. Never seed them from RAM intent or a
// fallback backup: the first save after boot must repair/create the primary.
std::string g_sync_journal_durable_payload;
bool g_sync_journal_durable_payload_valid = false;

uint32_t SyncJournalPayloadHash(const std::string& payload)
{
    // Diagnostic fingerprint only; equality below compares every byte.
    uint32_t hash = 2166136261u;
    for (const unsigned char byte : payload) hash = (hash ^ byte) * 16777619u;
    return hash;
}

// [storage-single-writer] File-local on purpose: the only supported entry point
// is SaveSyncJournalThroughStorageService below, so no other task can
// reintroduce a raw SPIFFS commit outside StorageService. No StorageWriteGuard
// here on purpose -- the caller's lease already spans the queue wait and this
// body runs after it was granted, so the commit cannot be refused by a quiesce
// that started in between. Control state and content intent share this commit.
esp_err_t SaveSyncJournalRaw(const SyncJournal& journal, const char* reason)
{
    const int64_t started_us = esp_timer_get_time();
    if (journal.schema_version != 2) {
        return ESP_ERR_INVALID_ARG;
    }
    const auto terminated = [](const auto& value) {
        return std::memchr(value, '\0', sizeof(value)) != nullptr;
    };
    const auto valid_strings = [&](const SyncJournalContentState& state) {
        return terminated(state.desired_snapshot_id) && terminated(state.active_snapshot_id);
    };
    if (!valid_strings(journal.word_packs) || !valid_strings(journal.note_packs) ||
        !valid_strings(journal.problem_packs) || !terminated(journal.word_outbox.request_id) ||
        !terminated(journal.note_outbox.request_id) || !terminated(journal.problem_outbox.request_id) ||
        !terminated(journal.protocol_blocked_image_id)) return ESP_ERR_INVALID_ARG;
    cJSON* root = cJSON_CreateObject();
    if (root == nullptr) {
        return ESP_ERR_NO_MEM;
    }
    cJSON_AddNumberToObject(root, "schema_version", journal.schema_version);
    cJSON_AddNumberToObject(root, "config_revision",
                            static_cast<double>(journal.config_revision));
    cJSON_AddNumberToObject(root, "sync_cursor",
                            static_cast<double>(journal.sync_cursor));
    AddJournalRetryState(root, "full_sync_retry", journal.full_sync_retry);
    AddJournalContentState(root, "word_packs", journal.word_packs);
    const bool edition_added = !journal.word_packs_japanese ||
        cJSON_AddTrueToObject(root, "word_packs_japanese") != nullptr;
    AddJournalContentState(root, "note_packs", journal.note_packs);
    AddJournalContentState(root, "problem_packs", journal.problem_packs);
    AddJournalOutboxRetryState(root, "word_outbox", journal.word_outbox);
    AddJournalOutboxRetryState(root, "note_outbox", journal.note_outbox);
    AddJournalOutboxRetryState(root, "problem_outbox", journal.problem_outbox);
    const bool blocked_added = cJSON_AddStringToObject(
        root,
        "protocol_blocked_image_id",
        journal.protocol_blocked_image_id) != nullptr;
    std::string payload;
    const esp_err_t render_result = JsonToString(root, &payload);
    cJSON_Delete(root);
    if (render_result != ESP_OK || !blocked_added || !edition_added) {
        return render_result != ESP_OK ? render_result : ESP_ERR_NO_MEM;
    }
    SyncJournal validated;
    if (payload.size() > kSyncJournalMaxBytes ||
        ParseSyncJournalPayload(payload, &validated) != ESP_OK) {
        return ESP_ERR_INVALID_STATE;
    }
    // cJSON's floating-point renderer may round very large integral values.
    // A readable but different checkpoint is not a successful commit either.
    const auto same_content_numbers = [](const auto& a, const auto& b) {
        return a.desired_revision == b.desired_revision &&
            a.applied_revision == b.applied_revision &&
            a.retry_not_before_unix_seconds == b.retry_not_before_unix_seconds;
    };
    if (validated.config_revision != journal.config_revision ||
        validated.sync_cursor != journal.sync_cursor ||
        validated.word_packs_japanese != journal.word_packs_japanese ||
        validated.full_sync_retry.not_before_unix_seconds != journal.full_sync_retry.not_before_unix_seconds ||
        !same_content_numbers(validated.word_packs, journal.word_packs) ||
        !same_content_numbers(validated.note_packs, journal.note_packs) ||
        !same_content_numbers(validated.problem_packs, journal.problem_packs) ||
        validated.word_outbox.not_before_unix_seconds != journal.word_outbox.not_before_unix_seconds ||
        validated.note_outbox.not_before_unix_seconds != journal.note_outbox.not_before_unix_seconds ||
        validated.problem_outbox.not_before_unix_seconds != journal.problem_outbox.not_before_unix_seconds) {
        return ESP_ERR_INVALID_STATE;
    }
    const bool skipped = g_sync_journal_durable_payload_valid &&
        payload == g_sync_journal_durable_payload;
    const esp_err_t result = skipped ? ESP_OK : WriteSyncJournalFileAtomic(payload);
    if (result == ESP_OK) {
        g_sync_journal_durable_payload = payload;
        g_sync_journal_durable_payload_valid = true;
    } else {
        // A failed rename/restore can still alter primary/backup visibility.
        g_sync_journal_durable_payload_valid = false;
    }
    ESP_LOGI(kTag,
        "sync journal save: reason=%s outcome=%s bytes=%u payload_hash=%08lx total_us=%lld result=%s",
        reason == nullptr ? "unspecified" : reason,
        result != ESP_OK ? "failed" : skipped ? "skipped" : "written",
        static_cast<unsigned>(payload.size()),
        static_cast<unsigned long>(SyncJournalPayloadHash(payload)),
        esp_timer_get_time() - started_us, esp_err_to_name(result));
    return result;
}

struct SyncJournalSaveContext {
    const SyncJournal* journal;
    const char* reason;
};

esp_err_t SaveSyncJournalTransaction(void* opaque)
{
    const auto& context = *static_cast<const SyncJournalSaveContext*>(opaque);
    return SaveSyncJournalRaw(*context.journal, context.reason);
}
}  // namespace

esp_err_t SaveSyncJournalThroughStorageService(const SyncJournal& journal, const char* reason)
{
    // [storage-single-writer] The kStorage lease is taken HERE, on the caller,
    // so it spans the queue wait. A lease acquired only inside the transaction
    // would leave this write invisible to sleep admission while it sits queued:
    // TryBeginSleepQuiesce could then start and the transaction's own guard
    // would be refused by the very quiesce this write should have blocked.
    // The caller blocks on the completion semaphore for the whole transaction
    // (background = portMAX_DELAY, no abandon branch), so this one lease covers
    // the queue wait AND the rename sequence.
    StorageWriteGuard write("save-sync-journal", __FILE__, __LINE__);
    if (!write) {
        return ESP_ERR_INVALID_STATE;
    }
    // Background queue with an unbounded wait: no journal writer owns a UI
    // thread, and a foreground budget could abandon the command while it is
    // still queued and report a marker as failed that will in fact be written.
    SyncJournalSaveContext context{&journal, reason};
    return services::ExecuteStorageTransactionNamed(
        SaveSyncJournalTransaction,
        &context,
        "save-sync-journal");
}

esp_err_t LoadAutoSyncIntervalMinutes(uint32_t* minutes)
{
    if (minutes == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }

    uint64_t raw = 0;
    bool found = false;
    ESP_RETURN_ON_ERROR(LoadU64FromNvs(kAutoSyncIntervalMinKey, &raw, &found), kTag, "load auto sync interval");
    const uint32_t value = found ? static_cast<uint32_t>(raw) : 0;
    *minutes = IsValidAutoSyncInterval(value) ? value : 0;
    return ESP_OK;
}

esp_err_t LoadNightSleepSettings(NightSleepSettings* settings)
{
    if (settings == nullptr) return ESP_ERR_INVALID_ARG;
    *settings = {};
    uint64_t raw = 0;
    bool found = false;
    const esp_err_t result = LoadU64FromNvs(kNightSleepKey, &raw, &found);
    if (result == ESP_OK && found) *settings = DecodeNightSleepSettings(raw);
    return result;
}

esp_err_t SaveNightSleepSettingsForeground(NightSleepSettings settings)
{
    if (!IsValidNightSleepSettings(settings)) return ESP_ERR_INVALID_ARG;
    StorageWriteGuard write("save-night-sleep", __FILE__, __LINE__);
    if (!write) return ESP_ERR_INVALID_STATE;
    U64WriteContext context = {kNightSleepKey, EncodeNightSleepSettings(settings)};
    return services::ExecuteForegroundStorageTransaction(
        SaveU64Transaction, &context, "save-night-sleep");
}

esp_err_t SaveAutoSyncIntervalMinutesForeground(uint32_t minutes)
{
    StorageWriteGuard write("save-sync-interval", __FILE__, __LINE__);
    if (!write) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!IsValidAutoSyncInterval(minutes)) {
        return ESP_ERR_INVALID_ARG;
    }
    U64WriteContext context = {kAutoSyncIntervalMinKey, minutes};
    return services::ExecuteForegroundStorageTransaction(
        SaveU64Transaction, &context, "save-sync-interval");
}

esp_err_t LoadBootFullSyncAttemptUnixSeconds(int64_t* seconds)
{
    if (seconds == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    uint64_t raw = 0;
    bool found = false;
    ESP_RETURN_ON_ERROR(
        LoadU64FromNvs(kBootFullSyncAttemptKey, &raw, &found), kTag,
        "load boot full-sync attempt");
    if (!found || raw > static_cast<uint64_t>(INT64_MAX)) {
        *seconds = 0;
        return ESP_OK;
    }
    *seconds = static_cast<int64_t>(raw);
    return ESP_OK;
}

esp_err_t SaveBootFullSyncAttemptUnixSeconds(int64_t seconds)
{
    if (seconds < 0) {
        return ESP_ERR_INVALID_ARG;
    }
    StorageWriteGuard write("save-boot-sync-attempt", __FILE__, __LINE__);
    if (!write) {
        return ESP_ERR_INVALID_STATE;
    }
    return SaveU64ToNvs(
        kBootFullSyncAttemptKey, static_cast<uint64_t>(seconds));
}

esp_err_t LoadImageRenderMode(ImageRenderMode* mode)
{
    if (mode == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    uint64_t raw = 0;
    bool found = false;
    ESP_RETURN_ON_ERROR(
        LoadU64FromNvs(kImageRenderModeKey, &raw, &found), kTag,
        "load image render mode");
    // GRAY16 is the product default. Unknown future values degrade to the
    // same safe full-refresh path rather than silently selecting BW1.
    *mode = found && raw == static_cast<uint64_t>(ImageRenderMode::kBlackWhite)
        ? ImageRenderMode::kBlackWhite
        : ImageRenderMode::kGray16;
    return ESP_OK;
}

esp_err_t SaveImageRenderModeForeground(ImageRenderMode mode)
{
    if (mode != ImageRenderMode::kBlackWhite && mode != ImageRenderMode::kGray16) {
        return ESP_ERR_INVALID_ARG;
    }
    StorageWriteGuard write("save-image-render", __FILE__, __LINE__);
    if (!write) {
        return ESP_ERR_INVALID_STATE;
    }
    U64WriteContext context = {
        kImageRenderModeKey, static_cast<uint64_t>(mode)};
    return services::ExecuteForegroundStorageTransaction(
        SaveU64Transaction, &context, "save-image-render");
}

std::string ImageRenderModeLabel(ImageRenderMode mode)
{
    return mode == ImageRenderMode::kBlackWhite ? "黑白" : "16阶灰度";
}

esp_err_t LoadAiAutoFollow(bool* follow)
{
    if (follow == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    uint64_t raw = 0;
    bool found = false;
    ESP_RETURN_ON_ERROR(
        LoadU64FromNvs(kAiAutoFollowKey, &raw, &found), kTag,
        "load ai auto follow");
    // Absent key = on (the product default); any nonzero stored value = on.
    *follow = !found || raw != 0;
    return ESP_OK;
}

esp_err_t SaveAiAutoFollowForeground(bool follow)
{
    StorageWriteGuard write("save-ai-follow", __FILE__, __LINE__);
    if (!write) {
        return ESP_ERR_INVALID_STATE;
    }
    U64WriteContext context = {kAiAutoFollowKey, follow ? 1U : 0U};
    return services::ExecuteForegroundStorageTransaction(
        SaveU64Transaction, &context, "save-ai-follow");
}

esp_err_t LoadAgentDetailLevel(uint8_t* level)
{
    if (level == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    uint64_t raw = 0;
    bool found = false;
    ESP_RETURN_ON_ERROR(
        LoadU64FromNvs(kAgentDetailLevelKey, &raw, &found), kTag,
        "load agent detail level");
    // An unknown future value degrades to the full tier (kOpenCodeDetailDefault
    // in opencode_model.h) rather than to a tier the user never chose.
    *level = found && raw <= 2 ? static_cast<uint8_t>(raw) : 2;
    return ESP_OK;
}

esp_err_t SaveAgentDetailLevelForeground(uint8_t level)
{
    if (level > 2) {
        return ESP_ERR_INVALID_ARG;
    }
    StorageWriteGuard write("save-agent-detail", __FILE__, __LINE__);
    if (!write) {
        return ESP_ERR_INVALID_STATE;
    }
    U64WriteContext context = {kAgentDetailLevelKey, static_cast<uint64_t>(level)};
    return services::ExecuteForegroundStorageTransaction(
        SaveU64Transaction, &context, "save-agent-detail");
}

esp_err_t LoadWordSequentialCursor(uint32_t* cursor)
{
    if (cursor == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    *cursor = 0;
    uint64_t stored = 0;
    bool found = false;
    // A missing key is an unset cursor (start of the library), not an error.
    ESP_RETURN_ON_ERROR(
        LoadU64FromNvs(kWordSequentialCursorKey, &stored, &found),
        kTag,
        "load word sequential cursor");
    if (found && stored <= UINT32_MAX) {
        *cursor = static_cast<uint32_t>(stored);
    }
    return ESP_OK;
}

esp_err_t SaveWordSequentialCursor(uint32_t cursor)
{
    // [storage-single-writer] This used to be a raw inline
    // nvs_set_u64 + nvs_commit on the CALLER's task, bypassing StorageService
    // entirely -- and most callers run on the UI task. Foreground, for the same
    // reason SaveWordSessionCursor is: this is a tiny write that must not queue
    // behind a multi-MB pack sync.
    //
    // Owner string names the SEQUENTIAL walk position to keep it distinguishable
    // from word_study_store.cpp's "word-session-cursor", which is the per-session
    // cursor record. HIL confused the two, so the log names now say which is
    // which.
    StorageWriteGuard write("word-sequential-cursor", __FILE__, __LINE__);
    if (!write) {
        return ESP_ERR_INVALID_STATE;
    }
    U64WriteContext context = {kWordSequentialCursorKey, cursor};
    const auto save = [](void* opaque) -> esp_err_t {
        if (!IsWordDeckScopeReady()) return ESP_ERR_INVALID_STATE;
        return SaveU64Transaction(opaque);
    };
    return services::ExecuteForegroundStorageTransaction(
        save, &context, "word-sequential-cursor");
}

namespace {

// [deck-scope] Recoverable default-deck change (c5). NVS keys:
//  - kDeckScopeMarkerKey: "<target_gen>|<deck_id>" while a change is in
//    flight (deck_id empty = all decks). Present marker = the session clears
//    and/or the deck+generation save may not have completed.
//  - kDeckScopeGenKey: committed scope generation (u64 slot, u32 values).
// The RAM cache lets session save/load stamp & validate without a storage
// transaction (word_study_store reads it via GetDeckScopeGeneration).
#if CONFIG_WQN_WORD_LANGUAGE_JAPANESE
constexpr const char* kDeckScopeMarkerKey = "word_j_deck_chg";
constexpr const char* kDeckScopeGenKey = "word_j_deck_gen";
#else
constexpr const char* kDeckScopeMarkerKey = "word_deck_chg";
constexpr const char* kDeckScopeGenKey = "word_deck_gen";
#endif
std::atomic<uint32_t> g_deck_scope_generation{0};
std::atomic<bool> g_deck_scope_ready{false};
bool g_deck_scope_tail_active = false;  // Storage owner only; never read off-owner.

struct DeckScopeTailGuard {
    bool previous = g_deck_scope_tail_active;
    DeckScopeTailGuard() { g_deck_scope_tail_active = true; }
    ~DeckScopeTailGuard() { g_deck_scope_tail_active = previous; }
};

struct DeckScopeRecoveryContext {
    bool hold_unready = false;
    bool replayed = false;
    std::array<char, 37> deck{};
    size_t deck_size = 0;
};

bool IsDeckScopeId(const char* value, size_t size)
{
    if (size == 0) return true;  // All decks.
    if (value == nullptr || size != 36) return false;
    for (size_t i = 0; i < size; ++i) {
        const char c = value[i];
        const bool separator = i == 8 || i == 13 || i == 18 || i == 23;
        const bool hyphen = separator && c == '-';
        const bool hex = !separator && ((c >= '0' && c <= '9') ||
            (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'));
        if (!hyphen && !hex) return false;
    }
    return true;
}

struct DeckScopeText {
    // 10 decimal u32 digits + separator + 36 UUID characters + NUL.
    std::array<char, 48> bytes{};
    size_t size = 0;
    bool found = false;
};

// Storage owner only. Keep present-empty, malformed and missing distinguishable;
// never allocate from an untrusted NVS length or accept only its C-string prefix.
esp_err_t LoadDeckScopeTextLocked(const char* key, DeckScopeText* value)
{
    *value = {};
    NvsHandle nvs;
    esp_err_t result = nvs_open(WQN_NVS_NAMESPACE, NVS_READONLY, &nvs.handle);
    if (result == ESP_ERR_NVS_NOT_FOUND) return ESP_OK;
    ESP_RETURN_ON_ERROR(result, kTag, "deck scope: open metadata");
    bool present = false;
    ESP_RETURN_ON_ERROR(
        wqn::runtime::ReadNvsTypedPresence(nvs.handle, key, NVS_TYPE_STR, &present),
        kTag, "deck scope: check metadata type");
    if (!present) return ESP_OK;
    size_t measured = 0;
    result = nvs_get_str(nvs.handle, key, nullptr, &measured);
    ESP_RETURN_ON_ERROR(result, kTag, "deck scope: measure metadata");
    value->found = true;
    if (measured == 0 || measured > value->bytes.size()) return ESP_ERR_INVALID_SIZE;
    std::array<char, 48> raw{};  // NVS output stays on the owner's internal stack.
    size_t actual = measured;
    ESP_RETURN_ON_ERROR(nvs_get_str(nvs.handle, key, raw.data(), &actual),
                        kTag, "deck scope: read metadata");
    if (actual != measured || raw[measured - 1] != '\0' ||
        std::memchr(raw.data(), '\0', measured - 1) != nullptr) return ESP_ERR_INVALID_SIZE;
    value->bytes = raw;
    value->size = measured - 1;
    return ESP_OK;
}

// Replays the tail of the change protocol. Idempotent: session-file removal
// tolerates ENOENT, NVS writes overwrite. STORAGE TASK ONLY (the direct
// ClearPersistedWordSession calls rely on the service-task passthrough).
esp_err_t ApplyDeckScopeChangeLocked(uint32_t target_generation, const std::string& deck_id)
{
    DeckScopeTailGuard cleanup;
    // [word-modes-v2] Every resumable word session mode must be dropped here:
    // a session pinned to the old deck scope can never be resumed, and leaving
    // the file behind only confuses boot recovery.
    ESP_RETURN_ON_ERROR(
        ClearPersistedWordSession(protocol::word_study_v1::Mode::kSequential),
        kTag, "deck change: clear sequential session");
    ESP_RETURN_ON_ERROR(
        ClearPersistedWordSession(protocol::word_study_v1::Mode::kReview),
        kTag, "deck change: clear review session");
    ESP_RETURN_ON_ERROR(
        ClearPersistedWordSession(protocol::word_study_v1::Mode::kShuffle),
        kTag, "deck change: clear shuffle session");
    ESP_RETURN_ON_ERROR(
        ClearPersistedWordSession(protocol::word_study_v1::Mode::kMistakes),
        kTag, "deck change: clear mistakes session");
    if (deck_id.empty()) {
        ESP_RETURN_ON_ERROR(ClearNvsKeyRaw(kDefaultWordDeckKey), kTag,
                            "deck change: clear deck key");
    } else {
        ESP_RETURN_ON_ERROR(SaveStringToNvsRaw(kDefaultWordDeckKey, deck_id),
                            kTag, "deck change: save deck key");
    }
    ESP_RETURN_ON_ERROR(SaveU64ToNvsRaw(kDeckScopeGenKey, target_generation),
                        kTag, "deck change: save scope generation");
    // [deck-scope] The library walk's cursor indexes the scoped library, so a
    // default-deck change must reset it too. Use the SAME raw NVS helper the
    // foreground SaveWordSequentialCursor writes through (kWordSequentialCursorKey
    // is a u64 slot), inside this one StorageService transaction -- opening a
    // second foreground transaction here would break the marker protocol's
    // "one recoverable tail" property. Placed before the marker clear so a
    // failure at any step leaves the marker present: boot recovery replays this
    // whole idempotent tail, including the cursor reset, covering the window
    // where the cursor write failed. Matches WordSessionScopeResetTransaction.
    ESP_RETURN_ON_ERROR(
        SaveU64ToNvsRaw(kWordSequentialCursorKey, 0), kTag,
        "deck change: clear sequential cursor");
    ESP_RETURN_ON_ERROR(ClearNvsKeyRaw(kDeckScopeMarkerKey), kTag,
                        "deck change: clear marker");
    g_deck_scope_generation.store(target_generation, std::memory_order_release);
    return ESP_OK;
}

struct DeckScopeChangeContext {
    const std::string* deck_id;
};

esp_err_t RecoverDeckScopeTransaction(void* opaque)
{
    g_deck_scope_ready.store(false, std::memory_order_release);
    auto* recovery = static_cast<DeckScopeRecoveryContext*>(opaque);
    // Unknown/future scope bytes must survive for maintenance, not be narrowed
    // into a known generation. Publish the cache only after evidence is valid.
    uint64_t committed = 0;
    bool found = false;
    ESP_RETURN_ON_ERROR(LoadU64FromNvs(kDeckScopeGenKey, &committed, &found),
                        kTag, "deck recover: load generation");
    if (found && committed > UINT32_MAX) {
        ESP_LOGW(kTag, "deck recover: unsupported committed generation preserved");
        return ESP_ERR_INVALID_STATE;
    }
    const uint32_t committed_generation = found ? static_cast<uint32_t>(committed) : 0;
    DeckScopeText marker;
    ESP_RETURN_ON_ERROR(LoadDeckScopeTextLocked(kDeckScopeMarkerKey, &marker),
                        kTag, "deck recover: load marker");
    DeckScopeText saved_deck;
    ESP_RETURN_ON_ERROR(LoadDeckScopeTextLocked(kDefaultWordDeckKey, &saved_deck),
                        kTag, "deck recover: load committed deck");
    if (!IsDeckScopeId(saved_deck.bytes.data(), saved_deck.size)) return ESP_ERR_INVALID_STATE;
    if (!marker.found) {
        g_deck_scope_generation.store(committed_generation, std::memory_order_release);
        if (recovery == nullptr || !recovery->hold_unready)
            g_deck_scope_ready.store(true, std::memory_order_release);
        return ESP_OK;  // no interrupted change
    }
    size_t split = 0;
    while (split < marker.size && marker.bytes[split] != '|') ++split;
    uint32_t target_generation = 0;
    bool parsed_ok = split > 0 && split <= 10 && split < marker.size;
    for (size_t i = 0; parsed_ok && i < split; ++i) {
        const char c = marker.bytes[i];
        if (c < '0' || c > '9' ||
            target_generation > (UINT32_MAX - static_cast<uint32_t>(c - '0')) / 10) {
            parsed_ok = false;
        } else {
            target_generation = target_generation * 10 + static_cast<uint32_t>(c - '0');
        }
    }
    const size_t deck_size = split < marker.size ? marker.size - split - 1 : 0;
    const char* deck = marker.bytes.data() + std::min(split + 1, marker.size);
    uint32_t successor = committed_generation + 1;
    if (successor == 0) successor = 1;
    const bool deck_ok = IsDeckScopeId(deck, deck_size);
    const bool generation_ok = parsed_ok && target_generation != 0 &&
        (target_generation == committed_generation || target_generation == successor);
    if (!deck_ok || !generation_ok) {
        ESP_LOGW(kTag, "deck recover: malformed marker preserved");
        return ESP_ERR_INVALID_STATE;  // Preserve unknown marker bytes.
    }
    if (target_generation == committed_generation) {
        // The tail saves the deck BEFORE the generation. A same-generation
        // marker with a different deck cannot come from a legal interrupted tail.
        if (!IsDeckScopeId(saved_deck.bytes.data(), saved_deck.size) ||
            saved_deck.size != deck_size ||
            std::memcmp(saved_deck.bytes.data(), deck, deck_size) != 0) {
            ESP_LOGW(kTag, "deck recover: conflicting committed deck preserved");
            return ESP_ERR_INVALID_STATE;
        }
    }
    const std::string deck_id(deck, deck_size);
    ESP_LOGW(kTag,
             "deck recover: replaying interrupted change: gen=%u deck=%s",
             static_cast<unsigned>(target_generation),
             deck_id.empty() ? "all" : deck_id.c_str());
    const esp_err_t result = ApplyDeckScopeChangeLocked(target_generation, deck_id);
    if (result != ESP_OK) return result;
    if (recovery != nullptr) {
        recovery->replayed = true;
        recovery->deck_size = deck_size;
        std::memcpy(recovery->deck.data(), deck, deck_size);
    }
    if (recovery == nullptr || !recovery->hold_unready)
        g_deck_scope_ready.store(true, std::memory_order_release);
    return ESP_OK;
}

esp_err_t DeckScopeChangeTransaction(void* opaque)
{
    auto* context = static_cast<DeckScopeChangeContext*>(opaque);
    if (context == nullptr || context->deck_id == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    // Never overwrite an unresolved marker. Finish its validated tail first,
    // keeping business work fenced through a possible second, new switch.
    g_deck_scope_ready.store(false, std::memory_order_release);
    DeckScopeRecoveryContext recovery;
    recovery.hold_unready = true;
    ESP_RETURN_ON_ERROR(RecoverDeckScopeTransaction(&recovery), kTag, "deck change: recover prior tail");
    if (recovery.replayed && recovery.deck_size == context->deck_id->size() &&
        std::memcmp(recovery.deck.data(), context->deck_id->data(), recovery.deck_size) == 0) {
        g_deck_scope_ready.store(true, std::memory_order_release);
        return ESP_OK;  // This retry has completed its original durable intent.
    }
    const uint32_t committed_generation =
        g_deck_scope_generation.load(std::memory_order_acquire);
    uint32_t target_generation = committed_generation + 1;
    if (target_generation == 0) {
        // uint32 wrap: 0 is the "never initialized" sentinel, skip it.
        target_generation = 1;
    }
    // Step 1: marker first. If power dies anywhere past this commit, boot
    // recovery replays the tail from the marker.
    ESP_RETURN_ON_ERROR(
        SaveStringToNvsRaw(
            kDeckScopeMarkerKey,
            std::to_string(target_generation) + "|" + *context->deck_id),
        kTag, "deck change: write marker");
    const esp_err_t result = ApplyDeckScopeChangeLocked(target_generation, *context->deck_id);
    if (result == ESP_OK) g_deck_scope_ready.store(true, std::memory_order_release);
    return result;
}

}  // namespace

esp_err_t ChangeDefaultWordDeckForeground(const std::string& deck_id)
{
    StorageWriteGuard write("word-deck-change", __FILE__, __LINE__);
    if (!write) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!IsDeckScopeId(deck_id.data(), deck_id.size())) {
        return ESP_ERR_INVALID_ARG;
    }
    DeckScopeChangeContext context{&deck_id};
    return services::ExecuteForegroundStorageTransaction(
        DeckScopeChangeTransaction, &context, "word-deck-change");
}

// [word-scope-reset] Drops every word session after a scope switch that does
// NOT change the default deck (the [词] row on the note page, and leaving a
// scoped word screen). Same shape as DeckScopeChangeTransaction above and the
// same reason it needs no marker: the scope generation is committed FIRST, which
// makes every existing session file inert immediately (the load side rejects a
// snapshot whose stamped generation differs), so the four removals degrade into
// idempotent garbage collection. A power cut at any point therefore leaves
// either the old sessions intact or the new generation with orphan files that a
// later reset removes -- never a half-wiped scope that boot would resume.
//
// kDefaultWordDeckKey is deliberately untouched: this path scopes the word page,
// it does not change what "default deck" means.

esp_err_t WordSessionScopeResetTransaction(void*)
{
    if (!IsWordDeckScopeReady()) return ESP_ERR_INVALID_STATE;
    const uint32_t committed = g_deck_scope_generation.load(std::memory_order_acquire);
    uint32_t target_generation = committed + 1;
    if (target_generation == 0) {
        target_generation = 1;  // uint32 wrap: 0 is "never initialized"
    }
    // Step 1: the linearization point. Everything below is cleanup.
    ESP_RETURN_ON_ERROR(
        SaveU64ToNvsRaw(kDeckScopeGenKey, target_generation),
        kTag, "word scope reset: commit generation");
    g_deck_scope_generation.store(target_generation, std::memory_order_release);

    // Step 2: remove the four session files. STORAGE TASK ONLY -- the direct
    // ClearPersistedWordSession calls rely on the service-task passthrough,
    // exactly as ApplyDeckScopeChangeLocked does above.
    const wqn::protocol::word_study_v1::Mode modes[] = {
        wqn::protocol::word_study_v1::Mode::kSequential,
        wqn::protocol::word_study_v1::Mode::kReview,
        wqn::protocol::word_study_v1::Mode::kShuffle,
        wqn::protocol::word_study_v1::Mode::kMistakes,
    };
    for (const auto mode : modes) {
        ESP_RETURN_ON_ERROR(
            ClearPersistedWordSession(mode),
            kTag, "word scope reset: clear session");
    }

    // Step 3: the library walk's cursor indexes the scoped library, so a scope
    // switch invalidates it.
    ESP_RETURN_ON_ERROR(
        SaveWordSequentialCursor(0), kTag, "word scope reset: clear cursor");
    return ESP_OK;
}

esp_err_t RecoverDefaultDeckScopeChange()
{
    return services::ExecuteStorageTransactionNamed(
        RecoverDeckScopeTransaction, nullptr, "word-deck-recover");
}

esp_err_t ResetWordSessionScope()
{
    // One foreground transaction, matching ChangeDefaultWordDeckForeground: this
    // is a small write that must not queue behind a multi-MB pack sync. Callers
    // run on the UI task and block for its duration (C6b moves that off the UI
    // task); the win over the previous four separate transactions is that they
    // are now one write, generation-first, so an in-flight observation commit is
    // rejected instead of silently re-materializing a wiped session.
    StorageWriteGuard write("word-scope-reset", __FILE__, __LINE__);
    if (!write) {
        return ESP_ERR_INVALID_STATE;
    }
    return services::ExecuteForegroundStorageTransaction(
        WordSessionScopeResetTransaction, nullptr, "word-scope-reset");
}

uint32_t GetDeckScopeGeneration()
{
    return g_deck_scope_generation.load(std::memory_order_acquire);
}

bool IsWordDeckScopeReady()
{
    return g_deck_scope_ready.load(std::memory_order_acquire);
}

bool IsDeckScopeCleanupOnStorageOwner()
{
    return services::IsStorageServiceTask() && g_deck_scope_tail_active;
}

esp_err_t LoadDefaultWordDeckId(std::string* deck_id)
{
    if (deck_id == nullptr) return ESP_ERR_INVALID_ARG;
    deck_id->clear();
    const auto load = [](void* opaque) -> esp_err_t {
        if (!IsWordDeckScopeReady()) return ESP_ERR_INVALID_STATE;
        auto* out = static_cast<std::string*>(opaque);
        DeckScopeText deck;
        esp_err_t result = LoadDeckScopeTextLocked(kDefaultWordDeckKey, &deck);
        if (result == ESP_OK && !IsDeckScopeId(deck.bytes.data(), deck.size)) result = ESP_ERR_INVALID_STATE;
        if (result != ESP_OK) {
            g_deck_scope_ready.store(false, std::memory_order_release);
            return result;
        }
        out->assign(deck.bytes.data(), deck.size);
        return ESP_OK;
    };
    return services::ExecuteStorageTransactionNamed(load, deck_id, "load-default-word-deck");
}

esp_err_t InspectWordRecoveryNvsOnStorageOwner(WordRecoveryNvsSnapshot* snapshot)
{
    if (snapshot == nullptr) return ESP_ERR_INVALID_ARG;
    *snapshot = {};
    if (!services::IsStorageServiceTask()) {
        snapshot->error = ESP_ERR_INVALID_STATE;
        return snapshot->error;
    }
    snapshot->cached_scope_generation_before = GetDeckScopeGeneration();
    NvsHandle nvs;
    esp_err_t result = nvs_open(WQN_NVS_NAMESPACE, NVS_READONLY, &nvs.handle);
    snapshot->namespace_error = result;
    if (result == ESP_ERR_NVS_NOT_FOUND) {
        snapshot->namespace_error = snapshot->scope_error = snapshot->pending_marker_error = ESP_OK;
        for (auto& cursor : snapshot->cursors) cursor.error = ESP_OK;
        result = ESP_OK;
    } else if (result == ESP_OK) {
        snapshot->namespace_found = true;
        // Flash-backed NVS writes into internal-stack scratch only, even when
        // the caller's POD output lives in PSRAM.
        uint64_t scope = 0;
        snapshot->scope_error = runtime::ReadNvsTypedPresence(
            nvs.handle, kDeckScopeGenKey, NVS_TYPE_U64, &snapshot->scope_found);
        if (snapshot->scope_error == ESP_OK && snapshot->scope_found) {
            snapshot->scope_error = nvs_get_u64(nvs.handle, kDeckScopeGenKey, &scope);
            if (snapshot->scope_error == ESP_OK)
                snapshot->committed_scope_generation = scope;  // Preserve all 64 bits.
        }
        if (snapshot->scope_error != ESP_OK) result = snapshot->scope_error;
        size_t pending_size = 0;
        snapshot->pending_marker_error = runtime::ReadNvsTypedPresence(
            nvs.handle, kDeckScopeMarkerKey, NVS_TYPE_STR, &snapshot->pending_marker_found);
        if (snapshot->pending_marker_error == ESP_OK && snapshot->pending_marker_found) {
            snapshot->pending_marker_error = nvs_get_str(nvs.handle, kDeckScopeMarkerKey, nullptr, &pending_size);
            if (snapshot->pending_marker_error == ESP_OK)
                snapshot->pending_marker_bytes = pending_size;
        }
        if (result == ESP_OK && snapshot->pending_marker_error != ESP_OK) result = snapshot->pending_marker_error;
#if CONFIG_WQN_WORD_LANGUAGE_JAPANESE
        constexpr const char* keys[] = {"jcur_seq", "jcur_rnd", "jcur_dic", "jcur_rev", "jcur_int", "jcur_shf", "jcur_mis"};
#else
        constexpr const char* keys[] = {"cur_seq", "cur_rnd", "cur_dic", "cur_rev", "cur_int", "cur_shf", "cur_mis"};
#endif
        static_assert(sizeof(keys) / sizeof(keys[0]) == 7);
        for (size_t i = 0; i < snapshot->cursors.size(); ++i) {
            auto& cursor = snapshot->cursors[i];
            size_t measured = 0;
            cursor.error = runtime::ReadNvsTypedPresence(
                nvs.handle, keys[i], NVS_TYPE_BLOB, &cursor.found);
            if (cursor.error == ESP_OK && cursor.found) {
                cursor.error = nvs_get_blob(nvs.handle, keys[i], nullptr, &measured);
                if (cursor.error == ESP_OK) cursor.stored_bytes = measured;
                if (cursor.error == ESP_OK && measured > cursor.bytes.size()) {
                    cursor.error = ESP_ERR_INVALID_SIZE;
                } else if (cursor.error == ESP_OK) {
                    std::array<uint8_t, 64> raw{};
                    size_t copied = measured;
                    cursor.error = nvs_get_blob(nvs.handle, keys[i], raw.data(), &copied);
                    if (cursor.error == ESP_OK && copied != measured) cursor.error = ESP_ERR_INVALID_SIZE;
                    if (cursor.error == ESP_OK) {
                        std::memcpy(cursor.bytes.data(), raw.data(), copied);
                        cursor.copied_bytes = copied;
                    }
                }
            }
            if (result == ESP_OK && cursor.error != ESP_OK) result = cursor.error;
        }
    }
    snapshot->cached_scope_generation_after = GetDeckScopeGeneration();
    if (result == ESP_OK && snapshot->cached_scope_generation_before != snapshot->cached_scope_generation_after) {
        result = ESP_ERR_INVALID_STATE;
    }
    snapshot->error = result;
    snapshot->read_complete = result == ESP_OK;
    return result;
}

esp_err_t InspectStorageRecoveryDomainContextOnOwner(bool include_word_scope,
    StorageRecoveryDomainContext* output)
{
    if(output==nullptr)return ESP_ERR_INVALID_ARG;
    *output={};output->word_scope_requested=include_word_scope;
    const auto fail=[&](esp_err_t error){
        output->read_complete=false;output->pairing_binding_found=false;
        output->pairing_binding={};return output->error=error;
    };
    if(!services::IsStorageServiceTask())return fail(ESP_ERR_INVALID_STATE);
    runtime::StorageEvidenceBootContext boot;
    esp_err_t result=runtime::ReadStorageEvidenceBootContextOnOwner(&boot);
    if(result!=ESP_OK)return fail(result);
    if(boot.preservation_only||boot.observed_generation!=runtime::kStorageSchemaGeneration||
       !esp_spiffs_mounted("storage")||runtime::HasActiveStorageTempFileLease()||
       runtime::HasActivePackStreamPath())return fail(ESP_ERR_INVALID_STATE);
    NvsHandle nvs;
    result=nvs_open(WQN_NVS_NAMESPACE,NVS_READONLY,&nvs.handle);
    if(result==ESP_ERR_NVS_NOT_FOUND){output->read_complete=true;return output->error=ESP_OK;}
    if(result!=ESP_OK)return fail(result);
    output->namespace_found=true;
    const auto text=[&](const char* key,char* raw,size_t capacity,bool* found)->esp_err_t {
        *found=false;
        auto error=runtime::ReadNvsTypedPresence(nvs.handle,key,NVS_TYPE_STR,found);
        if(error!=ESP_OK||!*found)return error;
        size_t measured=0;
        error=nvs_get_str(nvs.handle,key,nullptr,&measured);
        if(error!=ESP_OK)return error;
        if(measured==0||measured>capacity)return ESP_ERR_INVALID_SIZE;
        size_t copied=measured;
        error=nvs_get_str(nvs.handle,key,raw,&copied);
        if(error!=ESP_OK)return error;
        if(copied!=measured||raw[measured-1]!=0||std::memchr(raw,0,measured-1)!=nullptr)
            return ESP_ERR_INVALID_SIZE;
        return ESP_OK;
    };
    if(include_word_scope){
        std::array<char,37> deck{}; // SDK destinations stay on the internal owner stack.
        result=text(kDefaultWordDeckKey,deck.data(),deck.size(),&output->default_deck_found);
        if(result!=ESP_OK)return fail(result);
        const size_t length=std::strlen(deck.data());
        if(!IsDeckScopeId(deck.data(),length))return fail(ESP_ERR_INVALID_RESPONSE);
        output->default_deck=deck;
        result=runtime::ReadNvsTypedPresence(nvs.handle,kDeckScopeGenKey,NVS_TYPE_U64,
            &output->scope_generation_found);
        if(result!=ESP_OK)return fail(result);
        if(output->scope_generation_found){
            uint64_t generation=0;
            result=nvs_get_u64(nvs.handle,kDeckScopeGenKey,&generation);
            if(result!=ESP_OK)return fail(result);
            output->scope_generation=generation;
        }
        result=runtime::ReadNvsTypedPresence(nvs.handle,kDeckScopeMarkerKey,NVS_TYPE_STR,
            &output->pending_marker_found);
        if(result!=ESP_OK)return fail(result);
        if(output->pending_marker_found){
            size_t size=0;result=nvs_get_str(nvs.handle,kDeckScopeMarkerKey,nullptr,&size);
            if(result!=ESP_OK)return fail(result);
            output->pending_marker_bytes=size;
        }
    }
    struct Secret {
        std::array<char,65> bytes{};
        ~Secret(){volatile char* p=bytes.data();for(size_t i=0;i<bytes.size();++i)p[i]=0;}
    } token;
    bool found=false;
    result=text(WQN_NVS_ACCESS_TOKEN_KEY,token.bytes.data(),token.bytes.size(),&found);
    if(result!=ESP_OK)return fail(result);
    if(found){
        // Same byte policy as IsValidAccessToken, without constructing a string.
        if(std::strlen(token.bytes.data())!=kAccessTokenLength)return fail(ESP_ERR_INVALID_RESPONSE);
        for(size_t i=0;i<kAccessTokenLength;++i){const char c=token.bytes[i];
            if(!((c>='0'&&c<='9')||(c>='a'&&c<='f')||(c>='A'&&c<='F')))
                return fail(ESP_ERR_INVALID_RESPONSE);
        }
        std::array<uint8_t,32> digest{};
        if(mbedtls_sha256(reinterpret_cast<const uint8_t*>(token.bytes.data()),kAccessTokenLength,
            digest.data(),0)!=0)return fail(ESP_FAIL);
        output->pairing_binding=digest;output->pairing_binding_found=true;
    }
    output->read_complete=true;return output->error=ESP_OK;
}

std::string AutoSyncIntervalLabel(uint32_t minutes)
{
    switch (minutes) {
        case 0:
            return "从不";
        case 15:
            return "15分";
        case 30:
            return "30分";
        case 60:
            return "1小时";
        case 240:
            return "4小时";
        default:
            return "从不";
    }
}

// [hw-volume] Global playback volume (0-100%). Persisted in the "audio"
// namespace as "output_volume" (i32) to match the original closed-source
// firmware, so the setting survives a firmware swap. Read also accepts u8 in
// case the blob was written that way. A process-wide cache backs
// GetPlaybackVolumePercent() so the audio path never touches flash; the level
// is applied to ES8311 DAC registers (0x32/0x31) during codec init.
constexpr int kVolumeDefaultPercent = 100;
constexpr const char* kAudioNamespace = "audio";
constexpr const char* kVolumeNvsKey = "output_volume";
// [persist-worker] Read by the audio task, written by the UI task after
// SubmitVolumeSave reserves/enqueues via SetPlaybackVolumeCache, plus the
// boot restore in main.cpp. Atomic + relaxed removes the cross-task data race;
// the value is a self-contained scalar so no
// ordering with other state is needed.
std::atomic<int> g_volume_percent_cache{kVolumeDefaultPercent};

esp_err_t SaveVolumeTransaction(void* opaque)
{
    const int percent = *static_cast<const int*>(opaque);
    nvs_handle_t handle = 0;
    esp_err_t result = nvs_open(kAudioNamespace, NVS_READWRITE, &handle);
    if (result != ESP_OK) {
        return result;
    }
    result = nvs_set_i32(handle, kVolumeNvsKey, static_cast<int32_t>(percent));
    if (result == ESP_OK) {
        result = nvs_commit(handle);
    }
    nvs_close(handle);
    return result;
}

esp_err_t FactoryResetTransaction(void*)
{
    ESP_LOGW(kTag, "factory reset requested: recording reset intent and restarting");
    ESP_RETURN_ON_ERROR(
        wqn::runtime::InvalidateStorageSchemaForFactoryReset(),
        kTag,
        "record storage reset intent");
    esp_restart();
    return ESP_OK;
}

esp_err_t LoadVolumePercent(int* percent)
{
    if (percent == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    int v = kVolumeDefaultPercent;
    NvsHandle nvs;
    esp_err_t ret = nvs_open(kAudioNamespace, NVS_READONLY, &nvs.handle);
    if (ret == ESP_ERR_NVS_NOT_FOUND) {
        // Namespace doesn't exist yet (first boot) - use default.
        *percent = v;
        return ESP_OK;
    }
    ESP_RETURN_ON_ERROR(ret, kTag, "open volume namespace");
    nvs_type_t type = NVS_TYPE_ANY;
    ret = nvs_find_key(nvs.handle, kVolumeNvsKey, &type);
    if (ret == ESP_ERR_NVS_NOT_FOUND) {
        *percent = v;
        return ESP_OK;
    }
    ESP_RETURN_ON_ERROR(ret, kTag, "check volume type");
    if (type == NVS_TYPE_I32) {
        int32_t value = 0;
        ESP_RETURN_ON_ERROR(nvs_get_i32(nvs.handle, kVolumeNvsKey, &value), kTag, "read i32 volume");
        v = static_cast<int>(value);
    } else if (type == NVS_TYPE_U8) {
        // Explicitly supported origin-firmware format. A typed NOT_FOUND is
        // insufficient to decide which format exists.
        uint8_t value = 0;
        ESP_RETURN_ON_ERROR(nvs_get_u8(nvs.handle, kVolumeNvsKey, &value), kTag, "read legacy volume");
        v = static_cast<int>(value);
    } else {
        return ESP_ERR_NVS_TYPE_MISMATCH;
    }
    if (v < 0) v = 0;
    if (v > 100) v = 100;
    *percent = v;
    // Pure persistent read: deliberately does NOT touch the runtime playback
    // cache. Callers such as the settings diagnostics and the periodic status
    // reload re-read NVS while an async volume save may still be pending or
    // failed-awaiting-retry; writing the old durable value back here silently
    // rolled the audible volume back under the user. Boot explicitly seeds the
    // cache via SetPlaybackVolumeCache (main.cpp).
    return ESP_OK;
}

esp_err_t SaveVolumePercentForeground(int percent)
{
    StorageWriteGuard write("save-volume", __FILE__, __LINE__);
    if (!write) {
        return ESP_ERR_INVALID_STATE;
    }
    if (percent < 0 || percent > 100) {
        return ESP_ERR_INVALID_ARG;
    }
    // The runtime cache is NOT touched here: the UI thread updates it right
    // after a successful reserve/enqueue (SetPlaybackVolumeCache), so playback
    // uses the new level immediately regardless of how long the durable NVS
    // write waits behind other worker commands.
    return services::ExecuteForegroundStorageTransaction(
        SaveVolumeTransaction, &percent, "save-volume");
}

std::string VolumeLabel(int percent)
{
    if (percent <= 0) {
        return "静音";
    }
    return std::to_string(percent) + "%";
}

int GetPlaybackVolumePercent()
{
    return g_volume_percent_cache.load(std::memory_order_relaxed);
}

void SetPlaybackVolumeCache(int percent)
{
    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;
    g_volume_percent_cache.store(percent, std::memory_order_relaxed);
}

esp_err_t FactoryResetNvsAndRestart()
{
    StorageWriteGuard write("factory-reset", __FILE__, __LINE__);
    if (!write) {
        return ESP_ERR_INVALID_STATE;
    }
    return services::ExecuteStorageTransactionNamed(FactoryResetTransaction, nullptr, "factory-reset");
}

namespace {

constexpr size_t kWifiSsidMaxLen = 32;
constexpr size_t kWifiPasswordMaxLen = 64;

// [wifi-redundancy] The blob is a raw memcpy of WifiCredentialStore; lock the
// layout so an accidental field change is a build error, not silent corruption.
static_assert(sizeof(wqn::WifiCredentialSlot) == 33 + 65,
              "WifiCredentialSlot layout changed; bump kWifiCredentialStoreVersion");
static_assert(sizeof(wqn::WifiCredentialStore) == 3 + 2 * (33 + 65),
              "WifiCredentialStore layout changed; bump kWifiCredentialStoreVersion");

void CopyWifiCredentialField(char* destination, size_t destination_size, const char* value)
{
    if (destination == nullptr || destination_size == 0) {
        return;
    }
    std::snprintf(destination, destination_size, "%s", value == nullptr ? "" : value);
}

wqn::WifiCredentialStore EmptyWifiCredentialStore()
{
    wqn::WifiCredentialStore store{};
    store.version = kWifiCredentialStoreVersion;
    return store;
}

// [wifi-redundancy] Validates a store deserialized from the NVS blob. The
// opt-in version-0 path recovers blobs written by the original dual-slot bug,
// whose layout was already final but whose empty-store initializer omitted the
// version. Other bad versions/structures fall back to legacy migration.
// Valid stores are normalized to the current version and compacted in place.
bool ValidateWifiCredentialStore(
    wqn::WifiCredentialStore* store,
    bool allow_buggy_unversioned_store = false)
{
    if (store == nullptr) {
        return false;
    }
    if (store->version != kWifiCredentialStoreVersion &&
        !(allow_buggy_unversioned_store && store->version == 0)) {
        return false;
    }
    if (store->count > 2 || store->preferred >= 2) {
        return false;
    }
    for (auto& slot : store->slots) {
        if (std::memchr(slot.ssid, '\0', sizeof(slot.ssid)) == nullptr ||
            std::memchr(slot.password, '\0', sizeof(slot.password)) == nullptr) {
            return false;
        }
    }

    // Compact to occupied (non-empty-SSID) slots, tracking where the preferred
    // entry lands. Identical SSIDs collapse to one slot; the preferred copy's
    // password wins.
    wqn::WifiCredentialStore compacted = EmptyWifiCredentialStore();
    const bool preferred_valid =
        store->preferred < store->count && store->slots[store->preferred].ssid[0] != '\0';
    for (uint8_t i = 0; i < store->count; ++i) {
        const auto& slot = store->slots[i];
        if (slot.ssid[0] == '\0') {
            continue;
        }
        bool duplicate = false;
        for (uint8_t j = 0; j < compacted.count; ++j) {
            if (std::strcmp(compacted.slots[j].ssid, slot.ssid) == 0) {
                duplicate = true;
                if (preferred_valid && i == store->preferred) {
                    CopyWifiCredentialField(
                        compacted.slots[j].password, sizeof(compacted.slots[j].password), slot.password);
                    compacted.preferred = j;
                }
                break;
            }
        }
        if (duplicate) {
            continue;
        }
        const uint8_t destination = compacted.count;
        compacted.slots[destination] = slot;
        if (preferred_valid && i == store->preferred) {
            compacted.preferred = destination;
        }
        ++compacted.count;
    }
    if (!preferred_valid) {
        compacted.preferred = 0;
    }
    *store = compacted;
    return true;
}

}  // namespace

esp_err_t LoadWifiCredentialStore(WifiCredentialStore* store)
{
    if (store == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    // [wifi-redundancy] PURE READ. This runs on the UI task (settings
    // diagnostics, the 60 s reload, the settings dialogs), so it must never
    // write: the legacy wifi_ssid/wifi_pass -> blob migration used to live here
    // and blocked the UI task behind the storage queue. It now lives in
    // MigrateLegacyWifiCredentialsIfNeeded(), called once by InitStorage and
    // retried by the connectivity task.
    *store = EmptyWifiCredentialStore();

    std::string blob;
    const esp_err_t blob_result = LoadBlobFromNvs(kWifiCredsBlobKey, &blob);
    if (blob_result != ESP_OK && blob_result != ESP_ERR_NOT_FOUND) {
        // A genuine NVS read failure stays visible to the caller so an upsert
        // cannot silently write over a store it failed to read.
        return blob_result;
    }
    if (blob_result == ESP_OK && blob.size() != sizeof(WifiCredentialStore)) {
        // Reachable on a layout change: kWifiCredentialStoreVersion is bumped by
        // the static_asserts below whenever the struct changes.
        ESP_LOGW(
            kTag,
            "wifi credential blob size mismatch: %u != %u; ignoring",
            static_cast<unsigned>(blob.size()),
            static_cast<unsigned>(sizeof(WifiCredentialStore)));
    }
    if (blob_result == ESP_OK && blob.size() == sizeof(WifiCredentialStore)) {
        WifiCredentialStore candidate;
        std::memcpy(&candidate, blob.data(), sizeof(candidate));
        if (ValidateWifiCredentialStore(&candidate, true)) {
            *store = candidate;
            return ESP_OK;
        }
        ESP_LOGW(kTag, "wifi credential blob failed validation; store treated as empty");
    }
    return ESP_OK;
}

esp_err_t LoadStorageRecoveryNetworkCredentialsOnOwner(
    StorageRecoveryNetworkCredentials* credentials)
{
    if (credentials == nullptr) return ESP_ERR_INVALID_ARG;
    *credentials = {};
    runtime::StorageEvidenceBootContext boot;
    ESP_RETURN_ON_ERROR(runtime::ReadStorageEvidenceBootContextOnOwner(&boot), kTag, "recovery network admission");
    if (boot.preservation_only || boot.observed_generation != runtime::kStorageSchemaGeneration)
        return ESP_ERR_INVALID_STATE;

    NvsHandle nvs;
    ESP_RETURN_ON_ERROR(nvs_open(WQN_NVS_NAMESPACE, NVS_READONLY, &nvs.handle), kTag, "open recovery credentials");
    const auto read_string = [&](const char* key, char* output, size_t capacity) -> esp_err_t {
        bool present = false;
        ESP_RETURN_ON_ERROR(runtime::ReadNvsTypedPresence(nvs.handle, key, NVS_TYPE_STR, &present), kTag, "recovery credential type");
        if (!present) return ESP_ERR_NOT_FOUND;
        size_t size = 0;
        ESP_RETURN_ON_ERROR(nvs_get_str(nvs.handle, key, nullptr, &size), kTag, "recovery credential length");
        if (size == 0 || size > capacity) return ESP_ERR_INVALID_SIZE;
        const size_t expected = size;
        ESP_RETURN_ON_ERROR(nvs_get_str(nvs.handle, key, output, &size), kTag, "read recovery credential");
        if (size != expected || output[size - 1] != '\0' ||
            std::memchr(output, '\0', size - 1) != nullptr) return ESP_ERR_INVALID_SIZE;
        return ESP_OK;
    };
    StorageRecoveryNetworkCredentials candidate;
    ESP_RETURN_ON_ERROR(read_string(WQN_NVS_ACCESS_TOKEN_KEY, candidate.access_token,
        sizeof(candidate.access_token)), kTag, "read recovery device credential");
    if (!IsValidAccessToken(candidate.access_token)) return ESP_ERR_INVALID_RESPONSE;

    bool blob_present = false;
    ESP_RETURN_ON_ERROR(runtime::ReadNvsTypedPresence(nvs.handle, kWifiCredsBlobKey,
        NVS_TYPE_BLOB, &blob_present), kTag, "recovery WiFi store type");
    if (blob_present) {
        size_t size = 0;
        ESP_RETURN_ON_ERROR(nvs_get_blob(nvs.handle, kWifiCredsBlobKey, nullptr, &size), kTag, "recovery WiFi store size");
        if (size != sizeof(candidate.wifi)) return ESP_ERR_INVALID_SIZE;
        ESP_RETURN_ON_ERROR(nvs_get_blob(nvs.handle, kWifiCredsBlobKey, &candidate.wifi, &size), kTag, "read recovery WiFi store");
        if (size != sizeof(candidate.wifi)) return ESP_ERR_INVALID_SIZE;
        const uint8_t count = candidate.wifi.count;
        const uint8_t preferred = candidate.wifi.preferred;
        if (!ValidateWifiCredentialStore(&candidate.wifi, true) ||
            candidate.wifi.count != count || candidate.wifi.preferred != preferred)
            return ESP_ERR_INVALID_RESPONSE;
    } else {
        candidate.wifi = EmptyWifiCredentialStore();
        ESP_RETURN_ON_ERROR(read_string(kWifiSsidKey, candidate.wifi.slots[0].ssid,
            sizeof(candidate.wifi.slots[0].ssid)), kTag, "read legacy recovery WiFi");
        const esp_err_t password = read_string(kWifiPasswordKey, candidate.wifi.slots[0].password,
            sizeof(candidate.wifi.slots[0].password));
        if (password != ESP_OK && password != ESP_ERR_NOT_FOUND) return password;
        candidate.wifi.count = 1;
    }
    if (candidate.wifi.count == 0 || candidate.wifi.slots[0].ssid[0] == '\0')
        return ESP_ERR_NOT_FOUND;
    *credentials = candidate;
    return ESP_OK;
}

WifiLegacyMigrationResult MigrateLegacyWifiCredentialsIfNeeded()
{
    // [wifi-redundancy] Explicit, idempotent migration of the pre-dual-slot
    // wifi_ssid/wifi_pass pair into the versioned blob. Writes NVS, so it must
    // never run on the UI task: InitStorage calls it once during boot and the
    // connectivity / provisioning tasks retry it when that write was refused.
    //
    // No §4.8 marker is needed: this is an NVS-only sequence that is ordered
    // write-before-erase, so a power cut at any point leaves either the legacy
    // pair intact (retryable) or the blob present with orphan keys (harmless and
    // cleaned up by the next call).
    WifiCredentialStore store;
    const esp_err_t load_result = LoadWifiCredentialStore(&store);
    if (load_result != ESP_OK) {
        ESP_LOGW(
            kTag,
            "legacy wifi credential migration deferred: %s",
            esp_err_to_name(load_result));
        return WifiLegacyMigrationResult::kRetryLater;
    }

    std::string ssid;
    std::string password;
    // LoadStringFromNvs returns ESP_OK with an empty string when the key is
    // absent, so emptiness -- not the return code -- is what marks "present".
    // An empty legacy password (an open network) migrates but is not worth an
    // extra erase commit; the orphan key is inert. A genuine read FAILURE is
    // different from absence and must abort the whole attempt: erasing on a
    // failed read could destroy a password that is merely unreadable right now.
    const esp_err_t ssid_result = LoadStringFromNvs(kWifiSsidKey, &ssid);
    const esp_err_t password_result = LoadStringFromNvs(kWifiPasswordKey, &password);
    if (ssid_result != ESP_OK || password_result != ESP_OK) {
        ESP_LOGW(
            kTag,
            "legacy wifi credential migration deferred: ssid=%s password=%s",
            esp_err_to_name(ssid_result),
            esp_err_to_name(password_result));
        return WifiLegacyMigrationResult::kRetryLater;
    }
    const bool has_legacy_ssid = !ssid.empty();
    const bool has_legacy_password = !password.empty();
    if (!has_legacy_ssid && !has_legacy_password) {
        // The normal already-migrated device: no write, no lease, no NVS commit.
        return WifiLegacyMigrationResult::kNothingToMigrate;
    }
    const bool migrate_legacy_pair = has_legacy_ssid && store.count == 0;
    if (!migrate_legacy_pair) {
        if (!has_legacy_ssid) {
            // A stray password without an SSID carries no network: drop it so
            // the next boot does not re-read a half-written legacy pair.
            ESP_LOGW(kTag, "dropping stray legacy wifi password with no SSID");
        } else {
            // A valid blob is authoritative and the legacy pair is an orphan
            // left by a power cut between the blob commit and the erases.
            ESP_LOGI(kTag, "clearing orphan legacy wifi credentials (blob is present)");
        }
    }

    // One kStorage lease for the whole commit (blob write plus both erases), so a
    // sleep quiesce cannot land between them. The caller blocks on the storage
    // queue for each step, so this also bounds how long the lease is held.
    StorageWriteGuard write("migrate-wifi-credentials", __FILE__, __LINE__);
    if (!write) {
        return WifiLegacyMigrationResult::kRetryLater;
    }
    if (migrate_legacy_pair) {
        WifiCredentialStore migrated = store;
        migrated.version = kWifiCredentialStoreVersion;
        migrated.preferred = 0;
        migrated.count = 1;
        CopyWifiCredentialField(
            migrated.slots[0].ssid, sizeof(migrated.slots[0].ssid), ssid.c_str());
        CopyWifiCredentialField(
            migrated.slots[0].password,
            sizeof(migrated.slots[0].password),
            password.c_str());
        const esp_err_t save_result = SaveWifiCredentialStore(migrated);
        if (save_result != ESP_OK) {
            // The legacy keys are untouched, so the next attempt re-derives the
            // same store.
            ESP_LOGW(
                kTag,
                "legacy wifi credential migration deferred: %s",
                esp_err_to_name(save_result));
            return WifiLegacyMigrationResult::kRetryLater;
        }
        ESP_LOGI(kTag, "migrated legacy wifi credentials into slot 0 (SSID=%s)", ssid.c_str());
    }

    // Erase only what is present: ClearNvsKeyRaw commits unconditionally, and an
    // unconditional erase pair would add two NVS commits to every boot of every
    // already-migrated device.
    if (has_legacy_ssid && ClearNvsKey(kWifiSsidKey) != ESP_OK) {
        ESP_LOGW(kTag, "legacy wifi ssid key not cleared; will retry");
        return WifiLegacyMigrationResult::kRetryLater;
    }
    if (has_legacy_password && ClearNvsKey(kWifiPasswordKey) != ESP_OK) {
        ESP_LOGW(kTag, "legacy wifi password key not cleared; will retry");
        return WifiLegacyMigrationResult::kRetryLater;
    }
    return migrate_legacy_pair ? WifiLegacyMigrationResult::kMigrated
                               : WifiLegacyMigrationResult::kNothingToMigrate;
}

esp_err_t SaveWifiCredentialStore(const WifiCredentialStore& store)
{
    WifiCredentialStore normalized = store;
    if (!ValidateWifiCredentialStore(&normalized)) {
        return ESP_ERR_INVALID_ARG;
    }
    StorageWriteGuard write("save-wifi-credential-store", __FILE__, __LINE__);
    if (!write) {
        return ESP_ERR_INVALID_STATE;
    }
    const std::string blob(
        reinterpret_cast<const char*>(&normalized), sizeof(normalized));
    return SaveBlobToNvs(kWifiCredsBlobKey, blob);
}

esp_err_t UpsertWifiCredential(const std::string& ssid, const std::string& password)
{
    if (ssid.empty() || ssid.size() > kWifiSsidMaxLen || password.size() > kWifiPasswordMaxLen) {
        return ESP_ERR_INVALID_ARG;
    }
    WifiCredentialStore store;
    ESP_RETURN_ON_ERROR(LoadWifiCredentialStore(&store), kTag, "load store for upsert");

    bool hit = false;
    bool changed = false;
    for (uint8_t i = 0; i < store.count; ++i) {
        if (std::strcmp(store.slots[i].ssid, ssid.c_str()) != 0) {
            continue;
        }
        // Refresh every slot carrying this SSID so a stale password cannot
        // survive on the other slot.
        hit = true;
        if (std::strcmp(store.slots[i].password, password.c_str()) != 0) {
            CopyWifiCredentialField(store.slots[i].password, sizeof(store.slots[i].password), password.c_str());
            changed = true;
        }
        if (store.preferred != i) {
            store.preferred = i;
            changed = true;
        }
    }
    if (!hit) {
        const uint8_t target = (store.count < 2) ? store.count++ : (store.preferred == 0 ? 1 : 0);
        store.slots[target] = WifiCredentialSlot{};
        CopyWifiCredentialField(store.slots[target].ssid, sizeof(store.slots[target].ssid), ssid.c_str());
        CopyWifiCredentialField(store.slots[target].password, sizeof(store.slots[target].password), password.c_str());
        store.preferred = target;
        changed = true;
    }
    if (!changed) {
        return ESP_OK;  // identical credential already preferred; skip the NVS commit
    }
    return SaveWifiCredentialStore(store);
}

esp_err_t SetWifiCredentialForRole(
    WifiCredentialRole role,
    const std::string& ssid,
    const std::string& password,
    bool keep_existing_password)
{
    if (ssid.empty() || ssid.size() > kWifiSsidMaxLen || password.size() > kWifiPasswordMaxLen) {
        return ESP_ERR_INVALID_ARG;
    }

    WifiCredentialStore store;
    ESP_RETURN_ON_ERROR(LoadWifiCredentialStore(&store), kTag, "load store for role update");

    uint8_t target = 0;
    bool target_exists = false;
    switch (role) {
        case WifiCredentialRole::kPrimary:
            target = store.count == 0 ? 0 : store.preferred;
            target_exists = store.count > 0;
            break;
        case WifiCredentialRole::kBackup:
            if (store.count == 0) {
                return ESP_ERR_INVALID_STATE;
            }
            target = store.count == 1 ? 1 : static_cast<uint8_t>(store.preferred == 0 ? 1 : 0);
            target_exists = store.count == 2;
            break;
        default:
            return ESP_ERR_INVALID_ARG;
    }

    const bool same_ssid = target_exists &&
        std::strcmp(store.slots[target].ssid, ssid.c_str()) == 0;
    if (keep_existing_password && !same_ssid) {
        return ESP_ERR_INVALID_ARG;
    }

    // The two roles must remain distinct. Keeping duplicate SSIDs would make
    // failover ambiguous and the store validator would collapse the slots.
    for (uint8_t i = 0; i < store.count; ++i) {
        if (i != target && std::strcmp(store.slots[i].ssid, ssid.c_str()) == 0) {
            return ESP_ERR_INVALID_ARG;
        }
    }

    const char* effective_password = keep_existing_password
        ? store.slots[target].password
        : password.c_str();
    const bool unchanged = same_ssid &&
        std::strcmp(store.slots[target].password, effective_password) == 0 &&
        (role != WifiCredentialRole::kPrimary || store.preferred == target);
    if (unchanged) {
        return ESP_OK;
    }

    if (!target_exists) {
        ++store.count;
    }
    WifiCredentialSlot replacement{};
    CopyWifiCredentialField(replacement.ssid, sizeof(replacement.ssid), ssid.c_str());
    CopyWifiCredentialField(
        replacement.password, sizeof(replacement.password), effective_password);
    store.slots[target] = replacement;
    if (role == WifiCredentialRole::kPrimary) {
        store.preferred = target;
    }
    store.version = kWifiCredentialStoreVersion;
    return SaveWifiCredentialStore(store);
}

esp_err_t LoadWifiCredentials(std::string* ssid, std::string* password)
{
    if (ssid == nullptr || password == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    // Back-compat shim over the slot store: returns the preferred slot. Empty
    // store yields empty strings (matches the legacy LoadStringFromNvs contract
    // callers already handle).
    WifiCredentialStore store;
    ESP_RETURN_ON_ERROR(LoadWifiCredentialStore(&store), kTag, "load wifi credential store");
    if (store.count == 0) {
        ssid->clear();
        password->clear();
        return ESP_OK;
    }
    *ssid = store.slots[store.preferred].ssid;
    *password = store.slots[store.preferred].password;
    return ESP_OK;
}

esp_err_t PrepareStorageForSleep(int64_t deadline_us, uint32_t generation)
{
    if (deadline_us > 0 && esp_timer_get_time() >= deadline_us) {
        return ESP_ERR_TIMEOUT;
    }
    if (runtime::ActiveSleepBlockerCount(runtime::SleepBlocker::kStorage) != 0) {
        return ESP_ERR_INVALID_STATE;
    }
    return PrepareWordObservationOutboxForSleep(deadline_us, generation);
}

void RollbackStorageAfterSleepAbort()
{
    // Accepted writes are synchronous NVS commits or fclose/rename SPIFFS
    // transactions. The global quiesce gate reopening is the only rollback.
}

}  // namespace wqn
