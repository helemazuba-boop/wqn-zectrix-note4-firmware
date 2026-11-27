#include "@@LOCAL_FIXTURE@@"
#include "runtime/recovery_word_traversal.h"
namespace wqn {
Bytes NativeEligibilityEncode(const LocalWordEligibility&);
std::string NativeWordLocalSha256(const std::string&);
esp_err_t NativePrepareLocalWordSequence(const WordPackIndex&,const std::string&,uint32_t,const std::string&,const std::string&,uint32_t,LocalWordSessionDescriptor*,protocol::word_study_v1::Mode,const LocalWordEligibility*);
esp_err_t NativeBuildLocalWordInitialSession(const LocalWordSessionDescriptor&,uint32_t,PersistedWordSession*);
}
struct NativeItem {std::string id,word,normalized;int32_t sort=0;};
std::vector<std::vector<NativeItem>> corpus;
WordPackIndex native_index;
LocalWordEligibility native_eligibility;
RecoveryWordTraversalOptions traversal_options;
std::string eligibility_primary,eligibility_backup;
unsigned traversal_cases=0,source_first=0,source_position=0;
bool traversal_nested=false;
std::map<void*,size_t> measured_heap;
std::vector<size_t> measured_requests;
size_t measured_current=0,measured_peak=0;
void TrackHeap(void* p,size_t n){if(!p||!measuring)return;PortAllocations port;measured_heap[p]=n;measured_requests.push_back(n);measured_current+=n;measured_peak=std::max(measured_peak,measured_current);}
void TrackFree(void* p){PortAllocations port;const auto it=measured_heap.find(p);if(it!=measured_heap.end()){measured_current-=it->second;measured_heap.erase(it);}}
void T(bool okay,const char* why){++checks;if(!okay){++failures;std::printf("FAIL traversal-state: [%s] %s\n",label.c_str(),why);}}
std::string RoundPath(std::string id,bool bak=false){id.erase(std::remove(id.begin(),id.end(),'-'),id.end());return "/storage/we"+id.substr(0,24)+(bak?".bak":".v1");}
std::string CorpusPayload(size_t pack){
 const auto& p=pack_fixtures[pack];std::string raw="WQN_WORD_PACK_V2\n{\"deck_id\":\""+p.scope+"\",\"revision\":7,\"schema_version\":2,\"format\":\"jsonl\",\"compression\":\"none\",\"lexicon_type\":\"english_word\",\"entry_count\":"+std::to_string(corpus[pack].size())+"}\n";
 for(const auto& item:corpus[pack])raw+="{\"id\":\""+item.id+"\",\"deck_id\":\""+p.scope+"\",\"word\":\""+item.word+"\",\"normalized_word\":\""+item.normalized+"\",\"revision\":1,\"sort_index\":"+std::to_string(item.sort)+"}\n";
 return raw;
}
void PublishRound(bool backup=false){
 if(nr.session.mode!=5){traversal_options={};return;}
 const auto raw=NativeEligibilityEncode(native_eligibility);if(raw.empty())std::abort();
 eligibility_primary=RoundPath(native_eligibility.round_id);eligibility_backup=RoundPath(native_eligibility.round_id,true);
 files[eligibility_primary]=files[eligibility_backup]=raw;traversal_options={true,backup,static_cast<uint32_t>(raw.size()),Digest(raw)};
 if(backup)files[eligibility_primary].back()^=1;
}
void PublishCurrent(){
 PersistedWordSession current;if(NativeBuildLocalWordInitialSession(local_descriptor,32,&current)!=ESP_OK)std::abort();
 const auto& all=local_descriptor.session.remote.items;
 const size_t first=std::min<size_t>(source_first,all.size()-1),kept=std::min<size_t>(96,all.size()-first);
 current.remote.items.assign(all.begin()+first,all.begin()+first+kept);current.position=std::min<size_t>(source_position,kept);
 current.remote.cursor=std::to_string(first+kept);current.remote.has_more=first+kept<all.size();
 PublishSession(EncodeWordForTest(current));PublishDescriptor();
}
esp_err_t TraversalCall(){return ReadRecoveryWordTraversalStateOnOwner(nr,descriptor_pin,traversal_options,budget,&no,&np);}
bool TraversalCancel(void* context){
 if(callback_calls==0&&stage=="mutate-options"){traversal_options.has_eligibility_pin=!traversal_options.has_eligibility_pin;traversal_options.eligibility_bytes=0;traversal_options.eligibility_sha256={};}
 if(stage=="traversal-reentry"&&!traversal_nested){traversal_nested=true;const auto before=np;auto* old=no.get();
  T(TraversalCall()==ESP_ERR_INVALID_STATE,"joint traversal recursion refused");T(no.get()==old&&std::memcmp(&np,&before,sizeof(np))==0,"recursive joint proof and owner unchanged");NativeReenter();
 }
 return NativeCancel(context);
}
void TraversalInit(unsigned mode=0,std::vector<unsigned> counts={6,6},uint32_t start=0,int scope=-1,bool scoped_bitmap=false){
 word=true;ContentInit(mode);files.clear();pack_fixtures.clear();corpus.clear();native_index={};
 native_index.mounted=native_index.has_manifest=true;native_eligibility={};
 for(size_t p=0;p<counts.size();++p){
  PackFixture pack;char deck[37];std::snprintf(deck,37,"33333333-3333-3333-3333-%012x",unsigned(p));pack.scope=deck;pack.stem="p"+std::to_string(p);pack.items.clear();
  std::vector<NativeItem> words;
  for(unsigned i=0;i<counts[p];++i){char id[37];std::snprintf(id,37,"abcdefab-abcd-abcd-abcd-%012x",unsigned(p*20000+i));
   const char* text=std::array<const char*,6>{"Zulu","alpha","APPLE","apple","Beta","omega"}[i%6];
   std::string spelling=text;if(i+1==counts[p]&&p==0)for(char* c=id;*c;++c)if(*c>='a'&&*c<='f')*c-=32;
   words.push_back({id,spelling,"normalized",counts[p]>20?int32_t(i):int32_t(i/4)-1});pack.items.push_back(id);
  }
  pack_fixtures.push_back(pack);corpus.push_back(words);
 }
 // Actual ordinary manifest order supplies unique deck_order. Reverse UUID
 // deck order to distinguish it from an accidental lexical reconstruction.
 for(size_t n=counts.size();n>0;--n){const size_t p=n-1;auto& pack=pack_fixtures[p];pack.raw=CorpusPayload(p);files[PackPath(pack)]=ByteString(pack.raw);
  WordPackIdentity pin;std::strcpy(pin.deck_id,pack.scope.c_str());std::strcpy(pin.sha256,Hex(Digest(ByteString(pack.raw))).c_str());pin.content_revision=7;pin.pack_revision=1;native_index.pack_identities.push_back(pin);
  for(const auto& item:corpus[p]){WordPackIndexEntry entry{};std::strcpy(entry.word_id,item.id.c_str());std::strcpy(entry.deck_id,pack.scope.c_str());std::strcpy(entry.word,item.word.c_str());entry.sort_index=item.sort;entry.deck_order=counts.size()-n;native_index.entries.push_back(entry);}
 }
 const std::string selected=scope<0?"":pack_fixtures.at(scope).scope;
 const std::string seed=start==0?sid:"22222222-2222-2222-2222-222222222222";
 native_eligibility.round_id=seed;native_eligibility.scope_deck_id=scoped_bitmap?selected:"";native_eligibility.actor_binding=Hex(nc.pairing_binding);native_eligibility.deck_scope_generation=7;native_eligibility.progress_revision=123;
 std::vector<std::string> ids;
 for(const auto& pin:native_index.pack_identities){
  if(!native_eligibility.scope_deck_id.empty()&&native_eligibility.scope_deck_id!=pin.deck_id)continue;
  StoredWordPackSnapshot saved;std::strcpy(saved.deck_id,pin.deck_id);std::strcpy(saved.sha256,pin.sha256);saved.content_revision=pin.content_revision;saved.pack_revision=pin.pack_revision;native_eligibility.snapshot.push_back(saved);
 }
 for(const auto& entry:native_index.entries)if(native_eligibility.scope_deck_id.empty()||native_eligibility.scope_deck_id==entry.deck_id)ids.emplace_back(entry.word_id);
 std::sort(ids.begin(),ids.end());std::string raw_ids;
 if(counts[0]>1&&(!scoped_bitmap||scope==0)){
  auto logical=ids;std::sort(logical.begin(),logical.end(),[](std::string a,std::string b){for(char& c:a)if(c>='A'&&c<='F')c+=32;for(char& c:b)if(c>='A'&&c<='F')c+=32;return a<b;});
  T(logical!=ids,"fixture distinguishes original UUID byte order from logical UUID order");
 }
 for(size_t i=0;i<ids.size();++i){if(i)raw_ids+='\n';raw_ids+=ids[i];native_eligibility.mastered_bitmap+=i%5==4?'1':'0';}
 native_eligibility.item_ids_sha256=NativeWordLocalSha256(raw_ids);
 const auto result=NativePrepareLocalWordSequence(native_index,selected,start,sid,seed,7,&local_descriptor,static_cast<protocol::word_study_v1::Mode>(mode),mode==5?&native_eligibility:nullptr);
 if(result!=ESP_OK){std::printf("SETUP traversal native producer error %d\n",result);std::abort();}
 source_first=local_descriptor.session.remote.items.size()>100?37:0;source_position=local_descriptor.session.remote.items.size()>1?1:0;
 PublishCurrent();PublishRound();Journal({});budget={1000,TraversalCancel,nullptr};traversal_nested=false;
 // Producer/fixtures run outside production allocation and SHA observations.
 allocations=hash_calls=json_calls=standard_allocations=0;fail_allocation=fail_hash=fail_json=0;
}
Bytes TraversalSnapshot(){auto bytes=FullSnapshot();if(no){const auto add=[&](const void* p,size_t n){const auto* b=static_cast<const uint8_t*>(p);bytes.insert(bytes.end(),b,b+n);};
 add(&no->eligibility_source,sizeof(no->eligibility_source));add(&no->word_traversal,sizeof(no->word_traversal));if(no->eligibility)add(no->eligibility.get(),sizeof(*no->eligibility));}return bytes;}
void TraversalRun(esp_err_t expected,uint32_t position=UINT32_MAX){
 ++traversal_cases;const auto originals=files;const auto previous=TraversalSnapshot();auto* old=no.get();
 const unsigned mode=nr.session.mode;const uint32_t wanted=position==UINT32_MAX?source_first+source_position:position;
 measured_requests.clear();measured_peak=measured_current;measuring=true;const auto result=TraversalCall();measuring=false;
 if(result!=expected)std::printf("DETAIL traversal-state [%s] got=%d expected=%d alloc=%u json=%u sha=%u\n",label.c_str(),result,expected,allocations,json_calls,hash_calls);
 T(result==expected&&np.error==result,"exact full traversal prerequisite result");T(files==originals&&handles.empty()&&!directory_active&&successful_content_opens==closes,"all originals preserved and every descriptor closed");
 T(standard_allocations==0,"zero standard C++ allocation in full traversal chain");
 if(result==ESP_OK&&expected==ESP_OK){
  T(np.native_state_complete&&np.contexts_rechecked&&np.content_source_complete&&np.local_descriptor_complete&&np.word_traversal_complete,"all five prerequisite completion flags");
  T(no&&no->word_traversal.traversal_complete&&no->word_traversal.eligibility_bound==(mode==5)&&no->replay.native_replay_complete,"actual traversal and replay complete");
  if(no){const auto& t=no->word_traversal;
   T(t.eligible_selected==local_descriptor.total_count&&t.segment_start==local_descriptor.session.start_index&&t.segment_items==local_descriptor.session.remote.items.size(),"actual total/start/segment match independent native producer");
   T(no->word&&no->word->position==wanted,"replay cursor remains segment-relative; start_index once");
   T(t.workspace_bytes==size_t(t.universe_items)*130,"one exact-size checked workspace; no maximum-size journal clone");
   T(std::count(measured_requests.begin(),measured_requests.end(),t.workspace_bytes)==1,"actual allocator observed exactly one universe workspace request");
   T(context_calls==2&&word_calls==2,"actual NVS rechecked after full traversal and replay");
   if(mode==5)T(no->eligibility&&no->eligibility_source.source_bytes_decoded&&t.eligibility_items==native_eligibility.mastered_bitmap.size(),"actual immutable round and full-scope bitmap bound");
  }
 }else{T(!np.native_state_complete&&!np.contexts_rechecked&&!np.content_source_complete&&!np.local_descriptor_complete&&!np.word_traversal_complete&&np.fingerprint==std::array<uint8_t,32>{},"failure publishes no completed prerequisite");T(no.get()==old&&TraversalSnapshot()==previous,"entire old source/round/content/replay owner preserved");}
}
void PriorLocalAccepts(){
 RecoveryNativeStateOwner previous;RecoveryNativeStateProof proof;const RecoverySessionSourceBudget unchanged{1000,nullptr,nullptr};const auto before=files;
 const auto result=ReadRecoveryLocalWordStateOnOwner(nr,descriptor_pin,unchanged,&previous,&proof);
 T(result==ESP_OK&&proof.local_descriptor_complete&&!proof.word_traversal_complete,"previous actual local-claim entry accepts this missing full-traversal check");
 T(files==before&&handles.empty()&&!directory_active,"baseline call preserves original files");
 std::printf("BASELINE prior local entry accepted: %s; new traversal must reject\n",label.c_str());
 context_calls=word_calls=callback_calls=allocations=hash_calls=json_calls=standard_allocations=0;
}
void UpdatePack(size_t p){
 files.erase(PackPath(pack_fixtures[p]));pack_fixtures[p].raw=CorpusPayload(p);files[PackPath(pack_fixtures[p])]=ByteString(pack_fixtures[p].raw);const auto digest=Hex(Digest(ByteString(pack_fixtures[p].raw)));
 for(auto& pin:local_descriptor.session.remote.snapshot)if(pin.deck_id==pack_fixtures[p].scope)std::strcpy(pin.sha256,digest.c_str());
 for(auto& pin:native_eligibility.snapshot)if(pin.deck_id==pack_fixtures[p].scope)std::strcpy(pin.sha256,digest.c_str());
 PublishCurrent();PublishRound();
}
RecoverySessionSourceBudget traversal_direct_budget;
std::array<uint8_t,32> traversal_direct_pairing;
RecoveryWordTraversalProof* traversal_direct_proof=nullptr;
bool traversal_direct_called=false,traversal_direct_nested=false;
std::string traversal_direct_stage;
esp_err_t TraversalDirect(){return BindRecoveryWordTraversalOnOwner(*no->descriptor,no->eligibility.get(),traversal_direct_pairing,no->content_binding,traversal_direct_budget,traversal_direct_proof);}
bool TraversalDirectCancel(void*){
 if(!traversal_direct_called){traversal_direct_called=true;if(traversal_direct_stage=="budget")traversal_direct_budget.deadline_us=1;}
 if(traversal_direct_stage=="reentry"&&!traversal_direct_nested){traversal_direct_nested=true;const auto old=*traversal_direct_proof;T(TraversalDirect()==ESP_ERR_INVALID_STATE,"direct traversal recursion refused");T(std::memcmp(&old,traversal_direct_proof,sizeof(old))==0,"direct recursive proof preserved");}
 return false;
}
void TraversalDirectCases(){
 for(const auto* kind:{"valid","budget","reentry","round"}){label=std::string("direct-")+kind;TraversalInit(5);TraversalRun(ESP_OK);
  if(!no||!no->descriptor||!no->eligibility){T(false,"direct case requires actual completed owners");continue;}
  std::unique_ptr<RecoveryWordTraversalProof> proof(new RecoveryWordTraversalProof);traversal_direct_proof=proof.get();traversal_direct_pairing=nc.pairing_binding;traversal_direct_budget={1000,TraversalDirectCancel,nullptr};traversal_direct_called=traversal_direct_nested=false;traversal_direct_stage=kind;
  if(traversal_direct_stage=="round")no->eligibility->round_id.assign("22222222-2222-2222-2222-222222222222",36);
  standard_allocations=0;measuring=true;const auto result=TraversalDirect();measuring=false;
  T(result==(traversal_direct_stage=="round"?ESP_ERR_INVALID_STATE:ESP_OK),"direct binding copies budget and checks complete round");T(standard_allocations==0&&handles.empty()&&!directory_active,"direct binder no allocation/leaked descriptors");traversal_direct_proof=nullptr;
 }
}
RecoverySourceRecheckProof recheck_result;
unsigned recheck_cases=0;
bool recheck_reentered=false;

bool RecheckCancellation(void*)
{
 if(stage=="recheck-reentry"&&!recheck_reentered){
  recheck_reentered=true;
  const auto previous=recheck_result;
  T(RecheckRecoverySourcesOnOwner(*no,np,budget,&recheck_result)==ESP_ERR_INVALID_STATE&&
    std::memcmp(&recheck_result,&previous,sizeof(previous))==0,"recursive recheck leaves active result intact");
 }
 return NativeCancel(nullptr);
}

void RecheckRun(esp_err_t expected,unsigned expected_files=0,unsigned expected_packs=0)
{
 ++recheck_cases;
 const auto source_copy=files;
 const auto native_copy=TraversalSnapshot();
 const auto prior=np;
 const auto original_owner=no.get();
 const auto tracked_heap=measured_current;
 hash_calls=allocations=json_calls=standard_allocations=0;
 content_opens.clear();context_calls=word_calls=callback_calls=0;
 budget.cancelled=RecheckCancellation;
 recheck_result={};recheck_result.originals_rechecked=true;recheck_result.fingerprint.fill(99);
 measuring=true;
 const auto error=RecheckRecoverySourcesOnOwner(*no,np,budget,&recheck_result);
 measuring=false;
 if(error!=expected)std::printf("DETAIL source recheck: [%s] got=%d expected=%d\n",label.c_str(),error,expected);
 T(error==expected&&recheck_result.error==error,"exact recheck outcome");
 T(no.get()==original_owner&&TraversalSnapshot()==native_copy&&std::memcmp(&np,&prior,sizeof(prior))==0,
   "recheck preserves retained state and pre-network evidence");
 T(allocations==0&&json_calls==0&&standard_allocations==0&&measured_current==tracked_heap,
   "recheck allocates no application journal, pack index, DOM or standard C++ objects");
 T(files==source_copy&&handles.empty()&&!directory_active,"recheck preserves every file and closes reads");
 if(error==ESP_OK){
  T(recheck_result.originals_rechecked&&recheck_result.fingerprint==prior.fingerprint&&
    recheck_result.source_files==expected_files&&recheck_result.pack_rechecks==expected_packs,
    "full matching original fingerprint and file/pack counts");
  T(context_calls==1&&(word?word_calls==1:word_calls==0),"post-file NVS context reread");
 }else{
  T(!recheck_result.originals_rechecked&&recheck_result.source_files==0&&recheck_result.pack_rechecks==0&&
    recheck_result.fingerprint==std::array<uint8_t,32>{},"failed recheck yields no verified prefix");
 }
}

void PrepareRecheck(unsigned mode=5,bool backed_up=false)
{
 TraversalInit(mode,{6,6});
 recheck_reentered=false;
 if(backed_up){
  nr.session.backup=true;files.erase(primary);
  nr.journal.role=RecoveryJournalCopyRole::kBackup;files["/storage/wout.v1"]={1};
  PublishDescriptor(true);PublishRound(true);
 }
 TraversalRun(ESP_OK);
}

void PrepareInterruptedRecheck(bool absent=true)
{
 TraversalInit(0);
 recheck_reentered=false;
 Journal(LocalFact(0,1,2));
 files["/storage/wout.rec"]=files["/storage/wout.v1"];
 nr.journal.role=RecoveryJournalCopyRole::kInterrupted;
 if(absent)files.erase("/storage/wout.v1");
 else files["/storage/wout.v1"]={1};
 TraversalRun(ESP_OK,2);
}

int SourceRecheckCases(bool quick)
{
 label="word-primary";PrepareRecheck();RecheckRun(ESP_OK,4,4);
 label="word-backups";PrepareRecheck(5,true);RecheckRun(ESP_OK,9,4);
 label="selected-interrupted-journal";PrepareInterruptedRecheck();RecheckRun(ESP_OK,4,4);
 label="selected-interrupted-journal-drift";PrepareInterruptedRecheck();
 files["/storage/wout.rec"].back()^=1;RecheckRun(ESP_ERR_INVALID_CRC);
 label="primary-appears-ahead-of-selected-interrupted";PrepareInterruptedRecheck();
 files["/storage/wout.v1"]=files["/storage/wout.rec"];RecheckRun(ESP_ERR_INVALID_STATE);
 label="primary-drift-ahead-of-selected-interrupted";PrepareInterruptedRecheck(false);
 files["/storage/wout.v1"][0]^=2;RecheckRun(ESP_ERR_INVALID_CRC);
 label="unselected-journal-backup-following-interrupted";PrepareInterruptedRecheck();
 files["/storage/wout.bak"]={1};RecheckRun(ESP_OK,4,4);
 label="changed-journal-role";PrepareInterruptedRecheck();
 no->journal_source.role=RecoveryJournalCopyRole::kPrimary;RecheckRun(ESP_ERR_INVALID_STATE);
 label="interrupted-journal-appears";PrepareRecheck(5,true);
 files["/storage/wout.rec"]=files["/storage/wout.bak"];RecheckRun(ESP_ERR_INVALID_STATE);
 label="originally-missing-primary-reappears";PrepareRecheck(5,true);
 files[primary]=files[backup];RecheckRun(ESP_ERR_INVALID_STATE);
 label="damaged-primary-changed";PrepareRecheck(5,true);files["/storage/wout.v1"][0]^=2;RecheckRun(ESP_ERR_INVALID_CRC);
 for(const auto* role:{"session","journal","descriptor","eligibility"}){
  label=role;PrepareRecheck(5,true);
  const auto* source=label=="session"?&no->session_source.selected:label=="journal"?&no->journal_source.selected:
    label=="descriptor"?&no->descriptor_source.selected:&no->eligibility_source.selected;
  auto& raw=files[std::string("/storage/")+source->basename.data()];
  if(raw.empty())raw.push_back(0);
  else raw.back()^=1;
  RecheckRun(label=="journal"?ESP_ERR_INVALID_STATE:ESP_ERR_INVALID_CRC);
 }
 label="unselected-backup-change";PrepareRecheck();files[backup].back()^=1;RecheckRun(ESP_OK,4,4);
 label="pack-digest-change";PrepareRecheck();files[PackPath(pack_fixtures[0])].back()^=1;RecheckRun(ESP_ERR_NOT_FOUND);
 label="pack-reopened-digest";PrepareRecheck();content_stage="drift-in-parse";RecheckRun(ESP_ERR_INVALID_CRC);
 label="pack-winner-changed";PrepareRecheck();
 files["/storage/wp_a_"+Hex(Digest(ByteString(pack_fixtures[0].raw))).substr(0,12)+".wqwp"]=ByteString(pack_fixtures[0].raw);
 RecheckRun(ESP_ERR_INVALID_STATE);
 label="unselected-universe-pack";TraversalInit(5,{6,6},0,0);TraversalRun(ESP_OK);
 files[PackPath(pack_fixtures[1])].back()^=1;RecheckRun(ESP_ERR_NOT_FOUND);
 label="pairing-drift";PrepareRecheck();nc.pairing_binding[0]^=1;RecheckRun(ESP_ERR_INVALID_STATE);
 label="default-deck-drift";PrepareRecheck();nc.default_deck[0]='9';RecheckRun(ESP_ERR_INVALID_STATE);
 label="pause-drift";PrepareRecheck();PauseCursor(5,false);RecheckRun(ESP_ERR_INVALID_STATE);
 label="scope-generation-drift";PrepareRecheck();++nc.scope_generation;++wc.committed_scope_generation;RecheckRun(ESP_ERR_INVALID_STATE);
 label="pending-marker";PrepareRecheck();nc.pending_marker_found=true;RecheckRun(ESP_ERR_INVALID_STATE);
 label="different-source-proof";PrepareRecheck();np.fingerprint[0]^=1;RecheckRun(ESP_ERR_INVALID_STATE);
 label="different-source-name";PrepareRecheck();no->session_source.selected.basename[0]='x';
 RecheckRun(ESP_ERR_INVALID_STATE);
 label="admission-borrowed-budget";PrepareRecheck();stage="mutate-budget";RecheckRun(ESP_OK,4,4);
 label="reentry";PrepareRecheck();stage="recheck-reentry";RecheckRun(ESP_OK,4,4);
 label="deadline-after-nvs";PrepareRecheck();stage="deadline-after-context";RecheckRun(ESP_ERR_TIMEOUT);
 for(const auto* kind:{"owner","mount","preservation","generation","temp-lease","pack-lease","deadline","cancel"}){
  label=kind;PrepareRecheck();
  if(label=="owner")owner=false;
  if(label=="mount")mounted=false;
  if(label=="preservation")preservation=true;
  if(label=="generation")generation=99;
  if(label=="temp-lease")temp_lease=true;
  if(label=="pack-lease")pack_lease=true;
  if(label=="deadline")now=1000;
  if(label=="cancel")cancelled=true;
  RecheckRun(label=="deadline"?ESP_ERR_TIMEOUT:ESP_ERR_INVALID_STATE);
 }
 for(const auto* kind:{"read-error","tail-error","early-zero","extra-byte","close-error","fstat-error","fd-drift","named-drift",
                       "deadline-read","cancel-read","read-eintr","partial","always-eintr"}){
  label=kind;PrepareRecheck();fault_path="/storage/wout.v1";fault=kind;
  // Give the journal nonempty bytes so partial and early EOF are meaningful.
  Journal(LocalFact(0,1,2));context_calls=word_calls=0;fault.clear();TraversalRun(ESP_OK,2);fault=kind;
  if(label=="read-eintr"||label=="partial")RecheckRun(ESP_OK,4,4);
  else RecheckRun(label=="deadline-read"||label=="always-eintr"?ESP_ERR_TIMEOUT:label=="cancel-read"?ESP_ERR_INVALID_STATE:ESP_FAIL);
 }
 label="note-recheck";word=false;ContentInit();ContentRun(ESP_OK);RecheckRun(ESP_OK,2,1);
 label="note-journal-last-byte";word=false;ContentInit();ContentRun(ESP_OK);files["/storage/nout.v1"].back()^=1;
 RecheckRun(ESP_ERR_INVALID_CRC);
 label="note-selected-interrupted-journal";ContentInit();
 files["/storage/nout.rec"]=files["/storage/nout.v1"];files.erase("/storage/nout.v1");
 nr.journal.role=RecoveryJournalCopyRole::kInterrupted;
 ContentRun(ESP_OK);RecheckRun(ESP_OK,3,1);
 label="note-selected-interrupted-journal-drift";
 files["/storage/nout.rec"].back()^=1;RecheckRun(ESP_ERR_INVALID_CRC);
 if(!quick){
  label="maximum-journal-allocation";TraversalInit(0);
  const auto row=LocalFact(0,1,2);
  Bytes records;records.reserve(kRecoveryJournalMaxRecords*row.size());
  for(size_t i=0;i<kRecoveryJournalMaxRecords;++i)Append(&records,row);
  std::printf("Maximum journal replay bytes: %zu\n",records.size());
  Journal(std::move(records));TraversalRun(ESP_OK,2);RecheckRun(ESP_OK,3,4);
  label="maximum-journal-tail-drift";files["/storage/wout.v1"].back()^=1;RecheckRun(ESP_ERR_INVALID_CRC);
  label="recheck-hash-fault-count";PrepareRecheck();RecheckRun(ESP_OK,4,4);
  const auto total=hash_calls;
  std::printf("Recheck SHA fault points: %u\n",total);
  for(unsigned point=1;point<=total;++point){
   label="recheck-sha-"+std::to_string(point);PrepareRecheck();fail_hash=point;RecheckRun(ESP_FAIL);
   T(hash_calls>=point,"each recheck SHA failure reached");
  }
 }
 no.reset();word_output.reset();note_output.reset();native_index={};
 T(measured_heap.empty()&&measured_current==0,"all fixture PSRAM freed");
 std::printf("Recovery source recheck: %u cases, %u checks, %u failures; production Word/Note source, NVS/VFS ports; NOT HIL\n",
   recheck_cases,checks,failures);
 return failures?1:0;
}

int main(int argc,char** argv){
 std::setvbuf(stdout,nullptr,_IOLBF,0);
 cJSON_Hooks hooks{JsonAllocate,std::free};cJSON_InitHooks(&hooks);const bool quick=argc>1;
 if(quick&&std::string_view(argv[1])=="--source-recheck")return SourceRecheckCases(argc>2);
 for(unsigned mode:{0U,5U}){
  for(auto counts:{std::vector<unsigned>{1},std::vector<unsigned>{6,6},std::vector<unsigned>{701,701}}){label="frozen-native-full-order";TraversalInit(mode,counts);TraversalRun(ESP_OK);}
  label="nonzero-segment-start";TraversalInit(mode,{701,701},500);TraversalRun(ESP_OK);
  label="retain-native-checkpoint-window";TraversalInit(mode,{701,701},500);nr.retain_checkpoint_source=true;
  TraversalRun(ESP_OK);
  if(no){
   const auto* retained=no->checkpoint_word_source.get();
   T(retained&&retained->position==source_position&&retained->remote.items[0].ordinal==source_first&&
     retained->remote.items.size()==no->descriptor_binding.window_items&&
     retained->remote.items.size()<no->word->remote.items.size(),
     "candidate source retains the original disk window separately from full traversal");
  }
  for(const auto* f:{"mutate-request","mutate-budget","mutate-options","traversal-reentry"}){label=f;TraversalInit(mode);stage=f;TraversalRun(ESP_OK);}
  label="wrong-total";TraversalInit(mode,{701,701});++local_descriptor.total_count;PublishCurrent();PriorLocalAccepts();TraversalRun(ESP_ERR_INVALID_STATE);
  label="wrong-order";TraversalInit(mode);std::swap(local_descriptor.session.remote.items[0],local_descriptor.session.remote.items[1]);for(size_t i=0;i<local_descriptor.session.remote.items.size();++i)local_descriptor.session.remote.items[i].ordinal=i;PublishCurrent();PriorLocalAccepts();TraversalRun(ESP_ERR_INVALID_STATE);
  label="whole-segment-fact-outside-window";TraversalInit(mode,{701,701});Journal(LocalFact(0,350,351));TraversalRun(ESP_OK,351);
  label="descriptor-backup";TraversalInit(mode);PublishDescriptor(true);TraversalRun(ESP_OK);
  label="token-drift-after-traversal";TraversalInit(mode);stage="drift-token";TraversalRun(ESP_ERR_INVALID_STATE);
  for(const auto* f:{"owner","mount","preservation","generation","temp-lease","pack-lease","deadline","cancel"}){label=f;TraversalInit(mode);if(label=="owner")owner=false;if(label=="mount")mounted=false;if(label=="preservation")preservation=true;if(label=="generation")generation=99;if(label=="temp-lease")temp_lease=true;if(label=="pack-lease")pack_lease=true;if(label=="deadline")now=1000;if(label=="cancel")cancelled=true;TraversalRun(label=="deadline"?ESP_ERR_TIMEOUT:ESP_ERR_INVALID_STATE);}
 }
 for(bool scoped:{false,true}){label="single-deck-full-or-scoped-bitmap";TraversalInit(5,{9,9},0,0,scoped);TraversalRun(ESP_OK);}
 label="eligibility-pin-order-not-traversal";TraversalInit(5);std::reverse(native_eligibility.snapshot.begin(),native_eligibility.snapshot.end());PublishRound();TraversalRun(ESP_OK);
 for(const auto* kind:{"actor","generation","progress","digest","bitmap"}){label=kind;TraversalInit(5);
  if(label=="actor")native_eligibility.actor_binding[0]='f';
  if(label=="generation")++native_eligibility.deck_scope_generation;
  if(label=="progress")++native_eligibility.progress_revision;
  if(label=="digest")native_eligibility.item_ids_sha256[0]=native_eligibility.item_ids_sha256[0]=='a'?'b':'a';
  if(label=="bitmap")native_eligibility.mastered_bitmap.assign(native_eligibility.mastered_bitmap.size(),'1');
  PublishRound();TraversalRun(ESP_ERR_INVALID_STATE);
 }
 label="unreferenced-global-duplicate";TraversalInit(0,{700,700});corpus[0].back().id=corpus[1].back().id;UpdatePack(0);PriorLocalAccepts();TraversalRun(ESP_ERR_INVALID_STATE);
 label="unreferenced-global-logical-alias";TraversalInit(0,{700,700});corpus[0].back().id=corpus[1].back().id;for(char& c:corpus[0].back().id)if(c>='a'&&c<='f')c-=32;UpdatePack(0);PriorLocalAccepts();TraversalRun(ESP_ERR_INVALID_STATE);
 label="conditional-local-order-needs-history";TraversalInit(0);TraversalRun(ESP_OK);const auto old_order_identity=np.fingerprint;
 for(auto& entry:native_index.entries)entry.deck_order^=1;
 std::reverse(native_index.pack_identities.begin(),native_index.pack_identities.end());
 const std::string original_seed=local_descriptor.session.remote.seed;
 T(NativePrepareLocalWordSequence(native_index,"",0,sid,original_seed,7,&local_descriptor,protocol::word_study_v1::Mode::kSequential,nullptr)==ESP_OK,"coherent alternate native order producer");
 PublishCurrent();context_calls=word_calls=0;TraversalRun(ESP_OK);T(old_order_identity!=np.fingerprint,"coherent local rewrite has a different source fingerprint; independent history still required");
 label="round-primary-in-fingerprint";TraversalInit(5);PublishRound(true);TraversalRun(ESP_OK);const auto round_identity=np.fingerprint;files[eligibility_primary].back()^=2;context_calls=word_calls=0;TraversalRun(ESP_OK);T(round_identity!=np.fingerprint,"independent round primary identity included");
 label="unselected-pack-name-in-fingerprint";TraversalInit(5,{9,9},0,0);TraversalRun(ESP_OK);
 const auto full_identity=np.fingerprint;const auto pack=pack_fixtures[1];
 const auto alias="/storage/wp_a_"+Hex(Digest(ByteString(pack.raw))).substr(0,12)+".wqwp";
 // Rename the one source so the bytes and the number of hash matches stay fixed.
 files.erase(PackPath(pack));files[alias]=ByteString(pack.raw);
 context_calls=word_calls=0;TraversalRun(ESP_OK);
 T(full_identity!=np.fingerprint,"actual unselected bitmap-universe source name included");
 TraversalDirectCases();
 if(!quick){
  for(unsigned mode:{0U,5U}){label="maximum-native-universe";TraversalInit(mode,{10000},500);TraversalRun(ESP_OK);}
  label="maximum-pins";TraversalInit(5,std::vector<unsigned>(32,1));TraversalRun(ESP_OK);
  label="empty-global-pin";TraversalInit(5,{0,6,6});TraversalRun(ESP_OK);
  label="all-fault-count-baseline";TraversalInit(5,{3,3},0,0);TraversalRun(ESP_OK);const auto heap_count=allocations,json_count=json_calls,sha_count=hash_calls;
  for(unsigned n=1;n<=heap_count;++n){label="every-joint-allocation";TraversalInit(5,{3,3},0,0);fail_allocation=n;TraversalRun(ESP_ERR_NO_MEM);T(allocations>=n,"PSRAM fault reached");}
  for(unsigned n=1;n<=json_count;++n){label="every-joint-json-allocation";TraversalInit(5,{3,3},0,0);fail_json=n;TraversalRun(ESP_ERR_NO_MEM);T(json_calls>=n,"JSON fault reached");}
  for(unsigned n=1;n<=sha_count;++n){label="every-joint-sha-call";TraversalInit(5,{3,3},0,0);fail_hash=n;TraversalRun(ESP_FAIL);T(hash_calls>=n,"SHA fault reached");}
  for(const auto* f:{"read-error","close-error","early-zero","fd-drift","named-drift"}){label=f;TraversalInit(5,{3,3},0,0);fault_path=PackPath(pack_fixtures[1]);fault=f;TraversalRun(ESP_FAIL);}
 }
 no.reset();word_output.reset();note_output.reset();native_index={};T(measured_heap.empty()&&measured_current==0,"every measured PSRAM owner/workspace freed");
 std::printf("Recovery word traversal: %u cases, %u checks, %u failures; frozen native sequence/WQEL, real source/replay, NVS/VFS ports; NOT HIL\n",traversal_cases,checks,failures);return failures?1:0;
}
