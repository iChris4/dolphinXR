// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#ifdef ENABLE_VR

#include <string_view>

namespace VR
{
// Whether an OpenXR runtime's manifest (its path) is SteamVR's.
bool IsSteamVRManifest(std::string_view path);

// Whether asking the active OpenXR runtime for a headset would start its software: SteamVR opens
// with the first question, headset or not. The other runtimes answer without opening anything.
// Told on Windows only: true elsewhere, where it is not known.
bool WouldOpenXRStartSteamVR();
}  // namespace VR

#endif  // ENABLE_VR
