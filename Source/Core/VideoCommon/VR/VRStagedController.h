// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#ifdef ENABLE_VR

#include <atomic>
#include <cstddef>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "Common/CommonTypes.h"
#include "Common/HookableEvent.h"
#include "Common/IniFile.h"
#include "VideoCommon/VR/OpenXRUtilitySession.h"

class ControlReference;
class InputConfig;
namespace ControllerEmu
{
class Attachments;
class ControlGroup;
class ControlGroupContainer;
class EmulatedController;
}  // namespace ControllerEmu

namespace VR
{
// The VR controllers, as ControllerInterface names them.
constexpr char OPENXR_DEVICE[] = "OpenXR/0/OpenXR Controller";

// A copy of an emulated controller (or of the hotkeys) for a panel in the headset, which changes
// it and shows what its controls read. The controller itself gets the changes when the owner says
// so: from GetConfig(), or by Apply(). A game can run meanwhile: nothing here disturbs it.
class StagedController
{
public:
  struct Control
  {
    std::string name;
    ControlReference* reference = nullptr;
    std::string expression;
    std::string original_expression;
    // What it reads, 1 when fully pressed.
    float value = 0.0f;

    bool IsChanged() const { return expression != original_expression; }
  };
  struct Group
  {
    std::string name;
    size_t first_control = 0;
    size_t control_count = 0;
  };
  // The hotkeys are too many for one page. The others have one tab without a name.
  struct Tab
  {
    const char* name = "";
    std::vector<Group> groups;
  };

  // Null if there is no such controller.
  static std::unique_ptr<StagedController> Create(OpenXRUtilitySessionTarget target);
  ~StagedController();

  StagedController(const StagedController&) = delete;
  StagedController& operator=(const StagedController&) = delete;

  // Host thread. Makes the changes from `before` to `after` to the controller itself, and saves
  // them.
  static void Apply(OpenXRUtilitySessionTarget target, const Common::IniFile::Section& before,
                    const Common::IniFile::Section& after);

  // Takes the controller's current configuration.
  void Reload();
  // At each frame, on the thread that uses this: what the controls read. See OpenXRInputPreview.
  void Update();

  const OpenXRUtilitySessionTarget& GetTarget() const { return m_target; }
  const InputConfig& GetInputConfig() const { return *m_input_config; }
  // Such as "Wii Remote 1 with Nunchuk".
  const std::string& GetTitle() const { return m_title; }
  // Those to bind, with the selected extension's.
  const std::vector<Control>& GetControls() const { return m_controls; }
  const std::vector<Tab>& GetTabs() const { return m_tabs; }

  std::string GetDefaultDevice() const;
  void SetDefaultDevice(const std::string& device);
  // Binds what an InputDetector found to a control. Returns the expression.
  void SetExpression(size_t index, const std::string& expression);
  bool LoadProfile(const std::string& path);
  bool SaveProfile(const std::string& path) const;
  // The extensions of the Wii Remote. Null for the others.
  const ControllerEmu::Attachments* GetExtensions() const { return m_extensions; }
  void SelectExtension(u32 index);

  // With all that has no control on the panel, such as the dead zones.
  Common::IniFile::Section GetConfig() const;
  void SetConfig(Common::IniFile::Section config);

  // The changes are counted from the configuration at the last MarkAsOriginal(), at first from the
  // one it was created with.
  void MarkAsOriginal();
  const Common::IniFile::Section& GetOriginalConfig() const { return m_original_config; }
  bool HasChanges() const;
  // Of the controls that GetControls() has.
  size_t GetChangeCount() const;

private:
  StagedController(OpenXRUtilitySessionTarget target, InputConfig* input_config,
                   std::unique_ptr<ControllerEmu::EmulatedController> copy);

  void UpdateReferences();
  void RememberExpressions(const ControllerEmu::ControlGroupContainer& container);
  void FindControls();
  void AddHotkeyGroup(int index);
  void AddExtension();
  void AddGroups(const ControllerEmu::ControlGroupContainer& container, std::string_view prefix);
  void AddGroup(const ControllerEmu::ControlGroup& group, std::string name, Tab* tab);

  const OpenXRUtilitySessionTarget m_target;
  InputConfig* const m_input_config;
  const std::unique_ptr<ControllerEmu::EmulatedController> m_controller;
  ControllerEmu::Attachments* m_extensions = nullptr;

  std::string m_title;
  std::vector<Control> m_controls;
  std::vector<Tab> m_tabs;

  Common::IniFile::Section m_original_config;
  // With those of every extension: another one may be selected.
  std::map<const ControlReference*, std::string> m_original_expressions;

  std::atomic<bool> m_devices_changed{false};
  Common::EventHook m_devices_changed_hook;
};
}  // namespace VR

#endif  // ENABLE_VR
