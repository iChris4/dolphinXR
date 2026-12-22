// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#ifdef ENABLE_VR

#include <algorithm>
#include <cmath>
#include <optional>

#include <openxr/openxr.h>

#include "Common/VR/OpenXRInputState.h"

// Math for flat panels placed in the OpenXR reference space (the flat-screen game panel, the
// in-game VR menu, the controller-mapper quad): yaw-only placement in front of the head,
// headings without roll for panels moved by hand, and controller-ray hits.
namespace VR::PanelMath
{
inline XrVector3f RotateVector(const XrQuaternionf& q, const XrVector3f& v)
{
  const XrVector3f uv{q.y * v.z - q.z * v.y, q.z * v.x - q.x * v.z, q.x * v.y - q.y * v.x};
  const XrVector3f uuv{q.y * uv.z - q.z * uv.y, q.z * uv.x - q.x * uv.z,
                       q.x * uv.y - q.y * uv.x};
  return {v.x + 2.0f * (q.w * uv.x + uuv.x), v.y + 2.0f * (q.w * uv.y + uuv.y),
          v.z + 2.0f * (q.w * uv.z + uuv.z)};
}

inline XrQuaternionf Conjugate(const XrQuaternionf& q)
{
  return {-q.x, -q.y, -q.z, q.w};
}

// The rotation `a` after `b`.
inline XrQuaternionf Multiply(const XrQuaternionf& a, const XrQuaternionf& b)
{
  const float x = a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y;
  const float y = a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x;
  const float z = a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w;
  const float w = a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z;
  return {x, y, z, w};
}

// Rotates `v` by `yaw` radians about +Y.
inline XrVector3f RotateYaw(const XrVector3f& v, float yaw)
{
  const float c = std::cos(yaw);
  const float s = std::sin(yaw);
  return {v.x * c + v.z * s, v.y, -v.x * s + v.z * c};
}

inline bool IsValidOrientation(const XrQuaternionf& q)
{
  return q.x != 0.0f || q.y != 0.0f || q.z != 0.0f || q.w != 0.0f;
}

inline XrPosef ToXrPose(const Common::VR::OpenXRPoseState& pose)
{
  return {{pose.orientation[0], pose.orientation[1], pose.orientation[2], pose.orientation[3]},
          {pose.position[0], pose.position[1], pose.position[2]}};
}

// Heading of an orientation about +Y (0 = looking down -Z), ignoring pitch and roll.
inline float YawOf(const XrQuaternionf& q)
{
  return std::atan2(2.0f * (q.x * q.z + q.w * q.y), 1.0f - 2.0f * (q.x * q.x + q.y * q.y));
}

// Where a yaw-only panel is anchored: the head center and heading when it was placed.
struct YawAnchor
{
  XrVector3f center{};
  float yaw = 0.0f;
};

// Anchor from the two eye poses. Returns nullopt while the runtime has no valid head pose.
inline std::optional<YawAnchor> HeadYawAnchor(const XrPosef& left_eye, const XrPosef& right_eye)
{
  if (!IsValidOrientation(left_eye.orientation))
    return std::nullopt;
  const XrVector3f& p0 = left_eye.position;
  const XrVector3f& p1 = right_eye.position;
  return YawAnchor{{0.5f * (p0.x + p1.x), 0.5f * (p0.y + p1.y), 0.5f * (p0.z + p1.z)},
                   YawOf(left_eye.orientation)};
}

// Upright panel `distance` meters in front of the anchor along its heading, facing the anchor,
// raised by `y_offset` meters. `pitch` radians turns it up around the anchor (down when
// negative), tilted to keep facing it; level at 0.
inline XrPosef PoseInFront(const YawAnchor& anchor, float distance, float y_offset = 0.0f,
                           float pitch = 0.0f)
{
  // The heading's yaw about +Y after the pitch about +X.
  const float sy = std::sin(anchor.yaw * 0.5f), cy = std::cos(anchor.yaw * 0.5f);
  const float sx = std::sin(pitch * 0.5f), cx = std::cos(pitch * 0.5f);
  const float forward = distance * std::cos(pitch);
  XrPosef pose{};
  pose.orientation = {cy * sx, sy * cx, -sy * sx, cy * cx};
  pose.position = {anchor.center.x - std::sin(anchor.yaw) * forward,
                   anchor.center.y + y_offset + distance * std::sin(pitch),
                   anchor.center.z - std::cos(anchor.yaw) * forward};
  return pose;
}

// Whether a panel placed `distance` meters in front of the head is now far to its side, behind it,
// or much nearer or farther, for a panel nobody used yet: the headset may have lain on a desk when
// the panel was placed.
inline bool IsAstray(const YawAnchor& head, const XrVector3f& panel, float distance)
{
  const XrVector3f offset{panel.x - head.center.x, panel.y - head.center.y,
                          panel.z - head.center.z};
  // In the head's axes: +X to its right, -Z ahead.
  const XrVector3f local = RotateYaw(offset, -head.yaw);
  constexpr float MAX_ANGLE = 0.8f;
  return std::abs(std::atan2(local.x, -local.z)) > MAX_ANGLE ||
         std::abs(std::hypot(local.x, local.z) - distance) > 0.6f || std::abs(local.y) > 0.6f;
}

// Which way a panel faces, without roll: its +Z axis is turned `yaw` about +Y (0 = toward +Z,
// as YawOf) and raised `pitch` above the horizon (positive = facing up, leaning back).
struct Heading
{
  float yaw = 0.0f;
  float pitch = 0.0f;
};

inline XrQuaternionf HeadingOrientation(const Heading& heading)
{
  // Yaw about +Y after a tilt of -pitch about +X.
  const float sy = std::sin(heading.yaw * 0.5f);
  const float cy = std::cos(heading.yaw * 0.5f);
  const float sx = std::sin(-heading.pitch * 0.5f);
  const float cx = std::cos(-heading.pitch * 0.5f);
  return {cy * sx, sy * cx, -sy * sx, cy * cx};
}

// The heading of an orientation without roll (as HeadingOrientation makes).
inline Heading HeadingOf(const XrQuaternionf& q)
{
  const XrVector3f normal = RotateVector(q, {0.0f, 0.0f, 1.0f});
  return {std::atan2(normal.x, normal.z), std::asin(std::clamp(normal.y, -1.0f, 1.0f))};
}

// The heading from `from` toward `to`. Returns nullopt when `to` is nearly straight above or
// below, where the yaw is undefined.
inline std::optional<Heading> HeadingToward(const XrVector3f& from, const XrVector3f& to)
{
  const XrVector3f v{to.x - from.x, to.y - from.y, to.z - from.z};
  const float horizontal = std::sqrt(v.x * v.x + v.z * v.z);
  if (horizontal < 1e-3f || horizontal < 0.05f * std::abs(v.y))
    return std::nullopt;
  return Heading{std::atan2(v.x, v.z), std::atan2(v.y, horizontal)};
}

// A placement relative to a YawAnchor: the anchor's head center and heading are its origin and
// -Z, so the same placement under another anchor stays where it was relative to the head.
struct AnchoredPose
{
  XrVector3f position{};
  Heading heading;
};

inline AnchoredPose ToAnchorFrame(const YawAnchor& anchor, const XrVector3f& position,
                                  const Heading& heading)
{
  const XrVector3f offset{position.x - anchor.center.x, position.y - anchor.center.y,
                          position.z - anchor.center.z};
  return {RotateYaw(offset, -anchor.yaw), {heading.yaw - anchor.yaw, heading.pitch}};
}

inline XrPosef FromAnchorFrame(const YawAnchor& anchor, const AnchoredPose& placement)
{
  const XrVector3f offset = RotateYaw(placement.position, anchor.yaw);
  return {HeadingOrientation({placement.heading.yaw + anchor.yaw, placement.heading.pitch}),
          {anchor.center.x + offset.x, anchor.center.y + offset.y, anchor.center.z + offset.z}};
}

struct QuadHit
{
  // Hit point in the quad's local frame, meters from its center (+x right, +y up).
  float x = 0.0f;
  float y = 0.0f;
  // Perpendicular distance from the ray origin to the quad plane, positive in front of the
  // quad's visible (+Z) side. Unlike the ray length it does not change as the ray rotates.
  float plane_distance = 0.0f;
};

// Intersection of a pose's forward ray (-Z) with the plane of a quad at `quad_pose`. The quad's
// extents are not checked; callers compare x/y against their own half sizes.
inline std::optional<QuadHit> IntersectRayQuad(const XrPosef& ray_pose, const XrPosef& quad_pose)
{
  const XrQuaternionf to_local = Conjugate(quad_pose.orientation);
  const XrVector3f origin = RotateVector(
      to_local, {ray_pose.position.x - quad_pose.position.x,
                 ray_pose.position.y - quad_pose.position.y,
                 ray_pose.position.z - quad_pose.position.z});
  const XrVector3f direction =
      RotateVector(to_local, RotateVector(ray_pose.orientation, {0.0f, 0.0f, -1.0f}));
  if (std::abs(direction.z) < 1e-6f)
    return std::nullopt;
  const float t = -origin.z / direction.z;
  if (t <= 0.0f)
    return std::nullopt;
  return QuadHit{origin.x + t * direction.x, origin.y + t * direction.y, origin.z};
}
}  // namespace VR::PanelMath

#endif  // ENABLE_VR
