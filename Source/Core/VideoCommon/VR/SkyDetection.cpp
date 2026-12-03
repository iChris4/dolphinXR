// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoCommon/VR/SkyDetection.h"

#include <algorithm>
#include <cmath>

#include "VideoCommon/GeometryShaderManager.h"

namespace VR::SkyDetection
{
float ClosestDistance(const std::vector<Point>& points)
{
  float closest_sq = -1.0f;
  for (const Point& p : points)
  {
    const float d_sq = p[0] * p[0] + p[1] * p[1] + p[2] * p[2];
    if (closest_sq < 0.0f || d_sq < closest_sq)
      closest_sq = d_sq;
  }
  return closest_sq < 0.0f ? -1.0f : std::sqrt(closest_sq);
}

bool SurroundsCamera(const Point& view_min, const Point& view_max)
{
  return view_min[0] < 0.0f && view_max[0] > 0.0f && view_min[2] < 0.0f && view_max[2] > 0.0f;
}

bool IsSkyFar(float closest, float near_z, float far_z, float scene_far_z)
{
  if (!(closest >= SKY_ENCLOSURE_MIN_NEAR_PLANES * near_z))
    return false;
  float reference = far_z;
  if (scene_far_z > 0.0f && (!(reference > 0.0f) || scene_far_z < reference))
    reference = scene_far_z;
  return reference > 0.0f && closest >= SKY_ENCLOSURE_MIN_FAR_FRACTION * reference;
}

bool IsSkyEnclosure(const Point& view_min, const Point& view_max, float closest, float near_z,
                    float far_z, float scene_far_z)
{
  return SurroundsCamera(view_min, view_max) && IsSkyFar(closest, near_z, far_z, scene_far_z);
}

bool IsCentredSky(const float* matrix, const Point& view_min, const Point& view_max, float closest,
                  float near_z, float max_relative_offset)
{
  if (IsIdentityRotation(matrix) || !SurroundsCamera(view_min, view_max) ||
      !(closest >= SKY_ENCLOSURE_MIN_NEAR_PLANES * near_z))
  {
    return false;
  }
  const SkyboxOffset offset = GetSkyboxOffset(matrix);
  return offset.horizontal <= max_relative_offset * closest &&
         std::fabs(offset.vertical) <= VR_SKYBOX_MAX_RELATIVE_HEIGHT * closest;
}

void UpAxisEstimator::Observe(const float* matrix)
{
  std::array<float, 3> across{};
  std::array<float, 3> height{};
  for (int axis = 0; axis < 3; ++axis)
  {
    const float x = matrix[axis], y = matrix[4 + axis], z = matrix[8 + axis];
    const float length = std::sqrt(x * x + y * y + z * z);
    if (!(length > 0.0f))
      return;
    across[axis] = (x / length) * (x / length);
    height[axis] = y / length;
  }
  for (int axis = 0; axis < 3; ++axis)
  {
    m_across[axis] += (across[axis] - m_across[axis]) * RATE;
    m_height[axis] += (height[axis] - m_height[axis]) * RATE;
  }
  int most_vertical = 0;
  for (int axis = 1; axis < 3; ++axis)
  {
    if (m_across[axis] < m_across[most_vertical])
      most_vertical = axis;
  }
  if (most_vertical != m_axis && m_across[most_vertical] + MARGIN < m_across[m_axis])
    m_axis = most_vertical;
  // The sign follows the chosen axis's average height: a model upside down has its axis pointing
  // down. A camera looking straight down leaves it as it was.
  if (std::fabs(m_height[m_axis]) > SIGN_MARGIN)
    m_sign = m_height[m_axis] < 0.0f ? -1.0f : 1.0f;
}

std::array<float, 3> UpAxisEstimator::Up(const float* matrix) const
{
  return {matrix[m_axis] * m_sign, matrix[4 + m_axis] * m_sign, matrix[8 + m_axis] * m_sign};
}

void SkyVerdictCache::BeginFrame()
{
  ++m_frame;
  m_budget = TESTS_PER_FRAME;
}

SkyVerdictCache::Verdict SkyVerdictCache::Lookup(u64 key)
{
  const auto it = m_entries.find(key);
  const bool known = it != m_entries.end();
  if (known && m_frame - it->second.tested_frame < VERDICT_FRAMES)
    return it->second.sky ? Verdict::Sky : Verdict::NotSky;
  if (m_budget > 0)
  {
    --m_budget;
    return Verdict::Test;
  }
  // No test left this frame: the old verdict holds until one is.
  return known && it->second.sky ? Verdict::Sky : Verdict::NotSky;
}

void SkyVerdictCache::Store(u64 key, bool sky)
{
  if (m_entries.size() >= MAX_ENTRIES && !m_entries.contains(key))
    m_entries.clear();
  Entry& entry = m_entries[key];
  entry.tested_frame = m_frame;
  if (sky || !entry.sky || entry.missed)
  {
    entry.sky = sky;
    entry.missed = false;
  }
  else
  {
    // A sky's first miss: it stays a sky until the next test.
    entry.missed = true;
  }
}

void SkyVerdictCache::Clear()
{
  m_entries.clear();
}

size_t SkyVerdictCache::Size() const
{
  return m_entries.size();
}

void SceneFarTracker::AddWorldDraw(float far_z)
{
  if (!(far_z > 0.0f))
    return;
  for (u32 i = 0; i < m_used; ++i)
  {
    if (m_counts[i].far_z == far_z)
    {
      ++m_counts[i].draws;
      return;
    }
  }
  if (m_used < m_counts.size())
    m_counts[m_used++] = {far_z, 1};
}

void SceneFarTracker::EndFrame()
{
  const auto end = m_counts.begin() + m_used;
  const auto most = std::max_element(
      m_counts.begin(), end, [](const Count& a, const Count& b) { return a.draws < b.draws; });
  m_scene_far = most != end ? most->far_z : 0.0f;
  m_used = 0;
}
}  // namespace VR::SkyDetection
