// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoCommon/VR/InterpolationScopes.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <utility>

#include "Common/Swap.h"

namespace VR::InterpolationScopes
{
namespace
{
Tracker s_tracker;
}  // namespace

std::optional<Marker> DecodeMarker(std::span<const u32> words)
{
  if (words.size() < 2 || words[0] != MARKER_MAGIC)
    return std::nullopt;
  const u32 kind = (words[1] >> 24) & 0xF;
  if (kind > static_cast<u32>(Kind::Anchor))
    return std::nullopt;
  Marker m;
  const bool has_point = (words[1] & 0x80000000u) != 0;
  if (kind == static_cast<u32>(Kind::None) && !has_point)
    return m;
  if (words.size() < (has_point ? 7u : 4u))
    return std::nullopt;
  m.scope.kind = static_cast<Kind>(kind);
  m.scope.part = static_cast<u16>(words[1] & 0xFFFF);
  m.scope.id = words[2];
  m.scope.owner = words[3];
  if (has_point)
  {
    const std::array<float, 3> p = {std::bit_cast<float>(words[4]), std::bit_cast<float>(words[5]),
                                    std::bit_cast<float>(words[6])};
    if (!std::isfinite(p[0]) || !std::isfinite(p[1]) || !std::isfinite(p[2]))
      return std::nullopt;
    m.point = p;
  }
  return m;
}

void Tracker::Apply(const Marker& marker)
{
  if (marker.scope.kind == Kind::None)
  {
    if (m_depth == 0)
    {
      ++m_unbalanced;
      return;
    }
    // The point of the scope it ends.
    if (marker.point)
      m_points.push_back({m_stack[m_depth - 1], *marker.point});
    --m_depth;
    return;
  }
  if (m_depth == MAX_DEPTH)
  {
    // Ends were lost: the innermost is replaced.
    ++m_unbalanced;
    --m_depth;
  }
  m_stack[m_depth++] = marker.scope;
  if (marker.point)
    m_points.push_back({marker.scope, *marker.point});
}

Scope Tracker::Current() const
{
  return m_depth == 0 ? Scope{} : m_stack[m_depth - 1];
}

std::vector<Point> Tracker::TakePoints()
{
  return std::exchange(m_points, {});
}

u32 Tracker::TakeUnbalanced()
{
  return std::exchange(m_unbalanced, 0);
}

void Tracker::EndFrame()
{
  m_unbalanced += m_depth;
  m_depth = 0;
}

void Tracker::Reset()
{
  m_depth = 0;
  m_points.clear();
  m_unbalanced = 0;
}

void OnMarkerLoad(u8 words, const u8* data)
{
  std::array<u32, 7> host{};
  const u32 count = std::min<u32>(words, static_cast<u32>(host.size()));
  for (u32 i = 0; i < count; ++i)
    host[i] = Common::swap32(data + i * 4);
  if (const std::optional<Marker> marker = DecodeMarker(std::span(host.data(), count)))
    s_tracker.Apply(*marker);
}

Scope Current()
{
  return s_tracker.Current();
}

std::vector<Point> TakePoints()
{
  return s_tracker.TakePoints();
}

u32 TakeUnbalanced()
{
  return s_tracker.TakeUnbalanced();
}

void EndFrame()
{
  s_tracker.EndFrame();
}

void Reset()
{
  s_tracker.Reset();
}
}  // namespace VR::InterpolationScopes
