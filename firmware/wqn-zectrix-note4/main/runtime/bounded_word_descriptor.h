#pragma once
#include "runtime/bounded_word_session.h"

namespace wqn {
// Fixed native local descriptor. The session is a base subobject so the shared
// read-only source reader can apply the same bounded ownership/admission rules.
// Allocate in checked PSRAM, never on an owner task stack. No reference members.
struct BoundedWordDescriptor : BoundedWordSession {
    uint32_t total_count=0;
};
using BoundedWordDescriptorOwner=BoundedSessionOwner<BoundedWordDescriptor>;
static_assert(sizeof(BoundedWordDescriptor)<64U*1024U);
// Actual WDLS/version1 61-byte LE header + native session PAYLOAD (no WQSS
// header). Caller supplies discardable fixed scratch. Zero C++ allocations;
// canonical payload comparator and native descriptor semantics. Header and
// payload SID must agree exactly; unknown/future/reserved/noncanonical or
// complete unsupported semantics hold as INVALID_STATE. CRC/length failures
// remain distinct. No NVS generation filter, file fallback, repair or writes.
esp_err_t DecodeBoundedWordDescriptorBytes(const uint8_t*,size_t,BoundedWordDescriptor*);
esp_err_t ValidateBoundedWordDescriptor(const BoundedWordDescriptor&);
size_t RetainedWordDescriptorMaxBytes();
} // namespace wqn
