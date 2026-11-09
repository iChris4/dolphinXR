// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoCommon/VR/DisplayRefresh.h"

#include <atomic>

#ifdef _WIN32
#include <cwchar>
#include <vector>

#include <Windows.h>

#include "Common/Timer.h"
#endif

namespace VR
{
namespace
{
std::atomic<void*> s_render_surface{nullptr};
std::atomic<double> s_host_refresh_rate{0.0};
}  // namespace

void SetRenderSurface(void* surface)
{
  s_render_surface.store(surface, std::memory_order_release);
}

void* GetRenderSurface()
{
  return s_render_surface.load(std::memory_order_acquire);
}

void SetHostRefreshRate(double hz)
{
  s_host_refresh_rate.store(hz > 0.0 ? hz : 0.0, std::memory_order_relaxed);
}

double GetHostRefreshRate()
{
  return s_host_refresh_rate.load(std::memory_order_relaxed);
}

#ifdef _WIN32

namespace
{
// The refresh rate of the active display path that shows this monitor (its GDI device name).
double QueryRefreshRate(HMONITOR monitor)
{
  MONITORINFOEXW info{};
  info.cbSize = sizeof(info);
  if (!GetMonitorInfoW(monitor, &info))
    return 0.0;
  UINT32 path_count = 0, mode_count = 0;
  if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &path_count, &mode_count) != ERROR_SUCCESS)
  {
    return 0.0;
  }
  std::vector<DISPLAYCONFIG_PATH_INFO> paths(path_count);
  std::vector<DISPLAYCONFIG_MODE_INFO> modes(mode_count);
  if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &path_count, paths.data(), &mode_count,
                         modes.data(), nullptr) != ERROR_SUCCESS)
  {
    return 0.0;
  }
  for (UINT32 i = 0; i < path_count; ++i)
  {
    DISPLAYCONFIG_SOURCE_DEVICE_NAME source{};
    source.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
    source.header.size = sizeof(source);
    source.header.adapterId = paths[i].sourceInfo.adapterId;
    source.header.id = paths[i].sourceInfo.id;
    if (DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS ||
        std::wcscmp(source.viewGdiDeviceName, info.szDevice) != 0)
    {
      continue;
    }
    const DISPLAYCONFIG_RATIONAL& rate = paths[i].targetInfo.refreshRate;
    if (rate.Numerator != 0 && rate.Denominator != 0)
      return static_cast<double>(rate.Numerator) / static_cast<double>(rate.Denominator);
  }
  return 0.0;
}
}  // namespace

struct DisplayRefresh::Impl
{
  HMONITOR monitor = nullptr;
  double hz = 0.0;
  u64 queried_us = 0;
};

DisplayRefresh::DisplayRefresh() : m_impl(std::make_unique<Impl>())
{
}

DisplayRefresh::~DisplayRefresh() = default;

double DisplayRefresh::Get(void* window)
{
  const HWND hwnd = static_cast<HWND>(window);
  if (!hwnd || !IsWindow(hwnd))
    return 0.0;
  const HMONITOR monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
  const u64 now = Common::Timer::NowUs();
  // Another monitor, or a while since the last query (the user can change the display's mode).
  if (monitor != m_impl->monitor || now - m_impl->queried_us >= 2'000'000)
  {
    m_impl->monitor = monitor;
    m_impl->queried_us = now;
    m_impl->hz = monitor ? QueryRefreshRate(monitor) : 0.0;
  }
  return m_impl->hz;
}

#else

struct DisplayRefresh::Impl
{
};

DisplayRefresh::DisplayRefresh() : m_impl(std::make_unique<Impl>())
{
}

DisplayRefresh::~DisplayRefresh() = default;

double DisplayRefresh::Get(void*)
{
  return 0.0;
}

#endif
}  // namespace VR
