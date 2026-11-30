// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Which EFB->XFB copy ends a game frame.
//
// Dolphin takes every XFB copy as the end of a frame. Some games copy the picture several times
// while they draw it, and display the last copy only:
//  - Auto Modellista draws the sky and copies (clearing the depth), draws the scene and copies
//    (clearing nothing), draws the HUD and copies again, clearing the colour at last, all to the
//    XFB it will display;
//  - Zack & Wiki copies after the scene and after its effects (clearing the depth) to a buffer
//    it never displays, then once more, with nothing drawn, to the displayed one, clearing the
//    colour.
// With each copy taken as a frame end, VR refreshed the head pose inside the frame (Auto
// Modellista's clouds trailed the head; Zack & Wiki's frame was submitted with a pose one game
// frame newer than its scene's), cleared the EFB under the passes still to come (both games
// needed DontClearScreen), and the frame interpolation sealed partial frames, none of which it
// could draw again.
//
// A copy that clears the colour buffer ends a frame: nothing is left of the picture. A copy that
// leaves it (no clear, or not of the colour) is intermediate, the picture goes on being drawn,
// while the game's last two frames each had at least as many such copies before the one that
// cleared. A game that never clears the colour (its sky covers the screen) has no such frames:
// each of its copies ends a frame, as before. So does a copy past the number learned (a pause
// menu's pass, until two frames have had it).
//
// Video thread only (FIFO order).

#pragma once

#include <array>

#include "Common/CommonTypes.h"

namespace VR
{
class XFBFrameTracker
{
public:
  // An XFB copy. leaves_color: its clear does not clear the colour buffer. Returns whether the
  // copy ends the game frame.
  bool OnCopy(bool leaves_color);
  void Reset();

private:
  // More copies than this between two that clear the colour are not passes of a frame.
  static constexpr u32 MAX_INTERMEDIATE = 8;

  // The copies that left the colour since the last one that cleared it.
  u32 m_run = 0;
  // Those of the two frames before.
  std::array<u32, 2> m_last_runs{};
};

// The game's XFB copies (BPStructs).
XFBFrameTracker& GetXFBFrameTracker();
}  // namespace VR
