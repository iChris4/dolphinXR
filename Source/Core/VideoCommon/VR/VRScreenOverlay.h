// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#ifdef ENABLE_VR

#include <mutex>
#include <optional>
#include <vector>

#include <openxr/openxr.h>

#include "Common/CommonTypes.h"
#include "VideoCommon/ImGuiRenderer.h"
#include "VideoCommon/VR/OverlayRegions.h"
#include "VideoCommon/VR/VRImGuiContext.h"

struct ImDrawData;
namespace VideoCommon
{
class OnScreenUI;
}

namespace VR
{
class OpenXRManager;

// What the on-screen display shows over the render window, over the virtual screen in the headset:
// the messages at the top left, the performance statistics at the top right, the
// RetroAchievements challenges and leaderboards at the bottom right.
//
// It runs on the video thread. At present time it draws them with its own ImGui context into a
// swapchain that covers the screen, and OpenXRManager composites the used parts as quad layers
// over the game.
class VRScreenOverlay
{
public:
  VRScreenOverlay() = default;

  VRScreenOverlay(const VRScreenOverlay&) = delete;
  VRScreenOverlay& operator=(const VRScreenOverlay&) = delete;

  // Once per present while an OpenXR session runs, between BeginUtilityDrawing and
  // EndUtilityDrawing. `osd` owns the lock guarding ImGui's process-wide current-context pointer
  // (may be null when there is no OSD). `flat_panel`: the headset shows the game on the flat
  // panel, not in stereo.
  void OnPresent(VideoCommon::OnScreenUI* osd, bool flat_panel);

private:
  struct Content
  {
    bool messages = false;
    bool performance = false;
    bool achievements = false;

    bool IsEmpty() const { return !messages && !performance && !achievements; }
  };
  static Content GetContent();

  // Takes the picture's size from the shape of the screen.
  void UpdatePictureSize(float aspect);
  bool InitializeContext();
  void DrawContent(VideoCommon::OnScreenUI* osd, const Content& content);
  // Redraws the swapchain's image if the picture changed. Returns false when it could not.
  bool UpdateImage(OpenXRManager* manager, ImDrawData* draw_data, u32 textures_serial);
  void Submit(OpenXRManager* manager, bool flat_panel) const;

  VRImGuiContext m_context;
  VideoCommon::ImGuiRenderer m_renderer;
  bool m_failed = false;
  // Guards ImGui's current-context pointer when there is no OSD to borrow the lock from.
  std::mutex m_fallback_imgui_mutex;

  int m_width = 0;
  int m_height = 0;
  float m_scale = 0.0f;
  float m_style_scale = 0.0f;
  u64 m_last_frame_us = 0;

  // The image the headset shows: its swapchain, the hash of its draws (nullopt when it must be
  // drawn again) and its used parts.
  XrSwapchain m_image = XR_NULL_HANDLE;
  std::optional<u64> m_image_hash;
  std::vector<OverlayRegions::Region> m_regions;
};
}  // namespace VR

#endif  // ENABLE_VR
