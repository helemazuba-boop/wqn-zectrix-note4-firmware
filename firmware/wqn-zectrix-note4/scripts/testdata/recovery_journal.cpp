// Reuse only host ports/legacy codec constructors from the source fixture.
// The new tests execute actual bounded journal code and frozen native scanners.
#define main RecoverySourceUnusedMain
#include "recovery_session_source.cpp"
#undef main
#include "runtime/recovery_journal.h"
#include "journal_native_oracle.h"

void J(bool good,const char* message) {
 ++checks;if(!good){++failures;std::printf("FAIL bounded-journal: [%s] %s\n",label.c_str(),message);}
}
using Domain=RecoveryJournalDomain;
using Group=RecoveryJournalGroup;
size_t RowSize(){return word?kRecoveryWordRecordBytes:kRecoveryNoteRecordBytes;}
void PutFile(const std::string& path,const Bytes& raw){std::ofstream f(path,std::ios::binary);f.write(reinterpret_cast<const char*>(raw.data()),raw.size());if(!f)std::abort();}
Bytes Row(unsigned number,unsigned kind,unsigned mode,unsigned sequence,unsigned next,unsigned action=0,unsigned reason=3,bool other=false,bool ack_metadata=false){
 const std::string id="journal-request-"+std::to_string(100000+number);
 if(word){DurableWordObservation o;o.request_id=id;
  if(kind==1||ack_metadata){o.session_id=other?"22222222-2222-2222-2222-222222222222":sid;o.item_id="44444444-4444-4444-4444-444444444444";o.occurred_at="2026-11-14T01:02:03Z";o.mode=static_cast<protocol::word_study_v1::Mode>(mode);o.sequence=sequence;o.next_position=next;o.next_phase=static_cast<WordPresentationPhase>(number%2);o.action=static_cast<protocol::word_study_v1::ObservationAction>(action%6);}
  return NativeWordRecord(o,kind,reason);
 }
 DurableNoteObservation o;o.request_id=id;
 if(kind==1||ack_metadata){o.session_id=other?"22222222-2222-2222-2222-222222222222":sid;o.item_id="44444444-4444-4444-4444-444444444444";o.occurred_at="2026-11-14T01:02:"+(number%2?std::string("03Z"):std::string("04Z"));o.mode=static_cast<protocol::note_study_v1::Mode>(mode);o.sequence=sequence;o.next_sequence=sequence+1;o.next_position=next;o.action=static_cast<protocol::note_study_v1::ObservationAction>(action%4);}
 return NativeNoteRecord(o,kind,reason);
}
void Append(Bytes& bytes,const Bytes& row){bytes.insert(bytes.end(),row.begin(),row.end());}
void Recrc(Bytes& bytes){const auto crc=esp_rom_crc32_le(UINT32_MAX,bytes.data(),bytes.size()-4)^UINT32_MAX;std::memcpy(bytes.data()+bytes.size()-4,&crc,4);}
esp_err_t FeedAll(RecoveryJournal& journal,const Bytes& rows){
 auto e=journal.Begin(word?Domain::kWord:Domain::kNote,rows.size()/RowSize());if(e!=ESP_OK)return e;
 for(size_t offset=0;offset<rows.size();offset+=RowSize()){e=journal.Feed(rows.data()+offset,std::min(RowSize(),rows.size()-offset));if(e!=ESP_OK)return e;}
 return journal.Finish();
}
void Decode(const Bytes& source,BoundedWordSessionOwner& w,BoundedNoteSessionOwner& n){
 if(word){w.reset(static_cast<BoundedWordSession*>(std::malloc(sizeof(BoundedWordSession))));if(DecodeBoundedRetainedWordSessionBytes(source.data(),source.size(),w.get())!=ESP_OK)std::abort();}
 else{n.reset(static_cast<BoundedNoteSession*>(std::malloc(sizeof(BoundedNoteSession))));if(DecodeBoundedRetainedNoteSessionBytes(source.data(),source.size(),n.get())!=ESP_OK)std::abort();}
}
void Parity(const Bytes& rows,unsigned mode,const std::string& path,const Bytes& source={}){
 ++cases;const auto bytes=source.empty()?Good(mode,3):source;PutFile(path,rows);
 PersistedWordSession w;PersistedNoteSession n;
 if(word){if(DecodeRetainedWordSessionBytes(bytes.data(),bytes.size(),&w)!=ESP_OK)std::abort();}
 else{if(DecodeRetainedNoteSessionBytes(bytes.data(),bytes.size(),&n)!=ESP_OK)std::abort();}
 JournalOracle oracle;const auto native=word?NativeWordJournal(path.c_str(),&w,&oracle):NativeNoteJournal(path.c_str(),&n,&oracle);
 RecoveryJournal journal;standard_allocations=0;measuring=true;const auto actual=FeedAll(journal,rows);measuring=false;
 J(standard_allocations==0,"scanner performs zero standard C++ allocations");
 J(actual==native,"frozen production scanner result parity");
 if(native!=ESP_OK || actual!=ESP_OK)return;
 const auto& s=journal.summary();J(s.records==oracle.records&&s.acknowledgements==oracle.acks&&s.suspensions==oracle.suspends,"native record and marker counts");
 J(s.orphan_acknowledgements==oracle.orphan_acks&&s.orphan_suspensions==oracle.orphan_suspends,"native orphan counts");
 for(unsigned g=0;g<3;++g){const auto count=g==0?s.pending:(g==1?s.acknowledged:s.suspended);J(count==oracle.groups[g].size(),"partition size parity");
  for(size_t at=0;at<std::min(count,oracle.groups[g].size());++at){const auto* r=journal.record(static_cast<Group>(g),at);J(r&&r->raw==oracle.groups[g][at],"complete native observation bytes and order parity");}
 }
 for(size_t at=0;at<oracle.reasons.size();++at)J(journal.suspend_reason(at)==oracle.reasons[at],"first suspend reason preserved");
 BoundedWordSessionOwner bw;BoundedNoteSessionOwner bn;Decode(bytes,bw,bn);Decode(bytes,word_output,note_output);
 const auto before=EncodeOutput();const void* prior=word?static_cast<void*>(word_output.get()):static_cast<void*>(note_output.get());
 RecoveryJournalReplayProof proof;standard_allocations=0;measuring=true;
 const auto replay=word?ReplayRecoveryWordJournal(journal,*bw,{1000,nullptr,nullptr},&word_output,&proof):ReplayRecoveryNoteJournal(journal,*bn,{1000,nullptr,nullptr},&note_output,&proof);measuring=false;
 J(standard_allocations==0,"replay performs zero standard C++ allocations");
 J(replay==(oracle.covered?ESP_OK:ESP_ERR_INVALID_STATE),"native coverage determines publishable replay");
 if(replay==ESP_OK){J(proof.native_replay_complete&&proof.all_groups_covered&&proof.changed==oracle.changed,"native change and coverage proof");J(EncodeOutput()==(word?EncodeWordForTest(w):EncodeNoteForTest(n)),"every encoded checkpoint byte matches frozen native replay");}
 else{J(!proof.native_replay_complete&&!proof.all_groups_covered,"failed replay never authorizes consumption");J(EncodeOutput()==before&&(word?static_cast<void*>(word_output.get()):static_cast<void*>(note_output.get()))==prior,"failed replay leaves prior owner and bytes intact");}
}
void Matrix(unsigned mode,const std::string& path){
 label=(word?"word-":"note-")+std::to_string(mode)+"/empty";Parity({},mode,path);
 // Deterministic varied lifecycle order, sequence, phase, cursor and pin cases.
 uint32_t random=mode+17;auto next=[&](){random=random*1664525U+1013904223U;return random;};
 for(unsigned trial=0;trial<48;++trial){
  label=(word?"word-":"note-")+std::to_string(mode)+"/native-"+std::to_string(trial);
  Bytes rows;
  for(unsigned i=0;i<14;++i){auto row=Row(i,1,mode,next()%25,next()%6,next(),i,i%7==0);Append(rows,row);
   const auto disposition=next()%5;
   if(disposition==0)Append(rows,row); // Identical pending duplicate.
   if(disposition==1){Append(rows,Row(i,2,mode,0,0));Append(rows,Row(i,2,mode,0,0));}
   if(disposition==2){Append(rows,Row(i,3,mode,0,0,0,i));Append(rows,Row(i,3,mode,0,0,0,i+1));}
   if(disposition==3){Append(rows,Row(i,3,mode,0,0));Append(rows,Row(i,2,mode,0,0));}
   if(disposition==4){Append(rows,Row(i,2,mode,0,0));Append(rows,row);}
  }
  Append(rows,Row(100,2,mode,0,0));Append(rows,Row(101,3,mode,0,0));Parity(rows,mode,path);
 }
 label="live-builder-numeric-ACKs";
 auto live=Row(3,1,mode,7,2,1);Append(live,Row(3,2,mode,7,2,1,0,false,true));Parity(live,mode,path);
 label="conflicting-pending-payload";Bytes rows=Row(0,1,mode,1,1);Append(rows,Row(0,1,mode,2,2));Parity(rows,mode,path);
 label="future-or-crc";auto row=Row(0,1,mode,1,1);
 for(size_t at:{size_t(0),size_t(7),size_t(8),row.size()-1}){auto bad=row;bad[at]=255;if(at>=6&&at<row.size()-4)Recrc(bad);Parity(bad,mode,path);}
}
void Held(const Bytes& row,esp_err_t error,const char* name){
 ++cases;label=name;RecoveryJournal journal;standard_allocations=0;measuring=true;const auto got=FeedAll(journal,row);measuring=false;
 J(got==error,"noncanonical or future bytes stay held");J(!journal.complete(),"held input cannot become complete");J(standard_allocations==0,"rejected input performs zero standard C++ allocations");
 J(journal.Finish()==got,"failure is sticky through Finish");
}
void FailureCases(const std::string& path){
 auto row=Row(1,1,0,1,1);
 for(size_t at:word?std::vector<size_t>{10,11,24+30,89}:std::vector<size_t>{9,30+30,95}){auto bad=row;bad[at]=(at==(word?89:95)?0:1);Recrc(bad);Held(bad,ESP_ERR_INVALID_STATE,"reserved-or-hidden-padding");}
 auto marker=Row(1,2,0,0,0);marker[word?10:9]=1;Recrc(marker);Held(marker,ESP_ERR_INVALID_STATE,"marker-unmodeled-bytes");
 marker=Row(1,2,0,0,0);marker[word?89:95]=1;Recrc(marker);Held(marker,ESP_ERR_INVALID_STATE,"marker-hidden-session");
 marker=Row(1,2,0,0,0);marker[7]=255;Recrc(marker);Held(marker,ESP_ERR_INVALID_STATE,"marker-unknown-action");
 auto future=row;future[4]=2;Recrc(future);Held(future,ESP_ERR_INVALID_STATE,"future-version");
 future=row;future[6]=4;Recrc(future);Held(future,ESP_ERR_INVALID_STATE,"future-kind");
 label="truncated-record";RecoveryJournal journal;J(journal.Begin(word?Domain::kWord:Domain::kNote,1)==ESP_OK,"declare one complete row");J(journal.Feed(row.data(),row.size()-1)==ESP_ERR_INVALID_SIZE&&!journal.complete(),"partial row held");
 J(journal.Feed(row.data(),row.size())==ESP_ERR_INVALID_SIZE,"failed feed cannot resume");
 label="capacity-and-terminal";J(journal.Begin(word?Domain::kWord:Domain::kNote,0)==ESP_OK&&journal.Finish()==ESP_OK,"zero records need no allocation");J(journal.Feed(row.data(),row.size())==ESP_ERR_INVALID_STATE&&!journal.complete(),"extra row invalidates terminal");
 J(journal.Begin(word?Domain::kWord:Domain::kNote,kRecoveryJournalMaxRecords+1)==ESP_ERR_INVALID_ARG,"record count limit checked before allocation");
 J(journal.Begin(static_cast<Domain>(0),1)==ESP_ERR_INVALID_ARG,"unknown domain rejected");
 label="workspace-oom";fail_allocation=allocations+1;standard_allocations=0;measuring=true;auto e=journal.Begin(word?Domain::kWord:Domain::kNote,1);measuring=false;fail_allocation=0;
 J(e==ESP_ERR_NO_MEM&&!journal.complete()&&standard_allocations==0,"checked workspace failure returns NO_MEM without abort");
 J(FeedAll(journal,row)==ESP_OK,"explicit fresh boundary recovers after failed allocation");
 BoundedWordSessionOwner bw;BoundedNoteSessionOwner bn;const auto bytes=Good(0,3);Decode(bytes,bw,bn);Decode(bytes,word_output,note_output);const auto before=EncodeOutput();
 const void* prior=word?static_cast<void*>(word_output.get()):static_cast<void*>(note_output.get());
 label="replay-model-oom";RecoveryJournalReplayProof proof;fail_allocation=allocations+1;measuring=true;e=word?ReplayRecoveryWordJournal(journal,*bw,{1000,nullptr,nullptr},&word_output,&proof):ReplayRecoveryNoteJournal(journal,*bn,{1000,nullptr,nullptr},&note_output,&proof);measuring=false;fail_allocation=0;
 J(e==ESP_ERR_NO_MEM&&!proof.native_replay_complete,"checked replay allocation failure");J(before==EncodeOutput()&&(word?static_cast<void*>(word_output.get()):static_cast<void*>(note_output.get()))==prior,"failed replay retains prior output object");
 // Observe the actual frozen native journal allocator's failure in a child.
 PutFile(path,row);void* shared=mmap(nullptr,4096,PROT_READ|PROT_WRITE,MAP_SHARED|MAP_ANONYMOUS,-1,0);if(shared==MAP_FAILED)std::abort();failure_marker=static_cast<volatile unsigned*>(shared);*failure_marker=0;
 const pid_t pid=fork();if(pid<0)std::abort();
 if(pid==0){const rlimit limit={0,0};setrlimit(RLIMIT_CORE,&limit);legacy_psram_failure=true;PersistedWordSession w;PersistedNoteSession n;JournalOracle oracle;if(word)NativeWordJournal(path.c_str(),&w,&oracle);else NativeNoteJournal(path.c_str(),&n,&oracle);_exit(99);}
 int status=0;if(waitpid(pid,&status,0)!=pid)std::abort();J(*failure_marker==1&&WIFSIGNALED(status)&&WTERMSIG(status)==SIGABRT,"native journal real allocator abort witnessed in child");failure_marker=nullptr;munmap(shared,4096);
}
struct ReplayTestContext {
 RecoveryJournal* journal=nullptr;BoundedWordSession* w=nullptr;BoundedNoteSession* n=nullptr;
 RecoveryJournalReplayBudget* budget=nullptr;RecoveryJournalReplayProof proof;
 std::string action;unsigned ticks=0,stop_at=0;bool inside=false;
};
esp_err_t ReplayCall(ReplayTestContext& c){return word?ReplayRecoveryWordJournal(*c.journal,*c.w,*c.budget,&word_output,&c.proof):ReplayRecoveryNoteJournal(*c.journal,*c.n,*c.budget,&note_output,&c.proof);}
bool ReplayCancel(void* raw){
 auto& c=*static_cast<ReplayTestContext*>(raw);++c.ticks;
 if(c.action=="borrow"&&c.ticks==1)c.budget->deadline_us=1;
 if(c.action=="reentry"&&c.ticks==1&&!c.inside){c.inside=true;const auto before=c.proof;
  J(ReplayCall(c)==ESP_ERR_INVALID_STATE,"recursive replay rejected");
  J(c.proof.error==before.error&&c.proof.native_replay_complete==before.native_replay_complete&&c.proof.changed==before.changed,"recursive replay leaves active proof untouched");c.inside=false;}
 if(c.ticks!=c.stop_at)return false;
 if(c.action=="deadline")now=2000;
 return c.action=="cancel";
}
void BudgetCases(const std::string& path){
 Bytes rows;for(unsigned i=0;i<640;++i){Append(rows,Row(i,1,0,i,1));Append(rows,Row(i,2,0,0,0));}
 RecoveryJournal journal;if(FeedAll(journal,rows)!=ESP_OK)std::abort();const auto source=Good(0,500);
 BoundedWordSessionOwner bw;BoundedNoteSessionOwner bn;Decode(source,bw,bn);
 for(const auto& action:std::vector<std::string>{"cancel","deadline","borrow","reentry"})for(unsigned stop_at:{1U,2U,3U,8U,15U,22U}){
  ++cases;label=(word?"word-budget/":"note-budget/")+action+std::to_string(stop_at);Decode(source,word_output,note_output);const auto before=EncodeOutput();
  now=10;ReplayTestContext context;context.journal=&journal;context.w=bw.get();context.n=bn.get();context.action=action;context.stop_at=stop_at;
  RecoveryJournalReplayBudget b{1000,ReplayCancel,&context};context.budget=&b;
  standard_allocations=0;measuring=true;const auto e=ReplayCall(context);measuring=false;
  const esp_err_t expected=action=="cancel"?ESP_ERR_INVALID_STATE:(action=="deadline"?ESP_ERR_TIMEOUT:ESP_OK);
  J(e==expected,"cooperative replay cancellation/deadline and copied budget");J(standard_allocations==0,"budget/reentry adds no standard C++ allocation");
  if(expected!=ESP_OK){J(context.ticks==stop_at&&!context.proof.native_replay_complete&&!context.proof.changed,"each bounded loop budget point exercised");J(EncodeOutput()==before,"cancelled replay retains prior checkpoint");}
 }
 now=10;
 // The legacy codec carries full uint64 fields; do not silently narrow them.
 label="rich-uint64-and-pins";Parity(Row(1,1,0,1,1),0,path,Rich(0));
 // A crafted max sequence must not wrap a recovered checkpoint back to zero.
 auto maximum=Row(1,1,0,1,1);std::memset(maximum.data()+(word?12:10),255,8);Recrc(maximum);
 if(FeedAll(journal,maximum)!=ESP_OK)std::abort();
 Decode(source,word_output,note_output);const auto before=EncodeOutput();
 RecoveryJournalReplayProof proof;const auto e=word?ReplayRecoveryWordJournal(journal,*bw,{1000,nullptr,nullptr},&word_output,&proof):ReplayRecoveryNoteJournal(journal,*bn,{1000,nullptr,nullptr},&note_output,&proof);
 J(e==ESP_ERR_INVALID_STATE&&!proof.native_replay_complete&&EncodeOutput()==before,"sequence overflow stays held without checkpoint wrap");
}
#ifndef WQN_RECOVERY_JOURNAL_HELPERS_ONLY
int main(int argc,char** argv){
 if(argc!=2)return 2;
 const std::string path=std::string(argv[1])+"/journal";
 for(unsigned domain=0;domain<2;++domain){word=domain==0;fault.clear();allocations=fail_allocation=0;
  for(unsigned mode=0;mode<(word?7:2);++mode)Matrix(mode,path);
  FailureCases(path);
  BudgetCases(path);
  label="largest-profile-16448-rows";Bytes rows;
  for(unsigned i=0;i<8192;++i){Append(rows,Row(i,1,0,i,1));Append(rows,Row(i,2,0,0,0));}
  for(unsigned i=0;i<64;++i)Append(rows,Row(20000+i,2,0,0,0));
  Parity(rows,0,path);
 }
 std::printf("Recovery bounded journal: %u cases, %u checks, %u failures; frozen native oracle/SDK; NOT HIL\n",cases,checks,failures);
 return failures?1:0;
}

#endif
