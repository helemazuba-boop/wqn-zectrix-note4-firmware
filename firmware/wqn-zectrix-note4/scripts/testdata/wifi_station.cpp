#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>
#define CONFIG_WQN_WIFI_STA_ENABLE 1
using esp_err_t=int;
constexpr int ESP_OK=0,ESP_ERR_INVALID_STATE=1,ESP_ERR_INVALID_ARG=2,ESP_ERR_WIFI_NOT_STARTED=3,ESP_ERR_WIFI_NOT_CONNECT=4,ESP_ERR_NO_MEM=5,ESP_FAIL=6;
constexpr int WIFI_MODE_STA=1,WIFI_MODE_APSTA=3,WIFI_IF_STA=0,WIFI_AUTH_OPEN=0,WIFI_AUTH_WPA2_PSK=2,WPA3_SAE_PWE_BOTH=3;
enum wifi_ps_type_t {WIFI_PS_MIN_MODEM,WIFI_PS_NONE};
struct wifi_config_t {struct {uint8_t ssid[32]={},password[64]={};struct {int authmode=0;} threshold;int sae_pwe_h2e=0;} sta;};
struct wifi_init_config_t {int nvs_enable=1;};
#define WIFI_INIT_CONFIG_DEFAULT() wifi_init_config_t{}
#define ESP_RETURN_ON_ERROR(expression,...) do {const auto error=(expression);if(error!=ESP_OK)return error;}while(0)
void Log(const char*,const char*,...) {}
#define ESP_LOGI(...) Log(__VA_ARGS__)
#define ESP_LOGW(...) Log(__VA_ARGS__)
const char* kTag="station-host";
std::atomic<bool> g_sleep_quiescing{false},g_initialized{false},g_reconfigure_disconnect_pending{false},g_wifi_associated{false},g_wifi_connected{false},g_power_save_enabled{true};
std::atomic<uint32_t> g_station_generation{0};
using esp_netif_t=int;
std::atomic<esp_netif_t*> g_station_netif{nullptr};
std::atomic<bool> g_driver_initialized{false},g_volatile_configuration{false},g_wifi_handler_registered{false},g_ip_handler_registered{false};
void* g_wifi_event_group=nullptr;
constexpr int kWifiConnectedBit=1;
wifi_config_t configured{};
int mode=WIFI_MODE_APSTA,initializations=0,netifs=0,disconnects=0,starts=0;
int init_result=ESP_ERR_INVALID_STATE,config_result=ESP_OK,start_result=ESP_OK,ip_result=ESP_OK;
int wifi_handlers=0,ip_handlers=0,nvs_enabled=1,storage_mode=-1;
constexpr int WIFI_EVENT=1,IP_EVENT=2,ESP_EVENT_ANY_ID=-1,IP_EVENT_STA_GOT_IP=1,WIFI_STORAGE_RAM=1;
void WifiEventHandler() {}
int esp_event_handler_instance_register(int event,int,void(*)(),void*,void*) {
    if(event==WIFI_EVENT){++wifi_handlers;return ESP_OK;}
    ++ip_handlers;return ip_result;
}
int esp_netif_init() {return ESP_OK;}
int esp_event_loop_create_default() {return ESP_OK;}
esp_netif_t* esp_netif_create_default_wifi_sta() {++netifs;return reinterpret_cast<esp_netif_t*>(1);}
esp_netif_t* esp_netif_get_handle_from_ifkey(const char*) {return netifs?reinterpret_cast<esp_netif_t*>(1):nullptr;}
int esp_wifi_init(wifi_init_config_t* value) {++initializations;nvs_enabled=value->nvs_enable;return init_result;}
@@HANDLERS@@
int esp_wifi_disconnect() {++disconnects;return ESP_ERR_WIFI_NOT_STARTED;}
void xEventGroupClearBits(void*,int) {}
void* xEventGroupCreate() {return reinterpret_cast<void*>(1);}
int esp_wifi_set_mode(int value) {mode=value;return ESP_OK;}
int esp_wifi_set_config(int,wifi_config_t* value) {configured=*value;return config_result;}
int esp_wifi_set_storage(int value) {storage_mode=value;return ESP_OK;}
int esp_wifi_set_ps(wifi_ps_type_t) {return ESP_OK;}
int esp_wifi_start() {++starts;return start_result;}
void NoteWifiRadioOn() {}
@@SIGNATURE@@
@@STATION@@
int checks=0,failures=0;
#define CHECK(value) do {++checks;if(!(value)){++failures;std::printf("FAIL station line %d: %s\n",__LINE__,#value);}}while(0)
void Reset() {
    g_initialized=false;g_driver_initialized=false;g_volatile_configuration=false;
    g_wifi_handler_registered=false;g_ip_handler_registered=false;g_station_netif=nullptr;
    g_sleep_quiescing=false;g_wifi_event_group=nullptr;netifs=initializations=disconnects=starts=0;
    wifi_handlers=ip_handlers=0;init_result=config_result=start_result=ip_result=ESP_OK;
    storage_mode=-1;nvs_enabled=1;
}
int main() {
    const std::string ssid(32,'s'),password(64,'a');
    CHECK(StartWifiWithCredentials(ssid.c_str(),password.c_str())==ESP_OK);
    CHECK(mode==WIFI_MODE_STA&&initializations==1&&netifs==1);
    CHECK(std::memcmp(configured.sta.ssid,ssid.data(),32)==0&&std::memcmp(configured.sta.password,password.data(),64)==0);
    mode=WIFI_MODE_APSTA;
    CHECK(StartWifiWithCredentials("Second","")==ESP_OK);
    CHECK(mode==WIFI_MODE_STA&&initializations==1&&netifs==1&&disconnects==1);
    CHECK(configured.sta.threshold.authmode==WIFI_AUTH_OPEN&&configured.sta.password[0]==0);
    CHECK(StartWifiWithCredentials(std::string(33,'s').c_str(),"")==ESP_ERR_INVALID_ARG);
    CHECK(StartWifiWithCredentials("Second",std::string(65,'a').c_str())==ESP_ERR_INVALID_ARG);
    CHECK(starts==2&&disconnects==1);
    g_sleep_quiescing=true;
    CHECK(StartWifiWithCredentials("Second","")==ESP_ERR_INVALID_STATE&&starts==2);
    Reset();config_result=ESP_FAIL;
    CHECK(StartWifiWithCredentials("Retry","password")==ESP_FAIL);
    config_result=ESP_OK;
    CHECK(StartWifiWithCredentials("Retry","password")==ESP_OK);
    CHECK(netifs==1&&initializations==1);
    CHECK(wifi_handlers==1&&ip_handlers==1);
    Reset();init_result=ESP_FAIL;
    CHECK(StartWifiWithCredentials("Retry","password")==ESP_FAIL);
    init_result=ESP_OK;
    CHECK(StartWifiWithCredentials("Retry","password")==ESP_OK);
    CHECK(netifs==1&&initializations==2);
    Reset();ip_result=ESP_FAIL;
    CHECK(StartWifiWithCredentials("Retry","password")==ESP_FAIL);
    ip_result=ESP_OK;
    CHECK(StartWifiWithCredentials("Retry","password")==ESP_OK);
    CHECK(netifs==1&&initializations==1);
    CHECK(wifi_handlers==1&&ip_handlers==2);
    Reset();start_result=ESP_FAIL;
    CHECK(StartWifiWithCredentials("Retry","password")==ESP_FAIL);
    start_result=ESP_OK;
    CHECK(StartWifiWithCredentials("Retry","password")==ESP_OK);
    CHECK(netifs==1&&initializations==1&&wifi_handlers==1&&ip_handlers==1);
    Reset();netifs=1;init_result=ESP_ERR_INVALID_STATE;
    CHECK(StartWifiWithCredentials("Provisioned","password")==ESP_OK);
    CHECK(netifs==1&&initializations==1);
#if WQN_TEST_MEMORY_ONLY
    Reset();
    CHECK(StartWifiWithCredentials("Recovery","password",true)==ESP_OK);
    CHECK(nvs_enabled==0&&storage_mode==WIFI_STORAGE_RAM);
    CHECK(StartWifiWithCredentials("Recovery","password",true)==ESP_OK);
    CHECK(netifs==1&&initializations==1);
    CHECK(StartWifiWithCredentials("Normal","password",false)==ESP_ERR_INVALID_STATE);
    Reset();config_result=ESP_FAIL;
    CHECK(StartWifiWithCredentials("Recovery","password",true)==ESP_FAIL);
    CHECK(!g_initialized&&g_driver_initialized&&nvs_enabled==0);
    CHECK(StartWifiWithCredentials("Normal","password",false)==ESP_ERR_INVALID_STATE);
    config_result=ESP_OK;
    CHECK(StartWifiWithCredentials("Recovery","password",true)==ESP_OK);
    CHECK(netifs==1&&initializations==1&&storage_mode==WIFI_STORAGE_RAM);
    Reset();init_result=ESP_ERR_INVALID_STATE;
    CHECK(StartWifiWithCredentials("ForeignDriver","password",true)==ESP_ERR_INVALID_STATE);
    CHECK(starts==0&&storage_mode==-1);
#endif
    std::printf("WiFi station handoff: %d checks %d failures (production path; driver ports only)\n",checks,failures);
    return failures?1:0;
}
