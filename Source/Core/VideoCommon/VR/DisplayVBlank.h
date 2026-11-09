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
// systems where DisplayVBlank cannot wait for the display itself.
void SetHostRefreshRate(double hz);
double GetHostRefreshRate();

// Waits for the vertical blank of the monitor a window is on (Windows: the DXGI output's
// WaitForVBlank). Elsewhere there is no monitor to wait on, and the caller keeps a timer.
class DisplayVBlank
{
public:
  DisplayVBlank();
  ~DisplayVBlank();
  DisplayVBlank(const DisplayVBlank&) = delete;
  DisplayVBlank& operator=(const DisplayVBlank&) = delete;

  // Follows the monitor `window` is on (call it again now and then: the window can move to
  // another monitor). False when there is no monitor to wait on.
  bool Track(void* window);
  // Blocks until the monitor's next vertical blank. False when it cannot.
  bool Wait();

private:
  struct Impl;
  std::unique_ptr<Impl> m_impl;
};
}  // namespace VR
