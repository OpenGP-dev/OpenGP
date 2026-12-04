// SPDX-License-Identifier: GPL-3.0-or-later
// Time Attack ghosts (games/common/ghosts.h): the file, the choice of ghost,
// the card's bytes and recording, on synthetic memory (no game data).
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest.h>

#include <cstring>
#include <fstream>
#include <string>
#include <vector>

#include "ghosts.h"
#include "ppc/memory.h"
#include "test_temp.h"

namespace {

using gekko::u8;
using gekko::u32;
namespace fs = std::filesystem;

// GP 2's Time Attack globals, at small addresses in a test memory.
constexpr ghosts::Layout kLayout{
    .cup = 0x00,
    .long_layout = 0x04,
    .reverse = 0x08,
    .engine = 0x0C,
    .position = 0x10,
    .card = 0x100,
    .unlocked = 0x48,
    .beaten = 0x88,
    .ghost_on = 0x20,
    .ghost_car = 0x24,
    .ghost_count = 0x28,
    .player_car = 0x2C,
    .car_object = 0x2C,
    .coins = 0x2CC,
};
constexpr u32 kPlayer = 0x400, kRender = 0x800;

ghosts::Run run_of(int frames, u32 time_ms, int character = 3) {
  ghosts::Run run;
  run.course = 12;  // Yoshi Park 1
  run.character = character;
  run.kart = 2;
  run.time_ms = time_ms;
  for (int i = 0; i < frames; ++i)
    for (std::size_t b = 0; b < ghosts::kFrameSize; ++b) run.frames.push_back(static_cast<u8>(i + b));
  return run;
}

struct Game {
  std::vector<u8> memory = std::vector<u8>(0x1000);
  u8* base = memory.data();
  fs::path own, expert;
  app::GhostChoice choice = app::GhostChoice::Auto;
  std::vector<std::string> notices;

  explicit Game(const std::string& name) {
    own = opengp_test::temp_dir(name + "_own");
    expert = opengp_test::temp_dir(name + "_expert");
    ghosts::set({own, expert, [this] { return choice; }, [this](const std::string& m) { notices.push_back(m); }});
    // A 150cc Time Attack on the Yoshi Cup's first course (cup 7).
    ppc::store_be<u32>(base + kLayout.cup, 7);
    ppc::store_be<u32>(base + kLayout.engine, ghosts::k150cc);
    ppc::store_be<u32>(base + kLayout.player_car, kPlayer);
    ppc::store_be<u32>(base + kPlayer + kLayout.car_object, kRender);
  }
  ~Game() { ghosts::set({}); }

  u8& unlocked() { return base[kLayout.card + kLayout.unlocked + 24]; }  // (7 - 1) * 4
  u8& beaten() { return base[kLayout.card + kLayout.beaten + 24]; }

  // TaMode_Init: the game makes the ghost's kart if the card's byte is 1.
  u8 start() {
    ghosts::before_init(base, kLayout);
    const u8 raced = unlocked() == 1;
    base[kLayout.ghost_on] = raced;
    ppc::store_be<u32>(base + kLayout.ghost_car, raced ? 0x900 : 0);
    ppc::store_be<u32>(base + kLayout.ghost_count, raced ? 7400 : 0);
    ghosts::after_init(base, kLayout);
    return raced;
  }
  void frame(float steering, int coins = 0, bool item = false) {
    ghosts::before_frame();
    ghosts::on_input(steering, 1.0f, 0.0f, true);
    if (item) ghosts::on_item_used();
    ppc::store_be<u32>(base + kRender + kLayout.coins, static_cast<u32>(coins));
    ghosts::after_frame(base, kLayout);
  }
  void finish(double seconds, bool ahead = false) {
    ghosts::before_frame();
    ghosts::on_input(0.5f, 1.0f, 0.0f, true);
    ppc::store_be<u32>(base + kLayout.position, ahead ? 0 : 1);
    ghosts::on_finish(base, kLayout, seconds);
    ghosts::after_frame(base, kLayout);
  }
  u32 count() const { return ppc::load_be<u32>(base + kLayout.ghost_count); }
};

}  // namespace

TEST_CASE("a ghost file round-trips, and damaged ones are refused") {
  const fs::path dir = opengp_test::temp_dir("ghost_file");
  const ghosts::Run run = run_of(100, 83456);
  std::string error;
  REQUIRE(ghosts::write(dir / "a.ghost", run, &error));
  ghosts::Run back;
  REQUIRE(ghosts::read(dir / "a.ghost", &back, &error));
  CHECK(back.course == 12);
  CHECK(!back.reverse);
  CHECK(back.engine == ghosts::k150cc);
  CHECK(back.character == 3);
  CHECK(back.kart == 2);
  CHECK(back.time_ms == 83456u);
  CHECK(back.frames == run.frames);

  std::vector<char> bytes(fs::file_size(dir / "a.ghost"));
  std::ifstream(dir / "a.ghost", std::ios::binary).read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
  auto refused = [&](std::vector<char> data, const char* why) {
    std::ofstream(dir / "b.ghost", std::ios::binary | std::ios::trunc).write(data.data(), static_cast<std::streamsize>(data.size()));
    CHECK(!ghosts::read(dir / "b.ghost", &back, &error));
    CHECK(error == why);
  };
  refused(std::vector<char>(bytes.begin(), bytes.end() - 1), "cut short");
  auto other_game = bytes;
  other_game[17] = '1';  // GGPE01
  refused(other_game, "for another game");
  auto not_one = bytes;
  not_one[0] = 'X';
  refused(not_one, "not a ghost");
  auto bad_course = bytes;
  bad_course[18] = 16;
  refused(bad_course, "damaged");
  CHECK(!ghosts::read(dir / "missing.ghost", &back, &error));
}

TEST_CASE("ghost files are named after their course") {
  CHECK(ghosts::file_name(0, false, 2) == "mario_highway_150cc.ghost");
  CHECK(ghosts::file_name(12, true, 2) == "yoshi_park_1_reverse_150cc.ghost");
  CHECK(ghosts::file_name(15, false, 1) == "waluigi_stadium_100cc.ghost");
  CHECK(ghosts::file_name(16, false, 2).empty());
  CHECK(ghosts::format_time(83456) == "1'23\"456");
  CHECK(ghosts::format_time(5007) == "0'05\"007");
}

TEST_CASE("the player's best run is kept") {
  Game g("ghost_best");
  CHECK(g.start() == 0);  // a locked course: no ghost
  g.frame(0.25f);
  g.frame(-0.5f, 1, true);
  g.finish(75.5);
  ghosts::Run best;
  const fs::path path = g.own / "yoshi_park_1_150cc.ghost";
  REQUIRE(ghosts::read(path, &best, nullptr));
  CHECK(best.time_ms == 75500u);
  CHECK(best.course == 12);
  REQUIRE(best.frame_count() == 3);
  // The game's frame: big-endian floats, the countdown flag, an item, the coins picked up.
  CHECK(ppc::load_be<u32>(best.frames.data() + 16) == 0xBF000000u);  // -0.5
  CHECK(best.frames[16 + 12] == 1);
  CHECK(best.frames[16 + 13] == 1);
  CHECK(best.frames[16 + 14] == 1);
  CHECK(best.frames[13] == 0);
  REQUIRE(g.notices.size() == 1);
  CHECK(g.notices[0] == "New best: Yoshi Park 1 1'15\"500");

  // A slower run doesn't replace it; a faster one does.
  g.start();
  g.frame(0.0f);
  g.finish(80.0);
  REQUIRE(ghosts::read(path, &best, nullptr));
  CHECK(best.time_ms == 75500u);
  g.start();
  g.finish(70.0);
  REQUIRE(ghosts::read(path, &best, nullptr));
  CHECK(best.time_ms == 70000u);
  CHECK(best.frame_count() == 1);
}

TEST_CASE("not at 150cc: no ghost, nothing recorded") {
  Game g("ghost_100cc");
  ppc::store_be<u32>(g.base + kLayout.engine, 1);
  g.unlocked() = 1;
  g.start();
  CHECK(ghosts::frames() == nullptr);
  g.frame(0.0f);
  g.finish(70.0);
  CHECK(fs::is_empty(g.own));
  CHECK(ghosts::counts_as_staff());
  CHECK(ghosts::counts_target_time());
}

TEST_CASE("auto: the staff ghost, then the expert ghost once it is beaten") {
  Game g("ghost_auto");
  REQUIRE(ghosts::write(g.expert / "yoshi_park_1_150cc.ghost", run_of(50, 60000, 8), nullptr));

  // Locked: the arcade's rule, no ghost.
  CHECK(g.start() == 0);
  CHECK(g.unlocked() == 0);
  CHECK(ghosts::frames() == nullptr);
  CHECK(ghosts::counts_target_time());

  // Unlocked: Namco's ghost, from the disc; beating it counts on the card.
  g.unlocked() = 1;
  CHECK(g.start() == 1);
  CHECK(ghosts::frames() == nullptr);
  CHECK(g.count() == 7400u);
  int character = 4, kart = 3;
  ghosts::on_ghost_kart(&character, &kart);
  CHECK(character == 4);
  CHECK(kart == 3);
  CHECK(ghosts::counts_as_staff());
  CHECK(!ghosts::counts_target_time());
  g.finish(65.0, true);
  REQUIRE(g.notices.size() == 2);
  CHECK(g.notices[0] == "Expert ghost unlocked: Yoshi Park 1");

  // Beaten: the expert ghost, which doesn't count as the staff ghost.
  g.beaten() = 1;
  g.notices.clear();
  CHECK(g.start() == 1);
  REQUIRE(ghosts::frames() != nullptr);
  CHECK(ghosts::frames()->size() == 50 * ghosts::kFrameSize);
  CHECK(g.count() == 50u);
  ghosts::on_ghost_kart(&character, &kart);
  CHECK(character == 8);
  CHECK(kart == 2);
  CHECK(!ghosts::counts_as_staff());
  g.finish(59.0, true);
  CHECK(g.base[kLayout.ghost_on] == 1);
  REQUIRE(!g.notices.empty());
  CHECK(g.notices[0] == "You beat the expert ghost!");
}

TEST_CASE("the staff ghost beaten with no expert ghost: no notice of one") {
  Game g("ghost_no_expert");
  g.unlocked() = 1;
  g.start();
  g.finish(65.0, true);
  REQUIRE(g.notices.size() == 1);
  CHECK(g.notices[0].rfind("New best", 0) == 0);
}

TEST_CASE("your best on a locked course: raced, and the target time still unlocks the staff ghost") {
  Game g("ghost_own");
  g.choice = app::GhostChoice::Best;
  REQUIRE(ghosts::write(g.own / "yoshi_park_1_150cc.ghost", run_of(20, 90000, 1), nullptr));
  // The card's byte is 1 while TaMode_Init reads it, and put back after.
  CHECK(g.start() == 1);
  CHECK(g.unlocked() == 0);
  REQUIRE(ghosts::frames() != nullptr);
  CHECK(g.count() == 20u);
  CHECK(!ghosts::counts_as_staff());
  CHECK(ghosts::counts_target_time());
  // At the finish, the result sees no ghost (the target time's path), then the ghost drives on.
  ghosts::before_frame();
  ppc::store_be<u32>(g.base + kLayout.position, 0);
  ghosts::on_finish(g.base, kLayout, 85.0);
  CHECK(g.base[kLayout.ghost_on] == 0);
  ghosts::after_frame(g.base, kLayout);
  CHECK(g.base[kLayout.ghost_on] == 1);
}

TEST_CASE("off: no ghost even when unlocked, and the card stays as it was") {
  Game g("ghost_off");
  g.choice = app::GhostChoice::Off;
  g.unlocked() = 1;
  g.beaten() = 1;
  CHECK(g.start() == 0);
  CHECK(g.unlocked() == 1);  // put back
  CHECK(g.beaten() == 1);
  CHECK(ghosts::frames() == nullptr);
  CHECK(!ghosts::counts_target_time());  // beating the target time again isn't counted again
}
