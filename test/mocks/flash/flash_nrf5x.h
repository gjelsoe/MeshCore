#pragma once
// The Adafruit nRF52 flash driver on plain memory (the test maps the address range): like the driver, a write
// keeps the rest of the page. `flash_nrf5x_pages()` counts the pages written.
#include <stdint.h>
#include <string.h>

inline uint32_t& flash_nrf5x_pages() { static uint32_t n = 0; return n; }
inline int flash_nrf5x_write(uint32_t dst, const void* src, uint32_t len) {
  if (len) flash_nrf5x_pages() += (dst + len - 1) / 4096 - dst / 4096 + 1;
  memcpy((void*)(uintptr_t)dst, src, len); return (int)len;
}
inline void flash_nrf5x_flush() {}
