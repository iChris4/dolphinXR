// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoCommon/VR/SkyHorizon.h"

#include <algorithm>
#include <cmath>

namespace VR::SkyHorizon
{
std::optional<std::array<Row, 2>> ComputeLines(const std::array<Row, 4>& eye_projection,
                                               const std::array<Row, 2>& eye_z_row,
                                               const Row& pixel_center,
                                               const std::array<float, 3>& up,
                                               const std::array<float, 4>& viewport)
{
  const double vp_x = viewport[0], vp_y = viewport[1], vp_w = viewport[2], vp_h = viewport[3];
  if (!(vp_w > 0.0 && vp_h > 0.0))
    return std::nullopt;
  const double pc_x = pixel_center[0], pc_y = pixel_center[1];
  // The projection multiplies x by sign(pc.x) and y by sign(-pc.y).
  const double s_x = pc_x < 0.0 ? -1.0 : 1.0;
  const double s_y = -pc_y < 0.0 ? -1.0 : 1.0;
  // ndc = a * pixel + b, per axis.
  const double a_x = 2.0 * s_x / vp_w, b_x = s_x * (-2.0 * vp_x / vp_w - 1.0 + pc_x);
  const double a_y = -2.0 * s_y / vp_h, b_y = s_y * (2.0 * vp_y / vp_h + 1.0 + pc_y);

  std::array<Row, 2> lines{};
  for (size_t eye = 0; eye < 2; ++eye)
  {
    const Row& r0 = eye_projection[eye * 2];
    const Row& r1 = eye_projection[eye * 2 + 1];
    const Row& z = eye_z_row[eye];
    const double m[3][3] = {{r0[0], r0[1], r0[2]}, {r1[0], r1[1], r1[2]}, {-z[0], -z[1], -z[2]}};
    // The cofactors of M: M^-T = cofactor(M) / det(M).
    double c[3][3];
    for (int i = 0; i < 3; ++i)
    {
      for (int j = 0; j < 3; ++j)
      {
        const int i1 = (i + 1) % 3, i2 = (i + 2) % 3, j1 = (j + 1) % 3, j2 = (j + 2) % 3;
        c[i][j] = m[i1][j1] * m[i2][j2] - m[i1][j2] * m[i2][j1];
      }
    }
    const double det = m[0][0] * c[0][0] + m[0][1] * c[0][1] + m[0][2] * c[0][2];
    if (!(std::abs(det) > 1e-12))
      return std::nullopt;
    double l[3];
    for (int i = 0; i < 3; ++i)
      l[i] = (c[i][0] * up[0] + c[i][1] * up[1] + c[i][2] * up[2]) / det;
    // Normalized: the shader compares the sign only, in float.
    const double scale = 1.0 / std::max(std::abs(l[0] * a_x) + std::abs(l[1] * a_y), 1e-12);
    lines[eye] = {static_cast<float>(l[0] * a_x * scale), static_cast<float>(l[1] * a_y * scale),
                  static_cast<float>((l[0] * b_x + l[1] * b_y + l[2]) * scale), 1.0f};
  }
  return lines;
}
}  // namespace VR::SkyHorizon
