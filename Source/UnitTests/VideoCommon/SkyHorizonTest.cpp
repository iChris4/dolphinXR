// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <gtest/gtest.h>

#include <array>
#include <cmath>

#include "VideoCommon/VR/SkyHorizon.h"

using VR::SkyHorizon::Row;

namespace
{
constexpr float FX = 1.2f;
constexpr float FY = 1.5f;
constexpr std::array<float, 4> VIEWPORT = {0.0f, 0.0f, 200.0f, 100.0f};
// The usual signs: x kept, y kept (pc.y < 0 for a game viewport whose height is negative).
constexpr Row PIXEL_CENTER = {0.002f, -0.004f, 1.0f, 0.0f};

struct Eyes
{
  std::array<Row, 4> projection{};
  std::array<Row, 2> z_row{};
};

// Both eyes looking through E = rotation(view): x_clip = FX e_x, y_clip = FY e_y, w = -e_z.
Eyes MakeEyes(const std::array<std::array<float, 3>, 3>& rotation)
{
  Eyes eyes;
  for (size_t eye = 0; eye < 2; ++eye)
  {
    for (size_t i = 0; i < 3; ++i)
    {
      eyes.projection[eye * 2][i] = FX * rotation[0][i];
      eyes.projection[eye * 2 + 1][i] = FY * rotation[1][i];
      eyes.z_row[eye][i] = rotation[2][i];
    }
    // The eyes' offsets (translation) leave directions alone.
    eyes.projection[eye * 2][3] = eye == 0 ? -0.03f : 0.03f;
  }
  return eyes;
}

// The head pitched up by `pitch` (radians): E = Rx(-pitch).
Eyes Pitched(float pitch)
{
  const float c = std::cos(pitch), s = std::sin(pitch);
  return MakeEyes({{{1, 0, 0}, {0, c, s}, {0, -s, c}}});
}

// The head rolled by `roll` (radians, about the view axis): E = Rz(-roll).
Eyes Rolled(float roll)
{
  const float c = std::cos(roll), s = std::sin(roll);
  return MakeEyes({{{c, s, 0}, {-s, c, 0}, {0, 0, 1}}});
}

// The line is normalized so that it reads in pixels: |a| + |b| = 1. The pixel center correction
// moves it by a fraction of a pixel.
float Value(const Row& line, float x, float y)
{
  return line[0] * x + line[1] * y + line[2];
}
}  // namespace

TEST(SkyHorizon, ALevelHeadSeesTheHorizonAcrossTheMiddle)
{
  const Eyes eyes = Pitched(0.0f);
  const auto lines =
      VR::SkyHorizon::ComputeLines(eyes.projection, eyes.z_row, PIXEL_CENTER, {0, 1, 0}, VIEWPORT);
  ASSERT_TRUE(lines);
  for (const Row& line : *lines)
  {
    EXPECT_EQ(line[3], 1.0f);
    // Pixel y runs down: the sky is at the top.
    EXPECT_GT(Value(line, 100, 10), 0.0f);
    EXPECT_LT(Value(line, 100, 90), 0.0f);
    EXPECT_NEAR(Value(line, 20, 50), 0.0f, 0.5f);
    EXPECT_NEAR(Value(line, 180, 50), 0.0f, 0.5f);
  }
}

TEST(SkyHorizon, LookingUpLowersTheHorizon)
{
  const float pitch = 0.35f;
  const Eyes eyes = Pitched(pitch);
  const auto lines =
      VR::SkyHorizon::ComputeLines(eyes.projection, eyes.z_row, PIXEL_CENTER, {0, 1, 0}, VIEWPORT);
  ASSERT_TRUE(lines);
  // A horizontal direction lands at ndc_y = -FY tan(pitch): below the middle.
  const float horizon_y = (1.0f + FY * std::tan(pitch)) * 0.5f * VIEWPORT[3];
  ASSERT_LT(horizon_y, VIEWPORT[3]);
  for (const Row& line : *lines)
  {
    EXPECT_NEAR(Value(line, 100, horizon_y), 0.0f, 0.5f);
    EXPECT_GT(Value(line, 100, horizon_y - 5), 0.0f);
    EXPECT_LT(Value(line, 100, horizon_y + 5), 0.0f);
  }
}

TEST(SkyHorizon, ARolledHeadTiltsTheHorizon)
{
  const Eyes eyes = Rolled(0.4f);
  const auto lines =
      VR::SkyHorizon::ComputeLines(eyes.projection, eyes.z_row, PIXEL_CENTER, {0, 1, 0}, VIEWPORT);
  ASSERT_TRUE(lines);
  for (const Row& line : *lines)
  {
    // Through the middle, tilted: the two ends of the middle row are on opposite sides.
    EXPECT_NEAR(Value(line, 100, 50), 0.0f, 0.5f);
    EXPECT_GT(Value(line, 100, 10), 0.0f);
    EXPECT_LT(Value(line, 10, 50) * Value(line, 190, 50), 0.0f);
  }
}

TEST(SkyHorizon, DegenerateInputsGiveNothing)
{
  const Eyes eyes = Pitched(0.0f);
  EXPECT_FALSE(VR::SkyHorizon::ComputeLines(eyes.projection, eyes.z_row, PIXEL_CENTER, {0, 1, 0},
                                            {0, 0, 0, 100}));
  EXPECT_FALSE(VR::SkyHorizon::ComputeLines({}, {}, PIXEL_CENTER, {0, 1, 0}, VIEWPORT));
}
