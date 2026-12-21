// SPDX-License-Identifier: GPL-3.0-or-later
//
// The player's settings (user/settings.toml): video, sound and game options.
// The launcher reads them at start-up, command-line options override them for
// one run, and the in-game menu changes and saves them.
#pragma once

#include <string>

#include "gekko/types.h"

namespace app {

using namespace gekko;

enum class AspectRatio : u8 {
  Auto,      // the window's shape (4:3 or wider)
  Original,  // 4:3
  Wide16x9,
  Wide16x10,
  Wide21x9,
};

// The GPU API to try first (the others follow if it can't be used). Only
// Windows builds have more than one: Vulkan and Direct3D 12.
enum class GraphicsApi : u8 {
  Auto,  // Metal on macOS, else Vulkan, then Direct3D 12 on Windows
  Vulkan,
  Direct3D12,
  Metal,
};

// Where the cabinet's camera (the NamCam2) gets its pictures.
enum class CameraSource : u8 {
  Off,          // no camera: the game takes no photos
  Webcam,       // a webcam
  TestPattern,  // colour bars
};

// Which ghost races in a 150cc Time Attack (GP 2; games/common/ghosts.h).
enum class GhostChoice : u8 {
  Staff,  // Namco's staff ghost, once unlocked
  Best,   // the player's best run on the course (the staff ghost until there is one)
  Off,    // none
};

// The online services' address (OpenGP-dev/opengp-services): the Worker's
// custom domain, so the server can move without changing this. settings.toml
// can name another server, or "" to turn the online services off.
inline constexpr const char* kOnlineServer = "https://api.opengp.officiallysp.net";

struct Settings {
  // [video]
  bool fullscreen = false;
  int window_width = 1280, window_height = 720;  // the window's size when not fullscreen, at 100% display scale
  AspectRatio aspect = AspectRatio::Auto;
  u32 internal_resolution = 0;  // 0: from the window's size, else 1 to 8 times 640x528
  bool vsync = true;
  bool even_pacing = false;  // show each frame at the game's next retrace (even, for FreeSync/G-Sync)
  GraphicsApi graphics_api = GraphicsApi::Auto;  // read at start-up: changes take effect when the game restarts

  // [audio]
  int volume = 100;  // percent

  // [game]
  bool free_play = false;
  bool pause_in_menu = true;         // the game pauses while the menu is open
  bool pause_in_background = false;  // ... and while its window is not the active one
  bool brake_goes_back = true;       // the brake goes back a screen in the game's menus (not linked)
  std::string card = "Card 1";  // the Mario Card the player holds (a file in user/cards/); "" for none
  bool first_run_hint = true;   // show the hint about coins and the menu (once, then false)

  // [camera] (read at start-up: changes take effect when the game restarts)
  CameraSource camera = CameraSource::Off;
  std::string webcam;  // the webcam's name; "" for the first

  // [discord]
  bool rich_presence = true;  // show what the player is doing on their Discord profile

  // [time_attack]
  GhostChoice ghost = GhostChoice::Staff;

  // [online] OpenGP's online services: the Internet Ranking
  std::string online_server = kOnlineServer;  // the services' address; "" turns them off
  bool send_times = true;  // send the Ranking Passwords of Time Attack runs while signed in

  // [link] linked cabinets (read at start-up: changes take effect when the game restarts)
  int cabinet = 0;          // this cabinet's number, 1-4, or 0 for the game's own setting (its test menu)
  bool lan = false;         // link with cabinets on other computers on the local network too
  int link_port = 28500;    // the first of the host ports the link uses (40 of them)

  bool operator==(const Settings&) const = default;
};

// Reads `path` over `settings` (what the file leaves out keeps its value).
// Returns false with `error` set if the file cannot be parsed; a missing file
// is not an error. A value it does not understand keeps the setting's value
// and is described in `error`, with true returned.
bool load_settings(const std::string& path, Settings* settings, std::string* error);

// What to save: the settings file's values, except those changed (in the
// menu, or by resizing the window) since start-up. Command-line options stay
// out of the file. A setting the menu changes must be listed in it.
Settings settings_to_save(const Settings& file, const Settings& start, const Settings& now);

// Writes `settings` to `path` (replacing it only once written in full).
bool save_settings(const std::string& path, const Settings& settings, std::string* error);

// Camera source names as used in the file and on the command line ("off",
// "webcam", "test").
const char* camera_name(CameraSource camera);
bool parse_camera(const std::string& name, CameraSource* camera);

// Graphics API names as used in the file ("auto", "vulkan", "direct3d12",
// "metal"). Apart from "auto", they are video::Renderer::Backend names.
const char* graphics_api_name(GraphicsApi api);
bool parse_graphics_api(const std::string& name, GraphicsApi* api);

// Ghost choice names as used in the file ("staff", "best", "off").
const char* ghost_name(GhostChoice ghost);
bool parse_ghost(const std::string& name, GhostChoice* ghost);

// Aspect ratio names as used in the file and on the command line ("auto",
// "4:3", "16:9", "16:10", "21:9").
const char* aspect_name(AspectRatio aspect);
bool parse_aspect(const std::string& name, AspectRatio* aspect);

// The pixels to add on each side of the game's 640-pixel-wide picture for an
// aspect ratio (see gx::Frontend::set_widescreen), given the window's size
// in pixels for AspectRatio::Auto (0x0: none, so 4:3).
u32 widescreen_side(AspectRatio aspect, int window_width, int window_height);

// The internal resolution for a setting: `setting` itself, or for 0 the
// smallest scale whose picture is at least as tall as the window.
u32 internal_scale(u32 setting, int window_height);

}  // namespace app
