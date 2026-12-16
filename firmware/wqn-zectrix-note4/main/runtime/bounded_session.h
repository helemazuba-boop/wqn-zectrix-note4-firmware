#pragma once
#include "runtime/bounded_word_session.h"
#include "runtime/bounded_note_session.h"
// Fixed owning models for recovery verification. Decode success is not
// installation authority; never put these large objects on a task stack.
