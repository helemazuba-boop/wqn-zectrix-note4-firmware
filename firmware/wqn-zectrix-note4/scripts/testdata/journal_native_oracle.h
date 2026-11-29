#pragma once
#include <array>
#include <vector>
#include "word_study_store.h"
#include "note_store.h"
struct JournalOracle {
    std::array<std::vector<std::array<uint8_t,206>>,3> groups;
    std::vector<uint16_t> reasons;
    size_t records=0,acks=0,suspends=0,orphan_acks=0,orphan_suspends=0;
    bool partial=false,changed=false,covered=false;
};
std::vector<uint8_t> NativeWordRecord(const wqn::DurableWordObservation&,unsigned kind,unsigned reason=0);
std::vector<uint8_t> NativeNoteRecord(const wqn::DurableNoteObservation&,unsigned kind,unsigned reason=0);
esp_err_t NativeWordJournal(const char*,wqn::PersistedWordSession*,JournalOracle*);
esp_err_t NativeNoteJournal(const char*,wqn::PersistedNoteSession*,JournalOracle*);
