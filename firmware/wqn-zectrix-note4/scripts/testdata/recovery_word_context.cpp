// Actual NVS Storage/Page/CRC, actual retained-cursor decoder and recovery API.
// Only public handle dispatch, mounted/owner identity, VFS and SHA are ports.
@@BRIDGE@@
#include <cerrno>
#include <sys/stat.h>
#include "runtime/recovery_word_context.h"
#include "runtime/storage_evidence.h"
#include "runtime/storage_schema.h"
#include "esp_rom_crc.h"
using namespace wqn::runtime;
std::string scenario, directory;
bool owner=true, mounted=true, temp_lease=false, pack_lease=false, cancelled=false;
bool reentered=false;
int64_t clock_us=10;
unsigned generation_reads=0,vfs_stats=0,vfs_opens=0,vfs_reads=0,hash_calls=0,hash_fail=0,cancel_calls=0;
FILE* legacy_file=nullptr;
wqn::runtime::RecoveryWordContextBinding* mutable_binding=nullptr;
wqn::runtime::RecoveryWordContextBudget* mutable_budget=nullptr;
wqn::runtime::RecoveryWordContext* active_output=nullptr;
bool HashFault(){
    ++hash_calls;
    if(hash_calls==1&&scenario=="deadline-in-sha")clock_us=1000000;
    if(hash_calls==1&&scenario=="cancel-in-sha")cancelled=true;
    return hash_calls==hash_fail;
}
int64_t esp_timer_get_time(){return clock_us;}
bool esp_spiffs_mounted(const char* label){check(label && std::strcmp(label,"storage")==0,"fixed SPIFFS partition");return mounted;}
namespace wqn::services {bool IsStorageServiceTask(){return owner;}}
namespace wqn::runtime {
bool HasActiveStorageTempFileLease(){return temp_lease;}
bool HasActivePackStreamPath(){return pack_lease;}
}
namespace wqn {
uint32_t GetDeckScopeGeneration(){
    ++generation_reads;
    if(generation_reads==2){
        if(scenario=="cancel-after-nvs")cancelled=true;
        if(scenario=="deadline-after-nvs")clock_us=1000000;
    }
    return scenario=="cache-drift"&&generation_reads==2 ? 1:0;
}
@@HANDLE@@
constexpr const char* WQN_NVS_NAMESPACE="wqn";
constexpr const char* kDeckScopeGenKey="word_deck_gen";
constexpr const char* kDeckScopeMarkerKey="word_deck_chg";
@@INSPECT@@
}
namespace {
@@CURSOR_CONSTANTS@@
@@CURSOR_RECORD@@
@@CRC@@
}
namespace wqn {
@@CURSOR_FUNCTIONS@@
}
extern "C" {
int __real_stat(const char*,struct stat*);
FILE* __real_fopen(const char*,const char*);
size_t __real_fread(void*,size_t,size_t,FILE*);
size_t __real___fread_chk(void*,size_t,size_t,size_t,FILE*);
int __real_fgetc(FILE*);
int __real_ferror(FILE*);
int __real_fclose(FILE*);
}
std::string Mapped(const char* path) {
    const char* names[]={"wsq.cur","wsr.cur","wsd.cur","wsv.cur","wsi.cur","wsh.cur","wsm.cur"};
    for(const char* name:names)if(std::string(path)==std::string("/storage/")+name)return directory+"/"+name;
    check(false,"no caller-selected VFS paths");return directory+"/forbidden";
}
extern "C" int __wrap_stat(const char* path,struct stat* out) {
    if(std::strncmp(path,"/storage/",9)!=0)return __real_stat(path,out);
    ++vfs_stats;
    if(scenario=="stat-error"){errno=EIO;return -1;}
    int result=__real_stat(Mapped(path).c_str(),out);
    if(result==0&&scenario=="grew-after-stat")out->st_size=52;
    return result;
}
extern "C" FILE* __wrap_fopen(const char* path,const char* mode) {
    if(std::strncmp(path,"/storage/",9)!=0)return __real_fopen(path,mode);
    ++vfs_opens;check(std::strcmp(mode,"rb")==0,"VFS read-only open");
    if(scenario=="disappeared-file"){errno=ENOENT;return nullptr;}
    if(scenario=="open-oom"){errno=ENOMEM;return nullptr;}
    legacy_file=__real_fopen(Mapped(path).c_str(),mode);return legacy_file;
}
size_t ReadCount(size_t count,FILE* file) {
    if(file==legacy_file){
        ++vfs_reads;
        if(scenario=="deadline-in-read")clock_us=1000000;
        if(scenario=="cancel-in-read")cancelled=true;
        if(scenario=="read-short"&&count!=0)return count-1;
    }
    return count;
}
extern "C" size_t __wrap_fread(void* out,size_t n,size_t count,FILE* file){return __real_fread(out,n,ReadCount(count,file),file);}
extern "C" size_t __wrap___fread_chk(void* out,size_t max,size_t n,size_t count,FILE* file){return __real___fread_chk(out,max,n,ReadCount(count,file),file);}
extern "C" int __wrap_fgetc(FILE* file){return __real_fgetc(file);}
extern "C" int __wrap_ferror(FILE* file){return file==legacy_file&&scenario=="read-error" ? 1:__real_ferror(file);}
extern "C" int __wrap_fclose(FILE* file){
    const bool is_legacy=file==legacy_file;
    const int result=__real_fclose(file);
    if(is_legacy)legacy_file=nullptr;
    return is_legacy&&scenario=="close-error" ? EOF:result;
}
bool Cancel(void*) {
    ++cancel_calls;
    if(scenario=="mutate-request" && cancel_calls==1){
        mutable_binding->mode=static_cast<wqn::protocol::word_study_v1::Mode>(99);
        mutable_binding->session_id.fill('x');mutable_binding->scope_generation=99;
        mutable_budget->deadline_us=1;
    }
    if((scenario=="reentry"&&cancel_calls==1)||(scenario=="reentry-after-sha"&&hash_calls>0&&!reentered)){
        reentered=true;
        const auto before=opens;
        const auto fingerprint=active_output->fingerprint;
        const auto overlay=active_output->overlay_present;
        check(InspectRecoveryWordContextOnOwner(*mutable_binding,*mutable_budget,active_output)==ESP_ERR_INVALID_STATE && opens==before,"reentry refused before output or NVS changes");
        check(active_output->fingerprint==fingerprint&&active_output->overlay_present==overlay,"late recursive rejection preserves active verification output");
    }
    return cancelled;
}
void FingerprintLine(const std::array<uint8_t,32>& hash){
    std::printf("context_fingerprint=");for(uint8_t n:hash)std::printf("%02x",n);std::printf("\n");
}
int main(int argc,char** argv) {
    if(argc!=9)return 2;
    scenario=argv[1];directory=argv[3];
    std::ifstream input(argv[2],std::ios::binary);
    if(!input.read(reinterpret_cast<char*>(original.data()),original.size())||input.peek()!=EOF)return 2;
    reset();
    if(scenario!="normal"){
        auto error=scenario=="preservation"?EnterStorageEvidenceBootPreservation():EnterStorageEvidenceBootRecovery(ESP_FAIL,scenario=="future-schema"?4:3);
        if(error!=ESP_OK)return 2;
    }
    if(scenario=="non-owner")owner=false;
    if(scenario=="unmounted")mounted=false;
    if(scenario=="temp-lease")temp_lease=true;
    if(scenario=="pack-lease")pack_lease=true;
    if(scenario=="read-nvs-error")read_fault="cur_seq";
    if(scenario=="lookup-nvs-error")lookup_fault="cur_seq";
    if(scenario=="disappeared-nvs")disappeared="cur_seq";
    if(scenario=="expired")clock_us=1000000;
    if(scenario=="cancelled")cancelled=true;
    RecoveryWordContextBinding binding;
    binding.mode=static_cast<wqn::protocol::word_study_v1::Mode>(std::strtoul(argv[4],nullptr,10));
    std::memcpy(binding.session_id.data(),"11111111-1111-1111-1111-111111111111",37);
    binding.scope_generation=scenario=="zero-generation"?0:scenario=="max-generation"?UINT32_MAX:17;
    if(scenario=="invalid-id")binding.session_id.fill('q');
    RecoveryWordContextBudget budget{scenario=="no-deadline"?0:1000000,Cancel,nullptr};
    RecoveryWordContext output;
    mutable_binding=&binding;mutable_budget=&budget;active_output=&output;
    const int error=InspectRecoveryWordContextOnOwner(binding,budget,&output);
    const int expected=std::atoi(argv[5]);
    check(error==expected && output.error==error,"explicit context result");
    if(expected==ESP_OK){
        check(output.pause_and_generation_complete,"pause/generation observations complete");
        check(static_cast<unsigned>(output.pause_source)==std::strtoul(argv[6],nullptr,10),"exact pause precedence");
        check(output.overlay_present==(std::atoi(argv[7])!=0) && output.paused==(std::atoi(argv[8])!=0),"only matching SID overlays paused");
        check(std::any_of(output.fingerprint.begin(),output.fingerprint.end(),[](uint8_t n){return n!=0;}),"bounded canonical fingerprint available");
        FingerprintLine(output.fingerprint);
        if(output.pause_source==RecoveryWordPauseSource::kNvs || output.pause_source==RecoveryWordPauseSource::kStaleNvs)
            check(!output.legacy_checked && vfs_stats==0 && vfs_opens==0,"present NVS including stale SID suppresses legacy");
        if(output.legacy_found)check(vfs_reads>0,"legacy read crosses observed libc boundary");
        if(scenario=="mutate-request")check(binding.scope_generation==99 && budget.deadline_us==1,"caller mutation occurred while owned binding/budget stayed stable");
        if(scenario=="reentry-after-sha")check(reentered,"late recursive admission actually attempted");
    }else{
        check(!output.pause_and_generation_complete && !output.overlay_present && !output.paused &&
              std::all_of(output.fingerprint.begin(),output.fingerprint.end(),[](uint8_t n){return n==0;}),"failed context has no consumable overlay/fingerprint");
    }
    if(scenario=="normal"||scenario=="non-owner"||scenario=="preservation"||scenario=="future-schema"||
       scenario=="unmounted"||scenario=="temp-lease"||scenario=="pack-lease"||scenario=="expired"||
       scenario=="cancelled"||scenario=="invalid-id"||scenario=="no-deadline"||scenario=="invalid-mode")
        check(opens==0&&vfs_stats==0&&vfs_opens==0,"invalid admission performs no source I/O");
    if(scenario=="sha-faults"){
        const unsigned sites=hash_calls;
        for(unsigned fault=1;fault<=sites;++fault){
            hash_calls=0;hash_fail=fault;generation_reads=0;
            check(InspectRecoveryWordContextOnOwner(binding,budget,&output)==ESP_FAIL && !output.pause_and_generation_complete &&
                  !output.overlay_present && std::all_of(output.fingerprint.begin(),output.fingerprint.end(),[](uint8_t n){return n==0;}),"each SHA call failure clears completion");
        }
        hash_fail=0;std::printf("Word context SHA fault sites=%u\n",sites);
    }
    check(handles.empty() && legacy_file==nullptr,"all NVS/VFS handles closed");
    check(readwrite_opens==0&&sets==0&&erases==0&&commits==0&&partition->writes==0&&partition->erases==0,"zero readwrite opens, migrations, writes or erases");
    check(partition->bytes==original,"original NVS image preserved");
    store.reset();partition.reset();handles.clear();
    std::printf("Recovery Word context: %u checks, %u failures (production context/cursor, SDK NVS/CRC; NOT HIL)\n",checks,failures);
    return failures?1:0;
}
