// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoCommon/VR/DisplayVBlank.h"

#include <atomic>

#ifdef _WIN32
#include <Windows.h>
#include <dxgi.h>
#include <wrl/client.h>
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

struct DisplayVBlank::Impl
{
  ~Impl()
  {
    output.Reset();
    factory.Reset();
    if (dxgi)
      FreeLibrary(dxgi);
  }

  bool MakeFactory()
  {
    if (factory && factory->IsCurrent())
      return true;
    // A factory made before a monitor was plugged in does not list it.
    factory.Reset();
    if (!dxgi)
      dxgi = LoadLibraryW(L"dxgi.dll");
    if (!dxgi)
      return false;
    using CreateFactory = HRESULT(WINAPI*)(REFIID, void**);
    const auto create = reinterpret_cast<CreateFactory>(GetProcAddress(dxgi, "CreateDXGIFactory1"));
    return create && SUCCEEDED(create(__uuidof(IDXGIFactory1),
                                      reinterpret_cast<void**>(factory.GetAddressOf())));
  }

  HMODULE dxgi = nullptr;
  Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
  Microsoft::WRL::ComPtr<IDXGIOutput> output;
  HMONITOR monitor = nullptr;
};

DisplayVBlank::DisplayVBlank() : m_impl(std::make_unique<Impl>())
{
}

DisplayVBlank::~DisplayVBlank() = default;

bool DisplayVBlank::Track(void* window)
{
  const HWND hwnd = static_cast<HWND>(window);
  if (!hwnd || !IsWindow(hwnd))
  {
    m_impl->output.Reset();
    m_impl->monitor = nullptr;
    return false;
  }
  const HMONITOR monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
  if (monitor == m_impl->monitor && m_impl->output)
    return true;
  m_impl->output.Reset();
  m_impl->monitor = monitor;
  if (!monitor || !m_impl->MakeFactory())
    return false;
  Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
  for (UINT a = 0; m_impl->factory->EnumAdapters1(a, adapter.ReleaseAndGetAddressOf()) == S_OK; ++a)
  {
    Microsoft::WRL::ComPtr<IDXGIOutput> output;
    for (UINT o = 0; adapter->EnumOutputs(o, output.ReleaseAndGetAddressOf()) == S_OK; ++o)
    {
      DXGI_OUTPUT_DESC desc;
      if (SUCCEEDED(output->GetDesc(&desc)) && desc.Monitor == monitor)
      {
        m_impl->output = output;
        return true;
      }
    }
  }
  return false;
}

bool DisplayVBlank::Wait()
{
  return m_impl->output && SUCCEEDED(m_impl->output->WaitForVBlank());
}

#else

struct DisplayVBlank::Impl
{
};

DisplayVBlank::DisplayVBlank() : m_impl(std::make_unique<Impl>())
{
}

DisplayVBlank::~DisplayVBlank() = default;

bool DisplayVBlank::Track(void*)
{
  return false;
}

bool DisplayVBlank::Wait()
{
  return false;
}

#endif
}  // namespace VR
