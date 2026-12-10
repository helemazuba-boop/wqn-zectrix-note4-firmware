#pragma once

#ifdef ESP_PLATFORM
#include "sdkconfig.h"
#endif

#include <string>
#include <string_view>

#include "esp_err.h"

namespace wqn::protocol::word_edition {

#if defined(CONFIG_WQN_WORD_LANGUAGE_JAPANESE) && CONFIG_WQN_WORD_LANGUAGE_JAPANESE
inline constexpr bool kJapanese = true;
#else
inline constexpr bool kJapanese = false;
#endif

inline constexpr const char* kLexiconType = kJapanese ? "japanese_word" : "english_word";

inline bool IsStudyLexicon(std::string_view type)
{
    return type == "english_word" || type == "japanese_word";
}

}  // namespace wqn::protocol::word_edition

namespace wqn::protocol::v3 {
struct Error;
}

namespace wqn::protocol::word_study_v1 {
struct ManifestData;

esp_err_t ParseDeviceManifestResponse(
    const std::string& body,
    const std::string& expected_request_id,
    ManifestData* data,
    v3::Error* error);
}
