// SPDX-License-Identifier: GPL-3.0-or-later
//
// Mario Kart Arcade GP 2 (GGPE02): replacements for recompiled functions.

#include <chrono>
#include <cstdio>
#include <cstring>
#include <vector>

#include "arcade.h"
#include "cabinet.h"
#include "calibration.h"
#include "camera_use.h"
#include "ghosts.h"
#include "link_pace.h"
#include "menu_back.h"
#include "ppc_recomp_shared.h"
#include "ranking.h"
#include "sdk_hle.h"
#include "widescreen.h"

namespace guest {

// The attract mode's constructor. The game plays the attract mode's first
// time round without sound: the object starts with a "quiet" flag (+0x18)
// that the scenes it makes copy (the promo at 8014E998, whose 80150C1C starts
// its music only when made with sound, and the instructions at 8014E53C),
// and clears it when a round ends (8014E368). OpenGP clears it at once, so
// every round has sound.
PPC_FUNC(fn_8014EDC0) {
  const gekko::u32 attract = ctx.gpr[3];
  __imp__fn_8014EDC0(ctx, base);
  base[attract + 0x18] = 0;
}

// The arcade library's coin set-up: copies the coin settings from the system
// backup (SegaBoot's, normally set in its test menu) to 80690AA0. Its restart
// into the test menu is at 802878CC, and start-up reads the kept memory back
// at 802879C4.
PPC_FUNC(AmCoin_Init) {
  __imp__AmCoin_Init(ctx, base);
  arcade::on_coin_setup(base, 0x80690AA0u);
}

// Start-up: reads the settings (805986C0) from the backup, or sets their
// defaults, before the device check.
PPC_FUNC(GameBoot_Init) {
  __imp__GameBoot_Init(ctx, base);
  camera_use::on_settings_loaded(base, 0x805986C0u);
  cabinet::on_settings_loaded(base, 0x805986C0u);
}

// The wheel and pedal calibration: always a new backup's (calibration.h).
PPC_FUNC(JvsInput_SetSteeringCalibration) {
  ctx.gpr[3] = calibration::steering(ctx.gpr[3]);
  __imp__JvsInput_SetSteeringCalibration(ctx, base);
}

PPC_FUNC(JvsInput_SetAccelCalibration) {
  ctx.gpr[3] = calibration::gas(ctx.gpr[3]);
  __imp__JvsInput_SetAccelCalibration(ctx, base);
}

PPC_FUNC(JvsInput_SetBrakeCalibration) {
  ctx.gpr[3] = calibration::brake(ctx.gpr[3]);
  __imp__JvsInput_SetBrakeCalibration(ctx, base);
}

// The card reader's weekly cleaning. Backup_GetMinutesSinceBoot, despite its
// name, says whether this many hours have passed since the card reader was
// last cleaned (an OSTime at +0x18 of the settings block). At start-up and
// after a card job, the card reader's set-up asks it with 168, a week
// (CardPrinterChecker_State_SetupCleaning, _RemainCardJobEnd), and on a yes
// shows "Please clean the card R/W". OpenGP's cards are files, so there is
// nothing to clean, and choosing to clean waits for a cleaning card that
// never comes when no Mario Card is chosen (#29). The answer is always no.
PPC_FUNC(Backup_GetMinutesSinceBoot) {
  __imp__Backup_GetMinutesSinceBoot(ctx, base);
  if (ctx.gpr[3] & 0xFF)
    std::fprintf(stderr, "[card] the card reader is due for cleaning: not asked, as the cards are files\n");
  ctx.gpr[3] = 0;
}

// The media board's "this cabinet's address" (acModifyMyIPaddr), which
// start-up calls with its address from the cabinets' list (803FD910).
PPC_FUNC(acModifyMyIPaddr) {
  cabinet::on_modify_address(base, 0x805986C0u, 0x803FD910u, &ctx.gpr[3]);
  __imp__acModifyMyIPaddr(ctx, base);
}

// The LINK screen, where the game looks for the other cabinets as it starts:
// its timer is at 806D0E1C (see cabinet.h).
PPC_FUNC(BootPCBCheck_Init) {
  __imp__BootPCBCheck_Init(ctx, base);
  cabinet::on_link_screen_start(base, 0x806D0E1Cu);
}

PPC_FUNC(BootPCBCheck_Poll) {
  cabinet::on_link_screen_frame(base, 0x806D0E1Cu);
  __imp__BootPCBCheck_Poll(ctx, base);
}

// The wheel board's state, each frame: the camera's power.
PPC_FUNC(StrPcb_StateTick) {
  const gekko::u32 board = ctx.gpr[3];
  __imp__StrPcb_StateTick(ctx, base);
  camera_use::on_power_tick(base, board);
}

// The SDK's path lookup, natively (sdk_hle.h): the game opens files by name
// in the middle of loading screens and races, and the recompiled lookup,
// which scans every file's name calling tolower() per character, stalled
// them for tens of milliseconds.
PPC_FUNC(DVDConvertPathToEntrynum) {
  static constexpr sdk_hle::DvdFs kFs{-0x4EB8, -0x4EC4, -0x4EC0, -0x4EB4, 0x804F4738u};
  sdk_hle::convert_path_to_entrynum(ctx, base, kFs, __imp__DVDConvertPathToEntrynum);
}

// Keeping linked cabinets in step (link_pace.h). PCBComm_Process(1, 1) is
// each frame's link exchange; VSMode_FrameUpdate's queue check reads each
// cabinet's frame entry with RingBuffer_GetKartSlot (returning to 8009DD08)
// and its queue at +0x22, and while one is 2 or more it waits a retrace and
// receives again (PCBComm_Process(1, 0), returning to 8009DD70), up to 4
// times: a frozen frame.
namespace {
constexpr link_pace::Layout kLinkLayout{
    .scene = 0x806CED74u,
    .race_first = 0x25,
    .race_last = 0x2D,
    .link_active = 0x806D0DF0u,
    .host_flag = 0x806D0F0Cu,
    .ring_read = 0x806D0DFCu,
    .ring_write = 0x806D0E00u,
    .ring_mask = 63,
};
}  // namespace

PPC_FUNC(PCBComm_Process) {
  const gekko::u32 receive = ctx.gpr[3], send = ctx.gpr[4], from = ctx.lr;
  const auto start = std::chrono::steady_clock::now();
  __imp__PCBComm_Process(ctx, base);
  if (from == 0x8009DD70u) link_pace::on_freeze();
  if (receive == 1 && send == 1) {
    const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count();
    link_pace::on_frame(base, kLinkLayout, static_cast<gekko::u64>(ns));
  }
}

PPC_FUNC(RingBuffer_GetKartSlot) {
  const int cabinet = static_cast<int>(ctx.gpr[3]);
  const gekko::u32 from = ctx.lr;
  __imp__RingBuffer_GetKartSlot(ctx, base);
  if (from == 0x8009DD08u && ctx.gpr[3] && base[kLinkLayout.host_flag] == 1)
    link_pace::on_queue_check(base, ctx.gpr[3], 0x22, cabinet);
}

// The culling frustum builder: widened in widescreen (widescreen.h).
PPC_FUNC(Frustum_Build) {
  widescreen::widen_frustum(ctx);
  __imp__Frustum_Build(ctx, base);
}

// The Ranking Password's encoder: packs a Time Attack run (time, course,
// character, kart, the card's name...) into 25 characters, kept at 80677B64
// with a flag at 806D12F8 (-0x5688(r13)) saying they're there. Time Attack's
// result screen (clCSSceneAccoladeTA's Update) calls it, returning to
// 8021CC00, before it shows "Internet ranking password", which it does only
// with a Mario Card in the reader; the card's printout
// (Sci2Card_BuildScoreReceiptLine) calls it too.
PPC_FUNC(TaPassword_Build) {
  const gekko::u32 from = ctx.lr;
  __imp__TaPassword_Build(ctx, base);
  if (from == 0x8021CC00u && base[0x806D12F8u]) ranking::on_password(base, 0x80677B64u);
}

// Time Attack ghosts (ghosts.h). TaMode_Init makes the ghost's kart at 150cc
// when the card's byte (g_playerData + 0x48 + the course's index) is 1,
// copying it to 806D1000: CarObject_Init(ghost, 4, character, 2, 3, ...),
// returning to 800A3A00 (the player's kart returns to 800A3818), then loads
// the disc's file with DVDFile_LoadSync, returning to 800A3A4C, for the frames
// at 806D0FE8 (and 806D0FF0, which clGameTimeAttack's destructor frees), their
// count at 806D0FEC. TaMode_FrameUpdate gives each frame's inputs to the
// ghost's kart while the byte is set. At the finish, the result
// (TaMode_FrameUpdate again) calls TaRecord_InsertResult (returning to
// 800A3040) with the time; then with the byte set,
// PlayerProgress_MarkCourseVisited (returning to 800A3094) marks the staff
// ghost beaten (+0x88) if the player was ahead; without it, a time under the
// course's target unlocks it (PlayerProgress_MarkCourseCompleted, +0x48) and
// counts in the statistics (PlayStats_IncTaBestRecord, returning to 800A30F0).
namespace {
constexpr ghosts::Layout kGhosts{
    .game = ghosts::kGp2,
    .cup = 0x806CED68u,
    .long_layout = 0x806D0EC8u,
    .reverse = 0x806D0ED0u,
    .engine = 0x806D0F2Cu,
    .card = 0x805D21E0u,
    .unlocked = 0x48,
    .beaten = 0x88,
    .ghost_on = 0x806D1000u,
    .ghost_car = 0x806D0FF8u,
    .ghost_count = 0x806D0FECu,
    .player_car = 0x805D2740u,
    .car_object = 0x2C,
    .coins = 0x2CC,
};
}  // namespace

PPC_FUNC(TaMode_Init) {
  ghosts::before_init(base, kGhosts);
  __imp__TaMode_Init(ctx, base);
  ghosts::after_init(base, kGhosts);
}

PPC_FUNC(CarObject_Init) {
  if (ctx.lr == 0x800A3818u) {
    ghosts::on_player_kart(static_cast<int>(ctx.gpr[5]), static_cast<int>(ctx.gpr[7]));
  } else if (ctx.lr == 0x800A3A00u) {
    int character = static_cast<int>(ctx.gpr[5]), kart = static_cast<int>(ctx.gpr[7]);
    ghosts::on_ghost_kart(&character, &kart);
    ctx.gpr[5] = static_cast<gekko::u32>(character);
    ctx.gpr[7] = static_cast<gekko::u32>(kart);
  }
  __imp__CarObject_Init(ctx, base);
}

// The ghost's file: OpenGP's frames in a buffer of their own, from the
// allocator DVDFile_LoadSync uses (AllocArray, 32-byte aligned).
PPC_FUNC(DVDFile_LoadSync) {
  const std::vector<gekko::u8>* frames = ctx.lr == 0x800A3A4Cu ? ghosts::frames() : nullptr;
  if (!frames) {
    __imp__DVDFile_LoadSync(ctx, base);
    return;
  }
  const gekko::u32 from = ctx.lr, name = ctx.gpr[3];
  ctx.gpr[3] = (static_cast<gekko::u32>(frames->size()) + 31u) & ~31u;
  ctx.lr = 0x8003464Cu;
  AllocArray(ctx, base);
  ctx.lr = from;
  if (const gekko::u32 buffer = ctx.gpr[3]) {
    std::memcpy(base + buffer, frames->data(), frames->size());
    return;
  }
  // No room for them: the disc's file after all.
  ghosts::frames_refused();
  ctx.gpr[3] = name;
  __imp__DVDFile_LoadSync(ctx, base);
}

PPC_FUNC(TaMode_FrameUpdate) {
  ghosts::before_frame();
  __imp__TaMode_FrameUpdate(ctx, base);
  ghosts::after_frame(base, kGhosts);
}

PPC_FUNC(CarObject_ApplyInput) {
  if (ctx.gpr[3] != 0 && ctx.gpr[3] == ppc::load_be<gekko::u32>(base + kGhosts.player_car))
    ghosts::on_input(static_cast<float>(ctx.fpr[1].d0()), static_cast<float>(ctx.fpr[2].d0()),
                     static_cast<float>(ctx.fpr[3].d0()), (ctx.gpr[4] & 1) != 0);
  __imp__CarObject_ApplyInput(ctx, base);
}

// The player using an item in Time Attack (TaMode_FrameUpdate, returning to
// 800A2884): true if they did.
PPC_FUNC(RenderObj_UseItem) {
  const gekko::u32 from = ctx.lr;
  __imp__RenderObj_UseItem(ctx, base);
  if (from == 0x800A2884u && (ctx.gpr[3] & 0xFF)) ghosts::on_item_used();
}

PPC_FUNC(TaRecord_InsertResult) {
  if (ctx.lr == 0x800A3040u) ghosts::on_finish(base, kGhosts, ctx.fpr[1].d0());
  __imp__TaRecord_InsertResult(ctx, base);
}

PPC_FUNC(PlayerProgress_MarkCourseVisited) {
  if (ctx.lr == 0x800A3094u && !ghosts::counts_as_staff()) return;
  __imp__PlayerProgress_MarkCourseVisited(ctx, base);
}

PPC_FUNC(PlayStats_IncTaBestRecord) {
  if (ctx.lr == 0x800A30F0u && !ghosts::counts_target_time()) return;
  __imp__PlayStats_IncTaBestRecord(ctx, base);
}

// A race starts: going back in the menus after it stays in its play.
PPC_FUNC(RaceScene_Init) {
  menu_back::forget();
  __imp__RaceScene_Init(ctx, base);
}

// Going back through the menus (menu_back.h). The screens' numbers: 0x09 the
// Mario Card, 0x0B the class, 0x0D the character, 0x0F the kart (with a
// card), 0x13 the photo, 0x15 the cup, 0x17 and 0x19 the course, 0x1B the
// round, 0x21 and 0x22 the items (with a card).
namespace {
constexpr gekko::u32 kStarts[] = {0x09};
constexpr gekko::u32 kStops[] = {0x0B, 0x0D, 0x0F, 0x15, 0x17, 0x19, 0x1B, 0x21, 0x22};
constexpr gekko::u32 kBack[] = {0x0D, 0x0F, 0x13, 0x15, 0x17, 0x19, 0x1B, 0x21, 0x22};
constexpr menu_back::Menus kMenus{0x806CED74, kStarts, kStops, kBack};
}  // namespace

#define MENU_SCREEN_UPDATE(name)                                    \
  PPC_FUNC(name) {                                                  \
    __imp__##name(ctx, base);                                       \
    ctx.gpr[3] = menu_back::after_update(base, kMenus, ctx.gpr[3]); \
  }
MENU_SCREEN_UPDATE(clFlowCard_Update)          // the Mario Card
MENU_SCREEN_UPDATE(clFlowClass_Update)
MENU_SCREEN_UPDATE(clFlowChara_Update)
MENU_SCREEN_UPDATE(clFlowKart_Update)
MENU_SCREEN_UPDATE(FrameSelection_Update)      // the photo
MENU_SCREEN_UPDATE(clFlowCup_Update)
MENU_SCREEN_UPDATE(clFlowCourse_Update)
MENU_SCREEN_UPDATE(clFlowRound_Update)
MENU_SCREEN_UPDATE(clFlowItem_Update)
MENU_SCREEN_UPDATE(clFlowItemSelect_Update)
#undef MENU_SCREEN_UPDATE

}  // namespace guest
