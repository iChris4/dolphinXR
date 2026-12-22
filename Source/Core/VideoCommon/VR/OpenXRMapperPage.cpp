// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoCommon/VR/OpenXRMapperPage.h"

#ifdef ENABLE_VR

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include <fmt/format.h>
#include <imgui.h>

#include "InputCommon/ControllerInterface/ControllerInterface.h"
#include "VideoCommon/VR/OpenXRManager.h"
#include "VideoCommon/VR/OpenXRPanelPage.h"
#include "VideoCommon/VR/VRMappingPanel.h"
#include "VideoCommon/VR/VRMenuWidgets.h"
#include "VideoCommon/VR/VRStagedController.h"

namespace VR
{
namespace
{
class MapperPage final : public OpenXRPanelPage
{
public:
  MapperPage(OpenXRUtilitySessionTarget target, std::function<void(OpenXRPendingBindings)> publish)
      : m_target(target), m_publish(std::move(publish))
  {
    SetShowsInput(true);
  }

  bool Initialize(std::string* error) override
  {
    std::unique_ptr<StagedController> controller = StagedController::Create(m_target);
    if (!controller)
    {
      *error = "the selected controller does not exist";
      return false;
    }
    // The mapper is for the VR controllers.
    controller->SetDefaultDevice(OPENXR_DEVICE);
    controller->MarkAsOriginal();
    m_panel = std::make_unique<MappingPanel>(std::move(controller));
    return true;
  }

  Result GetResult() const override { return m_result; }

private:
  void DrawPanel() override
  {
    // No game does it.
    g_controller_interface.UpdateInput();

    ImGui::BeginDisabled(m_panel->IsCapturing());
    if (DrawHeader("Controller Mapper", m_panel->GetController().GetTitle().c_str(), "Cancel"))
      m_result = Result::Closed;
    ImGui::EndDisabled();

    const bool changed = m_panel->Draw(*GetManager(), GetInput(),
                                       ImGui::GetContentRegionAvail().y - GetFooterHeight());
    if (changed)
      m_has_changes = m_panel->GetController().HasChanges();
    if (std::optional<std::string> status = m_panel->TakeStatus())
    {
      m_status = std::move(*status);
      if (changed && m_has_changes)
        m_status += " (not applied yet)";
    }
    DrawFooter();
  }

  void DrawFooter()
  {
    const ImGuiStyle& style = ImGui::GetStyle();
    constexpr float APPLY_WIDTH = 220.0f;
    const float apply_left = ImGui::GetWindowWidth() - style.WindowPadding.x - APPLY_WIDTH;
    std::string changes;
    if (const size_t count = m_panel->GetController().GetChangeCount(); count > 0)
      changes = fmt::format("{} change{}", count, count == 1 ? "" : "s");
    else if (m_has_changes)
      changes = "Changed";
    const float changes_left =
        apply_left - 2.0f * style.ItemSpacing.x - ImGui::CalcTextSize(changes.c_str()).x;

    if (BeginFooter())
    {
      std::string text = m_status;
      if (text.empty())
      {
        text = "Trigger: select a binding, then press the input to use for it";
        if (m_panel->Scrolls())
          text += "    Thumbstick: scroll";
      }
      ImVec2 position = ImGui::GetCursorScreenPos();
      position.y += style.FramePadding.y;
      MenuWidgets::AddElidedText(
          ImGui::GetWindowDrawList(), ImGui::GetFontSize(), position,
          ImGui::GetColorU32(m_status.empty() ? ImGuiCol_TextDisabled : ImGuiCol_Text), text,
          ImGui::GetWindowPos().x + changes_left - 2.0f * style.ItemSpacing.x - position.x);
      ImGui::Dummy({1.0f, ImGui::GetFontSize()});
    }

    if (!changes.empty())
    {
      ImGui::SameLine(changes_left);
      ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(MenuWidgets::CHANGED_COLOR), "%s",
                         changes.c_str());
    }
    ImGui::SameLine(apply_left);
    ImGui::BeginDisabled(m_panel->IsCapturing());
    if (ImGui::Button("Apply", {APPLY_WIDTH, 0.0f}) && m_result == Result::Running)
    {
      m_publish({.target = m_target, .config = m_panel->GetController().GetConfig()});
      m_result = Result::ApplyPending;
    }
    ImGui::EndDisabled();
  }

  const OpenXRUtilitySessionTarget m_target;
  const std::function<void(OpenXRPendingBindings)> m_publish;
  std::unique_ptr<MappingPanel> m_panel;
  // Of what Apply saves, with what the panel does not show: a profile has dead zones and the like.
  bool m_has_changes = false;
  std::string m_status;
  Result m_result = Result::Running;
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
