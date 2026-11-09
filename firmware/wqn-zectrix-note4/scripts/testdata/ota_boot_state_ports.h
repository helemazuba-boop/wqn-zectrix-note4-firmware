#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include <limits.h>
@@SDK_TYPES@@
typedef int esp_err_t;
typedef int esp_partition_subtype_t;
typedef int esp_partition_mmap_handle_t;
typedef struct { int type,subtype; uint32_t address,size,erase_size; } esp_partition_t;
enum { ESP_OK=0,ESP_FAIL=-1,ESP_ERR_INVALID_ARG=258,ESP_ERR_INVALID_STATE=259,
       ESP_ERR_INVALID_SIZE=260,ESP_ERR_NOT_FOUND=261,ESP_ERR_NOT_SUPPORTED=262,
       ESP_PARTITION_TYPE_APP=0,ESP_PARTITION_TYPE_DATA=1,
       ESP_PARTITION_SUBTYPE_APP_FACTORY=0,ESP_PARTITION_SUBTYPE_APP_OTA_MIN=16,
       ESP_PARTITION_SUBTYPE_APP_OTA_MAX=32,ESP_PARTITION_SUBTYPE_APP_OTA_0=16,ESP_PARTITION_SUBTYPE_APP_TEST=32,
       ESP_PARTITION_SUBTYPE_DATA_OTA=0,
       ESP_PARTITION_MMAP_DATA=1,ESP_PARTITION_MMAP_BLOCKS_WRITE=2 };
#define MAX(a,b) ((a)>(b)?(a):(b))
#define MIN(a,b) ((a)<(b)?(a):(b))
#ifdef __cplusplus
extern "C" {
#endif
void HostLog(const char*,const char*,...);
extern const char* TAG;
#define ESP_LOGE(...) HostLog(__VA_ARGS__)
#define ESP_LOGI(...) HostLog(__VA_ARGS__)
#define ESP_LOGD(...) HostLog(__VA_ARGS__)
const char* esp_err_to_name(int);
const esp_partition_t* esp_ota_get_running_partition(void);
const esp_partition_t* esp_ota_get_boot_partition(void);
const esp_partition_t* esp_partition_find_first(int,esp_partition_subtype_t,const char*);
uint8_t esp_ota_get_app_partition_count(void);
esp_err_t esp_partition_read(const esp_partition_t*,size_t,void*,size_t);
esp_err_t esp_partition_mmap(const esp_partition_t*,size_t,size_t,int,const void**,esp_partition_mmap_handle_t*);
void esp_partition_munmap(esp_partition_mmap_handle_t);
esp_err_t esp_ota_mark_app_valid_cancel_rollback(void);
esp_err_t esp_ota_get_state_partition(const esp_partition_t*,esp_ota_img_states_t*);
uint32_t esp_rom_crc32_le(uint32_t,const uint8_t*,uint32_t);
uint32_t bootloader_common_ota_select_crc(const esp_ota_select_entry_t*);
bool bootloader_common_ota_select_invalid(const esp_ota_select_entry_t*);
bool bootloader_common_ota_select_valid(const esp_ota_select_entry_t*);
int bootloader_common_get_active_otadata(esp_ota_select_entry_t*);
int bootloader_common_select_otadata(const esp_ota_select_entry_t*,bool*,bool);
#ifdef __cplusplus
}
#endif
