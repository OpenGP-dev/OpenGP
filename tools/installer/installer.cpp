// SPDX-License-Identifier: GPL-3.0-or-later

#include "installer.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <string_view>
#include <thread>

#if defined(__linux__) && __has_include(<gnu/libc-version.h>)
#include <gnu/libc-version.h>
#define OPENGP_HAVE_GLIBC 1
#endif

#include "analysis.h"
#include "app/paths.h"
#include "codegen.h"
#include "config.h"
#include "disc/disc.h"
#include "disc/sha1.h"
#include "dol.h"
#include "os/atomic_file.h"
#include "process.h"
#include "sha256.h"
#include "symbols.h"

#define TOML_EXCEPTIONS 0
#include <toml.hpp>

namespace installer {

namespace {

using os::utf8;

// The last part of a program's output, for an error message.
std::string tail(const std::string& output, std::size_t max = 600) {
  return output.size() <= max ? output : "..." + output.substr(output.size() - max);
}

std::vector<std::string> strings(const toml::node* node) {
  std::vector<std::string> out;
  if (const toml::array* a = node ? node->as_array() : nullptr)
    for (const toml::node& n : *a)
      if (auto s = n.value<std::string>()) out.push_back(*s);
  return out;
}

bool parse_file(const fs::path& path, toml::table* table, std::string* error) {
  std::ifstream f(path, std::ios::binary);
  if (!f) {
    if (error) *error = "cannot read " + utf8(path);
    return false;
  }
  const std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
  toml::parse_result parsed = toml::parse(text);
  if (!parsed) {
    if (error) *error = utf8(path) + ": " + std::string(parsed.error().description());
    return false;
  }
  *table = std::move(parsed).table();
  return true;
}

bool works(const std::string& cxx) { return run_process({cxx, "--version"}).exit_code == 0; }

// Whether `cxx` is GCC 12 or Clang 16 or later (Apple's Clang counts by its
// own numbers and is not checked): compiles a probe.
bool new_enough(const Package& package, const std::string& cxx) {
  const fs::path probe = package.home / "build" / "compiler-probe.cpp";
  const std::string text =
      "#if !defined(__apple_build_version__) && defined(__clang__) && __clang_major__ < 16\n#error Clang 16\n"
      "#elif !defined(__clang__) && defined(__GNUC__) && __GNUC__ < 12\n#error GCC 12\n#endif\n";
  if (!os::write_file_atomically(utf8(probe), text.data(), text.size())) return true;  // cannot tell
  const bool ok = run_process({cxx, "-std=c++20", "-fsyntax-only", utf8(probe)}).exit_code == 0;
  std::error_code ec;
  fs::remove(probe, ec);
  return ok;
}

// Whether `cxx` can build a program with the system's headers and libraries,
// which a system may leave out while keeping its compiler (SteamOS has no
// <features.h>, the C library's). Else false, with the compiler's first error
// in `why`.
bool can_build(const Package& package, const std::string& cxx, std::string* why) {
  const fs::path probe = package.home / "build" / "compiler-probe-program.cpp";
  const fs::path exe = package.home / "build" / ("compiler-probe" + package.executable_suffix);
  const std::string text =
      "#include <cstdio>\n#include <string>\n#include <thread>\n"
      "int main() { std::string s = \"OpenGP\"; std::thread t([&] { s += '!'; }); t.join(); "
      "std::puts(s.c_str()); }\n";
  if (!os::write_file_atomically(utf8(probe), text.data(), text.size())) return true;  // cannot tell
  std::vector<std::string> command = {cxx, "-std=c++20", utf8(probe)};
  command.insert(command.end(), package.link_flags.begin(), package.link_flags.end());
  command.insert(command.end(), package.system_libs.begin(), package.system_libs.end());
  command.insert(command.end(), {"-o", utf8(exe)});
  const ProcessResult r = run_process(command);
  std::error_code ec;
  fs::remove(probe, ec);
  fs::remove(exe, ec);
  if (r.exit_code == 0) return true;
  // The first line that says what is wrong, else the last.
  std::string line, first, last;
  for (std::size_t start = 0; start < r.output.size();) {
    std::size_t end = r.output.find('\n', start);
    if (end == std::string::npos) end = r.output.size();
    line = r.output.substr(start, end - start);
    start = end + 1;
    if (line.empty()) continue;
    last = line;
    if (first.empty() && line.find("error") != std::string::npos) first = line;
  }
  if (why) *why = tail(first.empty() ? last : first, 200);
  return false;
}

// Whether the package's folder can hold symbolic links, which the Linux
// toolchain has many of. A drive formatted exFAT or FAT (a microSD card or a
// USB stick) cannot: tar fails on each one.
bool holds_symlinks(const fs::path& home) {
#ifdef _WIN32
  (void)home;
  return true;  // Windows' toolchain has none, and making one needs privileges
#else
  const fs::path link = home / "build" / "symlink-test";
  std::error_code ec;
  fs::create_directories(link.parent_path(), ec);
  fs::remove(link, ec);
  fs::create_symlink("symlink-test-target", link, ec);
  const bool ok = !ec;
  fs::remove(link, ec);
  return ok;
#endif
}

// Where the toolchain goes when the package's folder cannot hold it: the
// user's data folder, $XDG_DATA_HOME/OpenGP/toolchain or
// ~/.local/share/OpenGP/toolchain. Empty where there is none.
fs::path user_toolchain_dir() {
#ifdef _WIN32
  return {};
#else
  if (const char* data = std::getenv("XDG_DATA_HOME"); data && data[0] == '/')
    return fs::path(data) / "OpenGP" / "toolchain";
  if (const char* home = std::getenv("HOME"); home && home[0] == '/')
    return fs::path(home) / ".local" / "share" / "OpenGP" / "toolchain";
  return {};
#endif
}

// The package's own compiler: in its toolchain/ folder, or in the user's (see
// user_toolchain_dir) if it went there. Where it would go in the package if it
// is in neither yet.
fs::path toolchain_compiler(const Package& package) {
  const fs::path in_package = package.home / "toolchain" / package.toolchain_dir / package.toolchain_cxx;
  std::error_code ec;
  if (fs::exists(in_package, ec)) return in_package;
  if (const fs::path user = user_toolchain_dir(); !user.empty()) {
    const fs::path in_user = user / package.toolchain_dir / package.toolchain_cxx;
    if (fs::exists(in_user, ec)) return in_user;
  }
  return in_package;
}

// Whether this system's C library is glibc `version` ("2.36") or later, which
// the programs a toolchain builds may need. True when no version is needed.
bool has_glibc(const std::string& version) {
  if (version.empty()) return true;
#ifdef OPENGP_HAVE_GLIBC
  auto parse = [](const char* text, int* major, int* minor) {
    return std::sscanf(text, "%d.%d", major, minor) == 2;
  };
  int need_major = 0, need_minor = 0, major = 0, minor = 0;
  if (!parse(version.c_str(), &need_major, &need_minor)) return true;
  if (!parse(gnu_get_libc_version(), &major, &minor)) return true;  // cannot tell
  return major > need_major || (major == need_major && minor >= need_minor);
#else
  return false;
#endif
}

// The extension of the toolchain's archive, from its URL: tar reads the
// archive by its contents, but a name that says what it is helps.
std::string archive_extension(const std::string& url) {
  for (const char* ext : {".tar.xz", ".tar.bz2", ".tar.gz", ".zip"})
    if (url.ends_with(ext)) return ext;
  return ".zip";
}

#ifdef _WIN32
// The copies of curl and tar that come with Windows 10 and later (tar is
// bsdtar, which reads zip files).
std::string system_tool(const char* name) {
  const char* root = std::getenv("SystemRoot");
  return std::string(root ? root : "C:\\Windows") + "\\System32\\" + name + ".exe";
}
#else
std::string system_tool(const char* name) { return name; }
#endif

// The text in `dol` that starts with `start` and runs to the next byte that
// isn't printable ASCII (at most 64 characters); "" if there is none.
std::string text_at(const std::vector<std::uint8_t>& dol, std::string_view start) {
  if (start.empty()) return {};
  const auto at = std::search(dol.begin(), dol.end(), start.begin(), start.end());
  std::string text;
  for (auto it = at; it != dol.end() && *it >= 0x20 && *it < 0x7F && text.size() < 64; ++it)
    text += static_cast<char>(*it);
  return text;
}

// The day the executable was built, "YYYY-MM-DD", from the text the games
// carry for it: "BUILD Feb  6 2007 : 08:25:20" (the compiler's __DATE__).
std::string build_date(const std::vector<std::uint8_t>& dol) {
  const std::string text = text_at(dol, "BUILD ");
  static const char* const months[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                       "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
  // "BUILD Mmm dd yyyy": the day is padded with a space.
  if (text.size() < 17) return {};
  const std::string month = text.substr(6, 3);
  const auto m = std::find_if(std::begin(months), std::end(months), [&](const char* n) { return month == n; });
  const char d1 = text[10] == ' ' ? '0' : text[10], d2 = text[11];
  const std::string year = text.substr(13, 4);
  auto digit = [](char c) { return c >= '0' && c <= '9'; };
  if (m == std::end(months) || text[9] != ' ' || !digit(d1) || !digit(d2) || text[12] != ' ' ||
      !std::all_of(year.begin(), year.end(), digit))
    return {};
  const int month_number = static_cast<int>(m - std::begin(months)) + 1;
  return year + "-" + (month_number < 10 ? "0" : "") + std::to_string(month_number) + "-" + d1 + d2;
}

}  // namespace

bool read_game(const fs::path& dir, GameInfo* game, std::string* error) {
  toml::table m;
  if (!parse_file(dir / "game.toml", &m, error)) return false;
  GameInfo g;
  g.dir = dir;
  g.id = m["id"].value_or(std::string());
  g.title = m["title"].value_or(std::string());
  g.dol_sha1 = m["dol_sha1"].value_or(std::string());
  g.executable = m["executable"].value_or(std::string());
  g.release_tag = m["release_tag"].value_or(std::string());
  g.release = m["release"].value_or(std::string());
  g.built = m["built"].value_or(std::string());
  *game = std::move(g);
  return true;
}

bool load_package(const fs::path& home, Package* package, std::string* error) {
  Package p;
  p.home = home;
  p.sdk = home / "sdk";
  toml::table t;
  if (!parse_file(p.sdk / "package.toml", &t, error)) return false;
  p.version = t["version"].value_or(std::string());
  const auto tc = t["toolchain"];
  p.toolchain_url = tc["url"].value_or(std::string());
  p.toolchain_sha256 = tc["sha256"].value_or(std::string());
  p.toolchain_dir = tc["dir"].value_or(std::string());
  p.toolchain_cxx = tc["cxx"].value_or(std::string());
  p.toolchain_size = tc["size"].value_or(std::string());
  p.toolchain_exclude = strings(tc["exclude"].node());
  p.toolchain_fallback = tc["fallback"].value_or(false);
  p.toolchain_link_flags = strings(tc["link_flags"].node());
  p.toolchain_glibc = tc["glibc"].value_or(std::string());
  const auto build = t["build"];
  p.cxx_candidates = strings(build["cxx"].node());
  p.cxx_flags = strings(build["cxx_flags"].node());
  p.link_flags = strings(build["link_flags"].node());
  p.libs = strings(build["libs"].node());
  p.system_libs = strings(build["system_libs"].node());
  p.executable_suffix = build["executable_suffix"].value_or(std::string());
  p.link_group = build["link_group"].value_or(true);
  // A package from 1.0.0 lists neither: these are its sources.
  const auto common = build["common_sources"];
  const auto own = build["game_sources"];
  p.common_sources = common ? strings(common.node())
                            : std::vector<std::string>{"main.cpp",       "arcade.cpp",   "cabinet.cpp",
                                                       "camera_use.cpp", "game_log.cpp", "sdk_hle.cpp"};
  p.game_sources = own ? strings(own.node()) : std::vector<std::string>{"patches.cpp", "status.cpp"};
  if (p.common_sources.empty() || p.game_sources.empty()) {
    if (error) *error = utf8(p.sdk / "package.toml") + ": no game sources listed";
    return false;
  }
  for (const std::string& dir : strings(t["games"].node())) {
    GameInfo g;
    if (!read_game(p.sdk / "games" / dir, &g, error)) return false;
    p.games.push_back(std::move(g));
  }
  if (p.games.empty()) {
    if (error) *error = utf8(p.sdk / "package.toml") + ": no games";
    return false;
  }
  *package = std::move(p);
  return true;
}

namespace {

// The package's toolchain, downloaded and unpacked into toolchain/ first if
// it isn't there yet.
bool get_toolchain(const Package& package, const Reporter& report, std::string* cxx, std::string* error) {
  fs::path compiler = toolchain_compiler(package);
  std::error_code ec;
  if (!fs::exists(compiler, ec)) {
    // curl and tar run inside the toolchain folder with relative names:
    // Windows' tar reads its arguments in the system's code page, so a
    // package folder named with other characters would not reach it.
    // A folder it cannot write to (Program Files) would otherwise show up
    // as a failed download, blamed on the internet connection.
    if (!check_writable(package.home, error)) return false;
    fs::path dir = package.home / "toolchain";
    if (!holds_symlinks(package.home)) {
      const fs::path user = user_toolchain_dir();
      if (user.empty()) {
        if (error)
          *error = "the drive OpenGP is on cannot hold the compiler's symbolic links (is it formatted exFAT or FAT?), "
                   "and there is no home folder to put the compiler in instead. Move the OpenGP folder to a drive "
                   "formatted for Linux, such as your home folder.";
        return false;
      }
      dir = user;
      report.line("The drive OpenGP is on cannot hold the compiler's symbolic links (exFAT or FAT), so the compiler "
                  "goes in " + utf8(dir));
    }
    compiler = dir / package.toolchain_dir / package.toolchain_cxx;
    fs::create_directories(dir, ec);
    // Named after the toolchain, so a download interrupted for one version
    // is never resumed with another's bytes.
    const std::string archive_name = package.toolchain_dir + archive_extension(package.toolchain_url);
    const fs::path archive = dir / archive_name;
    const std::string size = package.toolchain_size.empty() ? "" : ", " + package.toolchain_size;
    report.line("Downloading the compiler (once" + size + "): " + package.toolchain_url);
    // -C - resumes a download that was interrupted.
    const std::vector<std::string> curl = {system_tool("curl"), "-fL", "--retry", "3", "-C", "-",
                                           "-o", archive_name, package.toolchain_url};
    ProcessResult download = run_process(curl, utf8(dir));
    if (download.exit_code == 33) {
      // 33: the server, or a proxy on the way, ignored the request to resume
      // (and would every time): download it again from the beginning.
      fs::remove(archive, ec);
      download = run_process(curl, utf8(dir));
    }
    if (download.exit_code != 0) {
      if (error)
        *error = "cannot download " + package.toolchain_url + " (check the internet connection and run OpenGP again):\n" +
                 tail(download.output);
      return false;
    }
    report.line("Checking the download");
    const std::string sha = sha256_file(utf8(archive));
    if (sha != package.toolchain_sha256) {
      fs::remove(archive, ec);
      if (error) *error = "the download's SHA-256 is " + sha + ", expected " + package.toolchain_sha256;
      return false;
    }
    // Unpacked into a folder of its own first, and moved into place only
    // when complete: an interrupted unpack is never taken for a compiler.
    report.line("Unpacking the compiler");
    const fs::path unpacking = dir / "unpacking";
    fs::remove_all(unpacking, ec);
    fs::create_directories(unpacking, ec);
    std::vector<std::string> tar = {system_tool("tar"), "-xf", archive_name, "-C", "unpacking"};
    for (const std::string& e : package.toolchain_exclude) tar.insert(tar.end(), {"--exclude", e});
    const ProcessResult r = run_process(tar, utf8(dir));
    std::string why = r.exit_code != 0 ? tail(r.output) : std::string();
    if (r.exit_code == 0) {
      fs::remove_all(dir / package.toolchain_dir, ec);
      // A virus scanner looking at the new files can hold the folder for a
      // moment, which makes Windows refuse to move it: try for a while.
      for (int attempt = 0; attempt < 40; ++attempt) {
        fs::rename(unpacking / package.toolchain_dir, dir / package.toolchain_dir, ec);
        if (!ec) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
      }
      if (ec) why = "cannot move it into place: " + ec.message();
    }
    fs::remove_all(unpacking, ec);
    if (!fs::exists(compiler, ec)) {
      // The download is kept (checked): the next run only unpacks again.
      if (error) *error = "cannot unpack the compiler into " + utf8(dir) + ":\n" + why;
      return false;
    }
    fs::remove(archive, ec);
  }
  *cxx = utf8(compiler);
  return true;
}

}  // namespace

bool find_compiler(const Package& package, const std::string& requested, const Reporter& report, std::string* cxx,
                   std::string* error) {
  if (!requested.empty()) {
    if (works(requested)) {
      *cxx = requested;
      return true;
    }
    if (error) *error = "cannot run the compiler " + requested;
    return false;
  }
  if (!package.toolchain_url.empty() && !package.toolchain_fallback)
    return get_toolchain(package, report, cxx, error);
  std::string too_old, cannot_build, why;
  for (const std::string& c : package.cxx_candidates) {
    if (!works(c)) continue;
    if (!new_enough(package, c)) {
      if (too_old.empty()) too_old = c;
      continue;
    }
    if (!can_build(package, c, cannot_build.empty() ? &why : nullptr)) {
      if (cannot_build.empty()) cannot_build = c;
      continue;
    }
    *cxx = c;
    return true;
  }
  const bool toolchain_runs = has_glibc(package.toolchain_glibc);
  if (!package.toolchain_url.empty() && toolchain_runs) {
    std::error_code ec;
    if (!fs::exists(toolchain_compiler(package), ec)) {
      if (!cannot_build.empty())
        report.line(cannot_build + " cannot build programs here (" + why + "), so OpenGP downloads its own compiler.");
      else if (!too_old.empty())
        report.line(too_old + " is too old, so OpenGP downloads its own compiler.");
      else
        report.line("No C++ compiler found, so OpenGP downloads its own.");
    }
    return get_toolchain(package, report, cxx, error);
  }
  if (error) {
    *error = "no C++ compiler found (tried";
    for (const std::string& c : package.cxx_candidates) *error += " " + c;
#ifdef __APPLE__
    *error += "). Install Apple's command line tools: xcode-select --install";
#else
    *error += "). Install GCC 12 or later, or Clang 16 or later: on Ubuntu 22.04, sudo apt install g++-12; on "
              "newer systems, sudo apt install g++.";
    if (!too_old.empty()) *error += " (" + too_old + " is too old.)";
#endif
    if (!cannot_build.empty()) *error += " (" + cannot_build + " cannot build programs: " + why + ")";
    if (!package.toolchain_url.empty() && !toolchain_runs)
      *error += " OpenGP's own compiler needs glibc " + package.toolchain_glibc + " or later, which this system lacks.";
  }
  return false;
}

bool uses_toolchain(const Package& package, const std::string& cxx) {
  if (package.toolchain_url.empty()) return false;
  std::error_code ec;
  return fs::equivalent(os::utf8_path(cxx), toolchain_compiler(package), ec);
}

const GameInfo* identify_image(const Package& package, const std::string& image) {
  disc::Image img;
  if (!img.open(image, nullptr)) return nullptr;
  for (const GameInfo& g : package.games)
    if (g.id == img.game_id()) return &g;
  // A placeholder header (some converted dumps say "RELSAB"): go by the executable.
  const std::string sha1 = disc::dol_sha1(img);
  for (const GameInfo& g : package.games)
    if (!sha1.empty() && g.dol_sha1 == sha1) return &g;
  return nullptr;
}

bool check_writable(const fs::path& home, std::string* error) {
  const fs::path test = home / "build" / "write-test";
  std::string why;
  if (os::write_file_atomically(utf8(test), "ok", 2, &why)) {
    std::error_code ec;
    fs::remove(test, ec);
    return true;
  }
  // The folder once, in the system's style; the reason without the file's path.
  fs::path shown = home.lexically_normal();
  shown.make_preferred();
  if (const auto colon = why.rfind(": "); why.rfind("cannot write ", 0) == 0 && colon != std::string::npos)
    why = why.substr(colon + 2);
  while (!why.empty() && (why.back() == '.' || why.back() == ' ')) why.pop_back();  // the system's full stop
  if (error)
    *error = "OpenGP cannot write to its folder, " + utf8(shown) + " (" + why +
             "). Move the OpenGP folder somewhere you can write to, such as your Documents folder (not Program "
             "Files), and open it again.";
  return false;
}

std::string not_a_package_message(const std::string& error) {
  return error +
         "\n\nOpenGP must be run from its unpacked package folder: unpack the whole OpenGP archive first (on "
         "Windows, right-click the zip and choose Extract All), then run OpenGP from the folder it makes.";
}

Release identify_release(const Package& package, const std::vector<std::uint8_t>& dol) {
  Release r;
  for (const GameInfo& g : package.games) {
    std::string name = text_at(dol, g.release_tag);
    if (name.empty()) continue;
    r.game = &g;
    r.name = std::move(name);
    r.built = build_date(dol);
    break;
  }
  return r;
}

std::string other_release(const Package& package, const std::string& game_id, const std::vector<std::uint8_t>& dol) {
  const std::string sha1 = dol.empty() ? std::string() : disc::to_hex(disc::sha1(dol.data(), dol.size()));
  const Release r = identify_release(package, dol);
  const GameInfo* g = r.game;
  if (!g)
    for (const GameInfo& candidate : package.games)
      if (candidate.id == game_id) g = &candidate;
  if (!g) {
    // Another game, or a placeholder header ("RELSAB") around another game's executable.
    std::string why = "its game is " + game_id + ", not one OpenGP supports";
    for (std::size_t i = 0; i < package.games.size(); ++i)
      why += (i == 0 ? " (" : i + 1 < package.games.size() ? ", " : " or ") + package.games[i].title + ", " +
             package.games[i].id + (i + 1 == package.games.size() ? ")" : "");
    if (!sha1.empty()) why += "; its main.dol's SHA-1 is " + sha1;
    return why;
  }
  std::string why = g->title;
  if (!r.name.empty()) why += " release " + r.name;
  if (!r.built.empty()) why += " (built " + r.built + ")";
  if (sha1.empty()) return why + ", but its main.dol cannot be read";
  const std::string supported =
      g->release + (g->built.empty() ? "" : (g->release.empty() ? "built " : ", built ") + g->built);
  if (!r.name.empty() && r.name == g->release && r.built == g->built)  // the release, with another SHA-1
    return why + ", but its main.dol has been changed or is damaged: its SHA-1 is " + sha1 + ", not " + g->dol_sha1;
  return why + (r.name.empty() ? ", but" : ",") + " not the release OpenGP supports" +
         (supported.empty() ? "" : " (" + supported + ")") + ": its main.dol's SHA-1 is " + sha1 + ", not " +
         g->dol_sha1;
}

std::string why_not_supported(const Package& package, const std::string& image) {
  std::error_code ec;
  const fs::path path = os::utf8_path(image);
  if (!fs::is_regular_file(path, ec)) return "no such file; skipped";
  std::string ext = utf8(path.extension());
  std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return std::tolower(c); });
  if (ext == ".rvz" || ext == ".gcz" || ext == ".wia" || ext == ".ciso" || ext == ".wbfs")
    return "a compressed image; convert it to .iso with Dolphin (see ISO/README.txt)";
  disc::Image img;
  std::string err;
  if (!img.open(image, &err)) {
    // A CHD says what is wrong with it: a CD's, or one that needs its parent.
    if (ext == ".chd" && err.rfind(image + ": ", 0) == 0) return err.substr(image.size() + 2) + "; skipped";
    return "not a GameCube or Triforce disc image; skipped";
  }
  std::vector<std::uint8_t> dol;
  if (!img.read_dol(&dol)) dol.clear();
  return other_release(package, img.game_id(), dol) + "; skipped";
}

std::vector<std::pair<const GameInfo*, std::string>> find_images(const Package& package,
                                                                   const std::vector<std::string>& given,
                                                                   const Reporter& report) {
  std::vector<std::pair<const GameInfo*, std::string>> found;
  auto have = [&](const GameInfo* g) {
    return std::any_of(found.begin(), found.end(), [&](const auto& f) { return f.first == g; });
  };
  if (!given.empty()) {
    for (const std::string& name : given) {
      // Remembered as an absolute path: the game may be started from anywhere.
      std::error_code ec;
      const fs::path absolute = fs::absolute(os::utf8_path(name), ec);
      const std::string image = ec ? name : utf8(absolute.lexically_normal());
      const GameInfo* g = identify_image(package, image);
      if (!g) report.line(image + ": " + why_not_supported(package, image));
      else if (!have(g)) found.emplace_back(g, image);
    }
    return found;
  }
  const fs::path user_dir = package.home / "user";
  for (const GameInfo& g : package.games) {
    const std::string image = app::remembered_image(user_dir, g.id);
    std::error_code ec;
    if (!image.empty() && fs::is_regular_file(os::utf8_path(image), ec) && identify_image(package, image) == &g)
      found.emplace_back(&g, image);
  }
  for (const char* folder : {"ISO", "private"}) {
    std::error_code ec;
    const fs::path dir = package.home / folder;
    if (!fs::is_directory(dir, ec)) continue;
    // Never throws: an unreadable folder in there is skipped.
    for (fs::recursive_directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec), end;
         !ec && it != end; it.increment(ec)) {
      std::string ext = utf8(it->path().extension());
      std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return std::tolower(c); });
      const std::string image = utf8(it->path());
      const std::string name = utf8(it->path().filename());
      const bool compressed = ext == ".rvz" || ext == ".gcz" || ext == ".wia" || ext == ".ciso" || ext == ".wbfs";
      if (ext != ".iso" && ext != ".gcm" && ext != ".chd" && !compressed) continue;
      if (const GameInfo* g = identify_image(package, image)) {
        if (!have(g)) found.emplace_back(g, image);
      } else {
        report.line(name + ": " + why_not_supported(package, image));
      }
    }
  }
  // The package's order: the main game first.
  std::sort(found.begin(), found.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
  return found;
}

bool is_installed(const Package& package, const GameInfo& game) {
  const fs::path exe = package.home / (game.executable + package.executable_suffix);
  std::error_code ec;
  if (!fs::exists(exe, ec)) return false;
  const ProcessResult r = run_process({utf8(exe), "--version"});
  if (r.exit_code != 0) return false;
  // Its version line, which need not come first: the output has what the
  // system prints too. Started from Steam on Linux, the system's loader warns
  // first that it can't load Steam's 32-bit overlay into the game.
  const std::string said = "OpenGP " + package.version + ":";
  for (std::size_t start = 0; start < r.output.size();) {
    if (r.output.compare(start, said.size(), said) == 0) return true;
    const std::size_t end = r.output.find('\n', start);
    if (end == std::string::npos) break;
    start = end + 1;
  }
  return false;
}

bool install_game(const Package& package, const GameInfo& game, const std::string& image, const std::string& cxx,
                  const BuildOptions& options, const Reporter& report, std::string* error) {
  auto fail = [&](const std::string& msg) {
    if (error) *error = msg;
    return false;
  };
  auto cancelled = [&] { return options.cancel && options.cancel->load(); };
  const fs::path work = package.home / "build" / game.id;
  std::error_code ec;
  fs::remove_all(work, ec);
  fs::create_directories(work / "obj", ec);

  // 1. The executable, from the image, checked against the supported release.
  report.line("Reading " + image);
  disc::Image img;
  std::string err;
  if (!img.open(image, &err)) return fail(err);
  std::vector<gekko::u8> dol;
  if (!img.read_dol(&dol)) return fail(image + ": cannot read its main.dol");
  const std::string sha1 = disc::to_hex(disc::sha1(dol.data(), dol.size()));
  if (sha1 != game.dol_sha1) return fail(image + ": " + other_release(package, img.game_id(), dol));
  if (img.game_id() != game.id)
    report.line("Its header says " + img.game_id() + ", but it holds " + game.id + "'s executable: fine.");
  const fs::path dol_path = work / "main.dol";
  if (!os::write_file_atomically(utf8(dol_path), dol.data(), dol.size())) return fail("cannot write " + utf8(dol_path));

  // 2. Recompile it.
  if (cancelled()) return fail("cancelled");
  report.line("Recompiling " + game.title);
  recomp::Config config;
  if (!config.load(utf8(game.dir / "recomp.toml"), &err)) return fail(err);
  config.dol_path = utf8(dol_path);
  config.symbols_path = utf8(game.dir / "config" / "symbols.txt");
  config.output_directory = utf8(work / "generated");
  recomp::Dol rdol;
  recomp::SymbolFile symbols;
  if (!rdol.load(config.dol_path, &err) || !symbols.load(config.symbols_path, &err)) return fail(err);
  recomp::Program program;
  if (!program.build(rdol, &symbols, config, &err)) return fail(err);
  if (!recomp::generate(program, config.output_directory, nullptr, &err)) return fail(err);
  fs::remove(dol_path, ec);
  if (cancelled()) return fail("cancelled");

  // 3. Compile: the hand-written sources first (quick, so problems show at once),
  // then the generated ones.
  const fs::path common = package.sdk / "games" / "common";
  std::vector<fs::path> sources;
  for (const std::string& s : package.common_sources) sources.push_back(common / s);
  for (const std::string& s : package.game_sources) sources.push_back(game.dir / s);
  std::vector<fs::path> generated;
  for (const auto& entry : fs::directory_iterator(work / "generated"))
    if (entry.path().extension() == ".cpp") generated.push_back(entry.path());
  std::sort(generated.begin(), generated.end());
  sources.insert(sources.end(), generated.begin(), generated.end());

  std::vector<std::string> base = {cxx};
  base.insert(base.end(), package.cxx_flags.begin(), package.cxx_flags.end());
  for (const fs::path& inc : {package.sdk / "include", work / "generated", common}) base.push_back("-I" + utf8(inc));
  base.push_back("-DOPENGP_GAME_ID=\"" + game.id + "\"");
  base.push_back("-DOPENGP_GAME_TITLE=\"" + game.title + "\"");
  base.push_back("-DOPENGP_DOL_SHA1=\"" + game.dol_sha1 + "\"");
  // Relative to the package folder, where the game's executable goes, so that
  // the package can be moved: forward slashes, which Windows accepts too.
  const std::u8string symbols_path =
      (game.dir / "config" / "symbols.txt").lexically_relative(package.home).generic_u8string();
  base.push_back("-DOPENGP_SYMBOLS=\"" + std::string(symbols_path.begin(), symbols_path.end()) + "\"");
  std::vector<std::vector<std::string>> commands;
  std::vector<std::string> objects;
  for (std::size_t i = 0; i < sources.size(); ++i) {
    const std::string obj = utf8(work / "obj" / (std::to_string(i) + "_" + utf8(sources[i].stem()) + ".o"));
    std::vector<std::string> c = base;
    c.insert(c.end(), {"-c", utf8(sources[i]), "-o", obj});
    commands.push_back(std::move(c));
    objects.push_back(obj);
  }
  const unsigned jobs = options.jobs ? options.jobs : std::max(1u, std::thread::hardware_concurrency());
  report.line("Compiling " + std::to_string(sources.size()) + " files (" + std::to_string(jobs) + " at a time)");
  std::size_t finished = 0;
  std::string compile_error;
  report.progress(0);
  const bool compiled = run_parallel(commands, jobs, [&](std::size_t i, const ProcessResult& r) {
    ++finished;
    report.progress(static_cast<double>(finished) / commands.size());
    if (r.exit_code != 0) {
      compile_error = utf8(sources[i]) + ":\n" + r.output;
      return false;
    }
    return !cancelled();
  });
  if (cancelled()) return fail("cancelled");
  if (!compiled) return fail("compiling failed: " + compile_error);

  // 4. Link, to a temporary name first (the game may be running).
  report.line("Linking");
  const fs::path exe = package.home / (game.executable + package.executable_suffix);
  const fs::path tmp = work / (game.executable + package.executable_suffix);
  std::vector<std::string> link = {cxx};
  link.insert(link.end(), objects.begin(), objects.end());
  link.insert(link.end(), package.link_flags.begin(), package.link_flags.end());
  if (!package.toolchain_link_flags.empty() && uses_toolchain(package, cxx))
    link.insert(link.end(), package.toolchain_link_flags.begin(), package.toolchain_link_flags.end());
  if (package.link_group) link.push_back("-Wl,--start-group");
  for (const std::string& lib : package.libs) link.push_back(utf8(package.sdk / lib));
  if (package.link_group) link.push_back("-Wl,--end-group");
  link.insert(link.end(), package.system_libs.begin(), package.system_libs.end());
  link.insert(link.end(), {"-o", utf8(tmp)});
  if (const ProcessResult r = run_process(link); r.exit_code != 0) return fail("linking failed:\n" + r.output);
  fs::rename(tmp, exe, ec);
  if (ec) return fail("cannot replace " + utf8(exe) + " (is the game running?): " + ec.message());

  if (!app::remember_image(package.home / "user", game.id, image, &err)) report.line(err);
  if (!options.keep_build) fs::remove_all(work, ec);
  report.line(game.title + " is ready: " + utf8(exe));
  return true;
}

}  // namespace installer
