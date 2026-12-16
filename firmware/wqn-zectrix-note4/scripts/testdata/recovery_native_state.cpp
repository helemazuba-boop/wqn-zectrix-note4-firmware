#define main UnusedSourceMain
#define Run UnusedSourceRun
#define Good LegacySourceGood
#include "source_ports.cpp"
#undef Good
#undef Run
#undef main
#include "runtime/recovery_native_state.h"
#include "journal_native_oracle.h"

// The source-reader oracle deliberately accepts wider native values. This
// joint fixture supplies actual repair-policy shapes without changing it.
Bytes Good(unsigned mode,unsigned count=1){
 const auto raw=LegacySourceGood(mode,count);
 if(word){PersistedWordSession s;
  if(DecodeRetainedWordSessionBytes(raw.data(),raw.size(),&s)!=ESP_OK)std::abort();
  s.remote.ordering=static_cast<protocol::word_study_v1::Ordering>(mode);
  s.remote.purpose=mode==2?protocol::word_study_v1::Purpose::kLookup:protocol::word_study_v1::Purpose::kStudy;
  StoredWordPackSnapshot pin;std::strcpy(pin.deck_id,s.remote.deck_ids[0].value);pin.pack_revision=1;std::memset(pin.sha256,'a',64);s.remote.snapshot.push_back(pin);
  for(unsigned i=1;i<count;++i)std::snprintf(s.remote.items[i].item_id,37,"44444444-4444-4444-4444-%012x",i);
  return EncodeWordForTest(s);
 }
 PersistedNoteSession s;
 if(DecodeRetainedNoteSessionBytes(raw.data(),raw.size(),&s)!=ESP_OK)std::abort();
 s.remote.ordering=static_cast<protocol::note_study_v1::Ordering>(mode);
 StoredNotePackSnapshot pin;std::strcpy(pin.notebook_id,s.remote.notebook_id.c_str());pin.pack_revision=1;std::memset(pin.sha256,'a',64);s.remote.snapshot.push_back(pin);
 for(unsigned i=1;i<count;++i)std::snprintf(s.remote.items[i].item_id,37,"44444444-4444-4444-4444-%012x",i);
 return EncodeNoteForTest(s);
}

RecoveryNativeStateRequest nr;
RecoveryNativeStateOwner no;
RecoveryNativeStateProof np;
StorageRecoveryDomainContext nc;
WordRecoveryNvsSnapshot wc;
std::string fault_path,stage;
unsigned context_calls=0,word_calls=0,callback_calls=0,recursive_depth=0;
void N(bool good,const char* message){++checks;if(!good){++failures;std::printf("FAIL native-state: [%s] %s\n",label.c_str(),message);}}
esp_err_t NativeCall(){return ReadRecoveryNativeStateOnOwner(nr,budget,&no,&np);}
void NativeReenter(){
 if(recursive_depth)return;
 ++recursive_depth;const auto before=np;auto* prior=no.get();
 N(NativeCall()==ESP_ERR_INVALID_STATE,"joint recursive call rejected");
 N(no.get()==prior&&np.error==before.error&&np.native_state_complete==before.native_state_complete&&np.contexts_rechecked==before.contexts_rechecked&&np.fingerprint==before.fingerprint,"recursive call preserves active owner and proof");
 --recursive_depth;
}
bool NativeCancel(void*){
 ++callback_calls;
 if(callback_calls==1){
  if(stage=="mutate-request"){nr.domain=static_cast<RecoveryJournalDomain>(9);nr.session.mode=255;nr.session.expected_bytes=0;nr.session.expected_sha256={};nr.journal.expected_sha256={};nr.journal.domain=static_cast<RecoveryJournalDomain>(9);}
  if(stage=="mutate-budget")budget.deadline_us=1;
  if(stage=="reentry")NativeReenter();
 }
 if(stage=="cancel-after-context"&&context_calls)cancelled=true;
 if(stage=="deadline-after-context"&&context_calls)now=2000;
 if(stage=="cancel-after-word"&&word_calls)cancelled=true;
 if(stage=="deadline-after-word"&&word_calls)now=2000;
 return cancelled;
}
namespace wqn {
esp_err_t InspectStorageRecoveryDomainContextOnOwner(bool include_word,StorageRecoveryDomainContext* out){
 ++context_calls;*out=nc;out->word_scope_requested=include_word;
 if(!include_word){out->default_deck_found=false;out->default_deck={};out->scope_generation_found=false;out->scope_generation=0;out->pending_marker_found=false;out->pending_marker_bytes=0;}
 if(stage=="context-error")return out->error=ESP_FAIL;
 if(stage=="context-incomplete")out->read_complete=false;
 if(context_calls==2){
  if(stage=="drift-token")out->pairing_binding[0]^=1;
  if(stage=="drift-default")out->default_deck[0]='9';
  if(stage=="drift-default-presence")out->default_deck_found=!out->default_deck_found;
  if(stage=="drift-scope")++out->scope_generation;
  if(stage=="drift-marker")out->pending_marker_found=true;
  if(stage=="late-context-error")return out->error=ESP_FAIL;
  if(stage=="late-deadline")now=2000;
  if(stage=="late-cancel")cancelled=true;
 }
 return ESP_OK;
}
esp_err_t InspectWordRecoveryNvsOnStorageOwner(WordRecoveryNvsSnapshot* out){
 ++word_calls;*out=wc;
 if(stage=="word-error")return ESP_FAIL;
 if(stage=="word-incomplete")out->read_complete=false;
 if(stage=="word-marker")out->pending_marker_found=true;
 if(stage=="word-generation")++out->committed_scope_generation;
 if(word_calls==2&&stage=="drift-word-cursor")out->cursors[0].bytes[0]^=1;
 return ESP_OK;
}
}
void PauseCursor(unsigned mode,bool paused,bool stale=false){
 std::array<uint8_t,52> raw{};const uint32_t magic=0x57435552;const uint16_t version=1,flags=paused?1:0;
 std::memcpy(raw.data(),&magic,4);std::memcpy(raw.data()+4,&version,2);std::memcpy(raw.data()+6,&flags,2);
 std::memcpy(raw.data()+8,stale?"22222222-2222-2222-2222-222222222222":sid,36);
 const uint32_t crc=esp_rom_crc32_le(UINT32_MAX,raw.data(),48)^UINT32_MAX;std::memcpy(raw.data()+48,&crc,4);
 auto& cursor=wc.cursors[mode];cursor={};cursor.found=true;cursor.error=ESP_OK;cursor.stored_bytes=cursor.copied_bytes=raw.size();std::copy(raw.begin(),raw.end(),cursor.bytes.begin());
}
Bytes Fact(unsigned sequence,unsigned position,unsigned mode=0,unsigned kind=1,bool other=false){
 if(word){DurableWordObservation o;o.request_id="native-state-request-0001";
  if(kind==1){o.session_id=other?"22222222-2222-2222-2222-222222222222":sid;o.item_id="44444444-4444-4444-4444-444444444444";o.occurred_at="2026-11-14T01:02:03Z";o.mode=static_cast<protocol::word_study_v1::Mode>(mode);o.sequence=sequence;o.next_position=position;o.next_phase=WordPresentationPhase::kBack;}
  return NativeWordRecord(o,kind,5);
 }
 DurableNoteObservation o;o.request_id="native-state-request-0001";
 if(kind==1){o.session_id=other?"22222222-2222-2222-2222-222222222222":sid;o.item_id="44444444-4444-4444-4444-444444444444";o.occurred_at="2026-11-14T01:02:03Z";o.mode=static_cast<protocol::note_study_v1::Mode>(mode);o.sequence=sequence;o.next_sequence=sequence+1;o.next_position=position;o.action=protocol::note_study_v1::ObservationAction::kOpened;}
 return NativeNoteRecord(o,kind,5);
}
void Init(unsigned mode=0,bool session_backup=false,bool journal_backup=false){
 N(handles.empty(),"previous joint call closed all descriptors");files.clear();word_output.reset();note_output.reset();
 auto bytes=Good(mode,1);
 primary=word?RetainedWordSessionPath(static_cast<protocol::word_study_v1::Mode>(mode),false):RetainedNoteSessionPath(false);
 backup=word?RetainedWordSessionPath(static_cast<protocol::word_study_v1::Mode>(mode),true):RetainedNoteSessionPath(true);
 files[primary]=bytes;files[backup]=bytes;
 const auto rows=Fact(0,1,mode);files[word?"/storage/wout.v1":"/storage/nout.v1"]=rows;files[word?"/storage/wout.bak":"/storage/nout.bak"]=rows;
 if(session_backup)files[primary][0]^=1;
 if(journal_backup)files[word?"/storage/wout.v1":"/storage/nout.v1"][0]^=1;
 nr={};nr.domain=word?RecoveryJournalDomain::kWord:RecoveryJournalDomain::kNote;
 nr.session={static_cast<uint8_t>(mode),session_backup,static_cast<uint32_t>(bytes.size()),Digest(bytes)};
 nr.journal={nr.domain,journal_backup?RecoveryJournalCopyRole::kBackup:RecoveryJournalCopyRole::kPrimary,
             static_cast<uint32_t>(rows.size()),Digest(rows)};
 nc={};nc.error=ESP_OK;nc.read_complete=nc.namespace_found=nc.default_deck_found=nc.scope_generation_found=nc.pairing_binding_found=true;
 std::strcpy(nc.default_deck.data(),"33333333-3333-3333-3333-333333333333");nc.scope_generation=7;nc.pairing_binding.fill(0x34);
 wc={};wc.error=wc.namespace_error=wc.scope_error=wc.pending_marker_error=ESP_OK;wc.read_complete=wc.namespace_found=wc.scope_found=true;wc.committed_scope_generation=7;
 for(unsigned i=0;i<7;++i)PauseCursor(i,true);
 stage.clear();fault.clear();fault_path.clear();target="P";owner=mounted=recovery=true;preservation=temp_lease=pack_lease=cancelled=false;generation=3;now=10;mutated=nested=false;
 context_calls=word_calls=callback_calls=recursive_depth=0;opens=backup_opens=closes=reads=hash_calls=fail_hash=allocations=fail_allocation=standard_allocations=0;
 budget={1000,NativeCancel,nullptr};np={};np.native_state_complete=true;np.fingerprint.fill(99);
}
Bytes StateBytes(){
 Bytes bytes;if(!no)return bytes;
 const auto append=[&](const void* p,size_t n){const auto* b=static_cast<const uint8_t*>(p);bytes.insert(bytes.end(),b,b+n);};
 if(no->word)append(no->word.get(),sizeof(*no->word));
 if(no->note)append(no->note.get(),sizeof(*no->note));
 const auto& summary=no->journal.summary();
 for(unsigned group=0;group<3;++group){const size_t count=group==0?summary.pending:(group==1?summary.acknowledged:summary.suspended);
  for(size_t i=0;i<count;++i){const auto* row=no->journal.record(static_cast<RecoveryJournalGroup>(group),i);append(row->raw.data(),row->raw.size());}}
 return bytes;
}
void Run(esp_err_t expected){
 ++cases;const auto before=files;auto* prior=no.get();
 const auto old_bytes=StateBytes();
 measuring=true;const auto error=NativeCall();measuring=false;
 if(error!=expected)std::printf("DETAIL native-state: got=%d expected=%d context=%u word=%u allocations=%u\n",error,expected,context_calls,word_calls,allocations);
 N(error==expected&&np.error==error,"exact joint result and proof error");
 N(files==before&&handles.empty()&&closes==opens,"all originals preserved, every successful open closed");
 N(standard_allocations==0,"joint sources/context/replay perform zero application standard C++ allocations");
 if(expected==ESP_OK){
  N(np.native_state_complete&&np.contexts_rechecked&&no&&context_calls==2,"complete state requires repeat context observation");
  if(no){N(no->session_source.source_bytes_decoded&&no->journal_source.source_bytes_decoded&&no->replay.native_replay_complete&&no->replay.all_groups_covered&&no->material_policy.session_policy_complete&&no->material_policy.observation_policy_complete,"all native and policy stages complete");N(bool(no->word)==word&&bool(no->note)!=word,"only the selected domain model is owned");}
  N(word?word_calls==2:word_calls==0,"Word context derived from actual source; Note independent");
  if(no){
   N(bool(no->checkpoint_word_source)==(word&&nr.retain_checkpoint_source) &&
     bool(no->checkpoint_note_source)==(!word&&nr.retain_checkpoint_source),"only a requested checkpoint replay retains the original model");
  }
 }else{
  N(!np.native_state_complete&&!np.contexts_rechecked&&np.fingerprint==std::array<uint8_t,32>{},"failure publishes no complete proof or fingerprint");
  N(no.get()==prior&&StateBytes()==old_bytes,"failure retains previous owner, complete model and journal bytes");
 }
}
void Matrix(){
 for(unsigned mode=0;mode<(word?7:2);++mode){
  label="native-mode-"+std::to_string(mode);Init(mode);Run(ESP_OK);
  N((word?no->word->remote.next_sequence:no->note->remote.next_sequence)==1,"journal replay reaches native sequence");
  if(word){N(no->word->paused,"pause overlay applied after terminal native replay");N(std::strcmp(no->word_context.observed_cursor_session_id.data(),sid)==0,"binding taken from decoded original SID");}
  else N(std::strcmp(no->note->remote.items[0].last_opened_at,"2026-11-14T01:02:03Z")==0,"Note latest-opened pin replayed");
 }
 label="stable-fingerprint";Init();Run(ESP_OK);const auto stable=np.fingerprint;Init();Run(ESP_OK);N(np.fingerprint==stable,"same original bytes/context yield identical fieldwise fingerprint");
 label="retain-pre-replay-checkpoint";Init();nr.retain_checkpoint_source=true;Run(ESP_OK);
 N(np.fingerprint==stable,"retaining a checkpoint source does not change its fingerprint");
 if(word){
  const auto& disk=files[primary];
  N(no->checkpoint_word_source && no->checkpoint_word_source->remote.next_sequence==0 &&
    no->word->remote.next_sequence==1 && no->word->paused &&
    MatchBoundedRetainedWordSessionBytes(disk.data(),disk.size(),*no->checkpoint_word_source)==ESP_OK,
    "Word source retains exact disk bytes before journal replay and NVS pause overlay");
 }else{
  N(no->checkpoint_note_source && no->checkpoint_note_source->remote.next_sequence==0 &&
    no->note->remote.next_sequence==1 &&
    std::strcmp(no->checkpoint_note_source->remote.items[0].last_opened_at,no->note->remote.items[0].last_opened_at)!=0,
    "Note source retains sequence and last-opened time before journal replay");
 }
 for(unsigned backup_mask=1;backup_mask<4;++backup_mask){
  label="explicit-backup-"+std::to_string(backup_mask);Init(0,backup_mask&1,backup_mask&2);Run(ESP_OK);
  const auto first=np.fingerprint;Init(0,backup_mask&1,backup_mask&2);
  if(backup_mask&1)files[primary][1]^=1;else files[word?"/storage/wout.v1":"/storage/nout.v1"][1]^=1;
  Run(ESP_OK);N(np.fingerprint!=first,"different corrupt primary is retained in fingerprint even with same selected backup");
 }
 for(const auto* which:{"mutate-request","mutate-budget","reentry"}){label=which;Init();stage=which;Run(ESP_OK);}
 for(const auto* which:{"context-error","context-incomplete","cancel-after-context","deadline-after-context","drift-token","late-context-error","late-deadline","late-cancel"}){
  label=which;Init();stage=which;Run(std::strstr(which,"deadline")?ESP_ERR_TIMEOUT:(std::strstr(which,"error")?ESP_FAIL:ESP_ERR_INVALID_STATE));
 }
 for(const auto* which:{"namespace-absent","pairing-absent","scope-absent","scope-wide","pending-marker","generation-mismatch"}){
  if(!word&&std::strcmp(which,"namespace-absent")&&std::strcmp(which,"pairing-absent"))continue;
  label=which;Init();
  if(label=="namespace-absent")nc.namespace_found=false;
  if(label=="pairing-absent")nc.pairing_binding_found=false;
  if(label=="scope-absent")nc.scope_generation_found=false;
  if(label=="scope-wide")nc.scope_generation=UINT64_C(1)<<32;
  if(label=="pending-marker")nc.pending_marker_found=true;
  if(label=="generation-mismatch")++nc.scope_generation;
  Run(ESP_ERR_INVALID_STATE);
 }
 if(word){
  for(const uint32_t value:{0U,UINT32_MAX}){
   label="source-generation-"+std::to_string(value);Init();PersistedWordSession source;
   if(DecodeRetainedWordSessionBytes(files[primary].data(),files[primary].size(),&source)!=ESP_OK)std::abort();
   source.deck_scope_generation=value;const auto raw=EncodeWordForTest(source);files[primary]=files[backup]=raw;nr.session.expected_bytes=raw.size();nr.session.expected_sha256=Digest(raw);nc.scope_generation=wc.committed_scope_generation=value;Run(ESP_OK);
   N(no->word->deck_scope_generation==value,"source generation including actual zero retained");
  }
  label="unpaused";Init();PauseCursor(0,false);Run(ESP_OK);N(!no->word->paused,"authoritative unpaused cursor applied");
  label="stale-pause";Init();PauseCursor(0,true,true);Run(ESP_OK);N(!no->word->paused,"stale cursor cannot overwrite native terminal pause");
  for(const auto* which:{"word-error","word-incomplete","word-marker","word-generation","drift-default","drift-default-presence","drift-scope","drift-marker","drift-word-cursor","cancel-after-word","deadline-after-word"}){
   label=which;Init();stage=which;Run(std::strstr(which,"deadline")?ESP_ERR_TIMEOUT:(label=="word-error"?ESP_FAIL:(label=="drift-word-cursor"?ESP_ERR_INVALID_CRC:ESP_ERR_INVALID_STATE)));
  }
 }else{
  label="note-ignores-word-state";Init();nc.scope_generation=UINT64_MAX;nc.scope_generation_found=false;nc.pending_marker_found=true;wc.read_complete=false;Run(ESP_OK);
 }
 label="empty-journal";Init();files[word?"/storage/wout.v1":"/storage/nout.v1"]={};nr.journal.expected_bytes=0;nr.journal.expected_sha256=Digest({});Run(ESP_OK);
 for(const auto* which:{"wrong-session-hash","wrong-journal-hash","partial-journal","journal-io","session-io","missing-session","missing-journal","owner","schema","boot","preservation","mount","temp-lease","pack-lease","cancel","deadline","no-deadline","domain","journal-domain"}){
  label=which;Init();auto expected=ESP_ERR_INVALID_STATE;
  if(label=="wrong-session-hash"){nr.session.expected_sha256={};expected=ESP_ERR_INVALID_CRC;}
  if(label=="wrong-journal-hash"){nr.journal.expected_sha256={};expected=ESP_ERR_INVALID_CRC;}
  if(label=="partial-journal"){auto& b=files[word?"/storage/wout.v1":"/storage/nout.v1"];b.push_back(1);nr.journal.expected_bytes=b.size();nr.journal.expected_sha256=Digest(b);expected=ESP_ERR_INVALID_SIZE;}
  if(label=="journal-io"||label=="session-io"){fault="read-error";fault_path=label=="journal-io"?(word?"/storage/wout.v1":"/storage/nout.v1"):primary;expected=ESP_FAIL;}
  if(label=="missing-session"){files.erase(primary);expected=ESP_ERR_NOT_FOUND;}
  if(label=="missing-journal"){files.erase(word?"/storage/wout.v1":"/storage/nout.v1");expected=ESP_ERR_NOT_FOUND;}
  if(label=="owner")owner=false;
  if(label=="schema")generation=4;
  if(label=="boot")recovery=false;
  if(label=="preservation")preservation=true;
  if(label=="mount")mounted=false;
  if(label=="temp-lease")temp_lease=true;
  if(label=="pack-lease")pack_lease=true;
  if(label=="cancel")cancelled=true;
  if(label=="deadline"){now=2000;expected=ESP_ERR_TIMEOUT;}
  if(label=="no-deadline"){budget.deadline_us=0;expected=ESP_ERR_INVALID_ARG;}
  if(label=="domain"){nr.domain=static_cast<RecoveryJournalDomain>(9);expected=ESP_ERR_INVALID_ARG;}
  if(label=="journal-domain"){nr.journal.domain=word?RecoveryJournalDomain::kNote:RecoveryJournalDomain::kWord;expected=ESP_ERR_INVALID_ARG;}
  Run(expected);
 }
 label="policy-hidden-reuse-conflict";Init();auto conflicting=Fact(0,1);const auto ack=Fact(0,0,0,2);
 conflicting.insert(conflicting.end(),ack.begin(),ack.end());const auto reused=Fact(1,1);conflicting.insert(conflicting.end(),reused.begin(),reused.end());conflicting.insert(conflicting.end(),ack.begin(),ack.end());
 files[word?"/storage/wout.v1":"/storage/nout.v1"]=conflicting;nr.journal.expected_bytes=conflicting.size();nr.journal.expected_sha256=Digest(conflicting);Run(ESP_ERR_INVALID_STATE);
 label="policy-unsafe-source-progress";Init();Bytes unsupported;
 if(word){PersistedWordSession source;if(DecodeRetainedWordSessionBytes(files[primary].data(),files[primary].size(),&source)!=ESP_OK)std::abort();source.remote.progress_revision=UINT64_MAX;unsupported=EncodeWordForTest(source);}
 else{PersistedNoteSession source;if(DecodeRetainedNoteSessionBytes(files[primary].data(),files[primary].size(),&source)!=ESP_OK)std::abort();source.remote.progress_revision=UINT64_MAX;unsupported=EncodeNoteForTest(source);}
 files[primary]=unsupported;nr.session.expected_bytes=unsupported.size();nr.session.expected_sha256=Digest(unsupported);Run(ESP_ERR_INVALID_RESPONSE);
 label="enumerate-allocations";Init();Run(ESP_OK);const auto count=allocations;
 for(unsigned n=1;n<=count;++n){label="checked-allocation-"+std::to_string(n);Init();fail_allocation=n;Run(ESP_ERR_NO_MEM);N(allocations>=n,"each real checked allocation fault reached");}
 label="enumerate-sha";Init();Run(ESP_OK);const auto hashes=hash_calls;
 for(unsigned n=1;n<=hashes;++n){label="sha-failure-"+std::to_string(n);Init();fail_hash=n;Run(ESP_FAIL);N(hash_calls>=n,"every real source/context/fingerprint SHA fault reached");}
}
#ifndef WQN_RECOVERY_NATIVE_STATE_HELPERS_ONLY
int main(int argc,char**){
 if(argc!=2)return 2;
 for(unsigned domain=0;domain<2;++domain){word=domain==0;Matrix();no.reset();}
 std::printf("Recovery native state: %u cases, %u checks, %u failures; production source/context/replay, NVS/VFS ports; NOT HIL\n",cases,checks,failures);
 return failures?1:0;
}

#endif
