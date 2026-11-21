#include "runtime/recovery_journal_source.h"
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <new>
#include <sys/stat.h>
#include <unistd.h>
#include "esp_spiffs.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "mbedtls/sha256.h"
#include "runtime/storage_evidence.h"
#include "runtime/storage_schema.h"
#include "runtime/storage_temp_file_lease.h"
#include "runtime/pack_stream_path_lease.h"
#include "services/storage_service.h"
#include "device_protocol/receipt_values.h"
#include "device_protocol/v3.h"

namespace wqn::runtime {
namespace {
std::atomic_flag g_reading=ATOMIC_FLAG_INIT;
struct Release { ~Release(){g_reading.clear(std::memory_order_release);} };
struct File {
    int fd=-1;
    ~File(){if(fd>=0)close(fd);}
    bool Close(){const int old=fd;fd=-1;return close(old)==0;}
};
struct Hash {
    mbedtls_sha256_context context;
    Hash(){mbedtls_sha256_init(&context);}
    ~Hash(){mbedtls_sha256_free(&context);}
};
esp_err_t Check(const RecoverySessionSourceBudget& budget){
    if(budget.cancelled && budget.cancelled(budget.context))return ESP_ERR_INVALID_STATE;
    return esp_timer_get_time()>=budget.deadline_us?ESP_ERR_TIMEOUT:ESP_OK;
}
bool Same(const struct stat& a,const struct stat& b){
    return S_ISREG(a.st_mode)&&S_ISREG(b.st_mode)&&a.st_size==b.st_size&&a.st_mtime==b.st_mtime;
}
enum class ReadMode { kSelect, kInspect, kBoot, kTemporary, kConflictScan };
struct FrameVisitor {
    esp_err_t (*visit)(const RecoveryJournalRecord&,uint32_t,void*);
    void* context;
};
esp_err_t Read(const char* path,RecoveryJournalDomain domain,const RecoverySessionSourceBudget& budget,
    RecoveryJournal* output,RecoverySessionSourceObservation* observed,ReadMode mode=ReadMode::kSelect,
    RecoveryJournalFrameScan* scan=nullptr,const FrameVisitor* visitor=nullptr){
    observed->checked=true;const auto fail=[&](esp_err_t e){return observed->read_error=e;};
    if(!observed->RecordPath(path))return fail(ESP_ERR_INVALID_ARG);
    auto e=Check(budget);if(e!=ESP_OK)return fail(e);
    const size_t row_bytes=domain==RecoveryJournalDomain::kWord?kRecoveryWordRecordBytes:kRecoveryNoteRecordBytes;
    struct stat before{};
    if(stat(path,&before)!=0){observed->absent=errno==ENOENT;return fail(observed->absent?ESP_ERR_NOT_FOUND:ESP_FAIL);}
    const uint64_t replay_limit=kRecoveryJournalMaxRecords*row_bytes;
    const uint64_t read_limit=mode==ReadMode::kSelect||mode==ReadMode::kBoot?replay_limit:kStorageEvidenceMaxFileBytes;
    if(!S_ISREG(before.st_mode)||before.st_size<0||static_cast<uint64_t>(before.st_size)>read_limit)return fail(ESP_ERR_INVALID_SIZE);
    observed->size=before.st_size;
    e=Check(budget);if(e!=ESP_OK)return fail(e);
    File file;file.fd=open(path,O_RDONLY);if(file.fd<0)return fail(errno==ENOMEM?ESP_ERR_NO_MEM:ESP_FAIL);
    struct stat opened{};if(fstat(file.fd,&opened)!=0||!Same(before,opened))return fail(ESP_FAIL);
    RecoveryJournal parsed;
    const bool boot=mode==ReadMode::kBoot;
    const bool unpublished=mode==ReadMode::kTemporary;
    esp_err_t decode=ESP_OK;
    const bool reduce=!boot&&!unpublished&&mode!=ReadMode::kConflictScan;
    if(reduce){
        decode=observed->size>replay_limit?ESP_ERR_NO_MEM:parsed.Begin(domain,observed->size/row_bytes);
        if(decode!=ESP_OK&&mode==ReadMode::kSelect)return fail(decode);
    }
    const bool inspect_frames=scan&&observed->size<=replay_limit;
    Hash hash,observation_hash;
    if(!boot&&mbedtls_sha256_starts(&hash.context,0)!=0)return fail(ESP_FAIL);
    if(inspect_frames&&mbedtls_sha256_starts(&observation_hash.context,0)!=0)return fail(ESP_FAIL);
    RecoveryJournalFrameScan frames;
    uint8_t scratch[512];
    RecoveryJournalRecord row;
    size_t offset=0,used=0;
    for(;;){
        e=Check(budget);if(e!=ESP_OK)return fail(e);
        const size_t want=offset<observed->size?std::min<size_t>(sizeof(scratch),observed->size-offset):1;
        const ssize_t got=read(file.fd,scratch,want);
        if(got<0){if(errno==EINTR)continue;return fail(ESP_FAIL);}
        if(offset==observed->size){if(got!=0)return fail(ESP_FAIL);break;}
        if(got==0||static_cast<size_t>(got)>want)return fail(ESP_FAIL);
        if(!boot&&mbedtls_sha256_update(&hash.context,scratch,got)!=0)return fail(ESP_FAIL);
        size_t at=0;
        while(!unpublished&&at<static_cast<size_t>(got)){
            const size_t take=std::min(row_bytes-used,static_cast<size_t>(got)-at);
            std::memcpy(row.raw.data()+used,scratch+at,take);at+=take;used+=take;
            if(used==row_bytes){
                if(decode==ESP_OK&&(boot||reduce))decode=boot?CheckRecoveryJournalRecordHeader(domain,row.raw.data(),row_bytes):
                    parsed.Feed(row.raw.data(),row_bytes);
                if(inspect_frames){
                    const auto shape=CheckRecoveryJournalRecordShape(domain,row);
                    const size_t first=offset+at-row_bytes;
                    if(visitor&&shape==ESP_OK){
                        e=visitor->visit(row,first,visitor->context);
                        if(e!=ESP_OK)return fail(e);
                    }
                    if(shape==ESP_ERR_INVALID_CRC)++frames.damaged;
                    else if(shape!=ESP_OK)++frames.unsupported;
                    else if(row.kind()!=1)++frames.markers;
                    else{
                        const uint8_t le[]{uint8_t(first),uint8_t(first>>8),uint8_t(first>>16),uint8_t(first>>24)};
                        if(mbedtls_sha256_update(&observation_hash.context,le,sizeof(le))!=0||
                           mbedtls_sha256_update(&observation_hash.context,row.raw.data(),row_bytes)!=0)return fail(ESP_FAIL);
                        ++frames.observations;
                    }
                }
                used=0;
            }
        }
        offset+=got;
    }
    if(decode==ESP_OK&&reduce){
        if(used)decode=ESP_ERR_INVALID_SIZE;
        else{
            decode=parsed.Finish();
            // Complete canonical rows exceeding this runtime's live capacity
            // are unsupported material, not corrupt bytes authorizing backup.
            // Preserve the native decoder's size result for its other callers.
            const auto& summary=parsed.summary();
            const size_t live_capacity=domain==RecoveryJournalDomain::kWord?kWordObservationOutboxCapacity:kNoteObservationOutboxCapacity;
            if(decode==ESP_ERR_INVALID_SIZE&&summary.pending+summary.suspended>live_capacity)decode=ESP_ERR_INVALID_STATE;
        }
    }
    struct stat after{},named{};
    if(fstat(file.fd,&after)!=0||stat(path,&named)!=0||!Same(before,after)||!Same(before,named))return fail(ESP_FAIL);
    if(!file.Close())return fail(ESP_FAIL);
    e=Check(budget);if(e!=ESP_OK)return fail(e);
    uint8_t digest[32];
    if(!boot){
        if(mbedtls_sha256_finish(&hash.context,digest)!=0)return fail(ESP_FAIL);
        std::memcpy(observed->sha256.data(),digest,sizeof(digest));
    }
    if(inspect_frames){
        if(mbedtls_sha256_finish(&observation_hash.context,frames.observations_sha256.data())!=0)return fail(ESP_FAIL);
        frames.tail_bytes=used;
        frames.complete=true;
    }
    observed->bytes_read=true;observed->read_error=ESP_OK;observed->decode_error=decode;
    e=Check(budget);if(e!=ESP_OK)return fail(e);
    if(inspect_frames)*scan=frames;
    if(decode==ESP_OK&&output)output->Swap(parsed);
    return decode;
}
bool Corrupt(const RecoverySessionSourceObservation& p){
    if(p.absent&&p.read_error==ESP_ERR_NOT_FOUND)return true;
    return p.bytes_read&&p.read_error==ESP_OK&&(p.decode_error==ESP_ERR_INVALID_CRC||p.decode_error==ESP_ERR_INVALID_VERSION||p.decode_error==ESP_ERR_INVALID_RESPONSE||p.decode_error==ESP_ERR_INVALID_SIZE);
}
bool SourceIdle(){
    return esp_spiffs_mounted("storage")&&!HasActiveStorageTempFileLease()&&!HasActivePackStreamPath();
}
RecoveryJournalCopyState Classify(const RecoverySessionSourceObservation& seen,bool temporary){
    using State=RecoveryJournalCopyState;
    if(seen.absent&&seen.read_error==ESP_ERR_NOT_FOUND)return State::kAbsent;
    if(seen.read_error==ESP_ERR_NO_MEM||seen.read_error==ESP_ERR_INVALID_SIZE)return State::kLimit;
    if(!seen.bytes_read||seen.read_error!=ESP_OK)return State::kIoUncertain;
    if(temporary)return State::kUnpublished;
    if(seen.decode_error==ESP_OK)return State::kReadable;
    if(seen.decode_error==ESP_ERR_NO_MEM)return State::kLimit;
    if(Corrupt(seen))return State::kDamaged;
    return State::kUnsupported;
}

namespace values=protocol::outbox::values;
struct DamagedSelection {
    RecoveryJournalDomain domain;
    std::array<char,37> session;
    std::array<RecoveryDamagedObservationPin,kRecoveryDamagedSelectionMax> pins{};
    std::array<RecoveryJournalRecord,kRecoveryDamagedSelectionMax> frames{};
    std::bitset<kRecoveryDamagedSelectionMax> found;
    size_t count;
    size_t role=0;
    size_t frame_bytes;
};
struct FreeSelection {
    void operator()(DamagedSelection* value) const {heap_caps_free(value);}
};

esp_err_t VisitDamaged(const RecoveryJournalRecord& row,uint32_t offset,void* context){
    auto& review=*static_cast<DamagedSelection*>(context);
    const auto request=std::string_view(row.request_id(review.domain));
    const bool observation=row.kind()==1;
    const bool published=review.role<static_cast<size_t>(RecoveryJournalCopyRole::kTemporary);
    const bool rejected=review.role>=kRecoveryJournalCopies;
    const auto sid=observation?std::string_view(row.session_id(review.domain)):std::string_view{};
    const std::string_view expected_session(review.session.data(),36);
    const bool same_session=observation&&values::SameUuid(sid,expected_session);
    const auto sequence=observation?row.sequence(review.domain):0;
    for(size_t i=0;i<review.count;++i){
        const auto& pin=review.pins[i];
        const bool selected=published&&review.role==static_cast<size_t>(pin.role)&&offset==pin.offset;
        const bool same_request=request==pin.request_id.data();
        if(!observation){
            if(selected||(same_request&&row.kind()==3))return ESP_ERR_INVALID_RESPONSE;
            continue;
        }
        const bool same_sequence=same_session&&sequence==pin.sequence;
        if(!selected&&!same_request&&!same_sequence)continue;
        if(rejected||!same_request||!same_sequence||sid!=expected_session)
            return ESP_ERR_INVALID_RESPONSE;
        Hash hash;
        std::array<uint8_t,32> digest;
        if(mbedtls_sha256_starts(&hash.context,0)!=0||
           mbedtls_sha256_update(&hash.context,row.raw.data(),review.frame_bytes)!=0||
           mbedtls_sha256_finish(&hash.context,digest.data())!=0)return ESP_FAIL;
        if(digest!=pin.sha256)return ESP_ERR_INVALID_CRC;
        if(selected){
            review.frames[i]=row;
            review.found.set(i);
        }
    }
    return ESP_OK;
}
}

esp_err_t ReadRecoveryDamagedJournalOnOwner(RecoveryJournalDomain domain,
    const std::array<char,37>& session_id,const RecoveryDamagedObservationPin* pins,size_t count,
    const RecoverySessionSourceBudget& input,RecoveryJournal* output,std::array<uint8_t,32>* proof){
    if(!output||!proof||!pins||count==0||count>kRecoveryDamagedSelectionMax||
       !RecoveryJournalCopyPath(domain,RecoveryJournalCopyRole::kPrimary)||
       session_id.back()!=0||!values::Uuid(std::string_view(session_id.data(),36)))return ESP_ERR_INVALID_ARG;
    if(g_reading.test_and_set(std::memory_order_acquire))return ESP_ERR_INVALID_STATE;
    Release release;
    const auto budget=input;
    StorageEvidenceBootContext boot;
    if(!services::IsStorageServiceTask()||ReadStorageEvidenceBootContextOnOwner(&boot)!=ESP_OK||
       boot.preservation_only||boot.observed_generation!=kStorageSchemaGeneration||!SourceIdle())return ESP_ERR_INVALID_STATE;
    const bool word=domain==RecoveryJournalDomain::kWord;
    const size_t frame_bytes=word?kRecoveryWordRecordBytes:kRecoveryNoteRecordBytes;
    auto* storage=heap_caps_malloc(sizeof(DamagedSelection),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
    if(!storage)return ESP_ERR_NO_MEM;
    std::unique_ptr<DamagedSelection,FreeSelection> review(new(storage) DamagedSelection{domain,session_id,{}, {}, {}, count,0,frame_bytes});
    std::copy_n(pins,count,review->pins.begin());
    for(size_t i=0;i<count;++i){
        const auto& pin=review->pins[i];
        if(!IsPublishedRecoveryJournalCopy(pin.role)||pin.offset%frame_bytes||pin.offset/frame_bytes>=kRecoveryJournalMaxRecords||
           pin.request_id.back()!=0||!values::RequestId(pin.request_id.data())||pin.sequence>=protocol::v3::kMaxSafeJsonInteger||
           std::none_of(pin.sha256.begin(),pin.sha256.end(),[](uint8_t byte){return byte!=0;}))return ESP_ERR_INVALID_ARG;
        for(size_t j=0;j<i;++j){
            const auto& earlier=review->pins[j];
            if(earlier.sequence==pin.sequence||std::strcmp(earlier.request_id.data(),pin.request_id.data())==0||
               (earlier.role==pin.role&&earlier.offset==pin.offset))return ESP_ERR_INVALID_ARG;
        }
    }
    const char* rejected[][3]={{"/storage/wrej.v1","/storage/wrej.bak","/storage/wrej.tmp"},
                               {"/storage/nrej.v1","/storage/nrej.bak","/storage/nrej.tmp"}};
    const FrameVisitor visitor{VisitDamaged,review.get()};
    Hash fingerprint;
    if(mbedtls_sha256_starts(&fingerprint.context,0)!=0)return ESP_FAIL;
    bool any_damaged=false;
    for(size_t i=0;i<kRecoveryJournalCopies+3;++i){
        review->role=i;
        const auto role=static_cast<RecoveryJournalCopyRole>(i);
        const bool published=IsPublishedRecoveryJournalCopy(role);
        const char* path=i<kRecoveryJournalCopies?RecoveryJournalCopyPath(domain,role):rejected[word?0:1][i-kRecoveryJournalCopies];
        RecoverySessionSourceObservation file;
        RecoveryJournalFrameScan scan;
        const auto status=Read(path,domain,budget,nullptr,&file,published?ReadMode::kInspect:ReadMode::kConflictScan,&scan,&visitor);
        const uint8_t absent=file.absent&&status==ESP_ERR_NOT_FOUND;
        if(!absent){
            if(file.read_error!=ESP_OK)return file.read_error;
            if(!scan.complete||scan.unsupported)return ESP_ERR_INVALID_STATE;
            if(published){
                if(Classify(file,false)!=RecoveryJournalCopyState::kDamaged)return ESP_ERR_INVALID_STATE;
                any_damaged=true;
            }else if(scan.damaged||scan.tail_bytes)return ESP_ERR_INVALID_STATE;
        }
        if(mbedtls_sha256_update(&fingerprint.context,&absent,1)!=0||
           mbedtls_sha256_update(&fingerprint.context,file.sha256.data(),file.sha256.size())!=0||
           mbedtls_sha256_update(&fingerprint.context,scan.observations_sha256.data(),scan.observations_sha256.size())!=0)
            return ESP_FAIL;
    }
    if(!any_damaged||review->found.count()!=count)return ESP_ERR_NOT_FOUND;
    RecoveryJournal staged;
    auto error=staged.Begin(domain,count);if(error!=ESP_OK)return error;
    for(size_t i=0;i<count;++i){
        error=staged.Feed(review->frames[i].raw.data(),frame_bytes);if(error!=ESP_OK)return error;
        const auto& pin=review->pins[i];
        const uint8_t location[]{static_cast<uint8_t>(pin.role),uint8_t(pin.offset),uint8_t(pin.offset>>8),
            uint8_t(pin.offset>>16),uint8_t(pin.offset>>24)};
        if(mbedtls_sha256_update(&fingerprint.context,location,sizeof(location))!=0||
           mbedtls_sha256_update(&fingerprint.context,pin.sha256.data(),pin.sha256.size())!=0)return ESP_FAIL;
    }
    error=staged.Finish();if(error!=ESP_OK)return error;
    std::array<uint8_t,32> digest;
    if(mbedtls_sha256_finish(&fingerprint.context,digest.data())!=0)return ESP_FAIL;
    error=Check(budget);if(error!=ESP_OK)return error;
    output->Swap(staged);
    *proof=digest;
    return ESP_OK;
}
uint8_t ProbeRecoveryJournalBootHoldOnOwner(const RecoverySessionSourceBudget& input){
    if(!services::IsStorageServiceTask()||IsStorageEvidenceBootModeActive()||!SourceIdle())return 0;
    const auto budget=input;
    if(Check(budget)!=ESP_OK)return 0;
    const int64_t now=esp_timer_get_time();
    const RecoverySessionSourceBudget word_budget{
        now+(budget.deadline_us-now)/2,budget.cancelled,budget.context};
    uint8_t held=0;
    for(const auto domain:kJournalDomains){
        const auto& lane=domain==RecoveryJournalDomain::kWord?word_budget:budget;
        bool corrupt=false,decisive=true;
        for(size_t i=0;i<static_cast<size_t>(RecoveryJournalCopyRole::kTemporary);++i){
            RecoverySessionSourceObservation observed;
            const auto status=Read(RecoveryJournalCopyPath(domain,static_cast<RecoveryJournalCopyRole>(i)),
                domain,lane,nullptr,&observed,ReadMode::kBoot);
            if(observed.absent&&status==ESP_ERR_NOT_FOUND)continue;
            if(status==ESP_ERR_INVALID_CRC&&observed.bytes_read&&observed.read_error==ESP_OK)corrupt=true;
            else { decisive=false;break; }
        }
        if(decisive&&corrupt&&Check(lane)==ESP_OK)
            held|=domain==RecoveryJournalDomain::kWord?kWordJournalBootHold:kNoteJournalBootHold;
    }
    return held;
}

esp_err_t InspectRecoveryJournalCopiesOnOwner(RecoveryJournalDomain domain,const RecoverySessionSourceBudget& input,
    RecoveryJournalCopies* result){
    if(!result||!RecoveryJournalCopyPath(domain,RecoveryJournalCopyRole::kPrimary))return ESP_ERR_INVALID_ARG;
    if(g_reading.test_and_set(std::memory_order_acquire))return ESP_ERR_INVALID_STATE;
    Release release;
    *result={};
    const auto budget=input;
    StorageEvidenceBootContext boot;
    if(!services::IsStorageServiceTask()||ReadStorageEvidenceBootContextOnOwner(&boot)!=ESP_OK||
        boot.preservation_only||boot.observed_generation!=kStorageSchemaGeneration||!SourceIdle())return ESP_ERR_INVALID_STATE;
    RecoveryJournalCopies staged;
    for(size_t i=0;i<staged.files.size();++i){
        const auto role=static_cast<RecoveryJournalCopyRole>(i);
        const bool temporary=role==RecoveryJournalCopyRole::kTemporary;
        (void)Read(RecoveryJournalCopyPath(domain,role),domain,budget,nullptr,&staged.files[i],
            temporary?ReadMode::kTemporary:ReadMode::kInspect,temporary?nullptr:&staged.scans[i]);
        const auto status=Check(budget);if(status!=ESP_OK)return status;
        staged.states[i]=Classify(staged.files[i],temporary);
    }
    *result=staged;
    return ESP_OK;
}

esp_err_t VerifyStorageEvidenceOutboxOnOwner(const StorageEvidenceOutboxPins& pins,
    bool (*cancelled)(void*),void* context,int64_t deadline_us,StorageEvidenceOutboxStatuses* result){
    if(!result)return ESP_ERR_INVALID_ARG;
    *result={};
    StorageEvidenceOutboxStatuses staged;
    const RecoverySessionSourceBudget budget{deadline_us,cancelled,context};
    for(size_t d=0;d<staged.size();++d){
        RecoveryJournalCopies originals;
        const auto error=InspectRecoveryJournalCopiesOnOwner(kJournalDomains[d],budget,&originals);
        if(error!=ESP_OK)return error;
        auto& status=staged[d];
        status.states=originals.states;
        status.archive_matches=true;
        bool any_present=false, readable=false, eligible=true, any_damaged=false;
        uint32_t intact=0;
        for(size_t i=0;i<pins[d].size();++i){
            const auto& file=originals.files[i];
            const auto& pin=pins[d][i];
            const auto state=status.states[i];
            status.bytes[i]=file.size;
            if(state==RecoveryJournalCopyState::kAbsent){
                status.archive_matches&=pin.presence==StorageEvidenceFilePresence::kAbsent;
            }else{
                any_present=true;
                status.archive_matches&=pin.presence==StorageEvidenceFilePresence::kPresent&&file.bytes_read&&
                    file.read_error==ESP_OK&&pin.bytes==file.size&&pin.sha256==file.sha256;
                readable|=state==RecoveryJournalCopyState::kReadable;
            }
            if(IsPublishedRecoveryJournalCopy(static_cast<RecoveryJournalCopyRole>(i))&&
               state!=RecoveryJournalCopyState::kAbsent){
                const auto& scan=originals.scans[i];
                any_damaged|=state==RecoveryJournalCopyState::kDamaged;
                eligible&=state==RecoveryJournalCopyState::kDamaged&&scan.complete&&scan.unsupported==0;
                intact+=scan.observations;
            }
        }
        status.held=status.archive_matches&&any_present&&!readable;
        status.damaged_frames_scanned=status.held&&eligible&&any_damaged;
        if(status.damaged_frames_scanned)status.intact_observation_frames=intact;
    }
    const auto error=Check(budget);if(error!=ESP_OK)return error;
    *result=staged;
    return ESP_OK;
}

esp_err_t ReadRecoveryJournalOnOwner(const RecoveryJournalSourceRequest& request,
    const RecoverySessionSourceBudget& budget,RecoveryJournal* output,RecoveryJournalSourceProof* proof){
    if(!output||!proof)return ESP_ERR_INVALID_ARG;
    if(g_reading.test_and_set(std::memory_order_acquire))return ESP_ERR_INVALID_STATE;
    Release release;const auto retained=request;const auto retained_budget=budget;
    *proof={};proof->role=retained.role;
    const auto fail=[&](esp_err_t e){proof->source_bytes_decoded=false;return proof->error=e;};
    const bool word=retained.domain==RecoveryJournalDomain::kWord;
    if((!word&&retained.domain!=RecoveryJournalDomain::kNote)||!IsPublishedRecoveryJournalCopy(retained.role)||
       retained_budget.deadline_us<=0||retained.expected_bytes>kRecoveryJournalMaxRecords*(word?kRecoveryWordRecordBytes:kRecoveryNoteRecordBytes))return fail(ESP_ERR_INVALID_ARG);
    if(!services::IsStorageServiceTask())return fail(ESP_ERR_INVALID_STATE);
    auto e=Check(retained_budget);if(e!=ESP_OK)return fail(e);
    StorageEvidenceBootContext boot;
    if(ReadStorageEvidenceBootContextOnOwner(&boot)!=ESP_OK||boot.preservation_only||boot.observed_generation!=kStorageSchemaGeneration||
       !esp_spiffs_mounted("storage")||HasActiveStorageTempFileLease()||HasActivePackStreamPath())return fail(ESP_ERR_INVALID_STATE);
    RecoverySessionSourceObservation* earlier[]{&proof->primary,&proof->interrupted};
    for(size_t i=0;i<static_cast<size_t>(retained.role);++i){
        const auto role=static_cast<RecoveryJournalCopyRole>(i);
        auto& observed=*earlier[i];
        e=Read(RecoveryJournalCopyPath(retained.domain,role),retained.domain,retained_budget,nullptr,&observed);
        if(!Corrupt(observed))return fail(e==ESP_OK?ESP_ERR_INVALID_STATE:e);
    }
    RecoveryJournal parsed;
    e=Read(RecoveryJournalCopyPath(retained.domain,retained.role),retained.domain,retained_budget,&parsed,&proof->selected);
    if(retained.role==RecoveryJournalCopyRole::kPrimary)proof->primary=proof->selected;
    if(e!=ESP_OK)return fail(e);
    if(proof->selected.size!=retained.expected_bytes||proof->selected.sha256!=retained.expected_sha256)return fail(ESP_ERR_INVALID_CRC);
    e=Check(retained_budget);if(e!=ESP_OK)return fail(e);
    output->Swap(parsed);proof->source_bytes_decoded=true;return proof->error=ESP_OK;
}
} // namespace wqn::runtime
