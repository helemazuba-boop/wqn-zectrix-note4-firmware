#include "runtime/recovery_pack_source.h"
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <new>
#include <type_traits>
#include <sys/stat.h>
#include <unistd.h>
#include "cJSON.h"
#include "device_protocol/json_depth_guard.h"
#include "device_protocol/json_syntax_probe.h"
#include "device_protocol/json_wire_lexemes.h"
#include "device_protocol/note_study.h"
#include "device_protocol/receipt_values.h"
#include "device_protocol/word_study.h"
#include "device_protocol/word_edition.h"
#include "esp_spiffs.h"
#include "esp_timer.h"
#include "mbedtls/sha256.h"
#include "runtime/pack_stream_path_lease.h"
#include "runtime/storage_evidence.h"
#include "runtime/storage_schema.h"
#include "runtime/storage_temp_file_lease.h"
#include "services/storage_service.h"

namespace wqn::runtime {
static_assert(sizeof(RecoveryPackEntry)<=128 && std::is_trivially_destructible_v<RecoveryPackEntry>);
namespace {
constexpr size_t kMaxPackBytes=protocol::word_study_v1::kMaxPackBytes,kMaxDirectoryEntries=8192;
static_assert(kMaxPackBytes==protocol::note_study_v1::kMaxPackBytes);
constexpr size_t LineLimit(bool word){return word?protocol::word_study_v1::kMaxPackLineBytes:protocol::note_study_v1::kMaxPackLineBytes;}
std::atomic_flag g_reading=ATOMIC_FLAG_INIT;
struct Release {~Release(){g_reading.clear(std::memory_order_release);}};
struct File {int fd=-1;~File(){if(fd>=0)close(fd);}bool Close(){const int n=fd;fd=-1;return close(n)==0;}};
struct Directory {DIR* p=nullptr;~Directory(){if(p)closedir(p);}bool Close(){auto* n=p;p=nullptr;return closedir(n)==0;}};
struct Free {void operator()(char* p) const {heap_caps_free(p);}};
struct Hash {mbedtls_sha256_context context;Hash(){mbedtls_sha256_init(&context);}~Hash(){mbedtls_sha256_free(&context);}};
esp_err_t Check(const RecoverySessionSourceBudget& budget){
    if(budget.cancelled && budget.cancelled(budget.context))return ESP_ERR_INVALID_STATE;
    return esp_timer_get_time()>=budget.deadline_us?ESP_ERR_TIMEOUT:ESP_OK;
}
uint32_t IdHash(std::string_view id){
    uint32_t value=2166136261U;
    for(unsigned char c:id){if(c>='A'&&c<='F')c+='a'-'A';value=(value^c)*16777619U;}
    return value;
}
bool Same(const struct stat& a,const struct stat& b){
    return S_ISREG(a.st_mode)&&S_ISREG(b.st_mode)&&a.st_size==b.st_size&&a.st_mtime==b.st_mtime;
}
bool Utf8(std::string_view text){
    for(size_t i=0;i<text.size();){
        const auto first=static_cast<uint8_t>(text[i++]);if(first<128)continue;
        unsigned count=0;uint32_t code=0,minimum=0;
        if(first>=0xc2&&first<=0xdf){count=1;code=first&31;minimum=0x80;}
        else if(first>=0xe0&&first<=0xef){count=2;code=first&15;minimum=0x800;}
        else if(first>=0xf0&&first<=0xf4){count=3;code=first&7;minimum=0x10000;}else return false;
        if(count>text.size()-i)return false;
        while(count--){const auto c=static_cast<uint8_t>(text[i++]);if((c&0xc0)!=0x80)return false;code=(code<<6)|(c&63);}
        if(code<minimum || code>0x10ffff || (code>=0xd800&&code<=0xdfff))return false;
    }
    return true;
}
bool ShaText(std::string_view s){
    if(s.size()!=64)return false;
    for(char c:s)if(!((c>='0'&&c<='9')||(c>='a'&&c<='f')))return false;
    return true;
}
bool Managed(std::string_view name,bool word,std::string_view hash_prefix){
    const auto prefix=word?std::string_view("wp_"):std::string_view("np_");
    const auto suffix=word?std::string_view(".wqwp"):std::string_view(".wqnp");
    if(name.size()<22 || name.size()>27 ||
        (name.substr(0,3)!=prefix && !(word && name.substr(0,3)=="wj_")) ||
        name.substr(name.size()-5)!=suffix)return false;
    const size_t stem=name.size()-21;if(stem<1 || stem>6 || name[3+stem]!='_')return false;
    for(size_t i=3;i<3+stem;++i)if(!((name[i]>='0'&&name[i]<='9')||(name[i]>='a'&&name[i]<='z')))return false;
    return name.substr(4+stem,12)==hash_prefix;
}
// Known fields are unique after JSON escape decoding. Unknown fields remain
// opaque bytes under the complete file hash and are never rewritten.
struct Fields {
    cJSON* root;bool valid=true;
    cJSON* Get(const char* name){
        cJSON* found=nullptr;
        for(auto* child=root->child;child;child=child->next)if(child->string&&std::strcmp(child->string,name)==0){if(found)valid=false;else found=child;}
        return found;
    }
    std::string_view Text(const char* name,bool required=true){
        auto* field=Get(name);
        if(!field || cJSON_IsNull(field)){if(required)valid=false;return {};}
        if(!cJSON_IsString(field) || !field->valuestring){valid=false;return {};}
        return field->valuestring;
    }
    bool Number(const char* name,double minimum,double maximum,uint64_t* output){
        auto* field=Get(name);
        if(!cJSON_IsNumber(field)||!std::isfinite(field->valuedouble)||std::floor(field->valuedouble)!=field->valuedouble||field->valuedouble<minimum||field->valuedouble>maximum){valid=false;return false;}
        *output=static_cast<uint64_t>(field->valuedouble);return true;
    }
    bool Sort(int32_t* output){
        auto* field=Get("sort_index");
        if(!cJSON_IsNumber(field)||!std::isfinite(field->valuedouble)||std::floor(field->valuedouble)!=field->valuedouble||field->valuedouble<INT32_MIN||field->valuedouble>INT32_MAX){valid=false;return false;}
        *output=static_cast<int32_t>(field->valuedouble);return true;
    }
};
struct Decoder {
    const RecoveryPackSourceRequest& request;RecoveryPackIndex& index;
    const RecoverySessionSourceBudget& budget;size_t lines=0,rows=0;
    esp_err_t Line(char* raw,size_t size){
        const bool word=request.domain==RecoveryPackDomain::kWord;
        if(size&&raw[size-1]=='\r')--size;
        const size_t cap=LineLimit(word);
        if(size>cap)return ESP_ERR_INVALID_SIZE;
        raw[size]=0;
        if(word && lines++==0)return std::string_view(raw,size)=="WQN_WORD_PACK_V2"?ESP_OK:ESP_ERR_INVALID_RESPONSE;
        if(!word)++lines;
        const std::string_view text(raw,size);
        if(!Utf8(text)||!protocol::JsonInputWithinLimits(raw,size,8)||!protocol::StrictJsonLexemes(text)||!protocol::JsonSyntaxProbe(text).Complete())return ESP_ERR_INVALID_RESPONSE;
        const char* end=nullptr;
        std::unique_ptr<cJSON,decltype(&cJSON_Delete)> document(cJSON_ParseWithLengthOpts(raw,size+1,&end,true),cJSON_Delete);
        // Complete syntax/depth/representability was checked without allocation.
        // A null DOM must remain held as a resource failure, never corruption
        // permission or a reason to select some other file.
        if(!document)return ESP_ERR_NO_MEM;
        if(!cJSON_IsObject(document.get()) || end!=raw+size)return ESP_ERR_INVALID_RESPONSE;
        Fields fields{document.get()};
        if(lines==(word?2U:1U)){
            uint64_t schema=0,revision=0,count=0;
            const auto scope=fields.Text(word?"deck_id":"notebook_id");
            fields.Number(word?"schema_version":"v",0,protocol::v3::kMaxSafeJsonInteger,&schema);
            fields.Number(word?"revision":"content_revision",0,protocol::v3::kMaxSafeJsonInteger,&revision);
            fields.Number(word?"entry_count":"count",0,word?protocol::word_study_v1::kMaxPackEntries:protocol::note_study_v1::kMaxPackEntries,&count);
            if(word && (fields.Text("format")!="jsonl" || fields.Text("compression")!="none" ||
                !protocol::word_edition::IsStudyLexicon(fields.Text("lexicon_type"))))return ESP_ERR_INVALID_RESPONSE;
            if(!fields.valid || schema!=(word?protocol::word_study_v1::kPackSchemaVersion:protocol::note_study_v1::kPackSchemaVersion) || scope!=request.scope_id.data() || revision!=request.content_revision)return ESP_ERR_INVALID_RESPONSE;
            index.domain=request.domain;index.scope_id=request.scope_id;index.content_revision=revision;index.entry_count=count;
            if(count){
                size_t capacity=1;while(capacity<count*2)capacity*=2;
                const size_t bytes=count*sizeof(RecoveryPackEntry)+capacity*sizeof(uint16_t);
                index.workspace=heap_caps_malloc(bytes,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
                if(!index.workspace)return ESP_ERR_NO_MEM;
                std::memset(index.workspace,0,bytes);index.entries=static_cast<RecoveryPackEntry*>(index.workspace);
                index.id_index=reinterpret_cast<uint16_t*>(index.entries+count);index.hash_capacity=capacity;
            }
            return ESP_OK;
        }
        if(rows>=index.entry_count)return ESP_ERR_INVALID_SIZE;
        const auto id=fields.Text(word?"id":"note_id",!word);
        const auto alias=word?fields.Text("word_id",false):std::string_view{};
        const auto chosen=id.empty()?alias:id;
        const auto scope=fields.Text(word?"deck_id":"notebook_id");
        uint64_t revision=0;int32_t sort=0;
        fields.Number("revision",1,INT32_MAX,&revision);fields.Sort(&sort);
        if(!protocol::outbox::values::Uuid(chosen) || (!id.empty()&&!alias.empty()&&id!=alias) || scope!=request.scope_id.data())return ESP_ERR_INVALID_RESPONSE;
        std::string_view spelling;
        if(word){
            spelling=fields.Text("word");const auto normalized=fields.Text("normalized_word");
            if(spelling.empty()||spelling.size()>80||normalized.empty()||normalized.size()>80)return ESP_ERR_INVALID_RESPONSE;
            for(const auto* key:{"phonetic","meaning","example","example_translation","part_of_speech","status","due_at"})(void)fields.Text(key,false);
        }else{
            const auto title=fields.Text("title"),content=fields.Text("content");
            if(title.empty()||title.size()>480||content.empty()||content.size()>16384)return ESP_ERR_INVALID_RESPONSE;
            auto* images=fields.Get("image_ids");size_t count=0;
            if(images&&!cJSON_IsNull(images)){
                if(!cJSON_IsArray(images)||cJSON_GetArraySize(images)>4)return ESP_ERR_INVALID_RESPONSE;
                for(auto* image=images->child;image;image=image->next){if(!cJSON_IsString(image)||!image->valuestring||!ShaText(image->valuestring))return ESP_ERR_INVALID_RESPONSE;++count;}
            }
            auto* gray=fields.Get("gray4_image_ids");
            if(gray&&!cJSON_IsNull(gray)){
                if(!cJSON_IsArray(gray)||static_cast<size_t>(cJSON_GetArraySize(gray))!=count)return ESP_ERR_INVALID_RESPONSE;
                for(auto* image=gray->child;image;image=image->next)if(!cJSON_IsNull(image)&&(!cJSON_IsString(image)||!image->valuestring||!ShaText(image->valuestring)))return ESP_ERR_INVALID_RESPONSE;
            }
        }
        if(!fields.valid)return ESP_ERR_INVALID_RESPONSE;
        size_t slot=IdHash(chosen)&(index.hash_capacity-1);
        for(size_t probes=0;probes<index.hash_capacity;++probes){
            if((probes&63U)==0){auto error=Check(budget);if(error!=ESP_OK)return error;}
            const uint16_t old=index.id_index[slot];
            if(old==0)break;
            if(protocol::outbox::values::SameUuid(index.entries[old-1].id.data(),chosen))return ESP_ERR_INVALID_STATE;
            slot=(slot+1)&(index.hash_capacity-1);
        }
        auto* entry=new(index.entries+rows) RecoveryPackEntry;
        std::memcpy(entry->id.data(),chosen.data(),chosen.size());
        if(!spelling.empty())std::memcpy(entry->word.data(),spelling.data(),spelling.size());
        entry->sort_index=sort;entry->revision=revision;index.id_index[slot]=++rows;
        return ESP_OK;
    }
    esp_err_t Finish() const {
        return lines>=(request.domain==RecoveryPackDomain::kWord?2U:1U)&&rows==index.entry_count?ESP_OK:ESP_ERR_INVALID_SIZE;
    }
};
esp_err_t Read(const char* path,const RecoverySessionSourceBudget& budget,
    std::array<uint8_t,32>* digest,uint32_t* size,Decoder* decoder=nullptr){
    auto error=Check(budget);if(error!=ESP_OK)return error;
    struct stat before{};if(stat(path,&before)!=0)return ESP_FAIL;
    if(!S_ISREG(before.st_mode)||before.st_size<0||static_cast<uint64_t>(before.st_size)>kMaxPackBytes)return ESP_ERR_INVALID_SIZE;
    File file;file.fd=open(path,O_RDONLY);if(file.fd<0)return errno==ENOMEM?ESP_ERR_NO_MEM:ESP_FAIL;
    struct stat opened{};if(fstat(file.fd,&opened)!=0||!Same(before,opened))return ESP_FAIL;
    const size_t line_cap=decoder?LineLimit(decoder->request.domain==RecoveryPackDomain::kWord):0;
    std::unique_ptr<char,Free> line;
    if(decoder){line.reset(static_cast<char*>(heap_caps_malloc(line_cap+2,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT)));if(!line)return ESP_ERR_NO_MEM;}
    Hash hash;if(mbedtls_sha256_starts(&hash.context,0)!=0)return ESP_FAIL;
    uint8_t scratch[512];size_t offset=0,used=0;
    for(;;){
        error=Check(budget);if(error!=ESP_OK)return error;
        const size_t want=offset<static_cast<size_t>(before.st_size)?std::min<size_t>(sizeof(scratch),before.st_size-offset):1;
        const ssize_t got=read(file.fd,scratch,want);
        if(got<0){if(errno==EINTR)continue;return ESP_FAIL;}
        if(offset==static_cast<size_t>(before.st_size)){if(got!=0)return ESP_FAIL;break;}
        if(got==0||static_cast<size_t>(got)>want)return ESP_FAIL;
        if(mbedtls_sha256_update(&hash.context,scratch,got)!=0)return ESP_FAIL;
        if(decoder)for(ssize_t i=0;i<got;++i){
            if(scratch[i]=='\n'){error=decoder->Line(line.get(),used);used=0;if(error!=ESP_OK)return error;}
            else{if(used>=line_cap+1)return ESP_ERR_INVALID_SIZE;line.get()[used++]=scratch[i];}
        }
        offset+=got;
    }
    if(decoder){
        if(used){if(decoder->request.domain==RecoveryPackDomain::kWord)return ESP_ERR_INVALID_SIZE;error=decoder->Line(line.get(),used);if(error!=ESP_OK)return error;}
        error=decoder->Finish();if(error!=ESP_OK)return error;
    }
    struct stat after{},named{};
    if(fstat(file.fd,&after)!=0||stat(path,&named)!=0||!Same(before,after)||!Same(before,named))return ESP_FAIL;
    if(!file.Close())return ESP_FAIL;
    if(mbedtls_sha256_finish(&hash.context,digest->data())!=0)return ESP_FAIL;
    error=Check(budget);if(error!=ESP_OK)return error;
    *size=before.st_size;return ESP_OK;
}
}
void RecoveryPackIndexDeleter::operator()(RecoveryPackIndex* p) const {if(p){heap_caps_free(p->workspace);p->~RecoveryPackIndex();heap_caps_free(p);}}
const RecoveryPackEntry* RecoveryPackIndex::Find(std::string_view id) const {
    const auto* entry=FindUuid(id);
    return entry && id==entry->id.data()?entry:nullptr;
}
const RecoveryPackEntry* RecoveryPackIndex::FindUuid(std::string_view id) const {
    if(!hash_capacity || !protocol::outbox::values::Uuid(id))return nullptr;
    size_t slot=IdHash(id)&(hash_capacity-1);
    for(size_t probes=0;probes<hash_capacity;++probes){const auto at=id_index[slot];if(!at)return nullptr;if(protocol::outbox::values::SameUuid(id,entries[at-1].id.data()))return entries+at-1;slot=(slot+1)&(hash_capacity-1);}
    return nullptr;
}
static esp_err_t RunPack(const RecoveryPackSourceRequest& request,const RecoverySessionSourceBudget& budget,
    RecoveryPackIndexOwner* output,RecoveryPackSourceProof* proof,const RecoveryPackSourceProof* previous){
    if((!output&&!previous)||!proof)return ESP_ERR_INVALID_ARG;
    if(g_reading.test_and_set(std::memory_order_acquire))return ESP_ERR_INVALID_STATE;
    Release release;const auto retained=request;const auto retained_budget=budget;*proof={};
    const auto original=previous?*previous:RecoveryPackSourceProof{};
    const auto fail=[&](esp_err_t error){proof->payload_complete=false;return proof->error=error;};
    const bool word=retained.domain==RecoveryPackDomain::kWord;
    if((!word&&retained.domain!=RecoveryPackDomain::kNote)||retained_budget.deadline_us<=0||retained.scope_id[36]!=0||
        !protocol::outbox::values::Uuid(retained.scope_id.data())||retained.content_revision>protocol::v3::kMaxSafeJsonInteger)return fail(ESP_ERR_INVALID_ARG);
    if(!services::IsStorageServiceTask())return fail(ESP_ERR_INVALID_STATE);
    auto error=Check(retained_budget);if(error!=ESP_OK)return fail(error);
    StorageEvidenceBootContext boot;
    if(ReadStorageEvidenceBootContextOnOwner(&boot)!=ESP_OK||boot.preservation_only||boot.observed_generation!=kStorageSchemaGeneration||
       !esp_spiffs_mounted("storage")||HasActiveStorageTempFileLease()||HasActivePackStreamPath())return fail(ESP_ERR_INVALID_STATE);
    char hex[13]={};constexpr char digits[]="0123456789abcdef";
    for(size_t i=0;i<6;++i){hex[2*i]=digits[retained.sha256[i]>>4];hex[2*i+1]=digits[retained.sha256[i]&15];}
    Directory directory;directory.p=opendir("/storage");if(!directory.p)return fail(errno==ENOMEM?ESP_ERR_NO_MEM:ESP_FAIL);
    for(;;){
        error=Check(retained_budget);if(error!=ESP_OK)return fail(error);
        errno=0;auto* entry=readdir(directory.p);if(!entry){if(errno)return fail(ESP_FAIL);break;}
        if(++proof->directory_entries>kMaxDirectoryEntries)return fail(ESP_ERR_INVALID_SIZE);
        const size_t length=strnlen(entry->d_name,sizeof(entry->d_name));if(length==sizeof(entry->d_name))return fail(ESP_ERR_INVALID_RESPONSE);
        if(!Managed({entry->d_name,length},word,hex))continue;
        ++proof->prefix_candidates;
        char path[41]="/storage/";std::memcpy(path+9,entry->d_name,length+1);
        std::array<uint8_t,32> digest{};uint32_t size=0;
        error=Read(path,retained_budget,&digest,&size);if(error!=ESP_OK)return fail(error);
        if(digest!=retained.sha256)continue;
        ++proof->full_sha_matches;
        if(proof->selected_basename[0]==0||std::strcmp(entry->d_name,proof->selected_basename.data())<0){
            proof->selected_basename={};
            std::memcpy(proof->selected_basename.data(),entry->d_name,length+1);proof->bytes=size;proof->sha256=digest;
        }
    }
    if(!directory.Close())return fail(ESP_FAIL);
    if(proof->full_sha_matches==0)return fail(ESP_ERR_NOT_FOUND);
    proof->full_sha_verified=true;
    error=Check(retained_budget);if(error!=ESP_OK)return fail(error);
    char path[41]="/storage/";std::memcpy(path+9,proof->selected_basename.data(),proof->selected_basename.size());
    std::array<uint8_t,32> digest{};uint32_t size=0;
    if(previous){
        if(original.error!=ESP_OK||!original.payload_complete||!original.full_sha_verified||
            original.selected_basename!=proof->selected_basename||original.sha256!=proof->sha256||
            original.bytes!=proof->bytes||original.prefix_candidates!=proof->prefix_candidates||
            original.full_sha_matches!=proof->full_sha_matches)return fail(ESP_ERR_INVALID_STATE);
        error=Read(path,retained_budget,&digest,&size);
        if(error!=ESP_OK)return fail(error);
        return digest==original.sha256&&size==original.bytes?ESP_OK:fail(ESP_ERR_INVALID_CRC);
    }
    auto* raw=static_cast<RecoveryPackIndex*>(heap_caps_malloc(sizeof(RecoveryPackIndex),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT));
    if(!raw)return fail(ESP_ERR_NO_MEM);
    RecoveryPackIndexOwner parsed(new(raw) RecoveryPackIndex);Decoder decoder{retained,*parsed,retained_budget};
    error=Read(path,retained_budget,&digest,&size,&decoder);if(error!=ESP_OK)return fail(error);
    if(digest!=retained.sha256||size!=proof->bytes)return fail(ESP_ERR_INVALID_CRC);
    error=Check(retained_budget);if(error!=ESP_OK)return fail(error);
    *output=std::move(parsed);proof->payload_complete=true;return proof->error=ESP_OK;
}
esp_err_t ReadRecoveryPackOnOwner(const RecoveryPackSourceRequest& request,const RecoverySessionSourceBudget& budget,
    RecoveryPackIndexOwner* output,RecoveryPackSourceProof* proof){
    return RunPack(request,budget,output,proof,nullptr);
}
esp_err_t RecheckRecoveryPackOnOwner(const RecoveryPackSourceRequest& request,const RecoveryPackSourceProof& previous,
    const RecoverySessionSourceBudget& budget){
    RecoveryPackSourceProof current;
    return RunPack(request,budget,nullptr,&current,&previous);
}
} // namespace wqn::runtime
