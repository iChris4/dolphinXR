// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <gtest/gtest.h>

#include <string>

#include "VideoCommon/VR/XFBFrameTracker.h"

namespace
{
// XFB copies, each leaving the colour ('l') or clearing it ('c'). The verdicts as a string: 'E'
// ends the frame, 'i' intermediate.
std::string Copies(VR::XFBFrameTracker& tracker, const char* copies)
{
  std::string verdicts;
  for (const char* c = copies; *c != 0; ++c)
    verdicts += tracker.OnCopy(*c == 'l') ? 'E' : 'i';
  return verdicts;
}
}  // namespace

// One copy a frame that clears the colour: every copy ends a frame.
TEST(XFBFrameTracker, OneCopyAFrame)
{
  VR::XFBFrameTracker tracker;
  EXPECT_EQ(Copies(tracker, "cccccc"), "EEEEEE");
}

// A game that never clears the colour (its sky covers the screen): every copy ends a frame, and
// so it stays when it clears once in a while (a cut).
TEST(XFBFrameTracker, NeverClearsTheColour)
{
  VR::XFBFrameTracker tracker;
  EXPECT_EQ(Copies(tracker, "llllllllllllllllllll"), "EEEEEEEEEEEEEEEEEEEE");
  EXPECT_EQ(Copies(tracker, "c"), "E");
  EXPECT_EQ(Copies(tracker, "llllllllllllllllllll"), "EEEEEEEEEEEEEEEEEEEE");
  EXPECT_EQ(Copies(tracker, "c"), "E");
  EXPECT_EQ(Copies(tracker, "llllllllllllllllllll"), "EEEEEEEEEEEEEEEEEEEE");
}

// Auto Modellista (the sky, the scene and the HUD each copied) and Zack & Wiki (the scene and
// its effects copied, then the picture once more): the colour is cleared by the last copy. Two
// frames teach the pattern; then only the last copy ends the frame.
TEST(XFBFrameTracker, ThreeCopiesAFrame)
{
  VR::XFBFrameTracker tracker;
  EXPECT_EQ(Copies(tracker, "llc"), "EEE");
  EXPECT_EQ(Copies(tracker, "llc"), "EEE");
  for (int i = 0; i < 4; ++i)
    EXPECT_EQ(Copies(tracker, "llc"), "iiE");
}

// A pause menu adds a pass: the copy past those known ends a frame of its own until two frames
// have had it. Leaving the menu changes nothing: the frame ends where the colour is cleared.
TEST(XFBFrameTracker, APassMoreThenLess)
{
  VR::XFBFrameTracker tracker;
  for (int i = 0; i < 3; ++i)
    Copies(tracker, "llc");
  EXPECT_EQ(Copies(tracker, "lllc"), "iiEE");
  EXPECT_EQ(Copies(tracker, "lllc"), "iiEE");
  EXPECT_EQ(Copies(tracker, "lllc"), "iiiE");
  EXPECT_EQ(Copies(tracker, "llc"), "iiE");
  EXPECT_EQ(Copies(tracker, "llc"), "iiE");
  EXPECT_EQ(Copies(tracker, "lc"), "iE");
  // A frame with a single copy, then the passes again: learnt again.
  EXPECT_EQ(Copies(tracker, "c"), "E");
  EXPECT_EQ(Copies(tracker, "llc"), "EEE");
  EXPECT_EQ(Copies(tracker, "llc"), "EEE");
  EXPECT_EQ(Copies(tracker, "llc"), "iiE");
}

TEST(XFBFrameTracker, Reset)
{
  VR::XFBFrameTracker tracker;
  for (int i = 0; i < 3; ++i)
    Copies(tracker, "llc");
  tracker.Reset();
  EXPECT_EQ(Copies(tracker, "llc"), "EEE");
}
