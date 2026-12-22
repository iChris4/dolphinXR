// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "Common/IniFile.h"
#include "InputCommon/ControllerEmu/ControlGroup/ControlGroup.h"

// The parts of the headset's mapping of the controllers (MappingPanel) that need no controller, no
// headset and no drawing.
namespace VR
{
// Whether a group of controls is bound to buttons, triggers and sticks. The others are for motion
// and pointing, which the VR controllers' poses drive.
inline bool IsMappableGroup(ControllerEmu::GroupType type)
{
  switch (type)
  {
  case ControllerEmu::GroupType::Attachments:
  case ControllerEmu::GroupType::Force:
  case ControllerEmu::GroupType::Tilt:
  case ControllerEmu::GroupType::Cursor:
  case ControllerEmu::GroupType::Shake:
  case ControllerEmu::GroupType::IMUAccelerometer:
  case ControllerEmu::GroupType::IMUGyroscope:
  case ControllerEmu::GroupType::IMUCursor:
  case ControllerEmu::GroupType::IRPassthrough:
    return false;
  default:
    return true;
  }
}

// An expression as the headset's panels show it: without the quotes around the inputs' names, nor
// the VR controllers' device, which is in front of their inputs in a mapping for another device.
inline std::string GetBindingText(std::string_view expression)
{
  constexpr std::string_view VR_DEVICE = "OpenXR/0/OpenXR Controller:";
  std::string text(expression);
  std::erase(text, '`');
  for (size_t i = text.find(VR_DEVICE); i != std::string::npos; i = text.find(VR_DEVICE, i))
    text.erase(i, VR_DEVICE.size());
  return text;
}

// Deals items out to columns, each to the shortest one so far. Returns the column of each item.
inline std::vector<size_t> AssignColumns(std::span<const float> heights, size_t column_count)
{
  std::vector<float> column_heights(column_count);
  std::vector<size_t> columns;
  columns.reserve(heights.size());
  for (const float height : heights)
  {
    const auto shortest = std::ranges::min_element(column_heights);
    *shortest += height;
    columns.push_back(static_cast<size_t>(shortest - column_heights.begin()));
  }
  return columns;
}

// Makes the changes from `before` to `after` in `config`, whose other values stay as they are.
inline void MergeConfigChanges(const Common::IniFile::Section& before,
                               const Common::IniFile::Section& after,
                               Common::IniFile::Section* config)
{
  for (const auto& [key, value] : after.GetValues())
  {
    const auto old = before.GetValues().find(key);
    if (old == before.GetValues().end() || old->second != value)
      config->Set(key, value);
  }
  for (const auto& [key, value] : before.GetValues())
  {
    if (!after.Exists(key))
      config->Delete(key);
  }
}

// Before an input is captured, the click that asked for it, and anything else, has to be released.
class NeutralGate
{
public:
  using Clock = std::chrono::steady_clock;

  void Reset() { m_neutral_since.reset(); }

  // Returns whether every input has remained neutral for the debounce period.
  bool Update(bool neutral, Clock::time_point now)
  {
    if (!neutral)
    {
      m_neutral_since.reset();
      return false;
    }
    if (!m_neutral_since)
      m_neutral_since = now;
    return now - *m_neutral_since >= std::chrono::milliseconds(150);
  }

private:
  std::optional<Clock::time_point> m_neutral_since;
};
}  // namespace VR
