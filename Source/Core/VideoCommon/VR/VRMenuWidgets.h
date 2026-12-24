// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#ifdef ENABLE_VR

#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include <imgui.h>

#include "Common/CommonTypes.h"
#include "Common/Config/Config.h"

// Config-bound ImGui rows for the in-game VR menu: label column on the left, the control on
// the right, written for a laser pointer (large targets, [-]/[+] steps, no text entry).
// Values are written with Config::SetBaseOrCurrent, like the desktop settings panes.
namespace VR::MenuWidgets
{
// Keys the menu changed this session, for "Save VR settings for this game". In the game library,
// those the desktop is still to be told about.
class TouchedKeys
{
public:
  void Add(const Config::Location& location) { m_keys.insert(location); }
  const std::set<Config::Location>& Get() const { return m_keys; }
  bool Empty() const { return m_keys.empty(); }
  void Clear() { m_keys.clear(); }

private:
  std::set<Config::Location> m_keys;
};

enum class Apply
{
  // Write the value on every change while dragging.
  Live,
  // Write the value when the slider is released (settings that rebuild resources).
  OnRelease,
};

struct FloatRange
{
  float min = 0.0f;
  float max = 1.0f;
  // [-]/[+] step. With `step_ratio` set, the buttons divide/multiply by it instead (for
  // logarithmic ranges like units per meter).
  float step = 0.1f;
  float step_ratio = 0.0f;
  const char* format = "%.2f";
  bool logarithmic = false;
};

// Of the UI text, in pixels of the panel.
constexpr float FONT_SIZE = 28.0f;

// The look of the panels these rows are on (the in-game menu, the game library, the controller
// mapper).
void SetStyle(ImGuiStyle* style);

// Of the cards on such a panel.
constexpr float CARD_ROUNDING = 12.0f;
constexpr ImU32 CARD_COLOR = IM_COL32(30, 36, 47, 255);
constexpr ImU32 HOVER_COLOR = IM_COL32(110, 180, 255, 255);
constexpr ImU32 TITLE_COLOR = IM_COL32(238, 241, 245, 255);
constexpr ImU32 DIM_COLOR = IM_COL32(150, 158, 170, 255);
// Of what marks a change.
constexpr ImU32 CHANGED_COLOR = IM_COL32(250, 189, 64, 255);

// Text of any size on a draw list.
float MeasureText(float size, std::string_view text);
void AddText(ImDrawList* list, float size, const ImVec2& position, ImU32 color,
             std::string_view text);
// Cut to `max_width`, ending with dots then. Returns whether it was cut.
bool AddElidedText(ImDrawList* list, float size, const ImVec2& position, ImU32 color,
                   std::string_view text, float max_width);

void SectionHeader(const char* text);

// A page of a tab that has several: a sub-tab, between ImGui::BeginTabBar and EndTabBar. The
// sub-tabs' names stay in place above the page, which scrolls by itself in the rest of the tab.
// EndPage only when BeginPage returned true.
bool BeginPage(const char* name, ImGuiTabItemFlags flags = ImGuiTabItemFlags_None);
void EndPage();

// Each returns true when the stored config value changed.
bool SliderFloat(const char* label, const char* tooltip, const Config::Info<float>& info,
                 const FloatRange& range, Apply apply, TouchedKeys* touched);
// `min` and `max` are multiples of `step`.
bool SliderInt(const char* label, const char* tooltip, const Config::Info<int>& info, int min,
               int max, const char* format, TouchedKeys* touched, int step = 1);
bool SliderInt(const char* label, const char* tooltip, const Config::Info<u32>& info, int min,
               int max, const char* format, TouchedKeys* touched, int step = 1);
bool Checkbox(const char* label, const char* tooltip, const Config::Info<bool>& info,
              TouchedKeys* touched);
// Checked when the setting is off (options phrased as "Skip ...", "Disable ...").
bool CheckboxInverted(const char* label, const char* tooltip, const Config::Info<bool>& info,
                      TouchedKeys* touched);

enum class Icon
{
  Pencil,
  Trash,
  Check,
  Cross,
};
// A square button showing a drawn icon (the menu font has no icon glyphs). `armed` paints it red,
// for a button that waits for its confirming second press.
bool IconButton(const char* id, Icon icon, const char* tooltip, bool armed = false);

// Rows for a plain value instead of a config key (tool state, values of an action).
bool SliderFloat(const char* label, const char* tooltip, float* value, const FloatRange& range);
bool Checkbox(const char* label, const char* tooltip, bool* value);

// GFX_EFB_SCALE as a list of multipliers of the native resolution.
bool InternalResolutionCombo(TouchedKeys* touched);

// A row with a button. Returns true when it was pressed.
bool ButtonRow(const char* label, const char* tooltip, const char* button);

// Text-only row.
void ValueRow(const char* label, const std::string& value, const char* tooltip = nullptr);

// A text field typed on the system keyboard (VR::TextInput, only when it IsAvailable): it shows
// `text` (`hint` while empty) and is read-only in ImGui; a click opens the keyboard on `text` and
// returns true with `*request` set. The caller takes the edits of `*request`
// (TextInput::TakeEdit) into its text, so it follows each key press.
bool KeyboardField(const char* id, const std::string& text, u32* request, const char* hint,
                   float width);

// The rows' wrapped tooltip, for the last item drawn (shown while it is disabled too).
void ItemTooltip(const char* text);

// Starts a row: draws the label (plus a marker when a per-game or session layer overrides the
// key) and moves the cursor to the control column.
void BeginRow(const char* label, const char* tooltip, Config::LayerType active_layer);
// Width left for the control on the current row.
float ControlWidth();

// The combo box of a Combo row, `width` wide (0: the rest of the row). Returns true with `*result`
// set when another item was picked.
template <typename T>
bool ComboControl(T value, std::span<const std::pair<T, const char*>> items, T* result,
                  float width = 0.0f)
{
  const char* preview = "?";
  for (const auto& [item_value, item_name] : items)
  {
    if (item_value == value)
      preview = item_name;
  }

  bool changed = false;
  ImGui::SetNextItemWidth(width > 0.0f ? width : ControlWidth());
  if (ImGui::BeginCombo("##combo", preview, ImGuiComboFlags_HeightLargest))
  {
    for (const auto& [item_value, item_name] : items)
    {
      const bool selected = item_value == value;
      if (ImGui::Selectable(item_name, selected) && !selected)
      {
        *result = item_value;
        changed = true;
      }
      if (selected)
        ImGui::SetItemDefaultFocus();
    }
    ImGui::EndCombo();
  }
  return changed;
}

template <typename T>
bool Combo(const char* label, const char* tooltip, const Config::Info<T>& info,
           std::span<const std::pair<T, const char*>> items, TouchedKeys* touched)
{
  ImGui::PushID(label);
  BeginRow(label, tooltip, Config::GetActiveLayerForConfig(info));
  T new_value{};
  const bool changed = ComboControl<T>(Config::Get(info), items, &new_value);
  if (changed)
  {
    Config::SetBaseOrCurrent(info, new_value);
    if (touched)
      touched->Add(info.GetLocation());
  }
  ImGui::PopID();
  return changed;
}

template <typename T>
bool Combo(const char* label, const char* tooltip, T* value,
           std::span<const std::pair<T, const char*>> items)
{
  ImGui::PushID(label);
  BeginRow(label, tooltip, Config::LayerType::Base);
  const bool changed = ComboControl<T>(*value, items, value);
  ImGui::PopID();
  return changed;
}
}  // namespace VR::MenuWidgets

#endif  // ENABLE_VR
