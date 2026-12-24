// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#ifdef ENABLE_VR

#include <memory>
#include <string>

struct BackendInfo;

namespace VR
{
class OpenXRManager;
class VRMenuActions;
namespace MenuWidgets
{
class TouchedKeys;
}

// What a tab can use while drawing. Tabs run on the video thread inside the menu's ImGui
// frame; anything that must not run there (savestates, audio stream, controller profiles)
// goes through `actions`.
//
// The VR, Graphics, Audio and Controls tabs are also shown by the game library, while no game runs
// (`in_game` false). They run on the library session's thread then, where g_openxr is null and
// g_backend_info belongs to the GUI thread: tabs use the ones here.
struct VRMenuContext
{
  VRMenuActions& actions;
  MenuWidgets::TouchedKeys& touched;
  // The session the tab is shown in.
  OpenXRManager& manager;
  // What the configured video backend supports.
  const BackendInfo& backend_info;
  bool in_game = true;
  // Empty in the library.
  std::string game_id;
  // Flat-screen mode: the game is shown on a flat panel, stereo-only settings do not apply.
  bool flat_screen = false;
};

class VRMenuTab
{
public:
  virtual ~VRMenuTab() = default;

  virtual const char* GetName() const = 0;
  // Called each time the menu opens.
  virtual void OnOpen(VRMenuContext& context) {}
  virtual void Draw(VRMenuContext& context) = 0;
  // Called each time the menu closes.
  virtual void OnClose(VRMenuContext& context) {}

  // Whether the tab shows what the controllers' buttons do. Only the triggers select meanwhile,
  // for the others to be tried.
  virtual bool ShowsInput() const { return false; }
  // How to use the tab, in the menu's bottom line.
  virtual const char* GetHint() const { return "Trigger: select    Thumbstick: scroll"; }
};

std::unique_ptr<VRMenuTab> CreateMainTab();
std::unique_ptr<VRMenuTab> CreateVRSettingsTab();
std::unique_ptr<VRMenuTab> CreateGraphicsTab();
std::unique_ptr<VRMenuTab> CreateOverridesTab();
std::unique_ptr<VRMenuTab> CreateControlsTab();
std::unique_ptr<VRMenuTab> CreateAudioTab();
std::unique_ptr<VRMenuTab> CreateSavestatesTab();
std::unique_ptr<VRMenuTab> CreateStatsTab();
#ifdef USE_RETRO_ACHIEVEMENTS
std::unique_ptr<VRMenuTab> CreateAchievementsTab();
#endif

// "Save for This Game", at the right end of the line the sub-tabs' names are then drawn on: stores
// the VR and graphics settings changed in the menu as the running game's own settings. Shared by
// the VR and Graphics tabs.
void DrawSaveForGameButton(VRMenuContext& context);

// The rows that show what Dolphin shows over the game's window, over the virtual screen too
// (VR::VRScreenOverlay): its messages, and the performance statistics. Turning one on also turns
// on what it needs of the on-screen display's own settings.
void DrawScreenMessagesRow();
void DrawScreenStatisticsRow();
}  // namespace VR

#endif  // ENABLE_VR
