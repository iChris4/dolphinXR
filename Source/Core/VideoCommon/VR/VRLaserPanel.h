// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#ifdef ENABLE_VR

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

#include <imgui.h>
#include <openxr/openxr.h>

#include "Common/CommonTypes.h"
#include "Common/VR/OpenXRInputState.h"
#include "VideoCommon/VR/VRLaser.h"
#include "VideoCommon/VR/VRPanelHandle.h"
#include "VideoCommon/VR/VRPanelMath.h"

namespace VR
{
class OpenXRManager;

// Between the eyes, in the reference space.
XrVector3f GetHeadCenter(const OpenXRManager& manager);

// A panel in the headset operated with the controllers' lasers: its place in front of the head,
// the grab bar that moves it, and the lasers as the mouse of the current ImGui context. The in-game
// menu and the game library are such panels. Their input is OpenXRInputSnapshot::menu, which
// OpenXRManager::UpdateMenuGate makes from the controllers.
//
// The panel's image is its canvas, then the laser strips (VR::Laser), then the grab bar's column
// (VR::PanelHandle).
class LaserPanel
{
public:
  // Of the left and right controllers' pointers.
  static constexpr std::array<ImU32, 2> POINTER_COLORS{IM_COL32(255, 170, 35, 255),
                                                       IM_COL32(35, 210, 255, 255)};

  LaserPanel(u32 canvas_width, u32 canvas_height);

  u32 GetCanvasWidth() const { return m_canvas_width; }
  u32 GetCanvasHeight() const { return m_canvas_height; }
  u32 GetHandleTextureLeft() const { return m_canvas_width + Laser::STRIPS_WIDTH; }
  u32 GetImageWidth() const { return GetHandleTextureLeft() + PanelHandle::TEXTURE_WIDTH; }

  // Puts the panel in front of the head (upright, `width` meters wide), or where it was moved to
  // relative to the head since the last recenter.
  void Place(const OpenXRManager& manager, float width, float distance, float vertical_offset);
  // Whether the user recentered since Place(). Forgets where the panel was moved to.
  bool TakeRecenter(const OpenXRManager& manager);

  // Forgets the presses and the scrolling from before the panel opened.
  void ResetInput(const Common::VR::OpenXRInputSnapshot& snapshot, size_t active_hand);

  // The steps of a frame, before ImGui::NewFrame(). First where the lasers hit, and the grab bar.
  void UpdateLasers(const OpenXRManager& manager, const Common::VR::OpenXRInputSnapshot& snapshot);
  // Then the lasers' clicks and scrolling as ImGui's mouse.
  void FeedMouse(OpenXRManager& manager, const Common::VR::OpenXRInputSnapshot& snapshot);

  // For a laser that points off the panel, between the two: whether it was pressed since the last
  // frame. The press is taken: it is no click.
  bool TakePress(const Common::VR::OpenXRInputSnapshot& snapshot, size_t hand);
  bool PointsOffPanel(const Common::VR::OpenXRInputSnapshot& snapshot, size_t hand) const;

  // Before ImGui::Render(): the pointers on the canvas and the textures beside it.
  void DrawOverlay() const;

  // Layers, textured with the panel's image in `swapchain`.
  XrCompositionLayerQuad MakeHandleLayer(const OpenXRManager& manager, XrSwapchain swapchain) const;
  // `pick_hand` points into the scene, `pick_length` meters far.
  uint32_t MakeBeamLayers(const OpenXRManager& manager,
                          const Common::VR::OpenXRInputSnapshot& snapshot, XrSwapchain swapchain,
                          std::optional<size_t> pick_hand, float pick_length,
                          std::array<XrCompositionLayerQuad, 2>* beams) const;

  void EndDrag();
  PanelHandle::State GetHandleState() const;
  const XrPosef& GetPose() const { return m_pose; }
  const XrExtent2Df& GetSize() const { return m_size; }
  size_t GetActiveHand() const { return m_active_hand; }
  bool IsMouseDown() const { return m_mouse_down; }

private:
  // A press on the grab bar (VR::PanelHandle) grabs the panel, which follows that laser until
  // released. The press, the release and that thumbstick's scrolling are not ImGui input.
  void UpdateDrag(const OpenXRManager& manager, const Common::VR::OpenXRInputSnapshot& snapshot);
  void BeginDrag(const OpenXRManager& manager, const Common::VR::OpenXRInputSnapshot& snapshot);

  u32 m_canvas_width;
  u32 m_canvas_height;

  XrPosef m_pose{{0.f, 0.f, 0.f, 1.f}, {0.f, 0.f, 0.f}};
  XrExtent2Df m_size{};
  u64 m_recenter_generation = 0;
  // The head when the panel was placed, and where it was moved to relative to it. The panel is
  // placed there again, relative to the head's heading then; a recenter forgets it.
  PanelMath::YawAnchor m_anchor;
  struct Placement
  {
    PanelMath::AnchoredPose pose;
    float width = 0.0f;
  };
  std::optional<Placement> m_placement;
  // The panel held by its bar, and the hand holding it.
  std::optional<PanelHandle::Drag> m_drag;
  size_t m_drag_hand = 0;

  // Pointer state. Counters mirror OpenXRMenuInput; the deltas become ImGui mouse events.
  std::array<bool, 2> m_hit{};
  std::array<ImVec2, 2> m_hit_position{};
  // Each controller's ray on the grab bar, and where in the panel's frame.
  std::array<bool, 2> m_bar_hit{};
  std::array<PanelMath::QuadHit, 2> m_bar_hit_point{};
  // Length of each controller's ray to its panel or bar hit, in meters.
  std::array<float, 2> m_hit_length{};
  size_t m_active_hand = 1;
  bool m_mouse_down = false;
  // Set on open: a press held when the panel last closed was never released in ImGui.
  bool m_reset_mouse = false;
  std::array<uint32_t, 2> m_seen_presses{};
  std::array<uint32_t, 2> m_seen_releases{};
  std::array<float, 2> m_seen_wheel{};
};
}  // namespace VR

#endif  // ENABLE_VR
