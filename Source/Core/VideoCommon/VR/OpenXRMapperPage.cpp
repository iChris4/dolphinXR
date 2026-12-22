// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoCommon/VR/OpenXRMapperPage.h"

#ifdef ENABLE_VR

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <imgui.h>

#include "Common/HookableEvent.h"
#include "Common/MathUtil.h"
#include "Common/MsgHandler.h"
#include "Common/VR/OpenXRInputState.h"
#include "Core/HW/GCPad.h"
#include "Core/HW/GCPadEmu.h"
#include "Core/HW/Wiimote.h"
#include "Core/HotkeyManager.h"
#include "InputCommon/ControlReference/ControlReference.h"
#include "InputCommon/ControllerEmu/Control/Control.h"
#include "InputCommon/ControllerEmu/ControlGroup/Attachments.h"
#include "InputCommon/ControllerEmu/ControlGroup/MixedTriggers.h"
#include "InputCommon/ControllerEmu/ControllerEmu.h"
#include "InputCommon/ControllerEmu/StickGate.h"
#include "InputCommon/ControllerInterface/ControllerInterface.h"
#include "InputCommon/ControllerInterface/MappingCommon.h"
#include "InputCommon/InputConfig.h"
#include "VideoCommon/VR/OpenXRBindingWizardModel.h"
#include "VideoCommon/VR/OpenXRManager.h"
#include "VideoCommon/VR/OpenXRPanelPage.h"
#include "VideoCommon/VR/VRInputVisuals.h"
#include "VideoCommon/VR/VRLaserPanel.h"
#include "VideoCommon/VR/VRMenuWidgets.h"

namespace VR
{
namespace
{
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

using MenuWidgets::AddElidedText;
using MenuWidgets::AddText;
using MenuWidgets::CARD_COLOR;
using MenuWidgets::CARD_ROUNDING;
using MenuWidgets::DIM_COLOR;
using MenuWidgets::HOVER_COLOR;
using MenuWidgets::MeasureText;
using MenuWidgets::TITLE_COLOR;

constexpr char OPENXR_DEVICE[] = "OpenXR/0/OpenXR Controller";

constexpr float INPUT_NEUTRAL_THRESHOLD = 0.20f;
// A capture gives up on an input that is never released.
constexpr auto RELEASE_TIMEOUT = 10s;
// And after this long without an input.
constexpr auto DETECTION_TIMEOUT = 5s;

// The panel's look, in pixels.
constexpr float GAP = 16.0f;
constexpr float CARD_PADDING = 18.0f;
constexpr float TITLE_FONT_SIZE = 24.0f;
constexpr float NAME_FONT_SIZE = 20.0f;
constexpr float CARD_TITLE_HEIGHT = 38.0f;
constexpr float ROW_GAP = 8.0f;
constexpr ImVec2 ROW_PADDING{12.0f, 7.0f};
constexpr float STICK_RADIUS = 66.0f;
constexpr float STICK_CELL_WIDTH = 2.0f * STICK_RADIUS + 34.0f;
constexpr float INPUTS_HEIGHT =
    2.0f * CARD_PADDING + CARD_TITLE_HEIGHT + 2.0f * STICK_RADIUS + 8.0f + NAME_FONT_SIZE;
constexpr float TRIGGERS_WIDTH = 380.0f;

constexpr ImU32 GROUP_COLOR = IM_COL32(115, 209, 255, 255);
constexpr ImU32 CHANGED_COLOR = IM_COL32(250, 189, 64, 255);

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
  std::string name;
  ControlReference* reference = nullptr;
};

struct MappableGroup
{
  std::string name;
  const ControllerEmu::ControlGroup* group = nullptr;
  size_t first_control = 0;
  size_t control_count = 0;
};

// The hotkeys are too many for one page.
struct Tab
{
  const char* name = "";
  std::vector<MappableGroup> groups;
};

const char* GetHotkeyTabName(int hotkey_group)
{
  switch (hotkey_group)
  {
  case HKGP_FRAME_ADVANCE:
  case HKGP_MOVIE:
    return "TAS";
  case HKGP_STEPPING:
  case HKGP_PC:
  case HKGP_BREAKPOINT:
    return "Debugging";
  case HKGP_WII:
  case HKGP_CONTROLLER_PROFILE_1:
  case HKGP_CONTROLLER_PROFILE_2:
  case HKGP_CONTROLLER_PROFILE_3:
  case HKGP_CONTROLLER_PROFILE_4:
    return "Wii";
  case HKGP_GRAPHICS_TOGGLES:
  case HKGP_IR:
  case HKGP_FREELOOK:
  case HKGP_3D_TOGGLE:
  case HKGP_3D_DEPTH:
    return "Graphics";
  case HKGP_VR:
  case HKGP_VR_SHADER:
  case HKGP_VR_TEXTURE:
    return "VR";
  case HKGP_LOAD_STATE:
  case HKGP_SAVE_STATE:
  case HKGP_SELECT_STATE:
  case HKGP_LOAD_LAST_STATE:
  case HKGP_STATE_MISC:
    return "Savestates";
  case HKGP_GBA_CORE:
  case HKGP_GBA_VOLUME:
  case HKGP_GBA_SIZE:
  case HKGP_USB_EMU:
    return "GBA and USB";
  default:
    return "General";
  }
}

// What the staged bindings read, as the game will read them once they are applied. The controller's
// own references keep their expressions until then.
class StagedInputs
{
public:
  StagedInputs()
  {
    m_default_device.FromString(OPENXR_DEVICE);
    m_devices_changed_hook = g_controller_interface.RegisterDevicesChangedCallback(
        [this] { m_devices_changed.store(true, std::memory_order_relaxed); });
  }

  ~StagedInputs()
  {
    const auto lock = ControllerEmu::EmulatedController::GetStateLock();
    m_references.clear();
  }

  void Add(const ControlReference& original)
  {
    const auto lock = ControllerEmu::EmulatedController::GetStateLock();
    auto& reference = m_references.emplace_back(std::make_unique<InputReference>());
    reference->range = original.range;
    reference->SetExpression(original.GetExpression());
    m_values.push_back(0.0);
    UpdateReference(reference.get());
  }

  void Set(size_t index, const std::string& expression)
  {
    const auto lock = ControllerEmu::EmulatedController::GetStateLock();
    m_references[index]->SetExpression(expression);
    UpdateReference(m_references[index].get());
  }

  void Update()
  {
    const auto lock = ControllerEmu::EmulatedController::GetStateLock();
    if (m_devices_changed.exchange(false, std::memory_order_relaxed))
    {
      for (const auto& reference : m_references)
        UpdateReference(reference.get());
    }
    for (size_t i = 0; i < m_references.size(); ++i)
      m_values[i] = m_references[i]->State(0.0);
  }

  ControlState Get(size_t index) const { return m_values[index]; }

private:
  void UpdateReference(InputReference* reference)
  {
    ciface::ExpressionParser::ControlEnvironment environment(g_controller_interface,
                                                             m_default_device, m_variables);
    reference->UpdateReference(environment);
  }

  ciface::Core::DeviceQualifier m_default_device;
  ciface::ExpressionParser::ControlEnvironment::VariableContainer m_variables;
  std::vector<std::unique_ptr<InputReference>> m_references;
  std::vector<ControlState> m_values;
  std::atomic<bool> m_devices_changed{false};
  Common::EventHook m_devices_changed_hook;
};

// The points of a shape around the center, clockwise on screen.
template <typename Function>
std::vector<ImVec2> MakeShape(size_t point_count, const Common::DVec2& center, Function get_radius)
{
  std::vector<ImVec2> points;
  points.reserve(point_count);
  for (size_t i = 0; i < point_count; ++i)
  {
    const double angle =
        MathUtil::TAU * static_cast<double>(point_count - i) / static_cast<double>(point_count);
    const double radius = get_radius(angle);
    points.push_back({static_cast<float>(center.x + std::cos(angle) * radius),
                      static_cast<float>(center.y + std::sin(angle) * radius)});
  }
  return points;
}

ImVec2 ToImVec2(const Common::DVec2& vector)
{
  return {static_cast<float>(vector.x), static_cast<float>(vector.y)};
}

class MapperPage final : public OpenXRPanelPage
{
public:
  MapperPage(OpenXRUtilitySessionTarget target, std::function<void(OpenXRPendingBindings)> publish)
      : OpenXRPanelPage({.shows_input = true}), m_target(target), m_publish(std::move(publish))
  {
  }

  bool Initialize(std::string* error) override
  {
    FindControls();
    if (m_model && m_model->IsValid())
      return true;
    *error = "selected controller has no bindable controls";
    return false;
  }

  Result GetResult() const override
  {
    switch (m_model->GetResult())
    {
    case OpenXRBindingWizardModel::Result::Apply:
      return Result::ApplyPending;
    case OpenXRBindingWizardModel::Result::Cancel:
      return Result::Closed;
    default:
      return Result::Running;
    }
  }

private:
  enum class CapturePhase
  {
    Idle,
    // The click that started the capture, and anything else, must be released first.
    WaitingForNeutral,
    Detecting,
  };

  void FindControls()
  {
    InputConfig* config = nullptr;
    switch (m_target.type)
    {
    case OpenXRUtilitySessionTargetType::WiiRemote:
      config = Wiimote::GetConfig();
      m_title = fmt::format("Wii Remote {}", m_target.port + 1);
      break;
    case OpenXRUtilitySessionTargetType::GameCubeController:
      config = Pad::GetConfig();
      m_title = fmt::format("GameCube Controller {}", m_target.port + 1);
      break;
    case OpenXRUtilitySessionTargetType::Hotkeys:
      config = HotkeyManagerEmu::GetConfig();
      m_title = "Hotkeys";
      break;
    }
    ControllerEmu::EmulatedController* const controller =
        config && m_target.port >= 0 && m_target.port < config->GetControllerCount() ?
            config->GetController(m_target.port) :
            nullptr;
    if (!controller)
      return;

    if (m_target.type == OpenXRUtilitySessionTargetType::Hotkeys)
    {
      for (int i = 0; i < NUM_HOTKEY_GROUPS; ++i)
        AddHotkeyGroup(i);
    }
    else
    {
      m_tabs.emplace_back();
      AddGroups(*controller, {});
    }
    if (m_target.type == OpenXRUtilitySessionTargetType::WiiRemote)
      AddExtension(*controller);

    std::vector<std::string> expressions;
    expressions.reserve(m_controls.size());
    for (const MappableControl& control : m_controls)
    {
      expressions.emplace_back(control.reference->GetExpression());
      m_inputs.Add(*control.reference);
    }
    m_model = std::make_unique<OpenXRBindingWizardModel>(std::move(expressions));
  }

  void AddHotkeyGroup(int index)
  {
    std::string name;
    if (index == HKGP_ANDROID)
    {
#if defined(ANDROID)
      name = "Android / Quest";
#else
      return;
#endif
    }
    const char* const tab_name = GetHotkeyTabName(index);
    auto tab = std::ranges::find(m_tabs, std::string_view(tab_name), &Tab::name);
    if (tab == m_tabs.end())
      tab = m_tabs.insert(m_tabs.end(), Tab{.name = tab_name});
    const ControllerEmu::ControlGroup* const group =
        HotkeyManagerEmu::GetHotkeyGroup(static_cast<HotkeyGroup>(index));
    AddGroup(*group, name.empty() ? Common::GetStringT(group->ui_name.c_str()) : name, &*tab);
  }

  void AddExtension(const ControllerEmu::ControlGroupContainer& controller)
  {
    const auto it = std::ranges::find_if(controller.groups, [](const auto& group) {
      return group->type == ControllerEmu::GroupType::Attachments;
    });
    if (it == controller.groups.end())
      return;
    const auto& attachments = static_cast<const ControllerEmu::Attachments&>(**it);
    const auto& list = attachments.GetAttachmentList();
    const u32 selected = attachments.GetSelectedAttachment();
    if (selected >= list.size())
      return;
    const std::string name = Common::GetStringT(list[selected]->GetDisplayName().c_str());
    const size_t previous_count = m_controls.size();
    AddGroups(*list[selected], name);
    if (m_controls.size() != previous_count)
      m_title += fmt::format(" with {}", name);
  }

  void AddGroups(const ControllerEmu::ControlGroupContainer& container, std::string_view prefix)
  {
    for (const auto& group : container.groups)
    {
      const std::string name = Common::GetStringT(group->ui_name.c_str());
      AddGroup(*group, prefix.empty() ? name : fmt::format("{} - {}", prefix, name),
               &m_tabs.front());
    }
  }

  void AddGroup(const ControllerEmu::ControlGroup& group, std::string name, Tab* tab)
  {
    if (!IsOpenXRMapperMappableGroup(group.type))
      return;
    const size_t first = m_controls.size();
    for (const auto& control : group.controls)
    {
      if (control->control_ref->IsInput())
      {
        m_controls.push_back(
            {Common::GetStringT(control->ui_name.c_str()), control->control_ref.get()});
      }
    }
    if (m_controls.size() != first)
      tab->groups.push_back({std::move(name), &group, first, m_controls.size() - first});
  }

  void DrawPanel() override
  {
    g_controller_interface.UpdateInput();
    UpdateCapture();
    m_inputs.Update();

    ImGui::BeginDisabled(IsCapturing());
    if (DrawHeader("Controller Mapper", m_title.c_str(), "Cancel"))
      m_model->Cancel();
    ImGui::EndDisabled();

    DrawInputs();
    DrawTabs();
    DrawFooter();
    PublishOnce();
  }

  bool IsCapturing() const { return m_capture_phase != CapturePhase::Idle; }

  void PublishOnce()
  {
    if (m_published || m_model->GetResult() != OpenXRBindingWizardModel::Result::Apply)
      return;
    m_published = true;
    OpenXRPendingBindings pending;
    pending.target = m_target;
    pending.default_device = OPENXR_DEVICE;
    pending.bindings.reserve(m_controls.size());
    const auto& expressions = m_model->GetExpressions();
    for (size_t i = 0; i < m_controls.size(); ++i)
      pending.bindings.push_back({m_controls[i].reference, expressions[i]});
    m_publish(std::move(pending));
  }

  void BeginCapture(size_t index)
  {
    if (!m_model->Select(index))
      return;
    m_model->BeginBinding();
    SetCapturePhase(CapturePhase::WaitingForNeutral);
    m_status.clear();
    // The lasers do not click meanwhile, nor until what was pressed is released.
    GetManager()->SetMenuBindingCapture(true);
  }

  void EndCapture(std::string status)
  {
    m_detector.reset();
    m_status = std::move(status);
    SetCapturePhase(CapturePhase::Idle);
    GetManager()->SetMenuBindingCapture(false);
  }

  void SetCapturePhase(CapturePhase phase)
  {
    m_capture_phase = phase;
    m_capture_phase_start = Clock::now();
  }

  void UpdateCapture()
  {
    if (!IsCapturing())
      return;
    const std::string& name = m_controls[m_model->GetIndex()].name;
    const Clock::time_point now = Clock::now();
    if (m_capture_phase == CapturePhase::WaitingForNeutral)
    {
      if (!m_model->UpdateNeutralGate(InputsAreNeutral(GetInput()), now))
      {
        if (now - m_capture_phase_start > RELEASE_TIMEOUT)
          EndCapture(fmt::format("{} is unchanged: an input was never released", name));
        return;
      }
      m_detector = std::make_unique<ciface::Core::InputDetector>();
      const std::array<std::string, 1> devices{OPENXR_DEVICE};
      m_detector->Start(g_controller_interface, devices);
      if (m_detector->IsComplete())
        EndCapture("The OpenXR controller device is unavailable");
      else
        SetCapturePhase(CapturePhase::Detecting);
      return;
    }

    m_detector->Update(DETECTION_TIMEOUT, 350ms, 8s);
    if (!m_detector->IsComplete())
      return;
    auto detections = m_detector->TakeResults();
    ciface::MappingCommon::RemoveSpuriousTriggerCombinations(&detections);
    if (detections.empty())
    {
      EndCapture(fmt::format("{} is unchanged: no input was pressed", name));
      return;
    }
    ciface::Core::DeviceQualifier default_device;
    default_device.FromString(OPENXR_DEVICE);
    const std::string expression = ciface::MappingCommon::BuildExpression(
        detections, default_device, ciface::MappingCommon::Quote::On);
    m_model->AcceptBinding(expression);
    m_inputs.Set(m_model->GetIndex(), expression);
    EndCapture(fmt::format("{} is now {}", name, GetBindingText(expression)));
  }

  static void DrawCard(ImDrawList* list, const ImVec2& min, const ImVec2& size,
                       std::string_view title, ImU32 title_color)
  {
    list->AddRectFilled(min, {min.x + size.x, min.y + size.y}, CARD_COLOR, CARD_ROUNDING);
    AddElidedText(list, TITLE_FONT_SIZE, {min.x + CARD_PADDING, min.y + CARD_PADDING - 4.0f},
                  title_color, title, size.x - 2.0f * CARD_PADDING);
  }

  // What the VR controllers do, then what the game gets of it.
  void DrawInputs()
  {
    ReadGameInputs();
    const float game_width =
        std::max(static_cast<float>(m_game_sticks.size()) * STICK_CELL_WIDTH +
                     (m_game_triggers ? TRIGGERS_WIDTH : 0.0f) + 2.0f * CARD_PADDING,
                 220.0f);
    const bool has_game = !m_game_sticks.empty() || m_game_triggers;

    ImDrawList* const list = ImGui::GetWindowDrawList();
    ImVec2 position = ImGui::GetCursorScreenPos();
    const float width = ImGui::GetContentRegionAvail().x - (has_game ? game_width + GAP : 0.0f);
    const ImVec2 controller_size{(width - GAP) * 0.5f, INPUTS_HEIGHT};
    ImGui::Dummy({0.0f, INPUTS_HEIGHT});
    for (size_t hand = 0; hand < 2; ++hand)
    {
      DrawController(list, position, controller_size, hand);
      position.x += controller_size.x + GAP;
    }
    if (has_game)
      DrawGameInputs(list, position, {game_width, INPUTS_HEIGHT});
  }

  void DrawController(ImDrawList* list, const ImVec2& min, const ImVec2& size, size_t hand)
  {
    const Common::VR::OpenXRControllerState& controller = GetInput().controllers[hand];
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
    const ImVec2 stick{min.x + CARD_PADDING + STICK_RADIUS, top + STICK_RADIUS};
    InputVisuals::DrawControllerStick(list, stick, STICK_RADIUS,
                                      {controller.thumbstick_x, controller.thumbstick_y},
                                      controller.thumbstick_button, color);
    DrawCaption(list, stick,
                fmt::format("{:.2f}  {:.2f}", controller.thumbstick_x, controller.thumbstick_y));

    const float left = stick.x + STICK_RADIUS + 28.0f;
    const float right = min.x + size.x - CARD_PADDING;
    float y = top;
    for (const auto& [name, value] : {std::pair{"Trigger", controller.trigger_value},
                                      std::pair{"Grip", controller.squeeze_value}})
    {
      constexpr float BAR_HEIGHT = 28.0f;
      constexpr float BAR_LEFT = 96.0f;
      AddText(list, NAME_FONT_SIZE, {left, y + 4.0f}, TITLE_COLOR, name);
      InputVisuals::DrawBar(list, {left + BAR_LEFT, y}, {right, y + BAR_HEIGHT}, {.value = value},
                            color);
      y += BAR_HEIGHT + 12.0f;
    }

    // The buttons not every controller has show from their first press on.
    const std::array<std::pair<const char*, bool>, 3> rare_buttons{{
        {"3", controller.button_3},
        {"4", controller.button_4},
        {"Shoulder", controller.shoulder_button},
    }};
    std::vector<std::pair<const char*, bool>> buttons{
        {is_left ? "X" : "A", controller.primary_button},
        {is_left ? "Y" : "B", controller.secondary_button},
        {"Menu", controller.menu_button},
        {"Stick", controller.thumbstick_button},
    };
    for (size_t i = 0; i < rare_buttons.size(); ++i)
    {
      m_rare_buttons_seen[hand][i] |= rare_buttons[i].second;
      if (m_rare_buttons_seen[hand][i])
        buttons.push_back(rare_buttons[i]);
    }
    constexpr float BUTTON_HEIGHT = 32.0f;
    float x = left;
    y += 4.0f;
    for (const auto& [name, pressed] : buttons)
    {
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

  // Under a stick.
  static void DrawCaption(ImDrawList* list, const ImVec2& stick, std::string_view text)
  {
    AddText(list, NAME_FONT_SIZE,
            {stick.x - MeasureText(NAME_FONT_SIZE, text) * 0.5f, stick.y + STICK_RADIUS + 8.0f},
            DIM_COLOR, text);
  }

  struct GameStick
  {
    std::string name;
    InputVisuals::Stick stick;
  };
  struct GameTrigger
  {
    std::string name;
    InputVisuals::Bar bar;
    bool pressed = false;
  };

  void ReadGameInputs()
  {
    // The dead zones and the like can be expressions too.
    const auto lock = ControllerEmu::EmulatedController::GetStateLock();
    m_game_sticks.clear();
    m_game_triggers.reset();
    for (const Tab& tab : m_tabs)
    {
      for (const MappableGroup& group : tab.groups)
      {
        if (group.group->type == ControllerEmu::GroupType::Stick)
          m_game_sticks.push_back({group.name, ReadStick(group)});
        else if (group.group->type == ControllerEmu::GroupType::MixedTriggers)
          m_game_triggers = ReadTriggers(group);
      }
    }
  }

  // As ControllerEmu::AnalogStick reads its own controls: up, down, left, right and the modifier.
  InputVisuals::Stick ReadStick(const MappableGroup& group) const
  {
    const auto& input = static_cast<const ControllerEmu::ReshapableInput&>(*group.group);
    const auto get = [&](size_t control) { return m_inputs.Get(group.first_control + control); };
    const Common::DVec2 raw{get(3) - get(2), get(0) - get(1)};
    constexpr size_t POINT_COUNT = 32;
    return {
        .gate = MakeShape(POINT_COUNT, {},
                          [&](double angle) { return input.GetGateRadiusAtAngle(angle); }),
        .dead_zone = MakeShape(POINT_COUNT, input.GetCenter(),
                               [&](double angle) { return input.GetDeadzoneRadiusAtAngle(angle); }),
        .input_range = MakeShape(2 * POINT_COUNT, input.GetCenter(),
                                 [&](double angle) { return input.GetInputRadiusAtAngle(angle); }),
        .raw = ToImVec2(raw),
        .adjusted = ToImVec2(input.Reshape(raw.x, raw.y, get(4))),
        .is_yellow = m_target.type == OpenXRUtilitySessionTargetType::GameCubeController &&
                     input.name == GCPad::C_STICK_GROUP};
  }

  // As ControllerEmu::MixedTriggers::GetState() reads its own: the buttons, then the analog values.
  std::vector<GameTrigger> ReadTriggers(const MappableGroup& group) const
  {
    const auto& input = static_cast<const ControllerEmu::MixedTriggers&>(*group.group);
    const ControlState dead_zone = input.GetDeadzone();
    const ControlState threshold = input.GetThreshold();
    const auto get = [&](size_t control) {
      return ControllerEmu::ControlGroup::ApplyDeadzone(m_inputs.Get(group.first_control + control),
                                                        dead_zone);
    };
    const size_t count = group.control_count / 2;
    std::vector<GameTrigger> triggers;
    for (size_t i = 0; i < count; ++i)
    {
      const bool pressed = get(i) >= threshold;
      const ControlState value = pressed ? 1.0 : std::min(get(count + i), 1.0);
      triggers.push_back({m_controls[group.first_control + i].name,
                          {.value = static_cast<float>(value),
                           .dead_zone = static_cast<float>(dead_zone),
                           .threshold = static_cast<float>(threshold)},
                          pressed});
    }
    return triggers;
  }

  void DrawGameInputs(ImDrawList* list, const ImVec2& min, const ImVec2& size) const
  {
    DrawCard(list, min, size, "In the Game", InputVisuals::GAME_COLOR);
    const float top = min.y + CARD_PADDING + CARD_TITLE_HEIGHT;
    float x = min.x + CARD_PADDING;
    for (const GameStick& stick : m_game_sticks)
    {
      const ImVec2 center{x + STICK_CELL_WIDTH * 0.5f - 6.0f, top + STICK_RADIUS};
      InputVisuals::DrawStick(list, center, STICK_RADIUS, stick.stick);
      // Without the extension's name in front.
      const size_t name_start = stick.name.rfind(" - ");
      DrawCaption(list, center,
                  name_start == std::string::npos ?
                      std::string_view(stick.name) :
                      std::string_view(stick.name).substr(name_start + 3));
      x += STICK_CELL_WIDTH;
    }
    if (!m_game_triggers)
      return;

    constexpr float BAR_HEIGHT = 40.0f;
    const float right = min.x + size.x - CARD_PADDING;
    x += 16.0f;
    float y = top + 14.0f;
    for (const GameTrigger& trigger : *m_game_triggers)
    {
      constexpr float BUTTON_WIDTH = 60.0f;
      InputVisuals::DrawBar(list, {x, y}, {right - BUTTON_WIDTH - 10.0f, y + BAR_HEIGHT},
                            trigger.bar, InputVisuals::GAME_COLOR);
      InputVisuals::DrawButton(list, {right - BUTTON_WIDTH, y}, {right, y + BAR_HEIGHT},
                               trigger.name, trigger.pressed, InputVisuals::GAME_COLOR);
      y += BAR_HEIGHT + 18.0f;
    }
  }

  void DrawTabs()
  {
    if (m_tabs.size() == 1)
    {
      DrawGroups(m_tabs.front());
      return;
    }
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {26.0f, 13.0f});
    const bool open = ImGui::BeginTabBar("##tabs");
    ImGui::PopStyleVar();
    if (!open)
      return;
    for (const Tab& tab : m_tabs)
    {
      ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {26.0f, 13.0f});
      const bool shown = ImGui::BeginTabItem(tab.name);
      ImGui::PopStyleVar();
      if (!shown)
        continue;
      DrawGroups(tab);
      ImGui::EndTabItem();
    }
    ImGui::EndTabBar();
  }

  static float GetRowHeight() { return TITLE_FONT_SIZE + 2.0f * ROW_PADDING.y; }

  static float GetGroupHeight(const MappableGroup& group)
  {
    return 2.0f * CARD_PADDING + CARD_TITLE_HEIGHT - ROW_GAP +
           static_cast<float>(group.control_count) * (GetRowHeight() + ROW_GAP);
  }

  void DrawGroups(const Tab& tab)
  {
    ImGui::BeginChild(tab.name[0] ? tab.name : "##bindings",
                      {0.0f, ImGui::GetContentRegionAvail().y - GetFooterHeight()});
    // Hotkeys have long names.
    const size_t column_count = m_target.type == OpenXRUtilitySessionTargetType::Hotkeys ? 2 : 3;
    std::vector<float> heights;
    for (const MappableGroup& group : tab.groups)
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
      DrawGroup(tab.groups[i], {origin.x + x, origin.y + y}, width);
      y += heights[i];
    }
    // The scrolled content's end.
    ImGui::SetCursorScreenPos(origin);
    ImGui::Dummy({0.0f, *std::ranges::max_element(column_ends) - GAP});
    m_scrolls = ImGui::GetScrollMaxY() > 0.0f;
    ImGui::EndChild();
  }

  void DrawGroup(const MappableGroup& group, const ImVec2& min, float width)
  {
    const ImVec2 size{width, GetGroupHeight(group)};
    if (!ImGui::IsRectVisible(min, {min.x + size.x, min.y + size.y}))
      return;
    DrawCard(ImGui::GetWindowDrawList(), min, size, group.name, GROUP_COLOR);

    const std::span controls(m_controls.data() + group.first_control, group.control_count);
    const float row_width = width - 2.0f * CARD_PADDING;
    float name_width = 0.0f;
    for (const MappableControl& control : controls)
      name_width = std::max(name_width, MeasureText(TITLE_FONT_SIZE, control.name));
    name_width = std::min(name_width, row_width * 0.5f);

    ImGui::PushFont(nullptr, TITLE_FONT_SIZE);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ROW_PADDING);
    ImVec2 row{min.x + CARD_PADDING, min.y + CARD_PADDING + CARD_TITLE_HEIGHT};
    for (size_t i = 0; i < group.control_count; ++i)
    {
      ImGui::PushID(static_cast<int>(group.first_control + i));
      DrawBinding(group.first_control + i, row, row_width, name_width);
      ImGui::PopID();
      row.y += GetRowHeight() + ROW_GAP;
    }
    ImGui::PopStyleVar();
    ImGui::PopFont();
  }

  // A control's name, its binding, which fills up with what it reads, and the button to clear it.
  void DrawBinding(size_t index, const ImVec2& row, float row_width, float name_width)
  {
    const float height = GetRowHeight();
    const bool capturing = IsCapturing();
    const bool capturing_this = capturing && m_model->GetIndex() == index;
    const std::string& expression = m_model->GetExpressions()[index];
    const float alpha = capturing && !capturing_this ? 0.45f : 1.0f;
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, alpha);
    ImDrawList* const list = ImGui::GetWindowDrawList();
    AddElidedText(list, TITLE_FONT_SIZE, {row.x, row.y + ROW_PADDING.y},
                  ImGui::GetColorU32(TITLE_COLOR), m_controls[index].name, name_width);

    const ImVec2 min{row.x + name_width + 14.0f, row.y};
    const ImVec2 max{row.x + row_width - height - ROW_GAP, row.y + height};
    ImGui::SetCursorScreenPos(min);
    if (ImGui::InvisibleButton("##bind", {max.x - min.x, height}) && !capturing)
      BeginCapture(index);
    const bool hovered = ImGui::IsItemHovered() && !capturing;

    const float rounding = ImGui::GetStyle().FrameRounding;
    list->AddRectFilled(min, max, ImGui::GetColorU32(ImGuiCol_Button), rounding);
    const auto fill = [&](float fraction, ImU32 color) {
      list->PushClipRect(min, {min.x + (max.x - min.x) * fraction, max.y}, true);
      list->AddRectFilled(min, max, color, rounding);
      list->PopClipRect();
    };
    if (capturing_this)
    {
      fill(GetCaptureTimeLeft(), ImGui::GetColorU32(ImGuiCol_ButtonActive));
    }
    else
    {
      fill(static_cast<float>(std::clamp(m_inputs.Get(index), 0.0, 1.0)),
           ImGui::GetColorU32(IM_COL32(60, 160, 90, 255)));
    }
    if (m_model->IsChanged(index))
      fill(7.0f / (max.x - min.x), ImGui::GetColorU32(CHANGED_COLOR));

    std::string text;
    if (capturing_this)
    {
      text = m_capture_phase == CapturePhase::WaitingForNeutral ? "Release everything..." :
                                                                  "Press an input...";
    }
    else
    {
      text = expression.empty() ? "Not bound" : GetBindingText(expression);
    }
    const bool cut = AddElidedText(
        list, TITLE_FONT_SIZE, {min.x + ROW_PADDING.x + 4.0f, min.y + ROW_PADDING.y},
        ImGui::GetColorU32(expression.empty() && !capturing_this ? DIM_COLOR : TITLE_COLOR), text,
        max.x - min.x - 2.0f * ROW_PADDING.x);
    if (hovered)
    {
      list->AddRect(min, max, HOVER_COLOR, rounding, 0, 3.0f);
      if (cut)
        MenuWidgets::ItemTooltip(text.c_str());
    }

    if (!expression.empty())
    {
      ImGui::SetCursorScreenPos({max.x + ROW_GAP, row.y});
      if (MenuWidgets::IconButton("##clear", MenuWidgets::Icon::Cross, "Clear") && !capturing)
        Clear(index);
    }
    ImGui::PopStyleVar();
  }

  void Clear(size_t index)
  {
    m_model->Select(index);
    m_model->Clear();
    m_inputs.Set(index, {});
    m_status = fmt::format("{} is cleared", m_controls[index].name);
  }

  // Of the time to press an input, from 1 to 0.
  float GetCaptureTimeLeft() const
  {
    if (m_capture_phase == CapturePhase::WaitingForNeutral)
      return 1.0f;
    const std::chrono::duration<float> elapsed = Clock::now() - m_capture_phase_start;
    return std::clamp(1.0f - elapsed / std::chrono::duration<float>(DETECTION_TIMEOUT), 0.0f, 1.0f);
  }

  void DrawFooter()
  {
    const ImGuiStyle& style = ImGui::GetStyle();
    constexpr float APPLY_WIDTH = 220.0f;
    const float apply_left = ImGui::GetWindowWidth() - style.WindowPadding.x - APPLY_WIDTH;
    const size_t change_count = m_model->GetChangeCount();
    const std::string changes =
        change_count == 0 ? std::string{} :
                            fmt::format("{} change{}", change_count, change_count == 1 ? "" : "s");
    const float changes_left =
        apply_left - 2.0f * style.ItemSpacing.x - ImGui::CalcTextSize(changes.c_str()).x;

    if (BeginFooter())
    {
      std::string text;
      if (IsCapturing())
      {
        text = fmt::format("{}: {}", m_controls[m_model->GetIndex()].name,
                           m_capture_phase == CapturePhase::WaitingForNeutral ?
                               "release every button, trigger and stick" :
                               "press the input to use, or wait to keep the binding");
      }
      else if (!m_status.empty())
      {
        text = m_status;
      }
      else
      {
        text = "Trigger: select a binding, then press the input to use for it";
        if (m_scrolls)
          text += "    Thumbstick: scroll";
      }
      ImVec2 position = ImGui::GetCursorScreenPos();
      position.y += style.FramePadding.y;
      AddElidedText(
          ImGui::GetWindowDrawList(), ImGui::GetFontSize(), position,
          ImGui::GetColorU32(IsCapturing() || !m_status.empty() ? ImGuiCol_Text :
                                                                  ImGuiCol_TextDisabled),
          text, ImGui::GetWindowPos().x + changes_left - 2.0f * style.ItemSpacing.x - position.x);
      ImGui::Dummy({1.0f, ImGui::GetFontSize()});
    }

    if (!changes.empty())
    {
      ImGui::SameLine(changes_left);
      ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(CHANGED_COLOR), "%s", changes.c_str());
    }
    ImGui::SameLine(apply_left);
    ImGui::BeginDisabled(IsCapturing());
    if (ImGui::Button("Apply", {APPLY_WIDTH, 0.0f}))
      m_model->Finish();
    ImGui::EndDisabled();
  }

  const OpenXRUtilitySessionTarget m_target;
  const std::function<void(OpenXRPendingBindings)> m_publish;
  bool m_published = false;

  std::string m_title;
  std::vector<MappableControl> m_controls;
  std::vector<Tab> m_tabs;
  StagedInputs m_inputs;
  std::unique_ptr<OpenXRBindingWizardModel> m_model;

  // What the game gets, read at each frame.
  std::vector<GameStick> m_game_sticks;
  std::optional<std::vector<GameTrigger>> m_game_triggers;
  std::array<std::array<bool, 3>, 2> m_rare_buttons_seen{};
  // Whether the bindings are more than what fits.
  bool m_scrolls = false;

  CapturePhase m_capture_phase = CapturePhase::Idle;
  Clock::time_point m_capture_phase_start;
  std::unique_ptr<ciface::Core::InputDetector> m_detector;
  std::string m_status;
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
