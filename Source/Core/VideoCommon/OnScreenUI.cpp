// Copyright 2023 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoCommon/OnScreenUI.h"

#include "Common/CommonPaths.h"
#include "Common/EnumMap.h"
#include "Common/FileUtil.h"
#include "Common/Profiler.h"
#include "Common/Timer.h"

#include "Core/AchievementManager.h"
#include "Core/Config/AchievementSettings.h"
#include "Core/Config/GraphicsSettings.h"
#include "Core/Config/MainSettings.h"
#include "Core/Config/NetplaySettings.h"
#include "Core/Movie.h"
#include "Core/System.h"

#include "VideoCommon/AbstractGfx.h"
#include "VideoCommon/AbstractPipeline.h"
#include "VideoCommon/AbstractShader.h"
#include "VideoCommon/AbstractStagingTexture.h"
#include "VideoCommon/FramebufferShaderGen.h"
#include "VideoCommon/NetPlayChatUI.h"
#include "VideoCommon/NetPlayGolfUI.h"
#include "VideoCommon/OnScreenDisplay.h"
#include "VideoCommon/PerformanceMetrics.h"
#include "VideoCommon/Present.h"
#include "VideoCommon/ShaderHunter.h"
#include "VideoCommon/Statistics.h"
#include "VideoCommon/VertexManagerBase.h"
#include "VideoCommon/VideoConfig.h"

#include <inttypes.h>
#include <algorithm>
#include <mutex>
#include <string>

#include <fmt/format.h>
#include <imgui.h>
#include <implot.h>

namespace VideoCommon
{
bool OnScreenUI::Initialize(u32 width, u32 height, float scale)
{
  std::unique_lock<std::mutex> imgui_lock(m_imgui_mutex);

  if (!IMGUI_CHECKVERSION())
  {
    PanicAlertFmt("ImGui version check failed");
    return false;
  }
  if (!ImGui::CreateContext())
  {
    PanicAlertFmt("Creating ImGui context failed");
    return false;
  }
  if (!ImPlot::CreateContext())
  {
    PanicAlertFmt("Creating ImPlot context failed");
    return false;
  }

  // Don't create an ini file. TODO: Do we want this in the future?
  ImGui::GetIO().IniFilename = nullptr;
  SetScale(scale);

  if (!m_renderer.Initialize())
    return false;

  // Font defaults
  ImGuiIO& io = ImGui::GetIO();

  // User supplied font
  std::string file = File::GetUserPath(D_LOAD_IDX) + "OSD_Font.ttf";

  bool font_exists = File::Exists(file);
  if (!font_exists)
  {
    // Default supplied font
    file = File::GetSysDirectory() + DIR_SEP + RESOURCES_DIR + DIR_SEP + "OSD_Font.ttf";
    font_exists = File::Exists(file);
  }

  if (font_exists)
  {
    io.Fonts->Clear();
    io.Fonts->AddFontFromFileTTF(file.c_str());
  }

  // Setup new font management behavior
  io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures | ImGuiBackendFlags_RendererHasVtxOffset;

  if (!RecompileImGuiPipeline())
    return false;

  m_imgui_last_frame_time = Common::Timer::NowUs();
  m_ready = true;
  BeginImGuiFrameUnlocked(width, height);  // lock is already held

  return true;
}

OnScreenUI::~OnScreenUI()
{
  std::unique_lock<std::mutex> imgui_lock(m_imgui_mutex);

  ImGui::EndFrame();
  ImPlot::DestroyContext();
  ImGui::DestroyContext();
}

bool OnScreenUI::RecompileImGuiPipeline()
{
  // Pipelines are created on first use for the current backbuffer format and stereo mode.
  m_renderer.InvalidatePipelines();
  return true;
}

void OnScreenUI::BeginImGuiFrame(u32 width, u32 height)
{
  std::unique_lock<std::mutex> imgui_lock(m_imgui_mutex);
  BeginImGuiFrameUnlocked(width, height);
}

void OnScreenUI::BeginImGuiFrameUnlocked(u32 width, u32 height)
{
  m_backbuffer_width = width;
  m_backbuffer_height = height;

  const u64 current_time_us = Common::Timer::NowUs();
  const u64 time_diff_us = current_time_us - m_imgui_last_frame_time;
  const float time_diff_secs = static_cast<float>(time_diff_us / 1000000.0);
  m_imgui_last_frame_time = current_time_us;

  // Update I/O with window dimensions.
  ImGuiIO& io = ImGui::GetIO();
  io.DisplaySize =
      ImVec2(static_cast<float>(m_backbuffer_width), static_cast<float>(m_backbuffer_height));
  io.DeltaTime = time_diff_secs;

  ImGui::NewFrame();
}

void OnScreenUI::DrawImGui()
{
  m_renderer.RenderDrawData(ImGui::GetDrawData(), m_backbuffer_width, m_backbuffer_height,
                            {.format = g_presenter->GetBackbufferFormat(),
                             .use_geometry_shader = g_gfx->UseGeometryShaderForUI()});
}

// Create On-Screen-Messages
void OnScreenUI::DrawDebugText()
{
  if (Config::Get(Config::MAIN_MOVIE_SHOW_OSD))
  {
    // Position under the FPS display.
    ImGui::SetNextWindowPos(
        ImVec2(ImGui::GetIO().DisplaySize.x - ImGui::GetFontSize() * m_backbuffer_scale,
               80.f * m_backbuffer_scale),
        ImGuiCond_FirstUseEver, ImVec2(1.0f, 0.0f));
    ImGui::SetNextWindowSizeConstraints(ImVec2(5.0f * ImGui::GetFontSize() * m_backbuffer_scale,
                                               2.1f * ImGui::GetFontSize() * m_backbuffer_scale),
                                        ImGui::GetIO().DisplaySize);
    if (ImGui::Begin("Movie", nullptr, ImGuiWindowFlags_NoFocusOnAppearing))
    {
      auto& movie = Core::System::GetInstance().GetMovie();
      if (movie.IsPlayingInput())
      {
        ImGui::Text("Frame: %" PRIu64 " / %" PRIu64, movie.GetCurrentFrame(),
                    movie.GetTotalFrames());
        ImGui::Text("Input: %" PRIu64 " / %" PRIu64, movie.GetCurrentInputCount(),
                    movie.GetTotalInputCount());
      }
      else if (Config::Get(Config::MAIN_SHOW_FRAME_COUNT))
      {
        ImGui::Text("Frame: %" PRIu64, movie.GetCurrentFrame());
        if (movie.IsRecordingInput())
          ImGui::Text("Input: %" PRIu64, movie.GetCurrentInputCount());
      }
      if (Config::Get(Config::MAIN_SHOW_LAG))
        ImGui::Text("Lag: %" PRIu64 "\n", movie.GetCurrentLagCount());
      if (Config::Get(Config::MAIN_MOVIE_SHOW_INPUT_DISPLAY))
        ImGui::TextUnformatted(movie.GetInputDisplay().c_str());
      if (Config::Get(Config::MAIN_MOVIE_SHOW_RTC))
        ImGui::TextUnformatted(movie.GetRTCDisplay().c_str());
      if (Config::Get(Config::MAIN_MOVIE_SHOW_RERECORD))
        ImGui::TextUnformatted(movie.GetRerecords().c_str());
    }
    ImGui::End();
  }

  if (g_ActiveConfig.bOverlayStats)
    g_stats.Display();

  if (Config::Get(Config::GFX_SHOW_NETPLAY_MESSAGES) && g_netplay_chat_ui)
    g_netplay_chat_ui->Display();

  if (Config::Get(Config::NETPLAY_GOLF_MODE_OVERLAY) && g_netplay_golf_ui)
    g_netplay_golf_ui->Display();

  if (g_ActiveConfig.bOverlayProjStats)
    g_stats.DisplayProj();

  if (g_ActiveConfig.bOverlayScissorStats)
    g_stats.DisplayScissor();

  float shader_overlay_y = 8.0f * m_backbuffer_scale;
  const float shader_overlay_x = 8.0f * m_backbuffer_scale;
  const float shader_overlay_spacing = 4.0f * m_backbuffer_scale;

  if (g_ActiveConfig.bOverlayShaderFlags)
  {
    const auto flag_statuses = ShaderHunter::GetInstance().GetFlagStatusesForOSD();
    if (!flag_statuses.empty())
    {
      ImGui::SetNextWindowPos(ImVec2(shader_overlay_x, shader_overlay_y), ImGuiCond_Always);
      ImGui::SetNextWindowBgAlpha(0.35f);
      if (ImGui::Begin("Shader Flags", nullptr,
                       ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoInputs |
                           ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                           ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoNav |
                           ImGuiWindowFlags_AlwaysAutoResize |
                           ImGuiWindowFlags_NoFocusOnAppearing))
      {
        ImGui::TextUnformatted("Shader Flags");
        for (const auto& status : flag_statuses)
        {
          const ImVec4 color = status.is_active ? ImVec4(0.45f, 0.95f, 0.45f, 1.0f) :
                                                  ImVec4(0.65f, 0.65f, 0.65f, 1.0f);
          ImGui::TextColored(color, "%s: %s", status.flag_name.c_str(),
                             status.is_active ? "active" : "inactive");

          for (const auto& shader_name : status.impacted_shader_names)
          {
            ImGui::TextColored(ImVec4(0.85f, 0.85f, 0.85f, 1.0f), "  - %s",
                               shader_name.c_str());
          }
        }
      }
      shader_overlay_y += ImGui::GetWindowHeight() + shader_overlay_spacing;
      ImGui::End();
    }
  }

  if (g_ActiveConfig.bOverlayShaderHunting)
  {
    const auto status = ShaderHunter::GetInstance().GetHuntingStatusForOSD();
    ImGui::SetNextWindowPos(ImVec2(shader_overlay_x, shader_overlay_y), ImGuiCond_Always);
    ImGui::SetNextWindowBgAlpha(0.35f);
    if (ImGui::Begin("Shader Hunting", nullptr,
                     ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoInputs |
                         ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                         ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoNav |
                         ImGuiWindowFlags_AlwaysAutoResize |
                         ImGuiWindowFlags_NoFocusOnAppearing))
    {
      const char* option_text =
          status.option == ShaderHunter::HuntingOption::Pink ? "Pink" : "Skip";
      const char* match_text = status.match_mode == ShaderHunter::MatchMode::ShaderFamily ?
                                   "Shader Family" :
                                   "Exact Hash";
      const char* type_text = status.active_type == ShaderHunter::ShaderType::Vertex   ? "VS" :
                              status.active_type == ShaderHunter::ShaderType::Geometry ? "GS" :
                                                                                         "PS";
      ImGui::Text("Shader Hunting: %s (%s, %s)", status.enabled ? "ON" : "OFF", option_text,
                  match_text);

      if (status.selected_position >= 0 && status.selected_total > 0 && status.selected_hash != ~0ULL)
      {
        ImGui::Text("Selected: %s %d/%d  0x%016llX", type_text, status.selected_position + 1,
                    status.selected_total,
                    static_cast<unsigned long long>(status.selected_hash));
        if (status.selected_family_signature != 0)
        {
          ImGui::Text("Family: 0x%016llX",
                      static_cast<unsigned long long>(status.selected_family_signature));
        }
      }
      else
      {
        ImGui::Text("Selected: (none)");
      }

      if (status.selected_texture_hash == 0 && status.texture_filters.empty())
      {
        ImGui::TextUnformatted("Texture Hashes: (none)");
      }
      else
      {
        if (status.selected_texture_hash != 0)
        {
          const bool also_added =
              std::find(status.texture_filters.begin(), status.texture_filters.end(),
                        status.selected_texture_hash) != status.texture_filters.end();
          ImGui::TextColored(ImVec4(0.95f, 0.80f, 0.30f, 1.0f), "Current Texture: %016llX%s",
                             static_cast<unsigned long long>(status.selected_texture_hash),
                             also_added ? "  [selected + added]" : "  [selected]");
        }

        if (!status.texture_filters.empty())
        {
          ImGui::TextUnformatted("Added Texture Hashes:");

          constexpr size_t max_hashes_to_show = 4;
          for (size_t i = 0; i < status.texture_filters.size() && i < max_hashes_to_show; i++)
          {
            const u64 texture_hash = status.texture_filters[i];
            const bool is_selected = texture_hash == status.selected_texture_hash;
            ImGui::TextColored(is_selected ? ImVec4(0.95f, 0.85f, 0.35f, 1.0f) :
                                            ImVec4(0.45f, 0.95f, 0.45f, 1.0f),
                               "  %016llX%s", static_cast<unsigned long long>(texture_hash),
                               is_selected ? "  [selected + added]" : "  [added]");
          }
          if (status.texture_filters.size() > max_hashes_to_show)
          {
            ImGui::TextUnformatted(
                fmt::format("  ... (+{})", status.texture_filters.size() - max_hashes_to_show)
                    .c_str());
          }
        }
      }
    }
    ImGui::End();
  }

  const std::string profile_output = Common::Profiler::ToString();
  if (!profile_output.empty())
    ImGui::TextUnformatted(profile_output.c_str());
}

bool OnScreenUI::HasChallengesOrLeaderboards()
{
#ifdef USE_RETRO_ACHIEVEMENTS
  if (!Config::Get(Config::RA_ENABLED))
    return false;
  auto& instance = AchievementManager::GetInstance();
  std::lock_guard lg{instance.GetLock()};
  return !instance.GetActiveChallenges().empty() || !instance.GetActiveLeaderboards().empty();
#else
  return false;
#endif  // USE_RETRO_ACHIEVEMENTS
}

void OnScreenUI::DrawChallengesAndLeaderboards()
{
  if (!Config::Get(Config::MAIN_OSD_MESSAGES))
    return;
#ifdef USE_RETRO_ACHIEVEMENTS
  auto& instance = AchievementManager::GetInstance();
  std::lock_guard lg{instance.GetLock()};
  const bool challenge_indicators_enabled = Config::Get(Config::RA_CHALLENGE_INDICATORS_ENABLED);
  const bool challenges_updated = instance.AreChallengesUpdated();
  const auto& challenges = instance.GetActiveChallenges();

  if (!challenge_indicators_enabled)
  {
    if (challenges_updated)
      instance.ResetChallengesUpdated();
    if (!m_challenge_texture_map.empty())
      m_challenge_texture_map.clear();
  }
  else if (challenges_updated || m_challenge_texture_map.size() != challenges.size())
  {
    if (challenges_updated)
      instance.ResetChallengesUpdated();
    m_challenge_texture_map.clear();
    ++m_challenge_textures_serial;
    for (const auto& name : challenges)
    {
      const auto& icon = instance.GetAchievementBadge(name, false);
      const u32 width = icon.width;
      const u32 height = icon.height;
      TextureConfig tex_config(width, height, 1, 1, 1, AbstractTextureFormat::RGBA8, 0,
                               AbstractTextureType::Texture_2DArray);
      auto res = m_challenge_texture_map.insert_or_assign(name, g_gfx->CreateTexture(tex_config));
      res.first->second->Load(0, width, height, width, icon.data.data(),
                              sizeof(u32) * width * height);
    }
  }

  float leaderboard_y = ImGui::GetIO().DisplaySize.y;
  if (challenge_indicators_enabled && !m_challenge_texture_map.empty())
  {
    float scale = ImGui::GetIO().DisplaySize.y / 1024.0;
    ImGui::SetNextWindowSize(ImVec2(0, 0));
    ImGui::SetNextWindowPos(ImVec2(ImGui::GetIO().DisplaySize.x, ImGui::GetIO().DisplaySize.y), 0,
                            ImVec2(1, 1));
    if (ImGui::Begin("Challenges", nullptr,
                     ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoInputs |
                         ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                         ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoNav |
                         ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoFocusOnAppearing))
    {
      for (auto& [name, texture] : m_challenge_texture_map)
      {
        ImGui::Image(*texture.get(), ImVec2(static_cast<float>(texture->GetWidth()) * scale,
                                            static_cast<float>(texture->GetHeight()) * scale));
        ImGui::SameLine();
      }
    }
    leaderboard_y -= ImGui::GetWindowHeight();
    ImGui::End();
  }

  const auto& leaderboard_progress = instance.GetActiveLeaderboards();
  if (Config::Get(Config::RA_LEADERBOARD_TRACKER_ENABLED) && !leaderboard_progress.empty())
  {
    ImGui::SetNextWindowPos(ImVec2(ImGui::GetIO().DisplaySize.x, leaderboard_y), 0,
                            ImVec2(1.0, 1.0));
    ImGui::SetNextWindowSize(ImVec2(0.0f, 0.0f));
    if (ImGui::Begin("Leaderboards", nullptr,
                     ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoInputs |
                         ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                         ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoNav |
                         ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoFocusOnAppearing))
    {
      for (const auto& value : leaderboard_progress)
        ImGui::TextUnformatted(value.c_str());
    }
    ImGui::End();
  }
#endif  // USE_RETRO_ACHIEVEMENTS
}

void OnScreenUI::Finalize()
{
  auto lock = GetImGuiLock();

  auto& perf_metrics = Core::System::GetInstance().GetPerfMetrics();
  perf_metrics.DrawImGuiStats(m_backbuffer_scale);
  DrawDebugText();
  OSD::DrawMessages();
  DrawChallengesAndLeaderboards();
  ImGui::Render();

  // Check for font changes
  ImGuiStyle& style = ImGui::GetStyle();
  const int size = Config::Get(Config::MAIN_OSD_FONT_SIZE);
  if (size != style.FontSizeBase)
    style.FontSizeBase = static_cast<float>(size);

  // Create or update fonts.
  m_renderer.UpdateTextures(ImGui::GetDrawData());
}

std::unique_lock<std::mutex> OnScreenUI::GetImGuiLock()
{
  return std::unique_lock<std::mutex>(m_imgui_mutex);
}

void OnScreenUI::SetScale(float backbuffer_scale)
{
  SetContextScale(backbuffer_scale);
  m_backbuffer_scale = backbuffer_scale;
}

void OnScreenUI::SetContextScale(float scale)
{
  ImGui::GetIO().DisplayFramebufferScale.x = scale;
  ImGui::GetIO().DisplayFramebufferScale.y = scale;

  // ScaleAllSizes scales in-place, so calling it twice will double-apply the scale
  // Reset the style first so that the scale is applied to the base style, not an already-scaled one
  ImGuiStyle& style = ImGui::GetStyle();
  style = {};
  style.FontScaleMain = scale;
  style.WindowRounding = 7.0f;
  style.ScaleAllSizes(scale);
}

void OnScreenUI::SetKeyMap(const DolphinKeyMap& key_map)
{
  static constexpr DolphinKeyMap dolphin_to_imgui_map = {
      ImGuiKey_Tab,       ImGuiKey_LeftArrow, ImGuiKey_RightArrow, ImGuiKey_UpArrow,
      ImGuiKey_DownArrow, ImGuiKey_PageUp,    ImGuiKey_PageDown,   ImGuiKey_Home,
      ImGuiKey_End,       ImGuiKey_Insert,    ImGuiKey_Delete,     ImGuiKey_Backspace,
      ImGuiKey_Space,     ImGuiKey_Enter,     ImGuiKey_Escape,     ImGuiKey_KeypadEnter,
      ImGuiKey_A,         ImGuiKey_C,         ImGuiKey_V,          ImGuiKey_X,
      ImGuiKey_Y,         ImGuiKey_Z,
  };

  auto lock = GetImGuiLock();

  if (!ImGui::GetCurrentContext())
    return;

  m_dolphin_to_imgui_map.clear();
  for (int dolphin_key = 0; dolphin_key <= static_cast<int>(DolphinKey::Z); dolphin_key++)
  {
    const int imgui_key = dolphin_to_imgui_map[DolphinKey(dolphin_key)];
    if (imgui_key >= 0)
    {
      const int mapped_key = key_map[DolphinKey(dolphin_key)];
      m_dolphin_to_imgui_map[mapped_key & 0x1FF] = imgui_key;
    }
  }
}

void OnScreenUI::SetKey(u32 key, bool is_down, const char* chars)
{
  auto lock = GetImGuiLock();
  if (auto iter = m_dolphin_to_imgui_map.find(key); iter != m_dolphin_to_imgui_map.end())
    ImGui::GetIO().AddKeyEvent((ImGuiKey)iter->second, is_down);

  if (chars)
    ImGui::GetIO().AddInputCharactersUTF8(chars);
}

void OnScreenUI::SetMousePos(float x, float y)
{
  auto lock = GetImGuiLock();

  ImGui::GetIO().AddMousePosEvent(x, y);
}

void OnScreenUI::SetMousePress(u32 button_mask)
{
  auto lock = GetImGuiLock();

  for (size_t i = 0; i < std::size(ImGui::GetIO().MouseDown); i++)
  {
    ImGui::GetIO().AddMouseButtonEvent(static_cast<int>(i), (button_mask & (1u << i)) != 0);
  }
}

}  // namespace VideoCommon
