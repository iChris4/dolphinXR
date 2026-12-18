// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#ifdef ENABLE_VR

#include <array>
#include <cstdint>

#include <openxr/openxr.h>

namespace VR
{
// Per-eye pose and field-of-view returned by xrLocateViews.
struct XREyeView
{
  XrPosef pose;
  XrFovf fov;
};

// The eye views of the last tracked headset pose. xrLocateViews defines the views' orientations
// only with XR_VIEW_STATE_ORIENTATION_VALID_BIT and their positions only with
// XR_VIEW_STATE_POSITION_VALID_BIT. Both are missing while the headset is not tracked (tracking
// lost or not found yet), and the views then hold whatever the runtime left in them: the scene was
// drawn from that pose, and a recenter took its home position from it.
class TrackedViews final
{
public:
  // Takes one xrLocateViews result of `count` views. Without a valid orientation the views keep
  // their last tracked poses. With an orientation but no position, the eyes turn with the new
  // orientation around their last tracked centre, at their last offsets from it (before any
  // tracked position: around the origin, 64 mm apart). A field of view is taken when it is not
  // empty. Returns whether the result had a valid orientation and position.
  bool Update(const XrView* views, uint32_t count, XrViewStateFlags flags);

  const std::array<XREyeView, 2>& GetViews() const { return m_views; }

  // Until the first valid orientation, the views' orientations are zero: no pose.
  bool HasOrientation() const { return m_has_orientation; }

private:
  std::array<XREyeView, 2> m_views{};
  XrVector3f m_center{};
  // Each eye's position from the centre, in the eye's own frame.
  std::array<XrVector3f, 2> m_eye_offsets{{{-0.032f, 0.0f, 0.0f}, {0.032f, 0.0f, 0.0f}}};
  bool m_has_orientation = false;
};
}  // namespace VR

#endif  // ENABLE_VR
