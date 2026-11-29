#pragma once

#include <cstdint>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "runtime/storage_schema.h"
#include "runtime/recovery_install_material.h"
#include "services/storage_recovery_candidate.h"
#include "services/storage_recovery_export.h"
#include "services/storage_recovery_plan.h"

namespace wqn::services {

enum class StorageRecoveryOperation : uint8_t { kInspect, kAuthorizeReset, kExportLogical, kExportRaw,
    kVerifyHistory, kReceiveVerificationPlan, kReceiveCandidate, kPreserveInstallMaterial,
    kPreviewInstall, kPublishInstall, kRollbackInstall, kFinishInstall };

struct StorageRecoveryResult {
    uint32_t operation_id = 0;
    StorageRecoveryOperation operation = StorageRecoveryOperation::kInspect;
    esp_err_t error = ESP_FAIL;
    runtime::StorageRecoverySnapshot snapshot;
    runtime::StorageRecoveryResetResult reset;
    StorageRecoveryExportResult exported;
    StorageRecoveryCandidateSummary candidate;
    runtime::RecoveryInstallSummary install;
};

// Boot recovery only. Starts the sole storage owner without business storage
// initialization, cloud, audio or normal UI. Schema I/O runs on
// StorageService's internal stack. Only a confirmed history request uses Wi-Fi.
esp_err_t StartStorageRecoveryService(TaskHandle_t ui_task);
bool SubmitStorageRecoveryInspect(uint32_t* operation_id);
bool SubmitStorageRecoveryReset(
    const runtime::StorageRecoverySnapshot& expected, uint32_t* operation_id);
bool SubmitStorageRecoveryExport(StorageRecoveryExportKind kind, bool device_confirmed, uint32_t* operation_id);
bool CancelStorageRecoveryExport(uint32_t operation_id);
bool ReadStorageRecoveryExportProgress(uint32_t operation_id, uint32_t* persisted_bytes);
bool SubmitStorageRecoveryPlanReceive(bool device_confirmed, uint32_t* operation_id);
bool ReadStorageRecoveryPlan(uint32_t operation_id, StorageRecoveryPlanSummary*);
bool SubmitStorageRecoveryVerification(uint32_t plan_id, bool device_confirmed, uint32_t* operation_id);
bool SubmitStorageRecoveryCandidateReceive(bool device_confirmed, uint32_t* operation_id);
bool SubmitStorageRecoveryMaterialPreserve(uint32_t verification_id,
    const std::array<uint8_t,32>& plan_sha256, bool device_confirmed, uint32_t* operation_id);
bool SubmitStorageRecoveryInstallPreview(uint32_t* operation_id);
bool SubmitStorageRecoveryInstall(uint32_t review_id,runtime::RecoveryInstallAction,
    bool device_confirmed,uint32_t* operation_id);
bool CancelStorageRecoveryRead(uint32_t operation_id);
bool ReadStorageRecoveryVerificationResult(uint32_t operation_id,StorageRecoveryVerificationResult*);

// One UI consumer. Busy remains held through terminal result delivery until
// that consumer ACKs its exact operation; notifications carry no payload.
bool ReadStorageRecoveryResult(StorageRecoveryResult* result);
bool AcknowledgeStorageRecoveryResult(uint32_t operation_id);

}  // namespace wqn::services
