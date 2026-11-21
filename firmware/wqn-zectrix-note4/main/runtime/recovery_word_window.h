#pragma once

#include <algorithm>
#include <charconv>
#include "device_protocol/word_study.h"

namespace wqn::runtime {

struct RecoveryWordWindow {
    size_t first = 0;
    size_t count = 0;
    size_t position = 0;
    bool relocated = false;
};

// Keep the original representation while it can store the full-segment
// continuation. Otherwise start a native initial-sized page at the next word.
// An exhausted segment keeps a bounded terminal page with a one-past cursor.
inline bool ResolveRecoveryWordWindow(size_t first,size_t count,size_t segment,
    size_t next,RecoveryWordWindow* window)
{
    using namespace protocol::word_study_v1;
    if (segment==0 || segment>kMaxSessionItems || first>=segment || count==0 ||
        count>kCandidateWindowSize || count>segment-first || next>segment) return false;
    if (first<=next && next<=first+count) {
        *window={first,count,next-first,false};
        return true;
    }
    const size_t start=next==segment ? segment-std::min(segment,kInitialCandidatePageSize) : next;
    *window={start,std::min(segment-start,kInitialCandidatePageSize),next-start,true};
    return true;
}

// Works with both production fixed storage and the extracted native host
// snapshot. Output is separate scratch. All items come from the bound segment.
template<class Session>
bool StoreRecoveryWordWindow(const Session& full,const RecoveryWordWindow& window,Session* output)
{
    const size_t size=full.remote.items.size();
    if (!output || output==&full || window.first>=size || window.count==0 ||
        window.count>size-window.first || window.position>window.count) return false;
    const size_t end=window.first+window.count;
    char cursor[4];
    const auto decimal=std::to_chars(cursor,cursor+sizeof(cursor),end);
    if (decimal.ec!=std::errc{}) return false;
    *output=full;
    output->position=window.position;
    auto& remote=output->remote;
    remote.items.clear();
    for (size_t i=window.first;i<end;++i) remote.items.push_back(full.remote.items[i]);
    remote.cursor.assign(cursor,size_t(decimal.ptr-cursor));
    remote.has_more=end<full.remote.items.size();
    return true;
}

} // namespace wqn::runtime
