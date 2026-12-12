#include "runtime/recovery_word_context.h"
#include "device_protocol/word_edition.h"
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <sys/stat.h>
#include "esp_timer.h"
#include "esp_spiffs.h"
#include "mbedtls/sha256.h"
#include "runtime/storage_evidence.h"
#include "runtime/storage_schema.h"
#include "runtime/storage_temp_file_lease.h"
#include "runtime/pack_stream_path_lease.h"
#include "services/storage_service.h"

namespace wqn::runtime {
namespace {
using WordMode = protocol::word_study_v1::Mode;
static_assert(static_cast<unsigned>(WordMode::kSequential) == 0 && static_cast<unsigned>(WordMode::kRandom) == 1 &&
    static_cast<unsigned>(WordMode::kDictionary) == 2 && static_cast<unsigned>(WordMode::kReview) == 3 &&
    static_cast<unsigned>(WordMode::kIntake) == 4 && static_cast<unsigned>(WordMode::kShuffle) == 5 &&
    static_cast<unsigned>(WordMode::kMistakes) == 6, "Keep NVS/legacy mode slots aligned with retained sessions");
std::atomic_flag g_inspecting = ATOMIC_FLAG_INIT;
struct Release { ~Release() { g_inspecting.clear(std::memory_order_release); } };
esp_err_t Check(const RecoveryWordContextBudget& budget) {
    if (budget.cancelled != nullptr && budget.cancelled(budget.context)) return ESP_ERR_INVALID_STATE;
    return esp_timer_get_time() >= budget.deadline_us ? ESP_ERR_TIMEOUT : ESP_OK;
}
// Fixed layout, field-by-field encoding: never hash C padding or pointer bytes.
esp_err_t Fingerprint(const RecoveryWordContextBinding& binding, const RecoveryWordContext& context,
    std::array<uint8_t, 32>* output)
{
    mbedtls_sha256_context hash;
    mbedtls_sha256_init(&hash);
    int error = mbedtls_sha256_starts(&hash, 0);
    const auto bytes = [&](const void* p, size_t n) {
        if (error == 0) error = mbedtls_sha256_update(&hash, static_cast<const uint8_t*>(p), n);
    };
    const auto number = [&](uint64_t n) {
        uint8_t raw[8];
        for (unsigned i = 0; i < 8; ++i) raw[i] = n >> (8*i);
        bytes(raw, sizeof(raw));
    };
    constexpr char tag[] = "WQN-R08-WORD-CONTEXT-1";
    bytes(tag, sizeof(tag)-1); number(static_cast<uint8_t>(binding.mode));
    bytes(binding.session_id.data(), binding.session_id.size()); number(binding.scope_generation);
    number(context.nvs.namespace_found); number(context.nvs.scope_found);
    number(context.nvs.committed_scope_generation);
    number(context.nvs.cached_scope_generation_before); number(context.nvs.cached_scope_generation_after);
    number(context.nvs.pending_marker_found); number(context.nvs.pending_marker_bytes);
    for (const auto& cursor : context.nvs.cursors) {
        number(cursor.found); number(cursor.stored_bytes); number(cursor.copied_bytes);
        bytes(cursor.bytes.data(), cursor.bytes.size());
    }
    number(context.legacy_checked); number(context.legacy_found);
    bytes(context.legacy_bytes.data(), context.legacy_bytes.size());
    if (error == 0) error = mbedtls_sha256_finish(&hash, output->data());
    mbedtls_sha256_free(&hash);
    return error == 0 ? ESP_OK : ESP_FAIL;
}
esp_err_t ReadLegacy(size_t mode, RecoveryWordContext* output)
{
#if CONFIG_WQN_WORD_LANGUAGE_JAPANESE
    constexpr const char* paths[] = {"/storage/wjq.cur", "/storage/wjr.cur", "/storage/wjd.cur", "/storage/wjv.cur",
        "/storage/wji.cur", "/storage/wjh.cur", "/storage/wjm.cur"};
#else
    constexpr const char* paths[] = {"/storage/wsq.cur", "/storage/wsr.cur", "/storage/wsd.cur", "/storage/wsv.cur",
        "/storage/wsi.cur", "/storage/wsh.cur", "/storage/wsm.cur"};
#endif
    output->legacy_checked = true;
    struct stat status{};
    if (stat(paths[mode], &status) != 0) return errno == ENOENT ? ESP_OK : ESP_FAIL;
    if (!S_ISREG(status.st_mode) || status.st_size != static_cast<off_t>(output->legacy_bytes.size()))
        return ESP_ERR_INVALID_SIZE;
    FILE* file = std::fopen(paths[mode], "rb");
    // A previously observed file disappearing is drift, not proven absence.
    if (file == nullptr) return errno == ENOMEM ? ESP_ERR_NO_MEM : ESP_FAIL;
    std::array<uint8_t, 52> raw{}; // Flash/VFS destinations stay on the internal owner stack.
    const size_t got = std::fread(raw.data(), 1, raw.size(), file);
    const int trailing = std::fgetc(file);
    const bool error = std::ferror(file) != 0;
    const bool closed = std::fclose(file) == 0;
    if (error || !closed) return ESP_FAIL;
    if (got != raw.size() || trailing != EOF) return ESP_ERR_INVALID_SIZE;
    output->legacy_bytes = raw; output->legacy_found = true;
    return ESP_OK;
}
}
esp_err_t InspectRecoveryWordContextOnOwner(const RecoveryWordContextBinding& binding,
    const RecoveryWordContextBudget& budget, RecoveryWordContext* output)
{
    if (output == nullptr) return ESP_ERR_INVALID_ARG;
    if (g_inspecting.test_and_set(std::memory_order_acquire)) return ESP_ERR_INVALID_STATE;
    Release release;
    const RecoveryWordContextBinding retained_binding = binding;
    const RecoveryWordContextBudget retained_budget = budget;
    *output = {};
    const auto fail = [&](esp_err_t error) {
        output->pause_and_generation_complete = false; output->fingerprint = {};
        output->overlay_present = output->paused = false; output->pause_source = RecoveryWordPauseSource::kSnapshot;
        output->observed_cursor_session_id = {}; return output->error = error;
    };
    const unsigned mode = static_cast<unsigned>(retained_binding.mode);
    if (mode >= 7 || !IsRetainedWordSessionId(retained_binding.session_id) || retained_budget.deadline_us <= 0)
        return fail(ESP_ERR_INVALID_ARG);
    if (!services::IsStorageServiceTask()) return fail(ESP_ERR_INVALID_STATE);
    esp_err_t error = Check(retained_budget); if (error != ESP_OK) return fail(error);
    StorageEvidenceBootContext boot;
    if (ReadStorageEvidenceBootContextOnOwner(&boot) != ESP_OK || boot.preservation_only ||
        boot.observed_generation != kStorageSchemaGeneration || !esp_spiffs_mounted("storage") ||
        HasActiveStorageTempFileLease() || HasActivePackStreamPath()) return fail(ESP_ERR_INVALID_STATE);
    error = InspectWordRecoveryNvsOnStorageOwner(&output->nvs);
    if (error != ESP_OK) return fail(error);
    error = Check(retained_budget); if (error != ESP_OK) return fail(error);
    if (!output->nvs.read_complete || !output->nvs.namespace_found || !output->nvs.scope_found ||
        output->nvs.committed_scope_generation > UINT32_MAX ||
        output->nvs.committed_scope_generation != retained_binding.scope_generation || output->nvs.pending_marker_found)
        return fail(ESP_ERR_INVALID_STATE);
    RetainedWordCursor selected;
    for (size_t i = 0; i < output->nvs.cursors.size(); ++i) {
        const auto& raw = output->nvs.cursors[i];
        if (!raw.found) continue;
        if (raw.stored_bytes != raw.copied_bytes || raw.copied_bytes > raw.bytes.size()) return fail(ESP_ERR_INVALID_SIZE);
        RetainedWordCursor decoded;
        error = DecodeRetainedWordCursor(raw.bytes.data(), raw.copied_bytes, &decoded);
        if (error != ESP_OK) return fail(error);
        if (i == mode) selected = decoded;
    }
    if (output->nvs.cursors[mode].found) {
        output->pause_source = selected.session_id == retained_binding.session_id ? RecoveryWordPauseSource::kNvs : RecoveryWordPauseSource::kStaleNvs;
    } else {
        error = Check(retained_budget); if (error != ESP_OK) return fail(error);
        error = ReadLegacy(mode, output); if (error != ESP_OK) return fail(error);
        error = Check(retained_budget); if (error != ESP_OK) return fail(error);
        if (output->legacy_found) {
            error = DecodeRetainedWordCursor(output->legacy_bytes.data(), output->legacy_bytes.size(), &selected);
            if (error != ESP_OK) return fail(error);
            output->pause_source = selected.session_id == retained_binding.session_id ? RecoveryWordPauseSource::kLegacy : RecoveryWordPauseSource::kStaleLegacy;
        }
    }
    output->overlay_present = output->pause_source == RecoveryWordPauseSource::kNvs || output->pause_source == RecoveryWordPauseSource::kLegacy;
    if (output->overlay_present) output->paused = selected.paused;
    output->observed_cursor_session_id = selected.session_id;
    error = Fingerprint(retained_binding, *output, &output->fingerprint); if (error != ESP_OK) return fail(error);
    error = Check(retained_budget); if (error != ESP_OK) return fail(error);
    output->pause_and_generation_complete = true; return output->error = ESP_OK;
}
} // namespace wqn::runtime
