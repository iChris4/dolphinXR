// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

#include "Common/MathUtil.h"

// The used parts of the overlay's picture (VR::VRScreenOverlay). Most of it is empty, and the
// compositor pays for every pixel of a layer: only these parts are submitted, as a few quads.
namespace VR::OverlayRegions
{
using Region = MathUtil::Rectangle<int>;

inline bool IsEmpty(const Region& region)
{
  return region.right <= region.left || region.bottom <= region.top;
}

inline Region Union(const Region& a, const Region& b)
{
  return {std::min(a.left, b.left), std::min(a.top, b.top), std::max(a.right, b.right),
          std::max(a.bottom, b.bottom)};
}

// Whether the two are less than `gap` pixels apart in both directions.
inline bool AreNear(const Region& a, const Region& b, int gap)
{
  return a.left < b.right + gap && b.left < a.right + gap && a.top < b.bottom + gap &&
         b.top < a.bottom + gap;
}

inline int64_t Area(const Region& region)
{
  return int64_t{region.right - region.left} * (region.bottom - region.top);
}

// Joins the regions nearer than `gap` pixels to each other, then the pairs that add the least
// empty area until at most `max_count` are left. No two of the result overlap: what is drawn once
// must not show twice.
inline std::vector<Region> Merge(std::vector<Region> regions, int gap, size_t max_count)
{
  std::erase_if(regions, [](const Region& region) { return IsEmpty(region); });

  const auto join = [&regions](size_t a, size_t b) {
    regions[a] = Union(regions[a], regions[b]);
    regions.erase(regions.begin() + b);
  };
  const auto join_near = [&] {
    for (size_t a = 0; a < regions.size(); ++a)
    {
      for (size_t b = a + 1; b < regions.size(); ++b)
      {
        if (!AreNear(regions[a], regions[b], gap))
          continue;
        join(a, b);
        return true;
      }
    }
    return false;
  };

  while (true)
  {
    while (join_near())
    {
    }
    if (regions.size() <= std::max<size_t>(max_count, 1))
      return regions;

    size_t best_a = 0, best_b = 1;
    int64_t best_waste = std::numeric_limits<int64_t>::max();
    for (size_t a = 0; a < regions.size(); ++a)
    {
      for (size_t b = a + 1; b < regions.size(); ++b)
      {
        const int64_t waste =
            Area(Union(regions[a], regions[b])) - Area(regions[a]) - Area(regions[b]);
        if (waste < best_waste)
        {
          best_waste = waste;
          best_a = a;
          best_b = b;
        }
      }
    }
    join(best_a, best_b);
  }
}

// Where a region of a picture that covers the whole screen goes: its centre relative to the
// screen's, to the right and up, and its size, in the unit of the screen's size.
struct Placement
{
  float center_x = 0.0f;
  float center_y = 0.0f;
  float width = 0.0f;
  float height = 0.0f;
};

inline Placement Place(const Region& region, int picture_width, int picture_height,
                       float screen_width, float screen_height)
{
  const float unit_x = screen_width / static_cast<float>(picture_width);
  const float unit_y = screen_height / static_cast<float>(picture_height);
  return {(0.5f * (region.left + region.right) - 0.5f * picture_width) * unit_x,
          (0.5f * picture_height - 0.5f * (region.top + region.bottom)) * unit_y,
          (region.right - region.left) * unit_x, (region.bottom - region.top) * unit_y};
}
}  // namespace VR::OverlayRegions
