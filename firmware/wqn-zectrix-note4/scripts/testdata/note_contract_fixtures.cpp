#include <algorithm>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <vector>
#include "cJSON.h"
#include "device_protocol/note_study.h"

namespace note = wqn::protocol::note_study_v1;
namespace v3 = wqn::protocol::v3;
using Json = std::unique_ptr<cJSON, decltype(&cJSON_Delete)>;
size_t checks=0, failures=0;
void Check(bool pass,const char* message) {
    ++checks;
    if(!pass) { ++failures; std::fprintf(stderr,"FAIL note-fixture: %s\n",message); }
}
cJSON* Get(cJSON* value,const char* key) { return cJSON_GetObjectItemCaseSensitive(value,key); }
std::string Text(cJSON* value,const char* key) {
    cJSON* item=Get(value,key);return cJSON_IsString(item)?item->valuestring:"";
}
uint64_t Number(cJSON* value,const char* key) { cJSON* item=Get(value,key);return cJSON_IsNumber(item)?static_cast<uint64_t>(item->valuedouble):0; }
bool Flag(cJSON* value,const char* key) { return cJSON_IsTrue(Get(value,key)); }
std::string Read(const std::string& path) {
    std::ifstream input(path); Check(input.good(),"fixture file opens");
    return {std::istreambuf_iterator<char>(input),std::istreambuf_iterator<char>()};
}
v3::RequestMetadata Metadata(cJSON* value) {
    v3::RequestMetadata m;m.request_id=Text(value,"request_id");m.boot_id=Text(value,"boot_id");m.firmware_version=Text(value,"firmware_version");
    return m;
}
note::ObservationAction Action(const std::string& value) {
    if(value=="opened") return note::ObservationAction::kOpened;
    if(value=="skipped") return note::ObservationAction::kSkipped;
    if(value=="session_paused") return note::ObservationAction::kSessionPaused;
    return note::ObservationAction::kReadCompleted;
}
void Items(const std::vector<note::SessionItem>& items,cJSON* raw) {
    Check(items.size()==static_cast<size_t>(cJSON_GetArraySize(raw)),"session/candidate item count retained");
    for(size_t i=0;i<std::min(items.size(),static_cast<size_t>(cJSON_GetArraySize(raw)));++i) {
        auto* p=cJSON_GetArrayItem(raw,static_cast<int>(i));const auto& item=items[i];
        Check(item.item_id==Text(p,"item_id")&&item.notebook_id==Text(p,"notebook_id"),"item identities retained");
        Check(item.ordinal==Number(p,"ordinal")&&item.last_opened_at==Text(p,"last_opened_at"),"item ordinal/read timestamp retained");
    }
}
void Snapshot(const std::vector<note::PackSnapshot>& snapshot,cJSON* raw) {
    Check(snapshot.size()==static_cast<size_t>(cJSON_GetArraySize(raw)),"snapshot count retained");
    for(size_t i=0;i<std::min(snapshot.size(),static_cast<size_t>(cJSON_GetArraySize(raw)));++i) {
        auto* p=cJSON_GetArrayItem(raw,static_cast<int>(i));const auto& pin=snapshot[i];
        Check(pin.notebook_id==Text(p,"notebook_id")&&pin.sha256==Text(p,"sha256"),"snapshot identity and digest retained");
        Check(pin.content_revision==Number(p,"content_revision")&&pin.pack_revision==Number(p,"pack_revision"),"snapshot revisions retained");
    }
}
void Build(const std::string& name,cJSON* raw,const std::string& output,bool invalid=false) {
    std::string body="unchanged";esp_err_t result=ESP_FAIL;
    if(name=="session-request") {
        note::CreateSessionRequest request;request.metadata=Metadata(raw);request.seed=Text(raw,"seed");
        request.mode=Text(raw,"mode")=="recent"?note::Mode::kRecent:note::Mode::kSequential;
        request.optional_count=static_cast<int>(Number(raw,"optional_count"));auto* scope=Get(raw,"scope");request.scope.include_archived=Flag(scope,"include_archived");
        cJSON* item=nullptr;cJSON_ArrayForEach(item,Get(scope,"notebook_ids")) if(cJSON_IsString(item)) request.scope.notebook_ids.emplace_back(item->valuestring);
        result=note::BuildCreateSessionRequest(request,&body);
    } else if(name=="candidate-page-request") {
        note::CandidatePageRequest request;request.metadata=Metadata(raw);request.cursor=Text(raw,"cursor");request.limit=static_cast<int>(Number(raw,"limit"));
        result=note::BuildCandidatePageRequest(request,&body);
    } else if(name=="manifest-request") {
        result=note::BuildManifestRequest(Metadata(raw),std::stoull(Text(raw,"cursor")),static_cast<int>(Number(raw,"limit")),&body);
    } else {
        note::ObservationRequest request;request.metadata=Metadata(raw);request.session_id=Text(raw,"session_id");request.item_id=Text(raw,"item_id");
        request.sequence=Number(raw,"sequence");request.action=Action(Text(raw,"action"));request.occurred_at=Text(raw,"occurred_at");
        request.mode=Text(raw,"mode")=="recent"?note::Mode::kRecent:note::Mode::kSequential;
        result=note::BuildObservationRequest(request,&body);
    }
    if(invalid) {
        Check(result==ESP_ERR_INVALID_ARG,"unsafe sequence rejected by actual builder");Check(body=="unchanged","unsafe sequence cannot publish request bytes");return;
    }
    Check(result==ESP_OK,"canonical request builds");
    if(result==ESP_OK) {std::ofstream out(output+"/"+name+".json");out<<body;out.close();Check(out.good(),"built request captured");}
}
void Parse(const std::string& name,const std::string& wire,cJSON* root) {
    auto* p=Get(root,"data");const auto req=Text(root,"request_id");v3::Error error;
    if(name=="session-response") {
        note::SessionData data;Check(note::ParseSessionResponse(wire,req,&data,&error)==ESP_OK,"session response accepted");
        Check(data.session_id==Text(p,"session_id")&&data.seed==Text(p,"seed"),"session identity/seed retained");
        Check(std::string(note::ModeName(data.mode))==Text(p,"mode")&&data.purpose==note::Purpose::kBrowse,"session semantics retained");
        Check(data.candidate_policy_version==Text(p,"candidate_policy_version")&&data.progress_revision==Number(p,"progress_revision"),"session policy/progress retained");
        Check(data.optional_count==static_cast<int>(Number(p,"optional_count"))&&data.next_sequence==Number(p,"next_sequence"),"session count/sequence retained");
        Check(data.cursor==Text(p,"cursor")&&data.has_more==Flag(p,"has_more"),"session pagination retained");
        Items(data.items,Get(p,"items"));Snapshot(data.snapshot,Get(p,"snapshot"));
        Check(note::ParseSessionResponse(wire,"wrong_request_01",&data,&error)!=ESP_OK,"session request correlation enforced");
    } else if(name=="candidate-page-response") {
        note::CandidatePageData data;Check(note::ParseCandidatePageResponse(wire,req,&data,&error)==ESP_OK,"candidate page accepted");
        Check(data.session_id==Text(p,"session_id")&&data.seed==Text(p,"seed"),"candidate identity/seed retained");
        Check(data.candidate_policy_version==Text(p,"candidate_policy_version")&&data.progress_revision==Number(p,"progress_revision"),"candidate policy/progress retained");
        Check(data.cursor==Text(p,"cursor")&&data.next_cursor==Text(p,"next_cursor")&&data.has_more==Flag(p,"has_more"),"candidate pagination retained");
        Items(data.items,Get(p,"items"));Snapshot(data.snapshot,Get(p,"snapshot"));
        Check(note::ParseCandidatePageResponse(wire,"wrong_request_01",&data,&error)!=ESP_OK,"candidate request correlation enforced");
    } else if(name=="manifest-response") {
        note::ManifestData data;Check(note::ParseManifestResponse(wire,req,&data,&error)==ESP_OK,"manifest response accepted");
        Check(data.cursor==std::stoull(Text(p,"cursor"))&&data.has_more==Flag(p,"has_more"),"manifest pagination retained");
        auto* rows=Get(p,"notebooks");Check(data.notebooks.size()==static_cast<size_t>(cJSON_GetArraySize(rows)),"manifest notebook count retained");
        for(size_t i=0;i<std::min(data.notebooks.size(),static_cast<size_t>(cJSON_GetArraySize(rows)));++i) {
            const auto& row=data.notebooks[i];auto* raw=cJSON_GetArrayItem(rows,static_cast<int>(i));auto* pack=Get(raw,"pack");
            Check(row.notebook_id==Text(raw,"notebook_id")&&row.title==Text(raw,"title")&&row.deleted==Flag(raw,"deleted"),"manifest notebook metadata retained");
            Check(row.change_sequence==Number(raw,"change_sequence")&&row.content_revision==Number(raw,"content_revision"),"manifest revisions retained");
            Check(row.has_pack&&!cJSON_IsNull(pack)&&row.pack.pack_id==Text(pack,"pack_id"),"manifest pack identity retained");
            Check(row.pack.sha256==Text(pack,"sha256")&&row.pack.download_url==Text(pack,"download_url"),"manifest digest/download retained");
            Check(row.pack.entry_count==Number(pack,"entry_count")&&row.pack.byte_size==Number(pack,"byte_size")&&row.pack.schema_version==Number(pack,"schema_version")&&row.pack.pack_revision==Number(pack,"pack_revision"),"manifest pack counters retained");
        }
        Check(note::ParseManifestResponse(wire,"wrong_request_01",&data,&error)!=ESP_OK,"manifest request correlation enforced");
    } else {
        note::ObservationData data;Check(note::ParseObservationResponse(wire,req,&data,&error)==ESP_OK,"read-only observation projection accepted");
        Check(data.observation_id==Text(p,"observation_id")&&data.session_id==Text(p,"session_id")&&data.item_id==Text(p,"item_id"),"observation identities retained");
        Check(data.sequence==Number(p,"sequence")&&std::string(note::ObservationActionName(data.action))==Text(p,"action"),"observation sequence/action retained");
        Check(data.projection_applied==Flag(p,"projection_applied")&&data.replayed==Flag(p,"replayed"),"observation projection/replay flags retained");
        auto* progress=Get(p,"progress");Check(data.progress.present&&data.progress.completed_count==Number(progress,"completed_count"),"read projection count retained");
        Check(data.progress.last_opened_at==Text(progress,"last_opened_at")&&data.progress.last_completed_at==Text(progress,"last_completed_at"),"read projection dates retained");
        Check(note::ParseObservationResponse(wire,"wrong_request_01",&data,&error)!=ESP_OK,"observation request correlation enforced");
        if(name=="mastery-projection") std::puts("Compatibility observed: schema-invalid mastery status ignored; native read-only projection retained");
    }
}
int main(int argc,char** argv) {
    if(argc!=3) return 2;
    const std::string fixtures=argv[1], output=argv[2];
    for(const char* name:{"session-request","candidate-page-request","manifest-request","observation-request"}) {
        auto raw=Read(fixtures+"/valid/"+name+".json");Json value(cJSON_Parse(raw.c_str()),cJSON_Delete);Check(value!=nullptr,"request fixture JSON parses");if(value) Build(name,value.get(),output);
    }
    for(const char* name:{"session-response","candidate-page-response","manifest-response","observation-response"}) {
        auto raw=Read(fixtures+"/valid/"+name+".json");Json value(cJSON_Parse(raw.c_str()),cJSON_Delete);Check(value!=nullptr,"response fixture JSON parses");if(value) Parse(name,raw,value.get());
    }
    for(const char* name:{"unsafe-sequence","mastery-projection"}) {
        auto raw=Read(fixtures+"/invalid/"+name+".json");Json value(cJSON_Parse(raw.c_str()),cJSON_Delete);Check(value!=nullptr,"invalid fixture JSON parses");
        if(value) {if(std::string(name)=="unsafe-sequence") Build(name,value.get(),output,true);else Parse(name,raw,value.get());}
    }
    std::printf("Note native fixtures: %zu checks, %zu failures (production codecs, SDK cJSON; NOT HIL)\n",checks,failures);
    return failures?1:0;
}
