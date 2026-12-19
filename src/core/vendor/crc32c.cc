#include "crc32c.h"

#include <mutex>

#if defined(__x86_64__)
#include <cpuid.h>
#include <nmmintrin.h>
#define UCACHE_CRC32C_HW 1
#define UCACHE_CRC32C_HW_X86 1
#elif defined(__aarch64__) && defined(__ARM_FEATURE_CRC32)
#include <arm_acle.h>
#define UCACHE_CRC32C_HW 1
#define UCACHE_CRC32C_HW_ARM 1
#endif

namespace ucache {
namespace {

// CRC-32C uses the standard convention: state is inverted on entry and exit,
// so incremental composition works with plain chaining.
uint32_t table[8][256];

void initTables() {
  const uint32_t poly = 0x82F63B78u; // reflected Castagnoli
  for (uint32_t i = 0; i < 256; ++i) {
    uint32_t c = i;
    for (int k = 0; k < 8; ++k)
      c = (c & 1) ? (poly ^ (c >> 1)) : (c >> 1);
    table[0][i] = c;
  }
  for (uint32_t i = 0; i < 256; ++i)
    for (int s = 1; s < 8; ++s)
      table[s][i] = table[0][table[s - 1][i] & 0xFF] ^ (table[s - 1][i] >> 8);
}

uint32_t swCrc(uint32_t crc, const uint8_t* p, size_t len) {
  crc = ~crc;
  while (len && (reinterpret_cast<uintptr_t>(p) & 7)) {
    crc = table[0][(crc ^ *p++) & 0xFF] ^ (crc >> 8);
    --len;
  }
  while (len >= 8) {
    uint64_t v;
    __builtin_memcpy(&v, p, 8);
    v ^= crc; // little-endian host assumed (x86_64/aarch64)
    crc = table[7][v & 0xFF] ^ table[6][(v >> 8) & 0xFF] ^ table[5][(v >> 16) & 0xFF] ^
          table[4][(v >> 24) & 0xFF] ^ table[3][(v >> 32) & 0xFF] ^
          table[2][(v >> 40) & 0xFF] ^ table[1][(v >> 48) & 0xFF] ^ table[0][(v >> 56) & 0xFF];
    p += 8;
    len -= 8;
  }
  while (len--)
    crc = table[0][(crc ^ *p++) & 0xFF] ^ (crc >> 8);
  return ~crc;
}

// Three CRCs in flight. The hardware instruction takes three cycles and can start one every cycle,
// so a single chain of it runs at a third of what the unit can do. The buffer is cut into blocks of
// three parts of kLong (then kShort) bytes, the three parts' CRCs computed side by side, each part
// after the first starting from 0, and joined: the CRC state is linear, so the state after A then B
// is (the state after A, moved over |B| zero bytes) XOR (the state after B from 0). Moving a state
// over n zero bytes is linear too: four table lookups, by tables made once for each block length.
constexpr size_t kLong = 8192;
constexpr size_t kShort = 256;
uint32_t shiftLong[4][256];
uint32_t shiftShort[4][256];

// The raw state (no inversion) after n zero bytes, one byte at a time: used only to make the
// tables.
uint32_t zerosRaw(uint32_t s, size_t n) {
  while (n--)
    s = table[0][s & 0xFF] ^ (s >> 8);
  return s;
}

void initShift(uint32_t t[4][256], size_t n) {
  uint32_t basis[32];
  for (int k = 0; k < 32; ++k)
    basis[k] = zerosRaw(1u << k, n);
  for (int j = 0; j < 4; ++j)
    for (uint32_t b = 0; b < 256; ++b) {
      uint32_t v = 0;
      for (int bit = 0; bit < 8; ++bit)
        if (b & (1u << bit))
          v ^= basis[8 * j + bit];
      t[j][b] = v;
    }
}

inline uint32_t shiftBy(const uint32_t t[4][256], uint32_t s) {
  return t[0][s & 0xFF] ^ t[1][(s >> 8) & 0xFF] ^ t[2][(s >> 16) & 0xFF] ^ t[3][s >> 24];
}

#ifdef UCACHE_CRC32C_HW
bool cpuHasHwCrc() {
#ifdef UCACHE_CRC32C_HW_X86
  unsigned eax, ebx, ecx, edx;
  if (!__get_cpuid(1, &eax, &ebx, &ecx, &edx))
    return false;
  return (ecx & bit_SSE4_2) != 0;
#else
  // AArch64 asks the question at build time instead. The instruction is only
  // compiled in when the target declares the CRC32 extension, which is the same
  // contract as every other baseline instruction in the binary — and it is
  // mandatory from ARMv8.1 onwards, so a target that lacks it is a deliberately
  // old one, where the macro is simply undefined and this whole path is gone.
  return true;
#endif
}

#ifdef UCACHE_CRC32C_HW_X86
__attribute__((target("sse4.2"))) inline uint64_t hwStep(uint64_t c, const uint8_t* p) {
  uint64_t v;
  __builtin_memcpy(&v, p, 8);
  return _mm_crc32_u64(c, v);
}

// Blocks of three parts of `part` bytes (a multiple of 8), while they fit; the state `c` raw.
__attribute__((target("sse4.2"))) uint64_t hwBlocks(uint64_t c, const uint8_t*& p, size_t& len,
                                                    size_t part, const uint32_t t[4][256]) {
  while (len >= 3 * part) {
    uint64_t c0 = c, c1 = 0, c2 = 0;
    const uint8_t* end = p + part;
    do {
      c0 = hwStep(c0, p);
      c1 = hwStep(c1, p + part);
      c2 = hwStep(c2, p + 2 * part);
      p += 8;
    } while (p < end);
    c = shiftBy(t, shiftBy(t, static_cast<uint32_t>(c0)) ^ static_cast<uint32_t>(c1)) ^
        static_cast<uint32_t>(c2);
    p += 2 * part;
    len -= 3 * part;
  }
  return c;
}

__attribute__((target("sse4.2"))) uint32_t hwCrc(uint32_t crc, const uint8_t* p, size_t len) {
  uint64_t c = ~crc;
  while (len && (reinterpret_cast<uintptr_t>(p) & 7)) {
    c = _mm_crc32_u8(static_cast<uint32_t>(c), *p++);
    --len;
  }
  c = hwBlocks(c, p, len, kLong, shiftLong);
  c = hwBlocks(c, p, len, kShort, shiftShort);
  while (len >= 8) {
    uint64_t v;
    __builtin_memcpy(&v, p, 8);
    c = _mm_crc32_u64(c, v);
    p += 8;
    len -= 8;
  }
  while (len--)
    c = _mm_crc32_u8(static_cast<uint32_t>(c), *p++);
  return ~static_cast<uint32_t>(c);
}
#else
// Same shape and the same inversion convention as the x86 path above. The
// alignment head is not required here — AArch64 loads need no alignment — but
// keeping the two loops identical means a divergence between them is a
// difference in the intrinsics, not in the surrounding arithmetic.
inline uint32_t hwStep(uint32_t c, const uint8_t* p) {
  uint64_t v;
  __builtin_memcpy(&v, p, 8);
  return __crc32cd(c, v);
}

uint32_t hwBlocks(uint32_t c, const uint8_t*& p, size_t& len, size_t part,
                  const uint32_t t[4][256]) {
  while (len >= 3 * part) {
    uint32_t c0 = c, c1 = 0, c2 = 0;
    const uint8_t* end = p + part;
    do {
      c0 = hwStep(c0, p);
      c1 = hwStep(c1, p + part);
      c2 = hwStep(c2, p + 2 * part);
      p += 8;
    } while (p < end);
    c = shiftBy(t, shiftBy(t, c0) ^ c1) ^ c2;
    p += 2 * part;
    len -= 3 * part;
  }
  return c;
}

uint32_t hwCrc(uint32_t crc, const uint8_t* p, size_t len) {
  uint32_t c = ~crc;
  while (len && (reinterpret_cast<uintptr_t>(p) & 7)) {
    c = __crc32cb(c, *p++);
    --len;
  }
  c = hwBlocks(c, p, len, kLong, shiftLong);
  c = hwBlocks(c, p, len, kShort, shiftShort);
  while (len >= 8) {
    uint64_t v;
    __builtin_memcpy(&v, p, 8);
    c = __crc32cd(c, v);
    p += 8;
    len -= 8;
  }
  while (len--)
    c = __crc32cb(c, *p++);
  return ~c;
}
#endif
#endif

bool useHw = false;
std::once_flag initFlag;

void init() {
  std::call_once(initFlag, [] {
    initTables();
    initShift(shiftLong, kLong);
    initShift(shiftShort, kShort);
#ifdef UCACHE_CRC32C_HW
    useHw = cpuHasHwCrc();
#endif
  });
}

} // namespace

uint32_t crc32c(uint32_t crc, const void* data, size_t len) {
  init();
  const auto* p = static_cast<const uint8_t*>(data);
#ifdef UCACHE_CRC32C_HW
  if (useHw)
    return hwCrc(crc, p, len);
#endif
  return swCrc(crc, p, len);
}

namespace detail {

uint32_t crc32cSw(uint32_t crc, const void* data, size_t len) {
  init();
  return swCrc(crc, static_cast<const uint8_t*>(data), len);
}

uint32_t crc32cHw(uint32_t crc, const void* data, size_t len) {
#ifdef UCACHE_CRC32C_HW
  init();
  if (cpuHasHwCrc())
    return hwCrc(crc, static_cast<const uint8_t*>(data), len);
#endif
  (void)crc;
  (void)data;
  (void)len;
  return 0;
}

bool crc32cHwAvailable() {
#ifdef UCACHE_CRC32C_HW
  return cpuHasHwCrc();
#else
  return false;
#endif
}

} // namespace detail

} // namespace ucache
