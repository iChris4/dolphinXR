// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Which EFB->XFB copy ends a game frame.
//
// Dolphin takes every XFB copy as the end of a frame. Some games copy the picture several times
// while they draw it, to the same XFB: Auto Modellista draws the sky and copies (clearing the
// depth), draws the scene and copies (clearing nothing), draws the HUD and copies again, clearing
// the colour at last. Only the last copy is displayed. With each copy taken as a frame end, VR
// refreshed the head pose between the sky and the scene (the clouds trailed the head), cleared
// the EFB under the passes still to come (the game needed DontClearScreen), and the frame
// interpolation sealed three partial frames, none of which it could draw again.
//
// A copy is intermediate (the picture goes on being drawn) when both hold:
//  - its clear leaves the colour buffer (no clear, or not of the colour): what was drawn stays;
//  - the game's last two frames each made the same number of copies, two or more, and this copy is
//    not the last of its frame. A frame's copies are those made in a row to one XFB address,
//    which a game alternates (double buffering): a game with a single XFB is left alone.
// When the game changes its pattern (a pause menu adds a pass) every copy ends a frame again,
// as before, until two frames agree.
//
// Video thread only (FIFO order).

#pragma once

#include <array>

#include "Common/CommonTypes.h"

namespace VR
{
struct XFBCopyVerdict
{
  // The copy ends the game frame.
  bool ends_frame = true;
  // The frame before never had its last copy (the game changed its pattern): what was drawn
  // since the last frame end is more than one frame.
  bool previous_unfinished = false;
};

class XFBFrameTracker
{
public:
  // An XFB copy to address. leaves_color: its clear does not clear the colour buffer.
  XFBCopyVerdict OnCopy(u32 address, bool leaves_color);
  void Reset();

private:
  u32 m_address = 0;
  // The copies made to m_address in a row.
  u32 m_run = 0;
  // The copies of the two frames before (0: not known yet).
  std::array<u32, 2> m_last_runs{};
  bool m_last_intermediate = false;
};

// The game's XFB copies (BPStructs).
XFBFrameTracker& GetXFBFrameTracker();
}  // namespace VR
