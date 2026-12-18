// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <cmath>

#include <gtest/gtest.h>

#include "VideoCommon/VR/TrackedViews.h"

namespace
{
constexpr XrViewStateFlags ORIENTATION = XR_VIEW_STATE_ORIENTATION_VALID_BIT;
constexpr XrViewStateFlags POSITION = XR_VIEW_STATE_POSITION_VALID_BIT;

// A quarter turn about +Y (to the left).
constexpr XrQuaternionf TURNED{0.0f, 0.70710678f, 0.0f, 0.70710678f};
constexpr XrQuaternionf FORWARD{0.0f, 0.0f, 0.0f, 1.0f};
constexpr XrFovf FOV{-0.8f, 0.8f, 0.75f, -0.75f};

std::array<XrView, 2> Views(const XrQuaternionf& orientation, const XrVector3f& left,
                            const XrVector3f& right, const XrFovf& fov = FOV)
{
  std::array<XrView, 2> views{{{XR_TYPE_VIEW}, {XR_TYPE_VIEW}}};
  views[0].pose = {orientation, left};
  views[1].pose = {orientation, right};
  views[0].fov = fov;
  views[1].fov = fov;
  return views;
}

void ExpectPosition(const XrVector3f& actual, float x, float y, float z)
{
  EXPECT_NEAR(actual.x, x, 1e-5f);
  EXPECT_NEAR(actual.y, y, 1e-5f);
  EXPECT_NEAR(actual.z, z, 1e-5f);
}
}  // namespace

TEST(TrackedViews, TakesTrackedViews)
{
  VR::TrackedViews tracked;
  EXPECT_FALSE(tracked.HasOrientation());
  const auto views = Views(FORWARD, {-0.03f, 1.6f, 0.2f}, {0.03f, 1.6f, 0.2f});
  EXPECT_TRUE(tracked.Update(views.data(), 2, ORIENTATION | POSITION));
  EXPECT_TRUE(tracked.HasOrientation());
  ExpectPosition(tracked.GetViews()[0].pose.position, -0.03f, 1.6f, 0.2f);
  ExpectPosition(tracked.GetViews()[1].pose.position, 0.03f, 1.6f, 0.2f);
  EXPECT_EQ(tracked.GetViews()[1].fov.angleRight, FOV.angleRight);
}

TEST(TrackedViews, KeepsThePoseWithoutAnOrientation)
{
  VR::TrackedViews tracked;
  const auto views = Views(FORWARD, {-0.03f, 1.6f, 0.2f}, {0.03f, 1.6f, 0.2f});
  tracked.Update(views.data(), 2, ORIENTATION | POSITION);

  // What a runtime leaves in the views of an untracked headset.
  const auto lost = Views({0.0f, 0.0f, 0.0f, 0.0f}, {}, {});
  EXPECT_FALSE(tracked.Update(lost.data(), 2, 0));
  EXPECT_EQ(tracked.GetViews()[0].pose.orientation.w, 1.0f);
  ExpectPosition(tracked.GetViews()[0].pose.position, -0.03f, 1.6f, 0.2f);
  ExpectPosition(tracked.GetViews()[1].pose.position, 0.03f, 1.6f, 0.2f);
}

TEST(TrackedViews, TurnsAroundTheLastPositionWithoutOne)
{
  VR::TrackedViews tracked;
  const auto views = Views(FORWARD, {-0.03f, 1.6f, 0.2f}, {0.03f, 1.6f, 0.2f});
  tracked.Update(views.data(), 2, ORIENTATION | POSITION);

  // Turned a quarter to the left: the left eye moves behind the head's centre (+Z), the right
  // one in front of it.
  const auto turned = Views(TURNED, {5.0f, 5.0f, 5.0f}, {5.0f, 5.0f, 5.0f});
  EXPECT_FALSE(tracked.Update(turned.data(), 2, ORIENTATION));
  EXPECT_NEAR(tracked.GetViews()[0].pose.orientation.y, TURNED.y, 1e-6f);
  ExpectPosition(tracked.GetViews()[0].pose.position, 0.0f, 1.6f, 0.23f);
  ExpectPosition(tracked.GetViews()[1].pose.position, 0.0f, 1.6f, 0.17f);
}

TEST(TrackedViews, TurnsAroundTheOriginBeforeAnyPosition)
{
  VR::TrackedViews tracked;
  const auto views = Views(FORWARD, {9.0f, 9.0f, 9.0f}, {9.0f, 9.0f, 9.0f});
  EXPECT_FALSE(tracked.Update(views.data(), 2, ORIENTATION));
  EXPECT_TRUE(tracked.HasOrientation());
  ExpectPosition(tracked.GetViews()[0].pose.position, -0.032f, 0.0f, 0.0f);
  ExpectPosition(tracked.GetViews()[1].pose.position, 0.032f, 0.0f, 0.0f);
}

TEST(TrackedViews, KeepsTheFieldOfViewWhenEmpty)
{
  VR::TrackedViews tracked;
  const auto views = Views(FORWARD, {-0.03f, 1.6f, 0.2f}, {0.03f, 1.6f, 0.2f});
  tracked.Update(views.data(), 2, ORIENTATION | POSITION);
  const auto empty = Views(FORWARD, {-0.03f, 1.6f, 0.2f}, {0.03f, 1.6f, 0.2f}, XrFovf{});
  tracked.Update(empty.data(), 2, ORIENTATION | POSITION);
  EXPECT_EQ(tracked.GetViews()[0].fov.angleUp, FOV.angleUp);
}

TEST(TrackedViews, IgnoresASingleView)
{
  VR::TrackedViews tracked;
  const auto views = Views(FORWARD, {-0.03f, 1.6f, 0.2f}, {0.03f, 1.6f, 0.2f});
  EXPECT_FALSE(tracked.Update(views.data(), 1, ORIENTATION | POSITION));
  EXPECT_FALSE(tracked.HasOrientation());
}
