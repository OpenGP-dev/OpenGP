// SPDX-License-Identifier: GPL-3.0-or-later
//
// Mario Kart Arcade GP (GGPE01): replacements for recompiled functions.

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "arcade.h"
#include "cabinet.h"
#include "calibration.h"
#include "camera_use.h"
#include "ghosts.h"
#include "ppc_addresses.h"
#include "ppc_recomp_shared.h"
#include "ranking.h"
#include "sdk_hle.h"
#include "widescreen.h"

namespace guest {

// The arcade library's coin set-up (the same code as GP 2's): copies the coin
// settings from the system backup to its state. Its restart into the test menu
// is at 8024BBC4, and start-up reads the kept memory back at 8024BCBC.
PPC_FUNC(AmCoin_Init) {
  __imp__AmCoin_Init(ctx, base);
  arcade::on_coin_setup(base, addr::g_amCoinState);
}

// Start-up (as in GP 2): reads the settings (g_backupData) from the backup, or
// sets their defaults (Backup_LoadFromMemoryOrInit), before the device check.
PPC_FUNC(GameBoot_Init) {
  __imp__GameBoot_Init(ctx, base);
  camera_use::on_settings_loaded(base, addr::g_backupData);
  cabinet::on_settings_loaded(base, addr::g_backupData);
}

// The wheel and pedal calibration (as in GP 2): always a new backup's
// (calibration.h).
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

// The card reader's weekly cleaning (as in GP 2, which says more): never
// due, as the cards are files. The time is at +0x18 of the settings block
// (g_backupData), and the card reader's set-up asks with 168 hours
// (801C952C, 801C96EC).
PPC_FUNC(Backup_GetMinutesSinceBoot) {
  __imp__Backup_GetMinutesSinceBoot(ctx, base);
  if (ctx.gpr[3] & 0xFF)
    std::fprintf(stderr, "[card] the card reader is due for cleaning: not asked, as the cards are files\n");
  ctx.gpr[3] = 0;
}

// The media board's "this cabinet's address" (as in GP 2).
PPC_FUNC(acModifyMyIPaddr) {
  cabinet::on_modify_address(base, addr::g_backupData, addr::g_pcbIpTable, &ctx.gpr[3]);
  __imp__acModifyMyIPaddr(ctx, base);
}

// The LINK screen (as in GP 2).
PPC_FUNC(BootPCBCheck_Init) {
  __imp__BootPCBCheck_Init(ctx, base);
  cabinet::on_link_screen_start(base, addr::g_bootPcbCheckTimer);
}

PPC_FUNC(BootPCBCheck_Poll) {
  cabinet::on_link_screen_frame(base, addr::g_bootPcbCheckTimer);
  __imp__BootPCBCheck_Poll(ctx, base);
}

// The wheel board's state, each frame: the camera's power (as in GP 2).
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
  static constexpr sdk_hle::DvdFs kFs{-0x4D38, -0x4D44, -0x4D40, -0x4D34, addr::g_tolowerTable};
  sdk_hle::convert_path_to_entrynum(ctx, base, kFs, __imp__DVDConvertPathToEntrynum);
}

// Compressed .tpl texture decompression, natively (sdk_hle.h; GP 1's equivalent
// of GP 2's ZlibInflate_BufferToBuffer). Preserves the three DebugPrintf lines
// at entry when --game-log or the game's debug flag is active.
PPC_FUNC(fn_802087E8) {
  const gekko::u32 src = ctx.gpr[3], src_size = ctx.gpr[5];
  if (sdk_hle::zlib_inflate_buffer_to_buffer(ctx, base, __imp__fn_802087E8)) {
    static const bool check = []() {
      const char* v = std::getenv("OPENGP_CHECK_HLE");
      return v != nullptr && v[0] != '\0' && std::strcmp(v, "0") != 0;
    }();
    if (!check) {
      const gekko::u32 uncomp = static_cast<gekko::u32>(base[src]) | (static_cast<gekko::u32>(base[src + 1]) << 8) |
                                (static_cast<gekko::u32>(base[src + 2]) << 16) |
                                (static_cast<gekko::u32>(base[src + 3]) << 24);
      ppc::Context log_ctx = ctx;
      auto log_u32 = [&](gekko::u32 fmt, gekko::u32 val) {
        log_ctx.cr &= ~(1u << (31 - 6));  // crxor 6, 6, 6 (no FP varargs)
        log_ctx.gpr[3] = fmt;
        log_ctx.gpr[4] = val;
        DebugPrintf(log_ctx, base);
      };
      constexpr gekko::u32 kFmtBase = 0x80360C58u;
      log_u32(kFmtBase, src);
      log_u32(kFmtBase + 12, src_size);
      log_u32(kFmtBase + 28, uncomp);
    }
  }
}

// The culling frustum builder (the same code as GP 2's, called from the same
// CObj_UpdatePerspParam and Scene3D_SetupProjection): widened in widescreen
// (widescreen.h).
PPC_FUNC(Frustum_Build) {
  widescreen::widen_frustum(ctx);
  __imp__Frustum_Build(ctx, base);
}

// The Ranking Password's encoder (simpler than GP 2's): packs a Time Attack run
// (the card's name, character, class, course, time) into 24 characters, kept in
// g_taPasswordText with a flag (g_taPasswordValid) saying they're there. GP 1
// prints them on the Mario Card rather than showing them. Time Attack's result
// (fn_801860CC, which has no name yet) calls it, returning to 80186308, whether
// or not a card is in play (g_cardInReader, which the result keeps at +0x28, as
// GP 2's keeps Sci2Card_IsCardInReader); the card's printout
// (Sci2Card_BuildScoreReceiptLine) calls it too, for the time kept on the card.
PPC_FUNC(TaPassword_Build) {
  const gekko::u32 from = ctx.lr;
  __imp__TaPassword_Build(ctx, base);
  if (from == 0x80186308u && base[addr::g_cardInReader] && base[addr::g_taPasswordValid])
    ranking::on_password(base, addr::g_taPasswordText);
}

// Time Attack ghosts (ghosts.h), in GP 2's code, here at 50cc (g_ccClass 0).
// TaMode_Init makes the ghost's kart when the card's byte (g_playerData + 0x84
// + the course's index) is 1, copying it to g_taGhostEnabled: CarObject_Init
// with the staff ghost's character from the table at 80400FD8, returning to
// 801F9168 (the player's kart returns to 801F8FB4); then loads the disc's file
// with DVDFile_LoadSync, returning to 801F91B4, for the frames at 805B8B90 (and
// 805B8B98, which the mode's destructor frees), their count at 805B8B94.
// TaMode_FrameUpdate gives each frame's inputs to the ghost's kart while the
// byte is set (CarObject_ApplyInput), its items (RenderObj_UseItem; the
// player's returns to 801F8038) and its coins (RenderObj + 0x2A8; RenderObj at
// CarObject + 0x20). At the finish it calls TaRecord_InsertResult (returning to
// 801F8820) with the time; then with the byte set,
// PlayerProgress_MarkCourseVisited (returning to 801F8874) marks the staff
// ghost beaten (+0x9C) if the player was ahead; without it, a time under the
// course's target unlocks it (PlayerProgress_MarkCourseCompleted) and counts in
// the statistics (PlayStats_IncTaBestRecord, returning to 801F88D0).
namespace {
constexpr ghosts::Layout kGhosts{
    .game = ghosts::kGp1,
    .cup = addr::g_cupId,
    .long_layout = addr::g_longRoundFlag,
    .reverse = addr::g_reverseRoundFlag,
    .engine = addr::g_ccClass,
    .card = addr::g_playerData,
    .unlocked = 0x84,
    .beaten = 0x9C,
    .ghost_on = addr::g_taGhostEnabled,
    .ghost_car = addr::g_taGhostCar,
    .ghost_count = addr::g_taGhostFrameCount,
    .player_car = addr::g_carObjects,
    .car_object = 0x20,
    .coins = 0x2A8,
};
}  // namespace

PPC_FUNC(TaMode_Init) {
  ghosts::before_init(base, kGhosts);
  __imp__TaMode_Init(ctx, base);
  ghosts::after_init(base, kGhosts);
}

// CarObject_Init(car, slot, character, ...): GP 1's karts have no variants.
PPC_FUNC(CarObject_Init) {
  if (ctx.lr == addr::TaMode_Init + 0x214) {
    ghosts::on_player_kart(static_cast<int>(ctx.gpr[5]), 0);
  } else if (ctx.lr == addr::TaMode_Init + 0x3C8) {
    int character = static_cast<int>(ctx.gpr[5]), kart = 0;
    ghosts::on_ghost_kart(&character, &kart);
    ctx.gpr[5] = static_cast<gekko::u32>(character);
  }
  __imp__CarObject_Init(ctx, base);
}

// The ghost's file: OpenGP's frames in a buffer of their own, from the
// allocator DVDFile_LoadSync uses (AllocArray, 32-byte aligned).
PPC_FUNC(DVDFile_LoadSync) {
  const std::vector<gekko::u8>* frames = ctx.lr == addr::TaMode_Init + 0x414 ? ghosts::frames() : nullptr;
  if (!frames) {
    __imp__DVDFile_LoadSync(ctx, base);
    return;
  }
  const gekko::u32 from = ctx.lr, name = ctx.gpr[3];
  ctx.gpr[3] = (static_cast<gekko::u32>(frames->size()) + 31u) & ~31u;
  ctx.lr = addr::DVDFile_LoadSync + 0x2C;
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

// The player using an item in Time Attack (returning to 801F8038): true if
// they did.
PPC_FUNC(RenderObj_UseItem) {
  const gekko::u32 from = ctx.lr;
  __imp__RenderObj_UseItem(ctx, base);
  if (from == addr::TaMode_FrameUpdate + 0x244 && (ctx.gpr[3] & 0xFF)) ghosts::on_item_used();
}

PPC_FUNC(TaRecord_InsertResult) {
  if (ctx.lr == addr::TaMode_FrameUpdate + 0xA2C) ghosts::on_finish(base, kGhosts, ctx.fpr[1].d0());
  __imp__TaRecord_InsertResult(ctx, base);
}

PPC_FUNC(PlayerProgress_MarkCourseVisited) {
  if (ctx.lr == addr::TaMode_FrameUpdate + 0xA80 && !ghosts::counts_as_staff()) return;
  __imp__PlayerProgress_MarkCourseVisited(ctx, base);
}

PPC_FUNC(PlayStats_IncTaBestRecord) {
  if (ctx.lr == addr::TaMode_FrameUpdate + 0xADC && !ghosts::counts_target_time()) return;
  __imp__PlayStats_IncTaBestRecord(ctx, base);
}

}  // namespace guest
