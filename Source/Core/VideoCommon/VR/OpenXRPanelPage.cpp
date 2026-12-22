// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoCommon/VR/OpenXRPanelPage.h"

#ifdef ENABLE_VR

#include <algorithm>
#include <optional>

#include "Common/Config/Config.h"
#include "Common/Timer.h"
#include "Core/Config/GraphicsSettings.h"
#include "VideoCommon/VR/OpenXRManager.h"
#include "VideoCommon/VR/VRMenuWidgets.h"
#include "VideoCommon/VR/VRPanelMath.h"

namespace VR
{
namespace
{
// A little farther and wider than the in-game menu, whose text is as big to the eye.
constexpr float PANEL_WIDTH_METERS = 2.2f;
constexpr float PANEL_DISTANCE_METERS = 1.8f;
constexpr float PANEL_VERTICAL_OFFSET_METERS = -0.1f;
}  // namespace

OpenXRPanelPage::OpenXRPanelPage(u32 max_pictures) : m_max_pictures(max_pictures)
{
}

OpenXRUtilityPage::ImageDesc OpenXRPanelPage::GetImage() const
{
  return {.canvas_width = CANVAS_WIDTH,
          .width = m_panel.GetImageWidth(),
          .height = CANVAS_HEIGHT,
          .clear_color = {0.0f, 0.0f, 0.0f, 0.0f},
          .font_size = MenuWidgets::FONT_SIZE,
          .raw_colors = true,
          .max_pictures = m_max_pictures};
}

void OpenXRPanelPage::SetStyle(ImGuiStyle* style)
{
  MenuWidgets::SetStyle(style);
  // A laser pointer wobbles: be generous before a press turns into a drag.
  ImGui::GetIO().MouseDragThreshold = 12.0f;
}

void OpenXRPanelPage::Update(const Frame& frame)
{
  if (!m_manager)
  {
    m_manager = &frame.manager;
    m_manager->KeepMenuOpen();
  }
  m_manager->SetMenuTriggersOnly(m_shows_input);
  m_manager->SetPanelPassthrough(Config::Get(Config::GFX_VR_FLAT_SCREEN_PASSTHROUGH));

  const u64 now_us = Common::Timer::NowUs();
  ImGui::GetIO().DeltaTime =
      m_last_frame_us == 0 ?
          1.0f / 60.0f :
          std::clamp(static_cast<float>(now_us - m_last_frame_us) / 1e6f, 1.0f / 240.0f, 0.25f);
  m_last_frame_us = now_us;

  UpdatePanel(frame);

  m_snapshot = Common::VR::OpenXRInputState::GetSnapshot();
  UpdatePlacement();
  // The counts of presses start again when the input does.
  if (!m_snapshot.menu.open || m_snapshot.menu.open_serial != m_open_serial)
  {
    m_open_serial = m_snapshot.menu.open_serial;
    m_panel.EndDrag();
    m_panel.ResetInput(m_snapshot, m_panel.GetActiveHand());
  }
  m_panel.UpdateLasers(*m_manager, m_snapshot);
  m_panel.FeedMouse(*m_manager, m_snapshot);
}

void OpenXRPanelPage::UpdatePlacement()
{
  const auto& views = m_manager->GetEyeViews();
  const std::optional<PanelMath::YawAnchor> head =
      PanelMath::HeadYawAnchor(views[0].pose, views[1].pose);
  // Not tracked yet.
  if (!head)
    return;

  // A click of a thumbstick brings the panel back, wherever it is.
  bool recenter = false;
  for (size_t hand = 0; hand < m_thumbstick_held.size(); ++hand)
  {
    const bool held = m_snapshot.controllers[hand].thumbstick_button;
    recenter |= held && !m_thumbstick_held[hand] && !m_snapshot.menu.binding_capture;
    m_thumbstick_held[hand] = held;
  }
  if (recenter && !m_shows_input)
    m_manager->RequestRecenter();

  m_used |= m_panel.GetHandleState() != PanelHandle::State::Idle ||
            ImGui::IsMousePosValid(&ImGui::GetIO().MousePos);
  if (m_panel.TakeRecenter(*m_manager) || !m_placed ||
      (!m_used && PanelMath::IsAstray(*head, m_panel.GetPose().position, PANEL_DISTANCE_METERS)))
  {
    m_panel.Place(*m_manager, PANEL_WIDTH_METERS, PANEL_DISTANCE_METERS,
                  PANEL_VERTICAL_OFFSET_METERS);
    m_placed = true;
  }
}

void OpenXRPanelPage::Draw(const Frame&)
{
  ImGui::SetNextWindowPos({0.0f, 0.0f});
  ImGui::SetNextWindowSize({static_cast<float>(CANVAS_WIDTH), static_cast<float>(CANVAS_HEIGHT)});
  constexpr ImGuiWindowFlags window_flags =
      ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
      ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus |
      ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoNav;
  if (ImGui::Begin("##panel", nullptr, window_flags))
    DrawPanel();
  ImGui::End();

  m_panel.DrawOverlay();
  if (ImGui::IsMouseClicked(ImGuiMouseButton_Left) && ImGui::IsAnyItemHovered())
    Common::VR::OpenXRInputState::PulseHaptic(m_panel.GetActiveHand(), 0.3f, 15'000'000);
}

bool OpenXRPanelPage::DrawHeader(const char* title, const char* subtitle, const char* close_label)
{
  ImGui::PushFont(nullptr, MenuWidgets::FONT_SIZE * 1.3f);
  ImGui::AlignTextToFramePadding();
  ImGui::TextUnformatted(title);
  ImGui::PopFont();
  if (subtitle[0] != '\0')
  {
    ImGui::SameLine();
    ImGui::AlignTextToFramePadding();
    ImGui::TextDisabled("%s", subtitle);
  }

  const ImGuiStyle& style = ImGui::GetStyle();
  const float recenter_width = ImGui::CalcTextSize("Recenter").x + style.FramePadding.x * 2.0f;
  const float close_width = ImGui::CalcTextSize(close_label).x + style.FramePadding.x * 2.0f;
  ImGui::SameLine(ImGui::GetWindowWidth() - style.WindowPadding.x - recenter_width - close_width -
                  style.ItemSpacing.x);
  if (ImGui::Button("Recenter"))
    m_manager->RequestRecenter();
  ImGui::SameLine();
  return ImGui::Button(close_label);
}

float OpenXRPanelPage::GetFooterHeight()
{
  return ImGui::GetFrameHeightWithSpacing() + ImGui::GetStyle().ItemSpacing.y;
}

bool OpenXRPanelPage::BeginFooter()
{
  ImGui::SetCursorPosY(ImGui::GetWindowHeight() - ImGui::GetStyle().WindowPadding.y -
                       ImGui::GetFrameHeight());
  ImGui::AlignTextToFramePadding();
  if (m_panel.GetHandleState() == PanelHandle::State::Idle)
    return true;
  ImGui::TextDisabled("Hold the trigger to move the panel    Thumbstick: farther / nearer");
  return false;
}

void OpenXRPanelPage::AddLayers(const Frame& frame,
                                std::vector<XrCompositionLayerBaseHeader*>* layers)
{
  if (!m_placed)
    return;
  m_quad = {XR_TYPE_COMPOSITION_LAYER_QUAD};
  // ImGui's image has premultiplied alpha.
  m_quad.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
  m_quad.space = frame.manager.GetReferenceSpace();
  m_quad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
  m_quad.subImage.swapchain = frame.swapchain;
  m_quad.subImage.imageRect.extent = {static_cast<int32_t>(CANVAS_WIDTH),
                                      static_cast<int32_t>(CANVAS_HEIGHT)};
  m_quad.pose = m_panel.GetPose();
  m_quad.size = m_panel.GetSize();
  layers->push_back(reinterpret_cast<XrCompositionLayerBaseHeader*>(&m_quad));

  m_handle = m_panel.MakeHandleLayer(frame.manager, frame.swapchain);
  layers->push_back(reinterpret_cast<XrCompositionLayerBaseHeader*>(&m_handle));

  const uint32_t beam_count = m_panel.MakeBeamLayers(frame.manager, m_snapshot, frame.swapchain,
                                                     std::nullopt, 0.0f, &m_beams);
  for (uint32_t i = 0; i < beam_count; ++i)
    layers->push_back(reinterpret_cast<XrCompositionLayerBaseHeader*>(&m_beams[i]));
}
}  // namespace VR

#endif  // ENABLE_VR
