#include "runtime/recovery_candidate.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

using namespace wqn::runtime;
using Bytes = std::vector<uint8_t>;
int checks = 0, failures = 0, hash_calls = 0, hash_fault = 0;
int64_t now_us = 10;
int64_t esp_timer_get_time() { return now_us; }
bool HashFault() { return ++hash_calls == hash_fault; }
void Test(bool ok, const char* name) {
    ++checks; if (!ok) { ++failures; std::printf("FAIL candidate-receive: %s\n", name); }
}
void Append(Bytes& out, uint64_t n, unsigned size) { for (unsigned i=0; i<size; ++i) out.push_back(n >> (8*i)); }
template<size_t N> void Append(Bytes& out, const std::array<uint8_t,N>& value) { out.insert(out.end(),value.begin(),value.end()); }
void Append(Bytes& out, const char* text) { out.insert(out.end(),text,text+std::strlen(text)); }
std::array<uint8_t,32> Hash(const Bytes& bytes) {
    std::array<uint8_t,32> result{};
    mbedtls_sha256_context ctx; mbedtls_sha256_init(&ctx);
    mbedtls_sha256_starts(&ctx,0); mbedtls_sha256_update(&ctx,bytes.data(),bytes.size());
    mbedtls_sha256_finish(&ctx,result.data()); mbedtls_sha256_free(&ctx); return result;
}
struct Input {
    RecoveryCandidateIdentity identity;
    Bytes bytes;
    std::vector<size_t> headers;
    std::vector<Bytes> files;
    bool reconstructed = false;
};
void Assemble(Input& in) {
    in.identity.manifest_sha256=Hash(in.files.front());
    auto& out = in.bytes;
    out.clear();
    in.headers.clear();
    Append(out,in.reconstructed?"WQC2":"WQC1"); Append(out,in.identity.nonce); Append(out,in.identity.mac); Append(out,in.identity.firmware_elf_sha256);
    Append(out,static_cast<uint8_t>(in.identity.domain),1); Append(out,in.files.size(),2);
    uint64_t total=0; for (const auto& file:in.files) total+=file.size(); Append(out,total,8); Append(out,in.identity.manifest_sha256);
    for (size_t i=0; i<in.files.size(); ++i) {
        const size_t journal=in.reconstructed?3:2;
        const unsigned role=i>=journal?(i==journal?3:4):i==2?5:i+1;
        in.headers.push_back(out.size()); Append(out,"WQCF"); Append(out,i,2); Append(out,role,1);
        Append(out,i<=journal?0:i-journal-1,2); Append(out,in.files[i].size(),8); Append(out,Hash(in.files[i]));
        out.insert(out.end(),in.files[i].begin(),in.files[i].end());
    }
    auto sha=Hash(out); Append(out,"WQCE"); Append(out,sha);
}
Input Make(bool note=false, size_t checkpoint_size=41, unsigned checkpoints=1) {
    Input in;
    in.identity.nonce.fill(0x11); in.identity.mac.fill(0x22); in.identity.firmware_elf_sha256.fill(0x33);
    in.identity.domain = note ? RecoveryCandidateDomain::kNote : RecoveryCandidateDomain::kWord;
    in.files = {Bytes(13,'m'),Bytes(17,'p'),Bytes(512,'j')};
    for (unsigned i=0; i<checkpoints; ++i) in.files.emplace_back(checkpoint_size, uint8_t(i));
    Assemble(in);
    return in;
}
struct Sink {
    RecoveryCandidateReceiver* receiver = nullptr;
    RecoveryCandidateIdentity identity;
    std::vector<Bytes> files;
    std::vector<RecoveryCandidateFile> descriptors;
    unsigned begins=0,ends=0,seals=0,aborts=0;
    int fail=0,expire=0,cancel_at=0;
    bool cancelled=false, reenter=false;
    static bool Cancelled(void* p) { return static_cast<Sink*>(p)->cancelled; }
    int Callback(int which) {
        if (expire==which) now_us=1000000;
        if (cancel_at==which) cancelled=true;
        if (reenter) {
            Test(receiver->Feed(nullptr,0)==ESP_ERR_INVALID_STATE,"reentrant feed refused");
            Test(receiver->Finish()==ESP_ERR_INVALID_STATE,"reentrant finish refused");
            Test(receiver->Begin(identity,Callbacks(),Budget())==ESP_ERR_INVALID_STATE,"reentrant reset refused");
            receiver->Abort();
        }
        return fail==which ? ESP_ERR_NO_MEM : ESP_OK;
    }
    static int Begin(const RecoveryCandidateFile& f, void* p) {
        auto& s=*static_cast<Sink*>(p); ++s.begins; s.descriptors.push_back(f); s.files.emplace_back(); return s.Callback(1);
    }
    static int Data(const uint8_t* p,size_t size,void* ptr) {
        auto& s=*static_cast<Sink*>(ptr); Test(size>0 && size<=512,"bounded callback block");
        s.files.back().insert(s.files.back().end(),p,p+size); return s.Callback(2);
    }
    static int End(void* p) { auto& s=*static_cast<Sink*>(p); ++s.ends; return s.Callback(3); }
    static int Seal(void* p) { auto& s=*static_cast<Sink*>(p); ++s.seals; return s.Callback(4); }
    static void Abort(void* p) { auto& s=*static_cast<Sink*>(p); ++s.aborts; s.files.clear(); s.descriptors.clear(); s.Callback(5); }
    RecoveryCandidateSink Callbacks() { return {Begin,Data,End,Seal,Abort,this}; }
    RecoveryCandidateBudget Budget() { return {1000000,Cancelled,this}; }
};
int Deliver(RecoveryCandidateReceiver& r, const Bytes& bytes,size_t chunk) {
    for (size_t i=0; i<bytes.size(); i+=chunk) {
        int error=r.Feed(bytes.data()+i,std::min(chunk,bytes.size()-i));
        if (error!=ESP_OK) return error;
    }
    return r.Finish();
}
void Bad(Input in,const char* label, size_t truncate=SIZE_MAX, bool reseal=true) {
    RecoveryCandidateReceiver receiver; Sink sink; sink.receiver=&receiver;
    now_us=10; hash_fault=0;
    // Isolate admission/file-hash defects from the enclosing transcript hash.
    // A stale nonce with a perfectly valid transcript still must be refused.
    if (reseal) {
        Bytes prefix(in.bytes.begin(),in.bytes.end()-36);
        auto sha=Hash(prefix); std::copy(sha.begin(),sha.end(),in.bytes.end()-32);
    }
    Test(receiver.Begin(in.identity,sink.Callbacks(),sink.Budget())==ESP_OK,"fault admission");
    if (truncate!=SIZE_MAX) in.bytes.resize(truncate);
    Test(Deliver(receiver,in.bytes,37)!=ESP_OK,label);
    Test(!receiver.result().transport_complete && sink.seals==0 && sink.aborts==1,"no success, staging discarded");
    receiver.Abort(); Test(sink.aborts==1,"abort once");
}
void Put64(Bytes& b,size_t at,uint64_t n) { for(unsigned i=0;i<8;++i)b[at+i]=n>>(8*i); }
void Suite() {
    auto base=Make();
    for (size_t chunk : {size_t(1),size_t(2),size_t(7),size_t(49),size_t(101),size_t(512),size_t(10000)}) {
        now_us=10; RecoveryCandidateReceiver r; Sink s; s.receiver=&r; s.identity=base.identity;
        Test(sizeof(r)<1024,"fixed receiver memory");
        Test(r.Feed(nullptr,0)==ESP_ERR_INVALID_STATE && r.Finish()==ESP_ERR_INVALID_STATE,"must begin");
        Test(r.Begin(base.identity,s.Callbacks(),s.Budget())==ESP_OK,"begin");
        Test(r.Feed(nullptr,0)==ESP_OK,"empty fragment");
        Test(r.Feed(base.bytes.data(),base.bytes.size()-36)==ESP_OK,"all files precede trailer");
        Test(!r.result().transport_complete && s.seals==0,"files do not imply complete");
        Bytes end(base.bytes.end()-36,base.bytes.end());
        Test(Deliver(r,end,chunk)==ESP_OK,"fragmented trailer and finish");
        Test(r.result().transport_complete && s.seals==1 && s.aborts==0 && s.files==base.files,"exact complete staging");
        Test(r.Feed(nullptr,0)==ESP_ERR_INVALID_STATE && r.Finish()==ESP_ERR_INVALID_STATE,"complete is terminal");
        r.Abort(); Test(s.aborts==0,"complete not aborted");
    }
    for(size_t chunk : {size_t(1),size_t(19),size_t(512),size_t(10000)}) {
        RecoveryCandidateReceiver r; Sink s; s.receiver=&r; now_us=10;
        Test(r.Begin(base.identity,s.Callbacks(),s.Budget())==ESP_OK && Deliver(r,base.bytes,chunk)==ESP_OK,"arbitrary stream fragmentation");
        Test(s.files==base.files,"arbitrary fragments exact bytes");
    }
    // Reject prefixes at every framing/payload/trailer boundary.
    for(size_t n=0;n<base.bytes.size();++n) Bad(base,"truncation",n);
    for(size_t at : {size_t(0),size_t(4),size_t(20),size_t(26),size_t(58),size_t(69)}) {
        auto in=base; in.bytes[at]^=0x40; Bad(in,"identity replay/misbinding");
    }
    for(uint64_t size : {uint64_t(0),uint64_t(3),kRecoveryCandidateMaxTotalBytes+1,UINT64_MAX}) {
        auto in=base; Put64(in.bytes,61,size); Bad(in,"declared total bounds");
    }
    for(unsigned count : {0U,3U,516U,65535U}) { auto in=base;in.bytes[59]=count;in.bytes[60]=count>>8;Bad(in,"file count bounds"); }
    for(size_t at:base.headers) {
        for(unsigned offset : {0U,4U,6U,7U,17U}) { auto in=base;in.bytes[at+offset]^=1;Bad(in,"file descriptor/hash identity"); }
        for(uint64_t size : {uint64_t(0),kRecoveryCandidateMaxFileBytes+1,UINT64_MAX}) {
            auto in=base;Put64(in.bytes,at+9,size);Bad(in,"individual size bounds");
        }
        auto in=base;in.bytes[at+49]^=1;Bad(in,"file payload hash mismatch");
    }
    for(size_t offset=base.bytes.size()-36;offset<base.bytes.size();++offset) {
        auto in=base;in.bytes[offset]^=1;Bad(in,"trailer integrity",SIZE_MAX,false);
    }
    { auto in=base;in.bytes.push_back(0);Bad(in,"trailing byte",SIZE_MAX,false); }
    // Every callback can fail/expire/cancel, including after apparent staging seal.
    for(int which=1;which<=4;++which) for(int fault=0;fault<3;++fault) {
        now_us=10;RecoveryCandidateReceiver r;Sink s;s.receiver=&r;
        if(fault==0)s.fail=which;else if(fault==1)s.expire=which;else s.cancel_at=which;
        Test(r.Begin(base.identity,s.Callbacks(),s.Budget())==ESP_OK,"callback fault begin");
        Test(Deliver(r,base.bytes,51)!=ESP_OK && !r.result().transport_complete && s.aborts==1,"callback fault discards");
    }
    { now_us=10;RecoveryCandidateReceiver r;Sink s;s.receiver=&r;s.identity=base.identity;s.reenter=true;
      Test(r.Begin(base.identity,s.Callbacks(),s.Budget())==ESP_OK && Deliver(r,base.bytes,128)==ESP_OK,"reentry cannot damage active receiver"); }
    { now_us=10;RecoveryCandidateReceiver r;Sink s;s.receiver=&r;
      Test(r.Begin(base.identity,s.Callbacks(),s.Budget())==ESP_OK,"restart initial");
      Test(r.Feed(base.bytes.data(),120)==ESP_OK,"restart partial");
      Test(r.Begin(base.identity,s.Callbacks(),s.Budget())==ESP_OK && s.aborts==1,"restart aborts old staging");
      Test(Deliver(r,base.bytes,512)==ESP_OK,"restart fresh success"); }
    { now_us=10;RecoveryCandidateReceiver r;Sink s;s.receiver=&r;
      r.Begin(base.identity,s.Callbacks(),s.Budget());
      Test(r.Feed(nullptr,1)==ESP_ERR_INVALID_ARG && s.aborts==1,"null nonempty input"); }
    for(int which=0;which<8;++which) {
        now_us=10;RecoveryCandidateReceiver r;Sink s;s.receiver=&r;auto id=base.identity;auto sink=s.Callbacks();
        if(which==0)id.nonce.fill(0);
        if(which==1)id.mac.fill(0);
        if(which==2)id.mac[0]|=1;
        if(which==3)id.firmware_elf_sha256.fill(0);
        if(which==4)id.manifest_sha256.fill(0);
        if(which==5)id.domain=static_cast<RecoveryCandidateDomain>(0);
        if(which==6)sink.seal=nullptr;
        if(which==7)sink.abort=nullptr;
        Test(r.Begin(id,sink,s.Budget())==ESP_ERR_INVALID_ARG && s.aborts==0,"invalid admission");
    }
    { now_us=1000000;RecoveryCandidateReceiver r;Sink s;s.receiver=&r;
      Test(r.Begin(base.identity,s.Callbacks(),s.Budget())==ESP_ERR_TIMEOUT && s.aborts==1,"expired admission"); }
    { now_us=10;RecoveryCandidateReceiver r;Sink s;s.receiver=&r;s.cancelled=true;
      Test(r.Begin(base.identity,s.Callbacks(),s.Budget())==ESP_ERR_INVALID_STATE && s.aborts==1,"cancelled admission"); }
    unsigned calls=0;
    { now_us=10;hash_calls=0;RecoveryCandidateReceiver r;Sink s;s.receiver=&r;
      r.Begin(base.identity,s.Callbacks(),s.Budget());Deliver(r,base.bytes,512);calls=hash_calls; }
    for(unsigned n=1;n<=calls;++n) {
        now_us=10;hash_calls=0;hash_fault=n;RecoveryCandidateReceiver r;Sink s;s.receiver=&r;
        int error=r.Begin(base.identity,s.Callbacks(),s.Budget());if(error==ESP_OK)error=Deliver(r,base.bytes,512);
        Test(error!=ESP_OK && s.aborts==1 && !r.result().transport_complete,"every hash API failure");
    }
    hash_fault=0;
    std::printf("Candidate SHA fault matrix: %u call sites\n",calls);
    for (auto in : {Make(false,96*1024+16),Make(true,128*1024+16),Make(false,16,512)}) {
        now_us=10;RecoveryCandidateReceiver r;Sink s;s.receiver=&r;
        Test(r.Begin(in.identity,s.Callbacks(),s.Budget())==ESP_OK && Deliver(r,in.bytes,511)==ESP_OK,"maximum checkpoints/size accepted");
        Test(s.files==in.files,"maximum bytes exact");
    }
    Bad(Make(false,96*1024+17),"word checkpoint size excess");
    Bad(Make(true,128*1024+17),"note checkpoint size excess");
}
int main(int argc,char** argv) {
    if(argc==1) Suite();
    else {
        Test(argc==6,"interop arguments");if(argc!=6)return 2;
        std::ifstream input(argv[1],std::ios::binary);Bytes bytes((std::istreambuf_iterator<char>(input)),{});
        RecoveryCandidateIdentity id;id.nonce.fill(0x11);id.mac.fill(0x22);id.firmware_elf_sha256.fill(0x33);
        id.domain=std::string(argv[3])=="word"?RecoveryCandidateDomain::kWord:RecoveryCandidateDomain::kNote;
        Test(std::strlen(argv[2])==64,"independent interop pin");
        for(unsigned i=0;i<32;++i) { unsigned n=0;std::sscanf(argv[2]+2*i,"%2x",&n);id.manifest_sha256[i]=n; }
        RecoveryCandidateReceiver r;Sink s;s.receiver=&r;
        Test(r.Begin(id,s.Callbacks(),s.Budget())==ESP_OK,"interop begin");
        const int error=Deliver(r,bytes,23);
        if(std::string(argv[4])=="reject") Test(error!=ESP_OK && !r.result().transport_complete && s.aborts==1,"interop reject");
        else {
            Test(error==ESP_OK && r.result().transport_complete && s.aborts==0 && s.files.size()>=4,"Python host bytes accepted");
            for(size_t i=0;i<s.files.size();++i) {
                char name[48];
                if(i==0)std::snprintf(name,sizeof(name),"manifest.json");
                else if(i==1)std::snprintf(name,sizeof(name),"proof.json");
                else if(i==2)std::snprintf(name,sizeof(name),"journal.v1");
                else std::snprintf(name,sizeof(name),"checkpoint-%02u.v1",static_cast<unsigned>(i-3));
                std::ifstream expected(std::string(argv[5])+"/"+name,std::ios::binary);
                Bytes wanted((std::istreambuf_iterator<char>(expected)),{});
                Test(expected.is_open() && wanted==s.files[i],"actual native candidate bytes handed to RAM sink exactly");
            }
        }
    }
    std::printf("Recovery candidate receiver: %d checks, %d failures (production decoder, RAM sink; NOT HIL)\n",checks,failures);
    return failures?1:0;
}
