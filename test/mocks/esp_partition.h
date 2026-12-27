#pragma once
// A RAM "partition" that behaves like NOR flash: writes only clear bits, erase works on whole 4 KB sectors.
#include <stddef.h>
#include <stdint.h>
#include <string.h>

typedef int esp_err_t;
enum { ESP_OK = 0, ESP_FAIL = -1 };
struct esp_partition_t { uint32_t address, size; char label[17]; uint8_t* mem; };

enum esp_partition_type_t { ESP_PARTITION_TYPE_APP = 0 };
enum esp_partition_subtype_t { ESP_PARTITION_SUBTYPE_ANY = 0xff };
const esp_partition_t* esp_partition_find_first(esp_partition_type_t, esp_partition_subtype_t, const char* label);   // defined by the test

inline esp_err_t esp_partition_read(const esp_partition_t* p, size_t off, void* buf, size_t n) {
  if (off + n > p->size) return ESP_FAIL;
  memcpy(buf, p->mem + off, n); return ESP_OK;
}
inline esp_err_t esp_partition_write(const esp_partition_t* p, size_t off, const void* buf, size_t n) {
  if (off + n > p->size) return ESP_FAIL;
  for (size_t i = 0; i < n; i++) p->mem[off + i] &= ((const uint8_t*)buf)[i];
  return ESP_OK;
}
inline esp_err_t esp_partition_erase_range(const esp_partition_t* p, size_t off, size_t n) {
  if (off + n > p->size || off % 4096 || n % 4096) return ESP_FAIL;
  memset(p->mem + off, 0xFF, n); return ESP_OK;
}
