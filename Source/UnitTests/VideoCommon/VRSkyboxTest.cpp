// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <gtest/gtest.h>

#include <array>
#include <cmath>

#include "VideoCommon/GeometryShaderManager.h"

namespace
{
// A 3x4 position matrix: a rotation about the vertical axis by about 4 degrees ([0][0] 0.9977, as
// Rogue Leader's camera) with the given translation.
std::array<float, 12> Matrix(float tx, float ty, float tz)
{
  return {0.997726f, 0.0f, -0.0674f, tx, 0.0f, 1.0f, 0.0f, ty, 0.0674f, 0.0f, 0.997726f, tz};
}

bool IsSky(float tx, float ty, float tz, float min_distance, float near_z)
{
  return IsSkyboxDraw(Matrix(tx, ty, tz).data(), min_distance, near_z);
}
}  // namespace

TEST(VRSkybox, ADomeAtTheCameraIsASky)
{
  // Rogue Leader's space dome: 21 units away at the closest, near plane 0.1.
  EXPECT_TRUE(IsSky(0.0f, 0.0f, 0.0f, 21.0f, 0.1f));
  EXPECT_TRUE(IsSky(-0.0f, 0.0f, -0.0f, 21.0f, 0.1f));
}

TEST(VRSkybox, RoundingNoiseScalesWithTheDistance)
{
  // Rogue Leader: a few millionths.
  EXPECT_TRUE(IsSky(-1.90735e-06f, 0.0f, 0.0f, 21.0f, 0.1f));
  EXPECT_TRUE(IsSky(0.0f, 7.62939e-06f, 0.0f, 21.0f, 0.1f));
  // SSX 3, with world positions around 200000: 1/128 and 1/64 of a unit, sky 100 units away.
  EXPECT_TRUE(IsSky(-0.0078125f, -0.015625f, 0.0f, 100.0f, 1.0f));
  // The same offset is not noise for geometry 5 units away.
  EXPECT_FALSE(IsSky(-0.0078125f, -0.015625f, 0.0f, 5.0f, 0.1f));
}

TEST(VRSkybox, AHudAtTheCameraIsNot)
{
  // Rogue Leader's cockpit gauges: no translation, 0.64 units away with a 0.1 near plane.
  EXPECT_FALSE(IsSky(0.0f, 0.0f, 0.0f, 0.64f, 0.1f));
  // Metroid Prime's closest sky piece: 8.7 units, near plane 0.2 (43 near planes).
  EXPECT_TRUE(IsSky(0.0f, 0.0f, 0.0f, 8.7f, 0.2f));
  EXPECT_FALSE(IsSky(0.0f, 0.0f, 0.0f, VR_SKYBOX_MIN_NEAR_PLANES * 0.2f * 0.99f, 0.2f));
}

TEST(VRSkybox, ObjectsAtTheCameraAfterASkyArePartOfIt)
{
  // Metroid Prime 3: a planet's atmosphere drawn around the camera after the sky, with its
  // projection load, 2.642 units away with a 0.2 near plane (13.2 near planes).
  EXPECT_FALSE(IsSky(0.0f, 0.0f, 0.0f, 2.642f, 0.2f));
  EXPECT_TRUE(IsSkyboxDraw(Matrix(0.0f, 0.0f, 0.0f).data(), 2.642f, 0.2f, true));
  // Rogue Leader's cockpit gauges stay out even after its sky.
  EXPECT_FALSE(IsSkyboxDraw(Matrix(0.0f, 0.0f, 0.0f).data(), 0.64f, 0.1f, true));
  // And an object away from the camera is still not a sky.
  EXPECT_FALSE(IsSkyboxDraw(Matrix(0.0f, -0.71f, 3.2f).data(), 2.0f, 0.1f, true));
}

TEST(VRSkybox, ObjectsAwayFromTheCameraAreNot)
{
  // Rogue Leader's ship in front of the camera.
  EXPECT_FALSE(IsSky(0.0f, -0.71f, 3.2f, 2.0f, 0.1f));
  // An object 50 units ahead.
  EXPECT_FALSE(IsSky(0.0f, 0.0f, -50.0f, 45.0f, 0.1f));
}

TEST(VRSkybox, IdentityIsNot)
{
  // Draws already in view space use the identity; they are not a sky.
  const std::array<float, 12> identity = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
  EXPECT_FALSE(IsSkyboxCandidate(identity.data(), 10000.0f));
  EXPECT_FALSE(IsSkyboxDraw(identity.data(), 100.0f, 0.1f));
}

TEST(VRSkybox, ACameraThatOnlyPitchesIsASky)
{
  // Metroid Prime 3's gunship cockpit: the camera only pitches (Z up turned to Y up), so [0][0] is
  // exactly 1 in some frames and one rounding step under it in others; the sky is 9 units away
  // with a 0.2 near plane.
  for (const float x : {1.0f, 0.99999994f})
  {
    const std::array<float, 12> pitch_only = {
        x,    0.0f,     0.0f,     0.0f,  // X unchanged
        0.0f, -0.0517f, 0.9987f,  0.0f,  // the pitch turning Z up into Y up
        0.0f, -0.9987f, -0.0517f, 0.0f};
    EXPECT_TRUE(IsSkyboxCandidate(pitch_only.data(), 0.2f));
    EXPECT_TRUE(IsSkyboxDraw(pitch_only.data(), 8.993f, 0.2f));
  }
}

TEST(VRSkybox, OnlyOriginsWithinTheNearPlaneAreCandidates)
{
  // The vertices are read only for draws whose origin is nearer to the camera than the near
  // plane: SSX 3's noise (near plane 1), Rogue Leader's dome (0.1).
  EXPECT_TRUE(IsSkyboxCandidate(Matrix(-0.0078125f, -0.015625f, 0.0f).data(), 1.0f));
  EXPECT_TRUE(IsSkyboxCandidate(Matrix(0.0f, 7.62939e-06f, 0.0f).data(), 0.1f));
  // Rogue Leader's ship, 3 units in front of a 0.1 near plane.
  EXPECT_FALSE(IsSkyboxCandidate(Matrix(0.0f, -0.71f, 3.2f).data(), 0.1f));
}

TEST(VRSkybox, AFarModelOffTheCameraIsNot)
{
  // Metroid Prime's map: pieces 2000 units away from the camera, whose origin is 2 units from it
  // (near plane 1). The origin is not at the camera, even if 2 is small next to 2000.
  EXPECT_FALSE(IsSkyboxCandidate(Matrix(0.0f, 0.0f, -2.028f).data(), 1.0f));
  EXPECT_FALSE(IsSky(0.0f, 0.0f, -2.028f, 3000.0f, 1.0f));
}

TEST(VRSkybox, AGamesMaxOffsetTakesADomeOffTheCamera)
{
  // Sonic Adventure DX keeps its sky dome below and behind the camera (near plane 1): Emerald
  // Coast's 130 units off, its closest vertex 1647 units away; Station Square's 26 off, 2157 away.
  constexpr float MAX_OFFSET = 200.0f;
  const auto emerald_coast = Matrix(0.0f, -129.344f, -15.2236f);
  EXPECT_FALSE(IsSkyboxCandidate(emerald_coast.data(), 1.0f));
  EXPECT_FALSE(IsSkyboxDraw(emerald_coast.data(), 1647.0f, 1.0f));
  EXPECT_TRUE(IsSkyboxCandidate(emerald_coast.data(), 1.0f, MAX_OFFSET));
  EXPECT_TRUE(IsSkyboxDraw(emerald_coast.data(), 1647.0f, 1.0f, false, MAX_OFFSET));
  EXPECT_TRUE(
      IsSkyboxDraw(Matrix(0.0f, -24.7735f, -9.23022f).data(), 2157.0f, 1.0f, false, MAX_OFFSET));
}

TEST(VRSkybox, AMaxOffsetStillNeedsTheCameraDeepInside)
{
  constexpr float MAX_OFFSET = 200.0f;
  // Level pieces of the same game: a cliff whose origin is 917 units away is not even read.
  EXPECT_FALSE(IsSkyboxCandidate(Matrix(915.194f, -62.8952f, -9.07955f).data(), 1.0f, MAX_OFFSET));
  // A piece 150 units off whose closest vertex is 1000 units away: the camera is not deep enough
  // inside it (a tenth of the distance at most).
  EXPECT_FALSE(IsSkyboxDraw(Matrix(150.0f, 0.0f, 0.0f).data(), 1000.0f, 1.0f, false, MAX_OFFSET));
  EXPECT_TRUE(IsSkyboxDraw(Matrix(90.0f, 0.0f, 0.0f).data(), 1000.0f, 1.0f, false, MAX_OFFSET));
  // A model 130 units off but near: not a sky.
  EXPECT_FALSE(IsSkyboxDraw(Matrix(0.0f, -129.0f, 0.0f).data(), 15.0f, 1.0f, false, MAX_OFFSET));
}

TEST(VRSkybox, AMaxOffsetLimitsTheOffsetAcrossTheDomesUpAxis)
{
  // Sonic Adventure DX on an Emerald Coast bridge, the camera pitched 18.6 degrees down: the
  // dome's origin is 428.7 units straight below the camera (its up axis, the matrix's Y column,
  // tilted towards the camera's back), the closest vertices of its three pieces 1349, 1975 and
  // 3267 units away. Its whole offset is more than 200 units and a tenth of 1349.
  constexpr float MAX_OFFSET = 10.0f;
  const float pitch = std::atan2(136.594f, 406.399f);
  const float c = std::cos(pitch);
  const float s = std::sin(pitch);
  // The dome scaled (0.72, 1.23, 0.72), then the camera's pitch.
  const std::array<float, 12> bridge = {0.7231f, 0.0f,        0.0f,         0.0f,
                                        0.0f,    1.2299f * c, -0.7231f * s, -406.399f,
                                        0.0f,    1.2299f * s, 0.7231f * c,  -136.594f};
  const SkyboxOffset offset = GetSkyboxOffset(bridge.data());
  EXPECT_NEAR(offset.horizontal, 0.0f, 0.5f);
  EXPECT_NEAR(offset.vertical, -428.7f, 0.5f);
  for (const float min_distance : {1349.0f, 1975.0f, 3267.0f})
    EXPECT_TRUE(IsSkyboxDraw(bridge.data(), min_distance, 1.0f, false, MAX_OFFSET));
  // The camera must still be inside the dome: its origin no farther than the closest vertex.
  EXPECT_FALSE(IsSkyboxDraw(bridge.data(), 420.0f, 1.0f, false, MAX_OFFSET));
  // Without the game's max offset, the original rule: the whole offset within the near plane.
  EXPECT_FALSE(IsSkyboxCandidate(bridge.data(), 1.0f));
  // A level piece 160 units across the ground, under the camera: not a candidate.
  EXPECT_FALSE(IsSkyboxCandidate(Matrix(160.0f, -400.0f, 0.0f).data(), 1.0f, MAX_OFFSET));
  EXPECT_TRUE(IsSkyboxCandidate(Matrix(0.0f, -400.0f, 0.0f).data(), 1.0f, MAX_OFFSET));
}
