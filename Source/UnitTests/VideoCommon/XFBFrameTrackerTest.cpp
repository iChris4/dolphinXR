// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <gtest/gtest.h>

#include <string>

#include "VideoCommon/VR/XFBFrameTracker.h"

namespace
{
constexpr u32 XFB_A = 0x0047a780;
constexpr u32 XFB_B = 0x005067a0;

// A game frame: its copies to one XFB, each leaving the colour ('l') or clearing it ('c'). The
// verdicts as a string: 'E' ends the frame, 'i' intermediate, '!' ends it with the frame before
// unfinished.
std::string Frame(VR::XFBFrameTracker& tracker, u32 address, const char* copies)
{
  std::string verdicts;
  for (const char* c = copies; *c != 0; ++c)
  {
    const VR::XFBCopyVerdict verdict = tracker.OnCopy(address, *c == 'l');
    verdicts += !verdict.ends_frame ? 'i' : verdict.previous_unfinished ? '!' : 'E';
    // An intermediate copy never reports the frame before.
    EXPECT_FALSE(!verdict.ends_frame && verdict.previous_unfinished);
  }
  return verdicts;
}
}  // namespace

// One copy a frame, to alternating XFBs or to a single one: every copy ends a frame, whatever its
// clear (a game that never clears the colour: its sky covers the screen).
TEST(XFBFrameTracker, OneCopyAFrame)
{
  VR::XFBFrameTracker tracker;
  for (int i = 0; i < 6; ++i)
    EXPECT_EQ(Frame(tracker, i % 2 ? XFB_B : XFB_A, i % 3 ? "l" : "c"), "E");
  VR::XFBFrameTracker single;
  for (int i = 0; i < 6; ++i)
    EXPECT_EQ(Frame(single, XFB_A, "l"), "E");
}

// Auto Modellista: the sky, the scene and the HUD each copied, the colour cleared by the last.
// Two frames teach the pattern; then only the last copy ends the frame.
TEST(XFBFrameTracker, ThreePassesAFrame)
{
  VR::XFBFrameTracker tracker;
  EXPECT_EQ(Frame(tracker, XFB_A, "llc"), "EEE");
  EXPECT_EQ(Frame(tracker, XFB_B, "llc"), "EEE");
  for (int i = 0; i < 4; ++i)
    EXPECT_EQ(Frame(tracker, i % 2 ? XFB_B : XFB_A, "llc"), "iiE");
}

// A copy that clears the colour ends its frame wherever it is: nothing drawn before it is left.
TEST(XFBFrameTracker, AColourClearEndsTheFrame)
{
  VR::XFBFrameTracker tracker;
  for (int i = 0; i < 3; ++i)
    Frame(tracker, i % 2 ? XFB_B : XFB_A, "llc");
  EXPECT_EQ(Frame(tracker, XFB_B, "lcc"), "iEE");
  // The same picture copied twice (the second with nothing drawn): two copies a frame, but the
  // first clears.
  VR::XFBFrameTracker twice;
  for (int i = 0; i < 4; ++i)
    EXPECT_EQ(Frame(twice, i % 2 ? XFB_B : XFB_A, "cc"), "EE");
}

// A pause menu adds a pass: the frame ends at the copy it ended at before, the new pass is a
// frame of its own, and after two such frames the pattern is the new one.
TEST(XFBFrameTracker, APassMore)
{
  VR::XFBFrameTracker tracker;
  for (int i = 0; i < 3; ++i)
    Frame(tracker, i % 2 ? XFB_B : XFB_A, "llc");
  EXPECT_EQ(Frame(tracker, XFB_B, "lllc"), "iiEE");
  EXPECT_EQ(Frame(tracker, XFB_A, "lllc"), "EEEE");
  EXPECT_EQ(Frame(tracker, XFB_B, "lllc"), "iiiE");
}

// A pass less, its last copy still leaving the colour (the frame was never ended): the next
// frame's first copy ends it and says so.
TEST(XFBFrameTracker, APassLess)
{
  VR::XFBFrameTracker tracker;
  for (int i = 0; i < 3; ++i)
    Frame(tracker, i % 2 ? XFB_B : XFB_A, "lll");
  EXPECT_EQ(Frame(tracker, XFB_B, "ll"), "ii");
  EXPECT_EQ(Frame(tracker, XFB_A, "ll"), "!E");
  EXPECT_EQ(Frame(tracker, XFB_B, "ll"), "iE");
  EXPECT_EQ(Frame(tracker, XFB_A, "ll"), "iE");
}

TEST(XFBFrameTracker, Reset)
{
  VR::XFBFrameTracker tracker;
  for (int i = 0; i < 3; ++i)
    Frame(tracker, i % 2 ? XFB_B : XFB_A, "llc");
  tracker.Reset();
  EXPECT_EQ(Frame(tracker, XFB_B, "llc"), "EEE");
}
