// SDK metadata/RTOS/hardware ports; production startup and confirmation are
// extracted by test_ota_startup.py. This is not a bootloader or device test.
constexpr int ESP_ERR_NOT_FOUND = 0x105, ESP_ERR_NOT_SUPPORTED = 0x106;
enum esp_ota_img_states_t {
    ESP_OTA_IMG_NEW, ESP_OTA_IMG_PENDING_VERIFY, ESP_OTA_IMG_VALID,
    ESP_OTA_IMG_INVALID, ESP_OTA_IMG_ABORTED, ESP_OTA_IMG_UNDEFINED = 0xFFFFFFFFU
};
struct esp_partition_t { uint32_t address; };
esp_partition_t running_partition{0x20000}, other_partition{0x410000};
esp_ota_img_states_t ota_state = ESP_OTA_IMG_PENDING_VERIFY;
int state_error = ESP_OK, mark_error = ESP_OK, readback_error = ESP_OK;
int mark_calls = 0, state_reads = 0;
bool running_missing = false, selected_missing = false, selected_other = false;
bool write_applies = true, mark_under_lease = false, contract_ok = true;
bool standalone_image=false,blank_serial=false;
bool restart_contracts[3]={true,true,true};
std::string failed_service;
namespace wqn::runtime { extern int lease_depth; }
const esp_partition_t* esp_ota_get_running_partition() {
    return running_missing ? nullptr : &running_partition;
}
const esp_partition_t* esp_ota_get_boot_partition() {
    return selected_missing ? nullptr : selected_other ? &other_partition : &running_partition;
}
int esp_ota_get_state_partition(const esp_partition_t*, esp_ota_img_states_t* out) {
    ++state_reads;
    if (mark_calls && readback_error != ESP_OK) return readback_error;
    if (state_error != ESP_OK) return state_error;
    *out = ota_state;
    return ESP_OK;
}
int esp_ota_mark_app_valid_cancel_rollback() {
    ++mark_calls;
    calls.push_back("ota-mark");
    mark_under_lease = wqn::runtime::lease_depth != 0;
    if (mark_error == ESP_OK && write_applies) ota_state = ESP_OTA_IMG_VALID;
    return mark_error;
}
@@OTA_STATE_API@@
namespace wqn::runtime {
esp_err_t ReadOtaBootState(OtaBootState* out) {
    *out={};++state_reads;
    if(mark_calls&&readback_error!=ESP_OK)return readback_error;
    if(state_error!=ESP_OK)return state_error;
    if(running_missing)return ESP_ERR_NOT_FOUND;
    out->running=&running_partition;
    if(standalone_image||blank_serial){out->kind=standalone_image?OtaBootKind::kStandalone:OtaBootKind::kBlankSerial;return ESP_OK;}
    if(ota_state==ESP_OTA_IMG_INVALID||ota_state==ESP_OTA_IMG_ABORTED)return ESP_ERR_INVALID_STATE;
    out->kind=OtaBootKind::kRecorded;out->state=ota_state;out->running_entry=0;out->running_sequence=1;
    out->selected=selected_missing?nullptr:selected_other?&other_partition:&running_partition;
    out->selected_entry=selected_other?1:0;return ESP_OK;
}
}
@@TESTS@@
void ResetOta() {
    Reset();
    ota_state = ESP_OTA_IMG_PENDING_VERIFY;
    state_error = mark_error = readback_error = ESP_OK;
    mark_calls = state_reads = 0;
    running_missing = selected_missing = selected_other = false;
    write_applies = contract_ok = true;
    standalone_image=blank_serial=false;
    for(auto& value:restart_contracts)value=true;
    mark_under_lease = false;
    failed_service.clear();
}
enum class Outcome { kReturned, kAborted, kRecovery, kRestart };
Outcome Boot() {
    try { app_main(); } catch (Abort&) { return Outcome::kAborted; }
    catch (RecoveryStop&) { return Outcome::kRecovery; }
    catch (RestartStop&) { return Outcome::kRestart; }
    return Outcome::kReturned;
}
bool Before(const char* a, const char* b) {
    const auto aa=std::find(calls.begin(),calls.end(),a), bb=std::find(calls.begin(),calls.end(),b);
    return aa != calls.end() && bb != calls.end() && aa < bb;
}
bool Complete() { return wqn::runtime::fault_boot_phase == wqn::runtime::BootPhase::kStartupComplete; }
int main() {
    ResetOta();
    Check(Boot()==Outcome::kReturned && mark_calls==1 && ota_state==ESP_OTA_IMG_VALID,
          "pending healthy startup confirms exactly once");
    Check(Complete() && state_reads==2 && mark_under_lease,
          "pending confirmation reads back VALID while normal sleep remains blocked");
    Check(Before("audio","ota-mark") && Before("ai","ota-mark") &&
          Before("ui","ota-mark") && Before("power","ota-mark"),
          "all enabled local service startup admissions precede confirmation");
#if CONFIG_WQN_AGENT_ENABLE
    Check(Before("agent","ota-mark"),"Agent startup precedes pending confirmation");
#endif
#if CONFIG_WQN_WIFI_STA_ENABLE
    Check(Before("sync-task","ota-mark"),"Sync startup precedes pending confirmation");
#endif
    for (const char* name : {"audio","ai","ui","power"}) {
        ResetOta(); failed_service=name;
        Check(Boot()==Outcome::kAborted && mark_calls==0 && !Complete(),
              "failed local startup never confirms pending image");
    }
#if CONFIG_WQN_AGENT_ENABLE
    ResetOta(); failed_service="agent";
    Check(Boot()==Outcome::kAborted && mark_calls==0 && !Complete(),"failed Agent admission stays unconfirmed");
#endif
#if CONFIG_WQN_WIFI_STA_ENABLE
    for (bool fail : {false,true}) {
        ResetOta(); fail_task=fail; fail_timer=!fail;
        Check(Boot()==Outcome::kAborted && mark_calls==0 && !Complete(),"failed Sync timer/task stays unconfirmed");
    }
#endif
    ResetOta(); contract_ok=false;
    Check(Boot()==Outcome::kAborted && mark_calls==0 && !Complete(),"failed contract self-test blocks pending confirmation");
    for (auto state : {ESP_OTA_IMG_VALID,ESP_OTA_IMG_UNDEFINED}) {
        ResetOta(); ota_state=state; contract_ok=false;
        Check(Boot()==Outcome::kReturned && mark_calls==0 && ota_state==state && Complete(),
              "known non-pending metadata stays untouched and pairing remains available");
    }
    for(auto state:{ESP_OTA_IMG_NEW,ESP_OTA_IMG_INVALID,ESP_OTA_IMG_ABORTED}) {
        ResetOta();ota_state=state;contract_ok=false;
        Check(Boot()==Outcome::kAborted&&mark_calls==0&&!Complete(),"NEW or known failed image cannot bypass health/metadata policy");
    }
    for(bool serial:{false,true}) {
        ResetOta();standalone_image=!serial;blank_serial=serial;contract_ok=false;
        Check(Boot()==Outcome::kReturned&&mark_calls==0&&Complete(),"resolved standalone or blank serial image requires no validity write");
    }
    for(int error:{ESP_ERR_NOT_FOUND,ESP_ERR_NOT_SUPPORTED}) {
        ResetOta();state_error=error;
        Check(Boot()==Outcome::kAborted&&mark_calls==0&&!Complete(),"unresolved metadata result is not evidence of normal serial startup");
    }
    ResetOta(); state_error=ESP_FAIL;
    Check(Boot()==Outcome::kAborted && mark_calls==0 && !Complete(),"unexpected state-read error is not startup success");
    ResetOta(); running_missing=true;
    Check(Boot()==Outcome::kAborted && mark_calls==0 && !Complete(),"missing running partition is not confirmation success");
    for (bool missing : {false,true}) {
        ResetOta(); selected_missing=missing; selected_other=!missing;
        Check(Boot()==Outcome::kAborted && mark_calls==0 && !Complete(),"different or missing selected slot cannot be marked");
    }
    for (int fault=0;fault<3;++fault) {
        ResetOta();
        if (fault==0) mark_error=ESP_FAIL;
        if (fault==1) write_applies=false;
        if (fault==2) readback_error=ESP_FAIL;
        Check(Boot()==Outcome::kAborted && mark_calls==1 && !Complete(),"mark/write/readback failure never publishes startup complete");
    }
    ResetOta(); wqn::runtime::lease_allowed=false;
    Check(Boot()==Outcome::kAborted && mark_calls==0 && !Called("power"),"sleep-lease rejection precedes power startup and confirmation");
    for (int kind=0;kind<4;++kind) {
        ResetOta();
        if(kind==0) preservation_requested=true;
        if(kind==1) preservation_check=ESP_FAIL;
        if(kind==2) wqn::runtime::schema_result.action=wqn::runtime::StorageSchemaBootAction::kRecoveryRequired;
        if(kind==3) storage_error=ESP_FAIL;
        Check(Boot()==Outcome::kRecovery && mark_calls==0 && !Complete(),"preservation and recovery never confirm pending firmware");
    }
    ResetOta();
    wqn::runtime::schema_result.action=wqn::runtime::StorageSchemaBootAction::kRestartRequired;
    contract_ok=false;
    Check(Boot()==Outcome::kRestart && mark_calls==1 && NoBusiness() && Before("ota-mark","restart"),
          "completed schema plus pure codec checkpoint confirms before its explicit restart");
    for(int codec=0;codec<3;++codec) {
        ResetOta();wqn::runtime::schema_result.action=wqn::runtime::StorageSchemaBootAction::kRestartRequired;
        restart_contracts[codec]=false;
        Check(Boot()==Outcome::kRecovery&&mark_calls==0&&!Called("restart")&&NoBusiness()&&!Complete(),
              "each failed pure schema codec checkpoint blocks mark and intentional restart");
    }
    for(int error:{ESP_ERR_NOT_FOUND,ESP_ERR_NOT_SUPPORTED,ESP_FAIL}) {
        ResetOta();wqn::runtime::schema_result.action=wqn::runtime::StorageSchemaBootAction::kRestartRequired;state_error=error;
        Check(Boot()==Outcome::kRecovery&&mark_calls==0&&!Called("restart")&&NoBusiness(),
              "schema checkpoint preserves unresolved metadata errors without mark or restart");
    }
    for(int fault=0;fault<3;++fault) {
        ResetOta(); wqn::runtime::schema_result.action=wqn::runtime::StorageSchemaBootAction::kRestartRequired;
        if(fault==0) mark_error=ESP_FAIL;
        if(fault==1) write_applies=false;
        if(fault==2) readback_error=ESP_FAIL;
        Check(Boot()==Outcome::kRecovery && !Called("restart") && NoBusiness() && !Complete(),
              "schema restart confirmation failure preserves storage without deliberate reboot");
    }
    Check(wqn::runtime::lease_depth==0,"normal-return lease released without adding a permanent sleep blocker");
    std::printf("OTA startup: %d checks, %d failures (production app_main/confirmation/sync; SDK/RTOS ports; NOT HIL)\n",checks,failures);
    return failures?1:0;
}
