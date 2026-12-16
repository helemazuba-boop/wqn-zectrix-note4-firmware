#include "runtime/bounded_word_eligibility.h"
#include <cstring>
#include <new>
#include "device_protocol/receipt_values.h"
#include "esp_rom_crc.h"

namespace wqn {
namespace {
constexpr size_t kHeader=16,kLimit=20U*1024U;
uint64_t Le(const uint8_t* bytes,size_t size){
    uint64_t value=0;for(size_t i=0;i<size;++i)value|=uint64_t(bytes[i])<<(8*i);return value;
}
class Reader {
public:
    Reader(const uint8_t* bytes,size_t size):bytes_(bytes),size_(size){}
    template<class T> bool Scalar(T* value){
        if(sizeof(T)>size_-at_)return false;
        *value=static_cast<T>(Le(bytes_+at_,sizeof(T)));at_+=sizeof(T);return true;
    }
    template<size_t N> bool Text(storage_codec::Text<N>* text){
        uint16_t n=0;if(!Scalar(&n)||n>size_-at_||!text->assign(reinterpret_cast<const char*>(bytes_+at_),n))return false;
        at_+=n;return true;
    }
    template<size_t N> bool Fixed(char (&text)[N]){
        uint16_t n=0;if(!Scalar(&n)||n>=N||n>size_-at_)return false;
        std::memset(text,0,N);std::memcpy(text,bytes_+at_,n);at_+=n;return true;
    }
    bool Done()const{return at_==size_;}
private:
    const uint8_t* bytes_;size_t size_,at_=0;
};
bool Hex(std::string_view text){
    if(text.size()!=64)return false;
    for(char c:text)if(!((c>='0'&&c<='9')||(c>='a'&&c<='f')))return false;
    return true;
}
template<class T> std::string_view View(const T& t){return storage_codec::View(t);}
void Number(storage_codec::Comparator& out,uint64_t value,size_t n){
    uint8_t raw[8];for(size_t i=0;i<n;++i)raw[i]=value>>(8*i);out.Append(raw,n);
}
void Text(storage_codec::Comparator& out,std::string_view text){
    Number(out,text.size(),2);out.Append(text.data(),text.size());
}
bool Canonical(const uint8_t* payload,size_t size,const BoundedWordEligibility& e){
    namespace values=protocol::outbox::values;
    if(!values::Uuid(View(e.round_id))||(!e.scope_deck_id.empty()&&!values::Uuid(View(e.scope_deck_id)))||
       !Hex(View(e.actor_binding))||!Hex(View(e.item_ids_sha256))||
       e.progress_revision>protocol::v3::kMaxSafeJsonInteger||e.mastered_bitmap.empty()||
       !e.snapshot.complete()||e.snapshot.empty())return false;
    for(char c:View(e.mastered_bitmap))if(c!='0'&&c!='1')return false;
    storage_codec::Comparator out(payload,size);
    Number(out,e.deck_scope_generation,4);Number(out,e.progress_revision,8);
    Text(out,View(e.round_id));Text(out,View(e.scope_deck_id));Text(out,View(e.actor_binding));
    Text(out,View(e.item_ids_sha256));Text(out,View(e.mastered_bitmap));Number(out,e.snapshot.size(),2);
    for(size_t i=0;i<e.snapshot.size();++i){
        const auto& pin=e.snapshot[i];
        if(!values::Uuid(View(pin.deck_id))||!Hex(View(pin.sha256))||pin.pack_revision==0||
           pin.pack_revision>protocol::v3::kMaxSafeJsonInteger||pin.content_revision>protocol::v3::kMaxSafeJsonInteger)return false;
        // A logical UUID alias cannot stand for a second independent pack.
        for(size_t j=0;j<i;++j)if(values::SameUuid(View(pin.deck_id),View(e.snapshot[j].deck_id)))return false;
        Text(out,View(pin.deck_id));Text(out,View(pin.sha256));Number(out,pin.content_revision,8);Number(out,pin.pack_revision,8);
    }
    return out.matches();
}
}
esp_err_t DecodeBoundedWordEligibilityBytes(const uint8_t* bytes,size_t size,BoundedWordEligibility* out){
    if(!bytes||!out)return ESP_ERR_INVALID_ARG;
    if(size<kHeader||size>kLimit)return ESP_ERR_INVALID_SIZE;
    if(Le(bytes,4)!=UINT32_C(0x4c455157)||Le(bytes+4,2)!=1||Le(bytes+6,2)!=0)return ESP_ERR_INVALID_STATE;
    if(Le(bytes+8,4)!=size-kHeader)return ESP_ERR_INVALID_SIZE;
    const auto* payload=bytes+kHeader;const size_t count=size-kHeader;
    if((esp_rom_crc32_le(UINT32_MAX,payload,count)^UINT32_MAX)!=Le(bytes+12,4))return ESP_ERR_INVALID_CRC;
    new(out) BoundedWordEligibility{};Reader reader(payload,count);uint16_t pins=0;
    if(!reader.Scalar(&out->deck_scope_generation)||!reader.Scalar(&out->progress_revision)||
       !reader.Text(&out->round_id)||!reader.Text(&out->scope_deck_id)||!reader.Text(&out->actor_binding)||
       !reader.Text(&out->item_ids_sha256)||!reader.Text(&out->mastered_bitmap)||!reader.Scalar(&pins)||pins>32)return ESP_ERR_INVALID_STATE;
    for(size_t i=0;i<pins;++i){
        StoredWordPackSnapshot pin;
        if(!reader.Fixed(pin.deck_id)||!reader.Fixed(pin.sha256)||!reader.Scalar(&pin.content_revision)||
           !reader.Scalar(&pin.pack_revision))return ESP_ERR_INVALID_STATE;
        out->snapshot.push_back(pin);
    }
    return reader.Done()&&Canonical(payload,count,*out)?ESP_OK:ESP_ERR_INVALID_STATE;
}
size_t RetainedWordEligibilityMaxBytes(){return kLimit;}
} // namespace wqn
