#include "runtime/recovery_journal_source.h"
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include "esp_spiffs.h"
#include "esp_timer.h"
#include "mbedtls/sha256.h"
#include "runtime/storage_evidence.h"
#include "runtime/storage_schema.h"
#include "runtime/storage_temp_file_lease.h"
#include "runtime/pack_stream_path_lease.h"
#include "services/storage_service.h"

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
esp_err_t Read(const char* path,RecoveryJournalDomain domain,const RecoverySessionSourceBudget& budget,
    RecoveryJournal* output,RecoverySessionSourceObservation* observed){
    observed->checked=true;const auto fail=[&](esp_err_t e){return observed->read_error=e;};
    if(!observed->RecordPath(path))return fail(ESP_ERR_INVALID_ARG);
    auto e=Check(budget);if(e!=ESP_OK)return fail(e);
    const size_t row_bytes=domain==RecoveryJournalDomain::kWord?kRecoveryWordRecordBytes:kRecoveryNoteRecordBytes;
    struct stat before{};
    if(stat(path,&before)!=0){observed->absent=errno==ENOENT;return fail(observed->absent?ESP_ERR_NOT_FOUND:ESP_FAIL);}
    if(!S_ISREG(before.st_mode)||before.st_size<0||static_cast<uint64_t>(before.st_size)>kRecoveryJournalMaxRecords*row_bytes)return fail(ESP_ERR_INVALID_SIZE);
    observed->size=before.st_size;
    e=Check(budget);if(e!=ESP_OK)return fail(e);
    File file;file.fd=open(path,O_RDONLY);if(file.fd<0)return fail(errno==ENOMEM?ESP_ERR_NO_MEM:ESP_FAIL);
    struct stat opened{};if(fstat(file.fd,&opened)!=0||!Same(before,opened))return fail(ESP_FAIL);
    RecoveryJournal parsed;e=parsed.Begin(domain,observed->size/row_bytes);if(e!=ESP_OK)return fail(e);
    Hash hash;if(mbedtls_sha256_starts(&hash.context,0)!=0)return fail(ESP_FAIL);
    uint8_t scratch[512],row[kRecoveryNoteRecordBytes];
    size_t offset=0,used=0;esp_err_t decode=ESP_OK;
    for(;;){
        e=Check(budget);if(e!=ESP_OK)return fail(e);
        const size_t want=offset<observed->size?std::min<size_t>(sizeof(scratch),observed->size-offset):1;
        const ssize_t got=read(file.fd,scratch,want);
        if(got<0){if(errno==EINTR)continue;return fail(ESP_FAIL);}
        if(offset==observed->size){if(got!=0)return fail(ESP_FAIL);break;}
        if(got==0||static_cast<size_t>(got)>want)return fail(ESP_FAIL);
        if(mbedtls_sha256_update(&hash.context,scratch,got)!=0)return fail(ESP_FAIL);
        size_t at=0;
        while(at<static_cast<size_t>(got)){
            const size_t take=std::min(row_bytes-used,static_cast<size_t>(got)-at);
            std::memcpy(row+used,scratch+at,take);at+=take;used+=take;
            if(used==row_bytes){
                if(decode==ESP_OK)decode=parsed.Feed(row,row_bytes);
                used=0;
            }
        }
        offset+=got;
    }
    if(decode==ESP_OK){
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
    uint8_t digest[32];if(mbedtls_sha256_finish(&hash.context,digest)!=0)return fail(ESP_FAIL);
    std::memcpy(observed->sha256.data(),digest,sizeof(digest));
    observed->bytes_read=true;observed->read_error=ESP_OK;observed->decode_error=decode;
    e=Check(budget);if(e!=ESP_OK)return fail(e);
    if(decode==ESP_OK)output->Swap(parsed);
    return decode;
}
bool Corrupt(const RecoverySessionSourceObservation& p){
    if(p.absent&&p.read_error==ESP_ERR_NOT_FOUND)return true;
    return p.bytes_read&&p.read_error==ESP_OK&&(p.decode_error==ESP_ERR_INVALID_CRC||p.decode_error==ESP_ERR_INVALID_VERSION||p.decode_error==ESP_ERR_INVALID_RESPONSE||p.decode_error==ESP_ERR_INVALID_SIZE);
}
}
esp_err_t ReadRecoveryJournalOnOwner(const RecoveryJournalSourceRequest& request,
    const RecoverySessionSourceBudget& budget,RecoveryJournal* output,RecoveryJournalSourceProof* proof){
    if(!output||!proof)return ESP_ERR_INVALID_ARG;
    if(g_reading.test_and_set(std::memory_order_acquire))return ESP_ERR_INVALID_STATE;
    Release release;const auto retained=request;const auto retained_budget=budget;
    *proof={};proof->backup=retained.backup;
    const auto fail=[&](esp_err_t e){proof->source_bytes_decoded=false;return proof->error=e;};
    const bool word=retained.domain==RecoveryJournalDomain::kWord;
    if((!word&&retained.domain!=RecoveryJournalDomain::kNote)||retained_budget.deadline_us<=0||
       retained.expected_bytes>kRecoveryJournalMaxRecords*(word?kRecoveryWordRecordBytes:kRecoveryNoteRecordBytes))return fail(ESP_ERR_INVALID_ARG);
    if(!services::IsStorageServiceTask())return fail(ESP_ERR_INVALID_STATE);
    auto e=Check(retained_budget);if(e!=ESP_OK)return fail(e);
    StorageEvidenceBootContext boot;
    if(ReadStorageEvidenceBootContextOnOwner(&boot)!=ESP_OK||boot.preservation_only||boot.observed_generation!=kStorageSchemaGeneration||
       !esp_spiffs_mounted("storage")||HasActiveStorageTempFileLease()||HasActivePackStreamPath())return fail(ESP_ERR_INVALID_STATE);
    const char* primary=word?"/storage/wout.v1":"/storage/nout.v1";
    const char* backup=word?"/storage/wout.bak":"/storage/nout.bak";
    if(retained.backup){
        RecoveryJournal probe;e=Read(primary,retained.domain,retained_budget,&probe,&proof->primary);
        if(!Corrupt(proof->primary))return fail(e==ESP_OK?ESP_ERR_INVALID_STATE:e);
    }
    RecoveryJournal parsed;e=Read(retained.backup?backup:primary,retained.domain,retained_budget,&parsed,&proof->selected);
    if(!retained.backup)proof->primary=proof->selected;
    if(e!=ESP_OK)return fail(e);
    if(proof->selected.size!=retained.expected_bytes||proof->selected.sha256!=retained.expected_sha256)return fail(ESP_ERR_INVALID_CRC);
    e=Check(retained_budget);if(e!=ESP_OK)return fail(e);
    output->Swap(parsed);proof->source_bytes_decoded=true;return proof->error=ESP_OK;
}
} // namespace wqn::runtime
