// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <thread>

#include <gtest/gtest.h>

#include "Common/VR/OpenXRInputState.h"

using Common::VR::OpenXRControllerState;
using Common::VR::OpenXRInputSnapshot;
using Common::VR::OpenXRInputState;
using Common::VR::OpenXRMenuInput;

namespace
{
constexpr std::array BUTTONS = {
    &OpenXRControllerState::primary_button,   &OpenXRControllerState::secondary_button,
    &OpenXRControllerState::button_3,         &OpenXRControllerState::button_4,
    &OpenXRControllerState::menu_button,      &OpenXRControllerState::shoulder_button,
    &OpenXRControllerState::trigger_button,   &OpenXRControllerState::squeeze_button,
    &OpenXRControllerState::thumbstick_button};

OpenXRControllerState Posed(float x)
{
  OpenXRControllerState controller;
  controller.connected = true;
  controller.aim_pose = {.valid = true, .position = {x, 1.0f, -0.5f}};
  controller.grip_pose = {.valid = true, .position = {x, 0.9f, -0.4f}};
  controller.rig_pose = {.valid = true, .position = {x, 0.2f, -0.3f}};
  controller.view_pose = {.valid = true, .position = {x, 0.1f, -0.2f}};
  return controller;
}

OpenXRControllerState Pressed(OpenXRControllerState controller)
{
  for (const auto button : BUTTONS)
    controller.*button = true;
  controller.trigger_value = 1.0f;
  controller.squeeze_value = 1.0f;
  controller.squeeze_force = 1.0f;
  controller.thumbstick_x = 1.0f;
  controller.thumbstick_y = -1.0f;
  controller.has_trackpad = true;
  controller.trackpad_x = -1.0f;
  controller.trackpad_y = 1.0f;
  controller.trackpad_force = 1.0f;
  controller.grip_velocity = {
      .linear_valid = true, .angular_valid = true, .linear = {1.0f, 2.0f, 3.0f}};
  return controller;
}

void Publish(const OpenXRControllerState& left, const OpenXRControllerState& right, bool withheld)
{
  OpenXRMenuInput menu;
  menu.open = withheld;
  menu.input_withheld = withheld;
  OpenXRInputState::SetControllers({left, right}, true, {}, {}, {}, true, 0, menu);
}

void ExpectAtRest(const OpenXRControllerState& controller)
{
  EXPECT_FALSE(controller.AnyButtonPressed());
  for (const auto button : BUTTONS)
    EXPECT_FALSE(controller.*button);
  EXPECT_EQ(controller.trigger_value, 0.0f);
  EXPECT_EQ(controller.squeeze_value, 0.0f);
  EXPECT_EQ(controller.squeeze_force, 0.0f);
  EXPECT_EQ(controller.thumbstick_x, 0.0f);
  EXPECT_EQ(controller.thumbstick_y, 0.0f);
  EXPECT_EQ(controller.trackpad_x, 0.0f);
  EXPECT_EQ(controller.trackpad_y, 0.0f);
  EXPECT_EQ(controller.trackpad_force, 0.0f);
  EXPECT_FALSE(controller.grip_velocity.linear_valid);
  EXPECT_FALSE(controller.grip_velocity.angular_valid);
}
}  // namespace

TEST(OpenXRInputState, AnyButtonPressedSeesEveryButton)
{
  EXPECT_FALSE(OpenXRControllerState{}.AnyButtonPressed());
  for (const auto button : BUTTONS)
  {
    OpenXRControllerState controller;
    controller.*button = true;
    EXPECT_TRUE(controller.AnyButtonPressed());
  }

  // The analog values are the callers' to check, with their own thresholds.
  OpenXRControllerState analog;
  analog.trigger_value = 1.0f;
  analog.thumbstick_x = 1.0f;
  EXPECT_FALSE(analog.AnyButtonPressed());
}

TEST(OpenXRInputState, ReleaseControlsKeepsConnectionAndPoses)
{
  OpenXRControllerState controller = Pressed(Posed(0.25f));
  controller.ReleaseControls();

  ExpectAtRest(controller);
  EXPECT_TRUE(controller.connected);
  EXPECT_TRUE(controller.has_trackpad);
  EXPECT_TRUE(controller.aim_pose.valid);
  EXPECT_EQ(controller.aim_pose.position[0], 0.25f);
  EXPECT_TRUE(controller.grip_pose.valid);
  EXPECT_TRUE(controller.rig_pose.valid);
}

TEST(OpenXRInputState, WithheldGameSnapshotReleasesEveryButtonAndFreezesPoses)
{
  OpenXRInputState::Reset();
  Publish(Posed(-0.2f), Posed(0.2f), false);

  // The menu opens, then the hands move and press everything.
  Publish(Pressed(Posed(-0.5f)), Pressed(Posed(0.5f)), true);

  const OpenXRInputSnapshot game = OpenXRInputState::GetGameSnapshot();
  ExpectAtRest(game.controllers[0]);
  ExpectAtRest(game.controllers[1]);
  EXPECT_EQ(game.controllers[0].aim_pose.position[0], -0.2f);
  EXPECT_EQ(game.controllers[1].rig_pose.position[0], 0.2f);
  EXPECT_EQ(game.controllers[1].view_pose.position[0], 0.2f);

  // The menu reads the raw controllers.
  const OpenXRInputSnapshot raw = OpenXRInputState::GetSnapshot();
  EXPECT_TRUE(raw.controllers[1].button_3);
  EXPECT_TRUE(raw.controllers[1].shoulder_button);
  EXPECT_EQ(raw.controllers[1].rig_pose.position[0], 0.5f);

  // Once released, the game reads the controllers again.
  Publish(Pressed(Posed(-0.5f)), Pressed(Posed(0.5f)), false);
  const OpenXRInputSnapshot released = OpenXRInputState::GetGameSnapshot();
  EXPECT_TRUE(released.controllers[0].button_4);
  EXPECT_EQ(released.controllers[0].rig_pose.position[0], -0.5f);

  OpenXRInputState::Reset();
}

TEST(OpenXRInputState, PreviewIsForItsThreadAndScopeOnly)
{
  using Common::VR::OpenXRInputPreview;
  EXPECT_EQ(OpenXRInputPreview::GetCurrent(), nullptr);
  const OpenXRInputSnapshot first;
  const OpenXRInputSnapshot second;
  {
    const OpenXRInputPreview outer(first);
    EXPECT_EQ(OpenXRInputPreview::GetCurrent(), &first);
    {
      const OpenXRInputPreview inner(second);
      EXPECT_EQ(OpenXRInputPreview::GetCurrent(), &second);
    }
    EXPECT_EQ(OpenXRInputPreview::GetCurrent(), &first);

    // The thread of the game's input.
    std::thread([] { EXPECT_EQ(OpenXRInputPreview::GetCurrent(), nullptr); }).join();
  }
  EXPECT_EQ(OpenXRInputPreview::GetCurrent(), nullptr);
}
