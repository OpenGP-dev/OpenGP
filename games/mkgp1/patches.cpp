// SPDX-License-Identifier: GPL-3.0-or-later
//
// Mario Kart Arcade GP (GGPE01): replacements for recompiled functions.

#include <cstdio>
#include <cstring>
#include <vector>

#include "arcade.h"
#include "cabinet.h"
#include "calibration.h"
#include "camera_use.h"
#include "ghosts.h"
#include "ppc_recomp_shared.h"
#include "ranking.h"
#include "sdk_hle.h"
#include "widescreen.h"

namespace guest {

// The arcade library's coin set-up (the same code as GP 2's): copies the coin
// settings from the system backup to 80577740. Its restart into the test menu
// is at 8024BBC4, and start-up reads the kept memory back at 8024BCBC.
PPC_FUNC(AmCoin_Init) {
  __imp__AmCoin_Init(ctx, base);
  arcade::on_coin_setup(base, 0x80577740u);
}

// Start-up (GP 2's GameBoot_Init): reads the settings (804B3B40) from the
// backup, or sets their defaults (80079048), before the device check.
PPC_FUNC(fn_8007A5CC) {
  __imp__fn_8007A5CC(ctx, base);
  camera_use::on_settings_loaded(base, 0x804B3B40u);
  cabinet::on_settings_loaded(base, 0x804B3B40u);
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
// (804B3B40), and the card reader's set-up asks with 168 hours (801C952C,
// 801C96EC).
PPC_FUNC(Backup_GetMinutesSinceBoot) {
  __imp__Backup_GetMinutesSinceBoot(ctx, base);
  if (ctx.gpr[3] & 0xFF)
    std::fprintf(stderr, "[card] the card reader is due for cleaning: not asked, as the cards are files\n");
  ctx.gpr[3] = 0;
}

// The media board's "this cabinet's address" (as in GP 2), with the
// cabinets' list at 8036B790.
PPC_FUNC(acModifyMyIPaddr) {
  cabinet::on_modify_address(base, 0x804B3B40u, 0x8036B790u, &ctx.gpr[3]);
  __imp__acModifyMyIPaddr(ctx, base);
}

// The LINK screen (as in GP 2), with its
// timer at 805B8958.
PPC_FUNC(BootPCBCheck_Init) {
  __imp__BootPCBCheck_Init(ctx, base);
  cabinet::on_link_screen_start(base, 0x805B8958u);
}

PPC_FUNC(fn_801B0BD4) {
  cabinet::on_link_screen_frame(base, 0x805B8958u);
  __imp__fn_801B0BD4(ctx, base);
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
  static constexpr sdk_hle::DvdFs kFs{-0x4D38, -0x4D44, -0x4D40, -0x4D34, 0x8040F510u};
  sdk_hle::convert_path_to_entrynum(ctx, base, kFs, __imp__DVDConvertPathToEntrynum);
}

// The culling frustum builder (the same code as GP 2's, called from the same
// CObj_UpdatePerspParam and Scene3D_SetupProjection): widened in widescreen
// (widescreen.h).
PPC_FUNC(Frustum_Build) {
  widescreen::widen_frustum(ctx);
  __imp__Frustum_Build(ctx, base);
}

// The Ranking Password's encoder (GP 2's TaPassword_Build, simpler): packs a
// Time Attack run (the card's name, character, class, course, time) into 24
// characters, kept at 80553F38 with a flag at 805B8C40 saying they're there.
// GP 1 prints them on the Mario Card rather than showing them. Time Attack's
// result (fn_801860CC) calls it, returning to 80186308, whether or not a card
// is in play (805B8A54, which the result keeps at +0x28, as GP 2's keeps
// Sci2Card_IsCardInReader); the card's printout (fn_801ED6B8) calls it too,
// for the time kept on the card.
PPC_FUNC(fn_8020416C) {
  const gekko::u32 from = ctx.lr;
  __imp__fn_8020416C(ctx, base);
  if (from == 0x80186308u && base[0x805B8A54u] && base[0x805B8C40u]) ranking::on_password(base, 0x80553F38u);
}

// Time Attack ghosts (ghosts.h), in GP 2's code (TaMode_*), here at 50cc
// (g_ccClass 0). fn_801F8DA0 (TaMode_Init) makes the ghost's kart when the
// card's byte (g_playerData + 0x84 + the course's index) is 1, copying it to
// 805B8BA8: fn_800567A8 (CarObject_Init) with the staff ghost's character from
// the table at 80400FD8, returning to 801F9168 (the player's kart returns to
// 801F8FB4); then loads the disc's file with DVDFile_LoadSync, returning to
// 801F91B4, for the frames at 805B8B90 (and 805B8B98, which the mode's
// destructor frees), their count at 805B8B94. fn_801F7DF4
// (TaMode_FrameUpdate) gives each frame's inputs to the ghost's kart while
// the byte is set (fn_80056298, CarObject_ApplyInput), its items
// (fn_800426F4, RenderObj_UseItem; the player's returns to 801F8038) and its
// coins (RenderObj + 0x2A8; RenderObj at CarObject + 0x20). At the finish it
// calls fn_80079994 (TaRecord_InsertResult, returning to 801F8820) with the
// time; then with the byte set, fn_801E8AE4 (returning to 801F8874) marks the
// staff ghost beaten (+0x9C) if the player was ahead; without it, a time
// under the course's target unlocks it (fn_801E8B20) and counts in the
// statistics (fn_801D35AC, returning to 801F88D0).
namespace {
constexpr ghosts::Layout kGhosts{
    .game = ghosts::kGp1,
    .cup = 0x805B7C30u,
    .long_layout = 0x805B8A90u,
    .reverse = 0x805B8A98u,
    .engine = 0x805B8AF0u,
    .card = 0x80553260u,
    .unlocked = 0x84,
    .beaten = 0x9C,
    .ghost_on = 0x805B8BA8u,
    .ghost_car = 0x805B8BA0u,
    .ghost_count = 0x805B8B94u,
    .player_car = 0x80553720u,
    .car_object = 0x20,
    .coins = 0x2A8,
};
}  // namespace

PPC_FUNC(fn_801F8DA0) {
  ghosts::before_init(base, kGhosts);
  __imp__fn_801F8DA0(ctx, base);
  ghosts::after_init(base, kGhosts);
}

// CarObject_Init(car, slot, character, ...): GP 1's karts have no variants.
PPC_FUNC(fn_800567A8) {
  if (ctx.lr == 0x801F8FB4u) {
    ghosts::on_player_kart(static_cast<int>(ctx.gpr[5]), 0);
  } else if (ctx.lr == 0x801F9168u) {
    int character = static_cast<int>(ctx.gpr[5]), kart = 0;
    ghosts::on_ghost_kart(&character, &kart);
    ctx.gpr[5] = static_cast<gekko::u32>(character);
  }
  __imp__fn_800567A8(ctx, base);
}

// The ghost's file: OpenGP's frames in a buffer of their own, from the
// allocator DVDFile_LoadSync uses (fn_8003E2C4, 32-byte aligned).
PPC_FUNC(DVDFile_LoadSync) {
  const std::vector<gekko::u8>* frames = ctx.lr == 0x801F91B4u ? ghosts::frames() : nullptr;
  if (!frames) {
    __imp__DVDFile_LoadSync(ctx, base);
    return;
  }
  const gekko::u32 from = ctx.lr, name = ctx.gpr[3];
  ctx.gpr[3] = (static_cast<gekko::u32>(frames->size()) + 31u) & ~31u;
  ctx.lr = 0x80037F10u;
  fn_8003E2C4(ctx, base);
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

PPC_FUNC(fn_801F7DF4) {
  ghosts::before_frame();
  __imp__fn_801F7DF4(ctx, base);
  ghosts::after_frame(base, kGhosts);
}

PPC_FUNC(fn_80056298) {
  if (ctx.gpr[3] != 0 && ctx.gpr[3] == ppc::load_be<gekko::u32>(base + kGhosts.player_car))
    ghosts::on_input(static_cast<float>(ctx.fpr[1].d0()), static_cast<float>(ctx.fpr[2].d0()),
                     static_cast<float>(ctx.fpr[3].d0()), (ctx.gpr[4] & 1) != 0);
  __imp__fn_80056298(ctx, base);
}

// The player using an item in Time Attack (returning to 801F8038): true if
// they did.
PPC_FUNC(fn_800426F4) {
  const gekko::u32 from = ctx.lr;
  __imp__fn_800426F4(ctx, base);
  if (from == 0x801F8038u && (ctx.gpr[3] & 0xFF)) ghosts::on_item_used();
}

PPC_FUNC(fn_80079994) {
  if (ctx.lr == 0x801F8820u) ghosts::on_finish(base, kGhosts, ctx.fpr[1].d0());
  __imp__fn_80079994(ctx, base);
}

PPC_FUNC(fn_801E8AE4) {
  if (ctx.lr == 0x801F8874u && !ghosts::counts_as_staff()) return;
  __imp__fn_801E8AE4(ctx, base);
}

PPC_FUNC(fn_801D35AC) {
  if (ctx.lr == 0x801F88D0u && !ghosts::counts_target_time()) return;
  __imp__fn_801D35AC(ctx, base);
}

}  // namespace guest
