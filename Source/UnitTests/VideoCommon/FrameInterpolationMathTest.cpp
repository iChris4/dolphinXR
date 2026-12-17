// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// VR frame interpolation's pure part (VideoCommon/VR/FrameInterpolationMath): blending a draw's
// transform between two game frames, pairing the draws of two frames, and the playback clock.

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "VideoCommon/VR/FrameInterpolationMath.h"

using namespace VR::FrameInterpolation;

namespace
{
constexpr float DEG = 0.01745329252f;

Affine Make(float rot_z_deg, float scale, std::array<float, 3> t, float shear_xy = 0.0f)
{
  // R(z) * diag(scale) with an optional shear (x += shear * y), then the translation.
  const float c = std::cos(rot_z_deg * DEG), s = std::sin(rot_z_deg * DEG);
  // M = R * [[scale, shear*scale, 0], [0, scale, 0], [0, 0, scale]]
  const float a = scale, b = shear_xy * scale;
  return {c * a, c * b - s * a,
          0,     t[0],  //
          s * a, s * b + c * a,
          0,     t[1],  //
          0,     0,
          a,     t[2]};
}

Affine MakeRotY(float deg, std::array<float, 3> t)
{
  const float c = std::cos(deg * DEG), s = std::sin(deg * DEG);
  return {c, 0, s, t[0], 0, 1, 0, t[1], -s, 0, c, t[2]};
}

void ExpectNear(const Affine& a, const Affine& b, float tolerance = 1e-4f)
{
  for (size_t i = 0; i < a.size(); ++i)
    EXPECT_NEAR(a[i], b[i], tolerance) << "coefficient " << i;
}

Affine Blend(const Affine& previous, const Affine& current, float weight)
{
  AffinePair pair;
  EXPECT_TRUE(PrepareAffinePair(previous, current, {}, true, &pair));
  return EvaluateAffinePair(pair, current, weight);
}

MatchEntry Entry(u64 combined, u64 geometry, u64 stable, const Affine& transform)
{
  MatchEntry e;
  e.combined = combined;
  e.geometry = geometry;
  e.stable = stable;
  e.transform = transform;
  return e;
}
}  // namespace

TEST(FrameInterpolationMath, EndpointsAreTheFrames)
{
  const Affine a = Make(10, 1, {1, 2, 3});
  const Affine b = Make(40, 1.5f, {11, -2, 7});
  ExpectNear(Blend(a, b, 0.0f), a);
  ExpectNear(Blend(a, b, 1.0f), b);
}

TEST(FrameInterpolationMath, MidpointOfRotationScaleTranslation)
{
  const Affine a = MakeRotY(0, {0, 0, 0});
  Affine b = MakeRotY(60, {10, 0, -20});
  ExpectNear(Blend(a, b, 0.5f), MakeRotY(30, {5, 0, -10}));

  const Affine c = Make(0, 1, {0, 0, 0});
  const Affine d = Make(0, 3, {0, 0, 0});
  ExpectNear(Blend(c, d, 0.5f), Make(0, 2, {0, 0, 0}));
}

TEST(FrameInterpolationMath, FastSpinsKeepTheirAngularSpeed)
{
  // A kart's wheel turns more than 90 degrees per frame.
  for (float angle : {120.0f, 170.0f, -120.0f})
  {
    const Affine a = Make(0, 1, {0, 0, 0});
    const Affine b = Make(angle, 1, {0, 0, 0});
    ExpectNear(Blend(a, b, 0.5f), Make(angle / 2, 1, {0, 0, 0}), 1e-3f);
    ExpectNear(Blend(a, b, 0.25f), Make(angle / 4, 1, {0, 0, 0}), 1e-3f);
  }
}

// SpongeBob's Boating Bash: a wheel modelled around its hub, 50 units from its matrix's origin,
// spins 140 degrees a frame about its axle (x) while the boat moves 50 units. Turned about the
// pivot, the hub goes straight and the wheel turns half-way; about the origin, the origin's swing
// threw the hub tens of units off the axle.
TEST(FrameInterpolationMath, AWheelTurnsAboutItsHub)
{
  const std::array<float, 3> hub = {0.0f, -40.0f, 30.0f};
  const auto wheel = [&hub](float spin_deg, float moved) {
    // translate(0, 0, moved) * translate(hub) * Rx(spin) * translate(-hub)
    const float c = std::cos(spin_deg * DEG), s = std::sin(spin_deg * DEG);
    const Affine r = {1, 0, 0, 0, 0, c, -s, 0, 0, s, c, 0};
    Affine m = r;
    for (size_t i = 0; i < 3; ++i)
    {
      m[i * 4 + 3] = hub[i] - (r[i * 4] * hub[0] + r[i * 4 + 1] * hub[1] + r[i * 4 + 2] * hub[2]);
    }
    m[11] += moved;
    return m;
  };
  const std::array<float, 3> pivot =
      MeshPivot({hub[0] - 12, hub[1] - 14, hub[2] - 14}, {hub[0] + 12, hub[1] + 14, hub[2] + 14});
  EXPECT_NEAR(pivot[0], hub[0], 1e-4f);
  EXPECT_NEAR(pivot[1], hub[1], 1e-4f);
  EXPECT_NEAR(pivot[2], hub[2], 1e-4f);

  const Affine a = wheel(0.0f, 0.0f);
  const Affine b = wheel(140.0f, 50.0f);
  AffinePair pair;
  ASSERT_TRUE(PrepareAffinePair(a, b, {}, true, &pair, pivot));
  ExpectNear(EvaluateAffinePair(pair, b, 0.5f), wheel(70.0f, 25.0f), 1e-3f);
  ExpectNear(EvaluateAffinePair(pair, b, 0.25f), wheel(35.0f, 12.5f), 1e-3f);
  ExpectNear(EvaluateAffinePair(pair, b, 0.0f), a, 1e-3f);
  ExpectNear(EvaluateAffinePair(pair, b, 1.0f), b, 1e-3f);
  // The rules follow the hub: the boat's 50 units.
  const std::array<float, 3> hub_a = {AtPivot(a, pivot)[3], AtPivot(a, pivot)[7],
                                      AtPivot(a, pivot)[11]};
  const std::array<float, 3> hub_b = {AtPivot(b, pivot)[3], AtPivot(b, pivot)[7],
                                      AtPivot(b, pivot)[11]};
  EXPECT_NEAR(hub_b[2] - hub_a[2], 50.0f, 1e-3f);
  EXPECT_NEAR(hub_b[1] - hub_a[1], 0.0f, 1e-3f);

  // About the origin, half-way puts the hub off the axle.
  const Affine origin_half = Blend(a, b, 0.5f);
  const Affine expected = wheel(70.0f, 25.0f);
  const Affine hub_now = AtPivot(origin_half, pivot), hub_expected = AtPivot(expected, pivot);
  const float dy = hub_now[7] - hub_expected[7], dz = hub_now[11] - hub_expected[11];
  EXPECT_GT(std::sqrt(dy * dy + dz * dz), 10.0f);
}

// A mesh built around its matrix's origin keeps it: the pivot is the origin, and the pair is the
// same as without one.
TEST(FrameInterpolationMath, MeshesAroundTheirOriginKeepIt)
{
  // A box whose centre is under a half diagonal from the origin (a door on its hinge).
  EXPECT_EQ(MeshPivot({0, -1, -0.1f}, {4, 1, 0.1f}), (std::array<float, 3>{}));
  EXPECT_EQ(MeshPivot({-5, -5, -5}, {5, 5, 5}), (std::array<float, 3>{}));
  // A point: no size.
  EXPECT_EQ(MeshPivot({3, 3, 3}, {3, 3, 3}), (std::array<float, 3>{}));
  // Far from the origin (vertices in world space under the camera's matrix).
  EXPECT_EQ(MeshPivot({100, 0, 0}, {110, 10, 10}), (std::array<float, 3>{105, 5, 5}));
  // Not finite: the origin.
  constexpr float INF = std::numeric_limits<float>::infinity();
  EXPECT_EQ(MeshPivot({INF, INF, INF}, {-INF, -INF, -INF}), (std::array<float, 3>{}));

  const Affine a = Make(10, 1, {1, 2, -300});
  const Affine b = Make(40, 1.1f, {6, 2, -290});
  AffinePair with_zero, without;
  ASSERT_TRUE(PrepareAffinePair(a, b, {}, true, &with_zero, {}));
  ASSERT_TRUE(PrepareAffinePair(a, b, {}, true, &without));
  EXPECT_EQ(EvaluateAffinePair(with_zero, b, 0.37f), EvaluateAffinePair(without, b, 0.37f));
}

// SADX squashes the spin-dash ball between the character's rotation and the ball's spin: M =
// squash * spin. Split as rotation * stretch, its stretch turned with the spin and the ball lost
// its shape half-way; split with the stretch last, the squash stays and the spin is slerped.
TEST(FrameInterpolationMath, ASquashedSpinKeepsItsShape)
{
  const auto squashed_spin = [](float deg) {
    const float c = std::cos(deg * DEG), s = std::sin(deg * DEG);
    // diag(1, 0.6, 1) * Rz(deg).
    return Affine{c, -s, 0, 0, 0.6f * s, 0.6f * c, 0, 0, 0, 0, 1, -50};
  };
  AffinePair pair;
  ASSERT_TRUE(PrepareAffinePair(squashed_spin(0), squashed_spin(150), {}, true, &pair));
  EXPECT_TRUE(pair.left);
  ExpectNear(EvaluateAffinePair(pair, squashed_spin(150), 0.5f), squashed_spin(75), 1e-3f);
  ExpectNear(EvaluateAffinePair(pair, squashed_spin(150), 0.25f), squashed_spin(37.5f), 1e-3f);
  ExpectNear(EvaluateAffinePair(pair, squashed_spin(150), 0.0f), squashed_spin(0), 1e-4f);
  // A rigid turn keeps the usual split.
  ASSERT_TRUE(PrepareAffinePair(MakeRotY(0, {0, 0, 0}), MakeRotY(60, {0, 0, 0}), {}, true, &pair));
  EXPECT_FALSE(pair.left);
}

TEST(FrameInterpolationMath, ShearBlends)
{
  // Lakitu sways by tilting his whole body: a sheared matrix.
  const Affine a = Make(20, 1, {0, 0, 0}, 0.2f);
  const Affine b = Make(20, 1, {0, 0, 0}, 0.6f);
  ExpectNear(Blend(a, b, 0.5f), Make(20, 1, {0, 0, 0}, 0.4f));
}

TEST(FrameInterpolationMath, CutsAreNotBlended)
{
  AffinePair pair;
  const TranslationGate gate{1500.0f, 0.25f};
  // A teleport near the camera.
  EXPECT_FALSE(
      PrepareAffinePair(Make(0, 1, {0, 0, -100}), Make(0, 1, {2000, 0, -100}), gate, true, &pair));
  // The same step far away is a camera turn.
  EXPECT_TRUE(PrepareAffinePair(Make(0, 1, {0, 0, -100000}), Make(0, 1, {2000, 0, -100000}), gate,
                                true, &pair));
  // Singular, not finite, a mirror appearing.
  EXPECT_FALSE(PrepareAffinePair(Make(0, 1, {0, 0, 0}), Make(0, 0, {0, 0, 0}), gate, true, &pair));
  Affine nan = Make(0, 1, {0, 0, 0});
  nan[5] = std::numeric_limits<float>::quiet_NaN();
  EXPECT_FALSE(PrepareAffinePair(Make(0, 1, {0, 0, 0}), nan, gate, true, &pair));
  Affine mirrored = Make(0, 1, {0, 0, 0});
  mirrored[10] = -1.0f;
  EXPECT_FALSE(PrepareAffinePair(Make(0, 1, {0, 0, 0}), mirrored, gate, true, &pair));
  // A mirrored draw that stays mirrored blends.
  Affine mirrored2 = Make(30, 1, {0, 0, 0});
  mirrored2[10] = -1.0f;
  EXPECT_TRUE(PrepareAffinePair(mirrored, mirrored2, gate, true, &pair));
  const Affine mid = EvaluateAffinePair(pair, mirrored2, 0.5f);
  EXPECT_NEAR(mid[10], -1.0f, 1e-4f);
}

TEST(FrameInterpolationMath, NormalMatricesIgnoreTranslation)
{
  AffinePair pair;
  const Affine a = Make(0, 1, {0, 0, 0});
  Affine b = Make(90, 1, {0, 0, 0});
  b[3] = 1e9f;  // ignored
  ASSERT_TRUE(PrepareAffinePair(a, b, {}, false, &pair));
  Affine expected = Make(45, 1, {0, 0, 0});
  const Affine mid = EvaluateAffinePair(pair, b, 0.5f);
  for (size_t i : {0u, 1u, 2u, 4u, 5u, 6u, 8u, 9u, 10u})
    EXPECT_NEAR(mid[i], expected[i], 1e-4f);
}

TEST(FrameInterpolationMath, PaletteRows)
{
  std::vector<Row> a = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}};
  std::vector<Row> b = {{1, 0, 0, 10}, {0, 1, 0, 0}, {0, 0, 1, 0}};
  EXPECT_TRUE(CanLerpMatrixRows(a, b, {}));
  const Row mid = LerpRow(a[0], b[0], 0.5f);
  EXPECT_FLOAT_EQ(mid[3], 5.0f);
  b[0][3] = 5000;
  EXPECT_FALSE(CanLerpMatrixRows(a, b, {}));
  b[0][3] = std::numeric_limits<float>::infinity();
  EXPECT_FALSE(CanLerpMatrixRows(a, b, {}));
}

TEST(FrameInterpolationMath, PaletteSlotsReloadedByTheGame)
{
  // Wind Waker's grass clumps: the game loaded the same clumps into other slots.
  const std::vector<Affine> before = {Make(0, 1, {0, 0, -300}), Make(10, 1, {40, 0, -320}),
                                      Make(20, 1, {-30, 5, -280}), Make(30, 1, {15, -8, -350})};
  const std::vector<Affine> now = {before[2], before[0], before[3], before[1]};
  std::array<u32, 4> source{};
  ASSERT_TRUE(FindMovedPaletteSlots(before, now, source));
  EXPECT_EQ(source, (std::array<u32, 4>{2, 0, 3, 1}));
  // Two clumps swapped.
  const std::vector<Affine> swapped = {before[1], before[0], before[2], before[3]};
  ASSERT_TRUE(FindMovedPaletteSlots(before, swapped, source));
  EXPECT_EQ(source, (std::array<u32, 4>{1, 0, 2, 3}));
  // The same slots unmoved, or moved a little.
  EXPECT_FALSE(FindMovedPaletteSlots(before, before, source));
}

TEST(FrameInterpolationMath, PaletteSlotsOfASkeletonMovingFast)
{
  // Super Mario Sunshine: Mario's thigh (its slots as traced), bones 5 to 50 units apart, moved 52
  // units up and 14 towards the camera between two frames while its bones swung a little. The
  // knee's bones are now where the hip's were: each slot has a closer matrix among the other slots,
  // and the same slots still hold.
  const std::vector<Affine> now = {
      Make(0, 1, {-2, -18, -783}),  Make(5, 1, {-7, -20, -778}),  Make(10, 1, {-7, -22, -775}),
      Make(15, 1, {0, 33, -758}),   Make(20, 1, {-3, -19, -782}), Make(25, 1, {-5, -20, -778}),
      Make(30, 1, {-11, 27, -764}), Make(35, 1, {0, -17, -787}),  Make(40, 1, {3, -19, -777})};
  std::vector<Affine> before;
  for (size_t i = 0; i < now.size(); ++i)
  {
    Affine m = now[i];
    m[3] += i % 2 ? 1.5f : -1.0f;
    m[7] -= 52.0f;
    m[11] -= 14.0f;
    before.push_back(m);
  }
  // Without the motion the slots would pair by closeness.
  std::array<u32, 9> source{};
  double same = 0.0, closest = 0.0;
  for (size_t i = 0; i < now.size(); ++i)
  {
    double best = std::numeric_limits<double>::infinity();
    for (size_t j = 0; j < now.size(); ++j)
      best = std::min(best, AffineDistanceSquared(before[j], now[i]));
    same += AffineDistanceSquared(before[i], now[i]);
    closest += best;
  }
  ASSERT_GT(same, 4.0 * closest);
  EXPECT_FALSE(FindMovedPaletteSlots(before, now, source));
  // Turning 25 degrees as well.
  const Affine turn = MakeRotY(25, {0, 0, 0});
  std::vector<Affine> turned;
  for (const Affine& m : now)
  {
    Affine centred = m;
    centred[11] += 780.0f;
    Affine t = MultiplyAffine(turn, centred);
    t[11] -= 780.0f;
    turned.push_back(t);
  }
  EXPECT_FALSE(FindMovedPaletteSlots(before, turned, source));
}

TEST(FrameInterpolationMath, AnimationWrapsAreCuts)
{
  // Coconut Mall's escalator steps move 1 unit a frame, then jump back 19 to start again.
  const Affine previous = Make(0, 1, {0, 0, -100});
  Affine predicted = previous;
  predicted[3] += 1.0f;
  EXPECT_TRUE(IsAnimationWrap(previous, predicted, Make(0, 1, {-19, 0, -100})));
  // Going on, or turning back at the same speed, is motion.
  EXPECT_FALSE(IsAnimationWrap(previous, predicted, Make(0, 1, {1, 0, -100})));
  EXPECT_FALSE(IsAnimationWrap(previous, predicted, Make(0, 1, {-1, 0, -100})));
  // A jump sideways, or with a turn, is not a wrap.
  EXPECT_FALSE(IsAnimationWrap(previous, predicted, Make(0, 1, {0, 19, -100})));
  EXPECT_FALSE(IsAnimationWrap(previous, predicted, Make(30, 1, {-19, 0, -100})));
}

TEST(FrameInterpolationMath, AffineInverse)
{
  const Affine m = Make(25, 1.7f, {3, -4, 9}, 0.3f);
  const std::optional<Affine> inverse = InvertAffine(m);
  ASSERT_TRUE(inverse);
  ExpectNear(MultiplyAffine(*inverse, m), {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0});
  ExpectNear(MultiplyAffine(m, *inverse), {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0});
  EXPECT_FALSE(InvertAffine({1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0}));
}

// A camera motion of a mirrored game's view space, for eye rows that take the point flipped
// (I-Ninja: the replays turned the camera the other way).
TEST(FrameInterpolationMath, MirroredMotion)
{
  const Affine k = MakeRotY(12, {3, -1, -4});
  for (const bool flip_x : {false, true})
  {
    for (const bool flip_y : {false, true})
    {
      const float sx = flip_x ? -1.0f : 1.0f, sy = flip_y ? -1.0f : 1.0f;
      const Affine s = {sx, 0, 0, 0, 0, sy, 0, 0, 0, 0, 1, 0};
      // Applied to the flipped point, it gives the moved point flipped.
      ExpectNear(MultiplyAffine(MirrorAffine(k, flip_x, flip_y), s), MultiplyAffine(s, k));
    }
  }
  ExpectNear(MirrorAffine(k, false, false), k);
  // A yaw seen in a mirror turns the other way, and a sideways step goes the other side.
  ExpectNear(MirrorAffine(k, true, false), MakeRotY(-12, {-3, -1, -4}));
}

namespace
{
// A camera's view (world -> view) looking with a yaw from a position.
Affine View(float yaw_deg, std::array<float, 3> position)
{
  const Affine camera = MakeRotY(yaw_deg, position);
  return *InvertAffine(camera);
}

// Static scenery: objects at their places in the world, some scaled and turned.
std::vector<Affine> Scenery(size_t count)
{
  std::vector<Affine> world;
  for (size_t i = 0; i < count; ++i)
  {
    const float f = static_cast<float>(i);
    world.push_back(
        MultiplyAffine(MakeRotY(f * 37.0f, {f * 13.0f - 60, f * 2.0f, -40.0f - f * 9.0f}),
                       Make(f * 11.0f, 0.5f + f * 0.1f, {0, 0, 0})));
  }
  return world;
}
}  // namespace

// The scenery agrees on the camera's motion; moving objects do not count against it.
TEST(FrameInterpolationMath, CameraMotionFromStaticScenery)
{
  const Affine view0 = View(10, {0, 2, 0});
  const Affine view1 = View(16, {3, 2, -5});
  std::vector<std::pair<Affine, Affine>> pairs;
  for (const Affine& w : Scenery(20))
    pairs.emplace_back(MultiplyAffine(view0, w), MultiplyAffine(view1, w));
  // Five objects that moved in the world.
  for (int i = 0; i < 5; ++i)
  {
    const Affine w0 = MakeRotY(i * 20.0f, {i * 5.0f, 0, -30});
    const Affine w1 = MakeRotY(i * 20.0f + 15, {i * 5.0f + 4, 0, -33});
    pairs.emplace_back(MultiplyAffine(view0, w0), MultiplyAffine(view1, w1));
  }
  const std::optional<CameraMotion> estimate = EstimateCameraMotion(pairs, 0.05f);
  ASSERT_TRUE(estimate);
  EXPECT_EQ(estimate->inliers, 20u);
  ExpectNear(estimate->motion, MultiplyAffine(view1, *InvertAffine(view0)), 1e-3f);

  // Too few static draws, or no agreement: no motion.
  std::vector<std::pair<Affine, Affine>> few(pairs.begin(), pairs.begin() + 5);
  EXPECT_FALSE(EstimateCameraMotion(few, 0.05f));
  std::vector<std::pair<Affine, Affine>> moving;
  for (int i = 0; i < 20; ++i)
  {
    moving.emplace_back(MakeRotY(i * 7.0f, {i * 1.0f, 0, -20}),
                        MakeRotY(i * 13.0f, {i * 3.0f, i * 0.5f, -25}));
  }
  EXPECT_FALSE(EstimateCameraMotion(moving, 0.05f));
}

// Characters running with the camera outnumber the level (Sonic Heroes: 61 level pairs, 148 parts
// of the team, each turned by its animation): the level's motion is still the camera's when no
// other motion comes near it. A second motion with half as many pairs leaves it unknown.
TEST(FrameInterpolationMath, CameraMotionFromAMinorityThatDominates)
{
  const Affine view0 = View(10, {0, 2, 0});
  const Affine view1 = View(12, {0.5f, 2, -2});
  std::vector<std::pair<Affine, Affine>> pairs;
  for (const Affine& w : Scenery(20))
    pairs.emplace_back(MultiplyAffine(view0, w), MultiplyAffine(view1, w));
  // Parts in front of the camera, each turned its own way, about where they were in view.
  for (int i = 0; i < 50; ++i)
  {
    const float f = static_cast<float>(i);
    pairs.emplace_back(MakeRotY(f * 7.0f, {f * 0.1f - 2, -1, -6}),
                       MakeRotY(f * 7.0f + 5.0f + f * 0.3f, {f * 0.1f - 2, -0.9f, -6}));
  }
  const std::optional<CameraMotion> estimate = EstimateCameraMotion(pairs, 0.05f);
  ASSERT_TRUE(estimate);
  EXPECT_EQ(estimate->inliers, 20u);
  ExpectNear(estimate->motion, MultiplyAffine(view1, *InvertAffine(view0)), 1e-3f);

  // Eleven of the parts move together (a vehicle): 20 is not twice 11. Without distances that
  // leaves the camera unknown; with them the scenery, 40 to 220 units away against the vehicle's
  // 8, is the camera's.
  const Affine vehicle = MakeRotY(3.0f, {0.4f, 0, -0.3f});
  for (int i = 0; i < 11; ++i)
  {
    const Affine part = Make(static_cast<float>(i) * 13.0f, 1, {i * 0.4f, 0, -8});
    pairs.emplace_back(part, MultiplyAffine(vehicle, part));
  }
  EXPECT_FALSE(EstimateCameraMotion(pairs, 0.05f));
  std::vector<float> distances;
  for (const auto& pair : pairs)
  {
    const Affine& m = pair.second;
    distances.push_back(std::sqrt(m[3] * m[3] + m[7] * m[7] + m[11] * m[11]));
  }
  CameraEstimateReport report;
  const std::optional<CameraMotion> with_distances =
      EstimateCameraMotion(pairs, 0.05f, &report, distances);
  ASSERT_TRUE(with_distances);
  EXPECT_EQ(with_distances->inliers, 20u);
  EXPECT_EQ(report.runner_up, 11u);
  EXPECT_GT(report.distance, 3.0f * report.runner_up_distance);
  // The same eleven as far away as the scenery (a moving platform): unknown again.
  for (int i = 0; i < 11; ++i)
    distances[pairs.size() - 11 + i] = distances[i];
  EXPECT_FALSE(EstimateCameraMotion(pairs, 0.05f, &report, distances));
}

// The team running with the camera moves alike and outnumbers the level, even past 30% of the pairs
// (Sonic Heroes: 65 parts 70 units away against 37 level pieces 11000 away): the far motion is the
// camera's.
TEST(FrameInterpolationMath, CameraMotionIsTheFarWorld)
{
  const Affine view0 = View(10, {0, 2, 0});
  const Affine view1 = View(13, {0.5f, 2, -3});
  std::vector<std::pair<Affine, Affine>> pairs;
  std::vector<float> distances;
  const auto add = [&](const Affine& from, const Affine& to) {
    pairs.emplace_back(from, to);
    distances.push_back(std::sqrt(to[3] * to[3] + to[7] * to[7] + to[11] * to[11]));
  };
  // The level's pieces, far away.
  for (const Affine& w : Scenery(14))
  {
    const Affine far = MultiplyAffine(MakeRotY(0, {0, 0, -3000}), w);
    add(MultiplyAffine(view0, far), MultiplyAffine(view1, far));
  }
  // The team's parts, in front of the camera, all moving alike in view (with the camera).
  const Affine team = MakeRotY(0.5f, {0.02f, 0, 0.01f});
  for (int i = 0; i < 24; ++i)
  {
    const Affine part = Make(static_cast<float>(i) * 9.0f, 1, {i * 0.2f - 2, -1, -7});
    add(part, MultiplyAffine(team, part));
  }
  ASSERT_GE(24 * 10, static_cast<int>(pairs.size()) * 3);
  // Without distances the team's motion wins (the larger group, past 30%).
  const std::optional<CameraMotion> by_count = EstimateCameraMotion(pairs, 0.05f);
  ASSERT_TRUE(by_count);
  EXPECT_EQ(by_count->inliers, 24u);
  // With them, the world's.
  CameraEstimateReport report;
  const std::optional<CameraMotion> estimate =
      EstimateCameraMotion(pairs, 0.05f, &report, distances);
  ASSERT_TRUE(estimate);
  EXPECT_TRUE(report.far_world);
  EXPECT_EQ(estimate->inliers, 14u);
  ExpectNear(estimate->motion, MultiplyAffine(view1, *InvertAffine(view0)), 1e-2f);
  // A far group under 8 pairs (7 against 24) is not taken over it.
  pairs.erase(pairs.begin(), pairs.begin() + 7);
  distances.erase(distances.begin(), distances.begin() + 7);
  EstimateCameraMotion(pairs, 0.05f, &report, distances);
  EXPECT_FALSE(report.far_world);
}

// Two characters running with the camera, each of its parts moving with its own animation, come
// before the level (Sonic Heroes: 20 pairs 72 units away, 20 at 67, then the level's 20 at 9441):
// the third group, the far one, is the camera's.
TEST(FrameInterpolationMath, CameraMotionIsTheFarWorldBehindTwoCharacters)
{
  const Affine view0 = View(-20, {4, 2, 0});
  const Affine view1 = View(-17, {4.5f, 2, -2});
  std::vector<std::pair<Affine, Affine>> pairs;
  std::vector<float> distances;
  const auto add = [&](const Affine& from, const Affine& to) {
    pairs.emplace_back(from, to);
    distances.push_back(std::sqrt(to[3] * to[3] + to[7] * to[7] + to[11] * to[11]));
  };
  for (int character = 0; character < 2; ++character)
  {
    const Affine motion = MakeRotY(4.0f + character * 3.0f, {0.2f * character, 0, 0.1f});
    for (int i = 0; i < 20; ++i)
    {
      const Affine part =
          Make(static_cast<float>(i) * 11.0f, 1, {character * 3.0f - 1.5f, -1, -6.5f - i * 0.05f});
      add(part, MultiplyAffine(motion, part));
    }
  }
  for (const Affine& w : Scenery(18))
  {
    const Affine far = MultiplyAffine(MakeRotY(0, {0, 0, -5000}), w);
    add(MultiplyAffine(view0, far), MultiplyAffine(view1, far));
  }
  CameraEstimateReport report;
  const std::optional<CameraMotion> estimate =
      EstimateCameraMotion(pairs, 0.05f, &report, distances);
  ASSERT_TRUE(estimate);
  EXPECT_TRUE(report.far_world);
  EXPECT_EQ(estimate->inliers, 18u);
  ExpectNear(estimate->motion, MultiplyAffine(view1, *InvertAffine(view0)), 1e-2f);
}

// A close character drawn in many pieces outnumbers a room of a few big ones by more than three
// to one, and the room is not three times as far (Chibi-Robo: 86 and 35 pairs of his about 75
// units away, the furniture's 20 at 180): the room is still the camera's.
TEST(FrameInterpolationMath, CameraMotionIsTheRoomBehindACloseCharacter)
{
  const Affine view0 = View(5, {0, 0, 0});
  const Affine view1 = View(6, {0.05f, -0.2f, -1.0f});
  const auto run = [&](float room_distance, CameraEstimateReport* report) {
    std::vector<std::pair<Affine, Affine>> pairs;
    std::vector<float> distances;
    const auto add = [&](const Affine& from, const Affine& to) {
      pairs.emplace_back(from, to);
      distances.push_back(std::sqrt(to[3] * to[3] + to[7] * to[7] + to[11] * to[11]));
    };
    const std::array<std::pair<int, float>, 2> groups{{{86, 72.0f}, {35, 77.0f}}};
    for (size_t g = 0; g < groups.size(); ++g)
    {
      const Affine motion = MakeRotY(2.0f - 5.0f * g, {0.1f * g, 0.05f, 0.3f});
      for (int i = 0; i < groups[g].first; ++i)
      {
        const Affine part = Make(static_cast<float>(i) * 7.0f, 0.3f,
                                 {i * 0.05f - 2, -8 + i * 0.03f, -groups[g].second - i * 0.01f});
        add(part, MultiplyAffine(motion, part));
      }
    }
    for (int i = 0; i < 20; ++i)
    {
      const Affine piece = Make(static_cast<float>(i) * 17.0f, 8,
                                {i * 4.0f - 40, -10 + i * 0.5f, -room_distance - i * 0.5f});
      add(MultiplyAffine(view0, piece), MultiplyAffine(view1, piece));
    }
    return EstimateCameraMotion(pairs, 0.05f, report, distances);
  };
  CameraEstimateReport report;
  const std::optional<CameraMotion> estimate = run(180.0f, &report);
  ASSERT_TRUE(estimate);
  EXPECT_TRUE(report.far_world);
  EXPECT_EQ(estimate->inliers, 20u);
  ExpectNear(estimate->motion, MultiplyAffine(view1, *InvertAffine(view0)), 1e-2f);
  // Furniture not twice as far as the character (a platform he stands on): the character's.
  const std::optional<CameraMotion> close = run(110.0f, &report);
  ASSERT_TRUE(close);
  EXPECT_FALSE(report.far_world);
  EXPECT_EQ(close->inliers, 86u);
}

// Between the frames every static object is seen from one camera turning by slerp and moving on a
// straight line: pieces of a building stay together, whatever their distance.
// A mesh the game moved itself: the rigid motion of its vertices, or nothing when they do not fix
// one or do not move rigidly.
TEST(FrameInterpolationMath, FitRigidMotionOfVertices)
{
  const Affine motion = MakeRotY(23, {4, -2, 7});
  const auto apply = [](const Affine& m, const std::vector<float>& points) {
    std::vector<float> out(points.size());
    for (size_t i = 0; i < points.size(); i += 3)
    {
      for (size_t r = 0; r < 3; ++r)
      {
        out[i + r] = m[r * 4] * points[i] + m[r * 4 + 1] * points[i + 1] +
                     m[r * 4 + 2] * points[i + 2] + m[r * 4 + 3];
      }
    }
    return out;
  };
  // A box corner fan, far from the origin like a view-space mesh.
  const std::vector<float> mesh = {100, 20, -300, 110, 20, -300, 100, 35, -300,
                                   100, 20, -312, 110, 35, -312, 104, 27, -305};
  const std::optional<Affine> fit = FitRigidMotion(mesh, apply(motion, mesh), 0.01f);
  ASSERT_TRUE(fit);
  ExpectNear(*fit, motion, 1e-3f);

  // A flat quad fixes the rotation too.
  const std::vector<float> quad = {0, 0, -50, 10, 0, -50, 10, 10, -50, 0, 10, -50};
  const std::optional<Affine> quad_fit = FitRigidMotion(quad, apply(motion, quad), 0.01f);
  ASSERT_TRUE(quad_fit);
  ExpectNear(*quad_fit, motion, 1e-3f);

  // Points on a line, too few points, or a deformed mesh: nothing.
  const std::vector<float> line = {0, 0, -50, 10, 0, -50, 20, 0, -50, 30, 0, -50};
  EXPECT_FALSE(FitRigidMotion(line, apply(motion, line), 0.01f));
  const std::vector<float> two(mesh.begin(), mesh.begin() + 6);
  EXPECT_FALSE(FitRigidMotion(two, apply(motion, two), 0.01f));
  std::vector<float> bent = apply(motion, mesh);
  bent[3 * 4 + 1] += 3.0f;
  EXPECT_FALSE(FitRigidMotion(mesh, bent, 0.01f));
}

// Auto Modellista's car shadows: quads laid on the road in world space, far from the origin, one
// piece a car, rewritten every frame.
TEST(FrameInterpolationMath, MeshPieceMotions)
{
  // A shadow 2 wide and 4.5 long at a place on the road, turned by a yaw.
  const auto shadow = [](float x, float z, float yaw_deg = 0.0f) {
    const float c = std::cos(yaw_deg * DEG), s = std::sin(yaw_deg * DEG);
    std::vector<float> quad;
    for (const auto& [dx, dz] : {std::pair{-1.0f, -2.25f}, std::pair{1.0f, -2.25f},
                                 std::pair{-1.0f, 2.25f}, std::pair{1.0f, 2.25f}})
    {
      quad.insert(quad.end(), {x + c * dx + s * dz, 15.0f, z - s * dx + c * dz});
    }
    return quad;
  };
  const auto spans = [](const std::vector<std::vector<float>>& pieces) {
    return std::vector<std::span<const float>>(pieces.begin(), pieces.end());
  };
  const auto find = [&](const std::vector<std::vector<float>>& now,
                        const std::vector<std::vector<float>>& before) {
    return FindMeshPieceMotions(spans(now), spans(before));
  };
  // The motion takes the piece's vertices onto the partner's.
  const auto expect_onto = [](const MeshPieceMotion& moved, const std::vector<float>& now,
                              const std::vector<float>& before) {
    for (size_t v = 0; v < now.size(); v += 3)
    {
      for (size_t r = 0; r < 3; ++r)
      {
        const float at = moved.motion[r * 4] * now[v] + moved.motion[r * 4 + 1] * now[v + 1] +
                         moved.motion[r * 4 + 2] * now[v + 2] + moved.motion[r * 4 + 3];
        EXPECT_NEAR(at, before[v + r], 2e-3f) << "vertex " << v / 3 << " axis " << r;
      }
    }
  };

  // Three cars: one drives on and turns, one is parked, one drives on.
  const std::vector<std::vector<float>> before = {shadow(2000, 500), shadow(2010, 500),
                                                  shadow(2000, 520)};
  const std::vector<std::vector<float>> now = {shadow(2000.4f, 501.5f, 3), shadow(2010, 500),
                                               shadow(2000, 521.2f)};
  MeshPieceMotions motions = find(now, before);
  EXPECT_EQ(motions.accounted, 3u);
  ASSERT_EQ(motions.moved.size(), 2u);
  EXPECT_EQ(motions.moved[0].piece, 0u);
  EXPECT_EQ(motions.moved[1].piece, 2u);
  expect_onto(motions.moved[0], now[0], before[0]);
  expect_onto(motions.moved[1], now[2], before[2]);
  EXPECT_NEAR(motions.moved[0].centre[0], 2000.4f, 1e-2f);
  EXPECT_NEAR(motions.moved[0].centre[2], 501.5f, 1e-2f);

  // Drawn in another order (a car came into view): each piece is the one that was nearest.
  motions = find({now[2], now[0], now[1]}, before);
  EXPECT_EQ(motions.accounted, 3u);
  ASSERT_EQ(motions.moved.size(), 2u);
  expect_onto(motions.moved[0], now[2], before[2]);
  expect_onto(motions.moved[1], now[0], before[0]);

  // A shadow drawn in two layers: both move the same.
  motions = find({now[0], now[0]}, {before[0], before[0]});
  EXPECT_EQ(motions.accounted, 2u);
  ASSERT_EQ(motions.moved.size(), 2u);
  expect_onto(motions.moved[1], now[0], before[0]);

  // Two cars nose to tail, the piece about as far from both of their places: either could have
  // been it.
  motions = find({shadow(2000, 501.4f)}, {shadow(2000, 500), shadow(2000, 503)});
  EXPECT_EQ(motions.accounted, 0u);
  EXPECT_TRUE(motions.moved.empty());

  // Further than its own size (another car's), a piece that changed shape, or one with other
  // vertices: not accounted for.
  EXPECT_EQ(find({shadow(2000, 506)}, {shadow(2000, 500)}).accounted, 0u);
  std::vector<float> stretched = shadow(2000, 501);
  stretched[6 + 2] += 1.0f;
  EXPECT_EQ(find({stretched}, {shadow(2000, 500)}).accounted, 0u);
  std::vector<float> triangle = shadow(2000, 501);
  triangle.resize(9);
  EXPECT_EQ(find({triangle}, {shadow(2000, 500)}).accounted, 0u);
  EXPECT_EQ(find({}, {shadow(2000, 500)}).accounted, 0u);
}

TEST(FrameInterpolationMath, CameraBlendMovesTheWholeScene)
{
  const float yaw0 = 10, yaw1 = 40;
  const std::array<float, 3> c0 = {0, 2, 0}, c1 = {6, 2, -10};
  const Affine view0 = View(yaw0, c0);
  const Affine view1 = View(yaw1, c1);
  CameraBlend blend;
  ASSERT_TRUE(blend.Prepare(MultiplyAffine(view1, *InvertAffine(view0))));
  ExpectNear(blend.Evaluate(1.0f), {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0});
  ExpectNear(blend.Evaluate(0.0f), MultiplyAffine(view0, *InvertAffine(view1)), 1e-3f);

  // Halfway: the camera at 25 degrees, halfway between its positions.
  const Affine view_half = View(25, {3, 2, -5});
  const Affine k = blend.Evaluate(0.5f);
  for (const Affine& w : Scenery(6))
    ExpectNear(MultiplyAffine(k, MultiplyAffine(view1, w)), MultiplyAffine(view_half, w), 1e-3f);
}

// Two look-alike shoes whose feet pass each other: the closest pairs cross, the submission order
// keeps each shoe with itself.
TEST(FrameInterpolationMatch, LookAlikesKeepTheirOrderWhenItIsCloser)
{
  const auto entry = [](float x) {
    MatchEntry e;
    e.stable = 7;
    e.transform = Make(0, 1, {x, 0, -70});
    return e;
  };
  const std::vector<MatchEntry> previous = {entry(1.0f), entry(-0.6f)};
  const std::vector<MatchEntry> current = {entry(-0.6f + 0.05f), entry(-2.0f)};
  const std::vector<s32> match = MatchFrames(previous, current, {});
  EXPECT_EQ(match[0], 0);
  EXPECT_EQ(match[1], 1);

  // Sorted again (particles by depth): the closest pairs are kept.
  const std::vector<MatchEntry> resorted = {entry(-0.6f), entry(1.0f)};
  const std::vector<s32> by_distance = MatchFrames(previous, resorted, {});
  EXPECT_EQ(by_distance[0], 1);
  EXPECT_EQ(by_distance[1], 0);
}

// Pieces of one object that move further than they are apart, drawn in another order this frame:
// nearest first crossed them, and so did the submission order. As a whole (the least total step
// plus spread of the steps), each keeps its own piece.
TEST(FrameInterpolationMatch, SmallGroupsAreAssignedAsAWhole)
{
  const auto entry = [](float x) {
    MatchEntry e;
    e.stable = 9;
    e.transform = Make(0, 1, {x, 0, -70});
    return e;
  };
  // Two pieces 2 units apart, moved 3 units.
  EXPECT_EQ(MatchFrames(std::vector{entry(0), entry(2)}, std::vector{entry(5), entry(3)}, {}),
            (std::vector<s32>{1, 0}));
  // Three pieces 1.5 units apart, moved 4 units.
  EXPECT_EQ(MatchFrames(std::vector{entry(0), entry(1.5f), entry(3)},
                        std::vector{entry(5.5f), entry(4), entry(7)}, {}),
            (std::vector<s32>{1, 0, 2}));
  // Not as many in both frames: nearest first, as before (one piece left over).
  EXPECT_EQ(MatchFrames(std::vector{entry(0), entry(2)}, std::vector{entry(2.5f)}, {}),
            (std::vector<s32>{1}));
}

// A piece whose texture changed has only its shape in common with its partner. Unnamed, the shape
// pairs close partners only (a mesh has look-alikes everywhere without its textures); named by its
// object (InterpolationScopes), whose key the shape holds, within the whole gate.
TEST(FrameInterpolationMatch, NamedDrawsPairByShapeWithinTheGate)
{
  const TranslationGate gate{30.0f, 0.25f};
  const auto entry = [](float x, u64 combined, bool named) {
    MatchEntry e;
    e.combined = combined;
    e.shape = 11;
    e.named = named;
    e.transform = Make(0, 1, {x, 0, -70});
    return e;
  };
  // 10 units: beyond a sixth of the gate (5), within it.
  EXPECT_EQ(MatchFrames(std::vector{entry(0, 1, false)}, std::vector{entry(10, 2, false)}, gate),
            (std::vector<s32>{-1}));
  EXPECT_EQ(MatchFrames(std::vector{entry(0, 1, true)}, std::vector{entry(10, 2, true)}, gate),
            (std::vector<s32>{0}));
  // Beyond the gate, named or not.
  EXPECT_EQ(MatchFrames(std::vector{entry(0, 1, true)}, std::vector{entry(60, 2, true)}, gate),
            (std::vector<s32>{-1}));
}

// A drop shadow projected by a texture matrix moves with its caster halfway; plain texture
// matrices keep the frame's (a flipbook through an atlas steps a cell a frame).
TEST(FrameInterpolationTextures, ProjectedShadowsMoveHalfway)
{
  using Rows = std::vector<std::array<float, 4>>;
  // Sonic Adventure 2's drop shadow (texture generation 1): a projection from above in world
  // units, s, t and q moving by 2.7 and 5.4 a frame. Texture generation 0: an atlas cell a frame.
  const Rows previous = {{0.25f, 0, 0, 0.25f},
                         {0, 0.25f, 0, 0},
                         {0, 0, 1, 0},
                         {-138.8889f, -0.5f, 0, -8994.69f},
                         {0, -0.5f, -138.8889f, -10661.36f},
                         {0, -1, 0, 10066.17f}};
  Rows current = {{0.25f, 0, 0, 0.50f},
                  {0, 0.25f, 0, 0},
                  {0, 0, 1, 0},
                  {-138.8889f, -0.5f, 0, -8997.37f},
                  {0, -0.5f, -138.8889f, -10664.03f},
                  {0, -1, 0, 10060.82f}};
  EXPECT_EQ(BlendTextureMatrices(previous, current, 0b10, 0, 0.5f), 1u);
  EXPECT_FLOAT_EQ(current[0][3], 0.50f);
  EXPECT_NEAR(current[3][3], -8996.03f, 0.01f);
  EXPECT_NEAR(current[5][3], 10063.495f, 0.01f);

  // Unchanged, or not finite: nothing blended.
  Rows same = previous;
  EXPECT_EQ(BlendTextureMatrices(previous, same, 0b11, 0, 0.5f), 0u);
  Rows nan = previous;
  nan[4][3] = 1.0f;
  nan[5][0] = std::nanf("");
  EXPECT_EQ(BlendTextureMatrices(previous, nan, 0b10, 0, 0.5f), 0u);
}

// Only projections of the position or normal are blended: Metroid Prime 3's texture animations are
// STQ matrices too, fed by a texture coordinate (its arm cannon's eight-cell flipbook: halfway
// between two cells, a replay showed half of each).
TEST(FrameInterpolationTextures, AnimatedTexturesAreNotProjections)
{
  // STQ, input ABC1 from the position: a drop shadow projected from above.
  EXPECT_TRUE(IsSpatialTextureProjection(0x006));
  // STQ from the normal (Metroid Prime 3's environment maps, traced 0x86) and from a binormal.
  EXPECT_TRUE(IsSpatialTextureProjection(0x086));
  EXPECT_TRUE(IsSpatialTextureProjection(0x186));
  // ST from the position: a planar mapping (Need for Speed Carbon's headlights, traced 0x004).
  EXPECT_TRUE(IsSpatialTextureProjection(0x004));
  EXPECT_TRUE(IsPlanarTextureMatrix(0x004));
  EXPECT_FALSE(IsPlanarTextureMatrix(0x006));
  // STQ from texture coordinate 0 (the flipbook, traced 0x282) and 7, ST from texture coordinate 0
  // (traced 0x280 beside the headlights).
  EXPECT_FALSE(IsSpatialTextureProjection(0x282));
  EXPECT_FALSE(IsSpatialTextureProjection(0x602));
  EXPECT_FALSE(IsSpatialTextureProjection(0x280));
  // An emboss generation, the colours.
  EXPECT_FALSE(IsSpatialTextureProjection(0x016));
  EXPECT_FALSE(IsSpatialTextureProjection(0x122));
}

// Need for Speed Carbon's headlights: the road is drawn with a planar mapping of its position (an
// ST matrix, two rows) onto the light's texture, which follows the car. Kept at the frame's, the
// pool of light stood still on the road between frames and jumped with the car at each one.
TEST(FrameInterpolationTextures, PlanarMappingsMoveHalfway)
{
  using Rows = std::vector<std::array<float, 4>>;
  // Traced rows (the second matrix's third row is the next one's first, not read).
  const Rows previous = {
      {0.010f, 0.019f, 0.000f, 1.2f},  {-0.019f, 0.010f, 0.001f, 2.66f}, {0, 0, 1, 0},
      {0.004f, 0.021f, 0.000f, 1.06f}, {-0.021f, 0.004f, 0.001f, 1.36f}, {5, 6, 7, 8}};
  Rows current = {{0.010f, 0.019f, 0.000f, 1.3f},  {-0.019f, 0.010f, 0.001f, 2.70f}, {0, 0, 1, 0},
                  {0.004f, 0.021f, 0.000f, 1.10f}, {-0.021f, 0.004f, 0.001f, 1.40f}, {1, 2, 3, 4}};
  EXPECT_EQ(BlendTextureMatrices(previous, current, 0b11, 0b11, 0.5f), 2u);
  EXPECT_NEAR(current[0][3], 1.25f, 1e-5f);
  EXPECT_NEAR(current[1][3], 2.68f, 1e-5f);
  EXPECT_NEAR(current[3][3], 1.08f, 1e-5f);
  // The rows an ST matrix does not have keep the frame's.
  EXPECT_EQ(current[5], (std::array<float, 4>{1, 2, 3, 4}));

  // Only the row that is not read changed: nothing to blend.
  Rows third = previous;
  third[5] = {1, 2, 3, 4};
  EXPECT_EQ(BlendTextureMatrices(previous, third, 0b10, 0b10, 0.5f), 0u);

  // A scrolling texture that wrapped (0.95 -> 0.05): the frame's matrix, not a sweep back across
  // the texture.
  Rows wrapped = previous;
  wrapped[3][3] = previous[3][3] - 0.9f;
  EXPECT_EQ(BlendTextureMatrices(previous, wrapped, 0b10, 0b10, 0.5f), 0u);
  EXPECT_FLOAT_EQ(wrapped[3][3], previous[3][3] - 0.9f);
}

// Skyward Sword's tree shadows: a projection fixed in the world, split each frame between the
// texture matrix (the draw's view) and the dual-texture post matrix (the inverse view and the
// projection onto the shadow texture). The view turned 4 degrees in the texture matrix between the
// frames: with the current post matrix the shadows turned about the view and flickered; blended
// with it, they stay where the world has them.
TEST(FrameInterpolationTextures, PostMatricesBlendWithTheirTextureMatrices)
{
  using Rows = std::vector<std::array<float, 4>>;
  const auto view = [](float c, float s, std::array<float, 3> t) {
    return Rows{{c, 0, s, t[0]}, {0, 1, 0, t[1]}, {-s, 0, c, t[2]}};
  };
  // The world (x, z) onto the shadow texture, 36000 units across.
  const float a = 2.8e-5f;
  const Rows world = {{a, 0, 0, 0.5f}, {0, 0, a, 0.5f}, {0, 0, 0, 1}};
  // The post matrix the game pairs with a texture matrix: world * inverse(view).
  const auto post_of = [&](const Rows& m) {
    Rows p(64, Row{});
    for (size_t r = 0; r < 3; ++r)
    {
      float w = world[r][3];
      for (size_t c = 0; c < 3; ++c)
      {
        // Row r of world's 3x3 times the transposed rotation.
        p[r][c] = world[r][0] * m[c][0] + world[r][1] * m[c][1] + world[r][2] * m[c][2];
        w -= p[r][c] * m[c][3];
      }
      p[r][3] = w;
    }
    return p;
  };
  const Rows previous = view(0.74230f, 0.67006f, {-4888.999f, -901.082f, -441.318f});
  const Rows current = view(0.68762f, 0.72607f, {-4897.875f, -901.198f, -59.299f});
  const Rows previous_post = post_of(previous);
  const Rows current_post = post_of(current);
  // Where a world point lands on the shadow texture through the matrices, and its distance from
  // where the world has it.
  const auto error = [&](const Rows& m, const Rows& p) {
    double worst = 0.0;
    for (const auto& point : {std::array<float, 3>{0, 0, 0}, std::array<float, 3>{5000, 900, 0},
                              std::array<float, 3>{4500, 900, 1000}})
    {
      std::array<double, 3> v{};
      for (size_t r = 0; r < 3; ++r)
        v[r] = m[r][0] * point[0] + m[r][1] * point[1] + m[r][2] * point[2] + m[r][3];
      for (size_t r = 0; r < 2; ++r)
      {
        const double s = p[r][0] * v[0] + p[r][1] * v[1] + p[r][2] * v[2] + p[r][3];
        const double expected = world[r][0] * point[0] + world[r][2] * point[2] + world[r][3];
        worst = std::max(worst, std::abs(s - expected));
      }
    }
    return worst;
  };

  // Generation 0 reads post rows 0-2; both changed: they blend with the texture matrix.
  const std::array<u32, 1> info = {0};
  u32 blend = 0b1;
  EXPECT_EQ(PostMatrixRowsToBlend(info, info, previous_post, current_post, 0b1, &blend), 0b111u);
  EXPECT_EQ(blend, 0b1u);
  for (const float weight : {0.0f, 0.5f})
  {
    Rows m = current;
    Rows p = current_post;
    BlendTextureMatrices(previous, m, blend, 0, weight);
    for (size_t r = 0; r < 3; ++r)
      p[r] = LerpRow(previous_post[r], p[r], weight);
    // An eighth of a texel of a 512 texture at most; the texture matrix alone: 4 texels at weight
    // 0, 2 halfway.
    EXPECT_LT(error(m, p), 2.5e-4) << weight;
    Rows alone = current;
    BlendTextureMatrices(previous, alone, blend, 0, weight);
    EXPECT_GT(error(alone, current_post), 1.0 / 512) << weight;
  }

  // The post matrix unchanged: the texture matrix blends alone.
  blend = 0b1;
  EXPECT_EQ(PostMatrixRowsToBlend(info, info, current_post, current_post, 0b1, &blend), 0u);
  EXPECT_EQ(blend, 0b1u);
  // Another post matrix, or normalized first, in the previous frame: the frame's matrices.
  const std::array<u32, 1> other = {0x100};
  blend = 0b1;
  EXPECT_EQ(PostMatrixRowsToBlend(other, info, previous_post, current_post, 0b1, &blend), 0u);
  EXPECT_EQ(blend, 0u);
  // The rows also read by generation 1, a texture animation (not movable): the frame's matrices.
  const std::array<u32, 2> shared = {0, 1};
  blend = 0b1;
  EXPECT_EQ(PostMatrixRowsToBlend(shared, shared, previous_post, current_post, 0b1, &blend), 0u);
  EXPECT_EQ(blend, 0u);
  // ... unless it may move too.
  blend = 0b1;
  EXPECT_EQ(PostMatrixRowsToBlend(shared, shared, previous_post, current_post, 0b11, &blend),
            0b111u);
  EXPECT_EQ(blend, 0b1u);
}

TEST(FrameInterpolationCamera, CutsAreJumpsNotTravel)
{
  const Affine travel = Make(0, 1, {0, -5.5f, 13.0f});
  // Steady travel and a gentle change of it (Wind Waker running: 14 units a frame).
  EXPECT_FALSE(IsCameraCut(travel, &travel, 500.0f));
  EXPECT_FALSE(IsCameraCut(Make(2.0f, 1, {-5.0f, -7.6f, 14.2f}), &travel, 500.0f));
  // Sonic Adventure 2's intro: 1.5 units a frame, then 488 to the tower.
  const Affine slow = Make(0, 1, {-1.1f, 0.4f, -0.95f});
  EXPECT_TRUE(IsCameraCut(Make(0, 1, {-13.8f, -24.9f, 488.2f}), &slow, 2500.0f));
  // A turn of 21 degrees in one frame.
  EXPECT_TRUE(IsCameraCut(Make(21.0f, 1, {0, 0, 0}), &slow, 2500.0f));
  // Unknown travel: a step under a tenth of the scene's distance is travel (F-Zero after a frame
  // without a camera estimate), a larger one a cut.
  EXPECT_FALSE(IsCameraCut(Make(0, 1, {0, 0, 4.6f}), nullptr, 100.0f));
  EXPECT_TRUE(IsCameraCut(Make(0, 1, {0, 0, 40.0f}), nullptr, 100.0f));
  EXPECT_TRUE(IsCameraCut(Make(0, 1, {std::nanf(""), 0, 0}), &slow, 100.0f));
}

// Rogue Leader's camera flies 4.9 units a frame from a mission's first frame, the X-wing 40 units
// in front of it: a cut against a still camera, then travel.
TEST(FrameInterpolationCamera, AFastCameraFromTheStartIsTravel)
{
  CameraTravel travel;
  EXPECT_TRUE(AdvanceCameraTravel(travel, Make(0, 1, {0, -0.16f, 4.92f}), 10, 39.7f));
  EXPECT_FALSE(AdvanceCameraTravel(travel, Make(0, 1, {0, -0.16f, 4.9f}), 11, 39.7f));
  EXPECT_FALSE(AdvanceCameraTravel(travel, Make(0, 1, {0, -0.16f, 4.87f}), 12, 39.7f));
  ASSERT_NE(ContinuedTravel(travel, 13), nullptr);
  ExpectNear(*ContinuedTravel(travel, 13), Make(0, 1, {0, -0.16f, 4.87f}), 1e-6f);
  // Not the frame after: unknown.
  EXPECT_EQ(ContinuedTravel(travel, 14), nullptr);

  // A load: a jump from an unknown travel, then a camera that walks.
  CameraTravel load;
  EXPECT_TRUE(AdvanceCameraTravel(load, Make(0, 1, {300, 0, -50}), 20, 100.0f));
  EXPECT_FALSE(AdvanceCameraTravel(load, Make(0, 1, {0, 0, 1.0f}), 21, 100.0f));
  // A cut during the travel: the frame after compares with the travel before it.
  EXPECT_TRUE(AdvanceCameraTravel(load, Make(0, 1, {0, 0, 400.0f}), 22, 100.0f));
  EXPECT_EQ(ContinuedTravel(load, 23), nullptr);
  EXPECT_FALSE(AdvanceCameraTravel(load, Make(0, 1, {0, 0, 1.1f}), 23, 100.0f));

  // A cut that takes two frames from an unknown travel, each a jump elsewhere: two cuts.
  CameraTravel twice;
  EXPECT_TRUE(AdvanceCameraTravel(twice, Make(0, 1, {300, 0, -50}), 40, 100.0f));
  EXPECT_TRUE(AdvanceCameraTravel(twice, Make(0, 1, {-120, 80, 200}), 41, 100.0f));
  EXPECT_FALSE(AdvanceCameraTravel(twice, Make(0, 1, {0, 0, 1.0f}), 42, 100.0f));
}

// Rogue Leader's valley: the camera flies 3.4 units a frame without turning, the X-wing 35 units in
// front of it, the sky's draws at the camera, the terrain's pieces 1600 to 3000 units away. The far
// pieces agree with a still camera too (a thousandth of their distance): with the X-wing and the
// sky they make the largest group, still, and the terrain's own pieces are too few for a group.
// The camera's travel finds them.
TEST(FrameInterpolationCamera, TheTravelKeepsTheWorldItFliesThrough)
{
  const Affine camera = Make(0, 1, {0, -0.1f, 3.4f});
  const Affine ship_motion = Make(0, 1, {0, 0.01f, -0.03f});
  std::vector<std::pair<Affine, Affine>> pairs;
  std::vector<float> distances;
  const auto add = [&](const Affine& from, const Affine& motion) {
    const Affine to = MultiplyAffine(motion, from);
    pairs.emplace_back(from, to);
    distances.push_back(std::sqrt(to[3] * to[3] + to[7] * to[7] + to[11] * to[11]));
  };
  for (int i = 0; i < 18; ++i)
    add(Make(static_cast<float>(i) * 9.0f, 1, {i * 2.0f - 18, -4, -30.0f - i * 0.5f}), ship_motion);
  for (int i = 0; i < 5; ++i)
    add(Make(static_cast<float>(i) * 30.0f, 50, {0, 0, 0}), IDENTITY_AFFINE);
  for (int i = 0; i < 4; ++i)
    add(Make(0, 40, {-163.0f + i, -1117, -3040.0f - i * 5}), camera);
  for (int i = 0; i < 6; ++i)
  {
    add(Make(0, 40,
             {i < 3 ? -150.0f : 55.0f, i < 3 ? -528.0f : -342.0f,
              i < 3 ? -1620.0f - i : 2452.0f + i}),
        camera);
  }

  CameraEstimateReport report;
  const std::optional<CameraMotion> still = EstimateCameraMotion(pairs, 0.5f, &report, distances);
  ASSERT_TRUE(still);
  ExpectNear(still->motion, IDENTITY_AFFINE, 0.05f);

  // Last frame's motion, a little faster.
  const Affine travel = Make(0, 1, {0, -0.1f, 3.43f});
  const std::optional<CameraMotion> world =
      EstimateCameraMotion(pairs, 0.5f, &report, distances, &travel);
  ASSERT_TRUE(world);
  EXPECT_TRUE(report.far_world);
  EXPECT_EQ(world->inliers, 10u);
  ExpectNear(world->motion, camera, 1e-4f);

  // A travel the X-wing's group shares is no far group: the same choice as without it.
  const std::optional<CameraMotion> near =
      EstimateCameraMotion(pairs, 0.5f, &report, distances, &ship_motion);
  ASSERT_TRUE(near);
  EXPECT_FALSE(report.far_world);
  ExpectNear(near->motion, still->motion, 1e-6f);
}

// Skies of Arcadia's battle camera, from the game (its patch: "jumps"): a swoop that starts at a
// 49 degree turn and halves it every frame, a sweep that starts from still, and a cut.
TEST(FrameInterpolationMath, CameraJumps)
{
  // A turn about the vertical axis and a step (game units), the scene that far.
  EXPECT_FALSE(IsCameraJump(MakeRotY(48.8f, {-12.9f, -5.5f, -15.9f}), 30.8f));
  EXPECT_FALSE(IsCameraJump(MakeRotY(25.0f, {-7.6f, 0.1f, -19.8f}), 49.7f));
  EXPECT_FALSE(IsCameraJump(MakeRotY(7.7f, {-14.2f, 9.6f, 4.7f}), 148.9f));
  EXPECT_FALSE(IsCameraJump(IDENTITY_AFFINE, 50.0f));
  // A cut: a turn of 125 degrees, or a step much longer than the scene's distance.
  EXPECT_TRUE(IsCameraJump(MakeRotY(125.0f, {-110.6f, 150.2f, -150.2f}), 155.8f));
  EXPECT_TRUE(IsCameraJump(MakeRotY(10.0f, {122.0f, 106.0f, 150.0f}), 24.1f));
  // The scene's distance unknown: the turn alone.
  EXPECT_FALSE(IsCameraJump(MakeRotY(10.0f, {500.0f, 0.0f, 0.0f}), 0.0f));
  EXPECT_TRUE(IsCameraJump(MakeRotY(70.0f, {}), 0.0f));
  // The travel rule takes the swoop's start and the sweep's for cuts.
  EXPECT_TRUE(IsCameraCut(MakeRotY(48.8f, {-12.9f, -5.5f, -15.9f}), nullptr, 30.8f));
  EXPECT_TRUE(IsCameraCut(MakeRotY(7.7f, {-14.2f, 9.6f, 4.7f}), nullptr, 148.9f));
}

TEST(FrameInterpolationCamera, ProxiesKeepTheirDirection)
{
  const auto apply = [](const Affine& m, std::array<float, 3> p) {
    std::array<float, 3> q;
    for (int r = 0; r < 3; ++r)
      q[r] = m[r * 4] * p[0] + m[r * 4 + 1] * p[1] + m[r * 4 + 2] * p[2] + m[r * 4 + 3];
    return q;
  };
  // A glow 23 units from the camera standing for an engine 560 away.
  const Affine current = Make(0, 1, {23.2f, -103.0f, -560.0f});
  const float scale = 23.0f / 560.0f;
  const std::array<float, 3> engine = {0, 0, 0};
  const std::array<float, 3> glow_vertex = {-23.2f * (1 - scale), 103.0f * (1 - scale),
                                            560.0f * (1 - scale)};
  // The engine 2 units to the right at the weight: the glow's direction follows the engine's.
  const Affine moved = Make(0, 1, {25.2f, -103.0f, -560.0f});
  const std::optional<Affine> proxy = ProxyTransform(moved, current, nullptr, scale);
  ASSERT_TRUE(proxy.has_value());
  const std::array<float, 3> e = apply(moved, engine);
  const std::array<float, 3> g = apply(*proxy, glow_vertex);
  EXPECT_NEAR(g[0] / g[2], e[0] / e[2], 1e-5f);
  EXPECT_NEAR(g[1] / g[2], e[1] / e[2], 1e-5f);
  // As far from the camera as the engine, scaled.
  EXPECT_NEAR(std::sqrt(g[0] * g[0] + g[1] * g[1] + g[2] * g[2]),
              scale * std::sqrt(e[0] * e[0] + e[1] * e[1] + e[2] * e[2]), 1e-3f);
  // Unmoved, no camera motion: the frame's matrix.
  const std::optional<Affine> same = ProxyTransform(current, current, nullptr, scale);
  ASSERT_TRUE(same.has_value());
  for (size_t i = 0; i < 12; ++i)
    EXPECT_NEAR((*same)[i], current[i], 1e-4f);
}

// A field of grass clumps alike, too many to compare pair by pair (Wind Waker): drawn in another
// order as clumps leave and enter the view, each still pairs with itself.
TEST(FrameInterpolationMatch, LargeLookAlikeGroupsPairByPlace)
{
  const auto clump = [](int x, int z) {
    MatchEntry e;
    e.combined = 9;
    e.transform = Make(0, 1, {x * 12.0f, -100.0f, -200.0f - z * 12.0f});
    return e;
  };
  std::vector<MatchEntry> previous;
  for (int z = 0; z < 20; ++z)
  {
    for (int x = 0; x < 15; ++x)
      previous.push_back(clump(x, z));
  }
  // The nearest row left the view, a new row came in, and the game sorts them back to front.
  std::vector<MatchEntry> current;
  std::vector<s32> expected;
  for (int z = 20; z >= 1; --z)
  {
    for (int x = 0; x < 15; ++x)
    {
      current.push_back(clump(x, z));
      expected.push_back(z < 20 ? z * 15 + x : -1);
    }
  }
  ASSERT_GT(previous.size() * current.size(), 16384u);
  EXPECT_EQ(MatchFrames(previous, current, {}), expected);
}

// Hundreds of draws at one place (one-matrix meshes past the copy budget, all at their identity
// matrix's origin, Wind Waker): the alike ones pair in order, and two objects at the origin that
// are unlike them find each other wherever they are drawn.
TEST(FrameInterpolationMatch, CrowdedCellsPairInOrder)
{
  const auto alike = [] {
    MatchEntry e;
    e.combined = 9;
    e.transform = Make(0, 1, {0, 0, 0});
    return e;
  };
  const auto unlike = [](float rot) {
    MatchEntry e;
    e.combined = 9;
    e.transform = Make(rot, 1, {0, 0, 0});
    return e;
  };
  constexpr int COUNT = 300;
  std::vector<MatchEntry> previous, current;
  std::vector<s32> expected;
  previous.push_back(unlike(30.0f));
  for (int i = 0; i < COUNT; ++i)
    previous.push_back(alike());
  previous.push_back(unlike(60.0f));
  for (int i = 0; i < COUNT; ++i)
  {
    current.push_back(alike());
    expected.push_back(i + 1);
  }
  current.push_back(unlike(60.0f));
  expected.push_back(COUNT + 1);
  current.push_back(unlike(30.0f));
  expected.push_back(0);
  ASSERT_GT(previous.size() * current.size(), 16384u);
  EXPECT_EQ(MatchFrames(previous, current, {}), expected);
}

TEST(FrameInterpolationMatch, SameDrawsPairByIdentity)
{
  const std::vector<MatchEntry> previous = {Entry(1, 10, 100, Make(0, 1, {0, 0, -5})),
                                            Entry(2, 20, 200, Make(0, 1, {3, 0, -5}))};
  const std::vector<MatchEntry> current = {Entry(2, 20, 200, Make(0, 1, {3, 1, -5})),
                                           Entry(1, 10, 100, Make(0, 1, {0, 1, -5})),
                                           Entry(3, 30, 300, Make(0, 1, {0, 0, 0}))};
  EXPECT_EQ(MatchFrames(previous, current, {}), (std::vector<s32>{1, 0, -1}));
}

TEST(FrameInterpolationMatch, RepeatedDrawsPairByTransformNotOrder)
{
  // Item boxes drawn in another order: the closest box pairs.
  const std::vector<MatchEntry> previous = {Entry(5, 50, 500, Make(0, 1, {0, 0, -100})),
                                            Entry(5, 50, 500, Make(0, 1, {300, 0, -100})),
                                            Entry(5, 50, 500, Make(0, 1, {600, 0, -100}))};
  const std::vector<MatchEntry> current = {Entry(5, 50, 500, Make(0, 1, {602, 0, -100})),
                                           Entry(5, 50, 500, Make(0, 1, {1, 0, -100})),
                                           Entry(5, 50, 500, Make(0, 1, {305, 0, -100}))};
  EXPECT_EQ(MatchFrames(previous, current, {}), (std::vector<s32>{2, 0, 1}));
}

TEST(FrameInterpolationMatch, PredictionPairsFastRepeatedDraws)
{
  // Two look-alike objects 10 units apart moving 8 units per frame: without the previous
  // frame's prediction, each would pair with the other's old place.
  std::vector<MatchEntry> previous = {Entry(7, 70, 700, Make(0, 1, {0, 0, -50})),
                                      Entry(7, 70, 700, Make(0, 1, {10, 0, -50}))};
  for (MatchEntry& e : previous)
  {
    e.has_prediction = true;
    e.predicted = e.transform;
    e.predicted[3] += 8.0f;
  }
  const std::vector<MatchEntry> current = {Entry(7, 70, 700, Make(0, 1, {18, 0, -50})),
                                           Entry(7, 70, 700, Make(0, 1, {8, 0, -50}))};
  EXPECT_EQ(MatchFrames(previous, current, {}), (std::vector<s32>{1, 0}));
}

TEST(FrameInterpolationMatch, TextureChangeKeepsTheMesh)
{
  // An animated texture changes the combined identity; the mesh (geometry) still pairs.
  const std::vector<MatchEntry> previous = {Entry(1, 10, 100, Make(0, 1, {0, 0, -5}))};
  const std::vector<MatchEntry> current = {Entry(2, 10, 200, Make(0, 1, {0, 0.5f, -5}))};
  EXPECT_EQ(MatchFrames(previous, current, {}), (std::vector<s32>{0}));
}

TEST(FrameInterpolationMatch, DeformedMeshPairsByMaterial)
{
  // CPU-deformed vertices change the geometry; the material (stable) pairs.
  const std::vector<MatchEntry> previous = {Entry(1, 10, 100, Make(0, 1, {0, 0, -5}))};
  const std::vector<MatchEntry> current = {Entry(2, 11, 100, Make(0, 1, {0, 0, -5}))};
  EXPECT_EQ(MatchFrames(previous, current, {}), (std::vector<s32>{0}));
}

// Strips whose length changes every frame (Sonic Heroes' jet flames: 28 or 29 indices) have a new
// mesh and material identity each time; their family (pipeline state and textures) pairs them, by
// their transforms.
TEST(FrameInterpolationMatch, ResizedStripsPairByFamily)
{
  const auto entry = [](u64 id, float x) {
    MatchEntry e = Entry(id, id + 10, id + 20, Make(0, 1, {x, 40, -200}));
    e.family = 5;
    return e;
  };
  const std::vector<MatchEntry> previous = {entry(1, 0.0f), entry(2, 60.0f), entry(1, 120.0f)};
  const std::vector<MatchEntry> current = {entry(2, 2.0f), entry(1, 118.0f), entry(2, 62.0f)};
  EXPECT_EQ(MatchFrames(previous, current, {}), (std::vector<s32>{0, 2, 1}));

  // One going and another coming far away (past the gate): not one draw.
  const std::vector<MatchEntry> gone = {entry(1, 0.0f)};
  const std::vector<MatchEntry> came = {entry(2, 3000.0f)};
  EXPECT_EQ(MatchFrames(gone, came, {}), (std::vector<s32>{-1}));

  // A palette draw does not pair by family.
  MatchEntry palette = entry(2, 1.0f);
  palette.indexed = true;
  palette.rows_mask = 1;
  EXPECT_EQ(MatchFrames(gone, std::vector<MatchEntry>{palette}, {}), (std::vector<s32>{-1}));
}

// Two enemies' bolts whose lengths swap between the frames (Sonic Heroes' Power Plant: 31 and 37
// indices): each identity has one bolt in each frame, of different enemies 180 units apart. Past
// the gate they are not paired; the family pairs each bolt with its own enemy's.
TEST(FrameInterpolationMatch, LoneLookAlikesPastTheGateWaitForTheirOwn)
{
  const TranslationGate gate{150.0f, 0.25f};
  const auto bolt = [](u64 id, const std::array<float, 3>& t) {
    MatchEntry e = Entry(id, id + 10, id + 20, Make(0, 1, t));
    e.family = 9;
    return e;
  };
  const std::vector<MatchEntry> previous = {bolt(31, {13, 96, -389}), bolt(37, {36, 64, -214})};
  const std::vector<MatchEntry> current = {bolt(37, {13, 97, -388}), bolt(31, {36, 63, -215})};
  EXPECT_EQ(MatchFrames(previous, current, gate), (std::vector<s32>{0, 1}));
}

// Two enemies 113 units apart, within the gate, whose bolts swap lengths: each identity has one
// bolt in each frame, of different enemies. Close partners pair first, by family.
TEST(FrameInterpolationMatch, CloseResizedPartnersBeforeFarLookAlikes)
{
  const TranslationGate gate{150.0f, 0.25f};
  const auto bolt = [](u64 id, const std::array<float, 3>& t) {
    MatchEntry e = Entry(id, id + 10, id + 20, Make(0, 1, t));
    e.family = 9;
    return e;
  };
  const std::vector<MatchEntry> previous = {bolt(31, {36, 19, -223}), bolt(37, {-40, 3, -140})};
  const std::vector<MatchEntry> current = {bolt(37, {36, 20, -223}), bolt(31, {-40, 4, -140})};
  EXPECT_EQ(MatchFrames(previous, current, gate), (std::vector<s32>{0, 1}));
}

// Sonic Adventure 2's Chaos: bodies the game transforms itself, with animated textures. Every
// identity with a texture changes each frame, and the left body's last frame shares the right
// body's texture now: 110 units apart, within the gate. Their shape (no texture) pairs each body
// with its own first, as close partners. The gate: 3 m at 40 units per meter.
TEST(FrameInterpolationMatch, AnimatedTexturesPairByShape)
{
  const TranslationGate gate{120.0f, 0.0f};
  const auto body = [](u64 texture, float x) {
    MatchEntry e = Entry(texture, texture + 10, texture + 20, Make(0, 1, {x, 15, -78}));
    e.family = texture + 30;
    e.shape = 7;
    return e;
  };
  const std::vector<MatchEntry> previous = {body(1, -51.0f), body(2, 54.0f)};
  const std::vector<MatchEntry> current = {body(3, -50.0f), body(1, 55.0f)};
  EXPECT_EQ(MatchFrames(previous, current, gate), (std::vector<s32>{0, 1}));

  // Without a shape, the texture's identity pairs the right body with the left one.
  std::vector<MatchEntry> no_shape_previous = previous, no_shape_current = current;
  for (MatchEntry& e : no_shape_previous)
    e.shape = 0;
  for (MatchEntry& e : no_shape_current)
    e.shape = 0;
  EXPECT_EQ(MatchFrames(no_shape_previous, no_shape_current, gate), (std::vector<s32>{-1, 0}));
}

TEST(FrameInterpolationMatch, AFlashingMaterialPairsByItsMesh)
{
  // Kirby Air Ride: a rider's draws all change pipeline state for a few frames (every identity
  // but the mesh), a one-matrix body and a skinned body alike.
  const auto draw = [](u64 state, u64 mesh, float x) {
    MatchEntry e = Entry(state, state + 10, state + 20, Make(0, 1, {x, -3, -7}));
    e.family = state + 30;
    e.shape = state + 40;
    e.mesh = mesh;
    return e;
  };
  std::vector<MatchEntry> previous = {draw(1, 500, -0.3f), draw(2, 600, -16.0f)};
  std::vector<MatchEntry> current = {draw(3, 500, -0.2f), draw(4, 600, -15.8f)};
  previous[1].indexed = current[1].indexed = true;
  previous[1].rows_mask = current[1].rows_mask = 0x49;
  const std::array<Row, 64> rows{};
  previous[1].rows = current[1].rows = rows.data();
  EXPECT_EQ(MatchFrames(previous, current, {}), (std::vector<s32>{0, 1}));

  // Another mesh in the new state is not the draw.
  current[0].mesh = 501;
  EXPECT_EQ(MatchFrames(previous, current, {}), (std::vector<s32>{-1, 1}));
}

// Need for Speed Carbon's car: the camera follows it, so its draws keep their view-space matrix.
// Between two frames the game changes the car's TEV stages (every identity built on the pipeline
// changes), and it moves its vertex arrays every frame (the mesh changes too): only the form, the
// state without the pixel shader, holds. Without a partner the car was drawn as if it stood in the
// world: a camera's step ahead in the in-between pictures.
TEST(FrameInterpolationMatch, AMaterialChangeKeepsTheForm)
{
  const TranslationGate gate{9.0f, 0.25f};
  const Affine car = Make(0, 0.35f, {0.006f, -1.693f, -4.794f});
  const auto draw = [&car](u64 material, u64 arrays, u64 form, float dx) {
    MatchEntry e = Entry(material * 10 + arrays, material * 10 + arrays + 1000, material, car);
    e.transform[3] += dx;
    e.family = material + 30;
    e.mesh = arrays * 100 + form;
    e.form = form;
    return e;
  };
  // Three parts of the body with their own textures (three forms), in place and a little aside.
  for (const float dx : {0.0f, 0.3f})
  {
    const std::vector<MatchEntry> previous = {draw(1, 1, 7, 0), draw(2, 1, 8, 0), draw(3, 1, 9, 0)};
    const std::vector<MatchEntry> current = {draw(4, 2, 7, dx), draw(5, 2, 8, dx),
                                             draw(6, 2, 9, dx)};
    EXPECT_EQ(MatchFrames(previous, current, gate), (std::vector<s32>{0, 1, 2})) << dx;

    // Another form (other textures or another size) is not the part.
    std::vector<MatchEntry> other = current;
    other[1].form = 10;
    EXPECT_EQ(MatchFrames(previous, other, gate), (std::vector<s32>{0, -1, 2})) << dx;
  }
}

// Chibi-Robo's drawers: the front and its knob share a material (one family), the knob's matrix a
// quarter of the front's scale, 3 units apart. The camera pans by a little more than that: the
// knob's previous place is the front's closest candidate. Another mesh of another scale is not
// the draw: each pairs with its own (each was drawn between the other's matrix and its own).
TEST(FrameInterpolationMatch, AnotherScaleIsNotTheDraw)
{
  const TranslationGate gate{18.0f, 0.0f};
  const auto front = [](float x) {
    MatchEntry e = Entry(1, 11, 21, Make(78, 1.0f, {x, 10.5f, -100}));
    e.family = 5;
    return e;
  };
  const auto knob = [](float x) {
    MatchEntry e = Entry(2, 12, 22, Make(-100, 0.27f, {x, 10.9f, -98}));
    e.family = 5;
    return e;
  };
  const std::vector<MatchEntry> previous = {front(0.0f), knob(3.0f)};
  const std::vector<MatchEntry> current = {front(3.2f), knob(6.2f)};
  EXPECT_EQ(MatchFrames(previous, current, gate), (std::vector<s32>{0, 1}));

  // The knob at the front's scale: the closest by family pairs first (a strip whose length
  // changes), which crossed them.
  std::vector<MatchEntry> one_scale_previous = previous, one_scale_current = current;
  one_scale_previous[1].transform = Make(78, 1.0f, {3.0f, 10.9f, -98});
  one_scale_current[1].transform = Make(78, 1.0f, {6.2f, 10.9f, -98});
  EXPECT_EQ(MatchFrames(one_scale_previous, one_scale_current, gate), (std::vector<s32>{1, 0}));
}

// Paper Mario's crowd of X-Nauts: still one-matrix sprites of one shape, each stepping through
// four poses (another texture and quad width, so every identity but the shape changes) a frame
// apart, so that the neighbour 4 units away held the pose a sprite takes next. Each is its own
// successor, in place; by its full identity it paired with that neighbour and slid.
TEST(FrameInterpolationMatch, AStillSpriteThatChangedItsPoseStaysItself)
{
  const TranslationGate gate{150.0f, 0.25f};
  const auto sprite = [](int place, int pose) {
    MatchEntry e = Entry(100 + pose, 200 + pose, 300 + pose,
                         Make(0, 1.0f, {place * 4.0f - 14.0f, -30.0f, -760.0f}));
    e.family = 400 + pose;
    e.mesh = 500 + pose;
    e.place_shape = 9;
    e.has_prediction = true;
    e.predicted = e.transform;
    return e;
  };
  std::vector<MatchEntry> previous, current;
  for (int i = 0; i < 8; ++i)
  {
    previous.push_back(sprite(i, i % 4));
    current.push_back(sprite(i, (i + 1) % 4));
  }
  EXPECT_EQ(MatchFrames(previous, current, gate), (std::vector<s32>{0, 1, 2, 3, 4, 5, 6, 7}));

  // An object drawn twice at one place (a base and an overlay of one shape) keeps each draw's own
  // partner, whatever the order of the draws.
  MatchEntry base = Entry(1, 11, 21, Make(0, 1.0f, {0, 0, -50}));
  base.place_shape = 9;
  MatchEntry overlay = Entry(2, 12, 22, Make(0, 1.0f, {0, 0, -50}));
  overlay.place_shape = 9;
  EXPECT_EQ(MatchFrames(std::vector<MatchEntry>{base, overlay},
                        std::vector<MatchEntry>{overlay, base}, gate),
            (std::vector<s32>{1, 0}));
}

// Sonic Adventure 2's Meteor Herd draws the wall around its arena as one mesh four times, a quarter
// turn apart about one origin, each quarter shaded by the lights near it. By its translation, each
// quarter is in place with all four: when two quarters swapped their lighting, each paired with the
// other by its new looks and swung a quarter turn in the pictures between the frames.
TEST(FrameInterpolationMatch, LookAlikesTurnedAboutOneOriginKeepTheirOwnTurn)
{
  const TranslationGate gate{150.0f, 0.25f};
  const auto quarter = [](int turn, int light, u64 combined) {
    MatchEntry e = Entry(combined, 20 + light, 30 + light, MakeRotY(turn * 90.0f, {693, 67, 11}));
    e.mesh = 7;
    e.has_prediction = true;
    e.predicted = e.transform;
    return e;
  };
  std::vector<MatchEntry> previous, current;
  for (int i = 0; i < 4; ++i)
    previous.push_back(quarter(i, i, 10 + i));
  // Quarters 0 and 1 swapped their lights; their full identities are new.
  current.push_back(quarter(0, 1, 40));
  current.push_back(quarter(1, 0, 41));
  current.push_back(quarter(2, 2, 12));
  current.push_back(quarter(3, 3, 13));
  EXPECT_EQ(MatchFrames(previous, current, gate), (std::vector<s32>{0, 1, 2, 3}));
}

TEST(FrameInterpolationMatch, DifferentDrawsDoNotPair)
{
  const std::vector<MatchEntry> previous = {Entry(1, 10, 100, Make(0, 1, {0, 0, -5}))};
  const std::vector<MatchEntry> current = {Entry(2, 20, 200, Make(0, 1, {0, 0, -5}))};
  EXPECT_EQ(MatchFrames(previous, current, {}), (std::vector<s32>{-1}));

  // A palette draw never pairs with a one-matrix draw.
  MatchEntry indexed = Entry(1, 10, 100, Make(0, 1, {0, 0, -5}));
  indexed.indexed = true;
  EXPECT_EQ(MatchFrames(previous, std::vector<MatchEntry>{indexed}, {}), (std::vector<s32>{-1}));
}

TEST(FrameInterpolationMatch, PalettesPairByTheirRows)
{
  std::array<Row, 64> rows_a{}, rows_b{}, rows_c{};
  for (std::array<Row, 64>* rows : {&rows_a, &rows_b, &rows_c})
  {
    for (u32 i = 0; i < 64; i += 3)
    {
      (*rows)[i] = {1, 0, 0, 0};
      if (i + 1 < 64)
        (*rows)[i + 1] = {0, 1, 0, 0};
      if (i + 2 < 64)
        (*rows)[i + 2] = {0, 0, 1, 0};
    }
  }
  rows_a[0][3] = 0;
  rows_b[0][3] = 100;
  rows_c[0][3] = 2;
  const auto make = [](const std::array<Row, 64>& rows, u64 mask) {
    MatchEntry e;
    e.combined = 9;
    e.stable = 90;
    e.indexed = true;
    e.rows = rows.data();
    e.rows_mask = mask;
    return e;
  };
  // Two racers with the same model: each pairs with its own previous pose.
  const std::vector<MatchEntry> previous = {make(rows_a, 0b1001), make(rows_b, 0b1001)};
  const std::vector<MatchEntry> current = {make(rows_b, 0b1001), make(rows_c, 0b1001)};
  EXPECT_EQ(MatchFrames(previous, current, {}), (std::vector<s32>{1, 0}));
  // Different matrix slots do not pair.
  const std::vector<MatchEntry> other_slots = {make(rows_a, 0b0011)};
  EXPECT_EQ(MatchFrames(std::vector<MatchEntry>{make(rows_a, 0b1001)}, other_slots, {}),
            (std::vector<s32>{-1}));
}

namespace
{
// A ball of points around a centre (a spin-dash ball's vertices), turned by `degrees` about the
// axis (1, 2, 3) and moved by `step`.
std::vector<float> Ball(float degrees, const std::array<float, 3>& step)
{
  std::array<float, 3> axis = {1.0f, 2.0f, 3.0f};
  const float length = std::sqrt(14.0f);
  for (float& a : axis)
    a /= length;
  const float half = degrees * 3.14159265f / 360.0f;
  const std::array<float, 4> q = {axis[0] * std::sin(half), axis[1] * std::sin(half),
                                  axis[2] * std::sin(half), std::cos(half)};
  const float x = q[0], y = q[1], z = q[2], w = q[3];
  const float r[3][3] = {{1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w)},
                         {2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w)},
                         {2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y)}};
  std::vector<float> points;
  const std::array<float, 3> centre = {10.0f, -5.0f, -200.0f};
  for (int i = 0; i < 60; ++i)
  {
    // Spread over a sphere of radius 8 (a golden-angle spiral).
    const float t = (i + 0.5f) / 60.0f;
    const float polar = std::acos(1.0f - 2.0f * t);
    const float azimuth = 2.39996323f * i;
    const float p[3] = {8.0f * std::sin(polar) * std::cos(azimuth),
                        8.0f * std::sin(polar) * std::sin(azimuth), 8.0f * std::cos(polar)};
    for (int a = 0; a < 3; ++a)
      points.push_back(centre[a] + step[a] + r[a][0] * p[0] + r[a][1] * p[1] + r[a][2] * p[2]);
  }
  return points;
}

std::array<float, 3> PointAt(const std::vector<float>& points, size_t i)
{
  return {points[i * 3], points[i * 3 + 1], points[i * 3 + 2]};
}
}  // namespace

// SA2's spin-dash ball turns half a turn a frame. Blended vertex by vertex it shrank to
// cos(angle / 2) of its size half-way; turned, every vertex stays 8 units from the centre, and
// both frames are reproduced exactly.
TEST(FrameInterpolationVertexTurn, ASpinningBallKeepsItsSize)
{
  const std::vector<float> before = Ball(0.0f, {0, 0, 0});
  const std::vector<float> now = Ball(150.0f, {3.0f, 0.0f, -2.0f});
  const std::optional<VertexTurn> turn = FitVertexTurn(before, now);
  ASSERT_TRUE(turn.has_value());
  EXPECT_NEAR(2.0f * std::acos(turn->q[3]) * 180.0f / 3.14159265f, 150.0f, 0.1f);
  const VertexTurnAt half = EvaluateVertexTurn(*turn, 0.5f);
  const std::array<float, 3> centre = {11.5f, -5.0f, -201.0f};
  float lerped_min = 8.0f;
  for (size_t i = 0; i < before.size() / 3; ++i)
  {
    const std::array<float, 3> p = TurnPosition(*turn, half, PointAt(before, i), PointAt(now, i));
    float d2 = 0.0f, l2 = 0.0f;
    for (int a = 0; a < 3; ++a)
    {
      d2 += (p[a] - centre[a]) * (p[a] - centre[a]);
      const float lerped = 0.5f * (before[i * 3 + a] + now[i * 3 + a]);
      l2 += (lerped - centre[a]) * (lerped - centre[a]);
    }
    EXPECT_NEAR(std::sqrt(d2), 8.0f, 0.01f) << "vertex " << i;
    lerped_min = std::min(lerped_min, std::sqrt(l2));
  }
  // What the straight-line blend did: cos(75 degrees) of the size, at worst.
  EXPECT_LT(lerped_min, 2.2f);
  const VertexTurnAt start = EvaluateVertexTurn(*turn, 0.0f);
  const VertexTurnAt end = EvaluateVertexTurn(*turn, 1.0f);
  for (size_t i = 0; i < before.size() / 3; ++i)
  {
    const std::array<float, 3> p0 = TurnPosition(*turn, start, PointAt(before, i), PointAt(now, i));
    const std::array<float, 3> p1 = TurnPosition(*turn, end, PointAt(before, i), PointAt(now, i));
    for (int a = 0; a < 3; ++a)
    {
      EXPECT_NEAR(p0[a], before[i * 3 + a], 1e-3f);
      EXPECT_NEAR(p1[a], now[i * 3 + a], 1e-3f);
    }
  }
}

// Normals turn with it: unit length half-way, half the turn.
TEST(FrameInterpolationVertexTurn, NormalsTurnWithTheMesh)
{
  const std::vector<float> before = Ball(0.0f, {0, 0, 0});
  const std::vector<float> now = Ball(120.0f, {0, 0, 0});
  const std::optional<VertexTurn> turn = FitVertexTurn(before, now);
  ASSERT_TRUE(turn.has_value());
  const VertexTurnAt half = EvaluateVertexTurn(*turn, 0.5f);
  const std::array<float, 3> centre = {10.0f, -5.0f, -200.0f};
  for (size_t i = 0; i < before.size() / 3; i += 7)
  {
    std::array<float, 3> n0, n1;
    for (int a = 0; a < 3; ++a)
    {
      n0[a] = (before[i * 3 + a] - centre[a]) / 8.0f;
      n1[a] = (now[i * 3 + a] - centre[a]) / 8.0f;
    }
    const std::array<float, 3> n = TurnNormal(half, n0, n1);
    const std::array<float, 3> p = TurnPosition(*turn, half, PointAt(before, i), PointAt(now, i));
    for (int a = 0; a < 3; ++a)
      EXPECT_NEAR(n[a], (p[a] - centre[a]) / 8.0f, 1e-3f);
  }
}

// A mesh that only moved, or turned a little, is blended in a line; one that changed its shape
// (a shield rebuilt each frame) is not turned.
TEST(FrameInterpolationVertexTurn, NotForMovesSmallTurnsOrNewShapes)
{
  const std::vector<float> before = Ball(0.0f, {0, 0, 0});
  EXPECT_FALSE(FitVertexTurn(before, Ball(0.0f, {12.0f, 3.0f, 0.0f})).has_value());
  EXPECT_FALSE(FitVertexTurn(before, Ball(5.0f, {0, 0, 0})).has_value());
  EXPECT_TRUE(FitVertexTurn(before, Ball(20.0f, {0, 0, 0})).has_value());
  std::vector<float> reshaped = Ball(90.0f, {0, 0, 0});
  for (size_t i = 0; i < reshaped.size(); i += 2)
    reshaped[i] += (i % 6 == 0 ? 6.0f : -6.0f);
  EXPECT_FALSE(FitVertexTurn(before, reshaped).has_value());
}

TEST(FrameInterpolationClock, WeightInTheNewestWindow)
{
  const u64 boundary = 2'000'000'000, interval = 16'683'350;
  EXPECT_FLOAT_EQ(InterpolationWeight(boundary - 1'000'000, boundary, interval), 0.0f);
  EXPECT_FLOAT_EQ(InterpolationWeight(boundary, boundary, interval), 0.0f);
  EXPECT_NEAR(InterpolationWeight(boundary + interval / 2, boundary, interval), 0.5f, 1e-6f);
  // Never extrapolated.
  EXPECT_FLOAT_EQ(InterpolationWeight(boundary + 2 * interval, boundary, interval), 1.0f);
  // Nothing known: the frame as it is.
  EXPECT_FLOAT_EQ(InterpolationWeight(0, boundary, interval), 1.0f);
  EXPECT_FLOAT_EQ(InterpolationWeight(boundary, 0, interval), 1.0f);
}

namespace
{
// A game at 59.94 fps (fields_per_frame fields a frame) whose frames are sealed up to 3 ms late,
// later and later by seal_drift_ns_per_s, and a display at display_hz whose images are drawn up to
// 2 ms after their tick. For each image, the moment of the game it shows (the newest window's
// boundary plus its weight times the interval), with this clock and with the one before it (each
// blend started at its seal and ran for the measured frame period: the render time sampled).
struct PlaybackRun
{
  std::vector<double> shown_ms;
  std::vector<double> before_ms;
  double period_ms = 0.0;
  PlaybackClock::Diagnostics diagnostics;
};

PlaybackRun RunPlayback(double display_hz, double seconds, u64 fields_per_frame = 1,
                        s64 seal_drift_ns_per_s = 0)
{
  constexpr u64 FIELD_NS = 16'683'350;
  PlaybackClock clock;
  PlaybackRun run;
  const u64 period = static_cast<u64>(1e9 / display_hz);
  run.period_ms = static_cast<double>(period) / 1e6;
  const u64 interval = FIELD_NS * fields_per_frame;
  u64 state = 12345;
  const auto jitter = [&state](u64 range) {
    state = state * 6364136223846793005ull + 1442695040888963407ull;
    return (state >> 33) % (range + 1);
  };
  const u64 start = 1'000'000'000;
  u64 next_frame = 0;
  u64 boundary = 0, newest_seal = 0;
  for (u64 display = start; display < start + static_cast<u64>(seconds * 1e9); display += period)
  {
    const u64 render = display + jitter(2'000'000);
    // The frames sealed before this image is drawn.
    while (true)
    {
      const u64 frame_time = start + next_frame * interval;
      const s64 drift =
          seal_drift_ns_per_s * static_cast<s64>((frame_time - start) / 1'000'000) / 1000;
      const u64 seal = frame_time + jitter(3'000'000) + static_cast<u64>(std::max<s64>(drift, 0));
      if (seal > render)
        break;
      boundary = boundary == 0 ? start : boundary + interval;
      newest_seal = seal;
      clock.BeginScene(boundary, interval, seal, next_frame != 0);
      ++next_frame;
    }
    if (boundary == 0)
      continue;
    const u64 scene = clock.SampleTime(display, period, render);
    const float weight = InterpolationWeight(scene, boundary, interval);
    run.shown_ms.push_back((static_cast<double>(boundary) + weight * interval) / 1e6);
    const double before_weight =
        std::min(static_cast<double>(render - newest_seal) / static_cast<double>(interval), 1.0);
    run.before_ms.push_back((static_cast<double>(boundary) + before_weight * interval) / 1e6);
    const PlaybackClock::Diagnostics d = clock.TakeDiagnostics();
    run.diagnostics.shifted += d.shifted;
    run.diagnostics.snapped += d.snapped;
    run.diagnostics.display_irregular += d.display_irregular;
    run.diagnostics.horizon_jumps += d.horizon_jumps;
  }
  return run;
}

// How far the steps of what is shown are from the display's own, on average and at worst, after
// the first two seconds.
std::pair<double, double> StepErrors(const std::vector<double>& shown, double period_ms,
                                     double display_hz)
{
  double sum = 0.0, worst = 0.0;
  size_t count = 0;
  for (size_t i = static_cast<size_t>(2.0 * display_hz); i < shown.size(); ++i)
  {
    const double error = std::abs(shown[i] - shown[i - 1] - period_ms);
    sum += error;
    worst = std::max(worst, error);
    ++count;
  }
  return {count ? sum / count : 0.0, worst};
}
}  // namespace

// The display at twice the game's field rate (no drift between them), and at a little more.
constexpr double TWO_FIELDS_HZ = 2e9 / 16'683'350.0;

// Before this clock, the scene shown moved by the render times' and the seals' jitter: steps of
// 8.3 ms +-2-3 ms. Now each is the display's own, but for small recentring shifts and the rare
// image whose frame is not sealed yet.
TEST(FrameInterpolationClock, ShownStepsAreTheDisplaysOwn)
{
  for (const double hz : {TWO_FIELDS_HZ, TWO_FIELDS_HZ * 0.75})
  {
    const PlaybackRun run = RunPlayback(hz, 20.0);
    const auto [mean, worst] = StepErrors(run.shown_ms, run.period_ms, hz);
    const auto [before_mean, before_worst] = StepErrors(run.before_ms, run.period_ms, hz);
    EXPECT_LT(mean, 0.1) << hz << " Hz";
    EXPECT_LT(mean * 10.0, before_mean) << hz << " Hz";
    EXPECT_LT(worst, before_worst) << hz << " Hz";
    EXPECT_EQ(run.diagnostics.display_irregular, 0u);
    EXPECT_EQ(run.diagnostics.horizon_jumps, 0u);
  }
  // A 30 fps game: four images a frame.
  const PlaybackRun thirty = RunPlayback(TWO_FIELDS_HZ, 20.0, 2);
  EXPECT_LT(StepErrors(thirty.shown_ms, thirty.period_ms, TWO_FIELDS_HZ).first, 0.1);
}

// Dolphin's game is not paced to the headset: a 120 Hz display runs 0.1% faster than a 59.94 fps
// game (1 ms a second), and seals can move for good. Playback follows by recentring and snapping:
// never backwards, and still steadier than before.
TEST(FrameInterpolationClock, FollowsDrift)
{
  for (const PlaybackRun& run :
       {RunPlayback(120.0, 30.0), RunPlayback(119.9, 30.0), RunPlayback(90.0, 30.0),
        RunPlayback(TWO_FIELDS_HZ, 30.0, 1, 1'000'000)})
  {
    const double hz = 1000.0 / run.period_ms;
    for (size_t i = 1; i < run.shown_ms.size(); ++i)
      EXPECT_GE(run.shown_ms[i], run.shown_ms[i - 1]) << hz << " Hz, image " << i;
    const auto [mean, worst] = StepErrors(run.shown_ms, run.period_ms, hz);
    const auto [before_mean, before_worst] = StepErrors(run.before_ms, run.period_ms, hz);
    EXPECT_LT(mean * 4.0, before_mean) << hz << " Hz";
    EXPECT_GT(run.diagnostics.shifted + run.diagnostics.snapped, 0u) << hz << " Hz";
  }
}

// A cut starts playback again from the frame's seal; an image drawn at the seal shows the
// previous frame (weight 0), half a frame later half-way.
TEST(FrameInterpolationClock, ACutStartsAgain)
{
  PlaybackClock clock;
  const u64 interval = 16'683'350;
  clock.BeginScene(5'000'000'000, interval, 7'000'000'000, false);
  EXPECT_EQ(clock.SampleTime(0, 0, 7'000'000'000), 5'000'000'000u);
  clock.BeginScene(9'000'000'000, interval, 8'000'000'000, false);
  const u64 scene = clock.SampleTime(0, 0, 8'000'000'000 + interval / 2);
  EXPECT_NEAR(InterpolationWeight(scene, 9'000'000'000, interval), 0.5f, 1e-3f);
}

// Auto is the display's exact rate; a cap at or above it too (120 on a 119.88 Hz monitor, so no
// replay waits for an extra refresh); a cap below it, the cap. Without the display's rate, the
// host's, else 60 for Auto.
TEST(FrameInterpolationPacing, RateFromTheDisplay)
{
  EXPECT_DOUBLE_EQ(PacerRate(-1, 119.88, 120.0), 119.88);
  EXPECT_DOUBLE_EQ(PacerRate(-1, 0.0, 144.0), 144.0);
  EXPECT_DOUBLE_EQ(PacerRate(-1, 0.0, 0.0), 60.0);
  EXPECT_DOUBLE_EQ(PacerRate(144, 119.88, 0.0), 119.88);
  EXPECT_DOUBLE_EQ(PacerRate(120, 119.88, 0.0), 119.88);
  EXPECT_DOUBLE_EQ(PacerRate(90, 120.0, 0.0), 90.0);
  EXPECT_DOUBLE_EQ(PacerRate(120, 0.0, 0.0), 120.0);
  EXPECT_DOUBLE_EQ(PacerRate(120, 0.0, 144.0), 120.0);
  // Implausible reports are not rates.
  EXPECT_DOUBLE_EQ(PacerRate(-1, 1.0, 0.0), 60.0);
}

namespace
{
// Level pieces drawn as the view times their own fixed transform, and a few moving draws.
std::vector<ViewPair> PiecesBetween(const Affine& view_before, const Affine& view_now, u32 pieces,
                                    u32 moving)
{
  std::vector<ViewPair> pairs;
  for (u32 i = 0; i < pieces; ++i)
  {
    const Affine model = MakeRotY(37.0f * i, {100.0f * i, 5.0f, -300.0f - 40.0f * i});
    pairs.push_back(
        {MultiplyAffine(view_before, model), MultiplyAffine(view_now, model), 7, i, i + 100});
  }
  for (u32 j = 0; j < moving; ++j)
  {
    const Affine before = MakeRotY(10.0f * j, {20.0f, 30.0f * j, -50.0f});
    // Each its own motion.
    const Affine now =
        MakeRotY(19.0f * j + 25.0f, {24.0f + 3.0f * j, 30.0f * j + 6.0f, -48.0f - 2.0f * j});
    pairs.push_back({MultiplyAffine(view_before, before), MultiplyAffine(view_now, now), 7,
                     pieces + j, pieces + j + 100});
  }
  return pairs;
}
}  // namespace

// Sonic Adventure DX draws every level piece as the view times its own transform: no draw has the
// view alone. The motion between two consecutive views read is the one the pieces moved by
// exactly; the later view is the frame's.
TEST(FrameInterpolationGameCamera, LevelPiecesFollowTheViews)
{
  const Affine v0 = MakeRotY(-30.0f, {200.0f, -700.0f, 1500.0f});
  const Affine v1 = MakeRotY(-28.5f, {205.0f, -701.0f, 1496.0f});
  const Affine v2 = MakeRotY(-26.0f, {211.0f, -702.0f, 1490.0f});
  const std::vector<Affine> views = {v0, v1, v2};
  const std::vector<ViewPair> pairs = PiecesBetween(v1, v2, 6, 4);
  const std::optional<ViewsMotion> found = MotionBetweenViews(views, pairs);
  ASSERT_TRUE(found.has_value());
  ExpectNear(found->motion, MultiplyAffine(v2, *InvertAffine(v1)));
  ExpectNear(found->view, v2);
  EXPECT_EQ(found->support, 6u);
  EXPECT_EQ(found->draws, (std::vector<u32>{0, 1, 2, 3, 4, 5}));
  EXPECT_EQ(found->viewports, (std::vector<u64>{7}));

  // One piece is enough: the motion comes from the views, and moves it exactly (Sonic Adventure 2
  // draws a tunnel of Pyramid Cave as one or two pieces). None: no motion.
  const std::optional<ViewsMotion> one = MotionBetweenViews(views, PiecesBetween(v1, v2, 1, 4));
  ASSERT_TRUE(one.has_value());
  ExpectNear(one->view, v2);
  EXPECT_EQ(one->support, 1u);
  EXPECT_FALSE(MotionBetweenViews(views, PiecesBetween(v1, v2, 0, 4)).has_value());

  // This frame's view not read yet (single core): no motion between the views read is the pieces'.
  EXPECT_FALSE(MotionBetweenViews(std::vector<Affine>{v0, v1}, pairs).has_value());

  // A field read another matrix (the game was drawing an object): the motion skips it.
  const Affine object = MakeRotY(70.0f, {-40.0f, 3.0f, -90.0f});
  const std::optional<ViewsMotion> skipped =
      MotionBetweenViews(std::vector<Affine>{v0, v1, object, v2}, pairs);
  ASSERT_TRUE(skipped.has_value());
  ExpectNear(skipped->view, v2);
  EXPECT_EQ(skipped->support, 6u);
}

// A camera that stood still keeps one view: no motion, when more than half of the pairs stayed
// exactly put.
TEST(FrameInterpolationGameCamera, StillCamera)
{
  const Affine v = MakeRotY(-30.0f, {200.0f, -700.0f, 1500.0f});
  const std::optional<ViewsMotion> still =
      MotionBetweenViews(std::vector<Affine>{v}, PiecesBetween(v, v, 6, 4));
  ASSERT_TRUE(still.has_value());
  ExpectNear(still->motion, Affine{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0});
  ExpectNear(still->view, v);
  EXPECT_EQ(still->support, 6u);
  EXPECT_FALSE(MotionBetweenViews(std::vector<Affine>{v}, PiecesBetween(v, v, 3, 4)).has_value());
}

// The draws that stayed put in the world in the previous step: the motion most of them share now
// is the camera's, even without this frame's view.
TEST(FrameInterpolationGameCamera, SharedMotionOfSettledDraws)
{
  const Affine v1 = MakeRotY(-28.5f, {205.0f, -701.0f, 1496.0f});
  const Affine v2 = MakeRotY(-26.0f, {211.0f, -702.0f, 1490.0f});
  const std::vector<ViewPair> pairs = PiecesBetween(v1, v2, 6, 2);
  std::vector<const ViewPair*> settled;
  for (const ViewPair& pair : pairs)
    settled.push_back(&pair);
  const std::optional<ViewsMotion> shared = SharedMotion(settled);
  ASSERT_TRUE(shared.has_value());
  ExpectNear(shared->motion, MultiplyAffine(v2, *InvertAffine(v1)));
  EXPECT_EQ(shared->support, 6u);

  // Fewer than half share a motion: none.
  const std::vector<ViewPair> mostly_moving = PiecesBetween(v1, v2, 2, 3);
  std::vector<const ViewPair*> few;
  for (const ViewPair& pair : mostly_moving)
    few.push_back(&pair);
  EXPECT_FALSE(SharedMotion(few).has_value());
}

// Sonic Adventure 2's Pyramid Cave is drawn with meshes the game transforms itself: their vertices
// in view space, no matrix, and an identity that changes every frame, so no partner. A level mesh
// now is a look-alike before moved by exactly the camera's motion: it confirms the motion between
// the views read. Sonic's pieces, moving with him, do not.
TEST(FrameInterpolationGameCamera, MeshesTheGameTransformsFollowTheViews)
{
  // The cave's camera rolls.
  const auto view = [](float yaw, float roll, std::array<float, 3> t) {
    return MultiplyAffine(Make(roll, 1.0f, {0, 0, 0}), MakeRotY(yaw, t));
  };
  const auto apply = [](const Affine& m, const std::vector<float>& points) {
    std::vector<float> out(points.size());
    for (size_t i = 0; i < points.size(); i += 3)
    {
      for (size_t r = 0; r < 3; ++r)
      {
        out[i + r] = m[r * 4] * points[i] + m[r * 4 + 1] * points[i + 1] +
                     m[r * 4 + 2] * points[i + 2] + m[r * 4 + 3];
      }
    }
    return out;
  };
  const auto box = [](float x, float y, float z, float size) {
    std::vector<float> points;
    for (int corner = 0; corner < 8; ++corner)
    {
      points.push_back(x + ((corner & 1) ? size : 0.0f));
      points.push_back(y + ((corner & 2) ? 0.6f * size : 0.0f));
      points.push_back(z + ((corner & 4) ? 0.8f * size : 0.0f));
    }
    return points;
  };
  const Affine v0 = view(-30.0f, 10.5f, {200.0f, -700.0f, 1500.0f});
  const Affine v1 = view(-28.5f, 11.0f, {205.0f, -701.0f, 1496.0f});
  const Affine v2 = view(-26.0f, 11.6f, {211.0f, -702.0f, 1490.0f});
  // Four look-alike level meshes (one key), listed in another order before, and four pieces of
  // Sonic (another key) that turn and move with him.
  std::vector<std::vector<float>> before_positions, now_positions;
  for (u32 i = 0; i < 4; ++i)
  {
    const std::vector<float> world = box(-150.0f + 120.0f * i, 690.0f, -1900.0f - 200.0f * i, 60);
    before_positions.push_back(apply(v1, world));
    now_positions.push_back(apply(v2, world));
  }
  std::ranges::reverse(before_positions);
  const Affine sonic = MakeRotY(9.0f, {3.0f, 0.5f, -6.0f});
  for (u32 j = 0; j < 4; ++j)
  {
    before_positions.push_back(box(-10.0f + 5.0f * j, -20.0f, -120.0f, 6));
    now_positions.push_back(apply(sonic, before_positions.back()));
  }
  const auto mesh = [](const std::vector<float>& positions, u64 key, u32 draw) {
    return ViewMesh{reinterpret_cast<const u8*>(positions.data()),
                    static_cast<u32>(positions.size() / 3),
                    3 * sizeof(float),
                    key,
                    7,
                    draw};
  };
  std::vector<ViewMesh> before, now;
  for (u32 i = 0; i < 8; ++i)
  {
    before.push_back(mesh(before_positions[i], i < 4 ? 1 : 2, ~0u));
    now.push_back(mesh(now_positions[i], i < 4 ? 1 : 2, i));
  }
  const std::optional<ViewsMotion> found =
      MotionBetweenViews(std::vector<Affine>{v0, v1, v2}, {}, before, now);
  ASSERT_TRUE(found.has_value());
  ExpectNear(found->motion, MultiplyAffine(v2, *InvertAffine(v1)));
  ExpectNear(found->view, v2);
  EXPECT_EQ(found->support, 4u);
  EXPECT_EQ(found->draws, (std::vector<u32>{0, 1, 2, 3}));
  EXPECT_EQ(found->viewports, (std::vector<u64>{7}));

  // A view a little off (a twentieth of a degree) moves the meshes by too much where they are.
  const Affine off = view(-26.05f, 11.6f, {211.0f, -702.0f, 1490.0f});
  EXPECT_FALSE(MotionBetweenViews(std::vector<Affine>{v1, off}, {}, before, now).has_value());
  // Meshes in another viewport are not look-alikes.
  std::vector<ViewMesh> elsewhere = before;
  for (ViewMesh& moved : elsewhere)
    moved.viewport = 8;
  EXPECT_FALSE(MotionBetweenViews(std::vector<Affine>{v1, v2}, {}, elsewhere, now).has_value());

  // A camera that stood still: the level meshes stayed put, and they are more than half of what is
  // seen (three of Sonic's pieces moved).
  const std::span<const ViewMesh> level(now.data(), 4);
  const std::optional<ViewsMotion> stood = MotionBetweenViews(
      std::vector<Affine>{v2}, {}, level, std::span<const ViewMesh>(now.data(), 7));
  ASSERT_TRUE(stood.has_value());
  ExpectNear(stood->motion, Affine{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0});
  EXPECT_EQ(stood->support, 4u);

  // This frame's view not read yet (single core): the meshes that stayed put in the previous step
  // go onto their look-alikes now by the camera's motion, found from the look-alike each one is
  // nearest to after the previous step's motion. These pieces are a row of identical boxes evenly
  // spaced: the camera's motion plus one box's spacing moves three of them onto look-alikes too.
  const std::span<const ViewMesh> settled(before.data(), 4);
  const Affine previous_step = MultiplyAffine(v1, *InvertAffine(v0));
  const std::optional<ViewsMotion> shared = SharedMeshMotion(settled, now, previous_step);
  ASSERT_TRUE(shared.has_value());
  ExpectNear(shared->motion, MultiplyAffine(v2, *InvertAffine(v1)), 1e-3f);
  EXPECT_EQ(shared->support, 4u);
  std::vector<u32> draws = shared->draws;
  std::ranges::sort(draws);
  EXPECT_EQ(draws, (std::vector<u32>{0, 1, 2, 3}));
  // Three of them gone, look-alikes elsewhere instead: no motion half of them share.
  std::vector<ViewMesh> changed = now;
  for (u32 i = 1; i < 4; ++i)
    changed[i] = mesh(now_positions[4 + i], 1, i);
  EXPECT_FALSE(SharedMeshMotion(settled, changed, previous_step).has_value());
}

namespace
{
// A grid of n x n vertices from (x, y, z), spaced 0.25 apart in x and y.
std::vector<float> Patch(float x, float y, float z, int n)
{
  std::vector<float> positions;
  for (int i = 0; i < n; ++i)
  {
    for (int j = 0; j < n; ++j)
    {
      positions.push_back(x + 0.25f * i);
      positions.push_back(y + 0.25f * j);
      positions.push_back(z);
    }
  }
  return positions;
}

std::vector<float> Moved(const std::vector<float>& positions, float dx, float dy, float dz)
{
  std::vector<float> moved = positions;
  for (size_t v = 0; v + 2 < moved.size(); v += 3)
  {
    moved[v] += dx;
    moved[v + 1] += dy;
    moved[v + 2] += dz;
  }
  return moved;
}

BlendedMesh Mesh(const std::vector<float>& now, const std::vector<float>& before)
{
  BlendedMesh mesh;
  mesh.now = now;
  mesh.before = before;
  MeshBox(mesh.now, &mesh.low, &mesh.high, &mesh.radius);
  return mesh;
}
}  // namespace

// A muzzle in front of a face blended vertex by vertex (Sonic Adventure 2: the face came through it
// when it stayed where the camera put it).
TEST(FrameInterpolationFollowers, TakeTheStepOfTheNearestBlendedVertex)
{
  const std::vector<float> face = Patch(0, 0, -24, 8);
  const std::vector<float> face_before = Moved(face, 0, 0, 0.4f);
  const std::array<BlendedMesh, 1> meshes{Mesh(face, face_before)};
  const std::vector<float> muzzle = Patch(0.5f, 0.5f, -23.7f, 3);
  const std::optional<std::vector<float>> before = FollowNearestBlended(muzzle, meshes, 1u << 20);
  ASSERT_TRUE(before.has_value());
  ASSERT_EQ(before->size(), muzzle.size());
  for (size_t v = 0; v < muzzle.size(); v += 3)
  {
    EXPECT_FLOAT_EQ((*before)[v], muzzle[v]);
    EXPECT_FLOAT_EQ((*before)[v + 1], muzzle[v + 1]);
    EXPECT_FLOAT_EQ((*before)[v + 2], muzzle[v + 2] + 0.4f);
  }
}

// A sprite moves in one piece: one of its corners nearest a vertex that jumped (a particle whose
// slot went to a new particle) does not tear it (Sonic Adventure 2's explosions).
TEST(FrameInterpolationFollowers, MovesInOnePiece)
{
  const std::vector<float> smoke = Patch(0, 0, -120, 6);
  std::vector<float> smoke_before = Moved(smoke, -1.0f, 0, 0);
  // The last vertex was a particle 15 units away a frame ago.
  smoke_before[smoke_before.size() - 3] -= 15.0f;
  const std::array<BlendedMesh, 1> meshes{Mesh(smoke, smoke_before)};
  // A sprite over the smoke, one corner next to the jumped vertex (1.25, 1.25).
  const std::vector<float> sprite = {0.3f, 0.3f, -119.9f, 0.8f, 0.3f, -119.9f,
                                     0.3f, 0.8f, -119.9f, 1.3f, 1.3f, -119.9f};
  const std::optional<std::vector<float>> before = FollowNearestBlended(sprite, meshes, 1u << 20);
  ASSERT_TRUE(before.has_value());
  for (size_t v = 0; v < sprite.size(); v += 3)
  {
    EXPECT_FLOAT_EQ((*before)[v], sprite[v] - 1.0f) << v;
    EXPECT_FLOAT_EQ((*before)[v + 1], sprite[v + 1]) << v;
    EXPECT_FLOAT_EQ((*before)[v + 2], sprite[v + 2]) << v;
  }
}

// Far from every blended mesh, or too large a search: no motion of theirs.
TEST(FrameInterpolationFollowers, NotFarMeshesNorLargeSearches)
{
  const std::vector<float> body = Patch(0, 0, -30, 8);
  const std::array<BlendedMesh, 1> meshes{Mesh(body, Moved(body, 0, 0, 1))};
  EXPECT_FALSE(FollowNearestBlended(Patch(50, 0, -30, 3), meshes, 1u << 20).has_value());
  // Its box meets the body's, but its vertices are on average further than the body is wide (a
  // particle trail reaching far behind).
  const std::vector<float> trail = {0.5f, 0.5f, -30.5f, 0.5f, 0.5f, -60.0f};
  EXPECT_FALSE(FollowNearestBlended(trail, meshes, 1u << 20).has_value());
  const std::vector<float> near_body = Patch(0.5f, 0.5f, -29.8f, 3);
  EXPECT_TRUE(FollowNearestBlended(near_body, meshes, 1u << 20).has_value());
  EXPECT_FALSE(FollowNearestBlended(near_body, meshes, 64 * 9 - 1).has_value());
  EXPECT_FALSE(FollowNearestBlended({}, meshes, 1u << 20).has_value());
}

// Sonic Adventure 2's Crazy Gadget draws a starfield box around the camera, thousands of units
// wide, moving with the camera. A wall 300 units ahead is within the box's size of its vertices,
// but far from them for its own size: it does not take the camera's step.
TEST(FrameInterpolationFollowers, NotABackgroundAroundTheCamera)
{
  std::vector<float> starfield;
  for (int corner = 0; corner < 8; ++corner)
  {
    starfield.push_back((corner & 1) ? 4700.0f : -4700.0f);
    starfield.push_back((corner & 2) ? 4700.0f : -4700.0f);
    starfield.push_back((corner & 4) ? 4700.0f : -4700.0f);
  }
  const std::array<BlendedMesh, 1> meshes{Mesh(starfield, Moved(starfield, 0, 0, 5.0f))};
  std::vector<float> wall;
  for (int i = 0; i < 4; ++i)
  {
    wall.push_back((i & 1) ? 150.0f : -150.0f);
    wall.push_back((i & 2) ? 150.0f : -150.0f);
    wall.push_back(-300.0f);
  }
  EXPECT_FALSE(FollowNearestBlended(wall, meshes, 1u << 20).has_value());
}

// SA2B VR's limits. A mesh drawn around the camera (a spin ball in a close-up) leads nothing:
// Crazy Gadget's floor panels followed it and left holes onto space. A follower is a part of what
// it follows: at most 3 times its size, and at most max_radius.
TEST(FrameInterpolationFollowers, OnlyPartsOfWhatTheyFollow)
{
  // A ball around the camera, and the same ball 20 units ahead.
  const std::vector<float> around = Patch(-1.0f, -1.0f, 0.0f, 9);
  std::vector<float> around_3d = around;
  around_3d.insert(around_3d.end(), {0.0f, 0.0f, -1.0f, 0.0f, 0.0f, 1.0f});
  const std::array<BlendedMesh, 1> around_camera{Mesh(around_3d, Moved(around_3d, 0, 0, 2))};
  const std::vector<float> ahead = Moved(around_3d, 0, 0, -20);
  const std::array<BlendedMesh, 1> in_front{Mesh(ahead, Moved(ahead, 0, 0, 2))};
  const std::vector<float> shoe = Patch(-0.5f, -0.5f, -0.2f, 3);
  EXPECT_FALSE(FollowNearestBlended(shoe, around_camera, 1u << 20).has_value());
  EXPECT_TRUE(FollowNearestBlended(Moved(shoe, 0, 0, -20), in_front, 1u << 20).has_value());

  // A floor panel 6 units wide on a ball 2 units wide: not a part of it.
  const std::vector<float> ball = Patch(0, 0, -40, 9);
  const std::array<BlendedMesh, 1> spinning{Mesh(ball, Moved(ball, 1, 0, 0))};
  std::vector<float> panel;
  for (int i = 0; i < 4; ++i)
    panel.insert(panel.end(), {(i & 1) ? 3.0f : -1.0f, (i & 2) ? 3.0f : -1.0f, -40.2f});
  EXPECT_FALSE(FollowNearestBlended(panel, spinning, 1u << 20).has_value());
  // A part of it, but larger than the limit given.
  const std::vector<float> part = Patch(0.5f, 0.5f, -40.1f, 3);
  EXPECT_TRUE(FollowNearestBlended(part, spinning, 1u << 20, nullptr, 40.0f).has_value());
  EXPECT_FALSE(FollowNearestBlended(part, spinning, 1u << 20, nullptr, 0.2f).has_value());
}

// A shield built anew in another shape each frame changed its shape; a mesh that moved or turned
// did not.
TEST(FrameInterpolationShape, ChangedShapesAreToldFromMotion)
{
  const std::vector<float> band = Patch(0, 0, -50, 6);
  EXPECT_FALSE(ShapeChanged(Moved(band, 4, -2, 1), band));
  const std::vector<float> ball = Ball(0.0f, {0, 0, 0});
  EXPECT_FALSE(ShapeChanged(Ball(120.0f, {5, 0, 0}), ball));
  // The same vertices in another order: another shape, though in one place.
  std::vector<float> reshaped = band;
  for (size_t v = 0; v + 5 < reshaped.size(); v += 6)
  {
    for (size_t c = 0; c < 3; ++c)
      std::swap(reshaped[v + c], reshaped[(v + 3 * 7 + c) % reshaped.size()]);
  }
  EXPECT_TRUE(ShapeChanged(reshaped, band));
  // Too few vertices to tell.
  EXPECT_FALSE(ShapeChanged(std::span(reshaped).first(21), std::span(band).first(21)));
}

TEST(FrameInterpolationShape, MedianStepOff)
{
  const std::vector<float> band = Patch(0, 0, -50, 6);
  EXPECT_NEAR(MedianStepOff(Moved(band, 1, 2, 0), band, {1, 2, 0}), 0.0f, 1e-5f);
  EXPECT_NEAR(MedianStepOff(Moved(band, 1, 2, 0), band, {1, 2, 3}), 3.0f, 1e-5f);
}

// A particle whose slot went to a new particle: its previous position follows the others' step;
// the rest of the blend is unchanged.
TEST(FrameInterpolationJumps, AFewJumpedVerticesTakeTheOthersStep)
{
  const std::vector<float> now = Patch(0, 0, -120, 6);
  std::vector<float> before = Moved(now, -1.0f, 0.5f, 0);
  before[0] += 20.0f;
  before[1] -= 9.0f;
  const std::vector<float> expected = Moved(now, -1.0f, 0.5f, 0);
  ASSERT_TRUE(SettleJumpedVertices(now, before));
  for (size_t i = 0; i < before.size(); ++i)
    EXPECT_FLOAT_EQ(before[i], expected[i]) << i;
}

// A shape built anew every frame (a shield): too many vertices jumped, no blend.
TEST(FrameInterpolationJumps, AShapeBuiltAnewIsNotBlended)
{
  const std::vector<float> now = Patch(0, 0, -50, 5);
  std::vector<float> before = now;
  // A quarter of the vertices across the mesh.
  for (size_t v = 0; v < 7; ++v)
    before[v * 9] += 2.0f;
  EXPECT_FALSE(SettleJumpedVertices(now, before));
}

// A limb swinging faster than the body (less than half the mesh's size): a motion, kept.
TEST(FrameInterpolationJumps, FastPartsAreNotJumps)
{
  const std::vector<float> now = Patch(0, 0, -30, 8);
  std::vector<float> before = Moved(now, 0.02f, 0, 0);
  // The last row of vertices moved 0.6 (the mesh's diagonal is 2.5).
  for (size_t v = 56; v < 64; ++v)
    before[v * 3 + 1] -= 0.6f;
  const std::vector<float> kept = before;
  ASSERT_TRUE(SettleJumpedVertices(now, before));
  EXPECT_EQ(before, kept);
}

namespace
{
// Sprites (4 corners, 1 unit wide) at these centres, facing the camera.
std::vector<float> Sprites(const std::vector<std::array<float, 3>>& centres)
{
  std::vector<float> points;
  for (const auto& c : centres)
  {
    for (const auto& corner : std::array<std::array<float, 2>, 4>{
             {{-0.5f, -0.5f}, {0.5f, -0.5f}, {-0.5f, 0.5f}, {0.5f, 0.5f}}})
    {
      points.push_back(c[0] + corner[0]);
      points.push_back(c[1] + corner[1]);
      points.push_back(c[2]);
    }
  }
  return points;
}
}  // namespace

// A barrier that came into view paired with one that left it, 47.5 units away: a jump. A slower
// motion, or one small for how far the draw is, is not.
TEST(FrameInterpolationStillJumps, HalfAMeterOrTwoPercentOfTheDistance)
{
  const auto at = [](float x, float y, float z) {
    return Affine{1, 0, 0, x, 0, 1, 0, y, 0, 0, 1, z};
  };
  // Still: the predicted matrix is the previous one.
  const auto from_still = [](const Affine& previous, const Affine& current, float upm) {
    return JumpedOffCourse(previous, previous, current, upm);
  };
  EXPECT_TRUE(from_still(at(5.3f, -2.8f, -226.1f), at(51.4f, -4.6f, -215.0f), 40.0f));
  EXPECT_FALSE(from_still(at(5.3f, -2.8f, -226.1f), at(5.3f, -2.8f, -210.1f), 40.0f));
  // 3000 units away: 2% is 60 units.
  EXPECT_FALSE(from_still(at(0, 0, -3000), at(40, 0, -3000), 40.0f));
  EXPECT_TRUE(from_still(at(0, 0, -3000), at(272, 0, -3000), 40.0f));
  // No scale known (1 unit a meter): the distance's 2%.
  EXPECT_FALSE(from_still(at(0, 0, -1000), at(15, 0, -1000), 1.0f));
  // A partner without a step of its own (it had just appeared) counts as still: Weapons Bed's ring
  // shadows, brought in and dropped by the culling as the camera turned, paired 180 units apart.
  EXPECT_TRUE(from_still(at(-60, -40, -400), at(120, -40, -400), 40.0f));
}

// Sonic Adventure 2's Mad Space: scan lines slide 2.2 units a frame, then one goes back to its
// start (146 units) and the slot of another is given to a line elsewhere (127 units). A fast draw
// keeps its course, and one that speeds up within 4 times its step is not a jump.
TEST(FrameInterpolationStillJumps, OffASteadyCourse)
{
  const auto at = [](float x, float y, float z) {
    return Affine{1, 0, 0, x, 0, 1, 0, y, 0, 0, 1, z};
  };
  // Back to its start.
  EXPECT_TRUE(JumpedOffCourse(at(-110.5f, -1474.6f, 408.4f), at(-110.5f, -1472.3f, 408.8f),
                              at(-110.5f, -1620.8f, 382.6f), 40.0f));
  // Another line in its slot.
  EXPECT_TRUE(JumpedOffCourse(at(-110.5f, 212.4f, 705.8f), at(-110.5f, 210.2f, 705.4f),
                              at(-110.5f, 339.0f, 728.2f), 40.0f));
  // The next step along the course.
  EXPECT_FALSE(JumpedOffCourse(at(-110.5f, -1474.6f, 408.4f), at(-110.5f, -1472.3f, 408.8f),
                               at(-110.5f, -1472.4f, 408.8f), 40.0f));
  // 60 units a frame, then 90 (the error is 30: within 4 x 60).
  EXPECT_FALSE(JumpedOffCourse(at(0, 0, -300), at(60, 0, -300), at(90, 0, -300), 40.0f));
  // 10 units a frame, then 70 the other way (80 off: past 4 x 10 and half a meter).
  EXPECT_TRUE(JumpedOffCourse(at(0, 0, -300), at(10, 0, -300), at(-70, 0, -300), 40.0f));
}

// Sonic Adventure 2's Meteor Herd draws its arena's wall as one mesh four times, a quarter turn
// apart about the arena's centre, the matrices' origin. A quarter paired with its neighbour turned
// a quarter turn about the origin, which stayed where it was: the mesh (its centre 420 units from
// the origin, 40 units a meter) swung 600 units across the arena.
TEST(FrameInterpolationStillJumps, SwungAboutThePointItStaysAt)
{
  const std::array<float, 3> origin{693, 67, 11};
  const std::array<float, 3> arc{300, 150, 300};
  const Affine before = MakeRotY(0, origin);
  EXPECT_TRUE(SwungOffCourse(before, before, MakeRotY(90, origin), arc, 40.0f));
  EXPECT_TRUE(SwungOffCourse(before, before, MakeRotY(-90, origin), arc, 40.0f));
  // Turned 30 degrees: a motion.
  EXPECT_FALSE(SwungOffCourse(before, before, MakeRotY(30, origin), arc, 40.0f));
  // Spinning 60 degrees a frame, on its course or 50 degrees past it.
  EXPECT_FALSE(SwungOffCourse(before, MakeRotY(60, origin), MakeRotY(120, origin), arc, 40.0f));
  EXPECT_FALSE(SwungOffCourse(before, MakeRotY(60, origin), MakeRotY(170, origin), arc, 40.0f));
  // A mesh centred on its origin turns without a swing (a wheel that starts to spin).
  EXPECT_FALSE(SwungOffCourse(before, before, MakeRotY(90, origin), {}, 40.0f));
  // A sword a meter long swinging 50 degrees about its hilt: its centre moves 17 units, under half
  // a meter.
  EXPECT_FALSE(SwungOffCourse(before, before, MakeRotY(50, origin), {0, 0, 20}, 40.0f));
  // A slide that stays straight is JumpedOffCourse's.
  EXPECT_FALSE(SwungOffCourse(before, before, MakeRotY(0, {693, 67, 211}), arc, 40.0f));
  // A character that turns around (a 180 degree turn about its body's axis at x = 0): its arm's
  // shoulder, 8 units to the side, turned around the body too, 16 units, while the arm's centre,
  // 12 units further out, moved 40.
  EXPECT_FALSE(SwungOffCourse(MakeRotY(0, {8, 0, 0}), MakeRotY(0, {8, 0, 0}),
                              MakeRotY(180, {-8, 0, 0}), {12, 0, 0}, 40.0f));
  // About a point that stayed, it swung.
  EXPECT_TRUE(SwungOffCourse(MakeRotY(0, {8, 0, 0}), MakeRotY(0, {8, 0, 0}),
                             MakeRotY(180, {8, 0, 0}), {12, 0, 0}, 40.0f));
}

// Sonic Adventure 2's Security Hall draws each laser every other frame: in between, the pairing
// gave each beam another beam of the other half (14.7 units long, turned 90 degrees, 145 units
// away). Two frames ago the beam was where it is (to a tenth of a unit, it moves).
TEST(FrameInterpolationStillJumps, BackWhereItWasTwoFramesAgo)
{
  const auto beam = [](float x, float y, float z, float length, bool turned) {
    return turned ? Affine{0, 0, length, x, 0, 1, 0, y, -length, 0, 0, z} :
                    Affine{length, 0, 0, x, 0, 1, 0, y, 0, 0, length, z};
  };
  const Affine now = beam(550.9f, -596.7f, -135.9f, 34.5f, false);
  const Affine other = beam(407.5f, -575.2f, -269.0f, 14.7f, true);
  EXPECT_TRUE(BackWhereItWas(other, beam(551.3f, -596.7f, -135.9f, 34.5f, false), now, 40.0f));
  // Two frames ago the look-alike was elsewhere: a draw moving on.
  EXPECT_FALSE(BackWhereItWas(other, beam(480.0f, -590.0f, -200.0f, 34.5f, false), now, 40.0f));
  // A steady motion: twice the step two frames ago.
  EXPECT_FALSE(BackWhereItWas(beam(0, 0, -100, 1, false), beam(-20, 0, -100, 1, false),
                              beam(10, 0, -100, 1, false), 40.0f));
  // Shaking between two places every frame is back.
  EXPECT_TRUE(BackWhereItWas(beam(5, 0, -100, 1, false), beam(0, 0, -100, 1, false),
                             beam(0, 0, -100, 1, false), 40.0f));
  // Turning in place: no step.
  EXPECT_FALSE(BackWhereItWas(beam(0, 0, -100, 1, true), beam(0, 0, -100, 1, false),
                              beam(0, 0, -100, 1, false), 40.0f));
}

// Mario Kart: Double Dash!! accelerating (500 units a meter): the rear tyre moved 55.6 units, then
// 56.75; the front tyre, 110.2 units ahead, was 2.15 units from where the rear one is two frames
// ago. Back where a look-alike was, but on its own steady course.
TEST(FrameInterpolationStillJumps, ContinuesASteadyCourse)
{
  const auto at = [](float x, float y, float z) {
    return Affine{1, 0, 0, x, 0, 1, 0, y, 0, 0, 1, z};
  };
  const Affine rear = at(61.7f, -150.3f, -388.8f);
  const Affine partner = at(61.7f, -150.3f, -388.8f + 56.75f);
  const Affine predicted = at(61.7f, -150.3f, -388.8f + 56.75f - 55.6f);
  const Affine front_two_frames_ago = at(61.7f, -150.3f, -388.8f + 2.15f);
  EXPECT_TRUE(BackWhereItWas(partner, front_two_frames_ago, rear, 500.0f));
  EXPECT_TRUE(ContinuesCourse(partner, predicted, rear, 500.0f));
  // Braking hard: 56.75 units after 70 (13.25 off, within a quarter of 70) continues; after 80
  // (23.25 off) does not.
  EXPECT_TRUE(ContinuesCourse(partner, at(61.7f, -150.3f, -388.8f + 56.75f - 70.0f), rear, 500.0f));
  EXPECT_FALSE(
      ContinuesCourse(partner, at(61.7f, -150.3f, -388.8f + 56.75f - 80.0f), rear, 500.0f));
  // A laser shown every other frame (Security Hall): its partner, a beam of the other half, was
  // paired 145 units from this one, which is back where it was: twice the step off the course.
  const Affine beam = at(550.9f, -596.7f, -135.9f);
  const Affine other = at(407.5f, -575.2f, -269.0f);
  EXPECT_FALSE(ContinuesCourse(other, at(264.1f, -553.7f, -402.1f), beam, 40.0f));
  // A partner that stood still has no course, nor does a step under a hundredth of a meter.
  EXPECT_FALSE(ContinuesCourse(partner, partner, partner, 500.0f));
  EXPECT_FALSE(ContinuesCourse(at(0, 0, -100), at(0, 0, -104), at(0, 0, -108), 500.0f));
  // NaN continues nothing.
  EXPECT_FALSE(
      ContinuesCourse(partner, at(std::numeric_limits<float>::quiet_NaN(), 0, 0), rear, 500.0f));
}

// Metroid Prime 3 draws its level with one matrix whose origin is 500 units away: draws that moved
// a third of a unit there agree with the camera within the tolerance, and their motion, found
// first, agreed with as many pairs as the level's. The camera is the motion the level's pieces
// share exactly: under it they stay where they are.
TEST(FrameInterpolationMath, CameraMotionIsTheOneTheLevelShares)
{
  const Affine view0 = View(10, {0, 2, 0});
  const Affine view1 = View(12, {0.4f, 2, -0.6f});
  const Affine level = Make(0, 1, {-380, 180, 260});
  std::vector<std::pair<Affine, Affine>> pairs;
  for (int i = 0; i < 3; ++i)
  {
    const Affine w0 = Make(0, 1, {-380.0f + i, 180, 262});
    const Affine w1 = Make(0, 1, {-379.7f + i, 180, 262});
    pairs.emplace_back(MultiplyAffine(view0, w0), MultiplyAffine(view1, w1));
  }
  for (int i = 0; i < 20; ++i)
    pairs.emplace_back(MultiplyAffine(view0, level), MultiplyAffine(view1, level));

  const std::optional<CameraMotion> estimate = EstimateCameraMotion(pairs, 0.03f);
  ASSERT_TRUE(estimate);
  EXPECT_EQ(estimate->inliers, 23u);
  const Affine moved = MultiplyAffine(estimate->motion, pairs.back().first);
  for (size_t r = 0; r < 3; ++r)
    EXPECT_NEAR(moved[r * 4 + 3], pairs.back().second[r * 4 + 3], 0.01f);
  ExpectNear(estimate->motion, MultiplyAffine(view1, *InvertAffine(view0)), 1e-3f);
}

// A particle's quad faces the camera: its four corners at one view depth. Faces' eyes and mouths
// are quads too, on a head that is turned.
TEST(FrameInterpolationSprites, QuadsAtOneDepthAreSprites)
{
  const auto is_sprites = [](const std::vector<float>& points, size_t stride = 12) {
    return IsSpriteMesh(reinterpret_cast<const u8*>(points.data()),
                        points.size() * sizeof(float) / stride, stride);
  };
  std::vector<float> sprites = Sprites({{0, 0, -50}, {3, 1, -52.5f}, {-7, 2, -410}});
  EXPECT_TRUE(is_sprites(sprites));
  // One corner a hundredth of a unit deeper: a quad on a surface.
  std::vector<float> tilted = sprites;
  tilted[4 * 3 + 2] -= 0.01f;
  EXPECT_FALSE(is_sprites(tilted));
  // Not groups of four, nothing, NaN.
  EXPECT_FALSE(is_sprites(std::vector<float>(sprites.begin(), sprites.begin() + 18)));
  EXPECT_FALSE(is_sprites({}));
  std::vector<float> nan = sprites;
  nan[2] = std::numeric_limits<float>::quiet_NaN();
  EXPECT_FALSE(is_sprites(nan));
  // Positions inside larger vertices (5 floats each).
  std::vector<float> interleaved;
  for (size_t v = 0; v < sprites.size() / 3; ++v)
  {
    interleaved.insert(interleaved.end(), sprites.begin() + v * 3, sprites.begin() + v * 3 + 3);
    interleaved.push_back(0.25f);
    interleaved.push_back(static_cast<float>(v));
  }
  EXPECT_TRUE(is_sprites(interleaved, 20));
}

// F-Zero GX's engine glows: quads built in view space behind the ship every frame. The ship moved
// 4.3 units forward between the frames (in the current camera's view space); the glows' look-alikes
// were where its motion takes them back, so they take its step.
TEST(FrameInterpolationSprites, AGlowMovesWithTheShip)
{
  SpriteLeader ship;
  ship.low = {-1.26f, -2.58f, -9.7f};
  ship.high = {1.26f, -1.39f, -5.42f};
  ship.now = Make(0, 1, {0.0f, -2.26f, -7.67f});
  ship.before = Make(0, 1, {0.0f, -2.84f, -3.37f});
  const std::vector<std::array<float, 3>> before = {{-0.42f, -2.25f, 1.08f},
                                                    {0.42f, -2.24f, 1.08f}};
  const auto step = SpriteFollowStep({0.42f, -1.65f, -3.22f}, 0.93f, before, {&ship, 1});
  ASSERT_TRUE(step);
  EXPECT_NEAR((*step)[0], 0.0f, 1e-4f);
  EXPECT_NEAR((*step)[1], 0.58f, 1e-4f);
  EXPECT_NEAR((*step)[2], -4.3f, 1e-4f);
  // The sparkles, 2.5 units behind the ship's box: within its size.
  const std::vector<std::array<float, 3>> sparkles = {{0.38f, -2.08f, 1.38f}};
  EXPECT_TRUE(SpriteFollowStep({0.38f, -1.5f, -2.92f}, 0.36f, sparkles, {&ship, 1}));
  // No look-alike where the ship's motion takes it back (within its radius): stays.
  const std::vector<std::array<float, 3>> elsewhere = {{0.42f, -2.24f, 2.5f}};
  EXPECT_FALSE(SpriteFollowStep({0.42f, -1.65f, -3.22f}, 0.93f, elsewhere, {&ship, 1}));
  // Far from the ship: stays.
  EXPECT_FALSE(SpriteFollowStep({40.42f, -1.65f, -3.22f}, 0.93f,
                                std::vector<std::array<float, 3>>{{40.42f, -2.23f, 1.08f}},
                                {&ship, 1}));
  // A leader smaller than the sprite leads nothing.
  SpriteLeader bolt = ship;
  bolt.low = {0.4f, -1.7f, -5.5f};
  bolt.high = {0.5f, -1.6f, -5.4f};
  EXPECT_FALSE(SpriteFollowStep({0.42f, -1.65f, -3.22f}, 0.93f, before, {&bolt, 1}));
  // Nothing to compare with.
  EXPECT_FALSE(SpriteFollowStep({0.42f, -1.65f, -3.22f}, 0.93f, {}, {&ship, 1}));
}

// A trail the ship leaves behind (the camera still): the newest puff, at the engine, was not there
// in the previous frame but a look-alike was where the ship's motion takes it back, so it moves
// with the ship; the older puffs were where they are, still in the world.
TEST(FrameInterpolationSprites, ATrailLeftBehindStays)
{
  SpriteLeader ship;
  ship.low = {-1.5f, -1.0f, -16.0f};
  ship.high = {1.5f, 1.0f, -11.0f};
  ship.now = Make(0, 1, {0, 0, -13.5f});
  ship.before = Make(0, 1, {0, 0, -9.5f});
  const std::vector<std::array<float, 3>> before = {{0, 0, -6}, {0, 0, -2}, {0, 0, 2}};
  const auto newest = SpriteFollowStep({0, 0, -10}, 0.5f, before, {&ship, 1});
  ASSERT_TRUE(newest);
  EXPECT_NEAR((*newest)[2], -4.0f, 1e-4f);
  EXPECT_FALSE(SpriteFollowStep({0, 0, -6}, 0.5f, before, {&ship, 1}));
  EXPECT_FALSE(SpriteFollowStep({0, 0, -2}, 0.5f, before, {&ship, 1}));
}

// A leader that turned: the step is its motion at the sprite's centre, not its origin's (here
// still), and of two leaders the one that takes the sprite closest to a look-alike wins, whatever
// their order.
TEST(FrameInterpolationSprites, TheStepAtTheSpriteAndTheBestLeader)
{
  SpriteLeader turned;
  turned.low = {-2, -2, -12};
  turned.high = {2, 2, -8};
  turned.now = MakeRotY(90, {0, 0, -10});
  turned.before = MakeRotY(0, {0, 0, -10});
  // Model point (2, 0, 0): now at (0, 0, -12), before at (2, 0, -10).
  const std::vector<std::array<float, 3>> before = {{2, 0, -10}};
  const auto step = SpriteFollowStep({0, 0, -12}, 0.5f, before, {&turned, 1});
  ASSERT_TRUE(step);
  EXPECT_NEAR((*step)[0], -2.0f, 1e-4f);
  EXPECT_NEAR((*step)[1], 0.0f, 1e-4f);
  EXPECT_NEAR((*step)[2], -2.0f, 1e-4f);

  SpriteLeader near_miss;
  near_miss.low = {-2, -2, -12};
  near_miss.high = {2, 2, -8};
  near_miss.now = Make(0, 1, {0, 0, -10});
  near_miss.before = Make(0, 1, {0, 0, -6.4f});
  SpriteLeader exact = near_miss;
  exact.before = Make(0, 1, {0, 0, -6});
  const std::vector<std::array<float, 3>> trail = {{0, 0, -9}};
  const std::array<SpriteLeader, 2> leaders = {near_miss, exact};
  const auto best = SpriteFollowStep({0, 0, -13}, 0.5f, trail, leaders);
  ASSERT_TRUE(best);
  EXPECT_NEAR((*best)[2], -4.0f, 1e-4f);
}

// F-Zero GX's smoke puffs in a replay whose camera flies ahead of the ship, looking back at it: one
// to a draw, merged as the pieces of one draw along the engine's flame. Together they are wider
// than the ship (4.3 units long), which leads nothing that large; one by one, the three that moved
// with it (6 units between the frames) follow it, and a puff the trail left in the world stays.
TEST(FrameInterpolationSprites, PuffsInPiecesFollowOneByOne)
{
  SpriteLeader ship;
  ship.low = {-1.26f, -0.6f, -6.0f};
  ship.high = {1.26f, 0.6f, -1.7f};
  ship.now = Make(0, 1, {0, 0, -3.85f});
  ship.before = Make(0, 1, {0, 0, -9.85f});
  const std::vector<float> positions =
      Sprites({{0, 0, -7}, {0, 0.2f, -9}, {0, 0.4f, -11}, {0, 0, -14}});
  const std::vector<u32> counts = {4, 4, 4, 4};
  const std::vector<MeshPieceSpan> pieces = SplitMeshPieces(positions, counts);
  ASSERT_EQ(pieces.size(), 4u);
  EXPECT_EQ(pieces[2].first, 8u);
  EXPECT_EQ(pieces[2].count, 4u);
  EXPECT_NEAR(pieces[1].centre[1], 0.2f, 1e-5f);
  EXPECT_NEAR(pieces[1].centre[2], -9.0f, 1e-5f);
  EXPECT_NEAR(pieces[1].radius, std::sqrt(0.5f), 1e-5f);

  // The previous frame's puffs, in this frame's view space.
  const std::vector<std::array<float, 3>> before = {
      {0, 0, -13}, {0, 0.2f, -15}, {0, 0.4f, -17}, {0, 0, -14}};
  for (size_t p = 0; p < 3; ++p)
  {
    const auto step = SpriteFollowStep(pieces[p].centre, pieces[p].radius, before, {&ship, 1});
    ASSERT_TRUE(step) << p;
    EXPECT_NEAR((*step)[0], 0.0f, 1e-4f);
    EXPECT_NEAR((*step)[1], 0.0f, 1e-4f);
    EXPECT_NEAR((*step)[2], 6.0f, 1e-4f);
  }
  EXPECT_FALSE(SpriteFollowStep(pieces[3].centre, pieces[3].radius, before, {&ship, 1}));

  // As one, too large for the ship.
  std::array<float, 3> low, high;
  float radius;
  MeshBox(positions, &low, &high, &radius);
  const std::vector<std::array<float, 3>> before_whole = {{0, 0.15f, -14.75f}};
  EXPECT_FALSE(SpriteFollowStep({0, 0.15f, -10.25f}, radius, before_whole, {&ship, 1}));

  // Counts that do not add up, or an empty piece: no pieces.
  EXPECT_TRUE(SplitMeshPieces(positions, std::vector<u32>{4, 4, 4}).empty());
  EXPECT_TRUE(SplitMeshPieces(positions, std::vector<u32>{4, 4, 4, 8}).empty());
  EXPECT_TRUE(SplitMeshPieces(positions, std::vector<u32>{4, 0, 4, 4, 4}).empty());
}

// F-Zero GX's ships in a replay switch to another level of detail as they go away from the camera:
// the new object continues the previous one predicted at its place. The gate: base 3 x 48 units
// per meter, its close reach a sixth of it (24 units here).
TEST(FrameInterpolationLevelOfDetail, ASwitchedShipContinuesThePreviousOne)
{
  const TranslationGate gate{144.0f, 0.25f};
  // The red ship, expected at (-1.4, 3.2, -39.9), drawn at (-1.9, 3.5, -40.8) with other draws; a
  // ship that left far away.
  const std::vector<Affine> before = {Make(10, 1, {-1.39f, 3.22f, -39.87f}),
                                      Make(0, 1, {60, 66, -216})};
  const std::vector<Affine> now = {Make(12, 1, {-1.94f, 3.54f, -40.78f})};
  EXPECT_EQ(PairSwitchedObjects(now, before, gate), std::vector<s32>{0});

  // Two previous objects as near: neither.
  const std::vector<Affine> twins = {Make(10, 1, {-1.0f, 3.2f, -39.9f}),
                                     Make(10, 1, {-2.5f, 3.2f, -39.9f})};
  EXPECT_EQ(PairSwitchedObjects(now, twins, gate), std::vector<s32>{-1});
  // Out of the close reach, turned half a turn, or twice as large: not the same object.
  EXPECT_EQ(PairSwitchedObjects(now, std::vector<Affine>{Make(10, 1, {30, 3.2f, -39.9f})}, gate),
            std::vector<s32>{-1});
  EXPECT_EQ(
      PairSwitchedObjects(now, std::vector<Affine>{Make(190, 1, {-1.4f, 3.2f, -39.9f})}, gate),
      std::vector<s32>{-1});
  EXPECT_EQ(PairSwitchedObjects(now, std::vector<Affine>{Make(10, 2, {-1.4f, 3.2f, -39.9f})}, gate),
            std::vector<s32>{-1});
  // Two new objects nearest to one previous object: neither continues it.
  const std::vector<Affine> two_now = {Make(10, 1, {-1.9f, 3.5f, -40.8f}),
                                       Make(10, 1, {-0.9f, 3.5f, -40.8f})};
  EXPECT_EQ(PairSwitchedObjects(two_now, std::vector<Affine>{before[0]}, gate),
            (std::vector<s32>{-1, -1}));
  // Nothing to pair.
  EXPECT_TRUE(PairSwitchedObjects({}, before, gate).empty());
  EXPECT_EQ(PairSwitchedObjects(now, {}, gate), std::vector<s32>{-1});
}

// Crazy Gadget's lit floor bars: one mesh the game lists anew each frame as the lights cycle. The
// same quads in another order, a few of them changed, are still; a mesh that moved is not.
TEST(FrameInterpolationVertices, TurnedOntoItself)
{
  // Wario World's glowing panel: a square about its centre, with a flame strip around it (two
  // rings of 8 points), turned a quarter turn about its up axis (y) every other frame.
  std::vector<float> panel;
  for (int ring = 0; ring < 2; ++ring)
  {
    for (int k = 0; k < 8; ++k)
    {
      const float angle = static_cast<float>(k) * 45.0f * DEG;
      const float r = (k % 2 == 0 ? 1.5f : 1.5f * std::sqrt(2.0f));
      panel.push_back(r * std::cos(angle));
      panel.push_back(static_cast<float>(ring) * 2.3f);
      panel.push_back(r * std::sin(angle));
    }
  }
  const Affine before = MakeRotY(0.0f, {-3.3f, -0.8f, -14.8f});
  EXPECT_TRUE(TurnedOntoItself(panel, before, MakeRotY(90.0f, {-3.3f, -0.8f, -14.8f})));
  EXPECT_TRUE(TurnedOntoItself(panel, before, MakeRotY(-90.0f, {-3.3f, -0.8f, -14.8f})));
  EXPECT_TRUE(TurnedOntoItself(panel, before, MakeRotY(180.0f, {-3.3f, -0.8f, -14.8f})));
  // A turn that is no symmetry of the square: it turned.
  EXPECT_FALSE(TurnedOntoItself(panel, before, MakeRotY(45.0f, {-3.3f, -0.8f, -14.8f})));
  EXPECT_FALSE(TurnedOntoItself(panel, before, MakeRotY(10.0f, {-3.3f, -0.8f, -14.8f})));
  // A tiny motion within the tolerance (a tyre bobbing): no turn, the rigid blend keeps it smooth.
  EXPECT_FALSE(TurnedOntoItself(panel, before, MakeRotY(0.02f, {-3.3f, -0.8f, -14.8f})));
  EXPECT_FALSE(TurnedOntoItself(panel, before, MakeRotY(0.0f, {-3.3f, -0.8f + 1e-3f, -14.8f})));
  // The quarter turn with a step: it moved.
  EXPECT_FALSE(TurnedOntoItself(panel, before, MakeRotY(90.0f, {-3.2f, -0.8f, -14.8f})));
  // About another axis (z): the flame rings swap places with the square's sides.
  EXPECT_FALSE(TurnedOntoItself(panel, before, Make(90.0f, 1.0f, {-3.3f, -0.8f, -14.8f})));

  // A 2 x 1 rectangle: a half turn is a symmetry, a quarter turn is not.
  const std::vector<float> rectangle = {-1.0f, 0.0f, -0.5f, 1.0f,  0.0f, -0.5f,
                                        1.0f,  0.0f, 0.5f,  -1.0f, 0.0f, 0.5f};
  EXPECT_TRUE(TurnedOntoItself(rectangle, before, MakeRotY(180.0f, {-3.3f, -0.8f, -14.8f})));
  EXPECT_FALSE(TurnedOntoItself(rectangle, before, MakeRotY(90.0f, {-3.3f, -0.8f, -14.8f})));

  // A point, or a non-finite matrix: no.
  const std::vector<float> point = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
  EXPECT_FALSE(TurnedOntoItself(point, before, MakeRotY(90.0f, {-3.3f, -0.8f, -14.8f})));
  Affine broken = before;
  broken[3] = std::numeric_limits<float>::quiet_NaN();
  EXPECT_FALSE(TurnedOntoItself(panel, before, broken));
}

TEST(FrameInterpolationVertices, ReorderedInPlace)
{
  // 32 bars of 4 vertices, 20 units apart.
  std::vector<float> before;
  for (int b = 0; b < 32; ++b)
  {
    for (int v = 0; v < 4; ++v)
    {
      before.push_back(static_cast<float>(b % 8) * 20.0f + (v & 1) * 8.0f);
      before.push_back(static_cast<float>(b / 8) * 20.0f + (v >> 1) * 2.0f);
      before.push_back(-300.0f);
    }
  }
  const auto bar_moved_to = [&before](int shift, int changed) {
    std::vector<float> now(before.size());
    for (int b = 0; b < 32; ++b)
    {
      const int from = (b + shift) % 32;
      for (int k = 0; k < 12; ++k)
        now[b * 12 + k] = before[from * 12 + k];
      if (b < changed)
      {
        for (int v = 0; v < 4; ++v)
          now[b * 12 + v * 3 + 2] = -260.0f;
      }
    }
    return now;
  };
  // Listed from another bar: in place.
  EXPECT_TRUE(ReorderedInPlace(bar_moved_to(3, 0), before, 0.05f));
  // A quarter of the bars elsewhere (lights that came on): still in place.
  EXPECT_TRUE(ReorderedInPlace(bar_moved_to(3, 8), before, 0.05f));
  // Unchanged: nothing moved.
  EXPECT_FALSE(ReorderedInPlace(before, before, 0.05f));
  // The whole mesh moved by 0.3: a motion.
  std::vector<float> moved = before;
  for (size_t i = 0; i < moved.size(); i += 3)
    moved[i] += 0.3f;
  EXPECT_FALSE(ReorderedInPlace(moved, before, 0.05f));
}
