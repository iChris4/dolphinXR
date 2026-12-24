// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoCommon/VR/VRImGuiContext.h"

#include <string>

#include <imgui.h>
#include <implot.h>

#include "Common/CommonPaths.h"
#include "Common/FileUtil.h"

namespace VR
{
VRImGuiContext::~VRImGuiContext()
{
  // DestroyContext switches to the context it destroys and back, so it leaves the on-screen
  // display's current. ImPlot's only resets the current context when it is the one destroyed,
  // which ours never is outside a Scope.
  if (m_implot_context)
    ImPlot::DestroyContext(m_implot_context);
  if (m_context)
    ImGui::DestroyContext(m_context);
}

bool VRImGuiContext::Create()
{
  // CreateContext does not switch when another context is current, so switch explicitly.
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

  std::string font_path = File::GetUserPath(D_LOAD_IDX) + "OSD_Font.ttf";
  if (!File::Exists(font_path))
    font_path = File::GetSysDirectory() + DIR_SEP + RESOURCES_DIR + DIR_SEP + "OSD_Font.ttf";
  if (!File::Exists(font_path) || !io.Fonts->AddFontFromFileTTF(font_path.c_str()))
    io.Fonts->AddFontDefault();
  return true;
}

VRImGuiContext::Scope::Scope(const VRImGuiContext& context)
    : m_previous(ImGui::GetCurrentContext()), m_previous_implot(ImPlot::GetCurrentContext())
{
  ImGui::SetCurrentContext(context.m_context);
  ImPlot::SetCurrentContext(context.m_implot_context);
}

VRImGuiContext::Scope::~Scope()
{
  ImGui::SetCurrentContext(m_previous);
  ImPlot::SetCurrentContext(m_previous_implot);
}
}  // namespace VR
