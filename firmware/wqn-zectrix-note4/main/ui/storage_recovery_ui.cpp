#include "ui/storage_recovery_ui.h"

#include <cstdio>
#include <cstring>
#include <optional>

#include "button_input.h"
#include "esp_system.h"
#include "services/storage_recovery_service.h"
#include "ui/storage_recovery_model.h"
#include "ui/ui_internal.h"

namespace device_ui_internal {
namespace {
using Model = StorageRecoveryModel;
using Page = Model::Page;
using Action = Model::Action;
using Policy = wqn::runtime::StorageRecoveryResetPolicy;
using Repair = wqn::runtime::StorageRepairPhase;
constexpr char kTag[] = "storage_recovery_ui";

const char* VerificationScope(const wqn::services::StorageRecoveryPlanSessionSummary& plan)
{
    using Kind = wqn::services::RecoveryVerificationKind;
    static constexpr const char* word[] = {"Word 顺序", "Word 随机", "Word 查词",
        "Word 复习", "Word 新词", "Word 洗牌", "Word 错词"};
    if (plan.kind == Kind::kNote) return plan.mode == 0 ? "Note 顺序" : "Note 最近";
    if (plan.kind == Kind::kLocalWord) return plan.mode == 0 ? "Word 离线顺序" : "Word 离线洗牌";
    return plan.mode < sizeof(word)/sizeof(word[0]) ? word[plan.mode] : "Word";
}

const char* VerificationPhase(wqn::services::RecoveryVerificationPhase phase)
{
    using Phase = wqn::services::RecoveryVerificationPhase;
    switch (phase) {
        case Phase::kExport: return "导出清单";
        case Phase::kOriginals: return "本地原件";
        case Phase::kHistory: return "云端历史";
        case Phase::kRecheck: return "原件复查";
        case Phase::kComplete: return "结果交付";
    }
    return "核验";
}

const char* InstallOperationName(Action action,Repair phase)
{
    if (action==Action::kRollbackInstall) return phase==Repair::kRollingBack?"继续回滚":"回滚维修";
    if (action==Action::kFinishInstall) return "结束维修";
    return phase==Repair::kNone?"安装维修候选":"继续安装";
}

const char* OutboxCopyDescription(wqn::runtime::RecoveryJournalCopyState state)
{
    using State=wqn::runtime::RecoveryJournalCopyState;
    switch (state) {
        case State::kUnchecked: return "尚未核对";
        case State::kAbsent: return "缺失";
        case State::kReadable: return "可解读";
        case State::kDamaged: return "损坏";
        case State::kUnsupported: return "格式或内容待确认";
        case State::kIoUncertain: return "读取不确定";
        case State::kLimit: return "超出核验资源";
        case State::kUnpublished: return "未发布";
    }
    return "未知";
}

void Hex16(const uint8_t* bytes, char (&text)[33])
{
    constexpr char digits[] = "0123456789abcdef";
    for (size_t index = 0; index < 16; ++index) {
        text[index * 2] = digits[bytes[index] >> 4];
        text[index * 2 + 1] = digits[bytes[index] & 15];
    }
    text[32] = '\0';
}

[[gnu::noinline]] void BuildRecoveryFrame(const Model& model, esp_err_t boot_error, wqn::UiFrame* frame)
{
    frame->screen = wqn::UiScreen::kProvisioning;
    frame->prefer_full_refresh = true;
    frame->lines.clear();
    auto line = [frame](const char* text, wqn::UiTextStyle style = wqn::UiTextStyle::kBody) {
        frame->lines.push_back({style, text});
    };
    char text[100];
    line(model.preservation_only() ? "数据保全" : "存储恢复", wqn::UiTextStyle::kTitle);
    if (model.page() == Page::kOverview) {
        if (model.preservation_only()) {
            line("常规启动已暂停。未初始化或挂载业务存储。", wqn::UiTextStyle::kWrappedBody);
            line("松开上键，再选择操作。");
            if (boot_error != ESP_OK) line("启动按键检查异常，已保留数据。", wqn::UiTextStyle::kWarning);
            line(model.selection() == 0 ? "> 保全原始镜像到电脑" : "  保全原始镜像到电脑");
            line(model.selection() == 1 ? "> 重启正常启动" : "  重启正常启动");
            return;
        }
        std::snprintf(text, sizeof(text), "启动错误：%s", esp_err_to_name(boot_error));
        line(text, wqn::UiTextStyle::kWarning);
        if (model.snapshot().reset_policy == Policy::kNewerFirmwareRequired)
            line("数据版本较新，请使用更新固件。");
        else if (model.snapshot().repair.phase == Repair::kUnreadable)
            line("维修状态无法读取，已保留本地数据。", wqn::UiTextStyle::kWrappedBody);
        else if (model.snapshot().repair.phase != Repair::kNone)
            line("有维修待复查，已暂停启动和清除。", wqn::UiTextStyle::kWrappedBody);
        else if (model.snapshot().reset_policy == Policy::kAlreadyPending)
            line("已有重置请求；重启将继续清除。");
        else if (!model.CanReset()) line("诊断未就绪，暂不可清除数据。");
        static constexpr const char* items[] = {
            "导出诊断到串口", "重启并重试", "保全数据到电脑", "清除本地数据"};
        for (unsigned index = 0; index < 4; ++index) {
            std::snprintf(text, sizeof(text), "%s%s%s", model.selection() == index ? "> " : "  ",
                items[index], index == 3 && !model.CanReset() ? "（不可用）" : "");
            line(text, model.selection() == index ? wqn::UiTextStyle::kSelected : wqn::UiTextStyle::kBody);
        }
    } else if (model.page() == Page::kConfirmReset) {
        line("确认清除全部本地数据？", wqn::UiTextStyle::kWarning);
        line("将删除 WiFi、配对、学习包和未同步记录。", wqn::UiTextStyle::kWrappedBody);
        line("操作无法撤销，需要重新配网。");
        line("按住确认满 2 秒，再松开。");
        line("按上键取消。");
    } else if (model.page() == Page::kConfirmRestart) {
        line(model.preservation_only() ? "恢复常规启动？" : "确认重启并重新检查存储？");
        if (model.snapshot().repair.phase != Repair::kNone)
            line("维修记录保留，重启后仍需复查。", wqn::UiTextStyle::kWrappedBody);
        else
            line("若先前已确认重置，重启将继续清除数据。", wqn::UiTextStyle::kWrappedBody);
        line("短按确认重启，按上键返回。");
    } else if (model.page() == Page::kPreservation) {
        line(model.export_raw() ? "  学习记录与上下文" : "> 学习记录与上下文");
        line(model.export_raw() ? "> 完整主 Flash 原始镜像" : "  完整主 Flash 原始镜像");
        line("学习数据不可读取时，可选择原始镜像。", wqn::UiTextStyle::kWrappedBody);
        line("下键切换，确认继续，上键返回。");
    } else if (model.page() == Page::kConfirmExport) {
        line(model.export_raw() ? "导出原始主 Flash 镜像？" : "导出学习记录与上下文？", wqn::UiTextStyle::kWarning);
        line(model.export_raw() ? "镜像可能包含 WiFi 与配对凭据，请保存在可信电脑。" :
            "内容包含本机学习记录，请保存在可信电脑。", wqn::UiTextStyle::kWrappedBody);
        line("连接 USB，并启动电脑接收工具。");
        line("按住确认满 2 秒，再松开。上键取消。");
    } else if (model.page() == Page::kExportResult) {
        const auto& result = model.export_result();
        if (result.commit_acknowledged) {
            line(result.source_complete ? "电脑已校验并保存证据。" : "电脑已保存未完成的证据，源数据仍需检查。", wqn::UiTextStyle::kWrappedBody);
            if (model.error() != ESP_OK) line("设备结束流程未完成，请保留接收结果。");
            std::snprintf(text, sizeof(text), "保存校验：%02x%02x%02x%02x",
                result.manifest_sha256[0], result.manifest_sha256[1], result.manifest_sha256[2], result.manifest_sha256[3]); line(text);
        } else line("导出未确认，电脑可能保留部分数据。", wqn::UiTextStyle::kWrappedBody);
        if (result.logical_manifest_verified && result.outbox_inspection_error == ESP_OK &&
            (result.outbox[0].held || result.outbox[1].held))
            line("有学习记录待维修，原件已保全。", wqn::UiTextStyle::kWarning);
        else if (result.logical_manifest_verified && result.outbox_inspection_error != ESP_OK)
            line("学习记录副本核对未完成。");
        line("本地数据未清除。重启可恢复 USB 日志。");
        if (model.CanReceivePlan()) {
            line("确认接收核验计划，下键查看摘要，上键返回。", wqn::UiTextStyle::kWrappedBody);
        } else line(result.identity_available ? "下键查看核对信息，短按确认返回。" : "短按确认返回。");
    } else if (model.page() == Page::kExportIdentity) {
        const auto& result = model.export_result();
        if (!result.identity_available) {
            line("本次导出没有可核对的设备信息。");
            return;
        }
        line("导出设备信息");
        std::snprintf(text, sizeof(text), "MAC %02x:%02x:%02x:%02x:%02x:%02x",
            result.mac[0], result.mac[1], result.mac[2], result.mac[3], result.mac[4], result.mac[5]); line(text);
        char hex[33];
        line("捕获编号"); Hex16(result.capture_id.data(), hex); line(hex);
        line("固件 ELF SHA-256");
        Hex16(result.firmware_elf_sha256.data(), hex); line(hex);
        Hex16(result.firmware_elf_sha256.data() + 16, hex); line(hex);
        line("请与电脑保全包逐项核对。", wqn::UiTextStyle::kWrappedBody);
    } else if (model.page() == Page::kExportDigest) {
        const auto& result = model.export_result();
        if (!result.identity_available || !result.commit_acknowledged) {
            line("本次导出尚无电脑确认的保存摘要。");
            return;
        }
        line(result.source_complete ? "已保存证据的完整摘要" : "已保存的未完成证据摘要");
        line("manifest SHA-256");
        char hex[33];
        Hex16(result.manifest_sha256.data(), hex); line(hex);
        Hex16(result.manifest_sha256.data() + 16, hex); line(hex);
        line("请与电脑显示的完整摘要逐项核对。", wqn::UiTextStyle::kWrappedBody);
        line("摘要一致不代表数据已维修。", wqn::UiTextStyle::kWrappedBody);
        if (result.logical_manifest_verified && result.outbox_inspection_error == ESP_OK)
            line("下键查看学习记录副本。");
        if (model.CanStageCandidate()) line("确认暂存维修候选。");
    } else if (model.page() == Page::kExportWordOutbox || model.page() == Page::kExportNoteOutbox) {
        const bool word=model.page()==Page::kExportWordOutbox;
        const auto& status=model.export_result().outbox[word?0:1];
        line(word?"Word 学习记录副本":"Note 学习记录副本");
        constexpr const char* labels[]{"主文件", "发布恢复副本", "备份", "暂存"};
        for(size_t index=0;index<status.states.size();++index){
            std::snprintf(text,sizeof(text),"%s  %s  %u B",labels[index],
                OutboxCopyDescription(status.states[index]),static_cast<unsigned>(status.bytes[index]));
            line(text);
        }
        if(status.damaged_frames_scanned&&status.intact_observation_frames){
            std::snprintf(text,sizeof(text),"已保全。%lu 个完整观察帧待对账（含重复）。",
                static_cast<unsigned long>(status.intact_observation_frames));
            line(text,wqn::UiTextStyle::kWrappedBody);
        } else if(status.held)line("当前无可用发布副本，原件已保全。",wqn::UiTextStyle::kWarning);
        else if(status.archive_matches)line("当前副本与保全证据一致。");
        else line("当前副本尚未与保全证据对齐。",wqn::UiTextStyle::kWarning);
        line(word?"下键查看 Note，上键返回。":"下键回到导出结果，上键返回。");
    } else if (model.page() == Page::kConfirmCandidate) {
        line("接收本次导出的维修候选？");
        line("连接 USB，启动电脑端候选发送工具。", wqn::UiTextStyle::kWrappedBody);
        line("候选仍需复验和安装确认。");
        line("按住确认满 2 秒，再松开。上键返回。");
    } else if (model.page() == Page::kCandidateResult) {
        const auto& candidate = model.candidate();
        if (candidate.staged) {
            if (candidate.source_observations) {
                std::snprintf(text,sizeof(text),"已核对 %u 条来源，待核验回执。",unsigned(candidate.source_observations));
                line(text,wqn::UiTextStyle::kWrappedBody);
            } else line("候选已暂存，等待独立核验。");
            std::snprintf(text, sizeof(text), "%u 个文件，共 %lu B", unsigned(candidate.files),
                static_cast<unsigned long>(candidate.wire_bytes));
            line(text);
            if (!candidate.status_sent) line("电脑可能未收到暂存结果。");
        } else {
            line("候选暂存未完成。");
            std::snprintf(text, sizeof(text), "状态：%s", esp_err_to_name(model.error()));
            line(text);
        }
        line("确认返回导出结果。");
    } else if (model.page() == Page::kConfirmPlanReceive) {
        line("接收本次导出的核验计划？");
        line("连接 USB，启动电脑端核验计划工具。", wqn::UiTextStyle::kWrappedBody);
        line("按住确认满 2 秒，再松开。上键返回。");
    } else if (model.page() == Page::kReviewPlan) {
        line("联网只读核验", wqn::UiTextStyle::kWarning);
        const auto& plan=model.plan();
        const auto& entry=plan.Session(model.plan_index());
        line(VerificationScope(entry));
        if (plan.sessions>1) {
            std::snprintf(text,sizeof(text),"会话 %u/%u",unsigned(model.plan_index()+1),unsigned(plan.sessions));
            line(text);
        } else line("会话编号");
        const char* session = entry.session_id.data();
        std::snprintf(text, sizeof(text), "%.18s", session); line(text);
        line(session + 18);
        const auto domain = entry.kind == wqn::services::RecoveryVerificationKind::kNote
            ? wqn::runtime::RecoveryJournalDomain::kNote : wqn::runtime::RecoveryJournalDomain::kWord;
        const char* path = wqn::runtime::RecoveryJournalCopyPath(domain, model.plan().journal_role);
        if(plan.damaged_observations){
            std::snprintf(text,sizeof(text),"损坏副本中核验 %u 条观察",unsigned(plan.damaged_observations));
            line(text);
        } else if (path) {
            std::snprintf(text, sizeof(text), "记录来源：%s", path + sizeof("/storage/") - 1);
            line(text);
        }
        if (plan.reconstructed) line("逐条核验重建记录、云端回执和检查点。");
        else if (plan.review_candidate_journal) line("同时核对暂存候选的 ACK 和检查点。");
        line(model.plan_index()+1<plan.sessions ? "下键查看下一会话。上键取消。" :
            "按住确认满 2 秒，再松开。上键取消。");
    } else if (model.page() == Page::kPlanError) {
        line("核验计划接收失败、取消或已过期。", wqn::UiTextStyle::kWrappedBody);
        std::snprintf(text, sizeof(text), "状态：%s", esp_err_to_name(model.error())); line(text);
        line("确认返回导出结果，可重新接收。");
    } else if (model.page() == Page::kVerificationResult) {
        const auto& result = model.verification();
        if (result.complete) {
            if(result.damaged_observations){
                std::snprintf(text,sizeof(text),"已只读核验 %u 条损坏副本观察",unsigned(result.damaged_observations));
                line(text);
            } else if (result.verified_sessions>1) {
                std::snprintf(text,sizeof(text),"已只读核验 %u 个会话",unsigned(result.verified_sessions));
                line(text);
            } else line("只读核验完成");
            std::snprintf(text, sizeof(text), "回执  已匹配 %u  缺失 %u  冲突 %u",
                unsigned(result.found_receipts), unsigned(result.missing_receipts), unsigned(result.conflicting_receipts));
            line(text);
            std::snprintf(text, sizeof(text), "其他会话记录 %u", unsigned(result.other_session_observations));
            line(text);
            line("尚待处理的原始记录已保留。");
            if (result.candidate_reviewed) {
                if (result.candidate_journal_error == ESP_OK) {
                    std::snprintf(text, sizeof(text), "候选日志已核对 %u 条 ACK",
                        unsigned(result.candidate_acknowledgements));
                } else {
                    std::snprintf(text, sizeof(text), "候选日志待处理：%s",
                        esp_err_to_name(result.candidate_journal_error));
                }
                line(text);
                if (result.candidate_journal_error == ESP_OK) {
                    if (result.candidate_checkpoint_error == ESP_OK) {
                        line("候选检查点已复算。");
                    } else {
                        std::snprintf(text, sizeof(text), "候选检查点待处理：%s",
                            esp_err_to_name(result.candidate_checkpoint_error));
                        line(text);
                    }
                    if (result.candidate_metadata_error == ESP_OK) {
                        line(result.reconstructed ? "重建来源和入选记录已核对。" : "候选清单和证明已核对。");
                    } else {
                        std::snprintf(text, sizeof(text), "候选文件待处理：%s",
                            esp_err_to_name(result.candidate_metadata_error));
                        line(text);
                    }
                }
            }
            if (result.install_plan_error==ESP_OK && result.install_targets!=0) {
                const auto& digest = result.install_plan_sha256;
                std::snprintf(text,sizeof(text),"安装计划 %u 项 · %02x%02x%02x%02x",
                    unsigned(result.install_targets),digest[0],digest[1],digest[2],digest[3]);
                line(text);
            }
        } else {
            std::snprintf(text, sizeof(text), "%s未完成", VerificationPhase(result.phase)); line(text);
            std::snprintf(text, sizeof(text), "%s  HTTP %d", esp_err_to_name(result.error), result.http_status); line(text);
            line("请保留原始数据和导出证据。");
        }
        line(model.CanPreserveMaterial() ? "下键查看保全确认，确认返回。" : "确认返回导出结果。");
    } else if (model.page()==Page::kConfirmMaterial) {
        line("保全本次维修材料");
        if (model.verification().reconstructed) {
            line("另存重建候选、原主文件和原始日志副本。",wqn::UiTextStyle::kWrappedBody);
        } else {
            std::snprintf(text,sizeof(text),"另存候选和 %u 项原主文件状态。",unsigned(model.verification().install_targets));
            line(text,wqn::UiTextStyle::kWrappedBody);
        }
        line("安装计划 SHA-256");
        char hex[33];
        const auto& digest=model.verification().install_plan_sha256;
        Hex16(digest.data(),hex); line(hex);
        Hex16(digest.data()+16,hex); line(hex);
        line("按住确认满 2 秒，再松开。上键取消。");
    } else if (model.page()==Page::kMaterialResult) {
        if (model.error()==ESP_OK) {
            line("维修材料已保全并读回。");
            line("短按确认查看安装计划，上键返回。");
        } else {
            line("维修材料待复查。",wqn::UiTextStyle::kWarning);
            std::snprintf(text,sizeof(text),"状态：%s",esp_err_to_name(model.error())); line(text);
            line("确认返回导出结果。");
        }
    } else if (model.page()==Page::kReviewInstall || model.page()==Page::kConfirmInstall) {
        const bool confirming=model.page()==Page::kConfirmInstall;
        const auto& plan=model.install();
        const auto action=model.install_action();
        line(InstallOperationName(action,plan.status.phase),wqn::UiTextStyle::kSelected);
        char hex[33];
        Hex16(plan.sha256.data(),hex); line(hex);
        Hex16(plan.sha256.data()+16,hex); line(hex);
        if (confirming) {
            if (action==Action::kFinishInstall) line("核验文件后结束维修，允许重启。");
            else if (action==Action::kRollbackInstall) line("从保全材料恢复原主文件状态。");
            else line("将候选写入学习主文件。",wqn::UiTextStyle::kWarning);
            line("按住确认满 2 秒，再松开。上键取消。");
        } else {
            std::snprintf(text,sizeof(text),"目标 %u 项 · 已写 %u · 已恢复 %u",
                unsigned(plan.status.targets),unsigned(plan.status.published),unsigned(plan.status.restored));
            line(text);
            for (uint8_t i=0;i<plan.status.targets;i+=2) {
                const auto& a=plan.targets[i];
                const auto* b=i+1<plan.status.targets?&plan.targets[i+1]:nullptr;
                std::snprintf(text,sizeof(text),"%s%s%s%s%s",std::strrchr(a.path,'/')+1,
                    a.original_present?" 保全":" 原缺",b?"  ":"",b?std::strrchr(b->path,'/')+1:"",
                    b?(b->original_present?" 保全":" 原缺"):"");
                line(text);
            }
            line(model.has_install_choice()?"下键切换操作，确认继续。":"短按确认继续，上键返回。");
        }
    } else if (model.page()==Page::kInstallResult) {
        if (model.install_finalized()) {
            line("已核验文件并结束维修。");
            line("短按确认重启。");
        } else {
            const auto phase=model.snapshot().repair.phase;
            if (model.error()!=ESP_OK) {
                std::snprintf(text,sizeof(text),"维修待复查 · %s",esp_err_to_name(model.error()));
                line(text,wqn::UiTextStyle::kWrappedBody);
            } else line(phase==Repair::kRestored?"已恢复原主文件。":"已写入并核验候选。");
            line(model.HasPendingInstall() || model.material_preserved()?
                "确认复查维修，上键返回。":"上键返回。");
        }
    } else if (model.page() == Page::kDiagnostics) {
        std::snprintf(text, sizeof(text), "读取结果：%s", esp_err_to_name(model.error())); line(text);
        std::snprintf(text, sizeof(text), "数据版本：%lu / 固件支持：%lu",
            static_cast<unsigned long>(model.snapshot().observed_generation),
            static_cast<unsigned long>(wqn::runtime::kStorageSchemaGeneration)); line(text);
        const auto& repair = model.snapshot().repair;
        if (repair.targets != 0) {
            std::snprintf(text, sizeof(text), "写入 %u/%u，回滚 %u/%u 待复查",
                unsigned(repair.published), unsigned(repair.targets),
                unsigned(repair.restored), unsigned(repair.targets));
            line(text);
        }
        line("诊断状态已输出串口，请保存日志。");
        line("本次诊断不含业务数据或凭据。");
        line("短按确认返回。");
    } else if (model.page() == Page::kBusy) {
        if (model.exporting()) {
            line(model.cancel_requested() ? "正在停止导出…" : "等待电脑接收或正在导出…");
            std::snprintf(text, sizeof(text), "电脑已落盘：%lu KiB", static_cast<unsigned long>(model.exported_bytes()/1024)); line(text);
            line("上键可停止；请保留电脑接收结果。");
        } else if (model.reading()) {
            line(model.cancel_requested() ? "正在停止…" :
                model.operation() == Action::kReceivePlan ? "等待电脑发送核验计划…" :
                model.operation() == Action::kPreserveMaterial ? "正在保全维修材料…" :
                model.operation() == Action::kReceiveCandidate ? "等待电脑发送候选或正在暂存…" : "正在只读核验…");
            line("上键可停止。");
        } else if (model.operation()==Action::kPreviewInstall) line("正在复查维修材料和主文件…");
        else if (model.operation()==Action::kPublishInstall) line("正在写入并核验主文件…");
        else if (model.operation()==Action::kRollbackInstall) line("正在恢复并核验原主文件…");
        else if (model.operation()==Action::kFinishInstall) line("正在核验维修结果…");
        else line(model.operation() == Action::kInspect ? "正在读取诊断状态…" : "正在保存重置请求…");
        line("请等待处理结果。");
    } else if (model.page() == Page::kRecorded) {
        line("重置请求已保存。", wqn::UiTextStyle::kWarning);
        line("下次启动将清除本地数据。");
        line("短按确认重启并执行。");
    } else if (model.page() == Page::kUncertain) {
        line("重置请求可能已保存。", wqn::UiTextStyle::kWarning);
        line("写入返回错误，无法确认保存结果。", wqn::UiTextStyle::kWrappedBody);
        line("下次启动可能执行已确认的数据清除。", wqn::UiTextStyle::kWrappedBody);
        line("短按确认重启并检查。");
    } else {
        std::snprintf(text, sizeof(text), "操作未完成：%s", esp_err_to_name(model.error())); line(text);
        line("请返回重新读取诊断，或联系维护人员。", wqn::UiTextStyle::kWrappedBody);
        line("短按确认返回。");
    }
}

void SubmitAction(Model* model, Action action, TaskHandle_t ui)
{
    if (action == Action::kNone) return;
    if (action == Action::kRestart) { esp_restart(); return; }
    if (model->preservation_only() && action != Action::kExportRaw && action != Action::kCancelExport) return;
    if (action == Action::kCancelExport) {
        (void)wqn::services::CancelStorageRecoveryExport(model->operation_id()); return;
    }
    if (action == Action::kCancelRead) {
        (void)wqn::services::CancelStorageRecoveryRead(model->operation_id()); return;
    }
    const esp_err_t error = wqn::services::StartStorageRecoveryService(ui);
    if (error != ESP_OK) { model->SubmissionFailed(error); return; }
    uint32_t id = 0;
    bool accepted = false;
    if (action == Action::kInspect) accepted = wqn::services::SubmitStorageRecoveryInspect(&id);
    else if (action == Action::kAuthorizeReset) accepted = wqn::services::SubmitStorageRecoveryReset(model->snapshot(), &id);
    else if (action == Action::kExportLogical || action == Action::kExportRaw)
        accepted = wqn::services::SubmitStorageRecoveryExport(action == Action::kExportRaw ?
            wqn::services::StorageRecoveryExportKind::kRaw : wqn::services::StorageRecoveryExportKind::kLogical, true, &id);
    else if (action == Action::kReceivePlan)
        accepted = wqn::services::SubmitStorageRecoveryPlanReceive(true, &id);
    else if (action == Action::kReceiveCandidate)
        accepted = wqn::services::SubmitStorageRecoveryCandidateReceive(true, &id);
    else if (action == Action::kVerifyHistory)
        accepted = wqn::services::SubmitStorageRecoveryVerification(model->plan_id(), true, &id);
    else if (action == Action::kPreserveMaterial)
        accepted = wqn::services::SubmitStorageRecoveryMaterialPreserve(model->verification_id(),
            model->verification().install_plan_sha256,true,&id);
    else if (action==Action::kPreviewInstall)
        accepted=wqn::services::SubmitStorageRecoveryInstallPreview(&id);
    else if (action==Action::kPublishInstall || action==Action::kRollbackInstall || action==Action::kFinishInstall) {
        using Install=wqn::runtime::RecoveryInstallAction;
        const auto step=action==Action::kPublishInstall?Install::kPublish:
            action==Action::kRollbackInstall?Install::kRollback:Install::kFinish;
        accepted=wqn::services::SubmitStorageRecoveryInstall(model->install_id(),step,true,&id);
    }
    if (accepted) model->Begin(action, id);
    else model->SubmissionFailed(ESP_ERR_INVALID_STATE);
}
}  // namespace

esp_err_t RunStorageRecoveryUi(esp_err_t boot_error, bool preservation_only)
{
    const TaskHandle_t ui = xTaskGetCurrentTaskHandle();
    ESP_RETURN_ON_ERROR(wqn::InitButtonInput(), kTag, "initialize recovery buttons");
    ESP_RETURN_ON_ERROR(wqn::StartButtonInputTask(ui), kTag, "start recovery buttons");
    // Boot recovery has one UI owner. Recreate the model on each entry
    // (including restart-free host tests) without putting plan pages on the
    // main task stack.
    static std::optional<Model> model_slot;
    auto& model=model_slot.emplace(boot_error,preservation_only);
    if (!preservation_only) SubmitAction(&model, Action::kInspect, ui);
    // Recovery is the only boot UI consumer. Keep the frame and its storage
    // result mailbox copy off the main task stack.
    static wqn::UiFrame frame;
    static wqn::services::StorageRecoveryResult storage_result;
    wqn::display::DisplayRevision next_revision = 1, pending_revision = 0;
    uint64_t submitted_version = 0;
    bool dirty = true;
    while (true) {
        if (wqn::services::ReadStorageRecoveryResult(&storage_result)) {
            bool applied = false;
            if (storage_result.operation == wqn::services::StorageRecoveryOperation::kInspect)
                applied = model.Inspected(storage_result.operation_id, storage_result.snapshot, storage_result.error);
            else if (storage_result.operation == wqn::services::StorageRecoveryOperation::kAuthorizeReset)
                applied = model.ResetFinished(storage_result.operation_id, storage_result.reset);
            else if (storage_result.operation == wqn::services::StorageRecoveryOperation::kReceiveVerificationPlan) {
                static wqn::services::StorageRecoveryPlanSummary plan;
                plan={};
                auto error = storage_result.error;
                if (error == ESP_OK && !wqn::services::ReadStorageRecoveryPlan(storage_result.operation_id, &plan))
                    error = ESP_ERR_INVALID_STATE;
                applied = model.PlanFinished(storage_result.operation_id, plan, error);
            } else if (storage_result.operation == wqn::services::StorageRecoveryOperation::kVerifyHistory) {
                wqn::services::StorageRecoveryVerificationResult verified;
                if (!wqn::services::ReadStorageRecoveryVerificationResult(storage_result.operation_id, &verified))
                    verified.error = ESP_ERR_INVALID_STATE;
                applied = model.VerificationFinished(storage_result.operation_id, verified);
            } else if (storage_result.operation == wqn::services::StorageRecoveryOperation::kReceiveCandidate) {
                applied = model.CandidateFinished(storage_result.operation_id, storage_result.candidate, storage_result.error);
            } else if (storage_result.operation==wqn::services::StorageRecoveryOperation::kPreserveInstallMaterial) {
                applied = model.MaterialFinished(storage_result.operation_id,storage_result.error);
            } else if (storage_result.operation==wqn::services::StorageRecoveryOperation::kPreviewInstall ||
                storage_result.operation==wqn::services::StorageRecoveryOperation::kPublishInstall ||
                storage_result.operation==wqn::services::StorageRecoveryOperation::kRollbackInstall ||
                storage_result.operation==wqn::services::StorageRecoveryOperation::kFinishInstall) {
                applied=model.InstallFinished(storage_result.operation_id,storage_result.snapshot,
                    storage_result.install,storage_result.error);
            } else applied = model.ExportFinished(storage_result.operation_id, storage_result.exported, storage_result.error);
            if (applied) wqn::services::AcknowledgeStorageRecoveryResult(storage_result.operation_id);
        }
        wqn::display::DisplayResult displayed;
        while (xQueueReceive(g_display_result_queue, &displayed, 0) == pdTRUE) {
            if (displayed.revision == pending_revision) {
                pending_revision = 0;
                if (displayed.status == wqn::display::DisplayStatus::kPresented &&
                    displayed.presented_revision == displayed.revision) {
                    model.Presented(submitted_version, esp_timer_get_time() / 1000);
                } else dirty = true;
            }
            // Receive before ACK; never reclaim a revision by timeout.
            AcknowledgeDisplayResult(displayed.revision);
        }
        wqn::ButtonEvent event;
        while (wqn::ReceiveButtonEvent(&event)) {
            if (event.type == wqn::ButtonEventType::kPress && !event.repeat)
                RequestDisplayRecovery(event.occurred_at_ms);
            SubmitAction(&model, model.Input(event, esp_timer_get_time() / 1000), ui);
        }
        uint32_t progress = 0;
        if (wqn::services::ReadStorageRecoveryExportProgress(model.operation_id(), &progress)) model.ExportProgress(progress);
        if (model.version() != submitted_version) dirty = true;
        const int64_t now = esp_timer_get_time() / 1000;
        const auto recovery = CopyDisplayRecoveryStatus();
        TickType_t delay = model.exporting() ? pdMS_TO_TICKS(1000) : portMAX_DELAY;
        if (dirty && pending_revision == 0 && recovery.CanQueue(now)) {
            BuildRecoveryFrame(model, boot_error, &frame);
            const auto submission = RequestEpdUiRefresh(frame, FrameSignature(frame), next_revision,
                RefreshSchedule::kCommit, wqn::display::WaveformRequirement::kFull);
            if (submission.accepted) {
                pending_revision = next_revision++;
                submitted_version = model.version();
                dirty = false;
            } else delay = pdMS_TO_TICKS(100);
        }
        if (pending_revision != 0) delay = pdMS_TO_TICKS(50);
        else if (dirty && recovery.HasPendingRetry()) {
            const int64_t remaining = recovery.retry_at_ms > now ? recovery.retry_at_ms - now : 1;
            const TickType_t retry = pdMS_TO_TICKS(remaining > 15000 ? 15000 : remaining);
            delay = retry == 0 ? 1 : retry;
        }
        ulTaskNotifyTake(pdTRUE, delay);
    }
}
}  // namespace device_ui_internal
