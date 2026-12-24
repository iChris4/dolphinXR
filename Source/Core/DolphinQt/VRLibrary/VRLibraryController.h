// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#if defined(ENABLE_VR) && defined(HAS_VULKAN)

#include <functional>
#include <memory>
#include <string>
#include <unordered_map>

#include <QObject>

#include "Common/CommonTypes.h"

class GameListModel;
class QTimer;
struct WindowSystemInfo;

namespace Config
{
struct Location;
}
namespace UICommon
{
class GameFile;
}
namespace VR
{
class OpenXRUtilitySession;
}
namespace VR::Library
{
struct Game;
class Link;
struct Picture;
}  // namespace VR::Library

// The game library in the headset (VideoCommon/VR/VRLibraryPage): opens and closes its session,
// gives it the desktop's list of games, and starts the game the user picks.
class VRLibraryController final : public QObject
{
  Q_OBJECT

public:
  using StartGame = std::function<void(const std::string& path)>;
  using GetWindowInfo = std::function<WindowSystemInfo()>;

  // `start_game` boots as a double click in the list of games does. It returns once the boot began
  // or failed.
  VRLibraryController(const GameListModel& games, StartGame start_game,
                      GetWindowInfo get_window_info, QWidget* parent);
  ~VRLibraryController() override;

  // As Dolphin starts without a game. Silent when there is no headset.
  void OpenAtStart();
  // Once emulation stopped, and nothing else is about to start. Silent as well.
  void OpenAfterGame();
  // The Tools menu's item: opens it, with a message when it cannot, or closes it.
  void Toggle();
  void Close();

  bool IsOpen() const { return m_session != nullptr; }
  // The list of games changed, or what it filters.
  void UpdateGames();

signals:
  void OpenChanged(bool open);

private:
  enum class Trigger
  {
    Automatic,
    User,
  };

  void Open(Trigger trigger);
  void Poll();
  void StartPickedGame(const std::string& path);
  void SendGames();
  void UpdateBackendInfo();
  // What the desktop's settings do beside storing the value.
  void OnSettingChanged(const Config::Location& setting);
  // Null without one, and `old` when it is the same picture.
  static std::shared_ptr<const VR::Library::Picture>
  MakeCover(const UICommon::GameFile& game, std::shared_ptr<const VR::Library::Picture> old);
  static std::shared_ptr<const VR::Library::Picture>
  MakeBanner(const UICommon::GameFile& game, std::shared_ptr<const VR::Library::Picture> old);

  const GameListModel& m_games;
  const StartGame m_start_game;
  const GetWindowInfo m_get_window_info;
  QWidget* const m_window;
  QTimer* const m_poll_timer;
  QTimer* const m_games_timer;

  const std::shared_ptr<VR::Library::Link> m_link;
  std::unique_ptr<VR::OpenXRUtilitySession> m_session;
  Trigger m_trigger = Trigger::Automatic;
  bool m_starting_game = false;
  // The game running or about to was picked in the library.
  bool m_started_from_library = false;
  // What m_link's backend info was made for.
  std::string m_backend;
  int m_adapter = 0;

  // The pictures sent last, by the game's path, with the file they come from: the headset keeps
  // the ones that stay the same objects.
  struct Pictures
  {
    std::shared_ptr<const UICommon::GameFile> source;
    std::shared_ptr<const VR::Library::Picture> cover;
    std::shared_ptr<const VR::Library::Picture> banner;
  };
  std::unordered_map<std::string, Pictures> m_pictures;
};

#endif
