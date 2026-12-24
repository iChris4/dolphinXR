// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <cmath>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <imgui.h>

#include "Common/Config/Config.h"
#include "Common/Config/Layer.h"
#include "Core/Config/GraphicsSettings.h"
#include "Core/Config/MainSettings.h"
#include "Core/ConfigLoaders/VRGameConfigLoader.h"
#include "Core/ConfigManager.h"

#include "VideoCommon/VR/OpenXRManager.h"
#include "VideoCommon/VR/VRFrameRegion.h"
#include "VideoCommon/VR/VRMenuActions.h"
#include "VideoCommon/VR/VRMenuTabs.h"
#include "VideoCommon/VR/VRMenuWidgets.h"
#include "VideoCommon/VideoConfig.h"

namespace VR
{
namespace
{
using MenuWidgets::Apply;
using MenuWidgets::FloatRange;

constexpr std::array<std::pair<OpenXRTrackingMode, const char*>, 3> TRACKING_MODES{{
    {OpenXRTrackingMode::Full6DoF, "6DoF (rotation + position)"},
    {OpenXRTrackingMode::Rotation3DoF, "3DoF (rotation only)"},
    {OpenXRTrackingMode::None, "None (fixed view)"},
}};

// Flat screen: the panel takes this aspect (Graphics > General > Aspect Ratio). Stretch has no
// window to stretch to in the headset, so it behaves like Auto.
constexpr std::array<std::pair<AspectMode, const char*>, 7> ASPECT_MODES{{
    {AspectMode::Auto, "Auto"},
    {AspectMode::ForceWide, "Force 16:9"},
    {AspectMode::ForceStandard, "Force 4:3"},
    {AspectMode::Stretch, "Stretch (Auto here)"},
    {AspectMode::Custom, "Custom"},
    {AspectMode::CustomStretch, "Custom (Stretch)"},
    {AspectMode::Raw, "Raw (Square Pixels)"},
}};

constexpr std::array<std::pair<VRMenuToggleButton, const char*>, 4> MENU_BUTTONS{{
    {VRMenuToggleButton::LeftThumbstick, "Left Thumbstick Click"},
    {VRMenuToggleButton::RightThumbstick, "Right Thumbstick Click"},
    {VRMenuToggleButton::LeftMenu, "Left Menu Button"},
    {VRMenuToggleButton::Disabled, "Disabled"},
}};

constexpr std::array<std::pair<int, const char*>, 5> FORCED_VBI_FREQUENCIES{{
    {Config::GFX_VR_FORCED_VBI_FREQUENCY_AUTO, "Auto"},
    {Config::GFX_VR_FORCED_VBI_FREQUENCY_OFF, "Off"},
    {Config::GFX_VR_FORCED_VBI_FREQUENCY_72, "72 Hz"},
    {Config::GFX_VR_FORCED_VBI_FREQUENCY_90, "90 Hz"},
    {Config::GFX_VR_FORCED_VBI_FREQUENCY_120, "120 Hz"},
}};

constexpr std::array<std::pair<int, const char*>, 3> GAZE_RAM_COPIES{{
    {Config::GFX_VR_GAZE_RAM_COPIES_OFF, "Off"},
    {Config::GFX_VR_GAZE_RAM_COPIES_HEAD, "Reticle on a head-locked HUD"},
    {Config::GFX_VR_GAZE_RAM_COPIES_VIEW, "Reticle in the 3D scene"},
}};

constexpr std::array<std::pair<OpenXRMirrorView, const char*>, 4> MIRROR_VIEWS{{
    {OpenXRMirrorView::BothEyes, "Both Eyes"},
    {OpenXRMirrorView::LeftEye, "Left Eye"},
    {OpenXRMirrorView::RightEye, "Right Eye"},
    {OpenXRMirrorView::None, "None"},
}};

constexpr std::array<std::pair<OpenXRReferenceSpaceMode, const char*>, 3> REFERENCE_SPACES{{
    {OpenXRReferenceSpaceMode::Local, "Local (where the headset is)"},
    {OpenXRReferenceSpaceMode::StageHeight, "Play Space, Headset's Height"},
    {OpenXRReferenceSpaceMode::Stage, "Play Space, on the Floor"},
}};

constexpr std::array<std::pair<VRPassthroughCoverageMode, const char*>, 2> COVERAGE_MODES{{
    {VRPassthroughCoverageMode::Exact, "Exact"},
    {VRPassthroughCoverageMode::Fast, "Fast"},
}};

class VRSettingsTab final : public VRMenuTab
{
public:
  const char* GetName() const override { return "VR"; }

  void Draw(VRMenuContext& context) override
  {
    MenuWidgets::TouchedKeys* touched = &context.touched;
    DrawSaveForGameButton(context);
    if (!ImGui::BeginTabBar("##pages"))
      return;
    if (MenuWidgets::BeginPage("General"))
    {
      DrawMode(context, touched);
      DrawRendering(context, touched);
      DrawPassthrough(context, touched);
      DrawMenuOptions(touched);
      MenuWidgets::EndPage();
    }
    if (MenuWidgets::BeginPage("Screen"))
    {
      DrawScreen(context, touched);
      MenuWidgets::EndPage();
    }
    if (!context.flat_screen && MenuWidgets::BeginPage("Camera"))
    {
      DrawCamera(context, touched);
      MenuWidgets::EndPage();
    }
    if (MenuWidgets::BeginPage("Performance"))
    {
      DrawFramerate(touched);
      DrawOptimizations(context, touched);
      MenuWidgets::EndPage();
    }
    if (MenuWidgets::BeginPage("Hacks"))
    {
      DrawVRHacks(context, touched);
      MenuWidgets::EndPage();
    }
    ImGui::EndTabBar();
  }

private:
  // VR stereo or the flat screen. The switch happens at the next frame: the eye swapchains, the
  // EFB and the shaders are rebuilt for the new mode.
  static void DrawMode(const VRMenuContext& context, MenuWidgets::TouchedKeys* touched)
  {
    MenuWidgets::SectionHeader("Mode");
    // OpenGL picks its depth setup for VR stereo or the flat screen when the game starts.
    const bool locked = context.in_game && context.backend_info.api_type == APIType::OpenGL;
    ImGui::BeginDisabled(locked);
    MenuWidgets::Checkbox(
        "Flat Screen",
        locked ? "Shows the game on a flat screen in front of you instead of all around you. "
                 "OpenGL cannot switch while a game runs: change it in the settings before "
                 "starting the game." :
        context.in_game ?
                 "Shows the game on a flat screen in front of you instead of all around you. "
                 "Switches right away; the screen's 3D settings appear below it." :
                 "Shows games on a flat screen in front of you instead of all around you. The "
                 "screen's 3D settings appear below it.",
        Config::GFX_VR_FLAT_SCREEN, touched);
    ImGui::EndDisabled();

    // The flat screen's 3D, under its toggle (VR stereo renders each eye itself).
    if (Config::Get(Config::GFX_VR_FLAT_SCREEN))
    {
      ImGui::Indent();
      DrawFlatScreenStereo(touched);
      ImGui::Unindent();
    }
  }

  // Dolphin's stereoscopy (Graphics > Enhancements > Stereoscopy) for the flat screen: one image
  // per eye, with Dolphin's own depth and convergence.
  static void DrawFlatScreenStereo(MenuWidgets::TouchedKeys* touched)
  {
    const StereoMode mode = Config::Get(Config::GFX_STEREO_MODE);
    bool stereo = mode != StereoMode::Off && mode != StereoMode::OpenXR;
    if (MenuWidgets::Checkbox("3D",
                              "Stereoscopic 3D inside the flat screen. Turning it on or off "
                              "reloads the shaders.",
                              &stereo))
    {
      Config::SetBaseOrCurrent(Config::GFX_STEREO_MODE,
                               stereo ? StereoMode::SideBySide : StereoMode::Off);
      if (touched)
        touched->Add(Config::GFX_STEREO_MODE.GetLocation());
    }
    if (!stereo)
      return;

    MenuWidgets::SliderFloat(
        "Depth", "Distance between the two cameras: higher values give stronger depth.",
        Config::GFX_STEREO_DEPTH,
        {.min = 0.0f, .max = Config::GFX_STEREO_DEPTH_MAXIMUM, .step = 5.0f, .format = "%.0f"},
        Apply::Live, touched);
    MenuWidgets::SliderFloat("Convergence",
                             "Distance at which objects sit on the screen's surface: higher "
                             "values bring more of the scene out of the screen.",
                             Config::GFX_STEREO_CONVERGENCE,
                             {.min = 0.0f,
                              .max = Config::GFX_STEREO_CONVERGENCE_MAXIMUM,
                              .step = 5.0f,
                              .format = "%.0f"},
                             Apply::Live, touched);
    MenuWidgets::Checkbox("Swap Eyes", nullptr, Config::GFX_STEREO_SWAP_EYES, touched);
  }

  // The desktop's "Framerate" group.
  static void DrawFramerate(MenuWidgets::TouchedKeys* touched)
  {
    MenuWidgets::SectionHeader("Framerate");
    if (MenuWidgets::Combo<int>(
            "Forced VBI Frequency",
            "Runs the console's video timing (and its CPU with it) at this rate instead of 60 Hz "
            "while in VR, overriding the Advanced settings' VBI Frequency Override. Games that "
            "time themselves by the clock render more frames; games that count frames run faster. "
            "Auto picks the rate closest to the headset's refresh rate when the VR session "
            "starts. Set it per game.",
            Config::GFX_VR_FORCED_VBI_FREQUENCY, FORCED_VBI_FREQUENCIES, touched) &&
        Config::Get(Config::GFX_VR_AUTO_VBI_FROM_HMD))
    {
      // The legacy switch would turn Off back into 90 Hz; the desktop panes clear it too.
      Config::SetBaseOrCurrent(Config::GFX_VR_AUTO_VBI_FROM_HMD, false);
      if (touched)
        touched->Add(Config::GFX_VR_AUTO_VBI_FROM_HMD.GetLocation());
    }
    MenuWidgets::Checkbox(
        "Eager Frame Heartbeat",
        "How the VR pacing thread fills the headset's refresh rate when the game renders slower "
        "than the display. On resubmits the last frame at every headset refresh, which fills "
        "every display slot, and on PC keeps the runtime's motion smoothing (SteamVR "
        "reprojection, ASW, SSW) and its artifacts from starting. Off (the default) paces "
        "submissions to the game's frame rate so the PC runtime's motion smoothing can remove "
        "head-tracking judder.",
        Config::GFX_VR_EAGER_HEARTBEAT, touched);
    MenuWidgets::Checkbox(
        "Frame Interpolation",
        "Gives every headset refresh a new image: the last game frame drawn again from the head "
        "pose of that refresh, with moving objects blended between the game's last two frames. "
        "Costs one more drawing of the scene per refresh. The FPS statistic (Graphics > Stats) "
        "also displays its images per second (IFPS). D3D12 and Vulkan (PC), without passthrough.",
        Config::GFX_VR_FRAME_INTERPOLATION, touched);
  }

  // What the desktop's "VR Hacks" group has to make games run faster.
  static void DrawOptimizations(const VRMenuContext& context, MenuWidgets::TouchedKeys* touched)
  {
    MenuWidgets::SectionHeader("Optimizations");
    if (context.backend_info.api_type == APIType::Vulkan)
    {
      // The renderer reads this live, but the eye swapchains were created for one mode: like the
      // desktop pane, only show it while a game runs.
      ImGui::BeginDisabled(context.in_game);
      MenuWidgets::Checkbox(
          "Use Vulkan Multiview",
          "Renders both eyes through a multiview render pass instead of geometry-shader stereo "
          "expansion, which can be much faster on Quest/Adreno. NVIDIA GPUs older than the "
          "GeForce 16 and RTX 20 series always use the geometry shader: their driver renders the "
          "right eye wrongly with multiview. Can only be changed while no game is running. If "
          "unsure on Quest, leave this checked.",
          Config::GFX_VR_USE_VULKAN_MULTIVIEW, touched);
      ImGui::EndDisabled();
    }
    MenuWidgets::Checkbox(
        "Head-Rotated CPU Culling",
        "Skips draw calls that are entirely outside the view cone that follows your head, before "
        "they reach the GPU. Reduces CPU load in open areas, most noticeably on standalone "
        "headsets. If unsure, leave this checked.",
        Config::GFX_VR_HEAD_CPU_CULL, touched);
    MenuWidgets::Checkbox(
        "Non-Blocking EFB Reads",
        "When a game reads the frame buffer from the CPU (such as Super Mario Galaxy's depth "
        "reads), answers from the last completed readback instead of waiting for the newest one "
        "(up to about a frame old). Uncheck it if an effect driven by such reads (lens flares, "
        "cursors, visibility tests) misbehaves.",
        Config::GFX_VR_NONBLOCKING_EFB_ACCESS, touched);
    MenuWidgets::Checkbox(
        "Non-Blocking EFB Copies",
        "When a game waits for its frame buffer copies to reach memory (Metroid Prime 3, Super "
        "Mario Sunshine), lets it go on and writes each copy as soon as the GPU has made it "
        "(up to about a frame later) instead of stalling. Uncheck it if an effect that reads such "
        "copies (visors, goop, screen captures) misbehaves.",
        Config::GFX_VR_ASYNC_EFB_COPIES, touched);
    MenuWidgets::Checkbox(
        "Non-Blocking Perf Queries",
        "When a game reads its pixel counters right after drawing (Super Mario Sunshine's goop "
        "levels), answers a measurement the GPU has not finished with the same measurement of the "
        "previous frame instead of waiting. Uncheck it if a visibility effect (glare, flares) "
        "flickers or lags.",
        Config::GFX_VR_NONBLOCKING_PERF_QUERIES, touched);
  }

  // The rest of that group: what the picture of some games needs.
  static void DrawVRHacks(const VRMenuContext& context, MenuWidgets::TouchedKeys* touched)
  {
    MenuWidgets::Checkbox(
        "Don't Clear Screen",
        "Prevents clearing the VR eye framebuffers before rendering each frame. By default the "
        "screen is cleared to black, which prevents image trails when looking outside the "
        "rendered area. Enable this if clearing causes visual glitches in specific games.",
        Config::GFX_VR_DONT_CLEAR_SCREEN, touched);
    MenuWidgets::Checkbox(
        "Remove Cinematic Bars",
        "Expands the scissor and viewport to fill the full rendering area for perspective draws, "
        "removing cinematic letterbox bars (e.g. Metroid Prime). Disable it if it causes visual "
        "artifacts in a game.",
        Config::GFX_VR_REMOVE_BARS, touched);
    MenuWidgets::Checkbox(
        "Frame Size from XFB Copy",
        "Matches the composed scene to the EFB-to-XFB display copy without changing the game's "
        "EFB viewport. Preserves Metroid Prime Trilogy blur/visor effects and corrects Mario "
        "Golf's 480-line scene. Turn off for the legacy clear-based behavior.",
        Config::GFX_VR_FRAME_SIZE_FROM_XFB, touched);
    MenuWidgets::Checkbox(
        "Small 3D Viewports on Screen",
        "Draws 3D models rendered into small menu panes (e.g. Mario Kart: Double Dash!! character "
        "select) on the 2D virtual screen instead of head-tracking them.",
        Config::GFX_VR_PANES_ON_SCREEN, touched);
    MenuWidgets::Checkbox(
        "Detect Render-to-Texture Viewports",
        "Excludes square render-to-texture passes (shadow/environment maps) from VR reprojection "
        "so their textures don't bake in the head pose. Experimental.",
        Config::GFX_VR_DETECT_RENDER_TARGETS, touched);
    MenuWidgets::Checkbox(
        "Ortho Scissor Fix",
        "Expands the scissor to the full rendering area for orthographic VR draws, fixing 2D "
        "content clipped on the virtual screen (e.g. the Mario Kart: Double Dash!! item "
        "roulette). If unsure, leave this checked.",
        Config::GFX_VR_ORTHO_SCISSOR_FIX, touched);
    MenuWidgets::Checkbox(
        "Detect Skybox",
        "Treats objects drawn at the camera origin as a skybox and locks them to head rotation "
        "only, so the sky renders at infinity instead of a meter or two away (e.g. Metroid "
        "Prime). If unsure, leave this unchecked.",
        Config::GFX_VR_DETECT_SKYBOX, touched);
    MenuWidgets::Checkbox(
        "Skip Background Fill",
        "Skips the opaque untextured quad some games draw over the frame to colour the empty "
        "background, which lands in front of the scene in VR (Phantasy Star Online's white "
        "square). It can also skip a solid shape a game means to show: turn it on per game.",
        Config::GFX_VR_SKIP_BACKGROUND_FILL, touched);
    // One option on the desktop too: it drives both palette fixes.
    if (MenuWidgets::Checkbox(
            "Layered Palette Conversion Path",
            "Keeps Metroid Prime's thermal visor EFB copy stereo during palette conversion "
            "(Vulkan, D3D11) instead of flattening it to one eye. If unsure, leave this checked.",
            Config::GFX_VR_METROID_THERMAL_VISOR_FIX, touched))
    {
      Config::SetBaseOrCurrent(Config::GFX_VR_METROID_D3D_THERMAL_PALETTE_FIX,
                               Config::Get(Config::GFX_VR_METROID_THERMAL_VISOR_FIX));
      if (touched)
        touched->Add(Config::GFX_VR_METROID_D3D_THERMAL_PALETTE_FIX.GetLocation());
    }
    MenuWidgets::Combo<int>(
        "Screen Read-Backs",
        "Some games find what is under their reticle by reading back a small block of the screen "
        "(the scan visors of Metroid Prime 2 and 3). This reads it where the left eye shows that "
        "point: for a reticle that stays in front of your head (Prime 2) or one drawn in the "
        "game's world (Prime 3). Set it per game.",
        Config::GFX_VR_GAZE_RAM_COPIES, GAZE_RAM_COPIES, touched);
    MenuWidgets::Checkbox(
        "Screen Copies Follow Each Eye",
        "Some effects copy a small block of the screen around a point of the 3D scene and draw it "
        "back over it, distorted (the warp around Metroid Prime's charged shots). This takes and "
        "draws each eye's block where that eye sees the point. Turn it on per game.",
        Config::GFX_VR_PER_EYE_SCREEN_COPIES, touched);
    MenuWidgets::SliderInt(
        "Clear EFB (min width)",
        "Empties the copies games make of the screen when they are at least this wide (the whole "
        "screen is 640). 400 to 640 removes full-screen effects such as bloom and blur and keeps "
        "smaller copies, such as parts of the HUD. If unsure, leave this at 0 (off).",
        Config::GFX_VR_CLEAR_EFB_COPIES, Config::GFX_VR_CLEAR_EFB_MIN, Config::GFX_VR_CLEAR_EFB_MAX,
        Config::Get(Config::GFX_VR_CLEAR_EFB_COPIES) == 0 ? "Off" : "%d", touched,
        Config::GFX_VR_CLEAR_EFB_STEP);
    // Read as a game starts.
    if (!context.in_game)
    {
      MenuWidgets::Checkbox("Load Custom Shaders",
                            "Replaces the game's shaders with the files in "
                            "User/Load/Shaders/<game ID> (the desktop's Shader Hunter writes "
                            "them). If unsure, leave this unchecked.",
                            Config::GFX_VR_LOAD_CUSTOM_SHADERS, touched);
    }
  }

  static void DrawRendering(const VRMenuContext& context, MenuWidgets::TouchedKeys* touched)
  {
    MenuWidgets::SectionHeader("Rendering");

    MenuWidgets::InternalResolutionCombo(touched);

    MenuWidgets::SliderFloat(
        "Eye Resolution",
        "Size of the images sent to the headset, relative to its recommended resolution.",
        Config::GFX_VR_RESOLUTION_SCALE,
        {.min = Config::GFX_VR_RESOLUTION_SCALE_MIN,
         .max = Config::GFX_VR_RESOLUTION_SCALE_MAX,
         .step = Config::GFX_VR_RESOLUTION_SCALE_STEP,
         .format = "%.2fx"},
        Apply::OnRelease, touched);
    if (const IOpenXRSwapchain* swapchain = context.manager.GetSwapchain())
    {
      std::string size = fmt::format("{} x {} per eye", swapchain->GetEyeWidth(),
                                     swapchain->GetEyeHeight());
      const float wanted = Config::Get(Config::GFX_VR_RESOLUTION_SCALE);
      if (std::abs(wanted - context.manager.GetFailedEyeResolutionScale()) < 0.001f)
        size += "  (could not resize)";
      else if (std::abs(wanted - context.manager.GetEyeResolutionScale()) > 0.001f)
        size += "  (applying...)";
      MenuWidgets::ValueRow("Eye Buffer Size", size);
    }

    MenuWidgets::SliderFloat("VR Gamma", "Brightens dark games in the headset. 1.0 = off.",
                             Config::GFX_VR_GAMMA,
                             {.min = Config::GFX_VR_GAMMA_MIN,
                              .max = Config::GFX_VR_GAMMA_MAX,
                              .step = Config::GFX_VR_GAMMA_STEP,
                              .format = "%.1f"},
                             Apply::Live, touched);
#ifndef ANDROID
    MenuWidgets::Combo<OpenXRMirrorView>(
        "Desktop Mirror View",
        "What the game's window on the desktop shows. The headset shows both eyes anyway.",
        Config::GFX_VR_MIRROR_VIEW, MIRROR_VIEWS, touched);
#endif
  }

  static void DrawScreen(const VRMenuContext& context, MenuWidgets::TouchedKeys* touched)
  {
    if (!context.flat_screen)
    {
      MenuWidgets::Checkbox("Virtual Screen for 2D",
                            "Show 2D content (menus, HUDs, videos) on a screen in front of you "
                            "instead of stretched over the whole view.",
                            Config::GFX_VR_VIRTUAL_SCREEN, touched);
    }
    MenuWidgets::SliderFloat("Screen Distance", nullptr, Config::GFX_VR_SCREEN_DISTANCE,
                             {.min = Config::GFX_VR_SCREEN_DISTANCE_MIN,
                              .max = Config::GFX_VR_SCREEN_DISTANCE_MAX,
                              .step = Config::GFX_VR_SCREEN_DISTANCE_STEP,
                              .format = "%.1f m"},
                             Apply::Live, touched);
    MenuWidgets::SliderFloat("Screen Size", "Height of the screen.", Config::GFX_VR_SCREEN_SIZE,
                             {.min = Config::GFX_VR_SCREEN_SIZE_MIN,
                              .max = Config::GFX_VR_SCREEN_SIZE_MAX,
                              .step = Config::GFX_VR_SCREEN_SIZE_STEP,
                              .format = "%.1f m"},
                             Apply::Live, touched);
    if (context.flat_screen)
    {
      DrawFlatScreenAspect(touched);
      DrawOnScreenDisplay();
      return;
    }

    MenuWidgets::SliderFloat("Head-Locked Curvature", nullptr,
                             Config::GFX_VR_HEAD_LOCKED_CURVATURE,
                             {.min = Config::GFX_VR_HEAD_LOCKED_CURVATURE_MIN,
                              .max = Config::GFX_VR_HEAD_LOCKED_CURVATURE_MAX,
                              .step = 0.05f,
                              .format = "%.2f"},
                             Apply::Live, touched);
    MenuWidgets::SliderFloat("Screen Depth",
                             "Spreads overlapping 2D layers apart in depth. 0 = flat.",
                             Config::GFX_VR_HUD_THICKNESS,
                             {.min = Config::GFX_VR_HUD_THICKNESS_MIN,
                              .max = Config::GFX_VR_HUD_THICKNESS_MAX,
                              .step = Config::GFX_VR_HUD_THICKNESS_STEP,
                              .format = "%.2f m"},
                             Apply::Live, touched);
    MenuWidgets::Checkbox("Exact Screen Depth",
                          "Keeps the game's own depth on the virtual screen. Turn off if 2D "
                          "elements flicker (e.g. Mario Kart: Double Dash!!).",
                          Config::GFX_VR_EXACT_SCREEN_DEPTH, touched);
    MenuWidgets::Checkbox("Auto-Exclude EFB Effects",
                          "Keeps full-screen effects (bloom, motion blur, heat) off the virtual "
                          "screen and draws them over each eye. Turn off if a menu or HUD element "
                          "leaves the screen.",
                          Config::GFX_VR_AUTO_NATIVE_EFB_EFFECTS, touched);
    DrawOnScreenDisplay();
  }

  // What Dolphin itself shows on the screen.
  static void DrawOnScreenDisplay()
  {
    MenuWidgets::SectionHeader("Shown on the Screen");
    DrawScreenMessagesRow();
  }

  static void DrawCamera(const VRMenuContext& context, MenuWidgets::TouchedKeys* touched)
  {
    MenuWidgets::SliderFloat("Units per Meter",
                             "World scale: game units that make one real meter. Lower makes "
                             "the world look bigger.",
                             Config::GFX_VR_UNITS_PER_METER,
                             {.min = Config::GFX_VR_UNITS_PER_METER_MIN,
                              .max = Config::GFX_VR_UNITS_PER_METER_MAX,
                              .step = Config::GFX_VR_UNITS_PER_METER_STEP,
                              .step_ratio = 1.1f,
                              .format = "%.1f",
                              .logarithmic = true},
                             Apply::Live, touched);
    // An N64 game in Wii64 or the Virtual Console (VR::CalculateVRN64ViewRemap).
    if (HasSeenVRN64Projection() || Config::Get(Config::GFX_VR_N64_FOV) > 0.0f)
    {
      MenuWidgets::SliderFloat("N64 Field of View",
                               "The N64 game's horizontal field of view: its world looked "
                               "stretched up and too big. 0 = off, 90 = only the 4:3 correction; "
                               "move it until shapes look right (about 58 in Super Mario 64, 75 "
                               "in Perfect Dark, GoldenEye or Zelda).",
                               Config::GFX_VR_N64_FOV,
                               {.min = Config::GFX_VR_N64_FOV_MIN,
                                .max = Config::GFX_VR_N64_FOV_MAX,
                                .step = Config::GFX_VR_N64_FOV_STEP,
                                .format = "%.0f deg"},
                               Apply::Live, touched);
    }

    MenuWidgets::Checkbox("Lean Back", "Tilts the view to play comfortably while reclining.",
                          Config::GFX_VR_ENABLE_LEAN_BACK_ANGLE, touched);
    if (Config::Get(Config::GFX_VR_ENABLE_LEAN_BACK_ANGLE))
    {
      MenuWidgets::SliderFloat("Lean Back Angle", nullptr, Config::GFX_VR_LEAN_BACK_ANGLE,
                               {.min = Config::GFX_VR_LEAN_BACK_ANGLE_MIN,
                                .max = Config::GFX_VR_LEAN_BACK_ANGLE_MAX,
                                .step = 1.0f,
                                .format = "%.0f deg"},
                               Apply::Live, touched);
    }
    MenuWidgets::Checkbox("Camera Forward", nullptr, Config::GFX_VR_ENABLE_CAMERA_FORWARD,
                          touched);
    if (Config::Get(Config::GFX_VR_ENABLE_CAMERA_FORWARD))
    {
      MenuWidgets::SliderFloat("Forward Offset", nullptr, Config::GFX_VR_CAMERA_FORWARD,
                               {.min = Config::GFX_VR_CAMERA_FORWARD_MIN,
                                .max = Config::GFX_VR_CAMERA_FORWARD_MAX,
                                .step = Config::GFX_VR_CAMERA_FORWARD_STEP,
                                .format = "%.1f m"},
                               Apply::Live, touched);
    }
    MenuWidgets::Checkbox("Camera Height", nullptr, Config::GFX_VR_ENABLE_CAMERA_HEIGHT,
                          touched);
    if (Config::Get(Config::GFX_VR_ENABLE_CAMERA_HEIGHT))
    {
      MenuWidgets::SliderFloat("Height Offset", nullptr, Config::GFX_VR_CAMERA_HEIGHT,
                               {.min = Config::GFX_VR_CAMERA_HEIGHT_MIN,
                                .max = Config::GFX_VR_CAMERA_HEIGHT_MAX,
                                .step = Config::GFX_VR_CAMERA_HEIGHT_STEP,
                                .format = "%.1f m"},
                               Apply::Live, touched);
    }
    MenuWidgets::Combo<OpenXRTrackingMode>("Head Tracking", nullptr, Config::GFX_VR_TRACKING_MODE,
                                           TRACKING_MODES, touched);
    // Of the game's session, made as it starts.
    if (!context.in_game)
    {
      MenuWidgets::Combo<OpenXRReferenceSpaceMode>(
          "Reference Space",
          "Where the view starts: in front of the headset as a game starts, or in the middle of "
          "your play space, at your height or on its floor. If unsure, leave this on Local.",
          Config::GFX_VR_REFERENCE_SPACE_MODE, REFERENCE_SPACES, touched);
    }
    MenuWidgets::Checkbox("Camera Anchor",
                          "Let Camera Anchor overrides move the camera to a game element "
                          "(first-person views).",
                          Config::GFX_VR_ENABLE_CAMERA_ANCHOR, touched);
    if (Config::Get(Config::GFX_VR_ENABLE_CAMERA_ANCHOR))
    {
      MenuWidgets::SliderFloat("Camera Anchor Smoothing",
                               "Softens the anchored camera's movements. 0 follows the element "
                               "exactly, with every bob of its animation.",
                               Config::GFX_VR_CAMERA_ANCHOR_SMOOTHING,
                               {.min = Config::GFX_VR_CAMERA_ANCHOR_SMOOTHING_MIN,
                                .max = Config::GFX_VR_CAMERA_ANCHOR_SMOOTHING_MAX,
                                .step = Config::GFX_VR_CAMERA_ANCHOR_SMOOTHING_STEP,
                                .format = "%.2f"},
                               Apply::Live, touched);
    }
    MenuWidgets::Checkbox("Controller Anchor",
                          "Let Controller Anchor overrides attach game elements to your "
                          "controllers.",
                          Config::GFX_VR_ENABLE_CONTROLLER_ANCHOR, touched);
  }

  // Flat screen: the panel's aspect ratio. Its 3D is in the Graphics tab (Stereoscopy).
  static void DrawFlatScreenAspect(MenuWidgets::TouchedKeys* touched)
  {
    MenuWidgets::Combo<AspectMode>(
        "Aspect Ratio",
        "Auto picks 4:3 or 16:9 from the game: the Wii's screen setting, or what a GameCube game "
        "draws. Force a ratio when it guesses wrong.",
        Config::GFX_ASPECT_RATIO, ASPECT_MODES, touched);
  }

  static void DrawMenuOptions(MenuWidgets::TouchedKeys* touched)
  {
    MenuWidgets::SectionHeader("Menu");
    MenuWidgets::Combo<VRMenuToggleButton>(
        "Open Menu With",
        "Controller button that opens and closes this menu. With \"Disabled\" it can only be "
        "reopened from the desktop or 2D settings.",
        Config::GFX_VR_MENU_TOGGLE_BUTTON, MENU_BUTTONS, touched);
  }

  static void DrawPassthrough(const VRMenuContext& context, MenuWidgets::TouchedKeys* touched)
  {
    const bool flat_screen = context.flat_screen;
    if (!context.manager.SupportsPassthrough())
      return;
    // In VR stereo the game's empty areas become see-through, which needs the backend's
    // coverage target (Vulkan). The flat screen shows the room around its opaque panel.
    if (!flat_screen && !context.backend_info.bSupportsVRPassthroughCoverage)
      return;

    MenuWidgets::SectionHeader("Passthrough");
    if (flat_screen)
    {
      // The flat screen's own setting, on by default and saved for every game (game files do
      // not apply it): turned off, it stays off when the flat screen comes back. VR stereo
      // follows the Passthrough setting.
      MenuWidgets::Checkbox("Passthrough",
                            "Show your surroundings around the screen. On by default with the "
                            "flat screen; VR keeps its own Passthrough setting.",
                            Config::GFX_VR_FLAT_SCREEN_PASSTHROUGH, nullptr);
      return;
    }

    MenuWidgets::Checkbox("Passthrough", "Show your surroundings where the game draws nothing.",
                          Config::GFX_VR_PASSTHROUGH, touched);
    if (Config::Get(Config::GFX_VR_PASSTHROUGH))
    {
      MenuWidgets::Checkbox("Sky as Passthrough",
                            "Show your surroundings in place of the game's sky (the skybox "
                            "detection's sky).",
                            Config::GFX_VR_PASSTHROUGH_SKY, touched);
      MenuWidgets::SliderFloat("Scene Opacity", nullptr, Config::GFX_VR_PASSTHROUGH_SCENE_OPACITY,
                               {.min = Config::GFX_VR_PASSTHROUGH_SCENE_OPACITY_MIN,
                                .max = Config::GFX_VR_PASSTHROUGH_SCENE_OPACITY_MAX,
                                .step = Config::GFX_VR_PASSTHROUGH_SCENE_OPACITY_STEP,
                                .format = "%.2f"},
                               Apply::Live, touched);
      MenuWidgets::Checkbox("Reveal Unrendered Areas",
                            "Shows your surroundings wherever the game drew nothing. Off keeps "
                            "the whole picture opaque, but for the elements with a Passthrough "
                            "override. If unsure, leave this checked.",
                            Config::GFX_VR_PASSTHROUGH_REMOVE_BLACK_BG, touched);
      MenuWidgets::Checkbox("Remove Black EFB Clears",
                            "Takes the black most games fill the screen with before each frame as "
                            "not drawn. If unsure, leave this checked.",
                            Config::GFX_VR_PASSTHROUGH_REMOVE_BLACK_CLEARS, touched);
      MenuWidgets::Combo<VRPassthroughCoverageMode>(
          "Coverage Mode",
          "How Dolphin follows what the game draws. Exact keeps the game's blending; Fast is "
          "cheaper and can change some of it. If unsure, Exact.",
          Config::GFX_VR_PASSTHROUGH_COVERAGE_MODE, COVERAGE_MODES, touched);
    }
  }
};

// Graphics settings are regular game settings (GameSettings/<GameID>.ini). Host thread.
void SaveGraphicsSettingsForGame(const std::vector<Config::Location>& locations)
{
  const auto layer = Config::GetLayer(Config::LayerType::LocalGame);
  if (!layer)
    return;
  bool changed = false;
  for (const Config::Location& location : locations)
  {
    if (location.system != Config::System::GFX || location.section == "VR")
      continue;
    if (std::optional<std::string> value = Config::GetAsString(location))
      changed |= layer->Set(location, std::move(*value));
  }
  if (!changed)
    return;
  layer->Save();
  Config::OnConfigChanged();
}
}  // namespace

void DrawSaveForGameButton(VRMenuContext& context)
{
  if (context.game_id.empty())
    return;

  constexpr char SAVE[] = "Save for This Game";
  const ImVec2 line = ImGui::GetCursorPos();
  const float width = ImGui::CalcTextSize(SAVE).x + 2.0f * ImGui::GetStyle().FramePadding.x;
  ImGui::SetCursorPosX(line.x + ImGui::GetContentRegionAvail().x - width);
  ImGui::BeginDisabled(context.touched.Empty());
  if (ImGui::Button(SAVE))
  {
    std::vector<Config::Location> locations(context.touched.Get().begin(),
                                            context.touched.Get().end());
    context.actions.Run("Saving settings for this game...",
                        [locations = std::move(locations)](Core::System&) {
                          const SConfig& sconfig = SConfig::GetInstance();
                          const std::string game_id = sconfig.GetGameID();
                          const u16 revision = sconfig.GetRevision();
                          if (!ConfigLoaders::SaveCurrentVRSettingsForGame(
                                  game_id,
                                  revision == 0 ? std::nullopt : std::make_optional(revision),
                                  locations))
                          {
                            return std::string("No game is running");
                          }
                          SaveGraphicsSettingsForGame(locations);
                          return fmt::format("Saved settings for {}", game_id);
                        });
  }
  ImGui::EndDisabled();
  const std::string tooltip = fmt::format(
      "Changes here apply to every game. This keeps the VR and graphics settings you changed in "
      "this menu as this game's own settings (GameSettingsVR/{0}.ini and GameSettings/{0}.ini).",
      context.game_id);
  MenuWidgets::ItemTooltip(tooltip.c_str());
  ImGui::SetCursorPos(line);
}

void DrawScreenMessagesRow()
{
  bool shown = Config::Get(Config::GFX_VR_SHOW_MESSAGES) && Config::Get(Config::MAIN_OSD_MESSAGES);
  if (!MenuWidgets::Checkbox("Messages on the Screen",
                             "What Dolphin says while a game runs (saved states, achievements, "
                             "warnings), for a few seconds at the top left of the virtual screen, "
                             "as in the game's window on the desktop.",
                             &shown))
  {
    return;
  }
  Config::SetBaseOrCurrent(Config::GFX_VR_SHOW_MESSAGES, shown);
  if (shown)
    Config::SetBaseOrCurrent(Config::MAIN_OSD_MESSAGES, true);
}

std::unique_ptr<VRMenuTab> CreateVRSettingsTab()
{
  return std::make_unique<VRSettingsTab>();
}
}  // namespace VR
