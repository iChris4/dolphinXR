// Copyright 2017 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <chrono>
#include <string>

#include "InputCommon/ControllerEmu/ControlGroup/ControlGroup.h"
#include "InputCommon/ControllerEmu/StickGate.h"

namespace ControllerEmu
{
class Cursor : public ReshapableInput
{
public:
  struct StateData
  {
    ControlState x{};
    ControlState y{};

    bool IsVisible() const;
  };

  Cursor(std::string name, std::string ui_name);

  ReshapeData GetReshapableState(bool adjusted) const final;
  ControlState GetGateRadiusAtAngle(double ang) const override;

  // Modifies the state
  StateData GetState(bool adjusted);
  StateData GetState(bool adjusted, const ControllerEmu::InputOverrideFunction& override_func);

  // Yaw movement in radians.
  ControlState GetTotalYaw() const;

  // Pitch movement in radians.
  ControlState GetTotalPitch() const;

  // Vertical offset in meters.
  ControlState GetVerticalOffset() const;

  // An input override function may also supply the pointer's geometry in place of the settings
  // (an absolute pointer, such as the VR controllers' aim): meters and radians.
  static constexpr const char* VERTICAL_OFFSET_OVERRIDE = "Vertical Offset";
  static constexpr const char* TOTAL_YAW_OVERRIDE = "Total Yaw";
  static constexpr const char* TOTAL_PITCH_OVERRIDE = "Total Pitch";
  // In place of the vertical offset: the sensor bar's elevation seen from a remote aimed at the
  // screen's centre, in radians, the same at any distance, positive above the remote (whatever
  // the Wii's sensor bar position: the override chooses it).
  static constexpr const char* VERTICAL_ANGLE_OVERRIDE = "Vertical Angle";

  // Gain applied to forward/backward pointing distance. 1.0 is a 1:1 physical mapping.
  ControlState GetDistanceSensitivity() const;

  void SetRelativeInput(bool enabled);

private:
  Cursor::StateData UpdateState(Cursor::ReshapeData input);

  // This is used to reduce the cursor speed for relative input
  // to something that makes sense with the default range.
  static constexpr double STEP_PER_SEC = 0.01 * 200;

  static constexpr int AUTO_HIDE_MS = 2500;
  static constexpr double AUTO_HIDE_DEADZONE = 0.001;

  // Not adjusted by width/height/center:
  StateData m_state;

  // Adjusted:
  StateData m_prev_result;

  int m_auto_hide_timer = AUTO_HIDE_MS;

  using Clock = std::chrono::steady_clock;
  Clock::time_point m_last_update;

  SettingValue<double> m_yaw_setting;
  SettingValue<double> m_pitch_setting;
  SettingValue<double> m_vertical_offset_setting;
  SettingValue<double> m_sensitivity_setting;
  SettingValue<double> m_distance_sensitivity_setting;
  SettingValue<bool> m_invert_x_setting;

  SettingValue<bool> m_relative_setting;
  SettingValue<bool> m_autohide_setting;
};
}  // namespace ControllerEmu
