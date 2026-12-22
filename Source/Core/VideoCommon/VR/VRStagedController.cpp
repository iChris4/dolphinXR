// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoCommon/VR/VRStagedController.h"

#ifdef ENABLE_VR

#include <algorithm>
#include <utility>

#include <fmt/format.h>

#include "Common/MsgHandler.h"
#include "Common/ScopeGuard.h"
#include "Core/HW/GCPad.h"
#include "Core/HW/GCPadEmu.h"
#include "Core/HW/Wiimote.h"
#include "Core/HW/WiimoteEmu/WiimoteEmu.h"
#include "Core/HotkeyManager.h"
#include "InputCommon/ControlReference/ControlReference.h"
#include "InputCommon/ControllerEmu/Control/Control.h"
#include "InputCommon/ControllerEmu/ControlGroup/Attachments.h"
#include "InputCommon/ControllerEmu/ControllerEmu.h"
#include "InputCommon/ControllerInterface/ControllerInterface.h"
#include "InputCommon/InputConfig.h"
#include "VideoCommon/VR/VRControllerProfiles.h"
#include "VideoCommon/VR/VRMappingModel.h"

namespace VR
{
namespace
{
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

InputConfig* GetInputConfig(OpenXRUtilitySessionTargetType type)
{
  switch (type)
  {
  case OpenXRUtilitySessionTargetType::WiiRemote:
    return Wiimote::GetConfig();
  case OpenXRUtilitySessionTargetType::GameCubeController:
    return Pad::GetConfig();
  case OpenXRUtilitySessionTargetType::Hotkeys:
    return HotkeyManagerEmu::GetConfig();
  }
  return nullptr;
}

// The controller itself. Null if there is no such one.
ControllerEmu::EmulatedController* FindController(OpenXRUtilitySessionTarget target)
{
  InputConfig* const config = GetInputConfig(target.type);
  if (!config || target.port < 0 || target.port >= config->GetControllerCount())
    return nullptr;
  return config->GetController(target.port);
}

std::unique_ptr<ControllerEmu::EmulatedController> MakeController(OpenXRUtilitySessionTarget target)
{
  switch (target.type)
  {
  case OpenXRUtilitySessionTargetType::WiiRemote:
    return std::make_unique<WiimoteEmu::Wiimote>(target.port);
  case OpenXRUtilitySessionTargetType::GameCubeController:
    return std::make_unique<GCPad>(target.port);
  case OpenXRUtilitySessionTargetType::Hotkeys:
    return std::make_unique<HotkeyManager>();
  }
  return nullptr;
}
}  // namespace

std::unique_ptr<StagedController> StagedController::Create(OpenXRUtilitySessionTarget target)
{
  if (!FindController(target))
    return nullptr;
  std::unique_ptr<StagedController> controller(
      new StagedController(target, VR::GetInputConfig(target.type), MakeController(target)));
  controller->Reload();
  controller->MarkAsOriginal();
  return controller;
}

StagedController::StagedController(OpenXRUtilitySessionTarget target, InputConfig* input_config,
                                   std::unique_ptr<ControllerEmu::EmulatedController> copy)
    : m_target(target), m_input_config(input_config), m_controller(std::move(copy))
{
  const auto extensions = std::ranges::find_if(m_controller->groups, [](const auto& group) {
    return group->type == ControllerEmu::GroupType::Attachments;
  });
  if (extensions != m_controller->groups.end())
    m_extensions = static_cast<ControllerEmu::Attachments*>(extensions->get());
  m_devices_changed_hook = g_controller_interface.RegisterDevicesChangedCallback(
      [this] { m_devices_changed.store(true, std::memory_order_relaxed); });
}

StagedController::~StagedController() = default;

void StagedController::Apply(OpenXRUtilitySessionTarget target,
                             const Common::IniFile::Section& before,
                             const Common::IniFile::Section& after)
{
  ControllerEmu::EmulatedController* const controller = FindController(target);
  if (!controller)
    return;
  Common::IniFile::Section config;
  controller->SaveConfig(&config);
  MergeConfigChanges(before, after, &config);
  controller->LoadConfig(&config);
  controller->UpdateReferences(g_controller_interface);
  controller->GetConfig()->GenerateControllerTextures();
  controller->GetConfig()->SaveConfig();
}

void StagedController::Reload()
{
  if (ControllerEmu::EmulatedController* const controller = FindController(m_target))
  {
    Common::IniFile::Section config;
    controller->SaveConfig(&config);
    SetConfig(std::move(config));
  }
}

void StagedController::UpdateReferences()
{
  m_controller->UpdateReferences(g_controller_interface);
}

void StagedController::Update()
{
  if (m_devices_changed.exchange(false, std::memory_order_relaxed))
    UpdateReferences();

  const auto lock = ControllerEmu::EmulatedController::GetStateLock();
  // This can be the CPU thread (single core), whose gate is closed while Dolphin's window has no
  // focus.
  const Common::ScopeGuard gate_guard(
      [gate = ControlReference::GetInputGate()] { ControlReference::SetInputGate(gate); });
  ControlReference::SetInputGate(true);
  for (Control& control : m_controls)
    control.value = static_cast<float>(control.reference->State(0.0));
}

std::string StagedController::GetDefaultDevice() const
{
  return m_controller->GetDefaultDevice().ToString();
}

void StagedController::SetDefaultDevice(const std::string& device)
{
  m_controller->SetDefaultDevice(device);
  UpdateReferences();
}

void StagedController::SetExpression(size_t index, const std::string& expression)
{
  Control& control = m_controls[index];
  control.expression = expression;
  const auto lock = ControllerEmu::EmulatedController::GetStateLock();
  control.reference->SetExpression(expression);
  m_controller->UpdateSingleControlReference(g_controller_interface, control.reference);
}

bool StagedController::LoadProfile(const std::string& path)
{
  if (!LoadControllerProfile(path, m_controller.get()))
    return false;
  UpdateReferences();
  FindControls();
  return true;
}

bool StagedController::SaveProfile(const std::string& path) const
{
  return SaveControllerProfile(path, m_controller.get());
}

void StagedController::SelectExtension(u32 index)
{
  m_extensions->SetSelectedAttachment(index);
  FindControls();
}

Common::IniFile::Section StagedController::GetConfig() const
{
  Common::IniFile::Section config;
  m_controller->SaveConfig(&config);
  return config;
}

void StagedController::SetConfig(Common::IniFile::Section config)
{
  m_controller->LoadConfig(&config);
  UpdateReferences();
  FindControls();
}

void StagedController::MarkAsOriginal()
{
  m_original_config = GetConfig();
  RememberExpressions(*m_controller);
  for (Control& control : m_controls)
    control.original_expression = control.expression;
}

void StagedController::RememberExpressions(const ControllerEmu::ControlGroupContainer& container)
{
  for (const auto& group : container.groups)
  {
    for (const auto& control : group->controls)
      m_original_expressions[control->control_ref.get()] = control->control_ref->GetExpression();
    if (group->type != ControllerEmu::GroupType::Attachments)
      continue;
    for (const auto& attachment :
         static_cast<const ControllerEmu::Attachments&>(*group).GetAttachmentList())
    {
      RememberExpressions(*attachment);
    }
  }
}

bool StagedController::HasChanges() const
{
  return GetConfig().GetValues() != m_original_config.GetValues();
}

size_t StagedController::GetChangeCount() const
{
  return static_cast<size_t>(std::ranges::count_if(m_controls, &Control::IsChanged));
}

void StagedController::FindControls()
{
  m_controls.clear();
  m_tabs.clear();
  switch (m_target.type)
  {
  case OpenXRUtilitySessionTargetType::WiiRemote:
    m_title = fmt::format("Wii Remote {}", m_target.port + 1);
    m_tabs.emplace_back();
    AddGroups(*m_controller, {});
    AddExtension();
    break;
  case OpenXRUtilitySessionTargetType::GameCubeController:
    m_title = fmt::format("GameCube Controller {}", m_target.port + 1);
    m_tabs.emplace_back();
    AddGroups(*m_controller, {});
    break;
  case OpenXRUtilitySessionTargetType::Hotkeys:
    m_title = "Hotkeys";
    for (int i = 0; i < NUM_HOTKEY_GROUPS; ++i)
      AddHotkeyGroup(i);
    break;
  }
}

void StagedController::AddHotkeyGroup(int index)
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
      static_cast<const HotkeyManager&>(*m_controller)
          .GetHotkeyGroup(static_cast<HotkeyGroup>(index));
  AddGroup(*group, name.empty() ? Common::GetStringT(group->ui_name.c_str()) : name, &*tab);
}

void StagedController::AddExtension()
{
  const auto& list = m_extensions->GetAttachmentList();
  const u32 selected = m_extensions->GetSelectedAttachment();
  if (selected >= list.size())
    return;
  const std::string name = Common::GetStringT(list[selected]->GetDisplayName().c_str());
  const size_t previous_count = m_controls.size();
  AddGroups(*list[selected], name);
  if (m_controls.size() != previous_count)
    m_title += fmt::format(" with {}", name);
}

void StagedController::AddGroups(const ControllerEmu::ControlGroupContainer& container,
                                 std::string_view prefix)
{
  for (const auto& group : container.groups)
  {
    const std::string name = Common::GetStringT(group->ui_name.c_str());
    AddGroup(*group, prefix.empty() ? name : fmt::format("{} - {}", prefix, name), &m_tabs.front());
  }
}

void StagedController::AddGroup(const ControllerEmu::ControlGroup& group, std::string name,
                                Tab* tab)
{
  if (!IsMappableGroup(group.type))
    return;
  const size_t first = m_controls.size();
  for (const auto& control : group.controls)
  {
    ControlReference* const reference = control->control_ref.get();
    if (!reference->IsInput())
      continue;
    m_controls.push_back({.name = Common::GetStringT(control->ui_name.c_str()),
                          .reference = reference,
                          .expression = reference->GetExpression(),
                          .original_expression = m_original_expressions[reference]});
  }
  if (m_controls.size() != first)
    tab->groups.push_back({std::move(name), first, m_controls.size() - first});
}
}  // namespace VR

#endif  // ENABLE_VR
