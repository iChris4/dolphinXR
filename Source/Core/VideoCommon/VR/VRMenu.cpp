// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoCommon/VR/VRMenu.h"

#include <algorithm>
#include <cmath>
#include <optional>

#include <fmt/format.h>
#include <implot.h>

#include "Common/CommonPaths.h"
#include "Common/Config/Config.h"
#include "Common/FileUtil.h"
#include "Common/Logging/Log.h"
#include "Common/MsgHandler.h"
#include "Common/Timer.h"
#include "Common/VR/OpenXRInputState.h"
#include "Core/ConfigManager.h"

#include "VideoCommon/AbstractFramebuffer.h"
#include "VideoCommon/AbstractGfx.h"
#include "VideoCommon/AbstractTexture.h"
#include "VideoCommon/OnScreenUI.h"
#include "VideoCommon/OnScreenDisplay.h"
#include "VideoCommon/VR/DrawPick.h"
#include "VideoCommon/VR/OpenXRManager.h"
#include "VideoCommon/VR/VRAlerts.h"
#include "VideoCommon/VR/VRLaser.h"
#include "VideoCommon/VR/VRMenuTabs.h"
#include "VideoCommon/VR/VRPanelMath.h"
#include "VideoCommon/VideoConfig.h"

namespace VR
{
namespace
{
// Panel placement: in front of the head (yaw only), slightly below eye level.
constexpr float PANEL_WIDTH_METERS = 1.2f;
constexpr float PANEL_DISTANCE_METERS = 1.25f;
constexpr float PANEL_VERTICAL_OFFSET_METERS = -0.12f;

// Makes `context` (and `implot_context`) current for the scope and restores the previous ones.
// The current-context pointers are process-wide, so the caller holds the OSD's ImGui lock.
class ScopedImGuiContext
{
public:
  ScopedImGuiContext(ImGuiContext* context, ImPlotContext* implot_context)
      : m_previous(ImGui::GetCurrentContext()), m_previous_implot(ImPlot::GetCurrentContext())
  {
    ImGui::SetCurrentContext(context);
    ImPlot::SetCurrentContext(implot_context);
  }
  ~ScopedImGuiContext()
  {
    ImGui::SetCurrentContext(m_previous);
    ImPlot::SetCurrentContext(m_previous_implot);
  }

  ScopedImGuiContext(const ScopedImGuiContext&) = delete;
  ScopedImGuiContext& operator=(const ScopedImGuiContext&) = delete;

private:
  ImGuiContext* m_previous;
  ImPlotContext* m_previous_implot;
};

size_t DefaultPointerHand()
{
  const bool left_handed =
      Config::Get(Config::Info<bool>{{Config::System::Main, "Android", "QuestLeftHanded"}, false});
  return left_handed ? 0 : 1;
}

}  // namespace

VRMenu::VRMenu() : m_panel(CANVAS_WIDTH, CANVAS_HEIGHT)
{
  m_tabs.push_back(CreateMainTab());
  m_tabs.push_back(CreateVRSettingsTab());
  m_tabs.push_back(CreateGraphicsTab());
  m_tabs.push_back(CreateOverridesTab());
  m_tabs.push_back(CreateControlsTab());
  m_tabs.push_back(CreateAudioTab());
  m_tabs.push_back(CreateSavestatesTab());
  m_tabs.push_back(CreateStatsTab());
}

VRMenu::~VRMenu()
{
  // The owner holds the OSD's ImGui lock here. DestroyContext switches to the context it
  // destroys and back, so it leaves the OSD context current. ImPlot's only resets the current
  // context when it is the one destroyed, which ours never is outside OnPresent.
  if (m_implot_context)
    ImPlot::DestroyContext(m_implot_context);
  if (m_context)
    ImGui::DestroyContext(m_context);
}

bool VRMenu::InitializeContext()
{
  // Must be called with m_context current-to-be: CreateContext does not switch when another
  // context is current, so switch explicitly.
  m_context = ImGui::CreateContext();
  if (!m_context)
    return false;
  ImGui::SetCurrentContext(m_context);
  m_implot_context = ImPlot::CreateContext();
  ImPlot::SetCurrentContext(m_implot_context);

  ImGuiIO& io = ImGui::GetIO();
  io.IniFilename = nullptr;
  io.LogFilename = nullptr;
  io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures | ImGuiBackendFlags_RendererHasVtxOffset;
  // The canvas, then the laser beams' texture strips (VR::Laser) and the grab bar's texture
  // (VR::PanelHandle) beside it.
  io.DisplaySize = {static_cast<float>(m_panel.GetImageWidth()), static_cast<float>(CANVAS_HEIGHT)};
  // A laser pointer wobbles: be generous before a press turns into a drag.
  io.MouseDragThreshold = 12.0f;

  std::string font_path = File::GetUserPath(D_LOAD_IDX) + "OSD_Font.ttf";
  if (!File::Exists(font_path))
    font_path = File::GetSysDirectory() + DIR_SEP + RESOURCES_DIR + DIR_SEP + "OSD_Font.ttf";
  if (!File::Exists(font_path) || !io.Fonts->AddFontFromFileTTF(font_path.c_str()))
    io.Fonts->AddFontDefault();

  MenuWidgets::SetStyle(&ImGui::GetStyle());
  // ImGuiRenderer samples textures without filtering, which breaks the outlines that ImGui would
  // otherwise draw from its font texture.
  ImGui::GetStyle().AntiAliasedLinesUseTex = false;

  return m_renderer.Initialize();
}

void VRMenu::PlacePanel()
{
  float distance = PANEL_DISTANCE_METERS;
  // In flat-screen mode stay in front of the game panel, or the two quads would fight in depth.
  if (g_ActiveConfig.vr_flat_screen)
    distance = std::clamp(g_ActiveConfig.vr_screen_distance - 0.15f, 0.5f, PANEL_DISTANCE_METERS);
  m_panel.Place(*g_openxr, PANEL_WIDTH_METERS, distance, PANEL_VERTICAL_OFFSET_METERS);
}

VRMenuContext VRMenu::MakeContext()
{
  return {.actions = m_actions,
          .touched = m_touched,
          .manager = *g_openxr,
          .backend_info = g_backend_info,
          .in_game = true,
          .game_id = m_game_id,
          .flat_screen = g_ActiveConfig.vr_flat_screen};
}

void VRMenu::Open(uint32_t open_serial)
{
  m_panel.EndDrag();
  m_open = true;
  m_open_serial = open_serial;
  m_game_id = SConfig::GetInstance().GetGameID();
  PlacePanel();

  // Clicks and scrolling from before the menu opened are not menu input.
  m_panel.ResetInput(Common::VR::OpenXRInputState::GetSnapshot(), DefaultPointerHand());

  VRMenuContext context = MakeContext();
  for (auto& tab : m_tabs)
    tab->OnOpen(context);
}

void VRMenu::Close()
{
  m_panel.EndDrag();
  m_open = false;
  // A pick still armed ends with the menu, and the hunter's own option comes back.
  DrawPick::DisarmVRPick();
  m_pick_hand.reset();
  VRMenuContext context = MakeContext();
  for (auto& tab : m_tabs)
    tab->OnClose(context);
  g_openxr->SetMenuTriggersOnly(false);

  // Settings changed from the menu go to the global config file, like the desktop panes.
  // Layer::Save only writes when the layer changed.
  m_actions.RunInBackground(
      [](Core::System&) { Config::GetLayer(Config::LayerType::Base)->Save(); });
}

// How far into the game the picking laser reaches: the virtual screen, where 2D elements are.
static float GetPickLength()
{
  return std::max(g_ActiveConfig.vr_screen_distance, 0.5f);
}

void VRMenu::FeedPick(const Common::VR::OpenXRInputSnapshot& snapshot)
{
  m_pick_hand.reset();
  if (!DrawPick::IsVRPickArmed() || snapshot.menu.binding_capture)
    return;

  // The picking laser: the active controller's while it points off the panel, else the other's.
  const size_t active_hand = m_panel.GetActiveHand();
  const size_t other_hand = 1 - active_hand;
  if (m_panel.PointsOffPanel(snapshot, active_hand))
    m_pick_hand = active_hand;
  else if (m_panel.PointsOffPanel(snapshot, other_hand))
    m_pick_hand = other_hand;
  if (!m_pick_hand)
    return;
  const size_t hand = *m_pick_hand;

  // Where the laser's end shows in the left eye's image (the image the draw-ID map is read from).
  const XrPosef aim = PanelMath::ToXrPose(snapshot.controllers[hand].pointer_pose);
  const XrVector3f direction = Laser::GetAimDirection(aim.orientation);
  const float length = GetPickLength();
  const XrVector3f end{aim.position.x + direction.x * length, aim.position.y + direction.y * length,
                       aim.position.z + direction.z * length};
  const XREyeView& eye = g_openxr->GetPresentEyeViews()[0];
  const std::optional<std::array<float, 2>> point = Laser::ProjectToImage(eye.pose, eye.fov, end);

  if (m_panel.TakePress(snapshot, hand))
  {
    // The trigger picks, and is not a click.
    if (point)
      DrawPick::ConfirmVRPick((*point)[0], (*point)[1]);
    m_pick_hand.reset();
    return;
  }
  if (point)
    DrawPick::UpdateVRHover((*point)[0], (*point)[1]);
}

void VRMenu::DrawMenu(VRMenuContext& context)
{
  ImGui::SetNextWindowPos({0.0f, 0.0f});
  ImGui::SetNextWindowSize({static_cast<float>(CANVAS_WIDTH), static_cast<float>(CANVAS_HEIGHT)});
  constexpr ImGuiWindowFlags window_flags =
      ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
      ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus |
      ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoNav;
  if (!ImGui::Begin("##vr_menu", nullptr, window_flags))
  {
    ImGui::End();
    return;
  }

  OpenXRManager* manager = g_openxr.get();

  // Header: title and game on the left, Recenter / Close on the right.
  ImGui::PushFont(nullptr, MenuWidgets::FONT_SIZE * 1.3f);
  ImGui::AlignTextToFramePadding();
  ImGui::TextUnformatted("Dolphin VR");
  ImGui::PopFont();
  if (!context.game_id.empty())
  {
    ImGui::SameLine();
    ImGui::AlignTextToFramePadding();
    ImGui::TextDisabled("%s", context.game_id.c_str());
  }
  const ImGuiStyle& style = ImGui::GetStyle();
  const float recenter_width = ImGui::CalcTextSize("Recenter").x + style.FramePadding.x * 2.0f;
  const float close_width = ImGui::CalcTextSize("Close").x + style.FramePadding.x * 2.0f;
  ImGui::SameLine(ImGui::GetWindowWidth() - style.WindowPadding.x - recenter_width - close_width -
                  style.ItemSpacing.x);
  if (ImGui::Button("Recenter"))
    manager->RequestRecenter();
  ImGui::SameLine();
  if (ImGui::Button("Close"))
    manager->RequestMenuOpen(false);

  DrawAlerts();

  const VRMenuTab* shown_tab = nullptr;
  if (ImGui::BeginTabBar("##tabs"))
  {
    for (auto& tab : m_tabs)
    {
      if (!ImGui::BeginTabItem(tab->GetName()))
        continue;
      shown_tab = tab.get();
      const float footer_height = ImGui::GetFrameHeightWithSpacing() + style.ItemSpacing.y;
      ImGui::BeginChild("##content", {0.0f, -footer_height});
      tab->Draw(context);
      ImGui::EndChild();
      ImGui::EndTabItem();
    }
    ImGui::EndTabBar();
  }
  manager->SetMenuTriggersOnly(shown_tab && shown_tab->ShowsInput());

  // Footer: the last action's result, or how to use the menu.
  ImGui::Separator();
  ImGui::AlignTextToFramePadding();
  const std::string status = m_actions.GetStatus();
  if (m_panel.GetHandleState() != PanelHandle::State::Idle)
    ImGui::TextDisabled("Hold the trigger to move the menu    Thumbstick: farther / nearer");
  else if (!status.empty())
    ImGui::TextUnformatted(status.c_str());
  else if (shown_tab)
    ImGui::TextDisabled("%s    Left Menu: close", shown_tab->GetHint());

  ImGui::End();
}

// Alerts raised during the session (VRAlerts), which the desktop and Android dialogs would show
// where the headset does not.
void VRMenu::DrawAlerts()
{
  const std::vector<HeadsetAlert> alerts = GetHeadsetAlerts();
  if (alerts.empty())
    return;
  ImGui::Separator();
  for (const HeadsetAlert& alert : alerts)
  {
    ImGui::PushID(static_cast<int>(alert.id));
    const ImVec4 color = alert.style == Common::MsgType::Warning ? ImVec4(1.0f, 0.75f, 0.3f, 1.0f) :
                                                                   ImVec4(1.0f, 0.45f, 0.45f, 1.0f);
    ImGui::TextColored(color, "%s", alert.caption.empty() ? "Alert" : alert.caption.c_str());
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted(alert.text.c_str());
    ImGui::PopTextWrapPos();
    if (alert.answered_yes)
      ImGui::TextDisabled("Answered Yes: the emulation continued.");
    if (ImGui::Button("OK"))
      DismissHeadsetAlert(alert.id);
    ImGui::SameLine();
    if (ImGui::Button("Ignore for this session"))
    {
      Common::SetEnableAlert(false);
      DismissAllHeadsetAlerts();
    }
    ImGui::PopID();
  }
  ImGui::Separator();
}

void VRMenu::DrawHeadsetOSD(VideoCommon::OnScreenUI* osd)
{
  OpenXRManager* manager = g_openxr.get();
  const auto messages = OSD::GetHeadsetMessages();
  if (messages.empty() || m_context_failed || m_swapchain_failed || !manager->ShouldRender())
  {
    manager->HideOSDLayer();
    return;
  }
  IOpenXRSwapchain* swapchain = manager->GetSwapchain();
  if (swapchain->GetMenuSwapchain() == XR_NULL_HANDLE &&
      !swapchain->CreateMenuSwapchain(IMAGE_WIDTH, CANVAS_HEIGHT))
  {
    m_swapchain_failed = true;
    manager->HideOSDLayer();
    return;
  }

  std::unique_lock<std::mutex> imgui_lock =
      osd ? osd->GetImGuiLock() : std::unique_lock<std::mutex>(m_fallback_imgui_mutex);
  ScopedImGuiContext context_scope(m_context, m_implot_context);
  if (!m_context && !InitializeContext())
  {
    m_context_failed = true;
    manager->HideOSDLayer();
    return;
  }
  ImGuiIO& io = ImGui::GetIO();
  io.DisplaySize = {static_cast<float>(IMAGE_WIDTH), static_cast<float>(CANVAS_HEIGHT)};
  io.DeltaTime = 1.0f / 60.0f;
  ImGui::NewFrame();
  const ImGuiStyle& style = ImGui::GetStyle();
  float content_width = 0.0f;
  for (const auto& message : messages)
  {
    const float icon_width = message.texture ? static_cast<float>(message.icon_width) : 0.0f;
    const float text_width = std::min(ImGui::CalcTextSize(message.text.c_str()).x, 800.0f);
    content_width = std::max(content_width,
                             icon_width + (icon_width && text_width ? style.ItemSpacing.x : 0.0f) +
                                 text_width);
  }
  const float window_width = std::clamp(content_width + 2.0f * style.WindowPadding.x,
                                        180.0f, 900.0f);
  float content_height = 0.0f;
  for (const auto& message : messages)
  {
    const float icon_width = message.texture ? static_cast<float>(message.icon_width) : 0.0f;
    const float icon_height = message.texture ? static_cast<float>(message.icon_height) : 0.0f;
    const float text_width = std::max(80.0f, window_width - 2.0f * style.WindowPadding.x -
                                                icon_width - (icon_width ? style.ItemSpacing.x : 0.0f));
    const float text_height =
        message.text.empty() ? 0.0f :
                               ImGui::CalcTextSize(message.text.c_str(), nullptr, false, text_width).y;
    content_height += std::max(icon_height, text_height) + style.ItemSpacing.y;
  }
  const float window_height =
      std::clamp(content_height - style.ItemSpacing.y + 2.0f * style.WindowPadding.y,
                 65.0f, 900.0f);
  ImGui::SetNextWindowPos({0.0f, 0.0f});
  ImGui::SetNextWindowSize({window_width, window_height});
  if (ImGui::Begin("Notifications##headset_osd", nullptr,
                   ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoInputs |
                       ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                       ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoFocusOnAppearing))
  {
    for (const auto& message : messages)
    {
      if (message.texture)
      {
        ImGui::Image(*message.texture,
                     {static_cast<float>(message.icon_width),
                      static_cast<float>(message.icon_height)});
        if (!message.text.empty())
          ImGui::SameLine();
      }
      const u32 color = message.color;
      ImGui::PushStyleColor(ImGuiCol_Text,
                           ImVec4(static_cast<float>((color >> 16) & 0xff) / 255.0f,
                                  static_cast<float>((color >> 8) & 0xff) / 255.0f,
                                  static_cast<float>(color & 0xff) / 255.0f, 1.0f));
      if (!message.text.empty())
        ImGui::TextWrapped("%s", message.text.c_str());
      ImGui::PopStyleColor();
    }
  }
  ImGui::End();
  ImGui::Render();
  ImDrawData* draw_data = ImGui::GetDrawData();
  m_renderer.UpdateTextures(draw_data);
  AbstractFramebuffer* saved_framebuffer = g_gfx->GetCurrentFramebuffer();
  AbstractFramebuffer* framebuffer = swapchain->AcquireMenuFramebuffer();
  if (!framebuffer)
  {
    manager->HideOSDLayer();
    return;
  }
  g_gfx->SetAndClearFramebuffer(framebuffer, {0.0f, 0.0f, 0.0f, 0.0f});
  m_renderer.RenderDrawData(draw_data, framebuffer->GetWidth(), framebuffer->GetHeight(),
                            {.format = framebuffer->GetColorFormat(), .write_alpha = true});
  const bool released = swapchain->ReleaseMenuTexture();
  if (saved_framebuffer)
    g_gfx->SetFramebuffer(saved_framebuffer);
  if (!released)
  {
    manager->HideOSDLayer();
    return;
  }

  const auto& views = manager->GetEyeViews();
  const auto anchor =
      PanelMath::HeadYawAnchor(views[0].pose, views[1].pose).value_or(PanelMath::YawAnchor{});
  OpenXRManager::MenuLayerDesc layer{};
  layer.pose = PanelMath::PoseInFront(anchor, 1.4f, 0.3f);
  const int image_width = static_cast<int>(std::ceil(window_width));
  const int image_height = static_cast<int>(std::ceil(window_height));
  layer.size = {image_width * 0.00095f, image_height * 0.00095f};
  layer.swapchain = swapchain->GetMenuSwapchain();
  layer.image_size = {image_width, image_height};
  manager->SetOSDLayer(layer);
}

void VRMenu::OnPresent(VideoCommon::OnScreenUI* osd)
{
  OpenXRManager* manager = g_openxr.get();
  if (!manager || !manager->GetSwapchain())
    return;
  manager->NotifyMenuPresent();

  const Common::VR::OpenXRInputSnapshot snapshot = Common::VR::OpenXRInputState::GetSnapshot();
  if (!snapshot.menu.open)
  {
    if (m_open)
      Close();
    DrawHeadsetOSD(osd);
    return;
  }
  manager->HideOSDLayer();
  if (!m_open || snapshot.menu.open_serial != m_open_serial)
    Open(snapshot.menu.open_serial);
  if (m_context_failed || m_swapchain_failed || !manager->ShouldRender())
    return;

  IOpenXRSwapchain* swapchain = manager->GetSwapchain();
  if (swapchain->GetMenuSwapchain() == XR_NULL_HANDLE &&
      !swapchain->CreateMenuSwapchain(m_panel.GetImageWidth(), CANVAS_HEIGHT))
  {
    ERROR_LOG_FMT(OPENXR, "VRMenu: could not create the menu swapchain; the menu is unavailable");
    m_swapchain_failed = true;
    return;
  }
  // A recenter puts the panel back in front of the head.
  if (m_panel.TakeRecenter(*manager))
    PlacePanel();

  std::unique_lock<std::mutex> imgui_lock =
      osd ? osd->GetImGuiLock() : std::unique_lock<std::mutex>(m_fallback_imgui_mutex);
  ScopedImGuiContext context_scope(m_context, m_implot_context);
  if (!m_context && !InitializeContext())
  {
    ERROR_LOG_FMT(OPENXR, "VRMenu: ImGui initialization failed; the menu is unavailable");
    m_context_failed = true;
    return;
  }

  const u64 now_us = Common::Timer::NowUs();
  ImGuiIO& io = ImGui::GetIO();
  io.DisplaySize = {static_cast<float>(m_panel.GetImageWidth()), static_cast<float>(CANVAS_HEIGHT)};
  // Popups and tooltips stay on the canvas, off the textures beside it.
  ImGui::GetStyle().DisplaySafeAreaPadding.x =
      static_cast<float>(m_panel.GetImageWidth() - CANVAS_WIDTH) + 4.0f;
  io.DeltaTime =
      m_last_frame_us == 0 ?
          1.0f / 60.0f :
          std::clamp(static_cast<float>(now_us - m_last_frame_us) / 1e6f, 1.0f / 240.0f, 0.25f);
  m_last_frame_us = now_us;

  m_panel.UpdateLasers(*manager, snapshot);
  FeedPick(snapshot);
  m_panel.FeedMouse(*manager, snapshot);
  ImGui::NewFrame();
  VRMenuContext context = MakeContext();
  DrawMenu(context);
  m_panel.DrawOverlay();
  if (ImGui::IsMouseClicked(ImGuiMouseButton_Left) && ImGui::IsAnyItemHovered())
    Common::VR::OpenXRInputState::PulseHaptic(m_panel.GetActiveHand(), 0.3f, 15'000'000);
  ImGui::Render();

  ImDrawData* draw_data = ImGui::GetDrawData();
  m_renderer.UpdateTextures(draw_data);

  AbstractFramebuffer* saved_framebuffer = g_gfx->GetCurrentFramebuffer();
  AbstractFramebuffer* framebuffer = swapchain->AcquireMenuFramebuffer();
  if (!framebuffer)
    return;
  g_gfx->SetAndClearFramebuffer(framebuffer, {0.0f, 0.0f, 0.0f, 0.0f});
  m_renderer.RenderDrawData(draw_data, framebuffer->GetWidth(), framebuffer->GetHeight(),
                            {.format = framebuffer->GetColorFormat(), .write_alpha = true});
  const bool released = swapchain->ReleaseMenuTexture();
  if (saved_framebuffer)
    g_gfx->SetFramebuffer(saved_framebuffer);

  if (released)
  {
    OpenXRManager::MenuLayerDesc layer{
        m_panel.GetPose(),
        m_panel.GetSize(),
        swapchain->GetMenuSwapchain(),
        {static_cast<int32_t>(CANVAS_WIDTH), static_cast<int32_t>(CANVAS_HEIGHT)}};
    layer.handle = m_panel.MakeHandleLayer(*manager, swapchain->GetMenuSwapchain());
    layer.beam_count = m_panel.MakeBeamLayers(*manager, snapshot, swapchain->GetMenuSwapchain(),
                                              m_pick_hand, GetPickLength(), &layer.beams);
    manager->SetMenuLayer(layer, m_open_serial);
  }
}
}  // namespace VR
