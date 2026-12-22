// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoCommon/VR/VRInputVisuals.h"

#ifdef ENABLE_VR

#include <algorithm>

#include "VideoCommon/VR/VRMenuWidgets.h"

namespace VR::InputVisuals
{
namespace
{
constexpr float NAME_FONT_SIZE = 20.0f;
constexpr float ROUNDING = 6.0f;

constexpr ImU32 WELL_COLOR = IM_COL32(15, 18, 24, 255);
constexpr ImU32 RIM_COLOR = IM_COL32(92, 104, 124, 255);
constexpr ImU32 GUIDE_COLOR = IM_COL32(255, 255, 255, 28);
constexpr ImU32 ON_COLOR_TEXT = IM_COL32(12, 15, 20, 255);

ImU32 WithAlpha(ImU32 color, int alpha)
{
  return (color & ~IM_COL32_A_MASK) | (static_cast<ImU32>(alpha) << IM_COL32_A_SHIFT);
}

void DrawGuides(ImDrawList* list, const ImVec2& center, float radius)
{
  const float guide = radius * 0.9f;
  list->AddLine({center.x - guide, center.y}, {center.x + guide, center.y}, GUIDE_COLOR, 2.0f);
  list->AddLine({center.x, center.y - guide}, {center.x, center.y + guide}, GUIDE_COLOR, 2.0f);
}

void DrawDot(ImDrawList* list, const ImVec2& center, float radius, ImU32 color)
{
  list->AddCircleFilled(center, radius, color);
  list->AddCircle(center, radius, IM_COL32_WHITE, 0, 2.0f);
}
}  // namespace

void DrawControllerStick(ImDrawList* list, const ImVec2& center, float radius,
                         const ImVec2& position, bool clicked, ImU32 color)
{
  list->AddCircleFilled(center, radius, clicked ? WithAlpha(color, 90) : WELL_COLOR);
  DrawGuides(list, center, radius);
  list->AddCircle(center, radius, clicked ? color : RIM_COLOR, 0, clicked ? 6.0f : 3.0f);

  const ImVec2 tip{center.x + position.x * radius, center.y - position.y * radius};
  list->AddLine(center, tip, WithAlpha(color, 130), radius * 0.08f);
  DrawDot(list, tip, radius * 0.17f, color);
}

void DrawTrackpad(ImDrawList* list, const ImVec2& center, float radius, const ImVec2& position,
                  float force, ImU32 color)
{
  const ImVec2 min{center.x - radius, center.y - radius};
  const ImVec2 max{center.x + radius, center.y + radius};
  const float rounding = radius * 0.4f;
  list->AddRectFilled(min, max, WELL_COLOR, rounding);
  list->AddRectFilled(min, max,
                      WithAlpha(color, static_cast<int>(150.0f * std::clamp(force, 0.0f, 1.0f))),
                      rounding);
  DrawGuides(list, center, radius);
  list->AddRect(min, max, RIM_COLOR, rounding, 0, 3.0f);

  if (position.x == 0.0f && position.y == 0.0f && force <= 0.0f)
    return;
  const float reach = radius * 0.83f;
  DrawDot(list, {center.x + position.x * reach, center.y - position.y * reach}, radius * 0.17f,
          color);
}

void DrawBar(ImDrawList* list, const ImVec2& min, const ImVec2& max, float value, ImU32 color)
{
  list->AddRectFilled(min, max, WELL_COLOR, ROUNDING);
  // Clipped, for the round corners at any value.
  list->PushClipRect(min, {min.x + (max.x - min.x) * std::clamp(value, 0.0f, 1.0f), max.y}, true);
  list->AddRectFilled(min, max, color, ROUNDING);
  list->PopClipRect();
  list->AddRect(min, max, RIM_COLOR, ROUNDING, 0, 2.0f);
}

float GetButtonWidth(std::string_view name)
{
  return MenuWidgets::MeasureText(NAME_FONT_SIZE, name) + 24.0f;
}

void DrawButton(ImDrawList* list, const ImVec2& min, const ImVec2& max, std::string_view name,
                bool pressed, ImU32 color)
{
  list->AddRectFilled(min, max, pressed ? color : WELL_COLOR, ROUNDING);
  list->AddRect(min, max, pressed ? color : RIM_COLOR, ROUNDING, 0, 2.0f);
  const float text_width = MenuWidgets::MeasureText(NAME_FONT_SIZE, name);
  MenuWidgets::AddText(
      list, NAME_FONT_SIZE,
      {(min.x + max.x - text_width) * 0.5f, (min.y + max.y - NAME_FONT_SIZE) * 0.5f},
      pressed ? ON_COLOR_TEXT : MenuWidgets::DIM_COLOR, name);
}
}  // namespace VR::InputVisuals

#endif  // ENABLE_VR
