// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoCommon/VR/VRMappingPanel.h"

#ifdef ENABLE_VR

#include <algorithm>
#include <cmath>
#include <span>
#include <tuple>
#include <utility>

#include <fmt/format.h>

#include "Common/VR/OpenXRInputState.h"
#include "InputCommon/ControllerInterface/ControllerInterface.h"
#include "InputCommon/ControllerInterface/CoreDevice.h"
#include "InputCommon/ControllerInterface/MappingCommon.h"
#include "VideoCommon/VR/OpenXRManager.h"
#include "VideoCommon/VR/VRInputVisuals.h"
#include "VideoCommon/VR/VRLaserPanel.h"
#include "VideoCommon/VR/VRMenuWidgets.h"

namespace VR
{
namespace
{
using namespace std::chrono_literals;

using MenuWidgets::AddElidedText;
using MenuWidgets::AddText;
using MenuWidgets::CARD_COLOR;
using MenuWidgets::CARD_ROUNDING;
using MenuWidgets::CHANGED_COLOR;
using MenuWidgets::DIM_COLOR;
using MenuWidgets::HOVER_COLOR;
using MenuWidgets::MeasureText;
using MenuWidgets::TITLE_COLOR;

constexpr float INPUT_NEUTRAL_THRESHOLD = 0.20f;
// A capture gives up on an input that is never released.
constexpr auto RELEASE_TIMEOUT = 10s;
// And after this long without an input.
constexpr auto DETECTION_TIMEOUT = 5s;

// The look, in pixels.
constexpr float GAP = 16.0f;
constexpr float CARD_PADDING = 18.0f;
constexpr float TITLE_FONT_SIZE = 24.0f;
constexpr float NAME_FONT_SIZE = 20.0f;
constexpr float CARD_TITLE_HEIGHT = 38.0f;
constexpr float ROW_GAP = 8.0f;
constexpr ImVec2 ROW_PADDING{12.0f, 7.0f};
constexpr float ROW_HEIGHT = TITLE_FONT_SIZE + 2.0f * ROW_PADDING.y;
constexpr float STICK_RADIUS = 66.0f;
// Of a controller that has both, side by side.
constexpr float STICK_AND_TRACKPAD_RADIUS = 46.0f;
constexpr float SMALL_FONT_SIZE = 16.0f;
constexpr float TOP_CARD_HEIGHT =
    2.0f * CARD_PADDING + CARD_TITLE_HEIGHT + 2.0f * STICK_RADIUS + 8.0f + NAME_FONT_SIZE;
// For the profiles' names.
constexpr float MIN_PROFILE_CARD_WIDTH = 520.0f;
// Below this, two columns of bindings instead of three.
constexpr float MIN_WIDTH_OF_THREE_COLUMNS = 1500.0f;

constexpr ImU32 GROUP_COLOR = IM_COL32(115, 209, 255, 255);

// A finger may rest on a trackpad: only a press on it counts.
bool InputsAreNeutral(const Common::VR::OpenXRInputSnapshot& snapshot)
{
  return std::ranges::none_of(snapshot.controllers, [](const auto& controller) {
    return controller.AnyButtonPressed() || controller.trigger_value > INPUT_NEUTRAL_THRESHOLD ||
           controller.squeeze_value > INPUT_NEUTRAL_THRESHOLD ||
           controller.trackpad_force > INPUT_NEUTRAL_THRESHOLD ||
           std::abs(controller.thumbstick_x) > INPUT_NEUTRAL_THRESHOLD ||
           std::abs(controller.thumbstick_y) > INPUT_NEUTRAL_THRESHOLD;
  });
}

void DrawCard(ImDrawList* list, const ImVec2& min, const ImVec2& size, std::string_view title,
              ImU32 title_color)
{
  list->AddRectFilled(min, {min.x + size.x, min.y + size.y}, CARD_COLOR, CARD_ROUNDING);
  AddElidedText(list, TITLE_FONT_SIZE, {min.x + CARD_PADDING, min.y + CARD_PADDING - 4.0f},
                title_color, title, size.x - 2.0f * CARD_PADDING);
}

void AddCenteredText(ImDrawList* list, float size, const ImVec2& top, ImU32 color,
                     std::string_view text)
{
  AddText(list, size, {top.x - MeasureText(size, text) * 0.5f, top.y}, color, text);
}

// The thumbstick, and the trackpad if there is one. Returns their width.
float DrawThumbInputs(ImDrawList* list, const ImVec2& min,
                      const Common::VR::OpenXRControllerState& controller, ImU32 color)
{
  const ImVec2 stick_position{controller.thumbstick_x, controller.thumbstick_y};
  if (!controller.has_trackpad)
  {
    const ImVec2 stick{min.x + STICK_RADIUS, min.y + STICK_RADIUS};
    InputVisuals::DrawControllerStick(list, stick, STICK_RADIUS, stick_position,
                                      controller.thumbstick_button, color);
    AddCenteredText(list, NAME_FONT_SIZE, {stick.x, stick.y + STICK_RADIUS + 8.0f}, DIM_COLOR,
                    fmt::format("{:.2f}  {:.2f}", stick_position.x, stick_position.y));
    return 2.0f * STICK_RADIUS;
  }

  constexpr float RADIUS = STICK_AND_TRACKPAD_RADIUS;
  constexpr float STEP = 2.0f * RADIUS + 12.0f;
  const ImVec2 stick{min.x + RADIUS, min.y + RADIUS};
  const ImVec2 trackpad{stick.x + STEP, stick.y};
  const ImVec2 trackpad_position{controller.trackpad_x, controller.trackpad_y};
  InputVisuals::DrawControllerStick(list, stick, RADIUS, stick_position,
                                    controller.thumbstick_button, color);
  InputVisuals::DrawTrackpad(list, trackpad, RADIUS, trackpad_position, controller.trackpad_force,
                             color);
  for (const auto& [name, center, position] :
       {std::tuple{"Stick", stick, stick_position}, {"Trackpad", trackpad, trackpad_position}})
  {
    const float top = center.y + RADIUS + 8.0f;
    AddCenteredText(list, NAME_FONT_SIZE, {center.x, top}, TITLE_COLOR, name);
    AddCenteredText(list, SMALL_FONT_SIZE, {center.x, top + NAME_FONT_SIZE + 4.0f}, DIM_COLOR,
                    fmt::format("{:.2f} {:.2f}", position.x, position.y));
  }
  return STEP + 2.0f * RADIUS;
}

float GetGroupHeight(const StagedController::Group& group)
{
  return 2.0f * CARD_PADDING + CARD_TITLE_HEIGHT - ROW_GAP +
         static_cast<float>(group.control_count) * (ROW_HEIGHT + ROW_GAP);
}
}  // namespace

MappingPanel::MappingPanel(std::unique_ptr<StagedController> controller)
    : m_controller(std::move(controller))
{
  FindProfiles();
}

MappingPanel::~MappingPanel() = default;

void MappingPanel::FindProfiles()
{
  m_profiles = FindControllerProfiles(m_controller->GetInputConfig());
}

std::optional<std::string> MappingPanel::TakeStatus()
{
  return std::exchange(m_status, std::nullopt);
}

bool MappingPanel::Draw(OpenXRManager& manager, const Common::VR::OpenXRInputSnapshot& input,
                        float height)
{
  const float bottom = ImGui::GetCursorPosY() + height;
  m_changed = false;
  {
    const Common::VR::OpenXRInputPreview preview(input);
    UpdateCapture(manager, input);
    m_controller->Update();
  }
  DrawTopCards(input);
  DrawTabs(manager, bottom);
  return m_changed;
}

void MappingPanel::BeginCapture(OpenXRManager& manager, size_t index)
{
  m_capture_control = index;
  m_neutral_gate.Reset();
  SetCapturePhase(CapturePhase::WaitingForNeutral);
  m_status = fmt::format("{}: release every button, trigger and stick",
                         m_controller->GetControls()[index].name);
  // The lasers do not click meanwhile, nor until what was pressed is released.
  manager.SetMenuBindingCapture(true);
}

void MappingPanel::EndCapture(OpenXRManager& manager, std::string status)
{
  m_detector.reset();
  m_status = std::move(status);
  SetCapturePhase(CapturePhase::Idle);
  manager.SetMenuBindingCapture(false);
}

void MappingPanel::CancelCapture(OpenXRManager& manager)
{
  if (IsCapturing())
    EndCapture(manager, {});
}

void MappingPanel::SetCapturePhase(CapturePhase phase)
{
  m_capture_phase = phase;
  m_capture_phase_start = Clock::now();
}

void MappingPanel::UpdateCapture(OpenXRManager& manager,
                                 const Common::VR::OpenXRInputSnapshot& input)
{
  if (!IsCapturing())
    return;
  const std::string& name = m_controller->GetControls()[m_capture_control].name;
  const Clock::time_point now = Clock::now();
  if (m_capture_phase == CapturePhase::WaitingForNeutral)
  {
    if (!m_neutral_gate.Update(InputsAreNeutral(input), now))
    {
      if (now - m_capture_phase_start > RELEASE_TIMEOUT)
        EndCapture(manager, fmt::format("{} is unchanged: an input was never released", name));
      return;
    }
    m_detector = std::make_unique<ciface::Core::InputDetector>();
    const std::array<std::string, 1> devices{OPENXR_DEVICE};
    m_detector->Start(g_controller_interface, devices);
    if (m_detector->IsComplete())
    {
      EndCapture(manager, "The OpenXR controller device is unavailable");
      return;
    }
    SetCapturePhase(CapturePhase::Detecting);
    m_status = fmt::format("{}: press the input to use, or wait to keep the binding", name);
    return;
  }

  m_detector->Update(DETECTION_TIMEOUT, 350ms, 8s);
  if (!m_detector->IsComplete())
    return;
  auto detections = m_detector->TakeResults();
  ciface::MappingCommon::RemoveSpuriousTriggerCombinations(&detections);
  ciface::MappingCommon::RemoveSpuriousTrackpadPositions(&detections);
  if (detections.empty())
  {
    EndCapture(manager, fmt::format("{} is unchanged: no input was pressed", name));
    return;
  }
  // The mapping can be for another device: the binding then names the VR controllers.
  ciface::Core::DeviceQualifier default_device;
  default_device.FromString(m_controller->GetDefaultDevice());
  const std::string expression = ciface::MappingCommon::BuildExpression(
      detections, default_device, ciface::MappingCommon::Quote::On);
  m_controller->SetExpression(m_capture_control, expression);
  m_changed = true;
  EndCapture(manager, fmt::format("{} is now {}", name, GetBindingText(expression)));
}

// Of the time to press an input, from 1 to 0.
float MappingPanel::GetCaptureTimeLeft() const
{
  if (m_capture_phase == CapturePhase::WaitingForNeutral)
    return 1.0f;
  const std::chrono::duration<float> elapsed = Clock::now() - m_capture_phase_start;
  return std::clamp(1.0f - elapsed / std::chrono::duration<float>(DETECTION_TIMEOUT), 0.0f, 1.0f);
}

void MappingPanel::DrawTopCards(const Common::VR::OpenXRInputSnapshot& input)
{
  const ImVec2 origin = ImGui::GetCursorScreenPos();
  const float room = ImGui::GetContentRegionAvail().x - 2.0f * GAP;
  const ImVec2 profiles{std::max(room / 3.0f, MIN_PROFILE_CARD_WIDTH), TOP_CARD_HEIGHT};
  const ImVec2 card{(room - profiles.x) * 0.5f, TOP_CARD_HEIGHT};
  const float step = card.x + GAP;
  ImDrawList* const list = ImGui::GetWindowDrawList();
  DrawVRController(list, origin, card, input, 0);
  DrawVRController(list, {origin.x + step, origin.y}, card, input, 1);
  DrawProfiles(list, {origin.x + 2.0f * step, origin.y}, profiles);
  ImGui::SetCursorScreenPos(origin);
  ImGui::Dummy({0.0f, TOP_CARD_HEIGHT});
}

void MappingPanel::DrawVRController(ImDrawList* list, const ImVec2& min, const ImVec2& size,
                                    const Common::VR::OpenXRInputSnapshot& input, size_t hand)
{
  const Common::VR::OpenXRControllerState& controller = input.controllers[hand];
  const bool is_left = hand == 0;
  const ImU32 color = LaserPanel::POINTER_COLORS[hand];
  DrawCard(list, min, size, is_left ? "Left Controller" : "Right Controller",
           controller.connected ? color : DIM_COLOR);
  if (!controller.connected)
  {
    constexpr std::string_view NOT_CONNECTED = "Not connected";
    AddText(list, NAME_FONT_SIZE,
            {min.x + size.x - CARD_PADDING - MeasureText(NAME_FONT_SIZE, NOT_CONNECTED),
             min.y + CARD_PADDING},
            DIM_COLOR, NOT_CONNECTED);
  }

  const float top = min.y + CARD_PADDING + CARD_TITLE_HEIGHT;
  const float thumb_width = DrawThumbInputs(list, {min.x + CARD_PADDING, top}, controller, color);

  const float left = min.x + CARD_PADDING + thumb_width + (controller.has_trackpad ? 16.0f : 28.0f);
  const float right = min.x + size.x - CARD_PADDING;
  float y = top;
  const auto draw_bar = [&](const char* name, float value) {
    constexpr float BAR_HEIGHT = 28.0f;
    const float bar_left = left + (controller.has_trackpad ? 84.0f : 96.0f);
    AddText(list, NAME_FONT_SIZE, {left, y + 4.0f}, TITLE_COLOR, name);
    InputVisuals::DrawBar(list, {bar_left, y}, {right, y + BAR_HEIGHT}, value, color);
    y += BAR_HEIGHT + 12.0f;
  };
  draw_bar("Trigger", controller.trigger_value);
  draw_bar("Grip", controller.squeeze_value);
  if (controller.has_trackpad)
    draw_bar("Pad", controller.trackpad_force);

  struct Button
  {
    const char* name;
    bool pressed;
    // The buttons not every controller has show from their first press on.
    bool is_common;
  };
  const std::array<Button, BUTTON_COUNT> buttons{{
      {is_left ? "X" : "A", controller.primary_button, true},
      {is_left ? "Y" : "B", controller.secondary_button, true},
      // The Valve Index controller, the one with a trackpad, keeps its own for SteamVR.
      {"Menu", controller.menu_button, !controller.has_trackpad},
      {"Stick", controller.thumbstick_button, true},
      {"3", controller.button_3, false},
      {"4", controller.button_4, false},
      {"Shoulder", controller.shoulder_button, false},
  }};
  constexpr float BUTTON_HEIGHT = 32.0f;
  float x = left;
  y += 4.0f;
  for (size_t i = 0; i < buttons.size(); ++i)
  {
    const auto& [name, pressed, is_common] = buttons[i];
    m_buttons_seen[hand][i] |= pressed;
    if (!is_common && !m_buttons_seen[hand][i])
      continue;
    const float button_width = InputVisuals::GetButtonWidth(name);
    if (x + button_width > right && x > left)
    {
      x = left;
      y += BUTTON_HEIGHT + 8.0f;
    }
    InputVisuals::DrawButton(list, {x, y}, {x + button_width, y + BUTTON_HEIGHT}, name, pressed,
                             color);
    x += button_width + 8.0f;
  }
}

// Loading fills in the panel. Saving takes what the panel shows.
void MappingPanel::DrawProfiles(ImDrawList* list, const ImVec2& min, const ImVec2& size)
{
  DrawCard(list, min, size, "Profile", GROUP_COLOR);
  const float width = size.x - 2.0f * CARD_PADDING;
  const float button_width = ImGui::GetFontSize() * 6.0f;
  ImVec2 row{min.x + CARD_PADDING, min.y + CARD_PADDING + CARD_TITLE_HEIGHT + 4.0f};

  ImGui::PushID("profile");
  ImGui::BeginDisabled(IsCapturing());
  ImGui::SetCursorScreenPos(row);
  const std::optional<ControllerProfile> loaded =
      m_profile_rows.DrawLoad(m_profiles, width, button_width);

  row.y += ImGui::GetFrameHeight() + 20.0f;
  ImGui::SetCursorScreenPos(row);
  std::string status;
  const std::optional<ControllerProfile> saved = m_profile_rows.DrawSave(
      m_profiles, m_controller->GetInputConfig(), width, button_width, &status);
  ImGui::EndDisabled();
  ImGui::PopID();
  AddText(list, NAME_FONT_SIZE, {row.x, min.y + size.y - CARD_PADDING - NAME_FONT_SIZE}, DIM_COLOR,
          m_profile_rows.GetSaveHint(m_profiles));

  if (!status.empty())
    m_status = std::move(status);
  if (loaded)
    LoadProfile(*loaded);
  else if (saved)
    SaveProfile(*saved);
}

void MappingPanel::LoadProfile(const ControllerProfile& profile)
{
  if (!m_controller->LoadProfile(profile.path))
  {
    m_status = fmt::format("Could not read profile \"{}\"", profile.name);
    return;
  }
  m_changed = true;
  m_status = fmt::format("Loaded profile \"{}\"", profile.name);
  if (const std::string device = m_controller->GetDefaultDevice(); device != OPENXR_DEVICE)
    *m_status += fmt::format(", made for {}", device);
}

void MappingPanel::SaveProfile(const ControllerProfile& profile)
{
  if (!m_controller->SaveProfile(profile.path))
  {
    m_status = fmt::format("Could not save profile \"{}\"", profile.name);
    return;
  }
  m_status = fmt::format("Saved profile \"{}\"", profile.name);
  FindProfiles();
}

void MappingPanel::DrawTabs(OpenXRManager& manager, float bottom)
{
  const auto get_height = [&] { return bottom - ImGui::GetCursorPosY(); };
  const std::vector<StagedController::Tab>& tabs = m_controller->GetTabs();
  if (tabs.size() == 1)
  {
    DrawGroups(manager, tabs.front(), get_height());
    return;
  }
  ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {26.0f, 13.0f});
  const bool open = ImGui::BeginTabBar("##tabs");
  ImGui::PopStyleVar();
  if (!open)
    return;
  for (const StagedController::Tab& tab : tabs)
  {
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {26.0f, 13.0f});
    const bool shown = ImGui::BeginTabItem(tab.name);
    ImGui::PopStyleVar();
    if (!shown)
      continue;
    DrawGroups(manager, tab, get_height());
    ImGui::EndTabItem();
  }
  ImGui::EndTabBar();
}

void MappingPanel::DrawGroups(OpenXRManager& manager, const StagedController::Tab& tab,
                              float height)
{
  const bool is_pointed_at = ImGui::IsWindowHovered();
  ImGui::BeginChild(tab.name[0] ? tab.name : "##bindings", {0.0f, height});
  // Scrolls too while the laser is on the cards above.
  if (const float wheel = ImGui::GetIO().MouseWheel; wheel != 0.0f && is_pointed_at)
    ImGui::SetScrollY(ImGui::GetScrollY() - wheel * 5.0f * ImGui::GetFontSize());

  // Hotkeys have long names.
  const size_t column_count =
      m_controller->GetTarget().type == OpenXRUtilitySessionTargetType::Hotkeys ||
              ImGui::GetContentRegionAvail().x < MIN_WIDTH_OF_THREE_COLUMNS ?
          2 :
          3;
  std::vector<float> heights;
  for (const StagedController::Group& group : tab.groups)
    heights.push_back(GetGroupHeight(group) + GAP);
  const std::vector<size_t> columns = AssignColumns(heights, column_count);

  const ImVec2 origin = ImGui::GetCursorScreenPos();
  const float width =
      (ImGui::GetContentRegionAvail().x - GAP * static_cast<float>(column_count - 1)) /
      static_cast<float>(column_count);
  std::vector<float> column_ends(column_count);
  for (size_t i = 0; i < tab.groups.size(); ++i)
  {
    float& y = column_ends[columns[i]];
    const float x = static_cast<float>(columns[i]) * (width + GAP);
    DrawGroup(manager, tab.groups[i], {origin.x + x, origin.y + y}, width);
    y += heights[i];
  }
  // The scrolled content's end.
  ImGui::SetCursorScreenPos(origin);
  ImGui::Dummy({0.0f, *std::ranges::max_element(column_ends) - GAP});
  m_scrolls = ImGui::GetScrollMaxY() > 0.0f;
  ImGui::EndChild();
}

void MappingPanel::DrawGroup(OpenXRManager& manager, const StagedController::Group& group,
                             const ImVec2& min, float width)
{
  const ImVec2 size{width, GetGroupHeight(group)};
  if (!ImGui::IsRectVisible(min, {min.x + size.x, min.y + size.y}))
    return;
  DrawCard(ImGui::GetWindowDrawList(), min, size, group.name, GROUP_COLOR);

  const std::span controls =
      std::span(m_controller->GetControls()).subspan(group.first_control, group.control_count);
  const float row_width = width - 2.0f * CARD_PADDING;
  float name_width = 0.0f;
  for (const StagedController::Control& control : controls)
    name_width = std::max(name_width, MeasureText(TITLE_FONT_SIZE, control.name));
  name_width = std::min(name_width, row_width * 0.5f);

  ImGui::PushFont(nullptr, TITLE_FONT_SIZE);
  ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ROW_PADDING);
  ImVec2 row{min.x + CARD_PADDING, min.y + CARD_PADDING + CARD_TITLE_HEIGHT};
  for (size_t i = 0; i < group.control_count; ++i)
  {
    ImGui::PushID(static_cast<int>(group.first_control + i));
    DrawBinding(manager, group.first_control + i, row, row_width, name_width);
    ImGui::PopID();
    row.y += ROW_HEIGHT + ROW_GAP;
  }
  ImGui::PopStyleVar();
  ImGui::PopFont();
}

// A control's name, its binding, which fills up with what it reads, and the button to clear it.
void MappingPanel::DrawBinding(OpenXRManager& manager, size_t index, const ImVec2& row,
                               float row_width, float name_width)
{
  const StagedController::Control& control = m_controller->GetControls()[index];
  const bool capturing = IsCapturing();
  const bool capturing_this = capturing && m_capture_control == index;
  const bool is_bound = !control.expression.empty();
  const float alpha = capturing && !capturing_this ? 0.45f : 1.0f;
  ImGui::PushStyleVar(ImGuiStyleVar_Alpha, alpha);
  ImDrawList* const list = ImGui::GetWindowDrawList();
  AddElidedText(list, TITLE_FONT_SIZE, {row.x, row.y + ROW_PADDING.y},
                ImGui::GetColorU32(TITLE_COLOR), control.name, name_width);

  const ImVec2 min{row.x + name_width + 14.0f, row.y};
  const ImVec2 max{row.x + row_width - ROW_HEIGHT - ROW_GAP, row.y + ROW_HEIGHT};
  ImGui::SetCursorScreenPos(min);
  if (ImGui::InvisibleButton("##bind", {max.x - min.x, ROW_HEIGHT}) && !capturing)
    BeginCapture(manager, index);
  const bool hovered = ImGui::IsItemHovered() && !capturing;

  const float rounding = ImGui::GetStyle().FrameRounding;
  list->AddRectFilled(min, max, ImGui::GetColorU32(ImGuiCol_Button), rounding);
  const auto fill = [&](float fraction, ImU32 color) {
    list->PushClipRect(min, {min.x + (max.x - min.x) * fraction, max.y}, true);
    list->AddRectFilled(min, max, color, rounding);
    list->PopClipRect();
  };
  if (capturing_this)
    fill(GetCaptureTimeLeft(), ImGui::GetColorU32(ImGuiCol_ButtonActive));
  else
    fill(std::clamp(control.value, 0.0f, 1.0f), ImGui::GetColorU32(IM_COL32(60, 160, 90, 255)));
  if (control.IsChanged())
    fill(7.0f / (max.x - min.x), ImGui::GetColorU32(CHANGED_COLOR));

  std::string text;
  if (capturing_this)
  {
    text = m_capture_phase == CapturePhase::WaitingForNeutral ? "Release everything..." :
                                                                "Press an input...";
  }
  else
  {
    text = is_bound ? GetBindingText(control.expression) : "Not bound";
  }
  const bool cut =
      AddElidedText(list, TITLE_FONT_SIZE, {min.x + ROW_PADDING.x + 4.0f, min.y + ROW_PADDING.y},
                    ImGui::GetColorU32(is_bound || capturing_this ? TITLE_COLOR : DIM_COLOR), text,
                    max.x - min.x - 2.0f * ROW_PADDING.x);
  if (hovered)
  {
    list->AddRect(min, max, HOVER_COLOR, rounding, 0, 3.0f);
    if (cut)
      MenuWidgets::ItemTooltip(text.c_str());
  }

  if (is_bound)
  {
    ImGui::SetCursorScreenPos({max.x + ROW_GAP, row.y});
    if (MenuWidgets::IconButton("##clear", MenuWidgets::Icon::Cross, "Clear") && !capturing)
      Clear(index);
  }
  ImGui::PopStyleVar();
}

void MappingPanel::Clear(size_t index)
{
  m_controller->SetExpression(index, {});
  m_changed = true;
  m_status = fmt::format("{} is cleared", m_controller->GetControls()[index].name);
}
}  // namespace VR

#endif  // ENABLE_VR
