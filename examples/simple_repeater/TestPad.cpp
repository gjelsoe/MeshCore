// Test build padding: build with `-D TEST_PAD_KB=40` (1..64) to add that many KB of build-unique,
// incompressible bytes to the firmware. The bytes are seeded from __DATE__ __TIME__, so every build differs:
// a delta to a padded build carries about TEST_PAD_KB extra blocks over the air — long enough to watch a
// transfer (e.g. the fastlane switch). For testing only; never in a release build.
// C++11 only (the ESP32/nRF52 cores may build with -std=gnu++11): no loops in constexpr code.
#ifdef TEST_PAD_KB

#include <stdint.h>

#if TEST_PAD_KB < 1 || TEST_PAD_KB > 64
#error "TEST_PAD_KB must be 1..64"
#endif

namespace {

constexpr uint32_t tp_fnv(const char* s, uint32_t h) {
  return *s ? tp_fnv(s + 1, (h ^ (uint8_t)*s) * 16777619u) : h;
}
constexpr uint32_t TP_SEED = tp_fnv(__DATE__ " " __TIME__, 2166136261u);

constexpr uint32_t tp_mix3(uint32_t x) { return x ^ (x >> 16); }
constexpr uint32_t tp_mix2(uint32_t x) { return tp_mix3((x ^ (x >> 13)) * 0xc2b2ae35u); }
constexpr uint32_t tp_mix1(uint32_t x) { return tp_mix2((x ^ (x >> 16)) * 0x85ebca6bu); }
constexpr uint8_t  tp_byte(uint32_t i) { return (uint8_t)(tp_mix1(TP_SEED ^ (i * 0x9e3779b9u)) >> 11); }

#define TP1(i)    tp_byte(i),
#define TP4(i)    TP1(i) TP1((i)+1) TP1((i)+2) TP1((i)+3)
#define TP16(i)   TP4(i) TP4((i)+4) TP4((i)+8) TP4((i)+12)
#define TP64(i)   TP16(i) TP16((i)+16) TP16((i)+32) TP16((i)+48)
#define TP256(i)  TP64(i) TP64((i)+64) TP64((i)+128) TP64((i)+192)
#define TP1024(i) TP256(i) TP256((i)+256) TP256((i)+512) TP256((i)+768)

template <uint32_t K> struct TpRow {            // one KB, bytes K*1024 .. K*1024+1023
  uint8_t b[1024];
  constexpr TpRow() : b{ TP1024(K * 1024u) } {}
};
template <uint32_t K> struct TpRows {           // rows 0..K-1
  TpRows<K - 1> rest; TpRow<K - 1> row;
  constexpr TpRows() : rest(), row() {}
};
template <> struct TpRows<0> { constexpr TpRows() {} };

} // namespace

extern const TpRows<TEST_PAD_KB> test_pad_data;
__attribute__((used)) constexpr TpRows<TEST_PAD_KB> test_pad_data{};

// Called from setup() so the linker keeps the pad (unreferenced sections are garbage-collected).
uint8_t test_pad_peek(uint32_t i) {
  return ((const uint8_t*)&test_pad_data)[i % (TEST_PAD_KB * 1024u)];
}

#endif
