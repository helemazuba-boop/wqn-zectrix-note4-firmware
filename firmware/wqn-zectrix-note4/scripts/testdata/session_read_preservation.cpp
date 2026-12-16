// Production file decoder, backup selector, encoder, SaveSessionRaw and
// AtomicWrite. Actual SDK CRC; only scope and libc/file boundaries are ports.
#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>
@@HEADER@@
#include "esp_rom_crc.h"
using Bytes = std::vector<uint8_t>;
bool scope_ready=true;
namespace wqn {
uint32_t GetDeckScopeGeneration(){return 7;}
bool IsWordDeckScopeReady(){return scope_ready;}
}
void Log(const char*,const char*,...){}
#define ESP_LOGW(...) Log(__VA_ARGS__)
#define ESP_LOGI(...) Log(__VA_ARGS__)
#define ESP_RETURN_ON_ERROR(expr,...) do {const int r=(expr);if(r!=ESP_OK)return r;} while(false)
constexpr char kTag[]="session-IO-fixture";
namespace production {
@@CONSTANTS@@
@@RECORDS@@
@@CODECS@@
@@PATHS@@
@@READWRITE@@
// The scheduling path is production code. Budget and physical compactor are
// ports: these tests prove whether an unreadable slot reaches that boundary.
unsigned compaction_calls=0;
[[maybe_unused]] esp_err_t CheckOutboxAppendBudget(const OutboxScan&,bool){return ESP_OK;}
esp_err_t CompactCachedOutbox(OutboxScan*){++compaction_calls;return ESP_OK;}
@@CHECKPOINT@@
}
using namespace production;
using Session = wqn::Persisted@@DOMAIN@@Session;
std::string directory,primary,backup,temporary,fault,target;
unsigned checks=0,failures=0,source_reads=0,backup_reads=0,write_opens=0,mutations=0;
struct Stream {char role;bool reading;unsigned reads=0;bool error=false;};
std::map<FILE*,Stream> streams;
void Test(bool good,const char* label){
    ++checks;if(!good){++failures;std::printf("FAIL session-read: %s\n",label);}
}
extern "C" {
FILE* __real_fopen(const char*,const char*);
size_t __real_fread(void*,size_t,size_t,FILE*);
size_t __real___fread_chk(void*,size_t,size_t,size_t,FILE*);
int __real_fclose(FILE*);
int __real_fgetc(FILE*);
int __real_ferror(FILE*);
int __real_feof(FILE*);
int __real_stat(const char*,struct stat*);
int __real_rename(const char*,const char*);
int __real_remove(const char*);
}
std::string Map(const char* path){
    if(std::strncmp(path,"/storage/",9)!=0)return path;
    return directory+"/"+std::string(path+9);
}
char Role(const char* path){
    const auto mapped=Map(path);
    return mapped==primary?'P':mapped==backup?'B':'T';
}
bool Inject(const Stream& s){return s.reading && s.role==(target=="backup"?'B':'P');}
extern "C" FILE* __wrap_fopen(const char* path,const char* mode){
    const char role=Role(path);const bool reading=std::strcmp(mode,"rb")==0;
    if(!reading)++write_opens;
    if(reading){if(role=='P')++source_reads;else if(role=='B')++backup_reads;}
    if(reading&&role==(target=="backup"?'B':'P')){
        if(fault=="open-eio"){errno=EIO;return nullptr;}
        if(fault=="open-denied"){errno=EACCES;return nullptr;}
        if(fault=="open-oom"){errno=ENOMEM;return nullptr;}
    }
    FILE* file=__real_fopen(Map(path).c_str(),mode);
    if(file)streams.emplace(file,Stream{role,reading});
    return file;
}
size_t ReadCount(FILE* file,size_t count){
    auto& s=streams.at(file);++s.reads;
    if(Inject(s)){
        if((fault=="header-eio"&&s.reads==1)||(fault=="payload-eio"&&s.reads==2)){
            s.error=true;return count/2;
        }
        if((fault=="header-unknown"&&s.reads==1)||(fault=="payload-unknown"&&s.reads==2))return count/2;
        if((fault=="header-full-error"&&s.reads==1)||(fault=="payload-full-error"&&s.reads==2))s.error=true;
    }
    return count;
}
extern "C" size_t __wrap_fread(void* out,size_t n,size_t count,FILE* file){return __real_fread(out,n,ReadCount(file,count),file);}
extern "C" size_t __wrap___fread_chk(void* out,size_t max,size_t n,size_t count,FILE* file){return __real___fread_chk(out,max,n,ReadCount(file,count),file);}
extern "C" int __wrap_fgetc(FILE* file){
    auto& s=streams.at(file);
    if(Inject(s)&&fault=="tail-eio"){s.error=true;return EOF;}
    if(Inject(s)&&fault=="tail-unknown")return EOF; // No real EOF and no errno.
    return __real_fgetc(file);
}
extern "C" int __wrap_ferror(FILE* file){return streams.at(file).error?1:__real_ferror(file);}
extern "C" int __wrap_feof(FILE* file){return __real_feof(file);}
extern "C" int __wrap_fclose(FILE* file){
    const auto s=streams.at(file);streams.erase(file);
    const int error=__real_fclose(file);
    return Inject(s)&&fault=="close-eio"?EOF:error;
}
extern "C" int __wrap_stat(const char* path,struct stat* value){return __real_stat(Map(path).c_str(),value);}
extern "C" int __wrap_rename(const char* from,const char* to){++mutations;return __real_rename(Map(from).c_str(),Map(to).c_str());}
extern "C" int __wrap_remove(const char* path){++mutations;return __real_remove(Map(path).c_str());}
Bytes Read(const std::string& path){
    std::ifstream file(path,std::ios::binary);return Bytes((std::istreambuf_iterator<char>(file)),{});
}
void Put(const std::string& path,const Bytes& bytes){
    std::ofstream file(path,std::ios::binary|std::ios::trunc);file.write(reinterpret_cast<const char*>(bytes.data()),bytes.size());
    if(!file)std::abort();
}
Session Good(unsigned mode,bool newer){
    Session s;s.active=true;s.paused=newer;s.position=newer?1:0;
    s.remote.session_id=newer?"11111111-1111-1111-1111-111111111111":"22222222-2222-2222-2222-222222222222";
    s.remote.mode=static_cast<decltype(s.remote.mode)>(mode);
    s.remote.seed=newer?"primary-seed":"backup-seed";s.remote.next_sequence=newer?9:5;
#if WORD
    s.deck_scope_generation=7;
    wqn::StoredWordDeckId deck;std::snprintf(deck.value,sizeof(deck.value),"33333333-3333-3333-3333-333333333333");s.remote.deck_ids.push_back(deck);
    wqn::StoredWordPackSnapshot pin;std::snprintf(pin.deck_id,sizeof(pin.deck_id),"33333333-3333-3333-3333-333333333333");
#else
    s.remote.notebook_id="33333333-3333-3333-3333-333333333333";
    wqn::StoredNotePackSnapshot pin;std::snprintf(pin.notebook_id,sizeof(pin.notebook_id),"33333333-3333-3333-3333-333333333333");
#endif
    pin.content_revision=1;pin.pack_revision=2;std::memset(pin.sha256,'a',64);s.remote.snapshot.push_back(pin);
    for(unsigned i=0;i<3;++i){
        wqn::Stored@@DOMAIN@@SessionItem item;
        std::snprintf(item.item_id,sizeof(item.item_id),"00000000-0000-0000-0000-%012u",i);item.ordinal=i;
        @@ITEM_SCOPE@@
        s.remote.items.push_back(item);
    }
    return s;
}
Bytes Encode(const Session& session){
    Bytes payload;if(!EncodeSession(session,&payload))std::abort();
    SessionHeader h{};h.magic=kSessionMagic;h.version=kSessionSchemaVersion;h.payload_size=payload.size();h.payload_crc=Crc32(payload.data(),payload.size());
    Bytes out(sizeof(h)+payload.size());std::memcpy(out.data(),&h,sizeof(h));std::memcpy(out.data()+sizeof(h),payload.data(),payload.size());return out;
}
struct Case {const char* name;const char* io;const char* target;const char* p;const char* b;int expected;bool promote;};
Bytes Corrupt(Bytes bytes,const std::string& kind){
    if(kind=="header")bytes[0]^=1;
    if(kind=="short-header")bytes.resize(8);
    if(kind=="short-payload")bytes.pop_back();
    if(kind=="payload")bytes.back()^=1;
    if(kind=="trailing")bytes.push_back('!');
    if(kind=="decode"){
        bytes[16+3]=255;
        SessionHeader h;std::memcpy(&h,bytes.data(),sizeof(h));h.payload_crc=Crc32(bytes.data()+sizeof(h),bytes.size()-sizeof(h));std::memcpy(bytes.data(),&h,sizeof(h));
    }
    return bytes;
}
int Run(const Case& c,unsigned mode,bool outer){
    const Bytes fresh=Encode(Good(mode,true)),old=Encode(Good(mode,false));
    __real_remove(primary.c_str());__real_remove(backup.c_str());__real_remove(temporary.c_str());
    if(std::string(c.p)!="absent")Put(primary,Corrupt(fresh,c.p));
    if(std::string(c.b)!="absent")Put(backup,Corrupt(old,c.b));
    const Bytes beforeP=Read(primary),beforeB=Read(backup);
    const bool existedP=access(primary.c_str(),F_OK)==0,existedB=access(backup.c_str(),F_OK)==0;
    source_reads=backup_reads=write_opens=mutations=0;
    fault=c.io;target=c.target;
    Session output;output.remote.seed="unchanged-on-I/O-failure";
    int error;
    if(outer){@@OUTER_CALL@@}
    else error=LoadSessionFile((c.target==std::string("backup")?backup:primary).c_str(),&output);
    fault.clear();
    std::printf("CASE %s mode=%u %s error=%d writes=%u mutations=%u\n",c.name,mode,outer?"outer":"single",error,write_opens,mutations);
    Test(error==c.expected,"exact read/recovery result");
    Test(streams.empty(),"all opened streams closed");
    if(c.promote&&outer){
        Test(write_opens==1&&mutations==(std::string(c.p)=="absent"?1U:2U),"only normal backup promotion performs a durable rewrite");
        Test(Read(primary)==old && output.remote.session_id==Good(mode,false).remote.session_id,"valid backup recovered through production AtomicWrite");
    }else{
        Test(write_opens==0 && mutations==0,"unclassified reads cannot open/replace/delete source files");
        Test(existedP==(access(primary.c_str(),F_OK)==0) && beforeP==Read(primary),"original primary bytes and existence preserved");
    }
    Test(existedB==(access(backup.c_str(),F_OK)==0) && beforeB==Read(backup),"original backup bytes and existence preserved");
    Test(access(temporary.c_str(),F_OK)!=0,"no temporary file left behind");
    if(c.expected==ESP_OK&&!c.promote)Test(output.remote.session_id==Good(mode,true).remote.session_id,"current valid primary wins");
    return 0;
}
void RunCompaction(unsigned mode,bool unreadable){
    __real_remove(primary.c_str());__real_remove(backup.c_str());__real_remove(temporary.c_str());
    if(unreadable)Put(backup,Corrupt(Encode(Good(mode,false)),"payload"));
    else Put(primary,Encode(Good(mode,true)));
    const Bytes beforeP=Read(primary),beforeB=Read(backup);
    write_opens=mutations=compaction_calls=0;fault.clear();
    OutboxScan scan;scan.ack_records=kRuntimeCompactAckThreshold;
    OutboxRecord row{};row.mode=mode;row.sequence=0;
    std::snprintf(row.session_id,sizeof(row.session_id),"11111111-1111-1111-1111-111111111111");
    std::snprintf(row.item_id,sizeof(row.item_id),"00000000-0000-0000-0000-000000000000");
    scan.acknowledged.push_back(row);
    const int error=MaybeCompactCachedOutbox(&scan);
    std::printf("CASE compaction-%s mode=%u error=%d compactor_calls=%u\n",unreadable?"held":"healthy",mode,error,compaction_calls);
    Test(error==(unreadable?ESP_ERR_INVALID_CRC:ESP_OK),"real checkpoint scheduling retains missing-primary backup failure");
    Test(compaction_calls==(unreadable?0U:1U),"only checkpointed/valid sessions reach compactor boundary");
    Test(write_opens==0&&mutations==0&&beforeP==Read(primary)&&beforeB==Read(backup),"checkpoint gate does not repair or change source on these reads");
    Test(streams.empty(),"checkpoint scheduling closes every stream");
}
int main(int argc,char** argv){
    if(argc!=2)return 2;
    directory=argv[1];
    std::vector<Case> cases={
        {"healthy","","primary","valid","valid",ESP_OK,false},
        {"open-eio","open-eio","primary","valid","valid",ESP_FAIL,false},
        {"open-denied","open-denied","primary","valid","valid",ESP_FAIL,false},
        {"open-oom","open-oom","primary","valid","valid",ESP_ERR_NO_MEM,false},
        {"header-eio","header-eio","primary","valid","valid",ESP_FAIL,false},
        {"header-unknown","header-unknown","primary","valid","valid",ESP_FAIL,false},
        {"header-full-error","header-full-error","primary","valid","valid",ESP_FAIL,false},
        {"payload-eio","payload-eio","primary","valid","valid",ESP_FAIL,false},
        {"payload-unknown","payload-unknown","primary","valid","valid",ESP_FAIL,false},
        {"payload-full-error","payload-full-error","primary","valid","valid",ESP_FAIL,false},
        {"tail-eio","tail-eio","primary","valid","valid",ESP_FAIL,false},
        {"tail-unknown","tail-unknown","primary","valid","valid",ESP_FAIL,false},
        {"close-eio","close-eio","primary","valid","valid",ESP_FAIL,false},
        {"header-close-eio","close-eio","primary","header","valid",ESP_FAIL,false},
        {"missing-bad-backup","","backup","absent","payload",ESP_ERR_INVALID_CRC,false},
        {"missing-io-backup","open-eio","backup","absent","valid",ESP_FAIL,false},
        {"corrupt-io-backup","payload-eio","backup","payload","valid",ESP_FAIL,false},
        {"missing-close-backup","close-eio","backup","absent","valid",ESP_FAIL,false},
        {"missing-both","","primary","absent","absent",ESP_ERR_NOT_FOUND,false},
        {"both-bad","","primary","payload","payload",ESP_ERR_INVALID_CRC,false},
    };
    unsigned scenario_count=0;
    for(unsigned mode=0;mode<(WORD?7U:2U);++mode){
        @@SET_PATHS@@
        for(const auto& c:cases){Run(c,mode,true);++scenario_count;
            if(std::string(c.p)=="valid" && std::string(c.target)=="primary"){Run(c,mode,false);++scenario_count;}}
        for(const char* corrupt:{"absent","header","short-header","short-payload","payload","trailing","decode"}){
            Case c{corrupt,"","primary",corrupt,"valid",ESP_OK,true};Run(c,mode,true);++scenario_count;
        }
        RunCompaction(mode,true);RunCompaction(mode,false);scenario_count+=2;
    }
    std::printf("Session read preservation: %u scenarios, %u checks, %u failures (production readers/backup/AtomicWrite, SDK CRC; NOT HIL)\n",scenario_count,checks,failures);
    return failures?1:0;
}
