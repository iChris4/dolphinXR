// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <cmath>

#include <gtest/gtest.h>

#include "VideoCommon/VR/ScreenTexGen.h"

namespace
{
using VR::ScreenTexGen::ClipRows;
using VR::ScreenTexGen::FitScreenTexGen;
using VR::ScreenTexGen::Matrix34;
using Clip34 = std::array<std::array<float, 4>, 3>;

// Super Monkey Ball's camera: 75 x 60 degrees, near 0.1, far 20000.
constexpr std::array<float, 6> PROJECTION = {1.3032f, 0.0f, 1.7321f, 0.0f, -1.000005f, -0.1f};

// A view: turned 30 degrees about y, pitched down 10 degrees, then moved.
Matrix34 View()
{
  const float yaw = 0.5236f;
  const float pitch = -0.1745f;
  const float cy = std::cos(yaw), sy = std::sin(yaw), cp = std::cos(pitch), sp = std::sin(pitch);
  // R = Rx(pitch) * Ry(yaw)
  return {{{cy, 0.0f, sy, 0.3f}, {sp * sy, cp, -sp * cy, -3.5f}, {-cp * sy, sp, cp * cy, -17.0f}}};
}

// tex = s_clip (on clip x, y, z, w) * projection * position.
Matrix34 Compose(const Clip34& s_clip, const std::array<float, 6>& p, const Matrix34& position)
{
  const std::array<std::array<float, 4>, 4> projection = {{{p[0], 0.0f, p[1], 0.0f},
                                                           {0.0f, p[2], p[3], 0.0f},
                                                           {0.0f, 0.0f, p[4], p[5]},
                                                           {0.0f, 0.0f, -1.0f, 0.0f}}};
  std::array<std::array<float, 4>, 4> model_to_clip{};
  for (int r = 0; r < 4; ++r)
  {
    for (int c = 0; c < 4; ++c)
    {
      float sum = c == 3 ? projection[r][3] : 0.0f;
      for (int k = 0; k < 3; ++k)
        sum += projection[r][k] * position[k][c];
      model_to_clip[r][c] = sum;
    }
  }
  Matrix34 tex{};
  for (int r = 0; r < 3; ++r)
  {
    for (int c = 0; c < 4; ++c)
    {
      float sum = 0.0f;
      for (int k = 0; k < 4; ++k)
        sum += s_clip[r][k] * model_to_clip[k][c];
      tex[r][c] = sum;
    }
  }
  return tex;
}

void ExpectRows(const ClipRows& actual, const ClipRows& expected)
{
  for (int r = 0; r < 3; ++r)
  {
    for (int c = 0; c < 3; ++c)
      EXPECT_NEAR(actual[r][c], expected[r][c], 1e-4f) << "row " << r << " column " << c;
  }
}
}  // namespace

// The usual reflection texgen: the screen's NDC mapped to 0..1, t down.
TEST(ScreenTexGen, ReflectionProjectionIsFound)
{
  const Clip34 scale_bias = {
      {{0.5f, 0.0f, 0.0f, 0.5f}, {0.0f, -0.5f, 0.0f, 0.5f}, {0.0f, 0.0f, 0.0f, 1.0f}}};
  const Matrix34 view = View();
  const auto rows = FitScreenTexGen(PROJECTION, view, Compose(scale_bias, PROJECTION, view));
  ASSERT_TRUE(rows.has_value());
  ExpectRows(*rows, {{{0.5f, 0.0f, 0.5f}, {0.0f, -0.5f, 0.5f}, {0.0f, 0.0f, 1.0f}}});
}

// A copy of part of the screen, and a q row scaled by the game: still a place on the screen.
TEST(ScreenTexGen, ScaledAndOffsetProjectionIsFound)
{
  const Clip34 scale_bias = {
      {{0.8f, 0.0f, 0.0f, 1.2f}, {0.0f, -1.1f, 0.0f, 0.9f}, {0.0f, 0.0f, 0.0f, 2.0f}}};
  const Matrix34 view = View();
  const auto rows = FitScreenTexGen(PROJECTION, view, Compose(scale_bias, PROJECTION, view));
  ASSERT_TRUE(rows.has_value());
  ExpectRows(*rows, {{{0.8f, 0.0f, 1.2f}, {0.0f, -1.1f, 0.9f}, {0.0f, 0.0f, 2.0f}}});
}

// A planar mapping (s = x, t = z in model space) depends on depth: not a screen projection.
TEST(ScreenTexGen, PlanarMappingIsRejected)
{
  const Matrix34 planar = {
      {{1.0f, 0.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 1.0f, 0.0f}, {0.0f, 0.0f, 0.0f, 1.0f}}};
  EXPECT_FALSE(FitScreenTexGen(PROJECTION, View(), planar).has_value());
}

TEST(ScreenTexGen, ConstantIsRejected)
{
  const Matrix34 constant = {
      {{0.0f, 0.0f, 0.0f, 0.5f}, {0.0f, 0.0f, 0.0f, 0.5f}, {0.0f, 0.0f, 0.0f, 1.0f}}};
  EXPECT_FALSE(FitScreenTexGen(PROJECTION, View(), constant).has_value());
}

// A projected shadow: the light's own view and projection, not the camera's.
TEST(ScreenTexGen, LightProjectionIsRejected)
{
  const Clip34 scale_bias = {
      {{0.5f, 0.0f, 0.0f, 0.5f}, {0.0f, -0.5f, 0.0f, 0.5f}, {0.0f, 0.0f, 0.0f, 1.0f}}};
  const Matrix34 light_view = {
      {{1.0f, 0.0f, 0.0f, 0.0f}, {0.0f, 0.0f, -1.0f, 2.0f}, {0.0f, 1.0f, 0.0f, -40.0f}}};
  const std::array<float, 6> light_projection = {3.0f, 0.0f, 3.0f, 0.0f, -1.0f, -1.0f};
  const Matrix34 tex = Compose(scale_bias, light_projection, light_view);
  EXPECT_FALSE(FitScreenTexGen(PROJECTION, View(), tex).has_value());
}

TEST(ScreenTexGen, SingularProjectionIsRejected)
{
  const std::array<float, 6> flat = {0.0f, 0.0f, 1.7321f, 0.0f, -1.0f, -0.1f};
  const Matrix34 tex = {
      {{0.5f, 0.0f, 0.0f, 0.5f}, {0.0f, 0.5f, 0.0f, 0.5f}, {0.0f, 0.0f, 0.0f, 1.0f}}};
  EXPECT_FALSE(FitScreenTexGen(flat, View(), tex).has_value());
}

// Super Monkey Ball's bonus floors (logged): s = 0.5 x - 0.5 w, t = 0.5 y - 0.5 w, q = -w, so
// u = 0.5 - 0.5 ndc_x reads the copy mirrored left to right, v = 0.5 - 0.5 ndc_y as usual.
TEST(ScreenTexGen, MirroredXIsFound)
{
  const ClipRows rows = {{{0.5f, 0.0f, -0.5f}, {0.0f, 0.5f, -0.5f}, {0.0f, 0.0f, -1.0f}}};
  const auto mirrored = VR::ScreenTexGen::GetMirroredAxes(rows);
  EXPECT_TRUE(mirrored.x);
  EXPECT_FALSE(mirrored.y);
}

TEST(ScreenTexGen, UsualMappingIsNotMirrored)
{
  const ClipRows rows = {{{0.5f, 0.0f, 0.5f}, {0.0f, -0.5f, 0.5f}, {0.0f, 0.0f, 1.0f}}};
  const auto mirrored = VR::ScreenTexGen::GetMirroredAxes(rows);
  EXPECT_FALSE(mirrored.x);
  EXPECT_FALSE(mirrored.y);
}

TEST(ScreenTexGen, MirroredYIsFound)
{
  const ClipRows rows = {{{0.5f, 0.0f, 0.5f}, {0.0f, 0.5f, 0.5f}, {0.0f, 0.0f, 1.0f}}};
  const auto mirrored = VR::ScreenTexGen::GetMirroredAxes(rows);
  EXPECT_FALSE(mirrored.x);
  EXPECT_TRUE(mirrored.y);
}

// A rotated mapping has no mirrored axis to undo.
TEST(ScreenTexGen, RotatedMappingIsNotMirrored)
{
  const ClipRows rows = {{{0.0f, 0.5f, 0.5f}, {-0.5f, 0.0f, 0.5f}, {0.0f, 0.0f, 1.0f}}};
  const auto mirrored = VR::ScreenTexGen::GetMirroredAxes(rows);
  EXPECT_FALSE(mirrored.x);
  EXPECT_FALSE(mirrored.y);
}
