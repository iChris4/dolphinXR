// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoCommon/VR/VRStartFailure.h"

#include <mutex>

#include <fmt/format.h>

#include "Common/CommonTypes.h"
#include "Common/Logging/Log.h"
#include "VideoCommon/OnScreenDisplay.h"
#include "VideoCommon/VideoConfig.h"

namespace VR
{
namespace
{
// Long enough to be read after taking the headset off.
constexpr u32 MESSAGE_MS = 60000;

std::mutex s_mutex;
bool s_starting = false;
std::string s_cause;
std::string s_fix;
std::string s_last_failure;

std::string JoinSentences(std::string_view cause, std::string_view fix)
{
  return fix.empty() ? fmt::format("{}.", cause) : fmt::format("{}. {}.", cause, fix);
}

std::string_view GraphicsAPIName(std::string_view extension)
{
  if (extension == "XR_KHR_D3D11_enable")
    return "Direct3D 11";
  if (extension == "XR_KHR_D3D12_enable")
    return "Direct3D 12";
  if (extension == "XR_KHR_vulkan_enable" || extension == "XR_KHR_vulkan_enable2")
    return "Vulkan";
  if (extension == "XR_KHR_opengl_enable")
    return "OpenGL";
  if (extension == "XR_KHR_opengl_es_enable")
    return "OpenGL ES";
  return {};
}
}  // namespace

void BeginVRStart()
{
  std::lock_guard lock(s_mutex);
  s_starting = true;
  s_cause.clear();
  s_fix.clear();
  s_last_failure.clear();
}

void SetVRStartFailure(std::string cause, std::string fix)
{
  std::lock_guard lock(s_mutex);
  if (!s_starting || !s_cause.empty() || cause.empty())
    return;
  s_cause = std::move(cause);
  s_fix = std::move(fix);
}

void ReportVRStartFailure()
{
  std::string message;
  {
    std::lock_guard lock(s_mutex);
    if (s_cause.empty())
    {
      s_cause = "OpenXR did not start";
      s_fix = "The log (View > Show Log, with the OpenXR and Video types on) has the reason";
    }
    s_last_failure = JoinSentences(s_cause, s_fix);
    message = FormatVRStartFailure(s_cause, s_fix);
    s_starting = false;
    s_cause.clear();
    s_fix.clear();
  }
  WARN_LOG_FMT(OPENXR, "OpenXR: VR could not start: {}", GetVRStartFailure());
  OSD::AddMessage(std::move(message), MESSAGE_MS, OSD::Color::RED);
  // The game then runs as without VR, in the desktop window.
  SetVRStopped(true);
}

std::string GetVRStartFailure()
{
  std::lock_guard lock(s_mutex);
  return s_last_failure;
}

std::string FormatVRStartFailure(std::string_view cause, std::string_view fix)
{
  return WrapForOSD(fix.empty() ? fmt::format("VR could not start: {}.", cause) :
                                  fmt::format("VR could not start: {}.\n{}.", cause, fix));
}

std::string WrapForOSD(std::string_view text, std::size_t columns)
{
  std::string wrapped;
  std::size_t line_length = 0;
  std::size_t pos = 0;
  while (pos < text.size())
  {
    if (text[pos] == '\n')
    {
      wrapped += '\n';
      line_length = 0;
      ++pos;
      continue;
    }
    if (text[pos] == ' ')
    {
      ++pos;
      continue;
    }
    std::size_t end = text.find_first_of(" \n", pos);
    if (end == std::string_view::npos)
      end = text.size();
    const std::string_view word = text.substr(pos, end - pos);
    if (line_length != 0)
    {
      if (line_length + 1 + word.size() > columns)
      {
        wrapped += '\n';
        line_length = 0;
      }
      else
      {
        wrapped += ' ';
        ++line_length;
      }
    }
    wrapped += word;
    line_length += word.size();
    pos = end;
  }
  return wrapped;
}

void SetMissingExtensionFailure(std::string_view extension)
{
  const std::string_view api = GraphicsAPIName(extension);
  if (api.empty())
  {
    SetVRStartFailure(fmt::format("the OpenXR runtime lacks the extension {}", extension));
    return;
  }
  SetVRStartFailure(fmt::format("the OpenXR runtime does not support {}", api),
                    "Choose another backend in Graphics > General");
}

void SetAdapterMismatchFailure(std::string_view headset_gpu, std::string_view dolphin_gpu)
{
  if (headset_gpu.empty() || dolphin_gpu.empty())
  {
    SetVRStartFailure("the headset runs on another GPU than the one Dolphin renders on",
                      "Choose the headset's GPU as the adapter in Graphics > General");
    return;
  }
  SetVRStartFailure(fmt::format("the headset runs on the {}, but Dolphin renders on the {}",
                                headset_gpu, dolphin_gpu),
                    fmt::format("Choose the {} as the adapter in Graphics > General", headset_gpu));
}

void SetSessionRefusedFailure(std::string_view runtime, std::string_view api, int error)
{
  SetVRStartFailure(fmt::format("{} refused the {} session (error {})",
                                runtime.empty() ? "the OpenXR runtime" : runtime, api, error),
                    "Restart the headset's software, or try another backend in Graphics > General");
}
}  // namespace VR
