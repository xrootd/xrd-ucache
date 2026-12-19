#include "vendor/crc32c.h"

#include "TestUtil.h"
#include <gtest/gtest.h>
#include <vector>

using namespace ucache;

TEST(Crc32c, StandardCheckVector) {
  // The canonical CRC-32C check value.
  EXPECT_EQ(crc32c("123456789", 9), 0xE3069283u);
}

TEST(Crc32c, Empty) { EXPECT_EQ(crc32c("", 0), 0u); }

TEST(Crc32c, IncrementalMatchesOneShot) {
  auto buf = test::randomBytes(100000, 42);
  uint32_t one = crc32c(buf.data(), buf.size());
  uint32_t inc = 0;
  size_t chunks[] = {1, 7, 8, 63, 64, 4096, 95761};
  size_t off = 0;
  for (size_t c : chunks) {
    inc = crc32c(inc, buf.data() + off, c);
    off += c;
  }
  ASSERT_EQ(off, buf.size());
  EXPECT_EQ(inc, one);
}

TEST(Crc32c, SwPathCheckVector) {
  EXPECT_EQ(detail::crc32cSw(0, "123456789", 9), 0xE3069283u);
}

TEST(Crc32c, HwAndSwAgree) {
  if (!detail::crc32cHwAvailable())
    GTEST_SKIP() << "no hardware CRC32C in this build";
  for (uint64_t seed : {1u, 2u, 3u}) {
    auto buf = test::randomBytes(4096 + seed * 13, seed);
    EXPECT_EQ(detail::crc32cHw(0, buf.data(), buf.size()),
              detail::crc32cSw(0, buf.data(), buf.size()));
  }
  // Unaligned starts exercise the byte-loop heads.
  auto buf = test::randomBytes(1000, 99);
  for (int shift = 0; shift < 8; ++shift)
    EXPECT_EQ(detail::crc32cHw(0, buf.data() + shift, 900),
              detail::crc32cSw(0, buf.data() + shift, 900));
}

// The hardware path computes blocks of three parts side by side and joins them (three parts of
// 8192 bytes, then of 256): every length around those blocks' edges, from every alignment, and
// chained from a state other than 0, must give the software path's value.
TEST(Crc32c, HwThreeWayAgreesAtEveryEdge) {
  if (!detail::crc32cHwAvailable())
    GTEST_SKIP() << "no hardware CRC32C in this build";
  auto buf = test::randomBytes(3 * 3 * 8192 + 4 * 768 + 64, 7);
  // The lengths at the edges only (a few hundred: a coverage build counts every step of the
  // instruction, and gcov's counters must stay far below 2^32): no blocks, one block of three
  // parts of 8192, two, each with up to three blocks of three parts of 256 after them, and a tail
  // of every length from 0 to 31 bytes around each.
  std::vector<size_t> lens;
  for (size_t base : {size_t{0}, size_t{3 * 8192}, size_t{2 * 3 * 8192}})
    for (size_t edge : {size_t{0}, size_t{768}, size_t{1536}, size_t{2304}})
      for (size_t d = 0; d < 32; ++d)
        if (edge + d >= 8)
          lens.push_back(base + edge + d - 8);
  for (int shift = 0; shift < 8; ++shift)
    for (size_t n : lens) {
      if (shift + n > buf.size())
        continue;
      const uint8_t* p = buf.data() + shift;
      ASSERT_EQ(detail::crc32cHw(0, p, n), detail::crc32cSw(0, p, n)) << shift << " " << n;
      ASSERT_EQ(detail::crc32cHw(0x12345678u, p, n), detail::crc32cSw(0x12345678u, p, n))
          << shift << " " << n;
    }
  // All zeros and all ones, where a join that drops a state's bits would still look plausible.
  std::vector<uint8_t> z(3 * 8192 * 2 + 100, 0), o(3 * 8192 * 2 + 100, 0xFF);
  EXPECT_EQ(detail::crc32cHw(0, z.data(), z.size()), detail::crc32cSw(0, z.data(), z.size()));
  EXPECT_EQ(detail::crc32cHw(0, o.data(), o.size()), detail::crc32cSw(0, o.data(), o.size()));
}
