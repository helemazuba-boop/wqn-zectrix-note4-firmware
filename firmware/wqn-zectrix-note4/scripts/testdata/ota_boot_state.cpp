#include <array>
#include <cstdio>
#include <cstring>
#include "runtime/ota_boot_state.h"
#include "ports.h"

const char* TAG="native-sdk";
constexpr char kTag[]="native-confirm";
std::array<uint8_t,8192> flash;
esp_partition_t slots[2]={{0,16,0x20000,0x400000,4096},{0,17,0x420000,0x400000,4096}};
esp_partition_t standalone{0,0,0x10000,0x10000,4096}, metadata{1,0,0xd000,8192,4096};
const esp_partition_t* running=&slots[0];
int reads=0,marks=0,read_error=ESP_OK,mmap_error=ESP_OK,mark_error=ESP_OK,fail_read_at=0;
uint8_t app_count=2;
bool metadata_present=true,missing_selected=false,apply_write=true,change_selection=false;
int checks=0,failures=0;
void Check(bool ok,const char* message) { ++checks;if(!ok){++failures;std::fprintf(stderr,"FAIL OTA state: %s\n",message);} }
void HostLog(const char*,const char*,...) {}
const char* esp_err_to_name(int) { return "native"; }
const esp_partition_t* esp_ota_get_running_partition() { return running; }
uint8_t esp_ota_get_app_partition_count() { return app_count; }
const esp_partition_t* esp_partition_find_first(int type,int subtype,const char*) {
    if(type==1) return metadata_present?&metadata:nullptr;
    for(auto& p:slots)if(p.subtype==subtype)return missing_selected?nullptr:&p;
    return nullptr;
}
esp_err_t esp_partition_read(const esp_partition_t*,size_t offset,void* out,size_t size) {
    ++reads;
    if(read_error!=ESP_OK&&(!fail_read_at||reads==fail_read_at))return read_error;
    if(offset+size>flash.size())return ESP_ERR_INVALID_SIZE;
    std::memcpy(out,flash.data()+offset,size);return ESP_OK;
}
esp_err_t esp_partition_mmap(const esp_partition_t*,size_t,size_t,int,const void** out,int* handle) {
    if(mmap_error!=ESP_OK)return mmap_error;
    *out=flash.data();*handle=1;return ESP_OK;
}
void esp_partition_munmap(int) {}
esp_ota_select_entry_t Entry(int index) { esp_ota_select_entry_t e;std::memcpy(&e,flash.data()+index*4096,sizeof(e));return e; }
void Put(int index,uint32_t seq,uint32_t state) {
    esp_ota_select_entry_t e{};e.ota_seq=seq;e.ota_state=state;e.crc=bootloader_common_ota_select_crc(&e);
    std::memcpy(flash.data()+index*4096,&e,sizeof(e));
}
const esp_partition_t* esp_ota_get_boot_partition() {
    auto a=Entry(0),b=Entry(1);esp_ota_select_entry_t entries[]={a,b};
    const int active=bootloader_common_get_active_otadata(entries);
    return active<0?&slots[0]:&slots[(entries[active].ota_seq-1U)%2];
}
esp_err_t esp_ota_mark_app_valid_cancel_rollback() {
    ++marks;if(mark_error!=ESP_OK)return mark_error;
    auto a=Entry(0),b=Entry(1);esp_ota_select_entry_t entries[]={a,b};
    const int active=bootloader_common_get_active_otadata(entries);
    if(active<0)return ESP_FAIL;
    if(apply_write)Put(active,entries[active].ota_seq,ESP_OTA_IMG_VALID);
    if(change_selection)Put(1-active,entries[active].ota_seq+1,ESP_OTA_IMG_VALID);
    return ESP_OK;
}
void Reset() {
    flash.fill(0xff);running=&slots[0];reads=marks=0;read_error=mmap_error=mark_error=ESP_OK;
    fail_read_at=0;app_count=2;metadata_present=apply_write=true;missing_selected=change_selection=false;
    metadata={1,0,0xd000,8192,4096};standalone={0,0,0x10000,0x10000,4096};
}
@@CONFIRM@@

int main() {
    using namespace wqn::runtime;
    OtaBootState state;
    Check(ReadOtaBootState(nullptr)==ESP_ERR_INVALID_ARG,"null output is rejected");
    Reset();Check(ReadOtaBootState(&state)==ESP_OK&&state.kind==OtaBootKind::kBlankSerial&&reads==2,
                  "two erased records prove normal serial boot without metadata writes");
    Check(ConfirmRunningApp(false)==ESP_OK&&marks==0,"serial bootstrap does not invent pending OTA state");
    for(int type:{ESP_PARTITION_SUBTYPE_APP_FACTORY,ESP_PARTITION_SUBTYPE_APP_TEST}) {
        Reset();standalone.subtype=type;running=&standalone;metadata_present=false;
        Check(ReadOtaBootState(&state)==ESP_OK&&state.kind==OtaBootKind::kStandalone&&reads==0,
              "explicit factory/test images need no OTA metadata read");
        Check(ConfirmRunningApp(false)==ESP_OK&&marks==0,"standalone image never writes OTA validity");
    }
    for(int index:{0,1}) {
        Reset();Put(0,1,ESP_OTA_IMG_PENDING_VERIFY);read_error=ESP_FAIL;fail_read_at=index+1;
        state.kind=OtaBootKind::kBlankSerial;
        Check(ReadOtaBootState(&state)==ESP_FAIL&&state.kind==OtaBootKind::kUnresolved,
              "each metadata read failure preserves the error and clears any stale classification");
        Reset();Put(0,1,ESP_OTA_IMG_PENDING_VERIFY);read_error=ESP_FAIL;fail_read_at=index+1;
        Check(ConfirmRunningApp(true)==ESP_FAIL&&marks==0,"read failure cannot authorize OTA confirmation");
    }
    Reset();Put(0,1,ESP_OTA_IMG_PENDING_VERIFY);mmap_error=ESP_FAIL;
    esp_ota_img_states_t legacy=ESP_OTA_IMG_UNDEFINED;
    Check(esp_ota_get_state_partition(running,&legacy)==ESP_ERR_NOT_FOUND,
          "actual SDK collapses a metadata mmap failure into ambiguous NOT_FOUND");
    Check(ConfirmRunningApp(false)!=ESP_OK&&marks==0,"ambiguous SDK getter cannot bypass pending health checks");
    for(auto image_state:{ESP_OTA_IMG_NEW,ESP_OTA_IMG_PENDING_VERIFY}) {
        Reset();Put(0,1,image_state);
        Check(ConfirmRunningApp(false)!=ESP_OK&&marks==0,"NEW and pending images both require local health");
        Check(ConfirmRunningApp(true)==ESP_OK&&marks==1&&Entry(0).ota_state==ESP_OTA_IMG_VALID,
              "healthy candidate confirms exactly once and reads back actual VALID metadata");
    }
    for(auto image_state:{ESP_OTA_IMG_VALID,ESP_OTA_IMG_UNDEFINED}) {
        Reset();Put(0,1,image_state);Check(ConfirmRunningApp(false)==ESP_OK&&marks==0,
                                         "known non-pending metadata is preserved");
    }
    Reset();Put(0,1,ESP_OTA_IMG_VALID);Put(1,3,ESP_OTA_IMG_PENDING_VERIFY);
    Check(esp_ota_get_state_partition(running,&legacy)==ESP_OK&&legacy==ESP_OTA_IMG_VALID,
          "actual SDK public getter returns the first stale matching-slot record");
    Check(ReadOtaBootState(&state)==ESP_OK&&state.state==ESP_OTA_IMG_PENDING_VERIFY&&state.running_entry==1,
          "latest running-slot metadata remains pending even when the first record is VALID");
    Check(ConfirmRunningApp(false)!=ESP_OK&&marks==0,"stale VALID record cannot authorize a pending candidate");
    Check(ConfirmRunningApp(true)==ESP_OK&&marks==1&&Entry(1).ota_state==ESP_OTA_IMG_VALID,
          "same-slot confirmation writes and verifies the selected latest record");
    for(auto image_state:{ESP_OTA_IMG_INVALID,ESP_OTA_IMG_ABORTED}) {
        Reset();Put(0,1,image_state);Check(ConfirmRunningApp(true)!=ESP_OK&&marks==0,
                                         "known failed running image cannot be accepted as healthy");
        Reset();Put(0,2,image_state);Check(ReadOtaBootState(&state)==ESP_OK&&state.kind==OtaBootKind::kUnrecordedFallback,
                                         "first failed ota_1 trial may fall back to unrecorded serial ota_0");
        Check(ConfirmRunningApp(false)==ESP_OK&&marks==0,"first-trial fallback does not mark the failed candidate");
    }
    Reset();Put(0,1,ESP_OTA_IMG_VALID);Put(1,2,ESP_OTA_IMG_PENDING_VERIFY);
    Check(ConfirmRunningApp(false)==ESP_OK&&marks==0,"healthy old running image may differ from selected trial after fallback");
    Reset();Put(0,1,ESP_OTA_IMG_PENDING_VERIFY);Put(1,2,ESP_OTA_IMG_PENDING_VERIFY);
    Check(ConfirmRunningApp(true)!=ESP_OK&&marks==0,"pending running image cannot mark another selected slot");
    Reset();Put(0,1,ESP_OTA_IMG_VALID);Put(1,3,99);
    Check(ConfirmRunningApp(true)!=ESP_OK&&marks==0,"unknown newer running state is not hidden by stale VALID metadata");
    Reset();flash[0]=0;Check(ConfirmRunningApp(true)!=ESP_OK&&marks==0,"opaque non-erased metadata is not a blank serial boot");
    Reset();metadata_present=false;Check(ConfirmRunningApp(true)==ESP_ERR_NOT_FOUND&&marks==0,"missing OTA data is an error for an OTA image");
    for(uint32_t size:{0U,4096U}) { Reset();metadata.size=size;Check(ReadOtaBootState(&state)==ESP_ERR_INVALID_SIZE,"two complete sectors are required"); }
    Reset();metadata.erase_size=0;Check(ReadOtaBootState(&state)==ESP_ERR_INVALID_SIZE,"invalid erase geometry is rejected before division/read");
    Reset();running=nullptr;Check(ReadOtaBootState(&state)==ESP_ERR_NOT_FOUND,"missing running image is unresolved");
    for(int fault=0;fault<4;++fault) {
        Reset();Put(0,1,ESP_OTA_IMG_PENDING_VERIFY);
        if(fault==0)mark_error=ESP_FAIL;
        if(fault==1)apply_write=false;
        if(fault==2){read_error=ESP_FAIL;fail_read_at=3;}
        if(fault==3)change_selection=true;
        Check(ConfirmRunningApp(true)!=ESP_OK&&marks==1,"write/readback/selection change cannot publish successful confirmation");
    }
    Reset();Put(0,1,ESP_OTA_IMG_PENDING_VERIFY);missing_selected=true;
    Check(ConfirmRunningApp(true)!=ESP_OK&&marks==0,"missing selected partition never reaches a validity write");
    Reset();running=&metadata;Check(ReadOtaBootState(&state)==ESP_ERR_INVALID_STATE,"running partition must be an application");
    Reset();standalone.subtype=0x40;running=&standalone;
    Check(ReadOtaBootState(&state)==ESP_ERR_NOT_SUPPORTED,"unknown application subtype is not a standalone image");
    for(bool blank:{false,true}) {
        Reset();app_count=0;if(!blank)Put(0,1,ESP_OTA_IMG_PENDING_VERIFY);
        Check(ReadOtaBootState(&state)==ESP_ERR_INVALID_STATE,"unknown OTA inventory cannot prove a normal serial or selected image");
    }
    Reset();running=&slots[1];app_count=1;
    Check(ReadOtaBootState(&state)==ESP_ERR_INVALID_STATE,"running OTA slot must belong to the reported inventory");
    Reset();Put(0,UINT32_MAX,ESP_OTA_IMG_VALID);
    Check(ReadOtaBootState(&state)!=ESP_OK,"reserved sequence with non-erased contents is unresolved");
    Reset();Put(0,1,ESP_OTA_IMG_VALID);flash[4096]=0;
    Check(ConfirmRunningApp(false)==ESP_OK&&marks==0,"one damaged inactive copy does not invalidate known healthy selected metadata");
    Reset();Put(0,2,ESP_OTA_IMG_PENDING_VERIFY);
    Check(ConfirmRunningApp(false)==ESP_OK&&marks==0,"initial unrecorded serial image can remain the fallback of another trial");
    Reset();Put(0,1,ESP_OTA_IMG_PENDING_VERIFY);const auto original=flash;
    Check(ReadOtaBootState(&state)==ESP_OK&&flash==original&&marks==0,"inspection never repairs or rewrites metadata bytes");
    Reset();Put(0,1,ESP_OTA_IMG_PENDING_VERIFY);read_error=ESP_ERR_NOT_FOUND;
    Check(ConfirmRunningApp(true)==ESP_ERR_NOT_FOUND&&marks==0,"a read NOT_FOUND error is not a blank metadata classification");
    Reset();running=&slots[1];Put(0,0,ESP_OTA_IMG_PENDING_VERIFY);
    Check(ConfirmRunningApp(true)==ESP_OK&&marks==1,"zero sequence mapping follows installed SDK unsigned slot rules");
    Reset();running=&slots[1];Put(0,UINT32_MAX-1,ESP_OTA_IMG_PENDING_VERIFY);Put(1,1,ESP_OTA_IMG_VALID);
    Check(ConfirmRunningApp(true)==ESP_OK&&marks==1,"large sequences use actual SDK maximum-selection rules without narrowing");
    Reset();Put(0,1,ESP_OTA_IMG_VALID);Put(1,1,ESP_OTA_IMG_PENDING_VERIFY);
    Check(ReadOtaBootState(&state)==ESP_OK&&state.running_entry==0&&state.selected_entry==0&&state.state==ESP_OTA_IMG_VALID,
          "equal-sequence tie follows the SDK first-entry decision");
    std::printf("OTA boot state: %d checks, %d failures (production inspector/confirmation; installed SDK CRC/select/getter; partition ports; NOT HIL)\n",checks,failures);
    return failures?1:0;
}
