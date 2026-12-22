// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#ifdef ENABLE_VR

#include <span>
#include <string>
#include <vector>

#include <imgui.h>
#include <openxr/openxr.h>

#include "Common/CommonTypes.h"

namespace VR
{
class OpenXRManager;

// Pictures a page draws with ImGui::Image() and the like. The session frees what is left of them
// when it ends.
class OpenXRUtilityPictures
{
public:
  // From RGBA pixels without padding between the rows. ImTextureID_Invalid when it cannot be made.
  // Only during OpenXRUtilityPage::Update().
  virtual ImTextureID Create(std::span<const u8> pixels, u32 width, u32 height) = 0;
  // Must not be drawn in this frame anymore.
  virtual void Destroy(ImTextureID picture) = 0;

protected:
  ~OpenXRUtilityPictures() = default;
};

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
    // Shows ImGui's colours and pictures as they are, as in the in-game menu. Without it they are
    // taken for linear colours, which makes them lighter.
    bool raw_colors = false;
    // How many pictures the page keeps at most (Frame::pictures).
    u32 max_pictures = 0;
  };

  struct Frame
  {
    OpenXRManager& manager;
    OpenXRUtilityPictures& pictures;
    XrSwapchain swapchain = XR_NULL_HANDLE;
  };

  virtual ~OpenXRUtilityPage() = default;

  // Before the OpenXR session starts. False, with `error` set, ends the session.
  virtual bool Initialize(std::string* error) = 0;
  virtual ImageDesc GetImage() const = 0;
  // Sets the style of the new, current ImGui context.
  virtual void SetStyle(ImGuiStyle* style) = 0;

  // Whether the session waits when the runtime stops it, which may start it again (a headset taken
  // off), instead of ending with OpenXRUtilitySessionFailure::SessionLost.
  virtual bool WaitsWhileStopped() const { return false; }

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
