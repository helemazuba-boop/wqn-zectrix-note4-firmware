#define main UnusedSourceMain
#include "@@SOURCE_PORTS@@"
#undef main
#include "runtime/recovery_eligibility_source.h"
#include "word_local_session.h"
namespace wqn {Bytes NativeEligibilityEncode(const LocalWordEligibility&);}
RecoveryEligibilitySourceRequest er;
BoundedWordEligibilityOwner eligibility;
unsigned eligibility_cases=0;
constexpr char round_sid[]="abcdefab-abcd-abcd-abcd-abcdefabcdef";
void E(bool good,const char* why){++checks;if(!good){++failures;std::printf("FAIL eligibility-source: [%s] %s\n",label.c_str(),why);}}
std::string EligibilityPath(std::string id,bool bak=false){id.erase(std::remove(id.begin(),id.end(),'-'),id.end());return "/storage/we"+id.substr(0,24)+(bak?".bak":".v1");}
LocalWordEligibility Eligibility(unsigned items=3,unsigned pins=1,bool scope=false){
 LocalWordEligibility e;e.round_id=round_sid;e.scope_deck_id=scope?"12345678-1234-1234-1234-000000000000":"";
 e.actor_binding=std::string(64,'a');e.item_ids_sha256=std::string(64,'b');e.deck_scope_generation=7;e.progress_revision=123;
 for(unsigned i=0;i<items;++i)e.mastered_bitmap+=(i%3==0?'1':'0');
 for(unsigned i=0;i<pins;++i){StoredWordPackSnapshot pin;std::snprintf(pin.deck_id,37,"12345678-1234-1234-1234-%012x",i);std::memset(pin.sha256,'a'+i%6,64);pin.pack_revision=i+1;pin.content_revision=i;e.snapshot.push_back(pin);}
 return e;
}
LocalWordEligibility LegacyEligibility(const BoundedWordEligibility& b){
 LocalWordEligibility e;e.round_id=storage_codec::View(b.round_id);e.scope_deck_id=storage_codec::View(b.scope_deck_id);
 e.actor_binding=storage_codec::View(b.actor_binding);e.item_ids_sha256=storage_codec::View(b.item_ids_sha256);
 e.mastered_bitmap=storage_codec::View(b.mastered_bitmap);e.deck_scope_generation=b.deck_scope_generation;e.progress_revision=b.progress_revision;
 e.snapshot.assign(b.snapshot.begin(),b.snapshot.end());return e;
}
esp_err_t EligibilityCall(){return ReadRecoveryWordEligibilityOnOwner(er,budget,&eligibility,&proof);}
bool EligibilityCancel(void*){
 if(!mutated){mutated=true;
  if(fault=="mutate-request"){er.round_id.fill('z');er.expected_sha256.fill(0);er.expected_bytes=0;er.backup=!er.backup;}
  if(fault=="mutate-budget")budget.deadline_us=1;
  if(fault=="reentry"){
   const auto old=proof;auto* ptr=eligibility.get();
   E(EligibilityCall()==ESP_ERR_INVALID_STATE,"eligibility recursive call rejected");
   E(eligibility.get()==ptr&&std::memcmp(&old,&proof,sizeof(old))==0,"recursive owner/proof preserved");
   Reenter();
  }
 }
 return cancelled;
}
void EligibilitySetup(const Bytes& bytes,bool bak=false){
 word=true;Reset(0,Good(0),false);files.clear();primary=EligibilityPath(round_sid);backup=EligibilityPath(round_sid,true);
 files[primary]=files[backup]=bytes;er={};std::strcpy(er.round_id.data(),round_sid);er.backup=bak;er.expected_bytes=bytes.size();er.expected_sha256=Digest(bytes);
 eligibility.reset(static_cast<BoundedWordEligibility*>(std::malloc(sizeof(BoundedWordEligibility))));
 const auto sentinel=NativeEligibilityEncode(Eligibility());
 if(DecodeBoundedWordEligibilityBytes(sentinel.data(),sentinel.size(),eligibility.get())!=ESP_OK)std::abort();
 eligibility->deck_scope_generation=998;proof={};proof.source_bytes_decoded=true;budget={1000,EligibilityCancel,nullptr};
}
void EligibilityEval(esp_err_t expected,bool backup_expected=false){
 ++eligibility_cases;const auto originals=files;auto* old=eligibility.get();const auto* p=reinterpret_cast<const uint8_t*>(old);const Bytes previous(p,p+sizeof(*old));
 standard_allocations=0;measuring=true;const auto error=EligibilityCall();measuring=false;
 if(error!=expected)std::printf("DETAIL eligibility-source [%s] got=%d expected=%d primary-decode=%d\n",label.c_str(),error,expected,proof.primary.decode_error);
 E(error==expected&&proof.error==error,"exact native source error");E(proof.source_bytes_decoded==(error==ESP_OK),"decoded only on complete success");
 E(files==originals&&handles.empty(),"all originals preserved and descriptors closed");E(standard_allocations==0,"zero standard C++ allocations");
 E((backup_opens>0)==backup_expected,"independent primary backup precedence");
 if(error==ESP_OK){E(NativeEligibilityEncode(LegacyEligibility(*eligibility))==originals.at(proof.backup?backup:primary),"all fields re-encode to independent frozen native bytes");}
 else E(old==eligibility.get()&&std::memcmp(old,previous.data(),previous.size())==0,"old full owner unchanged on failure");
}
void EligibilityPut(Bytes& b,size_t at,uint64_t value,size_t n){for(size_t i=0;i<n;++i)b[at+i]=value>>(8*i);}
uint16_t Length(const Bytes& b,size_t at){return b.at(at)|(unsigned(b.at(at+1))<<8);}
size_t FieldOffset(const Bytes& b,unsigned field){size_t at=28;for(unsigned i=0;i<field;++i)at+=2+Length(b,at);return at;}
void EligibilityCrc(Bytes& b){EligibilityPut(b,8,b.size()-16,4);EligibilityPut(b,12,esp_rom_crc32_le(UINT32_MAX,b.data()+16,b.size()-16)^UINT32_MAX,4);}
Bytes Malformed(const Bytes& good,const std::string& kind){
 auto b=good;const size_t bitmap=FieldOffset(b,4),pins=bitmap+2+Length(b,bitmap),first=pins+2;
 if(kind=="future")b[4]=2;
 if(kind=="reserved")b[6]=1;
 if(kind=="magic")b[0]^=1;
 if(kind=="bad-bitmap")b[bitmap+2]='2';
 if(kind=="empty-bitmap"){const auto n=Length(b,bitmap);b.erase(b.begin()+bitmap+2,b.begin()+bitmap+2+n);EligibilityPut(b,bitmap,0,2);}
 if(kind=="empty-round"){const auto n=Length(b,28);b.erase(b.begin()+30,b.begin()+30+n);EligibilityPut(b,28,0,2);}
 if(kind=="embedded-nul-round")b[30]=0;
 if(kind=="actor-upper")b[FieldOffset(b,2)+2]='A';
 if(kind=="digest-nul")b[FieldOffset(b,3)+2]=0;
 if(kind=="zero-pins")EligibilityPut(b,pins,0,2);
 if(kind=="over-pins")EligibilityPut(b,pins,33,2);
 if(kind=="pin-nul")b[first+2]=0;
 if(kind=="pin-sha-upper")b[first+2+36+2]='A';
 if(kind=="zero-pack-revision")EligibilityPut(b,first+2+36+2+64+8,0,8);
 if(kind=="unsafe-progress")EligibilityPut(b,20,UINT64_MAX,8);
 if(kind=="trailing")b.push_back(0);
 if(kind=="oversized-text")EligibilityPut(b,bitmap,10001,2);
 EligibilityCrc(b);return b;
}
int main(int argc,char**){
 const bool quick=argc>1;
 for(unsigned count:{1U,96U,10000U})for(unsigned pins:{1U,32U})for(bool scope:{false,true}){
  label="rich-native";auto e=Eligibility(count,pins,scope);e.deck_scope_generation=count==1?0:UINT32_MAX;e.progress_revision=count==1?0:protocol::v3::kMaxSafeJsonInteger;
  const auto bytes=NativeEligibilityEncode(e);E(!bytes.empty()&&bytes.size()<=20U*1024U,"actual native producer within fixed cap");EligibilitySetup(bytes);EligibilityEval(ESP_OK);
 }
 const auto good=NativeEligibilityEncode(Eligibility());
 label="valid-primary-holds-backup";EligibilitySetup(good,true);EligibilityEval(ESP_ERR_INVALID_STATE);
 label="missing-primary";EligibilitySetup(good,true);files.erase(primary);EligibilityEval(ESP_OK,true);
 label="crc-primary";EligibilitySetup(good,true);files[primary].back()^=1;EligibilityEval(ESP_OK,true);
 label="short-primary";EligibilitySetup(good,true);files[primary].resize(5);EligibilityEval(ESP_OK,true);
 label="both-absent";EligibilitySetup(good,true);files.clear();EligibilityEval(ESP_ERR_NOT_FOUND);
 label="backup-unsupported";EligibilitySetup(good,true);files.erase(primary);files[backup]=Malformed(good,"future");EligibilityEval(ESP_ERR_INVALID_STATE,true);
 for(unsigned n=1;n<=4;++n){label="backup-every-allocation";EligibilitySetup(good,true);files[primary].back()^=1;fail_allocation=n;EligibilityEval(ESP_ERR_NO_MEM,n>=3);E(allocations==n,"each requested primary/backup allocation fault reached");}
 // starts/update/finish are three separate SHA failure points per file.
 for(unsigned n=1;n<=6;++n){label="backup-every-hash";EligibilitySetup(good,true);files[primary].back()^=1;fail_hash=n;EligibilityEval(ESP_FAIL,n>3);E(hash_calls==n,"each requested primary/backup SHA fault reached");}
 for(bool bak:{false,true})for(const auto& kind:{"future","reserved","magic","bad-bitmap","empty-bitmap","empty-round","embedded-nul-round","actor-upper","digest-nul","zero-pins","over-pins","pin-nul","pin-sha-upper","zero-pack-revision","unsafe-progress","trailing","oversized-text"}){
  label=kind;const auto changed=Malformed(good,kind);EligibilitySetup(bak?good:changed,bak);files[primary]=changed;EligibilityEval(ESP_ERR_INVALID_STATE);
 }
 for(bool bak:{false,true}){
  label="full-round-token-collision";auto e=Eligibility();e.round_id="abcdefab-abcd-abcd-abcd-abcdefabcdee";const auto collision=NativeEligibilityEncode(e);
  EligibilitySetup(bak?good:collision,bak);files[primary]=collision;EligibilityEval(ESP_ERR_INVALID_STATE);
 }
 label="pin-logical-alias";auto alias=Eligibility(3,2);std::strcpy(alias.snapshot[0].deck_id,"abcdefab-abcd-abcd-abcd-abcdefabcdef");std::strcpy(alias.snapshot[1].deck_id,"ABCDEFAB-ABCD-ABCD-ABCD-ABCDEFABCDEF");
 const auto duplicated=NativeEligibilityEncode(alias);E(!duplicated.empty(),"native producer allows exact-byte distinct UUID alias pins");EligibilitySetup(duplicated);EligibilityEval(ESP_ERR_INVALID_STATE);
 for(const auto& f:{"stat-error","directory","oversize","open-error","open-oom","disappear-open","fstat-error","opened-drift","read-error","tail-error","early-zero","extra-byte","fd-drift","named-drift","disappear-named","close-error","deadline-read","cancel-read","always-eintr","partial","read-eintr","mutate-request","mutate-budget","reentry"}){
  label=f;EligibilitySetup(good);fault=f;esp_err_t expected=ESP_FAIL;
  if(fault=="directory"||fault=="oversize")expected=ESP_ERR_INVALID_SIZE;
  if(fault=="open-oom")expected=ESP_ERR_NO_MEM;
  if(fault=="deadline-read"||fault=="always-eintr")expected=ESP_ERR_TIMEOUT;
  if(fault=="cancel-read")expected=ESP_ERR_INVALID_STATE;
  if(fault=="partial"||fault=="read-eintr"||fault=="mutate-request"||fault=="mutate-budget"||fault=="reentry")expected=ESP_OK;
  EligibilityEval(expected);
 }
 for(const auto& f:{"stat-error","read-error","close-error","oversize","open-oom"}){label=f;EligibilitySetup(good,true);fault=f;EligibilityEval(fault=="oversize"?ESP_ERR_INVALID_SIZE:(fault=="open-oom"?ESP_ERR_NO_MEM:ESP_FAIL));}
 for(const auto& f:{"deadline-sha","cancel-sha","reentry-sha"}){label=f;EligibilitySetup(good);fault=f;EligibilityEval(fault=="deadline-sha"?ESP_ERR_TIMEOUT:(fault=="cancel-sha"?ESP_ERR_INVALID_STATE:ESP_OK));}
 label="caller-hash";EligibilitySetup(good);er.expected_sha256[0]^=1;EligibilityEval(ESP_ERR_INVALID_CRC);
 label="caller-size";EligibilitySetup(good);++er.expected_bytes;EligibilityEval(ESP_ERR_INVALID_CRC);
 label="hash-fault";EligibilitySetup(good);fail_hash=1;EligibilityEval(ESP_FAIL);
 for(unsigned n=1;n<=2;++n){label="every-allocation";EligibilitySetup(good);fail_allocation=n;EligibilityEval(ESP_ERR_NO_MEM);}
 for(const auto& f:{"owner","mount","recovery","preservation","generation","temp-lease","pack-lease","deadline","cancel"}){
  label=f;EligibilitySetup(good);if(label=="owner")owner=false;if(label=="mount")mounted=false;if(label=="recovery")recovery=false;if(label=="preservation")preservation=true;if(label=="generation")generation=99;if(label=="temp-lease")temp_lease=true;if(label=="pack-lease")pack_lease=true;if(label=="deadline")now=1000;if(label=="cancel")cancelled=true;EligibilityEval(label=="deadline"?ESP_ERR_TIMEOUT:ESP_ERR_INVALID_STATE);
 }
 label="latest-cache-is-not-round";EligibilitySetup(good);files.clear();files["/storage/welig.v1"]=good;EligibilityEval(ESP_ERR_NOT_FOUND);
 for(const auto& id:{"","../../bad","abcdefab-abcd-abcd-abcd-abcdefabcdefx"}){label="invalid-round-request";EligibilitySetup(good);er.round_id.fill(0);std::memcpy(er.round_id.data(),id,std::min<size_t>(std::strlen(id),37));EligibilityEval(ESP_ERR_INVALID_ARG);E(opens==0,"invalid round cannot open a path");}
 label="original-case-token";auto upper=Eligibility();upper.round_id="ABCDEFAB-ABCD-ABCD-ABCD-ABCDEFABCDEF";const auto upper_bytes=NativeEligibilityEncode(upper);EligibilitySetup(upper_bytes);std::strcpy(er.round_id.data(),upper.round_id.c_str());primary=EligibilityPath(upper.round_id);backup=EligibilityPath(upper.round_id,true);files.clear();files[primary]=upper_bytes;EligibilityEval(ESP_OK);
 if(!quick)for(size_t n=0;n<good.size();++n){label="every-truncation";EligibilitySetup(good);files[primary].resize(n);er.expected_bytes=std::max<size_t>(16,n);er.expected_sha256=Digest(files[primary]);EligibilityEval(ESP_ERR_INVALID_SIZE);}
 if(!quick)for(size_t n=16;n<good.size();++n){label="CRC-valid-payload-cut";auto cut=good;cut.resize(n);EligibilityCrc(cut);EligibilitySetup(cut);EligibilityEval(ESP_ERR_INVALID_STATE);}
 eligibility.reset();word_output.reset();note_output.reset();
 std::printf("Recovery eligibility source: %u cases, %u checks, %u failures; frozen WQEL producer/SDK CRC, explicit VFS ports; NOT HIL\n",eligibility_cases,checks,failures);return failures?1:0;
}
