// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <memory>

namespace VR
{
// The host window the game is drawn into (WindowSystemInfo::render_surface: an HWND on Windows),
// recorded when the video backend starts and when the window changes.
void SetRenderSurface(void* surface);
void* GetRenderSurface();

// The refresh rate the host reports for the screen the game is on (Hz, 0 when unknown), for the
// systems where DisplayRefresh cannot read the display's own.
void SetHostRefreshRate(double hz);
double GetHostRefreshRate();

// The exact refresh rate of the monitor a window is on (Windows: the display configuration's
// rational rate, 119.88 Hz and not the 119 or 120 of a display mode's whole hertz). With a
// variable refresh rate (G-SYNC, FreeSync) it is the monitor's highest. Elsewhere it is unknown.
class DisplayRefresh
{
public:
  DisplayRefresh();
  ~DisplayRefresh();
  DisplayRefresh(const DisplayRefresh&) = delete;
  DisplayRefresh& operator=(const DisplayRefresh&) = delete;

  // Hz, 0 when unknown. It follows the window to another monitor; call it now and then.
  double Get(void* window);

private:
  struct Impl;
  std::unique_ptr<Impl> m_impl;
};
}  // namespace VR
