#define main CandidateTransportFixtureMain
#include "recovery_candidate.cpp"
#undef main

#include <cerrno>
#include <fcntl.h>
#include <map>
#include <sys/stat.h>
#include <unistd.h>

#include "runtime/recovery_candidate_stage.h"
#include "services/storage_recovery_candidate.h"
#include "services/storage_recovery_export.h"

using namespace wqn::services;

namespace {
constexpr char kA[] = "/storage/r08cand-a.wqc";
constexpr char kB[] = "/storage/r08cand-b.wqc";
constexpr char kOriginal[] = "/storage/wout.rec";
constexpr int64_t kDeadline = 100000000;
enum class Fault { kNone, kCapacity, kCapacityQuery, kWrite, kNoSpace, kZeroWrite, kInterrupt, kFlush,
    kWriterClose, kReaderClose, kVerifyBytes, kReadbackShort, kReadbackStat, kAbortCleanup,
    kOwner, kBoot, kRaw, kLease, kMount, kCancel, kExpired, kInputTruncate, kEnd, kLateCancel, kReenter,
    kArchiveDrift, kUsbAck };
Fault fault;
bool cancelled = false, interactive = false;
unsigned created = 0, reserved = 0, fsyncs = 0, writes = 0;
std::string receiving, sent;
size_t from_usb = 0;
std::map<std::string,Bytes> files;
struct Handle { std::string name; bool writable; size_t offset; };
std::map<int,Handle> handles;
int next_fd = 10;
StorageEvidenceIdentity source;
std::array<uint8_t,32> source_manifest;
RecoveryCandidateStage accepted;
const Bytes originals{3,1,4,1,5,9};

void Check(bool value, const char* name)
{
    ++checks;
    if (!value) {
        ++failures;
        std::printf("FAIL candidate-stage [%u]: %s\n",unsigned(fault),name);
    }
}

bool Cancelled(void*) { return cancelled; }
RecoveryCandidateBudget Budget() { return {kDeadline,Cancelled,nullptr}; }

std::string Encode(const uint8_t* data, size_t size)
{
    const char* digits = "0123456789abcdef";
    std::string text;
    for (size_t i = 0; i < size; ++i) {
        text += digits[data[i] >> 4];
        text += digits[data[i] & 15];
    }
    return text;
}

void Prepare(Fault next = Fault::kNone)
{
    fault = next;
    cancelled = false;
    now_us = 10;
    receiving.clear();
    sent.clear();
    from_usb = 0;
    created = reserved = fsyncs = writes = 0;
    hash_calls = hash_fault = 0;
}

struct InputPort {
    const Input& data;
    size_t offset = 0;
    unsigned reads = 0;
    bool ended = false;
    static esp_err_t Read(uint8_t* out, size_t size, size_t* count, void* pointer) {
        auto& input = *static_cast<InputPort*>(pointer);
        if (fault == Fault::kReenter)
            Check(RecheckRecoveryCandidateStageOnOwner(accepted,Budget()) == ESP_ERR_INVALID_STATE,
                "same-owner callbacks cannot access pending spool");
        ++input.reads;
        if (fault == Fault::kCancel && input.offset > 120) cancelled = true;
        if (fault == Fault::kExpired && input.offset > 120) now_us = kDeadline;
        const size_t left = input.data.bytes.size()-input.offset;
        *count = fault == Fault::kInputTruncate && left < 200 ? 0 : std::min({size, left, size_t(97)});
        std::copy_n(input.data.bytes.data()+input.offset,*count,out);
        input.offset += *count;
        return ESP_OK;
    }
    static esp_err_t End(void* pointer) {
        auto& input = *static_cast<InputPort*>(pointer);
        input.ended = true;
        if (fault == Fault::kLateCancel) cancelled = true;
        return fault == Fault::kEnd ? ESP_ERR_INVALID_RESPONSE : ESP_OK;
    }
    RecoveryCandidateInput Source(uint32_t bytes) { return {bytes,Read,End,this}; }
};

StorageRecoveryExportResult Export()
{
    StorageRecoveryExportResult exported;
    exported.error = exported.transfer_error = exported.source_error = ESP_OK;
    exported.logical_manifest_verified = exported.commit_acknowledged = exported.source_complete =
        exported.identity_available = true;
    exported.capture_id = source.capture_id;
    exported.mac = source.mac;
    exported.firmware_elf_sha256 = source.firmware_elf_sha256;
    exported.manifest_sha256 = source_manifest;
    return exported;
}

std::string Challenge(uint8_t nonce = 0x11)
{
    std::array<uint8_t,16> raw;
    raw.fill(nonce);
    return Encode(raw.data(),raw.size());
}

std::string Frames(const Input& data, std::string challenge = Challenge())
{
    char number[16];
    std::snprintf(number,sizeof(number),"%08x",unsigned(data.bytes.size()));
    auto line = "WQCS1 P " + challenge + (data.identity.domain == RecoveryCandidateDomain::kNote ? " N " : " W ") +
        number + " " + Encode(data.identity.manifest_sha256.data(),32) + "\r\n";
    for (size_t offset = 0; offset < data.bytes.size();) {
        const auto count = std::min(size_t(192),data.bytes.size()-offset);
        std::snprintf(number,sizeof(number),"%08x",unsigned(offset));
        line += std::string("WQCS1 D ") + number + " " + Encode(data.bytes.data()+offset,count) + "\n";
        offset += count;
    }
    return line + "WQCS1 E " + challenge + "\n";
}

void StageCase(const Input& data, Fault next, esp_err_t expected, int wire_delta = 0)
{
    Prepare(next);
    RecoveryCandidateStage output = accepted;
    InputPort port{data};
    const auto status = StageRecoveryCandidateOnOwner(source,source_manifest,data.identity,
        port.Source(data.bytes.size()+wire_delta),Budget(),&output);
    Check(status == expected,"exact stage result");
    Check(files.at(kOriginal) == originals && handles.empty(),"originals identical and handles closed");
    if (expected == ESP_OK) {
        Check(output.staged && output.transfer.transport_complete && output.transfer.files == data.files.size() &&
            port.ended && output.wire_sha256 == Hash(data.bytes) && output.wire_bytes == data.bytes.size(),
            "only fully accepted, synchronized and read-back spool yields its receipt");
        Check(fsyncs == 1 && created == 1 && files.size() == 2,"one new spool and no leftover draft or older spool");
        Check(files.count(kA) ? files.at(kA) == data.bytes : files.at(kB) == data.bytes,
            "opaque spool byte-compares exactly to the input");
        if (accepted.staged && accepted.wire_sha256 != output.wire_sha256)
            Check(RecheckRecoveryCandidateStageOnOwner(accepted,Budget()) == ESP_ERR_INVALID_STATE,
                "superseded receipt cannot name new spool");
        accepted = output;
    } else {
        Check(output.staged == accepted.staged && output.wire_sha256 == accepted.wire_sha256,
            "failed stage preserves previous receipt");
        if (next != Fault::kAbortCleanup) Check(files.size() == 2,"failed draft was removed");
        if (next == Fault::kCapacity || next == Fault::kCapacityQuery || next == Fault::kRaw)
            Check(port.reads == 0 && created == 0,"capacity and recovery admission precede reading or opening");
        if (wire_delta) Check(created == 0,"declared frame length checked before creating spool");
    }
    if (accepted.staged) {
        Prepare();
        Check(RecheckRecoveryCandidateStageOnOwner(accepted,Budget()) == ESP_OK,
            "previously accepted spool independently rechecks");
    }
}
} // namespace

extern "C" int __wrap_open(const char* name,int flags, ...)
{
    const bool writable = (flags & O_WRONLY) != 0;
    if (std::strcmp(name,kA) && std::strcmp(name,kB)) std::abort();
    if (writable) {
        if ((flags & (O_CREAT|O_EXCL)) != (O_CREAT|O_EXCL)) std::abort();
        if (files.count(name)) { errno = EEXIST; return -1; }
        files.emplace(name,Bytes{});
        ++created;
    } else if (!files.count(name)) { errno = ENOENT; return -1; }
    handles.emplace(next_fd,Handle{name,writable,0});
    return next_fd++;
}

extern "C" ssize_t __wrap_write(int fd,const void* data,size_t size)
{
    auto& handle = handles.at(fd);
    if (!handle.writable || size > 512) std::abort();
    ++writes;
    if (fault == Fault::kInterrupt && writes == 1) { errno = EINTR; return -1; }
    if (writes == 2) {
        if (fault == Fault::kWrite || fault == Fault::kAbortCleanup) { errno = EIO; return -1; }
        if (fault == Fault::kNoSpace) { errno = ENOSPC; return -1; }
        if (fault == Fault::kZeroWrite) return 0;
    }
    size = std::min(size,size_t(53));
    const auto* bytes = static_cast<const uint8_t*>(data);
    auto& file = files.at(handle.name);
    file.insert(file.end(),bytes,bytes+size);
    return size;
}

extern "C" ssize_t __wrap_read(int fd,void* data,size_t size)
{
    auto& handle = handles.at(fd);
    if (handle.writable) std::abort();
    const auto& file = files.at(handle.name);
    if (fault == Fault::kReadbackShort && handle.offset > 0) return 0;
    const auto count = std::min({size,size_t(93),file.size()-handle.offset});
    if (!count) return 0;
    auto* bytes = static_cast<uint8_t*>(data);
    std::copy_n(file.data()+handle.offset,count,bytes);
    if (fault == Fault::kVerifyBytes && handle.offset == 0) bytes[0] ^= 1;
    handle.offset += count;
    return count;
}

extern "C" int __wrap_fsync(int fd)
{
    if (!handles.at(fd).writable) std::abort();
    ++fsyncs;
    return fault == Fault::kFlush ? -1 : 0;
}

extern "C" int __wrap_close(int fd)
{
    const bool writer = handles.at(fd).writable;
    handles.erase(fd);
    return (writer && fault == Fault::kWriterClose) || (!writer && fault == Fault::kReaderClose) ? -1 : 0;
}

extern "C" int __wrap_stat(const char* name,struct stat* value)
{
    const auto it = files.find(name);
    if (it == files.end()) { errno = ENOENT; return -1; }
    *value = {};
    value->st_mode = S_IFREG;
    value->st_size = it->second.size();
    return 0;
}

extern "C" int __wrap_fstat(int fd,struct stat* value)
{
    if (fault == Fault::kReadbackStat) return -1;
    const auto& handle = handles.at(fd);
    return __wrap_stat(handle.name.c_str(),value);
}

extern "C" int __wrap_unlink(const char* name)
{
    if (std::strcmp(name,kA) && std::strcmp(name,kB)) std::abort();
    if (fault == Fault::kAbortCleanup) return -1;
    return files.erase(name) == 1 ? 0 : -1;
}

bool esp_spiffs_mounted(const char*) { return fault != Fault::kMount; }
esp_err_t esp_spiffs_info(const char*,size_t* total,size_t* used)
{
    if (fault == Fault::kCapacityQuery) return ESP_FAIL;
    *total = 8*1024*1024;
    *used = fault == Fault::kCapacity ? *total-100 : 0;
    return ESP_OK;
}
void esp_fill_random(void* output, size_t size) { std::memset(output,0x11,size); }

namespace wqn::runtime {
bool HasActiveStorageTempFileLease() { return fault == Fault::kLease; }
bool HasActivePackStreamPath() { return false; }
esp_err_t ReadStorageEvidenceBootContextOnOwner(StorageEvidenceBootContext* boot) {
    if (fault == Fault::kBoot) return ESP_ERR_INVALID_STATE;
    boot->preservation_only = fault == Fault::kRaw;
    boot->observed_generation = 3;
    return ESP_OK;
}
} // namespace wqn::runtime

namespace wqn::services {
bool IsStorageServiceTask() { return fault != Fault::kOwner; }
esp_err_t RecheckStorageRecoveryExportOnOwner(const StorageRecoveryExportResult& exported,
    bool (*)(void*),void*,int64_t) {
    return exported.logical_manifest_verified && fault != Fault::kArchiveDrift ? ESP_OK : ESP_ERR_INVALID_STATE;
}
} // namespace wqn::services

namespace wqn::recovery_usb {
esp_err_t Reserve() { ++reserved; return ESP_OK; }
int Write(const uint8_t* bytes,size_t size,uint32_t) {
    if (fault == Fault::kUsbAck && (sent.find("WQCS1 S ") != sent.npos ||
        std::string_view(reinterpret_cast<const char*>(bytes),size).substr(0,8) == "WQCS1 S ")) return -1;
    const auto count = std::min(size,size_t(23));
    if (interactive) {
        std::fwrite(bytes,1,count,stdout);
        std::fflush(stdout);
    } else sent.append(reinterpret_cast<const char*>(bytes),count);
    return static_cast<int>(count);
}
int Read(uint8_t* buffer,size_t size,uint32_t) {
    if (size != 1) return -1;
    if (interactive) {
        const int value = std::fgetc(stdin);
        if (value == EOF) return -1;
        *buffer = static_cast<uint8_t>(value);
    } else {
        if (from_usb == receiving.size()) { now_us += 10000000; return 0; }
        *buffer = receiving[from_usb++];
    }
    return 1;
}
} // namespace wqn::recovery_usb

int main(int argc,char** argv)
{
    source.capture_id.fill(0x11);
    source.mac.fill(0x22);
    source.firmware_elf_sha256.fill(0x33);
    source_manifest.fill(0x44);
    files[kOriginal] = originals;
    if (argc == 2) {
        interactive = true;
        const std::string manifest(argv[1]);
        if (manifest.size() != 64) return 3;
        for (size_t i = 0; i < 32; ++i)
            source_manifest[i] = std::stoul(manifest.substr(2*i,2),nullptr,16);
        StorageRecoveryCandidateSummary summary;
        const auto error = ReceiveStorageRecoveryCandidateOnOwner(Export(),Cancelled,nullptr,kDeadline,&accepted,&summary);
        return error == ESP_OK && summary.staged && summary.status_sent && files.at(kOriginal) == originals &&
            RecheckRecoveryCandidateStageOnOwner(accepted,Budget()) == ESP_OK ? 0 : 1;
    }
    const auto word = Make(false), note = Make(true);
    files[kA] = {1,2};
    files[kB] = {3,4};
    auto stale = accepted; stale.staged = true;
    Check(RecheckRecoveryCandidateStageOnOwner(stale,Budget()) == ESP_ERR_INVALID_STATE,
        "untrusted spool paths after reboot have no live receipt");
    StageCase(word,Fault::kNone,ESP_OK);
    for (const auto& [injection,expected] : {
        std::pair{Fault::kCapacity,ESP_ERR_NO_MEM}, {Fault::kCapacityQuery,ESP_FAIL}, {Fault::kWrite,ESP_FAIL},
        {Fault::kNoSpace,ESP_ERR_NO_MEM}, {Fault::kZeroWrite,ESP_FAIL}, {Fault::kFlush,ESP_FAIL},
        {Fault::kWriterClose,ESP_FAIL}, {Fault::kReaderClose,ESP_FAIL}, {Fault::kVerifyBytes,ESP_ERR_INVALID_CRC},
        {Fault::kReadbackShort,ESP_FAIL}, {Fault::kReadbackStat,ESP_ERR_INVALID_SIZE},
        {Fault::kOwner,ESP_ERR_INVALID_STATE}, {Fault::kBoot,ESP_ERR_INVALID_STATE}, {Fault::kRaw,ESP_ERR_INVALID_STATE},
        {Fault::kMount,ESP_ERR_INVALID_STATE}, {Fault::kLease,ESP_ERR_INVALID_STATE},
        {Fault::kCancel,ESP_ERR_INVALID_STATE}, {Fault::kExpired,ESP_ERR_TIMEOUT},
        {Fault::kInputTruncate,ESP_ERR_INVALID_RESPONSE}, {Fault::kEnd,ESP_ERR_INVALID_RESPONSE},
        {Fault::kLateCancel,ESP_ERR_INVALID_STATE}, {Fault::kAbortCleanup,ESP_FAIL}
    }) StageCase(note,injection,expected);
    StageCase(note,Fault::kNone,ESP_ERR_INVALID_SIZE,1);
    auto corrupt = note;
    corrupt.bytes.back() ^= 1;
    StageCase(corrupt,Fault::kNone,ESP_ERR_INVALID_RESPONSE);
    StageCase(note,Fault::kInterrupt,ESP_OK);
    StageCase(word,Fault::kReenter,ESP_OK);
    auto wrong = accepted;
    wrong.source_manifest_sha256[0] ^= 1;
    Check(RecheckRecoveryCandidateStageOnOwner(wrong,Budget()) == ESP_ERR_INVALID_STATE,
        "receipt is bound to the exported capture and logical manifest");
    wrong = accepted; ++wrong.transfer.files;
    Check(RecheckRecoveryCandidateStageOnOwner(wrong,Budget()) == ESP_ERR_INVALID_STATE,
        "receipt role counts are bound to the accepted spool");

    for (const auto& [injection,expected] : {
        std::pair{Fault::kNone,ESP_OK}, {Fault::kCapacity,ESP_ERR_NO_MEM}, {Fault::kArchiveDrift,ESP_ERR_INVALID_STATE},
        {Fault::kUsbAck,ESP_OK}
    }) {
        Prepare(injection);
        receiving = Frames(note,Challenge(0x55)) + Frames(note);
        StorageRecoveryCandidateSummary summary;
        const auto error = ReceiveStorageRecoveryCandidateOnOwner(Export(),Cancelled,nullptr,kDeadline,&accepted,&summary);
        Check(error == expected && summary.staged == (error == ESP_OK),"real USB receive result");
        Check(summary.status_sent == (injection == Fault::kNone),"USB terminal status may be uncertain after readback");
        Check(files.at(kOriginal) == originals && handles.empty(),"USB failure and late receipt loss preserve originals");
        if (injection == Fault::kArchiveDrift) Check(reserved == 0 && sent.empty(),"archive drift stops before USB offer");
        if (injection == Fault::kCapacity) Check(sent.find("WQCS1 A ") == sent.npos,"device refuses space before inviting data");
    }
    Prepare();
    receiving = Frames(note);
    const auto offset = receiving.find("WQCS1 D 00000000");
    receiving[offset+15] = '1';
    StorageRecoveryCandidateSummary summary;
    Check(ReceiveStorageRecoveryCandidateOnOwner(Export(),Cancelled,nullptr,kDeadline,&accepted,&summary) ==
        ESP_ERR_INVALID_RESPONSE && !summary.staged && created == 0,"bad USB offset cannot publish or create a spool");
    std::printf("Recovery candidate staging: %d checks, %d failures (production USB and storage owner, host VFS ports; NOT HIL)\n",checks,failures);
    return failures != 0;
}
