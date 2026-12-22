// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include <fmt/format.h>
#include <imgui.h>

#include "Common/Config/Config.h"
#include "Common/IniFile.h"
#include "Common/MsgHandler.h"
#include "Common/VR/OpenXRInputState.h"
#include "Core/Config/WiimoteSettings.h"
#include "Core/HW/Wiimote.h"
#include "Core/System.h"
#include "InputCommon/ControllerEmu/ControlGroup/Attachments.h"
#include "InputCommon/ControllerInterface/ControllerInterface.h"

#include "VideoCommon/VR/OpenXRManager.h"
#include "VideoCommon/VR/VRMappingPanel.h"
#include "VideoCommon/VR/VRMenuActions.h"
#include "VideoCommon/VR/VRMenuTabs.h"
#include "VideoCommon/VR/VRMenuWidgets.h"
#include "VideoCommon/VR/VRStagedController.h"

namespace VR
{
namespace
{
// Same key the OpenXR Wii Remote override reads (Core/HW/Wiimote.cpp).
const Config::Info<bool> LEFT_HANDED{{Config::System::Main, "Android", "QuestLeftHanded"}, false};

constexpr std::array<std::pair<WiimoteSource, const char*>, 4> WIIMOTE_SOURCES{{
    {WiimoteSource::OpenXR, "VR Controllers"},
    {WiimoteSource::Emulated, "Emulated"},
    {WiimoteSource::Real, "Real Wii Remote"},
    {WiimoteSource::None, "None"},
}};

// The first Wii Remote and GameCube controller, and the hotkeys, each with what the controller
// mapper shows (MappingPanel). As everything in the menus, changes apply at once: the mapper's
// Apply is not needed, and Undo Changes is its Cancel.
class ControlsTab final : public VRMenuTab
{
public:
  const char* GetName() const override { return "Controls"; }

  bool ShowsInput() const override { return true; }
  const char* GetHint() const override
  {
    return "Trigger: select a binding, then press its new input";
  }

  void OnOpen(VRMenuContext& context) override
  {
    // Loaded again when it is shown: the desktop's windows change the controllers too.
    for (Mapping& mapping : m_mappings)
      mapping.is_current = false;
  }

  void OnClose(VRMenuContext& context) override
  {
    for (Mapping& mapping : m_mappings)
    {
      if (mapping.panel)
        mapping.panel->CancelCapture(context.manager);
    }
  }

  void Draw(VRMenuContext& context) override
  {
    // Without a game, no game tells which of the two controllers applies: both are shown.
    const bool has_wii_remote = !context.in_game || Core::System::GetInstance().IsWii();
    const float top = ImGui::GetCursorPosY();
    if (!ImGui::BeginTabBar("##controllers"))
      return;
    for (Mapping& mapping : m_mappings)
    {
      if (mapping.target.type == OpenXRUtilitySessionTargetType::WiiRemote && !has_wii_remote)
        continue;
      if (!ImGui::BeginTabItem(mapping.name))
        continue;
      DrawMapping(context, mapping, top);
      ImGui::EndTabItem();
    }
    ImGui::EndTabBar();
  }

private:
  struct Mapping
  {
    const char* name;
    OpenXRUtilitySessionTarget target;
    // Made when it is first shown.
    std::unique_ptr<MappingPanel> panel;
    bool is_current = false;
    // Of the panel's copy, as the controller has it, or will once the queued jobs ran.
    Common::IniFile::Section config;
    // Since the menu opened, or since an earlier time that it did, if changes were made then.
    bool has_changes = false;
  };

  // Takes the controller's configuration. The changes made in the menu stay marked, and can be
  // undone, until there are none when it opens.
  static void Load(Mapping& mapping)
  {
    mapping.is_current = true;
    if (!mapping.panel)
    {
      std::unique_ptr<StagedController> controller = StagedController::Create(mapping.target);
      if (!controller)
        return;
      mapping.panel = std::make_unique<MappingPanel>(std::move(controller));
    }
    else
    {
      mapping.panel->GetController().Reload();
      mapping.panel->FindProfiles();
    }
    StagedController& controller = mapping.panel->GetController();
    if (!mapping.has_changes)
      controller.MarkAsOriginal();
    mapping.config = controller.GetConfig();
    mapping.has_changes = controller.HasChanges();
  }

  // Makes the changes of the panel's copy to the controller itself, on the host thread.
  static void Apply(VRMenuContext& context, Mapping& mapping)
  {
    const StagedController& controller = mapping.panel->GetController();
    Common::IniFile::Section config = controller.GetConfig();
    mapping.has_changes = controller.HasChanges();
    context.actions.RunInBackground([target = mapping.target,
                                     before = std::exchange(mapping.config, config),
                                     after = std::move(config)](Core::System&) {
      StagedController::Apply(target, before, after);
    });
  }

  void DrawMapping(VRMenuContext& context, Mapping& mapping, float top)
  {
    if (!mapping.is_current)
      Load(mapping);
    if (!mapping.panel)
    {
      ImGui::TextDisabled("This controller is not available.");
      return;
    }

    const float bottom = ImGui::GetCursorPosY() + ImGui::GetContentRegionAvail().y;
    ImGui::BeginDisabled(mapping.panel->IsCapturing());
    if (mapping.has_changes)
      DrawUndo(context, mapping, top);
    if (mapping.target.type == OpenXRUtilitySessionTargetType::WiiRemote)
      DrawWiiRemoteOptions(context, mapping);
    ImGui::EndDisabled();

    // A game does it, for the bindings to other devices.
    if (!context.in_game)
      g_controller_interface.UpdateInput();
    const bool changed =
        mapping.panel->Draw(context.manager, Common::VR::OpenXRInputState::GetSnapshot(),
                            bottom - ImGui::GetCursorPosY());
    if (changed)
      Apply(context, mapping);
    if (std::optional<std::string> status = mapping.panel->TakeStatus())
      context.actions.SetStatus(std::move(*status));
  }

  // At the right end of the tabs' line, whose top is `top`.
  static void DrawUndo(VRMenuContext& context, Mapping& mapping, float top)
  {
    constexpr char UNDO[] = "Undo Changes";
    const ImGuiStyle& style = ImGui::GetStyle();
    StagedController& controller = mapping.panel->GetController();
    const ImVec2 content = ImGui::GetCursorPos();
    const float right = content.x + ImGui::GetContentRegionAvail().x;
    const float button_left = right - ImGui::CalcTextSize(UNDO).x - 2.0f * style.FramePadding.x;

    if (const size_t count = controller.GetChangeCount(); count > 0)
    {
      const std::string text = fmt::format("{} change{}", count, count == 1 ? "" : "s");
      ImGui::SetCursorPos(
          {button_left - style.ItemSpacing.x - ImGui::CalcTextSize(text.c_str()).x, top});
      ImGui::AlignTextToFramePadding();
      ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(MenuWidgets::CHANGED_COLOR), "%s",
                         text.c_str());
    }
    ImGui::SetCursorPos({button_left, top});
    if (ImGui::Button(UNDO))
    {
      controller.SetConfig(controller.GetOriginalConfig());
      Apply(context, mapping);
      context.actions.SetStatus(fmt::format("{}: changes undone", mapping.name));
    }
    ImGui::SetCursorPos(content);
  }

  // One line: where its input comes from, its extension, and the pointing hand.
  static void DrawWiiRemoteOptions(VRMenuContext& context, Mapping& mapping)
  {
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Source");
    MenuWidgets::ItemTooltip(
        "Where the emulated Wii Remote's input comes from. VR Controllers: their motion moves the "
        "remote and its pointer. Emulated: only the buttons mapped below.");
    ImGui::SameLine();
    DrawSource(context, ImGui::GetFontSize() * 11.5f);

    ImGui::SameLine(0.0f, 2.0f * ImGui::GetStyle().ItemSpacing.x);
    ImGui::TextUnformatted("Extension");
    ImGui::SameLine();
    DrawExtension(context, mapping, ImGui::GetFontSize() * 13.25f);

    ImGui::SameLine(0.0f, 2.0f * ImGui::GetStyle().ItemSpacing.x);
    bool left_handed = Config::Get(LEFT_HANDED);
    if (ImGui::Checkbox("Left-Handed", &left_handed))
      Config::SetBaseOrCurrent(LEFT_HANDED, left_handed);
    MenuWidgets::ItemTooltip("Point with the left controller; the Nunchuk follows the right one.");
  }

  static void DrawSource(VRMenuContext& context, float width)
  {
    const WiimoteSource current = Config::Get(Config::GetInfoForWiimoteSource(0));
    const auto selected =
        std::ranges::find(WIIMOTE_SOURCES, current, &decltype(WIIMOTE_SOURCES)::value_type::first);
    ImGui::SetNextItemWidth(width);
    if (!ImGui::BeginCombo("##source", selected != WIIMOTE_SOURCES.end() ? selected->second : "?",
                           ImGuiComboFlags_HeightLargest))
    {
      return;
    }
    for (const auto& [source, name] : WIIMOTE_SOURCES)
    {
#ifdef ANDROID
      if (source == WiimoteSource::Real)
        continue;
#endif
      if (!ImGui::Selectable(name, source == current) || source == current)
        continue;
      // Changing the source reconnects the remote, which synchronizes with the CPU thread.
      context.actions.Run({}, [source, name](Core::System&) {
        Config::SetBaseOrCurrent(Config::GetInfoForWiimoteSource(0), source);
        return fmt::format("Wii Remote 1: {}", name);
      });
    }
    ImGui::EndCombo();
  }

  static void DrawExtension(VRMenuContext& context, Mapping& mapping, float width)
  {
    StagedController& controller = mapping.panel->GetController();
    const auto& extensions = controller.GetExtensions()->GetAttachmentList();
    const u32 current = controller.GetExtensions()->GetSelectedAttachment();
    const auto get_name = [&](size_t index) {
      return Common::GetStringT(extensions[index]->GetDisplayName().c_str());
    };
    ImGui::SetNextItemWidth(width);
    if (!ImGui::BeginCombo("##extension", get_name(current).c_str(), ImGuiComboFlags_HeightLargest))
      return;
    for (u32 i = 0; i < extensions.size(); ++i)
    {
      if (!ImGui::Selectable(get_name(i).c_str(), i == current) || i == current)
        continue;
      controller.SelectExtension(i);
      Apply(context, mapping);
      context.actions.SetStatus(fmt::format("Wii Remote 1 extension: {}", get_name(i)));
    }
    ImGui::EndCombo();
  }

  std::array<Mapping, 3> m_mappings{{
      {.name = "Wii Remote 1", .target = {OpenXRUtilitySessionTargetType::WiiRemote, 0}},
      {.name = "GameCube Controller 1",
       .target = {OpenXRUtilitySessionTargetType::GameCubeController, 0}},
      {.name = "Hotkeys", .target = {OpenXRUtilitySessionTargetType::Hotkeys, 0}},
  }};
};
}  // namespace

std::unique_ptr<VRMenuTab> CreateControlsTab()
{
  return std::make_unique<ControlsTab>();
}
}  // namespace VR
