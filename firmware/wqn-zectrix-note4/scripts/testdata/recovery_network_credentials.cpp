// Actual production loader and boot-mode publication; actual SDK NVS/CRC.
// The single-threaded SDK dispatch/flash bridge is shared with the core suite.
// Storage owner identity is the only recovery admission port. NOT device HIL.
@@BRIDGE@@
#include "runtime/storage_evidence.h"
#include "runtime/storage_schema.h"
bool on_storage_owner = true;
namespace wqn::services {
bool IsStorageServiceTask() { return on_storage_owner; }
}
namespace wqn {
@@HANDLE@@
@@CONSTANTS@@
[[maybe_unused]] constexpr const char* kTag = "recovery-network-test";
@@FUNCTIONS@@
}
int main(int argc, char** argv)
{
    if (argc != 5) return 2;
    std::ifstream file(argv[2], std::ios::binary);
    if (!file.read(reinterpret_cast<char*>(original.data()), original.size()) || file.peek() != EOF) return 2;
    const std::string kind = argv[1];
    const esp_err_t expected = static_cast<esp_err_t>(std::strtol(argv[3], nullptr, 10));
    const bool legacy = std::string(argv[4]) == "legacy";
    reset();
    check(!wqn::runtime::IsStorageEvidenceBootModeActive(), "normal boot has no recovery admission");
    if (kind != "normal") {
        const esp_err_t published = kind == "preservation"
            ? wqn::runtime::EnterStorageEvidenceBootPreservation()
            : wqn::runtime::EnterStorageEvidenceBootRecovery(ESP_FAIL, kind == "future-schema" ? 4 : 3);
        check(published == ESP_OK && wqn::runtime::IsStorageEvidenceBootModeActive(), "one-way recovery boot publication");
        check(wqn::runtime::EnterStorageEvidenceBootRecovery(ESP_FAIL, 3) == ESP_ERR_INVALID_STATE, "boot admission cannot be republished");
    }
    if (kind == "non-owner") on_storage_owner = false;
    if (kind == "read-error") read_fault = "access_token";
    if (kind == "lookup-error") lookup_fault = "wifi_creds";
    if (kind == "disappeared-blob") disappeared = "wifi_creds";
    wqn::StorageRecoveryNetworkCredentials output;
    std::fill_n(reinterpret_cast<uint8_t*>(&output), sizeof(output), 0xa5);
    const auto result = wqn::LoadStorageRecoveryNetworkCredentialsOnOwner(&output);
    check(result == expected, "typed credential result matches the explicit policy");
    if (expected == ESP_OK) {
        check(std::string(output.access_token) == std::string(64, 'a'), "bounded device credential unchanged");
        check(output.wifi.version == 1 && output.wifi.count == (legacy ? 1 : 2) &&
            output.wifi.preferred == (legacy ? 0 : 1), "supported WiFi identity and roles preserved in RAM");
        check(std::string(output.wifi.slots[0].ssid) == (legacy ? "Legacy" : "Primary"), "exact existing SSID selected");
        check(std::string(output.wifi.slots[0].password) == (kind == "legacy-open" ? "" : "synthetic"), "open or protected network retained");
    } else {
        const auto* first = reinterpret_cast<const uint8_t*>(&output);
        check(std::all_of(first, first + sizeof(output), [](uint8_t value) { return value == 0; }), "failure exposes no partial credential payload");
    }
    if (kind == "normal" || kind == "non-owner" || kind == "preservation" || kind == "future-schema")
        check(opens == 0, "inadmissible boot/owner performs no NVS open");
    check(handles.empty(), "all NVS handles closed on success and failure");
    check(readwrite_opens == 0 && sets == 0 && erases == 0 && commits == 0 &&
        partition->writes == 0 && partition->erases == 0, "no readwrite open, write, migration, erase or commit");
    check(partition->bytes == original, "all original NVS image bytes preserved");
    store.reset(); partition.reset(); handles.clear();
    std::printf("Recovery network credentials: %u checks, %u failures (SDK NVS, production loader/boot mode; NOT HIL)\n", checks, failures);
    return failures ? 1 : 0;
}
