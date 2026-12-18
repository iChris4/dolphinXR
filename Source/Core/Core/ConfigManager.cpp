// Copyright 2008 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/ConfigManager.h"

#include <algorithm>
#include <fmt/format.h>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <variant>

#include "AudioCommon/AudioCommon.h"

#include "Common/CommonPaths.h"
#include "Common/CommonTypes.h"
#include "Common/Config/Config.h"
#include "Common/FileUtil.h"
#include "Common/IniFile.h"
#include "Common/Logging/Log.h"
#include "Common/MsgHandler.h"
#include "Common/StringUtil.h"

#include "Core/AchievementManager.h"
#include "Core/Boot/Boot.h"
#include "Core/Config/DefaultLocale.h"
#include "Core/Config/GraphicsSettings.h"
#include "Core/Config/MainSettings.h"
#include "Core/Config/SYSCONFSettings.h"
#include "Core/ConfigLoaders/GameConfigLoader.h"
#include "Core/Core.h"
#include "Core/DolphinAnalytics.h"
#include "Core/FifoPlayer/FifoDataFile.h"
#include "Core/HLE/HLE.h"
#include "Core/HW/DVD/DVDInterface.h"
#include "Core/HW/EXI/EXI_Device.h"
#include "Core/HW/GCKeyboard.h"
#include "Core/HW/GCPad.h"
#include "Core/HW/SI/SI.h"
#include "Core/HW/SI/SI_Device.h"
#include "Core/HW/Wiimote.h"
#include "Core/Host.h"
#include "Core/IOS/ES/ES.h"
#include "Core/IOS/ES/Formats.h"
#include "Core/PatchEngine.h"
#include "Core/PowerPC/PPCSymbolDB.h"
#include "Core/System.h"
#include "Core/TitleDatabase.h"
#include "Core/WC24PatchEngine.h"

#include "VideoCommon/HiresTextures.h"

#include "DiscIO/Enums.h"
#include "DiscIO/Volume.h"
#include "DiscIO/VolumeWad.h"

namespace
{
constexpr std::string_view VR_SECTION_NAME = "Graphics.VR";
constexpr std::string_view LEGACY_VR_SECTION_NAME = "GFX.VR";

using VRSettingMap = std::map<std::string, std::string, Common::CaseInsensitiveLess>;
using VRSettingSet = std::set<std::string, Common::CaseInsensitiveLess>;

static VRSettingSet s_applied_vr_settings;

static std::string GetSysVRGameINIPath(const std::string& filename)
{
  return File::GetSysDirectory() + GAMESETTINGSVR_DIR DIR_SEP + filename;
}

static bool IsVRSectionHeader(std::string_view line)
{
  if (line.size() < 3 || line.front() != '[' || line.back() != ']')
    return false;

  const std::string_view section_name = line.substr(1, line.size() - 2);
  return Common::CaseInsensitiveEquals(section_name, VR_SECTION_NAME) ||
         Common::CaseInsensitiveEquals(section_name, LEGACY_VR_SECTION_NAME);
}

static void MergeVRSettingsFromINIFile(VRSettingMap* values, const std::string& path)
{
  std::ifstream file(path);
  if (!file.is_open())
    return;

  bool in_vr_section = false;
  std::string line;
  while (std::getline(file, line))
  {
    if (!line.empty() && line.back() == '\r')
      line.pop_back();

    const std::string_view trimmed = StripWhitespace(line);
    if (trimmed.empty())
      continue;

    if (!trimmed.empty() && trimmed.front() == '[')
    {
      if (IsVRSectionHeader(trimmed))
      {
        in_vr_section = true;
        continue;
      }

      if (in_vr_section)
        break;
    }

    if (!in_vr_section)
      continue;

    if (trimmed.front() == '#' || trimmed.front() == ';' || trimmed.front() == '$' ||
        trimmed.front() == '*')
    {
      continue;
    }

    std::string key;
    std::string value;
    Common::IniFile::ParseLine(trimmed, &key, &value);
    if (!key.empty())
      values->insert_or_assign(std::move(key), std::move(value));
  }
}

static VRSettingMap LoadVRSettingsFromINI(std::string_view game_id, std::optional<u16> revision)
{
  VRSettingMap values;

  if (game_id.empty() || game_id == DEFAULT_GAME_ID)
    return values;

  for (const std::string& filename : ConfigLoaders::GetGameIniFilenames(game_id, revision))
    MergeVRSettingsFromINIFile(&values, GetSysVRGameINIPath(filename));

  for (const std::string& filename : ConfigLoaders::GetGameIniFilenames(game_id, revision))
    MergeVRSettingsFromINIFile(&values, File::GetUserPath(D_GAMESETTINGSVR_IDX) + filename);

  return values;
}

template <typename T>
static void ClearAppliedVRSetting(const char* key, const Config::Info<T>& info)
{
  if (s_applied_vr_settings.erase(key) > 0)
    Config::DeleteKey(Config::LayerType::CurrentRun, info);
}

static void ClearAppliedVRSettings(bool emulation_started)
{
  if (!emulation_started)
  {
    ClearAppliedVRSetting("EnableOpenXR", Config::GFX_VR_ENABLE_OPENXR);
    ClearAppliedVRSetting("FlatScreen", Config::GFX_VR_FLAT_SCREEN);
  }
  ClearAppliedVRSetting("UnitsPerMeter", Config::GFX_VR_UNITS_PER_METER);
  ClearAppliedVRSetting("EnableLeanBackAngle", Config::GFX_VR_ENABLE_LEAN_BACK_ANGLE);
  ClearAppliedVRSetting("LeanBackAngle", Config::GFX_VR_LEAN_BACK_ANGLE);
  ClearAppliedVRSetting("EnableCameraForward", Config::GFX_VR_ENABLE_CAMERA_FORWARD);
  ClearAppliedVRSetting("CameraForward", Config::GFX_VR_CAMERA_FORWARD);
  ClearAppliedVRSetting("EnableCameraHeight", Config::GFX_VR_ENABLE_CAMERA_HEIGHT);
  ClearAppliedVRSetting("CameraHeight", Config::GFX_VR_CAMERA_HEIGHT);
  ClearAppliedVRSetting("EnableCameraAnchor", Config::GFX_VR_ENABLE_CAMERA_ANCHOR);
  ClearAppliedVRSetting("CameraAnchorSmoothing", Config::GFX_VR_CAMERA_ANCHOR_SMOOTHING);
  ClearAppliedVRSetting("EnableControllerAnchor", Config::GFX_VR_ENABLE_CONTROLLER_ANCHOR);
  ClearAppliedVRSetting("VirtualScreen", Config::GFX_VR_VIRTUAL_SCREEN);
  ClearAppliedVRSetting("ScreenDistance", Config::GFX_VR_SCREEN_DISTANCE);
  ClearAppliedVRSetting("ScreenSize", Config::GFX_VR_SCREEN_SIZE);
  ClearAppliedVRSetting("PointerTopYawRange", Config::GFX_VR_POINTER_TOP_YAW_RANGE);
  ClearAppliedVRSetting("PointerTopPitchRange", Config::GFX_VR_POINTER_TOP_PITCH_RANGE);
  ClearAppliedVRSetting("PointerTopBarElevation", Config::GFX_VR_POINTER_TOP_BAR_ELEVATION);
  ClearAppliedVRSetting("PointerBottomYawRange", Config::GFX_VR_POINTER_BOTTOM_YAW_RANGE);
  ClearAppliedVRSetting("PointerBottomPitchRange", Config::GFX_VR_POINTER_BOTTOM_PITCH_RANGE);
  ClearAppliedVRSetting("PointerBottomBarElevation", Config::GFX_VR_POINTER_BOTTOM_BAR_ELEVATION);
  ClearAppliedVRSetting("HeadLockedCurvature", Config::GFX_VR_HEAD_LOCKED_CURVATURE);
  ClearAppliedVRSetting("DontClearScreen", Config::GFX_VR_DONT_CLEAR_SCREEN);
  ClearAppliedVRSetting("LoadCustomShaders", Config::GFX_VR_LOAD_CUSTOM_SHADERS);
  ClearAppliedVRSetting("HeadCPUCull", Config::GFX_VR_HEAD_CPU_CULL);
  ClearAppliedVRSetting("NonBlockingEFBAccess", Config::GFX_VR_NONBLOCKING_EFB_ACCESS);
  ClearAppliedVRSetting("AsyncEFBCopies", Config::GFX_VR_ASYNC_EFB_COPIES);
  ClearAppliedVRSetting("NonBlockingPerfQueries", Config::GFX_VR_NONBLOCKING_PERF_QUERIES);
  ClearAppliedVRSetting("MirrorView", Config::GFX_VR_MIRROR_VIEW);
  ClearAppliedVRSetting("ReferenceSpaceMode", Config::GFX_VR_REFERENCE_SPACE_MODE);
  ClearAppliedVRSetting("TrackingMode", Config::GFX_VR_TRACKING_MODE);
  ClearAppliedVRSetting("UseOpenXRPlaySpaceCenter", Config::GFX_VR_USE_OPENXR_PLAY_SPACE_CENTER);
  ClearAppliedVRSetting("EagerHeartbeat", Config::GFX_VR_EAGER_HEARTBEAT);
  ClearAppliedVRSetting("FrameInterpolation", Config::GFX_VR_FRAME_INTERPOLATION);
  ClearAppliedVRSetting("FrameInterpolationCameraEstimate",
                        Config::GFX_VR_FRAME_INTERPOLATION_CAMERA_ESTIMATE);
  ClearAppliedVRSetting("FrameInterpolationVertexBlends",
                        Config::GFX_VR_FRAME_INTERPOLATION_VERTEX_BLENDS);
  ClearAppliedVRSetting("ForcedVBIFrequency", Config::GFX_VR_FORCED_VBI_FREQUENCY);
  ClearAppliedVRSetting("AutoVBIFromHMD", Config::GFX_VR_AUTO_VBI_FROM_HMD);
  ClearAppliedVRSetting("ExactScreenDepth", Config::GFX_VR_EXACT_SCREEN_DEPTH);
  ClearAppliedVRSetting("AutoNativeEfbEffects", Config::GFX_VR_AUTO_NATIVE_EFB_EFFECTS);
  ClearAppliedVRSetting("HudThickness", Config::GFX_VR_HUD_THICKNESS);
  ClearAppliedVRSetting("RemoveCinematicBars", Config::GFX_VR_REMOVE_BARS);
  ClearAppliedVRSetting("FrameSizeFromXFB", Config::GFX_VR_FRAME_SIZE_FROM_XFB);
  ClearAppliedVRSetting("SmallViewportsOnScreen", Config::GFX_VR_PANES_ON_SCREEN);
  ClearAppliedVRSetting("DetectRenderTargets", Config::GFX_VR_DETECT_RENDER_TARGETS);
  ClearAppliedVRSetting("OrthoScissorFix", Config::GFX_VR_ORTHO_SCISSOR_FIX);
  ClearAppliedVRSetting("DetectSkybox", Config::GFX_VR_DETECT_SKYBOX);
  ClearAppliedVRSetting("SkyboxMaxOffset", Config::GFX_VR_SKYBOX_MAX_OFFSET);
  ClearAppliedVRSetting("SkyMaxRelativeOffset", Config::GFX_VR_SKY_MAX_RELATIVE_OFFSET);
  ClearAppliedVRSetting("SceneHUDDepth", Config::GFX_VR_SCENE_HUD_DEPTH);
  ClearAppliedVRSetting("OpenSceneWindows", Config::GFX_VR_OPEN_SCENE_WINDOWS);
  ClearAppliedVRSetting("N64FOV", Config::GFX_VR_N64_FOV);
  ClearAppliedVRSetting("SkipBackgroundFill", Config::GFX_VR_SKIP_BACKGROUND_FILL);
  ClearAppliedVRSetting("MetroidThermalVisorFix", Config::GFX_VR_METROID_THERMAL_VISOR_FIX);
  ClearAppliedVRSetting("MetroidD3DThermalPaletteFix",
                        Config::GFX_VR_METROID_D3D_THERMAL_PALETTE_FIX);
  ClearAppliedVRSetting("GazeRamCopies", Config::GFX_VR_GAZE_RAM_COPIES);
  ClearAppliedVRSetting("PerEyeScreenCopies", Config::GFX_VR_PER_EYE_SCREEN_COPIES);
  ClearAppliedVRSetting("PerEyeScreenTexCoords", Config::GFX_VR_PER_EYE_SCREEN_TEX_COORDS);
  ClearAppliedVRSetting("ClearEFBCopies", Config::GFX_VR_CLEAR_EFB_COPIES);
  ClearAppliedVRSetting("Gamma", Config::GFX_VR_GAMMA);
  ClearAppliedVRSetting("UseVulkanMultiview", Config::GFX_VR_USE_VULKAN_MULTIVIEW);
  ClearAppliedVRSetting("AndroidDirectToHMD", Config::GFX_VR_ANDROID_DIRECT_TO_HMD);
  ClearAppliedVRSetting("ResolutionScale", Config::GFX_VR_RESOLUTION_SCALE);
  ClearAppliedVRSetting("FoveationLevel", Config::GFX_VR_FOVEATION_LEVEL);
  ClearAppliedVRSetting("DynamicFoveation", Config::GFX_VR_FOVEATION_DYNAMIC);
  ClearAppliedVRSetting("FoveateEFB", Config::GFX_VR_EFB_FOVEATION);
  ClearAppliedVRSetting("Passthrough", Config::GFX_VR_PASSTHROUGH);
  ClearAppliedVRSetting("ARMode", Config::GFX_VR_PASSTHROUGH);
  ClearAppliedVRSetting("PassthroughSky", Config::GFX_VR_PASSTHROUGH_SKY);
  ClearAppliedVRSetting("PassthroughWholeSky", Config::GFX_VR_PASSTHROUGH_WHOLE_SKY);
  ClearAppliedVRSetting("PassthroughGlows", Config::GFX_VR_PASSTHROUGH_GLOWS);
  ClearAppliedVRSetting("PassthroughRemoveBlackBackground",
                        Config::GFX_VR_PASSTHROUGH_REMOVE_BLACK_BG);
  ClearAppliedVRSetting("PassthroughRemoveBlackEFBClears",
                        Config::GFX_VR_PASSTHROUGH_REMOVE_BLACK_CLEARS);
  ClearAppliedVRSetting("PassthroughSceneOpacity", Config::GFX_VR_PASSTHROUGH_SCENE_OPACITY);
  ClearAppliedVRSetting("PassthroughCoverageMode", Config::GFX_VR_PASSTHROUGH_COVERAGE_MODE);
}

template <typename T>
static void ApplyVRSetting(const VRSettingMap& values, const char* key, const Config::Info<T>& info)
{
  const auto it = values.find(key);
  if (it == values.end())
    return;

  T parsed_value{};
  if (TryParse(it->second, &parsed_value))
  {
    Config::SetCurrent(info, parsed_value);
    s_applied_vr_settings.insert(key);
  }
  else
    Config::DeleteKey(Config::LayerType::CurrentRun, info);
}

// EnableOpenXR and FlatScreen choose stereo or the flat panel when the video backend starts, so
// once emulation has started a game INI no longer changes them: a disc started from the Wii System
// Menu stays on the menu's flat panel. The user can still switch between VR stereo and the flat
// screen from the in-game VR menu (not on OpenGL, which sets up its depth for one mode at start).
static void ApplyGameVRConfigOverrides(std::string_view game_id, std::optional<u16> revision,
                                       bool emulation_started)
{
  const Config::ConfigChangeCallbackGuard guard;
  ClearAppliedVRSettings(emulation_started);
  const VRSettingMap values = LoadVRSettingsFromINI(game_id, revision);

  if (!emulation_started)
  {
    ApplyVRSetting(values, "EnableOpenXR", Config::GFX_VR_ENABLE_OPENXR);
    ApplyVRSetting(values, "FlatScreen", Config::GFX_VR_FLAT_SCREEN);
  }
  ApplyVRSetting(values, "UnitsPerMeter", Config::GFX_VR_UNITS_PER_METER);
  ApplyVRSetting(values, "EnableLeanBackAngle", Config::GFX_VR_ENABLE_LEAN_BACK_ANGLE);
  ApplyVRSetting(values, "LeanBackAngle", Config::GFX_VR_LEAN_BACK_ANGLE);
  ApplyVRSetting(values, "EnableCameraForward", Config::GFX_VR_ENABLE_CAMERA_FORWARD);
  ApplyVRSetting(values, "CameraForward", Config::GFX_VR_CAMERA_FORWARD);
  ApplyVRSetting(values, "EnableCameraHeight", Config::GFX_VR_ENABLE_CAMERA_HEIGHT);
  ApplyVRSetting(values, "CameraHeight", Config::GFX_VR_CAMERA_HEIGHT);
  ApplyVRSetting(values, "EnableCameraAnchor", Config::GFX_VR_ENABLE_CAMERA_ANCHOR);
  ApplyVRSetting(values, "CameraAnchorSmoothing", Config::GFX_VR_CAMERA_ANCHOR_SMOOTHING);
  ApplyVRSetting(values, "EnableControllerAnchor", Config::GFX_VR_ENABLE_CONTROLLER_ANCHOR);
  ApplyVRSetting(values, "VirtualScreen", Config::GFX_VR_VIRTUAL_SCREEN);
  ApplyVRSetting(values, "ScreenDistance", Config::GFX_VR_SCREEN_DISTANCE);
  ApplyVRSetting(values, "ScreenSize", Config::GFX_VR_SCREEN_SIZE);
  ApplyVRSetting(values, "PointerTopYawRange", Config::GFX_VR_POINTER_TOP_YAW_RANGE);
  ApplyVRSetting(values, "PointerTopPitchRange", Config::GFX_VR_POINTER_TOP_PITCH_RANGE);
  ApplyVRSetting(values, "PointerTopBarElevation", Config::GFX_VR_POINTER_TOP_BAR_ELEVATION);
  ApplyVRSetting(values, "PointerBottomYawRange", Config::GFX_VR_POINTER_BOTTOM_YAW_RANGE);
  ApplyVRSetting(values, "PointerBottomPitchRange", Config::GFX_VR_POINTER_BOTTOM_PITCH_RANGE);
  ApplyVRSetting(values, "PointerBottomBarElevation", Config::GFX_VR_POINTER_BOTTOM_BAR_ELEVATION);
  ApplyVRSetting(values, "HeadLockedCurvature", Config::GFX_VR_HEAD_LOCKED_CURVATURE);
  ApplyVRSetting(values, "DontClearScreen", Config::GFX_VR_DONT_CLEAR_SCREEN);
  ApplyVRSetting(values, "LoadCustomShaders", Config::GFX_VR_LOAD_CUSTOM_SHADERS);
  ApplyVRSetting(values, "HeadCPUCull", Config::GFX_VR_HEAD_CPU_CULL);
  // Older per-game files: "DisableCPUCull = True" switched VR CPU culling off.
  if (!values.contains("HeadCPUCull"))
  {
    if (const auto it = values.find("DisableCPUCull"); it != values.end())
    {
      bool disable = false;
      if (TryParse(it->second, &disable))
      {
        Config::SetCurrent(Config::GFX_VR_HEAD_CPU_CULL, !disable);
        s_applied_vr_settings.insert("HeadCPUCull");
      }
    }
  }
  ApplyVRSetting(values, "NonBlockingEFBAccess", Config::GFX_VR_NONBLOCKING_EFB_ACCESS);
  ApplyVRSetting(values, "AsyncEFBCopies", Config::GFX_VR_ASYNC_EFB_COPIES);
  ApplyVRSetting(values, "NonBlockingPerfQueries", Config::GFX_VR_NONBLOCKING_PERF_QUERIES);
  ApplyVRSetting(values, "MirrorView", Config::GFX_VR_MIRROR_VIEW);
  ApplyVRSetting(values, "ReferenceSpaceMode", Config::GFX_VR_REFERENCE_SPACE_MODE);
  ApplyVRSetting(values, "TrackingMode", Config::GFX_VR_TRACKING_MODE);
  ApplyVRSetting(values, "UseOpenXRPlaySpaceCenter", Config::GFX_VR_USE_OPENXR_PLAY_SPACE_CENTER);
  ApplyVRSetting(values, "EagerHeartbeat", Config::GFX_VR_EAGER_HEARTBEAT);
  ApplyVRSetting(values, "FrameInterpolation", Config::GFX_VR_FRAME_INTERPOLATION);
  ApplyVRSetting(values, "FrameInterpolationCameraEstimate",
                 Config::GFX_VR_FRAME_INTERPOLATION_CAMERA_ESTIMATE);
  ApplyVRSetting(values, "FrameInterpolationVertexBlends",
                 Config::GFX_VR_FRAME_INTERPOLATION_VERTEX_BLENDS);
  const bool has_forced_vbi_frequency = values.find("ForcedVBIFrequency") != values.end();
  ApplyVRSetting(values, "ForcedVBIFrequency", Config::GFX_VR_FORCED_VBI_FREQUENCY);
  if (!has_forced_vbi_frequency)
    ApplyVRSetting(values, "AutoVBIFromHMD", Config::GFX_VR_AUTO_VBI_FROM_HMD);
  ApplyVRSetting(values, "ExactScreenDepth", Config::GFX_VR_EXACT_SCREEN_DEPTH);
  ApplyVRSetting(values, "AutoNativeEfbEffects", Config::GFX_VR_AUTO_NATIVE_EFB_EFFECTS);
  ApplyVRSetting(values, "HudThickness", Config::GFX_VR_HUD_THICKNESS);
  ApplyVRSetting(values, "RemoveCinematicBars", Config::GFX_VR_REMOVE_BARS);
  ApplyVRSetting(values, "FrameSizeFromXFB", Config::GFX_VR_FRAME_SIZE_FROM_XFB);
  ApplyVRSetting(values, "SmallViewportsOnScreen", Config::GFX_VR_PANES_ON_SCREEN);
  ApplyVRSetting(values, "DetectRenderTargets", Config::GFX_VR_DETECT_RENDER_TARGETS);
  ApplyVRSetting(values, "OrthoScissorFix", Config::GFX_VR_ORTHO_SCISSOR_FIX);
  ApplyVRSetting(values, "DetectSkybox", Config::GFX_VR_DETECT_SKYBOX);
  ApplyVRSetting(values, "SkyboxMaxOffset", Config::GFX_VR_SKYBOX_MAX_OFFSET);
  ApplyVRSetting(values, "SkyMaxRelativeOffset", Config::GFX_VR_SKY_MAX_RELATIVE_OFFSET);
  ApplyVRSetting(values, "SceneHUDDepth", Config::GFX_VR_SCENE_HUD_DEPTH);
  ApplyVRSetting(values, "OpenSceneWindows", Config::GFX_VR_OPEN_SCENE_WINDOWS);
  ApplyVRSetting(values, "N64FOV", Config::GFX_VR_N64_FOV);
  ApplyVRSetting(values, "SkipBackgroundFill", Config::GFX_VR_SKIP_BACKGROUND_FILL);
  const bool has_d3d_thermal_palette_fix =
      values.find("MetroidD3DThermalPaletteFix") != values.end();
  ApplyVRSetting(values, "MetroidThermalVisorFix", Config::GFX_VR_METROID_THERMAL_VISOR_FIX);
  ApplyVRSetting(values, "MetroidD3DThermalPaletteFix",
                 Config::GFX_VR_METROID_D3D_THERMAL_PALETTE_FIX);
  if (!has_d3d_thermal_palette_fix)
  {
    const auto thermal_fix = values.find("MetroidThermalVisorFix");
    bool enabled = false;
    if (thermal_fix != values.end() && TryParse(thermal_fix->second, &enabled))
    {
      Config::SetCurrent(Config::GFX_VR_METROID_D3D_THERMAL_PALETTE_FIX, enabled);
      s_applied_vr_settings.insert("MetroidD3DThermalPaletteFix");
    }
  }
  ApplyVRSetting(values, "GazeRamCopies", Config::GFX_VR_GAZE_RAM_COPIES);
  ApplyVRSetting(values, "PerEyeScreenCopies", Config::GFX_VR_PER_EYE_SCREEN_COPIES);
  ApplyVRSetting(values, "PerEyeScreenTexCoords", Config::GFX_VR_PER_EYE_SCREEN_TEX_COORDS);
  ApplyVRSetting(values, "ClearEFBCopies", Config::GFX_VR_CLEAR_EFB_COPIES);
  ApplyVRSetting(values, "Gamma", Config::GFX_VR_GAMMA);
  ApplyVRSetting(values, "UseVulkanMultiview", Config::GFX_VR_USE_VULKAN_MULTIVIEW);
  ApplyVRSetting(values, "AndroidDirectToHMD", Config::GFX_VR_ANDROID_DIRECT_TO_HMD);
  ApplyVRSetting(values, "ResolutionScale", Config::GFX_VR_RESOLUTION_SCALE);
  ApplyVRSetting(values, "FoveationLevel", Config::GFX_VR_FOVEATION_LEVEL);
  ApplyVRSetting(values, "DynamicFoveation", Config::GFX_VR_FOVEATION_DYNAMIC);
  ApplyVRSetting(values, "FoveateEFB", Config::GFX_VR_EFB_FOVEATION);
  const bool has_passthrough = values.find("Passthrough") != values.end();
  ApplyVRSetting(values, "Passthrough", Config::GFX_VR_PASSTHROUGH);
  // Legacy key from before the XR_FB_passthrough rework.
  if (!has_passthrough)
    ApplyVRSetting(values, "ARMode", Config::GFX_VR_PASSTHROUGH);
  ApplyVRSetting(values, "PassthroughSky", Config::GFX_VR_PASSTHROUGH_SKY);
  ApplyVRSetting(values, "PassthroughWholeSky", Config::GFX_VR_PASSTHROUGH_WHOLE_SKY);
  ApplyVRSetting(values, "PassthroughGlows", Config::GFX_VR_PASSTHROUGH_GLOWS);
  ApplyVRSetting(values, "PassthroughRemoveBlackBackground",
                 Config::GFX_VR_PASSTHROUGH_REMOVE_BLACK_BG);
  ApplyVRSetting(values, "PassthroughRemoveBlackEFBClears",
                 Config::GFX_VR_PASSTHROUGH_REMOVE_BLACK_CLEARS);
  ApplyVRSetting(values, "PassthroughSceneOpacity", Config::GFX_VR_PASSTHROUGH_SCENE_OPACITY);
  ApplyVRSetting(values, "PassthroughCoverageMode", Config::GFX_VR_PASSTHROUGH_COVERAGE_MODE);
}
}  // namespace

SConfig* SConfig::m_Instance;

SConfig::SConfig()
{
  LoadDefaults();
  // Make sure we have log manager
  LoadSettings();
}

void SConfig::Init()
{
  m_Instance = new SConfig;
}

void SConfig::Shutdown()
{
  delete m_Instance;
  m_Instance = nullptr;
}

SConfig::~SConfig()
{
  SaveSettings();
}

void SConfig::SaveSettings()
{
  NOTICE_LOG_FMT(BOOT, "Saving settings to {}", File::GetUserPath(F_DOLPHINCONFIG_IDX));
  Config::Save();
}

void SConfig::LoadSettings()
{
  INFO_LOG_FMT(BOOT, "Loading Settings from {}", File::GetUserPath(F_DOLPHINCONFIG_IDX));
  Config::Load();

  const int forced_vbi_frequency = Config::Get(Config::GFX_VR_FORCED_VBI_FREQUENCY);
  const int normalized_forced_vbi_frequency =
      Config::NormalizeVRForcedVBIFrequency(forced_vbi_frequency);
  if (normalized_forced_vbi_frequency != forced_vbi_frequency)
  {
    Config::SetBase(Config::GFX_VR_FORCED_VBI_FREQUENCY, normalized_forced_vbi_frequency);
  }

  // Migrate the legacy boolean VR VBI override to the new explicit frequency setting.
  if (Config::Get(Config::GFX_VR_FORCED_VBI_FREQUENCY) == Config::GFX_VR_FORCED_VBI_FREQUENCY_OFF &&
      Config::Get(Config::GFX_VR_AUTO_VBI_FROM_HMD))
  {
    Config::SetBase(Config::GFX_VR_FORCED_VBI_FREQUENCY, Config::GFX_VR_FORCED_VBI_FREQUENCY_90);
    Config::SetBase(Config::GFX_VR_AUTO_VBI_FROM_HMD, false);
  }
}

void SConfig::ResetAllSettings()
{
  Config::ConfigChangeCallbackGuard config_guard;

  File::Delete(File::GetUserPath(F_DOLPHINCONFIG_IDX));
  File::Delete(File::GetUserPath(F_GFXCONFIG_IDX));
  File::Delete(File::GetUserPath(F_LOGGERCONFIG_IDX));
  File::Delete(File::GetUserPath(F_DUALSHOCKUDPCLIENTCONFIG_IDX));
  File::Delete(File::GetUserPath(F_FREELOOKCONFIG_IDX));
  File::Delete(File::GetUserPath(F_RETROACHIEVEMENTSCONFIG_IDX));
  File::Delete(File::GetUserPath(F_WIISYSCONF_IDX));

  for (Config::LayerType layer_type : Config::SEARCH_ORDER)
  {
    const std::shared_ptr<Config::Layer> layer = Config::GetLayer(layer_type);
    if (!layer)
      continue;
    layer->DeleteAllKeys();
  }

  Config::OnConfigChanged();
}

const std::string SConfig::GetGameID() const
{
  std::lock_guard<std::recursive_mutex> lock(m_metadata_lock);
  return m_game_id;
}

const std::string SConfig::GetGameTDBID() const
{
  std::lock_guard<std::recursive_mutex> lock(m_metadata_lock);
  return m_gametdb_id;
}

const std::string SConfig::GetGameIDElfDol() const
{
  std::lock_guard<std::recursive_mutex> lock(m_metadata_lock);
  return m_game_id_elf_dol;
}

const std::string SConfig::GetGameIDForTextures() const
{
  return GetGameIDsForTextures().front();
}

const std::vector<std::string> SConfig::GetGameIDsForTextures() const
{
  std::lock_guard<std::recursive_mutex> lock(m_metadata_lock);

  if (m_game_id_elf_dol.empty())
    return {m_game_id};

  return {fmt::format("{}-{}", m_game_id_elf_dol, m_game_id), m_game_id};
}

const std::string SConfig::GetTitleName() const
{
  std::lock_guard<std::recursive_mutex> lock(m_metadata_lock);
  return m_title_name;
}

const std::string SConfig::GetTitleDescription() const
{
  std::lock_guard<std::recursive_mutex> lock(m_metadata_lock);
  return m_title_description;
}

u64 SConfig::GetTitleID() const
{
  std::lock_guard<std::recursive_mutex> lock(m_metadata_lock);
  return m_title_id;
}

u16 SConfig::GetRevision() const
{
  std::lock_guard<std::recursive_mutex> lock(m_metadata_lock);
  return m_revision;
}

u32 SConfig::GetSimulatedMemorySize() const
{
  std::lock_guard<std::recursive_mutex> lock(m_metadata_lock);
  return m_simulated_memory_size;
}

void SConfig::ResetRunningGameMetadata()
{
  std::lock_guard<std::recursive_mutex> lock(m_metadata_lock);
  SetRunningGameMetadata("00000000", "", 0, 0, DiscIO::Region::Unknown, 0);
  SetElfDolID("");
}

void SConfig::SetRunningGameMetadata(const DiscIO::Volume& volume,
                                     const DiscIO::Partition& partition)
{
  std::lock_guard<std::recursive_mutex> lock(m_metadata_lock);

  if (partition == volume.GetGamePartition())
  {
    SetRunningGameMetadata(volume.GetGameID(), volume.GetGameTDBID(),
                           volume.GetTitleID().value_or(0), volume.GetRevision().value_or(0),
                           volume.GetRegion(), volume.GetSimulatedMemorySize());
  }
  else
  {
    SetRunningGameMetadata(volume.GetGameID(partition), volume.GetGameTDBID(partition),
                           volume.GetTitleID(partition).value_or(0),
                           volume.GetRevision(partition).value_or(0), volume.GetRegion(),
                           volume.GetSimulatedMemorySize());
  }
}

void SConfig::SetRunningGameMetadata(const IOS::ES::TMDReader& tmd, DiscIO::Platform platform)
{
  std::lock_guard<std::recursive_mutex> lock(m_metadata_lock);
  const u64 tmd_title_id = tmd.GetTitleId();

  // If we're launching a disc game, we want to read the revision from
  // the disc header instead of the TMD. They can differ.
  // (IOS HLE ES calls us with a TMDReader rather than a volume when launching
  // a disc game, because ES has no reason to be accessing the disc directly.)
  if (platform == DiscIO::Platform::WiiWAD ||
      !Core::System::GetInstance().GetDVDInterface().UpdateRunningGameMetadata(tmd_title_id))
  {
    // If not launching a disc game, just read everything from the TMD.
    SetRunningGameMetadata(tmd.GetGameID(), tmd.GetGameTDBID(), tmd_title_id, tmd.GetTitleVersion(),
                           tmd.GetRegion(), 0);
  }
}

void SConfig::SetRunningGameMetadata(const std::string& game_id)
{
  std::lock_guard<std::recursive_mutex> lock(m_metadata_lock);
  SetRunningGameMetadata(game_id, "", 0, 0, DiscIO::Region::Unknown, 0);
}

void SConfig::SetRunningGameMetadata(const std::string& game_id, const std::string& gametdb_id,
                                     u64 title_id, u16 revision, DiscIO::Region region,
                                     u32 simulated_memory_size)
{
  std::lock_guard<std::recursive_mutex> lock(m_metadata_lock);
  const bool was_changed = m_game_id != game_id || m_gametdb_id != gametdb_id ||
                           m_title_id != title_id || m_revision != revision ||
                           m_simulated_memory_size != simulated_memory_size;
  m_game_id = game_id;
  m_gametdb_id = gametdb_id;
  m_title_id = title_id;
  m_revision = revision;
  m_simulated_memory_size = simulated_memory_size;

  if (game_id.length() == 6)
  {
    m_debugger_game_id = game_id;
  }
  else if (title_id != 0)
  {
    m_debugger_game_id =
        fmt::format("{:08X}_{:08X}", static_cast<u32>(title_id >> 32), static_cast<u32>(title_id));
  }
  else
  {
    m_debugger_game_id.clear();
  }

  if (!was_changed)
    return;

  if (game_id == "00000000")
  {
    m_title_name.clear();
    m_title_description.clear();
    return;
  }

  AchievementManager::GetInstance().CloseGame();

  const Core::TitleDatabase title_database;
  auto& system = Core::System::GetInstance();
  const DiscIO::Language language = GetLanguageAdjustedForRegion(system.IsWii(), region);
  m_title_name = title_database.GetTitleName(m_gametdb_id, language);
  m_title_description = title_database.Describe(m_gametdb_id, language);
  NOTICE_LOG_FMT(CORE, "Active title: {}", m_title_description);
  Host_TitleChanged();

  const bool is_running_or_starting = Core::IsRunningOrStarting(system);
  if (is_running_or_starting)
    Core::UpdateTitle(system);

  Config::AddLayer(ConfigLoaders::GenerateGlobalGameConfigLoader(game_id, revision));
  Config::AddLayer(ConfigLoaders::GenerateLocalGameConfigLoader(game_id, revision));
  ApplyGameVRConfigOverrides(game_id, revision == 0 ? std::nullopt : std::make_optional(revision),
                             is_running_or_starting);

  if (is_running_or_starting)
    DolphinAnalytics::Instance().ReportGameStart();
}

void SConfig::ReloadGameVRConfigOverrides()
{
  std::lock_guard<std::recursive_mutex> lock(m_metadata_lock);
  ApplyGameVRConfigOverrides(m_game_id,
                             m_revision == 0 ? std::nullopt : std::make_optional(m_revision),
                             Core::IsRunningOrStarting(Core::System::GetInstance()));
}

void SConfig::SetElfDolID(const std::string& game_id)
{
  std::lock_guard<std::recursive_mutex> lock(m_metadata_lock);
  m_game_id_elf_dol = game_id;
}

void SConfig::OnESTitleChanged()
{
  auto& system = Core::System::GetInstance();
  Pad::LoadConfig();
  Keyboard::LoadConfig();
  if (system.IsWii() && !Config::Get(Config::MAIN_BLUETOOTH_PASSTHROUGH_ENABLED))
  {
    Wiimote::LoadConfig();
  }

  ReloadTextures(system);
}

void SConfig::OnTitleDirectlyBooted(const Core::CPUThreadGuard& guard)
{
  auto& system = guard.GetSystem();
  if (!Core::IsRunningOrStarting(system))
    return;

  auto& ppc_symbol_db = system.GetPPCSymbolDB();

  if (ppc_symbol_db.LoadMapOnBoot(guard))
    Host_PPCSymbolsChanged();
  HLE::Reload(system);

  PatchEngine::Reload(system);
  WC24PatchEngine::Reload();

  // Note: Wii is handled by ES title change
  if (!system.IsWii())
  {
    ReloadTextures(system);
  }
}

void SConfig::ReloadTextures(Core::System& system)
{
  Pad::GenerateDynamicInputTextures();
  Keyboard::GenerateDynamicInputTextures();
  if (system.IsWii() && !Config::Get(Config::MAIN_BLUETOOTH_PASSTHROUGH_ENABLED))
  {
    Wiimote::GenerateDynamicInputTextures();
  }

  HiresTexture::Update();
}

void SConfig::LoadDefaults()
{
  bBootToPause = false;

  auto& system = Core::System::GetInstance();
  system.SetIsWii(false);
  system.SetIsTriforce(false);

  ResetRunningGameMetadata();
}

// Static method to make a simple game ID for elf/dol files
std::string SConfig::MakeGameID(std::string_view file_name)
{
  size_t lastdot = file_name.find_last_of(".");
  if (lastdot == std::string::npos)
    return "ID-" + std::string(file_name);
  return "ID-" + std::string(file_name.substr(0, lastdot));
}

struct SetGameMetadata
{
  SetGameMetadata(SConfig* config_, Core::System& system_, DiscIO::Region* region_)
      : config(config_), system(system_), region(region_)
  {
  }
  bool operator()(const BootParameters::Disc& disc) const
  {
    *region = disc.volume->GetRegion();
    system.SetIsWii(disc.volume->GetVolumeType() == DiscIO::Platform::WiiDisc);
    system.SetIsTriforce(disc.volume->GetVolumeType() == DiscIO::Platform::Triforce);
    config->m_disc_booted_from_game_list = true;
    config->SetRunningGameMetadata(*disc.volume, disc.volume->GetGamePartition());
    return true;
  }

  bool operator()(const BootParameters::Executable& executable) const
  {
    if (!executable.reader->IsValid())
      return false;

    *region = DiscIO::Region::Unknown;
    system.SetIsWii(executable.reader->IsWii());

    // Strip the .elf/.dol file extension and directories before the name
    SplitPath(executable.path, nullptr, &config->m_debugger_game_id, nullptr);

    // Set DOL/ELF game ID appropriately
    std::string executable_path = executable.path;
    constexpr char BACKSLASH = '\\';
    constexpr char FORWARDSLASH = '/';
    std::ranges::replace(executable_path, BACKSLASH, FORWARDSLASH);
    const std::string made_game_id = SConfig::MakeGameID(PathToFileName(executable_path));
    config->SetRunningGameMetadata(made_game_id);
    config->SetElfDolID(made_game_id);

    Host_TitleChanged();

    return true;
  }

  bool operator()(const DiscIO::VolumeWAD& wad) const
  {
    if (!wad.GetTMD().IsValid())
    {
      PanicAlertFmtT("This WAD is not valid.");
      return false;
    }
    if (!IOS::ES::IsChannel(wad.GetTMD().GetTitleId()))
    {
      PanicAlertFmtT("This WAD is not bootable.");
      return false;
    }

    const IOS::ES::TMDReader& tmd = wad.GetTMD();
    *region = tmd.GetRegion();
    system.SetIsWii(true);
    config->SetRunningGameMetadata(tmd, DiscIO::Platform::WiiWAD);

    return true;
  }

  bool operator()(const BootParameters::NANDTitle& nand_title) const
  {
    IOS::HLE::Kernel ios;
    const IOS::ES::TMDReader tmd = ios.GetESCore().FindInstalledTMD(nand_title.id);
    if (!tmd.IsValid() || !IOS::ES::IsChannel(nand_title.id))
    {
      PanicAlertFmtT("This title cannot be booted.");
      return false;
    }

    *region = tmd.GetRegion();
    system.SetIsWii(true);
    config->SetRunningGameMetadata(tmd, DiscIO::Platform::WiiWAD);

    return true;
  }

  bool operator()(const BootParameters::IPL& ipl) const
  {
    *region = ipl.region;
    system.SetIsWii(false);
    Host_TitleChanged();

    return true;
  }

  bool operator()(const BootParameters::DFF& dff) const
  {
    std::unique_ptr<FifoDataFile> dff_file(FifoDataFile::Load(dff.dff_path, true));
    if (!dff_file)
      return false;

    *region = DiscIO::Region::NTSC_U;
    system.SetIsWii(dff_file->GetIsWii());

    const std::string& game_id = dff_file->GetGameId();
    if (game_id == DEFAULT_GAME_ID)
    {
      Host_TitleChanged();
    }
    else
    {
      config->SetRunningGameMetadata(game_id);
    }

    return true;
  }

private:
  SConfig* config;
  Core::System& system;
  DiscIO::Region* region;
};

bool SConfig::SetPathsAndGameMetadata(Core::System& system, const BootParameters& boot)
{
  system.SetIsMIOS(false);
  m_disc_booted_from_game_list = false;
  if (!std::visit(SetGameMetadata(this, system, &m_region), boot.parameters))
    return false;

  if (m_region == DiscIO::Region::Unknown)
    m_region = Config::Get(Config::MAIN_FALLBACK_REGION);

  if (system.IsTriforce())
    m_region = DiscIO::Region::DEV;

  // Set up paths
  const std::string region_dir = Config::GetDirectoryForRegion(Config::ToGameCubeRegion(m_region));
  m_strSRAM = File::GetUserPath(F_GCSRAM_IDX);
  m_strBootROM = Config::GetBootROMPath(region_dir);

  return true;
}

DiscIO::Language SConfig::GetCurrentLanguage(bool wii) const
{
  DiscIO::Language language;
  if (wii)
    language = static_cast<DiscIO::Language>(Config::Get(Config::SYSCONF_LANGUAGE));
  else
    language = DiscIO::FromGameCubeLanguage(Config::Get(Config::MAIN_GC_LANGUAGE));

  // Get rid of invalid values (probably doesn't matter, but might as well do it)
  if (language > DiscIO::Language::Unknown || language < DiscIO::Language::Japanese)
    language = DiscIO::Language::Unknown;
  return language;
}

DiscIO::Language SConfig::GetLanguageAdjustedForRegion(bool wii, DiscIO::Region region) const
{
  const DiscIO::Language language = GetCurrentLanguage(wii);

  if (!wii && region == DiscIO::Region::NTSC_K)
    region = DiscIO::Region::NTSC_J;  // NTSC-K only exists on Wii, so use a fallback

  if (!wii && region == DiscIO::Region::NTSC_J && language == DiscIO::Language::English)
    return DiscIO::Language::Japanese;  // English and Japanese both use the value 0 in GC SRAM

  if (!Config::Get(Config::MAIN_OVERRIDE_REGION_SETTINGS))
  {
    if (region == DiscIO::Region::NTSC_J)
      return DiscIO::Language::Japanese;

    if (region == DiscIO::Region::NTSC_U && language != DiscIO::Language::English &&
        (!wii || (language != DiscIO::Language::French && language != DiscIO::Language::Spanish)))
    {
      return DiscIO::Language::English;
    }

    if (region == DiscIO::Region::PAL &&
        (language < DiscIO::Language::English || language > DiscIO::Language::Dutch))
    {
      return DiscIO::Language::English;
    }

    if (region == DiscIO::Region::NTSC_K)
      return DiscIO::Language::Korean;
  }

  return language;
}

Common::IniFile SConfig::LoadDefaultGameIni() const
{
  return LoadDefaultGameIni(GetGameID(), m_revision);
}

Common::IniFile SConfig::LoadLocalGameIni() const
{
  return LoadLocalGameIni(GetGameID(), m_revision);
}

Common::IniFile SConfig::LoadGameIni() const
{
  return LoadGameIni(GetGameID(), m_revision);
}

Common::IniFile SConfig::LoadDefaultGameIni(std::string_view id, std::optional<u16> revision)
{
  Common::IniFile game_ini;
  for (const std::string& filename : ConfigLoaders::GetGameIniFilenames(id, revision))
    game_ini.Load(File::GetSysDirectory() + GAMESETTINGS_DIR DIR_SEP + filename, true);
  return game_ini;
}

Common::IniFile SConfig::LoadLocalGameIni(std::string_view id, std::optional<u16> revision)
{
  Common::IniFile game_ini;
  for (const std::string& filename : ConfigLoaders::GetGameIniFilenames(id, revision))
    game_ini.Load(File::GetUserPath(D_GAMESETTINGS_IDX) + filename, true);
  return game_ini;
}

Common::IniFile SConfig::LoadGameIni(std::string_view id, std::optional<u16> revision)
{
  Common::IniFile game_ini;
  for (const std::string& filename : ConfigLoaders::GetGameIniFilenames(id, revision))
    game_ini.Load(File::GetSysDirectory() + GAMESETTINGS_DIR DIR_SEP + filename, true);
  for (const std::string& filename : ConfigLoaders::GetGameIniFilenames(id, revision))
    game_ini.Load(File::GetUserPath(D_GAMESETTINGS_IDX) + filename, true);
  return game_ini;
}

std::string SConfig::GetGameTDBImageRegionCode(bool wii, DiscIO::Region region) const
{
  switch (region)
  {
  case DiscIO::Region::NTSC_J:
  {
    // Taiwanese games share the Japanese region code however their title ID ends with 'W'.
    // GameTDB differentiates the covers using the code "ZH".
    if (m_game_id.size() >= 4 && m_game_id.at(3) == 'W')
      return "ZH";

    return "JA";
  }
  case DiscIO::Region::NTSC_U:
    return "US";
  case DiscIO::Region::NTSC_K:
    return "KO";
  case DiscIO::Region::PAL:
  {
    const auto user_lang = GetCurrentLanguage(wii);
    switch (user_lang)
    {
    case DiscIO::Language::German:
      return "DE";
    case DiscIO::Language::French:
      return "FR";
    case DiscIO::Language::Spanish:
      return "ES";
    case DiscIO::Language::Italian:
      return "IT";
    case DiscIO::Language::Dutch:
      return "NL";
    case DiscIO::Language::English:
    default:
      return "EN";
    }
  }
  default:
    return "EN";
  }
}
