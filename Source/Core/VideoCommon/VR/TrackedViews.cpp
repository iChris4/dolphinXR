// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoCommon/VR/TrackedViews.h"

#ifdef ENABLE_VR

#include "VideoCommon/VR/VRPanelMath.h"

namespace VR
{
bool TrackedViews::Update(const XrView* views, uint32_t count, XrViewStateFlags flags)
{
  if (count < m_views.size())
    return false;

  for (size_t eye = 0; eye < m_views.size(); ++eye)
  {
    const XrFovf& fov = views[eye].fov;
    if (fov.angleRight > fov.angleLeft && fov.angleUp > fov.angleDown)
      m_views[eye].fov = fov;
  }

  if ((flags & XR_VIEW_STATE_ORIENTATION_VALID_BIT) == 0)
    return false;
  m_has_orientation = true;

  if ((flags & XR_VIEW_STATE_POSITION_VALID_BIT) != 0)
  {
    const XrVector3f& left = views[0].pose.position;
    const XrVector3f& right = views[1].pose.position;
    m_center = {0.5f * (left.x + right.x), 0.5f * (left.y + right.y), 0.5f * (left.z + right.z)};
    for (size_t eye = 0; eye < m_views.size(); ++eye)
    {
      const XrPosef& pose = views[eye].pose;
      m_views[eye].pose = pose;
      m_eye_offsets[eye] =
          PanelMath::RotateVector(PanelMath::Conjugate(pose.orientation),
                                  {pose.position.x - m_center.x, pose.position.y - m_center.y,
                                   pose.position.z - m_center.z});
    }
    return true;
  }

  for (size_t eye = 0; eye < m_views.size(); ++eye)
  {
    const XrQuaternionf& orientation = views[eye].pose.orientation;
    const XrVector3f offset = PanelMath::RotateVector(orientation, m_eye_offsets[eye]);
    m_views[eye].pose = {orientation,
                         {m_center.x + offset.x, m_center.y + offset.y, m_center.z + offset.z}};
  }
  return false;
}
}  // namespace VR

#endif  // ENABLE_VR
