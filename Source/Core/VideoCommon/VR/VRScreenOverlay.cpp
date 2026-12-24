// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoCommon/VR/VRScreenOverlay.h"

#include <algorithm>
#include <cmath>

#include <imgui.h>

#include "Common/Config/Config.h"
#include "Common/Hash.h"
#include "Common/Logging/Log.h"
#include "Common/Timer.h"
#include "Core/Config/GraphicsSettings.h"
#include "Core/Config/MainSettings.h"
#include "Core/System.h"

#include "VideoCommon/AbstractFramebuffer.h"
#include "VideoCommon/AbstractGfx.h"
#include "VideoCommon/OnScreenDisplay.h"
#include "VideoCommon/OnScreenUI.h"
#include "VideoCommon/PerformanceMetrics.h"
#include "VideoCommon/VR/OpenXRManager.h"

namespace VR
{
namespace
{
// The swapchain's size. The picture fills it at 16:9, and a part of it, from the top left corner,
// for a screen of another shape.
constexpr int IMAGE_WIDTH = 1920;
constexpr int IMAGE_HEIGHT = 1080;

// The on-screen display's scale in a picture 1080 pixels high: its text then takes the same part
// of the screen's height as on a desktop window of about half that height.
constexpr float SCALE_AT_1080 = 2.0f;
// The on-screen display draws a message's icon with one window pixel per image pixel, whatever its
// scale. Next to the text it looks like that on a window with a scale of 1.33.
constexpr float ICON_SCALE = 0.75f;

// Windows nearer than this are submitted together, in pixels at a scale of 1.
constexpr float REGION_GAP = 8.0f;

// The statistics change with every frame. On a standalone headset, where each drawing of the
// picture costs a submission, that many pictures a second are enough.
#ifdef ANDROID
constexpr u64 MIN_FRAME_TIME_US = 33'000;
#else
constexpr u64 MIN_FRAME_TIME_US = 1;
#endif

// `textures_serial` tells pictures from others that took their textures' addresses.
u64 HashDrawData(const ImDrawData* draw_data, u32 textures_serial)
{
  const auto hash_bytes = [](const void* data, size_t size) {
    return Common::GetHash64(static_cast<const u8*>(data), static_cast<u32>(size), 0);
  };
  u64 hash = textures_serial;
  const auto add = [&hash](u64 value) { hash = (hash ^ value) * 0x100000001B3; };
  for (const ImDrawList* list : draw_data->CmdLists)
  {
    add(hash_bytes(list->VtxBuffer.Data, list->VtxBuffer.size_in_bytes()));
    add(hash_bytes(list->IdxBuffer.Data, list->IdxBuffer.size_in_bytes()));
    for (const ImDrawCmd& cmd : list->CmdBuffer)
    {
      add(hash_bytes(&cmd.ClipRect, sizeof(cmd.ClipRect)));
      add(static_cast<u64>(cmd.GetTexID()));
      add((u64{cmd.IdxOffset} << 32) | cmd.ElemCount);
    }
  }
  return hash;
}

// The parts of the picture the draws cover.
std::vector<OverlayRegions::Region> GetDrawnRegions(const ImDrawData* draw_data, int width,
                                                    int height, int gap)
{
  std::vector<OverlayRegions::Region> regions;
  for (const ImDrawList* list : draw_data->CmdLists)
  {
    ImVec2 min{1e9f, 1e9f};
    ImVec2 max{-1e9f, -1e9f};
    for (const ImDrawCmd& cmd : list->CmdBuffer)
    {
      if (cmd.UserCallback || cmd.ElemCount == 0)
        continue;
      ImVec2 cmd_min{1e9f, 1e9f};
      ImVec2 cmd_max{-1e9f, -1e9f};
      for (u32 i = 0; i < cmd.ElemCount; ++i)
      {
        const ImVec2& pos = list->VtxBuffer[cmd.VtxOffset + list->IdxBuffer[cmd.IdxOffset + i]].pos;
        cmd_min = {std::min(cmd_min.x, pos.x), std::min(cmd_min.y, pos.y)};
        cmd_max = {std::max(cmd_max.x, pos.x), std::max(cmd_max.y, pos.y)};
      }
      cmd_min = {std::max(cmd_min.x, cmd.ClipRect.x), std::max(cmd_min.y, cmd.ClipRect.y)};
      cmd_max = {std::min(cmd_max.x, cmd.ClipRect.z), std::min(cmd_max.y, cmd.ClipRect.w)};
      if (cmd_min.x >= cmd_max.x || cmd_min.y >= cmd_max.y)
        continue;
      min = {std::min(min.x, cmd_min.x), std::min(min.y, cmd_min.y)};
      max = {std::max(max.x, cmd_max.x), std::max(max.y, cmd_max.y)};
    }
    if (min.x >= max.x || min.y >= max.y)
      continue;
    // An empty pixel around it, for the compositor's filter.
    regions.emplace_back(std::max(static_cast<int>(std::floor(min.x)) - 1, 0),
                         std::max(static_cast<int>(std::floor(min.y)) - 1, 0),
                         std::min(static_cast<int>(std::ceil(max.x)) + 1, width),
                         std::min(static_cast<int>(std::ceil(max.y)) + 1, height));
  }
  return OverlayRegions::Merge(std::move(regions), gap, OpenXRManager::MAX_SCREEN_OVERLAY_QUADS);
}
}  // namespace

VRScreenOverlay::Content VRScreenOverlay::GetContent()
{
  Content content;
  if (Config::Get(Config::GFX_VR_SHOW_MESSAGES) && Config::Get(Config::MAIN_OSD_MESSAGES))
  {
    content.messages = OSD::HasMessages();
    content.achievements = VideoCommon::OnScreenUI::HasChallengesOrLeaderboards();
  }
  content.performance =
      Config::Get(Config::GFX_VR_SHOW_PERFORMANCE) && PerformanceMetrics::HasImGuiStats();
  return content;
}

void VRScreenOverlay::UpdatePictureSize(float aspect)
{
  constexpr float IMAGE_ASPECT = static_cast<float>(IMAGE_WIDTH) / IMAGE_HEIGHT;
  aspect = std::clamp(aspect, 0.25f, 4.0f);
  int width = IMAGE_WIDTH;
  int height = IMAGE_HEIGHT;
  if (aspect > IMAGE_ASPECT)
    height = static_cast<int>(std::lround(IMAGE_WIDTH / aspect));
  else
    width = static_cast<int>(std::lround(IMAGE_HEIGHT * aspect));
  if (width == m_width && height == m_height)
    return;
  m_width = width;
  m_height = height;
  m_scale = SCALE_AT_1080 * height / IMAGE_HEIGHT;
  m_image_hash.reset();
}

bool VRScreenOverlay::InitializeContext()
{
  if (!m_context.Create() || !m_renderer.Initialize())
  {
    ERROR_LOG_FMT(OPENXR, "VRScreenOverlay: ImGui initialization failed; no messages and "
                          "statistics on the virtual screen");
    return false;
  }
  return true;
}

void VRScreenOverlay::DrawContent(VideoCommon::OnScreenUI* osd, const Content& content)
{
  ImGuiIO& io = ImGui::GetIO();
  ImGuiStyle& style = ImGui::GetStyle();
  if (m_style_scale != m_scale)
  {
    VideoCommon::OnScreenUI::SetContextScale(m_scale);
    // ImGuiRenderer draws the font texture without filtering, which breaks the outlines that ImGui
    // would otherwise take from it.
    style.AntiAliasedLinesUseTex = false;
    m_style_scale = m_scale;
  }
  style.FontSizeBase = static_cast<float>(Config::Get(Config::MAIN_OSD_FONT_SIZE));
  io.DisplaySize = {static_cast<float>(m_width), static_cast<float>(m_height)};

  const u64 now_us = Common::Timer::NowUs();
  io.DeltaTime = m_last_frame_us == 0 ?
                     1.0f / 60.0f :
                     std::clamp(static_cast<float>(now_us - m_last_frame_us) / 1e6f, 1e-4f, 0.25f);
  m_last_frame_us = now_us;

  ImGui::NewFrame();
  // In the on-screen display's order (OnScreenUI::Finalize).
  if (content.performance)
  {
    Core::System::GetInstance().GetPerfMetrics().DrawImGuiStats(
        m_scale, PerformanceMetrics::StatsTarget::Headset);
  }
  if (content.messages)
    OSD::DrawMessagesCopy(ICON_SCALE * m_scale);
  if (content.achievements && osd)
    osd->DrawChallengesAndLeaderboards();
  ImGui::Render();
}

bool VRScreenOverlay::UpdateImage(OpenXRManager* manager, ImDrawData* draw_data,
                                  u32 textures_serial)
{
  IOpenXRSwapchain* swapchain = manager->GetSwapchain();
  if (swapchain->GetPanelSwapchain(UIPanel::ScreenOverlay) == XR_NULL_HANDLE &&
      !swapchain->CreatePanelSwapchain(UIPanel::ScreenOverlay, IMAGE_WIDTH, IMAGE_HEIGHT))
  {
    ERROR_LOG_FMT(OPENXR, "VRScreenOverlay: could not create the swapchain; no messages and "
                          "statistics on the virtual screen");
    m_failed = true;
    return false;
  }
  const XrSwapchain image = swapchain->GetPanelSwapchain(UIPanel::ScreenOverlay);
  const u64 hash = HashDrawData(draw_data, textures_serial);
  if (image == m_image && m_image_hash == hash)
    return true;

  AbstractFramebuffer* const saved_framebuffer = g_gfx->GetCurrentFramebuffer();
  AbstractFramebuffer* const framebuffer =
      swapchain->AcquirePanelFramebuffer(UIPanel::ScreenOverlay);
  if (!framebuffer)
    return false;
  g_gfx->SetAndClearFramebuffer(framebuffer, {0.0f, 0.0f, 0.0f, 0.0f});
  m_renderer.RenderDrawData(draw_data, framebuffer->GetWidth(), framebuffer->GetHeight(),
                            {.format = framebuffer->GetColorFormat(), .write_alpha = true});
  const bool released = swapchain->ReleasePanelTexture(UIPanel::ScreenOverlay);
  if (saved_framebuffer)
    g_gfx->SetFramebuffer(saved_framebuffer);
  if (!released)
    return false;

  m_image = image;
  m_image_hash = hash;
  m_regions = GetDrawnRegions(draw_data, m_width, m_height,
                              static_cast<int>(std::lround(REGION_GAP * m_scale)));
  return true;
}

void VRScreenOverlay::Submit(OpenXRManager* manager, bool flat_panel) const
{
  OpenXRManager::ScreenOverlay overlay;
  overlay.placement = manager->GetScreenPlacement(flat_panel);
  overlay.swapchain = m_image;
  for (const OverlayRegions::Region& region : m_regions)
  {
    if (overlay.quad_count == overlay.quads.size())
      break;
    const OverlayRegions::Placement placement = OverlayRegions::Place(
        region, m_width, m_height, overlay.placement.size.width, overlay.placement.size.height);
    overlay.quads[overlay.quad_count++] = {
        manager->GetSwapchain()->GetImageRect(
            {{region.left, region.top}, {region.right - region.left, region.bottom - region.top}},
            IMAGE_HEIGHT),
        {placement.center_x, placement.center_y},
        {placement.width, placement.height}};
  }
  manager->SetScreenOverlay(overlay);
}

void VRScreenOverlay::OnPresent(VideoCommon::OnScreenUI* osd, bool flat_panel)
{
  OpenXRManager* const manager = g_openxr.get();
  if (!manager || !manager->GetSwapchain() || m_failed)
    return;

  const Content content = GetContent();
  if (content.IsEmpty())
  {
    m_regions.clear();
    m_image_hash.reset();
    manager->HideScreenOverlay();
    return;
  }
  if (!manager->ShouldRender())
    return;

  const XrExtent2Df screen_size = manager->GetScreenPlacement(flat_panel).size;
  UpdatePictureSize(screen_size.width / screen_size.height);

  // Between two pictures only the place of the screen is updated.
  if (m_image_hash && Common::Timer::NowUs() - m_last_frame_us < MIN_FRAME_TIME_US)
  {
    Submit(manager, flat_panel);
    return;
  }

  std::unique_lock<std::mutex> imgui_lock =
      osd ? osd->GetImGuiLock() : std::unique_lock<std::mutex>(m_fallback_imgui_mutex);
  const VRImGuiContext::Scope context_scope(m_context);
  if (!m_context.IsCreated() && !InitializeContext())
  {
    m_failed = true;
    return;
  }

  DrawContent(osd, content);
  ImDrawData* const draw_data = ImGui::GetDrawData();
  m_renderer.UpdateTextures(draw_data);
  if (UpdateImage(manager, draw_data, osd ? osd->GetChallengeTexturesSerial() : 0))
    Submit(manager, flat_panel);
}
}  // namespace VR
