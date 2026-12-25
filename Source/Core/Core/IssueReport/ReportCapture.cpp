// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/IssueReport/ReportCapture.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <exception>
#include <mutex>
#include <set>

#include <fmt/format.h>

#include "Common/Config/Config.h"
#include "Common/Config/Layer.h"
#include "Common/FileUtil.h"
#include "Common/Image.h"
#include "Common/StringUtil.h"
#include "Common/Version.h"
#include "Core/AgentServer/AgentServer.h"
#include "Core/AgentServer/CallGate.h"
#include "Core/AgentServer/LogBuffer.h"
#include "Core/AgentServer/ToolHelpers.h"
#include "Core/AgentServer/ToolRegistry.h"
#include "Core/AgentServer/Tools/Tools.h"
#include "Core/Config/FreeLookSettings.h"
#include "Core/Config/GraphicsSettings.h"
#include "Core/Config/MainSettings.h"
#include "Core/ConfigLoaders/GameConfigLoader.h"
#include "Core/ConfigManager.h"
#include "Core/Movie.h"
#include "Core/NetPlayProto.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/State.h"
#include "Core/System.h"
#include "Core/VRPatch/VRPatch.h"
#include "VideoCommon/FreeLookCamera.h"
#include "VideoCommon/PerformanceMetrics.h"
#include "VideoCommon/VR/AgentCapture.h"
#include "VideoCommon/VR/AgentVideoJobs.h"
#include "VideoCommon/VR/DrawPick.h"
#include "VideoCommon/VR/FrameInterpolation.h"
#include "VideoCommon/VR/OpenXRManager.h"
#include "VideoCommon/VideoBackendBase.h"
#include "VideoCommon/VideoConfig.h"

namespace IssueReport
{
namespace
{
using namespace std::chrono_literals;

constexpr u32 SCREENSHOT_MAX_WIDTH = 1920;
constexpr u32 INTERPOLATION_MAX_WIDTH = 1280;
constexpr const char* PENDING_DIR = ".pending";

// Pending folders of the captures alive in this process (CleanPendingFolders keeps them).
std::mutex s_pending_mutex;
std::set<std::string> s_pending_folders;
std::atomic<u32> s_pending_counter{0};

std::string EyeSuffix(u32 eye)
{
  return eye == 0 ? "" : "-right";
}

std::string ImageLabel(std::string_view name)
{
  if (name == "screenshot")
    return "Screenshot";
  if (name == "previous")
    return "Frame before (game)";
  if (name == "game")
    return "Next frame (game)";
  if (name == "frame")
    return "Next frame (interpolation's replay)";
  if (name.starts_with("w"))
  {
    const float weight = static_cast<float>(std::atof(std::string(name.substr(1)).c_str()));
    return fmt::format("Interpolated {:.0f} %", weight * 100.0f);
  }
  return std::string(name);
}

bool SavePng(const std::string& path, const Image& image)
{
  return File::CreateFullPath(path) &&
         Common::SavePNG(path, image.rgb.data(), Common::ImageByteFormat::RGB, image.width,
                         image.height, image.width * 3);
}

void WriteText(Capture& capture, const std::string& relative, std::string_view text)
{
  const std::string path = capture.folder + "/" + relative;
  if (!File::CreateFullPath(path) || !File::WriteStringToFile(path, text))
    capture.warnings.push_back(fmt::format("{} could not be written.", relative));
}

// The picture the presenter shows next, read at a present. A paused game outside a VR session
// presents nothing until a frame step.
std::shared_ptr<VR::AgentCapture::EyeCapture> TakeScreenshot()
{
  auto eyes = std::make_shared<VR::AgentCapture::EyeCapture>();
  auto done = std::make_shared<std::atomic<bool>>(false);
  VR::AgentVideoJobs::Post([eyes, done] {
    *eyes = VR::AgentCapture::CaptureEyeImages(SCREENSHOT_MAX_WIDTH, true, true);
    done->store(true);
  });
  if (!AgentServer::WaitUntil([&done] { return done->load(); }, 300ms))
  {
    AgentServer::AdvanceFrames(1);
    AgentServer::WaitUntil([&done] { return done->load(); }, 5s);
  }
  return done->load() ? eyes : nullptr;
}

void AddEyeImages(Capture& capture, const VR::AgentCapture::EyeCapture& eyes)
{
  for (const VR::AgentCapture::EyeImage& eye : eyes.images)
  {
    capture.images.push_back({.name = "screenshot",
                              .label = ImageLabel("screenshot"),
                              .eye = eye.layer,
                              .width = eye.width,
                              .height = eye.height,
                              .rgb = eye.rgb});
  }
  capture.stereo = eyes.layers > 1;
}

std::string_view CPUCoreName(PowerPC::CPUCore core)
{
  switch (core)
  {
  case PowerPC::CPUCore::Interpreter:
    return "Interpreter";
  case PowerPC::CPUCore::JIT64:
    return "JIT x86-64";
  case PowerPC::CPUCore::JITARM64:
    return "JIT ARM64";
  case PowerPC::CPUCore::CachedInterpreter:
    return "Cached Interpreter";
  case PowerPC::CPUCore::StaticRecomp:
    return "Static Recompiler";
  }
  return "?";
}

std::string_view OSName()
{
#if defined(ANDROID)
  return "Android";
#elif defined(_WIN32)
  return "Windows";
#elif defined(__APPLE__)
  return "macOS";
#elif defined(__linux__)
  return "Linux";
#else
  return "other";
#endif
}

// Settings that may hold paths, accounts, addresses or secrets are left out of a report: by their
// name, and any value that looks like a path or an address.
bool IsPrivateSetting(std::string_view section, std::string_view key, std::string_view value)
{
  if (value.contains('\\') || value.contains(":/") || value.starts_with('/') ||
      value.starts_with('~') || value.contains('@'))
  {
    return true;
  }
  std::string lower = std::string(section) + "." + std::string(key);
  std::ranges::transform(lower, lower.begin(),
                         [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  static constexpr std::array<std::string_view, 15> PRIVATE = {
      "path", "dir", "folder", "token",   "password", "secret",    "user", "account",
      "mac",  "bba", "serial", "address", "iso",      "apploader", "root"};
  return std::ranges::any_of(PRIVATE,
                             [&lower](std::string_view word) { return lower.contains(word); });
}

bool IsReportedSection(Config::System system, std::string_view section)
{
  if (system == Config::System::GFX)
    return true;
  if (system == Config::System::Main)
    return section == "Core" || section == "DSP" || section == "Display";
  return false;
}

std::string DumpSettings()
{
  static constexpr std::array<std::pair<Config::LayerType, std::string_view>, 7> LAYERS = {{
      {Config::LayerType::Base, "Base (the user's Dolphin.ini, GFX.ini)"},
      {Config::LayerType::CommandLine, "Command line"},
      {Config::LayerType::GlobalGame, "Game INIs (Sys)"},
      {Config::LayerType::LocalGame, "Game INIs (the user's)"},
      {Config::LayerType::Movie, "Movie"},
      {Config::LayerType::Netplay, "NetPlay"},
      {Config::LayerType::CurrentRun, "Current run (VR per-game values, the agent's session)"},
  }};
  std::string text = "Graphics settings, and Main's Core, DSP and Display sections, by layer (a "
                     "later layer wins). Paths, accounts and addresses are left out.\n";
  for (const auto& [type, name] : LAYERS)
  {
    const std::shared_ptr<Config::Layer> layer = Config::GetLayer(type);
    if (!layer)
      continue;
    std::string lines;
    for (const auto& [location, value] : layer->GetLayerMap())
    {
      if (!value || !IsReportedSection(location.system, location.section) ||
          IsPrivateSetting(location.section, location.key, *value))
      {
        continue;
      }
      lines += fmt::format("{}.{}.{} = {}\n", Config::GetSystemName(location.system),
                           location.section, location.key, *value);
    }
    text += fmt::format("\n[{}]\n{}", name, lines.empty() ? "(nothing)\n" : lines);
  }
  return text;
}

std::string DumpPatches(const std::string& game_id, u16 revision)
{
  std::string text;
  for (const VRPatch::PatchInfo& patch : VRPatch::ListPatches(game_id, revision))
  {
    const char* origin = patch.origin == VRPatch::PatchOrigin::Sys  ? "Sys" :
                         patch.origin == VRPatch::PatchOrigin::User ? "User" :
                                                                      "agent session";
    text +=
        fmt::format("{} ({}{}): {}, {}{}\n", patch.id, origin,
                    patch.overrides_sys ? ", replaces the Sys file" : "",
                    patch.enabled ? "enabled" : "disabled", VRPatch::PatchStateName(patch.state),
                    patch.status.empty() ? "" : " - " + patch.status);
    if (patch.manifest)
      text += fmt::format("  version {}\n", patch.manifest->version);
    for (const auto& [key, value] : patch.values)
      text += fmt::format("  {} = {}\n", key, value);
    if (patch.average_us > 0)
      text += fmt::format("  {:.0f} us per field (max {:.0f})\n", patch.average_us, patch.max_us);
  }
  return text.empty() ? "No VR patch for this game.\n" : text;
}

void CopyGameInis(Capture& capture)
{
  const std::vector<std::string> names =
      ConfigLoaders::GetGameIniFilenames(capture.game_id, capture.revision);
  for (const auto& [index, folder] : {std::pair{D_GAMESETTINGS_IDX, "GameSettings"},
                                      std::pair{D_GAMESETTINGSVR_IDX, "GameSettingsVR"}})
  {
    for (const std::string& name : names)
    {
      const std::string source = File::GetUserPath(index) + name;
      if (!File::Exists(source))
        continue;
      const std::string destination = fmt::format("{}/config/{}/{}", capture.folder, folder, name);
      if (!File::CreateFullPath(destination) || !File::CopyRegularFile(source, destination))
        capture.warnings.push_back(fmt::format("{}/{} could not be copied.", folder, name));
    }
  }
}

std::string DumpLog()
{
  const AgentServer::LogBuffer* buffer = AgentServer::Server::GetInstance().GetLogBuffer();
  if (!buffer)
    return "No log ring.\n";
  std::string text = "The log lines the enabled log types let through (View > Show Log "
                     "Configuration), oldest first.\n\n";
  for (const AgentServer::LogBuffer::Line& line : buffer->GetLines(0))
  {
    text += line.text;
    text += '\n';
  }
  return text;
}

void CollectFacts(Capture& capture, const std::string& speed)
{
  auto& facts = capture.facts;
  std::string backend = g_video_backend ? g_video_backend->GetDisplayName() : "?";
  const int adapter = Config::Get(Config::GFX_ADAPTER);
  if (adapter >= 0 && adapter < static_cast<int>(g_backend_info.Adapters.size()))
    backend += fmt::format(" on {}", g_backend_info.Adapters[adapter]);
  else if (!g_backend_info.AdapterName.empty())
    backend += fmt::format(" on {}", g_backend_info.AdapterName);
  facts.emplace_back("Video backend", backend);

  std::string mode = "no OpenXR session (monitor)";
  if (g_ActiveConfig.stereo_mode == StereoMode::OpenXR)
    mode = "VR, both eyes (OpenXR)";
  else if (g_ActiveConfig.vr_flat_screen)
    mode = "VR, the game on a flat screen (\"Launch games in VR\" off)";
  else if (g_ActiveConfig.VRSessionActive())
    mode = "VR session, mono";
  facts.emplace_back("Mode", mode);
  if (VR::g_openxr && !VR::g_openxr->GetRuntimeName().empty())
  {
    facts.emplace_back("OpenXR runtime", VR::g_openxr->GetRuntimeName());
    facts.emplace_back("Headset", VR::g_openxr->GetSystemName());
    const float refresh = VR::g_openxr->GetStartupDisplayRefreshRateHz();
    if (refresh > 0.0f)
      facts.emplace_back("Headset refresh rate", fmt::format("{:.0f} Hz", refresh));
    const auto size = VR::g_openxr->GetEyeImageSize();
    if (size[0] > 0)
      facts.emplace_back("Eye images", fmt::format("{}x{}", size[0], size[1]));
  }
  facts.emplace_back("Internal resolution",
                     fmt::format("{}x native", Config::Get(Config::GFX_EFB_SCALE)));
  facts.emplace_back("Emulated CPU",
                     fmt::format("{}, {}",
                                 Config::Get(Config::MAIN_CPU_THREAD) ? "dual core" : "single core",
                                 CPUCoreName(Config::Get(Config::MAIN_CPU_CORE))));
  facts.emplace_back("Immediate XFB", Config::Get(Config::GFX_HACK_IMMEDIATE_XFB) ? "on" : "off");
  // Free Look (Options > Free Look Settings): a moved camera moves every perspective draw, a game's
  // menu drawn in perspective too. Its camera is saved in savestates.
  if (Config::Get(Config::FREE_LOOK_ENABLED))
  {
    const bool moved = g_freelook_camera.GetView().data != Common::Matrix44::Identity().data ||
                       !(g_freelook_camera.GetFieldOfViewMultiplier() == Common::Vec2{1, 1});
    facts.emplace_back("Free Look", moved ? "on, its camera moved (its Reset View hotkey puts it "
                                            "back)" :
                                            "on, its camera in place");
  }
  std::string interpolation = VR::FrameInterpolation::GetStatusText();
  interpolation = interpolation.substr(0, interpolation.find('\n'));
  constexpr std::string_view PREFIX = "Frame interpolation: ";
  if (interpolation.starts_with(PREFIX))
    interpolation = interpolation.substr(PREFIX.size());
  while (!interpolation.empty() && interpolation.back() == '.')
    interpolation.pop_back();
  facts.emplace_back("Frame interpolation", interpolation);
  facts.emplace_back("Speed before the report", speed);
  facts.emplace_back("System", std::string(OSName()));
}

void WriteCaptureFiles(Capture& capture)
{
  for (const Image& image : capture.images)
  {
    const std::string relative =
        image.name == "screenshot" ?
            fmt::format("screenshot{}.png", EyeSuffix(image.eye)) :
            fmt::format("interpolation/{}{}.png", image.name, EyeSuffix(image.eye));
    if (!SavePng(capture.folder + "/" + relative, image))
      capture.warnings.push_back(fmt::format("{} could not be written.", relative));
  }

  if (const auto& frame = capture.frame)
  {
    WriteText(capture, "capture/summary.txt", AgentServer::SummarizeCapturedFrame(*frame));
    std::string draws = "Every draw of the captured frame (the frame after the screenshot, "
                        "whose draw-ID map the pins use), in order.\n\n";
    for (const VR::AgentCapture::DrawRecord& draw : frame->draws)
    {
      if (draw.frame == 0)
        draws += VR::AgentCapture::FormatDrawRow(draw) + "\n";
    }
    WriteText(capture, "capture/draws.txt", draws);
    std::string copies = "The captured frame's EFB copies, in order.\n\n";
    for (const VR::AgentCapture::CopyRecord& copy : frame->copies)
      copies += VR::AgentCapture::FormatCopyRow(copy) + "\n";
    WriteText(capture, "capture/copies.txt", copies);

    const VR::AgentCapture::DrawIdMap& map = frame->id_map;
    if (map.HasMap())
    {
      for (u32 layer = 0; layer < map.layers; ++layer)
      {
        Image image{.name = "idmap", .eye = layer, .width = map.width, .height = map.height};
        image.rgb.resize(size_t{map.width} * map.height * 3);
        for (u32 y = 0; y < map.height; ++y)
        {
          for (u32 x = 0; x < map.width; ++x)
          {
            const u32 id = map.Get(layer, x, y);
            const u32 value = id == VR::AgentCapture::DrawIdMap::NO_DRAW ? 0 : id + 1;
            u8* pixel = &image.rgb[(size_t{y} * map.width + x) * 3];
            pixel[0] = static_cast<u8>(value >> 16);
            pixel[1] = static_cast<u8>(value >> 8);
            pixel[2] = static_cast<u8>(value);
          }
        }
        const std::string relative = fmt::format("capture/idmap{}.png", EyeSuffix(layer));
        if (!SavePng(capture.folder + "/" + relative, image))
          capture.warnings.push_back(fmt::format("{} could not be written.", relative));
      }
      WriteText(capture, "capture/idmap.txt",
                fmt::format("idmap.png: the draw on top at each native EFB pixel ({}x{}), as its "
                            "index + 1 in 24-bit RGB (R high, B low; 0: nothing drawn). The "
                            "pictures show the EFB rectangle ({},{}) to ({},{}).\n",
                            map.width, map.height, map.xfb_left, map.xfb_top, map.xfb_right,
                            map.xfb_bottom));
    }
  }

  if (const auto& diagnostics = capture.interpolation)
  {
    std::string text = diagnostics->summary + "\n";
    if (!diagnostics->error.empty())
      text += "Error: " + diagnostics->error + "\n";
    text += "\nEach draw: #index (..last piece), blend, the rule that decided it, its partner in "
            "the frame before and the identity that paired them, camera group, what it is, "
            "view-space position, identities.\n\n";
    for (const VR::FrameInterpolation::DrawDiagnostic& draw : diagnostics->draws)
    {
      text += draw.first_index == draw.last_index ?
                  fmt::format("#{} {}\n", draw.first_index, draw.text) :
                  fmt::format("#{}..{} {}\n", draw.first_index, draw.last_index, draw.text);
    }
    WriteText(capture, "interpolation/draws.txt", text);
  }
  WriteText(capture, "interpolation/status.txt", VR::FrameInterpolation::GetStatusText());

  WriteText(capture, "config/settings.txt", DumpSettings());
  WriteText(capture, "config/patches.txt", DumpPatches(capture.game_id, capture.revision));
  CopyGameInis(capture);
  WriteText(capture, "log.txt", DumpLog());
}

// A 3x5 digit font for the pin numbers.
constexpr std::array<std::array<u8, 5>, 10> DIGITS = {{
    {0b111, 0b101, 0b101, 0b101, 0b111},
    {0b010, 0b110, 0b010, 0b010, 0b111},
    {0b111, 0b001, 0b111, 0b100, 0b111},
    {0b111, 0b001, 0b111, 0b001, 0b111},
    {0b101, 0b101, 0b111, 0b001, 0b001},
    {0b111, 0b100, 0b111, 0b001, 0b111},
    {0b111, 0b100, 0b111, 0b101, 0b111},
    {0b111, 0b001, 0b001, 0b001, 0b001},
    {0b111, 0b101, 0b111, 0b101, 0b111},
    {0b111, 0b101, 0b111, 0b001, 0b111},
}};

struct Canvas
{
  std::vector<u8>& rgb;
  int width;
  int height;

  void Set(int x, int y, std::array<u8, 3> color)
  {
    if (x < 0 || y < 0 || x >= width || y >= height)
      return;
    u8* pixel = &rgb[(static_cast<size_t>(y) * width + x) * 3];
    pixel[0] = color[0];
    pixel[1] = color[1];
    pixel[2] = color[2];
  }
  void Fill(int x0, int y0, int x1, int y1, std::array<u8, 3> color)
  {
    for (int y = y0; y < y1; ++y)
    {
      for (int x = x0; x < x1; ++x)
        Set(x, y, color);
    }
  }
  void Ring(int cx, int cy, int radius, int thickness, std::array<u8, 3> color)
  {
    const int outer = radius * radius;
    const int inner = (radius - thickness) * (radius - thickness);
    for (int y = -radius; y <= radius; ++y)
    {
      for (int x = -radius; x <= radius; ++x)
      {
        const int d = x * x + y * y;
        if (d <= outer && d >= inner)
          Set(cx + x, cy + y, color);
      }
    }
  }
  void Frame(int x0, int y0, int x1, int y1, int thickness, std::array<u8, 3> color)
  {
    Fill(x0, y0, x1, y0 + thickness, color);
    Fill(x0, y1 - thickness, x1, y1, color);
    Fill(x0, y0, x0 + thickness, y1, color);
    Fill(x1 - thickness, y0, x1, y1, color);
  }
  // The number on a dark label whose top left is (x, y).
  void Number(int x, int y, u32 number, int scale)
  {
    const std::string digits = std::to_string(number);
    const int label_w = (static_cast<int>(digits.size()) * 4 + 1) * scale;
    const int label_h = 7 * scale;
    Fill(x, y, x + label_w, y + label_h, {0, 0, 0});
    for (size_t i = 0; i < digits.size(); ++i)
    {
      const auto& glyph = DIGITS[digits[i] - '0'];
      for (int row = 0; row < 5; ++row)
      {
        for (int col = 0; col < 3; ++col)
        {
          if (!(glyph[row] & (0b100 >> col)))
            continue;
          const int px = x + (1 + static_cast<int>(i) * 4 + col) * scale;
          const int py = y + (1 + row) * scale;
          Fill(px, py, px + scale, py + scale, {255, 230, 0});
        }
      }
    }
  }
};
}  // namespace

const Image* Capture::FindImage(std::string_view name, u32 eye) const
{
  const auto it = std::ranges::find_if(
      images, [&](const Image& image) { return image.name == name && image.eye == eye; });
  return it != images.end() ? &*it : nullptr;
}

std::shared_ptr<Capture> CaptureReport(const CaptureOptions& options, std::string* error)
{
  auto capture = std::make_shared<Capture>();
  try
  {
    std::optional<AgentServer::CallGate::Ticket> ticket;
    if (options.enter_gate)
    {
      AgentServer::CallGate::RunningCall busy;
      ticket =
          AgentServer::Server::GetInstance().GetCallGate().Enter("issue_report", "", &busy, 5s);
      if (!ticket)
      {
        throw AgentServer::ToolError(
            fmt::format("The agent's {} call is running: try again when it is done.", busy.tool));
      }
    }
    AgentServer::RequireGame();
    if (NetPlay::IsNetPlayRunning())
      throw AgentServer::ToolError("Issue reports are not available during NetPlay.");

    capture->created = GetLocalTimeString();
    const SConfig& config = SConfig::GetInstance();
    capture->game_id = config.GetGameID();
    capture->game_title = config.GetTitleName();
    capture->revision = config.GetRevision();
    if (options.recording)
    {
      capture->folder = options.recording->folder;
      capture->recording = options.recording;
    }
    else
    {
      capture->folder = CreatePendingFolder(capture->created);
    }

    auto& system = AgentServer::GetSystem();
    const PerformanceMetrics& metrics = system.GetPerfMetrics();
    // GetSpeed is a fraction (1: full speed); just after a load or a pause it can read far off.
    const double speed_fraction = metrics.GetSpeed();
    std::string speed = fmt::format("{:.1f} FPS, {:.1f} VPS", metrics.GetFPS(), metrics.GetVPS());
    if (speed_fraction > 0.0 && speed_fraction < 10.0)
      speed += fmt::format(" ({:.0f} % speed)", speed_fraction * 100.0);
    AgentServer::PauseEmulation();

    // The savestate first: the picture is taken at the next present, the frame after it is
    // captured.
    if (system.GetMovie().IsMovieActive())
    {
      capture->warnings.push_back("No savestate: a movie is recording or playing.");
    }
    else
    {
      try
      {
        AgentServer::RequireSavestatesAllowed();
        State::SaveOptions save_options;
        save_options.wait_for_completion = true;
        State::SaveAs(system, capture->folder + "/state.sav", save_options);
        if (!File::Exists(capture->folder + "/state.sav"))
          capture->warnings.push_back("The savestate was not written (see log.txt).");
      }
      catch (const std::exception& e)
      {
        capture->warnings.push_back(fmt::format("No savestate: {}", e.what()));
      }
    }

    auto eyes = std::make_shared<VR::AgentCapture::EyeCapture>();
    auto eyes_taken = std::make_shared<std::atomic<bool>>(false);
    VR::FrameInterpolation::DiagnosticsRequest request{.weights = options.weights,
                                                       .max_width = INTERPOLATION_MAX_WIDTH};
    try
    {
      capture->frame = AgentServer::CaptureFrameForReport(
          10s,
          [eyes, eyes_taken] {
            *eyes = VR::AgentCapture::CaptureEyeImages(SCREENSHOT_MAX_WIDTH, true, true);
            eyes_taken->store(true);
          },
          request);
      auto diagnostics = VR::FrameInterpolation::GetLastDiagnostics();
      if (diagnostics && diagnostics->id == capture->frame->id)
        capture->interpolation = std::move(diagnostics);
      else
        capture->warnings.push_back("Frame interpolation's diagnostics did not arrive.");
      if (!capture->frame->id_map.HasMap())
      {
        capture->warnings.push_back(
            fmt::format("No draw-ID map: {}", capture->frame->id_map_error.empty() ?
                                                  "the pass did not run" :
                                                  capture->frame->id_map_error));
      }
    }
    catch (const std::exception& e)
    {
      capture->warnings.push_back(
          fmt::format("No per-draw capture (pins keep their place only): {}", e.what()));
    }

    if (eyes_taken->load() && eyes->error.empty())
    {
      AddEyeImages(*capture, *eyes);
    }
    else if (const auto screenshot = TakeScreenshot(); screenshot && screenshot->error.empty())
    {
      AddEyeImages(*capture, *screenshot);
    }
    else
    {
      capture->warnings.push_back(
          fmt::format("No screenshot: {}", screenshot ? screenshot->error :
                                                        std::string("the video thread did not "
                                                                    "present a frame")));
    }

    if (capture->interpolation)
    {
      if (!capture->interpolation->error.empty())
      {
        capture->warnings.push_back(
            fmt::format("Frame interpolation: {}", capture->interpolation->error));
      }
      for (const VR::FrameInterpolation::DiagnosticImage& image : capture->interpolation->images)
      {
        capture->images.push_back({.name = image.name,
                                   .label = ImageLabel(image.name),
                                   .eye = image.layer,
                                   .width = image.width,
                                   .height = image.height,
                                   .rgb = image.rgb});
      }
    }

    CollectFacts(*capture, speed);
    if (capture->recording)
      capture->facts.emplace_back("Recording", DescribeRecording(*capture->recording));
    WriteCaptureFiles(*capture);
    if (capture->images.empty() && !capture->frame)
      throw AgentServer::ToolError("Neither a picture nor the frame's draws could be captured.");
    return capture;
  }
  catch (const std::exception& e)
  {
    if (error)
      *error = e.what();
    if (!options.recording)
      DiscardCapture(*capture);
    return nullptr;
  }
}

std::string CreatePendingFolder(const std::string& created)
{
  std::string stamp = created;
  std::erase_if(stamp, [](char c) { return c == '-' || c == ':'; });
  std::ranges::replace(stamp, ' ', '-');
  std::string folder =
      fmt::format("{}{}/{}-{}", GetReportsDirectory(), PENDING_DIR, stamp, s_pending_counter++);
  if (!File::CreateDirs(folder))
    throw AgentServer::ToolError(fmt::format("Cannot create {}.", folder));
  std::lock_guard lock(s_pending_mutex);
  s_pending_folders.insert(folder);
  return folder;
}

void DeletePendingFolder(const std::string& folder)
{
  if (folder.empty())
    return;
  File::DeleteDirRecursively(folder);
  std::lock_guard lock(s_pending_mutex);
  s_pending_folders.erase(folder);
}

const VR::AgentCapture::DrawRecord* FindDrawAt(const Capture& capture, u32 eye, float u, float v)
{
  if (!capture.frame)
    return nullptr;
  return VR::DrawPick::FindDrawAt(*capture.frame, eye, u, v);
}

void ResolvePin(const Capture& capture, Pin& pin)
{
  const float u = pin.box ? (pin.u + pin.u2) * 0.5f : pin.u;
  const float v = pin.box ? (pin.v + pin.v2) * 0.5f : pin.v;
  pin.draw = -1;
  pin.draw_row.clear();
  // A recording frame has no draw-ID map.
  if (pin.frame >= 0)
    return;
  const VR::AgentCapture::DrawRecord* draw = FindDrawAt(capture, pin.eye, u, v);
  if (!draw)
    return;
  pin.draw = draw->index;
  pin.draw_row = VR::AgentCapture::FormatDrawRow(*draw);
  if (capture.interpolation && draw->frame == 0)
  {
    if (const auto* row = capture.interpolation->FindDraw(static_cast<u32>(draw->index)))
      pin.draw_row += " | interpolation: " + row->text;
  }
}

DrawMask GetDrawMask(const Capture& capture, u32 eye, s64 draw)
{
  DrawMask mask;
  if (!capture.frame || !capture.frame->id_map.HasMap() || draw < 0)
    return mask;
  const VR::AgentCapture::DrawIdMap& map = capture.frame->id_map;
  const s32 width = map.xfb_right - map.xfb_left;
  const s32 height = map.xfb_bottom - map.xfb_top;
  if (width <= 0 || height <= 0)
    return mask;
  mask.width = static_cast<u32>(width);
  mask.height = static_cast<u32>(height);
  mask.cells.resize(size_t{mask.width} * mask.height);
  const u32 layer = std::min(eye, map.layers - 1);
  for (u32 y = 0; y < mask.height; ++y)
  {
    for (u32 x = 0; x < mask.width; ++x)
    {
      const auto pixel = VR::AgentCapture::MapImagePointToDrawIdPixel(map, (x + 0.5f) / mask.width,
                                                                      (y + 0.5f) / mask.height);
      if (pixel && map.Get(layer, (*pixel)[0], (*pixel)[1]) == static_cast<u32>(draw))
        mask.cells[size_t{y} * mask.width + x] = 1;
    }
  }
  return mask;
}

std::vector<u8> DrawPins(const Image& image, const std::vector<Pin>& pins)
{
  std::vector<u8> rgb = image.rgb;
  Canvas canvas{rgb, static_cast<int>(image.width), static_cast<int>(image.height)};
  const int scale = std::max(2, static_cast<int>(image.width) / 320);
  const int radius = std::max(8, static_cast<int>(image.width) / 60);
  for (const Pin& pin : pins)
  {
    if (pin.eye != image.eye || pin.frame >= 0)
      continue;
    const int x = static_cast<int>(pin.u * image.width);
    const int y = static_cast<int>(pin.v * image.height);
    if (pin.box)
    {
      const int x2 = static_cast<int>(pin.u2 * image.width);
      const int y2 = static_cast<int>(pin.v2 * image.height);
      const int left = std::min(x, x2);
      const int top = std::min(y, y2);
      const int right = std::max(x, x2);
      const int bottom = std::max(y, y2);
      canvas.Frame(left - 1, top - 1, right + 1, bottom + 1, scale + 2, {0, 0, 0});
      canvas.Frame(left, top, right, bottom, scale, {255, 230, 0});
      canvas.Number(left, std::max(0, top - 7 * scale), pin.number, scale);
    }
    else
    {
      canvas.Ring(x, y, radius + 1, scale + 2, {0, 0, 0});
      canvas.Ring(x, y, radius, scale, {255, 230, 0});
      canvas.Fill(x - 1, y - 1, x + 2, y + 2, {255, 230, 0});
      canvas.Number(x + radius, y - radius - 7 * scale / 2, pin.number, scale);
    }
  }
  return rgb;
}

bool SaveReport(Capture& capture, Report& report, std::string* error)
{
  report.created = capture.created;
  report.game_id = capture.game_id;
  report.game_title = capture.game_title;
  report.revision = capture.revision;
  report.build = Common::GetScmDescStr();
  report.commit = Common::GetScmRevGitStr();
  report.branch = Common::GetScmBranchStr();
  report.facts = capture.facts;
  report.warnings = capture.warnings;
  report.has_recording = capture.recording.has_value();
  if (StripWhitespace(report.title).empty())
    report.title = "Untitled";

  if (!capture.saved)
  {
    const std::string base = GetReportsDirectory() +
                             GetGameFolderName(capture.game_id, capture.game_title) + "/" +
                             GetReportFolderName(capture.created, report.title);
    std::string folder = base;
    for (int n = 2; File::Exists(folder); ++n)
      folder = fmt::format("{} ({})", base, n);
    if (!File::CreateFullPath(folder) || !File::Rename(capture.folder, folder))
    {
      if (error)
        *error = fmt::format("Cannot move the report to {}.", folder);
      return false;
    }
    {
      std::lock_guard lock(s_pending_mutex);
      s_pending_folders.erase(capture.folder);
    }
    capture.folder = folder;
    capture.saved = true;
  }
  report.folder = capture.folder;

  File::DeleteDirRecursively(capture.folder + "/pins");
  for (Pin& pin : report.pins)
  {
    ResolvePin(capture, pin);
    std::string text =
        pin.frame >= 0 ?
            fmt::format("Pin {}, recording frame {}{} ({}): {}\n", pin.number, pin.frame,
                        pin.percent != 0 ? fmt::format(" + {} %", pin.percent) : std::string(),
                        GetPinFrameFile(pin), pin.note.empty() ? "(no note)" : pin.note) :
            fmt::format("Pin {}, {}: {}\n", pin.number, pin.eye == 0 ? "left eye" : "right eye",
                        pin.note.empty() ? "(no note)" : pin.note);
    text +=
        pin.box ?
            fmt::format("A box from {:.1f}%,{:.1f}% to {:.1f}%,{:.1f}% of the picture "
                        "(its centre picks the draw).\n\n",
                        pin.u * 100.0f, pin.v * 100.0f, pin.u2 * 100.0f, pin.v2 * 100.0f) :
            fmt::format("At {:.1f}%,{:.1f}% of the picture.\n\n", pin.u * 100.0f, pin.v * 100.0f);
    const auto& frame = capture.frame;
    const VR::AgentCapture::DrawRecord* draw = nullptr;
    if (frame && pin.draw >= 0)
    {
      for (const VR::AgentCapture::DrawRecord& record : frame->draws)
      {
        if (record.frame == 0 && static_cast<s64>(record.index) == pin.draw)
        {
          draw = &record;
          break;
        }
      }
    }
    if (pin.frame >= 0)
    {
      text += fmt::format("No draw: the recording's frames have no draw-ID map. {} shows the "
                          "pin.\n",
                          GetPinMarkedFile(pin));
    }
    else if (draw)
    {
      text += "The draw on top there in the draw-ID map (the frame after the screenshot):\n\n";
      text += AgentServer::DescribeCapturedDraw(*frame, *draw, capture.interpolation.get());
    }
    else
    {
      text += frame && frame->id_map.HasMap() ? "Nothing is drawn there in the draw-ID map.\n" :
                                                "No draw-ID map: the draw is unknown.\n";
    }
    WriteText(capture, fmt::format("pins/{}.txt", pin.number), text);
  }

  for (u32 eye = 0; eye < 2; ++eye)
  {
    const Image* screenshot = capture.FindImage("screenshot", eye);
    if (!screenshot)
      continue;
    const std::string path =
        fmt::format("{}/screenshot-marked{}.png", capture.folder, EyeSuffix(eye));
    const bool has_pins = std::ranges::any_of(
        report.pins, [eye](const Pin& pin) { return pin.eye == eye && pin.frame < 0; });
    if (!has_pins)
    {
      File::Delete(path, File::IfAbsentBehavior::NoConsoleWarning);
      continue;
    }
    Image marked = *screenshot;
    marked.rgb = DrawPins(*screenshot, report.pins);
    SavePng(path, marked);
  }

  // The recording frames with pins, each with its own pins drawn.
  std::set<std::string> marked_frames;
  for (const Pin& pin : report.pins)
  {
    if (pin.frame < 0 || !marked_frames.insert(GetPinMarkedFile(pin)).second)
      continue;
    std::string jpeg;
    Image frame{.name = "frame"};
    if (!File::ReadFileToString(capture.folder + "/" + GetPinFrameFile(pin), jpeg) ||
        !VR::AgentCapture::DecodeImage(std::vector<u8>(jpeg.begin(), jpeg.end()), &frame.rgb,
                                       &frame.width, &frame.height))
    {
      continue;
    }
    std::vector<Pin> frame_pins;
    for (const Pin& other : report.pins)
    {
      if (other.frame == pin.frame && other.percent == pin.percent)
      {
        frame_pins.push_back(other);
        frame_pins.back().frame = -1;
        frame_pins.back().eye = 0;
      }
    }
    frame.rgb = DrawPins(frame, frame_pins);
    SavePng(capture.folder + "/" + GetPinMarkedFile(pin), frame);
  }
  return WriteReport(report, error);
}

void DiscardCapture(Capture& capture)
{
  if (capture.saved || capture.folder.empty())
    return;
  File::DeleteDirRecursively(capture.folder);
  std::lock_guard lock(s_pending_mutex);
  s_pending_folders.erase(capture.folder);
  capture.folder.clear();
}

void CleanPendingFolders()
{
  const std::string pending = GetReportsDirectory() + PENDING_DIR;
  if (!File::IsDirectory(pending))
    return;
  std::lock_guard lock(s_pending_mutex);
  const File::FSTEntry tree = File::ScanDirectoryTree(pending, false);
  for (const File::FSTEntry& entry : tree.children)
  {
    std::string folder = pending + "/" + entry.virtualName;
    if (entry.isDirectory && !s_pending_folders.contains(folder))
      File::DeleteDirRecursively(folder);
  }
}

std::string DescribeSettingDifferences(const Report& report)
{
  const auto fact = [&report](std::string_view name) -> std::string {
    for (const auto& [key, value] : report.facts)
    {
      if (key == name)
        return value;
    }
    return {};
  };
  std::string differences;
  const auto compare = [&](std::string_view name, const std::string& now) {
    const std::string then = fact(name);
    if (!then.empty() && then != now)
      differences += fmt::format("- {}: the report had {}, now {}\n", name, then, now);
  };
  compare("Internal resolution", fmt::format("{}x native", Config::Get(Config::GFX_EFB_SCALE)));
  compare("Immediate XFB", Config::Get(Config::GFX_HACK_IMMEDIATE_XFB) ? "on" : "off");
  // "dual core, JIT x86-64": the core alone.
  const std::string cpu = fact("Emulated CPU");
  const bool dual_core = Config::Get(Config::MAIN_CPU_THREAD);
  if (!cpu.empty() && cpu.starts_with("dual core") != dual_core)
  {
    differences += fmt::format("- Emulated CPU: the report had {}, now {}\n", cpu,
                               dual_core ? "dual core" : "single core");
  }
  return differences;
}
}  // namespace IssueReport
