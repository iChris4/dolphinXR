// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <vector>

#include <gtest/gtest.h>

#include "VideoCommon/VR/OverlayRegions.h"

using VR::OverlayRegions::Merge;
using VR::OverlayRegions::Place;
using VR::OverlayRegions::Region;

namespace
{
bool Covers(const std::vector<Region>& regions, const Region& part)
{
  for (const Region& region : regions)
  {
    if (region.left <= part.left && region.top <= part.top && region.right >= part.right &&
        region.bottom >= part.bottom)
    {
      return true;
    }
  }
  return false;
}
}  // namespace

TEST(OverlayRegions, NothingDrawn)
{
  EXPECT_TRUE(Merge({}, 16, 4).empty());
  EXPECT_TRUE(Merge({{10, 10, 10, 50}, {10, 50, 40, 50}}, 16, 4).empty());
}

// A column of messages at the left, the graph and the numbers under it at the right.
TEST(OverlayRegions, JoinsNeighboursOnly)
{
  const std::vector<Region> drawn{
      {20, 20, 900, 70}, {20, 78, 400, 128}, {1400, 16, 1904, 350}, {1700, 366, 1904, 430}};
  const std::vector<Region> merged = Merge(drawn, 20, 4);
  ASSERT_EQ(merged.size(), 2u);
  EXPECT_EQ(merged[0], Region(20, 20, 900, 128));
  EXPECT_EQ(merged[1], Region(1400, 16, 1904, 430));
}

// Joining two regions may bring the result next to a third one, before them in the list.
TEST(OverlayRegions, ResultNeverOverlaps)
{
  const std::vector<Region> merged =
      Merge({{100, 0, 200, 50}, {0, 60, 90, 110}, {80, 100, 300, 300}, {0, 20, 40, 65}}, 12, 4);
  for (size_t a = 0; a < merged.size(); ++a)
  {
    for (size_t b = a + 1; b < merged.size(); ++b)
      EXPECT_FALSE(VR::OverlayRegions::AreNear(merged[a], merged[b], 0));
  }
}

TEST(OverlayRegions, KeepsToTheMaximum)
{
  std::vector<Region> drawn;
  for (int i = 0; i < 6; ++i)
    drawn.emplace_back(i * 200, 0, i * 200 + 50, 50);
  drawn.emplace_back(0, 1000, 50, 1050);
  const std::vector<Region> merged = Merge(drawn, 16, 3);
  EXPECT_LE(merged.size(), 3u);
  for (const Region& region : drawn)
    EXPECT_TRUE(Covers(merged, region));
  // The far one stays alone: joining it costs the most.
  EXPECT_NE(std::find(merged.begin(), merged.end(), Region(0, 1000, 50, 1050)), merged.end());
}

TEST(OverlayRegions, PlacesOnTheScreen)
{
  // The whole picture covers the screen.
  const auto whole = Place({0, 0, 1920, 1080}, 1920, 1080, 3.2f, 1.8f);
  EXPECT_FLOAT_EQ(whole.center_x, 0.0f);
  EXPECT_FLOAT_EQ(whole.center_y, 0.0f);
  EXPECT_FLOAT_EQ(whole.width, 3.2f);
  EXPECT_FLOAT_EQ(whole.height, 1.8f);

  // The top left quarter is to the left and up.
  const auto quarter = Place({0, 0, 960, 540}, 1920, 1080, 3.2f, 1.8f);
  EXPECT_FLOAT_EQ(quarter.center_x, -0.8f);
  EXPECT_FLOAT_EQ(quarter.center_y, 0.45f);
  EXPECT_FLOAT_EQ(quarter.width, 1.6f);
  EXPECT_FLOAT_EQ(quarter.height, 0.9f);
}
