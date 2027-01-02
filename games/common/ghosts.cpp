// SPDX-License-Identifier: GPL-3.0-or-later

#include "ghosts.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <system_error>

#include "os/atomic_file.h"
#include "os/utf8.h"
#include "ppc/memory.h"
#include "status.h"

namespace ghosts {

namespace {

using gekko::u8;
using gekko::u16;
using gekko::u32;

// The file: a 32-byte header (little-endian), then the frames as the game
// reads them (big-endian floats).
//   0 "OGPGHOST"  8 version (u16)  10 header size (u16)  12 game ID (6 bytes)
//   18 course  19 flags (1: reverse)  20 engine  21 character  22 kart  23 0
//   24 time in ms (u32)  28 frames (u32)
constexpr char kMagic[8] = {'O', 'G', 'P', 'G', 'H', 'O', 'S', 'T'};
constexpr u16 kVersion = 1;
constexpr std::size_t kHeaderSize = 32;
constexpr std::size_t kIdSize = 6;
constexpr std::size_t kMaxSize = kHeaderSize + kMaxFrames * kFrameSize;

void put16(u8* p, u16 v) {
  p[0] = static_cast<u8>(v);
  p[1] = static_cast<u8>(v >> 8);
}
void put32(u8* p, u32 v) {
  for (int i = 0; i < 4; ++i) p[i] = static_cast<u8>(v >> (8 * i));
}
u16 get16(const u8* p) { return static_cast<u16>(p[0] | p[1] << 8); }
u32 get32(const u8* p) { return u32{p[0]} | u32{p[1]} << 8 | u32{p[2]} << 16 | u32{p[3]} << 24; }

bool file_size_of(std::FILE* f, std::size_t* size) {
#ifdef _WIN32
  if (_fseeki64(f, 0, SEEK_END) != 0) return false;
  const long long sz = _ftelli64(f);
  if (sz < 0 || _fseeki64(f, 0, SEEK_SET) != 0) return false;
#else
  if (std::fseek(f, 0, SEEK_END) != 0) return false;
  const long sz = std::ftell(f);
  if (sz < 0 || std::fseek(f, 0, SEEK_SET) != 0) return false;
#endif
  *size = static_cast<std::size_t>(sz);
  return true;
}

bool parse_header(const GameInfo& game, const u8* h, std::size_t file_size, Run* run, u32* count,
                  std::string* error) {
  auto fail = [&](const char* why) {
    if (error) *error = why;
    return false;
  };
  if (file_size > kMaxSize) return fail("too large");
  if (file_size < kHeaderSize || std::memcmp(h, kMagic, sizeof kMagic) != 0) return fail("not a ghost");
  if (get16(h + 8) != kVersion || get16(h + 10) != kHeaderSize) return fail("from another version of OpenGP");
  if (std::memcmp(h + 12, game.id, kIdSize) != 0) return fail("for another game");
  Run r;
  r.course = h[18];
  r.reverse = (h[19] & 1) != 0;
  r.engine = h[20];
  r.character = h[21];
  r.kart = h[22];
  r.time_ms = get32(h + 24);
  const u32 frames = get32(h + 28);
  if (r.course >= game.courses || r.engine > 2 || r.character >= game.characters || r.kart > 3 ||
      r.time_ms == 0 || frames == 0 || frames > kMaxFrames)
    return fail("damaged");
  if (file_size != kHeaderSize + std::size_t{frames} * kFrameSize) return fail("cut short");
  *run = std::move(r);
  *count = frames;
  return true;
}

// Reads and validates only the 32-byte header and file size (no frame load or
// heap allocation), used when checking whether a finished run beats the best.
bool read_header(const GameInfo& game, const std::filesystem::path& path, Run* run) {
  std::FILE* f = os::fopen_utf8(os::utf8(path), "rb");
  if (!f) return false;
  std::size_t size = 0;
  u8 h[kHeaderSize];
  const bool sized = file_size_of(f, &size);
  const bool got_header = sized && size >= kHeaderSize && size <= kMaxSize &&
                          std::fread(h, 1, kHeaderSize, f) == kHeaderSize;
  std::fclose(f);
  if (!got_header) return false;
  u32 count = 0;
  return parse_header(game, h, size, run, &count, nullptr);
}

u32 word(const u8* base, u32 address) { return ppc::load_be<u32>(base + address); }

u32 float_bits(float f) {
  u32 bits;
  std::memcpy(&bits, &f, sizeof bits);
  return bits;
}

std::string course_name(int course, bool reverse) {
  const auto& c = game_status::kCupNames[static_cast<std::size_t>(course / 2)].courses[course % 2];
  return std::string(c.name) + (reverse ? " (reverse)" : "");
}

enum class Kind { None, Staff, Best };
constexpr const char* kKindNames[] = {"none", "staff", "your best"};

// This Time Attack.
struct State {
  app::GhostSetup setup;
  GameInfo game = kGp2;
  bool active = false;  // a Time Attack at the class with staff ghosts
  int course = 0;
  bool reverse = false;
  u32 index = 0;  // the course's index on the card: (cup - 1) * 4 + reverse * 2 + long
  bool was_unlocked = false, was_beaten = false;  // the staff ghost, on the card as the run started
  Kind kind = Kind::None;
  Run ghost;  // the player's best, raced
  bool forced = false;  // the card's unlocked byte was changed for TaMode_Init
  u8 card_byte = 0;     // ... from this
  bool ghost_on_cleared = false;  // TaMode's ghost byte, until the result is done
  bool disc_frames = false;       // the run's frames couldn't be given: the disc's are raced

  // The player's run.
  bool recording = false;
  int character = 0, kart = 0;
  std::vector<u8> frames;
  u8 frame[kFrameSize] = {};
  u32 coins = 0;
  bool finished = false;
  u32 time_ms = 0;
};
State g;

bool load_for_course(const std::filesystem::path& dir, Run* run) {
  if (dir.empty()) return false;
  const std::filesystem::path path = dir / file_name(g.game, g.course, g.reverse);
  std::error_code ec;
  if (!std::filesystem::exists(path, ec)) return false;
  std::string error;
  if (!read(g.game, path, run, &error)) {
    std::fprintf(stderr, "[opengp] ghost %s: %s\n", os::utf8(path).c_str(), error.c_str());
    return false;
  }
  if (run->course != g.course || run->reverse != g.reverse || run->engine != g.game.engine) {
    std::fprintf(stderr, "[opengp] ghost %s: for another course\n", os::utf8(path).c_str());
    return false;
  }
  return true;
}

void notify(const std::string& message) {
  if (g.setup.notify) g.setup.notify(message);  // printed there too
  else std::fprintf(stderr, "[opengp] %s\n", message.c_str());
}

// Keeps the run if it is the player's best on its course.
void keep_if_best() {
  if (g.setup.own.empty() || g.frames.empty() || g.time_ms == 0) return;
  Run run;
  run.course = g.course;
  run.reverse = g.reverse;
  run.engine = g.game.engine;
  run.character = g.character;
  run.kart = g.kart;
  run.time_ms = g.time_ms;
  run.frames = std::move(g.frames);
  g.frames.clear();
  const std::filesystem::path path = g.setup.own / file_name(g.game, run.course, run.reverse);
  Run best;
  if (read_header(g.game, path, &best) && best.time_ms <= run.time_ms) return;
  std::string error;
  if (!write(g.game, path, run, &error)) {
    notify("Couldn't save your ghost: " + error);
    return;
  }
  notify("New best: " + course_name(run.course, run.reverse) + " " + format_time(run.time_ms));
}

}  // namespace

std::string file_name(const GameInfo& game, int course, bool reverse) {
  if (course < 0 || course >= game.courses) return {};
  std::string name = game_status::kCupNames[static_cast<std::size_t>(course / 2)].courses[course % 2].image;
  if (name.rfind("course_", 0) == 0) name.erase(0, 7);
  if (reverse) name += "_reverse";
  return name + "_" + game.engine_name + ".ghost";
}

bool read(const GameInfo& game, const std::filesystem::path& path, Run* run, std::string* error) {
  auto fail = [&](const char* why) {
    if (error) *error = why;
    return false;
  };
  std::FILE* f = os::fopen_utf8(os::utf8(path), "rb");
  if (!f) return fail("can't be opened");
  std::size_t size = 0;
  if (!file_size_of(f, &size)) {
    std::fclose(f);
    return fail("can't be opened");
  }
  if (size > kMaxSize) {
    std::fclose(f);
    return fail("too large");
  }
  u8 h[kHeaderSize];
  if (size < kHeaderSize || std::fread(h, 1, kHeaderSize, f) != kHeaderSize) {
    std::fclose(f);
    return fail("not a ghost");
  }
  Run r;
  u32 count = 0;
  if (!parse_header(game, h, size, &r, &count, error)) {
    std::fclose(f);
    return false;
  }
  const std::size_t body = std::size_t{count} * kFrameSize;
  r.frames.resize(body);
  const std::size_t got = std::fread(r.frames.data(), 1, body, f);
  std::fclose(f);
  if (got != body) return fail("cut short");
  *run = std::move(r);
  return true;
}

bool write(const GameInfo& game, const std::filesystem::path& path, const Run& run, std::string* error) {
  std::vector<u8> data(kHeaderSize + run.frames.size());
  u8* h = data.data();
  std::memcpy(h, kMagic, sizeof kMagic);
  put16(h + 8, kVersion);
  put16(h + 10, kHeaderSize);
  std::memcpy(h + 12, game.id, kIdSize);
  h[18] = static_cast<u8>(run.course);
  h[19] = run.reverse ? 1 : 0;
  h[20] = static_cast<u8>(run.engine);
  h[21] = static_cast<u8>(run.character);
  h[22] = static_cast<u8>(run.kart);
  put32(h + 24, run.time_ms);
  put32(h + 28, static_cast<u32>(run.frame_count()));
  std::copy(run.frames.begin(), run.frames.end(), data.begin() + kHeaderSize);
  return os::write_file_atomically(os::utf8(path), data.data(), data.size(), error);
}

std::string format_time(u32 ms) {
  char text[32];
  std::snprintf(text, sizeof text, "%u'%02u\"%03u", ms / 60000, ms / 1000 % 60, ms % 1000);
  return text;
}

void set(const app::GhostSetup& setup) { g.setup = setup; }

void before_init(u8* base, const Layout& l) {
  g.active = g.recording = g.finished = g.forced = g.ghost_on_cleared = g.disc_frames = false;
  g.kind = Kind::None;
  g.frames.clear();
  g.ghost = {};
  g.coins = 0;
  g.time_ms = 0;
  g.game = l.game;
  const u32 cup = word(base, l.cup);
  if (word(base, l.engine) != static_cast<u32>(l.game.engine) || cup < 1 || cup > static_cast<u32>(l.game.courses / 2))
    return;
  const u32 second = word(base, l.long_layout) ? 1 : 0;
  g.reverse = word(base, l.reverse) != 0;
  g.course = static_cast<int>((cup - 1) * 2 + second);
  g.index = (cup - 1) * 4 + (g.reverse ? 2 : 0) + second;
  g.active = g.recording = true;
  const u32 unlocked = l.card + l.unlocked + g.index;
  g.was_unlocked = base[unlocked] == 1;  // as TaMode_Init reads it
  g.was_beaten = base[l.card + l.beaten + g.index] != 0;

  const app::GhostChoice choice = g.setup.choice ? g.setup.choice() : app::GhostChoice::Staff;
  if (choice == app::GhostChoice::Best && load_for_course(g.setup.own, &g.ghost))
    g.kind = Kind::Best;
  else if (choice != app::GhostChoice::Off && g.was_unlocked)
    g.kind = Kind::Staff;  // also for Best with no run saved yet
  // TaMode_Init races a ghost when the card's byte says the staff ghost is unlocked.
  const bool race = g.kind != Kind::None;
  if (race != g.was_unlocked) {
    g.forced = true;
    g.card_byte = base[unlocked];
    base[unlocked] = race ? 1 : 0;
  }
}

void after_init(u8* base, const Layout& l) {
  if (!g.active) return;
  if (g.forced) base[l.card + l.unlocked + g.index] = g.card_byte;
  if (g.kind == Kind::Best) {
    if (word(base, l.ghost_car) == 0) {
      g.kind = Kind::None;
    } else if (!g.disc_frames) {
      ppc::store_be<u32>(base + l.ghost_count, static_cast<u32>(g.ghost.frame_count()));
    }
  }
  std::fprintf(stderr, "[opengp] Time Attack ghost on %s: %s\n", course_name(g.course, g.reverse).c_str(),
               kKindNames[static_cast<int>(g.kind)]);
}

void on_player_kart(int character, int kart) {
  g.character = character;
  g.kart = kart;
}

void on_ghost_kart(int* character, int* kart) {
  if (!g.active || g.kind != Kind::Best) return;
  *character = g.ghost.character;
  // The card's own kart has the standard kart's handling (GetKartParamBlock), and
  // would be drawn as this player's.
  *kart = g.ghost.kart == 1 ? 0 : g.ghost.kart;
}

const std::vector<u8>* frames() {
  if (!g.active || g.kind != Kind::Best) return nullptr;
  return &g.ghost.frames;
}

void frames_refused() {
  std::fprintf(stderr, "[opengp] no room for the ghost's frames: the disc's ghost races\n");
  g.disc_frames = true;
}

void before_frame() { std::memset(g.frame, 0, sizeof g.frame); }

void on_input(float steering, float gas, float brake, bool started) {
  if (!g.recording) return;
  ppc::store_be<u32>(g.frame + 0, float_bits(steering));
  ppc::store_be<u32>(g.frame + 4, float_bits(gas));
  ppc::store_be<u32>(g.frame + 8, float_bits(brake));
  g.frame[12] = started ? 1 : 0;
}

void on_item_used() {
  if (g.recording) g.frame[13] = 1;
}

void after_frame(u8* base, const Layout& l) {
  if (g.ghost_on_cleared) {
    base[l.ghost_on] = 1;
    g.ghost_on_cleared = false;
  }
  if (!g.recording) return;
  // The coins picked up this frame, which the ghost adds to its own.
  const u32 car = word(base, l.player_car);
  const u32 object = car ? word(base, car + l.car_object) : 0;
  const u32 coins = object ? word(base, object + l.coins) : g.coins;
  const int picked = std::clamp(static_cast<int>(coins - g.coins), -128, 127);
  g.coins = coins;
  g.frame[14] = static_cast<u8>(static_cast<gekko::s8>(picked));
  if (g.frames.size() / kFrameSize >= kMaxFrames) {
    g.recording = false;  // too long to keep
    g.frames.clear();
    return;
  }
  g.frames.insert(g.frames.end(), std::begin(g.frame), std::end(g.frame));
  if (g.finished) {
    g.recording = false;
    keep_if_best();
  }
}

void on_finish(u8* base, const Layout& l, double seconds) {
  if (!g.active || g.finished) return;
  g.finished = true;
  g.time_ms = static_cast<u32>(std::max(seconds, 0.0) * 1000.0);  // cut to the millisecond, as the game shows it
  // The player's best on a course whose staff ghost is locked: the result would
  // count it as the staff ghost and skip the target time. With TaMode's ghost
  // byte clear it takes the arcade's no-ghost path (the target time unlocks the
  // staff ghost); the byte comes back after the frame, for the ghost to drive on.
  if (g.kind == Kind::Best && !g.was_unlocked) {
    base[l.ghost_on] = 0;
    g.ghost_on_cleared = true;
  }
}

bool counts_as_staff() { return !g.active || g.kind == Kind::Staff; }

bool counts_target_time() { return !g.active || !g.was_unlocked; }

}  // namespace ghosts
