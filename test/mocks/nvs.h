#pragma once
// NVS blobs of one namespace in RAM. As on the device, a buffer that is too small gives an error, a larger one is fine.
#include <map>
#include <string>
#include <vector>
#include "esp_partition.h"
typedef int nvs_handle_t;
enum nvs_open_mode_t { NVS_READONLY, NVS_READWRITE };
inline std::map<std::string, std::vector<uint8_t>>& nvs_mock() { static std::map<std::string, std::vector<uint8_t>> m; return m; }
inline esp_err_t nvs_open(const char*, nvs_open_mode_t, nvs_handle_t* h) { *h = 1; return ESP_OK; }
inline esp_err_t nvs_get_blob(nvs_handle_t, const char* key, void* out, size_t* len) {
  auto it = nvs_mock().find(key);
  if (it == nvs_mock().end() || it->second.size() > *len) return ESP_FAIL;
  *len = it->second.size(); memcpy(out, it->second.data(), *len); return ESP_OK;
}
inline esp_err_t nvs_set_blob(nvs_handle_t, const char* key, const void* d, size_t len) {
  nvs_mock()[key].assign((const uint8_t*)d, (const uint8_t*)d + len); return ESP_OK;
}
inline esp_err_t nvs_erase_key(nvs_handle_t, const char* key) { return nvs_mock().erase(key) ? ESP_OK : ESP_FAIL; }
inline esp_err_t nvs_commit(nvs_handle_t) { return ESP_OK; }
inline void nvs_close(nvs_handle_t) {}
