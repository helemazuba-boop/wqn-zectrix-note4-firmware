#define WQN_RECOVERY_NATIVE_STATE_HELPERS_ONLY
#include "@@NATIVE_FIXTURE@@"
using F=RecoveryMaterialFailure;
RecoveryJournal material;
RecoveryMaterialPolicyProof mp;
RecoveryJournalReplayBudget pb;
bool policy_reentry=false;
unsigned policy_callbacks=0;
unsigned cancel_after=0,expire_after=0;
esp_err_t PolicyCall(){return word?ValidateRecoveryWordMaterial(*word_output,material,pb,&mp):ValidateRecoveryNoteMaterial(*note_output,material,pb,&mp);}
bool PolicyCancel(void*){
 ++policy_callbacks;
 if(policy_callbacks==1&&stage=="mutate-budget")pb.deadline_us=1;
 if(stage=="reentry"&&!policy_reentry){policy_reentry=true;const auto before=mp;
  N(PolicyCall()==ESP_ERR_INVALID_STATE,"policy recursion rejected");
  N(before.error==mp.error&&before.failure==mp.failure&&before.session_policy_complete==mp.session_policy_complete&&before.observation_policy_complete==mp.observation_policy_complete&&before.observations==mp.observations&&before.matching==mp.matching&&before.other_sessions==mp.other_sessions&&before.covered_older==mp.covered_older&&before.identical_duplicates==mp.identical_duplicates&&before.partition_observations==mp.partition_observations&&before.failed_observation==mp.failed_observation,"recursive policy leaves active proof untouched");policy_reentry=false;
 }
 if(cancel_after&&policy_callbacks>=cancel_after)return true;
 if(expire_after&&policy_callbacks>=expire_after)now=2000;
 return false;
}
void Prepare(unsigned mode=0,unsigned count=3){
 std::printf("CASE policy %s\n",label.c_str());
 Init(mode);word_output.reset();note_output.reset();const auto raw=Good(mode,count);
 if(word){word_output.reset(static_cast<BoundedWordSession*>(std::malloc(sizeof(BoundedWordSession))));if(DecodeBoundedRetainedWordSessionBytes(raw.data(),raw.size(),word_output.get())!=ESP_OK)std::abort();}
 else{note_output.reset(static_cast<BoundedNoteSession*>(std::malloc(sizeof(BoundedNoteSession))));if(DecodeBoundedRetainedNoteSessionBytes(raw.data(),raw.size(),note_output.get())!=ESP_OK)std::abort();}
 pb={1000,PolicyCancel,nullptr};policy_callbacks=cancel_after=expire_after=0;policy_reentry=false;mp={};mp.observation_policy_complete=true;
}
void Load(const Bytes& raw){
 const auto size=word?kRecoveryWordRecordBytes:kRecoveryNoteRecordBytes;
 if(material.Begin(word?RecoveryJournalDomain::kWord:RecoveryJournalDomain::kNote,raw.size()/size)!=ESP_OK)std::abort();
 for(size_t offset=0;offset<raw.size();offset+=size)if(material.Feed(raw.data()+offset,size)!=ESP_OK)std::abort();
 if(material.Finish()!=ESP_OK)std::abort();
}
Bytes Row(unsigned id=0,uint64_t seq=0,uint32_t next=1,unsigned mode=0,const char* item="44444444-4444-4444-4444-444444444444",const char* session=nullptr,const char* timestamp="2026-11-14T01:02:03Z",unsigned kind=1){
 const auto request="policy_request_"+std::to_string(100000+id);
 if(word){DurableWordObservation o;o.request_id=request;
  if(kind==1){o.session_id=session?session:sid;o.item_id=item;o.occurred_at=timestamp;o.mode=static_cast<protocol::word_study_v1::Mode>(mode);o.sequence=seq;o.next_position=next;o.next_phase=WordPresentationPhase::kBack;}
  return NativeWordRecord(o,kind,5);
 }
 DurableNoteObservation o;o.request_id=request;
 if(kind==1){o.session_id=session?session:sid;o.item_id=item;o.occurred_at=timestamp;o.mode=static_cast<protocol::note_study_v1::Mode>(mode);o.sequence=seq;o.next_sequence=seq+1;o.next_position=next;o.action=protocol::note_study_v1::ObservationAction::kOpened;}
 return NativeNoteRecord(o,kind,5);
}
void Append(Bytes& to,const Bytes& row){to.insert(to.end(),row.begin(),row.end());}
Bytes WithSequence(Bytes raw,uint64_t sequence){
 // The frozen producer correctly refuses unsafe new writes; retained media
 // still decodes those full uint64 fields. Inject the documented wire fields
 // and a real SDK CRC instead of weakening the producer for this test.
 for(unsigned i=0;i<8;++i)raw[(word?12:10)+i]=sequence>>(8*i);
 if(!word)for(unsigned i=0;i<8;++i)raw[18+i]=(sequence+1)>>(8*i);
 const uint32_t crc=esp_rom_crc32_le(UINT32_MAX,raw.data(),raw.size()-4)^UINT32_MAX;std::memcpy(raw.data()+raw.size()-4,&crc,4);return raw;
}
Bytes History(){Bytes raw;for(size_t i=0;i<material.source_observation_count();++i){const auto* row=material.source_observation(i);raw.insert(raw.end(),row->raw.begin(),row->raw.end());}return raw;}
void PolicyRun(esp_err_t expected,F why=F::kNone){
 ++cases;const auto before=EncodeOutput(),history=History();const auto disk=files;
 // Every model in this matrix is also accepted by the unchanged canonical
 // bounded decoder: repair-policy rejection must not redefine native format.
 if(word){auto* copy=static_cast<BoundedWordSession*>(std::malloc(sizeof(BoundedWordSession)));N(DecodeBoundedRetainedWordSessionBytes(before.data(),before.size(),copy)==ESP_OK,"native codec retains policy-held source bytes");std::free(copy);}
 else{auto* copy=static_cast<BoundedNoteSession*>(std::malloc(sizeof(BoundedNoteSession)));N(DecodeBoundedRetainedNoteSessionBytes(before.data(),before.size(),copy)==ESP_OK,"native codec retains policy-held source bytes");std::free(copy);}
 allocations=standard_allocations=0;measuring=true;const auto error=PolicyCall();measuring=false;
 if(error!=expected||mp.failure!=why)std::printf("DETAIL policy: [%s] got=%d reason=%u expected=%d reason=%u\n",label.c_str(),error,unsigned(mp.failure),expected,unsigned(why));
 N(error==expected&&mp.error==error&&mp.failure==why,"exact policy rejection and reason");
 N(standard_allocations==0,"policy has zero standard C++ allocations");
 N(EncodeOutput()==before&&History()==history&&files==disk&&opens==0&&context_calls==0&&word_calls==0,"source/journal preserved; no storage or NVS operations");
 if(expected==ESP_OK)N(mp.session_policy_complete&&mp.observation_policy_complete,"both policy stages complete");
 else N(!mp.observation_policy_complete,"failed policy cannot publish completion");
}
void SourceCases(){
 for(unsigned mode=0;mode<(word?7:2);++mode){label="valid-mode-"+std::to_string(mode);Prepare(mode);Load(Row(0,0,1,mode));PolicyRun(ESP_OK);N(mp.matching==1&&mp.observations==1,"matching observation accounted");}
 for(const char* name:{"seed-empty","seed-bad","safe-counter","safe-progress","snapshot-empty","sha-uppercase","sha-bad","pack-zero","pack-wide","content-wide","scope-mismatch","duplicate-items","item-alias","ordinal-duplicate","ordinal-wide","ordering","purpose","bad-last-opened"}){
  if(!word&&std::strcmp(name,"purpose")==0)continue;
  if(word&&std::strcmp(name,"bad-last-opened")==0)continue;
  label=name;Prepare();Load(Row());
  const auto change=[&](auto& s){auto& r=s.remote;
   if(label=="seed-empty")r.seed.assign("",0);
   if(label=="seed-bad")r.seed.assign("space bad",9);
   if(label=="safe-counter")r.next_sequence=UINT64_MAX;
   if(label=="safe-progress")r.progress_revision=protocol::v3::kMaxSafeJsonInteger+1;
   if(label=="snapshot-empty")r.snapshot={};
   if(label=="sha-uppercase")r.snapshot[0].sha256[0]='A';
   if(label=="sha-bad")r.snapshot[0].sha256[0]='g';
   if(label=="pack-zero")r.snapshot[0].pack_revision=0;
   if(label=="pack-wide")r.snapshot[0].pack_revision=UINT64_MAX;
   if(label=="content-wide")r.snapshot[0].content_revision=UINT64_MAX;
   if(label=="duplicate-items")std::memcpy(r.items[1].item_id,r.items[0].item_id,37);
   if(label=="item-alias"){std::strcpy(r.items[0].item_id,"abcdefab-abcd-abcd-abcd-abcdefabcdef");std::strcpy(r.items[1].item_id,"ABCDEFAB-ABCD-ABCD-ABCD-ABCDEFABCDEF");}
   if(label=="ordinal-duplicate")r.items[1].ordinal=r.items[0].ordinal;
   if(label=="ordinal-wide")r.items[2].ordinal=UINT64_MAX;
  };
  if(word){change(*word_output);auto& r=word_output->remote;
   if(label=="scope-mismatch")r.snapshot[0].deck_id[0]='9';
   if(label=="ordering")r.ordering=protocol::word_study_v1::Ordering::kGuidedRandomV1;
   if(label=="purpose")r.purpose=protocol::word_study_v1::Purpose::kLookup;
  }else{change(*note_output);auto& r=note_output->remote;
   if(label=="scope-mismatch")r.snapshot[0].notebook_id[0]='9';
   if(label=="ordering")r.ordering=protocol::note_study_v1::Ordering::kLeastRecentlyViewedV1;
   if(label=="bad-last-opened")std::strcpy(r.items[0].last_opened_at,"2026-02-29T00:00:00Z");
  }
  PolicyRun(ESP_ERR_INVALID_RESPONSE,F::kSession);
 }
 label="nullable-count-zero";Prepare();if(word)word_output->remote.optional_count=0;else note_output->remote.optional_count=0;Load({});PolicyRun(ESP_OK);N(allocations==0,"empty history needs no hash workspace");
 label="safe-max-source-counter";Prepare();if(word)word_output->remote.next_sequence=protocol::v3::kMaxSafeJsonInteger;else note_output->remote.next_sequence=protocol::v3::kMaxSafeJsonInteger;Load(Row());PolicyRun(ESP_OK);N(mp.covered_older==1,"safe boundary source preserves older facts");
 if(word){
  label="all-32-scope-pins";Prepare();auto& r=word_output->remote;
  for(unsigned i=1;i<32;++i){StoredWordDeckId deck;std::snprintf(deck.value,37,"33333333-3333-3333-3333-%012x",i);r.deck_ids.push_back(deck);StoredWordPackSnapshot pin=r.snapshot[0];std::strcpy(pin.deck_id,deck.value);r.snapshot.push_back(pin);}
  Load(Row());PolicyRun(ESP_OK);
  label="case-folded-duplicate-scope";Prepare();auto& scope=word_output->remote;
  std::strcpy(scope.deck_ids[0].value,"abcdefab-abcd-abcd-abcd-abcdefabcdef");std::strcpy(scope.snapshot[0].deck_id,scope.deck_ids[0].value);
  for(auto& item:scope.items)std::strcpy(item.deck_id,scope.deck_ids[0].value);
  StoredWordDeckId alias;std::strcpy(alias.value,"ABCDEFAB-ABCD-ABCD-ABCD-ABCDEFABCDEF");scope.deck_ids.push_back(alias);
  auto pin=scope.snapshot[0];std::strcpy(pin.deck_id,alias.value);scope.snapshot.push_back(pin);Load(Row());PolicyRun(ESP_ERR_INVALID_RESPONSE,F::kSession);
 }
}
void FactCases(){
 for(unsigned partition=0;partition<3;++partition){label="native-partition-"+std::to_string(partition);Prepare();auto raw=Row();if(partition)Append(raw,Row(0,0,0,0,"",nullptr,"",partition+1));Load(raw);PolicyRun(ESP_OK);N(mp.observations==1&&mp.partition_observations==1,"every native partition validated");}
 const char* absent="99999999-9999-9999-9999-999999999999";
 label="older-left-window";Prepare();if(word)word_output->remote.next_sequence=2;else note_output->remote.next_sequence=2;Load(Row(0,0,UINT32_MAX,0,absent));PolicyRun(ESP_OK);N(mp.covered_older==1,"covered older fact need not remain in candidate window");
 label="new-outside-window";Prepare();Load(Row(0,0,1,0,absent));PolicyRun(ESP_ERR_INVALID_STATE,F::kWindow);
 label="checkpoint-outside-window";Prepare();Load(Row(0,0,55));PolicyRun(ESP_ERR_INVALID_STATE,F::kCheckpoint);
 label="other-session";Prepare();Load(Row(0,0,55,0,absent,absent));PolicyRun(ESP_OK);N(mp.other_sessions==1&&mp.matching==0,"foreign session still needs independent disposition");
 label="wrong-mode-same-session";Prepare();Load(Row(0,0,1,1));PolicyRun(ESP_ERR_INVALID_STATE,F::kModeMismatch);
 for(const char* timestamp:{"2026-02-29T00:00:00Z","2026-01-01T00:00:60Z","2026-01-01T00:00Z","2026-01-01T00:00:00+24:00"}){label="bad-time";Prepare();Load(Row(0,0,1,0,"44444444-4444-4444-4444-444444444444",nullptr,timestamp));PolicyRun(ESP_ERR_INVALID_RESPONSE,F::kObservation);}
 for(const char* timestamp:{"2024-02-29T00:00:00Z","0000-02-29T23:59:59Z","2026-01-01T00:00:00.123456+23:59"}){label="valid-time-profile";Prepare();Load(Row(0,0,1,0,"44444444-4444-4444-4444-444444444444",nullptr,timestamp));PolicyRun(ESP_OK);}
 label="wide-sequence";Prepare();Load(WithSequence(Row(),UINT64_MAX));PolicyRun(ESP_ERR_INVALID_RESPONSE,F::kObservation);
 label="terminal-safe-sequence";Prepare();Load(WithSequence(Row(),protocol::v3::kMaxSafeJsonInteger));PolicyRun(word?ESP_ERR_INVALID_STATE:ESP_ERR_INVALID_RESPONSE,word?F::kCheckpoint:F::kObservation);
 label="short-original-request-id";Prepare();auto malformed=Row();const size_t offset=word?24:30;std::memset(malformed.data()+offset,0,65);std::memcpy(malformed.data()+offset,"short",5);uint32_t crc=esp_rom_crc32_le(UINT32_MAX,malformed.data(),malformed.size()-4)^UINT32_MAX;std::memcpy(malformed.data()+malformed.size()-4,&crc,4);Load(malformed);PolicyRun(ESP_ERR_INVALID_RESPONSE,F::kObservation);
 if(!word){label="note-next-sequence-inconsistent";Prepare();auto inconsistent=Row();inconsistent[18]=2;crc=esp_rom_crc32_le(UINT32_MAX,inconsistent.data(),inconsistent.size()-4)^UINT32_MAX;std::memcpy(inconsistent.data()+inconsistent.size()-4,&crc,4);Load(inconsistent);PolicyRun(ESP_ERR_INVALID_RESPONSE,F::kObservation);}
 label="ordinal-gaps-valid-target";Prepare();if(word){word_output->remote.items[0].ordinal=10;word_output->remote.items[1].ordinal=20;word_output->remote.items[2].ordinal=30;}Load(Row(0,0,word?20:1));PolicyRun(ESP_OK);
 label="source-case-alias";Prepare();const char* a="abcdefab-abcd-abcd-abcd-abcdefabcdef";
 if(word)word_output->remote.session_id.assign(a,36);else note_output->remote.session_id.assign(a,36);
 Load(Row(0,0,1,0,"44444444-4444-4444-4444-444444444444","ABCDEFAB-ABCD-ABCD-ABCD-ABCDEFABCDEF"));PolicyRun(ESP_ERR_INVALID_STATE,F::kIdentityAlias);
 label="request-conflict-across-groups";Prepare();auto raw=Row(0,0);Append(raw,Row(0,0,0,0,"",nullptr,"",2));Append(raw,Row(0,1));Load(raw);PolicyRun(ESP_ERR_INVALID_STATE,F::kConflictingRequest);
 label="conflict-hidden-by-marker-reduction";Prepare();raw=Row(0,0);Append(raw,Row(0,0,0,0,"",nullptr,"",2));Append(raw,Row(0,1));Append(raw,Row(0,0,0,0,"",nullptr,"",2));Load(raw);
 N(material.source_observation_count()==2&&material.summary().acknowledged==1,"both original observations retained beyond single current ACK group");PolicyRun(ESP_ERR_INVALID_STATE,F::kConflictingRequest);
 label="sequence-conflict-different-request";Prepare();raw=Row(0,0);Append(raw,Row(1,0));Load(raw);PolicyRun(ESP_ERR_INVALID_STATE,F::kConflictingSequence);
 label="identical-request-reused";Prepare();raw=Row(0,0);Append(raw,Row(0,0,0,0,"",nullptr,"",2));Append(raw,Row(0,0));Append(raw,Row(0,0,0,0,"",nullptr,"",2));Load(raw);PolicyRun(ESP_OK);N(mp.identical_duplicates==1&&mp.observations==2&&mp.partition_observations==1,"identical reuse is not invented conflicting data");
}
void BudgetCases(){
 for(const char* name:{"cancel-start","deadline-start","cancel-inner","deadline-inner","mutate-budget","reentry","workspace-oom"}){
  label=name;Prepare(0,100);Load(Row());esp_err_t expected=ESP_OK;F reason=F::kNone;
  if(label=="cancel-start")cancel_after=1;
  if(label=="deadline-start")expire_after=1;
  if(label=="cancel-inner")cancel_after=3;
  if(label=="deadline-inner")expire_after=3;
  if(cancel_after){expected=ESP_ERR_INVALID_STATE;reason=F::kBudget;}
  if(expire_after){expected=ESP_ERR_TIMEOUT;reason=F::kBudget;}
  if(label=="mutate-budget"||label=="reentry")stage=label;
  if(label=="workspace-oom"){fail_allocation=1;expected=ESP_ERR_NO_MEM;reason=F::kMemory;}
  PolicyRun(expected,reason);fail_allocation=0;
 }
}
void Large(){
 label="full-500-item-source-8192-ack-history";Prepare(0,500);Bytes rows;
 for(unsigned i=0;i<8192;++i){Append(rows,Row(i,i));Append(rows,Row(i,0,0,0,"",nullptr,"",2));}
 for(unsigned i=0;i<64;++i)Append(rows,Row(9000+i,0,0,0,"",nullptr,"",2));
 Load(rows);PolicyRun(ESP_OK);N(mp.observations==8192&&mp.matching==8192&&mp.partition_observations==8192,"largest accepted native profile is fully covered");
}
int main(int argc,char**){
 std::setvbuf(stdout,nullptr,_IONBF,0);
 for(unsigned domain=0;domain<2;++domain){word=domain==0;SourceCases();FactCases();BudgetCases();if(argc==1)Large();}
 std::printf("Recovery material policy: %u cases, %u checks, %u failures; actual policy/native producers/SDK CRC; NOT HIL\n",cases,checks,failures);
 return failures?1:0;
}
