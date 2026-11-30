// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoCommon/VR/InterpolationCameraSource.h"

#include <atomic>
#include <mutex>

namespace VR::InterpolationCameraSource
{
namespace
{
// About a quarter of a second of fields: more than the video thread's lag behind the CPU thread.
constexpr size_t KEPT = 16;

std::mutex s_mutex;
std::array<View, KEPT> s_views{};
// The oldest view and how many are kept.
size_t s_first = 0;
size_t s_count = 0;
std::atomic<bool> s_any{false};
std::atomic<CutRule> s_cuts{CutRule::Travel};
}  // namespace

void Publish(const std::optional<View>& view, CutRule cuts)
{
  if (!view && !s_any.load(std::memory_order_relaxed))
    return;
  s_cuts.store(view ? cuts : CutRule::Travel, std::memory_order_relaxed);
  std::lock_guard lock(s_mutex);
  if (!view)
  {
    s_first = 0;
    s_count = 0;
    s_any.store(false, std::memory_order_release);
    return;
  }
  // The same view again (a paused game, a game drawing every other field): one entry.
  if (s_count > 0 && s_views[(s_first + s_count - 1) % KEPT] == *view)
    return;
  if (s_count == KEPT)
  {
    s_first = (s_first + 1) % KEPT;
    --s_count;
  }
  s_views[(s_first + s_count) % KEPT] = *view;
  ++s_count;
  s_any.store(true, std::memory_order_release);
}

std::vector<View> GetRecent()
{
  std::vector<View> views;
  if (!s_any.load(std::memory_order_acquire))
    return views;
  std::lock_guard lock(s_mutex);
  views.reserve(s_count);
  for (size_t i = 0; i < s_count; ++i)
    views.push_back(s_views[(s_first + i) % KEPT]);
  return views;
}

CutRule GetCutRule()
{
  return s_cuts.load(std::memory_order_relaxed);
}
}  // namespace VR::InterpolationCameraSource
