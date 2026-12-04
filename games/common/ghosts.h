// SPDX-License-Identifier: GPL-3.0-or-later
//
// Time Attack ghosts (GP 2).
//
// GP 2 has Namco's staff ghosts on its disc, one per course and direction at
// 150cc. A ghost is a run's inputs, 16 bytes a frame (steering, gas, brake, the
// countdown being over, an item used, coins picked up), which the game feeds
// through its own physics as a see-through kart (TaMode_Init and
// TaMode_FrameUpdate). The arcade shows a course's staff ghost once the player
// beats its target time with a Mario Card, and marks it on the card when they
// finish ahead of it.
//
// OpenGP records the player's 150cc runs in the same form and keeps their
// best for each course (user/ghosts/<game ID>/). It also adds expert ghosts:
// OpenGP's own runs, shipped in ghosts/<game ID>/. As in later Mario Kart
// games, a course's expert ghost unlocks once its staff ghost is beaten. One
// ghost races at a time, and the ghost setting chooses which.
//
// The game's hooks (patches.cpp) call the functions below. They hand OpenGP's
// ghosts to the game in place of the disc's, and keep the card honest: only
// a staff ghost beaten counts on the card.
#pragma once

#include <filesystem>
#include <string>
#include <vector>

#include "app/launcher.h"
#include "gekko/types.h"

namespace ghosts {

inline constexpr std::size_t kFrameSize = 16;
inline constexpr std::size_t kMaxFrames = 60 * 60 * 10;  // ten minutes
inline constexpr int k150cc = 2;                          // g_ccClass

// A recorded run: what a ghost file holds.
struct Run {
  int course = 0;  // (cup - 1) * 2 + which of the cup's two courses, as the Internet Ranking numbers them
  bool reverse = false;
  int engine = k150cc;  // g_ccClass
  int character = 0;
  int kart = 0;  // g_kartVariant: 0 standard, 1 the card's own, 2 enhanced
  gekko::u32 time_ms = 0;
  std::vector<gekko::u8> frames;  // kFrameSize bytes a frame, as the game reads them

  std::size_t frame_count() const { return frames.size() / kFrameSize; }
};

// The file a course's ghost is kept in: "mario_highway_150cc.ghost",
// "mario_highway_reverse_150cc.ghost"; "" for a course the game hasn't got.
std::string file_name(int course, bool reverse, int engine);

// A ghost file. read() checks it is one, for this game, and whole.
bool read(const std::filesystem::path& path, Run* run, std::string* error);
bool write(const std::filesystem::path& path, const Run& run, std::string* error);

// A time as the game shows it: 1'23"456.
std::string format_time(gekko::u32 ms);

// Where the ghosts are, which to race, and how to tell the player; set before
// the game runs.
void set(const app::GhostSetup& setup);

// GP 2's Time Attack, in guest memory.
struct Layout {
  gekko::u32 cup, long_layout, reverse, engine;  // the race globals (status.h)
  gekko::u32 position;    // the player's place when they finish: 0 ahead of the ghost
  gekko::u32 card;        // g_playerData: the Mario Card's data
  gekko::u32 unlocked;    // + course index: the staff ghost is unlocked (the target time beaten)
  gekko::u32 beaten;      // + course index: the staff ghost is beaten
  gekko::u32 ghost_on;    // TaMode's byte: a ghost races (copied from the card)
  gekko::u32 ghost_car;   // g_taGhostCar
  gekko::u32 ghost_count; // its frames
  gekko::u32 player_car;  // a pointer to the player's CarObject
  gekko::u32 car_object;  // CarObject + this: its RenderObj
  gekko::u32 coins;       // RenderObj + this: the coins it has picked up
};

// TaMode_Init, before and after: chooses the ghost, and makes the game race
// it (or none) whatever the card says.
void before_init(gekko::u8* base, const Layout& layout);
void after_init(gekko::u8* base, const Layout& layout);

// CarObject_Init: the player's kart (recorded), and the ghost's, which takes
// the chosen run's character and kart if it isn't the disc's ghost.
void on_player_kart(int character, int kart);
void on_ghost_kart(int* character, int* kart);

// The frames to race instead of the disc's ghost file, or null for the disc's;
// frames_refused() if they couldn't be given (the game had no room for them).
const std::vector<gekko::u8>* frames();
void frames_refused();

// Each Time Attack frame (TaMode_FrameUpdate, around it): the player's
// inputs (CarObject_ApplyInput for their kart) and items used
// (RenderObj_UseItem) in between.
void before_frame();
void on_input(float steering, float gas, float brake, bool started);
void on_item_used();
void after_frame(gekko::u8* base, const Layout& layout);

// The player has finished (TaRecord_InsertResult, from the result's code),
// in `seconds`.
void on_finish(gekko::u8* base, const Layout& layout, double seconds);

// The result's card updates: whether the ghost just beaten counts as the
// staff ghost (fn_801D611C), and whether beating the target time counts in
// the cabinet's play statistics (PlayStats_IncTaBestRecord: only when it
// unlocks the staff ghost, as in the arcade).
bool counts_as_staff();
bool counts_target_time();

}  // namespace ghosts
