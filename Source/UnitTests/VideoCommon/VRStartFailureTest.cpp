// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <string>

#include <gtest/gtest.h>

#include "VideoCommon/VR/VRStartFailure.h"

TEST(VRStartFailure, ReportsTheFirstCauseOfAStart)
{
  VR::BeginVRStart();
  VR::SetVRStartFailure("SteamVR/OpenXR sees no headset", "Turn the headset on");
  VR::SetVRStartFailure("SteamVR/OpenXR refused the Vulkan session (error -2)");
  EXPECT_EQ(VR::GetVRStartFailure(), "");

  VR::ReportVRStartFailure();
  EXPECT_EQ(VR::GetVRStartFailure(), "SteamVR/OpenXR sees no headset. Turn the headset on.");
}

TEST(VRStartFailure, IgnoresCausesOutsideAStart)
{
  VR::BeginVRStart();
  VR::ReportVRStartFailure();
  const std::string generic = VR::GetVRStartFailure();
  EXPECT_FALSE(generic.empty());

  // The controller mapping dialogs' session, after the reported start.
  VR::SetVRStartFailure("no OpenXR runtime was found (error -51)");
  EXPECT_EQ(VR::GetVRStartFailure(), generic);

  VR::BeginVRStart();
  EXPECT_EQ(VR::GetVRStartFailure(), "");
  VR::ReportVRStartFailure();
  EXPECT_EQ(VR::GetVRStartFailure(), generic);
}

TEST(VRStartFailure, NamesTheGraphicsAPIOfAMissingExtension)
{
  VR::BeginVRStart();
  VR::SetMissingExtensionFailure("XR_KHR_D3D12_enable");
  VR::ReportVRStartFailure();
  EXPECT_EQ(VR::GetVRStartFailure(),
            "the OpenXR runtime does not support Direct3D 12. Choose another backend in "
            "Graphics > General.");

  VR::BeginVRStart();
  VR::SetMissingExtensionFailure("XR_KHR_android_create_instance");
  VR::ReportVRStartFailure();
  EXPECT_EQ(VR::GetVRStartFailure(),
            "the OpenXR runtime lacks the extension XR_KHR_android_create_instance.");
}

TEST(VRStartFailure, NamesBothGPUs)
{
  VR::BeginVRStart();
  VR::SetAdapterMismatchFailure("NVIDIA GeForce RTX 5080", "Intel(R) UHD Graphics 770");
  VR::ReportVRStartFailure();
  EXPECT_EQ(VR::GetVRStartFailure(),
            "the headset runs on the NVIDIA GeForce RTX 5080, but Dolphin renders on the "
            "Intel(R) UHD Graphics 770. Choose the NVIDIA GeForce RTX 5080 as the adapter in "
            "Graphics > General.");

  VR::BeginVRStart();
  VR::SetAdapterMismatchFailure("", "Intel(R) UHD Graphics 770");
  VR::ReportVRStartFailure();
  EXPECT_EQ(VR::GetVRStartFailure(),
            "the headset runs on another GPU than the one Dolphin renders on. Choose the "
            "headset's GPU as the adapter in Graphics > General.");
}

TEST(VRStartFailure, PutsTheFixOnItsOwnLine)
{
  EXPECT_EQ(VR::FormatVRStartFailure("the headset was lost", ""),
            "VR could not start: the headset was lost.");
  EXPECT_EQ(VR::FormatVRStartFailure("a", "b"), "VR could not start: a.\nb.");
}
