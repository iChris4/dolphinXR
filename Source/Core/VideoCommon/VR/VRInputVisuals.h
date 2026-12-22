// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#ifdef ENABLE_VR

#include <string_view>
#include <vector>

#include <imgui.h>

// Drawings of what a controller reads, for the panels in the headset. Values of sticks have X to
// the right and Y up, 1 at the edge of a full gate.
namespace VR::InputVisuals
{
// What the game gets from the bindings.
constexpr ImU32 GAME_COLOR = IM_COL32(96, 214, 128, 255);

// An emulated stick, with what the desktop's mapping window shows of it.
struct Stick
{
  // The plastic shell, and in it the dead zone and how far the input is expected to reach.
  // Clockwise on screen.
  std::vector<ImVec2> gate;
  std::vector<ImVec2> dead_zone;
  std::vector<ImVec2> input_range;
  // What the bindings read, and what the game gets.
  ImVec2 raw;
  ImVec2 adjusted;
  // The GameCube's C Stick is yellow.
  bool is_yellow = false;
};
void DrawStick(ImDrawList* list, const ImVec2& center, float radius, const Stick& stick);

// The stick of a VR controller. Its rim lights up while it is clicked.
void DrawControllerStick(ImDrawList* list, const ImVec2& center, float radius,
                         const ImVec2& position, bool clicked, ImU32 color);

struct Bar
{
  float value = 0.0f;
  // Drawn when they are not 0: the part at the start that does nothing, and where a button is
  // pressed.
  float dead_zone = 0.0f;
  float threshold = 0.0f;
};
void DrawBar(ImDrawList* list, const ImVec2& min, const ImVec2& max, const Bar& bar, ImU32 color);

// A button's name in a box that lights up. GetButtonWidth() is for DrawButton()'s `min` and `max`.
float GetButtonWidth(std::string_view name);
void DrawButton(ImDrawList* list, const ImVec2& min, const ImVec2& max, std::string_view name,
                bool pressed, ImU32 color);
}  // namespace VR::InputVisuals

#endif  // ENABLE_VR
