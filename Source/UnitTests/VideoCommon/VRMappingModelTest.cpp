// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <chrono>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "Common/IniFile.h"
#include "VideoCommon/VR/VRMappingModel.h"

using namespace std::chrono_literals;

TEST(VRMappingModel, MapsOrdinaryGroupsOnly)
{
  EXPECT_TRUE(VR::IsMappableGroup(ControllerEmu::GroupType::Buttons));
  EXPECT_TRUE(VR::IsMappableGroup(ControllerEmu::GroupType::Stick));
  EXPECT_TRUE(VR::IsMappableGroup(ControllerEmu::GroupType::Triggers));
  EXPECT_FALSE(VR::IsMappableGroup(ControllerEmu::GroupType::Attachments));
  EXPECT_FALSE(VR::IsMappableGroup(ControllerEmu::GroupType::Force));
  EXPECT_FALSE(VR::IsMappableGroup(ControllerEmu::GroupType::Cursor));
  EXPECT_FALSE(VR::IsMappableGroup(ControllerEmu::GroupType::IMUAccelerometer));
  EXPECT_FALSE(VR::IsMappableGroup(ControllerEmu::GroupType::IMUGyroscope));
}

TEST(VRMappingModel, RequiresNeutralDebounceAfterClick)
{
  VR::NeutralGate gate;
  const VR::NeutralGate::Clock::time_point start{};
  EXPECT_FALSE(gate.Update(false, start));
  EXPECT_FALSE(gate.Update(true, start + 10ms));
  EXPECT_FALSE(gate.Update(true, start + 159ms));
  EXPECT_TRUE(gate.Update(true, start + 160ms));

  // Pressed again meanwhile: it starts over.
  gate.Reset();
  EXPECT_FALSE(gate.Update(true, start + 1000ms));
  EXPECT_FALSE(gate.Update(false, start + 1100ms));
  EXPECT_FALSE(gate.Update(true, start + 1200ms));
  EXPECT_FALSE(gate.Update(true, start + 1349ms));
  EXPECT_TRUE(gate.Update(true, start + 1350ms));
}

TEST(VRMappingModel, MergesOnlyTheChanges)
{
  Common::IniFile::Section before;
  before.Set("Device", std::string("XInput/0/Gamepad"));
  before.Set("Buttons/A", std::string("`Button A`"));
  before.Set("Buttons/B", std::string("`Button B`"));
  before.Set("Buttons/X", std::string("`Button X`"));
  Common::IniFile::Section after = before;
  after.Set("Buttons/A", std::string("`Trigger R`"));
  after.Delete("Buttons/B");
  after.Set("Buttons/Z", std::string("`Shoulder R`"));

  // Changed on the desktop meanwhile.
  Common::IniFile::Section config = before;
  config.Set("Buttons/X", std::string("`Button Y`"));
  config.Set("Main Stick/Dead Zone", std::string("15."));

  VR::MergeConfigChanges(before, after, &config);
  const Common::IniFile::Section::SectionMap expected{{"Device", "XInput/0/Gamepad"},
                                                      {"Buttons/A", "`Trigger R`"},
                                                      {"Buttons/X", "`Button Y`"},
                                                      {"Buttons/Z", "`Shoulder R`"},
                                                      {"Main Stick/Dead Zone", "15."}};
  EXPECT_EQ(config.GetValues(), expected);

  // And back.
  VR::MergeConfigChanges(after, before, &config);
  EXPECT_EQ(config.GetValues().at("Buttons/A"), "`Button A`");
  EXPECT_EQ(config.GetValues().at("Buttons/B"), "`Button B`");
  EXPECT_EQ(config.GetValues().at("Buttons/X"), "`Button Y`");
  EXPECT_FALSE(config.Exists("Buttons/Z"));
}

TEST(VRMappingModel, ShowsExpressionsWithoutQuotes)
{
  EXPECT_EQ(VR::GetBindingText("`Right Button Squeeze`&`Right Squeeze`"),
            "Right Button Squeeze&Right Squeeze");
  EXPECT_EQ(VR::GetBindingText("@(Ctrl+O)"), "@(Ctrl+O)");
  // In a mapping for another device.
  EXPECT_EQ(VR::GetBindingText("`OpenXR/0/OpenXR Controller:Left Trigger`|`XInput/0/Gamepad:Start`|"
                               "`OpenXR/0/OpenXR Controller:Left Button X`"),
            "Left Trigger|XInput/0/Gamepad:Start|Left Button X");
  EXPECT_EQ(VR::GetBindingText(""), "");
}

TEST(VRMappingModel, DealsGroupsToTheShortestColumn)
{
  // The GameCube controller's groups: buttons, sticks, triggers, D-pad, Triforce and microphone.
  const std::vector<float> heights{6, 5, 5, 4, 4, 3, 1};
  EXPECT_EQ(VR::AssignColumns(heights, 3), (std::vector<size_t>{0, 1, 2, 1, 2, 0, 0}));
  EXPECT_EQ(VR::AssignColumns(heights, 1), std::vector<size_t>(heights.size(), 0));
  EXPECT_TRUE(VR::AssignColumns({}, 3).empty());
}
