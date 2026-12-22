// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoCommon/VR/VRControllerProfiles.h"

#ifdef ENABLE_VR

#include <algorithm>
#include <array>
#include <string_view>
#include <utility>

#include <fmt/format.h>
#include <imgui.h>

#include "Common/FileSearch.h"
#include "Common/FileUtil.h"
#include "Common/IniFile.h"
#include "Common/StringUtil.h"
#include "Common/Timer.h"
#include "InputCommon/ControllerEmu/ControllerEmu.h"
#include "InputCommon/InputConfig.h"
#include "VideoCommon/VR/VRMenuWidgets.h"
#include "VideoCommon/VR/VRTextInput.h"

namespace VR
{
namespace
{
constexpr char PROFILE_SECTION[] = "Profile";

// A save over one of the user's profiles waits this long for its confirming second press.
constexpr u64 CONFIRM_TIMEOUT_US = 4'000'000;

std::string GetLabel(const ControllerProfile& profile)
{
  return profile.stock ? fmt::format("{} (Stock)", profile.name) : profile.name;
}

// Why `name` cannot name a profile file, or empty when it can.
std::string CheckName(std::string_view name)
{
  if (name.empty())
    return "Type a name for the profile";
  if (name.find_first_of("\\/:*?\"<>|") != std::string_view::npos)
    return "A profile name cannot contain \\ / : * ? \" < > |";
  return {};
}
}  // namespace

std::vector<ControllerProfile> FindControllerProfiles(const InputConfig& config)
{
  const std::array<std::pair<std::string, bool>, 2> directories{
      {{config.GetUserProfileDirectoryPath(), false}, {config.GetSysProfileDirectoryPath(), true}}};
  std::vector<ControllerProfile> profiles;
  for (const auto& [directory, stock] : directories)
  {
    for (std::string& path : Common::DoFileSearch(directory, ".ini", true))
    {
      std::string name;
      SplitPath(path, nullptr, &name, nullptr);
      if (!name.empty())
        profiles.push_back({std::move(name), std::move(path), stock});
    }
  }
  return profiles;
}

bool LoadControllerProfile(const std::string& path, ControllerEmu::EmulatedController* controller)
{
  Common::IniFile ini;
  if (!ini.Load(path))
    return false;
  controller->LoadConfig(ini.GetOrCreateSection(PROFILE_SECTION));
  return true;
}

bool SaveControllerProfile(const std::string& path, ControllerEmu::EmulatedController* controller)
{
  Common::IniFile ini;
  controller->SaveConfig(ini.GetOrCreateSection(PROFILE_SECTION));
  return File::CreateFullPath(path) && ini.Save(path);
}

const char* ControllerProfileRows::GetLoadTooltip()
{
  return "Load a saved controller mapping. Stock profiles come with Dolphin.";
}

const char* ControllerProfileRows::GetSaveTooltip()
{
  return TextInput::IsAvailable() ?
             "Save the current mapping as one of your profiles. Empty uses the selected profile's "
             "name; a stock profile is never changed, you get your own copy. Saving over one of "
             "your profiles asks for a second press. Click the name to type another one." :
             "Save the current mapping as one of your profiles, under the selected profile's name. "
             "A stock profile is never changed: you get your own copy. Saving over one of your "
             "profiles asks for a second press.";
}

const ControllerProfile*
ControllerProfileRows::GetSelected(std::span<const ControllerProfile> profiles) const
{
  if (profiles.empty())
    return nullptr;
  const auto it = std::ranges::find_if(profiles, [&](const ControllerProfile& profile) {
    return profile.name == m_selected && profile.stock == m_selected_stock;
  });
  return it != profiles.end() ? &*it : &profiles.front();
}

std::optional<ControllerProfile>
ControllerProfileRows::DrawLoad(std::span<const ControllerProfile> profiles, float width,
                                float button_width)
{
  const ControllerProfile* selected = GetSelected(profiles);
  if (!selected)
  {
    ImGui::AlignTextToFramePadding();
    ImGui::TextDisabled("No profiles found");
    return std::nullopt;
  }

  ImGui::SetNextItemWidth(width - button_width - ImGui::GetStyle().ItemSpacing.x);
  if (ImGui::BeginCombo("##profile", GetLabel(*selected).c_str(), ImGuiComboFlags_HeightLargest))
  {
    for (size_t i = 0; i < profiles.size(); ++i)
    {
      const ControllerProfile& candidate = profiles[i];
      // The user's profiles, then the stock ones.
      if (i > 0 && candidate.stock && !profiles[i - 1].stock)
        ImGui::Separator();
      ImGui::PushID(static_cast<int>(i));
      if (ImGui::Selectable(GetLabel(candidate).c_str(), &candidate == selected))
      {
        m_selected = candidate.name;
        m_selected_stock = candidate.stock;
      }
      ImGui::PopID();
    }
    ImGui::EndCombo();
  }
  ImGui::SameLine();
  if (!ImGui::Button("Load", {button_width, 0.0f}))
    return std::nullopt;
  return *selected;
}

std::optional<ControllerProfile>
ControllerProfileRows::DrawSave(std::span<const ControllerProfile> profiles,
                                const InputConfig& config, float width, float button_width,
                                std::string* status)
{
  if (const std::optional<TextInput::Edit> edit = TextInput::TakeEdit(m_save_name_request))
    m_save_name = std::move(edit->text);
  const ControllerProfile* const selected = GetSelected(profiles);
  const std::string default_name = selected ? selected->name : "Profile";
  const std::string name(StripWhitespace(m_save_name.empty() ? default_name : m_save_name));

  const float field_width = width - button_width - ImGui::GetStyle().ItemSpacing.x;
  if (TextInput::IsAvailable())
  {
    if (MenuWidgets::KeyboardField("##save_name", m_save_name, &m_save_name_request,
                                   default_name.c_str(), field_width))
    {
      *status = "Type the profile's name on the keyboard, then press Enter";
    }
  }
  else
  {
    // No keyboard: the name it saves under.
    std::array<char, 256> buffer{};
    name.copy(buffer.data(), buffer.size() - 1);
    ImGui::BeginDisabled();
    ImGui::SetNextItemWidth(field_width);
    ImGui::InputText("##save_name", buffer.data(), buffer.size(), ImGuiInputTextFlags_ReadOnly);
    ImGui::EndDisabled();
  }

  const u64 now_us = Common::Timer::NowUs();
  if (now_us > m_overwrite_armed_until_us || m_overwrite_armed != name)
    m_overwrite_armed.clear();
  const bool armed = !m_overwrite_armed.empty();
  ImGui::SameLine();
  if (armed)
  {
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.75f, 0.35f, 0.1f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.9f, 0.45f, 0.15f, 1.0f));
  }
  const bool pressed = ImGui::Button(armed ? "Overwrite?" : "Save", {button_width, 0.0f});
  if (armed)
    ImGui::PopStyleColor(2);
  if (!pressed)
    return std::nullopt;

  if (std::string error = CheckName(name); !error.empty())
  {
    *status = std::move(error);
    return std::nullopt;
  }
  // The file systems of Windows and the Quest ignore case.
  const auto existing = std::ranges::find_if(profiles, [&](const ControllerProfile& profile) {
    return !profile.stock && Common::CaseInsensitiveEquals(profile.name, name);
  });
  if (existing != profiles.end() && !armed)
  {
    m_overwrite_armed = name;
    m_overwrite_armed_until_us = now_us + CONFIRM_TIMEOUT_US;
    *status = fmt::format("Press again to overwrite your profile \"{}\"", name);
    return std::nullopt;
  }

  m_overwrite_armed.clear();
  m_save_name.clear();
  const ControllerProfile saved =
      existing != profiles.end() ?
          *existing :
          ControllerProfile{name, config.GetUserProfileDirectoryPath() + name + ".ini"};
  m_selected = saved.name;
  m_selected_stock = false;
  return saved;
}

const char* ControllerProfileRows::GetSaveHint(std::span<const ControllerProfile> profiles) const
{
  if (TextInput::IsAvailable())
    return "Select the name to type another one";
  const ControllerProfile* const selected = GetSelected(profiles);
  return selected && selected->stock ? "Saves your own copy of the stock profile" :
                                       "Saves under the selected profile's name";
}
}  // namespace VR

#endif  // ENABLE_VR
