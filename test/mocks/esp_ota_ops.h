#pragma once
#include "esp_partition.h"
const esp_partition_t* esp_ota_get_next_update_partition(const esp_partition_t* from);   // defined by the test
enum esp_ota_img_states_t { ESP_OTA_IMG_NEW = 0, ESP_OTA_IMG_PENDING_VERIFY = 1, ESP_OTA_IMG_VALID = 2, ESP_OTA_IMG_INVALID = 3,
  ESP_OTA_IMG_ABORTED = 4 };
const esp_partition_t* esp_ota_get_running_partition();
const esp_partition_t* esp_ota_get_boot_partition();
esp_err_t esp_ota_set_boot_partition(const esp_partition_t* p);
esp_err_t esp_ota_get_state_partition(const esp_partition_t* p, esp_ota_img_states_t* state);
