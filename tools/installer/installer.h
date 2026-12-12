// SPDX-License-Identifier: GPL-3.0-or-later
//
// The installer builds each game on the player's machine from their own disc
// image: it checks the image's main.dol, recompiles it with gekkorecomp,
// compiles the result with a C++ compiler and links it with the prebuilt
// runtime. Nothing derived from a game is part of the package.
//
// The package (see docs/packaging.md):
//   OpenGP[.exe]            the launcher, which uses this library (OpenGP.app on macOS)
//   opengp-cli[.exe]        this library's command-line program
//   sdk/package.toml        version, compiler and linker settings
//   sdk/include/            the runtime's headers
//   sdk/lib/                the runtime, as static libraries
//   sdk/games/<game>/       game.toml, recomp.toml, config/symbols.txt, patches.cpp
//   sdk/games/common/       main.cpp and the code the games share
//   toolchain/              the compiler, downloaded on first use (Windows; Linux
//                           when the system has none that can build, and in
//                           ~/.local/share/OpenGP/toolchain/ instead when the
//                           package's drive cannot hold symbolic links)
//   opengp-<game>[.exe]     the games, once built
//   user/                   settings and saves
#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace installer {

namespace fs = std::filesystem;

struct GameInfo {
  fs::path dir;  // sdk/games/<game>
  std::string id, title, dol_sha1, executable;
  // Each release's main.dol names it in text that starts with release_tag
  // ("MK2100-4-NA-"); the supported release is `release` ("MK2100-4-NA-MPR0-A36"),
  // built on `built` ("2007-02-06"). Empty in a package from before 1.1.1.
  std::string release_tag, release, built;
};

// A game's game.toml, from its folder `dir`.
bool read_game(const fs::path& dir, GameInfo* game, std::string* error);

struct Package {
  fs::path home;  // the package's folder
  fs::path sdk;   // home/sdk
  std::string version;
  // A compiler to download on first use (Windows), or none.
  std::string toolchain_url, toolchain_sha256, toolchain_dir, toolchain_cxx;
  std::string toolchain_size;                  // the download's size, for the player ("about 190 MB")
  std::vector<std::string> toolchain_exclude;  // archive paths not extracted
  // Only when no compiler on PATH can build a program (Linux: SteamOS has a
  // compiler but not the C library's headers); else always.
  bool toolchain_fallback = false;
  // Link flags for games built with the toolchain (Linux: its own C++ runtime,
  // linked in, as the system's may be older).
  std::vector<std::string> toolchain_link_flags;
  // The glibc the games it builds need ("2.36"), if any: a fallback toolchain
  // is not used on a system with an older one.
  std::string toolchain_glibc;
  // Compilers to look for on PATH (Linux).
  std::vector<std::string> cxx_candidates;
  std::vector<std::string> cxx_flags, link_flags, libs, system_libs;
  std::string executable_suffix;  // ".exe" on Windows
  // The games' hand-written sources: in sdk/games/common/, and in each game's folder.
  std::vector<std::string> common_sources, game_sources;
  bool link_group = true;         // wrap the libraries in --start-group/--end-group (not Apple's linker)
  std::vector<GameInfo> games;    // the main game (GP 2) first
};

bool load_package(const fs::path& home, Package* package, std::string* error);

// Progress reports: lines of text, and the fraction of the current step done.
struct Reporter {
  std::function<void(const std::string& line)> line;
  std::function<void(double fraction)> progress;
};

// The C++ compiler to build with: `requested` if given, else the package's
// toolchain (downloaded and unpacked first if needed), else one on PATH. A
// fallback toolchain comes after PATH: it is downloaded only when no compiler
// there can build a program.
bool find_compiler(const Package& package, const std::string& requested, const Reporter& report, std::string* cxx,
                   std::string* error);

// Whether `cxx` is the package's downloaded toolchain (whose games link with
// its link_flags too).
bool uses_toolchain(const Package& package, const std::string& cxx);

// The game an image holds, if it is one of the package's: by the ID in its
// header, else (a placeholder header) by its main.dol's SHA-1. Use
// install_game, which checks the SHA-1 in any case, to tell whether it is the
// supported release.
const GameInfo* identify_image(const Package& package, const std::string& image);

// The images found for each game: the ones given, else the one each game was
// built from before (user/images.toml), then those in ISO/ and private/.
// Games without an image are left out.
std::vector<std::pair<const GameInfo*, std::string>> find_images(const Package& package,
                                                                   const std::vector<std::string>& given,
                                                                   const Reporter& report);

// Why `image` is not one of the package's games, for the player: no such
// file, a compressed image (with how to convert it), not a disc image, another
// release of a game (see other_release), or another game or region (naming the
// games needed). Ends "; skipped".
std::string why_not_supported(const Package& package, const std::string& image);

// What a main.dol says it is: the package's game it is a release of (by the
// game's release_tag; null if none), the release's name and the day it was
// built ("YYYY-MM-DD"), each "" where it doesn't say.
struct Release {
  const GameInfo* game = nullptr;
  std::string name, built;
};
Release identify_release(const Package& package, const std::vector<std::uint8_t>& dol);

// Why an image with this header ID and main.dol (empty if it can't be read)
// can't be built, for the player, when it isn't the supported release of a
// game: which game and release it holds and when it was built, the release
// OpenGP supports, and the SHA-1s. For example "Mario Kart Arcade GP 2 release
// MK2100-4-NA-MPR0-B00 (built 2007-08-20), not the release OpenGP supports
// (MK2100-4-NA-MPR0-A36, built 2007-02-06): its main.dol's SHA-1 is 5c5b...,
// not 2969...". Another game: "its game is GTST01, not one OpenGP supports
// (...)".
std::string other_release(const Package& package, const std::string& game_id, const std::vector<std::uint8_t>& dol);

// Whether the package folder `home` can be written to (the games, their
// compiler, the build and the saves all go there): false with the message to
// show the player, which says where to move it.
bool check_writable(const fs::path& home, std::string* error);

// What to tell a player whose package could not be loaded (`error`, from
// load_package): most often OpenGP was opened from inside its zip.
std::string not_a_package_message(const std::string& error);

// Whether the game is already built by this version of the package.
bool is_installed(const Package& package, const GameInfo& game);

struct BuildOptions {
  unsigned jobs = 0;        // 0: one per CPU thread
  bool keep_build = false;  // keep the generated sources and objects (build/<id>/)
  // Set from another thread to stop the build (the compiler runs that have
  // started still finish); install_game then fails with "cancelled".
  const std::atomic<bool>* cancel = nullptr;
};

// Builds the game from `image` into home/<executable>.
bool install_game(const Package& package, const GameInfo& game, const std::string& image, const std::string& cxx,
                  const BuildOptions& options, const Reporter& report, std::string* error);

}  // namespace installer
