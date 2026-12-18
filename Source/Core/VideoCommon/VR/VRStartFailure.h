// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>
#include <string_view>

namespace VR
{
// Why the last VR start failed, told to the user. Without it a failed start only logged the
// OpenXR error: the game ran on the desktop and the headset stayed dark.
// A backend calls BeginVRStart() before it starts OpenXR, and ReportVRStartFailure() when the
// start failed. The OpenXR code in between records the first cause it can name with
// SetVRStartFailure(): the most specific one is found first (no runtime, no headset, the headset
// on another GPU), and the generic failures it leads to come after it. Any thread.
void BeginVRStart();

// Ignored before the first start and after a reported one (the OpenXR session of the controller
// mapping dialogs runs outside a game), and after the start's first cause. A cause recorded after
// a start that worked is never shown. `cause` says what failed and `fix` what the user can do,
// both as sentences without their final period.
void SetVRStartFailure(std::string cause, std::string fix = {});

// Shows the recorded cause on screen and in the log (a generic one when none was recorded), keeps
// it for GetVRStartFailure() until the next start, and lets the game run without VR
// (SetVRStopped).
void ReportVRStartFailure();

// The reason the last start failed, as one line; empty when it did not fail.
std::string GetVRStartFailure();

// The OSD message for a cause and fix, on two lines (the OSD does not wrap).
std::string FormatVRStartFailure(std::string_view cause, std::string_view fix);

// Causes shared by the backends.
// The runtime lacks the extension that binds a graphics API (XR_KHR_D3D11_enable, ...).
void SetMissingExtensionFailure(std::string_view extension);
// The headset is driven by another GPU than the one Dolphin renders on.
void SetAdapterMismatchFailure(std::string_view headset_gpu, std::string_view dolphin_gpu);
// xrCreateSession failed for the backend's graphics API.
void SetSessionRefusedFailure(std::string_view runtime, std::string_view api, int error);
}  // namespace VR
