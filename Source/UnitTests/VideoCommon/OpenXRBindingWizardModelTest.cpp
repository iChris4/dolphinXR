// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <chrono>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "VideoCommon/VR/OpenXRBindingWizardModel.h"

using namespace std::chrono_literals;

TEST(OpenXRBindingWizardModel, EnumeratesOrdinaryGroupsOnly)
{
  EXPECT_TRUE(VR::IsOpenXRMapperMappableGroup(ControllerEmu::GroupType::Buttons));
  EXPECT_TRUE(VR::IsOpenXRMapperMappableGroup(ControllerEmu::GroupType::Stick));
  EXPECT_TRUE(VR::IsOpenXRMapperMappableGroup(ControllerEmu::GroupType::Triggers));
  EXPECT_FALSE(VR::IsOpenXRMapperMappableGroup(ControllerEmu::GroupType::Attachments));
  EXPECT_FALSE(VR::IsOpenXRMapperMappableGroup(ControllerEmu::GroupType::Force));
  EXPECT_FALSE(VR::IsOpenXRMapperMappableGroup(ControllerEmu::GroupType::Cursor));
  EXPECT_FALSE(VR::IsOpenXRMapperMappableGroup(ControllerEmu::GroupType::IMUAccelerometer));
  EXPECT_FALSE(VR::IsOpenXRMapperMappableGroup(ControllerEmu::GroupType::IMUGyroscope));
}

TEST(OpenXRBindingWizardModel, NavigationClearAndSkip)
{
  VR::OpenXRBindingWizardModel model({"A", "B", "C"});
  EXPECT_FALSE(model.Back());
  EXPECT_TRUE(model.Skip());
  EXPECT_EQ(model.GetIndex(), 1u);
  model.Clear();
  EXPECT_TRUE(model.GetExpression().empty());
  EXPECT_TRUE(model.Back());
  EXPECT_EQ(model.GetExpression(), "A");
}

TEST(OpenXRBindingWizardModel, RequiresNeutralDebounceAfterClick)
{
  VR::OpenXRBindingWizardModel model({"A"});
  const auto start = VR::OpenXRBindingWizardModel::Clock::time_point{};
  model.BeginBinding();
  EXPECT_FALSE(model.UpdateNeutralGate(false, start));
  EXPECT_FALSE(model.UpdateNeutralGate(true, start + 10ms));
  EXPECT_FALSE(model.UpdateNeutralGate(true, start + 159ms));
  EXPECT_TRUE(model.UpdateNeutralGate(true, start + 160ms));
  EXPECT_FALSE(model.UpdateNeutralGate(true, start + 500ms));
}

TEST(OpenXRBindingWizardModel, DigitalAndAnalogExpressionsAreStaged)
{
  VR::OpenXRBindingWizardModel model({"old digital", "old analog"});
  model.AcceptBinding("`Left Button A`");
  EXPECT_TRUE(model.Select(1));
  model.AcceptBinding("`Right Trigger` > 0.5");
  EXPECT_EQ(model.GetExpressions()[0], "`Left Button A`");
  EXPECT_EQ(model.GetExpressions()[1], "`Right Trigger` > 0.5");
}

TEST(OpenXRBindingWizardModel, SelectsBindingDirectly)
{
  VR::OpenXRBindingWizardModel model({"A", "B", "C"});
  EXPECT_TRUE(model.Select(2));
  model.AcceptBinding("X");
  EXPECT_EQ(model.GetIndex(), 2u);
  EXPECT_EQ(model.GetExpressions(), (std::vector<std::string>{"A", "B", "X"}));
  EXPECT_FALSE(model.Select(3));
}

TEST(OpenXRBindingWizardModel, CancelPreservesOriginalConfigurationUntilCommit)
{
  const std::vector<std::string> original{"A", "B"};
  VR::OpenXRBindingWizardModel model(original);
  model.Clear();
  model.Cancel();
  EXPECT_EQ(model.GetResult(), VR::OpenXRBindingWizardModel::Result::Cancel);
  EXPECT_EQ(original, (std::vector<std::string>{"A", "B"}));
}

TEST(OpenXRBindingWizardModel, FinishPublishesWholeStagedSet)
{
  VR::OpenXRBindingWizardModel model({"A", "B"});
  model.AcceptBinding("X");
  EXPECT_TRUE(model.Select(1));
  model.Clear();
  model.Finish();
  EXPECT_EQ(model.GetResult(), VR::OpenXRBindingWizardModel::Result::Apply);
  EXPECT_EQ(model.GetExpressions(), (std::vector<std::string>{"X", ""}));
}

TEST(OpenXRBindingWizardModel, CountsTheChangesApplyMakes)
{
  VR::OpenXRBindingWizardModel model({"A", "B", ""});
  EXPECT_EQ(model.GetChangeCount(), 0u);
  EXPECT_TRUE(model.Select(1));
  model.AcceptBinding("X");
  EXPECT_TRUE(model.Select(0));
  model.Clear();
  EXPECT_TRUE(model.IsChanged(0));
  EXPECT_TRUE(model.IsChanged(1));
  EXPECT_FALSE(model.IsChanged(2));
  EXPECT_EQ(model.GetChangeCount(), 2u);
  // Bound to the same input as before.
  model.AcceptBinding("A");
  EXPECT_FALSE(model.IsChanged(0));
  EXPECT_EQ(model.GetChangeCount(), 1u);
}

TEST(OpenXRBindingWizardModel, CountsTheChangesOfALoadedProfile)
{
  VR::OpenXRBindingWizardModel model({"A", "X", ""}, {"A", "B", "C"});
  EXPECT_EQ(model.GetExpressions(), (std::vector<std::string>{"A", "X", ""}));
  EXPECT_FALSE(model.IsChanged(0));
  EXPECT_TRUE(model.IsChanged(1));
  EXPECT_TRUE(model.IsChanged(2));
  EXPECT_EQ(model.GetChangeCount(), 2u);
}

TEST(OpenXRBindingWizardModel, ShowsExpressionsWithoutQuotes)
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

TEST(OpenXRBindingWizardModel, DealsGroupsToTheShortestColumn)
{
  // The GameCube controller's groups: buttons, sticks, triggers, D-pad, Triforce and microphone.
  const std::vector<float> heights{6, 5, 5, 4, 4, 3, 1};
  EXPECT_EQ(VR::AssignColumns(heights, 3), (std::vector<size_t>{0, 1, 2, 1, 2, 0, 0}));
  EXPECT_EQ(VR::AssignColumns(heights, 1), std::vector<size_t>(heights.size(), 0));
  EXPECT_TRUE(VR::AssignColumns({}, 3).empty());
}
