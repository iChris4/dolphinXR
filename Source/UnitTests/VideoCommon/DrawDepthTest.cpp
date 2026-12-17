// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <gtest/gtest.h>

#include <array>
#include <cmath>
#include <cstring>
#include <vector>

#include "Common/CommonTypes.h"
#include "VideoCommon/DrawDepth.h"
#include "VideoCommon/NativeVertexFormat.h"

namespace
{
// xfmem.posMatrices plus slack: index 63 reads 4 floats past the 256 GX ones.
using Matrices = std::array<float, 268>;

// Matrix `index` is the 3x4 row-major floats at index * 4 (consecutive indices overlap, as on
// GX); this sets its z row only, which is all the depth uses.
void SetZRow(Matrices& matrices, u32 index, float x, float y, float z, float w)
{
  float* row = &matrices[index * 4 + 8];
  row[0] = x;
  row[1] = y;
  row[2] = z;
  row[3] = w;
}

// Sets the whole 3x4 row-major matrix `index`.
void SetMatrix(Matrices& matrices, u32 index, const std::array<float, 12>& rows)
{
  std::copy(rows.begin(), rows.end(), &matrices[index * 4]);
}

PortableVertexDeclaration MakeDecl(int stride, int position_offset, int components,
                                   int posmtx_offset = -1)
{
  PortableVertexDeclaration decl;
  decl.stride = stride;
  decl.position.enable = true;
  decl.position.type = ComponentFormat::Float;
  decl.position.components = components;
  decl.position.offset = position_offset;
  if (posmtx_offset >= 0)
  {
    decl.posmtx.enable = true;
    decl.posmtx.type = ComponentFormat::UByte;
    decl.posmtx.components = 4;
    decl.posmtx.offset = posmtx_offset;
    decl.posmtx.integer = true;
  }
  return decl;
}

struct Vertex
{
  float x, y, z;
  u32 matrix = 0;
};

std::vector<u8> MakeBuffer(const PortableVertexDeclaration& decl,
                           const std::vector<Vertex>& vertices)
{
  std::vector<u8> buffer(vertices.size() * decl.stride, 0xCD);
  for (size_t i = 0; i < vertices.size(); ++i)
  {
    u8* vertex = buffer.data() + i * decl.stride;
    const float position[3] = {vertices[i].x, vertices[i].y, vertices[i].z};
    std::memcpy(vertex + decl.position.offset, position, decl.position.components * sizeof(float));
    if (decl.posmtx.enable)
      std::memcpy(vertex + decl.posmtx.offset, &vertices[i].matrix, sizeof(u32));
  }
  return buffer;
}

DrawDepthRange Compute(const PortableVertexDeclaration& decl, const std::vector<u8>& buffer,
                       u32 count, const Matrices& matrices, u32 shared_index = 0,
                       u32 max_samples = DRAW_DEPTH_MAX_SAMPLES)
{
  return ComputeDrawDepthRange(buffer.data(), count, decl.stride, decl, matrices.data(),
                               shared_index, max_samples);
}

Matrices Identity()
{
  Matrices matrices{};
  for (u32 i = 0; i < 64; i += 3)
    SetZRow(matrices, i, 0, 0, 1, 0);
  return matrices;
}
}  // namespace

TEST(DrawDepth, EmptyDrawIsInvalid)
{
  const PortableVertexDeclaration decl = MakeDecl(12, 0, 3);
  const Matrices matrices = Identity();
  const std::vector<u8> buffer = MakeBuffer(decl, {{0, 0, -1}});
  const DrawDepthRange range = Compute(decl, buffer, 0, matrices);
  EXPECT_FALSE(range.valid);
  EXPECT_TRUE(std::isnan(range.min));
  EXPECT_TRUE(std::isnan(range.max));
}

TEST(DrawDepth, RejectsUnusablePositions)
{
  const Matrices matrices = Identity();
  PortableVertexDeclaration decl = MakeDecl(12, 0, 3);
  const std::vector<u8> buffer = MakeBuffer(decl, {{0, 0, -1}});

  PortableVertexDeclaration shorts = decl;
  shorts.position.type = ComponentFormat::Short;
  EXPECT_FALSE(Compute(shorts, buffer, 1, matrices).valid);

  PortableVertexDeclaration disabled = decl;
  disabled.position.enable = false;
  EXPECT_FALSE(Compute(disabled, buffer, 1, matrices).valid);

  // The position would end past the vertex.
  PortableVertexDeclaration past_stride = decl;
  past_stride.position.offset = 4;
  EXPECT_FALSE(Compute(past_stride, buffer, 1, matrices).valid);

  // The matrix index would end past the vertex.
  PortableVertexDeclaration bad_matrix = MakeDecl(16, 4, 3, 13);
  const std::vector<u8> bad_matrix_buffer = MakeBuffer(MakeDecl(16, 4, 3, 0), {{0, 0, -1}});
  EXPECT_FALSE(Compute(bad_matrix, bad_matrix_buffer, 1, matrices).valid);
}

TEST(DrawDepth, ThreeComponentPositions)
{
  const PortableVertexDeclaration decl = MakeDecl(12, 0, 3);
  const Matrices matrices = Identity();
  const std::vector<u8> buffer = MakeBuffer(decl, {{0, 0, -1}, {3, 4, -5}, {-2, 1, -2.5f}});
  const DrawDepthRange range = Compute(decl, buffer, 3, matrices);
  ASSERT_TRUE(range.valid);
  EXPECT_FLOAT_EQ(range.min, 1.0f);
  EXPECT_FLOAT_EQ(range.max, 5.0f);
  EXPECT_FALSE(range.sampled);
}

TEST(DrawDepth, TwoComponentPositionsHaveZeroZ)
{
  const PortableVertexDeclaration decl = MakeDecl(8, 0, 2);
  Matrices matrices{};
  // A translation only: every vertex is 4 units in front of the camera.
  SetZRow(matrices, 0, 0, 0, 1, -4);
  const std::vector<u8> buffer = MakeBuffer(decl, {{10, 20, 0}, {-5, 7, 0}});
  const DrawDepthRange range = Compute(decl, buffer, 2, matrices);
  ASSERT_TRUE(range.valid);
  EXPECT_FLOAT_EQ(range.min, 4.0f);
  EXPECT_FLOAT_EQ(range.max, 4.0f);
}

TEST(DrawDepth, UsesTheSharedMatrixRowAndOffset)
{
  // 40-byte vertices with the position at byte 12, other attributes around it.
  const PortableVertexDeclaration decl = MakeDecl(40, 12, 3);
  Matrices matrices = Identity();
  // Matrix 5: depth = 100 - z + 0.5 x.
  SetZRow(matrices, 5, -0.5f, 0, 1, -100);
  const std::vector<u8> buffer = MakeBuffer(decl, {{2, 0, 10}, {0, 0, 50}});
  const DrawDepthRange range = Compute(decl, buffer, 2, matrices, 5);
  ASSERT_TRUE(range.valid);
  EXPECT_FLOAT_EQ(range.min, 50.0f);
  EXPECT_FLOAT_EQ(range.max, 91.0f);
}

TEST(DrawDepth, PerVertexMatrixIndicesAreMasked)
{
  const PortableVertexDeclaration decl = MakeDecl(16, 4, 3, 0);
  Matrices matrices = Identity();
  SetZRow(matrices, 5, 0, 0, 1, -100);
  // 0x45 & 0x3f = 5. The shared index (0) is ignored when vertices carry their own.
  const std::vector<u8> buffer = MakeBuffer(decl, {{0, 0, -2, 0}, {0, 0, 0, 0x45}});
  const DrawDepthRange range = Compute(decl, buffer, 2, matrices, 9);
  ASSERT_TRUE(range.valid);
  EXPECT_FLOAT_EQ(range.min, 2.0f);
  EXPECT_FLOAT_EQ(range.max, 100.0f);
}

TEST(DrawDepth, BigDrawsAreSampledWithTheLastVertex)
{
  const PortableVertexDeclaration decl = MakeDecl(12, 0, 3);
  const Matrices matrices = Identity();
  std::vector<Vertex> vertices(1000, Vertex{0, 0, -1});
  vertices[3].z = -30;    // Not on the sampling grid (step 125).
  vertices[999].z = -50;  // The last vertex is always read.
  const std::vector<u8> buffer = MakeBuffer(decl, vertices);
  const DrawDepthRange range = Compute(decl, buffer, 1000, matrices, 0, 8);
  ASSERT_TRUE(range.valid);
  EXPECT_TRUE(range.sampled);
  EXPECT_FLOAT_EQ(range.min, 1.0f);
  EXPECT_FLOAT_EQ(range.max, 50.0f);

  const DrawDepthRange full = Compute(decl, buffer, 1000, matrices, 0, 1000);
  EXPECT_FALSE(full.sampled);
  EXPECT_FLOAT_EQ(full.max, 50.0f);
}

TEST(DrawDepth, SourceComputesOnce)
{
  const PortableVertexDeclaration decl = MakeDecl(12, 0, 3);
  const Matrices matrices = Identity();
  std::vector<u8> buffer = MakeBuffer(decl, {{0, 0, -3}});
  const DrawDepthSource source(buffer.data(), 1, 12, &decl, matrices.data(), 0);
  EXPECT_FLOAT_EQ(source.Get().max, 3.0f);
  // Later changes to the buffer are not read again.
  const float z = -9.0f;
  std::memcpy(buffer.data() + 8, &z, sizeof(z));
  EXPECT_FLOAT_EQ(source.Get().max, 3.0f);

  EXPECT_FALSE(DrawDepthSource().Get().valid);
}

TEST(DrawDepth, FewSamples)
{
  const PortableVertexDeclaration decl = MakeDecl(12, 0, 3);
  const Matrices matrices = Identity();
  std::vector<Vertex> vertices(1000, Vertex{0, 0, -20});
  vertices[4].z = -2;     // Not on the sampling grid of 16 (step 63), on Get()'s (step 4).
  vertices[999].z = -30;  // The last vertex is always read.
  const std::vector<u8> buffer = MakeBuffer(decl, vertices);

  const DrawDepthSource few_first(buffer.data(), 1000, 12, &decl, matrices.data(), 0);
  EXPECT_TRUE(few_first.GetFew().sampled);
  EXPECT_FLOAT_EQ(few_first.GetFew().min, 20.0f);
  EXPECT_FLOAT_EQ(few_first.GetFew().max, 30.0f);
  // Get() still reads its own samples.
  EXPECT_FLOAT_EQ(few_first.Get().min, 2.0f);

  // Once Get() was read, GetFew() gives its range.
  const DrawDepthSource full_first(buffer.data(), 1000, 12, &decl, matrices.data(), 0);
  EXPECT_FLOAT_EQ(full_first.Get().min, 2.0f);
  EXPECT_FLOAT_EQ(full_first.GetFew().min, 2.0f);

  EXPECT_FALSE(DrawDepthSource().GetFew().valid);
}

TEST(DrawDepth, DistanceRange)
{
  const PortableVertexDeclaration decl = MakeDecl(12, 0, 3);
  Matrices matrices{};
  // Matrix 0: the identity rotation with a translation of (0, 0, -10).
  matrices[0] = 1;
  matrices[5] = 1;
  matrices[10] = 1;
  matrices[11] = -10;
  // Distances: |(3, 4, -10)| and |(0, 0, -10 + 10)| = 0, |(0, 6, -2)|.
  const std::vector<u8> buffer = MakeBuffer(decl, {{3, 4, 0}, {0, 0, 10}, {0, 6, 8}});
  const DrawDistanceRange range =
      ComputeDrawDistanceRange(buffer.data(), 3, decl.stride, decl, matrices.data(), 0);
  ASSERT_TRUE(range.valid);
  EXPECT_FLOAT_EQ(range.min, 0.0f);
  EXPECT_FLOAT_EQ(range.max, std::sqrt(125.0f));

  const DrawDepthSource source(buffer.data(), 3, 12, &decl, matrices.data(), 0);
  EXPECT_FLOAT_EQ(source.GetDistance().max, std::sqrt(125.0f));
  EXPECT_FALSE(DrawDepthSource().GetDistance().valid);
}

TEST(DrawDepth, FirstVertexMatrix)
{
  const Matrices matrices = Identity();
  const PortableVertexDeclaration shared = MakeDecl(12, 0, 3);
  const std::vector<u8> shared_buffer = MakeBuffer(shared, {{0, 0, -1}});
  const DrawDepthSource shared_source(shared_buffer.data(), 1, 12, &shared, matrices.data(), 6);
  EXPECT_FALSE(shared_source.HasPerVertexMatrix());
  EXPECT_EQ(shared_source.FirstVertexMatrix(), &matrices[6 * 4]);

  // The first vertex's own index wins (masked to 6 bits), not the shared one.
  const PortableVertexDeclaration own = MakeDecl(16, 4, 3, 0);
  const std::vector<u8> own_buffer = MakeBuffer(own, {{0, 0, -1, 0x49}, {0, 0, -1, 3}});
  const DrawDepthSource own_source(own_buffer.data(), 2, 16, &own, matrices.data(), 6);
  EXPECT_TRUE(own_source.HasPerVertexMatrix());
  EXPECT_EQ(own_source.FirstVertexMatrix(), &matrices[9 * 4]);

  EXPECT_EQ(DrawDepthSource().FirstVertexMatrix(), nullptr);
  const DrawDepthSource no_vertices(shared_buffer.data(), 0, 12, &shared, matrices.data(), 6);
  EXPECT_EQ(no_vertices.FirstVertexMatrix(), nullptr);
}

TEST(DrawDepth, ConstraintRule)
{
  const PortableVertexDeclaration decl = MakeDecl(12, 0, 3);
  const Matrices matrices = Identity();
  const std::vector<u8> buffer = MakeBuffer(decl, {{0, 0, -1}, {0, 0, -5}});
  const DrawDepthSource source(buffer.data(), 2, 12, &decl, matrices.data(), 0);
  const DrawDepthSource empty;

  // No limit: always true, even without a source.
  EXPECT_TRUE(DrawPassesDepthConstraints(nullptr, 0.0f, 0.0f));
  EXPECT_TRUE(DrawPassesDepthConstraints(nullptr, -1.0f, -1.0f));
  // A limit without a known depth: no match.
  EXPECT_FALSE(DrawPassesDepthConstraints(nullptr, 0.0f, 10.0f));
  EXPECT_FALSE(DrawPassesDepthConstraints(&empty, 0.0f, 10.0f));

  // The range is 1..5.
  EXPECT_TRUE(DrawPassesDepthConstraints(&source, 0.0f, 5.0f));
  EXPECT_FALSE(DrawPassesDepthConstraints(&source, 0.0f, 4.9f));
  EXPECT_TRUE(DrawPassesDepthConstraints(&source, 1.0f, 0.0f));
  EXPECT_FALSE(DrawPassesDepthConstraints(&source, 1.1f, 0.0f));
  EXPECT_TRUE(DrawPassesDepthConstraints(&source, 0.5f, 6.0f));
  EXPECT_FALSE(DrawPassesDepthConstraints(&source, 2.0f, 6.0f));
}

TEST(DrawDepth, IsWithinStopsAtTheFirstVertexOutside)
{
  const PortableVertexDeclaration decl = MakeDecl(12, 0, 3);
  const Matrices matrices = Identity();
  // A level's draw against a HUD's limits: its first vertex is outside.
  std::vector<u8> buffer = MakeBuffer(decl, {{0, 0, -300}, {0, 0, -1}, {0, 0, -2}});
  DrawDepthRange range;
  EXPECT_FALSE(
      DrawDepthIsWithin(buffer.data(), 3, 12, decl, matrices.data(), 0, 0.5f, 5.0f, &range));
  // The other vertices were not read: there is no range.
  EXPECT_FALSE(range.valid);

  // Nor does the source keep one: Get() reads the vertices as they are then.
  const DrawDepthSource source(buffer.data(), 3, 12, &decl, matrices.data(), 0);
  EXPECT_FALSE(DrawPassesDepthConstraints(&source, 0.5f, 5.0f));
  const float z = -900.0f;
  std::memcpy(buffer.data() + 2 * 12 + 8, &z, sizeof(z));
  EXPECT_FLOAT_EQ(source.Get().max, 900.0f);
  EXPECT_FLOAT_EQ(source.Get().min, 1.0f);
  // With the range known, the rule uses it.
  EXPECT_TRUE(DrawPassesDepthConstraints(&source, 1.0f, 900.0f));
  EXPECT_FALSE(DrawPassesDepthConstraints(&source, 1.0f, 899.0f));
}

TEST(DrawDepth, IsWithinKeepsTheRangeItReadWhole)
{
  const PortableVertexDeclaration decl = MakeDecl(12, 0, 3);
  const Matrices matrices = Identity();
  std::vector<u8> buffer = MakeBuffer(decl, {{0, 0, -1}, {0, 0, -2}, {0, 0, -1.5f}});
  DrawDepthRange range;
  EXPECT_TRUE(
      DrawDepthIsWithin(buffer.data(), 3, 12, decl, matrices.data(), 0, 0.5f, 5.0f, &range));
  ASSERT_TRUE(range.valid);
  EXPECT_FLOAT_EQ(range.min, 1.0f);
  EXPECT_FLOAT_EQ(range.max, 2.0f);

  const DrawDepthSource source(buffer.data(), 3, 12, &decl, matrices.data(), 0);
  EXPECT_TRUE(DrawPassesDepthConstraints(&source, 0.5f, 5.0f));
  // The vertices are not read again.
  const float z = -900.0f;
  std::memcpy(buffer.data() + 8, &z, sizeof(z));
  EXPECT_FLOAT_EQ(source.Get().max, 2.0f);
  EXPECT_TRUE(DrawPassesDepthConstraints(&source, 0.5f, 5.0f));
}

TEST(DrawDepth, IsWithinAgreesWithTheRange)
{
  const PortableVertexDeclaration decl = MakeDecl(16, 4, 3, 0);
  Matrices matrices = Identity();
  SetZRow(matrices, 3, 0, 0, 2, 0);
  SetZRow(matrices, 6, 0, 0, 1, -3);
  // A small generator: the test must not depend on the platform's.
  u32 seed = 12345;
  const auto next = [&seed] {
    seed = seed * 1664525u + 1013904223u;
    return (seed >> 8) & 0xffff;
  };
  const float limits[] = {0.0f, 0.5f, 2.0f, 5.0f, 20.0f};
  for (int draw = 0; draw < 400; ++draw)
  {
    const u32 count = 1 + next() % 40;
    std::vector<Vertex> vertices(count);
    const float centre = static_cast<float>(next() % 12);
    for (Vertex& vertex : vertices)
    {
      vertex = {0.0f, 0.0f, -(centre + static_cast<float>(next() % 300) / 100.0f),
                (next() % 3) * 3};
    }
    const std::vector<u8> buffer = MakeBuffer(decl, vertices);
    // Small draws are read whole, big ones sampled.
    const u32 max_samples = draw % 2 ? DRAW_DEPTH_MAX_SAMPLES : 8;
    const DrawDepthRange range = Compute(decl, buffer, count, matrices, 0, max_samples);
    ASSERT_TRUE(range.valid);
    for (const float min_depth : limits)
    {
      for (const float max_depth : limits)
      {
        const bool expected = (max_depth <= 0.0f || range.max <= max_depth) &&
                              (min_depth <= 0.0f || range.min >= min_depth);
        DrawDepthRange full;
        EXPECT_EQ(DrawDepthIsWithin(buffer.data(), count, decl.stride, decl, matrices.data(), 0,
                                    min_depth, max_depth, &full, max_samples),
                  expected)
            << "draw " << draw << " limits " << min_depth << " " << max_depth;
        if (expected)
        {
          ASSERT_TRUE(full.valid);
          EXPECT_EQ(full.min, range.min);
          EXPECT_EQ(full.max, range.max);
          EXPECT_EQ(full.sampled, range.sampled);
        }
      }
    }
  }
}

TEST(DrawDepth, NaNDepthsDoNotMatch)
{
  const PortableVertexDeclaration decl = MakeDecl(12, 0, 3);
  Matrices matrices = Identity();
  const float nan = std::numeric_limits<float>::quiet_NaN();
  // A position matrix the game left unset: every depth is NaN, and the range is +inf to -inf.
  SetZRow(matrices, 0, 0, 0, 1, nan);
  const std::vector<u8> buffer = MakeBuffer(decl, {{0, 0, -1}, {0, 0, -2}});
  EXPECT_FALSE(DrawDepthIsWithin(buffer.data(), 2, 12, decl, matrices.data(), 0, 0.5f, 5.0f));
  EXPECT_FALSE(DrawDepthIsWithin(buffer.data(), 2, 12, decl, matrices.data(), 0, 0.0f, 5.0f));
  EXPECT_FALSE(DrawDepthIsWithin(buffer.data(), 2, 12, decl, matrices.data(), 0, 0.5f, 0.0f));
  const DrawDepthSource fresh(buffer.data(), 2, 12, &decl, matrices.data(), 0);
  EXPECT_FALSE(DrawPassesDepthConstraints(&fresh, 0.5f, 5.0f));
  // The same from a range read before (the agent's capture reads it for every draw).
  const DrawDepthSource read(buffer.data(), 2, 12, &decl, matrices.data(), 0);
  EXPECT_TRUE(read.Get().valid);
  EXPECT_FALSE(DrawPassesDepthConstraints(&read, 0.5f, 5.0f));

  // One vertex without a depth among others: it is left out, as the range leaves it out.
  matrices = Identity();
  const std::vector<u8> mixed = MakeBuffer(decl, {{0, 0, -1}, {0, 0, nan}, {0, 0, -2}});
  EXPECT_TRUE(DrawDepthIsWithin(mixed.data(), 3, 12, decl, matrices.data(), 0, 0.5f, 5.0f));
  EXPECT_FALSE(DrawDepthIsWithin(mixed.data(), 3, 12, decl, matrices.data(), 0, 1.5f, 5.0f));
  const DrawDepthSource mixed_read(mixed.data(), 3, 12, &decl, matrices.data(), 0);
  EXPECT_FLOAT_EQ(mixed_read.Get().max, 2.0f);
  EXPECT_TRUE(DrawPassesDepthConstraints(&mixed_read, 0.5f, 5.0f));
}

TEST(DrawDepth, IsWithinNeedsReadableVertices)
{
  const Matrices matrices = Identity();
  PortableVertexDeclaration decl = MakeDecl(12, 0, 3);
  const std::vector<u8> buffer = MakeBuffer(decl, {{0, 0, -1}});
  EXPECT_FALSE(DrawDepthIsWithin(buffer.data(), 0, 12, decl, matrices.data(), 0, 0.5f, 5.0f));
  EXPECT_FALSE(DrawDepthIsWithin(nullptr, 1, 12, decl, matrices.data(), 0, 0.5f, 5.0f));
  decl.position.type = ComponentFormat::Short;
  DrawDepthRange range;
  EXPECT_FALSE(
      DrawDepthIsWithin(buffer.data(), 1, 12, decl, matrices.data(), 0, 0.5f, 5.0f, &range));
  EXPECT_FALSE(range.valid);
}

TEST(DrawDepth, ViewBounds)
{
  const PortableVertexDeclaration decl = MakeDecl(12, 0, 3);
  Matrices matrices{};
  // Matrix 0: the identity rotation with a translation of (1, 2, -10).
  SetMatrix(matrices, 0, {1, 0, 0, 1, 0, 1, 0, 2, 0, 0, 1, -10});
  const std::vector<u8> buffer = MakeBuffer(decl, {{0, 0, 0}, {4, -6, 2}, {-2, 2, -4}});
  const DrawViewBounds bounds =
      ComputeDrawViewBounds(buffer.data(), 3, decl.stride, decl, matrices.data(), 0);
  ASSERT_TRUE(bounds.valid);
  EXPECT_FALSE(bounds.sampled);
  // (1, 2, -10), (5, -4, -8), (-1, 4, -14).
  ASSERT_EQ(bounds.points.size(), 3u);
  EXPECT_FLOAT_EQ(bounds.points[1][0], 5.0f);
  EXPECT_FLOAT_EQ(bounds.points[1][1], -4.0f);
  EXPECT_FLOAT_EQ(bounds.points[1][2], -8.0f);
  EXPECT_FLOAT_EQ(bounds.min[0], -1.0f);
  EXPECT_FLOAT_EQ(bounds.max[0], 5.0f);
  EXPECT_FLOAT_EQ(bounds.min[1], -4.0f);
  EXPECT_FLOAT_EQ(bounds.max[1], 4.0f);
  EXPECT_FLOAT_EQ(bounds.min[2], -14.0f);
  EXPECT_FLOAT_EQ(bounds.max[2], -8.0f);
  EXPECT_FLOAT_EQ(bounds.centroid[0], 5.0f / 3.0f);
  EXPECT_FLOAT_EQ(bounds.centroid[1], 2.0f / 3.0f);
  EXPECT_FLOAT_EQ(bounds.centroid[2], -32.0f / 3.0f);

  const DrawViewBounds none =
      ComputeDrawViewBounds(buffer.data(), 0, decl.stride, decl, matrices.data(), 0);
  EXPECT_FALSE(none.valid);
  EXPECT_TRUE(none.points.empty());
  EXPECT_TRUE(std::isnan(none.centroid[2]));
}

TEST(DrawDepth, ViewBoundsPerVertexMatricesAndSampling)
{
  const PortableVertexDeclaration decl = MakeDecl(16, 4, 3, 0);
  Matrices matrices{};
  SetMatrix(matrices, 0, {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0});
  // Matrix 5 (0x45 & 0x3f) moves its vertices 100 units to the right.
  SetMatrix(matrices, 5, {1, 0, 0, 100, 0, 1, 0, 0, 0, 0, 1, 0});
  std::vector<Vertex> vertices(1000, Vertex{0, 0, -1, 0});
  vertices[999] = {0, 0, -1, 0x45};  // The last vertex is always read.
  const std::vector<u8> buffer = MakeBuffer(decl, vertices);
  const DrawViewBounds bounds =
      ComputeDrawViewBounds(buffer.data(), 1000, decl.stride, decl, matrices.data(), 9, 8);
  ASSERT_TRUE(bounds.valid);
  EXPECT_TRUE(bounds.sampled);
  EXPECT_LE(bounds.points.size(), 9u);
  EXPECT_FLOAT_EQ(bounds.min[0], 0.0f);
  EXPECT_FLOAT_EQ(bounds.max[0], 100.0f);
}

TEST(DrawDepth, SourceDerivesDepthFromViewBounds)
{
  const PortableVertexDeclaration decl = MakeDecl(12, 0, 3);
  Matrices matrices{};
  SetMatrix(matrices, 0, {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, -10});
  std::vector<u8> buffer = MakeBuffer(decl, {{0, 0, 2}, {0, 0, -4}});
  const DrawDepthSource source(buffer.data(), 2, 12, &decl, matrices.data(), 0);
  EXPECT_FLOAT_EQ(source.GetViewBounds().min[2], -14.0f);
  EXPECT_FLOAT_EQ(source.GetViewBounds().max[2], -8.0f);
  // Get() comes from the bounds: the buffer is not read again.
  const float z = -90.0f;
  std::memcpy(buffer.data() + 8, &z, sizeof(z));
  ASSERT_TRUE(source.Get().valid);
  EXPECT_FLOAT_EQ(source.Get().min, 8.0f);
  EXPECT_FLOAT_EQ(source.Get().max, 14.0f);
  EXPECT_FALSE(source.Get().sampled);
  EXPECT_FLOAT_EQ(source.GetFew().min, 8.0f);

  // The other way round, the bounds read the vertices (Get() keeps its own result).
  const DrawDepthSource depth_first(buffer.data(), 2, 12, &decl, matrices.data(), 0);
  EXPECT_FLOAT_EQ(depth_first.Get().max, 100.0f);
  EXPECT_FLOAT_EQ(depth_first.GetViewBounds().min[2], -100.0f);
  EXPECT_FLOAT_EQ(depth_first.Get().max, 100.0f);

  EXPECT_FALSE(DrawDepthSource().GetViewBounds().valid);
  EXPECT_FALSE(DrawDepthSource().Get().valid);
}

TEST(DrawDepth, ViewportAreaOfAnOrthographicBar)
{
  // Beyond Good & Evil's bottom bar: x 0..1, y 0..0.13 in an orthographic 0..1 / 1..0 projection
  // (NDC = 2 x - 1, 2 y - 1) and a viewport whose half height is negative (Y down).
  DrawViewBounds bounds;
  bounds.points = {{0, 0, 0}, {1, 0, 0}, {0, 0.13f, 0}, {1, 0.13f, 0}};
  bounds.valid = true;
  const std::array<float, 6> ortho = {2.0f, -1.0f, 2.0f, -1.0f, -1.0f, 0.0f};
  const DrawViewportArea area = ComputeDrawViewportArea(bounds, ortho, false, 320.0f, -224.0f);
  ASSERT_TRUE(area.valid);
  EXPECT_NEAR(area.box[0], 0.0f, 1e-6f);
  EXPECT_NEAR(area.box[1], 0.87f, 1e-6f);
  EXPECT_NEAR(area.box[2], 1.0f, 1e-6f);
  EXPECT_NEAR(area.box[3], 1.0f, 1e-6f);

  // Flipped viewport: the same bar is at the top.
  const DrawViewportArea flipped = ComputeDrawViewportArea(bounds, ortho, false, 320.0f, 224.0f);
  ASSERT_TRUE(flipped.valid);
  EXPECT_NEAR(flipped.box[1], 0.0f, 1e-6f);
  EXPECT_NEAR(flipped.box[3], 0.13f, 1e-6f);
}

TEST(DrawDepth, ViewportAreaOfAPerspectiveDraw)
{
  // A square 1 unit across, 4 units in front of a camera of x and y scale 2, no offset: NDC
  // +-0.25, the middle half of the viewport.
  DrawViewBounds bounds;
  bounds.points = {{-0.5f, -0.5f, -4}, {0.5f, 0.5f, -4}};
  bounds.valid = true;
  const std::array<float, 6> persp = {2.0f, 0.0f, 2.0f, 0.0f, -1.0f, -0.1f};
  const DrawViewportArea area = ComputeDrawViewportArea(bounds, persp, true, 320.0f, -240.0f);
  ASSERT_TRUE(area.valid);
  EXPECT_NEAR(area.box[0], 0.375f, 1e-6f);
  EXPECT_NEAR(area.box[1], 0.375f, 1e-6f);
  EXPECT_NEAR(area.box[2], 0.625f, 1e-6f);
  EXPECT_NEAR(area.box[3], 0.625f, 1e-6f);

  // A vertex behind the camera: no area.
  bounds.points.push_back({0, 0, 1});
  EXPECT_FALSE(ComputeDrawViewportArea(bounds, persp, true, 320.0f, -240.0f).valid);
}

TEST(DrawDepth, AreaConstraintRule)
{
  const PortableVertexDeclaration decl = MakeDecl(12, 0, 3);
  Matrices matrices{};
  SetMatrix(matrices, 0, {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0});
  // A bar along the bottom (y 0..0.13) and a quad over the whole frame.
  const std::vector<u8> bar =
      MakeBuffer(decl, {{0, 0, 0}, {1, 0, 0}, {0, 0.13f, 0}, {1, 0.13f, 0}});
  const std::vector<u8> full = MakeBuffer(decl, {{0, 0, 0}, {1, 0, 0}, {0, 1, 0}, {1, 1, 0}});
  const DrawDepthSource bar_source(bar.data(), 4, 12, &decl, matrices.data(), 0);
  const DrawDepthSource full_source(full.data(), 4, 12, &decl, matrices.data(), 0);
  const std::array<float, 6> ortho = {2.0f, -1.0f, 2.0f, -1.0f, -1.0f, 0.0f};
  const std::array<float, 4> bottom = {0.0f, 0.85f, 1.0f, 1.0f};
  EXPECT_TRUE(DrawPassesAreaConstraint(&bar_source, bottom, ortho, false, 320.0f, -224.0f));
  EXPECT_FALSE(DrawPassesAreaConstraint(&full_source, bottom, ortho, false, 320.0f, -224.0f));
  EXPECT_FALSE(DrawPassesAreaConstraint(nullptr, bottom, ortho, false, 320.0f, -224.0f));
}
