// Real POSIX bytes beneath the firmware's fixed /storage path. Wrappers only
// adapt the host root and inject failures; the production reader/boot policy,
// SDK cJSON and complete SHA-256 run unchanged. This is not device HIL.
#include "runtime/recovery_pack_source.h"
#include "runtime/storage_evidence.h"
#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <map>
#include <new>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>
#include "cJSON.h"

bool measuring=false;
unsigned standard_allocations=0;
namespace {
using namespace wqn::runtime;
constexpr char scope[]="11111111-1111-1111-1111-111111111111";
constexpr char item[]="abcdefab-abcd-abcd-abcd-abcdefabcdef";
unsigned checks=0,failures=0,heap_calls=0,json_calls=0,hash_calls=0;
unsigned heap_failure=0,json_failure=0,hash_failure=0;
bool owner=true,mounted=true,temp_lease=false,pack_lease=false,cancelled=false;
bool callback_used=false,reentered=false,eintr_used=false,extra_used=false,changed=false;
int64_t now_us=10;
std::string root,scenario;
struct PortAllocations {bool previous=measuring;PortAllocations(){measuring=false;}~PortAllocations(){measuring=previous;}};
void Expect(bool value,const char* what){++checks;if(!value){++failures;std::printf("FAIL pack-source: %s\n",what);}}
struct Span {void* p;size_t size;};
std::vector<Span> spans;
struct Descriptor {std::string name;size_t offset=0;unsigned pass=0;};
std::map<int,Descriptor> files;
std::map<std::string,unsigned> opens;
DIR* active_directory=nullptr;
std::vector<std::string> names;
size_t next_name=0;
struct dirent returned{};
unsigned open_count=0,close_count=0,dir_close_count=0;
RecoveryPackSourceRequest* original_request=nullptr;
RecoverySessionSourceBudget* original_budget=nullptr;
RecoveryPackIndexOwner* active_output=nullptr;
RecoveryPackSourceProof* active_proof=nullptr;
std::string Map(const char* path){Expect(std::strncmp(path,"/storage/",9)==0,"fixed storage path");return root+std::string(path+8);}
bool Cancellation(void*){
    if(!callback_used){
        callback_used=true;
        if(scenario=="mutate-request")original_request->sha256.fill(0);
        if(scenario=="mutate-budget")original_budget->deadline_us=1;
    }
    if(scenario=="reentry"&&!reentered){
        reentered=true;
        const auto before=*active_proof;auto* pointer=active_output->get();
        const auto error=ReadRecoveryPackOnOwner(*original_request,*original_budget,active_output,active_proof);
        Expect(error==ESP_ERR_INVALID_STATE,"reentrant reader rejected");
        Expect(active_output->get()==pointer && active_proof->error==before.error &&
            active_proof->payload_complete==before.payload_complete &&
            active_proof->directory_entries==before.directory_entries &&
            active_proof->selected_basename==before.selected_basename,"reentry preserves active outputs");
    }
    return cancelled;
}
void* JsonAllocate(size_t bytes){++json_calls;return json_failure==json_calls?nullptr:std::malloc(bytes);}
}
bool HashFault(){return ++hash_calls==hash_failure;}
void* heap_caps_malloc(size_t size,unsigned flags){
    Expect(flags==3,"checked PSRAM allocation flags");
    if(++heap_calls==heap_failure)return nullptr;
    void* p=std::malloc(size);
    if(p){PortAllocations port;spans.push_back({p,size});}
    return p;
}
void heap_caps_free(void* p){
    if(!p)return;
    {PortAllocations port;auto found=std::find_if(spans.begin(),spans.end(),[&](Span s){return s.p==p;});
    Expect(found!=spans.end(),"owned PSRAM free");if(found!=spans.end())spans.erase(found);}
    std::free(p);
}
int64_t esp_timer_get_time(){return now_us;}
bool esp_spiffs_mounted(const char* label){Expect(std::strcmp(label,"storage")==0,"fixed storage label");return mounted;}
namespace wqn::services {bool IsStorageServiceTask(){return owner;}}
namespace wqn::runtime {
bool HasActiveStorageTempFileLease(){return temp_lease;}
bool HasActivePackStreamPath(){return pack_lease;}
}
extern "C" {
DIR* __real_opendir(const char*);
struct dirent* __real_readdir(DIR*);
int __real_closedir(DIR*);
int __real_open(const char*,int,...);
ssize_t __real_read(int,void*,size_t);
int __real_stat(const char*,struct stat*);
int __real_fstat(int,struct stat*);
int __real_close(int);
DIR* __wrap_opendir(const char* path){
    PortAllocations port;Expect(std::strcmp(path,"/storage")==0,"fixed directory");
    if(scenario=="opendir-error"||scenario=="opendir-oom"){errno=scenario=="opendir-oom"?ENOMEM:EIO;return nullptr;}
    active_directory=__real_opendir(root.c_str());if(!active_directory)return nullptr;
    while(auto* row=__real_readdir(active_directory))names.emplace_back(row->d_name);
    std::sort(names.begin(),names.end());
    if(scenario=="reverse-candidates"||scenario=="reverse-aliases")std::reverse(names.begin(),names.end());
    return active_directory;
}
struct dirent* __wrap_readdir(DIR* directory){
    Expect(directory==active_directory,"directory handle owned");
    if(scenario=="directory-cap"){++next_name;returned={};std::memcpy(returned.d_name,"other",6);return &returned;}
    if(next_name==names.size()){errno=scenario=="readdir-error"?EIO:0;return nullptr;}
    returned={};std::strncpy(returned.d_name,names[next_name++].c_str(),sizeof(returned.d_name)-1);return &returned;
}
int __wrap_closedir(DIR* directory){
    Expect(directory==active_directory,"directory closes once");++dir_close_count;
    const int result=__real_closedir(directory);active_directory=nullptr;
    if(scenario=="closedir-error"){errno=EIO;return -1;}return result;
}
int __wrap_stat(const char* path,struct stat* output){
    PortAllocations port;
    if(scenario=="stat-error"){errno=EIO;return -1;}
    const auto mapped=Map(path);const int result=__real_stat(mapped.c_str(),output);
    if(result==0){
        if(scenario=="directory")output->st_mode=S_IFDIR;
        if(scenario=="oversize")output->st_size=4U*1024U*1024U+1;
        if(scenario=="named-drift"&&open_count)++output->st_size;
    }
    return result;
}
int __wrap_open(const char* path,int flags,...){
    PortAllocations port;Expect(flags==O_RDONLY,"read-only open");
    if(flags!=O_RDONLY){errno=EACCES;return -1;}
    if(scenario=="open-error"||scenario=="open-oom"){errno=scenario=="open-oom"?ENOMEM:EIO;return -1;}
    const auto mapped=Map(path);const int fd=__real_open(mapped.c_str(),flags);
    if(fd>=0){++open_count;const std::string name(path+9);files.emplace(fd,Descriptor{name,0,++opens[name]});}
    return fd;
}
int __wrap_fstat(int fd,struct stat* output){
    Expect(files.count(fd)==1,"file handle owned");
    if(scenario=="fstat-error"){errno=EIO;return -1;}
    const int result=__real_fstat(fd,output);if(result==0&&scenario=="fd-drift")++output->st_size;return result;
}
ssize_t __wrap_read(int fd,void* destination,size_t size){
    Expect(files.count(fd)==1,"read handle owned");
    const auto address=reinterpret_cast<uintptr_t>(destination);
    for(auto span:spans){const auto begin=reinterpret_cast<uintptr_t>(span.p);Expect(address+size<=begin || address>=begin+span.size,"VFS destination internal scratch");}
    const auto proof=reinterpret_cast<uintptr_t>(active_proof);
    Expect(address+size<=proof || address>=proof+sizeof(*active_proof),"VFS does not read into proof");
    Expect(size<=512,"bounded VFS scratch");
    if(scenario=="read-error"){errno=EIO;return -1;}
    if(scenario=="early-zero")return 0;
    if(scenario=="endless-eintr"){now_us+=250000;errno=EINTR;return -1;}
    if(scenario=="eintr-once"&&!eintr_used){eintr_used=true;errno=EINTR;return -1;}
    auto& record=files.find(fd)->second;
    const auto got=__real_read(fd,destination,scenario=="partial"?std::min<size_t>(size,7):size);
    if(got>0){
        if(scenario=="drift-content"&&record.pass==2&&!changed){
            auto* bytes=static_cast<char*>(destination);
            // The valid one-row fixture fits in this read; change a JSON
            // string value without changing stat size, syntax or membership.
            for(ssize_t i=0;i+5<=got;++i)if(std::memcmp(bytes+i,"body",4)==0||std::memcmp(bytes+i,"apple",5)==0){bytes[i]='z';changed=true;break;}
        }
        record.offset+=got;
        if(scenario=="deadline-read")now_us=1000001;
        if(scenario=="cancel-read")cancelled=true;
    }
    if(got==0&&scenario=="extra-byte"&&!extra_used){extra_used=true;static_cast<char*>(destination)[0]='x';return 1;}
    return got;
}
ssize_t __wrap___read_chk(int fd,void* destination,size_t size,size_t capacity){Expect(size<=capacity,"fortified scratch size");return __wrap_read(fd,destination,size);}
int __wrap_close(int fd){
    PortAllocations port;Expect(files.erase(fd)==1,"file closes once");++close_count;
    const int result=__real_close(fd);if(scenario=="close-error"){errno=EIO;return -1;}return result;
}
}
int main(int argc,char** argv){
    if(argc!=6)return 2;
    root=argv[1];const bool word=std::strcmp(argv[2],"1")==0;scenario=argv[3];const int expected=std::atoi(argv[5]);
    cJSON_Hooks hooks{JsonAllocate,std::free};cJSON_InitHooks(&hooks);
    if(scenario!="normal"){
        const auto err=scenario=="preservation"?EnterStorageEvidenceBootPreservation(ESP_FAIL):EnterStorageEvidenceBootRecovery(ESP_FAIL,scenario=="schema"?4:3);
        Expect(err==ESP_OK,"actual boot recovery publication");
    }
    owner=scenario!="owner";mounted=scenario!="unmounted";temp_lease=scenario=="temp-lease";pack_lease=scenario=="pack-lease";
    cancelled=scenario=="cancelled";if(scenario=="expired")now_us=1000001;
    RecoveryPackSourceRequest request;request.domain=word?RecoveryPackDomain::kWord:RecoveryPackDomain::kNote;
    std::memcpy(request.scope_id.data(),scope,sizeof(scope));request.content_revision=7;
    for(size_t i=0;i<32;++i){unsigned value=0;if(std::sscanf(argv[4]+2*i,"%2x",&value)!=1)return 2;request.sha256[i]=value;}
    const auto expected_sha=request.sha256;
    RecoverySessionSourceBudget budget{1000000,Cancellation,nullptr};
    auto* old=static_cast<RecoveryPackIndex*>(heap_caps_malloc(sizeof(RecoveryPackIndex),3));if(!old)return 2;
    RecoveryPackIndexOwner output(new(old) RecoveryPackIndex);output->entry_count=773;
    auto* proof=new RecoveryPackSourceProof;
    original_request=&request;original_budget=&budget;active_output=&output;active_proof=proof;
    // Targeted allocation/hash faults are selected in separate processes so
    // boot mode remains the actual immutable production singleton.
    if(scenario.rfind("heap-failure-",0)==0)heap_failure=std::strtoul(scenario.c_str()+13,nullptr,10);
    if(scenario.rfind("json-failure-",0)==0)json_failure=std::strtoul(scenario.c_str()+13,nullptr,10);
    if(scenario.rfind("hash-failure-",0)==0)hash_failure=std::strtoul(scenario.c_str()+13,nullptr,10);
    heap_calls=0;json_calls=0;hash_calls=0;standard_allocations=0;
    measuring=true;const auto error=ReadRecoveryPackOnOwner(request,budget,&output,proof);measuring=false;
    Expect(error==expected,"exact result code");Expect(proof->error==error,"proof error matches result");
    Expect(standard_allocations==0,"no ordinary C++ allocation in reader");
    Expect(files.empty()&&open_count==close_count,"all file handles closed");
    Expect(active_directory==nullptr&&dir_close_count<=1,"directory released once");
    if(expected==ESP_OK&&error==ESP_OK){
        Expect(proof->payload_complete&&proof->full_sha_verified,"complete parsed full-hash payload");
        Expect(proof->sha256==expected_sha,"complete requested SHA-256 retained");
        Expect(output.get()!=old&&output->scope_id==request.scope_id&&output->content_revision==7,"owned actual header");
        const size_t count=scenario=="empty"?0:scenario=="maximum-entries"?(word?10000:5000):1;
        Expect(output->entry_count==count,"declared actual member count");
        if(output->entry_count==count)for(size_t i=0;i<count;++i){
            char id[37];if(i==0)std::memcpy(id,item,sizeof(item));else std::snprintf(id,sizeof(id),"abcdefab-abcd-abcd-abcd-%012zx",i);
            const auto& row=output->entries[i];Expect(std::strcmp(row.id.data(),id)==0&&row.sort_index==static_cast<int32_t>(i)-2&&row.revision==1,"original complete row order");
            Expect(output->Find(id)==&row,"actual member index");
            if(word)Expect(std::strcmp(row.word.data(),"apple")==0,"native spelling retained");
        }
        Expect(output->Find("ABCDEFAB-ABCD-ABCD-ABCD-ABCDEFABCDEF")==nullptr,"no UUID alias substitution");
        if(count)Expect(output->FindUuid("ABCDEFAB-ABCD-ABCD-ABCD-ABCDEFABCDEF")==output->entries,"logical lookup exposes alias for explicit rejection");
        Expect(output->Find("invalid")==nullptr,"invalid lookup held");
        const bool aliases=scenario=="identical-aliases"||scenario=="reverse-aliases";
        const bool prefixes=scenario=="prefix-candidates"||scenario=="reverse-candidates";
        Expect(proof->prefix_candidates==static_cast<unsigned>(aliases||prefixes?2:1),"all prefix candidates visited");
        Expect(proof->full_sha_matches==static_cast<unsigned>(aliases?2:1),"complete-hash match count");
        const std::string chosen=std::string(word?"wp_":"np_")+(aliases?"a_":"target_")+std::string(argv[4],12)+(word?".wqwp":".wqnp");
        Expect(chosen==proof->selected_basename.data(),"stable full-hash selected basename");
        bool clean_tail=true;for(size_t i=chosen.size()+1;i<proof->selected_basename.size();++i)clean_tail&=proof->selected_basename[i]==0;
        Expect(clean_tail,"canonical selected name tail");
    }else{
        Expect(!proof->payload_complete,"failure does not publish complete payload");
        Expect(output.get()==old&&output->entry_count==773,"failure preserves previous output");
    }
    if(scenario=="drift-content")Expect(changed,"same-stat content fault exercised");
    if(scenario=="reentry")Expect(reentered,"recursive callback exercised");
    if(heap_failure)Expect(heap_calls>=heap_failure,"PSRAM fault reached");
    if(json_failure)Expect(json_calls>=json_failure,"cJSON fault reached");
    if(hash_failure)Expect(hash_calls>=hash_failure,"SHA fault reached");
    std::printf("Allocation boundaries: heap=%u json=%u hash=%u;\n",heap_calls,json_calls,hash_calls);
    output.reset();delete proof;Expect(spans.empty(),"all PSRAM released");
    std::printf("Recovery pack source: %u checks, %u failures;\n",checks,failures);
    return failures?1:0;
}
