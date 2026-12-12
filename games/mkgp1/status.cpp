// SPDX-License-Identifier: GPL-3.0-or-later
//
// Mario Kart Arcade GP (GGPE01): what the player is doing, for Discord Rich
// Presence (see common/status.h). GP numbers its scenes differently from GP 2;
// their meanings were found by watching them in scripted games, and the race
// globals sit as in GP 2.

#include "status.h"

#include "camera_use.h"
#include "ppc_addresses.h"

namespace game_status {

namespace {

namespace addr = guest::addr;

// The scene the game is in, set by fn_801F0F14 (GP 2's SetSyncTarget).
constexpr gekko::u32 kScene = addr::g_currentSceneState;

constexpr RaceGlobals kRace = {
    .characters = 11,
    .cups = 6,
    .game_mode = addr::g_gameMode,
    .character = addr::g_characterId,
    .cup = addr::g_cupId,
    .long_layout = addr::g_longRoundFlag,
    .reverse = addr::g_reverseRoundFlag,
    .round = addr::g_roundIndex,
    .engine = addr::g_ccClass,
    .started = addr::g_raceStarted,
    .ended = addr::g_raceEnded,
    .position = addr::g_finalRacePosition,
    .lap = addr::g_currentLap,
    .laps = addr::g_totalLaps,
    .engines = {"50cc", "150cc", nullptr},  // GP 1 has two classes
};

}  // namespace

void read(const gekko::u8* base, app::GameStatus* s) {
  using Scene = app::GameStatus::Scene;
  *s = {};
  s->game_image = "gp1";
  const gekko::u32 scene = word(base, kScene);
  // Start-up (the device check) is in the entry scene too, until the game
  // first moves on.
  static bool started_up = false;
  if (scene != 0x02 && scene != 0x21) started_up = true;
  if (!started_up) {
    s->scene = Scene::Starting;
    return;
  }
  bool chosen = false;    // the player has a character
  bool on_track = false;  // the race itself, or its end
  switch (scene) {
    case 0x02: case 0x03: case 0x04:  // entry, the attract mode (its demo races too)
      s->scene = Scene::Attract;
      break;
    case 0x21: s->scene = Scene::Starting; break;  // looking for linked cabinets (BootPCBCheck_Init)
    case 0x20: s->scene = Scene::TestMenu; break;
    // Getting into a race: the Mario Card (where a new player chooses their character); the
    // photo (its screen says the camera can't be used when there is none); then the mode, the
    // cup and the round.
    case 0x08: case 0x0A: case 0x0B:
      s->scene = Scene::Menus, s->activity = "Choosing a character";
      break;
    case 0x0E:
      s->scene = Scene::Menus, chosen = true;
      s->activity = camera_use::on() ? "Having a photo taken" : "Choosing a character";
      break;
    case 0x0F: s->scene = Scene::Menus, s->activity = "Choosing a course", chosen = true; break;
    case 0x18: case 0x1A:  // the race's introduction, loading
      s->scene = Scene::Racing, chosen = true;
      break;
    case 0x1B: case 0x1C: s->scene = Scene::Racing, chosen = on_track = true; break;
    case 0x1D: s->scene = Scene::Finished, chosen = on_track = true; break;
    default: s->scene = Scene::Menus; break;
  }
  if (chosen) read_race(base, kRace, on_track, s);
}

// As in GP 2, read by the same overlay (801B1D90).
bool link_error(const gekko::u8* base) { return base[addr::g_pcbLinkError] != 0; }

}  // namespace game_status
