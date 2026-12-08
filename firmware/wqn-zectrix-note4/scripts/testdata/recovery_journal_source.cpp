#define HashFault SessionSourceHashFault
#define WQN_RECOVERY_JOURNAL_HELPERS_ONLY
#include "recovery_journal.cpp"
#undef HashFault
#include "runtime/recovery_journal_source.h"
using CopyRole=RecoveryJournalCopyRole;
RecoveryJournalSourceRequest jr;
RecoveryJournalSourceProof jp;
RecoveryJournal jo;
esp_err_t JournalCall(){return ReadRecoveryJournalOnOwner(jr,budget,&jo,&jp);}
void JournalReenter(){
 if(nested)return;
 nested=true;const auto before=jp;
 J(JournalCall()==ESP_ERR_INVALID_STATE,"recursive source admission rejected");
 J(jp.error==before.error&&jp.source_bytes_decoded==before.source_bytes_decoded&&jp.selected.sha256==before.selected.sha256,"recursive source leaves active proof untouched");
}
bool HashFault(){
 const bool failure=SessionSourceHashFault();
 if(fault=="journal-reentry-sha")JournalReenter();
 return failure;
}
bool JournalCancel(void*){
 if(!mutated){mutated=true;
  if(fault=="journal-mutate-request"){
   // Keep the injected role in the supported domain so the negative
   // control fails via source admission assertions under UBSan.
   jr.role=CopyRole::kBackup;jr.expected_bytes=0;jr.expected_sha256={};
  }
  if(fault=="journal-mutate-budget")budget.deadline_us=1;
 }
 if(fault=="journal-reentry")JournalReenter();
 return cancelled;
}
Bytes Snapshot(const RecoveryJournal& journal){
 Bytes output;const auto& s=journal.summary();
 for(auto value:{s.records,s.acknowledgements,s.suspensions,s.orphan_acknowledgements,s.orphan_suspensions,s.pending,s.acknowledged,s.suspended})for(unsigned n=0;n<8;++n)output.push_back(value>>(8*n));
 for(unsigned group=0;group<3;++group){const auto count=group==0?s.pending:(group==1?s.acknowledged:s.suspended);
  for(size_t at=0;at<count;++at){const auto* row=journal.record(static_cast<Group>(group),at);output.insert(output.end(),row->raw.begin(),row->raw.end());}}
 return output;
}
void Init(const Bytes& selected,bool use_backup=false){
 J(handles.empty(),"previous call left no open descriptor");files.clear();
 primary=word?"/storage/wout.v1":"/storage/nout.v1";backup=word?"/storage/wout.bak":"/storage/nout.bak";
 files[primary]=selected;files[backup]=selected;
 fault.clear();target="P";owner=mounted=recovery=true;preservation=temp_lease=pack_lease=cancelled=false;generation=3;now=10;mutated=nested=false;
 opens=backup_opens=closes=reads=hash_calls=fail_hash=allocations=fail_allocation=standard_allocations=0;
 jr={};jr.domain=word?Domain::kWord:Domain::kNote;jr.role=use_backup?CopyRole::kBackup:CopyRole::kPrimary;jr.expected_bytes=selected.size();jr.expected_sha256=Digest(selected);
 budget={1000,JournalCancel,nullptr};jp={};jp.source_bytes_decoded=true;
 if(FeedAll(jo,Row(99,1,0,99,1))!=ESP_OK)std::abort();
 allocations=0;
}
void SourceRun(esp_err_t expected,bool backup_expected=false){
 ++cases;const auto before=files;const auto snapshot=Snapshot(jo);const auto* prior=jo.record(Group::kPending,0);const bool was_complete=jo.complete();const auto prior_domain=jo.domain();
 const auto retained=jr;
 standard_allocations=0;measuring=true;const auto got=JournalCall();measuring=false;
 J(got==expected,"source error identity");J(files==before,"all raw originals retained byte for byte");
 const bool open_failed=(fault=="open-error"||fault=="open-oom"||fault=="disappear-open")&&opens!=0;
 J(handles.empty()&&closes+unsigned(open_failed)==opens,"all successful opens closed");J(standard_allocations==0,"source/read/hash/scan has zero firmware standard C++ allocations");
 J((backup_opens!=0)==backup_expected,"backup eligibility independent of requested pin");
 if(expected!=ESP_OK){J(!jp.source_bytes_decoded,"failed source cannot publish valid proof");J(Snapshot(jo)==snapshot&&jo.record(Group::kPending,0)==prior&&jo.complete()==was_complete&&jo.domain()==prior_domain,"failed source retains previous workspace and complete bytes");}
 else{
  J(jp.source_bytes_decoded&&jo.complete(),"source proof and complete native scan required together");
  J(jp.selected.bytes_read&&jp.selected.size==retained.expected_bytes&&jp.selected.sha256==retained.expected_sha256,"actual full bytes and SHA pin proof");
  const char* selected=RecoveryJournalCopyPath(retained.domain,retained.role);
  J(jp.role==retained.role&&std::strcmp(jp.selected.basename.data(),selected+sizeof("/storage/")-1)==0,
    "proof identifies the selected fixed role and file name");
  J(jp.selected.sha256==Digest(before.at(selected)),"actual captured source bytes hashed");
 }
}
void SourceCases(){
 Bytes good;for(unsigned i=0;i<4;++i)Append(good,Row(i,1,0,i,i%3));
 const std::string prefix=word?"word-source/":"note-source/";
 label=prefix+"positive";Init(good);SourceRun(ESP_OK);
 label=prefix+"empty";Init({});SourceRun(ESP_OK);J(allocations==0,"empty source uses no workspace");
 label=prefix+"empty-primary-holds-backup";Init(good,true);files[primary]={};SourceRun(ESP_ERR_INVALID_STATE);
 label=prefix+"missing-primary";Init(good);files.erase(primary);SourceRun(ESP_ERR_NOT_FOUND);
 label=prefix+"missing-primary-explicit-backup";Init(good,true);files.erase(primary);SourceRun(ESP_OK,true);
 label=prefix+"valid-primary-holds-backup";Init(good,true);SourceRun(ESP_ERR_INVALID_STATE);
 auto bad=good;bad[0]^=1;
 label=prefix+"corrupt-primary-backup";Init(good,true);files[primary]=bad;SourceRun(ESP_OK,true);J(jp.primary.bytes_read&&jp.primary.sha256==Digest(bad),"corrupt primary fully hashed before backup");
 const char* interrupted=word?"/storage/wout.rec":"/storage/nout.rec";
 label=prefix+"interrupted-usable";Init(good,true);files[primary]=bad;files[interrupted]=good;
 SourceRun(ESP_ERR_INVALID_STATE);J(jp.interrupted.bytes_read&&jp.interrupted.decode_error==ESP_OK,"usable interrupted source precedes backup");
 label=prefix+"interrupted-corrupt";Init(good,true);files[primary]=bad;files[interrupted]=bad;
 SourceRun(ESP_OK,true);J(jp.interrupted.bytes_read&&jp.interrupted.sha256==Digest(bad),"bad interrupted source pinned before backup");
 const auto select_interrupted=[&]{
  Init(good);jr.role=CopyRole::kInterrupted;files[interrupted]=good;
 };
 label=prefix+"select-interrupted-after-primary-absent";select_interrupted();files.erase(primary);
 SourceRun(ESP_OK);J(jp.primary.absent&&!jp.interrupted.checked,"absence proved before selecting interrupted source");
 label=prefix+"select-interrupted-after-primary-corrupt";select_interrupted();files[primary]=bad;
 files[backup]=bad;SourceRun(ESP_OK);
 J(jp.primary.bytes_read&&jp.primary.sha256==Digest(bad),"corrupt primary pin precedes interrupted source");
 label=prefix+"empty-primary-holds-interrupted";select_interrupted();files[primary]={};
 SourceRun(ESP_ERR_INVALID_STATE);J(!jp.selected.checked,"readable primary stops interrupted admission");
 label=prefix+"primary-io-holds-interrupted";select_interrupted();fault="read-error";
 SourceRun(ESP_FAIL);J(!jp.selected.checked,"inconclusive primary stops interrupted admission");
 label=prefix+"future-primary-holds-interrupted";select_interrupted();files[primary][4]=2;
 Recrc(files[primary]);SourceRun(ESP_ERR_INVALID_STATE);
 J(!jp.selected.checked,"future primary stops interrupted admission");
 label=prefix+"interrupted-wrong-pin";select_interrupted();files.erase(primary);jr.expected_sha256[0]^=1;
 SourceRun(ESP_ERR_INVALID_CRC);
 label=prefix+"interrupted-missing-with-backup";select_interrupted();files.erase(primary);files.erase(interrupted);
 SourceRun(ESP_ERR_NOT_FOUND);
 label=prefix+"interrupted-corrupt-with-backup";select_interrupted();files.erase(primary);files[interrupted]=bad;
 SourceRun(ESP_ERR_INVALID_CRC);
 label=prefix+"unpublished-direct-request";select_interrupted();jr.role=CopyRole::kTemporary;
 SourceRun(ESP_ERR_INVALID_ARG);J(opens==0,"unpublished source rejected before opening");
 label=prefix+"unknown-direct-request";select_interrupted();jr.role=static_cast<CopyRole>(255);
 SourceRun(ESP_ERR_INVALID_ARG);J(opens==0,"unknown source rejected before opening");
 for(const auto kind:{"future","reserved","hidden"}){
  label=prefix+kind;auto held=Row(1,1,0,1,1);
  if(std::strcmp(kind,"future")==0)held[4]=2;
  if(std::strcmp(kind,"reserved")==0)held[word?10:9]=1;
  if(std::strcmp(kind,"hidden")==0)held[word?24+40:30+40]=1;
  Recrc(held);Init(good,true);files[primary]=held;SourceRun(ESP_ERR_INVALID_STATE);J(jp.primary.bytes_read,"future or hidden primary fully read, never normalized");
 }
 label=prefix+"wrong-pin";Init(good);jr.expected_sha256.fill(0);SourceRun(ESP_ERR_INVALID_CRC);
 label=prefix+"wrong-size";Init(good);++jr.expected_bytes;SourceRun(ESP_ERR_INVALID_CRC);
 label=prefix+"partial-native-tail";Init(good);files[primary].push_back(1);jr.expected_bytes=files[primary].size();jr.expected_sha256=Digest(files[primary]);SourceRun(ESP_ERR_INVALID_SIZE);J(jp.primary.bytes_read,"partial tail remains full raw source proof");
 label=prefix+"cap";Init(good,true);files[primary].resize((word?kRecoveryWordRecordBytes:kRecoveryNoteRecordBytes)*kRecoveryJournalMaxRecords+1);SourceRun(ESP_ERR_INVALID_SIZE);
 Bytes over_capacity;const unsigned live_capacity=word?kWordObservationOutboxCapacity:kNoteObservationOutboxCapacity;
 for(unsigned i=0;i<=live_capacity;++i)Append(over_capacity,Row(i,1,0,i,1));
 for(bool parked:{false,true})for(bool use_backup:{false,true}){
  auto held=over_capacity;if(parked)Append(held,Row(0,3,0,0,0));
  label=prefix+(use_backup?"canonical-over-capacity-holds-backup":"canonical-over-capacity-held")+(parked?"-including-suspended":"");Init(good,use_backup);files[primary]=held;
  if(!use_backup){jr.expected_bytes=held.size();jr.expected_sha256=Digest(held);}
  SourceRun(ESP_ERR_INVALID_STATE);
  J(jp.primary.bytes_read&&jp.primary.read_error==ESP_OK&&jp.primary.decode_error==ESP_ERR_INVALID_STATE&&jp.primary.sha256==Digest(held),"complete unsupported-capacity primary is preserved and hashed, never corruption permission");
 }
 for(const auto& entry:std::vector<std::pair<std::string,int>>{{"stat-error",ESP_FAIL},{"directory",ESP_ERR_INVALID_SIZE},{"open-error",ESP_FAIL},{"open-oom",ESP_ERR_NO_MEM},{"disappear-open",ESP_FAIL},{"fstat-error",ESP_FAIL},{"opened-drift",ESP_FAIL},{"fd-drift",ESP_FAIL},{"named-drift",ESP_FAIL},{"disappear-named",ESP_FAIL},{"read-error",ESP_FAIL},{"tail-error",ESP_FAIL},{"early-zero",ESP_FAIL},{"extra-byte",ESP_FAIL},{"close-error",ESP_FAIL},{"always-eintr",ESP_ERR_TIMEOUT},{"deadline-read",ESP_ERR_TIMEOUT},{"cancel-read",ESP_ERR_INVALID_STATE},{"deadline-sha",ESP_ERR_TIMEOUT},{"cancel-sha",ESP_ERR_INVALID_STATE},{"oom",ESP_ERR_NO_MEM}}){
  for(unsigned lane=0;lane<3;++lane){
   label=prefix+entry.first+"/"+std::to_string(lane);Init(good,lane!=0);fault=entry.first;
   if(lane==2){files.erase(primary);target="B";}
   SourceRun(entry.second,lane==2&&entry.first!="stat-error"&&entry.first!="directory");
  }
 }
 for(const auto kind:{"partial","read-eintr","journal-mutate-request","journal-mutate-budget","journal-reentry","journal-reentry-sha"}){
  label=prefix+kind;Init(good);fault=kind;SourceRun(ESP_OK);
 }
 // Caller-wide admission, not merely a successful filesystem read.
 for(const auto kind:{"owner","boot","schema","preservation","mount","temp-lease","pack-lease","cancel","deadline","domain"}){
  label=prefix+kind;Init(good);
  if(std::strcmp(kind,"owner")==0)owner=false;
  if(std::strcmp(kind,"boot")==0)recovery=false;
  if(std::strcmp(kind,"schema")==0)generation=99;
  if(std::strcmp(kind,"preservation")==0)preservation=true;
  if(std::strcmp(kind,"mount")==0)mounted=false;
  if(std::strcmp(kind,"temp-lease")==0)temp_lease=true;
  if(std::strcmp(kind,"pack-lease")==0)pack_lease=true;
  if(std::strcmp(kind,"cancel")==0)cancelled=true;
  if(std::strcmp(kind,"deadline")==0)now=2000;
  if(std::strcmp(kind,"domain")==0)jr.domain=static_cast<Domain>(9);
  SourceRun(std::strcmp(kind,"deadline")==0?ESP_ERR_TIMEOUT:(std::strcmp(kind,"domain")==0?ESP_ERR_INVALID_ARG:ESP_ERR_INVALID_STATE));
 }
 for(unsigned n=1;n<=8;++n){label=prefix+"primary-backup-SHA-failure-"+std::to_string(n);Init(good,true);files[primary]=bad;fail_hash=n;SourceRun(ESP_FAIL,n>=5);J(hash_calls>=n,"each primary/backup SHA failure site exercised");}
 for(unsigned n=1;n<=2;++n){label=prefix+"primary-backup-workspace-oom-"+std::to_string(n);Init(good,true);files[primary]=bad;fail_allocation=n;SourceRun(ESP_ERR_NO_MEM,n==2);J(allocations>=n,"each checked workspace allocation reached");}
}
void CopyCases(){
 using Presence=StorageEvidenceFilePresence;
 using State=RecoveryJournalCopyState;
 const auto domain=word?Domain::kWord:Domain::kNote;
 const size_t lane=word?0:1;
 const uint8_t hold=word?kWordJournalBootHold:kNoteJournalBootHold;
 const Bytes good=Row(1,1,0,1,1);
 Bytes corrupt=good;corrupt.back()^=0x17;
 Bytes future=good;future[4]=2;Recrc(future);
 const char* interrupted=RecoveryJournalCopyPath(domain,RecoveryJournalCopyRole::kInterrupted);
 const char* temporary=RecoveryJournalCopyPath(domain,RecoveryJournalCopyRole::kTemporary);
 const auto boot=[&](const char* name,uint8_t expected){
    label=name;++cases;const auto before=files;
    recovery=false;
    const auto observed=ProbeRecoveryJournalBootHoldOnOwner(budget);
    J(observed==expected&&files==before&&handles.empty(),"exact boot disposition; originals unchanged");
    J(allocations==0&&hash_calls==0,"startup probe uses no replay workspace or SHA");
    recovery=true;
 };
 Init(corrupt);files[interrupted]=corrupt;files[temporary]=good;boot("no published source; valid tmp remains unpublished",hold);
 files[interrupted]=good;boot("preceding interrupted fallback keeps ordinary boot",0);
 files[interrupted]=future;boot("future format is inconclusive",0);
 files.erase(interrupted);files[primary]=good;files[primary].push_back(0xa4);
 boot("native tolerated tail does not cause automatic maintenance",0);
 Init(corrupt);files.erase(primary);files.erase(backup);boot("all absent means unused journal",0);
 files[interrupted]=corrupt;boot("interrupted-only corruption stays preserved",hold);
 Init(corrupt);target="B";fault="stat-error";boot("I/O uncertainty does not become proof of damage",0);
 Init(corrupt);now=2000;boot("expired startup inspection",0);

 const auto pins=[&](){
    StorageEvidenceOutboxPins snapshot;
    for(size_t d=0;d<snapshot.size();++d)for(size_t r=0;r<snapshot[d].size();++r){
        const auto* name=RecoveryJournalCopyPath(kJournalDomains[d],static_cast<RecoveryJournalCopyRole>(r));
        const auto it=files.find(name);
        if(it==files.end())snapshot[d][r].presence=Presence::kAbsent;
        else snapshot[d][r]={Digest(it->second),static_cast<uint32_t>(it->second.size()),Presence::kPresent};
    }
    return snapshot;
 };
 Init(corrupt);files[interrupted]=corrupt;files[temporary]=good;
 const auto capture=pins();
 StorageEvidenceOutboxStatuses status;
 const auto classify=[&](const char* name,const StorageEvidenceOutboxPins& pin,esp_err_t expected){
    label=name;++cases;const auto before=files;
    const auto e=VerifyStorageEvidenceOutboxOnOwner(pin,JournalCancel,nullptr,1000,&status);
    J(e==expected&&files==before&&handles.empty(),"verified copy disposition preserves all sources");
 };
 classify("all three bad, current archive covers all roles",capture,ESP_OK);
 J(status[lane].held&&status[lane].archive_matches&&status[lane].states[0]==State::kDamaged&&
    status[lane].states[1]==State::kDamaged&&status[lane].states[2]==State::kDamaged&&
    status[lane].states[3]==State::kUnpublished&&status[lane].bytes[3]==good.size(),
    "proof binds damaged copies and does not promote the temporary role");
 J(status[1-lane].archive_matches&&!status[1-lane].held&&status[1-lane].states[0]==State::kAbsent,"empty other domain is not a storage fault");
 files[interrupted]=future;classify("digest drift after successful capture",capture,ESP_OK);
 J(!status[lane].held&&!status[lane].archive_matches&&status[lane].states[1]==State::kUnsupported,"future source and digest drift are distinct");
 classify("future bytes preserved in correct archive",pins(),ESP_OK);
 J(status[lane].held&&status[lane].archive_matches&&!status[lane].damaged_frames_scanned,
   "future source is held with preserved bytes");
 files[interrupted]=good;classify("readable interrupted source",pins(),ESP_OK);
 J(!status[lane].held&&status[lane].archive_matches&&status[lane].states[1]==State::kReadable,"proved readable source is not a no-source hold");
 target="B";fault="close-error";classify("unconfirmed close",pins(),ESP_OK);
 J(!status[lane].archive_matches&&!status[lane].held&&status[lane].states[2]==State::kIoUncertain,"uncertain I/O cannot claim an archive match");
 const auto later=Row(2,1,0,2,2);
 const auto marker=Row(2,3,0,0,0);
 Init(corrupt);
 Append(files[primary],later);
 Append(files[primary],marker);
 files[primary].push_back(0xff);
 files[temporary]=good;
 RecoveryJournalCopies copies;
 const auto before=files;
 ++cases;label="aligned observations after fault and incomplete tail";
 J(InspectRecoveryJournalCopiesOnOwner(domain,budget,&copies)==ESP_OK&&files==before&&handles.empty(),
   "aligned inspection reads preserved bytes without writing");
 Bytes transcript{static_cast<uint8_t>(corrupt.size()),0,0,0};
 Append(transcript,later);
 const auto& scan=copies.scans[0];
 J(scan.complete&&scan.observations==1&&scan.markers==1&&scan.damaged==1&&scan.unsupported==0&&
   scan.tail_bytes==1&&scan.observations_sha256==Digest(transcript),"frame summary includes post-fault physical offset and native bytes");
 J(!copies.scans[3].complete,"unpublished temporary source contributes no observations");
 classify("all published copies damaged with post-fault evidence",pins(),ESP_OK);
 J(status[lane].damaged_frames_scanned&&status[lane].intact_observation_frames==1,
   "exact pinned copies expose only complete observation frame counts");
 Append(files[backup],future);
 classify("future frame after damaged frame",pins(),ESP_OK);
 J(status[lane].held&&!status[lane].damaged_frames_scanned&&status[lane].intact_observation_frames==0,
   "unknown trailing format keeps the whole reconstruction review held");
 Init(corrupt);
 files.erase(primary);files.erase(backup);files[temporary]=good;
 classify("unpublished evidence only",pins(),ESP_OK);
 J(status[lane].held&&!status[lane].damaged_frames_scanned,"unpublished bytes alone cannot open damaged frame review");
 fault.clear();cancelled=true;classify("verification cancelled",capture,ESP_ERR_INVALID_STATE);
 J(!status[lane].archive_matches&&!status[lane].held&&status[lane].states[0]==State::kUnchecked,"cancelled result has no committed prefix");
}
void DamagedSelectionCases(){
 const auto domain=word?Domain::kWord:Domain::kNote;
 const auto original=Row(2,1,0,17,2);
 auto bad=Row(1,1,0,16,1);
 bad.back()^=1;
 auto mixed=bad;
 Append(mixed,original);
 std::array<char,37> session{};
 std::memcpy(session.data(),sid,36);
 RecoveryDamagedObservationPin pin;
 pin.offset=RowSize();
 pin.sequence=17;
 std::snprintf(pin.request_id.data(),pin.request_id.size(),"journal-request-100002");
 pin.sha256=Digest(original);
 const auto valid=pin;
 const auto verify=[&](const char* name,esp_err_t expected){
    label=name;++cases;
    const auto before=files;
    const auto previous=Snapshot(jo);
    std::array<uint8_t,32> fingerprint;
    fingerprint.fill(0xaa);
    const auto status=ReadRecoveryDamagedJournalOnOwner(domain,session,&pin,1,budget,&jo,&fingerprint);
    J(status==expected&&files==before&&handles.empty(),"exact disposition with all bytes retained");
    if(expected==ESP_OK){
      const auto* row=jo.source_observation(0);
      J(jo.source_observation_count()==1&&row&&std::equal(original.begin(),original.end(),row->raw.begin())&&
        fingerprint[0]!=0xaa,"selected frame and family fingerprint returned together");
    }else J(Snapshot(jo)==previous&&fingerprint[0]==0xaa,"failure preserves previous frame set and fingerprint");
 };
 Init(mixed);verify("damaged reader binds both copies and the post-fault offset",ESP_OK);
 Init(mixed);pin.sha256[0]^=1;verify("damaged selected SHA drift",ESP_ERR_INVALID_CRC);pin=valid;
 Init(mixed);pin.offset=0;verify("damaged non-observation physical offset",ESP_ERR_NOT_FOUND);pin=valid;
 Init(mixed);pin.role=CopyRole::kTemporary;verify("unpublished source cannot contribute a selected frame",ESP_ERR_INVALID_ARG);pin=valid;
 Init(mixed);files[backup]=bad;Append(files[backup],Row(3,1,0,17,2));
 verify("cross-copy sequence collision",ESP_ERR_INVALID_RESPONSE);
 Init(mixed);Append(files[backup],Row(2,3,0,0,0));verify("cross-copy suspension",ESP_ERR_INVALID_RESPONSE);
 Init(mixed);files[word?"/storage/wrej.v1":"/storage/nrej.v1"]=original;
 verify("rejected copy holds an otherwise exact selected observation",ESP_ERR_INVALID_RESPONSE);
 Init(mixed);files[backup]=original;verify("readable backup keeps normal journal authority",ESP_ERR_INVALID_STATE);
 Init(mixed);target="B";fault="close-error";verify("inconclusive close blocks selection",ESP_FAIL);
}
int main(){
 for(unsigned domain=0;domain<2;++domain){word=domain==0;SourceCases();CopyCases();DamagedSelectionCases();}
 std::printf("Recovery journal source: %u cases, %u checks, %u failures; production reader/SDK; NOT HIL\n",cases,checks,failures);
 return failures?1:0;
}
