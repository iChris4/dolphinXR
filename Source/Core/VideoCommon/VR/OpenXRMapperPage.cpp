// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoCommon/VR/OpenXRMapperPage.h"

#ifdef ENABLE_VR

#include <algorithm>
#include <array>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include "Common/MsgHandler.h"
#include "Common/VR/OpenXRInputState.h"
#include "Core/HW/GCPad.h"
#include "Core/HW/Wiimote.h"
#include "Core/HotkeyManager.h"
#include "InputCommon/ControlReference/ControlReference.h"
#include "InputCommon/ControllerEmu/ControlGroup/Attachments.h"
#include "InputCommon/ControllerEmu/ControllerEmu.h"
#include "InputCommon/ControllerInterface/ControllerInterface.h"
#include "InputCommon/ControllerInterface/MappingCommon.h"
#include "InputCommon/InputConfig.h"
#include "VideoCommon/VR/OpenXRBindingWizardModel.h"
#include "VideoCommon/VR/OpenXRManager.h"
#include "VideoCommon/VR/VRLaser.h"
#include "VideoCommon/VR/VRPanelMath.h"

namespace VR
{
namespace
{
using namespace std::chrono_literals;

constexpr char OPENXR_DEVICE[] = "OpenXR/0/OpenXR Controller";
constexpr uint32_t UI_WIDTH = 1600;
constexpr uint32_t UI_HEIGHT = 1100;
constexpr float UI_HEIGHT_METERS = 1.2f;
constexpr float UI_DISTANCE_METERS = 1.35f;
constexpr float UI_VERTICAL_OFFSET_METERS = 0.12f;
constexpr float INPUT_NEUTRAL_THRESHOLD = 0.20f;

bool InputsAreNeutral(const Common::VR::OpenXRInputSnapshot& snapshot)
{
  for (const auto& controller : snapshot.controllers)
  {
    if (controller.AnyButtonPressed() || controller.trigger_value > INPUT_NEUTRAL_THRESHOLD ||
        controller.squeeze_value > INPUT_NEUTRAL_THRESHOLD ||
        std::abs(controller.thumbstick_x) > INPUT_NEUTRAL_THRESHOLD ||
        std::abs(controller.thumbstick_y) > INPUT_NEUTRAL_THRESHOLD)
    {
      return false;
    }
  }
  return true;
}

struct MappableControl
{
  std::string group_name;
  std::string control_name;
  ControlReference* reference = nullptr;
};

struct MappableGroup
{
  std::string name;
  size_t first_control = 0;
  size_t control_count = 0;
};

void AddMappableControls(ControllerEmu::ControlGroupContainer& container,
                         std::vector<MappableControl>* controls, std::string_view prefix = {},
                         const ControllerEmu::ControlGroup* excluded_group = nullptr,
                         const ControllerEmu::ControlGroup* renamed_group = nullptr,
                         const char* renamed_group_name = nullptr)
{
  for (const auto& group : container.groups)
  {
    if (group.get() == excluded_group)
      continue;
    if (!IsOpenXRMapperMappableGroup(group->type))
      continue;

    std::string group_name = Common::GetStringT(group->ui_name.c_str());
    if (group.get() == renamed_group && renamed_group_name)
      group_name = renamed_group_name;
    if (!prefix.empty())
      group_name = fmt::format("{} - {}", prefix, group_name);
    for (const auto& control : group->controls)
    {
      if (!control->control_ref->IsInput())
        continue;
      controls->push_back(
          {group_name, Common::GetStringT(control->ui_name.c_str()), control->control_ref.get()});
    }
  }
}

class BindingWizard
{
public:
  using Result = OpenXRBindingWizardModel::Result;

  explicit BindingWizard(OpenXRUtilitySessionTarget target) : m_target(target)
  {
    InputConfig* config = nullptr;
    switch (target.type)
    {
    case OpenXRUtilitySessionTargetType::WiiRemote:
      config = Wiimote::GetConfig();
      break;
    case OpenXRUtilitySessionTargetType::GameCubeController:
      config = Pad::GetConfig();
      break;
    case OpenXRUtilitySessionTargetType::Hotkeys:
      config = HotkeyManagerEmu::GetConfig();
      break;
    }
    m_controller = config && target.port >= 0 && target.port < config->GetControllerCount() ?
                       config->GetController(target.port) :
                       nullptr;
    if (!m_controller)
      return;

    const ControllerEmu::ControlGroup* android_hotkey_group =
        target.type == OpenXRUtilitySessionTargetType::Hotkeys ?
            HotkeyManagerEmu::GetHotkeyGroup(HKGP_ANDROID) :
            nullptr;
#if defined(ANDROID)
    AddMappableControls(*m_controller, &m_controls, {}, nullptr, android_hotkey_group,
                        "Android / Quest");
#else
    AddMappableControls(*m_controller, &m_controls, {}, android_hotkey_group);
#endif
    if (target.type == OpenXRUtilitySessionTargetType::WiiRemote)
    {
      for (const auto& group : m_controller->groups)
      {
        if (group->type != ControllerEmu::GroupType::Attachments)
          continue;
        auto* attachments = static_cast<ControllerEmu::Attachments*>(group.get());
        const auto selected = attachments->GetSelectedAttachment();
        const auto& list = attachments->GetAttachmentList();
        if (selected < list.size())
        {
          AddMappableControls(*list[selected], &m_controls,
                              Common::GetStringT(list[selected]->GetDisplayName().c_str()));
        }
        break;
      }
    }

    BuildGroupColumns();

    std::vector<std::string> expressions;
    expressions.reserve(m_controls.size());
    for (const auto& control : m_controls)
      expressions.emplace_back(control.reference->GetExpression());
    m_model = std::make_unique<OpenXRBindingWizardModel>(std::move(expressions));
  }

  bool IsValid() const { return m_controller != nullptr && m_model && m_model->IsValid(); }
  Result GetResult() const { return m_model->GetResult(); }

  Result DrawAndUpdate()
  {
    g_controller_interface.UpdateInput();
    UpdateDetection();

    ImGui::SetNextWindowPos({0.0f, 0.0f});
    ImGui::SetNextWindowSize({static_cast<float>(UI_WIDTH), static_cast<float>(UI_HEIGHT)});
    constexpr ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                                       ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings;
    ImGui::Begin("OpenXR Controller Mapper", nullptr, flags);

    ImGui::SetCursorPos({45.0f, 28.0f});
    if (m_target.type == OpenXRUtilitySessionTargetType::WiiRemote)
      ImGui::Text("OpenXR Wii Remote %d", m_target.port + 1);
    else if (m_target.type == OpenXRUtilitySessionTargetType::GameCubeController)
      ImGui::Text("OpenXR GameCube Standard Controller %d", m_target.port + 1);
    else
      ImGui::Text("OpenXR Hotkey Settings");
    ImGui::SetCursorPos({45.0f, 68.0f});
    ImGui::TextDisabled("Select any control to listen for a new OpenXR input");

    if (m_controls.empty())
    {
      ImGui::SetCursorPos({55.0f, 170.0f});
      ImGui::Text("No bindable controls were found.");
    }
    else
    {
      const size_t index = m_model->GetIndex();
      const auto& control = m_controls[index];
      ImGui::SetCursorPos({45.0f, 108.0f});
      if (m_detection_phase == DetectionPhase::WaitingForNeutral)
      {
        ImGui::TextColored({1.0f, 0.78f, 0.2f, 1.0f}, "(%s): release all inputs...",
                           control.control_name.c_str());
      }
      else if (m_detection_phase == DetectionPhase::Detecting)
      {
        ImGui::TextColored({0.35f, 0.85f, 1.0f, 1.0f}, "(%s): press the input to bind now...",
                           control.control_name.c_str());
      }
      else if (!m_status.empty())
        ImGui::Text("%s", m_status.c_str());
      else
        ImGui::TextDisabled("Current bindings are staged until Apply and Finish");

      const auto snapshot = Common::VR::OpenXRInputState::GetSnapshot();
      ImGui::SetCursorPos({45.0f, 145.0f});
      ImGui::SetWindowFontScale(0.75f);
      for (size_t hand = 0; hand < snapshot.controllers.size(); ++hand)
      {
        const auto& state = snapshot.controllers[hand];
        ImGui::SetCursorPosX(45.0f);
        ImGui::TextDisabled("%s: trigger %.2f  grip %.2f  stick %.2f, %.2f  %s",
                            hand == 0 ? "Left" : "Right", state.trigger_value, state.squeeze_value,
                            state.thumbstick_x, state.thumbstick_y,
                            state.connected ? "active" : "waiting");
      }
      ImGui::SetWindowFontScale(1.0f);

      ImGui::SetCursorPos({35.0f, 220.0f});
      ImGui::BeginChild("BindingDashboard", {1530.0f, 725.0f}, true);
      constexpr ImGuiTableFlags table_flags =
          ImGuiTableFlags_SizingStretchSame | ImGuiTableFlags_BordersInnerV;
      if (ImGui::BeginTable("BindingColumns", static_cast<int>(m_group_columns.size()),
                            table_flags))
      {
        for (size_t column = 0; column < m_group_columns.size(); ++column)
        {
          ImGui::TableNextColumn();
          DrawBindingColumn(column);
        }
        ImGui::EndTable();
      }
      ImGui::EndChild();
    }

    const bool detecting = m_detection_phase != DetectionPhase::Idle || m_suppress_ui_clicks;
    ImGui::SetCursorPos({45.0f, 985.0f});
    ImGui::BeginDisabled(detecting);
    if (ImGui::Button("Cancel", {220.0f, 70.0f}))
      m_model->Cancel();
    ImGui::SameLine(0.0f, 25.0f);
    if (ImGui::Button("Clear Selected", {260.0f, 70.0f}))
    {
      const std::string name = m_controls[m_model->GetIndex()].control_name;
      m_model->Clear();
      m_status = fmt::format("({}) cleared (pending Apply)", name);
    }
    ImGui::SameLine(0.0f, 765.0f);
    if (ImGui::Button("Apply", {250.0f, 70.0f}))
      m_model->Finish();
    ImGui::EndDisabled();

    ImGui::End();
    m_suppress_ui_clicks = false;
    return m_model->GetResult();
  }

  OpenXRPendingBindings BuildPendingBindings() const
  {
    OpenXRPendingBindings pending;
    pending.target = m_target;
    pending.default_device = OPENXR_DEVICE;
    pending.bindings.reserve(m_controls.size());
    const auto& expressions = m_model->GetExpressions();
    for (size_t i = 0; i < m_controls.size(); ++i)
      pending.bindings.push_back({m_controls[i].reference, expressions[i]});
    return pending;
  }

private:
  enum class DetectionPhase
  {
    Idle,
    WaitingForNeutral,
    Detecting,
  };

  void BuildGroupColumns()
  {
    std::vector<MappableGroup> groups;
    for (size_t i = 0; i < m_controls.size();)
    {
      const size_t first = i;
      while (i < m_controls.size() && m_controls[i].group_name == m_controls[first].group_name)
        ++i;
      groups.push_back({m_controls[first].group_name, first, i - first});
    }

    std::array<size_t, 3> column_rows{};
    for (const auto& group : groups)
    {
      const size_t column = static_cast<size_t>(
          std::distance(column_rows.begin(), std::ranges::min_element(column_rows)));
      m_group_columns[column].push_back(group);
      column_rows[column] += group.control_count + 1;
    }
  }

  void BeginDetection(size_t index)
  {
    if (!m_model->Select(index))
      return;
    m_detector.reset();
    m_detection_phase = DetectionPhase::WaitingForNeutral;
    m_model->BeginBinding();
    m_status.clear();
  }

  void DrawBindingColumn(size_t column)
  {
    ImGui::SetWindowFontScale(0.68f);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {8.0f, 4.0f});
    ImGui::PushStyleVar(ImGuiStyleVar_ButtonTextAlign, {0.5f, 0.5f});
    const bool detecting = m_detection_phase != DetectionPhase::Idle || m_suppress_ui_clicks;
    ImGui::BeginDisabled(detecting);
    for (const auto& group : m_group_columns[column])
    {
      ImGui::TextColored({0.45f, 0.82f, 1.0f, 1.0f}, "%s", group.name.c_str());
      ImGui::Separator();
      for (size_t offset = 0; offset < group.control_count; ++offset)
      {
        const size_t index = group.first_control + offset;
        const auto& control = m_controls[index];
        const float row_y = ImGui::GetCursorPosY();
        ImGui::PushID(static_cast<int>(index));
        const bool selected = index == m_model->GetIndex();
        if (selected)
        {
          ImGui::PushStyleColor(ImGuiCol_Button, {0.18f, 0.48f, 0.68f, 1.0f});
          ImGui::PushStyleColor(ImGuiCol_ButtonHovered, {0.25f, 0.62f, 0.82f, 1.0f});
        }
        if (ImGui::Button(control.control_name.c_str(), {220.0f, 34.0f}))
          BeginDetection(index);
        if (selected)
          ImGui::PopStyleColor(2);
        ImGui::SameLine(0.0f, 14.0f);
        const std::string& expression = m_model->GetExpressions()[index];
        if (expression.empty())
          ImGui::TextDisabled("Not bound");
        else
          ImGui::TextUnformatted(expression.c_str());
        ImGui::SetCursorPosY(std::max(ImGui::GetCursorPosY(), row_y + 38.0f));
        ImGui::PopID();
      }
      ImGui::Spacing();
    }
    ImGui::EndDisabled();
    ImGui::PopStyleVar(2);
    ImGui::SetWindowFontScale(1.0f);
  }

  void UpdateDetection()
  {
    if (m_detection_phase == DetectionPhase::WaitingForNeutral)
    {
      const auto now = std::chrono::steady_clock::now();
      if (!m_model->UpdateNeutralGate(InputsAreNeutral(Common::VR::OpenXRInputState::GetSnapshot()),
                                      now))
        return;

      m_detector = std::make_unique<ciface::Core::InputDetector>();
      const std::array<std::string, 1> devices{OPENXR_DEVICE};
      m_detector->Start(g_controller_interface, devices);
      if (m_detector->IsComplete())
      {
        m_detector.reset();
        m_detection_phase = DetectionPhase::Idle;
        m_status = "OpenXR controller device is unavailable";
      }
      else
      {
        m_detection_phase = DetectionPhase::Detecting;
      }
      return;
    }

    if (m_detection_phase != DetectionPhase::Detecting || !m_detector)
      return;

    m_detector->Update(5s, 350ms, 8s);
    if (!m_detector->IsComplete())
      return;

    auto detections = m_detector->TakeResults();
    ciface::MappingCommon::RemoveSpuriousTriggerCombinations(&detections);
    if (!detections.empty())
    {
      ciface::Core::DeviceQualifier default_device;
      default_device.FromString(OPENXR_DEVICE);
      const std::string expression = ciface::MappingCommon::BuildExpression(
          detections, default_device, ciface::MappingCommon::Quote::On);
      m_model->AcceptBinding(expression);
      m_status =
          fmt::format("({}) bound to {}", m_controls[m_model->GetIndex()].control_name, expression);
    }
    else
    {
      m_status = "No input detected";
    }
    m_detector.reset();
    m_detection_phase = DetectionPhase::Idle;
    m_suppress_ui_clicks = true;
  }

  OpenXRUtilitySessionTarget m_target;
  ControllerEmu::EmulatedController* m_controller = nullptr;
  std::vector<MappableControl> m_controls;
  std::array<std::vector<MappableGroup>, 3> m_group_columns;
  std::unique_ptr<OpenXRBindingWizardModel> m_model;
  DetectionPhase m_detection_phase = DetectionPhase::Idle;
  std::unique_ptr<ciface::Core::InputDetector> m_detector;
  bool m_suppress_ui_clicks = false;
  std::string m_status;
};

class MapperPage final : public OpenXRUtilityPage
{
public:
  MapperPage(OpenXRUtilitySessionTarget target, std::function<void(OpenXRPendingBindings)> publish)
      : m_target(target), m_publish(std::move(publish))
  {
  }

  bool Initialize(std::string* error) override
  {
    m_wizard.emplace(m_target);
    if (m_wizard->IsValid())
      return true;
    *error = "selected controller has no bindable controls";
    return false;
  }

  ImageDesc GetImage() const override
  {
    // The canvas, then the laser beams' texture strips (VR::Laser) beside it.
    return {.canvas_width = UI_WIDTH,
            .width = UI_WIDTH + Laser::STRIPS_WIDTH,
            .height = UI_HEIGHT,
            .clear_color = {0.035f, 0.045f, 0.06f, 0.97f},
            .font_size = 30.0f};
  }

  void SetStyle(ImGuiStyle* style) override
  {
    ImGui::StyleColorsDark(style);
    style->WindowPadding = {0.0f, 0.0f};
    style->FrameRounding = 10.0f;
    style->FramePadding = {18.0f, 14.0f};
    style->ItemSpacing = {18.0f, 18.0f};
    style->ScrollbarSize = 24.0f;
    style->ScrollbarRounding = 10.0f;
    style->Colors[ImGuiCol_WindowBg] = {0.035f, 0.045f, 0.06f, 0.97f};
  }

  void Update(const Frame& frame) override
  {
    if (!m_quad_placed)
    {
      const auto& views = frame.manager.GetEyeViews();
      m_quad.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
      m_quad.space = frame.manager.GetReferenceSpace();
      m_quad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
      m_quad.pose.orientation = {0.0f, 0.0f, 0.0f, 1.0f};
      m_quad.pose.position = {0.0f,
                              0.5f * (views[0].pose.position.y + views[1].pose.position.y) +
                                  UI_VERTICAL_OFFSET_METERS,
                              -UI_DISTANCE_METERS};
      m_quad.size.height = UI_HEIGHT_METERS;
      m_quad.size.width =
          UI_HEIGHT_METERS * static_cast<float>(UI_WIDTH) / static_cast<float>(UI_HEIGHT);
      m_quad.subImage.swapchain = frame.swapchain;
      m_quad.subImage.imageRect.extent = {static_cast<int32_t>(UI_WIDTH),
                                          static_cast<int32_t>(UI_HEIGHT)};
      m_quad_placed = true;
    }
    ImGui::GetIO().DeltaTime = 1.0f / 72.0f;
    UpdatePointer();
  }

  void Draw(const Frame&) override
  {
    if (m_wizard->DrawAndUpdate() == BindingWizard::Result::Apply && !m_published)
    {
      m_publish(m_wizard->BuildPendingBindings());
      m_published = true;
    }
    DrawPointers();
  }

  void AddLayers(const Frame& frame, std::vector<XrCompositionLayerBaseHeader*>* layers) override
  {
    layers->push_back(reinterpret_cast<XrCompositionLayerBaseHeader*>(&m_quad));

    // Each controller's laser beam, over the panel: to the point it aims at, or a short one.
    const auto snapshot = Common::VR::OpenXRInputState::GetSnapshot();
    const auto& views = frame.manager.GetEyeViews();
    const XrVector3f eye{0.5f * (views[0].pose.position.x + views[1].pose.position.x),
                         0.5f * (views[0].pose.position.y + views[1].pose.position.y),
                         0.5f * (views[0].pose.position.z + views[1].pose.position.z)};
    for (size_t hand = 0; hand < snapshot.controllers.size(); ++hand)
    {
      const auto& controller = snapshot.controllers[hand];
      if (!controller.connected || !controller.aim_pose.valid)
        continue;
      const float length =
          m_pointer_visible[hand] ? m_pointer_lengths[hand] : Laser::FREE_LENGTH_METERS;
      m_beams[hand] =
          Laser::MakeBeamLayer(frame.manager.GetReferenceSpace(), frame.swapchain,
                               Laser::GetStripRect(Laser::Style::Pointer, UI_WIDTH, UI_HEIGHT),
                               PanelMath::ToXrPose(controller.aim_pose), length, eye);
      layers->push_back(reinterpret_cast<XrCompositionLayerBaseHeader*>(&m_beams[hand]));
    }
  }

  Result GetResult() const override
  {
    switch (m_wizard->GetResult())
    {
    case BindingWizard::Result::Apply:
      return Result::ApplyPending;
    case BindingWizard::Result::Cancel:
      return Result::Closed;
    default:
      return Result::Running;
    }
  }

private:
  void UpdatePointer()
  {
    ImGuiIO& io = ImGui::GetIO();
    const auto snapshot = Common::VR::OpenXRInputState::GetSnapshot();
    m_pointer_visible.fill(false);
    m_pointer_pressed.fill(false);

    for (size_t hand = 0; hand < snapshot.controllers.size(); ++hand)
    {
      const auto& controller = snapshot.controllers[hand];
      if (!controller.connected || !controller.aim_pose.valid)
        continue;
      const std::optional<PanelMath::QuadHit> hit =
          PanelMath::IntersectRayQuad(PanelMath::ToXrPose(controller.aim_pose), m_quad.pose);
      if (!hit)
        continue;
      const float u = hit->x / m_quad.size.width + 0.5f;
      const float v = 0.5f - hit->y / m_quad.size.height;
      if (u < 0.0f || u > 1.0f || v < 0.0f || v > 1.0f)
        continue;
      m_pointer_visible[hand] = true;
      m_pointer_positions[hand] = {u * UI_WIDTH, v * UI_HEIGHT};
      m_pointer_lengths[hand] =
          Laser::GetHitLength(PanelMath::ToXrPose(controller.aim_pose), m_quad.pose, *hit);
      m_pointer_pressed[hand] = controller.trigger_value > 0.55f || controller.trigger_button;
    }

    std::optional<size_t> selected_hand;
    for (size_t hand = 0; hand < m_pointer_pressed.size(); ++hand)
    {
      if (m_pointer_visible[hand] && m_pointer_pressed[hand])
      {
        selected_hand = hand;
        break;
      }
    }
    if (!selected_hand && m_pointer_visible[m_active_pointer_hand])
      selected_hand = m_active_pointer_hand;
    if (!selected_hand)
    {
      for (size_t hand = 0; hand < m_pointer_visible.size(); ++hand)
      {
        if (m_pointer_visible[hand])
        {
          selected_hand = hand;
          break;
        }
      }
    }

    const bool pointer_down = selected_hand && m_pointer_pressed[*selected_hand];
    if (selected_hand)
    {
      m_active_pointer_hand = *selected_hand;
      io.AddMousePosEvent(m_pointer_positions[*selected_hand].x,
                          m_pointer_positions[*selected_hand].y);
    }
    else
    {
      io.AddMousePosEvent(-FLT_MAX, -FLT_MAX);
    }
    if (pointer_down != m_previous_pointer_down)
    {
      io.AddMouseButtonEvent(0, pointer_down);
      m_previous_pointer_down = pointer_down;
    }
  }

  void DrawPointers() const
  {
    ImDrawList* draw_list = ImGui::GetForegroundDrawList();
    // The laser beams' texture, beside the canvas.
    Laser::DrawStrips(draw_list, static_cast<float>(UI_WIDTH), static_cast<float>(UI_HEIGHT));
    constexpr std::array<ImU32, 2> colors{IM_COL32(35, 210, 255, 255), IM_COL32(255, 170, 35, 255)};
    for (size_t hand = 0; hand < m_pointer_visible.size(); ++hand)
    {
      if (!m_pointer_visible[hand])
        continue;

      const float radius = m_pointer_pressed[hand] ? 15.0f : 11.0f;
      const ImVec2 position = m_pointer_positions[hand];
      draw_list->AddCircleFilled(position, radius, colors[hand]);
      draw_list->AddCircle(position, radius + 4.0f, IM_COL32(255, 255, 255, 255), 0, 3.0f);
      draw_list->AddCircleFilled(position, 3.0f, IM_COL32(255, 255, 255, 255));
    }
  }

  OpenXRUtilitySessionTarget m_target;
  std::function<void(OpenXRPendingBindings)> m_publish;
  std::optional<BindingWizard> m_wizard;
  bool m_published = false;

  XrCompositionLayerQuad m_quad{XR_TYPE_COMPOSITION_LAYER_QUAD};
  bool m_quad_placed = false;
  std::array<ImVec2, 2> m_pointer_positions{};
  std::array<bool, 2> m_pointer_visible{};
  std::array<bool, 2> m_pointer_pressed{};
  // Each controller's laser beam (VR::Laser): its length to the panel, and its layer.
  std::array<float, 2> m_pointer_lengths{};
  std::array<XrCompositionLayerQuad, 2> m_beams{};
  size_t m_active_pointer_hand = 0;
  bool m_previous_pointer_down = false;
};
}  // namespace

std::unique_ptr<OpenXRUtilityPage>
CreateOpenXRMapperPage(OpenXRUtilitySessionTarget target,
                       std::function<void(OpenXRPendingBindings)> publish)
{
  return std::make_unique<MapperPage>(target, std::move(publish));
}
}  // namespace VR

#endif  // ENABLE_VR
