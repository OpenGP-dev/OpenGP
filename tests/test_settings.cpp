// SPDX-License-Identifier: GPL-3.0-or-later
//
// Unit tests for the player's settings (runtime/app/settings.h), how the
// version is shown (runtime/app/version.h), the save card folder
// (runtime/triforce/card_folder.h) and reboot files (runtime/os/reboot.h).
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest.h>

#include <filesystem>
#include <fstream>
#include <memory>
#include <span>

#include "app/settings.h"
#include "app/version.h"
#include "os/atomic_file.h"
#include "os/reboot.h"
#include "triforce/card_folder.h"
#include "triforce/magcard.h"
#include "test_temp.h"

namespace fs = std::filesystem;

namespace {

// A fresh folder for a test's files.
fs::path temp_dir(const char* name) { return opengp_test::temp_dir(name); }

void write(const fs::path& path, const std::string& text) { std::ofstream(path, std::ios::binary) << text; }

}  // namespace

TEST_CASE("a beta build's version says that it is one") {
  CHECK(app::version_name("1.1.3") == "OpenGP 1.1.3");
  CHECK(app::version_name("1.1.3.2") == "OpenGP 1.1.3.2 beta");
  CHECK(app::window_title("1.1.3", "Game") == "OpenGP - Game");
  CHECK(app::window_title("1.1.3.2", "Game") == "OpenGP 1.1.3.2 beta - Game");
}

TEST_CASE("settings: a missing file keeps the defaults") {
  app::Settings s;
  std::string error;
  CHECK(app::load_settings((temp_dir("missing") / "settings.toml").string(), &s, &error));
  CHECK(s == app::Settings{});
}

TEST_CASE("settings: save and load round trip") {
  const fs::path path = temp_dir("round_trip") / "settings.toml";
  app::Settings s;
  s.fullscreen = true;
  s.window_width = 1600;
  s.window_height = 900;
  s.aspect = app::AspectRatio::Wide21x9;
  s.internal_resolution = 3;
  s.vsync = false;
  s.even_pacing = true;
  s.slow_pc_mode = true;
  s.graphics_api = app::GraphicsApi::Direct3D12;
  s.volume = 42;
  s.free_play = true;
  s.card = "Mario's \"best\" card";
  s.rich_presence = false;
  s.online_server = "http://localhost:8787";
  s.send_times = false;
  s.ghost = app::GhostChoice::Best;
  s.cabinet = 3;
  s.lan = true;
  s.link_port = 30000;
  std::string error;
  REQUIRE_MESSAGE(app::save_settings(path.string(), s, &error), error);
  app::Settings loaded;
  REQUIRE_MESSAGE(app::load_settings(path.string(), &loaded, &error), error);
  CHECK(loaded == s);
}

TEST_CASE("settings: the default online server isn't written, so a new version's default applies") {
  const fs::path path = temp_dir("online_default") / "settings.toml";
  app::Settings s;
  std::string error;
  REQUIRE_MESSAGE(app::save_settings(path.string(), s, &error), error);
  std::ifstream f(path, std::ios::binary);
  const std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
  CHECK(text.find("\n# server = ") != std::string::npos);
  CHECK(text.find("\nserver = ") == std::string::npos);
  app::Settings loaded;
  loaded.online_server = "https://another.example";  // what a newer default would be
  REQUIRE_MESSAGE(app::load_settings(path.string(), &loaded, &error), error);
  CHECK(loaded.online_server == "https://another.example");
}

TEST_CASE("settings: partial files, clamping and errors") {
  const fs::path path = temp_dir("partial") / "settings.toml";
  write(path, "[video]\naspect_ratio = \"16:9\"\ninternal_resolution = 99\n[audio]\nvolume = 300\n");
  app::Settings s;
  std::string error;
  REQUIRE_MESSAGE(app::load_settings(path.string(), &s, &error), error);
  CHECK(s.aspect == app::AspectRatio::Wide16x9);
  CHECK(s.internal_resolution == 8);
  CHECK(s.volume == 100);
  CHECK(s.window_width == app::Settings{}.window_width);  // not in the file

  write(path, "[link]\ncabinet = 9\nport = 80\n");
  REQUIRE_MESSAGE(app::load_settings(path.string(), &s, &error), error);
  CHECK(s.cabinet == 4);
  CHECK(s.link_port == 1024);
  // What the file leaves out keeps the values the first file gave.
  CHECK(s.internal_resolution == 8);
  CHECK(s.aspect == app::AspectRatio::Wide16x9);
  CHECK(s.volume == 100);

  // A value it does not know: a warning, and the rest of the file counts.
  write(path, "[video]\naspect_ratio = \"5:4\"\nvsync = false\n");
  REQUIRE(app::load_settings(path.string(), &s, &error));
  CHECK(error.find("5:4") != std::string::npos);
  CHECK(s.aspect == app::AspectRatio::Wide16x9);
  CHECK_FALSE(s.vsync);
  write(path, "[video]\ngraphics_api = \"vulkan\"\n");
  REQUIRE_MESSAGE(app::load_settings(path.string(), &s, &error), error);
  CHECK(error.empty());
  CHECK(s.graphics_api == app::GraphicsApi::Vulkan);
  write(path, "[video]\ngraphics_api = \"opengl\"\n");
  REQUIRE(app::load_settings(path.string(), &s, &error));
  CHECK(error.find("opengl") != std::string::npos);
  CHECK(s.graphics_api == app::GraphicsApi::Vulkan);
  write(path, "[time_attack]\nghost = \"staff\"\n");
  REQUIRE_MESSAGE(app::load_settings(path.string(), &s, &error), error);
  CHECK(s.ghost == app::GhostChoice::Staff);
  write(path, "[time_attack]\nghost = \"mine\"\n");
  REQUIRE(app::load_settings(path.string(), &s, &error));
  CHECK(error.find("mine") != std::string::npos);
  CHECK(s.ghost == app::GhostChoice::Staff);
  // A file that cannot be parsed at all.
  write(path, "[video\n");
  CHECK_FALSE(app::load_settings(path.string(), &s, &error));
  CHECK_FALSE(error.empty());

  // The window size's limits.
  write(path, "[video]\nwindow_width = 10\nwindow_height = 99999\n");
  REQUIRE(app::load_settings(path.string(), &s, &error));
  CHECK(s.window_width == 320);
  CHECK(s.window_height == 16384);
}

TEST_CASE("settings: widescreen sides") {
  using app::AspectRatio;
  CHECK(app::widescreen_side(AspectRatio::Original, 1920, 1080) == 0);
  CHECK(app::widescreen_side(AspectRatio::Wide16x9, 0, 0) == 107);    // 854 pixels wide
  CHECK(app::widescreen_side(AspectRatio::Wide16x10, 0, 0) == 64);    // 768
  CHECK(app::widescreen_side(AspectRatio::Wide21x9, 0, 0) == 249);    // 1138
  CHECK(app::widescreen_side(AspectRatio::Auto, 1920, 1080) == 107);  // the window's shape
  CHECK(app::widescreen_side(AspectRatio::Auto, 1024, 768) == 0);
  CHECK(app::widescreen_side(AspectRatio::Auto, 800, 800) == 0);      // narrower than 4:3: letterboxed
  CHECK(app::widescreen_side(AspectRatio::Auto, 0, 0) == 0);          // no window
  CHECK(app::widescreen_side(AspectRatio::Auto, 10000, 100) == 533);  // at most 32:9
}

TEST_CASE("settings: internal resolution") {
  CHECK(app::internal_scale(2, 2160) == 2);
  CHECK(app::internal_scale(0, 480) == 1);
  CHECK(app::internal_scale(0, 720) == 2);
  CHECK(app::internal_scale(0, 1080) == 3);
  CHECK(app::internal_scale(0, 2160) == 5);
  CHECK(app::internal_scale(0, 0) == 1);
  CHECK(app::internal_scale(0, 100000) == 8);
}

TEST_CASE("atomic file writes replace the file") {
  const fs::path path = temp_dir("atomic") / "sub" / "file.bin";
  REQUIRE(os::write_file_atomically(path.string(), "first", 5));
  REQUIRE(os::write_file_atomically(path.string(), "2nd", 3));
  std::ifstream f(path, std::ios::binary);
  const std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
  CHECK(text == "2nd");
  CHECK_FALSE(fs::exists(path.string() + ".tmp"));
}

#ifndef _WIN32
TEST_CASE("private files are only the owner's, even over a left-over temporary file") {
  const fs::path path = temp_dir("private") / "online.toml";
  // A temporary file a crash left behind, readable by everyone.
  write(fs::path(path.string() + ".tmp"), "old");
  fs::permissions(path.string() + ".tmp", fs::perms::owner_read | fs::perms::owner_write | fs::perms::group_read |
                                              fs::perms::others_read);
  REQUIRE(os::write_private_file_atomically(path.string(), "token", 5));
  const fs::perms perms = fs::status(path).permissions();
  CHECK((perms & fs::perms::all) == (fs::perms::owner_read | fs::perms::owner_write));
}
#endif

TEST_CASE("card folder") {
  const fs::path dir = temp_dir("cards");
  triforce::CardFolder cards(dir.string());
  CHECK(cards.list().empty());
  CHECK(cards.unused_name() == "Card 1");
  write(dir / "Card 1.bin", std::string(69, 'x'));
  write(dir / "Luigi.bin", std::string(69, 'y'));
  write(dir / "notes.txt", "not a card");
  CHECK(cards.list() == std::vector<std::string>{"Card 1", "Luigi"});
  CHECK(cards.unused_name() == "Card 2");
  CHECK(cards.exists("Luigi"));
  CHECK_FALSE(cards.exists("Card 2"));
  CHECK_FALSE(cards.exists(""));
  CHECK(cards.path("Luigi") == dir.string() + "/Luigi.bin");
  cards.hold("Luigi");
  CHECK(cards.held() == "Luigi");
  CHECK_FALSE(cards.inserted());

  // A name from settings.toml that is not a file name holds no card.
  const std::vector<std::string> bad_names = {"", ".", "..", "../Luigi", "a/b", "a\tb", std::string(241, 'x')};
  for (const std::string& bad : bad_names) {
    CHECK_FALSE_MESSAGE(triforce::CardFolder::valid_name(bad), bad);
    cards.hold(bad);
    CHECK(cards.held().empty());
    CHECK_FALSE(cards.exists(bad));
  }
  const std::vector<std::string> good_names = {"Card 1", "Mario's card", "Luigi", "COM10", "Console", ".hidden",
                                               std::string(240, 'x')};
  for (const std::string& good : good_names) CHECK_MESSAGE(triforce::CardFolder::valid_name(good), good);
  // Names only Windows refuses: other systems keep them, as 1.0.0 did.
  for (const char* windows :
       {"a\\b", "C:x", "CON", "com1", "nul.txt", "trailing.", "trailing ", "Who?", "a\"b", "a*b", "a<b>", "a|b"}) {
#ifdef _WIN32
    CHECK_FALSE_MESSAGE(triforce::CardFolder::valid_name(windows), windows);
#else
    CHECK_MESSAGE(triforce::CardFolder::valid_name(windows), windows);
#endif
  }
}

TEST_CASE("card folder: only cards it can hold are listed") {
  const fs::path dir = temp_dir("card_names");
  triforce::CardFolder cards(dir.string());
  write(dir / "Card 1.bin", std::string(69, 'x'));
#ifndef _WIN32
  write(dir / "..bin", std::string(69, 'x'));  // "."
  write(dir / "a\tb.bin", std::string(69, 'x'));
  // Names Windows refuses, which a Linux or macOS card can have.
  write(dir / "Who?.bin", std::string(69, 'x'));
  write(dir / "Mario: 1st.bin", std::string(69, 'x'));
  CHECK(cards.list() == std::vector<std::string>{"Card 1", "Mario: 1st", "Who?"});
#else
  CHECK(cards.list() == std::vector<std::string>{"Card 1"});
#endif
  for (const std::string& name : cards.list()) {
    CHECK(cards.exists(name));
    cards.hold(name);
    CHECK(cards.held() == name);
  }
}

TEST_CASE("card folder: missing dir, gaps, collisions, and huge-account scaling") {
  const fs::path missing = temp_dir("card_missing") / "does_not_exist";
  triforce::CardFolder absent(missing.string());
  CHECK(absent.list().empty());
  CHECK(absent.unused_name() == "Card 1");
  CHECK_FALSE(absent.dir_stamp().exists);

  // Create directory and grow incrementally across N = 10, 100, 1000, 5000.
  const fs::path dir = temp_dir("card_scaling");
  triforce::CardFolder cards(dir.string());
  // Non-canonical and subdirectory entries must never confuse unused_name().
  write(dir / "Card 0.bin", std::string(69, 'a'));
  write(dir / "Card 01.bin", std::string(69, 'a'));
  write(dir / "Card 1a.bin", std::string(69, 'a'));
  write(dir / "Card 999999.bin", std::string(69, 'a'));
  write(dir / "Card 99999999999999999999.bin", std::string(69, 'a'));
  fs::create_directory(dir / "Card 2.bin");  // directory, not a regular card file

  CHECK(cards.unused_name() == "Card 1");
  int created = 0;
  for (const int target : {10, 100, 1000, 5000}) {
    for (int i = created + 1; i <= target; ++i) {
      if (i == 2) fs::remove(dir / "Card 2.bin");  // replace dummy dir with real file
      write(dir / ("Card " + std::to_string(i) + ".bin"), std::string(69, 'x'));
    }
    created = target;
    const std::string expected = "Card " + std::to_string(target + 1);
    CHECK(cards.list().size() == static_cast<std::size_t>(target + 5));  // +5 non-canonical .bin files
    CHECK(cards.unused_name() == expected);
    CHECK(cards.unused_name() == expected);  // cached repeat

    // Delete a card in the middle -> unused_name() must return that lowest gap.
    const int gap = target / 2;
    const fs::path gap_path = dir / ("Card " + std::to_string(gap) + ".bin");
    fs::remove(gap_path);
    cards.invalidate();
    CHECK(cards.unused_name() == "Card " + std::to_string(gap));
    CHECK(cards.unused_name() == "Card " + std::to_string(gap));

    // Fill the gap back externally -> advances immediately without collision.
    write(gap_path, std::string(69, 'x'));
    CHECK(cards.unused_name() == expected);
  }

  // Fresh instance on the 5,000-card folder agrees.
  triforce::CardFolder fresh(dir.string());
  CHECK(fresh.unused_name() == "Card 5001");
}

namespace {

std::vector<gekko::u8> magcard_poll(triforce::MagCardReader& reader) {
  const gekko::u8 enq = 0x05;
  reader.write_rx(std::span<const gekko::u8>(&enq, 1));
  reader.update();
  std::vector<gekko::u8> out(reader.tx_count());
  if (!out.empty()) reader.take_tx(out);
  return out;
}

void magcard_send(triforce::MagCardReader& reader, gekko::u8 cmd, const std::vector<gekko::u8>& params = {}) {
  std::vector<gekko::u8> pkt;
  pkt.push_back(0x02);
  pkt.push_back(static_cast<gekko::u8>(params.size() + 6));
  pkt.push_back(cmd);
  pkt.push_back(0x30);
  pkt.push_back(0x30);
  pkt.push_back(0x30);
  pkt.insert(pkt.end(), params.begin(), params.end());
  pkt.push_back(0x03);
  gekko::u8 x = 0;
  for (std::size_t i = 1; i < pkt.size(); ++i) x ^= pkt[i];
  pkt.push_back(x);
  reader.write_rx(pkt);
  reader.update();
  std::vector<gekko::u8> ack(reader.tx_count());
  if (!ack.empty()) reader.take_tx(ack);
}

}  // namespace

TEST_CASE("magcard: cached polling, existence transitions, dispense, write and readback") {
  const fs::path dir = temp_dir("magcard_flow");
  auto cards = std::make_shared<triforce::CardFolder>(dir.string());
  cards->hold("Card 1");  // uncreated initially
  triforce::MagCardReader reader(cards);

  // Repeated ENQ polls while held card does not exist must stay NoCard (position 0x30).
  for (int i = 0; i < 30; ++i) {
    const auto resp = magcard_poll(reader);
    REQUIRE(resp.size() >= 6);
    CHECK(resp[3] == 0x30);  // R::NoCard
  }
  CHECK_FALSE(cards->inserted());

  // Dispense a blank card into held name ("Card 1"), write Track 0, and eject.
  magcard_send(reader, 0xB0);  // dispense
  for (int i = 0; i < 4; ++i) magcard_poll(reader);
  CHECK(cards->held() == "Card 1");
  CHECK(cards->inserted());

  std::vector<gekko::u8> write_params = {0x30, 0x30, 0x30};  // standard mode, track 0
  for (std::size_t i = 0; i < triforce::MagCardReader::kTrackSize; ++i)
    write_params.push_back(static_cast<gekko::u8>('A' + (i % 26)));
  magcard_send(reader, 0x53, write_params);  // WriteData
  for (int i = 0; i < 3; ++i) magcard_poll(reader);
  CHECK(cards->exists("Card 1"));

  magcard_send(reader, 0x80);  // Eject
  for (int i = 0; i < 8; ++i) magcard_poll(reader);
  CHECK_FALSE(cards->inserted());

  // Player inserts the now-existing "Card 1" into EntrySlot (0x34) after >500ms.
  bool saw_entry_slot = false;
  for (int i = 0; i < 15; ++i) {
    const auto resp = magcard_poll(reader);
    if (resp.size() >= 6 && resp[3] == 0x34) {
      saw_entry_slot = true;
      break;
    }
  }
  CHECK(saw_entry_slot);

  // Switching held card immediately removes the old card from EntrySlot.
  cards->hold("Card 2");
  {
    const auto resp = magcard_poll(reader);
    REQUIRE(resp.size() >= 6);
    CHECK(resp[3] == 0x30);
  }

  // Switching back to "Card 1" inserts it again; capture and read Track 0 back.
  cards->hold("Card 1");
  for (int i = 0; i < 15; ++i) magcard_poll(reader);
  magcard_send(reader, 0x33, {0x32, 0x30, 0x30});  // ReadData(CardCapture)
  for (int i = 0; i < 4; ++i) magcard_poll(reader);
  CHECK(cards->inserted());

  magcard_send(reader, 0x33, {0x30, 0x30, 0x30});  // ReadData(track 0)
  std::vector<gekko::u8> read_resp;
  for (int i = 0; i < 3; ++i) {
    const auto resp = magcard_poll(reader);
    if (resp.size() > 10) read_resp = resp;
  }
  REQUIRE(read_resp.size() == 6 + triforce::MagCardReader::kTrackSize + 2);
  for (std::size_t i = 0; i < triforce::MagCardReader::kTrackSize; ++i)
    CHECK(read_resp[6 + i] == static_cast<gekko::u8>('A' + (i % 26)));

  // Eject and dispense again while holding an existing card -> picks "Card 2".
  magcard_send(reader, 0x80);
  for (int i = 0; i < 8; ++i) magcard_poll(reader);
  magcard_send(reader, 0xB0);
  for (int i = 0; i < 4; ++i) magcard_poll(reader);
  CHECK(cards->held() == "Card 2");
  CHECK(cards->inserted());
}

TEST_CASE("reboot files") {
  const fs::path path = temp_dir("reboot") / "reboot.bin";
  os::Reboot r;
  r.restart = true;
  r.reset_code = 0x12345678;
  r.region_start = 0x811FFF00;
  r.region_end = 0x81200000;
  r.region.assign(0x100, 0);
  r.region[3] = 1;
  REQUIRE(os::save_reboot(path.string(), r));
  os::Reboot loaded;
  REQUIRE(os::load_reboot(path.string(), &loaded));
  CHECK(loaded.restart);
  CHECK(loaded.reset_code == r.reset_code);
  CHECK(loaded.region_start == r.region_start);
  CHECK(loaded.region_end == r.region_end);
  CHECK(loaded.region == r.region);

  write(path, "not a reboot");
  CHECK_FALSE(os::load_reboot(path.string(), &loaded));
  CHECK_FALSE(os::load_reboot((temp_dir("reboot") / "missing.bin").string(), &loaded));
}
