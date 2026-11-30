// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoCommon/VR/XFBFrameTracker.h"

#include <algorithm>

namespace VR
{
bool XFBFrameTracker::OnCopy(bool leaves_color)
{
  if (!leaves_color)
  {
    m_last_runs = {m_last_runs[1], m_run};
    m_run = 0;
    return true;
  }
  // (Counted one past the limit: a game that never clears the colour.)
  m_run = std::min(m_run + 1, MAX_INTERMEDIATE + 1);
  const u32 expected = std::min(m_last_runs[0], m_last_runs[1]);
  return expected > MAX_INTERMEDIATE || m_run > expected;
}

void XFBFrameTracker::Reset()
{
  *this = {};
}

XFBFrameTracker& GetXFBFrameTracker()
{
  static XFBFrameTracker s_tracker;
  return s_tracker;
}
}  // namespace VR
