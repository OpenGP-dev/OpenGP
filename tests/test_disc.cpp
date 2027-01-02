// SPDX-License-Identifier: GPL-3.0-or-later
//
// Disc images: SHA-1 (known answers from FIPS 180), finding the executable,
// and files by their path.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <iterator>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "disc/chd.h"
#include "disc/disc.h"
#include "disc/sha1.h"
#include "test_chd.h"
#include "test_temp.h"

namespace {

std::string sha1_hex(const std::string& s) { return disc::to_hex(disc::sha1(s.data(), s.size())); }

void put_be32(std::vector<gekko::u8>& v, std::size_t at, gekko::u32 x) {
  for (int i = 0; i < 4; ++i) v[at + i] = static_cast<gekko::u8>(x >> (24 - 8 * i));
}

// Independent textbook scalar SHA-1 reference (FIPS 180-4) to verify
// hardware-accelerated paths stay bit-exact across lengths and alignments.
disc::Sha1Digest reference_sha1(const gekko::u8* data, std::size_t size) {
  using gekko::u32;
  using gekko::u64;
  using gekko::u8;
  auto rotl = [](u32 x, int n) { return (x << n) | (x >> (32 - n)); };
  u32 h[5] = {0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u, 0xC3D2E1F0u};
  auto block = [&](const u8* b) {
    u32 w[80];
    for (int i = 0; i < 16; ++i)
      w[i] = (u32{b[4 * i]} << 24) | (u32{b[4 * i + 1]} << 16) | (u32{b[4 * i + 2]} << 8) | b[4 * i + 3];
    for (int i = 16; i < 80; ++i) w[i] = rotl(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    u32 a = h[0], b0 = h[1], c = h[2], d = h[3], e = h[4];
    for (int i = 0; i < 80; ++i) {
      u32 f = 0, k = 0;
      if (i < 20) {
        f = (b0 & c) | (~b0 & d);
        k = 0x5A827999u;
      } else if (i < 40) {
        f = b0 ^ c ^ d;
        k = 0x6ED9EBA1u;
      } else if (i < 60) {
        f = (b0 & c) | (b0 & d) | (c & d);
        k = 0x8F1BBCDCu;
      } else {
        f = b0 ^ c ^ d;
        k = 0xCA62C1D6u;
      }
      const u32 t = rotl(a, 5) + f + e + k + w[i];
      e = d;
      d = c;
      c = rotl(b0, 30);
      b0 = a;
      a = t;
    }
    h[0] += a;
    h[1] += b0;
    h[2] += c;
    h[3] += d;
    h[4] += e;
  };
  const std::size_t full = (size / 64) * 64;
  for (std::size_t i = 0; i < full; i += 64) block(data + i);
  u8 tail[128] = {};
  const std::size_t rest = size - full;
  if (rest) std::memcpy(tail, data + full, rest);
  tail[rest] = 0x80;
  const std::size_t tail_size = rest < 56 ? 64 : 128;
  const u64 bits = static_cast<u64>(size) * 8;
  for (int i = 0; i < 8; ++i) tail[tail_size - 1 - i] = static_cast<u8>(bits >> (8 * i));
  for (std::size_t i = 0; i < tail_size; i += 64) block(tail + i);
  disc::Sha1Digest out;
  for (int i = 0; i < 5; ++i)
    for (int j = 0; j < 4; ++j) out[4 * i + j] = static_cast<u8>(h[i] >> (24 - 8 * j));
  return out;
}

std::vector<gekko::u8> make_pattern_image(std::size_t size) {
  std::vector<gekko::u8> image(size);
  for (std::size_t i = 0; i < image.size(); ++i)
    image[i] = static_cast<gekko::u8>(i * 13 + (i >> 9) ^ (i >> 17));
  image[0] = 'G', image[1] = 'T', image[2] = 'S', image[3] = 'T', image[4] = '0', image[5] = '1';
  put_be32(image, 0x1C, disc::GC_MAGIC);
  return image;
}

}  // namespace

TEST_CASE("SHA-1 known answers") {
  CHECK(sha1_hex("") == "da39a3ee5e6b4b0d3255bfef95601890afd80709");
  CHECK(sha1_hex("abc") == "a9993e364706816aba3e25717850c26c9cd0d89d");
  CHECK(sha1_hex("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq") ==
        "84983e441c3bd26ebaae4aa1f95129e5e54670f1");
  CHECK(sha1_hex(std::string(1000000, 'a')) == "34aa973cd4c4daa4f61eeb2bdbad27316534016f");
  // Lengths around the padding boundary.
  CHECK(sha1_hex(std::string(55, 'x')) == "cef734ba81a024479e09eb5a75b6ddae62e6abf1");
  CHECK(sha1_hex(std::string(56, 'x')) == "901305367c259952f4e7af8323f480d59f81335b");
  CHECK(sha1_hex(std::string(64, 'a')) == "0098ba824b5c16427bd7a1122a5a442a25ec644d");
  CHECK(sha1_hex(std::string(119, 'y')) == "25929d08d28168361a95aa00ff2996fc221af2aa");
}

TEST_CASE("the executable is found from the disc header and its section table") {
  // A disc header with the GameCube magic and the DOL at 0x2000; the DOL has
  // a text section at 0x100 (0x40 bytes) and a data section at 0x140 (0x20).
  std::vector<gekko::u8> image(0x3000, 0);
  image[0] = 'G', image[1] = 'T', image[2] = 'S', image[3] = 'T', image[4] = '0', image[5] = '1';
  put_be32(image, 0x1C, disc::GC_MAGIC);
  put_be32(image, 0x420, 0x2000);
  put_be32(image, 0x2000 + 0x00, 0x100);   // text 0 offset
  put_be32(image, 0x2000 + 0x1C, 0x140);   // data 0 offset
  put_be32(image, 0x2000 + 0x90, 0x40);    // text 0 size
  put_be32(image, 0x2000 + 0xAC, 0x20);    // data 0 size
  for (int i = 0; i < 0x60; ++i) image[0x2100 + i] = static_cast<gekko::u8>(i + 1);

  const auto path = opengp_test::temp_dir("disc") / "opengp_test_disc.iso";
  {
    std::FILE* f = std::fopen(path.string().c_str(), "wb");
    REQUIRE(f);
    std::fwrite(image.data(), 1, image.size(), f);
    std::fclose(f);
  }
  {
    disc::Image img;
    REQUIRE(img.open(path.string(), nullptr));
    CHECK(img.game_id() == "GTST01");
    std::vector<gekko::u8> dol;
    REQUIRE(img.read_dol(&dol));
    CHECK(dol.size() == 0x160);
    CHECK(std::vector<gekko::u8>(dol.begin(), dol.end()) ==
          std::vector<gekko::u8>(image.begin() + 0x2000, image.begin() + 0x2160));
  }
  std::filesystem::remove(path);
}

TEST_CASE("files are found by their path in the disc's file system") {
  // Root: a.bin, dir/ (b.bin), c.bin. Entries at 0x1000, names after them.
  std::vector<gekko::u8> image(0x3000, 0);
  image[0] = 'G', image[1] = 'T', image[2] = 'S', image[3] = 'T', image[4] = '0', image[5] = '1';
  put_be32(image, 0x1C, disc::GC_MAGIC);
  const char names[] = "a.bin\0dir\0b.bin\0c.bin";
  const gekko::u32 fst = 0x1000, count = 5, name_table = fst + count * 12;
  put_be32(image, 0x424, fst);
  put_be32(image, 0x428, count * 12 + sizeof(names));
  auto entry = [&](gekko::u32 i, bool dir, gekko::u32 name, gekko::u32 a, gekko::u32 b) {
    put_be32(image, fst + i * 12, (dir ? 0x01000000u : 0) | name);
    put_be32(image, fst + i * 12 + 4, a);
    put_be32(image, fst + i * 12 + 8, b);
  };
  entry(0, true, 0, 0, count);        // root: 5 entries
  entry(1, false, 0, 0x2000, 3);      // a.bin
  entry(2, true, 6, 0, 4);            // dir/, its entries end before 4
  entry(3, false, 10, 0x2010, 2);     // dir/b.bin
  entry(4, false, 16, 0x2020, 4);     // c.bin
  std::copy(std::begin(names), std::end(names), image.begin() + name_table);
  for (int i = 0; i < 0x30; ++i) image[0x2000 + i] = static_cast<gekko::u8>(0x80 + i);

  const auto path = opengp_test::temp_dir("fst") / "opengp_test_fst.iso";
  {
    std::FILE* f = std::fopen(path.string().c_str(), "wb");
    REQUIRE(f);
    std::fwrite(image.data(), 1, image.size(), f);
    std::fclose(f);
  }
  {
    disc::Image img;
    REQUIRE(img.open(path.string(), nullptr));
    std::vector<gekko::u8> data;
    REQUIRE(img.read_file("a.bin", &data));
    CHECK(data == std::vector<gekko::u8>{0x80, 0x81, 0x82});
    REQUIRE(img.read_file("dir/b.bin", &data));
    CHECK(data == std::vector<gekko::u8>{0x90, 0x91});
    REQUIRE(img.read_file("c.bin", &data));
    CHECK(data == std::vector<gekko::u8>{0xA0, 0xA1, 0xA2, 0xA3});
    CHECK_FALSE(img.read_file("b.bin", &data));      // only inside dir/
    CHECK_FALSE(img.read_file("dir", &data));        // a directory
    CHECK_FALSE(img.read_file("dir/c.bin", &data));  // c.bin is after dir/
    CHECK_FALSE(img.read_file("missing", &data));
  }
  std::filesystem::remove(path);
}

TEST_CASE("a preloaded image reads the same from memory") {
  // Over two of the preload's 4 MiB chunks, with a pattern that differs at
  // every offset.
  std::vector<gekko::u8> image((9 << 20) + 123);
  for (std::size_t i = 0; i < image.size(); ++i) image[i] = static_cast<gekko::u8>(i * 7 + (i >> 11));
  image[0] = 'G', image[1] = 'T', image[2] = 'S', image[3] = 'T', image[4] = '0', image[5] = '1';
  put_be32(image, 0x1C, disc::GC_MAGIC);

  const auto path = opengp_test::temp_dir("preload") / "opengp_test_preload.iso";
  {
    std::FILE* f = std::fopen(path.string().c_str(), "wb");
    REQUIRE(f);
    std::fwrite(image.data(), 1, image.size(), f);
    std::fclose(f);
  }
  {
    disc::Image img;
    REQUIRE(img.open(path.string(), nullptr));
    img.preload();
    for (int i = 0; i < 500 && img.preloaded() < img.size(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    REQUIRE(img.preloaded() == img.size());
    std::vector<gekko::u8> buf(5 << 20);
    for (gekko::u64 offset : {gekko::u64{0}, gekko::u64{0x123457}, gekko::u64{(4 << 20) - 100}, gekko::u64{(9 << 20) - 5000}}) {
      const gekko::u64 n = std::min<gekko::u64>(buf.size(), image.size() - offset);
      REQUIRE(img.read(offset, buf.data(), n));
      CHECK(std::equal(buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(n), image.begin() + static_cast<std::ptrdiff_t>(offset)));
    }
    // Past the end: the rest reads as zero, and the read says so.
    gekko::u8 tail[8];
    CHECK_FALSE(img.read(image.size() - 3, tail, sizeof(tail)));
    CHECK(std::equal(tail, tail + 3, image.end() - 3));
    CHECK(tail[3] == 0);
    CHECK(tail[7] == 0);
    // The game ID override still applies to reads from memory.
    img.set_game_id("GZZZ01");
    gekko::u8 id[6];
    REQUIRE(img.read(0, id, sizeof(id)));
    CHECK(std::string(reinterpret_cast<const char*>(id), 6) == "GZZZ01");
  }
  {
    // Closing the image while it is still loading stops the preload.
    disc::Image img;
    REQUIRE(img.open(path.string(), nullptr));
    img.preload();
  }
  std::filesystem::remove(path);
}

TEST_CASE("a CHD reads as the image it was made from") {
  // An image of 2.5 MiB plus a bit, not a whole number of hunks, with a
  // stretch of zeros (a hunk the map leaves out), the DOL of the first test.
  std::vector<gekko::u8> image((5 << 19) + 300);
  for (std::size_t i = 0; i < image.size(); ++i) image[i] = static_cast<gekko::u8>(i * 13 + (i >> 12));
  std::fill(image.begin() + 0x10000, image.begin() + 0x14000, 0);
  image[0] = 'G', image[1] = 'T', image[2] = 'S', image[3] = 'T', image[4] = '0', image[5] = '1';
  put_be32(image, 0x1C, disc::GC_MAGIC);
  put_be32(image, 0x420, 0x2000);
  for (int i = 0; i < 18; ++i) put_be32(image, 0x2000 + 4 * i, 0), put_be32(image, 0x2090 + 4 * i, 0);
  put_be32(image, 0x2000, 0x100);
  put_be32(image, 0x2090, 0x1F00);  // one section, across two 4 KiB hunks

  const auto dir = opengp_test::temp_dir("chd");
  const auto iso = dir / "opengp_test.iso", chd = dir / "opengp_test.chd";
  REQUIRE(opengp_test::write_file(iso, image));
  REQUIRE(opengp_test::write_file(chd, opengp_test::make_chd(image, 4096, "DVD ")));
  {
    disc::Image plain, img;
    REQUIRE(plain.open(iso.string(), nullptr));
    std::string error;
    REQUIRE_MESSAGE(img.open(chd.string(), &error), error);
    CHECK(img.is_chd());
    CHECK_FALSE(plain.is_chd());
    CHECK(img.size() == image.size());
    CHECK(img.game_id() == "GTST01");
    CHECK(disc::dol_sha1(img) == disc::dol_sha1(plain));
    CHECK_FALSE(disc::dol_sha1(img).empty());
    std::vector<gekko::u8> buf(300000);
    // Within a hunk, across hunks, the zeros, the end.
    for (gekko::u64 offset : {gekko::u64{5}, gekko::u64{4090}, gekko::u64{0xFFF0}, gekko::u64{image.size() - 299999}}) {
      REQUIRE(img.read(offset, buf.data(), 299999));
      CHECK(std::equal(buf.begin(), buf.begin() + 299999, image.begin() + static_cast<std::ptrdiff_t>(offset)));
    }
    gekko::u8 tail[8];
    CHECK_FALSE(img.read(image.size() - 3, tail, sizeof(tail)));
    CHECK(std::equal(tail, tail + 3, image.end() - 3));
    CHECK(tail[3] == 0);

    // Preloaded, it reads the same from memory.
    img.preload();
    for (int i = 0; i < 500 && img.preloaded() < img.size(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    REQUIRE(img.preloaded() == img.size());
    REQUIRE(img.read(4000, buf.data(), buf.size()));
    CHECK(std::equal(buf.begin(), buf.end(), image.begin() + 4000));
  }

  // A CD's CHD, one that needs its parent, and a damaged one are refused, saying why.
  REQUIRE(opengp_test::write_file(chd, opengp_test::make_chd(image, 2048 * 8, "CHT2")));
  std::string error;
  {
    disc::Image img;
    CHECK_FALSE(img.open(chd.string(), &error));
    CHECK(error.find("a CD's CHD") != std::string::npos);
    CHECK_FALSE(img.is_open());
  }
  REQUIRE(opengp_test::write_file(chd, opengp_test::make_chd(image, 4096, "DVD ", true)));
  {
    disc::Image img;
    CHECK_FALSE(img.open(chd.string(), &error));
    CHECK(error.find("needs its parent") != std::string::npos);
  }
  std::vector<gekko::u8> cut = opengp_test::make_chd(image, 4096, "DVD ");
  cut.resize(60);
  REQUIRE(opengp_test::write_file(chd, cut));
  {
    disc::Image img;
    CHECK_FALSE(img.open(chd.string(), &error));
    CHECK(error.find("damaged CHD") != std::string::npos);
  }
  std::filesystem::remove(iso);
  std::filesystem::remove(chd);
}

TEST_CASE("SHA-1 matches scalar reference across lengths, alignments, and large buffers") {
  // Null pointer with zero length must match empty digest.
  CHECK(disc::to_hex(disc::sha1(nullptr, 0)) == "da39a3ee5e6b4b0d3255bfef95601890afd80709");

  // Every length from 0..260 at unaligned offsets (0..15).
  std::vector<gekko::u8> buf(280);
  for (std::size_t i = 0; i < buf.size(); ++i) buf[i] = static_cast<gekko::u8>(i * 37 + 11);
  for (std::size_t len = 0; len <= 260; ++len) {
    const std::size_t align = len % 16;
    const gekko::u8* p = buf.data() + align;
    REQUIRE(disc::sha1(p, len) == reference_sha1(p, len));
  }

  // Large buffers at odd pointer alignment (exercises full hardware multi-block loop).
  for (std::size_t len : {std::size_t{(64 << 10) + 13}, std::size_t{(1 << 20) + 37}, std::size_t{(5 << 20) + 123}}) {
    std::vector<gekko::u8> big(len + 7);
    for (std::size_t i = 0; i < big.size(); ++i) big[i] = static_cast<gekko::u8>((i * 29) ^ (i >> 11));
    const gekko::u8* p = big.data() + 3;  // unaligned
    CHECK(disc::sha1(p, len) == reference_sha1(p, len));
  }
}

TEST_CASE("memory-mapped ISO preload: bounds, overrides, concurrency, and clean unmap") {
  const std::vector<gekko::u8> image = make_pattern_image((5 << 20) + 333);
  const auto path = opengp_test::temp_dir("mmap_iso") / "opengp_test_mmap.iso";
  REQUIRE(opengp_test::write_file(path, image));

  {
    disc::Image img;
    REQUIRE(img.open(path.string(), nullptr));
    CHECK_FALSE(img.is_mapped());
    CHECK_FALSE(img.is_chd());

    img.preload();
    img.preload();  // idempotent
    CHECK(img.is_mapped());
    CHECK(img.preloaded() == img.size());

    // Reads across 4 KiB / 16 KiB / 64 KiB / 1 MiB boundaries and unaligned offsets.
    std::vector<gekko::u8> buf(128 << 10);
    for (gekko::u64 off : {gekko::u64{0}, gekko::u64{1}, gekko::u64{4095}, gekko::u64{16383},
                           gekko::u64{(1 << 20) - 7}, gekko::u64{image.size() - buf.size()}}) {
      REQUIRE(img.read(off, buf.data(), buf.size()));
      CHECK(std::equal(buf.begin(), buf.end(), image.begin() + static_cast<std::ptrdiff_t>(off)));
    }

    // Zero-size read inside image succeeds; at/past EOF fails and zeroes dst.
    CHECK(img.read(0, nullptr, 0));
    gekko::u8 tail[16];
    std::memset(tail, 0xCC, sizeof(tail));
    CHECK_FALSE(img.read(image.size(), tail, sizeof(tail)));
    CHECK(std::all_of(std::begin(tail), std::end(tail), [](gekko::u8 b) { return b == 0; }));
    std::memset(tail, 0xCC, sizeof(tail));
    CHECK_FALSE(img.read(image.size() - 5, tail, sizeof(tail)));
    CHECK(std::equal(tail, tail + 5, image.end() - 5));
    CHECK(std::all_of(tail + 5, std::end(tail), [](gekko::u8 b) { return b == 0; }));

    // Partial game ID override starting mid-ID (offset 2..8).
    img.set_game_id("GABC99");
    gekko::u8 hdr[8] = {};
    REQUIRE(img.read(2, hdr, sizeof(hdr)));
    CHECK(std::memcmp(hdr, "BC99", 4) == 0);
    CHECK(std::equal(hdr + 4, hdr + 8, image.begin() + 6));

    // Concurrent reads from multiple threads on the mapped image.
    std::atomic<bool> ok{true};
    std::vector<std::thread> readers;
    for (int t = 0; t < 4; ++t) {
      readers.emplace_back([&, t] {
        std::mt19937_64 rng(0x1000u + static_cast<unsigned>(t));
        std::vector<gekko::u8> local(4096);
        for (int iter = 0; iter < 200; ++iter) {
          const gekko::u64 off = 16 + (rng() % (image.size() - local.size() - 16));
          if (!img.read(off, local.data(), local.size()) ||
              !std::equal(local.begin(), local.end(), image.begin() + static_cast<std::ptrdiff_t>(off))) {
            ok.store(false, std::memory_order_relaxed);
            return;
          }
        }
      });
    }
    for (auto& t : readers) t.join();
    CHECK(ok.load());
  }

  // Must succeed after ~Image() unmaps and closes all handles (critical on Windows).
  REQUIRE(std::filesystem::remove(path));

  // Truncated / non-GameCube ISO files are refused cleanly.
  const auto bad = opengp_test::temp_dir("mmap_iso") / "opengp_test_bad.iso";
  REQUIRE(opengp_test::write_file(bad, std::vector<gekko::u8>(16, 0)));
  {
    disc::Image img;
    std::string err;
    CHECK_FALSE(img.open(bad.string(), &err));
    CHECK_FALSE(img.is_open());
    CHECK_FALSE(img.is_mapped());
    CHECK(err.find("too small") != std::string::npos);
  }
  REQUIRE(opengp_test::write_file(bad, std::vector<gekko::u8>(64, 0)));
  {
    disc::Image img;
    std::string err;
    CHECK_FALSE(img.open(bad.string(), &err));
    CHECK_FALSE(img.is_open());
    CHECK(err.find("not a GameCube") != std::string::npos);
  }
  std::filesystem::remove(bad);
}

TEST_CASE("parallel CHD preload: bit-exact multi-chunk match, concurrent reads, cancellation, and damage") {
  // 5.5 MiB + odd tail: spans 6 parallel 1 MiB work chunks, includes zero hunks
  // and a partial last hunk.
  std::vector<gekko::u8> image = make_pattern_image((11 << 19) + 517);
  std::fill(image.begin() + (1 << 20), image.begin() + (1 << 20) + 0x10000, 0);
  std::fill(image.begin() + (3 << 20), image.begin() + (3 << 20) + 0x8000, 0);

  const auto dir = opengp_test::temp_dir("chd_parallel");
  const auto chd_path = dir / "opengp_parallel.chd";
  std::vector<gekko::u8> chd_bytes = opengp_test::make_chd(image, 4096, "DVD ");
  REQUIRE(opengp_test::write_file(chd_path, chd_bytes));

  // Full parallel preload + concurrent reader thread while preloading.
  {
    disc::Image img;
    std::string err;
    REQUIRE_MESSAGE(img.open(chd_path.string(), &err), err);
    CHECK(img.is_chd());
    img.preload();
    img.preload();  // idempotent
    CHECK_FALSE(img.is_mapped());

    std::atomic<bool> concurrent_ok{true};
    std::thread reader([&] {
      std::vector<gekko::u8> buf(8192);
      for (int i = 0; i < 64; ++i) {
        const gekko::u64 off = static_cast<gekko::u64>(i * 81913) % (image.size() - buf.size());
        if (!img.read(off, buf.data(), buf.size()) ||
            !std::equal(buf.begin(), buf.end(), image.begin() + static_cast<std::ptrdiff_t>(off))) {
          concurrent_ok.store(false, std::memory_order_relaxed);
          return;
        }
      }
    });

    for (int i = 0; i < 1000 && img.preloaded() < img.size(); ++i)
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    reader.join();
    CHECK(concurrent_ok.load());
    REQUIRE(img.preloaded() == img.size());

    // Compare entire preloaded image byte-for-byte against original image and
    // against a single-threaded unpreloaded ChdReader.
    std::vector<gekko::u8> preloaded_all(image.size());
    REQUIRE(img.read(0, preloaded_all.data(), preloaded_all.size()));
    CHECK(preloaded_all == image);

    disc::ChdReader single;
    REQUIRE(single.open(chd_path.string(), nullptr));
    std::vector<gekko::u8> single_all(image.size());
    REQUIRE(single.read(0, single_all.data(), single_all.size()));
    CHECK(preloaded_all == single_all);
  }

  // Repeated mid-preload cancellations must join cleanly without deadlock or race.
  for (int iter = 0; iter < 5; ++iter) {
    disc::Image img;
    REQUIRE(img.open(chd_path.string(), nullptr));
    img.preload();
    if (iter % 2 == 1) std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }

  // Damaged CHD hunk mid-image: preload stops safely before the damaged chunk,
  // earlier bytes stay intact, and reading the damaged hunk returns false + zeros.
  const auto bad_chd_path = dir / "opengp_damaged.chd";
  std::vector<gekko::u8> damaged = chd_bytes;
  // Truncate the last ~2 MiB of hunk payload so later chunks fail to read while
  // header + map + first chunks remain valid.
  REQUIRE(damaged.size() > (3u << 20));
  damaged.resize(damaged.size() - (2u << 20));
  REQUIRE(opengp_test::write_file(bad_chd_path, damaged));
  {
    disc::Image img;
    std::string err;
    REQUIRE_MESSAGE(img.open(bad_chd_path.string(), &err), err);
    img.preload();
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    // Must not claim full size when later hunks are truncated.
    CHECK(img.preloaded() < img.size());
    // Any region claimed as preloaded must be 100% bit-exact.
    if (img.preloaded() > 0) {
      std::vector<gekko::u8> prefix(static_cast<std::size_t>(img.preloaded()));
      REQUIRE(img.read(0, prefix.data(), prefix.size()));
      CHECK(std::equal(prefix.begin(), prefix.end(), image.begin()));
    }
    // Reading near the truncated end fails and zeroes the unreadable bytes.
    std::vector<gekko::u8> tail(4096, 0xAA);
    CHECK_FALSE(img.read(image.size() - tail.size(), tail.data(), tail.size()));
    CHECK(std::all_of(tail.begin(), tail.end(), [](gekko::u8 b) { return b == 0; }));
  }

  REQUIRE(std::filesystem::remove(chd_path));
  REQUIRE(std::filesystem::remove(bad_chd_path));
}

TEST_CASE("ChdReader LRU hunk cache: random-seek correctness, evictions, and uncached mode") {
  // 320 distinct 4 KiB hunks (> 256 default cache capacity) + partial last hunk.
  constexpr std::size_t kHunkBytes = 4096;
  constexpr std::size_t kHunks = 320;
  std::vector<gekko::u8> image = make_pattern_image(kHunks * kHunkBytes + 173);
  const auto dir = opengp_test::temp_dir("chd_lru");
  const auto chd_path = dir / "opengp_lru.chd";
  REQUIRE(opengp_test::write_file(chd_path, opengp_test::make_chd(image, kHunkBytes, "DVD ")));

  // Default 256-entry LRU cache under random seeks across 16..320 hunks
  // (forces heavy evictions and open-addressed backward-shift deletions).
  {
    disc::ChdReader reader;
    REQUIRE(reader.open(chd_path.string(), nullptr));
    CHECK(reader.cache_capacity() == 256);

    std::mt19937 rng(0xBADC0DEu);
    std::vector<gekko::u8> buf(1024);
    for (std::size_t ws : {std::size_t{16}, std::size_t{64}, std::size_t{256}, std::size_t{320}}) {
      for (int op = 0; op < 600; ++op) {
        const std::size_t h = rng() % ws;
        const gekko::u64 off = h * kHunkBytes + (rng() % (kHunkBytes - buf.size()));
        REQUIRE(reader.read(off, buf.data(), buf.size()));
        REQUIRE(std::equal(buf.begin(), buf.end(), image.begin() + static_cast<std::ptrdiff_t>(off)));
      }
    }

    // Unaligned multi-hunk reads spanning 3-5 hunks and up to the partial last hunk.
    std::vector<gekko::u8> cross(kHunkBytes * 3 + 555);
    for (gekko::u64 off : {gekko::u64{13}, gekko::u64{kHunkBytes - 7}, gekko::u64{199 * kHunkBytes + 1234},
                           gekko::u64{image.size() - cross.size()}}) {
      REQUIRE(reader.read(off, cross.data(), cross.size()));
      CHECK(std::equal(cross.begin(), cross.end(), image.begin() + static_cast<std::ptrdiff_t>(off)));
    }
  }

  // Tiny cache capacities (1, 2, 4) exercise every LRU list & hash-table eviction corner case.
  for (std::size_t cap : {std::size_t{1}, std::size_t{2}, std::size_t{4}}) {
    disc::ChdReader reader;
    REQUIRE(reader.open(chd_path.string(), nullptr, cap));
    CHECK(reader.cache_capacity() == cap);
    std::mt19937 rng(0x5150u + static_cast<unsigned>(cap));
    std::vector<gekko::u8> buf(512);
    for (int op = 0; op < 200; ++op) {
      const std::size_t h = rng() % 32;
      const gekko::u64 off = h * kHunkBytes + (rng() % (kHunkBytes - buf.size()));
      REQUIRE(reader.read(off, buf.data(), buf.size()));
      REQUIRE(std::equal(buf.begin(), buf.end(), image.begin() + static_cast<std::ptrdiff_t>(off)));
    }
  }

  // Uncached mode (cache_hunks = 0) supports both read_hunk() and read().
  {
    disc::ChdReader reader;
    REQUIRE(reader.open(chd_path.string(), nullptr, 0));
    CHECK(reader.cache_capacity() == 0);
    std::vector<gekko::u8> hunk(kHunkBytes);
    REQUIRE(reader.read_hunk(42, hunk.data()));
    CHECK(std::equal(hunk.begin(), hunk.end(), image.begin() + 42 * kHunkBytes));
    std::vector<gekko::u8> slice(5000);
    REQUIRE(reader.read(1234, slice.data(), slice.size()));
    CHECK(std::equal(slice.begin(), slice.end(), image.begin() + 1234));
  }

  // Failed hunk read when cache is full must not corrupt cache state for subsequent reads.
  {
    std::vector<gekko::u8> damaged = opengp_test::make_chd(image, kHunkBytes, "DVD ");
    damaged.resize(damaged.size() - 64 * kHunkBytes);  // truncate last 64 hunks
    const auto damaged_path = dir / "opengp_lru_damaged.chd";
    REQUIRE(opengp_test::write_file(damaged_path, damaged));
    {
      disc::ChdReader reader;
      REQUIRE(reader.open(damaged_path.string(), nullptr, 4));
      std::vector<gekko::u8> buf(512);
      // Fill all 4 cache slots with valid early hunks.
      for (int h = 0; h < 4; ++h) {
        REQUIRE(reader.read(static_cast<gekko::u64>(h) * kHunkBytes, buf.data(), buf.size()));
        CHECK(std::equal(buf.begin(), buf.end(), image.begin() + h * kHunkBytes));
      }
      // Trigger two consecutive damaged reads at the truncated tail.
      std::fill(buf.begin(), buf.end(), 0xEE);
      CHECK_FALSE(reader.read((kHunks - 1) * kHunkBytes, buf.data(), buf.size()));
      CHECK(std::all_of(buf.begin(), buf.end(), [](gekko::u8 b) { return b == 0; }));
      CHECK_FALSE(reader.read((kHunks - 2) * kHunkBytes, buf.data(), buf.size()));
      // Subsequent valid reads (both cached and uncached) still succeed accurately.
      for (int h = 0; h < 8; ++h) {
        REQUIRE(reader.read(static_cast<gekko::u64>(h) * kHunkBytes, buf.data(), buf.size()));
        CHECK(std::equal(buf.begin(), buf.end(), image.begin() + h * kHunkBytes));
      }
    }
    std::filesystem::remove(damaged_path);
  }

  REQUIRE(std::filesystem::remove(chd_path));
}
