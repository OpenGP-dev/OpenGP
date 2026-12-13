// SPDX-License-Identifier: GPL-3.0-or-later

#include "input/system_keys.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace input {

// Keys are matched by position (SDL's scancodes are USB usages), through the
// PC scancode and the keyboard layout's virtual key; keys that do not move
// with the layout go straight to their virtual key.
bool system_key_down(int scancode) {
  static constexpr struct {
    int usage;
    UINT code;  // the PC scancode
  } kKeys[] = {
      {4, 0x1E}, {5, 0x30}, {6, 0x2E}, {7, 0x20}, {8, 0x12}, {9, 0x21}, {10, 0x22}, {11, 0x23}, {12, 0x17},
      {13, 0x24}, {14, 0x25}, {15, 0x26}, {16, 0x32}, {17, 0x31}, {18, 0x18}, {19, 0x19}, {20, 0x10}, {21, 0x13},
      {22, 0x1F}, {23, 0x14}, {24, 0x16}, {25, 0x2F}, {26, 0x11}, {27, 0x2D}, {28, 0x15}, {29, 0x2C},  // A-Z
      {30, 0x02}, {31, 0x03}, {32, 0x04}, {33, 0x05}, {34, 0x06}, {35, 0x07}, {36, 0x08}, {37, 0x09}, {38, 0x0A},
      {39, 0x0B},  // 1-0
      {45, 0x0C}, {46, 0x0D}, {47, 0x1A}, {48, 0x1B}, {49, 0x2B}, {51, 0x27}, {52, 0x28}, {53, 0x29}, {54, 0x33},
      {55, 0x34}, {56, 0x35}, {100, 0x56},  // punctuation, and the key left of Z on ISO keyboards
  };
  static constexpr struct {
    int usage;
    UINT vk;
  } kVirtualKeys[] = {
      {40, VK_RETURN}, {41, VK_ESCAPE}, {42, VK_BACK}, {43, VK_TAB}, {44, VK_SPACE}, {57, VK_CAPITAL},
      {58, VK_F1}, {59, VK_F2}, {60, VK_F3}, {61, VK_F4}, {62, VK_F5}, {63, VK_F6}, {64, VK_F7}, {65, VK_F8},
      {66, VK_F9}, {67, VK_F10}, {68, VK_F11}, {69, VK_F12}, {72, VK_PAUSE}, {73, VK_INSERT}, {74, VK_HOME},
      {75, VK_PRIOR}, {76, VK_DELETE}, {77, VK_END}, {78, VK_NEXT}, {79, VK_RIGHT}, {80, VK_LEFT}, {81, VK_DOWN},
      {82, VK_UP}, {84, VK_DIVIDE}, {85, VK_MULTIPLY}, {86, VK_SUBTRACT}, {87, VK_ADD}, {88, VK_RETURN},
      {89, VK_NUMPAD1}, {90, VK_NUMPAD2}, {91, VK_NUMPAD3}, {92, VK_NUMPAD4}, {93, VK_NUMPAD5}, {94, VK_NUMPAD6},
      {95, VK_NUMPAD7}, {96, VK_NUMPAD8}, {97, VK_NUMPAD9}, {98, VK_NUMPAD0}, {99, VK_DECIMAL},
      {224, VK_LCONTROL}, {225, VK_LSHIFT}, {226, VK_LMENU}, {227, VK_LWIN}, {228, VK_RCONTROL}, {229, VK_RSHIFT},
      {230, VK_RMENU}, {231, VK_RWIN},
  };
  UINT vk = 0;
  for (const auto& k : kKeys)
    if (k.usage == scancode) vk = MapVirtualKeyW(k.code, MAPVK_VSC_TO_VK_EX);
  for (const auto& k : kVirtualKeys)
    if (k.usage == scancode) vk = k.vk;
  return vk && (GetAsyncKeyState(static_cast<int>(vk)) & 0x8000);
}

}  // namespace input
