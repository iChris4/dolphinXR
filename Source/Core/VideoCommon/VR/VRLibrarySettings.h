// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#ifdef ENABLE_VR

#include <memory>

namespace VR
{
class VRMenuTab;
}

// The desktop's settings that only apply to the next game: the game library has them beside the
// tabs it shares with the in-game menu. Left on the desktop: what needs a keyboard or a file
// picker, and what resets or breaks games (the memory size, a custom clock).
namespace VR::Library
{
std::unique_ptr<VRMenuTab> CreateGeneralTab();
std::unique_ptr<VRMenuTab> CreateInterfaceTab();
std::unique_ptr<VRMenuTab> CreateGameCubeTab();
std::unique_ptr<VRMenuTab> CreateWiiTab();
std::unique_ptr<VRMenuTab> CreateAdvancedTab();
}  // namespace VR::Library

#endif  // ENABLE_VR
