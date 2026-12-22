// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#ifdef ENABLE_VR

#include <array>
#include <cstdint>
#include <vector>

#include <imgui.h>
#include <openxr/openxr.h>

#include "Common/CommonTypes.h"
#include "Common/VR/OpenXRInputState.h"
#include "VideoCommon/VR/OpenXRUtilityPage.h"
#include "VideoCommon/VR/VRLaserPanel.h"

namespace VR
{
class OpenXRManager;

// A page that is one panel operated with the lasers, in the look of the in-game menu: the game
// library and the controller mapper. It is put in front of the head as it opens, moved with its
// grab bar, and brought back by a recenter.
class OpenXRPanelPage : public OpenXRUtilityPage
{
public:
  ImageDesc GetImage() const final;
  void SetStyle(ImGuiStyle* style) final;
  void Update(const Frame& frame) final;
  void Draw(const Frame& frame) final;
  void AddLayers(const Frame& frame, std::vector<XrCompositionLayerBaseHeader*>* layers) final;

protected:
  static constexpr u32 CANVAS_WIDTH = 1920;
  static constexpr u32 CANVAS_HEIGHT = 1200;

  struct Options
  {
    // ImageDesc::max_pictures.
    u32 max_pictures = 0;
    // The panel only takes the triggers, and a click of a thumbstick does not recenter it: every
    // input of the controllers can be tried in front of it, and the input devices read them.
    bool shows_input = false;
  };

  explicit OpenXRPanelPage(const Options& options);

  // Before the lasers are read and ImGui::NewFrame(), at each frame.
  virtual void UpdatePanel(const Frame& frame) {}
  // In the window that covers the canvas.
  virtual void DrawPanel() = 0;

  // The top line. Returns whether its button `close_label`, at the right, was pressed.
  bool DrawHeader(const char* title, const char* subtitle, const char* close_label);
  // Moves to the bottom line and draws the hint of the grab bar if it is pointed at. Returns
  // whether the line is free for something else.
  bool BeginFooter();
  // The height the bottom line takes from the content above it.
  static float GetFooterHeight();

  // Null before the first frame. The session destroys it after the page.
  OpenXRManager* GetManager() const { return m_manager; }
  // Of the controllers, at the start of the frame.
  const Common::VR::OpenXRInputSnapshot& GetInput() const { return m_snapshot; }
  // When the frame started.
  u64 GetFrameTime() const { return m_last_frame_us; }

private:
  void UpdatePlacement();

  const Options m_options;
  OpenXRManager* m_manager = nullptr;
  LaserPanel m_panel{CANVAS_WIDTH, CANVAS_HEIGHT};
  Common::VR::OpenXRInputSnapshot m_snapshot;
  uint32_t m_open_serial = 0;
  std::array<bool, 2> m_thumbstick_held{};
  u64 m_last_frame_us = 0;
  bool m_placed = false;
  // Pointed at since it was placed.
  bool m_used = false;

  XrCompositionLayerQuad m_quad{XR_TYPE_COMPOSITION_LAYER_QUAD};
  XrCompositionLayerQuad m_handle{XR_TYPE_COMPOSITION_LAYER_QUAD};
  std::array<XrCompositionLayerQuad, 2> m_beams{};
};
}  // namespace VR

#endif  // ENABLE_VR
