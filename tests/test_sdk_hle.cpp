// SPDX-License-Identifier: GPL-3.0-or-later
//
// Unit and stress tests for os::zlib_inflate, sdk_hle::convert_path_to_entrynum
// (O(1) cached FST index), and sdk_hle::zlib_inflate_buffer_to_buffer.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "os/zlib_inflate.h"
#include "ppc/memory.h"
#include "sdk_hle.h"

using namespace gekko;

namespace {

// ---- Minimal RFC 1950 / RFC 1951 test stream builders ----

u32 adler32(const u8* data, std::size_t len) {
  constexpr u32 kMod = 65521u;
  u32 s1 = 1u, s2 = 0u;
  for (std::size_t i = 0; i < len; ++i) {
    s1 = (s1 + data[i]) % kMod;
    s2 = (s2 + s1) % kMod;
  }
  return (s2 << 16) | s1;
}

void append_be32(std::vector<u8>& out, u32 v) {
  out.push_back(static_cast<u8>(v >> 24));
  out.push_back(static_cast<u8>(v >> 16));
  out.push_back(static_cast<u8>(v >> 8));
  out.push_back(static_cast<u8>(v));
}

void append_le32(std::vector<u8>& out, u32 v) {
  out.push_back(static_cast<u8>(v));
  out.push_back(static_cast<u8>(v >> 8));
  out.push_back(static_cast<u8>(v >> 16));
  out.push_back(static_cast<u8>(v >> 24));
}

// Encodes arbitrary data as a valid RFC 1950 zlib stream using stored deflate
// blocks (block type 0). Handles 0 bytes through multi-MiB payloads.
std::vector<u8> zlib_compress_stored(const u8* data, std::size_t len) {
  std::vector<u8> out;
  out.reserve(len + (len / 65535 + 1) * 5 + 16);
  out.push_back(0x78u);  // CMF: deflate, 32 KiB window
  out.push_back(0x01u);  // FLG: FCHECK valid, no preset dict
  std::size_t pos = 0;
  do {
    const std::size_t chunk = std::min<std::size_t>(65535u, len - pos);
    const bool final_block = (pos + chunk == len);
    out.push_back(final_block ? 0x01u : 0x00u);  // BFINAL | BTYPE=00
    const u16 n = static_cast<u16>(chunk);
    const u16 nlen = static_cast<u16>(~n);
    out.push_back(static_cast<u8>(n & 0xFFu));
    out.push_back(static_cast<u8>(n >> 8));
    out.push_back(static_cast<u8>(nlen & 0xFFu));
    out.push_back(static_cast<u8>(nlen >> 8));
    if (chunk > 0) out.insert(out.end(), data + pos, data + pos + chunk);
    pos += chunk;
  } while (pos < len);
  append_be32(out, adler32(data, len));
  return out;
}

struct BitWriter {
  std::vector<u8>& out;
  u64 buf = 0;
  unsigned bits = 0;

  void write_lsb(u32 val, unsigned count) {
    buf |= u64{val} << bits;
    bits += count;
    while (bits >= 8) {
      out.push_back(static_cast<u8>(buf & 0xFFu));
      buf >>= 8;
      bits -= 8;
    }
  }

  void write_msb(u32 val, unsigned count) {
    for (int i = static_cast<int>(count) - 1; i >= 0; --i) {
      write_lsb((val >> i) & 1u, 1);
    }
  }

  void flush() {
    if (bits > 0) {
      out.push_back(static_cast<u8>(buf & 0xFFu));
      buf = 0;
      bits = 0;
    }
  }
};

void write_fixed_litlen(BitWriter& bw, u32 sym) {
  if (sym <= 143) {
    bw.write_msb(0x30u + sym, 8);
  } else if (sym <= 255) {
    bw.write_msb(0x190u + (sym - 144u), 9);
  } else if (sym <= 279) {
    bw.write_msb(sym - 256u, 7);
  } else {
    bw.write_msb(0xC0u + (sym - 280u), 8);
  }
}

// Encodes a repeating pattern (seed followed by copies using LZ77 length-258
// backreferences at distance `seed.size()`) in a fixed-Huffman deflate block.
std::vector<u8> zlib_compress_fixed_repeat(const std::vector<u8>& seed, std::size_t total_len,
                                           std::vector<u8>* expected_out) {
  expected_out->clear();
  expected_out->reserve(total_len);
  for (std::size_t i = 0; i < total_len; ++i) expected_out->push_back(seed[i % seed.size()]);

  std::vector<u8> out;
  out.push_back(0x78u);
  out.push_back(0x9Cu);
  BitWriter bw{out};
  bw.write_lsb(1u, 1);  // BFINAL = 1
  bw.write_lsb(1u, 2);  // BTYPE = 01 (fixed Huffman)

  const std::size_t initial = std::min(seed.size(), total_len);
  for (std::size_t i = 0; i < initial; ++i) write_fixed_litlen(bw, seed[i]);

  // Distance code table (RFC 1951 section 3.2.5).
  static constexpr u16 kDistBase[30] = {1,    2,    3,    4,    5,    7,    9,    13,    17,    25,
                                        33,   49,   65,   97,   129,  193,  257,  385,   513,   769,
                                        1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
  static constexpr u8 kDistExtra[30] = {0, 0, 0, 0, 1, 1, 2, 2,  3,  3,  4,  4,  5,  5,  6,
                                        6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
  u32 dist_code = 0;
  for (u32 i = 0; i < 30; ++i) {
    if (seed.size() >= kDistBase[i]) dist_code = i;
  }
  const u32 dist_extra_val = static_cast<u32>(seed.size() - kDistBase[dist_code]);

  std::size_t emitted = initial;
  while (emitted < total_len) {
    const std::size_t rem = total_len - emitted;
    if (rem >= 258) {
      write_fixed_litlen(bw, 285);  // length 258
      bw.write_msb(dist_code, 5);
      if (kDistExtra[dist_code] > 0) bw.write_lsb(dist_extra_val, kDistExtra[dist_code]);
      emitted += 258;
    } else if (rem >= 3 && rem <= 10) {
      write_fixed_litlen(bw, static_cast<u32>(257 + (rem - 3)));
      bw.write_msb(dist_code, 5);
      if (kDistExtra[dist_code] > 0) bw.write_lsb(dist_extra_val, kDistExtra[dist_code]);
      emitted += rem;
    } else {
      write_fixed_litlen(bw, (*expected_out)[emitted]);
      ++emitted;
    }
  }
  write_fixed_litlen(bw, 256);  // EOB
  bw.flush();
  append_be32(out, adler32(expected_out->data(), expected_out->size()));
  return out;
}

// Wraps a zlib stream with the 8-byte .tpl header (LE32 uncompressed size + 4 zero bytes).
std::vector<u8> make_tpl_blob(const std::vector<u8>& zstream, u32 uncompressed_size, std::size_t trailing_pad = 0) {
  std::vector<u8> blob;
  blob.reserve(8 + zstream.size() + trailing_pad);
  append_le32(blob, uncompressed_size);
  append_le32(blob, 0u);
  blob.insert(blob.end(), zstream.begin(), zstream.end());
  blob.resize(blob.size() + trailing_pad, 0xCCu);
  return blob;
}

// ---- Guest FST builder in GuestMemory ----

void write_be32_mem(u8* base, u32 addr, u32 v) {
  base[addr + 0] = static_cast<u8>(v >> 24);
  base[addr + 1] = static_cast<u8>(v >> 16);
  base[addr + 2] = static_cast<u8>(v >> 8);
  base[addr + 3] = static_cast<u8>(v);
}

struct FstBuilder {
  struct Entry {
    bool is_dir = false;
    u32 name_off = 0;
    u32 w1 = 0;  // parent (dir) or offset (file)
    u32 w2 = 0;  // next_offset (dir) or size (file)
  };
  std::vector<Entry> entries;
  std::vector<u8> strings;

  FstBuilder() {
    entries.push_back(Entry{true, 0, 0, 1});
    strings.push_back(0);
  }

  u32 add_string(const std::string& name) {
    const u32 off = static_cast<u32>(strings.size());
    for (char ch : name) strings.push_back(static_cast<u8>(ch));
    strings.push_back(0);
    return off;
  }

  u32 begin_dir(const std::string& name, u32 parent) {
    const u32 idx = static_cast<u32>(entries.size());
    entries.push_back(Entry{true, add_string(name), parent, idx + 1});
    return idx;
  }

  void end_dir(u32 dir_idx) { entries[dir_idx].w2 = static_cast<u32>(entries.size()); }

  u32 add_file(const std::string& name, u32 disc_off = 0, u32 size = 64) {
    const u32 idx = static_cast<u32>(entries.size());
    entries.push_back(Entry{false, add_string(name), disc_off, size});
    return idx;
  }

  void finish() { entries[0].w2 = static_cast<u32>(entries.size()); }

  void write_to(u8* base, u32 entries_addr, u32 strings_addr) const {
    for (std::size_t i = 0; i < entries.size(); ++i) {
      const auto& e = entries[i];
      const u32 w0 = (e.is_dir ? 0x01000000u : 0u) | (e.name_off & 0x00FFFFFFu);
      write_be32_mem(base, entries_addr + static_cast<u32>(i * 12 + 0), w0);
      write_be32_mem(base, entries_addr + static_cast<u32>(i * 12 + 4), e.w1);
      write_be32_mem(base, entries_addr + static_cast<u32>(i * 12 + 8), e.w2);
    }
    std::memcpy(base + strings_addr, strings.data(), strings.size());
  }
};

struct GuestFstHarness {
  ppc::GuestMemory mem;
  static constexpr u32 kSda = 0x80010000u;
  static constexpr u32 kTolower = 0x80011000u;
  static constexpr u32 kPathBuf = 0x80012000u;
  static constexpr sdk_hle::DvdFs kFs{0x10, 0x14, 0x18, 0x1C, kTolower};

  GuestFstHarness() {
    std::string err;
    REQUIRE(mem.init(ppc::MEM1_SIZE_GAMECUBE, &err));
    reset_tolower_ascii();
    set_long_file_names(1);
    set_current_directory(0);
    sdk_hle::invalidate_fst_cache();
  }

  void reset_tolower_ascii() {
    for (u32 i = 0; i < 256; ++i) {
      u8 v = static_cast<u8>(i);
      if (v >= 'A' && v <= 'Z') v = static_cast<u8>(v - 'A' + 'a');
      mem.base()[kTolower + i] = v;
    }
  }

  void set_current_directory(u32 dir) { write_be32_mem(mem.base(), kSda + static_cast<u32>(kFs.current_directory), dir); }
  void set_fst_start(u32 addr) { write_be32_mem(mem.base(), kSda + static_cast<u32>(kFs.fst_start), addr); }
  void set_fst_string_start(u32 addr) { write_be32_mem(mem.base(), kSda + static_cast<u32>(kFs.fst_string_start), addr); }
  void set_long_file_names(u32 flag) { write_be32_mem(mem.base(), kSda + static_cast<u32>(kFs.long_file_names), flag); }

  void load_fst(const FstBuilder& fst, u32 entries_addr = 0x80100000u, u32 strings_addr = 0x80400000u) {
    fst.write_to(mem.base(), entries_addr, strings_addr);
    set_fst_start(entries_addr);
    set_fst_string_start(strings_addr);
  }

  u32 put_path(const std::string& path, u32 addr = kPathBuf) {
    std::memcpy(mem.base() + addr, path.data(), path.size());
    mem.base()[addr + path.size()] = 0;
    return addr;
  }

  static inline int g_fallback_calls = 0;
  static inline u32 g_fallback_return = 0xDEADBEEFu;
  static void record_fallback(ppc::Context& ctx, ppc::u8*) {
    ++g_fallback_calls;
    ctx.gpr[3] = g_fallback_return;
  }

  u32 lookup_indexed(const std::string& path, u32 path_addr = kPathBuf) {
    put_path(path, path_addr);
    ppc::Context ctx{};
    ctx.gpr[13] = kSda;
    ctx.gpr[3] = path_addr;
    sdk_hle::convert_path_to_entrynum(ctx, mem.base(), kFs, record_fallback);
    return ctx.gpr[3];
  }

  u32 lookup_linear(const std::string& path, u32 path_addr = kPathBuf) {
    put_path(path, path_addr);
    ppc::Context ctx{};
    ctx.gpr[13] = kSda;
    ctx.gpr[3] = path_addr;
    sdk_hle::convert_path_to_entrynum_linear(ctx, mem.base(), kFs, record_fallback);
    return ctx.gpr[3];
  }

  u32 lookup_addr_indexed(u32 path_addr) {
    ppc::Context ctx{};
    ctx.gpr[13] = kSda;
    ctx.gpr[3] = path_addr;
    sdk_hle::convert_path_to_entrynum(ctx, mem.base(), kFs, record_fallback);
    return ctx.gpr[3];
  }
};

}  // namespace

// ============================================================================
// os::zlib_inflate tests
// ============================================================================

TEST_CASE("os::zlib_inflate: empty, tiny, exact-fit, and trailing padding") {
  SUBCASE("empty payload with non-null and null dst") {
    const auto z = zlib_compress_stored(nullptr, 0);
    std::size_t out_size = 999;
    u8 buf[4] = {0xAA, 0xBB, 0xCC, 0xDD};
    CHECK(os::zlib_inflate(z.data(), z.size(), buf, sizeof(buf), &out_size));
    CHECK(out_size == 0);
    CHECK(buf[0] == 0xAA);

    out_size = 999;
    CHECK(os::zlib_inflate(z.data(), z.size(), nullptr, 0, &out_size));
    CHECK(out_size == 0);
  }

  SUBCASE("tiny payload exact fit and 1 byte short") {
    const std::vector<u8> plain = {'O', 'p', 'e', 'n', 'G', 'P', '!'};
    const auto z = zlib_compress_stored(plain.data(), plain.size());

    std::vector<u8> dst(plain.size(), 0);
    std::size_t out_size = 0;
    CHECK(os::zlib_inflate(z.data(), z.size(), dst.data(), dst.size(), &out_size));
    CHECK(out_size == plain.size());
    CHECK(dst == plain);

    // 1 byte short must fail.
    std::vector<u8> small(plain.size() - 1, 0);
    CHECK_FALSE(os::zlib_inflate(z.data(), z.size(), small.data(), small.size(), &out_size));
  }

  SUBCASE("trailing padding bytes after zlib stream are ignored") {
    std::vector<u8> expected;
    auto z = zlib_compress_fixed_repeat({'A', 'B', 'C', 'D', 'E'}, 4096, &expected);
    z.insert(z.end(), 31, 0xFFu);  // DVD 32-byte alignment padding
    std::vector<u8> dst(expected.size(), 0);
    std::size_t out_size = 0;
    CHECK(os::zlib_inflate(z.data(), z.size(), dst.data(), dst.size(), &out_size));
    CHECK(out_size == expected.size());
    CHECK(dst == expected);
  }
}

TEST_CASE("os::zlib_inflate: large payloads (1.5 MiB high-ratio, max window, incompressible)") {
  SUBCASE("1.5 MiB high-ratio fixed-Huffman stream (RLE dist=1 and exact fit)") {
    std::vector<u8> expected;
    const auto z = zlib_compress_fixed_repeat({0x42u}, 1536 * 1024, &expected);
    REQUIRE(z.size() < 20000);  // genuinely high ratio
    std::vector<u8> dst(expected.size(), 0);
    std::size_t out_size = 0;
    CHECK(os::zlib_inflate(z.data(), z.size(), dst.data(), dst.size(), &out_size));
    CHECK(out_size == expected.size());
    CHECK(dst == expected);

    // 1 byte short must fail without writing out of bounds (verified under ASan).
    std::vector<u8> short_dst(expected.size() - 1, 0);
    CHECK_FALSE(os::zlib_inflate(z.data(), z.size(), short_dst.data(), short_dst.size(), &out_size));
  }

  SUBCASE("32 KiB max LZ77 window distance") {
    std::vector<u8> seed(32768);
    for (std::size_t i = 0; i < seed.size(); ++i) seed[i] = static_cast<u8>((i * 73u + 19u) & 0xFFu);
    std::vector<u8> expected;
    const auto z = zlib_compress_fixed_repeat(seed, 32768 * 4 + 17, &expected);
    std::vector<u8> dst(expected.size(), 0);
    std::size_t out_size = 0;
    CHECK(os::zlib_inflate(z.data(), z.size(), dst.data(), dst.size(), &out_size));
    CHECK(out_size == expected.size());
    CHECK(dst == expected);
  }

  SUBCASE("1.2 MiB incompressible pseudo-random multi-block stored stream") {
    std::vector<u8> plain(1200 * 1024);
    u32 x = 0x12345678u;
    for (auto& b : plain) {
      x ^= x << 13;
      x ^= x >> 17;
      x ^= x << 5;
      b = static_cast<u8>(x);
    }
    const auto z = zlib_compress_stored(plain.data(), plain.size());
    std::vector<u8> dst(plain.size(), 0);
    std::size_t out_size = 0;
    CHECK(os::zlib_inflate(z.data(), z.size(), dst.data(), dst.size(), &out_size));
    CHECK(out_size == plain.size());
    CHECK(dst == plain);
  }
}

TEST_CASE("os::zlib_inflate: rejects malformed, corrupt, bad checksum, and truncated streams") {
  std::vector<u8> expected;
  const auto valid = zlib_compress_fixed_repeat({'X', 'Y', 'Z', '0', '1', '2', '3'}, 512, &expected);
  std::vector<u8> dst(expected.size(), 0);
  std::size_t out_size = 123;

  // Null pointers / tiny input.
  CHECK_FALSE(os::zlib_inflate(nullptr, 10, dst.data(), dst.size(), &out_size));
  CHECK(out_size == 0);
  CHECK_FALSE(os::zlib_inflate(valid.data(), 0, dst.data(), dst.size(), &out_size));
  CHECK_FALSE(os::zlib_inflate(valid.data(), 5, dst.data(), dst.size(), &out_size));
  CHECK_FALSE(os::zlib_inflate(valid.data(), valid.size(), nullptr, 16, &out_size));

  // Bad CMF (wrong compression method).
  {
    auto bad = valid;
    bad[0] = 0x77u;
    CHECK_FALSE(os::zlib_inflate(bad.data(), bad.size(), dst.data(), dst.size(), &out_size));
  }

  // Invalid CINFO > 7 (RFC 1950 violation even with valid FCHECK: 0x88 0x1D -> 0x881D % 31 == 0).
  {
    auto bad = valid;
    bad[0] = 0x88u;
    bad[1] = 0x1Du;
    CHECK_FALSE(os::zlib_inflate(bad.data(), bad.size(), dst.data(), dst.size(), &out_size));
  }

  // Preset dictionary flag (FDICT = 0x20) not supported without dict.
  {
    auto bad = valid;
    bad[0] = 0x78u;
    bad[1] = 0xBBu;  // 0x78BB % 31 == 0, FDICT set
    CHECK_FALSE(os::zlib_inflate(bad.data(), bad.size(), dst.data(), dst.size(), &out_size));
  }

  // Bad FCHECK.
  {
    auto bad = valid;
    bad[1] ^= 0x01u;
    CHECK_FALSE(os::zlib_inflate(bad.data(), bad.size(), dst.data(), dst.size(), &out_size));
  }

  // Bad Adler-32 checksum (flip last byte).
  {
    auto bad = valid;
    bad.back() ^= 0x01u;
    CHECK_FALSE(os::zlib_inflate(bad.data(), bad.size(), dst.data(), dst.size(), &out_size));
  }

  // Truncated at every length strictly less than valid.size().
  for (std::size_t trunc = 1; trunc < valid.size(); ++trunc) {
    CHECK_FALSE(os::zlib_inflate(valid.data(), trunc, dst.data(), dst.size(), &out_size));
  }

  // Invalid deflate block type 3.
  {
    const u8 bad[] = {0x78, 0x9C, 0x07, 0x00, 0x00, 0x00, 0x00, 0x01};
    CHECK_FALSE(os::zlib_inflate(bad, sizeof(bad), dst.data(), dst.size(), &out_size));
  }

  // Bad stored block NLEN complement.
  {
    auto bad = zlib_compress_stored(expected.data(), 16);
    bad[5] ^= 0xFFu;
    CHECK_FALSE(os::zlib_inflate(bad.data(), bad.size(), dst.data(), dst.size(), &out_size));
  }
}

// ============================================================================
// sdk_hle::zlib_inflate_buffer_to_buffer tests
// ============================================================================

TEST_CASE("sdk_hle::zlib_inflate_buffer_to_buffer: native success and safety fallbacks") {
  ppc::GuestMemory mem;
  std::string err;
  REQUIRE(mem.init(ppc::MEM1_SIZE_GAMECUBE, &err));

  static int fallback_count = 0;
  auto fallback = [](ppc::Context& ctx, ppc::u8*) {
    ++fallback_count;
    ctx.gpr[3] = 0xCAFEBABEu;
  };

  std::vector<u8> expected;
  const auto z = zlib_compress_fixed_repeat({'T', 'P', 'L', '!', 0, 1, 2, 3, 4, 5}, 65536, &expected);
  const auto blob = make_tpl_blob(z, static_cast<u32>(expected.size()), 24);  // with alignment padding

  const u32 src_addr = 0x80200000u;
  const u32 dst_addr = 0x80300000u;
  std::memcpy(mem.base() + src_addr, blob.data(), blob.size());

  SUBCASE("happy path cached and uncached MEM1 views") {
    fallback_count = 0;
    ppc::Context ctx{};
    ctx.gpr[3] = src_addr;
    ctx.gpr[4] = dst_addr;
    ctx.gpr[5] = static_cast<u32>(blob.size());
    std::memset(mem.base() + dst_addr, 0, expected.size());
    CHECK(sdk_hle::zlib_inflate_buffer_to_buffer(ctx, mem.base(), fallback));
    CHECK(fallback_count == 0);
    CHECK(ctx.gpr[3] == dst_addr);
    CHECK(std::memcmp(mem.base() + dst_addr, expected.data(), expected.size()) == 0);

    // Cached src -> uncached dst (non-overlapping physical addresses).
    const u32 dst_uncached = 0xC0400000u;
    ctx.gpr[3] = src_addr;
    ctx.gpr[4] = dst_uncached;
    ctx.gpr[5] = static_cast<u32>(blob.size());
    CHECK(sdk_hle::zlib_inflate_buffer_to_buffer(ctx, mem.base(), fallback));
    CHECK(fallback_count == 0);
    CHECK(ctx.gpr[3] == dst_uncached);
    CHECK(std::memcmp(mem.base() + dst_uncached, expected.data(), expected.size()) == 0);
  }

  SUBCASE("guard fallbacks: bad sizes, out of MEM1, physical overlap, corrupt data") {
    auto expect_fallback = [&](u32 s, u32 d, u32 sz) {
      const int before = fallback_count;
      ppc::Context ctx{};
      ctx.gpr[3] = s;
      ctx.gpr[4] = d;
      ctx.gpr[5] = sz;
      CHECK_FALSE(sdk_hle::zlib_inflate_buffer_to_buffer(ctx, mem.base(), fallback));
      CHECK(fallback_count == before + 1);
      CHECK(ctx.gpr[3] == 0xCAFEBABEu);
    };

    // src_size <= 8 or > MEM1
    expect_fallback(src_addr, dst_addr, 0);
    expect_fallback(src_addr, dst_addr, 8);
    expect_fallback(src_addr, dst_addr, ppc::MEM1_SIZE_GAMECUBE + 1);

    // src or dst outside MEM1
    expect_fallback(0x00100000u, dst_addr, static_cast<u32>(blob.size()));
    expect_fallback(0xCC000000u, dst_addr, static_cast<u32>(blob.size()));
    expect_fallback(src_addr, 0xE0000000u, static_cast<u32>(blob.size()));
    expect_fallback(src_addr, 0x80000000u + ppc::MEM1_SIZE_GAMECUBE - 16, static_cast<u32>(blob.size()));

    // Physical overlap (same view and cached/uncached aliasing)
    expect_fallback(src_addr, src_addr + 4, static_cast<u32>(blob.size()));
    expect_fallback(src_addr, 0xC0200010u, static_cast<u32>(blob.size()));
    expect_fallback(src_addr, src_addr - 1024, static_cast<u32>(blob.size()));

    // Header size == 0 -> fallback
    auto zero_hdr = blob;
    zero_hdr[0] = zero_hdr[1] = zero_hdr[2] = zero_hdr[3] = 0;
    const u32 bad_src = 0x80500000u;
    std::memcpy(mem.base() + bad_src, zero_hdr.data(), zero_hdr.size());
    expect_fallback(bad_src, dst_addr, static_cast<u32>(zero_hdr.size()));

    // Header understates actual uncompressed size -> fallback
    auto small_hdr = make_tpl_blob(z, 64);
    std::memcpy(mem.base() + bad_src, small_hdr.data(), small_hdr.size());
    expect_fallback(bad_src, dst_addr, static_cast<u32>(small_hdr.size()));

    // Corrupt Adler-32 checksum -> fallback
    auto bad_crc = make_tpl_blob(z, static_cast<u32>(expected.size()));
    bad_crc.back() ^= 0xFFu;
    std::memcpy(mem.base() + bad_src, bad_crc.data(), bad_crc.size());
    expect_fallback(bad_src, dst_addr, static_cast<u32>(bad_crc.size()));
  }
}

// ============================================================================
// sdk_hle::convert_path_to_entrynum (O(1) FST index) tests
// ============================================================================

TEST_CASE("sdk_hle FST index: flat 10,000-file root matches linear scan 100%") {
  GuestFstHarness h;
  FstBuilder fst;
  std::vector<std::string> names;
  names.reserve(10000);
  for (int i = 0; i < 10000; ++i) {
    std::string name = "asset_" + std::to_string(i) + (i % 2 == 0 ? ".tpl" : ".bin");
    fst.add_file(name);
    names.push_back(std::move(name));
  }
  fst.finish();
  h.load_fst(fst);
  GuestFstHarness::g_fallback_calls = 0;

  // Verify every single file (exact case, uppercase, leading slash, ./ prefix).
  for (int i = 0; i < 10000; ++i) {
    const u32 expected = static_cast<u32>(i + 1);
    CHECK(h.lookup_indexed(names[i]) == expected);
    if (i % 250 == 0 || i == 9999) {
      std::string upper = names[i];
      for (char& c : upper) {
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
      }
      CHECK(h.lookup_indexed("/" + upper) == expected);
      CHECK(h.lookup_indexed("./" + upper) == expected);
      CHECK(h.lookup_indexed(names[i]) == h.lookup_linear(names[i]));
    }
  }

  // Misses & trailing slash on a file.
  for (int i = 0; i < 200; ++i) {
    const std::string miss = "missing_" + std::to_string(i) + ".tpl";
    CHECK(h.lookup_indexed(miss) == 0xFFFFFFFFu);
  }
  CHECK(h.lookup_indexed("asset_0.tpl/") == 0xFFFFFFFFu);
  CHECK(h.lookup_indexed("/") == 0u);
  CHECK(h.lookup_indexed("///") == 0u);
  CHECK(h.lookup_indexed("") == 0u);
  CHECK(h.lookup_indexed(".") == 0u);
  CHECK(h.lookup_indexed("..") == 0u);
  CHECK(GuestFstHarness::g_fallback_calls == 0);
}

TEST_CASE("sdk_hle FST index: nested dirs, relative paths, '.', '..', slashes, duplicates") {
  GuestFstHarness h;
  FstBuilder fst;
  const u32 f_root = fst.add_file("RootFile.dat");
  const u32 d_alpha = fst.begin_dir("Alpha", 0);
  const u32 f_alpha_a = fst.add_file("shared.bin");
  const u32 d_empty = fst.begin_dir("EmptyDir", d_alpha);
  fst.end_dir(d_empty);
  const u32 d_deep = fst.begin_dir("Deep", d_alpha);
  const u32 f_deep_leaf = fst.add_file("Leaf.TPL");
  const u32 f_dots = fst.add_file("...weird");
  const u32 f_dot2 = fst.add_file("..two");
  const u32 f_dot1 = fst.add_file(".one");
  fst.end_dir(d_deep);
  fst.end_dir(d_alpha);

  // Duplicate lowered names in root: file "clash" BEFORE dir "CLASH", and dir
  // "dirfirst" BEFORE file "DIRFIRST", plus two dirs with the same lowered name.
  const u32 f_clash = fst.add_file("clash");
  const u32 d_clash = fst.begin_dir("CLASH", 0);
  const u32 f_in_clash = fst.add_file("inside.txt");
  fst.end_dir(d_clash);

  const u32 d_dirfirst = fst.begin_dir("dirfirst", 0);
  const u32 f_in_df = fst.add_file("ok.txt");
  fst.end_dir(d_dirfirst);
  const u32 f_dirfirst_shadowed = fst.add_file("DIRFIRST");
  (void)f_dirfirst_shadowed;

  const u32 d_dup1 = fst.begin_dir("dup", 0);
  const u32 f_dup1 = fst.add_file("only_in_1.bin");
  fst.end_dir(d_dup1);
  const u32 d_dup2 = fst.begin_dir("DUP", 0);
  const u32 f_dup2 = fst.add_file("only_in_2.bin");
  (void)f_dup2;
  fst.end_dir(d_dup2);

  fst.finish();
  h.load_fst(fst);
  GuestFstHarness::g_fallback_calls = 0;

  auto check_both = [&](u32 cur_dir, const std::string& path, u32 expected) {
    h.set_current_directory(cur_dir);
    const u32 got_idx = h.lookup_indexed(path);
    const u32 got_lin = h.lookup_linear(path);
    CAPTURE(cur_dir);
    CAPTURE(path);
    CHECK(got_idx == expected);
    CHECK(got_idx == got_lin);
  };

  check_both(0, "", 0);
  check_both(0, "/", 0);
  check_both(0, "///", 0);
  check_both(0, ".", 0);
  check_both(0, "..", 0);
  check_both(0, "../", 0);
  check_both(0, "rootfile.dat", f_root);
  check_both(0, "/ALPHA/SHARED.BIN", f_alpha_a);
  check_both(0, "alpha/", d_alpha);
  check_both(0, "alpha/emptydir", d_empty);
  check_both(0, "alpha/emptydir/", d_empty);
  check_both(0, "alpha/emptydir/anything", 0xFFFFFFFFu);
  check_both(0, "alpha/deep/leaf.tpl", f_deep_leaf);
  check_both(0, "alpha/deep/...weird", f_dots);
  check_both(0, "alpha/deep/..two", f_dot2);
  check_both(0, "alpha/deep/.one", f_dot1);
  check_both(0, "alpha/deep/..", d_alpha);
  check_both(0, "alpha/deep/../..", 0);
  check_both(0, "alpha/deep/../../rootfile.dat", f_root);
  check_both(0, "alpha/./deep/./leaf.tpl", f_deep_leaf);
  // Consecutive slashes reset to root in GameCube SDK.
  check_both(d_deep, "alpha//rootfile.dat", 0xFFFFFFFFu);
  check_both(0, "alpha//rootfile.dat", f_root);
  check_both(d_deep, "//rootfile.dat", f_root);

  // Relative paths from nested current_directory.
  check_both(d_deep, "", d_deep);
  check_both(d_deep, ".", d_deep);
  check_both(d_deep, "..", d_alpha);
  check_both(d_deep, "../shared.bin", f_alpha_a);
  check_both(d_deep, "leaf.tpl", f_deep_leaf);
  check_both(d_deep, "../../clash/inside.txt", f_in_clash);

  // File vs directory precedence on duplicate names.
  check_both(0, "clash", f_clash);
  check_both(0, "CLASH", f_clash);
  check_both(0, "clash/", d_clash);
  check_both(0, "clash/inside.txt", f_in_clash);
  check_both(0, "dirfirst", d_dirfirst);
  check_both(0, "dirfirst/", d_dirfirst);
  check_both(0, "dirfirst/ok.txt", f_in_df);

  // First matching directory wins when two dirs share a lowered name.
  check_both(0, "dup", d_dup1);
  check_both(0, "dup/only_in_1.bin", f_dup1);
  check_both(0, "dup/only_in_2.bin", 0xFFFFFFFFu);

  CHECK(GuestFstHarness::g_fallback_calls == 0);
}

TEST_CASE("sdk_hle FST index: custom tolower_table, 0xFF EOF semantics, and cache invalidation") {
  GuestFstHarness h;
  FstBuilder fst;
  const std::string name_ff = std::string("hi") + static_cast<char>(0xFF) + "end";
  const u32 f_ff = fst.add_file(name_ff);
  const u32 f_a = fst.add_file("hiAend");
  const u32 f_b = fst.add_file("hibend");
  fst.finish();
  h.load_fst(fst);
  GuestFstHarness::g_fallback_calls = 0;

  SUBCASE("0xFF matches only 0xFF even when tolower_table maps another char to 0xFF") {
    // Map 'A' and 'a' to 0xFF in tolower_table: lower('a') == 255 != lower(0xFF) == -1.
    h.mem.base()[GuestFstHarness::kTolower + static_cast<u8>('A')] = 0xFFu;
    h.mem.base()[GuestFstHarness::kTolower + static_cast<u8>('a')] = 0xFFu;

    CHECK(h.lookup_indexed(name_ff) == f_ff);
    CHECK(h.lookup_indexed(name_ff) == h.lookup_linear(name_ff));
    CHECK(h.lookup_indexed("hiaend") == f_a);
    CHECK(h.lookup_indexed("hiaend") == h.lookup_linear("hiaend"));
    CHECK(h.lookup_indexed("hiAend") == f_a);
    CHECK(h.lookup_indexed("hibend") == f_b);
  }

  SUBCASE("single-byte change to tolower_table invalidates cache automatically") {
    // Initially 'b' != 'z'.
    CHECK(h.lookup_indexed("hizend") == 0xFFFFFFFFu);
    // Remap 'z' -> 'b' in tolower_table without calling invalidate_fst_cache().
    h.mem.base()[GuestFstHarness::kTolower + static_cast<u8>('z')] = static_cast<u8>('b');
    CHECK(h.lookup_indexed("hizend") == f_b);
    CHECK(h.lookup_indexed("hizend") == h.lookup_linear("hizend"));
  }

  SUBCASE("tolower_table aliasing '/' falls back cleanly to linear scan") {
    h.mem.base()[GuestFstHarness::kTolower + static_cast<u8>('b')] = static_cast<u8>('/');
    CHECK(h.lookup_indexed("hibend") == h.lookup_linear("hibend"));
    CHECK(h.lookup_indexed("hi/end") == h.lookup_linear("hi/end"));
  }

  SUBCASE("FST reload at same or different address invalidates cache automatically") {
    CHECK(h.lookup_indexed("hibend") == f_b);

    // Load a completely different FST at the same address.
    FstBuilder fst2;
    const u32 f_new = fst2.add_file("brand_new.tpl");
    fst2.finish();
    h.load_fst(fst2);
    CHECK(h.lookup_indexed("hibend") == 0xFFFFFFFFu);
    CHECK(h.lookup_indexed("brand_new.tpl") == f_new);

    // Load an empty FST (root only, num_entries == 1) at a new address.
    FstBuilder fst3;
    fst3.finish();
    h.load_fst(fst3, 0x80200000u, 0x80500000u);
    CHECK(h.lookup_indexed("/") == 0u);
    CHECK(h.lookup_indexed("brand_new.tpl") == 0xFFFFFFFFu);
  }

  CHECK(GuestFstHarness::g_fallback_calls == 0);
}

TEST_CASE("sdk_hle FST index: fallback guards for 8.3 mode, out-of-MEM1, and malformed FST") {
  GuestFstHarness h;
  FstBuilder fst;
  const u32 f_ok = fst.add_file("ok.bin");
  fst.finish();
  h.load_fst(fst);
  CHECK(h.lookup_indexed("ok.bin") == f_ok);

  SUBCASE("long_file_names == 0 delegates to original") {
    GuestFstHarness::g_fallback_calls = 0;
    h.set_long_file_names(0);
    CHECK(h.lookup_indexed("ok.bin") == GuestFstHarness::g_fallback_return);
    CHECK(GuestFstHarness::g_fallback_calls == 1);
  }

  SUBCASE("out-of-MEM1 path, unterminated path at end of MEM1, and out-of-MEM1 FST delegate to original") {
    GuestFstHarness::g_fallback_calls = 0;
    CHECK(h.lookup_addr_indexed(0x00001000u) == GuestFstHarness::g_fallback_return);
    CHECK(GuestFstHarness::g_fallback_calls == 1);

    // Unterminated string right at the end of MEM1 ("." and ".." and normal chars).
    const u32 end_of_mem1 = 0x80000000u + ppc::MEM1_SIZE_GAMECUBE;
    h.mem.base()[end_of_mem1 - 1] = '.';
    CHECK(h.lookup_addr_indexed(end_of_mem1 - 1) == GuestFstHarness::g_fallback_return);
    CHECK(GuestFstHarness::g_fallback_calls == 2);

    h.mem.base()[end_of_mem1 - 2] = '.';
    h.mem.base()[end_of_mem1 - 1] = '.';
    CHECK(h.lookup_addr_indexed(end_of_mem1 - 2) == GuestFstHarness::g_fallback_return);
    CHECK(GuestFstHarness::g_fallback_calls == 3);

    h.mem.base()[end_of_mem1 - 3] = 'a';
    h.mem.base()[end_of_mem1 - 2] = 'b';
    h.mem.base()[end_of_mem1 - 1] = 'c';
    CHECK(h.lookup_addr_indexed(end_of_mem1 - 3) == GuestFstHarness::g_fallback_return);
    CHECK(GuestFstHarness::g_fallback_calls == 4);

    // Out-of-MEM1 FST pointers.
    h.set_fst_start(0xCC000000u);
    CHECK(h.lookup_indexed("ok.bin") == GuestFstHarness::g_fallback_return);
    CHECK(GuestFstHarness::g_fallback_calls == 5);
  }

  SUBCASE("malformed FST falls back cleanly without crashing") {
    // Entry with '/' inside its FST name.
    FstBuilder bad_slash;
    bad_slash.add_file("a/b");
    bad_slash.finish();
    h.load_fst(bad_slash, 0x80120000u, 0x80420000u);
    CHECK(h.lookup_indexed("a/b") == h.lookup_linear("a/b"));

    // Corrupt num_entries == 0.
    write_be32_mem(h.mem.base(), 0x80120000u + 8, 0);
    CHECK(h.lookup_indexed("anything") == 0xFFFFFFFFu);

    // Corrupt sub_end out of range (sub_end > num_entries).
    FstBuilder bad_tree;
    const u32 d = bad_tree.begin_dir("sub", 0);
    bad_tree.add_file("child");
    bad_tree.end_dir(d);
    bad_tree.finish();
    bad_tree.entries[d].w2 = 999999u;
    h.load_fst(bad_tree, 0x80130000u, 0x80430000u);
    // Must not crash or misindex; falls back to linear which hits out-of-MEM1 -> original.
    GuestFstHarness::g_fallback_calls = 0;
    (void)h.lookup_indexed("sub/child");
    // Looking up "sub" itself still succeeds via linear fallback.
    CHECK(h.lookup_indexed("sub") == d);
  }
}
