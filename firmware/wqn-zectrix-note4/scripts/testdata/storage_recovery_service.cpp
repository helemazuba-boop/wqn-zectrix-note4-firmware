#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <thread>
#include "services/storage_recovery_service.h"
#include "runtime/recovery_install_material.h"
#include "runtime/recovery_candidate_stage.h"
#include "services/storage_service.h"
#include "psram_task_stack.h"
using namespace wqn;
using namespace wqn::runtime;
using namespace wqn::services;
std::atomic<unsigned> checks{0}, failures{0};
#define CHECK(x) do { ++checks; if (!(x)) { ++failures; std::printf("FAIL recovery-service:%d: %s\n", __LINE__, #x); } } while (false)
struct Task {
    std::mutex mutex;
    std::condition_variable cv;
    unsigned notifications = 0;
    bool stop = false;
    std::thread thread;
} task;
struct Stop {};
thread_local bool storage_owner = false;
std::mutex owner_mutex;
std::condition_variable owner_cv;
bool block_owner = false;
std::atomic<unsigned> owner_entered{0}, inspect_calls{0}, reset_calls{0}, ui_notifications{0};
std::atomic<bool> wrong_owner{false};
int start_error = ESP_OK, delivery_error = ESP_OK;
bool fail_alloc = false, fail_create = false, preservation_only = false;
unsigned allocations = 0, frees = 0;
bool block_verification = false, word_batch = false;
std::atomic<unsigned> verification_entered{0};
std::atomic<int64_t> service_now{1000000};
void* allocation = nullptr;
void* ui = reinterpret_cast<void*>(1);
StorageRecoverySnapshot returned_snapshot;
StorageRecoverySnapshot observed_expected;
StorageRecoveryResetResult returned_reset;
StorageRepairIntent install_intent;
unsigned install_mounts=0, install_writes=0;
int64_t esp_timer_get_time() { return service_now.load(); }
void HostLog(const char*, const char*, ...) {}
namespace wqn {
esp_err_t MountStorageForPendingRepairOnOwner() {
    CHECK(storage_owner && install_intent.status.phase!=StorageRepairPhase::kNone);
    ++install_mounts;
    return ESP_OK;
}
StackType_t* AllocTaskStack(size_t bytes, const char*, bool*) {
    if (fail_alloc) return nullptr;
    CHECK(bytes == 8192); ++allocations;
    allocation = std::malloc(bytes); return static_cast<StackType_t*>(allocation);
}
}
void* heap_caps_malloc(size_t bytes,unsigned) { return std::malloc(bytes); }
void heap_caps_free(void* pointer) {
    if (pointer==allocation) { ++frees; allocation=nullptr; }
    std::free(pointer);
}
TaskHandle_t xTaskCreateStatic(void(*entry)(void*), const char*, uint32_t depth, void* arg,
                             unsigned, StackType_t* stack, StaticTask_t*) {
    CHECK(depth == 8192/sizeof(StackType_t) && stack == allocation);
    if (fail_create) return nullptr;
    task.thread = std::thread([=] { try { entry(arg); } catch (const Stop&) {} });
    return &task;
}
uint32_t ulTaskNotifyTake(int clear, TickType_t ticks) {
    CHECK(clear == pdTRUE && ticks == portMAX_DELAY);
    std::unique_lock<std::mutex> lock(task.mutex);
    task.cv.wait(lock, [] { return task.notifications != 0 || task.stop; });
    if (task.stop) throw Stop{};
    const auto count = task.notifications; task.notifications = 0; return count;
}
int xTaskNotifyGive(TaskHandle_t target) {
    if (target == ui) { ui_notifications.fetch_add(1); return pdTRUE; }
    if (target != &task) std::abort();
    std::lock_guard<std::mutex> lock(task.mutex); ++task.notifications; task.cv.notify_all(); return pdTRUE;
}
namespace wqn::services {
esp_err_t RunStorageRecoveryExportOnOwner(StorageRecoveryExportKind kind, bool(*cancelled)(void*), void* context,
    int64_t deadline, void(*progress)(uint32_t,void*), StorageRecoveryExportResult* result) {
    CHECK(storage_owner && deadline == 1801000000LL);
    CHECK(kind == StorageRecoveryExportKind::kRaw || kind == StorageRecoveryExportKind::kLogical);
    progress(1234, context); result->persisted_data_bytes = 1234;
    if (cancelled(context)) return result->error = ESP_ERR_INVALID_STATE;
    result->capture_id[0] = kind == StorageRecoveryExportKind::kLogical ? 11 : 12;
    result->manifest_sha256[0] = 42;
    result->logical_manifest_verified = kind == StorageRecoveryExportKind::kLogical;
    result->source_complete = result->commit_acknowledged = true;
    result->identity_available = true;
    result->source_error = result->transfer_error = ESP_OK;
    return result->error = ESP_OK;
}
esp_err_t ReceiveStorageRecoveryPlanOnOwner(const StorageRecoveryExportResult& exported,
    bool(*cancelled)(void*), void* context, int64_t deadline, StorageRecoveryVerificationPlan* plan) {
    CHECK(storage_owner && deadline == esp_timer_get_time()+60000000 && !cancelled(context));
    if (!exported.logical_manifest_verified) return ESP_ERR_INVALID_STATE;
    plan->sessions=1;
    auto* result=&plan->first;
    result->kind = RecoveryVerificationKind::kNote;
    result->mode = 1;
    result->expected_session_id[0] = '1';
    result->journal.role = wqn::runtime::RecoveryJournalCopyRole::kInterrupted;
    result->capture_id = exported.capture_id;
    result->manifest_sha256 = exported.manifest_sha256;
    if (word_batch) {
        result->kind=RecoveryVerificationKind::kServerWord;
        result->mode=0;
        auto second=*result;
        second.mode=2;
        second.expected_session_id[0]='2';
        CHECK(plan->Add(second));
        plan->candidate_manifest_sha256[0]=0x51;
    }
    return ESP_OK;
}
esp_err_t RunStorageRecoveryVerification(const StorageRecoveryVerificationRequest& request,
    const StorageRecoveryExportResult& exported, bool(*cancelled)(void*), void* context,
    int64_t deadline, StorageRecoveryVerificationResult* result,const wqn::runtime::RecoveryCandidateStage* candidate,
    wqn::runtime::RecoveryInstallPlan* material, wqn::runtime::RecoveryInstallEvidence* proof) {
    CHECK(!storage_owner && deadline == 91000000LL);
    CHECK(candidate && candidate->staged && candidate->source.capture_id == request.capture_id);
    verification_entered.fetch_add(1);
    std::unique_lock<std::mutex> lock(owner_mutex);
    owner_cv.wait(lock, [] { return !block_verification; });
    CHECK(request.capture_id[0] == 11 && request.manifest_sha256[0] == 42);
    CHECK(request.kind == RecoveryVerificationKind::kNote && request.mode == 1 && request.expected_session_id[0] == '1');
    CHECK(request.journal.role == wqn::runtime::RecoveryJournalCopyRole::kInterrupted);
    if (exported.capture_id != request.capture_id || exported.manifest_sha256 != request.manifest_sha256 ||
        !exported.logical_manifest_verified) return ESP_ERR_INVALID_STATE;
    result->complete = true;
    result->phase = RecoveryVerificationPhase::kComplete;
    result->manifest_sha256 = exported.manifest_sha256;
    result->install_plan_error=ESP_OK;
    result->install_targets=2;
    result->verified_sessions=1;
    result->install_plan_sha256.fill(0xab);
    CHECK(material!=nullptr);
    material->bytes=1;
    material->sha256=result->install_plan_sha256;
    *proof={};
    CHECK(proof->BeginSession(0,1)==ESP_OK &&
        proof->Append(0,2,true,"bbbbbbbb-1111-2222-3333-444444444444")==ESP_OK);
    // Return successful work even if cancelled to exercise the race at the
    // coordinator's publication boundary.
    if (cancelled(context)) result->found_receipts = 123;
    return ESP_OK;
}
esp_err_t RunStorageRecoveryVerificationBatch(const StorageRecoveryVerificationPlan& plan,
    const StorageRecoveryExportResult& exported, bool(*cancelled)(void*), void* context, int64_t deadline,
    StorageRecoveryVerificationResult* result,const wqn::runtime::RecoveryCandidateStage& stage,
    wqn::runtime::RecoveryInstallPlan*,wqn::runtime::RecoveryInstallEvidence*) {
    CHECK(!storage_owner && !cancelled(context) && deadline==91000000LL);
    CHECK(plan.sessions==2 && plan.Session(0).mode==0 && plan.Session(1).mode==2);
    CHECK(plan.Request(1).journal.role==wqn::runtime::RecoveryJournalCopyRole::kInterrupted &&
        stage.source_manifest_sha256==exported.manifest_sha256 &&
        stage.candidate.manifest_sha256==plan.candidate_manifest_sha256);
    verification_entered.fetch_add(1);
    result->complete=true;
    result->verified_sessions=2;
    result->phase=RecoveryVerificationPhase::kComplete;
    return ESP_OK;
}
esp_err_t RecheckStorageRecoveryExportOnOwner(const StorageRecoveryExportResult& record,
    bool (*cancelled)(void*),void* context,int64_t deadline) {
    CHECK(storage_owner && record.logical_manifest_verified && deadline==91000000LL);
    return cancelled(context)?ESP_ERR_INVALID_STATE:ESP_OK;
}
esp_err_t ReceiveStorageRecoveryCandidateOnOwner(const StorageRecoveryExportResult& exported,
    bool (*cancelled)(void*),void* context,int64_t deadline,wqn::runtime::RecoveryCandidateStage* stage,
    StorageRecoveryCandidateSummary* summary) {
    CHECK(storage_owner && deadline == esp_timer_get_time()+1800000000LL && !cancelled(context));
    if (!exported.logical_manifest_verified) return ESP_ERR_INVALID_STATE;
    CHECK(exported.capture_id[0] == 11 && exported.manifest_sha256[0] == 42);
    stage->staged = true;
    stage->source.capture_id = exported.capture_id;
    stage->source_manifest_sha256 = exported.manifest_sha256;
    stage->candidate.domain = word_batch ? wqn::runtime::RecoveryCandidateDomain::kWord :
        wqn::runtime::RecoveryCandidateDomain::kNote;
    stage->candidate.manifest_sha256[0]=word_batch?0x51:0;
    stage->transfer.files=word_batch?5:4;
    *summary = {1438,stage->transfer.files,true,true};
    return ESP_OK;
}
esp_err_t StartStorageService() { return start_error; }
bool IsStorageServiceTask() { return storage_owner; }
esp_err_t ExecuteStorageTransactionNamed(StorageTransaction transaction, void* context, const char*) {
    owner_entered.fetch_add(1);
    std::unique_lock<std::mutex> lock(owner_mutex);
    owner_cv.wait(lock, [] { return !block_owner; });
    if (delivery_error != ESP_OK) return delivery_error;
    storage_owner = true;
    const auto result = transaction(context);
    storage_owner = false;
    return result;
}
}
namespace wqn::runtime {
esp_err_t PreserveRecoveryInstallMaterialOnOwner(const RecoveryInstallPlan& plan,
    const RecoveryCandidateStage& candidate,const RecoveryInstallEvidence& proof,const RecoveryCandidateBudget& budget) {
    CHECK(storage_owner && plan.bytes==1 && plan.sha256[31]==0xab && candidate.staged);
    CHECK(budget.deadline_us==91000000LL && !budget.cancelled(budget.context));
    CHECK(proof.Complete(1) && proof.count(0)==1);
    return ESP_OK;
}
esp_err_t ReadStorageRepairIntent(StorageRepairIntent* intent) {
    CHECK(storage_owner);
    *intent=install_intent;
    return ESP_OK;
}
esp_err_t PreviewRecoveryInstallOnOwner(const std::array<uint8_t,32>& sha,const RecoveryCandidateBudget& budget,
    RecoveryInstallSummary* summary) {
    CHECK(storage_owner && sha[31]==0xab && budget.deadline_us==esp_timer_get_time()+90000000);
    summary->sha256=sha;
    summary->status=install_intent.status;
    summary->status.targets=2;
    return ESP_OK;
}
esp_err_t AuthorizeRecoveryInstallOnOwner(const std::array<uint8_t,32>& sha,const RecoveryCandidateBudget&) {
    CHECK(storage_owner && sha[31]==0xab && install_intent.status.phase==StorageRepairPhase::kNone);
    install_intent.install_plan_sha256=sha;
    install_intent.status={StorageRepairPhase::kAuthorized,2,0,0};
    return ESP_OK;
}
esp_err_t ExecuteRecoveryInstallOnOwner(const std::array<uint8_t,32>& sha,RecoveryInstallAction action,
    const RecoveryCandidateBudget&) {
    CHECK(storage_owner && sha==install_intent.install_plan_sha256 && !preservation_only);
    ++install_writes;
    if (action==RecoveryInstallAction::kPublish) install_intent.status={StorageRepairPhase::kPublished,2,2,0};
    if (action==RecoveryInstallAction::kFinish) install_intent={};
    returned_snapshot.repair=install_intent.status;
    return ESP_OK;
}
esp_err_t ReadStorageEvidenceBootContextOnOwner(StorageEvidenceBootContext* out) {
    CHECK(storage_owner); out->preservation_only = preservation_only; return ESP_OK;
}
esp_err_t InspectStorageRecovery(StorageRecoverySnapshot* out) {
    if (!storage_owner) wrong_owner.store(true);
    inspect_calls.fetch_add(1); *out = returned_snapshot; return returned_snapshot.error;
}
StorageRecoveryResetResult AuthorizeStorageRecoveryReset(const StorageRecoverySnapshot& expected) {
    if (!storage_owner) wrong_owner.store(true);
    reset_calls.fetch_add(1); observed_expected = expected; return returned_reset;
}
}
template<class Predicate> bool Wait(Predicate predicate) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (!predicate()) {
        if (std::chrono::steady_clock::now() > deadline) return false;
        std::this_thread::yield();
    }
    return true;
}
int main() {
    uint32_t id = 0; StorageRecoveryResult result;
    CHECK(!SubmitStorageRecoveryInspect(&id));
    CHECK(StartStorageRecoveryService(nullptr) == ESP_ERR_INVALID_ARG);
    start_error = ESP_FAIL; CHECK(StartStorageRecoveryService(ui) == ESP_FAIL);
    start_error = ESP_OK; fail_alloc = true; CHECK(StartStorageRecoveryService(ui) == ESP_ERR_NO_MEM);
    fail_alloc = false; fail_create = true; CHECK(StartStorageRecoveryService(ui) == ESP_ERR_NO_MEM);
    CHECK(allocations == 1 && frees == 1);
    fail_create = false; CHECK(StartStorageRecoveryService(ui) == ESP_OK);
    CHECK(StartStorageRecoveryService(ui) == ESP_OK);
    CHECK(StartStorageRecoveryService(reinterpret_cast<void*>(2)) == ESP_ERR_INVALID_STATE);
    CHECK(!ReadStorageRecoveryResult(nullptr) && !ReadStorageRecoveryResult(&result));
    CHECK(!AcknowledgeStorageRecoveryResult(0));
    returned_snapshot.error = ESP_OK; returned_snapshot.observed_generation = 2;
    returned_snapshot.reset_policy = StorageRecoveryResetPolicy::kAllowed;
    { std::lock_guard<std::mutex> lock(owner_mutex); block_owner = true; }
    CHECK(SubmitStorageRecoveryInspect(&id)); CHECK(id != 0);
    CHECK(Wait([] { return owner_entered.load() == 1; }));
    CHECK(!SubmitStorageRecoveryInspect(nullptr));
    uint32_t ignored = 0;
    for (unsigned i = 0; i < 20; ++i) CHECK(!SubmitStorageRecoveryInspect(&ignored));
    CHECK(!ReadStorageRecoveryResult(&result));
    CHECK(!AcknowledgeStorageRecoveryResult(id));
    { std::lock_guard<std::mutex> lock(owner_mutex); block_owner = false; owner_cv.notify_all(); }
    CHECK(Wait([&] { return ReadStorageRecoveryResult(&result); }));
    CHECK(result.operation_id == id && result.error == ESP_OK);
    CHECK(result.operation == StorageRecoveryOperation::kInspect && result.snapshot.observed_generation == 2);
    CHECK(!SubmitStorageRecoveryInspect(&ignored));
    CHECK(!AcknowledgeStorageRecoveryResult(id+1));
    CHECK(ReadStorageRecoveryResult(&result));
    CHECK(AcknowledgeStorageRecoveryResult(id)); CHECK(!AcknowledgeStorageRecoveryResult(id));
    for (auto outcome : {StorageRecoveryResetOutcome::kRecorded, StorageRecoveryResetOutcome::kUncertain,
                         StorageRecoveryResetOutcome::kRejected}) {
        returned_reset = {outcome == StorageRecoveryResetOutcome::kRecorded ? ESP_OK : ESP_FAIL, outcome};
        auto expected = returned_snapshot; expected.observed_generation = 1;
        { std::lock_guard<std::mutex> lock(owner_mutex); block_owner = true; }
        CHECK(SubmitStorageRecoveryReset(expected, &id)); expected.observed_generation = 99;
        { std::lock_guard<std::mutex> lock(owner_mutex); block_owner = false; owner_cv.notify_all(); }
        CHECK(Wait([&] { return ReadStorageRecoveryResult(&result); }));
        CHECK(result.operation_id == id && result.operation == StorageRecoveryOperation::kAuthorizeReset);
        CHECK(result.reset.outcome == outcome && result.error == returned_reset.error);
        CHECK(observed_expected.observed_generation == 1); // No borrowed stack context.
        CHECK(!AcknowledgeStorageRecoveryResult(id-1));
        CHECK(AcknowledgeStorageRecoveryResult(id));
    }
    delivery_error = ESP_ERR_NO_MEM;
    CHECK(SubmitStorageRecoveryReset(returned_snapshot, &id));
    CHECK(Wait([&] { return ReadStorageRecoveryResult(&result); }));
    CHECK(result.error == ESP_ERR_NO_MEM && result.reset.outcome == StorageRecoveryResetOutcome::kRejected);
    CHECK(AcknowledgeStorageRecoveryResult(id));
    delivery_error = ESP_OK;
    CHECK(!SubmitStorageRecoveryExport(StorageRecoveryExportKind::kRaw, false, &id));
    CHECK(!SubmitStorageRecoveryExport(static_cast<StorageRecoveryExportKind>(99), true, &id));
    for (auto kind : {StorageRecoveryExportKind::kRaw, StorageRecoveryExportKind::kLogical}) {
        { std::lock_guard<std::mutex> lock(owner_mutex); block_owner = true; }
        CHECK(SubmitStorageRecoveryExport(kind, true, &id));
        CHECK(!CancelStorageRecoveryExport(id+1));
        uint32_t progress = 999;
        CHECK(ReadStorageRecoveryExportProgress(id, &progress) && progress == 0);
        CHECK(CancelStorageRecoveryExport(id));
        CHECK(!AcknowledgeStorageRecoveryResult(id));
        { std::lock_guard<std::mutex> lock(owner_mutex); block_owner = false; owner_cv.notify_all(); }
        CHECK(Wait([&] { return ReadStorageRecoveryResult(&result); }));
        CHECK(result.operation_id == id && result.error == ESP_ERR_INVALID_STATE);
        CHECK(ReadStorageRecoveryExportProgress(id, &progress) && progress == 1234);
        CHECK(!CancelStorageRecoveryExport(id));
        CHECK(!SubmitStorageRecoveryInspect(&ignored));
        CHECK(!AcknowledgeStorageRecoveryResult(id+1));
        CHECK(AcknowledgeStorageRecoveryResult(id));
        CHECK(!ReadStorageRecoveryExportProgress(id, &progress));
    }
    preservation_only = true;
    for (int operation = 0; operation < 4; ++operation) {
        CHECK(operation == 0 ? SubmitStorageRecoveryInspect(&id) :
              operation == 1 ? SubmitStorageRecoveryReset(returned_snapshot, &id) :
              operation == 2 ? SubmitStorageRecoveryExport(StorageRecoveryExportKind::kLogical, true, &id) :
              SubmitStorageRecoveryCandidateReceive(true, &id));
        CHECK(Wait([&] { return ReadStorageRecoveryResult(&result); }));
        CHECK(result.error == ESP_ERR_INVALID_STATE);
        CHECK(AcknowledgeStorageRecoveryResult(id));
    }
    CHECK(SubmitStorageRecoveryExport(StorageRecoveryExportKind::kRaw, true, &id));
    CHECK(Wait([&] { return ReadStorageRecoveryResult(&result); }));
    CHECK(result.error == ESP_OK && result.exported.persisted_data_bytes == 1234);
    CHECK(AcknowledgeStorageRecoveryResult(id));
    CHECK(inspect_calls == 1 && reset_calls == 3 && !wrong_owner);
    CHECK(Wait([] { return ui_notifications.load() == 12; }));
    preservation_only = false;
    CHECK(SubmitStorageRecoveryExport(StorageRecoveryExportKind::kLogical, true, &id));
    CHECK(Wait([&] { return ReadStorageRecoveryResult(&result); }));
    CHECK(result.exported.logical_manifest_verified);
    StorageRecoveryExportResult plan;
    plan.capture_id = result.exported.capture_id;
    plan.manifest_sha256 = result.exported.manifest_sha256;
    CHECK(AcknowledgeStorageRecoveryResult(id));
    CHECK(SubmitStorageRecoveryExport(StorageRecoveryExportKind::kRaw, true, &id));
    CHECK(Wait([&] { return ReadStorageRecoveryResult(&result); }));
    CHECK(result.exported.capture_id != plan.capture_id);
    CHECK(AcknowledgeStorageRecoveryResult(id));

    CHECK(!SubmitStorageRecoveryPlanReceive(false, &id));
    CHECK(!SubmitStorageRecoveryVerification(1, false, &id));
    CHECK(!SubmitStorageRecoveryVerification(1, true, nullptr));
    CHECK(!SubmitStorageRecoveryVerification(999, true, &id));
    CHECK(!SubmitStorageRecoveryCandidateReceive(false, &id));
    CHECK(SubmitStorageRecoveryCandidateReceive(true, &id));
    CHECK(Wait([&] { return ReadStorageRecoveryResult(&result); }));
    CHECK(result.operation_id == id && result.operation == StorageRecoveryOperation::kReceiveCandidate &&
        result.error == ESP_OK && result.candidate.staged && result.candidate.status_sent &&
        result.candidate.wire_bytes == 1438 && result.candidate.files == 4);
    CHECK(!CancelStorageRecoveryRead(id) && AcknowledgeStorageRecoveryResult(id));
    const auto owner_before = owner_entered.load();
    uint32_t cancelled_id = 0;
    uint32_t plan_id = 0;
    for (bool cancel : {true, false}) {
        CHECK(SubmitStorageRecoveryPlanReceive(true, &plan_id));
        CHECK(Wait([&] { return ReadStorageRecoveryResult(&result); }));
        CHECK(result.error == ESP_OK && result.operation_id == plan_id &&
            result.operation == StorageRecoveryOperation::kReceiveVerificationPlan);
        StorageRecoveryPlanSummary summary;
        CHECK(!ReadStorageRecoveryPlan(plan_id+1, &summary));
        CHECK(ReadStorageRecoveryPlan(plan_id, &summary) &&
            summary.kind == RecoveryVerificationKind::kNote && summary.mode == 1 && summary.session_id[0] == '1' &&
            summary.journal_role == wqn::runtime::RecoveryJournalCopyRole::kInterrupted && summary.review_candidate_journal);
        CHECK(!SubmitStorageRecoveryVerification(plan_id, true, &id)); // Intake result not yet consumed.
        CHECK(AcknowledgeStorageRecoveryResult(plan_id));
        CHECK(!ReadStorageRecoveryPlan(plan_id, &summary));
        CHECK(!SubmitStorageRecoveryVerification(plan_id+1, true, &id));
        { std::lock_guard<std::mutex> lock(owner_mutex); block_verification = true; }
        CHECK(SubmitStorageRecoveryVerification(plan_id, true, &id));
        CHECK(Wait([&] { return verification_entered.load() == (cancel ? 1u : 2u); }));
        StorageRecoveryVerificationResult verified;
        CHECK(!ReadStorageRecoveryVerificationResult(id, &verified));
        CHECK(!CancelStorageRecoveryRead(id+1));
        CHECK(!CancelStorageRecoveryExport(id));
        CHECK(!AcknowledgeStorageRecoveryResult(id));
        if (cancel) {
            CHECK(CancelStorageRecoveryRead(id));
            CHECK(!CancelStorageRecoveryRead(id));
            cancelled_id = id;
        } else {
            CHECK(!CancelStorageRecoveryRead(cancelled_id));
        }
        { std::lock_guard<std::mutex> lock(owner_mutex); block_verification = false; owner_cv.notify_all(); }
        CHECK(Wait([&] { return ReadStorageRecoveryVerificationResult(id, &verified); }));
        CHECK(!ReadStorageRecoveryVerificationResult(id+1, &verified));
        CHECK(!CancelStorageRecoveryRead(id));
        CHECK(ReadStorageRecoveryResult(&result) && result.operation_id == id &&
            result.operation == StorageRecoveryOperation::kVerifyHistory && result.error == verified.error);
        CHECK(cancel ? (!verified.complete && verified.error == ESP_ERR_INVALID_STATE &&
            verified.found_receipts == 0 && verified.manifest_sha256[0] == 0) :
            (verified.complete && verified.error == ESP_OK && verified.manifest_sha256 == plan.manifest_sha256));
        CHECK(!AcknowledgeStorageRecoveryResult(id+1));
        CHECK(AcknowledgeStorageRecoveryResult(id));
        CHECK(!ReadStorageRecoveryVerificationResult(id, &verified));
        CHECK(!SubmitStorageRecoveryVerification(plan_id, true, &id)); // Single use.
        uint32_t material_id=0;
        auto wrong_sha=verified.install_plan_sha256;
        wrong_sha[31]^=1;
        CHECK(!SubmitStorageRecoveryMaterialPreserve(id,verified.install_plan_sha256,false,&material_id));
        CHECK(!SubmitStorageRecoveryMaterialPreserve(id+1,verified.install_plan_sha256,true,&material_id));
        CHECK(!SubmitStorageRecoveryMaterialPreserve(id,wrong_sha,true,&material_id));
        CHECK(SubmitStorageRecoveryMaterialPreserve(id,verified.install_plan_sha256,true,&material_id)==!cancel);
        if (!cancel) {
            CHECK(Wait([&] { return ReadStorageRecoveryResult(&result); }));
            CHECK(result.operation==StorageRecoveryOperation::kPreserveInstallMaterial &&
                result.operation_id==material_id && result.error==ESP_OK);
            CHECK(AcknowledgeStorageRecoveryResult(material_id));
            CHECK(!SubmitStorageRecoveryMaterialPreserve(id,verified.install_plan_sha256,true,&material_id));
        }
    }
    CHECK(SubmitStorageRecoveryPlanReceive(true, &plan_id));
    CHECK(Wait([&] { return ReadStorageRecoveryResult(&result); }));
    CHECK(result.error == ESP_OK && AcknowledgeStorageRecoveryResult(plan_id));
    service_now.fetch_add(120000000);
    CHECK(!SubmitStorageRecoveryVerification(plan_id, true, &id));
    CHECK(owner_entered.load() == owner_before+4);
    CHECK(Wait([] { return ui_notifications.load() == 21; }));
    word_batch=true;
    service_now=1000000;
    for (bool matching : {false,true}) {
        if (matching) {
            CHECK(SubmitStorageRecoveryCandidateReceive(true,&id));
            CHECK(Wait([&] { return ReadStorageRecoveryResult(&result); }));
            CHECK(result.candidate.files==5 && AcknowledgeStorageRecoveryResult(id));
        }
        CHECK(SubmitStorageRecoveryPlanReceive(true,&plan_id));
        CHECK(Wait([&] { return ReadStorageRecoveryResult(&result); }));
        StorageRecoveryPlanSummary summary;
        CHECK(ReadStorageRecoveryPlan(plan_id,&summary) && summary.sessions==2 &&
            summary.Session(1).mode==2 && summary.review_candidate_journal==matching);
        CHECK(AcknowledgeStorageRecoveryResult(plan_id));
        CHECK(SubmitStorageRecoveryVerification(plan_id,true,&id)==matching);
        if (matching) {
            StorageRecoveryVerificationResult verified;
            CHECK(Wait([&] { return ReadStorageRecoveryVerificationResult(id,&verified); }));
            CHECK(verified.complete && verified.verified_sessions==2 && verification_entered==3);
            CHECK(AcknowledgeStorageRecoveryResult(id));
        }
    }
    const auto preview=[&](uint32_t& review) {
        CHECK(SubmitStorageRecoveryInstallPreview(&review));
        CHECK(Wait([&] { return ReadStorageRecoveryResult(&result); }));
        CHECK(result.operation_id==review && result.error==ESP_OK && result.install.sha256[31]==0xab);
    };
    uint32_t review=0;
    preview(review);
    CHECK(result.install.status.phase==StorageRepairPhase::kNone && install_mounts==0);
    CHECK(!SubmitStorageRecoveryInstall(review,RecoveryInstallAction::kPublish,true,&id)); // ACK required.
    CHECK(AcknowledgeStorageRecoveryResult(review));
    CHECK(!SubmitStorageRecoveryInstall(review,RecoveryInstallAction::kPublish,false,&id));
    CHECK(!SubmitStorageRecoveryInstall(review+1,RecoveryInstallAction::kPublish,true,&id));
    service_now.fetch_add(120000000);
    CHECK(!SubmitStorageRecoveryInstall(review,RecoveryInstallAction::kPublish,true,&id));
    preview(review);
    CHECK(AcknowledgeStorageRecoveryResult(review));
    CHECK(SubmitStorageRecoveryInstall(review,RecoveryInstallAction::kPublish,true,&id));
    CHECK(Wait([&] { return ReadStorageRecoveryResult(&result); }));
    CHECK(result.error==ESP_OK && result.snapshot.repair.phase==StorageRepairPhase::kPublished && install_writes==1);
    CHECK(AcknowledgeStorageRecoveryResult(id));
    CHECK(!SubmitStorageRecoveryInstall(review,RecoveryInstallAction::kFinish,true,&id));
    preview(review);
    CHECK(result.install.status.phase==StorageRepairPhase::kPublished && install_mounts==1);
    CHECK(AcknowledgeStorageRecoveryResult(review));
    CHECK(SubmitStorageRecoveryInstall(review,RecoveryInstallAction::kFinish,true,&id));
    CHECK(Wait([&] { return ReadStorageRecoveryResult(&result); }));
    CHECK(result.error==ESP_OK && result.snapshot.repair.phase==StorageRepairPhase::kNone && install_writes==2);
    CHECK(AcknowledgeStorageRecoveryResult(id));
    { std::lock_guard<std::mutex> lock(task.mutex); task.stop = true; task.cv.notify_all(); }
    task.thread.join(); heap_caps_free(allocation);
    CHECK(allocations == frees);
    std::printf("Storage recovery service: %u checks, %u failures (NOT HIL)\n", checks.load(), failures.load());
    return failures ? 1 : 0;
}
