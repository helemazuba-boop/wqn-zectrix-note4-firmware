#pragma once

#include "button_event.h"
#include "runtime/storage_schema.h"
#include "runtime/recovery_install_material.h"
#include "services/storage_recovery_plan.h"
#include "services/storage_recovery_candidate.h"

namespace device_ui_internal {

// Boot-only, single UI owner. Effects carry no storage or hardware calls.
class StorageRecoveryModel {
public:
    enum class Page { kOverview, kDiagnostics, kPreservation, kConfirmReset,
                      kConfirmRestart, kBusy, kRecorded, kUncertain, kError, kConfirmExport, kExportResult,
                      kExportIdentity, kExportDigest, kExportWordOutbox, kExportNoteOutbox,
                      kConfirmPlanReceive, kReviewPlan, kPlanError,
                      kVerificationResult, kConfirmCandidate, kCandidateResult, kConfirmMaterial, kMaterialResult,
                      kReviewInstall, kConfirmInstall, kInstallResult };
    enum class Action { kNone, kInspect, kAuthorizeReset, kRestart, kExportLogical, kExportRaw, kCancelExport,
                        kReceivePlan, kVerifyHistory, kReceiveCandidate, kPreserveMaterial, kCancelRead,
                        kPreviewInstall, kPublishInstall, kRollbackInstall, kFinishInstall };
    explicit StorageRecoveryModel(esp_err_t boot_error, bool preservation_only = false)
        : error_(boot_error), preservation_only_(preservation_only), export_raw_(preservation_only) {}

    Page page() const { return page_; }
    unsigned selection() const { return selection_; }
    uint64_t version() const { return version_; }
    uint32_t operation_id() const { return operation_id_; }
    Action operation() const { return operation_; }
    esp_err_t error() const { return error_; }
    bool preservation_only() const { return preservation_only_; }
    bool export_raw() const { return export_raw_; }
    bool exporting() const { return operation_ == Action::kExportLogical || operation_ == Action::kExportRaw; }
    bool reading() const {
        return operation_ == Action::kReceivePlan || operation_ == Action::kVerifyHistory ||
            operation_ == Action::kReceiveCandidate || operation_ == Action::kPreserveMaterial;
    }
    bool cancel_requested() const { return cancel_requested_; }
    uint32_t exported_bytes() const { return exported_bytes_; }
    const wqn::services::StorageRecoveryExportResult& export_result() const { return exported_; }
    bool CanReceivePlan() const {
        return !preservation_only_ && exported_.error == ESP_OK && exported_.identity_available &&
            exported_.source_error == ESP_OK && exported_.transfer_error == ESP_OK &&
            exported_.source_complete && exported_.commit_acknowledged && exported_.logical_manifest_verified;
    }
    bool CanStageCandidate() const {
        return CanReceivePlan() &&
            snapshot_.repair.phase == wqn::runtime::StorageRepairPhase::kNone;
    }
    const wqn::services::StorageRecoveryPlanSummary& plan() const { return plan_; }
    uint32_t plan_id() const { return plan_id_; }
    uint8_t plan_index() const { return plan_index_; }
    const wqn::services::StorageRecoveryVerificationResult& verification() const { return verification_; }
    uint32_t verification_id() const { return verification_id_; }
    bool CanPreserveMaterial() const {
        return CanReset() && verification_id_!=0 && verification_.complete &&
            verification_.install_plan_error==ESP_OK && verification_.install_targets!=0;
    }
    const wqn::services::StorageRecoveryCandidateSummary& candidate() const { return candidate_; }
    bool HasPendingInstall() const {
        using Phase=wqn::runtime::StorageRepairPhase;
        return !preservation_only_ && snapshot_.error==ESP_OK &&
            snapshot_.repair.phase!=Phase::kNone && snapshot_.repair.phase!=Phase::kUnreadable;
    }
    bool material_preserved() const { return material_preserved_; }
    const wqn::runtime::RecoveryInstallSummary& install() const { return install_; }
    uint32_t install_id() const { return install_id_; }
    bool install_finalized() const { return install_finalized_; }
    Action install_action() const {
        using Phase=wqn::runtime::StorageRepairPhase;
        switch (install_.status.phase) {
        case Phase::kNone: return Action::kPublishInstall;
        case Phase::kAuthorized:
        case Phase::kPublishing: return install_selection_?Action::kRollbackInstall:Action::kPublishInstall;
        case Phase::kPublished: return install_selection_?Action::kRollbackInstall:Action::kFinishInstall;
        case Phase::kRollingBack: return Action::kRollbackInstall;
        case Phase::kRestored: return Action::kFinishInstall;
        default: return Action::kNone;
        }
    }
    bool has_install_choice() const {
        using Phase=wqn::runtime::StorageRepairPhase;
        return install_.status.phase==Phase::kAuthorized || install_.status.phase==Phase::kPublishing ||
            install_.status.phase==Phase::kPublished;
    }
    void ExportProgress(uint32_t bytes) {
        if (exporting() && exported_bytes_ != bytes) { exported_bytes_ = bytes; ++version_; }
    }
    const wqn::runtime::StorageRecoverySnapshot& snapshot() const { return snapshot_; }
    bool CanReset() const {
        return !preservation_only_ && snapshot_.error == ESP_OK &&
            snapshot_.repair.phase == wqn::runtime::StorageRepairPhase::kNone &&
            snapshot_.reset_policy == wqn::runtime::StorageRecoveryResetPolicy::kAllowed;
    }
    void Presented(uint64_t version, int64_t now_ms) {
        if (version == version_) { presented_ = true; presented_at_ms_ = now_ms; }
    }
    void Begin(Action operation, uint32_t id) {
        if (id == 0 || operation_id_ != 0) return;
        if (preservation_only_ && operation != Action::kExportRaw) return;
        operation_id_ = id;
        operation_ = operation;
        if (!reading()) exported_ = {};
        plan_id_ = 0;
        exported_bytes_ = 0; cancel_requested_ = false;
        SetPage(Page::kBusy);
    }
    bool Inspected(uint32_t id, const wqn::runtime::StorageRecoverySnapshot& snapshot,
                   esp_err_t error) {
        if (id == 0 || id != operation_id_ || operation_ != Action::kInspect) return false;
        snapshot_ = snapshot;
        snapshot_.error = error;
        error_ = error;
        operation_id_ = 0;
        operation_ = Action::kNone;
        SetPage(first_inspection_ ? Page::kOverview : Page::kDiagnostics);
        first_inspection_ = false;
        return true;
    }
    bool ResetFinished(uint32_t id, const wqn::runtime::StorageRecoveryResetResult& result) {
        if (id == 0 || id != operation_id_ || operation_ != Action::kAuthorizeReset) return false;
        operation_id_ = 0;
        operation_ = Action::kNone;
        error_ = result.error;
        using Outcome = wqn::runtime::StorageRecoveryResetOutcome;
        if (result.outcome == Outcome::kRecorded) SetPage(Page::kRecorded);
        else if (result.outcome == Outcome::kUncertain) SetPage(Page::kUncertain);
        else {
            snapshot_ = {}; // Reinspect before another destructive confirmation.
            SetPage(Page::kError);
        }
        return true;
    }
    bool ExportFinished(uint32_t id, const wqn::services::StorageRecoveryExportResult& result, esp_err_t error) {
        if (id == 0 || id != operation_id_ || !exporting()) return false;
        operation_id_ = 0; operation_ = Action::kNone; exported_ = result; error_ = error;
        SetPage(Page::kExportResult); return true;
    }
    bool PlanFinished(uint32_t id, const wqn::services::StorageRecoveryPlanSummary& plan, esp_err_t error) {
        if (id == 0 || id != operation_id_ || operation_ != Action::kReceivePlan) return false;
        operation_id_ = 0;
        operation_ = Action::kNone;
        error_ = error;
        plan_ = plan;
        plan_index_ = 0;
        if (error_==ESP_OK && (plan_.sessions==0 || plan_.sessions>wqn::runtime::kRecoveryCandidateReviewSessions ||
            ((plan_.sessions>1 || plan_.reconstructed) && !plan_.review_candidate_journal))) error_=ESP_ERR_INVALID_STATE;
        plan_id_ = error_ == ESP_OK ? id : 0;
        SetPage(plan_id_ ? Page::kReviewPlan : Page::kPlanError);
        return true;
    }
    bool VerificationFinished(uint32_t id, const wqn::services::StorageRecoveryVerificationResult& result) {
        if (id == 0 || id != operation_id_ || operation_ != Action::kVerifyHistory) return false;
        operation_id_ = 0;
        operation_ = Action::kNone;
        verification_ = result;
        verification_id_ = result.complete ? id : 0;
        error_ = result.error;
        SetPage(Page::kVerificationResult);
        return true;
    }
    bool MaterialFinished(uint32_t id, esp_err_t error) {
        if (id==0 || id!=operation_id_ || operation_!=Action::kPreserveMaterial) return false;
        operation_id_=0;
        operation_=Action::kNone;
        error_=error;
        verification_id_=0;
        if (error==ESP_OK) material_preserved_=true;
        SetPage(Page::kMaterialResult);
        return true;
    }
    bool CandidateFinished(uint32_t id, const wqn::services::StorageRecoveryCandidateSummary& result,
                           esp_err_t error) {
        if (id == 0 || id != operation_id_ || operation_ != Action::kReceiveCandidate) return false;
        operation_id_ = 0;
        operation_ = Action::kNone;
        candidate_ = result;
        error_ = error;
        SetPage(Page::kCandidateResult);
        return true;
    }
    bool InstallFinished(uint32_t id,const wqn::runtime::StorageRecoverySnapshot& snapshot,
                         const wqn::runtime::RecoveryInstallSummary& summary,esp_err_t error) {
        if (!id || id!=operation_id_ || (operation_!=Action::kPreviewInstall &&
            operation_!=Action::kPublishInstall && operation_!=Action::kRollbackInstall &&
            operation_!=Action::kFinishInstall)) return false;
        snapshot_=snapshot;
        error_=error;
        const bool ready=operation_==Action::kPreviewInstall && error==ESP_OK && summary.status.targets!=0;
        install_=summary;
        install_id_=ready?id:0;
        install_selection_=0;
        install_finalized_=operation_==Action::kFinishInstall && error==ESP_OK;
        if (install_finalized_) material_preserved_=false;
        operation_id_=0;
        operation_=Action::kNone;
        SetPage(ready?Page::kReviewInstall:Page::kInstallResult);
        return true;
    }

    void SubmissionFailed(esp_err_t error) {
        if (operation_id_ != 0) return;
        error_ = error;
        if (page_==Page::kConfirmMaterial) {
            verification_id_=0;
            SetPage(Page::kMaterialResult);
            return;
        }
        if (page_ == Page::kConfirmCandidate) {
            candidate_ = {};
            SetPage(Page::kCandidateResult);
            return;
        }
        if (page_ == Page::kReviewPlan || page_ == Page::kConfirmPlanReceive) {
            plan_id_ = 0;
            SetPage(Page::kPlanError);
            return;
        }
        first_inspection_ = false;
        snapshot_ = {};
        SetPage(Page::kError);
    }

    Action Input(const wqn::ButtonEvent& event, int64_t now_ms) {
        using wqn::ButtonEventType;
        using wqn::ButtonId;
        // A replayed event, repeat, future timestamp or event produced before
        // this view was presented cannot consent to a destructive action.
        if (event.seq == 0 || (have_seq_ && static_cast<int32_t>(event.seq - last_seq_) <= 0))
            return Action::kNone;
        have_seq_ = true;
        last_seq_ = event.seq;
        if (event.repeat || event.occurred_at_ms <= 0 || event.occurred_at_ms > now_ms) {
            if (!event.repeat) held_at_ms_ = 0;
            return Action::kNone;
        }
        if (page_ == Page::kBusy) {
            if ((exporting() || reading()) && !cancel_requested_ && event.button == ButtonId::kUp &&
                event.type == ButtonEventType::kPress) {
                cancel_requested_ = true; ++version_;
                return exporting() ? Action::kCancelExport : Action::kCancelRead;
            }
            return Action::kNone;
        }
        if (page_ == Page::kConfirmExport) {
            if (event.button == ButtonId::kUp && event.type == ButtonEventType::kPress) {
                SetPage(preservation_only_ ? Page::kOverview : Page::kPreservation); return Action::kNone;
            }
            if (!presented_ || event.occurred_at_ms <= presented_at_ms_) { held_at_ms_ = 0; return Action::kNone; }
            if (event.button != ButtonId::kConfirm) { held_at_ms_ = 0; return Action::kNone; }
            if (event.type == ButtonEventType::kPress) held_at_ms_ = event.occurred_at_ms;
            if (event.type == ButtonEventType::kRelease) {
                const int64_t held = held_at_ms_; held_at_ms_ = 0;
                if (held > presented_at_ms_ && event.occurred_at_ms >= held && event.occurred_at_ms-held >= 2000 &&
                    event.duration_ms >= 2000) return export_raw_ ? Action::kExportRaw : Action::kExportLogical;
            }
            return Action::kNone;
        }
        if (page_==Page::kConfirmInstall) {
            if (event.button==ButtonId::kUp && event.type==ButtonEventType::kPress) {
                SetPage(Page::kReviewInstall);
                return Action::kNone;
            }
            if (!presented_ || event.occurred_at_ms<=presented_at_ms_ || event.button!=ButtonId::kConfirm) {
                held_at_ms_=0;
                return Action::kNone;
            }
            if (event.type==ButtonEventType::kPress) held_at_ms_=event.occurred_at_ms;
            if (event.type!=ButtonEventType::kRelease) return Action::kNone;
            const auto held=held_at_ms_;
            held_at_ms_=0;
            return install_id_ && held>presented_at_ms_ &&
                event.occurred_at_ms-held>=2000 && event.duration_ms>=2000?install_action():Action::kNone;
        }
        if (page_ == Page::kConfirmReset || page_ == Page::kConfirmMaterial) {
            const bool material=page_==Page::kConfirmMaterial;
            if (event.button == ButtonId::kUp && event.type == ButtonEventType::kPress) {
                SetPage(material?Page::kVerificationResult:Page::kOverview);
                return Action::kNone;
            }
            if (!presented_ || event.occurred_at_ms <= presented_at_ms_) {
                held_at_ms_ = 0;
                return Action::kNone;
            }
            if (event.button != ButtonId::kConfirm) {
                held_at_ms_ = 0;
                return Action::kNone;
            }
            if (event.type == ButtonEventType::kPress) held_at_ms_ = event.occurred_at_ms;
            if (event.type == ButtonEventType::kRelease) {
                const int64_t held = held_at_ms_;
                held_at_ms_ = 0;
                if ((material?CanPreserveMaterial():CanReset()) && held > presented_at_ms_ &&
                    event.occurred_at_ms >= held && event.occurred_at_ms - held >= 2000 &&
                    event.duration_ms >= 2000) return material?Action::kPreserveMaterial:Action::kAuthorizeReset;
            }
            return Action::kNone;
        }
        if (page_ == Page::kConfirmPlanReceive || page_ == Page::kReviewPlan || page_ == Page::kConfirmCandidate) {
            if (event.button == ButtonId::kUp && event.type == ButtonEventType::kPress) {
                plan_id_ = 0;
                SetPage(Page::kExportResult);
                return Action::kNone;
            }
            if (page_==Page::kReviewPlan && presented_ && event.occurred_at_ms>presented_at_ms_ &&
                event.button==ButtonId::kDownPower && event.type==ButtonEventType::kShortPress &&
                plan_index_+1<plan_.sessions) {
                ++plan_index_;
                SetPage(Page::kReviewPlan);
                return Action::kNone;
            }
            if (!presented_ || event.occurred_at_ms <= presented_at_ms_ || event.button != ButtonId::kConfirm) {
                held_at_ms_ = 0;
                return Action::kNone;
            }
            if (event.type == ButtonEventType::kPress) held_at_ms_ = event.occurred_at_ms;
            if (event.type != ButtonEventType::kRelease) return Action::kNone;
            const int64_t held = held_at_ms_;
            held_at_ms_ = 0;
            if (!CanReceivePlan() || held <= presented_at_ms_ ||
                event.occurred_at_ms - held < 2000 || event.duration_ms < 2000) return Action::kNone;
            if (page_ == Page::kConfirmPlanReceive) return Action::kReceivePlan;
            if (page_ == Page::kConfirmCandidate) return Action::kReceiveCandidate;
            return plan_id_ && plan_index_+1==plan_.sessions ? Action::kVerifyHistory : Action::kNone;
        }
        if (!presented_ || event.occurred_at_ms <= presented_at_ms_) return Action::kNone;
        if (event.button == ButtonId::kConfirm && event.type == ButtonEventType::kPress)
            held_at_ms_ = event.occurred_at_ms;
        if (event.type != ButtonEventType::kShortPress) return Action::kNone;
        const bool fresh_confirm = event.button == ButtonId::kConfirm &&
            held_at_ms_ > presented_at_ms_ && event.occurred_at_ms >= held_at_ms_ &&
            event.occurred_at_ms - held_at_ms_ <= 1000 && event.duration_ms < 650;
        if (page_==Page::kReviewInstall) {
            if (fresh_confirm) SetPage(Page::kConfirmInstall);
            else if (event.button==ButtonId::kUp) SetPage(Page::kOverview);
            else if (event.button==ButtonId::kDownPower && has_install_choice()) {
                install_selection_=!install_selection_;
                SetPage(Page::kReviewInstall);
            }
            return Action::kNone;
        }
        if (page_==Page::kInstallResult) {
            if (fresh_confirm && install_finalized_) return Action::kRestart;
            if (fresh_confirm && (HasPendingInstall() || material_preserved_)) return Action::kPreviewInstall;
            if (event.button==ButtonId::kUp) SetPage(Page::kOverview);
            return Action::kNone;
        }
        if (page_==Page::kMaterialResult && fresh_confirm && material_preserved_ && error_==ESP_OK)
            return Action::kPreviewInstall;
        if (page_ == Page::kExportResult || page_ == Page::kExportIdentity || page_ == Page::kExportDigest ||
            page_ == Page::kExportWordOutbox || page_ == Page::kExportNoteOutbox) {
            if (event.button == ButtonId::kDownPower && exported_.identity_available) {
                if (page_ == Page::kExportResult) SetPage(Page::kExportIdentity);
                else if (page_ == Page::kExportIdentity && exported_.commit_acknowledged)
                    SetPage(Page::kExportDigest);
                else if (page_ == Page::kExportDigest && exported_.logical_manifest_verified &&
                         exported_.outbox_inspection_error == ESP_OK) SetPage(Page::kExportWordOutbox);
                else if (page_ == Page::kExportWordOutbox) SetPage(Page::kExportNoteOutbox);
                else SetPage(Page::kExportResult);
            } else if (event.button == ButtonId::kUp && page_ != Page::kExportResult) {
                SetPage(Page::kExportResult);
            } else if (event.button == ButtonId::kUp && CanReceivePlan()) SetPage(Page::kOverview);
            else if (event.button == ButtonId::kConfirm) {
                if (!CanReceivePlan()) SetPage(Page::kOverview);
                else if (fresh_confirm && page_ != Page::kExportDigest) SetPage(Page::kConfirmPlanReceive);
                else if (fresh_confirm && CanStageCandidate()) SetPage(Page::kConfirmCandidate);
            }
            return Action::kNone;
        }
        if (page_==Page::kVerificationResult && event.button==ButtonId::kDownPower && CanPreserveMaterial()) {
            SetPage(Page::kConfirmMaterial);
            return Action::kNone;
        }
        if (page_ == Page::kPlanError || page_ == Page::kVerificationResult || page_ == Page::kCandidateResult ||
            page_==Page::kMaterialResult) {
            if (event.button == ButtonId::kUp || event.button == ButtonId::kConfirm) SetPage(Page::kExportResult);
            return Action::kNone;
        }
        if (page_ == Page::kPreservation) {
            if (event.button == ButtonId::kUp) SetPage(Page::kOverview);
            else if (event.button == ButtonId::kDownPower) { export_raw_ = !export_raw_; SetPage(Page::kPreservation); }
            else if (event.button == ButtonId::kConfirm && fresh_confirm) SetPage(Page::kConfirmExport);
            return Action::kNone;
        }
        if (page_ == Page::kRecorded || page_ == Page::kUncertain) {
            held_at_ms_ = 0;
            return fresh_confirm ? Action::kRestart : Action::kNone;
        }
        if (page_ == Page::kConfirmRestart) {
            if (fresh_confirm) {
                held_at_ms_ = 0;
                return Action::kRestart;
            }
            if (event.button == ButtonId::kUp) SetPage(Page::kOverview);
            return Action::kNone;
        }
        if (page_ != Page::kOverview) {
            if (event.button == ButtonId::kUp || event.button == ButtonId::kConfirm)
                SetPage(Page::kOverview);
            return Action::kNone;
        }
        if (preservation_only_) {
            if (event.button == ButtonId::kUp || event.button == ButtonId::kDownPower) {
                selection_ = (selection_+1)%2; SetPage(Page::kOverview);
            } else if (event.button == ButtonId::kConfirm) {
                SetPage(selection_ == 0 ? Page::kConfirmExport : Page::kConfirmRestart);
            }
            return Action::kNone;
        }
        if (event.button == ButtonId::kUp || event.button == ButtonId::kDownPower) {
            const unsigned items=material_preserved_ && !HasPendingInstall()?5:4;
            selection_ = (selection_ + (event.button == ButtonId::kUp ? items-1 : 1)) % items;
            SetPage(Page::kOverview);
        } else if (event.button == ButtonId::kConfirm) {
            if (selection_ == 0) return Action::kInspect;
            if (selection_ == 1) SetPage(Page::kConfirmRestart);
            if (selection_ == 2) SetPage(Page::kPreservation);
            if (selection_==3 && HasPendingInstall()) return Action::kPreviewInstall;
            if (selection_==4 && material_preserved_) return Action::kPreviewInstall;
            if (selection_ == 3 && CanReset()) SetPage(Page::kConfirmReset);
        }
        return Action::kNone;
    }

private:
    void SetPage(Page page) {
        page_ = page;
        if (page==Page::kOverview && selection_>=4 && (!material_preserved_ || HasPendingInstall())) selection_=3;
        ++version_;
        presented_ = false;
        held_at_ms_ = 0;
    }
    Page page_ = Page::kOverview;
    Action operation_ = Action::kNone;
    unsigned selection_ = 0;
    uint64_t version_ = 1;
    uint32_t operation_id_ = 0, last_seq_ = 0;
    bool first_inspection_ = true, presented_ = false, have_seq_ = false;
    int64_t held_at_ms_ = 0, presented_at_ms_ = 0;
    esp_err_t error_;
    wqn::runtime::StorageRecoverySnapshot snapshot_;
    bool preservation_only_ = false;
    bool export_raw_ = false, cancel_requested_ = false;
    uint32_t exported_bytes_ = 0;
    wqn::services::StorageRecoveryExportResult exported_;
    uint32_t plan_id_ = 0;
    uint32_t verification_id_ = 0;
    uint8_t plan_index_ = 0;
    wqn::services::StorageRecoveryPlanSummary plan_;
    wqn::services::StorageRecoveryVerificationResult verification_;
    uint32_t install_id_ = 0;
    bool material_preserved_ = false, install_selection_ = false, install_finalized_ = false;
    wqn::runtime::RecoveryInstallSummary install_;
    wqn::services::StorageRecoveryCandidateSummary candidate_;
};

}  // namespace device_ui_internal
