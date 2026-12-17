// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoCommon/VR/FrameInterpolationMath.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <numbers>
#include <numeric>
#include <optional>
#include <span>
#include <unordered_map>

namespace VR::FrameInterpolation
{
namespace
{
constexpr float MIN_SCALE = 1.0e-5f;
// Groups with more look-alike pairs than this are compared through a grid (NearbyEdges).
constexpr size_t MAX_GROUP_EDGES = 16384;

bool IsFinite(const Affine& m)
{
  return std::ranges::all_of(m, [](float v) { return std::isfinite(v); });
}

std::array<float, 3> Translation(const Affine& m)
{
  return {m[3], m[7], m[11]};
}

struct Decomposed
{
  std::array<float, 4> q;
  std::array<float, 6> u;
};

std::array<float, 4> QuaternionFromRotation(const std::array<std::array<float, 3>, 3>& r)
{
  // Shepperd's method. r is row-major.
  const float trace = r[0][0] + r[1][1] + r[2][2];
  std::array<float, 4> q;
  if (trace > 0.0f)
  {
    const float s = std::sqrt(trace + 1.0f) * 2.0f;
    q = {(r[2][1] - r[1][2]) / s, (r[0][2] - r[2][0]) / s, (r[1][0] - r[0][1]) / s, 0.25f * s};
  }
  else if (r[0][0] > r[1][1] && r[0][0] > r[2][2])
  {
    const float s = std::sqrt(1.0f + r[0][0] - r[1][1] - r[2][2]) * 2.0f;
    q = {0.25f * s, (r[0][1] + r[1][0]) / s, (r[0][2] + r[2][0]) / s, (r[2][1] - r[1][2]) / s};
  }
  else if (r[1][1] > r[2][2])
  {
    const float s = std::sqrt(1.0f + r[1][1] - r[0][0] - r[2][2]) * 2.0f;
    q = {(r[0][1] + r[1][0]) / s, 0.25f * s, (r[1][2] + r[2][1]) / s, (r[0][2] - r[2][0]) / s};
  }
  else
  {
    const float s = std::sqrt(1.0f + r[2][2] - r[0][0] - r[1][1]) * 2.0f;
    q = {(r[0][2] + r[2][0]) / s, (r[1][2] + r[2][1]) / s, 0.25f * s, (r[1][0] - r[0][1]) / s};
  }
  const float length = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
  for (float& v : q)
    v /= length;
  return q;
}

std::array<std::array<float, 3>, 3> RotationFromQuaternion(const std::array<float, 4>& q)
{
  const float x = q[0], y = q[1], z = q[2], w = q[3];
  return {{{1.0f - 2.0f * (y * y + z * z), 2.0f * (x * y - z * w), 2.0f * (x * z + y * w)},
           {2.0f * (x * y + z * w), 1.0f - 2.0f * (x * x + z * z), 2.0f * (y * z - x * w)},
           {2.0f * (x * z - y * w), 2.0f * (y * z + x * w), 1.0f - 2.0f * (x * x + y * y)}}};
}

// M = R * U by Gram-Schmidt on M's columns. Fails for a singular matrix. A mirror stays in U
// (negative u22), so R is always a proper rotation.
bool Decompose(const Affine& m, Decomposed* out)
{
  const std::array<float, 3> c0 = {m[0], m[4], m[8]};
  const std::array<float, 3> c1 = {m[1], m[5], m[9]};
  const std::array<float, 3> c2 = {m[2], m[6], m[10]};
  const auto dot = [](const std::array<float, 3>& a, const std::array<float, 3>& b) {
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
  };

  const float u00 = std::sqrt(dot(c0, c0));
  if (!(u00 >= MIN_SCALE))
    return false;
  const std::array<float, 3> r0 = {c0[0] / u00, c0[1] / u00, c0[2] / u00};
  const float u01 = dot(r0, c1);
  const std::array<float, 3> v1 = {c1[0] - u01 * r0[0], c1[1] - u01 * r0[1], c1[2] - u01 * r0[2]};
  const float u11 = std::sqrt(dot(v1, v1));
  if (!(u11 >= MIN_SCALE))
    return false;
  const std::array<float, 3> r1 = {v1[0] / u11, v1[1] / u11, v1[2] / u11};
  const std::array<float, 3> r2 = {r0[1] * r1[2] - r0[2] * r1[1], r0[2] * r1[0] - r0[0] * r1[2],
                                   r0[0] * r1[1] - r0[1] * r1[0]};
  const float u02 = dot(r0, c2);
  const float u12 = dot(r1, c2);
  const float u22 = dot(r2, c2);
  if (!(std::abs(u22) >= MIN_SCALE))
    return false;

  // R's columns are r0, r1, r2.
  const std::array<std::array<float, 3>, 3> r = {
      {{r0[0], r1[0], r2[0]}, {r0[1], r1[1], r2[1]}, {r0[2], r1[2], r2[2]}}};
  out->q = QuaternionFromRotation(r);
  out->u = {u00, u01, u02, u11, u12, u22};
  return std::ranges::all_of(out->q, [](float v) { return std::isfinite(v); });
}

// Whether each axis of b points within the angle whose cosine is min_cos of a's (their directions,
// not their lengths). An axis both flatten to nothing is skipped; an axis only one flattens, and
// NaN, fail.
bool AxesWithin(const Affine& a, const Affine& b, float min_cos)
{
  for (size_t c = 0; c < 3; ++c)
  {
    const float sa = std::hypot(a[c], a[4 + c], a[8 + c]);
    const float sb = std::hypot(b[c], b[4 + c], b[8 + c]);
    if (sa == 0.0f && sb == 0.0f)
      continue;
    const float dot = a[c] * b[c] + a[4 + c] * b[4 + c] + a[8 + c] * b[8 + c];
    if (!(sa > 0.0f && sb > 0.0f && dot >= min_cos * sa * sb))
      return false;
  }
  return true;
}
}  // namespace

bool TranslationGate::Allows(const std::array<float, 3>& previous,
                             const std::array<float, 3>& current) const
{
  const float dx = current[0] - previous[0];
  const float dy = current[1] - previous[1];
  const float dz = current[2] - previous[2];
  const float step2 = dx * dx + dy * dy + dz * dz;
  const float distance2 =
      std::max(previous[0] * previous[0] + previous[1] * previous[1] + previous[2] * previous[2],
               current[0] * current[0] + current[1] * current[1] + current[2] * current[2]);
  const float limit2 = std::max(base * base, relative * relative * distance2);
  // NaN fails.
  return step2 <= limit2;
}

bool PrepareAffinePair(const Affine& previous, const Affine& current, const TranslationGate& gate,
                       bool with_translation, AffinePair* out, const std::array<float, 3>& pivot)
{
  *out = {};
  if (!IsFinite(previous) || !IsFinite(current))
    return false;
  if (previous == current)
  {
    out->identical = true;
    return true;
  }
  const bool pivoted = with_translation && pivot != std::array<float, 3>{};
  const std::array<float, 3> t0 = Translation(pivoted ? AtPivot(previous, pivot) : previous);
  const std::array<float, 3> t1 = Translation(pivoted ? AtPivot(current, pivot) : current);
  if (with_translation && !gate.Allows(t0, t1))
    return false;

  // Two splits: M = R * U (the stretch first, in the draw's own axes) and M^T = R * U, i.e.
  // M = U^T * R^T (the stretch last, in its parent's axes). Both reproduce the two frames; between
  // them, the one whose stretch changes less keeps the draw's shape. A game that squashes a
  // spinning ball between the character's rotation and the ball's spin (SADX's spin dash) needs
  // the second: with the first, its stretch turned with the spin and the ball lost its shape
  // half-way (from the PC mods' PrepareTurn).
  const auto split = [](const Affine& p, const Affine& c, Decomposed* a, Decomposed* b) {
    // A mirror that appears or disappears cannot be blended.
    return Decompose(p, a) && Decompose(c, b) && (a->u[5] < 0.0f) == (b->u[5] < 0.0f);
  };
  const auto transposed = [](const Affine& m) {
    return Affine{m[0], m[4], m[8], m[3], m[1], m[5], m[9], m[7], m[2], m[6], m[10], m[11]};
  };
  const auto change = [](const Decomposed& a, const Decomposed& b) {
    float sum = 0.0f;
    for (size_t i = 0; i < 6; ++i)
      sum += (b.u[i] - a.u[i]) * (b.u[i] - a.u[i]);
    return sum;
  };
  Decomposed a{}, b{}, la{}, lb{};
  const bool right = split(previous, current, &a, &b);
  const bool left = split(transposed(previous), transposed(current), &la, &lb);
  if (!right && !left)
    return false;
  if (left)
  {
    float size = 0.0f;
    for (const float v : a.u)
      size += v * v;
    const float right_change = right ? change(a, b) : 0.0f;
    // Left only when clearly steadier: for a rigid or evenly scaled draw both are the same.
    if (!right || (change(la, lb) < 0.5f * right_change && right_change > 1.0e-8f * size))
    {
      a = la;
      b = lb;
      out->left = true;
    }
  }

  float dot = a.q[0] * b.q[0] + a.q[1] * b.q[1] + a.q[2] * b.q[2] + a.q[3] * b.q[3];
  if (dot < 0.0f)
  {
    for (float& v : b.q)
      v = -v;
    dot = -dot;
  }
  out->q0 = a.q;
  out->q1 = b.q;
  out->u0 = a.u;
  out->u1 = b.u;
  if (with_translation)
  {
    out->t0 = t0;
    out->t1 = t1;
    if (pivoted)
      out->pivot = pivot;
  }
  // Slerp keeps the angular speed of fast turns; nearly equal rotations are nlerped.
  if (dot < 0.9995f)
  {
    out->slerp = true;
    out->angle = std::acos(std::min(dot, 1.0f));
    out->inv_sin = 1.0f / std::sin(out->angle);
  }
  return true;
}

Affine EvaluateAffinePair(const AffinePair& pair, const Affine& current, float weight)
{
  if (pair.identical || weight >= 1.0f)
    return current;
  const float w = std::max(weight, 0.0f);

  float wa = 1.0f - w, wb = w;
  if (pair.slerp)
  {
    wa = std::sin((1.0f - w) * pair.angle) * pair.inv_sin;
    wb = std::sin(w * pair.angle) * pair.inv_sin;
  }
  std::array<float, 4> q;
  for (size_t i = 0; i < 4; ++i)
    q[i] = wa * pair.q0[i] + wb * pair.q1[i];
  const float length = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
  if (!(length >= MIN_SCALE))
    return current;
  for (float& v : q)
    v /= length;

  std::array<float, 6> u;
  for (size_t i = 0; i < 6; ++i)
    u[i] = pair.u0[i] + (pair.u1[i] - pair.u0[i]) * w;
  const auto r = RotationFromQuaternion(q);
  const float u00 = u[0], u01 = u[1], u02 = u[2], u11 = u[3], u12 = u[4], u22 = u[5];

  std::array<std::array<float, 3>, 3> m3;
  for (size_t i = 0; i < 3; ++i)
  {
    m3[i][0] = r[i][0] * u00;
    m3[i][1] = r[i][0] * u01 + r[i][1] * u11;
    m3[i][2] = r[i][0] * u02 + r[i][1] * u12 + r[i][2] * u22;
  }
  Affine m;
  for (size_t i = 0; i < 3; ++i)
  {
    for (size_t j = 0; j < 3; ++j)
      m[i * 4 + j] = pair.left ? m3[j][i] : m3[i][j];
    m[i * 4 + 3] = pair.t0[i] + (pair.t1[i] - pair.t0[i]) * w;
  }
  // The pivot where the lerp puts it, the rest turned about it.
  if (pair.pivot != std::array<float, 3>{})
  {
    for (size_t i = 0; i < 3; ++i)
    {
      m[i * 4 + 3] -=
          m[i * 4] * pair.pivot[0] + m[i * 4 + 1] * pair.pivot[1] + m[i * 4 + 2] * pair.pivot[2];
    }
  }
  return m;
}

std::array<float, 3> MeshPivot(const std::array<float, 3>& low, const std::array<float, 3>& high)
{
  std::array<float, 3> centre;
  float centre2 = 0.0f, diagonal2 = 0.0f;
  for (size_t i = 0; i < 3; ++i)
  {
    centre[i] = 0.5f * (low[i] + high[i]);
    centre2 += centre[i] * centre[i];
    diagonal2 += (high[i] - low[i]) * (high[i] - low[i]);
  }
  // The half diagonal squared is diagonal2 / 4; 1.5 times it, squared: 2.25 / 4. NaN keeps the
  // origin.
  if (!(diagonal2 > 0.0f) || !(centre2 > 0.5625f * diagonal2) || !std::isfinite(centre2))
    return {};
  return centre;
}

Affine AtPivot(const Affine& m, const std::array<float, 3>& pivot)
{
  Affine out = m;
  for (size_t r = 0; r < 3; ++r)
    out[r * 4 + 3] += m[r * 4] * pivot[0] + m[r * 4 + 1] * pivot[1] + m[r * 4 + 2] * pivot[2];
  return out;
}

bool CanLerpMatrixRows(std::span<const Row> previous, std::span<const Row> current,
                       const TranslationGate& gate)
{
  if (previous.size() != current.size() || previous.size() % 3 != 0)
    return false;
  for (size_t i = 0; i < previous.size(); ++i)
  {
    for (size_t c = 0; c < 4; ++c)
    {
      if (!std::isfinite(previous[i][c]) || !std::isfinite(current[i][c]))
        return false;
    }
  }
  for (size_t i = 0; i < previous.size(); i += 3)
  {
    const std::array<float, 3> t0 = {previous[i][3], previous[i + 1][3], previous[i + 2][3]};
    const std::array<float, 3> t1 = {current[i][3], current[i + 1][3], current[i + 2][3]};
    if (!gate.Allows(t0, t1))
      return false;
  }
  return true;
}

Row LerpRow(const Row& previous, const Row& current, float weight)
{
  Row r;
  for (size_t i = 0; i < 4; ++i)
    r[i] = previous[i] + (current[i] - previous[i]) * weight;
  return r;
}

bool FindMovedPaletteSlots(std::span<const Affine> previous, std::span<const Affine> current,
                           std::span<u32> source)
{
  const size_t count = current.size();
  if (count < 2 || previous.size() != count || source.size() != count)
    return false;
  // Each slot's closest matrix among the partner's slots, and how far the same slot's is.
  double same = 0.0, closest = 0.0;
  for (size_t i = 0; i < count; ++i)
  {
    double best = std::numeric_limits<double>::infinity();
    for (size_t j = 0; j < count; ++j)
    {
      const double d = AffineDistanceSquared(previous[j], current[i]);
      if (j == i)
        same += d;
      if (d < best)
      {
        best = d;
        source[i] = static_cast<u32>(j);
      }
    }
    closest += best;
  }
  if (!std::isfinite(same) || !(same > 4.0 * closest + 1.0e-6))
    return false;
  // The same slots given the motion that fits their origins: a rotation and translation, or their
  // mean translation when the origins do not fix a rotation. Sunshine's Mario moved 52 units
  // between two frames, and his thigh's bones, 5 to 50 units apart, each took another bone's
  // matrix: half-way the thigh folded away.
  std::vector<float> from(count * 3), to(count * 3);
  std::array<double, 3> mean{};
  for (size_t i = 0; i < count; ++i)
  {
    for (size_t k = 0; k < 3; ++k)
    {
      from[i * 3 + k] = previous[i][k * 4 + 3];
      to[i * 3 + k] = current[i][k * 4 + 3];
      mean[k] += (static_cast<double>(to[i * 3 + k]) - from[i * 3 + k]) / count;
    }
  }
  Affine motion = IDENTITY_AFFINE;
  if (const std::optional<Affine> fit =
          FitRigidMotion(from, to, std::numeric_limits<float>::infinity()))
  {
    motion = *fit;
  }
  else
  {
    for (size_t k = 0; k < 3; ++k)
      motion[k * 4 + 3] = static_cast<float>(mean[k]);
  }
  double moved = 0.0;
  for (size_t i = 0; i < count; ++i)
    moved += AffineDistanceSquared(MultiplyAffine(motion, previous[i]), current[i]);
  // NaN keeps the slots.
  return moved > 4.0 * closest + 1.0e-6;
}

bool IsSpatialTextureProjection(u32 tex_mtx_info)
{
  // TexMtxInfo: bits 4-6 the generation type (0: regular, through the matrix), bits 7-11 the input
  // row (0 the position, 1 the normal, 3 and 4 the binormals; 2 the colours, 5 and up the texture
  // coordinates).
  const u32 type = (tex_mtx_info >> 4) & 7;
  const u32 source = (tex_mtx_info >> 7) & 0x1f;
  return type == 0 && (source <= 1 || source == 3 || source == 4);
}

bool IsPlanarTextureMatrix(u32 tex_mtx_info)
{
  // TexMtxInfo bit 1: the projection, 0 for ST (two rows), 1 for STQ (three).
  return ((tex_mtx_info >> 1) & 1) == 0;
}

u32 BlendTextureMatrices(std::span<const Row> previous, std::span<Row> current, u32 projective,
                         u32 planar, float weight)
{
  if (previous.size() != current.size())
    return 0;
  const float w = std::clamp(weight, 0.0f, 1.0f);
  u32 blended = 0;
  for (size_t m = 0; m + 3 <= current.size(); m += 3)
  {
    const u32 g = static_cast<u32>(m / 3);
    if (((projective >> g) & 1) == 0)
      continue;
    // An ST matrix's third row is not read (it holds whatever follows in XF memory).
    const bool st = ((planar >> g) & 1) != 0;
    const size_t rows = st ? 2 : 3;
    bool usable = true, changed = false, wrapped = false;
    for (size_t r = m; r < m + rows && usable; ++r)
    {
      for (size_t c = 0; c < 4; ++c)
      {
        usable = usable && std::isfinite(previous[r][c]) && std::isfinite(current[r][c]);
        changed = changed || previous[r][c] != current[r][c];
      }
      // A planar mapping's translation is in textures: a step of half a texture or more is a
      // scrolling texture that wrapped.
      wrapped = wrapped || (st && std::abs(current[r][3] - previous[r][3]) >= 0.5f);
    }
    if (!usable || !changed || wrapped)
      continue;
    for (size_t r = m; r < m + rows; ++r)
      current[r] = LerpRow(previous[r], current[r], w);
    ++blended;
  }
  return blended;
}

u64 PostMatrixRowsToBlend(std::span<const u32> previous_info, std::span<const u32> current_info,
                          std::span<const Row> previous_post, std::span<const Row> current_post,
                          u32 movable, u32* blend)
{
  const size_t gens = std::min<size_t>(current_info.size(), 32);
  const auto rows_of = [&](size_t g) {
    // The shader reads the rows modulo 64 (VertexShaderGen).
    const u32 first = current_info[g] & 0x3f;
    return (1ull << first) | (1ull << ((first + 1) & 0x3f)) | (1ull << ((first + 2) & 0x3f));
  };
  if (previous_info.size() != current_info.size() || previous_post.size() < 64 ||
      current_post.size() < 64)
  {
    *blend = 0;
    return 0;
  }
  u64 rows = 0;
  for (size_t g = 0; g < gens; ++g)
  {
    if (((*blend >> g) & 1) == 0)
      continue;
    if (previous_info[g] != current_info[g])
    {
      *blend &= ~(1u << g);
      continue;
    }
    const u64 own = rows_of(g);
    bool changed = false, finite = true;
    for (u64 mask = own; mask != 0; mask &= mask - 1)
    {
      const size_t r = static_cast<size_t>(std::countr_zero(mask));
      for (size_t c = 0; c < 4; ++c)
      {
        finite = finite && std::isfinite(previous_post[r][c]) && std::isfinite(current_post[r][c]);
        changed = changed || previous_post[r][c] != current_post[r][c];
      }
    }
    if (!changed)
      continue;
    bool shared_with_fixed = false;
    for (size_t h = 0; h < gens && !shared_with_fixed; ++h)
      shared_with_fixed = ((movable >> h) & 1) == 0 && (rows_of(h) & own) != 0;
    if (!finite || shared_with_fixed)
    {
      *blend &= ~(1u << g);
      continue;
    }
    rows |= own;
  }
  return rows;
}

Affine ExtrapolateAffine(const Affine& previous, const Affine& current)
{
  Affine r;
  for (size_t i = 0; i < r.size(); ++i)
    r[i] = 2.0f * current[i] - previous[i];
  return r;
}

bool IsAnimationWrap(const Affine& previous, const Affine& predicted, const Affine& current)
{
  // Aurora's rule: a reverse jump more than 4 times the last step, within about 18 degrees of
  // opposite, with an unchanged basis.
  float speed2 = 0.0f, jump2 = 0.0f, dot = 0.0f;
  for (size_t r = 0; r < 3; ++r)
  {
    const float v = predicted[r * 4 + 3] - previous[r * 4 + 3];
    const float d = current[r * 4 + 3] - previous[r * 4 + 3];
    speed2 += v * v;
    jump2 += d * d;
    dot += v * d;
  }
  float basis_delta = 0.0f, basis_size = 0.0f;
  for (size_t r = 0; r < 3; ++r)
  {
    for (size_t c = 0; c < 3; ++c)
    {
      const float delta = current[r * 4 + c] - previous[r * 4 + c];
      basis_delta += delta * delta;
      basis_size += current[r * 4 + c] * current[r * 4 + c];
    }
  }
  return speed2 > 1.0e-4f && jump2 > std::max(1.0f, 16.0f * speed2) && dot < 0.0f &&
         dot * dot > 0.9f * speed2 * jump2 && basis_delta < 1.0e-4f * basis_size;
}

double AffineDistanceSquared(const Affine& a, const Affine& b)
{
  double sum = 0.0;
  for (size_t i = 0; i < a.size(); ++i)
  {
    const double d = static_cast<double>(a[i]) - static_cast<double>(b[i]);
    sum += d * d;
  }
  return std::isfinite(sum) ? sum : std::numeric_limits<double>::infinity();
}

Affine MultiplyAffine(const Affine& a, const Affine& b)
{
  Affine m;
  for (size_t r = 0; r < 3; ++r)
  {
    const float a0 = a[r * 4], a1 = a[r * 4 + 1], a2 = a[r * 4 + 2];
    for (size_t c = 0; c < 4; ++c)
      m[r * 4 + c] = a0 * b[c] + a1 * b[4 + c] + a2 * b[8 + c];
    m[r * 4 + 3] += a[r * 4 + 3];
  }
  return m;
}

std::optional<Affine> InvertAffine(const Affine& m)
{
  if (!IsFinite(m))
    return std::nullopt;
  const double a = m[0], b = m[1], c = m[2], d = m[4], e = m[5], f = m[6], g = m[8], h = m[9],
               i = m[10];
  const double co00 = e * i - f * h, co01 = -(d * i - f * g), co02 = d * h - e * g;
  const double det = a * co00 + b * co01 + c * co02;
  if (!(std::abs(det) > 1.0e-12))
    return std::nullopt;
  const double inv = 1.0 / det;
  const std::array<double, 9> l = {co00 * inv, -(b * i - c * h) * inv, (b * f - c * e) * inv,
                                   co01 * inv, (a * i - c * g) * inv,  -(a * f - c * d) * inv,
                                   co02 * inv, -(a * h - b * g) * inv, (a * e - b * d) * inv};
  Affine r;
  for (size_t row = 0; row < 3; ++row)
  {
    double t = 0.0;
    for (size_t col = 0; col < 3; ++col)
    {
      r[row * 4 + col] = static_cast<float>(l[row * 3 + col]);
      t -= l[row * 3 + col] * m[col * 4 + 3];
    }
    r[row * 4 + 3] = static_cast<float>(t);
  }
  if (!IsFinite(r))
    return std::nullopt;
  return r;
}

Affine MirrorAffine(const Affine& m, bool flip_x, bool flip_y)
{
  const std::array<float, 4> s = {flip_x ? -1.0f : 1.0f, flip_y ? -1.0f : 1.0f, 1.0f, 1.0f};
  Affine r = m;
  for (size_t row = 0; row < 3; ++row)
  {
    for (size_t col = 0; col < 4; ++col)
      r[row * 4 + col] *= s[row] * s[col];
  }
  return r;
}

std::optional<CameraMotion> EstimateCameraMotion(std::span<const std::pair<Affine, Affine>> pairs,
                                                 float translation_tolerance,
                                                 CameraEstimateReport* report,
                                                 std::span<const float> distances,
                                                 const Affine* travel)
{
  constexpr size_t MIN_INLIERS = 8;
  constexpr size_t MAX_CANDIDATES = 24;
  if (report)
    *report = {.pairs = pairs.size()};
  if (pairs.size() < MIN_INLIERS)
    return std::nullopt;

  // Whether `pair` agrees with `motion`: its rotation and scale within a thousandth or two, its
  // translation within the tolerance and a thousandth of its distance.
  const auto agrees = [translation_tolerance](const Affine& motion,
                                              const std::pair<Affine, Affine>& pair) {
    const Affine expected = MultiplyAffine(motion, pair.first);
    const Affine& current = pair.second;
    float linear_error = 0.0f, linear_size = 0.0f, t_error2 = 0.0f, t_size2 = 0.0f;
    for (size_t r = 0; r < 3; ++r)
    {
      for (size_t c = 0; c < 3; ++c)
      {
        linear_error += std::abs(expected[r * 4 + c] - current[r * 4 + c]);
        linear_size += std::abs(current[r * 4 + c]);
      }
      const float d = expected[r * 4 + 3] - current[r * 4 + 3];
      t_error2 += d * d;
      t_size2 += current[r * 4 + 3] * current[r * 4 + 3];
    }
    const float t_limit = translation_tolerance + 1.0e-3f * std::sqrt(t_size2);
    // NaN fails.
    return linear_error <= 2.0e-3f * linear_size && t_error2 <= t_limit * t_limit;
  };

  std::optional<CameraMotion> best;
  const size_t step = std::max<size_t>(1, pairs.size() / MAX_CANDIDATES);
  for (size_t i = 0; i < pairs.size(); i += step)
  {
    const std::optional<Affine> inverse = InvertAffine(pairs[i].first);
    if (!inverse)
      continue;
    const Affine motion = MultiplyAffine(pairs[i].second, *inverse);
    if (!IsFinite(motion))
      continue;
    u32 inliers = 0;
    for (const auto& pair : pairs)
      inliers += agrees(motion, pair) ? 1 : 0;
    if (!best || inliers > best->inliers)
      best = CameraMotion{motion, inliers};
  }
  if (report && best)
    report->inliers = best->inliers;
  if (!best || best->inliers < MIN_INLIERS)
    return std::nullopt;

  // The mean distance of the pairs among `among` that agree with a motion (0: unknown).
  const bool with_distances = distances.size() == pairs.size();
  const auto mean_distance = [&](const Affine& motion, std::span<const size_t> among) {
    if (!with_distances)
      return 0.0f;
    double sum = 0.0;
    u32 n = 0;
    for (const size_t i : among)
    {
      if (agrees(motion, pairs[i]))
      {
        sum += distances[i];
        ++n;
      }
    }
    return n ? static_cast<float>(sum / n) : 0.0f;
  };
  // Of the motions of the pairs that agree with `motion`, the one that leaves the most of them
  // unmoved, to a ten-thousandth as the blends test it. A pair agrees within the tolerance and a
  // thousandth of its distance: half a unit for Metroid Prime 3's level, drawn with one matrix
  // whose origin is 500 units away, so the motion found could be another draw's, near the level's
  // without being it. The level then had a motion of its own in every frame: its small pieces were
  // taken for near-camera proxies, lost most of the camera's translation, and opened cracks
  // between the floor and the walls while Samus walked. The level's pieces share their motion to
  // the bit.
  const auto sharpen = [&](CameraMotion found) {
    const auto unmoved = [](const Affine& motion, const std::pair<Affine, Affine>& pair) {
      const Affine expected = MultiplyAffine(motion, pair.first);
      const Affine& current = pair.second;
      float linear = 0.0f, linear_size = 1.0f, translation = 0.0f, translation_size = 1.0f;
      for (size_t r = 0; r < 3; ++r)
      {
        for (size_t c = 0; c < 3; ++c)
        {
          linear = std::max(linear, std::abs(expected[r * 4 + c] - current[r * 4 + c]));
          linear_size = std::max(linear_size, std::abs(current[r * 4 + c]));
        }
        translation = std::max(translation, std::abs(expected[r * 4 + 3] - current[r * 4 + 3]));
        translation_size = std::max(translation_size, std::abs(current[r * 4 + 3]));
      }
      // NaN fails.
      return linear <= 1.0e-4f * linear_size && translation <= 1.0e-4f * translation_size;
    };
    std::vector<size_t> members;
    for (size_t i = 0; i < pairs.size(); ++i)
    {
      if (agrees(found.motion, pairs[i]))
        members.push_back(i);
    }
    u32 most = 0;
    for (const size_t i : members)
      most += unmoved(found.motion, pairs[i]) ? 1 : 0;
    const size_t member_step = std::max<size_t>(1, members.size() / MAX_CANDIDATES);
    for (size_t k = 0; k < members.size(); k += member_step)
    {
      const std::pair<Affine, Affine>& pair = pairs[members[k]];
      const std::optional<Affine> inverse = InvertAffine(pair.first);
      if (!inverse)
        continue;
      const Affine motion = MultiplyAffine(pair.second, *inverse);
      if (!IsFinite(motion))
        continue;
      u32 count = 0;
      for (const size_t i : members)
        count += unmoved(motion, pairs[i]) ? 1 : 0;
      if (count > most)
      {
        most = count;
        found.motion = motion;
      }
    }
    return found;
  };

  const bool majority = best->inliers * 10 >= pairs.size() * 3;
  if (majority && !with_distances)
    return sharpen(*best);

  // The motion groups, largest first: the best motion, then the most pairs another motion explains
  // among those left, and so on.
  struct Group
  {
    Affine motion;
    u32 inliers;
    float distance;
  };
  std::vector<size_t> all(pairs.size());
  std::iota(all.begin(), all.end(), size_t{0});
  std::vector<Group> groups;
  groups.push_back({best->motion, best->inliers, mean_distance(best->motion, all)});
  std::vector<size_t> rest;
  for (const size_t i : all)
  {
    if (!agrees(best->motion, pairs[i]))
      rest.push_back(i);
  }
  constexpr size_t MAX_GROUPS = 6;
  constexpr size_t MAX_GROUP_CANDIDATES = 48;
  // Fewer pairs left than a world group needs (below): the search stops. A runner-up it did not
  // look for is smaller than a fifth of the best, which the rules below need no more about.
  const size_t enough = std::max<size_t>(MIN_INLIERS, (best->inliers + 4) / 5);
  while (groups.size() < MAX_GROUPS && rest.size() >= enough)
  {
    const size_t rest_step = std::max<size_t>(1, rest.size() / MAX_GROUP_CANDIDATES);
    u32 top = 0;
    Affine top_motion{};
    for (size_t k = 0; k < rest.size(); k += rest_step)
    {
      const std::optional<Affine> inverse = InvertAffine(pairs[rest[k]].first);
      if (!inverse)
        continue;
      const Affine motion = MultiplyAffine(pairs[rest[k]].second, *inverse);
      if (!IsFinite(motion))
        continue;
      u32 inliers = 0;
      for (const size_t j : rest)
        inliers += agrees(motion, pairs[j]) ? 1 : 0;
      if (inliers > top)
      {
        top = inliers;
        top_motion = motion;
      }
    }
    if (top == 0)
      break;
    groups.push_back({top_motion, top, mean_distance(top_motion, rest)});
    std::erase_if(rest, [&](size_t j) { return agrees(top_motion, pairs[j]); });
    // Smaller groups do not count.
    if (top < MIN_INLIERS)
      break;
  }
  const u32 runner_up = groups.size() > 1 ? groups[1].inliers : 0;
  const float distance = groups[0].distance;
  const float runner_up_distance = groups.size() > 1 ? groups[1].distance : 0.0f;
  if (report)
  {
    report->runner_up = runner_up;
    report->distance = distance;
    report->runner_up_distance = runner_up_distance;
  }

  // The camera's travel: the pairs that still agree with its motion in the frame before, whatever
  // the groups above took. Far pieces agree with other motions too, within a thousandth of their
  // distance: Rogue Leader's camera flies through a valley 3.4 units a frame, and its terrain
  // pieces 3000 units away also agreed with a still camera, as do the sky's five draws at the
  // camera and the X-wing in front of it. The still group took them, the terrain's pieces left
  // made fewer than 8 pairs, and the camera stood still until the step grew again: the X-wing's
  // 44 draws, still while the camera stood, jumped off their course at each change. Its motion is
  // its pairs' own, as any group's (the travel is the frame before's): the one of theirs that most
  // of them agree with. Taken by the world rule below as any group, and only looked for when that
  // rule could take it (most frames the travel is the largest group's motion: Paper Mario's still
  // camera cost a fifth more matching).
  if (travel && with_distances && distance > 0.0f)
  {
    std::vector<size_t> members;
    double members_distance = 0.0;
    for (size_t i = 0; i < pairs.size(); ++i)
    {
      if (agrees(*travel, pairs[i]))
      {
        members.push_back(i);
        members_distance += distances[i];
      }
    }
    u32 top = 0;
    Affine top_motion{};
    if (members.size() >= MIN_INLIERS && 5 * members.size() >= groups[0].inliers &&
        members_distance >= 2.0 * distance * static_cast<double>(members.size()))
    {
      const size_t member_step = std::max<size_t>(1, members.size() / MAX_GROUP_CANDIDATES);
      for (size_t k = 0; k < members.size(); k += member_step)
      {
        const std::optional<Affine> inverse = InvertAffine(pairs[members[k]].first);
        if (!inverse)
          continue;
        const Affine motion = MultiplyAffine(pairs[members[k]].second, *inverse);
        if (!IsFinite(motion))
          continue;
        u32 inliers = 0;
        for (const size_t j : members)
          inliers += agrees(motion, pairs[j]) ? 1 : 0;
        if (inliers > top)
        {
          top = inliers;
          top_motion = motion;
        }
      }
    }
    if (top >= MIN_INLIERS)
      groups.push_back({top_motion, top, mean_distance(top_motion, members)});
  }
  // The world is the far motion. Characters that run with the camera move alike, each with its
  // parts, and can outnumber the level's pairs (Sonic Heroes: two characters of 20 parts each 70
  // units away, then the level's 20 pieces thousands of units away; up to four characters' groups
  // before it). A close character drawn in many pieces outnumbers a room of a few big ones more
  // (Chibi-Robo: his parts make 86 and 35 pairs about 75 units away, the room's furniture 20 pairs
  // 180 units away): the farthest of the groups with at least 8 pairs and a fifth of the largest's,
  // twice as far as the largest, is the camera, whatever share the largest has.
  if (distance > 0.0f)
  {
    const Group* world = nullptr;
    for (size_t g = 1; g < groups.size(); ++g)
    {
      const Group& group = groups[g];
      if (group.inliers >= MIN_INLIERS && 5 * group.inliers >= groups[0].inliers &&
          group.distance >= 2.0f * distance && (!world || group.distance > world->distance))
      {
        world = &group;
      }
    }
    if (world)
    {
      if (report)
        report->far_world = true;
      return sharpen(CameraMotion{world->motion, world->inliers});
    }
  }
  if (majority)
    return sharpen(*best);
  // Under 30% of the pairs: still the camera when no other motion comes near it (the team's parts
  // turned by their animations agree on nothing much among themselves), or when it explains as
  // many and is twice as far away.
  const bool twice = best->inliers >= 2 * runner_up;
  const bool further = best->inliers >= runner_up && runner_up_distance > 0.0f &&
                       distance >= 2.0f * runner_up_distance;
  if (!twice && !further)
    return std::nullopt;
  return sharpen(*best);
}

// Whether the camera's motion is a cut (the game put the camera elsewhere) rather than its
// travel, against its motion in the frame before (none: unknown): a turn that changed by more than
// 20 degrees, or a step that changed by more than twice the step before and a tenth of the
// scene's distance (scene_distance: the median distance of the viewport's paired draws). Not in
// metres: many games have no units per meter set.
namespace
{
// IsCameraCut with the step's change limited to step_factor times the step before.
bool IsCameraCutAt(const Affine& motion, const Affine* last, float scene_distance,
                   float step_factor)
{
  const Affine& before = last ? *last : IDENTITY_AFFINE;
  constexpr float MAX_DEGREES = 20.0f;
  float step2 = 0.0f, last_step2 = 0.0f;
  for (size_t r = 0; r < 3; ++r)
  {
    const float d = motion[r * 4 + 3] - before[r * 4 + 3];
    step2 += d * d;
    last_step2 += before[r * 4 + 3] * before[r * 4 + 3];
  }
  const float limit = std::max(step_factor * std::sqrt(last_step2), 0.1f * scene_distance);
  // The rotation between them: trace(A * B^T) = 1 + 2 cos(angle).
  float trace = 0.0f;
  for (size_t r = 0; r < 3; ++r)
  {
    for (size_t c = 0; c < 3; ++c)
      trace += motion[r * 4 + c] * before[r * 4 + c];
  }
  const float min_cos = std::cos(MAX_DEGREES * std::numbers::pi_v<float> / 180.0f);
  // NaN: a cut.
  return !(step2 <= limit * limit) || !((trace - 1.0f) * 0.5f >= min_cos);
}
}  // namespace

bool IsCameraCut(const Affine& motion, const Affine* last, float scene_distance)
{
  return IsCameraCutAt(motion, last, scene_distance, 2.0f);
}

const Affine* ContinuedTravel(const CameraTravel& travel, u64 sequence)
{
  const bool known = travel.sequence != 0 && travel.sequence + 1 == sequence;
  return known && travel.cuts == 0 ? &travel.motion : nullptr;
}

bool AdvanceCameraTravel(CameraTravel& travel, const Affine& motion, u64 sequence,
                         float scene_distance)
{
  const bool known = travel.sequence != 0 && travel.sequence + 1 == sequence;
  // After a cut from an unknown travel, its motion or a still camera. Rogue Leader's camera flies
  // 4.9 units a frame from the first frame of a mission: a cut against a still camera with the
  // X-wing 40 units in front of it (a tenth of the scene's distance: 4 units). The travel was
  // dropped at each such cut, so every frame compared with a still camera again: 92 frames in a
  // row drawn without their blends, until the X-wing slowed down. A cut's motion is no travel
  // yet: continued when its step changed by half of it at most, not twice (a cut that takes two
  // frames, each a jump elsewhere).
  const bool cut = known && travel.tentative ?
                       IsCameraCutAt(motion, &travel.motion, scene_distance, 0.5f) &&
                           IsCameraCut(motion, nullptr, scene_distance) :
                       IsCameraCut(motion, known ? &travel.motion : nullptr, scene_distance);
  travel.sequence = sequence;
  // A jump from an unknown motion (a load) is not the travel either, but may start it.
  if (cut && (!known || travel.tentative))
  {
    travel.motion = motion;
    travel.cuts = 0;
    travel.tentative = true;
    return true;
  }
  // The frames after a cut are compared with the travel before it (a cut can take two frames and
  // the frame after it does not continue it), unless the cuts go on: then the camera's travel
  // changed.
  if (cut && travel.cuts < 2)
  {
    ++travel.cuts;
    return true;
  }
  travel.motion = motion;
  travel.cuts = 0;
  travel.tentative = false;
  return cut;
}

bool IsCameraJump(const Affine& motion, float scene_distance)
{
  constexpr float MAX_DEGREES = 60.0f;
  const float step = std::hypot(motion[3], motion[7], motion[11]);
  // trace(R) = 1 + 2 cos(angle).
  const float cos_angle = (motion[0] + motion[5] + motion[10] - 1.0f) * 0.5f;
  const float min_cos = std::cos(MAX_DEGREES * std::numbers::pi_v<float> / 180.0f);
  // NaN: a jump.
  return !(cos_angle >= min_cos) || (scene_distance > 0.0f && !(step <= scene_distance));
}

std::optional<Affine> ProxyTransform(const Affine& matrix, const Affine& current,
                                     const Affine* camera, float scale)
{
  const std::optional<Affine> inverse = InvertAffine(current);
  if (!inverse)
    return std::nullopt;
  Affine motion =
      MultiplyAffine(MultiplyAffine(camera ? *camera : IDENTITY_AFFINE, matrix), *inverse);
  for (size_t r = 0; r < 3; ++r)
    motion[r * 4 + 3] *= scale;
  const Affine result = MultiplyAffine(motion, current);
  if (!IsFinite(result))
    return std::nullopt;
  return result;
}

namespace
{
// The rotation that best moves the points `from` onto `to` about their centres (Horn's quaternion
// method): its quaternion (x, y, z, w with w >= 0) and the centres.
struct RotationFit
{
  std::array<float, 4> q{};
  std::array<double, 3> from_centre{};
  std::array<double, 3> to_centre{};
};

std::optional<RotationFit> FitRotation(std::span<const float> from, std::span<const float> to)
{
  const size_t count = from.size() / 3;
  if (count < 3 || from.size() != to.size())
    return std::nullopt;
  RotationFit fit;
  std::array<double, 3>& p_mean = fit.from_centre;
  std::array<double, 3>& q_mean = fit.to_centre;
  for (size_t i = 0; i < count; ++i)
  {
    for (size_t c = 0; c < 3; ++c)
    {
      p_mean[c] += from[i * 3 + c];
      q_mean[c] += to[i * 3 + c];
    }
  }
  for (size_t c = 0; c < 3; ++c)
  {
    p_mean[c] /= static_cast<double>(count);
    q_mean[c] /= static_cast<double>(count);
  }
  // s[a][b] = sum of p_a * q_b about the centres.
  std::array<std::array<double, 3>, 3> s{};
  for (size_t i = 0; i < count; ++i)
  {
    for (size_t a = 0; a < 3; ++a)
    {
      const double p = from[i * 3 + a] - p_mean[a];
      for (size_t b = 0; b < 3; ++b)
        s[a][b] += p * (to[i * 3 + b] - q_mean[b]);
    }
  }
  // Horn's matrix: its eigenvector of the largest eigenvalue is the rotation (w, x, y, z).
  std::array<std::array<double, 4>, 4> n = {{
      {s[0][0] + s[1][1] + s[2][2], s[1][2] - s[2][1], s[2][0] - s[0][2], s[0][1] - s[1][0]},
      {s[1][2] - s[2][1], s[0][0] - s[1][1] - s[2][2], s[0][1] + s[1][0], s[2][0] + s[0][2]},
      {s[2][0] - s[0][2], s[0][1] + s[1][0], -s[0][0] + s[1][1] - s[2][2], s[1][2] + s[2][1]},
      {s[0][1] - s[1][0], s[2][0] + s[0][2], s[1][2] + s[2][1], -s[0][0] - s[1][1] + s[2][2]},
  }};
  // Cyclic Jacobi: n = v * diag * v^T.
  std::array<std::array<double, 4>, 4> v{};
  for (size_t i = 0; i < 4; ++i)
    v[i][i] = 1.0;
  for (int sweep = 0; sweep < 16; ++sweep)
  {
    double off = 0.0;
    for (size_t i = 0; i < 4; ++i)
    {
      for (size_t j = i + 1; j < 4; ++j)
        off += n[i][j] * n[i][j];
    }
    if (off < 1.0e-24)
      break;
    for (size_t i = 0; i < 4; ++i)
    {
      for (size_t j = i + 1; j < 4; ++j)
      {
        if (std::abs(n[i][j]) < 1.0e-30)
          continue;
        const double theta = (n[j][j] - n[i][i]) / (2.0 * n[i][j]);
        const double t =
            (theta >= 0.0 ? 1.0 : -1.0) / (std::abs(theta) + std::sqrt(theta * theta + 1.0));
        const double c = 1.0 / std::sqrt(t * t + 1.0), sn = t * c;
        for (size_t k = 0; k < 4; ++k)
        {
          const double a = n[k][i], b = n[k][j];
          n[k][i] = c * a - sn * b;
          n[k][j] = sn * a + c * b;
        }
        for (size_t k = 0; k < 4; ++k)
        {
          const double a = n[i][k], b = n[j][k];
          n[i][k] = c * a - sn * b;
          n[j][k] = sn * a + c * b;
        }
        for (size_t k = 0; k < 4; ++k)
        {
          const double a = v[k][i], b = v[k][j];
          v[k][i] = c * a - sn * b;
          v[k][j] = sn * a + c * b;
        }
      }
    }
  }
  std::array<size_t, 4> order = {0, 1, 2, 3};
  std::ranges::sort(order, [&n](size_t a, size_t b) { return n[a][a] > n[b][b]; });
  // Points on a line leave the rotation about it free: two equal largest eigenvalues.
  const double scale = std::abs(n[order[0]][order[0]]) + std::abs(n[order[3]][order[3]]);
  if (!(n[order[0]][order[0]] - n[order[1]][order[1]] > 1.0e-6 * scale))
    return std::nullopt;
  const size_t best = order[0];
  const std::array<double, 4> q = {v[1][best], v[2][best], v[3][best], v[0][best]};
  const double length = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
  // NaN fails.
  if (!(length > 0.0) || !std::isfinite(length))
    return std::nullopt;
  // The short way round from no turn.
  const double sign = q[3] < 0.0 ? -1.0 : 1.0;
  for (size_t i = 0; i < 4; ++i)
    fit.q[i] = static_cast<float>(sign * q[i] / length);
  return fit;
}
}  // namespace

std::optional<Affine> FitRigidMotion(std::span<const float> from, std::span<const float> to,
                                     float max_rms)
{
  const std::optional<RotationFit> fit = FitRotation(from, to);
  if (!fit)
    return std::nullopt;
  const size_t count = from.size() / 3;
  const auto r = RotationFromQuaternion(fit->q);
  Affine m{};
  for (size_t a = 0; a < 3; ++a)
  {
    double t = fit->to_centre[a];
    for (size_t b = 0; b < 3; ++b)
    {
      m[a * 4 + b] = r[a][b];
      t -= r[a][b] * fit->from_centre[b];
    }
    m[a * 4 + 3] = static_cast<float>(t);
  }
  double error2 = 0.0;
  for (size_t i = 0; i < count; ++i)
  {
    for (size_t a = 0; a < 3; ++a)
    {
      double x = m[a * 4 + 3];
      for (size_t b = 0; b < 3; ++b)
        x += static_cast<double>(m[a * 4 + b]) * from[i * 3 + b];
      error2 += (x - to[i * 3 + a]) * (x - to[i * 3 + a]);
    }
  }
  // NaN fails.
  if (!(error2 <= static_cast<double>(max_rms) * max_rms * static_cast<double>(count)) ||
      !IsFinite(m))
  {
    return std::nullopt;
  }
  return m;
}

MeshPieceMotions FindMeshPieceMotions(std::span<const std::span<const float>> now,
                                      std::span<const std::span<const float>> before)
{
  struct Extent
  {
    std::array<float, 3> centre{};
    float size = 0.0f;
  };
  const auto extent_of = [](std::span<const float> positions) {
    Extent extent;
    if (positions.size() < 3)
      return extent;
    std::array<float, 3> low = {positions[0], positions[1], positions[2]}, high = low;
    std::array<double, 3> sum{};
    for (size_t v = 0; v + 2 < positions.size(); v += 3)
    {
      for (size_t k = 0; k < 3; ++k)
      {
        low[k] = std::min(low[k], positions[v + k]);
        high[k] = std::max(high[k], positions[v + k]);
        sum[k] += positions[v + k];
      }
    }
    for (size_t k = 0; k < 3; ++k)
      extent.centre[k] = static_cast<float>(sum[k] / static_cast<double>(positions.size() / 3));
    extent.size = std::hypot(high[0] - low[0], high[1] - low[1], high[2] - low[2]);
    return extent;
  };
  const auto distance = [](const std::array<float, 3>& a, const std::array<float, 3>& b) {
    return std::hypot(a[0] - b[0], a[1] - b[1], a[2] - b[2]);
  };
  std::vector<Extent> before_extents(before.size());
  for (size_t q = 0; q < before.size(); ++q)
    before_extents[q] = extent_of(before[q]);
  std::vector<bool> taken(before.size(), false);
  MeshPieceMotions motions;
  for (u32 p = 0; p < now.size(); ++p)
  {
    const Extent piece = extent_of(now[p]);
    if (!(piece.size > 0.0f))
      continue;
    s32 nearest = -1;
    float nearest_distance = std::numeric_limits<float>::max();
    for (u32 q = 0; q < before.size(); ++q)
    {
      if (taken[q] || before[q].size() != now[p].size())
        continue;
      const float d = distance(before_extents[q].centre, piece.centre);
      if (d < nearest_distance)
      {
        nearest_distance = d;
        nearest = static_cast<s32>(q);
      }
    }
    if (nearest < 0 || nearest_distance > piece.size)
      continue;
    bool ambiguous = false;
    for (u32 q = 0; q < before.size() && !ambiguous; ++q)
    {
      ambiguous =
          static_cast<s32>(q) != nearest && before[q].size() == now[p].size() &&
          distance(before_extents[q].centre, piece.centre) < 1.5f * nearest_distance &&
          distance(before_extents[q].centre, before_extents[nearest].centre) > 0.05f * piece.size;
    }
    if (ambiguous)
      continue;
    taken[nearest] = true;
    if (std::ranges::equal(now[p], before[nearest]))
    {
      ++motions.accounted;
      continue;
    }
    const std::optional<Affine> motion =
        FitRigidMotion(now[p], before[nearest], 0.03f * piece.size);
    if (!motion)
      continue;
    motions.moved.push_back({.piece = p, .centre = piece.centre, .motion = *motion});
    ++motions.accounted;
  }
  return motions;
}

std::optional<VertexTurn> FitVertexTurn(std::span<const float> before, std::span<const float> now)
{
  // SA2B VR's thresholds: a turn of more than 8 degrees, steps spread more than sin 4 degrees of
  // the half size, what the turn leaves at most a quarter of it.
  constexpr size_t SPREAD_SAMPLES = 64;
  constexpr size_t FIT_SAMPLES = 256;
  constexpr float SIN_4_DEGREES = 0.069756474f;
  constexpr float COS_4_DEGREES = 0.99756405f;
  constexpr float MAX_RMS = 0.25f;
  const size_t count = now.size() / 3;
  if (count < 3 || before.size() != now.size())
    return std::nullopt;
  std::array<float, 3> low, high;
  float radius;
  MeshBox(now, &low, &high, &radius);
  if (!(radius > 0.0f))
    return std::nullopt;

  // Only moved: its vertices' steps are the same, give or take what a slight turn spreads.
  {
    const size_t samples = std::min(count, SPREAD_SAMPLES);
    std::vector<std::array<float, 3>> steps(samples);
    std::array<double, 3> mean{};
    for (size_t k = 0; k < samples; ++k)
    {
      const size_t i = k * count / samples;
      for (size_t c = 0; c < 3; ++c)
      {
        steps[k][c] = now[i * 3 + c] - before[i * 3 + c];
        mean[c] += steps[k][c] / static_cast<double>(samples);
      }
    }
    double spread2 = 0.0;
    for (const auto& step : steps)
    {
      double d2 = 0.0;
      for (size_t c = 0; c < 3; ++c)
        d2 += (step[c] - mean[c]) * (step[c] - mean[c]);
      spread2 = std::max(spread2, d2);
    }
    const double limit = static_cast<double>(SIN_4_DEGREES) * radius;
    if (!(spread2 > limit * limit))
      return std::nullopt;
  }

  const size_t samples = std::min(count, FIT_SAMPLES);
  std::vector<float> from(samples * 3), to(samples * 3);
  for (size_t k = 0; k < samples; ++k)
  {
    const size_t i = k * count / samples;
    for (size_t c = 0; c < 3; ++c)
    {
      from[k * 3 + c] = before[i * 3 + c];
      to[k * 3 + c] = now[i * 3 + c];
    }
  }
  const std::optional<RotationFit> fit = FitRotation(from, to);
  if (!fit || !(fit->q[3] < COS_4_DEGREES))
    return std::nullopt;
  const auto r = RotationFromQuaternion(fit->q);
  double error2 = 0.0;
  for (size_t k = 0; k < samples; ++k)
  {
    for (size_t a = 0; a < 3; ++a)
    {
      double x = fit->to_centre[a] - to[k * 3 + a];
      for (size_t b = 0; b < 3; ++b)
        x += r[a][b] * (from[k * 3 + b] - fit->from_centre[b]);
      error2 += x * x;
    }
  }
  const double max_rms = static_cast<double>(MAX_RMS) * radius;
  // NaN fails.
  if (!(error2 <= max_rms * max_rms * static_cast<double>(samples)))
    return std::nullopt;

  VertexTurn turn;
  turn.q = fit->q;
  for (size_t c = 0; c < 3; ++c)
  {
    turn.from_centre[c] = static_cast<float>(fit->from_centre[c]);
    turn.to_centre[c] = static_cast<float>(fit->to_centre[c]);
  }
  // Slerp keeps the angular speed; nearly no turn is blended in a line.
  if (turn.q[3] < 0.9995f)
  {
    turn.angle = std::acos(std::min(turn.q[3], 1.0f));
    turn.inv_sin = 1.0f / std::sin(turn.angle);
  }
  return turn;
}

VertexTurnAt EvaluateVertexTurn(const VertexTurn& turn, float weight)
{
  VertexTurnAt at;
  const float w = std::clamp(weight, 0.0f, 1.0f);
  float a = 1.0f - w, b = w;
  if (turn.inv_sin > 0.0f)
  {
    a = std::sin((1.0f - w) * turn.angle) * turn.inv_sin;
    b = std::sin(w * turn.angle) * turn.inv_sin;
  }
  // From no turn (0, 0, 0, 1) to q.
  std::array<float, 4> part = {b * turn.q[0], b * turn.q[1], b * turn.q[2], a + b * turn.q[3]};
  const float length =
      std::sqrt(part[0] * part[0] + part[1] * part[1] + part[2] * part[2] + part[3] * part[3]);
  for (float& v : part)
    v /= length > 0.0f ? length : 1.0f;
  at.part = RotationFromQuaternion(part);
  const auto whole = RotationFromQuaternion(turn.q);
  for (size_t i = 0; i < 3; ++i)
  {
    for (size_t j = 0; j < 3; ++j)
      at.whole_inverse[i][j] = whole[j][i];
    at.centre[i] = turn.from_centre[i] + (turn.to_centre[i] - turn.from_centre[i]) * w;
  }
  at.weight = w;
  return at;
}

std::array<float, 3> TurnPosition(const VertexTurn& turn, const VertexTurnAt& at,
                                  const std::array<float, 3>& before,
                                  const std::array<float, 3>& now)
{
  std::array<float, 3> local;
  for (size_t i = 0; i < 3; ++i)
  {
    const float then = before[i] - turn.from_centre[i];
    float turned_back = 0.0f;
    for (size_t j = 0; j < 3; ++j)
      turned_back += at.whole_inverse[i][j] * (now[j] - turn.to_centre[j]);
    local[i] = then + (turned_back - then) * at.weight;
  }
  std::array<float, 3> p;
  for (size_t i = 0; i < 3; ++i)
  {
    p[i] = at.centre[i] + at.part[i][0] * local[0] + at.part[i][1] * local[1] +
           at.part[i][2] * local[2];
  }
  return p;
}

std::array<float, 3> TurnNormal(const VertexTurnAt& at, const std::array<float, 3>& before,
                                const std::array<float, 3>& now)
{
  std::array<float, 3> local;
  for (size_t i = 0; i < 3; ++i)
  {
    float turned_back = 0.0f;
    for (size_t j = 0; j < 3; ++j)
      turned_back += at.whole_inverse[i][j] * now[j];
    local[i] = before[i] + (turned_back - before[i]) * at.weight;
  }
  std::array<float, 3> n;
  for (size_t i = 0; i < 3; ++i)
    n[i] = at.part[i][0] * local[0] + at.part[i][1] * local[1] + at.part[i][2] * local[2];
  return n;
}

bool CameraBlend::Prepare(const Affine& motion)
{
  const std::optional<Affine> inverse = InvertAffine(motion);
  if (!inverse)
    return false;
  m_translation = Translation(motion);
  return PrepareAffinePair(*inverse, IDENTITY_AFFINE, {}, false, &m_pair);
}

Affine CameraBlend::Evaluate(float weight) const
{
  if (weight >= 1.0f)
    return IDENTITY_AFFINE;
  // The view at w is [L(w) | -(1 - w) L(w) t] relative to the current one, with L the blended
  // inverse turn and t the motion's translation: the camera's position moves on the segment
  // between its two positions in the world while it turns.
  Affine k = EvaluateAffinePair(m_pair, IDENTITY_AFFINE, weight);
  const float w = std::max(weight, 0.0f);
  for (size_t r = 0; r < 3; ++r)
  {
    k[r * 4 + 3] = -(1.0f - w) * (k[r * 4] * m_translation[0] + k[r * 4 + 1] * m_translation[1] +
                                  k[r * 4 + 2] * m_translation[2]);
  }
  return k;
}

namespace
{
double RowsDistanceSquared(const MatchEntry& a, const MatchEntry& b)
{
  double sum = 0.0;
  u32 count = 0;
  for (u64 mask = b.rows_mask; mask != 0; mask &= mask - 1)
  {
    const u32 row = static_cast<u32>(std::countr_zero(mask));
    for (u32 k = 0; k < 3 && row + k < 64; ++k)
    {
      for (size_t c = 0; c < 4; ++c)
      {
        const double d = static_cast<double>(a.rows[row + k][c]) - b.rows[row + k][c];
        sum += d * d;
      }
    }
    ++count;
  }
  if (count == 0 || !std::isfinite(sum))
    return std::numeric_limits<double>::infinity();
  return sum / count;
}

// Whether two one-matrix transforms scale each axis alike, within a factor of 1.5.
bool SameScale(const Affine& a, const Affine& b)
{
  constexpr float RATIO = 1.5f;
  for (size_t c = 0; c < 3; ++c)
  {
    const float sa = std::hypot(a[c], a[4 + c], a[8 + c]);
    const float sb = std::hypot(b[c], b[4 + c], b[8 + c]);
    if (!(std::max(sa, sb) <= RATIO * std::min(sa, sb)))
      return false;
  }
  return true;
}

// Whether two one-matrix transforms point each axis alike, within about 10 degrees (the axes'
// directions; SameScale compares their lengths). Sonic Adventure 2's Meteor Herd draws the wall
// around its arena as one mesh four times, a quarter turn apart about one origin: each quarter is
// in place with all four by its translation.
bool SameOrientation(const Affine& a, const Affine& b)
{
  return AxesWithin(a, b, 0.985f);
}

// How far apart two draws are, for pairing look-alike draws; infinity when they cannot pair.
// same_scale: one-matrix draws pair only when their matrices scale each axis alike (SameScale):
// the passes that pair another mesh or material. Chibi-Robo's drawer fronts and their knobs share
// a material, the knob's matrix a quarter of the front's scale; with the camera panning a knob was
// the closer partner of its front, and each was drawn between the other's matrix and its own (the
// knob four times its size). The previous transform, not its prediction: a prediction made from
// such a pair is as wrong, and kept the pairs crossed frame after frame.
double EntryDistance(const MatchEntry& previous, const MatchEntry& current,
                     const TranslationGate& gate, bool same_scale)
{
  if (previous.indexed != current.indexed)
    return std::numeric_limits<double>::infinity();
  if (current.indexed)
  {
    if (previous.rows_mask != current.rows_mask || !previous.rows || !current.rows)
      return std::numeric_limits<double>::infinity();
    return RowsDistanceSquared(previous, current);
  }
  const Affine& from = previous.has_prediction ? previous.predicted : previous.transform;
  if (!gate.Allows(Translation(from), Translation(current.transform)))
    return std::numeric_limits<double>::infinity();
  if (same_scale && !SameScale(previous.transform, current.transform))
    return std::numeric_limits<double>::infinity();
  if (gate.same_orientation && !SameOrientation(from, current.transform))
    return std::numeric_limits<double>::infinity();
  return AffineDistanceSquared(from, current.transform);
}

struct Edge
{
  double distance;
  u32 previous;
  u32 current;
};

// Where a draw is, for the grid of a large group: a one-matrix draw's translation (a previous
// draw's prediction when it has one, as EntryDistance compares), a palette's first matrix's.
std::optional<std::array<float, 3>> EntryPosition(const MatchEntry& e, bool previous_side)
{
  std::array<float, 3> position;
  if (e.indexed)
  {
    if (e.rows_mask == 0 || !e.rows)
      return std::nullopt;
    const u32 row = static_cast<u32>(std::countr_zero(e.rows_mask));
    if (row + 3 > 64)
      return std::nullopt;
    position = {e.rows[row][3], e.rows[row + 1][3], e.rows[row + 2][3]};
  }
  else
  {
    position = Translation(previous_side && e.has_prediction ? e.predicted : e.transform);
  }
  if (!std::ranges::all_of(position, [](float v) { return std::isfinite(v); }))
    return std::nullopt;
  return position;
}

// The cells at a ring around a cell (the shell of the cube of side 2 ring + 1), ring 0 to 4.
const std::vector<std::array<s32, 3>>& RingShell(s32 ring)
{
  static const std::array<std::vector<std::array<s32, 3>>, 5> shells = [] {
    std::array<std::vector<std::array<s32, 3>>, 5> out;
    for (s32 r = 0; r < static_cast<s32>(out.size()); ++r)
    {
      for (s32 dx = -r; dx <= r; ++dx)
      {
        for (s32 dy = -r; dy <= r; ++dy)
        {
          for (s32 dz = -r; dz <= r; ++dz)
          {
            if (std::max({std::abs(dx), std::abs(dy), std::abs(dz)}) == r)
              out[r].push_back({dx, dy, dz});
          }
        }
      }
    }
    return out;
  }();
  return shells[std::clamp<s32>(ring, 0, static_cast<s32>(shells.size()) - 1)];
}

// How far a draw now at `position` can have come from under the gate: its limit at the draw's
// distance, or at the previous place's when that is further (TranslationGate::Allows).
float GateReach(const TranslationGate& gate, const std::array<float, 3>& position)
{
  const float distance =
      std::sqrt(position[0] * position[0] + position[1] * position[1] + position[2] * position[2]);
  // Moving further away, a draw's own step widens its limit: no bound past a relative half.
  if (!(gate.relative < 0.5f))
    return std::numeric_limits<float>::infinity();
  const float relative = std::max(gate.relative, 0.0f);
  return std::max(gate.base, relative * distance) / (1.0f - relative);
}

// The candidate pairs of a group too large to compare pair by pair (Wind Waker draws ~300 grass
// clumps alike): each current draw against the previous draws in the grid cells around it, ring
// by ring until it has a few, the cells about one draw each.
void NearbyEdges(std::span<const MatchEntry> previous, std::span<const MatchEntry> current,
                 std::span<const u32> group_previous, std::span<const u32> group_current,
                 const TranslationGate& gate, bool same_scale, std::vector<Edge>* edges)
{
  std::array<float, 3> low, high;
  low.fill(std::numeric_limits<float>::infinity());
  high.fill(-std::numeric_limits<float>::infinity());
  std::vector<std::pair<u32, std::array<float, 3>>> placed;
  placed.reserve(group_previous.size());
  for (const u32 p : group_previous)
  {
    const std::optional<std::array<float, 3>> position = EntryPosition(previous[p], true);
    if (!position)
      continue;
    placed.emplace_back(p, *position);
    for (size_t k = 0; k < 3; ++k)
    {
      low[k] = std::min(low[k], (*position)[k]);
      high[k] = std::max(high[k], (*position)[k]);
    }
  }
  if (placed.empty())
    return;
  const float extent = std::max({high[0] - low[0], high[1] - low[1], high[2] - low[2]});
  const float cell = std::max(extent / std::cbrt(static_cast<float>(placed.size())), 1.0e-3f);
  const auto cell_of = [&low, cell](const std::array<float, 3>& position) {
    std::array<s32, 3> c;
    for (size_t k = 0; k < 3; ++k)
    {
      c[k] =
          static_cast<s32>(std::clamp(std::floor((position[k] - low[k]) / cell), -1.0e6f, 1.0e6f));
    }
    return c;
  };
  const auto key_of = [](const std::array<s32, 3>& c) {
    constexpr s32 BIAS = 1 << 20;
    return static_cast<u64>(c[0] + BIAS) | static_cast<u64>(c[1] + BIAS) << 21 |
           static_cast<u64>(c[2] + BIAS) << 42;
  };
  std::unordered_map<u64, std::vector<u32>> cells;
  for (const auto& [p, position] : placed)
    cells[key_of(cell_of(position))].push_back(p);

  constexpr s32 MAX_RING = 4;
  constexpr u32 ENOUGH = 4;
  // A cell holds about one draw by construction. Many more are draws at one place: one-matrix
  // meshes past the copy budget all sit at their identity matrix's origin (Wind Waker: hundreds,
  // whose every pair compared and sorted took 25 ms a frame).
  constexpr size_t CROWDED_CELL = 32;
  // A draw's candidates: its nearest few (the pairing takes the closest first; the rest of a
  // draw's list is reached only when draws nearer to those have taken them all).
  constexpr size_t MAX_CANDIDATES = 8;
  // Where a crowded cell's pairing in order stands (its key -> the next of its previous draws).
  std::unordered_map<u64, size_t> crowded_next;
  std::vector<Edge> candidates;
  const auto keep_nearest = [&candidates, edges] {
    if (candidates.size() > MAX_CANDIDATES)
    {
      std::ranges::nth_element(candidates, candidates.begin() + MAX_CANDIDATES, {},
                               &Edge::distance);
      candidates.resize(MAX_CANDIDATES);
    }
    edges->insert(edges->end(), candidates.begin(), candidates.end());
  };
  for (const u32 c : group_current)
  {
    const std::optional<std::array<float, 3>> position = EntryPosition(current[c], false);
    if (!position)
      continue;
    const std::array<s32, 3> center = cell_of(*position);
    const u64 center_key = key_of(center);
    candidates.clear();
    if (const auto own = cells.find(center_key);
        own != cells.end() && own->second.size() > CROWDED_CELL)
    {
      // Draws at one place: the alike ones (the same transform), told apart by nothing but
      // their order, pair in it, as the game draws them. One unlike them (an object at the
      // origin) compares with them all.
      size_t& next = crowded_next[center_key];
      constexpr size_t LOOKAHEAD = 4;
      bool paired = false;
      for (size_t j = next; j < own->second.size() && j < next + LOOKAHEAD && !paired; ++j)
      {
        const u32 p = own->second[j];
        if (EntryDistance(previous[p], current[c], gate, same_scale) == 0.0)
        {
          edges->push_back({0.0, p, c});
          next = j + 1;
          paired = true;
        }
      }
      if (!paired)
      {
        for (const u32 p : own->second)
        {
          const double d = EntryDistance(previous[p], current[c], gate, same_scale);
          if (std::isfinite(d))
            candidates.push_back({d, p, c});
        }
        keep_nearest();
      }
      continue;
    }
    // No ring further than the gate lets a draw move: in the close phase (a sixth of the gate) that
    // is usually the cells next to its own. Searching four rings for every draw of a group whose
    // previous draws were mostly paired already took 5 ms a frame (Sonic Adventure 2's Crazy
    // Gadget, 1100 draws).
    const float reach = GateReach(gate, *position);
    // A draw within it is at most this many cells away on each axis (across a border too).
    const s32 rings = static_cast<s32>(
        std::min<float>(static_cast<float>(MAX_RING), std::floor(reach / cell) + 1.0f));
    for (s32 ring = 0; ring <= rings; ++ring)
    {
      for (const std::array<s32, 3>& offset : RingShell(ring))
      {
        const auto it = cells.find(
            key_of({center[0] + offset[0], center[1] + offset[1], center[2] + offset[2]}));
        if (it == cells.end())
          continue;
        for (const u32 p : it->second)
        {
          const double d = EntryDistance(previous[p], current[c], gate, same_scale);
          if (std::isfinite(d))
            candidates.push_back({d, p, c});
        }
      }
      // The ring around its own cell too: the closest may lie just across a border.
      if (ring >= 1 && candidates.size() >= ENOUGH)
        break;
    }
    keep_nearest();
  }
}
constexpr size_t MAX_ASSIGNED = 4;

// Two to four look-alikes, as many in both frames (SA2B VR's Group): the permutation of the
// previous draws (group_previous[order[k]] pairs with group_current[k]) whose pairs are the
// closest in total plus the least spread of their steps about their mean, every pair within the
// gate. Pieces of one object take the same step: nearest first crossed them when the object moved
// further than they are apart. The first permutation tried is the submission order, which keeps
// ties. A pair's distance is the transforms' (EntryDistance: pieces of one model often share their
// matrix's origin and differ by rotation; by their positions alone they all tied, and Crazy
// Gadget's wall panels opened seams); a step runs from the previous draw's predicted place.
std::optional<std::array<u32, MAX_ASSIGNED>>
BestAssignment(std::span<const MatchEntry> previous, std::span<const MatchEntry> current,
               std::span<const u32> group_previous, std::span<const u32> group_current,
               const TranslationGate& gate, bool same_scale)
{
  const size_t n = group_current.size();
  if (n < 2 || n > MAX_ASSIGNED || group_previous.size() != n)
    return std::nullopt;
  std::array<std::array<float, 3>, MAX_ASSIGNED> from, to;
  for (size_t k = 0; k < n; ++k)
  {
    const std::optional<std::array<float, 3>> p = EntryPosition(previous[group_previous[k]], true);
    const std::optional<std::array<float, 3>> c = EntryPosition(current[group_current[k]], false);
    if (!p || !c)
      return std::nullopt;
    from[k] = *p;
    to[k] = *c;
  }
  std::array<u32, MAX_ASSIGNED> order = {0, 1, 2, 3};
  std::optional<std::array<u32, MAX_ASSIGNED>> best;
  double best_cost = std::numeric_limits<double>::infinity();
  do
  {
    std::array<std::array<double, 3>, MAX_ASSIGNED> steps;
    std::array<double, 3> mean{};
    double cost = 0.0;
    bool within = true;
    for (size_t k = 0; k < n && within; ++k)
    {
      const double distance = EntryDistance(previous[group_previous[order[k]]],
                                            current[group_current[k]], gate, same_scale);
      within = std::isfinite(distance);
      for (size_t c = 0; c < 3; ++c)
      {
        steps[k][c] = static_cast<double>(to[k][c]) - from[order[k]][c];
        mean[c] += steps[k][c] / static_cast<double>(n);
      }
      cost += std::sqrt(distance);
    }
    if (!within)
      continue;
    for (size_t k = 0; k < n; ++k)
    {
      double spread2 = 0.0;
      for (size_t c = 0; c < 3; ++c)
        spread2 += (steps[k][c] - mean[c]) * (steps[k][c] - mean[c]);
      cost += std::sqrt(spread2);
    }
    if (cost < best_cost)
    {
      best_cost = cost;
      best = order;
    }
  } while (std::next_permutation(order.begin(), order.begin() + n));
  return best;
}
}  // namespace

std::vector<s32> MatchFrames(std::span<const MatchEntry> previous,
                             std::span<const MatchEntry> current, const TranslationGate& gate)
{
  std::vector<s32> match(current.size(), -1);
  std::vector<bool> previous_taken(previous.size(), false);
  struct Group
  {
    std::vector<u32> previous;
    std::vector<u32> current;
  };
  std::unordered_map<u64, Group> groups;
  std::vector<Edge> edges;

  enum class Pass
  {
    Combined,
    Geometry,
    Stable,
    Family,
    Shape,
    Mesh,
    Form,
    // In place only, last.
    PlaceShape
  };
  const auto key_of = [](const MatchEntry& e, Pass pass) {
    switch (pass)
    {
    case Pass::Combined:
      return e.combined;
    case Pass::Geometry:
      return e.geometry;
    case Pass::Stable:
      return e.stable;
    case Pass::Family:
      // One-matrix draws only: a palette's rows belong to its mesh.
      return e.indexed ? 0 : e.family;
    case Pass::Shape:
      return e.indexed ? 0 : e.shape;
    case Pass::Mesh:
      // A draw whose state changed for a few frames (a flash) is still its mesh.
      return e.mesh;
    case Pass::Form:
      // Last: a draw whose material changed while its vertex arrays moved is still its form.
      return e.form;
    case Pass::PlaceShape:
    default:
      return e.indexed ? 0 : e.place_shape;
    }
  };

  // Draws found where their predecessor was expected, by another identity than the full one
  // (combined), first: a still object whose look changed is its own successor before a neighbour
  // that took on its new look pairs with it by its full identity, a few units away (Paper Mario's
  // crowd of X-Nauts, each stepping through four poses a frame apart, so that a neighbour always
  // held the pose an X-Naut takes next: they slid between neighbours). In place, a one-matrix
  // draw pairs by its shape too, last (a pose is another texture and quad width, another mesh).
  // Not a draw with one of its full identity in place, nor that one: they pair in the close phase
  // as without this phase, among the same candidates (an object drawn twice at one place, a base
  // and an overlay, pairs each draw with its own; a new row of grass beside the rows in place
  // finds its candidates taken, not the row that left the view).
  // Then close partners, whatever the pass: a draw whose identity changed (a strip whose length
  // changes every frame) finds its own successor by family before a look-alike of another object
  // within the full gate takes its place (Sonic Heroes' Power Plant: the bolts of two enemies 113
  // units apart crossed, and the wrong pair's prediction crossed the next frame's too). Then
  // within the full gate, the draws that had no close candidate at all (a fast object without a
  // prediction); not those whose close candidates went to closer draws (a new row of grass, a new
  // bolt), which would take whatever is left within the gate.
  enum class Phase
  {
    InPlace,
    Close,
    Full
  };
  // In place: within float noise of the expected place, its axes turned the same way (look-alikes
  // drawn a quarter turn apart about one origin are each in place with all of them).
  constexpr float IN_PLACE = 1.0e-5f;
  const TranslationGate in_place{gate.base * IN_PLACE, IN_PLACE, true};
  const TranslationGate tight{gate.base / 6.0f, gate.relative / 6.0f};
  // The one-matrix draws that have one of the other frame in place, the only ones in that phase
  // (the draws sorted by x, a few compared each): the passes over every draw cost a third more
  // matching while the camera moved and nothing was in place (Twilight Princess, 1450 draws), and
  // a fifth more in still scenes where the full identity's pairs were made twice (Wind Waker).
  // Not a place many draws share (meshes past the copy budget at their identity matrix's origin):
  // those pair in order in the close phase.
  std::vector<bool> previous_in_place(previous.size(), false);
  std::vector<bool> current_in_place(current.size(), false);
  {
    std::vector<bool> previous_same(previous.size(), false);
    std::vector<bool> current_same(current.size(), false);
    constexpr std::ptrdiff_t MAX_AT_ONE_PLACE = 64;
    std::vector<std::pair<float, u32>> by_x;
    by_x.reserve(previous.size());
    for (u32 p = 0; p < previous.size(); ++p)
    {
      const MatchEntry& e = previous[p];
      const float x = Translation(e.has_prediction ? e.predicted : e.transform)[0];
      if (!e.indexed && std::isfinite(x))
        by_x.emplace_back(x, p);
    }
    std::ranges::sort(by_x);
    for (u32 c = 0; c < current.size(); ++c)
    {
      if (current[c].indexed)
        continue;
      const std::array<float, 3> t = Translation(current[c].transform);
      // The gate's limit at twice the draw's distance: a previous place up to that far.
      const float reach =
          2.0f * std::max(in_place.base, in_place.relative * std::hypot(t[0], t[1], t[2]));
      if (!std::isfinite(reach))
        continue;
      const auto first =
          std::ranges::lower_bound(by_x, t[0] - reach, {}, &std::pair<float, u32>::first);
      const auto last = std::ranges::upper_bound(first, by_x.end(), t[0] + reach, {},
                                                 &std::pair<float, u32>::first);
      if (last - first > MAX_AT_ONE_PLACE)
        continue;
      for (auto it = first; it != last; ++it)
      {
        const MatchEntry& e = previous[it->second];
        const Affine& from = e.has_prediction ? e.predicted : e.transform;
        if (in_place.Allows(Translation(from), t) && SameOrientation(from, current[c].transform))
        {
          current_in_place[c] = true;
          previous_in_place[it->second] = true;
          if (current[c].combined != 0 && e.combined == current[c].combined)
          {
            current_same[c] = true;
            previous_same[it->second] = true;
          }
        }
      }
    }
    for (u32 c = 0; c < current.size(); ++c)
      current_in_place[c] = current_in_place[c] && !current_same[c];
    for (u32 p = 0; p < previous.size(); ++p)
      previous_in_place[p] = previous_in_place[p] && !previous_same[p];
  }
  std::vector<bool> had_close(current.size(), false);
  for (const Phase phase : {Phase::InPlace, Phase::Close, Phase::Full})
  {
    const bool close_phase = phase != Phase::Full;
    const TranslationGate& phase_gate =
        phase == Phase::InPlace ? in_place : (close_phase ? tight : gate);
    for (Pass pass : {Pass::Combined, Pass::Geometry, Pass::Stable, Pass::Family, Pass::Shape,
                      Pass::Mesh, Pass::Form, Pass::PlaceShape})
    {
      // In place: not by the full identity (above); by a one-matrix draw's shape, only there.
      if ((phase == Phase::InPlace && pass == Pass::Combined) ||
          (phase != Phase::InPlace && pass == Pass::PlaceShape))
      {
        continue;
      }
      // Another mesh or material: one scale (EntryDistance).
      const bool same_scale = pass == Pass::Family || pass == Pass::Shape || pass == Pass::Mesh ||
                              pass == Pass::Form || pass == Pass::PlaceShape;
      groups.clear();
      for (u32 i = 0; i < current.size(); ++i)
      {
        // By shape only as close partners: without its textures a mesh has look-alikes
        // everywhere. Not a named draw: paired within its own object.
        if (pass == Pass::Shape && !close_phase && !current[i].named)
          continue;
        if (phase == Phase::InPlace && !current_in_place[i])
          continue;
        const u64 key = key_of(current[i], pass);
        if (match[i] < 0 && key != 0 && (close_phase || !had_close[i]))
          groups[key].current.push_back(i);
      }
      if (groups.empty())
        continue;
      for (u32 i = 0; i < previous.size(); ++i)
      {
        if (previous_taken[i] || (phase == Phase::InPlace && !previous_in_place[i]))
          continue;
        const auto it = groups.find(key_of(previous[i], pass));
        if (it != groups.end())
          it->second.previous.push_back(i);
      }

      for (auto& [key, group] : groups)
      {
        if (group.previous.empty())
          continue;
        // One of each: the same draw, when it is within the gate. Past it, both stay for the later
        // passes: strips whose length changes every frame (Sonic Heroes' electric bolts, 31 or 37
        // indices) put one bolt of each of two enemies in a group, and pairing them across left
        // both bolts unblended. Not by family or shape: one draw going and another of the same
        // material or shape coming are not one.
        if (group.previous.size() == 1 && group.current.size() == 1 && pass != Pass::Family &&
            pass != Pass::Shape && pass != Pass::PlaceShape)
        {
          const u32 p = group.previous[0], c = group.current[0];
          if (previous[p].indexed == current[c].indexed &&
              (!current[c].indexed || previous[p].rows_mask == current[c].rows_mask) &&
              std::isfinite(EntryDistance(previous[p], current[c], phase_gate, same_scale)))
          {
            match[c] = static_cast<s32>(p);
            previous_taken[p] = true;
            had_close[c] = true;
          }
          continue;
        }

        // Two to four look-alikes, as many in both frames: as a whole (BestAssignment).
        if (const std::optional<std::array<u32, MAX_ASSIGNED>> order = BestAssignment(
                previous, current, group.previous, group.current, phase_gate, same_scale))
        {
          for (size_t k = 0; k < group.current.size(); ++k)
          {
            const u32 p = group.previous[(*order)[k]], c = group.current[k];
            match[c] = static_cast<s32>(p);
            previous_taken[p] = true;
            had_close[c] = true;
          }
          continue;
        }

        // Look-alike draws (crowds, item boxes, speed lines, grass): the closest transforms pair
        // first; in a large group, each with those around it.
        edges.clear();
        if (group.previous.size() * group.current.size() <= MAX_GROUP_EDGES)
        {
          for (const u32 c : group.current)
          {
            for (const u32 p : group.previous)
            {
              const double d = EntryDistance(previous[p], current[c], phase_gate, same_scale);
              if (std::isfinite(d))
                edges.push_back({d, p, c});
            }
          }
        }
        else
        {
          NearbyEdges(previous, current, group.previous, group.current, phase_gate, same_scale,
                      &edges);
        }
        if (close_phase)
        {
          for (const Edge& e : edges)
            had_close[e.current] = true;
        }
        std::ranges::sort(edges, [](const Edge& a, const Edge& b) {
          return a.distance < b.distance ||
                 (a.distance == b.distance &&
                  (a.current < b.current || (a.current == b.current && a.previous < b.previous)));
        });
        std::vector<std::pair<u32, u32>> closest;
        double closest_cost = 0.0;
        for (const Edge& e : edges)
        {
          if (match[e.current] >= 0 || previous_taken[e.previous])
            continue;
          match[e.current] = static_cast<s32>(e.previous);
          previous_taken[e.previous] = true;
          closest.emplace_back(e.previous, e.current);
          closest_cost += e.distance;
        }
        // As many in both frames: the game may draw them in the same order (a character's two
        // shoes, whose closest pairs cross as the feet pass each other). That order, when it
        // pairs them all closer in total. Not in a large group: draws leaving and entering the
        // view shift the order (grass).
        if (group.previous.size() == group.current.size() &&
            group.previous.size() * group.current.size() <= MAX_GROUP_EDGES)
        {
          double ordered_cost = 0.0;
          for (size_t i = 0; i < group.current.size() && std::isfinite(ordered_cost); ++i)
          {
            ordered_cost += EntryDistance(previous[group.previous[i]], current[group.current[i]],
                                          phase_gate, same_scale);
          }
          if (std::isfinite(ordered_cost) &&
              (closest.size() < group.current.size() || ordered_cost <= closest_cost))
          {
            for (const auto& [p, c] : closest)
            {
              match[c] = -1;
              previous_taken[p] = false;
            }
            for (size_t i = 0; i < group.current.size(); ++i)
            {
              match[group.current[i]] = static_cast<s32>(group.previous[i]);
              previous_taken[group.previous[i]] = true;
            }
          }
        }
      }
    }
  }

  return match;
}

void PlaybackClock::BeginScene(u64 boundary_ns, u64 interval_ns, u64 seal_ns, bool continuous)
{
  if (!continuous || boundary_ns <= m_newest_boundary || seal_ns < m_seal_time)
  {
    m_anchored = false;
    m_early_cycles = 0;
    m_late_cycles = 0;
  }
  else
  {
    m_early_cycles = PushCycle(m_early_cycles, m_cycle_early);
    m_late_cycles = PushCycle(m_late_cycles, m_cycle_late);
    if (m_cycle_from_start != NONE)
    {
      m_from_start.Add(m_cycle_from_start);
      m_to_end.Add(m_cycle_to_end);
    }
  }
  m_cycle_early = false;
  m_cycle_late = false;
  m_cycle_from_start = NONE;
  m_cycle_to_end = NONE;
  m_newest_boundary = boundary_ns;
  m_interval = interval_ns;
  m_seal_time = seal_ns;
}

u64 PlaybackClock::SampleTime(u64 display_ns, u64 period_ns, u64 now_ns)
{
  if (m_newest_boundary == 0 || m_interval == 0)
    return 0;
  const s64 interval = static_cast<s64>(m_interval);
  const s64 start = static_cast<s64>(m_newest_boundary);
  const s64 render = static_cast<s64>(now_ns);
  s64 scene;
  if (!m_anchored || render < m_last_render)
  {
    scene = start + std::clamp<s64>(render - static_cast<s64>(m_seal_time), 0, interval);
    m_anchored = true;
    m_pending = 0;
    StartWindow(render);
  }
  else
  {
    const s64 period = period_ns != 0 ? static_cast<s64>(period_ns) : DEFAULT_PERIOD_NS;
    s64 step = render - m_last_render;
    if (display_ns != 0 && m_last_display != 0)
    {
      const s64 display_step = static_cast<s64>(display_ns) - static_cast<s64>(m_last_display);
      const s64 periods = display_step >= 0 ? (display_step + period / 2) / period : 0;
      if (display_step == 0)
      {
        // The same display time again shows the same scene.
        step = 0;
      }
      else if (display_step < 0 || std::llabs(display_step - periods * period) > period / 16)
      {
        ++m_diagnostics.display_irregular;
      }
      else if (std::llabs(display_step - step) > period * 3 / 4)
      {
        ++m_diagnostics.horizon_jumps;
      }
      else
      {
        step = display_step;
      }
    }
    scene = m_scene + step;
    if (m_pending != 0)
    {
      const s64 limit = period / 50;
      const s64 shift = std::max(std::clamp(m_pending, -limit, limit), -step);
      scene += shift;
      m_pending -= shift;
      ++m_diagnostics.shifted;
      m_adjusted_in_window = true;
    }
    if (scene < start - interval)
    {
      // More than a whole frame behind (the game got faster): rejoin the newest blend.
      scene = start;
      m_pending = 0;
      m_adjusted_in_window = true;
    }
    else if (scene < start - SNAP_NS)
    {
      m_cycle_early = true;
      if (Persistent(m_early_cycles, m_late_cycles != 0 || m_cycle_late))
        Snap(scene, start);
    }
    else if (scene > start + interval + SNAP_NS)
    {
      m_cycle_late = true;
      if (Persistent(m_late_cycles, m_early_cycles != 0 || m_cycle_early))
        Snap(scene, start + interval);
    }
  }
  m_last_render = render;
  m_last_display = display_ns;
  m_scene = scene;

  const s64 from_start = scene - start;
  const s64 to_end = start + interval - scene;
  m_cycle_from_start = std::min(m_cycle_from_start, from_start);
  m_cycle_to_end = std::min(m_cycle_to_end, to_end);
  m_diagnostics.min_from_start = std::min(m_diagnostics.min_from_start, from_start);
  m_diagnostics.min_to_end = std::min(m_diagnostics.min_to_end, to_end);
  if (render - m_window_start >= WINDOW_NS)
  {
    if (!m_adjusted_in_window && m_from_start.Full() && m_to_end.Full())
    {
      const s64 imbalance = (m_to_end.Value() - m_from_start.Value()) / 2;
      if (std::llabs(imbalance) > DEADBAND_NS)
        m_pending = imbalance;
    }
    StartWindow(render);
  }
  return static_cast<u64>(std::max<s64>(scene, 1));
}

PlaybackClock::Diagnostics PlaybackClock::TakeDiagnostics()
{
  const Diagnostics taken = m_diagnostics;
  m_diagnostics = {};
  return taken;
}

void PlaybackClock::SixthLowest::Add(s64 value)
{
  u32 at = std::min(count, RANK);
  while (at > 0 && lowest[at - 1] > value)
  {
    if (at < RANK)
      lowest[at] = lowest[at - 1];
    --at;
  }
  if (at < RANK)
    lowest[at] = value;
  ++count;
}

u32 PlaybackClock::PushCycle(u32 history, bool clamped)
{
  return ((history << 1) | (clamped ? 1u : 0u)) & ((1u << SNAP_CYCLES) - 1);
}

bool PlaybackClock::Persistent(u32 history, bool other_side)
{
  u32 clamps = 1;
  for (u32 bits = history & ((1u << (SNAP_CYCLES - 1)) - 1); bits != 0; bits &= bits - 1)
    ++clamps;
  return !other_side && clamps >= SNAP_CLAMPS;
}

void PlaybackClock::Snap(s64& scene, s64 to)
{
  scene = to;
  m_pending = 0;
  m_adjusted_in_window = true;
  ++m_diagnostics.snapped;
}

void PlaybackClock::StartWindow(s64 render)
{
  m_window_start = render;
  m_from_start = {};
  m_to_end = {};
  m_adjusted_in_window = false;
}

float InterpolationWeight(u64 sample_ns, u64 boundary_ns, u64 interval_ns)
{
  if (sample_ns == 0 || boundary_ns == 0 || interval_ns == 0)
    return 1.0f;
  if (sample_ns <= boundary_ns)
    return 0.0f;
  return static_cast<float>(std::min(
      static_cast<double>(sample_ns - boundary_ns) / static_cast<double>(interval_ns), 1.0));
}

bool SameView(const Affine& a, const Affine& b)
{
  float d2 = 0.0f, t2 = 0.0f;
  for (size_t r = 0; r < 3; ++r)
  {
    for (size_t c = 0; c < 3; ++c)
    {
      if (!(std::abs(a[r * 4 + c] - b[r * 4 + c]) <= 1.0e-4f))
        return false;
    }
    const float d = a[r * 4 + 3] - b[r * 4 + 3];
    d2 += d * d;
    t2 += b[r * 4 + 3] * b[r * 4 + 3];
  }
  const float limit = 1.0e-4f * std::sqrt(t2) + 1.0e-2f;
  // NaN fails.
  return d2 <= limit * limit;
}

namespace
{
// The draws (or meshes) that must move exactly by a motion between two views read: it does not
// come from the draws, so one is a real check (a junk view, another matrix read at a field, moves
// none). Sonic Adventure 2 draws Pyramid Cave's tunnels as one or two pieces.
constexpr u32 VIEW_MIN_SUPPORT = 1;
// The same for a motion that stayed-put draws share (no view read): a candidate comes from one of
// them, which it moves by itself, so another one must agree.
constexpr u32 SHARED_MIN_SUPPORT = 2;
// A mesh's vertices a motion is checked against, spread over it: a still camera's views (a fight
// in Sonic Adventure 2's Crazy Gadget, 900 draws) give dozens of nearly equal motions, each of
// which moves every static mesh, and checking all their vertices took 10 ms a frame.
constexpr u32 MAX_CHECKED_VERTICES = 16;
// The meshes now checked for each motion between views, spread over them.
constexpr size_t MAX_CHECKED_MESHES = 48;
}  // namespace

bool MeshMovedBy(const Affine& motion, const ViewMesh& before, const ViewMesh& now)
{
  if (before.count != now.count || now.count < 3 || !before.positions || !now.positions)
    return false;
  // In order: the first vertex already sends most look-alikes away. At most MAX_CHECKED_VERTICES,
  // spread over the mesh.
  const u32 step = std::max<u32>(1, now.count / MAX_CHECKED_VERTICES);
  for (u32 v = 0; v < now.count; v += step)
  {
    std::array<float, 3> b, n;
    std::memcpy(b.data(), before.positions + static_cast<size_t>(v) * before.stride, sizeof(b));
    std::memcpy(n.data(), now.positions + static_cast<size_t>(v) * now.stride, sizeof(n));
    float d2 = 0.0f, t2 = 0.0f;
    for (size_t r = 0; r < 3; ++r)
    {
      const float moved = motion[r * 4] * b[0] + motion[r * 4 + 1] * b[1] +
                          motion[r * 4 + 2] * b[2] + motion[r * 4 + 3];
      const float d = moved - n[r];
      d2 += d * d;
      t2 += n[r] * n[r];
    }
    const float limit = 1.0e-4f * std::sqrt(t2) + 1.0e-2f;
    // NaN fails.
    if (!(d2 <= limit * limit))
      return false;
  }
  return true;
}

std::optional<ViewsMotion> MotionBetweenViews(std::span<const Affine> views,
                                              std::span<const ViewPair> pairs,
                                              std::span<const ViewMesh> meshes_before,
                                              std::span<const ViewMesh> meshes_now)
{
  constexpr u32 MIN_SUPPORT = VIEW_MIN_SUPPORT;
  // The meshes before by key and viewport: a mesh now is compared with its look-alikes only.
  std::vector<u32> order(meshes_before.size());
  std::iota(order.begin(), order.end(), 0u);
  const auto rank = [&meshes_before](u32 i) {
    return std::pair(meshes_before[i].key, meshes_before[i].viewport);
  };
  std::ranges::sort(order, {}, rank);
  // The meshes now checked: at most MAX_CHECKED_MESHES, spread over them.
  const size_t mesh_step = std::max<size_t>(1, meshes_now.size() / MAX_CHECKED_MESHES);
  const size_t meshes_checked = (meshes_now.size() + mesh_step - 1) / mesh_step;
  // The draws (and their viewports) that moved by the motion: pairs, and meshes now that a
  // look-alike before moved onto.
  const auto moved_by = [&](const Affine& motion, std::vector<u32>* draws,
                            std::vector<u64>* viewports) {
    const auto add = [&](u32 draw, u64 viewport) {
      draws->push_back(draw);
      if (std::ranges::find(*viewports, viewport) == viewports->end())
        viewports->push_back(viewport);
    };
    for (const ViewPair& pair : pairs)
    {
      if (SameView(pair.now, MultiplyAffine(motion, pair.before)))
        add(pair.draw, pair.viewport);
    }
    for (size_t m = 0; m < meshes_now.size(); m += mesh_step)
    {
      const ViewMesh& mesh = meshes_now[m];
      const auto [first, last] =
          std::ranges::equal_range(order, std::pair(mesh.key, mesh.viewport), {}, rank);
      for (auto it = first; it != last; ++it)
      {
        if (MeshMovedBy(motion, meshes_before[*it], mesh))
        {
          add(mesh.draw, mesh.viewport);
          break;
        }
      }
    }
  };

  std::optional<ViewsMotion> best;
  // A view read at a field can be another matrix than the camera's (the game was drawing an object
  // then): a motion may skip up to three views read.
  constexpr size_t MAX_SPAN = 4;
  for (size_t k = 0; k + 1 < views.size(); ++k)
  {
    const std::optional<Affine> inverse = InvertAffine(views[k]);
    if (!inverse)
      continue;
    for (size_t m = k + 1; m < views.size() && m <= k + MAX_SPAN; ++m)
    {
      const Affine motion = MultiplyAffine(views[m], *inverse);
      std::vector<u64> viewports;
      std::vector<u32> draws;
      moved_by(motion, &draws, &viewports);
      const u32 support = static_cast<u32>(draws.size());
      if (support >= MIN_SUPPORT && (!best || support > best->support))
        best = ViewsMotion{motion, views[m], std::move(viewports), std::move(draws), support};
    }
  }
  if (!views.empty())
  {
    std::vector<u64> viewports;
    std::vector<u32> draws;
    moved_by(IDENTITY_AFFINE, &draws, &viewports);
    const u32 support = static_cast<u32>(draws.size());
    if (support >= MIN_SUPPORT && support * 2 > pairs.size() + meshes_checked &&
        (!best || support > best->support))
    {
      best = ViewsMotion{IDENTITY_AFFINE, views.back(), std::move(viewports), std::move(draws),
                         support};
    }
  }
  return best;
}

std::optional<ViewsMotion> SharedMotion(std::span<const ViewPair* const> pairs)
{
  // A motion most pairs share is found among a few candidates spread over them.
  constexpr size_t MAX_CANDIDATES = 32;
  const size_t stride = std::max<size_t>(1, pairs.size() / MAX_CANDIDATES);
  std::optional<ViewsMotion> best;
  for (size_t c = 0; c < pairs.size(); c += stride)
  {
    const ViewPair* candidate = pairs[c];
    const std::optional<Affine> inverse = InvertAffine(candidate->before);
    if (!inverse)
      continue;
    const Affine motion = MultiplyAffine(candidate->now, *inverse);
    std::vector<u64> viewports;
    std::vector<u32> draws;
    for (const ViewPair* pair : pairs)
    {
      if (!SameView(pair->now, MultiplyAffine(motion, pair->before)))
        continue;
      draws.push_back(pair->draw);
      if (std::ranges::find(viewports, pair->viewport) == viewports.end())
        viewports.push_back(pair->viewport);
    }
    const u32 support = static_cast<u32>(draws.size());
    if (!best || support > best->support)
      best = ViewsMotion{motion, {}, std::move(viewports), std::move(draws), support};
    // Most of them: no other motion can have more.
    if (best->support * 2 > pairs.size())
      break;
  }
  if (!best || best->support < SHARED_MIN_SUPPORT || best->support * 2 < pairs.size())
    return std::nullopt;
  return best;
}

std::optional<ViewsMotion> SharedMeshMotion(std::span<const ViewMesh> settled,
                                            std::span<const ViewMesh> now, const Affine& predicted)
{
  constexpr u32 MIN_SUPPORT = SHARED_MIN_SUPPORT;
  // The meshes now by key and viewport: a settled mesh goes onto one of its look-alikes.
  std::vector<u32> order(now.size());
  std::iota(order.begin(), order.end(), 0u);
  const auto rank = [&now](u32 i) { return std::pair(now[i].key, now[i].viewport); };
  std::ranges::sort(order, {}, rank);
  const auto alikes = [&](const ViewMesh& mesh) {
    return std::ranges::equal_range(order, std::pair(mesh.key, mesh.viewport), {}, rank);
  };
  const auto positions = [](const ViewMesh& mesh) {
    std::vector<float> p(static_cast<size_t>(mesh.count) * 3);
    for (u32 v = 0; v < mesh.count; ++v)
    {
      std::memcpy(&p[static_cast<size_t>(v) * 3],
                  mesh.positions + static_cast<size_t>(v) * mesh.stride, 3 * sizeof(float));
    }
    return p;
  };
  std::vector<const ViewMesh*> seen;
  for (const ViewMesh& mesh : settled)
  {
    if (!mesh.positions || mesh.count < 3)
      continue;
    for (const u32 i : alikes(mesh))
    {
      if (now[i].count == mesh.count)
      {
        seen.push_back(&mesh);
        break;
      }
    }
  }
  if (seen.size() < MIN_SUPPORT)
    return std::nullopt;
  // Candidates: a few settled meshes' rigid fits onto their look-alike nearest to the prediction
  // (a static mesh's is the camera's motion up to rounding, which the exact test then accepts).
  constexpr size_t MAX_CANDIDATES = 16;
  constexpr float FIT_RMS = 0.1f;
  const size_t stride = std::max<size_t>(1, seen.size() / MAX_CANDIDATES);
  std::optional<ViewsMotion> best;
  for (size_t c = 0; c < seen.size(); c += stride)
  {
    const ViewMesh& from = *seen[c];
    const std::vector<float> before = positions(from);
    std::array<float, 3> expected;
    for (size_t r = 0; r < 3; ++r)
    {
      expected[r] = predicted[r * 4] * before[0] + predicted[r * 4 + 1] * before[1] +
                    predicted[r * 4 + 2] * before[2] + predicted[r * 4 + 3];
    }
    const ViewMesh* nearest = nullptr;
    float nearest_d2 = std::numeric_limits<float>::infinity();
    for (const u32 i : alikes(from))
    {
      if (now[i].count != from.count)
        continue;
      std::array<float, 3> p;
      std::memcpy(p.data(), now[i].positions, sizeof(p));
      const float d2 = (p[0] - expected[0]) * (p[0] - expected[0]) +
                       (p[1] - expected[1]) * (p[1] - expected[1]) +
                       (p[2] - expected[2]) * (p[2] - expected[2]);
      if (d2 < nearest_d2)
      {
        nearest_d2 = d2;
        nearest = &now[i];
      }
    }
    if (nearest)
    {
      const std::optional<Affine> fit = FitRigidMotion(before, positions(*nearest), FIT_RMS);
      if (!fit)
        continue;
      ViewsMotion candidate{*fit, {}, {}, {}, 0};
      for (const ViewMesh* mesh : seen)
      {
        for (const u32 j : alikes(*mesh))
        {
          if (!MeshMovedBy(*fit, *mesh, now[j]))
            continue;
          candidate.draws.push_back(now[j].draw);
          if (std::ranges::find(candidate.viewports, now[j].viewport) == candidate.viewports.end())
            candidate.viewports.push_back(now[j].viewport);
          break;
        }
      }
      candidate.support = static_cast<u32>(candidate.draws.size());
      if (!best || candidate.support > best->support)
        best = std::move(candidate);
      // Most of them: no other motion can have more.
      if (best->support * 2 > seen.size())
        break;
    }
  }
  if (!best || best->support < MIN_SUPPORT || best->support * 2 < seen.size())
    return std::nullopt;
  return best;
}

void MeshBox(std::span<const float> positions, std::array<float, 3>* low,
             std::array<float, 3>* high, float* radius)
{
  if (positions.size() < 3)
  {
    *low = {};
    *high = {};
    *radius = 0.0f;
    return;
  }
  constexpr float INF = std::numeric_limits<float>::infinity();
  std::array<float, 3> lo{INF, INF, INF}, hi{-INF, -INF, -INF};
  for (size_t v = 0; v + 2 < positions.size(); v += 3)
  {
    for (size_t r = 0; r < 3; ++r)
    {
      lo[r] = std::min(lo[r], positions[v + r]);
      hi[r] = std::max(hi[r], positions[v + r]);
    }
  }
  float diagonal2 = 0.0f;
  for (size_t r = 0; r < 3; ++r)
    diagonal2 += (hi[r] - lo[r]) * (hi[r] - lo[r]);
  *low = lo;
  *high = hi;
  *radius = 0.5f * std::sqrt(diagonal2);
}

bool JumpedOffCourse(const Affine& previous, const Affine& predicted, const Affine& current,
                     float units_per_meter)
{
  const std::array<float, 3> a = Translation(previous), p = Translation(predicted),
                             b = Translation(current);
  float error2 = 0.0f, speed2 = 0.0f, distance2 = 0.0f;
  for (size_t r = 0; r < 3; ++r)
  {
    error2 += (b[r] - p[r]) * (b[r] - p[r]);
    speed2 += (p[r] - a[r]) * (p[r] - a[r]);
    distance2 += b[r] * b[r];
  }
  const float limit = std::max({0.5f * std::max(units_per_meter, 0.0f),
                                0.02f * std::sqrt(distance2), 4.0f * std::sqrt(speed2)});
  // NaN jumps.
  return !(error2 < limit * limit);
}

bool SwungOffCourse(const Affine& previous, const Affine& predicted, const Affine& current,
                    const std::array<float, 3>& centre, float units_per_meter)
{
  // cos 2 and 45 degrees.
  if (!AxesWithin(previous, predicted, 0.99939f) || AxesWithin(predicted, current, 0.70711f))
    return false;
  const Affine centre_predicted = AtPivot(predicted, centre);
  const Affine centre_current = AtPivot(current, centre);
  if (!JumpedOffCourse(AtPivot(previous, centre), centre_predicted, centre_current,
                       units_per_meter))
  {
    return false;
  }
  // About the point it stays at: off its course a tenth as far as the centre at most. A character
  // that turns around swings its arm about its shoulder, which turns around the body too. NaN
  // fails.
  const std::array<float, 3> a = Translation(predicted), b = Translation(current),
                             ca = Translation(centre_predicted), cb = Translation(centre_current);
  float pivot2 = 0.0f, centre2 = 0.0f;
  for (size_t r = 0; r < 3; ++r)
  {
    pivot2 += (b[r] - a[r]) * (b[r] - a[r]);
    centre2 += (cb[r] - ca[r]) * (cb[r] - ca[r]);
  }
  return pivot2 * 100.0f <= centre2;
}

bool BackWhereItWas(const Affine& previous, const Affine& earlier, const Affine& current,
                    float units_per_meter)
{
  const std::array<float, 3> a = Translation(previous), b = Translation(current);
  float step2 = 0.0f;
  for (size_t r = 0; r < 3; ++r)
    step2 += (a[r] - b[r]) * (a[r] - b[r]);
  // Float noise is no step. NaN is not back.
  const float least = 0.01f * std::max(units_per_meter, 1.0f);
  if (!(step2 >= least * least))
    return false;
  return AffineDistanceSquared(earlier, current) * 16.0 <= AffineDistanceSquared(previous, current);
}

bool ContinuesCourse(const Affine& previous, const Affine& predicted, const Affine& current,
                     float units_per_meter)
{
  const std::array<float, 3> a = Translation(previous), p = Translation(predicted),
                             b = Translation(current);
  float step2 = 0.0f, error2 = 0.0f;
  for (size_t r = 0; r < 3; ++r)
  {
    step2 += (p[r] - a[r]) * (p[r] - a[r]);
    error2 += (b[r] - p[r]) * (b[r] - p[r]);
  }
  // A draw that stood still has no course. NaN continues nothing.
  const float least = 0.01f * std::max(units_per_meter, 1.0f);
  return step2 >= least * least && error2 * 16.0f <= step2;
}

bool IsSpriteMesh(const u8* positions, size_t count, size_t stride)
{
  if (!positions || count < 4 || count % 4 != 0 || stride < 3 * sizeof(float))
    return false;
  for (size_t g = 0; g < count; g += 4)
  {
    float z0;
    std::memcpy(&z0, positions + g * stride + 2 * sizeof(float), sizeof(z0));
    // Float noise only (a game that turns the corners with its view matrix). NaN is no sprite.
    const float tolerance = 1.0e-6f * std::abs(z0);
    for (size_t k = 1; k < 4; ++k)
    {
      float z;
      std::memcpy(&z, positions + (g + k) * stride + 2 * sizeof(float), sizeof(z));
      if (!(std::abs(z - z0) <= tolerance))
        return false;
    }
  }
  return true;
}

bool ReorderedInPlace(std::span<const float> now, std::span<const float> before, float tolerance)
{
  const size_t count = now.size() / 3;
  if (count == 0 || before.size() != now.size() || !(tolerance > 0.0f))
    return false;
  const float tolerance2 = tolerance * tolerance;
  const auto distance2 = [](const float* a, const float* b) {
    return (a[0] - b[0]) * (a[0] - b[0]) + (a[1] - b[1]) * (a[1] - b[1]) +
           (a[2] - b[2]) * (a[2] - b[2]);
  };
  std::vector<u32> moved;
  for (size_t v = 0; v < count; ++v)
  {
    if (!(distance2(&now[v * 3], &before[v * 3]) <= tolerance2))
      moved.push_back(static_cast<u32>(v));
  }
  if (moved.empty())
    return false;
  // The partner's vertices sorted by x: a sample's candidates are those within tolerance in x.
  std::vector<u32> by_x(count);
  for (u32 v = 0; v < count; ++v)
    by_x[v] = v;
  std::ranges::sort(by_x, [&before](u32 a, u32 b) { return before[a * 3] < before[b * 3]; });
  constexpr size_t SAMPLES = 64;
  const size_t samples = std::min(SAMPLES, moved.size());
  size_t found = 0;
  for (size_t k = 0; k < samples; ++k)
  {
    const float* p = &now[static_cast<size_t>(moved[k * moved.size() / samples]) * 3];
    if (!std::isfinite(p[0]) || !std::isfinite(p[1]) || !std::isfinite(p[2]))
      return false;
    auto it = std::ranges::lower_bound(by_x, p[0] - tolerance, {},
                                       [&before](u32 v) { return before[v * 3]; });
    for (; it != by_x.end() && before[*it * 3] <= p[0] + tolerance; ++it)
    {
      if (distance2(p, &before[*it * 3]) <= tolerance2)
      {
        ++found;
        break;
      }
    }
  }
  return found * 2 >= samples;
}

bool TurnedOntoItself(std::span<const float> positions, const Affine& previous,
                      const Affine& current)
{
  const size_t count = positions.size() / 3;
  if (count < 3)
    return false;
  const auto place = [&positions, count](const Affine& m) {
    std::vector<float> placed(count * 3);
    for (size_t v = 0; v < count; ++v)
    {
      const float* p = &positions[v * 3];
      for (size_t r = 0; r < 3; ++r)
      {
        placed[v * 3 + r] =
            m[r * 4] * p[0] + m[r * 4 + 1] * p[1] + m[r * 4 + 2] * p[2] + m[r * 4 + 3];
      }
    }
    return placed;
  };
  const std::vector<float> before = place(previous), now = place(current);
  std::array<float, 3> low, high;
  float radius = 0.0f;
  MeshBox(now, &low, &high, &radius);
  // NaN fails.
  if (!(radius > 0.0f) || !std::isfinite(radius))
    return false;
  const float tolerance = 2.0e-3f * radius;
  const float tolerance2 = tolerance * tolerance;
  // A turn: some vertex went where another one was. A small motion keeps every vertex near its own
  // place (a kart's tyres bobbing as it idles), which is no turn.
  float moved2 = 0.0f;
  for (size_t i = 0; i < count * 3; i += 3)
  {
    moved2 = std::max(moved2, (now[i] - before[i]) * (now[i] - before[i]) +
                                  (now[i + 1] - before[i + 1]) * (now[i + 1] - before[i + 1]) +
                                  (now[i + 2] - before[i + 2]) * (now[i + 2] - before[i + 2]));
  }
  if (!(moved2 >= 0.01f * radius * radius))
    return false;
  // Each point of `from` near one of `to`, found among those within tolerance in x.
  const auto covered = [count, tolerance, tolerance2](const std::vector<float>& from,
                                                      const std::vector<float>& to) {
    std::vector<u32> by_x(count);
    std::iota(by_x.begin(), by_x.end(), 0u);
    std::ranges::sort(by_x, [&to](u32 a, u32 b) { return to[a * 3] < to[b * 3]; });
    for (size_t v = 0; v < count; ++v)
    {
      const float* p = &from[v * 3];
      bool found = false;
      auto it =
          std::ranges::lower_bound(by_x, p[0] - tolerance, {}, [&to](u32 u) { return to[u * 3]; });
      for (; it != by_x.end() && to[*it * 3] <= p[0] + tolerance; ++it)
      {
        const float* q = &to[*it * 3];
        if ((p[0] - q[0]) * (p[0] - q[0]) + (p[1] - q[1]) * (p[1] - q[1]) +
                (p[2] - q[2]) * (p[2] - q[2]) <=
            tolerance2)
        {
          found = true;
          break;
        }
      }
      if (!found)
        return false;
    }
    return true;
  };
  return covered(now, before) && covered(before, now);
}

bool SettleJumpedVertices(std::span<const float> now, std::span<float> before)
{
  const size_t count = now.size() / 3;
  if (count == 0 || before.size() != now.size())
    return true;
  std::vector<float> steps(count);
  for (size_t v = 0; v < count; ++v)
  {
    float step2 = 0.0f;
    for (size_t r = 0; r < 3; ++r)
    {
      const float d = now[v * 3 + r] - before[v * 3 + r];
      step2 += d * d;
    }
    steps[v] = std::sqrt(step2);
  }
  std::vector<float> sorted = steps;
  std::nth_element(sorted.begin(), sorted.begin() + count / 2, sorted.end());
  const float median = sorted[count / 2];
  std::array<float, 3> low, high;
  float radius;
  MeshBox(now, &low, &high, &radius);
  const float limit = std::max(4.0f * median + 0.05f * radius, 0.5f * radius);
  size_t jumped = 0;
  for (const float step : steps)
  {
    // NaN jumps.
    if (!(step <= limit))
      ++jumped;
  }
  if (jumped == 0)
    return true;
  if (jumped * 5 >= count)
    return false;
  // The median step of the others, per axis.
  std::array<float, 3> median_step;
  std::vector<float> axis;
  axis.reserve(count);
  for (size_t r = 0; r < 3; ++r)
  {
    axis.clear();
    for (size_t v = 0; v < count; ++v)
    {
      if (steps[v] <= limit)
        axis.push_back(now[v * 3 + r] - before[v * 3 + r]);
    }
    std::nth_element(axis.begin(), axis.begin() + axis.size() / 2, axis.end());
    median_step[r] = axis[axis.size() / 2];
  }
  for (size_t v = 0; v < count; ++v)
  {
    if (steps[v] <= limit)
      continue;
    for (size_t r = 0; r < 3; ++r)
      before[v * 3 + r] = now[v * 3 + r] - median_step[r];
  }
  return true;
}

std::optional<std::vector<float>> FollowNearestBlended(std::span<const float> now,
                                                       std::span<const BlendedMesh> meshes,
                                                       u64 max_tests, u64* tests_done,
                                                       float max_radius)
{
  if (tests_done)
    *tests_done = 0;
  const size_t count = now.size() / 3;
  if (count == 0)
    return std::nullopt;
  std::array<float, 3> low, high;
  float radius;
  MeshBox(now, &low, &high, &radius);
  if (max_radius > 0.0f && !(radius <= max_radius))
    return std::nullopt;
  // The meshes whose box, grown by its radius or twice this one's when that is less (what it can
  // touch, below), meets this one's.
  std::vector<const BlendedMesh*> candidates;
  u64 tests = 0;
  for (const BlendedMesh& mesh : meshes)
  {
    if (mesh.now.size() < 3 || mesh.before.size() != mesh.now.size())
      continue;
    // Drawn around the camera (Crazy Gadget's starfield, Sonic's spin ball in a close-up): its
    // floor panels followed them and left holes onto space as he jumped.
    if (mesh.low[0] <= 0.0f && mesh.high[0] >= 0.0f && mesh.low[1] <= 0.0f &&
        mesh.high[1] >= 0.0f && mesh.low[2] <= 0.0f && mesh.high[2] >= 0.0f)
    {
      continue;
    }
    const float reach = std::min(mesh.radius, 2.0f * radius);
    bool overlaps = true;
    for (size_t r = 0; r < 3 && overlaps; ++r)
      overlaps = low[r] <= mesh.high[r] + reach && high[r] >= mesh.low[r] - reach;
    if (!overlaps)
      continue;
    candidates.push_back(&mesh);
    tests += static_cast<u64>(count) * (mesh.now.size() / 3);
  }
  if (candidates.empty() || tests > max_tests)
    return std::nullopt;
  if (tests_done)
    *tests_done = tests;

  // The step of each vertex's nearest blended vertex, per axis.
  std::array<std::vector<float>, 3> steps;
  for (std::vector<float>& axis : steps)
    axis.resize(count);
  double distance_sum = 0.0, radius_sum = 0.0;
  for (size_t v = 0; v < count; ++v)
  {
    const float* p = &now[v * 3];
    float best = std::numeric_limits<float>::infinity();
    const BlendedMesh* best_mesh = nullptr;
    size_t best_vertex = 0;
    for (const BlendedMesh* mesh : candidates)
    {
      for (size_t j = 0; j + 2 < mesh->now.size(); j += 3)
      {
        const float dx = mesh->now[j] - p[0], dy = mesh->now[j + 1] - p[1],
                    dz = mesh->now[j + 2] - p[2];
        const float d2 = dx * dx + dy * dy + dz * dz;
        if (d2 < best)
        {
          best = d2;
          best_mesh = mesh;
          best_vertex = j;
        }
      }
    }
    // NaN positions find no vertex.
    if (!best_mesh)
      return std::nullopt;
    distance_sum += std::sqrt(best);
    radius_sum += best_mesh->radius;
    for (size_t r = 0; r < 3; ++r)
      steps[r][v] = best_mesh->now[best_vertex + r] - best_mesh->before[best_vertex + r];
  }
  // Touching: nearer on average than the meshes it would follow are wide, and than twice its own
  // size. A mesh drawn around the camera (Sonic Adventure 2's starfield in Crazy Gadget, thousands
  // of units wide and moving with the camera) is near everything by its own size: a wall inside it
  // took the camera's step and went behind a layer drawn just in front of it.
  if (!(distance_sum <= radius_sum) || !(distance_sum <= 2.0 * radius * static_cast<double>(count)))
    return std::nullopt;
  // A part of what it follows: at most 3 times its size (SA2B VR).
  if (!(static_cast<double>(radius) * static_cast<double>(count) <= 3.0 * radius_sum))
    return std::nullopt;
  // One step for the whole mesh, the median of its vertices': the corners of a sprite near a
  // particle that jumped (its slot given to a new particle), or between two meshes, would tear it
  // apart if each took its own (Sonic Adventure 2's explosions, Tails' shield).
  std::array<float, 3> step;
  for (size_t r = 0; r < 3; ++r)
  {
    std::vector<float>& axis = steps[r];
    std::nth_element(axis.begin(), axis.begin() + axis.size() / 2, axis.end());
    step[r] = axis[axis.size() / 2];
  }
  std::vector<float> before(count * 3);
  for (size_t v = 0; v < count; ++v)
  {
    for (size_t r = 0; r < 3; ++r)
      before[v * 3 + r] = now[v * 3 + r] - step[r];
  }
  return before;
}

bool ShapeChanged(std::span<const float> now, std::span<const float> before)
{
  constexpr size_t PAIRS = 32;
  const size_t count = now.size() / 3;
  if (count < 8 || before.size() != now.size())
    return false;
  std::array<float, 3> low, high;
  float radius;
  MeshBox(now, &low, &high, &radius);
  const auto distance = [](std::span<const float> p, size_t i, size_t j) {
    float d2 = 0.0f;
    for (size_t c = 0; c < 3; ++c)
      d2 += (p[i * 3 + c] - p[j * 3 + c]) * (p[i * 3 + c] - p[j * 3 + c]);
    return std::sqrt(d2);
  };
  std::array<float, PAIRS> change;
  for (size_t k = 0; k < PAIRS; ++k)
  {
    const size_t i = k * count / PAIRS;
    const size_t j = (i + count / 2 + k) % count;
    change[k] = std::abs(distance(now, i, j) - distance(before, i, j));
  }
  std::nth_element(change.begin(), change.begin() + PAIRS / 2, change.end());
  // The size is the box's diagonal. NaN changed.
  return !(change[PAIRS / 2] <= 0.1f * 2.0f * radius);
}

float MedianStepOff(std::span<const float> now, std::span<const float> before,
                    const std::array<float, 3>& step)
{
  constexpr size_t SAMPLES = 16;
  const size_t count = now.size() / 3;
  if (count == 0 || before.size() != now.size())
    return std::numeric_limits<float>::infinity();
  const size_t samples = std::min(count, SAMPLES);
  std::vector<float> off(samples);
  for (size_t k = 0; k < samples; ++k)
  {
    const size_t i = k * count / samples;
    float d2 = 0.0f;
    for (size_t c = 0; c < 3; ++c)
    {
      const float d = now[i * 3 + c] - before[i * 3 + c] - step[c];
      d2 += d * d;
    }
    off[k] = std::sqrt(d2);
  }
  std::nth_element(off.begin(), off.begin() + samples / 2, off.end());
  return off[samples / 2];
}

std::optional<std::array<float, 3>> SpriteFollowStep(const std::array<float, 3>& centre,
                                                     float radius,
                                                     std::span<const std::array<float, 3>> before,
                                                     std::span<const SpriteLeader> leaders)
{
  if (!(radius > 0.0f) || before.empty() || !std::isfinite(centre[0]) ||
      !std::isfinite(centre[1]) || !std::isfinite(centre[2]))
  {
    return std::nullopt;
  }
  const auto closest2 = [&before](const std::array<float, 3>& p) {
    float best = std::numeric_limits<float>::infinity();
    for (const std::array<float, 3>& b : before)
    {
      float d2 = 0.0f;
      for (size_t c = 0; c < 3; ++c)
        d2 += (b[c] - p[c]) * (b[c] - p[c]);
      best = std::min(best, d2);
    }
    return best;
  };
  // Where a look-alike was if the sprite stood still in the world: measured once a leader touches
  // it (a particle batch's pieces against the previous frame's, most touching nothing).
  std::optional<float> still2;
  std::optional<std::array<float, 3>> step;
  float best2 = radius * radius;
  for (const SpriteLeader& leader : leaders)
  {
    float diagonal2 = 0.0f;
    for (size_t c = 0; c < 3; ++c)
      diagonal2 += (leader.high[c] - leader.low[c]) * (leader.high[c] - leader.low[c]);
    const float diagonal = std::sqrt(diagonal2);
    if (!(diagonal >= 2.0f * radius))
      continue;
    const float reach = std::max(2.0f * radius, diagonal);
    bool touches = true;
    for (size_t c = 0; c < 3 && touches; ++c)
      touches = centre[c] >= leader.low[c] - reach && centre[c] <= leader.high[c] + reach;
    if (!touches)
      continue;
    const std::optional<Affine> inverse = InvertAffine(leader.now);
    if (!inverse)
      continue;
    const Affine back = MultiplyAffine(leader.before, *inverse);
    std::array<float, 3> target;
    for (size_t r = 0; r < 3; ++r)
    {
      target[r] = back[r * 4] * centre[0] + back[r * 4 + 1] * centre[1] +
                  back[r * 4 + 2] * centre[2] + back[r * 4 + 3];
    }
    const float off2 = closest2(target);
    if (!(off2 <= best2))
      continue;
    if (!still2)
      still2 = closest2(centre);
    // NaN fails.
    if (!(off2 < *still2))
      continue;
    best2 = off2;
    step = {centre[0] - target[0], centre[1] - target[1], centre[2] - target[2]};
  }
  return step;
}

std::vector<MeshPieceSpan> SplitMeshPieces(std::span<const float> positions,
                                           std::span<const u32> counts)
{
  std::vector<MeshPieceSpan> pieces;
  pieces.reserve(counts.size());
  size_t first = 0;
  for (const u32 count : counts)
  {
    if (count == 0 || (first + count) * 3 > positions.size())
      return {};
    MeshPieceSpan piece{.first = first, .count = count};
    const std::span<const float> own = positions.subspan(first * 3, static_cast<size_t>(count) * 3);
    std::array<double, 3> sum{};
    for (size_t v = 0; v < count; ++v)
    {
      for (size_t c = 0; c < 3; ++c)
        sum[c] += own[v * 3 + c];
    }
    for (size_t c = 0; c < 3; ++c)
      piece.centre[c] = static_cast<float>(sum[c] / count);
    std::array<float, 3> low, high;
    MeshBox(own, &low, &high, &piece.radius);
    pieces.push_back(piece);
    first += count;
  }
  if (first * 3 != positions.size())
    return {};
  return pieces;
}

std::vector<s32> PairSwitchedObjects(std::span<const Affine> now, std::span<const Affine> before,
                                     const TranslationGate& gate)
{
  constexpr float COS_45_DEGREES = 0.70710678f;
  constexpr float MAX_SCALE = 1.5f;
  const TranslationGate tight{gate.base / 6.0f, gate.relative / 6.0f};
  const auto alike = [](const Affine& a, const Affine& b) {
    for (size_t c = 0; c < 3; ++c)
    {
      const std::array<float, 3> x = {a[c], a[4 + c], a[8 + c]};
      const std::array<float, 3> y = {b[c], b[4 + c], b[8 + c]};
      const float lx = std::sqrt(x[0] * x[0] + x[1] * x[1] + x[2] * x[2]);
      const float ly = std::sqrt(y[0] * y[0] + y[1] * y[1] + y[2] * y[2]);
      // NaN fails.
      if (!(lx > 0.0f && ly > 0.0f && lx <= MAX_SCALE * ly && ly <= MAX_SCALE * lx))
        return false;
      if (!((x[0] * y[0] + x[1] * y[1] + x[2] * y[2]) >= COS_45_DEGREES * lx * ly))
        return false;
    }
    return true;
  };
  std::vector<s32> pairs(now.size(), -1);
  for (size_t i = 0; i < now.size(); ++i)
  {
    const std::array<float, 3> at = {now[i][3], now[i][7], now[i][11]};
    float best = std::numeric_limits<float>::infinity();
    float second = best;
    s32 nearest = -1;
    for (size_t k = 0; k < before.size(); ++k)
    {
      if (!alike(now[i], before[k]))
        continue;
      float d2 = 0.0f;
      for (size_t c = 0; c < 3; ++c)
      {
        const float d = before[k][c * 4 + 3] - at[c];
        d2 += d * d;
      }
      if (d2 < best)
      {
        second = best;
        best = d2;
        nearest = static_cast<s32>(k);
      }
      else if (d2 < second)
      {
        second = d2;
      }
    }
    const float reach = GateReach(tight, at);
    if (nearest >= 0 && best <= reach * reach && second > 4.0f * best)
      pairs[i] = nearest;
  }
  // One to one: a previous object two new ones would take continues neither.
  std::vector<u32> takers(before.size(), 0);
  for (const s32 k : pairs)
  {
    if (k >= 0)
      ++takers[k];
  }
  for (s32& k : pairs)
  {
    if (k >= 0 && takers[k] != 1)
      k = -1;
  }
  return pairs;
}

double PacerRate(int setting, double display_hz, double host_hz)
{
  const auto plausible = [](double hz) { return hz >= 20.0 && hz <= 500.0; };
  const double display = plausible(display_hz) ? display_hz : plausible(host_hz) ? host_hz : 0.0;
  if (setting <= 0)
    return display > 0.0 ? display : 60.0;
  const double cap = static_cast<double>(setting);
  return display > 0.0 && cap >= display - 0.5 ? display : cap;
}
}  // namespace VR::FrameInterpolation
