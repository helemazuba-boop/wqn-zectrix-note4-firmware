#include "runtime/recovery_install_material.h"

#include <algorithm>
#include <bitset>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_spiffs.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "note_store.h"
#include "runtime/pack_stream_path_lease.h"
#include "runtime/recovery_journal.h"
#include "runtime/storage_schema.h"
#include "runtime/storage_temp_file_lease.h"
#include "services/storage_service.h"
#include "word_study_store.h"

namespace wqn::runtime {
namespace {
constexpr char kBundle[] = "/storage/r08repair-v2.txn";
constexpr char kScratch[] = "/storage/r08repair-v2.tmp";
constexpr uint8_t kBundleTag[]{'W','Q','N','R','0','8','T',2};
constexpr std::string_view kMount = "/storage/";

struct File {
    int fd = -1;
    ~File() { if (fd>=0) (void)close(fd); }
    bool Close() {
        const int previous=fd;
        fd=-1;
        return close(previous)==0;
    }
};

struct Scratch {
    File file;
    bool created = false;
    ~Scratch() {
        if (file.fd>=0) (void)file.Close();
        if (created) (void)unlink(kScratch);
    }
};

struct Hash {
    mbedtls_sha256_context context;
    Hash() { mbedtls_sha256_init(&context); }
    ~Hash() { mbedtls_sha256_free(&context); }
};

template<class Bytes> bool Nonzero(const Bytes& bytes)
{
    return std::any_of(bytes.begin(),bytes.end(),[](uint8_t value){return value!=0;});
}

class Reader {
public:
    Reader(const uint8_t* bytes,size_t size) : bytes_(bytes), left_(size) {}
    bool Take(void* data,size_t count) {
        if (count>left_) return false;
        std::memcpy(data,bytes_,count);
        bytes_+=count;
        left_-=count;
        return true;
    }
    template<class T,size_t N> bool Take(std::array<T,N>& data) {
        static_assert(sizeof(T)==1);
        return Take(data.data(),data.size());
    }
    bool Byte(uint8_t& value) { return Take(&value,1); }
    bool Size(uint32_t& value) {
        uint8_t bytes[4];
        if (!Take(bytes,sizeof(bytes))) return false;
        value=uint32_t(bytes[0]) | uint32_t(bytes[1])<<8 | uint32_t(bytes[2])<<16 | uint32_t(bytes[3])<<24;
        return true;
    }
    bool End() const { return left_==0; }
private:
    const uint8_t* bytes_;
    size_t left_;
};

const char* TargetPath(RecoveryCandidateDomain domain,uint8_t index,std::string_view basename)
{
    const auto matches=[&](const char* path) {
        const std::string_view text=path;
        return text.substr(0,kMount.size())==kMount && text.substr(kMount.size())==basename;
    };
    if (index==0) {
        const auto journal=domain==RecoveryCandidateDomain::kWord ? RecoveryJournalDomain::kWord : RecoveryJournalDomain::kNote;
        const char* path=RecoveryJournalCopyPath(journal,RecoveryJournalCopyRole::kPrimary);
        return matches(path)?path:nullptr;
    }
    if (domain==RecoveryCandidateDomain::kNote) {
        const auto* path=RetainedNoteSessionPath(false);
        return matches(path)?path:nullptr;
    }
    for (uint8_t mode=0;mode<kRecoveryCandidateReviewSessions;++mode) {
        const auto* path=RetainedWordSessionPath(static_cast<protocol::word_study_v1::Mode>(mode),false);
        if (path && matches(path)) return path;
    }
    return nullptr;
}

esp_err_t Check(const RecoveryCandidateBudget& budget)
{
    if (budget.cancelled && budget.cancelled(budget.context)) return ESP_ERR_INVALID_STATE;
    return esp_timer_get_time()<budget.deadline_us ? ESP_OK : ESP_ERR_TIMEOUT;
}

esp_err_t Admit(const RecoveryCandidateBudget& budget)
{
    if (!services::IsStorageServiceTask() || !esp_spiffs_mounted("storage") ||
        HasActiveStorageTempFileLease() || HasActivePackStreamPath()) return ESP_ERR_INVALID_STATE;
    StorageEvidenceBootContext boot;
    const auto error=ReadStorageEvidenceBootContextOnOwner(&boot);
    if (error!=ESP_OK) return error;
    if (boot.preservation_only || boot.observed_generation!=kStorageSchemaGeneration) return ESP_ERR_INVALID_STATE;
    return Check(budget);
}

esp_err_t Write(int fd,const uint8_t* bytes,size_t size,const RecoveryCandidateBudget& budget)
{
    while (size) {
        const auto error=Check(budget);
        if (error!=ESP_OK) return error;
        const size_t count=std::min(size,size_t(512));
        const ssize_t written=write(fd,bytes,count);
        if (written<0 && errno==EINTR) continue;
        if (written<0 && errno==ENOSPC) return ESP_ERR_NO_MEM;
        if (written<=0 || static_cast<size_t>(written)>count) return ESP_FAIL;
        bytes+=written;
        size-=static_cast<size_t>(written);
    }
    return ESP_OK;
}

esp_err_t Read(int fd,uint8_t* bytes,size_t size,const RecoveryCandidateBudget& budget)
{
    while (size) {
        const auto error=Check(budget);
        if (error!=ESP_OK) return error;
        const ssize_t got=read(fd,bytes,size);
        if (got<0 && errno==EINTR) continue;
        if (got<=0 || static_cast<size_t>(got)>size) return ESP_ERR_INVALID_SIZE;
        bytes+=got;
        size-=static_cast<size_t>(got);
    }
    return ESP_OK;
}

esp_err_t Section(int fd,uint32_t size,const std::array<uint8_t,32>& expected,
    const RecoveryCandidateBudget& budget,int copy=-1)
{
    Hash sha;
    if (mbedtls_sha256_starts(&sha.context,0)!=0) return ESP_FAIL;
    uint8_t buffer[512];
    for (uint32_t offset=0;offset<size;) {
        const size_t count=std::min(size_t(size-offset),sizeof(buffer));
        auto error=Read(fd,buffer,count,budget);
        if (error!=ESP_OK) return error;
        if (mbedtls_sha256_update(&sha.context,buffer,count)!=0) return ESP_FAIL;
        if (copy>=0 && (error=Write(copy,buffer,count,budget))!=ESP_OK) return error;
        offset+=count;
    }
    std::array<uint8_t,32> digest;
    if (mbedtls_sha256_finish(&sha.context,digest.data())!=0) return ESP_FAIL;
    return digest==expected?ESP_OK:ESP_ERR_INVALID_CRC;
}

bool ExactSize(int fd,uint64_t size)
{
    struct stat observed{};
    return fstat(fd,&observed)==0 && S_ISREG(observed.st_mode) &&
        observed.st_size>=0 && static_cast<uint64_t>(observed.st_size)==size;
}

esp_err_t CopyOriginal(const RecoveryInstallTarget& target,int copy,const RecoveryCandidateBudget& budget)
{
    const auto& pin=target.original;
    File source;
    source.fd=open(target.path,O_RDONLY);
    if (pin.presence==StorageEvidenceFilePresence::kAbsent)
        return source.fd<0 && errno==ENOENT ? ESP_OK : ESP_ERR_INVALID_STATE;
    if (source.fd<0 || !ExactSize(source.fd,pin.bytes)) return ESP_ERR_INVALID_STATE;
    const auto error=Section(source.fd,pin.bytes,pin.sha256,budget,copy);
    if (error!=ESP_OK) return error;
    return ExactSize(source.fd,pin.bytes) && source.Close()?ESP_OK:ESP_FAIL;
}

uint16_t Little16(const uint8_t* value)
{
    return value[0]|uint16_t(value[1])<<8;
}

void Put16(uint8_t* out,uint16_t value)
{
    out[0]=value&0xff;
    out[1]=value>>8;
}

bool Seek(int fd,off_t offset)
{
    return lseek(fd,offset,SEEK_SET)==offset;
}

esp_err_t LocateCandidateJournal(int fd,off_t wire_start,const RecoveryInstallPlanView& view,
    const RecoveryCandidateBudget& budget,off_t* journal_start)
{
    // The complete WQC wire already matched the approved plan SHA. Locate
    // and bound the journal payload before using its native record bytes.
    uint8_t header[kRecoveryCandidateFileHeaderBytes];
    uint64_t at=kRecoveryCandidateHeaderBytes;
    for (uint8_t ordinal=0;ordinal<3;++ordinal) {
        if (at+sizeof(header)>view.candidate_wire_bytes || !Seek(fd,wire_start+at)) return ESP_ERR_INVALID_SIZE;
        const auto error=Read(fd,header,sizeof(header),budget);
        if (error!=ESP_OK) return error;
        if (std::memcmp(header,"WQCF",4)!=0 || Little16(header+4)!=ordinal ||
            header[6]!=ordinal+1 || Little16(header+7)!=0) return ESP_ERR_INVALID_RESPONSE;
        uint64_t size=0;
        for (unsigned i=0;i<8;++i) size|=uint64_t(header[9+i])<<(8*i);
        at+=sizeof(header);
        if (!size || size>view.candidate_wire_bytes-at) return ESP_ERR_INVALID_SIZE;
        if (ordinal==2) {
            if (size!=view.targets[0].candidate_bytes ||
                !std::equal(view.targets[0].candidate_sha256.begin(),view.targets[0].candidate_sha256.end(),header+17))
                return ESP_ERR_INVALID_CRC;
            *journal_start=wire_start+at;
            return ESP_OK;
        }
        at+=size;
    }
    return ESP_ERR_INVALID_RESPONSE;
}

struct AckPointersDeleter {
    void operator()(const RecoveryJournalRecord** pointers) const { heap_caps_free(pointers); }
};

esp_err_t VerifyDispositions(int fd,off_t wire_start,off_t proof_start,
    const RecoveryInstallPlanView& view,const RecoveryCandidateBudget& budget)
{
    const uint8_t sessions=view.count-1;
    uint8_t head[2+2*kRecoveryCandidateReviewSessions];
    const size_t head_bytes=2+2*sessions;
    auto error=Read(fd,head,head_bytes,budget);
    if (error!=ESP_OK) return error;
    const uint16_t records=Little16(head);
    if (!records || records>kRecoveryJournalMaxRecords) return ESP_ERR_INVALID_SIZE;
    size_t rows=0;
    for (uint8_t slot=0;slot<sessions;++slot) {
        const auto count=Little16(head+2+2*slot);
        if (!count) return ESP_ERR_INVALID_SIZE;
        rows+=count;
    }
    if (rows>records || !ExactSize(fd,proof_start+head_bytes+rows*kRecoveryInstallEvidenceRowBytes))
        return ESP_ERR_INVALID_SIZE;
    off_t journal_start=0;
    error=LocateCandidateJournal(fd,wire_start,view,budget,&journal_start);
    if (error!=ESP_OK) return error;
    const bool word=view.domain==RecoveryCandidateDomain::kWord;
    const auto domain=word?RecoveryJournalDomain::kWord:RecoveryJournalDomain::kNote;
    const size_t stride=word?kRecoveryWordRecordBytes:kRecoveryNoteRecordBytes;
    const size_t candidate_size=view.targets[0].candidate_bytes;
    if (candidate_size%stride || candidate_size/stride<=records ||
        candidate_size/stride>kRecoveryJournalMaxRecords) return ESP_ERR_INVALID_SIZE;
    const size_t suffix=candidate_size/stride-records;
    RecoveryJournal journal;
    if ((error=journal.Begin(domain,records))!=ESP_OK) return error;
    if (!Seek(fd,journal_start)) return ESP_FAIL;
    RecoveryJournalRecord native;
    for (uint16_t i=0;i<records;++i) {
        if ((error=Read(fd,native.raw.data(),stride,budget))!=ESP_OK) return error;
        if ((error=journal.Feed(native.raw.data(),stride))!=ESP_OK) return error;
    }
    if ((error=journal.Finish())!=ESP_OK) return error;
    const auto* first=journal.source_observation(0);
    if (!first || suffix>journal.summary().pending || !Seek(fd,proof_start+head_bytes))
        return ESP_ERR_INVALID_RESPONSE;
    std::bitset<kRecoveryJournalMaxRecords> pending,seen;
    for (size_t i=0;i<journal.summary().pending;++i)
        pending.set(journal.record(RecoveryJournalGroup::kPending,i)-first);
    std::unique_ptr<const RecoveryJournalRecord*[],AckPointersDeleter> approved(
        static_cast<const RecoveryJournalRecord**>(heap_caps_malloc(
            suffix*sizeof(RecoveryJournalRecord*),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT)));
    if (!approved) return ESP_ERR_NO_MEM;
    size_t acks=0;
    Hash aggregate;
    constexpr uint8_t batch[]="WQN-R08-DISPOSITIONS-BATCH-1";
    constexpr uint8_t single[]="WQN-R08-DISPOSITIONS-1";
    if (sessions>1 && (mbedtls_sha256_starts(&aggregate.context,0)!=0 ||
        mbedtls_sha256_update(&aggregate.context,batch,sizeof(batch)-1)!=0 ||
        mbedtls_sha256_update(&aggregate.context,&sessions,1)!=0)) return ESP_FAIL;
    std::array<uint8_t,32> digest;
    const auto domain_byte=static_cast<uint8_t>(domain);
    for (uint8_t slot=0;slot<sessions;++slot) {
        Hash session;
        if (mbedtls_sha256_starts(&session.context,0)!=0 ||
            mbedtls_sha256_update(&session.context,single,sizeof(single)-1)!=0 ||
            mbedtls_sha256_update(&session.context,&domain_byte,1)!=0) return ESP_FAIL;
        const auto count=Little16(head+2+2*slot);
        uint16_t previous=0;
        for (uint16_t i=0;i<count;++i) {
            RecoveryInstallEvidenceRow raw;
            if ((error=Read(fd,raw.data(),raw.size(),budget))!=ESP_OK) return error;
            RecoveryInstallDisposition decision;
            if (!DecodeRecoveryInstallDisposition(raw,&decision) ||
                decision.fact_index>=journal.source_observation_count() ||
                seen.test(decision.fact_index) || (i && decision.fact_index<=previous))
                return ESP_ERR_INVALID_RESPONSE;
            const auto* item=journal.source_observation(decision.fact_index);
            seen.set(decision.fact_index);
            previous=decision.fact_index;
            if (decision.append_ack) {
                if (acks>=suffix || !pending.test(decision.fact_index)) return ESP_ERR_INVALID_RESPONSE;
                approved[acks++]=item;
            }
            const uint8_t flags[]{decision.state,uint8_t(decision.append_ack)};
            if (mbedtls_sha256_update(&session.context,flags,sizeof(flags))!=0 ||
                mbedtls_sha256_update(&session.context,item->raw.data(),stride)!=0 ||
                (decision.state==2 && mbedtls_sha256_update(&session.context,
                    reinterpret_cast<const uint8_t*>(decision.observation_id.data()),decision.observation_id.size())!=0))
                return ESP_FAIL;
        }
        if (mbedtls_sha256_finish(&session.context,digest.data())!=0 ||
            (sessions>1 && mbedtls_sha256_update(&aggregate.context,digest.data(),digest.size())!=0)) return ESP_FAIL;
    }
    if (sessions>1 && mbedtls_sha256_finish(&aggregate.context,digest.data())!=0) return ESP_FAIL;
    if (digest!=view.dispositions_sha256) return ESP_ERR_INVALID_CRC;
    if (acks!=suffix || !Seek(fd,journal_start+size_t(records)*stride)) return ESP_ERR_INVALID_RESPONSE;
    auto* const begin=approved.get();
    auto* const end=begin+acks;
    const auto id=[domain](const RecoveryJournalRecord* row) { return row->request_id(domain); };
    std::sort(begin,end,[&](const auto* left,const auto* right) { return std::strcmp(id(left),id(right))<0; });
    for (size_t i=1;i<acks;++i)
        if (std::strcmp(id(begin[i-1]),id(begin[i]))==0) return ESP_ERR_INVALID_RESPONSE;
    const auto lookup=[&](const char* key) {
        return std::lower_bound(begin,end,key,
            [&](const auto* row,const char* name) { return std::strcmp(id(row),name)<0; });
    };
    for (const auto group:{RecoveryJournalGroup::kAcknowledged,RecoveryJournalGroup::kSuspended}) {
        const size_t count=group==RecoveryJournalGroup::kAcknowledged?
            journal.summary().acknowledged:journal.summary().suspended;
        for (size_t i=0;i<count;++i) {
            if ((error=Check(budget))!=ESP_OK) return error;
            const auto* key=id(journal.record(group,i));
            const auto match=lookup(key);
            if (match!=end && std::strcmp(id(*match),key)==0) return ESP_ERR_INVALID_RESPONSE;
        }
    }
    pending.reset();
    for (size_t i=0;i<suffix;++i) {
        if ((error=Read(fd,native.raw.data(),stride,budget))!=ESP_OK) return error;
        if ((error=ValidateRecoveryCandidateAck(domain,native))!=ESP_OK) return error;
        const auto key=id(&native);
        const auto match=lookup(key);
        if (match==end || std::strcmp(id(*match),key)!=0 || pending.test(match-begin))
            return ESP_ERR_INVALID_RESPONSE;
        pending.set(match-begin);
    }
    return Check(budget);
}

esp_err_t ReadBundle(const char* path,const std::array<uint8_t,32>& plan_sha256,const RecoveryCandidateBudget& budget)
{
    File file;
    file.fd=open(path,O_RDONLY);
    if (file.fd<0) return errno==ENOENT?ESP_ERR_NOT_FOUND:ESP_FAIL;
    uint8_t head[sizeof(kBundleTag)+2];
    auto error=Read(file.fd,head,sizeof(head),budget);
    if (error!=ESP_OK) return error;
    if (!std::equal(std::begin(kBundleTag),std::end(kBundleTag),head)) return ESP_ERR_INVALID_RESPONSE;
    RecoveryInstallPlan plan;
    plan.bytes=head[sizeof(kBundleTag)] | uint16_t(head[sizeof(kBundleTag)+1])<<8;
    plan.sha256=plan_sha256;
    if (!plan.bytes || plan.bytes>plan.wire.size()) return ESP_ERR_INVALID_SIZE;
    error=Read(file.fd,plan.wire.data(),plan.bytes,budget);
    if (error!=ESP_OK) return error;
    RecoveryInstallPlanView view;
    error=DecodeRecoveryInstallPlan(plan,&view);
    if (error!=ESP_OK) return error;
    const off_t wire_start=sizeof(head)+plan.bytes;
    off_t proof_start=wire_start+view.candidate_wire_bytes;
    for (uint8_t i=0;i<view.count;++i) proof_start+=view.targets[i].original.bytes;
    error=Section(file.fd,view.candidate_wire_bytes,view.candidate_wire_sha256,budget);
    if (error!=ESP_OK) return error;
    for (uint8_t i=0;i<view.count;++i) {
        const auto& pin=view.targets[i].original;
        if (pin.presence==StorageEvidenceFilePresence::kPresent &&
            (error=Section(file.fd,pin.bytes,pin.sha256,budget))!=ESP_OK) return error;
    }
    error=VerifyDispositions(file.fd,wire_start,proof_start,view,budget);
    if (error!=ESP_OK) return error;
    return file.Close()?Check(budget):ESP_FAIL;
}
} // namespace

esp_err_t DecodeRecoveryInstallPlan(const RecoveryInstallPlan& plan,RecoveryInstallPlanView* output)
{
    if (!output || !plan.bytes || plan.bytes>plan.wire.size()) return ESP_ERR_INVALID_ARG;
    std::array<uint8_t,32> digest;
    Hash sha;
    if (mbedtls_sha256_starts(&sha.context,0)!=0 ||
        mbedtls_sha256_update(&sha.context,plan.wire.data(),plan.bytes)!=0 ||
        mbedtls_sha256_finish(&sha.context,digest.data())!=0) return ESP_FAIL;
    if (digest!=plan.sha256) return ESP_ERR_INVALID_CRC;
    Reader input(plan.wire.data(),plan.bytes);
    std::array<char,sizeof(kRecoveryInstallPlanTag)-1> tag;
    uint8_t domain;
    if (!input.Take(tag) || std::string_view(tag.data(),tag.size())!=kRecoveryInstallPlanTag ||
        !input.Byte(domain) || (domain!=1 && domain!=2)) return ESP_ERR_INVALID_RESPONSE;
    RecoveryInstallPlanView view;
    view.domain=static_cast<RecoveryCandidateDomain>(domain);
    std::array<uint8_t,32> originals;
    std::array<char,64> context;
    if (!input.Take(view.source.capture_id) || !input.Take(view.source.mac) ||
        !input.Take(view.source.firmware_elf_sha256) || !input.Take(view.source_manifest_sha256) ||
        !input.Take(view.source_transcript_sha256) || !input.Take(view.candidate_manifest_sha256) ||
        !input.Size(view.candidate_wire_bytes) || !input.Take(view.candidate_wire_sha256) ||
        !input.Take(originals) || !input.Take(context) || !input.Take(view.dispositions_sha256) ||
        !input.Byte(view.count) || view.count<2 || view.count>view.targets.size() ||
        (view.domain==RecoveryCandidateDomain::kNote && view.count!=2) ||
        !Nonzero(view.source.capture_id) || !Nonzero(view.source_manifest_sha256) ||
        !Nonzero(view.source_transcript_sha256) || !Nonzero(view.candidate_manifest_sha256) ||
        !Nonzero(view.candidate_wire_sha256) || !Nonzero(originals) || !Nonzero(view.dispositions_sha256) ||
        !std::all_of(context.begin(),context.end(),[](char ch){return (ch>='0'&&ch<='9')||(ch>='a'&&ch<='f');}) ||
        view.candidate_wire_bytes<kRecoveryCandidateMinWireBytes ||
        view.candidate_wire_bytes>kRecoveryCandidateMaxWireBytes) return ESP_ERR_INVALID_RESPONSE;
    for (uint8_t i=0;i<view.count;++i) {
        auto& target=view.targets[i];
        uint8_t length,role,slot,present;
        char name[32];
        if (!input.Byte(length) || !length || length>=sizeof(name) || !input.Take(name,length) ||
            !input.Byte(role) || role!=static_cast<uint8_t>(i?RecoveryCandidateRole::kCheckpoint:RecoveryCandidateRole::kJournal) ||
            !input.Byte(slot) || slot!=(i?i-1:0) || !input.Byte(present) || present>1 ||
            !input.Size(target.original.bytes) || !input.Take(target.original.sha256) ||
            !input.Size(target.candidate_bytes) || !input.Take(target.candidate_sha256))
            return ESP_ERR_INVALID_RESPONSE;
        target.path=TargetPath(view.domain,i,{name,length});
        target.original.presence=present?StorageEvidenceFilePresence::kPresent:StorageEvidenceFilePresence::kAbsent;
        if (!target.path || !target.candidate_bytes || target.candidate_bytes>kRecoveryCandidateMaxFileBytes ||
            target.original.bytes>kRecoveryCandidateMaxFileBytes || !Nonzero(target.candidate_sha256) ||
            Nonzero(target.original.sha256)!=bool(present) || (!present && target.original.bytes))
            return ESP_ERR_INVALID_RESPONSE;
        for (uint8_t prior=0;prior<i;++prior)
            if (std::strcmp(view.targets[prior].path,target.path)==0) return ESP_ERR_INVALID_RESPONSE;
    }
    if (!input.End()) return ESP_ERR_INVALID_RESPONSE;
    *output=view;
    return ESP_OK;
}

esp_err_t PreserveRecoveryInstallMaterialOnOwner(const RecoveryInstallPlan& plan,
    const RecoveryCandidateStage& stage,const RecoveryInstallEvidence& proof,const RecoveryCandidateBudget& budget)
{
    auto error=Admit(budget);
    if (error!=ESP_OK) return error;
    StorageRecoverySnapshot snapshot;
    error=InspectStorageRecovery(&snapshot);
    if (error!=ESP_OK) return error;
    if (snapshot.reset_policy!=StorageRecoveryResetPolicy::kAllowed ||
        snapshot.observed_generation!=kStorageSchemaGeneration) return ESP_ERR_INVALID_STATE;
    RecoveryInstallPlanView view;
    error=DecodeRecoveryInstallPlan(plan,&view);
    if (error!=ESP_OK) return error;
    if (!proof.Complete(view.count-1)) return ESP_ERR_INVALID_STATE;
    if (!stage.staged || stage.source.capture_id!=view.source.capture_id || stage.source.mac!=view.source.mac ||
        stage.source.firmware_elf_sha256!=view.source.firmware_elf_sha256 ||
        stage.source_manifest_sha256!=view.source_manifest_sha256 ||
        stage.candidate.manifest_sha256!=view.candidate_manifest_sha256 || stage.candidate.domain!=view.domain ||
        stage.wire_bytes!=view.candidate_wire_bytes || stage.wire_sha256!=view.candidate_wire_sha256)
        return ESP_ERR_INVALID_STATE;
    if ((error=Check(budget))!=ESP_OK) return error;

    const size_t proof_head_bytes=2+2*(view.count-1);
    const size_t proof_bytes=proof.size()*kRecoveryInstallEvidenceRowBytes;
    uint64_t bytes=sizeof(kBundleTag)+2+plan.bytes+view.candidate_wire_bytes+proof_head_bytes+proof_bytes;
    for (uint8_t i=0;i<view.count;++i) bytes+=view.targets[i].original.bytes;
    error=ReadBundle(kBundle,plan.sha256,budget);
    if (error==ESP_OK) {
        for (uint8_t i=0;i<view.count;++i)
            if ((error=CopyOriginal(view.targets[i],-1,budget))!=ESP_OK) return error;
        return Check(budget);
    }
    if (error!=ESP_ERR_NOT_FOUND) return error;

    struct stat scratch_status{};
    if (stat(kScratch,&scratch_status)==0) {
        if (!S_ISREG(scratch_status.st_mode) || unlink(kScratch)!=0) return ESP_FAIL;
    } else if (errno!=ENOENT) return ESP_FAIL;
    size_t total=0,used=0;
    error=esp_spiffs_info("storage",&total,&used);
    if (error!=ESP_OK) return error;
    if (used>total || bytes>total-used) return ESP_ERR_NO_MEM;
    Scratch scratch;
    scratch.file.fd=open(kScratch,O_CREAT|O_EXCL|O_WRONLY,0600);
    if (scratch.file.fd<0) return errno==ENOSPC?ESP_ERR_NO_MEM:ESP_FAIL;
    scratch.created=true;
    const int fd=scratch.file.fd;
    const uint8_t length[]{static_cast<uint8_t>(plan.bytes),static_cast<uint8_t>(plan.bytes>>8)};
    if ((error=Write(fd,kBundleTag,sizeof(kBundleTag),budget))!=ESP_OK ||
        (error=Write(fd,length,sizeof(length),budget))!=ESP_OK ||
        (error=Write(fd,plan.wire.data(),plan.bytes,budget))!=ESP_OK) return error;

    struct Copy { int fd; const RecoveryCandidateBudget& budget; } copy{fd,budget};
    error=CopyRecoveryCandidateWireOnOwner(stage,budget,[](const uint8_t* data,size_t size,void* context) {
        const auto& out=*static_cast<const Copy*>(context);
        return Write(out.fd,data,size,out.budget);
    },&copy);
    if (error!=ESP_OK) return error;
    for (uint8_t i=0;i<view.count;++i)
        if ((error=CopyOriginal(view.targets[i],fd,budget))!=ESP_OK) return error;
    uint8_t proof_head[2+2*kRecoveryCandidateReviewSessions];
    Put16(proof_head,proof.source_records());
    for (uint8_t i=0;i<view.count-1;++i) Put16(proof_head+2+2*i,proof.count(i));
    if ((error=Write(fd,proof_head,proof_head_bytes,budget))!=ESP_OK ||
        (error=Write(fd,proof.data(),proof_bytes,budget))!=ESP_OK) return error;
    if ((error=Check(budget))!=ESP_OK) return error;
    if (fsync(fd)!=0 || !scratch.file.Close()) return ESP_FAIL;
    error=ReadBundle(kScratch,plan.sha256,budget);
    if (error!=ESP_OK) return error;
    struct stat final_status{};
    if (stat(kBundle,&final_status)==0 || errno!=ENOENT) return ESP_ERR_INVALID_STATE;
    if ((error=Check(budget))!=ESP_OK) return error;
    if (std::rename(kScratch,kBundle)!=0) return ESP_FAIL;
    scratch.created=false;
    return VerifyRetainedRecoveryInstallMaterialOnOwner(plan.sha256,budget);
}

esp_err_t VerifyRetainedRecoveryInstallMaterialOnOwner(const std::array<uint8_t,32>& plan_sha256,
    const RecoveryCandidateBudget& budget)
{
    const auto error=Admit(budget);
    if (error!=ESP_OK) return error;
    if (!Nonzero(plan_sha256)) return ESP_ERR_INVALID_ARG;
    return ReadBundle(kBundle,plan_sha256,budget);
}
} // namespace wqn::runtime
