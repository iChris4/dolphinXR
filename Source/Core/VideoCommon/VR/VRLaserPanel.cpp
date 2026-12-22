// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoCommon/VR/VRLaserPanel.h"

#include <cfloat>

#include "VideoCommon/VR/OpenXRManager.h"

namespace VR
{
namespace
{
constexpr std::array<ImU32, 2> POINTER_COLORS{IM_COL32(255, 170, 35, 255),
                                              IM_COL32(35, 210, 255, 255)};
}  // namespace

XrVector3f GetHeadCenter(const OpenXRManager& manager)
{
  const auto& views = manager.GetEyeViews();
  return {0.5f * (views[0].pose.position.x + views[1].pose.position.x),
          0.5f * (views[0].pose.position.y + views[1].pose.position.y),
          0.5f * (views[0].pose.position.z + views[1].pose.position.z)};
}

LaserPanel::LaserPanel(u32 canvas_width, u32 canvas_height)
    : m_canvas_width(canvas_width), m_canvas_height(canvas_height)
{
}

void LaserPanel::Place(const OpenXRManager& manager, float width, float distance,
                       float vertical_offset)
{
  const auto& views = manager.GetEyeViews();
  m_anchor =
      PanelMath::HeadYawAnchor(views[0].pose, views[1].pose).value_or(PanelMath::YawAnchor{});
  m_recenter_generation = manager.GetRecenterGeneration();
  const float aspect = static_cast<float>(m_canvas_height) / static_cast<float>(m_canvas_width);

  if (m_placement)
  {
    m_pose = PanelMath::FromAnchorFrame(m_anchor, m_placement->pose);
    m_size = {m_placement->width, m_placement->width * aspect};
    return;
  }

  m_pose = PanelMath::PoseInFront(m_anchor, distance, vertical_offset);
  m_size = {width, width * aspect};
}

bool LaserPanel::TakeRecenter(const OpenXRManager& manager)
{
  if (manager.GetRecenterGeneration() == m_recenter_generation)
    return false;
  m_drag.reset();
  m_placement.reset();
  return true;
}

void LaserPanel::ResetInput(const Common::VR::OpenXRInputSnapshot& snapshot, size_t active_hand)
{
  m_seen_presses = snapshot.menu.select_presses;
  m_seen_releases = snapshot.menu.select_releases;
  m_seen_wheel = snapshot.menu.wheel_steps;
  m_active_hand = active_hand;
  m_reset_mouse = true;
}

void LaserPanel::UpdateLasers(const OpenXRManager& manager,
                              const Common::VR::OpenXRInputSnapshot& snapshot)
{
  ImGuiIO& io = ImGui::GetIO();
  if (m_reset_mouse)
  {
    if (m_mouse_down)
      io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
    m_mouse_down = false;
    m_reset_mouse = false;
  }

  UpdateDrag(manager, snapshot);

  // Where each controller's pointer ray meets the panel, in canvas pixels, or the grab bar.
  for (size_t hand = 0; hand < m_hit.size(); ++hand)
  {
    m_hit[hand] = false;
    m_bar_hit[hand] = false;
    const Common::VR::OpenXRControllerState& controller = snapshot.controllers[hand];
    if (!controller.connected || !controller.pointer_pose.valid)
      continue;
    const std::optional<PanelMath::QuadHit> hit =
        PanelMath::IntersectRayQuad(PanelMath::ToXrPose(controller.pointer_pose), m_pose);
    if (!hit || hit->plane_distance <= 0.0f)
      continue;
    m_hit_length[hand] =
        Laser::GetHitLength(PanelMath::ToXrPose(controller.pointer_pose), m_pose, *hit);
    const float u = hit->x / m_size.width + 0.5f;
    const float v = 0.5f - hit->y / m_size.height;
    if (u >= 0.0f && u <= 1.0f && v >= 0.0f && v <= 1.0f)
    {
      m_hit[hand] = true;
      m_hit_position[hand] = {u * m_canvas_width, v * m_canvas_height};
    }
    else if (PanelHandle::IsOnBar(*hit, m_size))
    {
      m_bar_hit[hand] = true;
      m_bar_hit_point[hand] = *hit;
    }
  }

  BeginDrag(manager, snapshot);
}

void LaserPanel::FeedMouse(OpenXRManager& manager, const Common::VR::OpenXRInputSnapshot& snapshot)
{
  ImGuiIO& io = ImGui::GetIO();
  const Common::VR::OpenXRMenuInput& menu = snapshot.menu;

  // While a binding is captured the controller buttons are not menu input.
  if (menu.binding_capture)
  {
    if (m_mouse_down)
      io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
    m_mouse_down = false;
    m_seen_presses = menu.select_presses;
    m_seen_releases = menu.select_releases;
  }

  // The cursor follows the hand that clicked last; while idle it moves to whichever hand
  // points at the panel.
  const size_t other_hand = 1 - m_active_hand;
  if (menu.select_presses[other_hand] != m_seen_presses[other_hand])
  {
    if (m_mouse_down)
    {
      io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
      m_mouse_down = false;
    }
    m_seen_presses[m_active_hand] = menu.select_presses[m_active_hand];
    m_seen_releases[m_active_hand] = menu.select_releases[m_active_hand];
    m_active_hand = other_hand;
  }
  else if (!m_mouse_down && !m_hit[m_active_hand] && m_hit[other_hand])
  {
    m_active_hand = other_hand;
  }

  if (m_hit[m_active_hand])
  {
    io.AddMousePosEvent(m_hit_position[m_active_hand].x, m_hit_position[m_active_hand].y);
  }
  else if (!m_mouse_down)
  {
    // Debug hook (Android adb), used while no controller points at the panel.
    const OpenXRManager::MenuDebugPointer debug_pointer = manager.TakeMenuDebugPointer();
    if (debug_pointer.active)
    {
      io.AddMousePosEvent(debug_pointer.u * m_canvas_width, debug_pointer.v * m_canvas_height);
      if (debug_pointer.click)
      {
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
      }
    }
    else
    {
      io.AddMousePosEvent(-FLT_MAX, -FLT_MAX);
    }
  }
  // While a drag is held off the panel, the cursor stays at its last position.

  // Replay the active hand's presses and releases since the last frame in order, so a click
  // shorter than one frame still registers (ImGui trickles queued events across frames).
  const size_t hand = m_active_hand;
  uint32_t presses = menu.select_presses[hand] - m_seen_presses[hand];
  uint32_t releases = menu.select_releases[hand] - m_seen_releases[hand];
  if (m_mouse_down && releases > 0)
  {
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
    m_mouse_down = false;
    --releases;
  }
  while (presses > 0)
  {
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
    m_mouse_down = true;
    --presses;
    if (releases > 0)
    {
      io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
      m_mouse_down = false;
      --releases;
    }
  }
  m_seen_presses = menu.select_presses;
  m_seen_releases = menu.select_releases;

  float wheel = 0.0f;
  for (size_t i = 0; i < m_seen_wheel.size(); ++i)
  {
    wheel += menu.wheel_steps[i] - m_seen_wheel[i];
    m_seen_wheel[i] = menu.wheel_steps[i];
  }
  if (wheel != 0.0f)
    io.AddMouseWheelEvent(0.0f, wheel);
}

void LaserPanel::UpdateDrag(const OpenXRManager& manager,
                            const Common::VR::OpenXRInputSnapshot& snapshot)
{
  if (!m_drag)
    return;
  const size_t hand = m_drag_hand;
  const Common::VR::OpenXRMenuInput& menu = snapshot.menu;
  const Common::VR::OpenXRControllerState& controller = snapshot.controllers[hand];
  m_seen_presses[hand] = menu.select_presses[hand];
  m_seen_releases[hand] = menu.select_releases[hand];
  const float push_steps = menu.wheel_steps[hand] - m_seen_wheel[hand];
  m_seen_wheel[hand] = menu.wheel_steps[hand];

  // Presses and releases alternate, so the button is held while they differ.
  const bool held = menu.select_presses[hand] != menu.select_releases[hand];
  if (!held || !controller.connected || !controller.pointer_pose.valid)
  {
    EndDrag();
    return;
  }
  m_drag->Update(PanelMath::ToXrPose(controller.pointer_pose), GetHeadCenter(manager), push_steps,
                 ImGui::GetIO().DeltaTime);
  m_pose = m_drag->GetPose();
  m_size = m_drag->GetSize();
}

void LaserPanel::BeginDrag(const OpenXRManager& manager,
                           const Common::VR::OpenXRInputSnapshot& snapshot)
{
  const Common::VR::OpenXRMenuInput& menu = snapshot.menu;
  if (m_drag || menu.binding_capture)
    return;
  for (size_t hand = 0; hand < m_bar_hit.size(); ++hand)
  {
    if (!m_bar_hit[hand] || menu.select_presses[hand] == m_seen_presses[hand])
      continue;
    // The press grabs the bar and is not a click. A press still down in ImGui ends first.
    if (hand == m_active_hand && m_mouse_down)
    {
      ImGui::GetIO().AddMouseButtonEvent(ImGuiMouseButton_Left, false);
      m_mouse_down = false;
    }
    m_seen_presses[hand] = menu.select_presses[hand];
    m_seen_releases[hand] = menu.select_releases[hand];
    m_seen_wheel[hand] = menu.wheel_steps[hand];
    // Released again within the frame: nothing to move.
    if (menu.select_presses[hand] == menu.select_releases[hand])
      continue;
    m_drag.emplace(PanelMath::ToXrPose(snapshot.controllers[hand].pointer_pose),
                   m_bar_hit_point[hand], m_pose, m_size, GetHeadCenter(manager));
    m_drag_hand = hand;
    Common::VR::OpenXRInputState::PulseHaptic(hand, 0.4f, 20'000'000);
    return;
  }
}

void LaserPanel::EndDrag()
{
  if (!m_drag)
    return;
  m_placement = Placement{PanelMath::ToAnchorFrame(m_anchor, m_pose.position, m_drag->GetHeading()),
                          m_size.width};
  m_drag.reset();
}

PanelHandle::State LaserPanel::GetHandleState() const
{
  if (m_drag)
    return PanelHandle::State::Grabbed;
  if (m_bar_hit[0] || m_bar_hit[1])
    return PanelHandle::State::Hovered;
  return PanelHandle::State::Idle;
}

bool LaserPanel::PointsOffPanel(const Common::VR::OpenXRInputSnapshot& snapshot, size_t hand) const
{
  const Common::VR::OpenXRControllerState& controller = snapshot.controllers[hand];
  return controller.connected && controller.pointer_pose.valid && !m_hit[hand] &&
         !m_bar_hit[hand] && !(m_drag && m_drag_hand == hand);
}

bool LaserPanel::TakePress(const Common::VR::OpenXRInputSnapshot& snapshot, size_t hand)
{
  const Common::VR::OpenXRMenuInput& menu = snapshot.menu;
  if (menu.select_presses[hand] == m_seen_presses[hand])
    return false;
  m_seen_presses[hand] = menu.select_presses[hand];
  m_seen_releases[hand] = menu.select_releases[hand];
  return true;
}

void LaserPanel::DrawOverlay() const
{
  ImDrawList* draw_list = ImGui::GetForegroundDrawList();
  // The laser beams' texture, beside the canvas.
  Laser::DrawStrips(draw_list, static_cast<float>(m_canvas_width),
                    static_cast<float>(m_canvas_height));
  for (size_t hand = 0; hand < m_hit.size(); ++hand)
  {
    if (!m_hit[hand])
      continue;
    const ImVec2 position = m_hit_position[hand];
    if (hand == m_active_hand)
    {
      const float radius = m_mouse_down ? 15.0f : 11.0f;
      draw_list->AddCircleFilled(position, radius, POINTER_COLORS[hand]);
      draw_list->AddCircle(position, radius + 4.0f, IM_COL32(255, 255, 255, 255), 0, 3.0f);
      draw_list->AddCircleFilled(position, 3.0f, IM_COL32(255, 255, 255, 255));
    }
    else
    {
      draw_list->AddCircle(position, 9.0f, POINTER_COLORS[hand], 0, 3.0f);
    }
  }
  PanelHandle::DrawTexture(draw_list, static_cast<float>(GetHandleTextureLeft()), GetHandleState());
}

XrCompositionLayerQuad LaserPanel::MakeHandleLayer(const OpenXRManager& manager,
                                                   XrSwapchain swapchain) const
{
  return PanelHandle::MakeLayer(manager.GetReferenceSpace(), swapchain,
                                PanelHandle::GetTextureRect(GetHandleTextureLeft()), m_pose, m_size,
                                GetHandleState());
}

uint32_t LaserPanel::MakeBeamLayers(const OpenXRManager& manager,
                                    const Common::VR::OpenXRInputSnapshot& snapshot,
                                    XrSwapchain swapchain, std::optional<size_t> pick_hand,
                                    float pick_length,
                                    std::array<XrCompositionLayerQuad, 2>* beams) const
{
  const XrVector3f eye = GetHeadCenter(manager);
  uint32_t count = 0;
  for (size_t hand = 0; hand < snapshot.controllers.size(); ++hand)
  {
    const Common::VR::OpenXRControllerState& controller = snapshot.controllers[hand];
    if (!controller.connected || !controller.pointer_pose.valid)
      continue;
    // To the panel or bar it points at (or holds); into the scene while it picks; else a short
    // beam.
    Laser::Style style = Laser::Style::Pointer;
    float length = Laser::FREE_LENGTH_METERS;
    if (m_drag && m_drag_hand == hand)
    {
      length = m_drag->GetRayLength();
    }
    else if (m_hit[hand] || m_bar_hit[hand])
    {
      length = m_hit_length[hand];
    }
    else if (pick_hand == hand)
    {
      style = Laser::Style::Pick;
      length = pick_length;
    }
    (*beams)[count++] =
        Laser::MakeBeamLayer(manager.GetReferenceSpace(), swapchain,
                             Laser::GetStripRect(style, m_canvas_width, m_canvas_height),
                             PanelMath::ToXrPose(controller.pointer_pose), length, eye);
  }
  return count;
}
}  // namespace VR
