// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <string>

#include <gtest/gtest.h>

#include "VideoCommon/VR/VRStartFailure.h"
#include "VideoCommon/VideoConfig.h"

namespace
{
// A reported failure lets the game run without VR (SetVRStopped), for the whole process: put the
// video config back for the other tests.
class VRStartFailure : public testing::Test
{
protected:
  void TearDown() override
  {
    SetVRStopped(false);
    g_Config = m_config;
    g_ActiveConfig = m_active_config;
  }

private:
  VideoConfig m_config = g_Config;
  VideoConfig m_active_config = g_ActiveConfig;
};
}  // namespace

TEST_F(VRStartFailure, ReportsTheFirstCauseOfAStart)
{
  VR::BeginVRStart();
  VR::SetVRStartFailure("SteamVR/OpenXR sees no headset", "Turn the headset on");
  VR::SetVRStartFailure("SteamVR/OpenXR refused the Vulkan session (error -2)");
  EXPECT_EQ(VR::GetVRStartFailure(), "");

  VR::ReportVRStartFailure();
  EXPECT_EQ(VR::GetVRStartFailure(), "SteamVR/OpenXR sees no headset. Turn the headset on.");
}

TEST_F(VRStartFailure, IgnoresCausesOutsideAStart)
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

TEST_F(VRStartFailure, NamesTheGraphicsAPIOfAMissingExtension)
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

TEST_F(VRStartFailure, NamesBothGPUs)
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

TEST_F(VRStartFailure, PutsTheFixOnItsOwnLine)
{
  EXPECT_EQ(VR::FormatVRStartFailure("the headset was lost", ""),
            "VR could not start: the headset was lost.");
  EXPECT_EQ(VR::FormatVRStartFailure("a", "b"), "VR could not start: a.\nb.");
}

TEST_F(VRStartFailure, WrapsLongLinesForTheOSD)
{
  // A small window cut the end of the line, the instruction to return to VR.
  EXPECT_EQ(VR::WrapForOSD("VR ended: the OpenXR runtime closed the session.\nThe game goes on in "
                           "this window: stop it and start it again to return to VR."),
            "VR ended: the OpenXR runtime closed the session.\nThe game goes on in this window: "
            "stop it and\nstart it again to return to VR.");
  EXPECT_EQ(VR::WrapForOSD("aa bb  cc\n\ndd", 5), "aa bb\ncc\n\ndd");
  // A word longer than a line stays whole.
  EXPECT_EQ(VR::WrapForOSD("a abcdefgh b", 4), "a\nabcdefgh\nb");
  EXPECT_EQ(VR::FormatVRStartFailure("no OpenXR runtime was found (error -51)",
                                     "Install your headset's OpenXR runtime (SteamVR, Meta Horizon "
                                     "Link...) and make it the active one"),
            "VR could not start: no OpenXR runtime was found\n(error -51).\nInstall your "
            "headset's OpenXR runtime (SteamVR,\nMeta Horizon Link...) and make it the active\n"
            "one.");
}

TEST_F(VRStartFailure, AFailedStartRendersWithoutVR)
{
  g_Config.stereo_mode = StereoMode::OpenXR;
  g_Config.vr_flat_screen = false;
  VR::BeginVRStart();
  VR::ReportVRStartFailure();
  EXPECT_TRUE(IsVRStopped());
  UpdateActiveConfig();
#ifndef ANDROID
  EXPECT_EQ(g_ActiveConfig.stereo_mode, StereoMode::Off);
  EXPECT_FALSE(g_ActiveConfig.VRSessionActive());
#endif

  // The flat panel too.
  g_Config.stereo_mode = StereoMode::SideBySide;
  g_Config.vr_flat_screen = true;
  UpdateActiveConfig();
#ifndef ANDROID
  EXPECT_EQ(g_ActiveConfig.stereo_mode, StereoMode::Off);
  EXPECT_FALSE(g_ActiveConfig.VRSessionActive());
#endif

  // The next game starts VR again.
  SetVRStopped(false);
  UpdateActiveConfig();
  EXPECT_EQ(g_ActiveConfig.stereo_mode, StereoMode::SideBySide);
  EXPECT_TRUE(g_ActiveConfig.VRSessionActive());
}
