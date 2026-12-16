#include <cstdio>
#include <cstring>
#include <deque>
#include <string>
#include <vector>
#include "button_input.h"
#include "services/storage_recovery_service.h"
#include "ui/storage_recovery_ui.h"
#include "ui/ui_internal.h"
using namespace wqn;
using namespace wqn::runtime;
using namespace wqn::services;
using namespace wqn::display;
using namespace device_ui_internal;
unsigned checks = 0, failures = 0;
#define CHECK(x) do { ++checks; if (!(x)) { ++failures; std::printf("FAIL recovery-ui:%d: %s\n", __LINE__, #x); } } while (false)
struct Restart {};
struct Exhausted {};
enum Command { Down, Up, Confirm, Press, Hold };
int scenario = 0, attempts = 0, operation_count = 0, inspect_count = 0, reset_count = 0, steps = 0;
int64_t now = 100;
uint32_t sequence = 0;
DisplayRevision outstanding = 0, received = 0;
UiFrame frame;
std::deque<ButtonEvent> buttons;
std::deque<DisplayResult> results;
std::deque<Command> commands;
StorageRecoveryResult result;
bool operation_pending = false, operation_ready = false, display_pending = false;
bool warning_presented = false, stale_warning = false, stale_outcome = false;
bool saw_uncertain = false, saw_diagnostics = false, paused_probe = false;
bool saw_repair_hold = false, saw_repair_progress = false;
bool startup_failed = false, export_started = false, export_cancelled = false;
bool saw_export_identity = false, saw_export_digest = false;
bool saw_word_outbox = false, saw_note_outbox = false;
bool review_presented = false, saw_verification = false, failed_review = false;
uint32_t plan_id = 0;
bool candidate_presented = false, saw_candidate = false;
bool material_presented = false, saw_material = false, stale_material = false;
bool material_confirm_command = false;
bool install_review=false, install_presented=false, stale_install=false, install_hold=false;
uint32_t install_review_id=0;
StorageRepairPhase install_phase=StorageRepairPhase::kNone;
unsigned export_progress_polls = 0;
esp_err_t input_error = ESP_OK, button_task_error = ESP_OK;
unsigned restarts = 0;
DisplayRecoveryPolicy recovery;
std::vector<TickType_t> waits;
bool Contains(const char* text) {
    for (const auto& line : frame.lines) if (line.text.find(text) != std::string::npos) return true;
    return false;
}
void Event(ButtonId id, ButtonEventType type, int64_t timestamp, int64_t duration = 0) {
    buttons.push_back({id, type, duration, false, timestamp, ++sequence});
}
TaskHandle_t xTaskGetCurrentTaskHandle() { return reinterpret_cast<void*>(1); }
int64_t esp_timer_get_time() { return now * 1000; }
void esp_restart() {
    CHECK(!operation_pending && outstanding == 0);
    ++restarts; throw Restart{};
}
namespace wqn {
esp_err_t InitButtonInput() { return input_error; }
esp_err_t StartButtonInputTask(TaskHandle_t target) {
    CHECK(target == xTaskGetCurrentTaskHandle()); return button_task_error;
}
bool ReceiveButtonEvent(ButtonEvent* out) {
    if (buttons.empty()) return false;
    *out = buttons.front(); buttons.pop_front(); return true;
}
}
namespace wqn::services {
esp_err_t StartStorageRecoveryService(TaskHandle_t target) {
    CHECK(target == xTaskGetCurrentTaskHandle());
    if (scenario == 5 && !startup_failed) { startup_failed = true; return ESP_ERR_NO_MEM; }
    return ESP_OK;
}
bool SubmitStorageRecoveryExport(StorageRecoveryExportKind kind, bool confirmed, uint32_t* id) {
    CHECK((scenario == 6 || scenario == 7 || scenario == 8 || scenario == 10 || scenario == 11) && !operation_pending && confirmed);
    CHECK(kind == ((scenario == 6 || scenario == 8) ? StorageRecoveryExportKind::kRaw : StorageRecoveryExportKind::kLogical));
    export_started = true; operation_pending = true; operation_ready = false;
    result = {}; *id = ++operation_count; result.operation_id = *id;
    result.operation = kind == StorageRecoveryExportKind::kRaw ? StorageRecoveryOperation::kExportRaw : StorageRecoveryOperation::kExportLogical;
    result.error = scenario == 7 ? ESP_ERR_INVALID_STATE : ESP_OK;
    result.exported.commit_acknowledged = scenario != 7; result.exported.source_complete = scenario != 7;
    result.exported.logical_manifest_verified = scenario == 10 || scenario == 11;
    result.exported.error = result.exported.source_error = result.exported.transfer_error = result.error;
    if (scenario==10) {
        result.exported.outbox_inspection_error=ESP_OK;
        result.exported.outbox[0].held=result.exported.outbox[0].archive_matches=true;
        result.exported.outbox[0].damaged_frames_scanned=true;
        result.exported.outbox[0].intact_observation_frames=7;
        result.exported.outbox[0].states={RecoveryJournalCopyState::kDamaged,RecoveryJournalCopyState::kDamaged,
            RecoveryJournalCopyState::kAbsent,RecoveryJournalCopyState::kUnpublished};
        result.exported.outbox[0].bytes={200,400,0,200};
    }
    result.exported.identity_available = true;
    result.exported.mac = {0x20, 0x6e, 0xf1, 0xb4, 0x88, 0x58};
    for (unsigned i = 0; i < 16; ++i) result.exported.capture_id[i] = 0x10 + i;
    for (unsigned i = 0; i < 32; ++i) {
        result.exported.firmware_elf_sha256[i] = 0x30 + i;
        result.exported.manifest_sha256[i] = 0x80 + i;
    }
    return true;
}
bool CancelStorageRecoveryExport(uint32_t id) {
    CHECK(scenario == 7 && export_started && operation_pending && result.operation_id == id);
    export_cancelled = true; return true;
}
bool SubmitStorageRecoveryPlanReceive(bool confirmed, uint32_t* id) {
    CHECK(scenario == 10 && confirmed && export_started && !operation_pending && plan_id == 0);
    operation_pending = true; operation_ready = false;
    result = {}; plan_id = *id = ++operation_count; result.operation_id = *id;
    result.operation = StorageRecoveryOperation::kReceiveVerificationPlan; result.error = ESP_OK;
    return true;
}
bool ReadStorageRecoveryPlan(uint32_t id, StorageRecoveryPlanSummary* summary) {
    CHECK(scenario == 10 && operation_ready && id == plan_id && id != 0);
    summary->kind = RecoveryVerificationKind::kNote;
    summary->mode = 1;
    summary->journal_role = wqn::runtime::RecoveryJournalCopyRole::kInterrupted;
    summary->review_candidate_journal = true;
    std::memcpy(summary->session_id.data(), "11111111-1111-1111-1111-111111111111", 37);
    return true;
}
bool SubmitStorageRecoveryVerification(uint32_t selected, bool confirmed, uint32_t* id) {
    CHECK(scenario == 10 && review_presented && confirmed && selected == plan_id && !operation_pending);
    operation_pending = true; operation_ready = false;
    result = {}; *id = ++operation_count; result.operation_id = *id;
    result.operation = StorageRecoveryOperation::kVerifyHistory; result.error = ESP_OK;
    return true;
}
bool ReadStorageRecoveryVerificationResult(uint32_t id, StorageRecoveryVerificationResult* verification) {
    CHECK(scenario == 10 && operation_ready && id == result.operation_id);
    verification->complete = true;
    verification->error = ESP_OK;
    verification->found_receipts = 2;
    verification->candidate_reviewed = true;
    verification->candidate_journal_error = ESP_OK;
    verification->candidate_acknowledgements = 1;
    verification->candidate_checkpoint_error = ESP_OK;
    verification->candidate_metadata_error = ESP_OK;
    verification->missing_receipts = 1;
    verification->install_targets = 2;
    verification->install_plan_error = ESP_OK;
    verification->install_plan_sha256.fill(0xab);
    return true;
}
bool SubmitStorageRecoveryMaterialPreserve(uint32_t verification_id,
    const std::array<uint8_t,32>& sha, bool confirmed, uint32_t* id) {
    CHECK(scenario==10 && material_presented && material_confirm_command && confirmed && !operation_pending);
    CHECK(verification_id==result.operation_id && result.operation==StorageRecoveryOperation::kVerifyHistory);
    CHECK(sha[0]==0xab && sha[31]==0xab);
    result={};
    *id=++operation_count;
    result.operation_id=*id;
    result.operation=StorageRecoveryOperation::kPreserveInstallMaterial;
    result.error=ESP_OK;
    operation_pending=true;
    operation_ready=false;
    return true;
}
bool SubmitStorageRecoveryInstallPreview(uint32_t* id) {
    CHECK((scenario==10 || scenario==12) && !operation_pending);
    operation_pending=true; operation_ready=false;
    result={}; *id=install_review_id=++operation_count; result.operation_id=*id;
    result.operation=StorageRecoveryOperation::kPreviewInstall; result.error=result.snapshot.error=ESP_OK;
    result.install.sha256.fill(0xab);
    result.snapshot.repair=result.install.status={install_phase,2,
        uint8_t(install_phase==StorageRepairPhase::kNone?0:2),
        uint8_t(install_phase==StorageRepairPhase::kRollingBack?1:install_phase==StorageRepairPhase::kRestored?2:0)};
    result.install.targets[0]={"/storage/nout.v1",true};
    result.install.targets[1]={"/storage/nses.v1",false};
    return true;
}
bool SubmitStorageRecoveryInstall(uint32_t review,RecoveryInstallAction action,bool confirmed,uint32_t* id) {
    CHECK(!operation_pending && install_presented && install_hold && confirmed && review==install_review_id &&
        result.operation==StorageRecoveryOperation::kPreviewInstall);
    install_hold=false;
    operation_pending=true; operation_ready=false;
    result={}; *id=++operation_count; result.operation_id=*id; result.error=result.snapshot.error=ESP_OK;
    if (action==RecoveryInstallAction::kPublish) {
        CHECK(scenario==10 && install_phase==StorageRepairPhase::kNone);
        install_phase=StorageRepairPhase::kPublished;
        result.operation=StorageRecoveryOperation::kPublishInstall;
    } else if (action==RecoveryInstallAction::kRollback) {
        CHECK(scenario==12 && install_phase==StorageRepairPhase::kRollingBack);
        install_phase=StorageRepairPhase::kRestored;
        result.operation=StorageRecoveryOperation::kRollbackInstall;
    } else {
        CHECK(install_phase==StorageRepairPhase::kPublished || install_phase==StorageRepairPhase::kRestored);
        install_phase=StorageRepairPhase::kNone;
        result.operation=StorageRecoveryOperation::kFinishInstall;
    }
    result.snapshot.repair.phase=install_phase;
    return true;
}
bool SubmitStorageRecoveryCandidateReceive(bool confirmed, uint32_t* id) {
    CHECK(scenario == 11 && candidate_presented && confirmed && export_started && !operation_pending);
    operation_pending = true; operation_ready = false;
    result = {}; *id = ++operation_count; result.operation_id = *id;
    result.operation = StorageRecoveryOperation::kReceiveCandidate; result.error = ESP_OK;
    result.candidate = {1438,4,true,false};
    return true;
}
bool CancelStorageRecoveryRead(uint32_t) { CHECK(false); return false; }
bool ReadStorageRecoveryExportProgress(uint32_t id, uint32_t* bytes) {
    if (!export_started || !operation_pending || id != result.operation_id) return false;
    ++export_progress_polls; *bytes = 1024; return true;
}
bool SubmitStorageRecoveryInspect(uint32_t* id) {
    CHECK((scenario < 8 || scenario >= 10) && !operation_pending); ++inspect_count;
    operation_pending = true; operation_ready = false;
    result = {}; *id = ++operation_count; result.operation_id = *id;
    result.operation = StorageRecoveryOperation::kInspect; result.error = ESP_OK;
    result.snapshot.error = ESP_OK; result.snapshot.generation_found = true;
    result.snapshot.observed_generation = scenario == 3 ? 4 : 2;
    result.snapshot.reset_policy = scenario == 3 ? StorageRecoveryResetPolicy::kNewerFirmwareRequired
                                                : StorageRecoveryResetPolicy::kAllowed;
    if (scenario >= 12) {
        result.snapshot.observed_generation = kStorageSchemaGeneration;
        result.snapshot.reset_policy = StorageRecoveryResetPolicy::kUnavailable;
        result.snapshot.repair = scenario == 12 ?
            StorageRepairStatus{StorageRepairPhase::kRollingBack, 2, 2, 1} :
            StorageRepairStatus{StorageRepairPhase::kUnreadable};
        if (scenario == 13) result.error = result.snapshot.error = ESP_FAIL;
    }
    return true;
}
bool SubmitStorageRecoveryReset(const StorageRecoverySnapshot& expected, uint32_t* id) {
    CHECK(!operation_pending && warning_presented && scenario != 3);
    CHECK(expected.observed_generation == 2);
    ++reset_count; operation_pending = true; operation_ready = false;
    result = {}; *id = ++operation_count; result.operation_id = *id;
    result.operation = StorageRecoveryOperation::kAuthorizeReset;
    result.error = scenario == 2 ? ESP_FAIL : ESP_OK;
    result.reset = {result.error, scenario == 2 ? StorageRecoveryResetOutcome::kUncertain
                                               : StorageRecoveryResetOutcome::kRecorded};
    return true;
}
bool ReadStorageRecoveryResult(StorageRecoveryResult* out) {
    if (!operation_pending || !operation_ready) return false;
    *out = result; return true;
}
bool AcknowledgeStorageRecoveryResult(uint32_t id) {
    CHECK(operation_pending && operation_ready && result.operation_id == id);
    operation_pending = operation_ready = false; return true;
}
}
namespace device_ui_internal {
void* g_display_result_queue = reinterpret_cast<void*>(2);
std::string FrameSignature(const UiFrame& input) {
    std::string signature;
    for (const auto& line : input.lines) signature += line.text;
    return signature;
}
DisplaySubmission RequestEpdUiRefresh(const UiFrame& input, const std::string& signature,
    DisplayRevision revision, RefreshSchedule, WaveformRequirement waveform) {
    CHECK(outstanding == 0 && revision != 0 && waveform == WaveformRequirement::kFull);
    CHECK(signature == FrameSignature(input) && input.prefer_full_refresh);
    CHECK(recovery.TryBegin(now));
    frame = input; outstanding = revision; display_pending = true;
    if (Contains("有维修待复查") || Contains("维修状态无法读取")) {
        saw_repair_hold = true;
        CHECK(scenario >= 12 && Contains("清除本地数据（不可用）"));
        CHECK(!Contains("重启将继续清除"));
    }
    if (Contains("写入 2/2，回滚 1/2 待复查")) {
        saw_repair_progress = true;
        CHECK(scenario == 12);
    }
    if (Contains("导出设备信息")) {
        saw_export_identity = true;
        CHECK(Contains("MAC 20:6e:f1:b4:88:58"));
        CHECK(Contains("101112131415161718191a1b1c1d1e1f"));
        CHECK(Contains("303132333435363738393a3b3c3d3e3f"));
        CHECK(Contains("404142434445464748494a4b4c4d4e4f"));
        CHECK(frame.lines.size() <= 10);
    }
    if (Contains("manifest SHA-256")) {
        saw_export_digest = true;
        CHECK(result.exported.commit_acknowledged);
        CHECK(Contains("808182838485868788898a8b8c8d8e8f"));
        CHECK(Contains("909192939495969798999a9b9c9d9e9f"));
        CHECK(frame.lines.size() <= 9);
    }
    if (Contains("保全本次维修材料")) {
        CHECK(scenario==10 && Contains("安装计划 SHA-256") && frame.lines.size()<=8);
        CHECK(Contains("abababababababababababababababab"));
    }
    if (Contains("Word 学习记录副本")) {
        saw_word_outbox=true;
        CHECK(Contains("发布恢复副本") && Contains("400 B") && Contains("未发布") &&
              Contains("7 个完整观察帧待对账（含重复）"));
    }
    if (Contains("Note 学习记录副本")) {
        saw_note_outbox=true;
        CHECK(Contains("尚未与保全证据对齐") && !Contains("原件已保全"));
    }
    if (Contains("目标 2 项")) {
        install_review=true;
        CHECK(Contains("abababababababababababababababab") &&
            Contains("nout.v1 保全") && Contains("nses.v1 原缺"));
    }
    if (Contains("联网只读核验")) {
        CHECK(Contains("Note 最近") && Contains("记录来源：nout.rec") && Contains("暂存候选的 ACK 和检查点") && frame.lines.size() == 9);
        CHECK(frame.lines[4].text + frame.lines[5].text == "11111111-1111-1111-1111-111111111111");
    }
    return {true, revision, waveform, 0};
}
void AcknowledgeDisplayResult(DisplayRevision revision) {
    CHECK(received == revision && outstanding == revision);
    outstanding = received = 0;
}
DisplayRecoveryStatus CopyDisplayRecoveryStatus() { return recovery.status(); }
bool RequestDisplayRecovery(int64_t input) { return recovery.RequestProbe(input, now); }
}
int xQueueReceive(void* queue, DisplayResult* out, TickType_t wait) {
    CHECK(queue == g_display_result_queue && wait == 0);
    if (results.empty()) return pdFALSE;
    *out = results.front(); results.pop_front(); received = out->revision; return pdTRUE;
}
uint32_t ulTaskNotifyTake(int clear, TickType_t delay) {
    CHECK(clear == pdTRUE);
    if (++steps > 150) throw Exhausted{};
    waits.push_back(delay);
    if (display_pending) {
        CHECK(delay == pdMS_TO_TICKS(50));
        display_pending = false;
        const bool warning = Contains("确认清除全部");
        const bool outcome = Contains("重置请求已保存") || Contains("重置请求可能已保存");
        // Inject an event produced before the success ACK. It must not consent
        // merely because its consumption occurs after that ACK.
        if (outcome && !stale_outcome) {
            Event(ButtonId::kConfirm, ButtonEventType::kShortPress, now);
            stale_outcome = true;
        }
        now += 50;
        const bool plan_review = Contains("联网只读核验");
        const bool material_review = Contains("保全本次维修材料");
        const bool confirm_install=Contains("按住确认满 2 秒") &&
            (Contains("将候选写入学习主文件") || Contains("从保全材料恢复原主文件") || Contains("核验文件后结束维修"));
        if (confirm_install && !stale_install) {
            stale_install=true;
            Event(ButtonId::kConfirm,ButtonEventType::kPress,now);
            now+=2500;
            Event(ButtonId::kConfirm,ButtonEventType::kRelease,now,2500);
        }
        const bool fail_review = scenario == 10 && plan_review && !failed_review;
        if (fail_review) {
            CHECK(operation_count == 3);
            failed_review = true;
            Event(ButtonId::kConfirm, ButtonEventType::kPress, now);
            now += 2500;
            Event(ButtonId::kConfirm, ButtonEventType::kRelease, now, 2500);
        }
        if (material_review && !stale_material) {
            stale_material=true;
            Event(ButtonId::kConfirm, ButtonEventType::kPress, now);
            now+=2500;
            Event(ButtonId::kConfirm, ButtonEventType::kRelease, now, 2500);
        }
        const bool fail = (scenario == 1 && warning && attempts++ == 0) ||
                          (scenario == 4 && attempts++ < 4) || fail_review;
        if (fail) {
            recovery.Failed(now);
            results.push_back({outstanding, DisplayStatus::kFailed, 0, 0, ESP_FAIL});
        } else {
            recovery.Presented();
            results.push_back({outstanding, DisplayStatus::kPresented, outstanding, 0, ESP_OK});
            if (warning) warning_presented = true;
            if (plan_review) review_presented = true;
            if (material_review) material_presented=true;
            install_presented=confirm_install;
            if (Contains("维修材料已保全并读回")) saw_material=true;
            if (Contains("接收本次导出的维修候选")) candidate_presented = true;
            if (Contains("候选已暂存")) {
                CHECK(Contains("等待独立核验") && Contains("1438 B") && Contains("可能未收到"));
                saw_candidate = true;
            }
            if (Contains("只读核验完成")) {
                CHECK(Contains("已匹配 2") && Contains("缺失 1") && Contains("候选日志已核对 1 条 ACK") && Contains("候选检查点已复算") &&
                    Contains("候选清单和证明已核对") && Contains("安装计划 2 项 · abababab"));
                saw_verification = true;
            }
            if (Contains("重置请求可能已保存")) saw_uncertain = true;
            if (Contains("诊断状态已输出串口")) saw_diagnostics = true;
        }
        return 1;
    }
    if (operation_pending && !operation_ready) {
        if (scenario == 7 && export_started && !export_cancelled) {
            now += 10; Event(ButtonId::kUp, ButtonEventType::kPress, now); return 1;
        }
        now += 10; operation_ready = true; return 1;
    }
    if (recovery.status().paused) {
        CHECK(delay == portMAX_DELAY);
        CHECK(!paused_probe); paused_probe = true;
        now += 1100; Event(ButtonId::kConfirm, ButtonEventType::kPress, now);
        return 1;
    }
    if (recovery.status().HasPendingRetry()) {
        CHECK(delay != portMAX_DELAY);
        if (scenario == 1 && !stale_warning) {
            CHECK(!warning_presented && reset_count == 0);
            Event(ButtonId::kConfirm, ButtonEventType::kPress, now + 1);
            now += 2501;
            Event(ButtonId::kConfirm, ButtonEventType::kRelease, now, 2500);
            stale_warning = true;
        } else now += static_cast<int64_t>(delay) * 1000 / configTICK_RATE_HZ + 1;
        return 1;
    }
    CHECK(delay == portMAX_DELAY); // Idle has no permanent 50 ms polling.
    if (commands.empty()) throw Exhausted{};
    now += 20;
    const auto command = commands.front(); commands.pop_front();
    if (command == Down || command == Up)
        Event(command == Down ? ButtonId::kDownPower : ButtonId::kUp, ButtonEventType::kShortPress, now);
    if (command == Confirm) Event(ButtonId::kConfirm, ButtonEventType::kShortPress, now);
    if (command == Press) Event(ButtonId::kConfirm, ButtonEventType::kPress, now);
    if (command == Hold) {
        if (Contains("保全本次维修材料")) material_confirm_command=true;
        if (install_presented) install_hold=true;
        Event(ButtonId::kConfirm, ButtonEventType::kPress, now);
        now += 2500; Event(ButtonId::kConfirm, ButtonEventType::kRelease, now, 2500);
    }
    return 1;
}
int main() {
    for (scenario = 0; scenario < 14; ++scenario) {
        now = 100; sequence = 0; operation_count = inspect_count = reset_count = steps = attempts = 0;
        outstanding = received = 0; frame.lines.clear(); buttons.clear(); results.clear(); waits.clear();
        operation_pending = operation_ready = display_pending = false;
        warning_presented = stale_warning = stale_outcome = saw_uncertain = saw_diagnostics = paused_probe = false;
        saw_repair_hold = saw_repair_progress = false;
        startup_failed = export_started = export_cancelled = false; export_progress_polls = 0;
        saw_export_identity = saw_export_digest = saw_word_outbox = saw_note_outbox = false;
        review_presented = saw_verification = failed_review = false; plan_id = 0;
        candidate_presented = saw_candidate = false;
        material_presented = saw_material = stale_material = false;
        material_confirm_command = false;
        install_review=install_presented=stale_install=install_hold=false;
        install_review_id=0;
        install_phase=scenario==12?StorageRepairPhase::kRollingBack:StorageRepairPhase::kNone;
        recovery = {};
        if (scenario == 0) commands = {Confirm, Confirm, Down, Confirm, Press, Confirm};
        else if (scenario == 3) commands = {Down, Down, Down, Confirm, Up, Up, Confirm, Press, Confirm};
        else if (scenario == 4) commands = {Down, Confirm, Press, Confirm};
        else if (scenario == 5) commands = {Confirm, Confirm, Confirm, Down, Confirm, Press, Confirm};
        else if (scenario == 6) commands = {Down, Down, Confirm, Down, Press, Confirm, Hold, Down, Down, Down, Confirm, Up, Confirm, Press, Confirm};
        else if (scenario == 8) commands = {Confirm, Hold, Down, Down, Down, Confirm, Down, Confirm, Press, Confirm};
        else if (scenario == 9) commands = {Down, Confirm, Press, Confirm};
        else if (scenario == 10) commands = {Down, Down, Confirm, Press, Confirm, Hold,
            Down, Down, Down, Down, Up, Press, Confirm, Hold, Hold, Down, Hold,
            Press, Confirm, Press, Confirm, Hold, Press, Confirm, Press, Confirm, Hold, Press, Confirm};
        else if (scenario == 11) commands = {Down, Down, Confirm, Press, Confirm, Hold,
            Down, Down, Press, Confirm, Hold, Confirm, Up, Up, Confirm, Press, Confirm};
        else if (scenario == 12) commands = {Confirm, Confirm, Down, Down, Down, Confirm, Press, Confirm, Hold,
            Press, Confirm, Press, Confirm, Hold, Press, Confirm};
        else if (scenario == 13) commands = {Confirm, Confirm, Down, Down, Down, Confirm, Hold,
            Up, Up, Confirm, Press, Confirm};
        else if (scenario == 7) commands = {Down, Down, Confirm, Press, Confirm, Hold, Confirm, Up, Confirm, Press, Confirm};
        else commands = {Down, Down, Down, Confirm, Hold, Press, Confirm};
        const unsigned before = restarts;
        try { RunStorageRecoveryUi(scenario == 8 ? ESP_OK : ESP_FAIL, scenario == 8 || scenario == 9); CHECK(false); }
        catch (const Restart&) {}
        catch (const Exhausted&) { CHECK(false); }
        CHECK(restarts == before+1 && commands.empty());
        CHECK(reset_count == ((scenario == 1 || scenario == 2) ? 1 : 0));
        CHECK(scenario != 0 || (inspect_count == 2 && saw_diagnostics));
        CHECK(scenario != 1 || (stale_warning && warning_presented && stale_outcome));
        CHECK(scenario != 2 || (saw_uncertain && stale_outcome));
        CHECK(scenario != 4 || paused_probe);
        CHECK(scenario < 6 || scenario == 9 || scenario >= 12 || (export_started && export_progress_polls != 0));
        CHECK(scenario != 7 || export_cancelled);
        CHECK(scenario != 11 || (candidate_presented && saw_candidate));
        CHECK((scenario != 6 && scenario != 8) || (saw_export_identity && saw_export_digest));
        CHECK(scenario != 7 || !saw_export_digest);
        CHECK((scenario != 8 && scenario != 9) || (inspect_count == 0 && reset_count == 0));
        CHECK(scenario != 10 || (inspect_count == 1 && failed_review && review_presented && saw_verification));
        CHECK(scenario != 10 || (material_presented && stale_material && saw_material));
        CHECK(scenario != 10 || (saw_word_outbox && saw_note_outbox));
        CHECK(scenario != 5 || (startup_failed && saw_diagnostics && inspect_count == 1));
        CHECK(scenario < 12 || (saw_repair_hold && (saw_repair_progress == (scenario == 12)) && !warning_presented));
        CHECK((scenario!=10 && scenario!=12) ||
            (install_review && stale_install && install_phase==StorageRepairPhase::kNone));
    }
    const auto inspected = inspect_count;
    input_error = ESP_FAIL; CHECK(RunStorageRecoveryUi(ESP_FAIL) == ESP_FAIL);
    input_error = ESP_OK; button_task_error = ESP_ERR_NO_MEM;
    CHECK(RunStorageRecoveryUi(ESP_FAIL) == ESP_ERR_NO_MEM);
    CHECK(inspect_count == inspected && !operation_pending);
    std::printf("Storage recovery UI: %u checks, %u failures (NOT HIL)\n", checks, failures);
    return failures ? 1 : 0;
}
