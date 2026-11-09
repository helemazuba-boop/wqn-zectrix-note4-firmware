#pragma once

#include <cstdint>
#include "esp_err.h"
#include "esp_ota_ops.h"

namespace wqn::runtime {

enum class OtaBootKind { kUnresolved, kStandalone, kBlankSerial, kRecorded, kUnrecordedFallback };

struct OtaBootState {
    OtaBootKind kind = OtaBootKind::kUnresolved;
    const esp_partition_t* running = nullptr;
    const esp_partition_t* selected = nullptr;
    esp_ota_img_states_t state = ESP_OTA_IMG_UNDEFINED;
    int running_entry = -1;
    int selected_entry = -1;
    uint32_t running_sequence = 0;
};

// Boot-owner read only. An unresolved result is never evidence of a serial or
// factory image; retain partition-read errors rather than the SDK getter's
// ambiguous NOT_FOUND. No metadata is erased, repaired, or confirmed here.
esp_err_t ReadOtaBootState(OtaBootState* out);

}  // namespace wqn::runtime
