// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "DolphinQt/VRLibrary/VRLibraryController.h"

#if defined(ENABLE_VR) && defined(HAS_VULKAN)

#include <optional>
#include <utility>

#include <QModelIndex>
#include <QTimer>
#include <QWidget>

#include "Common/Config/Config.h"
#include "Common/Logging/Log.h"
#include "Common/WindowSystemInfo.h"
#include "Core/Config/GraphicsSettings.h"
#include "Core/Config/MainSettings.h"
#include "Core/Config/UISettings.h"
#include "Core/Core.h"
#include "Core/DolphinAnalytics.h"
#include "Core/System.h"
#include "DolphinQt/GameList/GameListModel.h"
#include "DolphinQt/QtUtils/ModalMessageBox.h"
#include "DolphinQt/Settings.h"
#ifdef USE_DISCORD_PRESENCE
#include "UICommon/DiscordPresence.h"
#endif
#include "UICommon/GameFile.h"
#include "VideoCommon/GPUDeviceLost.h"
#include "VideoCommon/VR/HeadsetRuntime.h"
#include "VideoCommon/VR/OpenXRManager.h"
#include "VideoCommon/VR/OpenXRUtilityPage.h"
#include "VideoCommon/VR/OpenXRUtilitySession.h"
#include "VideoCommon/VR/VRLibraryModel.h"
#include "VideoCommon/VR/VRLibraryPage.h"
#include "VideoCommon/VideoBackendBase.h"
#include "VideoCommon/VideoConfig.h"

namespace
{
bool IsEmulationStopped()
{
  return Core::GetState(Core::System::GetInstance()) == Core::State::Uninitialized;
}

// A new object only when the picture is another one.
std::shared_ptr<const VR::Library::Picture>
KeepIfSame(std::shared_ptr<const VR::Library::Picture> old, VR::Library::Picture picture)
{
  if (old && *old == picture)
    return old;
  return std::make_shared<const VR::Library::Picture>(std::move(picture));
}
}  // namespace

VRLibraryController::VRLibraryController(const GameListModel& games, StartGame start_game,
                                         GetWindowInfo get_window_info, QWidget* parent)
    : QObject(parent), m_games(games), m_start_game(std::move(start_game)),
      m_get_window_info(std::move(get_window_info)), m_window(parent),
      m_poll_timer(new QTimer(this)), m_games_timer(new QTimer(this)),
      m_link(std::make_shared<VR::Library::Link>())
{
  m_poll_timer->setInterval(100);
  connect(m_poll_timer, &QTimer::timeout, this, &VRLibraryController::Poll);

  // Games are added one by one while folders are read.
  m_games_timer->setInterval(300);
  m_games_timer->setSingleShot(true);
  connect(m_games_timer, &QTimer::timeout, this, &VRLibraryController::SendGames);
  connect(&games, &GameListModel::rowsInserted, this, &VRLibraryController::UpdateGames);
  connect(&games, &GameListModel::rowsRemoved, this, &VRLibraryController::UpdateGames);
  connect(&games, &GameListModel::dataChanged, this, &VRLibraryController::UpdateGames);
  connect(&games, &GameListModel::layoutChanged, this, &VRLibraryController::UpdateGames);
}

VRLibraryController::~VRLibraryController()
{
  m_poll_timer->stop();
  // Waits for the session's thread.
  m_session.reset();
}

void VRLibraryController::OpenAtStart()
{
  if (Config::Get(Config::GFX_VR_LIBRARY_AT_START))
    Open(Trigger::Automatic);
}

void VRLibraryController::OpenAfterGame()
{
  // Both are asked, so that neither stays for the next game.
  const bool ran_in_vr = VR::OpenXRManager::TakeGameSessionStarted();
  const bool from_library = std::exchange(m_started_from_library, false);
  if ((ran_in_vr || from_library) && Config::Get(Config::GFX_VR_LIBRARY_AFTER_GAME))
    Open(Trigger::Automatic);
}

void VRLibraryController::Toggle()
{
  if (m_session)
    Close();
  else
    Open(Trigger::User);
}

void VRLibraryController::Close()
{
  if (!m_session)
    return;
  m_poll_timer->stop();
  m_games_timer->stop();
  m_session.reset();
  emit OpenChanged(false);
}

void VRLibraryController::Open(Trigger trigger)
{
  if (m_session)
    return;

  if (trigger == Trigger::Automatic)
  {
    if (!Config::Get(Config::GFX_VR_ENABLE_OPENXR) || !IsEmulationStopped() ||
        VideoCommon::WasGPUDeviceLostInThisProcess())
    {
      return;
    }
    if (VR::WouldOpenXRStartSteamVR())
    {
      INFO_LOG_FMT(OPENXR, "VR library: not opened, SteamVR is not running");
      return;
    }
  }
  else if (!IsEmulationStopped())
  {
    ModalMessageBox::warning(m_window, tr("VR Game Library"),
                             tr("Stop the game before opening the library."));
    return;
  }

  m_trigger = trigger;
  m_link->Reset();
  SendGames();
  m_backend.clear();
  m_link->SetBackendInfo(nullptr);

  m_session = std::make_unique<VR::OpenXRUtilitySession>();
  // A start that fails at once is told by Poll() as well.
  m_session->Start(VR::Library::CreatePage(m_link));
  m_poll_timer->start();
  emit OpenChanged(true);
}

void VRLibraryController::Poll()
{
  // A message box of the start of a game runs this too.
  if (!m_session || m_starting_game)
    return;

  switch (m_session->GetState())
  {
  case VR::OpenXRUtilitySessionState::Starting:
    return;
  case VR::OpenXRUtilitySessionState::Running:
    break;
  case VR::OpenXRUtilitySessionState::Failed:
  {
    const VR::OpenXRUtilitySessionFailure reason = m_session->GetFailureReason();
    const QString message = QString::fromStdString(m_session->GetFailureMessage());
    Close();
    // The runtime closed it (the headset was turned off), or nobody asked for it.
    if (m_trigger == Trigger::User && reason != VR::OpenXRUtilitySessionFailure::SessionLost)
      ModalMessageBox::warning(m_window, tr("VR Game Library"), message);
    return;
  }
  default:
    Close();
    return;
  }

  UpdateBackendInfo();
  for (const Config::Location& setting : m_link->TakeChangedSettings())
    OnSettingChanged(setting);
  if (m_link->TakeRefreshRequest())
  {
    Settings::Instance().ReloadTitleDB();
    Settings::Instance().RefreshGameList();
  }
  if (const std::optional<std::string> path = m_link->TakeStartRequest())
    StartPickedGame(*path);
}

void VRLibraryController::OnSettingChanged(const Config::Location& setting)
{
  Settings& settings = Settings::Instance();
  if (setting == Config::MAIN_USE_GAME_COVERS.GetLocation())
  {
    emit settings.MetadataRefreshRequested();
  }
  else if (setting == Config::MAIN_USE_BUILT_IN_TITLE_DATABASE.GetLocation() ||
           setting == Config::MAIN_RECURSIVE_ISO_PATHS.GetLocation())
  {
    settings.RefreshGameList();
  }
  else if (setting == Config::MAIN_ENABLE_CHEATS.GetLocation())
  {
    emit settings.EnableCheatsChanged(Config::Get(Config::MAIN_ENABLE_CHEATS));
  }
  else if (setting == Config::GFX_MODS_ENABLE.GetLocation())
  {
    emit settings.EnableGfxModsChanged(Config::Get(Config::GFX_MODS_ENABLE));
  }
  else if (setting == Config::MAIN_FALLBACK_REGION.GetLocation())
  {
    emit settings.FallbackRegionChanged(settings.GetFallbackRegion());
  }
  else if (setting == Config::MAIN_AUTOUPDATE_UPDATE_TRACK.GetLocation())
  {
    emit settings.AutoUpdateTrackChanged(settings.GetAutoUpdateTrack());
  }
#if defined(USE_ANALYTICS) && USE_ANALYTICS
  else if (setting == Config::MAIN_ANALYTICS_ENABLED.GetLocation())
  {
    DolphinAnalytics::Instance().ReloadConfig();
    emit settings.AnalyticsToggled(settings.IsAnalyticsEnabled());
  }
#endif
#ifdef USE_DISCORD_PRESENCE
  else if (setting == Config::MAIN_USE_DISCORD_PRESENCE.GetLocation())
  {
    // It connects or disconnects when it is what changes the setting.
    const Config::ConfigChangeCallbackGuard guard;
    const bool enabled = Config::Get(Config::MAIN_USE_DISCORD_PRESENCE);
    Config::SetBase(Config::MAIN_USE_DISCORD_PRESENCE, !enabled);
    Discord::SetDiscordPresenceEnabled(enabled);
  }
#endif
}

void VRLibraryController::StartPickedGame(const std::string& path)
{
  m_starting_game = true;
  m_started_from_library = true;
  m_start_game(path);
  m_starting_game = false;
  if (!IsEmulationStopped())
    return;

  // It did not start. The library is still open, unless the boot failed late.
  m_started_from_library = false;
  if (m_session && m_session->GetState() == VR::OpenXRUtilitySessionState::Running)
  {
    m_link->NotifyStartFailed();
    return;
  }
  Close();
  Open(Trigger::Automatic);
}

void VRLibraryController::UpdateGames()
{
  if (m_session && !m_games_timer->isActive())
    m_games_timer->start();
}

void VRLibraryController::SendGames()
{
  auto content = std::make_shared<VR::Library::Content>();
  std::unordered_map<std::string, Pictures> pictures;
  const int count = m_games.rowCount({});
  for (int i = 0; i < count; ++i)
  {
    if (!m_games.PassesFilters(i))
      continue;
    const std::shared_ptr<const UICommon::GameFile> file = m_games.GetGameFile(i);
    const auto get_text = [&](GameListModel::Column column) {
      return m_games.data(m_games.index(i, static_cast<int>(column)), Qt::DisplayRole)
          .toString()
          .toStdString();
    };

    VR::Library::Game game;
    game.path = file->GetFilePath();
    // With the disc's number, as in the list.
    game.title = get_text(GameListModel::Column::Title);
    game.maker = get_text(GameListModel::Column::Maker);

    Pictures& entry = pictures[game.path];
    if (const auto it = m_pictures.find(game.path); it != m_pictures.end())
      entry = std::move(it->second);
    if (entry.source != file)
    {
      entry.source = file;
      entry.cover = MakeCover(*file, std::move(entry.cover));
      entry.banner = MakeBanner(*file, std::move(entry.banner));
    }
    game.cover = entry.cover;
    game.banner = entry.banner;

    const auto tab = static_cast<size_t>(VR::Library::GetTabForPlatform(file->GetPlatform()));
    content->games[tab].push_back(std::move(game));
  }
  for (std::vector<VR::Library::Game>& games : content->games)
    VR::Library::SortGames(&games);
  m_pictures = std::move(pictures);
  m_link->SetContent(std::move(content));
}

std::shared_ptr<const VR::Library::Picture>
VRLibraryController::MakeCover(const UICommon::GameFile& game,
                               std::shared_ptr<const VR::Library::Picture> old)
{
  const UICommon::GameCover& cover = game.GetCoverImage();
  if (cover.empty())
    return nullptr;
  VR::Library::Picture picture;
  picture.png = cover.buffer;
  return KeepIfSame(std::move(old), std::move(picture));
}

std::shared_ptr<const VR::Library::Picture>
VRLibraryController::MakeBanner(const UICommon::GameFile& game,
                                std::shared_ptr<const VR::Library::Picture> old)
{
  const UICommon::GameBanner& banner = game.GetBannerImage();
  if (banner.empty())
    return nullptr;
  VR::Library::Picture picture;
  picture.width = banner.width;
  picture.height = banner.height;
  picture.pixels.reserve(banner.buffer.size() * 4);
  // Blue in the lowest byte.
  for (const u32 pixel : banner.buffer)
  {
    picture.pixels.insert(
        picture.pixels.end(),
        {static_cast<u8>(pixel >> 16), static_cast<u8>(pixel >> 8), static_cast<u8>(pixel), 0xFF});
  }
  return KeepIfSame(std::move(old), std::move(picture));
}

void VRLibraryController::UpdateBackendInfo()
{
  // What the settings can offer depends on the backend and its GPU, which the desktop's settings
  // can change meanwhile. Asked once the session runs: it takes a moment, for nothing when there
  // is no headset, and the session notes things in g_backend_info while it starts.
  std::string backend = Config::Get(Config::MAIN_GFX_BACKEND);
  const int adapter = Config::Get(Config::GFX_ADAPTER);
  if (!m_backend.empty() && backend == m_backend && adapter == m_adapter)
    return;
  m_backend = std::move(backend);
  m_adapter = adapter;
  VideoBackendBase::PopulateBackendInfo(m_get_window_info());
  m_link->SetBackendInfo(std::make_shared<const BackendInfo>(g_backend_info));
}

#endif
