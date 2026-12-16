#include "runtime/recovery_install_evidence.h"

#include <algorithm>
#include <new>

#include "device_protocol/receipt_values.h"
#include "esp_heap_caps.h"
#include "runtime/recovery_journal.h"

namespace wqn::runtime {
namespace {
constexpr uint8_t kFound = 2;
constexpr uint8_t kAppend = 0x80;

unsigned Nibble(char ch)
{
    if (ch>='0' && ch<='9') return ch-'0';
    return (ch|32)-'a'+10;
}
}

void RecoveryEvidenceRowsDeleter::operator()(RecoveryInstallEvidenceRow* rows) const
{
    heap_caps_free(rows);
}

esp_err_t RecoveryInstallEvidence::BeginSession(uint8_t slot,size_t source_records)
{
    if (slot!=sessions_ || slot>=counts_.size() || !source_records ||
        source_records>kRecoveryJournalMaxRecords) return ESP_ERR_INVALID_STATE;
    if (slot==0) {
        rows_.reset(static_cast<RecoveryInstallEvidenceRow*>(heap_caps_malloc(
            source_records*sizeof(RecoveryInstallEvidenceRow),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT)));
        if (!rows_) return ESP_ERR_NO_MEM;
        source_records_=source_records;
    } else if (source_records!=source_records_ || counts_[slot-1]==0) {
        return ESP_ERR_INVALID_STATE;
    }
    ++sessions_;
    return ESP_OK;
}

esp_err_t RecoveryInstallEvidence::Append(uint16_t index,uint8_t state,bool ack,std::string_view id)
{
    if (!sessions_ || !rows_ || index>=source_records_ || size_>=source_records_ || state>kFound ||
        ((state==kFound) ? !protocol::outbox::values::Uuid(id) : (!id.empty() || ack)))
        return ESP_ERR_INVALID_RESPONSE;
    RecoveryInstallEvidenceRow row{};
    row[0]=index&0xff;
    row[1]=index>>8;
    row[2]=state|(ack?kAppend:0);
    if (state==kFound) {
        size_t at=0;
        for (size_t i=0;i<id.size();++i) if (id[i]!='-') {
            row[3+at/2]|=static_cast<uint8_t>(Nibble(id[i]) << (at%2==0?4:0));
            ++at;
        }
    }
    new(rows_.get()+size_) RecoveryInstallEvidenceRow(row);
    ++size_;
    ++counts_[sessions_-1];
    return ESP_OK;
}

bool RecoveryInstallEvidence::Complete(uint8_t expected_sessions) const
{
    return sessions_==expected_sessions && sessions_!=0 && rows_ && counts_[sessions_-1]!=0;
}

bool DecodeRecoveryInstallDisposition(const RecoveryInstallEvidenceRow& row, RecoveryInstallDisposition* out)
{
    if (!out) return false;
    RecoveryInstallDisposition value;
    value.fact_index=row[0]|uint16_t(row[1])<<8;
    value.state=row[2]&~kAppend;
    value.append_ack=(row[2]&kAppend)!=0;
    if (value.state>kFound) return false;
    if (value.state!=kFound) {
        if (value.append_ack || std::any_of(row.begin()+3,row.end(),[](uint8_t byte){return byte!=0;})) return false;
    } else {
        constexpr char digits[]="0123456789abcdef";
        size_t at=0;
        for (size_t i=0;i<value.observation_id.size();++i) {
            if (i==8 || i==13 || i==18 || i==23) value.observation_id[i]='-';
            else {
                const uint8_t byte=row[3+at/2];
                value.observation_id[i]=digits[at%2==0?byte>>4:byte&15];
                ++at;
            }
        }
    }
    *out=value;
    return true;
}
}  // namespace wqn::runtime
