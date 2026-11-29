#define WQN_RECOVERY_CONTENT_STATE_HELPERS_ONLY
#include "@@CONTENT_FIXTURE@@"
#include "word_local_session.h"
namespace wqn {Bytes NativeDescriptorEncode(const LocalWordSessionDescriptor&);}
RecoveryDescriptorPin descriptor_pin;
std::string descriptor_primary,descriptor_backup;
LocalWordSessionDescriptor local_descriptor;
unsigned local_cases=0;
bool local_nested=false;
void L(bool okay,const char* why){++checks;if(!okay){++failures;std::printf("FAIL local-state: [%s] %s\n",label.c_str(),why);}}
std::string PathFor(std::string id,bool backup=false){id.erase(std::remove(id.begin(),id.end(),'-'),id.end());return "/storage/wl"+id.substr(0,24)+(backup?".bak":".v1");}
esp_err_t LocalCall(){return ReadRecoveryLocalWordStateOnOwner(nr,descriptor_pin,budget,&no,&np);}
bool LocalCancel(void* context){
 if(callback_calls==0&&stage=="mutate-pin"){descriptor_pin.expected_bytes=0;descriptor_pin.expected_sha256={};descriptor_pin.backup=!descriptor_pin.backup;}
 if(stage=="local-reentry"&&!local_nested){local_nested=true;const auto p=np;auto* old=no.get();
  L(LocalCall()==ESP_ERR_INVALID_STATE,"recursive local state refused");L(old==no.get()&&std::memcmp(&p,&np,sizeof(p))==0,"recursive local state preserves proof/owner");
  NativeReenter();
 }
 return NativeCancel(context);
}
void PublishDescriptor(bool backup=false){
 const auto bytes=NativeDescriptorEncode(local_descriptor);descriptor_primary=PathFor(local_descriptor.session.remote.session_id);descriptor_backup=PathFor(local_descriptor.session.remote.session_id,true);
 files[descriptor_primary]=files[descriptor_backup]=bytes;descriptor_pin={backup,static_cast<uint32_t>(bytes.size()),Digest(bytes)};
 if(backup)files[descriptor_primary][57]^=1;
}
void LocalInit(unsigned mode=0,unsigned count=500,unsigned first=200,unsigned kept=96,unsigned position=20,bool backup=false){
 word=true;ContentInit(mode);pack_fixtures[0].items.clear();
 for(unsigned i=0;i<count;++i){char id[37];std::snprintf(id,sizeof(id),"abcdefab-abcd-abcd-abcd-%012x",i);pack_fixtures[0].items.emplace_back(id);}
 pack_fixtures[0].raw.clear();Configure(pack_fixtures[0].items);
 auto& s=local_descriptor.session;local_descriptor={};const auto& bytes=files[primary];
 if(DecodeRetainedWordSessionBytes(bytes.data(),bytes.size(),&s)!=ESP_OK)std::abort();
 s.active=true;s.paused=false;s.position=0;s.phase=WordPresentationPhase::kFront;s.start_index=500;s.remote.next_sequence=0;s.remote.cursor.clear();s.remote.has_more=false;s.remote.include_mastered=mode==0;s.remote.optional_count=500;
 local_descriptor.total_count=1000;
 PersistedWordSession current=s;current.remote.items.assign(s.remote.items.begin()+first,s.remote.items.begin()+first+kept);
 current.position=position;current.remote.cursor=std::to_string(first+kept);current.remote.has_more=first+kept<count;
 PublishSession(EncodeWordForTest(current));PublishDescriptor(backup);Journal({});
 budget={1000,LocalCancel,nullptr};local_nested=false;
}
Bytes FullSnapshot(){
 auto bytes=Snapshot();if(no){const auto add=[&](const void* p,size_t n){const auto* b=static_cast<const uint8_t*>(p);bytes.insert(bytes.end(),b,b+n);};
  add(&no->descriptor_source,sizeof(no->descriptor_source));add(&no->descriptor_binding,sizeof(no->descriptor_binding));
  if(no->descriptor)add(no->descriptor.get(),sizeof(*no->descriptor));
  for(size_t i=0;i<no->journal.source_observation_count();++i){const auto* row=no->journal.source_observation(i);add(row->raw.data(),row->raw.size());}
 }return bytes;
}
void LocalRun(esp_err_t expected,uint32_t position=220,uint64_t sequence=0){
 std::printf("CASE local %s\n",label.c_str());std::fflush(stdout);
 ++local_cases;const auto before=files;const auto prior=FullSnapshot();auto* old=no.get();
 measuring=true;const auto error=LocalCall();measuring=false;
 if(error!=expected)std::printf("DETAIL local-state [%s] got=%d expected=%d contexts=%u word=%u allocations=%u\n",label.c_str(),error,expected,context_calls,word_calls,allocations);
 L(error==expected&&np.error==error,"exact local prerequisite result");
 L(files==before&&handles.empty()&&successful_content_opens==closes&&!directory_active,"all originals unchanged, every successful open closes");
 L(standard_allocations==0,"zero application C++ allocations in entire local chain");
 if(error==ESP_OK&&expected==ESP_OK){
  L(np.native_state_complete&&np.contexts_rechecked&&np.content_source_complete&&np.local_descriptor_complete,"all four prerequisite flags");
  L(no&&no->descriptor_source.source_bytes_decoded&&no->descriptor_binding.descriptor_bound&&no->content_binding.content_complete&&no->material_policy.observation_policy_complete&&no->replay.native_replay_complete,"every actual source/binding/policy/replay completed");
  L(no&&no->word&&no->word->remote.items.size()==local_descriptor.session.remote.items.size()&&no->word->position==position&&no->word->remote.next_sequence==sequence,"full segment and absolute segment-relative replay checkpoint");
  L(no&&no->word->start_index==500&&no->descriptor_binding.start_index==500&&no->word->remote.cursor.empty()&&!no->word->remote.has_more,"start_index once; expanded view is internal, not UI checkpoint");
  L(no&&no->content_binding.candidates==local_descriptor.session.remote.items.size()&&no->content_binding.source_observations==no->journal.source_observation_count(),"entire descriptor and all original facts bound to actual content");
  L(context_calls==2&&word_calls==2,"actual NVS checks repeated after descriptor/content/replay");
 }else{
  L(!np.native_state_complete&&!np.contexts_rechecked&&!np.content_source_complete&&!np.local_descriptor_complete&&np.fingerprint==std::array<uint8_t,32>{},"failure cannot publish any complete identity");
  L(no.get()==old&&FullSnapshot()==prior,"failed call preserves entire previous owner including source history/descriptor");
 }
}
void SourceChange(void(*mutate)(PersistedWordSession&)){
 PersistedWordSession s;if(DecodeRetainedWordSessionBytes(files[primary].data(),files[primary].size(),&s)!=ESP_OK)std::abort();mutate(s);PublishSession(EncodeWordForTest(s));
}
Bytes LocalFact(unsigned sequence,unsigned item,unsigned next_position,const char* request_id="local-request-000001"){
 DurableWordObservation o;o.request_id=request_id;o.session_id=sid;o.item_id=local_descriptor.session.remote.items[item].item_id;o.occurred_at="2026-11-15T01:02:03Z";o.mode=static_cast<protocol::word_study_v1::Mode>(nr.session.mode);o.sequence=sequence;o.next_position=next_position;o.next_phase=WordPresentationPhase::kBack;return NativeWordRecord(o,1,0);
}
void AddSecondDeck(){
 PackFixture extra;extra.scope=deck_two;extra.stem="other";extra.items={old_item};extra.raw=Payload(extra);files[PackPath(extra)]=ByteString(extra.raw);pack_fixtures.push_back(extra);
 StoredWordDeckId deck;std::strcpy(deck.value,deck_two);StoredWordPackSnapshot pin;std::strcpy(pin.deck_id,deck_two);pin.content_revision=7;pin.pack_revision=1;std::strcpy(pin.sha256,Hex(Digest(ByteString(extra.raw))).c_str());
 local_descriptor.session.remote.deck_ids.push_back(deck);local_descriptor.session.remote.snapshot.push_back(pin);PublishDescriptor();
 PersistedWordSession current;if(DecodeRetainedWordSessionBytes(files[primary].data(),files[primary].size(),&current)!=ESP_OK)std::abort();current.remote.deck_ids.push_back(deck);current.remote.snapshot.push_back(pin);PublishSession(EncodeWordForTest(current));
}
RecoveryDescriptorBindingProof direct_descriptor_proof;
RecoveryJournalReplayBudget direct_descriptor_budget;
std::string direct_descriptor_stage;
bool direct_descriptor_called=false;
esp_err_t DirectDescriptor(){return BindRecoveryWordDescriptor(*word_output,*no->descriptor,direct_descriptor_budget,&word_output,&direct_descriptor_proof);}
bool DirectDescriptorCancel(void*){
 if(!direct_descriptor_called){direct_descriptor_called=true;
  if(direct_descriptor_stage=="borrow-budget")direct_descriptor_budget.deadline_us=1;
  if(direct_descriptor_stage=="reentry"){
   const auto p=direct_descriptor_proof;auto* old=word_output.get();
   BoundedWordSessionOwner separate;
   L(BindRecoveryWordDescriptor(*word_output,*no->descriptor,direct_descriptor_budget,&separate,&direct_descriptor_proof)==ESP_ERR_INVALID_STATE,"direct descriptor binder reentry refused");
   L(old==word_output.get()&&std::memcmp(&p,&direct_descriptor_proof,sizeof(p))==0,"direct recursive descriptor proof preserved");
  }
 }
 return false;
}
void LocalDirectCases(){
 for(const auto& f:{"valid","borrow-budget","reentry","invalid-original-position"}){
  label=f;LocalInit();LocalRun(ESP_OK);
  // Semantic controls can deliberately make every joint positive fail. Keep
  // running assertions instead of dereferencing a missing previous owner.
  if(!no||!no->descriptor){L(false,"direct cases require a completed joint descriptor owner");continue;}
  RecoverySessionSourceProof p;const RecoverySessionSourceBudget read_budget{1000,nullptr,nullptr};
  L(ReadRecoveryWordSessionOnOwner(nr.session,read_budget,&word_output,&p)==ESP_OK,"direct binding reads original source");
  direct_descriptor_stage=f;direct_descriptor_called=false;direct_descriptor_budget={1000,DirectDescriptorCancel,nullptr};direct_descriptor_proof={};
  if(direct_descriptor_stage=="invalid-original-position")word_output->position=97;
  measuring=true;const auto error=DirectDescriptor();measuring=false;
  if(direct_descriptor_stage=="invalid-original-position")L(error==ESP_ERR_INVALID_RESPONSE&&!direct_descriptor_proof.descriptor_bound&&word_output->position==97,"direct binder validates original position before expansion");
  else L(error==ESP_OK&&direct_descriptor_proof.descriptor_bound&&word_output->position==220,"direct binder copies budget and expands through real descriptor");
  L(standard_allocations==0,"direct binder no standard allocation");
 }
}
int main(int argc,char**){
 cJSON_Hooks hooks{JsonAllocate,std::free};cJSON_InitHooks(&hooks);
 for(unsigned mode:{0U,5U}){
  for(bool backup:{false,true}){label="window-offset-position";LocalInit(mode,500,200,96,20,backup);LocalRun(ESP_OK);}
  for(const auto* f:{"mutate-request","mutate-budget","mutate-pin","local-reentry"}){label=f;LocalInit(mode);stage=f;LocalRun(ESP_OK);}
  label="accepted-fact-beyond-old-window";LocalInit(mode);Journal(LocalFact(0,350,351));LocalRun(ESP_OK,351,1);
  for(unsigned kind:{1U,2U,3U}){label="pending-ack-suspended-beyond-window";LocalInit(mode);auto rows=LocalFact(0,350,351);if(kind>1)Append(&rows,Marker(kind,"local-request-000001"));Journal(rows);LocalRun(ESP_OK,351,1);}
  label="covered-old-before-window";LocalInit(mode);SourceChange([](PersistedWordSession& s){s.remote.next_sequence=10;});Journal(LocalFact(0,2,3));LocalRun(ESP_OK,220,10);
  label="segment-complete-checkpoint";LocalInit(mode,500,450,50,50);LocalRun(ESP_OK,500);
  label="first-window";LocalInit(mode,500,0,96,20);LocalRun(ESP_OK,20);
  label="single-item-end";LocalInit(mode,1,0,1,1);LocalRun(ESP_OK,1);
  for(const auto* f:{"seed","optional","mastered","progress","start","generation","item","scope","ordinal","cursor","cursor-leading-zero","has-more","bad-original-shape","unsafe-original-counter","too-wide-window"}){
   label=f;LocalInit(mode);
   if(label=="seed")SourceChange([](auto& s){s.remote.seed="other_seed";});
   if(label=="optional")SourceChange([](auto& s){s.remote.optional_count=499;});
   if(label=="mastered")SourceChange([](auto& s){s.remote.include_mastered=!s.remote.include_mastered;});
   if(label=="progress")SourceChange([](auto& s){++s.remote.progress_revision;});
   if(label=="start")SourceChange([](auto& s){++s.start_index;});
   if(label=="generation"){++local_descriptor.session.deck_scope_generation;PublishDescriptor();}
   if(label=="item")SourceChange([](auto& s){std::strcpy(s.remote.items[0].item_id,missing_item);});
   if(label=="scope")SourceChange([](auto& s){std::strcpy(s.remote.items[0].deck_id,deck_two);});
   if(label=="ordinal")SourceChange([](auto& s){s.remote.items[0].ordinal=199;});
   if(label=="cursor")SourceChange([](auto& s){s.remote.cursor="297";});
   if(label=="cursor-leading-zero")SourceChange([](auto& s){s.remote.cursor="0296";});
   if(label=="has-more")SourceChange([](auto& s){s.remote.has_more=false;});
   if(label=="bad-original-shape")SourceChange([](auto& s){std::strcpy(s.remote.items[0].item_id,s.remote.items[1].item_id);});
   if(label=="unsafe-original-counter")SourceChange([](auto& s){s.remote.next_sequence=UINT64_MAX;});
   if(label=="too-wide-window")LocalInit(mode,500,0,97,20);
   LocalRun((label=="scope"||label=="bad-original-shape"||label=="unsafe-original-counter")?ESP_ERR_INVALID_RESPONSE:ESP_ERR_INVALID_STATE);
  }
  label="pin-revision";LocalInit(mode);++local_descriptor.session.remote.snapshot[0].pack_revision;PublishDescriptor();LocalRun(ESP_ERR_INVALID_STATE);
  label="two-deck-pins";LocalInit(mode);AddSecondDeck();LocalRun(ESP_OK);
  label="two-deck-pin-order";LocalInit(mode);AddSecondDeck();SourceChange([](auto& s){std::swap(s.remote.deck_ids[0],s.remote.deck_ids[1]);std::swap(s.remote.snapshot[0],s.remote.snapshot[1]);});LocalRun(ESP_ERR_INVALID_STATE);
  label="two-deck-second-pin-mismatch";LocalInit(mode);AddSecondDeck();SourceChange([](auto& s){++s.remote.snapshot[1].pack_revision;});LocalRun(ESP_ERR_INVALID_STATE);
  label="missing-descriptor";LocalInit(mode);files.erase(descriptor_primary);LocalRun(ESP_ERR_NOT_FOUND);
  label="wrong-descriptor-hash";LocalInit(mode);descriptor_pin.expected_sha256[0]^=1;LocalRun(ESP_ERR_INVALID_CRC);
  label="descriptor-io-primary-holds-backup";LocalInit(mode,500,200,96,20,true);fault_path=descriptor_primary;fault="read-error";LocalRun(ESP_FAIL);
  label="descriptor-close-primary-holds-backup";LocalInit(mode,500,200,96,20,true);fault_path=descriptor_primary;fault="close-error";LocalRun(ESP_FAIL);
  label="descriptor-valid-primary-holds-backup";LocalInit(mode,500,200,96,20,true);files[descriptor_primary]=files[descriptor_backup];LocalRun(ESP_ERR_INVALID_STATE);
  label="future-descriptor-holds-backup";LocalInit(mode,500,200,96,20,true);files[descriptor_primary][4]=2;LocalRun(ESP_ERR_INVALID_STATE);
  label="pack-missing";LocalInit(mode);files.erase(PackPath(pack_fixtures[0]));LocalRun(ESP_ERR_NOT_FOUND);
  label="pack-byte-drift";LocalInit(mode);files[PackPath(pack_fixtures[0])].back()^=1;LocalRun(ESP_ERR_NOT_FOUND);
  label="old-fact-missing-member";LocalInit(mode);auto rows=LocalFact(0,2,3);SourceChange([](auto& s){s.remote.next_sequence=10;});std::strcpy(local_descriptor.session.remote.items[2].item_id,missing_item);PublishDescriptor();Journal(rows);LocalRun(ESP_ERR_INVALID_STATE);
  // The old fact names an actual pack member outside this descriptor, and is
  // already covered by the checkpoint. Pack membership alone must not admit it.
  label="covered-fact-outside-descriptor";LocalInit(mode);pack_fixtures[0].items.push_back(missing_item);pack_fixtures[0].raw=Payload(pack_fixtures[0]);files[PackPath(pack_fixtures[0])]=ByteString(pack_fixtures[0].raw);
  {const auto sha=Hex(Digest(ByteString(pack_fixtures[0].raw)));std::strcpy(local_descriptor.session.remote.snapshot[0].sha256,sha.c_str());
   PersistedWordSession current;if(DecodeRetainedWordSessionBytes(files[primary].data(),files[primary].size(),&current)!=ESP_OK)std::abort();
   current.remote.next_sequence=10;std::strcpy(current.remote.snapshot[0].sha256,sha.c_str());PublishSession(EncodeWordForTest(current));PublishDescriptor();
   DurableWordObservation observation;observation.request_id="covered-request-0001";observation.session_id=sid;observation.item_id=missing_item;observation.occurred_at="2026-11-15T01:02:03Z";observation.mode=static_cast<protocol::word_study_v1::Mode>(mode);observation.sequence=0;observation.next_position=3;observation.next_phase=WordPresentationPhase::kBack;Journal(NativeWordRecord(observation,1,0));}
  LocalRun(ESP_ERR_INVALID_STATE);
  for(auto f:{"drift-token","drift-default","drift-word-cursor","late-context-error","late-deadline","late-cancel"}){label=f;LocalInit(mode);stage=f;LocalRun(stage=="late-context-error"?ESP_FAIL:(stage=="drift-word-cursor"?ESP_ERR_INVALID_CRC:(stage=="late-deadline"?ESP_ERR_TIMEOUT:ESP_ERR_INVALID_STATE)));}
  label="descriptor-primary-fingerprint-A";LocalInit(mode,500,200,96,20,true);LocalRun(ESP_OK);const auto fingerprint=np.fingerprint;
  label="descriptor-primary-fingerprint-B";LocalInit(mode,500,200,96,20,true);files[descriptor_primary][57]^=3;LocalRun(ESP_OK);L(np.fingerprint!=fingerprint,"fingerprint covers unselected corrupt primary bytes");
 }
 LocalDirectCases();
 if(argc==1){
  label="all-allocations-baseline";LocalInit(0,3,0,3,1);Journal(LocalFact(0,2,3));LocalRun(ESP_OK,3,1);const auto total=allocations;
  for(unsigned i=1;i<=total;++i){label="every-joint-allocation";LocalInit(0,3,0,3,1);Journal(LocalFact(0,2,3));fail_allocation=i;LocalRun(ESP_ERR_NO_MEM);}
  label="all-hashes-baseline";LocalInit(0,3,0,3,1);LocalRun(ESP_OK,1);const auto hashes=hash_calls;
  for(unsigned i=1;i<=hashes;++i){label="every-joint-sha-call";LocalInit(0,3,0,3,1);fail_hash=i;LocalRun(ESP_FAIL);}
 }
 no.reset();word_output.reset();note_output.reset();
 std::printf("Recovery local state: %u cases, %u checks, %u failures; production descriptor/source/content/replay, NVS/VFS ports; NOT HIL\n",local_cases,checks,failures);return failures?1:0;
}
