// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#ifdef ENABLE_VR

#include <optional>
#include <span>
#include <string>
#include <vector>

#include "Common/CommonTypes.h"

class InputConfig;

namespace ControllerEmu
{
class EmulatedController;
}

namespace VR
{
// A saved mapping of an emulated controller, as the desktop's mapping window lists them.
struct ControllerProfile
{
  std::string name;
  std::string path;
  // Shipped with Dolphin (Sys/Profiles): saving never changes it.
  bool stock = false;
};

// The user's profiles, then the stock ones.
std::vector<ControllerProfile> FindControllerProfiles(const InputConfig& config);

// To and from a profile's file. The controller's references are not updated.
bool LoadControllerProfile(const std::string& path, ControllerEmu::EmulatedController* controller);
bool SaveControllerProfile(const std::string& path, ControllerEmu::EmulatedController* controller);

// The two rows that load and save the profiles of one controller, in the headset's panels.
class ControllerProfileRows
{
public:
  static const char* GetLoadTooltip();
  static const char* GetSaveTooltip();

  // The list and its Load button, together `width` wide. Returns the profile to load.
  std::optional<ControllerProfile> DrawLoad(std::span<const ControllerProfile> profiles,
                                            float width, float button_width);

  // The name to save under and the Save button. Returns where to save the mapping, as one of the
  // user's profiles: by default under the picked profile's name. A stock profile is never changed,
  // its name makes the user's own copy, listed above it. Overwriting one of the user's profiles
  // takes a second press. Sets `status` when there is something to tell.
  std::optional<ControllerProfile> DrawSave(std::span<const ControllerProfile> profiles,
                                            const InputConfig& config, float width,
                                            float button_width, std::string* status);
  // How the save gets its name, in a few words.
  const char* GetSaveHint(std::span<const ControllerProfile> profiles) const;

private:
  const ControllerProfile* GetSelected(std::span<const ControllerProfile> profiles) const;

  // The profile picked in the list.
  std::string m_selected;
  bool m_selected_stock = false;
  // The name typed on the system keyboard to save under (empty: the picked profile's name).
  std::string m_save_name;
  u32 m_save_name_request = 0;
  // A save over one of the user's profiles, waiting for its second press.
  std::string m_overwrite_armed;
  u64 m_overwrite_armed_until_us = 0;
};
}  // namespace VR

#endif  // ENABLE_VR
