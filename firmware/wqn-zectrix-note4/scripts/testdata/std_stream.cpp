#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <fstream>
#include <iterator>
#include "sse_chunk.h"
#include "ai_history.h"
#include "wqn_api.h"
#include "agent_round_policy.h"
#include "voice_diagnostics.h"
#include "esp_log.h"

void HostLog(const char*,const char*,...) {}
int checks=0,failures=0;
#define CHECK(c) do { ++checks;if(!(c)){++failures;std::fprintf(stderr,"FAIL std-stream: %d: %s\n",__LINE__,#c);} } while(0)
int64_t now_ms=1000;
int64_t esp_timer_get_time() {return now_ms*1000;}
namespace wqn {
@@MODEL@@
}
namespace {
constexpr const char* kTag="std-stream-host";
constexpr size_t kMaxStreamingAnswerBytes=wqn::kMaxAgentTextBytes;
StaticSemaphore_t lock_storage;
auto g_lock=xSemaphoreCreateMutexStatic(&lock_storage);
wqn::AiSessionState g_state;
std::string g_current_turn_req_id="fixture",g_conversation_id,g_pending_tool_label;
uint32_t g_current_turn_gen=0;
bool g_reply_pending=false,g_streaming_force_full_render=false,g_streaming_active=true,g_changed=false;
int64_t g_tool_clear_at_ms=0;
@@TURN@@
@@CONSUMER@@
using Kind=wqn::WqnAiSseEvent::Kind;
uint64_t event_id=0;
void emit(Kind kind,const std::string& delta={},const std::string& text={}) {
    now_ms+=60;wqn::WqnAiSseEvent event;event.kind=kind;event.delta=delta;event.text=text;
    event.event_id=++event_id;event.tool_name="fixture-tool";event.tool_display="done";event.tool_ok=true;
    OnSseEvent(event);
}
void begin() {
    wqn::GetAiHistory(wqn::AiHistoryChannel::kStdPro).Clear();g_state={};ResetTurnAssemblyLocked();
    wqn::GetAiHistory(wqn::AiHistoryChannel::kStdPro).AppendUser("confirmed question",now_ms);
    g_turn.user_committed=true;g_state.status=wqn::AiSessionStatus::kStreaming;
}
std::vector<std::string> text_of(wqn::ChatMessageKind kind) {
    std::vector<std::string> result;
    for(const auto& message:wqn::GetAiHistorySnapshot(wqn::AiHistoryChannel::kStdPro)->messages)
        if(message.kind==kind)result.push_back(message.text);
    return result;
}
}
int main(int argc, char** argv) {
    using M=wqn::ChatMessageKind;
    begin();emit(Kind::kThinkingStart);emit(Kind::kThinkingDelta,"first");
    CHECK(text_of(M::kThinking)==std::vector<std::string>{"first"});
    emit(Kind::kThinkingDelta," + second");
    CHECK(text_of(M::kThinking)==std::vector<std::string>{"first + second"}); // visible before done
    CHECK(g_state.last_render_ms==now_ms);
    emit(Kind::kThinkingDone,{},"authoritative first");
    emit(Kind::kTextStart);emit(Kind::kTextDelta,"preface");emit(Kind::kTextEnd,{},"preface");
    emit(Kind::kToolStart);emit(Kind::kToolResult);
    emit(Kind::kThinkingStart);emit(Kind::kThinkingDelta,"new round");
    CHECK(text_of(M::kThinking)==(std::vector<std::string>{"authoritative first","new round"}));
    emit(Kind::kThinkingDelta," live");
    CHECK(text_of(M::kThinking).back()=="new round live");
    emit(Kind::kThinkingDone,{},"new round done");
    emit(Kind::kTextStart);emit(Kind::kTextDelta,"final answer");
    CHECK(text_of(M::kAssistant)==(std::vector<std::string>{"preface","final answer"}));
    emit(Kind::kTextEnd,{},"final answer");
    g_state.scroll_offset_lines=-7;g_state.user_moved=true;
    emit(Kind::kFinal,{},"prefacefinal answer");
    CHECK(text_of(M::kAssistant)==(std::vector<std::string>{"preface","final answer"}));
    CHECK(g_state.scroll_offset_lines==-7&&g_state.status==wqn::AiSessionStatus::kReplyReady);
    CHECK(text_of(M::kThinking)==(std::vector<std::string>{"authoritative first","new round done"}));
    auto snapshot=wqn::GetAiHistorySnapshot(wqn::AiHistoryChannel::kStdPro);
    const std::vector<M> order={M::kUser,M::kThinking,M::kAssistant,M::kToolResult,M::kThinking,M::kAssistant};
    CHECK(snapshot->messages.size()==order.size());
    for(size_t i=0;i<order.size();++i)CHECK(snapshot->messages[i].kind==order[i]);

    // A tool-only final must not replay aggregate pre-tool narration.
    begin();emit(Kind::kTextStart);emit(Kind::kTextDelta,"already said");emit(Kind::kTextEnd,{},"already said");
    emit(Kind::kToolStart);emit(Kind::kToolResult);emit(Kind::kFinal,{},"already said");
    CHECK(text_of(M::kAssistant)==std::vector<std::string>{"already said"});
    // An authoritative-only completion remains supported.
    begin();emit(Kind::kFinal,{},"whole answer");
    CHECK(text_of(M::kAssistant)==std::vector<std::string>{"whole answer"});
    begin();emit(Kind::kTextStart);emit(Kind::kTextDelta,"before");emit(Kind::kTextEnd,{},"before");
    emit(Kind::kToolStart);emit(Kind::kToolResult);emit(Kind::kTextStart);
    emit(Kind::kTextEnd,{},"authoritative after");emit(Kind::kFinal,{},"beforeauthoritative after");
    CHECK(text_of(M::kAssistant)==(std::vector<std::string>{"before","authoritative after"}));
    // Chunk cadence coalesces history writes, but a terminal flush preserves it.
    begin();emit(Kind::kThinkingStart);emit(Kind::kThinkingDelta,"a");
    now_ms-=59;emit(Kind::kThinkingDelta,"b");CHECK(text_of(M::kThinking).back()=="a");
    emit(Kind::kFinal);CHECK(text_of(M::kThinking).back()=="ab");
    begin();emit(Kind::kThinkingStart);emit(Kind::kThinkingDelta,std::string(3000,'x'));
    CHECK(text_of(M::kThinking).back().size()==wqn::kMaxThinkingBytes);
    emit(Kind::kThinkingDone,{},std::string(3000,'y'));
    CHECK(text_of(M::kThinking).back().size()==wqn::kMaxThinkingBytes);
    begin();emit(Kind::kThinkingStart);std::string chinese;
    for(int i=0;i<800;++i)chinese+="中";
    emit(Kind::kThinkingDelta,chinese);
    CHECK(text_of(M::kThinking).back().size()==2046);
    CHECK(text_of(M::kThinking).back().substr(2043)=="中");
    begin();emit(Kind::kTextStart);emit(Kind::kTextDelta,"partial");
    now_ms-=59;emit(Kind::kTextDelta," tail");emit(Kind::kError,{},"failed");
    CHECK(text_of(M::kAssistant).back()=="partial tail");
    // A bounded thinking preview must keep changing after the first 2 KiB.
    begin();emit(Kind::kReady);emit(Kind::kThinkingStart);
    emit(Kind::kThinkingDelta,std::string(3000,'a'));
    const auto first_preview=text_of(M::kThinking).back();
    emit(Kind::kThinkingDelta,"最新进展🚀");
    CHECK(text_of(M::kThinking).back()!=first_preview);
    CHECK(text_of(M::kThinking).back().substr(text_of(M::kThinking).back().size()-16)=="最新进展🚀");
    CHECK(g_state.toast_label=="思考中");
    emit(Kind::kThinkingDone);
    // More than one segment, with multibyte boundaries and an empty terminal snapshot.
    std::string answer(kMaxStreamingAnswerBytes-1,'x');
    for(int i=0;i<9000;++i) answer+="中🚀";
    begin();emit(Kind::kReady);emit(Kind::kTextStart);
    for(size_t i=0;i<answer.size();) {
        const size_t count=wqn::Utf8SafePrefixBytes(std::string_view(answer).substr(i),997);
        emit(Kind::kTextDelta,answer.substr(i,count));i+=count;
        CHECK(g_state.assistant_partial.size()<=1);
    }
    auto joined=[]() {std::string s;for(const auto& t:text_of(M::kAssistant))s+=t;return s;};
    CHECK(joined()==answer);
    for(const auto& t:text_of(M::kAssistant)) {
        CHECK(t.size()<=kMaxStreamingAnswerBytes);
        CHECK(t.empty()||(static_cast<unsigned char>(t[0])&0xc0)!=0x80);
    }
    CHECK(g_state.toast_label=="正在回复");
    emit(Kind::kTextEnd);g_state.scroll_offset_lines=-11;g_state.user_moved=true;
    emit(Kind::kFinal,{},answer);
    CHECK(joined()==answer);
    CHECK(g_state.status==wqn::AiSessionStatus::kReplyReady);
    CHECK(!g_state.toast_visible&&g_state.scroll_offset_lines==-11&&g_state.user_moved);
    // Long segments still precede the tool receipt; post-tool text is never replayed by final.
    begin();emit(Kind::kTextStart);emit(Kind::kTextDelta,answer);emit(Kind::kTextEnd);
    emit(Kind::kToolStart);emit(Kind::kToolResult);emit(Kind::kTextStart);
    emit(Kind::kTextDelta,"after tool");emit(Kind::kTextEnd);emit(Kind::kFinal);
    CHECK(joined()==answer+"after tool");
    snapshot=wqn::GetAiHistorySnapshot(wqn::AiHistoryChannel::kStdPro);
    CHECK(snapshot->messages.back().kind==M::kAssistant);
    CHECK(snapshot->messages[snapshot->messages.size()-2].kind==M::kToolResult);
    // A final-only answer just above the segment bound is preserved too.
    begin();emit(Kind::kFinal,{},std::string(13000,'f'));CHECK(joined()==std::string(13000,'f'));
    // Replay bytes emitted by the actual cloud writer through the actual device parser/consumer.
    if(argc==2) {
        std::ifstream input(argv[1],std::ios::binary);CHECK(input.good());
        const std::string wire((std::istreambuf_iterator<char>(input)),{});
        for(size_t fragment: {size_t(1),size_t(17),size_t(997)}) {
            begin();wqn::SseFrameBuffer parser;
            std::string thinking,received;int finals=0,tools=0;
            for(size_t offset=0;offset<wire.size();offset+=fragment) {
                CHECK(parser.feed(wire.data()+offset,std::min(fragment,wire.size()-offset)));
                std::string name,json;uint64_t id;
                while(parser.extract(&name,&id,&json)==wqn::SseFrameBuffer::FrameState::kComplete) {
                    wqn::WqnAiSseEvent event;CHECK(wqn::DecodeSseEvent(name,id,json,&event));
                    CHECK(!parser.overflowed());now_ms+=60;OnSseEvent(event);
                    if(event.kind==Kind::kThinkingDelta)thinking+=event.delta;
                    if(event.kind==Kind::kTextDelta)received+=event.delta;
                    if(event.kind==Kind::kFinal)++finals;
                    if(event.kind==Kind::kToolResult)++tools;
                }
            }
            CHECK(finals==1&&tools==1&&!parser.overflowed());
            CHECK(joined()==received&&received.size()>250000);
            CHECK(g_state.status==wqn::AiSessionStatus::kReplyReady);
            CHECK(text_of(M::kThinking).back()==thinking.substr(thinking.size()-text_of(M::kThinking).back().size()));
        }
    }
    std::printf("STD production SSE/history: %d checks, %d failures (production consumer/history/parser; host ports; NOT HIL)\n",checks,failures);
    return failures?1:0;
}
