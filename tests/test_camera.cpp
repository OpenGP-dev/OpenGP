// SPDX-License-Identifier: GPL-3.0-or-later
//
// The camera (camera/namcam.h, camera/jpeg.h) and the media board's network
// it answers on (triforce/network.h).

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

#include "camera/exposure.h"
#include "camera/jpeg.h"
#include "camera/namcam.h"
#include "test_temp.h"
#include "triforce/network.h"

#ifdef OPENGP_HAVE_WEBCAM
#include <SDL3/SDL.h>
#include "camera/webcam.h"
#endif

#ifdef OPENGP_HAVE_VIDEO
#include "video/renderer.h"
#endif

using namespace gekko;

namespace {

u16 be16(const u8* p) { return static_cast<u16>((p[0] << 8) | p[1]); }

// The JPEG's segments in order (marker bytes), up to the scan.
std::vector<u8> segments(const std::vector<u8>& jpeg, u16* width, u16* height) {
  std::vector<u8> markers;
  std::size_t i = 2;
  while (i + 4 <= jpeg.size() && jpeg[i] == 0xFF) {
    const u8 m = jpeg[i + 1];
    markers.push_back(m);
    if (m == 0xC0) *height = be16(&jpeg[i + 5]), *width = be16(&jpeg[i + 7]);
    if (m == 0xDA) break;
    i += 2 + be16(&jpeg[i + 2]);
  }
  return markers;
}

// Media board memory for the network: one buffer at 0x1000.
struct Board {
  std::vector<u8> memory = std::vector<u8>(0x10000);
  triforce::Network net{[this](u32 a) {
    return a >= 0x1000 && a < 0x1000 + memory.size() ? std::span<u8>(memory).subspan(a - 0x1000) : std::span<u8>();
  }};
  u8* at(u32 a) { return &memory[a - 0x1000]; }
  u32 run(u16 command, std::initializer_list<u32> params) {
    const std::vector<u32> p(params);
    return net.execute(command, p);
  }
  void put_address(u32 a, u32 ip, u16 port) {
    u8* p = at(a);
    std::memset(p, 0, 16);
    p[1] = 2, p[2] = static_cast<u8>(port >> 8), p[3] = static_cast<u8>(port);
    p[4] = static_cast<u8>(ip >> 24), p[5] = static_cast<u8>(ip >> 16), p[6] = static_cast<u8>(ip >> 8), p[7] = static_cast<u8>(ip);
  }
};

constexpr u32 kError = 0xFFFFFFFF;

}  // namespace

TEST_CASE("the JPEG is baseline 4:2:0 with one table per segment") {
  std::vector<u8> rgb(camera::kPictureSize);
  camera::TestPattern().picture(rgb.data());
  const std::vector<u8> jpeg = camera::encode_jpeg(rgb.data(), camera::kWidth, camera::kHeight);
  REQUIRE(jpeg.size() > 1000);
  CHECK(jpeg.size() < 0x80000);  // the game's buffer
  CHECK(jpeg[0] == 0xFF);
  CHECK(jpeg[1] == 0xD8);
  CHECK(jpeg[jpeg.size() - 2] == 0xFF);  // the game checks the last two bytes
  CHECK(jpeg[jpeg.size() - 1] == 0xD9);
  u16 w = 0, h = 0;
  const std::vector<u8> expected = {0xE0, 0xDB, 0xDB, 0xC0, 0xC4, 0xC4, 0xC4, 0xC4, 0xDA};
  CHECK(segments(jpeg, &w, &h) == expected);
  CHECK(w == 320);
  CHECK(h == 240);
  if (const char* out = std::getenv("OPENGP_TEST_JPEG")) {  // for checking with another decoder
    std::ofstream(out, std::ios::binary).write(reinterpret_cast<const char*>(jpeg.data()), static_cast<std::streamsize>(jpeg.size()));
  }
}

TEST_CASE("ipv4 addresses") {
  u32 ip = 0;
  CHECK(triforce::parse_ipv4("192.168.29.104", &ip));
  CHECK(ip == 0xC0A81D68);
  CHECK(triforce::ipv4_string(ip) == "192.168.29.104");
  CHECK_FALSE(triforce::parse_ipv4("192.168.29", &ip));
  CHECK_FALSE(triforce::parse_ipv4("192.168.29.256", &ip));
  CHECK_FALSE(triforce::parse_ipv4("192.168.29.1x", &ip));
}

TEST_CASE("the game fetches a photo from the camera") {
  Board b;
  camera::attach(b.net, std::make_shared<camera::TestPattern>());

  const u32 fd = b.run(triforce::NET_SOCKET, {2, 1, 0});
  REQUIRE(fd >= 1);
  REQUIRE(fd < 64);
  b.put_address(0x1000, 0xC0A81D69, 80);  // PCB ID 2's camera
  CHECK(b.run(triforce::NET_CONNECT, {fd, 0x1000, 16}) == 0);

  // Nothing to read before the request.
  u8* set = b.at(0x1100);
  std::memset(set, 0, 32);
  set[fd / 8] = static_cast<u8>(1 << (fd % 8));
  CHECK(b.run(triforce::NET_SELECT, {256, 0x1100, 0, 0, 0x1200}) == 0);
  CHECK(set[fd / 8] == 0);

  const char request[] = "GET /img.jpg HTTP/1.0\r\n\r\n";
  std::memcpy(b.at(0x2000), request, sizeof(request) - 1);
  CHECK(b.run(triforce::NET_SEND, {fd, 0x2000, sizeof(request) - 1}) == sizeof(request) - 1);

  std::string reply;
  for (int reads = 0; reads < 100; ++reads) {
    set[fd / 8] = static_cast<u8>(1 << (fd % 8));
    REQUIRE(b.run(triforce::NET_SELECT, {256, 0x1100, 0, 0, 0x1200}) == 1);
    const u32 n = b.run(triforce::NET_RECV, {fd, 0x3000, 0x1000});
    REQUIRE(n != kError);
    if (n == 0) break;
    reply.append(reinterpret_cast<const char*>(b.at(0x3000)), n);
  }
  CHECK(reply.starts_with("HTTP/1.0 200 OK\r\n"));
  const std::size_t body = reply.find("\r\n\r\n");
  REQUIRE(body != std::string::npos);
  CHECK(static_cast<u8>(reply[body + 4]) == 0xFF);
  CHECK(static_cast<u8>(reply[body + 5]) == 0xD8);
  CHECK(static_cast<u8>(reply[reply.size() - 2]) == 0xFF);
  CHECK(static_cast<u8>(reply[reply.size() - 1]) == 0xD9);
  CHECK(b.run(triforce::NET_CLOSESOCKET, {fd}) == 0);
  CHECK_FALSE(b.net.linked());  // the camera is not another cabinet
}

TEST_CASE("connections without a route are refused") {
  Board b;
  const u32 fd = b.run(triforce::NET_SOCKET, {2, 1, 0});
  b.put_address(0x1000, 0xC0A81D97, 5008);  // another cabinet
  CHECK(b.run(triforce::NET_CONNECT, {fd, 0x1000, 16}) == kError);
  CHECK(b.run(triforce::NET_GET_LAST_ERROR, {fd}) == triforce::SSC_ECONNREFUSED);
  CHECK(b.run(triforce::NET_CLOSESOCKET, {fd}) == 0);
  CHECK(b.run(triforce::NET_CLOSESOCKET, {fd}) == kError);
  CHECK_FALSE(b.net.linked());
}

TEST_CASE("host sockets: a routed connection to a listening socket") {
  Board b;
  // A server socket, bound on the loopback interface.
  const u32 server = b.run(triforce::NET_SOCKET, {2, 1, 0});
  u16 port = 0;
  for (u16 p = 47100; p < 47200 && !port; ++p) {
    b.put_address(0x1000, 0, p);
    if (b.run(triforce::NET_BIND, {server, 0x1000, 16}) == 0) port = p;
  }
  REQUIRE(port != 0);
  CHECK(b.run(triforce::NET_LISTEN, {server, 5}) == 0);
  CHECK(b.run(triforce::NET_ACCEPT, {server, 0x1400, 0x1410}) == kError);  // nobody yet
  CHECK(b.run(triforce::NET_GET_LAST_ERROR, {server}) == triforce::SSC_EWOULDBLOCK);
  CHECK_FALSE(b.net.linked());

  // Another board (another cabinet) connecting to this one's address, routed
  // to the server.
  Board other;
  other.net.add_route({0xC0A81D97, 5000}, {0x7F000001, port});
  const u32 client = other.run(triforce::NET_SOCKET, {2, 1, 0});
  other.run(triforce::NET_SET_TIMEOUTS, {client, 2000, 2000, 2000});
  other.put_address(0x1000, 0xC0A81D97, 5000);
  REQUIRE(other.run(triforce::NET_CONNECT, {client, 0x1000, 16}) == 0);
  CHECK(other.net.linked());  // it connected to a cabinet
  CHECK_FALSE(b.net.linked());

  u32 accepted = kError;
  for (int tries = 0; tries < 200 && accepted == kError; ++tries) {
    std::memset(b.at(0x1410), 0, 4);
    b.at(0x1410)[0] = 16;
    accepted = b.run(triforce::NET_ACCEPT, {server, 0x1400, 0x1410});
  }
  REQUIRE(accepted != kError);
  CHECK(b.net.linked());  // a cabinet connected to it
  CHECK(b.at(0x1400)[1] == 2);  // AF_INET
  CHECK(b.at(0x1404)[0] == 127);

  std::memcpy(other.at(0x2000), "hello", 5);
  CHECK(other.run(triforce::NET_SEND, {client, 0x2000, 5}) == 5);
  u32 n = kError;
  for (int tries = 0; tries < 200 && n == kError; ++tries) {
    std::memset(b.at(0x1100), 0, 32);
    b.at(0x1100)[accepted / 8] = static_cast<u8>(1 << (accepted % 8));
    struct Timeout {
      u8 bytes[8] = {0, 0, 0, 0, 0x10, 0x27, 0, 0};  // 10 ms (little endian)
    } t;
    std::memcpy(b.at(0x1200), t.bytes, 8);
    if (b.run(triforce::NET_SELECT, {64, 0x1100, 0, 0, 0x1200}) == 1) n = b.run(triforce::NET_RECV, {accepted, 0x3000, 64});
  }
  REQUIRE(n == 5);
  CHECK(std::memcmp(b.at(0x3000), "hello", 5) == 0);
  CHECK(other.run(triforce::NET_CLOSESOCKET, {client}) == 0);
  for (u32 fd : {accepted, server}) CHECK(b.run(triforce::NET_CLOSESOCKET, {fd}) == 0);
  // Linked for the rest of the run, even with the connections closed.
  CHECK(b.net.linked());
  CHECK(other.net.linked());
}

TEST_CASE("InetAddr answers in network byte order") {
  Board b;
  std::memcpy(b.at(0x1000), "192.168.29.104", 15);
  const u32 r = b.run(triforce::NET_INET_ADDR, {0x1000, 14});
  u8 bytes[4];
  bytes[0] = static_cast<u8>(r), bytes[1] = static_cast<u8>(r >> 8), bytes[2] = static_cast<u8>(r >> 16), bytes[3] = static_cast<u8>(r >> 24);
  // Stored little endian in the reply, the bytes are the address in order.
  CHECK(bytes[0] == 192);
  CHECK(bytes[1] == 168);
  CHECK(bytes[2] == 29);
  CHECK(bytes[3] == 104);
}

// ---- A webcam's warm-up and brightness ----

TEST_CASE("a webcam's frames show once their brightness is steady") {
  using namespace std::chrono_literals;
  camera::Warmup w;
  w.start();
  const auto t0 = camera::Warmup::Clock::now();  // the first frame
  // Bright, then dark while the exposure adjusts: not yet.
  CHECK_FALSE(w.frame(34, t0));
  CHECK_FALSE(w.frame(7, t0 + 33ms));
  CHECK_FALSE(w.frame(40, t0 + 66ms));
  CHECK_FALSE(w.frame(90, t0 + 100ms));
  // Steady, but too soon after the first frame.
  CHECK_FALSE(w.frame(91, t0 + 133ms));
  CHECK_FALSE(w.frame(92, t0 + 166ms));
  CHECK_FALSE(w.frame(91, t0 + 200ms));
  CHECK_FALSE(w.frame(92, t0 + 233ms));
  // Steady and old enough.
  CHECK(w.frame(91, t0 + 266ms));
  CHECK(w.frame(10, t0 + 300ms));  // and from then on, whatever the picture
}

TEST_CASE("a webcam that never settles shows two seconds after its first frame") {
  using namespace std::chrono_literals;
  camera::Warmup w;
  w.start();
  const auto t0 = camera::Warmup::Clock::now() + 5s;  // opening it took a while
  CHECK_FALSE(w.frame(10, t0));
  CHECK_FALSE(w.frame(60, t0 + 1500ms));
  CHECK(w.frame(110, t0 + 2s));
}

TEST_CASE("mean brightness") {
  std::vector<u8> rgb(320 * 240 * 3, 200);
  CHECK(camera::mean_brightness(rgb.data(), 320 * 240) == doctest::Approx(200.0));
  std::fill(rgb.begin(), rgb.end(), u8{0});
  CHECK(camera::mean_brightness(rgb.data(), 320 * 240) == doctest::Approx(0.0));
}

TEST_CASE("a dim picture is brightened, gradually, and a bright one is left alone") {
  constexpr std::size_t kPixels = 320 * 240;
  camera::AutoGain gain;
  std::vector<u8> rgb(kPixels * 3, 20);
  // The first frame takes the gain it needs at once: 100 / 20 = 5.
  CHECK(gain.apply(rgb.data(), kPixels, 20) == doctest::Approx(5.0));
  CHECK(rgb[0] == 100);
  // Very dark: at most 6 times, approached gradually.
  std::fill(rgb.begin(), rgb.end(), u8{2});
  const double g = gain.apply(rgb.data(), kPixels, 2);
  CHECK(g > 5.0);
  CHECK(g < 6.0);
  // Bright enough: unchanged once the gain has come down.
  camera::AutoGain fresh;
  std::fill(rgb.begin(), rgb.end(), u8{150});
  CHECK(fresh.apply(rgb.data(), kPixels, 150) == doctest::Approx(1.0));
  CHECK(rgb[0] == 150);
}

// ---- Baseline JPEG decode parity ----

namespace {

// Minimal baseline 4:2:0 JPEG decoder used to verify encode_jpeg() produces
// valid bitstreams that decode cleanly back to the input RGB picture.
bool decode_baseline_jpeg_420(const std::vector<u8>& jpeg, int* out_w, int* out_h, std::vector<u8>* out_rgb) {
  if (jpeg.size() < 4 || jpeg[0] != 0xFF || jpeg[1] != 0xD8) return false;
  static constexpr std::array<u8, 64> kZigzag = {
      0,  1,  8,  16, 9,  2,  3,  10, 17, 24, 32, 25, 18, 11, 4,  5,  12, 19, 26, 33, 40, 48,
      41, 34, 27, 20, 13, 6,  7,  14, 21, 28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23,
      30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63};

  std::array<std::array<int, 64>, 2> quant{};
  struct Huff {
    std::array<int, 17> max_code{};
    std::array<int, 17> val_offset{};
    std::vector<u8> symbols;
  };
  std::array<Huff, 4> huff{};  // 0: DC0, 1: DC1, 2: AC0, 3: AC1
  int width = 0, height = 0;

  std::size_t pos = 2;
  bool found_sos = false;
  while (pos + 4 <= jpeg.size() && jpeg[pos] == 0xFF) {
    const u8 m = jpeg[pos + 1];
    const u16 seg_len = be16(&jpeg[pos + 2]);
    if (seg_len < 2 || pos + 2 + seg_len > jpeg.size()) return false;
    const u8* seg = &jpeg[pos + 4];
    const std::size_t data_len = seg_len - 2;
    if (m == 0xDB) {
      if (data_len != 65 || seg[0] > 1) return false;
      for (int k = 0; k < 64; ++k) quant[seg[0]][kZigzag[k]] = seg[1 + k];
    } else if (m == 0xC0) {
      if (data_len < 6 || seg[0] != 8) return false;
      height = be16(seg + 1);
      width = be16(seg + 3);
    } else if (m == 0xC4) {
      if (data_len < 17) return false;
      const u8 cls = seg[0] >> 4, id = seg[0] & 0x0F;
      if (cls > 1 || id > 1) return false;
      Huff& h = huff[cls * 2 + id];
      int code = 0, offset = 0;
      for (int len = 1; len <= 16; ++len) {
        const int count = seg[len];
        h.val_offset[len] = offset - code;
        code += count;
        h.max_code[len] = code - 1;
        offset += count;
        code <<= 1;
      }
      if (17 + static_cast<std::size_t>(offset) != data_len) return false;
      h.symbols.assign(seg + 17, seg + 17 + offset);
    } else if (m == 0xDA) {
      pos += 2 + seg_len;
      found_sos = true;
      break;
    }
    pos += 2 + seg_len;
  }
  if (!found_sos || width <= 0 || height <= 0) return false;

  u32 bit_buf = 0;
  int bit_cnt = 0;
  bool bad = false;
  auto get_bit = [&]() -> int {
    if (bit_cnt == 0) {
      if (pos >= jpeg.size()) { bad = true; return 0; }
      u8 b = jpeg[pos++];
      if (b == 0xFF) {
        if (pos >= jpeg.size() || jpeg[pos] != 0x00) { bad = true; return 0; }
        ++pos;
      }
      bit_buf = b;
      bit_cnt = 8;
    }
    --bit_cnt;
    return static_cast<int>((bit_buf >> bit_cnt) & 1u);
  };
  auto get_bits = [&](int n) -> int {
    int v = 0;
    for (int i = 0; i < n; ++i) v = (v << 1) | get_bit();
    return v;
  };
  auto decode_huff = [&](const Huff& h) -> int {
    int code = 0;
    for (int len = 1; len <= 16; ++len) {
      code = (code << 1) | get_bit();
      if (bad) return -1;
      if (code <= h.max_code[len]) return h.symbols[static_cast<std::size_t>(code + h.val_offset[len])];
    }
    bad = true;
    return -1;
  };
  auto extend = [](int v, int n) -> int { return n == 0 ? 0 : (v < (1 << (n - 1)) ? v - (1 << n) + 1 : v); };

  // Precompute cosine table for reference IDCT.
  constexpr double kPi = 3.14159265358979323846;
  double cos_t[8][8];
  for (int x = 0; x < 8; ++x)
    for (int u = 0; u < 8; ++u)
      cos_t[x][u] = (u == 0 ? std::sqrt(0.5) : 1.0) * 0.5 * std::cos((2 * x + 1) * u * kPi / 16.0);

  auto decode_block = [&](const Huff& dc_h, const Huff& ac_h, const std::array<int, 64>& q, int& prev_dc,
                          std::array<float, 64>& out) -> bool {
    std::array<int, 64> coeff{};
    const int dc_cat = decode_huff(dc_h);
    if (bad || dc_cat < 0 || dc_cat > 11) return false;
    prev_dc += extend(get_bits(dc_cat), dc_cat);
    coeff[0] = prev_dc * q[0];
    for (int k = 1; k < 64;) {
      const int rs = decode_huff(ac_h);
      if (bad || rs < 0) return false;
      if (rs == 0x00) break;
      const int run = rs >> 4, cat = rs & 0x0F;
      if (rs == 0xF0) { k += 16; continue; }
      k += run;
      if (k >= 64) return false;
      coeff[kZigzag[k]] = extend(get_bits(cat), cat) * q[kZigzag[k]];
      ++k;
    }
    double tmp[64];
    for (int y = 0; y < 8; ++y)
      for (int x = 0; x < 8; ++x) {
        double s = 0;
        for (int u = 0; u < 8; ++u) s += coeff[y * 8 + u] * cos_t[x][u];
        tmp[y * 8 + x] = s;
      }
    for (int x = 0; x < 8; ++x)
      for (int y = 0; y < 8; ++y) {
        double s = 0;
        for (int v = 0; v < 8; ++v) s += tmp[v * 8 + x] * cos_t[y][v];
        out[y * 8 + x] = static_cast<float>(s + 128.0);
      }
    return !bad;
  };

  *out_w = width;
  *out_h = height;
  out_rgb->assign(static_cast<std::size_t>(width) * height * 3, 0);
  int dc_y = 0, dc_cb = 0, dc_cr = 0;
  std::array<float, 64> yb[4], cb, cr;
  for (int my = 0; my < height; my += 16) {
    for (int mx = 0; mx < width; mx += 16) {
      for (int b = 0; b < 4; ++b)
        if (!decode_block(huff[0], huff[2], quant[0], dc_y, yb[b])) return false;
      if (!decode_block(huff[1], huff[3], quant[1], dc_cb, cb)) return false;
      if (!decode_block(huff[1], huff[3], quant[1], dc_cr, cr)) return false;
      for (int y = 0; y < 16 && my + y < height; ++y) {
        for (int x = 0; x < 16 && mx + x < width; ++x) {
          const float Y = yb[(y >> 3) * 2 + (x >> 3)][(y & 7) * 8 + (x & 7)];
          const float Cb = cb[(y >> 1) * 8 + (x >> 1)] - 128.0f;
          const float Cr = cr[(y >> 1) * 8 + (x >> 1)] - 128.0f;
          u8* dst = &(*out_rgb)[(static_cast<std::size_t>(my + y) * width + mx + x) * 3];
          dst[0] = static_cast<u8>(std::clamp(static_cast<int>(std::lround(Y + 1.402f * Cr)), 0, 255));
          dst[1] = static_cast<u8>(std::clamp(static_cast<int>(std::lround(Y - 0.344136f * Cb - 0.714136f * Cr)), 0, 255));
          dst[2] = static_cast<u8>(std::clamp(static_cast<int>(std::lround(Y + 1.772f * Cb)), 0, 255));
        }
      }
    }
  }
  return pos + 2 == jpeg.size() && jpeg[pos] == 0xFF && jpeg[pos + 1] == 0xD9;
}

double psnr_rgb(const u8* a, const u8* b, std::size_t n) {
  double mse = 0.0;
  for (std::size_t i = 0; i < n; ++i) {
    const double d = static_cast<double>(a[i]) - static_cast<double>(b[i]);
    mse += d * d;
  }
  mse /= static_cast<double>(n);
  return mse == 0.0 ? 99.0 : 10.0 * std::log10(255.0 * 255.0 / mse);
}

}  // namespace

TEST_CASE("encode_jpeg decodes cleanly with high PSNR across sizes and qualities") {
  auto make_img = [](int w, int h) {
    std::vector<u8> rgb(static_cast<std::size_t>(w) * h * 3);
    for (int y = 0; y < h; ++y)
      for (int x = 0; x < w; ++x) {
        const std::size_t i = (static_cast<std::size_t>(y) * w + x) * 3;
        rgb[i + 0] = static_cast<u8>(std::clamp(static_cast<int>(128 + 100 * std::sin(x * 0.09 + y * 0.05)), 0, 255));
        rgb[i + 1] = static_cast<u8>(std::clamp(static_cast<int>(128 + 90 * std::cos(y * 0.08 - x * 0.04)), 0, 255));
        rgb[i + 2] = static_cast<u8>(std::clamp(static_cast<int>(128 + 80 * std::sin((x + y) * 0.06)), 0, 255));
      }
    return rgb;
  };

  for (int quality : {15, 85, 100}) {
    CAPTURE(quality);
    const auto rgb = make_img(320, 240);
    const auto jpeg = camera::encode_jpeg(rgb.data(), 320, 240, quality);
    int w = 0, h = 0;
    std::vector<u8> decoded;
    REQUIRE(decode_baseline_jpeg_420(jpeg, &w, &h, &decoded));
    CHECK(w == 320);
    CHECK(h == 240);
    const double p = psnr_rgb(rgb.data(), decoded.data(), rgb.size());
    CHECK(p > (quality >= 85 ? 36.0 : 28.0));
  }

  // Non-multiple-of-16 dimensions exercise edge repetition in MCU assembly.
  const auto odd = make_img(37, 29);
  const auto odd_jpg = camera::encode_jpeg(odd.data(), 37, 29, 90);
  int ow = 0, oh = 0;
  std::vector<u8> odd_dec;
  REQUIRE(decode_baseline_jpeg_420(odd_jpg, &ow, &oh, &odd_dec));
  CHECK(ow == 37);
  CHECK(oh == 29);
  CHECK(psnr_rgb(odd.data(), odd_dec.data(), odd.size()) > 36.0);
}

#ifdef OPENGP_HAVE_WEBCAM
namespace {

void ref_crop_and_scale_rgb(const SDL_Surface* frame, u8* out) {
  const int w = frame->w, h = frame->h;
  int cw = w, ch = h;
  if (w * 3 > h * 4) cw = h * 4 / 3;
  else ch = w * 3 / 4;
  const int x0 = (w - cw) / 2, y0 = (h - ch) / 2;
  const auto* pixels = static_cast<const u8*>(frame->pixels);
  for (int oy = 0; oy < camera::kHeight; ++oy) {
    const int sy0 = y0 + oy * ch / camera::kHeight, sy1 = std::max(sy0 + 1, y0 + (oy + 1) * ch / camera::kHeight);
    for (int ox = 0; ox < camera::kWidth; ++ox) {
      const int sx0 = x0 + ox * cw / camera::kWidth, sx1 = std::max(sx0 + 1, x0 + (ox + 1) * cw / camera::kWidth);
      unsigned sum[3] = {0, 0, 0};
      for (int sy = sy0; sy < sy1; ++sy) {
        const u8* p = pixels + static_cast<std::size_t>(sy) * frame->pitch + static_cast<std::size_t>(sx0) * 3;
        for (int sx = sx0; sx < sx1; ++sx, p += 3) sum[0] += p[0], sum[1] += p[1], sum[2] += p[2];
      }
      const unsigned n = static_cast<unsigned>((sy1 - sy0) * (sx1 - sx0));
      u8* o = out + (static_cast<std::size_t>(oy) * camera::kWidth + ox) * 3;
      for (int c = 0; c < 3; ++c) o[c] = static_cast<u8>(sum[c] / n);
    }
  }
}

void ref_convert_surface(SDL_Surface* frame, u8* out) {
  SDL_Surface* rgb = SDL_ConvertSurface(frame, SDL_PIXELFORMAT_RGB24);
  REQUIRE(rgb != nullptr);
  ref_crop_and_scale_rgb(rgb, out);
  SDL_DestroySurface(rgb);
}

SDL_Surface* make_nv_surface(int w, int h, SDL_PixelFormat fmt, SDL_Colorspace cs) {
  SDL_Surface* s = SDL_CreateSurface(w, h, fmt);
  REQUIRE(s != nullptr);
  SDL_SetSurfaceColorspace(s, cs);
  auto* y = static_cast<u8*>(s->pixels);
  u8* uv = y + static_cast<std::size_t>(s->pitch) * h;
  const bool swap = fmt == SDL_PIXELFORMAT_NV21;
  // Keep Y/U/V inside valid video gamut so SDL3's reference converter does not
  // underflow its clamped BT.709 lookup table on out-of-gamut dark corners.
  for (int r = 0; r < h; ++r)
    for (int c = 0; c < w; ++c) y[r * s->pitch + c] = static_cast<u8>(48 + ((r * 160 / h + c * 160 / w) / 2));
  for (int r = 0; r < h / 2; ++r)
    for (int c = 0; c < w / 2; ++c) {
      uv[r * s->pitch + c * 2 + (swap ? 1 : 0)] = static_cast<u8>(96 + (c * 64) / (w / 2));
      uv[r * s->pitch + c * 2 + (swap ? 0 : 1)] = static_cast<u8>(96 + (r * 64) / (h / 2));
    }
  return s;
}

SDL_Surface* make_packed_yuv_surface(int w, int h, SDL_PixelFormat fmt, SDL_Colorspace cs) {
  SDL_Surface* s = SDL_CreateSurface(w, h, fmt);
  REQUIRE(s != nullptr);
  SDL_SetSurfaceColorspace(s, cs);
  auto* p = static_cast<u8*>(s->pixels);
  for (int r = 0; r < h; ++r) {
    u8* row = p + static_cast<std::size_t>(r) * s->pitch;
    for (int c = 0; c < w; c += 2) {
      const u8 y0 = static_cast<u8>(48 + ((r * 160 / h + c * 160 / w) / 2));
      const u8 y1 = static_cast<u8>(48 + ((r * 160 / h + (c + 1) * 160 / w) / 2));
      const u8 u = static_cast<u8>(96 + (c * 64) / w);
      const u8 v = static_cast<u8>(96 + (r * 64) / h);
      if (fmt == SDL_PIXELFORMAT_YUY2) row[c * 2 + 0] = y0, row[c * 2 + 1] = u, row[c * 2 + 2] = y1, row[c * 2 + 3] = v;
      else if (fmt == SDL_PIXELFORMAT_UYVY) row[c * 2 + 0] = u, row[c * 2 + 1] = y0, row[c * 2 + 2] = v, row[c * 2 + 3] = y1;
      else row[c * 2 + 0] = y0, row[c * 2 + 1] = v, row[c * 2 + 2] = y1, row[c * 2 + 3] = u;
    }
  }
  return s;
}

}  // namespace

TEST_CASE("webcam direct NV12/YUY2 crop+scale matches SDL_ConvertSurface reference") {
  std::vector<u8> got(camera::kPictureSize), want(camera::kPictureSize);

  const SDL_Colorspace spaces[] = {SDL_COLORSPACE_BT601_LIMITED, SDL_COLORSPACE_JPEG,
                                   SDL_COLORSPACE_BT709_LIMITED, SDL_COLORSPACE_BT709_FULL};
  for (SDL_Colorspace cs : spaces) {
    CAPTURE(cs);
    const std::pair<int, int> sizes[] = {{640, 480}, {1920, 1080}};
    for (SDL_PixelFormat fmt : {SDL_PIXELFORMAT_NV12, SDL_PIXELFORMAT_NV21}) {
      for (const auto& [w, h] : sizes) {
        SDL_Surface* s = make_nv_surface(w, h, fmt, cs);
        REQUIRE(camera::Webcam::convert_frame(s, got.data()));
        ref_convert_surface(s, want.data());
        SDL_DestroySurface(s);
        int max_diff = 0;
        for (std::size_t i = 0; i < got.size(); ++i)
          max_diff = std::max(max_diff, std::abs(static_cast<int>(got[i]) - static_cast<int>(want[i])));
        CHECK(max_diff <= 3);
        CHECK(psnr_rgb(got.data(), want.data(), got.size()) > 48.0);
      }
    }
    for (SDL_PixelFormat fmt : {SDL_PIXELFORMAT_YUY2, SDL_PIXELFORMAT_UYVY, SDL_PIXELFORMAT_YVYU}) {
      SDL_Surface* s = make_packed_yuv_surface(1920, 1080, fmt, cs);
      REQUIRE(camera::Webcam::convert_frame(s, got.data()));
      ref_convert_surface(s, want.data());
      SDL_DestroySurface(s);
      int max_diff = 0;
      for (std::size_t i = 0; i < got.size(); ++i)
        max_diff = std::max(max_diff, std::abs(static_cast<int>(got[i]) - static_cast<int>(want[i])));
      CHECK(max_diff <= 3);
      CHECK(psnr_rgb(got.data(), want.data(), got.size()) > 48.0);
    }
  }

  // RGB24 fast path and exotic RGBA32 fallback match reference bit-for-bit.
  for (SDL_PixelFormat fmt : {SDL_PIXELFORMAT_RGB24, SDL_PIXELFORMAT_RGBA32}) {
    SDL_Surface* s = SDL_CreateSurface(640, 360, fmt);
    REQUIRE(s != nullptr);
    auto* p = static_cast<u8*>(s->pixels);
    for (int y = 0; y < s->h; ++y)
      for (int x = 0; x < s->pitch; ++x) p[y * s->pitch + x] = static_cast<u8>((x * 7 + y * 13) & 0xFF);
    REQUIRE(camera::Webcam::convert_frame(s, got.data()));
    ref_convert_surface(s, want.data());
    SDL_DestroySurface(s);
    CHECK(got == want);
  }
  CHECK_FALSE(camera::Webcam::convert_frame(nullptr, got.data()));
}
#endif

#ifdef OPENGP_HAVE_VIDEO
namespace {

u32 ref_crc32(const u8* p, std::size_t n) {
  u32 crc = ~0u;
  for (std::size_t i = 0; i < n; ++i) {
    crc ^= p[i];
    for (int k = 0; k < 8; ++k) crc = (crc & 1) ? 0xEDB88320u ^ (crc >> 1) : crc >> 1;
  }
  return ~crc;
}

u32 ref_adler32(const u8* p, std::size_t n) {
  u32 a = 1, b = 0;
  for (std::size_t i = 0; i < n; ++i) {
    a = (a + p[i]) % 65521u;
    b = (b + a) % 65521u;
  }
  return (b << 16) | a;
}

u32 be32(const u8* p) { return (u32{p[0]} << 24) | (u32{p[1]} << 16) | (u32{p[2]} << 8) | p[3]; }

void verify_png_file(const std::filesystem::path& path, const video::Image& expected) {
  std::ifstream f(path, std::ios::binary);
  REQUIRE(f.good());
  std::vector<u8> bytes((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
  REQUIRE(bytes.size() > 8 + 25 + 12 + 12);
  static constexpr u8 kSig[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
  REQUIRE(std::memcmp(bytes.data(), kSig, 8) == 0);

  std::size_t pos = 8;
  std::vector<u8> zdata;
  bool saw_ihdr = false, saw_iend = false;
  while (pos + 12 <= bytes.size()) {
    const u32 len = be32(&bytes[pos]);
    REQUIRE(pos + 12 + len <= bytes.size());
    const u8* type = &bytes[pos + 4];
    const u8* data = &bytes[pos + 8];
    const u32 stored_crc = be32(&bytes[pos + 8 + len]);
    CHECK(stored_crc == ref_crc32(type, 4 + len));
    if (std::memcmp(type, "IHDR", 4) == 0) {
      REQUIRE(len == 13);
      CHECK(be32(data) == expected.width);
      CHECK(be32(data + 4) == expected.height);
      CHECK(data[8] == 8);
      CHECK(data[9] == 6);
      saw_ihdr = true;
    } else if (std::memcmp(type, "IDAT", 4) == 0) {
      zdata.insert(zdata.end(), data, data + len);
    } else if (std::memcmp(type, "IEND", 4) == 0) {
      CHECK(len == 0);
      saw_iend = true;
    }
    pos += 12 + len;
  }
  CHECK(pos == bytes.size());
  REQUIRE(saw_ihdr);
  REQUIRE(saw_iend);
  REQUIRE(zdata.size() >= 6);
  CHECK(zdata[0] == 0x78);
  CHECK(zdata[1] == 0x01);

  // Reconstruct raw scanlines from zlib stored blocks.
  std::vector<u8> raw;
  std::size_t zp = 2;
  bool final_block = false;
  while (!final_block) {
    REQUIRE(zp + 5 <= zdata.size() - 4);
    final_block = (zdata[zp] & 1u) != 0;
    CHECK((zdata[zp] & 0xFEu) == 0);
    const u16 blen = static_cast<u16>(zdata[zp + 1] | (zdata[zp + 2] << 8));
    const u16 bnlen = static_cast<u16>(zdata[zp + 3] | (zdata[zp + 4] << 8));
    CHECK(blen == static_cast<u16>(~bnlen));
    zp += 5;
    REQUIRE(zp + blen <= zdata.size() - 4);
    raw.insert(raw.end(), zdata.begin() + static_cast<std::ptrdiff_t>(zp),
               zdata.begin() + static_cast<std::ptrdiff_t>(zp + blen));
    zp += blen;
  }
  REQUIRE(zp + 4 == zdata.size());
  CHECK(be32(&zdata[zp]) == ref_adler32(raw.data(), raw.size()));

  const std::size_t stride = std::size_t{expected.width} * 4;
  REQUIRE(raw.size() == (stride + 1) * expected.height);
  for (u32 y = 0; y < expected.height; ++y) {
    const std::size_t off = std::size_t{y} * (stride + 1);
    REQUIRE(raw[off] == 0);
    REQUIRE(std::memcmp(&raw[off + 1], &expected.rgba[std::size_t{y} * stride], stride) == 0);
  }
}

}  // namespace

TEST_CASE("write_png produces bit-exact Adler-32, CRC-32 and scanlines across sizes") {
  const auto dir = opengp_test::temp_dir("png_writer");
  struct Case { u32 w, h; bool all_ff; };
  const Case cases[] = {
      {1, 1, false},
      {17, 13, false},
      {200, 200, true},   // worst-case all-0xFF Adler-32 overflow boundary across NMAX=5552
      {640, 528, false},  // 1x native screenshot (>1 MiB, crosses streaming buffer & block boundaries)
  };
  for (const auto& c : cases) {
    CAPTURE(c.w);
    CAPTURE(c.h);
    video::Image img;
    img.width = c.w;
    img.height = c.h;
    img.rgba.resize(std::size_t{c.w} * c.h * 4);
    if (c.all_ff) {
      std::fill(img.rgba.begin(), img.rgba.end(), u8{0xFF});
    } else {
      for (std::size_t i = 0; i < img.rgba.size(); ++i)
        img.rgba[i] = static_cast<u8>((i * 2654435761u) >> 24);
    }
    const auto path = dir / ("test_" + std::to_string(c.w) + "x" + std::to_string(c.h) + ".png");
    REQUIRE(video::write_png(path.string(), img));
    verify_png_file(path, img);
  }
  // Empty image rejected cleanly.
  CHECK_FALSE(video::write_png((dir / "empty.png").string(), video::Image{}));
}
#endif
