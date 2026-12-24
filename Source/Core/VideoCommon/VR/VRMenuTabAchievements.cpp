// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#ifdef USE_RETRO_ACHIEVEMENTS

#include <algorithm>
#include <array>
#include <cfloat>
#include <ctime>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/chrono.h>
#include <fmt/format.h>
#include <imgui.h>
#include <rcheevos/include/rc_client.h>

#include "Common/CommonTypes.h"
#include "Common/Config/Config.h"
#include "Common/TimeUtil.h"
#include "Common/Timer.h"
#include "Core/AchievementManager.h"
#include "Core/Config/AchievementSettings.h"

#include "VideoCommon/AbstractGfx.h"
#include "VideoCommon/AbstractTexture.h"
#include "VideoCommon/TextureConfig.h"
#include "VideoCommon/VR/VRMenuActions.h"
#include "VideoCommon/VR/VRMenuTabs.h"
#include "VideoCommon/VR/VRMenuWidgets.h"

namespace VR
{
namespace
{
using MenuWidgets::AddElidedText;
using MenuWidgets::AddText;
using MenuWidgets::DIM_COLOR;
using MenuWidgets::MeasureText;
using MenuWidgets::TITLE_COLOR;

// As in the desktop's window: gold for what was unlocked in hardcore mode, blue for the rest.
constexpr ImU32 HARDCORE_COLOR = IM_COL32(255, 215, 0, 255);
constexpr ImU32 SOFTCORE_COLOR = IM_COL32(60, 150, 235, 255);
constexpr ImU32 BAR_COLOR = IM_COL32(56, 64, 78, 255);
constexpr ImU32 EMPTY_BADGE_COLOR = IM_COL32(45, 52, 64, 255);

constexpr float TITLE_SIZE = 28.0f;
constexpr float TEXT_SIZE = 23.0f;
constexpr float CARD_PADDING = 16.0f;

// How often the lists are read again while they show.
constexpr u64 REFRESH_US = 1'000'000;
// How often a picture that still is the default one is asked for again.
constexpr u64 BADGE_RETRY_US = 2'000'000;
constexpr size_t MAX_BADGES_PER_REQUEST = 16;

struct Achievement
{
  u32 id = 0;
  std::string title;
  std::string description;
  u32 points = 0;
  bool unlocked = false;
  bool hardcore = false;
  std::string unlock_date;
  // How far it is, 0 to 100, with its text ("5/10").
  float measured_percent = 0.0f;
  std::string measured_progress;
};

struct AchievementGroup
{
  std::string label;
  std::vector<Achievement> achievements;
};

struct LeaderboardEntry
{
  u32 rank = 0;
  std::string name;
  std::string score;
  bool is_player = false;
};

struct Leaderboard
{
  std::string title;
  std::string description;
  // The attempt in progress.
  bool tracking = false;
  std::string value;
  std::vector<LeaderboardEntry> entries;
};

struct LeaderboardGroup
{
  std::string label;
  std::vector<Leaderboard> leaderboards;
};

enum class State
{
  Unknown,
  Disabled,
  LoggedOut,
  LoadingGame,
  NoAchievements,
  Ready,
};

// What the tab shows, copied from AchievementManager.
struct Snapshot
{
  State state = State::Unknown;
  std::string player;
  std::string game;
  std::string rich_presence;
  bool hardcore = false;
  u32 unlocked = 0;
  u32 total = 0;
  u32 points = 0;
  u32 total_points = 0;
  std::vector<AchievementGroup> achievements;
  std::vector<LeaderboardGroup> leaderboards;
};

enum class BadgeKind
{
  Game,
  Locked,
  Unlocked,
};
// With the achievement's ID.
using BadgeKey = std::pair<BadgeKind, u32>;

struct BadgeRequest
{
  BadgeKey key;
  bool has_default = false;
};
struct BadgePixels
{
  BadgeKey key;
  bool is_default = false;
  // Empty while it still is the default picture the tab has.
  u32 width = 0;
  u32 height = 0;
  std::vector<u8> data;
};

std::string ToString(const char* text)
{
  return text ? std::string(text) : std::string();
}

std::vector<AchievementGroup> ReadAchievements(rc_client_t* client)
{
  std::vector<AchievementGroup> groups;
  rc_client_achievement_list_t* const list =
      rc_client_create_achievement_list(client, RC_CLIENT_ACHIEVEMENT_CATEGORY_CORE_AND_UNOFFICIAL,
                                        RC_CLIENT_ACHIEVEMENT_LIST_GROUPING_PROGRESS);
  if (!list)
    return groups;
  for (u32 i = 0; i < list->num_buckets; ++i)
  {
    const rc_client_achievement_bucket_t& bucket = list->buckets[i];
    AchievementGroup& group = groups.emplace_back();
    group.label = ToString(bucket.label);
    for (u32 j = 0; j < bucket.num_achievements; ++j)
    {
      const rc_client_achievement_t& source = *bucket.achievements[j];
      Achievement& achievement = group.achievements.emplace_back();
      achievement.id = source.id;
      achievement.title = ToString(source.title);
      achievement.description = ToString(source.description);
      achievement.points = source.points;
      achievement.unlocked = source.unlocked != RC_CLIENT_ACHIEVEMENT_UNLOCKED_NONE;
      achievement.hardcore = (source.unlocked & RC_CLIENT_ACHIEVEMENT_UNLOCKED_HARDCORE) != 0;
      if (achievement.unlocked && source.unlock_time != 0)
      {
        if (const std::optional<std::tm> time = Common::LocalTime(source.unlock_time))
          achievement.unlock_date = fmt::format("{:%d %b %Y}", *time);
      }
      if (!achievement.unlocked && source.measured_percent > 0.0f)
      {
        achievement.measured_percent = source.measured_percent;
        achievement.measured_progress = source.measured_progress;
      }
    }
  }
  rc_client_destroy_achievement_list(list);
  return groups;
}

// The entries the desktop's window shows: the first four, or the first one and those around the
// player.
std::vector<LeaderboardEntry>
ReadLeaderboardEntries(const AchievementManager::LeaderboardStatus& board)
{
  std::array<u32, 4> indices{1, 2, 3, 4};
  if (board.player_index > indices.size() - 1)
  {
    const u32 offset = static_cast<u32>(board.entries.count(board.player_index + 1));
    for (u32 i = 1; i < indices.size(); ++i)
      indices[i] = board.player_index - 3 + offset + i;
  }

  std::vector<LeaderboardEntry> entries;
  for (const u32 index : indices)
  {
    const auto it = board.entries.find(index);
    if (it == board.entries.end())
      continue;
    entries.push_back({it->second.rank, it->second.username, it->second.score.data(),
                       index == board.player_index});
  }
  return entries;
}

std::vector<LeaderboardGroup> ReadLeaderboards(AchievementManager& manager)
{
  std::vector<LeaderboardGroup> groups;
  rc_client_leaderboard_list_t* const list = rc_client_create_leaderboard_list(
      manager.GetClient(), RC_CLIENT_LEADERBOARD_LIST_GROUPING_TRACKING);
  if (!list)
    return groups;
  for (u32 i = 0; i < list->num_buckets; ++i)
  {
    const rc_client_leaderboard_bucket_t& bucket = list->buckets[i];
    LeaderboardGroup& group = groups.emplace_back();
    group.label = ToString(bucket.label);
    for (u32 j = 0; j < bucket.num_leaderboards; ++j)
    {
      const rc_client_leaderboard_t& source = *bucket.leaderboards[j];
      Leaderboard& leaderboard = group.leaderboards.emplace_back();
      leaderboard.title = ToString(source.title);
      leaderboard.description = ToString(source.description);
      leaderboard.tracking = source.state == RC_CLIENT_LEADERBOARD_STATE_TRACKING;
      if (leaderboard.tracking)
        leaderboard.value = ToString(source.tracker_value);
      if (const auto* status = manager.GetLeaderboardInfo(source.id))
        leaderboard.entries = ReadLeaderboardEntries(*status);
    }
  }
  rc_client_destroy_leaderboard_list(list);
  return groups;
}

Snapshot ReadSnapshot()
{
  Snapshot snapshot;
  if (!Config::Get(Config::RA_ENABLED))
  {
    snapshot.state = State::Disabled;
    return snapshot;
  }

  AchievementManager& manager = AchievementManager::GetInstance();
  std::lock_guard lock{manager.GetLock()};
  rc_client_t* const client = manager.GetClient();
  if (!client || !manager.HasAPIToken())
  {
    snapshot.state = State::LoggedOut;
    return snapshot;
  }
  snapshot.player = manager.GetPlayerDisplayName();
  if (!manager.IsGameLoaded())
  {
    const int load_state = rc_client_get_load_game_state(client);
    snapshot.state = load_state == RC_CLIENT_LOAD_GAME_STATE_NONE ||
                             load_state == RC_CLIENT_LOAD_GAME_STATE_DONE ||
                             load_state == RC_CLIENT_LOAD_GAME_STATE_ABORTED ?
                         State::NoAchievements :
                         State::LoadingGame;
    return snapshot;
  }

  snapshot.state = State::Ready;
  snapshot.game = manager.GetGameDisplayName();
  snapshot.rich_presence = manager.GetRichPresence().data();
  snapshot.hardcore = manager.IsHardcoreModeActive();
  rc_client_user_game_summary_t summary{};
  rc_client_get_user_game_summary(client, &summary);
  snapshot.unlocked = summary.num_unlocked_achievements;
  snapshot.total = summary.num_core_achievements;
  snapshot.points = summary.points_unlocked;
  snapshot.total_points = summary.points_core;
  snapshot.achievements = ReadAchievements(client);
  snapshot.leaderboards = ReadLeaderboards(manager);
  return snapshot;
}

BadgePixels ReadBadge(const BadgeRequest& request)
{
  AchievementManager& manager = AchievementManager::GetInstance();
  std::lock_guard lock{manager.GetLock()};
  const auto& [kind, id] = request.key;
  const AchievementManager::Badge& badge =
      kind == BadgeKind::Game ? manager.GetGameBadge() :
                                manager.GetAchievementBadge(id, kind == BadgeKind::Locked);

  BadgePixels pixels{.key = request.key, .is_default = manager.IsDefaultBadge(badge)};
  if ((pixels.is_default && request.has_default) || badge.data.empty())
    return pixels;
  pixels.width = badge.width;
  pixels.height = badge.height;
  pixels.data.assign(badge.data.begin(), badge.data.end());
  return pixels;
}

// The RetroAchievements of the running game: the list with its progress, the leaderboards, and
// what of them shows on the virtual screen while playing.
//
// The achievement runtime has a lock the CPU thread holds while it checks the game's memory, so
// nothing here takes it: the host thread copies the lists and the pictures.
class AchievementsTab final : public VRMenuTab
{
public:
  const char* GetName() const override { return "Achievements"; }

  void OnOpen(VRMenuContext& context) override { RequestSnapshot(context); }

  void Draw(VRMenuContext& context) override
  {
    TakeResults();
    if (Common::Timer::NowUs() - m_snapshot_request_us >= REFRESH_US)
      RequestSnapshot(context);

    if (ImGui::BeginTabBar("##pages"))
    {
      if (MenuWidgets::BeginPage("List"))
      {
        if (DrawState())
          DrawAchievements();
        MenuWidgets::EndPage();
      }
      if (MenuWidgets::BeginPage("Leaderboards"))
      {
        if (DrawState())
          DrawLeaderboards();
        MenuWidgets::EndPage();
      }
      if (MenuWidgets::BeginPage("On the Screen"))
      {
        DrawSettings();
        MenuWidgets::EndPage();
      }
      ImGui::EndTabBar();
    }

    RequestBadges(context);
  }

private:
  // Written by the host thread's jobs, which may run after the menu is gone.
  struct Shared
  {
    std::mutex mutex;
    std::shared_ptr<const Snapshot> snapshot;
    bool snapshot_pending = false;
    std::vector<BadgePixels> badges;
    bool badges_pending = false;
  };

  struct Badge
  {
    std::unique_ptr<AbstractTexture> texture;
    bool is_default = false;
    u64 time_us = 0;
  };

  struct Card
  {
    ImVec2 min;
    ImVec2 max;
    bool hovered = false;
  };

  void RequestSnapshot(VRMenuContext& context)
  {
    {
      std::lock_guard lock{m_shared->mutex};
      if (m_shared->snapshot_pending)
        return;
      m_shared->snapshot_pending = true;
    }
    m_snapshot_request_us = Common::Timer::NowUs();
    context.actions.RunInBackground([shared = m_shared](Core::System&) {
      auto snapshot = std::make_shared<const Snapshot>(ReadSnapshot());
      std::lock_guard lock{shared->mutex};
      shared->snapshot = std::move(snapshot);
      shared->snapshot_pending = false;
    });
  }

  // Asks for the pictures the drawn cards miss.
  void RequestBadges(VRMenuContext& context)
  {
    if (m_wanted_badges.empty())
      return;
    std::vector<BadgeRequest> requests = std::exchange(m_wanted_badges, {});
    {
      std::lock_guard lock{m_shared->mutex};
      if (m_shared->badges_pending)
        return;
      m_shared->badges_pending = true;
    }
    requests.resize(std::min(requests.size(), MAX_BADGES_PER_REQUEST));
    context.actions.RunInBackground(
        [shared = m_shared, requests = std::move(requests)](Core::System&) {
          std::vector<BadgePixels> badges;
          for (const BadgeRequest& request : requests)
            badges.push_back(ReadBadge(request));
          std::lock_guard lock{shared->mutex};
          shared->badges = std::move(badges);
          shared->badges_pending = false;
        });
  }

  void TakeResults()
  {
    std::vector<BadgePixels> badges;
    {
      std::lock_guard lock{m_shared->mutex};
      m_snapshot = m_shared->snapshot;
      badges = std::exchange(m_shared->badges, {});
    }

    for (const BadgePixels& pixels : badges)
    {
      Badge& badge = m_badges[pixels.key];
      badge.is_default = pixels.is_default;
      badge.time_us = Common::Timer::NowUs();
      if (pixels.data.empty())
        continue;
      const TextureConfig config(pixels.width, pixels.height, 1, 1, 1, AbstractTextureFormat::RGBA8,
                                 0, AbstractTextureType::Texture_2DArray);
      badge.texture = g_gfx->CreateTexture(config, "VR menu achievement badge");
      if (badge.texture)
      {
        badge.texture->Load(0, pixels.width, pixels.height, pixels.width, pixels.data.data(),
                            pixels.data.size());
      }
    }
  }

  void DrawBadge(ImDrawList* list, const BadgeKey& key, const ImVec2& position, float size,
                 std::optional<ImU32> frame)
  {
    const ImVec2 end{position.x + size, position.y + size};
    const auto it = m_badges.find(key);
    const bool known = it != m_badges.end();
    // A default picture may only stand in for one that is being downloaded.
    if (!known ||
        (it->second.is_default && Common::Timer::NowUs() - it->second.time_us >= BADGE_RETRY_US))
    {
      m_wanted_badges.push_back({key, known && it->second.is_default && it->second.texture});
    }
    if (known && it->second.texture)
      list->AddImage(*it->second.texture, position, end);
    else
      list->AddRectFilled(position, end, EMPTY_BADGE_COLOR);
    if (frame)
    {
      constexpr float WIDTH = 4.0f;
      list->AddRect({position.x - WIDTH * 0.5f, position.y - WIDTH * 0.5f},
                    {end.x + WIDTH * 0.5f, end.y + WIDTH * 0.5f}, *frame, 0.0f, 0, WIDTH);
    }
  }

  static void DrawBar(ImDrawList* list, const ImVec2& position, const ImVec2& size, float fraction,
                      ImU32 color)
  {
    const float rounding = size.y * 0.5f;
    list->AddRectFilled(position, {position.x + size.x, position.y + size.y}, BAR_COLOR, rounding);
    const float width = size.x * std::clamp(fraction, 0.0f, 1.0f);
    if (width >= 1.0f)
    {
      list->AddRectFilled(position, {position.x + std::max(width, size.y), position.y + size.y},
                          color, rounding);
    }
  }

  // The next card of the page, as wide as it. Returns nothing while it is scrolled out of sight.
  static std::optional<Card> AddCard(float height)
  {
    Card card;
    card.min = ImGui::GetCursorScreenPos();
    const float width = ImGui::GetContentRegionAvail().x;
    ImGui::Dummy({width, height});
    if (!ImGui::IsItemVisible())
      return std::nullopt;
    card.max = {card.min.x + width, card.min.y + height};
    card.hovered = ImGui::IsItemHovered();
    ImGui::GetWindowDrawList()->AddRectFilled(card.min, card.max, MenuWidgets::CARD_COLOR,
                                              MenuWidgets::CARD_ROUNDING);
    return card;
  }

  // Text on up to two lines. Returns whether it was cut.
  static bool AddTwoLines(ImDrawList* list, float size, const ImVec2& position, ImU32 color,
                          std::string_view text, float max_width)
  {
    if (MeasureText(size, text) <= max_width)
    {
      AddText(list, size, position, color, text);
      return false;
    }
    const char* const begin = text.data();
    const char* const end = begin + text.size();
    const char* line_end = ImGui::GetFont()->CalcWordWrapPosition(size, begin, end, max_width);
    if (line_end == begin)
      line_end = end;
    AddText(list, size, position, color, {begin, line_end});
    while (line_end != end && (*line_end == ' ' || *line_end == '\n'))
      ++line_end;
    return AddElidedText(list, size, {position.x, position.y + size * 1.2f}, color, {line_end, end},
                         max_width);
  }

  static void AddRightText(ImDrawList* list, float size, float right, float y, ImU32 color,
                           std::string_view text)
  {
    AddText(list, size, {right - MeasureText(size, text), y}, color, text);
  }

  // Returns true when there are lists to draw; else says why there are none.
  bool DrawState() const
  {
    const State state = m_snapshot ? m_snapshot->state : State::Unknown;
    if (state == State::Ready)
      return true;

#ifdef ANDROID
    constexpr char LOG_IN[] = "Log in outside of VR: Settings > Config > RetroAchievements.";
#else
    constexpr char LOG_IN[] = "Log in from Dolphin's window: Tools > Achievements.";
#endif
    ImGui::Spacing();
    ImGui::PushTextWrapPos(0.0f);
    switch (state)
    {
    case State::Disabled:
      ImGui::TextUnformatted("RetroAchievements is turned off.");
      ImGui::TextDisabled("%s", LOG_IN);
      break;
    case State::LoggedOut:
      ImGui::TextUnformatted("You are not logged in to RetroAchievements.");
      ImGui::TextDisabled("%s", LOG_IN);
      break;
    case State::LoadingGame:
      ImGui::TextUnformatted("Loading the game's achievements...");
      break;
    case State::NoAchievements:
      ImGui::TextUnformatted("RetroAchievements has nothing for this game.");
      ImGui::TextDisabled("It may have no achievements yet, or not for this version of the game. "
                          "A modified game is not recognized either.");
      break;
    default:
      break;
    }
    ImGui::PopTextWrapPos();
    return false;
  }

  void DrawHeader()
  {
    const Snapshot& snapshot = *m_snapshot;
    constexpr float BADGE_SIZE = 96.0f;
    constexpr float HEIGHT = 152.0f;
    const std::optional<Card> card = AddCard(HEIGHT);
    if (!card)
      return;
    ImDrawList* const list = ImGui::GetWindowDrawList();
    const ImU32 mode_color = snapshot.hardcore ? HARDCORE_COLOR : SOFTCORE_COLOR;
    const bool all_unlocked = snapshot.total != 0 && snapshot.unlocked >= snapshot.total;
    DrawBadge(list, {BadgeKind::Game, 0},
              {card->min.x + CARD_PADDING + 4.0f, card->min.y + (HEIGHT - BADGE_SIZE) * 0.5f},
              BADGE_SIZE, all_unlocked ? std::optional<ImU32>{mode_color} : std::nullopt);

    const float left = card->min.x + CARD_PADDING + BADGE_SIZE + 28.0f;
    const float right = card->max.x - CARD_PADDING - 4.0f;
    float y = card->min.y + CARD_PADDING;
    const std::string_view mode = snapshot.hardcore ? "Hardcore" : "Softcore";
    AddRightText(list, TEXT_SIZE, right, y + 4.0f, mode_color, mode);
    AddElidedText(list, TITLE_SIZE, {left, y}, TITLE_COLOR, snapshot.game,
                  right - left - MeasureText(TEXT_SIZE, mode) - 24.0f);
    y += 38.0f;
    AddElidedText(list, TEXT_SIZE, {left, y}, DIM_COLOR,
                  fmt::format("{}: {} of {} achievements, {} of {} points", snapshot.player,
                              snapshot.unlocked, snapshot.total, snapshot.points,
                              snapshot.total_points),
                  right - left);
    y += 36.0f;
    DrawBar(list, {left, y}, {right - left, 12.0f},
            snapshot.total == 0 ? 0.0f : static_cast<float>(snapshot.unlocked) / snapshot.total,
            mode_color);
    y += 20.0f;
    AddElidedText(list, TEXT_SIZE, {left, y}, TITLE_COLOR, snapshot.rich_presence, right - left);
  }

  void DrawAchievement(const Achievement& achievement)
  {
    constexpr float BADGE_SIZE = 76.0f;
    constexpr float HEIGHT = BADGE_SIZE + 2.0f * CARD_PADDING;
    constexpr float STATUS_WIDTH = 230.0f;
    const std::optional<Card> card = AddCard(HEIGHT);
    if (!card)
      return;

    ImDrawList* const list = ImGui::GetWindowDrawList();
    std::optional<ImU32> frame;
    if (achievement.unlocked)
      frame = achievement.hardcore ? HARDCORE_COLOR : SOFTCORE_COLOR;
    DrawBadge(list,
              {achievement.unlocked ? BadgeKind::Unlocked : BadgeKind::Locked, achievement.id},
              {card->min.x + CARD_PADDING, card->min.y + CARD_PADDING}, BADGE_SIZE, frame);

    // Points, then when it was unlocked or how far it is.
    const float right = card->max.x - CARD_PADDING - 4.0f;
    const float status_left = right - STATUS_WIDTH;
    AddRightText(list, TEXT_SIZE, right, card->min.y + CARD_PADDING, TITLE_COLOR,
                 fmt::format("{} point{}", achievement.points, achievement.points == 1 ? "" : "s"));
    const float status_y = card->min.y + CARD_PADDING + 40.0f;
    if (achievement.unlocked)
    {
      AddRightText(list, TEXT_SIZE, right, status_y, *frame,
                   achievement.unlock_date.empty() ? "Unlocked" : achievement.unlock_date);
    }
    else if (achievement.measured_percent > 0.0f)
    {
      AddRightText(list, TEXT_SIZE, right, status_y - 4.0f, DIM_COLOR,
                   achievement.measured_progress);
      DrawBar(list, {status_left, status_y + 26.0f}, {STATUS_WIDTH, 10.0f},
              achievement.measured_percent / 100.0f, SOFTCORE_COLOR);
    }

    const float left = card->min.x + CARD_PADDING + BADGE_SIZE + 20.0f;
    const float width = status_left - 24.0f - left;
    const float top = card->min.y + CARD_PADDING - 4.0f;
    bool cut = AddElidedText(list, TITLE_SIZE, {left, top}, TITLE_COLOR, achievement.title, width);
    cut |= AddTwoLines(list, TEXT_SIZE, {left, top + 34.0f}, DIM_COLOR, achievement.description,
                       width);
    if (cut)
      MenuWidgets::ItemTooltip((achievement.title + "\n\n" + achievement.description).c_str());
  }

  void DrawAchievements()
  {
    DrawHeader();
    if (m_snapshot->total == 0 && m_snapshot->achievements.empty())
    {
      ImGui::Spacing();
      ImGui::TextDisabled("This game has no achievements yet.");
      return;
    }
    ImGui::PushStyleVarY(ImGuiStyleVar_ItemSpacing, 8.0f);
    for (const AchievementGroup& group : m_snapshot->achievements)
    {
      MenuWidgets::SectionHeader(
          fmt::format("{} ({})", group.label, group.achievements.size()).c_str());
      for (const Achievement& achievement : group.achievements)
        DrawAchievement(achievement);
    }
    ImGui::PopStyleVar();
  }

  static void DrawLeaderboard(const Leaderboard& leaderboard)
  {
    constexpr float LINE = 32.0f;
    const float height = 2.0f * CARD_PADDING + 38.0f + TEXT_SIZE +
                         (leaderboard.entries.empty() ? 0.0f : LINE + 10.0f);
    const std::optional<Card> card = AddCard(height);
    if (!card)
      return;

    ImDrawList* const list = ImGui::GetWindowDrawList();
    const float left = card->min.x + CARD_PADDING + 4.0f;
    const float right = card->max.x - CARD_PADDING - 4.0f;
    float y = card->min.y + CARD_PADDING - 2.0f;
    float title_width = right - left;
    if (leaderboard.tracking)
    {
      AddRightText(list, TITLE_SIZE, right, y, HARDCORE_COLOR, leaderboard.value);
      title_width -= MeasureText(TITLE_SIZE, leaderboard.value) + 24.0f;
    }
    bool cut =
        AddElidedText(list, TITLE_SIZE, {left, y}, TITLE_COLOR, leaderboard.title, title_width);
    y += 38.0f;
    cut |=
        AddElidedText(list, TEXT_SIZE, {left, y}, DIM_COLOR, leaderboard.description, right - left);
    y += LINE + 6.0f;
    const float column = (right - left) / 4.0f;
    for (size_t i = 0; i < leaderboard.entries.size(); ++i)
    {
      const LeaderboardEntry& entry = leaderboard.entries[i];
      AddElidedText(list, TEXT_SIZE, {left + column * i, y},
                    entry.is_player ? HARDCORE_COLOR : TITLE_COLOR,
                    fmt::format("{}. {} {}", entry.rank, entry.name, entry.score), column - 16.0f);
    }
    if (cut)
      MenuWidgets::ItemTooltip((leaderboard.title + "\n\n" + leaderboard.description).c_str());
  }

  void DrawLeaderboards() const
  {
    if (m_snapshot->leaderboards.empty())
    {
      ImGui::Spacing();
      ImGui::TextDisabled("This game has no leaderboards.");
      return;
    }
    ImGui::PushStyleVarY(ImGuiStyleVar_ItemSpacing, 8.0f);
    for (const LeaderboardGroup& group : m_snapshot->leaderboards)
    {
      MenuWidgets::SectionHeader(
          fmt::format("{} ({})", group.label, group.leaderboards.size()).c_str());
      for (const Leaderboard& leaderboard : group.leaderboards)
        DrawLeaderboard(leaderboard);
    }
    ImGui::Spacing();
    ImGui::TextDisabled("The best scores of a leaderboard show here after an attempt at it.");
    ImGui::PopStyleVar();
  }

  void DrawSettings() const
  {
    DrawScreenMessagesRow();
    ImGui::BeginDisabled(!Config::Get(Config::RA_ENABLED));
    MenuWidgets::Checkbox("Progress Notifications",
                          "A message when you get closer to an achievement that counts something.",
                          Config::RA_PROGRESS_ENABLED, nullptr);
    MenuWidgets::Checkbox("Challenge Indicators",
                          "The pictures of the achievements you can only get right now, at the "
                          "bottom right of the screen.",
                          Config::RA_CHALLENGE_INDICATORS_ENABLED, nullptr);
    MenuWidgets::Checkbox("Leaderboard Tracker",
                          "Your time or score in a leaderboard's attempt, at the bottom right of "
                          "the screen.",
                          Config::RA_LEADERBOARD_TRACKER_ENABLED, nullptr);
    ImGui::EndDisabled();
    if (m_snapshot && m_snapshot->state == State::Ready)
    {
      MenuWidgets::ValueRow("Hardcore Mode", m_snapshot->hardcore ? "On" : "Off",
                            "Chosen where you log in, before a game starts. It earns the gold "
                            "frames, without savestates, cheats and slow motion.");
    }
  }

  std::shared_ptr<Shared> m_shared = std::make_shared<Shared>();
  std::shared_ptr<const Snapshot> m_snapshot;
  u64 m_snapshot_request_us = 0;
  std::map<BadgeKey, Badge> m_badges;
  std::vector<BadgeRequest> m_wanted_badges;
};
}  // namespace

std::unique_ptr<VRMenuTab> CreateAchievementsTab()
{
  return std::make_unique<AchievementsTab>();
}
}  // namespace VR

#endif  // USE_RETRO_ACHIEVEMENTS
