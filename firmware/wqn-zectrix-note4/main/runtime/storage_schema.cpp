#include "runtime/storage_schema.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>

#include "esp_check.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "esp_random.h"
#include "esp_spiffs.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "runtime/nvs_typed_value.h"
#include "runtime/sleep_coordinator.h"
#include "runtime/storage_evidence.h"

namespace {

constexpr char kTag[] = "storage_schema";
constexpr char kSchemaNamespace[] = "wqn_boot";
constexpr char kGenerationKey[] = "schema_gen";
constexpr char kResetIdKey[] = "reset_id";
// The fixed recovery baseline recognizes this key and refuses unknown blobs.
// Keep reset and repair mutually exclusive with a single NVS commit point.
constexpr char kBootIntentKey[] = "reset_pending";
constexpr char kLegacyRepairIntentKey[] = "repair_pending";
constexpr char kStoragePartitionLabel[] = "storage";
constexpr char kStorageBasePath[] = "/storage";
constexpr size_t kResetIdBytes = 16;
using ResetId = std::array<uint8_t, kResetIdBytes>;
// Fixed wire layout: magic + protocol version + little-endian target generation.
constexpr std::array<uint8_t, 12> kIntentHeader = {
    'W', 'Q', 'N', 'R', 'S', 'T', 1, 0, 3, 0, 0, 0};
static_assert(wqn::runtime::kStorageSchemaGeneration == 3);
using ResetIntent = std::array<uint8_t, kIntentHeader.size() + kResetIdBytes>;
using wqn::runtime::StorageRepairIntent;
using wqn::runtime::StorageRepairPhase;
constexpr std::array<uint8_t, 8> kRepairHeader = {'W', 'Q', 'N', 'R', 'P', 'R', 1, 3};
constexpr uint8_t kMaxRepairTargets = 16;
using RepairWire = std::array<uint8_t, kRepairHeader.size() + 4 + 2 * 16 + 3 * 32>;

static_assert(sizeof(kGenerationKey) <= 16, "NVS key must fit ESP-IDF's 15-character limit");
static_assert(sizeof(kResetIdKey) <= 16, "NVS key must fit ESP-IDF's 15-character limit");
static_assert(sizeof(kBootIntentKey) <= 16, "NVS key must fit ESP-IDF's 15-character limit");
static_assert(sizeof(kLegacyRepairIntentKey) <= 16, "NVS key must fit ESP-IDF's 15-character limit");
static_assert(ResetIntent{}.size() != RepairWire{}.size());

struct NvsHandle {
    ~NvsHandle()
    {
        if (handle != 0) {
            nvs_close(handle);
        }
    }

    nvs_handle_t handle = 0;
};

template <size_t N>
bool HasIdentity(const std::array<uint8_t, N>& bytes)
{
    return std::any_of(bytes.begin(), bytes.end(), [](uint8_t byte) { return byte != 0; });
}

bool ValidRepairIntent(const StorageRepairIntent& intent)
{
    const auto& status = intent.status;
    if (!HasIdentity(intent.repair_id) || !HasIdentity(intent.source_manifest_sha256) ||
        !HasIdentity(intent.install_plan_sha256) || status.targets == 0 ||
        status.targets > kMaxRepairTargets || status.published > status.targets ||
        status.restored > status.targets ||
        HasIdentity(intent.readback_sha256) != (status.published != 0 || status.restored != 0)) {
        return false;
    }
    switch (status.phase) {
    case StorageRepairPhase::kAuthorized: return status.published == 0 && status.restored == 0;
    case StorageRepairPhase::kPublishing: return status.restored == 0;
    case StorageRepairPhase::kPublished:
        return status.published == status.targets && status.restored == 0;
    case StorageRepairPhase::kRollingBack: return true;
    case StorageRepairPhase::kRestored: return status.restored == status.targets;
    default: return false;
    }
}

RepairWire EncodeRepairIntent(const StorageRepairIntent& intent)
{
    RepairWire wire{};
    auto pos = std::copy(kRepairHeader.begin(), kRepairHeader.end(), wire.begin());
    *pos++ = static_cast<uint8_t>(intent.status.phase);
    *pos++ = intent.status.targets;
    *pos++ = intent.status.published;
    *pos++ = intent.status.restored;
    const auto append = [&pos](const auto& field) {
        pos = std::copy(field.begin(), field.end(), pos);
    };
    append(intent.repair_id);
    append(intent.storage_reset_id);
    append(intent.source_manifest_sha256);
    append(intent.install_plan_sha256);
    append(intent.readback_sha256);
    return wire;
}

StorageRepairIntent DecodeRepairIntent(const RepairWire& wire)
{
    StorageRepairIntent intent;
    auto pos = wire.begin() + kRepairHeader.size();
    intent.status.phase = static_cast<StorageRepairPhase>(*pos++);
    intent.status.targets = *pos++;
    intent.status.published = *pos++;
    intent.status.restored = *pos++;
    const auto take = [&pos](auto& field) {
        std::copy_n(pos, field.size(), field.begin());
        pos += field.size();
    };
    take(intent.repair_id);
    take(intent.storage_reset_id);
    take(intent.source_manifest_sha256);
    take(intent.install_plan_sha256);
    take(intent.readback_sha256);
    return intent;
}

bool CanAdvanceRepair(const StorageRepairIntent& before, const StorageRepairIntent& after)
{
    const auto& old = before.status;
    const auto& next = after.status;
    if (before.repair_id != after.repair_id || before.storage_reset_id != after.storage_reset_id ||
        before.source_manifest_sha256 != after.source_manifest_sha256 ||
        before.install_plan_sha256 != after.install_plan_sha256 || old.targets != next.targets) {
        return false;
    }
    const bool publish_one = next.phase == StorageRepairPhase::kPublishing &&
        old.phase == next.phase && next.published == old.published + 1 &&
        next.restored == old.restored;
    const bool restore_one = next.phase == StorageRepairPhase::kRollingBack &&
        old.phase == next.phase && next.restored == old.restored + 1 &&
        next.published == old.published;
    if (publish_one || restore_one) return before.readback_sha256 != after.readback_sha256;
    if (old.published != next.published || old.restored != next.restored ||
        before.readback_sha256 != after.readback_sha256) return false;

    switch (old.phase) {
    case StorageRepairPhase::kAuthorized:
        return next.phase == StorageRepairPhase::kPublishing ||
            next.phase == StorageRepairPhase::kRollingBack;
    case StorageRepairPhase::kPublishing:
        return next.phase == StorageRepairPhase::kPublished ||
            next.phase == StorageRepairPhase::kRollingBack;
    case StorageRepairPhase::kPublished:
        return next.phase == StorageRepairPhase::kRollingBack;
    case StorageRepairPhase::kRollingBack:
        return next.phase == StorageRepairPhase::kRestored;
    default: return false;
    }
}

constexpr bool IsCurrentSchema(bool generation_found, uint32_t generation, size_t reset_id_size)
{
    return generation_found &&
        generation == wqn::runtime::kStorageSchemaGeneration &&
        reset_id_size == kResetIdBytes;
}

static_assert(IsCurrentSchema(true, 3, 16));
static_assert(!IsCurrentSchema(false, 3, 16));
static_assert(!IsCurrentSchema(true, 2, 16));
static_assert(!IsCurrentSchema(true, 3, 0));

void FormatResetId(const std::array<uint8_t, kResetIdBytes>& bytes, char* output, size_t output_size)
{
    if (output == nullptr || output_size < (bytes.size() * 2 + 1)) {
        return;
    }
    for (size_t i = 0; i < bytes.size(); ++i) {
        std::snprintf(output + i * 2, output_size - i * 2, "%02x", bytes[i]);
    }
}

esp_err_t ReadSchemaMarker(
    uint32_t* generation,
    bool* generation_found,
    std::array<uint8_t, kResetIdBytes>* reset_id,
    size_t* reset_id_size)
{
    if (generation == nullptr || generation_found == nullptr || reset_id == nullptr ||
        reset_id_size == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }

    *generation = 0;
    *generation_found = false;
    reset_id->fill(0);
    *reset_id_size = 0;

    NvsHandle nvs;
    esp_err_t result = nvs_open(kSchemaNamespace, NVS_READONLY, &nvs.handle);
    if (result == ESP_ERR_NVS_NOT_FOUND) {
        return ESP_OK;
    }
    ESP_RETURN_ON_ERROR(result, kTag, "open storage schema marker");

    bool present = false;
    ESP_RETURN_ON_ERROR(
        wqn::runtime::ReadNvsTypedPresence(nvs.handle, kGenerationKey, NVS_TYPE_U32, &present),
        kTag, "check storage schema generation type");
    if (present) {
        ESP_RETURN_ON_ERROR(nvs_get_u32(nvs.handle, kGenerationKey, generation),
                            kTag, "read storage schema generation");
        *generation_found = true;
    }

    ESP_RETURN_ON_ERROR(
        wqn::runtime::ReadNvsTypedPresence(nvs.handle, kResetIdKey, NVS_TYPE_BLOB, &present),
        kTag, "check storage reset id type");
    if (!present) return ESP_OK;
    size_t required_size = 0;
    result = nvs_get_blob(nvs.handle, kResetIdKey, nullptr, &required_size);
    if (result != ESP_OK) {
        return result;
    }
    *reset_id_size = required_size;
    if (required_size != reset_id->size()) {
        return ESP_OK;
    }
    ESP_RETURN_ON_ERROR(
        nvs_get_blob(nvs.handle, kResetIdKey, reset_id->data(), &required_size),
        kTag,
        "read storage reset id");
    *reset_id_size = required_size;
    return ESP_OK;
}

esp_err_t CommitSchemaMarker(const std::array<uint8_t, kResetIdBytes>& reset_id)
{
    NvsHandle nvs;
    ESP_RETURN_ON_ERROR(
        nvs_open(kSchemaNamespace, NVS_READWRITE, &nvs.handle),
        kTag,
        "open storage schema marker for commit");
    ESP_RETURN_ON_ERROR(
        nvs_set_u32(
            nvs.handle,
            kGenerationKey,
            wqn::runtime::kStorageSchemaGeneration),
        kTag,
        "stage storage schema generation");
    ESP_RETURN_ON_ERROR(
        nvs_set_blob(nvs.handle, kResetIdKey, reset_id.data(), reset_id.size()),
        kTag,
        "stage storage reset id");
    return nvs_commit(nvs.handle);
}

struct StorageBootIntent {
    ResetId reset_id{};
    StorageRepairIntent repair;
    bool reset_pending = false;
    bool legacy_repair = false;
};

esp_err_t ReadStorageBootIntent(StorageBootIntent* intent)
{
    *intent = {};
    NvsHandle nvs;
    const auto opened = nvs_open(kSchemaNamespace, NVS_READONLY, &nvs.handle);
    if (opened == ESP_ERR_NVS_NOT_FOUND) return ESP_OK;
    ESP_RETURN_ON_ERROR(opened, kTag, "open boot intent");
    bool present = false;
    ESP_RETURN_ON_ERROR(
        wqn::runtime::ReadNvsTypedPresence(nvs.handle, kBootIntentKey, NVS_TYPE_BLOB, &present),
        kTag, "check boot intent type");
    bool legacy = false;
    ESP_RETURN_ON_ERROR(
        wqn::runtime::ReadNvsTypedPresence(nvs.handle, kLegacyRepairIntentKey, NVS_TYPE_BLOB, &legacy),
        kTag, "check legacy repair intent type");
    if (present && legacy) return ESP_ERR_INVALID_STATE;
    if (!present && !legacy) return ESP_OK;
    const char* key = legacy ? kLegacyRepairIntentKey : kBootIntentKey;
    size_t size = 0;
    ESP_RETURN_ON_ERROR(nvs_get_blob(nvs.handle, key, nullptr, &size), kTag, "read boot intent size");
    if (!legacy && size == ResetIntent{}.size()) {
        ResetIntent wire{};
        ESP_RETURN_ON_ERROR(nvs_get_blob(nvs.handle, key, wire.data(), &size), kTag, "read reset intent");
        if (size != wire.size() || !std::equal(kIntentHeader.begin(), kIntentHeader.end(), wire.begin()))
            return ESP_ERR_INVALID_STATE;
        std::copy_n(wire.begin() + kIntentHeader.size(), kResetIdBytes, intent->reset_id.begin());
        intent->reset_pending = true;
        return ESP_OK;
    }

    RepairWire wire{};
    if (size != wire.size()) return ESP_ERR_INVALID_STATE;
    ESP_RETURN_ON_ERROR(nvs_get_blob(nvs.handle, key, wire.data(), &size), kTag, "read repair intent");
    if (size != wire.size() || !std::equal(kRepairHeader.begin(), kRepairHeader.end(), wire.begin()))
        return ESP_ERR_INVALID_STATE;
    const auto decoded = DecodeRepairIntent(wire);
    if (!ValidRepairIntent(decoded)) return ESP_ERR_INVALID_STATE;
    intent->repair = decoded;
    // Checkpoints produced with the early key lack the rollback interlock.
    // Preserve them for inspection and require independent reconciliation.
    intent->legacy_repair = legacy;
    return ESP_OK;
}

esp_err_t CommitResetIntent(const ResetId& reset_id)
{
    ResetIntent intent = {};
    std::memcpy(intent.data(), kIntentHeader.data(), kIntentHeader.size());
    std::memcpy(intent.data() + kIntentHeader.size(), reset_id.data(), reset_id.size());
    NvsHandle nvs;
    ESP_RETURN_ON_ERROR(
        nvs_open(kSchemaNamespace, NVS_READWRITE, &nvs.handle),
        kTag, "open reset intent for commit");
    ESP_RETURN_ON_ERROR(
        nvs_set_blob(nvs.handle, kBootIntentKey, intent.data(), intent.size()),
        kTag, "stage reset intent");
    return nvs_commit(nvs.handle);
}

esp_err_t EraseBootIntent()
{
    NvsHandle nvs;
    ESP_RETURN_ON_ERROR(
        nvs_open(kSchemaNamespace, NVS_READWRITE, &nvs.handle),
        kTag, "open completed storage intent");
    ESP_RETURN_ON_ERROR(
        nvs_erase_key(nvs.handle, kBootIntentKey), kTag, "clear completed storage intent");
    return nvs_commit(nvs.handle);
}

esp_err_t FindNvsEntryOutsideSchema(nvs_entry_info_t* entry, bool* found)
{
    *found = false;
    nvs_iterator_t iterator = nullptr;
    esp_err_t result = nvs_entry_find("nvs", nullptr, NVS_TYPE_ANY, &iterator);
    while (result == ESP_OK) {
        result = nvs_entry_info(iterator, entry);
        if (result != ESP_OK) {
            break;
        }
        if (std::strcmp(entry->namespace_name, kSchemaNamespace) != 0) {
            *found = true;
            break;
        }
        result = nvs_entry_next(&iterator);
    }
    // Never mutate NVS while an iterator into it remains live.
    nvs_release_iterator(iterator);
    return result == ESP_ERR_NVS_NOT_FOUND ? ESP_OK : result;
}

esp_err_t ClearBusinessNvs()
{
    for (;;) {
        nvs_entry_info_t entry = {};
        bool found = false;
        ESP_RETURN_ON_ERROR(
            FindNvsEntryOutsideSchema(&entry, &found), kTag, "enumerate reset namespaces");
        if (!found) {
            // The iterator omits legacy blob entries. Check physical entry
            // counts before treating all business namespaces as cleared.
            nvs_stats_t stats = {};
            ESP_RETURN_ON_ERROR(nvs_get_stats("nvs", &stats), kTag, "check reset NVS stats");
            NvsHandle schema;
            ESP_RETURN_ON_ERROR(
                nvs_open(kSchemaNamespace, NVS_READONLY, &schema.handle),
                kTag, "open retained schema");
            size_t schema_entries = 0;
            ESP_RETURN_ON_ERROR(
                nvs_get_used_entry_count(schema.handle, &schema_entries),
                kTag, "count retained schema entries");
            return stats.used_entries >= stats.namespace_count &&
                stats.used_entries - stats.namespace_count == schema_entries
                ? ESP_OK : ESP_ERR_INVALID_STATE;
        }
        NvsHandle nvs;
        ESP_RETURN_ON_ERROR(
            nvs_open(entry.namespace_name, NVS_READWRITE, &nvs.handle),
            kTag, "open reset namespace");
        ESP_RETURN_ON_ERROR(nvs_erase_all(nvs.handle), kTag, "clear reset namespace");
        ESP_RETURN_ON_ERROR(nvs_commit(nvs.handle), kTag, "commit reset namespace");
    }
}

esp_err_t VerifyEmptyMedia()
{
    nvs_iterator_t iterator = nullptr;
    const esp_err_t entry_result = nvs_entry_find("nvs", nullptr, NVS_TYPE_ANY, &iterator);
    nvs_release_iterator(iterator);
    if (entry_result != ESP_ERR_NVS_NOT_FOUND) {
        return entry_result == ESP_OK ? ESP_ERR_INVALID_STATE : entry_result;
    }
    nvs_stats_t stats = {};
    ESP_RETURN_ON_ERROR(nvs_get_stats("nvs", &stats), kTag, "check empty NVS stats");
    if (stats.used_entries != stats.namespace_count) {
        return ESP_ERR_INVALID_STATE;
    }
    const esp_partition_t* partition = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_SPIFFS, kStoragePartitionLabel);
    if (partition == nullptr || partition->size == 0) {
        return ESP_ERR_NOT_FOUND;
    }
    // Mount failure cannot distinguish blank media from damaged data. Check
    // every byte, only on the no-marker/no-NVS-keys initialization path.
    std::array<uint8_t, 1024> bytes;
    for (size_t offset = 0; offset < partition->size;) {
        const size_t size = partition->size - offset < bytes.size()
            ? partition->size - offset : bytes.size();
        ESP_RETURN_ON_ERROR(
            esp_partition_read(partition, offset, bytes.data(), size),
            kTag, "read storage before initialization");
        for (size_t i = 0; i < size; ++i) {
            if (bytes[i] != 0xff) {
                return ESP_ERR_INVALID_STATE;
            }
        }
        offset += size;
    }
    return ESP_OK;
}

esp_err_t ValidateStorageSpiffs()
{
    esp_vfs_spiffs_conf_t config = {};
    config.base_path = kStorageBasePath;
    config.partition_label = kStoragePartitionLabel;
    config.max_files = 1;
    config.format_if_mount_failed = false;

    ESP_RETURN_ON_ERROR(
        esp_vfs_spiffs_register(&config),
        kTag,
        "mount storage SPIFFS for schema validation");

    size_t total = 0;
    size_t used = 0;
    const esp_err_t info_result =
        esp_spiffs_info(kStoragePartitionLabel, &total, &used);
    const esp_err_t unmount_result =
        esp_vfs_spiffs_unregister(kStoragePartitionLabel);
    if (info_result != ESP_OK) {
        return info_result;
    }
    if (unmount_result != ESP_OK) {
        return unmount_result;
    }
    ESP_LOGI(
        kTag,
        "storage SPIFFS validated: total=%u used=%u",
        static_cast<unsigned>(total),
        static_cast<unsigned>(used));
    return ESP_OK;
}

esp_err_t PerformAuthorizedLocalReset(const ResetId& reset_id)
{
    if (esp_spiffs_mounted(kStoragePartitionLabel)) {
        ESP_RETURN_ON_ERROR(
            esp_vfs_spiffs_unregister(kStoragePartitionLabel),
            kTag,
            "unmount storage SPIFFS before reset");
    }

    // Preserve wqn_boot, including the committed authorization, across every
    // destructive step. A missing marker alone never authorizes replay.
    ESP_RETURN_ON_ERROR(ClearBusinessNvs(), kTag, "clear authorized NVS data");
    ESP_RETURN_ON_ERROR(
        esp_spiffs_format(kStoragePartitionLabel),
        kTag,
        "format storage SPIFFS partition");
    ESP_RETURN_ON_ERROR(
        ValidateStorageSpiffs(),
        kTag,
        "validate formatted storage SPIFFS partition");

    ESP_RETURN_ON_ERROR(CommitSchemaMarker(reset_id), kTag, "commit final storage marker");
    return EraseBootIntent();
}

}  // namespace

namespace wqn::runtime {

esp_err_t ReadStorageRepairIntent(StorageRepairIntent* intent)
{
    if (intent == nullptr) return ESP_ERR_INVALID_ARG;
    StorageBootIntent pending;
    const auto error = ReadStorageBootIntent(&pending);
    *intent = pending.repair;
    if (error != ESP_OK) intent->status.phase = StorageRepairPhase::kUnreadable;
    return error;
}

esp_err_t RecordStorageRepairProgressOnOwner(
    const StorageRepairIntent* expected, const StorageRepairIntent& next)
{
    if (!ValidRepairIntent(next) || (expected != nullptr && !ValidRepairIntent(*expected)))
        return ESP_ERR_INVALID_ARG;
    const auto desired = EncodeRepairIntent(next);
    if (expected == nullptr && next.status.phase != StorageRepairPhase::kAuthorized)
        return ESP_ERR_INVALID_STATE;
    if (expected != nullptr && EncodeRepairIntent(*expected) != desired &&
        !CanAdvanceRepair(*expected, next)) return ESP_ERR_INVALID_STATE;

    StorageEvidenceBootContext boot;
    auto error = ReadStorageEvidenceBootContextOnOwner(&boot);
    if (error != ESP_OK) return error;
    if (boot.preservation_only || boot.observed_generation != kStorageSchemaGeneration)
        return ESP_ERR_INVALID_STATE;
    SleepLease lease = SleepLease::TryAcquire(
        SleepBlocker::kStorage, "storage-repair-intent", __FILE__, __LINE__);
    if (!lease) return ESP_ERR_INVALID_STATE;

    uint32_t generation = 0;
    bool generation_found = false;
    ResetId reset_id{};
    size_t reset_id_size = 0;
    error = ReadSchemaMarker(&generation, &generation_found, &reset_id, &reset_id_size);
    if (error != ESP_OK) return error;
    if (!IsCurrentSchema(generation_found, generation, reset_id_size) ||
        reset_id != next.storage_reset_id) return ESP_ERR_INVALID_STATE;
    StorageBootIntent current;
    error = ReadStorageBootIntent(&current);
    if (error != ESP_OK) return error;
    if (current.reset_pending || current.legacy_repair) return ESP_ERR_INVALID_STATE;
    const auto readback = EncodeRepairIntent(current.repair);
    if (readback == desired) return ESP_OK;
    if (expected == nullptr ? current.repair.status.phase != StorageRepairPhase::kNone
                            : readback != EncodeRepairIntent(*expected)) {
        return ESP_ERR_INVALID_STATE;
    }
    {
        NvsHandle nvs;
        error = nvs_open(kSchemaNamespace, NVS_READWRITE, &nvs.handle);
        if (error != ESP_OK) return error;
        error = nvs_set_blob(nvs.handle, kBootIntentKey, desired.data(), desired.size());
        if (error != ESP_OK) return error;
        error = nvs_commit(nvs.handle);
        if (error != ESP_OK) return error;
    }
    error = ReadStorageBootIntent(&current);
    if (error != ESP_OK) return error;
    return !current.legacy_repair && EncodeRepairIntent(current.repair) == desired ?
        ESP_OK : ESP_ERR_INVALID_STATE;
}

esp_err_t ClearVerifiedStorageRepairOnOwner(const StorageRepairIntent& expected)
{
    const auto phase=expected.status.phase;
    if (!ValidRepairIntent(expected) ||
        (phase!=StorageRepairPhase::kPublished && phase!=StorageRepairPhase::kRestored))
        return ESP_ERR_INVALID_ARG;
    StorageEvidenceBootContext boot;
    auto error=ReadStorageEvidenceBootContextOnOwner(&boot);
    if (error!=ESP_OK) return error;
    if (boot.preservation_only || boot.observed_generation!=kStorageSchemaGeneration)
        return ESP_ERR_INVALID_STATE;
    auto lease=SleepLease::TryAcquire(SleepBlocker::kStorage,"storage-repair-finish",__FILE__,__LINE__);
    if (!lease) return ESP_ERR_INVALID_STATE;
    StorageRecoverySnapshot snapshot;
    if ((error=InspectStorageRecovery(&snapshot))!=ESP_OK) return error;
    StorageBootIntent current;
    if ((error=ReadStorageBootIntent(&current))!=ESP_OK) return error;
    if (snapshot.reset_id!=expected.storage_reset_id || current.reset_pending ||
        current.legacy_repair || EncodeRepairIntent(current.repair)!=EncodeRepairIntent(expected))
        return ESP_ERR_INVALID_STATE;
    if ((error=EraseBootIntent())!=ESP_OK) return error;
    if ((error=ReadStorageBootIntent(&current))!=ESP_OK) return error;
    return !current.reset_pending && current.repair.status.phase==StorageRepairPhase::kNone?
        ESP_OK:ESP_ERR_INVALID_STATE;
}

StorageSchemaBootResult EnsureStorageSchema()
{
    StorageSchemaBootResult boot;
    // This boot-time transaction runs before StorageService exists, but it is
    // still a flash write owner. Keep automatic light sleep out of NVS clearing,
    // SPIFFS format/validation and the final generation-marker commit.
    SleepLease storage_lease = SleepLease::TryAcquire(
        SleepBlocker::kStorage,
        "storage-schema-boot",
        __FILE__,
        __LINE__);
    if (!storage_lease) {
        boot.error = ESP_ERR_INVALID_STATE;
        ESP_LOGE(kTag, "storage schema boot lease acquisition failed");
        return boot;
    }

    const esp_err_t init_result = nvs_flash_init();
    if (init_result != ESP_OK) {
        boot.error = init_result;
        ESP_LOGE(kTag, "NVS schema check init failed: %s", esp_err_to_name(init_result));
        return boot;
    }

    uint32_t generation = 0;
    bool generation_found = false;
    std::array<uint8_t, kResetIdBytes> reset_id = {};
    size_t reset_id_size = 0;
    const esp_err_t read_result = ReadSchemaMarker(
        &generation, &generation_found, &reset_id, &reset_id_size);
    boot.observed_generation = generation;
    if (read_result != ESP_OK) {
        boot.error = read_result;
        ESP_LOGE(kTag, "storage marker unreadable; preserving data: %s",
                 esp_err_to_name(read_result));
        return boot;
    }
    // Even a valid intent from this firmware must not erase a newer schema.
    if (generation_found && generation > kStorageSchemaGeneration) {
        boot.error = ESP_ERR_INVALID_STATE;
        ESP_LOGE(kTag, "future storage generation=%lu; preserving data",
                 static_cast<unsigned long>(generation));
        return boot;
    }
    StorageBootIntent intent;
    const auto intent_result = ReadStorageBootIntent(&intent);
    if (intent_result != ESP_OK || intent.repair.status.phase != StorageRepairPhase::kNone) {
        boot.error = intent_result != ESP_OK ? intent_result : ESP_ERR_INVALID_STATE;
        ESP_LOGE(kTag, "storage boot intent requires recovery; preserving media: %s",
                 esp_err_to_name(boot.error));
        return boot;
    }
    const bool pending = intent.reset_pending;
    auto& pending_id = intent.reset_id;

    if (!pending && IsCurrentSchema(generation_found, generation, reset_id_size)) {
        const esp_err_t spiffs_result = ValidateStorageSpiffs();
        if (spiffs_result != ESP_OK) {
            boot.error = spiffs_result;
            ESP_LOGE(
                kTag,
                "storage SPIFFS validation failed; business startup blocked: %s",
                esp_err_to_name(spiffs_result));
            return boot;
        }
        FormatResetId(reset_id, boot.reset_id, sizeof(boot.reset_id));
        boot.action = StorageSchemaBootAction::kReady;
        boot.error = ESP_OK;
        ESP_LOGI(
            kTag,
            "storage schema ready: generation=%lu reset_id=%s",
            static_cast<unsigned long>(generation),
            boot.reset_id);
        return boot;
    }

    if (!pending) {
        // Generation zero + complete old reset id is the previous firmware's
        // explicit factory-reset request. Old generations 1/2 are not consent.
        const bool legacy_reset = generation_found && generation == 0 &&
            reset_id_size == kResetIdBytes;
        esp_err_t authorization = ESP_ERR_INVALID_STATE;
        if (legacy_reset) {
            authorization = ESP_OK;
        } else if (!generation_found && reset_id_size == 0) {
            authorization = VerifyEmptyMedia();
        }
        if (authorization != ESP_OK) {
            boot.error = authorization;
            ESP_LOGE(kTag, "no authorized storage reset; preserving generation=%lu",
                     static_cast<unsigned long>(generation));
            return boot;
        }
        esp_fill_random(pending_id.data(), pending_id.size());
        const esp_err_t commit_result = CommitResetIntent(pending_id);
        if (commit_result != ESP_OK) {
            boot.error = commit_result;
            return boot;
        }
    }
    ESP_LOGW(kTag, "replaying authorized storage reset");
    const esp_err_t reset_result = PerformAuthorizedLocalReset(pending_id);
    if (reset_result != ESP_OK) {
        boot.error = reset_result;
        ESP_LOGE(
            kTag,
            "storage schema reset failed; business startup blocked: %s",
            esp_err_to_name(reset_result));
        return boot;
    }

    FormatResetId(pending_id, boot.reset_id, sizeof(boot.reset_id));
    boot.action = StorageSchemaBootAction::kRestartRequired;
    boot.error = ESP_OK;
    ESP_LOGW(
        kTag,
        "storage schema committed: generation=%lu reset_id=%s restart required",
        static_cast<unsigned long>(kStorageSchemaGeneration),
        boot.reset_id);
    return boot;
}

esp_err_t InvalidateStorageSchemaForFactoryReset()
{
    uint32_t generation = 0;
    bool found = false;
    ResetId reset_id = {};
    size_t reset_id_size = 0;
    ESP_RETURN_ON_ERROR(
        ReadSchemaMarker(&generation, &found, &reset_id, &reset_id_size),
        kTag, "read schema before factory reset");
    if (!IsCurrentSchema(found, generation, reset_id_size)) {
        return ESP_ERR_INVALID_STATE;
    }
    StorageBootIntent intent;
    ESP_RETURN_ON_ERROR(ReadStorageBootIntent(&intent), kTag, "read intent before factory reset");
    if (intent.repair.status.phase != StorageRepairPhase::kNone) return ESP_ERR_INVALID_STATE;
    if (intent.reset_pending) {
        return ESP_OK;
    }
    esp_fill_random(reset_id.data(), reset_id.size());
    return CommitResetIntent(reset_id);
}

esp_err_t InspectStorageRecovery(StorageRecoverySnapshot* snapshot)
{
    if (snapshot == nullptr) return ESP_ERR_INVALID_ARG;
    *snapshot = {};
    snapshot->error = ReadSchemaMarker(
        &snapshot->observed_generation, &snapshot->generation_found,
        &snapshot->reset_id, &snapshot->reset_id_size);
    if (snapshot->error != ESP_OK) return snapshot->error;
    if (snapshot->generation_found &&
        snapshot->observed_generation > kStorageSchemaGeneration) {
        snapshot->reset_policy = StorageRecoveryResetPolicy::kNewerFirmwareRequired;
        return ESP_OK;
    }
    StorageBootIntent intent;
    snapshot->error = ReadStorageBootIntent(&intent);
    if (snapshot->error != ESP_OK) {
        snapshot->repair.phase = StorageRepairPhase::kUnreadable;
        return snapshot->error;
    }
    const auto& repair = intent.repair;
    snapshot->repair = repair.status;
    if (repair.status.phase != StorageRepairPhase::kNone) {
        if (!IsCurrentSchema(snapshot->generation_found, snapshot->observed_generation,
                             snapshot->reset_id_size) || repair.storage_reset_id != snapshot->reset_id) {
            snapshot->repair = {StorageRepairPhase::kUnreadable};
            snapshot->error = ESP_ERR_INVALID_STATE;
        }
        return snapshot->error;
    }
    snapshot->pending_reset_id = intent.reset_id;
    snapshot->reset_policy = intent.reset_pending ? StorageRecoveryResetPolicy::kAlreadyPending
                                                  : StorageRecoveryResetPolicy::kAllowed;
    return ESP_OK;
}

StorageRecoveryResetResult AuthorizeStorageRecoveryReset(
    const StorageRecoverySnapshot& expected)
{
    StorageRecoveryResetResult result;
    if (expected.error != ESP_OK ||
        (expected.reset_policy != StorageRecoveryResetPolicy::kAllowed &&
         expected.reset_policy != StorageRecoveryResetPolicy::kAlreadyPending)) {
        result.error = ESP_ERR_INVALID_STATE;
        return result;
    }
    SleepLease lease = SleepLease::TryAcquire(
        SleepBlocker::kStorage, "storage-recovery-intent", __FILE__, __LINE__);
    if (!lease) {
        result.error = ESP_ERR_INVALID_STATE;
        return result;
    }
    StorageRecoverySnapshot current;
    result.error = InspectStorageRecovery(&current);
    if (result.error != ESP_OK) return result;
    if (current.reset_policy != expected.reset_policy ||
        current.generation_found != expected.generation_found ||
        current.observed_generation != expected.observed_generation ||
        current.reset_id_size != expected.reset_id_size ||
        current.reset_id != expected.reset_id ||
        current.pending_reset_id != expected.pending_reset_id) {
        result.error = ESP_ERR_INVALID_STATE;
        return result;
    }
    if (current.reset_policy == StorageRecoveryResetPolicy::kAlreadyPending) {
        result.error = ESP_OK;
        result.outcome = StorageRecoveryResetOutcome::kRecorded;
        return result;
    }
    ResetId reset_id = {};
    esp_fill_random(reset_id.data(), reset_id.size());
    result.error = CommitResetIntent(reset_id);
    result.outcome = result.error == ESP_OK ? StorageRecoveryResetOutcome::kRecorded
                                          : StorageRecoveryResetOutcome::kUncertain;
    return result;
}

}  // namespace wqn::runtime
