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
    .game = ghosts::kGp2,
    .cup = 0x00,
    .long_layout = 0x04,
    .reverse = 0x08,
    .engine = 0x0C,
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
  run.engine = ghosts::kGp2.engine;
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
  fs::path own;
  app::GhostChoice choice = app::GhostChoice::Staff;
  std::vector<std::string> notices;

  explicit Game(const std::string& name) {
    own = opengp_test::temp_dir(name + "_own");
    ghosts::set({own, [this] { return choice; }, [this](const std::string& m) { notices.push_back(m); }});
    // A 150cc Time Attack on the Yoshi Cup's first course (cup 7).
    ppc::store_be<u32>(base + kLayout.cup, 7);
    ppc::store_be<u32>(base + kLayout.engine, ghosts::kGp2.engine);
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
  void finish(double seconds) {
    ghosts::before_frame();
    ghosts::on_input(0.5f, 1.0f, 0.0f, true);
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
  REQUIRE(ghosts::write(ghosts::kGp2, dir / "a.ghost", run, &error));
  ghosts::Run back;
  REQUIRE(ghosts::read(ghosts::kGp2, dir / "a.ghost", &back, &error));
  CHECK(back.course == 12);
  CHECK(!back.reverse);
  CHECK(back.engine == ghosts::kGp2.engine);
  CHECK(back.character == 3);
  CHECK(back.kart == 2);
  CHECK(back.time_ms == 83456u);
  CHECK(back.frames == run.frames);

  std::vector<char> bytes(fs::file_size(dir / "a.ghost"));
  std::ifstream(dir / "a.ghost", std::ios::binary).read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
  auto refused = [&](std::vector<char> data, const char* why) {
    std::ofstream(dir / "b.ghost", std::ios::binary | std::ios::trunc).write(data.data(), static_cast<std::streamsize>(data.size()));
    CHECK(!ghosts::read(ghosts::kGp2, dir / "b.ghost", &back, &error));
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
  CHECK(!ghosts::read(ghosts::kGp2, dir / "missing.ghost", &back, &error));
}

TEST_CASE("ghost files are named after their course") {
  CHECK(ghosts::file_name(ghosts::kGp2, 0, false) == "mario_highway_150cc.ghost");
  CHECK(ghosts::file_name(ghosts::kGp2, 12, true) == "yoshi_park_1_reverse_150cc.ghost");
  CHECK(ghosts::file_name(ghosts::kGp2, 16, false).empty());
  // GP 1's six cups, at 50cc.
  CHECK(ghosts::file_name(ghosts::kGp1, 11, true) == "rainbow_downhill_reverse_50cc.ghost");
  CHECK(ghosts::file_name(ghosts::kGp1, 12, false).empty());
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
  REQUIRE(ghosts::read(ghosts::kGp2, path, &best, nullptr));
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
  REQUIRE(ghosts::read(ghosts::kGp2, path, &best, nullptr));
  CHECK(best.time_ms == 75500u);
  g.start();
  g.finish(70.0);
  REQUIRE(ghosts::read(ghosts::kGp2, path, &best, nullptr));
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

TEST_CASE("staff: Namco's ghost once unlocked, and beating it counts on the card") {
  Game g("ghost_staff");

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
  g.finish(65.0);
  REQUIRE(g.notices.size() == 1);
  CHECK(g.notices[0].rfind("New best", 0) == 0);

  // Beaten: still Namco's ghost.
  g.beaten() = 1;
  CHECK(g.start() == 1);
  CHECK(ghosts::frames() == nullptr);
  CHECK(ghosts::counts_as_staff());
}

TEST_CASE("your best with none saved yet: the staff ghost") {
  Game g("ghost_best_none");
  g.choice = app::GhostChoice::Best;
  g.unlocked() = 1;
  CHECK(g.start() == 1);
  CHECK(ghosts::frames() == nullptr);
  CHECK(ghosts::counts_as_staff());
}

TEST_CASE("your best on a locked course: raced, and the target time still unlocks the staff ghost") {
  Game g("ghost_own");
  g.choice = app::GhostChoice::Best;
  REQUIRE(ghosts::write(ghosts::kGp2, g.own / "yoshi_park_1_150cc.ghost", run_of(20, 90000, 1), nullptr));
  // The card's byte is 1 while TaMode_Init reads it, and put back after.
  CHECK(g.start() == 1);
  CHECK(g.unlocked() == 0);
  REQUIRE(ghosts::frames() != nullptr);
  CHECK(g.count() == 20u);
  CHECK(!ghosts::counts_as_staff());
  CHECK(ghosts::counts_target_time());
  // At the finish, the result sees no ghost (the target time's path), then the ghost drives on.
  ghosts::before_frame();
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

TEST_CASE("GP 1: its ghosts race at 50cc, and its files are its own") {
  // GP 1's Time Attack, laid out as GP 2's in the test memory.
  ghosts::Layout gp1 = kLayout;
  gp1.game = ghosts::kGp1;
  std::vector<u8> memory(0x1000);
  u8* base = memory.data();
  const fs::path own = opengp_test::temp_dir("ghost_gp1");
  std::vector<std::string> notices;
  ghosts::set({own, [] { return app::GhostChoice::Best; }, [&](const std::string& m) { notices.push_back(m); }});
  ppc::store_be<u32>(base + gp1.player_car, kPlayer);
  ppc::store_be<u32>(base + kPlayer + gp1.car_object, kRender);
  auto run = [&](u32 cup, u32 engine, double seconds) {
    ppc::store_be<u32>(base + gp1.cup, cup);
    ppc::store_be<u32>(base + gp1.long_layout, 1);
    ppc::store_be<u32>(base + gp1.engine, engine);
    ghosts::before_init(base, gp1);
    ghosts::after_init(base, gp1);
    ghosts::before_frame();
    ghosts::on_input(0.0f, 1.0f, 0.0f, true);
    ghosts::on_finish(base, gp1, seconds);
    ghosts::after_frame(base, gp1);
  };
  // 150cc (its class 1): no ghosts.
  run(6, 1, 61.0);
  CHECK(fs::is_empty(own));
  // 50cc (class 0) on the Rainbow Cup's second course.
  run(6, 0, 62.5);
  ghosts::Run best;
  std::string error;
  REQUIRE(ghosts::read(ghosts::kGp1, own / "rainbow_downhill_50cc.ghost", &best, &error));
  CHECK(best.engine == 0);
  CHECK(best.course == 11);
  CHECK(best.time_ms == 62500u);
  REQUIRE(notices.size() == 1);
  CHECK(notices[0] == "New best: Rainbow Downhill 1'02\"500");
  // A seventh cup isn't GP 1's; nor is its file GP 2's.
  run(7, 0, 50.0);
  CHECK(notices.size() == 1);
  CHECK(!ghosts::read(ghosts::kGp2, own / "rainbow_downhill_50cc.ghost", &best, &error));
  CHECK(error == "for another game");
  // The next run races it.
  ppc::store_be<u32>(base + gp1.cup, 6);
  ghosts::before_init(base, gp1);
  REQUIRE(ghosts::frames() != nullptr);
  CHECK(ghosts::frames()->size() == ghosts::kFrameSize);
  ghosts::set({});
}

TEST_CASE("10-minute ghost: header-only keep_if_best and too-large refusal") {
  Game g("ghost_10min");
  const fs::path path = g.own / "yoshi_park_1_150cc.ghost";
  const ghosts::Run full = run_of(static_cast<int>(ghosts::kMaxFrames), 600000);
  std::string error;
  REQUIRE(ghosts::write(ghosts::kGp2, path, full, &error));

  // Slower finish leaves the 10-minute best untouched via header-only check.
  g.start();
  g.frame(0.1f);
  g.finish(610.0);
  CHECK(g.notices.empty());
  ghosts::Run back;
  REQUIRE(ghosts::read(ghosts::kGp2, path, &back, &error));
  CHECK(back.time_ms == 600000u);
  CHECK(back.frame_count() == ghosts::kMaxFrames);
  CHECK(back.frames == full.frames);

  // Faster finish replaces it.
  g.start();
  g.frame(0.2f);
  g.finish(590.0);
  REQUIRE(g.notices.size() == 1);
  REQUIRE(ghosts::read(ghosts::kGp2, path, &back, &error));
  CHECK(back.time_ms == 590000u);
  CHECK(back.frame_count() == 2);

  // Oversized file (> kHeaderSize + kMaxFrames * kFrameSize) is refused without
  // reading past the limit, and a damaged existing file does not block saving.
  const fs::path big = g.own / "too_big.ghost";
  {
    std::ofstream out(big, std::ios::binary | std::ios::trunc);
    std::vector<char> junk(32 + ghosts::kMaxFrames * ghosts::kFrameSize + 1, 0);
    out.write(junk.data(), static_cast<std::streamsize>(junk.size()));
  }
  CHECK_FALSE(ghosts::read(ghosts::kGp2, big, &back, &error));
  CHECK(error == "too large");

  // Truncated existing best is treated as invalid so a valid run replaces it.
  {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write("OGPGHOST", 8);
  }
  g.start();
  g.frame(0.3f);
  g.finish(620.0);
  REQUIRE(ghosts::read(ghosts::kGp2, path, &back, &error));
  CHECK(back.time_ms == 620000u);
}
