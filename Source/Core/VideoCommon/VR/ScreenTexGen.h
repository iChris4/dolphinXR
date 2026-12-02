// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <optional>

// Texture coordinates that are a vertex's place on the game's screen (PerEyeScreenTexCoords).
//
// A game that reflects its scene in a floor renders the mirrored scene, copies the screen to a
// texture, then draws the floor with a texgen whose matrix is the camera's projection: each pixel
// of the floor reads the copy where it lies on the screen (Super Monkey Ball's bonus floors). In VR
// each eye renders its own mirrored scene into its layer of the copy, but the texgen still projects
// with the game's camera, so each eye read its layer at the wrong place and the reflections stood
// beside the objects, on opposite sides in the two eyes. The geometry shader (or the multiview
// vertex shader) computes the same projection with the eye's clip position instead.
namespace VR::ScreenTexGen
{
// Rows of a 3x4 matrix: (s, t, q) = rows . (x, y, z, 1).
using Matrix34 = std::array<std::array<float, 4>, 3>;
// A texgen in terms of the clip position: s = rows[0] . (clip_x, clip_y, clip_w), the same for t
// and q (no clip z term).
using ClipRows = std::array<std::array<float, 3>, 3>;

// raw_projection: the game's perspective projection (xfmem.projection.rawProjection):
// clip_x = p0 x + p1 z, clip_y = p2 y + p3 z, clip_z = p4 z + p5, clip_w = -z, in view space.
// position: the draw's position matrix (model to view space). tex: the texgen's matrix from the
// model-space position (after the dual-texture post matrix, if any).
// Returns the texgen as rows on the clip position when tex = S * projection * position for some S
// without a clip z term: the texture coordinates then depend only on where the vertex is on the
// screen. nullopt for anything else (planar mappings, light projections, constants), or when the
// matrices are singular.
std::optional<ClipRows> FitScreenTexGen(const std::array<float, 6>& raw_projection,
                                        const Matrix34& position, const Matrix34& tex);

// The screen axes a texgen reads mirrored: u growing to the left ({x}), or v growing upward ({y}).
// A game mirrors its reflection pass this way to keep the triangle winding (Super Monkey Ball
// mirrors x in view space as well as the floor's plane) and reads the copy mirrored back. The
// mirror is about the game camera's axis, so for an eye beside it the shaders look up where the
// eye sees the vertex mirrored in view space: exact at the vertex's depth, so a reflection keeps
// its place under the objects that touch the floor. Both false for a rotated or sheared mapping.
struct MirroredAxes
{
  bool x = false;
  bool y = false;
};
MirroredAxes GetMirroredAxes(const ClipRows& rows);
}  // namespace VR::ScreenTexGen
