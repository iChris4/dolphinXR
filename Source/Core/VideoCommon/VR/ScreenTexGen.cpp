// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoCommon/VR/ScreenTexGen.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace VR::ScreenTexGen
{
namespace
{
using Matrix4 = std::array<std::array<double, 4>, 4>;

// A clip z coefficient this small next to the row's others moves the coordinate by at most that
// share of it (|clip_z| <= clip_w in front of the camera): rounding, not a depth term.
constexpr double MAX_RELATIVE_Z_TERM = 1.0e-3;

std::optional<Matrix4> Invert(Matrix4 m)
{
  Matrix4 inv{};
  for (int i = 0; i < 4; ++i)
    inv[i][i] = 1.0;
  for (int col = 0; col < 4; ++col)
  {
    int pivot = col;
    for (int row = col + 1; row < 4; ++row)
    {
      if (std::abs(m[row][col]) > std::abs(m[pivot][col]))
        pivot = row;
    }
    if (!(std::abs(m[pivot][col]) > 1.0e-12))
      return std::nullopt;
    std::swap(m[col], m[pivot]);
    std::swap(inv[col], inv[pivot]);
    const double scale = 1.0 / m[col][col];
    for (int k = 0; k < 4; ++k)
    {
      m[col][k] *= scale;
      inv[col][k] *= scale;
    }
    for (int row = 0; row < 4; ++row)
    {
      if (row == col)
        continue;
      const double factor = m[row][col];
      if (factor == 0.0)
        continue;
      for (int k = 0; k < 4; ++k)
      {
        m[row][k] -= factor * m[col][k];
        inv[row][k] -= factor * inv[col][k];
      }
    }
  }
  return inv;
}
}  // namespace

std::optional<ClipRows> FitScreenTexGen(const std::array<float, 6>& raw_projection,
                                        const Matrix34& position, const Matrix34& tex)
{
  for (const float value : raw_projection)
  {
    if (!std::isfinite(value))
      return std::nullopt;
  }
  const auto& p = raw_projection;
  const Matrix4 projection = {{{p[0], 0.0, p[1], 0.0},
                               {0.0, p[2], p[3], 0.0},
                               {0.0, 0.0, p[4], p[5]},
                               {0.0, 0.0, -1.0, 0.0}}};

  // Model space to clip space.
  Matrix4 model_to_clip{};
  for (int row = 0; row < 4; ++row)
  {
    for (int col = 0; col < 4; ++col)
    {
      double sum = col == 3 ? projection[row][3] : 0.0;
      for (int k = 0; k < 3; ++k)
        sum += projection[row][k] * position[k][col];
      model_to_clip[row][col] = sum;
    }
  }
  const auto clip_to_model = Invert(model_to_clip);
  if (!clip_to_model)
    return std::nullopt;

  ClipRows result{};
  for (int row = 0; row < 3; ++row)
  {
    // The texgen's row in clip space: tex row * clip_to_model, columns x, y, z, w.
    std::array<double, 4> s{};
    for (int col = 0; col < 4; ++col)
    {
      double sum = 0.0;
      for (int k = 0; k < 4; ++k)
        sum += static_cast<double>(tex[row][k]) * (*clip_to_model)[k][col];
      if (!std::isfinite(sum))
        return std::nullopt;
      s[col] = sum;
    }
    const double screen_terms = std::max({std::abs(s[0]), std::abs(s[1]), std::abs(s[3])});
    if (!(screen_terms > 0.0) || std::abs(s[2]) > MAX_RELATIVE_Z_TERM * screen_terms)
      return std::nullopt;
    result[row] = {static_cast<float>(s[0]), static_cast<float>(s[1]), static_cast<float>(s[3])};
  }

  // The coordinates must move across the screen: s or t depends on clip x or y.
  const double moves = std::abs(result[0][0]) + std::abs(result[0][1]) + std::abs(result[1][0]) +
                       std::abs(result[1][1]);
  if (!(moves > 0.0))
    return std::nullopt;
  return result;
}

MirroredAxes GetMirroredAxes(const ClipRows& rows)
{
  // Axis aligned: s from clip x only, t from clip y only, q from clip w only.
  const float scale = std::max({std::abs(rows[0][0]), std::abs(rows[1][1]), std::abs(rows[2][2])});
  const float tolerance = 1.0e-3f * scale;
  if (!(scale > 0.0f) || std::abs(rows[0][1]) > tolerance || std::abs(rows[1][0]) > tolerance ||
      std::abs(rows[2][0]) > tolerance || std::abs(rows[2][1]) > tolerance ||
      std::abs(rows[0][0]) <= tolerance || std::abs(rows[1][1]) <= tolerance ||
      std::abs(rows[2][2]) <= tolerance)
  {
    return {};
  }
  // u = (s_x ndc_x + s_w) / q_w grows to the right, v = (t_y ndc_y + t_w) / q_w downward (the
  // copy's first row is the top of the screen).
  return {.x = rows[0][0] / rows[2][2] < 0.0f, .y = rows[1][1] / rows[2][2] > 0.0f};
}
}  // namespace VR::ScreenTexGen
