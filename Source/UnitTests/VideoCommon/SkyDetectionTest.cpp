// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <gtest/gtest.h>

#include <array>
#include <cmath>
#include <vector>

#include "VideoCommon/VR/SkyDetection.h"

using VR::SkyDetection::ClosestDistance;
using VR::SkyDetection::IsSkyEnclosure;
using VR::SkyDetection::IsSkyFar;
using VR::SkyDetection::Point;
using VR::SkyDetection::SceneFarTracker;

TEST(SkyDetection, ClosestDistance)
{
  EXPECT_LT(ClosestDistance({}), 0.0f);
  EXPECT_FLOAT_EQ(ClosestDistance({{3.0f, 4.0f, 0.0f}, {0.0f, 0.0f, -10.0f}}), 5.0f);
}

// Mario Kart: Double Dash!!'s sky dome: placed in the level, all around the camera, its closest
// vertex 85300 units away with a far plane of 200000 (near 10).
TEST(SkyDetection, DomeInTheLevelIsASky)
{
  EXPECT_TRUE(IsSkyEnclosure({-1.5e5f, -2.0e4f, -1.49e5f}, {1.6e5f, 9.0e4f, 1.77e5f}, 8.53e4f,
                             10.0f, 2.0e5f, 2.0e5f));
}

// Sonic Adventure 2's hall around the camera: its closest wall 1693 units away, far plane 100000.
TEST(SkyDetection, RoomAroundTheCameraIsNotASky)
{
  EXPECT_FALSE(IsSkyEnclosure({-7120.0f, -500.0f, -7120.0f}, {2417.0f, 3000.0f, 2417.0f}, 1693.0f,
                              1.0f, 1.0e5f, 1.0e5f));
}

// A far piece on one side of the camera only (a mountain ahead) is not around it.
TEST(SkyDetection, FarPieceAheadIsNotASky)
{
  EXPECT_FALSE(IsSkyEnclosure({-9.0e4f, -1.0e3f, -1.8e5f}, {9.0e4f, 4.0e4f, -9.0e4f}, 9.0e4f, 10.0f,
                              2.0e5f, 2.0e5f));
  EXPECT_FALSE(IsSkyEnclosure({1.0e4f, -1.0e3f, -1.8e5f}, {9.0e4f, 4.0e4f, 9.0e4f}, 9.0e4f, 10.0f,
                              2.0e5f, 2.0e5f));
}

// A draw drawn with the sky need only be far: Twilight Princess's cloud card, 38830 units away
// with a far plane of 160000 (near 1). A tree 20000 units away is not, nor is anything closer
// than 20 near planes.
TEST(SkyDetection, FarDrawIsAsFarAsASky)
{
  EXPECT_TRUE(IsSkyFar(3.883e4f, 1.0f, 1.6e5f, 1.6e5f));
  EXPECT_FALSE(IsSkyFar(2.0e4f, 1.0f, 1.6e5f, 1.6e5f));
  EXPECT_FALSE(IsSkyFar(150.0f, 10.0f, 600.0f, 600.0f));
  EXPECT_FALSE(IsSkyFar(-1.0f, 1.0f, 1.6e5f, 1.6e5f));
  EXPECT_FALSE(IsSkyFar(3.883e4f, 1.0f, 0.0f, 0.0f));
}

// Sonic Heroes draws its sky with a projection of its own (far 1000000), its closest vertex 35560
// units away; the scene is drawn with a far plane of 30000.
TEST(SkyDetection, SkyWithItsOwnFarPlaneComparesWithTheScene)
{
  const Point lo = {-4.9e4f, -2.0e4f, -4.975e4f};
  const Point hi = {4.9e4f, 3.0e4f, 3.826e4f};
  EXPECT_FALSE(IsSkyEnclosure(lo, hi, 3.556e4f, 1.0f, 1.0e6f, 0.0f));
  EXPECT_TRUE(IsSkyEnclosure(lo, hi, 3.556e4f, 1.0f, 1.0e6f, 3.0e4f));
  // The nearer of the two far planes counts: a scene far plane beyond the draw's own does not
  // make a nearer piece a sky, nor the reverse.
  EXPECT_TRUE(IsSkyEnclosure(lo, hi, 3.556e4f, 1.0f, 4.0e4f, 1.0e6f));
  EXPECT_FALSE(IsSkyEnclosure(lo, hi, 5000.0f, 1.0f, 4.0e4f, 1.0e6f));
}

TEST(SkyDetection, NearSkyNeedsTwentyNearPlanes)
{
  EXPECT_FALSE(
      IsSkyEnclosure({-50.0f, -5.0f, -50.0f}, {50.0f, 50.0f, 50.0f}, 15.0f, 1.0f, 40.0f, 40.0f));
}

TEST(SkyDetection, SceneFarIsTheMostUsedOne)
{
  SceneFarTracker tracker;
  EXPECT_EQ(tracker.Get(), 0.0f);
  tracker.AddWorldDraw(1.0e6f);
  for (int i = 0; i < 30; ++i)
    tracker.AddWorldDraw(3.0e4f);
  tracker.AddWorldDraw(4096.0f);
  EXPECT_EQ(tracker.Get(), 0.0f);
  tracker.EndFrame();
  EXPECT_EQ(tracker.Get(), 3.0e4f);
  // A frame without a 3D world forgets it.
  tracker.EndFrame();
  EXPECT_EQ(tracker.Get(), 0.0f);
}

namespace
{
using VR::SkyDetection::UpAxisEstimator;
using Matrix = std::array<float, 12>;

// The 3x4 row-major position matrix of a camera at the origin, turned by `yaw` about the world's
// up axis and pitched by `pitch` (radians), for a world whose up axis is Y (z_up false) or Z.
Matrix CameraMatrix(float yaw, float pitch, bool z_up)
{
  // World to view for a Y-up world: pitch * yaw.
  const float cy = std::cos(yaw), sy = std::sin(yaw), cp = std::cos(pitch), sp = std::sin(pitch);
  const float y_up[3][3] = {{cy, 0.0f, -sy}, {sp * sy, cp, sp * cy}, {cp * sy, -sp, cp * cy}};
  Matrix m{};
  for (int r = 0; r < 3; ++r)
  {
    for (int c = 0; c < 3; ++c)
    {
      // A Z-up world's (x, y, z) is the Y-up world's (x, z, -y).
      const int yc = z_up ? (c == 0 ? 0 : c == 1 ? 2 : 1) : c;
      const float sign = z_up && c == 1 ? -1.0f : 1.0f;
      m[r * 4 + c] = y_up[r][yc] * sign;
    }
  }
  return m;
}
}  // namespace

TEST(SkyDetection, UpAxisStaysYInAYUpWorld)
{
  UpAxisEstimator estimator;
  for (int frame = 0; frame < 600; ++frame)
  {
    const Matrix m = CameraMatrix(frame * 0.02f, 0.3f * std::sin(frame * 0.05f), false);
    estimator.Observe(m.data());
  }
  EXPECT_EQ(estimator.Axis(), 1);
  EXPECT_FALSE(estimator.Flipped());
}

TEST(SkyDetection, UpAxisFindsZInAZUpWorld)
{
  UpAxisEstimator estimator;
  for (int frame = 0; frame < 300; ++frame)
  {
    const Matrix m = CameraMatrix(frame * 0.02f, 0.2f, true);
    estimator.Observe(m.data());
  }
  EXPECT_EQ(estimator.Axis(), 2);
  EXPECT_FALSE(estimator.Flipped());
  // The chosen column is the world's up seen from the camera: its height is the cosine of the
  // camera's pitch.
  const Matrix m = CameraMatrix(0.0f, 0.2f, true);
  const auto up = estimator.Up(m.data());
  EXPECT_NEAR(up[1], std::cos(0.2f), 1e-5f);
}

TEST(SkyDetection, UpAxisKeepsItsChoiceWhenTheCameraLooksUpForAMoment)
{
  UpAxisEstimator estimator;
  for (int frame = 0; frame < 300; ++frame)
    estimator.Observe(CameraMatrix(frame * 0.02f, 0.0f, false).data());
  // Two seconds looking almost straight up, toward the world's -Z of the Y-up world.
  for (int frame = 0; frame < 120; ++frame)
    estimator.Observe(CameraMatrix(0.0f, -1.4f, false).data());
  EXPECT_EQ(estimator.Axis(), 1);
}

// Wii Sports Resort's skydiving: a Y-up world seen from a camera that looks steeply down for long,
// without turning; its forward axis points up on screen more than the world's up does.
TEST(SkyDetection, UpAxisStaysYUnderACameraLookingDown)
{
  UpAxisEstimator estimator;
  for (int frame = 0; frame < 1200; ++frame)
  {
    Matrix m = CameraMatrix(0.0f, -1.2f + 0.1f * std::sin(frame * 0.03f), false);
    // A slight roll, the formation swaying.
    const float roll = 0.15f * std::sin(frame * 0.02f);
    const float cr = std::cos(roll), sr = std::sin(roll);
    for (int c = 0; c < 3; ++c)
    {
      const float x = m[c], y = m[4 + c];
      m[c] = cr * x - sr * y;
      m[4 + c] = sr * x + cr * y;
    }
    estimator.Observe(m.data());
  }
  EXPECT_EQ(estimator.Axis(), 1);
  EXPECT_FALSE(estimator.Flipped());
}

TEST(SkyDetection, UpAxisOfAnUpsideDownModel)
{
  UpAxisEstimator estimator;
  for (int frame = 0; frame < 300; ++frame)
  {
    Matrix m = CameraMatrix(frame * 0.02f, 0.1f, false);
    // The sky model's Y axis points down (scaled by -1).
    for (int r = 0; r < 3; ++r)
      m[r * 4 + 1] = -m[r * 4 + 1];
    estimator.Observe(m.data());
  }
  EXPECT_EQ(estimator.Axis(), 1);
  EXPECT_TRUE(estimator.Flipped());
}

// Wind Waker's dome: centred on the camera across the ground, 66 units below it, its closest
// vertex 16140 units away with a far plane of 400000 (a twenty-fifth of it).
TEST(SkyDetection, DomeCentredOnTheCameraIsASky)
{
  using VR::SkyDetection::IsCentredSky;
  Matrix m = CameraMatrix(0.4f, 0.1f, false);
  const auto place = [&m](float across, float up) {
    // Up is the model's Y column, across its X column (unit columns: a rotation).
    for (int r = 0; r < 3; ++r)
      m[r * 4 + 3] = m[r * 4 + 1] * up + m[r * 4 + 0] * across;
  };
  const Point lo = {-1.5e4f, -2.0e3f, -1.6e4f};
  const Point hi = {1.5e4f, 1.4e4f, 1.6e4f};
  place(0.8f, -65.6f);
  EXPECT_TRUE(IsCentredSky(m.data(), lo, hi, 1.614e4f, 1.0f));
  EXPECT_FALSE(IsSkyEnclosure(lo, hi, 1.614e4f, 1.0f, 4.0e5f, 4.0e5f));
  // Twilight Princess: 2600 units above, for a dome 15600 units away.
  place(0.0f, 2600.0f);
  EXPECT_TRUE(IsCentredSky(m.data(), lo, hi, 1.557e4f, 1.0f));
  // Off the centre across the ground by more than a tenth of the closest distance: a level piece.
  place(2000.0f, 0.0f);
  EXPECT_FALSE(IsCentredSky(m.data(), lo, hi, 1.614e4f, 1.0f));
  // Further above or below than its closest vertex: the camera is outside it.
  place(0.0f, 2.0e4f);
  EXPECT_FALSE(IsCentredSky(m.data(), lo, hi, 1.614e4f, 1.0f));
  // Not around the camera, or near.
  place(0.0f, 0.0f);
  EXPECT_FALSE(IsCentredSky(m.data(), {1.0e3f, -2.0e3f, -1.6e4f}, hi, 1.614e4f, 1.0f));
  EXPECT_FALSE(IsCentredSky(m.data(), lo, hi, 15.0f, 1.0f));
  // Vertices already in view space (an identity matrix) say nothing of where the model is.
  Matrix identity{};
  identity[0] = identity[5] = identity[10] = 1.0f;
  EXPECT_FALSE(IsCentredSky(identity.data(), lo, hi, 1.614e4f, 1.0f));
}

// Melee's camera follows the fighters around Peach's Castle's dome, fixed in the level: its
// origin 270 units across the ground from the camera for a closest vertex 1484 units away, and 57
// units a few seconds later. The game's SkyMaxRelativeOffset keeps it a sky.
TEST(SkyDetection, GameWidensTheCentredSkyOffset)
{
  using VR::SkyDetection::IsCentredSky;
  Matrix m = CameraMatrix(0.2f, 0.05f, false);
  for (int r = 0; r < 3; ++r)
    m[r * 4 + 3] = m[r * 4 + 0] * 270.8f - m[r * 4 + 1] * 151.3f;
  const Point lo = {-1.4e3f, -1.5e2f, -1.4e3f};
  const Point hi = {1.4e3f, 1.2e3f, 1.4e3f};
  EXPECT_FALSE(IsCentredSky(m.data(), lo, hi, 1484.0f, 0.1f));
  EXPECT_TRUE(IsCentredSky(m.data(), lo, hi, 1484.0f, 0.1f, 0.25f));
  // Still off the centre by more than that: a level piece.
  for (int r = 0; r < 3; ++r)
    m[r * 4 + 3] = m[r * 4 + 0] * 400.0f;
  EXPECT_FALSE(IsCentredSky(m.data(), lo, hi, 1484.0f, 0.1f, 0.25f));
}

TEST(SkyDetection, VerdictsAreTestedAFewDrawsAFrame)
{
  using VR::SkyDetection::SkyVerdictCache;
  using Verdict = SkyVerdictCache::Verdict;
  SkyVerdictCache cache;
  cache.BeginFrame();
  for (u64 key = 0; key < SkyVerdictCache::TESTS_PER_FRAME; ++key)
  {
    ASSERT_EQ(cache.Lookup(key), Verdict::Test);
    cache.Store(key, key == 1);
  }
  // The budget is spent: the next draws wait for a later frame.
  EXPECT_EQ(cache.Lookup(100), Verdict::NotSky);
  EXPECT_EQ(cache.Lookup(1), Verdict::Sky);
  EXPECT_EQ(cache.Lookup(0), Verdict::NotSky);
  cache.BeginFrame();
  EXPECT_EQ(cache.Lookup(100), Verdict::Test);
}

TEST(SkyDetection, VerdictsAreTestedAgainAndASkyNeedsTwoMisses)
{
  using VR::SkyDetection::SkyVerdictCache;
  using Verdict = SkyVerdictCache::Verdict;
  SkyVerdictCache cache;
  const auto next_test = [&cache] {
    for (u32 frame = 0; frame < SkyVerdictCache::VERDICT_FRAMES; ++frame)
    {
      cache.BeginFrame();
      if (cache.Lookup(7) == Verdict::Test)
        return true;
    }
    return false;
  };
  ASSERT_TRUE(next_test());
  cache.Store(7, true);
  cache.BeginFrame();
  EXPECT_EQ(cache.Lookup(7), Verdict::Sky);
  // The verdict holds for VERDICT_FRAMES frames, then the draw is tested again.
  ASSERT_TRUE(next_test());
  cache.Store(7, false);
  cache.BeginFrame();
  EXPECT_EQ(cache.Lookup(7), Verdict::Sky);
  ASSERT_TRUE(next_test());
  cache.Store(7, false);
  cache.BeginFrame();
  EXPECT_EQ(cache.Lookup(7), Verdict::NotSky);
  // A draw that becomes a sky is one at once.
  ASSERT_TRUE(next_test());
  cache.Store(7, true);
  cache.BeginFrame();
  EXPECT_EQ(cache.Lookup(7), Verdict::Sky);
}
