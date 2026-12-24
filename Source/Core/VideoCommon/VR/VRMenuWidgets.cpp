// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoCommon/VR/VRMenuWidgets.h"

#include <algorithm>
#include <array>
#include <cfloat>
#include <cmath>
#include <vector>

#include "Core/Config/GraphicsSettings.h"
#include "VideoCommon/VR/VRTextInput.h"

namespace VR::MenuWidgets
{
namespace
{
constexpr ImVec4 OVERRIDE_COLOR{0.98f, 0.74f, 0.25f, 1.0f};
constexpr ImVec4 ARMED_COLOR{0.70f, 0.18f, 0.15f, 1.0f};
constexpr ImVec4 ARMED_HOVERED_COLOR{0.85f, 0.25f, 0.20f, 1.0f};
constexpr ImVec4 ARMED_ACTIVE_COLOR{0.95f, 0.32f, 0.26f, 1.0f};

// Where the controls of this window's rows start, after a row's label was drawn: one column for all
// of them, that leaves room for the longest label seen so far (up to half of the window).
float GetControlColumn()
{
  constexpr ImGuiID COLUMN_ID = 0x4C41424C;
  const float needed =
      ImGui::GetItemRectMax().x - ImGui::GetWindowPos().x + ImGui::GetStyle().ItemSpacing.x;
  float* const column =
      ImGui::GetStateStorage()->GetFloatRef(COLUMN_ID, ImGui::GetFontSize() * 16.0f);
  *column = std::max(*column, std::min(needed, ImGui::GetWindowWidth() * 0.5f));
  return *column;
}

float StepButtonWidth()
{
  return ImGui::GetFrameHeight() * 1.4f;
}

void Tooltip(const char* text)
{
  if (!text || !ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
    return;
  // Long descriptions wrap instead of running off the panel.
  if (ImGui::BeginTooltip())
  {
    ImGui::PushTextWrapPos(ImGui::GetFontSize() * 26.0f);
    ImGui::TextUnformatted(text);
    ImGui::PopTextWrapPos();
    ImGui::EndTooltip();
  }
}

void MarkTouched(TouchedKeys* touched, const Config::Location& location)
{
  if (touched)
    touched->Add(location);
}

float StepValue(float value, const FloatRange& range, int direction)
{
  float result;
  if (range.step_ratio > 1.0f)
  {
    result = direction > 0 ? value * range.step_ratio : value / range.step_ratio;
  }
  else
  {
    // Snap to the step grid so repeated presses land on round values.
    result = std::round((value + direction * range.step) / range.step) * range.step;
  }
  return std::clamp(result, range.min, range.max);
}
}  // namespace

void SetStyle(ImGuiStyle* style)
{
  ImGui::StyleColorsDark(style);
  style->ScaleAllSizes(2.0f);
  style->FontSizeBase = FONT_SIZE;
  style->WindowPadding = {24.0f, 20.0f};
  style->FramePadding = {16.0f, 10.0f};
  style->ItemSpacing = {16.0f, 14.0f};
  style->ItemInnerSpacing = {12.0f, 10.0f};
  style->FrameRounding = 10.0f;
  style->GrabRounding = 10.0f;
  style->GrabMinSize = 34.0f;
  style->TabRounding = 10.0f;
  style->ScrollbarSize = 30.0f;
  style->ScrollbarRounding = 12.0f;
  style->WindowRounding = 16.0f;
  style->Colors[ImGuiCol_WindowBg] = {0.035f, 0.045f, 0.06f, 1.0f};
  style->Colors[ImGuiCol_PopupBg] = {0.06f, 0.07f, 0.09f, 1.0f};
}

float MeasureText(float size, std::string_view text)
{
  return ImGui::GetFont()
      ->CalcTextSizeA(size, FLT_MAX, 0.0f, text.data(), text.data() + text.size())
      .x;
}

void AddText(ImDrawList* list, float size, const ImVec2& position, ImU32 color,
             std::string_view text)
{
  if (!text.empty())
    list->AddText(ImGui::GetFont(), size, position, color, text.data(), text.data() + text.size());
}

bool AddElidedText(ImDrawList* list, float size, const ImVec2& position, ImU32 color,
                   std::string_view text, float max_width)
{
  if (MeasureText(size, text) <= max_width)
  {
    AddText(list, size, position, color, text);
    return false;
  }
  constexpr std::string_view DOTS = "...";
  const char* cut = text.data();
  const float width = ImGui::GetFont()
                          ->CalcTextSizeA(size, max_width - MeasureText(size, DOTS), 0.0f,
                                          text.data(), text.data() + text.size(), &cut)
                          .x;
  AddText(list, size, position, color, {text.data(), cut});
  AddText(list, size, {position.x + width, position.y}, color, DOTS);
  return true;
}

void SectionHeader(const char* text)
{
  ImGui::Spacing();
  ImGui::SeparatorText(text);
}

bool BeginPage(const char* name, ImGuiTabItemFlags flags)
{
  if (!ImGui::BeginTabItem(name, nullptr, flags))
    return false;
  ImGui::BeginChild("##page");
  return true;
}

void EndPage()
{
  ImGui::EndChild();
  ImGui::EndTabItem();
}

void BeginRow(const char* label, const char* tooltip, Config::LayerType active_layer)
{
  ImGui::AlignTextToFramePadding();
  ImGui::TextUnformatted(label);
  Tooltip(tooltip);
  if (active_layer != Config::LayerType::Base)
  {
    ImGui::SameLine();
    ImGui::TextColored(OVERRIDE_COLOR, "*");
    Tooltip("This game (or a hotkey) overrides this setting. Changes here last until the game "
            "stops; use \"Save for This Game\" to keep them.");
  }
  ImGui::SameLine(GetControlColumn());
}

float ControlWidth()
{
  return std::max(ImGui::GetContentRegionAvail().x, ImGui::GetFontSize() * 4.0f);
}

void ItemTooltip(const char* text)
{
  Tooltip(text);
}

void ValueRow(const char* label, const std::string& value, const char* tooltip)
{
  BeginRow(label, tooltip, Config::LayerType::Base);
  ImGui::AlignTextToFramePadding();
  ImGui::TextUnformatted(value.c_str());
}

bool ButtonRow(const char* label, const char* tooltip, const char* button)
{
  ImGui::PushID(label);
  BeginRow(label, tooltip, Config::LayerType::Base);
  const bool pressed = ImGui::Button(button);
  Tooltip(tooltip);
  ImGui::PopID();
  return pressed;
}

bool KeyboardField(const char* id, const std::string& text, u32* request, const char* hint,
                   float width)
{
  // Read-only: the text comes from the keyboard. ImGui shows the live string while it is.
  std::array<char, 256> buffer{};
  text.copy(buffer.data(), buffer.size() - 1);
  ImGui::SetNextItemWidth(width);
  ImGui::InputTextWithHint(id, hint, buffer.data(), buffer.size(), ImGuiInputTextFlags_ReadOnly);
  // Clicked, not activated: the field stays active after the keyboard closes, and a second click
  // must open the keyboard again.
  if (!ImGui::IsItemClicked(ImGuiMouseButton_Left))
    return false;
  *request = TextInput::Request(text);
  return true;
}

namespace
{
// [-] slider [+] for `value` on the current row. Returns true with `*result` set when a different
// value should be stored.
bool SliderFloatControl(float value, const FloatRange& range, Apply apply, float* result)
{
  float new_value = value;
  bool commit = false;

  // While an OnRelease slider is dragged, show the dragged value instead of the stored one.
  ImGuiStorage* storage = ImGui::GetStateStorage();
  bool* editing = storage->GetBoolRef(ImGui::GetID("##editing"), false);
  float* edit_value = storage->GetFloatRef(ImGui::GetID("##edit_value"), value);

  const float spacing = ImGui::GetStyle().ItemInnerSpacing.x;
  const float button_width = StepButtonWidth();

  if (ImGui::Button("-", {button_width, 0.0f}))
  {
    new_value = StepValue(value, range, -1);
    commit = true;
  }
  ImGui::SameLine(0.0f, spacing);

  float shown = *editing ? *edit_value : value;
  ImGui::SetNextItemWidth(ControlWidth() - button_width - spacing);
  ImGuiSliderFlags flags = ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_NoInput;
  if (range.logarithmic)
    flags |= ImGuiSliderFlags_Logarithmic;
  if (ImGui::SliderFloat("##slider", &shown, range.min, range.max, range.format, flags))
  {
    if (apply == Apply::Live)
    {
      new_value = shown;
      commit = true;
    }
    else
    {
      *editing = true;
      *edit_value = shown;
    }
  }
  if (apply == Apply::OnRelease && ImGui::IsItemDeactivated())
  {
    if (*editing)
    {
      new_value = *edit_value;
      commit = true;
    }
    *editing = false;
  }

  ImGui::SameLine(0.0f, spacing);
  if (ImGui::Button("+", {button_width, 0.0f}))
  {
    new_value = StepValue(value, range, 1);
    commit = true;
  }

  *result = new_value;
  return commit && new_value != value;
}
}  // namespace

bool SliderFloat(const char* label, const char* tooltip, const Config::Info<float>& info,
                 const FloatRange& range, Apply apply, TouchedKeys* touched)
{
  ImGui::PushID(label);
  BeginRow(label, tooltip, Config::GetActiveLayerForConfig(info));
  float new_value;
  const bool changed = SliderFloatControl(Config::Get(info), range, apply, &new_value);
  if (changed)
  {
    Config::SetBaseOrCurrent(info, new_value);
    MarkTouched(touched, info.GetLocation());
  }
  ImGui::PopID();
  return changed;
}

bool SliderFloat(const char* label, const char* tooltip, float* value, const FloatRange& range)
{
  ImGui::PushID(label);
  BeginRow(label, tooltip, Config::LayerType::Base);
  const bool changed = SliderFloatControl(*value, range, Apply::Live, value);
  ImGui::PopID();
  return changed;
}

namespace
{
template <typename T>
bool SliderIntRow(const char* label, const char* tooltip, const Config::Info<T>& info, int min,
                  int max, const char* format, TouchedKeys* touched, int step)
{
  ImGui::PushID(label);
  BeginRow(label, tooltip, Config::GetActiveLayerForConfig(info));

  const int value = static_cast<int>(Config::Get(info));
  int new_value = value;
  const float spacing = ImGui::GetStyle().ItemInnerSpacing.x;
  const float button_width = StepButtonWidth();

  if (ImGui::Button("-", {button_width, 0.0f}))
    new_value = std::clamp((value - 1) / step * step, min, max);
  ImGui::SameLine(0.0f, spacing);
  int shown = value;
  ImGui::SetNextItemWidth(ControlWidth() - button_width - spacing);
  if (ImGui::SliderInt("##slider", &shown, min, max, format,
                       ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_NoInput))
  {
    new_value = std::clamp((shown + step / 2) / step * step, min, max);
  }
  ImGui::SameLine(0.0f, spacing);
  if (ImGui::Button("+", {button_width, 0.0f}))
    new_value = std::clamp((value / step + 1) * step, min, max);

  const bool changed = new_value != value;
  if (changed)
  {
    Config::SetBaseOrCurrent(info, static_cast<T>(new_value));
    MarkTouched(touched, info.GetLocation());
  }
  ImGui::PopID();
  return changed;
}
}  // namespace

bool SliderInt(const char* label, const char* tooltip, const Config::Info<int>& info, int min,
               int max, const char* format, TouchedKeys* touched, int step)
{
  return SliderIntRow(label, tooltip, info, min, max, format, touched, step);
}

bool SliderInt(const char* label, const char* tooltip, const Config::Info<u32>& info, int min,
               int max, const char* format, TouchedKeys* touched, int step)
{
  return SliderIntRow(label, tooltip, info, min, max, format, touched, step);
}

bool CheckboxInverted(const char* label, const char* tooltip, const Config::Info<bool>& info,
                      TouchedKeys* touched)
{
  ImGui::PushID(label);
  BeginRow(label, tooltip, Config::GetActiveLayerForConfig(info));

  bool value = !Config::Get(info);
  const bool changed = ImGui::Checkbox("##checkbox", &value);
  if (changed)
  {
    Config::SetBaseOrCurrent(info, !value);
    MarkTouched(touched, info.GetLocation());
  }
  ImGui::PopID();
  return changed;
}

bool InternalResolutionCombo(TouchedKeys* touched)
{
  static constexpr std::array<std::pair<int, const char*>, 9> INTERNAL_RESOLUTIONS{{
      {0, "Auto (Window Size)"},
      {1, "1x Native (640x528)"},
      {2, "2x (1280x1056)"},
      {3, "3x (1920x1584)"},
      {4, "4x (2560x2112)"},
      {5, "5x (3200x2640)"},
      {6, "6x (3840x3168)"},
      {7, "7x (4480x3696)"},
      {8, "8x (5120x4224)"},
  }};
#ifdef ANDROID
  constexpr int max_scale = 6;
#else
  constexpr int max_scale = 8;
#endif

  // Auto follows the desktop window size, which means nothing in the headset: only offer it
  // while it is the current value.
  std::vector<std::pair<int, const char*>> resolutions;
  const int efb_scale = Config::Get(Config::GFX_EFB_SCALE);
  for (const auto& item : INTERNAL_RESOLUTIONS)
  {
    if ((item.first == 0 && efb_scale != 0) || (item.first > max_scale && item.first != efb_scale))
      continue;
    resolutions.push_back(item);
  }
  return Combo<int>("Internal Resolution",
                    "Resolution the game is rendered at. Higher is sharper and costs more GPU "
                    "time.",
                    Config::GFX_EFB_SCALE, resolutions, touched);
}

bool Checkbox(const char* label, const char* tooltip, const Config::Info<bool>& info,
              TouchedKeys* touched)
{
  ImGui::PushID(label);
  BeginRow(label, tooltip, Config::GetActiveLayerForConfig(info));

  bool value = Config::Get(info);
  const bool changed = ImGui::Checkbox("##checkbox", &value);
  if (changed)
  {
    Config::SetBaseOrCurrent(info, value);
    MarkTouched(touched, info.GetLocation());
  }
  ImGui::PopID();
  return changed;
}

bool IconButton(const char* id, Icon icon, const char* tooltip, bool armed)
{
  const float size = ImGui::GetFrameHeight();
  const bool pressed = ImGui::InvisibleButton(id, {size, size});
  Tooltip(tooltip);

  const bool active = ImGui::IsItemActive();
  const bool hovered = ImGui::IsItemHovered();
  ImU32 background;
  if (armed)
  {
    background = ImGui::GetColorU32(active  ? ARMED_ACTIVE_COLOR :
                                    hovered ? ARMED_HOVERED_COLOR :
                                              ARMED_COLOR);
  }
  else
  {
    background = ImGui::GetColorU32(active  ? ImGuiCol_ButtonActive :
                                    hovered ? ImGuiCol_ButtonHovered :
                                              ImGuiCol_Button);
  }

  const ImVec2 min = ImGui::GetItemRectMin();
  const ImVec2 max = ImGui::GetItemRectMax();
  ImDrawList* draw_list = ImGui::GetWindowDrawList();
  draw_list->AddRectFilled(min, max, background, ImGui::GetStyle().FrameRounding);

  // Icon coordinates are in units of 30% of the button, from its center.
  const ImU32 color = ImGui::GetColorU32(ImGuiCol_Text);
  const ImVec2 center{(min.x + max.x) * 0.5f, (min.y + max.y) * 0.5f};
  const float unit = size * 0.3f;
  const float thickness = std::max(2.0f, size * 0.07f);
  const auto at = [&](float x, float y) {
    return ImVec2{center.x + x * unit, center.y + y * unit};
  };
  switch (icon)
  {
  case Icon::Pencil:
  {
    // Diagonal, tip at the bottom left.
    const auto along = [&](float t, float side) {
      return at(0.7071f * (t + side), 0.7071f * (side - t));
    };
    constexpr float half_width = 0.28f;
    draw_list->AddQuadFilled(along(-0.35f, -half_width), along(1.15f, -half_width),
                             along(1.15f, half_width), along(-0.35f, half_width), color);
    draw_list->AddTriangleFilled(along(-1.15f, 0.0f), along(-0.55f, -half_width),
                                 along(-0.55f, half_width), color);
    break;
  }
  case Icon::Trash:
    draw_list->AddLine(at(-0.95f, -0.7f), at(0.95f, -0.7f), color, thickness);
    draw_list->AddRect(at(-0.3f, -1.0f), at(0.3f, -0.7f), color, 0.0f, 0, thickness);
    draw_list->AddQuad(at(-0.7f, -0.45f), at(0.7f, -0.45f), at(0.55f, 1.0f), at(-0.55f, 1.0f),
                       color, thickness);
    draw_list->AddLine(at(-0.22f, -0.15f), at(-0.18f, 0.7f), color, thickness);
    draw_list->AddLine(at(0.22f, -0.15f), at(0.18f, 0.7f), color, thickness);
    break;
  case Icon::Check:
  {
    const std::array<ImVec2, 3> points{at(-0.85f, 0.05f), at(-0.25f, 0.65f), at(0.9f, -0.65f)};
    draw_list->AddPolyline(points.data(), static_cast<int>(points.size()), color,
                           ImDrawFlags_None, thickness * 1.4f);
    break;
  }
  case Icon::Cross:
    draw_list->AddLine(at(-0.7f, -0.7f), at(0.7f, 0.7f), color, thickness * 1.4f);
    draw_list->AddLine(at(-0.7f, 0.7f), at(0.7f, -0.7f), color, thickness * 1.4f);
    break;
  }
  return pressed;
}

bool Checkbox(const char* label, const char* tooltip, bool* value)
{
  ImGui::PushID(label);
  BeginRow(label, tooltip, Config::LayerType::Base);
  const bool changed = ImGui::Checkbox("##checkbox", value);
  ImGui::PopID();
  return changed;
}
}  // namespace VR::MenuWidgets
