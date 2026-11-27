#include "runtime/recovery_install_material.h"

#include <algorithm>
#include <bitset>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <new>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_spiffs.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "note_store.h"
#include "runtime/pack_stream_path_lease.h"
#include "runtime/recovery_journal.h"
#include "runtime/sleep_coordinator.h"
#include "runtime/storage_schema.h"
#include "runtime/storage_temp_file_lease.h"
#include "services/storage_service.h"
#include "word_study_store.h"

namespace wqn::runtime {
namespace {
constexpr char kBundle[] = "/storage/r08repair-v2.txn";
constexpr char kScratch[] = "/storage/r08repair-v2.tmp";
constexpr char kInstallScratch[] = "/storage/r08install.tmp";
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

esp_err_t DigestSection(int fd,uint32_t size,std::array<uint8_t,32>& digest,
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
    return mbedtls_sha256_finish(&sha.context,digest.data())==0?ESP_OK:ESP_FAIL;
}

esp_err_t Section(int fd,uint32_t size,const std::array<uint8_t,32>& expected,
    const RecoveryCandidateBudget& budget,int copy=-1)
{
    std::array<uint8_t,32> digest;
    const auto error=DigestSection(fd,size,digest,budget,copy);
    if (error!=ESP_OK) return error;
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

StorageEvidenceFilePin SourcePin(const RecoveryReconstructedSourcePin& pin)
{
    if (pin.bytes==UINT32_MAX) return {pin.sha256,0,StorageEvidenceFilePresence::kAbsent};
    return {pin.sha256,pin.bytes,StorageEvidenceFilePresence::kPresent};
}

esp_err_t CopyReconstructedOriginals(RecoveryCandidateDomain domain,const RecoveryReconstructedSourcePins& pins,
    int destination,const RecoveryCandidateBudget& budget)
{
    for (size_t i=1;i<pins.size();++i) {
        const auto* path=RecoveryReconstructedSourcePath(static_cast<RecoveryJournalDomain>(domain),i);
        if (!path) return ESP_ERR_INVALID_STATE;
        const auto error=CopyOriginal({path,SourcePin(pins[i]),0,{}},destination,budget);
        if (error!=ESP_OK) return error;
    }
    return Check(budget);
}

struct InstallMaterial {
    RecoveryInstallPlanView plan;
    RecoveryReconstructedSourcePins source_pins{};
    uint16_t reconstructed_observations=0;
    std::array<off_t,kRecoveryInstallTargets> candidate{};
    std::array<off_t,kRecoveryInstallTargets> original{};
};

esp_err_t LocateCandidateFiles(int fd,off_t wire_start,const RecoveryInstallPlanView& plan,
    const RecoveryCandidateBudget& budget,InstallMaterial& material)
{
    // The complete wire is pinned. The individual native targets must also
    // agree with its ordered file table before any archived bytes are used.
    uint8_t header[kRecoveryCandidateFileHeaderBytes];
    uint64_t at=kRecoveryCandidateHeaderBytes;
    const uint64_t end=plan.candidate_wire_bytes-kRecoveryCandidateTrailerBytes;
    const uint8_t journal=plan.reconstructed?3:2;
    uint8_t magic[4];
    if (!Seek(fd,wire_start)) return ESP_FAIL;
    auto status=Read(fd,magic,sizeof(magic),budget);
    if (status!=ESP_OK) return status;
    if (std::memcmp(magic,plan.reconstructed?"WQC2":"WQC1",sizeof(magic))!=0)
        return ESP_ERR_INVALID_RESPONSE;
    for (uint8_t ordinal=0;ordinal<plan.count+journal;++ordinal) {
        if (at+sizeof(header)>end || !Seek(fd,wire_start+at)) return ESP_ERR_INVALID_SIZE;
        const auto error=Read(fd,header,sizeof(header),budget);
        if (error!=ESP_OK) return error;
        const uint8_t role=ordinal==2 && plan.reconstructed ? 5 :
            ordinal>=journal ? (ordinal==journal?3:4) : ordinal+1;
        const uint16_t slot=ordinal<=journal?0:ordinal-journal-1;
        if (std::memcmp(header,"WQCF",4)!=0 || Little16(header+4)!=ordinal ||
            header[6]!=role || Little16(header+7)!=slot) return ESP_ERR_INVALID_RESPONSE;
        uint64_t size=0;
        for (unsigned i=0;i<8;++i) size|=uint64_t(header[9+i])<<(8*i);
        at+=sizeof(header);
        if (!size || size>end-at) return ESP_ERR_INVALID_SIZE;
        if (plan.reconstructed && ordinal==2) {
            uint8_t source_header[kRecoveryReconstructedSourceHeaderBytes];
            if (size<sizeof(source_header) || size>kRecoveryReconstructedSourcesMaxBytes)
                return ESP_ERR_INVALID_SIZE;
            status=Read(fd,source_header,sizeof(source_header),budget);
            if (status!=ESP_OK) return status;
            status=DecodeRecoveryReconstructedSourceHeader(source_header,size,
                static_cast<RecoveryJournalDomain>(plan.domain),&material.source_pins,
                &material.reconstructed_observations);
            if (status!=ESP_OK) return status;
            const auto primary=SourcePin(material.source_pins.front());
            const auto& expected=plan.targets.front().original;
            if (primary.presence!=expected.presence || primary.bytes!=expected.bytes || primary.sha256!=expected.sha256)
                return ESP_ERR_INVALID_CRC;
        }
        if (ordinal>=journal) {
            const auto& target=plan.targets[ordinal-journal];
            if (size!=target.candidate_bytes ||
                !std::equal(target.candidate_sha256.begin(),target.candidate_sha256.end(),header+17))
                return ESP_ERR_INVALID_CRC;
            material.candidate[ordinal-journal]=wire_start+at;
        }
        at+=size;
    }
    return at==end?ESP_OK:ESP_ERR_INVALID_SIZE;
}

struct AckPointersDeleter {
    void operator()(const RecoveryJournalRecord** pointers) const { heap_caps_free(pointers); }
};

esp_err_t VerifyDispositions(int fd,off_t journal_start,off_t proof_start,
    const InstallMaterial& material,const RecoveryCandidateBudget& budget)
{
    const auto& view=material.plan;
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
    const bool word=view.domain==RecoveryCandidateDomain::kWord;
    const auto domain=word?RecoveryJournalDomain::kWord:RecoveryJournalDomain::kNote;
    const size_t stride=word?kRecoveryWordRecordBytes:kRecoveryNoteRecordBytes;
    const size_t candidate_size=view.targets[0].candidate_bytes;
    if (candidate_size%stride || candidate_size/stride>kRecoveryJournalMaxRecords ||
        (view.reconstructed ? candidate_size/stride!=records : candidate_size/stride<=records))
        return ESP_ERR_INVALID_SIZE;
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
    if (view.reconstructed && (rows!=journal.source_observation_count() ||
        rows!=material.reconstructed_observations ||
        journal.summary().pending+journal.summary().acknowledged+journal.summary().suspended!=rows ||
        journal.summary().acknowledgements!=journal.summary().acknowledged ||
        journal.summary().suspensions!=journal.summary().suspended)) return ESP_ERR_INVALID_RESPONSE;
    std::bitset<kRecoveryJournalMaxRecords> pending,seen;
    for (size_t i=0;i<journal.summary().pending;++i)
        pending.set(journal.record(RecoveryJournalGroup::kPending,i)-first);
    using FactBits=std::bitset<kRecoveryJournalMaxRecords>;
    std::unique_ptr<FactBits,decltype(&heap_caps_free)> acknowledged(nullptr,heap_caps_free);
    std::unique_ptr<const RecoveryJournalRecord*[],AckPointersDeleter> approved;
    if (view.reconstructed) {
        auto* memory=heap_caps_malloc(sizeof(FactBits),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
        if (!memory) return ESP_ERR_NO_MEM;
        acknowledged.reset(new(memory) FactBits{});
        for (size_t i=0;i<journal.summary().acknowledged;++i)
            acknowledged->set(journal.record(RecoveryJournalGroup::kAcknowledged,i)-first);
    } else {
        approved.reset(static_cast<const RecoveryJournalRecord**>(heap_caps_malloc(
            suffix*sizeof(RecoveryJournalRecord*),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT)));
        if (!approved) return ESP_ERR_NO_MEM;
    }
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
            if (view.reconstructed) {
                if (decision.append_ack!=acknowledged->test(decision.fact_index) ||
                    (pending.test(decision.fact_index) && decision.state!=0)) return ESP_ERR_INVALID_RESPONSE;
            } else if (decision.append_ack) {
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
    if (view.reconstructed) return Check(budget);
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

esp_err_t ReadBundle(const char* path,const std::array<uint8_t,32>& plan_sha256,
    const RecoveryCandidateBudget& budget,File& file,InstallMaterial& material)
{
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
    auto& view=material.plan;
    error=DecodeRecoveryInstallPlan(plan,&view);
    if (error!=ESP_OK) return error;
    const off_t wire_start=sizeof(head)+plan.bytes;
    off_t proof_start=wire_start+view.candidate_wire_bytes;
    for (uint8_t i=0;i<view.count;++i) {
        material.original[i]=proof_start;
        proof_start+=view.targets[i].original.bytes;
    }
    error=Section(file.fd,view.candidate_wire_bytes,view.candidate_wire_sha256,budget);
    if (error!=ESP_OK) return error;
    for (uint8_t i=0;i<view.count;++i) {
        const auto& pin=view.targets[i].original;
        if (pin.presence==StorageEvidenceFilePresence::kPresent &&
            (error=Section(file.fd,pin.bytes,pin.sha256,budget))!=ESP_OK) return error;
    }
    error=LocateCandidateFiles(file.fd,wire_start,view,budget,material);
    if (error!=ESP_OK) return error;
    if (!Seek(file.fd,proof_start)) return ESP_FAIL;
    if (view.reconstructed) {
        for (size_t i=1;i<material.source_pins.size();++i) {
            const auto pin=SourcePin(material.source_pins[i]);
            if (pin.presence==StorageEvidenceFilePresence::kPresent &&
                (error=Section(file.fd,pin.bytes,pin.sha256,budget))!=ESP_OK) return error;
            proof_start+=pin.bytes;
        }
    }
    return VerifyDispositions(file.fd,material.candidate[0],proof_start,material,budget);
}

esp_err_t ReadBundle(const char* path,const std::array<uint8_t,32>& plan_sha256,
    const RecoveryCandidateBudget& budget)
{
    File file;
    InstallMaterial material;
    auto error=ReadBundle(path,plan_sha256,budget,file,material);
    if (error!=ESP_OK) return error;
    return file.Close()?Check(budget):ESP_FAIL;
}
bool g_install_active = false; // StorageService task only.
struct InstallGuard {
    InstallGuard() { g_install_active=true; }
    ~InstallGuard() { g_install_active=false; }
};

constexpr uint8_t kOriginal = 1;
constexpr uint8_t kCandidate = 2;
constexpr uint8_t kAbsent = 4;

esp_err_t ReadTarget(const RecoveryInstallTarget& target,const RecoveryCandidateBudget& budget,uint8_t& state)
{
    state=0;
    auto error=Check(budget);
    if (error!=ESP_OK) return error;
    const auto& original=target.original;
    File file;
    file.fd=open(target.path,O_RDONLY);
    if (file.fd<0) {
        if (errno!=ENOENT) return ESP_FAIL;
        state=kAbsent;
        if (original.presence==StorageEvidenceFilePresence::kAbsent) state|=kOriginal;
        return ESP_OK;
    }
    struct stat st{};
    if (fstat(file.fd,&st)!=0 || !S_ISREG(st.st_mode)) return ESP_FAIL;
    if (st.st_size<0) return ESP_ERR_INVALID_SIZE;
    const auto size=static_cast<uint64_t>(st.st_size);
    const bool old_size=original.presence==StorageEvidenceFilePresence::kPresent && size==original.bytes;
    const bool new_size=size==target.candidate_bytes;
    if (!old_size && !new_size) return ESP_ERR_INVALID_SIZE;
    std::array<uint8_t,32> digest;
    error=DigestSection(file.fd,st.st_size,digest,budget);
    if (error!=ESP_OK) return error;
    if (!ExactSize(file.fd,st.st_size) || !file.Close()) return ESP_FAIL;
    if (old_size && digest==original.sha256) state|=kOriginal;
    if (new_size && digest==target.candidate_sha256) state|=kCandidate;
    return state?ESP_OK:ESP_ERR_INVALID_CRC;
}

uint8_t ExpectedTarget(const StorageRepairStatus& status,uint8_t index)
{
    const auto phase=status.phase;
    if (phase==StorageRepairPhase::kAuthorized || phase==StorageRepairPhase::kRestored) return kOriginal;
    if (phase==StorageRepairPhase::kRollingBack) {
        const int frontier=status.targets-1-status.restored;
        if (index>frontier) return kOriginal;
        if (index==frontier && index<=status.published) return kOriginal|kCandidate|kAbsent;
    }
    if (index<status.published) return kCandidate;
    if (index==status.published) return kOriginal|kCandidate|kAbsent;
    return kOriginal;
}

esp_err_t VerifyTargets(const RecoveryInstallPlanView& plan,const StorageRepairStatus& status,
    const RecoveryCandidateBudget& budget)
{
    for (uint8_t i=0;i<plan.count;++i) {
        uint8_t state;
        const auto error=ReadTarget(plan.targets[i],budget,state);
        if (error!=ESP_OK) return error;
        if (!(state&ExpectedTarget(status,i))) return ESP_ERR_INVALID_STATE;
    }
    return Check(budget);
}

esp_err_t ReadbackDigest(const RecoveryInstallPlanView& plan,const StorageRepairIntent& intent,
    std::array<uint8_t,32>& digest)
{
    const auto& status=intent.status;
    digest={};
    if (!status.restored && !status.published) return ESP_OK;
    constexpr uint8_t tag[]="WQN-R08-TARGET-READBACK-1";
    Hash hash;
    auto* sha=&hash.context;
    const uint8_t counts[]{status.published,status.restored};
    if (mbedtls_sha256_starts(sha,0)!=0 || mbedtls_sha256_update(sha,tag,sizeof(tag)-1)!=0 ||
        mbedtls_sha256_update(sha,intent.install_plan_sha256.data(),intent.install_plan_sha256.size())!=0 ||
        mbedtls_sha256_update(sha,counts,sizeof(counts))!=0) return ESP_FAIL;
    for (uint8_t i=0;i<status.published;++i) {
        const auto& pin=plan.targets[i].candidate_sha256;
        if (mbedtls_sha256_update(sha,pin.data(),pin.size())!=0) return ESP_FAIL;
    }
    for (uint8_t i=0;i<status.restored;++i) {
        const auto& pin=plan.targets[plan.count-1-i].original.sha256;
        if (mbedtls_sha256_update(sha,pin.data(),pin.size())!=0) return ESP_FAIL;
    }
    return mbedtls_sha256_finish(sha,digest.data())==0?ESP_OK:ESP_FAIL;
}

esp_err_t LoadPendingInstall(const std::array<uint8_t,32>& plan_sha256,const StorageRecoverySnapshot& snapshot,
    const RecoveryCandidateBudget& budget,File& bundle,InstallMaterial& material,StorageRepairIntent& intent)
{
    auto error=ReadStorageRepairIntent(&intent);
    if (error!=ESP_OK) return error;
    const auto phase=intent.status.phase;
    if (phase==StorageRepairPhase::kUnreadable) return ESP_ERR_INVALID_STATE;
    const bool pending=phase!=StorageRepairPhase::kNone;
    if (pending) {
        if (intent.install_plan_sha256!=plan_sha256 || intent.storage_reset_id!=snapshot.reset_id)
            return ESP_ERR_INVALID_STATE;
    } else if (snapshot.reset_policy!=StorageRecoveryResetPolicy::kAllowed || !Nonzero(plan_sha256)) {
        return ESP_ERR_INVALID_STATE;
    }
    if ((error=ReadBundle(kBundle,plan_sha256,budget,bundle,material))!=ESP_OK) return error;
    if (material.plan.reconstructed &&
        (error=CopyReconstructedOriginals(material.plan.domain,material.source_pins,-1,budget))!=ESP_OK) return error;
    if (!pending) {
        intent.status.targets=material.plan.count;
        return VerifyTargets(material.plan,{StorageRepairPhase::kAuthorized,material.plan.count,0,0},budget);
    }
    if (intent.status.targets!=material.plan.count || intent.repair_id!=material.plan.source.capture_id ||
        intent.source_manifest_sha256!=material.plan.source_manifest_sha256) return ESP_ERR_INVALID_STATE;
    std::array<uint8_t,32> digest;
    if ((error=ReadbackDigest(material.plan,intent,digest))!=ESP_OK) return error;
    if (digest!=intent.readback_sha256) return ESP_ERR_INVALID_CRC;
    return VerifyTargets(material.plan,intent.status,budget);
}

esp_err_t CheckInstallScratch(bool remove_existing)
{
    struct stat st{};
    if (stat(kInstallScratch,&st)!=0) return errno==ENOENT?ESP_OK:ESP_FAIL;
    if (!remove_existing || !S_ISREG(st.st_mode)) return ESP_ERR_INVALID_STATE;
    return unlink(kInstallScratch)==0?ESP_OK:ESP_FAIL;
}

esp_err_t StageInstallFile(int bundle,off_t offset,uint32_t size,const std::array<uint8_t,32>& pin,
    const RecoveryCandidateBudget& budget)
{
    auto error=CheckInstallScratch(true);
    if (error!=ESP_OK) return error;
    if (!Seek(bundle,offset)) return ESP_FAIL;
    File output;
    output.fd=open(kInstallScratch,O_CREAT|O_EXCL|O_WRONLY,0600);
    if (output.fd<0) return errno==ENOSPC?ESP_ERR_NO_MEM:ESP_FAIL;
    error=Section(bundle,size,pin,budget,output.fd);
    if (error!=ESP_OK) return error;
    if (fsync(output.fd)!=0 || !output.Close()) return ESP_FAIL;
    output.fd=open(kInstallScratch,O_RDONLY);
    if (output.fd<0 || !ExactSize(output.fd,size)) return ESP_FAIL;
    error=Section(output.fd,size,pin,budget);
    if (error!=ESP_OK) return error;
    return output.Close()?Check(budget):ESP_FAIL;
}

esp_err_t ApplyTarget(int bundle,const InstallMaterial& material,const StorageRepairStatus& status,
    uint8_t index,bool rollback,const RecoveryCandidateBudget& budget)
{
    const auto& target=material.plan.targets[index];
    const uint8_t desired=rollback?kOriginal:kCandidate;
    uint8_t state;
    auto error=ReadTarget(target,budget,state);
    if (error!=ESP_OK) return error;
    if (!(state&ExpectedTarget(status,index))) return ESP_ERR_INVALID_STATE;
    if (state&desired) return ESP_OK;

    const bool restore_missing=rollback && target.original.presence==StorageEvidenceFilePresence::kAbsent;
    if (!restore_missing) {
        error=rollback?StageInstallFile(bundle,material.original[index],target.original.bytes,target.original.sha256,budget)
                      :StageInstallFile(bundle,material.candidate[index],target.candidate_bytes,target.candidate_sha256,budget);
        if (error!=ESP_OK) return error;
    }
    // SPIFFS rename refuses to replace a destination. The durable frontier
    // already permits this exact target to be missing between unlink and rename.
    if ((error=Check(budget))!=ESP_OK) return error;
    if (!(state&kAbsent) && unlink(target.path)!=0) return ESP_FAIL;
    if (!restore_missing && std::rename(kInstallScratch,target.path)!=0) return ESP_FAIL;
    if ((error=ReadTarget(target,budget,state))!=ESP_OK) return error;
    return state&desired?ESP_OK:ESP_ERR_INVALID_STATE;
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
    if (!input.Take(tag) || !input.Byte(domain) || (domain!=1 && domain!=2))
        return ESP_ERR_INVALID_RESPONSE;
    const std::string_view plan_tag(tag.data(),tag.size());
    RecoveryInstallPlanView view;
    view.reconstructed=plan_tag==kRecoveryReconstructedInstallPlanTag;
    if (!view.reconstructed && plan_tag!=kRecoveryInstallPlanTag) return ESP_ERR_INVALID_RESPONSE;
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
    if (!stage.staged || stage.transfer.reconstructed!=view.reconstructed ||
        stage.source.capture_id!=view.source.capture_id || stage.source.mac!=view.source.mac ||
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
    if (view.reconstructed) {
        for (size_t i=1;i<stage.source_pins.size();++i) bytes+=SourcePin(stage.source_pins[i]).bytes;
    }
    error=ReadBundle(kBundle,plan.sha256,budget);
    if (error==ESP_OK) {
        for (uint8_t i=0;i<view.count;++i)
            if ((error=CopyOriginal(view.targets[i],-1,budget))!=ESP_OK) return error;
        if (view.reconstructed) return CopyReconstructedOriginals(view.domain,stage.source_pins,-1,budget);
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
    if (view.reconstructed &&
        (error=CopyReconstructedOriginals(view.domain,stage.source_pins,fd,budget))!=ESP_OK) return error;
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
esp_err_t AuthorizeRecoveryInstallOnOwner(const std::array<uint8_t,32>& plan_sha256,
    const RecoveryCandidateBudget& budget)
{
    if (!services::IsStorageServiceTask() || g_install_active) return ESP_ERR_INVALID_STATE;
    InstallGuard guard;
    auto error=Admit(budget);
    if (error!=ESP_OK) return error;
    StorageRecoverySnapshot snapshot;
    error=InspectStorageRecovery(&snapshot);
    if (error!=ESP_OK) return error;
    if (snapshot.reset_policy!=StorageRecoveryResetPolicy::kAllowed ||
        snapshot.observed_generation!=kStorageSchemaGeneration || snapshot.reset_id_size!=16)
        return ESP_ERR_INVALID_STATE;

    File bundle;
    InstallMaterial material;
    if ((error=ReadBundle(kBundle,plan_sha256,budget,bundle,material))!=ESP_OK) return error;
    if (material.plan.reconstructed &&
        (error=CopyReconstructedOriginals(material.plan.domain,material.source_pins,-1,budget))!=ESP_OK) return error;
    StorageRepairIntent next;
    next.status={StorageRepairPhase::kAuthorized,material.plan.count,0,0};
    next.repair_id=material.plan.source.capture_id;
    next.storage_reset_id=snapshot.reset_id;
    next.source_manifest_sha256=material.plan.source_manifest_sha256;
    next.install_plan_sha256=plan_sha256;
    if ((error=VerifyTargets(material.plan,next.status,budget))!=ESP_OK) return error;
    if ((error=CheckInstallScratch(false))!=ESP_OK) return error;
    if (!bundle.Close()) return ESP_FAIL;
    if ((error=Check(budget))!=ESP_OK) return error;
    return RecordStorageRepairProgressOnOwner(nullptr,next);
}

esp_err_t PreviewRecoveryInstallOnOwner(const std::array<uint8_t,32>& plan_sha256,
    const RecoveryCandidateBudget& budget,RecoveryInstallSummary* output)
{
    if (!output) return ESP_ERR_INVALID_ARG;
    *output={};
    if (!services::IsStorageServiceTask() || g_install_active) return ESP_ERR_INVALID_STATE;
    InstallGuard guard;
    auto error=Admit(budget);
    if (error!=ESP_OK) return error;
    StorageRecoverySnapshot snapshot;
    if ((error=InspectStorageRecovery(&snapshot))!=ESP_OK) return error;
    File bundle;
    InstallMaterial material;
    StorageRepairIntent intent;
    error=LoadPendingInstall(plan_sha256,snapshot,budget,bundle,material,intent);
    if (error!=ESP_OK) return error;
    if (!bundle.Close()) return ESP_FAIL;
    output->sha256=plan_sha256;
    output->status=intent.status;
    for (uint8_t i=0;i<material.plan.count;++i) {
        const auto& target=material.plan.targets[i];
        output->targets[i]={target.path,target.original.presence==StorageEvidenceFilePresence::kPresent};
    }
    return Check(budget);
}

esp_err_t ExecuteRecoveryInstallOnOwner(const std::array<uint8_t,32>& plan_sha256,
    RecoveryInstallAction action,const RecoveryCandidateBudget& budget)
{
    if (!services::IsStorageServiceTask() || g_install_active) return ESP_ERR_INVALID_STATE;
    InstallGuard guard;
    auto error=Admit(budget);
    if (error!=ESP_OK) return error;
    auto lease=SleepLease::TryAcquire(SleepBlocker::kStorage,"recovery-install",__FILE__,__LINE__);
    if (!lease) return ESP_ERR_INVALID_STATE;
    StorageRecoverySnapshot snapshot;
    if ((error=InspectStorageRecovery(&snapshot))!=ESP_OK) return error;
    StorageRepairIntent intent;
    File bundle;
    InstallMaterial material;
    error=LoadPendingInstall(plan_sha256,snapshot,budget,bundle,material,intent);
    if (error!=ESP_OK) return error;
    const auto phase=intent.status.phase;
    if (phase==StorageRepairPhase::kNone) return ESP_ERR_INVALID_STATE;
    if (action==RecoveryInstallAction::kFinish) {
        if (phase!=StorageRepairPhase::kPublished && phase!=StorageRepairPhase::kRestored)
            return ESP_ERR_INVALID_STATE;
        if (!bundle.Close()) return ESP_FAIL;
        if ((error=CheckInstallScratch(false))!=ESP_OK || (error=Check(budget))!=ESP_OK) return error;
        return ClearVerifiedStorageRepairOnOwner(intent);
    }
    const bool rollback=action==RecoveryInstallAction::kRollback;
    if (!rollback && (action!=RecoveryInstallAction::kPublish ||
        phase==StorageRepairPhase::kRollingBack || phase==StorageRepairPhase::kRestored))
        return ESP_ERR_INVALID_STATE;

    const auto active=rollback?StorageRepairPhase::kRollingBack:StorageRepairPhase::kPublishing;
    const auto terminal=rollback?StorageRepairPhase::kRestored:StorageRepairPhase::kPublished;
    if (phase==terminal) return bundle.Close()?Check(budget):ESP_FAIL;

    const auto checkpoint=[&](const StorageRepairIntent& next) {
        auto result=Check(budget);
        if (result!=ESP_OK) return result;
        result=RecordStorageRepairProgressOnOwner(&intent,next);
        if (result==ESP_OK) intent=next;
        return result;
    };
    if (phase!=active) {
        auto next=intent;
        next.status.phase=active;
        if ((error=checkpoint(next))!=ESP_OK) return error;
    }
    for (uint8_t done=rollback?intent.status.restored:intent.status.published;done<material.plan.count;++done) {
        const auto index=rollback?material.plan.count-1-done:done;
        if ((error=ApplyTarget(bundle.fd,material,intent.status,index,rollback,budget))!=ESP_OK) return error;
        auto next=intent;
        if (rollback) ++next.status.restored;
        else ++next.status.published;
        if ((error=ReadbackDigest(material.plan,next,next.readback_sha256))!=ESP_OK ||
            (error=checkpoint(next))!=ESP_OK) return error;
    }
    auto next=intent;
    next.status.phase=terminal;
    if ((error=VerifyTargets(material.plan,next.status,budget))!=ESP_OK) return error;
    if (!bundle.Close()) return ESP_FAIL;
    if ((error=CheckInstallScratch(true))!=ESP_OK) return error;
    return checkpoint(next);
}
} // namespace wqn::runtime
