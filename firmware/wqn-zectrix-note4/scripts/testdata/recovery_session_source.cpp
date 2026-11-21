// Real production native codecs and source reader. POSIX/VFS, owner, boot,
// leases, heap and clock are explicit ports; SDK CRC and OpenSSL SHA are real.
#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <csignal>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <fstream>
#include <map>
#include <new>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>
#include <openssl/evp.h>
#include "runtime/recovery_session_source.h"
#include "runtime/storage_evidence.h"
#include "esp_rom_crc.h"
using namespace wqn;
using namespace wqn::runtime;
using Bytes=std::vector<uint8_t>;
namespace wqn {
Bytes EncodeWordForTest(const PersistedWordSession&);
Bytes EncodeNoteForTest(const PersistedNoteSession&);
esp_err_t OrdinaryWordForTest(const char*,PersistedWordSession*);
esp_err_t OrdinaryNoteForTest(const char*,PersistedNoteSession*);
}
std::map<std::string,Bytes> files;
struct Handle {std::string path;size_t offset=0;unsigned reads=0,stats=0;};
std::map<int,Handle> handles;
std::string primary,backup,fault,target,label;
bool owner=true,mounted=true,recovery=true,preservation=false,temp_lease=false,pack_lease=false,cancelled=false;
bool word=true,mutated=false,nested=false;
unsigned generation=3,checks=0,failures=0,cases=0,opens=0,backup_opens=0,closes=0,reads=0,hash_calls=0,fail_hash=0,allocations=0;
int64_t now=10;
RecoverySessionSourceRequest request;
RecoverySessionSourceBudget budget;
RecoverySessionSourceProof proof;
BoundedWordSessionOwner word_output;
BoundedNoteSessionOwner note_output;
bool measuring=false;
unsigned standard_allocations=0,fail_allocation=0;
bool legacy_psram_failure=false;
volatile unsigned* failure_marker=nullptr;
// The host VFS port owns maps/strings; their allocations are not firmware
// allocations and must not contaminate the production-code observation.
struct PortAllocations {
 bool before=measuring;
 PortAllocations(){measuring=false;}
 ~PortAllocations(){measuring=before;}
};
void Test(bool good,const char* message){++checks;if(!good){++failures;std::printf("FAIL session-source: [%s] %s\n",label.c_str(),message);}}
esp_err_t Call(){return word?ReadRecoveryWordSessionOnOwner(request,budget,&word_output,&proof):ReadRecoveryNoteSessionOnOwner(request,budget,&note_output,&proof);}
void Reenter(){
 if(nested)return;
 nested=true;const auto saved=proof;
 Test(Call()==ESP_ERR_INVALID_STATE,"recursive admission rejected");
 Test(proof.error==saved.error&&proof.source_bytes_decoded==saved.source_bytes_decoded&&proof.selected.sha256==saved.selected.sha256,"recursive output untouched");
}
bool Cancel(void*){
 if(!mutated){
  mutated=true;
  if(fault=="mutate-request")request.expected_sha256.fill(0);
  if(fault=="mutate-budget")budget.deadline_us=1;
  if(fault=="reentry")Reenter();
 }
 return cancelled;
}
bool HashFault(){
 ++hash_calls;
 if(fault=="deadline-sha")now=2000;
 if(fault=="cancel-sha")cancelled=true;
 if(fault=="reentry-sha")Reenter();
 return hash_calls==fail_hash;
}
void* heap_caps_malloc(size_t size,unsigned caps){
 if(legacy_psram_failure && (caps&1)){if(failure_marker)*failure_marker=1;return nullptr;}
 if(caps&2){++allocations;if(fault=="oom" || allocations==fail_allocation)return nullptr;}
 return std::malloc(size);
}
void heap_caps_free(void* p){std::free(p);}
int64_t esp_timer_get_time(){return now;}
bool esp_spiffs_mounted(const char* name){Test(std::strcmp(name,"storage")==0,"fixed mount");return mounted;}
namespace wqn::services {bool IsStorageServiceTask(){return owner;}}
namespace wqn::runtime {
bool HasActiveStorageTempFileLease(){return temp_lease;}
bool HasActivePackStreamPath(){return pack_lease;}
bool IsStorageEvidenceBootModeActive(){return recovery;}
esp_err_t ReadStorageEvidenceBootContextOnOwner(StorageEvidenceBootContext* c){
 c->observed_generation=generation;c->preservation_only=preservation;
 return recovery?ESP_OK:ESP_ERR_INVALID_STATE;
}}
bool Inject(const std::string& path){return path==(target=="B"?backup:primary);}
int Status(const std::string& path,struct stat* status){
 std::memset(status,0,sizeof(*status));const auto it=files.find(path);
 if(it==files.end()){errno=ENOENT;return -1;}
 status->st_mode=S_IFREG|0777;status->st_size=it->second.size();status->st_mtime=7;return 0;
}
extern "C" int __wrap_stat(const char* path,struct stat* status){
 PortAllocations port;
 const bool inject=Inject(path);
 if(inject&&fault=="stat-error"){errno=EACCES;return -1;}
 int result=Status(path,status);
 if(result==0&&inject){
  if(fault=="directory")status->st_mode=S_IFDIR|0777;
  if(fault=="oversize")status->st_size=1024*1024;
  if(fault=="named-drift"&&!handles.empty())++status->st_mtime;
  if(fault=="disappear-named"&&!handles.empty()){errno=ENOENT;return -1;}
 }
 return result;
}
extern "C" int __wrap_open(const char* path,int flags,...){
 PortAllocations port;
 ++opens;Test(flags==O_RDONLY,"only read opens");
 const std::string_view name(path);
 bool journal_path=false;
 for(const auto domain:kJournalDomains)
    for(size_t role=0;role<kRecoveryJournalCopies;++role)
        journal_path|=name==RecoveryJournalCopyPath(domain,static_cast<RecoveryJournalCopyRole>(role));
 for(const std::string_view rejected:{"/storage/wrej.v1","/storage/wrej.bak","/storage/wrej.tmp",
                                      "/storage/nrej.v1","/storage/nrej.bak","/storage/nrej.tmp"})
    journal_path|=name==rejected;
 Test(path==primary||path==backup||journal_path,"only fixed session/journal paths");
 if(path==backup)++backup_opens;
 if(Inject(path)){
  if(fault=="open-error"){errno=EIO;return -1;}
  if(fault=="open-oom"){errno=ENOMEM;return -1;}
  if(fault=="disappear-open"){errno=ENOENT;return -1;}
 }
 if(!files.count(path)){errno=ENOENT;return -1;}
 const int fd=100+opens;handles.emplace(fd,Handle{path});return fd;
}
extern "C" int __wrap_fstat(int fd,struct stat* status){
 PortAllocations port;
 auto& h=handles.at(fd);++h.stats;
 if(Inject(h.path)&&fault=="fstat-error"){errno=EIO;return -1;}
 const int result=Status(h.path,status);
 if(Inject(h.path)&&((fault=="opened-drift"&&h.stats==1)||(fault=="fd-drift"&&h.stats==2)))++status->st_size;
 return result;
}
extern "C" ssize_t __wrap_read(int fd,void* out,size_t count){
 PortAllocations port;
 auto& h=handles.at(fd);++h.reads;++reads;
 if(Inject(h.path)){
  if(fault=="deadline-read")now=2000;
  if(fault=="cancel-read")cancelled=true;
  if(fault=="read-error"||(fault=="tail-error"&&h.offset==files.at(h.path).size())){errno=EIO;return -1;}
  if(fault=="read-eintr"&&h.reads==1){errno=EINTR;return -1;}
  if(fault=="always-eintr"){now+=100;errno=EINTR;return -1;}
  if(fault=="early-zero")return 0;
  if(fault=="extra-byte"&&h.offset==files.at(h.path).size()){*static_cast<uint8_t*>(out)=42;return 1;}
  if(fault=="partial")count=std::min<size_t>(count,7);
 }
 const auto& bytes=files.at(h.path);const size_t got=std::min(count,bytes.size()-h.offset);
 if(got!=0)std::memcpy(out,bytes.data()+h.offset,got);
 h.offset+=got;return got;
}
extern "C" ssize_t __wrap___read_chk(int fd,void* out,size_t count,size_t capacity){
 Test(count<=capacity,"fortified read bounds");return __wrap_read(fd,out,count);
}
extern "C" int __wrap_close(int fd){
 PortAllocations port;
 const auto h=handles.at(fd);handles.erase(fd);++closes;
 if(Inject(h.path)&&fault=="close-error"){errno=EIO;return -1;}
 return 0;
}
std::array<uint8_t,32> Digest(const Bytes& bytes){
 std::array<uint8_t,32> hash{};unsigned size=0;
 if(EVP_Digest(bytes.data(),bytes.size(),hash.data(),&size,EVP_sha256(),nullptr)!=1||size!=32)std::abort();
 return hash;
}
Bytes EncodeOutput(){
 if(word){
  if(!word_output)return {0};
  const auto& b=*word_output;PersistedWordSession s;
  s.active=b.active;s.paused=b.paused;s.position=b.position;s.start_index=b.start_index;s.phase=b.phase;s.deck_scope_generation=b.deck_scope_generation;
  const auto& r=b.remote;auto& d=s.remote;
  d.session_id.assign(r.session_id.data(),r.session_id.size());d.mode=r.mode;d.purpose=r.purpose;d.ordering=r.ordering;
  d.seed.assign(r.seed.data(),r.seed.size());d.include_mastered=r.include_mastered;d.optional_count=r.optional_count;d.next_sequence=r.next_sequence;d.progress_revision=r.progress_revision;
  d.deck_ids.assign(r.deck_ids.begin(),r.deck_ids.end());d.snapshot.assign(r.snapshot.begin(),r.snapshot.end());d.items.assign(r.items.begin(),r.items.end());
  d.cursor.assign(r.cursor.data(),r.cursor.size());d.has_more=r.has_more;return EncodeWordForTest(s);
 }
 if(!note_output)return {0};
 const auto& b=*note_output;PersistedNoteSession s;s.active=b.active;s.paused=b.paused;s.position=b.position;
 const auto& r=b.remote;auto& d=s.remote;
 d.session_id.assign(r.session_id.data(),r.session_id.size());d.mode=r.mode;d.ordering=r.ordering;d.seed.assign(r.seed.data(),r.seed.size());
 d.notebook_id.assign(r.notebook_id.data(),r.notebook_id.size());d.include_archived=r.include_archived;d.optional_count=r.optional_count;d.next_sequence=r.next_sequence;d.progress_revision=r.progress_revision;
 d.snapshot.assign(r.snapshot.begin(),r.snapshot.end());d.items.assign(r.items.begin(),r.items.end());d.cursor.assign(r.cursor.data(),r.cursor.size());d.has_more=r.has_more;return EncodeNoteForTest(s);
}
const char* sid="11111111-1111-1111-1111-111111111111";
Bytes Good(unsigned mode,unsigned count=1){
 if(word){PersistedWordSession s;s.active=true;s.paused=true;s.deck_scope_generation=7;s.remote.mode=static_cast<protocol::word_study_v1::Mode>(mode);s.remote.session_id=sid;
  s.remote.seed="fixture";StoredWordDeckId deck;std::strcpy(deck.value,"33333333-3333-3333-3333-333333333333");s.remote.deck_ids.push_back(deck);
  StoredWordSessionItem i;std::strcpy(i.item_id,"44444444-4444-4444-4444-444444444444");std::strcpy(i.deck_id,deck.value);for(unsigned n=0;n<count;++n){i.ordinal=n;s.remote.items.push_back(i);}return EncodeWordForTest(s);
 }
 PersistedNoteSession s;s.active=true;s.remote.mode=static_cast<protocol::note_study_v1::Mode>(mode);s.remote.session_id=sid;s.remote.seed="fixture";
 s.remote.notebook_id="33333333-3333-3333-3333-333333333333";StoredNoteSessionItem i;std::strcpy(i.item_id,"44444444-4444-4444-4444-444444444444");std::strcpy(i.notebook_id,s.remote.notebook_id.c_str());for(unsigned n=0;n<count;++n){i.ordinal=n;s.remote.items.push_back(i);}return EncodeNoteForTest(s);
}
void Crc(Bytes* bytes){uint32_t crc=esp_rom_crc32_le(UINT32_MAX,bytes->data()+16,bytes->size()-16)^UINT32_MAX;std::memcpy(bytes->data()+12,&crc,4);}
Bytes Changed(Bytes b,const std::string& kind){
 if(kind=="crc")b.back()^=1;
 if(kind=="magic")b[0]^=1;
 if(kind=="old")b[4]=0;
 if(kind=="future")++b[4];
 if(kind=="reserved")b[6]=1;
 if(kind=="short")b.resize(8);
 if(kind=="empty")b.clear();
 if(kind=="length")b.push_back(33);
 if(kind=="decode"){b[16]=2;Crc(&b);}
 if(kind=="invalid-sid"){const auto p=std::search(b.begin(),b.end(),sid,sid+36);if(p==b.end())std::abort();*p='g';Crc(&b);}
 if(kind=="noncanonical"){
  const auto p=std::search(b.begin(),b.end(),"44444444-4444-4444-4444-444444444444","44444444-4444-4444-4444-444444444444"+36);
  if(p==b.end())std::abort();
  *p=0;Crc(&b);
 }
 return b;
}
void Reset(unsigned mode,const Bytes& selected,bool use_backup){
 Test(handles.empty(),"no leaked fd before reset");files.clear();
 primary=word?RetainedWordSessionPath(static_cast<protocol::word_study_v1::Mode>(mode),false):RetainedNoteSessionPath(false);
 backup=word?RetainedWordSessionPath(static_cast<protocol::word_study_v1::Mode>(mode),true):RetainedNoteSessionPath(true);
 files[primary]=selected;files[backup]=selected;
 fault.clear();target="P";owner=mounted=recovery=true;preservation=temp_lease=pack_lease=cancelled=false;generation=3;now=10;
 mutated=nested=false;opens=backup_opens=closes=reads=hash_calls=fail_hash=allocations=0;
 request={};request.mode=mode;request.backup=use_backup;request.expected_bytes=selected.size();request.expected_sha256=Digest(selected);
 budget={1000,Cancel,nullptr};proof={};proof.source_bytes_decoded=true;
 word_output.reset();note_output.reset();
 if(word){word_output.reset(static_cast<BoundedWordSession*>(std::malloc(sizeof(BoundedWordSession))));
  if(DecodeBoundedRetainedWordSessionBytes(selected.data(),selected.size(),word_output.get())!=ESP_OK)std::abort();
  word_output->remote.seed.assign("sentinel",8);
 }else{note_output.reset(static_cast<BoundedNoteSession*>(std::malloc(sizeof(BoundedNoteSession))));
  if(DecodeBoundedRetainedNoteSessionBytes(selected.data(),selected.size(),note_output.get())!=ESP_OK)std::abort();
  note_output->remote.seed.assign("sentinel",8);
 }
 fail_allocation=standard_allocations=0;
}
void Run(int expected,bool backup_expected=false){
 ++cases;const auto before=files;const auto output=EncodeOutput();
 const void* retained=word?static_cast<void*>(word_output.get()):static_cast<void*>(note_output.get());
 standard_allocations=0;measuring=true;const int error=Call();measuring=false;
 Test(standard_allocations==0,"production source/decoder/comparator performs no C++ allocations");
 if(error!=expected)std::printf("DETAIL session-source: [%s] got=%d expected=%d opens=%u reads=%u primary-read=%d selected-read=%d decode=%d\n",label.c_str(),error,expected,opens,reads,proof.primary.read_error,proof.selected.read_error,proof.selected.decode_error);
 Test(error==expected,"exact error");Test(proof.error==error,"proof error matches");
 Test(proof.source_bytes_decoded==(error==ESP_OK),"completion only on success");
 Test(handles.empty(),"all handles closed");Test(files==before,"source bytes unchanged");
 Test((backup_opens>0)==backup_expected,"backup precedence");
 if(error!=ESP_OK){Test(EncodeOutput()==output,"failed session output unchanged");
  Test((word?static_cast<void*>(word_output.get()):static_cast<void*>(note_output.get()))==retained,"failed output ownership unchanged");}
 else{Test(proof.selected.bytes_read&&proof.selected.size==request.expected_bytes,"actual source size");
  // Mutable caller request is intentionally corrupted after admission.
  Test(EncodeOutput()==before.at(request.backup?backup:primary),"native bytes output parity");}
}
Bytes Rich(unsigned mode){
 const auto simple=Good(mode,3);
 if(word){PersistedWordSession s;if(DecodeRetainedWordSessionBytes(simple.data(),simple.size(),&s)!=ESP_OK)std::abort();
  s.position=2;s.start_index=1234;s.phase=WordPresentationPhase::kBack;s.remote.purpose=protocol::word_study_v1::Purpose::kLookup;s.remote.ordering=protocol::word_study_v1::Ordering::kMistakeWordsV1;
  s.remote.seed.assign(64,'z');s.remote.cursor.assign(256,'c');s.remote.has_more=s.remote.include_mastered=true;s.remote.optional_count=17;s.remote.next_sequence=UINT64_MAX-2;s.remote.progress_revision=UINT64_MAX-3;
  StoredWordPackSnapshot pin;std::strcpy(pin.deck_id,s.remote.deck_ids[0].value);pin.content_revision=123;pin.pack_revision=321;std::memset(pin.sha256,'a',64);s.remote.snapshot.push_back(pin);
  return EncodeWordForTest(s);
 }
 PersistedNoteSession s;if(DecodeRetainedNoteSessionBytes(simple.data(),simple.size(),&s)!=ESP_OK)std::abort();
 s.paused=true;s.position=2;s.remote.ordering=protocol::note_study_v1::Ordering::kLeastRecentlyViewedV1;
 s.remote.seed.assign(64,'z');s.remote.cursor.assign(256,'c');s.remote.has_more=s.remote.include_archived=true;s.remote.optional_count=17;s.remote.next_sequence=UINT64_MAX-2;s.remote.progress_revision=UINT64_MAX-3;
 StoredNotePackSnapshot pin;std::strcpy(pin.notebook_id,s.remote.notebook_id.c_str());pin.content_revision=123;pin.pack_revision=321;std::memset(pin.sha256,'b',64);s.remote.snapshot.push_back(pin);
 std::memset(s.remote.items[1].last_opened_at,'t',32);return EncodeNoteForTest(s);
}
void PrefixParity(const Bytes& good,const std::string& prefix){
 BoundedWordSessionOwner w(static_cast<BoundedWordSession*>(std::malloc(sizeof(BoundedWordSession))));
 BoundedNoteSessionOwner n(static_cast<BoundedNoteSession*>(std::malloc(sizeof(BoundedNoteSession))));
 for(size_t cut=0;cut<good.size();++cut){
  Bytes raw(good.begin(),good.begin()+cut);if(raw.empty())raw.reserve(1);
  if(cut>=16){const uint32_t size=cut-16;std::memcpy(raw.data()+8,&size,4);Crc(&raw);}
  // Ensure even zero bytes have a valid address for exact legacy error parity.
  const uint8_t empty=0;const uint8_t* bytes=raw.empty()?&empty:raw.data();
  PersistedWordSession old_word;PersistedNoteSession old_note;
  const int expected=word?DecodeRetainedWordSessionBytes(bytes,cut,&old_word):DecodeRetainedNoteSessionBytes(bytes,cut,&old_note);
  label=prefix+"every-prefix-"+std::to_string(cut);standard_allocations=0;measuring=true;
  const int observed=word?DecodeBoundedRetainedWordSessionBytes(bytes,cut,w.get()):DecodeBoundedRetainedNoteSessionBytes(bytes,cut,n.get());measuring=false;
  Test(expected!=ESP_OK&&observed==expected,"every truncated payload matches the native legacy error");
  Test(standard_allocations==0,"bounded decoder uses no standard allocation on malformed bytes");
 }
}
void LegacyOomWitness(const Bytes& good){
 void* shared=mmap(nullptr,4096,PROT_READ|PROT_WRITE,MAP_SHARED|MAP_ANONYMOUS,-1,0);
 if(shared==MAP_FAILED)std::abort();
 failure_marker=static_cast<volatile unsigned*>(shared);*failure_marker=0;
 const pid_t pid=fork();if(pid<0)std::abort();
 if(pid==0){
  const struct rlimit no_core={0,0};setrlimit(RLIMIT_CORE,&no_core);legacy_psram_failure=true;
  PersistedWordSession w;PersistedNoteSession n;
  if(word)DecodeRetainedWordSessionBytes(good.data(),good.size(),&w);else DecodeRetainedNoteSessionBytes(good.data(),good.size(),&n);
  _exit(99);
 }
 int status=0;if(waitpid(pid,&status,0)!=pid)std::abort();
 Test(*failure_marker==1,"legacy real PSRAM allocator received an injected null");
 Test(WIFSIGNALED(status)&&WTERMSIG(status)==SIGABRT,"legacy production session container abort witnessed in isolated child");
 failure_marker=nullptr;munmap(shared,4096);
}
void Cases(unsigned mode,const std::string& directory){
 const Bytes good=Good(mode);const std::string prefix=(word?"word-":"note-")+std::to_string(mode)+"/";
 label=prefix+"positive";Reset(mode,good,false);Run(ESP_OK);
 label=prefix+"large-500";Reset(mode,Good(mode,500),false);Run(ESP_OK);Test(reads>50,"multi-chunk native maximum item count");
 // Compare pointer decoder with ordinary production vector/file decoder.
 label=prefix+"decoded-object-oom";Reset(mode,good,false);fail_allocation=2;Run(ESP_ERR_NO_MEM);
 label=prefix+"probe-object-oom";Reset(mode,good,true);fail_allocation=2;Run(ESP_ERR_NO_MEM);
 label=prefix+"selected-backup-object-oom";Reset(mode,good,true);files.erase(primary);fail_allocation=2;Run(ESP_ERR_NO_MEM,true);
 for(unsigned n=1;n<=4;++n){
  label=prefix+"primary-and-backup-allocation-"+std::to_string(n);Reset(mode,good,true);files[primary]=Changed(good,"crc");fail_allocation=n;Run(ESP_ERR_NO_MEM,n>2);
  Test(allocations>=n,"each application allocation fault reached");
 }
 label=prefix+"ordinary-parity";const auto path=directory+"/parity";
 {std::ofstream f(path,std::ios::binary);f.write(reinterpret_cast<const char*>(good.data()),good.size());}
 if(word){PersistedWordSession s;Test(OrdinaryWordForTest(path.c_str(),&s)==ESP_OK&&EncodeWordForTest(s)==good,"ordinary Word parity");}
 else{PersistedNoteSession s;Test(OrdinaryNoteForTest(path.c_str(),&s)==ESP_OK&&EncodeNoteForTest(s)==good,"ordinary Note parity");}
 const std::vector<std::pair<std::string,int>> bad={{"crc",ESP_ERR_INVALID_CRC},{"magic",ESP_ERR_INVALID_VERSION},{"old",ESP_ERR_INVALID_VERSION},
  {"future",ESP_ERR_INVALID_STATE},{"reserved",ESP_ERR_INVALID_STATE},{"short",ESP_ERR_INVALID_SIZE},{"empty",ESP_ERR_INVALID_SIZE},
  {"length",ESP_ERR_INVALID_SIZE},{"decode",ESP_ERR_INVALID_RESPONSE},{"invalid-sid",ESP_ERR_INVALID_STATE},{"noncanonical",ESP_ERR_INVALID_STATE}};
 for(const auto& [kind,error]:bad){
  label=prefix+kind;Reset(mode,good,false);files[primary]=Changed(good,kind);request.expected_bytes=good.size();request.expected_sha256=Digest(files[primary]);Run(error);
  label=prefix+"backup-"+kind;Reset(mode,good,true);files[primary]=Changed(good,kind);
  const bool allow=kind!="future"&&kind!="reserved"&&kind!="invalid-sid"&&kind!="noncanonical";
  // An otherwise valid primary with invalid SID still blocks backup.
  Run(allow?ESP_OK:ESP_ERR_INVALID_STATE,allow);
 }
 label=prefix+"primary-missing";Reset(mode,good,false);files.erase(primary);Run(ESP_ERR_NOT_FOUND);
 label=prefix+"backup-missing-primary";Reset(mode,good,true);files.erase(primary);Run(ESP_OK,true);
 label=prefix+"valid-primary-holds-backup";Reset(mode,good,true);Run(ESP_ERR_INVALID_STATE);
 label=prefix+"wrong-primary-mode-holds-backup";Reset(mode,good,true);files[primary]=Good((mode+1)%(word?7:2));Run(ESP_ERR_INVALID_STATE);
 label=prefix+"wrong-mode";Reset(mode,good,false);files[primary]=Good((mode+1)%(word?7:2));request.expected_bytes=files[primary].size();request.expected_sha256=Digest(files[primary]);Run(ESP_ERR_INVALID_STATE);
 for(const auto& [name,error]:std::vector<std::pair<std::string,int>>{{"stat-error",ESP_FAIL},{"directory",ESP_ERR_INVALID_SIZE},{"oversize",ESP_ERR_INVALID_SIZE},
  {"open-error",ESP_FAIL},{"open-oom",ESP_ERR_NO_MEM},{"disappear-open",ESP_FAIL},{"fstat-error",ESP_FAIL},{"opened-drift",ESP_FAIL},
  {"fd-drift",ESP_FAIL},{"named-drift",ESP_FAIL},{"disappear-named",ESP_FAIL},{"read-error",ESP_FAIL},{"tail-error",ESP_FAIL},{"early-zero",ESP_FAIL},
  {"extra-byte",ESP_FAIL},{"close-error",ESP_FAIL},{"oom",ESP_ERR_NO_MEM},{"always-eintr",ESP_ERR_TIMEOUT},
  {"deadline-read",ESP_ERR_TIMEOUT},{"cancel-read",ESP_ERR_INVALID_STATE},{"deadline-sha",ESP_ERR_TIMEOUT},{"cancel-sha",ESP_ERR_INVALID_STATE}}){
  label=prefix+name;Reset(mode,good,false);fault=name;Run(error);Test(reads>0||name.find("read")==std::string::npos,"read port exercised");
  label=prefix+"backup-probe-"+name;Reset(mode,good,true);fault=name;Run(error);
  label=prefix+"backup-selected-"+name;Reset(mode,good,true);files.erase(primary);target="B";fault=name;Run(error,name!="stat-error"&&name!="directory"&&name!="oversize");
 }
 for(const char* name:{"partial","read-eintr","mutate-request","mutate-budget","reentry","reentry-sha"}){
  label=prefix+name;Reset(mode,good,false);fault=name;Run(ESP_OK);
 }
 for(unsigned n=1;n<=3;++n){label=prefix+"sha-failure-"+std::to_string(n);Reset(mode,good,false);fail_hash=n;Run(ESP_FAIL);Test(hash_calls>=n,"SHA fault site exercised");}
 for(const char* name:{"non-owner","normal","preservation","future-schema","unmounted","temp-lease","pack-lease","expired","cancelled","no-deadline","bad-mode","bad-size","hash-mismatch","size-mismatch"}){
  label=prefix+name;Reset(mode,good,false);int e=ESP_ERR_INVALID_STATE;
  if(label.find("non-owner")!=std::string::npos)owner=false;
  if(std::strcmp(name,"normal")==0)recovery=false;
  if(std::strcmp(name,"preservation")==0)preservation=true;
  if(std::strcmp(name,"future-schema")==0)generation=4;
  if(std::strcmp(name,"unmounted")==0)mounted=false;
  if(std::strcmp(name,"temp-lease")==0)temp_lease=true;
  if(std::strcmp(name,"pack-lease")==0)pack_lease=true;
  if(std::strcmp(name,"expired")==0){now=2000;e=ESP_ERR_TIMEOUT;}
  if(std::strcmp(name,"cancelled")==0)cancelled=true;
  if(std::strcmp(name,"no-deadline")==0){budget.deadline_us=0;e=ESP_ERR_INVALID_ARG;}
  if(std::strcmp(name,"bad-mode")==0){request.mode=99;e=ESP_ERR_INVALID_ARG;}
  if(std::strcmp(name,"bad-size")==0){request.expected_bytes=0;e=ESP_ERR_INVALID_ARG;}
  if(std::strcmp(name,"hash-mismatch")==0){request.expected_sha256[0]^=1;e=ESP_ERR_INVALID_CRC;}
  if(std::strcmp(name,"size-mismatch")==0){++request.expected_bytes;e=ESP_ERR_INVALID_CRC;}
  Run(e);
 }
 label=prefix+"rich-native-fields";const auto rich=Rich(mode);Reset(mode,rich,false);Run(ESP_OK);
 PrefixParity(rich,prefix);
 if(mode==0){label=prefix+"legacy-oom-witness";LegacyOomWitness(good);}
 // Unaligned input must be supported; null/oversize/invalid output fail safely.
 label=prefix+"pure-API";Bytes unaligned(1,0);unaligned.insert(unaligned.end(),good.begin(),good.end());
 standard_allocations=0;measuring=true;
 const int bounded=word?DecodeBoundedRetainedWordSessionBytes(unaligned.data()+1,good.size(),word_output.get()):DecodeBoundedRetainedNoteSessionBytes(unaligned.data()+1,good.size(),note_output.get());measuring=false;
 Test(bounded==ESP_OK,"unaligned bounded native decode");Test(standard_allocations==0,"unaligned bounded decode does not allocate");
 if(word){PersistedWordSession s;Test(DecodeRetainedWordSessionBytes(unaligned.data()+1,good.size(),&s)==ESP_OK,"unaligned Word decode");
  Test(DecodeRetainedWordSessionBytes(nullptr,0,&s)==ESP_ERR_INVALID_ARG,"null Word bytes");}
 else{PersistedNoteSession s;Test(DecodeRetainedNoteSessionBytes(unaligned.data()+1,good.size(),&s)==ESP_OK,"unaligned Note decode");
  Test(DecodeRetainedNoteSessionBytes(nullptr,0,&s)==ESP_ERR_INVALID_ARG,"null Note bytes");}
}
int main(int argc,char** argv){
 if(argc!=2)return 2;
 for(unsigned d=0;d<2;++d){word=d==0;for(unsigned mode=0;mode<(word?7:2);++mode)Cases(mode,argv[1]);}
 std::printf("Recovery session source: %u cases, %u checks, %u failures; production/SDK; NOT HIL\n",cases,checks,failures);return failures?1:0;
}
