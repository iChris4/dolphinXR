// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <optional>

// Sky as Passthrough: the sky the skybox detection finds is a camera window only above the
// horizon. Below it (the lower half of a dome, the floor some games put under their sea) the sky
// stays opaque: games draw translucent water over it, which would show the camera feed through.
//
// The pixel shader tests each fragment against its eye's horizon, a line in framebuffer pixels
// (cvr_sky_horizon). A direction d of the game's view space lands at (x, y, w) = M d, M the eye's
// rows (x, y and -z_eye, as the stereo projection computes them); it is above the horizon when
// up . d > 0, that is l . (ndc_x, ndc_y, 1) > 0 with l = M^-T up (w > 0 for what the eye sees).
// The projection then flips x and y by the pixel center's signs and moves them by it, and the
// viewport maps NDC to pixels (NDC y up, pixel y down from the viewport's top, as gl_FragCoord on
// Vulkan): l becomes a line in pixels.
namespace VR::SkyHorizon
{
using Row = std::array<float, 4>;

// eye_projection: each eye's x and y rows (left eye 0 and 1, right eye 2 and 3) and eye_z_row
// each eye's z row, as GeometryShaderConstants holds them. pixel_center: the projection's pixel
// center correction (its signs flip the axes). up: the sky model's up axis in the game's view
// space. viewport: x, y, width and height in framebuffer pixels. Returns each eye's line (a, b, c,
// 1): a x + b y + c > 0 above the horizon; nothing when the rows or the viewport are degenerate.
std::optional<std::array<Row, 2>> ComputeLines(const std::array<Row, 4>& eye_projection,
                                               const std::array<Row, 2>& eye_z_row,
                                               const Row& pixel_center,
                                               const std::array<float, 3>& up,
                                               const std::array<float, 4>& viewport);

// Lines that put every pixel above the horizon: the whole sky is a camera window (a game's
// PassthroughWholeSky, for a sky in space with no ground under it).
constexpr std::array<Row, 2> WHOLE_SKY_LINES{{{0.0f, 0.0f, 1.0f, 1.0f}, {0.0f, 0.0f, 1.0f, 1.0f}}};
}  // namespace VR::SkyHorizon
