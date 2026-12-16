#include "services/storage_recovery_service.h"

#include <atomic>
#include <type_traits>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "psram_task_stack.h"
#include "runtime/recovery_candidate_stage.h"
#include "runtime/recovery_install_material.h"
#include "services/storage_service.h"
#include "storage.h"

namespace {
using namespace wqn;
using namespace wqn::services;
constexpr char kTag[] = "storage_recovery";
constexpr size_t kStackBytes = 8192;
constexpr int64_t kPlanIntakeUs = 60LL * 1000000;
constexpr int64_t kPlanReviewUs = 120LL * 1000000;
enum class State : uint8_t { kIdle, kFilling, kQueued, kRunning, kDone };
struct Request {
    uint32_t operation_id = 0;
    StorageRecoveryOperation operation = StorageRecoveryOperation::kInspect;
    runtime::StorageRecoverySnapshot expected;
    int64_t deadline_us = 0;
    std::array<uint8_t,32> install_sha{};
    runtime::StorageRepairStatus reviewed;
};
static_assert(std::is_trivially_copyable_v<Request>);
static_assert(std::is_trivially_copyable_v<StorageRecoveryResult>);
// These payloads must remain in internal static RAM: the coordinator stack may
// be in PSRAM, but NVS reads/writes execute on StorageService's internal stack.
Request g_request;
StorageRecoveryResult g_result;
StorageRecoveryExportResult g_last_logical_export;
StorageRecoveryVerificationPlan g_received_plan;
uint32_t g_plan_id = 0;
int64_t g_plan_expires_us = 0;
StorageRecoveryVerificationResult g_verification;
runtime::RecoveryCandidateStage g_staged_candidate;
runtime::RecoveryInstallPlan g_install_plan;
runtime::RecoveryInstallEvidence g_install_evidence;
uint32_t g_material_id = 0;
int64_t g_material_expires_us = 0;
std::array<uint8_t,32> g_preserved_install_sha;
struct {
    std::array<uint8_t,32> sha;
    runtime::StorageRepairStatus status;
} g_reviewed_install;
uint32_t g_install_review_id = 0;
int64_t g_install_review_expires_us = 0;
std::atomic<State> g_state{State::kIdle};
std::atomic<uint32_t> g_next_id{1};
std::atomic<uint32_t> g_active_export{0}, g_export_progress{0};
std::atomic<bool> g_export_cancelled{false};
std::atomic<uint32_t> g_active_read{0};
TaskHandle_t g_task = nullptr;
TaskHandle_t g_ui = nullptr;
StaticTask_t g_tcb;
StackType_t* g_stack = nullptr;
portMUX_TYPE g_start_lock = portMUX_INITIALIZER_UNLOCKED;
bool g_starting = false;
bool ExportCancelled(void*) { return g_export_cancelled.load(std::memory_order_acquire); }
bool ReadCancelled(void*) { return g_active_read.load(std::memory_order_acquire) == 0; }
void ExportProgress(uint32_t bytes, void*) { g_export_progress.store(bytes, std::memory_order_release); }
bool RequiresCandidate(const StorageRecoveryVerificationPlan& plan) {
    return plan.sessions>1 || plan.reconstructed;
}
bool HasCandidateFor(const StorageRecoveryVerificationPlan& plan) {
    if(plan.damaged.count)return false;
    const auto domain = plan.first.kind == RecoveryVerificationKind::kNote ?
        runtime::RecoveryCandidateDomain::kNote : runtime::RecoveryCandidateDomain::kWord;
    return g_staged_candidate.staged && g_staged_candidate.transfer.reconstructed==plan.reconstructed &&
        g_staged_candidate.candidate.domain == domain &&
        g_staged_candidate.source.capture_id == plan.first.capture_id &&
        g_staged_candidate.source_manifest_sha256 == plan.first.manifest_sha256 &&
        (!RequiresCandidate(plan) || (g_staged_candidate.candidate.manifest_sha256==plan.candidate_manifest_sha256 &&
            g_staged_candidate.transfer.files==plan.sessions+(plan.reconstructed?4:3)));
}

bool IsInstallMutation(StorageRecoveryOperation operation)
{
    return operation==StorageRecoveryOperation::kPublishInstall ||
        operation==StorageRecoveryOperation::kRollbackInstall ||
        operation==StorageRecoveryOperation::kFinishInstall;
}

esp_err_t PreviewInstallOnOwner()
{
    runtime::StorageRepairIntent intent;
    auto error=runtime::ReadStorageRepairIntent(&intent);
    if (error!=ESP_OK) return error;
    auto sha=g_preserved_install_sha;
    if (intent.status.phase!=runtime::StorageRepairPhase::kNone) {
        error=MountStorageForPendingRepairOnOwner();
        if (error!=ESP_OK) return error;
        sha=intent.install_plan_sha256;
    }
    return runtime::PreviewRecoveryInstallOnOwner(sha,{g_request.deadline_us},&g_result.install);
}

esp_err_t ApplyInstallOnOwner()
{
    runtime::StorageRepairIntent current;
    auto error=runtime::ReadStorageRepairIntent(&current);
    if (error!=ESP_OK) return error;
    const auto status=current.status;
    const auto reviewed=g_request.reviewed;
    if (status.phase!=reviewed.phase || status.published!=reviewed.published || status.restored!=reviewed.restored)
        return ESP_ERR_INVALID_STATE;
    const runtime::RecoveryCandidateBudget budget{g_request.deadline_us};
    auto action=runtime::RecoveryInstallAction::kPublish;
    if (g_request.operation==StorageRecoveryOperation::kRollbackInstall) action=runtime::RecoveryInstallAction::kRollback;
    if (g_request.operation==StorageRecoveryOperation::kFinishInstall) action=runtime::RecoveryInstallAction::kFinish;
    if (status.phase==runtime::StorageRepairPhase::kNone) {
        if (action!=runtime::RecoveryInstallAction::kPublish) return ESP_ERR_INVALID_STATE;
        error=runtime::AuthorizeRecoveryInstallOnOwner(g_request.install_sha,budget);
        if (error!=ESP_OK) return error;
    }
    return runtime::ExecuteRecoveryInstallOnOwner(g_request.install_sha,action,budget);
}

esp_err_t RunOnStorageOwner(void*)
{
    if (!IsStorageServiceTask()) return ESP_ERR_INVALID_STATE;
    runtime::StorageEvidenceBootContext boot;
    const esp_err_t admission = runtime::ReadStorageEvidenceBootContextOnOwner(&boot);
    if (admission != ESP_OK || (boot.preservation_only &&
        g_request.operation != StorageRecoveryOperation::kExportRaw)) {
        g_result.error = admission != ESP_OK ? admission : ESP_ERR_INVALID_STATE;
        g_result.snapshot.error = g_result.error;
        g_result.reset.error = g_result.error;
        return ESP_OK;
    }
    if (g_request.operation == StorageRecoveryOperation::kInspect) {
        g_result.error = runtime::InspectStorageRecovery(&g_result.snapshot);
        // Metadata diagnostics only; no reset-id bytes, credentials, paths or
        // business records. This serial output is available without networking.
        const auto& repair = g_result.snapshot.repair;
        ESP_LOGI(kTag, "diagnostic: error=%s marker=%u generation=%lu reset_id_bytes=%u policy=%u "
            "repair_phase=%u targets=%u published=%u restored=%u",
            esp_err_to_name(g_result.error), g_result.snapshot.generation_found ? 1u : 0u,
            static_cast<unsigned long>(g_result.snapshot.observed_generation),
            static_cast<unsigned>(g_result.snapshot.reset_id_size),
            static_cast<unsigned>(g_result.snapshot.reset_policy), static_cast<unsigned>(repair.phase),
            unsigned(repair.targets), unsigned(repair.published), unsigned(repair.restored));
    } else if (g_request.operation == StorageRecoveryOperation::kAuthorizeReset) {
        g_result.reset = runtime::AuthorizeStorageRecoveryReset(g_request.expected);
        g_result.error = g_result.reset.error;
    } else if (g_request.operation == StorageRecoveryOperation::kReceiveVerificationPlan) {
        g_result.error = ReceiveStorageRecoveryPlanOnOwner(g_last_logical_export, ReadCancelled,
            nullptr, g_request.deadline_us, &g_received_plan);
    } else if (g_request.operation == StorageRecoveryOperation::kReceiveCandidate) {
        g_result.error = ReceiveStorageRecoveryCandidateOnOwner(g_last_logical_export, ReadCancelled,
            nullptr, g_request.deadline_us, &g_staged_candidate, &g_result.candidate);
    } else if (g_request.operation == StorageRecoveryOperation::kPreserveInstallMaterial) {
        g_result.error = RecheckStorageRecoveryExportOnOwner(g_last_logical_export, ReadCancelled,
            nullptr, g_request.deadline_us);
        if (g_result.error == ESP_OK) {
            g_result.error = runtime::PreserveRecoveryInstallMaterialOnOwner(
                g_install_plan,g_staged_candidate,g_install_evidence,
                {g_request.deadline_us,ReadCancelled,nullptr});
            if (g_result.error==ESP_OK) g_preserved_install_sha=g_install_plan.sha256;
        }
    } else if (g_request.operation==StorageRecoveryOperation::kPreviewInstall || IsInstallMutation(g_request.operation)) {
        g_result.error=g_request.operation==StorageRecoveryOperation::kPreviewInstall?
            PreviewInstallOnOwner():ApplyInstallOnOwner();
        const auto inspected=runtime::InspectStorageRecovery(&g_result.snapshot);
        if (g_result.error==ESP_OK && inspected!=ESP_OK) g_result.error=inspected;
        const auto& repair=g_result.snapshot.repair;
        if (g_request.operation==StorageRecoveryOperation::kFinishInstall && inspected==ESP_OK &&
            repair.phase==runtime::StorageRepairPhase::kNone) g_preserved_install_sha={};
        ESP_LOGI(kTag,"repair operation=%u status=%s phase=%u published=%u/%u restored=%u/%u",
            unsigned(g_request.operation),esp_err_to_name(g_result.error),unsigned(repair.phase),
            unsigned(repair.published),unsigned(repair.targets),unsigned(repair.restored),unsigned(repair.targets));
    } else if (g_request.operation == StorageRecoveryOperation::kExportLogical ||
               g_request.operation == StorageRecoveryOperation::kExportRaw) {
        g_result.error = RunStorageRecoveryExportOnOwner(
            g_request.operation == StorageRecoveryOperation::kExportRaw ? StorageRecoveryExportKind::kRaw : StorageRecoveryExportKind::kLogical,
            ExportCancelled, nullptr, g_request.deadline_us, ExportProgress, &g_result.exported);
    } else {
        g_result.error = ESP_ERR_INVALID_ARG;
    }
    return ESP_OK;  // Transaction delivery succeeded; operation error is explicit.
}

void Coordinator(void*)
{
    while (true) {
        State expected = State::kQueued;
        if (!g_state.compare_exchange_strong(expected, State::kRunning,
                std::memory_order_acq_rel, std::memory_order_acquire)) {
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            continue;
        }
        g_result = {};
        g_result.operation_id = g_request.operation_id;
        g_result.operation = g_request.operation;
        if (g_request.operation == StorageRecoveryOperation::kVerifyHistory) {
            g_verification = {};
            g_install_plan.bytes = 0;
            const bool candidate=HasCandidateFor(g_received_plan);
            if (RequiresCandidate(g_received_plan)) {
                g_result.error = candidate ? RunStorageRecoveryVerificationBatch(g_received_plan, g_last_logical_export,
                    ReadCancelled, nullptr, g_request.deadline_us, &g_verification, g_staged_candidate,
                    &g_install_plan,&g_install_evidence) : ESP_ERR_INVALID_STATE;
            } else {
                auto request=g_received_plan.first;
                if(g_received_plan.damaged.count)request.damaged=&g_received_plan.damaged;
                g_result.error = RunStorageRecoveryVerification(request, g_last_logical_export,
                    ReadCancelled, nullptr, g_request.deadline_us, &g_verification,
                    candidate ? &g_staged_candidate : nullptr,&g_install_plan,&g_install_evidence);
            }
            g_received_plan.sessions = 0;
            if (g_active_read.exchange(0, std::memory_order_acq_rel) == 0 && g_verification.complete) {
                g_verification = {};
                g_result.error = ESP_ERR_INVALID_STATE;
            }
            g_verification.error = g_result.error;
            if (g_verification.complete && g_result.error==ESP_OK && g_verification.install_plan_error==ESP_OK &&
                g_install_plan.bytes && g_install_plan.sha256==g_verification.install_plan_sha256 &&
                g_install_evidence.Complete(g_verification.verified_sessions)) {
                g_material_id=g_result.operation_id;
                g_material_expires_us=esp_timer_get_time()+kPlanReviewUs;
            } else g_install_evidence={};
        } else {
            if (g_request.operation!=StorageRecoveryOperation::kPreserveInstallMaterial) g_install_evidence={};
            const esp_err_t delivery = ExecuteStorageTransactionNamed(
                RunOnStorageOwner, nullptr, "boot-storage-recovery");
            if (delivery != ESP_OK) {
                g_result.error = delivery;
                g_result.reset.error = delivery;
                g_result.snapshot.error = delivery;
            }
            if (g_request.operation == StorageRecoveryOperation::kExportLogical)
                g_last_logical_export = g_result.exported;
            if (g_request.operation==StorageRecoveryOperation::kPreviewInstall && g_result.error==ESP_OK) {
                g_reviewed_install={g_result.install.sha256,g_result.install.status};
                g_install_review_id=g_result.operation_id;
                g_install_review_expires_us=esp_timer_get_time()+kPlanReviewUs;
            }
            if (g_request.operation == StorageRecoveryOperation::kReceiveCandidate ||
                g_request.operation == StorageRecoveryOperation::kPreserveInstallMaterial)
                g_active_read.store(0, std::memory_order_release);
            if (g_request.operation==StorageRecoveryOperation::kPreserveInstallMaterial) g_install_evidence={};
            if (g_request.operation == StorageRecoveryOperation::kReceiveVerificationPlan) {
                if (g_active_read.exchange(0, std::memory_order_acq_rel) == 0 && g_result.error == ESP_OK)
                    g_result.error = ESP_ERR_INVALID_STATE;
                if (g_result.error == ESP_OK) {
                    g_plan_id = g_request.operation_id;
                    g_plan_expires_us = esp_timer_get_time() + kPlanReviewUs;
                } else g_received_plan.sessions = 0;
            }
        }
        g_request = {};
        g_state.store(State::kDone, std::memory_order_release);
        xTaskNotifyGive(g_ui);
    }
}

bool Submit(StorageRecoveryOperation operation,
            const runtime::StorageRecoverySnapshot& snapshot, uint32_t* operation_id,
            uint32_t plan_id = 0, const std::array<uint8_t,32>* material_sha = nullptr)
{
    if (operation_id == nullptr) return false;
    taskENTER_CRITICAL(&g_start_lock);
    const TaskHandle_t task = g_task;
    taskEXIT_CRITICAL(&g_start_lock);
    if (task == nullptr) return false;
    State expected = State::kIdle;
    if (!g_state.compare_exchange_strong(expected, State::kFilling,
            std::memory_order_acq_rel, std::memory_order_acquire)) return false;
    const bool verify = operation == StorageRecoveryOperation::kVerifyHistory;
    const bool preserve = operation == StorageRecoveryOperation::kPreserveInstallMaterial;
    const auto now = esp_timer_get_time();
    if (verify && (plan_id == 0 || plan_id != g_plan_id || now >= g_plan_expires_us ||
        g_received_plan.sessions==0 || (RequiresCandidate(g_received_plan) && !HasCandidateFor(g_received_plan)))) {
        g_state.store(State::kIdle, std::memory_order_release);
        return false;
    }
    if (preserve && (!material_sha || plan_id==0 || plan_id!=g_material_id ||
        now>=g_material_expires_us || *material_sha!=g_install_plan.sha256)) {
        g_state.store(State::kIdle, std::memory_order_release);
        return false;
    }
    const bool install=IsInstallMutation(operation);
    if (install && (!plan_id || plan_id!=g_install_review_id || now>=g_install_review_expires_us)) {
        g_state.store(State::kIdle,std::memory_order_release);
        return false;
    }
    uint32_t id = g_next_id.fetch_add(1, std::memory_order_relaxed);
    if (id == 0) id = g_next_id.fetch_add(1, std::memory_order_relaxed);
    g_request = {id,operation,snapshot,0,{},{}};
    if (install) {
        g_request.install_sha=g_reviewed_install.sha;
        g_request.reviewed=g_reviewed_install.status;
    }
    g_install_review_id=0;
    g_plan_id = 0;
    g_material_id = 0;
    if (!preserve) g_install_plan.bytes = 0;
    if (!verify) g_received_plan.sessions = 0;
    const bool export_operation = operation == StorageRecoveryOperation::kExportLogical || operation == StorageRecoveryOperation::kExportRaw;
    g_export_progress.store(0, std::memory_order_relaxed);
    g_export_cancelled.store(false, std::memory_order_relaxed);
    g_active_export.store(export_operation ? id : 0, std::memory_order_release);
    const bool plan_receive = operation == StorageRecoveryOperation::kReceiveVerificationPlan;
    const bool candidate_receive = operation == StorageRecoveryOperation::kReceiveCandidate;
    g_active_read.store(verify || preserve || plan_receive || candidate_receive ? id : 0, std::memory_order_release);
    if (export_operation || candidate_receive) g_request.deadline_us = now + 30LL*60*1000000;
    if (verify || preserve || install || operation==StorageRecoveryOperation::kPreviewInstall)
        g_request.deadline_us = now + 90LL*1000000;
    if (plan_receive) g_request.deadline_us = now + kPlanIntakeUs;
    *operation_id = id;
    g_state.store(State::kQueued, std::memory_order_release);
    xTaskNotifyGive(task);
    return true;
}
}  // namespace

namespace wqn::services {
esp_err_t StartStorageRecoveryService(TaskHandle_t ui_task)
{
    if (ui_task == nullptr) return ESP_ERR_INVALID_ARG;
    taskENTER_CRITICAL(&g_start_lock);
    if (g_task != nullptr || g_starting) {
        const esp_err_t result = g_task != nullptr && g_ui == ui_task
            ? ESP_OK : ESP_ERR_INVALID_STATE;
        taskEXIT_CRITICAL(&g_start_lock);
        return result;
    }
    g_starting = true;
    taskEXIT_CRITICAL(&g_start_lock);
    esp_err_t error = StartStorageService();
    TaskHandle_t created = nullptr;
    if (error == ESP_OK) {
        g_stack = AllocTaskStack(kStackBytes, "storage-recovery", nullptr);
        if (g_stack == nullptr) error = ESP_ERR_NO_MEM;
    }
    if (error == ESP_OK) {
        g_ui = ui_task;
        created = xTaskCreateStatic(Coordinator, "wqn_recovery", TaskStackWords(kStackBytes),
            nullptr, 4, g_stack, &g_tcb);
        if (created == nullptr) error = ESP_ERR_NO_MEM;
    }
    if (error != ESP_OK) {
        if (g_stack != nullptr) heap_caps_free(g_stack);
        g_stack = nullptr;
        g_ui = nullptr;
    }
    taskENTER_CRITICAL(&g_start_lock);
    g_task = created;
    g_starting = false;
    taskEXIT_CRITICAL(&g_start_lock);
    return error;
}

bool SubmitStorageRecoveryInspect(uint32_t* operation_id)
{
    return Submit(StorageRecoveryOperation::kInspect, {}, operation_id);
}
bool SubmitStorageRecoveryReset(
    const runtime::StorageRecoverySnapshot& expected, uint32_t* operation_id)
{
    return Submit(StorageRecoveryOperation::kAuthorizeReset, expected, operation_id);
}
bool SubmitStorageRecoveryExport(StorageRecoveryExportKind kind, bool confirmed, uint32_t* id)
{
    if (!confirmed || (kind != StorageRecoveryExportKind::kRaw && kind != StorageRecoveryExportKind::kLogical)) return false;
    return Submit(kind == StorageRecoveryExportKind::kRaw ? StorageRecoveryOperation::kExportRaw :
                  StorageRecoveryOperation::kExportLogical, {}, id);
}
bool CancelStorageRecoveryExport(uint32_t id)
{
    if (id == 0 || g_active_export.load(std::memory_order_acquire) != id) return false;
    const State state = g_state.load(std::memory_order_acquire);
    if (state != State::kQueued && state != State::kRunning) return false;
    g_export_cancelled.store(true, std::memory_order_release);
    return true;
}
bool ReadStorageRecoveryExportProgress(uint32_t id, uint32_t* bytes)
{
    if (bytes == nullptr || id == 0 || g_active_export.load(std::memory_order_acquire) != id) return false;
    *bytes = g_export_progress.load(std::memory_order_acquire); return true;
}
bool SubmitStorageRecoveryPlanReceive(bool confirmed, uint32_t* id)
{
    return confirmed && Submit(StorageRecoveryOperation::kReceiveVerificationPlan, {}, id);
}
bool ReadStorageRecoveryPlan(uint32_t id, StorageRecoveryPlanSummary* output)
{
    if (!output || id == 0 || g_state.load(std::memory_order_acquire) != State::kDone ||
        g_result.operation != StorageRecoveryOperation::kReceiveVerificationPlan ||
        g_result.operation_id != id || g_plan_id != id) return false;
    *output = {};
    output->sessions = g_received_plan.sessions;
    output->journal_role = g_received_plan.first.journal.role;
    output->review_candidate_journal = HasCandidateFor(g_received_plan);
    output->reconstructed = g_received_plan.reconstructed;
    output->damaged_observations = g_received_plan.damaged.count;
    for (uint8_t i=0;i<output->sessions;++i) {
        const auto& session=g_received_plan.Session(i);
        auto& target=i==0 ? static_cast<StorageRecoveryPlanSessionSummary&>(*output) : output->remaining[i-1];
        target={session.kind,session.mode,session.expected_session_id};
    }
    return true;
}
bool SubmitStorageRecoveryVerification(uint32_t plan_id, bool confirmed, uint32_t* id)
{
    return confirmed && Submit(StorageRecoveryOperation::kVerifyHistory, {}, id, plan_id);
}
bool SubmitStorageRecoveryCandidateReceive(bool confirmed, uint32_t* id)
{
    return confirmed && Submit(StorageRecoveryOperation::kReceiveCandidate, {}, id);
}
bool SubmitStorageRecoveryMaterialPreserve(uint32_t verification_id,
    const std::array<uint8_t,32>& sha, bool confirmed, uint32_t* id)
{
    return confirmed && Submit(StorageRecoveryOperation::kPreserveInstallMaterial,{},id,verification_id,&sha);
}
bool SubmitStorageRecoveryInstallPreview(uint32_t* id)
{
    return Submit(StorageRecoveryOperation::kPreviewInstall,{},id);
}
bool SubmitStorageRecoveryInstall(uint32_t review_id,runtime::RecoveryInstallAction action,bool confirmed,uint32_t* id)
{
    if (!confirmed) return false;
    auto operation=StorageRecoveryOperation::kPublishInstall;
    switch (action) {
    case runtime::RecoveryInstallAction::kPublish: break;
    case runtime::RecoveryInstallAction::kRollback: operation=StorageRecoveryOperation::kRollbackInstall; break;
    case runtime::RecoveryInstallAction::kFinish: operation=StorageRecoveryOperation::kFinishInstall; break;
    default: return false;
    }
    return Submit(operation,{},id,review_id);
}
bool CancelStorageRecoveryRead(uint32_t id)
{
    if (id == 0) return false;
    const auto state = g_state.load(std::memory_order_acquire);
    if (state != State::kQueued && state != State::kRunning) return false;
    // Mark this exact operation as cancelled in one atomic step.
    return g_active_read.compare_exchange_strong(id, 0, std::memory_order_acq_rel);
}
bool ReadStorageRecoveryVerificationResult(uint32_t id, StorageRecoveryVerificationResult* output)
{
    if (!output || id == 0 || g_state.load(std::memory_order_acquire) != State::kDone ||
        g_result.operation != StorageRecoveryOperation::kVerifyHistory || g_result.operation_id != id) return false;
    *output = g_verification;
    return true;
}
bool ReadStorageRecoveryResult(StorageRecoveryResult* result)
{
    if (result == nullptr || g_state.load(std::memory_order_acquire) != State::kDone) return false;
    *result = g_result;
    return true;
}
bool AcknowledgeStorageRecoveryResult(uint32_t operation_id)
{
    if (g_state.load(std::memory_order_acquire) != State::kDone ||
        operation_id == 0 || g_result.operation_id != operation_id) return false;
    g_result = {};
    g_verification = {};
    g_active_export.store(0, std::memory_order_release);
    g_active_read.store(0, std::memory_order_release);
    g_state.store(State::kIdle, std::memory_order_release);
    return true;
}
}  // namespace wqn::services
