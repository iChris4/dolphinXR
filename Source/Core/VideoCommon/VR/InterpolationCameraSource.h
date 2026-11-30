// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// The game camera a VR game patch (Core/VRPatch) reads from the game's memory for frame
// interpolation (vr.set_interpolation_camera): its view matrix (world -> view, the 3x4 rows of a
// GX position matrix), once per VI field, from the CPU thread. The last fields' views are kept;
// each sealed frame takes them (VR::FrameInterpolation), and the matcher finds which one the frame
// was drawn with: the view some of its draws use as their position matrix (RenderWare draws its
// level with the camera's view alone). No field number is needed: with dual core the CPU thread
// runs a frame ahead of the video thread, by a varying amount, and in single core a frame is
// sealed before the field that reads its camera.

#include <array>
#include <optional>
#include <vector>

#include "Common/CommonTypes.h"

namespace VR::InterpolationCameraSource
{
using View = std::array<float, 12>;

// Which of the camera's motions are cuts (the game put it elsewhere), not blended across.
enum class CutRule : u8
{
  // A change of its travel from the frame before (IsCameraCut): a camera that moves steadily.
  Travel,
  // Only a jump (IsCameraJump): a camera that starts and stops abruptly, whose travel changes from
  // one frame to the next as it moves (Skies of Arcadia's battle camera).
  Jumps,
};

// This field's view, or nothing (no patch gave one: the views kept are dropped), and the rule for
// its cuts. CPU thread, once per field.
void Publish(const std::optional<View>& view, CutRule cuts = CutRule::Travel);
// The views of the last fields, oldest first, without a view repeated from the field before
// (empty: none). Any thread.
std::vector<View> GetRecent();
// The cut rule given with the last view. Any thread.
CutRule GetCutRule();
}  // namespace VR::InterpolationCameraSource
