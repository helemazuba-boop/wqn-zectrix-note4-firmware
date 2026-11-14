#define main UnusedSourceMain
#include "@@SOURCE_PORTS@@"
#undef main
#include "runtime/recovery_descriptor_source.h"
#include "word_local_session.h"
namespace wqn {
Bytes NativeDescriptorEncode(const LocalWordSessionDescriptor&);
esp_err_t NativeDescriptorDecode(const Bytes&,const std::string&,LocalWordSessionDescriptor*);
}
RecoveryDescriptorSourceRequest dr;
BoundedWordDescriptorOwner descriptor;
unsigned descriptor_cases=0;
constexpr char descriptor_sid[]="abcdefab-abcd-abcd-abcd-abcdefabcdef";
void D(bool okay,const char* why){++checks;if(!okay){++failures;std::printf("FAIL descriptor-source: [%s] %s\n",label.c_str(),why);}}
std::string DescriptorPath(std::string id,bool bak=false){id.erase(std::remove(id.begin(),id.end(),'-'),id.end());return "/storage/wl"+id.substr(0,24)+(bak?".bak":".v1");}
LocalWordSessionDescriptor Model(unsigned mode=0,unsigned count=3,unsigned decks=1){
 LocalWordSessionDescriptor d;auto& s=d.session;auto& r=s.remote;
 s.active=true;s.start_index=500;s.deck_scope_generation=7;d.total_count=1000;
 r.session_id=descriptor_sid;r.mode=static_cast<protocol::word_study_v1::Mode>(mode);r.ordering=static_cast<protocol::word_study_v1::Ordering>(mode);
 r.include_mastered=mode==0;r.seed="round_seed-7";r.optional_count=500;r.progress_revision=123;
 for(unsigned i=0;i<decks;++i){StoredWordDeckId deck;std::snprintf(deck.value,37,"12345678-1234-1234-1234-%012x",i);r.deck_ids.push_back(deck);
  StoredWordPackSnapshot pin;std::strcpy(pin.deck_id,deck.value);pin.content_revision=i;pin.pack_revision=i+1;std::memset(pin.sha256,'a'+i%6,64);r.snapshot.push_back(pin);}
 for(unsigned i=0;i<count;++i){StoredWordSessionItem item;std::snprintf(item.item_id,37,"87654321-4321-4321-4321-%012x",i);std::strcpy(item.deck_id,r.deck_ids[i%decks].value);item.ordinal=i;r.items.push_back(item);}
 return d;
}
LocalWordSessionDescriptor Legacy(const BoundedWordDescriptor& d){
 LocalWordSessionDescriptor result;auto& s=result.session;auto& r=s.remote;const auto& b=d.remote;
 result.total_count=d.total_count;s.active=d.active;s.paused=d.paused;s.position=d.position;s.start_index=d.start_index;s.phase=d.phase;s.deck_scope_generation=d.deck_scope_generation;
 r.session_id=storage_codec::View(b.session_id);r.seed=storage_codec::View(b.seed);r.cursor=storage_codec::View(b.cursor);r.mode=b.mode;r.purpose=b.purpose;r.ordering=b.ordering;
 r.include_mastered=b.include_mastered;r.optional_count=b.optional_count;r.next_sequence=b.next_sequence;r.progress_revision=b.progress_revision;r.has_more=b.has_more;
 for(const auto& x:b.items)r.items.push_back(x);
 for(const auto& x:b.deck_ids)r.deck_ids.push_back(x);
 for(const auto& x:b.snapshot)r.snapshot.push_back(x);
 return result;
}
esp_err_t DescCall(){return ReadRecoveryWordDescriptorOnOwner(dr,budget,&descriptor,&proof);}
bool DescCancel(void*){
 if(!mutated){mutated=true;
  if(fault=="mutate-request"){dr.session_id.fill('z');dr.mode=255;dr.pin.expected_sha256.fill(0);dr.pin.expected_bytes=0;dr.pin.backup=!dr.pin.backup;}
  if(fault=="mutate-budget")budget.deadline_us=1;
  if(fault=="reentry"){const auto p=proof;auto* old=descriptor.get();
   D(DescCall()==ESP_ERR_INVALID_STATE,"descriptor recursive call rejected");D(descriptor.get()==old&&std::memcmp(&p,&proof,sizeof(p))==0,"descriptor recursive proof preserved");
   Reenter();
  }
 }
 return cancelled;
}
void Setup(const Bytes& bytes,unsigned mode=0,bool bak=false){
 word=true;Reset(mode,Good(mode),false);files.clear();primary=DescriptorPath(descriptor_sid);backup=DescriptorPath(descriptor_sid,true);files[primary]=files[backup]=bytes;
 dr={};std::strcpy(dr.session_id.data(),descriptor_sid);dr.mode=mode;dr.pin={bak,static_cast<uint32_t>(bytes.size()),Digest(bytes)};
 descriptor.reset(static_cast<BoundedWordDescriptor*>(std::malloc(sizeof(BoundedWordDescriptor))));const auto old=NativeDescriptorEncode(Model());
 if(DecodeBoundedWordDescriptorBytes(old.data(),old.size(),descriptor.get())!=ESP_OK)std::abort();
 descriptor->total_count=9999;
 proof={};proof.source_bytes_decoded=true;budget={1000,DescCancel,nullptr};
}
void Eval(esp_err_t expected,bool backup_expected=false){
 ++descriptor_cases;const auto before=files;auto* old=descriptor.get();const auto* p=reinterpret_cast<const uint8_t*>(old);const Bytes previous(p,p+sizeof(*old));
 measuring=true;const auto error=DescCall();measuring=false;
 if(error!=expected)std::printf("DETAIL descriptor-source [%s] got=%d expected=%d primary-decode=%d\n",label.c_str(),error,expected,proof.primary.decode_error);
 D(error==expected&&proof.error==error,"exact source result");D(proof.source_bytes_decoded==(error==ESP_OK),"complete only on success");
 D(files==before&&handles.empty(),"all originals unchanged and handles closed");D(standard_allocations==0,"zero standard C++ allocations");D((backup_opens>0)==backup_expected,"independent primary precedence");
 if(error==ESP_OK){const auto encoded=NativeDescriptorEncode(Legacy(*descriptor));D(encoded==before.at(proof.backup?backup:primary),"every bounded field re-encodes to independent native bytes");}
 else{D(old==descriptor.get()&&std::memcmp(old,previous.data(),previous.size())==0,"old entire descriptor owner unchanged");}
}
void Put(Bytes& b,size_t at,uint64_t value,size_t n){for(size_t i=0;i<n;++i)b[at+i]=value>>(8*i);}
void HeaderCrc(Bytes& b){Put(b,57,esp_rom_crc32_le(UINT32_MAX,b.data(),57)^UINT32_MAX,4);}
void PayloadCrc(Bytes& b){Put(b,8,b.size()-61,4);Put(b,12,esp_rom_crc32_le(UINT32_MAX,b.data()+61,b.size()-61)^UINT32_MAX,4);HeaderCrc(b);}
int main(){
 for(unsigned mode:{0U,5U}){
  for(unsigned n:{1U,96U,500U})for(unsigned decks:{1U,32U}){label="native-rich";auto model=Model(mode,n,decks);auto bytes=NativeDescriptorEncode(model);LocalWordSessionDescriptor native;
   D(NativeDescriptorDecode(bytes,descriptor_sid,&native)==ESP_OK&&NativeDescriptorEncode(native)==bytes,"frozen ordinary native round trip");Setup(bytes,mode);Eval(ESP_OK);}
  const auto bytes=NativeDescriptorEncode(Model(mode));
  for(bool bak:{false,true}){label="valid-primary-holds-backup";Setup(bytes,mode,bak);Eval(bak?ESP_ERR_INVALID_STATE:ESP_OK);}
  label="missing-primary";Setup(bytes,mode,true);files.erase(primary);Eval(ESP_OK,true);
  label="crc-primary";Setup(bytes,mode,true);files[primary].back()^=1;Eval(ESP_OK,true);
  label="truncated-primary";Setup(bytes,mode,true);files[primary].resize(30);Eval(ESP_OK,true);
  for(bool bak:{false,true})for(const auto& kind:{"future","reserved","magic","header-sid","bad-total","inactive","duplicate","bad-ordinal","noncanonical"}){
   auto changed=bytes;
   if(std::strcmp(kind,"future")==0)changed[4]=2;
   if(std::strcmp(kind,"reserved")==0)changed[6]=1;
   if(std::strcmp(kind,"magic")==0)changed[0]^=1;
   if(std::strcmp(kind,"header-sid")==0)changed[20]='b';
   if(std::strcmp(kind,"bad-total")==0)Put(changed,16,499,4);
   if(std::strcmp(kind,"inactive")==0||std::strcmp(kind,"noncanonical")==0){changed[61]=std::strcmp(kind,"inactive")==0?0:2;PayloadCrc(changed);}
   if(std::strcmp(kind,"duplicate")==0){auto m=Model(mode);m.session.remote.items[1]=m.session.remote.items[0];m.session.remote.items[1].ordinal=1;changed=NativeDescriptorEncode(m);}
   if(std::strcmp(kind,"bad-ordinal")==0){auto m=Model(mode);m.session.remote.items[1].ordinal=99;changed=NativeDescriptorEncode(m);}
   HeaderCrc(changed);label=kind;Setup(bak?bytes:changed,mode,bak);files[primary]=changed;Eval(ESP_ERR_INVALID_STATE);
  }
  for(bool bak:{false,true}){auto m=Model(mode);m.session.remote.session_id="abcdefab-abcd-abcd-abcd-abcdefabcdee";auto collision=NativeDescriptorEncode(m);
   label="full-sid-prefix-collision";Setup(bak?bytes:collision,mode,bak);files[primary]=collision;Eval(ESP_ERR_INVALID_STATE);}
  for(const auto& f:{"stat-error","directory","oversize","open-error","open-oom","fstat-error","opened-drift","read-error","tail-error","early-zero","extra-byte","fd-drift","named-drift","disappear-named","close-error","deadline-read","cancel-read","always-eintr","partial","read-eintr","mutate-request","mutate-budget","reentry"}){
   label=f;Setup(bytes,mode);fault=f;
   esp_err_t expected=ESP_FAIL;
   if(fault=="directory"||fault=="oversize")expected=ESP_ERR_INVALID_SIZE;
   if(fault=="open-oom")expected=ESP_ERR_NO_MEM;
   if(fault=="deadline-read"||fault=="always-eintr")expected=ESP_ERR_TIMEOUT;
   if(fault=="cancel-read")expected=ESP_ERR_INVALID_STATE;
   if(fault=="partial"||fault=="read-eintr"||fault=="mutate-request"||fault=="mutate-budget"||fault=="reentry")expected=ESP_OK;
   Eval(expected);
  }
  for(const auto& f:{"stat-error","read-error","close-error","oversize"}){label=std::string("backup-primary-")+f;Setup(bytes,mode,true);fault=f;Eval(fault=="oversize"?ESP_ERR_INVALID_SIZE:ESP_FAIL);}
  label="caller-hash";Setup(bytes,mode);dr.pin.expected_sha256[0]^=1;Eval(ESP_ERR_INVALID_CRC);
  label="caller-size";Setup(bytes,mode);++dr.pin.expected_bytes;Eval(ESP_ERR_INVALID_CRC);
  for(unsigned n=1;n<=2;++n){label="every-allocation";Setup(bytes,mode);fail_allocation=n;Eval(ESP_ERR_NO_MEM);}
  label="hash-fault";Setup(bytes,mode);fail_hash=1;Eval(ESP_FAIL);
  for(auto f:{"deadline-sha","cancel-sha","reentry-sha"}){label=f;Setup(bytes,mode);fault=f;Eval(fault=="deadline-sha"?ESP_ERR_TIMEOUT:(fault=="cancel-sha"?ESP_ERR_INVALID_STATE:ESP_OK));}
  for(const auto& f:{"owner","mount","recovery","preservation","generation","temp-lease","pack-lease","deadline","cancel"}){
   label=f;Setup(bytes,mode);if(label=="owner")owner=false;if(label=="mount")mounted=false;if(label=="recovery")recovery=false;if(label=="preservation")preservation=true;if(label=="generation")generation=99;if(label=="temp-lease")temp_lease=true;if(label=="pack-lease")pack_lease=true;if(label=="deadline")now=1000;if(label=="cancel")cancelled=true;Eval(label=="deadline"?ESP_ERR_TIMEOUT:ESP_ERR_INVALID_STATE);
  }
  // Every truncated native file/payload is independently refused; source path
  // still preserves old output. Includes cuts inside all scalar/text/counts.
  for(size_t n=0;n<bytes.size();++n){label="every-truncation";Setup(bytes,mode);files[primary].resize(n);dr.pin.expected_bytes=std::max<size_t>(61,n);dr.pin.expected_sha256=Digest(files[primary]);
   Eval(n<61?ESP_ERR_INVALID_SIZE:(n<bytes.size()?ESP_ERR_INVALID_SIZE:ESP_OK));}
 }
 descriptor.reset();word_output.reset();note_output.reset();
 std::printf("Recovery descriptor source: %u cases, %u checks, %u failures; frozen native producer/SDK CRC, VFS ports; NOT HIL\n",descriptor_cases,checks,failures);return failures?1:0;
}
