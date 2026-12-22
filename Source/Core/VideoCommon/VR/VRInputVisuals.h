// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#ifdef ENABLE_VR

#include <string_view>

#include <imgui.h>

// Drawings of what a controller reads, for the panels in the headset. Positions of sticks have X
// to the right and Y up, 1 at the rim.
namespace VR::InputVisuals
{
// The stick of a VR controller. Its rim lights up while it is clicked.
void DrawControllerStick(ImDrawList* list, const ImVec2& center, float radius,
                         const ImVec2& position, bool clicked, ImU32 color);

// The finger on a trackpad, which lights up with how hard it presses. Without a finger, there is
// no mark.
void DrawTrackpad(ImDrawList* list, const ImVec2& center, float radius, const ImVec2& position,
                  float force, ImU32 color);

void DrawBar(ImDrawList* list, const ImVec2& min, const ImVec2& max, float value, ImU32 color);

// A button's name in a box that lights up. GetButtonWidth() is for DrawButton()'s `min` and `max`.
float GetButtonWidth(std::string_view name);
void DrawButton(ImDrawList* list, const ImVec2& min, const ImVec2& max, std::string_view name,
                bool pressed, ImU32 color);
}  // namespace VR::InputVisuals

#endif  // ENABLE_VR
