// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#ifdef ENABLE_VR

#include <array>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>

#include "Common/CommonTypes.h"
#include "Common/Config/Config.h"
#include "VideoCommon/VR/VRLibraryModel.h"

struct BackendInfo;

namespace VR
{
class OpenXRUtilityPage;
}

// The game library in the headset: the covers of the games of the desktop's list, in the Quest
// launcher's layout, and the in-game menu's settings and controls. Picking a cover starts the game.
namespace VR::Library
{
// Between the page, on its session's thread, and the GUI thread, which has the list of games and
// starts them. Both sides are asked for their news: neither waits for the other, since the GUI
// thread joins the session's thread when a game starts. Kept between sessions, so that the library
// comes back as it was. Thread-safe.
class Link
{
public:
  struct View
  {
    Tab tab = Tab::GameCube;
    // Of each tab, in pixels.
    std::array<float, GAME_TAB_COUNT> scroll{};
  };

  // GUI thread: before a session starts.
  void Reset();
  // GUI thread: whenever they change.
  void SetContent(std::shared_ptr<const Content> content);
  // Of the configured video backend, for the settings, which show once it is known.
  void SetBackendInfo(std::shared_ptr<const BackendInfo> info);
  // GUI thread: the path of the game the user picked, once.
  std::optional<std::string> TakeStartRequest();
  // GUI thread: the game taken last did not start.
  void NotifyStartFailed();
  // GUI thread: the settings the user changed, once. Some need more than their new value.
  std::set<Config::Location> TakeChangedSettings();
  // GUI thread: whether the user asked to read the game folders again, once.
  bool TakeRefreshRequest();

  // The session's thread.
  std::shared_ptr<const Content> GetContent() const;
  std::shared_ptr<const BackendInfo> GetBackendInfo() const;
  void RequestStart(std::string path);
  bool TakeStartFailure();
  void NotifySettingsChanged(const std::set<Config::Location>& settings);
  void RequestRefresh();
  View GetView() const;
  void SetView(const View& view);

private:
  mutable std::mutex m_mutex;
  std::shared_ptr<const Content> m_content;
  std::shared_ptr<const BackendInfo> m_backend_info;
  std::optional<std::string> m_start_request;
  bool m_start_failed = false;
  std::set<Config::Location> m_changed_settings;
  bool m_refresh_requested = false;
  View m_view;
};

// `link` needs its content.
std::unique_ptr<OpenXRUtilityPage> CreatePage(std::shared_ptr<Link> link);
}  // namespace VR::Library

#endif  // ENABLE_VR
