// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoCommon/VR/VRMenu.h"

#include <algorithm>
#include <cfloat>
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
constexpr float FONT_SIZE = 28.0f;

constexpr std::array<ImU32, 2> POINTER_COLORS{IM_COL32(255, 170, 35, 255),
                                              IM_COL32(35, 210, 255, 255)};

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

// Between the eyes, in the reference space.
XrVector3f GetHeadCenter()
{
  const auto& views = g_openxr->GetEyeViews();
  return {0.5f * (views[0].pose.position.x + views[1].pose.position.x),
          0.5f * (views[0].pose.position.y + views[1].pose.position.y),
          0.5f * (views[0].pose.position.z + views[1].pose.position.z)};
}
}  // namespace

VRMenu::VRMenu()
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
  io.DisplaySize = {static_cast<float>(IMAGE_WIDTH), static_cast<float>(CANVAS_HEIGHT)};
  // A laser pointer wobbles: be generous before a press turns into a drag.
  io.MouseDragThreshold = 12.0f;

  std::string font_path = File::GetUserPath(D_LOAD_IDX) + "OSD_Font.ttf";
  if (!File::Exists(font_path))
    font_path = File::GetSysDirectory() + DIR_SEP + RESOURCES_DIR + DIR_SEP + "OSD_Font.ttf";
  if (!File::Exists(font_path) || !io.Fonts->AddFontFromFileTTF(font_path.c_str()))
    io.Fonts->AddFontDefault();

  ImGuiStyle& style = ImGui::GetStyle();
  ImGui::StyleColorsDark(&style);
  style.ScaleAllSizes(2.0f);
  style.FontSizeBase = FONT_SIZE;
  style.WindowPadding = {24.0f, 20.0f};
  style.FramePadding = {16.0f, 10.0f};
  style.ItemSpacing = {16.0f, 14.0f};
  style.ItemInnerSpacing = {12.0f, 10.0f};
  style.FrameRounding = 10.0f;
  style.GrabRounding = 10.0f;
  style.GrabMinSize = 34.0f;
  style.TabRounding = 10.0f;
  style.ScrollbarSize = 30.0f;
  style.ScrollbarRounding = 12.0f;
  style.WindowRounding = 16.0f;
  style.Colors[ImGuiCol_WindowBg] = {0.035f, 0.045f, 0.06f, 1.0f};
  style.Colors[ImGuiCol_PopupBg] = {0.06f, 0.07f, 0.09f, 1.0f};

  return m_renderer.Initialize();
}

void VRMenu::PlacePanel()
{
  OpenXRManager* manager = g_openxr.get();
  const auto& views = manager->GetEyeViews();
  m_anchor =
      PanelMath::HeadYawAnchor(views[0].pose, views[1].pose).value_or(PanelMath::YawAnchor{});
  m_recenter_generation = manager->GetRecenterGeneration();
  constexpr float aspect = static_cast<float>(CANVAS_HEIGHT) / CANVAS_WIDTH;

  if (m_placement)
  {
    m_pose = PanelMath::FromAnchorFrame(m_anchor, m_placement->pose);
    m_size = {m_placement->width, m_placement->width * aspect};
    return;
  }

  float distance = PANEL_DISTANCE_METERS;
  // In flat-screen mode stay in front of the game panel, or the two quads would fight in depth.
  if (g_ActiveConfig.vr_flat_screen)
    distance = std::clamp(g_ActiveConfig.vr_screen_distance - 0.15f, 0.5f, PANEL_DISTANCE_METERS);

  m_pose = PanelMath::PoseInFront(m_anchor, distance, PANEL_VERTICAL_OFFSET_METERS);
  m_size = {PANEL_WIDTH_METERS, PANEL_WIDTH_METERS * aspect};
}

void VRMenu::Open(uint32_t open_serial)
{
  EndDrag();
  m_open = true;
  m_open_serial = open_serial;
  m_game_id = SConfig::GetInstance().GetGameID();
  PlacePanel();

  // Clicks and scrolling from before the menu opened are not menu input.
  const auto menu = Common::VR::OpenXRInputState::GetSnapshot().menu;
  m_seen_presses = menu.select_presses;
  m_seen_releases = menu.select_releases;
  m_seen_wheel = menu.wheel_steps;
  m_active_hand = DefaultPointerHand();
  m_reset_mouse = true;

  VRMenuContext context{m_actions, m_touched, m_game_id, g_ActiveConfig.vr_flat_screen};
  for (auto& tab : m_tabs)
    tab->OnOpen(context);
}

void VRMenu::Close()
{
  EndDrag();
  m_open = false;
  // A pick still armed ends with the menu, and the hunter's own option comes back.
  DrawPick::DisarmVRPick();
  m_pick_hand.reset();
  VRMenuContext context{m_actions, m_touched, m_game_id, g_ActiveConfig.vr_flat_screen};
  for (auto& tab : m_tabs)
    tab->OnClose(context);

  // Settings changed from the menu go to the global config file, like the desktop panes.
  // Layer::Save only writes when the layer changed.
  m_actions.RunInBackground(
      [](Core::System&) { Config::GetLayer(Config::LayerType::Base)->Save(); });
}

void VRMenu::FeedInput(const Common::VR::OpenXRInputSnapshot& snapshot)
{
  ImGuiIO& io = ImGui::GetIO();
  const Common::VR::OpenXRMenuInput& menu = snapshot.menu;
  if (m_reset_mouse)
  {
    if (m_mouse_down)
      io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
    m_mouse_down = false;
    m_reset_mouse = false;
  }

  UpdateDrag(snapshot);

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
      m_hit_position[hand] = {u * CANVAS_WIDTH, v * CANVAS_HEIGHT};
    }
    else if (PanelHandle::IsOnBar(*hit, m_size))
    {
      m_bar_hit[hand] = true;
      m_bar_hit_point[hand] = *hit;
    }
  }

  BeginDrag(snapshot);
  FeedPick(snapshot);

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
    const OpenXRManager::MenuDebugPointer debug_pointer = g_openxr->TakeMenuDebugPointer();
    if (debug_pointer.active)
    {
      io.AddMousePosEvent(debug_pointer.u * CANVAS_WIDTH, debug_pointer.v * CANVAS_HEIGHT);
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

void VRMenu::UpdateDrag(const Common::VR::OpenXRInputSnapshot& snapshot)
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
  m_drag->Update(PanelMath::ToXrPose(controller.pointer_pose), GetHeadCenter(), push_steps,
                 ImGui::GetIO().DeltaTime);
  m_pose = m_drag->GetPose();
  m_size = m_drag->GetSize();
}

void VRMenu::BeginDrag(const Common::VR::OpenXRInputSnapshot& snapshot)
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
                   m_bar_hit_point[hand], m_pose, m_size, GetHeadCenter());
    m_drag_hand = hand;
    Common::VR::OpenXRInputState::PulseHaptic(hand, 0.4f, 20'000'000);
    return;
  }
}

void VRMenu::EndDrag()
{
  if (!m_drag)
    return;
  m_placement = Placement{PanelMath::ToAnchorFrame(m_anchor, m_pose.position, m_drag->GetHeading()),
                          m_size.width};
  m_drag.reset();
}

PanelHandle::State VRMenu::GetHandleState() const
{
  if (m_drag)
    return PanelHandle::State::Grabbed;
  if (m_bar_hit[0] || m_bar_hit[1])
    return PanelHandle::State::Hovered;
  return PanelHandle::State::Idle;
}

// How far into the game the picking laser reaches: the virtual screen, where 2D elements are.
static float GetPickLength()
{
  return std::max(g_ActiveConfig.vr_screen_distance, 0.5f);
}

void VRMenu::FeedPick(const Common::VR::OpenXRInputSnapshot& snapshot)
{
  m_pick_hand.reset();
  const Common::VR::OpenXRMenuInput& menu = snapshot.menu;
  if (!DrawPick::IsVRPickArmed() || menu.binding_capture)
    return;

  // The picking laser: the active controller's while it points off the panel, else the other's.
  const auto points_off_panel = [&](size_t hand) {
    const Common::VR::OpenXRControllerState& controller = snapshot.controllers[hand];
    return controller.connected && controller.pointer_pose.valid && !m_hit[hand] &&
           !m_bar_hit[hand] && !(m_drag && m_drag_hand == hand);
  };
  const size_t other_hand = 1 - m_active_hand;
  if (points_off_panel(m_active_hand))
    m_pick_hand = m_active_hand;
  else if (points_off_panel(other_hand))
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

  if (menu.select_presses[hand] != m_seen_presses[hand])
  {
    // The trigger picks, and is not a click.
    if (point)
      DrawPick::ConfirmVRPick((*point)[0], (*point)[1]);
    m_seen_presses[hand] = menu.select_presses[hand];
    m_seen_releases[hand] = menu.select_releases[hand];
    m_pick_hand.reset();
    return;
  }
  if (point)
    DrawPick::UpdateVRHover((*point)[0], (*point)[1]);
}

uint32_t VRMenu::BuildBeams(const Common::VR::OpenXRInputSnapshot& snapshot, XrSwapchain swapchain,
                            std::array<XrCompositionLayerQuad, 2>* beams) const
{
  OpenXRManager* manager = g_openxr.get();
  const XrVector3f eye = GetHeadCenter();
  uint32_t count = 0;
  for (size_t hand = 0; hand < snapshot.controllers.size(); ++hand)
  {
    const Common::VR::OpenXRControllerState& controller = snapshot.controllers[hand];
    if (!controller.connected || !controller.pointer_pose.valid)
      continue;
    // To the panel or bar it points at (or holds); into the game while it picks; else a short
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
    else if (m_pick_hand == hand)
    {
      style = Laser::Style::Pick;
      length = GetPickLength();
    }
    (*beams)[count++] =
        Laser::MakeBeamLayer(manager->GetReferenceSpace(), swapchain,
                             Laser::GetStripRect(style, CANVAS_WIDTH, CANVAS_HEIGHT),
                             PanelMath::ToXrPose(controller.pointer_pose), length, eye);
  }
  return count;
}

void VRMenu::DrawPointers() const
{
  ImDrawList* draw_list = ImGui::GetForegroundDrawList();
  // The laser beams' texture, beside the canvas.
  Laser::DrawStrips(draw_list, static_cast<float>(CANVAS_WIDTH), static_cast<float>(CANVAS_HEIGHT));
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
  ImGui::PushFont(nullptr, FONT_SIZE * 1.3f);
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

  if (ImGui::BeginTabBar("##tabs"))
  {
    for (auto& tab : m_tabs)
    {
      if (!ImGui::BeginTabItem(tab->GetName()))
        continue;
      const float footer_height = ImGui::GetFrameHeightWithSpacing() + style.ItemSpacing.y;
      ImGui::BeginChild("##content", {0.0f, -footer_height});
      tab->Draw(context);
      ImGui::EndChild();
      ImGui::EndTabItem();
    }
    ImGui::EndTabBar();
  }

  // Footer: the last action's result, or how to use the menu.
  ImGui::Separator();
  ImGui::AlignTextToFramePadding();
  const std::string status = m_actions.GetStatus();
  if (GetHandleState() != PanelHandle::State::Idle)
    ImGui::TextDisabled("Hold the trigger to move the menu    Thumbstick: farther / nearer");
  else if (!status.empty())
    ImGui::TextUnformatted(status.c_str());
  else
    ImGui::TextDisabled("Trigger: select    Thumbstick: scroll    Left Menu: close");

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
      !swapchain->CreateMenuSwapchain(IMAGE_WIDTH, CANVAS_HEIGHT))
  {
    ERROR_LOG_FMT(OPENXR, "VRMenu: could not create the menu swapchain; the menu is unavailable");
    m_swapchain_failed = true;
    return;
  }
  if (manager->GetRecenterGeneration() != m_recenter_generation)
  {
    // A recenter puts the panel back in front of the head.
    m_drag.reset();
    m_placement.reset();
    PlacePanel();
  }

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
  io.DisplaySize = {static_cast<float>(IMAGE_WIDTH), static_cast<float>(CANVAS_HEIGHT)};
  // Popups and tooltips stay on the canvas, off the textures beside it.
  ImGui::GetStyle().DisplaySafeAreaPadding.x =
      static_cast<float>(IMAGE_WIDTH - CANVAS_WIDTH) + 4.0f;
  io.DeltaTime =
      m_last_frame_us == 0 ?
          1.0f / 60.0f :
          std::clamp(static_cast<float>(now_us - m_last_frame_us) / 1e6f, 1.0f / 240.0f, 0.25f);
  m_last_frame_us = now_us;

  FeedInput(snapshot);
  ImGui::NewFrame();
  VRMenuContext context{m_actions, m_touched, m_game_id, g_ActiveConfig.vr_flat_screen};
  DrawMenu(context);
  DrawPointers();
  PanelHandle::DrawTexture(ImGui::GetForegroundDrawList(), static_cast<float>(HANDLE_TEXTURE_LEFT),
                           GetHandleState());
  if (ImGui::IsMouseClicked(ImGuiMouseButton_Left) && ImGui::IsAnyItemHovered())
    Common::VR::OpenXRInputState::PulseHaptic(m_active_hand, 0.3f, 15'000'000);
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
        m_pose,
        m_size,
        swapchain->GetMenuSwapchain(),
        {static_cast<int32_t>(CANVAS_WIDTH), static_cast<int32_t>(CANVAS_HEIGHT)}};
    layer.handle = PanelHandle::MakeLayer(
        manager->GetReferenceSpace(), swapchain->GetMenuSwapchain(),
        PanelHandle::GetTextureRect(HANDLE_TEXTURE_LEFT), m_pose, m_size, GetHandleState());
    layer.beam_count = BuildBeams(snapshot, swapchain->GetMenuSwapchain(), &layer.beams);
    manager->SetMenuLayer(layer, m_open_serial);
  }
}
}  // namespace VR
