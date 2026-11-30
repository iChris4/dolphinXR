// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoCommon/VR/XFBFrameTracker.h"

namespace VR
{
XFBCopyVerdict XFBFrameTracker::OnCopy(u32 address, bool leaves_color)
{
  XFBCopyVerdict verdict;
  if (m_run == 0 || address != m_address)
  {
    if (m_run != 0)
    {
      // The frame before is over: its copies are known.
      m_last_runs[0] = m_last_runs[1];
      m_last_runs[1] = m_run;
      verdict.previous_unfinished = m_last_intermediate;
    }
    m_address = address;
    m_run = 0;
  }
  ++m_run;
  const u32 expected = m_last_runs[0] == m_last_runs[1] ? m_last_runs[1] : 0;
  verdict.ends_frame = !(leaves_color && expected >= 2 && m_run < expected);
  m_last_intermediate = !verdict.ends_frame;
  return verdict;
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
