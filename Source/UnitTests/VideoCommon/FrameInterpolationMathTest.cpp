// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// VR frame interpolation's pure part (VideoCommon/VR/FrameInterpolationMath): blending a draw's
// transform between two game frames, pairing the draws of two frames, and the playback clock.

#include <gtest/gtest.h>

#include <array>
#include <cmath>
#include <limits>
#include <optional>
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

TEST(FrameInterpolationMatch, SameDrawsPairByIdentity)
{
  const std::vector<MatchEntry> previous = {Entry(1, 10, 100, Make(0, 1, {0, 0, -5})),
                                            Entry(2, 20, 200, Make(0, 1, {3, 0, -5}))};
  const std::vector<MatchEntry> current = {Entry(2, 20, 200, Make(0, 1, {3, 1, -5})),
                                           Entry(1, 10, 100, Make(0, 1, {0, 1, -5})),
                                           Entry(3, 30, 300, Make(0, 1, {0, 0, 0}))};
  MatchStats stats;
  const std::vector<s32> match = MatchFrames(previous, current, {}, &stats);
  EXPECT_EQ(match, (std::vector<s32>{1, 0, -1}));
  EXPECT_EQ(stats.matched, 2u);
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

TEST(FrameInterpolationClock, SteadyFramesBlendOverOnePeriod)
{
  PlaybackClock clock;
  u64 t = 1'000'000;
  clock.OnSeal(t, false);
  EXPECT_EQ(clock.GetWeight(t + 5000), 1.0f);  // no previous frame
  for (int i = 0; i < 30; ++i)
  {
    t += 16667;
    clock.OnSeal(t, true);
  }
  EXPECT_NEAR(clock.GetPeriodUs(), 16667.0, 50.0);
  const u64 b = clock.GetBoundaryUs();
  EXPECT_FLOAT_EQ(clock.GetWeight(b), 0.0f);
  EXPECT_NEAR(clock.GetWeight(b + 8333), 0.5f, 0.01f);
  EXPECT_FLOAT_EQ(clock.GetWeight(b + 40000), 1.0f);  // never extrapolated
  EXPECT_FLOAT_EQ(clock.GetWeight(b - 3000), 0.0f);
}

TEST(FrameInterpolationClock, EachBlendStartsAtItsSeal)
{
  PlaybackClock clock;
  u64 t = 1'000'000;
  clock.OnSeal(t, false);
  for (int i = 0; i < 30; ++i)
  {
    t += 16667;
    clock.OnSeal(t, true);
  }
  // Seal jitter: a late seal starts its blend from the previous frame, where the last blend
  // ended, instead of jumping ahead.
  const u64 late = t + 16667 + 3000;
  clock.OnSeal(late, true);
  EXPECT_EQ(clock.GetBoundaryUs(), late);
  EXPECT_FLOAT_EQ(clock.GetWeight(late), 0.0f);
  // Jitter does not move the period much.
  EXPECT_NEAR(clock.GetPeriodUs(), 16667.0, 300.0);
  // A cut (not continuous) shows the frame at once.
  clock.OnSeal(late + 16667, false);
  EXPECT_FLOAT_EQ(clock.GetWeight(late + 16667 + 1000), 1.0f);
}

TEST(FrameInterpolationClock, ThirtyFpsGames)
{
  PlaybackClock clock;
  u64 t = 1'000'000;
  clock.OnSeal(t, false);
  for (int i = 0; i < 60; ++i)
  {
    t += 33333;
    clock.OnSeal(t, true);
  }
  EXPECT_NEAR(clock.GetPeriodUs(), 33333.0, 500.0);
  EXPECT_NEAR(clock.GetWeight(clock.GetBoundaryUs() + 16667), 0.5f, 0.02f);
}
