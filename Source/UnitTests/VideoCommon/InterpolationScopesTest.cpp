// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// VR frame interpolation's object scopes (VideoCommon/VR/InterpolationScopes): the markers a VR
// patch sends into the GPU's command stream, and how they nest.

#include <gtest/gtest.h>

#include <array>
#include <bit>
#include <limits>
#include <optional>
#include <vector>

#include "VideoCommon/VR/InterpolationScopes.h"

using namespace VR::InterpolationScopes;

namespace
{
u32 KindWord(Kind kind, u16 part, bool point = false)
{
  return (static_cast<u32>(kind) << 24) | part | (point ? 0x80000000u : 0);
}

Marker Begin(u32 id, u16 part = 0, u32 owner = 0, Kind kind = Kind::Object)
{
  Marker m;
  m.scope = {kind, part, id, owner};
  return m;
}

Marker End()
{
  return {};
}
}  // namespace

TEST(InterpolationScopes, DecodesAScope)
{
  const std::array<u32, 4> words = {MARKER_MAGIC, KindWord(Kind::Object, 5), 0x80C5D520,
                                    0x80C40000};
  const std::optional<Marker> m = DecodeMarker(words);
  ASSERT_TRUE(m);
  EXPECT_EQ(m->scope.kind, Kind::Object);
  EXPECT_EQ(m->scope.part, 5);
  EXPECT_EQ(m->scope.id, 0x80C5D520u);
  EXPECT_EQ(m->scope.owner, 0x80C40000u);
  EXPECT_FALSE(m->point);
}

TEST(InterpolationScopes, DecodesAPoint)
{
  const std::array<u32, 7> words = {MARKER_MAGIC,
                                    KindWord(Kind::Anchor, 2, true),
                                    0x80D00000,
                                    0x80C40000,
                                    std::bit_cast<u32>(1.5f),
                                    std::bit_cast<u32>(-20.0f),
                                    std::bit_cast<u32>(300.25f)};
  const std::optional<Marker> m = DecodeMarker(words);
  ASSERT_TRUE(m);
  EXPECT_EQ(m->scope.kind, Kind::Anchor);
  ASSERT_TRUE(m->point);
  EXPECT_EQ((*m->point)[0], 1.5f);
  EXPECT_EQ((*m->point)[1], -20.0f);
  EXPECT_EQ((*m->point)[2], 300.25f);
}

TEST(InterpolationScopes, DecodesAnEnd)
{
  const std::array<u32, 2> words = {MARKER_MAGIC, 0};
  const std::optional<Marker> m = DecodeMarker(words);
  ASSERT_TRUE(m);
  EXPECT_EQ(m->scope.kind, Kind::None);
}

TEST(InterpolationScopes, RefusesWhatIsNotAMarker)
{
  // A game's own data at that address: no magic.
  const std::array<u32, 4> no_magic = {0x3F800000, KindWord(Kind::Object, 0), 1, 0};
  EXPECT_FALSE(DecodeMarker(no_magic));
  // An unknown kind.
  const std::array<u32, 4> unknown = {MARKER_MAGIC, 0x07000000, 1, 0};
  EXPECT_FALSE(DecodeMarker(unknown));
  // A scope without its id and owner, a point without its numbers.
  const std::array<u32, 2> short_scope = {MARKER_MAGIC, KindWord(Kind::Object, 0)};
  EXPECT_FALSE(DecodeMarker(short_scope));
  const std::array<u32, 4> short_point = {MARKER_MAGIC, KindWord(Kind::Player, 0, true), 1, 0};
  EXPECT_FALSE(DecodeMarker(short_point));
  const std::array<u32, 1> magic_only = {MARKER_MAGIC};
  EXPECT_FALSE(DecodeMarker(magic_only));
  // A point that is not finite.
  const std::array<u32, 7> nan_point = {MARKER_MAGIC,
                                        KindWord(Kind::Player, 0, true),
                                        1,
                                        0,
                                        std::bit_cast<u32>(std::numeric_limits<float>::quiet_NaN()),
                                        0,
                                        0};
  EXPECT_FALSE(DecodeMarker(nan_point));
}

TEST(InterpolationScopes, ScopesNest)
{
  Tracker t;
  EXPECT_EQ(t.Current().kind, Kind::None);
  t.Apply(Begin(0x100, 0, 0, Kind::Player));
  EXPECT_EQ(t.Current().id, 0x100u);
  // A shield the character's displayer draws.
  t.Apply(Begin(0x200, 1, 0x100, Kind::Anchor));
  EXPECT_EQ(t.Current().id, 0x200u);
  EXPECT_EQ(t.Current().owner, 0x100u);
  t.Apply(End());
  EXPECT_EQ(t.Current().id, 0x100u);
  t.Apply(End());
  EXPECT_EQ(t.Current().kind, Kind::None);
  EXPECT_EQ(t.TakeUnbalanced(), 0u);
}

TEST(InterpolationScopes, KeepsPointsUntilTaken)
{
  Tracker t;
  Marker m = Begin(0x100, 0, 0, Kind::Player);
  m.point = std::array<float, 3>{1, 2, 3};
  t.Apply(m);
  t.Apply(End());
  t.Apply(Begin(0x300));
  t.Apply(End());
  const std::vector<Point> points = t.TakePoints();
  ASSERT_EQ(points.size(), 1u);
  EXPECT_EQ(points[0].scope.id, 0x100u);
  EXPECT_EQ(points[0].position[2], 3.0f);
  EXPECT_TRUE(t.TakePoints().empty());
}

TEST(InterpolationScopes, CountsWhatDoesNotNest)
{
  Tracker t;
  // An end with no scope open (the stream started in the middle of one).
  t.Apply(End());
  EXPECT_EQ(t.Current().kind, Kind::None);
  EXPECT_EQ(t.TakeUnbalanced(), 1u);

  // Ends lost: the innermost scope is replaced past MAX_DEPTH.
  for (u32 i = 0; i < MAX_DEPTH + 2; ++i)
    t.Apply(Begin(i + 1));
  EXPECT_EQ(t.Current().id, MAX_DEPTH + 2);
  EXPECT_EQ(t.TakeUnbalanced(), 2u);

  // The frame ends with scopes open: they are closed.
  t.EndFrame();
  EXPECT_EQ(t.Current().kind, Kind::None);
  EXPECT_EQ(t.TakeUnbalanced(), MAX_DEPTH);
  t.Apply(Begin(7));
  EXPECT_EQ(t.Current().id, 7u);
  t.Apply(End());
  t.EndFrame();
  EXPECT_EQ(t.TakeUnbalanced(), 0u);
}

TEST(InterpolationScopes, ResetForgetsTheStream)
{
  Tracker t;
  Marker m = Begin(0x100);
  m.point = std::array<float, 3>{0, 0, 0};
  t.Apply(m);
  t.Apply(End());
  t.Apply(End());
  t.Apply(Begin(0x200));
  t.Reset();
  EXPECT_EQ(t.Current().kind, Kind::None);
  EXPECT_TRUE(t.TakePoints().empty());
  EXPECT_EQ(t.TakeUnbalanced(), 0u);
}

// An effect that copies the character's point into its work as it draws (Sonic Adventure 2's
// invincibility stars): the point comes with the end of its scope.
TEST(InterpolationScopes, EndsCarryTheirScopesPoint)
{
  const std::array<u32, 7> words = {MARKER_MAGIC,
                                    0x80000000u,
                                    0,
                                    0,
                                    std::bit_cast<u32>(4.0f),
                                    std::bit_cast<u32>(-5.0f),
                                    std::bit_cast<u32>(6.0f)};
  const std::optional<Marker> end = DecodeMarker(words);
  ASSERT_TRUE(end);
  EXPECT_EQ(end->scope.kind, Kind::None);
  ASSERT_TRUE(end->point);

  Tracker t;
  t.Apply(Begin(0x100, 7, 0x50, Kind::Anchor));
  t.Apply(*end);
  EXPECT_EQ(t.Current().kind, Kind::None);
  const std::vector<Point> points = t.TakePoints();
  ASSERT_EQ(points.size(), 1u);
  EXPECT_EQ(points[0].scope.id, 0x100u);
  EXPECT_EQ(points[0].scope.part, 7);
  EXPECT_EQ(points[0].position[1], -5.0f);
  // Without a scope open: counted, no point.
  t.Apply(*end);
  EXPECT_TRUE(t.TakePoints().empty());
  EXPECT_EQ(t.TakeUnbalanced(), 1u);
}
