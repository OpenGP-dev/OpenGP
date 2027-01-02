// SPDX-License-Identifier: GPL-3.0-or-later
//
// The installer (tools/installer): reading a package's package.toml, from this
// release and from older ones, downloading the compiler, and checking that the
// package's folder can be written to.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest.h>

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "installer/installer.h"
#include "installer/sha256.h"
#include "disc/disc.h"
#include "test_chd.h"
#include "test_temp.h"

namespace fs = std::filesystem;

namespace {

void write(const fs::path& path, const std::string& text) {
  fs::create_directories(path.parent_path());
  std::ofstream(path, std::ios::binary) << text;
}

std::string read(const fs::path& path) {
  std::ifstream f(path, std::ios::binary);
  return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

// A package folder with one game, whose package.toml's [build] ends with `build`.
fs::path package(const char* test, const std::string& build) {
  const fs::path home = opengp_test::temp_dir(test);
  write(home / "sdk" / "package.toml",
        "version = \"1.0.0\"\ngames = [\"mkgp2\"]\n\n[build]\ncxx = [\"c++\", \"g++\", \"clang++\"]\n"
        "link_group = true\n" + build);
  write(home / "sdk" / "games" / "mkgp2" / "game.toml",
        "id = \"GGPE02\"\ntitle = \"Mario Kart Arcade GP 2\"\nexecutable = \"opengp-mkgp2\"\n");
  return home;
}

using Socket = decltype(::socket(0, 0, 0));

void close_socket(Socket s) {
#ifdef _WIN32
  ::closesocket(s);
#else
  ::close(s);
#endif
}

// A web server on this computer that sends the whole of `body` for every
// request, as a server or a proxy that ignores requests to resume does.
class Server {
 public:
  explicit Server(std::string body) : body_(std::move(body)) {
#ifdef _WIN32
    WSADATA data;
    WSAStartup(MAKEWORD(2, 2), &data);
#endif
    listener_ = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t size = sizeof(a);
    REQUIRE(::bind(listener_, reinterpret_cast<const sockaddr*>(&a), sizeof(a)) == 0);
    REQUIRE(::getsockname(listener_, reinterpret_cast<sockaddr*>(&a), &size) == 0);
    REQUIRE(::listen(listener_, 4) == 0);
    port_ = ntohs(a.sin_port);
    thread_ = std::thread([this] { serve(); });
  }
  ~Server() {
    stop_ = true;
    thread_.join();
    close_socket(listener_);
  }

  std::string url() const { return "http://127.0.0.1:" + std::to_string(port_) + "/compiler.zip"; }
  std::vector<std::string> requests() {
    std::lock_guard<std::mutex> lock(mutex_);
    return requests_;
  }

 private:
  void serve() {
    while (!stop_) {
      fd_set readable;
      FD_ZERO(&readable);
      FD_SET(listener_, &readable);
      timeval wait{0, 20000};
      if (::select(static_cast<int>(listener_) + 1, &readable, nullptr, nullptr, &wait) <= 0) continue;
      const Socket s = ::accept(listener_, nullptr, nullptr);
      std::string request;
      char buffer[1024];
      while (request.find("\r\n\r\n") == std::string::npos) {
        const auto n = ::recv(s, buffer, static_cast<int>(sizeof(buffer)), 0);
        if (n <= 0) break;
        request.append(buffer, static_cast<std::size_t>(n));
      }
      {
        std::lock_guard<std::mutex> lock(mutex_);
        requests_.push_back(request);
      }
      const std::string response = "HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(body_.size()) +
                                   "\r\nConnection: close\r\n\r\n" + body_;
      ::send(s, response.data(), static_cast<int>(response.size()), 0);
      close_socket(s);
    }
  }

  std::string body_;
  Socket listener_;
  unsigned short port_ = 0;
  std::atomic<bool> stop_{false};
  std::mutex mutex_;
  std::vector<std::string> requests_;
  std::thread thread_;
};

// A package that downloads its compiler from `url`, with an interrupted
// download of it: one byte.
installer::Package downloading(const char* test, const std::string& url) {
  installer::Package p;
  p.home = opengp_test::temp_dir(test);
  p.sdk = p.home / "sdk";
  p.toolchain_url = url;
  p.toolchain_sha256 = "none";
  p.toolchain_dir = "compiler";
  p.toolchain_cxx = "c++";
  write(p.home / "toolchain" / "compiler.zip", "x");
  return p;
}

const installer::Reporter kQuiet{[](const std::string&) {}, [](double) {}};

}  // namespace

TEST_CASE("a package from 1.0.0, which lists no sources, builds 1.0.0's") {
  installer::Package p;
  std::string error;
  REQUIRE(installer::load_package(package("sources_1_0_0", ""), &p, &error));
  CHECK(p.common_sources == std::vector<std::string>{"main.cpp", "arcade.cpp", "cabinet.cpp", "camera_use.cpp",
                                                     "game_log.cpp", "sdk_hle.cpp"});
  CHECK(p.game_sources == std::vector<std::string>{"patches.cpp", "status.cpp"});
  REQUIRE(p.games.size() == 1);
  CHECK(p.games[0].id == "GGPE02");
}

TEST_CASE("a package's lists of sources are the ones built") {
  installer::Package p;
  std::string error;
  REQUIRE(installer::load_package(
      package("sources_listed", "common_sources = [\"main.cpp\", \"new.cpp\"]\ngame_sources = [\"patches.cpp\"]\n"),
      &p, &error));
  CHECK(p.common_sources == std::vector<std::string>{"main.cpp", "new.cpp"});
  CHECK(p.game_sources == std::vector<std::string>{"patches.cpp"});
}

TEST_CASE("a package with an empty list of sources is refused") {
  for (const char* build : {"common_sources = []\n", "game_sources = []\n",
                            "common_sources = [\"main.cpp\"]\ngame_sources = []\n"}) {
    CAPTURE(build);
    installer::Package p;
    std::string error;
    CHECK_FALSE(installer::load_package(package("sources_empty", build), &p, &error));
    CHECK(error.ends_with("package.toml: no game sources listed"));
  }
}

TEST_CASE("a compiler download that cannot be resumed starts again from the beginning") {
  // "abc", whose SHA-256 the error names: all of it came down.
  Server server("abc");
  const installer::Package p = downloading("download_restarted", server.url());
  std::string cxx, error;
  CHECK_FALSE(installer::find_compiler(p, "", kQuiet, &cxx, &error));
  CHECK(error == "the download's SHA-256 is ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad, "
                 "expected none");
  const std::vector<std::string> requests = server.requests();
  REQUIRE(requests.size() == 2);
  CHECK(requests[0].find("Range: bytes=1-") != std::string::npos);
  CHECK(requests[1].find("Range:") == std::string::npos);
}

TEST_CASE("a compiler download that fails otherwise is kept, to be resumed") {
  std::string url;
  {
    Server server("abc");
    url = server.url();
  }
  // Nothing listens there now.
  const installer::Package p = downloading("download_kept", url);
  std::string cxx, error;
  CHECK_FALSE(installer::find_compiler(p, "", kQuiet, &cxx, &error));
  CHECK(error.starts_with("cannot download " + url));
  CHECK(read(p.home / "toolchain" / "compiler.zip") == "x");
}

TEST_CASE("a package's toolchain settings are read") {
  installer::Package p;
  std::string error;
  const fs::path home = package("toolchain_read", "");
  {
    std::ofstream f(home / "sdk" / "package.toml", std::ios::app);
    f << "\n[toolchain]\nfallback = true\nurl = \"https://example.com/tc.tar.bz2\"\nsha256 = \"none\"\n"
         "size = \"about 160 MB\"\ndir = \"tc\"\ncxx = \"bin/g++\"\nlink_flags = [\"-static-libstdc++\"]\n"
         "glibc = \"2.36\"\n";
  }
  REQUIRE(installer::load_package(home, &p, &error));
  CHECK(p.toolchain_fallback);
  CHECK(p.toolchain_size == "about 160 MB");
  CHECK(p.toolchain_link_flags == std::vector<std::string>{"-static-libstdc++"});
  CHECK(p.toolchain_glibc == "2.36");
  CHECK_FALSE(installer::uses_toolchain(p, "c++"));
  write(home / "toolchain" / "tc" / "bin" / "g++", "");
  CHECK(installer::uses_toolchain(p, (home / "toolchain" / "tc" / "bin" / "g++").string()));
}

TEST_CASE("a package from 1.1.0 always uses its toolchain, and only on Windows") {
  installer::Package p;
  std::string error;
  REQUIRE(installer::load_package(package("toolchain_1_1_0", ""), &p, &error));
  CHECK_FALSE(p.toolchain_fallback);
  CHECK(p.toolchain_link_flags.empty());
  CHECK(p.toolchain_glibc.empty());
}

#ifndef _WIN32
namespace {

// A compiler like SteamOS's: it runs, and is new enough, but cannot build a
// program, as the C library's headers are missing.
std::string headerless_compiler(const fs::path& home) {
  const fs::path path = home / "bin" / "headerless-c++";
  write(path,
        "#!/bin/sh\n"
        "for a in \"$@\"; do [ \"$a\" = --version ] || [ \"$a\" = -fsyntax-only ] && exit 0; done\n"
        "echo 'In file included from /usr/include/c++/16/bit:38,' >&2\n"
        "echo '/usr/include/c++/16/x86_64-pc-linux-gnu/bits/os_defines.h:39:10: fatal error: features.h: No such "
        "file or directory' >&2\n"
        "exit 1\n");
  fs::permissions(path, fs::perms::owner_all);
  return path.string();
}

}  // namespace

TEST_CASE("a compiler that cannot build a program is not used") {
  installer::Package p;
  std::string error;
  REQUIRE(installer::load_package(package("cannot_build", ""), &p, &error));
  p.cxx_candidates = {headerless_compiler(p.home)};
  std::string cxx;
  CHECK_FALSE(installer::find_compiler(p, "", kQuiet, &cxx, &error));
  CHECK(error.find("cannot build programs: ") != std::string::npos);
  CHECK(error.find("fatal error: features.h: No such file or directory") != std::string::npos);
}

TEST_CASE("without a compiler that can build, the fallback toolchain is downloaded") {
  Server server("abc");
  installer::Package p = downloading("fallback_download", server.url());
  p.toolchain_fallback = true;
  p.cxx_candidates = {headerless_compiler(p.home)};
  std::vector<std::string> lines;
  const installer::Reporter report{[&](const std::string& line) { lines.push_back(line); }, [](double) {}};
  std::string cxx, error;
  CHECK_FALSE(installer::find_compiler(p, "", report, &cxx, &error));
  // It came down (and was not the compiler expected).
  CHECK(error.starts_with("the download's SHA-256 is "));
  REQUIRE_FALSE(lines.empty());
  CHECK(lines[0].find("cannot build programs here") != std::string::npos);
  CHECK(lines[0].find("features.h") != std::string::npos);
}

TEST_CASE("a toolchain in the user's data folder is found and used") {
  // Where the installer puts it when the package's drive cannot hold symbolic
  // links (exFAT). Never downloaded: nothing listens there.
  installer::Package p = downloading("toolchain_user_dir", "http://127.0.0.1:9/compiler.zip");
  p.toolchain_fallback = true;
  p.cxx_candidates = {headerless_compiler(p.home)};
  const fs::path data = opengp_test::temp_dir("toolchain_user_data");
  const fs::path compiler = data / "OpenGP" / "toolchain" / "compiler" / "c++";
  write(compiler, "");
  const char* old = std::getenv("XDG_DATA_HOME");
  const std::string saved = old ? old : "";
  ::setenv("XDG_DATA_HOME", data.c_str(), 1);
  std::string cxx, error;
  const bool found = installer::find_compiler(p, "", kQuiet, &cxx, &error);
  const bool uses = installer::uses_toolchain(p, cxx);
  if (old) ::setenv("XDG_DATA_HOME", saved.c_str(), 1);
  else ::unsetenv("XDG_DATA_HOME");
  CHECK(found);
  CHECK(error.empty());
  CHECK(fs::equivalent(cxx, compiler));
  CHECK(uses);
}

#ifdef __linux__
TEST_CASE("a fallback toolchain is not used where its programs could not run") {
  Server server("abc");
  installer::Package p = downloading("fallback_old_glibc", server.url());
  p.toolchain_fallback = true;
  p.toolchain_glibc = "999.0";
  p.cxx_candidates = {headerless_compiler(p.home)};
  std::string cxx, error;
  CHECK_FALSE(installer::find_compiler(p, "", kQuiet, &cxx, &error));
  CHECK(error.starts_with("no C++ compiler found"));
  CHECK(error.find("needs glibc 999.0 or later") != std::string::npos);
  CHECK(server.requests().empty());
}
#endif

TEST_CASE("a new package in a folder the player cannot write to says so") {
  // Program Files, say: no build/ yet, and none can be made there. The
  // reason is the permission, not the missing build/.
  const fs::path home = opengp_test::temp_dir("read_only_package");
  fs::permissions(home, fs::perms::owner_read | fs::perms::owner_exec, fs::perm_options::replace);
  // Root can write there anyway: then there is no reason to check.
  const bool writable = ::access(home.c_str(), W_OK) == 0;
  std::string error;
  if (!writable) CHECK_FALSE(installer::check_writable(home, &error));
  fs::permissions(home, fs::perms::owner_all, fs::perm_options::replace);
  if (writable) {
    MESSAGE("not checked: this user can write to a read-only folder");
    return;
  }
  CHECK(error.find("(" + std::generic_category().message(EACCES) + ")") != std::string::npos);
  CHECK(error.find(std::generic_category().message(ENOENT)) == std::string::npos);
}

TEST_CASE("a game built by this version is found so when the system prints first") {
  // Started from Steam on Linux, LD_PRELOAD has Steam's 32-bit overlay too,
  // and the loader says so before the game's version line (#60).
  installer::Package p;
  std::string error;
  REQUIRE(installer::load_package(package("version_after_warning", ""), &p, &error));
  const installer::GameInfo& game = p.games.at(0);
  const fs::path exe = p.home / (game.executable + p.executable_suffix);
  auto game_says = [&](const std::string& version) {
    write(exe,
          "#!/bin/sh\n"
          "echo \"ERROR: ld.so: object '/home/deck/.local/share/Steam/ubuntu12_32/gameoverlayrenderer.so' from "
          "LD_PRELOAD cannot be preloaded (wrong ELF class: ELFCLASS32): ignored.\" >&2\n"
          "echo 'OpenGP " + version + ": Mario Kart Arcade GP 2 (GGPE02)'\n");
    fs::permissions(exe, fs::perms::owner_all);
  };
  game_says("1.0.0");
  CHECK(installer::is_installed(p, game));
  game_says("0.9.0");
  CHECK_FALSE(installer::is_installed(p, game));
}
#endif

TEST_CASE("an image that isn't one of the games says why") {
  const auto dir = opengp_test::temp_dir("images");
  installer::Package package;
  // A disc of another game, as an .iso and as a CHD.
  std::vector<gekko::u8> image(0x8000, 0);
  const char id[] = "GTST01";
  std::copy(id, id + 6, image.begin());
  image[0x1C] = 0xC2, image[0x1D] = 0x33, image[0x1E] = 0x9F, image[0x1F] = 0x3D;
  REQUIRE(opengp_test::write_file(dir / "other.iso", image));
  REQUIRE(opengp_test::write_file(dir / "other.chd", opengp_test::make_chd(image, 4096, "DVD ")));
  for (const char* name : {"other.iso", "other.chd"}) {
    const std::string why = installer::why_not_supported(package, (dir / name).string());
    CHECK_MESSAGE(why.rfind("its game is GTST01, not one OpenGP supports", 0) == 0, why);
    CHECK(installer::identify_image(package, (dir / name).string()) == nullptr);
  }
  // A CD's CHD, and an image of no disc at all.
  REQUIRE(opengp_test::write_file(dir / "cd.chd", opengp_test::make_chd(image, 4096, "CHT2")));
  CHECK(installer::why_not_supported(package, (dir / "cd.chd").string()).rfind("a CD's CHD (made with chdman createcd)", 0) == 0);
  REQUIRE(opengp_test::write_file(dir / "zeros.iso", std::vector<gekko::u8>(0x100, 0)));
  CHECK(installer::why_not_supported(package, (dir / "zeros.iso").string()) == "not a GameCube or Triforce disc image; skipped");
  CHECK(installer::why_not_supported(package, (dir / "compressed.rvz").string()) == "no such file; skipped");
}

namespace {

// A disc image with this header ID whose main.dol has one section holding `text`.
std::vector<gekko::u8> image_with_dol(const char* id, const std::string& text) {
  std::vector<gekko::u8> image(0x3000, 0);
  auto be32 = [&](std::size_t at, gekko::u32 x) {
    for (int i = 0; i < 4; ++i) image[at + i] = static_cast<gekko::u8>(x >> (24 - 8 * i));
  };
  std::copy(id, id + 6, image.begin());
  be32(0x1C, disc::GC_MAGIC);
  be32(0x420, 0x2000);
  be32(0x2000, 0x100);  // text 0: its offset in the DOL and its size
  be32(0x2090, 0x200);
  std::copy(text.begin(), text.end(), image.begin() + 0x2100);
  return image;
}

}  // namespace

TEST_CASE("another release of a game is named, with its SHA-1") {
  const auto dir = opengp_test::temp_dir("releases");
  // The package's games, read from their game.toml as the package has them.
  write(dir / "mkgp2" / "game.toml",
        "id = \"GGPE02\"\ntitle = \"Mario Kart Arcade GP 2\"\ndol_sha1 = \"2969\"\nexecutable = \"opengp-mkgp2\"\n"
        "release_tag = \"MK2100-4-NA-\"\nrelease = \"MK2100-4-NA-MPR0-A36\"\nbuilt = \"2007-02-06\"\n");
  write(dir / "mkgp1" / "game.toml",
        "id = \"GGPE01\"\ntitle = \"Mario Kart Arcade GP\"\ndol_sha1 = \"0e84\"\nexecutable = \"opengp-mkgp1\"\n"
        "release_tag = \"MKA3\"\nrelease = \"MKA3B8\"\nbuilt = \"2006-02-08\"\n");
  installer::Package package;
  for (const char* game : {"mkgp2", "mkgp1"}) {
    installer::GameInfo g;
    std::string error;
    REQUIRE_MESSAGE(installer::read_game(dir / game, &g, &error), error);
    package.games.push_back(g);
  }
  CHECK(package.games[0].release == "MK2100-4-NA-MPR0-A36");
  CHECK(package.games[1].built == "2006-02-08");

  auto why = [&](const char* name, const char* id, const std::string& text) {
    const std::vector<gekko::u8> image = image_with_dol(id, text);
    REQUIRE(opengp_test::write_file(dir / name, image));
    const std::string path = (dir / name).string();
    disc::Image img;
    REQUIRE(img.open(path, nullptr));
    return std::pair(installer::why_not_supported(package, path), disc::dol_sha1(img));
  };
  // A placeholder header around GP 2's later release and GP 1's earlier one:
  // named by the text in their executables.
  using namespace std::string_literals;
  const std::string b00 = "MK2100-1-NA-MPRO-B00\0MK2100-4-NA-MPRO-B00\0BUILD Aug 20 2007 : 10:12:13\0"s;
  auto [gp2, gp2_sha1] = why("gp2.iso", "RELSAB", b00);
  CHECK(gp2 == "Mario Kart Arcade GP 2 release MK2100-4-NA-MPRO-B00 (built 2007-08-20), not the release OpenGP "
               "supports (MK2100-4-NA-MPR0-A36, built 2007-02-06): its main.dol's SHA-1 is " + gp2_sha1 +
               ", not 2969; skipped");
  const auto r = [&] {
    std::vector<std::uint8_t> dol(b00.begin(), b00.end());
    return installer::identify_release(package, dol);
  }();
  CHECK(r.game == &package.games[0]);
  CHECK(r.name == "MK2100-4-NA-MPRO-B00");
  CHECK(r.built == "2007-08-20");
  auto [gp1, gp1_sha1] = why("gp1.iso", "RELSAB", "MKA1A1\0\0MKA2A1\0\0MKA3A1\0BUILD Oct  1 2005 : 09:00:00\0"s);
  CHECK(gp1 == "Mario Kart Arcade GP release MKA3A1 (built 2005-10-01), not the release OpenGP supports (MKA3B8, "
               "built 2006-02-08): its main.dol's SHA-1 is " + gp1_sha1 + ", not 0e84; skipped");
  // The supported release's name and date, but another executable.
  auto [changed, changed_sha1] = why("changed.iso", "GGPE01", "MKA3B8\0BUILD Feb  8 2006 : 11:41:05\0"s);
  CHECK(changed == "Mario Kart Arcade GP release MKA3B8 (built 2006-02-08), but its main.dol has been changed or "
                   "is damaged: its SHA-1 is " + changed_sha1 + ", not 0e84; skipped");
  // GP 2's header around an executable that doesn't say which release it is.
  auto [unnamed, unnamed_sha1] = why("unnamed.iso", "GGPE02", "BUILD Aug 20 2007 : 10:12:13");
  CHECK(unnamed == "Mario Kart Arcade GP 2, but not the release OpenGP supports (MK2100-4-NA-MPR0-A36, built "
                   "2007-02-06): its main.dol's SHA-1 is " + unnamed_sha1 + ", not 2969; skipped");
  // Neither game.
  auto [other, other_sha1] = why("other.iso", "RELSAB", "Sample Game Name");
  CHECK(other == "its game is RELSAB, not one OpenGP supports (Mario Kart Arcade GP 2, GGPE02 or Mario Kart "
                 "Arcade GP, GGPE01); its main.dol's SHA-1 is " + other_sha1 + "; skipped");
  // A build date that isn't one.
  CHECK(installer::identify_release(package, std::vector<std::uint8_t>{'M', 'K', 'A', '3', 'X', 0, 'B', 'U', 'I',
                                                                        'L', 'D', ' ', 'n', 'o'})
            .built.empty());
}

namespace {

// Independent scalar FIPS 180-4 reference for differential verification.
std::string reference_sha256(const std::uint8_t* data, std::size_t size) {
  static constexpr std::uint32_t k[64] = {
      0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
      0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
      0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
      0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
      0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
      0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
      0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
      0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
  auto rotr = [](std::uint32_t x, int n) { return (x >> n) | (x << (32 - n)); };
  std::vector<std::uint8_t> msg(data, data + size);
  const std::uint64_t bits = static_cast<std::uint64_t>(size) * 8;
  msg.push_back(0x80);
  while (msg.size() % 64 != 56) msg.push_back(0);
  for (int i = 0; i < 8; ++i) msg.push_back(static_cast<std::uint8_t>(bits >> (56 - 8 * i)));

  std::uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                        0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
  for (std::size_t off = 0; off < msg.size(); off += 64) {
    std::uint32_t w[64];
    for (int i = 0; i < 16; ++i) {
      w[i] = (std::uint32_t{msg[off + 4 * i]} << 24) | (std::uint32_t{msg[off + 4 * i + 1]} << 16) |
             (std::uint32_t{msg[off + 4 * i + 2]} << 8) | msg[off + 4 * i + 3];
    }
    for (int i = 16; i < 64; ++i) {
      const std::uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
      const std::uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
      w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    std::uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
    for (int i = 0; i < 64; ++i) {
      const std::uint32_t t1 = hh + (rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25)) + ((e & f) ^ (~e & g)) + k[i] + w[i];
      const std::uint32_t t2 = (rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
      hh = g; g = f; f = e; e = d + t1;
      d = c; c = b; b = a; a = t1 + t2;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d;
    h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
  }
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out;
  out.reserve(64);
  for (std::uint32_t v : h)
    for (int i = 28; i >= 0; i -= 4) out.push_back(kHex[(v >> i) & 15u]);
  return out;
}

}  // namespace

TEST_CASE("SHA-256 matches FIPS 180-4 vectors, unaligned/fragmented updates, and scalar reference") {
  auto hash_str = [](const std::string& s) {
    installer::Sha256 sha;
    sha.update(s.data(), s.size());
    return sha.hex();
  };

  // NIST FIPS 180-4 vectors.
  CHECK(hash_str("") == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  CHECK(hash_str("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  CHECK(hash_str("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq") ==
        "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
  CHECK(hash_str("abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklmnhijklmno"
                 "ijklmnopjklmnopqklmnopqrlmnopqrsmnopqrstnopqrstu") ==
        "cf5b16a778af8380036ce59e7b0492370b249b11e8f07a51afac45037afee9d1");
  {
    std::string million_a(1000000, 'a');
    CHECK(hash_str(million_a) == "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
  }

  // Scalar-reference parity for every length 0..260 (covers 55/56/63/64/65/128 boundaries).
  std::vector<std::uint8_t> data(260 + 16);
  for (std::size_t i = 0; i < data.size(); ++i) data[i] = static_cast<std::uint8_t>((i * 73 + 29) & 0xFF);
  for (std::size_t len = 0; len <= 260; ++len) {
    const std::string expected = reference_sha256(data.data(), len);
    installer::Sha256 oneshot;
    oneshot.update(nullptr, 0);
    oneshot.update(data.data(), len);
    oneshot.update(nullptr, 0);
    CHECK(oneshot.hex() == expected);

    // 1-byte incremental updates.
    installer::Sha256 by1;
    for (std::size_t i = 0; i < len; ++i) by1.update(data.data() + i, 1);
    CHECK(by1.hex() == expected);

    // Odd 37-byte incremental updates.
    installer::Sha256 by37;
    for (std::size_t off = 0; off < len;) {
      const std::size_t n = std::min<std::size_t>(37, len - off);
      by37.update(data.data() + off, n);
      off += n;
    }
    CHECK(by37.hex() == expected);
  }

  // Unaligned buffer offsets 0..15 across multiple blocks.
  for (std::size_t align = 0; align < 16; ++align) {
    const std::size_t len = 257;
    const std::string expected = reference_sha256(data.data() + align, len);
    installer::Sha256 sha;
    sha.update(data.data() + align, len);
    CHECK(sha.hex() == expected);
  }

  // 1 MiB + 123 bytes reference parity (and multi-chunk boundary check).
  {
    const std::size_t big_len = (1u << 20) + 123;
    std::vector<std::uint8_t> big(big_len);
    for (std::size_t i = 0; i < big_len; ++i) big[i] = static_cast<std::uint8_t>((i * 131 + 7) & 0xFF);
    const std::string expected = reference_sha256(big.data(), big.size());
    installer::Sha256 sha;
    sha.update(big.data(), big.size());
    CHECK(sha.hex() == expected);

    // sha256_file() on missing, empty, and >1 MiB files.
    const fs::path dir = opengp_test::temp_dir("sha256_file");
    CHECK(installer::sha256_file((dir / "missing.bin").string()).empty());

    const fs::path empty_path = dir / "empty.bin";
    write(empty_path, "");
    CHECK(installer::sha256_file(empty_path.string()) ==
          "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");

    const fs::path big_path = dir / "big.bin";
    {
      std::ofstream out(big_path, std::ios::binary);
      out.write(reinterpret_cast<const char*>(big.data()), static_cast<std::streamsize>(big.size()));
    }
    CHECK(installer::sha256_file(big_path.string()) == expected);
    fs::remove_all(dir);
  }
}
