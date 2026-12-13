// SPDX-License-Identifier: GPL-3.0-or-later
//
// Whether a key is down, asked of the system rather than of the window, so
// that it works while the window is in the background. Windows only.
#pragma once

namespace input {

#ifdef _WIN32
inline constexpr bool kSystemKeys = true;
// `scancode` is SDL's (a USB usage).
bool system_key_down(int scancode);
#else
inline constexpr bool kSystemKeys = false;
inline bool system_key_down(int) { return false; }
#endif

}  // namespace input
