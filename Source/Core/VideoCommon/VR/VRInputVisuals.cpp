// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoCommon/VR/VRInputVisuals.h"

#ifdef ENABLE_VR

#include <algorithm>
#include <cmath>

#include "VideoCommon/VR/VRMenuWidgets.h"

namespace VR::InputVisuals
{
namespace
{
constexpr float NAME_FONT_SIZE = 20.0f;
constexpr float ROUNDING = 6.0f;

constexpr ImU32 WELL_COLOR = IM_COL32(15, 18, 24, 255);
constexpr ImU32 RIM_COLOR = IM_COL32(92, 104, 124, 255);
constexpr ImU32 YELLOW_WELL_COLOR = IM_COL32(48, 41, 12, 255);
constexpr ImU32 YELLOW_RIM_COLOR = IM_COL32(204, 172, 60, 255);
constexpr ImU32 GUIDE_COLOR = IM_COL32(255, 255, 255, 28);
constexpr ImU32 DEAD_ZONE_COLOR = IM_COL32(255, 255, 255, 30);
constexpr ImU32 MARK_COLOR = IM_COL32(255, 255, 255, 110);
constexpr ImU32 ON_COLOR_TEXT = IM_COL32(12, 15, 20, 255);

ImU32 WithAlpha(ImU32 color, int alpha)
{
  return (color & ~IM_COL32_A_MASK) | (static_cast<ImU32>(alpha) << IM_COL32_A_SHIFT);
}

// From the center to where the stick is.
void DrawDeflection(ImDrawList* list, const ImVec2& center, const ImVec2& tip, float radius,
                    ImU32 color)
{
  const float dot = radius * 0.17f;
  list->AddLine(center, tip, WithAlpha(color, 130), radius * 0.08f);
  list->AddCircleFilled(tip, dot, color);
  list->AddCircle(tip, dot, IM_COL32_WHITE, 0, 2.0f);
}

void DrawGuides(ImDrawList* list, const ImVec2& center, float radius)
{
  list->AddLine({center.x - radius, center.y}, {center.x + radius, center.y}, GUIDE_COLOR, 2.0f);
  list->AddLine({center.x, center.y - radius}, {center.x, center.y + radius}, GUIDE_COLOR, 2.0f);
}
}  // namespace

void DrawStick(ImDrawList* list, const ImVec2& center, float radius, const Stick& stick)
{
  const auto to_screen = [&](const ImVec2& point) {
    return ImVec2{center.x + point.x * radius, center.y - point.y * radius};
  };
  const auto make_path = [&](const std::vector<ImVec2>& points) {
    list->PathClear();
    for (const ImVec2& point : points)
      list->PathLineTo(to_screen(point));
  };

  make_path(stick.gate);
  list->PathFillConvex(stick.is_yellow ? YELLOW_WELL_COLOR : WELL_COLOR);
  DrawGuides(list, center, radius * 0.9f);
  // Its shape can come from a calibration.
  make_path(stick.dead_zone);
  list->PathFillConcave(DEAD_ZONE_COLOR);
  // Dashed, as on the desktop.
  for (size_t i = 0; i + 1 < stick.input_range.size(); i += 2)
  {
    list->AddLine(to_screen(stick.input_range[i]), to_screen(stick.input_range[i + 1]), MARK_COLOR,
                  2.0f);
  }
  make_path(stick.gate);
  list->PathStroke(stick.is_yellow ? YELLOW_RIM_COLOR : RIM_COLOR, ImDrawFlags_Closed, 3.0f);

  // What is read stays visible where it differs from what the game gets.
  list->AddCircle(to_screen(stick.raw), radius * 0.12f, MARK_COLOR, 0, 2.5f);
  DrawDeflection(list, center, to_screen(stick.adjusted), radius, GAME_COLOR);
}

void DrawControllerStick(ImDrawList* list, const ImVec2& center, float radius,
                         const ImVec2& position, bool clicked, ImU32 color)
{
  list->AddCircleFilled(center, radius, clicked ? WithAlpha(color, 90) : WELL_COLOR);
  DrawGuides(list, center, radius * 0.9f);
  list->AddCircle(center, radius, clicked ? color : RIM_COLOR, 0, clicked ? 6.0f : 3.0f);
  DrawDeflection(list, center, {center.x + position.x * radius, center.y - position.y * radius},
                 radius, color);
}

void DrawBar(ImDrawList* list, const ImVec2& min, const ImVec2& max, const Bar& bar, ImU32 color)
{
  const float width = max.x - min.x;
  const auto fill_to = [&](float value, ImU32 fill_color) {
    // Clipped, for the round corners at any value.
    list->PushClipRect(min, {min.x + width * std::clamp(value, 0.0f, 1.0f), max.y}, true);
    list->AddRectFilled(min, max, fill_color, ROUNDING);
    list->PopClipRect();
  };
  list->AddRectFilled(min, max, WELL_COLOR, ROUNDING);
  fill_to(bar.dead_zone, DEAD_ZONE_COLOR);
  fill_to(bar.value, color);
  list->AddRect(min, max, RIM_COLOR, ROUNDING, 0, 2.0f);
  if (bar.threshold > 0.0f)
  {
    const float x = min.x + width * std::min(bar.threshold, 1.0f);
    list->AddLine({x, min.y}, {x, max.y}, IM_COL32_WHITE, 2.0f);
  }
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
