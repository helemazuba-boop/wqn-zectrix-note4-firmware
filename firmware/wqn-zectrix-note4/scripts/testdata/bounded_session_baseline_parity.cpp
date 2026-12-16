// Expected wire bytes, legacy errors and serialization come from frozen d56e782
// production code. Only these oracle names are redirected. The actual recovery
// source reader and bounded decoder remain the current production functions.
#define EncodeWordForTest EncodeBaselineWordForTest
#define EncodeNoteForTest EncodeBaselineNoteForTest
#define DecodeRetainedWordSessionBytes DecodeBaselineWordSessionBytes
#define DecodeRetainedNoteSessionBytes DecodeBaselineNoteSessionBytes
#include "recovery_session_source.cpp"
