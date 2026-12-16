#include <cstdio>
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include "cJSON.h"
#include "device_protocol/outbox_receipts.h"
using namespace wqn::protocol::outbox;
size_t attempts=0,fail_at=0,live=0,checks=0,failures=0;
void* Allocate(size_t n) { ++attempts; if (fail_at&&attempts==fail_at) return nullptr; void* p=std::malloc(n); if(p)++live; return p; }
void Release(void* p) { if(p){--live;std::free(p);} }
void Check(bool good,const char* label) {++checks;if(!good){++failures;std::printf("FAIL receipt-codec: %s\n",label);}}
cJSON* Get(cJSON* o,const char* k){return cJSON_GetObjectItemCaseSensitive(o,k);}
const char* Text(cJSON* o,const char* k){auto* v=Get(o,k);return cJSON_IsString(v)?v->valuestring:"";}
ReceiptQuery Query(cJSON* test) {
    cJSON* value=Get(test,"query");ReceiptQuery q;
    q.user_id=Text(value,"user_id");q.device_id=Text(value,"device_id");q.session_id=Text(value,"session_id");
    q.domain=Text(value,"domain");q.mode=Text(value,"mode");
    cJSON* ids=Get(value,"request_ids");q.count=cJSON_GetArraySize(ids);
    for(size_t i=0;i<std::min(q.count,kMaxReceiptIds);++i)q.request_ids[i]=cJSON_GetArrayItem(ids,i)->valuestring;
    return q;
}
int main(int argc,char** argv) {
    if(argc!=2)return 2;
    cJSON_Hooks hooks{Allocate,Release};cJSON_InitHooks(&hooks);
    std::ifstream in(argv[1]);std::string text((std::istreambuf_iterator<char>(in)),{});
    cJSON* root=cJSON_Parse(text.c_str());if(!root)return 2;
    size_t builder_sites=0,parser_sites=0;
    for(cJSON* test=root->child;test;test=test->next) {
        auto q=Query(test);const char* name=Text(test,"name");
        ReceiptMetadata meta{Text(test,"request_id"),"boot_receipt_fixture_0001","0.1.0-test"};
        const char* body=Text(test,"body");size_t bytes=std::strlen(body);
        // Outer fixture strings can encode a raw NUL suffix separately.
        std::string raw(body,bytes);
        if(cJSON_IsTrue(Get(test,"raw_nul")))raw.append("\0trailing",9);
        bool expected=cJSON_IsTrue(Get(test,"expected"));
        size_t baseline=live;
        attempts=0;auto error=ValidateReceiptResponse(q,meta.request_id,raw.data(),raw.size());
        size_t sites=attempts;
        Check((error==ESP_OK)==expected,name);Check(live==baseline,"parser releases every allocation");
        if(expected&&parser_sites==0) {
            parser_sites=sites;
            for(size_t at=1;at<=sites;++at) {
                attempts=0;fail_at=at;
                auto allocation_error=ValidateReceiptResponse(q,meta.request_id,raw.data(),raw.size());
                fail_at=0;
                Check(allocation_error==ESP_ERR_NO_MEM,"each parser allocation failure stops evidence");
                Check(live==baseline,"parser failure leaks no partial tree");
            }
        }
        char* built=reinterpret_cast<char*>(1);size_t built_size=99;attempts=0;
        error=BuildReceiptRequest(q,meta,&built,&built_size);sites=attempts;
        bool query_valid=cJSON_IsTrue(Get(test,"query_valid"));
        Check((error==ESP_OK)==query_valid,"builder follows admission policy");
        if(error==ESP_OK) {
            cJSON* decoded=cJSON_ParseWithLength(built,built_size);
            Check(decoded&&std::string(Text(decoded,"request_id"))==meta.request_id&&
                std::string(Text(decoded,"session_id"))==q.session_id&&
                std::string(Text(decoded,"contract"))==kReceiptContract,"builder uses exact view values");
            Check(decoded&&cJSON_GetArraySize(decoded)==8&&Get(decoded,"actor")==nullptr&&Get(decoded,"mode")==nullptr,"request sends only the read contract");
            Check(decoded&&cJSON_GetArraySize(Get(decoded,"request_ids"))==static_cast<int>(q.count),"builder retains all original IDs");
            for(size_t i=0;decoded&&i<q.count;++i)
                Check(std::string(cJSON_GetArrayItem(Get(decoded,"request_ids"),i)->valuestring)==q.request_ids[i],"builder retains exact order");
            cJSON_Delete(decoded);cJSON_free(built);
            if(builder_sites==0) {
                builder_sites=sites;
                for(size_t at=1;at<=sites;++at) {
                    built=reinterpret_cast<char*>(1);built_size=99;attempts=0;fail_at=at;
                    error=BuildReceiptRequest(q,meta,&built,&built_size);fail_at=0;
                    Check(error==ESP_ERR_NO_MEM&&built==nullptr&&built_size==0,"each builder allocation fails without output");
                    Check(live==baseline,"builder failure leaks no unattached item");
                }
            }
        } else Check(built==nullptr&&built_size==0,"invalid request exposes no stale output");
        Check(live==baseline,"builder lifetime is balanced");
    }
    cJSON_Delete(root);Check(live==0,"all fixture and codec allocations released");
    std::printf("Outbox receipt codecs: %zu checks, %zu failures; %zu builder and %zu parser allocation sites (production codecs; SDK cJSON; NOT HIL)\n",checks,failures,builder_sites,parser_sites);
    return failures?1:0;
}
