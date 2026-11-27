#define WQN_RECOVERY_NATIVE_STATE_HELPERS_ONLY
#include "@@NATIVE_FIXTURE@@"
#include <dirent.h>
#include "cJSON.h"
constexpr char content_item[]="abcdefab-abcd-abcd-abcd-abcdefabcdef";
constexpr char old_item[]="bcdefabc-bcde-bcde-bcde-bcdefabcdefa";
constexpr char missing_item[]="cccccccc-cccc-cccc-cccc-cccccccccccc";
constexpr char deck_one[]="33333333-3333-3333-3333-333333333333";
constexpr char deck_two[]="55555555-5555-5555-5555-555555555555";
struct PackFixture {std::string scope=deck_one,stem="target";std::vector<std::string> items{content_item};std::string raw;};
std::vector<PackFixture> pack_fixtures;
std::vector<std::string> directory_names;
std::map<std::string,unsigned> content_opens;
size_t directory_at=0;
bool directory_active=false,content_changed=false;
unsigned json_calls=0,fail_json=0,content_cases=0,successful_content_opens=0;
std::string content_stage;
void C(bool okay,const char* what){++checks;if(!okay){++failures;std::printf("FAIL content-state: [%s] %s\n",label.c_str(),what);}}
std::string Hex(const std::array<uint8_t,32>& bytes){std::string result;constexpr char chars[]="0123456789abcdef";for(auto b:bytes){result+=chars[b>>4];result+=chars[b&15];}return result;}
Bytes ByteString(const std::string& s){return {s.begin(),s.end()};}
std::string Payload(const PackFixture& pack){
 std::string s=word?"WQN_WORD_PACK_V2\n{\"deck_id\":\"":"{\"notebook_id\":\"";
 s+=pack.scope+(word?"\",\"revision\":7,\"schema_version\":2,\"format\":\"jsonl\",\"compression\":\"none\",\"lexicon_type\":\"english_word\",\"entry_count\":":"\",\"content_revision\":7,\"v\":1,\"count\":")+std::to_string(pack.items.size())+"}\n";
 for(size_t i=0;i<pack.items.size();++i){
  s+=(word?"{\"id\":\"":"{\"note_id\":\"")+pack.items[i]+(word?"\",\"deck_id\":\"":"\",\"notebook_id\":\"")+pack.scope;
  s+=(word?"\",\"word\":\"apple\",\"normalized_word\":\"apple\"":"\",\"title\":\"title\",\"content\":\"body\"");
  s+=",\"revision\":1,\"sort_index\":"+std::to_string(i)+"}\n";
 }
 return s;
}
std::string PackPath(const PackFixture& pack){return std::string(word?"/storage/wp_":"/storage/np_")+pack.stem+"_"+Hex(Digest(ByteString(pack.raw))).substr(0,12)+(word?".wqwp":".wqnp");}
void PublishSession(Bytes raw){files[primary]=files[backup]=raw;nr.session.expected_bytes=raw.size();nr.session.expected_sha256=Digest(raw);}
void Journal(Bytes raw){files[word?"/storage/wout.v1":"/storage/nout.v1"]=files[word?"/storage/wout.bak":"/storage/nout.bak"]=raw;nr.journal.expected_bytes=raw.size();nr.journal.expected_sha256=Digest(raw);}
Bytes ContentFact(uint64_t seq,const char* id=content_item,bool other=false,const char* request_id="content-request-0001"){
 if(word){DurableWordObservation o;o.request_id=request_id;o.session_id=other?deck_two:sid;o.item_id=id;o.occurred_at="2026-11-14T01:02:03Z";o.sequence=seq;o.next_position=1;o.next_phase=WordPresentationPhase::kBack;o.mode=static_cast<protocol::word_study_v1::Mode>(nr.session.mode);return NativeWordRecord(o,1,0);}
 DurableNoteObservation o;o.request_id=request_id;o.session_id=other?deck_two:sid;o.item_id=id;o.occurred_at="2026-11-14T01:02:03Z";o.sequence=seq;o.next_sequence=seq+1;o.next_position=1;o.mode=static_cast<protocol::note_study_v1::Mode>(nr.session.mode);o.action=protocol::note_study_v1::ObservationAction::kOpened;return NativeNoteRecord(o,1,0);
}
Bytes Marker(unsigned kind,const char* request_id="content-request-0001"){
 if(word){DurableWordObservation o;o.request_id=request_id;return NativeWordRecord(o,kind,5);}
 DurableNoteObservation o;o.request_id=request_id;return NativeNoteRecord(o,kind,5);
}
void Append(Bytes* a,const Bytes& b){a->insert(a->end(),b.begin(),b.end());}
void Configure(const std::vector<std::string>& candidate_ids={content_item},uint64_t next_sequence=0){
 // All fixture production calls below are outside the measured reader. Encode
 // real native session bytes and place the actual payload digests in its pins.
 if(word){PersistedWordSession s;if(DecodeRetainedWordSessionBytes(files[primary].data(),files[primary].size(),&s)!=ESP_OK)std::abort();
  s.remote.items.clear();s.remote.snapshot.clear();s.remote.deck_ids.clear();s.remote.next_sequence=next_sequence;s.position=0;
  for(auto& p:pack_fixtures){if(p.raw.empty())p.raw=Payload(p);files[PackPath(p)]=ByteString(p.raw);
   StoredWordDeckId deck;std::strcpy(deck.value,p.scope.c_str());s.remote.deck_ids.push_back(deck);
   StoredWordPackSnapshot pin;std::strcpy(pin.deck_id,p.scope.c_str());pin.content_revision=7;pin.pack_revision=1;std::strcpy(pin.sha256,Hex(Digest(ByteString(p.raw))).c_str());s.remote.snapshot.push_back(pin);}
  for(size_t i=0;i<candidate_ids.size();++i){StoredWordSessionItem item;std::strcpy(item.item_id,candidate_ids[i].c_str());std::strcpy(item.deck_id,pack_fixtures[0].scope.c_str());item.ordinal=i;s.remote.items.push_back(item);}
  PublishSession(EncodeWordForTest(s));
 }else{PersistedNoteSession s;if(DecodeRetainedNoteSessionBytes(files[primary].data(),files[primary].size(),&s)!=ESP_OK)std::abort();
  s.remote.items.clear();s.remote.snapshot.clear();s.remote.next_sequence=next_sequence;s.position=0;
  for(auto& p:pack_fixtures){if(p.raw.empty())p.raw=Payload(p);files[PackPath(p)]=ByteString(p.raw);
   s.remote.notebook_id=p.scope;StoredNotePackSnapshot pin;std::strcpy(pin.notebook_id,p.scope.c_str());pin.content_revision=7;pin.pack_revision=1;std::strcpy(pin.sha256,Hex(Digest(ByteString(p.raw))).c_str());s.remote.snapshot.push_back(pin);}
  for(size_t i=0;i<candidate_ids.size();++i){StoredNoteSessionItem item;std::strcpy(item.item_id,candidate_ids[i].c_str());std::strcpy(item.notebook_id,pack_fixtures[0].scope.c_str());item.ordinal=i;s.remote.items.push_back(item);}
  PublishSession(EncodeNoteForTest(s));
 }
}
void ContentInit(unsigned mode=0){
 Init(mode);pack_fixtures={PackFixture{}};content_opens.clear();directory_names.clear();directory_at=0;directory_active=false;content_stage.clear();content_changed=false;json_calls=fail_json=0;successful_content_opens=0;
 Configure();Journal(ContentFact(0));
}
void* JsonAllocate(size_t bytes){return ++json_calls==fail_json?nullptr:std::malloc(bytes);}
void ContentOpened(const char* path){++successful_content_opens;if(std::strncmp(path,"/storage/wp_",12)==0||std::strncmp(path,"/storage/np_",12)==0)++content_opens[path];}
void ContentReadFault(const std::string& path,size_t,uint8_t* bytes,size_t size){
 if(content_stage=="drift-in-parse"&&content_opens[path]==2&&!content_changed){
  for(size_t i=0;i+5<=size;++i)if(std::memcmp(bytes+i,word?"apple":"\"body",5)==0){bytes[i+(word?0:1)]='z';content_changed=true;break;}
 }
}
DIR* DirectoryToken(){return reinterpret_cast<DIR*>(uintptr_t(0x1234));}
extern "C" DIR* __wrap_opendir(const char* path){
 PortAllocations port;C(std::strcmp(path,"/storage")==0,"fixed content directory");C(!directory_active,"only one directory at a time");
 if(content_stage=="directory-error"){errno=EIO;return nullptr;}
 directory_names.clear();directory_at=0;
 for(const auto& p:files)if(p.first.rfind("/storage/",0)==0)directory_names.push_back(p.first.substr(9));
 if(content_stage=="reverse")std::reverse(directory_names.begin(),directory_names.end());
 directory_active=true;return DirectoryToken();
}
extern "C" struct dirent* __wrap_readdir(DIR* directory){
 C(directory_active&&directory==DirectoryToken(),"owned directory enumeration");
 if(directory_at==directory_names.size()){errno=0;return nullptr;}
 static struct dirent row;row={};std::strncpy(row.d_name,directory_names[directory_at++].c_str(),sizeof(row.d_name)-1);return &row;
}
extern "C" int __wrap_closedir(DIR* directory){C(directory_active&&directory==DirectoryToken(),"directory closes once");directory_active=false;return 0;}
Bytes Snapshot(){auto bytes=StateBytes();if(no){const auto* p=reinterpret_cast<const uint8_t*>(&no->content_binding);bytes.insert(bytes.end(),p,p+sizeof(no->content_binding));}return bytes;}
esp_err_t ContentRun(esp_err_t expected,size_t expected_candidates=1,size_t expected_matching=1,size_t expected_other=0){
 ++content_cases;std::printf("CASE content %s/%s\n",word?"word":"note",label.c_str());
 const auto before=files;const auto previous=Snapshot();auto* owner_before=no.get();
 measuring=true;const auto error=ReadRecoveryContentStateOnOwner(nr,budget,&no,&np);measuring=false;
 if(error!=expected)std::printf("DETAIL content-state: got=%d expected=%d packs=%zu matches=%zu\n",error,expected,no?no->content_binding.pack_count:0,no?no->content_binding.matching:0);
 C(error==expected&&np.error==error,"exact joint content result");
 C(files==before&&handles.empty()&&successful_content_opens==closes&&!directory_active,"originals preserved and all descriptors closed");
 C(standard_allocations==0,"zero ordinary C++ allocation in full chain");
 if(expected==ESP_OK&&error==ESP_OK){
  C(np.native_state_complete&&np.content_source_complete&&np.contexts_rechecked,"all three joint completion flags");
  C(no&&no->content_binding.content_complete&&no->material_policy.observation_policy_complete&&
    (nr.damaged?no->damaged_selection&&!no->replay.native_replay_complete&&!no->journal_source.source_bytes_decoded:
        !no->damaged_selection&&no->replay.native_replay_complete),"only a complete journal grants native replay proof");
  if(no){const auto& p=no->content_binding;
   C(p.pack_count==pack_fixtures.size()&&p.candidates==expected_candidates&&p.matching==expected_matching&&p.other_sessions==expected_other,"complete source membership counts");
   C(p.source_observations==no->journal.source_observation_count(),"ALL original history counted");
   C(p.source_observations==expected_matching+expected_other,"exact original matching/other history");
   for(size_t i=0;i<p.pack_count;++i)C(p.packs[i].source.payload_complete&&p.packs[i].source.full_sha_verified&&p.packs[i].session_pack_revision==1&&p.packs[i].entry_count==pack_fixtures[i].items.size(),"real complete pack proof and un-attested original revision claim");
  }
  C(context_calls==2&&(word?word_calls==2:word_calls==0),"NVS rechecked after content work");
 }else{
  C(!np.native_state_complete&&!np.content_source_complete&&!np.contexts_rechecked&&np.fingerprint==std::array<uint8_t,32>{},"failure publishes no complete identity");
  C(no.get()==owner_before&&Snapshot()==previous,"failure retains previous entire native/content owner");
 }
 return error;
}
void DamagedContentCases(){
 const auto run=[](bool invalid_item){
    label=invalid_item?"damaged fact fails actual pack/snapshot membership":"damaged fact binds real session and pack without replay";
    ContentInit();
    const auto record=ContentFact(0,invalid_item?missing_item:content_item);
    auto damaged=record;
    damaged.back()^=1;
    Append(&damaged,record);
    Journal(damaged);
    RecoveryDamagedJournalSelection selection;
    selection.count=1;
    auto& pin=selection.pins[0];
    pin.offset=record.size();
    std::strcpy(pin.request_id.data(),"content-request-0001");
    pin.sha256=Digest(record);
    nr.damaged=&selection;
    std::memcpy(nr.damaged_session_id.data(),sid,36);
    const auto status=ContentRun(invalid_item?ESP_ERR_INVALID_STATE:ESP_OK);
    if(!invalid_item&&status==ESP_OK){
        C((word?no->word->remote.next_sequence:no->note->remote.next_sequence)==0,
          "selected damage evidence never advances the retained session");
        RecoverySourceRecheckProof normal;
        C(RecheckRecoverySourcesOnOwner(*no,np,budget,&normal)==ESP_ERR_INVALID_STATE,
          "normal journal source recheck cannot inherit selected evidence authority");
    }
    nr.damaged=nullptr;
 };
 run(false);
 run(true);
}
RecoveryContentBindingProof* direct_proof=nullptr;
RecoverySessionSourceBudget direct_budget;
std::string direct_stage;
bool direct_called=false,direct_reentered=false;
esp_err_t DirectCall(){return word?BindRecoveryWordContentOnOwner(*word_output,no->journal,direct_budget,direct_proof):BindRecoveryNoteContentOnOwner(*note_output,no->journal,direct_budget,direct_proof);}
bool DirectCancel(void*){
 if(!direct_called){direct_called=true;if(direct_stage=="mutate-budget")direct_budget.deadline_us=1;}
 if(direct_stage=="reentry"&&!direct_reentered){direct_reentered=true;
  const auto old_error=direct_proof->error;const bool complete=direct_proof->content_complete;const auto packs=direct_proof->pack_count,refs=direct_proof->source_observations;
  C(DirectCall()==ESP_ERR_INVALID_STATE,"direct binding recursive call refused");
  C(direct_proof->error==old_error&&direct_proof->content_complete==complete&&direct_proof->pack_count==packs&&direct_proof->source_observations==refs,"direct recursive call preserves active proof");
 }
 return false;
}
void DirectCases(){
 for(const auto* which:{"valid","mutate-budget","reentry"}){
  label=std::string("direct-binding-")+which;ContentInit();ContentRun(ESP_OK);
  RecoverySessionSourceProof source_proof;const RecoverySessionSourceBudget read_budget{1000,nullptr,nullptr};
  const auto read=word?ReadRecoveryWordSessionOnOwner(nr.session,read_budget,&word_output,&source_proof):ReadRecoveryNoteSessionOnOwner(nr.session,read_budget,&note_output,&source_proof);
  C(read==ESP_OK&&source_proof.source_bytes_decoded,"direct binder uses exact original canonical source");
  if(read!=ESP_OK)continue;
  std::unique_ptr<RecoveryContentBindingProof> p(new RecoveryContentBindingProof);direct_proof=p.get();direct_budget={1000,DirectCancel,nullptr};direct_stage=which;direct_called=direct_reentered=false;
  const auto before=files;standard_allocations=0;++content_cases;measuring=true;const auto error=DirectCall();measuring=false;
  C(error==ESP_OK&&p->content_complete&&p->pack_count==1&&p->candidates==1&&p->matching==1,"direct binding budget and guard complete");
  C(files==before&&handles.empty()&&!directory_active&&standard_allocations==0,"direct binding preserves material and avoids standard allocation");
  if(direct_stage=="reentry")C(direct_reentered,"direct recursive callback exercised");
  direct_proof=nullptr;
 }
}
void CapacityBackupCase(){
 label="over-capacity-primary-cannot-authorize-backup";ContentInit();Bytes rows;
 const unsigned limit=word?kWordObservationOutboxCapacity:kNoteObservationOutboxCapacity;
 for(unsigned i=0;i<=limit;++i){const auto request_id="over-capacity-request-"+std::to_string(i);Append(&rows,ContentFact(i,content_item,false,request_id.c_str()));}
 files[word?"/storage/wout.v1":"/storage/nout.v1"]=rows;nr.journal.role=RecoveryJournalCopyRole::kBackup;
 ContentRun(ESP_ERR_INVALID_STATE);
}
void ContentMatrix(bool quick){
 CapacityBackupCase();
 for(unsigned mode=0;mode<(word?7:2);++mode){label="valid-mode-"+std::to_string(mode);ContentInit(mode);ContentRun(ESP_OK);}
 label="stable-identity";ContentInit();ContentRun(ESP_OK);const auto stable=np.fingerprint;ContentInit();ContentRun(ESP_OK);C(stable==np.fingerprint,"same source/context/content yields same fingerprint");
 label="selected-alias-in-identity";ContentInit();const auto path=PackPath(pack_fixtures[0]);
 const auto alias=std::string(word?"/storage/wp_a_":"/storage/np_a_")+Hex(Digest(files[path])).substr(0,12)+(word?".wqwp":".wqnp");
 files[alias]=files[path];files.erase(path);ContentRun(ESP_OK);
 C(stable!=np.fingerprint,"actual selected content name participates in fingerprint");
 label="selected-alias-enumeration-order";ContentInit();files[alias]=files[path];ContentRun(ESP_OK);
 const auto aliased=np.fingerprint;ContentInit();files[alias]=files[path];content_stage="reverse";ContentRun(ESP_OK);
 C(aliased==np.fingerprint,"directory enumeration order does not change selected identity");
 label="missing-pack";ContentInit();files.erase(PackPath(pack_fixtures[0]));ContentRun(ESP_ERR_NOT_FOUND);
 label="source-candidate-missing";ContentInit();Configure({content_item,missing_item});ContentRun(ESP_ERR_INVALID_STATE);
 label="case-alias";ContentInit();pack_fixtures[0].raw.clear();pack_fixtures[0].items={"ABCDEFAB-ABCD-ABCD-ABCD-ABCDEFABCDEF"};Configure();ContentRun(ESP_ERR_INVALID_STATE);
 for(unsigned kind=1;kind<=3;++kind){
  label="covered-old-missing-member-"+std::to_string(kind);ContentInit();Configure({content_item},2);auto rows=ContentFact(0,old_item);if(kind>1)Append(&rows,Marker(kind));Journal(rows);ContentRun(ESP_ERR_INVALID_STATE);
  label="covered-old-valid-member-"+std::to_string(kind);ContentInit();pack_fixtures[0].items.push_back(old_item);pack_fixtures[0].raw.clear();Configure({content_item},2);rows=ContentFact(0,old_item);if(kind>1)Append(&rows,Marker(kind));Journal(rows);ContentRun(ESP_OK);
 }
 label="original-duplicate-history";ContentInit();Configure({content_item},2);auto rows=ContentFact(0);Append(&rows,Marker(2));Append(&rows,ContentFact(0));Append(&rows,Marker(2));Journal(rows);ContentRun(ESP_OK,1,2);if(no)C(no->journal.summary().acknowledged==1,"two original facts reduced to one current ACK group member");
 label="covered-old-uuid-alias";ContentInit();std::string alias_id=old_item;for(char& c:alias_id)if(c>='a'&&c<='f')c+='A'-'a';pack_fixtures[0].items.push_back(alias_id);pack_fixtures[0].raw.clear();Configure({content_item},2);Journal(ContentFact(0,old_item));ContentRun(ESP_ERR_INVALID_STATE);
 label="other-session-needs-own-source";ContentInit();rows=ContentFact(0);Append(&rows,ContentFact(0,missing_item,true,"other-request-000001"));Journal(rows);ContentRun(ESP_OK,1,1,1);
 label="empty-references-still-check-pins";ContentInit();Configure({},2);Journal({});ContentRun(ESP_OK,0,0);
 label="empty-references-missing-pack";ContentInit();Configure({},2);Journal({});files.erase(PackPath(pack_fixtures[0]));ContentRun(ESP_ERR_NOT_FOUND,0,0);
 if(word){
  label="cross-pack-candidate-scope";ContentInit();pack_fixtures={{deck_one,"first",{old_item},{}},{deck_two,"second",{content_item},{}}};Configure();ContentRun(ESP_ERR_INVALID_STATE);
  label="cross-pack-old-fact-ambiguous";ContentInit();pack_fixtures={{deck_one,"first",{content_item,old_item},{}},{deck_two,"second",{old_item},{}}};Configure({content_item},2);Journal(ContentFact(0,old_item));ContentRun(ESP_ERR_INVALID_STATE);
  label="two-original-pins";ContentInit();pack_fixtures={{deck_one,"first",{content_item},{}},{deck_two,"second",{old_item},{}}};Configure({content_item},2);Journal(ContentFact(0,old_item));ContentRun(ESP_OK);
 }
 for(const auto* which:{"mutate-request","mutate-budget","reentry"}){label=which;ContentInit();stage=which;ContentRun(ESP_OK);}
 for(const auto* which:{"drift-token","late-context-error","late-deadline","late-cancel"}){label=which;ContentInit();stage=which;ContentRun(std::strstr(which,"deadline")?ESP_ERR_TIMEOUT:std::strstr(which,"error")?ESP_FAIL:ESP_ERR_INVALID_STATE);}
 for(const auto* which:{"open-error","open-oom","read-error","early-zero","close-error","always-eintr"}){
  label=which;ContentInit();fault_path=PackPath(pack_fixtures[0]);fault=which;ContentRun(label=="open-oom"?ESP_ERR_NO_MEM:label=="always-eintr"?ESP_ERR_TIMEOUT:ESP_FAIL);
 }
 label="content-bytes-change-during-parse";ContentInit();content_stage="drift-in-parse";ContentRun(ESP_ERR_INVALID_CRC);C(content_changed,"same-stat changed parsing bytes exercised");
 label="pack-malformed-but-hash-pinned";ContentInit();pack_fixtures[0].raw+="{}\n";Configure();ContentRun(ESP_ERR_INVALID_SIZE);
 label="directory-error";ContentInit();content_stage="directory-error";ContentRun(ESP_FAIL);
 DirectCases();
 if(!quick){
  if(word){
   label="all-32-original-pins";ContentInit();pack_fixtures.clear();pack_fixtures.push_back({deck_one,"first",{content_item},{}});
   for(unsigned i=1;i<32;++i){char deck[37],id[37];std::snprintf(deck,sizeof(deck),"55555555-5555-5555-5555-%012x",i);std::snprintf(id,sizeof(id),"66666666-6666-6666-6666-%012x",i);pack_fixtures.push_back({deck,"p"+std::to_string(i),{id},{}});}
   Configure();ContentRun(ESP_OK);if(no)C(no->content_binding.packs[31].source.payload_complete,"last legal original pin completely read");
  }
  label="maximum-record-count-is-not-live-capacity";ContentInit();std::vector<std::string> ids{content_item};
  for(unsigned i=1;i<500;++i){char id[37];std::snprintf(id,sizeof(id),"77777777-7777-7777-7777-%012x",i);ids.emplace_back(id);}
  pack_fixtures[0].items=ids;pack_fixtures[0].raw.clear();Configure(ids,kRecoveryJournalMaxRecords);rows.clear();
  for(unsigned i=0;i<kRecoveryJournalMaxRecords;++i){const std::string request_id="maximum-content-request-"+std::to_string(i);Append(&rows,ContentFact(i,ids[i%ids.size()].c_str(),false,request_id.c_str()));}
  Journal(rows);ContentRun(ESP_ERR_INVALID_STATE);
  label="largest-accepted-recovery-profile-and-500-candidates";ContentInit();pack_fixtures[0].items=ids;pack_fixtures[0].raw.clear();
  const unsigned pending_limit=word?kWordObservationOutboxCapacity:kNoteObservationOutboxCapacity;
  const unsigned facts=(kRecoveryJournalMaxRecords+pending_limit)/2,acks=kRecoveryJournalMaxRecords-facts;
  Configure(ids,facts);rows.clear();
  for(unsigned i=0;i<facts;++i){const std::string request_id="maximum-content-request-"+std::to_string(i);Append(&rows,ContentFact(i,ids[i%ids.size()].c_str(),false,request_id.c_str()));if(i<acks)Append(&rows,Marker(2,request_id.c_str()));}
  Journal(rows);ContentRun(ESP_OK,500,facts);if(no)C(no->content_binding.candidates+no->content_binding.source_observations==500+facts&&no->journal.summary().records==kRecoveryJournalMaxRecords&&no->journal.summary().pending==pending_limit,"complete recovery record profile retains actual per-domain pending limits");
  label="allocation-boundaries";ContentInit();ContentRun(ESP_OK);const unsigned heap_points=allocations,json_points=json_calls,sha_points=hash_calls;
  std::printf("Content allocation boundaries: heap=%u json=%u hash=%u;\n",heap_points,json_points,sha_points);
  for(unsigned point=1;point<=heap_points;++point){label="heap-"+std::to_string(point);ContentInit();fail_allocation=point;ContentRun(ESP_ERR_NO_MEM);C(allocations>=point,"PSRAM failure boundary reached");}
  for(unsigned point=1;point<=json_points;++point){label="json-"+std::to_string(point);ContentInit();fail_json=point;ContentRun(ESP_ERR_NO_MEM);C(json_calls>=point,"SDK cJSON failure boundary reached");}
  for(unsigned point=1;point<=sha_points;++point){label="sha-"+std::to_string(point);ContentInit();fail_hash=point;ContentRun(ESP_FAIL);C(hash_calls>=point,"SHA failure boundary reached");}
 }
}
#ifndef WQN_RECOVERY_CONTENT_STATE_HELPERS_ONLY
int main(int argc,char**){
 cJSON_Hooks hooks{JsonAllocate,std::free};cJSON_InitHooks(&hooks);
 for(bool domain:{true,false}){word=domain;ContentMatrix(argc>1);DamagedContentCases();no.reset();}
 std::printf("Recovery content state: %u cases, %u checks, %u failures; production source/policy/pack/replay, NVS/VFS ports; NOT HIL\n",content_cases,checks,failures);
 return failures?1:0;
}
#endif
