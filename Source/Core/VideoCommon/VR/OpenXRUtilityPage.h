// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#ifdef ENABLE_VR

#include <string>
#include <vector>

#include <imgui.h>
#include <openxr/openxr.h>

#include "Common/CommonTypes.h"

namespace VR
{
class OpenXRManager;

// What an OpenXRUtilitySession shows in the headset while no game runs: a page drawn with ImGui
// into one swapchain, shown as quad layers. The session owns OpenXR, Vulkan, the ImGui context and
// the frame loop. Everything here runs on the session's thread.
class OpenXRUtilityPage
{
public:
  enum class Result : u8
  {
    Running,
    // Closed by the user.
    Closed,
    // Closed with changes the GUI thread has to apply (OpenXRUtilitySessionState::ApplyPending).
    ApplyPending,
  };

  // The swapchain image. The canvas is its left part; the textures of the other layers (the laser
  // beams, the grab bar) are beside it.
  struct ImageDesc
  {
    u32 canvas_width = 0;
    u32 width = 0;
    u32 height = 0;
    // Of the canvas, premultiplied. What is beside it is cleared to transparent.
    ImVec4 clear_color{};
    // Of the UI font (OSD_Font.ttf), in pixels.
    float font_size = 0.0f;
  };

  struct Frame
  {
    OpenXRManager& manager;
    XrSwapchain swapchain = XR_NULL_HANDLE;
  };

  virtual ~OpenXRUtilityPage() = default;

  // Before the OpenXR session starts. False, with `error` set, ends the session.
  virtual bool Initialize(std::string* error) = 0;
  virtual ImageDesc GetImage() const = 0;
  // Sets the style of the new, current ImGui context.
  virtual void SetStyle(ImGuiStyle* style) = 0;

  // The steps of a frame, in this order. Only for the frames the runtime shows.
  // Placement and input, before ImGui::NewFrame().
  virtual void Update(const Frame& frame) = 0;
  // Between ImGui::NewFrame() and ImGui::Render().
  virtual void Draw(const Frame& frame) = 0;
  // Appends the layers showing the image just drawn. They stay valid until the next Update().
  virtual void AddLayers(const Frame& frame,
                         std::vector<XrCompositionLayerBaseHeader*>* layers) = 0;

  // Asked after each frame. The session ends once it is not Running.
  virtual Result GetResult() const = 0;
};
}  // namespace VR

#endif  // ENABLE_VR
